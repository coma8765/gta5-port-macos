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
        constexpr char version[] = "checked-pcs-v2";
        CC_SHA256_Update(&image, version, sizeof(version));
        CC_SHA256_Update(&image, command, sizeof(uuid_command));
        CC_SHA256_Update(&image, model, sizeof(model));
        CC_SHA256_Update(&image, &settings, sizeof(settings));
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

    // ARM fallback misses often occur inside linked ExecuteThread calls.
    // Record actual compiled starts in publication order, including one-offs.
    static constexpr size_t cold_limit = 16384;
    static constexpr uint64_t spike_ns = 12'000'000;
    Entries cold, frame_pcs;
    uint64_t prior_ns{}, prior_compiled{};
    bool cold_mode{};
    size_t capacity() const { return cold_mode ? cold_limit : limit; }

    Entries load() {
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (errno != ENOENT) path.clear();
            return {};
        }
        path.clear(); // Never replace an existing file, including a bad plan.
        struct stat st{};
        Digest found{};
        Entries pcs(capacity());
        ssize_t bytes = 0;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > off_t(sizeof(found)) &&
            st.st_size <= off_t(sizeof(found) + pcs.size() * sizeof(uint64_t)) && st.st_size % 8 == 0 &&
            read(fd, found.data(), sizeof(found)) == sizeof(found)) {
            bytes = st.st_size - sizeof(found);
            if (read(fd, pcs.data(), bytes) != bytes) bytes = 0;
        }
        close(fd);
        if (!bytes) return {};
        pcs.resize(bytes / 8);
        auto entries = std::move(pcs);
        if (digest(entries) != found) return {};
        return entries;
    }

public:
    bool pending = [] {
        const char* name = std::getenv("PS5_FEX_CHECKED_PLAN");
        return name && *name;
    }();
    bool recording = false;

    void enable_cold() { cold_mode = true; }

    // Called before the next compilation and at every frame boundary. The
    // pinned fork publishes DebugLastCompiledGuestRip on successful return.
    // Never allocate in that callback. Failed/hit lookups can repeat a hint.
    void observe_cold(uint64_t compiled, uint64_t pc) noexcept {
        if (!recording || compiled == prior_compiled) return;
        prior_compiled = compiled;
        if (pc && frame_pcs.size() < cold_limit &&
            (frame_pcs.empty() || frame_pcs.back() != pc))
            frame_pcs.push_back(pc);
    }

    void finish_frame(uint64_t sequence, uint64_t ns) {
        if (!recording || !cold_mode) return;
        const bool spike = sequence > 1 && ns >= prior_ns && ns - prior_ns >= spike_ns;
        if (spike) {
            const auto n = std::min(frame_pcs.size(), cold_limit - cold.size());
            cold.insert(cold.end(), frame_pcs.begin(), frame_pcs.begin() + n);
        }
        prior_ns = ns;
        frame_pcs.clear();
    }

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
        if (recording && cold_mode) {
            cold.reserve(cold_limit);
            frame_pcs.reserve(cold_limit);
        }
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
        if (cold_mode) return;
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

    Entries hot() const {
        std::vector<std::pair<uint64_t, uint64_t>> ranked;
        for (auto [pc, count] : visits)
            if (count >= 2) ranked.emplace_back(count, pc);
        if (ranked.empty()) return {};
        const auto n = std::min(limit, ranked.size());
        std::partial_sort(ranked.begin(), ranked.begin() + n, ranked.end(), std::greater<>{});
        Entries entries;
        for (size_t i = 0; i < n; ++i) entries.push_back(ranked[i].second);
        return entries;
    }

    void save() const {
        if (!recording) return;
        auto entries = cold_mode ? cold : hot();
        if (entries.empty()) return;
        const auto n = entries.size();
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
