#pragma once
#include "fex_memory.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>

namespace ps5::cpu {
// The file is untrusted. Its only authority is to nominate entry PCs.
// Re-decode every candidate from current RX backing before compilation.
class FexProfile {
    using Digest = std::array<unsigned char, CC_SHA256_DIGEST_LENGTH>;
    Digest key{};
    std::string path;
public:
    static constexpr unsigned limit = 4096;
    using Entries = std::vector<uint64_t>;
    template<class Stop> Entries load(const FexMemory& memory, Stop stop) {
        const auto* name = std::getenv("PS5_FEX_AOT_CACHE");
        if (!name || !*name) return {};
        if (stop()) return {};
        path = name;
        CC_SHA256_CTX hash;
        CC_SHA256_Init(&hash);
        constexpr char version[] = "plan-v3/f11af159d180c7f906b43c4fa3fd660f493ee18f/"
#ifdef PS5_FEX_CHECKED_IR
            "checked-mov-v1/"
#endif
            "arm64/avx-split/64bit/4096/rx/checked-memory/linked8/" __clang_version__;
        CC_SHA256_Update(&hash, version, sizeof(version));
        char model[256]{};
        size_t size = sizeof(model);
        if (sysctlbyname("machdep.cpu.brand_string", model, &size, nullptr, 0)) {
            path.clear();
            return {};
        }
        CC_SHA256_Update(&hash, model, size);
        memory.executable_regions([&](uint64_t base, auto bytes) {
            uint64_t length = bytes.size();
            CC_SHA256_Update(&hash, &base, sizeof(base));
            CC_SHA256_Update(&hash, &length, sizeof(length));
            while (!bytes.empty()) {
                if (stop()) {
                    path.clear();
                    return;
                }
                auto n = std::min<size_t>(bytes.size(), 1 << 20);
                CC_SHA256_Update(&hash, bytes.data(), n);
                bytes = bytes.subspan(n);
            }
        });
        if (path.empty()) return {};
        CC_SHA256_Final(key.data(), &hash);
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (errno != ENOENT) path.clear();
            return {};
        }
        // Existing input is read-only, even if corrupt or incompatible.
        path.clear();
        Digest found{};
        struct stat st{};
        Entries entries;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > off_t(sizeof(key)) &&
            st.st_size <= off_t(sizeof(key) + limit * 8) && st.st_size % 8 == 0 &&
            read(fd, found.data(), sizeof(found)) == sizeof(found) && found == key) {
            entries.resize((st.st_size - sizeof(key)) / 8);
            if (read(fd, entries.data(), entries.size() * 8) != ssize_t(entries.size() * 8))
                entries.clear();
        }
        close(fd);
        return entries;
    }
    void save(const Entries& entries) const {
        if (path.empty() || entries.empty()) return;
        std::string tmp = path + ".XXXXXX";
        int fd = mkstemp(tmp.data());
        if (fd < 0) return;
        auto bytes = std::min<size_t>(limit, entries.size()) * 8;
        bool ok = write(fd, key.data(), sizeof(key)) == sizeof(key) &&
                  write(fd, entries.data(), bytes) == ssize_t(bytes);
        // Publish once without ever replacing a file supplied by the user.
        if (!close(fd) && ok && link(tmp.c_str(), path.c_str()) && errno != EEXIST)
            std::fprintf(stderr, "FEX_PROFILE save_failed\n");
        unlink(tmp.c_str());
    }
};
}
