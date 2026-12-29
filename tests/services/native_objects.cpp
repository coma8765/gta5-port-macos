#include "services/native_objects.hpp"

#include <chrono>
#include <iostream>

using namespace ps5;
using services::NativeObjects;

namespace {
constexpr uint64_t base = 0x40000000;
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Synthetic ELF. Addresses, data, RTTI strings and callback aliases are
// artificial. Only the public symbol identities and ABI shapes are required.
struct Fixture {
    std::vector<uint8_t> file = std::vector<uint8_t>(0xb000);
    size_t extended_rela{}, extended_symbol{};
    size_t name = 1, symbols = 1, rela = 0x9000, dynamic = 0x8000;

    template<class T>
    void put(size_t offset, T value) {
        require(offset + sizeof(T) <= file.size(), "fixture overflow");
        std::memcpy(file.data() + offset, &value, sizeof(T));
    }
    size_t text(std::string_view value) {
        const auto start = name;
        std::memcpy(file.data() + 0x7000 + name, value.data(), value.size());
        name += value.size() + 1;
        return start;
    }
    void symbol(std::string nid, uint64_t address, uint64_t size) {
        const auto at = 0x7400 + symbols++ * 24;
        put(at, uint32_t(text(nid + "#D#A")));
        file[at + 4] = 0x11;
        file[at + 5] = 3;
        file[at + 6] = 1;
        put(at + 8, address);
        put(at + 16, size);
    }
    void ptr(uint64_t at, uint64_t value) {
        put(rela, at);
        put(rela + 8, uint64_t{8});
        put(rela + 16, value);
        rela += 24;
    }
    void tag(uint64_t id, uint64_t value) {
        put(dynamic, id);
        put(dynamic + 8, value);
        dynamic += 16;
    }
    explicit Fixture(bool extra = false, bool rtti = false) {
        put(0, 0x464c457fu);
        file[4] = 2;
        file[5] = file[6] = 1;
        put(7, uint16_t{0x209});
        put(16, uint16_t{0xfe18});
        file[18] = 62;
        file[32] = file[52] = 64;
        file[54] = 56;
        auto segment = [&](uint32_t type, uint32_t flags, uint64_t addr, uint64_t size, uint64_t bss = 0) {
            const auto ph = 64 + file[56]++ * 56;
            put(ph, type);
            put(ph + 4, flags);
            put(ph + 8, addr);
            put(ph + 16, addr);
            put(ph + 32, size);
            put(ph + 40, size + bss);
        };
        segment(1, 1, 0x1000, 4096);
        segment(1, 4, 0x2000, 4096);
        segment(1, 6, 0x3000, 8192, 8192);
        segment(1, 0, 0x7000, 0x4000);
        symbol("P330P3dFF68", 0x2000, 4);
        symbol("FQ9NFbBHb5Y", 0x2010, 8);
        put(0x2000, 0x12345678u);
        put(0x2010, uint64_t{0xabcdef});
        int index = 0;
        for (auto nid : {"1TDo-ImqkJc", "2sWzhYqFH4E", "H8AprKeZtNg"}) {
            auto addr = 0x3000 + index * 512;
            auto buf = 0x5000 + index * 256;
            symbol(nid, addr, 456);
            file[addr] = ++index;
            for (int i = 1; i <= 5; ++i) ptr(addr + 8 * i, buf + (i == 2 ? 256 : 0));
            ptr(addr + 48, addr + 126);
            ptr(addr + 56, addr + 68);
        }
        symbol("5PfqUBaQf4g", 0x5400, 96);
        symbol("wiR+rIcbnlc", 0x5500, 24);
        symbol("Qoo175Ig+-k", 0x5600, 8);
        symbol("H4fcpQOpc08", 0x5700, 4);
        symbol("Cv+zC4EjGMA", 0x5800, 8);
        symbol("eVFYZnYNDo0", 0x5900, 8);
        symbol("E14mW8pVpoE", 0x5a00, 8);

        uint64_t table = 0x4000;
        auto vtable = [&](const char* nid, int size, uint64_t info = 0x3800) {
            symbol(nid, table, size);
            ptr(table + 8, info);
            for (int i = 16; i < size; i += 8) ptr(table + i, 0x1000 + i);
            table += 128;
        };
        for (auto nid : {"byV+FWlAnB4", "pZ9WXcClPO8", "9ByRMdo7ywg"}) vtable(nid, 80);
        for (auto nid : {"apHKv46QaCw", "-L+-8F0+gBc", "yLE5H3058Ao"}) vtable(nid, 48);
        vtable("aK1Ymf-NhAs", 104);
        vtable("1kZFcktOm+s", 112);
        ptr(0x3800, 0x4090);
        ptr(0x3808, 0x2040);
        ptr(0x3810, 0x3900);
        ptr(0x3900, 0x4010);
        ptr(0x3908, 0x2050);
        file[0x2040] = 'X';
        file[0x2050] = 'Y';

        if (extra) symbol("VmqsS6auJzo", 0x5b00, 8);
        if (rtti) {
            extended_rela = rela;
            extended_symbol = 0x7400 + symbols * 24;
            symbol("HIhqigNaOns", 0x2080, 16);
            put(0x2080, uint64_t{0x7ff0000000000000});
            put(0x2088, uint64_t{0x1234});
            vtable("aeHxLWwq0gQ", 56);
            vtable("CSEjkTYt5dw", 56);
            vtable("Bq8m04PN1zw", 48);
            vtable("tVHE+C8vGXk", 48, 0x3a40);
            // Shared with the first, required table and with the new tables.
            symbol("sBCTjFk7Gi4", 0x3800, 24);
            std::memcpy(file.data() + 0x2050, "St9exception", 13);
            uint64_t addr = 0x3a00, label = 0x2100;
            for (auto nid : {"bLPn1gfqSW8", "qOD-ksTkE08", "BJCgW9-OxLA"}) {
                symbol(nid, addr, 24);
                ptr(addr, 0x4090);
                ptr(addr + 8, label);
                ptr(addr + 16, 0x3900);
                if (addr == 0x3a40) std::memcpy(file.data() + label, "St8bad_cast", 12);
                else file[label] = 'Z';
                label += 16;
                addr += 0x40;
            }
        }
        if (rtti) {
            const auto function = 0x7400 + symbols * 24;
            symbol("47RvLSo2HN8", 0x1010, 1);
            file[function + 4] = 0x12;
        }
        const auto libc = text("libc");
        tag(0x61000043, (257ull << 32) + libc);
        tag(0x61000047, (0x30001ull << 32) + libc);
        tag(14, text("libc.prx"));
        tag(5, 0x7000);
        tag(10, name);
        tag(6, 0x7400);
        tag(11, 24);
        tag(4, 0x7800);
        put(0x7800, 1u);
        put(0x7804, uint32_t(symbols));
        tag(7, 0x9000);
        tag(8, rela - 0x9000);
        tag(9, 24);
        tag(0, 0);
        segment(2, 0, 0x8000, dynamic - 0x8000);
    }
};

void reject(auto mutate, std::string_view expected, uint64_t address = base) {
    Fixture fixture;
    mutate(fixture);
    try {
        NativeObjects objects(fixture.file, address);
    } catch (const std::runtime_error& e) {
        if (e.what() == expected) return;
        throw;
    }
    throw std::runtime_error("invalid native objects accepted");
}

void verify(uint64_t address) {
    NativeObjects original(Fixture{}.file, address);
    NativeObjects previous(Fixture{true}.file, address);
    NativeObjects objects(Fixture{true, true}.file, address);
    require(original.exports().size() == 20 && previous.exports().size() == 21 &&
            objects.exports().size() == 30 && objects.addresses().size() == 30 &&
            std::ranges::equal(previous.addresses(), std::span(objects.addresses()).first(21)) &&
            std::ranges::equal(original.addresses(),
                std::span(objects.addresses()).first(20)), "incomplete libc objects");
    auto find = [&](std::string_view nid) {
        for (const auto& e : objects.exports())
            if (e.nid == nid && e.kind == loader::SymbolKind::data) return e.address;
        throw std::runtime_error("missing export");
    };
    for (const auto& e : objects.exports())
        require(std::ranges::count(objects.addresses(), e.address) == 1 && objects.contains(e.address, 0) &&
                !objects.contains(e.address, -1) && !objects.contains(e.address + 1, 0), "invalid export range");
    const auto vt = find("byV+FWlAnB4"), si = find("pZ9WXcClPO8"), out = find("2sWzhYqFH4E");
    require(objects.contains(vt, 16) && objects.contains(vt, 79) && !objects.contains(vt, 80) &&
            !objects.contains(vt, INT64_MAX) && !objects.contains(out, 456), "invalid object addend");

    auto engine = cpu::unicorn();
    objects.map(*engine);
    auto word = [&](uint64_t addr) {
        std::array<uint8_t, 8> value;
        require(engine->memory().read(addr, value) == cpu::CopyResult::ok, "object unreadable");
        return std::bit_cast<uint64_t>(value);
    };
    require(word(find("P330P3dFF68")) == 0x12345678 && word(find("FQ9NFbBHb5Y")) == 0xabcdef,
            "wrong libc constants");
    require(word(out) == 2 && word(out + 8) == word(find("1TDo-ImqkJc") + 16) &&
            word(out + 16) == word(out + 8) + 256 && word(out + 48) == out + 126 &&
            word(out + 56) == out + 68 && !word(word(out + 8)), "invalid stream backing");
    const auto info = word(vt + 8);
    require(!word(vt) && word(info) == si + 16 && word(word(info + 16)) == vt + 16 &&
            word(word(info + 8)) == 'X', "incorrect guest RTTI");
    const auto pc = word(vt + 16);
    require(objects.traps().size() == 12 && objects.traps().at(pc).slot == 0 &&
            objects.traps().at(pc).kind == loader::SymbolKind::function && word(si + 16) == pc,
            "wrong callback stop identity");
    const std::array<uint8_t, 1> byte{42};
    auto& memory = engine->memory();
    auto inf = find("HIhqigNaOns");
    require(word(inf) == 0x7ff0000000000000 && word(inf + 8) == 0x1234 &&
            memory.write(inf, byte) == cpu::CopyResult::protected_access, "infinity backing");
    require(find("sBCTjFk7Gi4") == info && word(find("tVHE+C8vGXk") + 8) == find("qOD-ksTkE08"),
            "duplicate guest typeinfo");
    for (auto nid : {"bLPn1gfqSW8", "qOD-ksTkE08", "BJCgW9-OxLA"}) {
        const auto addr = find(nid);
        require(word(addr) == si + 16 && word(addr + 16) == word(info + 16) &&
                objects.contains(addr, 23) && !objects.contains(addr, 24), "typeinfo backing");
    }
    for (auto nid : {"aeHxLWwq0gQ", "CSEjkTYt5dw", "Bq8m04PN1zw", "tVHE+C8vGXk"}) {
        const auto addr = find(nid);
        require(objects.contains(addr, 16) && !word(addr) && word(addr + 16) == pc &&
                memory.write(addr, byte) == cpu::CopyResult::protected_access, "vtable backing");
    }
    require(objects.supports_bad_cast_d1() && !original.supports_bad_cast_d1(), "bad_cast contract");
    const auto self = find("5PfqUBaQf4g");
    auto reject_d1 = [&](uint64_t at) {
        try { objects.destroy_bad_cast(memory, at); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "invalid_bad_cast_destructor") return;
            throw;
        }
        throw std::runtime_error("accepted unsupported bad_cast object");
    };
    reject_d1(0);
    reject_d1(self);
    reject_d1(self + 1);
    reject_d1(address + NativeObjects::extent);
    auto vptr = find("tVHE+C8vGXk") + 16;
    engine->write(self, std::bit_cast<std::array<uint8_t, 8>>(vptr));
    objects.destroy_bad_cast(memory, self);
    require(word(self) == vptr, "complete destructor changed object");
    engine->write(self, std::array<uint8_t, 8>{});
    auto bss = find("VmqsS6auJzo");
    require(!word(bss) && objects.contains(bss, 7) && !objects.contains(bss, 8) &&
            memory.write(bss, byte) == cpu::CopyResult::ok && word(bss) == 42, "optional BSS object");
    require(!word(find("5PfqUBaQf4g")) && memory.write(find("5PfqUBaQf4g"), byte) == cpu::CopyResult::ok &&
            memory.write(vt, byte) == cpu::CopyResult::protected_access &&
            memory.write(pc, byte) == cpu::CopyResult::protected_access &&
            memory.write(address + NativeObjects::extent, byte) == cpu::CopyResult::unmapped, "object permissions");
    auto thread = engine->create({pc});
    auto exit = engine->run(thread, 8, std::chrono::steady_clock::now() + std::chrono::seconds(1));
    require(exit.reason == cpu::Reason::service && exit.trap_pc == pc && exit.detail == "int3", "missing stop");
}
}

int main() try {
    reject([](auto&) {}, "invalid_native_object_base", base + 1);
    reject([](auto&) {}, "invalid_native_object_base", (1ull << 47) - 4096);
    reject([](auto& f) {
        f = Fixture{true};
        f.put(0x7400 + 21 * 24 + 16, uint64_t{4});
    }, "invalid_native_object_export");
    reject([](auto& f) { f.file[7] = 0; }, "unsupported_native_object_module");
    reject([](auto& f) { f.file[0x801c] = 2; }, "invalid_native_object_library");
    reject([](auto& f) { f.put(0x8010, uint64_t{5}); }, "duplicate_native_object_tag");
    reject([](auto& f) { f.file[0x7400 + 24 + 16] = 5; }, "invalid_native_object_export");
    reject([](auto& f) { f.put(0x9008, uint64_t{6}); }, "invalid_native_object_pointer");
    reject([](auto& f) { f.put(0x9000, uint64_t{0x3007}); }, "unexpected_native_object_write");
    reject([](auto& f) { f.put(0x9010, uint64_t{0x3000}); }, "invalid_native_object_segment");
    reject([](auto& f) { f.put(0x9000 + 24 + 16, uint64_t{0x5200}); }, "invalid_native_stream_buffer");
    reject([](auto& f) { f.put(0x9000 + 22 * 24 + 16, uint64_t{0x2000}); }, "invalid_native_object_segment");
    reject([](auto& f) { f.put(f.rela - 3 * 24 + 16, uint64_t{0x3800}); }, "native_object_alias");
    reject([](auto& f) {
        f = Fixture{true, true};
        f.put(f.extended_symbol + 16, uint64_t{8});
    }, "invalid_native_object_export");
    reject([](auto& f) {
        f = Fixture{true, true};
        f.put(f.extended_rela + 24 + 16, uint64_t{0x2000});
    }, "invalid_native_object_segment");
    reject([](auto& f) {
        f = Fixture{true, true};
        f.put(f.extended_symbol + 6 * 24 + 8, uint64_t{0x3900});
    }, "invalid_native_rtti");
    Fixture mismatch{true, true};
    mismatch.file[0x2110] = 'X';
    require(!NativeObjects(mismatch.file, base).supports_bad_cast_d1(), "accepted wrong RTTI");
    verify(base);
    verify(base + 0x800000);
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
