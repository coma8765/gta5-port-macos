#include "../../experiments/live/scoped_indexed_compiler.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <sys/wait.h>
#include <thread>

using namespace ps5::runtime::live_profile;
namespace fs = std::filesystem;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("indexed compiler assertion at line " + std::to_string(line));
}

ps5::gpu::IndexedManifestHash digest(std::string_view bytes) {
    ps5::gpu::IndexedManifestHash hash;
    CC_SHA256(bytes.data(), bytes.size(), hash.data());
    return hash;
}
}

int main(int argc, char** argv) {
    check(argc == 3);
    IndexedCompilerTools tools{argv[1], argv[2], "/fixture/ok", "/fixture/val", "/fixture/translate"};
    const ps5::gpu::SubmissionCapture capture{ps5::gpu::Origin::live, 1, 7, 0x100,
        {0x1000, {0xc0002f00, 1, 0xc0033500, 3, 0, 3, 0, 0xc0042700, 3, 0x2000, 0, 3, 0}},
        {}, {}, {{0x2000, {0, 0, 1, 0, 2, 0}}}};
    const size_t draws[]{2, 7};
    auto reject = [&](const char* mode, std::string_view reason, std::stop_token stop = {}) {
        tools.first_draw = fs::path("/fixture") / mode;
        try {
            IndexedCompilerJob job(tools, capture, draws, stop);
        } catch (const std::runtime_error& e) {
            check(e.what() == reason);
            return;
        }
        throw std::logic_error(std::string("accepted compiler result: ") + mode);
    };
    fs::path pack;
    {
        IndexedCompilerJob job(tools, capture, draws);
        pack = job.root();
        // The fixture substitutes the manifests and leaves a forged sidecar.
        // Only the original pins received on the compiler pipe should survive.
        check(fs::is_regular_file(pack / "receipt") && fs::is_regular_file(pack / "pair1/manifest.json"));
        check(job.pins().size() == 2 && job.pins()[0] == digest("first\n") && job.pins()[1] == digest("second\n"));
        const ps5::gpu::IndexedPairRequest request{1, draws[1],
            {.address = 0x2000, .bytes = 6, .count = 3, .width = 2}};
        try {
            ps5::gpu::import_indexed_pair(capture, request, pack, job.pins()[1]);
            check(false);
        } catch (const ps5::gpu::Error& e) {
            check(std::string_view(e.reason) == "indexed_pair_manifest_mismatch");
        }

        // A full reply and EOF must not publish pins while the job is still running.
        const auto marker = pack.parent_path() / "waiting";
        tools.spirv_val = marker;
        std::stop_source stop;
        std::jthread cancel([&] {
            for (int i = 0; i < 500 && !fs::exists(marker); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            stop.request_stop();
        });
        reject("wait", "cancelled", stop.get_token());
        pid_t child{};
        fs::path workspace;
        check(bool(std::ifstream(marker) >> child >> workspace));
        check(child > 0 && ::waitpid(child, nullptr, WNOHANG) == -1 && errno == ECHILD);
        check(!fs::exists(workspace));
        tools.spirv_val = "/fixture/val";
    }
    check(!fs::exists(pack.parent_path()));
    {
        // Exercise the separate link file and digest sent to the exporter.
        // Packet and physical range checks belong to the first_draw tests.
        tools.first_draw = "/fixture/linked";
        const uint32_t link[]{0xc00c3f00,1,0,0,0,0,0,0,0x3000,0,6,0,0,0};
        IndexedCompilerJob job(tools,capture,draws,{},link);
        check(job.pins().size() == 2);
    }
    for (auto mode : {"stale", "version", "count"})
        reject(mode, "indexed_compiler_capture_mismatch");
    for (auto mode : {"ordinal", "offset"})
        reject(mode, "indexed_compiler_draw_mismatch");
    for (auto mode : {"truncated", "extra", "missing"})
        reject(mode, "invalid_indexed_receipt");
    reject("failed", "indexed_compiler_failed");
    reject("unpublished", "indexed_compiler_missing_pack");
    std::stop_source cancel;
    cancel.request_stop();
    reject("ok", "cancelled", cancel.get_token());
}
