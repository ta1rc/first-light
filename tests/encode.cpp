// Reads raw NV12 pictures, writes an H.264 file, and also writes the pictures as the encoder believes a decoder will show
// them. The tests compare that with what FFmpeg really shows.
//
//   encode WIDTH HEIGHT QP in.nv12 out.h264 believed.yuv [lose SEED]
//
// With "lose", some pictures are never written, as if the network lost them, and the encoder is told so a little later.
#include <chrono>
#include <cstdio>
#include <deque>
#include <random>
#include <string>

#include "h264.hpp"

using namespace fl;

int main(int argc, char** argv) {
    if (argc < 7) return 2;
    const int w = std::stoi(argv[1]), h = std::stoi(argv[2]), qp = std::stoi(argv[3]);
    std::FILE *in = std::fopen(argv[4], "rb"), *out = std::fopen(argv[5], "wb"), *believed = std::fopen(argv[6], "wb");
    if (!in || !out || !believed) return 1;
    const bool lossy = argc > 8;
    std::mt19937 dice(lossy ? static_cast<unsigned>(std::stoi(argv[8])) : 0);
    Encoder encoder(w, h);
    std::vector<u8> frame(static_cast<size_t>(w * h * 3 / 2));
    size_t bytes = 0;
    int count = 0, keys = 0, lost = 0;
    double spent = 0;
    std::array<int, 4> kinds{};
    std::deque<std::pair<std::uint32_t, bool>> flight;  // pictures whose fate the encoder does not know yet
    std::optional<std::uint32_t> good;                  // the newest one it knows arrived
    bool broken = false;
    while (std::fread(frame.data(), 1, frame.size(), in) == frame.size()) {
        const auto begin = std::chrono::steady_clock::now();
        std::optional<std::uint32_t> reference;
        if (encoder.next_number() > 0) reference = encoder.next_number() - 1;
        if (lossy) {
            if (flight.size() >= 4) {  // news takes four pictures to come back
                const auto [number, arrived] = flight.front();
                flight.pop_front();
                if (arrived) good = number;
                broken = broken || !arrived;
            }
            if (broken) reference = good;
        }
        const Picture p = encoder.encode({frame.data(), frame.data() + w * h, w}, qp, reference);
        encoder.accept(p);
        spent += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        ++count;
        keys += p.key;
        bytes += p.bytes.size();
        for (size_t k = 0; k < 4; ++k) kinds[k] += p.kinds[k];
        if (lossy) {
            // A viewer cannot use a picture whose reference it never got.
            static std::vector<bool> has;
            const bool arrives = p.key || (dice() % 100 >= 12 && has[p.reference]);
            has.push_back(arrives);
            flight.emplace_back(p.number, arrives);
            if (broken) broken = false, flight.clear();  // everything before now is settled
            if (!arrives) { ++lost; continue; }
        }
        std::fwrite(p.bytes.data(), 1, p.bytes.size(), out);
        for (size_t c = 0; c < 3; ++c)
            for (int y = 0; y < (c ? h / 2 : h); ++y) std::fwrite(p.decoded->planes[c].at(0, y), 1, static_cast<size_t>(c ? w / 2 : w), believed);
    }
    std::printf(R"({"pictures":%d,"keys":%d,"lost":%d,"bytes":%zu,"ms":%.3f,"skip":%d,"inter":%d,"intra16":%d,"intra4":%d})" "\n", count, keys, lost, bytes, spent / count,
                kinds[0], kinds[1], kinds[2], kinds[3]);
    std::fclose(in), std::fclose(out), std::fclose(believed);
}
