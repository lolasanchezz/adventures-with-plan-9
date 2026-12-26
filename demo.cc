// Ordinary C++, nothing Plan 9 about it: the same file compiles on the Mac with clang++ -std=c++20.
#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

struct Shape {
	virtual ~Shape() = default;
	virtual double area() const = 0;
	virtual std::string name() const = 0;
};
struct Circle : Shape {
	double r;
	explicit Circle(double r) : r(r) { if(r < 0) throw std::invalid_argument("a circle can't have radius " + std::to_string(r)); }
	double area() const override { return 3.14159265358979 * r * r; }
	std::string name() const override { return "circle"; }
};
struct Square : Shape {
	double s;
	explicit Square(double s) : s(s) {}
	double area() const override { return s * s; }
	std::string name() const override { return "square"; }
};

int main(int argc, char **argv) {
	std::cout << "Hello from the real C++ standard library!\n\n";

	std::vector<std::unique_ptr<Shape>> shapes;
	shapes.push_back(std::make_unique<Circle>(2));
	shapes.push_back(std::make_unique<Square>(3));
	std::sort(shapes.begin(), shapes.end(), [](auto &a, auto &b) { return a->area() < b->area(); });
	for(auto &s : shapes) std::cout << std::setw(8) << s->name() << std::fixed << std::setprecision(3) << std::setw(10) << s->area() << '\n';

	try {
		Circle bad(-1);
	} catch(const std::exception &e) {
		std::cout << "\ncaught an exception: " << e.what() << '\n';
	}

	std::ofstream("/tmp/demo.txt") << "the glenda the bunny the plan the nine\n";
	std::ifstream in("/tmp/demo.txt");
	std::map<std::string, int> count;
	for(std::string w; in >> w; ) count[w]++;
	std::cout << "\nword counts, read back from a file:\n";
	for(auto &[w, n] : count) std::cout << "  " << w << ": " << n << '\n';

	for(int i = 1; i < argc; i++) std::cout << "argument " << i << ": " << argv[i] << '\n';
}
