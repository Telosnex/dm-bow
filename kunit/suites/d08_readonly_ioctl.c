// SPDX-License-Identifier: GPL-2.0
/*
 * D08: read-only tables and lower devices, state changes while suspended,
 * and the TABLE status line. The ioctl tests (D10) are in s03_ioctl.c.
 *
 * Fixture: a real DM "error" device as the lower device, and an empty upper
 * DM device.
 */
#include <linux/dm-ioctl.h>

#define D08_SECTORS 64
#define D08_RW (BLK_OPEN_READ | BLK_OPEN_WRITE)

struct d08_fixture {
	struct mapped_device *lower;
	struct mapped_device *upper;
	struct dm_table *table;
	char dev_name[32];
};

static void d08_destroy_md(void *data)
{
	struct mapped_device *md = data;

	dm_put(md);
	dm_destroy(md);
}

static void d08_destroy_table(void *data)
{
	struct d08_fixture *f = data;

	if (f->table)
		dm_table_destroy(f->table);
}

static void d08_destroy_table_ptr(void *data)
{
	dm_table_destroy(data);
}

static void d08_lower_rw(void *data)
{
	struct d08_fixture *f = data;

	set_disk_ro(dm_disk(f->lower), false);
}

/* Make *table live on md. md owns the table afterwards. */
static int d08_install(struct mapped_device *md, struct dm_table **table)
{
	struct dm_table *old;
	int ret;

	ret = dm_table_complete(*table);
	if (ret)
		return ret;
	ret = dm_setup_md_queue(md, *table);
	if (ret)
		return ret;
	ret = dm_suspend(md, 0);
	if (ret)
		return ret;
	old = dm_swap_table(md, *table);
	if (IS_ERR(old))
		return PTR_ERR(old);
	dm_table_destroy(old);
	*table = NULL;
	return 0;
}

static int d08_init(struct kunit *test)
{
	struct d08_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	struct dm_table *lower_table = NULL;
	char empty[] = "";
	dev_t dev;
	int ret;

	if (!f)
		return -ENOMEM;
	test->priv = f;
	ret = dm_create(DM_ANY_MINOR, &f->lower);
	if (ret)
		return ret;
	ret = kunit_add_action_or_reset(test, d08_destroy_md, f->lower);
	if (ret)
		return ret;
	ret = dm_table_create(&lower_table, D08_RW, 1, f->lower);
	if (ret)
		return ret;
	ret = dm_table_add_target(lower_table, "error", 0, D08_SECTORS, empty);
	if (!ret)
		ret = d08_install(f->lower, &lower_table);
	if (lower_table)
		dm_table_destroy(lower_table);
	if (ret)
		return ret;
	ret = dm_resume(f->lower);
	if (ret)
		return ret;
	dev = disk_devt(dm_disk(f->lower));
	snprintf(f->dev_name, sizeof(f->dev_name), "%u:%u", MAJOR(dev), MINOR(dev));

	ret = dm_create(DM_ANY_MINOR, &f->upper);
	if (ret)
		return ret;
	return kunit_add_action_or_reset(test, d08_destroy_md, f->upper);
}

static void d08_new_table(struct kunit *test, blk_mode_t mode)
{
	struct d08_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, dm_table_create(&f->table, mode, 1, f->upper), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, d08_destroy_table,
						       f), 0);
}

/* The constructor must fail cleanly: error text, no context, no device. */
static void d08_expect_ctr_refused(struct kunit *test, blk_mode_t mode,
				   int expected)
{
	struct d08_fixture *f = test->priv;
	struct dm_target ti = { .len = D08_SECTORS };
	char *argv[] = { f->dev_name };
	int ret;

	d08_new_table(test, mode);
	ti.table = f->table;
	ret = dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv);
	KUNIT_EXPECT_EQ(test, ret, expected);
	if (!ret) {
		/* Old driver: the table loads and sysfs could start writes. */
		dm_bow_dtr(&ti);
		return;
	}
	KUNIT_EXPECT_NOT_NULL(test, ti.error);
	KUNIT_EXPECT_NULL(test, ti.private);
	KUNIT_EXPECT_TRUE(test, list_empty(dm_table_get_devices(f->table)));
}

/* D08: the DM table loader refuses bow in a read-only table. */
static void d08_readonly_table_load(struct kunit *test)
{
	struct d08_fixture *f = test->priv;
	char params[32];

	d08_new_table(test, BLK_OPEN_READ);
	strscpy(params, f->dev_name, sizeof(params));
	KUNIT_EXPECT_EQ(test, dm_table_add_target(f->table, "bow", 0,
						  D08_SECTORS, params), -EINVAL);
	KUNIT_EXPECT_EQ(test, f->table->num_targets, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(dm_table_get_devices(f->table)));
}

/* D08: the constructor itself also refuses a read-only table. */
static void d08_readonly_table_ctr(struct kunit *test)
{
	d08_expect_ctr_refused(test, BLK_OPEN_READ, -EINVAL);
}

/* D08: a lower device that is read-only is refused at load. */
static void d08_readonly_lower(struct kunit *test)
{
	struct d08_fixture *f = test->priv;

	set_disk_ro(dm_disk(f->lower), true);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, d08_lower_rw, f), 0);
	d08_expect_ctr_refused(test, D08_RW, -EROFS);
}

/* D08: a read-write table still loads after a refused one. */
static void d08_readwrite_table_loads(struct kunit *test)
{
	struct d08_fixture *f = test->priv;
	struct dm_target ti = { .len = D08_SECTORS };
	char *argv[] = { f->dev_name };

	d08_new_table(test, D08_RW);
	ti.table = f->table;
	KUNIT_ASSERT_EQ(test, dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&((struct bow_context *)ti.private)->state),
			TRIM);
	dm_bow_dtr(&ti);
}

/* Load and resume a live bow table on the upper device. */
static struct bow_context *d08_live_bow(struct kunit *test)
{
	struct d08_fixture *f = test->priv;
	struct dm_target *ti;
	char params[32];

	d08_new_table(test, D08_RW);
	strscpy(params, f->dev_name, sizeof(params));
	KUNIT_ASSERT_EQ(test, dm_table_add_target(f->table, "bow", 0,
						  D08_SECTORS, params), 0);
	ti = dm_table_get_target(f->table, 0);
	KUNIT_ASSERT_EQ(test, d08_install(f->upper, &f->table), 0);
	KUNIT_ASSERT_EQ(test, dm_resume(f->upper), 0);
	return ti->private;
}

/*
 * D07-suspend-control: no state change while the table is suspended. A
 * switch writes the lower device through dm-bufio, which a suspend (table
 * reload, snapshot of the lower device) does not stop.
 */
static void d08_state_while_suspended(struct kunit *test)
{
	struct d08_fixture *f = test->priv;
	struct bow_context *bc = d08_live_bow(test);
	struct kobject *kobj = &bc->kobj_holder.kobj;

	KUNIT_ASSERT_EQ(test, dm_suspend(f->upper, 0), 0);
	KUNIT_EXPECT_EQ(test, state_store(kobj, NULL, "1", 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), TRIM);
	KUNIT_EXPECT_FALSE(test, bc->failed);

	atomic_set(&bc->state, CHECKPOINT);
	KUNIT_EXPECT_EQ(test, state_store(kobj, NULL, "2", 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), CHECKPOINT);
	KUNIT_EXPECT_FALSE(test, bc->failed);
	atomic_set(&bc->state, TRIM);

	/*
	 * After resume the switch is tried. The fixture's lower device is an
	 * "error" target with too little space, so the switch fails inside
	 * prepare_log (-ENOSPC). Only check that it is not refused as busy.
	 */
	KUNIT_ASSERT_EQ(test, dm_resume(f->upper), 0);
	KUNIT_EXPECT_NE(test, state_store(kobj, NULL, "1", 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), TRIM);
}

/*
 * D07-status-format: STATUSTYPE_TABLE must return the constructor arguments,
 * so that dmsetup table output can be loaded again. The range dump is
 * INFO output.
 */
static void d08_status_table_args(struct kunit *test)
{
	struct d08_fixture *f = test->priv;
	struct bow_context *bc = d08_live_bow(test);
	struct dm_target *ti;
	char result[128] = "";
	char expect[128];
	struct dm_table *map;
	int idx;

	map = dm_get_live_table(f->upper, &idx);
	KUNIT_ASSERT_NOT_NULL(test, map);
	ti = dm_table_get_target(map, 0);
	dm_bow_status(ti, STATUSTYPE_TABLE, 0, result, sizeof(result));
	dm_put_live_table(f->upper, idx);

	snprintf(expect, sizeof(expect), "%s 1 block_size:%u", f->dev_name,
		 bc->block_size);
	KUNIT_EXPECT_STREQ(test, result, expect);
}

/* D07-status-format: the TABLE line is accepted by the constructor again. */
static void d08_status_table_reloads(struct kunit *test)
{
	struct d08_fixture *f = test->priv;
	struct dm_target *ti;
	struct dm_table *map;
	struct dm_table *table;
	char result[128] = "";
	int idx;

	d08_live_bow(test);

	map = dm_get_live_table(f->upper, &idx);
	KUNIT_ASSERT_NOT_NULL(test, map);
	ti = dm_table_get_target(map, 0);
	dm_bow_status(ti, STATUSTYPE_TABLE, 0, result, sizeof(result));
	dm_put_live_table(f->upper, idx);

	/* A second table, not installed: only the constructor runs. */
	KUNIT_ASSERT_EQ(test, dm_table_create(&table, D08_RW, 1, f->upper), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, d08_destroy_table_ptr,
						       table), 0);
	KUNIT_EXPECT_EQ(test, dm_table_add_target(table, "bow", 0, D08_SECTORS,
						  result), 0);
}

/* D07-status-format: the range dump is still available as INFO output. */
static void d08_status_info_dump(struct kunit *test)
{
	struct d08_fixture *f = test->priv;
	struct dm_target *ti;
	struct dm_table *map;
	char result[512] = "";
	int idx;

	d08_live_bow(test);
	map = dm_get_live_table(f->upper, &idx);
	KUNIT_ASSERT_NOT_NULL(test, map);
	ti = dm_table_get_target(map, 0);
	dm_bow_status(ti, STATUSTYPE_INFO, 0, result, sizeof(result));
	dm_put_live_table(f->upper, idx);
	KUNIT_EXPECT_NOT_NULL(test, strstr(result, "Top: "));
}

static struct kunit_case d08_cases[] = {
	KUNIT_CASE(d08_readonly_table_load),
	KUNIT_CASE(d08_readonly_table_ctr),
	KUNIT_CASE(d08_readonly_lower),
	KUNIT_CASE(d08_readwrite_table_loads),
	KUNIT_CASE(d08_state_while_suspended),
	KUNIT_CASE(d08_status_table_args),
	KUNIT_CASE(d08_status_table_reloads),
	KUNIT_CASE(d08_status_info_dump),
	{}
};

static struct kunit_suite d08_suite = {
	.name = "d08_readonly_ioctl",
	.init = d08_init,
	.test_cases = d08_cases,
};
kunit_test_suite(d08_suite);
