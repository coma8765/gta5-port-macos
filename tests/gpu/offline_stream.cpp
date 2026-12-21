#include "capture_stream.hpp"
#include <array>
#include "observed_fixture.hpp"

using namespace ps5::gpu;

// Supply an actual RELEASE_MEM timestamp, then require the written label in a
// different queue. No first-frame data is assumed.
int main(int argc, char** argv) try {
    if (argc == 3 && std::string_view(argv[2]) == "display") {
        stream::Writer writer(argv[1]);
        const OfflineDisplay display{1, 320, 180, {0x200300000, 0x200400000}};
        writer.submit(observed_fixture(), {}, {}, &display);
        writer.retire();
        writer.finish();
        return 0;
    }
    if (argc != 2) return 2;
    stream::Writer writer(argv[1]);
    SubmissionCapture release{Origin::generated, 33, 4, 0x100001040};
    release.commands = {0x4000, {0xc0064900, 0x528, 0x60000000, 0x2000, 1, 0, 0, 0}};
    std::array<Resource, 1> label{{{0x100002000, std::vector<uint8_t>(8)}}};
    writer.submit(release, label);
    writer.clock(0x803cf014803c28dc);
    writer.retire();
    writer.suspend(1, 1);
    release.queue_id = 1;
    release.sequence = 2;
    release.commands.words[2] = 0x40000000;
    writer.submit(release); // prior label is the sole observation of this address
    writer.retire();
    release.sequence = 3;
    release.commands.words[0] = 0xc006fe00;
    writer.submit(release); // captured but not retired
    writer.finish();
    return 0;
} catch (const Error&) { return 1; }
