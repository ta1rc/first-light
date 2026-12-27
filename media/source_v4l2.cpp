// The camera behind the Linux driver. Pictures are read where the chip wrote them; nothing is copied.
#ifdef __linux__
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <vector>

#include "source.hpp"

namespace fl {
namespace {

constexpr std::uint32_t kMeter = V4L2_CID_USER_BASE | 0x1002;

class Driver final : public Source {
public:
    Driver(const std::string& path, int width, int height, int rate) : fd_(::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC)) {
        if (fd_ < 0) throw std::runtime_error("cannot open " + path);
        try {
            start(width, height, rate);
        } catch (...) {
            close();
            throw;
        }
    }
    ~Driver() override { close(); }
    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;

    int fd() const override { return fd_; }

    std::optional<Frame> take() override {
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, b.memory = V4L2_MEMORY_MMAP;
        if (::ioctl(fd_, VIDIOC_DQBUF, &b) != 0) {
            if (errno == EAGAIN) return std::nullopt;
            throw std::runtime_error("the camera is gone");
        }
        const auto* at = static_cast<const u8*>(buffers_[b.index].at);
        const double taken = static_cast<double>(b.timestamp.tv_sec) + static_cast<double>(b.timestamp.tv_usec) / 1e6;
        return Frame{{at, at + stride_ * height_, stride_}, b.sequence, taken, (b.flags & V4L2_BUF_FLAG_ERROR) != 0, static_cast<int>(b.index)};
    }
    void give_back(int buffer) override {
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, b.memory = V4L2_MEMORY_MMAP, b.index = static_cast<std::uint32_t>(buffer);
        (void)::ioctl(fd_, VIDIOC_QBUF, &b);
    }
    void set(const Settings& s) override {
        const std::array<std::pair<std::uint32_t, int>, 4> all{{{V4L2_CID_EXPOSURE, s.exposure_us}, {V4L2_CID_ANALOGUE_GAIN, s.gain}, {V4L2_CID_RED_BALANCE, s.red}, {V4L2_CID_BLUE_BALANCE, s.blue}}};
        for (const auto& [id, value] : all) {
            v4l2_control c{id, value};
            (void)::ioctl(fd_, VIDIOC_S_CTRL, &c);
        }
    }
    Light light() override {
        std::array<std::uint32_t, 4> v{};
        v4l2_ext_control c{};
        c.id = kMeter, c.size = sizeof v, c.p_u32 = v.data();
        v4l2_ext_controls all{};
        all.which = V4L2_CTRL_WHICH_CUR_VAL, all.count = 1, all.controls = &c;
        (void)::ioctl(fd_, VIDIOC_G_EXT_CTRLS, &all);
        return {{v[0], v[1], v[2]}, v[3]};
    }
    std::string health() const override {  // "name value" lines from the driver, turned into JSON
        std::ifstream f("/sys/kernel/debug/firstlight/stats");
        std::string out, name, value;
        while (f >> name >> value) {
            if (name.ends_with(':')) name.pop_back();
            out += ",\"" + name + "\":" + value;
        }
        return out;
    }

private:
    struct Mapped {
        void* at;
        size_t size;
    };
    void ask(unsigned long request, void* argument, const char* what) const {
        if (::ioctl(fd_, request, argument) != 0) throw std::runtime_error(std::string("the camera refused: ") + what);
    }
    void start(int width, int height, int rate) {
        v4l2_format f{};
        f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        f.fmt.pix.width = static_cast<std::uint32_t>(width), f.fmt.pix.height = static_cast<std::uint32_t>(height), f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
        ask(VIDIOC_S_FMT, &f, "the picture format");
        if (static_cast<int>(f.fmt.pix.width) != width || static_cast<int>(f.fmt.pix.height) != height) throw std::runtime_error("the camera has another picture size");
        stride_ = static_cast<int>(f.fmt.pix.bytesperline), height_ = height;
        v4l2_streamparm p{};
        p.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        p.parm.capture.timeperframe = {1, static_cast<std::uint32_t>(rate)};
        ask(VIDIOC_S_PARM, &p, "the picture rate");
        v4l2_requestbuffers r{};
        r.count = 4, r.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, r.memory = V4L2_MEMORY_MMAP;
        ask(VIDIOC_REQBUFS, &r, "memory");
        for (std::uint32_t i = 0; i < r.count; ++i) {
            v4l2_buffer b{};
            b.type = r.type, b.memory = r.memory, b.index = i;
            ask(VIDIOC_QUERYBUF, &b, "a buffer");
            void* at = ::mmap(nullptr, b.length, PROT_READ, MAP_SHARED, fd_, b.m.offset);
            if (at == MAP_FAILED) throw std::runtime_error("cannot map a buffer");
            buffers_.push_back({at, b.length});
            ask(VIDIOC_QBUF, &b, "a buffer");
        }
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ask(VIDIOC_STREAMON, &type, "to start");
    }
    void close() {
        for (const Mapped& m : buffers_) ::munmap(m.at, m.size);
        ::close(fd_);
    }

    int fd_, stride_ = 0, height_ = 0;
    std::vector<Mapped> buffers_;
};

}  // namespace

std::unique_ptr<Source> open_camera(const std::string& where, int width, int height, int rate) { return std::make_unique<Driver>(where, width, height, rate); }

}  // namespace fl
#endif
