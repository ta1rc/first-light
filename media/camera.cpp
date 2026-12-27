// The program on the camera. Waits for a call, then sends pictures until the caller hangs up.
//
//   camera --source /dev/video0 --address 10.0.2.15 [--sip 5060] [--media 5004] [--realtime]
//
// One thread waits for whichever comes first: a picture, a packet, a command, or the moment to send the next packet.
#include <poll.h>
#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <cstdio>
#include <string>

#include "sender.hpp"
#include "sip.hpp"
#include "socket.hpp"
#include "source.hpp"

using namespace fl;

namespace {

constexpr int kWidth = 640, kHeight = 480, kRate = 30;

struct Call {
    Sender sender;
    Address video, feedback;
    double heard;
};

class Camera {
public:
    Camera(std::string source, const std::string& address, int sip, int media)
        : where_(std::move(source)), sip_(address, sip), media_(address, media), feedback_(address, media + 1), answerer_(address, sip, media) {}

    [[noreturn]] void run() {
        for (;;) {
            const double now = seconds();
            const double wake = std::min(next_status_, call_ ? call_->sender.next_send() : 1e18);
            pollfd waits[] = {{sip_.fd, POLLIN, 0}, {media_.fd, POLLIN, 0}, {feedback_.fd, POLLIN, 0}, {commands_open_ ? 0 : -1, POLLIN, 0}, {source_ ? source_->fd() : -1, POLLIN, 0}};
            ::poll(waits, 5, std::clamp(static_cast<int>((wake - now) * 1000 + 0.9), 0, 100));
            messages();
            packets(media_);
            packets(feedback_);
            if (waits[3].revents) commands();
            pictures();
            if (call_) {
                while (auto b = call_->sender.packet(seconds())) media_.send(*b, call_->video);
                if (call_->sender.labels && seconds() > call_->heard + 10) {
                    std::puts("{\"event\":\"the viewer went silent\"}");
                    answerer_.hang_up();
                    end();
                }
            }
            status();
        }
    }

private:
    void messages() {
        Address from;
        while (const auto bytes = sip_.receive(from)) act(answerer_.receive(text(*bytes), seconds()), from), caller_ = from;
        act(answerer_.tick(seconds()), caller_);
    }
    void act(const Answerer::Result& r, const Address& to) {
        for (const std::string& s : r.send) sip_.send(s, to);
        if (r.event == Answerer::Event::end) end();
        if (r.event != Answerer::Event::start) return;
        const Media& p = answerer_.peer;
        const Address video(p.address, p.port), feedback(p.address, p.one_port ? p.port : p.port + 1);
        // Other phones cannot say which picture they have. They can only ask for a fresh start.
        call_.emplace(Call{Sender(kWidth, kHeight, kRate, p.labels ? recovery_ : Recovery::key), video, feedback, seconds()});
        call_->sender.labels = p.labels;
        call_->sender.type = static_cast<std::uint8_t>(p.type);
        eye_ = Eye(kWidth, kHeight, kRate);
        std::printf("{\"event\":\"call\",\"from\":\"%s\",\"port\":%d}\n", p.address.c_str(), p.port);
    }
    void end() {
        call_.reset();
        source_.reset();
        std::puts("{\"event\":\"hung up\"}");
    }

    void packets(Udp& socket) {
        Address from;
        while (const auto bytes = socket.receive(from)) {
            if (!call_ || !is_rtcp(*bytes)) continue;
            // Behind a router, the address in the invitation is not where packets come from. Answer the real one, but only
            // if the caller could know who we are: the feedback has to name our stream.
            if (bytes->size() >= 20 && get32(*bytes, 16) == call_->sender.source && !(from == call_->video) && call_->sender.labels) call_->video = call_->feedback = from;
            call_->heard = seconds();
            for (const Feedback& f : read_rtcp(*bytes))
                if (const auto answer = call_->sender.feedback(f, seconds())) media_.send(write(*answer, call_->sender.source, 0), call_->feedback);
        }
    }

    void pictures() {
        if (!call_) return;
        if (!source_) {
            if (seconds() < next_try_) return;
            next_try_ = seconds() + 0.1;
            try {
                source_ = open_camera(where_, kWidth, kHeight, kRate);
                source_->set(eye_.settings());
                std::puts("{\"event\":\"camera ready\"}");
            } catch (const std::exception&) {
                return;  // not there yet; the call goes on, and the last picture stays on the screen
            }
        }
        try {
            std::optional<Frame> newest;
            while (auto f = source_->take()) {  // if several are waiting, only the newest is worth sending
                if (newest) source_->give_back(newest->buffer), ++late_;
                newest = f;
            }
            if (!newest) return;
            if (newest->broken) ++broken_;
            else {
                if (const auto s = eye_.look(source_->light(), newest->image)) source_->set(*s);
                call_->sender.picture({newest->image, newest->number, newest->taken}, seconds(), seconds);
                encode_ms_ = std::max(encode_ms_, call_->sender.latest_encode_ms);
            }
            source_->give_back(newest->buffer);
        } catch (const std::exception& e) {
            std::printf("{\"event\":\"%s\"}\n", e.what());
            source_.reset();
        }
    }

    void commands() {
        std::vector<std::string> lines;
        commands_open_ = input_.read(lines);
        for (const std::string& line : lines) {
            if (line != "recover key" && line != "recover reference") continue;
            recovery_ = line == "recover key" ? Recovery::key : Recovery::reference;
            if (call_ && call_->sender.labels) call_->sender.recover_with(recovery_);
        }
    }

    void status() {
        if (seconds() < next_status_) return;
        next_status_ = seconds() + 0.5;
        if (!call_) return;
        const auto& n = call_->sender.numbers;
        const Settings& s = eye_.settings();
        const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
        std::printf(R"({"pictures":%llu,"keys":%llu,"repairs":%llu,"held":%llu,"resent":%llu,"late":%llu,"unusable":%llu,"target":%.0f,"slowest_encode":%.1f,)"
                    R"("exposure":%d,"gain":%d,"red":%d,"blue":%d,"camera":%s%s})" "\n",
                    u(n.pictures), u(n.keys), u(n.repairs), u(n.held), u(n.resent), u(late_), u(broken_), call_->sender.speed.kbps, encode_ms_, s.exposure_us, s.gain, s.red,
                    s.blue, source_ ? "true" : "false", source_ ? source_->health().c_str() : "");
        encode_ms_ = 0;
    }

    std::string where_;
    Udp sip_, media_, feedback_;
    Answerer answerer_;
    Address caller_;
    std::optional<Call> call_;
    std::unique_ptr<Source> source_;
    Eye eye_{kWidth, kHeight, kRate};
    Recovery recovery_ = Recovery::reference;
    double next_try_ = 0, next_status_ = 0, encode_ms_ = 0;
    std::uint64_t late_ = 0, broken_ = 0;
    Lines input_;
    bool commands_open_ = true;
};

}  // namespace

int main(int argc, char** argv) {
    std::string source = "/dev/video0", address = "127.0.0.1";
    int sip = 5060, media = 5004;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i], v = i + 1 < argc ? argv[i + 1] : "";
        if (a == "--source") source = v, ++i;
        else if (a == "--address") address = v, ++i;
        else if (a == "--sip") sip = number(v).value_or(sip), ++i;
        else if (a == "--media") media = number(v).value_or(media), ++i;
        else if (a == "--realtime") {
            sched_param p{};
            p.sched_priority = 40;  // ahead of ordinary programs, behind the kernel's interrupt threads
            if (::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &p) != 0) std::fputs("cannot run in real time\n", stderr);
        } else return std::fprintf(stderr, "camera: what is %s?\n", argv[i]), 2;
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    be_prompt();
    try {
        Camera(source, address, sip, media).run();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "camera: %s\n", e.what());
        return 1;
    }
}
