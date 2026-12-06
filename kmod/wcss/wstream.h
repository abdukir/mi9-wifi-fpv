// wstream.h - continuous-ish raw I/Q capture from the WCN3990 PHY debug bus (PHYDBG2AXI, mode 0x1245)
//
// How a burst is made: the capture config is written over retention table 3 (CE7 DMA into the MSA region),
// then an RX chainmask change (WMI pdev set_param) makes the firmware replay that table: the PHYDBG2AXI
// engine streams 16-byte beats (3 complex samples each, 120 MS/s) to IOVA alias.txt, a 64 MB SMMU alias
// that maps 4x onto a 16 MB ring at buffer+16 MB. The firmware saves live registers back into the table on
// every replay, so each burst needs a fresh injection. One burst = AXI length (max 64 MB = ~101 ms).
//
// The reader tracks 64 KB blocks with a 16-byte sentinel at each block's end (written through the uncached
// view); a block is complete when its sentinel was overwritten. Data is read through a cacheable view of the
// same pages after invalidating (dc civac), which is ~8x faster than reading the uncached mapping.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ws_info { uint64_t buf_size, buf_iova, buf_phys0; };
#define WS_IOC_INFO _IOR('W', 3, struct ws_info)
struct ws_wmi { uint32_t cmd_id; uint32_t len; uint8_t data[1024]; };
#define WS_IOC_WMI _IOW('W', 6, struct ws_wmi)

#define WS_RING_OFF 0x1000000u
#define WS_RING_LEN 0x1000000u
#define WS_BLK 0x10000u
#define WS_NBLK (WS_RING_LEN / WS_BLK)
#define WS_SENT 0x5a5aa5a5u

typedef struct {
	int fd;
	uint8_t *u;   /* uncached view of the whole buffer */
	const uint8_t *c;  /* cacheable view (read only) */
	uint64_t iova, size;
	uint32_t alias;   /* capture target IOVA */
	uint32_t axi1;    /* AXI_1: length in KB | 0x1f0000 */
	uint32_t ctl1;    /* PHY debug select/mode */
	unsigned mask;    /* next chainmask to send */
	unsigned m1, m2;  /* the two chainmasks to alternate between */
} ws_t;

static inline double ws_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static inline uint32_t ws_rr(ws_t *w, uint32_t o) { uint32_t v = 0xdeadbeef; if (pread(w->fd, &v, 4, o) != 4) v = 0xdeadbeef; return v; }
static inline void ws_ww(ws_t *w, uint32_t o, uint32_t v) { if (pwrite(w->fd, &v, 4, o) != 4) perror("ws pwrite"); }

/* ---- CE7 DMA (the same ring layout as the ce tool: rings at buffer+0/+0x1000, data at +0x2000) ---- */
#define WS_CE7 (0x240000 + 7 * 0x1000)
enum { WS_SR_BA_LOW = 0x00, WS_SR_BA_HIGH = 0x04, WS_SR_SIZE = 0x08, WS_DR_BA_LOW = 0x0c, WS_DR_BA_HIGH = 0x10,
       WS_DR_SIZE = 0x14, WS_CTRL1 = 0x18, WS_HOST_IE = 0x2c, WS_MISC_IE = 0x34, WS_SRC_WR = 0x3c, WS_DST_WR = 0x40,
       WS_SRRI = 0x44, WS_DRRI = 0x48 };
#define WS_NENT 16

static inline int ws_ce_copy(ws_t *w, uint64_t src, uint64_t dst, uint32_t n) {
	uint32_t b = WS_CE7;
	if (ws_rr(w, b + WS_SR_BA_LOW) != (uint32_t)w->iova || ws_rr(w, b + WS_DR_BA_LOW) != (uint32_t)(w->iova + 0x1000)) {
		memset(w->u, 0, 0x2000);
		ws_ww(w, b + WS_SR_BA_LOW, (uint32_t)w->iova);
		ws_ww(w, b + WS_SR_BA_HIGH, (uint32_t)(w->iova >> 32) & 0x1f);
		ws_ww(w, b + WS_SR_SIZE, WS_NENT);
		ws_ww(w, b + WS_DR_BA_LOW, (uint32_t)(w->iova + 0x1000));
		ws_ww(w, b + WS_DR_BA_HIGH, (uint32_t)((w->iova + 0x1000) >> 32) & 0x1f);
		ws_ww(w, b + WS_DR_SIZE, WS_NENT);
		ws_ww(w, b + WS_CTRL1, 0x00080000 | 0xffff);
		ws_ww(w, b + WS_HOST_IE, 0);
		ws_ww(w, b + WS_MISC_IE, 0);
	}
	uint32_t sw = ws_rr(w, b + WS_SRC_WR) % WS_NENT, dw = ws_rr(w, b + WS_DST_WR) % WS_NENT;
	volatile uint32_t *sd = (volatile uint32_t *)(w->u + 16 * sw), *dd = (volatile uint32_t *)(w->u + 0x1000 + 16 * dw);
	uint32_t fl = (1 << 10) | (1 << 11) | (1 << 12);
	dd[0] = (uint32_t)dst; dd[1] = ((dst >> 32) & 0x1f) | fl; dd[2] = 0; dd[3] = 0;
	sd[0] = (uint32_t)src; sd[1] = ((src >> 32) & 0x1f) | fl; sd[2] = n & 0xffff; sd[3] = 0;
	__sync_synchronize();
	uint32_t srri0 = ws_rr(w, b + WS_SRRI);
	ws_ww(w, b + WS_DST_WR, (dw + 1) % WS_NENT);
	ws_ww(w, b + WS_SRC_WR, (sw + 1) % WS_NENT);
	double t0 = ws_now();
	while (ws_now() - t0 < 0.2)
		if (ws_rr(w, b + WS_SRRI) != srri0 && ws_rr(w, b + WS_DRRI) == (dw + 1) % WS_NENT) return 0;
	fprintf(stderr, "ws: CE7 copy timeout\n");
	return -1;
}

/* write the capture config over retention table 3 (PA 0x8bc0a1c0), 24 pairs */
static inline int ws_inject(ws_t *w) {
	const uint32_t t[] = {
		0x30342c, 0xb802, 0x3405c8, 0xf, 0x2500dc, 0, 0x340608, 0, 0x2500a0, 0xe2, 0x250098, 0xe2,
		0x3405cc, 0, 0x2500d4, w->alias, 0x2500d8, w->axi1, 0x2500dc, 0x3d, 0x2500e0, 0x10,
		0x3405c8, w->ctl1, 0x340608, 2, 0x340608, 0x70000002 };
	uint32_t *d = (uint32_t *)(w->u + 0x2000);
	int n = 0;
	/* optional extra pairs written first (env WS_PRE="addr val ...") */
	const char *pre = getenv("WS_PRE");
	if (pre) { char *e; while (n < 20) { unsigned long v = strtoul(pre, &e, 0); if (e == pre) break; d[n++] = (uint32_t)v; pre = e; } n &= ~1; }
	memcpy(d + n, t, sizeof t);
	n += sizeof t / sizeof t[0];
	if (n > 48) n = 48;
	for (int k = n; k < 48; k += 2) { d[k] = d[n - 2]; d[k + 1] = d[n - 1]; }
	__sync_synchronize();
	return ws_ce_copy(w, w->iova + 0x2000, 0x108bc0a1c0ULL, 48 * 4);
}

/* Put the firmware's own table 3 back (24 PHY1 pairs as dumped on ch149). Do this before anything makes the
 * firmware start a vdev (link down/up + set channel): with our capture entries in the table, its calibration
 * capture is hijacked, vdev start times out (EAGAIN/ETIMEDOUT) and the firmware asserts. Only while wlan0 is up. */
static inline int ws_restore_table3(ws_t *w) {
	static const uint32_t t[48] = {
		0x3c631c, 0x14, 0x380170, 0x80020, 0x385644, 0xdb7, 0x380288, 0, 0x3801b4, 0xc9b0603, 0x3801b8, 0,
		0x3801a0, 0xc40fff, 0x3c0574, 0x20, 0x38564c, 0, 0x3e0130, 1, 0x3c6598, 0, 0x3c659c, 0x11050100,
		0x3c65a0, 0xab94602e, 0x3c6594, 0x3440, 0x3822a4, 0, 0x3822a8, 0, 0x38229c, 0x3f21000, 0x3855c0, 1,
		0x3c0638, 0x100000, 0x3c05d8, 0x60522900, 0x3c0530, 0, 0x3c0540, 0, 0x3c0550, 0, 0x3c1800, 0 };
	memcpy(w->u + 0x2000, t, sizeof t);
	__sync_synchronize();
	return ws_ce_copy(w, w->iova + 0x2000, 0x108bc0a1c0ULL, sizeof t);
}

/* RX chainmask change: makes the firmware replay the PHY1 retention tables. Blocks ~25-30 ms. */
static inline int ws_set_rxmask(ws_t *w, uint32_t v) {
	struct ws_wmi m; memset(&m, 0, sizeof m);
	uint32_t *p = (uint32_t *)m.data;
	m.cmd_id = 0x4003; p[0] = (82u << 16) | 12; p[1] = 0; p[2] = 0x2; p[3] = v; m.len = 16;
	return ioctl(w->fd, WS_IOC_WMI, &m);
}

static inline int ws_trigger(ws_t *w) {
	if (ws_inject(w)) return -1;
	int r = ws_set_rxmask(w, w->mask);
	w->mask = w->mask == w->m1 ? w->m2 : w->m1;
	return r;
}

static inline int ws_open(ws_t *w, uint32_t len_kb) {
	memset(w, 0, sizeof *w);
	w->fd = open("/dev/wcss", O_RDWR);
	if (w->fd < 0) { perror("/dev/wcss"); return -1; }
	struct ws_info i; memset(&i, 0, sizeof i);
	if (ioctl(w->fd, WS_IOC_INFO, &i) || i.buf_size < WS_RING_OFF + WS_RING_LEN) { fprintf(stderr, "ws: no 32 MB buffer (run setup.sh)\n"); return -1; }
	w->iova = i.buf_iova; w->size = i.buf_size;
	w->u = (uint8_t *)mmap(NULL, i.buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, w->fd, 0);
	w->c = (const uint8_t *)mmap(NULL, i.buf_size, PROT_READ, MAP_SHARED, w->fd, 2UL << 30);
	if (w->u == MAP_FAILED || w->c == MAP_FAILED) { perror("ws mmap"); return -1; }
	FILE *f = fopen("/data/local/tmp/alias.txt", "r");
	unsigned a = 0;
	if (!f || fscanf(f, "%x", &a) != 1) { fprintf(stderr, "ws: no alias.txt\n"); return -1; }
	fclose(f);
	w->alias = a;
	if (len_kb < 1 || len_kb > 0xffff) len_kb = 0xffff;
	w->axi1 = 0x001f0000 | len_kb;
	w->ctl1 = 0x1245;
	w->m1 = getenv("WS_M1") ? strtoul(getenv("WS_M1"), 0, 0) : 1;
	w->m2 = getenv("WS_M2") ? strtoul(getenv("WS_M2"), 0, 0) : 3;
	w->mask = w->m1;
	return 0;
}

static inline volatile uint32_t *ws_sent(ws_t *w, unsigned k) { return (volatile uint32_t *)(w->u + WS_RING_OFF + (k + 1) * WS_BLK - 16); }
/* arm block k: the sentinel in the last 16 B of each 1 KB piece (the last one doubles as the block's "done" mark),
   so the part of a block written before a capture stopped can be measured (ws_written) */
#define WS_PIECE 0x400u
static inline void ws_arm(ws_t *w, unsigned k) {
	volatile uint32_t *b = (volatile uint32_t *)(w->u + WS_RING_OFF + (size_t)k * WS_BLK);
	for (unsigned o = WS_PIECE - 16; o < WS_BLK; o += WS_PIECE) { volatile uint32_t *s = b + o / 4; s[0] = WS_SENT; s[1] = WS_SENT; s[2] = WS_SENT; s[3] = WS_SENT; }
}
/* bytes of block k written so far (whole 1 KB pieces from the start, sentinel overwritten) */
static inline uint32_t ws_written(ws_t *w, unsigned k) {
	volatile uint32_t *b = (volatile uint32_t *)(w->u + WS_RING_OFF + (size_t)k * WS_BLK);
	uint32_t o = 0;
	while (o < WS_BLK) { volatile uint32_t *s = b + (o + WS_PIECE - 16) / 4; if (s[0] == WS_SENT && s[3] == WS_SENT) break; o += WS_PIECE; }
	return o;
}
static inline int ws_done(ws_t *w, unsigned k) { volatile uint32_t *s = ws_sent(w, k); return s[0] != WS_SENT || s[3] != WS_SENT; }
static inline void ws_arm_all(ws_t *w) { for (unsigned k = 0; k < WS_NBLK; k++) ws_arm(w, k); __sync_synchronize(); }

/* the cacheable view of block k, invalidated: valid until the hardware writes it again */
static inline const uint8_t *ws_block(ws_t *w, unsigned k) {
	const uint8_t *p = w->c + WS_RING_OFF + (size_t)k * WS_BLK;
#ifdef __aarch64__
	for (size_t l = 0; l < WS_BLK; l += 64) __asm__ volatile("dc civac, %0" :: "r"(p + l) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
#endif
	return p;
}

#ifdef __cplusplus
}
#endif
