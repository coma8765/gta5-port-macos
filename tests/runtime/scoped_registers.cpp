#include "scoped_registers.hpp"
#include "scoped_record.hpp"

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t base = 0x9000000000, test_page = 0x4000, cursor = base + 0x100;
constexpr uint64_t source = base + 0x800, upper = 0xfacebeef00000000;
constexpr std::array<std::string_view, 9> ids{
    "n2fD4A+pb+g", "pFLArOT53+w", "MDLD5Ly94Xk", "03RZmELWWzw", "LHFXRrlTPD8",
    "w4-d0n60hdo", "whb1RL7K4Ss", "nCUgItdN2ms", "fRG-JOH5+sI"};
static_assert(scoped_register_nids == ids);
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_registers_test_failed");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, test_page, 6);
    engine->protect_data(base, test_page, 6);
    auto store = [&](uint64_t address, const auto& data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    auto snapshot = [&] {
        std::array<uint8_t, test_page> bytes{};
        engine->read(base, bytes);
        return bytes;
    };
    auto reset = [&](uint64_t capacity = 64) {
        store(base, std::array<uint64_t, 7>{cursor, base + test_page, cursor, cursor + capacity * 4});
        std::array<uint32_t, 64> prior{};
        prior.fill(0xcccccccc);
        store(cursor, prior);
    };
    auto call = [&](std::string_view nid, cpu::Registers args) {
        return scoped_registers(*engine, nid, args, {});
    };
    auto expect = [&](std::string_view nid, cpu::Registers args, std::initializer_list<uint32_t> words) {
        auto expected = snapshot();
        const uint64_t next = cursor + words.size() * 4;
        std::memcpy(expected.data() + 16, &next, 8);
        if (words.size()) std::memcpy(expected.data() + (cursor - base), words.begin(), words.size() * 4);
        check(call(nid, args) == cursor && snapshot() == expected);
    };
    auto reject = [&](std::string_view nid, cpu::Registers args, std::string_view reason) {
        const auto before = snapshot();
        try { call(nid, args); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid register operation accepted");
    };

    {
        constexpr uint32_t count = 48, reserved = 3, need = count+2+reserved;
        constexpr uint64_t moved = base+0x1000, grow = 0x401000, opaque = upper|17;
        auto descriptor = [&](uint64_t up, uint32_t capacity) {
            store(base,std::array<uint64_t,7>{up,base+test_page,up,up+capacity*4,grow,opaque,reserved});
        };
        std::array<uint32_t,count> values{};
        for (uint32_t i=0; i<count; ++i) values[i] = 0x12340000+i;
        auto fail = [&](auto action, std::string_view reason) {
            const auto prior = snapshot();
            try { action(); }
            catch (const std::runtime_error& e) {
                check(reason == e.what() && snapshot() == prior);
                return;
            }
            check(false);
        };
        for (const auto header : {0xc0007600u,0xc0007900u}) {
            const bool reserve = header == 0xc0007900u;
            const cpu::Registers args{.rdi=base, .rsi=0x40, .rdx=reserve ? 0 : source, .rcx=count};
            // Only the header fits at the end of the mapping. A null
            // source must not read payload bytes here before relocation.
            descriptor(base+test_page-8,2);
            store(source,values);
            const auto prior = snapshot();
            ScopedContextOp op;
            op.begin_range(*engine,args,{},header);
            check(!op.advance(*engine,false) && op.requested == need && op.callback == grow &&
                  op.user == opaque && snapshot() == prior);
            ScopedContextOp nested;
            nested.begin_range(*engine,args,{},header);
            fail([&]{ nested.record_in_callback(*engine); },"unsupported_agc_command_capacity");
            check(!nested.requested && !nested.callback && !nested.user);

            // Simulate callback mutation of both source and backing store.
            store(source,std::array<uint32_t,count>{});
            descriptor(moved,need);
            std::array<uint32_t,need> backing{};
            for (uint32_t i=0; i<need; ++i) backing[i] = 0xaabb0000+i;
            store(moved,backing);
            auto expected = snapshot();
            const uint64_t next = moved+(count+2)*4;
            const std::array<uint32_t,2> prefix{header | (count<<16),0x40};
            std::memcpy(expected.data()+16,&next,sizeof(next));
            std::memcpy(expected.data()+(moved-base),prefix.data(),sizeof(prefix));
            if (!reserve) std::memcpy(expected.data()+(moved-base)+8,values.data(),sizeof(values));
            check(op.advance(*engine,true) == moved && snapshot() == expected);

            descriptor(cursor,need-1);
            op.begin_range(*engine,args,{},header);
            check(!op.advance(*engine,false) && op.requested == need);
            descriptor(moved,need-1);
            store(moved,backing);
            fail([&]{ op.advance(*engine,true); },"insufficient_agc_growth");
            descriptor(cursor,need);
            op.begin_range(*engine,args,{},header);
            check(op.record_in_callback(*engine) == cursor && !op.requested && !op.callback);
        }
    }
    reset();
    reject("n2fD4A+pb+g#B#C", {.rdi=base}, "unsupported_scoped_register_nid");
    constexpr cpu::Registers packed{.rdi=base, .rsi=0x1234abcdfedc5678, .rdx=UINT64_MAX};
    expect(ids[1], packed, {0xc0017600, 0x5678, 0x1234abcd});
    reset();
    expect(ids[4], packed, {0xc0016900, 0x5678, 0x1234abcd});
    reset();
    expect(ids[5], packed, {0xc0017900, 0x5678, 0x1234abcd});

    reset(5);
    store(cursor, std::array<uint32_t, 3>{7, 8, 9});
    expect(ids[0], {.rdi=base, .rsi=upper | 0xfffd, .rdx=cursor, .rcx=upper | 3},
           {0xc0037600, 0xfffd, 7, 8, 9});
    reset(4);
    expect(ids[2], {.rdi=base, .rsi=4, .rcx=2}, {0xc0027900, 4, 0xcccccccc, 0xcccccccc});
    reset(2);
    expect(ids[0], {.rdi=base, .rsi=0xeeeeabcd, .rdx=UINT64_MAX, .rcx=upper}, {0xc0007600, 0xabcd});
    for (auto nid : {ids[0], ids[2]}) {
        reset(3);
        reject(nid, {.rdi=base, .rsi=0xffff, .rcx=2}, "invalid_agc_register_range");
        reject(nid, {.rdi=base, .rsi=0x10000, .rcx=1}, "invalid_agc_register_range");
        reject(nid, {.rdi=base, .rcx=0x4000}, "invalid_agc_register_range");
        reject(nid, {.rdi=base, .rdx=UINT64_MAX-1, .rcx=1}, "unreadable_agc_register_range");
        reject(nid, {.rdi=base, .rdx=base+test_page-4, .rcx=2}, "unreadable_agc_register_range");
        reject(nid, {.rdi=base, .rcx=2}, "unsupported_agc_command_capacity");
    }

    reset();
    expect(ids[3], {.rdi=base, .rdx=upper}, {});
    store(source, std::array<uint32_t, 8>{0xabcdfffe, 7, 0xffff, 8, 0, 9, 0, 10});
    const cpu::Registers list{.rdi=base, .rsi=source, .rdx=upper | 4};
    expect(ids[3], list, {0xc0027900, 0xfffe, 7, 8, 0xc0017900, 0, 9, 0xc0017900, 0, 10});
    reset(9);
    reject(ids[3], list, "unsupported_agc_command_capacity");
    reject(ids[3], {.rdi=base, .rsi=source, .rdx=0x4000}, "invalid_agc_register_list");
    reject(ids[3], {.rdi=base, .rsi=base+test_page-4, .rdx=1}, "unreadable_agc_register_list");
    // First UC run writes 42 over the second pair's offset before the
    // second run reads it. SH snapshot-all behavior would instead emit 99.
    reset();
    store(cursor, std::array<uint32_t, 4>{3, 42, 99, 17});
    expect(ids[3], {.rdi=base, .rsi=cursor, .rdx=2}, {0xc0017900, 3, 42, 0xc0017900, 42, 17});

    constexpr uint32_t headers[]{0xc0039f00, 0xc0036300, 0xc0036400};
    for (size_t i = 0; i < 3; ++i) {
        const auto nid = ids[6+i];
        std::array<uint32_t, 5> packet{headers[i], 0x12345678, 0x90, 0x80000000, 12};
        store(cursor, packet);
        reject(ids[6+(i+1)%3], {.rdi=cursor, .rsi=1}, "invalid_agc_indirect_packet");
        reject(nid, {.rdi=cursor, .rsi=0x4000}, "unsupported_agc_indirect_count");
        for (uint32_t count : {0x3fffu, 0u}) {
            auto expected = snapshot();
            std::memcpy(expected.data() + (cursor - base) + 16, &count, 4);
            check(!call(nid, {.rdi=cursor, .rsi=upper | count}) && snapshot() == expected);
        }
        packet[3] = 0;
        store(cursor, packet);
        reject(nid, {.rdi=cursor}, "invalid_agc_indirect_packet");
    }

    constexpr auto sp = base + test_page + 8, desc = sp + 128, bottom = desc + 56;
    engine->map(base + test_page, test_page, 6);
    store(desc, std::array<uint64_t, 7>{bottom, bottom + 1024, bottom, bottom + 1024, 0x401000});
    check(scoped_registers(*engine, ids[2], {.rsp=sp, .rdi=desc, .rsi=9, .rdx=source, .rcx=2},
                           {base + test_page, base + 2*test_page}) == bottom);
    std::array<uint8_t, 16> emitted{};
    engine->read(bottom, emitted);
    check(std::bit_cast<std::array<uint32_t, 4>>(emitted) ==
          std::array<uint32_t, 4>{0xc0027900, 9, 0xabcdfffe, 7});
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
