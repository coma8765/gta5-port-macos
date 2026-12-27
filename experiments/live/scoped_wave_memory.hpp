#pragma once
#include "scoped_wave_image.hpp"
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
    };
    // First accesses only. The checked dispatcher rejects zero scalar
    // addresses, so address zero denotes an image binding by index.
    struct Access { uint64_t address; size_t bytes_or_index; };
    using Scalars = std::map<std::pair<uint64_t,size_t>,std::array<uint32_t,16>>;
public:
    class Snapshot {
        friend class ScopedWaveMemory;
        Scalars scalars;
        std::vector<Access> order;
        std::vector<Binding> images;
    };
private:
    ScopedWriteSet& journal;
    bool recording;
    std::vector<Access> order;
    Scalars scalars;
    std::vector<Binding> images;
    size_t bytes{}, accesses{};
    uint64_t failed_read{};
    size_t read_size{};
    Descriptor last{};
    std::array<uint32_t,3> coords{};
    bool storing{}, binding_failed{};
    uint32_t mask{};

    Binding& bind(bool store, std::span<const uint32_t,8> descriptor, uint32_t dmask) {
        for (auto& b : images)
            if (b.store == store && b.mask == dmask &&
                !std::memcmp(b.descriptor.data(), descriptor.data(), sizeof(Descriptor))) return b;
        binding_failed = true;
        storing = store;
        std::ranges::copy(descriptor, last.begin());
        mask = dmask;
        if (images.size() >= 8) throw std::runtime_error("scoped_wave_image_limit");
        ScopedWaveImage image(descriptor, store, dmask);
        const auto n = image.bytes;
        if (!n || n > (4u << 20) || n > (8u << 20) - bytes ||
            !image.address || image.address > UINT64_MAX - n)
            throw std::runtime_error("invalid_scoped_wave_image");
        for (const auto& b : images) {
            if (!(store || b.store)) continue;
            const auto other = b.image.address;
            if (image.address >= other ? image.address - other < b.image.bytes : other - image.address < n)
                throw std::runtime_error("scoped_wave_image_alias");
        }
        std::vector<uint8_t> data(n);
        journal.read_wave_range(image.address, data, store);
        images.push_back({last, store, dmask, std::move(image), std::move(data), {}, {}});
        if (recording) order.push_back({0,images.size()-1});
        bytes += n;
        binding_failed = false;
        return images.back();
    }

public:
    explicit ScopedWaveMemory(ScopedWriteSet& writes, bool record = false)
        : journal(writes), recording(record) {}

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
            it = scalars.emplace(key, value).first;
            if (recording) order.push_back({address,n});
            read_size = 0;
        }
        std::copy_n(it->second.begin(), out.size(), out.begin());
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
            if (recording && b.written.empty()) b.written.resize((b.data.size()+255)/256);
        }
        b.image.access(b.data, coordinates, data, b.written);
    }

    void stage() {
        for (const auto& b : images)
            if (b.store && !b.texels.empty()) journal.stage_wave_image(b.image.address, b.data);
    }

    Snapshot save() && {
        Snapshot out;
        out.scalars = std::move(scalars);
        out.order = std::move(order);
        out.images = std::move(images);
        return out;
    }

    // Replay reads in first-access order. On a changed pointer or predicate,
    // never follow later references from the old path. On a miss, the
    // interpreter can reuse the already checked prefix on this paused queue.
    bool replay(const Snapshot& saved) {
        for (const auto& entry : saved.order) {
            if (entry.address) {
                std::array<uint32_t,16> words{};
                scalar(entry.address,std::span(words).first(entry.bytes_or_index/4));
                if (words != saved.scalars.at({entry.address,entry.bytes_or_index})) return false;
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
            journal.stage_wave_image(now.image.address,now.data);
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
