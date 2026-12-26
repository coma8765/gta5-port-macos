#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace ps5::checkpoint {
// The clone is a private scratch file, never a source of decoded state.
// Every output byte comes from the serializer or compares equal to it.
class Output {
    static constexpr size_t block = 64 * 1024;
    std::array<uint8_t,block> pending, previous;
    size_t used{};
    off_t offset{};
    int fd = -1;
    bool cloned{};
    std::string directory, temp;

    bool seed_from(const char* seed, uint64_t limit) {
        const int source = open(seed,O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (source < 0) return false;
        struct stat st{};
        // macOS can attach its own provenance attribute to a new archive.
        char names[sizeof("com.apple.provenance")];
        const auto count = flistxattr(source,names,sizeof(names),0);
        const bool ok = !fstat(source,&st) && S_ISREG(st.st_mode) &&
            st.st_uid == geteuid() && (st.st_mode & 07777) == 0600 &&
            st.st_size > 0 && uint64_t(st.st_size) <= limit && !st.st_flags &&
            (count == 0 || (count == sizeof(names) &&
             !std::memcmp(names,"com.apple.provenance",sizeof(names)))) &&
            !fclonefileat(source,AT_FDCWD,temp.c_str(),CLONE_NOOWNERCOPY);
        close(source);
        return ok;
    }

    void flush() {
        if (!used) return;
        bool same = false;
        if (cloned) {
            const auto n = pread(fd,previous.data(),used,offset);
            if (n < 0) throw std::runtime_error("checkpoint_read_clone");
            same = size_t(n) == used && !std::memcmp(previous.data(),pending.data(),used);
        }
        if (!same && pwrite(fd,pending.data(),used,offset) != ssize_t(used))
            throw std::runtime_error("checkpoint_write");
        offset += used;
        used = 0;
    }

public:
    Output(const char* path, const char* seed, uint64_t limit)
        : directory(std::string(path)+".XXXXXX"), temp(directory+"/state") {
        if (seed && mkdtemp(directory.data())) {
            std::copy(directory.begin(),directory.end(),temp.begin());
            if (seed_from(seed,limit)) {
                fd = open(temp.c_str(),O_RDWR | O_NOFOLLOW | O_CLOEXEC);
                if (fd >= 0 && !fchmod(fd,0600)) {
                    cloned = true;
                    return;
                }
                if (fd >= 0) close(fd);
                unlink(temp.c_str());
            }
            rmdir(directory.c_str());
        }
        temp = std::string(path)+".XXXXXX";
        fd = mkstemp(temp.data());
        if (fd < 0) throw std::runtime_error("checkpoint_create");
    }
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;
    virtual ~Output() {
        close(fd);
        unlink(temp.c_str());
        if (cloned) rmdir(directory.c_str());
    }

    virtual void write(const void* data, size_t n) {
        auto p = static_cast<const uint8_t*>(data);
        while (n) {
            const auto count = std::min(block-used,n);
            std::memcpy(pending.data()+used,p,count);
            p += count;
            used += count;
            n -= count;
            if (used == block) flush();
        }
    }

    virtual bool publish(const char* path) {
        flush();
        if (ftruncate(fd,offset) || fsync(fd) || link(temp.c_str(),path))
            throw std::runtime_error("checkpoint_publish");
        return cloned;
    }
};
}
