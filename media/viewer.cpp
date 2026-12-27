// The other end of the call. Rings the camera, repairs what the network breaks, and hands whole pictures to the screen.
//
//   viewer CAMERA_ADDRESS SIP_PORT MEDIA_PORT
//
// Between the camera and this program sits a piece of bad network (weather.hpp). Lines on standard input change it:
//   weather LOSS BURST DELAY_MS JITTER_MS KBPS      key
//   recover reference|key      quit
// Standard output carries records: length (4 bytes, little end first), then JSON, a zero byte, and the picture if any.
#include <poll.h>

#include <cstdio>
#include <queue>
#include <random>
#include <sstream>

#include "receiver.hpp"
#include "sip.hpp"
#include "socket.hpp"
#include "weather.hpp"

using namespace fl;

namespace {

void record(const std::string& json, View picture = {}) {
    const auto n = static_cast<std::uint32_t>(json.size() + 1 + picture.size());
    const std::array<char, 4> head{static_cast<char>(n), static_cast<char>(n >> 8), static_cast<char>(n >> 16), static_cast<char>(n >> 24)};
    std::fwrite(head.data(), 1, 4, stdout);
    std::fwrite(json.c_str(), 1, json.size() + 1, stdout);
    std::fwrite(picture.data(), 1, picture.size(), stdout);
    std::fflush(stdout);
}

template <class... T>
std::string format(const char* pattern, T... values) {
    std::string s(1024, 0);
    s.resize(static_cast<size_t>(std::snprintf(s.data(), s.size(), pattern, values...)));
    return s;
}

struct Road {  // packets on their way through the weather
    Weather weather;
    std::deque<std::pair<double, Bytes>> packets;
    std::uint64_t lost = 0;
    void put(View b, double now) {
        if (const auto t = weather.carry(b.size(), now)) packets.emplace_back(*t, Bytes(b.begin(), b.end()));
        else ++lost;
    }
};

}  // namespace

int main(int argc, char** argv) try {
    if (argc != 4) return std::fputs("viewer CAMERA_ADDRESS SIP_PORT MEDIA_PORT\n", stderr), 2;
    be_prompt();
    const std::string host = argv[1];
    const int sip_port = std::stoi(argv[2]), media_port = std::stoi(argv[3]);
    const Address camera_sip(host, sip_port), camera_media(host, media_port);
    const std::uint32_t seed = std::random_device{}();
    Udp sip("127.0.0.1", 0), media("127.0.0.1", 0);
    Caller call("127.0.0.1", sip.port(), media.port(), host + ":" + std::to_string(sip_port), seed);
    Receiver receiver;
    Road down{Weather(seed), {}, 0}, up{Weather(seed + 1), {}, 0};
    const std::uint32_t me = seed | 1, them = 0x464C0001;
    double next_status = 0, next_hello = 0, last_heard = seconds();
    Lines input;
    bool open = true, talking = false;

    while (open) {
        double now = seconds();
        pollfd waits[] = {{sip.fd, POLLIN, 0}, {media.fd, POLLIN, 0}, {0, POLLIN, 0}};
        ::poll(waits, 3, talking ? 1 : 20);
        now = seconds();
        Address from;
        for (const std::string& s : call.tick(now)) sip.send(s, camera_sip);
        while (const auto b = sip.receive(from))
            for (const std::string& s : call.receive(text(*b))) sip.send(s, camera_sip);
        if (call.state == Caller::State::refused) {
            record(format(R"({"kind":"refused","status":%d})", call.refusal));
            return 1;
        }
        if (call.state == Caller::State::talking && !talking) talking = true, last_heard = now, record(R"({"kind":"talking"})");

        while (const auto b = media.receive(from)) last_heard = now, down.put(*b, now);
        for (; !down.packets.empty() && down.packets.front().first <= now; down.packets.pop_front()) {
            const Bytes& b = down.packets.front().second;
            if (!is_rtcp(b)) receiver.packet(b, now);
            else for (const Feedback& f : read_rtcp(b)) if (const auto* e = std::get_if<Echo>(&f)) receiver.echo(*e, now);
        }
        for (const Feedback& f : receiver.tick(now)) up.put(write(f, me, them), now);
        if (talking && receiver.numbers.packets == 0 && now >= next_hello)  // opens the way back through a router
            media.send(write(Feedback{Nack{}}, me, them), camera_media), next_hello = now + 0.1;
        for (; !up.packets.empty() && up.packets.front().first <= now; up.packets.pop_front()) media.send(up.packets.front().second, camera_media);

        for (; !receiver.ready.empty(); receiver.ready.pop_front()) {
            const Ready& r = receiver.ready.front();
            const Label& l = r.label;
            record(format(R"({"kind":"picture","picture":%u,"reference":%u,"frame":%u,"key":%s,"qp":%u,"wait":%.1f,"encode":%.1f,"first":%.6f,"complete":%.6f,"packets":%d,"resent":%d,"bytes":%zu})",
                          l.picture, l.reference, l.frame, l.key ? "true" : "false", l.qp, l.wait / 10.0, l.encode / 10.0, r.first, r.complete, r.packets, r.resent, r.bytes.size()), r.bytes);
        }
        if (now >= next_status) {
            const auto& n = receiver.numbers;
            const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
            next_status = now + 0.25;
            record(format(R"({"kind":"network","now":%.6f,"talking":%s,"silent":%.2f,"packets":%llu,"lost":%llu,"missing":%llu,"recovered":%llu,"rebuilt":%llu,"shown":%llu,"skipped":%llu,"breaks":%llu,"bytes":%llu,"rtt":%.0f,"queue":%.0f,"broken":%s})",
                          now, talking ? "true" : "false", now - last_heard, u(n.packets), u(down.lost), u(n.missing), u(n.recovered), u(n.rebuilt), u(n.shown), u(n.skipped), u(n.breaks), u(n.bytes), 1000 * receiver.rtt(),
                          receiver.queue_ms(), receiver.broken() ? "true" : "false"));
        }
        if (!waits[2].revents) continue;
        std::vector<std::string> lines;
        open = input.read(lines);
        for (const std::string& line : lines) {
            std::istringstream in(line);
            std::string word;
            in >> word;
            if (word == "weather") {
                Weather& w = down.weather;
                if (in >> w.loss >> w.burst >> w.delay_ms >> w.jitter_ms >> w.kbps)
                    up.weather.loss = w.loss / 2, up.weather.burst = 1, up.weather.delay_ms = w.delay_ms, up.weather.jitter_ms = w.jitter_ms;
            } else if (word == "recover") in >> word, receiver.can_repair = word == "reference";
            else if (word == "key") media.send(write(Feedback{KeyRequest{}}, me, them), camera_media);
            else if (word == "quit") open = false;
        }
    }
    if (talking) sip.send(call.hang_up(), camera_sip);
} catch (const std::exception& e) {
    std::fprintf(stderr, "viewer: %s\n", e.what());
    return 1;
}
