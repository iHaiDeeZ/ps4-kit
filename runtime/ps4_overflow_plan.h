// How big the next overflow heap may be (ps4_runtime.cpp, addOverflowHeap): the arithmetic alone, so that
// tests/heap/overflow_plan_test.cpp runs it on a PC.
#pragma once
#include <cstddef>
#include <cstdint>

namespace ps4kit {

constexpr size_t OVERFLOW_MB = 1024 * 1024;
constexpr int OVERFLOW_TRIES = 5;

// All of the free direct memory. The system says only the largest free run in a range, so each run is found by
// asking again on both sides of the last one. `ask(lo, hi, &start, &size)`: the largest free run between lo and hi,
// false if there is none. Never more than what is free: runs past the limits aren't counted.
template <typename Ask>
uint64_t totalFreeRuns(int64_t end, Ask ask) {
    constexpr int DEPTH = 64, ASKS = 1024;
    constexpr int64_t PAGE = 0x4000;
    struct { int64_t lo, hi; } todo[DEPTH];
    uint64_t total = 0;
    int depth = 0;
    todo[depth++] = {0, end};
    for (int asks = 0; depth && asks < ASKS;) {
        const int64_t lo = todo[depth - 1].lo, hi = todo[depth - 1].hi;
        depth--;
        if (hi - lo < PAGE)
            continue;
        asks++;
        int64_t start = 0;
        size_t size = 0;
        if (!ask(lo, hi, &start, &size) || !size)
            continue;
        const int64_t from = start > lo ? start : lo;
        const int64_t to = start + static_cast<int64_t>(size) < hi ? start + static_cast<int64_t>(size) : hi;
        if (to <= from)
            continue;
        total += static_cast<uint64_t>(to - from);
        if (from - lo >= PAGE && depth < DEPTH)
            todo[depth++] = {lo, from};
        if (hi - to >= PAGE && depth < DEPTH)
            todo[depth++] = {to, hi};
    }
    return total;
}

// The sizes to try, largest first: top and 3/4, 1/2 and 1/4 of it, 16 MiB at least and never less than the request
// (`want`) that did not fit; the fifth is the last resort's, the smallest that will do. Whole 2 MiB pages.
inline void overflowSizes(size_t top, size_t want, size_t (&sizes)[OVERFLOW_TRIES]) {
    constexpr size_t MB = OVERFLOW_MB;
    if (top < 16 * MB)
        top = 16 * MB;
    const size_t need = (want + MB + 2 * MB - 1) & ~(2 * MB - 1);
    const size_t wanted[OVERFLOW_TRIES] = {top, top / 4 * 3, top / 2, top / 4, 16 * MB};
    for (int i = 0; i < OVERFLOW_TRIES; i++) {
        size_t size = (wanted[i] + 2 * MB - 1) & ~(2 * MB - 1);
        if (size < 16 * MB)
            size = 16 * MB;
        sizes[i] = size < need ? need : size;
    }
}

// May try `i` have a heap of `size`? last 0: the largest run must hold it and the reserve (each port as it was).
// Otherwise the run holds the heap and the reserve is left of all that is free, wherever it lies; the last try may go
// into the reserve, down to `last`.
inline bool overflowFits(int i, size_t size, size_t largest, uint64_t total, size_t reserve, size_t last) {
    if (!last)
        return i < OVERFLOW_TRIES - 1 && largest >= size && largest - size >= reserve;
    if (total < largest)
        total = largest;  // (a total that came out wrong must not refuse what the run can give)
    const uint64_t keep = i < OVERFLOW_TRIES - 1 ? reserve : last < reserve ? last : reserve;
    return largest >= size && total - size >= keep;
}

}  // namespace ps4kit
