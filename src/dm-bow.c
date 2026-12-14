/*
 * Copyright (C) 2018 Google Limited.
 *
 * This file is released under the GPL.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Modified by Telosnex in 2026 (see README.md and NOTICE.md). Changes are not
 * marked line by line: compare with upstream/dm-bow.c.
 */

#include "dm.h"
#include "dm-core.h"

#include <linux/crc32.h>
#include <linux/dm-bufio.h>
#include <linux/module.h>
#include <linux/wait_bit.h>
#include <linux/sched/mm.h>

#define DM_MSG_PREFIX "bow"

struct log_entry {
	u64 source;
	u64 dest;
	u32 size;
	u32 checksum;
} __packed;

struct log_sector {
	u32 magic;
	u16 header_version;
	u16 header_size;
	u32 block_size;
	u32 count;
	u32 sequence;
	sector_t sector0;
	u64 head_seq;	/* D13: head writes so far; mirror and block 0 match */
	sector_t mirror;	/* D13: sector of the head mirror block */
	struct log_entry entries[];
} __packed;

/*
 * MAGIC is BOW in ascii
 */
#define MAGIC 0x00574f42
#define HEADER_VERSION 0x0300

/*
 * Format 2.0 (B09). The last eight bytes of every head page hold the tag
 * "BOW2" and crc32_le(~0U) of the rest of the page. Entries past count are
 * zeroed in the written copy. An entry size with bit 0 set is a live
 * first-block relocation: its data may change after the copy, so it has no
 * CRC and its checksum field is zero.
 *
 * Format 3.0 (D13) adds head_seq and mirror to the header. Every head write
 * goes to the mirror block first, then to block 0, both flushed. The mirror
 * names its own sector, so a torn block 0 can be replaced from it.
 */
#define HEAD_TAG 0x32574f42
#define HEAD_TRAILER 8
#define ENTRY_UNCHECKED 1U

/*
 * A sorted set of ranges representing the state of the data on the device.
 * Use an rb_tree for fast lookup of a given sector
 * Consecutive ranges are always of different type - operations on this
 * set must merge matching consecutive ranges.
 *
 * Top range is always of type TOP
 */
struct bow_range {
	struct rb_node		node;
	sector_t		sector;
	enum {
		INVALID,	/* Type not set */
		SECTOR0,	/* First sector - holds log record */
		SECTOR0_CURRENT,/* Live contents of sector0 */
		UNCHANGED,	/* Original contents */
		TRIMMED,	/* Range has been trimmed */
		CHANGED,	/* Range has been changed */
		BACKUP,		/* Range is being used as a backup */
		MIRROR,		/* One block: the head mirror (D13) */
		TOP,		/* Final range - sector is size of device */
	} type;
	struct list_head	trimmed_list; /* list of TRIMMED ranges */
};

static const char * const readable_type[] = {
	"Invalid",
	"Sector0",
	"Sector0_current",
	"Unchanged",
	"Free",
	"Changed",
	"Backup",
	"Mirror",
	"Top",
};

enum state {
	TRIM,
	CHECKPOINT,
	COMMITTED,
};

struct bow_context {
	struct dm_dev *dev;
	u32 block_size;
	u32 block_shift;
	u32 logical_block_size;
	struct workqueue_struct *workqueue;
	struct dm_bufio_client *bufio;
	struct mutex ranges_lock; /* Hold to access this struct and/or ranges */
	struct rb_root ranges;
	struct dm_kobject_holder kobj_holder;	/* for sysfs attributes */
	struct mutex state_lock;
	atomic_t state; /* One of the enum state values above */
	u64 trims_total;
	struct log_sector *log_sector;
	struct list_head trimmed_list;
	bool forward_trims;
	bool failed; /* Backend error; only offline recovery may proceed. */
	/* Writes bow_write failed in CHECKPOINT state. B lacks them: no commit. */
	u64 refused;
	/* Table replacement. Protected by bow_tables_lock and state_lock. */
	struct mapped_device *md;
	struct list_head tables; /* entry in bow_tables */
	bool replaced; /* A newer table took over; refuse state changes. */
	/* Between postsuspend and resume. Protected by state_lock. */
	bool suspended;
	bool over_checkpoint; /* Replaced a checkpoint; never resume. */
	/*
	 * Block-0 reads and writes sent to the live copy at log_sector->sector0
	 * and not yet complete. Relocation and commit wait for zero with
	 * ranges_lock held; dm_bow_map needs that lock to send more.
	 */
	atomic_t sector0_inflight;
};

static void bow_drain_sector0(struct bow_context *bc)
{
	wait_var_event(&bc->sector0_inflight,
		       !atomic_read(&bc->sector0_inflight));
}

/*
 * Every constructed bow target, so that a new table can find the table it
 * replaces on the same mapped device. The old table still owns the bow/
 * sysfs directory until dm-ioctl destroys it after the new table resumes.
 */
static DEFINE_MUTEX(bow_tables_lock);
static LIST_HEAD(bow_tables);

static sector_t range_top(struct bow_range *br)
{
	return container_of(rb_next(&br->node), struct bow_range, node)
		->sector;
}

static u64 range_size(struct bow_range *br)
{
	return (range_top(br) - br->sector) * SECTOR_SIZE;
}

static sector_t bvec_top(struct bvec_iter *bi_iter)
{
	return bi_iter->bi_sector + bi_iter->bi_size / SECTOR_SIZE;
}

/*
 * Find the first range that overlaps with bi_iter
 * bi_iter is set to the size of the overlapping sub-range
 */
static struct bow_range *find_first_overlapping_range(struct rb_root *ranges,
						      struct bvec_iter *bi_iter)
{
	struct rb_node *node = ranges->rb_node;
	struct bow_range *br;

	while (node) {
		br = container_of(node, struct bow_range, node);

		if (bi_iter->bi_sector < br->sector) {
			node = node->rb_left;
			continue;
		}
		/* TOP has no successor. Nothing lies at or past its sector. */
		if (br->type == TOP) {
			node = NULL;
			break;
		}
		if (bi_iter->bi_sector < range_top(br))
			break;
		node = node->rb_right;
	}

	if (!node) {
		DMERR_LIMIT("No range at sector %llu",
			    (unsigned long long)bi_iter->bi_sector);
		return NULL;
	}

	if (range_top(br) - bi_iter->bi_sector
	    < bi_iter->bi_size >> SECTOR_SHIFT)
		bi_iter->bi_size = (range_top(br) - bi_iter->bi_sector)
			<< SECTOR_SHIFT;

	return br;
}

static void add_before(struct rb_root *ranges, struct bow_range *new_br,
		       struct bow_range *existing)
{
	struct rb_node *parent = &(existing->node);
	struct rb_node **link = &(parent->rb_left);

	while (*link) {
		parent = *link;
		link = &((*link)->rb_right);
	}

	rb_link_node(&new_br->node, parent, link);
	rb_insert_color(&new_br->node, ranges);
}

/*
 * Given a range br returned by find_first_overlapping_range, split br into a
 * leading range, a range matching the bi_iter and a trailing range.
 * Leading and trailing may end up size 0 and will then be deleted. The
 * new range matching the bi_iter is then returned and should have its type
 * and type specific fields populated.
 * If bi_iter runs off the end of the range, bi_iter is truncated accordingly
 */
static int split_range(struct bow_context *bc, struct bow_range **br,
		       struct bvec_iter *bi_iter)
{
	struct bow_range *leading_br = NULL, *new_br = NULL;
	bool leading, trailing;

	if (bi_iter->bi_sector < (*br)->sector) {
		WARN_ON(true);
		return BLK_STS_IOERR;
	}

	/*
	 * Allocate every node before changing the tree. A failed split must
	 * leave the ranges, the trimmed list and trims_total unchanged.
	 * Callers hold ranges_lock, and writes to this device may wait for it,
	 * so reclaim must not start or wait for I/O here (GFP_NOIO).
	 */
	leading = bi_iter->bi_sector > (*br)->sector;
	trailing = bvec_top(bi_iter) < range_top(*br);
	if (leading) {
		leading_br = kzalloc(sizeof(*leading_br), GFP_NOIO);
		if (!leading_br)
			return BLK_STS_RESOURCE;
	}
	if (trailing) {
		new_br = kzalloc(sizeof(*new_br), GFP_NOIO);
		if (!new_br) {
			kfree(leading_br);
			return BLK_STS_RESOURCE;
		}
	}

	if (leading) {
		*leading_br = **br;
		if (leading_br->type == TRIMMED)
			list_add(&leading_br->trimmed_list, &bc->trimmed_list);

		add_before(&bc->ranges, leading_br, *br);
		(*br)->sector = bi_iter->bi_sector;
	}

	if (!trailing) {
		bi_iter->bi_size = (range_top(*br) - (*br)->sector)
					* SECTOR_SIZE;
		return BLK_STS_OK;
	}

	/*
	 * new_br will be the beginning, existing br will be the tail. Both
	 * parts keep the type of the range. set_type then moves the bytes of a
	 * TRIMMED part out of trims_total when the caller changes its type.
	 */
	new_br->sector = (*br)->sector;
	new_br->type = (*br)->type;
	if (new_br->type == TRIMMED)
		list_add(&new_br->trimmed_list, &bc->trimmed_list);
	(*br)->sector = bvec_top(bi_iter);
	add_before(&bc->ranges, new_br, *br);
	*br = new_br;

	return BLK_STS_OK;
}

/*
 * Sets type of a range. May merge range into surrounding ranges
 * Since br may be invalidated, always sets br to NULL to prevent
 * usage after this is called
 */
static void set_type(struct bow_context *bc, struct bow_range **br, int type)
{
	struct rb_node *prev_node = rb_prev(&(*br)->node);
	struct bow_range *prev = prev_node ?
		container_of(prev_node, struct bow_range, node) : NULL;
	struct bow_range *next = container_of(rb_next(&(*br)->node),
						      struct bow_range, node);

	if ((*br)->type == TRIMMED) {
		bc->trims_total -= range_size(*br);
		list_del(&(*br)->trimmed_list);
	}

	if (type == TRIMMED) {
		bc->trims_total += range_size(*br);
		list_add(&(*br)->trimmed_list, &bc->trimmed_list);
	}

	(*br)->type = type;

	/* A mirror block is one block: never merge it with a neighbour (D13). */
	if (next->type == type && type != MIRROR) {
		if (type == TRIMMED)
			list_del(&next->trimmed_list);
		rb_erase(&next->node, &bc->ranges);
		kfree(next);
	}

	if (prev && prev->type == type && type != MIRROR) {
		if (type == TRIMMED)
			list_del(&(*br)->trimmed_list);
		rb_erase(&(*br)->node, &bc->ranges);
		kfree(*br);
	}

	*br = NULL;
}

static struct bow_range *find_free_range(struct bow_context *bc)
{
	if (list_empty(&bc->trimmed_list)) {
		DMERR("Unable to find free space to back up to");
		return NULL;
	}

	return list_first_entry(&bc->trimmed_list, struct bow_range,
				trimmed_list);
}

static sector_t sector_to_page(struct bow_context const *bc, sector_t sector)
{
	WARN_ON((sector & (((sector_t)1 << (bc->block_shift - SECTOR_SHIFT)) - 1))
		!= 0);
	return sector >> (bc->block_shift - SECTOR_SHIFT);
}

static int copy_data(struct bow_context const *bc,
		     struct bow_range *source, struct bow_range *dest,
		     u32 *checksum)
{
	int i;

	if (range_size(source) != range_size(dest)) {
		WARN_ON(1);
		return BLK_STS_IOERR;
	}

	if (checksum)
		*checksum = sector_to_page(bc, source->sector);

	for (i = 0; i < range_size(source) >> bc->block_shift; ++i) {
		struct dm_buffer *read_buffer, *write_buffer;
		u8 *read, *write;
		sector_t page = sector_to_page(bc, source->sector) + i;

		/* Live sector zero receives writes outside dm-bufio. Never
		 * reuse a cached copy when relocating it or committing it. */
		if (source->type == SECTOR0_CURRENT)
			dm_bufio_forget(bc->bufio, page);
		read = dm_bufio_read(bc->bufio, page, &read_buffer);
		if (IS_ERR(read)) {
			DMERR("Cannot read page %llu",
			      (unsigned long long)page);
			return errno_to_blk_status(PTR_ERR(read));
		}

		if (checksum)
			*checksum = crc32(*checksum, read, bc->block_size);

		write = dm_bufio_new(bc->bufio,
				     sector_to_page(bc, dest->sector) + i,
				     &write_buffer);
		if (IS_ERR(write)) {
			DMERR("Cannot write sector");
			dm_bufio_release(read_buffer);
			return errno_to_blk_status(PTR_ERR(write));
		}

		memcpy(write, read, bc->block_size);

		dm_bufio_mark_buffer_dirty(write_buffer);
		dm_bufio_release(write_buffer);
		dm_bufio_release(read_buffer);
	}

	return errno_to_blk_status(dm_bufio_write_dirty_buffers(bc->bufio));
}

/****** logging functions ******/

static int add_log_entry(struct bow_context *bc, sector_t source, sector_t dest,
			 unsigned int size, u32 checksum);
static void seal_log_sector(struct bow_context const *bc, u8 *page);
static int write_head(struct bow_context *bc);

static int backup_log_sector(struct bow_context *bc)
{
	struct bow_range *first_br, *free_br;
	struct bvec_iter bi_iter;
	u32 checksum = 0;
	int ret;

	first_br = container_of(rb_first(&bc->ranges), struct bow_range, node);

	if (first_br->type != SECTOR0) {
		WARN_ON(1);
		return BLK_STS_IOERR;
	}

	if (range_size(first_br) != bc->block_size) {
		WARN_ON(1);
		return BLK_STS_IOERR;
	}

	free_br = find_free_range(bc);
	/* No space left - return this error to userspace */
	if (!free_br)
		return BLK_STS_NOSPC;
	bi_iter.bi_sector = free_br->sector;
	bi_iter.bi_size = bc->block_size;
	ret = split_range(bc, &free_br, &bi_iter);
	if (ret)
		return ret;
	if (bi_iter.bi_size != bc->block_size) {
		WARN_ON(1);
		return BLK_STS_IOERR;
	}

	ret = copy_data(bc, first_br, free_br, &checksum);
	if (ret) {
		bc->failed = true;
		return ret;
	}

	bc->log_sector->count = 0;
	bc->log_sector->sequence++;
	ret = add_log_entry(bc, first_br->sector, free_br->sector,
			    range_size(first_br), checksum);
	if (ret)
		return ret;

	set_type(bc, &free_br, BACKUP);
	return BLK_STS_OK;
}

/*
 * Make room for one more entry in the head. A full head is first copied to a
 * free block and replaced by a head whose only entry links to that copy.
 * Any failure after this starts can leave the head or the free block
 * changed, so it latches the context failed.
 */
static int reserve_log_entry(struct bow_context *bc)
{
	int ret;

	if (sizeof(struct log_sector)
	    + sizeof(struct log_entry) * (bc->log_sector->count + 1)
	    + HEAD_TRAILER <= bc->block_size)
		return BLK_STS_OK;

	ret = backup_log_sector(bc);
	if (ret)
		bc->failed = true;
	return ret;
}

static int add_log_entry(struct bow_context *bc, sector_t source, sector_t dest,
			 unsigned int size, u32 checksum)
{
	int ret;

	ret = reserve_log_entry(bc);
	if (ret)
		return ret;

	bc->log_sector->entries[bc->log_sector->count].source = source;
	bc->log_sector->entries[bc->log_sector->count].dest = dest;
	bc->log_sector->entries[bc->log_sector->count].size = size;
	bc->log_sector->entries[bc->log_sector->count].checksum = checksum;
	bc->log_sector->count++;

	ret = write_head(bc);
	if (ret)
		bc->log_sector->count--;
	return ret;
}

/* Write the in-memory head into a page, with the trailer that covers it. */
static void seal_log_sector(struct bow_context const *bc, u8 *page)
{
	const struct log_sector *ls = bc->log_sector;
	size_t used = sizeof(*ls) + sizeof(struct log_entry) * ls->count;
	u32 tag = HEAD_TAG, crc;

	memcpy(page, ls, bc->block_size);
	memset(page + used, 0, bc->block_size - HEAD_TRAILER - used);
	memcpy(page + bc->block_size - 8, &tag, sizeof(tag));
	crc = crc32(~0U, page, bc->block_size - 4);
	memcpy(page + bc->block_size - 4, &crc, sizeof(crc));
}

/*
 * Publish only the first 512 bytes of the sealed head. A dm-bufio partial
 * write can round up to the physical block size, so submit a one-sector bio
 * directly. The mirrors and original block-0 backup are already durable.
 */
static int write_activation_locator(struct bow_context *bc, const u8 *locator)
{
	struct bio bio;
	struct bio_vec vec;
	struct page *page;
	int ret;

	page = alloc_page(GFP_NOIO);
	if (!page)
		return -ENOMEM;
	memcpy(page_address(page), locator, SECTOR_SIZE);
	bio_init(&bio, bc->dev->bdev, &vec, 1, REQ_OP_WRITE);
	__bio_add_page(&bio, page, SECTOR_SIZE, 0);
	ret = submit_bio_wait(&bio);
	bio_uninit(&bio);
	__free_page(page);
	if (ret)
		return ret;
	return dm_bufio_issue_flush(bc->bufio);
}

/*
 * Write and flush the mirror before replacing block 0. A torn block 0 can
 * retain either first sector. It points to a sealed mirror of the same or
 * next head_seq (the old mirror is kept intact when the mirror moves).
 * Activation first publishes an atomic locator, so even a tear retaining
 * every old sector it can retain leaves the pointer from sector 0.
 * Any failure latches bc->failed.
 */
static int write_head(struct bow_context *bc)
{
	bool activate = bc->log_sector->head_seq == 0 && bc->block_size > SECTOR_SIZE;
	u8 locator[SECTOR_SIZE];
	struct dm_buffer *buffer;
	u8 *page;
	int ret;

	if (bc->log_sector->head_seq == U64_MAX) {
		bc->failed = true;
		return BLK_STS_IOERR;
	}
	bc->log_sector->head_seq++;

	page = dm_bufio_new(bc->bufio, sector_to_page(bc, bc->log_sector->mirror),
			    &buffer);
	if (IS_ERR(page)) {
		DMERR("Cannot write head mirror");
		bc->failed = true;
		return errno_to_blk_status(PTR_ERR(page));
	}
	seal_log_sector(bc, page);
	if (activate)
		memcpy(locator, page, sizeof(locator));
	dm_bufio_mark_buffer_dirty(buffer);
	dm_bufio_release(buffer);
	ret = errno_to_blk_status(dm_bufio_write_dirty_buffers(bc->bufio));
	if (ret) {
		bc->failed = true;
		return ret;
	}

	if (activate) {
		ret = write_activation_locator(bc, locator);
		if (ret) {
			DMERR("Cannot publish checkpoint locator");
			bc->failed = true;
			return errno_to_blk_status(ret);
		}
	}

	page = dm_bufio_new(bc->bufio, 0, &buffer);
	if (IS_ERR(page)) {
		DMERR("Cannot write boot sector");
		bc->failed = true;
		return errno_to_blk_status(PTR_ERR(page));
	}
	seal_log_sector(bc, page);
	dm_bufio_mark_buffer_dirty(buffer);
	dm_bufio_release(buffer);
	ret = errno_to_blk_status(dm_bufio_write_dirty_buffers(bc->bufio));
	if (ret)
		bc->failed = true;
	return ret;
}

/* Undo a leading-block split before any types or free counts have changed. */
static void undo_prefix_split(struct bow_context *bc, struct bow_range *part,
			   struct bow_range *original)
{
	if (part == original)
		return;

	if (part->type == TRIMMED)
		list_del(&part->trimmed_list);
	original->sector = part->sector;
	rb_erase(&part->node, &bc->ranges);
	kfree(part);
}

/*
 * D13: take the last whole block of the last free range for the head mirror
 * and mark it MIRROR. Taking from the tail leaves the first free blocks, which
 * the live block and the backups use, where they were. On failure nothing has
 * changed.
 */
static int take_mirror(struct bow_context *bc, sector_t *sector)
{
	struct bow_range *br;
	struct bvec_iter bi_iter;
	int ret;

	if (list_empty(&bc->trimmed_list))
		return BLK_STS_NOSPC;
	br = list_last_entry(&bc->trimmed_list, struct bow_range, trimmed_list);
	if (range_size(br) < bc->block_size)
		return BLK_STS_NOSPC;
	bi_iter.bi_sector = range_top(br) - bc->block_size / SECTOR_SIZE;
	bi_iter.bi_size = bc->block_size;
	ret = split_range(bc, &br, &bi_iter);
	if (ret)
		return ret;
	*sector = bi_iter.bi_sector;
	set_type(bc, &br, MIRROR);
	return BLK_STS_OK;
}

/* D13: undo take_mirror when preparation fails before the head is written. */
static void give_back_mirror(struct bow_context *bc, sector_t sector)
{
	struct bvec_iter bi_iter;
	struct bow_range *br;

	bi_iter.bi_sector = sector;
	bi_iter.bi_size = bc->block_size;
	br = find_first_overlapping_range(&bc->ranges, &bi_iter);
	if (!br || br->type != MIRROR) {
		WARN_ON(1);
		return;
	}
	set_type(bc, &br, TRIMMED);
}

static int prepare_log(struct bow_context *bc)
{
	struct bow_range *first_br, *live_br, *backup_br;
	struct bow_range *first_original, *live_original;
	struct bvec_iter bi_iter;
	u32 checksum = 0;
	sector_t mirror;
	int ret;

	first_original = rb_entry(rb_first(&bc->ranges), struct bow_range, node);
	if (first_original->type != UNCHANGED ||
	    range_size(first_original) < bc->block_size) {
		WARN_ON(1);
		return BLK_STS_IOERR;
	}

	/*
	 * Stage the three destinations before the first copy or type change:
	 * the head mirror, the live block 0 and one backup.
	 */
	if (bc->trims_total < 3 * bc->block_size)
		return BLK_STS_NOSPC;

	ret = take_mirror(bc, &mirror);
	if (ret)
		return ret;

	live_original = find_free_range(bc);
	if (!live_original) {
		give_back_mirror(bc, mirror);
		return BLK_STS_NOSPC;
	}
	if (range_size(live_original) > bc->block_size)
		backup_br = live_original; /* The tail after the split. */
	else
		backup_br = list_next_entry(live_original, trimmed_list);

	first_br = first_original;
	bi_iter.bi_sector = 0;
	bi_iter.bi_size = bc->block_size;
	ret = split_range(bc, &first_br, &bi_iter);
	if (ret)
		goto give_back;

	live_br = live_original;
	bi_iter.bi_sector = live_br->sector;
	bi_iter.bi_size = bc->block_size;
	ret = split_range(bc, &live_br, &bi_iter);
	if (ret)
		goto undo_first;

	bi_iter.bi_sector = backup_br->sector;
	bi_iter.bi_size = bc->block_size;
	ret = split_range(bc, &backup_br, &bi_iter);
	if (ret)
		goto undo_live;

	first_br->type = SECTOR0;
	ret = copy_data(bc, first_br, live_br, NULL);
	if (ret)
		goto failed;

	bc->log_sector->sector0 = live_br->sector;
	set_type(bc, &live_br, SECTOR0_CURRENT);

	ret = copy_data(bc, first_br, backup_br, &checksum);
	if (ret)
		goto failed;

	/* The first log entry publishes the head and both flushed copies. */
	bc->log_sector->magic = MAGIC;
	bc->log_sector->header_version = HEADER_VERSION;
	bc->log_sector->header_size = sizeof(*bc->log_sector);
	bc->log_sector->block_size = bc->block_size;
	bc->log_sector->count = 0;
	bc->log_sector->sequence = 0;
	bc->log_sector->head_seq = 0;
	bc->log_sector->mirror = mirror;

	ret = add_log_entry(bc, first_br->sector, backup_br->sector,
			    range_size(first_br), checksum);
	if (ret)
		goto failed;

	set_type(bc, &backup_br, BACKUP);
	return BLK_STS_OK;

failed:
	bc->failed = true;
	return ret;

undo_live:
	undo_prefix_split(bc, live_br, live_original);
undo_first:
	undo_prefix_split(bc, first_br, first_original);
give_back:
	give_back_mirror(bc, mirror);
	return ret;
}

static struct bow_range *find_sector0_current(struct bow_context *bc)
{
	struct bvec_iter bi_iter;

	bi_iter.bi_sector = bc->log_sector->sector0;
	bi_iter.bi_size = bc->block_size;
	return find_first_overlapping_range(&bc->ranges, &bi_iter);
}

/****** sysfs interface functions ******/

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	struct bow_context *bc = container_of(kobj, struct bow_context,
					      kobj_holder.kobj);

	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&bc->state));
}

static ssize_t state_store(struct kobject *kobj, struct kobj_attribute *attr,
			   const char *buf, size_t count)
{
	struct bow_context *bc = container_of(kobj, struct bow_context,
					      kobj_holder.kobj);
	enum state state, original_state;
	unsigned int noio_flags;
	int ret;

	/* A single state digit, optionally followed by the newline from echo. */
	if (!count || count > 2 || (count == 2 && buf[1] != '\n'))
		return -EINVAL;
	state = buf[0] - '0';
	if (state < TRIM || state > COMMITTED) {
		DMERR("State value %d out of range", state);
		return -EINVAL;
	}

	/*
	 * Writes to this device wait for state_lock and ranges_lock. Reclaim
	 * from any allocation under them must not wait for that I/O.
	 */
	noio_flags = memalloc_noio_save();

	/* Block new writes until state change is complete. */
	mutex_lock(&bc->state_lock);

	/* Flush any already-queued writes before the state change. */
	flush_workqueue(bc->workqueue);

	mutex_lock(&bc->ranges_lock);
	if (bc->replaced) {
		/* Swapped out. Internal writes would race the new table. */
		ret = -ENODEV;
		goto bad;
	}
	if (bc->suspended) {
		/*
		 * A suspended table must not write the lower device. The
		 * switch writes it through dm-bufio, which suspend does not
		 * stop (D07-suspend-control).
		 */
		ret = -EBUSY;
		goto bad;
	}
	if (bc->failed) {
		ret = -EIO;
		goto bad;
	}
	if (state == COMMITTED && bc->refused) {
		DMERR("%llu writes were refused; the checkpoint cannot commit",
		      (unsigned long long)bc->refused);
		ret = -ENOSPC;
		goto bad;
	}
	original_state = atomic_read(&bc->state);
	if (state != original_state + 1) {
		DMERR("Invalid state change from %d to %d",
		      original_state, state);
		ret = -EINVAL;
		goto bad;
	}

	DMINFO("Switching to state %s", state == CHECKPOINT ? "Checkpoint"
	       : state == COMMITTED ? "Committed" : "Unknown");

	if (state == CHECKPOINT) {
		if (bc->logical_block_size > SECTOR_SIZE) {
			DMERR("Checkpoint requires 512-byte logical sectors");
			ret = -EOPNOTSUPP;
			goto bad;
		}
		ret = prepare_log(bc);
		if (ret) {
			ret = blk_status_to_errno((__force blk_status_t)ret);
			DMERR("Failed to switch to checkpoint state");
			goto bad;
		}
	} else if (state == COMMITTED) {
		struct bow_range *br = find_sector0_current(bc);
		struct bow_range *sector0_br =
			container_of(rb_first(&bc->ranges), struct bow_range,
				     node);

		/* Block-0 writes already sent to the live copy must land
		 * before it is read. copy_data drops any cached copy. */
		bow_drain_sector0(bc);
		ret = copy_data(bc, br, sector0_br, 0);
		if (ret) {
			ret = blk_status_to_errno((__force blk_status_t)ret);
			bc->failed = true;
			DMERR("Failed to switch to committed state");
			goto bad;
		}
	}
	atomic_inc(&bc->state);
	ret = count;

bad:
	mutex_unlock(&bc->ranges_lock);
	mutex_unlock(&bc->state_lock);
	memalloc_noio_restore(noio_flags);

	return ret;
}

static ssize_t free_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	struct bow_context *bc = container_of(kobj, struct bow_context,
					      kobj_holder.kobj);
	u64 trims_total;

	mutex_lock(&bc->ranges_lock);
	trims_total = bc->trims_total;
	mutex_unlock(&bc->ranges_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", trims_total);
}

static ssize_t refused_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	struct bow_context *bc = container_of(kobj, struct bow_context,
					      kobj_holder.kobj);
	u64 refused;

	mutex_lock(&bc->ranges_lock);
	refused = bc->refused;
	mutex_unlock(&bc->ranges_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", refused);
}

static ssize_t head_mirror_show(struct kobject *kobj, struct kobj_attribute *attr,
				char *buf)
{
	struct bow_context *bc = container_of(kobj, struct bow_context,
					      kobj_holder.kobj);
	sector_t mirror;

	mutex_lock(&bc->ranges_lock);
	mirror = bc->log_sector->mirror;
	mutex_unlock(&bc->ranges_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)mirror);
}

/*
 * D13: the live sector0 and the head sequence, read under ranges_lock, so
 * boot reads the current values and not a stale page-cache copy of block 0.
 */
static ssize_t sector0_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	struct bow_context *bc = container_of(kobj, struct bow_context,
					      kobj_holder.kobj);
	sector_t sector0;

	mutex_lock(&bc->ranges_lock);
	sector0 = bc->log_sector->sector0;
	mutex_unlock(&bc->ranges_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)sector0);
}

static ssize_t head_seq_show(struct kobject *kobj, struct kobj_attribute *attr,
			     char *buf)
{
	struct bow_context *bc = container_of(kobj, struct bow_context,
					      kobj_holder.kobj);
	u64 head_seq;

	mutex_lock(&bc->ranges_lock);
	head_seq = bc->log_sector->head_seq;
	mutex_unlock(&bc->ranges_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", (unsigned long long)head_seq);
}

static struct kobj_attribute attr_state = __ATTR_RW(state);
static struct kobj_attribute attr_free = __ATTR_RO(free);
static struct kobj_attribute attr_refused = __ATTR_RO(refused);
static struct kobj_attribute attr_head_mirror = __ATTR_RO(head_mirror);
static struct kobj_attribute attr_sector0 = __ATTR_RO(sector0);
static struct kobj_attribute attr_head_seq = __ATTR_RO(head_seq);

static struct attribute *bow_attrs[] = {
	&attr_state.attr,
	&attr_free.attr,
	&attr_refused.attr,
	&attr_head_mirror.attr,
	&attr_sector0.attr,
	&attr_head_seq.attr,
	NULL
};
ATTRIBUTE_GROUPS(bow);

static struct kobj_type bow_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = bow_groups,
	.release = dm_kobject_release
};

/****** constructor/destructor ******/

/*
 * A new table starts in TRIM with no ranges or log state. Over a table in
 * CHECKPOINT it would expose the log head as block 0 and write without
 * backups, so refuse it. A failed table is also refused: its device holds a
 * partial log that only offline recovery may use.
 *
 * At load (retire == false) only check. At resume (retire == true) the other
 * tables of this device have been swapped out: mark them replaced, so their
 * sysfs files cannot start internal writes, and remove their bow/ directory
 * so that this table can add its own. Called with bow_tables_lock held.
 */
static int check_replaced_tables(struct bow_context *bc, bool retire)
{
	struct bow_context *other;
	int ret = 0;

	if (!bc->md)
		return 0;
	lockdep_assert_held(&bow_tables_lock);
	list_for_each_entry(other, &bow_tables, tables) {
		bool busy;

		if (other == bc || other->md != bc->md || other->replaced)
			continue;
		/*
		 * At resume, skip tables that never had controls: a table
		 * loaded after this one and not yet resumed is newer. Only a
		 * resumed table can be in CHECKPOINT or failed.
		 */
		if (retire && !other->kobj_holder.kobj.state_in_sysfs)
			continue;
		/* Waits for a state change in progress on the old table. */
		mutex_lock(&other->state_lock);
		mutex_lock(&other->ranges_lock);
		busy = other->failed ||
		       atomic_read(&other->state) == CHECKPOINT;
		if (retire)
			other->replaced = true;
		mutex_unlock(&other->ranges_lock);
		mutex_unlock(&other->state_lock);
		if (busy) {
			DMERR("Cannot replace a table with an active or failed checkpoint; reboot to restore");
			ret = -EBUSY;
			continue;
		}
		/* Waits for sysfs reads and writes in progress to return. */
		if (retire)
			kobject_del(&other->kobj_holder.kobj);
	}
	return ret;
}

static void dm_bow_dtr(struct dm_target *ti)
{
	struct bow_context *bc = (struct bow_context *) ti->private;
	struct kobject *kobj;

	kobj = &bc->kobj_holder.kobj;
	mutex_lock(&bow_tables_lock);
	if (!list_empty(&bc->tables))
		list_del_init(&bc->tables);
	if (kobj->state_in_sysfs)
		kobject_del(kobj);
	mutex_unlock(&bow_tables_lock);
	if (kobj->state_initialized) {
		kobject_put(kobj);
		wait_for_completion(dm_get_completion_from_kobject(kobj));
	}

	if (bc->workqueue)
		destroy_workqueue(bc->workqueue);
	if (bc->bufio)
		dm_bufio_client_destroy(bc->bufio);

	mutex_lock(&bc->ranges_lock);
	while (rb_first(&bc->ranges)) {
		struct bow_range *br = container_of(rb_first(&bc->ranges),
					      struct bow_range, node);

		rb_erase(&br->node, &bc->ranges);
		kfree(br);
	}
	mutex_unlock(&bc->ranges_lock);

	mutex_destroy(&bc->ranges_lock);
	mutex_destroy(&bc->state_lock);
	if (bc->dev)
		dm_put_device(ti, bc->dev);
	kfree(bc->log_sector);
	kfree(bc);
	ti->private = NULL;
}

static void dm_bow_io_hints(struct dm_target *ti, struct queue_limits *limits)
{
	struct bow_context *bc = ti->private;
	const unsigned int block_size = bc->block_size;

	limits->logical_block_size =
		max_t(unsigned int, limits->logical_block_size, block_size);
	limits->physical_block_size =
		max_t(unsigned int, limits->physical_block_size, block_size);
	limits->io_min = max_t(unsigned int, limits->io_min, block_size);

	if (limits->max_discard_sectors == 0) {
		limits->discard_granularity = 1 << 12;
		limits->max_hw_discard_sectors = 1 << 15;
		limits->max_discard_sectors = 1 << 15;
		bc->forward_trims = false;
	} else {
		limits->discard_granularity = 1 << 12;
		bc->forward_trims = true;
	}
}

static int dm_bow_ctr_optional(struct dm_target *ti, unsigned int argc, char **argv)
{
	struct bow_context *bc = ti->private;
	struct dm_arg_set as;
	static const struct dm_arg _args[] = {
		{0, 1, "Invalid number of feature args"},
	};
	unsigned int opt_params;
	const char *opt_string;
	int err;
	char dummy;

	as.argc = argc;
	as.argv = argv;

	err = dm_read_arg_group(_args, &as, &opt_params, &ti->error);
	if (err)
		return err;
	if (as.argc != opt_params) {
		ti->error = "Unexpected trailing feature arguments";
		return -EINVAL;
	}

	while (opt_params--) {
		opt_string = dm_shift_arg(&as);
		if (!opt_string) {
			ti->error = "Not enough feature arguments";
			return -EINVAL;
		}

		if (sscanf(opt_string, "block_size:%u%c",
					&bc->block_size, &dummy) == 1) {
			if (bc->block_size < SECTOR_SIZE ||
			    bc->block_size > 4096 ||
			    !is_power_of_2(bc->block_size)) {
				ti->error = "Invalid block_size";
				return -EINVAL;
			}
		} else {
			ti->error = "Invalid feature arguments";
			return -EINVAL;
		}
	}

	return 0;
}

struct write_work {
	struct work_struct work;
	struct bow_context *bc;
	struct bio *bio;
};

/*
 * Per-bio data that DM keeps with each clone until bio_endio. ww is the
 * first field: dm_bow_map and queue_write use it for queued writes.
 * sector0 is set when the bio was remapped to the live copy of block 0
 * and counted in bc->sector0_inflight; dm_bow_end_io then uncounts it.
 */
struct bow_io_data {
	struct write_work ww;
	bool sector0;
};

static int dm_bow_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
	struct bow_context *bc;
	struct bow_range *br;
	int ret;

	if (argc < 1) {
		ti->error = "Invalid argument count";
		return -EINVAL;
	}

	/*
	 * Ranges, sector 0 and the log use device sectors from 0 to ti->len.
	 * The target must map the whole table from sector 0.
	 */
	if (ti->begin) {
		ti->error = "Target must start at sector 0";
		return -EINVAL;
	}

	/*
	 * bow writes the lower device on its own: the log on activation,
	 * backups and the commit. A read-only table opens the lower device
	 * read-only, and the block layer only warns on writes to a read-only
	 * disk, so it would not stop them. Refuse such tables.
	 * DM_TARGET_ALWAYS_WRITEABLE makes the table loader refuse them too.
	 */
	if (!(dm_table_get_mode(ti->table) & BLK_OPEN_WRITE)) {
		ti->error = "bow requires a read-write table";
		return -EINVAL;
	}

	bc = kzalloc(sizeof(*bc), GFP_KERNEL);
	if (!bc) {
		ti->error = "Cannot allocate bow context";
		return -ENOMEM;
	}

	/* Every subsequent error can use dm_bow_dtr(). */
	init_completion(&bc->kobj_holder.completion);
	mutex_init(&bc->state_lock);
	mutex_init(&bc->ranges_lock);
	bc->ranges = RB_ROOT;
	INIT_LIST_HEAD(&bc->trimmed_list);
	INIT_LIST_HEAD(&bc->tables);
	bc->md = dm_table_get_md(ti->table);
	ti->private = bc;

	mutex_lock(&bow_tables_lock);
	ret = check_replaced_tables(bc, false);
	mutex_unlock(&bow_tables_lock);
	if (ret) {
		ti->error = "Cannot replace a bow table with an active or failed checkpoint";
		goto bad;
	}

	ret = dm_get_device(ti, argv[0], dm_table_get_mode(ti->table),
			    &bc->dev);
	if (ret) {
		ti->error = "Device lookup failed";
		goto bad;
	}

	if (bdev_read_only(bc->dev->bdev)) {
		ti->error = "Lower device is read-only";
		ret = -EROFS;
		goto bad;
	}

	bc->logical_block_size = bdev_logical_block_size(bc->dev->bdev);
	bc->block_size = bc->logical_block_size;
	if (argc > 1) {
		ret = dm_bow_ctr_optional(ti, argc - 1, &argv[1]);
		if (ret)
			goto bad;
	}
	/* dm-bufio and the block-0 remap do I/O in block_size units. */
	if (bc->block_size < bc->logical_block_size) {
		ti->error = "block_size below device logical block size";
		ret = -EINVAL;
		goto bad;
	}

	bc->block_shift = ilog2(bc->block_size);
	bc->log_sector = kzalloc(bc->block_size, GFP_KERNEL);
	if (!bc->log_sector) {
		ti->error = "Cannot allocate log sector";
		ret = -ENOMEM;
		goto bad;
	}

	/* copy_data() can hold both its source and destination buffers. */
	bc->bufio = dm_bufio_client_create(bc->dev->bdev, bc->block_size, 2, 0,
					   NULL, NULL, 0);
	if (IS_ERR(bc->bufio)) {
		ti->error = "Cannot initialize dm-bufio";
		ret = PTR_ERR(bc->bufio);
		bc->bufio = NULL;
		goto bad;
	}

	bc->workqueue = alloc_workqueue("dm-bow",
					WQ_CPU_INTENSIVE | WQ_MEM_RECLAIM
					| WQ_UNBOUND, num_online_cpus());
	if (!bc->workqueue) {
		ti->error = "Cannot allocate workqueue";
		ret = -ENOMEM;
		goto bad;
	}

	br = kzalloc(sizeof(*br), GFP_KERNEL);
	if (!br) {
		ti->error = "Cannot allocate ranges";
		ret = -ENOMEM;
		goto bad;
	}

	br->sector = ti->len;
	br->type = TOP;
	rb_link_node(&br->node, NULL, &bc->ranges.rb_node);
	rb_insert_color(&br->node, &bc->ranges);

	br = kzalloc(sizeof(*br), GFP_KERNEL);
	if (!br) {
		ti->error = "Cannot allocate ranges";
		ret = -ENOMEM;
		goto bad;
	}

	br->sector = 0;
	br->type = UNCHANGED;
	rb_link_node(&br->node, bc->ranges.rb_node,
		     &bc->ranges.rb_node->rb_left);
	rb_insert_color(&br->node, &bc->ranges);

	kobject_init(&bc->kobj_holder.kobj, &bow_ktype);
	mutex_lock(&bow_tables_lock);
	list_add_tail(&bc->tables, &bow_tables);
	mutex_unlock(&bow_tables_lock);
	ti->num_flush_bios = 1;
	ti->num_discard_bios = 1;
	ti->per_io_data_size = sizeof(struct bow_io_data);
	ti->discards_supported = true;

	return 0;

bad:
	dm_bow_dtr(ti);
	return ret;
}

/* The state file refuses changes from postsuspend until resume. */
static void dm_bow_postsuspend(struct dm_target *ti)
{
	struct bow_context *bc = ti->private;

	mutex_lock(&bc->state_lock);
	bc->suspended = true;
	mutex_unlock(&bc->state_lock);
}

static void dm_bow_resume(struct dm_target *ti)
{
	struct bow_context *bc = ti->private;

	mutex_lock(&bc->state_lock);
	bc->suspended = false;
	mutex_unlock(&bc->state_lock);
}

static int dm_bow_preresume(struct dm_target *ti)
{
	struct mapped_device *md = dm_table_get_md(ti->table);
	struct bow_context *bc = ti->private;
	struct kobject *kobj = &bc->kobj_holder.kobj;
	unsigned int noio_flags;
	int ret;

	mutex_lock(&bow_tables_lock);
	if (kobj->state_in_sysfs) {
		ret = 0;
		goto out;
	}
	ret = check_replaced_tables(bc, true);
	if (ret)
		bc->over_checkpoint = true;
	if (bc->over_checkpoint) {
		/* The device stays suspended; only a reboot and restore help. */
		ret = -EBUSY;
		goto out;
	}

	/*
	 * The device is suspended here: reclaim that waits for its I/O would
	 * wait for this resume. Same reason as dm_kobject_uevent().
	 * A failed add leaves the device suspended. The next resume retries.
	 */
	noio_flags = memalloc_noio_save();
	ret = kobject_add(kobj, &disk_to_dev(dm_disk(md))->kobj, "%s", "bow");
	memalloc_noio_restore(noio_flags);
out:
	mutex_unlock(&bow_tables_lock);
	return ret;
}

/****** Handle writes ******/

static int prepare_unchanged_range(struct bow_context *bc, struct bow_range *br,
				   struct bvec_iter *bi_iter,
				   bool record_checksum)
{
	struct bow_range *backup_br, *backup_original;
	struct bvec_iter backup_bi;
	sector_t log_source, log_dest;
	unsigned int log_size;
	u32 checksum = 0;
	int ret;
	bool relocate = br->type == SECTOR0_CURRENT;
	sector_t sector0;

	/*
	 * Relocating the live block 0: block-0 I/O already sent to it must
	 * complete first, so the copy holds every acknowledged write and no
	 * read sees the overwrite. dm_bow_map cannot send more while we hold
	 * ranges_lock. Nothing has changed yet, so waiting here is safe.
	 */
	if (relocate)
		bow_drain_sector0(bc);

	/* Find a free range */
	backup_br = find_free_range(bc);
	if (!backup_br)
		return BLK_STS_NOSPC;

	backup_original = backup_br;
	/* Carve out a backup range. This may be smaller than the br given */
	backup_bi.bi_sector = backup_br->sector;
	backup_bi.bi_size = min(range_size(backup_br), (u64) bi_iter->bi_size);
	ret = split_range(bc, &backup_br, &backup_bi);
	if (ret)
		return ret;

	/*
	 * Carve out a changed range. This will not be smaller than the backup
	 * br since the backup br is smaller than the source range and iterator
	 */
	bi_iter->bi_size = backup_bi.bi_size;
	ret = split_range(bc, &br, bi_iter);
	if (ret) {
		undo_prefix_split(bc, backup_br, backup_original);
		return ret;
	}
	if (range_size(br) != range_size(backup_br)) {
		WARN_ON(1);
		return BLK_STS_IOERR;
	}


	/* Copy data over */
	ret = copy_data(bc, br, backup_br, record_checksum ? &checksum : NULL);
	if (ret) {
		bc->failed = true;
		return ret;
	}

	/* Add an entry to the log */
	log_source = br->sector;
	log_dest = backup_br->sector;
	log_size = range_size(br);
	if (!record_checksum)
		log_size |= ENTRY_UNCHECKED;

	/*
	 * Set the types. Note that since set_type also amalgamates ranges
	 * we have to set both sectors to their final type before calling
	 * set_type on either
	 */
	sector0 = backup_br->sector;
	bc->trims_total -= range_size(backup_br);
	if (backup_br->type == TRIMMED)
		list_del(&backup_br->trimmed_list);
	backup_br->type = br->type == SECTOR0_CURRENT ? SECTOR0_CURRENT
						      : BACKUP;
	br->type = CHANGED;
	set_type(bc, &backup_br, backup_br->type);

	/*
	 * Add the log entry after marking the backup sector, since adding a log
	 * can cause another backup.
	 *
	 * For a relocation, the head that logs the move must also name the new
	 * live block, because the old one is overwritten as soon as we return.
	 * Do any rollover first: its intermediate head still names the old
	 * block, which stays intact until this head is flushed.
	 */
	if (relocate) {
		ret = reserve_log_entry(bc);
		if (ret) {
			bc->failed = true;
			return ret;
		}
		bc->log_sector->sector0 = sector0;
	}
	ret = add_log_entry(bc, log_source, log_dest, log_size, checksum);
	if (ret) {
		bc->failed = true;
		return ret;
	}

	/*
	 * Block-0 I/O now goes to the new block outside dm-bufio, and the old
	 * block is about to be overwritten. Drop both cached copies.
	 */
	if (relocate) {
		dm_bufio_forget(bc->bufio, sector_to_page(bc, log_source));
		dm_bufio_forget(bc->bufio, sector_to_page(bc, sector0));
	}

	set_type(bc, &br, br->type);
	return ret;
}

static int prepare_free_range(struct bow_context *bc, struct bow_range *br,
			      struct bvec_iter *bi_iter)
{
	int ret;

	ret = split_range(bc, &br, bi_iter);
	if (ret)
		return ret;
	set_type(bc, &br, CHANGED);
	return BLK_STS_OK;
}

static int prepare_changed_range(struct bow_context *bc, struct bow_range *br,
				 struct bvec_iter *bi_iter)
{
	/* Nothing to do ... */
	return BLK_STS_OK;
}

/*
 * D13: a write reaches the head mirror. ext4 may allocate a free block, so
 * the mirror moves before the write goes out. A new mirror block is taken,
 * the head is written with it (mirror, then block 0, both flushed), and only
 * then does the old block become CHANGED. The write uses the old block's
 * sectors, so it is not sent before the head names the new mirror.
 */
static int prepare_mirror_range(struct bow_context *bc, struct bow_range *br,
				struct bvec_iter *bi_iter)
{
	sector_t old = br->sector;
	sector_t fresh;
	u64 span;
	int ret;

	if (range_size(br) != bc->block_size) {
		WARN_ON(1);
		return BLK_STS_IOERR;
	}

	ret = take_mirror(bc, &fresh);
	if (ret)
		return ret;
	bc->log_sector->mirror = fresh;
	ret = write_head(bc);
	if (ret)
		return ret;

	/* The old block is ext4's now. Drop any cached copy of it. */
	dm_bufio_forget(bc->bufio, sector_to_page(bc, old));
	span = (range_top(br) - bi_iter->bi_sector) * SECTOR_SIZE;
	if (bi_iter->bi_size > span)
		bi_iter->bi_size = span;
	set_type(bc, &br, CHANGED);
	return BLK_STS_OK;
}

static int prepare_one_range(struct bow_context *bc,
			     struct bvec_iter *bi_iter)
{
	struct bow_range *br = find_first_overlapping_range(&bc->ranges,
							    bi_iter);

	if (!br)
		return BLK_STS_IOERR;
	switch (br->type) {
	case CHANGED:
		return prepare_changed_range(bc, br, bi_iter);

	case TRIMMED:
		return prepare_free_range(bc, br, bi_iter);

	case UNCHANGED:
	case BACKUP:
		return prepare_unchanged_range(bc, br, bi_iter, true);

	/*
	 * We cannot track the checksum for the active sector0, since it
	 * may change at any point.
	 */
	case SECTOR0_CURRENT:
		return prepare_unchanged_range(bc, br, bi_iter, false);

	case MIRROR:
		return prepare_mirror_range(bc, br, bi_iter);

	case SECTOR0:	/* Handled in the dm_bow_map */
	case TOP:	/* Illegal - top is off the end of the device */
	default:
		WARN_ON(1);
		return BLK_STS_IOERR;
	}
}

/*
 * T02: admit a whole write before preparing any of its ranges.
 *
 * Preparation takes trimmed blocks one range at a time and only fails when the
 * list is empty. Without this check a bio can change some of its ranges, then
 * fail on a later range or on a log rollover. A rollover failure happens after
 * the copy, so it latches bc->failed and every later I/O fails.
 *
 * Upper bound on the trimmed bytes the bio consumes, assuming no I/O error:
 * - every TRIMMED byte in the bio becomes CHANGED (t);
 * - every protected byte (UNCHANGED, BACKUP, SECTOR0_CURRENT) needs one backup
 *   byte that ends outside the bio (p). A backup that lands on a trimmed block
 *   ahead in the same bio is counted in t and is backed up again once;
 * - every log rollover takes one block. Each protected or trimmed block adds
 *   at most one log entry, and each rollover adds one more.
 * A bio with no protected byte writes no log entry and needs only t, which
 * the trimmed list always holds, so writes to free space are never refused.
 * The caller holds ranges_lock for the check and the whole preparation, and
 * no block returns to the trimmed list in CHECKPOINT state, so an admitted bio
 * cannot run out of trimmed blocks part way.
 * Returns BLK_STS_NOSPC with no change when the bound exceeds the reserve.
 */
static int reserve_write(struct bow_context *bc, struct bvec_iter const *bio_iter)
{
	struct bvec_iter bi_iter = *bio_iter;
	u64 trimmed = 0, protected = 0, need;
	bool mirror = false;
	u64 entries, rollovers = 0, count, capacity;
	struct bow_range *br;

	while (bi_iter.bi_size) {
		br = find_first_overlapping_range(&bc->ranges, &bi_iter);
		if (!br)
			return BLK_STS_IOERR;
		switch (br->type) {
		case TRIMMED:
			trimmed += bi_iter.bi_size;
			break;
		case UNCHANGED:
		case BACKUP:
		case SECTOR0_CURRENT:
			protected += bi_iter.bi_size;
			break;
		case MIRROR:
			mirror = true;
			break;
		default:
			/* CHANGED needs nothing; prepare_one_range rejects the rest. */
			break;
		}
		bi_iter.bi_sector += bi_iter.bi_size / SECTOR_SIZE;
		bi_iter.bi_size = bio_iter->bi_size
			- (bi_iter.bi_sector - bio_iter->bi_sector) * SECTOR_SIZE;
	}

	if (!protected && !mirror)
		return BLK_STS_OK;

	capacity = (bc->block_size - HEAD_TRAILER - sizeof(struct log_sector))
		/ sizeof(struct log_entry);
	if (WARN_ON(capacity < 2))
		return BLK_STS_IOERR;
	entries = DIV_ROUND_UP_ULL(protected, bc->block_size)
		+ DIV_ROUND_UP_ULL(trimmed, bc->block_size);
	/* add_log_entry rolls over when count reaches capacity; the new log
	 * then starts with the entry for the backed-up head. */
	count = bc->log_sector->count;
	while (entries) {
		u64 room = capacity > count ? capacity - count : 0;

		if (entries <= room)
			break;
		entries -= room;
		rollovers++;
		count = 1;
	}

	/* A mirror hit moves the mirror to one more trimmed block. */
	need = trimmed + protected + rollovers * bc->block_size
		+ (mirror ? bc->block_size : 0);
	if (need <= bc->trims_total)
		return BLK_STS_OK;

	DMERR_LIMIT("Write refused: sector %llu size %u needs %llu bytes (%llu rollovers), %llu free, log %u/%llu",
		    (unsigned long long)bio_iter->bi_sector, bio_iter->bi_size,
		    need, rollovers, bc->trims_total, bc->log_sector->count,
		    capacity);
	return BLK_STS_NOSPC;
}

static void bow_write(struct work_struct *work)
{
	struct write_work *ww = container_of(work, struct write_work, work);
	struct bow_context *bc = ww->bc;
	struct bio *bio = ww->bio;
	struct bvec_iter bi_iter = bio->bi_iter;
	unsigned int noio_flags;
	int ret = BLK_STS_OK;

	/* This bio waits for us. No allocation here may wait for its I/O. */
	noio_flags = memalloc_noio_save();
	mutex_lock(&bc->ranges_lock);
	if (bc->failed) {
		ret = BLK_STS_IOERR;
		goto unlock;
	}
	ret = reserve_write(bc, &bio->bi_iter);
	if (ret)
		goto unlock;
	do {
		ret = prepare_one_range(bc, &bi_iter);
		bi_iter.bi_sector += bi_iter.bi_size / SECTOR_SIZE;
		bi_iter.bi_size = bio->bi_iter.bi_size
			- (bi_iter.bi_sector - bio->bi_iter.bi_sector)
			  * SECTOR_SIZE;
	} while (!ret && bi_iter.bi_size);

unlock:
	if (ret)
		bc->refused++;
	mutex_unlock(&bc->ranges_lock);
	memalloc_noio_restore(noio_flags);

	if (!ret) {
		bio_set_dev(bio, bc->dev->bdev);
		submit_bio(bio);
	} else {
		DMERR_LIMIT("Write failure with error %d", -ret);
		bio->bi_status = ret;
		bio_endio(bio);
	}
}

static int queue_write(struct bow_context *bc, struct bio *bio)
{
	/* DM reserves this storage with the clone. It lives until bio_endio.
	 * Do not allocate here: -ENOMEM is not a valid DM map result. */
	struct bow_io_data *pd = dm_per_bio_data(bio, sizeof(*pd));
	struct write_work *ww = &pd->ww;

	INIT_WORK(&ww->work, bow_write);
	ww->bc = bc;
	ww->bio = bio;
	queue_work(bc->workqueue, &ww->work);
	return DM_MAPIO_SUBMITTED;
}

/*
 * Block-0 bio remapped to the live copy. Only the first block moves: DM core
 * trims the bio to it, and resubmits the rest of the original bio, which then
 * maps as a normal read or write. No split and no child bio here, so the map
 * path does not allocate and the parent bio completes as usual. Called with
 * ranges_lock held; the count below stops relocation and commit until the
 * remapped bio completes (dm_bow_end_io).
 */
static int handle_sector0(struct bow_context *bc, struct bio *bio)
{
	/*
	 * Only the first block moves to sector0. Do not split here: a split
	 * from the shared fs_bio_set in the map path can wait for ever when
	 * the pool is empty (it has no rescuer). DM core trims this bio to the
	 * first block and resubmits the rest of the original bio, without an
	 * allocation; the rest then maps as a normal write or read.
	 * DM core never passes REQ_PREFLUSH with data to map: it sends an empty
	 * flush first and requeues the data without REQ_PREFLUSH. Empty bios
	 * do not reach this function.
	 */
	struct bow_io_data *pd = dm_per_bio_data(bio, sizeof(*pd));

	if (bio->bi_iter.bi_size > bc->block_size)
		dm_accept_partial_bio(bio, bc->block_size >> SECTOR_SHIFT);

	bio->bi_iter.bi_sector = bc->log_sector->sector0;
	atomic_inc(&bc->sector0_inflight);
	pd->sector0 = true;
	return DM_MAPIO_REMAPPED;
}

/* Uncount a block-0 bio that handle_sector0 remapped. */
static int dm_bow_end_io(struct dm_target *ti, struct bio *bio,
			 blk_status_t *error)
{
	struct bow_context *bc = ti->private;
	struct bow_io_data *pd = dm_per_bio_data(bio, sizeof(*pd));

	if (pd->sector0 && atomic_dec_and_test(&bc->sector0_inflight))
		wake_up_var(&bc->sector0_inflight);
	return DM_ENDIO_DONE;
}

static int add_trim(struct bow_context *bc, struct bio *bio)
{
	struct bow_range *br;
	struct bvec_iter bi_iter;
	sector_t block_sectors = bc->block_size >> SECTOR_SHIFT;
	sector_t start = bio->bi_iter.bi_sector;
	sector_t end = bvec_top(&bio->bi_iter);

	DMDEBUG("add_trim: %llu, %u",
		(unsigned long long)bio->bi_iter.bi_sector,
		bio->bi_iter.bi_size);

	/*
	 * Only whole blocks can become free backup space: a backup overwrites
	 * the whole block. Block 0 holds the log head after activation and
	 * prepare_log needs it UNCHANGED, so it is never free.
	 */
	start = max_t(sector_t, round_up(start, block_sectors), block_sectors);
	end = round_down(end, block_sectors);
	if (start >= end) {
		bio_endio(bio);
		return DM_MAPIO_SUBMITTED;
	}
	bi_iter.bi_sector = start;
	bi_iter.bi_size = (end - start) << SECTOR_SHIFT;

	do {
		br = find_first_overlapping_range(&bc->ranges, &bi_iter);
		if (!br)
			return DM_MAPIO_KILL;

		switch (br->type) {
		case UNCHANGED:
			if (!split_range(bc, &br, &bi_iter))
				set_type(bc, &br, TRIMMED);
			break;

		case TRIMMED:
			/* Nothing to do */
			break;

		default:
			/* No other case is legal in TRIM state */
			WARN_ON(true);
			break;
		}

		bi_iter.bi_sector += bi_iter.bi_size / SECTOR_SIZE;
		bi_iter.bi_size = (end - bi_iter.bi_sector) << SECTOR_SHIFT;

	} while (bi_iter.bi_size);

	bio_endio(bio);
	return DM_MAPIO_SUBMITTED;
}

static int remove_trim(struct bow_context *bc, struct bio *bio)
{
	struct bow_range *br;
	struct bvec_iter bi_iter = bio->bi_iter;

	DMDEBUG("remove_trim: %llu, %u",
		(unsigned long long)bio->bi_iter.bi_sector,
		bio->bi_iter.bi_size);

	do {
		br = find_first_overlapping_range(&bc->ranges, &bi_iter);
		if (!br)
			return DM_MAPIO_KILL;

		switch (br->type) {
		case UNCHANGED:
			/* Nothing to do */
			break;

		case TRIMMED:
			/*
			 * Fail the write if the range cannot leave the trimmed
			 * list. A later backup could otherwise overwrite it.
			 */
			if (split_range(bc, &br, &bi_iter))
				return DM_MAPIO_KILL;
			set_type(bc, &br, UNCHANGED);
			break;

		default:
			/* No other case is legal in TRIM state */
			WARN_ON(true);
			break;
		}

		bi_iter.bi_sector += bi_iter.bi_size / SECTOR_SIZE;
		bi_iter.bi_size = bio->bi_iter.bi_size
			- (bi_iter.bi_sector - bio->bi_iter.bi_sector)
			  * SECTOR_SIZE;

	} while (bi_iter.bi_size);

	return DM_MAPIO_REMAPPED;
}

static int remap_unless_illegal_trim(struct bow_context *bc, struct bio *bio)
{
	if (!bc->forward_trims && bio_op(bio) == REQ_OP_DISCARD) {
		bio->bi_status = BLK_STS_NOTSUPP;
		bio_endio(bio);
		return DM_MAPIO_SUBMITTED;
	} else {
		bio_set_dev(bio, bc->dev->bdev);
		return DM_MAPIO_REMAPPED;
	}
}

/****** dm interface ******/

static int dm_bow_map(struct dm_target *ti, struct bio *bio)
{
	int ret = DM_MAPIO_REMAPPED;
	struct bow_context *bc = ti->private;
	unsigned int noio_flags;
	struct bow_io_data *pd = dm_per_bio_data(bio, sizeof(*pd));

	pd->sector0 = false;

	/* Fast path when already committed or when performing a read. */

	if (likely(bc->state.counter == COMMITTED))
		return remap_unless_illegal_trim(bc, bio);

	if (bio_data_dir(bio) == READ && bio->bi_iter.bi_sector != 0)
		return remap_unless_illegal_trim(bc, bio);

	/*
	 * Fall back to the slower path when we may be in TRIM/CHECKPOINT.
	 * Operations must wait for any pending state changes to complete.
	 * The caller may be in reclaim or writeback of this device, so no
	 * allocation under these locks may start or wait for I/O.
	 */

	noio_flags = memalloc_noio_save();
	mutex_lock(&bc->state_lock);

	if (atomic_read(&bc->state) != COMMITTED) {
		enum state state;

		mutex_lock(&bc->ranges_lock);
		state = atomic_read(&bc->state);
		if (bc->failed)
			ret = DM_MAPIO_KILL;
		else if (bio->bi_iter.bi_size == 0)
			ret = DM_MAPIO_REMAPPED;
		else if (state == TRIM) {
			if (bio_op(bio) == REQ_OP_DISCARD)
				ret = add_trim(bc, bio);
			else if (bio_data_dir(bio) == WRITE)
				ret = remove_trim(bc, bio);
			/* else pass-through */
		} else if (state == CHECKPOINT) {
			if (bio_op(bio) == REQ_OP_DISCARD) {
				/*
				 * Ignore discard requests in CHECKPOINT state,
				 * including ones that start at sector 0. Passing
				 * them through, or splitting them onto the live
				 * copy of block 0, would erase protected data.
				 * Complete the bio with success.
				 */
				bio_endio(bio);
				ret = DM_MAPIO_SUBMITTED;
			} else if (bio->bi_iter.bi_sector == 0)
				ret = handle_sector0(bc, bio);
			else if (bio_data_dir(bio) == WRITE)
				ret = queue_write(bc, bio);
			/* else pass-through */
		}
		/* else pass-through */
		mutex_unlock(&bc->ranges_lock);
	}

	mutex_unlock(&bc->state_lock);
	memalloc_noio_restore(noio_flags);

	if (ret == DM_MAPIO_REMAPPED)
		return remap_unless_illegal_trim(bc, bio);

	return ret;
}

static void dm_bow_tablestatus(struct dm_target *ti, char *result,
			       unsigned int maxlen)
{
	char *end = result + maxlen;
	struct bow_context *bc = ti->private;
	struct rb_node *i;
	int trimmed_list_length = 0;
	int trimmed_range_count = 0;
	struct bow_range *br;

	if (maxlen == 0)
		return;
	result[0] = 0;

	/* Writers change and free list entries and tree nodes under this lock. */
	mutex_lock(&bc->ranges_lock);
	list_for_each_entry(br, &bc->trimmed_list, trimmed_list)
		if (br->type == TRIMMED) {
			++trimmed_list_length;
		} else {
			scnprintf(result, end - result,
				  "ERROR: non-trimmed entry in trimmed_list");
			goto unlock;
		}

	if (!rb_first(&bc->ranges)) {
		scnprintf(result, end - result, "ERROR: Empty ranges");
		goto unlock;
	}

	if (container_of(rb_first(&bc->ranges), struct bow_range, node)
	    ->sector) {
		scnprintf(result, end - result,
			 "ERROR: First range does not start at sector 0");
		goto unlock;
	}

	for (i = rb_first(&bc->ranges); i; i = rb_next(i)) {
		struct bow_range *br = container_of(i, struct bow_range, node);

		result += scnprintf(result, end - result, "%s: %llu",
				    readable_type[br->type],
				    (unsigned long long)br->sector);
		if (result >= end)
			goto unlock;

		result += scnprintf(result, end - result, "\n");
		if (result >= end)
			goto unlock;

		if (br->type == TRIMMED)
			++trimmed_range_count;

		if (br->type == TOP) {
			if (br->sector != ti->len) {
				scnprintf(result, end - result,
					 "\nERROR: Top sector is incorrect");
			}

			if (&br->node != rb_last(&bc->ranges)) {
				scnprintf(result, end - result,
					  "\nERROR: Top sector is not last");
			}

			break;
		}

		if (!rb_next(i)) {
			scnprintf(result, end - result,
				  "\nERROR: Last range not of type TOP");
			goto unlock;
		}

		if (br->sector > range_top(br)) {
			scnprintf(result, end - result,
				  "\nERROR: sectors out of order");
			goto unlock;
		}
	}

	if (trimmed_range_count != trimmed_list_length)
		scnprintf(result, end - result,
			  "\nERROR: not all trimmed ranges in trimmed list");

unlock:
	mutex_unlock(&bc->ranges_lock);
}

static void dm_bow_status(struct dm_target *ti, status_type_t type,
			  unsigned int status_flags, char *result,
			  unsigned int maxlen)
{
	struct bow_context *bc = ti->private;

	switch (type) {
	case STATUSTYPE_INFO:
		/* The range dump is diagnostic output, not the table line. */
		dm_bow_tablestatus(ti, result, maxlen);
		break;

	case STATUSTYPE_IMA:
		if (maxlen)
			result[0] = 0;
		break;

	case STATUSTYPE_TABLE:
		/*
		 * The constructor arguments, so that dmsetup table output
		 * loads again: the lower device as major:minor, then the
		 * optional block_size. The table line adds start and length.
		 */
		snprintf(result, maxlen, "%u:%u 1 block_size:%u",
			 MAJOR(bc->dev->bdev->bd_dev),
			 MINOR(bc->dev->bdev->bd_dev), bc->block_size);
		break;
	}
}

static int dm_bow_iterate_devices(struct dm_target *ti,
				  iterate_devices_callout_fn fn, void *data)
{
	struct bow_context *bc = ti->private;

	return fn(ti, bc->dev, 0, ti->len, data);
}

static struct target_type bow_target = {
	.name   = "bow",
	.version = {1, 2, 0},
	/* Absolute sectors 0..ti->len: the only target in its table. */
	.features = DM_TARGET_SINGLETON | DM_TARGET_PASSES_CRYPTO |
		    DM_TARGET_ALWAYS_WRITEABLE,
	.module = THIS_MODULE,
	.ctr    = dm_bow_ctr,
	.preresume = dm_bow_preresume,
	.postsuspend = dm_bow_postsuspend,
	.resume = dm_bow_resume,
	.dtr    = dm_bow_dtr,
	.map    = dm_bow_map,
	.end_io = dm_bow_end_io,
	.status = dm_bow_status,
	/*
	 * No prepare_ioctl: DM answers -ENOTTY to every lower-driver ioctl
	 * (SG_IO, MMC_IOC_CMD, NVMe, loop) and to a persistent reservation
	 * clear, in every state. Such a command can write, erase or replace
	 * the lower device behind the ranges and the log, and its number
	 * does not say whether it does. The product sends none through bow.
	 * Generic block ioctls (BLKDISCARD, BLKZEROOUT, size queries) are
	 * handled on the bow device and reach dm_bow_map as bios.
	 */
	.iterate_devices = dm_bow_iterate_devices,
	.io_hints = dm_bow_io_hints,
};

static int __init dm_bow_init(void)
{
	int r = dm_register_target(&bow_target);

	if (r < 0)
		DMERR("registering bow failed %d", r);
	return r;
}

static void dm_bow_exit(void)
{
	dm_unregister_target(&bow_target);
}

MODULE_DESCRIPTION("Block-level checkpoint target (Telosnex fork of Android dm-bow)");
MODULE_LICENSE("GPL");

module_init(dm_bow_init);
module_exit(dm_bow_exit);
