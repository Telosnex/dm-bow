// SPDX-License-Identifier: GPL-2.0
#include <linux/dm-ioctl.h>

#define D02_SECTORS 64
#define D02_MODE (BLK_OPEN_READ | BLK_OPEN_WRITE)

struct d02_fixture {
	struct mapped_device *lower;
	struct mapped_device *upper;
	struct dm_table *table;
	char dev_name[32];
	int allocs_left;
};

static void d02_destroy_md(void *data)
{
	struct mapped_device *md = data;

	dm_put(md);
	dm_destroy(md);
}

static void d02_destroy_table(void *data)
{
	struct d02_fixture *f = data;

	dm_table_destroy(f->table);
}

/* Set up a real DM disk. The lower error target does not service any I/O. */
static int d02_install(struct mapped_device *md, struct dm_table **table)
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
	*table = NULL; /* md owns the new table now. */
	return 0;
}

static int d02_init(struct kunit *test)
{
	struct d02_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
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
	ret = kunit_add_action_or_reset(test, d02_destroy_md, f->lower);
	if (ret)
		return ret;
	ret = dm_table_create(&lower_table, D02_MODE, 1, f->lower);
	if (ret)
		return ret;
	ret = dm_table_add_target(lower_table, "error", 0, D02_SECTORS, empty);
	if (!ret)
		ret = d02_install(f->lower, &lower_table);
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
	ret = kunit_add_action_or_reset(test, d02_destroy_md, f->upper);
	if (ret)
		return ret;
	ret = dm_table_create(&f->table, D02_MODE, 1, f->upper);
	if (ret)
		return ret;
	return kunit_add_action_or_reset(test, d02_destroy_table, f);
}

static void *d02_fail_alloc(size_t size, gfp_t gfp)
{
	struct d02_fixture *f = kunit_get_current_test()->priv;

	if (f->allocs_left-- == 0)
		return NULL;
	return kzalloc(size, gfp);
}

static struct dm_bufio_client *d02_fail_bufio(struct block_device *bdev,
		unsigned int block_size, unsigned int reserved_buffers,
		unsigned int aux_size, void (*alloc_callback)(struct dm_buffer *),
		void (*write_callback)(struct dm_buffer *), unsigned int flags)
{
	KUNIT_EXPECT_EQ(kunit_get_current_test(), reserved_buffers, 2U);
	return ERR_PTR(-ENOMEM);
}

static struct workqueue_struct *d02_fail_workqueue(const char *name,
						   unsigned int flags, int max_active)
{
	return NULL;
}

static void d02_expect_no_map(struct kunit *test)
{
	struct d02_fixture *f = test->priv;
	struct dm_table *map;
	int idx;

	map = dm_get_live_table(f->upper, &idx);
	KUNIT_EXPECT_NULL(test, map);
	dm_put_live_table(f->upper, idx);
}

static void d02_retry(struct kunit *test)
{
	struct d02_fixture *f = test->priv;
	struct dm_target ti = { .table = f->table, .len = D02_SECTORS };
	char *argv[] = { f->dev_name, "1", "block_size:4096" };
	struct bow_context *bc;
	struct bow_range *br;

	KUNIT_ASSERT_EQ(test, dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv), 0);
	bc = ti.private;
	KUNIT_EXPECT_EQ(test, bc->block_size, 4096U);
	KUNIT_EXPECT_EQ(test, atomic_read(&bc->state), TRIM);
	KUNIT_EXPECT_TRUE(test, list_empty(&bc->trimmed_list));
	br = rb_entry(rb_first(&bc->ranges), struct bow_range, node);
	KUNIT_EXPECT_EQ(test, br->type, UNCHANGED);
	KUNIT_EXPECT_EQ(test, br->sector, (sector_t)0);
	br = rb_entry(rb_last(&bc->ranges), struct bow_range, node);
	KUNIT_EXPECT_EQ(test, br->type, TOP);
	KUNIT_EXPECT_EQ(test, br->sector, (sector_t)D02_SECTORS);
	dm_bow_dtr(&ti);
	KUNIT_EXPECT_NULL(test, ti.private);
	KUNIT_EXPECT_TRUE(test, list_empty(dm_table_get_devices(f->table)));
}

static void d02_check_failure(struct kunit *test, struct dm_target *ti,
			      int ret, int expected)
{
	struct d02_fixture *f = test->priv;

	KUNIT_EXPECT_EQ(test, ret, expected);
	KUNIT_EXPECT_NOT_NULL(test, ti->error);
	KUNIT_EXPECT_NULL(test, ti->private);
	KUNIT_EXPECT_TRUE(test, list_empty(dm_table_get_devices(f->table)));
	d02_expect_no_map(test);
	d02_retry(test);
}

static void d02_alloc_failure(struct kunit *test, int at)
{
	struct d02_fixture *f = test->priv;
	struct dm_target ti = { .table = f->table, .len = D02_SECTORS };
	char *argv[] = { f->dev_name };
	int ret;

	f->allocs_left = at;
	kunit_activate_static_stub(test, bow_alloc, d02_fail_alloc);
	ret = dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv);
	kunit_deactivate_static_stub(test, bow_alloc);
	d02_check_failure(test, &ti, ret, -ENOMEM);
}

static void d02_context_alloc(struct kunit *test)
{
	d02_alloc_failure(test, 0);
}

static void d02_log_alloc(struct kunit *test)
{
	d02_alloc_failure(test, 1);
}

static void d02_top_alloc(struct kunit *test)
{
	d02_alloc_failure(test, 2);
}

static void d02_first_range_alloc(struct kunit *test)
{
	d02_alloc_failure(test, 3);
}

static void d02_device_lookup(struct kunit *test)
{
	struct d02_fixture *f = test->priv;
	struct dm_target ti = { .table = f->table, .len = D02_SECTORS };
	/* DM deterministically rejects using the upper device as its own lower. */
	dev_t dev = disk_devt(dm_disk(f->upper));
	char dev_name[32];
	char *argv[] = { dev_name };
	int ret;

	snprintf(dev_name, sizeof(dev_name), "%u:%u", MAJOR(dev), MINOR(dev));
	ret = dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv);
	d02_check_failure(test, &ti, ret, -EINVAL);
}

static void d02_bad_args(struct kunit *test)
{
	struct d02_fixture *f = test->priv;
	char *argv[][4] = {
		{},
		{ f->dev_name, "bad" },
		{ f->dev_name, "2", "block_size:4096", "extra" },
		{ f->dev_name, "1" },
		{ f->dev_name, "1", "unknown" },
		{ f->dev_name, "1", "block_size:256" },
		{ f->dev_name, "1", "block_size:768" },
		{ f->dev_name, "1", "block_size:8192" },
		{ f->dev_name, "0", "block_size:4096" },
		{ f->dev_name, "1", "block_size:4096", "extra" },
	};
	const unsigned int argc[] = { 0, 2, 4, 2, 3, 3, 3, 3, 3, 4 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(argv); i++) {
		struct dm_target ti = { .table = f->table, .len = D02_SECTORS };
		int ret = dm_bow_ctr(&ti, argc[i], argv[i]);

		d02_check_failure(test, &ti, ret, -EINVAL);
		if (!ret)
			dm_bow_dtr(&ti); /* Baseline silently accepts trailing options. */
	}
}

static void d02_bufio_setup(struct kunit *test)
{
	struct d02_fixture *f = test->priv;
	struct dm_target ti = { .table = f->table, .len = D02_SECTORS };
	char *argv[] = { f->dev_name };
	int ret;

	kunit_activate_static_stub(test, bow_test_bufio_create, d02_fail_bufio);
	ret = dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv);
	kunit_deactivate_static_stub(test, bow_test_bufio_create);
	d02_check_failure(test, &ti, ret, -ENOMEM);
}

static void d02_workqueue_setup(struct kunit *test)
{
	struct d02_fixture *f = test->priv;
	struct dm_target ti = { .table = f->table, .len = D02_SECTORS };
	char *argv[] = { f->dev_name };
	int ret;

	kunit_activate_static_stub(test, bow_test_workqueue_create, d02_fail_workqueue);
	ret = dm_bow_ctr(&ti, ARRAY_SIZE(argv), argv);
	kunit_deactivate_static_stub(test, bow_test_workqueue_create);
	d02_check_failure(test, &ti, ret, -ENOMEM);
}

static void d02_put_kobject(void *data)
{
	kobject_put(data);
}

static void d02_sysfs_setup(struct kunit *test)
{
	struct d02_fixture *f = test->priv;
	struct dm_target *ti;
	struct bow_context *bc;
	struct kobject *parent, *blocker;
	struct kernfs_node *kn;
	char params[32];

	strscpy(params, f->dev_name, sizeof(params));
	KUNIT_ASSERT_EQ(test, dm_table_add_target(f->table, "bow", 0,
			D02_SECTORS, params), 0);
	ti = dm_table_get_target(f->table, 0);
	bc = ti->private;
	KUNIT_ASSERT_EQ(test, d02_install(f->upper, &f->table), 0);
	parent = &disk_to_dev(dm_disk(f->upper))->kobj;
	blocker = kobject_create_and_add("bow", parent);
	KUNIT_ASSERT_NOT_NULL(test, blocker);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, d02_put_kobject,
						       blocker), 0);

	KUNIT_EXPECT_EQ(test, dm_resume(f->upper), -EEXIST);
	KUNIT_EXPECT_TRUE(test, dm_suspended_md(f->upper));
	KUNIT_EXPECT_FALSE(test, bc->kobj_holder.kobj.state_in_sysfs);
	kunit_release_action(test, d02_put_kobject, blocker);

	if (!dm_suspended_md(f->upper))
		KUNIT_ASSERT_EQ(test, dm_suspend(f->upper, 0), 0);
	KUNIT_ASSERT_EQ(test, dm_resume(f->upper), 0);
	KUNIT_EXPECT_FALSE(test, dm_suspended_md(f->upper));
	KUNIT_ASSERT_TRUE(test, bc->kobj_holder.kobj.state_in_sysfs);
	kn = kernfs_find_and_get(bc->kobj_holder.kobj.sd, "state");
	KUNIT_EXPECT_NOT_NULL(test, kn);
	kernfs_put(kn);
	kn = kernfs_find_and_get(bc->kobj_holder.kobj.sd, "free");
	KUNIT_EXPECT_NOT_NULL(test, kn);
	kernfs_put(kn);

	KUNIT_ASSERT_EQ(test, dm_suspend(f->upper, 0), 0);
	KUNIT_EXPECT_EQ(test, dm_resume(f->upper), 0);
}

static struct kunit_case d02_cases[] = {
	KUNIT_CASE(d02_context_alloc),
	KUNIT_CASE(d02_device_lookup),
	KUNIT_CASE(d02_bad_args),
	KUNIT_CASE(d02_log_alloc),
	KUNIT_CASE(d02_bufio_setup),
	KUNIT_CASE(d02_workqueue_setup),
	KUNIT_CASE(d02_top_alloc),
	KUNIT_CASE(d02_first_range_alloc),
	KUNIT_CASE(d02_sysfs_setup),
	{}
};

static struct kunit_suite d02_constructor = {
	.name = "d02_constructor",
	.init = d02_init,
	.test_cases = d02_cases,
};
kunit_test_suite(d02_constructor);
