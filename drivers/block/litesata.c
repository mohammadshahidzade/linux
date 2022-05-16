// SPDX-License-Identifier: GPL-2.0
/*
 * LiteX LiteSATA block driver
 *
 * Copyright (c) 2022 Gabriel Somlo <gsomlo@gmail.com>
 */

/*

NOTE: This is alpha quality, experimental work-in-progress. Constructive
advice on how to make it better appreciated. If you're going to tell me
how horrible it is and how much it sucks, I already know that, thanks ;)

Inspired by `drivers/block/n64cart.c` -- I needed something super simple
to get started. Mounting partitions fails, and there's no write support.

I used this in DTS (adjust with your own addresses from csr.csv):

	...
	soc {
		...
                litesata0: litesata@12003000 {
                        compatible = "litex,litesata";
                        reg = <0x12003000 0x100>,
                                <0x12004800 0x100>,
                                <0x12005000 0x100>,
                                <0x12004000 0x100>,
                                <0x12003800 0x100>;
                        reg-names = "ident", "phy", "reader", "writer", "irq";
                        interrupt-parent = <&L1>;
                        interrupts = <4>;
                };
		...

	}
	...
NOTE: "irq" not (yet) used -- support will be added soon.
*/

#include <linux/bits.h>
#include <linux/blkdev.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/litex.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#define LITESATA_ID_STRT   0x00 // 1bit, w
#define LITESATA_ID_DONE   0x04 // 1bit, ro
#define LITESATA_ID_DWIDTH 0x08 // 16bit, ro
#define LITESATA_ID_SRCVLD 0x0c // 1bit, ro
#define LITESATA_ID_SRCRDY 0x10 // 1bit, w
#define LITESATA_ID_SRCDAT 0x14 // 32bit, ro

#define LITESATA_PHY_ENA   0x00
#define LITESATA_PHY_STS   0x04

#define PHY_STS_RDY BIT(0)
#define PHY_STS_TX  BIT(1)
#define PHY_STS_RX  BIT(2)
#define PHY_STS_CTL BIT(2)

#define LITESATA_DMA_SECT  0x00
#define LITESATA_DMA_ADDR  0x08
#define LITESATA_DMA_STRT  0x10
#define LITESATA_DMA_DONE  0x14
#define LITESATA_DMA_ERR   0x18

struct litesata_blk_host {
	void __iomem *lsident;
	void __iomem *lsphy;
	void __iomem *lsreader;
	void __iomem *lswriter;
};
static struct litesata_blk_host lbh_record, *lbh = &lbh_record;

/* Process a single bvec of a bio. */
static bool litesata_do_bvec(struct device *dev, struct bio_vec *bv, u32 sec)
{
	dma_addr_t dma;
	int i;

	/* sanity check */
	if ((bv->bv_len % SECTOR_SIZE) != 0)
		dev_warn(dev, "bv_len=%d (not multiple of 512)!\n", bv->bv_len);

	dma = dma_map_bvec(dev, bv, DMA_FROM_DEVICE, 0);
	if (dma_mapping_error(dev, dma))
		return false;

	for (i = 0; i < bv->bv_len / SECTOR_SIZE; i++, sec++, dma += SECTOR_SIZE) {
		do {
			msleep(10);
			litex_write8(lbh->lsreader + LITESATA_DMA_STRT, 0);
			litex_write64(lbh->lsreader + LITESATA_DMA_SECT, sec);
			litex_write64(lbh->lsreader + LITESATA_DMA_ADDR, dma);
			litex_write8(lbh->lsreader + LITESATA_DMA_STRT, 1);
			while ((litex_read8(lbh->lsreader + LITESATA_DMA_DONE) & 0x01) == 0);
		} while ((litex_read8(lbh->lsreader + LITESATA_DMA_ERR) & 0x01) != 0);
	}

	dma_unmap_page(dev, dma, bv->bv_len, DMA_FROM_DEVICE);
	return true;
}

static void litesata_submit_bio(struct bio *bio)
{
	struct bio_vec bvec;
	struct bvec_iter iter;
	struct device *dev = bio->bi_bdev->bd_disk->private_data;
	u32 sec = bio->bi_iter.bi_sector;

	bio_for_each_segment(bvec, bio, iter) {
		if (!litesata_do_bvec(dev, &bvec, sec)) {
			bio_io_error(bio);
			return;
		}
		sec+= bvec.bv_len / SECTOR_SIZE;
	}

	bio_endio(bio);
}

static const struct block_device_operations litesata_fops = {
	.owner		= THIS_MODULE,
	.submit_bio	= litesata_submit_bio,
};

static int litesata_init_ident(struct device *dev, sector_t *size)
{
	int i;
	u32 data;
	u16 buf[128];
	u8 model[38];

	/* reset phy */
	litex_write8(lbh->lsphy + LITESATA_PHY_ENA, 0);
	msleep(1);
	litex_write8(lbh->lsphy + LITESATA_PHY_ENA, 1);
	msleep(100);
	/* check phy status */
	if ((litex_read8(lbh->lsphy + LITESATA_PHY_STS) & 0x01) == 0)
		return -ENODEV;

	/* initiate `identify` sequence */
	litex_write8(lbh->lsident + LITESATA_ID_STRT, 1);
	msleep(100);
	/* check `identify` status */
	if ((litex_read8(lbh->lsident + LITESATA_ID_DONE) & 0x01) == 0)
		return -ENODEV;

	/* read `identify` response into buf */
	// FIXME: make buf be u32[64], read in-place, and use le/be/2cpu
	for(i = 0;
	    i < 128 && litex_read8(lbh->lsident + LITESATA_ID_SRCVLD);
	    i += 2) {
		data = litex_read32(lbh->lsident + LITESATA_ID_SRCDAT);
		litex_write8(lbh->lsident + LITESATA_ID_SRCRDY, 1);
		buf[i + 0] = ((data >>  0) & 0xffff);
		buf[i + 1] = ((data >> 16) & 0xffff);
	}
	/* get disk model */
	// FIXME: there's gotta be a better way to do this :)
	for (i = 0; i < 18; i++) {
		model[2*i + 0] = (buf[27+i] >> 8) & 0xff;
		model[2*i + 1] = (buf[27+i] >> 0) & 0xff;
	}
	model[36] = model[37] = 0;
	/* get disk capacity */
	*size = 0;
	*size += (((u64) buf[100]) <<  0);
	*size += (((u64) buf[101]) << 16);
	*size += (((u64) buf[102]) << 32);
	*size += (((u64) buf[103]) << 48);

	/* success */
	dev_info(dev, "%Ld bytes; %s\n", *size << SECTOR_SHIFT, model);
	return 0;
}

static int litesata_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gendisk *disk;
	sector_t size;
	int t;
	int err = -ENOMEM;

	lbh->lsident = devm_platform_ioremap_resource_byname(pdev, "ident");
	if (IS_ERR(lbh->lsident))
		return PTR_ERR(lbh->lsident);

	lbh->lsphy = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(lbh->lsphy))
		return PTR_ERR(lbh->lsphy);

	lbh->lsreader = devm_platform_ioremap_resource_byname(pdev, "reader");
	if (IS_ERR(lbh->lsreader))
		return PTR_ERR(lbh->lsreader);

	lbh->lswriter = devm_platform_ioremap_resource_byname(pdev, "writer");
	if (IS_ERR(lbh->lswriter))
		return PTR_ERR(lbh->lswriter);

	t = 16;
	do
		err = litesata_init_ident(dev, &size);
	while (err && t--);
	if (err)
		return err;

	// FIXME: is there a devm version of this?
	disk = blk_alloc_disk(NUMA_NO_NODE);
	if (!disk)
		goto out;

	disk->first_minor = 0;
	// FIXME: why is simply uncommenting the following insufficient?
	// partitions are (sometimes?) detected, but mounting them fails!
	//disk->flags = GENHD_FL_NO_PART;
	disk->fops = &litesata_fops;
	disk->private_data = dev;
	strcpy(disk->disk_name, "litesata");

	set_capacity(disk, size);
	set_disk_ro(disk, 1);

	blk_queue_flag_set(QUEUE_FLAG_NONROT, disk->queue);
	blk_queue_physical_block_size(disk->queue, SECTOR_SIZE);
	blk_queue_logical_block_size(disk->queue, SECTOR_SIZE);

	err = add_disk(disk);
	if (err)
		goto out_cleanup_disk;

	dev_info(dev, "probe success\n");
	return 0;

out_cleanup_disk:
	blk_cleanup_disk(disk);
out:
	return err;
}

static int litesata_remove(struct platform_device *pdev)
{
	return 0;
}

static const struct of_device_id litesata_match[] = {
	{ .compatible = "litex,litesata" },
	{ }
};
MODULE_DEVICE_TABLE(of, litesata_match);

static struct platform_driver litesata_driver = {
	.probe = litesata_probe,
	.remove = litesata_remove,
	.driver = {
		.name = "litesata",
		.of_match_table = litesata_match,
	},
};
module_platform_driver(litesata_driver);

MODULE_DESCRIPTION("LiteX LiteSATA block driver");
MODULE_AUTHOR("Gabriel Somlo <gsomlo@gmail.com>");
MODULE_LICENSE("GPL v2");
