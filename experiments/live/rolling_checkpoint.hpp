#pragma once

#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace ps5::runtime::live_profile {
// Host policy only. Never import a rotation list or a retry from an archive.
class RollingCheckpoint {
    struct Snapshot {
        std::string path;
        struct stat file{};
    };
    std::vector<Snapshot> retained;
    std::string directory;
    uint64_t interval, keep, next{}, bytes{};
    bool failed{};

    void advance(uint64_t calls, uint64_t distance) {
        next = calls <= UINT64_MAX - distance ? calls + distance : 0;
    }

    void prune(uint64_t limit) {
        while (retained.size() > keep || bytes > limit) {
            const auto& oldest = retained.front();
            const auto& saved = oldest.file;
            struct stat current{};
            // Never follow links or delete a replacement at a previously owned name.
            if (lstat(oldest.path.c_str(), &current) || current.st_dev != saved.st_dev ||
                current.st_ino != saved.st_ino || current.st_size != saved.st_size ||
                current.st_birthtimespec.tv_sec != saved.st_birthtimespec.tv_sec ||
                current.st_birthtimespec.tv_nsec != saved.st_birthtimespec.tv_nsec ||
                unlink(oldest.path.c_str()))
                throw std::runtime_error("checkpoint_prune");
            bytes -= saved.st_size;
            retained.erase(retained.begin());
        }
    }

public:
    RollingCheckpoint(const char* dir, uint64_t every, uint64_t count, uint64_t calls)
        : directory(dir), interval(every), keep(count) {
        retained.reserve(keep + 1);
        if (mkdir(dir, 0700)) throw std::runtime_error("checkpoint_directory_create");
        advance(calls, interval - calls % interval);
    }

    template<class Save>
    void boundary(uint64_t calls, uint64_t limit, Save save) {
        if (!next || calls < next) return;
        const auto start = std::chrono::steady_clock::now();
        const auto due = next;
        advance(calls, interval - calls % interval);
        std::string_view outcome = "saved";
        std::string reason = "none";
        try {
            Snapshot snapshot{directory + "/" + std::to_string(calls) + ".ps5state"};
            save(snapshot.path.c_str(), snapshot.file);
            bytes += snapshot.file.st_size;
            retained.push_back(std::move(snapshot));
            prune(limit);
            failed = false;
        } catch (const std::runtime_error& e) {
            reason = e.what();
            // Propagate session stops and unexpected engine/provider errors.
            if (!reason.starts_with("checkpoint_")) throw;
            if (reason.starts_with("checkpoint_pending_") || reason.starts_with("checkpoint_active_") ||
                reason == "checkpoint_native_busy" || reason == "checkpoint_queue_busy" ||
                reason == "checkpoint_live_exception") {
                outcome = "deferred";
                // One midpoint retry per interval, never on each dispatcher event.
                if (calls == due && due % interval == 0) advance(calls, interval / 2);
            } else {
                outcome = "failed";
                if (failed || reason == "checkpoint_prune" || reason == "checkpoint_byte_limit" ||
                    reason == "checkpoint_dynamic_modules") next = 0;
                failed = true;
            }
        }
        std::cerr << "checkpoint_rotation=" << outcome << " calls=" << calls
                  << " reason=" << reason << " retained=" << retained.size()
                  << " bytes=" << bytes << " next=" << next << " pause_us="
                  << std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - start).count() << '\n';
    }
};
}
