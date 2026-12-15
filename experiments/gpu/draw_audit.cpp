#include "fill_renderer.hpp"
#include "gpu/primitive_views.hpp"
#include "gpu/raster.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/tiled.hpp"

#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>

using namespace ps5::gpu;

namespace {
template<std::size_t N>
std::array<Word,N> registers(const CommandEvent& draw, Word first) {
    std::array<Word,N> words;
    for (Word i = 0; i < N; ++i) words[i] = draw.require(first + i);
    return words;
}

void fragment(const SubmissionCapture& capture, const CommandEvent& draw, Word inputs) {
    if (inputs == 1) {
        auto program = decode_modulation(resolve_bound_modulation(capture, draw).words);
        if (program.resource_sgpr() || program.sampler_sgpr() != 8 || program.m0_sgpr() != 20 ||
            program.parameters().resource_sgpr != 16 || program.phase().resource_sgpr != 12)
            throw Error{"unsupported_modulation_binding", draw.offset};
    } else if (inputs == 2) {
        auto program = decode_masked(resolve_bound_masked(capture, draw).words);
        auto& p = program.products();
        if (p.resource_sgpr() || p.sampler_sgpr() != 8 || p.m0_sgpr() != 12)
            throw Error{"unsupported_mask_binding", draw.offset};
    } else throw Error{"unknown_profile", draw.offset};
}

// Track references and observed acquire packets only. A dependency does
// not establish successful execution, cache visibility or presentation.
class Audit {
    struct Write { TiledSurface surface; unsigned acquires; };
    std::vector<Write> writes;
    std::optional<FillBatch> fills;
    unsigned global{}, ranges{}, draws{}, dispatches{};
    bool complete = true;
    unsigned previous_acquires{};
    std::ostringstream report;

    void field(const char* name, auto probe) {
        try {
            const char* value = probe();
            report << ' ' << name << '=' << value;
        } catch (const Error& e) {
            report << ' ' << name << '=' << e.reason;
            complete = false;
        }
    }

    void check(const char* name, auto probe) {
        field(name, [&] { probe(); return "ok"; });
    }

    void clear(TiledSurface surface) const {
        if (fills) {
            for (std::size_t i = 0; i < fills->destinations(); ++i) {
                auto extent = fills->extent(i);
                if (extent.address == surface.address) {
                    surface.check_clear(extent, fills->expected(i));
                    return;
                }
            }
        }
        throw Error{"missing_clear", 0};
    }

    static bool overlaps(TiledSurface a, TiledSurface b) {
        return a.address < b.address + b.size && b.address < a.address + a.size;
    }

    const char* source(TiledSurface surface, bool writing) const {
        const Write* prior = nullptr;
        for (const auto& write : writes) {
            if (!overlaps(surface, write.surface)) continue;
            if (writing || prior) throw Error{"repeated_target", 0};
            if (surface != write.surface) throw Error{"surface_alias", 0};
            prior = &write;
        }
        if (!prior) {
            clear(surface);
            return "clear";
        }
        if (prior->acquires == global) throw Error{"missing_acquire", 0};
        return "prior_target";
    }

    void surfaces(const CommandEvent& draw) {
        std::optional<TiledSurface> image, target;
        field("image", [&] {
            auto t = registers<8>(draw, 0x2c0c);
            auto s = registers<4>(draw, 0x2c14);
            if (unbound_image(t, s)) return "unbound_zero";
            image = tiled_image(t, s);
            return "ok";
        });
        check("target", [&] { target = tiled_target(draw); });
        if (image) {
            check("image_clear", [&] { clear(*image); });
            field("image_source", [&] {
                if (target && overlaps(*image, *target)) throw Error{"texture_target_alias", 0};
                return source(*image, false);
            });
        }
        if (target) {
            check("target_clear", [&] { clear(*target); });
            field("target_source", [&] { return source(*target, true); });
            check("raster", [&] { resolve_raster(draw, target->width, target->height); });
            writes.push_back({*target, global});
        }
    }

    void audit_draw(const SubmissionCapture& capture, std::span<const Snapshot> memory,
                    const CommandEvent& draw) {
        if (++draws > 64) throw Error{"draw_audit_limit", draw.offset};
        report << "draw=" << draws << " global_acquires=" << global << " range_acquires=" << ranges;
        check("ordering", [&] {
            if (global == previous_acquires) throw Error{"missing_acquire", draw.offset};
        });
        Word inputs = 0;
        field("profile", [&] {
            inputs = draw.require(0xa1b6);
            if (inputs == 1) return "modulated";
            if (inputs == 2) return "masked";
            throw Error{"unknown_profile", draw.offset};
        });
        check("input_control", [&] {
            if (!(inputs == 1 && draw.require(0xa191) == 1) &&
                !(inputs == 2 && !draw.require(0xa191) && draw.require(0xa192) == 1))
                throw Error{"unsupported_input_control", draw.offset};
        });
        check("color_mask", [&] {
            if (draw.require(0xa08e) != 15 || draw.require(0xa08f) != 15)
                throw Error{"unsupported_color_mask", draw.offset};
        });
        check("vertex_shader", [&] { resolve_primitive_vertex(capture, draw); });
        check("fragment_shader", [&] { fragment(capture, draw, inputs); });
        auto primitive = [&] { return PrimitiveViews(draw, memory); };
        check("vertices", [&] { primitive().vertices(); });
        check("selectors", [&] { primitive().selectors(); });
        check("viewport", [&] { primitive().viewport(); });
        check("dimensions", [&] { primitive().dimensions(); });
        if (inputs == 1) {
            check("parameters", [&] { Float4Buffer(registers<4>(draw, 0x2c1c), 1).load<2>(0, memory); });
            check("phase", [&] { Float4Buffer(registers<4>(draw, 0x2c18), 91).load<1>(0x570, memory); });
        }
        surfaces(draw);
        report << '\n';
    }

public:
    std::string run(const SubmissionCapture& capture) {
        std::vector<Snapshot> resources;
        for (auto& r : capture.resources) resources.push_back({r.address, r.bytes});
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, resources},
                                                         capture.commands.address);
        const char* fill_status = "ok";
        try { fills.emplace(capture); }
        catch (const Error& e) { complete = false; fill_status = e.reason; }
        for (const auto& event : frame.events) {
            if (auto sync = std::get_if<SyncEvent>(&event)) {
                global += sync->kind == SyncOp::acquire_global;
                ranges += sync->kind == SyncOp::acquire_range;
                continue;
            }
            const auto& cmd = std::get<CommandEvent>(event);
            if (cmd.kind == CommandKind::dispatch) {
                if (draws) throw Error{"dispatch_after_draw", cmd.offset};
                ++dispatches;
            } else audit_draw(capture, resources, cmd);
            previous_acquires = global;
        }
        report << "audit=draw_dependencies status=" << (complete && draws ? "checked" : "incomplete")
               << " draws=" << draws << " dispatches=" << dispatches << " fills=" << fill_status
               << " global_acquires=" << global << " range_acquires=" << ranges
               << " executed=false presented=false\n";
        return report.str();
    }
};
}

int main(int argc, char** argv) try {
    if (argc != 3 || std::string_view(argv[1]) != "--submission") {
        std::cerr << "expected --submission capture.ps5s\n";
        return 1;
    }
    std::ifstream file(argv[2], std::ios::binary);
    if (!file) throw Error{"submission_unavailable", 0};
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (file.bad() || !file.eof()) throw Error{"submission_read_failed_or_oversize", 0};
    bytes.resize(file.gcount());
    std::cout << Audit{}.run(decode_submission(bytes));
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
