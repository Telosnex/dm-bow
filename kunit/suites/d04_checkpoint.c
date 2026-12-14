// SPDX-License-Identifier: GPL-2.0

/* Model the disk separately from dirty buffers so a failed flush does not
 * accidentally count as persistence in the assertions. */
struct d04_disk {
	struct dm_dev dev;
	unsigned int reads;
	unsigned int flushes;
	unsigned int fail_read;
	unsigned int fail_flush;
	unsigned long dirty;
	u8 disk[TEST_BLOCKS][BLOCK_BYTES];
	u8 cache[TEST_BLOCKS][BLOCK_BYTES];
	u8 log[BLOCK_BYTES];
};

static void *d04_new(struct dm_bufio_client *c, sector_t block,
		     struct dm_buffer **bp)
{
	struct d04_disk *d = (void *)c;

	if (block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	*bp = (void *)(d->cache[block]);
	return d->cache[block];
}

static void *d04_read(struct dm_bufio_client *c, sector_t block,
		      struct dm_buffer **bp)
{
	struct d04_disk *d = (void *)c;
	void *data = d04_new(c, block, bp);

	if (++d->reads == d->fail_read)
		return ERR_PTR(-EIO);
	if (!IS_ERR(data) && !(d->dirty & BIT(block)))
		memcpy(data, d->disk[block], BLOCK_BYTES);
	return data;
}

static void d04_dirty(struct dm_buffer *b)
{
	struct trim_fixture *f = kunit_get_current_test()->priv;
	struct d04_disk *d = (void *)f->bc.bufio;
	unsigned int block = ((u8 *)b - &d->cache[0][0]) / BLOCK_BYTES;

	set_bit(block, &d->dirty);
}

static int d04_flush(struct dm_bufio_client *c)
{
	struct d04_disk *d = (void *)c;
	unsigned int block;

	if (++d->flushes == d->fail_flush)
		return -EIO;
	for_each_set_bit(block, &d->dirty, TEST_BLOCKS)
		memcpy(d->disk[block], d->cache[block], BLOCK_BYTES);
	d->dirty = 0;
	return 0;
}

static void d04_release(struct dm_buffer *b) { }
static void d04_forget(struct dm_bufio_client *c, sector_t block) { }

static int d04_init(struct kunit *test)
{
	struct d04_disk *d;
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
	f->bc.workqueue = alloc_ordered_workqueue("d04_bow", 0);
	if (!f->bc.workqueue) {
		trim_exit(test);
		return -ENOMEM;
	}
	f->bc.bufio = (void *)d;
	f->bc.log_sector = (void *)d->log;
	f->bc.dev = &d->dev;
	memset(d->disk[0], 0xa4, BLOCK_BYTES);

	kunit_activate_static_stub(test, d03_bufio_new, d04_new);
	kunit_activate_static_stub(test, d03_bufio_read, d04_read);
	kunit_activate_static_stub(test, d03_bufio_release, d04_release);
	kunit_activate_static_stub(test, d03_bufio_mark_dirty, d04_dirty);
	kunit_activate_static_stub(test, d03_bufio_forget, d04_forget);
	kunit_activate_static_stub(test, d03_bufio_flush, d04_flush);
	return 0;
}

static void d04_exit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	destroy_workqueue(f->bc.workqueue);
	trim_exit(test);
}

static void *d04_fail_alloc(size_t size, gfp_t flags)
{
	struct kunit *test = kunit_get_current_test();
	struct trim_fixture *f = test->priv;

	if (f->allocations_left-- == 0)
		return NULL;
	return kzalloc(size, flags);
}

static void d04_expect_trim(struct kunit *test, unsigned long free)
{
	struct trim_fixture *f = test->priv;
	struct rb_node *node;

	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), TRIM);
	expect_free(test, free);
	for (node = rb_first(&f->bc.ranges); node; node = rb_next(node)) {
		struct bow_range *br = rb_entry(node, struct bow_range, node);

		if (br->type != TOP)
			KUNIT_EXPECT_EQ(test, br->type,
					block_mask(br) & free ? TRIMMED : UNCHANGED);
	}
}

static void d04_no_reserve(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, write_blocks(test, 1, 6), DM_MAPIO_REMAPPED);
	KUNIT_EXPECT_EQ(test, prepare_log(&f->bc), BLK_STS_NOSPC);
	d04_expect_trim(test, 0);
}

static void d04_early_alloc_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	int i;

	/* Make both block zero and the first free block need a split. */
	KUNIT_ASSERT_EQ(test, write_blocks(test, 1, 1), DM_MAPIO_REMAPPED);
	kunit_activate_static_stub(test, bow_alloc, d04_fail_alloc);
	for (i = 0; i < 2; i++) {
		f->allocations_left = i;
		KUNIT_EXPECT_EQ(test, prepare_log(&f->bc), BLK_STS_RESOURCE);
		d04_expect_trim(test, GENMASK(6, 2));
	}
}

static void d04_one_reserve(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;

	KUNIT_ASSERT_EQ(test, write_blocks(test, 1, 5), DM_MAPIO_REMAPPED);
	KUNIT_EXPECT_EQ(test, prepare_log(&f->bc), BLK_STS_NOSPC);
	KUNIT_EXPECT_EQ(test, d->reads, 0U);
	KUNIT_EXPECT_EQ(test, d->flushes, 0U);
	d04_expect_trim(test, BIT(6));
}

static void d04_last_alloc_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;

	KUNIT_ASSERT_EQ(test, write_blocks(test, 1, 1), DM_MAPIO_REMAPPED);
	f->allocations_left = 2;
	kunit_activate_static_stub(test, bow_alloc, d04_fail_alloc);
	KUNIT_EXPECT_EQ(test, prepare_log(&f->bc), BLK_STS_RESOURCE);
	KUNIT_EXPECT_EQ(test, d->reads, 0U);
	KUNIT_EXPECT_EQ(test, d->flushes, 0U);
	d04_expect_trim(test, GENMASK(6, 2));
	if (d->reads)
		return; /* Original driver changed types; a retry is unsafe. */

	kunit_deactivate_static_stub(test, bow_alloc);
	KUNIT_ASSERT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), CHECKPOINT);
	KUNIT_EXPECT_EQ(test, ((struct log_sector *)d->disk[0])->magic, MAGIC);
	/* D13: the head mirror takes block 6, so blocks 4 and 5 stay free. */
	expect_free(test, GENMASK(5, 4));
}

static void d04_expect_blocked(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct dm_target ti = { .private = &f->bc };
	struct bio bio;

	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(0, 1);
	KUNIT_EXPECT_EQ(test, dm_bow_map(&ti, &bio), DM_MAPIO_KILL);
	bio_uninit(&bio);

	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE | REQ_PREFLUSH);
	KUNIT_EXPECT_EQ(test, dm_bow_map(&ti, &bio), DM_MAPIO_KILL);
	bio_uninit(&bio);
}

static void d04_activation_read_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;

	d->fail_read = 1;
	KUNIT_EXPECT_LT(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), TRIM);
	KUNIT_EXPECT_EQ(test, d->flushes, 0U);
	KUNIT_EXPECT_EQ(test, d->disk[0][0], 0xa4);
	d04_expect_blocked(test);
}

static void d04_activation_head_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;

	d->fail_flush = 3;
	KUNIT_EXPECT_LT(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), TRIM);
	KUNIT_EXPECT_EQ(test, d->flushes, 3U);
	KUNIT_EXPECT_EQ(test, d->disk[0][0], 0xa4);
	KUNIT_EXPECT_EQ(test, d->disk[1][0], 0xa4);
	KUNIT_EXPECT_EQ(test, d->disk[2][0], 0xa4);
	d04_expect_blocked(test);
}

static void d04_checkpoint_copy_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;
	struct bio bio;
	struct write_work work = { .bc = &f->bc, .bio = &bio };

	KUNIT_ASSERT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 1);
	d->disk[7][0] = 0xc7;
	d->fail_flush = d->flushes + 1;
	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(7, 1);
	bow_write(&work.work);
	KUNIT_EXPECT_EQ(test, bio.bi_status, BLK_STS_IOERR);
	bio_uninit(&bio);
	KUNIT_EXPECT_EQ(test, d->disk[7][0], 0xc7);
	KUNIT_EXPECT_EQ(test, ((struct log_sector *)d->disk[0])->count, 1U);
	d04_expect_blocked(test);
}

static void d04_commit_flush_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;

	KUNIT_ASSERT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 1);
	d->fail_flush = d->flushes + 1;
	KUNIT_EXPECT_LT(test, state_store(&f->bc.kobj_holder.kobj, NULL, "2", 1), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), CHECKPOINT);
	d04_expect_blocked(test);
	KUNIT_EXPECT_LT(test, state_store(&f->bc.kobj_holder.kobj, NULL, "2", 1), 0);
	KUNIT_EXPECT_EQ(test, d->flushes, d->fail_flush);
}

static void d04_backup_alloc_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;
	struct bvec_iter it = blocks(6, 1);

	KUNIT_ASSERT_EQ(test, write_blocks(test, 5, 2), DM_MAPIO_REMAPPED);
	KUNIT_ASSERT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 1);
	f->allocations_left = 1;
	kunit_activate_static_stub(test, bow_alloc, d04_fail_alloc);
	KUNIT_EXPECT_EQ(test, prepare_one_range(&f->bc, &it), BLK_STS_RESOURCE);
	/* D13: the activation head write flushes the mirror too. */
	KUNIT_EXPECT_EQ(test, d->flushes, 4U);
	expect_free(test, BIT(3));
}

static struct kunit_case d04_cases[] = {
	KUNIT_CASE(d04_no_reserve),
	KUNIT_CASE(d04_one_reserve),
	KUNIT_CASE(d04_last_alloc_failure),
	KUNIT_CASE(d04_early_alloc_failure),
	KUNIT_CASE(d04_activation_read_failure),
	KUNIT_CASE(d04_activation_head_failure),
	KUNIT_CASE(d04_checkpoint_copy_failure),
	KUNIT_CASE(d04_backup_alloc_failure),
	KUNIT_CASE(d04_commit_flush_failure),
	{}
};

static struct kunit_suite d04_suite = {
	.name = "d04_checkpoint",
	.init = d04_init,
	.exit = d04_exit,
	.test_cases = d04_cases,
};
kunit_test_suite(d04_suite);
