#include "linebounce/linebounce.hpp"

#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>

alignas(128) static std::atomic<uint64_t> g_a{0};
alignas(128) static std::atomic<uint64_t> g_b{0};

int main(int argc, char** argv) {
    lb::ensure_no_aslr(argc, argv);
    auto r = lb::run({.seed = 42, .quantum = 8, .line = 64}, {
        [] { for (int i = 0; i < 300; ++i) g_a.fetch_add(1, std::memory_order_relaxed); },
        [] { for (int i = 0; i < 300; ++i) g_b.fetch_add(1, std::memory_order_relaxed); },
    });
    std::printf("%016" PRIx64 "\n", r.trace_hash);
    return 0;
}
