#include "services/save_stat.hpp"

#include <algorithm>

using namespace ps5;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> bytes{};
    unsigned writes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        // Only the path is readable. A failed lookup never needs the output.
        if (address < 192 || address > bytes.size() || out.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        ++writes;
        return cpu::CopyResult::protected_access;
    }
};

void binding() {
    using services::kernel_stat_binding;
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "eV9wAD2riIA#C#D";
    b.type = 7;
    b.value = trap;
    b.required = {"libkernel.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(kernel_stat_binding(b, trap) && !kernel_stat_binding(b, trap + 1), "stat trap");
    b.deferred = true;
    require(!kernel_stat_binding(b, trap), "deferred stat");
    b.deferred = false;
    b.required.module = "libc.prx";
    require(!kernel_stat_binding(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!kernel_stat_binding(b, trap), "wrong version");
    b.selected->identity = b.required;
    b.required.kind = loader::SymbolKind::data;
    require(!kernel_stat_binding(b, trap), "data binding");
}
}

int main() {
    binding();
    Memory memory;
    memory.bytes.fill(0xa5);
    constexpr uint64_t output = 16;
    constexpr std::string_view file = "/file";
    constexpr auto path = 256 - file.size() - 1;
    std::copy(file.begin(), file.end(), memory.bytes.begin() + path);
    memory.bytes.back() = 0;
    const auto before = memory.bytes;
    require(services::save_stat(memory, path, output, file) == 0x80020002u, "expected ENOENT");
    require(memory.bytes == before && !memory.writes, "stat changed guest data");

    auto reject = [&](uint64_t address, uint64_t out, std::string_view expected, std::string_view reason) {
        try {
            services::save_stat(memory, address, out, expected);
        } catch (const std::runtime_error& error) {
            if (reason != error.what()) throw;
            require(!memory.writes, "attempted rejected stat output");
            return;
        }
        throw std::runtime_error("accepted unsupported save path");
    };
    for (auto invalid : std::array<uint64_t, 3>{0, 1, UINT64_MAX})
        reject(invalid, output, file, "save_path_unreadable");
    reject(path, 0, file, "invalid_stat_output");
    for (auto other : {"", "/fil", "/File", "/file2", "/../file", "//file"})
        reject(path, output, other, "unsupported_save_path");
    reject(path, output, std::string_view("/file\0x", 7), "unsupported_save_path");
    reject(path, output, std::string(64, 'x'), "unsupported_save_path");
    memory.bytes.back() = 'x';
    reject(path, output, file, "unsupported_save_path");
    reject(path, output, "/filex", "save_path_unreadable");
    memory.bytes.fill('x');
    memory.bytes.back() = 0;
    require(services::save_stat(memory, 192, output, std::string(63, 'x')) == 0x80020002u &&
            !memory.writes, "maximum save path");
}
