// Private to cfw-image: the x86 SIMD paths. They are CFW's own code, written
// with the compiler's intrinsics (no third-party code; decision 0012 holds),
// chosen at run time, and every one has a plain C++ path that gives the same
// result.

#pragma once

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CFW_IMAGE_X86 1
#define CFW_IMAGE_AVX2 __attribute__((target("avx2")))

namespace cfw::imagesimd {

// Whether this CPU runs AVX2, checked once.
inline bool hasAvx2() noexcept {
    static const bool yes = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
    }();
    return yes;
}

} // namespace cfw::imagesimd
#endif
