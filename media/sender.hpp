// The camera's end of the call: decides how good each picture may be and what it is based on, and answers feedback.
// No sockets and no clock in here: time is a number that comes in, so a test can run an hour in a second.
#pragma once

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <map>

#include "h264.hpp"
#include "rtp.hpp"

namespace fl {

// How fast may we send? Speeds up gently, and slows down as soon as packets begin to wait in a queue somewhere, which
// happens before any are lost.
class Speed {
public:
    double kbps = 800;
    double lowest = 120, highest = 6000;

    void report(const Report& r, double now) {
        const double dt = std::clamp(now - last_, 0.0, 0.2);
        last_ = now;
        if (r.queue_ms > 60 || (r.loss > 38 && r.queue_ms > 40)) {
            if (now < hold_) return;  // the last change has not reached the viewer yet
            // If we send more than arrives, then what arrives is exactly what the link can carry.
            if (proven_ == 0 || kbps > 1.2 * r.kbps) proven_ = std::max<double>(r.kbps, lowest);
            kbps = std::min(kbps, proven_) * (r.queue_ms > 200 ? 0.5 : 0.8);
            // At half of that, a queue has to shrink. If it does not, it is no queue, and slowing down further is pointless.
            if (r.queue_ms < 150) kbps = std::max(kbps, 0.5 * proven_);
            hold_ = now + 0.2 + 1.5 * r.queue_ms / 1000;  // and what is already waiting has to drain first
            gentle_ = now + 4;
        } else if (r.queue_ms < 30) {  // loss without a queue is the radio's fault, and slowing down would not help
            if (now > hold_ && proven_ > 0) kbps = std::max(kbps, 0.9 * proven_), proven_ = 0;  // drained: back to what worked
            // Never far beyond what has been shown to arrive: a still scene sends little and proves nothing.
            if (kbps < std::max(400.0, 2.0 * r.kbps)) kbps *= 1 + dt * (now < gentle_ ? 0.05 : 0.35);
        }
        kbps = std::clamp(kbps, lowest, highest);
    }

private:
    double last_ = 0, hold_ = 0, gentle_ = 0, proven_ = 0;
};

// Which QP gives a picture of the right size? Six steps of QP halve the bits, so one number per kind of picture is enough
// to remember.
class Budget {
public:
    int choose(double bits, bool key, int previous) const {
        const double k = key ? key_ : inter_;
        const int qp = static_cast<int>(std::lround(6 * std::log2(k / std::max(bits, 200.0))));
        return std::clamp(key ? qp : std::clamp(qp, previous - 4, previous + 8), 18, 48);
    }
    void learn(const Picture& p) {
        const double k = static_cast<double>(p.bits()) * std::exp2(p.qp / 6.0);
        double& mean = p.key ? key_ : inter_;
        mean += (k - mean) * (k > mean ? 0.6 : 0.25);
    }

private:
    double key_ = 6e7, inter_ = 1.2e7;
};

enum class Recovery { reference, key };  // after a loss: build on what the viewer has, or start again

class Sender {
public:
    struct Numbers {
        std::uint64_t pictures = 0, keys = 0, repairs = 0, retries = 0, held = 0, spare = 0, packets = 0, resent = 0, bytes = 0;
    };
    Sender(int width, int height, int rate, Recovery recovery = Recovery::reference)
        : encoder_(width, height, rate), rate_(rate), recovery_(recovery) {}

    Speed speed;
    Numbers numbers;
    std::uint32_t source = 0x464C0001;
    std::uint8_t type = kVideoType;
    bool labels = true;    // the other side is a First Light viewer
    double latest_encode_ms = 0;
    int latest_qp = 30;

    struct Shot {
        Nv12 image;
        std::uint32_t frame;
        double taken;      // seconds, when the light fell
    };

    // `clock` is asked how long the encoding took. A simulation gives a made-up answer.
    // Returns false if the picture was left out because older ones are still waiting to leave. Fewer pictures now are
    // better than all of them late.
    bool picture(const Shot& s, double now, const std::function<double()>& clock) {
        if (broken_ && recovery_ == Recovery::reference) queue_.clear(), queued_ = 0;  // built on something that never arrived
        if (static_cast<double>(queued_) * 8 > 60 * speed.kbps) return ++numbers.held, false;
        // At most two fresh starts a second, because they are large. One that is asked for sooner comes later, but it comes.
        if (asked_ && now > last_key_ + 0.5) want_key_ = true, asked_ = false, last_key_ = now;
        std::optional<std::uint32_t> reference;
        const std::uint32_t next = encoder_.next_number();
        bool repair = false;
        if (next > 0 && !want_key_) reference = next - 1;
        if (broken_) {
            repair = true;
            if (recovery_ == Recovery::reference && good_ && encoder_.can_use(*good_)) reference = good_;
            else reference.reset();
        }
        const bool key = !reference;
        // What is still waiting to leave counts against this picture.
        const double waiting = static_cast<double>(queued_) * 8, share = 1000 * speed.kbps / rate_ / (1 + spare_share_);
        const double budget = std::max(share * (key ? 4.0 : 1.0) - 0.5 * waiting, share * 0.25);
        const int qp = budget_.choose(budget, key, latest_qp);
        Picture p = encoder_.encode(s.image, qp, reference);
        budget_.learn(p);
        if (static_cast<double>(p.bits()) > 1.8 * budget && qp < 46) {  // the scene changed: try once more
            p = encoder_.encode(s.image, std::min(qp + std::max(3, static_cast<int>(6 * std::log2(static_cast<double>(p.bits()) / budget))), 48), reference);
            budget_.learn(p);
            ++numbers.retries;
        }
        encoder_.accept(p);
        const double done = clock();
        latest_encode_ms = 1000 * (done - now);
        latest_qp = p.key ? p.qp + 2 : p.qp;
        ++numbers.pictures;
        numbers.keys += p.key;
        numbers.repairs += repair && !p.key;
        if (broken_ || p.key) repaired_at_ = p.number, broken_ = want_key_ = false;

        const auto tenths = [](double seconds) { return static_cast<std::uint16_t>(std::clamp(seconds * 1e4, 0.0, 65535.0)); };
        const Label label{static_cast<std::uint16_t>(p.number), static_cast<std::uint16_t>(p.reference), static_cast<std::uint16_t>(s.frame),
                          tenths(now - s.taken), tenths(done - now), static_cast<std::uint8_t>(p.qp), p.key, false, false, 0};
        std::vector<Bytes> parts = split(p.bytes);
        for (size_t i = 0; i < parts.size(); ++i) {
            Rtp r{number_++, static_cast<std::uint32_t>(std::llround(s.taken * 90000)), source, i + 1 == parts.size(), type, std::nullopt, std::move(parts[i])};
            if (labels) r.label = label, r.label->first = i == 0;
            queued_ += r.payload.size();
            queue_.push_back({std::move(r), p.number});
        }
        if (labels && loss_ > 0.01 && parts.size() < 250) spare_packets(label, parts.size(), repair || p.key);
        return true;
    }

    // The next packet to put on the network, or nothing if it is better to wait. A burst would fill the queue of a slow link.
    std::optional<Bytes> packet(double now) {
        if (queue_.empty() || now < next_send_) return std::nullopt;
        Waiting w = std::move(queue_.front());
        queue_.pop_front();
        if (!w.packet.label || !w.packet.label->again) queued_ -= w.packet.payload.size();
        if (w.packet.label) w.packet.label->sent_us = static_cast<std::uint32_t>(static_cast<std::uint64_t>(now * 1e6));
        Bytes b = write(w.packet);
        next_send_ = std::max(next_send_, now - 0.002) + static_cast<double>(b.size()) * 8 / (2500 * speed.kbps);
        ++numbers.packets;
        numbers.bytes += b.size();
        const std::uint16_t number = w.packet.number;
        if (w.packet.type == kParityType) return b;
        sent_[number] = std::move(w);
        order_.push_back(number);
        if (order_.size() > 2048) sent_.erase(order_.front()), order_.pop_front();
        return b;
    }
    double next_send() const { return queue_.empty() ? 1e18 : next_send_; }

    // Returns what to send back, if anything.
    std::optional<Feedback> feedback(const Feedback& f, double now) {
        if (const auto* nack = std::get_if<Nack>(&f)) {
            size_t room = static_cast<size_t>(speed.kbps * 1000 / 8 * 0.15);  // repeating too much makes a full link worse
            for (size_t i = nack->numbers.size(); i-- > 0;) {
                const auto it = sent_.find(nack->numbers[i]);
                if (it == sent_.end() || it->second.picture + 0U < repaired_at_) continue;  // nobody needs it any more
                const size_t bytes = it->second.packet.payload.size();
                if (bytes > room) break;
                room -= bytes;
                Waiting w = it->second;
                if (w.packet.label) w.packet.label->again = true;
                else queued_ += w.packet.payload.size();
                queue_.push_front(std::move(w));
                ++numbers.resent;
            }
        } else if (std::holds_alternative<KeyRequest>(f)) {
            asked_ = true;
        } else if (const auto* report = std::get_if<Report>(&f)) {
            const Report& r = *report;
            const Echo echo{r.stamp};
            const std::uint32_t next = encoder_.next_number();
            if (next == 0) return echo;
            const auto full = [&](std::uint16_t v) { return unwrap(v, next - 1); };
            speed.report(r, now);
            loss_ += (r.loss / 255.0 - loss_) * (r.loss / 255.0 > loss_ ? 0.1 : 0.01);  // quick to fear, slow to trust
            if (r.any && full(r.good) >= 0) good_ = static_cast<std::uint32_t>(full(r.good));
            // A complaint from before our last repair could arrive says nothing new.
            if (r.broken && full(r.newest) >= repaired_at_) {
                if (recovery_ == Recovery::key && now < last_key_ + 0.3) return echo;
                broken_ = true;
                last_key_ = now;
            }
            return echo;
        }
        return std::nullopt;
    }
    double waiting_kbit() const { return static_cast<double>(queued_) * 8 / 1000; }
    void recover_with(Recovery r) { recovery_ = r; }
    void want_key() { want_key_ = true; }
    std::shared_ptr<Reference> newest() const { return encoder_.newest(); }

private:
    // The more packets get lost, the more spare ones go along. Everything after a repair depends on it, so it gets more.
    void spare_packets(const Label& label, size_t count, bool precious) {
        const double want = static_cast<double>(count) * std::min(loss_ * (precious ? 5 : 2.5), 1.0);
        const auto groups = static_cast<size_t>(std::clamp(std::ceil(want), 1.0, static_cast<double>(count)));
        const size_t from = queue_.size() - count;
        std::vector<Parity> spare(groups);
        for (size_t i = 0; i < count; ++i) spare[i % groups].add(queue_[from + i].packet.payload);
        const Waiting first = queue_[from];
        for (size_t g = 0; g < groups; ++g) {
            spare[g].count = static_cast<std::uint8_t>(count), spare[g].step = static_cast<std::uint8_t>(groups), spare[g].offset = static_cast<std::uint8_t>(g);
            Rtp r{first.packet.number, first.packet.time, source, false, kParityType, label, write(spare[g])};
            queued_ += r.payload.size();
            queue_.push_back({std::move(r), first.picture});
            ++numbers.spare;
        }
        spare_share_ += (static_cast<double>(groups) / static_cast<double>(count) - spare_share_) * 0.1;
    }

    struct Waiting {
        Rtp packet;
        std::uint32_t picture;
    };
    Encoder encoder_;
    Budget budget_;
    int rate_;
    Recovery recovery_;
    std::uint16_t number_ = 1000;
    std::deque<Waiting> queue_;
    size_t queued_ = 0;
    std::map<std::uint16_t, Waiting> sent_;
    std::deque<std::uint16_t> order_;
    double next_send_ = 0, last_key_ = -1, loss_ = 0, spare_share_ = 0;
    std::optional<std::uint32_t> good_;
    std::uint32_t repaired_at_ = 0;
    bool broken_ = false, want_key_ = false, asked_ = false;
};

}  // namespace fl
