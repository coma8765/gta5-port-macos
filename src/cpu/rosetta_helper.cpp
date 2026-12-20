#include "rosetta_wire.hpp"
#include <sys/sysctl.h>

#ifndef __x86_64__
#error Build this helper for x86_64 only
#endif

int main() {
    using namespace ps5::cpu::rosetta;
    int translated{};
    size_t size = sizeof(translated);
    if (sysctlbyname("sysctl.proc_translated", &translated, &size, nullptr, 0) ||
        translated != 1) return 1;
    Header ready{version, 0, 0, 0};
    if (!transfer<true>(0, &ready, sizeof ready)) return 1;
    Header h{};
    Bytes data, changed;
    uint32_t sequence{};
    while (transfer<false>(0, &h, sizeof h)) {
        if (h.magic != version || h.sequence != ++sequence || !h.count ||
            h.count > capacity || h.update > 1) return 2;
        if (!transfer<false>(0, data.data(), h.count) ||
            (h.update && !transfer<false>(0, changed.data(), h.count))) return 2;
        for (unsigned i = 0; i < h.count; ++i) data[i] = ~data[i];
        if (h.update)
            for (unsigned i = 0; i < h.count; ++i) changed[i] = changed[i] != data[i];
        if (!transfer<true>(0, &h, sizeof h) || !transfer<true>(0, data.data(), h.count) ||
            (h.update && !transfer<true>(0, changed.data(), h.count))) return 2;
    }
}
