// SPDX-License-Identifier: GPL-2.0
/* D01: TRIM split accounting and allocation failures. */

static void trim_prefix(struct kunit *test)
{
	expect_free(test, INITIAL_FREE);
	KUNIT_ASSERT_EQ(test, write_blocks(test, 1, 1), DM_MAPIO_REMAPPED);
	expect_free(test, GENMASK(6, 2));
}

static void trim_middle_retrim(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, write_blocks(test, 3, 2), DM_MAPIO_REMAPPED);
	expect_free(test, INITIAL_FREE & ~GENMASK(4, 3));
	discard(test, 2, 4);
	discard(test, 1, 6);
	expect_free(test, INITIAL_FREE);
}

static void trim_suffix_and_whole(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, write_blocks(test, 5, 2), DM_MAPIO_REMAPPED);
	expect_free(test, GENMASK(4, 1));
	KUNIT_ASSERT_EQ(test, write_blocks(test, 1, 5), DM_MAPIO_REMAPPED);
	expect_free(test, 0);
}

static void trim_checkpoint_write(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct bvec_iter iter = blocks(2, 1);

	KUNIT_ASSERT_EQ(test, prepare_one_range(&f->bc, &iter), BLK_STS_OK);
	expect_free(test, INITIAL_FREE & ~BIT(2));
}

static void trim_reserve_first_blocks(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct bow_range *br;
	struct bvec_iter iter;
	int i;

	/* The two reservations in prepare_log, without device I/O. */
	for (i = 1; i <= 2; i++) {
		br = find_free_range(&f->bc);
		KUNIT_ASSERT_NOT_NULL(test, br);
		iter = blocks(i, 1);
		KUNIT_ASSERT_EQ(test, split_range(&f->bc, &br, &iter), BLK_STS_OK);
		set_type(&f->bc, &br, i == 1 ? SECTOR0_CURRENT : BACKUP);
		expect_free(test, GENMASK(6, i + 1));
	}
}

static void *fail_split_allocation(size_t size, gfp_t flags)
{
	struct trim_fixture *f = kunit_get_current_test()->priv;

	if (f->allocations_left-- == 0)
		return NULL;
	return kzalloc(size, flags);
}

static void check_failed_write(struct kunit *test, int successful_allocations)
{
	struct trim_fixture *f = test->priv;

	f->allocations_left = successful_allocations;
	kunit_activate_static_stub(test, bow_alloc, fail_split_allocation);
	KUNIT_EXPECT_EQ(test, write_blocks(test, 3, 1), DM_MAPIO_KILL);
	kunit_deactivate_static_stub(test, bow_alloc);
	KUNIT_EXPECT_EQ(test, f->allocations_left, -1);
	expect_free(test, INITIAL_FREE);
	KUNIT_ASSERT_EQ(test, write_blocks(test, 3, 1), DM_MAPIO_REMAPPED);
	expect_free(test, INITIAL_FREE & ~BIT(3));
}

static void trim_first_allocation_fails(struct kunit *test)
{
	check_failed_write(test, 0);
}

static void trim_second_allocation_fails(struct kunit *test)
{
	check_failed_write(test, 1);
}

static struct kunit_case trim_cases[] = {
	KUNIT_CASE(trim_prefix),
	KUNIT_CASE(trim_middle_retrim),
	KUNIT_CASE(trim_suffix_and_whole),
	KUNIT_CASE(trim_checkpoint_write),
	KUNIT_CASE(trim_reserve_first_blocks),
	KUNIT_CASE(trim_first_allocation_fails),
	KUNIT_CASE(trim_second_allocation_fails),
	{}
};

static struct kunit_suite trim_suite = {
	.name = "dm-bow-trim",
	.init = trim_init,
	.exit = trim_exit,
	.test_cases = trim_cases,
};

kunit_test_suite(trim_suite);
