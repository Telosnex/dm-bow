// SPDX-License-Identifier: GPL-2.0
/*
 * D11: allocation context in the map, worker, sysfs and resume paths.
 *
 * These paths hold state_lock or ranges_lock, or run while the device is
 * suspended. Reclaim that starts or waits for I/O on this device could then
 * wait for ever. Every allocation must run without __GFP_IO and __GFP_FS,
 * either by its own flags or by a memalloc_noio scope.
 *
 * bow_alloc checks the effective flags of each range allocation. The dm-bufio
 * and kobject redirects check that a no-I/O scope is active, so allocations
 * inside those callees are covered too.
 */

struct d11_disk {
	struct dm_dev dev;
	unsigned int checked;	/* allocations and calls checked */
	unsigned int unsafe;	/* of those, ones that allow I/O in reclaim */
	unsigned int submitted;
	int fail_allocations;	/* fail every range allocation while set */
	unsigned int partial_calls;
	unsigned int partial_sectors;
	unsigned long dirty;
	u8 disk[TEST_BLOCKS][BLOCK_BYTES];
	u8 cache[TEST_BLOCKS][BLOCK_BYTES];
	u8 log[BLOCK_BYTES];
};

static struct d11_disk *d11_current_disk(void)
{
	struct trim_fixture *f = kunit_get_current_test()->priv;

	return (void *)f->bc.bufio;
}

static void d11_check(gfp_t flags, const char *what)
{
	struct kunit *test = kunit_get_current_test();
	struct d11_disk *d = d11_current_disk();
	gfp_t effective = current_gfp_context(flags);

	d->checked++;
	if (effective & (__GFP_IO | __GFP_FS)) {
		d->unsafe++;
		kunit_info(test, "%s may start I/O in reclaim: %pGg", what,
			   &effective);
	}
}

static void *d11_alloc(size_t size, gfp_t flags)
{
	struct d11_disk *d = d11_current_disk();

	d11_check(flags, "range allocation");
	if (d->fail_allocations)
		return NULL;
	return kzalloc(size, flags);
}

static void *d11_new(struct dm_bufio_client *c, sector_t block,
		     struct dm_buffer **bp)
{
	struct d11_disk *d = (void *)c;

	d11_check(GFP_KERNEL, "dm_bufio_new");
	if (block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	*bp = (void *)d->cache[block];
	return d->cache[block];
}

static void *d11_read(struct dm_bufio_client *c, sector_t block,
		      struct dm_buffer **bp)
{
	struct d11_disk *d = (void *)c;
	void *data;

	d11_check(GFP_KERNEL, "dm_bufio_read");
	if (block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	*bp = (void *)d->cache[block];
	data = d->cache[block];
	if (!(d->dirty & BIT(block)))
		memcpy(data, d->disk[block], BLOCK_BYTES);
	return data;
}

static void d11_dirty(struct dm_buffer *b)
{
	struct d11_disk *d = d11_current_disk();

	set_bit(((u8 *)b - &d->cache[0][0]) / BLOCK_BYTES, &d->dirty);
}

static int d11_flush(struct dm_bufio_client *c)
{
	struct d11_disk *d = (void *)c;
	unsigned int block;

	d11_check(GFP_KERNEL, "dm_bufio_write_dirty_buffers");
	for_each_set_bit(block, &d->dirty, TEST_BLOCKS)
		memcpy(d->disk[block], d->cache[block], BLOCK_BYTES);
	d->dirty = 0;
	return 0;
}

static void d11_release(struct dm_buffer *b) { }
static void d11_forget(struct dm_bufio_client *c, sector_t block) { }

/* The lower device is fake: complete the bio instead of sending it. */
static void d11_submit(struct bio *bio)
{
	d11_current_disk()->submitted++;
	bio_endio(bio);
}

static int d11_init(struct kunit *test)
{
	struct trim_fixture *f;
	struct d11_disk *d;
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
	f->bc.workqueue = alloc_ordered_workqueue("d11_bow", WQ_MEM_RECLAIM);
	if (!f->bc.workqueue) {
		trim_exit(test);
		return -ENOMEM;
	}
	f->bc.bufio = (void *)d;
	f->bc.log_sector = (void *)d->log;
	f->bc.dev = &d->dev;
	memset(d->disk[0], 0xa4, BLOCK_BYTES);
	memset(d->disk[7], 0xb7, BLOCK_BYTES);

	kunit_activate_static_stub(test, d03_bufio_new, d11_new);
	kunit_activate_static_stub(test, d03_bufio_read, d11_read);
	kunit_activate_static_stub(test, d03_bufio_release, d11_release);
	kunit_activate_static_stub(test, d03_bufio_mark_dirty, d11_dirty);
	kunit_activate_static_stub(test, d03_bufio_forget, d11_forget);
	kunit_activate_static_stub(test, d03_bufio_flush, d11_flush);
	kunit_activate_static_stub(test, d11_submit_bio, d11_submit);
	kunit_activate_static_stub(test, bow_alloc, d11_alloc);
	return 0;
}

static void d11_exit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	destroy_workqueue(f->bc.workqueue);
	trim_exit(test);
}

static void d11_endio(struct bio *bio)
{
	unsigned int *completed = bio->bi_private;

	(*completed)++;
}

static int d11_map(struct kunit *test, enum req_op op, unsigned int first,
		   unsigned int count, unsigned int *completed)
{
	struct trim_fixture *f = test->priv;
	struct dm_target ti = { .private = &f->bc };
	struct bio bio;
	int ret;

	bio_init(&bio, NULL, NULL, 0, op);
	bio.bi_iter = blocks(first, count);
	bio.bi_end_io = d11_endio;
	bio.bi_private = completed;
	ret = dm_bow_map(&ti, &bio);
	bio_uninit(&bio);
	return ret;
}

static blk_status_t d11_worker_write(struct kunit *test, unsigned int first,
				     unsigned int count)
{
	struct trim_fixture *f = test->priv;
	unsigned int completed = 0;
	struct bio bio;
	struct write_work ww = { .bc = &f->bc, .bio = &bio };
	blk_status_t status;

	bio_init(&bio, NULL, NULL, 0, REQ_OP_WRITE);
	bio.bi_iter = blocks(first, count);
	bio.bi_end_io = d11_endio;
	bio.bi_private = &completed;
	bow_write(&ww.work);
	KUNIT_EXPECT_EQ(test, completed, 1U);
	status = bio.bi_status;
	bio_uninit(&bio);
	return status;
}

static int d11_store(struct kunit *test, const char *value)
{
	struct trim_fixture *f = test->priv;

	return state_store(&f->bc.kobj_holder.kobj, &attr_state, value,
			   strlen(value));
}

/* TRIM state: remove_trim and add_trim split ranges inside dm_bow_map. */
static void d11_map_trim_noio(struct kunit *test)
{
	struct d11_disk *d = d11_current_disk();
	unsigned int completed = 0;

	KUNIT_EXPECT_EQ(test, d11_map(test, REQ_OP_WRITE, 2, 2, &completed),
			DM_MAPIO_REMAPPED);
	KUNIT_EXPECT_EQ(test, d11_map(test, REQ_OP_DISCARD, 3, 1, &completed),
			DM_MAPIO_SUBMITTED);
	KUNIT_EXPECT_EQ(test, completed, 1U);
	expect_free(test, BIT(1) | GENMASK(6, 3));
	KUNIT_EXPECT_GE(test, d->checked, 3U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);
}

/* A failed split in the map path still fails the write and changes nothing. */
static void d11_map_alloc_failure(struct kunit *test)
{
	struct d11_disk *d = d11_current_disk();
	unsigned int completed = 0;

	d->fail_allocations = 1;
	KUNIT_EXPECT_EQ(test, d11_map(test, REQ_OP_WRITE, 2, 2, &completed),
			DM_MAPIO_KILL);
	expect_free(test, INITIAL_FREE);
	KUNIT_EXPECT_GE(test, d->checked, 1U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);
}

/* sysfs: arming splits ranges and copies block 0 under both locks. */
static void d11_arm_noio(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d11_disk *d = d11_current_disk();

	KUNIT_ASSERT_EQ(test, d11_store(test, "1\n"), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), CHECKPOINT);
	KUNIT_EXPECT_GE(test, d->checked, 4U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);
}

/* Worker: back up an unchanged block, with a log rollover on the way. */
static void d11_worker_rollover_noio(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d11_disk *d = d11_current_disk();
	u32 sequence;

	KUNIT_ASSERT_EQ(test, d11_store(test, "1\n"), 2);
	sequence = f->bc.log_sector->sequence;
	/* The next log entry does not fit, so add_log_entry rolls over. */
	f->bc.log_sector->count = (BLOCK_BYTES - sizeof(struct log_sector)) /
				  sizeof(struct log_entry);
	d->checked = 0;
	d->unsafe = 0;
	KUNIT_EXPECT_EQ(test, d11_worker_write(test, 7, 1), BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, d->submitted, 1U);
	KUNIT_EXPECT_EQ(test, f->bc.log_sector->sequence, sequence + 1);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
	KUNIT_EXPECT_GE(test, d->checked, 4U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);
}

/* Worker: a failed allocation fails only this write; a retry succeeds. */
static void d11_worker_alloc_failure(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d11_disk *d = d11_current_disk();

	KUNIT_ASSERT_EQ(test, d11_store(test, "1\n"), 2);
	d->fail_allocations = 1;
	d->checked = 0;
	d->unsafe = 0;
	KUNIT_EXPECT_EQ(test, d11_worker_write(test, 7, 1), BLK_STS_RESOURCE);
	KUNIT_EXPECT_EQ(test, d->submitted, 0U);
	KUNIT_EXPECT_FALSE(test, f->bc.failed);
	KUNIT_EXPECT_EQ(test, d->disk[7][0], 0xb7);
	KUNIT_EXPECT_GE(test, d->checked, 1U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);

	d->fail_allocations = 0;
	KUNIT_EXPECT_EQ(test, d11_worker_write(test, 7, 1), BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, d->submitted, 1U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);
}

/* sysfs: commit copies the live block 0 back under both locks. */
static void d11_commit_noio(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d11_disk *d = d11_current_disk();

	KUNIT_ASSERT_EQ(test, d11_store(test, "1\n"), 2);
	d->checked = 0;
	d->unsafe = 0;
	KUNIT_ASSERT_EQ(test, d11_store(test, "2\n"), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->bc.state), COMMITTED);
	KUNIT_EXPECT_EQ(test, d->disk[0][0], 0xa4);
	KUNIT_EXPECT_GE(test, d->checked, 2U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);
}

static int d11_kobject(struct kobject *kobj, struct kobject *parent,
		       const char *fmt, const char *name)
{
	struct kunit *test = kunit_get_current_test();

	d11_check(GFP_KERNEL, "kobject_add");
	KUNIT_EXPECT_STREQ(test, name, "bow");
	return 0;
}

/* preresume runs while DM holds the device suspended. */
static void d11_preresume_noio(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct d11_disk *d = d11_current_disk();
	struct dm_table *table = kunit_kzalloc(test, sizeof(*table), GFP_KERNEL);
	struct mapped_device *md = kunit_kzalloc(test, sizeof(*md), GFP_KERNEL);
	struct gendisk *disk = kunit_kzalloc(test, sizeof(*disk), GFP_KERNEL);
	struct block_device *part0 = kunit_kzalloc(test, sizeof(*part0),
						   GFP_KERNEL);
	struct dm_target ti = { .private = &f->bc };

	KUNIT_ASSERT_NOT_NULL(test, table);
	KUNIT_ASSERT_NOT_NULL(test, md);
	KUNIT_ASSERT_NOT_NULL(test, disk);
	KUNIT_ASSERT_NOT_NULL(test, part0);
	table->md = md;
	md->disk = disk;
	disk->part0 = part0;
	ti.table = table;

	kunit_activate_static_stub(test, d11_kobject_add, d11_kobject);
	KUNIT_EXPECT_EQ(test, dm_bow_preresume(&ti), 0);
	KUNIT_EXPECT_EQ(test, d->checked, 1U);
	KUNIT_EXPECT_EQ(test, d->unsafe, 0U);
}

/* D07-split-bioset: the map path must not split from the shared fs_bio_set. */
static struct bio *d11_reject_split(struct bio *bio, int sectors, gfp_t gfp,
				    struct bio_set *bs)
{
	KUNIT_FAIL(kunit_get_current_test(), "map path called bio_split");
	return ERR_PTR(-ENOMEM);
}

static void d11_record_partial(struct bio *bio, unsigned int n_sectors)
{
	struct d11_disk *d = d11_current_disk();

	d->partial_calls++;
	d->partial_sectors = n_sectors;
	bio->bi_iter.bi_size = n_sectors << SECTOR_SHIFT;
}

static void d11_sector0_no_split(struct kunit *test)
{
	static const enum req_op ops[] = { REQ_OP_READ, REQ_OP_WRITE };
	struct trim_fixture *f = test->priv;
	struct d11_disk *d = d11_current_disk();
	unsigned int i, count;

	f->bc.log_sector->sector0 = 5 * SECTORS_PER_TEST_BLOCK;
	kunit_activate_static_stub(test, bow_bio_split, d11_reject_split);
	kunit_activate_static_stub(test, bow_accept_partial_bio,
				   d11_record_partial);
	for (i = 0; i < ARRAY_SIZE(ops); i++) {
		for (count = 1; count <= 3; count++) {
			unsigned int completed = 0;
			struct bio bio;

			d->partial_calls = 0;
			bio_init(&bio, NULL, NULL, 0, ops[i]);
			bio.bi_iter = blocks(0, count);
			bio.bi_end_io = d11_endio;
			bio.bi_private = &completed;
			KUNIT_EXPECT_EQ(test, handle_sector0(&f->bc, &bio),
					DM_MAPIO_REMAPPED);
			KUNIT_EXPECT_EQ(test, completed, 0U);
			KUNIT_EXPECT_EQ(test, bio.bi_iter.bi_sector,
					(sector_t)5 * SECTORS_PER_TEST_BLOCK);
			KUNIT_EXPECT_EQ(test, bio.bi_iter.bi_size,
					(unsigned int)BLOCK_BYTES);
			KUNIT_EXPECT_EQ(test, d->partial_calls,
					count > 1 ? 1U : 0U);
			if (count > 1)
				KUNIT_EXPECT_EQ(test, d->partial_sectors,
						(unsigned int)SECTORS_PER_TEST_BLOCK);
			bio_uninit(&bio);
		}
	}
	KUNIT_EXPECT_EQ(test, d->submitted, 0U);
}

static struct kunit_case d11_cases[] = {
	KUNIT_CASE(d11_map_trim_noio),
	KUNIT_CASE(d11_map_alloc_failure),
	KUNIT_CASE(d11_arm_noio),
	KUNIT_CASE(d11_worker_rollover_noio),
	KUNIT_CASE(d11_worker_alloc_failure),
	KUNIT_CASE(d11_commit_noio),
	KUNIT_CASE(d11_preresume_noio),
	KUNIT_CASE(d11_sector0_no_split),
	{}
};

static struct kunit_suite d11_suite = {
	.name = "d11_alloc_flags",
	.init = d11_init,
	.exit = d11_exit,
	.test_cases = d11_cases,
};
kunit_test_suite(d11_suite);
