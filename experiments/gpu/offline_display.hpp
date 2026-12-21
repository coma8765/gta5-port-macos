#pragma once
#include "gpu/tiled.hpp"

namespace ps5::gpu {
// Two uncompressed 8-bit surfaces as accepted by VideoBuffers.
// A registration identifies candidates only. The request and rendered
// attachment still have to agree on the slot, address and geometry.
struct OfflineDisplay {
    Word handle, width, height;
    std::array<Address, 2> addresses;

    Word mode{}, pitch{}, format{0x22000000};

    bool operator==(const OfflineDisplay&) const = default;

    size_t allocation_size() const {
        return mode ? size_t(pitch ? pitch : width) * height * 4
                    : rgba_tiles(addresses[0], width, height).size;
    }

    void validate() const {
        const auto [a, b] = addresses;
        if (!handle || handle > INT32_MAX || mode > 1 ||
            (pitch && (!mode || pitch < width || pitch > 16384)) ||
            (format != 0 && format != 0x22000000) ||
            !width || !height || width > 16384 || height > 16384 ||
            !a || !b || a % 65536 || b % 65536)
            throw Error{"invalid_display_registration", 0, 0, 0, "registration"};
        const auto extent = allocation_size();
        check_resource_range(a, extent);
        check_resource_range(b, extent);
        if (a < b + extent && b < a + extent)
            throw Error{"overlapping_display_buffers", 0, 0, 0, "registration"};
    }
};

// A serialized display readback is complete when the image is exported.
// Conservatively reserve the selected buffer until another slot or a
// matching blank replaces it. This does not model asynchronous scan-out.
struct DisplayUse {
    OfflineDisplay registration;
    Word slot;

    void check_write(Address address, size_t size, size_t at) const {
        const auto base = registration.addresses[slot];
        if (address < base ? base-address < size : address-base < registration.allocation_size())
            throw Error{"active_display_write", at, address, size, "registration"};
    }
};
}
