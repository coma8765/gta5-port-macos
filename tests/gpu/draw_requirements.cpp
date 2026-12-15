#include "gpu/draw_requirements.hpp"
#include "alpha_submission.hpp"
#include "procedural_submission.hpp"
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;

void check(bool pass) {
    if (!pass) throw std::runtime_error("incorrect draw requirement");
}

Resource& at(SubmissionCapture& c, Address address) {
    auto it = std::ranges::find(c.resources, address, &Resource::address);
    if (it == c.resources.end()) throw std::runtime_error("fixture resource absent");
    return *it;
}

void change(SubmissionCapture& c, Address table, Word reg, Word value, bool key = false) {
    auto& bytes = at(c, table).bytes;
    for (std::size_t i = 0; i < bytes.size(); i += 8) {
        Word index;
        std::memcpy(&index, bytes.data()+i, 4);
        if (index != reg) continue;
        std::memcpy(bytes.data()+i+(key ? 0 : 4), &value, 4);
        return;
    }
    throw std::runtime_error("fixture register absent");
}

void reject(const char* reason, auto modify) {
    auto c = observed_fixture();
    modify(c);
    try {
        draw_requirements(c);
    } catch (const Error& e) {
        if (std::string_view(e.reason) != reason) throw;
        return;
    }
    throw std::runtime_error("invalid input accepted");
}

void alpha_inputs() {
    auto c = observed_fixture();
    set_alpha_submission(c);
    const auto plan = draw_requirements(c);
    check(plan.draws.size() == 3 && plan.ranges.size() == 3);
    for (const auto& draw : plan.draws)
        check(!draw.parameters && !draw.phase);
    // Another draw using the same interpolator route rebinds the original
    // modulation program and both scalar descriptors.
    Resource code = at(c, 0x300040000);
    code.address = 0x300080000;
    std::memcpy(code.bytes.data(), batch_shaders::modulation, sizeof(batch_shaders::modulation));
    Resource header = at(c, 0x300050000);
    header.address = 0x300090000;
    auto pointer = [&](size_t pos, Address value) {
        std::memcpy(header.bytes.data()+pos, &value, sizeof(value));
    };
    pointer(8, header.address + 96);
    pointer(16, code.address);
    pointer(32, header.address + 152);
    const Word lo = Word(code.address >> 8);
    std::memcpy(header.bytes.data()+156, &lo, 4);
    c.resources.push_back(header);
    c.resources.push_back(code);
    auto& commands = c.commands.words;
    commands.insert(commands.end(), {
        0xc0027600, 8, lo, 0, 0xc0087600, 0x18,
        0x15000,0x100000,91,0x4dfac, 0x16000,0x100000,1,0x4dfac,
        0xc0039f00, 0x31000, 0, 0x80000000, Word(at(c, 0x31000).bytes.size()/8),
        0xc0012d00, 12, 2});
    const auto changed = draw_requirements(c);
    check(changed.draws.size() == 4 && changed.ranges.size() == 5);
    check(!changed.draws[0].phase && changed.draws[3].parameters && changed.draws[3].phase);
}

void procedural_inputs() {
    auto c = observed_fixture();
    set_procedural_submission(c);
    const auto plan = draw_requirements(decode_submission(encode_submission(c)));
    check(plan.draws.size() == 3 && plan.ranges.size() == 5);
    const auto& first = plan.draws.front();
    const auto& pair = plan.ranges.at(first.parameters.value());
    const auto& phase = plan.ranges.at(first.phase.value());
    check(pair.address == 0x16000 && pair.size == 8 && pair.captured);
    check(phase.address == 0x15570 && phase.size == 4 && phase.captured);
    check(!first.filter_step && !plan.draws[1].parameters && !plan.draws[2].phase);

    change(c, 0x30000, 0x1c, 0x20000);
    change(c, 0x30000, 0x18, 0x21000);
    const auto missing = draw_requirements(c);
    const auto& moved_pair = missing.ranges.at(missing.draws[0].parameters.value());
    const auto& moved_phase = missing.ranges.at(missing.draws[0].phase.value());
    check(moved_pair.address == 0x20000 && !moved_pair.captured);
    check(moved_phase.address == 0x21570 && !moved_phase.captured);
    reject("buffer_bounds", [](auto& bad) {
        set_procedural_submission(bad);
        change(bad, 0x30000, 0x1a, 90);
    });
    reject("unsupported_buffer_control", [](auto& bad) {
        set_procedural_submission(bad);
        change(bad, 0x30000, 0x1f, 0);
    });
    reject("unsupported_input_control", [](auto& bad) {
        set_procedural_submission(bad);
        change(bad, 0x31000, 0x1b6, 2);
        change(bad, 0x31000, 0x191, 0);
    });
}

void shared() {
    auto c = observed_fixture();
    const auto original = c;
    const auto plan = draw_requirements(c);
    check(c == original && plan.draws.size() == 3 && plan.ranges.size() == 5);
    const auto& first = plan.draws[0];
    auto expect = [&](std::size_t index, Address address, std::size_t size) {
        const auto& range = plan.ranges.at(index);
        check(range.address == address && range.size == size && range.captured);
    };
    expect(first.selectors, 0x12000, 8);
    expect(first.viewport, 0x13000, 8);
    expect(first.dimensions, 0x14000, 8);
    expect(first.parameters.value(), 0x16000, 8);
    expect(first.phase.value(), 0x15570, 4);
    for (auto& draw : plan.draws) {
        check(!draw.missing_window_offset && draw.selectors == first.selectors &&
              draw.viewport == first.viewport && draw.dimensions == first.dimensions);
        check(c.commands.words.at(draw.offset) == 0xc0012d00);
        if (draw.offset != first.offset) check(!draw.parameters && !draw.phase);
    }

    // The producer omitted all five ranges and the first two window writes.
    std::erase_if(c.resources, [](const Resource& r){ return r.address >= 0x12000 && r.address <= 0x16000; });
    change(c, 0x31000, 0x80, 0x81, true);
    change(c, 0x34000, 0x80, 0x81, true);
    change(c, 0x34000, 0x94, 0x80000000);
    auto missing = draw_requirements(decode_submission(encode_submission(c)));
    check(missing.ranges.size() == 5 && missing.draws[0].missing_window_offset &&
          !missing.draws[1].missing_window_offset && !missing.draws[2].missing_window_offset);
    for (auto& r : missing.ranges) check(!r.captured);
}

void unrelated_dispatch() {
    auto c = observed_fixture();
    std::erase_if(c.resources, [](const Resource& r){ return r.address == 0x12000; });
    auto& words = c.commands.words;
    // No valid compute descriptor or shader is required for the diagnostic.
    // A subsequent graphics update must still produce its own distinct read.
    words.insert(words.end(), {
        0xc0017600, 0x243, 0, 0xc0031500, 1, 1, 1, 0x41,
        0xc0027600, 0x96, 0x17000, 0, 0xc0012d00, 12, 2});
    auto plan = draw_requirements(c);
    check(plan.draws.size() == 4 && plan.ranges.size() == 6);
    const auto& original = plan.ranges.at(plan.draws[0].selectors);
    const auto& changed = plan.ranges.at(plan.draws[3].selectors);
    check(!original.captured && original.address == 0x12000);
    check(!changed.captured && changed.address == 0x17000);
    check(plan.draws[2].viewport == plan.draws[3].viewport && !plan.draws[3].phase);
}

void intervals() {
    auto c = observed_fixture();
    // Equal starts with different widths remain separate. Only one active
    // phase dword is captured. Adjacent snapshots cannot satisfy a wider load.
    change(c, 0x30000, 0x1c, 0x15570);
    c.resources.push_back({0x15574, std::vector<uint8_t>(4)});
    change(c, 0x33000, 0x8c, 0x13008);
    change(c, 0x36000, 0x96, 0xfffffff8);
    change(c, 0x36000, 0x97, 0xffff);
    const auto plan = draw_requirements(c);
    const auto& first = plan.draws[0];
    const auto& params = plan.ranges.at(first.parameters.value());
    const auto& phase = plan.ranges.at(first.phase.value());
    check(plan.ranges.size() == 7 && params.address == phase.address);
    check(params.size == 8 && !params.captured && phase.size == 4 && phase.captured);
    check(plan.ranges.at(plan.draws[1].viewport).address == 0x13008);
    check(plan.draws[2].viewport == first.viewport);
    check(plan.ranges.at(plan.draws[2].selectors).address == (Address{1} << 48) - 8);
}
}

int main() try {
    alpha_inputs();
    procedural_inputs();
    shared();
    intervals();
    unrelated_dispatch();
    reject("buffer_overflow", [](auto& c){
        change(c, 0x36000, 0x96, 0xfffffffc);
        change(c, 0x36000, 0x97, 0xffff);
    });
    reject("invalid_primitive_pointer", [](auto& c){ change(c, 0x30000, 0x96, 0); });
    reject("missing_register", [](auto& c){ change(c, 0x30000, 0x8d, 0x88, true); });
    reject("unsupported_buffer_control", [](auto& c){ change(c, 0x30000, 0x1f, 0); });
    reject("buffer_bounds", [](auto& c){ change(c, 0x30000, 0x1a, 90); });
    reject("unsupported_input_control", [](auto& c){ change(c, 0x37000, 0x192, 2); });
    reject("missing_mask_end", [](auto& c){ at(c, 0x300060000).bytes.at(42*4) = 1; });
    reject("missing_primitive_header", [](auto& c){ at(c, 0x300030000).bytes[90] = 1; });
    reject("draw_audit_limit", [](auto& c){
        for (int i = 0; i < 62; ++i)
            c.commands.words.insert(c.commands.words.end(), {0xc0012d00, 12, 2});
    });
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
