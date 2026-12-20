#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

namespace ps5::cpu {

// FEX's L2 uses a 16-byte lookup entry per byte of guest RIP. Keep the
// private x86 inputs dense, page-contained and stable across slot eviction.
// These are ordinary data pages, never executable host code.
class FexCode {
    static constexpr size_t page = 4096, padding = 16;
    struct alignas(page) Slab { uint8_t bytes[page]; };
    std::vector<std::unique_ptr<Slab>> slabs;
    size_t remaining{};
public:
    // A caller fills the returned span once before exposing its RIP to FEX.
    // Never reuse an address while FEX can still dispatch to it.
    uint8_t* allocate(size_t length) {
        if (!length || length > page - padding) throw std::logic_error("fex_private_length");
        if (remaining < length + padding) {
            slabs.push_back(std::make_unique<Slab>());
            remaining = page;
        }
        auto* out = slabs.back()->bytes + (page - remaining);
        remaining -= length + padding;
        return out;
    }
    size_t pages() const { return slabs.size(); }
};
}
