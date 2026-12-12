#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::loader;
using Bytes = std::vector<uint8_t>;

static void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static Bytes load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(bool(file), "missing indirect fixture");
    return Bytes(std::istreambuf_iterator<char>(file), {});
}

static void run(const Bytes& executable, const Bytes& library) {
    constexpr uint64_t page = 4096, runtime_data = 0x60000000;
    constexpr unsigned rw = 6;
    const bool got = !library.empty();
    LinkOptions options;
    if (!got)
        options.providers.push_back({{{}, 0, {}, SymbolKind::data, "work"},
                                     ProviderSource::runtime, runtime_data});
    auto plan = plan_typed("eboot.bin", [&](std::string_view name) -> std::optional<Bytes> {
        if (name == "eboot.bin") return executable;
        if (name == "work.so" && got) return library;
        return std::nullopt;
    }, options);
    if (!plan.blockers.empty()) throw std::runtime_error(plan.blockers.front());
    require(plan.modules.size() == (got ? 2 : 1) && plan.bindings.size() == 1,
            "unexpected indirect plan");
    const auto& b = plan.bindings.front();
    const auto target = got ? plan.modules.back().exports.at("work") : runtime_data;
    require(b.symbol == "work" && b.type == (got ? 6 : 1) && !b.deferred &&
            b.required.kind == SymbolKind::unknown &&
            b.decision == BindingDecision::bound && b.selected &&
            b.selected->source == (got ? ProviderSource::guest : ProviderSource::runtime) &&
            b.selected->identity.kind == SymbolKind::data && b.selected->address == target &&
            b.value == target, "expected bound GLOB_DAT or R_X86_64_64 data write");

    const auto& main = plan.modules.front();
    const auto entry = main.bias + main.module.entry;
    auto engine = cpu::unicorn();
    for (const auto& image : plan.modules) {
        const auto& file = image.name == "eboot.bin" ? executable : library;
        for (const auto& s : image.module.segments) {
            if (!s.memsz) continue;
            const auto address = image.bias + s.vaddr;
            const auto base = address & ~(page - 1);
            require(s.memsz <= page - (address - base) && s.filesz <= s.memsz &&
                    s.offset <= file.size() && s.filesz <= file.size() - s.offset,
                    "unexpected indirect segment");
            const auto bytes = std::span(file).subspan(s.offset, s.filesz);
            if (s.flags & 1) {
                // Only the generated RIP-relative CALL followed by UD2 may be executable.
                require(address == entry && bytes.size() == 8 && bytes[0] == 0xff &&
                        bytes[1] == 0x15 && bytes[6] == 0x0f && bytes[7] == 0x0b,
                        "unexpected indirect fixture code");
            }
            engine->map(base, page, s.flags);
            engine->write(address, bytes);
        }
    }
    if (!got) engine->map(runtime_data, page, rw);
    static_assert(std::endian::native == std::endian::little);
    engine->write(b.target, std::bit_cast<std::array<uint8_t, 8>>(b.value));

    Stack stack;
    engine->map(stack.pointer & ~(page - 1), page, rw);
    const auto thread = engine->create({entry, stack.pointer});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const auto exit = engine->run(thread, 2, deadline);
    require(exit.reason == cpu::Reason::fault && exit.detail == "execute_protected" &&
            exit.state.rip == target, "expected NX fault at data address");
    require(exit.state.rsp == stack.pointer - 8, "missing call frame");
    std::array<uint8_t, 8> saved;
    engine->read(exit.state.rsp, saved);
    require(std::bit_cast<uint64_t>(saved) == entry + 6, "unexpected indirect call return PC");
}

int main(int argc, char** argv) try {
    require(argc == 2, "expected fixture directory");
    const std::filesystem::path root(argv[1]);
    run(load(root / "got"), load(root / "work.so"));
    run(load(root / "pointer"), {});
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
