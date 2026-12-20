#include "scoped_entry.hpp"

#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Generated ELF headers, with identity file/virtual offsets.
struct Elf {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0xb000);
    template<class T> void put(size_t at, T value) {
        check(at + sizeof(T) <= bytes.size(), "fixture overflow");
        std::memcpy(bytes.data() + at, &value, sizeof(T));
    }
    explicit Elf(uint16_t type) {
        put(0, 0x464c457fu);
        bytes[4] = 2;
        bytes[5] = bytes[6] = 1;
        put(7, uint16_t{0x209});
        put(16, type);
        bytes[18] = 62;
        bytes[32] = bytes[52] = 64;
        bytes[54] = 56;
    }
    void segment(uint32_t kind, uint32_t flags, uint64_t at, uint64_t size, uint64_t mem) {
        const auto ph = 64 + bytes[56]++ * 56;
        put(ph, kind);
        put(ph + 4, flags);
        put(ph + 8, at);
        put(ph + 16, at);
        put(ph + 32, size);
        put(ph + 40, mem);
        put(ph + 48, uint64_t{8});
    }
};

// Small synthetic data provider with one shared RTTI node and stop.
services::NativeObjects backing() {
    Elf lib(0xfe18);
    lib.segment(1, 1, 0x1000, 4096, 4096);
    lib.segment(1, 4, 0x2000, 4096, 4096);
    lib.segment(1, 6, 0x3000, 8192, 16384);
    lib.segment(1, 0, 0x7000, 16384, 16384);
    uint32_t name = 1, count = 1;
    auto text = [&](std::string s) {
        const auto at = name;
        std::memcpy(lib.bytes.data() + 0x7000 + name, s.c_str(), s.size() + 1);
        name += s.size() + 1;
        return at;
    };
    auto symbol = [&](std::string nid, uint64_t at, uint64_t size) {
        const auto sym = 0x7400 + count++ * 24;
        lib.put(sym, text(nid + "#D#A"));
        lib.put(sym + 4, 0x10311u);
        lib.put(sym + 8, at);
        lib.put(sym + 16, size);
    };
    uint64_t rela = 0x9000;
    auto ptr = [&](uint64_t at, uint64_t value) {
        lib.put(rela, at);
        lib.put(rela + 8, uint64_t{8});
        lib.put(rela + 16, value);
        rela += 24;
    };
    symbol("P330P3dFF68", 0x2000, 4);
    symbol("FQ9NFbBHb5Y", 0x2010, 8);
    unsigned i = 0;
    for (auto nid : {"1TDo-ImqkJc", "2sWzhYqFH4E", "H8AprKeZtNg"}) {
        const auto s = 0x3000 + 512 * i, buf = 0x5000 + 256 * i;
        symbol(nid, s, 456);
        for (int j = 1; j <= 5; ++j) ptr(s + j * 8, buf + (j == 2 ? 256 : 0));
        ptr(s + 48, s + 126);
        ptr(s + 56, s + 68);
        ++i;
    }
    symbol("5PfqUBaQf4g", 0x5400, 96);
    symbol("wiR+rIcbnlc", 0x5500, 24);
    symbol("H4fcpQOpc08", 0x5600, 4);
    int bss = 0x5700;
    for (auto nid : {"Qoo175Ig+-k", "Cv+zC4EjGMA", "eVFYZnYNDo0", "E14mW8pVpoE"})
        symbol(nid, bss += 8, 8);
    int vt = 0x4000;
    auto table = [&](const char* nid, int size) {
        symbol(nid, vt, size);
        ptr(vt + 8, 0x3800);
        for (int j = 16; j < size; j += 8) ptr(vt + j, 0x1000);
        vt += 128;
    };
    for (auto nid : {"byV+FWlAnB4", "pZ9WXcClPO8", "9ByRMdo7ywg"}) table(nid, 80);
    for (auto nid : {"apHKv46QaCw", "-L+-8F0+gBc", "yLE5H3058Ao"}) table(nid, 48);
    table("aK1Ymf-NhAs", 104);
    table("1kZFcktOm+s", 112);
    ptr(0x3800, 0x4010);
    ptr(0x3808, 0x2020);
    lib.bytes[0x2020] = 'X';
    lib.put(0x7800, 1u);
    lib.put(0x7804, count);
    const auto libc = text("libc");
    const uint64_t tags[]{0x61000043, (257ull << 32) + libc, 0x61000047, (0x30001ull << 32) + libc,
                          14, text("libc.prx"), 5, 0x7000, 10, name, 6, 0x7400, 11, 24, 4, 0x7800,
                          7, 0x9000, 8, rela - 0x9000, 9, 24, 0, 0};
    std::memcpy(lib.bytes.data() + 0x8000, tags, sizeof(tags));
    lib.segment(2, 0, 0x8000, sizeof(tags), sizeof(tags));
    return {lib.bytes, object_base};
}

constexpr uint64_t bias = 0x800000, data = 0x4000, entry = 0x1100, hle = traps + 3 * page;

struct Application {
    Elf elf{0xfe10};
    loader::Plan plan;
    Application(const services::NativeObjects& objects) {
        using namespace loader;
        elf.put(24, entry);
        elf.segment(1, 1, 0x1000, 4096, 4096);
        elf.segment(1, 6, data, 256, 0x1080);
        elf.segment(1, 0, 0x5080, 128, 128);
        elf.segment(7, 4, data, 8, 13);
        auto emit = [&](unsigned offset, std::initializer_list<uint8_t> code) {
            std::copy(code.begin(), code.end(), elf.bytes.begin() + entry + offset);
        };
        emit(0, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50,
                 0x44, 0x8b, 0x37, 0x48, 0x89, 0xf3, 0x4c, 0x8d, 0x7f, 8});
        emit(25, {0x48, 0x89, 0xdf});
        emit(33, {0x48, 0x8b, 0x3d});
        auto call = [&](unsigned offset, int target) {
            emit(offset, {0xe8});
            elf.put(entry + offset + 1, int32_t(target - int(entry + offset + 5)));
        };
        call(20, 0x1300);
        call(28, 0x1310);
        call(40, 0x1310);
        call(45, 0x1200);

        auto& image = plan.modules.emplace_back();
        image.name = "generated";
        image.bias = bias;
        plan.initialization = {image.name};
        plan.stateless_dependencies.insert("libc.prx");
        auto& m = image.module;
        m = inspect(elf.bytes);
        m.init = 0x1200;
        m.compact_relative = true;
        m.relative = {{data, 0x1300}, {0x5078, 0x1200}};
        m.relocation_counts[8] = 2;
        m.symbols.emplace_back();
        auto bind = [&](std::string nid, uint64_t pc, SymbolKind kind, int64_t addend = 0) {
            auto& b = plan.bindings.emplace_back();
            b.module = image.name;
            b.symbol = nid + "#a#B";
            b.symbol_index = uint32_t(m.symbols.size());
            b.offset = data + b.symbol_index * 8;
            b.target = bias + b.offset;
            b.addend = addend;
            b.type = pc ? 1 : 7;
            b.required = {"libc.prx", 0x209, "257/1", kind, b.symbol};
            b.deferred = !pc;
            if (pc) b.selected = Provider{b.required, ProviderSource::runtime, pc};
            b.decision = pc ? BindingDecision::bound : BindingDecision::deferred;
            b.value = pc + addend;
            m.symbols.push_back({b.symbol, 0, 0, 0, uint8_t(kind == SymbolKind::function ? 0x12 : 0x11), 0});
            m.relocations.push_back({b.offset, addend, b.type, b.symbol_index, !pc});
        };
        const auto vt = std::ranges::find(objects.exports(), "byV+FWlAnB4", &NativeExport::nid);
        bind(vt->nid, vt->address, SymbolKind::data, 16);
        const auto catalog = scoped_profile(&objects);
        const auto libc = std::ranges::find(catalog.native_dependencies, "libc.prx", &NativeDependency::dependency);
        for (auto nid : {"bzQExy189ZI", "Qazy8LmXTvw"}) {
            const auto offer = std::ranges::find(libc->exports, nid, &NativeExport::nid);
            check(offer != libc->exports.end(), "missing fixture provider");
            bind(nid, offer->address, SymbolKind::function);
        }
        bind("BBBBBBBBBBB", 0, SymbolKind::function);
        const auto stop = std::ranges::find(scoped_calls, true, &ScopedCall::terminal);
        bind(std::string(stop->nid), stop->pc, SymbolKind::function);
    }
};
}

int main() try {
    const auto objects = backing();
    Application app(objects);
    auto reject = [&](auto mutate, std::string_view reason) {
        auto bad = app;
        mutate(bad);
        auto engine = cpu::unicorn();
        try {
            prepare_scoped_entry(*engine, bad.plan, bad.elf.bytes, objects);
        } catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            std::array<uint8_t, 1> byte{};
            check(engine->memory().read(bias + data, byte) == cpu::CopyResult::unmapped, "partial mapping");
            return;
        }
        throw std::runtime_error("unsafe preparation accepted");
    };
    reject([](auto& a) { a.elf.bytes[24]++; }, "scoped_image_mismatch");
    reject([](auto& a) { a.elf.bytes[entry + 45] = 0; }, "native_entry_unverified");
    reject([](auto& a) { a.plan.modules[0].module.init = 0x1210; }, "native_init_owner_unverified");
    reject([](auto& a) { a.plan.modules[0].module.tls->align = 3; }, "invalid_scoped_tls");
    reject([](auto& a) { a.plan.modules[0].module.tls->offset++; }, "invalid_scoped_tls_template");
    reject([](auto& a) { a.plan.modules[0].module.segments.push_back({0, hle - bias, 0, page, 6}); },
           "scoped_mapping_overlap");
    for (auto address : {services::Heap::base, services::Heap::secondary_base, object_base, guard})
        reject([&](auto& a) { a.plan.modules[0].module.segments.push_back({0, address - bias, 0, page, 6}); },
               "scoped_mapping_overlap");
    // Even a qualified dependency cannot move a function to another HLE slot.
    reject([](auto& a) {
        auto& b = a.plan.bindings[2];
        b.selected->address = b.value = b.value == hle ? hle + 2 : hle;
    }, "invalid_scoped_provider");
    reject([](auto& a) { a.plan.bindings[1].selected->identity.version = "257/2"; }, "invalid_scoped_provider");
    reject([](auto& a) { a.plan.bindings[2].selected->address = ++a.plan.bindings[2].value; },
           "invalid_scoped_provider");

    {
        auto bss = app;
        bss.plan.modules.front().module.tls = loader::Segment{0, 0x3500, 0, 8, 4, 8};
        auto fresh = cpu::unicorn();
        const auto zero = prepare_scoped_entry(*fresh, bss.plan, bss.elf.bytes, objects);
        std::array<uint8_t, 8> tls{};
        check(fresh->memory().read(zero.entry.fs - 8, tls) == cpu::CopyResult::ok &&
              !std::bit_cast<uint64_t>(tls) && !fresh->began_execution(), "wrong zero-only TLS");
    }
    auto engine = cpu::unicorn();
    const auto startup = prepare_scoped_entry(*engine, app.plan, app.elf.bytes, objects);
    auto read = [&]<class T = uint64_t>(uint64_t addr, T = {}) {
        std::array<uint8_t, sizeof(T)> bytes;
        engine->read(addr, bytes);
        return std::bit_cast<T>(bytes);
    };
    const auto& r = startup.entry;
    check(!engine->began_execution() && startup.constructors.empty() && startup.origin == gpu::Origin::live,
          "premature guest startup");
    check(r.rip == bias + entry && r.rsp % 16 == 8 && r.rdi == r.rsp + 8 && r.rsi == callbacks + 1 &&
          read(r.rsp) == callbacks && read(r.rdi) == 1 && !read(r.rdi + 16), "wrong entry ABI");
    const auto arg = read(r.rdi + 8);
    check(startup.argument_record == std::vector<uint64_t>{1, arg, 0} &&
          read(arg, std::array<char, 10>{}) == std::to_array("generated"), "wrong argument record");
    check(read(r.fs) == r.fs && read(r.fs - 16) == bias + 0x1300 && !read(r.fs - 8), "wrong TLS");
    check(read(bias + 0x5078) == bias + 0x1200 && read(bias + data + 8) == app.plan.bindings[0].value,
          "missing tail or object relocation");
    std::array<uint8_t, 1> byte{};
    auto& mem = engine->memory();
    check(mem.read(bias + 0x5080, byte) != cpu::CopyResult::ok &&
          mem.write(guard, byte) == cpu::CopyResult::protected_access &&
          mem.read(top - scoped_stack_size - 1, byte) == cpu::CopyResult::unmapped, "unsafe permissions");
    check(read(app.plan.bindings[1].value, uint16_t{}) == 0xc3cc &&
          read(app.plan.bindings[2].value, uint16_t{}) == 0xc3cc &&
          read(callbacks, uint16_t{}) == 0xcccc, "wrong callable stubs");
    for (auto pc : {read(bias + data + 32), app.plan.bindings.back().value})
        check(startup.targets.contains(pc) && read(pc, uint8_t{}) == 0xcc &&
              read(pc + 1, uint8_t{}) != 0xc3, "unsupported return enabled");
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
