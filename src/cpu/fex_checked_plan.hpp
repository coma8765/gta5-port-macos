#pragma once

#include "fex_memory.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cfenv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>

namespace ps5::cpu {
// A private, write-once list of recurring checked ExecuteThread entry PCs.
// A digest detects stale/corrupt hints, never authorizes guest execution.
// CompileRIP always decodes live immutable guest memory using this context.
class FexCheckedPlan {
    static constexpr size_t limit = 512;
    using Digest = std::array<unsigned char, CC_SHA256_DIGEST_LENGTH>;
    using Entries = std::vector<uint64_t>;
    CC_SHA256_CTX image{};
    std::string path;
    std::unordered_map<uint64_t, uint64_t> visits;

    Digest digest(const Entries& pcs) const {
        auto hash = image;
        CC_SHA256_Update(&hash, pcs.data(), pcs.size() * sizeof(uint64_t));
        Digest result{};
        CC_SHA256_Final(result.data(), &hash);
        return result;
    }

    template<class Stop>
    bool identify(const FexMemory& memory, uint64_t settings, Stop stop) {
        // Bind to the linked executable (including the patched static FEX),
        // host model, checked configuration and all immutable text mappings.
        const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));
        if (!header || header->magic != MH_MAGIC_64) return false;
        const auto* command = reinterpret_cast<const load_command*>(header + 1);
        unsigned index = 0;
        while (index < header->ncmds && command->cmd != LC_UUID) {
            command = reinterpret_cast<const load_command*>(
                reinterpret_cast<const char*>(command) + command->cmdsize);
            ++index;
        }
        if (index == header->ncmds) return false;
        char model[256]{};
        size_t length = sizeof(model);
        if (sysctlbyname("machdep.cpu.brand_string", model, &length, nullptr, 0)) return false;
        CC_SHA256_Init(&image);
        // Preserve the original digest stream for the original 32-bit settings.
        constexpr char original[] = "checked-pcs-v1", extended[] = "checked-pcs-v2";
        static_assert(sizeof(original) == sizeof(extended));
        const bool wide = (settings >> 32) != 0;
        CC_SHA256_Update(&image, wide ? extended : original, sizeof(original));
        CC_SHA256_Update(&image, command, sizeof(uuid_command));
        CC_SHA256_Update(&image, model, sizeof(model));
        const auto low = static_cast<uint32_t>(settings);
        if (wide) CC_SHA256_Update(&image, &settings, sizeof(settings));
        else CC_SHA256_Update(&image, &low, sizeof(low));
        bool interrupted = false;
        memory.executable_regions([&](uint64_t base, auto bytes) {
            uint64_t size = bytes.size();
            CC_SHA256_Update(&image, &base, sizeof(base));
            CC_SHA256_Update(&image, &size, sizeof(size));
            while (!bytes.empty()) {
                if (stop()) {
                    interrupted = true;
                    return;
                }
                auto n = std::min<size_t>(bytes.size(), 1 << 20);
                CC_SHA256_Update(&image, bytes.data(), n);
                bytes = bytes.subspan(n);
            }
        });
        return !interrupted;
    }

    Entries load() {
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (errno != ENOENT) path.clear();
            return {};
        }
        path.clear(); // Never replace an existing file, including a bad plan.
        struct stat st{};
        Digest found{};
        std::array<uint64_t, limit> pcs{};
        ssize_t bytes = 0;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > off_t(sizeof(found)) &&
            st.st_size <= off_t(sizeof(found) + sizeof(pcs)) && st.st_size % 8 == 0 &&
            read(fd, found.data(), sizeof(found)) == sizeof(found)) {
            bytes = st.st_size - sizeof(found);
            if (read(fd, pcs.data(), bytes) != bytes) bytes = 0;
        }
        close(fd);
        if (!bytes) return {};
        Entries entries(pcs.begin(), pcs.begin() + bytes / 8);
        if (digest(entries) != found) return {};
        return entries;
    }

public:
    bool pending = [] {
        const char* name = std::getenv("PS5_FEX_CHECKED_PLAN");
        return name && *name;
    }();
    bool recording = false;

    template<class Stop, class Compile>
    bool prepare(const FexMemory& memory, uint64_t settings, Stop stop, Compile compile) {
        pending = false;
        const char* name = std::getenv("PS5_FEX_CHECKED_PLAN");
        if (!name || !*name) return false;
        const auto start = std::chrono::steady_clock::now();
        if (stop() || !identify(memory, settings, stop)) return true;
        path = name;
        auto entries = load();
        recording = !path.empty();
        fenv_t saved;
        fegetenv(&saved);
        size_t submitted = 0;
        for (auto pc : entries) {
            if (stop()) break;
            if (!pc || pc >= (1ULL << 47) || !memory.text(pc)) continue;
            compile(pc);
            ++submitted;
        }
        fesetenv(&saved);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        std::fprintf(stderr, "FEX_CHECKED_PLAN recording=%d entries=%zu submitted=%zu ns=%lld\n",
                     recording, entries.size(), submitted,
                     std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
        return true;
    }

    void observe(uint64_t pc) {
        // Bound training memory without permanently favoring startup code.
        if (visits.size() >= 32 * limit && !visits.contains(pc)) {
            for (auto it = visits.begin(); it != visits.end();) {
                if ((it->second >>= 1) == 0) it = visits.erase(it);
                else ++it;
            }
            return;
        }
        ++visits[pc];
    }

    void save() const {
        if (!recording) return;
        std::vector<std::pair<uint64_t, uint64_t>> ranked;
        for (auto [pc, count] : visits)
            if (count >= 2) ranked.emplace_back(count, pc);
        if (ranked.empty()) return;
        const auto n = std::min(limit, ranked.size());
        std::partial_sort(ranked.begin(), ranked.begin() + n, ranked.end(), std::greater<>{});
        Entries entries;
        for (size_t i = 0; i < n; ++i) entries.push_back(ranked[i].second);
        auto key = digest(entries);
        auto tmp = path + ".XXXXXX";
        int fd = mkstemp(tmp.data());
        if (fd < 0) return;
        const auto bytes = ssize_t(n * sizeof(uint64_t));
        bool ok = write(fd, key.data(), sizeof(key)) == sizeof(key) &&
                  write(fd, entries.data(), bytes) == bytes;
        if (close(fd) || !ok || link(tmp.c_str(), path.c_str()))
            std::fprintf(stderr, "FEX_CHECKED_PLAN save_failed\n");
        unlink(tmp.c_str());
    }
};
}
