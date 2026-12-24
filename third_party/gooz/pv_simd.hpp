// PukeyVita adapter for the subset used by this decoder. GPL-3.0-or-later.
#pragma once
#if defined(__arm__)
#include <arm_neon.h>
using __m128i = uint8x16_t;
using __m64 = uint8x8_t;
inline __m128i _mm_loadl_epi64(const void* p) {
    return vcombine_u8(vld1_u8(static_cast<const uint8_t*>(p)),vdup_n_u8(0));
}
inline __m128i _mm_loadu_si128(const void* p) {
    return vld1q_u8(static_cast<const uint8_t*>(p));
}
inline void _mm_storel_epi64(void* p,__m128i v) {
    vst1_u8(static_cast<uint8_t*>(p),vget_low_u8(v));
}
inline void _mm_storeh_pi(void* p,__m128i v) {
    vst1_u8(static_cast<uint8_t*>(p),vget_high_u8(v));
}
inline void _mm_storeu_si128(void* p,__m128i v) {
    vst1q_u8(static_cast<uint8_t*>(p),v);
}
inline unsigned _mm_movemask_epi8(__m128i v) {
    unsigned mask = 0;
    for (unsigned i=0;i<16;++i) mask |= unsigned(v[i]>>7)<<i;
    return mask;
}
inline uint32_t _rotl(uint32_t v,int n) {
    return (v << (n&31)) | (v >> ((-n)&31));
}
#define _mm_unpacklo_epi8(x,y) (vzipq_u8((x),(y)).val[0])
#define _mm_unpackhi_epi8(x,y) (vzipq_u8((x),(y)).val[1])
#define _mm_add_epi8 vaddq_u8
#define _mm_sub_epi8 vsubq_u8
#define _mm_set1_epi8 vdupq_n_u8
#define _mm_set1_epi32(x) vreinterpretq_u8_u32(vdupq_n_u32(x))
#define _mm_max_epu8 vmaxq_u8
#define _mm_cmpeq_epi8 vceqq_u8
#define _mm_and_si128 vandq_u8
#define _mm_xor_si128 veorq_u8
#define _mm_castsi128_ps(x) (x)
#define _mm_srli_epi16(v,n) vreinterpretq_u8_u16(vshrq_n_u16(vreinterpretq_u16_u8(v),n))
#define _mm_slli_si128(v,n) vextq_u8(vdupq_n_u8(0),v,16-(n))
// The only shuffle in this source broadcasts lane 3.
#define _mm_shuffle_epi32(v,k) vreinterpretq_u8_u32(vdupq_n_u32(vgetq_lane_u32(vreinterpretq_u32_u8(v),3)))
#define _mm_prefetch(p,h) ((void)0)
#else
#include <immintrin.h>
#ifndef _MSC_VER
#include <x86intrin.h>
#endif
#endif
