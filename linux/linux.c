// linux: runs unmodified arm64 Linux programs on Plan 9.
//
// It loads the program and its dynamic linker as Linux would. A Linux program asks its kernel for things with
// the "svc" instruction; as code is loaded, each one is replaced by a jump to entry() below, which does the
// same job with Plan 9 system calls. Files are handled by ../port/syscall.c, the rest here.
//
// This code runs on Plan 9's own stack segment, which stays private to each process even when the rest of
// memory is shared. So each thread has its own "kernel stack" at the same address. Linux stacks live in the
// shared arena. Nothing here may use errno or other thread-local C library state.
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../port/plan9call.h"
#define hidden __attribute__((visibility("hidden")))

PLAN9(int, close, 4, int);
PLAN9(int, dup, 5, int, int);
PLAN9(int, exec, 7, const char *, char **);
PLAN9(int, exits, 8, const char *);
PLAN9(int, open, 14, const char *, int);
PLAN9(int, sleep, 17, int);
PLAN9(int, rfork, 19, int);
PLAN9(int, pipe, 21, int *);
PLAN9(int, create, 22, const char *, int, unsigned);
PLAN9(int, fd2path, 23, int, char *, unsigned);
PLAN9(long, segbrk, 12, uintptr_t, uintptr_t);
PLAN9(int, notify, 28, void *);
PLAN9(int, noted, 29, int);
PLAN9(long, segattach, 30, int, const char *, uintptr_t, size_t);
PLAN9(int, segfree, 32, uintptr_t, size_t);
PLAN9(int, segflush, 33, uintptr_t, size_t);
PLAN9(int, semacquire, 37, int *, int);
PLAN9(int, semrelease, 38, int *, int);
PLAN9(int, errstr, 41, char *, unsigned);
PLAN9(int, stat, 42, const char *, void *, unsigned);
PLAN9(int, fstat, 43, int, void *, unsigned);
PLAN9(int, await, 47, char *, int);
PLAN9(long, pread, 50, int, void *, long, long long);
PLAN9(long, pwrite, 51, int, const void *, long, long long);
PLAN9(int, tsemacquire, 52, int *, unsigned long);
PLAN9(long, nsec, 53);
hidden long __p9_syscall(long, long, long, long, long, long, long);

enum { FUTEX_WAIT, FUTEX_WAKE, FUTEX_REQUEUE = 3, FUTEX_CMP_REQUEUE, FUTEX_WAIT_BITSET = 9, FUTEX_WAKE_BITSET };
enum { RFENVG = 2, RFFDG = 4, RFPROC = 16, RFMEM = 32, RFNOWAIT = 64, RFCENVG = 2048 };
enum { SG_CEXEC = 0100 };	// gone after exec
enum { PAGE = 4096, PATH = 1024, NFD = 1024, NTHREAD = 512, NCHILD = 256, RING = 65536 };
#define ARENA 0x100000000ul		// Linux memory: three segments, the biggest Plan 9 allows
#define SEGSIZE 0x200000000ul
#define ARENAEND (ARENA + 3*SEGSIZE)

// What entry() saves. x16 and the return address into the trampoline are also on the Linux stack.
typedef struct Frame { uint64_t x[31], sp, nzcv, fpcr; __uint128_t q[32]; } Frame;

typedef struct Thread {
	int pid;		// 0: free
	int helper;		// ours, not the program's
	int sem;		// what this thread sleeps on
	int *wait;		// the futex it waits for
	unsigned bits;
	struct Thread *next;
	int *cleartid;
	uint64_t mask, pending;
	void *stack;		// to unmap once the thread is gone
	size_t stacklen;
} Thread;

typedef struct Private { uintptr_t ktop; Thread *self; } Private;	// in the private stack
hidden Private *priv;
#define me (priv->self)

static Thread threads[NTHREAD];
static int mainpid, exiting, exitcode, trace;
static char self[PATH], exe[PATH];

typedef struct { void (*fn)(); unsigned long flags; void (*restorer)(void); uint64_t mask; } Action;
static Action actions[65];
static uint64_t pending;		// signals for the process as a whole

// ---- small tools

static void lock(int *l) { while(__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) p9_sleep(0); }
static void unlock(int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static void say(const char *fmt, ...) {
	char b[512];
	va_list a;
	va_start(a, fmt);
	int n = vsnprintf(b, sizeof b, fmt, a);
	va_end(a);
	p9_pwrite(2, b, n < (int)sizeof b ? n : (int)sizeof b - 1, -1);
}

static long fail(void) {	// the error number for the last Plan 9 error
	char e[128] = "";
	p9_errstr(e, sizeof e);
	return strstr(e, "interrupted") ? -EINTR : strstr(e, "exist") ? -ENOENT : strstr(e, "memory") ? -ENOMEM : -EIO;
}

static void tell(int pid, const char *file, const char *msg) {
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/%s", pid, file);
	int fd = p9_open(p, 1);
	if(fd < 0) return;
	p9_pwrite(fd, msg, strlen(msg), -1);
	p9_close(fd);
}

static _Noreturn void die(int code) {	// this process only
	char b[16];
	snprintf(b, sizeof b, "%d", code);
	for(;;) p9_exits(code ? b : 0);
}

static void finishwrites(void);

static _Noreturn void exitall(int code) {
	if(!exiting && code < 128) finishwrites();
	if(!__atomic_exchange_n(&exiting, 1, __ATOMIC_SEQ_CST)) {
		exitcode = code;
		int pid = me->pid;
		for(int i = 0; i < NTHREAD; i++)
			if(threads[i].pid && threads[i].pid != pid && threads[i].pid != mainpid) tell(threads[i].pid, "ctl", "kill");
		if(pid != mainpid) tell(mainpid, "note", "linux exit");
	}
	die(exitcode);
}

static _Noreturn void panic(const char *why) {
	char e[128] = "";
	p9_errstr(e, sizeof e);
	say("linux: %s: %s\n", why, e);
	exitall(127);
}

// ---- memory: which parts of the arena are in use, as a sorted list of ranges

typedef struct { uintptr_t a, e; } Range;
static Range used[16384];
static int nused, memlock;

static struct { uintptr_t a, e; char name[48]; } images[64];	// for crash reports
static int nimages;

static int firstafter(uintptr_t a) {	// the first range that ends after a
	int lo = 0, hi = nused;
	while(lo < hi) { int m = (lo+hi)/2; if(used[m].e > a) hi = m; else lo = m+1; }
	return lo;
}

static void drop(uintptr_t a, uintptr_t e) {
	for(int i = firstafter(a); i < nused && used[i].a < e; ) {
		Range r = used[i];
		if(r.a < a && r.e > e) {
			if(nused == sizeof used/sizeof used[0]) panic("too many memory ranges");
			memmove(used+i+1, used+i, (nused++ - i) * sizeof *used);
			used[i].e = a; used[i+1].a = e;
			return;
		}
		if(r.a < a) used[i++].e = a;
		else if(r.e > e) { used[i].a = e; return; }
		else memmove(used+i, used+i+1, (--nused - i) * sizeof *used);
	}
}

static void take(uintptr_t a, uintptr_t e) {
	int i = firstafter(a);
	if(i > 0 && used[i-1].e == a) {
		used[i-1].e = e;
		if(i < nused && used[i].a == e) { used[i-1].e = used[i].e; memmove(used+i, used+i+1, (--nused - i) * sizeof *used); }
	} else if(i < nused && used[i].a == e) used[i].a = a;
	else {
		if(nused == sizeof used/sizeof used[0]) panic("too many memory ranges");
		memmove(used+i+1, used+i, (nused++ - i) * sizeof *used);
		used[i] = (Range){a, e};
	}
}

// Give pages back; they read as zero afterwards. The kernel takes 32-bit sizes and one segment at a time.
static void freepages(uintptr_t a, size_t n) {
	while(n) {
		size_t k = SEGSIZE - (a - ARENA) % SEGSIZE;
		if(k > n) k = n;
		if(k > 1<<30) k = 1<<30;
		p9_segfree(a, k);
		a += k; n -= k;
	}
}

static uintptr_t find(uintptr_t from, size_t n) {
	uintptr_t a = from;
	for(int i = firstafter(from); i < nused && used[i].a < a + n; i++) a = used[i].e;
	return a + n <= ARENAEND ? a : 0;
}

static void *getmemnear(uintptr_t from, size_t n) {	// zeroed
	n = (n + PAGE-1) & -PAGE;
	lock(&memlock);
	uintptr_t a = find(from, n);
	if(a) take(a, a+n);
	unlock(&memlock);
	return (void *)a;
}

static void *getmem(size_t n) { return getmemnear(ARENA, n); }

static void sync_code(uintptr_t a, size_t n) {
	uintptr_t e = a + n;
	for(uintptr_t p = a & -64; p < e; p += 64) __asm__("dc cvau, %0"::"r"(p));
	__asm__("dsb ish");
	for(uintptr_t p = a & -64; p < e; p += 64) __asm__("ic ivau, %0"::"r"(p));
	__asm__("dsb ish\n\tisb");
}

// Does the code just before an svc set x8, the system call number? If not, it is data that looks like one.
static int realsvc(uint32_t *base, uint32_t *p) {
	for(int i = 1; i <= 24 && p - i >= base; i++) {
		uint32_t w = p[-i];
		if((w & 0x7f80001f) == 0x52800008 || (w & 0x7fe0ffff) == 0x2a0003e8 || (w & 0xfffffc1f) == 0x93407c08 || (w & 0xbfc0001f) == 0xb9400008) return 1;
	}
	return 0;
}

hidden void entry(void);

// Point every svc in [a, a+n) at a trampoline of its own:
//	stp x16, x30, [sp, #-16]!; bl common; ldp x16, x30, [sp], #16; b back
static void patch(uintptr_t a, size_t n) {
	static uint32_t *pool, *end;
	static int patchlock;
	uint32_t *code = (uint32_t *)a, *first = 0, *common = 0;
	lock(&patchlock);
	for(size_t i = 0; i < n/4; i++) {
		if(code[i] != 0xd4000001 || !realsvc(code, code+i)) continue;
		long away = pool ? (char *)pool - (char *)(code+i) : LONG_MAX;
		if(!pool || pool + 8 > end || away > 120<<20 || away < -(120<<20) || !common) {
			if(!pool || pool + 8 > end || away > 120<<20 || away < -(120<<20)) {
				if(first) sync_code((uintptr_t)first, (char *)pool - (char *)first);
				pool = getmemnear(a, 16384);	// a jump reaches 128 MB
				if(!pool) panic("no room for trampolines");
				end = pool + 16384/4;
				first = 0;
			}
			if(!first) first = pool;
			common = pool;
			pool[0] = 0x58000050;	// ldr x16, 8
			pool[1] = 0xd61f0200;	// br x16
			*(uint64_t *)(pool+2) = (uint64_t)entry;
			pool += 4;
		}
		pool[0] = 0xa9bf7bf0;
		pool[1] = 0x94000000 | ((common - (pool+1)) & 0x3ffffff);
		pool[2] = 0xa8c17bf0;
		pool[3] = 0x14000000 | ((code+i+1 - (pool+3)) & 0x3ffffff);
		code[i] = 0x14000000 | ((pool - (code+i)) & 0x3ffffff);
		pool += 4;
	}
	if(first) sync_code((uintptr_t)first, (char *)pool - (char *)first);
	unlock(&patchlock);
}

static long do_mmap(uintptr_t a, size_t n, int prot, int flags, int fd, long off) {
	size_t len = n;
	n = (n + PAGE-1) & -PAGE;
	if(!n || a & (PAGE-1) || off & (PAGE-1)) return -EINVAL;
	if(n > ARENAEND - ARENA) return -ENOMEM;
	int inside = a >= ARENA && a + n <= ARENAEND;
	lock(&memlock);
	if(flags & (MAP_FIXED|MAP_FIXED_NOREPLACE)) {
		int taken = inside ? firstafter(a) : 0;
		taken = taken < nused && used[taken].a < a + n;
		if(!inside || (taken && !(flags & MAP_FIXED))) { unlock(&memlock); return inside ? -EEXIST : -ENOMEM; }
		if(taken) freepages(a, n);
		drop(a, a+n);
	} else {
		uintptr_t w = inside ? find(a, n) : 0;
		a = w == a && w ? w : find(ARENA, n);
		if(!a) { unlock(&memlock); return -ENOMEM; }
	}
	take(a, a+n);
	unlock(&memlock);
	if(!(flags & MAP_ANONYMOUS)) {
		for(size_t got = 0; got < len; ) {
			long r = p9_pread(fd, (char *)a+got, len-got, off+got);
			if(r < 0) return fail();
			if(!r) break;
			got += r;
		}
		if(prot & PROT_EXEC) {
			char p[PATH];
			int i = nimages;
			patch(a, len & -4);
			sync_code(a, n);
			if(i < 64 && p9_fd2path(fd, p, sizeof p) >= 0) {
				images[i].a = a; images[i].e = a + n;
				char *s = strrchr(p, '/');
				snprintf(images[i].name, sizeof images[i].name, "%s", s ? s+1 : p);
				nimages++;
			}
		}
	}
	return a;
}

static long do_munmap(uintptr_t a, size_t n) {
	n = (n + PAGE-1) & -PAGE;
	if(!n || a & (PAGE-1) || a < ARENA || a + n > ARENAEND || a + n < a) return -EINVAL;
	lock(&memlock);
	for(int i = firstafter(a); i < nused && used[i].a < a + n; i++) {
		uintptr_t s = used[i].a > a ? used[i].a : a, e = used[i].e < a+n ? used[i].e : a+n;
		freepages(s, e-s);
	}
	drop(a, a+n);
	unlock(&memlock);
	return 0;
}

static long do_mremap(uintptr_t a, size_t old, size_t n, int flags) {
	old = (old + PAGE-1) & -PAGE; n = (n + PAGE-1) & -PAGE;
	int i = firstafter(a);
	if(i == nused || used[i].a > a || used[i].e < a + old) return -EFAULT;
	if(n <= old) { if(n < old) do_munmap(a+n, old-n); return a; }
	lock(&memlock);
	i = firstafter(a);
	if(used[i].e == a + old && a + n <= ARENAEND && find(a+old, n-old) == a+old) { take(a+old, a+n); unlock(&memlock); return a; }
	unlock(&memlock);
	if(!(flags & MREMAP_MAYMOVE)) return -ENOMEM;
	void *b = getmem(n);
	if(!b) return -ENOMEM;
	memcpy(b, (void *)a, old);
	do_munmap(a, old);
	return (long)b;
}

// ---- waiting: futexes, made from one Plan 9 semaphore per thread

static Thread *waiters;
static int waitlock;

static long left(long end) { long t = end - p9_nsec(); return t <= 0 ? 0 : (t + 999999)/1000000; }

static uint64_t deliverable(void) { return (pending | me->pending) & ~me->mask; }

static long do_wait(int *a, int val, long end, unsigned bits) {		// end: when to give up, in ns; 0 is never
	Thread *t = me, **p;
	lock(&waitlock);
	if(__atomic_load_n(a, __ATOMIC_SEQ_CST) != val) { unlock(&waitlock); return -EAGAIN; }
	t->wait = a; t->bits = bits; t->next = 0; t->sem = 0;
	for(p = &waiters; *p; p = &(*p)->next);
	*p = t;
	unlock(&waitlock);
	long r = 0;
	for(;;) {
		long ms = end ? left(end) : 0;
		if(end && !ms) r = -ETIMEDOUT;
		else if(end && ms < 3 && !__atomic_load_n(&t->sem, __ATOMIC_SEQ_CST)) { p9_sleep(0); if(!t->helper && deliverable()) r = -EINTR; }	// too short for the kernel's clock
		else if(!end ? p9_semacquire(&t->sem, 1) > 0 : p9_tsemacquire(&t->sem, ms/10 + 1) > 0) return 0;	// it counts clock ticks, which come late on a busy machine
		else if(!t->helper && deliverable()) r = -EINTR;
		if(!r) continue;
		lock(&waitlock);
		int woken = !t->wait;
		if(!woken) {
			for(p = &waiters; *p != t; p = &(*p)->next);
			*p = t->next;
			t->wait = 0;
		}
		unlock(&waitlock);
		if(!woken) return r;
		while(p9_semacquire(&t->sem, 1) <= 0);
		return 0;
	}
}

static long do_wake(int *a, int n, unsigned bits, int move, int *to) {
	Thread *w[NTHREAD], **p;
	int nw = 0, moved = 0;
	lock(&waitlock);
	for(p = &waiters; *p; ) {
		Thread *t = *p;
		if(t->wait == a && t->bits & bits) {
			if(nw < n) { *p = t->next; t->wait = 0; w[nw++] = t; continue; }
			if(moved >= move) break;
			t->wait = to; moved++;
		}
		p = &t->next;
	}
	unlock(&waitlock);
	for(int i = 0; i < nw; i++) p9_semrelease(&w[i]->sem, 1);
	return nw + moved;
}

static long until(const struct timespec *t, int absolute) {
	if(!t) return 0;
	long ns = t->tv_sec > 4000000000l ? 4000000000000000000l : t->tv_sec*1000000000l + t->tv_nsec;
	if(!absolute) ns += p9_nsec();
	return ns > 0 ? ns : 1;
}

static long do_futex(int *a, int op, int val, void *t, int *b, unsigned val3) {
	int cmd = op & 127;
	switch(cmd) {
	case FUTEX_WAIT: return do_wait(a, val, until(t, 0), ~0u);
	case FUTEX_WAIT_BITSET: return do_wait(a, val, until(t, 1), val3);
	case FUTEX_WAKE: return do_wake(a, val, ~0u, 0, 0);
	case FUTEX_WAKE_BITSET: return do_wake(a, val, val3, 0, 0);
	case FUTEX_CMP_REQUEUE: if(__atomic_load_n(a, __ATOMIC_SEQ_CST) != (int)val3) return -EAGAIN;	// fall through
	case FUTEX_REQUEUE: return do_wake(a, val, ~0u, (int)(long)t, b);
	}
	return -ENOSYS;
}

// Something a poll() or a blocking read might be waiting for has happened.
static int news;
static void announce(void) { __atomic_add_fetch(&news, 1, __ATOMIC_SEQ_CST); do_wake(&news, INT_MAX, ~0u, 0, 0); }

// ---- processes

static Thread *newthread(int helper) {
	for(int i = 0; i < NTHREAD; i++) {
		int zero = 0;
		if(!threads[i].pid && __atomic_compare_exchange_n(&threads[i].pid, &zero, -1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
			Thread *t = threads + i;
			t->helper = helper; t->wait = 0; t->cleartid = 0; t->pending = 0; t->stack = 0; t->mask = 0;
			return t;
		}
	}
	return 0;
}

static _Noreturn void endthread(void) {
	Thread *t = me;
	if(t->cleartid) { __atomic_store_n(t->cleartid, 0, __ATOMIC_SEQ_CST); do_wake(t->cleartid, 1, ~0u, 0, 0); }
	if(t->stack) do_munmap((uintptr_t)t->stack, t->stacklen);
	int pid = t->pid;
	__atomic_store_n(&t->pid, 0, __ATOMIC_SEQ_CST);
	if(pid == mainpid) {	// whoever waits for the program waits for this process
		me = newthread(1);
		me->pid = pid;
		for(;;) p9_sleep(1000000000);
	}
	for(;;) p9_exits(0);
}

// Run fn(arg) in a process of ours that shares memory. Returns its thread.
static Thread *helper(void (*fn)(void *), void *arg) {
	Thread *t = newthread(1);
	if(!t) return 0;
	int pid = p9_rfork(RFPROC|RFMEM|RFNOWAIT);
	if(pid < 0) { t->pid = 0; return 0; }
	if(!pid) {
		me = t;
		while(__atomic_load_n(&t->pid, __ATOMIC_SEQ_CST) == -1) p9_sleep(0);
		fn(arg);
		endthread();
	}
	__atomic_store_n(&t->pid, pid, __ATOMIC_SEQ_CST);
	return t;
}

static struct Child { int pid, done, status; } children[NCHILD];
static int childlock;

static void raise_signal(Thread *t, int sig);

#include "files.h"

static long do_clone(Frame *f, unsigned long flags, uintptr_t sp, int *ptid, uintptr_t tls, int *ctid) {
	uintptr_t tp;
	__asm__("mrs %0, tpidr_el0":"=r"(tp));
	if(flags & CLONE_SETTLS) tp = tls;
	if(sp) {	// the trampoline takes these two back off the new stack
		sp -= 16;
		memcpy((void *)sp, (void *)f->sp, 16);
	}
	if(flags & CLONE_VM && !(flags & CLONE_VFORK)) {
		Thread *t = newthread(0);
		if(!t) return -EAGAIN;
		t->mask = me->mask;
		t->cleartid = flags & CLONE_CHILD_CLEARTID ? ctid : 0;
		int pid = p9_rfork(RFPROC|RFMEM|RFNOWAIT);
		if(pid < 0) { t->pid = 0; return -EAGAIN; }
		if(pid) {
			if(flags & CLONE_PARENT_SETTID) *ptid = pid;
			__atomic_store_n(&t->pid, pid, __ATOMIC_SEQ_CST);
			return pid;
		}
		me = t;
		while(__atomic_load_n(&t->pid, __ATOMIC_SEQ_CST) == -1) p9_sleep(0);
		if(flags & CLONE_CHILD_SETTID) *ctid = t->pid;
	} else {
		// A separate process. Plan 9 lets only the parent wait, and only by blocking, so a helper is the parent.
		struct Child *c = 0;
		lock(&childlock);
		for(int i = 0; i < NCHILD && !c; i++) if(!children[i].pid) c = children + i;
		if(c) *c = (struct Child){-1, 0, 0};
		unlock(&childlock);
		Thread *h = c ? newthread(1) : 0, *caller = me;
		if(!h) return -EAGAIN;
		int hpid = p9_rfork(RFPROC|RFMEM|RFNOWAIT);
		if(hpid < 0) { h->pid = 0; c->pid = 0; return -EAGAIN; }
		if(hpid) {
			int pid;
			__atomic_store_n(&h->pid, hpid, __ATOMIC_SEQ_CST);
			while((pid = __atomic_load_n(&c->pid, __ATOMIC_SEQ_CST)) == -1) p9_sleep(0);
			if(pid == -2) { c->pid = 0; return -EAGAIN; }
			return pid;
		}
		me = h;
		int pid = p9_rfork(RFPROC|RFFDG|RFENVG);
		if(pid) {
			__atomic_store_n(&c->pid, pid < 0 ? -2 : pid, __ATOMIC_SEQ_CST);
			if(pid > 0) reap(c, pid);
			while(__atomic_load_n(&h->pid, __ATOMIC_SEQ_CST) == -1) p9_sleep(0);
			endthread();
		}
		// the child: alone in a copy of everything
		uint64_t mask = caller->mask;
		memset(threads, 0, sizeof threads);
		memset(children, 0, sizeof children);
		waiters = 0; pending = 0;
		waitlock = memlock = childlock = 0;
		me = threads;
		me->mask = mask;
		me->pid = mainpid = __p9_syscall(SYS_getpid, 0, 0, 0, 0, 0, 0);
		if(flags & CLONE_CHILD_SETTID) *ctid = me->pid;
		forkfiles();
	}
	if(sp) f->sp = sp;
	__asm__("msr tpidr_el0, %0"::"r"(tp));
	return 0;
}

static long do_wait4(int pid, int *status, int options) {
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST), any = 0;
		lock(&childlock);
		for(int i = 0; i < NCHILD; i++) {
			struct Child *c = children + i;
			if(c->pid <= 0 || (pid > 0 && c->pid != pid)) continue;
			any = 1;
			if(!c->done) continue;
			int p = c->pid;
			if(status) *status = c->status;
			c->pid = 0;
			unlock(&childlock);
			return p;
		}
		unlock(&childlock);
		if(!any) return -ECHILD;
		if(options & WNOHANG) return 0;
		if(do_wait(&news, seen, 0, ~0u) == -EINTR) return -EINTR;
	}
}

static int islinux(int fd) {
	unsigned char h[20];
	return p9_pread(fd, h, 20, 0) == 20 && !memcmp(h, "\177ELF\2\1", 6) && h[18] == EM_AARCH64;
}

static long do_execve(const char *path, char **argv, char **envp) {
	char line[256], full[PATH];
	char *pre[8];
	int npre = 0, argc = 0, fd;
	if(!strcmp(path, "/proc/self/exe")) path = exe;
	while(argv[argc]) argc++;
	const char *argv0 = argv[0] ? argv[0] : path;
	if((fd = p9_open(path, 0)) < 0) return -ENOENT;
	long n = p9_pread(fd, line, sizeof line - 1, 0);
	if(n > 2 && line[0] == '#' && line[1] == '!') {		// #!interpreter [argument]
		line[n] = 0;
		line[strcspn(line, "\n")] = 0;
		char *in = line + 2 + strspn(line+2, " "), *arg = in + strcspn(in, " ");
		if(*arg) { *arg++ = 0; arg += strspn(arg, " "); }
		size_t l = strlen(in);
		if(l > 4 && !strcmp(in+l-4, "/env") && *arg) {	// #!/usr/bin/env node
			static const char *dirs[] = {"/usr/bin", "/bin", "/usr/local/bin"};
			for(int i = 0; i < 3; i++) {
				snprintf(full, sizeof full, "%s/%s", dirs[i], arg);
				int t = p9_open(full, 0);
				if(t >= 0) { p9_close(t); break; }
			}
			in = full; arg = "";
		}
		p9_close(fd);
		if((fd = p9_open(in, 0)) < 0) return -ENOENT;
		pre[npre++] = in;
		if(*arg) pre[npre++] = arg;
		pre[npre++] = (char *)path;
		argv0 = path = in;
	}
	int linux_ = islinux(fd);
	p9_close(fd);
	char **v = getmem((argc + 16) * sizeof *v), **o = v;
	if(linux_) {
		*o++ = "linux"; *o++ = "-0"; *o++ = (char *)argv0;
		if(npre) for(int i = 0; i < npre; i++) *o++ = pre[i];
		else *o++ = (char *)path;
	} else if(npre) for(int i = 0; i < npre; i++) *o++ = pre[i];
	else *o++ = (char *)argv0;
	for(int i = 1; i < argc; i++) *o++ = argv[i];
	p9_rfork(RFCENVG);
	for(char **e = envp; e && *e; e++) {
		char *eq = strchr(*e, '=');
		size_t l = eq ? eq - *e : 0;
		if(!l || l > 200 || memchr(*e, '/', l)) continue;
		memcpy(full, "#e/", 3); memcpy(full+3, *e, l); full[3+l] = 0;
		int t = p9_create(full, 1, 0666);
		if(t < 0) continue;
		p9_pwrite(t, eq+1, strlen(eq+1), -1);
		p9_close(t);
	}
	execfiles();
	p9_exec(linux_ ? self : path, v);
	return fail();
}

// ---- signals: noted down when they arrive, delivered when a system call ends

static int ignored(int sig) {
	void *h = (void *)actions[sig].fn;
	return h == SIG_IGN || (h == SIG_DFL && (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT));
}

static void raise_signal(Thread *t, int sig) {
	if(sig < 1 || sig > 64 || ignored(sig)) return;
	uint64_t bit = 1ul << (sig-1);
	if((void *)actions[sig].fn == SIG_DFL && !((t ? t->mask : 0) & bit)) {
		if(trace) say("linux: ended by signal %d\n", sig);
		exitall(128 + sig);
	}
	__atomic_or_fetch(t ? &t->pending : &pending, bit, __ATOMIC_SEQ_CST);
	if(t && t != me) tell(t->pid, "note", "linux wake");
	else if(!t && me->pid != mainpid) tell(mainpid, "note", "linux wake");
}

hidden void callon(uintptr_t sp, void (*fn)(), long, void *, void *);
__asm__(".text\n.hidden callon\ncallon:\n\tstp x29, x30, [sp, #-32]!\n\tstr x28, [sp, #16]\n\tmov x28, sp\n\tmov sp, x0\n\tmov x9, x1\n"
	"\tmov x0, x2\n\tmov x1, x3\n\tmov x2, x4\n\tblr x9\n\tmov sp, x28\n\tldr x28, [sp, #16]\n\tldp x29, x30, [sp], #32\n\tret\n");

static void deliver(Frame *f) {
	uint64_t d;
	while((d = deliverable())) {
		int sig = __builtin_ctzl(d) + 1;
		uint64_t bit = 1ul << (sig-1), old = me->mask;
		if(me->pending & bit) __atomic_and_fetch(&me->pending, ~bit, __ATOMIC_SEQ_CST);
		else if(!(__atomic_fetch_and(&pending, ~bit, __ATOMIC_SEQ_CST) & bit)) continue;
		Action a = actions[sig];
		if((void *)a.fn == SIG_IGN) continue;
		if((void *)a.fn == SIG_DFL) { if(ignored(sig)) continue; exitall(128 + sig); }
		struct { siginfo_t info; ucontext_t uc; } *s = (void *)((f->sp - 512 - sizeof *s) & -16);
		memset(s, 0, sizeof *s);
		s->info.si_signo = sig;
		s->uc.uc_mcontext.sp = f->sp;
		s->uc.uc_mcontext.pc = f->x[30];
		memcpy(s->uc.uc_mcontext.regs, f->x, sizeof f->x);
		me->mask |= a.mask | (a.flags & SA_NODEFER ? 0 : bit);
		if(a.flags & SA_RESETHAND) actions[sig].fn = 0;
		uintptr_t ktop = priv->ktop;
		priv->ktop = ((uintptr_t)__builtin_frame_address(0) - 8192) & -16;
		callon((uintptr_t)s, a.fn, sig, &s->info, &s->uc);
		priv->ktop = ktop;
		me->mask = old;
	}
}

static const char *whereis(uintptr_t pc, uintptr_t *off) {
	for(int i = 0; i < nimages; i++) if(pc >= images[i].a && pc < images[i].e) { *off = pc - images[i].a; return images[i].name; }
	*off = pc;
	return pc < ARENA ? "linux" : "?";
}

typedef struct { uint64_t r[31], sp, pc, psr, type; } Ureg;

// A crash the program wants to hear about: V8 uses these to notice some errors in its own code.
static int trapped(Ureg *u, char *msg, int sig) {
	Action a = actions[sig];
	if((void *)a.fn == SIG_DFL || (void *)a.fn == SIG_IGN || u->pc < ARENA) return 0;
	siginfo_t info = {0};
	ucontext_t uc = {0};
	char *at = strstr(msg, "addr=");
	info.si_signo = sig;
	info.si_code = sig == SIGSEGV ? SEGV_MAPERR : 1;
	info.si_addr = at ? (void *)strtoul(at+5, 0, 16) : 0;
	uc.uc_mcontext.fault_address = (uintptr_t)info.si_addr;
	memcpy(uc.uc_mcontext.regs, u->r, sizeof u->r);
	uc.uc_mcontext.sp = u->sp; uc.uc_mcontext.pc = u->pc;
	if(a.flags & SA_RESETHAND) actions[sig].fn = 0;
	((void (*)(int, siginfo_t *, void *))a.fn)(sig, &info, &uc);
	memcpy(u->r, uc.uc_mcontext.regs, sizeof u->r);
	u->sp = uc.uc_mcontext.sp; u->pc = uc.uc_mcontext.pc;
	return 1;
}

hidden void notestub(void);
__asm__(".text\n.hidden notestub\nnotestub:\n\tldr x1, [sp, #16]\n\tmov x9, sp\n\tand x9, x9, #-16\n\tmov sp, x9\n\tb notes\n");

hidden __attribute__((used)) void notes(Ureg *u, char *msg) {
	if(!strncmp(msg, "linux exit", 10)) die(exitcode);
	if(exiting) die(exitcode);
	if(!strncmp(msg, "linux wake", 10)) p9_noted(0);
	int sig = 0;
	if(!strncmp(msg, "linux sig ", 10)) sig = atoi(msg+10);
	else if(!strncmp(msg, "interrupt", 9)) sig = SIGINT;
	else if(!strncmp(msg, "hangup", 6)) sig = SIGHUP;
	else if(!strncmp(msg, "alarm", 5)) sig = SIGALRM;
	else if(!strncmp(msg, "sys: write on closed pipe", 25) || !strncmp(msg, "sys: bad address", 16)) p9_noted(0);	// the call fails
	if(sig) {	// everything in the window gets these; the first thread acts for all
		if(me->pid == mainpid) raise_signal(0, sig);
		p9_noted(0);
	}
	if(trapped(u, msg, strstr(msg, "trap: fault") ? SIGSEGV : SIGILL)) p9_noted(0);
	uintptr_t off, off2;
	const char *a = whereis(u->pc, &off), *b = whereis(u->r[30], &off2);
	say("linux: crash in thread %d: %s\n\tat %s+%#lx, called from %s+%#lx\n", me->pid, msg, a, off, b, off2);
	if(trace) {
		for(int i = 0; i < 31; i++) say("x%d %lx%s", i, u->r[i], i%6 == 5 ? "\n" : "  ");
		say("sp %lx\n", u->sp);
		uintptr_t fp = u->r[29];
		for(int i = 0; i < 24 && fp > ARENA && fp < ARENAEND && !(fp & 7); i++) {
			a = whereis(((uintptr_t *)fp)[1], &off);
			say("\t%s+%#lx\n", a, off);
			fp = *(uintptr_t *)fp;
		}
	}
	exitall(139);
}

// ---- the system calls

static long readswap(struct sysinfo *s) {
	char b[512], *p;
	int fd = p9_open("/dev/swap", 0), n = fd < 0 ? 0 : p9_pread(fd, b, sizeof b - 1, 0);
	if(fd >= 0) p9_close(fd);
	memset(s, 0, sizeof *s);
	b[n > 0 ? n : 0] = 0;
	unsigned long usedp = 0, total = 262144;
	if((p = strstr(b, " user"))) {
		while(p > b && p[-1] != '\n') p--;
		usedp = strtoul(p, &p, 10); total = strtoul(p+1, 0, 10);
	}
	s->totalram = total*PAGE; s->freeram = (total-usedp)*PAGE; s->mem_unit = 1; s->procs = 1;
	s->uptime = 1000;
	return 0;
}

static long call1(Frame *f, long n, long a, long b, long c, long d, long e, long g) {
	long r;
	if(files(n, a, b, c, d, e, g, &r)) return r;
	switch(n) {
	case SYS_mmap: return do_mmap(a, b, c, d, e, g);
	case SYS_munmap:
		if(f->sp >= (uintptr_t)a && f->sp < (uintptr_t)a + b) { me->stack = (void *)a; me->stacklen = b; return 0; }	// a thread ending
		return do_munmap(a, b);
	case SYS_mremap: return do_mremap(a, b, c, d);
	case SYS_mprotect: case SYS_msync: case SYS_mlock: case SYS_munlock: return 0;
	case SYS_madvise: if((c == MADV_DONTNEED || c == MADV_FREE) && (uintptr_t)a >= ARENA && (uintptr_t)a + b <= ARENAEND) freepages(a, b); return 0;
	case SYS_brk: return 0;

	case SYS_futex: return do_futex((int *)a, b, c, (void *)d, (int *)e, g);
	case SYS_clone: return do_clone(f, a, b, (int *)c, d, (int *)e);
	case SYS_wait4: return do_wait4(a, (int *)b, c);
	case SYS_execve: return do_execve((char *)a, (char **)b, (char **)c);
	case SYS_exit: endthread();
	case SYS_exit_group: exitall(a & 255);
	case SYS_set_tid_address: me->cleartid = (int *)a; return me->pid;
	case SYS_gettid: return me->pid;
	case SYS_getpid: return mainpid;
	case SYS_getpgid: case SYS_getsid: case SYS_setsid: return mainpid;
	case SYS_sched_yield: p9_sleep(0); return 0;
	case SYS_sched_getaffinity: if(b < 8) return -EINVAL; memset((void *)c, 0, b); *(long *)c = 15; return 8;
	case SYS_sched_getscheduler: case SYS_sched_getparam: case SYS_sched_setscheduler: case SYS_sched_setaffinity:
	case SYS_setpriority: case SYS_prctl: case SYS_set_robust_list: case SYS_setpgid: case SYS_personality:
	case SYS_setuid: case SYS_setgid: case SYS_setgroups: case SYS_getgroups: case SYS_sigaltstack: return 0;
	case SYS_getpriority: return 20;
	case SYS_umask: return 022;
	case SYS_getcpu: if(a) *(int *)a = 0; if(b) *(int *)b = 0; return 0;

	case SYS_rt_sigaction:
		if(a < 1 || a > 64) return -EINVAL;
		if(c) *(Action *)c = actions[a];
		if(b) actions[a] = *(Action *)b;
		return 0;
	case SYS_rt_sigprocmask: {
		uint64_t set = b ? *(uint64_t *)b : 0;
		if(c) *(uint64_t *)c = me->mask;
		if(b) me->mask = a == SIG_BLOCK ? me->mask | set : a == SIG_UNBLOCK ? me->mask & ~set : set;
		return 0;
	}
	case SYS_rt_sigpending: *(uint64_t *)a = pending | me->pending; return 0;
	case SYS_rt_sigsuspend: {
		uint64_t old = me->mask;
		me->mask = *(uint64_t *)a;
		while(!deliverable()) p9_sleep(1000);
		deliver(f);
		me->mask = old;
		return -EINTR;
	}
	case SYS_kill:
		if(a != mainpid && a > 0) {
			char m[32];
			snprintf(m, sizeof m, "/proc/%d/note", (int)a);
			int fd = p9_open(m, 1);
			if(fd < 0) return -ESRCH;
			snprintf(m, sizeof m, b == SIGKILL ? "kill" : "linux sig %d", (int)b);
			if(b) p9_pwrite(fd, m, strlen(m), -1);
			p9_close(fd);
			return 0;
		}
		if(b) raise_signal(0, b);
		return 0;
	case SYS_tgkill: a = b; b = c;	// fall through
	case SYS_tkill:
		for(int i = 0; i < NTHREAD; i++) if(threads[i].pid == a && !threads[i].helper) { if(b) raise_signal(threads+i, b); return 0; }
		return -ESRCH;

	case SYS_uname: {
		struct utsname *u = (void *)a;
		memset(u, 0, sizeof *u);
		strcpy(u->sysname, "Linux"); strcpy(u->nodename, "plan9"); strcpy(u->release, "6.6.0");
		strcpy(u->version, "#1 Plan 9"); strcpy(u->machine, "aarch64");
		return 0;
	}
	case SYS_sysinfo: return readswap((void *)a);
	case SYS_getrusage: memset((void *)b, 0, sizeof(struct rusage)); ((struct rusage *)b)->ru_utime.tv_sec = 0; return 0;
	case SYS_times: if(a) memset((void *)a, 0, 32); return p9_nsec()/10000000;
	case SYS_gettimeofday: { long t = p9_nsec(); if(a) { ((long *)a)[0] = t/1000000000; ((long *)a)[1] = t%1000000000/1000; } return 0; }
	case SYS_prlimit64:
		if(d) {
			struct { uint64_t cur, max; } *l = (void *)d;
			l->cur = l->max = b == RLIMIT_STACK ? 8<<20 : b == RLIMIT_NOFILE ? NFD : b == RLIMIT_CORE ? 0 : ~0ul;
		}
		return 0;
	case SYS_nanosleep: case SYS_clock_nanosleep: {
		int zero = 0;
		long end = n == SYS_nanosleep ? until((void *)a, 0) : until((void *)c, b & 1);
		r = do_wait(&zero, 0, end, ~0u);
		return r == -ETIMEDOUT ? 0 : r;
	}
	}
	return __p9_syscall(n, a, b, c, d, e, g);
}

// Calls that take a path: try it as it is, and only look for symbolic links when it doesn't lead to a plain file.
static long call(Frame *f, long n, long a, long b, long c, long d, long e, long g) {
	char p[PATH], q[PATH];
	long r;
	int follow = 1;
	switch(n) {
	case SYS_openat:
		if(c & (O_TRUNC|O_CREAT|O_WRONLY|O_RDWR) && !(c & O_EXCL) && readlink9((char *)b, p) >= 0) {	// don't write on the link itself
			if((r = expand(a, (char *)b, 1, p)) < 0) return r;
			if(r) b = (long)p;
		}
		r = call1(f, n, a, b, c, d, e, g);
		if(r >= 0) {
			unsigned char s[PATH];
			if(p9_fstat(r, s, sizeof s) < 49 || !(s[8] & 0x40) || (int)expand(a, (char *)b, 1, p) <= 0) return r;
			closefd(r);
			return c & O_NOFOLLOW ? -ELOOP : call1(f, n, a, (long)p, c, d, e, g);
		}
		follow = !(c & O_NOFOLLOW);
		break;
	case SYS_newfstatat: case SYS_statx:
		r = call1(f, n, a, b, c, d, e, g);
		follow = !((n == SYS_statx ? c : d) & AT_SYMLINK_NOFOLLOW);
		if(!r && follow && S_ISLNK(n == SYS_statx ? ((struct statx *)e)->stx_mode : ((struct stat *)c)->st_mode)) r = -ENOENT;
		break;
	case SYS_faccessat: case SYS_faccessat2:
		r = call1(f, n, a, b, c, d, e, g);
		if(!r && readlink9((char *)b, p) >= 0) r = -ENOENT;	// is what it points to there?
		break;
	case SYS_unlinkat: case SYS_mkdirat: case SYS_readlinkat: follow = 0;	// fall through
	 case SYS_fchmodat: case SYS_utimensat: case SYS_inotify_add_watch:
		r = call1(f, n, a, b, c, d, e, g);
		break;
	case SYS_chdir: case SYS_execve: case SYS_truncate: case SYS_statfs:
		if(n == SYS_execve && readlink9((char *)a, p) >= 0) r = -ENOENT;
		else r = call1(f, n, a, b, c, d, e, g);
		if((r != -ENOENT && r != -ENOTDIR) || (int)expand(AT_FDCWD, (char *)a, 1, p) <= 0) return r;
		return call1(f, n, (long)p, b, c, d, e, g);
	case SYS_renameat: case SYS_renameat2: case SYS_linkat:
		r = call1(f, n, a, b, c, d, e, g);
		if(r != -ENOENT && r != -ENOTDIR) return r;
		if((int)(expand(a, (char *)b, 0, p) | expand(c, (char *)d, 0, q)) <= 0) return r;
		return call1(f, n, AT_FDCWD, (long)p, AT_FDCWD, (long)q, e, g);
	case SYS_symlinkat:
		r = call1(f, n, a, b, c, d, e, g);
		if(r != -ENOENT && r != -ENOTDIR) return r;
		return (int)expand(b, (char *)c, 0, p) <= 0 ? r : call1(f, n, a, AT_FDCWD, (long)p, d, e, g);
	default: return call1(f, n, a, b, c, d, e, g);
	}
	if(r != -ENOENT && r != -ENOTDIR) return r;
	const char *s = (char *)b;
	int k = s && *s ? expand(n == SYS_inotify_add_watch ? AT_FDCWD : a, s, follow, p) : 0;
	return k < 0 ? k : k ? call1(f, n, n == SYS_inotify_add_watch ? a : AT_FDCWD, (long)p, c, d, e, g) : r;
}

hidden void handle(Frame *f) {
	long n = f->x[8], *x = (long *)f->x;
	long a0 = x[0], a1 = x[1], a2 = x[2];
	long r = call(f, n, x[0], x[1], x[2], x[3], x[4], x[5]);
	if(trace) {
		if(trace > 1 || r < 0) say("[%d] %ld(%#lx, %#lx, %#lx, %#lx) = %#lx\n", me->pid, n, a0, a1, a2, x[3], r < 0 && r > -4096 ? r : r);
		if(n == SYS_openat || n == SYS_newfstatat || n == SYS_readlinkat || n == SYS_faccessat) say("\t%s\n", (char *)a1);
	}
	x[0] = r;
	if(deliverable()) deliver(f);
}

__asm__(".text\n.hidden entry\n.globl entry\nentry:\n"
	"\tadrp x16, priv\n\tldr x16, [x16, :lo12:priv]\n\tldr x16, [x16]\n\tsub x16, x16, #800\n"
	"\tstp x0, x1, [x16, #0]\n\tstp x2, x3, [x16, #16]\n\tstp x4, x5, [x16, #32]\n\tstp x6, x7, [x16, #48]\n"
	"\tstp x8, x9, [x16, #64]\n\tstp x10, x11, [x16, #80]\n\tstp x12, x13, [x16, #96]\n\tstp x14, x15, [x16, #112]\n"
	"\tstp x17, x18, [x16, #136]\n\tstp x19, x20, [x16, #152]\n\tstp x21, x22, [x16, #168]\n\tstp x23, x24, [x16, #184]\n"
	"\tstp x25, x26, [x16, #200]\n\tstp x27, x28, [x16, #216]\n\tstp x29, x30, [x16, #232]\n"
	"\tmov x17, sp\n\tstr x17, [x16, #248]\n\tmrs x17, nzcv\n\tstr x17, [x16, #256]\n\tmrs x17, fpcr\n\tstr x17, [x16, #264]\n"
	"\tadd x17, x16, #272\n"
	"\tst1 {v0.2d-v3.2d}, [x17], #64\n\tst1 {v4.2d-v7.2d}, [x17], #64\n\tst1 {v8.2d-v11.2d}, [x17], #64\n\tst1 {v12.2d-v15.2d}, [x17], #64\n"
	"\tst1 {v16.2d-v19.2d}, [x17], #64\n\tst1 {v20.2d-v23.2d}, [x17], #64\n\tst1 {v24.2d-v27.2d}, [x17], #64\n\tst1 {v28.2d-v31.2d}, [x17]\n"
	"\tmov sp, x16\n\tmov x0, sp\n\tmsr fpcr, xzr\n\tbl handle\n"
	"\tmov x16, sp\n\tadd x17, x16, #272\n"
	"\tld1 {v0.2d-v3.2d}, [x17], #64\n\tld1 {v4.2d-v7.2d}, [x17], #64\n\tld1 {v8.2d-v11.2d}, [x17], #64\n\tld1 {v12.2d-v15.2d}, [x17], #64\n"
	"\tld1 {v16.2d-v19.2d}, [x17], #64\n\tld1 {v20.2d-v23.2d}, [x17], #64\n\tld1 {v24.2d-v27.2d}, [x17], #64\n\tld1 {v28.2d-v31.2d}, [x17]\n"
	"\tldr x17, [x16, #264]\n\tmsr fpcr, x17\n\tldr x17, [x16, #256]\n\tmsr nzcv, x17\n\tldr x17, [x16, #248]\n\tmov sp, x17\n"
	"\tldp x0, x1, [x16, #0]\n\tldp x2, x3, [x16, #16]\n\tldp x4, x5, [x16, #32]\n\tldp x6, x7, [x16, #48]\n"
	"\tldp x8, x9, [x16, #64]\n\tldp x10, x11, [x16, #80]\n\tldp x12, x13, [x16, #96]\n\tldp x14, x15, [x16, #112]\n"
	"\tldp x19, x20, [x16, #152]\n\tldp x21, x22, [x16, #168]\n\tldp x23, x24, [x16, #184]\n"
	"\tldp x25, x26, [x16, #200]\n\tldp x27, x28, [x16, #216]\n\tldp x29, x30, [x16, #232]\n\tldp x17, x18, [x16, #136]\n\tret\n");

// ---- loading

typedef struct { uintptr_t base, entry, phdr; int phnum; char interp[PATH]; } Image;

static void load(const char *path, Image *im) {
	Elf64_Ehdr h;
	Elf64_Phdr ph[32];
	int fd = p9_open(path, 0);
	if(fd < 0) panic(path);
	if(!islinux(fd) || p9_pread(fd, &h, sizeof h, 0) != sizeof h || h.e_phnum > 32) { say("linux: %s: not an arm64 Linux program\n", path); die(126); }
	p9_pread(fd, ph, h.e_phnum * sizeof *ph, h.e_phoff);
	uintptr_t lo = ~0ul, hi = 0;
	im->interp[0] = 0; im->phdr = 0;
	for(int i = 0; i < h.e_phnum; i++) {
		if(ph[i].p_type == PT_LOAD) {
			if(ph[i].p_vaddr < lo) lo = ph[i].p_vaddr & -PAGE;
			if(ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
		}
		if(ph[i].p_type == PT_INTERP) p9_pread(fd, im->interp, ph[i].p_filesz < PATH ? ph[i].p_filesz : PATH-1, ph[i].p_offset);
	}
	if(h.e_type != ET_DYN) { say("linux: %s: programs with a fixed address aren't supported yet\n", path); die(126); }
	uintptr_t base = (uintptr_t)getmem(hi - lo + 65536);
	if(!base) panic("no memory for the program");
	base = ((base + 65535) & -65536) - lo;
	for(int i = 0; i < h.e_phnum; i++) {
		Elf64_Phdr *p = ph+i;
		if(p->p_type != PT_LOAD) continue;
		uintptr_t skip = p->p_vaddr & (PAGE-1);
		if(p->p_offset <= h.e_phoff && h.e_phoff < p->p_offset + p->p_filesz) im->phdr = base + p->p_vaddr + h.e_phoff - p->p_offset;
		if(p->p_filesz && do_mmap(base + p->p_vaddr - skip, p->p_filesz + skip, p->p_flags & PF_X ? PROT_EXEC : PROT_READ, MAP_FIXED|MAP_PRIVATE, fd, p->p_offset - skip) < 0) panic(path);
		uintptr_t e = base + p->p_vaddr + p->p_filesz;
		if(p->p_memsz > p->p_filesz) memset((void *)e, 0, -e & (PAGE-1));	// the rest is still zero
	}
	p9_close(fd);
	im->base = base; im->entry = base + h.e_entry; im->phnum = h.e_phnum;
}

int main(int argc, char **argv, char **envp) {
	Private slot;
	const char *argv0 = 0;
	char *t = getenv("LINUXTRACE");
	if(t) trace = atoi(t);
	if((t = getenv("LINUXLOADER"))) snprintf(self, sizeof self, "%s", t);
	else snprintf(self, sizeof self, "%s", "/bin/linux");
	argv++; argc--;
	if(argc > 1 && !strcmp(*argv, "-0")) { argv0 = argv[1]; argv += 2; argc -= 2; }
	if(argc < 1) { say("usage: linux program [arguments]\n"); return 1; }
	threads[0].pid = mainpid = getpid();
	priv = &slot;
	slot.ktop = ((uintptr_t)&slot - 65536) & -16;	// below what main itself uses
	me = threads;
	p9_notify(notestub);
	if((t = getenv("LINUXROOT"))) snprintf(root, sizeof root, "%s", t);
	for(int i = 0; i < 3; i++) {
		if(p9_segattach(SG_CEXEC, "memory", ARENA + i*SEGSIZE, PAGE) == -1 || p9_segbrk(ARENA + i*SEGSIZE, ARENA + (i+1)*SEGSIZE) == -1) panic("cannot reserve memory");
		*(volatile char *)(ARENA + i*SEGSIZE) = 0;
		p9_segflush(ARENA + i*SEGSIZE, PAGE);	// lets pages added from now on hold code
	}
	Image prog, ld;
	{	// the full path, for /proc/self/exe
		int fd = p9_open(argv[0], 0);
		if(fd < 0) panic(argv[0]);
		p9_fd2path(fd, exe, sizeof exe);
		p9_close(fd);
	}
	load(argv[0], &prog);
	ld = prog;
	if(prog.interp[0]) load(prog.interp, &ld);

	size_t stack = 8<<20;
	char *top = (char *)getmem(stack) + stack;
	int nenv = 0;
	while(envp[nenv]) nenv++;
	char *random = top -= 16;
	getentropy(random, 16);
	#define PUSH(s) (top -= strlen(s)+1, strcpy(top, s))
	char *platform = PUSH("aarch64"), *execfn = PUSH(exe);
	char **av = malloc(argc*sizeof *av), **ev = malloc((nenv+1)*sizeof *ev);
	// Setting a process's title writes over its arguments, so they must be in order in memory, then the environment.
	int ne = 0;
	for(int i = 0; i < nenv; i++) if(strncmp(envp[i], "LINUXTRACE=", 11)) ev[ne++] = envp[i];
	for(int i = ne; i-- > 0; ) ev[i] = PUSH(ev[i]);
	for(int i = argc; i-- > 0; ) av[i] = PUSH(i == 0 && argv0 ? argv0 : argv[i]);
	size_t aux[][2] = {
		{AT_PHDR, prog.phdr}, {AT_PHENT, sizeof(Elf64_Phdr)}, {AT_PHNUM, prog.phnum}, {AT_PAGESZ, PAGE},
		{AT_BASE, prog.interp[0] ? ld.base : 0}, {AT_ENTRY, prog.entry}, {AT_UID, 0}, {AT_EUID, 0}, {AT_GID, 0}, {AT_EGID, 0},
		{AT_HWCAP, 0x1fb}, {AT_CLKTCK, 100}, {AT_SECURE, 0}, {AT_RANDOM, (size_t)random},
		{AT_PLATFORM, (size_t)platform}, {AT_EXECFN, (size_t)execfn}, {AT_NULL, 0},
	};
	size_t words = 1 + argc+1 + ne+1 + sizeof aux/8;
	uint64_t *sp = (uint64_t *)(((uintptr_t)top - words*8) & -16), *p = sp;
	*p++ = argc;
	memcpy(p, av, argc*8); p += argc; *p++ = 0;
	memcpy(p, ev, ne*8); p += ne; *p++ = 0;
	memcpy(p, aux, sizeof aux);
	__asm__("msr tpidr_el0, xzr\n\tmov sp, %0\n\tmov x0, #0\n\tmov x29, #0\n\tmov x30, #0\n\tbr %1"::"r"(sp), "r"(ld.entry):"x0");
	__builtin_unreachable();
}
