#pragma once
#include "loader/native_image.hpp"

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"
#include "services/constructors.hpp"
#include "services/static_guard.hpp"
#include "services/scoped_cxx_sync.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <string_view>
#include <vector>

namespace ps5::services {
// claimore22/ps5rs 6122a08e data/stubs/by_library/libc.txt. Reuse existing
// libc trap assignments where present. The owner qualifies the binding first.
inline constexpr std::array<std::string_view, 18> scoped_cxx_nids{
    "bzQExy189ZI", "8G2LB+A3rzg", "tsvEmnenz48", guard_acquire_nid, guard_release_nid,
    "2emaaluWzUw", "YaHc3GS7y7g", mutex_lock_nid, mutex_unlock_nid, "5Lf51jvohTQ",
    "0uuqgRz9qfo", "7yMFgcS8EPA", "SreZybSRWpU", "VsP3daJgmVA", "tgioGpKtmbE", "vEaqE-7IZYc",
    "kALvdgEv5ME", "9nf8joUTSaQ"
};

// Serialized startup only. No host callbacks, locks, or process exit handlers.
// ABI references below are boykopovar/AnyPS5 7251c7a8 core/libs/prx/libc/src.
class ScopedCxx {
public:
    template<class A> void checkpoint(A& ar) {
        // Segment permissions, process parameters and hook come from the verified startup plan.
        ar(pending, initialized, heap_api, heap_finalize, exits, active, depth, sync);
        if (depth > active.size() || exits.size() > exit_limit)
            throw std::runtime_error("checkpoint_cxx_state");
        for (size_t i = 0; i < depth; ++i) {
            const auto address = active[i].address;
            if (!address || address % 8 || address > limit - 8)
                throw std::runtime_error("checkpoint_cxx_state");
            for (size_t j = 0; j < i; ++j)
                if (active[j].address == address) throw std::runtime_error("checkpoint_cxx_state");
        }
    }

    struct Exit {
        uint64_t callback, argument, dso;
        bool takes_argument;
    };
    static constexpr size_t exit_limit = 16384;

    // Pass the same immutable, export-tag-qualified snapshot as NativeObjects.
    // Only the verified single RET variant may bypass replacement heap setup.
    ScopedCxx(const loader::Plan& plan, std::span<const uint8_t> libc_file, uint64_t exit_hook = 0)
        : ScopedCxx(plan, uint64_t{}, exit_hook) {
        if (libc_file.size() > 16u << 20) throw std::runtime_error("scoped_libc_limit");
        const auto m = loader::inspect(libc_file, false);
        if (m.soname != "libc.prx" || m.elf_type != 0xfe18 || m.abi != 0x209 ||
            !loader::native_image(m) || !m.symbol_error.empty() || m.versioned || m.compact_relative)
            throw std::runtime_error("invalid_scoped_libc");
        for (const auto& s : m.symbols) {
            if (s.name != "bzQExy189ZI#D#A") continue;
            if (single_ret || s.info != 0x12 || s.visibility != 3 || !s.section ||
                s.section >= 0xff00 || s.size != 1)
                throw std::runtime_error("unsupported_scoped_init_env");
            for (const auto& seg : m.segments) {
                if (!(seg.flags & 1) || (seg.flags & 2) || s.value < seg.vaddr ||
                    s.value - seg.vaddr >= seg.filesz) continue;
                single_ret = libc_file[seg.offset + (s.value - seg.vaddr)] == 0xc3;
            }
            if (!single_ret || std::ranges::any_of(m.relocations, [&](const auto& r) {
                    return r.vaddr <= s.value && s.value - r.vaddr < 8;
                })) throw std::runtime_error("unsupported_scoped_init_env");
        }
        if (!single_ret) throw std::runtime_error("missing_scoped_init_env");
    }

    // Alternate AnyPS5 process-parameter path. Addresses are already biased.
    ScopedCxx(const loader::Plan& plan, uint64_t process_parameters, uint64_t exit_hook = 0)
        : parameters(process_parameters), hook(exit_hook) {
        for (const auto& image : plan.modules) {
            for (auto s : image.module.segments) {
                if (image.bias >= limit || s.vaddr >= limit - image.bias ||
                    s.memsz > limit - image.bias - s.vaddr || s.filesz > s.memsz || (s.flags & 3) == 3)
                    throw std::runtime_error("invalid_scoped_cxx_segment");
                s.vaddr += image.bias;
                segments.push_back(s);
            }
        }
    }

    // Process.cpp:311 and RuntimeSupport.cpp:125. The runtime consumes these
    // records in guest context, with an optional exact DSO filter.
    size_t exit_count() const { return exits.size(); }
    std::optional<Exit> take_exit(uint64_t dso = 0) {
        for (auto i = exits.end(); i != exits.begin();) {
            --i;
            if (dso && i->dso != dso) continue;
            auto record = *i;
            exits.erase(i);
            return record;
        }
        return std::nullopt;
    }

    const std::array<uint64_t, 10>& allocator_callbacks() const { return heap_api; }
    uint64_t allocator_finalizer() const { return heap_finalize; }
    uint64_t pending_initializer() const { return pending; }
    void complete_initializer(uint64_t pc) {
        if (!pending || pending != pc) throw std::runtime_error("invalid_scoped_heap_return");
        pending = 0;
        initialized = true;
    }

    // Void services preserve the incoming RAX. No trap consumes a guest RET.
    uint64_t begin_initializer(cpu::GuestMemory& memory) {
        if (!single_ret && !initialized && !pending) initialize(memory);
        return pending;
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        if (nid == "bzQExy189ZI") {
            if (begin_initializer(memory)) throw std::runtime_error("scoped_heap_initializer_required");
            return r.rax;
        }
        if (nid == "8G2LB+A3rzg" || nid == "tsvEmnenz48") {
            const bool cxa = nid == "tsvEmnenz48";
            if (!cxa && !r.rdi) return 0; // atexit(nullptr), Process.cpp:312
            if (!executable(r.rdi) && (cxa || !hook || r.rdi != hook))
                throw std::runtime_error("invalid_scoped_exit_callback");
            if (exits.size() >= exit_limit) throw std::runtime_error("scoped_exit_limit");
            exits.push_back({r.rdi, cxa ? r.rsi : 0, cxa ? r.rdx : 0, cxa});
            return 0;
        }
        if (nid == guard_acquire_nid || nid == guard_release_nid || nid == "2emaaluWzUw")
            return guard(nid, memory, r);
        if (std::ranges::count(scoped_cxx_sync_nids, nid))
            return sync.dispatch(nid, memory, r, r.fs);
        throw std::runtime_error("unsupported_scoped_cxx");
    }

private:
    static constexpr uint64_t limit = 1ull << 47;
    uint64_t parameters{}, hook{}, pending{};
    bool single_ret{}, initialized{};
    std::array<uint64_t, 10> heap_api{};
    uint64_t heap_finalize{};
    std::vector<loader::Segment> segments;
    std::vector<Exit> exits;
    struct Guard { uint64_t address, owner; };
    std::array<Guard, 64> active{};
    size_t depth{};
    ScopedCxxSync sync;

    bool executable(uint64_t pc) const {
        return pc && std::ranges::any_of(segments, [&](const auto& s) {
            return (s.flags & 1) && pc >= s.vaddr && pc - s.vaddr < s.filesz;
        });
    }
    template<class T> static T read(cpu::GuestMemory& memory, uint64_t addr) {
        static_assert(std::endian::native == std::endian::little);
        std::array<uint8_t, sizeof(T)> bytes{};
        if (!addr || addr % 8 || addr > limit - sizeof(T) || memory.read(addr, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_cxx_read");
        return std::bit_cast<T>(bytes);
    }
    static void store(cpu::GuestMemory& memory, uint64_t addr, uint64_t value) {
        if (!addr || addr % 8 || addr > limit - 8 ||
            memory.write(addr, std::bit_cast<std::array<uint8_t, 8>>(value)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_cxx_write");
    }

    // LocaleSupport.cpp:5069 and ApplicationHeap.cpp:182. A guest initializer
    // must return through the runtime before _init_env can complete.
    void initialize(cpu::GuestMemory& memory) {
        if (pending) throw std::runtime_error("scoped_heap_initializer_required");
        auto process = read<std::array<uint64_t, 8>>(memory, parameters);
        if (process[0] < 0x40 || uint32_t(process[1]) != 0x4942524f)
            throw std::runtime_error("invalid_scoped_process_parameters");
        auto libc = read<std::array<uint64_t, 7>>(memory, process[7]);
        if (libc[0] < 0x38) throw std::runtime_error("invalid_scoped_libc_parameters");
        auto table = read<std::array<uint64_t, 15>>(memory, libc[6]);
        if (table[0] != 0x78 || table[1] != 2 || table[14])
            throw std::runtime_error("invalid_scoped_heap_table");
        for (size_t i = 2; i < 14; ++i)
            if (table[i] && !executable(table[i])) throw std::runtime_error("invalid_scoped_heap_callback");
        const bool replaced = std::any_of(table.begin() + 4, table.begin() + 14, [](auto pc) { return pc; });
        if (replaced && std::find(table.begin() + 4, table.begin() + 11, 0) != table.begin() + 11)
            throw std::runtime_error("incomplete_scoped_heap_api");
        std::copy_n(table.begin() + 4, 10, heap_api.begin());
        heap_finalize = table[3];
        pending = table[2];
        initialized = !pending;
    }

    // exception/GuardSupport.cpp:12-49. Keep the other six bytes intact.
    uint64_t guard(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto word = read<uint64_t>(memory, r.rdi);
        if (nid == guard_acquire_nid) {
            for (size_t i = 0; i < depth; ++i) {
                if (active[i].address != r.rdi) continue;
                if (active[i].owner != r.fs && (word & 0xffff) == 0x100)
                    throw std::runtime_error("scoped_lock_wait");
                throw std::runtime_error("scoped_guard_busy");
            }
            if (word & 0xff) return 0;
            if ((word & 0xff00) || depth == active.size())
                throw std::runtime_error("scoped_guard_busy");
            store(memory, r.rdi, word | 0x100);
            active[depth++] = {r.rdi, r.fs};
            return 1;
        }
        // Other threads can enter guards between this thread's acquire and release.
        size_t end = depth;
        while (end && active[end - 1].owner != r.fs) --end;
        if (!end || active[end - 1].address != r.rdi || (word & 0xffff) != 0x100)
            throw std::runtime_error("invalid_scoped_guard_owner");
        store(memory, r.rdi, (word & ~uint64_t{0xffff}) | (nid == guard_release_nid));
        for (size_t i = end; i < depth; ++i) active[i - 1] = active[i];
        active[--depth] = {};
        return r.rax;
    }
};
}
