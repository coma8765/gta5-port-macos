#pragma once

#include "offline_commands.hpp"
#include "automatic_pixel.hpp"
#include "gpu/submission.hpp"
#include "archive_pixel.hpp"
#include "archive_vertex.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <cstring>
#include <map>
#include <iostream>

namespace shader_steps {
std::map<size_t,std::array<ps5::gpu::Address,2>> draw_entries(const ps5::gpu::SubmissionCapture&);
}

namespace pixel_draws {
using namespace ps5::gpu;

// The inventory reader labels only exact relocated header/code pairs.
// Indices refer to resources in the very same immutable PS5S byte stream.
struct Draw {
    const SubmissionCapture& capture;
    std::string_view stages;
    const CommandEvent& event;
    std::span<const Snapshot> memory;
    std::span<const Packet> packets;
    size_t word;
    std::array<Address,2> entries{};
    Address width_only_entry{};

    Address verified_entry(size_t index, bool primitive) const {
        const auto entry = entries[primitive ? 0 : 1];
        return capture.resources.at(index).address == entry ? entry : 0;
    }

    std::optional<size_t> program(Word reg, char stage) const {
        const auto lo = event.get(reg), hi = event.get(reg+1);
        if (lo && hi && *hi <= 255) {
            const Address address = (Address(*hi) << 40) | (Address(*lo) << 8);
            for (size_t n = 0; n < stages.size(); ++n)
                if (stages[n] == stage && capture.resources[n].address == address) return n;
        }
        return std::nullopt;
    }

    std::vector<Word> code(size_t index) const {
        const auto& bytes = capture.resources.at(index).bytes;
        if (bytes.empty() || bytes.size() % 4 || bytes.size() > 524288)
            throw std::runtime_error("invalid draw program extent");
        std::vector<Word> words(bytes.size()/4);
        std::memcpy(words.data(), bytes.data(), bytes.size());
        return words;
    }

    archive_graphics::PixelRequest request() const {
        auto get = [&](Word reg) { return event.get(reg); };
        std::array<unsigned,32> masks{};
        if (get(0xa1b6).value_or(0) & ~0x8000u) {
            const auto primitive = program(0x2cc8,'v');
            if (!primitive) throw std::runtime_error("unmatched primitive program");
            auto words = code(*primitive);
            try {
                ShaderRecompiler::RdnaProgram vertex;
                ShaderRecompiler::DecodeRdnaProgram(words,vertex);
                const auto entry = verified_entry(*primitive,true);
                std::vector<Word> users;
                if (const auto state = get(0x2c8b); entry && state) {
                    const unsigned count = ((*state >> 1) & 31) | ((*state >> 22) & 32);
                    if (count > 32 || (*state >> 28)) throw std::runtime_error("invalid vertex user bank");
                    for (unsigned n = 0; n < count; ++n) {
                        const auto word = get(0x2c8c+n);
                        if (!word) break;
                        users.push_back(*word);
                    }
                }
                masks = archive_graphics::vertex_msl(vertex,
                    entry ? archive_graphics::VertexState{entry,users,memory} :
                            archive_graphics::VertexState{}).varyings;
            } catch (const std::exception&) {
                throw std::runtime_error("unproven primitive varying masks");
            }
        }
        auto result = archive_graphics::draw_pixel_request(get,masks);
        result.resources(get,memory);
        if (auto index = program(0x2c08,'p')) {
            result.base = verified_entry(*index,false);
            if (!result.base && width_only_entry == capture.resources[*index].address)
                result.width_only_entry = width_only_entry;
        }
        return result;
    }
};

inline void analyze(std::string_view stages, auto emit) {
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    std::cin.read(reinterpret_cast<char*>(bytes.data()),bytes.size());
    bytes.resize(std::cin.gcount());
    const auto capture = decode_submission(bytes);
    if (stages.size() != capture.resources.size()) throw std::runtime_error("invalid draw inventory");
    std::vector<Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address,r.bytes});
    const auto& commands = capture.commands;
    const shader_steps::OfflineCommands input(commands, snapshots);
    const auto events = input.reduce_pixel_draws();
    const auto entries = shader_steps::draw_entries(capture);
    const auto packets = inspect(input.body);
    const auto widths = input.start ? std::map<size_t,Address>{} :
        automatic::widths(capture,events,packets);
    size_t count = 0;
    for (const auto& item : events) {
        const auto* event = std::get_if<CommandEvent>(&item);
        if (!event || !event->is_reduced_draw()) continue;
        if (++count > 128) throw std::runtime_error("pixel draw limit exceeded");
        Draw draw{capture,stages,*event,snapshots,packets,input.start + event->offset};
        if (auto it = entries.find(draw.word); it != entries.end()) draw.entries = it->second;
        if (auto it = widths.find(draw.word); it != widths.end()) draw.width_only_entry = it->second;
        if (auto index = draw.program(0x2c08,'p')) emit(draw,*index);
        else std::cout << "UNMATCHED\t" << draw.word << '\n';
    }
    if (!count) throw std::runtime_error("no reduced pixel draws");
}
}
