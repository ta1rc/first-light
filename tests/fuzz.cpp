// Strangers can send anything. This takes good messages, damages them at random, and feeds them to everything that listens.
// Built with checks that stop the program at the first bad memory access.   fuzz [SECONDS] [SEED]
#include <chrono>
#include <cstdio>
#include <random>
#include <string>

#include "receiver.hpp"
#include "sender.hpp"
#include "sip.hpp"

using namespace fl;

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? std::stod(argv[1]) : 10;
    std::mt19937 dice(argc > 2 ? static_cast<unsigned>(std::stoi(argv[2])) : 1);
    const auto below = [&](size_t n) { return static_cast<size_t>(dice()) % std::max<size_t>(n, 1); };

    // Good messages to start from.
    std::vector<Bytes> media, control;
    std::vector<std::string> phone;
    std::vector<std::uint8_t> grey(64 * 64 * 3 / 2, 128);
    Sender sender(64, 64, 30);
    for (int i = 0; i < 6; ++i) {
        for (size_t k = 0; k < grey.size(); k += 3) grey[k] = static_cast<std::uint8_t>(dice());
        sender.feedback(Feedback{Report{static_cast<std::uint16_t>(i), 0, true, false, 5000, 0, 60, 0}}, i);
        sender.picture({{grey.data(), grey.data() + 64 * 64, 64}, static_cast<std::uint32_t>(i), static_cast<double>(i)}, i, [&] { return i + 0.001; });
        for (double t = i; auto b = sender.packet(t); t += 0.1) media.push_back(*b);
    }
    control.push_back(write(Feedback{Nack{{1, 2, 3, 900, 1000, 1001}}}, 1, 2)), control.push_back(write(Feedback{KeyRequest{}}, 1, 2));
    control.push_back(write(Feedback{Report{3, 5, true, true, 900, 20, 9, 1}}, 1, 2)), control.push_back(write(Feedback{Echo{5}}, 1, 2));
    Answerer answerer("10.0.0.2", 5060, 5004);
    Caller caller("10.0.0.1", 4000, 4002, "10.0.0.2:5060", 9);
    phone.push_back(caller.tick(1).at(0));
    for (const std::string& s : answerer.receive(phone[0], 1).send) phone.push_back(s);
    phone.push_back(caller.hang_up());
    static const std::string words[] = {"m=video 65536", "a=rtpmap:", "H264/90000", ":", "\r\n", "\r\n\r\n", "SIP/2.0 ", "Content-Length: -1", "Content-Length: 99999999999", " ", "\0", "a=fmtp:96 ", "c=IN IP4 ", "INVITE"};

    const auto damage = [&](auto& b) {
        for (size_t times = 1 + below(6); times--;) {
            const size_t at = below(b.size());
            using Byte = typename std::remove_reference_t<decltype(b)>::value_type;
            switch (below(6)) {
                case 0: if (!b.empty()) b[at] = static_cast<Byte>(dice()); break;
                case 1: if (!b.empty()) b[at] = static_cast<Byte>(static_cast<unsigned>(b[at]) ^ 1U << below(8)); break;
                case 2: b.resize(at); break;
                case 3: b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), below(20), static_cast<Byte>(dice())); break;
                case 4: b.erase(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + below(b.size() - at))); break;
                default: {
                    const std::string& w = words[below(std::size(words))];
                    b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), w.begin(), w.end());
                }
            }
        }
    };

    const auto begin = std::chrono::steady_clock::now();
    std::uint64_t rounds = 0;
    while (std::chrono::steady_clock::now() - begin < std::chrono::duration<double>(seconds)) {
        Receiver receiver;
        Answerer camera("10.0.0.2", 5060, 5004);
        Caller viewer("10.0.0.1", 4000, 4002, "10.0.0.2:5060", 9);
        double now = 1;
        for (int i = 0; i < 400; ++i, ++rounds) {
            now += 0.003;
            Bytes m = media[below(media.size())];
            if (below(3)) damage(m);
            receiver.packet(m, now);
            receiver.tick(now);
            receiver.ready.clear();
            Bytes c = control[below(control.size())];
            if (below(4)) damage(c);
            if (is_rtcp(c)) for (const Feedback& f : read_rtcp(c)) {
                sender.feedback(f, 10 + now);
                if (const auto* e = std::get_if<Echo>(&f)) receiver.echo(*e, now);
            }
            std::string s = phone[below(phone.size())];
            if (below(4)) damage(s);
            camera.receive(s, now), camera.tick(now), viewer.receive(s), read_sdp(s);
        }
    }
    std::printf("%llu rounds, nothing broke\n", static_cast<unsigned long long>(rounds));
}
