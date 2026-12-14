// SPDX-License-Identifier: GPL-2.0
/* D07-unchanged-partial-split. Failed before D04; passes with D04 preflight. */
static void *d07_fail_second_alloc(size_t size, gfp_t flags)
{
	struct kunit *test = kunit_get_current_test();
	struct trim_fixture *f = test->priv;

	if (!f->allocations_left--)
		return NULL;
	return kzalloc(size, flags);
}

static void d07_failed_source_split_preserves_free_extent(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct bow_context *bc = &f->bc;
	struct bvec_iter bi_iter = blocks(7, 1);
	struct bow_range *source, *free;
	int ret;

	/* Shrink free space to [1,6), leaving [6,8) as the source extent. */
	KUNIT_ASSERT_EQ(test, write_blocks(test, 6, 1), DM_MAPIO_REMAPPED);
	source = find_first_overlapping_range(&bc->ranges, &bi_iter);
	KUNIT_ASSERT_NOT_NULL(test, source);
	KUNIT_ASSERT_EQ(test, range_size(source), 2ULL * BLOCK_BYTES);

	/* Splitting the destination succeeds; splitting the source fails.
	 * No dm-bufio operation should be reached.
	 */
	f->allocations_left = 1;
	kunit_activate_static_stub(test, bow_alloc, d07_fail_second_alloc);
	ret = prepare_unchanged_range(bc, source, &bi_iter, true);
	kunit_deactivate_static_stub(test, bow_alloc);

	KUNIT_EXPECT_EQ(test, ret, BLK_STS_RESOURCE);
	KUNIT_EXPECT_EQ(test, bc->trims_total, 5ULL * BLOCK_BYTES);
	free = find_free_range(bc);
	KUNIT_ASSERT_NOT_NULL(test, free);
	KUNIT_EXPECT_EQ(test, free->sector, (sector_t)SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, range_size(free), 5ULL * BLOCK_BYTES);
}

static struct kunit_case d07_split_cases[] = {
	KUNIT_CASE(d07_failed_source_split_preserves_free_extent),
	{}
};

static struct kunit_suite d07_split_suite = {
	.name = "d07_split_audit",
	.init = trim_init,
	.exit = trim_exit,
	.test_cases = d07_split_cases,
};

kunit_test_suite(d07_split_suite);
