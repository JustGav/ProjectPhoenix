/*
 * zp100-install.c — ZP100 spare-chip installer.
 *
 * Host CLI:
 *   zp100-install --mock-nand FILE --payload DIR --no-reboot
 *   zp100-install --mock-nand FILE --host http://HOST:PORT/ --no-reboot
 *   zp100-install --mock-nand FILE --jobs --host URL|--handoff FILE
 *                 [--max-jobs N] [--poll-ms N] --no-reboot
 *
 * Hardware mode (no --mock-nand): bring up eth0, DHCP, print installer ip.
 * Without --host or --payload this runs the job loop: the host URL comes from
 * the stage-zero handoff block in RAM, else a `host http://HOST:PORT/` line on
 * stdin. The loop polls GET /job and posts each result to POST /result?id=N.
 * With --host and no --jobs it fetches the payload once and writes nand_rincon.
 *
 * Payload checks (manifest, partition plan, hashes, slot sizes) run before any
 * NAND access. KERNEL/ROOT ranges and the on-flash table come from the pulled
 * partition-plan.txt, not a hardcoded spare_p1 table.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <mtd/mtd-abi.h>

#include "sha256.h"
#include "stage0_abi.h"

#define PAGE_SIZE         512
#define OOB_SIZE          16
#define RAW_SIZE          (PAGE_SIZE + OOB_SIZE)
#define PAGES_PER_BLOCK   32
#define BLOCK_SIZE        (PAGE_SIZE * PAGES_PER_BLOCK)
#define NBLOCKS           2048
#define NAND_RAW_BYTES    34603008
#define NAND_MTD_BYTES    33554432
#define MAX_PARTS         16
#define MAX_LINE          512
#define MAX_HTTP_HDR      8192
#define HTTP_CONNECT_TIMEOUT_SEC 10
#define HTTP_IO_TIMEOUT_SEC      30

#define MDP_MAGIC         0xCE10E47Du
#define TAG_CONT_0        0x19
#define TAG_CONT_1        0x74
#define TAG_END_0         0x74
#define TAG_END_1         0x19
#define PART_TYPE_KERNEL  16
#define PART_TYPE_ROOT    17
#define GEN_INSTALL       1

typedef struct {
	int idx;
	char name[32];
	int type;
	int start;
	int nblocks;
} part_t;

typedef struct {
	char layout[64];
	uint32_t pt_magic;
	int ptf_rel;
	int kernel_usable;
	int root_usable;
	int section0[2];
	int section1[2];
	part_t parts[MAX_PARTS];
	int nparts;
} plan_t;

typedef struct {
	char layout[64];
	size_t kernel_len;
	size_t root_len;
	char kernel_sha256[65];
	char root_sha256[65];
	char partition_plan_sha256[65];
} manifest_t;

typedef struct {
	int fd;
	bool is_mock;
	uint8_t bad_map[NBLOCKS];
	int ltop[NBLOCKS];
	int ngood;
} nand_t;

static int fail(const char *msg)
{
	fprintf(stderr, "zp100-install: %s\n", msg);
	return 1;
}

static int fail_errno(const char *msg)
{
	fprintf(stderr, "zp100-install: %s: %s\n", msg, strerror(errno));
	return 1;
}

static int sha256_buf(const uint8_t *data, size_t len, char hex[65])
{
	sha256_ctx_t ctx;
	uint8_t hash[32];
	sha256_init(&ctx);
	sha256_update(&ctx, data, len);
	sha256_final(&ctx, hash);
	sha256_hex(hash, hex);
	return 0;
}

static int read_file(const char *path, uint8_t **out, size_t *out_len)
{
	FILE *fp = fopen(path, "rb");
	if (!fp)
		return -1;
	if (fseek(fp, 0, SEEK_END) != 0) {
		fclose(fp);
		return -1;
	}
	long sz = ftell(fp);
	if (sz < 0) {
		fclose(fp);
		return -1;
	}
	if (fseek(fp, 0, SEEK_SET) != 0) {
		fclose(fp);
		return -1;
	}
	uint8_t *buf = malloc((size_t)sz + 1);
	if (!buf) {
		fclose(fp);
		return -1;
	}
	if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
		free(buf);
		fclose(fp);
		return -1;
	}
	buf[sz] = 0;
	fclose(fp);
	*out = buf;
	*out_len = (size_t)sz;
	return 0;
}

static void trim_nl(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r'))
		s[--n] = '\0';
}

static int parse_manifest(const uint8_t *text, size_t len, manifest_t *m)
{
	memset(m, 0, sizeof(*m));
	char *copy = malloc(len + 1);
	if (!copy)
		return -1;
	memcpy(copy, text, len);
	copy[len] = '\0';
	bool have_layout = false, have_klen = false, have_ksha = false;
	bool have_rlen = false, have_rsha = false, have_psha = false;
	char *save = NULL;
	for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		trim_nl(line);
		if (!line[0])
			continue;
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		const char *key = line;
		const char *val = eq + 1;
		if (strcmp(key, "layout") == 0) {
			snprintf(m->layout, sizeof(m->layout), "%s", val);
			have_layout = true;
		} else if (strcmp(key, "kernel_len") == 0) {
			m->kernel_len = (size_t)strtoull(val, NULL, 10);
			have_klen = true;
		} else if (strcmp(key, "kernel_sha256") == 0) {
			snprintf(m->kernel_sha256, sizeof(m->kernel_sha256), "%s", val);
			have_ksha = true;
		} else if (strcmp(key, "root_len") == 0) {
			m->root_len = (size_t)strtoull(val, NULL, 10);
			have_rlen = true;
		} else if (strcmp(key, "root_sha256") == 0) {
			snprintf(m->root_sha256, sizeof(m->root_sha256), "%s", val);
			have_rsha = true;
		} else if (strcmp(key, "partition_plan_sha256") == 0) {
			snprintf(m->partition_plan_sha256, sizeof(m->partition_plan_sha256), "%s", val);
			have_psha = true;
		}
	}
	free(copy);
	if (!have_layout || !have_klen || !have_ksha || !have_rlen || !have_rsha || !have_psha)
		return -1;
	return 0;
}

static int parse_part_line(const char *val, part_t *p)
{
	char name[32];
	int idx, type, start, nblocks;
	if (sscanf(val, "%d,%31[^,],%d,%d,%d", &idx, name, &type, &start, &nblocks) != 5)
		return -1;
	p->idx = idx;
	snprintf(p->name, sizeof(p->name), "%s", name);
	p->type = type;
	p->start = start;
	p->nblocks = nblocks;
	return 0;
}

static int parse_plan(const uint8_t *text, size_t len, plan_t *p)
{
	memset(p, 0, sizeof(*p));
	p->kernel_usable = -1;
	p->root_usable = -1;
	p->ptf_rel = -1;
	char *copy = malloc(len + 1);
	if (!copy)
		return -1;
	memcpy(copy, text, len);
	copy[len] = '\0';
	bool have_layout = false, have_magic = false, have_rel = false;
	bool have_s0 = false, have_s1 = false, have_ku = false, have_ru = false;
	char *save = NULL;
	for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		trim_nl(line);
		if (!line[0])
			continue;
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		const char *key = line;
		const char *val = eq + 1;
		if (strcmp(key, "layout") == 0) {
			snprintf(p->layout, sizeof(p->layout), "%s", val);
			have_layout = true;
		} else if (strcmp(key, "pt_magic") == 0) {
			p->pt_magic = (uint32_t)strtoul(val, NULL, 0);
			have_magic = true;
		} else if (strcmp(key, "ptf_rel") == 0) {
			p->ptf_rel = (int)strtol(val, NULL, 0);
			have_rel = true;
		} else if (strcmp(key, "part") == 0) {
			if (p->nparts >= MAX_PARTS) {
				free(copy);
				return -1;
			}
			if (parse_part_line(val, &p->parts[p->nparts]) != 0) {
				free(copy);
				return -1;
			}
			p->nparts++;
		} else if (strcmp(key, "section0") == 0) {
			if (sscanf(val, "%d,%d", &p->section0[0], &p->section0[1]) != 2) {
				free(copy);
				return -1;
			}
			have_s0 = true;
		} else if (strcmp(key, "section1") == 0) {
			if (sscanf(val, "%d,%d", &p->section1[0], &p->section1[1]) != 2) {
				free(copy);
				return -1;
			}
			have_s1 = true;
		} else if (strcmp(key, "kernel_usable") == 0) {
			p->kernel_usable = (int)strtol(val, NULL, 10);
			have_ku = true;
		} else if (strcmp(key, "root_usable") == 0) {
			p->root_usable = (int)strtol(val, NULL, 10);
			have_ru = true;
		}
	}
	free(copy);
	if (!have_layout || !have_magic || !have_rel || !have_s0 || !have_s1 ||
	    !have_ku || !have_ru || p->nparts <= 0)
		return -1;
	return 0;
}

static const part_t *find_part_idx(const plan_t *plan, int idx)
{
	for (int i = 0; i < plan->nparts; i++) {
		if (plan->parts[i].idx == idx)
			return &plan->parts[i];
	}
	return NULL;
}

static const part_t *find_part_name(const plan_t *plan, const char *name)
{
	for (int i = 0; i < plan->nparts; i++) {
		if (strcmp(plan->parts[i].name, name) == 0)
			return &plan->parts[i];
	}
	return NULL;
}

static void hamming256_calc(const uint8_t *dat, uint8_t ecc[3])
{
	uint8_t rp[16] = {0};
	uint8_t cp[6] = {0};

	for (int i = 0; i < 256; i++) {
		uint8_t b = dat[i];
		uint8_t p = b;
		p ^= p >> 4;
		p ^= p >> 2;
		p ^= p >> 1;
		if (p & 1) {
			rp[0] ^= (i & 0x01) ? 0 : 1;
			rp[1] ^= (i & 0x01) ? 1 : 0;
			rp[2] ^= (i & 0x02) ? 0 : 1;
			rp[3] ^= (i & 0x02) ? 1 : 0;
			rp[4] ^= (i & 0x04) ? 0 : 1;
			rp[5] ^= (i & 0x04) ? 1 : 0;
			rp[6] ^= (i & 0x08) ? 0 : 1;
			rp[7] ^= (i & 0x08) ? 1 : 0;
			rp[8] ^= (i & 0x10) ? 0 : 1;
			rp[9] ^= (i & 0x10) ? 1 : 0;
			rp[10] ^= (i & 0x20) ? 0 : 1;
			rp[11] ^= (i & 0x20) ? 1 : 0;
			rp[12] ^= (i & 0x40) ? 0 : 1;
			rp[13] ^= (i & 0x40) ? 1 : 0;
			rp[14] ^= (i & 0x80) ? 0 : 1;
			rp[15] ^= (i & 0x80) ? 1 : 0;
		}
		cp[0] ^= (uint8_t)(__builtin_parity(b & 0x55));
		cp[1] ^= (uint8_t)(__builtin_parity(b & 0xAA));
		cp[2] ^= (uint8_t)(__builtin_parity(b & 0x33));
		cp[3] ^= (uint8_t)(__builtin_parity(b & 0xCC));
		cp[4] ^= (uint8_t)(__builtin_parity(b & 0x0F));
		cp[5] ^= (uint8_t)(__builtin_parity(b & 0xF0));
	}
	ecc[0] = (uint8_t)~((rp[15] << 7) | (rp[14] << 6) | (rp[13] << 5) | (rp[12] << 4) |
	                    (rp[11] << 3) | (rp[10] << 2) | (rp[9] << 1) | rp[8]);
	ecc[1] = (uint8_t)~((rp[7] << 7) | (rp[6] << 6) | (rp[5] << 5) | (rp[4] << 4) |
	                    (rp[3] << 3) | (rp[2] << 2) | (rp[1] << 1) | rp[0]);
	ecc[2] = (uint8_t)(((~((cp[5] << 7) | (cp[4] << 6) | (cp[3] << 5) | (cp[2] << 4) |
	                    (cp[1] << 3) | (cp[0] << 2))) & 0xFC) | 0x03);
}

static void make_oob(uint8_t tag0, uint8_t tag1, uint16_t gen, const uint8_t data[PAGE_SIZE],
                     uint32_t seq, uint8_t oob[OOB_SIZE])
{
	uint8_t e0[3], e1[3];
	hamming256_calc(data, e0);
	hamming256_calc(data + 256, e1);
	memset(oob, 0xFF, OOB_SIZE);
	oob[0] = e0[0];
	oob[1] = e0[1];
	oob[2] = e0[2];
	oob[3] = e1[0];
	oob[5] = 0xFF;
	oob[6] = e1[1];
	oob[7] = e1[2];
	oob[8] = tag0;
	oob[9] = tag1;
	oob[10] = (uint8_t)(gen & 0xFF);
	oob[11] = (uint8_t)((gen >> 8) & 0xFF);
	oob[12] = (uint8_t)(seq & 0xFF);
	oob[13] = (uint8_t)((seq >> 8) & 0xFF);
	oob[14] = (uint8_t)((seq >> 16) & 0xFF);
	oob[15] = (uint8_t)((seq >> 24) & 0xFF);
}

static int nand_read_page(const nand_t *n, int phys_block, int page_in_blk,
                          uint8_t data[PAGE_SIZE], uint8_t oob[OOB_SIZE])
{
	if (phys_block < 0 || phys_block >= NBLOCKS ||
	    page_in_blk < 0 || page_in_blk >= PAGES_PER_BLOCK)
		return -1;
	if (n->is_mock) {
		off_t off = ((off_t)phys_block * PAGES_PER_BLOCK + page_in_blk) * RAW_SIZE;
		uint8_t buf[RAW_SIZE];
		if (pread(n->fd, buf, RAW_SIZE, off) != RAW_SIZE)
			return -1;
		if (data)
			memcpy(data, buf, PAGE_SIZE);
		if (oob)
			memcpy(oob, buf + PAGE_SIZE, OOB_SIZE);
		return 0;
	}

	uint64_t addr = ((uint64_t)phys_block * PAGES_PER_BLOCK + (uint64_t)page_in_blk) * PAGE_SIZE;
#ifdef MEMREAD
	struct mtd_read_req req;
	memset(&req, 0, sizeof(req));
	req.start = addr;
	req.len = data ? PAGE_SIZE : 0;
	req.ooblen = oob ? OOB_SIZE : 0;
	req.usr_data = (uint64_t)(uintptr_t)data;
	req.usr_oob = (uint64_t)(uintptr_t)oob;
	req.mode = MTD_OPS_RAW;
	if (ioctl(n->fd, MEMREAD, &req) == 0)
		return 0;
#endif
	if (ioctl(n->fd, MTDFILEMODE, (void *)(uintptr_t)MTD_FILE_MODE_RAW) < 0)
		return -1;
	if (data) {
		if (pread(n->fd, data, PAGE_SIZE, (off_t)addr) != PAGE_SIZE)
			return -1;
	}
	if (oob) {
		struct mtd_oob_buf ob;
		ob.start = (uint32_t)addr;
		ob.length = OOB_SIZE;
		ob.ptr = oob;
		if (ioctl(n->fd, MEMREADOOB, &ob) < 0)
			return -1;
	}
	return 0;
}

static int nand_write_page(const nand_t *n, int phys_block, int page_in_blk,
                           const uint8_t data[PAGE_SIZE], const uint8_t oob[OOB_SIZE])
{
	if (phys_block < 0 || phys_block >= NBLOCKS ||
	    page_in_blk < 0 || page_in_blk >= PAGES_PER_BLOCK)
		return -1;
	if (n->bad_map[phys_block])
		return -1;
	if (n->is_mock) {
		off_t off = ((off_t)phys_block * PAGES_PER_BLOCK + page_in_blk) * RAW_SIZE;
		uint8_t buf[RAW_SIZE];
		memcpy(buf, data, PAGE_SIZE);
		memcpy(buf + PAGE_SIZE, oob, OOB_SIZE);
		return (pwrite(n->fd, buf, RAW_SIZE, off) == RAW_SIZE) ? 0 : -1;
	}

	struct mtd_write_req req;
	memset(&req, 0, sizeof(req));
	req.start = ((uint64_t)phys_block * PAGES_PER_BLOCK + (uint64_t)page_in_blk) * PAGE_SIZE;
	req.len = PAGE_SIZE;
	req.ooblen = OOB_SIZE;
	req.usr_data = (uint64_t)(uintptr_t)data;
	req.usr_oob = (uint64_t)(uintptr_t)oob;
	req.mode = MTD_OPS_RAW;
	return (ioctl(n->fd, MEMWRITE, &req) == 0) ? 0 : -1;
}

static int nand_erase_block(const nand_t *n, int phys_block)
{
	if (phys_block < 0 || phys_block >= NBLOCKS)
		return -1;
	if (n->bad_map[phys_block])
		return -1;
	if (n->is_mock) {
		uint8_t ff[RAW_SIZE];
		memset(ff, 0xFF, sizeof(ff));
		for (int p = 0; p < PAGES_PER_BLOCK; p++) {
			off_t off = ((off_t)phys_block * PAGES_PER_BLOCK + p) * RAW_SIZE;
			if (pwrite(n->fd, ff, RAW_SIZE, off) != RAW_SIZE)
				return -1;
		}
		return 0;
	}

	struct erase_info_user ei;
	ei.start = (uint32_t)phys_block * BLOCK_SIZE;
	ei.length = BLOCK_SIZE;
	return (ioctl(n->fd, MEMERASE, &ei) == 0) ? 0 : -1;
}

static int nand_scan_bad(nand_t *n)
{
	n->ngood = 0;
	for (int b = 0; b < NBLOCKS; b++) {
		bool bad = false;
		if (!n->is_mock) {
			loff_t off = (loff_t)b * BLOCK_SIZE;
			int r = ioctl(n->fd, MEMGETBADBLOCK, &off);
			if (r < 0)
				return -1;
			if (r > 0)
				bad = true;
		}
		if (!bad) {
			uint8_t oob0[OOB_SIZE], oob1[OOB_SIZE];
			if (nand_read_page(n, b, 0, NULL, oob0) < 0)
				return -1;
			if (nand_read_page(n, b, 1, NULL, oob1) < 0)
				return -1;
			if (oob0[5] != 0xFF || oob1[5] != 0xFF)
				bad = true;
		}
		n->bad_map[b] = bad ? 1 : 0;
		if (!n->bad_map[b])
			n->ltop[n->ngood++] = b;
	}
	return 0;
}

static int map_logical(const nand_t *n, const plan_t *plan, int logical)
{
	if (logical < 0)
		return -1;
	if (!plan->ptf_rel)
		return (logical < NBLOCKS) ? logical : -1;
	if (logical >= n->ngood)
		return -1;
	return n->ltop[logical];
}

static int collect_part_blocks(const nand_t *n, const plan_t *plan, const part_t *part,
                               int *out, int max_out)
{
	int start_p = map_logical(n, plan, part->start);
	int end_p = map_logical(n, plan, part->start + part->nblocks - 1);
	if (start_p < 0 || end_p < 0)
		return -1;
	int count = 0;
	for (int b = start_p; b <= end_p; b++) {
		if (n->bad_map[b])
			continue;
		if (count >= max_out)
			return -1;
		out[count++] = b;
	}
	return count;
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
	p[2] = (uint8_t)((v >> 16) & 0xFF);
	p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void encode_ptable(const plan_t *plan, uint8_t page[PAGE_SIZE])
{
	memset(page, 0, PAGE_SIZE);
	put_le32(page, plan->pt_magic);
	put_le32(page + 4, (uint32_t)plan->ptf_rel);
	int off = 8;
	for (int i = 0; i < plan->nparts; i++) {
		put_le32(page + off, (uint32_t)plan->parts[i].type);
		put_le32(page + off + 4, (uint32_t)plan->parts[i].start);
		put_le32(page + off + 8, (uint32_t)plan->parts[i].nblocks);
		off += 12;
	}
	put_le32(page + off, 0);
	put_le32(page + off + 4, 0);
	put_le32(page + off + 8, 0);
}

static void install_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static int write_partition(nand_t *n, const plan_t *plan, const part_t *part,
                           const uint8_t *payload, size_t payload_len, bool hold_back_last)
{
	int blocks[NBLOCKS];
	int nblk = collect_part_blocks(n, plan, part, blocks, NBLOCKS);
	if (nblk <= 0)
		return -1;
	size_t total_pages = (size_t)nblk * PAGES_PER_BLOCK;
	size_t max_payload = (total_pages - 1) * PAGE_SIZE;
	if (payload_len > max_payload)
		return -1;

	uint8_t page[PAGE_SIZE];
	uint8_t oob[OOB_SIZE];
	size_t remaining = payload_len;
	const uint8_t *src = payload;
	uint32_t seq = 0;

	install_log("install: write %s %zu bytes across %d blocks", part->name, payload_len, nblk);
	for (int bi = 0; bi < nblk; bi++) {
		if ((bi % 64) == 0)
			install_log("install: write %s block %d/%d phys %d", part->name, bi, nblk, blocks[bi]);
		int pb = blocks[bi];
		for (int pi = 0; pi < PAGES_PER_BLOCK; pi++) {
			bool is_last = (bi == nblk - 1 && pi == PAGES_PER_BLOCK - 1);
			if (is_last) {
				if (hold_back_last)
					return 0;
				memset(page, 0xFF, PAGE_SIZE);
				make_oob(TAG_END_0, TAG_END_1, GEN_INSTALL, page, 0, oob);
				if (nand_write_page(n, pb, pi, page, oob) < 0)
					return -1;
				return 0;
			}
			memset(page, 0xFF, PAGE_SIZE);
			if (remaining > 0) {
				size_t chunk = remaining < PAGE_SIZE ? remaining : PAGE_SIZE;
				memcpy(page, src, chunk);
				src += chunk;
				remaining -= chunk;
			}
			make_oob(TAG_CONT_0, TAG_CONT_1, GEN_INSTALL, page, seq, oob);
			if (nand_write_page(n, pb, pi, page, oob) < 0)
				return -1;
			seq++;
		}
	}
	return -1;
}

static int commit_kernel_last(nand_t *n, const plan_t *plan, const part_t *part)
{
	int blocks[NBLOCKS];
	int nblk = collect_part_blocks(n, plan, part, blocks, NBLOCKS);
	if (nblk <= 0)
		return -1;
	uint8_t page[PAGE_SIZE];
	uint8_t oob[OOB_SIZE];
	memset(page, 0xFF, PAGE_SIZE);
	make_oob(TAG_END_0, TAG_END_1, GEN_INSTALL, page, 0, oob);
	return nand_write_page(n, blocks[nblk - 1], PAGES_PER_BLOCK - 1, page, oob);
}

static int verify_partition(nand_t *n, const plan_t *plan, const part_t *part,
                            size_t payload_len, const char *want_sha, bool expect_last)
{
	int blocks[NBLOCKS];
	int nblk = collect_part_blocks(n, plan, part, blocks, NBLOCKS);
	if (nblk <= 0)
		return -1;
	size_t total_pages = (size_t)nblk * PAGES_PER_BLOCK;
	sha256_ctx_t sha;
	sha256_init(&sha);
	size_t remaining = payload_len;
	uint8_t page[PAGE_SIZE];
	uint8_t oob[OOB_SIZE];

	for (int bi = 0; bi < nblk; bi++) {
		int pb = blocks[bi];
		for (int pi = 0; pi < PAGES_PER_BLOCK; pi++) {
			bool is_last = (bi == nblk - 1 && pi == PAGES_PER_BLOCK - 1);
			if (nand_read_page(n, pb, pi, page, oob) < 0)
				return -1;
			if (is_last) {
				uint8_t digest[32];
				char hex[65];
				sha256_final(&sha, digest);
				sha256_hex(digest, hex);
				if (strcasecmp(hex, want_sha) != 0)
					return -1;
				if (!expect_last)
					return 0;
				if (oob[8] != TAG_END_0 || oob[9] != TAG_END_1)
					return -1;
				if ((oob[10] | (oob[11] << 8)) != GEN_INSTALL)
					return -1;
				return 0;
			}
			if (oob[8] != TAG_CONT_0 || oob[9] != TAG_CONT_1)
				return -1;
			if ((oob[10] | (oob[11] << 8)) != GEN_INSTALL)
				return -1;
			if (remaining > 0) {
				size_t chunk = remaining < PAGE_SIZE ? remaining : PAGE_SIZE;
				sha256_update(&sha, page, chunk);
				remaining -= chunk;
			}
		}
	}
	(void)total_pages;
	if (!expect_last) {
		uint8_t digest[32];
		char hex[65];
		sha256_final(&sha, digest);
		sha256_hex(digest, hex);
		return strcasecmp(hex, want_sha) == 0 ? 0 : -1;
	}
	return -1;
}

static void install_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	fputc('\n', stdout);
	fflush(stdout);
}

static int erase_part_blocks(nand_t *n, const plan_t *plan, const part_t *part)
{
	int blocks[NBLOCKS];
	int nblk = collect_part_blocks(n, plan, part, blocks, NBLOCKS);
	if (nblk <= 0)
		return -1;
	install_log("install: erase %s logical %d + %d (%d physical)",
	            part->name, part->start, part->nblocks, nblk);
	for (int i = 0; i < nblk; i++) {
		if ((i % 64) == 0)
			install_log("install: erase %s %d/%d phys %d", part->name, i, nblk, blocks[i]);
		if (nand_erase_block(n, blocks[i]) < 0)
			return -1;
	}
	return 0;
}

static int last_block_mapped(const nand_t *n, const plan_t *plan, const part_t *part)
{
	return map_logical(n, plan, part->start + part->nblocks - 1) >= 0;
}

static int join_path(char *out, size_t out_sz, const char *dir, const char *name)
{
	int n = snprintf(out, out_sz, "%s/%s", dir, name);
	return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

static int write_file(const char *path, const uint8_t *data, size_t len)
{
	FILE *fp = fopen(path, "wb");
	if (!fp)
		return -1;
	if (len > 0 && fwrite(data, 1, len, fp) != len) {
		fclose(fp);
		return -1;
	}
	if (fclose(fp) != 0)
		return -1;
	return 0;
}

static int timeout_from_env(const char *name, int fallback)
{
	const char *val = getenv(name);
	char *end = NULL;
	long parsed;

	if (!val || !*val)
		return fallback;
	parsed = strtol(val, &end, 10);
	if (!end || *end != '\0' || parsed <= 0 || parsed > 3600)
		return fallback;
	return (int)parsed;
}

static int http_connect_timeout_sec(void)
{
	return timeout_from_env("ZP100_HTTP_CONNECT_TIMEOUT", HTTP_CONNECT_TIMEOUT_SEC);
}

static int http_io_timeout_sec(void)
{
	return timeout_from_env("ZP100_HTTP_IO_TIMEOUT", HTTP_IO_TIMEOUT_SEC);
}

static int set_socket_timeouts(int fd, int seconds)
{
	struct timeval tv;

	tv.tv_sec = seconds;
	tv.tv_usec = 0;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
		return -1;
	if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0)
		return -1;
	return 0;
}

static int connect_with_timeout(int fd, const struct sockaddr *addr, socklen_t addrlen, int seconds)
{
	int flags = fcntl(fd, F_GETFL, 0);
	int rc, err = 0;
	socklen_t errlen = sizeof(err);
	struct pollfd pfd;

	if (flags < 0)
		return -1;
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
		return -1;
	rc = connect(fd, addr, addrlen);
	if (rc < 0 && errno != EINPROGRESS) {
		fcntl(fd, F_SETFL, flags);
		return -1;
	}
	if (rc < 0) {
		pfd.fd = fd;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		rc = poll(&pfd, 1, seconds * 1000);
		if (rc <= 0) {
			fcntl(fd, F_SETFL, flags);
			return -1;
		}
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen) < 0 || err) {
			fcntl(fd, F_SETFL, flags);
			return -1;
		}
	}
	if (fcntl(fd, F_SETFL, flags) < 0)
		return -1;
	return 0;
}

static int parse_http_url(const char *url, char *host, size_t host_sz, int *port)
{
	if (!url || strncmp(url, "http://", 7) != 0)
		return -1;
	const char *p = url + 7;
	if (!*p || *p == '/')
		return -1;
	const char *slash = strchr(p, '/');
	if (!slash || slash[1] != '\0')
		return -1;
	const char *colon = memchr(p, ':', (size_t)(slash - p));
	size_t host_len;
	*port = 80;
	if (colon) {
		host_len = (size_t)(colon - p);
		char *end = NULL;
		long v = strtol(colon + 1, &end, 10);
		if (!end || end != slash || v <= 0 || v > 65535)
			return -1;
		*port = (int)v;
	} else {
		host_len = (size_t)(slash - p);
	}
	if (host_len == 0 || host_len >= host_sz)
		return -1;
	memcpy(host, p, host_len);
	host[host_len] = '\0';
	return 0;
}

static int http_open(const char *base_url, char *host, size_t host_sz, int *port)
{
	if (parse_http_url(base_url, host, host_sz, port) < 0)
		return -1;

	char portstr[16];
	snprintf(portstr, sizeof(portstr), "%d", *port);
	struct addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res)
		return -1;

	int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (fd < 0) {
		freeaddrinfo(res);
		return -1;
	}
	if (connect_with_timeout(fd, res->ai_addr, res->ai_addrlen, http_connect_timeout_sec()) < 0) {
		close(fd);
		freeaddrinfo(res);
		return -1;
	}
	freeaddrinfo(res);
	if (set_socket_timeouts(fd, http_io_timeout_sec()) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int send_all(int fd, const void *data, size_t len)
{
	const uint8_t *p = data;
	while (len > 0) {
		ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w;
		len -= (size_t)w;
	}
	return 0;
}

/* Reads to EOF and requires HTTP 200. out may be NULL to discard the body. */
static int http_read_response(int fd, uint8_t **out, size_t *out_len)
{
	size_t cap = 4096, n = 0;
	uint8_t *buf = malloc(cap);
	if (!buf)
		return -1;
	for (;;) {
		if (n == cap) {
			size_t ncap = cap * 2;
			uint8_t *nb = realloc(buf, ncap);
			if (!nb) {
				free(buf);
				return -1;
			}
			buf = nb;
			cap = ncap;
		}
		ssize_t r = read(fd, buf + n, cap - n);
		if (r < 0) {
			free(buf);
			return -1;
		}
		if (r == 0)
			break;
		n += (size_t)r;
	}

	uint8_t *hdr_end = NULL;
	for (size_t i = 0; i + 3 < n; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
			hdr_end = buf + i;
			break;
		}
	}
	if (!hdr_end || (size_t)(hdr_end - buf) > MAX_HTTP_HDR) {
		free(buf);
		return -1;
	}
	*hdr_end = '\0';
	char *status = (char *)buf;
	if (strncmp(status, "HTTP/1.0 ", 9) != 0 && strncmp(status, "HTTP/1.1 ", 9) != 0) {
		free(buf);
		return -1;
	}
	int code = atoi(status + 9);
	if (code != 200) {
		free(buf);
		return -1;
	}

	size_t body_off = (size_t)(hdr_end - buf) + 4;
	size_t body_len = n - body_off;
	if (!out) {
		free(buf);
		return 0;
	}
	uint8_t *body = malloc(body_len + 1);
	if (!body) {
		free(buf);
		return -1;
	}
	memcpy(body, buf + body_off, body_len);
	body[body_len] = 0;
	free(buf);
	*out = body;
	*out_len = body_len;
	return 0;
}

static int http_get(const char *base_url, const char *name, uint8_t **out, size_t *out_len)
{
	char host[256];
	int port = 80;
	int fd = http_open(base_url, host, sizeof(host), &port);
	if (fd < 0)
		return -1;

	char req[512];
	int req_len = snprintf(req, sizeof(req),
	                       "GET /%s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
	                       name, host, port);
	if (req_len < 0 || (size_t)req_len >= sizeof(req) ||
	    write(fd, req, (size_t)req_len) != req_len) {
		close(fd);
		return -1;
	}
	int rc = http_read_response(fd, out, out_len);
	close(fd);
	return rc;
}

/* Returns bytes placed in buf (at most cap), or -1. */
typedef ssize_t (*http_body_fn)(void *ctx, uint8_t *buf, size_t cap);

#define HTTP_POST_CHUNK (16 * RAW_SIZE)

static int http_post(const char *base_url, const char *path, size_t content_length,
                     http_body_fn produce, void *ctx, uint8_t **out, size_t *out_len)
{
	char host[256];
	int port = 80;
	int fd = http_open(base_url, host, sizeof(host), &port);
	if (fd < 0)
		return -1;

	char req[768];
	int req_len = snprintf(req, sizeof(req),
	                       "POST /%s HTTP/1.0\r\nHost: %s:%d\r\nContent-Length: %zu\r\n"
	                       "Content-Type: application/octet-stream\r\nConnection: close\r\n\r\n",
	                       path, host, port, content_length);
	if (req_len < 0 || (size_t)req_len >= sizeof(req) ||
	    send_all(fd, req, (size_t)req_len) < 0) {
		close(fd);
		return -1;
	}
	uint8_t *chunk = malloc(HTTP_POST_CHUNK);
	if (!chunk) {
		close(fd);
		return -1;
	}
	size_t sent = 0;
	while (sent < content_length) {
		size_t want = content_length - sent;
		if (want > HTTP_POST_CHUNK)
			want = HTTP_POST_CHUNK;
		ssize_t r = produce(ctx, chunk, want);
		if (r <= 0 || (size_t)r > want || send_all(fd, chunk, (size_t)r) < 0) {
			free(chunk);
			close(fd);
			return -1;
		}
		sent += (size_t)r;
	}
	free(chunk);
	int rc = http_read_response(fd, out, out_len);
	close(fd);
	return rc;
}

typedef struct {
	const uint8_t *data;
	size_t len;
	size_t off;
} mem_body_t;

static ssize_t mem_body_produce(void *ctx, uint8_t *buf, size_t cap)
{
	mem_body_t *m = ctx;
	size_t n = m->len - m->off;
	if (n > cap)
		n = cap;
	memcpy(buf, m->data + m->off, n);
	m->off += n;
	return (ssize_t)n;
}

static int fetch_named(const char *base_url, const char *dir, const char *name)
{
	uint8_t *body = NULL;
	size_t len = 0;
	if (http_get(base_url, name, &body, &len) < 0)
		return -1;
	char path[4096];
	if (join_path(path, sizeof(path), dir, name) < 0 || write_file(path, body, len) < 0) {
		free(body);
		return -1;
	}
	free(body);
	return 0;
}

static int host_ready(const char *base_url)
{
	uint8_t *body = NULL;
	size_t len = 0;
	if (http_get(base_url, "ready.txt", &body, &len) < 0)
		return -1;
	int ok = (len == 5 && memcmp(body, "ready", 5) == 0) ||
	         (len == 6 && memcmp(body, "ready\n", 6) == 0);
	free(body);
	return ok ? 0 : -1;
}

static int fetch_payload(const char *base_url, const char *dir)
{
	if (host_ready(base_url) < 0)
		return -1;
	if (mkdir(dir, 0755) < 0 && errno != EEXIST)
		return -1;
	if (fetch_named(base_url, dir, "manifest.txt") < 0)
		return -1;
	if (fetch_named(base_url, dir, "partition-plan.txt") < 0)
		return -1;
	if (fetch_named(base_url, dir, "zp100-uart-kernel.bin") < 0)
		return -1;
	if (fetch_named(base_url, dir, "zp100-uart-rootfs.bin") < 0)
		return -1;
	return 0;
}

static int bring_up_eth0(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "eth0");
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		close(fd);
		return -1;
	}
	ifr.ifr_flags |= IFF_UP;
	if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) {
		close(fd);
		return -1;
	}
	close(fd);
	int rc = system("/sbin/udhcpc -i eth0 -n -q");
	if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) != 0)
		return -1;
	return 0;
}

static int eth0_ipv4(char *out, size_t out_sz)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "eth0");
	if (ioctl(fd, SIOCGIFADDR, &ifr) < 0) {
		close(fd);
		return -1;
	}
	close(fd);
	struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
	if (!inet_ntop(AF_INET, &sin->sin_addr, out, (socklen_t)out_sz))
		return -1;
	return 0;
}

static int read_host_line(char *url, size_t url_sz)
{
	char line[MAX_LINE];
	if (!fgets(line, sizeof(line), stdin))
		return -1;
	trim_nl(line);
	if (strncmp(line, "host http://", 12) != 0)
		return -1;
	size_t n = strlen(line);
	if (n < 13 || line[n - 1] != '/')
		return -1;
	if (snprintf(url, url_sz, "%s", line + 5) >= (int)url_sz)
		return -1;
	return 0;
}

static int find_nand_rincon(char *dev, size_t dev_sz)
{
	FILE *fp = fopen("/proc/mtd", "r");
	if (!fp)
		return -1;
	char line[256];
	int found = -1;
	while (fgets(line, sizeof(line), fp)) {
		int idx = -1;
		unsigned size = 0, erase = 0;
		char name[64];
		if (sscanf(line, "mtd%d: %x %x \"%63[^\"]\"", &idx, &size, &erase, name) != 4)
			continue;
		if (strcmp(name, "nand_rincon") == 0 && size == NAND_MTD_BYTES) {
			if (snprintf(dev, dev_sz, "/dev/mtd%d", idx) < (int)dev_sz)
				found = 0;
			break;
		}
	}
	fclose(fp);
	return found;
}

static int read_nand_id(char *out, size_t out_sz)
{
	uint8_t *txt = NULL;
	size_t len = 0;

	if (read_file("/sys/firmware/zp100/nand_id", &txt, &len) < 0)
		return -1;
	if (len == 0 || len >= out_sz) {
		free(txt);
		return -1;
	}
	memcpy(out, txt, len);
	out[len] = '\0';
	free(txt);
	trim_nl(out);
	return 0;
}

static int nand_id_accepted(const char *id)
{
	return strcmp(id, "20:75") == 0 || strcmp(id, "ec:75") == 0;
}

static int nand_read_mdp0(nand_t *n, uint8_t mdp0[RAW_SIZE])
{
	uint8_t data[PAGE_SIZE], oob[OOB_SIZE];
	if (nand_read_page(n, 0, 0, data, oob) < 0)
		return -1;
	memcpy(mdp0, data, PAGE_SIZE);
	memcpy(mdp0 + PAGE_SIZE, oob, OOB_SIZE);
	return 0;
}

static char g_err[256];
static bool g_err_plain;

static int set_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int set_err(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_err, sizeof(g_err), fmt, ap);
	va_end(ap);
	g_err_plain = false;
	return -1;
}

static int set_err_errno(const char *msg)
{
	return set_err("%s: %s", msg, strerror(errno));
}

static int set_err_plain(const char *msg)
{
	set_err("%s", msg);
	g_err_plain = true;
	return -1;
}

static int report_err(void)
{
	if (g_err_plain)
		fprintf(stderr, "%s\n", g_err);
	else
		fprintf(stderr, "zp100-install: %s\n", g_err);
	return 1;
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint32_t crc32(const uint8_t *p, size_t n)
{
	uint32_t c = 0xFFFFFFFFu;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
	}
	return ~c;
}

static void sleep_ms(int ms)
{
	struct timespec ts;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}

static int check_nand_id(void)
{
	char nand_id[16];

	nand_id[0] = '\0';
	if (read_nand_id(nand_id, sizeof(nand_id)) < 0 || !nand_id_accepted(nand_id)) {
		if (nand_id[0])
			return set_err("NAND ID %s refused", nand_id);
		return set_err("NAND ID missing");
	}
	return 0;
}

/* Read-only actions pass rw=false; only write paths open O_RDWR. */
static int nand_open(nand_t *n, const char *mock_nand, bool rw)
{
	int flags = rw ? O_RDWR : O_RDONLY;

	memset(n, 0, sizeof(*n));
	n->fd = -1;
	if (mock_nand) {
		n->is_mock = true;
		n->fd = open(mock_nand, flags);
		if (n->fd < 0)
			return set_err_errno("open mock nand");
		struct stat st;
		if (fstat(n->fd, &st) < 0 || st.st_size < NAND_RAW_BYTES) {
			close(n->fd);
			n->fd = -1;
			return set_err("mock nand smaller than 34603008");
		}
		return 0;
	}
	char mtd_dev[32];
	if (find_nand_rincon(mtd_dev, sizeof(mtd_dev)) < 0)
		return set_err_plain("nand master missing");
	n->fd = open(mtd_dev, flags);
	if (n->fd < 0)
		return set_err_plain("nand master missing");
	struct mtd_info_user mi;
	if (ioctl(n->fd, MEMGETINFO, &mi) < 0 || mi.size != NAND_MTD_BYTES) {
		close(n->fd);
		n->fd = -1;
		return set_err_plain("nand master missing");
	}
	return 0;
}

static void nand_close(nand_t *n)
{
	if (n->fd >= 0)
		close(n->fd);
	n->fd = -1;
}

static int check_mdp0(nand_t *n, uint8_t mdp0[RAW_SIZE])
{
	if (nand_read_mdp0(n, mdp0) < 0)
		return set_err("read MDP page 0 failed");
	if (get_le32(mdp0) != MDP_MAGIC)
		return set_err("MDP magic missing");
	return 0;
}

typedef struct {
	uint8_t *manifest_txt, *plan_txt, *kernel, *rootfs;
	size_t manifest_len, plan_len, kernel_len, root_len;
	manifest_t manifest;
	plan_t plan;
	const part_t *kern0, *root0, *kern1, *root1;
} payload_t;

static void payload_free(payload_t *pl)
{
	free(pl->manifest_txt);
	free(pl->plan_txt);
	free(pl->kernel);
	free(pl->rootfs);
	memset(pl, 0, sizeof(*pl));
}

static int check_manifest_plan(const uint8_t *manifest_txt, size_t manifest_len,
                               const uint8_t *plan_txt, size_t plan_len,
                               manifest_t *manifest, plan_t *plan)
{
	if (parse_manifest(manifest_txt, manifest_len, manifest) < 0)
		return set_err("invalid manifest.txt");
	if (parse_plan(plan_txt, plan_len, plan) < 0)
		return set_err("invalid partition-plan.txt");
	if (strcmp(manifest->layout, plan->layout) != 0)
		return set_err("layout mismatch");
	char hex[65];
	sha256_buf(plan_txt, plan_len, hex);
	if (strcasecmp(hex, manifest->partition_plan_sha256) != 0)
		return set_err("partition plan sha256 mismatch");
	return 0;
}

/* All payload/plan checks; no NAND access. */
static int payload_load(const char *dir, payload_t *pl)
{
	memset(pl, 0, sizeof(*pl));
	char path_manifest[4096], path_plan[4096], path_kernel[4096], path_root[4096];
	if (join_path(path_manifest, sizeof(path_manifest), dir, "manifest.txt") < 0 ||
	    join_path(path_plan, sizeof(path_plan), dir, "partition-plan.txt") < 0 ||
	    join_path(path_kernel, sizeof(path_kernel), dir, "zp100-uart-kernel.bin") < 0 ||
	    join_path(path_root, sizeof(path_root), dir, "zp100-uart-rootfs.bin") < 0)
		return set_err("payload path too long");

	if (read_file(path_manifest, &pl->manifest_txt, &pl->manifest_len) < 0) {
		set_err("missing manifest.txt");
		goto bad;
	}
	if (read_file(path_plan, &pl->plan_txt, &pl->plan_len) < 0) {
		set_err("missing partition-plan.txt");
		goto bad;
	}
	if (read_file(path_kernel, &pl->kernel, &pl->kernel_len) < 0) {
		set_err("missing zp100-uart-kernel.bin");
		goto bad;
	}
	if (read_file(path_root, &pl->rootfs, &pl->root_len) < 0) {
		set_err("missing zp100-uart-rootfs.bin");
		goto bad;
	}
	if (check_manifest_plan(pl->manifest_txt, pl->manifest_len, pl->plan_txt, pl->plan_len,
	                        &pl->manifest, &pl->plan) < 0)
		goto bad;

	char hex[65];
	sha256_buf(pl->kernel, pl->kernel_len, hex);
	if (pl->kernel_len != pl->manifest.kernel_len ||
	    strcasecmp(hex, pl->manifest.kernel_sha256) != 0) {
		set_err("kernel sha256 mismatch");
		goto bad;
	}
	sha256_buf(pl->rootfs, pl->root_len, hex);
	if (pl->root_len != pl->manifest.root_len ||
	    strcasecmp(hex, pl->manifest.root_sha256) != 0) {
		set_err("rootfs sha256 mismatch");
		goto bad;
	}
	if (pl->plan.kernel_usable < 0 || (int)pl->kernel_len > pl->plan.kernel_usable) {
		set_err("kernel larger than kernel_usable");
		goto bad;
	}
	if (pl->plan.root_usable < 0 || (int)pl->root_len > pl->plan.root_usable) {
		set_err("rootfs larger than root_usable");
		goto bad;
	}

	const plan_t *plan = &pl->plan;
	pl->root0 = find_part_name(plan, "ROOT0");
	pl->kern0 = find_part_name(plan, "KERNEL0");
	pl->root1 = find_part_name(plan, "ROOT1");
	pl->kern1 = find_part_name(plan, "KERNEL1");
	if (!pl->root0 || !pl->kern0 || !pl->root1 || !pl->kern1) {
		/* Fall back to section index pairs from the pulled plan. */
		pl->root0 = find_part_idx(plan, plan->section0[1]);
		pl->kern0 = find_part_idx(plan, plan->section0[0]);
		pl->root1 = find_part_idx(plan, plan->section1[1]);
		pl->kern1 = find_part_idx(plan, plan->section1[0]);
	}
	if (!pl->root0 || !pl->kern0 || !pl->root1 || !pl->kern1 ||
	    pl->kern0->type != PART_TYPE_KERNEL || pl->root0->type != PART_TYPE_ROOT ||
	    pl->kern1->type != PART_TYPE_KERNEL || pl->root1->type != PART_TYPE_ROOT) {
		set_err("partition plan missing KERNEL/ROOT ranges");
		goto bad;
	}
	return 0;
bad:
	payload_free(pl);
	return -1;
}

static int write_table_page(nand_t *n, const plan_t *plan, int table_phys)
{
	uint8_t table_page[PAGE_SIZE];
	uint8_t table_oob[OOB_SIZE];
	encode_ptable(plan, table_page);
	make_oob(TAG_CONT_0, TAG_CONT_1, GEN_INSTALL, table_page, 0, table_oob);
	return nand_write_page(n, table_phys, 0, table_page, table_oob);
}

static int install_on_nand(nand_t *nand, const payload_t *pl)
{
	const plan_t *plan = &pl->plan;
	const manifest_t *manifest = &pl->manifest;
	uint8_t mdp0[RAW_SIZE];
	if (check_mdp0(nand, mdp0) < 0)
		return -1;
	if (nand_scan_bad(nand) < 0)
		return set_err("bad-block scan failed");
	bool bb123_was_bad = nand->bad_map[123] != 0;

	if (!last_block_mapped(nand, plan, pl->kern0) || !last_block_mapped(nand, plan, pl->root0) ||
	    !last_block_mapped(nand, plan, pl->kern1) || !last_block_mapped(nand, plan, pl->root1))
		return set_err("KERNEL/ROOT last logical block has no physical mapping");

	int table_phys = map_logical(nand, plan, 1);
	if (table_phys < 0 || nand_erase_block(nand, table_phys) < 0)
		return set_err("erase logical block 1 failed");
	if (erase_part_blocks(nand, plan, pl->kern0) < 0 ||
	    erase_part_blocks(nand, plan, pl->root0) < 0)
		return set_err("erase KERNEL/ROOT failed");
	if (pl->kern0 != pl->kern1 || pl->root0 != pl->root1) {
		if (erase_part_blocks(nand, plan, pl->kern1) < 0 ||
		    erase_part_blocks(nand, plan, pl->root1) < 0)
			return set_err("erase KERNEL/ROOT failed");
	}
	{
		const part_t *jffs = find_part_name(plan, "JFFS");
		if (jffs && erase_part_blocks(nand, plan, jffs) < 0)
			return set_err("erase JFFS failed");
	}

	install_log("install: write partition table physical block %d", table_phys);
	if (write_table_page(nand, plan, table_phys) < 0)
		return set_err("write partition table failed");

	if (write_partition(nand, plan, pl->root0, pl->rootfs, pl->root_len, false) < 0 ||
	    write_partition(nand, plan, pl->kern0, pl->kernel, pl->kernel_len, true) < 0)
		return set_err("write section 0 failed");
	install_log("install: verify section 0");
	if (verify_partition(nand, plan, pl->root0, pl->root_len, manifest->root_sha256, true) < 0 ||
	    verify_partition(nand, plan, pl->kern0, pl->kernel_len, manifest->kernel_sha256, false) < 0)
		return set_err("section 0 read-back failed");
	if (commit_kernel_last(nand, plan, pl->kern0) < 0)
		return set_err("commit KERNEL0 failed");
	install_log("install: committed %s", pl->kern0->name);

	if (pl->kern0 == pl->kern1 && pl->root0 == pl->root1) {
		install_log("install: one boot slot");
	} else {
		if (write_partition(nand, plan, pl->root1, pl->rootfs, pl->root_len, false) < 0 ||
		    write_partition(nand, plan, pl->kern1, pl->kernel, pl->kernel_len, true) < 0)
			return set_err("write section 1 failed");
		install_log("install: verify section 1");
		if (verify_partition(nand, plan, pl->root1, pl->root_len, manifest->root_sha256, true) < 0 ||
		    verify_partition(nand, plan, pl->kern1, pl->kernel_len, manifest->kernel_sha256, false) < 0)
			return set_err("section 1 read-back failed");
		if (commit_kernel_last(nand, plan, pl->kern1) < 0)
			return set_err("commit KERNEL1 failed");
		install_log("install: committed %s", pl->kern1->name);
	}

	uint8_t mdp0_after[RAW_SIZE];
	if (nand_read_mdp0(nand, mdp0_after) < 0 || memcmp(mdp0, mdp0_after, RAW_SIZE) != 0)
		return set_err("MDP page 0 changed");
	if (bb123_was_bad) {
		uint8_t oob[OOB_SIZE];
		if (nand_read_page(nand, 123, 0, NULL, oob) < 0 || oob[5] == 0xFF)
			return set_err("bad block 123 marker lost");
	}
	return 0;
}

/* Full install of a checked payload directory; shared by one-shot and write-image. */
static int install_from_dir(const char *mock_nand, const char *payload_dir)
{
	payload_t pl;
	if (payload_load(payload_dir, &pl) < 0)
		return -1;

	/* NAND access starts only after payload/plan checks. */
	if (!mock_nand && check_nand_id() < 0) {
		payload_free(&pl);
		return -1;
	}
	nand_t nand;
	if (nand_open(&nand, mock_nand, true) < 0) {
		payload_free(&pl);
		return -1;
	}
	int rc = install_on_nand(&nand, &pl);
	if (rc == 0 && nand.is_mock && fsync(nand.fd) < 0)
		rc = set_err_errno("fsync mock nand");
	nand_close(&nand);
	payload_free(&pl);
	return rc;
}

/* "123,456" ascending, or "none". */
static int format_bad_list(const nand_t *n, char *out, size_t out_sz)
{
	size_t len = 0;
	out[0] = '\0';
	for (int b = 0; b < NBLOCKS; b++) {
		if (!n->bad_map[b])
			continue;
		int w = snprintf(out + len, out_sz - len, "%s%d", len ? "," : "", b);
		if (w < 0 || (size_t)w >= out_sz - len)
			return -1;
		len += (size_t)w;
	}
	if (len == 0)
		snprintf(out, out_sz, "none");
	return 0;
}

#define BAD_LIST_MAX (NBLOCKS * 5 + 8)
#define NAND_RAW_PAGES (NBLOCKS * PAGES_PER_BLOCK)

/* Raw chip image in NAND page order; same byte stream for dump and the write gate. */
typedef struct {
	nand_t *n;
	int page;
	int filled;
	bool read_failed;
	sha256_ctx_t sha;
} dump_ctx_t;

static void dump_init(dump_ctx_t *d, nand_t *n)
{
	memset(d, 0, sizeof(*d));
	d->n = n;
	sha256_init(&d->sha);
}

static int dump_next_page(dump_ctx_t *d, uint8_t raw[RAW_SIZE])
{
	int blk = d->page / PAGES_PER_BLOCK;
	int pg = d->page % PAGES_PER_BLOCK;
	if (nand_read_page(d->n, blk, pg, raw, raw + PAGE_SIZE) < 0) {
		if (!d->n->bad_map[blk]) {
			d->read_failed = true;
			return -1;
		}
		memset(raw, 0xFF, RAW_SIZE);
		d->filled++;
	}
	sha256_update(&d->sha, raw, RAW_SIZE);
	d->page++;
	return 0;
}

static ssize_t dump_produce(void *ctx, uint8_t *buf, size_t cap)
{
	dump_ctx_t *d = ctx;
	size_t n = 0;
	while (n + RAW_SIZE <= cap && d->page < NAND_RAW_PAGES) {
		if (dump_next_page(d, buf + n) < 0)
			return -1;
		n += RAW_SIZE;
	}
	return n ? (ssize_t)n : -1;
}

static void dump_hex(dump_ctx_t *d, char hex[65])
{
	uint8_t digest[32];
	sha256_final(&d->sha, digest);
	sha256_hex(digest, hex);
}

static int nand_image_sha256(nand_t *n, char hex[65])
{
	dump_ctx_t d;
	uint8_t raw[RAW_SIZE];
	dump_init(&d, n);
	while (d.page < NAND_RAW_PAGES) {
		if (dump_next_page(&d, raw) < 0)
			return -1;
	}
	dump_hex(&d, hex);
	return 0;
}

/* Stage-zero handoff block: from FILE, else /dev/mem at STAGE0_HANDOFF_PHYS. */
static int handoff_read_raw(const char *path, uint8_t raw[STAGE0_HANDOFF_SIZE])
{
	if (path) {
		uint8_t *buf = NULL;
		size_t len = 0;
		if (read_file(path, &buf, &len) < 0)
			return set_err_errno("read handoff file");
		if (len < STAGE0_HANDOFF_SIZE) {
			free(buf);
			return set_err("handoff file shorter than %u bytes", STAGE0_HANDOFF_SIZE);
		}
		memcpy(raw, buf, STAGE0_HANDOFF_SIZE);
		free(buf);
		return 0;
	}
	int fd = open("/dev/mem", O_RDONLY | O_SYNC);
	if (fd < 0)
		return set_err_errno("open /dev/mem");
	long pg = sysconf(_SC_PAGESIZE);
	if (pg <= 0)
		pg = 4096;
	off_t base = (off_t)(STAGE0_HANDOFF_PHYS & ~((uint32_t)pg - 1u));
	size_t delta = (size_t)(STAGE0_HANDOFF_PHYS - (uint32_t)base);
	size_t map_len = delta + STAGE0_HANDOFF_SIZE;
	void *m = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, base);
	if (m == MAP_FAILED) {
		close(fd);
		return set_err_errno("mmap handoff");
	}
	const volatile uint8_t *src = (const volatile uint8_t *)m + delta;
	for (size_t i = 0; i < STAGE0_HANDOFF_SIZE; i++)
		raw[i] = src[i];
	munmap(m, map_len);
	close(fd);
	return 0;
}

static int handoff_url(const char *path, char *url, size_t url_sz)
{
	uint8_t raw[STAGE0_HANDOFF_SIZE];
	if (handoff_read_raw(path, raw) < 0)
		return -1;
	uint32_t magic = get_le32(raw + offsetof(struct stage0_handoff, magic));
	uint32_t url_len = get_le32(raw + offsetof(struct stage0_handoff, url_len));
	uint32_t crc = get_le32(raw + offsetof(struct stage0_handoff, crc));
	const uint8_t *u = raw + offsetof(struct stage0_handoff, url);
	if (magic != STAGE0_HANDOFF_MAGIC)
		return set_err("handoff magic 0x%08x invalid", magic);
	if (url_len < 1 || url_len > STAGE0_HANDOFF_URL_MAX - 1 || url_len >= url_sz)
		return set_err("handoff url_len %u invalid", url_len);
	if (crc32(u, url_len) != crc)
		return set_err("handoff crc mismatch");
	if (memchr(u, 0, url_len))
		return set_err("handoff url contains NUL");
	memcpy(url, u, url_len);
	url[url_len] = '\0';
	char host[256];
	int port;
	if (parse_http_url(url, host, sizeof(host), &port) < 0)
		return set_err("handoff url is not http://HOST:PORT/");
	return 0;
}

#define JOB_LINE_MAX  (BAD_LIST_MAX + 1024)
#define JOB_FIELDS    16
#define RESULT_MAX    (BAD_LIST_MAX + 4096)
#define MSG_MAX       256

typedef struct {
	char line[JOB_LINE_MAX];
	const char *key[JOB_FIELDS];
	const char *val[JOB_FIELDS];
	int n;
	unsigned long id;
	const char *action;
} job_t;

typedef struct {
	char buf[RESULT_MAX];
	size_t len;
	bool overflow;
} result_t;

typedef struct {
	const char *mock_nand;
	const char *url;
	bool no_reboot;
	int poll_ms;
	bool want_reboot;
	const job_t *job;
} jobctx_t;

static void res_add(result_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void res_add(result_t *r, const char *fmt, ...)
{
	if (r->overflow)
		return;
	va_list ap;
	va_start(ap, fmt);
	int w = vsnprintf(r->buf + r->len, sizeof(r->buf) - r->len, fmt, ap);
	va_end(ap);
	if (w < 0 || (size_t)w >= sizeof(r->buf) - r->len) {
		r->overflow = true;
		r->buf[r->len] = '\0';
		return;
	}
	r->len += (size_t)w;
}

static const char *job_get(const job_t *j, const char *key)
{
	for (int i = 0; i < j->n; i++) {
		if (strcmp(j->key[i], key) == 0)
			return j->val[i];
	}
	return NULL;
}

static bool body_is_none(const uint8_t *body, size_t len)
{
	while (len > 0 && (body[len - 1] == '\n' || body[len - 1] == '\r'))
		len--;
	return len == 4 && memcmp(body, "none", 4) == 0;
}

static int job_parse(const uint8_t *body, size_t len, job_t *j)
{
	memset(j, 0, sizeof(*j));
	const uint8_t *nl = memchr(body, '\n', len);
	if (nl)
		len = (size_t)(nl - body);
	if (len >= sizeof(j->line) || memchr(body, 0, len))
		return -1;
	memcpy(j->line, body, len);
	j->line[len] = '\0';
	char *save = NULL;
	for (char *tok = strtok_r(j->line, " \t\r", &save); tok; tok = strtok_r(NULL, " \t\r", &save)) {
		char *eq = strchr(tok, '=');
		if (!eq || eq == tok || j->n >= JOB_FIELDS)
			return -1;
		*eq = '\0';
		j->key[j->n] = tok;
		j->val[j->n] = eq + 1;
		j->n++;
	}
	const char *id = job_get(j, "id");
	j->action = job_get(j, "action");
	if (!id || !j->action || !j->action[0] || id[0] < '1' || id[0] > '9')
		return -1;
	char *end = NULL;
	errno = 0;
	j->id = strtoul(id, &end, 10);
	if (errno || !end || *end != '\0' || j->id == 0)
		return -1;
	return 0;
}

static bool valid_upload_name(const char *s)
{
	if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= '0' && s[0] <= '9')))
		return false;
	for (const char *p = s; *p; p++) {
		if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '-'))
			return false;
	}
	return strlen(s) < 128;
}

static int make_job_dir(char *dir, size_t dir_sz)
{
	snprintf(dir, dir_sz, "/tmp/zp100-job-XXXXXX");
	return mkdtemp(dir) ? 0 : set_err_errno("mkdtemp");
}

static void remove_job_dir(const char *dir)
{
	static const char *const names[] = {
		"manifest.txt", "partition-plan.txt", "zp100-uart-kernel.bin", "zp100-uart-rootfs.bin",
	};
	char path[4096];
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (join_path(path, sizeof(path), dir, names[i]) == 0)
			unlink(path);
	}
	rmdir(dir);
}

static int act_nand_id(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	if (c->mock_nand) {
		res_add(r, "nand_id=mock\naccepted=1\n");
		snprintf(msg, msz, "nand id ok");
		return 0;
	}
	char id[16];
	if (read_nand_id(id, sizeof(id)) < 0) {
		res_add(r, "nand_id=missing\naccepted=0\n");
		snprintf(msg, msz, "NAND ID missing");
		return -1;
	}
	int ok = nand_id_accepted(id);
	res_add(r, "nand_id=%s\naccepted=%d\n", id, ok ? 1 : 0);
	snprintf(msg, msz, ok ? "nand id ok" : "NAND ID refused");
	return ok ? 0 : -1;
}

static int act_bad_blocks(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	nand_t n;
	char list[BAD_LIST_MAX];
	if (nand_open(&n, c->mock_nand, false) < 0)
		return -1;
	if (nand_scan_bad(&n) < 0 || format_bad_list(&n, list, sizeof(list)) < 0) {
		nand_close(&n);
		return set_err("bad-block scan failed");
	}
	nand_close(&n);
	res_add(r, "bad_blocks=%s\nngood=%d\n", list, n.ngood);
	snprintf(msg, msz, "bad blocks ok");
	return 0;
}

static int act_read_table(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	nand_t n;
	uint8_t mdp0[RAW_SIZE], page[PAGE_SIZE];
	if (nand_open(&n, c->mock_nand, false) < 0)
		return -1;
	if (nand_read_mdp0(&n, mdp0) < 0) {
		nand_close(&n);
		return set_err("read MDP page 0 failed");
	}
	if (nand_scan_bad(&n) < 0) {
		nand_close(&n);
		return set_err("bad-block scan failed");
	}
	if (n.ngood < 2 || nand_read_page(&n, n.ltop[1], 0, page, NULL) < 0) {
		nand_close(&n);
		return set_err("read table page failed");
	}
	nand_close(&n);
	res_add(r, "mdp_magic=0x%08x\n", get_le32(mdp0));
	res_add(r, "pt_magic=0x%08x\nptf_rel=%u\n", get_le32(page), get_le32(page + 4) & 1u);
	for (int i = 0; i < MAX_PARTS; i++) {
		const uint8_t *e = page + 8 + 12 * i;
		uint32_t type = get_le32(e), start = get_le32(e + 4), nblocks = get_le32(e + 8);
		if (type == 0 && start == 0 && nblocks == 0)
			break;
		res_add(r, "part=%u,%u,%u\n", type, start, nblocks);
	}
	snprintf(msg, msz, "read-table ok");
	return 0;
}

static int act_dump(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	const char *name = job_get(c->job, "name");
	if (!name)
		name = "nand-full-oob.bin";
	if (!valid_upload_name(name))
		return set_err("invalid name");
	nand_t n;
	if (nand_open(&n, c->mock_nand, false) < 0)
		return -1;
	if (nand_scan_bad(&n) < 0) {
		nand_close(&n);
		return set_err("bad-block scan failed");
	}
	char path[256];
	snprintf(path, sizeof(path), "upload?id=%lu&name=%s", c->job->id, name);
	dump_ctx_t d;
	dump_init(&d, &n);
	int rc = http_post(c->url, path, NAND_RAW_BYTES, dump_produce, &d, NULL, NULL);
	nand_close(&n);
	if (d.read_failed)
		return set_err("nand read failed at page %d", d.page);
	if (rc < 0 || d.page != NAND_RAW_PAGES)
		return set_err("upload failed");
	char hex[65];
	dump_hex(&d, hex);
	res_add(r, "bytes=%d\nsha256=%s\n", NAND_RAW_BYTES, hex);
	if (d.filled)
		res_add(r, "filled_pages=%d\n", d.filled);
	snprintf(msg, msz, "dump ok");
	return 0;
}

static int act_verify(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	(void)r;
	char dir[64];
	if (make_job_dir(dir, sizeof(dir)) < 0)
		return -1;
	if (fetch_payload(c->url, dir) < 0) {
		remove_job_dir(dir);
		return set_err("http fetch failed");
	}
	payload_t pl;
	int rc = payload_load(dir, &pl);
	remove_job_dir(dir);
	if (rc < 0)
		return -1;
	nand_t n;
	if (nand_open(&n, c->mock_nand, false) < 0) {
		payload_free(&pl);
		return -1;
	}
	const plan_t *plan = &pl.plan;
	const manifest_t *m = &pl.manifest;
	if (nand_scan_bad(&n) < 0)
		rc = set_err("bad-block scan failed");
	else if (!last_block_mapped(&n, plan, pl.kern0) || !last_block_mapped(&n, plan, pl.root0) ||
	         !last_block_mapped(&n, plan, pl.kern1) || !last_block_mapped(&n, plan, pl.root1))
		rc = set_err("KERNEL/ROOT last logical block has no physical mapping");
	else if (verify_partition(&n, plan, pl.root0, pl.root_len, m->root_sha256, true) < 0 ||
	         verify_partition(&n, plan, pl.kern0, pl.kernel_len, m->kernel_sha256, true) < 0)
		rc = set_err("verify section 0 failed");
	else if (verify_partition(&n, plan, pl.root1, pl.root_len, m->root_sha256, true) < 0 ||
	         verify_partition(&n, plan, pl.kern1, pl.kernel_len, m->kernel_sha256, true) < 0)
		rc = set_err("verify section 1 failed");
	nand_close(&n);
	payload_free(&pl);
	if (rc < 0)
		return -1;
	snprintf(msg, msz, "verify ok");
	return 0;
}

/* Read-only checks; the chip is closed again before any O_RDWR open. */
static int write_gate(jobctx_t *c)
{
	const char *confirm = job_get(c->job, "confirm");
	const char *want_bb = job_get(c->job, "badblocks");
	const char *want_sha = job_get(c->job, "dump_sha256");
	if (!confirm || strcmp(confirm, "WRITE-NAND") != 0)
		return set_err("write refused: confirm=WRITE-NAND required");
	if (!c->mock_nand && check_nand_id() < 0)
		return set_err("write refused: NAND ID not accepted");
	if (!want_bb)
		return set_err("write refused: badblocks= required");
	if (!want_sha)
		return set_err("write refused: dump_sha256= required");

	nand_t n;
	char list[BAD_LIST_MAX];
	char hex[65];
	if (nand_open(&n, c->mock_nand, false) < 0)
		return -1;
	if (nand_scan_bad(&n) < 0 || format_bad_list(&n, list, sizeof(list)) < 0) {
		nand_close(&n);
		return set_err("write refused: bad-block scan failed");
	}
	if (strcmp(list, want_bb) != 0) {
		nand_close(&n);
		return set_err("write refused: badblocks mismatch got %s", list);
	}
	printf("install: bad blocks %s\n", list);
	printf("install: reading NAND for dump sha256\n");
	fflush(stdout);
	if (nand_image_sha256(&n, hex) < 0) {
		nand_close(&n);
		return set_err("write refused: nand read failed");
	}
	nand_close(&n);
	if (strcasecmp(hex, want_sha) != 0)
		return set_err("write refused: dump_sha256 mismatch got %s", hex);
	printf("install: dump sha256 ok\n");
	fflush(stdout);
	return 0;
}

static int act_write_image(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	(void)r;
	if (write_gate(c) < 0)
		return -1;
	char dir[64];
	if (make_job_dir(dir, sizeof(dir)) < 0)
		return -1;
	if (fetch_payload(c->url, dir) < 0) {
		remove_job_dir(dir);
		return set_err("http fetch failed");
	}
	int rc = install_from_dir(c->mock_nand, dir);
	remove_job_dir(dir);
	if (rc < 0)
		return -1;
	printf("install ok\n");
	fflush(stdout);
	const char *rb = job_get(c->job, "reboot");
	if (rb && strcmp(rb, "1") == 0)
		c->want_reboot = true;
	snprintf(msg, msz, "install ok");
	return 0;
}

static int act_repartition(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	(void)r;
	if (write_gate(c) < 0)
		return -1;
	char dir[64];
	if (make_job_dir(dir, sizeof(dir)) < 0)
		return -1;
	char path_manifest[4096], path_plan[4096];
	uint8_t *manifest_txt = NULL, *plan_txt = NULL;
	size_t manifest_len = 0, plan_len = 0;
	manifest_t manifest;
	plan_t plan;
	int rc = 0;
	if (fetch_named(c->url, dir, "manifest.txt") < 0 ||
	    fetch_named(c->url, dir, "partition-plan.txt") < 0)
		rc = set_err("http fetch failed");
	else if (join_path(path_manifest, sizeof(path_manifest), dir, "manifest.txt") < 0 ||
	         join_path(path_plan, sizeof(path_plan), dir, "partition-plan.txt") < 0)
		rc = set_err("payload path too long");
	else if (read_file(path_manifest, &manifest_txt, &manifest_len) < 0)
		rc = set_err("missing manifest.txt");
	else if (read_file(path_plan, &plan_txt, &plan_len) < 0)
		rc = set_err("missing partition-plan.txt");
	else
		rc = check_manifest_plan(manifest_txt, manifest_len, plan_txt, plan_len, &manifest, &plan);
	remove_job_dir(dir);
	free(manifest_txt);
	free(plan_txt);
	if (rc < 0)
		return -1;

	nand_t n;
	uint8_t mdp0[RAW_SIZE], mdp0_after[RAW_SIZE];
	uint8_t bad_before[NBLOCKS];
	if (nand_open(&n, c->mock_nand, true) < 0)
		return -1;
	int table_phys = -1;
	if (check_mdp0(&n, mdp0) < 0)
		rc = -1;
	else if (nand_scan_bad(&n) < 0)
		rc = set_err("bad-block scan failed");
	else if ((table_phys = map_logical(&n, &plan, 1)) < 0 || nand_erase_block(&n, table_phys) < 0)
		rc = set_err("erase logical block 1 failed");
	else if (write_table_page(&n, &plan, table_phys) < 0)
		rc = set_err("write partition table failed");
	else if (nand_read_mdp0(&n, mdp0_after) < 0 || memcmp(mdp0, mdp0_after, RAW_SIZE) != 0)
		rc = set_err("MDP page 0 changed");
	if (rc == 0) {
		memcpy(bad_before, n.bad_map, sizeof(bad_before));
		if (nand_scan_bad(&n) < 0 || memcmp(bad_before, n.bad_map, sizeof(bad_before)) != 0)
			rc = set_err("bad-block markers changed");
	}
	if (rc == 0 && n.is_mock && fsync(n.fd) < 0)
		rc = set_err_errno("fsync mock nand");
	nand_close(&n);
	if (rc < 0)
		return -1;
	snprintf(msg, msz, "repartition ok");
	return 0;
}

static int act_reboot(jobctx_t *c, result_t *r, char *msg, size_t msz)
{
	(void)r;
	c->want_reboot = true;
	snprintf(msg, msz, "rebooting");
	return 0;
}

typedef int (*job_action_fn)(jobctx_t *c, result_t *r, char *msg, size_t msz);

static const struct {
	const char *name;
	job_action_fn fn;
} job_actions[] = {
	{ "nand-id", act_nand_id },
	{ "bad-blocks", act_bad_blocks },
	{ "read-table", act_read_table },
	{ "dump", act_dump },
	{ "verify", act_verify },
	{ "repartition", act_repartition },
	{ "write-image", act_write_image },
	{ "reboot", act_reboot },
};

/* Returns a malloc'd result body. */
static char *job_run(jobctx_t *c, const job_t *job, size_t *out_len)
{
	static result_t extra;
	char msg[MSG_MAX];
	job_action_fn fn = NULL;
	int rc;

	memset(&extra, 0, sizeof(extra));
	c->job = job;
	c->want_reboot = false;
	msg[0] = '\0';
	for (size_t i = 0; i < sizeof(job_actions) / sizeof(job_actions[0]); i++) {
		if (strcmp(job_actions[i].name, job->action) == 0)
			fn = job_actions[i].fn;
	}
	if (!fn) {
		rc = -1;
		snprintf(msg, sizeof(msg), "unknown action");
	} else {
		g_err[0] = '\0';
		rc = fn(c, &extra, msg, sizeof(msg));
		if (rc < 0 && !msg[0])
			snprintf(msg, sizeof(msg), "%s", g_err[0] ? g_err : "failed");
	}
	if (extra.overflow) {
		rc = -1;
		snprintf(msg, sizeof(msg), "result too large");
		extra.len = 0;
		extra.buf[0] = '\0';
	}
	if (rc < 0)
		c->want_reboot = false;

	size_t cap = extra.len + MSG_MAX + 64;
	char *body = malloc(cap);
	if (!body)
		return NULL;
	int w = snprintf(body, cap, "status=%s\nmessage=%s\n%s", rc == 0 ? "ok" : "error", msg,
	                 extra.buf);
	if (w < 0 || (size_t)w >= cap) {
		free(body);
		return NULL;
	}
	printf("job %lu %s: %s\n", job->id, job->action, msg);
	fflush(stdout);
	*out_len = (size_t)w;
	return body;
}

static int post_result(const jobctx_t *c, unsigned long id, const char *body, size_t len)
{
	char path[64];
	mem_body_t m = { (const uint8_t *)body, len, 0 };
	snprintf(path, sizeof(path), "result?id=%lu", id);
	return http_post(c->url, path, len, mem_body_produce, &m, NULL, NULL);
}

static int job_loop(jobctx_t *c, int max_jobs)
{
	static job_t job;
	unsigned long last_id = 0;
	char *last_body = NULL;
	size_t last_len = 0;
	int done = 0;

	while (host_ready(c->url) < 0)
		sleep_ms(c->poll_ms);
	printf("installer jobs ready\n");
	fflush(stdout);

	for (;;) {
		if (max_jobs > 0 && done >= max_jobs) {
			free(last_body);
			return 0;
		}
		uint8_t *body = NULL;
		size_t len = 0;
		if (http_get(c->url, "job", &body, &len) < 0) {
			sleep_ms(c->poll_ms);
			continue;
		}
		if (body_is_none(body, len)) {
			free(body);
			sleep_ms(c->poll_ms);
			continue;
		}
		int pr = job_parse(body, len, &job);
		free(body);
		if (pr < 0) {
			fprintf(stderr, "zp100-install: invalid job line\n");
			sleep_ms(c->poll_ms);
			continue;
		}
		if (last_body && job.id == last_id) {
			if (post_result(c, last_id, last_body, last_len) < 0)
				fprintf(stderr, "zp100-install: post result %lu failed\n", last_id);
			sleep_ms(c->poll_ms);
			continue;
		}
		size_t rlen = 0;
		char *rbody = job_run(c, &job, &rlen);
		if (!rbody) {
			free(last_body);
			return fail("out of memory");
		}
		free(last_body);
		last_body = rbody;
		last_len = rlen;
		last_id = job.id;
		done++;
		if (post_result(c, last_id, last_body, last_len) < 0)
			fprintf(stderr, "zp100-install: post result %lu failed\n", last_id);
		if (c->want_reboot) {
			if (c->mock_nand || c->no_reboot) {
				printf("reboot skipped\n");
				fflush(stdout);
			} else {
				sync();
				if (reboot(RB_AUTOBOOT) < 0)
					fprintf(stderr, "zp100-install: reboot: %s\n", strerror(errno));
			}
		}
	}
}

static int parse_int_arg(const char *s, int lo, int hi, int *out)
{
	char *end = NULL;
	errno = 0;
	long v = strtol(s, &end, 10);
	if (errno || !end || *end != '\0' || end == s || v < lo || v > hi)
		return -1;
	*out = (int)v;
	return 0;
}

#define USAGE "usage: zp100-install [--mock-nand FILE] [--payload DIR|--host URL] [--no-reboot]" \
              " [--jobs] [--handoff FILE] [--max-jobs N] [--poll-ms N]"

static int print_ip(void)
{
	if (bring_up_eth0() < 0)
		return fail("eth0 dhcp failed");
	char ip[INET_ADDRSTRLEN];
	if (eth0_ipv4(ip, sizeof(ip)) < 0)
		return fail("eth0 address missing");
	printf("installer ip %s\n", ip);
	fflush(stdout);
	return 0;
}

int main(int argc, char **argv)
{
	const char *mock_nand = NULL;
	const char *payload_dir = NULL;
	const char *host_url = NULL;
	const char *handoff_path = NULL;
	bool no_reboot = false;
	bool jobs = false;
	int max_jobs = 0;
	int poll_ms = 2000;
	char fetched_dir[] = "/tmp/zp100-install-payload";
	char hw_url[MAX_LINE];

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--mock-nand") == 0 && i + 1 < argc) {
			mock_nand = argv[++i];
		} else if (strcmp(argv[i], "--payload") == 0 && i + 1 < argc) {
			payload_dir = argv[++i];
		} else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
			host_url = argv[++i];
		} else if (strcmp(argv[i], "--no-reboot") == 0) {
			no_reboot = true;
		} else if (strcmp(argv[i], "--jobs") == 0) {
			jobs = true;
		} else if (strcmp(argv[i], "--handoff") == 0 && i + 1 < argc) {
			handoff_path = argv[++i];
		} else if (strcmp(argv[i], "--max-jobs") == 0 && i + 1 < argc) {
			if (parse_int_arg(argv[++i], 0, 1000000, &max_jobs) < 0)
				return fail(USAGE);
		} else if (strcmp(argv[i], "--poll-ms") == 0 && i + 1 < argc) {
			if (parse_int_arg(argv[++i], 1, 600000, &poll_ms) < 0)
				return fail(USAGE);
		} else {
			return fail(USAGE);
		}
	}

	if (!mock_nand && !host_url && !payload_dir)
		jobs = true;

	if (jobs) {
		if (payload_dir)
			return fail("--payload is not used with --jobs");
		if (mock_nand && !host_url && !handoff_path)
			return fail("usage: zp100-install --mock-nand FILE --jobs --host URL|--handoff FILE");
		if (!mock_nand && print_ip() != 0)
			return 1;
		char url[STAGE0_HANDOFF_URL_MAX];
		const char *src = NULL;
		if (handoff_path || (!mock_nand && !host_url)) {
			if (handoff_url(handoff_path, url, sizeof(url)) == 0) {
				host_url = url;
				src = "stage0";
			} else {
				fprintf(stderr, "zp100-install: stage0 handoff unusable: %s\n", g_err);
			}
		}
		if (!src && host_url) {
			src = "cli";
		} else if (!src && !mock_nand) {
			if (read_host_line(hw_url, sizeof(hw_url)) < 0)
				return fail("expected host http://HOST:PORT/");
			host_url = hw_url;
			src = "uart";
		} else if (!src) {
			return fail("no host URL: stage0 handoff invalid and no --host");
		}
		char host[256];
		int port;
		if (parse_http_url(host_url, host, sizeof(host), &port) < 0)
			return fail("host URL must be http://HOST:PORT/");
		printf("installer host %s (from %s)\n", host_url, src);
		fflush(stdout);
		jobctx_t ctx;
		memset(&ctx, 0, sizeof(ctx));
		ctx.mock_nand = mock_nand;
		ctx.url = host_url;
		ctx.no_reboot = no_reboot;
		ctx.poll_ms = poll_ms;
		return job_loop(&ctx, max_jobs);
	}

	if (mock_nand) {
		if ((!payload_dir && !host_url) || (payload_dir && host_url))
			return fail("usage: zp100-install --mock-nand FILE --payload DIR|--host URL --no-reboot");
		if (host_url) {
			if (strncmp(host_url, "http://", 7) != 0)
				return fail("host URL must be http://");
			if (host_ready(host_url) < 0)
				return fail("host not ready");
			if (fetch_payload(host_url, fetched_dir) < 0)
				return fail("http fetch failed");
			payload_dir = fetched_dir;
		}
	} else if (!payload_dir) {
		if (print_ip() != 0)
			return 1;
		if (!host_url) {
			if (read_host_line(hw_url, sizeof(hw_url)) < 0)
				return fail("expected host http://HOST:PORT/");
			host_url = hw_url;
		}
		if (host_ready(host_url) < 0)
			return fail("host not ready");
		snprintf(fetched_dir, sizeof(fetched_dir), "/tmp/payload");
		if (fetch_payload(host_url, fetched_dir) < 0)
			return fail("http fetch failed");
		payload_dir = fetched_dir;
	}

	if (install_from_dir(mock_nand, payload_dir) < 0)
		return report_err();

	printf("install ok\n");
	fflush(stdout);
	if (!mock_nand && !no_reboot) {
		sync();
		if (reboot(RB_AUTOBOOT) < 0)
			return fail_errno("reboot");
	}
	return 0;
}
