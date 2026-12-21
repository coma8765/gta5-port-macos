#include "offline_analysis.hpp"
#include "diagnostics.hpp"
#include "offline_sync.hpp"
#include "gpu/image_view.hpp"
#include "gpu/capture_draw_inputs.hpp"
#include "gpu/draw_surfaces.hpp"
#include "gpu/indexed_compute.hpp"
#include "gpu/shader/attribute.hpp"
#include "gpu/shader/pixel.hpp"
#include "gpu/shader/vertex.hpp"

#include <algorithm>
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
    bool scoped_sync{};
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

    // Keep the full packet inventory even if strict reduction fails. Only
    // Type-3 spans with proven boundaries can be isolated for inspection.
    // See AnyPS5 7251c7a8 libSceAgcDriver/Execution/src/Pm4.cpp.
    void packets() {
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
            switch (op) {
            case 0x9f: case 0x63: case 0x64: case 0x76: case 0x49: case 0x2d: {
                const bool table = op == 0x9f || op == 0x63 || op == 0x64;
                if (table && n == 5 && packet[4] <= 0x3fff) {
                    if (packet[4] * 2 > budget) { problem("table_limit"); break; }
                    budget -= packet[4] * 2;
                }
                try {
                    auto checked = inspect({packet, table ? table_memory(packet) : std::span<const Snapshot>{}});
                    const auto& pairs = checked.front().pairs;
                    for (size_t i = 0; i < pairs.size(); i += 2)
                        if (pairs[i] >= 0x400) problem("unsupported_register");
                    if (op == 0x2d && (!generic_draw_range(packet[1], 0) || packet[2] != 2))
                        problem("unsupported_draw");
                } catch (Error e) {
                    if (std::string_view(e.stage ? e.stage : "") == "packet") e.offset += at;
                    issue(table ? "register_table" : "packet", at, e);
                }
                break;
            }
            case 0x15:
                if (n != 5 || !packet[1] || packet[2] != 1 || packet[3] != 1 ||
                    (packet[4] != 0x41 && packet[4] != 0x61)) problem("unsupported_dispatch");
                break;
            case 0x50:
                if (!scoped_sync) problem("unsupported_dma");
                break;
            case 0x10: case 0x12: case 0x37: case 0x3c: case 0x46: case 0x58: case 0x79:
                break; // Synchronization depends on the ordered stream.
            default: problem("unsupported_operation");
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
        packets();
        explicit_programs();
        const auto& b = capture.commands;
        const Submission stream{b.words, memory};
        const bool frame = !b.words.empty() && (b.words[0] == 0xc0001200 || b.words[0] == 0xc004105c);
        if (!scoped_sync && !pair()) {
            probe("reduction", 0, [&] {
                auto events = frame ? CommandReducer{}.reduce_frame(stream, b.address, FramePolicy::generic).events :
                                      CommandReducer{}.reduce_ordered(stream, b.address);
                for (const auto& event : events) {
                    auto cmd = std::get_if<CommandEvent>(&event);
                    if (!cmd) continue;
                    if (++examined > 1024) throw Error{"analysis_event_limit", cmd->offset};
                    if (cmd->kind == CommandKind::draw) draw(*cmd);
                    else probe("compute", cmd->offset, [&] { compute(*cmd); });
                }
            });
        }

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
        out << R"(],"label_dependencies":[)" << dependencies.str();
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
