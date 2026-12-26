#pragma once
#include "services/pad.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>

namespace ps5::runtime::live_profile {
// Guest-thread only. One complete line per retired submission. With frame
// lag, new samples may arrive while the prior submission is still pending.
class WindowCheckpoint {
    using Input = services::Pad::Input;
    std::ofstream output;
    std::ifstream replay;
    std::vector<Input> current, pending, recorded;
    size_t cursor{};
    bool active{}, writing{true};
    static constexpr size_t limit = 4096;
    void disable() {
        if (writing) std::cerr << "WINDOW_CHECKPOINT write_failed\n";
        writing = false;
    }
    void next(unsigned sequence) {
        recorded.clear();
        cursor = 0;
        std::string line;
        for (int c; (c = replay.get()) != '\n';) {
            if (c == EOF) {
                if (replay.bad() || sequence == 1) throw std::runtime_error("invalid_window_checkpoint");
                active = false; // Ignore a torn final record.
                std::cerr << "WINDOW_CHECKPOINT live_input_after=" << sequence - 1 << '\n';
                return;
            }
            if (line.size() >= 262144) throw std::runtime_error("invalid_window_checkpoint");
            line.push_back(char(c));
        }
        std::istringstream row(line);
        unsigned id, count;
        if (!(row >> id >> count) || id != sequence || count > limit)
            throw std::runtime_error("invalid_window_checkpoint");
        for (unsigned i = 0; i < count; ++i) {
            Input pad;
            uint64_t axes;
            if (!(row >> pad.buttons >> axes >> pad.timestamp) || axes >> 48)
                throw std::runtime_error("invalid_window_checkpoint");
            pad.left_x = uint8_t(axes);
            pad.left_y = uint8_t(axes >> 8);
            pad.right_x = uint8_t(axes >> 16);
            pad.right_y = uint8_t(axes >> 24);
            pad.l2 = uint8_t(axes >> 32);
            pad.r2 = uint8_t(axes >> 40);
            recorded.push_back(pad);
        }
        if (!(row >> std::ws).eof()) throw std::runtime_error("invalid_window_checkpoint");
    }
public:
    WindowCheckpoint(const std::filesystem::path& path, const char* previous) {
        if (previous && *previous) {
            if (!std::filesystem::is_regular_file(previous)) throw std::runtime_error("invalid_window_checkpoint");
            replay.open(previous);
            char header[16]{};
            if (!replay.getline(header, sizeof(header)) || std::string_view(header) != "PS5PAD1")
                throw std::runtime_error("invalid_window_checkpoint");
            active = true;
            next(1);
        }
        // The launcher creates a fresh private directory for each session.
        if (std::filesystem::exists(path)) throw std::runtime_error("window_checkpoint_exists");
        output.open(path);
        if (!(output << "PS5PAD1" << std::endl)) disable();
    }
    Input sample(Input live) {
        if (active) {
            if (cursor >= recorded.size()) throw std::runtime_error("window_checkpoint_pad_mismatch");
            live = recorded[cursor++];
        }
        if (current.size() == limit) disable();
        if (writing) current.push_back(live);
        return live;
    }
    void submit(unsigned sequence) {
        if (active) {
            if (cursor != recorded.size()) throw std::runtime_error("window_checkpoint_pad_mismatch");
            next(sequence + 1);
        }
        pending.swap(current);
        current.clear();
    }
    void retire(unsigned sequence) {
        if (!writing) return;
        output << sequence << ' ' << pending.size();
        for (const auto& p : pending) {
            const auto axes = uint64_t(p.left_x) | uint64_t(p.left_y) << 8 |
                uint64_t(p.right_x) << 16 | uint64_t(p.right_y) << 24 |
                uint64_t(p.l2) << 32 | uint64_t(p.r2) << 40;
            output << ' ' << p.buttons << ' ' << axes << ' ' << p.timestamp;
        }
        if (!(output << std::endl)) disable();
        pending.clear();
    }
};
}
