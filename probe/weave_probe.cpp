#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "bullcutter.hpp"
#include "cylcutter.hpp"
#include "stlsurf.hpp"
#include "triangle.hpp"
#include "waterline.hpp"
int main() {
    std::thread([] { std::this_thread::sleep_for(std::chrono::seconds(20)); std::puts("HANG"); std::fflush(stdout); std::_Exit(3); }).detach();
    ocl::STLSurf s; const double pi = 3.14159265358979323846, R = 10; const int n = 48, m = 24;
    auto p = [&](int i, int j) { double a = 2 * pi * (i % n) / n, b = pi * j / m - pi / 2; return ocl::Point(R * cos(b) * cos(a), R * cos(b) * sin(a), R * sin(b)); };
    for (int j = 0; j < m; ++j) for (int i = 0; i < n; ++i) {
        if (j) s.addTriangle(ocl::Triangle(p(i, j), p(i + 1, j), p(i + 1, j + 1)));
        if (j + 1 < m) s.addTriangle(ocl::Triangle(p(i, j), p(i + 1, j + 1), p(i, j + 1)));
    }
    ocl::CylCutter c(6, 30); ocl::Waterline w; w.setCutter(&c); w.setSTL(s); w.setThreads(3); w.setSampling(0.5);
    for (double z : {-5.0, 0.3, 4.0}) {
        w.reset(); w.setZ(z); w.run();
        auto loops = w.getLoops(); std::printf("z %g: %zu loops", z, loops.size());
        for (auto& l : loops) { double len = 0; for (size_t i = 0; i < l.size(); ++i) len += (l[i] - l[(i + 1) % l.size()]).norm(); std::printf(" [%zu pts, %.4f]", l.size(), len); }
        std::puts("");
    }
    std::puts("OK"); std::fflush(stdout); std::_Exit(0);
}
