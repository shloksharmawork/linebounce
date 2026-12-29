#include "linebounce_internal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Reentrancy guard prevents any runtime/libc call from recursing into hooks.
static thread_local bool g_in_hook = false;

struct HookGuard {
    bool active = false;
    HookGuard() {
        if (!g_in_hook) {
            g_in_hook = true;
            active = true;
        }
    }
    ~HookGuard() {
        if (active) g_in_hook = false;
    }
};

static inline void emit(const volatile void* ptr, uint32_t size, bool write, void* pc) {
    if (!lb::internal::runtime_active_thread()) return;
    HookGuard g;
    if (!g.active) return;
    lb::internal::runtime_hook(ptr, size, write, reinterpret_cast<uintptr_t>(pc));
}

static inline void emit_range(const volatile void* ptr, std::size_t n, bool write, void* pc) {
    if (!lb::internal::runtime_active_thread() || n == 0) return;
    HookGuard g;
    if (!g.active) return;
    const volatile char* c = static_cast<const volatile char*>(ptr);
    while (n > 0) {
        uint32_t k = n < 128u ? static_cast<uint32_t>(n) : 128u;
        lb::internal::runtime_hook(c, k, write, reinterpret_cast<uintptr_t>(pc));
        c += k;
        n -= k;
    }
}

// 128-bit atomic serialization lock (avoids -latomic link dependency).
static std::atomic<int> g_atomic128_lock{0};
static inline void lock128() {
    while (g_atomic128_lock.exchange(1, std::memory_order_acquire) != 0) {}
}
static inline void unlock128() {
    g_atomic128_lock.store(0, std::memory_order_release);
}

using i128 = __int128;
using u128 = unsigned __int128;

extern "C" {

void __tsan_init() {}
void __tsan_func_entry(void*) {}
void __tsan_func_exit() {}
void __tsan_ignore_thread_begin() {}
void __tsan_ignore_thread_end() {}
void __tsan_acquire(void*) {}
void __tsan_release(void*) {}

void __tsan_read_range(void* addr, unsigned long size) {
    emit_range(addr, size, false, __builtin_return_address(0));
}
void __tsan_write_range(void* addr, unsigned long size) {
    emit_range(addr, size, true, __builtin_return_address(0));
}
void __tsan_read_range_pc(void* addr, unsigned long size, void* pc) {
    emit_range(addr, size, false, pc);
}
void __tsan_write_range_pc(void* addr, unsigned long size, void* pc) {
    emit_range(addr, size, true, pc);
}

#define LB_DEFINE_ACCESS(n)                                                              \
    void __tsan_read##n(void* p) { emit(p, n, false, __builtin_return_address(0)); }     \
    void __tsan_write##n(void* p) { emit(p, n, true, __builtin_return_address(0)); }     \
    void __tsan_unaligned_read##n(void* p) { emit(p, n, false, __builtin_return_address(0)); } \
    void __tsan_unaligned_write##n(void* p) { emit(p, n, true, __builtin_return_address(0)); } \
    void __tsan_read##n##_pc(void* p, void* pc) { emit(p, n, false, pc); }               \
    void __tsan_write##n##_pc(void* p, void* pc) { emit(p, n, true, pc); }               \
    void __tsan_volatile_read##n(void* p) { emit(p, n, false, __builtin_return_address(0)); } \
    void __tsan_volatile_write##n(void* p) { emit(p, n, true, __builtin_return_address(0)); } \
    void __tsan_unaligned_volatile_read##n(void* p) { emit(p, n, false, __builtin_return_address(0)); } \
    void __tsan_unaligned_volatile_write##n(void* p) { emit(p, n, true, __builtin_return_address(0)); }

LB_DEFINE_ACCESS(1)
LB_DEFINE_ACCESS(2)
LB_DEFINE_ACCESS(4)
LB_DEFINE_ACCESS(8)
LB_DEFINE_ACCESS(16)

void __tsan_vptr_read(void** p) { emit(p, sizeof(void*), false, __builtin_return_address(0)); }
void __tsan_vptr_update(void** p, void*) { emit(p, sizeof(void*), true, __builtin_return_address(0)); }

void* __tsan_memset(void* dst, int c, std::size_t n) {
    emit_range(dst, n, true, __builtin_return_address(0));
    return std::memset(dst, c, n);
}
void* __tsan_memcpy(void* dst, const void* src, std::size_t n) {
    void* pc = __builtin_return_address(0);
    emit_range(src, n, false, pc);
    emit_range(dst, n, true, pc);
    return std::memcpy(dst, src, n);
}
void* __tsan_memmove(void* dst, const void* src, std::size_t n) {
    void* pc = __builtin_return_address(0);
    emit_range(src, n, false, pc);
    emit_range(dst, n, true, pc);
    return std::memmove(dst, src, n);
}

void __tsan_atomic_thread_fence(int) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
void __tsan_atomic_signal_fence(int) {
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

// Atomics for 8, 16, 32, and 64 bits: real SEQ_CST operations.
#define LB_DEFINE_ATOMICS(bits, T)                                                                            \
    T __tsan_atomic##bits##_load(const volatile T* a, int) {                                                  \
        emit(a, sizeof(T), false, __builtin_return_address(0));                                               \
        return __atomic_load_n(a, __ATOMIC_SEQ_CST);                                                          \
    }                                                                                                         \
    void __tsan_atomic##bits##_store(volatile T* a, T v, int) {                                               \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        __atomic_store_n(a, v, __ATOMIC_SEQ_CST);                                                             \
    }                                                                                                         \
    T __tsan_atomic##bits##_exchange(volatile T* a, T v, int) {                                               \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_exchange_n(a, v, __ATOMIC_SEQ_CST);                                                   \
    }                                                                                                         \
    T __tsan_atomic##bits##_fetch_add(volatile T* a, T v, int) {                                              \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_fetch_add(a, v, __ATOMIC_SEQ_CST);                                                    \
    }                                                                                                         \
    T __tsan_atomic##bits##_fetch_sub(volatile T* a, T v, int) {                                              \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_fetch_sub(a, v, __ATOMIC_SEQ_CST);                                                    \
    }                                                                                                         \
    T __tsan_atomic##bits##_fetch_and(volatile T* a, T v, int) {                                              \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_fetch_and(a, v, __ATOMIC_SEQ_CST);                                                    \
    }                                                                                                         \
    T __tsan_atomic##bits##_fetch_or(volatile T* a, T v, int) {                                               \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_fetch_or(a, v, __ATOMIC_SEQ_CST);                                                     \
    }                                                                                                         \
    T __tsan_atomic##bits##_fetch_xor(volatile T* a, T v, int) {                                              \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_fetch_xor(a, v, __ATOMIC_SEQ_CST);                                                    \
    }                                                                                                         \
    T __tsan_atomic##bits##_fetch_nand(volatile T* a, T v, int) {                                             \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_fetch_nand(a, v, __ATOMIC_SEQ_CST);                                                   \
    }                                                                                                         \
    int __tsan_atomic##bits##_compare_exchange_strong(volatile T* a, T* c, T v, int, int) {                   \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_compare_exchange_n(a, c, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;       \
    }                                                                                                         \
    int __tsan_atomic##bits##_compare_exchange_weak(volatile T* a, T* c, T v, int, int) {                     \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        return __atomic_compare_exchange_n(a, c, v, true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;        \
    }                                                                                                         \
    T __tsan_atomic##bits##_compare_exchange_val(volatile T* a, T c, T v, int, int) {                         \
        emit(a, sizeof(T), true, __builtin_return_address(0));                                                \
        __atomic_compare_exchange_n(a, &c, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);                     \
        return c;                                                                                             \
    }

LB_DEFINE_ATOMICS(8,  uint8_t)
LB_DEFINE_ATOMICS(16, uint16_t)
LB_DEFINE_ATOMICS(32, uint32_t)
LB_DEFINE_ATOMICS(64, uint64_t)

// 128-bit atomics (locked SEQ_CST, zero -latomic dependency).
i128 __tsan_atomic128_load(const volatile i128* a, int) {
    emit(a, 16, false, __builtin_return_address(0));
    lock128();
    i128 v = *a;
    unlock128();
    return v;
}
void __tsan_atomic128_store(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    *a = v;
    unlock128();
}
i128 __tsan_atomic128_exchange(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    *a = v;
    unlock128();
    return old;
}
i128 __tsan_atomic128_fetch_add(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    *a = static_cast<i128>(static_cast<u128>(old) + static_cast<u128>(v));
    unlock128();
    return old;
}
i128 __tsan_atomic128_fetch_sub(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    *a = static_cast<i128>(static_cast<u128>(old) - static_cast<u128>(v));
    unlock128();
    return old;
}
i128 __tsan_atomic128_fetch_and(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    *a = old & v;
    unlock128();
    return old;
}
i128 __tsan_atomic128_fetch_or(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    *a = old | v;
    unlock128();
    return old;
}
i128 __tsan_atomic128_fetch_xor(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    *a = old ^ v;
    unlock128();
    return old;
}
i128 __tsan_atomic128_fetch_nand(volatile i128* a, i128 v, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    *a = ~(old & v);
    unlock128();
    return old;
}
int __tsan_atomic128_compare_exchange_strong(volatile i128* a, i128* c, i128 v, int, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    int ok = 0;
    if (*a == *c) { *a = v; ok = 1; } else { *c = *a; }
    unlock128();
    return ok;
}
int __tsan_atomic128_compare_exchange_weak(volatile i128* a, i128* c, i128 v, int, int) {
    return __tsan_atomic128_compare_exchange_strong(a, c, v, 0, 0);
}
i128 __tsan_atomic128_compare_exchange_val(volatile i128* a, i128 c, i128 v, int, int) {
    emit(a, 16, true, __builtin_return_address(0));
    lock128();
    i128 old = *a;
    if (old == c) { *a = v; }
    unlock128();
    return old;
}

} // extern "C"
