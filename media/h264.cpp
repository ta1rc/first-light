#include "h264.hpp"

#include <cmath>
#include <limits>

namespace fl {
namespace {

using Block = std::array<i16, 16>;  // raster order unless it says zigzag

constexpr std::array<u8, 16> kZigzag{0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
constexpr std::array<u8, 16> kOrder{0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15};  // coding order to raster
constexpr std::array<std::array<int, 3>, 6> kQuant{{{13107, 5243, 8066}, {11916, 4660, 7490}, {10082, 4194, 6554}, {9362, 3647, 5825}, {8192, 3355, 5243}, {7282, 2893, 4559}}};
constexpr std::array<std::array<int, 3>, 6> kScale{{{10, 16, 13}, {11, 18, 14}, {13, 20, 16}, {14, 23, 18}, {16, 25, 20}, {18, 29, 23}}};
constexpr std::array<u8, 16> kClass{0, 2, 0, 2, 2, 1, 2, 1, 0, 2, 0, 2, 2, 1, 2, 1};
constexpr std::array<u8, 52> kChromaQp{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
                                       26, 27, 28, 29, 29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39};
constexpr int kMaxLevel = 2000;  // the longest code baseline allows

// ---- Transform and quantisation, section 8.5

void forward(const u8* a, int as, const u8* b, int bs, Block& out) {
    std::array<int, 16> d;
    for (size_t y = 0; y < 4; ++y, a += as, b += bs) {
        const int p0 = a[0] - b[0], p1 = a[1] - b[1], p2 = a[2] - b[2], p3 = a[3] - b[3];
        const int s0 = p0 + p3, s1 = p1 + p2, s2 = p1 - p2, s3 = p0 - p3;
        d[4 * y] = s0 + s1; d[4 * y + 1] = 2 * s3 + s2; d[4 * y + 2] = s0 - s1; d[4 * y + 3] = s3 - 2 * s2;
    }
    for (size_t x = 0; x < 4; ++x) {
        const int s0 = d[x] + d[x + 12], s1 = d[x + 4] + d[x + 8], s2 = d[x + 4] - d[x + 8], s3 = d[x] - d[x + 12];
        out[x] = static_cast<i16>(s0 + s1); out[x + 4] = static_cast<i16>(2 * s3 + s2);
        out[x + 8] = static_cast<i16>(s0 - s1); out[x + 12] = static_cast<i16>(s3 - 2 * s2);
    }
}

void inverse(const Block& in, u8* out, int stride) {  // adds to the prediction already there
    std::array<int, 16> d;
    for (size_t y = 0; y < 16; y += 4) {
        const int e = in[y] + in[y + 2], f = in[y] - in[y + 2], g = (in[y + 1] >> 1) - in[y + 3], h = in[y + 1] + (in[y + 3] >> 1);
        d[y] = e + h; d[y + 1] = f + g; d[y + 2] = f - g; d[y + 3] = e - h;
    }
    for (size_t x = 0; x < 4; ++x) {
        const int e = d[x] + d[x + 8], f = d[x] - d[x + 8], g = (d[x + 4] >> 1) - d[x + 12], h = d[x + 4] + (d[x + 12] >> 1);
        const std::array<int, 4> r{e + h, f + g, f - g, e - h};
        for (int y = 0; y < 4; ++y) {
            u8& p = out[y * stride + static_cast<int>(x)];
            p = static_cast<u8>(clip8(p + ((r[static_cast<size_t>(y)] + 32) >> 6)));
        }
    }
}

struct Quantiser {
    int qp, bits, round;
    std::array<int, 16> up, down;
    Quantiser(int q, bool intra) : qp(q), bits(15 + q / 6), round((1 << bits) / (intra ? 3 : 6)) {
        for (size_t i = 0; i < 16; ++i) {
            up[i] = kQuant[static_cast<size_t>(q % 6)][kClass[i]];
            down[i] = kScale[static_cast<size_t>(q % 6)][kClass[i]] << (q / 6);
        }
    }
    // In place. Returns whether anything is left.
    bool quantise(Block& c, size_t from = 0) const {
        int any = 0;
        for (size_t i = from; i < 16; ++i) {
            const int m = std::min((std::abs(c[i]) * up[i] + round) >> bits, kMaxLevel);
            c[i] = static_cast<i16>(c[i] < 0 ? -m : m);
            any |= m;
        }
        return any;
    }
    void restore(Block& c, size_t from = 0) const {
        for (size_t i = from; i < 16; ++i) c[i] = static_cast<i16>(c[i] * down[i]);
    }
    int dc(int v) const {  // the second transform doubles the range, so one more bit goes
        const int m = std::min((std::abs(v) * up[0] + 2 * round) >> (bits + 1), kMaxLevel);
        return v < 0 ? -m : m;
    }
};

void hadamard(std::array<int, 16>& d) {
    for (size_t i = 0; i < 16; i += 4) {
        const int a = d[i] + d[i + 3], b = d[i + 1] + d[i + 2], c = d[i + 1] - d[i + 2], e = d[i] - d[i + 3];
        d[i] = a + b; d[i + 1] = e + c; d[i + 2] = a - b; d[i + 3] = e - c;
    }
    for (size_t i = 0; i < 4; ++i) {
        const int a = d[i] + d[i + 12], b = d[i + 4] + d[i + 8], c = d[i + 4] - d[i + 8], e = d[i] - d[i + 12];
        d[i] = a + b; d[i + 4] = e + c; d[i + 8] = a - b; d[i + 12] = e - c;
    }
}

template <size_t N>
std::array<i16, N> zigzag(const Block& c) {
    std::array<i16, N> z;
    for (size_t i = 0; i < N; ++i) z[i] = c[kZigzag[i + 16 - N]];
    return z;
}

// ---- Prediction inside a picture, section 8.3

// Whole blocks: 0 vertical, 1 horizontal, 2 average, 3 plane. Colour blocks number them differently; see kChromaMode.
void predict_block(const Plane& p, int x, int y, int n, int mode, u8* out, int os) {
    const u8 *top = p.at(x, y - 1), *left = p.at(x - 1, y);
    const int s = p.stride;
    if (mode == 0) {
        for (int r = 0; r < n; ++r) std::memcpy(out + r * os, top, static_cast<size_t>(n));
    } else if (mode == 1) {
        for (int r = 0; r < n; ++r) std::memset(out + r * os, left[r * s], static_cast<size_t>(n));
    } else if (mode == 2 && n == 16) {
        int sum = 0;
        if (y > 0) for (int i = 0; i < 16; ++i) sum += top[i];
        if (x > 0) for (int i = 0; i < 16; ++i) sum += left[i * s];
        const int v = x > 0 && y > 0 ? (sum + 16) >> 5 : x > 0 || y > 0 ? (sum + 8) >> 4 : 128;
        for (int r = 0; r < 16; ++r) std::memset(out + r * os, v, 16);
    } else if (mode == 2) {  // colour: each quarter has its own average, and prefers the side it touches
        for (int by = 0; by < 8; by += 4)
            for (int bx = 0; bx < 8; bx += 4) {
                int above = 0, beside = 0;
                if (y > 0) for (int i = 0; i < 4; ++i) above += top[bx + i];
                if (x > 0) for (int i = 0; i < 4; ++i) beside += left[(by + i) * s];
                int v = 128;
                if (x > 0 && y > 0) v = bx == by ? (above + beside + 4) >> 3 : bx ? (above + 2) >> 2 : (beside + 2) >> 2;
                else if (y > 0) v = (above + 2) >> 2;
                else if (x > 0) v = (beside + 2) >> 2;
                for (int r = 0; r < 4; ++r) std::memset(out + (by + r) * os + bx, v, 4);
            }
    } else {
        const int half = n / 2;
        int h = 0, v = 0;
        for (int i = 1; i <= half; ++i) {
            h += i * (top[half - 1 + i] - top[half - 1 - i]);
            v += i * (left[(half - 1 + i) * s] - left[(half - 1 - i) * s]);
        }
        const int b = n == 16 ? (5 * h + 32) >> 6 : (34 * h + 32) >> 6, c = n == 16 ? (5 * v + 32) >> 6 : (34 * v + 32) >> 6;
        const int a = 16 * (left[(n - 1) * s] + top[n - 1]);
        for (int r = 0; r < n; ++r)
            for (int q = 0; q < n; ++q) out[r * os + q] = static_cast<u8>(clip8((a + b * (q - half + 1) + c * (r - half + 1) + 16) >> 5));
    }
}
constexpr std::array<std::uint32_t, 4> kChromaMode{2, 1, 0, 3};

// The nine ways to fill a 4x4 block from its neighbours. e[4] is the corner, e[3..0] goes down the left, e[5..12] along the top.
void predict_4x4(const std::array<int, 13>& e, int mode, bool has_top, bool has_left, u8* out, int os) {
    const auto two = [&](int i) { return static_cast<u8>((e[static_cast<size_t>(i)] + e[static_cast<size_t>(i + 1)] + 1) >> 1); };
    const auto three = [&](int i) {  // centred on i
        return static_cast<u8>((e[static_cast<size_t>(std::max(i - 1, 0))] + 2 * e[static_cast<size_t>(i)] + e[static_cast<size_t>(std::min(i + 1, 12))] + 2) >> 2);
    };
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            u8& p = out[y * os + x];
            switch (mode) {
                case 0: p = static_cast<u8>(e[static_cast<size_t>(5 + x)]); break;
                case 1: p = static_cast<u8>(e[static_cast<size_t>(3 - y)]); break;
                case 2: {
                    const int top = e[5] + e[6] + e[7] + e[8], left = e[0] + e[1] + e[2] + e[3];
                    p = static_cast<u8>(has_top && has_left ? (top + left + 4) >> 3 : has_top ? (top + 2) >> 2 : has_left ? (left + 2) >> 2 : 128);
                    break;
                }
                case 3: p = three(6 + x + y); break;            // down left
                case 4: p = three(4 + x - y); break;            // down right
                case 5: {                                       // vertical right
                    const int z = 2 * x - y;
                    p = z >= 0 ? (z & 1 ? three(4 + x - (y >> 1)) : two(4 + x - (y >> 1))) : z == -1 ? three(4) : three(5 - y);
                    break;
                }
                case 6: {                                       // horizontal down
                    const int z = 2 * y - x;
                    p = z >= 0 ? (z & 1 ? three(4 - y + (x >> 1)) : two(3 - y + (x >> 1))) : z == -1 ? three(4) : three(3 + x);
                    break;
                }
                case 7: p = y & 1 ? three(6 + x + (y >> 1)) : two(5 + x + (y >> 1)); break;  // vertical left
                default: {                                      // horizontal up
                    const int z = x + 2 * y;
                    p = z > 5 ? static_cast<u8>(e[0]) : z == 5 ? static_cast<u8>((e[1] + 3 * e[0] + 2) >> 2) : z & 1 ? three(2 - y - (x >> 1)) : two(2 - y - (x >> 1));
                }
            }
        }
}

// ---- Prediction from another picture, section 8.4.2

// Quarter-pixel positions are the average of two pictures that already exist.
constexpr std::array<u8, 16> kFirst{0, 1, 1, 1, 0, 1, 1, 1, 2, 3, 3, 3, 0, 1, 1, 1}, kSecond{0, 0, 1, 0, 2, 2, 3, 2, 2, 2, 3, 2, 2, 2, 3, 2};

const u8* luma_from(const Reference& ref, int x, int y, Mv mv, u8* scratch, int& stride) {
    const auto plane = [&](u8 k) -> const Plane& { return k ? ref.half[static_cast<size_t>(k - 1)] : ref.planes[0]; };
    const int fx = mv.x & 3, fy = mv.y & 3, px = x + (mv.x >> 2), py = y + (mv.y >> 2);
    const auto k = static_cast<size_t>(fy << 2 | fx);
    const u8* a = plane(kFirst[k]).at(px, py + (fy == 3));
    stride = ref.planes[0].stride;
    if (!(k & 5)) return a;
    average(a, plane(kSecond[k]).at(px + (fx == 3), py), stride, scratch, 16, 16);
    stride = 16;
    return scratch;
}

void chroma_from(const Plane& p, int x, int y, Mv mv, u8* out, int os) {
    const int fx = mv.x & 7, fy = mv.y & 7, s = p.stride;
    const u8* a = p.at(x + (mv.x >> 3), y + (mv.y >> 3));
    const int w0 = (8 - fx) * (8 - fy), w1 = fx * (8 - fy), w2 = (8 - fx) * fy, w3 = fx * fy;
    for (int r = 0; r < 8; ++r, a += s)
        for (int q = 0; q < 8; ++q) out[r * os + q] = static_cast<u8>((w0 * a[q] + w1 * a[q + 1] + w2 * a[q + s] + w3 * a[q + s + 1] + 32) >> 6);
}

// ---- Smoothing block edges, section 8.7

constexpr std::array<u8, 52> kAlpha{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 4, 5, 6, 7, 8, 9, 10, 12, 13,
                                    15, 17, 20, 22, 25, 28, 32, 36, 40, 45, 50, 56, 63, 71, 80, 90, 101, 113, 127, 144, 162, 182, 203, 226, 255, 255};
constexpr std::array<u8, 52> kBeta{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4,
                                   6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17, 17, 18, 18};
constexpr std::array<std::array<u8, 3>, 52> kClipping{{
    {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
    {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 1, 1}, {0, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1},
    {1, 1, 1}, {1, 1, 2}, {1, 1, 2}, {1, 1, 2}, {1, 1, 2}, {1, 2, 3}, {1, 2, 3}, {2, 2, 3}, {2, 2, 4}, {2, 3, 4}, {2, 3, 4}, {3, 3, 5}, {3, 4, 6},
    {3, 4, 6}, {4, 5, 7}, {4, 5, 8}, {4, 6, 9}, {5, 7, 10}, {6, 8, 11}, {6, 8, 13}, {7, 10, 14}, {8, 11, 16}, {9, 12, 18}, {10, 13, 20}, {11, 15, 23}, {13, 17, 25}}};

// Four pixels of an edge (two for colour). `across` steps over the edge, `along` follows it.
void smooth(u8* p, int across, int along, int length, int strength, int qp, bool luma) {
    const auto q = static_cast<size_t>(qp);
    const int alpha = kAlpha[q], beta = kBeta[q];
    for (int i = 0; i < length; ++i, p += along) {
        const int p0 = p[-across], p1 = p[-2 * across], q0 = p[0], q1 = p[across];
        if (std::abs(p0 - q0) >= alpha || std::abs(p1 - p0) >= beta || std::abs(q1 - q0) >= beta) continue;
        const auto set = [&](int k, int v) { p[k * across] = static_cast<u8>(v); };
        if (strength == 4) {
            if (!luma) {
                set(-1, (2 * p1 + p0 + q1 + 2) >> 2);
                set(0, (2 * q1 + q0 + p1 + 2) >> 2);
                continue;
            }
            const int p2 = p[-3 * across], q2 = p[2 * across];
            const bool strong = std::abs(p0 - q0) < (alpha >> 2) + 2;
            if (strong && std::abs(p2 - p0) < beta) {
                const int p3 = p[-4 * across];
                set(-1, (p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3);
                set(-2, (p2 + p1 + p0 + q0 + 2) >> 2);
                set(-3, (2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3);
            } else set(-1, (2 * p1 + p0 + q1 + 2) >> 2);
            if (strong && std::abs(q2 - q0) < beta) {
                const int q3 = p[3 * across];
                set(0, (p1 + 2 * p0 + 2 * q0 + 2 * q1 + q2 + 4) >> 3);
                set(1, (p0 + q0 + q1 + q2 + 2) >> 2);
                set(2, (2 * q3 + 3 * q2 + q1 + q0 + p0 + 4) >> 3);
            } else set(0, (2 * q1 + q0 + p1 + 2) >> 2);
            continue;
        }
        const int limit = kClipping[q][static_cast<size_t>(strength - 1)];
        int most = limit + 1;
        if (luma) {
            const int p2 = p[-3 * across], q2 = p[2 * across];
            const bool soft_p = std::abs(p2 - p0) < beta, soft_q = std::abs(q2 - q0) < beta;
            most = limit + soft_p + soft_q;
            if (soft_p) set(-2, p1 + std::clamp((p2 + ((p0 + q0 + 1) >> 1) - 2 * p1) >> 1, -limit, limit));
            if (soft_q) set(1, q1 + std::clamp((q2 + ((p0 + q0 + 1) >> 1) - 2 * q1) >> 1, -limit, limit));
        }
        const int d = std::clamp((4 * (q0 - p0) + p1 - q1 + 4) >> 3, -most, most);
        set(-1, clip8(p0 + d));
        set(0, clip8(q0 - d));
    }
}

void smooth_picture(Reference& r, int across, int down, int qp) {
    const int cqp = kChromaQp[static_cast<size_t>(qp)];
    if (kAlpha[static_cast<size_t>(qp)] == 0) return;
    for (int my = 0; my < down; ++my)
        for (int mx = 0; mx < across; ++mx) {
            const Macroblock& m = r.blocks[static_cast<size_t>(my * across + mx)];
            for (int vertical = 1; vertical >= 0; --vertical)
                for (int e = 0; e < 4; ++e) {
                    if (e == 0 && (vertical ? mx : my) == 0) continue;
                    if (e && m.type == Macroblock::skip) break;
                    const Macroblock& n = e ? m : r.blocks[static_cast<size_t>(vertical ? my * across + mx - 1 : (my - 1) * across + mx)];
                    const bool moved = std::abs(m.mv.x - n.mv.x) >= 4 || std::abs(m.mv.y - n.mv.y) >= 4;
                    for (int k = 0; k < 4; ++k) {
                        const auto here = static_cast<size_t>(vertical ? 4 * k + e : 4 * e + k);
                        const auto there = static_cast<size_t>(vertical ? 4 * k + (e + 3) % 4 : 4 * ((e + 3) % 4) + k);
                        const int strength = m.intra() || n.intra() ? (e ? 3 : 4) : m.coefficients[here] || n.coefficients[there] ? 2 : !e && moved;
                        if (!strength) continue;
                        const int x = 16 * mx + (vertical ? 4 * e : 4 * k), y = 16 * my + (vertical ? 4 * k : 4 * e);
                        const int s = r.planes[0].stride, cs = r.planes[1].stride;
                        smooth(r.planes[0].at(x, y), vertical ? 1 : s, vertical ? s : 1, 4, strength, qp, true);
                        if (e % 2 == 0)
                            for (size_t c = 1; c < 3; ++c) smooth(r.planes[c].at(x / 2, y / 2), vertical ? 1 : cs, vertical ? cs : 1, 2, strength, cqp, false);
                    }
                }
        }
}

void make_half_planes(Reference& r) {
    const Plane& p = r.planes[0];
    std::vector<i16> row(static_cast<size_t>(p.stride) + 16);
    constexpr int kEdge = Plane::kPad - 8;  // the filter itself needs a few pixels more
    for (Plane& h : r.half) h = Plane(p.width, p.height);
    for (int y = -kEdge; y < p.height + kEdge; ++y)
        half_row(p.at(-kEdge, y), p.stride, r.half[0].at(-kEdge, y), r.half[1].at(-kEdge, y), r.half[2].at(-kEdge, y), p.width + 2 * kEdge, row.data());
}

int bits_of(int v) { return 2 * std::bit_width(static_cast<unsigned>(v > 0 ? 2 * v : -2 * v + 1)) - 1; }

// ---- One picture

class Coder {
public:
    Coder(const Nv12& in, int across, int down, int qp, const Reference* ref, Reference& out, BitWriter& bits)
        : in_(in), across_(across), down_(down), ref_(ref), out_(out), bits_(bits), qp_(qp), lambda_(std::max(1, static_cast<int>(std::lround(std::exp2((qp - 12) / 6.0))))),
          luma_intra_(qp, true), luma_inter_(qp, false), chroma_intra_(kChromaQp[static_cast<size_t>(qp)], true), chroma_inter_(kChromaQp[static_cast<size_t>(qp)], false) {}

    void run() {
        for (my_ = 0; my_ < down_; ++my_)
            for (mx_ = 0; mx_ < across_; ++mx_) {
                m_ = &block(mx_, my_);
                *m_ = {};
                load();
                macroblock();
            }
        if (skipped_) bits_.ue(skipped_);
    }

private:
    Macroblock& block(int x, int y) { return out_.blocks[static_cast<size_t>(y * across_ + x)]; }
    u8* recon(size_t plane) { return out_.planes[plane].at(plane ? 8 * mx_ : 16 * mx_, plane ? 8 * my_ : 16 * my_); }
    int stride(size_t plane) const { return out_.planes[plane].stride; }

    void load() {
        copy(in_.y + 16 * my_ * in_.stride + 16 * mx_, in_.stride, luma_.data(), 16, 16);
        const u8* c = in_.c + 8 * my_ * in_.stride + 16 * mx_;
        for (size_t y = 0; y < 8; ++y, c += in_.stride)
            for (size_t x = 0; x < 8; ++x) chroma_[0][8 * y + x] = c[2 * x], chroma_[1][8 * y + x] = c[2 * x + 1];
    }

    // How many coefficients the neighbours have decides which code table is best for this block (section 9.2.1).
    int context(int plane, int x, int y) {  // in 4x4 blocks inside this macroblock
        const int n = plane ? 2 : 4, base = plane ? 12 + 4 * plane : 0;
        const auto at = [&](const Macroblock& m, int bx, int by) { return int{m.coefficients[static_cast<size_t>(base + by * n + bx)]}; };
        const bool left = x > 0 || mx_ > 0, top = y > 0 || my_ > 0;
        const int a = !left ? 0 : x > 0 ? at(*m_, x - 1, y) : at(block(mx_ - 1, my_), n - 1, y);
        const int b = !top ? 0 : y > 0 ? at(*m_, x, y - 1) : at(block(mx_, my_ - 1), x, n - 1);
        return left && top ? (a + b + 1) >> 1 : a + b;
    }

    // Section 8.4.1.3: the middle one of three neighbours is usually close.
    Mv predict_mv() {
        const bool a = mx_ > 0, b = my_ > 0, c = b && mx_ + 1 < across_, d = a && b;
        std::array<const Macroblock*, 3> n{a ? &block(mx_ - 1, my_) : nullptr, b ? &block(mx_, my_ - 1) : nullptr,
                                           c ? &block(mx_ + 1, my_ - 1) : d ? &block(mx_ - 1, my_ - 1) : nullptr};
        if (!n[1] && !n[2] && n[0]) return n[0]->mv;
        const Macroblock* only = nullptr;
        int count = 0;
        for (const Macroblock* m : n)
            if (m && !m->intra()) only = m, ++count;
        if (count == 1) return only->mv;
        const auto middle = [&](int Mv::*k) {
            const auto v = [&](size_t i) { return n[i] ? n[i]->mv.*k : 0; };
            return std::max(std::min(v(0), v(1)), std::min(std::max(v(0), v(1)), v(2)));
        };
        return {middle(&Mv::x), middle(&Mv::y)};
    }
    Mv skip_mv(Mv predicted) {
        if (mx_ == 0 || my_ == 0) return {};
        for (const Macroblock* m : {&block(mx_ - 1, my_), &block(mx_, my_ - 1)})
            if (!m->intra() && m->mv == Mv{}) return {};
        return predicted;
    }

    bool allowed(Mv v) const {
        constexpr int kRoom = 4 * (Plane::kPad - 12);
        return v.x >= -64 * mx_ - kRoom && v.y >= -64 * my_ - kRoom && v.x <= 64 * (across_ - 1 - mx_) + kRoom && v.y <= 64 * (down_ - 1 - my_) + kRoom;
    }
    int mv_cost(Mv v, Mv p) const { return lambda_ * (bits_of(v.x - p.x) + bits_of(v.y - p.y)); }

    // Finds where this block came from. Starts at the best of a few good guesses, walks downhill a pixel at a time, then
    // looks between the pixels.
    Mv search(Mv predicted, int& cost) {
        Mv best{};
        cost = std::numeric_limits<int>::max();
        const auto whole = [&](Mv v) {
            v = {(v.x + 2) & ~3, (v.y + 2) & ~3};
            if (!allowed(v)) return false;
            const int s = ref_->planes[0].stride;
            const int c = sad16(luma_.data(), 16, ref_->planes[0].at(16 * mx_ + v.x / 4, 16 * my_ + v.y / 4), s) + mv_cost(v, predicted);
            if (c >= cost) return false;
            cost = c;
            best = v;
            return true;
        };
        whole({});
        whole(predicted);
        const auto old = static_cast<size_t>(my_ * across_ + mx_);
        if (mx_ > 0) whole(block(mx_ - 1, my_).mv);
        if (my_ > 0) whole(block(mx_, my_ - 1).mv);
        if (my_ > 0 && mx_ + 1 < across_) whole(block(mx_ + 1, my_ - 1).mv);
        whole(ref_->blocks[old].mv);
        if (mx_ + 1 < across_) whole(ref_->blocks[old + 1].mv);
        if (my_ + 1 < down_) whole(ref_->blocks[old + static_cast<size_t>(across_)].mv);
        for (const int step : {32, 16, 8})  // far, in case nothing nearby moved the same way
            for (bool better = true; better;) {
                better = false;
                const Mv c = best;
                for (const Mv d : {Mv{1, 0}, Mv{-1, 0}, Mv{0, 1}, Mv{0, -1}}) better |= whole({c.x + step * d.x, c.y + step * d.y});
                if (step > 8) break;
            }
        for (int round = 0; round < 24; ++round) {
            const Mv c = best;
            bool better = false;
            for (const Mv d : {Mv{4, 0}, Mv{-4, 0}, Mv{0, 4}, Mv{0, -4}}) better |= whole({c.x + d.x, c.y + d.y});
            if (!better) break;
        }

        std::array<u8, 256> scratch;
        const auto fine = [&](Mv v) {
            if (!allowed(v)) return;
            int s = 0;
            const u8* p = luma_from(*ref_, 16 * mx_, 16 * my_, v, scratch.data(), s);
            const int c = satd16(luma_.data(), 16, p, s) + mv_cost(v, predicted);
            if (c < cost) cost = c, best = v;
        };
        cost = std::numeric_limits<int>::max();
        fine(best);
        for (const int step : {2, 1}) {
            const Mv c = best;
            for (int y = -step; y <= step; y += step)
                for (int x = -step; x <= step; x += step)
                    if (x || y) fine({c.x + x, c.y + y});
        }
        fine(predicted);
        return best;
    }

    void macroblock() {
        int inter_cost = std::numeric_limits<int>::max();
        Mv predicted{}, moved{}, still{};
        if (ref_) {
            predicted = predict_mv();
            still = skip_mv(predicted);
            // Nothing changed? Then there is nothing to send, and nothing to search for.
            if (allowed(still)) {
                m_->type = Macroblock::inter;
                m_->mv = still;
                if (!inter_residual(true)) return skip();
            }
            moved = search(predicted, inter_cost);
        }
        int mode16 = 0;
        const int cost16 = best_intra16(mode16);
        std::array<u8, 256> pixels4;
        int cost4 = std::numeric_limits<int>::max();
        std::array<Block, 16> levels4;
        const int limit = std::min(cost16, inter_cost);
        if (!ref_ || cost16 < inter_cost + inter_cost / 4) cost4 = best_intra4(limit, levels4, pixels4);

        if (inter_cost <= std::min(cost16, cost4)) {
            m_->type = Macroblock::inter;
            m_->mv = moved;
            const int pattern = inter_residual(false);
            if (!pattern && moved == still) return skip();
            bits_.ue(skipped_);
            skipped_ = 0;
            bits_.ue(0);  // one motion for the whole block
            bits_.se(moved.x - predicted.x);
            bits_.se(moved.y - predicted.y);
            bits_.ue(tables::kInterCode[static_cast<size_t>(pattern)]);
            if (pattern) bits_.se(0);
            write_luma(pattern);
            write_chroma(pattern >> 4);
            return;
        }
        if (ref_) bits_.ue(skipped_), skipped_ = 0;
        m_->mv = {};
        if (cost4 < cost16) {
            m_->type = Macroblock::intra4;
            write_intra4(levels4, pixels4);
        } else {
            m_->type = Macroblock::intra16;
            write_intra16(mode16);
        }
    }

    void skip() {
        m_->type = Macroblock::skip;
        m_->coefficients = {};
        ++skipped_;
        ++kinds[Macroblock::skip];
    }

    // Predicts from the reference and codes what is left. Returns which parts have coefficients. With `peek`, gives up as
    // soon as anything is left, and the caller tries something else.
    int inter_residual(bool peek) {
        std::array<u8, 256> scratch;
        int s = 0;
        const u8* p = luma_from(*ref_, 16 * mx_, 16 * my_, m_->mv, scratch.data(), s);
        if (peek && sad16(luma_.data(), 16, p, s) > 256 * (2 + (1 << (qp_ / 6)) / 6)) return 47;
        int pattern = 0, isolated = 0;
        for (size_t eight = 0; eight < 4; ++eight) {
            int score = 0;
            bool any = false;
            for (size_t k = 4 * eight; k < 4 * eight + 4; ++k) {
                const int b = kOrder[k], x = 4 * (b & 3), y = 4 * (b >> 2);
                forward(&luma_[static_cast<size_t>(16 * y + x)], 16, p + y * s + x, s, levels_[static_cast<size_t>(b)]);
                has_[static_cast<size_t>(b)] = luma_inter_.quantise(levels_[static_cast<size_t>(b)]);
                if (has_[static_cast<size_t>(b)]) any = true, score += worth(levels_[static_cast<size_t>(b)]);
            }
            // A lone 1 in a corner costs more bits than anyone will notice. It is mostly sensor noise.
            if (any && score >= 4) pattern |= 1 << eight;
            isolated += score;
        }
        if (isolated < 6) pattern = 0;
        if (peek && pattern) return pattern;
        chroma_prediction(true);
        const int colour = chroma_residual(chroma_inter_, true);
        if (peek && colour) return colour << 4;
        copy(p, s, recon(0), stride(0), 16);
        for (size_t b = 0; b < 16; ++b) {
            const size_t eight = (b >> 3) * 2 + (b >> 1 & 1);
            if (!(pattern >> eight & 1)) has_[b] = false, levels_[b] = {};
            if (!has_[b]) continue;
            Block d = levels_[b];
            luma_inter_.restore(d);
            inverse(d, recon(0) + static_cast<int>(b >> 2) * 4 * stride(0) + static_cast<int>(b & 3) * 4, stride(0));
        }
        chroma_finish(chroma_inter_, colour);
        if (!peek) ++kinds[Macroblock::inter];
        return pattern | colour << 4;
    }
    static int worth(const Block& c) {
        static constexpr std::array<u8, 16> kWorth{3, 2, 2, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};  // by the zeros before it
        int score = 0;
        size_t zeros = 0;
        for (const u8 z : kZigzag) {
            if (!c[z]) ++zeros;
            else if (std::abs(c[z]) > 1) return 9;
            else score += kWorth[zeros], zeros = 0;
        }
        return score;
    }

    void write_luma(int pattern) {
        for (size_t k = 0; k < 16; ++k) {
            const size_t b = kOrder[k];
            m_->coefficients[b] = 0;
            if (pattern >> (k / 4) & 1) m_->coefficients[b] = static_cast<u8>(write_block(bits_, zigzag<16>(levels_[b]), context(0, static_cast<int>(b & 3), static_cast<int>(b >> 2))));
        }
    }

    // ---- Colour: the same for every kind of block

    void chroma_prediction(bool inter, int mode = 0) {
        for (size_t c = 0; c < 2; ++c) {
            if (inter) chroma_from(ref_->planes[c + 1], 8 * mx_, 8 * my_, m_->mv, chroma_pred_[c].data(), 8);
            else predict_block(out_.planes[c + 1], 8 * mx_, 8 * my_, 8, mode, chroma_pred_[c].data(), 8);
        }
    }
    int chroma_residual(const Quantiser& q, bool inter) {  // 0 nothing, 1 only averages, 2 everything
        int colour = 0;
        for (size_t c = 0; c < 2; ++c) {
            std::array<int, 4> d;
            int score = 0;
            bool any = false;
            for (size_t b = 0; b < 4; ++b) {
                const size_t at = 32 * (b >> 1) + 4 * (b & 1);
                Block& l = chroma_levels_[c][b];
                forward(&chroma_[c][at], 8, &chroma_pred_[c][at], 8, l);
                d[b] = l[0];
                l[0] = 0;
                if (q.quantise(l, 1)) any = true, score += worth(l);
            }
            const std::array<int, 4> t{d[0] + d[1] + d[2] + d[3], d[0] - d[1] + d[2] - d[3], d[0] + d[1] - d[2] - d[3], d[0] - d[1] - d[2] + d[3]};
            for (size_t b = 0; b < 4; ++b) {
                chroma_dc_[c][b] = static_cast<i16>(q.dc(t[b]));
                if (chroma_dc_[c][b]) colour = std::max(colour, 1);
            }
            if (any && (!inter || score >= 7)) colour = 2;
        }
        return colour;
    }
    void chroma_finish(const Quantiser& q, int colour) {
        for (size_t c = 0; c < 2; ++c) {
            const auto& f = chroma_dc_[c];
            const std::array<int, 4> t{f[0] + f[1] + f[2] + f[3], f[0] - f[1] + f[2] - f[3], f[0] + f[1] - f[2] - f[3], f[0] - f[1] - f[2] + f[3]};
            copy(chroma_pred_[c].data(), 8, recon(c + 1), stride(c + 1), 8);
            if (!colour) continue;
            for (size_t b = 0; b < 4; ++b) {
                Block d{};
                if (colour == 2) d = chroma_levels_[c][b], q.restore(d, 1);
                d[0] = static_cast<i16>((t[b] * q.down[0]) >> 1);
                inverse(d, recon(c + 1) + static_cast<int>(b >> 1) * 4 * stride(c + 1) + static_cast<int>(b & 1) * 4, stride(c + 1));
            }
        }
    }
    void write_chroma(int colour) {
        if (colour)
            for (const auto& dc : chroma_dc_) write_block(bits_, dc, -1);
        for (size_t c = 0; c < 2; ++c)
            for (size_t b = 0; b < 4; ++b) {
                u8& n = m_->coefficients[16 + 4 * c + b];
                n = 0;
                if (colour == 2) n = static_cast<u8>(write_block(bits_, zigzag<15>(chroma_levels_[c][b]), context(static_cast<int>(c) + 1, static_cast<int>(b & 1), static_cast<int>(b >> 1))));
            }
    }
    int best_chroma_mode() {
        int best = 2, cost = std::numeric_limits<int>::max();
        std::array<u8, 64> p;
        for (const int mode : {2, 0, 1, 3}) {
            if ((mode == 0 || mode == 3) && my_ == 0) continue;
            if ((mode == 1 || mode == 3) && mx_ == 0) continue;
            int sum = 0;
            for (size_t c = 0; c < 2; ++c) {
                predict_block(out_.planes[c + 1], 8 * mx_, 8 * my_, 8, mode, p.data(), 8);
                sum += satd8(chroma_[c].data(), 8, p.data(), 8);
            }
            if (sum < cost) cost = sum, best = mode;
        }
        return best;
    }

    // ---- Blocks predicted from their neighbours

    int best_intra16(int& best) {
        int cost = std::numeric_limits<int>::max();
        std::array<u8, 256> p;
        for (const int mode : {2, 0, 1, 3}) {
            if ((mode == 0 || mode == 3) && my_ == 0) continue;
            if ((mode == 1 || mode == 3) && mx_ == 0) continue;
            predict_block(out_.planes[0], 16 * mx_, 16 * my_, 16, mode, p.data(), 16);
            const int c = satd16(luma_.data(), 16, p.data(), 16) + lambda_ * (mode == 2 ? 3 : 5) + (ref_ ? lambda_ * 6 : 0);
            if (c < cost) cost = c, best = mode;
        }
        return cost;
    }

    void write_intra16(int mode) {
        ++kinds[Macroblock::intra16];
        u8* r = recon(0);
        const int s = stride(0);
        predict_block(out_.planes[0], 16 * mx_, 16 * my_, 16, mode, r, s);
        std::array<int, 16> dc;
        bool any = false;
        for (size_t b = 0; b < 16; ++b) {
            const int x = 4 * static_cast<int>(b & 3), y = 4 * static_cast<int>(b >> 2);
            forward(&luma_[static_cast<size_t>(16 * y + x)], 16, r + y * s + x, s, levels_[b]);
            dc[b] = levels_[b][0];
            levels_[b][0] = 0;
            any |= luma_intra_.quantise(levels_[b], 1);
        }
        hadamard(dc);
        Block dc_levels;
        for (size_t b = 0; b < 16; ++b) dc_levels[b] = static_cast<i16>(luma_intra_.dc(dc[b] / 2)), dc[b] = dc_levels[b];
        hadamard(dc);
        for (size_t b = 0; b < 16; ++b) {
            Block d{};
            if (any) d = levels_[b], luma_intra_.restore(d, 1);
            d[0] = static_cast<i16>((dc[b] * luma_intra_.down[0] + 2) >> 2);
            inverse(d, r + static_cast<int>(b >> 2) * 4 * s + static_cast<int>(b & 3) * 4, s);
        }
        const int cmode = best_chroma_mode();
        chroma_prediction(false, cmode);
        const int colour = chroma_residual(chroma_intra_, false);
        chroma_finish(chroma_intra_, colour);

        bits_.ue(static_cast<std::uint32_t>(1 + mode + 4 * colour + (any ? 12 : 0) + (ref_ ? 5 : 0)));
        bits_.ue(kChromaMode[static_cast<size_t>(cmode)]);
        bits_.se(0);
        write_block(bits_, zigzag<16>(dc_levels), context(0, 0, 0));
        for (const u8 b : kOrder) {
            m_->coefficients[b] = 0;
            if (any) m_->coefficients[b] = static_cast<u8>(write_block(bits_, zigzag<15>(levels_[b]), context(0, b & 3, b >> 2)));
        }
        write_chroma(colour);
    }

    int likely_mode(int x, int y) {  // section 8.3.1.1
        const auto mode = [&](const Macroblock& m, int b) { return m.type == Macroblock::intra4 ? int{m.modes[static_cast<size_t>(b)]} : 2; };
        if ((x == 0 && mx_ == 0) || (y == 0 && my_ == 0)) return 2;
        const int a = x ? int{m_->modes[static_cast<size_t>(4 * y + x - 1)]} : mode(block(mx_ - 1, my_), 4 * y + 3);
        const int b = y ? int{m_->modes[static_cast<size_t>(4 * y - 4 + x)]} : mode(block(mx_, my_ - 1), 12 + x);
        return std::min(a, b);
    }

    // Each 4x4 block is predicted from the finished ones around it, so they must be coded one after another. The result
    // stays in the picture and is kept only if this turns out to be the best way.
    int best_intra4(int limit, std::array<Block, 16>& levels, std::array<u8, 256>& pixels) {
        int total = lambda_ * (ref_ ? 10 : 4);
        const int s = stride(0);
        m_->type = Macroblock::intra4;
        for (const u8 b : kOrder) {
            const int bx = b & 3, by = b >> 2;
            u8* r = recon(0) + 4 * by * s + 4 * bx;
            const bool top = by > 0 || my_ > 0, left = bx > 0 || mx_ > 0;
            // The four pixels above and to the right may not be coded yet.
            const bool right = by == 0 ? my_ > 0 && (bx < 3 || mx_ + 1 < across_) : bx == 0 || bx == 2 || (bx == 1 && by == 2);
            std::array<int, 13> e{};
            for (int i = 0; i < 4; ++i) {
                if (left) e[static_cast<size_t>(3 - i)] = r[i * s - 1];
                if (top) e[static_cast<size_t>(5 + i)] = r[i - s], e[static_cast<size_t>(9 + i)] = r[(right ? 4 + i : 3) - s];
            }
            if (top && left) e[4] = r[-s - 1];
            const int likely = likely_mode(bx, by);
            int best = 2, cost = std::numeric_limits<int>::max();
            std::array<u8, 16> p, chosen{};
            const u8* source = &luma_[static_cast<size_t>(64 * by + 4 * bx)];
            for (int mode = 0; mode < 9; ++mode) {
                if (!top && (mode == 0 || mode == 3 || mode == 7)) continue;
                if (!left && (mode == 1 || mode == 8)) continue;
                if (!(top && left) && mode >= 4 && mode <= 6) continue;
                predict_4x4(e, mode, top, left, p.data(), 4);
                const int c = plain::satd4(source, 16, p.data(), 4) + lambda_ * (mode == likely ? 1 : 4);
                if (c < cost) cost = c, best = mode, chosen = p;
            }
            total += cost;
            if (total >= limit) return std::numeric_limits<int>::max();
            m_->modes[b] = static_cast<u8>(best);
            Block& l = levels[b];
            forward(source, 16, chosen.data(), 4, l);
            copy(chosen.data(), 4, r, s, 4);
            if (luma_intra_.quantise(l)) {
                Block d = l;
                luma_intra_.restore(d);
                inverse(d, r, s);
            }
        }
        copy(recon(0), s, pixels.data(), 16, 16);
        return total;
    }

    void write_intra4(const std::array<Block, 16>& levels, const std::array<u8, 256>& pixels) {
        ++kinds[Macroblock::intra4];
        levels_ = levels;
        copy(pixels.data(), 16, recon(0), stride(0), 16);
        const int cmode = best_chroma_mode();
        chroma_prediction(false, cmode);
        const int colour = chroma_residual(chroma_intra_, false);
        chroma_finish(chroma_intra_, colour);
        int pattern = colour << 4;
        for (size_t k = 0; k < 16; ++k)
            for (const i16 v : levels_[kOrder[k]])
                if (v) pattern |= 1 << (k / 4);

        bits_.ue(ref_ ? 5 : 0);
        for (const u8 b : kOrder) {
            const int mode = m_->modes[b], likely = likely_mode(b & 3, b >> 2);
            if (mode == likely) bits_.put(1, 1);
            else bits_.put(static_cast<std::uint32_t>(mode < likely ? mode : mode - 1), 4);
        }
        bits_.ue(kChromaMode[static_cast<size_t>(cmode)]);
        bits_.ue(tables::kIntraCode[static_cast<size_t>(pattern)]);
        if (pattern) bits_.se(0);
        write_luma(pattern);
        write_chroma(colour);
    }

public:
    std::array<int, 4> kinds{};

private:
    const Nv12& in_;
    int across_, down_, mx_ = 0, my_ = 0;
    const Reference* ref_;
    Reference& out_;
    BitWriter& bits_;
    int qp_, lambda_;  // lambda: how much visible error one bit is worth
    Quantiser luma_intra_, luma_inter_, chroma_intra_, chroma_inter_;
    Macroblock* m_ = nullptr;
    std::uint32_t skipped_ = 0;
    std::array<u8, 256> luma_{};
    std::array<std::array<u8, 64>, 2> chroma_{}, chroma_pred_{};
    std::array<Block, 16> levels_{};
    std::array<bool, 16> has_{};
    std::array<std::array<Block, 4>, 2> chroma_levels_{};
    std::array<std::array<i16, 4>, 2> chroma_dc_{};
};

// Section 7.4.1: 00 00 0x may not appear in the data, because it marks the start of a unit.
void append_unit(std::vector<u8>& out, u8 header, const std::vector<u8>& body) {
    out.insert(out.end(), {0, 0, 0, 1, header});
    int zeros = 0;
    for (const u8 b : body) {
        if (zeros == 2 && b <= 3) out.push_back(3), zeros = 0;
        out.push_back(b);
        zeros = b ? 0 : zeros + 1;
    }
}

constexpr int kFrameNumBits = 8;

}  // namespace

void Plane::extend() {
    const auto pad = static_cast<size_t>(kPad), line = static_cast<size_t>(stride);
    for (int y = 0; y < height; ++y) {
        std::memset(at(-kPad, y), *at(0, y), pad);
        std::memset(at(width, y), *at(width - 1, y), pad);
    }
    for (int y = 1; y <= kPad; ++y) {
        std::memcpy(at(-kPad, -y), at(-kPad, 0), line);
        std::memcpy(at(-kPad, height - 1 + y), at(-kPad, height - 1), line);
    }
}

Encoder::Encoder(int width, int height, int rate) : width_(width), height_(height), across_((width + 15) / 16), down_((height + 15) / 16), rate_(rate) {}

const Reference* Encoder::find(std::uint32_t number) const {
    for (const auto& r : history_)
        if (r->number == number) return r.get();
    return nullptr;
}

std::vector<u8> Encoder::headers() const {
    BitWriter sps;
    sps.put(66, 8);     // baseline
    sps.put(0xC0, 8);   // and constrained baseline
    sps.put(40, 8);     // level 4.0: room for 16 references
    sps.ue(0);
    sps.ue(kFrameNumBits - 4);
    sps.ue(2);          // pictures are shown in the order they are sent
    sps.ue(kReferences);
    sps.put(1, 1);      // frame numbers may be missing: a lost picture is not repeated
    sps.ue(static_cast<std::uint32_t>(across_ - 1));
    sps.ue(static_cast<std::uint32_t>(down_ - 1));
    sps.put(0b11, 2);   // whole frames, 8x8 inference
    const bool crop = across_ * 16 != width_ || down_ * 16 != height_;
    sps.put(crop, 1);
    if (crop) {
        sps.ue(0);
        sps.ue(static_cast<std::uint32_t>((across_ * 16 - width_) / 2));
        sps.ue(0);
        sps.ue(static_cast<std::uint32_t>((down_ * 16 - height_) / 2));
    }
    sps.put(1, 1);      // extra information:
    sps.put(0b00, 2);
    sps.put(1, 1);      //   colours: limited range, sRGB primaries, BT.601 matrix
    sps.put(5, 3);
    sps.put(0, 1);
    sps.put(1, 1);
    sps.put(1, 8);
    sps.put(13, 8);
    sps.put(6, 8);
    sps.put(0, 1);
    sps.put(1, 1);      //   timing
    sps.put(1, 32);
    sps.put(static_cast<std::uint32_t>(2 * rate_), 32);
    sps.put(0, 1);
    sps.put(0b000, 3);
    sps.put(1, 1);      //   nothing is reordered, so a decoder can show each picture at once
    sps.put(1, 1);
    sps.ue(0);
    sps.ue(0);
    sps.ue(10);
    sps.ue(10);
    sps.ue(0);
    sps.ue(kReferences);
    sps.finish();

    BitWriter pps;
    pps.ue(0);
    pps.ue(0);
    pps.put(0b00, 2);
    pps.ue(0);
    pps.ue(0);          // one reference per picture
    pps.ue(0);
    pps.put(0, 1);
    pps.put(0, 2);
    pps.se(0);
    pps.se(0);
    pps.se(0);
    pps.put(0b000, 3);
    pps.finish();

    std::vector<u8> out;
    append_unit(out, 0x67, sps.bytes());
    append_unit(out, 0x68, pps.bytes());
    return out;
}

Picture Encoder::encode(const Nv12& in, int qp, std::optional<std::uint32_t> reference) {
    const Reference* ref = reference ? find(*reference) : nullptr;
    Picture p;
    p.key = !ref;
    p.qp = qp = std::clamp(qp, 10, 51);
    p.number = next_;
    p.reference = ref ? ref->number : next_;

    auto out = std::make_shared<Reference>();
    out->number = next_;
    out->frame_num = p.key ? 0 : frame_num_;
    out->idr = p.key ? idr_ + 1 : idr_;
    out->planes = {Plane(across_ * 16, down_ * 16), Plane(across_ * 8, down_ * 8), Plane(across_ * 8, down_ * 8)};
    out->blocks.resize(static_cast<size_t>(across_ * down_));

    BitWriter bits;  // slice header, section 7.3.3
    constexpr std::uint32_t kMask = (1U << kFrameNumBits) - 1;
    bits.ue(0);
    bits.ue(p.key ? 7 : 5);
    bits.ue(0);
    bits.put(out->frame_num & kMask, kFrameNumBits);
    if (p.key) bits.ue(out->idr & 1);
    if (!p.key) {
        bits.put(0, 1);
        const std::uint32_t back = out->frame_num - ref->frame_num;
        bits.put(back != 1, 1);
        if (back != 1) bits.ue(0), bits.ue(back - 1), bits.ue(3);  // "use the one this many back"
        bits.put(0, 1);
    } else bits.put(0b00, 2);
    bits.se(qp - 26);

    Coder coder(in, across_, down_, qp, ref, *out, bits);
    coder.run();
    p.kinds = coder.kinds;
    bits.finish();

    smooth_picture(*out, across_, down_, qp);
    if (p.key) p.bytes = headers();
    append_unit(p.bytes, p.key ? 0x65 : 0x41, bits.bytes());
    p.decoded = std::move(out);
    return p;
}

void Encoder::accept(const Picture& p) {
    if (p.key) history_.clear(), frame_num_ = 0, ++idr_;
    for (Plane& plane : p.decoded->planes) plane.extend();
    make_half_planes(*p.decoded);
    history_.push_back(p.decoded);
    if (history_.size() > kReferences) history_.erase(history_.begin());
    ++frame_num_;
    ++next_;
}

}  // namespace fl
