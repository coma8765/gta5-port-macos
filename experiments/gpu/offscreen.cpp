#include "samples.hpp"
#include "gpu/commands.hpp"
#include <iostream>

int main() try {
    DisplayFrame frame{};
    if (int rc = synthetic_frame(false, frame)) return rc;
    return synthetic_frame(true, frame);
} catch (const ps5::gpu::Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << '\n';
    return 1;
}
