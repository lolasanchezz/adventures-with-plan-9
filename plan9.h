// A very small C++ runtime for Plan 9: system calls, print, String, Vector, Box.
#pragma once
typedef decltype(sizeof 0) usize;
typedef long long vlong;
typedef unsigned long long uvlong;

inline void *operator new(usize, void *p) noexcept { return p; }

namespace sys {
extern "C" {
	int plan9_open(const char *, int);
	int plan9_close(int);
	int plan9_create(const char *, int, unsigned);
	int plan9_pread(int, void *, int, vlong);
	int plan9_pwrite(int, const void *, int, vlong);
	int plan9_sleep(int);
	int plan9_errstr(char *, unsigned);
	[[noreturn]] void plan9_exits(const char *);
}
}

namespace p9 {
template<class T> struct RemoveRef { using type = T; };
template<class T> struct RemoveRef<T &> { using type = T; };
template<class T> struct RemoveRef<T &&> { using type = T; };
template<class T> constexpr typename RemoveRef<T>::type &&move(T &&t) noexcept
	{ return static_cast<typename RemoveRef<T>::type &&>(t); }
template<class T> constexpr T &&forward(typename RemoveRef<T>::type &t) noexcept
	{ return static_cast<T &&>(t); }

constexpr usize length(const char *s) { usize n = 0; while(s[n]) n++; return n; }

template<class T> class Vector {
	T *p = nullptr;
	usize n = 0, cap = 0;
	void grow() {
		usize c = cap ? cap*2 : 4;
		T *q = static_cast<T *>(::operator new(c*sizeof(T)));
		for(usize i = 0; i < n; i++) { new(&q[i]) T(move(p[i])); p[i].~T(); }
		::operator delete(p);
		p = q; cap = c;
	}
public:
	Vector() = default;
	Vector(const Vector &o) { for(auto &x : o) push(x); }
	Vector(Vector &&o) noexcept : p(o.p), n(o.n), cap(o.cap) { o.p = nullptr; o.n = o.cap = 0; }
	Vector &operator=(Vector o) noexcept { swap(o); return *this; }
	~Vector() { while(n) p[--n].~T(); ::operator delete(p); }
	void swap(Vector &o) noexcept {
		auto a = p; p = o.p; o.p = a;
		auto b = n; n = o.n; o.n = b;
		b = cap; cap = o.cap; o.cap = b;
	}
	void push(T v) { if(n == cap) grow(); new(&p[n++]) T(move(v)); }
	usize size() const { return n; }
	T *data() { return p; }
	const T *data() const { return p; }
	T &operator[](usize i) { return p[i]; }
	const T &operator[](usize i) const { return p[i]; }
	T *begin() { return p; }
	T *end() { return p+n; }
	const T *begin() const { return p; }
	const T *end() const { return p+n; }
};

class String {
	Vector<char> v;
public:
	String() = default;
	String(const char *s) { *this += s; }
	String &operator+=(char c) { v.push(c); return *this; }
	String &operator+=(const char *s) { while(*s) v.push(*s++); return *this; }
	String &operator+=(const String &s) { for(usize i = 0, n = s.size(); i < n; i++) v.push(s.v[i]); return *this; }
	friend String operator+(String a, const String &b) { a += b; return a; }
	usize size() const { return v.size(); }
	const char *data() const { return v.data(); }
};

template<class T> class Box {		// like std::unique_ptr
	T *p;
public:
	explicit Box(T *q = nullptr) : p(q) {}
	Box(Box &&o) noexcept : p(o.p) { o.p = nullptr; }
	template<class U> Box(Box<U> &&o) noexcept : p(o.release()) {}
	Box &operator=(Box &&o) noexcept { T *t = o.release(); delete p; p = t; return *this; }
	Box(const Box &) = delete;
	~Box() { delete p; }
	T *release() { T *q = p; p = nullptr; return q; }
	T *operator->() const { return p; }
	T &operator*() const { return *p; }
};
template<class T, class... A> Box<T> box(A &&...a) { return Box<T>(new T(forward<A>(a)...)); }

template<class T, class Less> void sort(Vector<T> &v, Less less) {
	for(usize i = 1; i < v.size(); i++)
		for(usize j = i; j > 0 && less(v[j], v[j-1]); j--) { T t = move(v[j]); v[j] = move(v[j-1]); v[j-1] = move(t); }
}

class Out {
	int fd;
public:
	constexpr explicit Out(int f) : fd(f) {}
	Out &write(const char *s, usize n) {
		while(n > 0) { int m = sys::plan9_pwrite(fd, s, n > 8192 ? 8192 : n, -1); if(m <= 0) break; s += m; n -= m; }
		return *this;
	}
	Out &operator<<(const char *s) { return write(s, length(s)); }
	Out &operator<<(const String &s) { return write(s.data(), s.size()); }
	Out &operator<<(char c) { return write(&c, 1); }
	Out &operator<<(uvlong u) { char b[24]; int i = 24; do b[--i] = '0' + u%10; while(u /= 10); return write(b+i, 24-i); }
	Out &operator<<(vlong n) { if(n < 0) { *this << '-'; return *this << (0 - (uvlong)n); } return *this << (uvlong)n; }
	Out &operator<<(int n) { return *this << (vlong)n; }
	Out &operator<<(unsigned n) { return *this << (uvlong)n; }
	Out &operator<<(unsigned long n) { return *this << (uvlong)n; }
	Out &operator<<(double d) {		// three decimals
		if(d < 0) { *this << '-'; d = -d; }
		uvlong t = (uvlong)(d*1000 + 0.5);
		*this << t/1000 << '.';
		return *this << char('0' + t/100%10) << char('0' + t/10%10) << char('0' + t%10);
	}
};
extern Out out, err;

String readfile(const char *path);
}
