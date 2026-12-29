#include "linebounce/linebounce.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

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

static constexpr uint64_t kItems = 20000;
static constexpr uint64_t kCap = 64;

template <bool Cached>
struct SpscQueue {
    alignas(64) A head{0};
    alignas(64) uint64_t tail_cache = 0;
    alignas(64) A tail{0};
    alignas(64) uint64_t head_cache = 0;
    alignas(64) uint64_t slot[kCap]{};

    void reset() {
        head.store(0, std::memory_order_relaxed);
        tail.store(0, std::memory_order_relaxed);
        tail_cache = 0;
        head_cache = 0;
    }

    void push(uint64_t v) {
        auto h = head.load(std::memory_order_relaxed);
        if constexpr (Cached) {
            while (h - tail_cache == kCap) {
                tail_cache = tail.load(std::memory_order_acquire);
            }
        } else {
            while (h - tail.load(std::memory_order_acquire) == kCap) {}
        }
        slot[h % kCap] = v;
        head.store(h + 1, std::memory_order_release);
    }

    uint64_t pop() {
        auto t = tail.load(std::memory_order_relaxed);
        if constexpr (Cached) {
            while (head_cache == t) {
                head_cache = head.load(std::memory_order_acquire);
            }
        } else {
            while (head.load(std::memory_order_acquire) == t) {}
        }
        auto v = slot[t % kCap];
        tail.store(t + 1, std::memory_order_release);
        return v;
    }
};

alignas(128) static SpscQueue<false> g_reload;
alignas(128) static SpscQueue<true> g_cached;

template <typename T>
static void inc_loop(T& x, bool first, int n) {
    for (int i = 0; i < n; ++i) {
        (first ? x.a : x.b).fetch_add(1, std::memory_order_relaxed);
    }
}

static void demo_counters() {
    lb::Config cfg{.seed = 42, .quantum = 8, .line = 64};

    g_packed.a = 0;
    g_packed.b = 0;
    auto p = lb::run(cfg, {
        [] { inc_loop(g_packed, true, 20000); },
        [] { inc_loop(g_packed, false, 20000); },
    });
    std::printf("counters/packed             transfers=%-6llu true=%-6llu false=%-6llu cold=%llu upgrades=%llu\n",
        (unsigned long long)p.transfers,
        (unsigned long long)p.true_sharing,
        (unsigned long long)p.false_sharing,
        (unsigned long long)p.cold_misses,
        (unsigned long long)p.upgrades);

    auto pred = p.trace.relocate(&g_packed.b, sizeof(g_packed.b), lb::fresh_line).replay();
    std::printf("  predicted: move b -> new  transfers=%-6llu true=%-6llu false=%-6llu\n",
        (unsigned long long)pred.transfers,
        (unsigned long long)pred.true_sharing,
        (unsigned long long)pred.false_sharing);

    g_padded.a = 0;
    g_padded.b = 0;
    auto r = lb::run(cfg, {
        [] { inc_loop(g_padded, true, 20000); },
        [] { inc_loop(g_padded, false, 20000); },
    });
    std::printf("counters/padded (real edit) transfers=%-6llu true=%-6llu false=%-6llu\n",
        (unsigned long long)r.transfers,
        (unsigned long long)r.true_sharing,
        (unsigned long long)r.false_sharing);

    g_packed.a = 0;
    g_packed.b = 0;
    auto p2 = lb::run(cfg, {
        [] { inc_loop(g_packed, true, 20000); },
        [] { inc_loop(g_packed, false, 20000); },
    });
    std::printf("counters/packed (rerun)     transfers=%-6llu identical_hash=%s\n",
        (unsigned long long)p2.transfers,
        p2.trace_hash == p.trace_hash ? "yes" : "no");

    if (p.true_sharing != 0 || p.false_sharing != p.transfers || pred.transfers != 0 || r.transfers != 0 || p2.trace_hash != p.trace_hash) {
        std::fprintf(stderr, "counters demo assertion failed\n");
        std::abort();
    }

    auto sites = p.top_sites(3);
    for (const auto& s : sites) {
        std::printf("  site: %s  transfers=%llu (true=%llu, false=%llu)\n",
            s.symbol.c_str(),
            (unsigned long long)s.transfers,
            (unsigned long long)s.true_sh,
            (unsigned long long)s.false_sh);
    }
}

static void demo_spsc() {
    lb::Config base{.seed = 1, .quantum = 16, .line = 64};
    auto qs = lb::quanta({4, 16, 64, 256});
    auto sd = lb::seeds(30);

    auto sr = lb::sweep(base, sd, qs, [] {
        g_reload.reset();
        return std::vector<lb::Task>{
            [] { for (uint64_t i = 0; i < kItems; ++i) g_reload.push(i); },
            [] { for (uint64_t i = 0; i < kItems; ++i) (void)g_reload.pop(); },
        };
    });

    auto sc = lb::sweep(base, sd, qs, [] {
        g_cached.reset();
        return std::vector<lb::Task>{
            [] { for (uint64_t i = 0; i < kItems; ++i) g_cached.push(i); },
            [] { for (uint64_t i = 0; i < kItems; ++i) (void)g_cached.pop(); },
        };
    });

    std::printf("SPSC queue, transfers per item, 30 seeds per quantum (min / median / max)\n");
    for (std::size_t i = 0; i < qs.size(); ++i) {
        const auto& a = sr.by_quantum[i];
        const auto& b = sc.by_quantum[i];
        std::printf("  q<=%-3u  reload: %.3f / %.3f / %.3f   cached: %.3f / %.3f / %.3f\n",
            a.quantum,
            a.min.per_op(kItems), a.median.per_op(kItems), a.max.per_op(kItems),
            b.min.per_op(kItems), b.median.per_op(kItems), b.max.per_op(kItems));
    }
}

int main(int argc, char** argv) {
    lb::ensure_no_aslr(argc, argv);
    if (argc < 2 || std::strcmp(argv[1], "counters") == 0) {
        demo_counters();
    } else if (std::strcmp(argv[1], "spsc") == 0) {
        demo_spsc();
    } else {
        std::fprintf(stderr, "Usage: %s [counters|spsc]\n", argv[0]);
        return 2;
    }
    return 0;
}
