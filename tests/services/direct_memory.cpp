#include "services/direct_memory.hpp"

#include <algorithm>

using namespace ps5;
using services::DirectMemory;

namespace {
constexpr uint64_t size = 4194304, alignment = 65536, page = 16384;
void check(bool ok) {
    if (!ok) throw std::runtime_error("direct memory check failed");
}

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 64> bytes{};
    bool writable{true};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> data) override {
        if (address > bytes.size() || data.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, data.size(), data.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> data) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > bytes.size() || data.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy(data.begin(), data.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }

    uint64_t word(size_t offset) const {
        std::array<uint8_t, 8> data{};
        std::copy_n(bytes.data() + offset, data.size(), data.data());
        return std::bit_cast<uint64_t>(data);
    }
};

void bindings() {
    using namespace loader;
    constexpr uint64_t trap = 0x70000020;
    for (const bool allocate : {true, false}) {
        Binding b{};
        b.type = 7;
        b.value = trap;
        b.symbol = allocate ? "B+vc2AO2Zrc#C#D" : "NcaWUxfMNIQ#C#D";
        b.decision = BindingDecision::bound;
        b.required = {"libkernel.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
        b.selected = Provider{b.required, ProviderSource::runtime, trap};
        check(services::direct_allocate_binding(b, trap) == allocate);
        check(services::direct_map_binding(b, trap) != allocate);
        auto matches = allocate ? services::direct_allocate_binding : services::direct_map_binding;
        check(!matches(b, trap + 1));
        b.required.version = "257/2";
        check(!matches(b, trap));
        b.required.version = "257/1";
        b.selected->identity.module = "libc.prx";
        check(!matches(b, trap));
    }
}
}

int main() {
    bindings();
    Memory memory;
    DirectMemory session;
    memory.bytes[8] = 0xaa;
    memory.bytes[32] = 'A';
    unsigned calls = 0;
    auto rejects = [&](auto invoke) {
        const auto original = memory.bytes;
        const auto before = calls;
        try {
            invoke();
        } catch (const std::runtime_error&) {
            check(memory.bytes == original && calls == before);
            return;
        }
        throw std::runtime_error("expected rejection");
    };
    auto allocate = [&](uint64_t length = size, uint64_t align = alignment,
                        uint64_t type = 12, uint64_t output = 8) {
        return session.allocate(memory, length, align, type, output);
    };
    auto install = [&](uint64_t address, std::span<const uint8_t> bytes) {
        ++calls;
        check(address == DirectMemory::base + (calls - 1) * size);
        check(bytes.size() == (calls == 1 ? size : page));
        check(std::all_of(bytes.begin(), bytes.end(), [](uint8_t byte) { return !byte; }));
    };
    auto map = [&](uint64_t physical = 0, uint64_t length = size, uint64_t prot = 0x32,
                   uint64_t flags = 0, uint64_t align = alignment, uint64_t name = 32) {
        return session.map_named(memory, 16, length, prot, flags, physical, align, name, install);
    };
    rejects([&] { map(); });
    rejects([&] { allocate(0); });
    rejects([&] { allocate(size + 1); });
    rejects([&] { allocate(size, 3 * page); });
    rejects([&] { allocate(size, 1); });
    rejects([&] { allocate(size, alignment, 1); });
    rejects([&] { allocate(size, alignment, 12, 57); });
    memory.writable = false;
    rejects([&] { allocate(); });
    memory.writable = true;
    check(allocate() == 0 && memory.word(8) == 0);
    rejects([&] { allocate(DirectMemory::capacity); });
    rejects([&] { allocate(UINT64_MAX - page + 1); });
    rejects([&] { map(page); });
    rejects([&] { map(0, page); });
    rejects([&] { map(0, size, 0x36); });
    rejects([&] { map(0, size, 2); }); // CPU-only must be requested explicitly
    rejects([&] { map(0, size, 0x32, 0x10); });
    rejects([&] { map(0, size, 0x32, 0, UINT64_MAX); });
    rejects([&] { map(0, size, 0x32, 0, 0, 0); });
    rejects([&] { map(0, size, 0x32, 0, 0, UINT64_MAX); });
    memory.bytes[16] = 1;
    rejects([&] { map(); });
    memory.bytes[16] = 0;
    memory.writable = false;
    rejects([&] { map(); });
    memory.writable = true;
    std::fill(memory.bytes.begin() + 32, memory.bytes.end(), 'a');
    rejects([&] { map(); });
    memory.bytes[63] = 0;
    rejects([&] {
        session.map_named(memory, 16, size, 0x32, 0, 0, alignment, 32,
                          [](auto, auto) { throw std::runtime_error("backend failure"); });
    });
    check(!session.mapped(DirectMemory::base, size));
    check(map() == 0 && memory.word(16) == DirectMemory::base && calls == 1);
    std::fill_n(memory.bytes.begin() + 16, 8, 0);
    rejects([&] { map(); });
    check(allocate(page, 0) == 0 && memory.word(8) == size);
    check(allocate(page) == 0 && memory.word(8) == size + alignment);
    check(map(size, page) == 0 && memory.word(16) == DirectMemory::base + size && calls == 2);
    // A small page at the midpoint tests the expanded range without a
    // large fixture. The next equally aligned page must hit the cap.
    constexpr auto halfway = DirectMemory::capacity / 2;
    check(allocate(page, halfway) == 0 && memory.word(8) == halfway);
    std::fill_n(memory.bytes.begin() + 16, 8, 0);
    constexpr uint64_t virtual_address = 0x54000000; // First 64 MiB boundary above the base.
    check(session.map_named(memory, 16, page, 0x32, 0, halfway, halfway, 32,
                            [](uint64_t address, auto bytes) {
                                check(address == virtual_address && bytes.size() == page);
                            }) == 0);
    check(memory.word(16) == virtual_address);
    rejects([&] { allocate(page, halfway); });
    check(session.mapped(DirectMemory::base, size));
    check(session.mapped(DirectMemory::base + size, page));
    check(!session.mapped(DirectMemory::base, size + page));
    check(!session.mapped(DirectMemory::base + page, size - page));
    check(!session.mapped(0, page));
    check(session.mapped(virtual_address, page));
    check(!session.cpu_contains(DirectMemory::base, size));
    check(!session.cpu_contains(virtual_address + 1, 1));

    // Install two adjacent CPU-only pages. Never join them or register
    // either one as a GPU surface, including after a failed first attempt.
    constexpr auto first = virtual_address + page;
    for (unsigned i = 0; i < 2; ++i) {
        const auto address = first + i * page;
        check(allocate(page, page) == 0);
        const auto offset = memory.word(8);
        std::fill_n(memory.bytes.begin() + 16, 8, 0);
        auto cpu_map = [&](uint64_t protection, uint64_t flags = 0) {
            return session.map_named(memory, 16, page, protection, flags, offset, page, 32,
                [&](uint64_t target, auto bytes) {
                    ++calls;
                    check(target == address && bytes.size() == page);
                }, true);
        };
        rejects([&] { cpu_map(0x32); });
        rejects([&] { cpu_map(3); });
        rejects([&] { cpu_map(2, 1); });
        rejects([&] {
            session.map_named(memory, 16, page, 2, 0, offset, page, 32,
                              [](auto, auto) { throw std::runtime_error("backend failure"); }, true);
        });
        check(!session.cpu_contains(address, 1) && !session.mapped(address, page));
        check(cpu_map(2) == 0 && memory.word(16) == address);
        check(session.cpu_contains(address, page));
        check(session.cpu_contains(address + page - 1, 1));
        check(!session.cpu_contains(address + 1, page));
        check(!session.mapped(address, page));
    }
    check(!session.cpu_contains(first, 0) && !session.cpu_contains(first, 2 * page));
    check(!session.cpu_contains(first + page - 1, 2));
    check(!session.cpu_contains(UINT64_MAX, 2) && !session.cpu_contains(first, UINT64_MAX));
    check(!session.cpu_contains(0, 1));
    // Worker offsets cannot alias graphics storage or become GPU-visible.
    check(session.allocate(memory, page, page, 12, 8, true) == 0);
    check(memory.word(8) == DirectMemory::capacity);
    std::fill_n(memory.bytes.begin() + 16, 8, 0);
    rejects([&] {
        session.map_named(memory, 16, page, 0x32, 0, DirectMemory::capacity, page, 32,
                          [](auto, auto) { check(false); });
    });
    check(!session.cpu_contains(DirectMemory::worker_base, page));
    check(session.map_named(memory, 16, page, 2, 0, DirectMemory::capacity, page, 32,
          [](auto target, auto data) {
              check(target == DirectMemory::worker_base && data.size() == page);
          }, true) == 0);
    check(session.cpu_contains(DirectMemory::worker_base, page));
    check(!session.mapped(DirectMemory::worker_base, page));
    check(session.allocate(memory, page, page, 12, 8, true) == 0);
    check(memory.word(8) == DirectMemory::capacity + page);
    rejects([&] { session.allocate(memory, DirectMemory::capacity + page, page, 12, 8, true); });
    DirectMemory other;
    check(!other.cpu_contains(first, page));
    check(!other.mapped(DirectMemory::base, size));
    check(other.allocate(memory, page, 0, 12, 8) == 0 && memory.word(8) == 0);
}
