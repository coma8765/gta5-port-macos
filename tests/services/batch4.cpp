#include "services/batch4.hpp"
#include <cstring>
#include <ctime>
#include <iostream>
using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("batch4 line " + std::to_string(line));
}
struct Mem : cpu::GuestMemory {
    std::array<uint8_t, 8192> data{};
    uint64_t deny{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (!a || a > data.size() || out.size() > data.size() - a) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + a, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> in) override {
        if (!a || a == deny || a > data.size() || in.size() > data.size() - a)
            return cpu::CopyResult::protected_access;
        std::memcpy(data.data() + a, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t a, auto v) { check(Batch4::write(*this, a, v)); }
    template <class T = uint64_t> T get(uint64_t a) {
        T value{};
        check(Batch4::read(*this, a, value));
        return value;
    }
};
struct Video {
    struct Group {
        bool contains(uint32_t index) const { return index < 2; }
        std::array<uint8_t, 80> attribute{};
    } group;
    bool valid = true;
    uint32_t index{};
    uint64_t arg{}, count{};
    bool validate_wait_vblank(uint32_t h) { return h != 1; }
    Group* registration(uint32_t h) { return h == 1 ? &group : nullptr; }
    void validate_surface(int&, int&, uint32_t, uint32_t) {
        if (!valid) throw std::runtime_error("surface");
    }
    void retire_validated_flip(uint32_t i, uint64_t a, uint64_t) {
        index = i;
        arg = a;
        ++count;
    }
    void retire_blank(uint64_t) {
        index = UINT32_MAX;
        ++count;
    }
    uint64_t read() { return 42; }
};
struct Fixture {
    Batch4 h;
    Mem m;
    Video v;
    ScopedAudio audio;
    ScopedEqueue q;
    ScopedDirect direct;
    ScopedVm vm;
    int dummy{};
    using R = cpu::Registers;
    [[gnu::noinline]] uint64_t run(size_t i, R r = {}) {
        return h.dispatch(Batch4::imports[i].nid, m, r, v, dummy, dummy, v, audio, q, direct, vm);
    }
    void stop(size_t i, R r, std::string_view error) {
        auto before = m.data;
        try {
            run(i, r);
        } catch (const std::runtime_error& ex) {
            check(error == ex.what() && before == m.data);
            return;
        }
        check(false);
    }
    void sound() {
        check(run(0, {.rdi = 1}) == 0x80260003);
        check(audio.dispatch(scoped_audio_nids[1], m, {.rsi = 4, .rcx = 256, .r8 = 48000}) == 1);
        check(run(0, {.rdi = 1, .rsi = 32769}) == 0x80260014);
        check(!run(0, {.rdi = 1, .rsi = 16}) && h.mix[0] == 16);
        check(run(1) == 0x80260503);
        check(!audio.dispatch(scoped_audio2_nids[3], m, {.rdi = 128, .rcx = 64}));
        auto ctx = m.get(64);
        check(!run(1, {.rdi = ctx, .rsi = 128}));
        check(run(1, {.rdi = ctx, .rsi = 128, .rdx = 1}) == 0x80268001);
        // ContextSetAttributes validates 24-byte descriptors without
        // dereferencing values or interpreting the padding as flags.
        constexpr uint32_t bad=0x80268001;
        struct Attribute { uint32_t key, padding; uint64_t value, length; };
        static_assert(sizeof(Attribute)==24);
        auto attributes=[&](uint64_t at,uint64_t n,uint32_t expected) {
            const auto before=m.data;
            check(run(1,{.rdi=ctx,.rsi=at,.rdx=n})==expected && before==m.data);
        };
        attributes(0,0,bad);
        attributes(0,1,bad);
        attributes(UINT64_MAX-8,1,bad);
        constexpr auto pair=std::array{Attribute{2,0xfeedface,512,1},Attribute{1,0xbaadbeef,512,1}};
        m.put(512,uint8_t{1});
        m.put(128,pair);
        attributes(128,2,0);
        attributes(128,0x100000002ull,0);
        for (uint32_t id : {1u,2u,5u,6u,0x101u}) {
            m.put(152,Attribute{id,0,UINT64_MAX,4});
            attributes(128,2,0);
        }
        for (uint32_t id : {0u,3u,4u,0x100u,UINT32_MAX}) {
            m.put(152,Attribute{id,0,512,1});
            attributes(128,2,bad);
        }
        m.put(152,Attribute{2,0,0,1});
        attributes(128,2,bad);
        m.put(152,Attribute{2,0,512,0});
        attributes(128,2,bad);
        const auto last=m.data.size()-sizeof(Attribute);
        m.put(last,pair.front());
        attributes(last,1,0);
        attributes(last,2,bad);
        constexpr uint64_t list=2048;
        for (size_t i=0;i<256;++i) m.put(list+i*sizeof(Attribute),pair[i%2]);
        attributes(list,256,0);
        stop(1,{.rdi=ctx,.rsi=list,.rdx=257},"audio_context_attribute_limit");
        check(run(2, {.rdi = 255}) == 0x80268001 && !run(2, {.rdi = 255, .rsi = 2}) && h.latency[1] == 2);
        check(run(3, {.rdi = 32}) == 392);
        check(run(3, {.rdi = 2, .rdx = 1}) == 392);
        stop(3, {.rdi = 33}, "invalid_speaker_count");
        m.put(256, std::array<uint64_t, 5>{320, 2, 512, 392, 0});
        const std::array<uint64_t,3> directions{0xdeadbeefull,0x123456789abcdef0ull,0x98765432ull};
        m.put(320,directions);
        std::array<uint8_t,392> expected{};
        const uint64_t header=(uint64_t{2}<<32)|0x53504b41;
        std::memcpy(expected.data(),&header,sizeof(header));
        std::memcpy(expected.data()+8,directions.data(),sizeof(directions));
        // Speaker-array creation consumes the VBAP parameters only. Even an
        // unmapped third argument must produce the same zero-padded array.
        for (auto opaque : std::array<uint64_t,3>{0,224,UINT64_MAX}) {
            const R params{.rdi=400,.rsi=256,.rdx=opaque};
            m.put(400,UINT64_MAX);
            std::fill_n(m.data.begin()+511,394,0xa5);
            m.deny=400;
            stop(4,params,"speaker_handle_unwritable");
            m.deny=512;
            stop(4,params,"speaker_array_unwritable");
            m.deny=0;
            stop(4,{.rdi=516,.rsi=256,.rdx=opaque},"invalid_speaker_array_params");
            check(!run(4,params) && m.get(400)==512);
            check(m.get<std::array<uint8_t,392>>(512)==expected);
            check(m.data[511]==0xa5 && m.data[904]==0xa5);
            check(!run(5,{.rdi=512}) && !m.get<uint32_t>(512));
            stop(5,{.rdi=512},"invalid_speaker_array");
        }
        check(run(6) == 0x80268006);
        check(!audio.dispatch(scoped_audio2_nids[0], m, {}));
        check(run(6, {.rdi = UINT64_MAX}) == 0x8026800c);
        check(!run(6, {.rdi = 1024}) && m.get<uint32_t>(1028) == 3 && m.get<int16_t>(1044) == -30);
    }
    void display() {
        for (size_t i = 7; i < 17; ++i)
            check(run(i) == 0x8029000b);
        check(run(7, {.rdi = 1, .rsi = 1}) == 0x8029000b);
        check(!run(8, {.rdi = 1, .rsi = 9, .rdx = 5}) && h.blend_space == 9 && h.blend_option == 5);
        check(!run(9, {.rdi = 1, .rdx = 1900}));
        m.put(1900, 1u);
        stop(9, {.rdi = 1, .rdx = 1900}, "unsupported_video_attribute_change");
        check(!q.dispatch(scoped_equeue_nids[0], m, {.rdi = 8, .rsi = 48}));
        auto eq = m.get(8);
        check(!run(10, {.rdi = eq, .rsi = 1, .rdx = 77}));
        check(!run(11, {.rdi = 1}) && !run(12, {.rdi = 1, .rsi = 9}) && h.point == 9 && h.latency_start == 42);
        const R flip{.rdi = 1, .rsi = 1, .rdx = 1, .rcx = 0x1234};
        v.valid = false;
        stop(13, flip, "surface");
        check(!v.count && !q.can_resume(eq));
        v.valid = true;
        check(!run(13, flip) && v.count == 1 && v.index == 1 && v.arg == 0x1234);
        check(!q.dispatch(scoped_equeue_nids[7], m, {.rdi = eq, .rsi = 256, .rdx = 1, .rcx = 96}));
        check(m.get<int16_t>(264) == -13 && m.get(272) == 0x1234102a && m.get(280) == 77);
        check(run(14, {.rdi = 1}) == 0x8029001c);
        check(run(15, {.rdi = 1, .rsi = 3}) == 0x80290001 && !run(15, {.rdi = 1, .rsi = 2}) && h.rate == 2);
        for (unsigned i = 0; i < 1024; ++i)
            h.on_flip(q, i);
        stop(13, flip, "video_flip_event_limit");
        check(v.count == 1);
        check(!run(16, {.rdi = eq, .rsi = 1}) && run(16, {.rdi = eq, .rsi = 1}) == 0x8029000d);
        h.close_video(q);
        check(!h.rate);
    }
    void ampr() {
        using B = ampr_detail::Buffer;
        m.put(64, B{1, 5, 0, 0, 512, 512});
        check(!run(29, {.rdi = 64}) && m.get<B>(64).recording == 1 && !run(30, {.rdi = 64}));
        m.put(136, 0xffull);
        check(run(26, {.rsp = UINT64_MAX, .rdi = 64}) == Batch4::fault);
        check(!run(28, {.rdi = 64, .rsi = 2, .rdx = 1, .rcx = 0x1234}));
        check(!run(26, {.rsp = 128, .rdi = 64, .rsi = 2, .rdx = 1, .rcx = 0x34, .r9 = 1}));
        check(m.get(512) == (24ull << 32 | 3) && m.get(560) == 255);
        const R store{.rdi = 64, .rsi = 2048, .rdx = 99};
        m.deny = 64;
        auto before = m.data;
        check(run(27, store) == Batch4::fault && before == m.data);
        m.deny = 0;
        check(!run(27, store) && !run(27, {.rdi = 64, .rsi = 2056, .rdx = 100}));
        check(m.get<B>(64).offset == 128 && !m.get(2048));
        m.deny = 2056;
        check(run(36, {.rdi = 512, .rsi = 128}) == Batch4::fault && !m.get(2048) && !h.counters[2]);
        m.deny = 0;
        check(!run(36, {.rdi = 512, .rsi = 128}) && m.get(2048) == 99 && h.counters[2] == 0x1234);
        m.put(552, 0x35ull);
        stop(36, {.rdi = 512, .rsi = 128}, "amm_counter_would_block");
        for (size_t i = 31; i <= 33; ++i) {
            check(run(i, {.rdi = 64, .rsi = 3, .rdx = 16384}) == Batch4::invalid);
            check(!run(i, {.rdi = 64, .rsi = 16384, .rdx = 16384}));
        }
        check(m.get<uint32_t>(640) == 25 && m.get<uint32_t>(664) == 26 && m.get<uint32_t>(704) == 28);
        stop(36, {.rdi = 640, .rsi = 88}, "unsupported_amm_mapping_or_opcode");
        R ranges{.rdi = 128, .rsi = 136, .rdx = 144, .rcx = 152};
        m.deny = 152;
        before = m.data;
        check(run(34, ranges) == Batch4::fault && m.data == before && !h.amm_base);
        m.deny = 0;
        check(!run(34, ranges) && !run(34, ranges) && vm.contains(m.get(128), 512ull << 30));
        check(m.get(136) == m.get(144) && m.get(152) - m.get(144) == (32ull << 30));
        check(run(35, {.rsi = 65536, .rdx = 16384, .r9 = UINT64_MAX}) == Batch4::fault &&
              !direct.contains(0, 16384));
        check(!run(35, {.rsi = 65536, .rdx = 16384, .r9 = 80}) && direct.contains(m.get(80), 16384));
        const auto base = h.amm_base;
        check(!run(35, {.rsi = 65536, .rdx = 16384, .r8 = 1, .r9 = 80}) &&
              m.get(80) == 16384 && direct.amm_contains(16384, 16384) && h.amm_base == base);
    }
    void page_pool() {
        constexpr auto page = ScopedDirect::page, capacity = ScopedDirect::capacity;
        constexpr uint64_t size = 0x185c00000, alignment = 0x200000;
        constexpr uint32_t exhausted = 0x80020023;
        const R pool{.rsi = capacity, .rdx = size, .rcx = alignment, .r8 = 1, .r9 = 80};
        m.put(80, UINT64_MAX);
        auto bad = pool;
        bad.r8 = 2;
        check(run(35, bad) == Batch4::invalid);
        bad = pool;
        ++bad.rcx;
        check(run(35, bad) == Batch4::invalid);
        bad = pool;
        bad.rsi = size - page;
        check(run(35, bad) == exhausted);
        m.deny = 80;
        check(run(35, pool) == Batch4::fault);
        check(!direct.amm_bytes() && !h.amm_base && !vm.contains(ScopedVm::base, page) && m.get(80) == UINT64_MAX);
        m.deny = 0;
        check(!run(35, pool) && !m.get(80) && direct.amm_bytes() == size && direct.amm_contains(0, size));
        const auto base = h.amm_base;
        check(base && vm.contains(base, 512ull << 30));
        const auto end = base + (512ull << 30);
        check(!h.overlaps_amm(base - page, page) && h.overlaps_amm(base - page, page + 1) &&
              h.overlaps_amm(end - 1, 2) && !h.overlaps_amm(end, page));
        uint32_t type{};
        check(!direct.contains(0, page) && !direct.query_type(size - page, page, type));
        check(direct.dispatch(scoped_direct_nids[2], m, {.rdi = page, .rsi = page}) == Batch4::busy);
        check(!run(35, {.rsi = capacity, .rdx = page, .r9 = 88}) && m.get(88) == size);
        check(direct.query_type(size, page, type) && !type && !direct.amm_contains(size, page));
        // The next aligned pool allocation must skip the ordinary direct page.
        check(!run(35, pool) && m.get(80) == size + alignment && h.amm_base == base);
        check(run(35, pool) == exhausted && m.get(80) == size + alignment && direct.amm_bytes() == 2 * size);
        check(direct.dispatch(scoped_direct_nids[2], m, {.rdi = size - page, .rsi = 2 * page}) == Batch4::busy);
        check(direct.contains(size, page) && direct.amm_contains(0, size));
        ScopedDirect restored;
        auto save = [&](auto&... fields) {
            auto load = [&](auto&... outputs) { ((outputs = fields), ...); };
            restored.checkpoint(load);
        };
        direct.checkpoint(save);
        check(restored.amm_bytes() == 2 * size && restored.amm_contains(size + alignment, size) &&
              restored.contains(size, page) && !restored.contains(0, page));
        Fixture full;
        check(!full.vm.reserve(full.m, 96, ScopedVm::capacity, 0, 0));
        check(full.run(35, pool) == 0x8002000c && !full.direct.amm_bytes() && !full.h.amm_base);
    }
};
} // namespace
int main() {
    static_assert(std::size(Batch4::imports) == 40);
    check(Batch4::index(Batch4::fusion_postfix)==Batch4::Fuse);
    check(Batch4::accepts("libSceAgc.prx","libSceAgc",Batch4::fusion_postfix));
    check(!Batch4::accepts("libSceAgcDriver.prx","libSceAgc",Batch4::fusion_postfix));
    check(!Batch4::accepts("libSceAgc.prx","libSceAgcDriver",Batch4::fusion_postfix));
    for (auto i : Batch4::imports) {
        check(Batch4::accepts(i.module, i.library, i.nid));
        check(!Batch4::accepts(i.module, "", i.nid) && !Batch4::accepts("", i.library, i.nid));
    }
    check(!Batch4::accepts("libSceAudioOut.prx", "libSceAudioOut2", "wVwPU50pS1c"));
    Fixture{}.sound();
    Fixture{}.display();
    Fixture{}.ampr();
    Fixture{}.page_pool();
    Fixture f;
    cpu::Registers r{};
    try {
        f.h.dispatch("unlisted", f.m, r);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "unknown_batch4_service");
    }
    for (size_t i = 17; i <= 25; ++i)
        check(f.run(i, {.rdi = UINT64_MAX}) == (i == 17 ? 0x8a8a0012 : 0x8a8a0001));
    f.stop(37, {.rdi = UINT64_MAX, .rsi = 2}, "invalid_tessellation_ring");
    check(!f.run(37, {.rdi = 64, .rsi = 128}) && f.h.ring == 64 && f.h.ring_size == 128);
    check(!f.run(38, {.rdi = 7, .rsi = 513}) && f.h.granularity == 3 && f.h.buffering == 1);
    cpu::Registers fusion{.rdi = 512, .rsi = 128, .rdx = 256};
    check(f.run(39, fusion) == 0x8a6c0008);
    check(f.h.dispatch("o+NM86gEwFE", f.m, r) == 0x8a8a0012);
    f.m.put(218, uint8_t{4});
    f.m.put(346, uint8_t{6});
    f.stop(39, fusion, "unsupported_agc_shader_fusion");
#ifdef BATCH4_TIMING
    for (size_t id : {3, 11, 15, 17, 38}) {
        constexpr unsigned n = 200000;
        auto start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        uint64_t result = 0;
        for (unsigned j = 0; j < n; ++j)
            result += f.run(id, {.rdi = 1, .rsi = j % 3});
        auto end = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        std::cout << id << " " << double(end - start) / n << " " << result << "\n";
    }
#endif
}
