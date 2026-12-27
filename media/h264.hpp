// An H.264 encoder: constrained baseline profile, one slice per picture, written from the standard.
//
// Two things are unusual, and both are there for bad networks:
//   - Any of the last 16 pictures can be the reference. When a packet is lost, the next picture is described by its
//     difference from one the viewer is known to have, so there is no need to send a huge fresh picture.
//   - encode() changes nothing. It returns a candidate, and accept() makes it real. A picture that came out too big for
//     the network can be thrown away and tried again. (The idea is from Salsify, Stanford, 2018.)
#pragma once

#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "bits.hpp"
#include "pixels.hpp"

namespace fl {

struct Plane {
    static constexpr int kPad = 32;  // motion may point this far outside the picture
    int width = 0, height = 0, stride = 0;
    std::vector<u8> bytes;

    Plane() = default;
    Plane(int w, int h) : width(w), height(h), stride(w + 2 * kPad), bytes(static_cast<size_t>(stride * (h + 2 * kPad))) {}
    u8* at(int x, int y) { return &bytes[static_cast<size_t>((y + kPad) * stride + x + kPad)]; }
    const u8* at(int x, int y) const { return &bytes[static_cast<size_t>((y + kPad) * stride + x + kPad)]; }
    void extend();  // repeats the edges into the padding
};

struct Mv {  // in quarter pixels
    int x = 0, y = 0;
    bool operator==(const Mv&) const = default;
};

struct Macroblock {
    enum Type : u8 { skip, inter, intra16, intra4 } type = skip;
    Mv mv;
    std::array<u8, 24> coefficients{};  // per 4x4 block: 16 brightness in raster order, 4 blue, 4 red
    std::array<u8, 16> modes{};         // intra4 only, raster order
    bool intra() const { return type >= intra16; }
};

struct Reference {
    std::uint32_t number = 0;       // counts every accepted picture
    std::uint32_t frame_num = 0;    // since the last key picture
    std::uint32_t idr = 0;          // which key picture it descends from
    std::array<Plane, 3> planes;    // brightness, blue, red, as the decoder will have them
    std::array<Plane, 3> half;      // brightness between pixels: right, below, both
    std::vector<Macroblock> blocks;
};

struct Nv12 {
    const u8 *y, *c;
    int stride;
};

struct Picture {
    std::vector<u8> bytes;  // one access unit, each part after a 00 00 00 01 start code
    bool key = false;
    int qp = 0;
    std::uint32_t number = 0, reference = 0;
    std::array<int, 4> kinds{};      // how many blocks of each type
    std::shared_ptr<Reference> decoded;
    size_t bits() const { return bytes.size() * 8; }
};

class Encoder {
public:
    static constexpr std::uint32_t kReferences = 16;
    Encoder(int width, int height, int rate = 30);

    // qp 10 (large, beautiful) to 51 (tiny, ugly). `reference` is a picture number, or nothing for a key picture.
    // A reference that is too old also gives a key picture.
    Picture encode(const Nv12& in, int qp, std::optional<std::uint32_t> reference);
    void accept(const Picture& p);
    std::uint32_t next_number() const { return next_; }
    std::shared_ptr<Reference> newest() const { return history_.empty() ? nullptr : history_.back(); }
    bool can_use(std::uint32_t number) const { return find(number) != nullptr; }

private:
    const Reference* find(std::uint32_t number) const;
    std::vector<u8> headers() const;

    int width_, height_, across_, down_, rate_;
    std::uint32_t next_ = 0, frame_num_ = 0, idr_ = 0;
    std::vector<std::shared_ptr<Reference>> history_;
};

}  // namespace fl
