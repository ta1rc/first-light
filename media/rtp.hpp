// The packets on the wire: RTP with H.264 inside (RFC 3550, RFC 6184), and RTCP feedback (RFC 4585).
// Everything that parses takes bytes from a stranger, so nothing is read before its length is checked.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace fl {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;

inline void put16(Bytes& b, std::uint32_t v) { b.push_back(static_cast<std::uint8_t>(v >> 8)), b.push_back(static_cast<std::uint8_t>(v)); }
inline void put32(Bytes& b, std::uint32_t v) { put16(b, v >> 16), put16(b, v & 0xFFFF); }
inline std::uint16_t get16(View b, size_t at) { return static_cast<std::uint16_t>(b[at] << 8 | b[at + 1]); }
inline std::uint32_t get32(View b, size_t at) { return static_cast<std::uint32_t>(get16(b, at)) << 16 | get16(b, at + 2); }

// Sequence numbers wrap round at 65536. This finds the full number closest to one already known.
inline std::int64_t unwrap(std::uint16_t v, std::int64_t near) { return near + static_cast<std::int16_t>(static_cast<std::uint16_t>(v - static_cast<std::uint16_t>(near))); }

inline constexpr std::uint8_t kVideoType = 96, kParityType = 127;
inline constexpr size_t kPayload = 1150;  // with headers this fits any network without being cut up

// What a First Light viewer needs beyond the video itself. It travels in an RTP header extension, which other phones skip.
struct Label {
    std::uint16_t picture = 0, reference = 0;
    std::uint16_t frame = 0;                // the sensor's own count
    std::uint16_t wait = 0, encode = 0;     // tenths of a millisecond: light to encoder, and in the encoder
    std::uint8_t qp = 0;
    bool key = false, again = false;        // again: sent a second time
    bool first = false;                     // of its picture
    std::uint32_t sent_us = 0;
};

struct Rtp {
    std::uint16_t number = 0;
    std::uint32_t time = 0;  // 90 kHz
    std::uint32_t source = 0;
    bool last = false;       // of its picture
    std::uint8_t type = kVideoType;
    std::optional<Label> label;
    Bytes payload;
};

inline Bytes write(const Rtp& p) {
    Bytes b;
    b.reserve(p.payload.size() + 40);
    b.push_back(p.label ? 0x90 : 0x80);
    b.push_back(static_cast<std::uint8_t>(p.last << 7 | p.type));
    put16(b, p.number);
    put32(b, p.time);
    put32(b, p.source);
    if (const auto& l = p.label) {
        put16(b, 0xBEDE);
        put16(b, 5);
        b.push_back(1 << 4 | 15);  // extension 1, 16 bytes
        put16(b, l->picture), put16(b, l->reference), put16(b, l->frame), put16(b, l->wait), put16(b, l->encode);
        b.push_back(l->qp);
        b.push_back(static_cast<std::uint8_t>(l->key | l->again << 1 | l->first << 2));
        put32(b, l->sent_us);
        b.insert(b.end(), 3, 0);
    }
    b.insert(b.end(), p.payload.begin(), p.payload.end());
    return b;
}

inline std::optional<Rtp> read_rtp(View b) {
    if (b.size() < 12 || b[0] >> 6 != 2) return std::nullopt;
    Rtp p{get16(b, 2), get32(b, 4), get32(b, 8), b[1] >> 7 != 0, static_cast<std::uint8_t>(b[1] & 127), std::nullopt, {}};
    size_t at = 12 + 4 * size_t{b[0] & 15U}, end = b.size();
    if (b[0] >> 5 & 1) {  // padding: the last byte says how much
        if (b[end - 1] == 0 || b[end - 1] > end - 12) return std::nullopt;
        end -= b[end - 1];
    }
    if (b[0] >> 4 & 1) {
        if (at + 4 > end) return std::nullopt;
        const size_t words = get16(b, at + 2), from = at + 4, to = from + 4 * words;
        if (to > end) return std::nullopt;
        if (get16(b, at) == 0xBEDE)
            for (size_t i = from; i < to;) {
                const std::uint8_t id = b[i] >> 4;
                const size_t length = (b[i] & 15U) + 1;
                if (id == 0) { ++i; continue; }
                if (id == 15 || i + 1 + length > to) break;
                if (id == 1 && length == 16)
                    p.label = Label{get16(b, i + 1), get16(b, i + 3), get16(b, i + 5), get16(b, i + 7), get16(b, i + 9), b[i + 11],
                                    (b[i + 12] & 1) != 0, (b[i + 12] & 2) != 0, (b[i + 12] & 4) != 0, get32(b, i + 13)};
                i += 1 + length;
            }
        at = to;
    }
    if (at >= end) return std::nullopt;
    p.payload.assign(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(end));
    return p;
}

// Cuts a picture (with start codes) into payloads that fit in packets. Small units travel whole, large ones in pieces.
inline std::vector<Bytes> split(View picture) {
    std::vector<Bytes> out;
    for (size_t at = 0; at + 4 < picture.size();) {
        size_t end = at + 4;
        while (end < picture.size() && !(end + 4 <= picture.size() && picture[end] == 0 && picture[end + 1] == 0 && picture[end + 2] == 0 && picture[end + 3] == 1)) ++end;
        const View unit = picture.subspan(at + 4, end - at - 4);
        at = end;
        if (unit.size() <= kPayload) {
            out.emplace_back(unit.begin(), unit.end());
            continue;
        }
        for (size_t from = 1; from < unit.size();) {
            const size_t n = std::min(kPayload - 2, unit.size() - from);
            Bytes& piece = out.emplace_back();
            piece.push_back((unit[0] & 0xE0) | 28);
            piece.push_back(static_cast<std::uint8_t>((from == 1) << 7 | (from + n == unit.size()) << 6 | (unit[0] & 31)));
            piece.insert(piece.end(), unit.begin() + static_cast<std::ptrdiff_t>(from), unit.begin() + static_cast<std::ptrdiff_t>(from + n));
            from += n;
        }
    }
    return out;
}

// The reverse, one payload at a time. Returns false if the payload makes no sense.
inline bool join(View p, Bytes& picture) {
    const auto start = [&](std::uint8_t header) { picture.insert(picture.end(), {0, 0, 0, 1, header}); };
    const std::uint8_t type = p.empty() ? 0 : p[0] & 31;
    if (type >= 1 && type <= 23) {
        start(p[0]);
        picture.insert(picture.end(), p.begin() + 1, p.end());
    } else if (type == 24) {  // several small units in one packet; other phones send these
        for (size_t at = 1; at < p.size();) {
            if (at + 2 > p.size()) return false;
            const size_t n = get16(p, at);
            if (n == 0 || at + 2 + n > p.size()) return false;
            start(p[at + 2]);
            picture.insert(picture.end(), p.begin() + static_cast<std::ptrdiff_t>(at + 3), p.begin() + static_cast<std::ptrdiff_t>(at + 2 + n));
            at += 2 + n;
        }
    } else if (type == 28 && p.size() > 2) {
        if (p[1] >> 7) start((p[0] & 0xE0) | (p[1] & 31));
        picture.insert(picture.end(), p.begin() + 2, p.end());
    } else return false;
    return true;
}

// ---- Spare packets. One is the exclusive-or of several others, so any one of those can be rebuilt without asking.

struct Parity {
    std::uint8_t count = 0, step = 1, offset = 0;  // covers packets offset, offset + step, ... of a picture with `count` packets
    std::uint16_t size = 0;                         // of all their sizes, exclusive-or
    Bytes sum;
    void add(View payload) {
        size ^= static_cast<std::uint16_t>(payload.size());
        if (sum.size() < payload.size()) sum.resize(payload.size());
        for (size_t i = 0; i < payload.size(); ++i) sum[i] ^= payload[i];
    }
};
inline Bytes write(const Parity& p) {
    Bytes b{p.count, p.step, p.offset, 0};
    put16(b, p.size);
    b.insert(b.end(), p.sum.begin(), p.sum.end());
    return b;
}
inline std::optional<Parity> read_parity(View b) {
    if (b.size() < 7 || b[0] == 0 || b[1] == 0 || b[2] >= b[1] || b[2] >= b[0]) return std::nullopt;
    return Parity{b[0], b[1], b[2], get16(b, 4), Bytes(b.begin() + 6, b.end())};
}

// ---- Feedback, from the viewer to the camera

struct Nack {  // "send these again"
    std::vector<std::uint16_t> numbers;
};
struct KeyRequest {};  // "I am lost, start again" (PLI). All that ordinary phones can say.
struct Report {        // what a First Light viewer says instead, many times a second
    std::uint16_t good = 0;       // the newest picture it could show
    std::uint16_t newest = 0;     // the newest picture it has seen any part of
    bool any = false, broken = false;  // broken: something after `good` is gone for good
    std::uint16_t kbps = 0;       // what arrived lately
    std::uint16_t queue_ms = 0;   // how much longer packets take now than at the best of times
    std::uint8_t loss = 0;        // of 255
    std::uint16_t stamp = 0;      // the viewer's clock; the camera sends it straight back
};
struct Echo {  // from the camera to the viewer, to measure the round trip
    std::uint16_t stamp;
};
using Feedback = std::variant<Nack, KeyRequest, Report, Echo>;

inline Bytes write(const Feedback& f, std::uint32_t me, std::uint32_t them) {
    Bytes b;
    const auto head = [&](std::uint8_t format, std::uint8_t type, size_t extra) {
        // RFC 3550 wants every RTCP packet to begin with a report. An empty one will do.
        b.push_back(0x80), b.push_back(201), put16(b, 1), put32(b, me);
        b.push_back(0x80 | format), b.push_back(type), put16(b, static_cast<std::uint32_t>(2 + extra / 4)), put32(b, me), put32(b, them);
    };
    if (const auto* n = std::get_if<Nack>(&f)) {
        std::vector<std::pair<std::uint16_t, std::uint16_t>> items;  // a number, and a bit for each of the 16 after it
        for (const std::uint16_t v : n->numbers) {
            const auto after = static_cast<std::uint16_t>(items.empty() ? 0 : v - items.back().first);
            if (!items.empty() && after >= 1 && after <= 16) items.back().second |= static_cast<std::uint16_t>(1 << (after - 1));
            else items.emplace_back(v, 0);
        }
        head(1, 205, 4 * items.size());
        for (const auto& [first, rest] : items) put16(b, first), put16(b, rest);
    } else if (std::holds_alternative<KeyRequest>(f)) {
        head(1, 206, 0);
    } else if (const auto* e = std::get_if<Echo>(&f)) {
        head(15, 206, 8);
        b.insert(b.end(), {'F', 'L', 'E', 'C'});
        put16(b, e->stamp), put16(b, 0);
    } else {
        const auto& r = std::get<Report>(f);
        head(15, 206, 16);
        b.insert(b.end(), {'F', 'L', 'F', 'B'});
        put16(b, r.good), put16(b, r.newest), put16(b, r.kbps), put16(b, r.queue_ms);
        b.push_back(r.loss), b.push_back(static_cast<std::uint8_t>(r.any | r.broken << 1)), put16(b, r.stamp);
    }
    return b;
}

inline std::vector<Feedback> read_rtcp(View b) {
    std::vector<Feedback> out;
    for (size_t at = 0; at + 4 <= b.size();) {
        const size_t size = 4 * (size_t{get16(b, at + 2)} + 1);
        if (b[at] >> 6 != 2 || at + size > b.size()) break;
        const View p = b.subspan(at, size);
        at += size;
        const std::uint8_t format = p[0] & 31, type = p[1];
        if (size < 12) continue;
        if (type == 205 && format == 1) {
            Nack n;
            for (size_t i = 12; i + 4 <= size && n.numbers.size() < 512; i += 4) {
                n.numbers.push_back(get16(p, i));
                for (int k = 0; k < 16; ++k)
                    if (get16(p, i + 2) >> k & 1) n.numbers.push_back(static_cast<std::uint16_t>(get16(p, i) + k + 1));
            }
            out.emplace_back(std::move(n));
        } else if (type == 206 && (format == 1 || format == 4)) {
            out.emplace_back(KeyRequest{});
        } else if (type == 206 && format == 15 && size >= 28 && get32(p, 12) == 0x464C4642) {
            out.emplace_back(Report{get16(p, 16), get16(p, 18), (p[25] & 1) != 0, (p[25] & 2) != 0, get16(p, 20), get16(p, 22), p[24], get16(p, 26)});
        } else if (type == 206 && format == 15 && size >= 20 && get32(p, 12) == 0x464C4543) {
            out.emplace_back(Echo{get16(p, 16)});
        }
    }
    return out;
}

// Both kinds arrive on one port (RFC 5761).
inline bool is_rtcp(View b) { return b.size() >= 8 && b[1] >= 192 && b[1] <= 223; }

}  // namespace fl
