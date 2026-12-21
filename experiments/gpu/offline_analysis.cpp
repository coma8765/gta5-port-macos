#include "offline_analysis.hpp"
#include "diagnostics.hpp"
#include "offline_compute.hpp"
#include "gpu/image_view.hpp"
#include "gpu/capture_draw_inputs.hpp"
#include "gpu/draw_surfaces.hpp"
#include "gpu/indexed_compute.hpp"
#include "gpu/shader/attribute.hpp"
#include "gpu/shader/pixel.hpp"
#include "gpu/shader/vertex.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <sstream>

namespace ps5::gpu {
namespace {
using namespace fragment_resource;

// Encoding groups from AnyPS5 7251c7a8 RdnaInstructionDecoder.cpp,
// GetRdnaInstructionFamily. Classify only words located by a stage
// decoder. Never interpret a literal or instruction extension as code.
const char* family(Word w) {
    if (!(w >> 31)) return w >> 25 == 63 ? "VOP1" : w >> 25 == 62 ? "VOPC" : "VOP2";
    if (w >> 30 == 2) {
        const auto op = (w >> 23) & 127;
        if (op == 125) return "SOP1";
        if (op == 126) return "SOPC";
        if (op == 127) return "SOPP";
        return op >= 96 ? "SOPK" : "SOP2";
    }
    switch (w >> 26) {
    case 0x32: return "VINTRP";
    case 0x33: return "VOP3P";
    case 0x35: return "VOP3";
    case 0x36: return "DS";
    case 0x37: return "FLAT";
    case 0x38: return "MUBUF";
    case 0x3a: return "MTBUF";
    case 0x3c: return "MIMG";
    case 0x3d: return "SMEM";
    case 0x3e: return "EXP";
    default: return "unknown";
    }
}

struct Inventory {
    const SubmissionCapture& capture;
    std::vector<Snapshot> memory;
    std::map<Word, size_t> opcodes;
    std::map<std::pair<std::string, Word>, size_t> formats;
    std::set<std::pair<std::string, Address>> programs;
    std::set<std::pair<Address, size_t>> prior_writes;
    size_t findings{}, examined{};
    bool scoped_sync{}, mixed{};
    CommandReducer compute_registers{};
    size_t remaining_clocks{}, control_end{};
    std::optional<std::pair<Word,Word>> waiting;
    bool pair() const {
        return capture.vertex.words.size() == 3 && capture.fragment.words.size() == 3;
    }
    std::ostringstream issues;
    static constexpr size_t max_samples = 1024;

    explicit Inventory(const SubmissionCapture& c) : capture(c) {
        for (const auto& r : c.resources) memory.push_back({r.address, r.bytes});
        std::ranges::sort(memory, {}, &Snapshot::address);
    }

    // Limit each isolated inspect() to possible table contributors. Full
    // reduction still validates the complete snapshot set once per submission.
    std::span<const Snapshot> table_memory(std::span<const Word> packet) const {
        if (packet.size() != 5 || !packet[4] || packet[4] > 0x3fff) return {};
        const Address base = packet[1] | (Address(packet[2]) << 32);
        const auto end = base + 8 * packet[4];
        if (end < base) return {}; // inspect() diagnoses address overflow.
        auto first = std::ranges::upper_bound(memory, base, {}, &Snapshot::address);
        if (first != memory.begin()) --first;
        return {first, std::ranges::lower_bound(memory, end, {}, &Snapshot::address)};
    }

    void issue(const char* probe, size_t packet, Error e) {
        if (++findings > max_samples) return;
        if (findings > 1) issues << ',';
        if (!e.word_address)
            e.locate(capture.commands.address, capture.vertex.address, capture.fragment.address);
        if (e.stage && std::string_view(e.stage) == "packet") packet = e.offset;
        issues << R"({"probe":)" << std::quoted(probe) << R"(,"packet_offset":)" << packet;
        diagnostic_fields(issues, e);
        const std::string_view stage = e.stage ? e.stage : "";
        if (!pair() && e.operation && (stage == "vertex" || stage == "fragment" || stage == "compute"))
            issues << R"(,"encoding_family":")" << family(*e.operation) << '"';
        issues << '}';
    }
    template<class Check> void probe(const char* name, size_t packet, Check check) {
        try { check(); }
        catch (const Error& e) { issue(name, packet, e); }
    }

    // After a failed reduction only observe locally established SH writes.
    // This never supplies execution state, inferred writes, or synchronization.
    // See AnyPS5 7251c7a8 Pm4.cpp ExecuteIndirectRegisters/NoteDispatchRegisters
    // and OracleCodeObject.cpp for COMPUTE_PGM_RSRC2.USER_SGPR_COUNT.
    std::array<std::optional<Word>, 0x60> sh{};
    std::ostringstream dispatches;
    size_t observed{};
    static constexpr size_t max_events = 1024;

    void shader_write(Word reg, Word value) {
        if (reg >= 0x200 && reg < 0x260) sh[reg - 0x200] = value;
    }

    void observe_dispatch(size_t at) {
        if (++observed > max_events) {
            if (observed == max_events + 1) issue("dispatch", at, {"analysis_event_limit", at});
            return;
        }
        if (observed > 1) dispatches << ',';
        dispatches << R"({"packet_offset":)" << at;
        bool inspected = false;
        probe("compute_shader", at, [&] {
            if (!sh[12] || !sh[13]) throw Error{"missing_compute_entry", at};
            const Address entry = (Address(*sh[12]) << 8) | (Address(*sh[13]) << 40);
            if (*sh[13] > 255 || !entry) throw Error{"invalid_compute_entry", at};
            dispatches << R"(,"entry":)" << entry;
            const bool first = programs.emplace("compute", entry).second;
            if (mixed) {
                const auto cmd = offline::direct_dispatch(compute_registers, capture.commands.words, at);
                switch (cmd.require(0x2e12)) {
                case 0x402c0081: inspect_clear(capture, cmd); break;
                case 0x402c0040: case 0x402c0080: inspect_fill(capture, cmd); break;
                case 0x402c00c1: inspect_upload(capture, cmd); break;
                default: throw Error{"unsupported_compute_layout", at};
                }
                inspected = true;
                dispatches << R"(,"static_inputs_validated":true)";
                return;
            }
            if (!first) return;
            if (sh[0x12] == 0x402c0041) {
                draw_detail::validated_fill_code(capture, entry, at);
                return;
            }
            for (const auto& [base, data] : memory) {
                if (entry < base || entry - base >= data.size()) continue;
                auto bytes = data.subspan(entry - base);
                if (bytes.size() % 4 || bytes.size() / 4 > max_rdna_words)
                    throw Error{"invalid_compute_entry", at, entry, bytes.size(), "resource"};
                std::vector<Word> words(bytes.size() / 4);
                std::memcpy(words.data(), bytes.data(), bytes.size());
                try { decode_rdna(words); }
                catch (Error e) {
                    if (e.operation) e.word_address = entry + 4 * e.offset;
                    throw e;
                }
                return;
            }
            throw Error{"missing_range", at, entry, 4, "resource"};
        });

        dispatches << R"(,"candidate_resources":[)";
        bool comma = false;
        if (!sh[0x13]) issue("dispatch", at, {"missing_compute_layout", at});
        const auto count = (sh[0x13].value_or(0) >> 1) & 31;
        // Unrecognized programs can consume inline scalar constants too.
        // Only inventory descriptor-shaped groups, never treat their presence
        // as proof of a read, complete overwrite or a usable surface extent.
        for (Word slot = 0; slot + 4 <= count; slot += 4) {
            std::array<Word, 8> d{};
            Word have = 0;
            while (have < d.size() && slot + have < count && sh[0x40 + slot + have]) {
                d[have] = *sh[0x40 + slot + have];
                ++have;
            }
            if (have < 4) {
                issue("compute_user_data", at, {"missing_compute_user_data", at});
                continue;
            }
            const bool image = (d[3] >> 31) != 0;
            const Word selectors = d[3] & 4095;
            if (!image && ((d[3] >> 30) || (selectors != 0xfac && selectors != 0x204 && selectors != 4)))
                continue;
            const Word format = image ? ((d[1] >> 20) & 511) : ((d[3] >> 12) & 127);
            const auto kind = image ? "image" : "buffer";
            const Address base = image ? (Address(d[0]) << 8) | (Address(d[1] & 255) << 40) :
                                         d[0] | (Address(d[1] & 65535) << 32);
            ++formats[{kind, format}];
            if (comma) dispatches << ',';
            comma = true;
            dispatches << R"({"slot":)" << slot << R"(,"kind":")" << kind
                       << R"(","format":)" << format << R"(,"address":)" << base;
            probe("compute_resource", at, [&] {
                size_t extent{};
                if (image) {
                    const bool seen = !find_resource_range(base, 1, memory).empty();
                    dispatches << R"(,"base_captured":)" << (seen ? "true" : "false");
                    if (have < 8) throw Error{"incomplete_compute_image", at, base, 0, "resource"};
                    if (inspected) {
                        // The typed decoder already checked the complete image descriptor.
                        if (d[3] == 0xa0000fac) {
                            const auto width = 1 + ((d[1] >> 30) | ((d[2] & 4095) << 2));
                            extent = size_t((width + 63) & ~63u) * (1+(d[2] >> 14)) * (1+d[4]) * 4;
                        } else extent = 65536;
                    } else try { extent = tiled_image_geometry(d, TiledFormatPolicy::compiled).size; }
                    catch (Error e) {
                        e.address = base;
                        e.stage = "resource";
                        throw e;
                    }
                } else {
                    const Word stride = d[1] >> 16;
                    if (!stride || stride >= 0x4000 || !d[2])
                        throw Error{"unsupported_buffer_extent", at, base, 0, "resource"};
                    extent = size_t(stride) * d[2];
                    // Scalar fills load a single dword from a float4 descriptor.
                    if (inspected && slot && (sh[0x12] == 0x402c0040 || sh[0x12] == 0x402c0080))
                        extent = 4;
                }
                const bool present = !find_resource_range(base, extent, memory).empty();
                dispatches << R"(,"bytes":)" << extent << R"(,"captured":)" << (present ? "true" : "false");
                if (!present) issue("compute_resource", at, {"unobserved_compute_range", at, base, extent, "resource"});
            });
            dispatches << '}';
            if (image) slot += 4;
        }
        dispatches << "]}";
    }

    // Structural inspection only. Never choose an indirect branch or
    // apply a write based on the pre-execution snapshot.
    void mixed_control(std::span<const Word> w, size_t at) try {
        using offline::ComputeStream;
        if (offline::compute_acquire(w)) {
            control_end = at+10;
        } else if (w[0] == 0xc0004600 && w.size() >= 55) {
            ComputeStream::scratch_effect(w.first(55), at, capture.commands.address+4*at);
            control_end = at+55;
        } else if (w[0] == 0xc0064900) {
            auto step = offline::decode_scoped_sync(w.first(8)).front();
            if (step.interrupt && w.size() != 8) throw Error{"early_interrupt", at};
            if (!step.address) return;
            if (step.timestamp) {
                if (remaining_clocks) --remaining_clocks;
                else issue("release", at, {"missing_release_timestamp", at, step.address, 8, "sync"});
            }
            resource_range(step.address, 8, memory);
        } else if (w[0] == 0xc0022000) {
            const auto call = ComputeStream::decode_call(w, at);
            control_end = at+12;
            compute_registers.reset();
            sh = {};
            probe("predicate", at, [&] { resource_range(call.predicate, 8, memory); });
            probe("indirect", at+4, [&] { resource_range(call.target, call.count*4, memory); });
        } else if (w[0] == 0xc0021018) {
            if (waiting || !w[1] || w[3]) throw Error{"invalid_rendering_wait", at};
            waiting.emplace(w[1],w[2]);
        } else if (w[0] == 0xc004105c) {
            if (!waiting || *waiting != std::pair{w[1],w[2]} || w[3] != 1)
                throw Error{"unmatched_flip", at};
            waiting.reset();
        } else {
            sh = {};
            compute_registers.reset();
            throw Error{"unsupported_compute_packet", at, 0, 0, "packet", w[0]};
        }
    } catch (const offline::SyncDecodeError& e) {
        throw Error{"unsupported_sync_packet", at+e.offset, 0, 0, "packet"};
    }

    // Keep the full packet inventory even if strict reduction fails. Only
    // Type-3 spans with proven boundaries can be isolated for inspection.
    // See AnyPS5 7251c7a8 libSceAgcDriver/Execution/src/Pm4.cpp.
    void packets(bool fallback) {
        const std::span<const Word> words = capture.commands.words;
        size_t budget = max_submission_words;
        for (size_t at = 0; at < words.size();) {
            const auto header = words[at];
            const Word op = (header >> 8) & 255;
            const size_t n = 2 + ((header >> 16) & 0x3fff);
            auto problem = [&](const char* reason) {
                issue("packet", at, {reason, at, 0, 0, "packet", header});
            };
            if ((header >> 30) != 3) {
                problem("expected_type3");
                break; // Payload words cannot be trusted as new headers.
            }
            ++opcodes[op];
            if (n > words.size() - at) {
                problem("truncated_packet");
                break;
            }
            const auto packet = words.subspan(at, n);
            if (mixed && !offline::setter(header) && header != 0xc0031500) {
                if (at >= control_end) probe("control", at, [&] { mixed_control(words.subspan(at), at); });
                at += n;
                continue;
            }
            switch (op) {
            case 0x9f: case 0x63: case 0x64: case 0x76: case 0x49: case 0x2d: {
                const bool table = op == 0x9f || op == 0x63 || op == 0x64;
                if (table && n == 5 && packet[4] <= 0x3fff) {
                    if (packet[4] * 2 > budget) {
                        if (op == 0x63) { sh = {}; compute_registers.reset(); }
                        problem("table_limit");
                        break;
                    }
                    budget -= packet[4] * 2;
                }
                try {
                    auto checked = inspect({packet, table ? table_memory(packet) : std::span<const Snapshot>{}});
                    if (mixed && (op == 0x63 || op == 0x76))
                        compute_registers.reduce({packet, table ? table_memory(packet) : std::span<const Snapshot>{}});
                    const auto& pairs = checked.front().pairs;
                    for (size_t i = 0; i < pairs.size(); i += 2) {
                        if (pairs[i] >= 0x400) {
                            if (op == 0x63) { sh = {}; compute_registers.reset(); }
                            problem("unsupported_register");
                            break;
                        }
                        if (fallback && op == 0x63) shader_write(pairs[i], pairs[i + 1]);
                    }
                    if (fallback && op == 0x76) {
                        if (header & 255) sh = {};
                        else for (Word i = 2; i < n; ++i) shader_write(packet[1] + i - 2, packet[i]);
                    }
                    if (op == 0x2d && (!generic_draw_range(packet[1], 0) || packet[2] != 2))
                        problem("unsupported_draw");
                } catch (Error e) {
                    if (op == 0x63 || op == 0x76) { sh = {}; compute_registers.reset(); }
                    if (std::string_view(e.stage ? e.stage : "") == "packet") e.offset += at;
                    issue(table ? "register_table" : "packet", at, e);
                }
                break;
            }
            case 0x15:
                if (fallback && n == 5) observe_dispatch(at);
                if (mixed) break; // static grid validation belongs to the typed decoder
                if (n != 5 || !packet[1] || packet[2] != 1 || packet[3] != 1 ||
                    (packet[4] != 0x41 && packet[4] != 0x61)) problem("unsupported_dispatch");
                break;
            case 0x50:
                if (!scoped_sync) problem("unsupported_dma");
                break;
            case 0x12: sh = {}; break;
            case 0x10: case 0x37: case 0x3c: case 0x46: case 0x58: case 0x79:
                break; // Synchronization depends on the ordered stream.
            default: sh = {}; problem("unsupported_operation");
            }
            at += n;
        }
    }

    // Probe explicit shader fields separately. A bad vertex must not hide
    // independent pixel failures. The three-word generated ABI has distinct
    // EMIT and SAMPLE encodings, separate from RDNA programs.
    void explicit_programs() {
        const auto& v = capture.vertex;
        const auto& f = capture.fragment;

        if (!v.words.empty()) {
            programs.emplace("vertex", v.address);
            if (pair()) {
                for (size_t i = 0; i < v.words.size(); ++i) {
                    Word w = v.words[i];
                    const char* reason = w >> 24 != 1 ? "unsupported_vertex_opcode" :
                        ((w >> 16) & 255) != 3 ? "unsupported_vertex_mask" :
                        (w & 0xfefe) ? "unsupported_vertex_uv" : nullptr;
                    if (reason) issue("vertex", 0, {reason, i, 0, 0, "vertex", w});
                }
            } else if (!std::ranges::equal(v.words, triangle_vertex)) {
                probe("vertex", 0, [&] {
                    if (is_attribute(v.words)) decode_attribute(v.words);
                    else decode_vertex(v.words);
                });
            }
        }
        if (!f.words.empty()) {
            programs.emplace("fragment", f.address);
            if (pair()) {
                probe("fragment", 0, [&] {
                    try { fragment_gain(std::span(f.words).first(2)); }
                    catch (Error e) { e.at_word("fragment", f.words); throw e; }
                });
                auto w = f.words[2];
                const char* reason = w >> 24 < 2 || w >> 24 > 4 ? "unsupported_fragment_opcode" :
                    ((w >> 16) & 255) != 15 ? "unsupported_fragment_mask" :
                    ((w >> 8) & 255) != 1 ? "unsupported_interpolation" :
                    (w & 255) ? "unsupported_texture_slot" : nullptr;
                if (reason) issue("fragment", 0, {reason, 2, 0, 0, "fragment", w});
            } else probe("pixel", 0, [&] {
                try { decode_pixel(f.words); }
                catch (const Error& e) {
                    issue("pixel", 0, e);
                    // For this ABI the ALU region starts at dword 3. Continue
                    // across VOP2s only while their encoded width is known.
                    if (std::string_view(e.reason) != "unsupported_pixel_opcode") return;
                    for (size_t i = e.offset; i < f.words.size();) {
                        const auto w = f.words[i], op = w >> 25, src = w & 511;
                        if (op >= 62 || (src >= 249 && src < 255)) break;
                        if (i != e.offset && op != 3 && op != 8)
                            issue("pixel", 0, {"unsupported_pixel_opcode", i, 0, 0, "fragment", w});
                        // Literal MAD encodings also consume a second word.
                        const bool mad = op == 32 || op == 33 || op == 44 || op == 45 || op == 55 || op == 56;
                        i += (mad || src == 255) ? 2 : 1;
                    }
                }
            });
        }
        if (pair()) probe("triangle", 0, [&] { decode_triangle({capture.commands.words, memory}); });
    }

    std::map<Address, Profile> profiles;
    void program(const CommandEvent& cmd, bool vertex) {
        auto binding = reduced_draw_binding(capture, cmd, vertex);
        const auto address = binding.entry();
        if (!programs.emplace(vertex ? "primitive" : "fragment", address).second) return;
        const auto entry = lookup(capture, binding, vertex);
        auto profile = vertex ? Profile::primitive : identify(entry);
        extract_program(entry, profile, true);
        if (!vertex) profiles.emplace(address, profile);
    }

    void linear_draw(const CommandEvent& cmd) {
        probe("texture", cmd.offset, [&] {
            std::array<Word, 8> image;
            std::array<Word, 4> sampler;
            for (Word i = 0; i < 8; ++i) image[i] = cmd.require(0x2c0c + i);
            ++formats[{"image", (image[1] >> 20) & 511}];
            for (Word i = 0; i < 4; ++i) sampler[i] = cmd.require(0x2c14 + i);
            resolve_image(image, sampler, memory);
        });
        probe("target", cmd.offset, [&] {
            ++formats[{"target", cmd.require(0xa31c)}];
            resolve_target(cmd, memory);
        });
        if (std::ranges::equal(capture.vertex.words, triangle_vertex)) return;
        probe("vertex_buffer", cmd.offset, [&] {
            const bool typed = is_attribute(capture.vertex.words);
            std::array<Word, 8> words;
            auto descriptor = std::span(words).first(typed ? 8 : 4);
            for (Word i = 0; i < descriptor.size(); ++i) descriptor[i] = cmd.require(0x2c4c + i);
            ++formats[{"buffer", (words[3] >> 12) & 127}];
            if (typed) resolve_vertex_attributes(descriptor, memory, cmd.count, cmd.first_vertex());
            else resolve_buffer(descriptor, memory, cmd.count);
        });
    }

    void draw(const CommandEvent& cmd) {
        if (!capture.fragment.words.empty()) return linear_draw(cmd);
        const auto at = cmd.offset;
        probe("primitive_program", at, [&] { program(cmd, true); });
        probe("fragment_program", at, [&] { program(cmd, false); });
        const PrimitiveViews views(cmd, memory, FramePolicy::generic);
        probe("vertex_buffer", at, [&] { views.vertices(); });
        probe("selectors", at, [&] { views.selectors(); });
        probe("viewport", at, [&] { views.viewport(); });
        probe("dimensions", at, [&] { views.dimensions(); });
        probe("texture_bindings", at, [&] {
            auto entry = reduced_draw_binding(capture, cmd, false).entry();
            auto found = profiles.find(entry);
            if (found == profiles.end()) return; // Unknown profile cannot establish slot types.
            const Word count = draw_surface_count(found->second);
            for (Word slot = 0; slot < count; ++slot) {
                probe("texture", at, [&] {
                    std::array<Word, 8> image;
                    std::array<Word, 4> sampler;
                    for (Word i = 0; i < image.size(); ++i)
                        image[i] = cmd.require(0x2c0c + 8 * slot + i);
                    ++formats[{"image", (image[1] >> 20) & 511}];
                    for (Word i = 0; i < sampler.size(); ++i)
                        sampler[i] = cmd.require(0x2c0c + 8 * count + i);
                    if (unbound_image(image, sampler)) return;
                    auto surface = tiled_image_geometry(image, TiledFormatPolicy::compiled);
                    if (!prior_writes.contains({surface.address, surface.size}) &&
                        find_resource_range(surface.address, surface.size, memory).empty())
                        issue("texture", at, {"requires_external_surface", at, surface.address,
                                              surface.size, "resource"});
                });
            }
        });
        probe("target", at, [&] {
            ++formats[{"target", cmd.require(0xa31c)}];
            const auto surface = tiled_target(cmd, TiledFormatPolicy::compiled);
            prior_writes.emplace(surface.address, surface.size);
        });
    }

    void compute(const CommandEvent& cmd) {
        const auto at = cmd.offset;
        const IndexedDispatch dispatch{cmd};
        const auto entry = dispatch.entry();
        if (cmd.get(0x2e12) == 0x402c0041) {
            if (programs.emplace("compute", entry).second)
                probe("fill_shader", at, [&] { draw_detail::validated_fill_code(capture, entry, at); });
            const auto fill = decode_fill_footprint(cmd);
            prior_writes.emplace(fill.output.address, fill.output.size);
        } else {
            if (programs.emplace("compute", entry).second) probe("compute_shader", at, [&] {
                for (auto [base, bytes] : memory)
                    if (entry >= base && entry - base < bytes.size()) {
                        dispatch.program(bytes.subspan(entry - base));
                        return;
                    }
                throw Error{"missing_range", at, entry, 4, "resource"};
            });
            const auto lanes = dispatch.lanes();
            for (Word reg : {0x2e40, 0x2e44}) probe("compute_buffer", at, [&] {
                auto descriptor = dispatch.descriptor(reg);
                ++formats[{"buffer", (descriptor[3] >> 12) & 127}];
                resolve_buffer(descriptor, memory, lanes);
            });
        }
    }

    std::ostringstream dependencies;
    std::set<Address> releases;

    void synchronization(size_t samples, const std::map<Address, size_t>& labels) {
        using enum offline::SyncStep::Kind;
        const auto& commands = capture.commands;
        const auto steps = offline::decode_scoped_sync(commands.words, commands.address);
        scoped_sync = true;
        Address scratch{};
        size_t capacity{};
        Word value{};
        bool comma = false;
        for (const auto& step : steps) {
            switch (step.kind) {
            case blank_flip:
                if (capture.queue_id != 1)
                    issue("blank_flip", step.offset, {"invalid_blank_queue", step.offset, 0, 0, "sync"});
                break;
            case nop:
                scratch = commands.address + (step.offset + 1) * 4;
                capacity = (step.length - 1) * 4;
                break;
            case dma:
                if (step.address < scratch || step.address - scratch >= capacity)
                    issue("dma", step.offset, {"invalid_scratch_target", step.offset, step.address, 4, "resource"});
                value = 0;
                break;
            case wait:
                if ((value & step.mask) != step.value)
                    issue("wait", step.offset, {"unsatisfied_wait", step.offset, step.address, 4, "sync"});
                break;
            case event: case acquire: break;
            case release:
                if (step.mask == UINT32_MAX) {
                    value = Word(step.value);
                    break; // Scratch dwords never provide independent 64-bit labels.
                }
                if (!step.address) break;
                if (find_resource_range(step.address, 8, memory).empty()) {
                    if (auto it = labels.find(step.address); it != labels.end()) {
                        if (comma) dependencies << ',';
                        dependencies << R"({"packet_offset":)" << step.offset
                                     << R"(,"address":)" << step.address
                                     << R"(,"bytes":8,"producer_index":)" << it->second << '}';
                        comma = true;
                    } else {
                        issue("release", step.offset, {"requires_prior_label", step.offset, step.address, 8, "resource"});
                    }
                }
                releases.insert(step.address);
                if (!step.timestamp) break;
                if (samples) --samples;
                else issue("release", step.offset, {"missing_release_timestamp", step.offset, step.address, 8, "sync"});
                break;
            }
        }
        // Match the offline renderer's bound on retained output ranges.
        auto retained = labels.size();
        for (Address address : releases) {
            if (!labels.contains(address) && ++retained > 4096) {
                issue("release", 0, {"offline_write_limit", 0, address, 8, "resource"});
                break;
            }
        }
        if (samples) issue("release", 0, {"extra_release_timestamp", 0, 0, 0, "sync"});
    }

    void run(std::ostream& out, size_t samples, const std::map<Address, size_t>& labels) {
        try {
            synchronization(samples, labels);
        } catch (const std::runtime_error&) {
            // Not a synchronization-only submission. Probe the normal decoder.
        }
        bool fallback = false;
        const auto& b = capture.commands;
        const Submission stream{b.words, memory};
        const bool frame = !b.words.empty() && (b.words[0] == 0xc0001200 || b.words[0] == 0xc004105c);
        mixed = !scoped_sync && capture.vertex.words.empty() && capture.fragment.words.empty() &&
                offline::compute_stream(b.words);
        if (mixed) {
            fallback = true;
            remaining_clocks = samples;
        } else if (!scoped_sync && !pair()) {
            probe("reduction", 0, [&] {
                fallback = true;
                auto events = frame ? CommandReducer{}.reduce_frame(stream, b.address, FramePolicy::generic).events :
                                      CommandReducer{}.reduce_ordered(stream, b.address);
                fallback = false;
                for (const auto& event : events) {
                    auto cmd = std::get_if<CommandEvent>(&event);
                    if (!cmd) continue;
                    if (++examined > max_events) throw Error{"analysis_event_limit", cmd->offset};
                    if (cmd->kind == CommandKind::draw) draw(*cmd);
                    else probe("compute", cmd->offset, [&] { compute(*cmd); });
                }
            });
        }

        packets(fallback);
        if (remaining_clocks) issue("release", 0, {"extra_release_timestamp", 0, 0, 0, "sync"});
        if (waiting) issue("control", b.words.size(), {"missing_flip", b.words.size()});
        explicit_programs();
        out << R"({"diagnostic_only":true,"executed":false,"decoder":"built_in","packets":[)";
        bool comma = false;
        for (const auto& [op, count] : opcodes) {
            if (comma) out << ',';
            out << R"({"opcode":)" << op << R"(,"count":)" << count << '}';
            comma = true;
        }
        out << R"(],"resources":)" << memory.size() << R"(,"formats":[)";
        comma = false;
        for (const auto& [key, count] : formats) {
            if (comma) out << ',';
            out << R"({"type":")" << key.first << R"(","value":)" << key.second
                << R"(,"count":)" << count << '}';
            comma = true;
        }
        out << R"(],"shaders":[)";
        comma = false;
        for (const auto& [stage, entry] : programs) {
            if (comma) out << ',';
            out << R"({"stage":")" << stage << R"(","entry":)" << entry << '}';
            comma = true;
        }
        out << R"(],"diagnostic_dispatches":[)" << dispatches.str();
        out << R"(],"diagnostic_dispatches_truncated":)" << (observed > max_events ? "true" : "false");
        out << R"(,"label_dependencies":[)" << dependencies.str();
        out << R"(],"finding_count":)" << findings << R"(,"findings_truncated":)"
            << (findings > max_samples ? "true" : "false") << R"(,"findings":[)" << issues.str() << "]}";
    }
};
}

void analyze_all(const SubmissionCapture& capture, std::ostream& out, size_t samples) {
    Inventory{capture}.run(out, samples, {});
}

void OfflineAnalysis::submit(const SubmissionCapture& capture, std::ostream& out, size_t samples,
                             size_t index, bool complete_and_retired) {
    // Missing or unreadable entries break the chain of evidence. A new
    // observation supersedes overlapping outputs, even for partial ranges.
    if (index != previous + 1) labels.clear();
    previous = 0;
    auto invalidate = [&](Address address, size_t size) {
        auto it = labels.lower_bound(address & ~Address{7});
        while (it != labels.end() && size && (it->first < address || it->first - address < size))
            it = labels.erase(it);
    };
    for (const auto* b : {&capture.commands, &capture.vertex, &capture.fragment})
        invalidate(b->address, b->words.size() * 4);
    for (const auto& r : capture.resources) invalidate(r.address, r.bytes.size());

    Inventory inventory{capture};
    inventory.run(out, samples, labels);
    // Unknown writes, unresolved inputs or failed probes can invalidate
    // arbitrary addresses. Never carry provenance through those boundaries.
    if (!index || !complete_and_retired || !inventory.scoped_sync || inventory.findings) {
        labels.clear();
        return;
    }
    for (Address address : inventory.releases) labels[address] = index;
    previous = index;
}
}
