#pragma once

#include "services/scoped_json.hpp"
#include "services/scoped_posix.hpp"
#include <cstring>

namespace ps5::services {
// AnyPS5 7251c7a8 libSceJson2/Export.cpp, InitializeResources,
// CreateDefault, ReleaseRecoveryState and ReleaseKernelResources. The
// 24-byte InitParameter layout is independent of the SDK's container ABI.
struct ScopedJsonResources {
    enum Slot : unsigned { context, string, text, array, list, sentinel, object, tree, root,
                           fallback, mutex, recovery, count };
    static constexpr unsigned releases[]{fallback, recovery, mutex, text, string,
                                         sentinel, list, array, root, tree, object, context};
    static constexpr uint32_t oom = 0x80848102;
    std::array<uint64_t,3> params{};
    std::array<uint64_t,count> blocks{};
    uint64_t self{};
    bool modern{};

    template<class A> void checkpoint(A& ar) { ar(params, blocks, self, modern); }

    size_t size(unsigned i) const {
        constexpr size_t bytes[]{24,8,24,8,24,48,8,24,104,32,8,8};
        return modern && (i == list || i == tree) ? 32 : bytes[i];
    }
    unsigned release_slot(unsigned index) const {
        // Legacy handlers have an explicit free(nullptr) before fallback.
        // In the modern ABI that slot is the standalone recovery mutex.
        if (!modern && index < 2) return releases[1-index];
        return releases[index];
    }
    bool skip_release(unsigned index) const {
        // Destroy skips absent inner objects. ResetDefaults still releases
        // each outer handle, including a missing handle.
        const auto slot = release_slot(index);
        return !blocks[slot] && (slot == text || slot == sentinel || slot == list ||
                                 slot == root || slot == tree);
    }
    bool required_ready() const {
        return blocks[string] && blocks[array] && blocks[object] && blocks[fallback] && blocks[mutex];
    }
    bool wanted(unsigned i) const {
        switch (i) {
        case text: return blocks[string];
        case list: return blocks[array];
        case sentinel: return blocks[list];
        case tree: return blocks[object];
        case root: return blocks[tree];
        case recovery: return modern && required_ready();
        default: return true;
        }
    }
    static bool overlaps(uint64_t a, size_t n, uint64_t b, size_t m) {
        return a >= b ? a-b < m : b-a < n;
    }
    static void put(cpu::GuestMemory& m, uint64_t address, auto value) {
        if (m.write(address,std::bit_cast<std::array<uint8_t,sizeof(value)>>(value)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_json_memory");
    }
    void allocated(cpu::GuestMemory& m, ScopedPosix& posix, unsigned i, uint64_t p,
                   uint64_t empty, uint64_t parameter, uint64_t sp) {
        const auto n = size(i);
        if (!p || p % 8 || p > UINT64_MAX - n || overlaps(p,n,self,1) ||
            overlaps(p,n,parameter,24) || overlaps(p,n,params[0],8) || overlaps(p,n,sp-48,56))
            throw std::runtime_error("invalid_json_allocation");
        for (unsigned j=0; j<i; ++j)
            if (blocks[j] && overlaps(p,n,blocks[j],size(j))) throw std::runtime_error("invalid_json_allocation");
        // Preserve uninitialized fields, including reserved words in Text
        // and the payload of a null Value.
        std::array<uint8_t,104> bytes;
        auto data = std::span(bytes).first(n);
        if (m.read(p,data) != cpu::CopyResult::ok) throw std::runtime_error("invalid_json_allocation");
        auto field = [&](size_t off, auto value) { std::memcpy(data.data()+off,&value,sizeof(value)); };
        switch (i) {
        case context: std::memcpy(bytes.data(),params.data(),n); break;
        case text: field(0,empty); field(8,uint64_t{}); break;
        case list: case tree:
            field(8,uint64_t{});
            if (modern) field(24,uint64_t{});
            break;
        case sentinel: field(0,p); field(8,p); break;
        case root: field(0,p); field(8,p); field(16,p); bytes[96]=0; bytes[97]=1; break;
        case fallback: field(0,uint64_t{}); field(8,uint64_t{}); field(28,uint32_t{}); break;
        default: field(0,uint64_t{}); break;
        }
        if (m.write(p,data) != cpu::CopyResult::ok) throw std::runtime_error("invalid_json_allocation");
        blocks[i]=p;
        if (i==text || i==list || i==sentinel || i==tree || i==root) put(m,blocks[i-1],p);
        if ((i == mutex || i == recovery) && posix.create_recursive_mutex(m,p))
            throw std::runtime_error("json_mutex_init_failed");
    }
    void before_free(cpu::GuestMemory& m, ScopedPosix& posix, unsigned i) {
        const auto p = blocks[i];
        if (!p) return;
        if ((i == mutex || i == recovery) && posix.dispatch(scoped_posix::mutex_destroy,m,{.rdi=p}))
            throw std::runtime_error("json_mutex_destroy_failed");
        if (i == text || i == list || i == tree)
            put(m,p,std::array<uint64_t,2>{UINT32_MAX,UINT64_MAX});
    }
};
} // namespace ps5::services
