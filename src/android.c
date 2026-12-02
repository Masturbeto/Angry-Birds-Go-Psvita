/*
 * Android/bionic ABI shims: libc differences, libandroid (assets, log),
 * EGL (handled by vitaGL), network (disabled) and misc stubs.
 */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/clib.h>
#include <vitaGL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <malloc.h>
#include <sys/stat.h>
#include <sys/time.h>

#include "config.h"
#include "util.h"
#include "so_util.h"
#include "android.h"

/* ------------------------------------------------------------ globals -- */

int __page_size = 4096;
unsigned int __stack_chk_guard = 0x2d5b3c4a;
static char *fake_env[] = { NULL };
char **fake_environ = fake_env;
static int fake_h_errno = 0;

void __stack_chk_fail_impl(void) { fatal_error("__stack_chk_fail (stack smashing detected)"); }
int *__get_h_errno_impl(void) { return &fake_h_errno; }

/* bionic ctype tables are pointers to (1 + 256)-entry arrays, index -1 = EOF */
static char ctype_tab[1 + 256];
static short tolower_tab[1 + 256];
static short toupper_tab[1 + 256];
const char *fake_ctype_ = ctype_tab;
const short *fake_tolower_tab_ = tolower_tab;
const short *fake_toupper_tab_ = toupper_tab;

static void init_ctype(void) {
	ctype_tab[0] = 0; tolower_tab[0] = -1; toupper_tab[0] = -1;
	for (int c = 0; c < 256; c++) {
		char f = 0;
		if (c < 128) {
			if (isupper(c)) f |= 0x01;
			if (islower(c)) f |= 0x02;
			if (isdigit(c)) f |= 0x04;
			if (isspace(c)) f |= 0x08;
			if (ispunct(c)) f |= 0x10;
			if (iscntrl(c)) f |= 0x20;
			if (isxdigit(c) && !isdigit(c)) f |= 0x40;
			if (c == ' ') f |= 0x80;
		}
		ctype_tab[c + 1] = f;
		tolower_tab[c + 1] = (c < 128) ? tolower(c) : c;
		toupper_tab[c + 1] = (c < 128) ? toupper(c) : c;
	}
}

/* ------------------------------------------------------------- stdio -- */

/* bionic FILE is 84 bytes; __sF[0..2] are stdin/stdout/stderr */
uint8_t fake_sF[3][0x54];

static int is_fake_std(void *f) {
	uintptr_t p = (uintptr_t)f, b = (uintptr_t)fake_sF;
	return p >= b && p < b + sizeof(fake_sF);
}

int vfprintf_impl(FILE *f, const char *fmt, va_list ap) {
	if (is_fake_std(f)) {
		loader_logv(fmt, ap);
		return 0;
	}
	return vfprintf(f, fmt, ap);
}
int fprintf_impl(FILE *f, const char *fmt, ...) {
	va_list ap; va_start(ap, fmt);
	int r = vfprintf_impl(f, fmt, ap);
	va_end(ap);
	return r;
}
int printf_impl(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt);
	loader_logv(fmt, ap);
	va_end(ap);
	return 0;
}
int puts_impl(const char *s) { L("%s", s); return 0; }
int putchar_impl(int c) { (void)c; return c; }
int fputs_impl(const char *s, FILE *f) {
	if (is_fake_std(f)) { L("%s", s); return 0; }
	return fputs(s, f);
}
int fputc_impl(int c, FILE *f) { if (is_fake_std(f)) return c; return fputc(c, f); }
int putc_impl(int c, FILE *f) { if (is_fake_std(f)) return c; return putc(c, f); }
size_t fwrite_impl(const void *p, size_t s, size_t n, FILE *f) {
	if (is_fake_std(f)) {
		char buf[512];
		size_t len = s * n;
		if (len >= sizeof(buf)) len = sizeof(buf) - 1;
		memcpy(buf, p, len); buf[len] = 0;
		L("%s", buf);
		return n;
	}
	return fwrite(p, s, n, f);
}
int fflush_impl(FILE *f) { if (!f || is_fake_std(f)) return 0; return fflush(f); }
/* Files currently open through fopen. rename() on the Vita cannot replace an
 * existing file, so rename_impl removes the destination first; it must not
 * do that while another thread is reading it (Rovio's SDK reads
 * fusion.registry while another thread rewrites it -> crash in fseek). */
#include <pthread.h>
#define OPEN_MAX_TRACK 64
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { FILE *f; char path[160]; } open_files[OPEN_MAX_TRACK];
static void open_track(FILE *f, const char *path) {
	if (!f || !path) return;
	for (int i = 0; i < OPEN_MAX_TRACK; i++)
		if (!open_files[i].f) { open_files[i].f = f; strncpy(open_files[i].path, path, sizeof(open_files[i].path) - 1); open_files[i].path[sizeof(open_files[i].path) - 1] = 0; return; }
}
static int open_is_open(const char *path) {
	for (int i = 0; i < OPEN_MAX_TRACK; i++)
		if (open_files[i].f && !strcasecmp(open_files[i].path, path)) return 1;
	return 0;
}
int fclose_impl(FILE *f) {
	if (is_fake_std(f)) return 0;
	pthread_mutex_lock(&open_lock);
	for (int i = 0; i < OPEN_MAX_TRACK; i++) if (open_files[i].f == f) open_files[i].f = NULL;
	int r = fclose(f);
	pthread_mutex_unlock(&open_lock);
	return r;
}
int ferror_impl(FILE *f) { if (is_fake_std(f)) return 0; return ferror(f); }
int setvbuf_impl(FILE *f, char *b, int m, size_t s) { if (is_fake_std(f)) return 0; return setvbuf(f, b, m, s); }
FILE *freopen_impl(const char *p, const char *m, FILE *f) { if (is_fake_std(f)) return f; return freopen(p, m, f); }
int fgetc_impl(FILE *f) { if (is_fake_std(f)) return EOF; return fgetc(f); }
int getc_impl(FILE *f) { if (is_fake_std(f)) return EOF; return getc(f); }
char *fgets_impl(char *s, int n, FILE *f) { if (is_fake_std(f)) return NULL; return fgets(s, n, f); }

static unsigned fileop_logged = 0;
#define FILEOP_LOG(...) do { if (fileop_logged < 60) { fileop_logged++; L(__VA_ARGS__); } } while (0)
FILE *fopen_impl(const char *path, const char *mode) {
	pthread_mutex_lock(&open_lock);
	FILE *f = fopen(path, mode);
	open_track(f, path);
	pthread_mutex_unlock(&open_lock);
	if (mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')))
		FILEOP_LOG("fopen %s (%s) = %s", path, mode, f ? "ok" : "fallo");
	if (!f && path && !strchr(path, ':'))
		L("fopen sin dispositivo: %s (%s)", path, mode);
	return f;
}

/* ------------------------------------------------------- open / stat -- */

#define B_O_WRONLY    00000001
#define B_O_RDWR      00000002
#define B_O_CREAT     00000100
#define B_O_EXCL      00000200
#define B_O_TRUNC     00001000
#define B_O_APPEND    00002000
#define B_O_NONBLOCK  00004000
#define B_O_DIRECTORY 00040000

static int conv_oflags(int f) {
	int r = 0;
	if ((f & 3) == B_O_WRONLY) r |= O_WRONLY;
	else if ((f & 3) == B_O_RDWR) r |= O_RDWR;
	else r |= O_RDONLY;
	if (f & B_O_CREAT) r |= O_CREAT;
	if (f & B_O_EXCL) r |= O_EXCL;
	if (f & B_O_TRUNC) r |= O_TRUNC;
	if (f & B_O_APPEND) r |= O_APPEND;
	return r;
}

int open_impl(const char *path, int flags, ...) {
	va_list ap; va_start(ap, flags);
	int mode = va_arg(ap, int);
	va_end(ap);
	if (flags & B_O_DIRECTORY) {
		errno = EISDIR;
		return -1;
	}
	int fd = open(path, conv_oflags(flags), mode ? mode : 0666);
	if (flags & 3) FILEOP_LOG("open %s flags 0x%X = %d", path, flags, fd);
	return fd;
}

int fcntl_impl(int fd, int cmd, ...) { (void)fd; (void)cmd; return 0; }

typedef struct {
	unsigned long long st_dev;
	unsigned char __pad0[4];
	unsigned long __st_ino;
	unsigned int st_mode;
	unsigned int st_nlink;
	unsigned long st_uid;
	unsigned long st_gid;
	unsigned long long st_rdev;
	unsigned char __pad3[4];
	long long st_size;
	unsigned long st_blksize;
	unsigned long long st_blocks;
	unsigned long st_atime_;
	unsigned long st_atime_nsec;
	unsigned long st_mtime_;
	unsigned long st_mtime_nsec;
	unsigned long st_ctime_;
	unsigned long st_ctime_nsec;
	unsigned long long st_ino;
} bionic_stat;

static void conv_stat(const struct stat *s, bionic_stat *b) {
	memset(b, 0, sizeof(*b));
	b->st_mode = s->st_mode;
	b->st_nlink = 1;
	b->st_size = s->st_size;
	b->st_blksize = 512;
	b->st_blocks = (s->st_size + 511) / 512;
	b->st_atime_ = s->st_atime;
	b->st_mtime_ = s->st_mtime;
	b->st_ctime_ = s->st_ctime;
}

int stat_impl(const char *path, bionic_stat *b) {
	struct stat s;
	int r = stat(path, &s);
	if (r == 0) conv_stat(&s, b);
	return r;
}
int fstat_impl(int fd, bionic_stat *b) {
	struct stat s;
	int r = fstat(fd, &s);
	if (r == 0) conv_stat(&s, b);
	return r;
}
int access_impl(const char *path, int mode) {
	(void)mode;
	struct stat s;
	return stat(path, &s);
}

/* File ops used by the save system. Android's rename() replaces an existing
 * destination; sceIoRename fails instead, which made every save fail and the
 * game retry it every other frame (menus at 7 fps). */
int rename_impl(const char *from, const char *to) {
	pthread_mutex_lock(&open_lock);
	int r = rename(from, to);
	if (r != 0) {
		/* wait (up to ~1 s) until nobody has the destination open */
		for (int tries = 0; tries < 200 && open_is_open(to); tries++) {
			pthread_mutex_unlock(&open_lock);
			sceKernelDelayThread(5000);
			pthread_mutex_lock(&open_lock);
		}
		remove(to);
		r = rename(from, to);
	}
	pthread_mutex_unlock(&open_lock);
	FILEOP_LOG("rename %s -> %s = %d", from, to, r);
	return r;
}
int remove_impl(const char *path) {
	int r = remove(path);
	FILEOP_LOG("remove %s = %d", path, r);
	return r;
}
int unlink_impl(const char *path) {
	int r = unlink(path);
	FILEOP_LOG("unlink %s = %d", path, r);
	return r;
}
int ftruncate_impl(int fd, long len) {
	FILEOP_LOG("ftruncate fd %d a %ld (ignorado)", fd, len);
	return 0;
}
int mkdir_impl(const char *path, int mode) {
	int r = mkdir(path, mode);
	if (r != 0 && errno != EEXIST) FILEOP_LOG("mkdir %s = %d", path, r);
	return r;
}

off_t lseek_impl(int fd, off_t off, int whence) { return lseek(fd, off, whence); }
long long lseek64_impl(int fd, long long off, int whence) { return lseek(fd, (off_t)off, whence); }

/* ------------------------------------------------------------ dirent -- */

typedef struct {
	unsigned long long d_ino;
	long long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[256];
} bionic_dirent;

static __thread bionic_dirent dirent_buf;

bionic_dirent *readdir_impl(DIR *d) {
	struct dirent *e = readdir(d);
	if (!e) return NULL;
	memset(&dirent_buf, 0, sizeof(dirent_buf));
	dirent_buf.d_ino = 1;
	dirent_buf.d_reclen = sizeof(bionic_dirent);
	dirent_buf.d_type = SCE_S_ISDIR(e->d_stat.st_mode) ? 4 : 8;
	strncpy(dirent_buf.d_name, e->d_name, 255);
	return &dirent_buf;
}
int readdir_r_impl(DIR *d, bionic_dirent *entry, bionic_dirent **result) {
	bionic_dirent *e = readdir_impl(d);
	if (!e) { *result = NULL; return 0; }
	memcpy(entry, e, sizeof(*entry));
	*result = entry;
	return 0;
}

/* -------------------------------------------------------------- mmap -- */

#define B_MAP_ANONYMOUS 0x20
#define B_MAP_FAILED ((void *)-1)

void *mmap_impl(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
	(void)addr; (void)prot;
	void *p = memalign(4096, (len + 4095) & ~4095);
	if (!p) { errno = ENOMEM; return B_MAP_FAILED; }
	memset(p, 0, len);
	if (!(flags & B_MAP_ANONYMOUS) && fd >= 0) {
		off_t cur = lseek(fd, 0, SEEK_CUR);
		lseek(fd, off, SEEK_SET);
		size_t got = 0;
		while (got < len) {
			int r = read(fd, (char *)p + got, len - got);
			if (r <= 0) break;
			got += r;
		}
		lseek(fd, cur, SEEK_SET);
	}
	return p;
}
void *mmap2_impl(void *addr, size_t len, int prot, int flags, int fd, off_t pgoff) {
	return mmap_impl(addr, len, prot, flags, fd, pgoff * 4096);
}
int munmap_impl(void *addr, size_t len) { (void)len; free(addr); return 0; }
void *mremap_impl(void *a, size_t o, size_t n, int f) { (void)a; (void)o; (void)n; (void)f; errno = ENOMEM; return B_MAP_FAILED; }
int msync_impl(void *a, size_t l, int f) { (void)a; (void)l; (void)f; return 0; }

struct b_iovec { void *base; size_t len; };
int writev_impl(int fd, const struct b_iovec *iov, int cnt) {
	int total = 0;
	for (int i = 0; i < cnt; i++) {
		int r = write(fd, iov[i].base, iov[i].len);
		if (r < 0) return total ? total : r;
		total += r;
	}
	return total;
}

void glCompressedTexSubImage2D_impl(void) {
	static int warned = 0;
	if (!warned++) L("glCompressedTexSubImage2D no soportado por vitaGL (ignorado)");
}

/* -------------------------------------------------------- misc libc -- */

void *__aeabi_memcpy_impl(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *__aeabi_memmove_impl(void *d, const void *s, size_t n) { return memmove(d, s, n); }
void *__aeabi_memset_impl(void *d, size_t n, int c) { return memset(d, c, n); }

void *memrchr_impl(const void *s, int c, size_t n) {
	const unsigned char *p = (const unsigned char *)s + n;
	while (n--) if (*--p == (unsigned char)c) return (void *)p;
	return NULL;
}

int __isinf_impl(double x) { return isinf(x); }

void __assert2_impl(const char *file, int line, const char *func, const char *expr) {
	fatal_error("assert: %s:%d %s: %s", file, line, func, expr);
}

#define B_CLOCK_REALTIME 0
int clock_gettime_impl(int clk, struct timespec *ts) {
	if (clk == B_CLOCK_REALTIME)
		return clock_gettime(CLOCK_REALTIME, ts);
	uint64_t us = sceKernelGetProcessTimeWide();
	ts->tv_sec = us / 1000000ULL;
	ts->tv_nsec = (us % 1000000ULL) * 1000;
	return 0;
}

int nanosleep_impl(const struct timespec *req, struct timespec *rem) {
	uint64_t us = (uint64_t)req->tv_sec * 1000000ULL + req->tv_nsec / 1000;
	if (us) sceKernelDelayThread(us);
	if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
	return 0;
}
int usleep_impl(unsigned int us) { sceKernelDelayThread(us); return 0; }
int sched_yield_impl(void) { sceKernelDelayThread(0); return 0; }

long sysconf_impl(int name) {
	switch (name) {
	case 0x27: case 0x28: return 4096;   /* _SC_PAGESIZE / _SC_PAGE_SIZE */
	case 0x60: case 0x61: return 3;      /* _SC_NPROCESSORS_CONF / ONLN */
	case 0x06: return 100;               /* _SC_CLK_TCK */
	default: return 0;
	}
}

int syscall_impl(int n, ...) {
	if (n == 224) return sceKernelGetThreadId(); /* gettid */
	errno = ENOSYS;
	return -1;
}

unsigned long getauxval_impl(unsigned long t) { (void)t; return 0; }

int __system_property_get_impl(const char *name, char *value) {
	const char *v = "";
	if (!strcmp(name, "ro.build.version.sdk")) v = "19";
	else if (!strcmp(name, "ro.build.version.release")) v = "4.4.2";
	/* abgo-vita: identify as a Samsung Galaxy S2 so the game loads its own
	 * data/deviceconfigs/android-samsung-gt-i9100-gt-i9100.json (mid/low quality)
	 * instead of a generic profile that runs the Vita out of memory. */
	else if (!strcmp(name, "ro.product.model")) v = "GT-I9100";
	else if (!strcmp(name, "ro.product.manufacturer")) v = "samsung";
	else if (!strcmp(name, "ro.product.brand")) v = "samsung";
	else if (!strcmp(name, "ro.product.device")) v = "GT-I9100";
	else if (!strcmp(name, "ro.product.name")) v = "GT-I9100";
	else if (!strcmp(name, "ro.board.platform")) v = "exynos4";
	strcpy(value, v);
	return strlen(v);
}

char *setlocale_impl(int c, const char *l) { (void)c; (void)l; return "C"; }

int fnmatch_impl(const char *pat, const char *str, int flags) {
	(void)flags;
	if (!*pat) return *str ? 1 : 0;
	if (*pat == '*') {
		for (const char *s = str; ; s++) {
			if (!fnmatch_impl(pat + 1, s, 0)) return 0;
			if (!*s) return 1;
		}
	}
	if (!*str) return 1;
	if (*pat == '?' || *pat == *str) return fnmatch_impl(pat + 1, str + 1, 0);
	return 1;
}

char *getcwd_impl(char *buf, size_t size) {
	if (!buf) buf = malloc(size ? size : 256);
	strncpy(buf, DATA_PATH, size ? size : 256);
	return buf;
}

int gethostname_impl(char *n, size_t l) { strncpy(n, "vita", l); return 0; }

typedef struct { char s[6][65]; } bionic_utsname;
int uname_impl(bionic_utsname *u) {
	memset(u, 0, sizeof(*u));
	strcpy(u->s[0], "Linux"); strcpy(u->s[1], "vita"); strcpy(u->s[2], "3.4.0");
	strcpy(u->s[3], "#1"); strcpy(u->s[4], "armv7l");
	return 0;
}

int sysinfo_impl(void *info) {
	memset(info, 0, 64);
	((unsigned long *)info)[1] = 0;            /* loads */
	((unsigned long *)info)[4] = 256 << 20;    /* totalram */
	((unsigned long *)info)[5] = 128 << 20;    /* freeram */
	return 0;
}

int statfs_impl(const char *path, void *buf) {
	(void)path;
	memset(buf, 0, 84);
	unsigned long *b = (unsigned long *)buf;
	b[1] = 4096;           /* f_bsize */
	b[2] = 1024 * 1024;    /* f_blocks (4 GB) */
	b[4] = 512 * 1024;     /* f_bfree */
	b[6] = 512 * 1024;     /* f_bavail */
	return 0;
}

int getrlimit_impl(int r, unsigned long *rl) { (void)r; rl[0] = rl[1] = 0x7fffffff; return 0; }

/* stubs */
int ret0(void) { return 0; }
int ret1(void) { return 1; }
int retm1(void) { errno = ENOSYS; return -1; }
void *retnull(void) { return NULL; }
void noop(void) {}

/* -------------------------------------------------------------- dl* -- */

extern so_default_dynlib default_dynlib[];
extern int default_dynlib_count;
extern so_module *loaded_modules[];
extern int loaded_modules_count;

void *dlopen_impl(const char *f, int m) { (void)m; L("dlopen(%s)", f ? f : "NULL"); return (void *)0xD10D10; }
int dlclose_impl(void *h) { (void)h; return 0; }
char *dlerror_impl(void) { return NULL; }
void *dlsym_impl(void *h, const char *sym) {
	(void)h;
	for (int i = 0; i < default_dynlib_count; i++)
		if (!strcmp(default_dynlib[i].symbol, sym))
			return (void *)default_dynlib[i].func;
	for (int i = 0; i < loaded_modules_count; i++) {
		uintptr_t a = so_symbol(loaded_modules[i], sym);
		if (a) return (void *)a;
	}
	void *gl = vglGetProcAddress(sym);
	if (!gl) L("dlsym: no encontrado %s", sym);
	return gl;
}

/* C++ exception unwinding: locate .ARM.exidx of the module containing pc */
uintptr_t __gnu_Unwind_Find_exidx_impl(uintptr_t pc, int *pcount) {
	for (int i = 0; i < loaded_modules_count; i++) {
		so_module *m = loaded_modules[i];
		if (pc >= m->text_base && pc < m->text_base + m->text_size) {
			*pcount = m->exidx_size / 8;
			return m->exidx_base;
		}
	}
	*pcount = 0;
	return 0;
}

/* ------------------------------------------------------------- log -- */

int __android_log_print_impl(int prio, const char *tag, const char *fmt, ...) {
	char buf[1024];
	va_list ap; va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	(void)prio;
	L("[%s] %s", tag ? tag : "?", buf);
	return 0;
}
int __android_log_write_impl(int prio, const char *tag, const char *msg) {
	(void)prio;
	L("[%s] %s", tag ? tag : "?", msg ? msg : "");
	return 0;
}
void __android_log_assert_impl(const char *cond, const char *tag, const char *fmt, ...) {
	char buf[1024] = "";
	if (fmt) { va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap); }
	L("[%s] ASSERT %s: %s", tag ? tag : "?", cond ? cond : "", buf);
}

/* ---------------------------------------------------------- assets -- */

typedef struct {
	char path[512];
	int fd;
	size_t size;
	void *buf;
} AAsset;

typedef struct {
	DIR *dir;
	char name[256];
} AAssetDir;

static void asset_path(char *out, size_t n, const char *name) {
	while (name[0] == '/') name++;
	snprintf(out, n, "%s/%s", ASSETS_PATH, name);
}

void *AAssetManager_fromJava_impl(void *env, void *obj) { (void)env; (void)obj; return (void *)0xA55E7; }

AAsset *AAssetManager_open_impl(void *mgr, const char *name, int mode) {
	(void)mgr; (void)mode;
	char p[512];
	asset_path(p, sizeof(p), name);
	int fd = open(p, O_RDONLY);
	if (fd < 0) {
		L("asset no encontrado: %s", name);
		return NULL;
	}
	AAsset *a = calloc(1, sizeof(AAsset));
	strncpy(a->path, p, sizeof(a->path) - 1);
	a->fd = fd;
	a->size = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	return a;
}
void AAsset_close_impl(AAsset *a) {
	if (!a) return;
	if (a->fd >= 0) close(a->fd);
	free(a->buf);
	free(a);
}
const void *AAsset_getBuffer_impl(AAsset *a) {
	if (!a) return NULL;
	if (!a->buf) {
		a->buf = memalign(64, a->size + 1);
		if (!a->buf) { L("sin memoria para asset %s (%u bytes)", a->path, (unsigned)a->size); return NULL; }
		lseek(a->fd, 0, SEEK_SET);
		size_t got = 0;
		while (got < a->size) {
			int r = read(a->fd, (char *)a->buf + got, a->size - got);
			if (r <= 0) break;
			got += r;
		}
		((char *)a->buf)[a->size] = 0;
	}
	return a->buf;
}
long AAsset_getLength_impl(AAsset *a) { return a ? (long)a->size : 0; }
long long AAsset_getLength64_impl(AAsset *a) { return a ? (long long)a->size : 0; }
int AAsset_openFileDescriptor_impl(AAsset *a, long *start, long *length) {
	if (!a) return -1;
	int fd = open(a->path, O_RDONLY);
	if (start) *start = 0;
	if (length) *length = a->size;
	return fd;
}

AAssetDir *AAssetManager_openDir_impl(void *mgr, const char *dir) {
	(void)mgr;
	char p[512];
	asset_path(p, sizeof(p), dir);
	DIR *d = opendir(p);
	if (!d) return NULL;
	AAssetDir *ad = calloc(1, sizeof(AAssetDir));
	ad->dir = d;
	return ad;
}
const char *AAssetDir_getNextFileName_impl(AAssetDir *ad) {
	if (!ad) return NULL;
	struct dirent *e;
	while ((e = readdir(ad->dir))) {
		if (!SCE_S_ISDIR(e->d_stat.st_mode)) {
			strncpy(ad->name, e->d_name, 255);
			return ad->name;
		}
	}
	return NULL;
}
void AAssetDir_close_impl(AAssetDir *ad) {
	if (!ad) return;
	closedir(ad->dir);
	free(ad);
}

int ANativeWindow_setBuffersGeometry_impl(void *w, int a, int b, int c) { (void)w; (void)a; (void)b; (void)c; return 0; }

/* ------------------------------------------------------------- EGL -- */

#define EGL_TRUE 1
int eglGetDisplay_impl(void *d) { (void)d; return 1; }
int eglInitialize_impl(void *d, int *maj, int *min) { (void)d; if (maj) *maj = 1; if (min) *min = 4; return EGL_TRUE; }
int eglChooseConfig_impl(void *d, const int *attr, void **cfg, int size, int *num) {
	(void)d; (void)attr;
	if (cfg && size > 0) cfg[0] = (void *)1;
	if (num) *num = 1;
	return EGL_TRUE;
}
int eglGetConfigAttrib_impl(void *d, void *cfg, int attr, int *val) {
	(void)d; (void)cfg;
	switch (attr) {
	case 0x3020: *val = 32; break;               /* BUFFER_SIZE */
	case 0x3021: case 0x3022: case 0x3023: case 0x3024: *val = 8; break; /* A,B,G,R */
	case 0x3025: *val = 24; break;               /* DEPTH */
	case 0x3026: *val = 8; break;                /* STENCIL */
	case 0x3031: case 0x3032: *val = 0; break;   /* SAMPLES / SAMPLE_BUFFERS */
	case 0x3040: *val = 4; break;                /* RENDERABLE_TYPE = ES2 */
	default: *val = 0; break;
	}
	return EGL_TRUE;
}
void *egl_handle(void) { return (void *)1; }
int eglQuerySurface_impl(void *d, void *s, int attr, int *val) {
	(void)d; (void)s;
	if (attr == 0x3057) *val = SCREEN_W;       /* EGL_WIDTH */
	else if (attr == 0x3056) *val = SCREEN_H;  /* EGL_HEIGHT */
	else *val = 0;
	return EGL_TRUE;
}
const char *eglQueryString_impl(void *d, int n) { (void)d; (void)n; return ""; }

/* glGetString(GL_EXTENSIONS) without OES_vertex_array_object (see below). */
const GLubyte *glGetString_impl(GLenum name) {
	const GLubyte *s = glGetString(name);
	if (name != GL_EXTENSIONS || !s)
		return s;
	static char *filtered = NULL;
	if (!filtered) {
		filtered = strdup((const char *)s);
		char *p;
		while ((p = strstr(filtered, "GL_OES_vertex_array_object"))) {
			size_t len = strlen("GL_OES_vertex_array_object");
			memmove(p, p + len, strlen(p + len) + 1);
		}
		L("GL_EXTENSIONS (sin VAOs): %.300s", filtered);
	}
	return (const GLubyte *)filtered;
}
/* The engine fetches many GL entry points through eglGetProcAddress. They must
 * resolve to the loader's wrappers (thread queue, buffer tracking, ETC1, ...),
 * not to raw vitaGL, or all of that is bypassed. */
void *eglGetProcAddress_impl(const char *n) {
	static int logged = 0;
	for (int i = 0; i < default_dynlib_count; i++)
		if (!strcmp(default_dynlib[i].symbol, n))
			return (void *)default_dynlib[i].func;
	/* abgo-vita: hide VAOs. The engine creates/destroys them constantly and each
	 * one makes vitaGL allocate GPU memory that is freed late, starving the pools
	 * (long stalls in races). Without them it uses plain buffer binds. */
	if (strstr(n, "VertexArray")) {
		if (logged++ < 80) L("eglGetProcAddress(%s) -> oculto (sin VAOs)", n);
		return NULL;
	}
	void *p = vglGetProcAddress(n);
	if (logged++ < 80) L("eglGetProcAddress(%s) -> %s", n, p ? "vitaGL" : "NO DISPONIBLE");
	return p;
}

/* ------------------------------------------------------- network -- */

int net_fail(void) { errno = ENETDOWN; return -1; }

/* poll/select: there is no network, but the game's HTTP worker threads call
 * poll(fd, 1, 1000) in a loop to wait for work. Failing at once made them spin
 * thousands of times per second (allocating each time) and starve the render
 * thread on the malloc lock. Wait for the requested timeout, report "nothing". */
static unsigned poll_calls = 0;
static void net_wait_ms(int ms) {
	if (ms < 0 || ms > 1000) ms = 1000;
	if (ms > 0) sceKernelDelayThread(ms * 1000);
}
int poll_impl(void *fds, unsigned nfds, int timeout) {
	struct { int fd; short events, revents; } *p = fds;
	for (unsigned i = 0; p && i < nfds; i++) p[i].revents = 0;
	
	net_wait_ms(timeout);
	return 0;
}
int select_impl(int n, void *r, void *w, void *e, void *tv) {
	int ms = -1;
	if (tv) { int32_t *t = tv; ms = t[0] * 1000 + t[1] / 1000; }
	
	net_wait_ms(ms);
	return 0;
}
int getaddrinfo_impl(const char *n, const char *s, const void *h, void **r) { (void)n; (void)s; (void)h; if (r) *r = NULL; return 4; /* EAI_FAIL */ }
void freeaddrinfo_impl(void *r) { (void)r; }

void android_shims_init(void) {
	init_ctype();
	memset(fake_sF, 0, sizeof(fake_sF));
}
