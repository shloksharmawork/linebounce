// Torture file exercising all compiler-emitted __tsan_* hooks.
// CI checks `nm -u torture_symbols | grep __tsan_` yields zero unresolved symbols.
#include "linebounce/linebounce.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>

struct Base {
    virtual ~Base() = default;
    virtual int val() const { return 1; }
};
struct Derived : Base {
    int x = 0;
    int val() const override { return x; }
};

#pragma pack(push, 1)
struct Unaligned {
    uint8_t pad;
    uint16_t u16;
    uint32_t u32;
    uint64_t u64;
    __uint128_t u128;
};
#pragma pack(pop)

template <typename T>
static void exercise_atomic(std::atomic<T>& a) {
    a.store(1, std::memory_order_release);
    T v = a.load(std::memory_order_acquire);
    v = a.exchange(2, std::memory_order_acq_rel);
    v = a.fetch_add(1, std::memory_order_relaxed);
    v = a.fetch_sub(1, std::memory_order_relaxed);
    v = a.fetch_and(0xff, std::memory_order_relaxed);
    v = a.fetch_or(0x01, std::memory_order_relaxed);
    v = a.fetch_xor(0x02, std::memory_order_relaxed);
    T expected = v;
    a.compare_exchange_strong(expected, 3, std::memory_order_seq_cst);
    a.compare_exchange_weak(expected, 4, std::memory_order_seq_cst);
    (void)expected;
}

int main() {
    lb::run({.seed = 1, .quantum = 4, .line = 64}, {[] {
        volatile uint8_t b1 = 1; b1 = b1 + 1;
        volatile uint16_t b2 = 2; b2 = b2 + 1;
        volatile uint32_t b4 = 4; b4 = b4 + 1;
        volatile uint64_t b8 = 8; b8 = b8 + 1;
        __uint128_t b16 = 16; b16 += 1; (void)b16;

        Unaligned u{};
        u.u16 = 1; u.u32 = 2; u.u64 = 3; u.u128 = 4;
        (void)u.u16; (void)u.u32; (void)u.u64; (void)u.u128;

        char buf1[128], buf2[128];
        std::memset(buf1, 0xaa, sizeof(buf1));
        std::memcpy(buf2, buf1, sizeof(buf1));
        std::memmove(buf2 + 8, buf2, 64);

        Derived d;
        Base* bp = &d;
        (void)bp->val();

        std::atomic<uint8_t> a8{0}; exercise_atomic(a8);
        std::atomic<uint16_t> a16{0}; exercise_atomic(a16);
        std::atomic<uint32_t> a32{0}; exercise_atomic(a32);
        std::atomic<uint64_t> a64{0}; exercise_atomic(a64);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }});
    return 0;
}
