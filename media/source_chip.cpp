// The camera without Linux: the same Verilog, run by a thread in this process. The code below does what the driver does,
// in miniature, so that the project can be tried on a laptop without building an emulator.
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "../chip/model/camchip.h"
#include "socket.hpp"
#include "source.hpp"

namespace fl {
namespace {

constexpr std::uint64_t kMemory = 0x4000'0000;
constexpr int kBuffers = 4;

class Chip final : public Source {
public:
    Chip(const std::string& world, int width, int height, int rate)
        : width_(width), height_(height), size_(static_cast<size_t>(width * height * 3 / 2)), memory_(size_ * kBuffers + 256), chip_(fl_new(write, this)) {
        if (!fl_attach(chip_, world.c_str())) throw std::runtime_error("cannot use " + world + " as a scene");
        if (::pipe(bell_) != 0) throw std::runtime_error("no pipe");
        fl_store(chip_, 0x18, static_cast<std::uint32_t>(height << 16 | width));
        fl_store(chip_, 0x1C, static_cast<std::uint32_t>(width));
        static constexpr int daylight[9] = {342, -85, -1, -63, 376, -57, 7, -127, 376};
        for (std::uint32_t i = 0; i < 9; ++i) fl_store(chip_, 0x58 + 4 * i, static_cast<std::uint32_t>(daylight[i] & 0xFFF));
        fl_store(chip_, FL_SENSOR_RATE, static_cast<std::uint32_t>(rate));
        for (int i = 0; i < kBuffers; ++i) push(i);
        fl_store(chip_, 0x14, 7);
        fl_store(chip_, 0x08, 1);
        fl_store(chip_, FL_SENSOR_STREAM, 1);
        thread_ = std::thread([this] { run(); });
    }
    ~Chip() override {
        stop_ = true;
        thread_.join();
        fl_free(chip_);
        ::close(bell_[0]), ::close(bell_[1]);
    }
    Chip(const Chip&) = delete;
    Chip& operator=(const Chip&) = delete;

    int fd() const override { return bell_[0]; }
    std::optional<Frame> take() override {
        const Turn turn(*this);
        if (done_.empty()) return std::nullopt;
        char c;
        (void)!::read(bell_[0], &c, 1);
        const Frame f = done_.front();
        done_.pop_front();
        return f;
    }
    void give_back(int buffer) override {
        const Turn turn(*this);
        push(buffer);
    }
    void set(const Settings& s) override {
        const Turn turn(*this);
        fl_store(chip_, FL_SENSOR_EXPOSURE, static_cast<std::uint32_t>(s.exposure_us));
        fl_store(chip_, FL_SENSOR_GAIN, static_cast<std::uint32_t>(s.gain));
        fl_store(chip_, 0x4C, static_cast<std::uint32_t>(s.red));
        fl_store(chip_, 0x54, static_cast<std::uint32_t>(s.blue));
    }
    Light light() override {
        const Turn turn(*this);
        return {{fl_read(chip_, 0x80), fl_read(chip_, 0x84), fl_read(chip_, 0x88)}, fl_read(chip_, 0x8C)};
    }
    std::string health() const override {
        const Turn turn(*this);
        return ",\"finished\":" + std::to_string(finished_) + ",\"rescued\":" + std::to_string(rescued_) + ",\"broken\":" + std::to_string(broken_) +
               ",\"dropped\":" + std::to_string(fl_read(chip_, 0x44)) + ",\"interrupts\":" + std::to_string(interrupts_);
    }

private:
    // The chip's thread takes the lock ten thousand times a second, and an ordinary lock lets it win every time. So
    // everybody else first raises a hand, and the chip waits until no hand is up.
    struct Turn {
        const Chip& chip;
        explicit Turn(const Chip& c) : chip(c) { ++chip.hands_, chip.lock_.lock(), --chip.hands_; }
        ~Turn() { chip.lock_.unlock(); }
        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;
    };
    static bool write(void* me, std::uint64_t at, const void* data, std::uint32_t bytes) {
        auto* c = static_cast<Chip*>(me);
        if (at < kMemory || at + bytes > kMemory + c->size_ * kBuffers) return false;
        std::copy_n(static_cast<const u8*>(data), bytes, c->memory_.data() + (at - kMemory));
        return true;
    }
    void push(int buffer) {
        const std::uint64_t y = kMemory + size_ * static_cast<size_t>(buffer), c = y + static_cast<std::uint64_t>(width_ * height_);
        fl_store(chip_, 0x20, static_cast<std::uint32_t>(y)), fl_store(chip_, 0x24, 0);
        fl_store(chip_, 0x28, static_cast<std::uint32_t>(c)), fl_store(chip_, 0x2C, 0);
        fl_store(chip_, 0x30, static_cast<std::uint32_t>(buffer));
    }
    int collect() {
        int n = 0;
        for (std::uint32_t d; (d = fl_read(chip_, 0x34)) >> 31;) {
            const std::uint32_t frame = fl_read(chip_, 0x38);
            fl_store(chip_, 0x3C, 1);
            const bool broken = (d >> 8 & 15) != 0;
            const int buffer = static_cast<int>(d & 255);
            const u8* at = memory_.data() + size_ * static_cast<size_t>(buffer);
            done_.push_back({{at, at + width_ * height_, width_}, frame, started_, broken, buffer});
            (void)!::write(bell_[1], "x", 1);
            ++finished_, ++n, broken_ += broken;
        }
        return n;
    }
    void run() {
        be_prompt();
        double last = seconds(), looked = last;
        std::uint64_t seen = 0;
        while (!stop_) {
            const double now = seconds();
            // Small steps, so that nobody waits long for the lock.
            for (double left = std::min(now - last, 0.020); left > 0; left -= 100e-6) {
                while (hands_ > 0) std::this_thread::yield();
                const std::lock_guard hold(lock_);
                fl_advance(chip_, static_cast<std::uint64_t>(std::min(left, 100e-6) * 1e9));
                if (!fl_irq(chip_)) continue;
                const std::uint32_t why = fl_read(chip_, 0x10);
                fl_store(chip_, 0x10, why);
                ++interrupts_;
                collect();
                if (why & 2) started_ = seconds();
            }
            last = now;
            if (now > looked + 0.14) {  // the watchdog: was an interrupt lost?
                const std::lock_guard hold(lock_);
                if (finished_ == seen && collect()) ++rescued_, started_ = now;
                seen = finished_, looked = now;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    int width_, height_;
    size_t size_;
    std::vector<u8> memory_;
    mutable std::mutex lock_;
    mutable std::atomic<int> hands_ = 0;
    fl_chip* chip_;
    std::deque<Frame> done_;
    int bell_[2]{};
    double started_ = seconds();
    std::uint64_t finished_ = 0, rescued_ = 0, broken_ = 0, interrupts_ = 0;
    std::atomic<bool> stop_ = false;
    std::thread thread_;
};

}  // namespace

#ifndef __linux__
std::unique_ptr<Source> open_camera(const std::string& where, int width, int height, int rate) { return std::make_unique<Chip>(where, width, height, rate); }
#endif

}  // namespace fl
