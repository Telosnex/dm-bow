// SPDX-License-Identifier: GPL-2.0
/*
 * B09: log format 2.0 (D13: format 3.0 adds head_seq and mirror to the header). Every head page the driver writes ends with the tag
 * "BOW2" and crc32_le(~0) of the rest of the page, and a live first-block
 * relocation is marked by a flag in the entry size, not by a zero CRC.
 * The constants are spelled out here so the suite also builds against a
 * format 1.0 driver and shows its failures.
 */

#define B09_VERSION 0x0300
#define B09_TAG 0x32574f42 /* "BOW2" */
#define B09_TRAILER 8
#define B09_UNCHECKED 1U
#define B09_MAX_ENTRIES ((BLOCK_BYTES - sizeof(struct log_sector) - B09_TRAILER) \
			 / sizeof(struct log_entry))

/* A disk and a write-back cache, as in D04: only a flush persists. */
struct b09_disk {
	struct dm_dev dev;
	unsigned long dirty;
	u8 disk[TEST_BLOCKS][BLOCK_BYTES];
	u8 cache[TEST_BLOCKS][BLOCK_BYTES];
	u8 log[BLOCK_BYTES];
};

static void *b09_new(struct dm_bufio_client *c, sector_t block,
		     struct dm_buffer **bp)
{
	struct b09_disk *d = (void *)c;

	if (block >= TEST_BLOCKS)
		return ERR_PTR(-EIO);
	*bp = (void *)(d->cache[block]);
	return d->cache[block];
}

static void *b09_read(struct dm_bufio_client *c, sector_t block,
		      struct dm_buffer **bp)
{
	struct b09_disk *d = (void *)c;
	void *data = b09_new(c, block, bp);

	if (!IS_ERR(data) && !(d->dirty & BIT(block)))
		memcpy(data, d->disk[block], BLOCK_BYTES);
	return data;
}

static void b09_dirty(struct dm_buffer *b)
{
	struct trim_fixture *f = kunit_get_current_test()->priv;
	struct b09_disk *d = (void *)f->bc.bufio;

	set_bit(((u8 *)b - &d->cache[0][0]) / BLOCK_BYTES, &d->dirty);
}

static int b09_flush(struct dm_bufio_client *c)
{
	struct b09_disk *d = (void *)c;
	unsigned int block;

	for_each_set_bit(block, &d->dirty, TEST_BLOCKS)
		memcpy(d->disk[block], d->cache[block], BLOCK_BYTES);
	d->dirty = 0;
	return 0;
}

static void b09_release(struct dm_buffer *b) { }
static void b09_forget(struct dm_bufio_client *c, sector_t block) { }

static int b09_init(struct kunit *test)
{
	struct b09_disk *d;
	struct trim_fixture *f;
	int ret = trim_init(test);
	unsigned int i;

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
	f->bc.workqueue = alloc_ordered_workqueue("b09_bow", 0);
	if (!f->bc.workqueue) {
		trim_exit(test);
		return -ENOMEM;
	}
	f->bc.bufio = (void *)d;
	f->bc.log_sector = (void *)d->log;
	f->bc.dev = &d->dev;
	for (i = 0; i < TEST_BLOCKS; i++)
		memset(d->disk[i], 0xb0 + i, BLOCK_BYTES);

	kunit_activate_static_stub(test, d03_bufio_new, b09_new);
	kunit_activate_static_stub(test, d03_bufio_read, b09_read);
	kunit_activate_static_stub(test, d03_bufio_release, b09_release);
	kunit_activate_static_stub(test, d03_bufio_mark_dirty, b09_dirty);
	kunit_activate_static_stub(test, d03_bufio_forget, b09_forget);
	kunit_activate_static_stub(test, d03_bufio_flush, b09_flush);
	return 0;
}

static void b09_exit(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	destroy_workqueue(f->bc.workqueue);
	trim_exit(test);
}

static struct b09_disk *b09_checkpoint(struct kunit *test)
{
	struct trim_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, state_store(&f->bc.kobj_holder.kobj, NULL, "1", 1), 1);
	return (void *)f->bc.bufio;
}

static void b09_write(struct kunit *test, unsigned int block)
{
	struct trim_fixture *f = test->priv;
	struct bvec_iter it = blocks(block, 1);

	/* The write path before submit_bio: back up, then log. */
	mutex_lock(&f->bc.ranges_lock);
	KUNIT_EXPECT_EQ(test, prepare_one_range(&f->bc, &it), BLK_STS_OK);
	mutex_unlock(&f->bc.ranges_lock);
}

/* The page as recovery reads it: version, tag, and CRC of all but the CRC. */
static void b09_expect_sealed(struct kunit *test, const u8 *page)
{
	const struct log_sector *ls = (const void *)page;
	u32 tag, crc;

	memcpy(&tag, page + BLOCK_BYTES - 8, sizeof(tag));
	memcpy(&crc, page + BLOCK_BYTES - 4, sizeof(crc));
	KUNIT_EXPECT_EQ(test, ls->magic, (u32)MAGIC);
	KUNIT_EXPECT_EQ(test, ls->header_version, (u16)B09_VERSION);
	KUNIT_EXPECT_EQ(test, ls->header_size, (u16)sizeof(*ls));
	KUNIT_EXPECT_EQ(test, tag, (u32)B09_TAG);
	KUNIT_EXPECT_EQ(test, crc, crc32(~0U, page, BLOCK_BYTES - 4));
}

static const struct log_entry *b09_entry(const u8 *page, unsigned int index)
{
	return &((const struct log_sector *)page)->entries[index];
}

static void b09_head_sealed(struct kunit *test)
{
	struct b09_disk *d = b09_checkpoint(test);

	b09_expect_sealed(test, d->disk[0]);
	KUNIT_EXPECT_EQ(test, ((struct log_sector *)d->disk[0])->count, 1U);
	/* The link entry restores the original block zero and is checked. */
	KUNIT_EXPECT_EQ(test, b09_entry(d->disk[0], 0)->size, (u32)BLOCK_BYTES);
}

static void b09_entry_reseals(struct kunit *test)
{
	struct b09_disk *d = b09_checkpoint(test);
	const struct log_entry *le;
	u8 original[BLOCK_BYTES];

	memcpy(original, d->disk[7], BLOCK_BYTES);
	b09_write(test, 7);
	b09_expect_sealed(test, d->disk[0]);
	KUNIT_ASSERT_EQ(test, ((struct log_sector *)d->disk[0])->count, 2U);
	le = b09_entry(d->disk[0], 1);
	KUNIT_EXPECT_EQ(test, le->source, 7ULL * SECTORS_PER_TEST_BLOCK);
	KUNIT_EXPECT_EQ(test, le->size, (u32)BLOCK_BYTES);
	KUNIT_EXPECT_EQ(test, le->checksum, crc32(7, original, BLOCK_BYTES));
}

static void b09_relocation_flag(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct b09_disk *d = b09_checkpoint(test);
	sector_t live = f->bc.log_sector->sector0;
	const struct log_entry *le;

	KUNIT_ASSERT_EQ(test, live % SECTORS_PER_TEST_BLOCK, 0ULL);
	b09_write(test, live / SECTORS_PER_TEST_BLOCK);
	b09_expect_sealed(test, d->disk[0]);
	KUNIT_ASSERT_EQ(test, ((struct log_sector *)d->disk[0])->count, 2U);
	le = b09_entry(d->disk[0], 1);
	KUNIT_EXPECT_EQ(test, le->source, live);
	KUNIT_EXPECT_EQ(test, le->size, (u32)BLOCK_BYTES | B09_UNCHECKED);
	KUNIT_EXPECT_EQ(test, le->checksum, 0U);
	KUNIT_EXPECT_NE(test, f->bc.log_sector->sector0, live);
}

static void b09_capacity(struct kunit *test)
{
	/* The trailer keeps the 1.0 capacity of a 4 KiB page. */
	KUNIT_EXPECT_EQ(test, B09_MAX_ENTRIES, (size_t)168); /* D13: 44-byte header */
	KUNIT_EXPECT_LE(test, sizeof(struct log_sector) +
			B09_MAX_ENTRIES * sizeof(struct log_entry) + B09_TRAILER,
			(size_t)BLOCK_BYTES);
}

static void b09_rollover_sealed(struct kunit *test)
{
	struct trim_fixture *f = test->priv;
	struct b09_disk *d = b09_checkpoint(test);
	const struct log_sector *head = (const void *)d->disk[0];
	const struct log_entry *link;
	u8 before[BLOCK_BYTES];

	/* A full page: the next entry must start a new page. */
	f->bc.log_sector->count = B09_MAX_ENTRIES;
	memcpy(before, d->disk[0], BLOCK_BYTES);
	b09_write(test, 7);
	b09_expect_sealed(test, d->disk[0]);
	KUNIT_EXPECT_EQ(test, head->sequence, 1U);
	KUNIT_ASSERT_EQ(test, head->count, 2U);
	link = b09_entry(d->disk[0], 0);
	KUNIT_EXPECT_EQ(test, link->source, 0ULL);
	KUNIT_EXPECT_EQ(test, link->size, (u32)BLOCK_BYTES);
	KUNIT_ASSERT_EQ(test, link->dest % SECTORS_PER_TEST_BLOCK, 0ULL);
	KUNIT_ASSERT_LT(test, link->dest / SECTORS_PER_TEST_BLOCK, (u64)TEST_BLOCKS);
	/* The older page is kept as it was on disk, with its own seal. */
	KUNIT_EXPECT_EQ(test, memcmp(d->disk[link->dest / SECTORS_PER_TEST_BLOCK],
				     before, BLOCK_BYTES), 0);
	b09_expect_sealed(test, d->disk[link->dest / SECTORS_PER_TEST_BLOCK]);
	KUNIT_EXPECT_EQ(test, link->checksum, crc32(0, before, BLOCK_BYTES));
}

static struct kunit_case b09_cases[] = {
	KUNIT_CASE(b09_capacity),
	KUNIT_CASE(b09_head_sealed),
	KUNIT_CASE(b09_entry_reseals),
	KUNIT_CASE(b09_relocation_flag),
	KUNIT_CASE(b09_rollover_sealed),
	{}
};

static struct kunit_suite b09_suite = {
	.name = "b09_log_format",
	.init = b09_init,
	.exit = b09_exit,
	.test_cases = b09_cases,
};
kunit_test_suite(b09_suite);
