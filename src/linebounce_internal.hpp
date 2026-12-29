#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace lb::internal {

constexpr std::size_t kMaxThreads = 64;

// SplitMix64 PRNG (deterministic, zero STL distribution drift).
struct SplitMix64 {
    uint64_t state = 0;
    explicit SplitMix64(uint64_t seed = 0) : state(seed) {}
    uint64_t next() {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
};

// 128-bit byte mask (covers both 64-byte and 128-byte cache lines).
struct Mask128 {
    uint64_t lo = 0;
    uint64_t hi = 0;

    bool any() const { return (lo | hi) != 0; }
    bool intersects(const Mask128& other) const { return ((lo & other.lo) | (hi & other.hi)) != 0; }
    void union_with(const Mask128& other) { lo |= other.lo; hi |= other.hi; }
    void clear() { lo = 0; hi = 0; }

    static Mask128 range(uint32_t off, uint32_t len) {
        Mask128 m;
        if (len == 0) return m;
        if (off < 64) {
            uint32_t k = len < (64u - off) ? len : (64u - off);
            uint64_t bits = (k == 64u) ? ~0ULL : ((1ULL << k) - 1ULL);
            m.lo = bits << off;
            len -= k;
            off = 0;
        } else {
            off -= 64u;
        }
        if (len > 0) {
            uint32_t k = len < (64u - off) ? len : (64u - off);
            uint64_t bits = (k == 64u) ? ~0ULL : ((1ULL << k) - 1ULL);
            m.hi = bits << off;
        }
        return m;
    }
};

// Runtime-only flat dynamic array (malloc/realloc) to avoid sharing STL
// template instantiations with instrumented user translation units.
template <typename T>
struct RawVec {
    T* data = nullptr;
    std::size_t len = 0;
    std::size_t cap = 0;

    void clear() { len = 0; }
    void free_all() {
        std::free(data);
        data = nullptr;
        len = 0;
        cap = 0;
    }
    void push(const T& v) {
        if (len == cap) {
            std::size_t ncap = cap ? cap * 2 : 1024;
            T* nd = static_cast<T*>(std::realloc(data, ncap * sizeof(T)));
            if (!nd) std::abort();
            data = nd;
            cap = ncap;
        }
        data[len++] = v;
    }
};

struct TraceEvent {
    uint8_t   tid;
    uint8_t   write;
    uint16_t  size;
    uintptr_t addr;
    uintptr_t pc;
};

struct SiteCounter {
    uintptr_t pc = 0;
    uint64_t  transfers = 0;
    uint64_t  true_sh = 0;
    uint64_t  false_sh = 0;
};

struct ModelStats {
    uint64_t accesses                 = 0;
    uint64_t cold_misses              = 0;
    uint64_t first_touch_remote_dirty = 0;
    uint64_t upgrades                 = 0;
    uint64_t transfers                = 0;
    uint64_t true_sharing             = 0;
    uint64_t false_sharing            = 0;
};

struct LineState {
    uint64_t key = 0;       // line_addr = addr >> shift
    uint8_t  occupied = 0;
    uint64_t has = 0;
    uint64_t lost = 0;
    uint64_t open_mask = 0;
    uint64_t truly_mask = 0;
    uint64_t dirty_mask = 0; // non-zero if any thread has written to this line
    int8_t   owner = -1;
    Mask128  foreign[kMaxThreads];
    uintptr_t miss_pc[kMaxThreads];
};

// Runtime-only open-addressing hash map for LineState.
struct LineMap {
    LineState* slots = nullptr;
    std::size_t cap = 0;
    std::size_t count = 0;

    void reset() {
        if (slots && cap) {
            std::memset(slots, 0, cap * sizeof(LineState));
        }
        count = 0;
    }

    void free_all() {
        std::free(slots);
        slots = nullptr;
        cap = 0;
        count = 0;
    }

    static std::size_t mix(uint64_t k) {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdULL;
        k ^= k >> 33;
        k *= 0xc4ceb9fe1a85ec53ULL;
        k ^= k >> 33;
        return static_cast<std::size_t>(k);
    }

    void grow() {
        std::size_t ncap = cap ? cap * 2 : 256;
        LineState* nslots = static_cast<LineState*>(std::calloc(ncap, sizeof(LineState)));
        if (!nslots) std::abort();
        for (std::size_t i = 0; i < cap; ++i) {
            if (!slots[i].occupied) continue;
            std::size_t idx = mix(slots[i].key) & (ncap - 1);
            while (nslots[idx].occupied) idx = (idx + 1) & (ncap - 1);
            nslots[idx] = slots[i];
        }
        std::free(slots);
        slots = nslots;
        cap = ncap;
    }

    LineState& get_or_insert(uint64_t key) {
        if (!slots || (count + 1) * 10 >= cap * 7) grow();
        std::size_t idx = mix(key) & (cap - 1);
        while (slots[idx].occupied) {
            if (slots[idx].key == key) return slots[idx];
            idx = (idx + 1) & (cap - 1);
        }
        LineState& st = slots[idx];
        std::memset(&st, 0, sizeof(LineState));
        st.key = key;
        st.occupied = 1;
        st.owner = -1;
        ++count;
        return st;
    }
};

struct SiteMap {
    SiteCounter* slots = nullptr;
    std::size_t cap = 0;
    std::size_t count = 0;

    void reset() {
        if (slots && cap) std::memset(slots, 0, cap * sizeof(SiteCounter));
        count = 0;
    }
    void free_all() {
        std::free(slots);
        slots = nullptr;
        cap = 0;
        count = 0;
    }
    void grow() {
        std::size_t ncap = cap ? cap * 2 : 128;
        SiteCounter* nslots = static_cast<SiteCounter*>(std::calloc(ncap, sizeof(SiteCounter)));
        if (!nslots) std::abort();
        for (std::size_t i = 0; i < cap; ++i) {
            if (slots[i].pc == 0) continue;
            std::size_t idx = LineMap::mix(slots[i].pc) & (ncap - 1);
            while (nslots[idx].pc != 0) idx = (idx + 1) & (ncap - 1);
            nslots[idx] = slots[i];
        }
        std::free(slots);
        slots = nslots;
        cap = ncap;
    }
    SiteCounter& get(uintptr_t pc) {
        if (pc == 0) pc = 1;
        if (!slots || (count + 1) * 10 >= cap * 7) grow();
        std::size_t idx = LineMap::mix(pc) & (cap - 1);
        while (slots[idx].pc != 0) {
            if (slots[idx].pc == pc) return slots[idx];
            idx = (idx + 1) & (cap - 1);
        }
        slots[idx].pc = pc;
        ++count;
        return slots[idx];
    }
};

class FastModel {
public:
    void reset(uint32_t line_size, uint32_t num_threads);
    void free_all();
    void access(uint8_t tid, uintptr_t addr, uint32_t size, bool write, uintptr_t pc);
    ModelStats finish();

    // Check line-level coherence invariant: at most one writer OR multiple readers.
    bool check_invariants() const;

    const ModelStats& stats() const { return stats_; }
    const SiteMap& sites() const { return sites_; }

private:
    void close_window(LineState& l, uint8_t t);
    void touch_line(uint8_t tid, uint64_t line_key, Mask128 mask, bool write, uintptr_t pc);

    uint32_t line_size_ = 64;
    uint32_t shift_ = 6;
    uint32_t num_threads_ = 0;
    LineMap lines_;
    SiteMap sites_;
    ModelStats stats_;
};

// Deliberately naive per-byte reference simulator for differential testing.
class ReferenceModel {
public:
    void reset(uint32_t line_size, uint32_t num_threads);
    void access(uint8_t tid, uintptr_t addr, uint32_t size, bool write);
    ModelStats finish();
    bool check_invariants() const;

private:
    struct ByteLine {
        bool has[kMaxThreads]{};
        bool lost[kMaxThreads]{};
        bool open[kMaxThreads]{};
        bool truly[kMaxThreads]{};
        bool foreign[kMaxThreads][128]{};
        bool dirty = false;
        int  owner = -1;
    };

    void close_window(ByteLine& l, uint8_t t);
    void touch_line(uint8_t tid, uint64_t line_key, uint32_t off, uint32_t len, bool write);

    uint32_t line_size_ = 64;
    uint32_t num_threads_ = 0;
    RawVec<uint64_t> keys_;
    RawVec<ByteLine*> vals_;
    ModelStats stats_;
};

// Called by tsan_shim.cpp (runtime-only, uninstrumented).
void runtime_hook(const volatile void* ptr, uint32_t size, bool write, uintptr_t pc);
void runtime_wait_token();
void runtime_yield_token();
bool runtime_active_thread();
int  runtime_self_tid();

} // namespace lb::internal
