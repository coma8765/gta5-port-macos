#include "gpu/shader/indexed_program.hpp"
#include <algorithm>
#include <array>
#include <stdexcept>
#include <string_view>
#include <utility>

using namespace ps5::gpu;
namespace {
using Stage = IndexedProgramStage;
constexpr Address code = 0x520000100000ull;
constexpr Word flags = 0x12340000u;
constexpr Word high = flags | Word(code >> 40);

void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed program assertion");
}

void reject(auto run, std::string_view reason = "invalid_indexed_program") {
    try { run(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("accepted invalid indexed program");
}

void put(Resource& r, size_t at, Address value, size_t bytes = 4) {
    for (size_t i = 0; i < bytes; ++i) r.bytes.at(at+i) = uint8_t(value >> (8*i));
}

void add(std::vector<Resource>& resources, Stage stage, Word reg, Address start, Word offset,
         Word header_bytes, Word code_bytes) {
    const auto base = start + 0x2000;
    auto& h = resources.emplace_back(Resource{start, std::vector<uint8_t>(header_bytes)});
    put(h, 0, 0x34333231);
    put(h, 4, 0x18);
    put(h, 8, start + 128, 8);
    put(h, 16, base, 8);
    put(h, 32, start + 96, 8);
    put(h, 64, header_bytes);
    put(h, 68, code_bytes);
    h.bytes[90] = uint8_t(stage);
    h.bytes[92] = 2;
    put(h, 96, reg);
    put(h, 100, Word((base + offset) >> 8));
    put(h, 104, reg+1);
    put(h, 108, high);
    put(h, 128, start + 192, 8);
    put(h, 172, 2, 2);
    auto& c = resources.emplace_back(Resource{base, std::vector<uint8_t>(code_bytes)});
    c.bytes.at(offset) = uint8_t(reg);
}

void malformed() {
    std::vector<Resource> resources;
    add(resources, Stage::primitive, 0xc8, code - 0x2000, 256, 400, 516);
    constexpr auto low = Word((code + 256) >> 8);
    auto resolve = [&](const auto& r) { return bind_indexed_program(r, Stage::primitive, low, high); };
    const auto result = resolve(resources);
    check(result.entry == code + 256 && result.header_address == code - 0x2000 &&
          result.code_address == code && result.code.size() == 516 && result.instructions().size() == 260 &&
          result.header.data() == resources[0].bytes.data() && result.code.data() == resources[1].bytes.data());
    reject([&] { (void)bind_indexed_program(resources, Stage::primitive, low, high ^ flags); });
    reject([&] { (void)bind_indexed_program(resources, Stage::pixel, low, high); });
    auto invalid = [&](auto change) {
        auto r = resources;
        change(r);
        reject([&] { (void)resolve(r); });
    };
    invalid([](auto& r) { r.pop_back(); });
    invalid([](auto& r) { r[1].bytes.pop_back(); });
    invalid([](auto& r) { r[1].bytes.push_back(0); });
    invalid([](auto& r) { r.push_back(r[1]); });
    invalid([](auto& r) { r.push_back({code+16, {1,2}}); });
    invalid([](auto& r) { r.push_back({r[0].address-1, {1,2}}); });
    invalid([](auto& r) { put(r[0], 64, 399); });
    invalid([](auto& r) { put(r[0], 32, r[0].address + 392, 8); });
    invalid([](auto& r) { put(r[0], 128, r[0].address + 100, 8); });
    invalid([](auto& r) { put(r[0], 128, r[0].address + 193, 8); });
    invalid([](auto& r) { put(r[0], 104, 0xca); });
    invalid([](auto& r) { r[0].bytes[92] = 3; put(r[0],112,0xc9); });
    invalid([](auto& r) {
        r[0].bytes[92] = 4;
        std::copy_n(r[0].bytes.begin()+96, 16, r[0].bytes.begin()+112);
    });
    invalid([](auto& r) {
        auto second = r.front();
        second.address += 0x1000;
        for (auto [at,offset] : {std::pair{8,128}, {32,96}, {128,192}})
            put(second, at, second.address + offset, 8);
        r.push_back(std::move(second));
    });
    // Scoped programs also allow a missing optional user-data section.
    put(resources.front(), 8, 0, 8);
    check(resolve(resources).instructions().front() == 0xc8);
}

void queue_steps() {
    std::vector<Resource> resources;
    add(resources, Stage::primitive, 0xc8, code - 0x2000, 0, 376, 704);
    add(resources, Stage::pixel, 8, code + 0x2000, 0, 384, 448);
    add(resources, Stage::compute, 0x20c, code + 0x6000, 0, 320, 336);
    const std::array words{
        0xc0027600u, 0xc8u, Word(code >> 8), high,
        0xc0027600u, 8u, Word((code+0x4000) >> 8), high,
        0xc0002f00u,1u,0xc0012600u,0x200000u,0u,0xc0001300u,6u,0xc0017a00u,0x20000243u,0x400u,
        0xc0033500u,6u,0u,6u,0u,
        0xc0027600u,0x20cu,Word((code+0x8000) >> 8),high,
        0xc0031500u,2u,2u,1u,0x41u,
        0xc0027600u,8u,0u,0u};
    CommandReducer reducer;
    const auto queue = reducer.reduce_indexed({words, {}}, 0x100000);
    check(queue.steps.size() == 2);
    const auto& draw = std::get<IndexedDrawStep>(queue.steps.at(0));
    const auto& grid = std::get<GridStep>(queue.steps.at(1));
    check(bind_indexed_program(resources, draw, Stage::primitive).entry == code);
    check(bind_indexed_program(resources, draw, Stage::pixel).entry == code + 0x4000);
    check(bind_indexed_program(resources, grid).entry == code + 0x8000);
    reject([&] { (void)bind_indexed_program(resources, draw, Stage::compute); }, "invalid_indexed_program_stage");
    // A fused primitive carries two entry points in one allocation.
    auto& h = resources.front();
    h.bytes[92] = 4;
    const Word gs = Word((code+256)>>8);
    put(h,112,0x88); put(h,116,gs); put(h,120,0x89); put(h,124,high);
    reject([&] { (void)bind_indexed_program(resources,draw,Stage::primitive); }, "invalid_fused_program_pair");
    auto paired = [&](Word low, Word hi) {
        std::vector<Word> commands{0xc0027600u,0x88u,low,hi};
        commands.insert(commands.end(),words.begin(),words.end());
        const auto q = CommandReducer{}.reduce_indexed({commands,{}},0x100000);
        return bind_indexed_program(resources,std::get<IndexedDrawStep>(q.steps[0]),Stage::primitive);
    };
    check(paired(gs,high).entry == code);
    reject([&] { (void)paired(gs+1,high); }, "invalid_fused_program_pair");
    reject([&] { (void)paired(gs,high ^ flags); }, "invalid_fused_program_pair");
    // Nonlocal geometry entries are independent stage state.
    put(h,116,gs+16);
    check(bind_indexed_program(resources,draw,Stage::primitive).entry == code);
    put(h,116,gs);
    // An earlier empty resource must never shadow the validated span.
    const auto address = h.address;
    resources.insert(resources.begin(),Resource{address,{}});
    check(paired(gs,high).entry == code);
    reject([&] { (void)paired(gs+1,high); }, "invalid_fused_program_pair");
    auto missing = grid;
    missing.registers = draw.registers;
    reject([&] { (void)bind_indexed_program(resources, missing); }, "missing_indexed_program_register");
}
}

int main() {
    malformed();
    queue_steps();
}
