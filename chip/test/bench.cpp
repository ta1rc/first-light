// How much processor time does one second of camera cost? The build also runs this once, to show the compiler which parts
// of the chip are busy (see the Makefile).
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>

#include "camchip.h"

int main(int argc, char** argv) {
    if (argc < 2) return puts("bench SCENE: writes a scene of noise there and films it for three seconds"), 1;
    {
        std::vector<unsigned char> file(FL_WORLD_PIXELS + 640 * 480 * (3 * FL_WORLD_SLOTS + 1));
        for (size_t i = FL_WORLD_PIXELS; i < file.size(); ++i) file[i] = static_cast<unsigned char>(std::rand() >> 8);
        auto* w = reinterpret_cast<fl_world*>(file.data());
        w->magic = FL_WORLD_MAGIC, w->width = 640, w->height = 480, w->lamp[0] = w->lamp[1] = w->lamp[2] = w->noise = 1;
        std::FILE* f = std::fopen(argv[1], "wb");
        if (!f || std::fwrite(file.data(), 1, file.size(), f) != file.size() || std::fclose(f)) return puts("cannot write the scene"), 1;
    }
    static std::vector<unsigned char> memory(1 << 20);
    fl_chip* c = fl_new([](void*, uint64_t a, const void* d, uint32_t n) { __builtin_memcpy(&memory[a], d, n); return true; }, nullptr);
    if (!fl_attach(c, argv[1])) return puts("no scene"), 1;
    fl_store(c, 0x08, 1);   // the chip on
    fl_store(c, 0x104, 1);  // the sensor on
    const auto t = std::clock();
    for (int ms = 0; ms < 3000; ++ms) {
        while (fl_read(c, 0x34) >> 31) fl_store(c, 0x3C, 1);
        while (fl_read(c, 0x0C) >> 4) fl_store(c, 0x20, 0), fl_store(c, 0x28, 640 * 480), fl_store(c, 0x30, 0);
        fl_advance(c, 1'000'000);
    }
    std::printf("%.2f cores, %u frames, %u dropped\n", double(std::clock() - t) / CLOCKS_PER_SEC / 3, fl_read(c, 0x40), fl_read(c, 0x44));
}
