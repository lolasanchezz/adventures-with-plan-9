// Descriptors that Plan 9 has no direct match for: ones that can be polled, event counters, pipes, sockets.
// Each Linux descriptor has a Plan 9 one with the same number, even if only as a placeholder.

enum { STREAM = 1, EVENT, EPOLL, LISTEN, DATAGRAM, NETLINK, INOTIFY };

typedef struct Watch { struct Watch *next; int fd; struct Obj *o; unsigned events; uint64_t data; unsigned seen; } Watch;

typedef struct Obj {
	int type, ref, lock;
	unsigned seq;		// counts arrivals, for edge-triggered epoll
	int fd;			// a private copy for the reader
	Thread *reader;
	char *ring;		// STREAM: what has been read ahead
	unsigned r, w;
	int eof;
	char *out;		// STREAM: written but not yet passed on, by a writer with its own copy of the descriptor
	unsigned or, ow;
	int wfd, broken, shut, closed;
	Thread *writer;
	uint64_t count;		// EVENT
	int semaphore;
	Watch *watches;		// EPOLL
	struct Net *net;	// if it is a socket
	struct Notify *notify;	// INOTIFY
	int cons;		// it is the console
} Obj;

typedef struct { Obj *o; int nonblock, cloexec; } Fd;
static Fd fds[NFD];
static int fdlock;

static Obj *newobj(int type) {
	Obj *o = getmem(sizeof *o);
	if(o) { o->type = type; o->ref = 1; o->fd = -1; }
	return o;
}

static int placeholder(void) { return p9_open("/dev/null", 2); }

static int enterisreturn(void);

static void fillring(void *v) {
	Obj *o = v;
	for(;;) {
		unsigned r;
		while(o->w - (r = __atomic_load_n(&o->r, __ATOMIC_SEQ_CST)) == RING) do_wait((int *)&o->r, r, 0, ~0u);
		unsigned at = o->w % RING, room = RING - (o->w - r);
		if(room > RING - at) room = RING - at;
		long n = p9_pread(o->fd, o->ring + at, room, -1);
		if(n < 0 && fail() == -EINTR) continue;
		if(o->cons && enterisreturn()) for(long i = 0; i < n; i++) if(o->ring[at+i] == '\n') o->ring[at+i] = '\r';
		if(n > 0) __atomic_add_fetch(&o->w, n, __ATOMIC_SEQ_CST);
		else o->eof = 1;
		__atomic_add_fetch(&o->seq, 1, __ATOMIC_SEQ_CST);
		announce();
		if(n <= 0) return;
	}
}

static void filldatagrams(void *);
static void closenet(struct Net *);

static void startreader(int fd, Obj *o) {
	lock(&o->lock);
	if(!o->reader && !o->eof) {
		if(!o->ring) o->ring = getmem(RING);
		o->fd = fd;
		o->reader = helper(o->type == DATAGRAM ? filldatagrams : fillring, o);
	}
	unlock(&o->lock);
}

union Addr;
static long senddatagram(int, Obj *, const struct iovec *, int, const union Addr *);
static long recvdatagram(int, Obj *, char *, size_t, union Addr *, int);

static void hangup(Obj *);
static int instant(Obj *, size_t);
static int netready(Obj *);

// The object behind a descriptor. Pipes, the console and connections get one when first needed; files have none.
static Obj *object(int fd) {
	char p[PATH];
	if(fd < 0 || fd >= NFD) return 0;
	if(fds[fd].o || p9_fd2path(fd, p, sizeof p) < 0) return fds[fd].o;
	size_t n = strlen(p);
	if(!strncmp(p, "#|", 2) || !strncmp(p, "/net/", 5) || !strcmp(p, "/dev/null")) fds[fd].o = newobj(STREAM);
	else if(n >= 5 && !strcmp(p+n-5, "/cons")) { Obj *o = newobj(STREAM); o->cons = 1; fds[fd].o = o; }
	return fds[fd].o;
}

#include "watch.h"
#include "links.h"

static void freeobj(Obj *o) {
	for(Watch *w = o->watches, *n; w; w = n) { n = w->next; do_munmap((uintptr_t)w, sizeof *w); }
	if(o->net) closenet(o->net);
	if(o->notify) {
		for(Watched *w = o->notify->list, *n; w; w = n) { n = w->next; forgetlook(w); do_munmap((uintptr_t)w, sizeof *w); }
		do_munmap((uintptr_t)o->notify, sizeof *o->notify);
	}
	if(o->ring) do_munmap((uintptr_t)o->ring, RING);
	if(o->out) do_munmap((uintptr_t)o->out, RING);
	do_munmap((uintptr_t)o, sizeof *o);
}

// Passes on what was written while the program carries on. Ends when the descriptor is closed and all is sent.
static void wakewriter(Obj *o) { do_wake((int *)&o->ow, 1, ~0u, 0, 0); }

static void drain(void *v) {
	Obj *o = v;
	for(;;) {
		unsigned w = __atomic_load_n(&o->ow, __ATOMIC_SEQ_CST), at = o->or % RING, n = w - o->or;
		if(!n) {
			if(__atomic_exchange_n(&o->shut, 0, __ATOMIC_SEQ_CST)) hangup(o);
			if(__atomic_load_n(&o->closed, __ATOMIC_SEQ_CST)) break;
			do_wait((int *)&o->ow, w, p9_nsec() + 200000000, ~0u);	// looks again now and then, in case it just missed a change
			continue;
		}
		if(n > RING - at) n = RING - at;
		if(n > 8192) n = 8192;
		long r = o->broken ? (long)n : p9_pwrite(o->wfd, o->out + at, n, -1);
		if(r < 0) { if(fail() == -EINTR) continue; o->broken = 1; r = n; }
		__atomic_add_fetch(&o->or, r, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&o->seq, 1, __ATOMIC_SEQ_CST);
		announce();
	}
	p9_close(o->wfd);
	freeobj(o);
}

static void release(Obj *o) {
	if(!o || __atomic_sub_fetch(&o->ref, 1, __ATOMIC_SEQ_CST)) return;
	Thread *t = o->reader;
	if(t && t->pid > 0 && !o->eof) { int pid = t->pid; tell(pid, "ctl", "kill"); t->pid = 0; }
	if(o->writer) {
		__atomic_store_n(&o->closed, 1, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&o->ow, 0, __ATOMIC_SEQ_CST);
		wakewriter(o);
	} else freeobj(o);
}

static void forget(int fd, Obj *o) {	// epoll drops descriptors that are closed
	for(int i = 0; i < NFD; i++) {
		Obj *e = fds[i].o;
		if(!e || e->type != EPOLL) continue;
		lock(&e->lock);
		for(Watch **p = &e->watches; *p; ) {
			Watch *w = *p;
			if(w->fd == fd && w->o == o) { *p = w->next; do_munmap((uintptr_t)w, sizeof *w); } else p = &w->next;
		}
		unlock(&e->lock);
	}
}

static long closefd(int fd) {
	if(fd < 0 || fd >= NFD) return -EBADF;
	Obj *o = fds[fd].o;
	if(o) forget(fd, o);
	fds[fd] = (Fd){0};
	long r = __p9_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
	release(o);
	return r;
}

static void forkfiles(void) {	// in a new process: the readers and writers stayed behind
	for(int i = 0; i < NFD; i++) if(fds[i].o) { Obj *o = fds[i].o; o->reader = 0; o->lock = 0; if(o->writer) { p9_close(o->wfd); o->writer = 0; o->or = o->ow; } }
}

static void execfiles(void) { for(int i = 0; i < NFD; i++) if(fds[i].cloexec) p9_close(i); }

static void reap(struct Child *c, int pid) {
	char b[512], *q;
	int n;
	for(;;) {
		if((n = p9_await(b, sizeof b - 1)) < 0) { if(fail() == -EINTR) continue; n = 0; }
		b[n] = 0;
		if(!n || atoi(b) == pid) break;
	}
	// pid user sys real 'message', where our own messages are the exit code, maybe after a name
	int code = 0;
	if((q = strchr(b, '\''))) {
		char *e = strrchr(b, '\'');
		*e = 0;
		q++;
		char *colon = strrchr(q, ' ');
		if(colon) q = colon+1;
		code = *q ? atoi(q) : 0;
		if(*q && !code) code = 1;
	} else if((q = strrchr(b, ' ')) && q[1] && strcmp(q+1, "''")) code = atoi(q+1) ? atoi(q+1) : 1;
	c->status = code > 128 && code < 128+65 ? code - 128 : (code & 255) << 8;
	__atomic_store_n(&c->done, 1, __ATOMIC_SEQ_CST);
	raise_signal(0, SIGCHLD);
	announce();
}

// What is ready on fd, of the events asked about. Starts reading ahead if that is the only way to know.
static unsigned ready(int fd, Obj *o, unsigned want) {
	unsigned got = 0;
	if(!o) return want & (POLLIN|POLLOUT);
	switch(o->type) {
	case INOTIFY: got = o->w != o->r ? POLLIN : 0; break;
	case EVENT: got = (o->count ? POLLIN : 0) | POLLOUT; break;
	case LISTEN: got = netready(o); break;
	case DATAGRAM:
		got = netready(o);
		if(got & POLLOUT && want & POLLIN && fds[fd].o) startreader(fd, o);
		got = POLLOUT | (o->w != o->r ? POLLIN : 0);
		break;
	case STREAM:
		if(o->net && netready(o) != POLLIN) { got = netready(o); break; }	// not connected yet, or failed
		if(want & POLLIN) startreader(fd, o);
		if(o->w != o->r || o->eof) got |= POLLIN;
		if(o->eof && o->w == o->r) got |= POLLHUP;
		if(o->broken) got |= POLLERR;
		if(o->ow - o->or < RING/2) got |= POLLOUT;
		break;
	}
	return got & (want | POLLHUP | POLLERR);
}

static long do_poll(struct pollfd *p, int n, long end, int now) {
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST), count = 0;
		for(int i = 0; i < n; i++) {
			p[i].revents = p[i].fd < 0 ? 0 : ready(p[i].fd, object(p[i].fd), p[i].events);
			if(p[i].revents) count++;
		}
		if(count || now) return count;
		long r = do_wait(&news, seen, end, ~0u);
		if(r == -ETIMEDOUT) return 0;
		if(r == -EINTR) return r;
	}
}

static long epoll_ctl_(int ep, int op, int fd, struct epoll_event *ev) {
	Obj *e = object(ep), *o = object(fd);
	if(!e || e->type != EPOLL) return -EINVAL;
	if(!o) { char b[PATH]; return p9_fd2path(fd, b, sizeof b) < 0 ? -EBADF : -EPERM; }
	long r = 0;
	lock(&e->lock);
	Watch **p = &e->watches, *w;
	while((w = *p) && w->fd != fd) p = &w->next;
	if(op == EPOLL_CTL_DEL) {
		if(w) { *p = w->next; do_munmap((uintptr_t)w, sizeof *w); } else r = -ENOENT;
	} else if(op == EPOLL_CTL_ADD && w) r = -EEXIST;
	else if(op == EPOLL_CTL_MOD && !w) r = -ENOENT;
	else {
		if(!w) { *p = w = getmem(sizeof *w); w->fd = fd; w->o = o; }
		w->events = ev->events;
		w->data = ev->data.u64;
		w->seen = o->seq - 1;
	}
	unlock(&e->lock);
	if(!r) announce();	// someone may already be waiting
	return r;
}

static long epoll_wait_(int ep, struct epoll_event *ev, int max, int ms) {
	Obj *e = object(ep);
	long end = ms > 0 ? p9_nsec() + ms*1000000l : 0;
	if(!e || e->type != EPOLL) return -EINVAL;
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST), n = 0;
		lock(&e->lock);
		for(Watch *w = e->watches; w && n < max; w = w->next) {
			unsigned seq = w->o->seq, got = ready(w->fd, w->o, w->events & 0xffff);
			if(!got || (w->events & EPOLLET && seq == w->seen)) continue;
			w->seen = seq;
			ev[n].events = got;
			ev[n++].data.u64 = w->data;
			if(w->events & EPOLLONESHOT) w->events = 0;
		}
		unlock(&e->lock);
		if(n || !ms) return n;
		long r = do_wait(&news, seen, end, ~0u);
		if(r == -ETIMEDOUT) return 0;
		if(r == -EINTR) return r;
	}
}

static long readobj(int fd, Obj *o, char *buf, size_t n) {
	if(!n) return 0;
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST);
		if(o->type == EVENT) {
			lock(&o->lock);
			uint64_t v = o->count;
			if(v) { if(o->semaphore) v = 1; o->count -= v; }
			unlock(&o->lock);
			if(v) { *(uint64_t *)buf = v; return 8; }
		} else if(o->type == INOTIFY) {
			long r = readevents(o, buf, n);
			if(r) return r;
		} else if(o->type == STREAM) {
			if(!fds[fd].nonblock && !o->ring) { long r = p9_pread(fd, buf, n, -1); return r < 0 ? fail() : r; }
			startreader(fd, o);
			lock(&o->lock);
			size_t have = o->w - o->r, at = o->r % RING;
			if(have) {
				if(n > have) n = have;
				size_t one = n < RING - at ? n : RING - at;
				memcpy(buf, o->ring + at, one);
				memcpy(buf + one, o->ring, n - one);
				int full = have == RING;
				__atomic_add_fetch(&o->r, n, __ATOMIC_SEQ_CST);
				unlock(&o->lock);
				if(full) do_wake((int *)&o->r, 1, ~0u, 0, 0);
				return n;
			}
			int eof = o->eof;
			unlock(&o->lock);
			if(eof) return 0;
		} else return o->type == DATAGRAM ? recvdatagram(fd, o, buf, n, 0, 0) : -EINVAL;
		if(fds[fd].nonblock) return -EAGAIN;
		if(do_wait(&news, seen, 0, ~0u) == -EINTR) return -EINTR;
	}
}

static long writeobj(int fd, Obj *o, const char *buf, size_t n) {
	if(o->type == EVENT) {
		__atomic_add_fetch(&o->count, *(uint64_t *)buf, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&o->seq, 1, __ATOMIC_SEQ_CST);
		announce();
		return 8;
	}
	if(o->net && o->type == DATAGRAM) { struct iovec v = {(void *)buf, n}; return senddatagram(fd, o, &v, 1, 0); }
	if(o->type != STREAM) return -EINVAL;
	if(!n) return 0;
	if(o->net && netready(o) != POLLIN) return -ENOTCONN;
	if(o->broken) return -EPIPE;
	if(!fds[fd].nonblock) {
		while(o->ow != __atomic_load_n(&o->or, __ATOMIC_SEQ_CST)) p9_sleep(1);	// keep the order
		long r = p9_pwrite(fd, buf, n, -1);
		return r < 0 ? (fail() == -EINTR ? -EINTR : -EPIPE) : r;
	}
	if(o->ow == o->or && instant(o, n)) {
		long r = p9_pwrite(fd, buf, n, -1);
		return r < 0 ? -EPIPE : r;
	}
	lock(&o->lock);
	if(!o->writer) {
		if(!o->out) o->out = getmem(RING);
		o->wfd = p9_dup(fd, -1);
		o->writer = helper(drain, o);
	}
	size_t room = RING - (o->ow - __atomic_load_n(&o->or, __ATOMIC_SEQ_CST)), at = o->ow % RING;
	if(n > room) n = room;
	size_t one = n < RING - at ? n : RING - at;
	memcpy(o->out + at, buf, one);
	memcpy(o->out, buf + one, n - one);
	__atomic_add_fetch(&o->ow, n, __ATOMIC_SEQ_CST);
	unlock(&o->lock);
	if(n) wakewriter(o);
	return n ? (long)n : -EAGAIN;
}

static long dupfd(int fd, int to, int cloexec) {
	if(fd < 0 || fd >= NFD) return -EBADF;
	Obj *o = object(fd);
	if(to >= 0 && to < NFD && fds[to].o) closefd(to);
	int r = p9_dup(fd, to);
	if(r < 0) return -EBADF;
	if(o) __atomic_add_fetch(&o->ref, 1, __ATOMIC_SEQ_CST);
	fds[r] = (Fd){o, fds[fd].nonblock, cloexec};
	return r;
}

static long opened(long fd, int type, int nonblock, int cloexec) {
	if(fd < 0) return -EMFILE;
	if(fd >= NFD) { p9_close(fd); return -EMFILE; }
	fds[fd] = (Fd){type ? newobj(type) : 0, nonblock, cloexec};
	return fd;
}

static long readv_(int fd, Obj *o, const struct iovec *v, int n) {
	long total = 0;
	for(int i = 0; i < n; i++) {
		if(!v[i].iov_len) continue;
		if(total && !(ready(fd, o, POLLIN) & POLLIN)) break;
		long k = readobj(fd, o, v[i].iov_base, v[i].iov_len);
		if(k < 0) return total ? total : k;
		total += k;
		if((size_t)k < v[i].iov_len) break;
	}
	return total;
}

// All of it in one Plan 9 write when it is small, so that it stays together.
static long writev_(int fd, Obj *o, const struct iovec *v, int n) {
	char b[8192];
	size_t all = 0;
	long total = 0;
	for(int i = 0; i < n; i++) all += v[i].iov_len;
	if(n > 1 && all <= sizeof b) {
		char *p = b;
		for(int i = 0; i < n; i++) { memcpy(p, v[i].iov_base, v[i].iov_len); p += v[i].iov_len; }
		return all ? writeobj(fd, o, b, all) : 0;
	}
	for(int i = 0; i < n; i++) {
		if(!v[i].iov_len) continue;
		long k = writeobj(fd, o, v[i].iov_base, v[i].iov_len);
		if(k < 0) return total ? total : k;
		total += k;
	}
	return total;
}

static long peekobj(int fd, Obj *o, char *buf, size_t n) {
	if(o->type != STREAM) return -EINVAL;
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST);
		startreader(fd, o);
		size_t have = o->w - o->r;
		if(have || o->eof) {
			if(n > have) n = have;
			for(size_t i = 0; i < n; i++) buf[i] = o->ring[(o->r + i) % RING];
			return n;
		}
		if(fds[fd].nonblock) return -EAGAIN;
		if(do_wait(&news, seen, 0, ~0u) == -EINTR) return -EINTR;
	}
}

#include "net.h"

// When the program ends, give what it wrote a chance to arrive.
static void finishwrites(void) {
	for(int i = 0; i < NFD; i++) {
		Obj *o = fds[i].o;
		unsigned was = 0;
		for(int idle = 0; o && o->writer && o->or != o->ow && !o->broken && idle < 50; idle++) {
			if(o->or != was) idle = 0;
			was = o->or;
			p9_sleep(10);
		}
	}
}

// Can this be written without waiting? For connections to other machines, Plan 9 says how much is queued.
static int instant(Obj *o, size_t n) {
	char p[64], b[256], *q;
	Net *s = o->net;
	if(!s || s->udp) return 0;
	unsigned char me_[16], it[16];
	ipbytes(&s->local, me_); ipbytes(&s->remote, it);
	if(!memcmp(me_, it, 16)) return 0;
	snprintf(p, sizeof p, "/net/tcp/%d/status", s->conn);
	int fd = p9_open(p, 0), k = fd < 0 ? 0 : p9_pread(fd, b, sizeof b - 1, 0);
	if(fd >= 0) p9_close(fd);
	b[k > 0 ? k : 0] = 0;
	return (q = strstr(b, "qout ")) && strtoul(q+5, 0, 10) + n <= 48*1024;
}

// Sockets that aren't plain streams of data: which events are ready. POLLIN alone means "an ordinary stream".
static int netready(Obj *o) {
	Net *s = o->net;
	if(o->type == LISTEN) return s->r != s->w ? POLLIN : 0;
	if(o->type == DATAGRAM) return s && s->conn >= 0 ? POLLOUT : 0;
	return s->state == CONNECTED ? POLLIN : s->state == FAILED ? POLLOUT|POLLERR|POLLHUP : s->state == CONNECTING ? 0 : POLLOUT|POLLHUP;
}

// Linux programs find /etc, and two files of /proc, in their own folder.
static char root[PATH];
static const char *inroot(const char *p, char *buf) {
	if(!root[0] || (strncmp(p, "/etc/", 5) && strcmp(p, "/proc/stat") && strcmp(p, "/proc/cpuinfo"))) return p;
	snprintf(buf, PATH, "%s%s", root, p);
	return buf;
}

// Plan 9 renames only within a folder, so moving a file elsewhere means copying it.
static long copyfile(long od, const char *old, long nd, const char *new, int move) {
	struct stat st;
	char *b, t[PATH];
	long r = __p9_syscall(SYS_newfstatat, od, (long)old, (long)&st, 0, 0, 0), n;
	if(r < 0) return r;
	if(S_ISLNK(st.st_mode) && expand(od, old, 0, t) >= 0 && readlink9(t, t) >= 0) {
		if((r = makelink(t, nd, new)) >= 0 && move) __p9_syscall(SYS_unlinkat, od, (long)old, 0, 0, 0, 0);
		return r;
	}
	if(!S_ISREG(st.st_mode)) return -EXDEV;
	long in = __p9_syscall(SYS_openat, od, (long)old, O_RDONLY, 0, 0, 0);
	if(in < 0) return in;
	long out = __p9_syscall(SYS_openat, nd, (long)new, O_WRONLY|O_CREAT|O_TRUNC, st.st_mode & 0777, 0, 0);
	if(out < 0) { p9_close(in); return out; }
	if(!(b = getmem(RING))) r = -ENOMEM;
	while(!r && (n = p9_pread(in, b, RING, -1)) != 0) if(n < 0 || p9_pwrite(out, b, n, -1) != n) r = -EIO;
	if(b) do_munmap((uintptr_t)b, RING);
	p9_close(in); p9_close(out);
	if(r || move) __p9_syscall(SYS_unlinkat, r ? nd : od, (long)(r ? new : old), 0, 0, 0, 0);
	return r;
}

// The console as a terminal. Plan 9 only knows line-by-line and key-by-key ("raw"), and is raw while consctl is open.
static struct { unsigned i, o, c, l; unsigned char line, cc[19]; } term = {
	ICRNL|IXON, OPOST|ONLCR, B38400|CS8|CREAD, ISIG|ICANON|ECHO|ECHOE|ECHOK|IEXTEN, 0,
	{3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22} };
static int consctl = -1;

// Plan 9 turns the return key into a newline; programs reading key by key want to see the key itself.
static int enterisreturn(void) { return consctl >= 0 && !(term.i & ICRNL); }

static long terminal(int fd, unsigned what, void *p) {
	struct winsize w;
	long r = __p9_syscall(SYS_ioctl, fd, TIOCGWINSZ, (long)&w, 0, 0, 0);
	if(r < 0) return r;	// not the console
	switch(what) {
	case TCGETS: memcpy(p, &term, 36); return 0;
	case TCSETS: case TCSETSW: case TCSETSF:
		memcpy(&term, p, 36);
		if(!(term.l & ICANON) && consctl < 0) {
			if((consctl = p9_open("/dev/consctl", 1 | 32)) < 0) return -EIO;
			p9_pwrite(consctl, "rawon", 5, -1);
		} else if(term.l & ICANON && consctl >= 0) {
			p9_pwrite(consctl, "rawoff", 6, -1);
			p9_close(consctl);
			consctl = -1;
		}
		return 0;
	case TIOCGWINSZ: {
		const char *l = getenv("LINES"), *c = getenv("COLUMNS");
		*(struct winsize *)p = (struct winsize){ .ws_row = l && atoi(l) > 0 ? atoi(l) : 24, .ws_col = c && atoi(c) > 0 ? atoi(c) : 80 };
		return 0;
	}
	case TIOCGPGRP: *(int *)p = mainpid; return 0;
	case TIOCSPGRP: case TIOCSWINSZ: case TCSBRK: case TCXONC: case TCFLSH: return 0;
	}
	return -ENOTTY;
}

// How much memory is in use, the way Linux tells it.
static long procfile(const char *name) {
	char b[512], *q = b;
	int p[2];
	snprintf(b, sizeof b, "/proc/%d/status", mainpid);
	int fd = p9_open(b, 0), n = fd < 0 ? 0 : p9_pread(fd, b, sizeof b - 1, 0);
	if(fd >= 0) p9_close(fd);
	b[n > 0 ? n : 0] = 0;
	unsigned long kb = 0;	// name user state, six times, then memory
	for(int i = 0; i < 10 && q; i++) { q += strspn(q, " "); if(i == 9) kb = strtoul(q, 0, 10); q = strchr(q, ' '); }
	if(p9_pipe(p) < 0) return -EMFILE;
	if(name[15]) n = snprintf(b, sizeof b, "%lu %lu 0 0 0 0 0\n", kb/4, kb/4);
	else n = snprintf(b, sizeof b, "%d (node) R 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 0 %lu %lu 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n", mainpid, kb*1024, kb/4);
	p9_pwrite(p[1], b, n, -1);
	p9_close(p[1]);
	return opened(p[0], STREAM, 0, 1);
}

// Handles the calls about descriptors; returns 0 for the ones it leaves to others.
static int files(long n, long a, long b, long c, long d, long e, long g, long *r) {
	Obj *o;
	char at[PATH];
	if(sockets(n, a, b, c, d, e, g, r)) return 1;
	switch(n) {
	case SYS_openat: {
		const char *p = inroot((char *)b, at);
		if(!strcmp(p, "/proc/self/stat") || !strcmp(p, "/proc/self/statm")) { *r = procfile(p); return 1; }
		if(!strcmp(p, "/proc/self/exe")) p = exe;
		*r = __p9_syscall(n, a, (long)p, c & ~O_CLOEXEC, d, 0, 0);
		if(*r >= 0) *r = opened(*r, 0, !!(c & O_NONBLOCK), !!(c & O_CLOEXEC));
		return 1;
	}
	case SYS_newfstatat: case SYS_faccessat: case SYS_faccessat2:
		if(inroot((char *)b, at) != at) return 0;
		*r = __p9_syscall(n, a, (long)at, c, d, 0, 0);
		return 1;
	case SYS_renameat: case SYS_renameat2:
		if((*r = __p9_syscall(SYS_renameat2, a, b, c, d, 0, 0)) == -EXDEV) *r = copyfile(a, (char *)b, c, (char *)d, 1);
		return 1;
	case SYS_symlinkat: *r = makelink((char *)a, b, (char *)c); return 1;
	case SYS_linkat: {	// a copy: the closest thing
		struct stat st;
		*r = !__p9_syscall(SYS_newfstatat, c, d, (long)&st, 0, 0, 0) ? -EEXIST : copyfile(a, (char *)b, c, (char *)d, 0);
		return 1;
	}
	case SYS_flock: *r = 0; return 1;
	case SYS_close: *r = closefd(a); return 1;
	case SYS_read: if(!(o = object(a))) return 0; *r = readobj(a, o, (char *)b, c); return 1;
	case SYS_write: if(!(o = object(a))) return 0; *r = writeobj(a, o, (char *)b, c); return 1;
	case SYS_readv: if(!(o = object(a))) return 0; *r = readv_(a, o, (void *)b, c); return 1;
	case SYS_writev: if(!(o = object(a))) return 0; *r = writev_(a, o, (void *)b, c); return 1;
	case SYS_dup: *r = dupfd(a, -1, 0); return 1;
	case SYS_dup3: *r = a == b ? -EINVAL : dupfd(a, b, !!(c & O_CLOEXEC)); return 1;
	case SYS_fcntl:
		if(a < 0 || a >= NFD) { *r = -EBADF; return 1; }
		switch(b) {
		case F_DUPFD: case F_DUPFD_CLOEXEC: {
			int hold[64], nh = 0;	// Plan 9 gives the lowest free one, so fill up to the one asked for
			while((*r = dupfd(a, -1, b == F_DUPFD_CLOEXEC)) >= 0 && *r < c && nh < 64) hold[nh++] = *r;
			while(nh) closefd(hold[--nh]);
			return 1;
		}
		case F_GETFD: { char p[PATH]; *r = p9_fd2path(a, p, sizeof p) < 0 ? -EBADF : fds[a].cloexec; return 1; }
		case F_SETFD: fds[a].cloexec = c & 1; *r = 0; return 1;
		case F_GETFL: *r = __p9_syscall(n, a, b, c, 0, 0, 0) | (fds[a].nonblock ? O_NONBLOCK : 0); if(object(a)) *r |= O_RDWR; return 1;
		case F_SETFL: fds[a].nonblock = !!(c & O_NONBLOCK); __p9_syscall(n, a, b, c, 0, 0, 0); *r = 0; return 1;
		case F_SETLK: case F_SETLKW: *r = 0; return 1;
		}
		return 0;
	case SYS_ioctl:
		if(b == FIONBIO && a >= 0 && a < NFD) { fds[a].nonblock = !!*(int *)c; *r = 0; return 1; }
		if(b == FIOCLEX && a >= 0 && a < NFD) { fds[a].cloexec = 1; *r = 0; return 1; }
		*r = terminal(a, b, (void *)c);
		return 1;
	case SYS_pipe2: {
		int p[2];
		if(p9_pipe(p) < 0) { *r = -EMFILE; return 1; }
		opened(p[0], STREAM, !!(b & O_NONBLOCK), !!(b & O_CLOEXEC));
		opened(p[1], STREAM, !!(b & O_NONBLOCK), !!(b & O_CLOEXEC));
		memcpy((void *)a, p, sizeof p);
		*r = 0;
		return 1;
	}
	case SYS_eventfd2:
		*r = opened(placeholder(), EVENT, !!(b & O_NONBLOCK), !!(b & O_CLOEXEC));
		if(*r >= 0) { fds[*r].o->count = (unsigned)a; fds[*r].o->semaphore = b & 1; }
		return 1;
	case SYS_inotify_init1:
		*r = opened(placeholder(), INOTIFY, !!(a & O_NONBLOCK), !!(a & O_CLOEXEC));
		if(*r >= 0) { o = fds[*r].o; o->ring = getmem(RING); o->notify = getmem(sizeof *o->notify); }
		return 1;
	case SYS_inotify_add_watch: o = object(a); *r = o && o->notify ? addwatch(o, (char *)b, c) : -EINVAL; return 1;
	case SYS_inotify_rm_watch: o = object(a); *r = o && o->notify ? removewatch(o, b) : -EINVAL; return 1;
	case SYS_epoll_create1: *r = opened(placeholder(), EPOLL, 0, !!(a & O_CLOEXEC)); return 1;
	case SYS_epoll_ctl: *r = epoll_ctl_(a, b, c, (void *)d); return 1;
	case SYS_epoll_pwait: *r = epoll_wait_(a, (void *)b, c, d); return 1;
	case SYS_ppoll: {
		const struct timespec *t = (void *)c;
		*r = do_poll((void *)a, b, until(t, 0), t && !t->tv_sec && !t->tv_nsec);
		return 1;
	}
	case SYS_readlinkat: {
		const char *p = (char *)b;
		char buf[PATH];
		if(!strcmp(p, "/proc/self/exe")) strcpy(buf, exe);
		else if(!strncmp(p, "/proc/self/fd/", 14)) { if(p9_fd2path(atoi(p+14), buf, sizeof buf) < 0) { *r = -ENOENT; return 1; } }
		else {
			int links = expand(a, p, 0, buf);
			if(links < 0) { *r = links; return 1; }
			if(readlink9(buf, buf) < 0) return 0;
		}
		*r = strlen(buf) < (size_t)d ? strlen(buf) : (size_t)d;
		memcpy((void *)c, buf, *r);
		return 1;
	}
	case SYS_statfs: case SYS_fstatfs: {
		struct statfs *s = (void *)b;
		memset(s, 0, sizeof *s);
		s->f_type = 0x01021997;		// 9P
		s->f_bsize = 8192; s->f_blocks = s->f_bfree = s->f_bavail = 1<<20; s->f_namelen = 255;
		*r = 0;
		return 1;
	}
	}
	(void)e;
	return 0;
}
