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

void fails(std::string_view why, auto operation) {
    try { operation(); }
    catch (const Error& e) { check(e.reason == why); return; }
    throw std::runtime_error("invalid storage image accepted");
}

void storage_volume() {
    constexpr Address keys = 0x100080000ull;
    // Eight by eight, two thin slices. Use high address bits in both planes.
    constexpr Address addr = (Address{1} << 40) | base;
    constexpr Image d{base>>8,0xc4700001,0x1c001,0xa1b00fac,1,0x700000,0x6b0000,keys>>16};
    std::vector<uint8_t> color(2*65536,0x93), meta(color.size()/256,0x80);
    std::array memory{Snapshot{addr,color},Snapshot{keys,meta}};
    auto resolve = [&] { return indexed_storage_view(d,memory); };
    const auto image = resolve();
    check(image.range.address == addr && image.volume && image.keys.address == keys &&
          image.keys.bytes == meta.size() && image.width == 8 && image.height == 8 &&
          image.depth == 2 && image.texel_bytes == 8 && image.offset(0,0,1) == 65536+2048);
    auto pixels = indexed_storage_linear(image);
    check(pixels.size() == 1024 && pixels[1] == 0x3c && pixels[7] == 0);
    pixels[512] = 0x41;
    auto writes = indexed_storage_results(image,pixels);
    check(writes.size() == 2 && writes[0].address == addr && writes[1].address == keys);
    check(writes[0].bytes[65536+2048] == 0x41 && writes[0].bytes.back() == 0);
    check(writes[1].bytes == std::vector<uint8_t>(meta.size(),0xff));
    check(color[65536+2048] == 0x93 && meta.front() == 0x80);
    const std::array updated{Snapshot{addr,writes[0].bytes},Snapshot{keys,writes[1].bytes}};
    check(indexed_storage_linear(indexed_storage_view(d,updated)) == pixels);
    fails("invalid_indexed_compute_texture_result",[&] { indexed_storage_results(image,{}); });
    meta.back() = 0x10;
    fails("mixed_dcc_keys",[&] { resolve(); });
    std::ranges::fill(meta,0x11);
    fails("unsupported_dcc_key",[&] { resolve(); });
    std::ranges::fill(meta,0x10);
    color[0]=0x28;
    check(indexed_storage_linear(resolve())[8] == 0x28);
    memory[1].data = std::span(meta).first(meta.size()-1);
    fails("indexed_write_extent_mismatch",[&] { resolve(); });
    auto alias = d;
    alias[7] = Word(addr>>16);
    fails("invalid_dcc_range",[&] { indexed_storage_view(alias,memory); });
}

void storage_array() {
    constexpr Address keys = 0x800000;
    constexpr Image d{base>>8,0xc2200000,0x3fc03f,0xd1b00fac,5,0x700080,0x6b0000,keys>>16};
    std::vector<uint8_t> color(6*6*65536,0x35), meta(color.size()/256,0xff);
    std::array memory{Snapshot{base,color},Snapshot{keys,meta}};
    const auto image = indexed_storage_view(d,memory);
    check(!image.volume && image.width == 256 && image.height == 256 && image.depth == 6 &&
          image.texel_bytes == 4 && image.offset(0,0,0) == 2*65536 &&
          image.offset(0,0,1) == 8*65536+2048);
    auto pixels = indexed_storage_linear(image);
    check(pixels.size() == 6*256*256*4);
    pixels[256*256*4] = 0x72;
    const auto writes = indexed_storage_results(image,pixels);
    check(writes.size() == 2 && writes[0].bytes[8*65536+2048] == 0x72 &&
          writes[0].bytes[6*65536] == 0x35 && writes[1].bytes == meta);
    auto sampled = d;
    sampled[3] = 0x91b00fac;
    sampled[4] = 0;
    const auto input_view = indexed_sampled_packed_view(sampled,memory);
    check(input_view.range.bytes == 6*65536 && input_view.keys.bytes == 6*256);
    const auto input_pixels = indexed_storage_linear(input_view);
    check(input_pixels.size() == 256*256*4 && input_pixels.front() == 0x35);
    fails("invalid_indexed_compute_texture_result",[&] { indexed_storage_results(input_view,input_pixels); });
    fails("unsupported_scoped_storage_array",[&] { indexed_storage_view(sampled,memory); });
    auto bad = d;
    bad[5] ^= 1;
    fails("unsupported_indexed_array_layout",[&] { indexed_storage_view(bad,memory); });
    std::ranges::fill(meta,0x10);
    color.front() = 0x17;
    const auto expanded = indexed_storage_results(indexed_storage_view(d,memory),pixels);
    check(expanded.front().bytes[4] == 0x17 && expanded.front().bytes[256] == 0x35);
}
}

int main() {
    storage_volume();
    storage_array();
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
