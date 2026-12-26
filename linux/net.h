// Sockets, on top of /net. A connection's descriptor is its Plan 9 data file, and an Obj of type STREAM reads
// ahead from it. A listening socket has a helper that waits for calls and queues them.

typedef union Addr { struct sockaddr sa; struct sockaddr_in in; struct sockaddr_in6 in6; struct sockaddr_un un; } Addr;

typedef struct Net {
	int family, udp, conn;		// conn: number in /net/tcp or /net/udp, or -1
	int ctl, state, err;		// state: CONNECTING...
	Addr local, remote;
	int queue[64], r, w;		// LISTEN: connections nobody has accepted yet
	int server;			// came from accept
	int fd;
	char dial[80];
} Net;
enum { IDLE, CONNECTING, CONNECTED, FAILED };

static size_t addrlen(int family) { return family == AF_INET6 ? sizeof(struct sockaddr_in6) : family == AF_INET ? sizeof(struct sockaddr_in) : 2; }

static const unsigned char v4prefix[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};

static int isany(const Addr *a) {
	static const unsigned char zero[16];
	if(a->sa.sa_family == AF_INET6) return !memcmp(&a->in6.sin6_addr, zero, 16) || (!memcmp(&a->in6.sin6_addr, v4prefix, 12) && !memcmp((char *)&a->in6.sin6_addr + 12, zero, 4));
	return a->in.sin_addr.s_addr == 0;
}

static void ipbytes(const Addr *a, unsigned char *ip) {
	if(a->sa.sa_family == AF_INET6) memcpy(ip, &a->in6.sin6_addr, 16);
	else { memcpy(ip, v4prefix, 12); memcpy(ip+12, &a->in.sin_addr, 4); }
}

static void showaddr(char *out, size_t n, const Addr *a) {	// Plan 9 writes 1.2.3.4!80
	unsigned char ip[16];
	char t[48], *p = t;
	int port = ntohs(a->in.sin_port);	// the same place in both kinds
	ipbytes(a, ip);
	if(isany(a)) strcpy(t, "*");
	else if(!memcmp(ip, v4prefix, 12)) snprintf(t, sizeof t, "%d.%d.%d.%d", ip[12], ip[13], ip[14], ip[15]);
	else for(int i = 0; i < 16; i += 2) p += snprintf(p, 8, i ? ":%x" : "%x", ip[i]<<8 | ip[i+1]);
	snprintf(out, n, "%s!%d", t, port);
}

static void parseaddr(const char *s, int family, Addr *a) {
	unsigned char ip[16] = {0};
	const char *bang = strchr(s, '!');
	int v6 = 0;
	for(const char *p = s; p < bang; p++) if(*p == ':') v6 = 1;
	if(v6) {
		int i = 0, gap = -1;
		const char *p = s;
		while(p < bang && i < 16) {
			if(p[0] == ':' && p[1] == ':') { gap = i; p += 2; continue; }
			if(*p == ':') p++;
			char *e;
			unsigned v = strtoul(p, &e, 16);
			if(e == p) break;
			ip[i++] = v >> 8; ip[i++] = v; p = e;
		}
		if(gap >= 0) { memmove(ip+16-(i-gap), ip+gap, i-gap); memset(ip+gap, 0, 16-i); }
	} else {
		memcpy(ip, v4prefix, 12);
		const char *p = s;
		for(int i = 12; i < 16; i++) { char *e; ip[i] = strtoul(p, &e, 10); p = e+1; }
	}
	memset(a, 0, sizeof *a);
	a->sa.sa_family = family;
	a->in.sin_port = htons(bang ? atoi(bang+1) : 0);
	if(family == AF_INET6) memcpy(&a->in6.sin6_addr, ip, 16);
	else memcpy(&a->in.sin_addr, ip+12, 4);
}

static void connaddr(Net *s, const char *which, Addr *a) {
	char p[64], b[96];
	snprintf(p, sizeof p, "/net/%s/%d/%s", s->udp ? "udp" : "tcp", s->conn, which);
	int fd = p9_open(p, 0), n = fd < 0 ? 0 : p9_pread(fd, b, sizeof b - 1, 0);
	if(fd >= 0) p9_close(fd);
	if(n <= 0) return;
	b[n] = 0;
	parseaddr(b, s->family, a);
}

static long neterror(void) {
	char e[128] = "";
	p9_errstr(e, sizeof e);
	return strstr(e, "in use") ? -EADDRINUSE : strstr(e, "refused") ? -ECONNREFUSED : strstr(e, "timed out") ? -ETIMEDOUT :
		strstr(e, "no route") || strstr(e, "unreachable") ? -EHOSTUNREACH : strstr(e, "interrupted") ? -EINTR : -EADDRNOTAVAIL;
}

// Open a new conversation and send it a command. Leaves its number in s.
static long converse(Net *s, const char *cmd) {
	char b[32];
	s->ctl = p9_open(s->udp ? "/net/udp/clone" : "/net/tcp/clone", 2);
	if(s->ctl < 0) return -ENETDOWN;
	int n = p9_pread(s->ctl, b, sizeof b - 1, 0);
	b[n > 0 ? n : 0] = 0;
	s->conn = atoi(b);
	if(p9_pwrite(s->ctl, cmd, strlen(cmd), -1) >= 0) return 0;
	long r = neterror();
	p9_close(s->ctl);
	s->ctl = -1; s->conn = -1;
	return r;
}

static long opendata(Net *s, int fd) {	// make fd the conversation's data file
	char p[64];
	snprintf(p, sizeof p, "/net/%s/%d/data", s->udp ? "udp" : "tcp", s->conn);
	int d = p9_open(p, 2);
	if(d < 0) return neterror();
	p9_dup(d, fd);
	p9_close(d);
	return 0;
}

static void connector(void *v) {
	Obj *o = v;
	Net *s = o->net;
	long r;
	while((r = converse(s, s->dial)) == -EINTR);
	if(!r) r = opendata(s, s->fd);
	if(!r) { connaddr(s, "local", &s->local); connaddr(s, "remote", &s->remote); }
	s->err = -r;
	__atomic_store_n(&s->state, r ? FAILED : CONNECTED, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&o->seq, 1, __ATOMIC_SEQ_CST);
	announce();
}

static void listener(void *v) {
	Obj *o = v;
	Net *s = o->net;
	char p[64], b[32];
	snprintf(p, sizeof p, "/net/tcp/%d/listen", s->conn);
	for(;;) {
		int c = p9_open(p, 2);
		if(c < 0) { if(fail() == -EINTR) continue; return; }
		int n = p9_pread(c, b, sizeof b - 1, 0);
		b[n > 0 ? n : 0] = 0;
		char d[64];
		snprintf(d, sizeof d, "/net/tcp/%d/data", atoi(b));
		int data = p9_open(d, 2);
		p9_close(c);
		if(data < 0) continue;
		while(s->w - s->r == 64) p9_sleep(10);
		s->queue[s->w % 64] = data;
		__atomic_add_fetch(&s->w, 1, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&o->seq, 1, __ATOMIC_SEQ_CST);
		announce();
	}
}

// Programs list the network interfaces by asking a "netlink" socket. This answers with the two that matter.
static char *attr(char *p, int type, const void *data, int n) {
	unsigned short h[2] = {n+4, type};
	memcpy(p, h, 4); memcpy(p+4, data, n);
	memset(p+4+n, 0, -n & 3);
	return p + 4 + ((n+3) & -4);
}

static void netlink(Obj *o, const char *req) {	// struct nlmsghdr: length, type, flags, sequence, pid
	unsigned short type = *(unsigned short *)(req+4);
	unsigned seq = *(unsigned *)(req+8);
	char *p = o->ring, b[2048], *ip = 0;
	Addr a;
	int fd = p9_open("/net/ndb", 0), n = fd < 0 ? 0 : p9_pread(fd, b, sizeof b - 1, 0);
	if(fd >= 0) p9_close(fd);
	b[n > 0 ? n : 0] = 0;
	if(!strncmp(b, "ip=", 3)) ip = b+3; else if((ip = strstr(b, " ip="))) ip += 4;
	for(int i = 1; i <= (ip ? 2 : 1); i++) {
		char *m = p, *name = i == 1 ? "lo" : "ether0";
		unsigned flags = i == 1 ? 0x10049 : 0x11043;	// up, running, loopback or broadcast+multicast
		p += 16;
		memset(m, 0, 64);
		if(type == 18) {	// RTM_GETLINK -> RTM_NEWLINK, struct ifinfomsg
			static const unsigned char mac[6];
			*(unsigned short *)(p+2) = i == 1 ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
			*(int *)(p+4) = i; *(unsigned *)(p+8) = flags;
			p = attr(p+16, 3, name, strlen(name)+1);
			p = attr(p, 1, mac, 6);
		} else {		// RTM_GETADDR -> RTM_NEWADDR, struct ifaddrmsg
			p[0] = AF_INET; p[1] = i == 1 ? 8 : 24; *(int *)(p+4) = i;
			parseaddr(i == 1 ? "127.0.0.1!0" : ip, AF_INET, &a);
			p = attr(p+8, 1, &a.in.sin_addr, 4);
			p = attr(p, 2, &a.in.sin_addr, 4);
			p = attr(p, 3, name, strlen(name)+1);
		}
		*(unsigned *)m = p-m; *(unsigned short *)(m+4) = type-2; *(unsigned short *)(m+6) = 2; *(unsigned *)(m+8) = seq;
	}
	memset(p, 0, 20);
	*(unsigned *)p = 20; *(unsigned short *)(p+4) = 3; *(unsigned short *)(p+6) = 2; *(unsigned *)(p+8) = seq;	// done
	o->r = 0; o->w = p + 20 - o->ring;
}

static long do_socket(int family, int type, int fl) {
	if(family == AF_NETLINK) {
		long fd = opened(placeholder(), NETLINK, 0, 1);
		if(fd >= 0) fds[fd].o->ring = getmem(RING);
		return fd;
	}
	if(family != AF_INET && family != AF_INET6) return -EAFNOSUPPORT;
	int kind = type & 15;
	if(kind != SOCK_STREAM && kind != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
	long fd = opened(placeholder(), kind == SOCK_DGRAM ? DATAGRAM : STREAM, !!(fl & SOCK_NONBLOCK), !!(fl & SOCK_CLOEXEC));
	if(fd < 0) return fd;
	Net *s = fds[fd].o->net = getmem(sizeof *s);
	s->family = family; s->udp = kind == SOCK_DGRAM; s->conn = s->ctl = -1;
	s->local.sa.sa_family = s->remote.sa.sa_family = family;
	return fd;
}

static long udpstart(int fd, Net *s) {	// a UDP socket gets its port when first used
	if(s->conn >= 0) return 0;
	char at[64], cmd[80];
	showaddr(at, sizeof at, &s->local);
	snprintf(cmd, sizeof cmd, "announce %s", at);
	long r = converse(s, cmd);
	if(r) return r;
	p9_pwrite(s->ctl, "headers", 7, -1);
	connaddr(s, "local", &s->local);
	return opendata(s, fd);
}

static long do_connect(int fd, Obj *o, const Addr *a) {
	Net *s = o->net;
	char at[64];
	if(s->udp) { s->remote = *a; s->state = CONNECTED; return a->sa.sa_family == AF_UNSPEC ? 0 : udpstart(fd, s); }
	if(s->state == CONNECTING) return -EALREADY;
	if(s->state == CONNECTED) return -EISCONN;
	Addr to = *a;
	if(isany(&to)) {	// Linux takes "any address" to mean this machine
		if(to.sa.sa_family == AF_INET) to.in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		else to.in6.sin6_addr = (struct in6_addr)IN6ADDR_LOOPBACK_INIT;
	}
	showaddr(at, sizeof at, &to);
	snprintf(s->dial, sizeof s->dial, "connect %s", at);
	s->fd = fd; s->remote = to; s->state = CONNECTING;
	if(!helper(connector, o)) return -ENOMEM;
	if(fds[fd].nonblock) return -EINPROGRESS;
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST);
		if(s->state != CONNECTING) return -s->err;
		do_wait(&news, seen, 0, ~0u);
	}
}

static long do_listen(Obj *o) {
	Net *s = o->net;
	char at[64], cmd[80];
	if(o->type == LISTEN) return 0;
	showaddr(at, sizeof at, &s->local);
	snprintf(cmd, sizeof cmd, "announce %s", at);
	Addr was = s->local;
	long r = converse(s, cmd);
	if(r) return r;
	connaddr(s, "local", &s->local);
	if(isany(&was)) { in_port_t port = s->local.in.sin_port; s->local = was; s->local.in.sin_port = port; }
	o->type = LISTEN;
	o->reader = helper(listener, o);
	return 0;
}

static long do_accept(int fd, Obj *o, Addr *a, socklen_t *len, int fl) {
	Net *l = o->net;
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST), got = -1;
		lock(&o->lock);
		if(l->r != l->w) got = l->queue[l->r++ % 64];
		unlock(&o->lock);
		if(got >= 0) {
			char p[PATH];
			long c = opened(got, STREAM, !!(fl & SOCK_NONBLOCK), !!(fl & SOCK_CLOEXEC));
			if(c < 0) return c;
			Net *s = fds[c].o->net = getmem(sizeof *s);
			s->family = l->family; s->ctl = -1; s->state = CONNECTED; s->server = 1;
			p9_fd2path(c, p, sizeof p);
			char *num = strstr(p, "/tcp/");
			s->conn = num ? atoi(num+5) : -1;
			connaddr(s, "local", &s->local); connaddr(s, "remote", &s->remote);
			if(a && len) { socklen_t n = addrlen(s->family); memcpy(a, &s->remote, *len < n ? *len : n); *len = n; }
			return c;
		}
		if(fds[fd].nonblock) return -EAGAIN;
		if(do_wait(&news, seen, 0, ~0u) == -EINTR) return -EINTR;
	}
}

// Datagrams travel with 52 bytes of addresses in front. In the ring each also has its length in front.
static void filldatagrams(void *v) {
	Obj *o = v;
	static char pool[8][RING];
	static int poolused;
	int slot = __atomic_fetch_add(&poolused, 1, __ATOMIC_SEQ_CST) & 7;
	char *b = slot < 7 ? pool[slot] : getmem(RING);
	for(;;) {
		int n = p9_pread(o->fd, b+4, 32768, -1);
		if(n < 0 && fail() == -EINTR) continue;
		if(n < 0) return;
		memcpy(b, &n, 4);
		if(RING - (o->w - o->r) < (unsigned)n + 4) continue;	// no room: datagrams may get lost
		for(int i = 0; i < n+4; i++) o->ring[(o->w + i) % RING] = b[i];
		__atomic_add_fetch(&o->w, n+4, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&o->seq, 1, __ATOMIC_SEQ_CST);
		announce();
	}
}

static long recvdatagram(int fd, Obj *o, char *buf, size_t max, Addr *from, int fl) {
	long r = udpstart(fd, o->net);
	if(r) return r;
	startreader(fd, o);
	for(;;) {
		int seen = __atomic_load_n(&news, __ATOMIC_SEQ_CST), n;
		lock(&o->lock);
		if(o->w != o->r) {
			unsigned char h[56];
			for(int i = 0; i < 56; i++) h[i] = o->ring[(o->r + i) % RING];
			memcpy(&n, h, 4);
			size_t len = n - 52, k = len < max ? len : max;
			for(size_t i = 0; i < k; i++) buf[i] = o->ring[(o->r + 56 + i) % RING];
			if(!(fl & MSG_PEEK)) o->r += n + 4;
			unlock(&o->lock);
			if(from) {
				memset(from, 0, sizeof *from);
				from->sa.sa_family = o->net->family;
				memcpy(&from->in.sin_port, h+4+48, 2);
				if(o->net->family == AF_INET6) memcpy(&from->in6.sin6_addr, h+4, 16); else memcpy(&from->in.sin_addr, h+4+12, 4);
			}
			return k;
		}
		unlock(&o->lock);
		if(fds[fd].nonblock || fl & MSG_DONTWAIT) return -EAGAIN;
		if(do_wait(&news, seen, 0, ~0u) == -EINTR) return -EINTR;
	}
}

static long senddatagram(int fd, Obj *o, const struct iovec *v, int nv, const Addr *to) {
	Net *s = o->net;
	char b[52 + 16384];
	size_t n = 52;
	long r = udpstart(fd, s);
	if(r) return r;
	if(!to) { if(s->state != CONNECTED) return -EDESTADDRREQ; to = &s->remote; }
	memset(b, 0, 52);
	ipbytes(to, (unsigned char *)b);
	memcpy(b+48, &to->in.sin_port, 2);
	memcpy(b+50, &s->local.in.sin_port, 2);
	for(int i = 0; i < nv; i++) {
		if(n + v[i].iov_len > sizeof b) return -EMSGSIZE;
		memcpy(b+n, v[i].iov_base, v[i].iov_len);
		n += v[i].iov_len;
	}
	return p9_pwrite(fd, b, n, -1) < 0 ? neterror() : (long)n - 52;
}

static void hangup(Obj *o) {
	char p[64];
	snprintf(p, sizeof p, "/net/tcp/%d/ctl", o->net->conn);
	int fd = p9_open(p, 1);
	if(fd >= 0) { p9_pwrite(fd, "close", 5, -1); p9_close(fd); }
}

static void closenet(Net *s) {
	if(s->ctl >= 0) p9_close(s->ctl);
	while(s->r != s->w) p9_close(s->queue[s->r++ % 64]);
	do_munmap((uintptr_t)s, sizeof *s);
}

static long getname(const Addr *a, Addr *out, socklen_t *len) {
	socklen_t n = addrlen(a->sa.sa_family);
	memcpy(out, a, *len < n ? *len : n);
	*len = n;
	return 0;
}

static int sockets(long n, long a, long b, long c, long d, long e, long g, long *r) {
	if(n < SYS_socket || (n > SYS_recvmsg && n != SYS_accept4 && n != SYS_recvmmsg && n != SYS_sendmmsg)) return 0;
	if(n == SYS_socket) { *r = do_socket(a, b, b); return 1; }
	if(n == SYS_socketpair) {
		int p[2];
		if(a != AF_UNIX) { *r = -EOPNOTSUPP; return 1; }
		if(p9_pipe(p) < 0) { *r = -EMFILE; return 1; }	// Plan 9 pipes go both ways
		for(int i = 0; i < 2; i++) opened(p[i], STREAM, !!(b & SOCK_NONBLOCK), !!(b & SOCK_CLOEXEC));
		memcpy((void *)d, p, sizeof p);
		*r = 0;
		return 1;
	}
	Obj *o = object(a);
	if(!o) { char p[PATH]; *r = p9_fd2path(a, p, sizeof p) < 0 ? -EBADF : -ENOTSOCK; return 1; }
	Net *s = o->net;
	struct msghdr *m = (void *)b;
	if(o->type == NETLINK) {
		*r = 0;
		if(n == SYS_sendto) { netlink(o, (char *)b); *r = c; }
		else if(n == SYS_recvfrom || n == SYS_recvmsg) {
			struct iovec v = {(void *)b, c};
			if(n == SYS_recvmsg) { v = m->msg_iov[0]; m->msg_flags = 0; m->msg_controllen = 0; }
			*r = o->w - o->r < v.iov_len ? o->w - o->r : v.iov_len;
			memcpy(v.iov_base, o->ring + o->r, *r);
			o->r += *r;
		}
		return 1;
	}
	switch(n) {
	case SYS_sendmsg: *r = s && s->udp ? senddatagram(a, o, m->msg_iov, m->msg_iovlen, m->msg_name) : writev_(a, o, m->msg_iov, m->msg_iovlen); return 1;
	case SYS_recvmsg:
		m->msg_controllen = 0; m->msg_flags = 0;
		if(s && s->udp) { *r = recvdatagram(a, o, m->msg_iov[0].iov_base, m->msg_iov[0].iov_len, m->msg_name, c); if(m->msg_name) m->msg_namelen = addrlen(s->family); }
		else { m->msg_namelen = 0; *r = readv_(a, o, m->msg_iov, m->msg_iovlen); }
		return 1;
	case SYS_sendto:
		if(s && s->udp) { struct iovec v = {(void *)b, c}; *r = senddatagram(a, o, &v, 1, (void *)e); }
		else *r = writeobj(a, o, (char *)b, c);
		return 1;
	case SYS_recvfrom:
		if(s && s->udp) { Addr f; *r = recvdatagram(a, o, (char *)b, c, &f, d); if(e && g && *r >= 0) getname(&f, (void *)e, (void *)g); return 1; }
		if(d & MSG_DONTWAIT && !(ready(a, o, POLLIN) & POLLIN)) *r = -EAGAIN;
		else if(d & MSG_PEEK) *r = peekobj(a, o, (char *)b, c);
		else *r = readobj(a, o, (char *)b, c);
		return 1;
	case SYS_sendmmsg: case SYS_recvmmsg: {
		struct mmsghdr *v = (void *)b;
		long i, k = 0;
		for(i = 0; i < c; i++) {
			if(!sockets(n == SYS_sendmmsg ? SYS_sendmsg : SYS_recvmsg, a, (long)&v[i].msg_hdr, d | (i ? MSG_DONTWAIT : 0), 0, 0, 0, &k) || k < 0) break;
			v[i].msg_len = k;
		}
		*r = i ? i : k;
		return 1;
	}
	}
	if(!s) { *r = n == SYS_shutdown ? 0 : -ENOTSOCK; return 1; }
	switch(n) {
	case SYS_bind: {
		Addr *x = (void *)b;
		if(x->sa.sa_family != s->family) { *r = -EAFNOSUPPORT; return 1; }
		s->local = *x;
		*r = s->udp ? udpstart(a, s) : 0;
		return 1;
	}
	case SYS_connect: *r = do_connect(a, o, (void *)b); return 1;
	case SYS_listen: *r = s->udp ? -EOPNOTSUPP : do_listen(o); return 1;
	case SYS_accept: *r = o->type == LISTEN ? do_accept(a, o, (void *)b, (void *)c, 0) : -EINVAL; return 1;
	case SYS_accept4: *r = o->type == LISTEN ? do_accept(a, o, (void *)b, (void *)c, d) : -EINVAL; return 1;
	case SYS_getsockname: *r = getname(&s->local, (void *)b, (void *)c); return 1;
	case SYS_getpeername: *r = s->state == CONNECTED ? getname(&s->remote, (void *)b, (void *)c) : -ENOTCONN; return 1;
	case SYS_shutdown:
		*r = 0;
		if(s->udp || s->state != CONNECTED || b == SHUT_RD) return 1;
		if(s->server || b == SHUT_RDWR) {	// Plan 9 has no half-closed connections. Everything written is sent first.
			if(o->writer) { o->shut = 1; wakewriter(o); } else hangup(o);
		}
		return 1;
	case SYS_setsockopt: *r = 0; return 1;
	case SYS_getsockopt: {
		int v = 0;
		if(b == SOL_SOCKET) switch(c) {
		case SO_ERROR: v = s->err; s->err = 0; break;
		case SO_TYPE: v = s->udp ? SOCK_DGRAM : SOCK_STREAM; break;
		case SO_SNDBUF: case SO_RCVBUF: v = RING; break;
		case SO_ACCEPTCONN: v = o->type == LISTEN; break;
		case SO_DOMAIN: v = s->family; break;
		}
		if(*(socklen_t *)e >= 4) { *(int *)d = v; *(socklen_t *)e = 4; }
		*r = 0;
		return 1;
	}
	}
	*r = -ENOSYS;
	return 1;
}
