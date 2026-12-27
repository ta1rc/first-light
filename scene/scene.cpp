// What the camera looks at: a table in a camera laboratory, with a colour chart, a focus star, a clock and a small
// merry-go-round. It is drawn once, with ray tracing, and then played in a loop, so it costs almost nothing while a call
// is running.
//
//   scene WORLD_FILE CACHE_FILE [--picture out.ppm]
//
// "pause" and "play" on standard input stop and start it, for when a webcam takes its place.
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../chip/model/camchip.h"

namespace {

constexpr int W = 640, H = 480, kFrames = 240, kRate = 30;
constexpr int kLeft = 176, kRight = 512, kTop = 128, kBottom = 436;  // everything that moves, its shadow and its reflection
constexpr int kSide = 4;                                                // samples per pixel, each way
constexpr float kPi = 3.14159265F;

struct V {
    float x = 0, y = 0, z = 0;
    V operator+(V o) const { return {x + o.x, y + o.y, z + o.z}; }
    V operator-(V o) const { return {x - o.x, y - o.y, z - o.z}; }
    V operator*(float k) const { return {x * k, y * k, z * k}; }
    V operator*(V o) const { return {x * o.x, y * o.y, z * o.z}; }
};
float dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V unit(V a) { return a * (1 / std::sqrt(dot(a, a))); }
V mix(V a, V b, float k) { return a * (1 - k) + b * k; }
float smooth(float a, float b, float x) {
    x = std::clamp((x - a) / (b - a), 0.0F, 1.0F);
    return x * x * (3 - 2 * x);
}
float hash(int x, int y) {
    auto h = static_cast<std::uint32_t>(x) * 374761393U + static_cast<std::uint32_t>(y) * 668265263U;
    h = (h ^ h >> 13) * 1274126177U;
    return static_cast<float>((h ^ h >> 16) & 0xFFFFFF) / 16777216.0F;
}
float cloud(float x, float y) {  // smooth random hills
    const float fx = std::floor(x), fy = std::floor(y);
    const int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
    const float u = smooth(0, 1, x - fx), v = smooth(0, 1, y - fy);
    return (hash(ix, iy) * (1 - u) + hash(ix + 1, iy) * u) * (1 - v) + (hash(ix, iy + 1) * (1 - u) + hash(ix + 1, iy + 1) * u) * v;
}
V srgb(int hex) {
    const auto f = [](int v) {
        const float s = static_cast<float>(v & 255) / 255;
        return s <= 0.04045F ? s / 12.92F : std::pow((s + 0.055F) / 1.055F, 2.4F);
    };
    return {f(hex >> 16), f(hex >> 8), f(hex)};
}

// The 24 colours of the classic chart.
constexpr int kChart[24] = {0x735244, 0xc29682, 0x627a9d, 0x576c43, 0x8580b1, 0x67bdaa, 0xd67e2c, 0x505ba6, 0xc15a63, 0x5e3c6c, 0x9dbc40, 0xe0a32e,
                            0x383d96, 0x469449, 0xaf363c, 0xe7c71f, 0xbb5695, 0x0885a1, 0xf3f3f2, 0xc8c8c8, 0xa0a0a0, 0x7a7a79, 0x555555, 0x343434};

enum Skin { painted, wood, wall, chart, star, chrome, stripes, top, brass, clock_face };
struct Hit {
    float t = 1e9F;
    V normal;
    Skin skin = painted;
    V colour;
};
struct Ball {
    V at;
    float r;
    Skin skin;
    V colour;
};
struct Post {  // an upright cylinder
    V foot;
    float r, height;
    Skin skin;
    V colour;
};
struct Box {  // turned about the upright axis
    V at, half;
    float turn;
    Skin skin;
    V colour;
};

struct Scene {
    std::vector<Ball> balls;
    std::vector<Post> posts;
    std::vector<Box> boxes;
    float angle = 0;

    explicit Scene(float turn) : angle(turn) {
        const V hub{0.12F, 0, 0.1F};
        posts.push_back({hub, 0.80F, 0.12F, stripes, {}});
        posts.push_back({hub + V{0, 0.12F, 0}, 0.035F, 0.3F, brass, srgb(0xb08d57)});
        balls.push_back({hub + V{0, 0.66F, 0}, 0.31F, chrome, {}});
        static constexpr int paint[6] = {0xd8452e, 0xe9a820, 0x4f9a45, 0x2a62b8, 0x8a4a9e, 0xeae6dc};
        for (int i = 0; i < 6; ++i) {
            const float a = turn + static_cast<float>(i) * kPi / 3, lift = 0.36F + 0.11F * std::sin(2 * a + static_cast<float>(i) * 2.1F);
            const V at = hub + V{0.61F * std::cos(a), 0, 0.61F * std::sin(a)};
            posts.push_back({at + V{0, 0.12F, 0}, 0.013F, lift, brass, srgb(0xb08d57)});
            balls.push_back({at + V{0, 0.12F + lift, 0}, 0.125F, painted, srgb(paint[i])});
        }
        boxes.push_back({{-1.22F, 0.50F, -0.35F}, {0.56F, 0.40F, 0.02F}, 0.24F, chart, srgb(0x1c1c1c)});
        boxes.push_back({{-1.22F, 0.05F, -0.35F}, {0.34F, 0.05F, 0.11F}, 0.24F, painted, srgb(0x2b2622)});
        boxes.push_back({{1.36F, 0.21F, 0.25F}, {0.36F, 0.21F, 0.13F}, 0, clock_face, srgb(0x3a3f42)});
        boxes.push_back({{1.18F, 1.32F, -1.58F}, {0.34F, 0.34F, 0.012F}, 0, star, srgb(0xeeeeea)});
    }

    bool blocked(V from, V to) const { return cast(from, to, 1).t < 0.999F; }

    Hit cast(V o, V d, float limit = 1e9F) const {
        Hit h;
        h.t = limit;
        const auto keep = [&](float t, V n, Skin s, V c) {
            if (t > 1e-3F && t < h.t) h = {t, n, s, c};
        };
        if (d.y < 0) keep(-o.y / d.y, {0, 1, 0}, wood, {});
        if (d.z < 0) keep((-1.6F - o.z) / d.z, {0, 0, 1}, wall, {});
        const float dd = dot(d, d);
        for (const Ball& b : balls) {
            const V p = o - b.at;
            const float half = dot(p, d), q = half * half - dd * (dot(p, p) - b.r * b.r);
            if (q <= 0) continue;
            const float t = (-half - std::sqrt(q)) / dd;
            if (t > 1e-3F && t < h.t) keep(t, (p + d * t) * (1 / b.r), b.skin, b.colour);
        }
        for (const Post& c : posts) {
            const float px = o.x - c.foot.x, pz = o.z - c.foot.z, a = d.x * d.x + d.z * d.z, half = px * d.x + pz * d.z;
            const float q = half * half - a * (px * px + pz * pz - c.r * c.r);
            if (q <= 0) continue;
            const float t = (-half - std::sqrt(q)) / a, y = o.y + d.y * t - c.foot.y;
            if (y > 0 && y < c.height) keep(t, {(px + d.x * t) / c.r, 0, (pz + d.z * t) / c.r}, c.skin, c.colour);
            if (d.y < 0) {
                const float lid = (c.foot.y + c.height - o.y) / d.y, lx = px + d.x * lid, lz = pz + d.z * lid;
                if (lx * lx + lz * lz < c.r * c.r) keep(lid, {0, 1, 0}, c.skin == stripes ? top : c.skin, c.colour);
            }
        }
        for (const Box& b : boxes) {
            const float c = std::cos(b.turn), s = std::sin(b.turn);
            const auto in = [&](V v) { return V{c * v.x - s * v.z, v.y, s * v.x + c * v.z}; };
            const V p = in(o - b.at), v = in(d);
            float near = -1e9F, far = 1e9F;
            V n;
            const auto slab = [&](float at, float way, float half, V axis) {
                if (std::abs(way) < 1e-7F) return void(std::abs(at) > half ? far = -1e9F : far);
                const float t1 = (-half - at) / way, t2 = (half - at) / way;
                if (std::min(t1, t2) > near) near = std::min(t1, t2), n = axis * (way > 0 ? -1.0F : 1.0F);
                far = std::min(far, std::max(t1, t2));
            };
            slab(p.x, v.x, b.half.x, {1, 0, 0}), slab(p.y, v.y, b.half.y, {0, 1, 0}), slab(p.z, v.z, b.half.z, {0, 0, 1});
            if (near > far) continue;
            keep(near, {c * n.x + s * n.z, n.y, -s * n.x + c * n.z}, b.skin, b.colour);
            if (h.t == near && n.z > 0.5F && b.skin != painted) h.colour = printed(b, p + v * near);
            else if (h.t == near && b.skin != painted) h.skin = painted;
        }
        return h;
    }

    static V printed(const Box& b, V p) {
        if (b.skin == chart) {
            const float x = (p.x / b.half.x + 1) * 3, y = (1 - p.y / b.half.y) * 2;
            const int column = std::clamp(static_cast<int>(x), 0, 5), row = std::clamp(static_cast<int>(y), 0, 3);
            const float u = std::abs(x - static_cast<float>(column) - 0.5F), v = std::abs(y - static_cast<float>(row) - 0.5F);
            return u < 0.42F && v < 0.42F ? srgb(kChart[row * 6 + column]) : b.colour;
        }
        if (b.skin == star) {
            const float r = std::sqrt(p.x * p.x + p.y * p.y), a = std::atan2(p.y, p.x);
            if (r > 0.29F) return b.colour;
            return std::fmod(a + 7 * kPi, kPi / 18) < kPi / 36 ? srgb(0x111111) : b.colour;
        }
        // The clock: a dark window. The digits are added while playing.
        return std::abs(p.x) < 0.31F && std::abs(p.y - 0.02F) < 0.13F ? srgb(0x0c0c0c) : b.colour;
    }

    V colour(const Hit& h, V p) const {
        switch (h.skin) {
            case wood: {
                const float plank = std::floor(p.z / 0.42F + 100), shift = hash(static_cast<int>(plank), 7) * 40;
                const float grain = cloud(p.x * 1.6F + shift, p.z * 26 + shift), fine = cloud(p.x * 9 + shift, p.z * 160);
                const float seam = std::abs(p.z / 0.42F + 100 - plank - 0.5F) > 0.488F ? 0.35F : 1.0F;
                const V light = srgb(0xb98a5e), dark = srgb(0x8a5f3c);
                return mix(dark, light, 0.25F + 0.55F * grain + 0.2F * fine) * (seam * (0.85F + 0.3F * hash(static_cast<int>(plank), 3)));
            }
            case wall: return srgb(0x557077) * (0.94F + 0.12F * cloud(p.x * 24, p.y * 24));
            case stripes: {
                const float a = std::atan2(p.z - 0.1F, p.x - 0.12F) - angle;
                return std::fmod(a + 10 * kPi, kPi / 9) < kPi / 18 ? srgb(0xb3302a) : srgb(0xf0eeea);
            }
            case top: {
                const float dx = p.x - 0.12F, dz = p.z - 0.1F, r = std::sqrt(dx * dx + dz * dz);
                const float a = std::atan2(dz, dx) - angle;
                if (r > 0.75F || r < 0.12F) return srgb(0xb3302a);
                return std::fmod(a + 10 * kPi, kPi / 3) < kPi / 6 ? srgb(0xf0eeea) : srgb(0xd8d5ce);
            }
            default: return h.colour;
        }
    }

    // One ray, followed through at most two mirrors. `u` and `v` choose a point on the lamp.
    V see(V o, V d, float u, float v, int mirrors = 2) const {
        const Hit h = cast(o, d);
        if (h.t > 1e8F) {  // the rest of the room, only visible in the chrome ball: a big window and dark walls
            const V r = unit(d);
            const bool window = r.y > 0.05F && r.y < 0.75F && r.x > -0.75F && r.x < 0.05F && r.z > 0;
            const bool frame = std::abs(r.x + 0.35F) < 0.018F || std::abs(r.y - 0.4F) < 0.018F;
            return window && !frame ? V{2.6F, 2.75F, 3.0F} : mix(srgb(0x6b625a), srgb(0xcfc8bd), smooth(-0.2F, 1, r.y));
        }
        const V p = o + d * h.t, n = h.normal, back = unit(d) * -1;
        if (h.skin == chrome) {
            const float rim = std::pow(1 - std::max(dot(n, back), 0.0F), 5.0F);
            return mirrors == 0 ? srgb(0x777777) : see(p + n * 2e-3F, d - n * (2 * dot(d, n)), u, v, mirrors - 1) * (0.72F + 0.28F * rim);
        }
        const V lamp = V{-2.6F, 3.6F, 3.0F} + V{1, 0, 0.75F} * ((u - 0.5F) * 1.5F) + V{0, 1, 0} * ((v - 0.5F) * 1.3F);
        const V to = lamp - p, l = unit(to);
        const V paint = colour(h, p);
        // Light that has bounced around the room. Balls near a surface take some of it away.
        float open = h.skin == wood || h.skin == wall ? 1.0F : 0.92F;
        for (const Ball& b : balls) {
            const V c = b.at - p;
            const float r2 = dot(c, c);
            if (r2 > b.r * b.r * 1.02F && r2 < 1) open *= 1 - std::max(dot(n, c) / std::sqrt(r2), 0.0F) * b.r * b.r / r2;
        }
        if (h.skin == wood) {
            const float dx = p.x - 0.12F, dz = p.z - 0.1F, gap = std::max(std::sqrt(dx * dx + dz * dz) - 0.8F, 0.0F);
            open *= 0.45F + 0.55F * smooth(0, 0.28F, gap);
        }
        V light = mix(V{0.13F, 0.12F, 0.11F}, V{0.20F, 0.22F, 0.25F}, 0.5F + 0.5F * n.y) * open;
        const float facing = dot(n, l);
        if (facing > 0 && !blocked(p + n * 2e-3F, lamp)) {
            light = light + V{1.0F, 0.97F, 0.92F} * (facing * 21 / dot(to, to));
            if (h.skin == painted || h.skin == brass || h.skin == stripes) {
                const float shine = std::pow(std::max(dot(n, unit(l + back)), 0.0F), h.skin == brass ? 40.0F : 90.0F);
                return paint * light + V{1, 1, 1} * (shine * (h.skin == brass ? 0.5F : 0.35F));
            }
        }
        return paint * light;
    }

    void draw(std::uint8_t* rgb, int left, int right, int top_line, int bottom) const {
        const V eye{0, 1.32F, 4.3F}, look = unit(V{0.02F, 0.60F, 0} - eye), side = unit(cross(look, {0, 1, 0})), up = cross(side, look);
        const float zoom = 0.325F / (H / 2.0F);
        for (int y = top_line; y < bottom; ++y)
            for (int x = left; x < right; ++x) {
                V sum;
                for (int s = 0; s < kSide * kSide; ++s) {
                    // Each sample takes a different part of the pixel and a different part of the lamp.
                    const int sx = s % kSide, sy = s / kSide, lamp = (s * 7 + static_cast<int>(hash(x, y) * 16)) % 16;
                    // The samples cover two pixels each way. Real cameras have a filter that blurs this much, because colour is
                    // only measured at every second pixel and anything finer would turn into coloured fringes.
                    const float px = (static_cast<float>(x) + (static_cast<float>(sx) + 0.5F) * 2 / kSide - 0.5F - W / 2.0F) * zoom;
                    const float py = (H / 2.0F - static_cast<float>(y) - (static_cast<float>(sy) + 0.5F) * 2 / kSide + 0.5F) * zoom;
                    const float u = (static_cast<float>(lamp % 4) + hash(x + s, y)) / 4, v = (static_cast<float>(lamp / 4) + hash(x, y + s)) / 4;
                    const V c = see(eye, look + side * px + up * py, u, v);
                    sum = sum + V{std::min(c.x, 1.0F), std::min(c.y, 1.0F), std::min(c.z, 1.0F)};
                }
                const auto out = [](float v) {
                    v *= 1.0F / (kSide * kSide);
                    return static_cast<std::uint8_t>((v <= 0.0031308F ? v * 12.92F : 1.055F * std::pow(v, 1 / 2.4F) - 0.055F) * 255 + 0.5F);
                };
                *rgb++ = out(sum.x), *rgb++ = out(sum.y), *rgb++ = out(sum.z);
            }
    }
};

struct Loop {
    static constexpr size_t kPiece = static_cast<size_t>((kRight - kLeft) * (kBottom - kTop) * 3), kWhole = W * H * 3;
    std::vector<std::uint8_t> still = std::vector<std::uint8_t>(kWhole), moving = std::vector<std::uint8_t>(kPiece * kFrames);

    bool load(const std::string& path) {
        std::ifstream f(path, std::ios::binary);
        const auto want = [](size_t n) { return static_cast<std::streamsize>(n); };
        return f.read(reinterpret_cast<char*>(still.data()), want(kWhole)) && f.read(reinterpret_cast<char*>(moving.data()), want(moving.size()));
    }
    void paint(const std::string& path) {
        std::atomic<int> next = 0;
        std::vector<std::thread> hands;
        Scene(0).draw(still.data(), 0, W, 0, H);
        for (int i = 0; i < 3; ++i)
            hands.emplace_back([&] {
                for (int n; (n = next++) < kFrames;) {
                    Scene(static_cast<float>(n) * 2 * kPi / kFrames).draw(&moving[static_cast<size_t>(n) * kPiece], kLeft, kRight, kTop, kBottom);
                    if (n % 24 == 0) std::printf("painting %d\n", n * 100 / kFrames), std::fflush(stdout);
                }
            });
        for (std::thread& h : hands) h.join();
        const std::string part = path + ".part";
        std::ofstream f(part, std::ios::binary);
        f.write(reinterpret_cast<const char*>(still.data()), static_cast<std::streamsize>(kWhole));
        f.write(reinterpret_cast<const char*>(moving.data()), static_cast<std::streamsize>(moving.size()));
        f.close();
        std::rename(part.c_str(), path.c_str());
    }
    void frame(int n, double time, std::uint8_t* rgb) const {
        std::memcpy(rgb, still.data(), kWhole);
        const std::uint8_t* piece = &moving[static_cast<size_t>(n % kFrames) * kPiece];
        for (int y = kTop; y < kBottom; ++y) std::memcpy(rgb + (y * W + kLeft) * 3, piece + static_cast<size_t>((y - kTop) * (kRight - kLeft) * 3), static_cast<size_t>(kRight - kLeft) * 3);
        // Seconds and hundredths on the clock. Film the screen next to it and you can read off the delay.
        const int shown = static_cast<int>(static_cast<long long>(time * 100) % 10000);
        static constexpr std::uint8_t segments[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
        for (int i = 0, power = 1000; i < 4; ++i, power /= 10) digit(rgb, 538 + i * 18 + (i > 1) * 7, 313, segments[shown / power % 10]);
        bar(rgb, 574, 332, 3, 3);
    }

private:
    static void bar(std::uint8_t* rgb, int x, int y, int w, int h) {
        for (int j = y; j < y + h; ++j)
            for (int i = x; i < x + w; ++i) rgb[(j * W + i) * 3] = 255, rgb[(j * W + i) * 3 + 1] = 150, rgb[(j * W + i) * 3 + 2] = 40;
    }
    static void digit(std::uint8_t* rgb, int x, int y, int on) {
        const int w = 12, h = 22, t = 3;
        if (on & 1) bar(rgb, x + 1, y, w - 2, t);
        if (on & 2) bar(rgb, x + w - t, y + 1, t, h / 2 - 1);
        if (on & 4) bar(rgb, x + w - t, y + h / 2, t, h / 2 - 1);
        if (on & 8) bar(rgb, x + 1, y + h - t, w - 2, t);
        if (on & 16) bar(rgb, x, y + h / 2, t, h / 2 - 1);
        if (on & 32) bar(rgb, x, y + 1, t, h / 2 - 1);
        if (on & 64) bar(rgb, x + 1, y + h / 2 - 1, w - 2, t);
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return std::fputs("scene WORLD_FILE CACHE_FILE [--picture out.ppm]\n", stderr), 2;
    Loop loop;
    if (argc == 5) {
        Scene s(0.4F);
        std::vector<std::uint8_t> rgb(Loop::kWhole);
        s.draw(rgb.data(), 0, W, 0, H);
        std::copy(rgb.begin(), rgb.end(), loop.still.begin());
        for (int y = kTop; y < kBottom; ++y) std::copy_n(&rgb[static_cast<size_t>((y * W + kLeft) * 3)], (kRight - kLeft) * 3, &loop.moving[static_cast<size_t>((y - kTop) * (kRight - kLeft) * 3)]);
        loop.frame(0, 12.34, rgb.data());
        std::ofstream(argv[4], std::ios::binary) << "P6 640 480 255\n" << std::string(rgb.begin(), rgb.end());
        return 0;
    }
    if (!loop.load(argv[2])) loop.paint(argv[2]);
    const int fd = ::open(argv[1], O_RDWR);
    struct stat info{};
    if (fd < 0 || ::fstat(fd, &info) != 0) return std::fputs("scene: no world file\n", stderr), 1;
    auto* world = static_cast<fl_world*>(::mmap(nullptr, static_cast<size_t>(info.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (world == MAP_FAILED || world->width != W || world->height != H) return std::fputs("scene: the world has another size\n", stderr), 1;
    std::puts("playing");
    std::fflush(stdout);

    using Clock = std::chrono::steady_clock;
    const auto begin = Clock::now();
    bool play = true;
    for (int n = 0;; ++n) {
        pollfd in{0, POLLIN, 0};
        if (::poll(&in, 1, 0) > 0) {
            std::array<char, 64> line{};
            if (::read(0, line.data(), line.size() - 1) <= 0) return 0;  // whoever started us is gone
            play = std::strncmp(line.data(), "pause", 5) != 0;
        }
        if (play) {
            const std::uint32_t slot = (world->latest + 1) % FL_WORLD_SLOTS;
            loop.frame(n, std::chrono::duration<double>(Clock::now().time_since_epoch()).count(), reinterpret_cast<std::uint8_t*>(world) + FL_WORLD_PIXELS + size_t{slot} * Loop::kWhole);
            world->scene[slot] = static_cast<std::uint32_t>(n + 1);
            std::atomic_thread_fence(std::memory_order_release);
            world->latest = slot;
        }
        std::this_thread::sleep_until(begin + std::chrono::nanoseconds(1'000'000'000LL * (n + 1) / kRate));
    }
}
