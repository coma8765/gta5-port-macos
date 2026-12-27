#include "gpu/indexed_compute_image.hpp"
#include "gpu/indexed_grid_images.hpp"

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

void direct_z16_storage() {
    // Two partial columns and rows. Every untouched swizzle hole must
    // survive the normalized array write and the following DB read.
    const Image d{base>>8,7u<<20,(128u<<14)|64,0xd1800204,0,0x700000,0,0};
    Fixture f(d);
    const auto z = indexed_z16(d);
    check(z.width==257 && z.height==129 && z.bytes==4*65536);
    f.c.resources.back().bytes.resize(z.bytes);
    auto& bytes = f.current.resources.back().bytes;
    bytes.assign(z.bytes,0x6e);
    bytes[65536]=0xfa;
    const auto v = f.resolve();
    check(v.layout==IndexedComputeImage::Layout::tiled_z16_array && v.depth==1 &&
          !v.volume && !v.two_dimensional() && !v.keys.bytes && v.texel_bytes==2 &&
          v.width==z.width && v.height==z.height && v.range.bytes==z.bytes);
    check(v.offset(1,1,0)==6 && v.offset(256,0,0)==65536 && v.offset(0,128,0)==131072 &&
          v.offset(256,128,0)==196608);
    fails("scoped_storage_coordinates",[&] { v.offset(256,128,1); });
    auto linear = indexed_storage_linear(v);
    check(linear==z.linear(bytes) && linear[512]==0xfa);
    auto expected = bytes;
    for (Word y=0;y<z.height;++y)
        for (Word x=0;x<z.width;++x) {
            const auto i = 2*(size_t(y)*z.width+x);
            linear[i] = uint8_t(x);
            linear[i+1] = uint8_t(y);
            std::memcpy(expected.data()+indexed_depth_offset(z.width,2,x,y),linear.data()+i,2);
        }
    const auto result = indexed_storage_results(v,linear);
    check(result.size()==1 && result[0].address==base && result[0].bytes==expected &&
          z.linear(result[0].bytes)==linear && bytes[65536]==0xfa);
    for (auto mutate : {0,1,2,3}) {
        auto forged = v;
        if (mutate==0) forged.keys.address=base;
        if (mutate==1) forged.texel_bytes=4;
        if (mutate==2) forged.width=256;
        if (mutate==3) forged.depth=2;
        fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(forged); });
    }
    f.reflected[2]^=1;
    fails("unverified_indexed_compute_image",[&] { f.resolve(); });
    f.reflected=d;
    bytes.pop_back();
    fails("indexed_write_extent_mismatch",[&] { f.resolve(); });
    auto bad = d;
    bad[4]=1;
    fails("unsupported_indexed_z16",[&] { Fixture(bad).resolve(); });
    fails("unsupported_scoped_storage_array",[&] { scoped_storage_array(d); });
}

void repeated_grid_colors() {
    constexpr Word eud = 0x60000;
    constexpr Image color{base>>8,56u<<20,0,0x91b00f2e,0,0x700000,0,0};
    constexpr Image half{base>>8,71u<<20,0,0x91b00fac,0,0x700000,0,0};
    constexpr Image rg{base>>8,23u<<20,0,0x91b0022c,0,0x700000,0,0};
    constexpr Image full{base>>8,77u<<20,0,0x91b00fac,0,0x700000,0,0};
    constexpr Image standard{base>>8,71u<<20,0,0x90900fac,0,0x700000,0,0};
    for (auto d : {color,half,rg,full,standard}) {
        check(grid_color_sample(3,d) && !grid_color_sample(10,d));
        d[1] ^= 1u<<20;
        check(!grid_color_sample(3,d));
    }

    Fixture f;
    auto& h = f.c.resources.front().bytes;
    auto put = [&](size_t pos,uint16_t value) { std::memcpy(h.data()+pos,&value,2); };
    put(152,24); put(178,4);
    // One direct V#, two equal sampled slots and a separate RW slot.
    put(158,3); put(194,32); put(196,40);
    put(128,uint16_t(header+198)); put(198,48);
    f.c.resources.push_back({eud,std::vector<uint8_t>(96)});
    f.c.resources.push_back({0x70000,std::vector<uint8_t>(65536)});
    auto output = array8;
    output[0] = 0x70000>>8;
    auto slot = [&](Word index, const Image& d) {
        std::memcpy(f.c.resources[4].bytes.data()+32*index,d.data(),sizeof(d));
    };
    slot(0,color); slot(1,color); slot(2,output);
    auto& words = f.c.commands.words;
    words.resize(13);
    words[6] = 6u<<1;
    words[7] = 0xc0067600;
    words.insert(words.end(),{eud,0,0xc0031500,1,1,1,0x41});
    std::vector<Snapshot> memory;
    for (const auto& r : f.c.resources) memory.push_back({r.address,r.bytes});
    const auto queue = CommandReducer{}.reduce_indexed({words,memory},f.c.commands.address);
    const auto& grid = std::get<GridStep>(queue.steps.front());
    const IndexedComputeAccess access{{input,4u<<16,8,0x14204},true,false};
    const auto buffers = resolve_indexed_compute_buffers(f.c,grid,memory,std::span(&access,1),true);
    const IndexedGridImage read{3,color,false};
    std::vector<IndexedGridImage> views{read,{39,output,true},read};
    auto resolve = [&] { return resolve_grid_views(f.c,grid,memory,buffers,views); };
    const auto v = resolve();
    check(v.writes.size()==1 && v.reads.size()==2 && v.reads[0].address==base && v.reads[1].address==base);
    views.push_back(read);
    fails("ambiguous_indexed_compute_image",resolve);
    views.pop_back();
    views.pop_back();
    fails("ambiguous_indexed_compute_image",resolve);
    views.push_back(read);
    views.back().binding=10;
    fails("ambiguous_indexed_compute_image",resolve);
    views.back()=read;
    slot(1,half);
    fails("ambiguous_indexed_compute_image",resolve);

    slot(0,full); slot(1,full);
    views.front().descriptor=views.back().descriptor=full;
    const auto floats = resolve();
    check(floats.reads.size()==2 && floats.reads.front().address==base &&
          floats.reads.front().bytes==65536);
    auto invalid = full;
    invalid[6]=1;
    check(!grid_color_sample(3,invalid));
    invalid=full;
    invalid[5]=0;
    slot(0,invalid);
    views.front().descriptor=invalid;
    fails("unsupported_plain_rgba32_image",resolve);
    slot(0,full);
    views.front().descriptor=full;
    slot(1,standard);
    views.back().descriptor=standard;
    check(resolve().reads.size()==2);
    auto wide=standard;
    wide[2]=32; // 129 wide needs two Standard64KB blocks.
    slot(1,wide);
    views.back().descriptor=wide;
    fails("missing_range",resolve);
    slot(1,standard);
    views.back().descriptor=standard;
    memory[3].data=memory[3].data.first(16);
    fails("missing_range",resolve);
}

void standard4k_half4_storage() {
    constexpr Word width = 120, height = 68, address = base+4096;
    constexpr Image d{address>>8,(71u<<20)|(3u<<30),((height-1)<<14)|((width-1)>>2),
                      0x90500fac,0,0x700000,0,0};
    check(grid_image_matches(d,{38,d,true}));
    check(!grid_image_matches(d,{39,d,true}));
    std::vector<uint8_t> backing(4*5*4096);
    for (size_t i=0; i<backing.size(); ++i)
        backing[i] = uint8_t((i*13) ^ (i>>8) ^ (i>>13));
    const auto original = backing;
    const std::array memory{Snapshot{address,backing}};
    const auto view = indexed_storage_view(d,memory);
    check(view.range.address == address && view.range.bytes == backing.size() &&
          view.width == width && view.height == height && view.depth == 1 && view.texel_bytes == 8 &&
          !view.volume && !view.keys.bytes && !view.dense() && view.two_dimensional());
    auto linear = indexed_storage_linear(view);
    check(linear.size() == width*height*8);
    // Decode each physical 8-byte texel independently, keeping the padded
    // right and bottom edges of the 128x80 surface byte-identical.
    auto expected = original;
    size_t active = 0;
    for (size_t off=0; off<backing.size(); off+=8) {
        const Word tile = Word(off/4096), bits = Word(off%4096);
        const Word x = (tile%4)*32 + ((bits>>3)&1) + ((bits>>5)&6) + ((bits>>6)&8) + ((bits>>7)&16);
        const Word y = (tile/4)*16 + ((bits>>4)&3) + ((bits>>6)&4) + ((bits>>7)&8);
        if (x >= width || y >= height) continue;
        check(view.offset(x,y,0) == off);
        const auto index = (y*width+x)*8;
        for (Word b=0; b<8; ++b) {
            check(linear[index+b] == original[off+b]);
            linear[index+b] ^= 0xff;
            expected[off+b] ^= 0xff;
        }
        ++active;
    }
    check(active == width*height);
    const auto writes = indexed_storage_results(view,linear);
    check(writes.size() == 1 && writes[0].address == address &&
          writes[0].bytes == expected && backing == original);
    const std::array updated{Snapshot{address,writes[0].bytes}};
    check(indexed_storage_linear(indexed_storage_view(d,updated)) == linear);
    const std::array truncated{Snapshot{address,std::span(backing).first(backing.size()-1)}};
    fails("indexed_write_extent_mismatch",[&]{ indexed_storage_view(d,truncated); });
    linear.pop_back();
    fails("invalid_indexed_compute_texture_result",[&]{ indexed_storage_results(view,linear); });
}

void standard_float_storage() {
    for (bool rgb11 : {false,true}) {
        const Word rows = rgb11 ? 128 : 64, stride = rgb11 ? 4 : 8;
        // One complete tile and three partial tiles, including a
        // one-texel corner. Sentinel bytes must survive in every gap.
        const Image raw{base>>8,(rgb11 ? 36u : 71u)<<20,(rows<<14)|32,
                        rgb11 ? 0x909003acu : 0x90900facu,0,0x700000,0,0};
        auto d = raw;
        d[3] = 0x90900fac;
        const IndexedGridImage output{38,d,true};
        check(grid_image_matches(raw,output));
        check(!grid_image_matches(raw,{39,d,true}));
        auto wrong = raw;
        wrong[3] ^= 0xc00;
        check(!grid_image_matches(wrong,output));
        wrong = raw;
        wrong[0] ^= 0x100;
        check(!grid_image_matches(wrong,output));

        std::vector<uint8_t> backing(4*65536,0xa5);
        backing[65536-stride] = 0x1c;
        const std::array memory{Snapshot{base,backing}};
        const auto view = indexed_storage_view(d,memory);
        check(view.width==129 && view.height==rows+1 && view.texel_bytes==stride &&
              !view.keys.bytes && !view.dense() && view.two_dimensional() && view.depth==1);
        check(view.offset(1,1,0)==16+stride && view.offset(127,rows-1,0)==65536-stride);
        check(view.offset(128,0,0)==65536 && view.offset(0,rows,0)==131072 &&
              view.offset(128,rows,0)==196608);
        fails("scoped_storage_coordinates",[&] { view.offset(0,0,1); });
        auto linear = indexed_storage_linear(view);
        check(linear.size()==size_t(129)*(rows+1)*stride &&
              linear[((rows-1)*129+127)*stride]==0x1c);
        if (!rgb11) check(linear==indexed_half4_linear(129,rows+1,backing));
        for (size_t i=0;i<linear.size();++i) linear[i]=uint8_t(i%151);
        const auto writes = indexed_storage_results(view,linear);
        check(writes.size()==1 && writes[0].address==base && writes[0].bytes.size()==backing.size());
        check(size_t(std::ranges::count(writes[0].bytes,0xa5))==backing.size()-linear.size());
        check(writes[0].bytes[196608+stride]==0xa5 && backing[65536-stride]==0x1c);
        const std::array updated{Snapshot{base,writes[0].bytes}};
        check(indexed_storage_linear(indexed_storage_view(d,updated))==linear);
        auto malformed = view;
        malformed.texel_bytes = rgb11 ? 8 : 4;
        fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(malformed); });
        const std::array short_memory{Snapshot{base,std::span(backing).first(backing.size()-1)}};
        fails("indexed_write_extent_mismatch",[&] { indexed_storage_view(d,short_memory); });
        for (Word i : {1u,2u,4u,5u,6u,7u}) {
            auto bad = d;
            bad[i] ^= i==1 ? 0x100u : i==2 ? 0x1000u : 1u;
            fails("unsupported_indexed_float_sample",[&] { indexed_storage_view(bad,memory); });
        }
    }
}

void tiled_r16_mips(Word side) {
    const Word last = side == 1024 ? 9 : 10;
    constexpr Word eud = 0x31000;
    auto raw = [=](Word level) {
        return Image{base>>8,0xc0d00000,side == 1024 ? 0xffc0ffu : 0x1ffc1ffu,0x90900204u | level*0x11000,
                     0,0x700000u | (last<<4),0,0};
    };
    auto storage = [&](Word level) {
        IndexedGridImage view{38,raw(level),true};
        view.descriptor[3] = (view.descriptor[3]&~0xfffu)|0xfac;
        return view;
    };
    const IndexedGridImage sample{3,raw(last-3),false};
    auto out = storage(last-2);
    check(grid_image_matches(raw(last-3),sample) && grid_image_matches(raw(last-2),out));
    check(!grid_image_matches(raw(last-3),out) && !grid_image_matches(out.descriptor,out));
    check(!grid_image_matches(raw(last-2),{38,raw(last-2),true}));
    check(!grid_image_matches(raw(last-2),{39,out.descriptor,true}));
    check(!grid_image_matches(raw(last-3),{10,raw(last-3),false}));
    for (size_t i=0; i<8; ++i) {
        auto d = raw(last-2);
        d[i] ^= 1;
        check(!grid_image_matches(d,out));
    }

    // One registered direct buffer, an EUD with a sampled level followed
    // by three storage levels. The mip tail shares the same 64 KiB tile.
    Fixture f;
    auto& h = f.c.resources.front().bytes;
    auto put = [&](size_t pos,uint16_t value) { std::memcpy(h.data()+pos,&value,2); };
    put(152,32); put(178,4);
    put(158,2); put(194,32);
    put(160,3); put(196,40); put(198,48); put(200,56);
    const size_t extent = side == 1024 ? 0x2b0000 : 0xab0000;
    f.c.resources.back().bytes.assign(extent,0xa5);
    f.c.resources.push_back({eud,std::vector<uint8_t>(128)});
    auto slot = [&](Word index, Image d) {
        std::memcpy(f.c.resources.back().bytes.data()+32*index,d.data(),sizeof(d));
    };
    for (Word i=0; i<4; ++i) slot(i,raw(last-3+i));
    auto& words = f.c.commands.words;
    words.resize(13);
    words[6] = 6u<<1;
    words[7] = 0xc0067600;
    words.insert(words.end(),{eud,0,0xc0031500,1,1,1,0x41});
    std::vector<Snapshot> memory;
    for (const auto& r : f.c.resources) memory.push_back({r.address,r.bytes});
    const auto queue = CommandReducer{}.reduce_indexed({words,memory},f.c.commands.address);
    const auto& grid = std::get<GridStep>(queue.steps.front());
    const IndexedComputeAccess access{{input,4u<<16,8,0x14204},true,false};
    auto buffers = resolve_indexed_compute_buffers(f.c,grid,memory,std::span(&access,1),true);
    std::array views{sample,out,storage(last-1),storage(last)};
    auto resolve = [&] { return resolve_grid_views(f.c,grid,memory,buffers,views); };
    const auto resolved = resolve();
    check(resolved.outputs.size()==3 && resolved.writes.size()==1 && resolved.reads.size()==1);
    for (auto r : {resolved.writes.front(),resolved.reads.front()})
        check(r.address==base && r.bytes==extent);
    auto backing = f.c.resources[3].bytes;
    size_t changed = 0;
    for (const auto& image : resolved.outputs) {
        const auto level = image.level;
        check(image.layout==IndexedComputeImage::Layout::tiled_r16_mip &&
              image.two_dimensional() && !image.dense() && !image.volume &&
              level>=last-2 && level<=last && image.width==(side>>level) && image.height==image.width &&
              image.depth==1 && image.texel_bytes==2 && image.bytes.size()==extent &&
              image.range.address==base && image.range.bytes==extent);
        auto pixels = indexed_storage_linear(image);
        check(pixels.size()==image.width*image.height*2 && pixels.front()==0xa5);
        std::ranges::fill(pixels,uint8_t(level));
        indexed_storage_overlay(image,pixels,backing);
        changed += pixels.size();
        fails("scoped_storage_coordinates",[&] { image.offset(0,0,1); });
        auto forged = image;
        forged.width *= 2;
        fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(forged); });
        fails("invalid_indexed_compute_texture_result",[&] {
            indexed_storage_overlay(image,pixels,std::span(backing).first(65536));
        });
    }
    check(size_t(std::ranges::count(backing,0xa5)) == extent-changed);
    for (auto image : resolved.outputs) {
        image.bytes = backing;
        check(std::ranges::all_of(indexed_storage_linear(image),[&](auto v){return v==image.level;}));
    }
    std::ranges::reverse(views);
    check(resolve().writes.size()==1);
    slot(0,raw(last-2));
    views.back().descriptor = raw(last-2);
    fails("indexed_compute_image_alias",resolve);
    slot(0,raw(last-3));
    views.back() = sample;
    buffers.reads.push_back({base+extent-4,4});
    fails("indexed_compute_image_alias",resolve);
    buffers.reads.pop_back();
    slot(3,raw(last-1));
    views.front() = storage(last-1);
    fails("ambiguous_indexed_compute_image",resolve);
    slot(3,raw(last));
    views.front() = storage(last);
    memory[3].data = memory[3].data.first(extent-1);
    fails("indexed_write_extent_mismatch",resolve);
}

void thin_r16_volume() {
    // 32x16x2 R16_FLOAT: each thin slice has a full 64 KiB tile. The
    // registered EUD holds the guest swizzle, not the reflected selectors.
    constexpr Image raw{base>>8,0xc0d00000,(15u<<14)|7,0xa1b00204,1,0x700000,0,0};
    IndexedGridImage view{42,raw,true};
    view.descriptor[3] = 0xa1b00fac;
    check(grid_image_matches(raw,view));
    check(!grid_image_matches(view.descriptor,view));
    check(!grid_image_matches(raw,{7,view.descriptor,false}));
    check(!grid_image_matches(raw,{39,view.descriptor,true}));
    for (size_t i=0; i<raw.size(); ++i) {
        auto changed = raw;
        changed[i] ^= 1;
        check(!grid_image_matches(changed,view));
    }

    Fixture f;
    auto& h = f.c.resources.front().bytes;
    auto put = [&](size_t pos,uint16_t value) { std::memcpy(h.data()+pos,&value,2); };
    put(152,8); put(178,4); put(196,32); // EUD length, pointer user, RW image slot.
    constexpr Word eud = 0x31000;
    f.c.resources.back().bytes.assign(2*65536,0xa5);
    f.c.resources.push_back({eud,std::vector<uint8_t>(sizeof(raw))});
    std::memcpy(f.c.resources.back().bytes.data(),raw.data(),sizeof(raw));
    auto& words = f.c.commands.words;
    words.resize(13);
    words[6] = 6u<<1;
    words[7] = 0xc0067600;
    words.insert(words.end(),{eud,0,0xc0031500,1,1,1,0x41});
    std::vector<Snapshot> memory;
    for (const auto& r : f.c.resources) memory.push_back({r.address,r.bytes});
    const auto queue = CommandReducer{}.reduce_indexed({words,memory},f.c.commands.address);
    const auto& grid = std::get<GridStep>(queue.steps.front());
    const IndexedComputeAccess access{{input,4u<<16,8,0x14204},true,false};
    auto buffers = resolve_indexed_compute_buffers(f.c,grid,memory,std::span(&access,1),true);
    auto resolve = [&] { return resolve_grid_views(f.c,grid,memory,buffers,std::span(&view,1)); };
    const auto result = resolve();
    check(result.outputs.size() == 1 && result.writes.size() == 1 && result.writes[0].address == base &&
          result.writes[0].bytes == 2*65536);
    const auto& image = result.outputs.front();
    check(image.volume && !image.dense() && !image.two_dimensional() && !image.keys.bytes &&
          image.width == 32 && image.height == 16 && image.depth == 2 && image.texel_bytes == 2);
    check(image.offset(0,0,1) == 65536+2048);
    auto pixels = indexed_storage_linear(image);
    check(pixels.size() == 2048);
    pixels[1024] = 0; pixels[1025] = 0x3c; // FP16 1.0 packed by the shader.
    auto expected = f.c.resources[3].bytes;
    expected[65536+2048] = 0; expected[65536+2049] = 0x3c;
    const auto writes = indexed_storage_results(image,pixels);
    check(writes.size() == 1 && writes.front().address == base && writes.front().bytes == expected);
    check(image.bytes[65536+2048] == 0xa5);
    fails("invalid_indexed_compute_texture_result",[&] { indexed_storage_results(image,{}); });
    auto forged = image;
    forged.depth = 1;
    fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(forged); });
    auto bad = view.descriptor;
    bad[6] = 1;
    fails("unsupported_indexed_r16_volume",[&] { indexed_storage_view(bad,memory); });
    view.storage = false;
    fails("unverified_indexed_compute_image",resolve);
    view.storage = true;
    buffers.reads.push_back({base+65536,4});
    fails("indexed_compute_image_alias",resolve);
    buffers.reads.pop_back();
    memory[3].data = memory[3].data.first(65536);
    fails("indexed_write_extent_mismatch",resolve);
}

void storage_r8() {
    using Layout = IndexedComputeImage::Layout;
    constexpr Image d{base>>8,0xc0500000,(2u<<14)|63,0x90000204,0,0x700000,0,0};
    std::vector<uint8_t> bytes(256*3,0x68);
    bytes[256] = 0xff;
    const std::array memory{Snapshot{base,bytes}};
    const auto view = indexed_storage_view(d,memory);
    check(view.layout == Layout::linear_r8_2d && !view.volume && !view.keys.bytes);
    check(view.width == 256 && view.height == 3 && view.depth == 1 && view.texel_bytes == 1);
    check(view.range.address == base && view.range.bytes == bytes.size());
    check(view.offset(255,0,0) == 255 && view.offset(0,1,0) == 256 && view.offset(255,2,0) == 767);
    fails("scoped_storage_coordinates",[&] { view.offset(256,0,0); });
    fails("scoped_storage_coordinates",[&] { view.offset(0,3,0); });
    fails("scoped_storage_coordinates",[&] { view.offset(0,0,1); });
    auto pixels = indexed_storage_linear(view);
    check(pixels == bytes);
    pixels[255] = 0x31;
    pixels.back() = 0x72;
    const auto writes = indexed_storage_results(view,pixels);
    check(writes.size() == 1 && writes.front().address == base && writes.front().bytes == pixels);
    check(bytes[255] == 0x68 && bytes.back() == 0x68);
    fails("invalid_indexed_compute_texture_result",[&] { indexed_storage_results(view,std::span(pixels).first(767)); });
    const std::array truncated{Snapshot{base,std::span(bytes).first(767)}};
    fails("indexed_write_extent_mismatch",[&] { indexed_storage_view(d,truncated); });
    auto bad = d;
    auto reject_storage = [&] {
        fails("unsupported_indexed_r8_storage",[&] { indexed_storage_view(bad,memory); });
    };
    bad[1] = 0xc0100000; // R8_UNORM cannot serve as an integer storage view.
    reject_storage();
    bad = d;
    bad[2] = (5u<<14)|31; // Same active byte count but a 128-byte pitch.
    reject_storage();
    for (unsigned i : {1u,2u,4u,5u,6u,7u}) {
        bad = d;
        bad[i] ^= i==1 ? 0x100u : i==2 ? 0x1000u : 1u;
        reject_storage();
    }
    auto forged = view;
    forged.width = 128;
    forged.height = 6;
    fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(forged); });
    forged = view;
    forged.layout = Layout::linear_rg16_array;
    fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(forged); });
    forged = view;
    forged.texel_bytes = 4;
    fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(forged); });
}

void storage_linear_rg16_2d() {
    using Layout = IndexedComputeImage::Layout;
    // Linear RG16_UINT with a 256-byte pitch and no tile padding.
    constexpr Address address = (Address{1} << 40) | (base+256);
    constexpr Image d{Word(address>>8),0xc1b00001,(2u<<14)|15,0x9000022c,0,0x700000,0,0};
    std::vector<uint8_t> bytes(64*3*4);
    for (size_t i=0; i<bytes.size(); ++i) bytes[i] = uint8_t(i*13+i/256);
    const auto initial = bytes;
    const std::array memory{Snapshot{address,bytes}};
    const auto view = indexed_storage_view(d,memory);
    check(view.layout == Layout::linear_rg16_2d && view.dense() && view.two_dimensional());
    check(!view.volume && !view.keys.bytes && !view.keys.address && view.metadata.empty());
    check(view.width == 64 && view.height == 3 && view.depth == 1 && view.texel_bytes == 4);
    check(view.range.address == address && view.range.bytes == bytes.size());
    check(view.offset(63,0,0) == 252 && view.offset(0,1,0) == 256 && view.offset(63,2,0) == 764);
    fails("scoped_storage_coordinates",[&] { view.offset(64,0,0); });
    fails("scoped_storage_coordinates",[&] { view.offset(0,3,0); });
    fails("scoped_storage_coordinates",[&] { view.offset(0,0,1); });
    auto pixels = indexed_storage_linear(view);
    check(pixels == initial);
    pixels[254] = 0x34;
    pixels[255] = 0x12;
    pixels[256] = 0xcd;
    pixels[257] = 0xab;
    const auto writes = indexed_storage_results(view,pixels);
    check(writes.size() == 1 && writes.front().address == address &&
          writes.front().bytes == pixels && bytes == initial);
    for (size_t size : {767u,769u}) {
        const std::vector<uint8_t> other(size);
        const std::array wrong{Snapshot{address,other}};
        fails("indexed_write_extent_mismatch",[&] { indexed_storage_view(d,wrong); });
        fails("invalid_indexed_compute_texture_result",[&] { indexed_storage_results(view,other); });
    }
    fails("unsupported_scoped_storage_array",[&] { scoped_storage_array(d); });
    auto bad = d;
    bad[2] = (5u<<14)|7; // Same byte extent, but 128-byte rows.
    fails("invalid_linear_data_extent",[&] { indexed_storage_view(bad,memory); });
    bad = d;
    bad[2] = 0xfffcfff;
    fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_view(bad,memory); });
    for (unsigned i : {1u,2u,3u,4u,5u,6u,7u}) {
        bad = d;
        if (i == 1) bad[1] = 0xc1d00001; // RG16_FLOAT cannot masquerade as RG16_UINT.
        else bad[i] ^= i == 2 ? 0x1000u : 1u;
        fails(i == 3 ? "unsupported_scoped_storage_array" : "unsupported_linear_data_image",
              [&] { indexed_storage_view(bad,memory); });
    }
}

void storage_rg16() {
    using Layout = IndexedComputeImage::Layout;
    constexpr Image direct{base>>8,0xc1d00000,0x1fc01f,0xd000022c,0,0x700000,0,0};
    Fixture f(direct);
    f.reflected[3] = 0xd0000fac;
    const auto linear = f.resolve();
    check(linear.layout == Layout::linear_rg16_array && !linear.volume && !linear.keys.bytes);
    check(linear.width == 128 && linear.height == 128 && linear.depth == 1 && linear.texel_bytes == 4);
    check(linear.offset(8,8,0) == (8*128+8)*4 && linear.range.bytes == 65536);
    auto pixels = indexed_storage_linear(linear);
    check(pixels == f.current.resources.back().bytes);
    pixels[1] = 0x3c;
    pixels.back() = 0x40;
    const auto result = indexed_storage_results(linear,pixels);
    check(result.size() == 1 && result.front().bytes == pixels && linear.bytes[1] == 0);
    fails("scoped_storage_coordinates",[&] { linear.offset(0,0,1); });
    for (size_t i=0; i<8; ++i) {
        f.reflected[i] ^= 1;
        fails("unverified_indexed_compute_image",[&] { f.resolve(); });
        f.reflected[i] ^= 1;
    }
    auto wrong = direct;
    wrong[1] = 0xc1b00000;
    Fixture other(wrong);
    other.reflected[3] = 0xd0000fac;
    fails("unverified_indexed_compute_image",[&] { other.resolve(); });
    wrong = direct;
    wrong[2] = 0x1fc010;
    fails("invalid_linear_data_extent",[&] { Fixture(wrong).resolve(); });
    wrong = direct;
    wrong[2] = 0xfffcfff;
    fails("invalid_indexed_compute_texture_extent",[&] { Fixture(wrong).resolve(); });

    // Equation (27,4): the first two rows differ from SW_64KB_Z_X.
    constexpr Image tiled{base>>8,0xc1b00000,0x1fc01f,0x91b0022c,0,0x700000,0,0};
    std::vector<uint8_t> bytes(65536,0x27);
    std::array memory{Snapshot{base,bytes}};
    const auto surface = indexed_storage_view(tiled,memory);
    check(surface.layout == Layout::tiled_rg16_2d && !surface.volume && !surface.keys.bytes);
    check(surface.offset(0,1,0) == 16 && surface.offset(8,8,0) == 4096);
    fails("scoped_storage_coordinates",[&] { surface.offset(128,0,0); });
    fails("scoped_storage_coordinates",[&] { surface.offset(0,128,0); });
    fails("scoped_storage_coordinates",[&] { surface.offset(0,0,1); });
    for (unsigned i : {2u,3u,4u,5u,6u,7u}) {
        auto bad = tiled;
        bad[i] ^= i==2 ? 0x1000u : 1u;
        fails(i==3 ? "unsupported_scoped_storage_array" : "unsupported_indexed_rg16_storage",
              [&] { indexed_storage_view(bad,memory); });
    }
    auto forged = surface;
    forged.width = 1;
    forged.layout = Layout::linear_rg16_array;
    fails("invalid_indexed_compute_texture_extent",[&] { indexed_storage_linear(forged); });
    auto partial = tiled;
    partial[1] = 0x1b00000;
    partial[2] = (8u<<14) | 32; // 129x9, retain padding in both tiles
    fails("indexed_write_extent_mismatch",[&] { indexed_storage_view(partial,memory); });
    bytes.resize(2*65536,0x27);
    memory[0].data = bytes;
    const auto view = indexed_storage_view(partial,memory);
    auto data = indexed_storage_linear(view);
    check(data.size() == 129*9*4);
    data[128*4] = 0x31;
    data[(8*129+8)*4+3] = 0x73;
    const auto writes = indexed_storage_results(view,data);
    auto expected = bytes;
    expected[65536] = 0x31;
    expected[4099] = 0x73;
    check(writes.size()==1 && writes[0].bytes==expected && bytes[65536]==0x27);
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

void sampled_packed_cube() {
    constexpr Address keys = 0x800000;
    constexpr Image d{base>>8,0xc2400000,0x3fc03f,0xb1b803ac,5,0x700080,0x6b0000,keys>>16};
    // Independent SW_64KB_R_X offsets for (0,0) in each mip. Each face
    // starts with the thin tail, then the 128-square and 256-square levels.
    constexpr size_t origins[]{0x20000,0x10000,0x8400,0x4800,0x800,0x400,0x2200,0x300,0x1300};
    constexpr size_t face_xor[]{0,0x800,0x400,0xc00,0x200,0xa00};
    constexpr size_t stride = 6*65536;
    std::vector<uint8_t> color(6*stride), meta(color.size()/256,0xff);
    std::array memory{Snapshot{base,color},Snapshot{keys,meta}};
    for (Word face=0; face<6; ++face) {
        std::fill_n(color.begin()+face*stride,stride,face+1);
        for (Word level=0; level<=8; ++level) {
            const Word marker = 0x781e03c0u + level*8 + face;
            std::memcpy(color.data()+face*stride+(origins[level]^face_xor[face]),&marker,4);
        }
    }
    const auto cube = indexed_packed_cube(d,memory);
    for (Word level=0; level<=8; ++level) {
        const size_t side = 256 >> level, bytes = side*side*4;
        std::vector<uint8_t> expected(6*bytes);
        for (Word face=0; face<6; ++face) {
            std::fill_n(expected.begin()+face*bytes,bytes,face+1);
            const Word marker = 0x781e03c0u + level*8 + face;
            std::memcpy(expected.data()+face*bytes,&marker,4);
        }
        if (!level) check(indexed_storage_linear(cube) == expected);
        check(indexed_packed_cube_level(cube,level) == expected);
    }
    fails("invalid_indexed_cube_level",[&] { indexed_packed_cube_level(cube,9); });
    meta.back() = 0;
    fails("mixed_dcc_keys",[&] { indexed_packed_cube(d,memory); });
    fails("mixed_dcc_keys",[&] { indexed_packed_cube_level(cube,8); });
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
    direct_z16_storage();
    repeated_grid_colors();
    standard_float_storage();
    standard4k_half4_storage();
    tiled_r16_mips(1024);
    tiled_r16_mips(2048);
    thin_r16_volume();
    storage_r8();
    storage_linear_rg16_2d();
    storage_rg16();
    storage_volume();
    sampled_packed_cube();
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
