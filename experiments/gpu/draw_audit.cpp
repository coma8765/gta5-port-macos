#include "fill_renderer.hpp"
#include "gpu/draw_requirements.hpp"
#include "gpu/raster.hpp"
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
        if (++draws > max_audit_draws) throw Error{"draw_audit_limit", draw.offset};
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
        check("input_control", [&] { validate_draw_inputs(draw, inputs); });
        check("color_mask", [&] {
            if (draw.require(0xa08e) != 15 || draw.require(0xa08f) != 15)
                throw Error{"unsupported_color_mask", draw.offset};
        });
        check("vertex_shader", [&] { resolve_primitive_vertex(capture, draw); });
        check("fragment_shader", [&] { validate_draw_fragment(capture, draw, inputs); });
        auto primitive = [&] { return PrimitiveViews(draw, memory); };
        check("vertices", [&] { primitive().vertices(); });
        check("selectors", [&] { primitive().selectors(); });
        check("viewport", [&] { primitive().viewport(); });
        check("dimensions", [&] { primitive().dimensions(); });
        if (inputs == 1) {
            check("parameters", [&] { parameter_buffer(draw).load<2>(0, memory); });
            check("phase", [&] { phase_buffer(draw).load<1>(0x570, memory); });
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

// Explicit local diagnostic only. Complete validation precedes the first
// address, so a later invalid draw cannot publish a partial request.
void print_requirements(const DrawRequirements& plan) {
    std::cout << std::boolalpha;
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& range = plan.ranges[i];
        std::cout << "range=" << i << " address=0x" << std::hex << range.address << std::dec
                  << " bytes=" << range.size << " captured=" << range.captured << '\n';
    }
    for (std::size_t i = 0; i < plan.draws.size(); ++i) {
        const auto& draw = plan.draws[i];
        std::cout << "draw=" << i + 1 << " offset=" << draw.offset << " selectors=" << draw.selectors
                  << " viewport=" << draw.viewport << " dimensions=" << draw.dimensions;
        if (draw.parameters) std::cout << " parameters=" << *draw.parameters << " phase=" << *draw.phase;
        std::cout << " missing_window_offset=" << draw.missing_window_offset << '\n';
    }
    std::cout << "audit=requirements ranges=" << plan.ranges.size() << " draws=" << plan.draws.size()
              << " executed=false presented=false\n";
}
}

int main(int argc, char** argv) try {
    const bool requirements = argc == 4 && std::string_view(argv[3]) == "--requirements";
    if ((!requirements && argc != 3) || std::string_view(argv[1]) != "--submission") {
        std::cerr << "expected --submission capture.ps5s [--requirements]\n";
        return 1;
    }
    std::ifstream file(argv[2], std::ios::binary);
    if (!file) throw Error{"submission_unavailable", 0};
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (file.bad() || !file.eof()) throw Error{"submission_read_failed_or_oversize", 0};
    bytes.resize(file.gcount());
    const auto capture = decode_submission(bytes);
    if (requirements) print_requirements(draw_requirements(capture));
    else std::cout << Audit{}.run(capture);
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
