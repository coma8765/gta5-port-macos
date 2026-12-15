#include "fill_renderer.hpp"
#include "gpu/draw_requirements.hpp"
#include "gpu/draw_surfaces.hpp"
#include "gpu/raster.hpp"
#include "gpu/shader/modulation_inputs.hpp"
#include "gpu/surface_history.hpp"

#include <bit>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

using namespace ps5::gpu;

namespace {
using fragment_resource::Profile;

const char* profile_name(Profile profile) {
    switch (profile) {
    case Profile::modulated: return "modulated";
    case Profile::masked: return "masked";
    case Profile::interpolated: return "interpolated";
    case Profile::alpha_composite: return "alpha_composite";
    case Profile::horizontal_filter: return "horizontal_filter";
    case Profile::vertical_filter: return "vertical_filter";
    case Profile::color: return "color";
    case Profile::procedural: return "procedural";
    default: throw Error{"unsupported_fragment_profile", 0};
    }
}

// Track references and observed acquire packets only. A dependency does
// not establish successful execution, cache visibility or presentation.
class Audit {
    std::optional<SurfaceHistory> history{std::in_place};
    std::optional<SurfaceDependencies> unreleased;
    std::optional<FillBatch> fills;
    const char* fill_status = "ok";
    unsigned global{}, ranges{}, draws{}, dispatches{};
    bool complete = true;
    unsigned previous_acquires{};
    std::ostringstream report;

    void field(std::string_view name, auto probe) {
        try {
            const char* value = probe();
            report << ' ' << name << '=' << value;
        } catch (const Error& e) {
            report << ' ' << name << '=' << e.reason;
            complete = false;
        }
    }

    void check(std::string_view name, auto probe) {
        field(name, [&] { probe(); return "ok"; });
    }

    // Validate the last clear at this boundary independently of the
    // other descriptor. A future overwrite cannot initialize this draw.
    void clear(TiledSurface surface) const {
        if (!fills) throw Error{fill_status, 0};
        for (size_t i = dispatches; i > 0; --i) {
            const auto step = fills->step(i-1);
            if (step.extent.address == surface.address) {
                surface.check_clear(step.extent, step.expected);
                return;
            }
        }
        throw Error{"missing_clear", 0};
    }

    void dispatch(const CommandEvent& cmd) try {
        const auto index = dispatches++;
        if (!fills) return;
        if (index >= fills->dispatches()) throw Error{"invalid_batch_fill_order", cmd.offset};
        const auto step = fills->step(index);
        if (step.offset != cmd.offset || step.prior_draws != draws)
            throw Error{"invalid_batch_fill_order", cmd.offset};
        if (!history) return;
        if (unreleased) {
            const auto address = step.extent.address;
            const auto sampled = [&](const auto& read) { return read && read->address == address; };
            if (unreleased->after.address == address ||
                std::ranges::any_of(unreleased->sampled, sampled))
                throw Error{"missing_batch_release", cmd.offset};
        }
        history->clear(step.extent, step.expected, cmd.offset);
    } catch (const Error& e) {
        fill_status = e.reason;
        history.reset();
        complete = false;
    }

    static const char* writer(const SurfaceState& state) {
        return state.writer == SurfaceWriter::clear ? "clear" : "prior_target";
    }

    void surfaces(const CommandEvent& draw, std::optional<Profile> profile) {
        // Preserve the original first-slot field names for single-image
        // consumers. The additional fields follow guest descriptor order.
        constexpr const char* names[]{"image", "image1", "image2"};
        const auto count = profile ? draw_surface_count(*profile) : 0;
        DrawSurfaces images{};
        std::array<const char*,3> errors{};
        if (profile) {
            images = draw_surfaces(draw, *profile, [&](Word slot, const Error& e) {
                errors[slot] = e.reason;
                complete = false;
                history.reset();
            });
        }
        for (size_t i = 0; i < count; ++i) {
            const auto status = errors[i] ? errors[i] : images[i] ? "ok" : "unbound_zero";
            report << ' ' << names[i] << '=' << status;
            if (images[i]) check(std::string(names[i]) + "_clear", [&] { clear(*images[i]); });
        }
        std::optional<TiledSurface> target;
        check("target", [&] { target = tiled_target(draw); });
        if (target) {
            check("target_clear", [&] { clear(*target); });
            check("raster", [&] { resolve_raster(draw, target->width, target->height); });
        }

        // Never publish versions through an incomplete set of reads.
        if (global == previous_acquires) {
            for (size_t i = 0; i < count; ++i)
                if (images[i]) report << ' ' << names[i] << "_source=missing_acquire";
            if (target) report << " target_source=missing_acquire";
            history.reset();
            return;
        }
        if (!history || !target || !profile) {
            history.reset();
            return;
        }
        try {
            const auto versions = history->draw(images, *target, draw.offset);
            for (size_t i = 0; i < count; ++i) {
                if (const auto& read = versions.sampled[i])
                    report << ' ' << names[i] << "_source=" << writer(*read)
                           << ' ' << names[i] << "_version=" << read->version;
            }
            report << " target_source=" << writer(versions.before)
                   << " target_load_version=" << versions.before.version
                   << " target_store_version=" << versions.after.version;
            unreleased.emplace(versions);
        } catch (const Error& e) {
            bool source = false;
            for (size_t i = 0; i < count; ++i) {
                if (images[i] && images[i]->address == e.address) {
                    report << ' ' << names[i] << "_source=" << e.reason;
                    source = true;
                }
            }
            if (!source) report << " target_source=" << e.reason;
            history.reset();
            complete = false;
        }
    }

    void audit_draw(const SubmissionCapture& capture, std::span<const Snapshot> memory,
                    const CommandEvent& draw) {
        if (++draws > max_audit_draws) throw Error{"draw_audit_limit", draw.offset};
        report << "draw=" << draws << " global_acquires=" << global << " range_acquires=" << ranges;
        check("ordering", [&] {
            if (global == previous_acquires) throw Error{"missing_acquire", draw.offset};
        });
        check("input_control", [&] { validate_draw_inputs(draw, draw.require(0xa1b6)); });
        check("color_mask", [&] { resolve_write_mask(draw); });
        bool vertex = false;
        check("vertex_shader", [&] {
            resolve_primitive_vertex(capture, draw);
            vertex = true;
        });
        std::optional<DrawFragment> fragment;
        check("fragment_shader", [&] {
            fragment = resolve_draw_fragment(capture, draw, draw.require(0xa1b6));
        });
        const auto profile = fragment ? std::optional(fragment->profile) : std::nullopt;
        report << " profile=" << (profile ? profile_name(*profile) : "unresolved");

        // Only the checked shader pair establishes which SH words may
        // be interpreted as descriptors or pointers into captured memory.
        if (vertex && profile) {
            auto primitive = [&] { return PrimitiveViews(draw, memory); };
            std::optional<BufferView> vertices;
            std::optional<std::array<float,2>> viewport;
            std::optional<std::array<int32_t,2>> dimensions;
            bool selectors = false;
            check("vertices", [&] { vertices = primitive().vertices(); });
            check("selectors", [&] { primitive().selectors(); selectors = true; });
            check("viewport", [&] { viewport = primitive().viewport(); });
            check("dimensions", [&] { dimensions = primitive().dimensions(); });
            std::optional<std::array<float,2>> parameters;
            std::optional<float> phase;
            std::optional<std::array<float,4>> color;
            if (fragment_resource::uses_parameters(*profile)) {
                check("parameters", [&] {
                    const auto pair = std::bit_cast<std::array<float,2>>(parameter_buffer(draw).load<2>(0, memory));
                    if (*profile == Profile::procedural) {
                        for (float value : pair) ProceduralProgram::validate_divisor(value);
                    } else if (*profile == Profile::color) {
                        for (float value : pair) ColorProgram::validate_scale(value);
                    } else {
                        modulation_inputs::validate_pair(pair, draw.offset);
                    }
                    parameters = pair;
                });
                check("phase", [&] {
                    const float value = std::bit_cast<float>(phase_buffer(draw).load<1>(0x570, memory)[0]);
                    if (*profile == Profile::procedural) {
                        ProceduralProgram::validate_phase(value);
                    } else if (*profile == Profile::color) {
                        ColorProgram::validate_phase(value, 0);
                    } else {
                        modulation_inputs::validate_phase(value, draw.offset);
                    }
                    phase = value;
                });
                if (*profile == Profile::color) check("color", [&] {
                    const auto rgba = phase_buffer(draw).load<4>(ColorProgram::color_offset, memory);
                    const auto value = std::bit_cast<std::array<float,4>>(rgba);
                    ColorProgram::validate_color(value, 0);
                    color = value;
                });
            } else if (fragment_resource::is_filter(*profile)) {
                check("filter_step", [&] {
                    const auto step = phase_buffer(draw).load<1>(FilterProgram::step().byte_offset, memory);
                    validate_filter_spacing(std::bit_cast<float>(step[0]), draw.offset);
                });
            }

            if (vertices && selectors && viewport && dimensions) {
                const auto route = draw.require(0xa1b6) == 1 ?
                    PrimitiveRoute::modulation_param1 : PrimitiveRoute::interpolated;
                const bool graph = *profile == Profile::color || *profile == Profile::procedural;
                const auto use = *profile == Profile::modulated ? CoordinateUse::modulated :
                                 graph ? CoordinateUse::graph :
                                 *profile == Profile::masked ? CoordinateUse::finite_only : CoordinateUse::sampled;
                // Keep the existing combined diagnostic for modulation.
                const bool modulation = *profile == Profile::modulated && parameters && phase;
                std::optional<VertexBounds> bounds;
                check(modulation ? "modulation" : "vertex_bounds", [&] {
                    bounds = vertex_bounds(vertices->bytes, vertices->stride, *viewport,
                                           *dimensions, route, use, draw.offset);
                    if (modulation)
                        modulation_inputs::validate_angle((*parameters)[1], *phase, bounds->max_v, draw.offset);
                });

                // A missing or invalid load has its own diagnostic. Never
                // validate arithmetic against placeholder constants.
                if (graph && bounds && parameters && phase && (*profile != Profile::color || color)) {
                    check("graph", [&] {
                        const std::array args{(*parameters)[0], (*parameters)[1], *phase};
                        if (*profile == Profile::procedural)
                            std::get<ProceduralProgram>(fragment->graph).validate_inputs(args, bounds->max_abs_uv);
                        else
                            std::get<ColorProgram>(fragment->graph).validate_inputs(args, *color, bounds->max_abs_uv);
                    });
                }
            }
        }
        surfaces(draw, vertex ? profile : std::nullopt);
        report << '\n';
    }

public:
    std::string run(const SubmissionCapture& capture) {
        std::vector<Snapshot> resources;
        for (auto& r : capture.resources) resources.push_back({r.address, r.bytes});
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, resources},
                                                         capture.commands.address);
        try { fills.emplace(capture, FillScope::all); }
        catch (const Error& e) {
            complete = false;
            fill_status = e.reason;
            history.reset();
        }
        for (const auto& event : frame.events) {
            if (auto sync = std::get_if<SyncEvent>(&event)) {
                if (sync->kind == SyncOp::acquire_global) {
                    ++global;
                    if (history) history->acquire(*sync);
                    unreleased.reset();
                }
                ranges += sync->kind == SyncOp::acquire_range;
                continue;
            }
            const auto& cmd = std::get<CommandEvent>(event);
            if (cmd.kind == CommandKind::dispatch) dispatch(cmd);
            else audit_draw(capture, resources, cmd);
            previous_acquires = global;
        }
        if (fills && fills->dispatches() != dispatches)
            throw Error{"invalid_batch_fill_order", capture.commands.words.size()};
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
        if (draw.color) std::cout << " color=" << *draw.color;
        if (draw.filter_step) std::cout << " filter_step=" << *draw.filter_step;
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
