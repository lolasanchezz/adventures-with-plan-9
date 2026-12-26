// Linux system calls, as musl makes them, carried out with Plan 9 system calls.
// Also the program entry point. One process, one thread, no signals.
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include "syscall.h"

#include "plan9call.h"
PLAN9(int, chdir, 3, const char *);
PLAN9(int, close, 4, int);
PLAN9(int, dup, 5, int, int);
PLAN9(int, exits, 8, const char *);
PLAN9(int, open, 14, const char *, int);
PLAN9(int, sleep, 17, int);
PLAN9(int, pipe, 21, int *);
PLAN9(int, create, 22, const char *, int, unsigned);
PLAN9(int, fd2path, 23, int, char *, unsigned);
PLAN9(int, brk, 24, void *);
PLAN9(int, remove, 25, const char *);
PLAN9(int, seek, 39, long long *, int, long long, int);
PLAN9(int, errstr, 41, char *, unsigned);
PLAN9(int, stat, 42, const char *, void *, unsigned);
PLAN9(int, fstat, 43, int, void *, unsigned);
PLAN9(int, wstat, 44, const char *, void *, unsigned);
PLAN9(int, fwstat, 45, int, void *, unsigned);
PLAN9(long, pread, 50, int, void *, long, long long);
PLAN9(long, pwrite, 51, int, const void *, long, long long);
#ifdef __i386__
PLAN9(int, nsec, 53, long long *);
#else
PLAN9(long, nsec1, 53);
static void p9_nsec(long long *t) { *t = p9_nsec1(); }
#endif

enum { P9_TRUNC = 16, P9_CEXEC = 32, P9_EXCL = 0x1000, PAGE = 4096, PATH = 1024, NFD = 256 };
#define DMDIR 0x80000000u
#define DMAPPEND 0x40000000u
#define MAXMEM (sizeof(long) == 4 ? 0xd0000000ul : (size_t)(6ull<<30))	// room for the heap

#ifdef __i386__
hidden uintptr_t __p9_tp;
#endif
void *__dso_handle;
static int fdflags[NFD];	// the open flags of each fd, for O_APPEND and F_GETFL

// ---- errors: Plan 9 has messages, C has numbers

static const struct { const char *msg; int err; } errors[] = {
	{"does not exist", ENOENT}, {"not found", ENOENT}, {"no such", ENOENT},
	{"not empty", ENOTEMPTY},
	{"exists", EEXIST},
	{"not a directory", ENOTDIR}, {"is a directory", EISDIR},
	{"read only", EROFS}, {"read-only", EROFS},
	{"permission", EACCES}, {"not permitted", EPERM}, {"not owner", EPERM},
	{"out of range or not open", EBADF}, {"inappropriate use of fd", EBADF},
	{"no free file descriptors", EMFILE},
	{"seek on a stream", ESPIPE},
	{"closed pipe", EPIPE}, {"hungup", EPIPE},
	{"interrupted", EINTR},
	{"in use", EBUSY}, {"locked", EBUSY}, {"exclusive", EBUSY},
	{"full", ENOSPC}, {"no space", ENOSPC},
	{"name too long", ENAMETOOLONG},
	{"no free memory", ENOMEM}, {"out of memory", ENOMEM},
	{"bad address", EFAULT}, {"bad", EINVAL}, {"illegal", EINVAL}, {"invalid", EINVAL},
};

static long fail(void) {
	char e[128] = "";
	p9_errstr(e, sizeof e);
	for(size_t i = 0; i < sizeof errors/sizeof errors[0]; i++)
		if(strstr(e, errors[i].msg)) return -errors[i].err;
	return -EIO;
}
static long check(long r) { return r < 0 ? fail() : r; }

// ---- memory: a page allocator on top of brk, with a sorted list of free runs

typedef struct Run { struct Run *next; size_t len; } Run;
static Run *freeruns;
static char *brkend;

// Plan 9 grants any request, then kills the program when memory runs out. So look before asking for a lot.
static int enough(size_t n) {
	char b[512], *p;
	int fd = p9_open("/dev/swap", 0), got = fd < 0 ? 0 : p9_pread(fd, b, sizeof b - 1, 0);
	if(fd >= 0) p9_close(fd);
	if(got <= 0) return 1;
	b[got] = 0;
	if(!(p = strstr(b, " user"))) return 1;		// "used/total user", in pages
	while(p > b && p[-1] != '\n') p--;
	unsigned long used = strtoul(p, &p, 10), total = *p == '/' ? strtoul(p+1, 0, 10) : used;
	return n/PAGE < total - used;
}

static void *pages(size_t n) {
	extern char end[];
	n = (n + PAGE-1) & -PAGE;
	if(!n) return 0;
	for(Run **p = &freeruns; *p; p = &(*p)->next) {
		Run *r = *p;
		if(r->len < n) continue;
		r->len -= n;
		if(!r->len) *p = r->next;
		return memset((char *)r + r->len, 0, n);
	}
	if(!brkend) brkend = (char *)(((uintptr_t)end + PAGE-1) & -PAGE);
	char *a = brkend;
	if(n > MAXMEM - (uintptr_t)a || (n >= 4<<20 && !enough(n)) || p9_brk(a + n) < 0) return 0;
	brkend = a + n;
	return a;
}

static void unpages(char *a, size_t n) {
	n = (n + PAGE-1) & -PAGE;
	if(!n) return;
	Run **p = &freeruns, *prev = 0, *r = (Run *)a;
	while(*p && (char *)*p < a) { prev = *p; p = &prev->next; }
	r->next = *p; r->len = n; *p = r;
	if(r->next && a + n == (char *)r->next) { r->len += r->next->len; r->next = r->next->next; }
	if(prev && (char *)prev + prev->len == a) { prev->len += r->len; prev->next = r->next; }
}

// ---- files

static unsigned u16(const unsigned char *p) { return p[0] | p[1]<<8; }
static unsigned u32(const unsigned char *p) { return u16(p) | u16(p+2)<<16; }
static uint64_t u64(const unsigned char *p) { return u32(p) | (uint64_t)u32(p+4)<<32; }
static void put(unsigned char *p, uint64_t v, int n) { while(n--) { *p++ = v; v >>= 8; } }

// Offsets into a Plan 9 directory entry; four strings follow the length.
enum { DQTYPE = 8, DPATH = 13, DMODE = 21, DATIME = 25, DMTIME = 29, DLENGTH = 33, DNAME = 41, DMIN = 49 };

static const char *resolve(int dir, const char *path, char *buf) {
	if(!strcmp(path, "/dev/urandom")) return "/dev/random";
	if(!strcmp(path, "/dev/tty")) return "/dev/cons";
	if(dir == AT_FDCWD || *path == '/' || *path == '#') return path;
	if(p9_fd2path(dir, buf, PATH) < 0) return 0;
	size_t n = strlen(buf);
	if(!*path) return buf;
	if(n + strlen(path) + 2 > PATH) return 0;
	buf[n] = '/';
	strcpy(buf+n+1, path);
	return buf;
}

static int isdir(const char *path) {
	unsigned char d[PATH];
	int n = p9_stat(path, d, sizeof d);
	return n < DMIN ? -1 : (d[DQTYPE] & 0x80) != 0;
}

// ../linux keeps symbolic links as append-only files with this at the start.
static int islink(const char *path) {
	char b[10];
	int fd = p9_open(path, 0), n = fd < 0 ? 0 : p9_pread(fd, b, sizeof b, 0);
	if(fd >= 0) p9_close(fd);
	return n == sizeof b && !memcmp(b, "!<symlink>", sizeof b);
}

static long do_statx(int fd, const char *path, int flags, struct statx *st) {
	unsigned char d[PATH];
	char buf[PATH], cons[PATH];
	int n;
	if(!*path && !(flags & AT_EMPTY_PATH)) return -ENOENT;
	if(!*path && fd >= 0) n = p9_fstat(fd, d, sizeof d);
	else {
		if(!(path = resolve(fd, *path ? path : ".", buf))) return -EBADF;
		n = p9_stat(path, d, sizeof d);
	}
	if(n < 0) return fail();
	if(n < DMIN) return -EIO;
	unsigned mode = u32(d+DMODE);
	memset(st, 0, sizeof *st);
	st->stx_mask = 0x7ff;
	st->stx_blksize = 8192;
	st->stx_nlink = 1;
	st->stx_mode = (mode & 0777) | (mode & DMDIR ? S_IFDIR : S_IFREG);
	if(mode & DMAPPEND && *path && islink(path)) st->stx_mode = 0777 | S_IFLNK;
	if(!*path && p9_fd2path(fd, cons, sizeof cons) >= 0) {
		if(!strncmp(cons, "#|", 2)) st->stx_mode = 0600 | S_IFIFO;
		else if(!strcmp(cons, "/dev/cons") || !strcmp(cons, "/dev/null")) st->stx_mode = 0666 | S_IFCHR;
	}
	st->stx_ino = u64(d+DPATH);
	st->stx_dev_major = u16(d+2);
	st->stx_dev_minor = u32(d+4);
	st->stx_size = u64(d+DLENGTH);
	st->stx_blocks = (st->stx_size + 511) / 512;
	st->stx_atime.tv_sec = u32(d+DATIME);
	st->stx_mtime.tv_sec = st->stx_ctime.tv_sec = u32(d+DMTIME);
	return 0;
}

#ifndef __i386__
#include "kstat.h"
static long do_stat(int fd, const char *path, int flags, struct kstat *k) {
	struct statx s;
	long r = do_statx(fd, path, flags, &s);
	if(r < 0) return r;
	*k = (struct kstat){ .st_dev = s.stx_dev_minor, .st_ino = s.stx_ino, .st_mode = s.stx_mode, .st_nlink = 1, .st_size = s.stx_size,
		.st_blksize = s.stx_blksize, .st_blocks = s.stx_blocks, .st_atime_sec = s.stx_atime.tv_sec,
		.st_mtime_sec = s.stx_mtime.tv_sec, .st_ctime_sec = s.stx_ctime.tv_sec };
	return 0;
}
#endif

// A directory entry whose every field says "leave this alone".
static unsigned char *nochange(unsigned char *d) {
	memset(d, 0xff, DNAME);
	memset(d+DNAME, 0, DMIN-DNAME);
	put(d, DMIN-2, 2);
	return d;
}
static long change(int fd, const char *path, unsigned char *d, int n) {
	return (path ? p9_wstat(path, d, n) : p9_fwstat(fd, d, n)) < 0 ? fail() : 0;
}

static long do_open(int dir, const char *path, int flags, unsigned mode) {
	char buf[PATH];
	if(!(path = resolve(dir, path, buf))) return -EBADF;
	int m = flags & O_ACCMODE, fd = -1;
	if(m == O_ACCMODE) m = O_RDONLY;
	if(flags & O_CLOEXEC) m |= P9_CEXEC;
	if(flags & O_DIRECTORY) {
		int d = isdir(path);
		if(d < 0) return fail();
		if(!d) return -ENOTDIR;
	}
	if(!(flags & O_CREAT && flags & O_EXCL)) {
		fd = p9_open(path, m | (flags & O_TRUNC ? P9_TRUNC : 0));
		if(fd < 0) {
			long e = fail();
			if(e != -ENOENT || !(flags & O_CREAT)) return (flags & O_ACCMODE) && isdir(path) == 1 ? -EISDIR : e;
		}
	} else if(isdir(path) >= 0) return -EEXIST;
	if(fd < 0) fd = p9_create(path, m | P9_EXCL, mode & 0777);
	if(fd < 0) return fail();
	if(fd < NFD) fdflags[fd] = flags & ~(O_CREAT|O_EXCL|O_TRUNC|O_CLOEXEC);
	return fd;
}

static long do_write(int fd, const char *p, size_t n) {
	long long pos;
	if(!n) return 0;
	if(fd >= 0 && fd < NFD && fdflags[fd] & O_APPEND) p9_seek(&pos, fd, 0, 2);
	return check(p9_pwrite(fd, p, n, -1));
}

static long do_writev(int fd, const struct iovec *v, int n) {
	long total = 0;
	for(int i = 0; i < n; i++) {
		if(!v[i].iov_len) continue;
		long r = do_write(fd, v[i].iov_base, v[i].iov_len);
		if(r < 0) return total ? total : r;
		total += r;
		if((size_t)r < v[i].iov_len) break;
	}
	return total;
}

// One Plan 9 read at most: a second one could block after input has already arrived.
static long do_readv(int fd, const struct iovec *v, int n) {
	for(int i = 0; i < n; i++)
		if(v[i].iov_len) return check(p9_pread(fd, v[i].iov_base, v[i].iov_len, -1));
	return 0;
}

// Plan 9 entries are always bigger than the Linux ones made from them, so they fit.
static long do_getdents(int fd, char *out, size_t max) {
	unsigned char in[8192];
	long n = check(p9_pread(fd, in, max < sizeof in ? max : sizeof in, -1)), used = 0;
	if(n < 0) return n;
	for(unsigned char *p = in; p + DMIN <= in + n; p += 2 + u16(p)) {
		struct dirent *d = (struct dirent *)(out + used);
		unsigned len = u16(p+DNAME);
		d->d_ino = u64(p+DPATH);
		if(!d->d_ino) d->d_ino = 1;
		d->d_type = p[DQTYPE] & 0x80 ? DT_DIR : p[DQTYPE] & 0x40 ? DT_UNKNOWN : DT_REG;	// maybe a link
		memcpy(d->d_name, p+DNAME+2, len);
		d->d_name[len] = 0;
		d->d_reclen = (offsetof(struct dirent, d_name) + len + 1 + 7) & -8;
		d->d_off = used += d->d_reclen;
	}
	return used;
}

static long do_remove(int dir, const char *path, int wantdir) {
	char buf[PATH];
	if(!(path = resolve(dir, path, buf))) return -EBADF;
	int d = isdir(path);
	if(d < 0) return fail();
	if(d != wantdir) return d ? -EISDIR : -ENOTDIR;
	if(p9_remove(path) >= 0) return 0;
	long e = fail();
	if(d && e != -EACCES && e != -EROFS) return -ENOTEMPTY;	// servers word this many ways
	return e;
}

static long do_mkdir(int dir, const char *path, unsigned mode) {
	char buf[PATH];
	if(!(path = resolve(dir, path, buf))) return -EBADF;
	if(isdir(path) >= 0) return -EEXIST;
	int fd = p9_create(path, P9_EXCL, DMDIR | (mode & 0777));
	if(fd < 0) return fail();
	p9_close(fd);
	return 0;
}

// Plan 9 can rename a file only within its directory.
static long do_rename(int odir, const char *old, int ndir, const char *new) {
	char a[PATH], b[PATH];
	unsigned char d[DMIN+PATH];
	if(!(old = resolve(odir, old, a)) || !(new = resolve(ndir, new, b))) return -EBADF;
	const char *os = strrchr(old, '/'), *ns = strrchr(new, '/');
	size_t on = os ? os-old+1 : 0, nn = ns ? ns-new+1 : 0;
	int from = isdir(old), to;
	if(from < 0) return fail();
	if(on != nn || memcmp(old, new, on)) return -EXDEV;
	if(!strcmp(old, new)) return 0;
	if((to = isdir(new)) >= 0) {
		if(to != from) return to ? -EISDIR : -ENOTDIR;
		if(p9_remove(new) < 0) return fail();
	}
	const char *name = new + nn;
	size_t len = strlen(name);
	nochange(d);
	put(d, DMIN-2+len, 2);
	put(d+DNAME, len, 2);
	memcpy(d+DNAME+2, name, len);
	memset(d+DNAME+2+len, 0, 6);
	return change(-1, old, d, DMIN+len);
}

static long do_chmod(int fd, const char *path, unsigned mode) {
	unsigned char d[PATH], w[DMIN];
	int n = path ? p9_stat(path, d, sizeof d) : p9_fstat(fd, d, sizeof d);
	if(n < 0) return fail();
	nochange(w);
	put(w+DMODE, (u32(d+DMODE) & ~0777u) | (mode & 0777), 4);
	return change(fd, path, w, DMIN);
}

static long do_utimens(int fd, const char *path, const struct timespec *t) {
	unsigned char w[DMIN];
	char buf[PATH];
	long long now;
	if(path && !(path = resolve(fd, path, buf))) return -EBADF;
	p9_nsec(&now);
	nochange(w);
	for(int i = 0; i < 2; i++) {
		if(t && t[i].tv_nsec == UTIME_OMIT) continue;
		put(w + (i ? DMTIME : DATIME), !t || t[i].tv_nsec == UTIME_NOW ? now/1000000000 : t[i].tv_sec, 4);
	}
	return change(fd, path, w, DMIN);
}

static long do_truncate(int fd, const char *path, uint64_t len) {
	unsigned char w[DMIN];
	put(nochange(w)+DLENGTH, len, 8);
	return change(fd, path, w, DMIN);
}

static long do_seek(int fd, long long off, int whence, long long *res) {
	long long pos = -1;
	if(p9_seek(&pos, fd, off, whence) < 0 || pos < 0) return fail();
	*res = pos;
	return 0;
}

// Copy between files, as sendfile and copy_file_range do.
static long do_copy(int in, long long *inoff, int out, long long *outoff, size_t n) {
	char buf[8192];
	long r = check(p9_pread(in, buf, n < sizeof buf ? n : sizeof buf, inoff ? *inoff : -1));
	if(r <= 0) return r;
	r = check(p9_pwrite(out, buf, r, outoff ? *outoff : -1));
	if(r > 0 && inoff) *inoff += r;
	if(r > 0 && outoff) *outoff += r;
	return r;
}

static long do_mmap(size_t len, int flags, int fd, long long off) {
	char *a = pages(len);
	if(!a) return -ENOMEM;
	if(!(flags & MAP_ANONYMOUS))	// a private copy of the file
		for(size_t n = 0; n < len; ) {
			long r = p9_pread(fd, a+n, len-n, off+n);
			if(r < 0) { r = fail(); unpages(a, len); return r; }
			if(!r) break;
			n += r;
		}
	return (long)a;
}

static long do_random(char *p, size_t n) {
	int fd = p9_open("#c/random", 0);
	size_t got = 0;
	if(fd < 0) return fail();
	while(got < n) {
		long r = p9_pread(fd, p+got, n-got, -1);
		if(r <= 0) break;
		got += r;
	}
	p9_close(fd);
	return got;
}

static long readnum(const char *path) {
	char b[32];
	int fd = p9_open(path, 0), n = fd < 0 ? 0 : p9_pread(fd, b, sizeof b, -1);
	long v = 0;
	if(fd >= 0) p9_close(fd);
	for(int i = 0; i < n; i++) if(b[i] >= '0' && b[i] <= '9') v = v*10 + b[i]-'0';
	return v;
}

static long iscons(int fd) {
	char p[PATH];
	if(p9_fd2path(fd, p, sizeof p) < 0) return fail();
	size_t n = strlen(p);
	return n >= 5 && !strcmp(p+n-5, "/cons") ? 0 : -ENOTTY;
}

static _Noreturn void quit(const char *why, int n) {
	char b[32], *p = b + sizeof b;
	size_t len = strlen(why);
	*--p = 0;
	do *--p = '0' + n%10; while(n /= 10);
	p -= len;
	memcpy(p, why, len);
	for(;;) p9_exits(p);
}

static long do_sleep(long long sec, long nsec) {
	long long ms = sec*1000 + (nsec + 999999)/1000000;
	for(; ms > 0; ms -= 1000000000)
		if(p9_sleep(ms < 1000000000 ? ms : 1000000000) < 0) return fail();
	return 0;
}

#ifdef __i386__
#define LL(lo, hi) ((long long)((uint64_t)(uint32_t)(lo) | (uint64_t)(uint32_t)(hi) << 32))	// a 64-bit argument comes in two halves
#else
#define LL(lo, hi) ((long long)(lo))
// 32-bit Linux has a second, 64-bit version of each call that takes a time
#define SYS_clock_gettime64 SYS_clock_gettime
#define SYS_clock_getres_time64 SYS_clock_getres
#define SYS_clock_nanosleep_time64 SYS_clock_nanosleep
#define SYS_utimensat_time64 SYS_utimensat
#endif

hidden long __p9_syscall(long n, long a, long b, long c, long d, long e, long f) {
	char buf[PATH];
	const char *s = (const char *)a;
	long r;
	switch(n) {
	case SYS_read: return check(p9_pread(a, (void *)b, c, -1));
	case SYS_write: return do_write(a, (char *)b, c);
	case SYS_readv: return do_readv(a, (void *)b, c);
	case SYS_writev: return do_writev(a, (void *)b, c);
	case SYS_pread64: return check(p9_pread(a, (void *)b, c, LL(d, e)));
	case SYS_pwrite64: return check(p9_pwrite(a, (void *)b, c, LL(d, e)));
	case SYS_openat: return do_open(a, (char *)b, c, d);
	case SYS_close: if(a >= 0 && a < NFD) fdflags[a] = 0; return check(p9_close(a));
	case SYS_statx: return do_statx(a, (char *)b, c, (void *)e);
	case SYS_getdents64: return do_getdents(a, (void *)b, c);
	case SYS_unlinkat: return do_remove(a, (char *)b, c & AT_REMOVEDIR ? 1 : 0);
	case SYS_mkdirat: return do_mkdir(a, (char *)b, c);
	case SYS_renameat: return do_rename(a, (char *)b, c, (char *)d);
	case SYS_fchmod: return do_chmod(a, 0, b);
	case SYS_fchmodat: return (s = resolve(a, (char *)b, buf)) ? do_chmod(-1, s, c) : -EBADF;
	case SYS_utimensat_time64: return do_utimens(a, (char *)b, (void *)c);
	case SYS_truncate: return do_truncate(-1, s, LL(b, c));
	case SYS_ftruncate: return do_truncate(a, 0, LL(b, c));
	case SYS_faccessat: return !(s = resolve(a, (char *)b, buf)) ? -EBADF : isdir(s) < 0 ? fail() : 0;
	case SYS_readlinkat: return !(s = resolve(a, (char *)b, buf)) ? -EBADF : isdir(s) < 0 ? fail() : -EINVAL;
	case SYS_chdir: return check(p9_chdir(s));
	case SYS_getcwd:
		if((r = p9_open(".", 0)) < 0) return fail();
		n = p9_fd2path(r, (char *)a, b);
		p9_close(r);
		return n < 0 ? fail() : (long)strlen(s) + 1;
	case SYS_dup: return check(p9_dup(a, -1));
	case SYS_dup3: return check(p9_dup(a, b));
	case SYS_pipe2: return check(p9_pipe((int *)a));
	case SYS_sendfile: return do_copy(b, (void *)c, a, 0, d);
	case SYS_copy_file_range: return do_copy(a, (void *)b, c, (void *)d, e);
#ifdef __i386__
	case SYS_open: return do_open(AT_FDCWD, s, b, c);
	case SYS__llseek: return do_seek(a, LL(c, b), e, (void *)d);
	case SYS_unlink: return do_remove(AT_FDCWD, s, 0);
	case SYS_rmdir: return do_remove(AT_FDCWD, s, 1);
	case SYS_mkdir: return do_mkdir(AT_FDCWD, s, b);
	case SYS_rename: return do_rename(AT_FDCWD, s, AT_FDCWD, (char *)b);
	case SYS_chmod: return do_chmod(-1, s, b);
	case SYS_access: return isdir(s) < 0 ? fail() : 0;
	case SYS_readlink: return isdir(s) < 0 ? fail() : -EINVAL;	// there are no symbolic links
	case SYS_dup2: return check(p9_dup(a, b));
	case SYS_pipe: return check(p9_pipe((int *)a));
	case SYS_mmap2: return do_mmap(b, d, e, (long long)(unsigned long)f * 4096);
	case SYS_set_thread_area: __p9_tp = a; return 0;
#else
	case SYS_lseek: { long long pos; long r = do_seek(a, b, c, &pos); return r < 0 ? r : pos; }
	case SYS_mmap: return do_mmap(b, d, e, f);
	case SYS_fstat: return do_stat(a, "", AT_EMPTY_PATH, (void *)b);
	case SYS_fstatat: return do_stat(a, (char *)b, d, (void *)c);
	case SYS_renameat2: return do_rename(a, (char *)b, c, (char *)d);
#endif
	case SYS_fsync: case SYS_fdatasync: return 0;
	case SYS_fcntl:
		switch(b) {
		case F_DUPFD: case F_DUPFD_CLOEXEC: return check(p9_dup(a, -1));
		case F_GETFD: case F_SETFD: return 0;
		case F_GETFL: return a >= 0 && a < NFD ? fdflags[a] : 0;
		case F_SETFL: if(a >= 0 && a < NFD) fdflags[a] = (fdflags[a] & O_ACCMODE) | (c & ~O_ACCMODE); return 0;
		}
		return -EINVAL;
	case SYS_ioctl:
		if(b != TIOCGWINSZ) return -ENOTTY;
		if((r = iscons(a)) == 0) *(struct winsize *)c = (struct winsize){0};
		return r;

	case SYS_munmap: unpages((char *)a, b); return 0;
	case SYS_mprotect: case SYS_madvise: return 0;
	case SYS_mremap: return -ENOMEM;	// makes realloc copy

	case SYS_clock_gettime64: {
		long long t;
		struct timespec *ts = (void *)b;
		p9_nsec(&t);
		ts->tv_sec = t / 1000000000;
		ts->tv_nsec = t % 1000000000;
		return 0;
	}
	case SYS_clock_getres_time64:
		if(b) *(struct timespec *)b = (struct timespec){ .tv_nsec = 1 };
		return 0;
	case SYS_clock_nanosleep_time64: {
		const struct timespec *t = (void *)c;
		long long now = 0;
		if(b) p9_nsec(&now);	// an absolute time
		now = t->tv_sec*1000000000LL + t->tv_nsec - now;
		return now > 0 ? do_sleep(now/1000000000, now%1000000000) : 0;
	}
	case SYS_nanosleep: return do_sleep(((long *)a)[0], ((long *)a)[1]);

	case SYS_getrandom: return do_random((char *)a, b);
	case SYS_set_tid_address: return 1;
	case SYS_getpid: case SYS_gettid: return readnum("#c/pid");
	case SYS_getppid: return readnum("#c/ppid");
	case SYS_getuid: case SYS_geteuid: case SYS_getgid: case SYS_getegid: return 0;
	case SYS_rt_sigaction: case SYS_rt_sigprocmask: return 0;
	case SYS_tkill: quit("signal ", b);
	case SYS_exit: case SYS_exit_group:
		if(!a) for(;;) p9_exits(0);
		quit("", a & 255);
	}
	return -ENOSYS;
}

// ---- startup

int main();
hidden int __libc_start_main(int (*)(), int, char **, void (*)(), void (*)(), void (*)());

// Plan 9 keeps environment variables as files in /env. Returns how many there are.
static size_t loadenv(char *out, size_t max, char **vars, int maxvars) {
	unsigned char dir[4096];
	size_t used = 0;
	int nv = 0, fd = p9_open("#e", 0);
	long n;
	while(fd >= 0 && (n = p9_pread(fd, dir, sizeof dir, -1)) > 0)
		for(unsigned char *p = dir; p + DMIN <= dir + n; p += 2 + u16(p)) {
			unsigned len = u16(p+DNAME);
			uint64_t size = u64(p+DLENGTH);
			char path[PATH] = "#e/", *v = out + used;
			if(nv == maxvars-1 || len > 200 || size > 8192 || used + len + size + 2 > max || memchr(p+DNAME+2, '#', len)) continue;
			memcpy(path+3, p+DNAME+2, len);
			path[3+len] = 0;
			int f = p9_open(path, 0);
			if(f < 0) continue;
			long got = p9_pread(f, v+len+1, size, 0);
			p9_close(f);
			if(got < 0) continue;
			if(!strcmp(path+3, "home")) strcpy(path+3, "HOME");
			if(!strcmp(path+3, "user")) strcpy(path+3, "USER");
			memcpy(v, path+3, len);
			v[len] = '=';
			while(got && !v[len+got]) got--;
			for(long i = 1; i < got; i++) if(!v[len+i]) v[len+i] = ' ';	// rc lists
			v[len+1+got] = 0;
			vars[nv++] = v;
			used += len + got + 2;
		}
	if(fd >= 0) p9_close(fd);
	vars[nv] = 0;
	return nv;
}

// musl wants argv, the environment and a few facts about the system laid out as Linux does it.
__attribute__((used)) static _Noreturn void start(long *sp) {
	enum { MAXENV = 512, ENVSPACE = 65536 };
	static unsigned random[4];
	int argc = sp[0];
	char **v = pages((argc + MAXENV + 16) * sizeof *v), *space = pages(ENVSPACE);
	if(!v || !space) p9_exits("out of memory");
	memcpy(v, sp+1, argc * sizeof *v);
	char **p = v + argc + 1;
	p += loadenv(space, ENVSPACE, p, MAXENV) + 1;
	do_random((char *)random, sizeof random);
	size_t *aux = (size_t *)p;
	*aux++ = AT_PAGESZ; *aux++ = PAGE;
	*aux++ = AT_RANDOM; *aux++ = (size_t)random;
	*aux = AT_NULL;
	__libc_start_main(main, argc, v, 0, 0, 0);
	for(;;) p9_exits(0);
}

// The kernel starts us with argc at 0(SP). Give floating point the settings C expects: no traps.
#ifdef __i386__
__asm__(".text\n.globl _start\n_start:\n\tmovl %esp, %eax\n\txorl %ebp, %ebp\n\tandl $-16, %esp\n"
	"\tsubl $12, %esp\n\tfninit\n\tmovl $0x1f80, (%esp)\n\tldmxcsr (%esp)\n\tpushl %eax\n\tcall start\n");
#else
__asm__(".text\n.globl _start\n_start:\n\tmov x0, sp\n\tand x1, x0, #-16\n\tmov sp, x1\n\tmov x29, #0\n\tmov x30, #0\n\tmsr fpcr, xzr\n\tbl start\n");
#endif
