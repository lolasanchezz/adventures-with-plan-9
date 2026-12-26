// libc++'s from_chars for floating point needs LLVM's own libc; use strtod instead.
#define _LIBCPP_SRC_INCLUDE_FROM_CHARS_FLOATING_POINT_H
#include <charconv>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
_LIBCPP_BEGIN_NAMESPACE_STD
template <class F>
__from_chars_result<F> __from_chars_floating_point_impl(const char *first, const char *last, chars_format fmt) {
	const char *p = first;
	bool neg = p != last && *p == '-', hex = fmt == chars_format::hex;
	if(neg) p++;
	auto word = [&](const char *w) { size_t n = strlen(w); return size_t(last-p) >= n && !strncasecmp(p, w, n) ? n : 0; };
	const char *body = p;
	if(size_t n = word("infinity") ?: word("inf") ?: word("nan")) {
		F v = tolower(*p) == 'i' ? numeric_limits<F>::infinity() : numeric_limits<F>::quiet_NaN();
		p += n;
		if(tolower(*body) == 'n' && p != last && *p == '(') {	// nan(chars)
			const char *q = p+1;
			while(q != last && (isalnum((unsigned char)*q) || *q == '_')) q++;
			if(q != last && *q == ')') p = q+1;
		}
		return {neg ? -v : v, p - first, errc{}};
	}
	int digits = 0;
	auto run = [&] { for(; p != last && (hex ? isxdigit((unsigned char)*p) : isdigit((unsigned char)*p)); p++) digits++; };
	run();
	if(p != last && *p == '.') { p++; run(); }
	if(!digits) return {0, 0, errc::invalid_argument};
	bool sci = bool(fmt & chars_format::scientific), exp = false;
	if((hex || sci) && p != last && tolower(*p) == (hex ? 'p' : 'e')) {
		const char *q = p+1;
		if(q != last && (*q == '+' || *q == '-')) q++;
		if(q != last && isdigit((unsigned char)*q)) {
			while(q != last && isdigit((unsigned char)*q)) q++;
			p = q; exp = true;
		}
	}
	if(!hex && sci && !exp && !bool(fmt & chars_format::fixed)) return {0, 0, errc::invalid_argument};
	string s = string(neg ? "-" : "") + (hex ? "0x" : "") + string(body, p);
	int saved = errno;
	errno = 0;
	F v;
	if constexpr(sizeof(F) == sizeof(float)) v = strtof(s.c_str(), nullptr); else v = strtod(s.c_str(), nullptr);
	bool range = errno == ERANGE && (v == 0 || v > numeric_limits<F>::max() || v < numeric_limits<F>::lowest());
	errno = saved;
	return {v, p - first, range ? errc::result_out_of_range : errc{}};
}
_LIBCPP_END_NAMESPACE_STD
#include "../third_party/libcxx/src/charconv.cpp"
