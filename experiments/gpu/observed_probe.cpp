#include "observed_batch.hpp"
#include "compiled_artifact.hpp"

#include <charconv>
#include <fstream>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

static std::vector<uint8_t> read_capture(const char* path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw Error{"submission_unavailable", 0};
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (file.bad() || !file.eof()) throw Error{"submission_read_failed_or_oversize", 0};
    bytes.resize(file.gcount());
    return bytes;
}

static void identity(const SubmissionCapture& capture) {
    std::cerr << " origin=" << (capture.origin == Origin::generated ? "generated" : "live")
              << " queue=" << capture.queue_id << " sequence=" << capture.sequence;
}

static int replay(const SubmissionCapture& capture, bool verify, bool first_draw) {
    // Renderer validation can use draw ordinals or other local indices.
    // Only report packet offsets from the adapter and shader PCs from decoders.
    const char* stage = "packet";
    try {
        std::optional<FirstDrawInputs> plan;
        if (first_draw) {
            plan = first_draw_inputs(capture);
            if (!plan->dimensions_valid)
                throw Error{"invalid_primitive_dimensions", plan->draw_offset, 0, 0, "geometry"};
        }
        const ObservedBatch batch(capture, first_draw ? ObservedBatch::Mode::first_draw
                                                       : ObservedBatch::Mode::normal);
        stage = "renderer";
        BatchRenderer renderer;
        auto render = [&](const ObservedBatch& input, std::vector<uint8_t>& pixels, bool* coverage) {
            stage = "renderer";
            int rc;
            try {
                rc = coverage ? input.run_visibility(renderer, pixels, *coverage)
                              : input.run(renderer, pixels);
            } catch (Error& e) {
                if (!e.stage && e.draw_index && *e.draw_index < input.draw_count()) {
                    e.offset = input.dependencies(*e.draw_index).after.offset;
                    stage = "packet";
                }
                throw;
            }
            if (rc) {
                std::cerr << "reason=" << (rc == 77 ? "metal_unavailable" : "render_failed");
                identity(capture);
                std::cerr << " stage=renderer\n";
                return rc;
            }
            if (pixels.empty()) throw Error{"empty_output", 0};
            return 0;
        };

        std::vector<uint8_t> rgba;
        bool coverage = false;
        if (int rc = render(batch, rgba, first_draw ? &coverage : nullptr)) return rc;
        const auto dimensions = batch.final_dimensions();
        const auto [width, height] = dimensions;
        if (rgba.size() != size_t(width) * height * 4)
            throw Error{"invalid_output_size", 0, 0, 0, "verification"};
        if (verify) {
            // Rebuild the command graph, including its initial clears and
            // surface history. Only the Metal renderer stays warm.
            stage = "packet";
            std::optional<FirstDrawInputs> again_plan;
            if (first_draw) again_plan = first_draw_inputs(capture);
            const ObservedBatch again(capture, first_draw ? ObservedBatch::Mode::first_draw
                                                           : ObservedBatch::Mode::normal);
            std::vector<uint8_t> repeated;
            bool repeated_coverage = false;
            if (int rc = render(again, repeated, first_draw ? &repeated_coverage : nullptr)) return rc;
            if (again.final_dimensions() != dimensions || repeated != rgba)
                throw Error{"replay_mismatch", 0, 0, 0, "verification"};
            if (first_draw && repeated_coverage != coverage)
                throw Error{"visibility_mismatch", 0, 0, 0, "verification"};
            if (first_draw && (again.dependencies(0).before != batch.dependencies(0).before ||
                               again.dependencies(0).sampled != batch.dependencies(0).sampled))
                throw Error{"surface_version_mismatch", 0, 0, 0, "verification"};
        }

        // No pixels reach stdout before every requested pass has succeeded.
        std::cout.write(reinterpret_cast<const char*>(rgba.data()), rgba.size());
        if (!std::cout.flush()) throw Error{"output_failed", 0, 0, 0, "output"};
        std::cerr << "offscreen draws=" << batch.draw_count() << " images=" << batch.image_count()
                  << " width=" << width << " height=" << height
                  << " bytes=" << rgba.size() << " presented=false";
        if (first_draw) {
            const auto& deps = batch.dependencies(0);
            std::cerr << " first_draw_only=true coverage=" << (coverage ? "true" : "false")
                      << " target_before_version=" << deps.before.version
                      << " target_before_offset=" << deps.before.offset;
            if (deps.sampled[0])
                std::cerr << " sampled0_version=" << deps.sampled[0]->version
                          << " sampled0_offset=" << deps.sampled[0]->offset;
        }
        identity(capture);
        std::cerr << (verify ? " passes=2 verified=true\n" : " passes=1 verified=false\n");
        return 0;
    } catch (const Error& e) {
        std::cerr << "reason=" << e.reason;
        identity(capture);
        if (e.draw_index) std::cerr << " draw_index_zero_based=" << *e.draw_index;
        if (e.prior_draws) std::cerr << " prior_draws=" << *e.prior_draws;
        const std::string_view where = e.stage ? e.stage : stage;
        std::cerr << " stage=" << where;
        if (where == "fragment" || where == "vertex" || where == "compute")
            std::cerr << " shader_word_offset=" << e.offset;
        else if (where == "packet" || (std::string_view(stage) == "packet" && e.word_address))
            std::cerr << " packet_word_offset=" << e.offset;
        if (e.bytes) std::cerr << " range_bytes=" << e.bytes;
        std::cerr << '\n';
        return 1;
    }
}

static int compiled_replay(const SubmissionCapture& capture, std::span<const uint8_t> bytes,
                           const char* const paths[4], const char* const metal_paths[2], bool pixels) {
    try {
        return replay_compiled_draw(read_compiled_draw(bytes, paths), capture, metal_paths, pixels);
    } catch (const Error& e) {
        std::cerr << "reason=" << e.reason;
        identity(capture);
        std::cerr << " stage=" << (e.stage ? e.stage : "packet");
        if (!e.stage || std::string_view(e.stage) != "artifact")
            std::cerr << " packet_word_offset=" << e.offset;
        if (e.bytes) std::cerr << " range_bytes=" << e.bytes;
        std::cerr << '\n';
        return 1;
    }
}

int main(int argc, char** argv) try {
    const char* metal_pack_path = nullptr;
    const char* storage_proof_path = nullptr;
    const char* completion_dir = nullptr;
    while (argc >= 3) {
        const std::string_view option = argv[argc - 2];
        const char** path = nullptr;
        if (option == "--metal-pack") path = &metal_pack_path;
        if (option == "--storage-proof") path = &storage_proof_path;
        if (option == "--completion-dir") path = &completion_dir;
        if (!path) break;
        if (*path) throw Error{"duplicate_ordered_artifact_option", 0, 0, 0, "arguments"};
        *path = argv[argc - 1];
        argc -= 2;
    }
    const bool storage_only = argc == 7 && std::string_view(argv[3]) == "--validate-storage-proof";
    const bool prefix_mode = argc == 8 && std::string_view(argv[3]) == "--ordered-prefix";
    const bool ordered_plan = argc == 7 && std::string_view(argv[3]) == "--ordered-plan";
    if ((argc == 7 || prefix_mode) && std::string_view(argv[1]) == "--submission" &&
        (prefix_mode || ordered_plan || storage_only || std::string_view(argv[3]) == "--ordered-frame") &&
        std::string_view(argv[5]) == "--registration") {
        const auto bytes = read_capture(argv[2]);
        const auto capture = decode_submission(bytes);
        try {
            size_t prefix = 0;
            if (prefix_mode) {
                const std::string_view text = argv[7];
                const auto result = std::from_chars(text.data(), text.data() + text.size(), prefix);
                if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !prefix || prefix > 128)
                    throw Error{"invalid_ordered_prefix_count", 0, 0, 0, "arguments"};
            }
            return replay_ordered_frame(capture, bytes, argv[4], argv[6], ordered_plan, prefix, metal_pack_path,
                                        storage_proof_path, storage_only, completion_dir);
        } catch (const Error& e) {
            std::cerr << "reason=" << e.reason;
            identity(capture);
            std::cerr << " stage=" << (e.stage ? e.stage : "packet");
            if (!e.stage || std::string_view(e.stage) != "artifact")
                std::cerr << " packet_word_offset=" << e.offset;
            if (e.draw_index) std::cerr << " draw_index_zero_based=" << *e.draw_index;
            if (e.bytes) std::cerr << " range_bytes=" << e.bytes;
            std::cerr << '\n';
            return 1;
        }
    }
    if (metal_pack_path || storage_proof_path || completion_dir) throw Error{"invalid_ordered_metal_pack_arguments", 0, 0, 0, "arguments"};
    const bool pixels = argc == 12 && std::string_view(argv[9]) == "--metal-readback";
    if ((argc == 9 || (argc == 12 && (pixels || std::string_view(argv[9]) == "--metal-pipeline"))) && std::string_view(argv[1]) == "--submission" &&
        std::string_view(argv[3]) == "--first-draw" && std::string_view(argv[4]) == "--compiled-draw") {
        const char* paths[]{argv[5], argv[6], argv[7], argv[8]};
        const auto bytes = read_capture(argv[2]);
        const char* metal_paths[]{argc == 12 ? argv[10] : nullptr, argc == 12 ? argv[11] : nullptr};
        return compiled_replay(decode_submission(bytes), bytes, paths, argc == 12 ? metal_paths : nullptr, pixels);
    }
    bool verify = false, first_draw = false;
    if (argc < 3 || argc > 5 || std::string_view(argv[1]) != "--submission") {
        std::cerr << "reason=invalid_arguments stage=arguments expected=--submission,FILE,[--first-draw],[--verify]\n";
        return 1;
    }
    for (int i = 3; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--verify") verify = !verify;
        else if (option == "--first-draw") first_draw = !first_draw;
        else {
            std::cerr << "reason=invalid_arguments stage=arguments expected=--submission,FILE,[--first-draw],[--verify]\n";
            return 1;
        }
    }
    if ((argc == 4 && !verify && !first_draw) || (argc == 5 && !(verify && first_draw))) {
        std::cerr << "reason=invalid_arguments stage=arguments expected=--submission,FILE,[--first-draw],[--verify]\n";
        return 1;
    }
    return replay(decode_submission(read_capture(argv[2])), verify, first_draw);
} catch (const Error& e) {
    // Submission metadata is untrusted until the entire PS5S validates.
    std::cerr << "reason=" << e.reason << " stage=submission byte_offset=" << e.offset;
    if (e.bytes) std::cerr << " range_bytes=" << e.bytes;
    std::cerr << '\n';
    return 1;
}
