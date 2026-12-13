// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/version.h>

#define DEV_NAME         "tsuzero"
#define ZERO_SECTOR_SIZE 512U

static unsigned int size_mb = 16;
module_param(size_mb, uint, 0444);
MODULE_PARM_DESC(size_mb, "Virtual block device size in MiB (1..1024)");

static int zero_major;
static struct gendisk *zero_disk;

static void tsuzero_submit_bio(struct bio *bio)
{
	struct bio_vec bvec;
	struct bvec_iter iter;

	if (bio_op(bio) != REQ_OP_READ) {
		bio->bi_status = BLK_STS_NOTSUPP;
		bio_endio(bio);
		return;
	}

	bio_for_each_segment(bvec, bio, iter) {
		void *addr = kmap_local_page(bvec.bv_page);

		memset(addr + bvec.bv_offset, 0, bvec.bv_len);
		kunmap_local(addr);
		flush_dcache_page(bvec.bv_page);
	}

	bio_endio(bio);
}

static const struct block_device_operations tsuzero_fops = {
	.owner      = THIS_MODULE,
	.submit_bio = tsuzero_submit_bio,
};

static int __init tsuzero_init(void)
{
	sector_t nr_sectors;
	int ret;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
	struct queue_limits lim = {
		.logical_block_size  = ZERO_SECTOR_SIZE,
		.physical_block_size = ZERO_SECTOR_SIZE,
	};
#endif

	if (size_mb == 0)
		size_mb = 1;
	if (size_mb > 1024)
		size_mb = 1024;

	zero_major = register_blkdev(0, DEV_NAME);
	if (zero_major < 0) {
		pr_err("tsuzero: register_blkdev failed (%d)\n", zero_major);
		return zero_major;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
	zero_disk = blk_alloc_disk(&lim, NUMA_NO_NODE);
	if (IS_ERR(zero_disk)) {
		ret = PTR_ERR(zero_disk);
		zero_disk = NULL;
		goto err_unreg;
	}
#else
	zero_disk = blk_alloc_disk(NUMA_NO_NODE);
	if (!zero_disk) {
		ret = -ENOMEM;
		goto err_unreg;
	}
	blk_queue_logical_block_size(zero_disk->queue, ZERO_SECTOR_SIZE);
	blk_queue_physical_block_size(zero_disk->queue, ZERO_SECTOR_SIZE);
#endif

	zero_disk->major = zero_major;
	zero_disk->first_minor = 0;
	zero_disk->minors = 1;
	zero_disk->fops = &tsuzero_fops;
	zero_disk->flags |= GENHD_FL_NO_PART;
	snprintf(zero_disk->disk_name, DISK_NAME_LEN, "%s", DEV_NAME);

	nr_sectors = (sector_t)size_mb * (1024U * 1024U / ZERO_SECTOR_SIZE);
	set_capacity(zero_disk, nr_sectors);
	set_disk_ro(zero_disk, 1);

	ret = add_disk(zero_disk);
	if (ret) {
		pr_err("tsuzero: add_disk failed (%d)\n", ret);
		goto err_put_disk;
	}

	pr_info("tsuzero: registered /dev/%s (major=%d, size=%u MiB, read-only)\n",
		DEV_NAME, zero_major, size_mb);
	return 0;

err_put_disk:
	put_disk(zero_disk);
	zero_disk = NULL;
err_unreg:
	unregister_blkdev(zero_major, DEV_NAME);
	zero_major = 0;
	return ret;
}

static void __exit tsuzero_exit(void)
{
	if (zero_disk) {
		del_gendisk(zero_disk);
		put_disk(zero_disk);
		zero_disk = NULL;
	}

	if (zero_major > 0) {
		unregister_blkdev(zero_major, DEV_NAME);
		zero_major = 0;
	}

	pr_info("tsuzero: unregistered /dev/%s\n", DEV_NAME);
}

module_init(tsuzero_init);
module_exit(tsuzero_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Alexander");
MODULE_DESCRIPTION("TSU OS Lab 5: read-only /dev/zero block device emulator");
