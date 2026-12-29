#include "linebounce/linebounce.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>

using A = std::atomic<uint64_t>;

struct alignas(64) Packed {
    A a{0};
    A b{0};
    char pad[112];
};
struct Padded {
    alignas(64) A a{0};
    alignas(64) A b{0};
};

alignas(128) static Packed g_packed;
alignas(128) static Padded g_padded;

int main(int argc, char** argv) {
    lb::ensure_no_aslr(argc, argv);
    int exact = 0;
    constexpr int kSeeds = 200;
    for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
        g_packed.a = 0; g_packed.b = 0;
        auto p = lb::run({.seed = seed, .quantum = 8, .line = 64}, {
            [] { for (int i = 0; i < 500; ++i) g_packed.a.fetch_add(1, std::memory_order_relaxed); },
            [] { for (int i = 0; i < 500; ++i) g_packed.b.fetch_add(1, std::memory_order_relaxed); },
        });
        auto pred = p.trace.relocate(&g_packed.b, sizeof(g_packed.b), lb::fresh_line).replay();
        g_padded.a = 0; g_padded.b = 0;
        auto real = lb::run({.seed = seed, .quantum = 8, .line = 64}, {
            [] { for (int i = 0; i < 500; ++i) g_padded.a.fetch_add(1, std::memory_order_relaxed); },
            [] { for (int i = 0; i < 500; ++i) g_padded.b.fetch_add(1, std::memory_order_relaxed); },
        });
        if (p.transfers > 0 && pred.transfers == real.transfers && pred.transfers == 0) {
            ++exact;
        }
    }
    std::printf("counterfactual == real edit: %d/%d seeds\n", exact, kSeeds);
    assert(exact == kSeeds);
    return 0;
}
