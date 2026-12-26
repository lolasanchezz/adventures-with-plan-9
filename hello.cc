// Modern C++, compiled by Clang, running on Plan 9.
#include "plan9.h"
using namespace p9;

struct Shape {
	virtual ~Shape() = default;
	virtual String name() const = 0;
	virtual double area() const = 0;
};
struct Circle : Shape {
	double r;
	Circle(double r) : r(r) {}
	String name() const override { return "circle"; }
	double area() const override { return 3.14159265*r*r; }
};
struct Square : Shape {
	double s;
	Square(double s) : s(s) {}
	String name() const override { return "square"; }
	double area() const override { return s*s; }
};

struct Global {
	Global() { out << "[global constructor ran before main]\n"; }
	~Global() { out << "[global destructor ran after main]\n"; }
} global;

template<class T> concept Number = __is_arithmetic(T);
template<Number... T> constexpr auto sum(T... t) { return (t + ...); }

int main(int argc, char **argv) {
	out << "Hello from C++ on Plan 9!\n";
	out << "running on: " << readfile("/dev/sysname") << " as " << readfile("/dev/user") << "\n";

	Vector<Box<Shape>> shapes;
	shapes.push(box<Circle>(2));
	shapes.push(box<Square>(3));
	shapes.push(box<Circle>(1));
	sort(shapes, [](auto &a, auto &b) { return a->area() < b->area(); });
	for(auto &s : shapes)
		out << "  " << s->name() << " area " << s->area() << "\n";

	static_assert(sum(1, 2, 3) == 6);
	uvlong f = 1;
	for(int i = 2; i <= 20; i++) f *= i;
	out << "20! = " << f << ", sum = " << sum(1, 2.5, 3) << "\n";
	for(int i = 1; i < argc; i++)
		out << "arg " << i << ": " << argv[i] << "\n";

	for(int y = -9; y <= 9; y++) {
		String line;
		for(int x = -44; x <= 18; x++) {
			double a = 0, b = 0;
			int n = 0;
			while(n < 40 && a*a + b*b < 4) { double t = a*a - b*b + x/22.0; b = 2*a*b + y/8.0; a = t; n++; }
			line += " .:-=+*#%@"[n*9/40];
		}
		out << line << "\n";
	}
	return 0;
}
