// A bad network, on demand. The same model is used for live calls and for repeatable experiments.
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <random>

namespace fl {

class Weather {
public:
    double loss = 0;        // share of packets that vanish
    double burst = 1;       // how many vanish together, on average. Radio losses come in groups.
    double delay_ms = 0;    // one way
    double jitter_ms = 0;
    double kbps = 0;        // speed of the slowest link, 0 for no limit
    double queue_ms = 300;  // packets that would wait longer than this are thrown away

    explicit Weather(std::uint32_t seed = 1) : dice_(seed) {}

    // When will this packet come out at the other end? Nothing if it never does.
    std::optional<double> carry(size_t bytes, double now) {
        const auto roll = [&] { return std::uniform_real_distribution<>(0, 1)(dice_); };
        if (loss > 0) {
            if (bad_) bad_ = roll() >= 1 / std::max(burst, 1.0);
            else bad_ = roll() < loss / std::max(burst, 1.0) / std::max(1 - loss, 0.01);
            if (bad_) return std::nullopt;
        } else bad_ = false;
        double leaves = now;
        if (kbps > 0) {
            free_ = std::max(free_, now);
            if (free_ - now > queue_ms / 1000) return std::nullopt;
            free_ += static_cast<double>(bytes + 28) * 8 / (kbps * 1000);
            leaves = free_;
        }
        double arrives = leaves + delay_ms / 1000;
        if (jitter_ms > 0) arrives += std::exponential_distribution<>(1000 / jitter_ms)(dice_);
        return last_ = std::max(last_, arrives);  // one road: nobody overtakes
    }

private:
    std::mt19937 dice_;
    bool bad_ = false;
    double free_ = 0, last_ = 0;
};

}  // namespace fl
