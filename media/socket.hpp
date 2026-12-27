// The few lines of UDP that the camera and the viewer share.
#pragma once

#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace fl {

inline double seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// macOS saves power by letting timers of quiet programs ring up to 15 ms late. That is half a picture.
inline void be_prompt() {
#ifdef __APPLE__
    ::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

struct Address {
    sockaddr_in in{};
    Address() { in.sin_family = AF_INET; }
    Address(const std::string& host, int port) : Address() {
        in.sin_port = htons(static_cast<std::uint16_t>(port));
        ::inet_pton(AF_INET, host.c_str(), &in.sin_addr);
    }
    bool valid() const { return in.sin_port != 0 && in.sin_addr.s_addr != 0; }
    bool operator==(const Address& o) const { return in.sin_port == o.in.sin_port && in.sin_addr.s_addr == o.in.sin_addr.s_addr; }
};

class Udp {
public:
    Udp(const std::string& host, int port) : fd(::socket(AF_INET, SOCK_DGRAM, 0)) {
        const Address a(host, port);
        const int big = 1 << 20;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
        ::fcntl(fd, F_SETFL, O_NONBLOCK);
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&a.in), sizeof a.in) != 0) throw std::runtime_error("port " + std::to_string(port) + " is taken");
    }
    Udp(const Udp&) = delete;
    Udp& operator=(const Udp&) = delete;
    ~Udp() { ::close(fd); }

    int port() const {
        Address a;
        socklen_t n = sizeof a.in;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a.in), &n);
        return ntohs(a.in.sin_port);
    }
    template <class Range>
    void send(const Range& bytes, const Address& to) const {
        if (to.valid()) (void)!::sendto(fd, bytes.data(), bytes.size(), 0, reinterpret_cast<const sockaddr*>(&to.in), sizeof to.in);
    }
    // The bytes stay valid until the next call.
    std::optional<std::span<const std::uint8_t>> receive(Address& from) {
        socklen_t n = sizeof from.in;
        const auto got = ::recvfrom(fd, buffer_.data(), buffer_.size(), 0, reinterpret_cast<sockaddr*>(&from.in), &n);
        if (got < 0) return std::nullopt;
        return std::span<const std::uint8_t>(buffer_.data(), static_cast<size_t>(got));
    }

    const int fd;

private:
    std::vector<std::uint8_t> buffer_ = std::vector<std::uint8_t>(65536);
};

// Lines from a pipe. The standard streams keep bytes to themselves, where poll() cannot see them.
class Lines {
public:
    // Reads what is there. Returns false when the other side has closed.
    bool read(std::vector<std::string>& lines) {
        char bytes[1024];
        const auto got = ::read(0, bytes, sizeof bytes);
        if (got <= 0) return false;
        part_.append(bytes, static_cast<size_t>(got));
        for (size_t end; (end = part_.find('\n')) != std::string::npos; part_.erase(0, end + 1)) lines.push_back(part_.substr(0, end));
        return true;
    }

private:
    std::string part_;
};

inline std::string_view text(std::span<const std::uint8_t> b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

}  // namespace fl
