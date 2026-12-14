// SPDX-License-Identifier: GPL-2.0
/*
 * D05: live block-0 relocation and log rollover failures.
 *
 * After activation the fixture has: block 0 = head, block 1 = live block 0
 * (SECTOR0_CURRENT), block 2 = backup of block 0, blocks 3-6 free, block 7
 * unchanged. The disk model keeps a separate cache, so a stale cached copy
 * or an unflushed buffer does not count as disk contents.
 */

#include <linux/delay.h>
#include <linux/kthread.h>

#define D05_LIVE 1
#define D05_LIVE_BYTE 0xa4
#define D05_NEW_BYTE 0x5b
#define D05_MAX_HEADS 8
#define D05_MAX_BIOS 4

struct d05_head {
	u32 sequence, count;
	sector_t sector0;
};

struct d05_disk {
	struct dm_dev dev;
	unsigned int reads, news, flushes;
	unsigned int fail_read, fail_new, fail_flush;
	unsigned long dirty, cached;
	unsigned int block_reads[TEST_BLOCKS];
	unsigned int nheads;
	struct d05_head heads[D05_MAX_HEADS];
	unsigned int nbios;
	struct bio *bios[D05_MAX_BIOS];
	unsigned int completions;
	u8 disk[TEST_BLOCKS][BLOCK_BYTES];
	u8 cache[TEST_BLOCKS][BLOCK_BYTES];
	u8 log[BLOCK_BYTES];
};

static struct d05_disk *d05_disk(void)
{
	struct trim_fixture *f = kunit_get_current_test()->priv;

	return (void *)f->bc.bufio;
}

static void *d05_new(struct dm_bufio_client *c, sector_t block,
		     struct dm_buffer **bp)
{
	struct d05_disk *d = (void *)c;

	*bp = NULL;
	if (++d->news == d->fail_new || block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	set_bit(block, &d->cached);
	*bp = (void *)d->cache[block];
	return d->cache[block];
}

static void *d05_read(struct dm_bufio_client *c, sector_t block,
		      struct dm_buffer **bp)
{
	struct d05_disk *d = (void *)c;

	*bp = NULL;
	if (++d->reads == d->fail_read || block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	d->block_reads[block]++;
	/* A cached buffer is returned as is, even if the disk changed. */
	if (!test_and_set_bit(block, &d->cached))
		memcpy(d->cache[block], d->disk[block], BLOCK_BYTES);
	*bp = (void *)d->cache[block];
	return d->cache[block];
}

static unsigned int d05_block(struct dm_buffer *b)
{
	return ((u8 *)b - &d05_disk()->cache[0][0]) / BLOCK_BYTES;
}

static void d05_dirty(struct dm_buffer *b)
{
	set_bit(d05_block(b), &d05_disk()->dirty);
}

static void d05_release(struct dm_buffer *b) { }

static void d05_forget(struct dm_bufio_client *c, sector_t block)
{
	struct d05_disk *d = (void *)c;

	if (block < TEST_BLOCKS && !(d->dirty & BIT(block)))
		clear_bit(block, &d->cached);
}

static int d05_flush(struct dm_bufio_client *c)
{
	struct d05_disk *d = (void *)c;
	unsigned int block;

	/* A failed flush writes nothing; the buffers stay dirty. */
	if (++d->flushes == d->fail_flush)
		return -EIO;
	for_each_set_bit(block, &d->dirty, TEST_BLOCKS)
		memcpy(d->disk[block], d->cache[block], BLOCK_BYTES);
	if (d->dirty & BIT(0) && d->nheads < D05_MAX_HEADS) {
		struct log_sector *ls = (void *)d->disk[0];

		d->heads[d->nheads++] = (struct d05_head) {
			.sequence = ls->sequence,
			.count = ls->count,
			.sector0 = ls->sector0,
		};
	}
	d->dirty = 0;
	return 0;
}

/* Trim like DM core does, without a real DM clone (no len_ptr here). */
static void d05_accept_partial(struct bio *bio, unsigned int n_sectors)
{
	bio->bi_iter.bi_size = n_sectors << SECTOR_SHIFT;
}

/* Lower bios are captured and stay in flight until the test ends them. */
static void d05_submit(struct bio *bio)
{
	struct d05_disk *d = d05_disk();

	if (d->nbios < D05_MAX_BIOS)
		d->bios[d->nbios++] = bio;
	else
		KUNIT_FAIL(kunit_get_current_test(), "too many lower bios");
}

static void d05_endio(struct bio *bio)
{
	d05_disk()->completions++;
}

static int d05_init(struct kunit *test)
{
	struct d05_disk *d;
	struct trim_fixture *f;
	int ret = trim_init(test);

	if (ret)
		return ret;
	f = test->priv;
	d = kunit_kzalloc(test, sizeof(*d), GFP_KERNEL);
	if (!d) {
		trim_exit(test);
		return -ENOMEM;
	}
	mutex_init(&f->bc.state_lock);
	mutex_init(&f->bc.ranges_lock);
	f->bc.workqueue = alloc_ordered_workqueue("d05_bow", 0);
	if (!f->bc.workqueue) {
		trim_exit(test);
		return -ENOMEM;
	}
	f->bc.bufio = (void *)d;
	f->bc.log_sector = (void *)d->log;
	f->bc.dev = &d->dev;
	f->bc.forward_trims = true;
	memset(d->disk[0], D05_LIVE_BYTE, BLOCK_BYTES);

	kunit_activate_static_stub(test, d03_bufio_new, d05_new);
	kunit_activate_static_stub(test, d03_bufio_read, d05_read);
	kunit_activate_static_stub(test, d03_bufio_release, d05_release);
	kunit_activate_static_stub(test, d03_bufio_mark_dirty, d05_dirty);
	kunit_activate_static_stub(test, d03_bufio_forget, d05_forget);
	kunit_activate_static_stub(test, d03_bufio_flush, d05_flush);
	kunit_activate_static_stub(test, d11_submit_bio, d05_submit);
	kunit_activate_static_stub(test, bow_accept_partial_bio,
				   d05_accept_partial);
	return 0;
}

static void d05_exit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	destroy_workqueue(f->bc.workqueue);
	trim_exit(test);
}

static struct bow_context *d05_bc(struct kunit *test)
{
	return &((struct trim_fixture *)test->priv)->bc;
}

static struct log_sector *d05_disk_head(struct d05_disk *d)
{
	return (void *)d->disk[0];
}

/* Activate, then reset the counters so faults count from here. */
static void d05_activate(struct kunit *test)
{
	struct bow_context *bc = d05_bc(test);
	struct d05_disk *d = d05_disk();

	KUNIT_ASSERT_EQ(test, state_store(&bc->kobj_holder.kobj, NULL, "1", 1), 1);
	KUNIT_ASSERT_EQ(test, bc->log_sector->sector0,
			(sector_t)D05_LIVE * SECTORS_PER_TEST_BLOCK);
	KUNIT_ASSERT_EQ(test, d->disk[D05_LIVE][0], D05_LIVE_BYTE);
	d->reads = d->news = d->flushes = d->nheads = 0;
	memset(d->block_reads, 0, sizeof(d->block_reads));
}

static int d05_prepare(struct kunit *test, unsigned int block)
{
	struct bow_context *bc = d05_bc(test);
	struct bvec_iter it = blocks(block, 1);
	int ret;

	mutex_lock(&bc->ranges_lock);
	ret = prepare_one_range(bc, &it);
	mutex_unlock(&bc->ranges_lock);
	return ret;
}

/* Fill the in-memory head so the next entry needs a rollover. */
static void d05_fill_log(struct kunit *test)
{
	d05_bc(test)->log_sector->count =
		(BLOCK_BYTES - sizeof(struct log_sector)) /
		sizeof(struct log_entry);
}

static void d05_expect_blocked(struct kunit *test)
{
	struct bow_context *bc = d05_bc(test);
	struct dm_target ti = { .private = bc };
	struct bio bio;

	KUNIT_EXPECT_TRUE(test, bc->failed);
	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(0, 1);
	KUNIT_EXPECT_EQ(test, dm_bow_map(&ti, &bio), DM_MAPIO_KILL);
	bio_uninit(&bio);
	bio_init(&bio, NULL, NULL, 0, REQ_OP_READ);
	bio.bi_iter = blocks(0, 1);
	KUNIT_EXPECT_EQ(test, dm_bow_map(&ti, &bio), DM_MAPIO_KILL);
	bio_uninit(&bio);
	KUNIT_EXPECT_LT(test, state_store(&bc->kobj_holder.kobj, NULL, "2", 1), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), CHECKPOINT);
}

/*
 * The head on disk after any stop must be recoverable: a valid head whose
 * sector0 holds the live block 0, and whose first entry links to an exact
 * copy of the previous head after a rollover.
 */
static void d05_expect_recoverable(struct kunit *test, const u8 *old_head)
{
	struct d05_disk *d = d05_disk();
	struct log_sector *ls = d05_disk_head(d);
	unsigned int live = ls->sector0 / SECTORS_PER_TEST_BLOCK;

	KUNIT_EXPECT_EQ(test, ls->magic, MAGIC);
	KUNIT_ASSERT_LT(test, live, TEST_BLOCKS);
	KUNIT_EXPECT_GT(test, live, 0U);
	KUNIT_EXPECT_EQ(test, d->disk[live][0], D05_LIVE_BYTE);
	KUNIT_EXPECT_EQ(test, d->disk[live][BLOCK_BYTES - 1], D05_LIVE_BYTE);
	if (ls->sequence == 0) {
		KUNIT_EXPECT_EQ(test, memcmp(d->disk[0], old_head, BLOCK_BYTES), 0);
	} else {
		struct log_entry *link = &ls->entries[0];
		unsigned int copy = link->dest / SECTORS_PER_TEST_BLOCK;
		u32 crc = 0;

		KUNIT_EXPECT_EQ(test, link->source, 0ULL);
		KUNIT_ASSERT_LT(test, copy, TEST_BLOCKS);
		KUNIT_EXPECT_EQ(test, memcmp(d->disk[copy], old_head, BLOCK_BYTES), 0);
		crc = crc32(0, d->disk[copy], BLOCK_BYTES);
		KUNIT_EXPECT_EQ(test, link->checksum, crc);
	}
}

/* Wave 1 finding: the head that logs the move named the old block. */
static void d05_relocation_head_names_new_block(struct kunit *test)
{
	struct bow_context *bc = d05_bc(test);
	struct d05_disk *d = d05_disk();
	struct log_sector *ls = d05_disk_head(d);

	d05_activate(test);
	KUNIT_ASSERT_EQ(test, d05_prepare(test, D05_LIVE), BLK_STS_OK);
	KUNIT_EXPECT_FALSE(test, bc->failed);
	KUNIT_EXPECT_EQ(test, bc->log_sector->sector0,
			(sector_t)3 * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, ls->count, 2U);
	KUNIT_EXPECT_EQ(test, ls->entries[1].source,
			(u64)D05_LIVE * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, ls->entries[1].dest, 3ULL * SECTORS_PER_TEST_BLOCK);
	/* The persisted head must name the new live block. */
	KUNIT_EXPECT_EQ(test, ls->sector0, (sector_t)3 * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, d->disk[3][0], D05_LIVE_BYTE);
	/* The copy was read from the disk, and no cached copy survives. */
	KUNIT_EXPECT_EQ(test, d->block_reads[D05_LIVE], 1U);
	KUNIT_EXPECT_EQ(test, d->cached & (BIT(D05_LIVE) | BIT(3)), 0UL);
}

/* A rollover head must not name the new block; the final head must. */
static void d05_relocation_rollover_order(struct kunit *test)
{
	struct d05_disk *d = d05_disk();
	u8 *old_head = kunit_kzalloc(test, BLOCK_BYTES, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, old_head);
	d05_activate(test);
	d05_fill_log(test);
	memcpy(old_head, d->disk[0], BLOCK_BYTES);
	KUNIT_ASSERT_EQ(test, d05_prepare(test, D05_LIVE), BLK_STS_OK);
	KUNIT_ASSERT_EQ(test, d->nheads, 2U);
	KUNIT_EXPECT_EQ(test, d->heads[0].sequence, 1U);
	KUNIT_EXPECT_EQ(test, d->heads[0].count, 1U);
	KUNIT_EXPECT_EQ(test, d->heads[0].sector0,
			(sector_t)D05_LIVE * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, d->heads[1].sequence, 1U);
	KUNIT_EXPECT_EQ(test, d->heads[1].count, 2U);
	KUNIT_EXPECT_EQ(test, d->heads[1].sector0,
			(sector_t)3 * SECTORS_PER_TEST_BLOCK);
	/* The rollover copy of the old head went to block 4. */
	KUNIT_EXPECT_EQ(test, d05_disk_head(d)->entries[0].dest,
			4ULL * SECTORS_PER_TEST_BLOCK);
	d05_expect_recoverable(test, old_head);
}

enum d05_fault { D05_READ, D05_NEW, D05_FLUSH };

/*
 * Fail the nth read, new buffer or flush during a backup that needs a log
 * rollover. The write must fail, latch the context and leave a recoverable
 * head on disk. source is block 7 (unchanged) or the live block 0 copy.
 */
static void d05_rollover_fault(struct kunit *test, unsigned int source,
			       enum d05_fault fault, unsigned int n)
{
	struct d05_disk *d = d05_disk();
	u8 *old_head = kunit_kzalloc(test, BLOCK_BYTES, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, old_head);
	memset(d->disk[7], 0x77, BLOCK_BYTES);
	d05_activate(test);
	d05_fill_log(test);
	memcpy(old_head, d->disk[0], BLOCK_BYTES);
	if (fault == D05_READ)
		d->fail_read = n;
	else if (fault == D05_NEW)
		d->fail_new = n;
	else
		d->fail_flush = n;
	KUNIT_EXPECT_NE(test, d05_prepare(test, source), BLK_STS_OK);
	d05_expect_recoverable(test, old_head);
	KUNIT_EXPECT_EQ(test, d->disk[7][0], 0x77);
	d05_expect_blocked(test);
}

/* Order of I/O with a rollover: read source, new copy, flush (1); read
 * head, new copy, flush (2); new head, flush (3); new head, flush (4). */
static void d05_rollover_source_read(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_READ, 1);
}

static void d05_rollover_head_read(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_READ, 2);
}

static void d05_rollover_copy_new(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_NEW, 2);
}

static void d05_rollover_copy_flush(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_FLUSH, 2);
}

static void d05_rollover_head_new(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_NEW, 3);
}

static void d05_rollover_head_flush(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_FLUSH, 3);
}

static void d05_rollover_entry_new(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_NEW, 4);
}

static void d05_rollover_entry_flush(struct kunit *test)
{
	d05_rollover_fault(test, 7, D05_FLUSH, 4);
}

static void d05_relocation_copy_flush(struct kunit *test)
{
	d05_rollover_fault(test, D05_LIVE, D05_FLUSH, 1);
}

static void d05_relocation_rollover_copy_flush(struct kunit *test)
{
	d05_rollover_fault(test, D05_LIVE, D05_FLUSH, 2);
}

static void d05_relocation_rollover_head_flush(struct kunit *test)
{
	d05_rollover_fault(test, D05_LIVE, D05_FLUSH, 3);
}

static void d05_relocation_entry_flush(struct kunit *test)
{
	d05_rollover_fault(test, D05_LIVE, D05_FLUSH, 4);
}

static void d05_relocation_entry_new(struct kunit *test)
{
	d05_rollover_fault(test, D05_LIVE, D05_NEW, 4);
}

/* ---- A second relocation in one trial ---- */

/* The first write to the live block moves it from block 1 to block 3. */
static void d05_first_move(struct kunit *test)
{
	d05_activate(test);
	KUNIT_ASSERT_EQ(test, d05_prepare(test, D05_LIVE), BLK_STS_OK);
	KUNIT_ASSERT_EQ(test, d05_bc(test)->log_sector->sector0,
			(sector_t)3 * SECTORS_PER_TEST_BLOCK);
}

/*
 * A write to the new live block moves it again, to block 4. The copy must
 * hold the block-0 data written to block 3 after the first move, the head
 * must name block 4, and both moves stay in the log, unchecked.
 */
static void d05_second_relocation(struct kunit *test)
{
	struct bow_context *bc = d05_bc(test);
	struct d05_disk *d = d05_disk();
	struct log_sector *ls = d05_disk_head(d);

	d05_first_move(test);
	/* A block-0 write that landed on block 3 after the first move. */
	memset(d->disk[3], D05_NEW_BYTE, BLOCK_BYTES);
	KUNIT_ASSERT_EQ(test, d05_prepare(test, 3), BLK_STS_OK);
	KUNIT_EXPECT_FALSE(test, bc->failed);
	KUNIT_EXPECT_EQ(test, bc->log_sector->sector0,
			(sector_t)4 * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, ls->sector0, (sector_t)4 * SECTORS_PER_TEST_BLOCK);
	KUNIT_ASSERT_EQ(test, ls->count, 3U);
	KUNIT_EXPECT_EQ(test, ls->entries[1].source,
			(u64)D05_LIVE * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, ls->entries[1].dest, 3ULL * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, ls->entries[2].source, 3ULL * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, ls->entries[2].dest, 4ULL * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, ls->entries[1].size, BLOCK_BYTES | ENTRY_UNCHECKED);
	KUNIT_EXPECT_EQ(test, ls->entries[2].size, BLOCK_BYTES | ENTRY_UNCHECKED);
	KUNIT_EXPECT_EQ(test, ls->entries[2].checksum, 0U);
	KUNIT_EXPECT_EQ(test, d->disk[4][0], D05_NEW_BYTE);
	KUNIT_EXPECT_EQ(test, d->disk[4][BLOCK_BYTES - 1], D05_NEW_BYTE);
	KUNIT_EXPECT_EQ(test, d->cached & (BIT(3) | BIT(4)), 0UL);
	/* The commit writes the data of the second live block to block 0. */
	KUNIT_EXPECT_EQ(test, state_store(&bc->kobj_holder.kobj, NULL, "2", 1), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), COMMITTED);
	KUNIT_EXPECT_EQ(test, d->disk[0][0], D05_NEW_BYTE);
	KUNIT_EXPECT_EQ(test, d->disk[0][BLOCK_BYTES - 1], D05_NEW_BYTE);
}

/*
 * Fail the nth read or flush of the second move, with or without a log
 * rollover. The write must fail, latch the context and leave a head that
 * names an intact live block.
 */
static void d05_second_fault(struct kunit *test, bool rollover,
			     enum d05_fault fault, unsigned int n)
{
	struct d05_disk *d = d05_disk();
	u8 *old_head = kunit_kzalloc(test, BLOCK_BYTES, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, old_head);
	memset(d->disk[7], 0x77, BLOCK_BYTES);
	d05_first_move(test);
	if (rollover)
		d05_fill_log(test);
	memcpy(old_head, d->disk[0], BLOCK_BYTES);
	d->reads = d->news = d->flushes = d->nheads = 0;
	if (fault == D05_READ)
		d->fail_read = n;
	else if (fault == D05_NEW)
		d->fail_new = n;
	else
		d->fail_flush = n;
	KUNIT_EXPECT_NE(test, d05_prepare(test, 3), BLK_STS_OK);
	d05_expect_recoverable(test, old_head);
	KUNIT_EXPECT_EQ(test, d->disk[7][0], 0x77);
	d05_expect_blocked(test);
}

static void d05_second_source_read(struct kunit *test)
{
	d05_second_fault(test, false, D05_READ, 1);
}

static void d05_second_copy_flush(struct kunit *test)
{
	d05_second_fault(test, false, D05_FLUSH, 1);
}

static void d05_second_entry_flush(struct kunit *test)
{
	d05_second_fault(test, false, D05_FLUSH, 2);
}

static void d05_second_rollover_copy_flush(struct kunit *test)
{
	d05_second_fault(test, true, D05_FLUSH, 1);
}

static void d05_second_rollover_head_copy_flush(struct kunit *test)
{
	d05_second_fault(test, true, D05_FLUSH, 2);
}

static void d05_second_rollover_head_flush(struct kunit *test)
{
	d05_second_fault(test, true, D05_FLUSH, 3);
}

static void d05_second_rollover_entry_flush(struct kunit *test)
{
	d05_second_fault(test, true, D05_FLUSH, 4);
}

static void d05_second_rollover_entry_new(struct kunit *test)
{
	d05_second_fault(test, true, D05_NEW, 4);
}

/* ---- Block-0 I/O in flight during relocation and commit ---- */

/*
 * Lay out a bio as DM does: per-bio data, then the target I/O, whose clone
 * is the bio. The driver's dm_per_bio_data() then finds ww.
 */
struct d05_bio {
	struct bio_vec vec[2];
	struct bow_io_data pd;
	struct dm_target_io tio;
};

#define D05_BIO(b) (&(b)->tio.clone)

static struct d05_bio *d05_bio(struct kunit *test, enum req_op op,
			       unsigned int first, unsigned int count)
{
	struct d05_bio *b = kunit_kzalloc(test, sizeof(*b), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, b);
	KUNIT_ASSERT_LE(test, count, ARRAY_SIZE(b->vec));
	/* Real segments: bio_split advances through them. */
	bio_init(D05_BIO(b), NULL, b->vec, ARRAY_SIZE(b->vec), op);
	for (i = 0; i < count; i++)
		__bio_add_page(D05_BIO(b), ZERO_PAGE(0), BLOCK_BYTES, 0);
	D05_BIO(b)->bi_iter.bi_sector = first * SECTORS_PER_TEST_BLOCK;
	D05_BIO(b)->bi_end_io = d05_endio;
	KUNIT_ASSERT_PTR_EQ(test, dm_per_bio_data(D05_BIO(b),
						  sizeof(struct bow_io_data)),
			    (void *)&b->pd);
	return b;
}

/*
 * Run driver code on another thread with this test's stubs. Workqueue
 * workers have no KUnit context, so the stubs would not apply there.
 */
struct d05_runner {
	struct kunit *test;
	struct completion done;
	struct d05_bio *b;
	ssize_t ret;
	bool commit;
};

static int d05_thread(void *data)
{
	struct d05_runner *r = data;
	struct bow_context *bc = d05_bc(r->test);

	current->kunit_test = r->test;
	if (r->commit) {
		r->ret = state_store(&bc->kobj_holder.kobj, NULL, "2", 1);
	} else {
		r->b->pd.ww.bc = bc;
		r->b->pd.ww.bio = D05_BIO(r->b);
		bow_write(&r->b->pd.ww.work);
	}
	current->kunit_test = NULL;
	complete(&r->done);
	return 0;
}

static void d05_start(struct kunit *test, struct d05_runner *r)
{
	r->test = test;
	init_completion(&r->done);
	KUNIT_ASSERT_FALSE(test, IS_ERR(kthread_run(d05_thread, r, "d05")));
}

/* Map a block-0 bio. Return the lower bio now in flight for it. */
static struct bio *d05_map_sector0(struct kunit *test, struct d05_bio *b)
{
	struct bow_context *bc = d05_bc(test);
	struct dm_target ti = { .private = bc };
	struct d05_disk *d = d05_disk();
	unsigned int before = d->nbios;
	int ret = dm_bow_map(&ti, D05_BIO(b));

	if (ret == DM_MAPIO_REMAPPED)
		return D05_BIO(b); /* DM would send b itself. */
	KUNIT_ASSERT_EQ(test, ret, DM_MAPIO_REMAPPED);
	KUNIT_EXPECT_EQ(test, D05_BIO(b)->bi_iter.bi_sector,
			(sector_t)D05_LIVE * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, d->nbios, before);
	return D05_BIO(b);
}

/*
 * The lower device finishes the I/O: a write lands, then DM calls the end_io
 * hook (which uncounts the block-0 bio) and completes the bio.
 */
static void d05_land(struct kunit *test, struct d05_disk *d, struct bio *lower,
		     bool write)
{
	struct dm_target ti = { .private = d05_bc(test) };
	blk_status_t st = BLK_STS_OK;

	if (write)
		memset(d->disk[D05_LIVE], D05_NEW_BYTE, BLOCK_BYTES);
	KUNIT_EXPECT_EQ(test, dm_bow_end_io(&ti, lower, &st), DM_ENDIO_DONE);
	bio_endio(lower);
}

static bool d05_submitted(struct d05_disk *d, struct d05_bio *b)
{
	unsigned int i;

	for (i = 0; i < d->nbios; i++)
		if (d->bios[i] == D05_BIO(b))
			return true;
	return false;
}

/* An acknowledged block-0 write must be in the relocated copy. */
static void d05_drain_write_before_relocation(struct kunit *test)
{
	struct bow_context *bc = d05_bc(test);
	struct d05_disk *d = d05_disk();
	struct d05_bio *w0 = d05_bio(test, REQ_OP_WRITE, 0, 1);
	struct d05_runner r = { .b = d05_bio(test, REQ_OP_WRITE, D05_LIVE, 1) };
	struct bio *lower;

	d05_activate(test);
	lower = d05_map_sector0(test, w0);
	d05_start(test, &r);
	msleep(100);
	KUNIT_EXPECT_EQ(test, d->block_reads[D05_LIVE], 0U);
	KUNIT_EXPECT_FALSE(test, d05_submitted(d, r.b));
	d05_land(test, d, lower, true);
	wait_for_completion(&r.done);
	KUNIT_EXPECT_TRUE(test, d05_submitted(d, r.b));
	KUNIT_EXPECT_EQ(test, bc->log_sector->sector0,
			(sector_t)3 * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, d->disk[3][0], D05_NEW_BYTE);
	KUNIT_EXPECT_EQ(test, d->completions, 1U);
}

/* A block-0 read must complete before its block can be overwritten. */
static void d05_drain_read_before_relocation(struct kunit *test)
{
	struct d05_disk *d = d05_disk();
	struct d05_bio *r0 = d05_bio(test, REQ_OP_READ, 0, 1);
	struct d05_runner r = { .b = d05_bio(test, REQ_OP_WRITE, D05_LIVE, 1) };
	struct bio *lower;

	d05_activate(test);
	lower = d05_map_sector0(test, r0);
	d05_start(test, &r);
	msleep(100);
	KUNIT_EXPECT_FALSE(test, d05_submitted(d, r.b));
	d05_land(test, d, lower, false);
	wait_for_completion(&r.done);
	KUNIT_EXPECT_TRUE(test, d05_submitted(d, r.b));
	KUNIT_EXPECT_EQ(test, d->disk[3][0], D05_LIVE_BYTE);
}

/*
 * A write that covers block 0 and the live block. DM core trims it to block 0
 * and remaps that part; the rest of the write is a separate bio that DM
 * resubmits. Relocation of the live block must wait for the block-0 part.
 */
static void d05_drain_split_write(struct kunit *test)
{
	struct bow_context *bc = d05_bc(test);
	struct d05_disk *d = d05_disk();
	struct d05_bio *w = d05_bio(test, REQ_OP_WRITE, 0, 2);
	struct d05_runner r = { .b = d05_bio(test, REQ_OP_WRITE, D05_LIVE, 1) };
	struct bio *lower;

	d05_activate(test);
	lower = d05_map_sector0(test, w);
	KUNIT_EXPECT_EQ(test, lower->bi_iter.bi_size, BLOCK_BYTES);
	KUNIT_EXPECT_EQ(test, lower->bi_iter.bi_sector,
			(sector_t)D05_LIVE * SECTORS_PER_TEST_BLOCK);
	d05_start(test, &r);
	msleep(100);
	KUNIT_EXPECT_EQ(test, d->block_reads[D05_LIVE], 0U);
	KUNIT_EXPECT_FALSE(test, d05_submitted(d, r.b));
	d05_land(test, d, lower, true);
	wait_for_completion(&r.done);
	KUNIT_EXPECT_TRUE(test, d05_submitted(d, r.b));
	KUNIT_EXPECT_EQ(test, d->disk[3][0], D05_NEW_BYTE);
	KUNIT_EXPECT_EQ(test, bc->log_sector->sector0,
			(sector_t)3 * SECTORS_PER_TEST_BLOCK);
}

/* Commit must copy the live block after block-0 writes in flight land. */
static void d05_drain_before_commit(struct kunit *test)
{
	struct bow_context *bc = d05_bc(test);
	struct d05_disk *d = d05_disk();
	struct d05_bio *w0 = d05_bio(test, REQ_OP_WRITE, 0, 1);
	struct d05_runner r = { .commit = true };
	struct bio *lower;

	d05_activate(test);
	lower = d05_map_sector0(test, w0);
	d05_start(test, &r);
	msleep(100);
	d05_land(test, d, lower, true);
	wait_for_completion(&r.done);
	KUNIT_EXPECT_EQ(test, r.ret, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), COMMITTED);
	KUNIT_EXPECT_EQ(test, d->disk[0][0], D05_NEW_BYTE);
}

static struct kunit_case d05_cases[] = {
	KUNIT_CASE(d05_relocation_head_names_new_block),
	KUNIT_CASE(d05_relocation_rollover_order),
	KUNIT_CASE(d05_rollover_source_read),
	KUNIT_CASE(d05_rollover_head_read),
	KUNIT_CASE(d05_rollover_copy_new),
	KUNIT_CASE(d05_rollover_copy_flush),
	KUNIT_CASE(d05_rollover_head_new),
	KUNIT_CASE(d05_rollover_head_flush),
	KUNIT_CASE(d05_rollover_entry_new),
	KUNIT_CASE(d05_rollover_entry_flush),
	KUNIT_CASE(d05_relocation_copy_flush),
	KUNIT_CASE(d05_relocation_rollover_copy_flush),
	KUNIT_CASE(d05_relocation_rollover_head_flush),
	KUNIT_CASE(d05_relocation_entry_flush),
	KUNIT_CASE(d05_relocation_entry_new),
	KUNIT_CASE(d05_second_relocation),
	KUNIT_CASE(d05_second_source_read),
	KUNIT_CASE(d05_second_copy_flush),
	KUNIT_CASE(d05_second_entry_flush),
	KUNIT_CASE(d05_second_rollover_copy_flush),
	KUNIT_CASE(d05_second_rollover_head_copy_flush),
	KUNIT_CASE(d05_second_rollover_head_flush),
	KUNIT_CASE(d05_second_rollover_entry_flush),
	KUNIT_CASE(d05_second_rollover_entry_new),
	KUNIT_CASE(d05_drain_write_before_relocation),
	KUNIT_CASE(d05_drain_read_before_relocation),
	KUNIT_CASE(d05_drain_split_write),
	KUNIT_CASE(d05_drain_before_commit),
	{}
};

static struct kunit_suite d05_suite = {
	.name = "d05_relocation",
	.init = d05_init,
	.exit = d05_exit,
	.test_cases = d05_cases,
};
kunit_test_suite(d05_suite);
