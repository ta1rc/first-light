// Small checks of the pieces that need no camera. Prints nothing if all is well.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "receiver.hpp"
#include "sender.hpp"
#include "sip.hpp"
#include "weather.hpp"

using namespace fl;

#define CHECK(...) \
    ((__VA_ARGS__) ? void() : void((std::printf("%s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__), ++failures)))
static int failures = 0;

static Bytes unit(size_t size, std::uint8_t header, std::uint8_t fill) {
    Bytes b{0, 0, 0, 1, header};
    for (size_t i = 0; i < size; ++i) b.push_back(static_cast<std::uint8_t>(fill + i % 7 + 1));
    return b;
}

// Two viewers who ask for a fresh picture right after each other both get one.
static void fresh_starts() {
    Sender camera(64, 64, 30);
    const std::vector<u8> grey(64 * 96, 128);
    std::vector<int> keys;
    for (int i = 0; i < 60; ++i) {
        const double now = i / 30.0;
        if (i == 20 || i == 23) camera.feedback(KeyRequest{}, now);
        const auto before = camera.numbers.keys;
        camera.picture({{grey.data(), grey.data() + 64 * 64, 64}, static_cast<std::uint32_t>(i), now}, now, [&] { return now; });
        while (camera.packet(now)) {}
        if (camera.numbers.keys > before) keys.push_back(i);
    }
    CHECK(keys.size() == 3 && keys[0] == 0 && keys[1] == 20 && keys[2] > 30 && keys[2] < 40);
}

static void packets() {
    Rtp p{65535, 123456, 7, true, kVideoType, Label{1, 2, 3, 4, 5, 6, true, false, true, 99}, {9, 8, 7}};
    const auto back = read_rtp(write(p));
    CHECK(back && back->number == 65535 && back->time == 123456 && back->last && back->payload == p.payload);
    CHECK(back && back->label && back->label->picture == 1 && back->label->reference == 2 && back->label->key && !back->label->again && back->label->first && back->label->sent_us == 99);
    // Every shorter piece of a good packet is either refused or read without touching what is not there.
    const Bytes whole = write(p);
    for (size_t n = 0; n < whole.size(); ++n) read_rtp(View(whole).first(n));

    CHECK(unwrap(3, 65534) == 65539 && unwrap(65534, 65539) == 65534 && unwrap(5, 5) == 5);

    Bytes picture = unit(20, 0x67, 1), big = unit(5000, 0x65, 3), out;
    picture.insert(picture.end(), big.begin(), big.end());
    const auto parts = split(picture);
    CHECK(parts.size() == 6);
    for (const Bytes& part : parts) CHECK(part.size() <= kPayload && join(part, out));
    CHECK(out == picture);

    const auto list = read_rtcp(write(Feedback{Nack{{10, 11, 26, 27, 65535, 3}}}, 1, 2));
    CHECK(list.size() == 1 && std::get<Nack>(list[0]).numbers == std::vector<std::uint16_t>({10, 11, 26, 27, 65535, 3}));
    const auto report = read_rtcp(write(Feedback{Report{5, 9, true, true, 1200, 33, 12, 777}}, 1, 2));
    CHECK(report.size() == 1 && std::get<Report>(report[0]).good == 5 && std::get<Report>(report[0]).broken && std::get<Report>(report[0]).stamp == 777);
}

// Sends made-up pictures through a receiver, losing the packets whose positions are listed.
struct Post {
    Receiver r;
    std::uint16_t number = 100;
    double now = 1;
    std::vector<Bytes> sent;
    void picture(std::uint16_t n, std::uint16_t reference, size_t size, std::vector<size_t> lose = {}, size_t groups = 0) {
        const auto parts = split(unit(size, n == reference ? 0x65 : 0x41, static_cast<std::uint8_t>(n)));
        const Label label{n, reference, n, 0, 0, 30, n == reference, false, false, static_cast<std::uint32_t>(now * 1e6)};
        const std::uint16_t first = number;
        std::vector<Parity> spare(groups);
        for (size_t i = 0; i < parts.size(); ++i) {
            Rtp p{number++, n * 3000U, 7, i + 1 == parts.size(), kVideoType, label, parts[i]};
            p.label->first = i == 0;
            if (groups) spare[i % groups].add(parts[i]);
            sent.push_back(write(p));
            if (!std::ranges::count(lose, i)) r.packet(sent.back(), now);
            now += 0.0001;
        }
        for (size_t g = 0; g < groups; ++g) {
            spare[g].count = static_cast<std::uint8_t>(parts.size()), spare[g].step = static_cast<std::uint8_t>(groups), spare[g].offset = static_cast<std::uint8_t>(g);
            r.packet(write(Rtp{first, n * 3000U, 7, false, kParityType, label, write(spare[g])}), now);
        }
        now += 0.033;
    }
    std::vector<int> shown() {
        std::vector<int> v;
        for (; !r.ready.empty(); r.ready.pop_front()) v.push_back(r.ready.front().label.picture);
        return v;
    }
};

static void receiving() {
    using List = std::vector<int>;
    {   // a lost packet holds everything back until it is sent again
        Post p;
        p.picture(0, 0, 3000), p.picture(1, 0, 3000, {1}), p.picture(2, 1, 3000);
        CHECK(p.shown() == List{0});
        bool asked = false;
        for (const Feedback& f : p.r.tick(p.now)) if (const auto* n = std::get_if<Nack>(&f)) asked = n->numbers == std::vector<std::uint16_t>{104};
        CHECK(asked);
        p.r.packet(p.sent[4], p.now);
        CHECK(p.shown() == (List{1, 2}) && p.r.numbers.recovered == 1);
    }
    {   // if it never comes, a picture built on an older one ends the wait, and nothing broken gets through
        Post p;
        p.picture(0, 0, 3000), p.picture(1, 0, 3000, {1}), p.picture(2, 1, 3000);
        p.now += 1, p.r.tick(p.now);
        CHECK(p.r.broken());
        p.picture(3, 2, 3000), p.picture(4, 0, 3000), p.picture(5, 4, 3000);
        CHECK(p.shown() == (List{0, 4, 5}) && !p.r.broken());
    }
    {   // spare packets: one lost packet per group needs no question
        Post p;
        p.picture(0, 0, 6000, {2}, 1), p.picture(1, 0, 6000, {3, 4}, 2), p.picture(2, 1, 2000, {1}, 1), p.picture(3, 2, 6000, {0, 2}, 2);
        CHECK(p.shown() == (List{0, 1, 2}) && p.r.numbers.rebuilt == 4);
        const Bytes same = unit(6000, 0x41, 4);
        p.r.packet(p.sent[p.sent.size() - 6], p.now);
        CHECK(!p.r.ready.empty());
    }
    {   // rebuilt bytes are the lost bytes
        Post a, b;
        a.picture(0, 0, 5500), b.picture(0, 0, 5500, {4}, 2);
        CHECK(!a.r.ready.empty() && !b.r.ready.empty() && a.r.ready.front().bytes == b.r.ready.front().bytes);
    }
    {   // packet numbers go round after 65535
        Post p;
        p.number = 65530;
        for (std::uint16_t n = 0; n < 6; ++n) p.picture(n, n ? static_cast<std::uint16_t>(n - 1) : 0, 3000, n == 2 ? std::vector<size_t>{0} : std::vector<size_t>{}, 1);
        CHECK(p.shown() == (List{0, 1, 2, 3, 4, 5}));
    }
}

static void speed() {
    Speed s;
    double now = 0;
    const auto run = [&](double seconds, double link, double base = 0) {
        double queue = 0;
        for (const double end = now + seconds; now < end; now += 0.05) {
            queue = std::clamp(queue + 50 * (s.kbps - link) / link, 0.0, 300.0);
            s.report({0, 0, true, false, static_cast<std::uint16_t>(std::min(s.kbps, link)), static_cast<std::uint16_t>(queue + base), 0, 0}, now);
        }
        return queue;
    };
    run(30, 3000);
    CHECK(s.kbps > 1800 && s.kbps < 3600);
    CHECK(run(4, 500) < 100);  // the link collapses, and four seconds later nothing is waiting any more
    CHECK(s.kbps < 560);
    run(20, 3000);
    CHECK(s.kbps > 1500);
    const double before = s.kbps;
    run(1.4, 1e6, 80);  // a longer road that looks like a queue costs at most a little more than half
    CHECK(s.kbps > 0.35 * before);
}

static void calls() {
    Answerer camera("10.0.0.2", 5060, 5004);
    Caller viewer("10.0.0.1", 40000, 40002, "10.0.0.2:5060", 42);
    const auto invite = viewer.tick(1);
    CHECK(invite.size() == 1 && viewer.tick(1.05).empty() && viewer.tick(1.15).size() == 1);  // repeated until answered
    auto r = camera.receive(invite[0], 1);
    CHECK(r.event == Answerer::Event::start && r.send.size() == 2 && camera.peer.port == 40002 && camera.peer.labels && camera.peer.one_port);
    CHECK(camera.receive(invite[0], 1.2).event == Answerer::Event::none);  // the same invitation again is not a new call
    CHECK(camera.tick(1.6).send.size() == 1);                              // the answer is repeated until it is confirmed
    CHECK(viewer.receive(r.send[0]).empty());
    const auto ack = viewer.receive(r.send[1]);
    CHECK(ack.size() == 1 && viewer.state == Caller::State::talking && viewer.peer.port == 5004 && viewer.peer.address == "10.0.0.2");
    camera.receive(ack[0], 1.7);
    CHECK(camera.tick(9).send.empty());

    Caller other("10.0.0.3", 40000, 40002, "10.0.0.2:5060", 43);
    r = camera.receive(other.tick(2)[0], 2);
    CHECK(r.event == Answerer::Event::none && other.receive(r.send.at(0)).size() == 1 && other.refusal == 486);  // busy
    CHECK(camera.receive(other.hang_up(), 2).event == Answerer::Event::none);  // a stranger cannot end the call
    r = camera.receive(viewer.hang_up(), 3);
    CHECK(r.event == Answerer::Event::end && r.send.size() == 1 && r.send[0].starts_with("SIP/2.0 200"));

    // A phone that only wants to talk is refused, not half accepted.
    std::string voice = invite[0];
    for (size_t at; (at = voice.find("m=video")) != std::string::npos;) voice.replace(at, 7, "m=audio");
    r = camera.receive(voice, 4);
    CHECK(r.event == Answerer::Event::none && r.send.at(0).starts_with("SIP/2.0 488"));
    // Someone who calls and then never confirms does not keep the camera for ever.
    camera.receive(invite[0], 10);
    for (double t = 10; t < 50; t += 0.1) if (camera.tick(t).event == Answerer::Event::end) r.event = Answerer::Event::end;
    CHECK(r.event == Answerer::Event::end);
}

static void weather() {
    Weather w(5);
    w.loss = 0.1, w.burst = 3, w.kbps = 1000;
    int lost = 0;
    double last = 0;
    for (int i = 0; i < 20000; ++i) {
        const auto t = w.carry(1000, i * 0.02);
        CHECK(!t || *t >= last);
        last = t.value_or(last);
        lost += !t;
    }
    CHECK(lost > 1700 && lost < 2300);
}

int main() {
    packets(), fresh_starts(), receiving(), speed(), calls(), weather();
    return failures ? 1 : 0;
}
