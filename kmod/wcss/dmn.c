// dmn CMD ARGS... : run CMD fully detached (double fork, setsid, stdio to /dev/null, ignore SIGHUP)
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
int main(int argc, char **argv) {
	if (argc < 2) return 1;
	if (fork()) return 0;
	setsid();
	signal(SIGHUP, SIG_IGN);
	if (fork()) _exit(0);
	int fd = open("/dev/null", O_RDWR); dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
	execvp(argv[1], argv + 1);
	return 127;
}
