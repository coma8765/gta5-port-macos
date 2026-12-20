#pragma once

#include "content/internal.hpp"
#include "services/scoped_file_meta.hpp"

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libkernel.txt. Regular resolve calls
// only, followed by sceKernelAprGetFileSize and sceKernelAprGetFileStat.
inline constexpr std::array<std::string_view, 6> scoped_apr_nids{
    "WT-5NKy42fw", "gEpBkcwxUjw", "i3HWvW35jao", "w5fcCG+t31g", "WvEu7yl3Ivg", "ApkYaHb8Sek"
};

// AnyPS5 7251c7a8 libkernel/Apr/src/Apr.cpp _entryPath, _resolveAll,
// _resolve and _fail. One serialized session with a stable, read-only /app0.
class ScopedApr {
    const content::Tree& tree;
    ScopedFileMeta& metadata;
    struct File { std::string name; uint64_t size; };
    std::vector<File> files;
    std::map<std::string, uint32_t, std::less<>> ids;
    size_t retained{};
    uint32_t error{};
    static constexpr uint32_t missing = UINT32_MAX;
    static constexpr size_t path_limit = 1024;

    uint32_t fail(uint32_t code) {
        error = code;
        return UINT32_MAX;
    }

    static bool store(cpu::GuestMemory& memory, uint64_t base, uint32_t index, auto value) {
        const uint64_t offset = uint64_t(index) * sizeof(value);
        using Bytes = std::array<uint8_t, sizeof(value)>;
        return base <= UINT64_MAX - offset - (sizeof(value) - 1) &&
               memory.write(base + offset, std::bit_cast<Bytes>(value)) == cpu::CopyResult::ok;
    }

    // A full 1024 bytes without a terminator is an unresolved name. A
    // failed copy is EFAULT and must not publish an ENOENT index.
    static bool copy_path(cpu::GuestMemory& memory, uint64_t address, std::string& text, size_t& budget) {
        for (size_t i = 0; i < path_limit; ++i) {
            if (!budget) throw std::runtime_error("apr_path_budget");
            --budget;
            uint8_t c{};
            if (address > UINT64_MAX - i ||
                memory.read(address + i, {&c, 1}) != cpu::CopyResult::ok) return false;
            if (!c) break;
            text.push_back(char(c));
        }
        return true;
    }

    uint32_t resolve(std::string_view path) {
        if (path.size() >= path_limit || !path.starts_with("/app0/")) return missing;
        path.remove_prefix(6);
        if (path.empty() || path.find(':') != path.npos) return missing;
        try { content::detail::validate(path); }
        catch (const std::runtime_error&) { return missing; }
        auto rest = path;
        for (;;) {
            const auto slash = rest.find('/');
            if (rest.substr(0, slash).size() > 255) return missing;
            if (slash == rest.npos) break;
            rest.remove_prefix(slash + 1);
        }
        if (const auto it = ids.find(path); it != ids.end()) return it->second;
        std::optional<content::Entry> entry;
        try { entry = tree.stat(path); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "not_directory") return missing;
            throw;
        }
        if (!entry || entry->directory) return missing;
        if (files.size() >= 65536 || path.size() > (16u << 20) - retained)
            throw std::runtime_error("apr_registry_limit");
        const auto id = uint32_t(files.size());
        files.push_back({std::string(path), entry->size});
        ids.emplace(files.back().name, id);
        retained += path.size();
        return id;
    }

public:
    ScopedApr(const content::Tree& source, ScopedFileMeta& meta) : tree(source), metadata(meta) {}

    // On EAX == -1 the dispatcher must copy this positive errno to guest
    // thread state. Successful calls leave errno unchanged.
    uint32_t last_error() const { return error; }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [plain, sized, prefixed, both, get_size, get_stat] = scoped_apr_nids;
        if (nid == get_size || nid == get_stat) {
            const auto id = uint32_t(r.rdi);
            if (id >= files.size()) return fail(45);
            if (!r.rsi) return fail(22);
            const auto& file = files[id];
            if (nid == get_size) return store(memory, r.rsi, 0, file.size) ? 0 : fail(14);
            const auto result = metadata.copy_out(memory, r.rsi, file.name, file.size, false);
            return result ? fail(result & 0xffff) : 0;
        }

        const bool prefix = nid == prefixed || nid == both;
        if (!prefix && nid != plain && nid != sized) throw std::runtime_error("unsupported_apr_call");
        const auto paths = prefix ? r.rsi : r.rdi;
        const auto count = uint32_t(prefix ? r.rdx : r.rsi);
        const auto outputs = prefix ? r.rcx : r.rdx;
        const auto sizes = nid == both ? r.r8 : nid == sized ? r.rcx : 0;
        const auto failed = nid == both ? r.r9 : nid == plain ? r.rcx : r.r8;
        // The prefixed sized entry also implements the IDs-only wrapper.
        if (!r.rdi || !paths || !outputs || (nid == sized && !sizes)) return fail(22);
        if (!count) return 0;
        if (count > 65536) throw std::runtime_error("apr_batch_limit");
        size_t budget = 8u << 20;
        std::string base;
        if (prefix && !copy_path(memory, r.rdi, base, budget)) return fail(14);
        for (uint32_t i = 0; i < count; ++i) {
            std::array<uint8_t, 8> pointer{};
            const auto offset = 8ull * i;
            if (paths > UINT64_MAX - offset - 7 ||
                memory.read(paths + offset, pointer) != cpu::CopyResult::ok) return fail(14);
            const auto address = std::bit_cast<uint64_t>(pointer);
            uint32_t id = missing;
            if (address && base.size() < path_limit) {
                std::string name = base;
                if (!copy_path(memory, address, name, budget)) return fail(14);
                id = resolve(name);
            }
            const uint64_t size = id == missing ? 0 : files[id].size;
            if (!store(memory, outputs, i, id) || (sizes && !store(memory, sizes, i, size))) return fail(14);
            if (id == missing) {
                if (failed && !store(memory, failed, 0, i)) return fail(14);
                return fail(2);
            }
        }
        return 0;
    }
};
}
