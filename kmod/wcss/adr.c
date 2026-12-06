// adr - read firmware memory regions through /proc/cld/athdiagpfs (QMI athdiag, firmware context)
//   adr MEMTYPE OFFSET LEN OUTFILE      (OFFSET/LEN hex ok). pread()s 4 KB chunks at explicit offsets,
//   because the proc handler does not advance f_pos. Stops at the first failing chunk.
// build: aarch64-linux-gnu-gcc -O2 -static -o adr adr.c
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>

int main(int argc, char **argv) {
	if (argc < 5) { fprintf(stderr, "adr MEMTYPE OFFSET LEN OUTFILE\n"); return 1; }
	uint32_t m = strtoul(argv[1], 0, 0), off = strtoul(argv[2], 0, 0), len = strtoul(argv[3], 0, 0);
	int fd = open("/proc/cld/athdiagpfs", O_RDONLY);
	if (fd < 0) { perror("athdiagpfs"); return 1; }
	FILE *o = fopen(argv[4], "wb");
	if (!o) { perror(argv[4]); return 1; }
	static uint8_t buf[4096];
	uint32_t done = 0;
	while (done < len) {
		uint32_t n = len - done > sizeof buf ? sizeof buf : len - done;
		ssize_t r = pread(fd, buf, n, (off_t)((m << 24) | (off + done)));
		if (r != (ssize_t)n) {
			if (n > 4) {  // retry word by word to find the exact end
				uint32_t k;
				for (k = 0; k < n; k += 4)
					if (pread(fd, buf + k, 4, (off_t)((m << 24) | (off + done + k))) != 4) break;
				fwrite(buf, 1, k, o);
				done += k;
			}
			break;
		}
		fwrite(buf, 1, n, o);
		done += n;
	}
	fclose(o);
	fprintf(stderr, "read %#x bytes\n", done);
	return 0;
}
