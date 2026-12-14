// SPDX-License-Identifier: GPL-2.0
/*
 * D07 audit coverage: state order, a successful commit, and reads of block
 * zero after a failed activation. Uses the D04 disk model (d04_init), which
 * suites.inc includes before this file.
 */

static ssize_t d07_store(struct kunit *test, const char *text)
{
	struct trim_fixture *f = test->priv;

	return state_store(&f->bc.kobj_holder.kobj, NULL, text, strlen(text));
}

static void d07_state_order_and_commit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;
	unsigned int live;

	/* Only the next state is accepted; nothing is written on refusal. */
	KUNIT_EXPECT_EQ(test, d07_store(test, "2"), -EINVAL);
	KUNIT_EXPECT_EQ(test, d07_store(test, "0"), -EINVAL);
	KUNIT_EXPECT_EQ(test, d07_store(test, "3"), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), TRIM);
	KUNIT_EXPECT_EQ(test, d->flushes, 0U);

	KUNIT_ASSERT_EQ(test, d07_store(test, "1\n"), 2);
	KUNIT_EXPECT_EQ(test, ((struct log_sector *)d->disk[0])->magic, MAGIC);
	KUNIT_EXPECT_EQ(test, d07_store(test, "1"), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), CHECKPOINT);

	/* A redirected block-0 write lands on the live copy outside dm-bufio.
	 * Commit must copy the device bytes, not a cached copy.
	 */
	live = f->bc.log_sector->sector0 / SECTORS_PER_TEST_BLOCK;
	KUNIT_ASSERT_GT(test, live, 0U);
	KUNIT_ASSERT_LT(test, live, (unsigned int)TEST_BLOCKS);
	memset(d->disk[live], 0x5e, BLOCK_BYTES);

	KUNIT_ASSERT_EQ(test, d07_store(test, "2"), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), COMMITTED);
	KUNIT_EXPECT_EQ(test, memcmp(d->disk[0], d->disk[live], BLOCK_BYTES), 0);
	KUNIT_EXPECT_EQ(test, d->disk[0][BLOCK_BYTES - 1], 0x5e);

	KUNIT_EXPECT_EQ(test, d07_store(test, "3"), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), COMMITTED);
}

/* After a failed activation block 0 may hold the head or the original.
 * Reads that start at sector 0 must fail, like writes.
 */
static void d07_failed_activation_kills_block0_read(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d04_disk *d = (void *)f->bc.bufio;
	struct dm_target ti = { .private = &f->bc };
	struct bio bio;

	d->fail_flush = 3; /* The head flush. */
	KUNIT_EXPECT_LT(test, d07_store(test, "1"), 0);
	KUNIT_EXPECT_TRUE(test, f->bc.failed);

	bio_init(&bio, NULL, NULL, 0, REQ_OP_READ);
	bio.bi_iter = blocks(0, 1);
	KUNIT_EXPECT_EQ(test, dm_bow_map(&ti, &bio), DM_MAPIO_KILL);
	bio_uninit(&bio);

	KUNIT_EXPECT_EQ(test, d07_store(test, "1"), -EIO);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), TRIM);
}

static struct kunit_case d07_state_cases[] = {
	KUNIT_CASE(d07_state_order_and_commit),
	KUNIT_CASE(d07_failed_activation_kills_block0_read),
	{}
};

static struct kunit_suite d07_state_suite = {
	.name = "d07_state",
	.init = d04_init,
	.exit = d04_exit,
	.test_cases = d07_state_cases,
};
kunit_test_suite(d07_state_suite);
