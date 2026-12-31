#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "archive_vector_memory_test.hpp"

using namespace ShaderRecompiler;

static void check_guarded_bindings() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    auto require = [](bool ok) { if (!ok) throw std::runtime_error("guarded read mismatch"); };
    // Generated guarded RAW + BUFFER and an inactive RAW branch.
    const Word active[]{0xbe8c247e, 0xbf880005, 0xf4080100, 0xfa000010, 0xbf8cc07f, 0xf4240202,
        0xfa000008, 0xbefe040c, 0xbf8cc07f, 0x7e000208, 0xf800180f, 0x0, 0xbf810000};
    const Word skipped[]{0x7e000280, 0xbe8c2480, 0xbf880002, 0xf4080100, 0xfa000010, 0xbefe040c,
        0xf800180f, 0x0, 0xbf810000};
    const auto off = pixel_msl(RdnaInstructionDecoder{}.Decode(skipped));
    require(off.reads.empty() && archive_graphics::bind(off.reads,{},{}).empty());
    const auto on = pixel_msl(RdnaInstructionDecoder{}.Decode(active));
    require(on.reads.size() == 2 && on.reads[1].parent == 0 && on.reads[1].bytes == 8);
    const Word user[]{0x1000,0};
    const Word table[]{0x2000,16u << 16,1,0x4dfac};
    const uint8_t first[8]{1}, second[8]{2};
    const Snapshot root{0x1010,{reinterpret_cast<const uint8_t*>(table),sizeof(table)}};
    for (auto data : {first,second}) {
        const Snapshot memory[]{root,{0x2008,{data,8}}};
        const auto bound = archive_graphics::bind(on.reads,user,memory);
        require(bound.size() == 2 && bound[1].data.data() == data && bound[1].data.size() == 8);
    }
    auto reject = [&](std::span<const Word> users, std::span<const Snapshot> memory) {
        try { (void)archive_graphics::bind(on.reads,users,memory); }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted incomplete request");
    };
    const Snapshot short_read[]{root,{0x2008,{first,7}}};
    const Snapshot complete[]{root,{0x2008,first}};
    reject({},complete);
    reject(std::span(user).first(1),complete);
    reject(user,{});
    reject(user,short_read);
    const Snapshot short_table[]{{0x1010,root.data.first(15)},{0x2008,first}};
    reject(user,short_table);
}

int main() {
    check_guarded_bindings();
    return archive_graphics::check_vector_bindings();
}
