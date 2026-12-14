// SPDX-License-Identifier: GPL-2.0
/*
 * D09: status output locking. D12: replacing a live bow table.
 */
#include <linux/kthread.h>
#include <linux/completion.h>
#include <linux/kernfs.h>

/****** D09: dm_bow_tablestatus must read ranges under ranges_lock ******/

#define D09_STATUS_BYTES 1024

struct d09_status_run {
	struct dm_target ti;
	struct completion done;
	char result[D09_STATUS_BYTES];
};

static int d09_status_thread(void *data)
{
	struct d09_status_run *run = data;

	dm_bow_tablestatus(&run->ti, run->result, sizeof(run->result));
	complete(&run->done);
	return 0;
}

static struct d09_status_run *d09_status_start(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d09_status_run *run = kzalloc(sizeof(*run), GFP_KERNEL);
	struct task_struct *task;

	KUNIT_ASSERT_NOT_NULL(test, run);
	run->ti.private = &f->bc;
	run->ti.len = TEST_BLOCKS * SECTORS_PER_TEST_BLOCK;
	init_completion(&run->done);
	task = kthread_run(d09_status_thread, run, "d09-status");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	return run;
}

/*
 * Hold ranges_lock while the ranges are in a transient state, as a writer
 * in the middle of an update would. Status must wait for the lock and then
 * report the consistent state. Before the fix it read the trimmed list and
 * the first tree node without the lock and reported the transient state.
 */
static void d09_status_waits(struct kunit *test, void (*mutate)(struct bow_context *, bool))
{
	struct trim_fixture *f = test->priv;
	struct bow_context *bc = &f->bc;
	struct d09_status_run *run;
	bool finished_early;

	mutex_init(&bc->ranges_lock);
	mutex_lock(&bc->ranges_lock);
	mutate(bc, true);
	run = d09_status_start(test);
	finished_early = wait_for_completion_timeout(&run->done,
						     msecs_to_jiffies(200));
	KUNIT_EXPECT_FALSE_MSG(test, finished_early,
			       "status ran without ranges_lock: %s", run->result);
	mutate(bc, false);
	mutex_unlock(&bc->ranges_lock);

	if (!wait_for_completion_timeout(&run->done, 10 * HZ)) {
		KUNIT_FAIL(test, "status did not finish");
		return; /* Leak run; the thread still uses it. */
	}
	KUNIT_EXPECT_NULL_MSG(test, strstr(run->result, "ERROR"), "%s", run->result);
	KUNIT_EXPECT_NOT_NULL(test, strstr(run->result, "Free: 8"));
	kfree(run);
}

static void d09_mutate_list(struct bow_context *bc, bool on)
{
	struct bow_range *br = list_first_entry(&bc->trimmed_list,
						struct bow_range, trimmed_list);

	br->type = on ? CHANGED : TRIMMED;
}

static void d09_mutate_first(struct bow_context *bc, bool on)
{
	struct bow_range *br = rb_entry(rb_first(&bc->ranges),
					struct bow_range, node);

	br->sector = on ? 1 : 0;
}

static void d09_status_waits_for_trim_list(struct kunit *test)
{
	d09_status_waits(test, d09_mutate_list);
}

static void d09_status_waits_for_first_range(struct kunit *test)
{
	d09_status_waits(test, d09_mutate_first);
}

/* Stress: TRIM-state writes and discards race with status. */
struct d09_churn {
	struct bow_context *bc;
	atomic_t stop;
	atomic_t errors;
	struct completion done;
};

static int d09_churn_thread(void *data)
{
	struct d09_churn *c = data;
	unsigned int i = 0;

	while (!atomic_read(&c->stop)) {
		unsigned int block = 1 + i % 6;
		struct bio bio;
		int ret;

		bio_init(&bio, NULL, NULL, 0, (i & 1) ? REQ_OP_DISCARD : REQ_OP_WRITE);
		bio.bi_iter = blocks(block, 1 + (i / 7) % 2);
		mutex_lock(&c->bc->ranges_lock);
		if (i & 1)
			ret = add_trim(c->bc, &bio);
		else
			ret = remove_trim(c->bc, &bio);
		mutex_unlock(&c->bc->ranges_lock);
		bio_uninit(&bio);
		if (ret != DM_MAPIO_SUBMITTED && ret != DM_MAPIO_REMAPPED)
			atomic_inc(&c->errors);
		i++;
		cond_resched();
	}
	complete(&c->done);
	return 0;
}

static void d09_status_during_churn(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct dm_target ti = {
		.private = &f->bc,
		.len = TEST_BLOCKS * SECTORS_PER_TEST_BLOCK,
	};
	struct d09_churn *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	char *result = kunit_kzalloc(test, D09_STATUS_BYTES, GFP_KERNEL);
	struct task_struct *task;
	int i, bad = 0;

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_NOT_NULL(test, result);
	mutex_init(&f->bc.ranges_lock);
	c->bc = &f->bc;
	init_completion(&c->done);
	task = kthread_run(d09_churn_thread, c, "d09-churn");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	for (i = 0; i < 20000; i++) {
		dm_bow_tablestatus(&ti, result, D09_STATUS_BYTES);
		if (strstr(result, "ERROR") && !bad++)
			kunit_info(test, "status %d: %s", i, result);
		cond_resched();
	}
	atomic_set(&c->stop, 1);
	wait_for_completion(&c->done);
	KUNIT_EXPECT_EQ(test, bad, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&c->errors), 0);
}

static struct kunit_case d09_status_cases[] = {
	KUNIT_CASE(d09_status_waits_for_trim_list),
	KUNIT_CASE(d09_status_waits_for_first_range),
	KUNIT_CASE(d09_status_during_churn),
	{}
};

static struct kunit_suite d09_status_suite = {
	.name = "d09_status",
	.init = trim_init,
	.exit = trim_exit,
	.test_cases = d09_status_cases,
};
kunit_test_suite(d09_status_suite);

/****** D12: a bow table replaces a live bow table ******/

#define D09_SECTORS 64
#define D09_MODE (BLK_OPEN_READ | BLK_OPEN_WRITE)

struct d09_md_fixture {
	struct mapped_device *lower;
	struct mapped_device *upper;
	char dev_name[32];
};

static void d09_destroy_md(void *data)
{
	struct mapped_device *md = data;

	dm_put(md);
	dm_destroy(md);
}

static int d09_new_table(struct mapped_device *md, const char *type,
			 const char *params, struct dm_table **table)
{
	char buf[64];
	int ret;

	strscpy(buf, params, sizeof(buf));
	ret = dm_table_create(table, D09_MODE, 1, md);
	if (ret)
		return ret;
	ret = dm_table_add_target(*table, type, 0, D09_SECTORS, buf);
	if (!ret)
		ret = dm_table_complete(*table);
	if (ret) {
		dm_table_destroy(*table);
		*table = NULL;
	}
	return ret;
}

/* First table of a new device: what DM_TABLE_LOAD and DM_DEV_SUSPEND do. */
static int d09_first_table(struct mapped_device *md, struct dm_table *table)
{
	struct dm_table *old;
	int ret;

	ret = dm_setup_md_queue(md, table);
	if (ret)
		return ret;
	ret = dm_suspend(md, 0);
	if (ret)
		return ret;
	old = dm_swap_table(md, table);
	if (IS_ERR(old))
		return PTR_ERR(old);
	dm_table_destroy(old);
	return dm_resume(md);
}

/*
 * The steps of do_resume() in drivers/md/dm-ioctl.c for a loaded new table:
 * suspend, swap, resume, then destroy the old table. hook runs between the
 * swap and the resume, while the old table still exists.
 */
static int d09_do_resume(struct mapped_device *md, struct dm_table *new_map,
			 struct dm_table **old_out)
{
	struct dm_table *old_map;
	int ret;

	if (!dm_suspended_md(md)) {
		ret = dm_suspend(md, DM_SUSPEND_LOCKFS_FLAG);
		if (ret)
			return ret;
	}
	old_map = dm_swap_table(md, new_map);
	if (IS_ERR(old_map))
		return PTR_ERR(old_map);
	set_disk_ro(dm_disk(md), 0);
	ret = dm_resume(md);
	*old_out = old_map;
	return ret;
}

static void d09_destroy_old(struct mapped_device *md, struct dm_table *old)
{
	if (!old)
		return;
	dm_sync_table(md);
	dm_table_destroy(old);
}

static int d09_md_init(struct kunit *test)
{
	struct d09_md_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	struct dm_table *table = NULL;
	dev_t dev;
	int ret;

	if (!f)
		return -ENOMEM;
	test->priv = f;
	ret = dm_create(DM_ANY_MINOR, &f->lower);
	if (ret)
		return ret;
	ret = kunit_add_action_or_reset(test, d09_destroy_md, f->lower);
	if (ret)
		return ret;
	ret = d09_new_table(f->lower, "error", "", &table);
	if (ret)
		return ret;
	ret = d09_first_table(f->lower, table);
	if (ret)
		return ret;
	dev = disk_devt(dm_disk(f->lower));
	snprintf(f->dev_name, sizeof(f->dev_name), "%u:%u", MAJOR(dev), MINOR(dev));

	ret = dm_create(DM_ANY_MINOR, &f->upper);
	if (ret)
		return ret;
	ret = kunit_add_action_or_reset(test, d09_destroy_md, f->upper);
	if (ret)
		return ret;
	ret = d09_new_table(f->upper, "bow", f->dev_name, &table);
	if (ret)
		return ret;
	return d09_first_table(f->upper, table);
}

static struct bow_context *d09_live_bc(struct mapped_device *md)
{
	struct bow_context *bc;
	struct dm_table *map;
	int idx;

	map = dm_get_live_table(md, &idx);
	bc = map ? dm_table_get_target(map, 0)->private : NULL;
	dm_put_live_table(md, idx);
	return bc;
}

/* The disk's bow/ directory exists and belongs to bc. */
static void d09_expect_controls(struct kunit *test, struct bow_context *bc)
{
	struct d09_md_fixture *f = test->priv;
	struct kobject *parent = &disk_to_dev(dm_disk(f->upper))->kobj;
	struct kernfs_node *kn;

	KUNIT_EXPECT_TRUE(test, bc->kobj_holder.kobj.state_in_sysfs);
	kn = kernfs_find_and_get(parent->sd, "bow");
	KUNIT_ASSERT_NOT_NULL(test, kn);
	KUNIT_EXPECT_PTR_EQ(test, kn->priv, (void *)&bc->kobj_holder.kobj);
	kernfs_put(kn);
}

static void d09_replace(struct kunit *test, int old_state)
{
	struct d09_md_fixture *f = test->priv;
	struct bow_context *old_bc = d09_live_bc(f->upper), *new_bc;
	struct dm_table *table = NULL, *old = NULL;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, old_bc);
	d09_expect_controls(test, old_bc);
	atomic_set(&old_bc->state, old_state);

	KUNIT_ASSERT_EQ(test, d09_new_table(f->upper, "bow", f->dev_name, &table), 0);
	new_bc = dm_table_get_target(table, 0)->private;
	ret = d09_do_resume(f->upper, table, &old);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, dm_suspended_md(f->upper));
	if (!ret) {
		d09_expect_controls(test, new_bc);
		/* The swapped-out table must not start internal writes. */
		KUNIT_EXPECT_EQ(test, state_store(&old_bc->kobj_holder.kobj, NULL,
						  "1\n", 2), -ENODEV);
		KUNIT_EXPECT_EQ(test, atomic_read(&old_bc->state), old_state);
	}
	d09_destroy_old(f->upper, old);

	if (ret) {
		/* Before the fix: the old table is gone, a second resume works. */
		KUNIT_EXPECT_EQ(test, dm_resume(f->upper), 0);
	}
	d09_expect_controls(test, new_bc);
	KUNIT_EXPECT_PTR_EQ(test, d09_live_bc(f->upper), new_bc);
	KUNIT_ASSERT_EQ(test, dm_suspend(f->upper, 0), 0);
	KUNIT_EXPECT_EQ(test, dm_resume(f->upper), 0);
	d09_expect_controls(test, new_bc);
}

static void d09_replace_trim(struct kunit *test)
{
	d09_replace(test, TRIM);
}

static void d09_replace_committed(struct kunit *test)
{
	d09_replace(test, COMMITTED);
}

/*
 * A new bow table starts in TRIM with no log state. Over a live checkpoint
 * it would expose the log head as block 0 and write without backups. The
 * load must fail and leave the old table live with its controls.
 */
static void d09_load_refused(struct kunit *test, bool failed)
{
	struct d09_md_fixture *f = test->priv;
	struct bow_context *old_bc = d09_live_bc(f->upper);
	struct dm_table *table = NULL;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, old_bc);
	if (failed)
		old_bc->failed = true;
	else
		atomic_set(&old_bc->state, CHECKPOINT);
	ret = d09_new_table(f->upper, "bow", f->dev_name, &table);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	if (!ret)
		dm_table_destroy(table);
	KUNIT_EXPECT_FALSE(test, dm_suspended_md(f->upper));
	KUNIT_EXPECT_PTR_EQ(test, d09_live_bc(f->upper), old_bc);
	d09_expect_controls(test, old_bc);
	old_bc->failed = false;
	atomic_set(&old_bc->state, TRIM);
}

static void d09_load_over_checkpoint(struct kunit *test)
{
	d09_load_refused(test, false);
}

static void d09_load_over_failed(struct kunit *test)
{
	d09_load_refused(test, true);
}

/*
 * The old table enters CHECKPOINT after the new table was loaded. The
 * resume must fail, and keep failing after the old table is destroyed, so
 * the device never goes live without the checkpoint state.
 */
static void d09_resume_over_checkpoint(struct kunit *test)
{
	struct d09_md_fixture *f = test->priv;
	struct bow_context *old_bc = d09_live_bc(f->upper);
	struct dm_table *table = NULL, *old = NULL;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, old_bc);
	KUNIT_ASSERT_EQ(test, d09_new_table(f->upper, "bow", f->dev_name, &table), 0);
	atomic_set(&old_bc->state, CHECKPOINT);
	ret = d09_do_resume(f->upper, table, &old);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_TRUE(test, dm_suspended_md(f->upper));
	/* The old table's controls stay, but refuse state changes. */
	if (ret == -EBUSY)
		KUNIT_EXPECT_EQ(test, state_store(&old_bc->kobj_holder.kobj,
						  NULL, "2\n", 2), -ENODEV);
	d09_destroy_old(f->upper, old);
	KUNIT_EXPECT_EQ(test, dm_resume(f->upper), -EBUSY);
	KUNIT_EXPECT_TRUE(test, dm_suspended_md(f->upper));
}

static struct kunit_case d09_replace_cases[] = {
	KUNIT_CASE(d09_replace_trim),
	KUNIT_CASE(d09_replace_committed),
	KUNIT_CASE(d09_load_over_checkpoint),
	KUNIT_CASE(d09_load_over_failed),
	KUNIT_CASE(d09_resume_over_checkpoint),
	{}
};

static struct kunit_suite d09_replace_suite = {
	.name = "d09_table_replace",
	.init = d09_md_init,
	.test_cases = d09_replace_cases,
};
kunit_test_suite(d09_replace_suite);
