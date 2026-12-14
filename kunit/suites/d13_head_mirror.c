// SPDX-License-Identifier: GPL-2.0
/*
 * D13: the head mirror. Every head write goes to the mirror block first and
 * is flushed, then to block 0 and is flushed. The disk model keeps a trace:
 * for each flush, the set of blocks it made durable. A test can then check
 * the order of the writes, and that a write to the mirror moves it first.
 */
#define D13_TRACE 64
#define D13_LOCATOR BIT(TEST_BLOCKS)

struct d13_disk {
	struct dm_dev dev;
	unsigned int flushes;
	unsigned int fail_flush;
	unsigned long dirty;
	bool locator_dirty;
	u8 locator[SECTOR_SIZE];
	unsigned long trace[D13_TRACE];	/* blocks made durable, per flush */
	u8 disk[TEST_BLOCKS][BLOCK_BYTES];
	u8 cache[TEST_BLOCKS][BLOCK_BYTES];
	u8 log[BLOCK_BYTES];
};

static void *d13_new(struct dm_bufio_client *c, sector_t block,
		     struct dm_buffer **bp)
{
	struct d13_disk *d = (void *)c;

	if (block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	*bp = (void *)(d->cache[block]);
	return d->cache[block];
}

static void *d13_read(struct dm_bufio_client *c, sector_t block,
		      struct dm_buffer **bp)
{
	struct d13_disk *d = (void *)c;
	void *data = d13_new(c, block, bp);

	if (!IS_ERR(data) && !(d->dirty & BIT(block)))
		memcpy(data, d->disk[block], BLOCK_BYTES);
	return data;
}

static void d13_dirty(struct dm_buffer *b)
{
	struct trim_fixture *f = kunit_get_current_test()->priv;
	struct d13_disk *d = (void *)f->bc.bufio;

	set_bit(((u8 *)b - &d->cache[0][0]) / BLOCK_BYTES, &d->dirty);
}

static int d13_flush(struct dm_bufio_client *c)
{
	struct d13_disk *d = (void *)c;
	unsigned int block;

	if (++d->flushes == d->fail_flush)
		return -EIO;
	if (d->flushes <= D13_TRACE)
		d->trace[d->flushes - 1] = d->dirty |
			(d->locator_dirty ? D13_LOCATOR : 0);
	if (d->locator_dirty) {
		memcpy(d->disk[0], d->locator, sizeof(d->locator));
		d->locator_dirty = false;
	}
	for_each_set_bit(block, &d->dirty, TEST_BLOCKS)
		memcpy(d->disk[block], d->cache[block], BLOCK_BYTES);
	d->dirty = 0;
	return 0;
}

static int d13_submit_locator(struct bio *bio)
{
	struct kunit *test = kunit_get_current_test();
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = (void *)f->bc.bufio;
	unsigned int mirror = f->bc.log_sector->mirror / SECTORS_PER_TEST_BLOCK;

	KUNIT_EXPECT_EQ(test, bio_op(bio), REQ_OP_WRITE);
	KUNIT_EXPECT_EQ(test, bio->bi_iter.bi_size, SECTOR_SIZE);
	KUNIT_EXPECT_EQ(test, bio->bi_iter.bi_sector, (sector_t)0);
	KUNIT_EXPECT_EQ(test, bio->bi_vcnt, 1);
	memcpy(d->locator, bvec_virt(bio->bi_io_vec), sizeof(d->locator));
	KUNIT_EXPECT_EQ(test, memcmp(d->locator, d->disk[mirror], SECTOR_SIZE), 0);
	d->locator_dirty = true;
	return 0;
}

static void d13_release(struct dm_buffer *b) { }
static void d13_forget(struct dm_bufio_client *c, sector_t block) { }

static int d13_init(struct kunit *test)
{
	struct d13_disk *d;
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
	f->bc.workqueue = alloc_ordered_workqueue("d13_bow", 0);
	if (!f->bc.workqueue) {
		trim_exit(test);
		return -ENOMEM;
	}
	f->bc.bufio = (void *)d;
	f->bc.log_sector = (void *)d->log;
	f->bc.dev = &d->dev;
	f->bc.logical_block_size = SECTOR_SIZE;
	memset(d->disk[0], 0xa4, BLOCK_BYTES);

	kunit_activate_static_stub(test, d03_bufio_new, d13_new);
	kunit_activate_static_stub(test, d03_bufio_read, d13_read);
	kunit_activate_static_stub(test, d03_bufio_release, d13_release);
	kunit_activate_static_stub(test, d03_bufio_mark_dirty, d13_dirty);
	kunit_activate_static_stub(test, d03_bufio_forget, d13_forget);
	kunit_activate_static_stub(test, d03_bufio_flush, d13_flush);
	kunit_activate_static_stub(test, bow_test_submit_bio_wait, d13_submit_locator);
	kunit_activate_static_stub(test, bow_test_bufio_issue_flush, d13_flush);
	return 0;
}

static void d13_exit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	destroy_workqueue(f->bc.workqueue);
	trim_exit(test);
}

static struct d13_disk *d13_dev(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	return (void *)f->bc.bufio;
}

/* Activate with blocks 1-6 free: live = 1, backup = 2, mirror = 6. */
static void d13_activate(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 1);
	KUNIT_ASSERT_EQ(test, atomic_read(&f->bc.state), CHECKPOINT);
}

static unsigned int d13_mirror_block(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	return f->bc.log_sector->mirror / SECTORS_PER_TEST_BLOCK;
}

/* The head at block @b, as the disk holds it. */
static struct log_sector *d13_head_at(struct kunit *test, unsigned int b)
{
	return (struct log_sector *)d13_dev(test)->disk[b];
}

/* Activation: both copies, mirror, sector-0 locator, then full block 0. */
static void d13_mirror_flushed_before_block0(struct kunit *test)
{
	struct d13_disk *d = d13_dev(test);
	unsigned int m, n;

	d13_activate(test);
	m = d13_mirror_block(test);
	KUNIT_ASSERT_EQ(test, d->flushes, 5U);
	n = d->flushes;
	KUNIT_EXPECT_EQ(test, d->trace[n - 3], BIT(m));
	KUNIT_EXPECT_EQ(test, d->trace[n - 2], D13_LOCATOR);
	KUNIT_EXPECT_EQ(test, d->trace[n - 1], BIT(0));
}

/* Both copies are the same sealed head, with head_seq 1 and the mirror named. */
static void d13_copies_match(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	unsigned int m = d13_mirror_block(test);

	d13_activate(test);
	m = d13_mirror_block(test);
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->head_seq, 1ULL);
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->mirror, (sector_t)m * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, d13_head_at(test, m)->magic, MAGIC);
	KUNIT_EXPECT_EQ(test, d13_head_at(test, m)->head_seq, 1ULL);
	KUNIT_EXPECT_EQ(test, d13_head_at(test, m)->mirror, (sector_t)m * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, memcmp(d13_dev(test)->disk[m], d13_dev(test)->disk[0],
				     BLOCK_BYTES), 0);
}

/* Each later head write bumps head_seq and rewrites both copies in order. */
static void d13_head_seq_per_write(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);
	unsigned int m, n;

	d13_activate(test);
	m = d13_mirror_block(test);
	KUNIT_ASSERT_EQ(test, add_log_entry(&f->bc, 0, 8, BLOCK_BYTES, 0), BLK_STS_OK);
	n = d->flushes;
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->head_seq, 2ULL);
	KUNIT_EXPECT_EQ(test, d13_head_at(test, 0)->head_seq, 2ULL);
	KUNIT_EXPECT_EQ(test, d->trace[n - 2], BIT(m));
	KUNIT_EXPECT_EQ(test, d->trace[n - 1], BIT(0));
	KUNIT_EXPECT_EQ(test, memcmp(d->disk[m], d->disk[0], BLOCK_BYTES), 0);
}

/* The mirror is one block, in the MIRROR state: not free for ext4. */
static void d13_mirror_not_free(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct bvec_iter it;
	struct bow_range *br;
	unsigned int m;

	d13_activate(test);
	m = d13_mirror_block(test);
	it = blocks(m, 1);
	br = find_first_overlapping_range(&f->bc.ranges, &it);
	KUNIT_ASSERT_NOT_NULL(test, br);
	KUNIT_EXPECT_EQ(test, br->type, MIRROR);
	KUNIT_EXPECT_EQ(test, range_size(br), (u64)BLOCK_BYTES);
	/* Live, backup and mirror all came out of the three free blocks. */
	KUNIT_EXPECT_EQ(test, f->bc.trims_total, 3ULL * BLOCK_BYTES);
}

/* A write to the mirror block moves the mirror before the write goes out:
 * the new head is durable (mirror, then block 0) before prepare returns, and
 * the old block is no longer the mirror. */
static void d13_write_moves_mirror_first(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);
	struct bvec_iter it;
	unsigned int old, fresh, n;
	int ret;

	d13_activate(test);
	old = d13_mirror_block(test);
	it = blocks(old, 1);
	mutex_lock(&f->bc.ranges_lock);
	ret = prepare_one_range(&f->bc, &it);
	mutex_unlock(&f->bc.ranges_lock);
	KUNIT_ASSERT_EQ(test, ret, BLK_STS_OK);

	fresh = d13_mirror_block(test);
	KUNIT_EXPECT_NE(test, fresh, old);
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->head_seq, 2ULL);
	n = d->flushes;
	KUNIT_EXPECT_EQ(test, d->trace[n - 2], BIT(fresh));
	KUNIT_EXPECT_EQ(test, d->trace[n - 1], BIT(0));
	KUNIT_EXPECT_EQ(test, d13_head_at(test, 0)->mirror, (sector_t)fresh * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, d13_head_at(test, fresh)->mirror, (sector_t)fresh * SECTORS_PER_TEST_BLOCK);
	/* The old block is CHANGED now, and only the new mirror is in the MIRROR state. */
	it = blocks(old, 1);
	KUNIT_EXPECT_EQ(test, find_first_overlapping_range(&f->bc.ranges, &it)->type, CHANGED);
	/* Still one block taken for the mirror: two of the original three remain. */
	KUNIT_EXPECT_EQ(test, f->bc.trims_total, 2ULL * BLOCK_BYTES);
}

/* A flush error on the mirror write stops before block 0 is dirtied. */
static void d13_mirror_flush_error(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);

	d->fail_flush = 3;	/* copy to live, copy to backup, mirror */
	KUNIT_EXPECT_LT(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 0);
	KUNIT_EXPECT_TRUE(test, f->bc.failed);
	KUNIT_EXPECT_NE(test, ((struct log_sector *)d->disk[0])->magic, MAGIC);
}

/* Failure of full block 0 leaves a durable locator and valid mirror. */
static void d13_block0_flush_error(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);
	unsigned int m;

	d->fail_flush = 5;	/* locator flush succeeded, full block 0 failed */
	KUNIT_EXPECT_LT(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 0);
	KUNIT_EXPECT_TRUE(test, f->bc.failed);
	m = f->bc.log_sector->mirror / SECTORS_PER_TEST_BLOCK;
	KUNIT_EXPECT_EQ(test, ((struct log_sector *)d->disk[m])->magic, MAGIC);
	KUNIT_EXPECT_EQ(test, ((struct log_sector *)d->disk[m])->head_seq, 1ULL);
	KUNIT_EXPECT_EQ(test, memcmp(d->disk[0], d->disk[m], SECTOR_SIZE), 0);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(d->disk[0] + SECTOR_SIZE, 0xa4,
					    BLOCK_BYTES - SECTOR_SIZE), NULL);
}

/* A failed locator flush must not submit a full block-0 write. */
static void d13_locator_flush_error(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);

	d->fail_flush = 4;
	KUNIT_EXPECT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), -EIO);
	KUNIT_EXPECT_TRUE(test, f->bc.failed);
	KUNIT_EXPECT_EQ(test, d->flushes, 4U);
	KUNIT_EXPECT_EQ(test, d->dirty, 0UL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(d->disk[0], 0xa4, BLOCK_BYTES), NULL);
}

/* Do not arm when a 512-byte write cannot be submitted to the lower device. */
static void d13_reject_large_logical_sector(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);
	u64 trims = f->bc.trims_total;

	f->bc.logical_block_size = BLOCK_BYTES;
	KUNIT_EXPECT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), TRIM);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
	KUNIT_EXPECT_EQ(test, d->flushes, 0U);
	KUNIT_EXPECT_EQ(test, f->bc.trims_total, trims);
}

/* Do not release the old mirror if the new primary could be torn. */
static void d13_move_primary_flush_error(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);
	struct bvec_iter it;
	struct bow_range *br;
	unsigned int old, fresh;
	int ret;

	d13_activate(test);
	old = d13_mirror_block(test);
	d->fail_flush = d->flushes + 2;
	it = blocks(old, 1);
	mutex_lock(&f->bc.ranges_lock);
	ret = prepare_one_range(&f->bc, &it);
	mutex_unlock(&f->bc.ranges_lock);
	KUNIT_EXPECT_EQ(test, ret, BLK_STS_IOERR);
	KUNIT_EXPECT_TRUE(test, f->bc.failed);
	fresh = d13_mirror_block(test);
	KUNIT_ASSERT_NE(test, fresh, old);
	it = blocks(old, 1);
	br = find_first_overlapping_range(&f->bc.ranges, &it);
	KUNIT_ASSERT_NOT_NULL(test, br);
	KUNIT_EXPECT_EQ(test, br->type, MIRROR);
	KUNIT_EXPECT_EQ(test, memcmp(d->disk[0], d->disk[old], BLOCK_BYTES), 0);
	KUNIT_EXPECT_EQ(test, d13_head_at(test, old)->head_seq, 1ULL);
	KUNIT_EXPECT_EQ(test, d13_head_at(test, fresh)->head_seq, 2ULL);
}

/* Too little free space for live, backup and mirror: refused with no change. */
static void d13_no_space_no_mirror(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d13_disk *d = d13_dev(test);
	unsigned int flushes = d->flushes;

	KUNIT_ASSERT_EQ(test, write_blocks(test, 3, 4), DM_MAPIO_REMAPPED);
	KUNIT_EXPECT_EQ(test, f->bc.trims_total, 2ULL * BLOCK_BYTES);
	KUNIT_EXPECT_LT(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), TRIM);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
	KUNIT_EXPECT_EQ(test, d->flushes, flushes);
	KUNIT_EXPECT_EQ(test, f->bc.trims_total, 2ULL * BLOCK_BYTES);
}

/* The sysfs file reports the mirror sector (diagnostic). */
static void d13_sysfs_head_mirror(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int m;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	d13_activate(test);
	m = d13_mirror_block(test);
	KUNIT_ASSERT_GT(test, head_mirror_show(&f->bc.kobj_holder.kobj, NULL, buf), 0);
	KUNIT_EXPECT_EQ(test, (unsigned long long)simple_strtoull(buf, NULL, 10),
			(unsigned long long)m * SECTORS_PER_TEST_BLOCK);
}

/* sector0 and head_seq in sysfs are the live values, not the disk copy. */
static void d13_sysfs_sector0_head_seq(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int live;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	d13_activate(test);
	live = f->bc.log_sector->sector0 / SECTORS_PER_TEST_BLOCK;
	KUNIT_ASSERT_GT(test, sector0_show(&f->bc.kobj_holder.kobj, NULL, buf), 0);
	KUNIT_EXPECT_EQ(test, (unsigned long long)simple_strtoull(buf, NULL, 10),
			(unsigned long long)live * SECTORS_PER_TEST_BLOCK);
	KUNIT_ASSERT_GT(test, head_seq_show(&f->bc.kobj_holder.kobj, NULL, buf), 0);
	KUNIT_EXPECT_EQ(test, (unsigned long long)simple_strtoull(buf, NULL, 10), 1ULL);
	/* A head write moves head_seq; the attribute follows it. */
	KUNIT_ASSERT_EQ(test, add_log_entry(&f->bc, 0, 8, BLOCK_BYTES, 0), BLK_STS_OK);
	KUNIT_ASSERT_GT(test, head_seq_show(&f->bc.kobj_holder.kobj, NULL, buf), 0);
	KUNIT_EXPECT_EQ(test, (unsigned long long)simple_strtoull(buf, NULL, 10), 2ULL);
}

static struct kunit_case d13_cases[] = {
	KUNIT_CASE(d13_sysfs_sector0_head_seq),
	KUNIT_CASE(d13_mirror_flushed_before_block0),
	KUNIT_CASE(d13_copies_match),
	KUNIT_CASE(d13_head_seq_per_write),
	KUNIT_CASE(d13_mirror_not_free),
	KUNIT_CASE(d13_write_moves_mirror_first),
	KUNIT_CASE(d13_mirror_flush_error),
	KUNIT_CASE(d13_block0_flush_error),
	KUNIT_CASE(d13_locator_flush_error),
	KUNIT_CASE(d13_reject_large_logical_sector),
	KUNIT_CASE(d13_move_primary_flush_error),
	KUNIT_CASE(d13_no_space_no_mirror),
	KUNIT_CASE(d13_sysfs_head_mirror),
	{}
};

static struct kunit_suite d13_suite = {
	.name = "d13_head_mirror",
	.init = d13_init,
	.exit = d13_exit,
	.test_cases = d13_cases,
};
kunit_test_suite(d13_suite);
