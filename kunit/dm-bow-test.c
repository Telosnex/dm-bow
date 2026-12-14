// SPDX-License-Identifier: GPL-2.0
/*
 * Built instead of dm-bow.o in the disposable KUnit kernel only.
 *
 * This file includes the driver source, so tests can call its static
 * functions. Each task adds its tests in suites/<id>.c. run.dart includes
 * every file in suites/ at the end of this file. Give each suite, case and
 * helper a unique name with its task prefix, for example d02_.
 */
#include <kunit/static_stub.h>
#include <linux/bio.h>
#include <linux/slab.h>
#include <linux/dm-bufio.h>
#include <linux/workqueue.h>
#include <linux/blkdev.h>
#include <linux/kobject.h>
#include <linux/sched/mm.h>

/* dm_accept_partial_bio is declared in the private drivers/md header. */
#include "dm.h"

static void *bow_alloc(size_t size, gfp_t flags)
{
	KUNIT_STATIC_STUB_REDIRECT(bow_alloc, size, flags);
	return kzalloc(size, flags);
}

/* D06: bio_split fault point. */
static struct bio *bow_bio_split(struct bio *bio, int sectors, gfp_t gfp,
				 struct bio_set *bs)
{
	KUNIT_STATIC_STUB_REDIRECT(bow_bio_split, bio, sectors, gfp, bs);
	return bio_split(bio, sectors, gfp, bs);
}

/* D11: DM core splits bios that start at sector 0. A bare test bio has no
 * DM clone around it, so tests must stub this redirect.
 */
static void bow_accept_partial_bio(struct bio *bio, unsigned int n_sectors)
{
	KUNIT_STATIC_STUB_REDIRECT(bow_accept_partial_bio, bio, n_sectors);
	dm_accept_partial_bio(bio, n_sectors);
}

/* D03 buffer-I/O redirects. Unstubbed calls use the real dm-bufio API. */
static void *d03_bufio_read(struct dm_bufio_client *c, sector_t block,
			   struct dm_buffer **bp)
{
	KUNIT_STATIC_STUB_REDIRECT(d03_bufio_read, c, block, bp);
	return dm_bufio_read(c, block, bp);
}

static void *d03_bufio_new(struct dm_bufio_client *c, sector_t block,
			  struct dm_buffer **bp)
{
	KUNIT_STATIC_STUB_REDIRECT(d03_bufio_new, c, block, bp);
	return dm_bufio_new(c, block, bp);
}

static void d03_bufio_release(struct dm_buffer *b)
{
	KUNIT_STATIC_STUB_REDIRECT(d03_bufio_release, b);
	dm_bufio_release(b);
}

static void d03_bufio_mark_dirty(struct dm_buffer *b)
{
	KUNIT_STATIC_STUB_REDIRECT(d03_bufio_mark_dirty, b);
	dm_bufio_mark_buffer_dirty(b);
}

static void d03_bufio_forget(struct dm_bufio_client *c, sector_t block)
{
	KUNIT_STATIC_STUB_REDIRECT(d03_bufio_forget, c, block);
	dm_bufio_forget(c, block);
}

static int d03_bufio_flush(struct dm_bufio_client *c)
{
	KUNIT_STATIC_STUB_REDIRECT(d03_bufio_flush, c);
	return dm_bufio_write_dirty_buffers(c);
}

/* Driver activation's direct 512-byte write bypasses dm-bufio. */
static int bow_test_submit_bio_wait(struct bio *bio)
{
	KUNIT_STATIC_STUB_REDIRECT(bow_test_submit_bio_wait, bio);
	return 0;
}

static int bow_test_bufio_issue_flush(struct dm_bufio_client *c)
{
	KUNIT_STATIC_STUB_REDIRECT(bow_test_bufio_issue_flush, c);
	return 0;
}

/* D11 redirects: bio submission and the sysfs directory. The driver calls
 * kobject_add with one name argument, so the redirect takes exactly one.
 */
static void d11_submit_bio(struct bio *bio)
{
	KUNIT_STATIC_STUB_REDIRECT(d11_submit_bio, bio);
	submit_bio(bio);
}

static int d11_kobject_add(struct kobject *kobj, struct kobject *parent,
			   const char *fmt, const char *name)
{
	KUNIT_STATIC_STUB_REDIRECT(d11_kobject_add, kobj, parent, fmt, name);
	return kobject_add(kobj, parent, fmt, name);
}

/* Keep the driver's static helpers private. Only this translation unit
 * redirects its allocations, and only tests with an active stub fail one.
 */
#pragma push_macro("kzalloc")
#undef kzalloc
#define kzalloc(size, flags) bow_alloc(size, flags)
/* Constructor fault points. Keep redirects scoped to the driver include. */
static struct dm_bufio_client *bow_test_bufio_create(struct block_device *bdev,
		unsigned int block_size, unsigned int reserved_buffers,
		unsigned int aux_size, void (*alloc_callback)(struct dm_buffer *),
		void (*write_callback)(struct dm_buffer *), unsigned int flags)
{
	KUNIT_STATIC_STUB_REDIRECT(bow_test_bufio_create, bdev, block_size,
				   reserved_buffers, aux_size, alloc_callback,
				   write_callback, flags);
	return dm_bufio_client_create(bdev, block_size, reserved_buffers,
				      aux_size, alloc_callback, write_callback, flags);
}

static struct workqueue_struct *bow_test_workqueue_create(const char *name,
						   unsigned int flags, int max_active)
{
	KUNIT_STATIC_STUB_REDIRECT(bow_test_workqueue_create, name, flags,
				   max_active);
	return alloc_workqueue("%s", flags, max_active, name);
}

#pragma push_macro("dm_bufio_client_create")
#pragma push_macro("alloc_workqueue")
#undef dm_bufio_client_create
#undef alloc_workqueue
#define dm_bufio_client_create bow_test_bufio_create
#define alloc_workqueue bow_test_workqueue_create
#define dm_bufio_read d03_bufio_read
#define dm_bufio_new d03_bufio_new
#define dm_bufio_release d03_bufio_release
#define dm_bufio_mark_buffer_dirty d03_bufio_mark_dirty
#define dm_bufio_forget d03_bufio_forget
#define dm_bufio_write_dirty_buffers d03_bufio_flush
#define submit_bio d11_submit_bio
#define submit_bio_wait bow_test_submit_bio_wait
#define dm_bufio_issue_flush bow_test_bufio_issue_flush
#define kobject_add(kobj, parent, fmt, name) \
	d11_kobject_add(kobj, parent, fmt, name)
#pragma push_macro("bio_split")
#undef bio_split
#define bio_split bow_bio_split
#define dm_accept_partial_bio bow_accept_partial_bio
#include "dm-bow.c"
#undef dm_accept_partial_bio
#pragma pop_macro("bio_split")
#undef kobject_add
#undef dm_bufio_issue_flush
#undef submit_bio_wait
#undef submit_bio
#undef dm_bufio_write_dirty_buffers
#undef dm_bufio_forget
#undef dm_bufio_mark_buffer_dirty
#undef dm_bufio_release
#undef dm_bufio_new
#undef dm_bufio_read
#pragma pop_macro("alloc_workqueue")
#pragma pop_macro("dm_bufio_client_create")
#pragma pop_macro("kzalloc")

/* Shared fixture: an 8-block device with blocks 1-6 trimmed. */
#define BLOCK_BYTES 4096
#define SECTORS_PER_TEST_BLOCK (BLOCK_BYTES / SECTOR_SIZE)
#define TEST_BLOCKS 8
#define INITIAL_FREE GENMASK(6, 1)

struct trim_fixture {
	struct bow_context bc;
	struct dm_dev dev;
	int allocations_left;
};

static struct bvec_iter blocks(unsigned int first, unsigned int count)
{
	return (struct bvec_iter) {
		.bi_sector = first * SECTORS_PER_TEST_BLOCK,
		.bi_size = count * BLOCK_BYTES,
	};
}

static void discard(struct kunit *test, unsigned int first, unsigned int count)
{
	struct trim_fixture *f = test->priv;
	struct bio bio;

	bio_init(&bio, NULL, NULL, 0, REQ_OP_DISCARD);
	bio.bi_iter = blocks(first, count);
	KUNIT_EXPECT_EQ(test, add_trim(&f->bc, &bio), DM_MAPIO_SUBMITTED);
	bio_uninit(&bio);
}

static int write_blocks(struct kunit *test, unsigned int first, unsigned int count)
{
	struct trim_fixture *f = test->priv;
	struct bio bio;
	int ret;

	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(first, count);
	ret = remove_trim(&f->bc, &bio);
	bio_uninit(&bio);
	return ret;
}

static int trim_init(struct kunit *test)
{
	struct trim_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	struct bow_range *top, *first;

	if (!f)
		return -ENOMEM;
	test->priv = f;
	/* The driver can merge and kfree these nodes during the test. */
	top = kzalloc(sizeof(*top), GFP_KERNEL);
	first = kzalloc(sizeof(*first), GFP_KERNEL);
	if (!top || !first) {
		kfree(first);
		kfree(top);
		return -ENOMEM;
	}
	f->bc.dev = &f->dev;
	f->bc.logical_block_size = SECTOR_SIZE;
	f->bc.block_size = BLOCK_BYTES;
	f->bc.block_shift = ilog2(BLOCK_BYTES);
	INIT_LIST_HEAD(&f->bc.trimmed_list);
	top->type = TOP;
	top->sector = TEST_BLOCKS * SECTORS_PER_TEST_BLOCK;
	rb_link_node(&top->node, NULL, &f->bc.ranges.rb_node);
	rb_insert_color(&top->node, &f->bc.ranges);
	first->type = UNCHANGED;
	add_before(&f->bc.ranges, first, top);
	discard(test, 1, 6);
	return 0;
}

static void trim_exit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct rb_node *node;

	while ((node = rb_first(&f->bc.ranges))) {
		rb_erase(node, &f->bc.ranges);
		kfree(rb_entry(node, struct bow_range, node));
	}
}

/* Each bit describes a 4 KiB block. Check membership, not just byte counts. */
static unsigned long block_mask(struct bow_range *br)
{
	return GENMASK(range_top(br) / SECTORS_PER_TEST_BLOCK - 1,
		       br->sector / SECTORS_PER_TEST_BLOCK);
}

static void expect_free(struct kunit *test, unsigned long expected)
{
	struct trim_fixture *f = test->priv;
	struct bow_context *bc = &f->bc;
	struct rb_node *node;
	struct bow_range *br;
	unsigned long tree = 0, list = 0;
	int previous = INVALID;

	for (node = rb_first(&bc->ranges); node; node = rb_next(node)) {
		br = rb_entry(node, struct bow_range, node);
		KUNIT_EXPECT_NE(test, br->type, INVALID);
		KUNIT_EXPECT_NE(test, br->type, previous);
		previous = br->type;
		if (br->type == TOP)
			break;
		KUNIT_ASSERT_LT(test, br->sector, range_top(br));
		if (br->type == TRIMMED)
			tree |= block_mask(br);
	}
	KUNIT_EXPECT_EQ(test, previous, TOP);
	list_for_each_entry(br, &bc->trimmed_list, trimmed_list) {
		KUNIT_ASSERT_EQ(test, br->type, TRIMMED);
		KUNIT_ASSERT_EQ(test, list & block_mask(br), 0UL);
		list |= block_mask(br);
	}
	KUNIT_EXPECT_EQ(test, tree, expected);
	KUNIT_EXPECT_EQ(test, list, expected);
	KUNIT_EXPECT_EQ(test, bc->trims_total, hweight_long(expected) * BLOCK_BYTES);
}

#include "suites.inc"
