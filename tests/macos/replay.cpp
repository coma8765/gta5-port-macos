#include "Replay.hpp"

#include <fstream>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

using namespace ps5::gpu;
using ps5::ui::Replay;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("offline replay model mismatch");
}

int main() {
    char path[] = "synthetic-replay-XXXXXX";
    int fd = mkstemp(path);
    check(fd >= 0);
    close(fd);
    struct Cleanup {
        const char* path;
        ~Cleanup() { unlink(path); }
    } cleanup{path};
    auto write_file = [&](const std::vector<uint8_t>& bytes) {
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        file.close();
        check(bool(file));
    };

    CapturedDraw first{
        .submit_pc = 0x1040, .flip_pc = 0x1060,
        .commands_address = 0x1100, .shader_address = 0x1148, .texture_address = 0x100002000,
        .commands = {0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1, 0xc0012d00, 3, 2,
                     0xc0064900, 7, 0, 0, 0, 0, 0, 0},
        .shader = {0x7e0002ff, 0x3f800000, 0x020f0100, 0x01030000, 0x01030100, 0x01030001},
        .texture = {42}, .texture_version = 1,
        .sync = {{{SyncKind::submit, 7}, {SyncKind::complete, 7},
                  {SyncKind::flip, 7}, {SyncKind::discard, 7}}}
    };
    Capture input{17, {first, first}};
    auto& last = input.draws.back();
    last.commands[11] = 8;
    for (auto& event : last.sync) event.fence = 8;
    last.sync.back().kind = SyncKind::presented;
    last.texture[0] = 99;
    last.texture_version = 2;
    last.shader[1] = 0x3f000000;
    last.shader[2] = 0x030f0100;
    write_file(encode_capture(input));
    const auto model = Replay::load(path);
    check(model.capture == input && model.frames.size() == 2);
    check(model.frames[0].draw.texture[0] == 42 && model.frames[1].draw.texture[0] == 99);
    check(model.diagnostics(0).find("Discard") != std::string::npos);
    const auto text = model.diagnostics(1);
    for (auto field : {"Offline replay", "Frame 2 of 2", "Queue 17", "Fence 8", "0x1040", "0x1060",
                       "0x1100", "0x1148", "0x100002000", "v2", "Swap red and blue", "Gain 0.5",
                       "Recorded events", "Submit → Complete → Flip → Presented"})
        check(text.find(field) != std::string::npos);

    SubmissionCapture snapshot{Origin::live, 17, 9, first.submit_pc,
        {first.commands_address, {first.commands.begin(), first.commands.end()}},
        {first.shader_address + 12, {first.shader.begin() + 3, first.shader.end()}},
        {first.shader_address, {first.shader.begin(), first.shader.begin() + 3}},
        {{first.texture_address, {first.texture.begin(), first.texture.end()}}}};
    write_file(encode_submission(snapshot));
    const auto single = Replay::load(path);
    check(single.submission == snapshot && single.frames.size() == 1 &&
          single.frames.front().draw.texture == first.texture);
    const auto detail = single.diagnostics(0);
    for (auto field : {"Offline replay", "Submission 9", "Recorded source   live", "Queue 17",
                       "No recorded completion or presentation"})
        check(detail.find(field) != std::string::npos);
    snapshot.commands.words[7] = 0xc001ff00;
    write_file(encode_submission(snapshot));
    try {
        Replay::load(path);
        check(false);
    } catch (const Error& e) {
        check(e.operation == 0xc001ff00 && e.word_address == first.commands_address + 28);
    }

    last.shader[2] |= 1;
    write_file(encode_capture(input)); // Valid checksum, invalid final shader.
    try {
        Replay::load(path);
        check(false);
    } catch (const Error& e) {
        check(std::string_view(e.reason) == "unsupported_texture_slot" && e.offset == 2);
    }
    auto reject = [](const char* name, std::string_view reason) {
        try {
            Replay::load(name);
        } catch (const std::runtime_error& e) {
            check(e.what() == reason);
            return;
        }
        check(false);
    };
    write_file(std::vector<uint8_t>(max_capture_bytes + 1));
    reject(path, "capture_too_large");
    reject(".", "capture_not_regular");
}
