#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>

namespace ps5::macos {
struct FrameId {
    uint64_t session, sequence, generation;
    unsigned slot;
    bool operator==(const FrameId&) const = default;
};

struct Receipt {
    FrameId id;
    double presented;
    const char *error;
};

// Single-owner rendezvous. Only the producer decides when a buffer generation
// is complete and which flip to request. The two Metal callbacks are separate.
class FrameQueue {
    struct Pending {
        FrameId id;
        bool complete{}, flipped{}, sent{}, copied{};
        std::optional<double> time;
        const char *error{};
    };
    inline static std::atomic<uint64_t> next{1};
    const uint64_t session_ = next++;
    uint64_t last{};
    std::array<Pending, 2> frames{};
    unsigned count{};

    Pending *find(FrameId id) {
        for (unsigned i = 0; i < count; ++i)
            if (frames[i].id == id) return &frames[i];
        return nullptr;
    }

public:
    FrameQueue() = default;
    FrameQueue(const FrameQueue&) = delete;
    FrameQueue& operator=(const FrameQueue&) = delete;
    uint64_t session() const { return session_; }

    bool submit(FrameId id) {
        if (id.session != session_ || id.sequence <= last || count == frames.size()) return false;
        for (unsigned i = 0; i < count; ++i)
            if (frames[i].id.slot == id.slot) return false;
        frames[count++] = Pending{id};
        last = id.sequence;
        return true;
    }
    void complete(FrameId id) {
        if (auto f = find(id)) f->complete = true;
    }
    void flip(FrameId id) {
        if (auto f = find(id)) f->flipped = true;
    }

    std::optional<FrameId> ready() {
        for (unsigned i = 0; i < count; ++i) {
            auto& f = frames[i];
            if (f.sent) continue;
            if (!f.complete || !f.flipped) break;
            f.sent = true;
            return f.id;
        }
        return {};
    }

    void presented(FrameId id, double seconds) {
        if (auto f = find(id); f && f->sent && !f->time) f->time = seconds;
    }
    void copied(FrameId id, const char *error = nullptr) {
        if (auto f = find(id); f && f->sent && !f->copied) {
            f->copied = true;
            f->error = error;
        }
    }

    // An encoder/command failure may have no drawable callback. A dropped
    // drawable still needs command completion before the texture is reusable.
    std::optional<Receipt> retire() {
        if (!count) return {};
        auto& f = frames.front();
        if (!f.copied || (!f.time && !f.error)) return {};
        auto error = f.error;
        if (!error && (!std::isfinite(*f.time) || *f.time <= 0)) error = "drawable_dropped";
        Receipt receipt{f.id, error ? 0 : *f.time, error};
        if (--count) f = frames.back();
        return receipt;
    }
};
}
