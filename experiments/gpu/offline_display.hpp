#pragma once
#include "gpu/tiled.hpp"
#include "gpu/video_slots.hpp"

#include <vector>

namespace ps5::gpu {
// Uncompressed 8-bit surfaces as accepted by VideoBuffers.
// A registration identifies candidates only. The request and rendered
// attachment still have to agree on the slot, address and geometry.
struct OfflineDisplay {
    Word handle, width, height;
    std::vector<Address> addresses;

    Word mode{}, pitch{}, format{0x22000000}, start{};

    bool operator==(const OfflineDisplay&) const = default;

    bool contains(Word slot) const {
        return slot >= start && slot - start < addresses.size();
    }
    Address address(Word slot) const {
        if (!contains(slot)) throw Error{"invalid_display_slot", 0, 0, 0, "registration"};
        return addresses[slot - start];
    }

    size_t allocation_size() const {
        return mode ? size_t(pitch ? pitch : width) * height * 4
                    : rgba_tiles(address(start), width, height).size;
    }

    void validate() const {
        if (!handle || handle > INT32_MAX || mode > 1 ||
            (pitch && (!mode || pitch < width || pitch > 16384)) ||
            (format != 0 && format != 0x22000000) ||
            !width || !height || width > 16384 || height > 16384 ||
            !valid_video_range(start, addresses.size()))
            throw Error{"invalid_display_registration", 0, 0, 0, "registration"};
        for (auto base : addresses)
            if (!base || base % 65536)
                throw Error{"invalid_display_registration", 0, 0, 0, "registration"};
        const auto extent = allocation_size();
        for (size_t i = 0; i < addresses.size(); ++i) {
            const auto base = addresses[i];
            check_resource_range(base, extent);
            for (size_t j = 0; j < i; ++j)
                if (base < addresses[j] + extent && addresses[j] < base + extent)
                    throw Error{"overlapping_display_buffers", 0, 0, 0, "registration"};
        }
    }
};

// A serialized display readback is complete when the image is exported.
// Conservatively reserve the selected buffer until another slot or a
// matching blank replaces it. This does not model asynchronous scan-out.
struct DisplayUse {
    OfflineDisplay registration;
    Word slot;

    void check_write(Address address, size_t size, size_t at) const {
        const auto base = registration.address(slot);
        if (address < base ? base-address < size : address-base < registration.allocation_size())
            throw Error{"active_display_write", at, address, size, "registration"};
    }
};
}
