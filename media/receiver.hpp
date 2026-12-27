// The viewer's end: puts packets back in order, asks for missing ones while that still helps, and gives up at the right
// moment. A picture is only released if everything it is based on was released too, so nothing broken is ever shown.
#pragma once

#include <algorithm>
#include <deque>
#include <map>
#include <set>

#include "rtp.hpp"

namespace fl {

struct Ready {
    Bytes bytes;
    Label label;
    std::uint32_t time = 0;
    double first = 0, complete = 0;  // when its first and last packets came
    int packets = 0, resent = 0;
};

class Receiver {
public:
    struct Numbers {
        std::uint64_t packets = 0, missing = 0, recovered = 0, rebuilt = 0, shown = 0, skipped = 0, breaks = 0, bytes = 0;
    };
    Numbers numbers;
    bool can_repair = true;   // the camera can build on an older picture
    double patience = 0.180;  // seconds to wait for a missing packet before giving its picture up

    void packet(View bytes, double now) {
        auto p = read_rtp(bytes);
        if (!p || !p->label) return;
        if (p->type == kParityType) return spare(*p, bytes.size(), now);
        if (p->type != kVideoType) return;
        ++numbers.packets;
        numbers.bytes += bytes.size();
        recent_.push_back({now, bytes.size()});
        const std::int64_t n = started_ ? unwrap(p->number, newest_) : p->number;
        if (!started_) started_ = true, newest_ = n - 1, next_ = n;
        if (n < next_ || packets_.contains(n)) return;  // old, or a copy
        if (n > newest_ + 3000) return;                 // nonsense
        expect(n, true, now);
        if (const auto it = missing_.find(n); it != missing_.end()) {
            if (it->second.asked) ++numbers.recovered;
            missing_.erase(it);
        }
        if (!p->label->again) delay(*p->label, now);
        newest_picture_ = any_picture_ ? std::max(newest_picture_, unwrap(p->label->picture, newest_picture_)) : p->label->picture;
        any_picture_ = true;
        if (const auto k = unwrap(p->label->picture, newest_picture_); (broken_ || !missing_.empty()) && stands_alone(*p->label) && k > repair_) repair_ = k, repair_at_ = now;
        packets_.emplace(n, Held{std::move(*p), now});
        rebuild(now);
        assemble(now);
    }

    void echo(const Echo& e, double now) {
        const auto ms = static_cast<std::uint16_t>(static_cast<std::uint16_t>(static_cast<std::int64_t>(now * 1000)) - e.stamp);
        if (ms < 3000) rtt_ += (std::max(ms / 1000.0, 0.001) - rtt_) * (heard_echo_ ? 0.15 : 1.0), heard_echo_ = true;
    }

    // Call often. Returns feedback to send.
    std::vector<Feedback> tick(double now) {
        std::vector<Feedback> out;
        Nack nack;
        for (auto& [n, m] : missing_) {
            const bool first = m.asked == 0 && now >= m.since + (spares_ ? 0.008 : 0.002);  // a spare packet may be on its way
            if (first || (m.asked && now >= m.last + rtt_ * 1.3 + 0.010)) {
                nack.numbers.push_back(static_cast<std::uint16_t>(n));
                m.last = now;
                ++m.asked;
            }
            if (nack.numbers.size() == 200) break;
        }
        // Waiting longer than this freezes the picture for longer than starting afresh would.
        if (!missing_.empty() && now > missing_.begin()->second.since + std::max(patience, 1.6 * rtt_) + queue_ / 1000) give_up();
        assemble(now);
        if (!nack.numbers.empty() && !broken_) out.emplace_back(std::move(nack));
        if (any_picture_ && now >= next_report_) {
            out.emplace_back(report(now));
            next_report_ = now + (broken_ || !missing_.empty() ? 0.020 : 0.050);
        }
        return out;
    }

    std::deque<Ready> ready;
    double rtt() const { return rtt_; }
    double queue_ms() const { return queue_; }
    bool broken() const { return broken_; }

private:
    struct Held {
        Rtp packet;
        double at;
    };
    struct Spare {
        Parity parity;
        Label label;
        std::uint32_t time;
    };
    struct Missing {
        double since, last;
        int asked;
    };

    // Everything up to `last` has been sent. What is not here is missing.
    void expect(std::int64_t last, bool here, double now) {
        for (std::int64_t k = std::max(newest_ + 1, next_); k <= last; ++k)
            if (k < last || !here) missing_.emplace(k, Missing{now, now, 0}), ++numbers.missing, ++window_missing_;
        window_expected_ += static_cast<int>(std::max<std::int64_t>(last - newest_, 0));
        newest_ = std::max(newest_, last);
    }

    void spare(const Rtp& p, size_t bytes, double now) {
        const auto parity = read_parity(p.payload);
        numbers.bytes += bytes;
        recent_.push_back({now, bytes});
        spares_ = true;
        if (!parity || !started_) return;
        const std::int64_t first = unwrap(p.number, newest_), end = first + parity->count;
        if (end <= next_ || first > newest_ + 3000) return;
        expect(end - 1, false, now);
        parities_.emplace(first, Spare{*parity, *p.label, p.time});
        rebuild(now);
        assemble(now);
    }

    // If only one of the packets that a spare one covers is missing, it is the difference between the spare and the others.
    void rebuild(double now) {
        parities_.erase(parities_.begin(), parities_.lower_bound(next_ - 255));
        for (auto& [first, s] : parities_) {
            if (missing_.empty()) return;
            std::int64_t gone = -1;
            int holes = 0;
            for (int i = s.parity.offset; i < s.parity.count; i += s.parity.step)
                if (first + i < next_ || !packets_.contains(first + i)) gone = first + i, ++holes;
            if (holes != 1 || gone < next_ || !missing_.contains(gone)) continue;
            Parity rest = s.parity;
            for (int i = rest.offset; i < rest.count; i += rest.step)
                if (first + i != gone) rest.add(packets_.at(first + i).packet.payload);
            if (rest.size == 0 || rest.size > rest.sum.size()) continue;
            rest.sum.resize(rest.size);
            Rtp p{static_cast<std::uint16_t>(gone), s.time, 0, gone == first + rest.count - 1, kVideoType, s.label, std::move(rest.sum)};
            p.label->first = gone == first;
            packets_.emplace(gone, Held{std::move(p), now});
            missing_.erase(gone);
            ++numbers.rebuilt;
        }
    }

    // Compares each packet's travel time with the best seen in the last ten seconds. The two clocks need not agree.
    void delay(const Label& l, double now) {
        const auto ms = static_cast<double>(static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::uint64_t>(now * 1e6)) - l.sent_us)) / 1000;
        while (!best_.empty() && best_.back().second >= ms) best_.pop_back();
        best_.emplace_back(now, ms);
        while (best_.front().first < now - 10) best_.pop_front();
        queue_ += (ms - best_.front().second - queue_) * 0.3;
        // The camera slows down when packets queue, and then a queue shrinks. One that stays the same is not a queue but
        // a longer road: a phone that went from Wi-Fi to mobile, for example.
        if (std::abs(queue_ - level_) > 20) level_ = queue_, level_since_ = now;
        if (level_ > 40 && now > level_since_ + 1.5) best_.clear(), best_.emplace_back(now, ms), queue_ = level_ = 0;
    }

    void assemble(double now) {
        while (release(packets_.find(next_), now)) {}
        if (!broken_ && missing_.empty()) return;
        // Something is missing. Has a newer picture arrived that does not need it?
        for (auto it = packets_.begin(); it != packets_.end(); ++it) {
            const Label& l = *it->second.packet.label;
            if (it->first <= next_ || !l.first || !stands_alone(l)) continue;
            if (!release(it, now)) continue;
            forget();
            while (release(packets_.find(next_), now)) {}
            return;
        }
    }

    // A key picture, or one based on something already shown.
    bool stands_alone(const Label& l) const { return l.key || shown_.contains(unwrap(l.reference, good_)); }

    // If the picture that starts here is complete, takes it out. Returns whether it did.
    bool release(std::map<std::int64_t, Held>::iterator first, double now) {
        if (first == packets_.end()) return false;
        const std::uint32_t time = first->second.packet.time;  // the same in all its packets
        std::int64_t end = first->first;
        auto it = first;
        while (it != packets_.end() && it->first == end && it->second.packet.time == time && !it->second.packet.last) ++it, ++end;
        if (it == packets_.end() || it->first != end) return false;
        Ready r;
        r.label = *first->second.packet.label;
        r.time = time;
        r.first = 1e18;
        bool sound = it->second.packet.time == time && r.label.first;
        for (auto k = first; k != std::next(it); ++k) {
            sound = join(k->second.packet.payload, r.bytes) && sound;
            r.first = std::min(r.first, k->second.at);
            r.resent += k->second.packet.label->again;
            ++r.packets;
        }
        packets_.erase(first, std::next(it));
        next_ = end + 1;
        const std::int64_t picture = unwrap(r.label.picture, good_), base = unwrap(r.label.reference, picture);
        if (sound && (r.label.key || shown_.contains(base))) {
            broken_ = false;
            good_ = picture;
            any_good_ = true;
            if (r.label.key) shown_.clear();
            shown_.insert(picture);
            if (shown_.size() > 16) shown_.erase(shown_.begin());  // the encoder does not go back further
            ++numbers.shown;
            r.complete = now;
            ready.push_back(std::move(r));
        } else {
            ++numbers.skipped;
            if (!broken_) broken_ = true, ++numbers.breaks;
        }
        return true;
    }

    void forget() {  // everything before the next packet we want
        packets_.erase(packets_.begin(), packets_.lower_bound(next_));
        missing_.erase(missing_.begin(), missing_.lower_bound(next_));
    }

    // Leaves the damaged picture and starts reading at the next one.
    void give_up() {
        if (!broken_) broken_ = true, ++numbers.breaks;
        ++numbers.skipped;
        const std::int64_t gap = missing_.begin()->first;
        auto it = packets_.upper_bound(gap);
        // The next picture begins after a packet that ends one, or where the time changes.
        for (; it != packets_.end(); ++it) {
            const auto before = packets_.find(it->first - 1);
            if (before != packets_.end() && before->second.packet.last) break;
        }
        next_ = it == packets_.end() ? newest_ + 1 : it->first;
        forget();
    }

    Report report(double now) {
        while (!recent_.empty() && recent_.front().first < now - 0.5) recent_.pop_front();
        if (recent_.empty() || recent_.back().first < now - 0.15) queue_ *= 0.8;  // silence: old news about a queue is no news
        size_t bytes = 0;
        for (const auto& [t, n] : recent_) bytes += n;
        if (now >= window_end_) {
            loss_ = window_expected_ ? static_cast<double>(window_missing_) / window_expected_ : 0;
            window_expected_ = window_missing_ = 0;
            window_end_ = now + 0.5;
        }
        // One failed attempt to get a packet again is enough. Asking for a repair costs the same trip as asking a second
        // time, and helps even if more is missing. If a repair is already coming in, let it finish.
        const double wait = can_repair && rtt_ >= 0.150 ? 0.010 : rtt_ * 1.3 + 0.025 + queue_ / 1000;
        const bool late = !missing_.empty() && now > missing_.begin()->second.since + wait;
        const bool help = (broken_ || late) && now > repair_at_ + 0.050 + rtt_ * 0.3;
        return {static_cast<std::uint16_t>(good_), static_cast<std::uint16_t>(newest_picture_), any_good_, help,
                static_cast<std::uint16_t>(std::min(static_cast<double>(bytes) * 8 / 500, 65535.0)),
                static_cast<std::uint16_t>(std::clamp(queue_, 0.0, 65535.0)), static_cast<std::uint8_t>(std::min(loss_ * 255, 255.0)),
                static_cast<std::uint16_t>(static_cast<std::int64_t>(now * 1000))};
    }

    bool spares_ = false, heard_echo_ = false, started_ = false, any_picture_ = false, any_good_ = false, broken_ = false;
    std::int64_t newest_ = 0, next_ = 0, good_ = 0, newest_picture_ = 0;
    std::map<std::int64_t, Held> packets_;
    std::map<std::int64_t, Missing> missing_;
    std::multimap<std::int64_t, Spare> parities_;
    std::set<std::int64_t> shown_;
    std::deque<std::pair<double, size_t>> recent_;
    std::deque<std::pair<double, double>> best_;
    double rtt_ = 0.050, queue_ = 0, next_report_ = 0, window_end_ = 0, loss_ = 0, repair_at_ = -1, level_ = 0, level_since_ = 0;
    std::int64_t repair_ = -1;
    int window_expected_ = 0, window_missing_ = 0;
};

}  // namespace fl
