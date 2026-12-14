// SPDX-License-Identifier: GPL-2.0

struct d03_io {
	struct trim_fixture *trim;
	int read_error, new_error, flush_error;
	unsigned int held, dirty, flushed, forgotten;
	u8 data[TEST_BLOCKS][BLOCK_BYTES];
};

static struct d03_io *d03_current_io(void)
{
	return kunit_get_current_test()->priv;
}

static void *d03_get_buffer(sector_t block, struct dm_buffer **bp, int err)
{
	struct d03_io *io = d03_current_io();
	struct kunit *test = kunit_get_current_test();

	if (err) {
		/* No buffer reference is returned. Use a sentinel so a bogus
		 * release fails the test without crashing the baseline kernel.
		 */
		*bp = NULL;
		return ERR_PTR(err);
	}
	if (block >= TEST_BLOCKS) {
		KUNIT_FAIL(test, "invalid buffer block %llu", block);
		return ERR_PTR(-EIO);
	}
	KUNIT_EXPECT_EQ(test, io->held & BIT(block), 0UL);
	io->held |= BIT(block);
	*bp = (struct dm_buffer *)io->data[block];
	return io->data[block];
}

static void *d03_read(struct dm_bufio_client *c, sector_t block,
		      struct dm_buffer **bp)
{
	return d03_get_buffer(block, bp, d03_current_io()->read_error);
}

static void *d03_new(struct dm_bufio_client *c, sector_t block,
		     struct dm_buffer **bp)
{
	return d03_get_buffer(block, bp, d03_current_io()->new_error);
}

static unsigned int d03_held_block(struct dm_buffer *b)
{
	struct d03_io *io = d03_current_io();
	unsigned int i;

	for (i = 0; i < TEST_BLOCKS; i++)
		if (b == (struct dm_buffer *)io->data[i] && io->held & BIT(i))
			return i;
	KUNIT_FAIL(kunit_get_current_test(), "operation on an unacquired buffer");
	return TEST_BLOCKS;
}

static void d03_release(struct dm_buffer *b)
{
	unsigned int block = d03_held_block(b);

	if (block < TEST_BLOCKS)
		d03_current_io()->held &= ~BIT(block);
}

static void d03_mark_dirty(struct dm_buffer *b)
{
	if (d03_held_block(b) < TEST_BLOCKS)
		d03_current_io()->dirty++;
}

static void d03_forget(struct dm_bufio_client *c, sector_t block)
{
	d03_current_io()->forgotten++;
}

static int d03_flush(struct dm_bufio_client *c)
{
	struct d03_io *io = d03_current_io();

	KUNIT_EXPECT_EQ(kunit_get_current_test(), io->held, 0U);
	io->flushed++;
	return io->flush_error;
}

static int d03_init(struct kunit *test)
{
	struct d03_io *io = kunit_kzalloc(test, sizeof(*io), GFP_KERNEL);
	struct bow_context *bc;
	int ret;

	if (!io)
		return -ENOMEM;
	ret = trim_init(test);
	if (ret)
		return ret;
	io->trim = test->priv;
	bc = &io->trim->bc;
	bc->log_sector = kunit_kzalloc(test, BLOCK_BYTES, GFP_KERNEL);
	if (!bc->log_sector)
		goto fail;
	mutex_init(&bc->ranges_lock);
	mutex_init(&bc->state_lock);
	bc->workqueue = alloc_ordered_workqueue("d03", 0);
	if (!bc->workqueue)
		goto fail_mutexes;
	test->priv = io;

	kunit_activate_static_stub(test, d03_bufio_read, d03_read);
	kunit_activate_static_stub(test, d03_bufio_new, d03_new);
	kunit_activate_static_stub(test, d03_bufio_release, d03_release);
	kunit_activate_static_stub(test, d03_bufio_mark_dirty, d03_mark_dirty);
	kunit_activate_static_stub(test, d03_bufio_forget, d03_forget);
	kunit_activate_static_stub(test, d03_bufio_flush, d03_flush);
	return 0;

fail_mutexes:
	mutex_destroy(&bc->ranges_lock);
	mutex_destroy(&bc->state_lock);
fail:
	trim_exit(test);
	return -ENOMEM;
}

static void d03_exit(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct bow_context *bc = &io->trim->bc;

	KUNIT_EXPECT_EQ(test, io->held, 0U);
	destroy_workqueue(bc->workqueue);
	mutex_destroy(&bc->ranges_lock);
	mutex_destroy(&bc->state_lock);
	test->priv = io->trim;
	trim_exit(test);
}

static int d03_copy_one(struct d03_io *io)
{
	struct bow_context *bc = &io->trim->bc;
	struct bow_range *source, *dest;
	struct bvec_iter src = blocks(0, 1), dst = blocks(1, 1);
	int ret;

	source = find_first_overlapping_range(&bc->ranges, &src);
	dest = find_first_overlapping_range(&bc->ranges, &dst);
	ret = split_range(bc, &dest, &dst);
	if (ret)
		return ret;
	return copy_data(bc, source, dest, NULL);
}

static void d03_copy_read_error(struct kunit *test)
{
	struct d03_io *io = test->priv;

	io->read_error = -EIO;
	KUNIT_EXPECT_EQ(test, d03_copy_one(io), BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, io->dirty, 0U);
	KUNIT_EXPECT_EQ(test, io->flushed, 0U);
}

static void d03_copy_new_error(struct kunit *test)
{
	struct d03_io *io = test->priv;

	io->new_error = -ENOMEM;
	KUNIT_EXPECT_EQ(test, d03_copy_one(io), BLK_STS_RESOURCE);
	KUNIT_EXPECT_EQ(test, io->dirty, 0U);
	KUNIT_EXPECT_EQ(test, io->flushed, 0U);
}

static void d03_copy_flush_error(struct kunit *test)
{
	struct d03_io *io = test->priv;

	io->flush_error = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, d03_copy_one(io), BLK_STS_TIMEOUT);
	KUNIT_EXPECT_EQ(test, io->dirty, 1U);
	KUNIT_EXPECT_EQ(test, io->flushed, 1U);
}

static void d03_log_new_error(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct bow_context *bc = &io->trim->bc;

	io->new_error = -ENOMEM;
	KUNIT_EXPECT_EQ(test, add_log_entry(bc, 0, 8, BLOCK_BYTES, 0),
			BLK_STS_RESOURCE);
	KUNIT_EXPECT_EQ(test, bc->log_sector->count, 0U);
	KUNIT_EXPECT_EQ(test, io->dirty, 0U);
	KUNIT_EXPECT_EQ(test, io->flushed, 0U);
}

static void d03_log_flush_error(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct bow_context *bc = &io->trim->bc;

	io->flush_error = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, add_log_entry(bc, 0, 8, BLOCK_BYTES, 0),
			BLK_STS_TIMEOUT);
	KUNIT_EXPECT_EQ(test, io->dirty, 1U);
	KUNIT_EXPECT_EQ(test, io->flushed, 1U);
}

static void d03_rollover_copy_error(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct bow_context *bc = &io->trim->bc;
	u32 count;

	KUNIT_ASSERT_EQ(test, prepare_log(bc), BLK_STS_OK);
	count = (BLOCK_BYTES - sizeof(struct log_sector)) /
		sizeof(struct log_entry);
	bc->log_sector->count = count;
	io->read_error = -EIO;
	KUNIT_EXPECT_EQ(test, add_log_entry(bc, 0, 8, BLOCK_BYTES, 0),
			BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, bc->log_sector->sequence, 0U);
	KUNIT_EXPECT_EQ(test, bc->log_sector->count, count);
	/* D13: each head write flushes the mirror and then block 0. */
	KUNIT_EXPECT_EQ(test, io->flushed, 4U);
}

static ssize_t d03_store(struct d03_io *io, const char *text, size_t size)
{
	return state_store(&io->trim->bc.kobj_holder.kobj, &attr_state,
			   text, size);
}

static void d03_state_bad_input(struct kunit *test)
{
	struct d03_io *io = test->priv;

	KUNIT_EXPECT_EQ(test, d03_store(io, "1garbage", 8), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&io->trim->bc.state), TRIM);
	KUNIT_EXPECT_EQ(test, io->flushed, 0U);
}

static void d03_state_no_space(struct kunit *test)
{
	struct d03_io *io = test->priv;

	struct bio bio;
	int ret;

	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(1, 6);
	ret = remove_trim(&io->trim->bc, &bio);
	bio_uninit(&bio);
	KUNIT_ASSERT_EQ(test, ret, DM_MAPIO_REMAPPED);
	KUNIT_EXPECT_EQ(test, d03_store(io, "1\n", 2), -ENOSPC);
	KUNIT_EXPECT_EQ(test, atomic_read(&io->trim->bc.state), TRIM);
	KUNIT_EXPECT_EQ(test, io->flushed, 0U);
}

static void d03_state_commit_error(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct bow_context *bc = &io->trim->bc;

	KUNIT_ASSERT_EQ(test, d03_store(io, "1\n", 2), 2);
	io->new_error = -ENOMEM;
	KUNIT_EXPECT_EQ(test, d03_store(io, "2", 1), -ENOMEM);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), CHECKPOINT);
	KUNIT_EXPECT_EQ(test, io->forgotten, 1U);
	KUNIT_EXPECT_EQ(test, io->flushed, 4U); /* D13: mirror flush */
}

static void d03_free_bytes(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct bow_context *bc = &io->trim->bc;
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_EXPECT_EQ(test, free_show(&bc->kobj_holder.kobj, &attr_free, buf),
			6);
	KUNIT_EXPECT_STREQ(test, buf, "24576\n");
}

static void d03_endio(struct bio *bio)
{
	unsigned int *completed = bio->bi_private;

	(*completed)++;
}

static void d03_write_bio_error(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct bow_context *bc = &io->trim->bc;
	unsigned int completed = 0;
	struct bio bio;
	struct write_work ww = { .bc = bc, .bio = &bio };

	KUNIT_ASSERT_EQ(test, d03_store(io, "1\n", 2), 2);
	io->read_error = -EIO;
	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(7, 1);
	bio.bi_end_io = d03_endio;
	bio.bi_private = &completed;
	bow_write(&ww.work);
	KUNIT_EXPECT_EQ(test, completed, 1U);
	KUNIT_EXPECT_EQ(test, bio.bi_status, BLK_STS_IOERR);
	bio_uninit(&bio);
}

static void d03_map_unsupported_discard(struct kunit *test)
{
	struct d03_io *io = test->priv;
	struct dm_target ti = { .private = &io->trim->bc };
	unsigned int completed = 0;
	struct bio bio;

	atomic_set(&io->trim->bc.state, COMMITTED);
	bio_init(&bio, NULL, NULL, 0, REQ_OP_DISCARD);
	bio.bi_iter = blocks(1, 1);
	bio.bi_end_io = d03_endio;
	bio.bi_private = &completed;
	KUNIT_EXPECT_EQ(test, dm_bow_map(&ti, &bio), DM_MAPIO_SUBMITTED);
	KUNIT_EXPECT_EQ(test, completed, 1U);
	KUNIT_EXPECT_EQ(test, bio.bi_status, BLK_STS_NOTSUPP);
	bio_uninit(&bio);
}

static struct kunit_case d03_cases[] = {
	KUNIT_CASE(d03_copy_read_error),
	KUNIT_CASE(d03_copy_new_error),
	KUNIT_CASE(d03_copy_flush_error),
	KUNIT_CASE(d03_log_new_error),
	KUNIT_CASE(d03_log_flush_error),
	KUNIT_CASE(d03_rollover_copy_error),
	KUNIT_CASE(d03_state_bad_input),
	KUNIT_CASE(d03_state_no_space),
	KUNIT_CASE(d03_state_commit_error),
	KUNIT_CASE(d03_free_bytes),
	KUNIT_CASE(d03_write_bio_error),
	KUNIT_CASE(d03_map_unsupported_discard),
	{}
};

static struct kunit_suite d03_suite = {
	.name = "d03_errors",
	.init = d03_init,
	.exit = d03_exit,
	.test_cases = d03_cases,
};

kunit_test_suite(d03_suite);
