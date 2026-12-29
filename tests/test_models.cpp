#include "linebounce_internal.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace lb::internal;

struct Op {
    uint8_t tid;
    uint8_t write;
    uint16_t size;
    uintptr_t addr;
};

static bool compare_trace(const std::vector<Op>& ops, uint32_t line_size, uint32_t nt, bool check_inv) {
    FastModel fm;
    fm.reset(line_size, nt);
    ReferenceModel rm;
    rm.reset(line_size, nt);
    for (const auto& op : ops) {
        fm.access(op.tid, op.addr, op.size, op.write != 0, 0x1000 + op.tid);
        rm.access(op.tid, op.addr, op.size, op.write != 0);
        if (check_inv) {
            if (!fm.check_invariants() || !rm.check_invariants()) {
                fm.free_all();
                rm.finish();
                return false;
            }
        }
    }
    ModelStats fs = fm.finish();
    ModelStats rs = rm.finish();
    fm.free_all();
    if (fs.true_sharing + fs.false_sharing != fs.transfers) return false;
    return fs.accesses == rs.accesses
        && fs.cold_misses == rs.cold_misses
        && fs.first_touch_remote_dirty == rs.first_touch_remote_dirty
        && fs.upgrades == rs.upgrades
        && fs.transfers == rs.transfers
        && fs.true_sharing == rs.true_sharing
        && fs.false_sharing == rs.false_sharing;
}

// Delta-debugging shrinker for any failing trace.
static std::vector<Op> shrink(std::vector<Op> ops, uint32_t line_size, uint32_t nt) {
    std::size_t step = ops.size() / 2;
    while (step >= 1) {
        bool reduced = false;
        for (std::size_t i = 0; i + step <= ops.size(); i += step) {
            std::vector<Op> cand;
            cand.reserve(ops.size() - step);
            cand.insert(cand.end(), ops.begin(), ops.begin() + static_cast<std::ptrdiff_t>(i));
            cand.insert(cand.end(), ops.begin() + static_cast<std::ptrdiff_t>(i + step), ops.end());
            if (!cand.empty() && !compare_trace(cand, line_size, nt, true)) {
                ops = std::move(cand);
                reduced = true;
                break;
            }
        }
        if (!reduced) step /= 2;
    }
    return ops;
}

int main() {
    SplitMix64 rng(0xC0FFEE123456789ULL);
    constexpr int kTraces = 100000;
    const uint32_t sizes[] = {1, 2, 4, 8, 16, 32};

    for (int i = 0; i < kTraces; ++i) {
        uint32_t ls = (i & 1) ? 128u : 64u;
        uint32_t nt = static_cast<uint32_t>((rng.next() % 8) + 1);
        if (i % 1000 == 0) nt = 16;
        std::size_t len = static_cast<std::size_t>((rng.next() % 40) + 1);
        std::vector<Op> ops;
        ops.reserve(len);
        for (std::size_t j = 0; j < len; ++j) {
            uint8_t tid = static_cast<uint8_t>(rng.next() % nt);
            uint8_t w = static_cast<uint8_t>(rng.next() & 1);
            uint16_t sz = static_cast<uint16_t>(sizes[rng.next() % 6]);
            uintptr_t base = 0x100000ULL + ((rng.next() % 3) * ls);
            uint32_t off = static_cast<uint32_t>(rng.next() % ls);
            ops.push_back(Op{tid, w, sz, base + off});
        }
        bool check_inv = (i < 5000);
        if (!compare_trace(ops, ls, nt, check_inv)) {
            auto minimal = shrink(ops, ls, nt);
            std::fprintf(stderr, "MISMATCH on trace %d (line=%u, threads=%u, shrunk %zu -> %zu)\n",
                i, ls, nt, ops.size(), minimal.size());
            for (const auto& op : minimal) {
                std::fprintf(stderr, "  tid=%u %s addr=0x%zx size=%u\n",
                    op.tid, op.write ? "W" : "R", static_cast<std::size_t>(op.addr), op.size);
            }
            return 1;
        }
    }

    // Per-thread private lines and read-only traces must yield zero transfers.
    {
        std::vector<Op> priv;
        for (uint8_t t = 0; t < 8; ++t) {
            for (int k = 0; k < 50; ++k) {
                priv.push_back(Op{t, 1, 8, 0x200000ULL + t * 64ULL});
                priv.push_back(Op{t, 0, 8, 0x200000ULL + t * 64ULL});
            }
        }
        FastModel fm; fm.reset(64, 8);
        for (const auto& op : priv) fm.access(op.tid, op.addr, op.size, op.write != 0, 1);
        auto st = fm.finish(); fm.free_all();
        assert(st.transfers == 0 && st.true_sharing == 0 && st.false_sharing == 0);
    }
    {
        std::vector<Op> ro;
        for (int k = 0; k < 100; ++k) {
            ro.push_back(Op{static_cast<uint8_t>(k % 8), 0, 8, 0x300000ULL});
        }
        FastModel fm; fm.reset(64, 8);
        for (const auto& op : ro) fm.access(op.tid, op.addr, op.size, op.write != 0, 1);
        auto st = fm.finish(); fm.free_all();
        assert(st.transfers == 0 && st.upgrades == 0);
    }

    std::printf("PASS: %d/%d random traces matched ReferenceModel identically (64B + 128B)\n", kTraces, kTraces);
    return 0;
}
