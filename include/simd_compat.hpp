// simd_compat.hpp — one place that decides where the vector instructions come from.
//
// The structures are written against the x86 AVX2 intrinsics (_mm256_*), and a
// few use BMI2 (PEXT) and LZCNT. That is the native code path on every x86 machine
// in this study (Intel Arrow Lake, Tiger Lake and Haswell; AMD Zen), and on those
// machines this header simply includes <immintrin.h>: nothing changes.
//
// Anywhere else — ARM (Raspberry Pi 4 and 5, GitHub's ARM runners), or an x86 build
// without AVX2 — the same intrinsics are supplied by SIMDe ("SIMD Everywhere",
// https://github.com/simd-everywhere/simde, MIT licence), which implements each
// _mm256_* call with the machine's own vector instructions (NEON on ARM) or, failing
// that, plain C. The algorithms are therefore IDENTICAL on every machine; only the
// instructions underneath differ. Results from a SIMDe build must be reported as
// such: a hand-written NEON version could be faster.
//
// Install SIMDe on Debian, Ubuntu or Raspberry Pi OS with
//     sudo apt install libsimde-dev
// (on Arch: the `simde` package). It is header-only.
//
// FT_SIMD256 is 1 whenever 256-bit intrinsics are available by either route.
// FT_NATIVE_AVX2 is 1 only for the native x86 route; the benchmarks print it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if defined(__AVX2__)
#  include <immintrin.h>
#  define FT_NATIVE_AVX2 1
#else
#  define SIMDE_ENABLE_NATIVE_ALIASES
#  include <simde/x86/avx2.h>
#  define FT_NATIVE_AVX2 0
#endif
#define FT_SIMD256 1

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#  include <mm_malloc.h>        // _mm_malloc / _mm_free
#  define FT_ARCH_X86 1
#else
#  define FT_ARCH_X86 0
// _mm_malloc / _mm_free are x86 compiler extensions; give them their meaning here.
inline void* _mm_malloc(std::size_t size, std::size_t align) {
    void* p = nullptr;
    if (align < sizeof(void*)) align = sizeof(void*);
    if (posix_memalign(&p, align, size ? size : align) != 0) return nullptr;
    return p;
}
inline void _mm_free(void* p) { std::free(p); }

// BMI2 PEXT/BZHI and LZCNT have no single-instruction equivalent on ARMv8.0-8.2 (the
// Pi 5's Cortex-A76 has neither SVE2 BEXT nor anything like it). These loop over
// the set bits of the mask, i.e. O(popcount(mask)) — the "loop sketch" of the paper.
inline std::uint64_t _pext_u64(std::uint64_t x, std::uint64_t mask) {
    std::uint64_t s = 0;
    int out = 0;
    while (mask) {
        const std::uint64_t low = mask & (0 - mask);
        if (x & low) s |= 1ull << out;
        ++out;
        mask &= mask - 1;
    }
    return s;
}
inline unsigned long long _lzcnt_u64(std::uint64_t x) {
    return x ? (unsigned long long)__builtin_clzll(x) : 64ull;
}
inline std::uint64_t _bzhi_u64(std::uint64_t x, unsigned n) {
    n &= 0xFF;
    return n >= 64 ? x : x & ((1ull << n) - 1);
}
#endif
