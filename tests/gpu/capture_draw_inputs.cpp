#include "gpu/capture_draw_inputs.hpp"
#include "observed_fixture.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;

void check(bool ok) {
    if (!ok) throw std::runtime_error("draw input capture failed");
}

SubmissionCapture stripped() {
    auto c = observed_fixture();
    check(std::erase_if(c.resources, [](const auto& r) {
        return r.address >= 0x12000 && r.address <= 0x16000;
    }) == 5);
    return c;
}

void change(SubmissionCapture& c, Address table, Word index, Word value, bool key = false) {
    auto it = std::ranges::find(c.resources, table, &Resource::address);
    check(it != c.resources.end());
    auto& bytes = it->bytes;
    for (std::size_t i = 0; i < bytes.size(); i += 8) {
        Word reg;
        std::memcpy(&reg, bytes.data()+i, sizeof(Word));
        if (reg != index) continue;
        std::memcpy(bytes.data()+i+(key ? 0 : 4), &value, sizeof(Word));
        return;
    }
    throw std::runtime_error("missing fixture register");
}

struct Source {
    SubmissionCapture original = observed_fixture();
    std::vector<Address> calls;

    Resource operator()(Address address, std::size_t size) {
        check(std::ranges::find(calls, address) == calls.end());
        calls.push_back(address);
        const auto& data = original.resources;
        const auto it = std::ranges::find(data, address, &Resource::address);
        check(it != data.end() && it->bytes.size() == size);
        return *it;
    }
};

void restore() {
    Source source;
    auto c = stripped();
    c.origin = Origin::live; // generated values exercise both metadata paths
    c.queue_id = 4;
    c.sequence = 7;
    const auto saved = c;
    const auto restored = capture_draw_inputs(c, source);
    check(source.calls.size() == 5 && c == saved);
    check(restored.origin == c.origin && restored.queue_id == 4 && restored.sequence == 7 &&
          restored.submit_pc == c.submit_pc && restored.commands == c.commands &&
          restored.vertex == c.vertex && restored.fragment == c.fragment);
    check(restored.resources.size() == source.original.resources.size());
    for (auto& resource : source.original.resources)
        check(std::ranges::find(restored.resources, resource) != restored.resources.end());
    const auto roundtrip = decode_submission(encode_submission(restored));
    check(roundtrip == restored);
    for (auto& range : draw_requirements(roundtrip).ranges) check(range.captured);
    check(capture_draw_inputs(roundtrip, source) == restored && source.calls.size() == 5);

    std::vector<Snapshot> memory;
    for (const auto& r : restored.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({restored.commands.words, memory},
                                                      restored.commands.address);
    for (auto& event : frame.events) {
        auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw || draw->kind != CommandKind::draw) continue;
        PrimitiveViews views(*draw, memory);
        check(views.checked_vertices().records == draw->count);
        check(views.viewport() == std::array<float,2>{320,180});
        check(views.dimensions() == std::array<int32_t,2>{320,180});
        if (draw->count == 6) {
            check(parameter_buffer(*draw).load<2>(0, memory) == std::array<Word,2>{0x3e000000,0x3f800000});
            check(phase_buffer(*draw).load<1>(0x570, memory)[0] == 0);
        }
    }
}

void partial() {
    auto c = stripped();
    change(c, 0x31000, 0x80, 0x81, true);
    c.resources.push_back({0x1556c, std::vector<uint8_t>(12)});
    Source source;
    const auto result = capture_draw_inputs(c, source);
    check(result.commands == c.commands && source.calls.size() == 4);
    check(std::ranges::find(source.calls, 0x15570) == source.calls.end());
    const auto plan = draw_requirements(result);
    check(plan.draws[0].missing_window_offset && !plan.draws[1].missing_window_offset);
}

void reject(std::string_view expected, unsigned count, auto setup, auto corrupt) {
    auto c = stripped();
    setup(c);
    const auto original = c;
    Source source;
    try {
        capture_draw_inputs(c, [&](Address a, std::size_t size) {
            std::optional<Resource> result = source(a, size);
            if (source.calls.size() == count) corrupt(result);
            return result;
        });
    } catch (const Error& e) {
        if (e.reason != expected) throw;
        check(c == original && source.calls.size() == count);
        return;
    }
    throw std::runtime_error("invalid capture accepted");
}
}

int main() try {
    restore();
    partial();
    auto unchanged = [](auto&){};
    reject("missing_draw_input", 5, unchanged, [](auto& r){ r.reset(); });
    reject("provider_failure", 4, unchanged, [](auto&){ throw Error{"provider_failure", 0}; });
    reject("wrong_draw_input", 2, unchanged, [](auto& r){ r->address += 4; });
    reject("wrong_draw_input", 3, unchanged, [](auto& r){ r->bytes.pop_back(); });
    reject("wrong_draw_input", 1, unchanged, [](auto& r){ r->bytes.push_back(0); });
    reject("overlapping_draw_inputs", 0, [](auto& c){
        change(c, 0x30000, 0x1c, 0x15570); // 8-byte pair overlaps 4-byte phase
    }, unchanged);
    reject("overlapping_draw_inputs", 0, [](auto& c){
        change(c, 0x30000, 0x1c, 0x15570);
        c.resources.push_back({0x15570, std::vector<uint8_t>(8)});
    }, unchanged);
    reject("overlapping_submission_buffers", 0, [](auto& c){
        c.resources.push_back({0x12004, {0,0,0,0}});
    }, unchanged);
    reject("overlapping_submission_buffers", 0, [](auto& c){
        change(c, 0x30000, 0x96, 4);
        change(c, 0x30000, 0x97, Word(c.commands.address >> 32));
    }, unchanged);
    reject("invalid_submission_resource_count", 0, [](auto& c){
        while (c.resources.size() <= max_submission_resources - 5)
            c.resources.push_back({0x800000 + c.resources.size(), {0}});
    }, unchanged);
    reject("submission_too_large", 0, [](auto& c){
        c.resources.push_back({0x800000, {0}});
        c.resources.back().bytes.resize(1 + max_submission_bytes - encode_submission(c).size());
        check(encode_submission(c).size() == max_submission_bytes);
    }, unchanged);
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
