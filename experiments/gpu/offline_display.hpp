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

    void validate() const {
        const auto [a, b] = addresses;
        if (!handle || handle > INT32_MAX || mode > 1 ||
            (pitch && (!mode || pitch < width || pitch > 16384)) ||
            (format != 0 && format != 0x22000000) ||
            !width || !height || width > 16384 || height > 16384 ||
            !a || !b || a % 65536 || b % 65536)
            throw Error{"invalid_display_registration", 0, 0, 0, "registration"};
        const auto extent = mode ? size_t(pitch ? pitch : width) * height * 4
                                 : rgba_tiles(a, width, height).size;
        check_resource_range(a, extent);
        check_resource_range(b, extent);
        if (a < b + extent && b < a + extent)
            throw Error{"overlapping_display_buffers", 0, 0, 0, "registration"};
    }
};
}
