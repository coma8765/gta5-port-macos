#include "gpu/indexed_compute_image.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed compute image mismatch");
}

using Image = std::array<Word,8>;
constexpr Word header = 0x20000, code = 0x21000, base = 0x40000, input = 0x30000;
constexpr Image volume{base>>8,(11u<<20)|(3u<<30),(15u<<14)|7,0xa0900004,15,0x700000,0,0};
constexpr Image array8{base>>8,(5u<<20)|(3u<<30),(15u<<14)|7,0xd1800204,0,0x700000,0,0};

struct Fixture {
    SubmissionCapture c{}, current{};
    Image reflected;
    IndexedComputeBuffers extra{};

    explicit Fixture(Image image = volume) : reflected(image) {
        Resource h{header,std::vector<uint8_t>(256)};
        auto put = [&](size_t pos, auto value) { std::memcpy(h.bytes.data()+pos,&value,sizeof(value)); };
        put(0,0x34333231u); put(4,0x18u); put(8,header+112); put(16,code);
        put(32,header+96); put(64,256u); put(68,32u); put(92,2u);
        put(96,0x20cu); put(100,code>>8); put(104,0x20du);
        put(112,header+168); put(120,header+192); put(128,header+196);
        put(156,uint16_t{11}); put(158,uint16_t{1}); put(160,uint16_t{1});
        put(178,uint16_t{0xffff}); put(192,uint16_t{0x8000}); put(196,uint16_t{4});
        c.resources = {std::move(h),{code,std::vector<uint8_t>(32)},
                       {input,std::vector<uint8_t>(32)},{base,std::vector<uint8_t>(65536)}};
        c.commands.address = 0x10000;
        auto& w = c.commands.words;
        w = {0xc0027600,0x20c,code>>8,0, 0xc0017600,0x213,12u<<1,
             0xc00c7600,0x240,input,4u<<16,8,0x14204};
        w.insert(w.end(),image.begin(),image.end());
        w.insert(w.end(),{0xc0031500,1,1,1,0x41});
        current = c;
        current.resources.back().bytes[0] = 42;
    }

    IndexedComputeImage resolve() const {
        std::vector<Snapshot> memory;
        for (const auto& r : current.resources) memory.push_back({r.address,r.bytes});
        const auto queue = CommandReducer{}.reduce_indexed({c.commands.words,memory},c.commands.address);
        const auto& grid = std::get<GridStep>(queue.steps.at(0));
        const IndexedComputeAccess access{{input,4u<<16,8,0x14204},true,false};
        auto buffers = resolve_indexed_compute_buffers(c,grid,memory,std::span(&access,1));
        buffers.writes = extra.writes;
        return resolve_indexed_compute_image(c,grid,memory,buffers,reflected);
    }
};

void reject(std::string_view reason, auto change) {
    Fixture f;
    change(f);
    const auto before = f.current;
    try { (void)f.resolve(); }
    catch (const Error& e) { check(reason == e.reason && f.current == before); return; }
    throw std::runtime_error("unverified image accepted");
}
}

int main() {
    Fixture f;
    const auto v = f.resolve();
    check(v.volume && v.range.address == base && v.range.bytes == 65536 && v.bytes[0] == 42);
    check(v.width == 32 && v.height == 16 && v.depth == 16 && v.texel_bytes == 2);
    check(v.offset(1,1,1) == 14 && f.c.resources.back().bytes[0] == 0);
    for (Word format : {5u,22u}) {
        auto d = array8;
        d[1] = (format<<20)|(3u<<30);
        Fixture a(d);
        const auto view = a.resolve();
        check(!view.volume && view.width == 32 && view.height == 16 && view.depth == 1);
        check(view.texel_bytes == (format == 5 ? 1u : 4u) && view.offset(1,1,0) == 3*view.texel_bytes);
        bool rejected = false;
        try { (void)view.offset(0,0,1); } catch (const Error&) { rejected = true; }
        check(rejected);
    }
    for (size_t i = 0; i < 8; ++i)
        reject("unverified_indexed_compute_image",[&](auto& x) { x.reflected[i] ^= 1; });
    reject("invalid_indexed_compute_users",[](auto& x) { x.c.commands.words[6] = 11u<<1; });
    reject("indexed_write_extent_mismatch",[](auto& x) { x.c.resources.back().bytes.pop_back(); });
    reject("indexed_write_extent_mismatch",[](auto& x) { x.current.resources.back().bytes.push_back(0); });
    reject("overlapping_snapshot",[](auto& x) { x.current.resources.push_back({base+8,{1}}); });
    reject("indexed_compute_image_alias",[](auto& x) { x.c.commands.address = base+32; });
    reject("indexed_compute_image_alias",[](auto& x) { x.extra.writes.push_back({base-4,8}); });
    reject("indexed_compute_image_alias",[](auto& x) { x.reflected[0] = x.c.commands.words[13] = input>>8; });
    reject("indexed_compute_image_alias",[](auto& x) { x.reflected[0] = x.c.commands.words[13] = header>>8; });
    reject("changed_indexed_shader",[](auto& x) { x.current.resources[1].bytes[0] = 1; });
    reject("unsupported_scoped_volume_layout",[](auto& x) { x.reflected[7] = x.c.commands.words[20] = 1; });
}
