/* config.h of libmpeg2 0.5.1 as toa builds it (src/fmv/fmv_core.cmake), in place of the one its configure script
   writes: the portable C code only. ARCH_* and ACCEL_DETECT stay undefined, so no inline assembly is compiled and
   mpeg2_accel() selects the C IDCT and motion compensation on every compiler (MSVC, clang-cl, gcc, clang). */
#ifndef TOA_LIBMPEG2_CONFIG_H
#define TOA_LIBMPEG2_CONFIG_H

#if defined(__GNUC__) || defined(__clang__)
#define ATTRIBUTE_ALIGNED_MAX 64
#define HAVE_BUILTIN_EXPECT 1
#endif

#define HAVE_INTTYPES_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1

#if defined(_MSC_VER) && !defined(__clang__)
#define inline __inline
#define restrict __restrict
#endif

#endif
