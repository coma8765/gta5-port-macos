#include "observed_batch.hpp"

#include <fstream>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

static SubmissionCapture read_capture(const char* path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw Error{"submission_unavailable", 0};
    std::vector<uint8_t> bytes(max_submission_bytes + 1);
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (file.bad() || !file.eof()) throw Error{"submission_read_failed_or_oversize", 0};
    bytes.resize(file.gcount());
    return decode_submission(bytes);
}

static void identity(const SubmissionCapture& capture) {
    std::cerr << " origin=" << (capture.origin == Origin::generated ? "generated" : "live")
              << " queue=" << capture.queue_id << " sequence=" << capture.sequence;
}

// These renderer input checks store a draw ordinal in Error::offset.
// Never interpret arbitrary renderer errors (e.g. allocation indices) as draws.
static bool draw_input_error(std::string_view reason) {
    return reason == "invalid_primitive_vertex" || reason == "invalid_primitive_divisor" ||
           reason == "invalid_batch_uv" || reason == "invalid_modulation_uv" ||
           reason == "invalid_modulation_parameters";
}

static int replay(const SubmissionCapture& capture, bool verify) {
    // Renderer validation can use draw ordinals or other local indices.
    // Only report packet offsets from the adapter and shader PCs from decoders.
    const char* stage = "packet";
    try {
        const ObservedBatch batch(capture);
        stage = "renderer";
        BatchRenderer renderer;
        auto render = [&](const ObservedBatch& input, std::vector<uint8_t>& pixels) {
            stage = "renderer";
            int rc;
            try {
                rc = input.run(renderer, pixels);
            } catch (Error& e) {
                if (!e.stage && !e.draw_index && e.offset < input.draw_count() && draw_input_error(e.reason)) {
                    e.draw_index = e.offset;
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
        if (int rc = render(batch, rgba)) return rc;
        if (verify) {
            // Rebuild the command graph, including its initial clears and
            // surface history. Only the Metal renderer stays warm.
            stage = "packet";
            const ObservedBatch again(capture);
            std::vector<uint8_t> repeated;
            if (int rc = render(again, repeated)) return rc;
            if (repeated != rgba) throw Error{"replay_mismatch", 0, 0, 0, "verification"};
        }

        // No pixels reach stdout before every requested pass has succeeded.
        std::cout.write(reinterpret_cast<const char*>(rgba.data()), rgba.size());
        if (!std::cout.flush()) throw Error{"output_failed", 0, 0, 0, "output"};
        std::cerr << "offscreen draws=" << batch.draw_count() << " images=" << batch.image_count()
                  << " bytes=" << rgba.size() << " presented=false";
        identity(capture);
        std::cerr << (verify ? " passes=2 verified=true\n" : " passes=1 verified=false\n");
        return 0;
    } catch (const Error& e) {
        std::cerr << "reason=" << e.reason;
        identity(capture);
        if (e.draw_index) std::cerr << " draw_index_zero_based=" << *e.draw_index;
        const std::string_view where = e.stage ? e.stage : stage;
        std::cerr << " stage=" << where;
        if (where == "fragment" || where == "vertex" || where == "compute")
            std::cerr << " shader_word_offset=" << e.offset;
        else if (where == "packet" || std::string_view(stage) == "packet")
            std::cerr << " packet_word_offset=" << e.offset;
        if (e.bytes) std::cerr << " range_bytes=" << e.bytes;
        std::cerr << '\n';
        return 1;
    }
}

int main(int argc, char** argv) try {
    const bool verify = argc == 4 && std::string_view(argv[3]) == "--verify";
    if ((argc != 3 && !verify) || std::string_view(argv[1]) != "--submission") {
        std::cerr << "reason=invalid_arguments stage=arguments expected=--submission,FILE,[--verify]\n";
        return 1;
    }
    return replay(read_capture(argv[2]), verify);
} catch (const Error& e) {
    // Submission metadata is untrusted until the entire PS5S validates.
    std::cerr << "reason=" << e.reason << " stage=submission byte_offset=" << e.offset;
    if (e.bytes) std::cerr << " range_bytes=" << e.bytes;
    std::cerr << '\n';
    return 1;
}
