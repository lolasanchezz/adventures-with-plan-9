// inotify: telling programs when files change. Plan 9 has no such service, so a helper compares each watched
// folder with how it looked last time. This also sees changes made by other machines.

enum { MAXENTRIES = 4096 };

typedef struct Seen { uint64_t qid, len; unsigned name, vers, mtime; int dir; } Seen;	// name: where it starts in names

typedef struct Watched {
	struct Watched *next;
	int wd, dir, gone, dull;		// dull: rarely changes by hand, so look less often
	unsigned mask;
	int n;
	Seen *seen;
	char *names;
	size_t seensize, namesize;
	char path[PATH];
} Watched;

typedef struct Notify { Watched *list; int wd; } Notify;

static unsigned le16(const unsigned char *p) { return p[0] | p[1]<<8; }
static unsigned le32(const unsigned char *p) { return le16(p) | le16(p+2)<<16; }
static uint64_t le64(const unsigned char *p) { return le32(p) | (uint64_t)le32(p+4)<<32; }

// A Plan 9 directory entry: size[2] type[2] dev[4] qid[13] mode[4] atime[4] mtime[4] length[8] name[s]...
static Seen entry9(const unsigned char *p) {
	return (Seen){ .qid = le64(p+13), .vers = le32(p+9), .dir = (p[8] & 0x80) != 0, .mtime = le32(p+29), .len = le64(p+33) };
}

static void forgetlook(Watched *w) {
	if(w->seen) do_munmap((uintptr_t)w->seen, w->seensize);
	if(w->names) do_munmap((uintptr_t)w->names, w->namesize);
	w->seen = 0; w->names = 0; w->n = 0;
}

// Fills in how w looks now. Returns -1 if it is gone.
static int look(Watched *w) {
	static unsigned char buf[8192];
	static int uselock;
	static Seen seen[MAXENTRIES];
	static char names[MAXENTRIES*32];
	unsigned char *b = buf;
	int n = 0, fd = p9_open(w->path, 0);
	size_t used_ = 0;
	long k;
	if(fd < 0) return -1;
	lock(&uselock);
	if(!w->dir) {
		if(p9_fstat(fd, b, sizeof buf) > 0) { seen[0] = entry9(b); seen[0].name = 0; names[0] = 0; used_ = 1; n = 1; }
	} else while((k = p9_pread(fd, b, sizeof buf, -1)) > 0)
		for(unsigned char *p = b; p + 49 <= b + k; p += 2 + le16(p)) {
			unsigned l = le16(p+41);
			if(n == MAXENTRIES || used_ + l + 1 > sizeof names) break;
			seen[n] = entry9(p);
			seen[n++].name = used_;
			memcpy(names + used_, p+43, l);
			names[used_ + l] = 0;
			used_ += l + 1;
		}
	p9_close(fd);
	w->n = n;
	w->seensize = n * sizeof *seen + 1; w->namesize = used_ + 1;
	w->seen = getmem(w->seensize); w->names = getmem(w->namesize);
	if(w->seen && w->names) { memcpy(w->seen, seen, n * sizeof *seen); memcpy(w->names, names, used_); } else w->n = 0;
	unlock(&uselock);
	return 0;
}

static void event(Obj *o, Watched *w, unsigned what, const char *name) {
	if(!(what & (w->mask | IN_IGNORED))) return;
	struct inotify_event e = { .wd = w->wd, .mask = what };
	size_t l = name && *name ? strlen(name) + 1 : 0;
	e.len = (l + 15) & -16;
	char b[sizeof e + 272] = {0};
	if(l > 256 || RING - (o->w - o->r) < sizeof e + e.len) return;
	memcpy(b, &e, sizeof e);
	if(l) memcpy(b + sizeof e, name, l);
	for(size_t i = 0; i < sizeof e + e.len; i++) o->ring[(o->w + i) % RING] = b[i];
	__atomic_add_fetch(&o->w, sizeof e + e.len, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&o->seq, 1, __ATOMIC_SEQ_CST);
}

static void compare(Obj *o, Watched *w) {
	Watched old = *w;
	if(w->gone) return;
	if(look(w) < 0) {
		event(o, w, IN_DELETE_SELF, 0);
		event(o, w, IN_IGNORED, 0);
		w->gone = 1;
		return;
	}
	int guess = 0;		// folders are listed in the same order each time, nearly
	for(int i = 0; i < w->n; i++) {
		Seen *s = w->seen + i, *was = 0;
		const char *name = w->names + s->name;
		for(int j = 0; j < old.n && !was; j++) {
			int at = (guess + j) % old.n;
			if(!strcmp(old.names + old.seen[at].name, name)) { was = old.seen + at; guess = at + 1; }
		}
		unsigned d = s->dir ? IN_ISDIR : 0;
		if(!was) { event(o, w, IN_CREATE | d, name); if(!d) event(o, w, IN_CLOSE_WRITE, name); }
		else if(was->qid != s->qid) { event(o, w, IN_MOVED_TO | d, name); was->name = ~0u; }	// another file took its place
		else {
			if(!d && (was->vers != s->vers || was->len != s->len || was->mtime != s->mtime)) { event(o, w, IN_MODIFY, name); event(o, w, IN_CLOSE_WRITE, name); }
			was->name = ~0u;
		}
	}
	for(int j = 0; j < old.n; j++)
		if(old.seen[j].name != ~0u) event(o, w, IN_DELETE | (old.seen[j].dir ? IN_ISDIR : 0), old.names + old.seen[j].name);
	forgetlook(&old);
}

static void watcher(void *v) {
	Obj *o = v;
	for(unsigned round = 0;; round++) {
		long t = p9_nsec();
		int looked = 0;
		unsigned was = o->w;
		lock(&o->lock);
		for(Watched *w = o->notify->list; w; w = w->next) if(!w->dull || (round + w->wd) % 32 == 0) { compare(o, w); looked++; }
		unlock(&o->lock);
		if(o->w != was) announce();
		long took = (p9_nsec() - t)/1000000;
		if(trace) say("watch: %d in %ld ms\n", looked, took);
		p9_sleep(took < 60 ? 300 : took < 200 ? took*5 : 1000);
	}
}

static long addwatch(Obj *o, const char *path, unsigned mask) {
	Watched *w = getmem(sizeof *w);
	unsigned char d[PATH];
	int fd = p9_open(path, 0);
	if(fd < 0) { do_munmap((uintptr_t)w, sizeof *w); return -ENOENT; }
	p9_fd2path(fd, w->path, sizeof w->path);
	p9_fstat(fd, d, sizeof d);
	p9_close(fd);
	w->dir = (d[8] & 0x80) != 0;
	w->mask = mask;
	w->dull = strstr(w->path, "/node_modules") || strstr(w->path, "/.next");
	if(mask & IN_ONLYDIR && !w->dir) { do_munmap((uintptr_t)w, sizeof *w); return -ENOTDIR; }
	lock(&o->lock);
	for(Watched *x = o->notify->list; x; x = x->next)
		if(!x->gone && !strcmp(x->path, w->path)) {
			x->mask = mask & IN_MASK_ADD ? x->mask | mask : mask;
			unlock(&o->lock);
			do_munmap((uintptr_t)w, sizeof *w);
			return x->wd;
		}
	look(w);
	w->wd = ++o->notify->wd;
	w->next = o->notify->list;
	o->notify->list = w;
	if(!o->reader) o->reader = helper(watcher, o);
	unlock(&o->lock);
	return w->wd;
}

static long removewatch(Obj *o, int wd) {
	long r = -EINVAL;
	lock(&o->lock);
	for(Watched **p = &o->notify->list; *p; p = &(*p)->next) {
		Watched *w = *p;
		if(w->wd != wd) continue;
		if(!w->gone) event(o, w, IN_IGNORED, 0);
		*p = w->next;
		forgetlook(w);
		do_munmap((uintptr_t)w, sizeof *w);
		r = 0;
		break;
	}
	unlock(&o->lock);
	announce();
	return r;
}

// Whole events only.
static long readevents(Obj *o, char *buf, size_t n) {
	size_t used_ = 0;
	lock(&o->lock);
	while(o->w != o->r) {
		struct inotify_event e;
		for(size_t i = 0; i < sizeof e; i++) ((char *)&e)[i] = o->ring[(o->r + i) % RING];
		size_t l = sizeof e + e.len;
		if(used_ + l > n) { if(!used_) { unlock(&o->lock); return -EINVAL; } break; }
		for(size_t i = 0; i < l; i++) buf[used_ + i] = o->ring[(o->r + i) % RING];
		o->r += l; used_ += l;
	}
	unlock(&o->lock);
	return used_;
}
