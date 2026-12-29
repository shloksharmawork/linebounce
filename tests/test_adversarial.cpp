#include "linebounce/linebounce.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <vector>

alignas(128) static std::atomic<uint64_t> g_same{0};

struct alignas(128) Pair64 {
    std::atomic<uint64_t> a{0};
    char gap[56]; // b sits at offset 64: false sharing on 128B line, clean on 64B line
    std::atomic<uint64_t> b{0};
};
alignas(128) static Pair64 g_pair64;

alignas(128) static unsigned char g_straddle[128];
static std::mutex g_mu;
static uint64_t g_protected = 0;

alignas(128) static std::atomic<uint64_t> g_eight[8];
alignas(128) static std::atomic<uint64_t> g_flag{0};

int main(int argc, char** argv) {
    lb::ensure_no_aslr(argc, argv);

    // 1. Same-byte true sharing.
    g_same = 0;
    auto t1 = lb::run({.seed = 1, .quantum = 4, .line = 64}, {
        [] { for (int i = 0; i < 200; ++i) g_same.fetch_add(1); },
        [] { for (int i = 0; i < 200; ++i) g_same.fetch_add(1); },
    });
    assert(t1.transfers > 0 && t1.true_sharing == t1.transfers && t1.false_sharing == 0);
    std::printf("  same-byte true sharing: transfers=%llu true=%llu false=%llu\n",
        (unsigned long long)t1.transfers, (unsigned long long)t1.true_sharing, (unsigned long long)t1.false_sharing);

    // 2. Identity relocation changes nothing.
    auto id_replay = t1.trace.replay();
    assert(id_replay.transfers == t1.transfers);
    assert(id_replay.true_sharing == t1.true_sharing);
    assert(id_replay.false_sharing == t1.false_sharing);
    std::printf("  identity relocation: OK (%llu == %llu)\n",
        (unsigned long long)id_replay.transfers, (unsigned long long)t1.transfers);

    // 3. 64-byte vs 128-byte line size.
    auto r64 = lb::run({.seed = 5, .quantum = 4, .line = 64}, {
        [] { for (int i = 0; i < 200; ++i) g_pair64.a.fetch_add(1); },
        [] { for (int i = 0; i < 200; ++i) g_pair64.b.fetch_add(1); },
    });
    auto r128 = lb::run({.seed = 5, .quantum = 4, .line = 128}, {
        [] { for (int i = 0; i < 200; ++i) g_pair64.a.fetch_add(1); },
        [] { for (int i = 0; i < 200; ++i) g_pair64.b.fetch_add(1); },
    });
    assert(r64.transfers == 0);
    assert(r128.transfers > 0 && r128.false_sharing == r128.transfers);
    std::printf("  64B vs 128B line: line64=%llu line128=%llu (false=%llu)\n",
        (unsigned long long)r64.transfers, (unsigned long long)r128.transfers, (unsigned long long)r128.false_sharing);

    // 4. Straddling access across offset 60..67 (counts on both lines).
    auto rs = lb::run({.seed = 3, .quantum = 1, .line = 64}, {
        [] { for (int i = 0; i < 50; ++i) { auto* p = reinterpret_cast<volatile uint64_t*>(g_straddle + 60); *p = i; } },
        [] { for (int i = 0; i < 50; ++i) { auto* p = reinterpret_cast<volatile uint64_t*>(g_straddle + 60); (void)*p; } },
    });
    assert(rs.transfers > 0 && rs.true_sharing == rs.transfers);
    std::printf("  straddling access: transfers=%llu true=%llu\n",
        (unsigned long long)rs.transfers, (unsigned long long)rs.true_sharing);

    // 5. std::mutex contention (must pass through --wrap=pthread_mutex_lock without deadlocking).
    g_protected = 0;
    auto rm = lb::run({.seed = 11, .quantum = 4, .line = 64}, {
        [] { for (int i = 0; i < 100; ++i) { std::lock_guard<std::mutex> lk(g_mu); ++g_protected; } },
        [] { for (int i = 0; i < 100; ++i) { std::lock_guard<std::mutex> lk(g_mu); ++g_protected; } },
    });
    assert(g_protected == 200);
    std::printf("  std::mutex contention: protected=%llu transfers=%llu\n",
        (unsigned long long)g_protected, (unsigned long long)rm.transfers);

    // 6. 8-thread contention on shared packed line.
    for (int i = 0; i < 8; ++i) g_eight[i] = 0;
    std::vector<lb::Task> tasks;
    for (int t = 0; t < 8; ++t) {
        tasks.push_back([t] {
            for (int i = 0; i < 100; ++i) g_eight[t].fetch_add(1, std::memory_order_relaxed);
        });
    }
    auto r8 = lb::run({.seed = 21, .quantum = 4, .line = 64}, tasks);
    assert(r8.transfers > 0 && r8.false_sharing == r8.transfers && r8.true_sharing == 0);
    for (int i = 0; i < 8; ++i) assert(g_eight[i].load() == 100);
    std::printf("  8 threads false sharing: transfers=%llu false=%llu\n",
        (unsigned long long)r8.transfers, (unsigned long long)r8.false_sharing);

    // 7. Spin loop must terminate under single-token scheduler.
    g_flag = 0;
    lb::run({.seed = 17, .quantum = 4, .line = 64}, {
        [] { while (g_flag.load(std::memory_order_acquire) == 0) {} },
        [] { g_flag.store(1, std::memory_order_release); },
    });
    assert(g_flag.load() == 1);
    std::printf("  spin loop termination: OK\n");

    std::printf("PASS: all adversarial fixtures passed\n");
    return 0;
}
