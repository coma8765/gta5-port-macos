#include "compute_dispatch.hpp"
#ifdef CHECK_COMPUTE_STAGE
#include "compute_stage.hpp"
#include <filesystem>
#endif
#include <fstream>
#include <iostream>

using namespace ps5::gpu;
using compute_dispatch::verify;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("compute dispatch mismatch");
}

static void reject(auto test, std::string_view reason) {
    try {
        test();
    } catch (const Error& e) {
        if (reason == e.reason) return;
        throw;
    } catch (const std::exception& e) {
        if (std::string_view(e.what()).contains(reason)) return;
        throw;
    }
    throw std::runtime_error("accepted " + std::string(reason));
}

static SubmissionCapture store(SubmissionCapture packet, std::vector<Word> code,
                               std::vector<Word> user, bool image = false) {
    packet.resources.resize(2);
    auto& bytes = packet.resources[1].bytes;
    const Word size = code.size() * 4;
    bytes.resize(size);
    std::memcpy(bytes.data(), code.data(), size);
    std::memcpy(packet.resources[0].bytes.data() + 68, &size, 4);
    packet.resources.push_back({0x50000, std::vector<uint8_t>(image ? 1024 : 128)});
    auto& w = packet.commands.words;
    w[39] = Word(user.size() << 1) | (image ? 0x800 : 0);
    w[46] = image ? 4 : 1;
    w[48] = 0xc0007600 | (Word(user.size()) << 16);
    w.erase(w.begin() + 50, w.begin() + 52);
    w.insert(w.begin() + 50, user.begin(), user.end());
    std::fill_n(w.begin() + 51 + user.size(), 3, 1);
    return packet;
}

int main(int argc, char** argv) try {
    check(argc == 2);
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(input), {});
    check(bytes.size() > compute_calls::Request::prefix);
    using Request = compute_calls::Request;
    const auto packet = decode_submission(std::span(bytes).subspan(Request::prefix));
    const auto linked = compute_dispatch::decode(bytes);
    bytes[bytes.size() - 5] ^= 1;
    reject([&]{ compute_dispatch::decode(bytes); }, "stale_compute_request");
    check(linked.packet == packet && linked.wave == 64 && linked.request.caller() == 0x2000 &&
          linked.request.users() == 2 && linked.request.plan.dispatch.offset == 52 &&
          linked.groups == std::array<Word,3>{3,4,5} &&
          linked.request.plan.dispatch.threads == std::array<Word,3>{8,4,1});
    check(linked.calls.size() == 1 && linked.calls[0].call.programCounter == 0 &&
          linked.calls[0].digest == compute_calls::identity(linked.request.programs.at(0x4000)) &&
          linked.linked.size() > linked.request.programs.at(0x2000).size());
    auto bad = packet;
    bad.resources.resize(2);
    reject([&]{ verify(bad, 1); }, "missing_target_allocation pc=0");
    bad = packet;
    bad.commands.words[34]++;
    reject([&]{ verify(bad, 2); }, "wrong_compute_program");
    bad = packet;
    bad.commands.words[45] = 0;
    reject([&]{ verify(bad, 2); }, "unsupported_scoped_compute_queue");
    bad.commands.words[45] = 1024;
    reject([&]{ verify(bad, 2); }, "unsupported_scoped_compute_queue");
    bad = packet;
    bad.commands.words[56] |= 0x8000;
    reject([&]{ verify(bad, 2); }, "unsupported_scoped_compute_queue");
    bad = packet;
    bad.commands.words[39] = 6;
    reject([&]{ verify(bad, 2); }, "unsupported_scoped_compute_queue");
    bad = packet;
    bad.resources[1].bytes.resize(12);
    reject([&]{ verify(bad, 2); }, "incomplete_compute_allocation");
    bad = packet;
    auto& header = bad.resources.front().bytes;
    header.resize(120);
    header[64] = 120;
    header[92] = 3;
    header[112] = 0x13;
    header[113] = 0x02; // registered RSRC2=0 contradicts the active user pair
    reject([&]{ verify(bad, 2); }, "conflicting_compute_register");
    bad = packet;
    bad.commands.words[53] = UINT32_MAX;
    reject([&]{ verify(bad, 2); }, "compute_grid_overflow");

    constexpr Word end = 0xbf810000, control = 0x1014fac;
    const auto buffer = store(packet, {0xe0702000, 0x80000000, end},
                              {0x50000, 4 << 16, 32, control});
    bad = store(packet, {0xbe8603aa, end}, {0x50000, 4 << 16, 32, control});
    reject([&]{ verify(bad, 1); }, "compute packet=54 unsupported_compute_instruction pc=0");
    const auto b = verify(buffer, 1);
    check(b.writes.size() == 1 && b.writes[0].range.address == 0x50000 &&
          b.writes[0].range.bytes == 128 && b.writes[0].stride == 4);
    bad = buffer;
    bad.commands.words[55] = 2;
    reject([&]{ verify(bad, 1); }, "compute packet=54 unproven_compute_write_grid pc=0");
    bad = buffer;
    bad.commands.words[50] = bad.resources.back().address = 0x20000;
    reject([&]{ verify(bad, 1); }, "aliased_compute_label");
    bad = buffer;
    bad.resources.back().bytes.pop_back();
    reject([&]{ verify(bad, 1); }, "missing_range");
    bad = store(packet, {0xe0702000, 0x80000000, 0xe0702000, 0x80010000, end},
                {0x50000, 4 << 16, 32, control, 0x50004, 4 << 16, 8, control});
    reject([&]{ verify(bad, 1); }, "conflicting_compute_views");
    const auto image = store(packet, {0x7e040280, 0x7e060280, 0xf0200f08, 0, end},
        {0x500, (56 << 20) | (3u << 30), 0x8000c001, 0x90000fac, 63, 0, 0, 0}, true);
    const auto v = verify(image, 1);
    check(v.writes.size() == 1 && v.writes[0].pc == 8 && v.writes[0].width == 8 &&
          v.writes[0].height == 4 && v.writes[0].stride == 256 && v.writes[0].range.bytes == 1024);
    bad = image;
    bad.commands.words[45]++;
    reject([&]{ verify(bad, 1); }, "compute_image_bounds");
#ifdef CHECK_COMPUTE_STAGE
    auto emit = [&](const auto& dispatch, const char* name) {
        const auto result = compute_dispatch::compile(dispatch);
        const auto words = result->spirv.Words();
        std::ofstream out(std::filesystem::path(argv[1]).parent_path() / name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(words.data()), words.size_bytes());
        out.close();
        check(bool(out));
    };
    emit(b, "buffer.spv");
    emit(v, "image.spv");
    emit(linked, "linked.spv");
#endif
} catch (const Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
