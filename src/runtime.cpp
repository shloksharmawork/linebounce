#include "linebounce/linebounce.hpp"
#include "linebounce_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/personality.h>
#include <thread>
#include <unistd.h>

namespace lb {
namespace internal {

namespace {

struct SchedulerState {
    FastModel model;
    RawVec<TraceEvent> trace;
    SplitMix64 rng{42};

    std::atomic<int> token{-1};
    std::atomic<uint64_t> done_mask{0};
    std::atomic<uint64_t> progress{0};
    std::atomic<uintptr_t> last_pc{0};
    std::atomic<bool> stop_watchdog{false};

    uint32_t num_threads = 0;
    uint32_t quantum = 16;
    uint32_t line_size = 64;
    uint32_t watchdog_ms = 5000;
    uint64_t all_mask = 0;
    bool warn_unaligned = false;

    std::atomic<int> budget[kMaxThreads];
    std::atomic<bool> active{false};
};

SchedulerState g_sched;
thread_local int g_self_tid = -1;

// Deterministic bump-pointer arena (16 MiB) for line-aligned user objects.
constexpr std::size_t kArenaSize = 16 * 1024 * 1024;
alignas(128) static unsigned char g_arena[kArenaSize];
static std::atomic<std::size_t> g_arena_off{0};

static inline uint64_t fnv1a_step(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
    return h;
}

static uint64_t compute_trace_hash(const RawVec<TraceEvent>& trace) {
    uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0; i < trace.len; ++i) {
        const TraceEvent& e = trace.data[i];
        h = fnv1a_step(h, e.tid);
        h = fnv1a_step(h, e.write);
        h = fnv1a_step(h, e.size);
        h = fnv1a_step(h, static_cast<uint64_t>(e.addr));
    }
    return h;
}

static int pick_next_runnable(int exclude_tid) {
    uint64_t runnable = g_sched.all_mask & ~g_sched.done_mask.load(std::memory_order_acquire);
    if (runnable == 0) return -1;
    uint64_t pool = runnable & ~(exclude_tid >= 0 ? (1ULL << exclude_tid) : 0ULL);
    if (pool == 0) return exclude_tid;
    int count = __builtin_popcountll(pool);
    uint64_t pick = g_sched.rng.next() % static_cast<uint64_t>(count);
    uint64_t rem = pool;
    while (rem) {
        int id = __builtin_ctzll(rem);
        if (pick == 0) return id;
        --pick;
        rem &= rem - 1;
    }
    return __builtin_ctzll(pool);
}

static void draw_budget(int tid) {
    uint32_t q = g_sched.quantum > 0 ? g_sched.quantum : 1;
    int b = static_cast<int>((g_sched.rng.next() % q) + 1);
    g_sched.budget[tid].store(b, std::memory_order_relaxed);
}

} // namespace

bool runtime_active_thread() {
    return g_self_tid >= 0 && g_sched.active.load(std::memory_order_relaxed);
}

int runtime_self_tid() {
    return g_self_tid;
}

void runtime_wait_token() {
    if (g_self_tid < 0) return;
    int cur;
    while ((cur = g_sched.token.load(std::memory_order_acquire)) != g_self_tid) {
        g_sched.token.wait(cur, std::memory_order_acquire);
    }
}

void runtime_yield_token() {
    if (g_self_tid < 0) return;
    int next = pick_next_runnable(g_self_tid);
    if (next >= 0 && next != g_self_tid) {
        draw_budget(g_self_tid);
        g_sched.token.store(next, std::memory_order_release);
        g_sched.token.notify_all();
    }
}

void runtime_hook(const volatile void* ptr, uint32_t size, bool write, uintptr_t pc) {
    const int tid = g_self_tid;
    if (tid < 0 || !g_sched.active.load(std::memory_order_relaxed)) return;

    runtime_wait_token();
    int rem = g_sched.budget[tid].fetch_sub(1, std::memory_order_relaxed);
    if (rem <= 1) {
        runtime_yield_token();
        runtime_wait_token();
    }

    uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (g_sched.warn_unaligned && size >= 8 && (addr % g_sched.line_size) != 0 && g_sched.trace.len < 16) {
        std::fprintf(stderr, "linebounce warning: access at 0x%" PRIxPTR " is not %u-byte aligned\n",
            addr, g_sched.line_size);
    }

    g_sched.last_pc.store(pc, std::memory_order_relaxed);
    g_sched.progress.fetch_add(1, std::memory_order_relaxed);
    g_sched.model.access(static_cast<uint8_t>(tid), addr, size, write, pc);
    g_sched.trace.push(TraceEvent{
        static_cast<uint8_t>(tid),
        static_cast<uint8_t>(write ? 1 : 0),
        static_cast<uint16_t>(size > 65535u ? 65535u : size),
        addr,
        pc,
    });
}

} // namespace internal

// -----------------------------------------------------------------------------
// Public API
// -----------------------------------------------------------------------------

void* arena_alloc(std::size_t size, std::size_t alignment) {
    if (alignment < 1) alignment = 1;
    std::size_t cur = internal::g_arena_off.load(std::memory_order_relaxed);
    for (;;) {
        std::size_t aligned = (cur + alignment - 1) & ~(alignment - 1);
        std::size_t next = aligned + size;
        if (next > internal::kArenaSize) {
            std::fprintf(stderr, "linebounce: deterministic arena exhausted\n");
            std::abort();
        }
        if (internal::g_arena_off.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
            return internal::g_arena + aligned;
        }
    }
}

void ensure_no_aslr(int argc, char** argv) {
    if (std::getenv("LINEBOUNCE_NO_ASLR_DONE")) return;
    int cur = ::personality(0xffffffffUL);
    if (cur < 0) {
        std::fprintf(stderr, "linebounce warning: personality() failed; stack addresses may vary\n");
        return;
    }
    if ((cur & ADDR_NO_RANDOMIZE) != 0) return;
    if (::personality(static_cast<unsigned long>(cur | ADDR_NO_RANDOMIZE)) < 0) {
        std::fprintf(stderr, "linebounce warning: ADDR_NO_RANDOMIZE refused; stack addresses may vary\n");
        return;
    }
    ::setenv("LINEBOUNCE_NO_ASLR_DONE", "1", 1);
    if (argc > 0 && argv && argv[0]) {
        ::execv(argv[0], argv);
    }
    std::fprintf(stderr, "linebounce warning: execv for ADDR_NO_RANDOMIZE failed; stack addresses may vary\n");
}

std::string symbolize_address(uintptr_t addr) {
    char hexbuf[32];
    std::snprintf(hexbuf, sizeof(hexbuf), "0x%" PRIxPTR, addr);
    if (addr == 0) return hexbuf;

    Dl_info info{};
    if (!::dladdr(reinterpret_cast<void*>(addr), &info) || !info.dli_fname) {
        return hexbuf;
    }
    uintptr_t offset = addr - reinterpret_cast<uintptr_t>(info.dli_fbase);
    char cmd[1024];
    std::snprintf(cmd, sizeof(cmd),
        "(command -v llvm-symbolizer || command -v llvm-symbolizer-18) >/dev/null 2>&1 && "
        "$(command -v llvm-symbolizer || command -v llvm-symbolizer-18) -f -e '%s' 0x%" PRIxPTR " 2>/dev/null",
        info.dli_fname, offset);
    FILE* pipe = ::popen(cmd, "r");
    if (!pipe) return hexbuf;
    char fn[256]{};
    char loc[256]{};
    bool ok = std::fgets(fn, sizeof(fn), pipe) && std::fgets(loc, sizeof(loc), pipe);
    ::pclose(pipe);
    if (!ok) return hexbuf;
    auto trim = [](char* s) {
        std::size_t n = std::strlen(s);
        while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
    };
    trim(fn);
    trim(loc);
    if (std::strcmp(fn, "??") == 0 && std::strcmp(loc, "??:0") == 0) return hexbuf;
    return std::string(fn) + " (" + loc + ")";
}

Stats TraceView::replay() const {
    using namespace internal;
    const uint32_t ls = (line_size_ == 128u) ? 128u : 64u;
    const uint64_t lmask = static_cast<uint64_t>(ls) - 1ULL;

    // Resolve fresh_line destinations strictly past every observed line (and never overlapping).
    uint64_t max_line = 0;
    for (std::size_t i = 0; i < g_sched.trace.len; ++i) {
        const TraceEvent& e = g_sched.trace.data[i];
        uint64_t end_line = (e.addr + (e.size ? e.size - 1 : 0)) & ~lmask;
        if (end_line > max_line) max_line = end_line;
    }
    uintptr_t next_fresh = static_cast<uintptr_t>(max_line + ls * 4ULL);

    std::vector<Relocation> resolved = relocs_;
    for (auto& rel : resolved) {
        if (rel.is_fresh) {
            uintptr_t off = (rel.mode == RelocMode::PreserveOffset) ? (rel.from & lmask) : 0;
            rel.to = next_fresh + off;
            std::size_t span_lines = ((off + rel.len + ls - 1) / ls);
            if (span_lines == 0) span_lines = 1;
            next_fresh += (span_lines + 1) * ls;
            rel.is_fresh = false;
        }
    }

    FastModel m;
    m.reset(ls, num_threads_);
    for (std::size_t i = 0; i < g_sched.trace.len; ++i) {
        const TraceEvent& e = g_sched.trace.data[i];
        uintptr_t a = e.addr;
        for (const auto& rel : resolved) {
            if (a >= rel.from && a < rel.from + rel.len) {
                a = rel.to + (a - rel.from);
                break;
            }
        }
        m.access(e.tid, a, e.size, e.write != 0, e.pc);
    }
    ModelStats ms = m.finish();
    m.free_all();
    return Stats{
        ms.accesses, ms.cold_misses, ms.first_touch_remote_dirty,
        ms.upgrades, ms.transfers, ms.true_sharing, ms.false_sharing,
    };
}

uint64_t TraceView::hash() const {
    return internal::compute_trace_hash(internal::g_sched.trace);
}

std::size_t TraceView::size() const {
    return internal::g_sched.trace.len;
}

std::vector<SiteStat> Result::top_sites(std::size_t k) const {
    std::vector<SiteStat> out;
    const auto& sites = internal::g_sched.model.sites();
    if (!sites.slots || k == 0) return out;
    out.reserve(sites.count);
    for (std::size_t i = 0; i < sites.cap; ++i) {
        const auto& sc = sites.slots[i];
        if (sc.pc == 0 || sc.transfers == 0) continue;
        SiteStat st;
        st.addr = sc.pc;
        st.transfers = sc.transfers;
        st.true_sh = sc.true_sh;
        st.false_sh = sc.false_sh;
        out.push_back(std::move(st));
    }
    std::sort(out.begin(), out.end(), [](const SiteStat& a, const SiteStat& b) {
        return a.transfers != b.transfers ? a.transfers > b.transfers : a.addr < b.addr;
    });
    if (out.size() > k) out.resize(k);
    for (auto& st : out) st.symbol = symbolize_address(st.addr);
    return out;
}

Result run(const Config& cfg, std::initializer_list<Task> tasks) {
    return run(cfg, std::vector<Task>(tasks));
}

Result run(const Config& cfg, const std::vector<Task>& tasks) {
    using namespace internal;
    if (tasks.size() > lb::kMaxThreads) {
        std::fprintf(stderr, "linebounce: too many threads (%zu > %zu)\n", tasks.size(), lb::kMaxThreads);
        std::abort();
    }
    const uint32_t n = static_cast<uint32_t>(tasks.size());
    const uint32_t ls = (cfg.line == 128u) ? 128u : 64u;
    g_sched.model.reset(ls, n);
    g_sched.trace.clear();
    g_sched.rng = SplitMix64(cfg.seed);
    g_sched.num_threads = n;
    g_sched.quantum = cfg.quantum > 0 ? cfg.quantum : 1;
    g_sched.line_size = ls;
    g_sched.watchdog_ms = cfg.watchdog_ms;
    g_sched.warn_unaligned = cfg.warn_unaligned;
    g_sched.done_mask.store(0, std::memory_order_relaxed);
    g_sched.progress.store(0, std::memory_order_relaxed);
    g_sched.last_pc.store(0, std::memory_order_relaxed);
    g_sched.stop_watchdog.store(false, std::memory_order_relaxed);
    g_sched.all_mask = (n == 64) ? ~0ULL : (n == 0 ? 0ULL : ((1ULL << n) - 1ULL));
    for (uint32_t i = 0; i < n; ++i) {
        draw_budget(static_cast<int>(i));
    }
    g_sched.token.store(n > 0 ? 0 : -1, std::memory_order_release);
    g_sched.active.store(true, std::memory_order_release);

    std::thread watchdog;
    if (n > 0 && cfg.watchdog_ms > 0) {
        watchdog = std::thread([] {
            uint64_t last_prog = g_sched.progress.load(std::memory_order_relaxed);
            auto last_time = std::chrono::steady_clock::now();
            while (!g_sched.stop_watchdog.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                if (g_sched.stop_watchdog.load(std::memory_order_acquire)) break;
                uint64_t p = g_sched.progress.load(std::memory_order_relaxed);
                if (p != last_prog) {
                    last_prog = p;
                    last_time = std::chrono::steady_clock::now();
                } else {
                    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - last_time).count();
                    if (elapsed >= g_sched.watchdog_ms) {
                        int holder = g_sched.token.load(std::memory_order_relaxed);
                        uint64_t done = g_sched.done_mask.load(std::memory_order_relaxed);
                        uintptr_t pc = g_sched.last_pc.load(std::memory_order_relaxed);
                        std::fprintf(stderr,
                            "linebounce watchdog: no progress for %" PRId64 " ms (token=%d, done=0x%" PRIx64 ", last_pc=0x%" PRIxPTR ")\n",
                            static_cast<int64_t>(elapsed), holder, done, pc);
                        std::abort();
                    }
                }
            }
        });
    }

    std::vector<std::thread> threads;
    threads.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        threads.emplace_back([i, &tasks] {
            g_self_tid = static_cast<int>(i);
            runtime_wait_token();
            tasks[i]();
            runtime_wait_token();
            g_self_tid = -1;
            g_sched.done_mask.fetch_or(1ULL << i, std::memory_order_release);
            int next = pick_next_runnable(static_cast<int>(i));
            g_sched.token.store(next, std::memory_order_release);
            g_sched.token.notify_all();
        });
    }
    for (auto& th : threads) th.join();

    g_sched.active.store(false, std::memory_order_release);
    g_sched.stop_watchdog.store(true, std::memory_order_release);
    if (watchdog.joinable()) watchdog.join();

    ModelStats ms = g_sched.model.finish();
    Result res;
    res.accesses = ms.accesses;
    res.cold_misses = ms.cold_misses;
    res.first_touch_remote_dirty = ms.first_touch_remote_dirty;
    res.upgrades = ms.upgrades;
    res.transfers = ms.transfers;
    res.true_sharing = ms.true_sharing;
    res.false_sharing = ms.false_sharing;
    res.trace_hash = compute_trace_hash(g_sched.trace);
    res.line_size = ls;
    res.trace = TraceView(ls, n);
    return res;
}

static Stats stat_at_percentile(std::vector<Stats>& v, std::size_t idx) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end(), [](const Stats& a, const Stats& b) {
        return a.transfers < b.transfers;
    });
    return v[idx];
}

SweepResult sweep(
    const Config& base,
    const std::vector<uint64_t>& seed_list,
    const std::vector<uint32_t>& quantum_list,
    const std::function<std::vector<Task>()>& make_tasks) {
    SweepResult out;
    std::vector<Stats> all;
    for (uint32_t q : quantum_list) {
        std::vector<Stats> bucket;
        bucket.reserve(seed_list.size());
        for (uint64_t sd : seed_list) {
            Config cfg = base;
            cfg.seed = sd;
            cfg.quantum = q;
            auto r = run(cfg, make_tasks());
            Stats s{r.accesses, r.cold_misses, r.first_touch_remote_dirty,
                    r.upgrades, r.transfers, r.true_sharing, r.false_sharing};
            bucket.push_back(s);
            all.push_back(s);
        }
        SweepBucket b;
        b.quantum = q;
        b.runs = bucket.size();
        b.min = stat_at_percentile(bucket, 0);
        b.median = stat_at_percentile(bucket, bucket.size() / 2);
        b.max = stat_at_percentile(bucket, bucket.size() - 1);
        out.by_quantum.push_back(b);
    }
    if (!all.empty()) {
        out.min = stat_at_percentile(all, 0);
        out.median = stat_at_percentile(all, all.size() / 2);
        out.max = stat_at_percentile(all, all.size() - 1);
    }
    return out;
}

} // namespace lb

// Linker --wrap interposition for pthread mutex & unsupported condvar waits.
extern "C" {
int __real_pthread_mutex_lock(pthread_mutex_t* mutex);
int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
    if (!lb::internal::runtime_active_thread()) {
        return __real_pthread_mutex_lock(mutex);
    }
    for (;;) {
        lb::internal::runtime_wait_token();
        int rc = ::pthread_mutex_trylock(mutex);
        if (rc == 0) return 0;
        if (rc != EBUSY) return rc;
        lb::internal::runtime_yield_token();
    }
}

int __real_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex);
int __wrap_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
    if (lb::internal::runtime_active_thread()) {
        std::fprintf(stderr,
            "linebounce error: condition variables (pthread_cond_wait) are not supported under single-token scheduling\n");
        std::abort();
    }
    return __real_pthread_cond_wait(cond, mutex);
}

int __real_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* abstime);
int __wrap_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* abstime) {
    if (lb::internal::runtime_active_thread()) {
        std::fprintf(stderr,
            "linebounce error: condition variables (pthread_cond_timedwait) are not supported under single-token scheduling\n");
        std::abort();
    }
    return __real_pthread_cond_timedwait(cond, mutex, abstime);
}
}
