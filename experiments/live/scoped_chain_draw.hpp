#pragma once
#include "../gpu/realtime_surface_write.hpp"
#include "scoped_chain_shader.hpp"
#include "scoped_chain_arguments.hpp"
#include "scoped_gpu_failure.hpp"
#include "scoped_chain_effect.hpp"
#include "scoped_release.hpp"
#include "scoped_video.hpp"
#include "scoped_write_set.hpp"
#include "services/scoped_shader.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <optional>

namespace ps5::runtime::live_profile {
inline void validate_scoped_triangle(const ScopedChainTriangle& triangle) {
    for (const auto& p : triangle.position)
        if (!(p[3] == 1 && p[2] >= 0 && p[2] <= 1 && std::abs(p[0]) <= 16 && std::abs(p[1]) <= 16))
            throw std::runtime_error("unsupported_scoped_triangle_clip");
}

// One triangle, one sample, flat color, no blending or depth. Use the
// viewport's pixel centers and the top-left fill rule in fixed point.
// The original tiled padding and uncovered texels must survive the draw.
inline void raster_scoped_triangle(const ScopedChainTriangle& triangle, gpu::TiledSurface surface,
                                   std::vector<uint8_t>& pixels, std::span<const uint8_t> original = {}) {
    const bool first = !original.empty();
    if (surface != gpu::rgba_tiles(surface.address, surface.width, surface.height) ||
        (first ? (!pixels.empty() || original.size() != surface.size) : pixels.size() != surface.size))
        throw std::runtime_error("invalid_scoped_triangle_surface");
    validate_scoped_triangle(triangle);
    struct Point { int64_t x, y; };
    Point v[3];
    const auto& [ox,oy,w,h] = triangle.viewport;
    const auto width = w ? w : surface.width, height = h ? h : surface.height;
    for (unsigned i = 0; i < 3; ++i) {
        const auto& p = triangle.position[i];
        v[i] = {std::llround(ox * 256 + (1.0 + p[0]) * width * 128),
                std::llround(oy * 256 + (1.0 - p[1]) * height * 128)};
    }
    auto edge = [](Point a, Point b, Point p) {
        return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
    };
    const auto area = edge(v[0], v[1], v[2]);
    if (!area) {
        if (first) pixels.assign(original.begin(), original.end());
        return;
    }
    if (area < 0) std::swap(v[1], v[2]);
    // Each edge is affine in x. Solve its inclusive integer half-plane
    // once per scanline. Subtract one on excluded edges for exact top-left
    // coverage, including shared diagonals and horizontal boundaries.
    struct Span { uint32_t left, right; };
    auto scan = [&](uint32_t y) {
        const auto& [left,top,right,bottom] = triangle.scissor;
        if (y < top || y >= bottom) return Span{};
        Span row{left, std::min(right,surface.width)};
        for (unsigned i = 0; i < 3; ++i) {
            const auto a = v[i], b = v[(i + 1) % 3];
            const bool inclusive = b.y < a.y || (b.y == a.y && b.x > a.x);
            const int64_t start = edge(a, b, {128, 256ll * y + 128}) - !inclusive;
            const int64_t step = 256 * (a.y - b.y);
            if (start < 0) {
                if (step <= 0) return Span{};
                const auto left = 1 + (-start - 1) / step;
                if (left >= row.right) return Span{};
                row.left = std::max(row.left, uint32_t(left));
            } else if (step < 0) {
                const auto right = 1 + start / -step;
                if (right <= row.left) return Span{};
                if (right < row.right) row.right = uint32_t(right);
            }
        }
        return row;
    };
    const auto& offsets = gpu::realtime_detail::tile_offsets<4,128>();
    const auto color = triangle.rgba;
    const std::array<uint32_t,4> block{color,color,color,color};
    // On the first pass, append each tile exactly once. A fully covered
    // tile needs no initialization from the guest. Partial or untouched
    // tiles start from the captured pixels, including all padding.
    if (first) pixels.reserve(surface.size);
    std::vector<uint32_t> solid;
    size_t offset = 0;
    for (uint32_t y = 0; y < surface.height; y += 128) {
        const auto count = std::min(128u, surface.height - y);
        std::array<Span,128> rows;
        Span full{0, surface.width}, any{surface.width, 0};
        for (uint32_t i = 0; i < count; ++i) {
            const auto row = rows[i] = scan(y+i);
            full.left = std::max(full.left, row.left);
            full.right = std::min(full.right, row.right);
            if (row.left < row.right) {
                any.left = std::min(any.left, row.left);
                any.right = std::max(any.right, row.right);
            }
        }
        for (uint32_t x = 0; x < surface.width; x += 128, offset += 65536) {
            const bool covered = count == 128 && x >= full.left && x + 128 <= full.right;
            if (first) {
                if (covered && solid.empty()) solid.assign(65536/4, color);
                const auto* src = covered ? reinterpret_cast<const uint8_t*>(solid.data()) : original.data() + offset;
                pixels.insert(pixels.end(), src, src + 65536);
                if (covered) continue;
            }
            if (x >= any.right || x + 128 <= any.left) continue;
            auto* dst = pixels.data() + offset;
            if (covered) {
                for (size_t i = 0; i < 65536; i += 4) std::memcpy(dst + i, &color, 4);
                continue;
            }
            // A 16-byte swizzle block contains four consecutive texels.
            // Preserve both ends of every partial block and all tile padding.
            for (uint32_t i = 0; i < count; ++i) {
                auto col = std::max(x, rows[i].left);
                const auto end = std::min(x + 128, rows[i].right);
                if (col >= end) continue;
                if (col % 4) {
                    const auto n = std::min(4 - col % 4, end - col);
                    std::memcpy(dst + offsets[i][(col-x)/4] + 4*(col%4), block.data(), 4*n);
                    col += n;
                }
                for (; col + 4 <= end; col += 4)
                    std::memcpy(dst + offsets[i][(col-x)/4], block.data(), 16);
                if (col < end) std::memcpy(dst + offsets[i][(col-x)/4], block.data(), 4*(end-col));
            }
        }
    }
}

// A submission can switch between display and offscreen targets and
// consume an earlier pass. Hold the final image of each tile allocation
// privately until every draw and synchronization packet is checked.
struct ScopedChainState {
    std::map<uint32_t,uint32_t> cx{initial_scissors.begin(),initial_scissors.end()}, sh;
    // AnyPS5 7251c7a8 QueueState.hpp reset values.
    std::map<uint32_t,uint32_t> uc{{0x24a,0},{0x24b,0}};
    uint32_t instances{};
    uint64_t argument_base{};
    gpu::DrawState indices;
    uint64_t last_target{}, render_target{};
    uint32_t render_handle{}, render_index{};
    bool draw_seen{}; // Includes validated inactive indirect draws across REWIND.
    size_t remaining = gpu::max_submission_bytes;
    size_t tables{};
    // The chain parser allows 64 draws of up to 64 MiB each. Preserve
    // that work bound across lists with multiple primitives per packet.
    uint64_t raster_bytes = 64ull * (64u << 20);
    struct Image {
        gpu::TiledSurface surface{};
        std::vector<uint8_t> pixels;
        std::span<const uint8_t> original;
        bool zero_base{};
        std::optional<ScopedChainTriangle> deferred;
        uint64_t dcc_keys{};

        // A first flat primitive can be overwritten before anyone samples
        // it. A read, blend or partial overwrite must see its exact pixels.
        void materialize() {
            if (!deferred) return;
            raster_scoped_triangle(*deferred, surface, pixels, original);
            deferred.reset();
        }
        void triangle(const ScopedChainTriangle& value) {
            if (pixels.empty() && !deferred && zero_base) {
                validate_scoped_triangle(value);
                if (value.rgba) deferred = value;
                return;
            }
            materialize();
            raster_scoped_triangle(value, surface, pixels, pixels.empty() ? original : std::span<const uint8_t>{});
        }
        std::span<uint8_t> writable(bool clear) {
            if (clear && pixels.empty() && zero_base) {
                deferred.reset();
                return {};
            }
            materialize();
            if (pixels.empty()) pixels.assign(original.begin(), original.end());
            return pixels;
        }
    };
    std::map<uint64_t, Image> images;
    size_t bytes{};
    // A consumer can sample a prior pass, never a partially forwarded
    // range or the allocation it is rendering into.
    auto read(uint64_t target, uint64_t at, size_t n, auto&& guest) {
        if (!at || !n || at > UINT64_MAX - n)
            throw std::runtime_error("invalid_scoped_chain_input");
        for (auto& [base, prior] : images) {
            const auto size = prior.pixels.empty() ? prior.original.size() : prior.pixels.size();
            if (at >= base + size || at + n <= base) continue;
            if (prior.dcc_keys || target == base || at < base || n > size - (at-base))
                throw std::runtime_error("scoped_chain_input_alias");
            prior.materialize();
            const auto source = prior.pixels.empty() ? prior.original : std::span<const uint8_t>(prior.pixels);
            const auto begin = source.begin() + (at-base);
            return decltype(guest(at, n))(begin, begin + n);
        }
        return guest(at, n);
    }
    // Only the current segment owns these expanded bytes. A plain read
    // must never reinterpret compressed memory or an unrelated key plane.
    std::span<const uint8_t> expanded_texture(gpu::TiledSurface target,
                                               gpu::TiledSurface source, uint64_t keys) const {
        const auto layout = gpu::rgba8_dcc_layout(source.address,keys,source.width,source.height);
        for (auto [at,n] : {layout.color,layout.keys})
            if (at < target.address+target.size && target.address < at+n)
                throw std::runtime_error("scoped_chain_input_alias");
        const auto it = images.find(source.address);
        if (it == images.end() || it->second.surface != source || it->second.dcc_keys != keys ||
            it->second.pixels.size() != source.size || it->second.deferred)
            throw std::runtime_error("missing_scoped_chain_dcc_producer");
        return it->second.pixels;
    }
    void stage(ScopedWriteSet& journal) {
        for (auto& [address,image] : images) {
            image.materialize();
            if (image.dcc_keys) journal.finish_chain_dcc(address,image.pixels);
            else if (image.pixels.empty() && image.zero_base) journal.stage_unchanged_zero(address);
            else {
                if (image.pixels.empty()) image.pixels.assign(image.original.begin(), image.original.end());
                journal.stage_owned_chain_surface(address, std::move(image.pixels));
            }
        }
        bytes = 0;
        raster_bytes = 64ull * (64u << 20);
        images.clear();
    }
};

inline void stage_chain_triangles(const ChainDraw& draw, std::span<const uint8_t> vs,
        std::span<const uint8_t> ps, auto&& read, auto&& emit) {
    const auto& r = draw.raster;
    if (draw.vertex_count > draw.vertex.size() || draw.pixel_count > draw.pixel.size() ||
        draw.input_count > draw.interpolants.size())
        throw std::runtime_error("unsupported_scoped_chain_triangles");
    const auto user = std::span(draw.vertex).first(draw.vertex_count);
    // A load must match a complete packed view in the declared user bank.
    // Reuse one protected snapshot across lanes and primitives. A second
    // allocation would invalidate the borrowed input scratch span.
    decltype(read(uint64_t{},size_t{})) data{};
    uint64_t base{};
    auto fetch = [&](uint64_t at, uint32_t size) -> std::span<const uint8_t> {
        if (data.empty()) {
            const std::array view{uint32_t(at>>4),uint32_t(at>>36) | ((size>>4)<<12)};
            if (!at || std::search(user.begin(),user.end(),view.begin(),view.end()) == user.end())
                throw std::runtime_error("invalid_scoped_chain_input");
            data = read(at,size);
            base = at;
        }
        if (at!=base || data.size()!=size) throw std::runtime_error("invalid_scoped_chain_input");
        return data;
    };
    if (!draw.ids.empty() && draw.ids.size()!=r.vertex_count)
        throw std::runtime_error("invalid_scoped_chain_indices");
    for (uint32_t i = 0; i < r.vertex_count; i += 3) {
        auto triangle = execute_chain_triangle(vs,ps,user,fetch,r.first_vertex+i,
            std::span(draw.interpolants).first(draw.input_count), std::span(draw.pixel).first(draw.pixel_count),
            draw.ids.empty() ? draw.ids : draw.ids.subspan(i,3));
        triangle.scissor = draw.scissor;
        triangle.viewport = {r.x,r.y,r.width,r.height};
        emit(triangle);
    }
}

// Apply persistent setup packets in order, keeping the consumed range
// local to this draw. The caller owns a private register copy until commit.
inline ChainDrawRange reduce_chain_draw(ScopedChainState& state, ScopedQueueRegisters& registers,
        ChainDrawPackets& packets, auto&& input, auto&& require) {
    using W = uint32_t;
    if (packets.inherited_base) state.argument_base = packets.inherited_base;
    auto& words = packets.words;
    auto& cx = state.cx;
    cx.try_emplace(0x292,2); // viewport scissor enabled by default
    auto& sh = state.sh;
    auto& uc = state.uc;
    if (packets.inherited_offset) uc[0x24a] = *packets.inherited_offset;
    auto& indices = state.indices;
    const auto& inherited = packets.inherited_indices;
    if (inherited.base) indices.base = inherited.base;
    if (inherited.capacity) indices.capacity = inherited.capacity;
    if (inherited.type) uc[0x243] = indices.type = inherited.type;
    auto& instances = state.instances;
    auto& tables = state.tables;
    while (words.size() > 3 && !chain_draw_length(words.front())) {
        const auto h = words.front();
        const size_t n = 2 + ((h >> 16) & 0x3fff);
        require(n <= words.size());
        const auto p = words.first(n);
        if (h == 0xc0039f00 || h == 0xc0036300 || h == 0xc0036400) {
            require(!(p[1]&3) && ++tables <= gpu::max_submission_resources && p[3] == 0x80000000 && p[4] && p[4] <= 0x3fff);
            const auto data = input(p[1] | (uint64_t(p[2]) << 32), 8ull * p[4]);
            require(data.size() == 8ull * p[4]);
            auto& bank = h == 0xc0039f00 ? cx : h == 0xc0036300 ? sh : uc;
            for (size_t i = 0; i < data.size(); i += 8) {
                std::array<W,2> pair;
                std::memcpy(pair.data(), data.data()+i, 8);
                require(pair[0] < 0x400);
                bank[pair[0]] = pair[1];
                if (h == 0xc0036400 && pair[0] == 0x243) indices.type = pair[1];
            }
        } else if (chain_index_setup(h)) {
            update_chain_indices(indices,p,require);
            if (h == 0xc0017a00) uc[0x243] = indices.type;
        } else if ((h & 0xc000ffff) == 0xc0007600 && n >= 3) {
            require(p[1] < 0xac && registers.update(p[1], p.subspan(2)));
            for (size_t i = 2; i < n; ++i) sh[p[1] + i - 2] = p[i];
        } else if (h == 0xc0017900 && (p[1] == 0x24a || p[1] == 0x242 || p[1] == 0x24b)) uc[p[1]] = p[2];
        else if (h == 0xc0021100) state.argument_base = chain_argument_base(p,require);
        else if (h == 0xc0002f00) instances = p[1];
        else require(false);
        words = words.subspan(n);
    }

    // Compute bindings are captured independently. A graphics SH table
    // must not silently override a mask or resource control before dispatch.
    if (packets.before_compute) require(sh.lower_bound(0x200) == sh.end());
    if (!words.empty() && words.front()==0xc0042700) {
        validate_chain_direct(words,require);
        require(instances==1 && uc.contains(0x242) && uc.at(0x242)==4 && !uc.at(0x24b));
        ChainDrawRange range{0,words[4]};
        append_chain_indices(range,indices,words,uc.at(0x24a),input,require);
        return range;
    }
    if (!words.empty() && chain_draw_length(words.front()) > 3) {
        const bool indexed = words.front()==0xc0032500 ||
            (words.front()==0xc0017904 && words.size()>=4 && words[3]==0xc0083800);
        if (indexed) require(uc.contains(0x242) && uc.at(0x242)==4 && !uc.at(0x24b));
        return chain_indirect_range(words,state.argument_base,input,require,indices,uc.at(0x24a));
    } else {
        require(words.size() == 3 && words[0] == 0xc0012d00 && words[2] == 2 && instances == 1);
        require(uc.contains(0x24a));
        return {uc.at(0x24a),words[1]};
    }
}

// Packet and raster state are checked independently of the shader lowering.
// The guest remains paused. All dependencies are protected through commit.
inline void stage_scoped_chain_draw(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedChainState& state, ScopedQueueRegisters& registers,
        ChainDrawPackets packets, ScopedWriteSet& journal,
        auto&& owned, std::span<const services::ScopedMap::Pin> scanout = {}) {
    auto& words = packets.words;
    const auto total = words.size();
    auto require = [&](bool ok, unsigned line = __builtin_LINE()) {
        if (!ok) throw ScopedDrawFailure("unsupported_scoped_chain_draw", total - words.size(), line);
    };
    auto& remaining = state.remaining;
    // Index views have element alignment. All other packet operands
    // validate dword alignment before using this protected reader.
    auto operand = [&](uint64_t at, size_t bytes) {
        require(at && bytes && bytes <= remaining);
        remaining -= bytes;
        journal.protect_draw_input(at, bytes);
        std::vector<uint8_t> data(bytes);
        engine.read(at, data);
        return data;
    };
    using W = uint32_t;
    using Bank = std::map<W,W>;
    auto& cx = state.cx;
    auto& sh = state.sh;
    auto& uc = state.uc;
    auto get = [&](const Bank& bank, W key, unsigned line = __builtin_LINE()) {
        if (!bank.contains(key)) throw ScopedDrawFailure("missing_scoped_chain_register", total - words.size(), line);
        return bank.at(key);
    };
    auto draw_input = [&](uint64_t at, size_t bytes) {
        // Pending render images have not reached the write journal yet.
        // Never substitute stale guest memory for an argument or index.
        for (const auto& [base,image] : state.images)
            require(at >= base ? at-base >= image.surface.size : base-at >= bytes);
        return operand(at,bytes);
    };
    const auto range = reduce_chain_draw(state,registers,packets,draw_input,require);
    if (!range.count) {
        require(words.size()==5 || words.size()==16); // inactive indirect draw
        return;
    }
    auto input = [&](uint64_t at, size_t bytes) {
        require(!(at&3));
        return operand(at,bytes);
    };
    auto c = [&](W key) { return get(cx,key); };
    // GFX10 CB_COLOR0, SW_64KB_R_X, single-level RGBA8, full target.
    const auto width = 1 + (c(0x3b0) >> 14), height = 1 + (c(0x3b0) & 0x3fff);
    require(c(0x390) < 256);
    const auto address = (uint64_t(c(0x390)) << 40) | (uint64_t(c(0x318)) << 8);
    const auto surface = gpu::rgba_tiles(address, width, height);
    // The first draw after a render wait must use the validated slot.
    // Later draws may switch to offscreen attachments.
    if (state.render_target && !state.last_target) require(address == state.render_target);
    uint64_t keys = 0;
    if (c(0x31c) == 0x10008028) {
        // State.cpp DecodeColorBuffer, single-sample, pipe-aligned DCC.
        require(c(0x31e) == 0x180028 && c(0x3a8) < 256);
        keys = (uint64_t(c(0x3a8)) << 40) | (uint64_t(c(0x325)) << 8);
        require(keys != 0);
    } else {
        require(surface.size <= (64u << 20) && mappings.owns_virtual(address, surface.size) &&
                engine.gpu_readable(address, surface.size) && engine.gpu_writable(address, surface.size));
        require(c(0x31c) == 0x8028 && c(0x31e) == 0x48 && !c(0x325));
    }
    require(!c(0x31b) && !c(0x31d) && !c(0x31f) && !c(0x321) && !c(0x398) && !c(0x3a0) &&
            !c(0x323) && !c(0x324) && c(0x3b8) == 0x4dc6c000 &&
            c(0x3b0) == (((width-1)<<14) | (height-1)));
    require(c(0x8e) == 15 && c(0x8f) == 15 && !(c(0x200) & 7) &&
            c(0x206) == 0x43f && c(0x1c5) == 4 && c(0x203) == 0x10);
    auto draw = resolve_chain_draw(c, [&](W reg) { return get(sh,reg); },
        get(uc,0x242), range.first, range.count, width, height, require);
    draw.ids = range.ids;
    const uint64_t work = uint64_t(surface.size) * (range.count/3);
    require(work <= state.raster_bytes);
    state.raster_bytes -= work;
    auto program = [&](W slot) {
        const W lo = get(sh, slot), hi = get(sh, slot+1);
        const auto record = shaders.verified_program(engine.memory(), {slot, lo, slot+1, hi}, owned);
        if (!record || record->record.code != ((uint64_t(hi & 255)<<40) | (uint64_t(lo)<<8)))
            throw std::runtime_error("unverified_scoped_chain_shader");
        journal.protect_draw_input(record->record.header, record->sizes.header);
        return input(record->record.code, record->sizes.code);
    };
    const auto vs = program(0xc8), ps = program(8);
    auto& image = state.images[address];
    if (!image.surface.size) {
        require(surface.size <= (64u << 20) - state.bytes);
        state.bytes += surface.size;
        image.surface = surface;
        image.dcc_keys = keys;
        if (keys) image.pixels = journal.capture_chain_dcc(gpu::rgba8_dcc_layout(address,keys,width,height),scanout);
        else image.original = journal.capture_chain_surface(address, surface.size, &image.zero_base);
    }
    require(image.surface == surface && image.dcc_keys == keys);
    // Each shader load consumes its input before the next one. Prior
    // private images are borrowed, guest reads use the protected snapshot.
    std::vector<uint8_t> scratch;
    auto guest = [&](uint64_t at, size_t bytes) -> std::span<const uint8_t> {
        scratch = input(at, bytes);
        return scratch;
    };
    auto read = [&](uint64_t at, size_t bytes) {
        return state.read(address, at, bytes, guest);
    };
    if (draw.rectangle) {
        stage_chain_effect(cx, draw, vs, ps, read, surface,
            [&](bool clear) { return image.writable(clear); }, &journal, state);
    } else {
        // validate_scoped_triangle proves all vertices are in the depth
        // interval, so enabling depth clamp cannot change coverage.
        require(!draw.raster.blend_equations->enabled && scoped_detail::chain_filled(c(0x205),false) &&
                (c(0x204) == 0xc080000 || c(0x204) == 0x80000));
        stage_chain_triangles(draw,vs,ps,read,[&](const auto& triangle) { image.triangle(triangle); });
    }
    state.last_target = address;
}
}
