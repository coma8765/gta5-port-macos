#include "services/memory.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void check_binding(std::string symbol, auto accept, auto other) {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = symbol;
    b.type = 7;
    b.value = trap;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(accept(b, trap) && !other(b, trap), "wrong memory service");
    require(!accept(b, trap + 1), "wrong trap");
    b.deferred = true;
    require(!accept(b, trap), "deferred binding");
    b.deferred = false;
    b.selected->identity.version = "257/2";
    require(!accept(b, trap), "wrong provider version");
    b.selected->identity = b.required;
    b.required.module = "other.prx";
    require(!accept(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.required.kind = loader::SymbolKind::data;
    require(!accept(b, trap), "data binding");
    b.required = b.selected->identity;
    b.symbol.back() = b.required.identifier.back() = b.selected->identity.identifier.back() = '?';
    require(!accept(b, trap), "invalid library qualifier");
}

struct Memory final : cpu::GuestMemory {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(64);
    size_t writable_end = 56;
    unsigned reads{}, writes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        ++reads;
        if (address > bytes.size() || out.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        ++writes;
        if (address > writable_end || in.size() > writable_end - address)
            return cpu::CopyResult::protected_access;
        std::copy(in.begin(), in.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void check_transfer(bool copy) {
    auto call = copy ? guest_memcpy : guest_memmove;
    Memory memory;
    std::iota(memory.bytes.begin(), memory.bytes.end(), uint8_t{0});
    const auto original = memory.bytes;
    auto reject = [&](uint64_t dst, uint64_t src, uint64_t length, std::string_view reason) {
        try {
            call(memory, dst, src, length);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            require(memory.bytes == original, "partial transfer on failure");
            return;
        }
        throw std::runtime_error("unexpected transfer success");
    };

    require(call(memory, UINT64_MAX, 0, 0) == UINT64_MAX, "empty transfer return");
    reject(1, 2, 1048577, copy ? "memcpy_limit" : "memmove_limit");
    reject(2, 1, UINT64_MAX, copy ? "memcpy_limit" : "memmove_limit");
    if (copy) {
        reject(9, 8, 8, "memcpy_overlap");
        reject(8, 9, 8, "memcpy_overlap");
        reject(8, 8, 8, "memcpy_overlap");
    }
    require(!memory.reads && !memory.writes, "unnecessary guest access");
    for (uint64_t src : std::array<uint64_t, 3>{0, 57, UINT64_MAX - 2})
        reject(16, src, 8, copy ? "memcpy_read_denied" : "memmove_read_denied");
    require(!memory.writes, "write after failed read");
    for (uint64_t dst : std::array<uint64_t, 3>{0, 49, UINT64_MAX - 2})
        reject(dst, 16, 8, copy ? "memcpy_write_denied" : "memmove_write_denied");

    for (unsigned dst : {8, 9, 16, 23, 24, 48}) {
        if (copy && dst > 8 && dst < 24) continue;
        auto expected = original;
        std::memmove(expected.data() + dst, expected.data() + 16, 8);
        memory.bytes = original;
        memory.reads = memory.writes = 0;
        require(call(memory, dst, 16, 8) == dst && memory.bytes == expected, "wrong transfer");
        require(memory.reads == 1 && memory.writes == 1, "split guest access");
    }

    constexpr size_t limit = 1024 * 1024;
    memory.bytes.resize(2 * limit + 1);
    memory.writable_end = memory.bytes.size();
    memory.bytes[limit] = 0x4b;
    require(call(memory, 1 + limit, 1, limit) == 1 + limit && memory.bytes.back() == 0x4b,
            "transfer at size limit");
}
}

int main() {
    check_binding("Q3VBxCXhUHs#B#C", memcpy_binding, memmove_binding);
    check_binding("+P6FRGH4LfA#B#C", memmove_binding, memcpy_binding);
    check_transfer(true);
    check_transfer(false);
}
