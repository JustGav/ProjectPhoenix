// SPDX-License-Identifier: GPL-2.0
/*
 * NAND controller for the Sonos ZP100 (Rincon).
 *
 * Ported to Linux 6.6 from the Sonos GPL linux-2.4.22 nand_rincon.c:
 *   IO window     0xA8000000 (phys 0x08000000, CS2)
 *   CLE           SCI  SCSPTR1 0xFFE0001C bit 0x04
 *   ALE           SCIF SCSPTR2 0xFFE80020 bit 0x04
 *   chip_delay    15 us, no SH CE/RB GPIO
 *   OOB ECC       Hamming, small-page placement 0,1,2,3,6,7
 *   BBM           OOB byte 5
 *   tags          OOB[8..9] 19 74 / 74 19, generation OOB[10..11]
 *   partitions    on-flash table at logical block 1, PTF_REL
 *   boot section  n[1] > n[0]
 *
 * Stock Linux mounted root through mtdblock_autobadmap. This driver
 * registers a read-only "rootfs" MTD that concatenates the good blocks
 * of the selected ROOT partition and points ROOT_DEV at it.
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/major.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/mtd/rawnand.h>
#include <linux/root_dev.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <asm/unaligned.h>

#define RINCON_NAND_PHYS	0x08000000
#define RINCON_SCI_PHYS		0xffe00000
#define RINCON_SCIF_PHYS	0xffe80000
#define RINCON_SCSPTR1_OFF	0x1c
#define RINCON_SCSPTR2_OFF	0x20
#define RINCON_SCSMR1_OFF	0x00
#define RINCON_SCSCR1_OFF	0x08
#define RINCON_SCSCR2_OFF	0x08
#define RINCON_CLE_ALE_BIT	0x04
#define RINCON_CLE_ALE_IO	0x08
#define RINCON_CHIPDELAY_US	15
#define RINCON_PAGE_SIZE	512
#define RINCON_OOB_SIZE		16
#define RINCON_BLOCK_SIZE	16384
#define RINCON_PAGES_PER_BLOCK	32
#define RINCON_MAX_PARTS	10
#define RINCON_PT_MAGIC		0x653503e4
#define RINCON_PTF_REL		1
#define RINCON_PE_END		0
#define RINCON_PE_DIAGS		1
#define RINCON_PE_KERNEL	16
#define RINCON_PE_ROOT		17
#define RINCON_PE_OPT		18
#define RINCON_PE_JFFS		64
#define RINCON_TAG_CONT0	0x19
#define RINCON_TAG_CONT1	0x74
#define RINCON_TAG_END0		0x74
#define RINCON_TAG_END1		0x19
#define RINCON_MDP_MAGIC	0xce10e47d

/*
 * mtd_device_register() probes cmdlinepart/ofpart and calls request_module().
 * This board already has an on-flash partition table, and those probes stall
 * in usermodehelper while nand_rincon_init() is still running.
 */
static const char * const rincon_part_probe_types[] = { NULL };

struct rincon_pt_ent {
	u32 pe_type;
	s32 pe_start;
	s32 pe_nblocks;
};

struct rincon_ptable {
	u32 pt_magic;
	u32 pt_flags;
	struct rincon_pt_ent pt_entries[RINCON_MAX_PARTS];
	u8 pt_reserved[384];
};

struct rincon_badmap_ent {
	int pbase;
	int lbase;
	int nblocks;
};

struct rincon_nand {
	struct nand_chip chip;
	void __iomem *nand_io;
	void __iomem *sci;
	void __iomem *scif;
	struct mtd_info *mtd;
	struct rincon_badmap_ent *badmap;
	int badmap_ents;
	int ngood;
	struct rincon_ptable pt;
	struct mtd_partition parts[RINCON_MAX_PARTS];
	char part_names[RINCON_MAX_PARTS][12];
	int nparts;
	int boot_section;
	int boot_generation;
	struct mtd_info root_mtd;
	int *root_pblocks;
	int root_nblocks;
	int mtd_parts_live;
};

static struct rincon_nand *rincon;
static u8 zp100_mdp_serial[6];
static u32 zp100_mdp_submodel;
static int zp100_mdp_valid;
static u8 zp100_nand_id[2];
static int zp100_nand_id_valid;
static struct kobject *zp100_fw_kobj;

int zp100_mdp_copy_serial(u8 mac[6])
{
	if (!zp100_mdp_valid)
		return -ENOENT;
	memcpy(mac, zp100_mdp_serial, 6);
	return 0;
}
EXPORT_SYMBOL_GPL(zp100_mdp_copy_serial);

u32 zp100_mdp_get_submodel(void)
{
	return zp100_mdp_valid ? zp100_mdp_submodel : 0;
}
EXPORT_SYMBOL_GPL(zp100_mdp_get_submodel);

static ssize_t serial_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	if (!zp100_mdp_valid)
		return sysfs_emit(buf, "\n");
	return sysfs_emit(buf, "%pM\n", zp100_mdp_serial);
}

static ssize_t submodel_show(struct kobject *kobj, struct kobj_attribute *attr,
			     char *buf)
{
	return sysfs_emit(buf, "%u\n", zp100_mdp_get_submodel());
}

static ssize_t nand_id_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	if (!zp100_nand_id_valid)
		return sysfs_emit(buf, "\n");
	return sysfs_emit(buf, "%02x:%02x\n", zp100_nand_id[0], zp100_nand_id[1]);
}

static struct kobj_attribute serial_attr = __ATTR_RO(serial);
static struct kobj_attribute submodel_attr = __ATTR_RO(submodel);
static struct kobj_attribute nand_id_attr = __ATTR_RO(nand_id);

static struct attribute *zp100_fw_attrs[] = {
	&serial_attr.attr,
	&submodel_attr.attr,
	&nand_id_attr.attr,
	NULL,
};

static const struct attribute_group zp100_fw_group = {
	.attrs = zp100_fw_attrs,
};

static void rincon_publish_mdp(void)
{
	zp100_fw_kobj = kobject_create_and_add("zp100", firmware_kobj);
	if (!zp100_fw_kobj)
		return;
	if (sysfs_create_group(zp100_fw_kobj, &zp100_fw_group)) {
		kobject_put(zp100_fw_kobj);
		zp100_fw_kobj = NULL;
	}
}

static void rincon_unpublish_mdp(void)
{
	if (!zp100_fw_kobj)
		return;
	sysfs_remove_group(zp100_fw_kobj, &zp100_fw_group);
	kobject_put(zp100_fw_kobj);
	zp100_fw_kobj = NULL;
}

static const struct rincon_ptable rincon_fallback_pt = {
	.pt_magic = 0,
	.pt_flags = 0,
	.pt_entries = {
		{ RINCON_PE_DIAGS, 0, 16 },
		{ RINCON_PE_KERNEL, 16, 48 },
		{ RINCON_PE_ROOT, 64, 128 },
		{ RINCON_PE_OPT, 192, 256 },
		{ RINCON_PE_JFFS, 448, 576 },
		{ RINCON_PE_END, 0, 0 },
	},
};

static void rincon_init_alecle(struct rincon_nand *rn)
{
	u8 smr, scr1, sptr1;
	u16 scr2, sptr2;
	unsigned long flags;

	local_irq_save(flags);
	smr = readb(rn->sci + RINCON_SCSMR1_OFF);
	writeb(smr & ~0x80, rn->sci + RINCON_SCSMR1_OFF);
	scr1 = readb(rn->sci + RINCON_SCSCR1_OFF);
	writeb(scr1 & ~0x03, rn->sci + RINCON_SCSCR1_OFF);
	sptr1 = readb(rn->sci + RINCON_SCSPTR1_OFF);
	writeb((sptr1 & ~0x0c) | RINCON_CLE_ALE_IO, rn->sci + RINCON_SCSPTR1_OFF);
	scr2 = readw(rn->scif + RINCON_SCSCR2_OFF);
	writew(scr2 & ~0x03, rn->scif + RINCON_SCSCR2_OFF);
	sptr2 = readw(rn->scif + RINCON_SCSPTR2_OFF);
	writew((sptr2 & ~0x0c) | RINCON_CLE_ALE_IO, rn->scif + RINCON_SCSPTR2_OFF);
	local_irq_restore(flags);
}

static void rincon_release_alecle(struct rincon_nand *rn)
{
	u8 sptr1;
	u16 sptr2;
	unsigned long flags;

	/* Return SCI/SCIF SCSPTR pins to peripheral mode after NAND CLE/ALE. */
	local_irq_save(flags);
	sptr1 = readb(rn->sci + RINCON_SCSPTR1_OFF);
	writeb(sptr1 & ~RINCON_CLE_ALE_IO, rn->sci + RINCON_SCSPTR1_OFF);
	sptr2 = readw(rn->scif + RINCON_SCSPTR2_OFF);
	writew(sptr2 & ~RINCON_CLE_ALE_IO, rn->scif + RINCON_SCSPTR2_OFF);
	local_irq_restore(flags);
}

static void rincon_cmd_ctrl(struct nand_chip *chip, int dat, unsigned int ctrl)
{
	struct rincon_nand *rn = container_of(chip, struct rincon_nand, chip);
	unsigned long flags;
	u8 sptr1, scr1;
	u16 sptr2, scr2;

	if (ctrl & NAND_CTRL_CHANGE) {
		local_irq_save(flags);
		/* ttySC1/M16 open clears SCIF SCKIO. Reclaim CLE/ALE as GPIO
		 * outputs on every NAND control change so later rootfs reads
		 * still work after zp100d starts.
		 */
		scr1 = readb(rn->sci + RINCON_SCSCR1_OFF);
		writeb(scr1 & ~0x03, rn->sci + RINCON_SCSCR1_OFF);
		sptr1 = readb(rn->sci + RINCON_SCSPTR1_OFF);
		sptr1 |= RINCON_CLE_ALE_IO;
		if (ctrl & NAND_CLE)
			sptr1 |= RINCON_CLE_ALE_BIT;
		else
			sptr1 &= ~RINCON_CLE_ALE_BIT;
		writeb(sptr1, rn->sci + RINCON_SCSPTR1_OFF);
		scr2 = readw(rn->scif + RINCON_SCSCR2_OFF);
		writew(scr2 & ~0x03, rn->scif + RINCON_SCSCR2_OFF);
		sptr2 = readw(rn->scif + RINCON_SCSPTR2_OFF);
		sptr2 |= RINCON_CLE_ALE_IO;
		if (ctrl & NAND_ALE)
			sptr2 |= RINCON_CLE_ALE_BIT;
		else
			sptr2 &= ~RINCON_CLE_ALE_BIT;
		writew(sptr2, rn->scif + RINCON_SCSPTR2_OFF);
		local_irq_restore(flags);
		udelay(1);
	}
	if (dat != NAND_CMD_NONE) {
		writeb(dat, rn->nand_io);
		udelay(1);
	}
}

static void rincon_select_chip(struct nand_chip *chip, int cs)
{
	udelay(RINCON_CHIPDELAY_US);
}

static int rincon_ltop(struct rincon_nand *rn, int logical)
{
	int i;

	if (logical < 0)
		return -1;
	for (i = 0; i < rn->badmap_ents; i++) {
		if (logical < rn->badmap[i].lbase + rn->badmap[i].nblocks)
			return rn->badmap[i].pbase + logical - rn->badmap[i].lbase;
	}
	return -1;
}

static int rincon_build_badmap(struct rincon_nand *rn)
{
	struct mtd_info *mtd = rn->mtd;
	int nblocks = mtd_div_by_eb(mtd->size, mtd);
	int page, lblock = 0, lastbad = 1, x;
	int max_ents = nblocks ? nblocks : 1;

	kfree(rn->badmap);
	rn->badmap = kcalloc(max_ents, sizeof(*rn->badmap), GFP_KERNEL);
	if (!rn->badmap)
		return -ENOMEM;

	rn->badmap_ents = 0;
	rn->ngood = 0;
	for (page = 0; page < (mtd->size >> 9); page += RINCON_PAGES_PER_BLOCK) {
		if (mtd_block_isbad(mtd, (loff_t)page << 9) > 0) {
			lastbad = 1;
			continue;
		}
		if (lastbad) {
			if (rn->badmap_ents >= max_ents)
				return -EINVAL;
			rn->badmap[rn->badmap_ents].pbase = page >> 5;
			rn->badmap[rn->badmap_ents].lbase = lblock;
			rn->badmap[rn->badmap_ents].nblocks = 0;
			rn->badmap_ents++;
		}
		lastbad = 0;
		rn->badmap[rn->badmap_ents - 1].nblocks++;
		lblock++;
		rn->ngood++;
	}
	for (x = 0; x < rn->badmap_ents; x++)
		pr_info("nand_rincon: badmap %d lbase %d pbase %d nblocks %d\n",
			x, rn->badmap[x].lbase, rn->badmap[x].pbase,
			rn->badmap[x].nblocks);
	return rn->ngood > 0 ? 0 : -ENODEV;
}

static int rincon_read_page(struct mtd_info *mtd, loff_t from, u8 *data, u8 *oob)
{
	struct mtd_oob_ops ops = {
		.mode = MTD_OPS_PLACE_OOB,
		.len = data ? RINCON_PAGE_SIZE : 0,
		.ooblen = oob ? RINCON_OOB_SIZE : 0,
		.datbuf = data,
		.oobbuf = oob,
	};
	int ret = mtd_read_oob(mtd, from, &ops);

	if (ret && ret != -EUCLEAN)
		return ret;
	if (data && ops.retlen != RINCON_PAGE_SIZE)
		return -EIO;
	if (oob && ops.oobretlen != RINCON_OOB_SIZE)
		return -EIO;
	return 0;
}

static int rincon_check_partition(struct rincon_nand *rn, int start, int end)
{
	u8 oob[RINCON_OOB_SIZE];
	int page = start << 5;
	int last = (end << 5) + 31;
	int gen = 0, h, ret;

	while (page <= last) {
		if ((page & 31) == 0 &&
		    mtd_block_isbad(rn->mtd, (loff_t)page << 9) > 0) {
			pr_info("nand_rincon: block %d is bad\n", page >> 5);
			page += RINCON_PAGES_PER_BLOCK;
			continue;
		}
		ret = rincon_read_page(rn->mtd, (loff_t)page << 9, NULL, oob);
		if (ret) {
			pr_err("nand_rincon: partition read failed\n");
			return -1;
		}
		if (!((oob[8] == RINCON_TAG_CONT0 && oob[9] == RINCON_TAG_CONT1) ||
		      (oob[8] == RINCON_TAG_END0 && oob[9] == RINCON_TAG_END1))) {
			pr_err("nand_rincon: bad page magic\n");
			return -1;
		}
		h = oob[10] | (oob[11] << 8);
		if (h == 0) {
			pr_err("nand_rincon: bad generation 0\n");
			return -1;
		}
		if (gen == 0)
			gen = h;
		if (gen != h) {
			pr_err("nand_rincon: generation mismatch\n");
			return -1;
		}
		if (oob[8] == RINCON_TAG_END0 && oob[9] == RINCON_TAG_END1) {
			pr_info("nand_rincon: partition %d-%d generation %d\n",
				start, end, gen);
			return gen;
		}
		if (rn->pt.pt_magic != RINCON_PT_MAGIC)
			return gen;
		if (page == last)
			break;
		page = last;
	}
	pr_err("nand_rincon: partition ended before end tag\n");
	return -1;
}

static const char *rincon_part_name(u32 type, int section, int *kernel_n,
				    int *root_n)
{
	switch (type) {
	case RINCON_PE_DIAGS:
		return "DIAGS";
	case RINCON_PE_KERNEL:
		return (*kernel_n)++ ? "KERNEL1" : "KERNEL0";
	case RINCON_PE_ROOT:
		return (*root_n)++ ? "ROOT1" : "ROOT0";
	case RINCON_PE_OPT:
		return section ? "OPT1" : "OPT0";
	case RINCON_PE_JFFS:
		return "JFFS";
	default:
		return "UNUSED";
	}
}

static int rincon_map_partitions(struct rincon_nand *rn)
{
	int x, s, e, section = 0, kernel_n = 0, root_n = 0;

	rn->nparts = 0;
	for (x = 0; x < RINCON_MAX_PARTS; x++) {
		if (rn->pt.pt_entries[x].pe_type == RINCON_PE_END)
			break;
		if (rn->pt.pt_flags & RINCON_PTF_REL) {
			s = rincon_ltop(rn, rn->pt.pt_entries[x].pe_start);
			e = rincon_ltop(rn, rn->pt.pt_entries[x].pe_start +
					rn->pt.pt_entries[x].pe_nblocks - 1);
			if (s < 0 || e < 0)
				return -EINVAL;
			e = e - s + 1;
		} else {
			s = rn->pt.pt_entries[x].pe_start;
			e = rn->pt.pt_entries[x].pe_nblocks;
		}
		if (rn->pt.pt_entries[x].pe_type == RINCON_PE_JFFS)
			section = 1;
		strscpy(rn->part_names[x],
			rincon_part_name(rn->pt.pt_entries[x].pe_type, section,
					 &kernel_n, &root_n),
			sizeof(rn->part_names[x]));
		rn->parts[x].name = rn->part_names[x];
		rn->parts[x].types = rincon_part_probe_types;
		rn->parts[x].offset = (u64)s * RINCON_BLOCK_SIZE;
		rn->parts[x].size = (u64)e * RINCON_BLOCK_SIZE;
		rn->nparts++;
		pr_info("nand_rincon: partition %d %s offset %u size %u\n",
			x, rn->part_names[x], (u32)rn->parts[x].offset,
			(u32)rn->parts[x].size);
	}
	return rn->nparts ? 0 : -EINVAL;
}

static int rincon_select_section(struct rincon_nand *rn)
{
	int x, s, e, section = 0, skip = 0, boundary = 0;
	int n[2] = { 0, 0 };
	int g;

	if (rn->pt.pt_magic != RINCON_PT_MAGIC) {
		pr_info("nand_rincon: no partition table, checking stock kernel range\n");
		rn->boot_generation = rincon_check_partition(rn, 16, 63);
		rn->boot_section = 0;
		return rn->boot_generation > 0 ? 0 : -ENODEV;
	}

	for (x = 0; x < rn->nparts; x++) {
		if (rn->pt.pt_entries[x].pe_type == RINCON_PE_JFFS) {
			section++;
			boundary = x;
			skip = 0;
			continue;
		}
		if (skip)
			continue;
		if (rn->pt.pt_entries[x].pe_type != RINCON_PE_KERNEL &&
		    rn->pt.pt_entries[x].pe_type != RINCON_PE_ROOT &&
		    rn->pt.pt_entries[x].pe_type != RINCON_PE_OPT)
			continue;
		if (rn->pt.pt_flags & RINCON_PTF_REL) {
			s = rincon_ltop(rn, rn->pt.pt_entries[x].pe_start);
			e = rincon_ltop(rn, rn->pt.pt_entries[x].pe_start +
					rn->pt.pt_entries[x].pe_nblocks - 1);
		} else {
			s = rn->pt.pt_entries[x].pe_start;
			e = rn->pt.pt_entries[x].pe_start +
			    rn->pt.pt_entries[x].pe_nblocks - 1;
		}
		if (s < 0 || e < 0) {
			n[section] = 0;
			skip = 1;
			continue;
		}
		g = rincon_check_partition(rn, s, e);
		if (g <= 0) {
			n[section] = 0;
			skip = 1;
			continue;
		}
		if (n[section] == 0)
			n[section] = g;
		if (g != n[section]) {
			n[section] = 0;
			skip = 1;
		}
	}

	if (n[1] > n[0]) {
		rn->boot_section = 1;
		rn->boot_generation = n[1];
		pr_info("nand_rincon: selected boot section 1 generation %d\n",
			n[1]);
		return boundary;
	}
	if (n[0] > 0) {
		rn->boot_section = 0;
		rn->boot_generation = n[0];
		pr_info("nand_rincon: selected boot section 0 generation %d\n",
			n[0]);
		return 0;
	}
	pr_err("nand_rincon: no good boot section\n");
	return -ENODEV;
}

static int rincon_root_read(struct mtd_info *mtd, loff_t from, size_t len,
			    size_t *retlen, u_char *buf)
{
	struct rincon_nand *rn = mtd->priv;
	size_t done = 0;
	int ret = 0;

	*retlen = 0;
	while (done < len) {
		loff_t logical = from + done;
		int lblock, page, pblock;
		loff_t phys;
		size_t chunk, got = 0;
		int r;

		if (logical >= mtd->size)
			break;
		lblock = logical >> 14;
		if (lblock < 0 || lblock >= rn->root_nblocks)
			return -EINVAL;
		pblock = rn->root_pblocks[lblock];
		page = (logical >> 9) & 31;
		phys = ((loff_t)pblock << 14) + ((loff_t)page << 9) +
		       (logical & 511);
		chunk = min_t(size_t, len - done, 512 - (logical & 511));
		r = mtd_read(rn->mtd, phys, chunk, &got, buf + done);
		if (r && r != -EUCLEAN)
			return r;
		if (r == -EUCLEAN)
			ret = -EUCLEAN;
		if (got != chunk)
			return -EIO;
		done += chunk;
	}
	*retlen = done;
	return ret;
}

static int rincon_register_root(struct rincon_nand *rn, int start_idx)
{
	int x, s, e, b, n = 0;
	u32 type;

	for (x = start_idx; x < rn->nparts; x++) {
		type = rn->pt.pt_entries[x].pe_type;
		if (type == RINCON_PE_END)
			break;
		if (type == RINCON_PE_JFFS && x != start_idx)
			break;
		if (type != RINCON_PE_ROOT)
			continue;
		if (rn->pt.pt_magic == RINCON_PT_MAGIC &&
		    (rn->pt.pt_flags & RINCON_PTF_REL)) {
			s = rincon_ltop(rn, rn->pt.pt_entries[x].pe_start);
			e = rincon_ltop(rn, rn->pt.pt_entries[x].pe_start +
					rn->pt.pt_entries[x].pe_nblocks - 1);
		} else if (rn->pt.pt_magic == RINCON_PT_MAGIC) {
			s = rn->pt.pt_entries[x].pe_start;
			e = rn->pt.pt_entries[x].pe_start +
			    rn->pt.pt_entries[x].pe_nblocks - 1;
		} else {
			s = 64;
			e = 191;
		}
		if (s < 0 || e < s)
			return -EINVAL;
		rn->root_nblocks = 0;
		for (b = s; b <= e; b++) {
			if (mtd_block_isbad(rn->mtd, (loff_t)b << 14) > 0)
				continue;
			rn->root_nblocks++;
		}
		if (!rn->root_nblocks)
			return -ENODEV;
		kfree(rn->root_pblocks);
		rn->root_pblocks = kcalloc(rn->root_nblocks, sizeof(int),
					   GFP_KERNEL);
		if (!rn->root_pblocks)
			return -ENOMEM;
		for (b = s; b <= e; b++) {
			if (mtd_block_isbad(rn->mtd, (loff_t)b << 14) > 0)
				continue;
			rn->root_pblocks[n++] = b;
		}
		memset(&rn->root_mtd, 0, sizeof(rn->root_mtd));
		rn->root_mtd.name = "rootfs";
		rn->root_mtd.type = MTD_ROM;
		rn->root_mtd.flags = MTD_CAP_ROM | MTD_NO_ERASE;
		rn->root_mtd.size = (u64)rn->root_nblocks * RINCON_BLOCK_SIZE;
		rn->root_mtd.erasesize = RINCON_BLOCK_SIZE;
		rn->root_mtd.writesize = RINCON_PAGE_SIZE;
		rn->root_mtd.writebufsize = RINCON_PAGE_SIZE;
		rn->root_mtd.priv = rn;
		rn->root_mtd.owner = THIS_MODULE;
		rn->root_mtd._read = rincon_root_read;
		if (mtd_device_parse_register(&rn->root_mtd, rincon_part_probe_types,
					      NULL, NULL, 0))
			return -ENODEV;
		ROOT_DEV = MKDEV(MTD_BLOCK_MAJOR, rn->root_mtd.index);
		pr_info("nand_rincon: rootfs mtd%d blocks %d size %u\n",
			rn->root_mtd.index, rn->root_nblocks,
			(u32)rn->root_mtd.size);
		return 0;
	}
	return -ENODEV;
}

static void rincon_read_mdp(struct rincon_nand *rn)
{
	u8 buf[RINCON_PAGE_SIZE];
	u32 magic;

	zp100_mdp_valid = 0;
	if (rincon_read_page(rn->mtd, 0, buf, NULL)) {
		pr_info("nand_rincon: read MDP failed\n");
		return;
	}
	magic = get_unaligned_le32(buf);
	if (magic != RINCON_MDP_MAGIC) {
		pr_info("nand_rincon: no MDP\n");
		return;
	}
	zp100_mdp_submodel = get_unaligned_le32(buf + 12);
	memcpy(zp100_mdp_serial, buf + 20, 6);
	zp100_mdp_valid = 1;
	pr_info("nand_rincon: MDP serial %pM submodel %u\n",
		zp100_mdp_serial, zp100_mdp_submodel);
}

static int rincon_scan_flash(struct rincon_nand *rn)
{
	u8 buf[RINCON_PAGE_SIZE];
	int ret, start_idx, ptable_block;

	ret = rincon_build_badmap(rn);
	if (ret)
		return ret;

	rincon_read_mdp(rn);

	rn->pt = rincon_fallback_pt;
	ptable_block = rincon_ltop(rn, 1);
	if (ptable_block >= 0 &&
	    !rincon_read_page(rn->mtd, (loff_t)ptable_block << 14, buf, NULL)) {
		struct rincon_ptable *pt = (struct rincon_ptable *)buf;

		if (pt->pt_magic == RINCON_PT_MAGIC) {
			memcpy(&rn->pt, pt, sizeof(rn->pt));
			pr_info("nand_rincon: partition table magic ok flags 0x%x\n",
				rn->pt.pt_flags);
		} else {
			pr_info("nand_rincon: no partition table on logical block 1\n");
		}
	}

	ret = rincon_map_partitions(rn);
	if (ret)
		return ret;
	ret = mtd_device_parse_register(rn->mtd, rincon_part_probe_types, NULL,
					rn->parts, rn->nparts);
	if (ret)
		return ret;
	rn->mtd_parts_live = 1;

	start_idx = rincon_select_section(rn);
	if (start_idx < 0)
		return start_idx;
	return rincon_register_root(rn, start_idx);
}

/*
 * Linux 6.6 software Hamming does not match the stock 2.4 / Rincon ECC
 * that install0 and the bootloader write. Use the classic 256-byte
 * algorithm so squashfs reads see the programmed page data.
 */
static const u8 rincon_ecc_precalc[] = {
	0x00, 0x55, 0x56, 0x03, 0x59, 0x0c, 0x0f, 0x5a, 0x5a, 0x0f, 0x0c, 0x59, 0x03, 0x56, 0x55, 0x00,
	0x65, 0x30, 0x33, 0x66, 0x3c, 0x69, 0x6a, 0x3f, 0x3f, 0x6a, 0x69, 0x3c, 0x66, 0x33, 0x30, 0x65,
	0x66, 0x33, 0x30, 0x65, 0x3f, 0x6a, 0x69, 0x3c, 0x3c, 0x69, 0x6a, 0x3f, 0x65, 0x30, 0x33, 0x66,
	0x03, 0x56, 0x55, 0x00, 0x5a, 0x0f, 0x0c, 0x59, 0x59, 0x0c, 0x0f, 0x5a, 0x00, 0x55, 0x56, 0x03,
	0x69, 0x3c, 0x3f, 0x6a, 0x30, 0x65, 0x66, 0x33, 0x33, 0x66, 0x65, 0x30, 0x6a, 0x3f, 0x3c, 0x69,
	0x0c, 0x59, 0x5a, 0x0f, 0x55, 0x00, 0x03, 0x56, 0x56, 0x03, 0x00, 0x55, 0x0f, 0x5a, 0x59, 0x0c,
	0x0f, 0x5a, 0x59, 0x0c, 0x56, 0x03, 0x00, 0x55, 0x55, 0x00, 0x03, 0x56, 0x0c, 0x59, 0x5a, 0x0f,
	0x6a, 0x3f, 0x3c, 0x69, 0x33, 0x66, 0x65, 0x30, 0x30, 0x65, 0x66, 0x33, 0x69, 0x3c, 0x3f, 0x6a,
	0x6a, 0x3f, 0x3c, 0x69, 0x33, 0x66, 0x65, 0x30, 0x30, 0x65, 0x66, 0x33, 0x69, 0x3c, 0x3f, 0x6a,
	0x0f, 0x5a, 0x59, 0x0c, 0x56, 0x03, 0x00, 0x55, 0x55, 0x00, 0x03, 0x56, 0x0c, 0x59, 0x5a, 0x0f,
	0x0c, 0x59, 0x5a, 0x0f, 0x55, 0x00, 0x03, 0x56, 0x56, 0x03, 0x00, 0x55, 0x0f, 0x5a, 0x59, 0x0c,
	0x69, 0x3c, 0x3f, 0x6a, 0x30, 0x65, 0x66, 0x33, 0x33, 0x66, 0x65, 0x30, 0x6a, 0x3f, 0x3c, 0x69,
	0x03, 0x56, 0x55, 0x00, 0x5a, 0x0f, 0x0c, 0x59, 0x59, 0x0c, 0x0f, 0x5a, 0x00, 0x55, 0x56, 0x03,
	0x66, 0x33, 0x30, 0x65, 0x3f, 0x6a, 0x69, 0x3c, 0x3c, 0x69, 0x6a, 0x3f, 0x65, 0x30, 0x33, 0x66,
	0x65, 0x30, 0x33, 0x66, 0x3c, 0x69, 0x6a, 0x3f, 0x3f, 0x6a, 0x69, 0x3c, 0x66, 0x33, 0x30, 0x65,
	0x00, 0x55, 0x56, 0x03, 0x59, 0x0c, 0x0f, 0x5a, 0x5a, 0x0f, 0x0c, 0x59, 0x03, 0x56, 0x55, 0x00
};

static int rincon_ecc_calculate(struct nand_chip *chip, const u8 *dat,
				u8 *ecc_code)
{
	u8 idx, reg1, reg2, reg3, tmp1, tmp2;
	int i;

	(void)chip;
	reg1 = reg2 = reg3 = 0;
	for (i = 0; i < 256; i++) {
		idx = rincon_ecc_precalc[*dat++];
		reg1 ^= (idx & 0x3f);
		if (idx & 0x40) {
			reg3 ^= (u8)i;
			reg2 ^= ~((u8)i);
		}
	}

	tmp1  = (reg3 & 0x80) >> 0;
	tmp1 |= (reg2 & 0x80) >> 1;
	tmp1 |= (reg3 & 0x40) >> 1;
	tmp1 |= (reg2 & 0x40) >> 2;
	tmp1 |= (reg3 & 0x20) >> 2;
	tmp1 |= (reg2 & 0x20) >> 3;
	tmp1 |= (reg3 & 0x10) >> 3;
	tmp1 |= (reg2 & 0x10) >> 4;

	tmp2  = (reg3 & 0x08) << 4;
	tmp2 |= (reg2 & 0x08) << 3;
	tmp2 |= (reg3 & 0x04) << 3;
	tmp2 |= (reg2 & 0x04) << 2;
	tmp2 |= (reg3 & 0x02) << 2;
	tmp2 |= (reg2 & 0x02) << 1;
	tmp2 |= (reg3 & 0x01) << 1;
	tmp2 |= (reg2 & 0x01) << 0;

	ecc_code[0] = ~tmp1;
	ecc_code[1] = ~tmp2;
	ecc_code[2] = ((~reg1) << 2) | 0x03;
	return 0;
}

static int rincon_ecc_countbits(u32 byte)
{
	int res = 0;

	for (; byte; byte >>= 1)
		res += byte & 0x01;
	return res;
}

static int rincon_ecc_correct(struct nand_chip *chip, u8 *dat, u8 *read_ecc,
			      u8 *calc_ecc)
{
	u8 s0, s1, s2;

	(void)chip;
	s1 = calc_ecc[0] ^ read_ecc[0];
	s0 = calc_ecc[1] ^ read_ecc[1];
	s2 = calc_ecc[2] ^ read_ecc[2];
	if ((s0 | s1 | s2) == 0)
		return 0;

	if (((s0 ^ (s0 >> 1)) & 0x55) == 0x55 &&
	    ((s1 ^ (s1 >> 1)) & 0x55) == 0x55 &&
	    ((s2 ^ (s2 >> 1)) & 0x54) == 0x54) {
		u32 byteoffs, bitnum;

		byteoffs = (s1 << 0) & 0x80;
		byteoffs |= (s1 << 1) & 0x40;
		byteoffs |= (s1 << 2) & 0x20;
		byteoffs |= (s1 << 3) & 0x10;
		byteoffs |= (s0 >> 4) & 0x08;
		byteoffs |= (s0 >> 3) & 0x04;
		byteoffs |= (s0 >> 2) & 0x02;
		byteoffs |= (s0 >> 1) & 0x01;

		bitnum = (s2 >> 5) & 0x04;
		bitnum |= (s2 >> 4) & 0x02;
		bitnum |= (s2 >> 3) & 0x01;

		dat[byteoffs] ^= (1 << bitnum);
		return 1;
	}

	if (rincon_ecc_countbits(s0 | ((u32)s1 << 8) | ((u32)s2 << 16)) == 1)
		return 1;

	return -EBADMSG;
}

static int __init nand_rincon_init(void)
{
	struct nand_chip *chip;
	struct mtd_info *mtd;
	int ret;

	rincon = kzalloc(sizeof(*rincon), GFP_KERNEL);
	if (!rincon)
		return -ENOMEM;

	rincon->nand_io = ioremap(RINCON_NAND_PHYS, 1);
	rincon->sci = ioremap(RINCON_SCI_PHYS, 0x20);
	rincon->scif = ioremap(RINCON_SCIF_PHYS, 0x24);
	if (!rincon->nand_io || !rincon->sci || !rincon->scif) {
		ret = -ENOMEM;
		goto err_map;
	}

	chip = &rincon->chip;
	mtd = nand_to_mtd(chip);
	rincon->mtd = mtd;
	mtd->name = "nand_rincon";
	mtd->owner = THIS_MODULE;
	chip->legacy.IO_ADDR_R = rincon->nand_io;
	chip->legacy.IO_ADDR_W = rincon->nand_io;
	chip->legacy.cmd_ctrl = rincon_cmd_ctrl;
	chip->legacy.select_chip = rincon_select_chip;
	chip->legacy.chip_delay = RINCON_CHIPDELAY_US;
	chip->legacy.dev_ready = NULL;
	chip->ecc.engine_type = NAND_ECC_ENGINE_TYPE_SOFT;
	chip->ecc.algo = NAND_ECC_ALGO_HAMMING;
	chip->badblockpos = NAND_BBM_POS_SMALL;

	rincon_init_alecle(rincon);
	ret = nand_scan(chip, 1);
	if (ret) {
		pr_info("nand_rincon: no NAND detected (%d)\n", ret);
		goto err_map;
	}
	chip->ecc.calculate = rincon_ecc_calculate;
	chip->ecc.correct = rincon_ecc_correct;
	zp100_nand_id[0] = chip->id.data[0];
	zp100_nand_id[1] = chip->id.data[1];
	zp100_nand_id_valid = 1;
	pr_info("nand_rincon: NAND ID %02x:%02x\n",
		zp100_nand_id[0], zp100_nand_id[1]);
	if (mtd->size != 16 * 1024 * 1024 && mtd->size != 32 * 1024 * 1024) {
		pr_err("nand_rincon: unsupported NAND size %u\n", (u32)mtd->size);
		ret = -ENODEV;
		goto err_scan;
	}

	ret = rincon_scan_flash(rincon);
	if (ret) {
		pr_err("nand_rincon: partition scan failed (%d)\n", ret);
		if (!rincon->mtd_parts_live) {
			mtd_device_unregister(mtd);
			goto err_scan;
		}
		pr_info("nand_rincon: keeping MTD partitions for JFFS\n");
	} else {
		rincon_publish_mdp();
	}
	rincon_release_alecle(rincon);
	return 0;

err_scan:
	nand_cleanup(chip);
err_map:
	if (rincon->sci && rincon->scif)
		rincon_release_alecle(rincon);
	if (rincon->nand_io)
		iounmap(rincon->nand_io);
	if (rincon->sci)
		iounmap(rincon->sci);
	if (rincon->scif)
		iounmap(rincon->scif);
	kfree(rincon->badmap);
	kfree(rincon->root_pblocks);
	kfree(rincon);
	rincon = NULL;
	return ret;
}

static void __exit nand_rincon_exit(void)
{
	if (!rincon)
		return;
	rincon_unpublish_mdp();
	mtd_device_unregister(&rincon->root_mtd);
	mtd_device_unregister(rincon->mtd);
	nand_cleanup(&rincon->chip);
	iounmap(rincon->nand_io);
	iounmap(rincon->sci);
	iounmap(rincon->scif);
	kfree(rincon->badmap);
	kfree(rincon->root_pblocks);
	kfree(rincon);
}

module_init(nand_rincon_init);
module_exit(nand_rincon_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NAND driver for Sonos ZP100 Rincon");
MODULE_AUTHOR("Sonos ZP100 SendSpin, from GPL nand_rincon.c");
