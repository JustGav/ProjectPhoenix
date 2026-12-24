/*
 * zp100-ota.c — Sonos ZP100 ("Rincon", SH-4) A/B inactive-slot NAND OTA updater
 *
 * Implements verified GPL nand_rincon.c rules (flash-eng spec §9):
 *   1. check_partition(): 1st page of 1st good block (OOB[8..9]=0x19,0x74 + gen!=0)
 *      then jumps to LAST PAGE OF THE PARTITION (OOB[8..9]=0x74,0x19 + same gen).
 *   2. Both KERNEL & ROOT in a section must pass with identical gen.
 *      flash writes ROOT (+ its partition-last page) first, then KERNEL holding back
 *      KERNEL's partition-last page as the single atomic commit point after read-back
 *      SHA-256 verification of both ROOT and KERNEL.
 *   3. Plain int compare n[1] > n[0] (tie -> Section 0, NO wraparound).
 *      G_next = max(valid gens) + 1; REFUSE if max == 0xFFFF (exit 6).
 *   4. NEVER mark bad blocks (PTF_REL shifts chip-wide offsets). Skip existing bad
 *      blocks (OOB[5] != 0xFF), abort on erase/write error (exit 9), refuse if the
 *      last block of a target partition is bad (exit 8).
 *   5. Raw OOB mode (MTD_OPS_RAW on /dev/mtdN + --mock-nand file backend):
 *      ECC in OOB[0,1,2,3,6,7], BBM OOB[5]=0xFF, tags OOB[8..9], LE gen OOB[10..11],
 *      preserve OOB[4,12..15].
 *   6. Active slot detection via read-only OOB scan + /proc/cmdline / /proc/mounts
 *      cross-check (with --active-slot 0|1 for host mock testing).
 *   7. CLI: status | flash <bundle|-> | verify <slot> | commit | swap | rollback | reboot.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <mtd/mtd-abi.h>

#include "sha256.h"

/* Exit codes matching /www/cgi-bin/ota */
enum {
	RC_OK              = 0,
	RC_USAGE           = 2,
	RC_DETECT_MISMATCH = 3,
	RC_BUNDLE_INVALID  = 4,
	RC_TOO_LARGE       = 5,
	RC_GEN_LIMIT       = 6,
	RC_BACKUP_GATE     = 7,
	RC_BAD_BLOCK       = 8,
	RC_FLASH_IO        = 9,
	RC_VERIFY_FAIL     = 10,
	RC_LOCKED          = 11,
	RC_SLOT_INVALID    = 12
};

#define PAGE_SIZE         512
#define OOB_SIZE          16
#define PAGES_PER_BLOCK   32
#define BLOCK_SIZE        (PAGE_SIZE * PAGES_PER_BLOCK) /* 16384 */
#define MAX_BLOCKS        2048
#define MAX_PARTS         16
#define MAX_HDR_LEN       2048

#define TAG_CONT_0        0x19
#define TAG_CONT_1        0x74
#define TAG_END_0         0x74
#define TAG_END_1         0x19

#define PART_TYPE_KERNEL  16
#define PART_TYPE_ROOT    17

/* ---------- 256-byte Hamming ECC (standard 2.4/mainline soft ECC) ---------- */
static void hamming256_calc(const uint8_t *dat, uint8_t ecc[3])
{
	uint8_t rp0 = 0, rp1 = 0, rp2 = 0, rp3 = 0, rp4 = 0, rp5 = 0, rp6 = 0, rp7 = 0;
	uint8_t rp8 = 0, rp9 = 0, rp10 = 0, rp11 = 0, rp12 = 0, rp13 = 0, rp14 = 0, rp15 = 0;
	uint8_t cp0 = 0, cp1 = 0, cp2 = 0, cp3 = 0, cp4 = 0, cp5 = 0;

	for (int i = 0; i < 256; i++) {
		uint8_t b = dat[i];
		uint8_t p = b;
		p ^= p >> 4;
		p ^= p >> 2;
		p ^= p >> 1;
		p &= 1;
		if (p) {
			if (i & 0x01) rp1 ^= 1; else rp0 ^= 1;
			if (i & 0x02) rp3 ^= 1; else rp2 ^= 1;
			if (i & 0x04) rp5 ^= 1; else rp4 ^= 1;
			if (i & 0x08) rp7 ^= 1; else rp6 ^= 1;
			if (i & 0x10) rp9 ^= 1; else rp8 ^= 1;
			if (i & 0x20) rp11 ^= 1; else rp10 ^= 1;
			if (i & 0x40) rp13 ^= 1; else rp12 ^= 1;
			if (i & 0x80) rp15 ^= 1; else rp14 ^= 1;
		}
		cp0 ^= ((b & 0x55) ? __builtin_parity(b & 0x55) : 0);
		cp1 ^= ((b & 0xaa) ? __builtin_parity(b & 0xaa) : 0);
		cp2 ^= ((b & 0x33) ? __builtin_parity(b & 0x33) : 0);
		cp3 ^= ((b & 0xcc) ? __builtin_parity(b & 0xcc) : 0);
		cp4 ^= ((b & 0x0f) ? __builtin_parity(b & 0x0f) : 0);
		cp5 ^= ((b & 0xf0) ? __builtin_parity(b & 0xf0) : 0);
	}
	/* Stock 2.4 nand_ecc.c and Linux 6.6 default Hamming (sm_order=false):
	 * ecc[0] = inverted rp15..rp8, ecc[1] = inverted rp7..rp0,
	 * ecc[2] = inverted column parities in bits 7..2, bits 1..0 = 0x03.
	 */
	ecc[0] = (uint8_t)~((rp15 << 7) | (rp14 << 6) | (rp13 << 5) | (rp12 << 4) |
	                    (rp11 << 3) | (rp10 << 2) | (rp9 << 1) | rp8);
	ecc[1] = (uint8_t)~((rp7 << 7) | (rp6 << 6) | (rp5 << 5) | (rp4 << 4) |
	                    (rp3 << 3) | (rp2 << 2) | (rp1 << 1) | rp0);
	ecc[2] = (uint8_t)(((~((cp5 << 7) | (cp4 << 6) | (cp3 << 5) | (cp2 << 4) |
	                    (cp1 << 3) | (cp0 << 2))) & 0xfc) | 0x03);
}

static void fill_oob_ecc(const uint8_t page[PAGE_SIZE], uint8_t oob[OOB_SIZE], bool use_ecc)
{
	if (!use_ecc) {
		oob[0] = oob[1] = oob[2] = oob[3] = oob[6] = oob[7] = 0xFF;
		return;
	}
	uint8_t e0[3], e1[3];
	hamming256_calc(page, e0);
	hamming256_calc(page + 256, e1);
	/* Rincon nand_rincon_oobinfo ECC positions: OOB[0,1,2,3,6,7] */
	oob[0] = e0[0];
	oob[1] = e0[1];
	oob[2] = e0[2];
	oob[3] = e1[0];
	oob[6] = e1[1];
	oob[7] = e1[2];
}

/* ---------- Layout & Configuration ---------- */
typedef struct {
	int idx;
	char name[32];
	int type;
	int start_block;
	int nblocks;
} part_t;

typedef struct {
	char profile[64];
	int block_size;
	int page_size;
	int oob_size;
	int pages_per_block;
	int blocks_total;
	int ptf_rel;
	size_t kernel_slot_bytes;
	size_t root_slot_bytes;
	part_t parts[MAX_PARTS];
	int nparts;
	int sec_kernel[2]; /* index into parts[] */
	int sec_root[2];
} layout_t;

typedef struct {
	char mtd_device[128];
	char layout_conf[128];
	char profile[64];
	char lock_file[128];
	char progress_file[128];
	char golden_backup_sha256[80];
	size_t max_bundle_bytes;
	bool use_ecc;
} ota_conf_t;

typedef struct {
	int fd;
	bool is_mock;
	bool is_partitioned;
	int part_fds[MAX_PARTS];
	/* Partitioned MTD: where the kernel put each partition, in physical blocks.
	 * With PTF_REL a bad block inside a partition pushes everything after it one
	 * block further, so these differ from the layout's logical start_block. */
	int part_start[MAX_PARTS];
	int part_nblocks[MAX_PARTS];
	part_t parts[MAX_PARTS];
	int nparts;
	int blocks_total;
	uint8_t bad_map[MAX_BLOCKS]; /* 1 = bad, 0 = good */
} nand_dev_t;

static void trim_ws(char *s)
{
	char *p = s;
	while (*p && isspace((unsigned char)*p)) p++;
	if (p != s) memmove(s, p, strlen(p) + 1);
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
}

static void init_default_conf(ota_conf_t *c)
{
	memset(c, 0, sizeof(*c));
	snprintf(c->mtd_device, sizeof(c->mtd_device), "/dev/mtd0");
	snprintf(c->layout_conf, sizeof(c->layout_conf), "/etc/zp100-layout.conf");
	snprintf(c->profile, sizeof(c->profile), "stock_printed");
	snprintf(c->lock_file, sizeof(c->lock_file), "/var/run/zp100-ota.lock");
	snprintf(c->progress_file, sizeof(c->progress_file), "/var/run/zp100-ota.progress");
	c->max_bundle_bytes = 16777216;
	c->use_ecc = true;
}

static void load_ota_conf(const char *path, ota_conf_t *c)
{
	FILE *f = fopen(path, "r");
	if (!f) return;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char *hash = strchr(line, '#');
		if (hash) *hash = '\0';
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';
		char *k = line, *v = eq + 1;
		trim_ws(k); trim_ws(v);
		if (strcmp(k, "mtd_device") == 0) snprintf(c->mtd_device, sizeof(c->mtd_device), "%s", v);
		else if (strcmp(k, "layout_conf") == 0) snprintf(c->layout_conf, sizeof(c->layout_conf), "%s", v);
		else if (strcmp(k, "profile") == 0 && v[0]) snprintf(c->profile, sizeof(c->profile), "%.63s", v);
		else if (strcmp(k, "lock_file") == 0) snprintf(c->lock_file, sizeof(c->lock_file), "%s", v);
		else if (strcmp(k, "progress_file") == 0) snprintf(c->progress_file, sizeof(c->progress_file), "%s", v);
		else if (strcmp(k, "golden_backup_sha256") == 0) snprintf(c->golden_backup_sha256, sizeof(c->golden_backup_sha256), "%s", v);
		else if (strcmp(k, "max_bundle_bytes") == 0) c->max_bundle_bytes = (size_t)strtoull(v, NULL, 10);
		else if (strcmp(k, "ecc_mode") == 0) c->use_ecc = (strcmp(v, "none") != 0);
	}
	fclose(f);
}

static int load_layout(const char *path, const char *want_profile, layout_t *l)
{
	memset(l, 0, sizeof(*l));
	l->block_size = BLOCK_SIZE;
	l->page_size = PAGE_SIZE;
	l->oob_size = OOB_SIZE;
	l->pages_per_block = PAGES_PER_BLOCK;
	l->blocks_total = MAX_BLOCKS;
	l->ptf_rel = 1;
	l->sec_kernel[0] = l->sec_root[0] = -1;
	l->sec_kernel[1] = l->sec_root[1] = -1;

	const char *target = (want_profile && want_profile[0]) ? want_profile : "stock_printed";
	snprintf(l->profile, sizeof(l->profile), "%s", target);

	FILE *f = fopen(path, "r");
	if (!f) return -1;

	char section[64] = "";
	bool saw_target = false;
	char kind[32] = "nand";
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char *hash = strchr(line, '#');
		if (hash) *hash = '\0';
		trim_ws(line);
		if (line[0] == '\0') continue;

		if (line[0] == '[') {
			char *rb = strchr(line, ']');
			if (!rb) continue;
			*rb = '\0';
			char *sec = line + 1;
			trim_ws(sec);
			snprintf(section, sizeof(section), "%.63s", sec);
			if (strcmp(section, target) == 0) saw_target = true;
			continue;
		}

		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';
		char *k = line, *v = eq + 1;
		trim_ws(k); trim_ws(v);

		bool in_global = (strcmp(section, "global") == 0);
		bool in_target = (strcmp(section, target) == 0);
		if (!in_global && !in_target) continue;

		if (in_global) {
			if (strcmp(k, "block_size") == 0) l->block_size = atoi(v);
			else if (strcmp(k, "page_size") == 0) l->page_size = atoi(v);
			else if (strcmp(k, "oob_size") == 0) l->oob_size = atoi(v);
			else if (strcmp(k, "pages_per_block") == 0) l->pages_per_block = atoi(v);
			else if (strcmp(k, "blocks_total") == 0) l->blocks_total = atoi(v);
			else if (strcmp(k, "ptf_rel") == 0) l->ptf_rel = atoi(v);
		}
		if (in_target) {
			if (strcmp(k, "kind") == 0) snprintf(kind, sizeof(kind), "%.31s", v);
			else if (strcmp(k, "kernel_slot_bytes") == 0) l->kernel_slot_bytes = (size_t)strtoull(v, NULL, 0);
			else if (strcmp(k, "root_slot_bytes") == 0) l->root_slot_bytes = (size_t)strtoull(v, NULL, 0);
			else if (strcmp(k, "part") == 0 && l->nparts < MAX_PARTS) {
				part_t p;
				memset(&p, 0, sizeof(p));
				/* Canonical INI format: idx,name,type,start_block,nblocks */
				if (sscanf(v, "%d,%31[^,],%d,%d,%d", &p.idx, p.name, &p.type, &p.start_block, &p.nblocks) == 5) {
					trim_ws(p.name);
					l->parts[l->nparts++] = p;
				}
			} else if (strcmp(k, "section0") == 0) {
				int a = -1, b = -1;
				if (sscanf(v, "%d,%d", &a, &b) == 2) { l->sec_kernel[0] = a; l->sec_root[0] = b; }
			} else if (strcmp(k, "section1") == 0) {
				int a = -1, b = -1;
				if (sscanf(v, "%d,%d", &a, &b) == 2) { l->sec_kernel[1] = a; l->sec_root[1] = b; }
			}
		}
	}
	fclose(f);

	if (!saw_target || strcmp(kind, "nand") != 0 ||
	    l->page_size != PAGE_SIZE || l->oob_size != OOB_SIZE ||
	    l->pages_per_block != PAGES_PER_BLOCK || l->block_size != BLOCK_SIZE ||
	    l->blocks_total <= 0 || l->blocks_total > MAX_BLOCKS ||
	    l->sec_kernel[0] < 0 || l->sec_root[0] < 0 ||
	    l->sec_kernel[1] < 0 || l->sec_root[1] < 0) {
		return -1;
	}
	/* Resolve section part indices to array positions */
	for (int s = 0; s < 2; s++) {
		int ki = -1, ri = -1;
		for (int i = 0; i < l->nparts; i++) {
			if (l->parts[i].idx == l->sec_kernel[s]) ki = i;
			if (l->parts[i].idx == l->sec_root[s]) ri = i;
		}
		if (ki < 0 || ri < 0) return -1;
		l->sec_kernel[s] = ki;
		l->sec_root[s] = ri;
	}
	return 0;
}

/* ---------- NAND I/O (MTD_OPS_RAW + --mock-nand backend) ---------- */
static int nand_resolve_fd(const nand_dev_t *dev, int phys_block, uint64_t *rel_block_off)
{
	if (!dev->is_partitioned) {
		*rel_block_off = (uint64_t)phys_block * BLOCK_SIZE;
		return dev->fd;
	}
	for (int i = 0; i < dev->nparts; i++) {
		int start = dev->part_start[i];
		if (phys_block >= start && phys_block < start + dev->part_nblocks[i]) {
			if (dev->part_fds[i] < 0) return -1;
			*rel_block_off = (uint64_t)(phys_block - start) * BLOCK_SIZE;
			return dev->part_fds[i];
		}
	}
	return -1;
}

static void nand_close(nand_dev_t *dev)
{
	if (dev->fd >= 0) { close(dev->fd); dev->fd = -1; }
	for (int i = 0; i < MAX_PARTS; i++) {
		if (dev->part_fds[i] >= 0) { close(dev->part_fds[i]); dev->part_fds[i] = -1; }
	}
}

static int nand_open(nand_dev_t *dev, const char *path, bool is_mock, bool rw, const layout_t *layout)
{
	memset(dev, 0, sizeof(*dev));
	dev->fd = -1;
	for (int i = 0; i < MAX_PARTS; i++) dev->part_fds[i] = -1;
	dev->is_mock = is_mock;
	dev->blocks_total = layout->blocks_total;
	dev->nparts = layout->nparts;
	memcpy(dev->parts, layout->parts, sizeof(dev->parts));

	dev->fd = open(path, rw ? O_RDWR : O_RDONLY);
	if (dev->fd < 0) return -1;
	if (is_mock) {
		struct stat st;
		if (fstat(dev->fd, &st) < 0) { nand_close(dev); return -1; }
		off_t want = (off_t)layout->blocks_total * PAGES_PER_BLOCK * (PAGE_SIZE + OOB_SIZE);
		if (st.st_size < want) { nand_close(dev); return -1; }
		return 0;
	}

	/* Auto-detect partitioned MTD (e.g. nandsim parts=16,48,256,1389,48,256 -> /dev/mtd0..mtd5) */
	struct mtd_info_user mi;
	if (ioctl(dev->fd, MEMGETINFO, &mi) == 0 &&
	    mi.size < (uint32_t)layout->blocks_total * BLOCK_SIZE &&
	    strcmp(path, "/dev/mtd0") == 0) {
		dev->is_partitioned = true;
		const char *sysfs = getenv("ZP100_MTD_SYSFS");
		if (!sysfs || !*sysfs) sysfs = "/sys/class/mtd";
		for (int i = 0; i < layout->nparts; i++) {
			const part_t *p = &layout->parts[i];
			char pdev[32], opath[160];
			snprintf(pdev, sizeof(pdev), "/dev/mtd%d", p->idx);
			dev->part_fds[i] = open(pdev, rw ? O_RDWR : O_RDONLY);
			if (dev->part_fds[i] < 0) { nand_close(dev); return -1; }
			/* The kernel's own offset and size for this partition. */
			struct mtd_info_user pi;
			if (ioctl(dev->part_fds[i], MEMGETINFO, &pi) < 0 || pi.size % BLOCK_SIZE) {
				fprintf(stderr, "zp100-ota: cannot read the size of %s\n", pdev);
				nand_close(dev); errno = EIO; return -1;
			}
			snprintf(opath, sizeof(opath), "%s/mtd%d/offset", sysfs, p->idx);
			FILE *f = fopen(opath, "r");
			unsigned long long off = 0;
			int ok = f && fscanf(f, "%llu", &off) == 1;
			if (f) fclose(f);
			if (!ok || off % BLOCK_SIZE) {
				fprintf(stderr, "zp100-ota: cannot read the offset of %s (%s)\n", pdev, opath);
				nand_close(dev); errno = EIO; return -1;
			}
			dev->part_start[i] = (int)(off / BLOCK_SIZE);
			dev->part_nblocks[i] = (int)(pi.size / BLOCK_SIZE);
			/* A partition shorter than the layout says is the wrong table. */
			if (dev->part_nblocks[i] < p->nblocks ||
			    dev->part_start[i] + dev->part_nblocks[i] > layout->blocks_total) {
				fprintf(stderr, "zp100-ota: %s is blocks %d+%d, the layout wants %s %d+%d\n",
				        pdev, dev->part_start[i], dev->part_nblocks[i], p->name, p->start_block, p->nblocks);
				nand_close(dev); errno = EINVAL; return -1;
			}
		}
	}
	return 0;
}

static int nand_read_page_raw(const nand_dev_t *dev, int phys_block, int page_in_blk,
                              uint8_t data[PAGE_SIZE], uint8_t oob[OOB_SIZE])
{
	if (phys_block < 0 || phys_block >= dev->blocks_total ||
	    page_in_blk < 0 || page_in_blk >= PAGES_PER_BLOCK) return -1;

	if (dev->is_mock) {
		off_t page_idx = (off_t)phys_block * PAGES_PER_BLOCK + page_in_blk;
		off_t off = page_idx * (PAGE_SIZE + OOB_SIZE);
		uint8_t buf[PAGE_SIZE + OOB_SIZE];
		ssize_t r = pread(dev->fd, buf, sizeof(buf), off);
		if (r != (ssize_t)sizeof(buf)) return -1;
		if (data) memcpy(data, buf, PAGE_SIZE);
		if (oob)  memcpy(oob, buf + PAGE_SIZE, OOB_SIZE);
		return 0;
	}

	uint64_t blk_off = 0;
	int mfd = nand_resolve_fd(dev, phys_block, &blk_off);
	if (mfd < 0) return -1;
	uint64_t addr = blk_off + (uint64_t)page_in_blk * PAGE_SIZE;
#ifdef MEMREAD
	struct mtd_read_req req;
	memset(&req, 0, sizeof(req));
	req.start = addr;
	req.len = data ? PAGE_SIZE : 0;
	req.ooblen = oob ? OOB_SIZE : 0;
	req.usr_data = (uint64_t)(uintptr_t)data;
	req.usr_oob = (uint64_t)(uintptr_t)oob;
	req.mode = MTD_OPS_RAW;
	if (ioctl(mfd, MEMREAD, &req) == 0) return 0;
#endif
	/* Fallback for older kernels: switch to MTD_FILE_MODE_RAW + pread + MEMREADOOB */
	if (ioctl(mfd, MTDFILEMODE, (void *)(uintptr_t)MTD_FILE_MODE_RAW) < 0) return -1;
	if (data) {
		if (pread(mfd, data, PAGE_SIZE, (off_t)addr) != PAGE_SIZE) return -1;
	}
	if (oob) {
		struct mtd_oob_buf ob;
		ob.start = (uint32_t)addr;
		ob.length = OOB_SIZE;
		ob.ptr = oob;
		if (ioctl(mfd, MEMREADOOB, &ob) < 0) return -1;
	}
	return 0;
}

static int nand_write_page_raw(const nand_dev_t *dev, int phys_block, int page_in_blk,
                               const uint8_t data[PAGE_SIZE], const uint8_t oob[OOB_SIZE])
{
	if (phys_block < 0 || phys_block >= dev->blocks_total ||
	    page_in_blk < 0 || page_in_blk >= PAGES_PER_BLOCK) return -1;

	if (dev->is_mock) {
		off_t page_idx = (off_t)phys_block * PAGES_PER_BLOCK + page_in_blk;
		off_t off = page_idx * (PAGE_SIZE + OOB_SIZE);
		uint8_t buf[PAGE_SIZE + OOB_SIZE];
		memcpy(buf, data, PAGE_SIZE);
		memcpy(buf + PAGE_SIZE, oob, OOB_SIZE);
		ssize_t w = pwrite(dev->fd, buf, sizeof(buf), off);
		return (w == (ssize_t)sizeof(buf)) ? 0 : -1;
	}

	uint64_t blk_off = 0;
	int mfd = nand_resolve_fd(dev, phys_block, &blk_off);
	if (mfd < 0) return -1;
	struct mtd_write_req req;
	memset(&req, 0, sizeof(req));
	req.start = blk_off + (uint64_t)page_in_blk * PAGE_SIZE;
	req.len = PAGE_SIZE;
	req.ooblen = OOB_SIZE;
	req.usr_data = (uint64_t)(uintptr_t)data;
	req.usr_oob = (uint64_t)(uintptr_t)oob;
	req.mode = MTD_OPS_RAW;
	return (ioctl(mfd, MEMWRITE, &req) == 0) ? 0 : -1;
}

static int nand_erase_block(const nand_dev_t *dev, int phys_block)
{
	if (phys_block < 0 || phys_block >= dev->blocks_total) return -1;
	if (dev->bad_map[phys_block]) return -1; /* never erase a bad block */

	if (dev->is_mock) {
		uint8_t ff[PAGE_SIZE + OOB_SIZE];
		memset(ff, 0xFF, sizeof(ff));
		for (int p = 0; p < PAGES_PER_BLOCK; p++) {
			off_t page_idx = (off_t)phys_block * PAGES_PER_BLOCK + p;
			off_t off = page_idx * (PAGE_SIZE + OOB_SIZE);
			if (pwrite(dev->fd, ff, sizeof(ff), off) != (ssize_t)sizeof(ff)) return -1;
		}
		return 0;
	}

	uint64_t blk_off = 0;
	int mfd = nand_resolve_fd(dev, phys_block, &blk_off);
	if (mfd < 0) return -1;
	struct erase_info_user ei;
	ei.start = (uint32_t)blk_off;
	ei.length = BLOCK_SIZE;
	return (ioctl(mfd, MEMERASE, &ei) == 0) ? 0 : -1;
}

/* Scan chip-wide bad blocks (read-only; NEVER calls MEMSETBADBLOCK) */
static int nand_scan_bad_blocks(nand_dev_t *dev)
{
	uint8_t oob0[OOB_SIZE], oob1[OOB_SIZE];
	for (int b = 0; b < dev->blocks_total; b++) {
		bool bad = false;
		if (!dev->is_mock) {
			uint64_t blk_off = 0;
			int mfd = nand_resolve_fd(dev, b, &blk_off);
			if (mfd < 0) {
				/* Unmapped tail block beyond layout partitions (e.g. nandsim mtd6) */
				if (dev->is_partitioned) { dev->bad_map[b] = 0; continue; }
				return -1;
			}
			loff_t off = (loff_t)blk_off;
			int r = ioctl(mfd, MEMGETBADBLOCK, &off);
			if (r < 0) return -1;
			if (r > 0) bad = true;
		}
		if (!bad) {
			if (nand_read_page_raw(dev, b, 0, NULL, oob0) < 0) return -1;
			if (nand_read_page_raw(dev, b, 1, NULL, oob1) < 0) return -1;
			if (oob0[5] != 0xFF || oob1[5] != 0xFF) bad = true;
		}
		dev->bad_map[b] = bad ? 1 : 0;
	}
	return 0;
}

/* ---------- Rincon PTF_REL mapping & check_partition() ---------- */
/* Maps logical block -> physical block skipping chip-wide bad blocks */
static int rincon_ltop(const nand_dev_t *dev, const layout_t *l, int lblock)
{
	if (!l->ptf_rel) return (lblock < dev->blocks_total) ? lblock : -1;
	int good_seen = 0;
	for (int p = 0; p < dev->blocks_total; p++) {
		if (dev->bad_map[p]) continue;
		if (good_seen == lblock) return p;
		good_seen++;
	}
	return -1;
}

typedef struct {
	int start_phys;
	int end_phys;    /* inclusive last physical block of partition */
	int good_blocks;
	int bad_blocks;
	bool last_block_bad;
	bool valid;
	uint16_t gen;
	uint16_t first_tag;
	uint16_t last_tag;
	bool pending_uncommitted; /* first page valid, last page erased (0xFFFF) */
} part_eval_t;

static int eval_partition(const nand_dev_t *dev, const layout_t *l, const part_t *p, part_eval_t *out)
{
	memset(out, 0, sizeof(*out));
	int start_p = rincon_ltop(dev, l, p->start_block);
	int end_p;
	if (l->ptf_rel) {
		/* PTF_REL nblocks counts good blocks. A bad block inside the
		 * partition shifts the last physical block past start+nblocks-1.
		 */
		end_p = rincon_ltop(dev, l, p->start_block + p->nblocks - 1);
		if (start_p < 0 || end_p < 0) return -1;
	} else {
		start_p = p->start_block;
		end_p = p->start_block + p->nblocks - 1;
		if (end_p >= dev->blocks_total) return -1;
	}
	out->start_phys = start_p;
	out->end_phys = end_p;
	out->last_block_bad = (dev->bad_map[end_p] != 0);

	int first_good = -1;
	for (int b = start_p; b <= end_p; b++) {
		if (dev->bad_map[b]) {
			out->bad_blocks++;
		} else {
			if (first_good < 0) first_good = b;
			out->good_blocks++;
		}
	}
	if (first_good < 0) return 0;

	/* Rule 1 (nand_rincon.c check_partition L493-534):
	 * Read 1st page of 1st good block, then jump to LAST PAGE OF THE PARTITION. */
	uint8_t oob_first[OOB_SIZE], oob_last[OOB_SIZE];
	if (nand_read_page_raw(dev, first_good, 0, NULL, oob_first) < 0) return -1;
	if (nand_read_page_raw(dev, end_p, PAGES_PER_BLOCK - 1, NULL, oob_last) < 0) return -1;

	out->first_tag = (uint16_t)((oob_first[8] << 8) | oob_first[9]);
	out->last_tag  = (uint16_t)((oob_last[8] << 8) | oob_last[9]);
	uint16_t g_first = (uint16_t)(oob_first[10] | (oob_first[11] << 8));
	uint16_t g_last  = (uint16_t)(oob_last[10] | (oob_last[11] << 8));

	bool first_is_cont = (oob_first[8] == TAG_CONT_0 && oob_first[9] == TAG_CONT_1);
	bool first_is_end  = (oob_first[8] == TAG_END_0  && oob_first[9] == TAG_END_1);
	bool last_is_end   = (oob_last[8] == TAG_END_0   && oob_last[9] == TAG_END_1);
	bool last_erased   = (oob_last[8] == 0xFF && oob_last[9] == 0xFF && g_last == 0xFFFF);

	if ((first_is_cont || first_is_end) && g_first != 0) {
		if (first_is_end && first_good == end_p) {
			out->valid = true;
			out->gen = g_first;
		} else if (last_is_end && g_last == g_first && !out->last_block_bad) {
			out->valid = true;
			out->gen = g_first;
		} else if (last_erased) {
			out->pending_uncommitted = true;
			out->gen = g_first;
		}
	}
	return 0;
}

typedef struct {
	part_eval_t kernel[2];
	part_eval_t root[2];
	bool sec_valid[2];
	uint16_t sec_gen[2]; /* 0 if invalid */
	int selected;        /* 0 or 1, -1 if none */
	int active;          /* detected running section */
	int inactive;        /* 1 - active */
	bool pending_commit;
	uint16_t pending_gen;
} scan_state_t;

static int detect_mounted_section(void)
{
	/* The kernel's own record of the section it booted and took its rootfs from
	 * (nand_rincon, linux patch 0029). */
	FILE *f = fopen(getenv("ZP100_BOOT_SECTION_FILE") ? getenv("ZP100_BOOT_SECTION_FILE")
	                                                  : "/sys/firmware/zp100/boot_section", "r");
	if (f) {
		int v = -1;
		if (fscanf(f, "%d", &v) != 1) v = -1;
		fclose(f);
		if (v == 0 || v == 1) return v;
	}
	/* Older kernels: /proc/cmdline zp100.section=0|1 or root=/dev/mtdblock2|5 */
	f = fopen("/proc/cmdline", "r");
	if (!f) return -1;
	char buf[1024];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';

	char *p = strstr(buf, "zp100.section=");
	if (p) {
		int v = atoi(p + 14);
		if (v == 0 || v == 1) return v;
	}
	if (strstr(buf, "mtdblock2")) return 0;
	if (strstr(buf, "mtdblock5")) return 1;
	return -1;
}

static int scan_chip(nand_dev_t *dev, const layout_t *l, int active_override, scan_state_t *st)
{
	memset(st, 0, sizeof(*st));
	if (nand_scan_bad_blocks(dev) < 0) return RC_FLASH_IO;

	for (int s = 0; s < 2; s++) {
		if (eval_partition(dev, l, &l->parts[l->sec_kernel[s]], &st->kernel[s]) < 0) return RC_FLASH_IO;
		if (eval_partition(dev, l, &l->parts[l->sec_root[s]], &st->root[s]) < 0) return RC_FLASH_IO;

		/* Rule 2: Both KERNEL & ROOT must pass with IDENTICAL generation */
		if (st->kernel[s].valid && st->root[s].valid &&
		    st->kernel[s].gen == st->root[s].gen && st->kernel[s].gen != 0) {
			st->sec_valid[s] = true;
			st->sec_gen[s] = st->kernel[s].gen;
		} else {
			st->sec_valid[s] = false;
			st->sec_gen[s] = 0;
		}
	}

	/* Rule 3: Plain int compare n[1] > n[0] (tie -> Section 0, NO wraparound) */
	int n0 = st->sec_valid[0] ? (int)st->sec_gen[0] : 0;
	int n1 = st->sec_valid[1] ? (int)st->sec_gen[1] : 0;
	if (n1 > n0) st->selected = 1;
	else if (n0 > 0) st->selected = 0;
	else st->selected = -1;

	if (active_override == 0 || active_override == 1) {
		st->active = active_override;
	} else {
		int mounted = detect_mounted_section();
		if (st->selected < 0) { st->active = -1; st->inactive = -1; return RC_DETECT_MISMATCH; }
		/* The kernel's own record (sysfs) is authoritative. It differs from the
		 * selected section only after a commit or rollback this boot: the other
		 * section now wins at the next reboot (reboot_pending in status). */
		st->active = (mounted >= 0) ? mounted : st->selected;
	}
	st->inactive = 1 - st->active;

	/* Check if inactive section has a pending --no-commit flash */
	int inact = st->inactive;
	if (st->root[inact].valid && st->kernel[inact].pending_uncommitted &&
	    st->root[inact].gen == st->kernel[inact].gen) {
		st->pending_commit = true;
		st->pending_gen = st->root[inact].gen;
	}
	return RC_OK;
}

static int compute_g_next(const scan_state_t *st, uint16_t *g_next_out)
{
	uint32_t gmax = 0;
	if (st->sec_valid[0] && st->sec_gen[0] > gmax) gmax = st->sec_gen[0];
	if (st->sec_valid[1] && st->sec_gen[1] > gmax) gmax = st->sec_gen[1];
	if (st->pending_commit && st->pending_gen > gmax) gmax = st->pending_gen;
	/* Rule 3: REFUSE at 0xFFFF (no wraparound) */
	if (gmax >= 0xFFFFu) return RC_GEN_LIMIT;
	*g_next_out = (uint16_t)(gmax + 1u);
	return RC_OK;
}

/* ---------- Helper: write progress file ---------- */
static void write_progress(const ota_conf_t *conf, const char *msg)
{
	if (!conf->progress_file[0]) return;
	FILE *f = fopen(conf->progress_file, "w");
	if (!f) return;
	fprintf(f, "%s\n", msg);
	fclose(f);
}

/* ---------- Collect ordered good physical blocks for a partition ---------- */
static int collect_part_blocks(const nand_dev_t *dev, const part_eval_t *pe,
                               int *blocks_out, int max_out)
{
	int n = 0;
	for (int b = pe->start_phys; b <= pe->end_phys; b++) {
		if (dev->bad_map[b]) continue;
		if (n >= max_out) return -1;
		blocks_out[n++] = b;
	}
	return n;
}

static int read_exact(FILE *f, uint8_t *buf, size_t n)
{
	size_t got = 0;
	while (got < n) {
		size_t r = fread(buf + got, 1, n - got, f);
		if (r == 0) return -1;
		got += r;
	}
	return 0;
}

/* ---------- Bundle header parsing ---------- */
typedef struct {
	int format;
	char hw[64];
	char layout[64];
	char version[64];
	size_t root_len;
	char root_sha256[65];
	size_t kernel_len;
	char kernel_sha256[65];
} bundle_hdr_t;

static int parse_bundle_header(FILE *f, bundle_hdr_t *h)
{
	memset(h, 0, sizeof(*h));
	uint8_t prefix[12];
	if (read_exact(f, prefix, 12) < 0) return -1;
	if (memcmp(prefix, "ZP100OTA", 8) != 0) return -1;
	uint32_t hdr_len = (uint32_t)prefix[8] | ((uint32_t)prefix[9] << 8) |
	                   ((uint32_t)prefix[10] << 16) | ((uint32_t)prefix[11] << 24);
	if (hdr_len == 0 || hdr_len > MAX_HDR_LEN) return -1;

	char hbuf[MAX_HDR_LEN + 1];
	if (read_exact(f, (uint8_t *)hbuf, hdr_len) < 0) return -1;
	hbuf[hdr_len] = '\0';

	char *save = NULL;
	for (char *ln = strtok_r(hbuf, "\r\n", &save); ln; ln = strtok_r(NULL, "\r\n", &save)) {
		char *eq = strchr(ln, '=');
		if (!eq) continue;
		*eq = '\0';
		char *k = ln, *v = eq + 1;
		trim_ws(k); trim_ws(v);
		if (strcmp(k, "format") == 0) h->format = atoi(v);
		else if (strcmp(k, "hw") == 0) snprintf(h->hw, sizeof(h->hw), "%s", v);
		else if (strcmp(k, "layout") == 0) snprintf(h->layout, sizeof(h->layout), "%s", v);
		else if (strcmp(k, "version") == 0) snprintf(h->version, sizeof(h->version), "%s", v);
		else if (strcmp(k, "root_len") == 0) h->root_len = (size_t)strtoull(v, NULL, 10);
		else if (strcmp(k, "root_sha256") == 0) snprintf(h->root_sha256, sizeof(h->root_sha256), "%s", v);
		else if (strcmp(k, "kernel_len") == 0) h->kernel_len = (size_t)strtoull(v, NULL, 10);
		else if (strcmp(k, "kernel_sha256") == 0) snprintf(h->kernel_sha256, sizeof(h->kernel_sha256), "%s", v);
	}

	if (h->format != 1 || strcmp(h->hw, "rincon-zp100") != 0 ||
	    h->root_len == 0 || h->kernel_len == 0 ||
	    strlen(h->root_sha256) != 64 || strlen(h->kernel_sha256) != 64) {
		return -1;
	}
	return 0;
}

/* ---------- Pre-erase bundle verification & failure scrub ---------- */
static int verify_stream_sha256(FILE *in, FILE *copy_out, size_t len, const char *want_sha256)
{
	sha256_ctx_t sha;
	sha256_init(&sha);
	uint8_t buf[4096];
	size_t remaining = len;

	while (remaining > 0) {
		size_t chunk = (remaining < sizeof(buf)) ? remaining : sizeof(buf);
		if (read_exact(in, buf, chunk) < 0) return RC_BUNDLE_INVALID;
		sha256_update(&sha, buf, chunk);
		if (copy_out) {
			if (fwrite(buf, 1, chunk, copy_out) != chunk) return RC_FLASH_IO;
		}
		remaining -= chunk;
	}

	uint8_t digest[32];
	char hex[65];
	sha256_final(&sha, digest);
	sha256_hex(digest, hex);
	if (strcasecmp(hex, want_sha256) != 0) return RC_BUNDLE_INVALID;
	return RC_OK;
}

static int prepare_verified_bundle(FILE *in, const bundle_hdr_t *hdr,
                                   FILE **verified_out, bool *owns_verified, bool *preverified)
{
	*verified_out = in;
	*owns_verified = false;
	*preverified = false;

	/* Case 1: Seekable regular file (including shell stdin redirection '< file').
	 * Verify both payload SHA-256s in place and rewind before erasing any NAND. */
	struct stat st_in;
	if (fstat(fileno(in), &st_in) == 0 && S_ISREG(st_in.st_mode)) {
		off_t payload_start = ftello(in);
		if (payload_start >= 0) {
			int rc = verify_stream_sha256(in, NULL, hdr->root_len, hdr->root_sha256);
			if (rc != RC_OK) return rc;
			rc = verify_stream_sha256(in, NULL, hdr->kernel_len, hdr->kernel_sha256);
			if (rc != RC_OK) return rc;
			if (fseeko(in, payload_start, SEEK_SET) != 0) return RC_BUNDLE_INVALID;
			*preverified = true;
			return RC_OK;
		}
	}

	/* Case 2: Non-seekable stream (pipe/FIFO). Stage to an unlinked temp file if
	 * TMPDIR (/tmp) has room for payload + 512 KiB headroom, verifying both SHA-256s
	 * before any NAND block is erased. Otherwise fall back to direct streaming + scrub. */
	const char *tmpdir = getenv("TMPDIR");
	if (!tmpdir || !tmpdir[0]) tmpdir = "/tmp";
	struct statvfs sv;
	uint64_t need = (uint64_t)hdr->root_len + (uint64_t)hdr->kernel_len;
	if (statvfs(tmpdir, &sv) == 0 &&
	    (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize >= need + (512ULL * 1024ULL)) {
		char tmpl[512];
		int n = snprintf(tmpl, sizeof(tmpl), "%s/zp100-ota-stage.XXXXXX", tmpdir);
		if (n > 0 && (size_t)n < sizeof(tmpl)) {
			int fd = mkstemp(tmpl);
			if (fd >= 0) {
				unlink(tmpl);
				FILE *tf = fdopen(fd, "w+b");
				if (!tf) {
					close(fd);
				} else {
					int rc = verify_stream_sha256(in, tf, hdr->root_len, hdr->root_sha256);
					if (rc == RC_OK)
						rc = verify_stream_sha256(in, tf, hdr->kernel_len, hdr->kernel_sha256);
					if (rc != RC_OK) {
						fclose(tf);
						return rc;
					}
					if (fflush(tf) != 0 || fseeko(tf, 0, SEEK_SET) != 0) {
						fclose(tf);
						return RC_FLASH_IO;
					}
					*verified_out = tf;
					*owns_verified = true;
					*preverified = true;
					return RC_OK;
				}
			}
		}
	}

	return RC_OK;
}

/* Scrub inactive slot after any post-erase failure so no partial/pending image
 * remains to shift G_next or be committed/booted. Active slot is never touched. */
static void scrub_inactive_slot(const nand_dev_t *dev, const part_eval_t *rpe, const part_eval_t *kpe)
{
	int blocks[MAX_BLOCKS];
	int nk = collect_part_blocks(dev, kpe, blocks, MAX_BLOCKS);
	for (int i = 0; i < nk; i++) (void)nand_erase_block(dev, blocks[i]);
	int nr = collect_part_blocks(dev, rpe, blocks, MAX_BLOCKS);
	for (int i = 0; i < nr; i++) (void)nand_erase_block(dev, blocks[i]);
	if (dev->fd >= 0) fsync(dev->fd);
}

/* Page sequence number, OOB[12..15] little-endian. Rincon's nand_load compares it with
 * its running page count: data pages count up from 0 (padding after the payload
 * included) and the partition-last (end) page repeats the count of pages before it.
 * Without it Rincon prints "unexpected sequence number" and refuses the section
 * (seen with the real boot ROM in QEMU, 2026-12-23; install0 writes the same). */
static void put_seq(uint8_t oob[OOB_SIZE], uint32_t seq)
{
	oob[12] = (uint8_t)(seq & 0xFF);
	oob[13] = (uint8_t)((seq >> 8) & 0xFF);
	oob[14] = (uint8_t)((seq >> 16) & 0xFF);
	oob[15] = (uint8_t)((seq >> 24) & 0xFF);
}

/* ---------- Stream-write one partition (optionally holding back last page) ---------- */
static int stream_write_partition(const nand_dev_t *dev, const part_eval_t *pe,
                                  FILE *in, size_t payload_len, const char *want_sha256,
                                  uint16_t gen, bool use_ecc, bool write_last_page)
{
	int blocks[MAX_BLOCKS];
	int nblk = collect_part_blocks(dev, pe, blocks, MAX_BLOCKS);
	if (nblk <= 0) return RC_BAD_BLOCK;

	size_t total_pages = (size_t)nblk * PAGES_PER_BLOCK;
	size_t max_payload = (total_pages - 1) * PAGE_SIZE; /* reserve last page for end tag */
	if (payload_len > max_payload) return RC_TOO_LARGE;

	sha256_ctx_t sha;
	sha256_init(&sha);
	size_t remaining = payload_len;

	uint8_t page[PAGE_SIZE];
	uint8_t oob[OOB_SIZE];
	uint32_t seq = 0;

	for (int bi = 0; bi < nblk; bi++) {
		int pb = blocks[bi];
		for (int pi = 0; pi < PAGES_PER_BLOCK; pi++) {
			bool is_last_page = (bi == nblk - 1 && pi == PAGES_PER_BLOCK - 1);
			if (is_last_page) {
				/* Verify streaming SHA-256 before writing end page */
				uint8_t digest[32];
				char hex[65];
				sha256_final(&sha, digest);
				sha256_hex(digest, hex);
				if (strcasecmp(hex, want_sha256) != 0) return RC_BUNDLE_INVALID;

				if (!write_last_page) return RC_OK; /* hold back commit page */

				memset(page, 0xFF, PAGE_SIZE);
				memset(oob, 0xFF, OOB_SIZE);
				oob[5] = 0xFF;
				oob[8] = TAG_END_0;
				oob[9] = TAG_END_1;
				oob[10] = (uint8_t)(gen & 0xFF);
				oob[11] = (uint8_t)((gen >> 8) & 0xFF);
				put_seq(oob, seq);
				fill_oob_ecc(page, oob, use_ecc);
				if (nand_write_page_raw(dev, pb, pi, page, oob) < 0) return RC_FLASH_IO;
				return RC_OK;
			}

			memset(page, 0xFF, PAGE_SIZE);
			if (remaining > 0) {
				size_t chunk = (remaining < PAGE_SIZE) ? remaining : PAGE_SIZE;
				if (read_exact(in, page, chunk) < 0) return RC_BUNDLE_INVALID;
				sha256_update(&sha, page, chunk);
				remaining -= chunk;
			}
			memset(oob, 0xFF, OOB_SIZE);
			oob[5] = 0xFF;
			oob[8] = TAG_CONT_0;
			oob[9] = TAG_CONT_1;
			oob[10] = (uint8_t)(gen & 0xFF);
			oob[11] = (uint8_t)((gen >> 8) & 0xFF);
			put_seq(oob, seq++);
			fill_oob_ecc(page, oob, use_ecc);
			if (nand_write_page_raw(dev, pb, pi, page, oob) < 0) return RC_FLASH_IO;
		}
	}
	return RC_OK;
}

/* ---------- Read-back verify partition payload SHA-256 & OOB tags/gen ---------- */
static int verify_partition_readback(const nand_dev_t *dev, const part_eval_t *pe,
                                     size_t payload_len, const char *want_sha256,
                                     uint16_t want_gen, bool expect_last_page)
{
	int blocks[MAX_BLOCKS];
	int nblk = collect_part_blocks(dev, pe, blocks, MAX_BLOCKS);
	if (nblk <= 0) return RC_VERIFY_FAIL;

	sha256_ctx_t sha;
	sha256_init(&sha);
	size_t remaining = payload_len;
	uint8_t page[PAGE_SIZE], oob[OOB_SIZE];

	for (int bi = 0; bi < nblk; bi++) {
		int pb = blocks[bi];
		for (int pi = 0; pi < PAGES_PER_BLOCK; pi++) {
			bool is_last = (bi == nblk - 1 && pi == PAGES_PER_BLOCK - 1);
			if (nand_read_page_raw(dev, pb, pi, page, oob) < 0) return RC_FLASH_IO;
			if (oob[5] != 0xFF) return RC_VERIFY_FAIL;

			uint16_t g = (uint16_t)(oob[10] | (oob[11] << 8));
			if (is_last) {
				if (expect_last_page) {
					if (oob[8] != TAG_END_0 || oob[9] != TAG_END_1 || g != want_gen)
						return RC_VERIFY_FAIL;
				} else {
					if (oob[8] != 0xFF || oob[9] != 0xFF || g != 0xFFFF)
						return RC_VERIFY_FAIL;
				}
			} else {
				if (oob[8] != TAG_CONT_0 || oob[9] != TAG_CONT_1 || g != want_gen)
					return RC_VERIFY_FAIL;
				if (remaining > 0) {
					size_t chunk = (remaining < PAGE_SIZE) ? remaining : PAGE_SIZE;
					sha256_update(&sha, page, chunk);
					remaining -= chunk;
				}
			}
		}
	}

	if (want_sha256) {
		uint8_t digest[32];
		char hex[65];
		sha256_final(&sha, digest);
		sha256_hex(digest, hex);
		if (strcasecmp(hex, want_sha256) != 0) return RC_VERIFY_FAIL;
	}
	return RC_OK;
}

/* ---------- Atomic commit: write KERNEL partition-last page & read-back verify ---------- */
static int write_commit_page(const nand_dev_t *dev, const part_eval_t *kpe,
                             uint16_t gen, bool use_ecc)
{
	uint8_t page[PAGE_SIZE], oob[OOB_SIZE], rb_page[PAGE_SIZE], rb_oob[OOB_SIZE];
	memset(page, 0xFF, PAGE_SIZE);
	memset(oob, 0xFF, OOB_SIZE);
	oob[5] = 0xFF;
	oob[8] = TAG_END_0;
	oob[9] = TAG_END_1;
	oob[10] = (uint8_t)(gen & 0xFF);
	oob[11] = (uint8_t)((gen >> 8) & 0xFF);
	/* The end page follows every other page of the partition's good blocks. */
	put_seq(oob, (uint32_t)kpe->good_blocks * PAGES_PER_BLOCK - 1u);
	fill_oob_ecc(page, oob, use_ecc);

	if (nand_write_page_raw(dev, kpe->end_phys, PAGES_PER_BLOCK - 1, page, oob) < 0)
		return RC_FLASH_IO;
	if (nand_read_page_raw(dev, kpe->end_phys, PAGES_PER_BLOCK - 1, rb_page, rb_oob) < 0)
		return RC_FLASH_IO;
	if (memcmp(rb_oob, oob, OOB_SIZE) != 0 || memcmp(rb_page, page, PAGE_SIZE) != 0)
		return RC_VERIFY_FAIL;
	return RC_OK;
}

/* ---------- Copy-rewrite partition in place with new generation (swap/rollback) ---------- */
static int restamp_partition(const nand_dev_t *dev, const part_eval_t *pe,
                             uint16_t new_gen, bool write_last_page,
                             uint8_t saved_last_data[PAGE_SIZE], uint8_t saved_last_oob[OOB_SIZE])
{
	int blocks[MAX_BLOCKS];
	int nblk = collect_part_blocks(dev, pe, blocks, MAX_BLOCKS);
	if (nblk <= 0) return RC_BAD_BLOCK;

	static uint8_t blk_data[PAGES_PER_BLOCK][PAGE_SIZE];
	static uint8_t blk_oob[PAGES_PER_BLOCK][OOB_SIZE];

	for (int bi = 0; bi < nblk; bi++) {
		int pb = blocks[bi];
		for (int pi = 0; pi < PAGES_PER_BLOCK; pi++) {
			if (nand_read_page_raw(dev, pb, pi, blk_data[pi], blk_oob[pi]) < 0)
				return RC_FLASH_IO;
			/* Preserve data, ECC, OOB[4,12..15]; update only LE gen in OOB[10..11] */
			blk_oob[pi][5] = 0xFF;
			blk_oob[pi][10] = (uint8_t)(new_gen & 0xFF);
			blk_oob[pi][11] = (uint8_t)((new_gen >> 8) & 0xFF);
		}
		if (nand_erase_block(dev, pb) < 0) return RC_FLASH_IO;

		for (int pi = 0; pi < PAGES_PER_BLOCK; pi++) {
			bool is_last = (bi == nblk - 1 && pi == PAGES_PER_BLOCK - 1);
			if (is_last && !write_last_page) {
				if (saved_last_data) memcpy(saved_last_data, blk_data[pi], PAGE_SIZE);
				if (saved_last_oob)  memcpy(saved_last_oob, blk_oob[pi], OOB_SIZE);
				continue; /* hold back commit page */
			}
			if (nand_write_page_raw(dev, pb, pi, blk_data[pi], blk_oob[pi]) < 0)
				return RC_FLASH_IO;
		}
	}
	return RC_OK;
}

/* ---------- JSON / Text status output ---------- */
static void print_status(const layout_t *l, const scan_state_t *st, bool json)
{
	uint16_t g_next = 0;
	bool can_next = (compute_g_next(st, &g_next) == RC_OK);

	if (json) {
		printf("{\"profile\":\"%s\",\"active\":%d,\"inactive\":%d,\"selected\":%d,"
		       "\"reboot_pending\":%s,"
		       "\"g_next\":%u,\"gen_limit_reached\":%s,\"pending_commit\":%s,"
		       "\"sections\":[",
		       l->profile, st->active, st->inactive, st->selected,
		       (st->selected >= 0 && st->selected != st->active) ? "true" : "false",
		       (unsigned)g_next, can_next ? "false" : "true",
		       st->pending_commit ? "true" : "false");
		for (int s = 0; s < 2; s++) {
			printf("%s{\"id\":%d,\"valid\":%s,\"gen\":%u,"
			       "\"kernel\":{\"valid\":%s,\"gen\":%u,\"good_blocks\":%d,\"bad_blocks\":%d,\"last_block_bad\":%s,\"first_tag\":\"0x%04x\",\"last_tag\":\"0x%04x\"},"
			       "\"root\":{\"valid\":%s,\"gen\":%u,\"good_blocks\":%d,\"bad_blocks\":%d,\"last_block_bad\":%s,\"first_tag\":\"0x%04x\",\"last_tag\":\"0x%04x\"}}",
			       s ? "," : "", s,
			       st->sec_valid[s] ? "true" : "false", (unsigned)st->sec_gen[s],
			       st->kernel[s].valid ? "true" : "false", (unsigned)st->kernel[s].gen,
			       st->kernel[s].good_blocks, st->kernel[s].bad_blocks,
			       st->kernel[s].last_block_bad ? "true" : "false",
			       (unsigned)st->kernel[s].first_tag, (unsigned)st->kernel[s].last_tag,
			       st->root[s].valid ? "true" : "false", (unsigned)st->root[s].gen,
			       st->root[s].good_blocks, st->root[s].bad_blocks,
			       st->root[s].last_block_bad ? "true" : "false",
			       (unsigned)st->root[s].first_tag, (unsigned)st->root[s].last_tag);
		}
		printf("]}\n");
	} else {
		printf("profile=%s active=%d inactive=%d selected=%d g_next=%u pending_commit=%d\n",
		       l->profile, st->active, st->inactive, st->selected,
		       (unsigned)g_next, st->pending_commit ? 1 : 0);
		for (int s = 0; s < 2; s++) {
			printf("section %d: valid=%d gen=%u kernel(valid=%d,gen=%u,good=%d,bad=%d) root(valid=%d,gen=%u,good=%d,bad=%d)\n",
			       s, st->sec_valid[s] ? 1 : 0, (unsigned)st->sec_gen[s],
			       st->kernel[s].valid ? 1 : 0, (unsigned)st->kernel[s].gen,
			       st->kernel[s].good_blocks, st->kernel[s].bad_blocks,
			       st->root[s].valid ? 1 : 0, (unsigned)st->root[s].gen,
			       st->root[s].good_blocks, st->root[s].bad_blocks);
		}
	}
}

/* ---------- Main ---------- */
static void usage(void)
{
	fprintf(stderr,
	        "Usage: zp100-ota [options] <cmd> [args]\n"
	        "Options:\n"
	        "  --json                 JSON output\n"
	        "  --conf FILE            OTA config (default /etc/zp100-ota.conf)\n"
	        "  --layout FILE          Layout config (default /etc/zp100-layout.conf)\n"
	        "  --profile NAME         Layout profile in INI (default stock_printed)\n"
	        "  --mtd DEV              MTD char device (default /dev/mtd0)\n"
	        "  --mock-nand FILE       Raw 32MB+1MB OOB mock NAND file for host testing\n"
	        "  --active-slot 0|1      Override active slot detection (for mock testing)\n"
	        "  --skip-backup-gate     Skip golden_backup_sha256 gate\n"
	        "Commands:\n"
	        "  status\n"
	        "  flash <bundle|-> [--no-commit] [--dry-run]\n"
	        "  verify <0|1|active|inactive>\n"
	        "  commit\n"
	        "  swap [--reboot]\n"
	        "  rollback [--reboot]\n"
	        "  reboot\n");
}

int main(int argc, char **argv)
{
	bool json = false;
	bool skip_backup = false;
	const char *conf_path = "/etc/zp100-ota.conf";
	const char *layout_override = NULL;
	const char *profile_override = NULL;
	const char *mtd_override = NULL;
	const char *mock_nand = NULL;
	int active_override = -1;

	int argi = 1;
	while (argi < argc && strncmp(argv[argi], "--", 2) == 0) {
		if (strcmp(argv[argi], "--json") == 0) { json = true; argi++; }
		else if (strcmp(argv[argi], "--skip-backup-gate") == 0) { skip_backup = true; argi++; }
		else if (strcmp(argv[argi], "--conf") == 0 && argi + 1 < argc) { conf_path = argv[argi + 1]; argi += 2; }
		else if (strcmp(argv[argi], "--layout") == 0 && argi + 1 < argc) { layout_override = argv[argi + 1]; argi += 2; }
		else if (strcmp(argv[argi], "--profile") == 0 && argi + 1 < argc) { profile_override = argv[argi + 1]; argi += 2; }
		else if (strcmp(argv[argi], "--mtd") == 0 && argi + 1 < argc) { mtd_override = argv[argi + 1]; argi += 2; }
		else if (strcmp(argv[argi], "--mock-nand") == 0 && argi + 1 < argc) { mock_nand = argv[argi + 1]; argi += 2; }
		else if (strcmp(argv[argi], "--active-slot") == 0 && argi + 1 < argc) { active_override = atoi(argv[argi + 1]); argi += 2; }
		else { usage(); return RC_USAGE; }
	}
	if (argi >= argc) { usage(); return RC_USAGE; }
	const char *cmd = argv[argi++];

	if (strcmp(cmd, "reboot") == 0) {
		sync();
		if (reboot(RB_AUTOBOOT) < 0) return RC_FLASH_IO;
		return RC_OK;
	}

	ota_conf_t conf;
	init_default_conf(&conf);
	load_ota_conf(conf_path, &conf);
	if (layout_override) snprintf(conf.layout_conf, sizeof(conf.layout_conf), "%s", layout_override);
	if (profile_override) snprintf(conf.profile, sizeof(conf.profile), "%s", profile_override);
	if (mtd_override) snprintf(conf.mtd_device, sizeof(conf.mtd_device), "%s", mtd_override);
	if (mock_nand) skip_backup = true; /* mock testing defaults to no hardware backup gate unless set */

	layout_t layout;
	if (load_layout(conf.layout_conf, conf.profile, &layout) < 0) {
		fprintf(stderr, "zp100-ota: cannot load layout %s (profile %s)\n", conf.layout_conf, conf.profile);
		return RC_USAGE;
	}

	bool is_write_cmd = (strcmp(cmd, "flash") == 0 || strcmp(cmd, "commit") == 0 ||
	                     strcmp(cmd, "swap") == 0 || strcmp(cmd, "rollback") == 0);

	/* Advisory lock for write commands */
	int lock_fd = -1;
	if (is_write_cmd && !mock_nand) {
		lock_fd = open(conf.lock_file, O_CREAT | O_RDWR, 0600);
		if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) < 0) {
			close(lock_fd);
			return RC_LOCKED;
		}
	}

	nand_dev_t dev;
	const char *dev_path = mock_nand ? mock_nand : conf.mtd_device;
	if (nand_open(&dev, dev_path, mock_nand != NULL, is_write_cmd, &layout) < 0) {
		fprintf(stderr, "zp100-ota: cannot open %s: %s\n", dev_path, strerror(errno));
		if (lock_fd >= 0) close(lock_fd);
		return RC_FLASH_IO;
	}

	scan_state_t st;
	int rc = scan_chip(&dev, &layout, active_override, &st);
	if (strcmp(cmd, "status") == 0 && (rc == RC_OK || rc == RC_DETECT_MISMATCH)) {
		print_status(&layout, &st, json);
		nand_close(&dev);
		if (lock_fd >= 0) close(lock_fd);
		return RC_OK;
	}
	if (rc != RC_OK) {
		if (rc == RC_FLASH_IO)
			fprintf(stderr, "zp100-ota: reading the NAND failed while checking the sections\n");
		nand_close(&dev);
		if (lock_fd >= 0) close(lock_fd);
		return rc;
	}

	if (strcmp(cmd, "verify") == 0) {
		if (argi >= argc) { nand_close(&dev); return RC_USAGE; }
		const char *arg = argv[argi];
		int slot = -1;
		if (strcmp(arg, "0") == 0) slot = 0;
		else if (strcmp(arg, "1") == 0) slot = 1;
		else if (strcmp(arg, "active") == 0) slot = st.active;
		else if (strcmp(arg, "inactive") == 0) slot = st.inactive;
		else { nand_close(&dev); return RC_USAGE; }

		bool ok = st.sec_valid[slot];
		if (json) {
			printf("{\"slot\":%d,\"valid\":%s,\"gen\":%u}\n",
			       slot, ok ? "true" : "false", (unsigned)st.sec_gen[slot]);
		} else {
			printf("slot=%d valid=%d gen=%u\n", slot, ok ? 1 : 0, (unsigned)st.sec_gen[slot]);
		}
		nand_close(&dev);
		return ok ? RC_OK : RC_SLOT_INVALID;
	}

	if (strcmp(cmd, "flash") == 0) {
		if (argi >= argc) { rc = RC_USAGE; goto out; }
		const char *bundle_path = argv[argi++];
		bool no_commit = false, dry_run = false;
		while (argi < argc) {
			if (strcmp(argv[argi], "--no-commit") == 0) no_commit = true;
			else if (strcmp(argv[argi], "--dry-run") == 0) dry_run = true;
			else { rc = RC_USAGE; goto out; }
			argi++;
		}

		if (!skip_backup && strlen(conf.golden_backup_sha256) != 64) {
			rc = RC_BACKUP_GATE;
			goto out;
		}

		uint16_t g_next = 0;
		rc = compute_g_next(&st, &g_next);
		if (rc != RC_OK) goto out;

		int target = st.inactive;
		const part_eval_t *rpe = &st.root[target];
		const part_eval_t *kpe = &st.kernel[target];

		/* Rule 4: Refuse if the last block of either target partition is bad */
		if (rpe->last_block_bad || kpe->last_block_bad) {
			rc = RC_BAD_BLOCK;
			goto out;
		}

		FILE *in = (strcmp(bundle_path, "-") == 0) ? stdin : fopen(bundle_path, "rb");
		if (!in) { rc = RC_BUNDLE_INVALID; goto out; }

		bundle_hdr_t hdr;
		if (parse_bundle_header(in, &hdr) < 0) {
			if (in != stdin) fclose(in);
			rc = RC_BUNDLE_INVALID;
			goto out;
		}
		if (strcmp(hdr.layout, layout.profile) != 0) {
			if (in != stdin) fclose(in);
			rc = RC_BUNDLE_INVALID;
			goto out;
		}

		size_t root_cap = ((size_t)rpe->good_blocks * PAGES_PER_BLOCK - 1) * PAGE_SIZE;
		size_t kern_cap = ((size_t)kpe->good_blocks * PAGES_PER_BLOCK - 1) * PAGE_SIZE;
		if (hdr.root_len > root_cap || hdr.kernel_len > kern_cap) {
			if (in != stdin) fclose(in);
			rc = RC_TOO_LARGE;
			goto out;
		}

		if (dry_run) {
			rc = verify_stream_sha256(in, NULL, hdr.root_len, hdr.root_sha256);
			if (rc == RC_OK)
				rc = verify_stream_sha256(in, NULL, hdr.kernel_len, hdr.kernel_sha256);
			if (in != stdin) fclose(in);
			if (rc != RC_OK) goto out;
			if (json) {
				printf("{\"dry_run\":true,\"target\":%d,\"g_next\":%u,\"version\":\"%s\"}\n",
				       target, (unsigned)g_next, hdr.version);
			} else {
				printf("dry_run ok target=%d g_next=%u version=%s\n", target, (unsigned)g_next, hdr.version);
			}
			rc = RC_OK;
			goto out;
		}

		/* Stage 1b: Pre-erase verification (seekable in-place or unlinked TMPDIR stage) */
		write_progress(&conf, "verifying_bundle");
		FILE *src = in;
		bool owns_src = false;
		bool preverified = false;
		rc = prepare_verified_bundle(in, &hdr, &src, &owns_src, &preverified);
		if (rc != RC_OK) {
			if (in != stdin) fclose(in);
			goto out;
		}

		/* Stage 2: Erase inactive ROOT + KERNEL good blocks */
		write_progress(&conf, "erasing");
		int rblocks[MAX_BLOCKS], kblocks[MAX_BLOCKS];
		int nr = collect_part_blocks(&dev, rpe, rblocks, MAX_BLOCKS);
		int nk = collect_part_blocks(&dev, kpe, kblocks, MAX_BLOCKS);
		for (int i = 0; i < nr; i++) {
			if (nand_erase_block(&dev, rblocks[i]) < 0) {
				if (owns_src) fclose(src);
				if (in != stdin) fclose(in);
				scrub_inactive_slot(&dev, rpe, kpe);
				rc = RC_FLASH_IO; goto out;
			}
		}
		for (int i = 0; i < nk; i++) {
			if (nand_erase_block(&dev, kblocks[i]) < 0) {
				if (owns_src) fclose(src);
				if (in != stdin) fclose(in);
				scrub_inactive_slot(&dev, rpe, kpe);
				rc = RC_FLASH_IO; goto out;
			}
		}

		/* Stage 3: Stream ROOT + its partition-last page (0x74 0x19) */
		write_progress(&conf, "writing_root");
		rc = stream_write_partition(&dev, rpe, src, hdr.root_len, hdr.root_sha256,
		                            g_next, conf.use_ecc, true);
		if (rc != RC_OK) {
			if (owns_src) fclose(src);
			if (in != stdin) fclose(in);
			scrub_inactive_slot(&dev, rpe, kpe);
			goto out;
		}

		/* Stage 4: Stream KERNEL holding back KERNEL's partition-last page */
		write_progress(&conf, "writing_kernel");
		rc = stream_write_partition(&dev, kpe, src, hdr.kernel_len, hdr.kernel_sha256,
		                            g_next, conf.use_ecc, false);
		if (owns_src) fclose(src);
		if (in != stdin) fclose(in);
		if (rc != RC_OK) {
			scrub_inactive_slot(&dev, rpe, kpe);
			goto out;
		}

		/* Full read-back SHA-256 verification of both ROOT and KERNEL before commit */
		write_progress(&conf, "verifying");
		rc = verify_partition_readback(&dev, rpe, hdr.root_len, hdr.root_sha256, g_next, true);
		if (rc != RC_OK) {
			scrub_inactive_slot(&dev, rpe, kpe);
			goto out;
		}
		rc = verify_partition_readback(&dev, kpe, hdr.kernel_len, hdr.kernel_sha256, g_next, false);
		if (rc != RC_OK) {
			scrub_inactive_slot(&dev, rpe, kpe);
			goto out;
		}

		/* Stage 5: Single atomic commit point — write KERNEL partition-last page */
		if (!no_commit) {
			write_progress(&conf, "committing");
			rc = write_commit_page(&dev, kpe, g_next, conf.use_ecc);
			if (rc != RC_OK) {
				scrub_inactive_slot(&dev, rpe, kpe);
				goto out;
			}
		}
		fsync(dev.fd);
		write_progress(&conf, no_commit ? "staged_uncommitted" : "committed");

		if (json) {
			printf("{\"action\":\"flash\",\"target\":%d,\"g_next\":%u,\"committed\":%s,\"version\":\"%s\"}\n",
			       target, (unsigned)g_next, no_commit ? "false" : "true", hdr.version);
		} else {
			printf("flashed target=%d g_next=%u committed=%d version=%s\n",
			       target, (unsigned)g_next, no_commit ? 0 : 1, hdr.version);
		}
		rc = RC_OK;
		goto out;
	}

	if (strcmp(cmd, "commit") == 0) {
		if (!st.pending_commit) { rc = RC_SLOT_INVALID; goto out; }
		int target = st.inactive;
		const part_eval_t *rpe = &st.root[target];
		const part_eval_t *kpe = &st.kernel[target];
		if (rpe->last_block_bad || kpe->last_block_bad) { rc = RC_BAD_BLOCK; goto out; }

		rc = verify_partition_readback(&dev, rpe, 0, NULL, st.pending_gen, true);
		if (rc != RC_OK) goto out;
		rc = verify_partition_readback(&dev, kpe, 0, NULL, st.pending_gen, false);
		if (rc != RC_OK) goto out;

		rc = write_commit_page(&dev, kpe, st.pending_gen, conf.use_ecc);
		if (rc != RC_OK) goto out;
		fsync(dev.fd);

		if (json) {
			printf("{\"action\":\"commit\",\"target\":%d,\"gen\":%u}\n",
			       target, (unsigned)st.pending_gen);
		} else {
			printf("committed target=%d gen=%u\n", target, (unsigned)st.pending_gen);
		}
		rc = RC_OK;
		goto out;
	}

	if (strcmp(cmd, "swap") == 0 || strcmp(cmd, "rollback") == 0) {
		bool is_rollback = (strcmp(cmd, "rollback") == 0);
		bool do_reboot = (argi < argc && strcmp(argv[argi], "--reboot") == 0);
		int target = st.inactive;
		const part_eval_t *rpe = &st.root[target];
		const part_eval_t *kpe = &st.kernel[target];

		/* If rollback and inactive already holds a NEWER uncommitted-reboot firmware (gen > active),
		 * invalidate inactive KERNEL so active section stays selected. */
		if (is_rollback && st.sec_valid[target] && st.sec_gen[target] > st.sec_gen[st.active]) {
			int kblocks[MAX_BLOCKS];
			int nk = collect_part_blocks(&dev, kpe, kblocks, MAX_BLOCKS);
			for (int i = 0; i < nk; i++) {
				if (nand_erase_block(&dev, kblocks[i]) < 0) { rc = RC_FLASH_IO; goto out; }
			}
			fsync(dev.fd);
			if (json) {
				printf("{\"action\":\"rollback\",\"mode\":\"invalidate_pending\",\"active\":%d,\"gen\":%u}\n",
				       st.active, (unsigned)st.sec_gen[st.active]);
			} else {
				printf("rollback invalidated pending inactive=%d; staying on active=%d gen=%u\n",
				       target, st.active, (unsigned)st.sec_gen[st.active]);
			}
			rc = RC_OK;
			goto out;
		}

		/* If swap and inactive has pending_commit, just commit it */
		if (!is_rollback && st.pending_commit) {
			rc = write_commit_page(&dev, kpe, st.pending_gen, conf.use_ecc);
			if (rc != RC_OK) goto out;
			fsync(dev.fd);
			if (json) {
				printf("{\"action\":\"swap\",\"mode\":\"commit_pending\",\"target\":%d,\"gen\":%u}\n",
				       target, (unsigned)st.pending_gen);
			}
			rc = RC_OK;
			goto out;
		}

		if (!st.sec_valid[target]) { rc = RC_SLOT_INVALID; goto out; }
		if (rpe->last_block_bad || kpe->last_block_bad) { rc = RC_BAD_BLOCK; goto out; }

		uint16_t g_next = 0;
		rc = compute_g_next(&st, &g_next);
		if (rc != RC_OK) goto out;

		/* Copy-rewrite inactive ROOT completely, then KERNEL holding back last page, then commit */
		rc = restamp_partition(&dev, rpe, g_next, true, NULL, NULL);
		if (rc != RC_OK) goto out;

		uint8_t last_data[PAGE_SIZE], last_oob[OOB_SIZE];
		rc = restamp_partition(&dev, kpe, g_next, false, last_data, last_oob);
		if (rc != RC_OK) goto out;

		/* Write held-back KERNEL partition-last page = atomic commit */
		if (nand_write_page_raw(&dev, kpe->end_phys, PAGES_PER_BLOCK - 1, last_data, last_oob) < 0) {
			rc = RC_FLASH_IO; goto out;
		}
		fsync(dev.fd);

		if (json) {
			printf("{\"action\":\"%s\",\"target\":%d,\"g_next\":%u}\n",
			       cmd, target, (unsigned)g_next);
		} else {
			printf("%s ok target=%d g_next=%u\n", cmd, target, (unsigned)g_next);
		}
		if (do_reboot) {
			sync();
			reboot(RB_AUTOBOOT);
		}
		rc = RC_OK;
		goto out;
	}

	usage();
	rc = RC_USAGE;

out:
	nand_close(&dev);
	if (lock_fd >= 0) close(lock_fd);
	return rc;
}
