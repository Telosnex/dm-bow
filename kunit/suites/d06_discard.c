// SPDX-License-Identifier: GPL-2.0
/* D06: discard and target geometry. */

/* A bad map must fail the test without ever submitting a physical discard. */
static struct bio *d06_reject_discard_split(struct bio *bio, int sectors, gfp_t gfp,
					struct bio_set *bs)
{
	KUNIT_FAIL(kunit_get_current_test(), "checkpoint discard reached bio_split");
	return ERR_PTR(-EINVAL);
}

static void d06_reject_discard_partial(struct bio *bio, unsigned int n_sectors)
{
	KUNIT_FAIL(kunit_get_current_test(),
		   "checkpoint discard reached dm_accept_partial_bio");
}

static void d06_count_discard_completions(struct bio *bio)
{
	unsigned int *count = bio->bi_private;

	++*count;
}

static void d06_check_checkpoint_discard(struct kunit *test, unsigned int first,
				      unsigned int count)
{
	struct trim_fixture *f = test->priv;
	struct dm_target ti = { .private = &f->bc };
	struct bvec_iter iter = blocks(first, count);
	/* Sufficient for safe detection of any attempted sector-zero remap. */
	struct log_sector log = { .sector0 = 4 * SECTORS_PER_TEST_BLOCK };
	unsigned int completions = 0;
	struct bio bio;

	f->bc.log_sector = &log;
	/* Also make a mistaken single-block remap safe with no backing device. */
	f->bc.forward_trims = false;
	mutex_init(&f->bc.state_lock);
	mutex_init(&f->bc.ranges_lock);
	atomic_set(&f->bc.state, CHECKPOINT);
	bio_init(&bio, NULL, NULL, 0, REQ_OP_DISCARD);
	bio.bi_iter = iter;
	bio.bi_private = &completions;
	bio.bi_end_io = d06_count_discard_completions;

	kunit_activate_static_stub(test, bow_bio_split, d06_reject_discard_split);
	kunit_activate_static_stub(test, bow_accept_partial_bio,
				   d06_reject_discard_partial);
	KUNIT_EXPECT_EQ(test, dm_bow_map(&ti, &bio), DM_MAPIO_SUBMITTED);
	kunit_deactivate_static_stub(test, bow_accept_partial_bio);
	kunit_deactivate_static_stub(test, bow_bio_split);
	KUNIT_EXPECT_EQ(test, completions, 1U);
	KUNIT_EXPECT_EQ(test, bio.bi_status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, bio.bi_iter.bi_sector, iter.bi_sector);
	KUNIT_EXPECT_EQ(test, bio.bi_iter.bi_size, iter.bi_size);
	expect_free(test, INITIAL_FREE);
	bio_uninit(&bio);
	mutex_destroy(&f->bc.ranges_lock);
	mutex_destroy(&f->bc.state_lock);
	f->bc.log_sector = NULL;
}

static void d06_checkpoint_discard_block_zero(struct kunit *test)
{
	d06_check_checkpoint_discard(test, 0, 1);
}

static void d06_checkpoint_discard_zero_to_end(struct kunit *test)
{
	d06_check_checkpoint_discard(test, 0, TEST_BLOCKS);
}

static void d06_checkpoint_discard_nonzero_to_end(struct kunit *test)
{
	d06_check_checkpoint_discard(test, 1, TEST_BLOCKS - 1);
}

static void d06_expect_trim(struct kunit *test, sector_t sector, unsigned int nr_sectors)
{
	struct trim_fixture *f = test->priv;
	struct bio bio;
	unsigned int completions = 0;

	bio_init(&bio, NULL, NULL, 0, REQ_OP_DISCARD);
	bio.bi_iter.bi_sector = sector;
	bio.bi_iter.bi_size = nr_sectors * SECTOR_SIZE;
	bio.bi_private = &completions;
	bio.bi_end_io = d06_count_discard_completions;
	KUNIT_EXPECT_EQ(test, add_trim(&f->bc, &bio), DM_MAPIO_SUBMITTED);
	KUNIT_EXPECT_EQ(test, completions, 1U);
	KUNIT_EXPECT_EQ(test, bio.bi_status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, bio.bi_iter.bi_sector, sector);
	KUNIT_EXPECT_EQ(test, bio.bi_iter.bi_size, nr_sectors * SECTOR_SIZE);
	bio_uninit(&bio);
}

static void d06_expect_aligned_ranges(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct rb_node *node;

	for (node = rb_first(&f->bc.ranges); node; node = rb_next(node)) {
		struct bow_range *br = rb_entry(node, struct bow_range, node);

		KUNIT_EXPECT_TRUE(test, IS_ALIGNED(br->sector, SECTORS_PER_TEST_BLOCK));
	}
}

static void d06_trim_unaligned(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, write_blocks(test, 2, 3), DM_MAPIO_REMAPPED);
	expect_free(test, INITIAL_FREE & ~GENMASK(4, 2));
	/* A clipping at each edge leaves only block 3 eligible for backup. */
	d06_expect_trim(test, 2 * SECTORS_PER_TEST_BLOCK + 1,
			3 * SECTORS_PER_TEST_BLOCK - 2);
	d06_expect_aligned_ranges(test);
	expect_free(test, BIT(1) | BIT(3) | BIT(5) | BIT(6));
}

static void d06_trim_unaligned_to_end(struct kunit *test)
{
	/* Less than a whole block, ending exactly at the volume end. */
	d06_expect_trim(test, 7 * SECTORS_PER_TEST_BLOCK + 1,
			SECTORS_PER_TEST_BLOCK - 1);
	d06_expect_aligned_ranges(test);
	expect_free(test, INITIAL_FREE);
}

static void d06_trim_and_rewrite_extents(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, write_blocks(test, 2, 1), DM_MAPIO_REMAPPED);
	KUNIT_ASSERT_EQ(test, write_blocks(test, 5, 1), DM_MAPIO_REMAPPED);
	expect_free(test, BIT(1) | BIT(3) | BIT(4) | BIT(6));

	/* Discard across multiple trimmed and live extents, up to TOP. */
	discard(test, 4, 4);
	expect_free(test, BIT(1) | GENMASK(7, 3));
	KUNIT_ASSERT_EQ(test, write_blocks(test, 1, 6), DM_MAPIO_REMAPPED);
	expect_free(test, BIT(7));
	KUNIT_ASSERT_EQ(test, write_blocks(test, 7, 1), DM_MAPIO_REMAPPED);
	expect_free(test, 0);
}

static void *d06_fail_context_alloc(size_t size, gfp_t flags)
{
	KUNIT_FAIL(kunit_get_current_test(), "invalid target reached allocation");
	return NULL;
}

static void d06_nonzero_target_offset(struct kunit *test)
{
	struct dm_target ti = {
		.begin = SECTORS_PER_TEST_BLOCK,
		.len = TEST_BLOCKS * SECTORS_PER_TEST_BLOCK,
	};
	char *argv[] = { "unused" };

	kunit_activate_static_stub(test, bow_alloc, d06_fail_context_alloc);
	KUNIT_EXPECT_EQ(test, dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv), -EINVAL);
	KUNIT_EXPECT_NULL(test, ti.private);
}

static void d06_singleton_target(struct kunit *test)
{
	/* The DM table loader enforces this flag in both target orders. */
	KUNIT_EXPECT_TRUE(test, dm_target_needs_singleton(&bow_target));
}

static void d06_trim_block_zero(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct bow_range *first;

	discard(test, 0, 1);
	expect_free(test, INITIAL_FREE);
	discard(test, 0, TEST_BLOCKS);
	expect_free(test, GENMASK(TEST_BLOCKS - 1, 1));
	first = rb_entry(rb_first(&f->bc.ranges), struct bow_range, node);
	KUNIT_EXPECT_EQ(test, first->type, UNCHANGED);
	KUNIT_EXPECT_EQ(test, range_top(first), (sector_t)SECTORS_PER_TEST_BLOCK);
}

static void d06_overlap_at_or_past_end(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	unsigned int start;

	for (start = TEST_BLOCKS; start <= TEST_BLOCKS + 1; ++start) {
		struct bvec_iter iter = blocks(start, 1);
		struct bio bio;

		KUNIT_EXPECT_NULL(test,
			find_first_overlapping_range(&f->bc.ranges, &iter));
		KUNIT_EXPECT_EQ(test, prepare_one_range(&f->bc, &iter), BLK_STS_IOERR);
		KUNIT_EXPECT_EQ(test, write_blocks(test, start, 1), DM_MAPIO_KILL);
		bio_init(&bio, NULL, NULL, 0, REQ_OP_DISCARD);
		bio.bi_iter = iter;
		KUNIT_EXPECT_EQ(test, add_trim(&f->bc, &bio), DM_MAPIO_KILL);
		bio_uninit(&bio);
	}
	expect_free(test, INITIAL_FREE);
}

/* A real lower DM disk, so the constructor can read its queue limits. */
#define D06_SECTORS 64
#define D06_MODE (BLK_OPEN_READ | BLK_OPEN_WRITE)

struct d06_geom {
	struct mapped_device *lower;
	struct mapped_device *upper;
	struct dm_table *table;
	char dev_name[32];
};

static void d06_destroy_md(void *data)
{
	struct mapped_device *md = data;

	dm_put(md);
	dm_destroy(md);
}

static void d06_destroy_table(void *data)
{
	dm_table_destroy(data);
}

static int d06_geom_setup(struct kunit *test, struct d06_geom *g,
			  unsigned int lower_block)
{
	struct dm_table *lower_table = NULL, *old;
	struct request_queue *q;
	struct queue_limits lim;
	char empty[] = "";
	dev_t dev;
	int ret;

	ret = dm_create(DM_ANY_MINOR, &g->lower);
	if (ret)
		return ret;
	ret = kunit_add_action_or_reset(test, d06_destroy_md, g->lower);
	if (ret)
		return ret;
	ret = dm_table_create(&lower_table, D06_MODE, 1, g->lower);
	if (ret)
		return ret;
	ret = dm_table_add_target(lower_table, "error", 0, D06_SECTORS, empty);
	if (!ret)
		ret = dm_table_complete(lower_table);
	if (!ret)
		ret = dm_setup_md_queue(g->lower, lower_table);
	if (!ret)
		ret = dm_suspend(g->lower, 0);
	if (!ret) {
		old = dm_swap_table(g->lower, lower_table);
		if (IS_ERR(old)) {
			ret = PTR_ERR(old);
		} else {
			dm_table_destroy(old);
			lower_table = NULL;
		}
	}
	if (lower_table)
		dm_table_destroy(lower_table);
	if (ret)
		return ret;
	ret = dm_resume(g->lower);
	if (ret)
		return ret;

	/* Model a 4Kn disk: raise the lower logical block size. */
	q = dm_disk(g->lower)->queue;
	lim = queue_limits_start_update(q);
	lim.logical_block_size = lower_block;
	lim.physical_block_size = max(lim.physical_block_size, lower_block);
	lim.io_min = max(lim.io_min, lower_block);
	ret = queue_limits_commit_update(q, &lim);
	if (ret)
		return ret;

	dev = disk_devt(dm_disk(g->lower));
	snprintf(g->dev_name, sizeof(g->dev_name), "%u:%u", MAJOR(dev), MINOR(dev));
	ret = dm_create(DM_ANY_MINOR, &g->upper);
	if (ret)
		return ret;
	ret = kunit_add_action_or_reset(test, d06_destroy_md, g->upper);
	if (ret)
		return ret;
	ret = dm_table_create(&g->table, D06_MODE, 1, g->upper);
	if (ret)
		return ret;
	return kunit_add_action_or_reset(test, d06_destroy_table, g->table);
}

static int d06_ctr_on(struct kunit *test, struct d06_geom *g,
		      struct dm_target *ti, char *block_arg)
{
	char *argv[] = { g->dev_name, "1", block_arg };

	*ti = (struct dm_target) { .table = g->table, .len = D06_SECTORS };
	return dm_bow_ctr(ti, block_arg ? ARRAY_SIZE(argv) : 1, argv);
}

static void d06_block_size_floor(struct kunit *test)
{
	struct d06_geom g = {};
	struct dm_target ti;
	char small[] = "block_size:512", same[] = "block_size:4096";

	KUNIT_ASSERT_EQ(test, d06_geom_setup(test, &g, 4096), 0);
	KUNIT_ASSERT_EQ(test, bdev_logical_block_size(dm_disk(g.lower)->part0), 4096U);

	/* Below the lower logical block size: refuse before any I/O. */
	KUNIT_EXPECT_EQ(test, d06_ctr_on(test, &g, &ti, small), -EINVAL);
	KUNIT_EXPECT_NOT_NULL(test, ti.error);
	KUNIT_EXPECT_NULL(test, ti.private);
	if (ti.private)
		dm_bow_dtr(&ti); /* Unfixed driver: do not leak the device. */
	KUNIT_EXPECT_TRUE(test, list_empty(dm_table_get_devices(g.table)));

	/* Equal to it, and the default, still work. */
	KUNIT_ASSERT_EQ(test, d06_ctr_on(test, &g, &ti, same), 0);
	KUNIT_EXPECT_EQ(test, ((struct bow_context *)ti.private)->block_size, 4096U);
	dm_bow_dtr(&ti);
	KUNIT_ASSERT_EQ(test, d06_ctr_on(test, &g, &ti, NULL), 0);
	KUNIT_EXPECT_EQ(test, ((struct bow_context *)ti.private)->block_size, 4096U);
	dm_bow_dtr(&ti);
}

static struct kunit_case d06_discard_cases[] = {
	KUNIT_CASE(d06_checkpoint_discard_block_zero),
	KUNIT_CASE(d06_checkpoint_discard_zero_to_end),
	KUNIT_CASE(d06_checkpoint_discard_nonzero_to_end),
	KUNIT_CASE(d06_trim_unaligned),
	KUNIT_CASE(d06_trim_unaligned_to_end),
	KUNIT_CASE(d06_trim_and_rewrite_extents),
	KUNIT_CASE(d06_trim_block_zero),
	KUNIT_CASE(d06_overlap_at_or_past_end),
	{}
};

static struct kunit_suite d06_discard_suite = {
	.name = "d06_discard",
	.init = trim_init,
	.exit = trim_exit,
	.test_cases = d06_discard_cases,
};

kunit_test_suite(d06_discard_suite);

static struct kunit_case d06_geometry_cases[] = {
	KUNIT_CASE(d06_nonzero_target_offset),
	KUNIT_CASE(d06_singleton_target),
	KUNIT_CASE(d06_block_size_floor),
	{}
};

static struct kunit_suite d06_geometry_suite = {
	.name = "d06_geometry",
	.test_cases = d06_geometry_cases,
};

kunit_test_suite(d06_geometry_suite);
