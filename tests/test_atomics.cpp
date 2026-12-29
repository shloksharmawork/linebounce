#include "linebounce/linebounce.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <type_traits>

template <typename T>
static void check_width(const char* name) {
    alignas(64) std::atomic<T> x{0};
    T sum = 0;
    lb::run({.seed = 7, .quantum = 4, .line = 64}, {
        [&] {
            for (int i = 0; i < 50; ++i) {
                x.fetch_add(1, std::memory_order_relaxed);
                x.fetch_sub(0, std::memory_order_relaxed);
            }
        },
        [&] {
            for (int i = 0; i < 50; ++i) {
                x.fetch_add(2, std::memory_order_relaxed);
                T cur = x.load(std::memory_order_acquire);
                (void)cur;
            }
        },
    });
    assert(x.load() == static_cast<T>(150));

    // Exercise exchange, bitwise fetch ops, and CAS strong/weak.
    lb::run({.seed = 9, .quantum = 4, .line = 64}, {[&] {
        x.store(0x0f, std::memory_order_seq_cst);
        assert(x.load(std::memory_order_seq_cst) == static_cast<T>(0x0f));
        assert(x.exchange(0x05, std::memory_order_seq_cst) == static_cast<T>(0x0f));
        assert(x.fetch_or(0x0a, std::memory_order_seq_cst) == static_cast<T>(0x05));
        assert(x.fetch_and(0x0c, std::memory_order_seq_cst) == static_cast<T>(0x0f));
        assert(x.fetch_xor(0x04, std::memory_order_seq_cst) == static_cast<T>(0x0c));
        T exp = 0x08;
        assert(x.compare_exchange_strong(exp, 0x11, std::memory_order_seq_cst));
        exp = 0x00;
        assert(!x.compare_exchange_strong(exp, 0x22, std::memory_order_seq_cst));
        assert(exp == static_cast<T>(0x11));
        while (!x.compare_exchange_weak(exp, 0x33, std::memory_order_seq_cst)) {}
        sum = x.load();
    }});
    assert(sum == static_cast<T>(0x33));
    std::printf("  atomic<%s>: OK\n", name);
}

int main() {
    check_width<uint8_t>("uint8_t");
    check_width<uint16_t>("uint16_t");
    check_width<uint32_t>("uint32_t");
    check_width<uint64_t>("uint64_t");
    std::printf("PASS: all atomic widths matched expected values\n");
    return 0;
}
