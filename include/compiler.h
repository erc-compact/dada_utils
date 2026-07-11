/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under both the BSD-style license (found in the
 * LICENSE file in the root directory of this source tree) and the GPLv2 (found
 * in the COPYING file in the root directory of this source tree).
 * You may select, at your option, one of the above-listed licenses.
 */

#define ZSTD_COMPILER_H

#include <stddef.h>

#include "portability_macros.h"

/*-*******************************************************
 *  Compiler specifics
 *********************************************************/
/* force inlining */

#if !defined(ZSTD_NO_INLINE)
#if (defined(__GNUC__) && !defined(__STRICT_ANSI__)) || defined(__cplusplus) ||                    \
    defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L /* C99 */
#define INLINE_KEYWORD inline
#else
#define INLINE_KEYWORD
#endif

#if defined(__GNUC__) || defined(__ICCARM__)
#define FORCE_INLINE_ATTR __attribute__((always_inline))
#elif defined(_MSC_VER)
#define FORCE_INLINE_ATTR __forceinline
#else
#define FORCE_INLINE_ATTR
#endif

#else

#define INLINE_KEYWORD
#define FORCE_INLINE_ATTR

#endif

/**
  On MSVC qsort requires that functions passed into it use the __cdecl calling conversion(CC).
  This explicitly marks such functions as __cdecl so that the code will still compile
  if a CC other than __cdecl has been made the default.
*/
#if defined(_MSC_VER)
#define WIN_CDECL __cdecl
#else
#define WIN_CDECL
#endif

/* UNUSED_ATTR tells the compiler it is okay if the function is unused. */
#if defined(__GNUC__)
#define UNUSED_ATTR __attribute__((unused))
#else
#define UNUSED_ATTR
#endif

/* "soft" inline :
 * The compiler is free to select if it's a good idea to inline or not.
 * The main objective is to silence compiler warnings
 * when a defined function in included but not used.
 *
 * Note : this macro is prefixed `MEM_` because it used to be provided by `mem.h` unit.
 * Updating the prefix is probably preferable, but requires a fairly large codemod,
 * since this name is used everywhere.
 */
#ifndef MEM_STATIC /* already defined in Linux Kernel mem.h */
#if defined(__GNUC__)
#define MEM_STATIC static __inline UNUSED_ATTR
#elif defined(__cplusplus) || (defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 199901L) /* C99   \
                                                                                           */)
#define MEM_STATIC static inline
#elif defined(_MSC_VER)
#define MEM_STATIC static __inline
#else
#define MEM_STATIC                                                                                 \
    static /* this version may generate warnings for unused static functions; disable the relevant \
              warning */
#endif
#endif

/* force no inlining */
#ifdef _MSC_VER
#define FORCE_NOINLINE static __declspec(noinline)
#else
#if defined(__GNUC__) || defined(__ICCARM__)
#define FORCE_NOINLINE static __attribute__((__noinline__))
#else
#define FORCE_NOINLINE static
#endif
#endif

/* target attribute */
#if defined(__GNUC__) || defined(__ICCARM__)
#define TARGET_ATTRIBUTE(target) __attribute__((__target__(target)))
#else
#define TARGET_ATTRIBUTE(target)
#endif

/* Target attribute for BMI2 dynamic dispatch.
 * Enable lzcnt, bmi, and bmi2.
 * We test for bmi1 & bmi2. lzcnt is included in bmi1.
 */
#define BMI2_TARGET_ATTRIBUTE TARGET_ATTRIBUTE("lzcnt,bmi,bmi2")

/* prefetch
 * can be disabled, by declaring NO_PREFETCH build macro */
#if defined(NO_PREFETCH)
#define PREFETCH_L1(ptr)                                                                           \
    do                                                                                             \
    {                                                                                              \
        (void)(ptr);                                                                               \
    } while (0) /* disabled */
#define PREFETCH_L2(ptr)                                                                           \
    do                                                                                             \
    {                                                                                              \
        (void)(ptr);                                                                               \
    } while (0) /* disabled */
#else
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_I86)) &&                                   \
    !defined(_M_ARM64EC) /* _mm_prefetch() is not defined outside of x86/x64 */
#include <mmintrin.h>    /* https://msdn.microsoft.com/fr-fr/library/84szxsww(v=vs.90).aspx */
#define PREFETCH_L1(ptr) _mm_prefetch((const char *)(ptr), _MM_HINT_T0)
#define PREFETCH_L2(ptr) _mm_prefetch((const char *)(ptr), _MM_HINT_T1)
#elif defined(__GNUC__) && ((__GNUC__ >= 4) || ((__GNUC__ == 3) && (__GNUC_MINOR__ >= 1)))
#define PREFETCH_L1(ptr) __builtin_prefetch((ptr), 0 /* rw==read */, 3 /* locality */)
#define PREFETCH_L2(ptr) __builtin_prefetch((ptr), 0 /* rw==read */, 2 /* locality */)
#elif defined(__aarch64__)
#define PREFETCH_L1(ptr)                                                                           \
    do                                                                                             \
    {                                                                                              \
        __asm__ __volatile__("prfm pldl1keep, %0" ::"Q"(*(ptr)));                                  \
    } while (0)
#define PREFETCH_L2(ptr)                                                                           \
    do                                                                                             \
    {                                                                                              \
        __asm__ __volatile__("prfm pldl2keep, %0" ::"Q"(*(ptr)));                                  \
    } while (0)
#else
#define PREFETCH_L1(ptr)                                                                           \
    do                                                                                             \
    {                                                                                              \
        (void)(ptr);                                                                               \
    } while (0) /* disabled */
#define PREFETCH_L2(ptr)                                                                           \
    do                                                                                             \
    {                                                                                              \
        (void)(ptr);                                                                               \
    } while (0) /* disabled */
#endif
#endif /* NO_PREFETCH */

#define CACHELINE_SIZE 64

#define PREFETCH_AREA(p, s)                                                                        \
    do                                                                                             \
    {                                                                                              \
        const char *const _ptr = (const char *)(p);                                                \
        size_t const _size = (size_t)(s);                                                          \
        size_t _pos;                                                                               \
        for (_pos = 0; _pos < _size; _pos += CACHELINE_SIZE)                                       \
        {                                                                                          \
            PREFETCH_L2(_ptr + _pos);                                                              \
        }                                                                                          \
    } while (0)

/* Tell the compiler that a branch is likely or unlikely.
 * Only use these macros if it causes the compiler to generate better code.
 * If you can remove a LIKELY/UNLIKELY annotation without speed changes in gcc
 * and clang, please do.
 */
#if defined(__GNUC__)
#define LIKELY(x) (__builtin_expect((x), 1))
#define UNLIKELY(x) (__builtin_expect((x), 0))
#else
#define LIKELY(x) (x)
#define UNLIKELY(x) (x)
#endif

#if __has_builtin(__builtin_unreachable) ||                                                        \
    (defined(__GNUC__) && (__GNUC__ > 4 || (__GNUC__ == 4 && __GNUC_MINOR__ >= 5)))
#define ZSTD_UNREACHABLE                                                                           \
    do                                                                                             \
    {                                                                                              \
        assert(0), __builtin_unreachable();                                                        \
    } while (0)
#else
#define ZSTD_UNREACHABLE                                                                           \
    do                                                                                             \
    {                                                                                              \
        assert(0);                                                                                 \
    } while (0)
#endif
