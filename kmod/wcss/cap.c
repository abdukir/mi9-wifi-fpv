// cap - manage the wcss.ko DMA buffer used as PHYDBG2AXI capture target (SMMU/IOVA path, hi=0)
//   cap alloc SIZE          allocate SIZE bytes (frees old buffer), print iova
//   cap info                print size/iova
//   cap fill PAT            fill whole buffer with 32-bit PAT
//   cap scan OFF PAT        summary: how much of [OFF..end) differs from PAT, first/last changed offset
//   cap dump OFF LEN FILE   copy buffer bytes to FILE
//   cap alias IOVA LEN RINGOFF RINGLEN   map IOVA..+LEN repeatedly onto buffer[RINGOFF..+RINGLEN) (SMMU)
//   cap unalias
// The first 1 MB is shared with the ce tool (rings + bounce data); capture region starts at +1 MB.
// build: aarch64-linux-gnu-gcc -O2 -static -o cap cap.c
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>

struct wcss_info { uint64_t buf_size, buf_iova, buf_phys0; };
#define WCSS_IOC_ALLOC _IOWR('W', 1, uint64_t)
#define WCSS_IOC_INFO _IOR('W', 3, struct wcss_info)
#define WCSS_IOC_FILL _IOW('W', 4, uint32_t)
struct wcss_alias { uint64_t iova, len, ring_off, ring_len; };
#define WCSS_IOC_ALIAS _IOWR('W', 8, struct wcss_alias)
#define WCSS_IOC_UNALIAS _IO('W', 9)

static uint64_t num(const char *s) { return strtoull(s, NULL, 0); }

int main(int argc, char **argv) {
	if (argc < 2) { fprintf(stderr, "cap alloc|info|fill|scan|dump ...\n"); return 1; }
	int fd = open("/dev/wcss", O_RDWR);
	if (fd < 0) { perror("/dev/wcss"); return 1; }
	struct wcss_info i; memset(&i, 0, sizeof i);
	if (!strcmp(argv[1], "alloc")) {
		uint64_t v = num(argv[2]);
		if (ioctl(fd, WCSS_IOC_ALLOC, &v)) { perror("alloc"); return 1; }
	}
	if (!strcmp(argv[1], "fill")) {
		if (ioctl(fd, WCSS_IOC_FILL, (unsigned long)(uint32_t)num(argv[2]))) { perror("fill"); return 1; }
	}
	if (!strcmp(argv[1], "alias")) {
		struct wcss_alias a = { num(argv[2]), num(argv[3]), num(argv[4]), num(argv[5]) };
		if (ioctl(fd, WCSS_IOC_ALIAS, &a)) { perror("alias"); return 1; }
		printf("alias iova %#llx len %#llx\n", (unsigned long long)a.iova, (unsigned long long)a.len);
		return 0;
	}
	if (!strcmp(argv[1], "unalias")) { if (ioctl(fd, WCSS_IOC_UNALIAS)) { perror("unalias"); return 1; } return 0; }
	ioctl(fd, WCSS_IOC_INFO, &i);
	if (!strcmp(argv[1], "alloc") || !strcmp(argv[1], "info")) {
		printf("size %#llx iova %#llx\n", (unsigned long long)i.buf_size, (unsigned long long)i.buf_iova);
		return 0;
	}
	if (!i.buf_size) { fprintf(stderr, "no buffer\n"); return 1; }
	uint8_t *b = mmap(NULL, i.buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (b == MAP_FAILED) { perror("mmap"); return 1; }
	if (!strcmp(argv[1], "scan")) {
		uint64_t off = num(argv[2]); uint32_t pat = (uint32_t)num(argv[3]);
		uint32_t *w = (uint32_t *)(b + off); uint64_t n = (i.buf_size - off) / 4, ch = 0, first = ~0ULL, last = 0;
		for (uint64_t k = 0; k < n; k++)
			if (w[k] != pat) { ch++; if (first == ~0ULL) first = k; last = k; }
		if (!ch) printf("unchanged\n");
		else printf("changed words %llu, first +%#llx last +%#llx\n", (unsigned long long)ch,
		            (unsigned long long)(first * 4), (unsigned long long)(last * 4));
	} else if (!strcmp(argv[1], "watch")) {
		// watch OFF LEN PAT SECS FILE: poll [OFF,OFF+LEN) for words != PAT; on first change wait 2 ms, save the
		// region to FILE (fsync'd, survives a following SoC reset) and log progress lines (also fsync'd) to FILE.log
		uint64_t off = num(argv[2]), len = num(argv[3]); uint32_t pat = (uint32_t)num(argv[4]);
		double secs = atof(argv[5]); const char *fn = argv[6];
		char lfn[256]; snprintf(lfn, sizeof lfn, "%s.log", fn);
		int lf = open(lfn, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		volatile uint32_t *w = (volatile uint32_t *)(b + off); uint64_t n = len / 4;
		struct timespec t0, t; clock_gettime(CLOCK_MONOTONIC, &t0);
		int saved = 0; uint64_t prev = 0;
		for (;;) {
			clock_gettime(CLOCK_MONOTONIC, &t);
			double el = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) * 1e-9;
			if (el > secs) break;
			uint64_t ch = 0;
			for (uint64_t k = 0; k < n; k += 16) ch += w[k] != pat; // sample every 64 bytes
			if (ch != prev) {
				char line[128]; int m = snprintf(line, sizeof line, "%.4f changed64 %llu\n", el, (unsigned long long)ch);
				write(lf, line, m); fsync(lf); prev = ch;
			}
			if (ch && !saved) {
				struct timespec d = { 0, 2000000 }; nanosleep(&d, 0);
				int of = open(fn, O_WRONLY | O_CREAT | O_TRUNC, 0644);
				write(of, b + off, len); fsync(of); close(of); saved = 1;
				write(lf, "saved\n", 6); fsync(lf);
			}
			struct timespec d = { 0, 5000000 }; nanosleep(&d, 0);
		}
		close(lf);
	} else if (!strcmp(argv[1], "rate")) {
		// rate OFF STEP COUNT PAT SECS: busy-poll words at OFF+k*STEP; print time (us) each first differs from PAT
		uint64_t off = num(argv[2]), step = num(argv[3]); int cnt = (int)num(argv[4]); uint32_t pat = (uint32_t)num(argv[5]);
		double secs = atof(argv[6]);
		double tm[256]; int got = 0; if (cnt > 256) cnt = 256;
		for (int k = 0; k < cnt; k++) tm[k] = -1;
		struct timespec t0, t; clock_gettime(CLOCK_MONOTONIC, &t0);
		while (got < cnt) {
			clock_gettime(CLOCK_MONOTONIC, &t);
			double el = (t.tv_sec - t0.tv_sec) * 1e6 + (t.tv_nsec - t0.tv_nsec) * 1e-3;
			if (el > secs * 1e6) break;
			for (int k = 0; k < cnt; k++)
				if (tm[k] < 0 && *(volatile uint32_t *)(b + off + k * step) != pat) { tm[k] = el; got++; }
		}
		for (int k = 0; k < cnt; k++) printf("+%#llx %.1f\n", (unsigned long long)(off + k * step), tm[k]);
	} else if (!strcmp(argv[1], "track")) {
		// track OFF STEP COUNT SECS: busy-poll words; per probe print number of value changes, first/last change (us)
		uint64_t off = num(argv[2]), step = num(argv[3]); int cnt = (int)num(argv[4]); double secs = atof(argv[5]);
		if (cnt > 256) cnt = 256;
		uint32_t last[256]; int nch[256]; double t1[256], t2[256];
		for (int k = 0; k < cnt; k++) { last[k] = *(volatile uint32_t *)(b + off + k * step); nch[k] = 0; t1[k] = t2[k] = -1; }
		struct timespec t0, t; clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {
			clock_gettime(CLOCK_MONOTONIC, &t);
			double el = (t.tv_sec - t0.tv_sec) * 1e6 + (t.tv_nsec - t0.tv_nsec) * 1e-3;
			if (el > secs * 1e6) break;
			for (int k = 0; k < cnt; k++) {
				uint32_t v = *(volatile uint32_t *)(b + off + k * step);
				if (v != last[k]) { last[k] = v; nch[k]++; if (t1[k] < 0) t1[k] = el; t2[k] = el; }
			}
		}
		for (int k = 0; k < cnt; k++) printf("+%#llx changes %d first %.1f last %.1f\n", (unsigned long long)(off + k * step), nch[k], t1[k], t2[k]);
	} else if (!strcmp(argv[1], "dump")) {
		uint64_t off = num(argv[2]), len = num(argv[3]);
		if (off + len > i.buf_size) len = i.buf_size - off;
		FILE *o = fopen(argv[4], "wb");
		if (!o) { perror(argv[4]); return 1; }
		fwrite(b + off, 1, len, o);
		fclose(o);
	}
	return 0;
}
