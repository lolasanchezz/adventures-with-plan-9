// Symbolic links. Plan 9 has none, so one is kept as an append-only file that starts with LINKMARK, then the
// target. Being append-only, which is otherwise rare, shows in every directory listing, so checking costs nothing
// until there really is a link. ../port/syscall.c reports these files as links.

#define LINKMARK "!<symlink>"

static int readlink9(const char *path, char *out) {	// the target's length, or -1 if it isn't a link
	char b[PATH+16];
	unsigned char d[PATH];
	size_t m = sizeof LINKMARK - 1;
	if(p9_stat(path, d, sizeof d) < 49 || !(d[8] & 0x40)) return -1;
	int fd = p9_open(path, 0), n = fd < 0 ? -1 : p9_pread(fd, b, sizeof b, 0);
	if(fd >= 0) p9_close(fd);
	if(n <= (int)m || n - m >= PATH || memcmp(b, LINKMARK, m)) return -1;
	memcpy(out, b+m, n-m);
	out[n-m] = 0;
	return n - m;
}

// Works out where path really leads, one step at a time. Returns 1 if a link was on the way, -ELOOP if too many were.
static int expand(int dir, const char *path, int last, char *out) {
	char rest[2*PATH], t[2*PATH], target[PATH];
	int links = 0;
	if(*path == '#' || strlen(path) >= PATH) return 0;
	out[0] = 0;
	if(*path != '/') {
		int fd = dir == AT_FDCWD ? p9_open(".", 0) : dir, r = p9_fd2path(fd, out, PATH);
		if(dir == AT_FDCWD && fd >= 0) p9_close(fd);
		if(r < 0) return 0;
	}
	strcpy(rest, path);
	for(char *p = rest; *p; ) {
		while(*p == '/') p++;
		size_t n = strcspn(p, "/"), at = strlen(out);
		if(!n) break;
		char *next = p + n;
		int more = next[strspn(next, "/")] != 0;
		if(n == 1 && *p == '.') { p = next; continue; }
		if(n == 2 && p[0] == '.' && p[1] == '.') { char *s = strrchr(out, '/'); if(s) *s = 0; p = next; continue; }
		if(at + n + 2 > PATH) return 0;
		out[at] = '/'; memcpy(out+at+1, p, n); out[at+1+n] = 0;
		p = next;
		if((more || last) && readlink9(out, target) >= 0) {
			if(++links > 40) return -ELOOP;
			out[*target == '/' ? 0 : at] = 0;
			if(strlen(target) + strlen(p) + 2 > sizeof t) return 0;
			strcpy(t, target); strcat(t, p);
			strcpy(rest, t);
			p = rest;
		}
	}
	if(!*out) strcpy(out, "/");
	return links > 0;
}

static long makelink(const char *target, int dir, const char *path) {
	char at[PATH], b[PATH+16];
	unsigned char d[PATH];
	if(!*target) return -ENOENT;
	if(strlen(target) >= PATH) return -ENAMETOOLONG;
	if(*path != '/' && dir != AT_FDCWD) {
		if(p9_fd2path(dir, at, sizeof at) < 0) return -EBADF;
		if(strlen(at) + strlen(path) + 2 > sizeof at) return -ENAMETOOLONG;
		strcat(at, "/"); strcat(at, path);
		path = at;
	}
	if(p9_stat(path, d, sizeof d) >= 0) return -EEXIST;
	int fd = p9_create(path, 1 | 0x1000, 0x40000000u | 0777);
	if(fd < 0) return fail();
	int n = snprintf(b, sizeof b, "%s%s", LINKMARK, target);
	long r = p9_pwrite(fd, b, n, -1);
	p9_close(fd);
	return r == n ? 0 : -EIO;
}
