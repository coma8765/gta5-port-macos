#include "../../experiments/gpu/indexed_execution.hpp"
#include "../../experiments/gpu/indexed_chain.hpp"
#include "../../experiments/gpu/indexed_ppm.hpp"
#include "gpu/indexed_surface.hpp"
#include <bit>

using namespace ps5::gpu;
namespace {
constexpr Address header = 0x1000000, code = header + 0x2000;
constexpr Word constants = 0x2000000, target = 0x3000000;
constexpr std::size_t bytes = 128 * 256 * 4;
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed clear mismatch");
}

SubmissionCapture fixture() {
    SubmissionCapture c{};
    c.commands.address = 0x40000;
    c.commands.words = {
        0xc0067600, 0x204, 0, 0, 0, 8, 8, 1,
        0xc0027600, 0x20c, Word(code >> 8), 0,
        0xc0027600, 0x212, 0x402c0081, 0xb98,
        0xc00c7600, 0x240, target >> 8, 0xc3800000, 0x3fc01f, 0xd0000f2e, 0, 0x700000, 0, 0,
        constants, 0x100000, 1, 0x4dfac,
        0xc0031500, 16, 32, 1, 0x41
    };
    Resource h{header, std::vector<uint8_t>(320)};
    auto put = [&](std::size_t at, Word value) { std::memcpy(h.bytes.data()+at, &value, 4); };
    put(0, 0x34333231); put(4, 0x18); put(16, code); put(32, header+96);
    put(64, 320); put(68, 224); put(92, 2);
    put(96, 0x20c); put(100, code >> 8); put(104, 0x20d);
    c.resources.push_back(std::move(h));
    // 8x8 XY coordinates, scalar float4 load, image store and end.
    constexpr Word words[]{
        0xd7460004, 0x0401060c, 0xf4280404, 0xfa000000, 0xd7460005, 0x0405060d,
        0x7e0c020e, 0xbf8cc07f, 0x7e000210, 0x7e020211, 0x7e040212, 0x7e060213,
        0xf0200f28, 4, 0xbf810000
    };
    Resource shader{code, std::vector<uint8_t>(224)};
    std::memcpy(shader.bytes.data(), words, sizeof(words));
    c.resources.push_back(std::move(shader));
    return c;
}

void ordered_passes(bool before, bool after, bool wrong_size) {
    auto c = fixture();
    auto& words = c.commands.words;
    const auto grid_words = std::exchange(words, {});
    auto draw = [&] {
        words.insert(words.end(), {0xc0002f00, 1, 0xc0012600, 0x50000, 0, 0xc0001300, 6,
            0xc0017a00, 0x20000243, 0x400, 0xc0033500, 6, 0, 6, 0});
    };
    auto acquire = [&] {
        words.insert(words.end(), {0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103c0});
    };
    draw();
    if (before) acquire();
    const auto grid_offset = words.size() + grid_words.size() - 5;
    words.insert(words.end(), grid_words.begin(), grid_words.end());
    if (after) acquire();
    const auto second_offset = words.size() + 10;
    draw();
    c.resources.push_back({constants, std::vector<uint8_t>(16)});
    c.resources.push_back({target, std::vector<uint8_t>(bytes, 0xad)});
    const auto original = c;
    std::vector<Snapshot> initial;
    for (const auto& r : c.resources) initial.push_back({r.address, r.bytes});
    const auto queue = CommandReducer{}.reduce_indexed({words, initial}, c.commands.address);
    std::size_t calls = 0;
    // The first synthetic pass produces the float4 consumed by the real
    // grid. Reading the original zero constants would clear to transparent.
    const auto rgba = std::bit_cast<std::array<uint8_t,16>>(std::array<float,4>{1, 0.5f, 0, 1});
    auto render = [&](std::span<const IndexedBatchItem> batch, std::span<const Snapshot> memory) -> IndexedPassResult {
        check(batch.size() == 1);
        const auto& step = *batch.front().draw;
        const auto ordinal = batch.front().ordinal;
        check(ordinal == calls++);
        const auto pixels = resource_range(target, bytes, memory);
        if (!ordinal) {
            check(step.indices.draw_offset == 10 && pixels.front() == 0xad);
            return {{{constants, {rgba.begin(), rgba.end()}}}, 1, 1};
        }
        check(step.indices.draw_offset == second_offset);
        check(std::ranges::equal(resource_range(constants, 16, memory), rgba));
        constexpr std::array<uint8_t,4> bgra{0, 128, 255, 255};
        for (std::size_t i = 0; i < bytes; ++i) check(pixels[i] == bgra[i % 4]);
        Resource updated{target, {pixels.begin(), pixels.end()}};
        updated.bytes.front() = 91;
        if (wrong_size) updated.bytes.pop_back();
        return {{{std::move(updated)}}, 2, 2};
    };
    try {
        const auto result = execute_indexed_passes(c, queue, render);
        check(before && after && !wrong_size && calls == 2 && result.grids == 1);
        check(result.changed_pixels == std::vector<std::size_t>{1, 2} &&
              result.distinct_rgb == result.changed_pixels);
        check(result.writes.size() == 2 && result.writes[0].address == constants &&
              std::ranges::equal(result.writes[0].bytes, rgba));
        check(result.writes[1].address == target && result.writes[1].bytes.size() == bytes &&
              result.writes[1].bytes.front() == 91 && result.writes[1].bytes.back() == 255);
    } catch (const Error& e) {
        check(!before || !after || wrong_size);
        check(e.offset == (before ? second_offset : grid_offset));
        check(std::string_view(e.reason) == (wrong_size ? "indexed_write_extent_mismatch" :
                                                          "missing_indexed_acquire"));
        check(calls == (wrong_size ? 2u : 1u));
    }
    check(c == original);
}

enum class OffscreenCase { valid, draw_grid, grid_grid, grid_draw, no_dispatch, label_alias, table_alias,
                           scanout, guard_alias, missing_guard };

void offscreen_chain(OffscreenCase test, std::string_view failure = {}) {
    constexpr Word first = 0x60000, second = 0x70000, last = 0x80000, label = 0x90000;
    auto c = fixture();
    auto grid1 = std::exchange(c.commands.words, {});
    auto grid2 = grid1;
    auto& root = c.commands.words;
    root = {0xc0002f00,1, 0xc0012600,0x50000,0, 0xc0001300,6,
            0xc0017a00,0x20000243,0x400, 0xc0033500,6,0,6,0};
    auto tail = root;
    // Repeated local offsets distinguish physical identity from stream ordinals.
    if (test == OffscreenCase::table_alias)
        tail.insert(tail.end(),{0xc0039f00,constants,0,0x80000000,1});
    constexpr Word predicate = 0xa0000, depth = 0xb0000, display_guard = 0xc0000;
    const bool scanout = test == OffscreenCase::scanout || test == OffscreenCase::guard_alias ||
                         test == OffscreenCase::missing_guard;
    if (scanout) {
        auto add = [&](Word address, std::vector<Word> words) {
            Resource r{address,std::vector<uint8_t>(words.size()*4)};
            std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
            c.resources.push_back(std::move(r));
        };
        add(predicate,{0,1});
        add(display_guard,{0,0});
        add(0xd0000,{0,0x60, 0x200,0, 0x202,0, 2,0, 0x10,0x183, 0x11,0x181,
                     0x12,0x4000, 0x14,0x4000, 0x13,0x6000, 0x15,0x6000,
                     0x1a,1, 0x1b,1, 0x1c,1, 0x1d,1});
        add(0xd1000,{0xc8,0x300,0xc9,0});
        add(0xd2000,{0x242,17});
        add(depth,{0xc0031068,3,0,0,0, 0xc0004600,0x2c,
                   0xc0039f00,0xd0000,0,0x80000000,14,
                   0xc0036300,0xd1000,0,0x80000000,2,
                   0xc0036400,0xd2000,0,0x80000000,1,
                   0xc0002f00,1,0xc0012d00,3,2,0xc0011068,2,0});
        // A taken inline depth call and a separate untaken display call in
        // the last physical segment. The submitter keeps scanout private.
        tail.insert(tail.end(),{0xc0022000,0x31100,predicate,0,
            0xc0023f01,depth,0,0x0f200000u | Word(c.resources.back().bytes.size()/4),
            0xc0022000,0x1100,0,0, 0xc0021018,1,0,0,
            0xc0022000,0x31100,test == OffscreenCase::guard_alias ? constants : display_guard,0,
            0xc0023f01,0xe0000,0,0x0f200003, 0xc0022000,0x1100,0,0,
            0xc004105c,1,0,1,17,0});
        if (test == OffscreenCase::scanout) {
            add(0xe1000,{17});
            add(0xe2000,{0});
            tail.insert(tail.end()-22,{0xc0055000,0x80000000,0xe1000,0,0xe2000,0,0x40000004});
        }
    }
    tail.insert(tail.end(),{0xc0064900,0x528,scanout ? 0x42000000u : 0x40000000u,
                            test == OffscreenCase::label_alias ? first : label,0,9,0,0});
    auto link = [&](auto& parent, Word address, const auto& child, bool acquire) {
        if (acquire) parent.insert(parent.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
        parent.insert(parent.end(),{0xc00c3f00,1,0,0,0,0,0,0,address,0,Word(child.size()),0,0,0});
        parent.push_back(0xffffffff); // Unreachable after the jump.
        Resource snapshot{address,std::vector<uint8_t>(child.size()*4)};
        std::memcpy(snapshot.bytes.data(),child.data(),snapshot.bytes.size());
        c.resources.push_back(std::move(snapshot));
    };
    link(grid2,last,tail,test != OffscreenCase::grid_draw);
    link(grid1,second,grid2,test != OffscreenCase::grid_grid);
    link(root,first,grid1,test != OffscreenCase::draw_grid);
    c.resources.push_back({label,std::vector<uint8_t>(8)});
    c.resources.push_back({constants,std::vector<uint8_t>(16)});
    c.resources.push_back({target,std::vector<uint8_t>(bytes)});
    const auto original = c;
    std::vector<Snapshot> initial;
    for (const auto& r : c.resources) initial.push_back({r.address,r.bytes});
    auto plan = plan_indexed_segments({root,initial},c.commands.address,IndexedTailPolicy::uma);
    if (test == OffscreenCase::scanout)
        check(plan.copies.size() == 1 && plan.wait && plan.copies.front().offset + 7 == plan.wait->offset);
    check(plan.segments.size() == 4 && plan.draws == 2 && plan.flip.has_value() == scanout);
    if (scanout) {
        check(plan.existing_display && plan.wait && plan.before_flip &&
              plan.depth_entries.size() == 1 && plan.guard_inputs.size() == 6);
        if (test == OffscreenCase::missing_guard)
            std::erase_if(plan.guard_inputs,[&](auto r) { return r.address == display_guard; });
    }
    size_t draws = 0, grids = 0;
    auto hidden = [&](auto memory) {
        for (auto a : {first,second,last,label}) check(find_resource_range(a,4,memory).empty());
    };
    auto render = [&](auto batch,auto memory) -> IndexedPassResult {
        hidden(memory);
        check(batch.size() == 1 && batch.front().draw->indices.draw_offset == 10);
        check(batch.front().segment == (draws ? last : c.commands.address));
        check(batch.front().ordinal == draws++);
        if (draws == 1) return {{{constants,std::vector<uint8_t>(16,42)}},1,1};
        check(resource_range(target,bytes,memory).front() == 44);
        return {{{target,std::vector<uint8_t>(bytes,45)}},2,2};
    };
    IndexedGridRenderer dispatch = [&](const GridStep& grid,IndexedStreamPosition pos,auto memory,
                                       IndexedGridHazards& hazards,IndexedGridProof& proof) {
        hidden(memory);
        check(pos.segment == (grids ? second : first) && pos.ordinal == grids && grid.offset == 30);
        check(resource_range(constants,16,memory).front() == 42);
        check(resource_range(target,bytes,memory).front() == (grids ? 43 : 0));
        IndexedComputeBuffers buffers{};
        buffers.writes.push_back({target,bytes});
        hazards.validate(buffers,std::nullopt,grid.offset);
        proof.offset = grid.offset;
        return std::vector<Resource>{{target,std::vector<uint8_t>(bytes,uint8_t(43+grids++))}};
    };
    if (test == OffscreenCase::no_dispatch) dispatch = {};
    try {
        const auto result = execute_indexed_passes(c,plan.segments.front().queue,render,&plan,dispatch);
        check(failure.empty() && draws == 2 && grids == 2 && result.grids == 2);
        check(result.proofs.size() == 2 && result.proofs[0].segment == first &&
              result.proofs[1].segment == second && result.proofs[0].offset == result.proofs[1].offset);
        check(result.writes.size() == 2 && result.writes.back().address == target &&
              result.writes.back().bytes.front() == 45);
    } catch (const Error& e) {
        check(!failure.empty() && failure == e.reason);
        if (test == OffscreenCase::no_dispatch || test == OffscreenCase::label_alias ||
            test == OffscreenCase::missing_guard) check(!draws && !grids);
        else check(draws == 1 && grids == (test == OffscreenCase::grid_grid ? 1u :
                                          test == OffscreenCase::grid_draw ? 2u : 0u));
    }
    check(c == original);
}

enum class ChainCase { valid, grid_barrier, draw_barrier, predicate_true, predicate_alias,
                       index_alias, label_alias, wrong_slot, short_output, stale_mask };

void chained_passes(ChainCase test, std::string_view failure = {}) {
    constexpr Word child = 0x60000, indices = 0x70000, predicate = 0x80000, label = 0x90000;
    constexpr Word display = 0x4000000, cmask = 0x5000000;
    auto c = fixture();
    c.commands.words[21] = 0xd1b00f2e; // Same 128x256 extent in tiled BGRA.
    auto save = [&](Word address, const std::vector<Word>& words) {
        Resource r{address, std::vector<uint8_t>(words.size() * 4)};
        std::memcpy(r.bytes.data(), words.data(), r.bytes.size());
        c.resources.push_back(std::move(r));
    };
    auto bind = [&](std::vector<Word>& stream, Word table, Word address) {
        const std::vector<Word> cx{
            0x318,address >> 8, 0x390,0, 0x31b,0, 0x31c,address == display ? 0xa828u : 0x8828u,
            0x31d,0, 0x31e,0x48, 0x3b0,(127u << 14) | 255, 0x3b8,0x4dc6c000,
            0x31f,cmask >> 8, 0x398,0, 0x323,0, 0x324,0};
        save(table, cx);
        stream.insert(stream.end(), {0xc0039f00,table,0,0x80000000,Word(cx.size()/2)});
    };
    auto draw = [](std::vector<Word>& stream, Word index) {
        stream.insert(stream.end(), {0xc0002f00,1, 0xc0012600,index,0, 0xc0001300,6,
                                     0xc0017a00,0x20000243,0x400, 0xc0033500,6,0,6,0});
    };
    auto acquire = [](std::vector<Word>& stream) {
        stream.insert(stream.end(), {0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    };
    auto& root = c.commands.words;
    if (test != ChainCase::grid_barrier) acquire(root);
    bind(root, 0xa0000, target);
    draw(root, test == ChainCase::index_alias ? target : indices);
    std::vector<Word> tail;
    draw(tail, indices); // Keep the attachment and inherited register state across the jump.
    if (test != ChainCase::draw_barrier) acquire(tail);
    tail.insert(tail.end(), {0xc0021018,1,0,0});
    bind(tail, 0xb0000, display);
    draw(tail, indices);
    // A predicate over CMASK starts at zero but becomes nonzero upon writeback.
    tail.insert(tail.end(), {0xc0022000,0x31100,test == ChainCase::predicate_alias ? cmask : predicate,0,
                             0xc0023f01,0xc0000,0,0x0f200001, 0xc0022000,0x1100,0,0,
                             0xc004105c,1,0,1,17,0, 0xc0064900,0x528,0x42000000,
                             test == ChainCase::label_alias ? child : label,0,9,0,0});
    root.insert(root.end(), {0xc00c3f00,1,0,0,0,0,0,0,child,0,Word(tail.size()),0,0,0});
    save(child, tail);
    save(0xc0000, {0x80000000}); // Unexecuted predicated child.
    save(indices, {0x10000,0x20002,0x30001});
    save(predicate, {0, Word(test == ChainCase::predicate_true)}); // Test the high dword.
    save(label, {0,0});
    save(constants, {0x3f800000,0,0,0x3f800000});
    c.resources.push_back({target, std::vector<uint8_t>(bytes, 0xad)});
    c.resources.push_back({display, std::vector<uint8_t>(bytes, 0x3d)});
    c.resources.push_back({cmask, std::vector<uint8_t>(4096)});

    const auto original = c;
    std::vector<Snapshot> initial;
    for (const auto& r : c.resources) initial.push_back({r.address, r.bytes});
    const auto plan = plan_indexed_segments({root, initial}, c.commands.address);
    check(plan.segments.size() == 2 && plan.draws == 3 && plan.before_flip && plan.flip);
    size_t calls = 0;
    auto render = [&](std::span<const IndexedBatchItem> draws,
                      std::span<const Snapshot> memory) -> IndexedPassResult {
        check(!draws.empty());
        for (Word address : {child, predicate, label, 0xc0000u})
            check(find_resource_range(address, 4, memory).empty());
        auto surface = indexed_target(*draws.front().draw, memory);
        if (calls++ == 0) {
            check(find_resource_range(display, 4, memory).empty());
            check(find_resource_range(cmask, 4, memory).empty());
            check(draws.size() == 2 && draws[0].ordinal == 0 && draws[1].ordinal == 1);
            check(draws[0].segment == c.commands.address && draws[1].segment == child);
            check(surface.address == target && surface.linear[0] == 0 && surface.linear[2] == 255);
            surface.linear[0] = 91;
        } else {
            check(draws.size() == 1 && draws.front().ordinal == 2 && draws.front().segment == child);
            check(surface.address == display && surface.key_address == cmask && !surface.linear[0]);
            surface.linear[0] = resource_range(target, bytes, memory)[0];
            check(surface.linear[0] == 91);
        }
        auto writes = indexed_writeback(surface, surface.linear);
        if (calls == 2 && test == ChainCase::short_output) writes.back().bytes.pop_back();
        if (calls == 2 && test == ChainCase::stale_mask) writes.back().bytes.back() = 0;
        return {std::move(writes),1,2};
    };
    try {
        const auto selected = test == ChainCase::wrong_slot ? 0x6000000u : display;
        const auto result = execute_indexed_chain(c, plan, selected, render);
        check(failure.empty() && calls == 2 && result.grids == 1 && result.writes.size() == 3);
        std::vector<Snapshot> staged;
        for (const auto& r : result.writes) staged.push_back({r.address, r.bytes});
        check(resource_range(target, bytes, staged)[0] == 91);
        check(resource_range(display, bytes, staged)[0] == 91);
        check(resource_range(cmask, 4096, staged)[0] == 0xff);
    } catch (const Error& e) {
        check(!failure.empty() && failure == e.reason);
        const bool late = test == ChainCase::short_output || test == ChainCase::stale_mask;
        check(calls == (late ? 2u : 0u));
    }
    check(c == original);
}

void varied_ppm() {
    const auto layout = rgba_tiles(target,3,2);
    Resource surface{target,std::vector<uint8_t>(layout.size,0x3d)};
    for (Word y=0; y<2; ++y)
        for (Word x=0; x<3; ++x) {
            auto* pixel = surface.bytes.data() + guest_surface_offset(layout,x,y);
            pixel[0] = 0;
            pixel[1] = pixel[2] = 255;
            pixel[3] = uint8_t(y*3+x);
        }
    // Flat yellow with varying alpha and unrelated tile padding.
    check(indexed_display_ppm(surface,3,2,DisplayCapture::varied_only).empty());
    std::vector<uint8_t> uniform{'P','6','\n','3',' ','2','\n','2','5','5','\n'};
    for (unsigned i = 0; i < 6; ++i) uniform.insert(uniform.end(), {255,255,0});
    check(indexed_display_ppm(surface,3,2,DisplayCapture::snapshot) == uniform);
    surface.bytes[guest_surface_offset(layout,2,0)] = 17;
    surface.bytes[guest_surface_offset(layout,0,1)+1] = 10;
    surface.bytes[guest_surface_offset(layout,2,1)+2] = 128;
    const auto before = surface;
    const std::vector<uint8_t> expected{
        'P','6','\n','3',' ','2','\n','2','5','5','\n',
        255,255,0, 255,255,0, 255,255,17,
        255,10,0, 255,255,0, 128,255,0};
    check(indexed_display_ppm(surface,3,2,DisplayCapture::varied_only) == expected && surface == before);
    check(indexed_display_ppm(surface,3,2,DisplayCapture::snapshot) == expected && surface == before);
    surface.bytes.pop_back();
    for (auto mode : {DisplayCapture::varied_only, DisplayCapture::snapshot}) {
        try { (void)indexed_display_ppm(surface,3,2,mode); }
        catch (const Error& e) { check(std::string_view(e.reason) == "indexed_display_extent"); continue; }
        throw std::runtime_error("short indexed scanout accepted");
    }
}

enum class DisplayCase { adjacent, changed_target, split };

void root_display(DisplayCase test) {
    constexpr Word indices = 0x70000, label = 0x90000, table = 0xa0000;
    constexpr Word display = 0x4000000, cmask = 0x5000000, width = 128, height = 253;
    SubmissionCapture c{};
    c.commands.address = 0x40000;
    auto save = [&](Word address, std::initializer_list<Word> words) {
        Resource r{address, std::vector<uint8_t>(words.size() * 4)};
        std::memcpy(r.bytes.data(), words.begin(), r.bytes.size());
        c.resources.push_back(std::move(r));
    };
    save(table, {0x318,display >> 8, 0x390,0, 0x31b,0, 0x31c,0xa828,
                 0x31d,0, 0x31e,0x48, 0x3b0,((width-1) << 14) | (height-1), 0x3b8,0x4dc6c000,
                 0x31f,cmask >> 8, 0x398,0, 0x323,0, 0x324,0});
    save(indices, {0x10000,0x20002,0x30001});
    save(label, {0,0});
    c.resources.push_back({display, std::vector<uint8_t>(bytes, 0x3d)});
    c.resources.push_back({cmask, std::vector<uint8_t>(4096)});
    auto& root = c.commands.words;
    root = {0xc0021018,1,0,0, 0xc0039f00,table,0,0x80000000,12};
    auto draw = [&] {
        root.insert(root.end(), {0xc0002f00,1, 0xc0012600,indices,0, 0xc0001300,6,
                                 0xc0017a00,0x20000243,0x400, 0xc0033500,6,0,6,0});
        return root.size() - 5;
    };
    const auto first = draw();
    if (test == DisplayCase::changed_target) {
        save(table + 0x1000, {0x318,target >> 8});
        c.resources.push_back({target, std::vector<uint8_t>(bytes)});
        root.insert(root.end(), {0xc0039f00,table + 0x1000,0,0x80000000,1});
    }
    if (test == DisplayCase::split)
        root.insert(root.end(), {0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    const auto second = draw();
    root.insert(root.end(), {0xc004105c,1,0,1,17,0, 0xc0064900,0x528,0x42000000,label,0,9,0,0});

    const auto original = c;
    std::vector<Snapshot> initial;
    for (const auto& r : c.resources) initial.push_back({r.address,r.bytes});
    const auto plan = plan_indexed_segments({root, initial}, c.commands.address);
    check(plan.segments.size() == 1 && plan.draws == 2 && plan.wait && !plan.wait->offset &&
          plan.flip && plan.flip->offset == second + 5 && !plan.before_flip);
    const auto& release = std::get<SyncStep>(plan.segments.front().queue.steps.back());
    check(release.kind == SyncStep::release && release.interrupt && release.address == label);
    size_t calls = 0;
    auto render = [&](std::span<const IndexedBatchItem> batch,
                      std::span<const Snapshot> memory) -> IndexedPassResult {
        ++calls;
        check(test == DisplayCase::adjacent && calls == 1 && batch.size() == 2);
        check(find_resource_range(label,8,memory).empty());
        for (size_t i = 0; i < batch.size(); ++i)
            check(batch[i].segment == c.commands.address && batch[i].ordinal == i &&
                  batch[i].draw->indices.draw_offset == (i ? second : first));
        auto surface = indexed_target(*batch[0].draw, memory);
        check(surface.address == display && surface.key_address == cmask &&
              surface.width == width && surface.height == height &&
              std::ranges::all_of(surface.linear, [](auto b) { return b == 0; }));
        surface.linear.front() = 91;
        surface.linear[surface.linear.size() - 2] = 127;
        return {indexed_writeback(surface, surface.linear),2,3};
    };
    try {
        const auto result = execute_indexed_chain(c, plan, display, render);
        check(test == DisplayCase::adjacent && calls == 1 && !result.grids && result.writes.size() == 2);
        check(result.changed_pixels == std::vector<size_t>{2} && result.distinct_rgb == std::vector<size_t>{3});
        // The clear applies only to active texels. Three rows of tile padding must survive.
        const auto layout = rgba_tiles(display,width,height);
        Resource expected{display, std::vector<uint8_t>(bytes, 0x3d)};
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x)
                std::fill_n(expected.bytes.data() + guest_surface_offset(layout,x,y), 4, 0);
        expected.bytes.front() = 91;
        expected.bytes[guest_surface_offset(layout,width-1,height-1) + 2] = 127;
        check(result.writes[0] == expected &&
              result.writes[1] == Resource{cmask, std::vector<uint8_t>(4096,0xff)});
    } catch (const Error& e) {
        check(test != DisplayCase::adjacent && calls == 0 && e.offset == second &&
              std::string_view(e.reason) == "indexed_display_mismatch");
    }
    check(c == original);
}
}

int main() {
    varied_ppm();
    offscreen_chain(OffscreenCase::valid);
    offscreen_chain(OffscreenCase::draw_grid,"missing_indexed_acquire");
    offscreen_chain(OffscreenCase::grid_grid,"missing_indexed_acquire");
    offscreen_chain(OffscreenCase::grid_draw,"missing_indexed_acquire");
    offscreen_chain(OffscreenCase::no_dispatch,"missing_indexed_grid_proof");
    offscreen_chain(OffscreenCase::label_alias,"indexed_label_alias");
    offscreen_chain(OffscreenCase::table_alias,"indexed_write_table_alias");
    offscreen_chain(OffscreenCase::scanout);
    offscreen_chain(OffscreenCase::guard_alias,"indexed_guard_alias");
    offscreen_chain(OffscreenCase::missing_guard,"missing_indexed_guard_proof");
    root_display(DisplayCase::adjacent);
    root_display(DisplayCase::changed_target);
    root_display(DisplayCase::split);
    chained_passes(ChainCase::valid);
    chained_passes(ChainCase::grid_barrier, "missing_indexed_acquire");
    chained_passes(ChainCase::draw_barrier, "missing_indexed_acquire");
    chained_passes(ChainCase::predicate_true, "unsupported_indexed_predicate");
    chained_passes(ChainCase::predicate_alias, "indexed_predicate_alias");
    chained_passes(ChainCase::index_alias, "indexed_index_alias");
    chained_passes(ChainCase::label_alias, "indexed_label_alias");
    chained_passes(ChainCase::wrong_slot, "indexed_display_mismatch");
    chained_passes(ChainCase::short_output, "indexed_write_extent_mismatch");
    chained_passes(ChainCase::stale_mask, "indexed_write_extent_mismatch");
    for (bool label : {false, true}) {
        SubmissionCapture input{};
        input.commands.address = 0x40000;
        input.commands.words = {0xc0039f00,constants,0,0x80000000,1};
        input.resources.push_back({constants, std::vector<uint8_t>(8)});
        IndexedQueue queue;
        if (label) queue.steps.emplace_back(SyncStep{SyncStep::release,0,8,constants,1,UINT64_MAX});
        queue.steps.emplace_back(IndexedDrawStep{});
        bool rejected = false;
        try {
            execute_indexed_passes(input,queue,[&](auto, auto) -> IndexedPassResult {
                check(!label);
                return {input.resources,0,0};
            });
        } catch (const Error& error) {
            rejected = std::string_view(error.reason) == (label ? "missing_range" : "indexed_write_table_alias");
        }
        check(rejected);
    }
    ordered_passes(true, true, false);
    ordered_passes(false, true, false);
    ordered_passes(true, false, false);
    ordered_passes(true, true, true);
    auto c = fixture();
    const auto original = c;
    const std::array<float,4> value{1, 0.5f, 0, 0.25f};
    std::vector<uint8_t> storage(bytes, 0xad);
    std::vector<Snapshot> memory{
        {header, c.resources[0].bytes}, {code, c.resources[1].bytes},
        {target, storage}, {constants, {reinterpret_cast<const uint8_t*>(value.data()), sizeof(value)}}};
    auto evaluate = [&] {
        const auto queue = CommandReducer{}.reduce_indexed({c.commands.words, memory}, c.commands.address);
        return indexed_clear(c, std::get<GridStep>(queue.steps.at(0)), memory);
    };
    const auto result = evaluate();
    check(result.address == target && result.bytes.size() == bytes);
    constexpr std::array<uint8_t,4> bgra{0, 128, 255, 64};
    for (std::size_t i = 0; i < bytes; ++i) check(result.bytes[i] == bgra[i % 4]);
    auto reject = [&](std::string_view reason) {
        try { evaluate(); }
        catch (const Error& e) { check(reason == e.reason && e.offset == 30); return; }
        throw std::runtime_error("invalid indexed clear accepted");
    };
    auto change = [&](unsigned at, Word v, std::string_view reason) {
        const auto saved = std::exchange(c.commands.words.at(at), v);
        reject(reason);
        c.commands.words[at] = saved;
    };
    change(2, 1, "invalid_indexed_clear_origin");
    change(5, 16, "unsupported_indexed_clear_layout");
    change(10, 0, "invalid_indexed_program");
    change(15, 0, "unsupported_indexed_clear_layout");
    change(21, 0xd1b00fac, "unsupported_linear_bgra_image");
    change(26, target, "indexed_clear_alias");
    change(28, 2, "buffer_bounds");
    change(31, 15, "invalid_indexed_clear_extent");
    change(34, 0x61, "invalid_indexed_clear_grid");
    {
        auto& words = c.commands.words;
        std::array<Word,4> raw{0x3f801fff,0xbf803fff,0xffffffff,0xdeadbeef};
        const auto saved = memory.back().data;
        memory.back().data = {reinterpret_cast<const uint8_t*>(raw.data()), sizeof(raw)};
        auto verify = [&](Word expected) {
            const auto clear = evaluate();
            check(clear.address == target && clear.bytes.size() == bytes);
            for (size_t i = 0; i < bytes; ++i)
                check(clear.bytes[i] == uint8_t(expected >> (8 * (i % 4))));
        };
        words[19] = 0xc0000000 | (29u << 20);
        words[21] = 0xd000022c;
        verify(0xbc013c00); // Both values are just below the next half in magnitude.
        raw = {0x7f800001,0x80000000,1,2};
        verify(0x80007c01); // Retain NaN payload and signed zero.
        change(21, 0xd0000204, "unsupported_linear_data_image");
        change(31, 15, "invalid_indexed_clear_extent");
        change(24, 1, "unsupported_linear_data_image");
        words[19] = 0xc0000000 | (22u << 20);
        words[21] = 0xd0000204;
        verify(0x7f800001);
        change(21, 0xd000022c, "unsupported_linear_data_image");
        change(33, 2, "invalid_indexed_clear_extent");
        words[19] = 0xc0000000 | (27u << 20);
        words[21] = 0x9000022c; // Valid sampled RG16_UINT, never a clear destination.
        reject("unsupported_linear_bgra_image");
        words[19] = original.commands.words[19];
        words[21] = original.commands.words[21];
        memory.back().data = saved;
    }
    memory[1].data = original.resources[1].bytes;
    c.resources[1].bytes[0] ^= 1;
    reject("changed_indexed_clear_program");
    memory[1].data = c.resources[1].bytes;
    reject("unsupported_indexed_clear_kernel");
    c.resources[1].bytes[0] ^= 1;
    memory.back().data = memory.back().data.first(12);
    reject("missing_range");
    memory.back().data = {reinterpret_cast<const uint8_t*>(value.data()), sizeof(value)};
    memory[2].data = std::span(storage).first(bytes-1);
    reject("missing_range");
    check(c.resources == original.resources && c.commands == original.commands &&
          storage == std::vector<uint8_t>(bytes, 0xad));

    // Full R_X blocks, with a high address byte and nontrivial BGRA conversion.
    constexpr Address tiled = (Address{0xa5} << 40) | target;
    constexpr Word side = 768;
    constexpr size_t tiled_bytes = side * side * 4;
    auto& w = c.commands.words;
    w[19] |= Word(tiled >> 40);
    w[20] = ((side - 1) << 14) | ((side - 1) >> 2);
    w[21] = 0xd1b00f2e;
    w[31] = w[32] = side / 8;
    storage.assign(tiled_bytes, 0xad);
    memory[2] = {tiled, storage};
    const auto tiled_original = c;
    const auto cleared = evaluate();
    check(cleared.address == tiled && cleared.bytes.size() == tiled_bytes);
    for (size_t i = 0; i < tiled_bytes; ++i) check(cleared.bytes[i] == bgra[i % 4]);
    change(18, (target >> 8) + 1, "tiled_alignment");
    change(19, w[19] ^ (1u << 20), "unsupported_indexed_clear_image");
    change(20, w[20] - 1, "invalid_indexed_clear_extent"); // partial tile
    change(20, (1151u << 14) | (1151u >> 2), "invalid_indexed_clear_extent"); // over budget
    for (unsigned i : {22u, 23u, 24u, 25u}) change(i, 1, "unsupported_indexed_clear_image");
    change(31, side / 8 - 1, "invalid_indexed_clear_extent");
    change(32, side / 8 + 1, "invalid_indexed_clear_extent");
    change(33, 2, "invalid_indexed_clear_extent");
    memory[2].data = std::span(storage).first(tiled_bytes - 1);
    reject("missing_range");
    check(c == tiled_original && std::ranges::all_of(storage, [](auto b) { return b == 0xad; }));
}
