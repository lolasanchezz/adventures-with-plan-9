// Exercises the standard library with output that must be the same on every system.
#include <algorithm>
#include <any>
#include <atomic>
#include <bitset>
#include <charconv>
#include <chrono>
#include <cmath>
#include <complex>
#include <csetjmp>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <queue>
#include <random>
#include <ranges>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <system_error>
#include <typeinfo>
#include <unordered_map>
#include <variant>
#include <vector>
namespace fs = std::filesystem;
using namespace std::literals;

static void title(const char *s) { std::cout << "\n[" << s << "]\n"; }
template <class T> static std::string bits(T v) { unsigned long long u = 0; memcpy(&u, &v, sizeof v); return std::format("{:x}", u); }

struct Noisy { std::string n; ~Noisy() { std::cout << "~" << n << ' '; } };
struct Base { virtual ~Base() = default; };
struct A : virtual Base { int a = 1; };
struct B : virtual Base { int b = 2; };
struct C : A, B {};
struct MyError : std::runtime_error { int code; MyError(int c) : runtime_error("my error"), code(c) {} };

static void deep(int n) { Noisy x{std::to_string(n)}; if(n == 0) throw MyError(42); deep(n-1); }
static thread_local int tls = 5;
struct Static { std::string s = "static"; ~Static() { std::printf("static destructor ran\n"); } } global;

int main() {
	title("containers");
	std::vector<int> v(20); std::iota(v.begin(), v.end(), 1);
	std::mt19937 rng(12345); std::mt19937_64 rng64(99);
	for(int i = 0; i < 4; i++) std::cout << rng() << ' ' << rng64() << ' ';
	std::cout << '\n';
	std::ranges::reverse(v);
	std::cout << std::accumulate(v.begin(), v.end(), 0) << ' ' << v[0] << ' ' << std::ranges::count_if(v, [](int x) { return x%3 == 0; }) << '\n';
	std::unordered_map<std::string, long long> um;
	for(int i = 0; i < 20000; i++) um["key" + std::to_string(i * 7919 % 5000)] += i;
	long long sum = 0; for(auto &[k, x] : um) sum += x * (long long)k.size();
	std::cout << um.size() << ' ' << sum << '\n';
	std::set<std::string> st{"pear", "apple", "fig"}; std::deque<int> dq{1, 2}; dq.push_front(0);
	std::list<int> li{3, 1, 2}; li.sort(); std::priority_queue<int> pq; for(int i : {3, 9, 4}) pq.push(i);
	std::cout << *st.begin() << ' ' << dq.front() << ' ' << li.back() << ' ' << pq.top() << ' ' << std::bitset<12>(1234) << '\n';
	for(int x : std::views::iota(1, 50) | std::views::filter([](int i) { return i%7 == 0; }) | std::views::transform([](int i) { return i*i; })) std::cout << x << ' ';
	std::cout << '\n';

	title("numbers");
	std::cout << std::format("{:>8.3f}|{:<6}|{:^7}|{:#x}|{:e}|{}", 3.14159, 42, "mid", 255, 12345.678, 0.1) << '\n';
	for(double d : {std::sin(1.0), std::exp(2.5), std::sqrt(2.0), std::floor(-2.5), std::fmod(10.0, 3.3), std::atan2(1.0, -2.0)}) std::cout << std::setprecision(14) << d << ' ';
	std::cout << '\n';
	volatile double one = 1, three = 3, zero = 0; volatile long long big = 9007199254740993LL; volatile unsigned long long ub = ~0ull;
	std::cout << bits((double)(one/three)) << ' ' << one/zero << ' ' << -one/zero << ' ' << std::isnan(zero/zero) << ' ' << big/7 << ' ' << big%1000 << ' ' << ub/3 << ' ' << (long long)(double)big << ' ' << (int)-2.9 << '\n';
	double d = 0; std::string num = "6.02214076e23xyz"; auto fr = std::from_chars(num.data(), num.data()+num.size(), d);
	float f = 0; std::string fs1 = "-0.1"; std::from_chars(fs1.data(), fs1.data()+4, f); double h = 0; std::string hs = "1.8p3"; std::from_chars(hs.data(), hs.data()+hs.size(), h, std::chars_format::hex);
	std::cout << bits(d) << ' ' << fr.ptr << ' ' << bits(f) << ' ' << h << ' ' << std::stod("1e-300") << ' ' << std::stoll("-9223372036854775808") << '\n';
	char tb[64]; auto tc = std::to_chars(tb, tb+64, 5e-324); std::cout << std::string(tb, tc.ptr) << ' ' << std::abs(std::complex<double>(3, 4)) << '\n';
	std::normal_distribution<double> nd; double acc = 0; for(int i = 0; i < 1000; i++) acc += nd(rng); std::cout << std::setprecision(8) << acc << '\n';

	title("strings and streams");
	std::string text = "2026-12-26 and 1992-09-21";
	std::regex re(R"((\d{4})-(\d\d)-(\d\d))");
	for(std::sregex_iterator i(text.begin(), text.end(), re), e; i != e; ++i) std::cout << (*i)[1] << '/' << (*i)[2] << ' ';
	std::cout << std::regex_replace(text, re, "$3.$2") << '\n';
	std::istringstream is("12 abc 3.5 0x1f"); int i1; std::string s1; double d1; int i2; is >> i1 >> s1 >> d1 >> std::hex >> i2; std::cout << i1 << s1 << d1 << ' ' << i2 << ' ' << is.eof() << '\n';
	std::cout << std::boolalpha << true << ' ' << std::quoted("say \"hi\"") << ' ' << std::hex << std::showbase << 48879 << std::dec << ' ' << std::put_time(std::gmtime(&(const time_t &)time_t(1000000000)), "%Y-%m-%d %H:%M:%S %A") << '\n';
	std::wstring ws = L"wide"; std::cout << ws.size() << ' ' << "привет Глenda ☺" << '\n';

	title("types");
	std::variant<int, std::string> var = "text"s; std::any any = 3.5; std::optional<int> opt;
	std::cout << std::visit([](auto &x) { return sizeof x > 4; }, var) << ' ' << std::any_cast<double>(any) << ' ' << opt.value_or(-1) << '\n';
	C c; Base *b = &c; std::cout << dynamic_cast<B *>(b)->b << ' ' << (dynamic_cast<MyError *>((std::exception *)nullptr) == nullptr) << ' ' << (typeid(*b) == typeid(C)) << '\n';
	auto sp = std::make_shared<Noisy>("shared"); std::weak_ptr<Noisy> wp = sp; std::cout << sp.use_count() << ' '; sp.reset(); std::cout << wp.expired() << '\n';
	std::function<int(int)> fib = [&](int n) { return n < 2 ? n : fib(n-1) + fib(n-2); }; tls += fib(20); std::cout << tls << '\n';
	std::atomic<long long> at{1}; at += 41; long long want = 42; std::cout << at.compare_exchange_strong(want, 7) << at << '\n';

	title("exceptions");
	try { deep(5); } catch(const std::runtime_error &e) { std::cout << "| " << e.what() << ' ' << dynamic_cast<const MyError &>(e).code << '\n'; }
	try { try { throw 7; } catch(...) { std::throw_with_nested(std::logic_error("outer")); } }
	catch(const std::exception &e) { std::cout << e.what(); try { std::rethrow_if_nested(e); } catch(int i) { std::cout << " <- " << i << '\n'; } }
	try { (void)std::vector<int>().at(3); } catch(const std::out_of_range &) { std::cout << "out_of_range\n"; }
	try { std::any_cast<int>(any); } catch(const std::bad_any_cast &e) { std::cout << e.what() << '\n'; }
	try { std::regex bad("(("); } catch(const std::regex_error &) { std::cout << "regex_error\n"; }
	int data[] = {3, 1, 2};
	try { qsort(data, 3, sizeof(int), [](const void *, const void *) -> int { throw "through C code"; }); } catch(const char *m) { std::cout << m << '\n'; }
	std::exception_ptr ep; try { throw MyError(9); } catch(...) { ep = std::current_exception(); }
	try { std::rethrow_exception(ep); } catch(MyError &e) { std::cout << "exception_ptr " << e.code << '\n'; }
	long caught = 0; for(int i = 0; i < 20000; i++) try { throw i; } catch(int x) { caught += x; }
	std::cout << caught << '\n';
	std::jmp_buf jb; volatile int times = 0; if(setjmp(jb) < 3) { times = times + 1; longjmp(jb, times); } std::cout << "longjmp " << times << '\n';

	title("files");
	fs::path dir = "/tmp/cxxtest"; fs::remove_all(dir);
	std::cout << fs::create_directories(dir / "a/b") << fs::create_directories(dir / "a/b") << fs::exists(dir / "nope") << fs::is_directory(dir / "a") << '\n';
	{ std::ofstream o(dir / "one.txt"); for(int i = 0; i < 5000; i++) o << "line " << i << '\n'; }
	{ std::ofstream o(dir / "one.txt", std::ios::app); o << "appended\n"; }
	{ std::ifstream i(dir / "one.txt"); std::string l, last; int n = 0; while(getline(i, l)) { n++; last = l; } std::cout << n << ' ' << last << ' ' << fs::file_size(dir / "one.txt") << '\n'; }
	{ std::fstream x(dir / "one.txt", std::ios::in | std::ios::out | std::ios::binary); x.seekp(5); x << "ZERO"; x.seekg(-9, std::ios::end); std::string w; x >> w; x.seekg(0); getline(x, w); std::cout << w << ' ' << x.tellg() << '\n'; }
	fs::copy_file(dir / "one.txt", dir / "a/two.txt"); fs::rename(dir / "a/two.txt", dir / "a/three.txt"); fs::resize_file(dir / "a/three.txt", 100);
	std::vector<std::string> names; for(auto &e : fs::recursive_directory_iterator(dir)) names.push_back(e.path().string() + (e.is_directory() ? "/" : " " + std::to_string(e.file_size())));
	std::ranges::sort(names); for(auto &n : names) std::cout << n << '\n';
	fs::current_path(dir / "a"); std::cout << fs::current_path().filename() << ' ' << fs::relative("/tmp/cxxtest/one.txt") << ' ' << fs::canonical("../a/./b").filename() << '\n';
	std::error_code ec; fs::file_size(dir / "nope", ec); std::cout << (ec == std::errc::no_such_file_or_directory) << ' '; fs::remove(dir / "a", ec); std::cout << (ec == std::errc::directory_not_empty) << ' ';
	std::ofstream bad("/tmp/cxxtest/a"); std::cout << bad.is_open() << ' ' << strerror(errno) << '\n';
	try { fs::create_directory("/tmp/cxxtest/no/such"); } catch(const fs::filesystem_error &e) { std::cout << e.code().message() << '\n'; }
	fs::current_path("/tmp"); std::cout << fs::remove_all(dir) << ' ' << fs::exists(dir) << '\n';

	title("memory and time");
	{ std::vector<std::unique_ptr<std::string>> ps; std::size_t total = 0; std::mt19937 r(1);
	  for(int i = 0; i < 60000; i++) { ps.push_back(std::make_unique<std::string>(r()%300, char('a' + i%26))); if(i%3 == 0) ps[r()%ps.size()].reset(); }
	  for(auto &p : ps) if(p) total += p->size() * (p->empty() ? 1 : p->front()); std::cout << total << '\n'; }
	{ std::vector<char> grow; for(int i = 0; i < 20000000; i++) grow.push_back(char(i)); std::cout << grow.size() << ' ' << (int)grow[12345678] << '\n'; }
	try { std::vector<char> huge(0xffffffffull > SIZE_MAX/2 ? 2000000000u : SIZE_MAX/2 + 0ull); } catch(const std::bad_alloc &e) { std::cout << "bad_alloc\n"; }
	auto t0 = std::chrono::steady_clock::now(); timespec ts{0, 50000000}; nanosleep(&ts, nullptr);
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); std::cout << (ms >= 49 && ms < 1000) << ' ' << (std::random_device{}() != std::random_device{}()) << ' ' << (time(nullptr) > 1700000000) << '\n';
	std::string line; int lines = 0; while(getline(std::cin, line)) lines++; std::cout << "stdin lines " << lines << ' ' << (getenv("HOME") != nullptr) << '\n';
	return 3;
}
