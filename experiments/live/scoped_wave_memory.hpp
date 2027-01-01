#pragma once
#include "scoped_wave_dcc.hpp"
#include "scoped_wave.hpp"
#include "scoped_write_set.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string_view>
#include <vector>

namespace ps5::runtime::live_profile {

// One dispatch on a paused queue. Cache exact scalar reads and opaque
// images only until this dispatch ends. All writes remain private.
class ScopedWaveMemory {
    using Descriptor = std::array<uint32_t, 8>;
    struct Binding {
        Descriptor descriptor;
        bool store;
        uint32_t mask;
        ScopedWaveImage image;
        std::vector<uint8_t> data;
        std::vector<uint64_t> texels, written;
        gpu::BufferRange keys{};
        std::vector<uint8_t> original, metadata;
    };
    // First accesses only. The checked dispatcher rejects zero scalar
    // addresses, so address zero denotes an image binding by index.
    struct Access { uint64_t address; size_t bytes_or_index; };
    using Words = std::array<uint32_t,16>;
    struct Read {
        Words value{};
        ScopedWave::Provenance::Address source{};
        unsigned row{};
    };
    using Scalars = std::map<std::pair<uint64_t,size_t>,Read>;
public:
    class Snapshot {
        friend class ScopedWaveMemory;
        ScopedWave::Provenance::Masks consumed{};
        Scalars scalars;
        std::vector<Access> order;
        std::vector<Binding> images;
    public:
        uint16_t required_user() const { return consumed[0]; }
    };
private:
    ScopedWriteSet& journal;
    bool recording;
    ScopedWave::Provenance inputs;
    std::vector<Access> order;
    Scalars scalars;
    std::vector<Binding> images;
    size_t bytes{}, dcc_bytes{}, accesses{};
    struct Buffer {
        std::array<uint32_t,4> descriptor;
        uint64_t address;
        std::vector<gpu::BufferRange> parts;
        std::vector<uint8_t> original, data;
        std::vector<bool> written;
    };
    std::optional<Buffer> buffer;
    uint64_t failed_read{};
    size_t read_size{};
    Descriptor last{};
    std::array<uint32_t,3> coords{};
    bool storing{}, binding_failed{};
    uint32_t mask{};

    Binding& bind(bool store, std::span<const uint32_t,8> descriptor, uint32_t dmask) {
        if (buffer) throw std::runtime_error("unsupported_scoped_wave_buffer");
        for (auto& b : images)
            if (b.store == store && b.mask == dmask &&
                !std::memcmp(b.descriptor.data(), descriptor.data(), sizeof(Descriptor))) return b;
        binding_failed = true;
        storing = store;
        std::ranges::copy(descriptor, last.begin());
        mask = dmask;
        if (images.size() >= 8) throw std::runtime_error("scoped_wave_image_limit");
        std::optional<ScopedWaveDcc> dcc;
        if (store && (descriptor[6] & (1u<<21)))
            dcc=plan_wave_dcc(descriptor,store,dmask);
        auto image = dcc ? dcc->image : ScopedWaveImage(descriptor, store, dmask);
        const auto keys = dcc ? dcc->keys : gpu::BufferRange{};
        const auto n = image.bytes;
        if (!n || n > (4u << 20) || (dcc ? n > (16u << 20) - dcc_bytes : n > (8u << 20) - bytes) ||
            !image.address || image.address > UINT64_MAX - n)
            throw std::runtime_error("invalid_scoped_wave_image");
        for (const auto& b : images) {
            if (!(store || b.store)) continue;
            for (auto a : {gpu::BufferRange{image.address,n},keys})
                for (auto other : {gpu::BufferRange{b.image.address,b.image.bytes},b.keys})
                    if (a.bytes && other.bytes && a.address < other.address+other.bytes &&
                        other.address < a.address+a.bytes)
                        throw std::runtime_error("scoped_wave_image_alias");
        }
        Binding b{last,store,dmask,std::move(image),std::vector<uint8_t>(n),{},{},keys,{},{}};
        journal.read_wave_range(b.image.address,b.data,store);
        if (dcc) {
            b.original=b.data;
            b.metadata.resize(keys.bytes);
            journal.read_wave_range(keys.address,b.metadata,true);
            // Unknown keys can only be retired after proving a complete
            // overwrite. Stores cannot read or alias this private image.
            if (expandable_wave_keys(b.metadata)) expand_wave_dcc(*dcc,b.data,b.metadata);
        }
        images.push_back(std::move(b));
        if (recording) order.push_back({0,images.size()-1});
        // At most 16 MiB of retained DCC color and one key per 256 bytes.
        // Original planes are dropped as soon as the journal owns them.
        if (dcc) dcc_bytes+=n;
        else bytes+=n;
        binding_failed = false;
        return images.back();
    }

    static void prepare_dcc(Binding& b, std::span<const uint64_t> written) {
        if (!b.keys.bytes) return;
        if (b.original.size()!=b.data.size() || b.metadata.size()!=b.keys.bytes)
            throw std::runtime_error("invalid_scoped_wave_dcc_storage");
        // Each accepted coordinate is in bounds and unique. Require the
        // same number of physical texels in whole 256-byte blocks. Only
        // then is the rest of the allocation exclusively padding.
        size_t blocks = 0;
        bool whole = written.size() == b.metadata.size();
        for (auto bits : written) {
            if (bits == UINT64_MAX) ++blocks;
            else if (bits) { whole = false; break; }
        }
        if (!whole || blocks*32 != b.image.texel_count()) {
            if (!expandable_wave_keys(b.metadata))
                throw std::runtime_error("unsupported_scoped_wave_dcc_keys");
            return;
        }
        for (size_t i=0; i<written.size(); ++i)
            if (!written[i]) std::memcpy(b.data.data()+256*i,b.original.data()+256*i,256);
    }

    void stage_binding(Binding& b) {
        if (!b.keys.bytes) journal.stage_wave_image(b.image.address,b.data);
        else {
            journal.stage_wave_dcc(b.image.address,b.data,b.original,b.keys,b.metadata);
            // Replay must expand the current planes before applying its
            // written-texel mask. Never retain old rollback images.
            std::vector<uint8_t>().swap(b.original);
            std::vector<uint8_t>().swap(b.metadata);
        }
    }

public:
    explicit ScopedWaveMemory(ScopedWriteSet& writes) : journal(writes), recording(false) {}

    void begin_recording() {
        // Recompute provenance from the actual run after a miss. The
        // checked input prefix is still protected in the same journal.
        scalars.clear();
        images.clear();
        bytes = dcc_bytes = 0;
        recording = true;
    }

    ScopedWave::Provenance* provenance() { return recording ? &inputs : nullptr; }

    void scalar(uint64_t address, std::span<uint32_t> out) {
        const auto n = out.size_bytes();
        const auto key = std::pair{address, n};
        auto it = scalars.find(key);
        if (it == scalars.end()) {
            failed_read = address;
            read_size = n;
            if (!address || address % 4 || !n || out.size() > 16 || scalars.size() >= 256)
                throw std::runtime_error("invalid_scoped_wave_scalar");
            std::array<uint32_t,16> value{};
            journal.read_wave_range(address, {reinterpret_cast<uint8_t*>(value.data()), n}, false);
            const unsigned row = scalars.size()+1;
            it = scalars.emplace(key, Read{value,inputs.address,row}).first;
            if (recording) order.push_back({address,n});
            read_size = 0;
        }
        if (recording) {
            inputs.row = it->second.row;
            // Two pointer expressions reached the same extent. They could
            // split after relocation, so require a strict snapshot instead.
            if (inputs.address != it->second.source) inputs.ambiguous = true;
        }
        std::copy_n(it->second.value.begin(), out.size(), out.begin());
    }

    void image(bool store, std::span<const uint32_t,8> descriptor, std::span<const uint32_t> coordinates,
               uint32_t dmask, std::span<uint32_t> data) {
        if (coordinates.size() < 2 || coordinates.size() > 3 || ++accesses > (1u << 20))
            throw std::runtime_error("scoped_wave_access_limit");
        coords = {coordinates[0], coordinates[1], coordinates.size() > 2 ? coordinates[2] : 0};
        auto& b = bind(store, descriptor, dmask);
        if (store && b.image.in_bounds(coordinates)) {
            // Only real stores can race. Use one bit per logical texel,
            // bounded by the minimum four bytes per pixel, including padding.
            if (b.texels.empty()) b.texels.resize((b.data.size() / 4 + 63) / 64);
            const auto index = b.image.texel_index(coordinates);
            const uint64_t bit = uint64_t{1} << (index % 64);
            if (index / 64 >= b.texels.size() || (b.texels[index / 64] & bit))
                throw std::runtime_error("unsupported_scoped_wave_scatter");
            b.texels[index / 64] |= bit;
            if ((recording || b.keys.bytes) && b.written.empty()) b.written.resize((b.data.size()+255)/256);
        }
        b.image.access(b.data, coordinates, data, b.written);
    }

    // One linear, structured 32_32_32_32_UINT destination. Retain every
    // untouched record and reject duplicate indices across all groups.
    void store_buffer(std::span<const uint32_t,4> descriptor, uint32_t index,
                      const std::array<uint32_t,4>& value) {
        if (!buffer) {
            const uint64_t address = descriptor[0] | (uint64_t(descriptor[1] & 0xffff) << 32);
            const auto records = descriptor[2];
            if (!images.empty() || !address || address % 256 || descriptor[1] >> 16 != 16 ||
                descriptor[3] != ((75u << 12) | 0xfac) || !records || records > (4u << 20) / 16 ||
                address > (1ull << 48) - records * 16)
                throw std::runtime_error("unsupported_scoped_wave_buffer");
            auto& b = buffer.emplace();
            std::ranges::copy(descriptor,b.descriptor.begin());
            b.address = address;
            b.original.resize(records * 16);
            b.written.resize(records);
            b.parts = journal.read_wave_buffer(address,b.original);
            b.data = b.original;
        }
        if (!std::ranges::equal(descriptor,buffer->descriptor))
            throw std::runtime_error("unsupported_scoped_wave_buffer");
        if (index >= buffer->written.size()) throw std::runtime_error("invalid_scoped_wave_buffer_index");
        if (buffer->written[index]) throw std::runtime_error("unsupported_scoped_wave_scatter");
        buffer->written[index] = true;
        std::memcpy(buffer->data.data()+16*index,value.data(),16);
    }

    bool has_buffer() const { return buffer.has_value(); }

    void stage() {
        if (buffer) {
            const auto start = journal.pending.size();
            for (auto [at,len] : buffer->parts) {
                const auto offset = at-buffer->address;
                journal.stage_wave_image(at,std::span(buffer->data).subspan(offset,len),
                                         std::span(buffer->original).subspan(offset,len));
            }
            // Untouched records belong to the original snapshot. Only a
            // complete dispatch may produce a later attachment's keys.
            if (std::ranges::all_of(buffer->written,[](bool v) { return v; }))
                journal.wave_stores.push_back({{buffer->address,buffer->data.size()},start});
        }
        for (auto& b : images)
            if (b.store && !b.texels.empty()) prepare_dcc(b,b.written);
        for (auto& b : images)
            if (b.store && !b.texels.empty()) stage_binding(b);
    }

    Snapshot save() && {
        Snapshot out;
        out.consumed = inputs.consumed;
        if (inputs.ambiguous) out.consumed.fill(UINT16_MAX);
        out.scalars = std::move(scalars);
        out.order = std::move(order);
        out.images = std::move(images);
        return out;
    }

    // Reconstruct pointers only from current, already checked reads. Stop
    // before following a later reference when any observed data differs.
    // The caller discards this tentative memory view on a miss.
    bool replay(const Snapshot& saved, const Words& user) {
        std::array<Words,257> rows;
        rows[0] = user;
        unsigned next = 1;
        auto word = [&](unsigned tag) {
            if (!tag || (tag-1)/16 >= next) throw std::runtime_error("invalid_scoped_wave_dependency");
            return rows[(tag-1)/16][(tag-1)%16];
        };
        for (const auto& entry : saved.order) {
            if (entry.address) {
                const auto& old = saved.scalars.at({entry.address,entry.bytes_or_index});
                const auto& src = old.source;
                const auto count = entry.bytes_or_index/4;
                uint64_t at = entry.address;
                if (src.low) {
                    const auto base = word(src.low) | (uint64_t(word(src.high)) << 32);
                    at = ScopedWave::scalar_address(base,src.displacement,count);
                }
                auto& current = rows[next];
                current.fill(0);
                scalar(at,std::span(current).first(count));
                for (unsigned n = 0; n < count; ++n)
                    if ((saved.consumed[next] & (1u << n)) && current[n] != old.value[n]) return false;
                ++next;
            } else {
                const auto& old = saved.images[entry.bytes_or_index];
                auto& now = bind(old.store,old.descriptor,old.mask);
                if (!old.store && now.data != old.data) return false;
            }
        }
        // Only now may the old values be used. Keep each output's fresh
        // padding and untouched texels, then journal even identical writes.
        for (size_t i = 0; i < saved.images.size(); ++i) {
            const auto& old = saved.images[i];
            if (old.written.empty()) continue;
            auto& now = images[i];
            if (now.data != old.data) {
                for (size_t j = 0; j < old.written.size(); ++j) {
                    uint64_t bits = old.written[j];
                    while (bits) {
                        const unsigned first = std::countr_zero(bits);
                        const unsigned count = std::countr_one(bits >> first);
                        const size_t offset = j*256 + first*4;
                        std::memcpy(now.data.data()+offset,old.data.data()+offset,count*4);
                        bits = first+count == 64 ? 0 : bits & (UINT64_MAX << (first+count));
                    }
                }
            }
            prepare_dcc(now,old.written);
        }
        for (size_t i = 0; i < saved.images.size(); ++i) {
            if (!saved.images[i].written.empty()) stage_binding(images[i]);
        }
        return true;
    }

    void diagnose(uint32_t sequence) const noexcept {
        const auto* option = std::getenv("PS5_TRACE_GPU_FAILURE");
        if (!option || std::string_view(option) != "1") return;
        std::fprintf(stderr, "GPU_WAVE sequence=%u scalars=%zu failed_range=%llx/%zu images=%zu accesses=%zu xyz=%u,%u,%u\n",
            sequence, scalars.size(), static_cast<unsigned long long>(read_size ? failed_read : 0), read_size,
            images.size(), accesses, coords[0], coords[1], coords[2]);
        auto log = [](bool store, uint32_t mask, const Descriptor& d) {
            std::fprintf(stderr, "GPU_WAVE_IMAGE op=%s mask=%x descriptor=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
                store ? "store" : "load", mask, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
        };
        for (const auto& b : images) log(b.store, b.mask, b.descriptor);
        if (binding_failed) log(storing, mask, last);
    }
};
}
