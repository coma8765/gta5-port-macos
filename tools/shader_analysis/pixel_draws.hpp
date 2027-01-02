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
        return linked_request(masks);
    }

    archive_graphics::PixelRequest linked_request(const std::array<unsigned,32>& masks) const {
        auto get = [&](Word reg) { return event.get(reg); };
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

#ifdef CHECK_SHADER_GOLDEN
#include "runtime/selected_executable.hpp"
namespace pixel_draws {
// A generated fixture has a smaller proof than a live indexed pass. Only
// direct, single-assignment register writes and one terminal triangle are
// permitted. No earlier shader or command can modify the borrowed snapshots.
inline void fixture(const std::array<std::string_view,2>& digests,
                    const std::array<Address,2>& entries, size_t word, unsigned wave, auto run) {
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    std::cin.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    bytes.resize(std::cin.gcount());
    const auto capture = decode_submission(bytes);
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    const shader_steps::OfflineCommands input(capture.commands,memory);
    const auto packets = inspect(input.body);
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("conflicting draw state");
    };
    require(!input.start && !packets.empty() && packets.back().offset == word &&
            packets.back().opcode == 0x2d);
    automatic::registration::Bank sh;
    std::set<std::pair<Word,Word>> written;
    for (const auto& p : packets) {
        if (p.offset == word) break;
        require(p.opcode == 0x69 || p.opcode == 0x76 || p.opcode == 0x79);
        for (size_t i = 1; i < p.payload.size(); ++i) {
            const Word reg = p.payload[0] + i - 1;
            require(written.emplace(p.opcode,reg).second);
            if (p.opcode == 0x76) sh.emplace(reg,p.payload[i]);
        }
    }
    const auto events = input.reduce_pixel_draws();
    require(events.size() == 1);
    const auto* event = std::get_if<CommandEvent>(&events.front());
    require(event && event->is_reduced_draw() && event->offset == word && event->count == 3 &&
            !event->first_vertex() && event->operands().instances == 1 &&
            !event->operands().predicated && event->operands().initiator == 2 &&
            automatic::fresh(packets,*event) &&
            event->require(0xc242) == Word(PrimitiveTopology::triangle_list));
    std::string stages(memory.size(),'-');
    Draw draw{capture,stages,*event,memory,packets,word};
    std::array<size_t,2> indices{};
    for (unsigned n = 0; n < 2; ++n) {
        const auto allocation = automatic::registration::program(capture,sh,n == 0,word);
        const auto& code = allocation.code;
        const size_t index = &code - capture.resources.data();
        require(allocation.entry == entries[n] && allocation.entry == code.address && stages.at(index) == '-' &&
                ps5::runtime::source_sha256(code.bytes) == digests[n]);
        stages[index] = n ? 'p' : 'v';
        require(draw.program(n ? 0x2c08 : 0x2cc8,stages[index]) == index);
        draw.entries[n] = allocation.entry;
        indices[n] = index;
    }
    const auto control = event->require(0xa1b6);
    require(wave == ((control & 0x8000) ? 32 : 64));
    run(draw,indices);
}
}
#endif
