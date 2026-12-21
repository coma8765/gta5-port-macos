#pragma once
#include "gpu/shader/alpha_composite.hpp"
#include "gpu/shader/filter.hpp"
#include "gpu/shader/interpolation.hpp"
#include "gpu/shader/masked.hpp"
#include "gpu/shader/modulation.hpp"
#include "gpu/shader/primitive.hpp"
#include "gpu/shader/procedural.hpp"
#include "gpu/shader/color_program.hpp"
#include "gpu/submission.hpp"

#include <bitset>
#include <variant>

namespace ps5::gpu {
namespace fragment_resource {
struct Binding {
    Word lo, hi;
    std::size_t offset;
    Address entry() const { return (Address(hi & 255) << 40) | (Address(lo) << 8); }
};

// Observe the SH writes leading to the selected automatic draw. Opaque
// packets stay opaque. This is not submission reduction or frame execution.
inline Binding binding(const SubmissionCapture& capture, std::size_t draw_index,
                       FramePolicy policy = FramePolicy::profiled) {
    std::vector<Snapshot> memory;
    for (const auto& resource : capture.resources)
        memory.push_back({resource.address, resource.bytes});
    const auto& words = capture.commands.words;
    std::optional<Binding> current;
    std::size_t index = 0;
    for (const auto& p : inspect({words, memory})) {
        if (p.opcode == 0x12) {
            // Mirror the frame reducer. A reset invalidates inherited SH state.
            if (words[p.offset] != 0xc0001200 || p.payload[0] > 15)
                throw Error{"unsupported_frame_reset", p.offset};
            current.reset();
        } else if (p.opcode == 0x63) {
            // capture_agc_shaders preserves one exact snapshot per SH list.
            const auto contained = std::ranges::any_of(memory, [&](const auto& snapshot) {
                return p.address >= snapshot.address && p.pairs.size() * sizeof(Word) <= snapshot.data.size() &&
                       p.address - snapshot.address <= snapshot.data.size() - p.pairs.size() * sizeof(Word);
            });
            const auto exact = std::ranges::find(memory, p.address, &Snapshot::address);
            if (!p.address ||
                (policy == FramePolicy::profiled
                     ? (p.pairs.size() * sizeof(Word) > 4096 || exact == memory.end() ||
                        exact->data.size() != p.pairs.size() * sizeof(Word))
                     : !contained))
                throw Error{"invalid_fragment_table", p.offset, p.address};
            for (std::size_t i = 0; i < p.pairs.size(); i += 2) {
                const auto reg = p.pairs[i];
                if (reg == 9 || (reg == 8 && (i+2 >= p.pairs.size() || p.pairs[i+2] != 9)))
                    throw Error{"invalid_fragment_binding", p.offset, p.address + i * sizeof(Word)};
                if (reg != 8) continue;
                current = Binding{p.pairs[i+1], p.pairs[i+3], p.offset};
                i += 2;
            }
        } else if (p.opcode == 0x76) {
            const auto first = p.payload[0];
            if (first <= 9 && first + p.payload.size() - 1 > 8)
                throw Error{"direct_fragment_binding", p.offset};
        } else if (p.opcode == 0x2d) {
            if (words[p.offset] != 0xc0012d00 || !p.payload[0] || p.payload[1] != 2)
                throw Error{"unsupported_draw", p.offset};
            if (index++ != draw_index) continue;
            if (!current) throw Error{"missing_fragment_binding", p.offset};
            return *current;
        }
    }
    throw Error{"missing_draw", words.size()};
}

struct Allocation {
    Address address;
    Word size;
};

inline Address read(const Resource& r, std::size_t pos, unsigned bytes) {
    Address value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= Address(r.bytes[pos+i]) << (8*i);
    return value;
}

// Mirror services::Shader without linking a CPU engine. The stage fixes
// both the registration profile and the consecutive LO/HI register pair.
enum class Stage : uint8_t { compute = 0, pixel = 1, primitive = 2 };

inline std::optional<Allocation> match(const Resource& r, const Binding& program,
                                       Stage stage = Stage::pixel, bool prefilter = false,
                                       bool scoped_compute = false) {
    constexpr Address limit = Address{1} << 48;
    const auto size = r.bytes.size();
    const bool embedded = (stage == Stage::compute &&
                           (size == 304 || size == 328 || (scoped_compute && size == 320))) ||
                          (stage == Stage::pixel && size == 344);
    const bool pixel = stage == Stage::pixel && size >= 360 && size <= 392 && size % 8 == 0;
    const bool primitive = stage == Stage::primitive && size == 376;
    if (!embedded && !pixel && !primitive) return {};
    const Word lo = stage == Stage::compute ? 0x20c : primitive ? 0xc8 : 8;
    auto word = [&](std::size_t pos) { return Word(read(r, pos, 4)); };
    const auto code = read(r, 16, 8);
    const auto length = word(68);
    if (!r.address || r.address % 8 || r.address > limit - size ||
        word(0) != 0x34333231 || word(4) != 0x18 || word(64) != size || r.bytes[90] != uint8_t(stage) ||
        !code || code % 256 || !length || length % 16 || code > limit - length)
        return {};
    if (primitive && length != 800) return {};
    if (embedded) {
        if (length < 160 || length > 1232) return {};
    } else if (length > 65536 || (r.address & 0xffff) + size > 65536 ||
               (code & 0xffff) + length > 65536 || (code >> 16) == (r.address >> 16)) {
        return {};
    }

    // A miss can be rejected before building the section occupancy map.
    // Never accept on this filter alone. Exact section and pair validation
    // below still applies to all candidates, including ambiguous headers.
    if (prefilter) {
        const auto start = read(r, 32, 8) - r.address;
        const auto pairs = r.bytes[92];
        if (start > size || pairs > (size - start) / 8) return {};
        bool possible = false;
        for (unsigned i = 0; i + 1 < pairs; ++i) {
            const auto pos = start + i * 8;
            if (word(pos) == lo && word(pos + 4) == program.lo && word(pos + 12) == program.hi) {
                possible = true;
                break;
            }
        }
        if (!possible) return {};
    }

    // Empty sections can point one past the header. Nonempty sections
    // must stay after the fixed fields and must never overlap each other.
    std::bitset<392> used;
    auto section = [&](std::size_t field, Address bytes, unsigned alignment) {
        const auto pointer = read(r, field, 8);
        if (!pointer && !bytes) return true;
        // Creation adds a nonzero unsigned offset to each pointer field.
        // Even a nonnull empty array must be forward of its own field.
        if (pointer <= r.address + field || pointer < r.address + 96 || pointer % alignment)
            return false;
        const auto start = pointer - r.address;
        if (start > size || bytes > size - start) return false;
        for (auto i = start; i < start + bytes; ++i) {
            if (used[i]) return false;
            used.set(i);
        }
        return true;
    };
    const unsigned count = r.bytes[92];
    if (count < 2 || !section(8, 56, 8) || !section(24, 8 * r.bytes[91], 4) ||
        !section(32, 8 * count, 4) || !section(40, read(r, 88, 2), 4) ||
        !section(48, 4ull * word(80), 4) || !section(56, 4 * read(r, 86, 2), 4))
        return {};
    const auto user = read(r, 8, 8) - r.address;
    for (unsigned i = 0; i < 5; ++i)
        if (!section(user + 8*i, 2 * read(r, user + 44 + 2*i, 2), 2)) return {};

    // A relocated shader header contains exactly one consecutive pair.
    // Check all HI flag bits before extracting the address bits.
    const auto sh = read(r, 32, 8) - r.address;
    bool found = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto pos = sh + 8*i;
        if (word(pos) == lo + 1) return {};
        if (word(pos) != lo) continue;
        if (found || i+1 >= count || word(pos+8) != lo + 1 ||
            word(pos+4) != program.lo || word(pos+12) != program.hi) return {};
        found = true;
        ++i;
    }
    if (!found) return {};
    return Allocation{code, length};
}

enum class Profile {
    interpolated, masked, modulated, primitive, alpha_composite, horizontal_filter, vertical_filter,
    procedural, color
};

inline bool uses_parameters(Profile profile) {
    return profile == Profile::modulated || profile == Profile::procedural || profile == Profile::color;
}

inline bool is_filter(Profile profile) {
    return profile == Profile::horizontal_filter || profile == Profile::vertical_filter;
}

inline void validate_capture(const SubmissionCapture& capture) {
    validate_submission(capture);
    if (!capture.vertex.words.empty() || !capture.fragment.words.empty())
        throw Error{"unexpected_shader_fields", 0};
}

struct RegisteredEntry {
    Binding binding;
    const Resource& resource;
    bool vertex;

    Word word(std::size_t i) const {
        return Word(read(resource, binding.entry() - resource.address + i * sizeof(Word), sizeof(Word)));
    }
};

inline RegisteredEntry lookup(const SubmissionCapture& capture, Binding program, bool vertex, bool prefilter = false) {
    const auto stage = vertex ? Stage::primitive : Stage::pixel;
    const auto entry = program.entry();
    std::optional<Allocation> allocation;
    for (const auto& resource : capture.resources) {
        auto candidate = match(resource, program, stage, prefilter);
        if (!candidate) continue;
        if (allocation)
            throw Error{vertex ? "ambiguous_primitive_header" : "ambiguous_fragment_header", program.offset, entry};
        allocation = candidate;
    }
    if (!allocation)
        throw Error{vertex ? "missing_primitive_header" : "missing_fragment_header", program.offset, entry};

    const auto [base, size] = *allocation;
    const auto it = std::ranges::find(capture.resources, base, &Resource::address);
    // Both prefix words must belong to the selected entry's allocation.
    if (it == capture.resources.end() || it->bytes.size() != size || entry < base ||
        size < 8 || entry - base > size - 8)
        throw Error{vertex ? "invalid_primitive_code" : "invalid_fragment_code",
                    program.offset, base, size, "resource"};
    return {program, *it, vertex};
}

// Both filters share their prefix. GET_RESINFO height precedes P2,
// whereas GET_RESINFO width follows both P2s. Check the allocation
// relative to the registered entry before reading either discriminator.
inline Profile identify_filter(const RegisteredEntry& entry) {
    const auto address = entry.binding.entry();
    const auto& r = entry.resource;
    if (r.bytes.size() - (address - r.address) < 12 * sizeof(Word))
        throw Error{"invalid_fragment_code", entry.binding.offset, r.address, r.bytes.size(), "resource"};
    const Word op = entry.word(9);
    if (op == 0xf0380208) return Profile::vertical_filter;
    const bool p2 = (op & 0xfc03fe00) == 0xc8010000;
    if (p2 && entry.word(11) == 0xf0380108) return Profile::horizontal_filter;
    Error e{"invalid_filter_dimension", p2 ? 11u : 9u};
    e.stage = "fragment";
    e.operation = entry.word(e.offset);
    e.locate(0, 0, address);
    throw e;
}

// Never probe another entry or a second decoder after a failed match.
inline Profile identify(const RegisteredEntry& entry) {
    const Word prefetch = entry.word(0), m0 = entry.word(1);
    if (prefetch == 0xbfa00001) {
        if (m0 == 0xbefc030c) return Profile::interpolated;
        if (m0 == 0xbefc031c) return Profile::alpha_composite;
    } else if (prefetch == 0xbfa00002) {
        if (m0 == 0xbefc030c) return Profile::masked;
        if (m0 == 0xbefc0314) return Profile::modulated;
    }
    if (prefetch == 0xbfa00003) {
        if (m0 == 0xbefc0310) return identify_filter(entry);
        if (m0 == 0xbefc0314) {
            // Both shaders start with the same prefetch and M0. Only
            // color loads the pair into VCC. The procedural decoder
            // requires an ordinary SGPR pair and rejects other encodings.
            const auto& r = entry.resource;
            if (r.bytes.size() - (entry.binding.entry() - r.address) < 3 * sizeof(Word))
                throw Error{"invalid_fragment_code", entry.binding.offset, r.address, r.bytes.size(), "resource"};
            const Word load = entry.word(2);
            if (load == ColorProgram::pair_load) return Profile::color;
            if (ProceduralProgram::pair_load(load)) return Profile::procedural;
            Error e{"unsupported_fragment_profile", 2};
            e.at_word("fragment", std::array{prefetch, m0, load});
            e.locate(0, 0, entry.binding.entry());
            throw e;
        }
    }
    const bool known = prefetch == 0xbfa00001 || prefetch == 0xbfa00002 || prefetch == 0xbfa00003;
    Error e{known ? "unsupported_fragment_profile" : "unsupported_prefetch", known ? 1u : 0u};
    e.at_word("fragment", std::array{prefetch, m0});
    e.locate(0, 0, entry.binding.entry());
    throw e;
}

// Retain the graph built while checking the registered extent. Offline
// validation needs this exact graph once the draw's inputs are available.
using FragmentGraph = std::variant<std::monostate, ProceduralProgram, ColorProgram>;

// Explicit decoder probes allow arbitrary supported SGPR allocations.
// A routed draw must additionally match the concrete resource layout.
inline WordBuffer extract_program(const RegisteredEntry& program, Profile profile, bool routed = false,
                                  FragmentGraph* graph = nullptr) {
    const auto entry = program.binding.entry();
    const auto offset = program.binding.offset;
    auto extract = [&](std::size_t words, auto decode) {
        const auto& r = program.resource;
        if (words * sizeof(Word) > r.bytes.size() - (entry - r.address))
            throw Error{program.vertex ? "invalid_primitive_code" : "invalid_fragment_code",
                        offset, r.address, r.bytes.size(), "resource"};
        WordBuffer result{entry, std::vector<Word>(words)};
        for (std::size_t i = 0; i < words; ++i) result.words[i] = program.word(i);
        try {
            decode(result.words);
        } catch (Error& e) {
            e.locate(0, program.vertex ? entry : 0, program.vertex ? 0 : entry);
            throw;
        }
        return result;
    };
    auto check_color = [&](const InterpolationProgram& p, const char* reason) {
        if (routed && (p.resource_sgpr() || p.sampler_sgpr() != 8 || p.m0_sgpr() != 12))
            throw Error{reason, offset};
    };
    switch (profile) {
    case Profile::interpolated:
        return extract(29, [&](auto& words) {
            check_color(decode_interpolation(words), "unsupported_interpolation_binding");
        });
    case Profile::masked:
        return extract(masked_words, [&](auto& words) {
            check_color(decode_masked(words).products(), "unsupported_mask_binding");
        });
    case Profile::modulated:
        return extract(modulation_words, [&](auto& words) {
            const auto p = decode_modulation(words);
            if (routed && (p.resource_sgpr() || p.sampler_sgpr() != 8 || p.m0_sgpr() != 20 ||
                p.parameters().resource_sgpr != 16 || p.parameters().byte_offset != 0 ||
                p.phase().resource_sgpr != 12 || p.phase().byte_offset != 0x570))
                throw Error{"unsupported_modulation_binding", offset};
        });
    case Profile::color:
    case Profile::procedural: {
        const auto& r = program.resource;
        const std::size_t available = (r.bytes.size() - (entry - r.address)) / sizeof(Word);
        const auto limit = profile == Profile::color ? max_color_words : max_procedural_words;
        return extract(std::min(available, limit), [profile, graph](auto& words) {
            std::size_t consumed{};
            if (profile == Profile::color) {
                auto program = color_detail::decode(words, &consumed);
                if (graph) *graph = std::move(program);
            } else {
                auto program = procedural_detail::decode(words, &consumed);
                if (graph) *graph = std::move(program);
            }
            words.resize(consumed);
        });
    }
    case Profile::alpha_composite:
        // The decoder itself checks all three fixed T# operands and shared S#.
        return extract(alpha_composite_words, decode_alpha_composite);
    case Profile::horizontal_filter:
    case Profile::vertical_filter:
        // The decoder verifies the fixed image, sampler and scalar load.
        return extract(profile == Profile::horizontal_filter ? horizontal_filter_words : vertical_filter_words,
                       decode_filter);
    case Profile::primitive: return extract(primitive_words, decode_primitive);
    }
    throw Error{"unsupported_fragment_profile", offset, entry};
}

inline WordBuffer resolve(const SubmissionCapture& capture, std::size_t draw_index, Profile profile) {
    validate_capture(capture);
    if (profile == Profile::primitive) throw Error{"unsupported_fragment_profile", 0};
    return extract_program(lookup(capture, binding(capture, draw_index), false), profile);
}

// The caller supplies the event from reduction of this same capture. Its
// immutable register file includes previous draws' writes and frame reset.
// Check the draw boundary and use its active pair without rescanning PM4.
// Only callers that already validated this unchanged capture may use this.
inline Binding reduced_draw_binding(const SubmissionCapture& capture, const CommandEvent& draw,
                                    bool vertex) {
    const auto& words = capture.commands.words;
    const auto at = draw.offset;
    if (!draw.is_reduced_draw() || at > words.size() || words.size() - at < 3 ||
        words[at] != 0xc0012d00 || words[at+1] != draw.count || words[at+2] != 2)
        throw Error{"unsupported_draw", at};
    const Word low = vertex ? 0x2cc8 : 0x2c08;
    return {draw.require(low), draw.require(low+1), at};
}

inline RegisteredEntry bound_entry(const SubmissionCapture& capture, const CommandEvent& draw, bool vertex) {
    validate_capture(capture);
    return lookup(capture, reduced_draw_binding(capture, draw, vertex), vertex);
}

inline WordBuffer bound(const SubmissionCapture& capture, const CommandEvent& draw, Profile profile) {
    return extract_program(bound_entry(capture, draw, profile == Profile::primitive), profile);
}
}

// Extract only the checked fragment slice. This does not establish descriptor
// bindings, vertex inputs, draw completion or presentation.
inline WordBuffer resolve_interpolated_fragment(const SubmissionCapture& capture, std::size_t draw_index) {
    return fragment_resource::resolve(capture, draw_index, fragment_resource::Profile::interpolated);
}

inline WordBuffer resolve_masked_fragment(const SubmissionCapture& capture, std::size_t draw_index) {
    return fragment_resource::resolve(capture, draw_index, fragment_resource::Profile::masked);
}

inline WordBuffer resolve_modulated_fragment(const SubmissionCapture& capture, std::size_t draw_index) {
    return fragment_resource::resolve(capture, draw_index, fragment_resource::Profile::modulated);
}

// For all event resolvers, pass a draw reduced from this same
// unchanged capture. The event checks detect substitutions within the
// draw but do not establish the identity of a different submission.
inline WordBuffer resolve_primitive_vertex(const SubmissionCapture& capture, const CommandEvent& draw) {
    return fragment_resource::bound(capture, draw, fragment_resource::Profile::primitive);
}

inline WordBuffer resolve_bound_masked(const SubmissionCapture& capture, const CommandEvent& draw) {
    return fragment_resource::bound(capture, draw, fragment_resource::Profile::masked);
}

inline WordBuffer resolve_bound_modulation(const SubmissionCapture& capture, const CommandEvent& draw) {
    return fragment_resource::bound(capture, draw, fragment_resource::Profile::modulated);
}

struct DrawFragment {
    fragment_resource::Profile profile;
    WordBuffer code;
    fragment_resource::FragmentGraph graph;
};

inline void validate_draw_inputs(const CommandEvent& draw, Word inputs) {
    if (!(inputs == 1 && draw.require(0xa191) == 1) &&
        !(inputs == 2 && !draw.require(0xa191) && draw.require(0xa192) == 1))
        throw Error{"unsupported_input_control", draw.offset};
}

// The supplied draw must come from reduction of this unchanged capture.
inline DrawFragment resolve_draw_fragment(const SubmissionCapture& capture, const CommandEvent& draw,
                                          Word inputs) {
    using namespace fragment_resource;
    const auto entry = bound_entry(capture, draw, false);
    validate_draw_inputs(draw, inputs);
    const Profile profile = identify(entry);
    const bool compatible = inputs == 1
        ? uses_parameters(profile) || profile == Profile::alpha_composite || is_filter(profile)
        : profile == Profile::interpolated || profile == Profile::masked;
    if (draw.require(0xa1b6) != inputs || !compatible)
        throw Error{"unsupported_input_control", draw.offset};
    DrawFragment result{profile, {}, {}};
    result.code = extract_program(entry, profile, true, &result.graph);
    return result;
}
}
