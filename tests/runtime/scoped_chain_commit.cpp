#include "scoped_chain_commit.hpp"

#include <bit>
#include <cstring>
#include <set>
#include <string>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
using gpu::Word;
constexpr Word base = 0x1000000, descriptor = base + 0x800, cx = base + 0x1000;
constexpr Word indices = base + 0x2000, label = base + 0x3000, predicate = base + 0x4000;
constexpr Word child = base + 0x5000, header = base + 0x6000, code = base + 0x7000;
constexpr Word clear_header = base + 0x8000, clear_code = base + 0x9000, constants = base + 0xa000;
constexpr Word tile = 65536, display = base + tile, mask = base + 2*tile, other = base + 3*tile;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped chain commit at " + std::to_string(line));
}

enum class Draws { adjacent, change_target, split, prepass };

gpu::SubmissionCapture fixture(Draws draws = Draws::adjacent) {
    gpu::SubmissionCapture c{};
    c.origin = gpu::Origin::live;
    c.queue_id = c.sequence = 1;
    c.submit_pc = 0x400000;
    c.commands.address = base;
    auto save = [&](Word address, std::initializer_list<Word> words) {
        gpu::Resource r{address, std::vector<uint8_t>(words.size() * 4)};
        std::memcpy(r.bytes.data(), words.begin(), r.bytes.size());
        c.resources.push_back(std::move(r));
    };
    save(cx, {0x318,display >> 8, 0x390,0, 0x31b,0, 0x31c,0xa828,
              0x31d,0, 0x31e,0x48, 0x3b0,(127 << 14) | 127, 0x3b8,0x4dc6c000,
              0x31f,mask >> 8, 0x398,0, 0x323,0, 0x324,0});
    save(indices, {0x10000,0x20002,0x30001});
    save(label, {0,0});
    save(predicate, {0,0});
    save(child, {0x80000000});
    // Registration belongs to the caller. Only resource identity and immutability matter here.
    save(header, {0x34333231,0x18,0,0,code,0});
    save(code, {0xbf810000});
    c.resources.push_back({display, std::vector<uint8_t>(tile,0x3d)});
    c.resources.push_back({mask, std::vector<uint8_t>(4096)});
    auto& w = c.commands.words;
    auto wait_display = [&] {
        w.insert(w.end(), {0xc0021018,1,0,0, 0xc0039f00,cx,0,0x80000000,12, 0xc0017600,0x8c,7});
    };
    auto draw = [&] {
        w.insert(w.end(), {0xc0002f00,1, 0xc0012600,indices,0, 0xc0001300,6,
                           0xc0017a00,0x20000243,0x400, 0xc0033500,6,0,6,0});
    };
    if (draws == Draws::prepass) {
        // The same generated 8x8 IMAGE_STORE program as gpu.indexed_clear,
        // bound to a complete 128x128 tiled offscreen attachment.
        std::array<Word,80> h{};
        h[0] = 0x34333231; h[1] = 0x18; h[4] = clear_code; h[8] = clear_header+96;
        h[16] = sizeof(h); h[17] = 224; h[23] = 2;
        h[24] = 0x20c; h[25] = clear_code >> 8; h[26] = 0x20d;
        const auto bytes = std::bit_cast<std::array<uint8_t,sizeof(h)>>(h);
        c.resources.push_back({clear_header,{bytes.begin(),bytes.end()}});
        save(clear_code, {0xd7460004,0x0401060c,0xf4280404,0xfa000000,0xd7460005,0x0405060d,
                          0x7e0c020e,0xbf8cc07f,0x7e000210,0x7e020211,0x7e040212,0x7e060213,
                          0xf0200f28,4,0xbf810000});
        c.resources.back().bytes.resize(224);
        save(constants, {0x3f800000,0,0,0x3f800000});
        save(cx + 256, {0x318,other >> 8, 0x390,0, 0x31b,0, 0x31c,0x8828,
                        0x31d,0, 0x31e,0x48, 0x3b0,(127 << 14) | 127, 0x3b8,0x4dc6c000});
        c.resources.push_back({other,std::vector<uint8_t>(tile,0x5a)});
        w = {0xc0067600,0x204,0,0,0,8,8,1, 0xc0027600,0x20c,clear_code >> 8,0,
             0xc0027600,0x212,0x402c0081,0xb98,
             0xc00c7600,0x240,other >> 8,0xc3800000,0x1fc01f,0xd1b00f2e,0,0x700000,0,0,
             constants,0x100000,1,0x4dfac, 0xc0031500,16,16,1,0x41,
             0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0, 0xc0039f00,cx+256,0,0x80000000,8};
        draw();
        w.insert(w.end(), {0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
        wait_display();
    } else {
        wait_display();
        draw();
    }
    if (draws == Draws::change_target) {
        save(cx + 256, {0x318,other >> 8});
        c.resources.push_back({other, std::vector<uint8_t>(tile)});
        w.insert(w.end(), {0xc0039f00,cx + 256,0,0x80000000,1});
    }
    if (draws == Draws::split)
        w.insert(w.end(), {0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    draw();
    w.insert(w.end(), {0xc0017600,0xc,23,
                       0xc0022000,0x31100,predicate,0, 0xc0023f01,child,0,0x0f200001,
                       0xc0022000,0x1100,0,0, 0xc004105c,1,0,1,17,0,
                       0xc0064900,0x528,0x42000000,label,0,9,0,0});
    return c;
}
}

int main() try {
    constexpr Word slot = 0x100000;
    auto engine = cpu::unicorn();
    engine->map(slot,16384,6);
    engine->protect_data(slot,16384,6);
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(base)));
    services::ScopedMap mappings;
    services::ScopedVm vm;
    auto all = [](uint64_t,uint64_t) { return true; };
    check(!mappings.map(*engine,{.rdi=slot,.rsi=4*tile,.rdx=0x32,.rcx=0x10},all,all));
    auto install = [&](const gpu::SubmissionCapture& c, bool guarded = true, size_t count = 2) {
        const auto& w = c.commands.words;
        engine->write(base,{reinterpret_cast<const uint8_t*>(w.data()),w.size()*4});
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : c.resources) {
            engine->write(r.address,r.bytes);
            memory.push_back({r.address,r.bytes});
        }
        auto plan = gpu::plan_indexed_segments({w,memory},base);
        check(plan.segments.size() == 1 && plan.draws == count && plan.wait && plan.flip &&
              bool(plan.before_flip) == guarded);
        if (guarded) check(plan.before_flip->predicate == predicate && plan.before_flip->child == child);
        return plan;
    };
    auto snapshot = [&] {
        std::vector<uint8_t> bytes(4*tile);
        engine->read(base,bytes);
        return bytes;
    };
    ScopedQueueRegisters regs{};
    std::set<gpu::Address> programs{header,code};
    std::vector<gpu::Resource> writes{{display,std::vector<uint8_t>(tile,0x78)},
                                      {mask,std::vector<uint8_t>(4096,0xff)}};
    auto commit = [&](const auto& c, const auto& plan) {
        return commit_scoped_chain(*engine,mappings,vm,regs,c,plan,writes,programs,descriptor,
                                   [] { return uint64_t{123}; },display);
    };
    auto reject = [&](const auto& c, const auto& plan, std::string_view reason) {
        const auto before = snapshot();
        try { commit(c,plan); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && before == snapshot() &&
                  !regs.vertex_present[0] && !regs.pixel_present[0]);
            return;
        }
        throw std::runtime_error("invalid scoped chain accepted");
    };
    constexpr auto invalid = "invalid_scoped_indexed_chain";
    for (auto draws : {Draws::change_target,Draws::split}) {
        const auto bad = fixture(draws);
        reject(bad,install(bad),invalid);
    }
    auto enabled = fixture();
    std::ranges::find(enabled.resources,predicate,&gpu::Resource::address)->bytes.back() = 1;
    reject(enabled,install(enabled),invalid);

    const auto c = fixture();
    const auto plan = install(c);
    auto expected = snapshot();
    for (auto address : {display,mask,label,predicate,child}) {
        programs.insert(address);
        reject(c,plan,invalid);
        programs.erase(address);
    }
    // A bad final CMASK byte must prevent publication of the already staged color.
    writes.back().bytes.back() = 0;
    reject(c,plan,invalid);
    writes.back().bytes.back() = 0xff;
    // Even a previously false predicate must still be zero at publication.
    for (auto address : {predicate + 7,indices,child,code,display + tile - 1,mask + 4095}) {
        engine->write(address,std::array<uint8_t,1>{0x99});
        reject(c,plan,"stale_scoped_chain_snapshot");
        engine->write(address,std::span(expected).subspan(address-base,1));
    }
    const auto result = commit(c,plan);
    check(result.interrupt && result.releases == 1 && !result.blank_flip && !result.dma);
    check(regs.vertex_present[0] && regs.vertex[0] == 7 && regs.pixel_present[0] && regs.pixel[0] == 23);
    for (const auto& write : writes)
        std::ranges::copy(write.bytes,expected.begin() + (write.address-base));
    expected[label-base] = 9;
    check(snapshot() == expected && !engine->began_execution());
    auto plain = c;
    auto& words = plain.commands.words;
    auto guard = std::ranges::find(words,0xc0022000u);
    check(guard != words.end() && words.end()-guard >= 12);
    words.erase(guard,guard+12);
    const auto plain_plan = install(plain,false);
    check(commit(plain,plain_plan).interrupt);

    // A prepass does not require a jump to another command buffer.
    regs = {};
    programs.insert({clear_header,clear_code});
    writes.insert(writes.begin(),gpu::Resource{other,std::vector<uint8_t>(tile,0x9a)});
    const auto prepass = fixture(Draws::prepass);
    auto unsynchronized = prepass;
    auto& commands = unsynchronized.commands.words;
    const auto acquire = std::ranges::find(commands,0xc0065800u);
    check(commands.end() - acquire >= 8);
    commands.erase(acquire,acquire+8);
    reject(unsynchronized,install(unsynchronized),invalid);
    const auto mixed = install(prepass);
    const auto& steps = mixed.segments.front().queue.steps;
    check(steps.size() == 6 && std::holds_alternative<gpu::GridStep>(steps[0]) &&
          std::get<gpu::IndexedDrawStep>(steps[2]).indices.draw_offset < mixed.wait->offset &&
          std::get<gpu::IndexedDrawStep>(steps[4]).indices.draw_offset > mixed.wait->offset);
    expected = snapshot();
    writes.back().bytes.back() = 0;
    reject(prepass,mixed,invalid);
    writes.back().bytes.back() = 0xff;
    const auto complete = commit(prepass,mixed);
    check(complete.interrupt && complete.acquires == 2 && complete.releases == 1 && !complete.dma);
    check(regs.present[0] && regs.words[0] == other >> 8 &&
          regs.vertex_present[0] && regs.vertex[0] == 7 && regs.pixel_present[0] && regs.pixel[0] == 23);
    for (const auto& write : writes)
        std::ranges::copy(write.bytes,expected.begin() + (write.address-base));
    expected[label-base] = 9;
    check(snapshot() == expected && !engine->began_execution());

    // Keep the prepass grid but move the entire draw batch after the wait.
    // No earlier draw can supersede its independently encoded red clear.
    regs = {};
    auto preclear = prepass;
    auto& batch = preclear.commands.words;
    const auto grid = std::get<gpu::GridStep>(steps.front()).offset;
    batch.resize(grid+5);
    batch.insert(batch.end(),{0xc0004600,0x407,0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    const auto prefix = batch.size();
    batch.insert(batch.end(),c.commands.words.begin(),c.commands.words.end());
    check(preclear_indexed_display(batch) && !preclear_indexed_display(prepass.commands.words));
    auto& pixels = writes.front().bytes;
    for (size_t i=0; i<pixels.size(); ++i) pixels[i] = i%4 >= 2 ? 255 : 0;
    const auto clear_plan = install(preclear);
    const auto& sequence = clear_plan.segments.front().queue.steps;
    check(sequence.size() == 6 && clear_plan.wait->offset == prefix &&
          std::get<gpu::IndexedDrawStep>(sequence[3]).indices.draw_offset > prefix &&
          std::get<gpu::IndexedDrawStep>(sequence[4]).indices.draw_offset > prefix);
    pixels.back() ^= 1;
    reject(preclear,clear_plan,invalid);
    pixels.back() ^= 1;
    for (auto addr : {clear_header,clear_code}) {
        programs.erase(addr);
        reject(preclear,clear_plan,invalid);
        programs.insert(addr);
    }
    auto forged = clear_plan;
    --std::get<gpu::GridStep>(forged.segments.front().queue.steps.front()).x;
    reject(preclear,forged,invalid);
    engine->write(other+tile-1,std::array<uint8_t,1>{0x99});
    reject(preclear,clear_plan,"stale_scoped_chain_snapshot");
    auto alias = preclear;
    alias.commands.words.at(18) = display>>8;
    std::swap(writes[0].address,writes[1].address);
    reject(alias,install(alias),invalid);
    std::swap(writes[0].address,writes[1].address);
    auto missing = preclear;
    auto& m = missing.commands.words;
    m.erase(m.begin()+prefix-8,m.begin()+prefix);
    check(!preclear_indexed_display(m));
    reject(missing,install(missing),invalid);
    auto partial = preclear;
    --partial.commands.words.at(grid+1);
    const auto partial_plan = install(partial);
    const auto prior = snapshot();
    try { (void)commit(partial,partial_plan); check(false); }
    catch (const gpu::Error& e) {
        check(std::string_view(e.reason) == "invalid_indexed_clear_extent" && e.offset == grid &&
              prior == snapshot() && !regs.present[0] && !regs.vertex_present[0] && !regs.pixel_present[0]);
    }

    auto verify_clear = [&](bool guarded, size_t count) {
        regs = {};
        const auto verified = install(preclear,guarded,count);
        expected = snapshot();
        const auto retired = commit(preclear,verified);
        check(retired.interrupt && retired.acquires == 1 && retired.releases == 1 &&
              !retired.dma && !retired.blank_flip && regs.present[0] && regs.words[0] == (other>>8) &&
              regs.vertex_present[0] && regs.vertex[0] == 7 && regs.pixel_present[0] && regs.pixel[0] == 23);
        for (const auto& write : writes)
            std::ranges::copy(write.bytes,expected.begin()+(write.address-base));
        expected[label-base] = 9;
        check(snapshot() == expected && !engine->began_execution());
    };
    verify_clear(true,2);
    batch.resize(prefix);
    batch.insert(batch.end(),words.begin(),words.end());
    const auto last = std::get<gpu::IndexedDrawStep>(sequence[4]).indices.draw_offset;
    batch.erase(batch.begin()+last-10,batch.begin()+last+5);
    check(preclear_indexed_display(batch));
    verify_clear(false,1);

    // A flush with writeback requires a fresh, populated indirect SH list.
    batch.at(prefix-1) = 0x103e0;
    check(!preclear_indexed_display(batch));
    const auto user = std::ranges::find(batch,0xc00c7600u);
    check(user != batch.end());
    constexpr Word sh = cx + 512;
    const auto table = batch.insert(user,{0xc0036300,sh,0,0x80000000,0});
    check(!preclear_indexed_display(batch));
    table[4] = 2;
    const auto pair = std::bit_cast<std::array<uint8_t,16>>(std::array<Word,4>{0x20c,clear_code>>8,0x20d,0});
    preclear.resources.push_back({sh,{pair.begin(),pair.end()}});
    check(preclear_indexed_display(batch));
    verify_clear(false,1);
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
