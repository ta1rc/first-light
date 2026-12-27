#include "camchip.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#include "Vcamera.h"
#include "Vcamera___024root.h"

double sc_time_stamp() { return 0; }

namespace {

constexpr int kBlankLines = 20, kLineGap = 24, kBlack = 64;

// How each colour filter on the sensor answers to red, green and blue light. The filters overlap, as real ones do, and
// green lets the most light through. Undoing this is the job of the chip's white balance and colour matrix.
constexpr float kFilter[3][3] = {{0.50F, 0.12F, 0.02F}, {0.14F, 0.78F, 0.12F}, {0.02F, 0.16F, 0.46F}};

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct Random {  // xorshift: noise needs to be fast, not perfect
    std::uint32_t s = 0x9E3779B9;
    std::uint32_t operator()() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
};

}  // namespace

struct fl_chip {
    Vcamera v;
    fl_write write = nullptr;
    void* opaque = nullptr;

    // Memory at the other end of the AXI bus.
    std::uint64_t addr = 0;
    std::array<std::uint8_t, 4096> burst{};
    std::uint32_t have = 0, ready = 256, delay = 0, wait = 0;
    std::int32_t refuse = -1, bursts = 0;
    bool answering = false, refused = false, stalled = false;
    Random random;

    // The sensor.
    fl_world* world = nullptr;
    size_t world_bytes = 0;
    const std::uint8_t* pixels = nullptr;
    bool stream = false, sending = false;
    std::uint32_t exposure = 10'000, gain = 256, rate = 30;
    int line = 0;
    std::uint64_t owed_ns = 0;
    std::uint32_t ms_ns = 0;
    std::array<float, 256> light{};       // screen value to light
    std::array<float, 4096> bell{};       // ready-made noise
    std::vector<std::uint16_t> signal;    // one line as it leaves the sensor
    std::uint8_t* raw_out = nullptr;

    void clock() {
        const bool go = !stalled && (ready >= 256 || (random() & 255) < ready);
        v.awready = go;
        v.wready = go;
        v.bvalid = answering && !stalled && wait == 0;
        v.bresp = refused ? 2 : 0;
        if (answering && wait) --wait;
        // Everything the chip sends is held in registers, so it can be read before the clock edge without evaluating twice.
        const bool address = v.awvalid && v.awready, data = v.wvalid && v.wready, answered = v.bvalid && v.bready;
        if (address) {
            addr = v.awaddr;
            have = 0;
        }
        if (data) {
            std::memcpy(&burst[have], v.wdata.data(), 16);
            have += 16;
            if (v.wlast) {
                refused = bursts++ == refuse || !write(opaque, addr, burst.data(), have);
                answering = true;
                wait = delay;
            }
        }
        v.clk = 1;
        v.eval();
        if (answered) answering = false;
        // Nothing in the chip happens on the falling edge, so do not evaluate it. Telling the simulator that the clock
        // was low is enough for it to see the next rising edge. This saves a fifth of the time.
        v.clk = 0;
        v.rootp->__Vtrigprevexpr___TOP__clk__0 = v.rootp->__Vtrigprevexpr___TOP__clk__1 = 0;
    }
    void idle(int clocks) {
        v.lv = 0;
        while (clocks--) clock();
    }
    bool fault(fl_fault f) const { return world && world->fault_ms[f] > 0; }

    // Light falls on one line of the sensor.
    void expose(int y) {
        const auto w = static_cast<size_t>(world->width);
        const std::uint8_t* rgb = pixels + 3 * w * static_cast<size_t>(y);
        // At daylight, 10 ms and gain 1, a white wall gives 85% of full scale on green.
        const float scale = 815.0F * static_cast<float>(exposure) / 10'000.0F * static_cast<float>(gain) / 256.0F;
        const float amp = static_cast<float>(gain) / 256.0F, noisy = world->noise;
        std::array<std::array<float, 3>, 2> k{};
        for (size_t p = 0; p < 2; ++p) {
            const size_t colour = y % 2 == 0 ? (p == 0 ? 0 : 1) : (p == 0 ? 1 : 2);
            for (size_t c = 0; c < 3; ++c) k[p][c] = kFilter[colour][c] * world->lamp[c] * scale;
        }
        std::uint32_t dice = random();
        for (size_t x = 0; x < w; ++x) {
            const auto& f = k[x & 1];
            float value = light[rgb[3 * x]] * f[0] + light[rgb[3 * x + 1]] * f[1] + light[rgb[3 * x + 2]] * f[2];
            // Photons arrive at random, so noise grows with the square root of light. The amplifier adds its own.
            dice = dice * 1664525U + 1013904223U;
            value += noisy * bell[dice >> 20] * std::sqrt(value * amp * 0.10F + amp * amp * 0.8F);
            const int out = std::clamp(static_cast<int>(value + 0.5F) + kBlack, 0, 1023);
            signal[x] = static_cast<std::uint16_t>(out | 3 << 10);
        }
        if (raw_out)
            for (size_t x = 0; x < w; ++x) raw_out[w * static_cast<size_t>(y) + x] = static_cast<std::uint8_t>((signal[x] & 1023) >> 2);
    }

    void one_line() {
        const int height = static_cast<int>(world->height);
        const std::uint32_t log = world->started;
        if (line == 0) {
            std::atomic_thread_fence(std::memory_order_acquire);
            const std::uint32_t slot = world->latest % FL_WORLD_SLOTS;
            pixels = reinterpret_cast<const std::uint8_t*>(world) + FL_WORLD_PIXELS + size_t{slot} * world->width * world->height * 3;
            sending = stream && !fault(FL_SENSOR_DEAD);
            if (sending) {
                world->log[log % FL_WORLD_LOG] = {fl_read(this, 0x40), world->scene[slot], now_ns(), 0};
                world->started = log + 1;
                raw_out = world->raw_wanted && !world->raw_ready
                              ? reinterpret_cast<std::uint8_t*>(world) + FL_WORLD_PIXELS + size_t{FL_WORLD_SLOTS} * world->width * world->height * 3
                              : nullptr;
            }
            v.fv = sending;
            idle(4);
        }
        if (sending && line < height && !(fault(FL_SENSOR_CUT) && line > height / 2)) {
            expose(line);
            pins(signal.data(), static_cast<std::uint32_t>(world->width));
            idle(kLineGap);
        } else if (line == height) {
            // Room for the colour pipeline to finish its extra line, and for memory to answer.
            idle(static_cast<int>(world->width) + 600);
            v.fv = 0;
            idle(8);
            if (sending) world->log[(world->started - 1) % FL_WORLD_LOG].end_ns = now_ns();
            if (raw_out) world->raw_ready = 1, world->raw_wanted = 0, raw_out = nullptr;
        } else {
            idle(16);
        }
        if (++line == height + kBlankLines) line = 0;
    }

    void pins(const std::uint16_t* s, std::uint32_t clocks) {
        for (std::uint32_t i = 0; i < clocks; ++i) {
            v.pixel = s[i] & 1023;
            v.lv = s[i] >> 10 & 1;
            v.fv = s[i] >> 11 & 1;
            clock();
        }
    }
};

#pragma GCC visibility push(default)
extern "C" {

fl_chip* fl_new(fl_write write, void* opaque) {
    auto* c = new fl_chip;
    c->write = write;
    c->opaque = opaque;
    c->v.rst = 1;
    c->idle(4);
    c->v.rst = 0;
    c->idle(2);
    for (size_t i = 0; i < 256; ++i) {
        const float s = static_cast<float>(i) / 255;
        c->light[i] = s <= 0.04045F ? s / 12.92F : std::pow((s + 0.055F) / 1.055F, 2.4F);
    }
    for (float& b : c->bell) {
        b = -6;
        for (int k = 0; k < 12; ++k) b += static_cast<float>(c->random() & 0xFFFF) / 65536.0F;
    }
    return c;
}

void fl_free(fl_chip* c) {
    if (!c) return;
    if (c->world) ::munmap(c->world, c->world_bytes);
    delete c;
}

uint32_t fl_read(fl_chip* c, uint32_t addr) {
    switch (addr) {
        case FL_SENSOR_ID: return 0x5E45;
        case FL_SENSOR_STREAM: return c->stream;
        case FL_SENSOR_EXPOSURE: return c->exposure;
        case FL_SENSOR_GAIN: return c->gain;
        case FL_SENSOR_RATE: return c->rate;
        case FL_SENSOR_SIZE: return c->world ? c->world->height << 16 | c->world->width : 0;
        default: break;
    }
    if (addr > 0xFF) return 0;
    c->v.reg_addr = static_cast<std::uint8_t>(addr);
    c->v.eval();
    return c->v.reg_rdata;
}

void fl_store(fl_chip* c, uint32_t addr, uint32_t value) {
    switch (addr) {
        case FL_SENSOR_STREAM: c->stream = value & 1; return;
        case FL_SENSOR_RATE: c->rate = std::clamp(value, 5U, 60U); break;
        case FL_SENSOR_EXPOSURE: c->exposure = std::max(value, 20U); break;
        case FL_SENSOR_GAIN: c->gain = std::clamp(value, 256U, 4096U); return;
        default: break;
    }
    if (addr > 0xFF) {
        c->exposure = std::min(c->exposure, 1'000'000 / c->rate);  // it cannot look for longer than one picture lasts
        return;
    }
    if (addr == 0x08 && value >> 31) c->answering = false;  // restarting the chip also resets its end of the bus
    c->v.reg_addr = static_cast<std::uint8_t>(addr);
    c->v.reg_wdata = value;
    c->v.reg_write = 1;
    c->clock();
    c->v.reg_write = 0;
    c->clock();
}

bool fl_irq(fl_chip* c) {
    c->v.eval();
    return c->v.irq && !c->fault(FL_LOSE_IRQ);
}

void fl_pins(fl_chip* c, const uint16_t* signal, uint32_t clocks) { c->pins(signal, clocks); }

void fl_memory(fl_chip* c, uint32_t ready, uint32_t delay, int32_t refuse) {
    c->ready = ready;
    c->delay = delay;
    c->refuse = refuse;
    c->bursts = 0;
}

bool fl_attach(fl_chip* c, const char* path) {
    const int fd = ::open(path, O_RDWR);
    if (fd < 0) return false;
    struct stat info{};
    ::fstat(fd, &info);
    const auto bytes = static_cast<size_t>(info.st_size);
    void* at = bytes > FL_WORLD_PIXELS ? ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    ::close(fd);
    if (at == MAP_FAILED) return false;
    auto* w = static_cast<fl_world*>(at);
    if (w->magic != FL_WORLD_MAGIC || w->width == 0 || w->width > 1280 || w->height == 0 || w->height > 1024 ||
        bytes < FL_WORLD_PIXELS + size_t{w->width} * w->height * (3 * FL_WORLD_SLOTS + 1)) {
        ::munmap(at, bytes);
        return false;
    }
    c->world = w;
    c->world_bytes = bytes;
    c->signal.resize(w->width);
    return true;
}

void fl_advance(fl_chip* c, uint64_t nanoseconds) {
    if (!c->world) return;
    c->ms_ns += static_cast<std::uint32_t>(std::min<std::uint64_t>(nanoseconds, 1'000'000'000));
    for (; c->ms_ns >= 1'000'000; c->ms_ns -= 1'000'000)
        for (std::int32_t& left : c->world->fault_ms)
            if (left > 0) --left;
    c->stalled = c->fault(FL_STALL_BUS);
    c->refuse = c->fault(FL_REFUSE_BUS) ? c->bursts : -1;
    const std::uint64_t line_ns = 1'000'000'000ULL / (std::uint64_t{c->rate} * (c->world->height + kBlankLines));
    c->owed_ns = std::min<std::uint64_t>(c->owed_ns + nanoseconds, 20'000'000);  // after a long pause, do not race to catch up
    for (; c->owed_ns >= line_ns; c->owed_ns -= line_ns) c->one_line();
}
}
