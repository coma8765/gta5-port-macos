#pragma once

#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <string_view>

namespace ps5::runtime::live_profile {
// tools/arm_prebuild.py writes this packed record before code signing.
struct RendererBuild {
    char version[8], inputs[32], display[7], program[32];
    std::string_view label() const { return {display, sizeof(display)}; }
};
static_assert(sizeof(RendererBuild) == 79);

inline const RendererBuild* renderer_build() {
    const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));
    unsigned long size{};
    const auto* build = reinterpret_cast<const RendererBuild*>(
        getsectiondata(header, "__TEXT", "__ps5_renderer", &size));
    if (!build || size != sizeof(RendererBuild) || std::string_view(build->version, 8) != "PS5R0001" ||
        (build->label() != "Scanout" && build->label() != "Present")) return nullptr;
    return build;
}
}
