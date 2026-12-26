// Startup, system calls and the support routines Clang expects to find.
#include "plan9.h"

// Plan 9 system call: number in AX, arguments on the stack above the return address, INT 64.
#define SYSCALL(name, num) asm(".text\n.globl " #name "\n" #name ":\n\tmovl $" #num ", %eax\n\tint $64\n\tret\n")
SYSCALL(plan9_close, 4);
SYSCALL(plan9_exits, 8);
SYSCALL(plan9_open, 14);
SYSCALL(plan9_sleep, 17);
SYSCALL(plan9_create, 22);
SYSCALL(plan9_brk, 24);
SYSCALL(plan9_errstr, 41);
SYSCALL(plan9_pread, 50);
SYSCALL(plan9_pwrite, 51);

// The kernel starts us with argc at 0(SP) and the argv strings right after it.
asm(".text\n.globl _start\n_start:\n\tmovl %esp, %eax\n\txorl %ebp, %ebp\n\tandl $-16, %esp\n\tsubl $12, %esp\n\tpushl %eax\n\tcall p9_start\n");

int main(int, char **);
extern "C" {
extern char end[];
extern void (*__init_array_start[])(), (*__init_array_end[])();
int plan9_brk(void *);

void *memcpy(void *d, const void *s, usize n) { auto a = (volatile char *)d; auto b = (const char *)s; while(n--) *a++ = *b++; return d; }
void *memset(void *d, int c, usize n) { auto a = (volatile char *)d; while(n--) *a++ = c; return d; }
void *memmove(void *d, const void *s, usize n) {
	auto a = (volatile char *)d; auto b = (const char *)s;
	if(a < b) while(n--) *a++ = *b++;
	else while(n--) a[n] = b[n];
	return d;
}

static uvlong divmod(uvlong n, uvlong d, uvlong *r) {
	uvlong q = 0, m = 0;
	for(int i = 63; i >= 0; i--) { m = m<<1 | (n>>i & 1); if(m >= d) { m -= d; q |= 1ull<<i; } }
	*r = m;
	return q;
}
uvlong __udivdi3(uvlong n, uvlong d) { uvlong r; return divmod(n, d, &r); }
uvlong __umoddi3(uvlong n, uvlong d) { uvlong r; divmod(n, d, &r); return r; }

struct Exit { void (*f)(void *); void *a; };
static Exit exits_[64];
static int nexits;
void *__dso_handle;
int __cxa_atexit(void (*f)(void *), void *a, void *) { if(nexits == 64) return -1; exits_[nexits++] = {f, a}; return 0; }
void __cxa_pure_virtual() { sys::plan9_exits("pure virtual call"); }
int __cxa_guard_acquire(uvlong *g) { return !*(char *)g; }
void __cxa_guard_release(uvlong *g) { *(char *)g = 1; }

[[noreturn, gnu::used]] void p9_start(int *sp) {
	for(auto f = __init_array_start; f < __init_array_end; f++) (*f)();
	int r = main(sp[0], (char **)(sp+1));
	while(nexits > 0) { Exit e = exits_[--nexits]; e.f(e.a); }
	sys::plan9_exits(r ? "error" : nullptr);
}
}

// Allocator: power-of-two free lists on top of brk.
namespace {
struct Free { Free *next; };
Free *lists[32];
char *cur = end, *lim = end;
}
void *operator new(usize n) {
	int k = 4;
	while((usize(1)<<k) < n+16) k++;
	char *p = (char *)lists[k];
	if(p) lists[k] = lists[k]->next;
	else {
		usize sz = usize(1)<<k;
		cur = (char *)(((usize)cur + 15) & ~usize(15));
		if(cur+sz > lim) {
			char *l = (char *)(((usize)cur + sz + 0xffff) & ~usize(0xffff));
			if(plan9_brk(l) < 0) sys::plan9_exits("out of memory");
			lim = l;
		}
		p = cur; cur += sz;
	}
	*(int *)p = k;
	return p+16;
}
void operator delete(void *v) noexcept {
	if(!v) return;
	char *p = (char *)v - 16;
	int k = *(int *)p;
	((Free *)p)->next = lists[k];
	lists[k] = (Free *)p;
}
void operator delete(void *v, usize) noexcept { operator delete(v); }
void *operator new[](usize n) { return operator new(n); }
void operator delete[](void *v) noexcept { operator delete(v); }
void operator delete[](void *v, usize) noexcept { operator delete(v); }

namespace p9 {
constinit Out out(1), err(2);
String readfile(const char *path) {
	String s;
	int fd = sys::plan9_open(path, 0);
	if(fd < 0) return s;
	char buf[1024];
	for(int n; (n = sys::plan9_pread(fd, buf, sizeof buf, -1)) > 0; )
		for(int i = 0; i < n; i++) s += buf[i];
	sys::plan9_close(fd);
	return s;
}
}
