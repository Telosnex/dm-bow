// SPDX-License-Identifier: GPL-2.0
/*
 * S03 (tracker D08, D10): bow forwards no ioctl to the lower device.
 *
 * The lower device is a DM device whose only target, "s03_probe", counts the
 * ioctls that reach it and answers -EXDEV. Through a live bow table, every
 * lower-driver ioctl and a persistent reservation clear must give -ENOTTY in
 * every state, and the probe must see none of them.
 */
#include <linux/cdrom.h>
#include <linux/loop.h>
#include <linux/mmc/ioctl.h>
#include <linux/nvme_ioctl.h>
#include <linux/pr.h>

#define S03_SECTORS 64
#define S03_RW (BLK_OPEN_READ | BLK_OPEN_WRITE)
#define S03_SG_IO 0x2285 /* include/scsi/sg.h */

static atomic_t s03_probe_ioctls;

static int s03_probe_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
	return 0;
}

static int s03_probe_map(struct dm_target *ti, struct bio *bio)
{
	return DM_MAPIO_KILL;
}

static int s03_probe_prepare_ioctl(struct dm_target *ti,
				   struct block_device **bdev,
				   unsigned int cmd, unsigned long arg,
				   bool *forward)
{
	/* An error, so DM neither forwards it further nor recurses. */
	atomic_inc(&s03_probe_ioctls);
	return -EXDEV;
}

static struct target_type s03_probe_target = {
	.name = "s03_probe",
	.version = {1, 0, 0},
	.module = THIS_MODULE,
	.ctr = s03_probe_ctr,
	.map = s03_probe_map,
	.prepare_ioctl = s03_probe_prepare_ioctl,
};

static const unsigned int s03_cmds[] = {
	S03_SG_IO,
	CDROM_GET_CAPABILITY,	/* libblkid sends it to every whole disk */
	MMC_IOC_CMD,
	NVME_IOCTL_ADMIN_CMD,
	LOOP_SET_FD,
	0x12345678,		/* unknown */
};

struct s03_fixture {
	struct mapped_device *lower;
	struct mapped_device *upper;
	char dev_name[32];
};

static void s03_destroy_md(void *data)
{
	struct mapped_device *md = data;

	dm_put(md);
	dm_destroy(md);
}

/* Create md with one target TYPE over S03_SECTORS and resume it. */
static struct mapped_device *s03_md(struct kunit *test, const char *type,
				    const char *params)
{
	struct mapped_device *md;
	struct dm_table *table, *old;
	char args[32];

	KUNIT_ASSERT_EQ(test, dm_create(DM_ANY_MINOR, &md), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, s03_destroy_md,
						       md), 0);
	KUNIT_ASSERT_EQ(test, dm_table_create(&table, S03_RW, 1, md), 0);
	strscpy(args, params, sizeof(args));
	if (dm_table_add_target(table, type, 0, S03_SECTORS, args) ||
	    dm_table_complete(table) || dm_setup_md_queue(md, table) ||
	    dm_suspend(md, 0)) {
		dm_table_destroy(table);
		KUNIT_FAIL_AND_ABORT(test, "cannot load %s table", type);
	}
	old = dm_swap_table(md, table);
	if (IS_ERR(old)) {
		dm_table_destroy(table);
		KUNIT_FAIL_AND_ABORT(test, "cannot swap %s table", type);
	}
	dm_table_destroy(old);
	KUNIT_ASSERT_EQ(test, dm_resume(md), 0);
	return md;
}

static int s03_ioctl(struct mapped_device *md, unsigned int cmd)
{
	struct gendisk *disk = dm_disk(md);

	return disk->fops->ioctl(disk->part0, S03_RW, cmd, 0);
}

static int s03_pr_clear(struct mapped_device *md)
{
	struct gendisk *disk = dm_disk(md);

	return disk->fops->pr_ops->pr_clear(disk->part0, 0);
}

static int s03_init(struct kunit *test)
{
	struct s03_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	dev_t dev;

	if (!f)
		return -ENOMEM;
	test->priv = f;
	atomic_set(&s03_probe_ioctls, 0);
	f->lower = s03_md(test, "s03_probe", "");
	dev = disk_devt(dm_disk(f->lower));
	snprintf(f->dev_name, sizeof(f->dev_name), "%u:%u", MAJOR(dev),
		 MINOR(dev));
	return 0;
}

static int s03_suite_init(struct kunit_suite *suite)
{
	return dm_register_target(&s03_probe_target);
}

static void s03_suite_exit(struct kunit_suite *suite)
{
	dm_unregister_target(&s03_probe_target);
}

/* Control: the probe sees an ioctl sent to the lower device itself. */
static void s03_probe_counts(struct kunit *test)
{
	struct s03_fixture *f = test->priv;

	KUNIT_EXPECT_EQ(test, s03_ioctl(f->lower, S03_SG_IO), -EXDEV);
	KUNIT_EXPECT_EQ(test, s03_pr_clear(f->lower), -EXDEV);
	KUNIT_EXPECT_EQ(test, atomic_read(&s03_probe_ioctls), 2);
}

static void s03_expect_refused(struct kunit *test, struct mapped_device *md,
			       const char *when)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(s03_cmds); i++)
		KUNIT_EXPECT_EQ_MSG(test, s03_ioctl(md, s03_cmds[i]), -ENOTTY,
				    "%s: ioctl %x", when, s03_cmds[i]);
	KUNIT_EXPECT_EQ_MSG(test, s03_pr_clear(md), -ENOTTY, "%s: pr_clear",
			    when);
	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&s03_probe_ioctls), 0,
			    "%s: reached the lower device", when);
}

/* No state forwards an ioctl, COMMITTED included. */
static void s03_no_ioctl_forwarded(struct kunit *test)
{
	struct s03_fixture *f = test->priv;
	struct mapped_device *upper = s03_md(test, "bow", f->dev_name);
	struct bow_context *bc;
	struct dm_table *map;
	int idx;

	map = dm_get_live_table(upper, &idx);
	KUNIT_ASSERT_NOT_NULL(test, map);
	bc = dm_table_get_target(map, 0)->private;
	dm_put_live_table(upper, idx);

	s03_expect_refused(test, upper, "TRIM");
	atomic_set(&bc->state, CHECKPOINT);
	s03_expect_refused(test, upper, "CHECKPOINT");
	atomic_set(&bc->state, COMMITTED);
	s03_expect_refused(test, upper, "COMMITTED");
	WRITE_ONCE(bc->failed, true);
	s03_expect_refused(test, upper, "failed");
	WRITE_ONCE(bc->failed, false);
	atomic_set(&bc->state, TRIM);
}

static struct kunit_case s03_cases[] = {
	KUNIT_CASE(s03_probe_counts),
	KUNIT_CASE(s03_no_ioctl_forwarded),
	{}
};

static struct kunit_suite s03_suite = {
	.name = "s03_ioctl",
	.suite_init = s03_suite_init,
	.suite_exit = s03_suite_exit,
	.init = s03_init,
	.test_cases = s03_cases,
};
kunit_test_suite(s03_suite);
