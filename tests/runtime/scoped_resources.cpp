#include "scoped_stream.hpp"
#include "queue_completion.hpp"
#include <fstream>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool value, int line = __builtin_LINE()) {
    if (!value) throw std::runtime_error("capture assertion at " + std::to_string(line));
}
}

#include "scoped_inventory_journal_test.hpp"
#include "scoped_fetch_test.hpp"
#include "scoped_empty_fetch_test.hpp"
#include "scoped_inventory_test.hpp"

int main() try {
    constexpr uint32_t slot = 0x100000, base = 0x40000000, code = base + 4096;
    constexpr uint32_t label = base + 64, indices = base + 128, table = base + 192;
    constexpr uint32_t vdesc = base + 256, vertices = base + 512, texture = base + 65536;
    constexpr uint32_t target = base + 131072, large = base + 262144, header = slot + 128;
    auto engine = cpu::unicorn();
    engine->map(slot, 0x4000, 6);
    auto write = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    write(slot, uint64_t(base));
    check(!mappings.map(*engine, {.rdi=slot, .rsi=8<<20, .rdx=0x32, .rcx=0x10}, all, all));
    write(label, uint64_t(77));
    write(indices, uint64_t(99));
    write(table, std::array<uint32_t, 8>{8, code >> 8, 9, 0, 0x94, vdesc, 0x95, 0});
    write(vdesc, std::array<uint32_t, 8>{vertices, 32<<16, 4, 0x4dfac,
                                        vertices+16, 32<<16, 4, 0x38fac});
    write(vertices, uint32_t(87));
    write(texture, uint32_t(61));
    write(target, uint32_t(62));
    write(large, uint32_t(63));
    // Invented pixel metadata with one relocated SH program pair.
    std::array<uint32_t, 28> blob{};
    blob[0] = 0x34333231;
    blob[1] = 0x18;
    blob[8] = 96-32;
    blob[16] = sizeof(blob);
    blob[17] = 16;
    blob[22] = 1u << 16;
    blob[23] = 2;
    blob[24] = 8;
    blob[26] = 9;
    write(header, blob);
    write(code, uint32_t(0xbf810000));
    services::ScopedShader shaders;
    indexed_inventory_test(*engine,mappings,shaders,base);
    {
        namespace fs = std::filesystem;
        char dir[] = "agc-stream-XXXXXX";
        check(mkdtemp(dir));
        const auto path = fs::path(dir) / "events";
        ScopedCapture stream(path.c_str());
        gpu::SubmissionCapture raw{gpu::Origin::live, 1, 1, slot, {base, {0x80000000}}};
        write(base, uint32_t{0x80000000});
        stream.stage(*engine, slot, mappings, shaders, raw, nullptr);
        stream.clock(123);
        check(!fs::exists(path / "1"));
        stream.publish();
        stream.retire();
        check(fs::exists(path / "1" / "frame.ps5s"));
        raw.sequence = 2;
        write(base, uint32_t{0xffff1000});
        try {
            stream.stage(*engine, slot, mappings, shaders, raw, nullptr);
            check(false);
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "stale_agc_commands");
        }
        stream.finish();
        std::ifstream file(path / gpu::stream::index_name);
        const std::string index{std::istreambuf_iterator<char>(file), {}};
        check(index.find("clock 123\nretire 1\nend 1 ") != std::string::npos &&
              !fs::exists(path / "2"));
        check(!fs::exists(path / gpu::stream::rejection_name));
        // Same GPU error before publication and during post-commit readback.
        write(base, raw.commands.words.front());
        for (bool committed : {false, true}) {
            const auto root = fs::path(dir) / (committed ? "readback" : "rejected");
            std::optional<ScopedCapture> attempt(std::in_place, root.c_str());
            attempt->stage(*engine, slot, mappings, shaders, raw, nullptr);
            try {
                observe_submission(attempt, "execute", nullptr, [&] {
                    QueueCompletion queue(1);
                    auto ticket = queue.reserve(0);
                    auto fail = [] { throw gpu::Error{"unsupported_operation", 0, 0, 0, "packet"}; };
                    queue.publish(ticket, [&] { if (!committed) fail(); });
                    attempt->committed();
                    fail(); // readback after a successful publication
                });
                check(false);
            } catch (const gpu::Error& e) {
                check(std::string_view(e.reason) == "unsupported_operation");
            }
            attempt->finish();
            check(fs::exists(root / gpu::stream::rejection_name) == !committed);
            check(!fs::exists(root / "1"));
        }
        // An exact one-event allowance must not reset on retirement.
        const auto limited = fs::path(dir) / "limited";
        const auto bytes = gpu::encode_submission(raw).size() + gpu::stream::encode_ranges({}, {}).size();
        std::optional<ScopedCapture> bounded(std::in_place, limited.c_str(), bytes);
        unsigned effects = 0;
        for (int i = 0; i < 3; ++i) {
            bounded->stage(*engine, slot, mappings, shaders, raw, nullptr);
            observe_submission(bounded, "execute", nullptr, [&] {
                ++effects;
                bounded->committed();
            });
            bounded->publish();
            bounded->retire();
            ++raw.sequence;
        }
        check(effects == 3 && !fs::exists(limited / "2"));
        bounded->deferred_compute(); // Already limited, no second marker.
        try {
            observe_submission(bounded, "classify", &raw, [] { throw std::runtime_error("original_failure"); });
            check(false);
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "original_failure");
        }
        bounded->finish();
        std::ifstream journal(limited / gpu::stream::index_name);
        const std::string records{std::istreambuf_iterator<char>(journal), {}};
        check(records.find("retire 1\ncapture_limit\nend 1 ") != std::string::npos);
        check(fs::exists(limited / gpu::stream::rejection_name));
        for (bool combined : {false, true}) {
            const auto deferred = fs::path(dir) / (combined ? "combined-deferred" : "deferred");
            ScopedCapture waiting(deferred.c_str(), combined ? ScopedCapture::native_limit : SIZE_MAX);
            waiting.stage(*engine, slot, mappings, shaders, raw, nullptr);
            waiting.clock(42);
            waiting.committed();
            waiting.deferred_compute();
            waiting.publish();
            // Neither a producer on another queue nor the resumed job
            // may appear as a synchronous replay of the staged submission.
            waiting.stage(*engine, slot, mappings, shaders, raw, nullptr);
            waiting.publish();
            waiting.retire();
            waiting.clock(43);
            waiting.finish();
            std::ifstream log(deferred / gpu::stream::index_name);
            const std::string prefix{std::istreambuf_iterator<char>(log), {}};
            check(prefix.starts_with("PS5GPU 1\ncapture_limit\nend 0 ") &&
                  !fs::exists(deferred / "1") && !fs::exists(deferred / gpu::stream::rejection_name));
            const auto timeout = fs::path(dir) / (combined ? "combined-timeout" : "timeout");
            std::optional<ScopedCapture> timed(std::in_place, timeout.c_str(),
                                               combined ? ScopedCapture::native_limit : SIZE_MAX);
            try {
                observe_submission(timed, "snapshot", nullptr, [] { throw std::runtime_error("deadline"); });
                check(false);
            } catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == "deadline");
            }
            timed->finish();
            check(!fs::exists(timeout / gpu::stream::rejection_name));
        }
        fs::remove_all(dir);
    }
    check(!shaders.create(engine->memory(), slot+8, header, code, [](auto...) { return true; }));

    auto make = [=](std::vector<uint32_t> words) {
        return gpu::SubmissionCapture{gpu::Origin::live, 1, 1, 0x7000, {base+8192, std::move(words)}, {}, {}, {}};
    };
    // A read-only register list may straddle adjacent GPU mappings.
    {
        constexpr uint32_t boundary = base + (8 << 20), list = boundary - 24;
        constexpr std::array<uint32_t,16> pairs{1,11,2,22,3,33,4,44,5,55,6,66,7,77,8,88};
        auto tables = [&](bool mapped) {
            for (auto packet : {0xc0039f00u,0xc0036300u,0xc0036400u}) {
                auto input = make({packet,list,0,0x80000000,8});
                ScopedResourceState queue;
                const auto result = resource_detail::Snapshotter(*engine,mappings,input,shaders,queue,nullptr)
                                        .indexed_dependencies();
                check(result.overflow.empty());
                if (!mapped) {
                    check(result.missing.size() == 1 && result.missing.front().address == list &&
                          result.missing.front().bytes == sizeof(pairs) && input.resources.empty());
                    continue;
                }
                check(result.missing.empty() && input.resources.size() == 1);
                const auto& r = input.resources.front();
                check(r.address == list && r.bytes.size() == sizeof(pairs) &&
                      !std::memcmp(r.bytes.data(),pairs.data(),sizeof(pairs)));
                const auto& state = queue.paths.front();
                const auto& bank = packet == 0xc0039f00 ? state.cx : packet == 0xc0036300 ? state.sh : state.uc;
                check(bank.at(1) == 11 && bank.at(8) == 88);
            }
        };
        tables(false);
        write(slot,uint64_t(boundary));
        check(!mappings.map(*engine, {.rdi=slot, .rsi=65536, .rdx=0x32, .rcx=0x10,
                                     .r8=16u<<20}, all, all));
        check(!mappings.owns_virtual(list,sizeof(pairs)) && mappings.covers_virtual(list,sizeof(pairs)));
        for (size_t i = 0; i < pairs.size(); ++i) write(list + 4*i,pairs[i]);
        tables(true);
        {
            services::ScopedVm vm;
            auto root = make({0xc0036400,list,0,0x80000000,8});
            const auto& words = root.commands.words;
            engine->write(root.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
            const auto inventory = IndexedLiveInventory::capture(*engine,mappings,shaders,root,slot,vm,false);
            inventory.validate_owners(*engine,mappings,vm,{});
            check(inventory.table(list,8).size() == sizeof(pairs));
            submit_descriptor(*engine,inventory);
            ScopedWriteSet journal(*engine,mappings,inventory,slot,&vm,{});
            journal.stage(label,std::array<uint8_t,4>{1});
            engine->protect_gpu_only(boundary,16384);
            journal_reject("stale_indexed_dependency",[&] { journal.commit(); });
            engine->protect_data(boundary,16384,6);
        }
        // A cached table cannot authorize an ordinary read, in either order.
        for (bool before : {false,true}) {
            auto mixed = make({0xc0039f00,boundary-8,0,0x80000000,2});
            auto& words = mixed.commands.words;
            words.insert(before ? words.begin() : words.end(),{0xc0063700,0x500,boundary-8,0,1,2,3,4});
            words.insert(words.end(),{0xc0079300,0x10,boundary-4,0,0,0,0,0,0});
            const auto observed = capture_resources(*engine,mappings,mixed,shaders);
            check(observed.missing.size() == 2 && observed.missing[0].address == boundary-8 &&
                  observed.missing[0].bytes == 16 && observed.missing[1].address == boundary-4 &&
                  observed.missing[1].bytes == 8);
            check(mixed.resources.size() == 1 && mixed.resources.front().bytes.size() == 16);
        }
        // Full mapping coverage cannot replace a successful CPU snapshot.
        engine->protect_gpu_only(boundary,16384);
        check(engine->gpu_readable(list,sizeof(pairs)));
        tables(false);
        engine->protect_data(boundary,16384,6);
    }
    // Capture the immutable suffix of a same-base consumer. A different
    // resource still requires the entire chain, even for identical sizes.
    for (uint32_t columns : {1u,2u}) for (bool alias : {false,true}) {
        const auto producer = alias ? texture : texture + 4*65536;
        auto input = make({0xc0087600, 12, producer >> 8, 0xc1d00000,
                           0x1fc000 | (32*columns-1), 0x91b0022c, 0, 0x700000, 0, 0,
                           0xc0033500, 6, 0, 6, 0, 0xc0031500, 16*columns, 16, 1, 0x41,
                           0xc0087600, 12, texture >> 8, 0xc8200000, 0x001fc01f, 0x90970f2e,
                           0, 0x700070, 0, 0, 0xc0012d00, 3, 2});
        ScopedResourceState state;
        const auto proof = resource_detail::Snapshotter(*engine, mappings, input, shaders, state, nullptr)
                               .indexed_dependencies(10, 15);
        const auto skip = alias ? columns * 65536 : 0;
        check(proof.missing.empty() && proof.overflow.empty());
        if (skip == gpu::scoped_small_mip_bytes) check(input.resources.empty());
        else {
            check(input.resources.size() == 1 && input.resources.front().address == texture + skip);
            check(input.resources.front().bytes.size() == gpu::scoped_small_mip_bytes - skip);
        }
    }
    // A banked GE_INDEX_TYPE controls both offset and byte extent.
    for (auto [type, width] : std::array<std::pair<uint32_t, uint32_t>, 3>{{{0, 2}, {1, 4}, {2, 1}}}) {
        auto draw = make({0xc0012600, indices, 0, 0xc0017a00, 0x20000243, 0x400 | type,
                          0xc0033500, 6, 1, 6, 0});
        auto proof = capture_resources(*engine, mappings, draw, shaders);
        check(proof.missing.empty() && draw.resources.size() == 1);
        check(draw.resources[0].address == indices + width && draw.resources[0].bytes.size() == 6 * width);
    }
    for (uint32_t selector : {0x10000243u, 0x30000243u, 0x10000242u}) {
        auto draw = make({0xc0012600, indices, 0, 0xc0017a00, selector, 1,
                          0xc0033500, 6, 0, 6, 0});
        auto proof = capture_resources(*engine, mappings, draw, shaders);
        check(proof.missing.size() == 1 && proof.missing[0].address == indices && draw.resources.empty());
    }
    empty_fetch_test(*engine,mappings,make,write,slot+48,base+0x500000);
    declared_fetch_test(*engine,mappings,make,write,slot+32,base+0x600000,base+(8<<20));
    auto first = make({0xc0036300, table, 0, 0x80000000, 4,
                       0xc0087600, 0x0c, texture >> 8, 56u << 20, 0, 0x91b00fac, 0, 0x700000, 0, 0,
                       0xc0016900, 0x318, target >> 8,
                       0xc0016900, 0x390, 0,
                       0xc0016900, 0x3b0, 0,
                       0xc0016900, 0x3b8, 0x4dc6c000,
                       0xc0016900, 0x31c, 0x8028,
                       0xc0002a00, 0, 0xc0012600, indices, 0});
    ScopedResourceState state;
    auto setup = capture_resources(*engine, mappings, first, shaders, &state);
    check(setup.missing.empty() && setup.overflow.empty());
    check(first.resources.size() == 1 && first.resources[0].address == table);
    auto second = make({0xc0033500, 4, 0, 3, 0, 0xc0012d00, 3, 2,
                        0xc0064900, 0x528, 0x40000000, label, 0, 1, 0, 0,
                        0xc0053c00, 0x13, label, 0, 1, UINT32_MAX, 0x19,
                        0xc0055000, 0, large, 0, 0x50000000, 0, 5<<20});
    auto saved = capture_resources(*engine, mappings, second, shaders, &state);
    check(gpu::decode_submission(gpu::encode_submission(second)) == second);
    auto verify = [&](uint64_t address, size_t bytes, uint8_t value) {
        auto it = std::ranges::find(second.resources, address, &gpu::Resource::address);
        check(it != second.resources.end() && it->bytes.size() == bytes && it->bytes[0] == value);
    };
    {
        auto primitive = blob;
        primitive[22] = 2u << 16;
        primitive[24] = 0xc8;
        primitive[26] = 0xc9;
        write(header + 256, primitive);
        write(code + 256, uint32_t(0xbf810000));
        check(!shaders.create(engine->memory(), slot+16, header+256, code+256, [](auto...) { return true; }));
        constexpr uint32_t uniform = base + 0x400000, meta = uniform + 128, stream = uniform + 256;
        write(meta, std::array<uint32_t,4>{77*128+96, (16<<14)+64*128+32,
                                       (24<<14)+64*128+32, (32<<14)+56*128+96});
        write(meta+16, std::array<uint32_t,4>{stream, 40<<16, 4, 0x5204});
        write(meta+32, std::array<uint32_t,3>{0,1,2});
        write(stream+40, uint32_t(32));
        auto indexed = make({0xc0027600, 0xc8, (code+256)>>8, 0,
                             0xc0097600, 0x8b, 0x30010, uniform, 0x100000, 4, 0x4dfac, meta+16, 0, meta, 0,
                             0xc0017a00, 0x10000242, 4, 0xc0017900, 0x24a, 1,
                             0xc0012600, meta+32, 0, 0xc0017a00, 0x20000243, 0x401,
                             0xc0033500, 3, 0, 3, 0});
        auto proof = capture_resources(*engine, mappings, indexed, shaders);
        check(proof.missing.empty() && proof.overflow.empty());
        std::swap(indexed, second);
        verify(stream+40, 120, 32);
        verify(meta, 16, uint8_t(77*128+96));
        verify(meta+16, 16, uint8_t(stream));
        std::swap(indexed, second);
    }
    verify(indices, 6, 99);
    verify(label, 8, 77);
    verify(code, 16, 0);
    verify(header, sizeof(blob), 0x31);
    verify(vdesc, 32, uint8_t(vertices));
    verify(vertices, 128, 87);
    verify(texture, 65536, 61);
    verify(target, 65536, 62);
    check(saved.missing.size() == 1 && saved.missing[0].address == 0x50000000);
    check(saved.overflow.size() == 1 && saved.overflow[0].address == large &&
          saved.overflow[0].bytes.size() == (5<<20) && saved.overflow[0].bytes[0] == 63);
    second = make({0xc0087600, 0x4c, vertices, 32<<16, 4, 0x4dfac, vertices+16, 32<<16, 4, 0x38fac,
                   0xc0087600, 0x0c, texture >> 8, 56u << 20, 1u<<31, 0x90000fac, 63, 0, 0, 0,
                   0xc0016900, 0x318, target >> 8, 0xc0016900, 0x390, 0,
                   0xc0016900, 0x3b0, 63 << 14, 0xc0016900, 0x3b8, 0x09000000,
                   0xc0016900, 0x31c, 0x8028, 0xc0012d00, 3, 2});
    auto linear = capture_resources(*engine, mappings, second, shaders);
    check(linear.missing.empty() && linear.overflow.empty());
    verify(vertices, 96, 87);
    verify(texture, 256, 61);
    verify(target, 256, 62);
    for (uint32_t extent : {0u, 8u}) {
        second = make({0xc0087600, 0x0c, texture >> 8, 56u << 20, (extent << 14) | (extent >> 2),
                       0x90100fac, 0, 0x700000, 0, 0, 0xc0012d00, 3, 2});
        check(capture_resources(*engine, mappings, second, shaders).missing.empty());
        verify(texture, extent ? 1024 : 256, 61);
    }
    second = make({0xc0087600, 0x0c, texture >> 8, 56u << 20, 0,
                   0x90100fac, 1, 0x700000, 0, 0, 0xc0012d00, 3, 2});
    check(capture_resources(*engine, mappings, second, shaders).missing.size() == 1);
    // A predicated IB may be skipped. Capture resources in both cases
    // without using the pre-submit value of the GPU predicate to decide.
    constexpr auto ib = base + 1024;
    const std::array<uint32_t, 15> nested{
        0xc0087602, 0x240, vertices, 4<<16, 3, 0x14204, indices, 1<<16, 3, 0x5004,
        0xc0031502, 1, 1, 1, 1};
    write(ib, nested);
    second = make({0xc0022000, 0x31100, label, 0, 0xc0023f01, ib, 0, 0x0f20000f,
                   0xc0022000, 0x1100, 0, 0});
    ScopedResourceState branch;
    auto conditional = capture_resources(*engine, mappings, second, shaders, &branch);
    check(branch.paths.size() == 2 && branch.paths.front().sh.empty());
    check(conditional.missing.empty() && second.resources.size() == 4);
    verify(ib, sizeof(nested), 2);
    verify(label, 8, 77);
    verify(vertices, 12, 87);
    verify(indices, 3, 99);
    // A child can set a binding consumed only outside the IB. Exercise
    // both a same-submit dispatch and an inherited one on the next submit.
    auto conditional_setter = [&](uint32_t source) {
        // Push and restore CX around an SH update. SH persists after pop.
        write(ib, std::array<uint32_t, 14>{0xc0031068, 3, 0, 0, 0,
              0xc0047600, 0x240, source, 1<<16, 3, 0x5004, 0xc0011068, 2, 0});
        return make({0xc0047600, 0x240, vertices, 1<<16, 4, 0x5004,
                     0xc0022000, 0x31100, label, 0, 0xc0023f01, ib, 0, 0x0f20000e,
                     0xc0022000, 0x1100, 0, 0, 0xc0031500, 1, 1, 1, 0x41});
    };
    for (uint64_t value : {0, 1}) {
        write(label, value);
        ScopedResourceState alternatives;
        second = conditional_setter(indices);
        auto both = capture_resources(*engine, mappings, second, shaders, &alternatives);
        check(alternatives.paths.size() == 2 && both.missing.empty() && second.resources.size() == 4);
        verify(label, 8, value);
        verify(ib, 56, 0x68);
        verify(vertices, 4, 87);
        verify(indices, 3, 99);
        second = make({0xc0031500, 1, 1, 1, 0x41});
        auto inherited = capture_resources(*engine, mappings, second, shaders, &alternatives);
        check(inherited.missing.empty() && second.resources.size() == 2);
        verify(vertices, 4, 87);
        verify(indices, 3, 99);
        second = make({0xc0047600, 0x240, target, 1<<16, 2, 0x5004, 0xc0031500, 1, 1, 1, 0x41});
        auto common = capture_resources(*engine, mappings, second, shaders, &alternatives);
        check(alternatives.paths.size() == 1 && common.missing.empty() && second.resources.size() == 1);
        verify(target, 2, 62);
    }
    write(label, uint64_t(77));
    second = conditional_setter(0x50000000);
    auto missing = capture_resources(*engine, mappings, second, shaders);
    check(missing.missing.size() == 1 && missing.missing[0].address == 0x50000000 &&
          missing.missing[0].bytes == 3);
    verify(vertices, 4, 87);

    // Independent conditional writes double the set of possible states.
    // Reject an unbounded union without mutating the last committed state.
    ScopedResourceState bounded;
    for (unsigned bit = 0; bit < 4; ++bit) {
        write(ib, std::array<uint32_t, 3>{0xc0017600, 0x240 + bit, bit + 1});
        second = make({0xc0022000, 0x31100, label, 0, 0xc0023f01, ib, 0, 0x0f200003,
                       0xc0022000, 0x1100, 0, 0});
        auto previous = bounded.paths;
        try {
            capture_resources(*engine, mappings, second, shaders, &bounded);
            check(bit < 3 && bounded.paths.size() == (2u << bit));
        } catch (const gpu::Error& e) {
            check(bit == 3 && std::string_view(e.reason) == "capture_predication_limit" &&
                  bounded.paths == previous && second.resources.empty());
        }
    }
    write(ib, std::array<uint32_t, 4>{0xc0023f00, ib, 0, 4});
    second = make({0xc0023f00, ib, 0, 4});
    auto loop = capture_resources(*engine, mappings, second, shaders);
    check(loop.missing.size() == 1 && loop.missing[0].address == ib);
    verify(ib, 16, 0);

    // A shorter RSRC2 declaration leaves the trailing V# words in SH
    // registers. Only complete descriptors inside the new count are live.
    {
        constexpr uint32_t stale = 0x50000000;
        ScopedResourceState bank;
        auto bindings = make({0xc0107602,0x240,texture,4u<<16,3,0x5204,
                              target,16u<<16,3,0x5204, large,256u<<16,3,0x14204,
                              stale,4u<<16,5,0x5204});
        const auto initial = capture_resources(*engine,mappings,bindings,shaders,&bank);
        check(initial.missing.empty() && initial.overflow.empty() && bindings.resources.empty());
        for (auto count : {16u,15u,12u,11u,8u,7u,4u,3u}) {
            second = make({0xc0017602,0x213,count<<1, 0xc0031502,1,1,1,0x41});
            const auto ranges = capture_resources(*engine,mappings,second,shaders,&bank);
            check(ranges.overflow.empty() && second.resources.size() == std::min(3u,count/4));
            if (count >= 4) verify(texture,12,61);
            if (count >= 8) verify(target,48,62);
            if (count >= 12) verify(large,768,63);
            if (count == 16)
                check(ranges.missing.size() == 1 && ranges.missing[0].address == stale &&
                      ranges.missing[0].bytes == 20);
            else check(ranges.missing.empty());
        }
    }

    // Observe each T# independently so a matching render target cannot
    // conceal a missing image dependency. The linear rows are unpadded.
    {
        constexpr uint32_t unmapped = 0x50000000;
        auto image = [&](uint32_t address, uint32_t format, uint32_t control,
                         uint32_t width, uint32_t height) {
            return make({0xc0087602, 0x240, address >> 8, (format << 20) | ((width-1) << 30),
                         ((height-1) << 14) | ((width-1) >> 2), control, 0, 0x700000, 0, 0,
                         0xc0031502, 1, 1, 1, 1});
        };
        auto snapshot = [&](gpu::SubmissionCapture capture, uint32_t address, size_t bytes, uint8_t value) {
            second = std::move(capture);
            const auto result = capture_resources(*engine, mappings, second, shaders);
            check(result.missing.empty() && result.overflow.empty() && second.resources.size() == 1);
            verify(address, bytes, value);
        };
        auto absent = [&](gpu::SubmissionCapture capture, uint32_t address, size_t bytes) {
            const auto result = capture_resources(*engine, mappings, capture, shaders);
            check(result.missing.size() == 1 && result.missing.front().address == address &&
                  result.missing.front().bytes == bytes && result.overflow.empty() && capture.resources.empty());
        };
        snapshot(image(texture,56,0xd0000f2e,64,3),texture,768,61);
        snapshot(image(texture,130,0x90100f2e,9,9),texture,1024,61);
        absent(image(texture,56,0x90100f2e,9,9),texture,4);
        snapshot(image(texture,29,0xd000022c,64,3),texture,768,61);
        snapshot(image(texture,22,0xd0000204,128,3),texture,1536,61);
        snapshot(image(texture,27,0x9000022c,128,128),texture,65536,61);
        // A four-word user bank cannot complete a T# from a stale tail.
        auto short_bank = image(unmapped,27,0x9000022c,128,128);
        auto& words = short_bank.commands.words;
        words.insert(words.begin()+10, {0xc0017602,0x213,4u<<1});
        auto observed = capture_resources(*engine, mappings, short_bank, shaders);
        check(observed.missing.empty() && observed.overflow.empty() && short_bank.resources.empty());
        words[12] = 8u<<1;
        absent(std::move(short_bank),unmapped,65536);
        snapshot(image(texture,50,0xd0100fac,3,3),texture,256,61);
        snapshot(image(texture,50,0xd0100fac,9,3),texture,512,61);
        absent(image(texture,22,0xd000022c,64,3),texture,4);
        absent(image(texture,29,0xd0000204,64,3),texture,4);
        absent(image(texture,29,0x9000022c,128,128),texture,4);
        absent(image(texture,27,0xd0100fac,3,3),texture,4);
        absent(image(texture,29,0xd000022c,63,3),texture,4);
        auto metadata = image(texture,50,0xd0100fac,3,3);
        metadata.commands.words[8] = 1;
        absent(std::move(metadata),texture,4);
        absent(image(unmapped,27,0x9000022c,128,128),unmapped,65536);
        absent(image(unmapped,50,0xd0100fac,3,3),unmapped,256);

        // Compute user 0 holds a linear R8_UINT T#. Its active row must
        // already align to 256 bytes, without adding pitch padding.
        auto r8 = [&](uint32_t width) {
            auto capture = image(texture,5,0x90000204,width,3);
            auto& words = capture.commands.words;
            words.insert(words.begin()+10,{0xc0017602,0x213,8u<<1});
            return capture;
        };
        snapshot(r8(256),texture,768,61);
        snapshot(r8(512),texture,1536,61);
        auto undeclared = image(texture,5,0x90000204,256,3);
        const auto ignored = capture_resources(*engine,mappings,undeclared,shaders);
        check(ignored.missing.empty() && ignored.overflow.empty() && undeclared.resources.empty());
        absent(r8(64),texture,4);
        auto packed = r8(256);
        packed.commands.words[8] = 1u<<21;
        absent(std::move(packed),texture,4);

        // CX dimensions pack width above height, unlike the T#.
        auto rg16f = [&](uint32_t address, uint32_t attr) {
            return make({0xc0016900,0x318,address>>8, 0xc0046900,0x31b,0,0x40714,0,attr,
                         0xc0016900,0x390,0, 0xc0016900,0x3b0,(63u<<14)|2,
                         0xc0016900,0x3b8,0x4dc00000, 0xc0012d00,3,2});
        };
        snapshot(rg16f(target,0x48),target,768,62);
        absent(rg16f(target,0x49),target,4);
        absent(rg16f(unmapped,0x48),unmapped,768);
    }

    auto storage = [&](uint32_t format, uint32_t control, uint32_t depth, size_t expected) {
        second = make({0xc0087602, 0x240, texture >> 8, format<<20, 0, control,
                       depth-1, 0x700000, 0, 0, 0xc0031502, 1, 1, 1, 1});
        auto result = capture_resources(*engine, mappings, second, shaders);
        check(result.missing.empty() && result.overflow.empty());
        verify(texture, expected, 61);
    };
    storage(56, 0xd1b00f2e, 1, 65536);
    storage(20, 0xd1b00204, 1, 65536);
    storage(5, 0xd1800204, 1, 65536);
    storage(60, 0xa1b00fac, 2, 131072);
    storage(60, 0xa0000fac, 16, 4096);

    // A declared but unrecognized ABI cannot authorize a stale image read.
    {
        auto input = make({0xc0017600,0x213,0xa0,0xc0031500,2,1,1,0x41});
        ScopedResourceState fresh;
        bool rejected = false;
        try {
            resource_detail::Snapshotter(*engine,mappings,input,shaders,fresh,nullptr).indexed_dependencies();
        } catch (const gpu::Error& e) {
            rejected = std::string_view(e.reason) == "unsupported_indexed_compute_layout" &&
                       e.offset == 3 && e.operation == 0xc0031500;
        }
        check(rejected && input.resources.empty());
    }
    // Indexed image stores read a single float4. The output is checked
    // by the write journal and must not consume the PS5S input budget.
    auto store = [&](uint32_t input) {
        return make({0xc00c7600, 0x240, large >> 8, 0xc3800000, 0xffc0ff, 0xd1b00f2e,
                     0, 0x700000, 0, 0, input, 16u << 16, 1, 0x4dfac,
                     0xc0031500, 128, 128, 1, 0x41});
    };
    for (const auto input : {label, large, 0x50000000u}) {
        second = store(input);
        ScopedResourceState fresh;
        auto reads = resource_detail::Snapshotter(*engine, mappings, second, shaders, fresh, nullptr)
                         .indexed_dependencies();
        check(reads.overflow.empty());
        if (input == 0x50000000u) {
            check(reads.missing.size() == 1 && reads.missing[0].address == input &&
                  reads.missing[0].bytes == 16 && second.resources.empty());
        } else {
            check(reads.missing.empty() && second.resources.size() == 1);
            verify(input, 16, input == label ? 77 : 63);
        }
    }

    gpu::OfflineDisplay display{1, 64, 64, {texture, target}};
    second = make({0xc004105c, 1, 1, 1, 0, 0});
    auto selected = capture_resources(*engine, mappings, second, shaders, nullptr, &display);
    check(selected.missing.empty() && second.resources.size() == 1);
    verify(target, 65536, 62);
    second = make({0xc004105c, 1, UINT32_MAX, 1, 0, 0});
    auto blank = capture_resources(*engine, mappings, second, shaders, nullptr, &display);
    check(blank.missing.empty() && blank.overflow.empty() && second.resources.empty());
    display.addresses[1] = 0x50000000;
    second = make({0xc004105c, 1, 1, 1, 0, 0});
    auto unmapped = capture_resources(*engine, mappings, second, shaders, nullptr, &display);
    check(unmapped.missing.size() == 1 && unmapped.missing[0].address == display.addresses[1] &&
          second.resources.empty());
    // Metadata passes still reference backing stores even without a PS.
    constexpr uint32_t cmask = large + 65536, htile = cmask + 65536;
    write(cmask, uint32_t(107));
    write(htile, uint32_t(108));
    second = make({0xc0016900, 2, 0, 0xc0016900, 5, htile >> 8, 0xc0016900, 7, 0,
                   0xc0066900, 0x10, 0x20000183, 1, texture >> 8, target >> 8,
                   texture >> 8, target >> 8, 0xc0056900, 0x1a, 0, 0, 0, 0, 0,
                   0xc0012d00, 3, 2});
    auto depth = capture_resources(*engine, mappings, second, shaders);
    check(depth.missing.empty() && second.resources.size() == 3);
    verify(texture, 65536, 61);
    verify(target, 65536, 62);
    verify(htile, 32768, 108);
    second = make({0xc0016900, 0x318, large >> 8, 0xc0056900, 0x31b, 0, 0xa828, 0, 0x48,
                   cmask >> 8, 0xc0016900, 0x390, 0, 0xc0016900, 0x398, 0,
                   0xc0016900, 0x3b0, 0, 0xc0016900, 0x3b8, 0x4dc6c000,
                   0xc0012d00, 3, 2});
    auto clear = capture_resources(*engine, mappings, second, shaders);
    check(clear.missing.empty() && second.resources.size() == 2);
    verify(large, 65536, 63);
    verify(cmask, 4096, 107);
    std::array<uint8_t, 8> actual{};
    engine->read(label, actual);
    check(std::bit_cast<uint64_t>(actual) == 77 && !engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
