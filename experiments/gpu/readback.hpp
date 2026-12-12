#pragma once
#include "gpu/shader/pair.hpp"

using Pixel = std::array<int, 4>;
using Readback = std::array<uint8_t, 32*32*4>;

int check_draw(const ps5::gpu::Triangle& state, const ps5::gpu::ShaderPair& pair,
               Pixel top_left,
               Pixel top_right, Pixel bottom_left, Readback& frame);
