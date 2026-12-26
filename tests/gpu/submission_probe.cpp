#include "gpu/submission.hpp"
#include "gpu/submission_probe.hpp"
#include <array>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
using namespace ps5::gpu;
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

SubmissionCapture sample() {
    return {Origin::live, 1, 7, 8, {0x1000,{0x44332211,2}}, {0x2000,{3}},
            {0x3000,{4}}, {{0x4000,{5,6}}, {0x5000,{7,8}}}};
}

auto counters(const SubmissionProbe& p) {
    return std::array<uint64_t,9>{p.calls,p.repeats,p.ranges,p.comparisons,p.generated,
                                  p.validation_ns,p.repeated_ns,p.matching_ns,p.overflow};
}

void counts(const SubmissionProbe& p, uint64_t calls, uint64_t repeats, uint64_t ranges,
            uint64_t comparisons, uint64_t generated=0, uint64_t overflow=0) {
    check(p.calls==calls && p.repeats==repeats && p.ranges==ranges &&
          p.comparisons==comparisons && p.generated==generated && p.overflow==overflow,
          "incorrect range accounting");
    // Short scopes may measure zero on a coarse clock.
    check(p.repeated_ns<=p.validation_ns && (repeats || !p.repeated_ns),"repeat timing");
}

void rejects(auto call, std::string_view why, size_t offset, Address address, size_t bytes) {
    try { call(); }
    catch (const Error& e) {
        check(e.reason==why && e.offset==offset && e.address==address && e.bytes==bytes,
              "wrong fault or range");
        return;
    }
    throw std::runtime_error("invalid layout accepted");
}

void isolation() {
    const auto s=sample();
    validate_submission(s);
    SubmissionProbe outer{true};
    validate_submission(s);
    counts(outer,1,0,5,10);
    const auto before=counters(outer);
    {
        SubmissionProbe off{false};
        validate_submission(s);
        validate_submission(s);
        check(counters(off)==std::array<uint64_t,9>{},"disabled observation");
    }
    {
        SubmissionProbe inner{true};
        validate_submission(s);
        validate_submission(s);
        counts(inner,2,1,10,20);
    }
    check(counters(outer)==before,"nested scope leaked");
    validate_ranges({0x1000,8},{0x2000,4},{0x3000,4},
                    std::array<BufferRange,2>{{{0x4000,2},{0x5000,2}}});
    counts(outer,2,1,10,20);
}

void identity() {
    SubmissionProbe p{true};
    const auto initial=sample();
    validate_submission(initial);
    auto change=[&](auto edit) {
        auto copy=initial;
        edit(copy);
        validate_submission(copy);
        check(!p.repeats,"different layout matched");
    };
    change([](auto& s){ s.commands.address+=4; });
    change([](auto& s){ s.vertex.words.push_back(0); });
    change([](auto& s){ s.fragment.address+=4; });
    change([](auto& s){ s.resources.back().address++; });
    change([](auto& s){ s.resources.back().bytes.push_back(0); });
    change([](auto& s){ std::swap(s.resources[0],s.resources[1]); });
    change([](auto& s){ s.resources.pop_back(); });
    change([](auto& s){ s.vertex={}; });
    change([](auto& s){ s.fragment={}; });
    counts(p,10,0,7*5+3*4,7*10+3*6);
    auto other=initial;
    other.commands.words[0]^=1;
    other.resources.back().bytes[1]^=1;
    validate_submission(other);
    validate_submission(initial);
    counts(p,12,2,57,108);
}

void failures() {
    SubmissionProbe p{true};
    auto s=sample();
    validate_submission(s);
    const auto before=counters(p);
    auto run=[&]{ validate_submission(s); };
    s.resources.back().address=0x4001;
    for (int i=0;i<2;++i)
        rejects(run,"overlapping_submission_buffers",98,0x4001,2);
    s.resources.back().address=UINT64_MAX;
    rejects(run,"submission_address_overflow",98,UINT64_MAX,2);
    s.resources.resize(max_submission_resources+1);
    rejects(run,"invalid_submission_resource_count",28,0,0);
    check(counters(p)==before,"failed validation polluted probe");
    s=sample();
    run();
    counts(p,2,1,10,20);
}

void aliases() {
    SubmissionProbe p{true};
    auto s=sample();
    validate_submission(s);
    validate_submission(s,Layout::generated_draw);
    counts(p,2,0,10,11,1);
    s.origin=Origin::generated;
    s.resources[0]={0x1001,{0x22,0x33}};
    auto generated=[&]{ validate_submission(s,Layout::generated_draw); };
    generated();
    generated();
    counts(p,4,0,20,13,3);
    // The range pass still succeeds. A different byte in a same-sized
    // resource must be rejected by the subsequent alias check every time.
    s.resources[0].bytes[1]^=1;
    for (int i=0;i<2;++i) rejects(generated,"snapshot_conflict",6,0x1002,1);
    counts(p,6,0,30,15,5);
    rejects([&]{ validate_submission(s); },"overlapping_submission_buffers",84,0x1001,2);
    s.resources[1].address=0x1002;
    rejects(generated,"overlapping_submission_buffers",98,0x1002,2);
    counts(p,6,0,30,15,5);
}

void capacity() {
    SubmissionProbe p{true};
    constexpr auto n=SubmissionProbe::capacity;
    for (size_t i=0;i<n+1;++i) validate_ranges({4*i,4},{},{},{});
    counts(p,n+1,0,n+1,0,0,1);
    validate_ranges({4*n,4},{},{},{});
    validate_ranges({0,4},{},{},{});
    validate_ranges({4*(n-1),4},{},{},{});
    counts(p,n+4,2,n+4,0,0,2);
}

void maximum() {
    SubmissionProbe p{true};
    std::array<BufferRange,max_submission_resources> resources{};
    for (size_t i=0;i<resources.size();++i) resources[i]={UINT64_MAX-i,1};
    auto run=[&]{ validate_ranges({0,4},{4,4},{8,4},resources); };
    run();
    run();
    constexpr auto n=3+max_submission_resources;
    counts(p,2,1,2*n,n*(n-1));
    resources.back().address=12;
    run();
    counts(p,3,1,3*n,3*n*(n-1)/2);
}
}

int main() try {
    isolation();
    identity();
    failures();
    aliases();
    capacity();
    maximum();
} catch (const std::exception& e) {
    std::fprintf(stderr,"submission_probe %s\n",e.what());
    return 1;
} catch (const ps5::gpu::Error& e) {
    std::fprintf(stderr,"submission_probe unexpected %s\n",e.reason);
    return 1;
}
