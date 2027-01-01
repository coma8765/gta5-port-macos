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

int main() {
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
