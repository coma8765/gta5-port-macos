#pragma once

#include "content/internal.hpp"
#include "ps5/cpu.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace ps5::services {
// CopyGuestPath includes the terminator in its limit. Keep the full relative
// path for inode identity, even when the source returns only a basename.
class GuestFilePath {
    bool trailing{}, temporary_root{};
    static constexpr uint32_t error(unsigned n) { return 0x80020000u | n; }

public:
    std::string name;

    uint32_t parse(cpu::GuestMemory& memory, uint64_t address, std::string_view temporary = {}) {
        name.clear();
        for (size_t n = 0; ; ++n) {
            if (n == 1024) return error(63);
            uint8_t byte{};
            if (!address || address > UINT64_MAX - n ||
                memory.read(address + n, {&byte, 1}) != cpu::CopyResult::ok)
                return error(14);
            if (!byte) break;
            name.push_back(static_cast<char>(byte));
        }
        if (name.empty()) return error(2);
        // Empty session-local namespace. Never forward temporary paths to the source tree.
        temporary_root = false;
        if (!temporary.empty() && name.starts_with(temporary)) {
            const auto tail = std::string_view(name).substr(temporary.size());
            if (tail.empty() || tail == "/") {
                name.resize(temporary.size());
                temporary_root = true;
                return 0;
            }
            if (tail.starts_with('/')) {
                try { content::detail::validate(tail.substr(1)); }
                catch (const std::runtime_error&) { return error(22); }
                return error(2);
            }
        }
        if (name == "/app0") name.clear();
        else if (name.starts_with("/app0/")) name.erase(0, 6);
        else return error(13);
        if (name.starts_with('/')) return error(22);
        trailing = name.ends_with('/');
        if (trailing) name.pop_back();
        return validate_relative(name);
    }

    static uint32_t validate_relative(std::string_view name) {
        try { content::detail::validate(name); }
        catch (const std::runtime_error&) { return error(22); }
        for (std::string_view tail = name; !tail.empty();) {
            const auto slash = tail.find('/');
            if (tail.substr(0, slash).size() > 255) return error(63);
            if (slash == tail.npos) break;
            tail.remove_prefix(slash + 1);
        }
        return 0;
    }

    uint32_t lookup(const content::Tree& tree, content::Entry& entry, bool directory_only = false) const {
        if (temporary_root) {
            entry = {"", 0, true};
            return 0;
        }
        try {
            auto found = tree.stat(name);
            if (!found) return error(2);
            if (!found->directory && (trailing || directory_only)) return error(20);
            if (found->directory) found->size = 0;
            if (found->size > INT64_MAX) return error(84);
            entry = std::move(*found);
            return 0;
        } catch (const std::runtime_error& e) {
            return error(std::string_view(e.what()) == "not_directory" ? 20 : 5);
        }
    }
};
}
