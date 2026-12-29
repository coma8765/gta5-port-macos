#pragma once
#include "scoped_compute_queue.hpp"
#include "scoped_queue.hpp"
namespace compute_queue_tests {
using namespace ps5;
using namespace ps5::runtime::live_profile;

static gpu::SubmissionCapture sample() {
    gpu::SubmissionCapture c{};
    c.origin = gpu::Origin::live;
    c.queue_id = compute_begin + 1;
    c.sequence = 1;
    c.submit_pc = 0x1234;
    c.commands.address = 0x10000;
    c.commands.words = {
        0xc0064900,0x528,0x60000000,0x20000,0,0,0,0,
        0xc0027900,0x342,0xc8020001,0x30000,
        0xc0079300,0x13,0x30000,1,7,2,UINT32_MAX,UINT32_MAX,25,
        0xc0017900,0x342,0xc8000000,
        0xc0064900,0x528,0x60000000,0x20008,0,0,0,0,
        0xc0027600,0x20c,4,1,
        0xc0017600,0x22a,1,
        0xc0017600,0x22a,2,
        0xc0027600,0x212,5,8,
        0xc0017600,0x228,0,
        0xc0037600,0x207,8,4,1,
        0xc0027600,0x242,3,4,
        0xc0027600,0x240,1,2,
        0xc0031500,3,4,5,0x41,
        0xc0004600,0x407,
        0xc0065800,0,0,0,0,0,25,0x103e0,
        0xc0064900,0x528,0x40000000,0x20010,0,5,6,0,
        0xc0064900,0x528,0x60000000,0x20018,0,0,0,0,
        0xc0064900,0x528,0x40000000,0x20020,0,0,0,0};
    return c;
}
static void check(bool yes) {
    if (!yes) throw std::runtime_error("unexpected_plan");
}
static void reject(const gpu::SubmissionCapture& c, size_t offset = SIZE_MAX) {
    try { (void)plan_scoped_compute_queue(c); }
    catch (const gpu::Error& e) {
        if (offset != SIZE_MAX)
            check(e.offset == offset && e.operation == c.commands.words.at(offset));
        return;
    }
    throw std::runtime_error("unexpected_success");
}

static void generated() {
    auto c = sample();
    check(scoped_queue_work(c,false)==ScopedQueueWork::compute_dispatch);
    const auto p = plan_scoped_compute_queue(c);
    const auto& s = p.effects;
    check(p.dispatch.offset == 62 && p.pair == services::Shader::ProgramPair{0x20c,4,0x20d,1} &&
          p.dispatch.threads == std::array<uint32_t,3>{8,4,1} &&
          p.dispatch.resource1 == 5 && p.dispatch.resource2 == 8);
    for (size_t i=0;i<16;++i)
        check(p.dispatch.present[i] == (i<4) && p.dispatch.user[i] == (i<4 ? i+1 : 0));
    check(s.size() == 8 && s[0].timestamp && s[1].kind == SyncStep::wait && s[1].offset == 8 &&
          s[1].length == 16 && s[1].address == 0x100030000ull && s[1].value == 0x200000007ull &&
          s[1].mask == UINT64_MAX && s[2].timestamp && s[2].offset == 24 &&
          s[3].kind == SyncStep::event && s[3].offset == 67 &&
          s[4].kind == SyncStep::acquire && s[4].offset == 69 &&
          s[5].value == 0x600000005ull && s[6].timestamp &&
          s[7].offset == 93 && !s[7].timestamp && !s[7].value);
    auto broken = [&](size_t i,uint32_t value,size_t offset) {
        auto bad = c;
        bad.commands.words.at(i) = value;
        reject(bad,offset);
    };
    broken(2,0x40000000,0); broken(3,0x10010,0); broken(5,1,0);
    broken(8,0xc0027904,8); broken(10,0xc8020000,8); broken(11,0x30001,8);
    broken(12,0xc0079304,8); broken(13,0x14,8); broken(14,0x30001,8);
    broken(18,0,8); broken(19,0,8); broken(20,65536,8); broken(21,0xc0017904,8);
    broken(22,0,8); broken(23,0,8); broken(35,256,32); broken(37,0x111,36);
    broken(45,6,62); broken(48,1,46); broken(51,512,49); broken(52,0,49);
    broken(55,0x24f,54); broken(59,0x242,58); broken(59,0x244,62);
    broken(63,0,62); broken(66,0,62); broken(68,0x410,67);
    broken(71,1,69); broken(76,0,69); broken(79,0x42000000,77);
    broken(96,4,93); broken(97,65536,93); broken(100,1,93);
    auto bad = c;
    bad.queue_id = 1;
    reject(bad,0);
    bad = c;
    bad.commands.words.push_back(0xc0004600);
    reject(bad,101);
    for (size_t n=0; n<c.commands.words.size(); ++n) {
        if (n == 85) continue; // Complete tail containing a single immediate release.
        bad = c;
        bad.commands.words.resize(n);
        reject(bad);
    }
    c.queue_id = compute_end;
    c.commands.words.resize(85);
    check(plan_scoped_compute_queue(c).effects.size() == 6);
}
}
