// Writing H.264's variable-length codes: common values get short codes. Table numbers refer to the H.264 standard.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace fl {

class BitWriter {
public:
    void put(std::uint32_t value, int bits) {
        held_ = held_ << bits | value;
        count_ += bits;
        while (count_ >= 8) {
            count_ -= 8;
            bytes_.push_back(static_cast<std::uint8_t>(held_ >> count_));
        }
    }
    void ue(std::uint32_t v) {  // Exp-Golomb: n zeros, then n + 1 bits
        const int n = std::bit_width(v + 1) - 1;
        put(0, n);
        put(v + 1, n + 1);
    }
    void se(int v) { ue(v > 0 ? static_cast<std::uint32_t>(2 * v - 1) : static_cast<std::uint32_t>(-2 * v)); }
    void finish() {  // a 1, then zeros up to a whole byte
        put(1, 1);
        if (count_) put(0, 8 - count_);
    }
    size_t bits() const { return bytes_.size() * 8 + static_cast<size_t>(count_); }
    const std::vector<std::uint8_t>& bytes() const { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_;
    std::uint64_t held_ = 0;
    int count_ = 0;
};

struct Code {
    std::uint8_t length, value;
};

namespace tables {

template <size_t Rows, size_t Columns>
using Table = std::array<std::array<std::uint8_t, Columns>, Rows>;

// Table 9-5, how many coefficients and how many of them are trailing ones. [context][ones][coefficients]
inline constexpr std::array<Table<4, 17>, 3> kTokenLength{{
    {{{1, 6, 8, 9, 10, 11, 13, 13, 13, 14, 14, 15, 15, 16, 16, 16, 16},
      {0, 2, 6, 8, 9, 10, 11, 13, 13, 14, 14, 15, 15, 15, 16, 16, 16},
      {0, 0, 3, 7, 8, 9, 10, 11, 13, 13, 14, 14, 15, 15, 16, 16, 16},
      {0, 0, 0, 5, 6, 7, 8, 9, 10, 11, 13, 14, 14, 15, 15, 16, 16}}},
    {{{2, 6, 6, 7, 8, 8, 9, 11, 11, 12, 12, 12, 13, 13, 13, 14, 14},
      {0, 2, 5, 6, 6, 7, 8, 9, 11, 11, 12, 12, 13, 13, 14, 14, 14},
      {0, 0, 3, 6, 6, 7, 8, 9, 11, 11, 12, 12, 13, 13, 13, 14, 14},
      {0, 0, 0, 4, 4, 5, 6, 6, 7, 9, 11, 11, 12, 13, 13, 13, 14}}},
    {{{4, 6, 6, 6, 7, 7, 7, 7, 8, 8, 9, 9, 9, 10, 10, 10, 10},
      {0, 4, 5, 5, 5, 5, 6, 6, 7, 8, 8, 9, 9, 9, 10, 10, 10},
      {0, 0, 4, 5, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 10},
      {0, 0, 0, 4, 4, 4, 4, 4, 5, 6, 7, 8, 8, 9, 10, 10, 10}}},
}};
inline constexpr std::array<Table<4, 17>, 3> kTokenCode{{
    {{{1, 5, 7, 7, 7, 7, 15, 11, 8, 15, 11, 15, 11, 15, 11, 7, 4},
      {0, 1, 4, 6, 6, 6, 6, 14, 10, 14, 10, 14, 10, 1, 14, 10, 6},
      {0, 0, 1, 5, 5, 5, 5, 5, 13, 9, 13, 9, 13, 9, 13, 9, 5},
      {0, 0, 0, 3, 3, 4, 4, 4, 4, 4, 12, 12, 8, 12, 8, 12, 8}}},
    {{{3, 11, 7, 7, 7, 4, 7, 15, 11, 15, 11, 8, 15, 11, 7, 9, 7},
      {0, 2, 7, 10, 6, 6, 6, 6, 14, 10, 14, 10, 14, 10, 11, 8, 6},
      {0, 0, 3, 9, 5, 5, 5, 5, 13, 9, 13, 9, 13, 9, 6, 10, 5},
      {0, 0, 0, 5, 4, 6, 8, 4, 4, 4, 12, 8, 12, 12, 8, 1, 4}}},
    {{{15, 15, 11, 8, 15, 11, 9, 8, 15, 11, 15, 11, 8, 13, 9, 5, 1},
      {0, 14, 15, 12, 10, 8, 14, 10, 14, 14, 10, 14, 10, 7, 12, 8, 4},
      {0, 0, 13, 14, 11, 9, 13, 9, 13, 10, 13, 9, 13, 9, 11, 7, 3},
      {0, 0, 0, 12, 11, 10, 9, 8, 13, 12, 12, 12, 8, 12, 10, 6, 2}}},
}};
inline constexpr Table<4, 5> kChromaTokenLength{{{2, 6, 6, 6, 6}, {0, 1, 6, 7, 8}, {0, 0, 3, 7, 8}, {0, 0, 0, 6, 7}}};
inline constexpr Table<4, 5> kChromaTokenCode{{{1, 7, 4, 3, 2}, {0, 1, 6, 3, 3}, {0, 0, 1, 2, 2}, {0, 0, 0, 5, 0}}};

// Tables 9-7 and 9-8, zeros before the last coefficient. [coefficients - 1][zeros]
inline constexpr Table<15, 16> kZerosLength{{{1, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 9},
                                             {3, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 6, 6, 6, 6},
                                             {4, 3, 3, 3, 4, 4, 3, 3, 4, 5, 5, 6, 5, 6},
                                             {5, 3, 4, 4, 3, 3, 3, 4, 3, 4, 5, 5, 5},
                                             {4, 4, 4, 3, 3, 3, 3, 3, 4, 5, 4, 5},
                                             {6, 5, 3, 3, 3, 3, 3, 3, 4, 3, 6},
                                             {6, 5, 3, 3, 3, 2, 3, 4, 3, 6},
                                             {6, 4, 5, 3, 2, 2, 3, 3, 6},
                                             {6, 6, 4, 2, 2, 3, 2, 5},
                                             {5, 5, 3, 2, 2, 2, 4},
                                             {4, 4, 3, 3, 1, 3},
                                             {4, 4, 2, 1, 3},
                                             {3, 3, 1, 2},
                                             {2, 2, 1},
                                             {1, 1}}};
inline constexpr Table<15, 16> kZerosCode{{{1, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 1},
                                           {7, 6, 5, 4, 3, 5, 4, 3, 2, 3, 2, 3, 2, 1, 0},
                                           {5, 7, 6, 5, 4, 3, 4, 3, 2, 3, 2, 1, 1, 0},
                                           {3, 7, 5, 4, 6, 5, 4, 3, 3, 2, 2, 1, 0},
                                           {5, 4, 3, 7, 6, 5, 4, 3, 2, 1, 1, 0},
                                           {1, 1, 7, 6, 5, 4, 3, 2, 1, 1, 0},
                                           {1, 1, 5, 4, 3, 3, 2, 1, 1, 0},
                                           {1, 1, 1, 3, 3, 2, 2, 1, 0},
                                           {1, 0, 1, 3, 2, 1, 1, 1},
                                           {1, 0, 1, 3, 2, 1, 1},
                                           {0, 1, 1, 2, 1, 3},
                                           {0, 1, 1, 1, 1},
                                           {0, 1, 1, 1},
                                           {0, 1, 1},
                                           {0, 1}}};
inline constexpr Table<3, 4> kChromaZerosLength{{{1, 2, 3, 3}, {1, 2, 2}, {1, 1}}};
inline constexpr Table<3, 4> kChromaZerosCode{{{1, 1, 1, 0}, {1, 1, 0}, {1, 0}}};

// Table 9-10, zeros just before one coefficient. [min(zeros left, 7) - 1][run]
inline constexpr Table<7, 15> kRunLength{{{1, 1}, {1, 2, 2}, {2, 2, 2, 2}, {2, 2, 2, 3, 3}, {2, 2, 3, 3, 3, 3}, {2, 3, 3, 3, 3, 3, 3},
                                          {3, 3, 3, 3, 3, 3, 3, 4, 5, 6, 7, 8, 9, 10, 11}}};
inline constexpr Table<7, 15> kRunCode{{{1, 0}, {1, 1, 0}, {3, 2, 1, 0}, {3, 2, 1, 1, 0}, {3, 2, 3, 2, 1, 0}, {3, 0, 1, 3, 2, 5, 4},
                                        {7, 6, 5, 4, 3, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1}}};

// Table 9-4: which blocks have coefficients, from code number to pattern. The writer needs the other way round.
inline constexpr std::array<std::uint8_t, 48> kIntraPattern{47, 31, 15, 0, 23, 27, 29, 30, 7, 11, 13, 14, 39, 43, 45, 46, 16, 3, 5, 10, 12, 19, 21, 26,
                                                            28, 35, 37, 42, 44, 1, 2, 4, 8, 17, 18, 20, 24, 6, 9, 22, 25, 32, 33, 34, 36, 40, 38, 41};
inline constexpr std::array<std::uint8_t, 48> kInterPattern{0, 16, 1, 2, 4, 8, 32, 3, 5, 10, 12, 15, 47, 7, 11, 13, 14, 6, 9, 31, 35, 37, 42, 44,
                                                            33, 34, 36, 40, 39, 43, 45, 46, 17, 18, 20, 24, 19, 21, 26, 28, 23, 27, 29, 30, 22, 25, 38, 41};
constexpr std::array<std::uint8_t, 48> inverse(const std::array<std::uint8_t, 48>& t) {
    std::array<std::uint8_t, 48> r{};
    for (std::uint8_t i = 0; i < 48; ++i) r[t[i]] = i;
    return r;
}
inline constexpr auto kIntraCode = inverse(kIntraPattern), kInterCode = inverse(kInterPattern);

}  // namespace tables

// One block of coefficients, in zigzag order (section 9.2). `context` is how busy the neighbours are, -1 for chroma DC.
// Returns the number of coefficients that are not zero.
template <size_t N>
int write_block(BitWriter& out, const std::array<std::int16_t, N>& c, int context) {
    std::array<int, 16> level{}, run{};
    int total = 0, zeros = 0, ones = 0, gap = 0;
    bool counting = true;
    for (size_t i = N; i-- > 0;) {
        if (!c[i]) {
            if (total) ++gap;
            continue;
        }
        const auto t = static_cast<size_t>(total);
        if (total) run[t - 1] = gap, zeros += gap;
        gap = 0;
        level[t] = c[i];
        counting = counting && std::abs(c[i]) == 1 && ones < 3;
        ones += counting;
        ++total;
    }
    if (total) run[static_cast<size_t>(total - 1)] = gap, zeros += gap;

    const auto t = static_cast<size_t>(total), o = static_cast<size_t>(ones);
    if (context < 0) out.put(tables::kChromaTokenCode[o][std::min<size_t>(t, 4)], tables::kChromaTokenLength[o][std::min<size_t>(t, 4)]);
    else if (context >= 8) out.put(total ? static_cast<std::uint32_t>((total - 1) << 2 | ones) : 3, 6);
    else {
        const size_t k = context < 2 ? 0 : context < 4 ? 1 : 2;
        out.put(tables::kTokenCode[k][o][t], tables::kTokenLength[k][o][t]);
    }
    if (!total) return 0;

    for (size_t i = 0; i < o; ++i) out.put(level[i] < 0, 1);
    int suffix = total > 10 && ones < 3;
    for (size_t i = o; i < t; ++i) {
        int code = level[i] > 0 ? 2 * level[i] - 2 : -2 * level[i] - 1;
        if (i == o && ones < 3) code -= 2;  // it cannot be +-1, or it would have been a trailing one
        if (suffix == 0 && code < 14) out.put(1, code + 1);
        else if (suffix == 0 && code < 30) out.put(1, 15), out.put(static_cast<std::uint32_t>(code - 14), 4);
        else if (suffix > 0 && code < 15 << suffix) {
            out.put(1, (code >> suffix) + 1);
            out.put(static_cast<std::uint32_t>(code & ((1 << suffix) - 1)), suffix);
        } else out.put(1, 16), out.put(static_cast<std::uint32_t>(code - (suffix ? 15 << suffix : 30)), 12);
        if (suffix == 0) suffix = 1;
        if (std::abs(level[i]) > 3 << (suffix - 1) && suffix < 6) ++suffix;
    }
    if (t < N) {
        const auto z = static_cast<size_t>(zeros);
        if constexpr (N == 4) out.put(tables::kChromaZerosCode[t - 1][z], tables::kChromaZerosLength[t - 1][z]);
        else out.put(tables::kZerosCode[t - 1][z], tables::kZerosLength[t - 1][z]);
    }
    for (size_t i = 0; i + 1 < t && zeros > 0; ++i) {
        const auto left = static_cast<size_t>(std::min(zeros, 7) - 1), r = static_cast<size_t>(run[i]);
        out.put(tables::kRunCode[left][r], tables::kRunLength[left][r]);
        zeros -= run[i];
    }
    return total;
}

}  // namespace fl
