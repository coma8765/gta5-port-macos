#include "services/scoped_process.hpp"
#include "services/scoped_cxx.hpp"

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_process_test_failed");
}

void reject(std::string_view expected, auto operation) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        if (expected == error.what()) return;
        throw;
    }
    throw std::runtime_error("missing_scoped_process_rejection");
}

constexpr uint64_t text = 0x800, process = 0x1000, libc = 0x1100, heap = 0x1200, cxx = 0x1300;
constexpr size_t header = 64 + 3 * 56, rela = 0x2000;

struct Fixture {
    std::vector<uint8_t> file;
    size_t next = rela;

    void put(size_t pos, uint64_t value) {
        check(pos + 8 <= file.size());
        std::memcpy(file.data() + pos, &value, 8);
    }
    void pointer(uint64_t slot, uint64_t value) {
        put(next, slot);
        put(next + 8, 8);
        put(next + 16, value);
        next += 24;
    }
    explicit Fixture(size_t extra = 0, size_t operators = 12) : file(rela + (15 + operators + extra) * 24) {
        put(0, 0x09010102464c457f);
        file[8] = 2;
        put(16, 0x1003efe10); // ELF64 x86-64 native executable
        put(24, text);
        put(32, 64);
        file[52] = 64;
        file[54] = 56;
        file[56] = 5;
        auto segment = [&](size_t index, uint64_t type, uint64_t flags, uint64_t at, size_t size) {
            size_t ph = 64 + index * 56;
            put(ph, type | (flags << 32));
            put(ph + 8, at);
            put(ph + 16, at);
            put(ph + 32, size);
            put(ph + 40, size);
            put(ph + 48, 8);
        };
        segment(0, 1, 5, 0, process);
        segment(1, 1, 6, process, file.size() - process);
        segment(2, 2, 4, 512, 64);
        segment(3, 0x61000001, 4, process, 0x60);
        put(512, 7);
        put(520, rela);
        put(528, 8);
        put(536, file.size() - rela);
        put(544, 9);
        put(552, 24);
        put(process, 0x60);
        put(process + 8, 0x54942524f);
        put(libc, 0xa0);
        put(libc + 8, 0x10000000d);
        put(heap, 0x78);
        put(heap + 8, 2);
        put(cxx, 0xc0);
        put(cxx + 8, 3);
        pointer(process + 0x38, libc);
        pointer(libc + 0x30, heap);
        pointer(libc + 0x38, cxx);
        for (size_t i = 0; i < 12; ++i) {
            pointer(heap + 16 + i * 8, text + 8 * i);
            if (i < operators) pointer(cxx + 16 + i * 8, text + 0x100 + 8 * i);
        }
        // Extra writes target zero-fill beyond the file-backed table.
        put(64 + 56 + 40, file.size() - process + extra * 8);
        for (size_t i = 0; i < extra; ++i) pointer(file.size() + i * 8, 0);
        check(next == file.size());
    }

    loader::Plan plan() const {
        auto p = loader::plan_typed("generated", [&](std::string_view) { return file; }, {});
        if (!p.blockers.empty()) throw std::runtime_error(p.blockers.front());
        return p;
    }
};

struct Memory final : cpu::GuestMemory {
    uint64_t bias;
    std::vector<uint8_t> bytes;
    Memory(const loader::Mapping& image, const Fixture& f) : bias(image.bias), bytes(f.file) {
        for (auto r : image.module.relative) {
            if (r.vaddr >= bytes.size()) continue;
            const auto v = r.value(bias);
            std::memcpy(bytes.data() + r.vaddr, &v, 8);
        }
    }
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        if (addr - bias > bytes.size() || out.size() > bytes.size() - (addr - bias))
            return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + (addr - bias), out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("unexpected_scoped_process_write");
    }
};
}

int main() {
    {
        Fixture f;
        auto elf = std::move(f.file);
        constexpr size_t base = 96, data = 0x300;
        f.file.assign(data + elf.size(), 0);
        f.put(0, 0x1d3d154f);
        f.file[13] = 2;
        f.put(16, f.file.size());
        f.put(24, 2);
        for (size_t i = 0; i < 2; ++i) {
            const auto record = 32 + 32 * i;
            const auto size = i ? elf.size() - process : process;
            f.put(record, 0x2804 | (i << 20));
            f.put(record + 8, data + i * process);
            f.put(record + 16, size);
            f.put(record + 24, size);
        }
        std::memcpy(f.file.data() + base, elf.data(), 64 + 5 * 56);
        std::memcpy(f.file.data() + data, elf.data(), elf.size());
        auto plan = f.plan();
        check(services::scoped_process(plan, f.file).initialize == plan.modules.front().bias + text);
        f.put(base + header + 8, process + 8);
        reject("scoped_process_backing_mismatch", [&] { services::scoped_process(plan, f.file); });
    }
    for (auto extra : {0, 65536}) {
        Fixture f(extra);
        auto plan = f.plan();
        const auto& image = plan.modules.front();
        check(image.module.compact_relative == (extra != 0));
        const auto bias = image.bias;
        Memory memory(image, f);
        auto r = services::scoped_process(plan, f.file, &memory);
        check(r.parameters == bias + process && r.libc == bias + libc);
        check(r.heap == bias + heap && r.cxx == bias + cxx);
        check(r.initialize == bias + text && r.finalize == bias + text + 8);
        check(r.replacement("Ujf3KzMvRmI") == bias + text + 6 * 8);
        check(r.replacement(services::realloc_nid) == bias + text + 5 * 8);
        check(r.replacement(services::reallocalign_nid) == bias + text + 7 * 8);
        check(r.replacement(services::posix_memalign_nid) == bias + text + 8 * 8);
        check(r.replacement(services::malloc_stats_fast_nid) == bias + text + 10 * 8);
        for (size_t i = 0; i < r.operators.size(); ++i)
            check(r.operators[i] == bias + text + 0x100 + 8 * i);
        services::ScopedCxx state(plan, r.parameters);
        reject("scoped_heap_initializer_required", [&] { state.dispatch("bzQExy189ZI", memory, {}); });
        check(state.pending_initializer() == r.initialize && state.allocator_finalizer() == r.finalize);
        check(state.allocator_callbacks() == r.allocator);
        memory.bytes[cxx + 0x68] ^= 1;
        reject("scoped_process_memory_mismatch", [&] { services::scoped_process(plan, f.file, &memory); });
    }

    // A replacement heap can omit the whole sized-delete group.
    for (auto extra : {0, 65536}) {
        Fixture f(extra, 8);
        const auto plan = f.plan();
        Memory memory(plan.modules.front(), f);
        const auto r = services::scoped_process(plan, f.file, &memory);
        check(r.initialize == memory.bias + text && r.allocator.back() == memory.bias + text + 11 * 8);
        for (size_t i = 0; i < r.operators.size(); ++i)
            check(r.replacement(r.operator_nids[i]) == (i < 8 ? memory.bias + text + 0x100 + i * 8 : 0));
        memory.bytes[cxx + 0x50] = 1;
        reject("scoped_process_memory_mismatch", [&] { services::scoped_process(plan, f.file, &memory); });
        f.put(cxx + 0x50, text);
        reject("missing_scoped_process_relocation", [&] { services::scoped_process(plan, f.file); });
    }
    for (auto count : {7, 9, 10, 11}) {
        Fixture f(0, count);
        const auto plan = f.plan();
        reject("missing_scoped_process_relocation", [&] { services::scoped_process(plan, f.file); });
    }
    {
        Fixture f(0, 8);
        f.put(536, f.next - rela - 24); // Drop the final heap callback as well.
        const auto plan = f.plan();
        reject("missing_scoped_process_relocation", [&] { services::scoped_process(plan, f.file); });
    }
    {
        Fixture f;
        f.put(536, 3 * 24); // Only the parameter, heap and operator table pointers.
        const auto plan = f.plan();
        Memory memory(plan.modules.front(), f);
        const auto r = services::scoped_process(plan, f.file, &memory);
        check(r.parameters && !r.initialize && !r.finalize);
        check(!r.replacement(services::memalign_nid));
        memory.bytes[heap + 0x20] = 1;
        reject("scoped_process_memory_mismatch", [&] { services::scoped_process(plan, f.file, &memory); });
        f.put(heap + 0x20, text);
        reject("missing_scoped_process_relocation", [&] { services::scoped_process(plan, f.file); });
        f.put(heap + 0x20, 0);
        f.put(536, 4 * 24);
        reject("missing_scoped_process_relocation", [&] { services::scoped_process(f.plan(), f.file); });
    }

    auto malformed = [](size_t pos, uint64_t value, std::string_view reason) {
        Fixture f;
        f.put(pos, value);
        const auto plan = f.plan();
        reject(reason, [&] { services::scoped_process(plan, f.file); });
    };
    malformed(header, 0, "missing_scoped_process");
    malformed(header + 56, 0x61000001, "duplicate_scoped_process");
    malformed(header + 32, 56, "invalid_scoped_process_header");
    malformed(header + 8, process + 8, "scoped_process_backing_mismatch");
    malformed(process + 8, 0, "invalid_scoped_process_parameters");
    malformed(libc + 8, 1, "invalid_scoped_libc_parameters");
    malformed(heap + 8, 3, "unsupported_scoped_heap_table");
    malformed(cxx + 8, 2, "unsupported_scoped_cxx_table");
    malformed(cxx + 0x70, 42, "unsupported_scoped_aligned_operators");
    malformed(rela, process + 0x30, "missing_scoped_process_relocation");
    malformed(rela + 3 * 24 + 16, process, "invalid_scoped_process_segment");
    malformed(rela + 4 * 24 + 16, 0x400000, "unbacked_scoped_process_address");
}
