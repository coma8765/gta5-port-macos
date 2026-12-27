#include "backing.hpp"
#include "relocations.hpp"
#include "init.hpp"

#include <iostream>

using namespace ps5::loader;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

static void storage_bounds() {
    Mapping image{};
    image.module.segments = {{0, 0x5310, 0, 0x100, 0}, {0, 0x3000, 0x1400, 0x22a0, 6},
                             {0, 0, 0x1000, 0x1000, 1}};
    const auto storage = static_storage(image);
    if (storage.begin != 0x4400 || storage.end != 0x52a0 || storage.limit != 0x5310)
        throw std::runtime_error("wrong static storage bounds");
    image.module.segments.front().vaddr = 0x529f;
    try {
        static_storage(image);
        throw std::logic_error("overlapping guard accepted");
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "invalid_bss_tail") throw;
    }
}

static void init_tables() {
    using namespace ps5::cpu;
    struct Tables : GuestMemory {
        std::map<uint64_t, uint64_t> words;
        CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
            if (address % 8 || bytes.size() != 8) throw std::logic_error("bad table read");
            if (!words.contains(address)) return CopyResult::unmapped;
            std::ranges::copy(std::bit_cast<std::array<uint8_t, 8>>(words.at(address)), bytes.begin());
            return CopyResult::ok;
        }
        CopyResult write(uint64_t, std::span<const uint8_t>) override {
            throw std::logic_error("unexpected table write");
        }
    } tables;

    constexpr uint64_t base = 0x40000000, entry = 0x180, init = 0x40, table = 0x3000;
    Mapping image;
    image.bias = base;
    image.module.init = init;
    image.module.entry = entry;
    image.module.segments = {{0x100, 0, 0x1000, 0x2000, 1}, {0x1100, table, 0x100, 0x200, 6}};
    std::vector<uint8_t> file(0x1200);
    auto code = std::span(file).subspan(0x100 + init);
    auto emit = [&](size_t at, std::initializer_list<uint8_t> opcode) {
        std::ranges::copy(opcode, code.begin() + at);
    };
    auto rip = [&](size_t at, uint64_t address) {
        const uint32_t displacement = address - (init + at + 7);
        std::ranges::copy(std::bit_cast<std::array<uint8_t, 4>>(displacement), code.begin() + at + 3);
    };
    emit(7, {0x48, 0x8d, 0x1d});
    rip(7, entry);
    emit(14, {0x48, 0x3b, 0x1d});
    rip(14, table + 0x80);
    emit(21, {0x73, 30});
    emit(23, {0x4c, 0x8d, 0x35});
    rip(23, entry);
    emit(53, {0x48, 0x8d, 0x1d});
    emit(60, {0xeb, 6});
    emit(64, {0x48, 0x83, 0xc3, 0xf8});
    emit(68, {0x48, 0x8b, 0x03});
    emit(76, {0x48, 0x83, 0xf8, 0xff});
    emit(80, {0x74, 4});
    emit(82, {0xff, 0xd0});
    emit(84, {0xeb, 0xea});

    auto& words = tables.words;
    words[base + table + 0x80] = base + entry;
    words[base + table] = UINT64_MAX;
    auto verify = [&] { return verify_init_tables(image, file, tables, base + 0x200); };
    std::vector<uint64_t> expected;
    for (unsigned count = 0; count <= 3; ++count) {
        const auto last = table + count * 8;
        rip(53, last);
        if (count) {
            image.module.relocations.push_back({last, 0, 8, 0, false});
            words[base + last] = base + 0x300 + count;
            expected.insert(expected.begin(), words.at(base + last));
        }
        const auto result = verify();
        if (result.targets != expected || result.indirect_call != base + init + 82 ||
            result.address != base + init || result.return_pc != base + 0x200)
            throw std::runtime_error("wrong initializer layout");
    }
    auto rejects = [&](std::string_view reason) {
        try {
            verify();
        } catch (const std::runtime_error& error) {
            if (reason == error.what()) return;
            throw;
        }
        throw std::runtime_error("invalid initializer table accepted");
    };
    // Shift all ELF virtual addresses while preserving absolute guest PCs.
    // Neither the loop displacements nor the relocated table bytes change.
    auto shifted = image;
    constexpr uint64_t delta = 0x8000;
    shifted.bias -= delta;
    shifted.module.entry += delta;
    *shifted.module.init += delta;
    for (auto& segment : shifted.module.segments) segment.vaddr += delta;
    for (auto& r : shifted.module.relocations) r.vaddr += delta;
    std::ranges::reverse(shifted.module.segments);
    const auto moved = verify_init_tables(shifted, file, tables, base + 0x200);
    if (moved.text_begin != base || moved.text_end != base + 0x1000 ||
        moved.address != base + init || moved.targets != expected)
        throw std::runtime_error("initializer depends on text layout");

    image.bias = base + 1;
    rejects("invalid_init_layout");
    image.bias = UINT64_MAX - 7;
    rejects("invalid_init_layout");
    image.bias = base;
    for (auto at : {7, 15, 21, 23, 54, 60, 67, 68, 79, 80, 83, 85}) {
        code[at] ^= 1;
        rejects("invalid_init_instruction");
        code[at] ^= 1;
    }
    for (auto last : {table + 1, table + 0x100, table - 8}) {
        rip(53, last);
        rejects("invalid_init_layout");
    }
    rip(53, table + 24);
    words[base + table + 0x80] += 8;
    rejects("unexpected_init_range");
    words[base + table + 0x80] -= 8;
    words[base + table] = base + 0x300;
    rejects("invalid_init_sentinel");
    words[base + table] = UINT64_MAX;
    for (auto flags : {4, 7}) {
        image.module.segments.front().flags = flags;
        rejects("invalid_init_layout");
    }
    image.module.segments.front().flags = 1;
    words[base + table + 8] = UINT64_MAX;
    rejects("invalid_init_sentinel");
    for (auto pc : std::array<uint64_t, 3>{0, base - 1, base + 0x1000}) {
        words[base + table + 8] = pc;
        rejects("invalid_init_target");
    }
    words.erase(base + table + 24);
    rejects("init_table_read_denied");
}

static void relocated_slots(Plan plan) {
    auto& image = plan.modules.front();
    image.bias = 0x1000;
    image.module.relocation_counts = {{1, 2}, {6, 3}, {7, 3}, {8, 1}};
    plan.bindings.reserve(plan.bindings.size() + 2);
    auto& relative = plan.bindings.emplace_back();
    relative.target = 0x2000;
    relative.type = 8;
    relative.decision = BindingDecision::relative;
    relative.addend = -8;
    relative.value = image.bias - 8;
    auto& deferred = plan.bindings.emplace_back();
    deferred.target = 0x2008;
    deferred.type = 7;
    deferred.deferred = true;
    deferred.decision = BindingDecision::deferred;

    deferred.symbol_index = 11;
    deferred.symbol = "unresolved";
    image.module.symbols.resize(12);
    for (auto& b : plan.bindings) {
        b.module = image.name;
        b.offset = b.target - image.bias;
        image.module.relocations.push_back({b.offset, b.addend, b.type, b.symbol_index, b.type == 7});
        image.module.symbols.at(b.symbol_index).name = b.symbol;
    }
    PreparedStartup startup;
    std::map<uint64_t, uint64_t> slots;
    for (const auto& b : plan.bindings) {
        const auto value = b.deferred ? 0x71000000 : b.value;
        slots.emplace(b.target, value);
        if (b.type == 7) startup.targets.emplace(value, &b);
    }
    auto verify = [&] {
        return verify_relocated_slots(plan, startup, [&](uint64_t target) { return slots.at(target); });
    };
    const auto counts = verify();
    if (counts.relative != 1 || counts.eager != 5 || counts.lazy != 3 || counts.deferred != 1)
        throw std::runtime_error("wrong relocation counts");
    auto rejects = [&](std::string_view reason) {
        try {
            verify();
        } catch (const std::runtime_error& error) {
            if (error.what() == reason) return;
            throw;
        }
        throw std::runtime_error("invalid relocation accepted");
    };
    ++image.module.relocations.front().vaddr;
    rejects("invalid_relocation_source");
    --image.module.relocations.front().vaddr;
    ++deferred.symbol_index;
    rejects("invalid_relocation_source");
    --deferred.symbol_index;
    ++image.module.relocation_counts.at(8);
    rejects("unexpected_binding_set");
    --image.module.relocation_counts.at(8);
    deferred.decision = BindingDecision::bound;
    rejects("invalid_deferred_call");
    deferred.decision = BindingDecision::deferred;
    slots.at(deferred.target) = 0x70000001;
    rejects("invalid_plt_trap");
    slots.at(deferred.target) = 0x71000000;
    ++slots.at(0x2000);
    rejects("incorrect_relocation");
    ++relative.value;
    rejects("invalid_relative_binding");
}

int main() try {
    storage_bounds();
    init_tables();
    Module lib;
    lib.abi = 0x209;
    lib.soname = "libc.prx";
    lib.symbols.push_back({"bzQExy189ZI#D#A", 0x1001, 1, 1, 0x12, 3});
    lib.segments.push_back({1, 0x1000, 2, 2, 1});
    const std::array<uint8_t, 3> text{0, 0, 0xc3};
    verify_init_env(lib, text);
    auto invalid = [&](Module candidate, std::span<const uint8_t> bytes) {
        try {
            verify_init_env(candidate, bytes);
        } catch (const std::runtime_error&) {
            return;
        }
        throw std::runtime_error("invalid init_env accepted");
    };
    invalid(lib, std::span(text).first(2));
    invalid(lib, std::array<uint8_t, 3>{0, 0, 0x90});
    auto bad = lib;
    bad.symbols.push_back(lib.symbols.front());
    invalid(bad, text);
    bad = lib;
    bad.symbols.front().size = 2;
    invalid(bad, text);
    bad = lib;
    bad.segments.front().flags = 7;
    invalid(bad, text);
    bad = lib;
    bad.relocations.push_back({0xffa, 0, 8, 0, false});
    invalid(bad, text);

    lib.symbols = {{"8G2LB+A3rzg#D#A", 0x1000, 75, 1, 0x12, 3}};
    lib.segments = {{0, 0x1000, 75, 75, 1}};
    std::array<uint8_t, 75> wrapper{};
    verify_atexit_definition(lib, wrapper);
    lib.relocations.push_back({0x104a, 0, 8, 0, false});
    try {
        verify_atexit_definition(lib, wrapper);
        throw std::logic_error("relocated atexit wrapper accepted");
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "invalid_atexit_definition") throw;
    }

    // No guest or CPU. Model a consistent plan where every relocation value
    // tracks its selected address, including when two providers are swapped.
    Plan plan;
    plan.modules.emplace_back().name = "generated";
    auto add = [&](uint64_t target, uint32_t type, uint32_t index, std::string name,
                   std::string module, SymbolKind kind, uint64_t address) {
        Binding b;
        b.module = plan.modules.front().name;
        b.target = target;
        b.type = type;
        b.symbol_index = index;
        b.symbol = name;
        b.decision = BindingDecision::bound;
        b.value = address;
        b.selected = Provider{{module, 0x209, "257/1", kind, name}, ProviderSource::runtime, address};
        b.required = b.selected->identity;
        plan.bindings.push_back(b);
    };
    add(0x2a18048, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, 0x61000000);
    add(0x2a64018, 1, 5, "P330P3dFF68#D#E", "libc.prx", SymbolKind::data, 0x61000000);
    add(0x2a52618, 6, 7, "f7uOxY9mM1U#C#D", "libkernel.prx", SymbolKind::data, 0x61001000);
    add(0x2a52620, 6, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, 0x70000001);
    add(0x2a52628, 6, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, 0x70000002);
    add(0x2a52690, 7, 9, "gQX+4GDQjpM#D#E", "libc.prx", SymbolKind::function, 0x70000001);
    add(0x2a52698, 7, 10, "tIhsqj0qsFE#D#E", "libc.prx", SymbolKind::function, 0x70000002);
    PreparedStartup startup;
    for (const auto& b : plan.bindings)
        if (b.type == 7) startup.targets.emplace(b.value, &b);
    relocated_slots(plan);
    for (auto& b : plan.bindings) {
        b.target += 0x4000;
        b.symbol_index += 23;
        b.symbol[12] = 'Q';
        b.required.identifier = b.selected->identity.identifier = b.symbol;
    }
    LinkOptions options;
    offer_primary(options, Through::first_call, false, false, false);
    const EagerBacking backing(options);
    if (verify_eager_backing(plan, startup, backing) != plan.bindings[3].target)
        throw std::runtime_error("wrong relocated malloc GOT");


    // Move both data providers and both function traps independently of
    // the imported slots, keeping the offered identities authoritative.
    auto moved = plan;
    PreparedStartup relocated;
    for (auto& dep : options.native_dependencies)
        for (auto& e : dep.exports) e.address += 0x20000;
    for (auto& row : moved.bindings) {
        row.value = row.selected->address += 0x20000;
        if (row.type == 7) relocated.targets.emplace(row.value, &row);
    }
    if (verify_eager_backing(moved, relocated, EagerBacking(options)) != moved.bindings[3].target)
        throw std::runtime_error("wrong relocated allocation offer");
    struct Memory final : ps5::cpu::GuestMemory {
        using Result = ps5::cpu::CopyResult;
        std::map<uint64_t, uint64_t> words;
        Result read(uint64_t at, std::span<uint8_t> out) override {
            if (!words.contains(at) || out.size() > 8) return Result::unmapped;
            auto bytes = std::bit_cast<std::array<uint8_t, 8>>(words.at(at));
            std::copy_n(bytes.begin(), out.size(), out.begin());
            return Result::ok;
        }
        Result write(uint64_t, std::span<const uint8_t>) override { return Result::protected_access; }
    } memory;
    for (const auto& row : moved.bindings) {
        memory.words[row.target] = row.value;
        memory.words[row.value] = 0;
    }
    ps5::services::verify_runtime_objects(memory, moved);
    auto reject_object = [&] {
        try { ps5::services::verify_runtime_objects(memory, moved); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "invalid_runtime_object") return;
            throw;
        }
        throw std::logic_error("invalid installed object accepted");
    };
    auto& ref = moved.bindings.front();
    ++memory.words[ref.target];
    reject_object();
    memory.words[ref.target] = ref.value;
    memory.words.erase(ref.value);
    reject_object();

    auto rejects = [&](std::string_view expected) {
        try {
            verify_eager_backing(plan, startup, backing);
        } catch (const std::runtime_error& error) {
            if (error.what() == expected) return;
            throw;
        }
        throw std::runtime_error("bad backing accepted");
    };
    auto& b = plan.bindings;
    std::swap(startup.targets.at(0x70000001), startup.targets.at(0x70000002));
    rejects("invalid_eager_trap");
    std::swap(startup.targets.at(0x70000001), startup.targets.at(0x70000002));
    ++b[5].symbol_index;
    rejects("invalid_eager_backing");
    --b[5].symbol_index;
    b[4].required.module = "other.prx";
    rejects("invalid_eager_provider");
    b[4].required.module = "libc.prx";
    auto target = b[1].target;
    b[1].target = b[0].target;
    rejects("invalid_eager_backing");
    b[1].target = target;
    for (auto& row : b) {
        if (row.selected->identity.kind != SymbolKind::data) continue;
        row.value = row.selected->address = row.type == 1 ? 0x61001000 : 0x61000000;
    }
    rejects("invalid_eager_backing");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
