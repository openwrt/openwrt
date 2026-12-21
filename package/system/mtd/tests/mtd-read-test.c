/* Exercise the CLI with a fake MTD device and mocked reboot operations. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <mtd/mtd-user.h>

static int reads;
static struct counts {
	int written, closes, flags_set, flags_cleared, reboots;
} *counts;
static const char *mode;
static ssize_t test_read(int fd, void *buf, size_t count);
static ssize_t test_write(int fd, const void *buf, size_t count);
static int test_open(const char *path, int flags, ...);
static int test_ioctl(int fd, unsigned long request, ...);
static int test_close(int fd);
static FILE *test_fopen(const char *path, const char *m);
static void test_sync(void);
static long test_syscall(long number, ...);
static int test_system(const char *command);
static unsigned int test_sleep(unsigned int seconds);

#define read test_read
#define write test_write
#define open test_open
#define ioctl test_ioctl
#define close test_close
#define fopen test_fopen
#define sync test_sync
#define syscall test_syscall
#define system test_system
#define sleep test_sleep
#define main mtd_entry
#include "../src/mtd.c"
#undef main
#undef read
#undef write
#undef open
#undef ioctl
#undef close
#undef fopen
#undef sync
#undef syscall
#undef system
#undef sleep

static ssize_t test_read(int fd, void *buf, size_t count)
{
	(void)fd;
	reads++;
	if (!strcmp(mode, "initial-error")) {
		errno = EIO;
		return -1;
	}
	if (reads == 1) {
		if (count < 4)
			abort();
		memset(buf, 0x42, 4);
		return 4;
	}
	if (!strcmp(mode, "after-block") && reads == 2) {
		if (count < 4)
			abort();
		memset(buf, 0x42, 4);
		return 4;
	}
	if (!strcmp(mode, "error") || !strcmp(mode, "after-block")) {
		errno = EIO;
		return -1;
	}
	if ((!strcmp(mode, "eintr") || !strcmp(mode, "again")) && reads == 2) {
		errno = !strcmp(mode, "eintr") ? EINTR : EAGAIN;
		return -1;
	}
	return 0;
}

static ssize_t test_write(int fd, const void *buf, size_t count)
{
	(void)fd;
	(void)buf;
	counts->written += count;
	return count;
}

static int test_open(const char *path, int flags, ...)
{
	(void)path;
	(void)flags;
	return 100;
}

static int test_ioctl(int fd, unsigned long request, ...)
{
	(void)fd;
	if (request == MEMGETINFO) {
		va_list ap;
		struct mtd_info_user *info;
		va_start(ap, request);
		info = va_arg(ap, struct mtd_info_user *);
		va_end(ap);
		memset(info, 0, sizeof(*info));
		info->size = 32;
		info->erasesize = 8;
		info->type = MTD_NORFLASH;
	}
	return 0;
}

static int test_close(int fd) { (void)fd; counts->closes++; return 0; }
static FILE *test_fopen(const char *path, const char *m)
{
	(void)path;
	(void)m;
	return NULL;
}
static void test_sync(void) {}
static long test_syscall(long number, ...)
{
	(void)number;
	counts->reboots++;
	return 0;
}
static int test_system(const char *command)
{
	(void)command;
	counts->reboots++;
	return 0;
}
static unsigned int test_sleep(unsigned int seconds)
{
	(void)seconds;
	return 0;
}

int mtd_write_jffs2(const char *mtd, const char *file, const char *dir)
{ (void)mtd; (void)file; (void)dir; return 0; }
int mtd_replace_jffs2(const char *mtd, int fd, int offset, const char *file)
{ (void)mtd; (void)fd; (void)offset; (void)file; return 0; }
void mtd_parse_jffs2data(const char *buf, const char *dir)
{ (void)buf; (void)dir; }
int mtd_tpl_recoverflag_write(const char *mtd, const bool active)
{
	(void)mtd;
	if (active)
		counts->flags_set++;
	else
		counts->flags_cleared++;
	return 0;
}
int md5sum(const char *file, void *out) { (void)file; (void)out; return -1; }
void md5_begin(md5_ctx_t *ctx) { (void)ctx; }
void md5_hash(const void *data, unsigned int length, md5_ctx_t *ctx)
{ (void)data; (void)length; (void)ctx; }
void md5_end(void *out, md5_ctx_t *ctx) { (void)out; (void)ctx; }

int main(int argc, char **argv)
{
	char *args[] = { "mtd", "-f", "-n", "-q", "-q", "-r", "-t", "flag",
			 "write", "-", "mock", NULL };
	int status, actual, expected, expected_written;
	pid_t child;

	if (argc != 2)
		return 2;
	mode = argv[1];
	expected = !strcmp(mode, "error") || !strcmp(mode, "after-block") ||
		   !strcmp(mode, "initial-error");
	expected_written = expected && strcmp(mode, "after-block") ? 0 : 8;
	counts = mmap(NULL, sizeof(*counts), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (counts == MAP_FAILED)
		return 2;
	child = fork();
	if (child < 0)
		return 2;
	if (!child)
		exit(mtd_entry(11, args));
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return 2;
	actual = WEXITSTATUS(status);
	printf("%s: exit=%d, written=%d, closes=%d, flags=%d/%d, reboots=%d\n",
	       mode, actual, counts->written, counts->closes, counts->flags_set,
	       counts->flags_cleared, counts->reboots);
	return actual != expected || counts->written != expected_written ||
	       counts->closes != (expected ? 2 : 3) || counts->flags_set != 1 ||
	       counts->flags_cleared != !expected ||
	       counts->reboots != (expected ? 0 : 2);
}
