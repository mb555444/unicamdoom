#include <stdint.h>
#include <stddef.h>
#include <sys/stat.h>
#include <errno.h>

#include "doom_proto.h"

extern char __heap_start[];
extern char __heap_end[];

static char *heap_ptr;

void *_sbrk(int inc)
{
	char *prev;

	if (!heap_ptr)
		heap_ptr = __heap_start;
	prev = heap_ptr;
	if (heap_ptr + inc > __heap_end) {
		errno = ENOMEM;
		return (void *)-1;
	}
	heap_ptr += inc;
	return prev;
}

/* Optional non-blocking UART1 debug mirror (bounded spin so unconnected UART never hangs). */
static void uart1_putc(char c)
{
	volatile uint32_t *st = (volatile uint32_t *)0x0CC0000Cu;
	volatile uint32_t *tx = (volatile uint32_t *)0x0CC00010u;
	int tries = 0;

	while ((*st & 0x3000u) == 0x3000u && tries++ < 64)
		;
	if ((*st & 0x3000u) != 0x3000u)
		*tx = (uint32_t)(unsigned char)c;
}

int _write(int fd, const void *buf, int len)
{
	extern void unicam_log_write(const char *buf, int len);
	const char *p = (const char *)buf;
	int i;
	(void)fd;

	for (i = 0; i < len; i++) {
		if (p[i] == '\n')
			uart1_putc('\r');
		uart1_putc(p[i]);
	}
	unicam_log_write(p, len);
	return len;
}

int _read(int fd, void *buf, int len)
{
	(void)fd; (void)buf; (void)len;
	return 0;
}

int _close(int fd) { (void)fd; return -1; }

int _fstat(int fd, struct stat *st)
{
	(void)fd;
	st->st_mode = S_IFCHR;
	return 0;
}

int _isatty(int fd) { (void)fd; return 1; }

int _lseek(int fd, int offset, int whence)
{
	(void)fd; (void)offset; (void)whence;
	return 0;
}

int _getpid(void) { return 1; }

int _open(const char *name, int flags, int mode)
{
	(void)name; (void)flags; (void)mode;
	return -1;
}

int _unlink(const char *path) { (void)path; return -1; }
int _link(const char *oldpath, const char *newpath) { (void)oldpath; (void)newpath; return -1; }
int mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return -1; }
int _kill(int pid, int sig) { (void)pid; (void)sig; return -1; }

void _exit(int code)
{
	(void)code;
	((void (*)(void))STAGE2_ADDR)();
	for (;;)
		;
}
