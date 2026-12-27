// Where pictures come from. The camera program does not know whether the chip is behind a Linux driver or in this process.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "h264.hpp"

namespace fl {

struct Frame {
    Nv12 image;
    std::uint32_t number;  // the chip's count
    double taken;          // seconds(), when the first line was read
    bool broken;           // some of it is missing
    int buffer;
};

struct Light {  // what the chip measured in the last picture: the sum of each colour, and how many pixels were at full scale
    std::array<std::uint32_t, 3> sum{};
    std::uint32_t clipped = 0;
};

struct Settings {
    int exposure_us = 10'000, gain = 256, red = 416, blue = 416;  // 256 is 1.0
    bool operator==(const Settings&) const = default;
};

class Source {
public:
    virtual ~Source() = default;
    virtual int fd() const = 0;               // readable when a picture is waiting
    virtual std::optional<Frame> take() = 0;  // throws if the camera is gone
    virtual void give_back(int buffer) = 0;
    virtual void set(const Settings& s) = 0;
    virtual Light light() = 0;
    virtual std::string health() const { return {}; }  // more numbers for the status line, as JSON
};

std::unique_ptr<Source> open_camera(const std::string& where, int width, int height, int rate);

// Keeps the picture bright enough and white things white, whatever lamp is on.
class Eye {
public:
    Eye(int width, int height, int rate) : width_(width), pixels_(width * height), longest_(1'000'000 / rate - 500) {}

    std::optional<Settings> look(const Light& l, const Nv12& picture) {
        const double red = l.sum[0] / (pixels_ / 4.0), green = l.sum[1] / (pixels_ / 2.0), blue = l.sum[2] / (pixels_ / 4.0);  // of 959
        if (green <= 0) return std::nullopt;
        if (wait_ > 0) return --wait_, std::nullopt;  // the last change is not in the picture yet
        Settings next = now_;
        // Brightness: aim at a fifth of full scale on average, less if a lot of the picture is burnt out.
        const double burnt = l.clipped / static_cast<double>(pixels_), target = 190 * (burnt > 0.02 ? 0.8 : 1.0);
        const double wrong = target / std::max(green, 2.0);
        if (wrong > 1.12 || wrong < 0.89) {
            // More light first, more amplification only when there is no time for more light: gain brings noise.
            const double total = now_.exposure_us * (now_.gain / 256.0) * std::pow(std::clamp(wrong, 0.2, 5.0), 0.8);
            next.exposure_us = static_cast<int>(std::clamp(total, 60.0, static_cast<double>(longest_)));
            next.gain = static_cast<int>(std::clamp(256 * total / next.exposure_us, 256.0, 2560.0));
            wait_ = 2;
        }
        // Colour: the brightest things are usually white, if they are nearly white already. If nothing is, the lamp must
        // have changed, and the average of the whole picture, which is usually close to grey, leads back.
        if (const auto cast = white(picture)) {
            next.red = static_cast<int>(std::lround(now_.red * std::pow(1 + 1.402 * cast->second, -0.6)));
            next.blue = static_cast<int>(std::lround(now_.blue * std::pow(1 + 1.772 * cast->first, -0.6)));
        } else {
            next.red = static_cast<int>(std::lround(now_.red + 0.25 * (256 * green / std::max(red, 1.0) - now_.red)));
            next.blue = static_cast<int>(std::lround(now_.blue + 0.25 * (256 * green / std::max(blue, 1.0) - now_.blue)));
        }
        next.red = std::clamp(next.red, 200, 1200), next.blue = std::clamp(next.blue, 200, 1200);
        if (std::abs(next.red - now_.red) < 5) next.red = now_.red;
        if (std::abs(next.blue - now_.blue) < 5) next.blue = now_.blue;
        if (next == now_) return std::nullopt;
        return now_ = next;
    }
    const Settings& settings() const { return now_; }

private:
    // How blue and how red the brightest things are, as a share of their brightness.
    std::optional<std::pair<double, double>> white(const Nv12& p) const {
        std::array<int, 256> count{};
        const int height = pixels_ / width_;
        const auto each = [&](auto&& f) {
            for (int y = 4; y < height; y += 8)
                for (int x = 4; x < width_; x += 8) f(p.y[y * p.stride + x], p.c + y / 2 * p.stride + x);
        };
        each([&](int luma, const u8*) { ++count[static_cast<size_t>(luma)]; });
        int bright = 235, seen = 0;
        while (bright > 60 && seen < pixels_ / 64 / 12) seen += count[static_cast<size_t>(--bright)];
        int n = 0, light = 0, blue = 0, red = 0;
        each([&](int luma, const u8* c) {
            if (luma >= bright && luma < 236 && std::abs(c[0] - 128) < 28 && std::abs(c[1] - 128) < 28) ++n, light += luma, blue += c[0] - 128, red += c[1] - 128;
        });
        if (n < pixels_ / 64 / 40) return std::nullopt;
        return std::pair(static_cast<double>(blue) / light, static_cast<double>(red) / light);
    }

    int width_, pixels_, longest_, wait_ = 0;
    Settings now_;
};

}  // namespace fl
