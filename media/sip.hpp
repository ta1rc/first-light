// Setting up the call: just enough SIP (RFC 3261) and SDP (RFC 8866) for one camera to be called, and one viewer to call it.
// No sockets here. Messages come in as text and go out as text.
#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fl {

inline bool same(std::string_view a, std::string_view b) {
    const auto low = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return low(x) == low(y); });
}
inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
inline std::optional<int> number(std::string_view s) {
    int v = 0;
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (error != std::errc{} || end == s.data()) return std::nullopt;
    return v;
}
// Cuts off everything up to the separator and returns it.
inline std::string_view take(std::string_view& s, char separator) {
    const size_t at = s.find(separator);
    const std::string_view head = s.substr(0, at);
    s.remove_prefix(at == std::string_view::npos ? s.size() : at + 1);
    return head;
}

struct Sip {
    std::string method, uri;  // of a request
    int status = 0;           // of an answer
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::string_view get(std::string_view name) const {
        for (const auto& [k, v] : headers)
            if (same(k, name)) return v;
        return {};
    }
};

inline std::optional<Sip> read_sip(std::string_view text) {
    if (text.size() > 16384) return std::nullopt;
    Sip m;
    std::string_view line = trim(take(text, '\n'));
    if (line.starts_with("SIP/2.0 ")) {
        const auto status = number(line.substr(8));
        if (!status || *status < 100 || *status > 699) return std::nullopt;
        m.status = *status;
    } else {
        m.method = take(line, ' ');
        m.uri = take(line, ' ');
        if (m.method.empty() || m.uri.empty() || line != "SIP/2.0") return std::nullopt;
    }
    static constexpr std::pair<char, std::string_view> kShort[] = {{'v', "Via"}, {'f', "From"}, {'t', "To"}, {'i', "Call-ID"}, {'m', "Contact"}, {'l', "Content-Length"}, {'c', "Content-Type"}};
    while (!text.empty()) {
        line = take(text, '\n');
        if (trim(line).empty()) {
            m.body = text;
            break;
        }
        if ((line[0] == ' ' || line[0] == '\t') && !m.headers.empty()) {  // continues the line before
            m.headers.back().second.append(" ").append(trim(line));
            continue;
        }
        const std::string_view name = trim(take(line, ':'));
        if (name.empty() || m.headers.size() >= 64) return std::nullopt;
        std::string full(name);
        if (name.size() == 1)
            for (const auto& [letter, word] : kShort)
                if (same(name, std::string_view(&letter, 1))) full = word;
        m.headers.emplace_back(std::move(full), trim(line));
    }
    if (const auto n = number(m.get("Content-Length")); n && *n >= 0 && static_cast<size_t>(*n) < m.body.size()) m.body.resize(static_cast<size_t>(*n));
    for (const std::string_view needed : {"Via", "From", "To", "Call-ID", "CSeq"})
        if (m.get(needed).empty()) return std::nullopt;
    return m;
}

inline std::string write(const Sip& m, std::string_view reason = {}) {
    std::string s = m.status ? "SIP/2.0 " + std::to_string(m.status) + " " + std::string(reason) : m.method + " " + m.uri + " SIP/2.0";
    s += "\r\n";
    for (const auto& [k, v] : m.headers)
        if (!same(k, "Content-Length")) s += k + ": " + v + "\r\n";
    return s + "Content-Length: " + std::to_string(m.body.size()) + "\r\n\r\n" + m.body;
}

// What one side says about the video it wants or can give.
struct Media {
    std::string address;
    int port = 0;
    int type = 96;             // how H.264 packets are marked
    bool h264 = false, one_port = false, labels = false;
    int audio_type = -1;       // the first voice format offered, to be politely declined
};

inline Media read_sdp(std::string_view text) {
    Media m;
    std::string session;
    enum { none, video, other } part = none;
    std::vector<int> types;
    while (!text.empty()) {
        const std::string_view line = trim(take(text, '\n'));
        if (line.size() < 3 || line[1] != '=') continue;
        std::string_view v = line.substr(2);
        if (line[0] == 'c' && v.starts_with("IN IP4 ")) {
            v.remove_prefix(7);
            const std::string address(take(v, '/'));
            if (part == none) session = address;
            else if (part == video) m.address = address;
        } else if (line[0] == 'm') {
            const std::string_view kind = take(v, ' ');
            const int port = number(v).value_or(0);
            part = kind == "video" && m.port == 0 && port > 0 && port < 65536 ? video : other;
            if (part == video) m.port = port;
            else if (kind == "audio" && m.audio_type < 0) take(v, ' '), take(v, ' '), m.audio_type = number(v).value_or(0);
        } else if (line[0] == 'a' && part == video) {
            if (v.starts_with("rtpmap:")) {
                v.remove_prefix(7);
                const auto type = number(v);
                take(v, ' ');
                if (type && *type >= 0 && *type < 128 && v.size() >= 10 && same(v.substr(0, 10), "H264/90000")) types.push_back(*type);
            } else if (v.starts_with("fmtp:") && !m.h264) {  // prefer the form in which large units may be cut up
                const auto type = number(v.substr(5));
                if (type && std::ranges::count(types, *type) && v.find("packetization-mode=1") != std::string_view::npos) m.type = *type, m.h264 = true;
            } else if (v == "rtcp-mux") m.one_port = true;
            else if (v.find("urn:firstlight:label") != std::string_view::npos) m.labels = true;
        }
    }
    if (!m.h264 && !types.empty()) m.type = types.front(), m.h264 = true;
    if (m.address.empty()) m.address = session;
    return m;
}

inline std::string write_sdp(const Media& m, bool sends) {
    std::string s = "v=0\r\no=- 1 1 IN IP4 " + m.address + "\r\ns=First Light\r\nc=IN IP4 " + m.address + "\r\nt=0 0\r\n";
    if (m.audio_type >= 0) s += "m=audio 0 RTP/AVP " + std::to_string(m.audio_type) + "\r\n";
    const std::string t = std::to_string(m.type);
    s += "m=video " + std::to_string(m.port) + " RTP/AVP " + t + "\r\na=rtpmap:" + t + " H264/90000\r\na=fmtp:" + t +
         " profile-level-id=42e028;packetization-mode=1\r\na=rtcp-fb:" + t + " nack\r\na=rtcp-fb:" + t + " nack pli\r\n";
    if (m.one_port) s += "a=rtcp-mux\r\n";
    if (m.labels) s += "a=extmap:1 urn:firstlight:label\r\n";
    return s + (sends ? "a=sendonly\r\n" : "a=recvonly\r\n");
}

// The camera's side. One call at a time; the owner decides nothing, the camera always picks up.
class Answerer {
public:
    enum class Event { none, start, end };
    struct Result {
        std::vector<std::string> send;
        Event event = Event::none;
    };

    Answerer(std::string address, int sip_port, int media_port) : address_(std::move(address)), sip_port_(sip_port), media_port_(media_port) {}

    Result receive(std::string_view text, double now) {
        const auto m = read_sip(text);
        Result r;
        if (!m || m->status) return r;  // garbage, or an answer to nothing
        const bool ours = in_call_ && m->get("Call-ID") == call_;
        const auto say = [&](int status, std::string_view reason, std::string body = {}) {
            r.send.push_back(answer(*m, status, reason, std::move(body)));
        };
        if (m->method == "INVITE") {
            if (in_call_ && !ours) return say(486, "Busy Here"), r;
            if (ours && m->get("CSeq") == invite_) return r.send.push_back(ok_), r;  // our answer was lost
            Media offer = read_sdp(m->body);
            if (!offer.h264 || offer.port == 0 || offer.address.empty()) return say(488, "Not Acceptable Here"), r;
            say(100, "Trying");
            peer = offer;
            Media mine = offer;
            mine.address = address_, mine.port = media_port_;
            say(200, "OK", write_sdp(mine, true));
            ok_ = r.send.back();
            call_ = m->get("Call-ID"), invite_ = m->get("CSeq");
            in_call_ = true, acknowledged_ = false;
            wait_ = 0.5, again_ = now + wait_, give_up_ = now + 32;
            r.event = Event::start;
        } else if (m->method == "ACK") {
            if (ours) acknowledged_ = true;
        } else if (m->method == "BYE") {
            if (!ours) return say(481, "Call Does Not Exist"), r;
            say(200, "OK");
            in_call_ = false;
            r.event = Event::end;
        } else if (m->method == "CANCEL" || m->method == "OPTIONS") {
            say(200, "OK");
        } else say(405, "Method Not Allowed");
        return r;
    }

    // Repeats the answer until the caller confirms it.
    Result tick(double now) {
        Result r;
        if (!in_call_ || acknowledged_ || now < again_) return r;
        if (now > give_up_) return in_call_ = false, r.event = Event::end, r;
        wait_ = std::min(wait_ * 2, 4.0);
        again_ = now + wait_;
        r.send.push_back(ok_);
        return r;
    }
    void hang_up() { in_call_ = false; }

    Media peer;

private:
    std::string answer(const Sip& to, int status, std::string_view reason, std::string body) const {
        Sip a;
        a.status = status;
        for (const auto& [k, v] : to.headers) {
            if (same(k, "Via") || same(k, "From") || same(k, "Call-ID") || same(k, "CSeq") || same(k, "Record-Route")) a.headers.emplace_back(k, v);
            if (same(k, "To")) a.headers.emplace_back(k, status > 100 && v.find(";tag=") == std::string::npos ? v + ";tag=firstlight" : v);
        }
        a.headers.emplace_back("Contact", "<sip:camera@" + address_ + ":" + std::to_string(sip_port_) + ">");
        a.headers.emplace_back("Allow", "INVITE, ACK, BYE, CANCEL, OPTIONS");
        a.headers.emplace_back("Server", "First Light");
        if (!body.empty()) a.headers.emplace_back("Content-Type", "application/sdp");
        a.body = std::move(body);
        return write(a, reason);
    }

    std::string address_, ok_, call_, invite_;
    int sip_port_, media_port_;
    bool in_call_ = false, acknowledged_ = false;
    double wait_ = 0, again_ = 0, give_up_ = 0;
};

// The viewer's side.
class Caller {
public:
    enum class State { calling, talking, refused, finished };
    State state = State::calling;
    int refusal = 0;
    Media peer;

    Caller(std::string address, int sip_port, int media_port, std::string target, std::uint32_t seed)
        : address_(std::move(address)), target_(std::move(target)), id_(std::to_string(seed)), sip_port_(sip_port), media_port_(media_port) {}

    std::vector<std::string> tick(double now) {
        if (state != State::calling || now < again_) return {};
        wait_ = ++tries_ < 30 ? 0.1 : 2.0;  // the camera may be booting, which takes it less than a second
        again_ = now + wait_;
        return {request("INVITE", 1, "", write_sdp({address_, media_port_, 96, true, true, true, -1}, false))};
    }
    std::vector<std::string> receive(std::string_view text) {
        const auto m = read_sip(text);
        if (!m || m->get("Call-ID") != "fl-" + id_) return {};
        if (m->status >= 200 && m->get("CSeq").find("INVITE") != std::string_view::npos) {
            to_ = m->get("To");
            if (m->status < 300) {
                if (state == State::calling) peer = read_sdp(m->body), state = State::talking;
            } else state = State::refused, refusal = m->status;
            return {request("ACK", 1, to_, {})};
        }
        return {};
    }
    std::string hang_up() {
        state = State::finished;
        return request("BYE", 2, to_, {});
    }

private:
    std::string request(std::string_view method, int number, std::string_view to, std::string body) const {
        const std::string me = address_ + ":" + std::to_string(sip_port_), n = std::to_string(number);
        Sip m;
        m.method = method, m.uri = "sip:camera@" + target_;
        m.headers = {{"Via", "SIP/2.0/UDP " + me + ";rport;branch=z9hG4bK" + id_ + n + (method == "ACK" ? "a" : "")}, {"Max-Forwards", "70"},
                     {"From", "<sip:viewer@" + me + ">;tag=v" + id_}, {"To", to.empty() ? "<" + m.uri + ">" : std::string(to)},
                     {"Call-ID", "fl-" + id_}, {"CSeq", n + " " + std::string(method)}, {"Contact", "<sip:viewer@" + me + ">"}};
        if (!body.empty()) m.headers.emplace_back("Content-Type", "application/sdp"), m.body = std::move(body);
        return write(m);
    }

    std::string address_, target_, id_, to_;
    int sip_port_, media_port_;
    double wait_ = 0, again_ = 0;
    int tries_ = 0;
};

}  // namespace fl
