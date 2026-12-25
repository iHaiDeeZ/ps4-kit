// The size of a new overflow heap (runtime/ps4_overflow_plan.h). Run on a PC from the repository root:
//   clang++ -std=c++17 -fsanitize=address,undefined tests/heap/overflow_plan_test.cpp -o /tmp/plan && /tmp/plan
#include "../../runtime/ps4_overflow_plan.h"

#include <algorithm>
#include <cstdio>
#include <random>
#include <vector>

using namespace ps4kit;
constexpr size_t MB = OVERFLOW_MB;
static int failures = 0;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

struct Memory {
    std::vector<std::pair<int64_t, int64_t>> runs;  // start, size
    int asks = 0;
    bool ask(int64_t lo, int64_t hi, int64_t* start, size_t* size) {
        asks++;
        *size = 0;
        for (auto [s, n] : runs) {
            const int64_t a = std::max(s, lo), b = std::min(s + n, hi);
            if (b > a && static_cast<size_t>(b - a) > *size)
                *start = a, *size = static_cast<size_t>(b - a);
        }
        return *size != 0;
    }
    uint64_t total() { return totalFreeRuns(int64_t(6) << 30, [this](auto... a) { return ask(a...); }); }
    size_t largest() {
        size_t m = 0;
        for (auto r : runs) m = std::max(m, static_cast<size_t>(r.second));
        return m;
    }
    // The heap the runtime would make: its size, 0 if refused; taken out of the memory
    size_t grow(size_t top, size_t want, size_t reserve, size_t last) {
        size_t sizes[OVERFLOW_TRIES];
        overflowSizes(top, want, sizes);
        for (int i = 0; i < OVERFLOW_TRIES; i++) {
            if (!overflowFits(i, sizes[i], largest(), last ? total() : 0, reserve, last))
                continue;
            for (auto& r : runs)
                if (static_cast<size_t>(r.second) >= sizes[i]) {
                    r.first += sizes[i], r.second -= sizes[i];
                    return sizes[i];
                }
        }
        return 0;
    }
};

int main() {
    // the console's figures when a game's shader compiler got no memory: 347 MiB free, the largest run 136 MiB
    const Memory log{{{int64_t(100 * MB), int64_t(136 * MB)}, {int64_t(1000 * MB), int64_t(120 * MB)}, {int64_t(3000 * MB), int64_t(91 * MB)}}};
    Memory m = log;
    check(m.total() == 347 * MB, "all the runs are counted");
    check(m.grow(64 * MB, 100, 256 * MB, 0) == 0, "as it was: refused with 347 MiB free");
    size_t got = 0, n = 0;
    size_t s = 0;  // (at most 16 heaps in a program)
    while (n < 16 && (s = m.grow(64 * MB, 100, 256 * MB, 128 * MB))) got += s, n++;
    printf("     %zu heaps, %zu MiB, %llu MiB left\n", n, got / MB, static_cast<unsigned long long>(m.total() / MB));
    check(got >= 192 * MB, "now: at least 192 MiB more");
    check(m.total() >= 128 * MB, "and 128 MiB stay for the app");
    m = log;
    check(m.grow(64 * MB, 100 * MB, 256 * MB, 128 * MB) == 102 * MB, "a request bigger than a heap gets one of its size");
    check(m.grow(64 * MB, 140 * MB, 256 * MB, 128 * MB) == 0, "one that no run holds is refused");
    m = {{{0, int64_t(4096 * MB)}}};
    check(m.grow(64 * MB, 1, 256 * MB, 128 * MB) == 64 * MB, "plenty: the whole size");
    m = {{}};
    check(m.grow(64 * MB, 1, 256 * MB, 128 * MB) == 0 && m.total() == 0, "nothing free: refused");
    // any memory: never less than the last reserve left, never a run that isn't there, as before with last 0
    std::mt19937 rng(1);
    bool keeps = true, same = true, counted = true;
    for (int t = 0; t < 20000; t++) {
        Memory r;
        int64_t at = 0;
        const int k = static_cast<int>(rng() % 40);
        uint64_t sum = 0;
        for (int i = 0; i < k; i++) {
            at += (1 + rng() % 4096) * 0x4000;
            const int64_t size = (1 + rng() % 8192) * 0x4000;
            r.runs.push_back({at, size});
            at += size, sum += size;
        }
        counted &= r.total() == sum && r.asks <= 2 * k + 1;
        const size_t want = rng() % (80 * MB), top = (1 + rng() % 128) * MB;
        Memory old = r;
        size_t sizes[OVERFLOW_TRIES], expect = 0;
        overflowSizes(top, want, sizes);
        for (int i = 0; i < 4 && !expect; i++)
            if (!(r.largest() < sizes[i] + 192 * MB)) expect = sizes[i];
        same &= old.grow(top, want, 192 * MB, 0) == expect;
        const size_t s = r.grow(top, want, 256 * MB, 128 * MB);
        keeps &= !s || (r.total() >= 128 * MB && s > want);
        keeps &= !expect || s;  // whatever was given before still is
    }
    check(counted, "20000 made-up memories: every run counted, at most two asks a run");
    check(same, "with last 0 the answers are the old ones");
    check(keeps, "the last reserve always stays, and nothing given before is refused");
    printf("%d failed\n", failures);
    return failures != 0;
}
