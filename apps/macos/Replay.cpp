#include "Replay.hpp"

#include <cerrno>
#include <fcntl.h>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace ps5::ui {
namespace {
std::vector<uint8_t> read_capture(const std::filesystem::path& path) {
    // Check the opened descriptor. A FIFO must not block the UI before fstat.
    struct File {
        int fd;
        ~File() { if (fd >= 0) close(fd); }
    } file{open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
    if (file.fd < 0) throw std::runtime_error("capture_open_failed");
    struct stat info{};
    if (fstat(file.fd, &info) != 0) throw std::runtime_error("capture_stat_failed");
    if (!S_ISREG(info.st_mode)) throw std::runtime_error("capture_not_regular");
    if (info.st_size < 0 || info.st_size > static_cast<off_t>(gpu::max_capture_bytes))
        throw std::runtime_error("capture_too_large");

    // Read one extra byte to detect growth since fstat.
    std::vector<uint8_t> bytes(info.st_size + 1);
    std::size_t used = 0;
    while (used < bytes.size()) {
        const auto count = read(file.fd, bytes.data() + used, bytes.size() - used);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::runtime_error("capture_read_failed");
        if (!count) break;
        used += count;
    }
    if (used + 1 != bytes.size()) throw std::runtime_error("capture_size_changed");
    bytes.resize(used);
    return bytes;
}

const char* color_name(gpu::ColorOp op) {
    switch (op) {
    case gpu::ColorOp::identity: return "Identity";
    case gpu::ColorOp::swap_rb: return "Swap red and blue";
    case gpu::ColorOp::invert: return "Invert";
    }
    throw std::logic_error("unknown_color_op");
}
}

Replay Replay::load(const std::filesystem::path& path) {
    Replay result;
    result.capture = gpu::decode_capture(read_capture(path));
    result.frames.reserve(result.capture.draws.size());
    gpu::replay(result.capture, [&](const gpu::Frame& frame) {
        result.frames.push_back(frame);
        return 0;
    });
    return result;
}

std::string Replay::diagnostics(std::size_t index) const {
    const auto& draw = capture.draws.at(index);
    const auto& frame = frames.at(index);
    std::ostringstream out;
    out << "Offline replay   Frame " << index + 1 << " of " << frames.size()
        << "\nQueue " << capture.queue_id << "   Fence " << frame.draw.fence
        << std::hex
        << "\nSubmit PC  0x" << draw.submit_pc
        << "\nFlip PC    0x" << draw.flip_pc
        << "\nCommands   0x" << draw.commands_address
        << "\nShader     0x" << draw.shader_address
        << "\nTexture    0x" << draw.texture_address
        << std::dec << "   v" << frame.texture_version
        << "\n" << color_name(frame.shaders.color_op) << "   Gain " << frame.shaders.gain
        << "\nRecorded events"
        << "\nSubmit → Complete → Flip → "
        << (draw.sync.back().kind == gpu::SyncKind::presented ? "Presented" : "Discard");
    return out.str();
}
}
