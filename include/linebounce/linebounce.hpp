#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

namespace lb {

constexpr std::size_t kMaxThreads = 64;

enum class RelocMode : uint8_t {
    PreserveOffset = 0,
    LineAligned    = 1,
};

struct FreshLineTag {
    RelocMode mode = RelocMode::PreserveOffset;
};

inline constexpr FreshLineTag fresh_line{RelocMode::PreserveOffset};
inline constexpr FreshLineTag fresh_aligned_line{RelocMode::LineAligned};

struct Config {
    uint64_t seed          = 42;
    uint32_t quantum       = 16;   // drawn uniformly from [1, quantum]
    uint32_t line          = 64;   // 64 or 128 bytes
    uint32_t watchdog_ms   = 5000; // abort after N ms without progress
    bool     warn_unaligned = false;
};

struct SiteStat {
    uintptr_t   addr      = 0;
    uint64_t    transfers = 0;
    uint64_t    true_sh   = 0;
    uint64_t    false_sh  = 0;
    std::string symbol;
};

struct Stats {
    uint64_t accesses                 = 0;
    uint64_t cold_misses              = 0;
    uint64_t first_touch_remote_dirty = 0;
    uint64_t upgrades                 = 0;
    uint64_t transfers                = 0;
    uint64_t true_sharing             = 0;
    uint64_t false_sharing            = 0;

    double per_op(uint64_t ops) const {
        return ops == 0 ? 0.0 : static_cast<double>(transfers) / static_cast<double>(ops);
    }
};

struct Relocation {
    uintptr_t from = 0;
    std::size_t len = 0;
    uintptr_t to = 0;
    bool      is_fresh = false;
    RelocMode mode = RelocMode::PreserveOffset;
};

// Non-owning view over the trace captured by the most recent lb::run() call.
// Calling lb::run() again invalidates previously returned TraceView handles.
class TraceView {
public:
    TraceView() = default;
    TraceView(uint32_t line_size, uint32_t num_threads, std::vector<Relocation> relocs = {})
        : line_size_(line_size), num_threads_(num_threads), relocs_(std::move(relocs)) {}

    TraceView relocate(const void* addr, std::size_t len, uintptr_t dest) const {
        auto copy = relocs_;
        copy.push_back(Relocation{reinterpret_cast<uintptr_t>(addr), len, dest, false, RelocMode::PreserveOffset});
        return TraceView(line_size_, num_threads_, std::move(copy));
    }

    TraceView relocate(const void* addr, std::size_t len, FreshLineTag tag) const {
        auto copy = relocs_;
        copy.push_back(Relocation{reinterpret_cast<uintptr_t>(addr), len, 0, true, tag.mode});
        return TraceView(line_size_, num_threads_, std::move(copy));
    }

    Stats replay() const;

    uint64_t hash() const;
    std::size_t size() const;

private:
    uint32_t line_size_ = 64;
    uint32_t num_threads_ = 0;
    std::vector<Relocation> relocs_;
};

struct Result {
    uint64_t accesses                 = 0;
    uint64_t cold_misses              = 0;
    uint64_t first_touch_remote_dirty = 0;
    uint64_t upgrades                 = 0;
    uint64_t transfers                = 0;
    uint64_t true_sharing             = 0;
    uint64_t false_sharing            = 0;
    uint64_t trace_hash               = 0;
    uint32_t line_size                = 64;
    TraceView trace;

    double per_op(uint64_t ops) const {
        return ops == 0 ? 0.0 : static_cast<double>(transfers) / static_cast<double>(ops);
    }

    std::vector<SiteStat> top_sites(std::size_t k) const;
};

struct SweepBucket {
    uint32_t quantum = 0;
    std::size_t runs = 0;
    Stats min{};
    Stats median{};
    Stats max{};
};

struct SweepResult {
    Stats min{};
    Stats median{};
    Stats max{};
    std::vector<SweepBucket> by_quantum;
};

using Task = std::function<void()>;

// Execute threads under the deterministic single-token scheduler.
Result run(const Config& cfg, std::initializer_list<Task> tasks);
Result run(const Config& cfg, const std::vector<Task>& tasks);

// Sweep across seeds and scheduler quanta; always reports min, median, max.
inline std::vector<uint64_t> seeds(uint64_t count, uint64_t start = 1) {
    std::vector<uint64_t> out;
    out.reserve(static_cast<std::size_t>(count));
    for (uint64_t i = 0; i < count; ++i) out.push_back(start + i);
    return out;
}

inline std::vector<uint32_t> quanta(std::initializer_list<uint32_t> qs) {
    return std::vector<uint32_t>(qs);
}

SweepResult sweep(
    const Config& base,
    const std::vector<uint64_t>& seed_list,
    const std::vector<uint32_t>& quantum_list,
    const std::function<std::vector<Task>()>& make_tasks);

// Disable ASLR on Linux by re-exec'ing once with ADDR_NO_RANDOMIZE.
void ensure_no_aslr(int argc, char** argv);

// Symbolize a return address using llvm-symbolizer if available, else raw hex.
std::string symbolize_address(uintptr_t addr);

// Deterministic arena allocator helper (optional for user objects).
void* arena_alloc(std::size_t size, std::size_t alignment = 64);

} // namespace lb

#define LB_EXPECT_LE(actual, budget)                                                          \
    do {                                                                                      \
        auto _lb_actual = (actual);                                                           \
        auto _lb_budget = (budget);                                                           \
        if (!(_lb_actual <= _lb_budget)) {                                                    \
            std::fprintf(stderr,                                                              \
                "LB_EXPECT_LE failed at %s:%d: %.6f > %.6f\n",                                \
                __FILE__, __LINE__,                                                           \
                static_cast<double>(_lb_actual), static_cast<double>(_lb_budget));            \
            std::abort();                                                                     \
        }                                                                                     \
    } while (0)
