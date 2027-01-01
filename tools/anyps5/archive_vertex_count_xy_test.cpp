#include "archive_vertex.hpp"
#include <source_location>
using namespace archive_graphics;
using namespace ps5::gpu;

static void require(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("count XY mismatch at " + std::to_string(site.line()));
}

static void exercise(bool outstanding) {
    constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    WordBuffer shader{0x8000,{
        0x8710ff03,255,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
        0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1,
        0xbec803ff,0xfac,0xbec90380,0x7e000305,
        0xf408000a,0xfa000000,lgkm, // common XYZW descriptor
        outstanding ? 0xbe860380u : 0xbe850380u,
        outstanding ? 0xf4200106u : 0xf4200186u,0xfa000000,lgkm,
        outstanding ? 0xbf088004u : 0xbf088006u,
        0xe00c2000,outstanding ? 0x06000000u : 0x05000900u}};
    auto& code = shader.words;
    const auto compare = code.size()-3;
    if (!outstanding) code.push_back(vm);
    auto add = [&](std::initializer_list<Word> seq) { code.insert(code.end(),seq); };
    const auto branch = code.size();
    add({0xbf840000,outstanding ? 0x7e100c04u : 0x7e000c06u});
    if (outstanding) add({0x92009788,0x7e0a0d05,vm});
    add({0xf4241a8c,0xfa000050,lgkm,
         0x7c080af9,0x06868080,0x7c0810f9,0x06868280,
         outstanding ? 0x4a061105u : 0x4a001105u});
    const auto direct = code.size();
    add({0xe0042000,outstanding ? 0x80020303u : 0x80020000u,vm});
    if (outstanding) add({0x081008f2,0x080a06f2,0xd5010004,0xa1104,0xd5010003,0x20b03});
    else add({0x080802f2,0x080400f2,0xd5010005,0x20901,0xd5010004,0xa0500});
    const auto jump = code.size();
    code[branch] |= jump-branch;
    code.push_back(0xbf820000);
    // Build a table offset from bits 0..4, byte bias from bits 14..25
    // and the final format from the selected high field and 12-bit slice.
    if (!outstanding) add({0x7c080af9,0x06868480,0x7c0810f9,0x06868680});
    const Word r = outstanding ? 4 : 8, f = r+2;
    const auto field = code.size();
    add({0xf400000f | r<<6,0xfa000010,lgkm,
         0x9380ff00 | (r+1)<<16 | r,0xc000e,0x93eaff00 | r,0x1001a,
         0x876b9f00 | r,0xbf066a80,0x8580807e,0x8f6a846b});
    if (outstanding) code.push_back(vm);
    add({outstanding ? 0xd5010003u : 0xd5010000u,0x20b08,
         0xf408000e,0xd4000000,lgkm,0x876bff03,0xfff80000,
         0x9380ff00 | f<<16 | r,0x70007,0x8f6a8c00 | f,0x8800006b | (r+3)<<16 | 106<<8,
         0x93eaff00 | r,0x20005,0x98eaff6a,0xc0000,0x94ea6a48,
         0x886a6a00 | (r+3),0xbf068000 | f,0x85036a03});
    const auto other = code.size();
    add({0xe0042000,outstanding ? 0x05000303u : 0x09000400u});
    if (!outstanding) add({vm,0x08020af2,0x080008f2,0xd5010001,0x120305,0xd5010000,0x1a0104});
    const auto join = code.size();
    code[jump] |= join-jump-1;
    if (outstanding) add({0xf4201006,0xfa000000,0xbf8c0070});
    const Word result = outstanding ? 0x04030403 : 0x05040504;
    add({0xf80008cf,result,0xbf810000});

    std::array<Word,24> users{};
    auto desc = [](Word address, Word stride, Word count, Word control = 0x4dfac) {
        return std::array<Word,4>{address,stride<<16,count,control};
    };
    std::ranges::copy(desc(0x1000,16,1),users.begin()+4);
    users[12] = 0x2000;
    auto common = desc(0x3000,16,2), table = desc(0x6000,24,2,0x14204);
    Word count = 0, packed = 1 | (0x4d<<7) | (8<<14);
    std::array<uint8_t,32> shared{}, rgba{};
    std::array<uint8_t,48> biased{};
    std::array<uint8_t,88> prefix{};
    auto bytes = [](const auto& value) {
        return std::span(reinterpret_cast<const uint8_t*>(&value),sizeof(value));
    };
    std::vector<Snapshot> memory{{0x1000,bytes(count)},{0x2000,bytes(common)},{0x3000,shared}};
    auto select = [&](bool active) {
        memory.resize(3);
        std::ranges::fill(std::span(users).first(4),0);
        std::ranges::fill(std::span(users).subspan(16),0);
        if (active) {
            std::ranges::copy(desc(0x4000,16,2),users.begin());
            std::ranges::copy(desc(0x5000,16,6),users.begin()+16);
            memory.push_back({0x4000,rgba});
            memory.push_back({0x5000,prefix});
        } else {
            users[20] = 0x7000;
            users[22] = 0x7100;
            memory.push_back({0x7110,bytes(packed)});
            memory.push_back({0x7010,bytes(table)});
            memory.push_back({0x6000,biased});
        }
    };
    std::vector<Read> saved;
    size_t slots = 0;
    auto run = [&](unsigned shift = 0) {
        VertexState draw{.base=shader.address,.users=users,.memory=memory,.vertex_count=2};
        draw.with_linked_pairs(shader,[&](const MetalStage& stage, std::span<const Bound> bound) {
            require(stage.buffers.size()==2);
            saved = stage.reads;
            slots = bound.size();
            require(std::ranges::count_if(saved,[](const Read& r) { return bool(r.predicate); }) == 1);
            require(std::ranges::any_of(saved,[&](const Read& r) {
                return r.predicate && r.predicate->op == ScalarCompare::direct_u32_gt_zero &&
                       r.predicate->expected == bool(count) && !r.predicate->word &&
                       r.prefix() && r.sgpr == 4 && !r.offset && r.bytes == 4;
            }));
            const auto& common_view = stage.buffers.front();
            const auto original = descriptor<4>(common_view.descriptor,stage.reads,bound,users);
            require(indexed_view(common_view,original,memory,stage.reads,bound,users).address==0x3000);
            const auto& xy = stage.buffers.back();
            require(xy.formatted_words==2 && xy.extent==8 && !xy.formatted_offset);
            const auto words = descriptor<4>(xy.descriptor,stage.reads,bound,users);
            const auto view = indexed_view(xy,words,memory,stage.reads,bound,users);
            require(words == (count ? desc(0x4000,16,2) : desc(0x6000,24,2)));
            if (count) {
                require(xy.descriptor == DescriptorRef{-1,0} && !xy.base_offset);
            } else {
                require(xy.descriptor.load == -2 && xy.descriptor.computed.size()==4);
                require(xy.base_offset && resolve_word(xy.base_offset,stage.reads,bound,users)==8);
            }
            require(view.address==(count ? 0x4000u : 0x6008u) && view.records==2);
            require(view.bytes.data()==(count ? rgba.data() : biased.data()+8));
            const auto selected = "word"+std::to_string(4*(shift+(count ? direct : other)))+"_";
            const auto skipped = "word"+std::to_string(4*(shift+(count ? other : direct)))+"_";
            require(!stage.source.contains(skipped));
            // Both components must use the same pre-issue index, even on alias.
            const auto x = stage.source.find(selected+"0 = ");
            const auto y = stage.source.find(selected+"1 = ");
            require(x < y && y != std::string::npos);
            const auto start = x+selected.size()+4;
            const auto end = stage.source.find(" < shape1.y",start);
            require(end < y);
            const auto index = stage.source.substr(start,end-start);
            for (unsigned n : {0u,1u})
                require(stage.source.contains(selected+std::to_string(n)+" = "+index+
                    " < shape1.y ? data1["+index+" * shape1.x + "+std::to_string(n)+"u] : 0u;"));
        });
    };
    auto rejects = [](std::string_view reason, auto op) {
        try { op(); }
        catch (const Error& e) { require(reason==e.reason); return; }
        throw std::runtime_error("accepted invalid XY binding");
    };
    auto invalid = [&](unsigned index, Word delta) {
        code.at(index) ^= delta;
        try { run(); }
        catch (const std::runtime_error& e) {
            code[index] ^= delta;
            if (!std::string_view(e.what()).contains("at byte")) throw;
            return;
        }
        throw std::runtime_error("accepted invalid XY edge");
    };
    // Replace the drain with an unrelated scalar move, preserving all PCs.
    auto missing_wait = [&](size_t at) { invalid(at,code.at(at)^0xbeaa0380u); };
    // Insert before the branch so both relative targets stay intact.
    auto intervening = [&](size_t at, std::initializer_list<Word> seq) {
        code.insert(code.begin()+at,seq);
        try { run(); }
        catch (const std::runtime_error& e) {
            code.erase(code.begin()+at,code.begin()+at+seq.size());
            if (!std::string_view(e.what()).contains("at byte")) throw;
            return;
        }
        throw std::runtime_error("accepted stale count or mixed VM queue");
    };
    select(false);
    run();
    const Word overwrite = outstanding ? 0xbe840380u : 0xbe860380u;
    // An earlier SCC writer is harmless when the intact count is compared afresh.
    code.insert(code.begin()+compare,0xbf068080);
    run(1);
    code.erase(code.begin()+compare);
    intervening(compare,{overwrite});
    intervening(branch,{overwrite});
    intervening(branch,{0xbf068080}); // SCC clobber
    intervening(branch,{0xbf068080,code[compare]}); // restored SCC, different capture site
    if (outstanding)
        intervening(compare,{0xe00c2000,0x06001000}); // unrelated outstanding XYZW
    missing_wait(field+2);
    missing_wait(outstanding ? field+11 : other+2);
    invalid(field+1,4);
    invalid(field+(outstanding ? 16 : 15),0x100); // descriptor drain
    run();
    require(archive_graphics::bind(saved,users,memory).size()==slots);
    invalid(direct+2,1); // even a skipped arm must match the proven shape
    table[0] += 0x100;
    rejects("missing_range",run); // cannot reuse the previous computed view
    table[0] -= 0x100;
    packed ^= 1u<<14;
    rejects("buffer_bounds",run);
    packed ^= 1u<<14;
    packed += 4u<<14;
    rejects("buffer_bounds",run);
    packed -= 4u<<14;
    memory.push_back(memory[4]);
    rejects("overlapping_snapshot",run);
    memory.pop_back();
    invalid(field+2,0x100);
    invalid(other,4);
    invalid(other+1,1u<<24);
    if (outstanding) {
        missing_wait(join+2);
        code.insert(code.begin()+join,0x7e200303u); // v16 = v3 before the suffix drain
        try {
            run();
            throw std::runtime_error("accepted unresolved XY at join");
        } catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte " + std::to_string(join*4))) throw;
        }
        code.erase(code.begin()+join);
        invalid(join+2,1); // the VM read is still live at the join
        invalid(field+11,1);
    } else invalid(other+2,1);
    run();
    count=0x80000000u;
    select(true);
    rejects("stale_scalar_predicate",[&] { archive_graphics::bind(saved,users,memory); });
    run();
    count=1;
    require(archive_graphics::bind(saved,users,memory).size()==slots);
    run();
    if (outstanding) {
        code.insert(code.begin()+join,0x7e200303u);
        run(); // the identical join consumer is ready on the direct path
        code.erase(code.begin()+join);
        invalid(branch+4,1); // common VM request on the direct path
        code[join+2] ^= 1; // VM(1) is enough here only because direct XY drained
        run();
        code[join+2] ^= 1;
    }
    missing_wait(direct+2);
    missing_wait(direct-6);
    invalid(direct+1,1); // index must alias the first destination
    invalid(direct-6,0x100); // VCC pair must retire before consumption
    invalid(field+2,0x100); // skipped alternate with a broken wait
    invalid(compare-1,0x100); // count still pending
    invalid(branch,1);
    invalid(jump,1);
    invalid(direct,4);
    invalid(direct+2,1);
    users[1] = 8u<<16;
    rejects("buffer_bounds",run);
    users[1] = 16u<<16;
    users[3] ^= 1;
    rejects("unsupported_buffer_control",run);
    users[3] ^= 1;
    memory[3].data=bytes(rgba).first(31);
    rejects("missing_range",run);
    memory[3].data=rgba;
    memory.push_back(memory[3]);
    rejects("overlapping_snapshot",run);
    memory.pop_back();
    run();
    count=0;
    select(false);
    rejects("stale_scalar_predicate",[&] { archive_graphics::bind(saved,users,memory); });
    run();
}
int main() {
    exercise(false);
    exercise(true);
}
