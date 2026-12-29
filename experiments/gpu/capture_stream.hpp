#pragma once
#include "gpu/submission.hpp"
#include "save.hpp"
#include "offline_display.hpp"

#include <bit>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <zlib.h>

namespace ps5::gpu::stream {
namespace fs = std::filesystem;
inline constexpr size_t max_events = 65536, max_ranges = 4096, max_payload = 128u << 20;
inline constexpr size_t max_journal = 16u << 20;
inline constexpr auto index_name = "stream.ps5gpu";

inline void require(bool ok, const char* reason) {
    if (!ok) throw Error{reason, 0, 0, 0, "stream"};
}

inline uint32_t checksum(std::span<const uint8_t> bytes) {
    return crc32(0, bytes.data(), static_cast<uInt>(bytes.size()));
}

// Including the embedded CRC would yield the same CRC residue for every valid file.
inline uint32_t submission_checksum(std::span<const uint8_t> bytes) {
    require(bytes.size() >= 4, "truncated_submission");
    return checksum(bytes.first(bytes.size() - 4));
}

// PS5S v1 stays unchanged. Additional large snapshots and unresolved
// ranges have their own little-endian, address-based record.
inline std::vector<uint8_t> encode_ranges(std::span<const Resource> extra,
                                          std::span<const BufferRange> missing) {
    require(extra.size() <= max_ranges && missing.size() <= max_ranges, "too_many_capture_ranges");
    std::vector<uint8_t> bytes;
    auto append = [&](uint64_t n) {
        for (unsigned i = 0; i != 8; ++i) bytes.push_back(uint8_t(n >> (i * 8)));
    };
    append(extra.size());
    append(missing.size());
    size_t remaining = max_payload;
    for (auto& r : extra) {
        require(!r.bytes.empty() && r.bytes.size() <= remaining, "capture_range_limit");
        remaining -= r.bytes.size();
        append(r.address);
        append(r.bytes.size());
        bytes.insert(bytes.end(), r.bytes.begin(), r.bytes.end());
    }
    for (auto r : missing) {
        append(r.address);
        append(r.bytes);
    }
    return bytes;
}

// Global dispatch order and per-queue serials are different coordinates.
// A suspended graphics queue consumes a serial without submitting a buffer.
class Order {
    std::map<Word, Word> last;
public:
    void observe(Word queue, Word sequence) {
        require(queue && sequence, "invalid_queue_position");
        auto& prior = last[queue];
        require(!prior || sequence == prior + 1, "queue_sequence_gap");
        prior = sequence;
    }
};

inline constexpr auto rejection_name = "rejected.ps5gpu";
inline constexpr size_t range_limit = max_payload + 16 + 32 * max_ranges;
inline constexpr size_t rejection_limit = max_submission_bytes + range_limit + max_journal;

inline bool diagnostic_token(std::string_view value) {
    return !value.empty() && value.size() <= 128 &&
           value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
               std::string_view::npos;
}

// Inspired by AnyPS5 7251c7a8 SubmissionCapture.cpp and FrameCapture.cpp.
// Accepted work may remain unretired (e.g. REWIND). A rejected attempt
// is separate and never consumes a submission index.
class Writer {
    fs::path directory;
    int fd = -1;
    Order order;
    size_t count{}, length{};
    size_t remaining;
    uint32_t crc{};
    bool pending{}, seen_graphics{};

    void record(std::string line) {
        line += '\n';
        require(line.size() <= max_journal - length, "capture_index_limit");
        size_t done{};
        while (done < line.size()) {
            auto n = write(fd, line.data() + done, line.size() - done);
            if (n < 0 && errno == EINTR) continue;
            require(n > 0, "capture_index_write");
            done += size_t(n);
        }
        crc = crc32(crc, reinterpret_cast<const Bytef*>(line.data()), line.size());
        length += line.size();
    }

public:
    explicit Writer(const fs::path& root, size_t payload_limit = SIZE_MAX, bool missing_prefix = false)
        : directory(root), remaining(payload_limit) {
        require(mkdir(directory.c_str(), 0700) == 0, "capture_directory_create");
        fd = open((directory / index_name).c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        require(fd >= 0, "capture_index_create");
        try {
            record("PS5GPU 1");
            if (missing_prefix) record("missing_prefix");
        }
        catch (...) { close(fd); throw; }
    }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    ~Writer() { if (fd >= 0) close(fd); }

    void limit() {
        require(!pending, "invalid_capture_limit");
        record("capture_limit");
    }

    bool submit(const SubmissionCapture& capture, std::span<const Resource> extra = {},
                std::span<const BufferRange> missing = {}, const OfflineDisplay* display = nullptr,
                bool fresh_graphics = false) {
        require(!pending, "invalid_capture_submit");
        if (count == max_events && remaining != SIZE_MAX) {
            limit();
            return false;
        }
        require(count < max_events, "invalid_capture_submit");
        if (display) display->validate();
        auto bytes = encode_submission(capture);
        auto ranges = encode_ranges(extra, missing);
        // Charge both files before creating either. Index and rejection have separate caps.
        if (bytes.size() > remaining || ranges.size() > remaining - bytes.size()) {
            limit();
            return false;
        }
        if (remaining != SIZE_MAX) remaining -= bytes.size() + ranges.size();
        order.observe(capture.queue_id, capture.sequence);
        const auto id = std::to_string(count + 1);
        auto path = directory / id;
        require(mkdir(path.c_str(), 0700) == 0, "capture_event_create");
        save_capture((path / "frame.ps5s").c_str(), bytes);
        save_capture((path / "ranges.bin").c_str(), ranges);
        record("submit " + id + " " + std::to_string(capture.queue_id) + " " +
               std::to_string(capture.sequence) + " " + std::to_string(submission_checksum(bytes)) + " " +
               std::to_string(checksum(ranges)));
        if (capture.queue_id == 1 && !seen_graphics) {
            seen_graphics = true;
            if (fresh_graphics && capture.sequence != 1) record("fresh_graphics");
        }
        if (display) {
            // Preserve the original record for legacy readers. The extended
            // record carries an explicit base and a bounded descriptor count.
            const bool legacy = !display->start && display->addresses.size() == 2;
            std::string line = legacy ? "display" : "display_range";
            auto append = [&](auto value) { line += " " + std::to_string(value); };
            append(display->handle);
            append(display->width);
            append(display->height);
            if (!legacy) {
                append(display->start);
                append(display->addresses.size());
            }
            for (auto address : display->addresses) append(address);
            append(display->mode);
            append(display->pitch);
            append(display->format);
            record(std::move(line));
        }
        ++count;
        pending = true;
        return true;
    }
    void suspend(Word queue, Word serial) {
        require(!pending, "invalid_capture_suspend");
        order.observe(queue, serial);
        record("suspend " + std::to_string(queue) + " " + std::to_string(serial));
    }
    void clock(uint64_t tick) {
        require(pending, "unexpected_capture_clock");
        record("clock " + std::to_string(tick));
    }
    void retire() {
        require(pending, "unexpected_capture_retire");
        record("retire " + std::to_string(count));
        pending = false;
    }
    // Only after sealing the prefix. Never advance order, serials or event count.
    void rejected(std::string_view stage, std::string_view reason,
                  const SubmissionCapture* capture = nullptr, bool inventoried = false,
                  std::span<const Resource> extra = {}, std::span<const BufferRange> missing = {},
                  const OfflineDisplay* display = nullptr, bool fresh = false,
                  std::span<const uint64_t> ticks = {}) const {
        require(fd == -1 && !pending && diagnostic_token(stage) && diagnostic_token(reason) &&
                ticks.size() <= max_submission_words && (capture || !inventoried), "invalid_rejection");
        std::vector<uint8_t> frame, ranges;
        if (capture) {
            auto trial = order;
            trial.observe(capture->queue_id, capture->sequence);
            frame = encode_submission(*capture);
            ranges = encode_ranges(extra, missing);
        }
        if (display) display->validate();
        std::vector<uint8_t> data{'P','S','5','R',1};
        auto put = [&](uint64_t n) {
            for (unsigned i = 0; i < 8; ++i) data.push_back(uint8_t(n >> (8*i)));
        };
        auto token = [&](std::string_view t) {
            put(t.size());
            data.insert(data.end(), t.begin(), t.end());
        };
        put(count); put(length); put(crc);
        token(stage); token(reason);
        put(inventoried && missing.empty());
        put(fresh && !seen_graphics && capture && capture->queue_id == 1 && capture->sequence != 1);
        put(display ? display->addresses.size() : 0);
        if (display) {
            put(display->handle); put(display->width); put(display->height);
            put(display->mode); put(display->pitch); put(display->format); put(display->start);
            for (auto address : display->addresses) put(address);
        }
        put(ticks.size());
        for (auto tick : ticks) put(tick);
        put(frame.size());
        data.reserve(data.size() + frame.size() + ranges.size() + 8);
        data.insert(data.end(), frame.begin(), frame.end());
        data.insert(data.end(), ranges.begin(), ranges.end());
        put(checksum(data));
        require(data.size() <= rejection_limit, "rejection_limit");
        const auto temp = directory / ".rejected.tmp";
        const auto target = directory / rejection_name;
        save_capture(temp.c_str(), data);
        const int result = link(temp.c_str(), target.c_str());
        unlink(temp.c_str());
        require(result == 0, "rejection_publish_failed");
    }
    void finish() {
        record("end " + std::to_string(count) + " " + std::to_string(crc));
        const int status = close(fd);
        fd = -1;
        require(status == 0, "capture_index_close");
    }
};
}
