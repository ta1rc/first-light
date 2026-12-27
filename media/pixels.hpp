// The few loops where a video encoder spends its time. Each has a plain version, and a NEON one that handles 8 or 16
// pixels at once. The tests check that both give the same answer.
#pragma once

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(__ARM_NEON) && !defined(FL_PLAIN)
#include <arm_neon.h>
#define FL_NEON 1
#endif

namespace fl {

using u8 = std::uint8_t;
using i16 = std::int16_t;

inline int clip8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

namespace plain {

inline int sad16(const u8* a, int as, const u8* b, int bs) {
    int sum = 0;
    for (int y = 0; y < 16; ++y, a += as, b += bs)
        for (int x = 0; x < 16; ++x) sum += std::abs(a[x] - b[x]);
    return sum;
}

// Sum of absolute values after a 4x4 Hadamard transform: closer to the cost in bits than plain differences.
inline int satd4(const u8* a, int as, const u8* b, int bs) {
    std::array<int, 16> d{};
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) d[static_cast<size_t>(4 * y + x)] = a[y * as + x] - b[y * bs + x];
    for (size_t i = 0; i < 4; ++i) {
        const int s = d[i] + d[i + 12], t = d[i + 4] + d[i + 8], u = d[i] - d[i + 12], v = d[i + 4] - d[i + 8];
        d[i] = s + t; d[i + 4] = u + v; d[i + 8] = s - t; d[i + 12] = u - v;
    }
    int sum = 0;
    for (size_t i = 0; i < 16; i += 4) {
        const int s = d[i] + d[i + 3], t = d[i + 1] + d[i + 2], u = d[i] - d[i + 3], v = d[i + 1] - d[i + 2];
        sum += std::abs(s + t) + std::abs(u + v) + std::abs(s - t) + std::abs(u - v);
    }
    return sum / 2;
}

inline void average(const u8* a, const u8* b, int stride, u8* out, int os, int n) {
    for (int y = 0; y < n; ++y, a += stride, b += stride, out += os)
        for (int x = 0; x < n; ++x) out[x] = static_cast<u8>((a[x] + b[x] + 1) >> 1);
}

inline int tap(int a, int b, int c, int d, int e, int f) { return a - 5 * b + 20 * c + 20 * d - 5 * e + f; }

// One row of the three pictures half a pixel to the right, below, and both (section 8.4.2.2.1). `row` holds the vertical
// results before rounding, from 2 pixels left to 3 pixels right.
inline void half_row(const u8* s, int stride, u8* right, u8* below, u8* both, int width, i16* row) {
    for (int x = -2; x < width + 3; ++x)
        row[x + 2] = static_cast<i16>(tap(s[x - 2 * stride], s[x - stride], s[x], s[x + stride], s[x + 2 * stride], s[x + 3 * stride]));
    for (int x = 0; x < width; ++x) {
        right[x] = static_cast<u8>(clip8((tap(s[x - 2], s[x - 1], s[x], s[x + 1], s[x + 2], s[x + 3]) + 16) >> 5));
        below[x] = static_cast<u8>(clip8((row[x + 2] + 16) >> 5));
        both[x] = static_cast<u8>(clip8((tap(row[x], row[x + 1], row[x + 2], row[x + 3], row[x + 4], row[x + 5]) + 512) >> 10));
    }
}

}  // namespace plain

#ifdef FL_NEON

inline int sad16(const u8* a, int as, const u8* b, int bs) {
    uint16x8_t sum = vdupq_n_u16(0);
    for (int y = 0; y < 16; ++y, a += as, b += bs) sum = vpadalq_u8(sum, vabdq_u8(vld1q_u8(a), vld1q_u8(b)));
    return static_cast<int>(vaddlvq_u16(sum));
}

// Two 4x4 blocks side by side.
inline int satd8x4(const u8* a, int as, const u8* b, int bs) {
    int16x8_t r[4];
    for (int y = 0; y < 4; ++y) r[y] = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(a + y * as), vld1_u8(b + y * bs)));
    for (int pass = 0; pass < 2; ++pass) {
        const int16x8_t s = vaddq_s16(r[0], r[3]), t = vaddq_s16(r[1], r[2]), u = vsubq_s16(r[0], r[3]), v = vsubq_s16(r[1], r[2]);
        r[0] = vaddq_s16(s, t); r[1] = vaddq_s16(u, v); r[2] = vsubq_s16(s, t); r[3] = vsubq_s16(u, v);
        if (pass) break;
        const int16x8_t w0 = vtrn1q_s16(r[0], r[1]), w1 = vtrn2q_s16(r[0], r[1]), w2 = vtrn1q_s16(r[2], r[3]), w3 = vtrn2q_s16(r[2], r[3]);
        const auto as32 = [](int16x8_t q) { return vreinterpretq_s32_s16(q); };
        const auto as16 = [](int32x4_t q) { return vreinterpretq_s16_s32(q); };
        r[0] = as16(vtrn1q_s32(as32(w0), as32(w2))); r[1] = as16(vtrn1q_s32(as32(w1), as32(w3)));
        r[2] = as16(vtrn2q_s32(as32(w0), as32(w2))); r[3] = as16(vtrn2q_s32(as32(w1), as32(w3)));
    }
    const int16x8_t sum = vaddq_s16(vaddq_s16(vabsq_s16(r[0]), vabsq_s16(r[1])), vaddq_s16(vabsq_s16(r[2]), vabsq_s16(r[3])));
    return vaddv_s16(vget_low_s16(sum)) / 2 + vaddv_s16(vget_high_s16(sum)) / 2;
}
using plain::satd4;

inline void average(const u8* a, const u8* b, int stride, u8* out, int os, int n) {
    if (n != 16) return plain::average(a, b, stride, out, os, n);
    for (int y = 0; y < 16; ++y, a += stride, b += stride, out += os) vst1q_u8(out, vrhaddq_u8(vld1q_u8(a), vld1q_u8(b)));
}

inline int16x8_t tap8(uint8x8_t a, uint8x8_t b, uint8x8_t c, uint8x8_t d, uint8x8_t e, uint8x8_t f) {
    const uint16x8_t outer = vaddl_u8(a, f), middle = vaddl_u8(b, e), inner = vaddl_u8(c, d);
    return vreinterpretq_s16_u16(vmlsq_n_u16(vmlaq_n_u16(outer, inner, 20), middle, 5));
}

inline void half_row(const u8* s, int stride, u8* right, u8* below, u8* both, int width, i16* row) {
    int x = -2;
    for (; x + 8 <= width + 3; x += 8)
        vst1q_s16(row + x + 2, tap8(vld1_u8(s + x - 2 * stride), vld1_u8(s + x - stride), vld1_u8(s + x), vld1_u8(s + x + stride),
                                    vld1_u8(s + x + 2 * stride), vld1_u8(s + x + 3 * stride)));
    for (; x < width + 3; ++x)
        row[x + 2] = static_cast<i16>(plain::tap(s[x - 2 * stride], s[x - stride], s[x], s[x + stride], s[x + 2 * stride], s[x + 3 * stride]));
    for (x = 0; x + 8 <= width; x += 8) {
        vst1_u8(right + x, vqrshrun_n_s16(tap8(vld1_u8(s + x - 2), vld1_u8(s + x - 1), vld1_u8(s + x), vld1_u8(s + x + 1), vld1_u8(s + x + 2), vld1_u8(s + x + 3)), 5));
        vst1_u8(below + x, vqrshrun_n_s16(vld1q_s16(row + x + 2), 5));
        const auto wide = [&](auto half) {
            const auto at = [&](int k) { return half(vld1q_s16(row + x + k)); };
            return vmlsq_n_s32(vmlaq_n_s32(vaddl_s16(at(0), at(5)), vaddl_s16(at(2), at(3)), 20), vaddl_s16(at(1), at(4)), 5);
        };
        const int32x4_t low = wide([](int16x8_t q) { return vget_low_s16(q); }), high = wide([](int16x8_t q) { return vget_high_s16(q); });
        vst1_u8(both + x, vqmovun_s16(vcombine_s16(vqrshrn_n_s32(low, 10), vqrshrn_n_s32(high, 10))));
    }
    for (; x < width; ++x) {
        right[x] = static_cast<u8>(clip8((plain::tap(s[x - 2], s[x - 1], s[x], s[x + 1], s[x + 2], s[x + 3]) + 16) >> 5));
        below[x] = static_cast<u8>(clip8((row[x + 2] + 16) >> 5));
        both[x] = static_cast<u8>(clip8((plain::tap(row[x], row[x + 1], row[x + 2], row[x + 3], row[x + 4], row[x + 5]) + 512) >> 10));
    }
}

#else
using plain::average;
using plain::half_row;
using plain::sad16;
using plain::satd4;
inline int satd8x4(const u8* a, int as, const u8* b, int bs) { return satd4(a, as, b, bs) + satd4(a + 4, as, b + 4, bs); }
#endif

inline int satd16(const u8* a, int as, const u8* b, int bs) {
    int sum = 0;
    for (int y = 0; y < 16; y += 4) sum += satd8x4(a + y * as, as, b + y * bs, bs) + satd8x4(a + y * as + 8, as, b + y * bs + 8, bs);
    return sum;
}
inline int satd8(const u8* a, int as, const u8* b, int bs) { return satd8x4(a, as, b, bs) + satd8x4(a + 4 * as, as, b + 4 * bs, bs); }

inline void copy(const u8* from, int fs, u8* to, int ts, int n) {
    for (int y = 0; y < n; ++y) std::memcpy(to + y * ts, from + y * fs, static_cast<size_t>(n));
}

}  // namespace fl
