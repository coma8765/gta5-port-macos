// Offline generated binding checks. Build with the archive_pixel_test flags.
#include "archive_pixel.hpp"
#include "archive_program.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("SMEM mismatch at line " + std::to_string(site.line()));
}

static std::span<const uint8_t> bytes(const auto& data) {
    return {reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)};
}

static void program_reads() {
    const std::array<Word,5> code{0xbe801f00,0x800000ff,256,0x82010180,0xbf810000};
    const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code);
    std::array<Word,133> allocation{};
    std::copy(code.begin(),code.end(),allocation.begin()+64);
    auto reject = [](auto run) {
        try { run(); } catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid program evidence");
    };
    for (uint64_t entry : {0x200001000ull,0xffffff00ull}) {
        const Snapshot memory[]{{entry-256,bytes(allocation)}};
        auto pc = program_pc(entry,program,0,memory,"test");
        check(pc.address == entry+4);
        ProgramAdd add{pc,0,4};
        check(add.match(program.instructions.at(1)) && add.carry == (entry == 0xffffff00ull));
        check(add.match(program.instructions.at(2)) && add.pointer.address == entry+260);
        ScalarMemory sm(0);
        sm.program_pair(0,add.pointer);
        std::vector<Read> reads;
        std::string args;
        reject([&]{ sm.load(reads,args,false,0,4,4,4); }); // crosses end by a word
        sm.load(reads,args,false,0,4,4,0);
        sm.wait();
        const auto bound = archive_graphics::bind(reads,{},memory);
        check(bound.size() == 1 && bound.front().data.data() == memory[0].data.data()+516);
        sm.invalidate(1);
        reject([&]{ sm.load(reads,args,false,0,4,4,0); });
        const Snapshot alias[]{memory[0],{entry+4,bytes(code).first(4)}};
        reject([&]{ program_pc(entry,program,0,alias,"test"); });
        reject([&]{ program_pc(entry-256,program,0,memory,"test"); });
        reject([&]{ program_pc(entry,program,16,memory,"test"); });
        reject([&]{ program_pc(entry,program,0,{},"test"); });
        allocation[65] ^= 1;
        reject([&]{ program_pc(entry,program,0,memory,"test"); });
        allocation[65] ^= 1;
    }
    ProgramAdd overflow{{(1ull<<48)-252,0,0},0,4};
    check(overflow.match(program.instructions.at(1)));
    reject([&]{ overflow.match(program.instructions.at(2)); });
}

static void guarded_reload() {
    using Code = std::vector<Word>;
    constexpr Word wait = 0xbf8cc07f;
    const Code code{
        0xf4080800,0xfa000010,wait,             // s32:35 from s0:1 + 16
        0x7e000220,0x7c080080,                 // v0 = s32, compare into VCC
        0xbe98246a,0xbf880004,                 // save EXEC in s24:25, skip if empty
        0xf4080a00,0xfa000010,wait,0x7e00022b, // reload s40:43, v0 = s43
        0xbefe0418,0xf800180f,0,0xbf810000};
    auto lower = [](const Code& c) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(c));
    };
    const auto stage = lower(code);
    check(stage.reads.size() == 2 && stage.reads[0].slot == stage.reads[1].slot);
    check(stage.source.contains("join44") && stage.source.contains("b0[3]"));
    std::array<Word,4> data{};
    const Snapshot memory[]{{0x1010,bytes(data)}};
    const Word users[]{0x1000,0};
    check(archive_graphics::bind(stage.reads,users,memory).size() == 1);
    std::array<Word,4> replacement{};
    const Snapshot moved[]{{0x2010,bytes(replacement)}};
    const Word new_users[]{0x2000,0};
    const auto rebound = archive_graphics::bind(stage.reads,new_users,moved);
    check(rebound.size() == 1 && rebound.front().data.data() == bytes(replacement).data());
    const Word wrong[]{0,0};
    try { archive_graphics::bind(stage.reads,wrong,memory); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "invalid_scalar_pointer"); }

    auto reject = [&](Code bad, unsigned pc) {
        try { lower(bad); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte " + std::to_string(pc))) throw;
            return;
        }
        throw std::runtime_error("accepted unsafe guarded reload");
    };
    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
             {7,0xf4080a01}, // another pointer
             {8,0xfa000014}, // overlapping but different range
             {9,wait | 0x100}, // no lgkmcnt(0)
             {7,0xf4080600}}) { // overwrites saved EXEC
        auto bad = code;
        bad[index] = value;
        reject(bad,28);
    }
    auto bad = code;
    bad.insert(bad.begin()+5,0xbe810380); // replace high pointer word
    reject(bad,32);
    bad = code;
    bad.insert(bad.begin()+5,{0xf4080c00,0xfa000000}); // pending before branch
    reject(bad,36);
    bad = code;
    bad.insert(bad.begin()+12,0x7e000228); // no s40 definition on bypass
    reject(bad,48);
    bad[12] = 0x7e000221; // waited s33 from before EXECZ survives the join
    check(lower(bad).source.contains("b0[1]"));

    bad = code;
    bad.insert(bad.begin()+5,{0xbe9a246a,0xbf880007}); // nested unresolved EXECZ
    bad.insert(bad.begin()+14,0xbefe041a);
    reject(bad,36);

    auto known = code;
    known[5] = 0xbe982480; // EXEC &= 0
    known[7] = 0xf4080a01; // absent s2:3
    const auto skipped = lower(known);
    check(skipped.reads.size() == 1 && archive_graphics::bind(skipped.reads,users,memory).size() == 1);
    known[5] = 0xbe98247e; // EXEC &= EXEC
    check(lower(known).reads.size() == 2);
    known[5] = 0xbe982480;
    known.erase(known.begin()+6); // empty lanes alone cannot suppress scalar work
    check(lower(known).reads.size() == 2);
}

static void guarded_child_ranges() {
    constexpr Word wait = 0xbf8cc07f;
    const std::vector<Word> code{
        0xf4080800,0xfa000000,wait, // s32:35 = descriptor at s0:1
        0xf4280910,0xfa000010,wait, // s36:39 = child bytes [16,32)
        0x7e000224,0x7c080080,      // v0 = s36, compare into VCC
        0xbe98246a,0xbf880007,      // save EXEC, skip to restore if empty
        0xf4080a00,0xfa000000,wait, // s40:43 = same descriptor
        0xf4280b14,0xfa000000,wait, // s44:47 = child bytes [0,16)
        0x7e00022c,0xbefe0418,0xf800180f,0,0xbf810000};
    auto lower = [](const auto& c) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(c));
    };
    // An indirect binding covers exactly its requested bytes. Neither
    // adjacency nor partial overlap proves ownership of the whole child.
    for (Word offset : {0u,4u,28u,32u}) {
        auto unknown = code;
        unknown[14] |= offset;
        try { lower(unknown); check(false); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains("unproven pixel scalar read path at byte 52"));
        }
    }

    const Word users[]{0x1000,0};
    const std::array<Word,4> descriptor{0x2000,16u<<16,2,0x4dfac};
    const std::array<Word,8> data{1,2,3,4,5,6,7,8};
    const Snapshot partial[]{{0x1000,bytes(descriptor)},{0x2010,bytes(data).last(16)}};
    auto empty = code;
    empty[8] = 0xbe982480;
    empty.insert(empty.begin()+18,0x7e000225); // earlier s37 survives the skip
    const auto skipped = lower(empty);
    check(skipped.reads.size() == 2 && skipped.source.contains("b1[1]"));
    check(archive_graphics::bind(skipped.reads,users,partial).size() == 2);

    auto active = code;
    active[8] = 0xbe98247e;
    const auto live = lower(active);
    check(live.reads.size() == 4 && live.reads[3].parent == 2 &&
          live.reads[3].slot != live.reads[1].slot);
    try { archive_graphics::bind(live.reads,users,partial); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
    const Snapshot full[]{partial[0],{0x2000,bytes(data)}};
    check(archive_graphics::bind(live.reads,users,full).size() == 3);
    active[15] |= 0x100; // descriptor wait cannot retire its later child
    try { lower(active); check(false); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()).contains("scalar dataflow at byte 64"));
    }
}

int main() {
    guarded_child_ranges();
    guarded_reload();
    program_reads();
    // Read the index through VCC, scale it, then reuse the offset register.
    // The second buffer load overwrites its own descriptor.
    constexpr Word wait = 0xbf8cc07f;
    std::array<Word,16> table{};
    for (unsigned j = 0; j < table.size(); ++j) table[j] = 0xabc00000 + j;
    std::array<Word,1> index{3};
    const std::array<Word,8> users{0x1000,16<<16,1,0x4dfac,0x2000,16<<16,4,0x4dfac};
    const Snapshot memory[]{{0x1000,bytes(index)},{0x2000,bytes(table)}};
    for (unsigned reg : {9u,106u,107u}) {
        const Word code[]{
            0xf4200000 | 106<<6, 0xfa000000, wait,
            0x9300906a | reg<<16, // mul by 16
            0x81008400 | reg<<16 | reg, // add 4
            0xf4280302, reg<<25 | 0x1ffffc, wait, // displacement -4
            0xbe800380 | reg<<16, // reset offset to zero
            0xf4280102, reg<<25 | 16, wait,
            0x7e00020c,0xf800180f,0,0xbf810000};
        const auto stage = pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
        const auto& reads = stage.reads;
        check(reads.size() == 3 && reads[1].slot != reads[2].slot);
        for (index[0] = 1; index[0] <= 3; ++index[0]) {
            const auto bound = archive_graphics::bind(reads,users,memory);
            for (int n : {1,2}) {
                const auto expected = n == 1 ? index[0]*16 : 16;
                const auto slot = std::ranges::find(bound,reads[n].slot,&Bound::slot);
                check(slot != bound.end() && slot->data.size() == 16);
                check(slot->data.data() == bytes(table).data()+expected);
                auto words = descriptor<4>({n,0},reads,bound,users);
                for (unsigned j = 0; j < 4; ++j) check(words[j] == table[expected/4+j]);
            }
        }
    }

    // A raw table supplies the indirect descriptor. Overwrite both the
    // descriptor registers and offset after issuing the dependent load.
    ScalarMemory sm(8);
    std::vector<Read> reads;
    std::string args;
    sm.load(reads,args,false,8,20,4,0);
    sm.wait();
    sm.load(reads,args,true,20,20,4,4,10);
    sm.invalidate(10);
    sm.wait();
    std::array<Word,3> root{0x3000,0,44};
    const auto view = bytes(users).last(16);
    const Snapshot indirect[]{{0x3000,view},memory[1]};
    const auto bound = archive_graphics::bind(reads,root,indirect);
    check(descriptor<4>(sm.reference(20,4),reads,bound,root)[3] == table.back());
    auto reject = [&](Word offset, std::span<const Snapshot> snapshots, std::string_view reason) {
        root[2] = offset;
        try { (void)archive_graphics::bind(reads,root,snapshots); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid offset or descriptor");
    };
    reject(42,indirect,"unaligned_buffer");
    reject(48,indirect,"buffer_bounds");
    reject(0xfffffff8,indirect,"scalar_offset_overflow");
    reject(0xfffffffc,indirect,"scalar_offset_overflow");
    const Snapshot split[]{{0x3000,view.first(8)},{0x3008,view.last(8)},memory[1]};
    reject(44,split,"missing_range");
    const Snapshot short_table[]{indirect[0],{0x2000,bytes(table).first(63)}};
    reject(44,short_table,"missing_range");
}
