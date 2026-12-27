// A whole call on an imaginary clock: real encoder, real packets, imaginary network. The same seed gives the same call.
//
//   call WIDTH HEIGHT in.nv12 SECONDS reference|key LOSS BURST DELAY_MS JITTER_MS KBPS SEED [KBPS_AFTER_HALF]
//
// Quality counts what the viewer sees: while the picture is frozen, the old picture is compared with the new scene.
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>

#include "receiver.hpp"
#include "sender.hpp"
#include "weather.hpp"

using namespace fl;

int main(int argc, char** argv) {
    if (argc < 12) return 2;
    const int w = std::stoi(argv[1]), h = std::stoi(argv[2]);
    const auto size = static_cast<size_t>(w * h * 3 / 2);
    std::vector<Bytes> clip;
    std::FILE* in = std::fopen(argv[3], "rb");
    for (Bytes f(size); in && std::fread(f.data(), 1, size, in) == size;) clip.push_back(f);
    if (clip.empty()) return 1;
    const double seconds = std::stod(argv[4]);
    const Recovery how = std::string(argv[5]) == "key" ? Recovery::key : Recovery::reference;
    Weather there(static_cast<unsigned>(std::stoi(argv[11]))), back(static_cast<unsigned>(std::stoi(argv[11])) + 1000);
    there.loss = std::stod(argv[6]), there.burst = std::stod(argv[7]);
    there.delay_ms = back.delay_ms = std::stod(argv[8]), there.jitter_ms = back.jitter_ms = std::stod(argv[9]);
    there.kbps = std::stod(argv[10]), back.loss = there.loss / 2;
    const double after = argc > 12 ? std::stod(argv[12]) : there.kbps;

    Sender sender(w, h, 30, how);
    Receiver receiver;
    receiver.can_repair = how == Recovery::reference;
    std::deque<std::pair<double, Bytes>> road, home;
    std::map<std::uint16_t, std::shared_ptr<Reference>> pictures;  // to compare what is shown, without decoding again
    std::shared_ptr<Reference> screen;
    std::vector<double> delays, gaps;
    double quality = 0, worst_gap = 0, last_shown = 0, frozen = 0;
    int samples = 0, frame = 0;
    std::map<std::uint32_t, double> taken;
    const auto pick = [](std::vector<double> v, double q) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))];
    };
    for (int ms = 0; ms < static_cast<int>(seconds * 1000); ++ms) {
        const double now = 1 + ms / 1000.0;
        if (ms == static_cast<int>(seconds * 500)) there.kbps = after;
        if (const char* sudden = std::getenv("FROM_CABLE"); sudden && (ms == 0 || ms == 8000)) {  // a good cable for the first eight seconds
            static const Weather bad = there, bad_back = back;
            there = ms ? bad : Weather(1), back = ms ? bad_back : Weather(2);
        }
        if (ms * 30 / 1000 >= frame) {
            // Forwards, then backwards, so that a short clip can loop without a jump.
            const size_t n = clip.size(), k = static_cast<size_t>(frame) % (2 * n), at = k < n ? k : 2 * n - 1 - k;
            const Nv12 image{clip[at].data(), clip[at].data() + w * h, w};
            sender.picture({image, static_cast<std::uint32_t>(frame), now}, now, [&] { return now + 0.004; });
            taken[static_cast<std::uint32_t>(std::llround(now * 90000))] = now;
            pictures[static_cast<std::uint16_t>(sender.numbers.pictures - 1)] = sender.newest();
            if (screen && now > 3) {  // how good is what is on the screen, compared with the scene now?
                double error = 0;
                for (int y = 0; y < h; y += 2)
                    for (int x = 0; x < w; ++x) error += std::pow(*screen->planes[0].at(x, y) - image.y[y * w + x], 2);
                quality += 10 * std::log10(255.0 * 255.0 / std::max(error / (w * h / 2), 0.01));
                ++samples;
            }
            ++frame;
        }
        while (auto b = sender.packet(now))
            if (const auto t = there.carry(b->size(), now)) road.emplace_back(*t, std::move(*b));
        for (; !road.empty() && road.front().first <= now; road.pop_front()) {
            if (!is_rtcp(road.front().second)) receiver.packet(road.front().second, now);
            else for (const Feedback& f : read_rtcp(road.front().second)) if (const auto* e = std::get_if<Echo>(&f)) receiver.echo(*e, now);
        }
        for (const Feedback& f : receiver.tick(now)) {
            Bytes b = write(f, 1, 2);
            if (const auto t = back.carry(b.size(), now)) home.emplace_back(*t, std::move(b));
        }
        for (; !home.empty() && home.front().first <= now; home.pop_front())
            for (const Feedback& f : read_rtcp(home.front().second))
                if (const auto answer = sender.feedback(f, now))
                    if (Bytes b = write(*answer, 2, 1); const auto t = there.carry(b.size(), now)) road.emplace_back(*t, std::move(b));
        if (std::getenv("TRACE") && ms % 250 == 0)
            std::fprintf(stderr, "%6.2f target %5.0f queue %4.0f rtt %3.0f qp %d shown %llu skipped %llu keys %llu repairs %llu held %llu resent %llu broken %d waiting %.0f\n", now, sender.speed.kbps,
                         receiver.queue_ms(), 1000 * receiver.rtt(), sender.latest_qp, static_cast<unsigned long long>(receiver.numbers.shown),
                         static_cast<unsigned long long>(receiver.numbers.skipped), static_cast<unsigned long long>(sender.numbers.keys),
                         static_cast<unsigned long long>(sender.numbers.repairs), static_cast<unsigned long long>(sender.numbers.held),
                         static_cast<unsigned long long>(sender.numbers.resent), receiver.broken(), sender.waiting_kbit());
        for (; !receiver.ready.empty(); receiver.ready.pop_front()) {
            const Ready& r = receiver.ready.front();
            screen = pictures[r.label.picture];
            if (now > 3) {
                delays.push_back(1000 * (now - taken[r.time]));
                const double gap = 1000 * (now - last_shown);
                gaps.push_back(gap);
                worst_gap = std::max(worst_gap, gap);
                if (gap > 150) frozen += gap - 33;
            }
            last_shown = now;
        }
    }
    std::printf(R"({"shown":%llu,"skipped":%llu,"breaks":%llu,"keys":%llu,"repairs":%llu,"resent":%llu,"recovered":%llu,"kbps":%.0f,"target":%.0f,)"
                R"("delay_median":%.0f,"delay_95":%.0f,"delay_99":%.0f,"longest_gap":%.0f,"frozen_ms_per_min":%.0f,"psnr":%.2f})" "\n",
                static_cast<unsigned long long>(receiver.numbers.shown), static_cast<unsigned long long>(receiver.numbers.skipped),
                static_cast<unsigned long long>(receiver.numbers.breaks), static_cast<unsigned long long>(sender.numbers.keys),
                static_cast<unsigned long long>(sender.numbers.repairs), static_cast<unsigned long long>(sender.numbers.resent),
                static_cast<unsigned long long>(receiver.numbers.recovered), static_cast<double>(sender.numbers.bytes) * 8 / 1000 / seconds, sender.speed.kbps,
                pick(delays, 0.5), pick(delays, 0.95), pick(delays, 0.99), worst_gap, frozen / (seconds - 2) * 60, quality / std::max(samples, 1));
}
