// SPDX-License-Identifier: GPL-2.0
/*
 * T02: whole-bio admission in the CHECKPOINT write path. The bufio model keeps
 * the disk and dirty cache apart, like d04, so a refused bio can be checked
 * for "no read, no write, no flush".
 */
struct t02_disk {
	struct dm_dev dev;
	unsigned int reads;
	unsigned int flushes;
	unsigned long dirty;
	u8 disk[TEST_BLOCKS][BLOCK_BYTES];
	u8 cache[TEST_BLOCKS][BLOCK_BYTES];
	u8 log[BLOCK_BYTES];
};

static void *t02_new(struct dm_bufio_client *c, sector_t block,
		     struct dm_buffer **bp)
{
	struct t02_disk *d = (void *)c;

	if (block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	*bp = (void *)(d->cache[block]);
	return d->cache[block];
}

static void *t02_read(struct dm_bufio_client *c, sector_t block,
		      struct dm_buffer **bp)
{
	struct t02_disk *d = (void *)c;
	void *data = t02_new(c, block, bp);

	d->reads++;
	if (!IS_ERR(data) && !(d->dirty & BIT(block)))
		memcpy(data, d->disk[block], BLOCK_BYTES);
	return data;
}

static void t02_dirty(struct dm_buffer *b)
{
	struct trim_fixture *f = kunit_get_current_test()->priv;
	struct t02_disk *d = (void *)f->bc.bufio;

	set_bit(((u8 *)b - &d->cache[0][0]) / BLOCK_BYTES, &d->dirty);
}

static int t02_flush(struct dm_bufio_client *c)
{
	struct t02_disk *d = (void *)c;
	unsigned int block;

	d->flushes++;
	for_each_set_bit(block, &d->dirty, TEST_BLOCKS)
		memcpy(d->disk[block], d->cache[block], BLOCK_BYTES);
	d->dirty = 0;
	return 0;
}

static void t02_release(struct dm_buffer *b) { }
static void t02_forget(struct dm_bufio_client *c, sector_t block) { }

static int t02_init(struct kunit *test)
{
	struct trim_fixture *f;
	struct t02_disk *d;
	unsigned int i;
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
	f->bc.workqueue = alloc_ordered_workqueue("t02_bow", 0);
	if (!f->bc.workqueue) {
		trim_exit(test);
		return -ENOMEM;
	}
	f->bc.bufio = (void *)d;
	f->bc.log_sector = (void *)d->log;
	f->bc.dev = &d->dev;
	for (i = 0; i < TEST_BLOCKS; i++)
		memset(d->disk[i], 0xa0 + i, BLOCK_BYTES);

	kunit_activate_static_stub(test, d03_bufio_new, t02_new);
	kunit_activate_static_stub(test, d03_bufio_read, t02_read);
	kunit_activate_static_stub(test, d03_bufio_release, t02_release);
	kunit_activate_static_stub(test, d03_bufio_mark_dirty, t02_dirty);
	kunit_activate_static_stub(test, d03_bufio_forget, t02_forget);
	kunit_activate_static_stub(test, d03_bufio_flush, t02_flush);
	return 0;
}

static void t02_exit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	destroy_workqueue(f->bc.workqueue);
	trim_exit(test);
}

static unsigned int t02_log_capacity(void)
{
	return (BLOCK_BYTES - sizeof(struct log_sector)) / sizeof(struct log_entry);
}

/*
 * Leave TRIM with only the blocks in @trimmed (a subset of 1-6) free, then
 * activate. prepare_log takes two blocks for the live copy and the backup, and
 * the head mirror takes the last free block (D13; it is block 6 whenever 6 is
 * free). Returns the blocks still free after activation.
 */
static unsigned long t02_checkpoint(struct kunit *test, unsigned long trimmed)
{
	struct trim_fixture *f = test->priv;
	unsigned int block;
	unsigned long free;

	for (block = 3; block <= 6; block++)
		if (!(trimmed & BIT(block)))
			KUNIT_ASSERT_EQ(test, write_blocks(test, block, 1),
					DM_MAPIO_REMAPPED);
	KUNIT_ASSERT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 1);
	KUNIT_ASSERT_EQ(test, atomic_read(&f->bc.state), CHECKPOINT);
	/* Which block became live, backup and mirror: the backup is the first
	 * entry's destination (the link to the old block 0). */
	KUNIT_ASSERT_EQ(test, f->bc.log_sector->mirror / SECTORS_PER_TEST_BLOCK,
			(sector_t)(fls(trimmed) - 1));
	free = trimmed & ~(BIT(f->bc.log_sector->sector0 / SECTORS_PER_TEST_BLOCK) |
			   BIT(f->bc.log_sector->entries[0].dest / SECTORS_PER_TEST_BLOCK) |
			   BIT(f->bc.log_sector->mirror / SECTORS_PER_TEST_BLOCK));
	expect_free(test, free);
	return free;
}

/* Type of each block, as one character, for exact before/after comparison. */
static void t02_types(struct trim_fixture *f, char *out)
{
	unsigned int block;

	for (block = 0; block < TEST_BLOCKS; block++) {
		struct bvec_iter it = blocks(block, 1);

		out[block] = '0' + find_first_overlapping_range(&f->bc.ranges, &it)->type;
	}
	out[TEST_BLOCKS] = 0;
}

/* Run a write through bow_write when it must be refused (no submit_bio). */
static void t02_expect_refused(struct kunit *test, unsigned int first,
			       unsigned int count)
{
	struct trim_fixture *f = test->priv;
	struct t02_disk *d = (void *)f->bc.bufio;
	struct bio bio;
	struct write_work work = { .bc = &f->bc, .bio = &bio };
	char before[TEST_BLOCKS + 1], after[TEST_BLOCKS + 1];
	unsigned int reads = d->reads, flushes = d->flushes;
	u32 log_count = f->bc.log_sector->count;
	u64 free = f->bc.trims_total;

	t02_types(f, before);
	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(first, count);
	bio.bi_status = BLK_STS_OK;
	bow_write(&work.work);
	KUNIT_EXPECT_EQ(test, bio.bi_status, BLK_STS_NOSPC);
	bio_uninit(&bio);

	t02_types(f, after);
	KUNIT_EXPECT_STREQ(test, after, before);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
	KUNIT_EXPECT_EQ(test, d->reads, reads);
	KUNIT_EXPECT_EQ(test, d->flushes, flushes);
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->count, log_count);
	KUNIT_EXPECT_EQ(test, f->bc.trims_total, free);
}

/* Prepare an admitted write the way bow_write does, without submit_bio. */
static int t02_prepare(struct kunit *test, unsigned int first, unsigned int count)
{
	struct trim_fixture *f = test->priv;
	struct bvec_iter whole = blocks(first, count), it = whole;
	int ret;

	mutex_lock(&f->bc.ranges_lock);
	ret = reserve_write(&f->bc, &whole);
	while (!ret && it.bi_size) {
		ret = prepare_one_range(&f->bc, &it);
		it.bi_sector += it.bi_size / SECTOR_SIZE;
		it.bi_size = whole.bi_size
			- (it.bi_sector - whole.bi_sector) * SECTOR_SIZE;
	}
	mutex_unlock(&f->bc.ranges_lock);
	return ret;
}

static void t02_expect_changed(struct kunit *test, unsigned int first,
			       unsigned int count)
{
	struct trim_fixture *f = test->priv;
	unsigned int block;

	for (block = first; block < first + count; block++) {
		struct bvec_iter it = blocks(block, 1);

		KUNIT_EXPECT_EQ(test,
			find_first_overlapping_range(&f->bc.ranges, &it)->type,
			CHANGED);
	}
}

/* Two protected blocks, one free block: the old driver backed up block 4,
 * then failed block 5 and left block 4 changed and the reserve empty. */
static void t02_multi_range_refused(struct kunit *test)
{
	unsigned long left = t02_checkpoint(test, BIT(6) | BIT(3));

	KUNIT_ASSERT_EQ(test, hweight_long(left), 1U);
	t02_expect_refused(test, 4, 2);
	expect_free(test, left);
}

/* A full log and one free block: the old driver copied block 7 to block 6,
 * then the log rollover found no block and latched bc->failed. */
static void t02_full_log_refused(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	unsigned long left = t02_checkpoint(test, BIT(6) | BIT(3));

	f->bc.log_sector->count = t02_log_capacity();
	t02_expect_refused(test, 7, 1);
	expect_free(test, left);
	/* Not latched: a later write to free space still works. */
	KUNIT_EXPECT_EQ(test, t02_prepare(test, 3, 1), BLK_STS_OK);
	expect_free(test, 0);
}

/* With a full log, one backup block plus one rollover block is admitted and
 * completes, consuming exactly the two free blocks. */
static void t02_full_log_exact(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct t02_disk *d = (void *)f->bc.bufio;
	u32 sequence;

	unsigned long left = t02_checkpoint(test, GENMASK(6, 5) | BIT(3) | BIT(1) | BIT(2));

	KUNIT_ASSERT_EQ(test, hweight_long(left), 2U);
	f->bc.log_sector->count = t02_log_capacity();
	sequence = f->bc.log_sector->sequence;
	KUNIT_EXPECT_EQ(test, t02_prepare(test, 7, 1), BLK_STS_OK);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
	expect_free(test, 0);
	t02_expect_changed(test, 7, 1);
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->sequence, sequence + 1);
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->count, 2U);
	KUNIT_EXPECT_EQ(test, ((struct log_sector *)d->disk[0])->count, 2U);
}

/* Writes only to free blocks are never refused, even when they take the
 * whole reserve and the log is full. */
static void t02_free_only_admitted(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct t02_disk *d = (void *)f->bc.bufio;
	unsigned int flushes;

	unsigned long left = t02_checkpoint(test, GENMASK(6, 5) | BIT(3) | BIT(1) | BIT(2));
	unsigned int block;

	KUNIT_ASSERT_EQ(test, hweight_long(left), 2U);
	f->bc.log_sector->count = t02_log_capacity();
	flushes = d->flushes;
	/* One separate write per free block: a bio that touched the mirror would relocate it. */
	for (block = 0; block < TEST_BLOCKS; block++) {
		if (!(left & BIT(block)))
			continue;
		KUNIT_EXPECT_EQ(test, t02_prepare(test, block, 1), BLK_STS_OK);
		t02_expect_changed(test, block, 1);
	}
	expect_free(test, 0);
	KUNIT_EXPECT_EQ(test, d->flushes, flushes);
}

/* Block 4 protected, block 5 free, reserve 5-6: a backup may land on block 5
 * ahead in the same bio and be backed up again. Two blocks are enough. */
static void t02_backup_inside_bio(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct t02_disk *d = (void *)f->bc.bufio;

	unsigned long left = t02_checkpoint(test, GENMASK(6, 5) | BIT(3) | BIT(1) | BIT(2));

	KUNIT_ASSERT_EQ(test, hweight_long(left), 2U);
	KUNIT_EXPECT_EQ(test, t02_prepare(test, 4, 2), BLK_STS_OK);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
	expect_free(test, 0);
	t02_expect_changed(test, 4, 2);
	/* The log entry for block 4 names a copy that holds its original bytes. */
	{
		unsigned int i, found = 0;

		for (i = 0; i < f->bc.log_sector->count; i++) {
			struct log_entry *le = &f->bc.log_sector->entries[i];

			if (le->source == 4 * SECTORS_PER_TEST_BLOCK) {
				found++;
				KUNIT_EXPECT_EQ(test, d->disk[le->dest / SECTORS_PER_TEST_BLOCK][0], 0xa4);
			}
		}
		KUNIT_EXPECT_GE(test, found, 1U);
	}
}

/* Same layout with one block less: refused before any copy. */
static void t02_backup_inside_bio_refused(struct kunit *test)
{
	unsigned long left = t02_checkpoint(test, GENMASK(6, 5) | BIT(3) | BIT(1) | BIT(2));

	KUNIT_ASSERT_EQ(test, t02_prepare(test, 3, 1), BLK_STS_OK);
	expect_free(test, left & ~BIT(3));
	t02_expect_refused(test, 4, 2);
	expect_free(test, left & ~BIT(3));
}

/* An admitted checkpoint commits (control for the next case). */
static void t02_commit_admitted(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	t02_checkpoint(test, BIT(6) | BIT(3));
	KUNIT_EXPECT_EQ(test, t02_prepare(test, 3, 1), BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "2", 1), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), COMMITTED);
}

/*
 * S04: a refused write is a write the filesystem sent and B does not have
 * (ext4 can go on without a journal abort). The checkpoint must not commit.
 * Later writes still work, and recovery still restores A.
 */
static void t02_refused_blocks_commit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	char buf[8];

	t02_checkpoint(test, BIT(6) | BIT(3));
	KUNIT_EXPECT_EQ(test, refused_show(&f->bc.kobj_holder.kobj, &attr_refused, buf), 2);
	KUNIT_EXPECT_STREQ(test, buf, "0\n");
	t02_expect_refused(test, 4, 2);
	KUNIT_EXPECT_EQ(test, refused_show(&f->bc.kobj_holder.kobj, &attr_refused, buf), 2);
	KUNIT_EXPECT_STREQ(test, buf, "1\n");
	KUNIT_EXPECT_EQ(test, t02_prepare(test, 3, 1), BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "2", 1),
			-ENOSPC);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), CHECKPOINT);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
}

static struct kunit_case t02_cases[] = {
	KUNIT_CASE(t02_multi_range_refused),
	KUNIT_CASE(t02_full_log_refused),
	KUNIT_CASE(t02_full_log_exact),
	KUNIT_CASE(t02_free_only_admitted),
	KUNIT_CASE(t02_backup_inside_bio),
	KUNIT_CASE(t02_backup_inside_bio_refused),
	KUNIT_CASE(t02_commit_admitted),
	KUNIT_CASE(t02_refused_blocks_commit),
	{}
};

static struct kunit_suite t02_suite = {
	.name = "t02_reserve",
	.init = t02_init,
	.exit = t02_exit,
	.test_cases = t02_cases,
};
kunit_test_suite(t02_suite);
