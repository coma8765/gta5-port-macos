#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("second descriptor mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (message.contains(reason) && (message.ends_with(where) || message.contains(where+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted an unproven second descriptor");
}

int main() {
    constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    // Both arms use the high sampler. Only the first also needs the
    // low sampler. Leave the first sample outstanding across that load.
    const Code mixed{
        0xbefc031e,0xbe9e047e,0xbefe0a7e,
        0xc8100000,0xc8140100,0xc8110001,0xc8150101,
        0x7c020880,0xbe98246a,0xbf88000c,0x7e060280,
        0xf408000e,0xfa000010,lgkm,0xf09c0108,0x40004,
        0xf408010e,0xfa000000,lgkm,0xf09c0108,0x220204,vm,
        0x8afe7e18,0xbf880005,
        0xf408000e,0xfa000010,lgkm,0xf09c0108,0x40004,
        0xbefe0418,vm,0xbefe041e,0xf800180f,0,0xbf810000};
    constexpr auto unknown = "unproven pixel scalar read path";
    reject(mixed,64,unknown);

    auto shared = mixed;
    shared.erase(shared.begin()+16,shared.begin()+21);
    shared[9] -= 5;
    const auto both = lower(shared);
    check(both.samples.size() == 2 && both.reads.size() == 2 &&
          both.reads[0].slot == both.reads[1].slot && both.reads[0].offset == 16);

    auto fixed = mixed;
    ++fixed[23];
    fixed.insert(fixed.begin()+29,vm); // drain before the known-path join
    fixed[8] = 0xbe982480;
    const auto skip = lower(fixed);
    check(skip.reads.size() == 1 && skip.samples.size() == 1 &&
          skip.reads[0].offset == 16 && skip.samples[0] == Sample{{-1,16},{0,0}});
    fixed[8] = 0xbe98247e;
    const auto live = lower(fixed);
    check(live.reads.size() == 2 && live.samples.size() == 2 &&
          live.samples[0] == Sample{{-1,16},{0,0}} && live.samples[1] == Sample{{-1,8},{1,0}});
    check(live.reads[0].slot != live.reads[1].slot);
    for (unsigned n : {0u,1u}) {
        const auto& r = live.reads[n];
        check(r.raw && r.parent == -1 && r.sgpr == 28 && r.offset == (n ? 0 : 16) && r.bytes == 16);
    }

    std::array<Word,30> users{};
    users[28] = 0x1000;
    std::array<uint8_t,16> high{}, low{};
    Snapshot memory[]{{0x1010,high},{0x1000,low}};
    auto mandatory = std::span(memory).first(1);
    check(archive_graphics::bind(skip.reads,users,mandatory).size() == 1);
    check(archive_graphics::bind(both.reads,users,mandatory).size() == 1);
    auto missing = [&](std::span<const Snapshot> available) {
        try { archive_graphics::bind(live.reads,users,available); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("accepted an incomplete sampler");
    };
    missing(mandatory);
    memory[1].data = std::span(low).first(15);
    missing(memory);
    memory[1].data = low;
    const auto bound = archive_graphics::bind(live.reads,users,memory);
    check(bound.size() == 2);
    const auto second = std::ranges::find(bound,live.reads[1].slot,&Bound::slot);
    check(second != bound.end() && second->data.data() == low.data() && second->data.size() == 16);
    users[28] += 0x1000;
    memory[0].address += 0x1000;
    check(archive_graphics::bind(skip.reads,users,mandatory).size() == 1);
    missing(memory); // stale low sampler at the former pointer

    auto bad = fixed;
    bad[18] |= 0x100;
    reject(bad,76); // earlier LGKM drain cannot retire the second sampler
    bad[8] = 0xbe982480;
    check(lower(bad).reads.size() == 1);
    bad = fixed;
    bad[13] |= 0x100;
    reject(bad,56);

    // vmcnt(1) permits the older result alone. A read of the newer
    // result needs vmcnt(0), independently of both scalar waits.
    auto ordered = fixed;
    ordered.insert(ordered.begin()+21,{vm | 1u,0x7e060300});
    ordered[9] += 2;
    check(lower(ordered).samples.size() == 2);
    ordered[22] = 0x7e060302;
    reject(ordered,88);
    ordered[21] = vm;
    check(lower(ordered).samples.size() == 2);
}
