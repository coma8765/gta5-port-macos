#pragma once
#include "gpu/indexed_limits.hpp"
#include "gpu/submission.hpp"
#include "save.hpp"
#include "offline_display.hpp"

#include <bit>
#include <filesystem>
#include <map>
#include <string>
#include <sys/stat.h>
#include <zlib.h>

namespace ps5::gpu::stream {
namespace fs = std::filesystem;
inline constexpr size_t max_events = 65536, max_ranges = indexed_range_count_limit;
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
                                          std::span<const BufferRange> missing,
                                          std::span<const Resource> inline_resources = {}) {
    require(extra.size() <= max_ranges && missing.size() <= max_ranges, "too_many_capture_ranges");
    std::vector<uint8_t> bytes;
    auto append = [&](uint64_t n) {
        for (unsigned i = 0; i != 8; ++i) bytes.push_back(uint8_t(n >> (i * 8)));
    };
    append(extra.size());
    append(missing.size());
    IndexedSnapshotBudget budget;
    for (const auto& r : inline_resources) require(budget.charge(r.bytes.size()), "capture_range_limit");
    for (auto& r : extra) {
        require(!r.bytes.empty() && budget.charge(r.bytes.size()), "capture_range_limit");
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

// Inspired by AnyPS5 7251c7a8 SubmissionCapture.cpp and FrameCapture.cpp.
// Persist a submission before attempting execution. A final unretired submit
// is useful evidence for diagnosing precisely the operation that failed.
class Writer {
    fs::path directory;
    int fd = -1;
    Order order;
    size_t count{}, length{};
    uint32_t crc{};
    struct Job { size_t id{}; Word queue{}; };
    Job pending{}, deferred{};
    bool seen_graphics{};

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
    explicit Writer(const fs::path& root) : directory(root) {
        require(mkdir(directory.c_str(), 0700) == 0, "capture_directory_create");
        fd = open((directory / index_name).c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        require(fd >= 0, "capture_index_create");
        try { record("PS5GPU 1"); }
        catch (...) { close(fd); throw; }
    }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    ~Writer() { if (fd >= 0) close(fd); }

    void submit(const SubmissionCapture& capture, std::span<const Resource> extra = {},
                std::span<const BufferRange> missing = {}, const OfflineDisplay* display = nullptr,
                bool fresh_graphics = false) {
        require(!pending.id && count < max_events && (!deferred.id || deferred.queue != capture.queue_id),
                "invalid_capture_submit");
        if (display) display->validate();
        order.observe(capture.queue_id, capture.sequence);
        auto bytes = encode_submission(capture);
        auto ranges = encode_ranges(extra, missing, capture.resources);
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
            record("display " + std::to_string(display->handle) + " " +
                   std::to_string(display->width) + " " + std::to_string(display->height) + " " +
                   std::to_string(display->addresses[0]) + " " + std::to_string(display->addresses[1]) + " " +
                   std::to_string(display->mode) + " " + std::to_string(display->pitch) + " " +
                   std::to_string(display->format));
        }
        pending = {++count, capture.queue_id};
    }
    void suspend(Word queue, Word serial) {
        require(!pending.id && (!deferred.id || deferred.queue != queue), "invalid_capture_suspend");
        order.observe(queue, serial);
        record("suspend " + std::to_string(queue) + " " + std::to_string(serial));
    }
    // Preserve the submission's original ID and queue position across work
    // on another queue. Readers without this ordering model reject the record.
    void defer() {
        require(pending.id && !deferred.id, "invalid_capture_defer");
        record("defer " + std::to_string(pending.id));
        deferred = pending;
        pending = {};
    }
    void resume() {
        require(!pending.id && deferred.id, "invalid_capture_resume");
        record("resume " + std::to_string(deferred.id));
        pending = deferred;
        deferred = {};
    }
    void clock(uint64_t tick) {
        require(pending.id, "unexpected_capture_clock");
        record("clock " + std::to_string(tick));
    }
    void retire() {
        require(pending.id, "unexpected_capture_retire");
        record("retire " + std::to_string(pending.id));
        pending = {};
    }
    void finish() {
        require(!deferred.id, "pending_deferred_capture");
        record("end " + std::to_string(count) + " " + std::to_string(crc));
        const int status = close(fd);
        fd = -1;
        require(status == 0, "capture_index_close");
    }
};
}
