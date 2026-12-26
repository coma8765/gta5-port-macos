#pragma once
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace ps5::cpu {
// Private single-owner diagnostic. No guest addresses or code in the ordinary log.
class FexN0 {
    using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
    static File create(const std::string& path) {
        int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) throw std::runtime_error("n0_create");
        File out(::fdopen(fd, "wb"), &std::fclose);
        if (!out) {
            ::close(fd);
            throw std::runtime_error("n0_fdopen");
        }
        return out;
    }
    static void finish(File& f) {
        const bool bad = std::ferror(f.get());
        if (std::fclose(f.release()) || bad) throw std::runtime_error("n0_write");
    }
    File sites{nullptr, &std::fclose};
    std::array<uint64_t, 2049> trace{};
    std::vector<uint32_t> lengths, events;
    std::vector<uint64_t> times;
    static uint64_t boundary(const char* key) {
        const char* value = std::getenv(key);
        if (!value) throw std::invalid_argument(key);
        const auto end = value + std::string_view(value).size();
        uint64_t n{};
        const auto result = std::from_chars(value, end, n);
        if (result.ec != std::errc{} || result.ptr != end || !n)
            throw std::invalid_argument(key);
        return n;
    }
    const uint64_t begin = boundary("PS5_FEX_N0_BEGIN"), end = boundary("PS5_FEX_N0_END");
    bool recording{}, finished{};
public:
    FexN0() {
        if (end <= begin) throw std::invalid_argument("n0_window");
    }
    template<class Memory>
    uint64_t* site(Memory& memory, uint64_t pc, uint64_t size, uint64_t count, uint64_t* id) {
        if (finished) return nullptr;
        if (!sites) sites = create("n0-sites.tsv");
        if (lengths.size() >= (1u << 23) || count > 255 || size > 4096 || size > UINT64_MAX - pc)
            throw std::runtime_error("n0_span");
        *id = lengths.size();
        lengths.push_back(count);
        std::fprintf(sites.get(), "%llu\t%llu\t%llu\t", *id, pc, count);
        for (uint64_t i = 0; i < size; ++i) {
            const auto* byte = memory.text(pc + i);
            if (!byte) throw std::runtime_error("n0_text");
            std::fprintf(sites.get(), "%02x", unsigned(*byte));
        }
        std::fputc('\n', sites.get());
        return trace.data();
    }
    void reset() { trace[0] = 0; }
    void record(uint64_t entered, uint64_t retired, uint64_t ns) {
        if (!recording) return;
        if (!entered || entered > 2048 || entered != trace[0]) throw std::runtime_error("n0_entries");
        // Only the final block can leave early. A fault can refund its entire span.
        for (uint64_t i = 1; i <= entered; ++i) {
            const uint32_t id = trace[i];
            uint64_t n = lengths.at(id);
            if (i == entered && retired < n) n = retired;
            if (n > retired) throw std::runtime_error("n0_prefix");
            events.push_back((id << 9) | ((i == 1) << 8) | uint32_t(n));
            retired -= n;
        }
        if (retired) throw std::runtime_error("n0_charges");
        times.push_back(ns);
    }
    void frame(uint64_t sequence) {
        if (sequence == begin) {
            recording = true;
            std::fprintf(stderr, "FEX_N0 diagnostic only\n");
        } else if (recording) {
            const auto name = "n0-" + std::to_string(sequence);
            auto stream = create(name + ".bin");
            auto durations = create(name + ".ns");
            if (std::fwrite(events.data(), sizeof(uint32_t), events.size(), stream.get()) != events.size() ||
                std::fwrite(times.data(), sizeof(uint64_t), times.size(), durations.get()) != times.size())
                throw std::runtime_error("n0_short_write");
            finish(stream);
            finish(durations);
            events.clear();
            times.clear();
            if (sequence == end) {
                recording = false;
                finished = true;
                if (sites) finish(sites);
            } else if (sites && std::fflush(sites.get())) throw std::runtime_error("n0_flush");
        }
    }
};
}
