#include "linebounce_internal.hpp"

#include <cstdlib>
#include <cstring>

namespace lb::internal {

static inline uint32_t shift_for(uint32_t line_size) {
    return line_size == 128u ? 7u : 6u;
}

void FastModel::reset(uint32_t line_size, uint32_t num_threads) {
    line_size_ = (line_size == 128u) ? 128u : 64u;
    shift_ = shift_for(line_size_);
    num_threads_ = num_threads > kMaxThreads ? static_cast<uint32_t>(kMaxThreads) : num_threads;
    lines_.reset();
    sites_.reset();
    std::memset(&stats_, 0, sizeof(stats_));
}

void FastModel::free_all() {
    lines_.free_all();
    sites_.free_all();
}

void FastModel::close_window(LineState& l, uint8_t t) {
    uint64_t bit = 1ULL << t;
    if (!(l.open_mask & bit)) return;
    bool is_true = (l.truly_mask & bit) != 0;
    if (is_true) ++stats_.true_sharing;
    else ++stats_.false_sharing;
    uintptr_t pc = l.miss_pc[t];
    SiteCounter& sc = sites_.get(pc);
    ++sc.transfers;
    if (is_true) ++sc.true_sh;
    else ++sc.false_sh;
    l.open_mask &= ~bit;
    l.truly_mask &= ~bit;
}

void FastModel::touch_line(uint8_t tid, uint64_t line_key, Mask128 mask, bool write, uintptr_t pc) {
    LineState& l = lines_.get_or_insert(line_key);
    const uint64_t me = 1ULL << tid;
    const bool has_me = (l.has & me) != 0;
    const bool lost_me = (l.lost & me) != 0;

    if (!has_me && !lost_me) {
        ++stats_.cold_misses;
        if (l.dirty_mask & ~me) ++stats_.first_touch_remote_dirty;
    } else if (!has_me && lost_me) {
        ++stats_.transfers;
        l.open_mask |= me;
        l.truly_mask &= ~me;
        l.miss_pc[tid] = pc;
    }

    if ((l.open_mask & me) && l.foreign[tid].intersects(mask)) {
        l.truly_mask |= me;
    }

    l.has |= me;
    l.lost &= ~me;

    if (write) {
        uint64_t others = l.has & ~me;
        if (others != 0 && l.owner != static_cast<int8_t>(tid)) {
            ++stats_.upgrades;
        }
        // Invalidate every other holder currently holding this line.
        uint64_t rem = others;
        while (rem) {
            int o = __builtin_ctzll(rem);
            uint64_t obit = 1ULL << o;
            close_window(l, static_cast<uint8_t>(o));
            l.has &= ~obit;
            l.lost |= obit;
            l.foreign[o].clear();
            rem &= rem - 1;
        }
        // Record bytes written by tid as foreign for all other threads.
        uint64_t n = num_threads_ < kMaxThreads ? num_threads_ : static_cast<uint32_t>(kMaxThreads);
        for (uint64_t o = 0; o < n; ++o) {
            if (o != tid) l.foreign[o].union_with(mask);
        }
        l.dirty_mask |= me;
        l.owner = static_cast<int8_t>(tid);
    } else {
        if (l.owner != static_cast<int8_t>(tid)) {
            l.owner = -1;
        }
    }
}

void FastModel::access(uint8_t tid, uintptr_t addr, uint32_t size, bool write, uintptr_t pc) {
    if (tid >= kMaxThreads || size == 0) return;
    ++stats_.accesses;
    const uint64_t line_mask = static_cast<uint64_t>(line_size_) - 1ULL;
    while (size > 0) {
        uint32_t off = static_cast<uint32_t>(addr & line_mask);
        uint32_t avail = line_size_ - off;
        uint32_t k = size < avail ? size : avail;
        Mask128 m = Mask128::range(off, k);
        touch_line(tid, static_cast<uint64_t>(addr >> shift_), m, write, pc);
        addr += k;
        size -= k;
    }
}

ModelStats FastModel::finish() {
    if (lines_.slots) {
        for (std::size_t i = 0; i < lines_.cap; ++i) {
            if (!lines_.slots[i].occupied) continue;
            uint64_t open = lines_.slots[i].open_mask;
            while (open) {
                int t = __builtin_ctzll(open);
                close_window(lines_.slots[i], static_cast<uint8_t>(t));
                open &= open - 1;
            }
        }
    }
    return stats_;
}

bool FastModel::check_invariants() const {
    if (!lines_.slots) return true;
    for (std::size_t i = 0; i < lines_.cap; ++i) {
        const LineState& l = lines_.slots[i];
        if (!l.occupied) continue;
        // Exclusive owner must hold the line exclusively.
        if (l.owner >= 0) {
            uint64_t bit = 1ULL << l.owner;
            if ((l.has & bit) == 0) return false;
            if ((l.has & ~bit) != 0) return false;
        }
        // A thread cannot simultaneously hold and have lost a line.
        if ((l.has & l.lost) != 0) return false;
        // Open classification window implies the thread currently holds the line.
        if ((l.open_mask & ~l.has) != 0) return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// ReferenceModel: deliberately simple per-byte simulator for differential tests.
// -----------------------------------------------------------------------------

void ReferenceModel::reset(uint32_t line_size, uint32_t num_threads) {
    for (std::size_t i = 0; i < vals_.len; ++i) std::free(vals_.data[i]);
    keys_.clear();
    vals_.clear();
    line_size_ = (line_size == 128u) ? 128u : 64u;
    num_threads_ = num_threads > kMaxThreads ? static_cast<uint32_t>(kMaxThreads) : num_threads;
    std::memset(&stats_, 0, sizeof(stats_));
}

void ReferenceModel::close_window(ByteLine& l, uint8_t t) {
    if (!l.open[t]) return;
    if (l.truly[t]) ++stats_.true_sharing;
    else ++stats_.false_sharing;
    l.open[t] = false;
    l.truly[t] = false;
}

void ReferenceModel::touch_line(uint8_t tid, uint64_t line_key, uint32_t off, uint32_t len, bool write) {
    ByteLine* lp = nullptr;
    for (std::size_t i = 0; i < keys_.len; ++i) {
        if (keys_.data[i] == line_key) { lp = vals_.data[i]; break; }
    }
    if (!lp) {
        lp = static_cast<ByteLine*>(std::calloc(1, sizeof(ByteLine)));
        if (!lp) std::abort();
        lp->owner = -1;
        keys_.push(line_key);
        vals_.push(lp);
    }
    ByteLine& l = *lp;
    if (!l.has[tid] && !l.lost[tid]) {
        ++stats_.cold_misses;
        if (l.dirty) ++stats_.first_touch_remote_dirty;
    } else if (!l.has[tid] && l.lost[tid]) {
        ++stats_.transfers;
        l.open[tid] = true;
        l.truly[tid] = false;
    }

    if (l.open[tid]) {
        for (uint32_t b = off; b < off + len; ++b) {
            if (l.foreign[tid][b]) { l.truly[tid] = true; break; }
        }
    }

    l.has[tid] = true;
    l.lost[tid] = false;

    if (write) {
        bool had_other = false;
        for (uint32_t o = 0; o < num_threads_; ++o) {
            if (o != tid && l.has[o]) { had_other = true; break; }
        }
        if (had_other && l.owner != static_cast<int>(tid)) {
            ++stats_.upgrades;
        }
        for (uint32_t o = 0; o < num_threads_; ++o) {
            if (o == tid) continue;
            if (l.has[o]) {
                close_window(l, static_cast<uint8_t>(o));
                l.has[o] = false;
                l.lost[o] = true;
                std::memset(l.foreign[o], 0, sizeof(l.foreign[o]));
            }
            for (uint32_t b = off; b < off + len; ++b) {
                l.foreign[o][b] = true;
            }
        }
        l.dirty = true;
        l.owner = static_cast<int>(tid);
    } else {
        if (l.owner != static_cast<int>(tid)) {
            l.owner = -1;
        }
    }
}

void ReferenceModel::access(uint8_t tid, uintptr_t addr, uint32_t size, bool write) {
    if (tid >= kMaxThreads || size == 0) return;
    ++stats_.accesses;
    const uint32_t shift = shift_for(line_size_);
    const uint64_t line_mask = static_cast<uint64_t>(line_size_) - 1ULL;
    while (size > 0) {
        uint32_t off = static_cast<uint32_t>(addr & line_mask);
        uint32_t avail = line_size_ - off;
        uint32_t k = size < avail ? size : avail;
        touch_line(tid, static_cast<uint64_t>(addr >> shift), off, k, write);
        addr += k;
        size -= k;
    }
}

ModelStats ReferenceModel::finish() {
    for (std::size_t i = 0; i < vals_.len; ++i) {
        for (uint32_t t = 0; t < num_threads_; ++t) {
            close_window(*vals_.data[i], static_cast<uint8_t>(t));
        }
        std::free(vals_.data[i]);
    }
    keys_.free_all();
    vals_.free_all();
    return stats_;
}

bool ReferenceModel::check_invariants() const {
    for (std::size_t i = 0; i < vals_.len; ++i) {
        const ByteLine& l = *vals_.data[i];
        if (l.owner >= 0) {
            if (!l.has[l.owner]) return false;
            for (uint32_t t = 0; t < num_threads_; ++t) {
                if (static_cast<int>(t) != l.owner && l.has[t]) return false;
            }
        }
        for (uint32_t t = 0; t < num_threads_; ++t) {
            if (l.has[t] && l.lost[t]) return false;
            if (l.open[t] && !l.has[t]) return false;
        }
    }
    return true;
}

} // namespace lb::internal
