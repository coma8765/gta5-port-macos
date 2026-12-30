#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::services::batch5_detail {
using Memory = cpu::GuestMemory;
using Regs = cpu::Registers;
using Bytes = std::vector<uint8_t>;
inline bool valid(uint64_t p, size_t n) { return p && n && p <= UINT64_MAX-(n-1); }
template<class T> bool read(Memory& m, uint64_t p, T& v) {
    return valid(p,sizeof(v)) && m.read(p,{reinterpret_cast<uint8_t*>(&v),sizeof(v)}) == cpu::CopyResult::ok;
}
template<class T> bool write(Memory& m, uint64_t p, const T& v) {
    return valid(p,sizeof(v)) && m.write(p,{reinterpret_cast<const uint8_t*>(&v),sizeof(v)}) == cpu::CopyResult::ok;
}

// Stage at most three disjoint outputs. A protected later output must not
// leave a partial transfer in an earlier one. The guest is paused throughout.
class Outputs {
    struct Part { uint64_t at{}; std::span<const uint8_t> data; Bytes old; };
    std::array<Part,3> parts{};
    size_t count{};
    Memory& memory;
public:
    explicit Outputs(Memory& m) : memory(m) {}
    bool add(uint64_t p, std::span<const uint8_t> data) {
        if (!valid(p,data.size()) || count == parts.size()) return false;
        for (size_t i=0;i<count;++i) {
            auto& a=parts[i];
            if (a.at <= p ? p-a.at < a.data.size() : a.at-p < data.size()) return false;
        }
        auto& part=parts[count++];
        part.at=p;
        part.data=data;
        part.old.resize(data.size());
        return memory.read(p,part.old)==cpu::CopyResult::ok;
    }
    bool commit() {
        for (size_t i=0;i<count;++i) {
            if (memory.write(parts[i].at,parts[i].data)==cpu::CopyResult::ok) continue;
            while (i) {
                auto& old=parts[--i];
                if (memory.write(old.at,old.old)!=cpu::CopyResult::ok)
                    throw std::runtime_error("batch5_guest_restore_failed");
            }
            return false;
        }
        return true;
    }
};

// AnyPS5 7251c7a8 SceTypes.hpp and libSceSaveData.native/Export.cpp.
// In-memory SaveDataMemory2 only. No file access, migration or journal.
class SaveMemory {
    static constexpr uint32_t invalid=0x809f0000, uninitialized=0x809f0001,
        exhausted=0x809f0002, missing=0x809f0008, not_ready=0x809f0012;
    static constexpr size_t slot_limit=32u<<20, total_limit=64u<<20;
    using Param=std::array<uint8_t,1328>;
    using Request=std::array<uint64_t,8>;
    struct Slot { Bytes bytes; Param param{}; bool has_param{}; };
    std::map<uint64_t,Slot> slots;
    static uint64_t key(uint32_t user,uint32_t slot) { return uint64_t(user)<<32 | slot; }

    uint32_t setup(Memory& m, const Request& q, uint64_t out) {
        const uint64_t id=key(q[0]>>32,q[5]), size=q[1];
        if (!size || size>slot_limit) return invalid;
        if (q[4]) throw std::runtime_error("unsupported_save_initial_icon");
        const bool init=(q[0]&1) && q[3];
        Param param{};
        if (init && !read(m,q[3],param)) return invalid;
        const auto found=slots.find(id);
        const bool fresh=found==slots.end();
        const size_t old=fresh ? 0 : found->second.bytes.size();
        if (fresh && slots.size()>=64) return exhausted;
        Bytes expanded;
        if (size>old) {
            size_t remaining=total_limit;
            for (const auto& [_,s] : slots) remaining-=s.bytes.size();
            if (size-old>remaining) return exhausted;
            expanded.resize(size);
            if (!fresh) std::ranges::copy(found->second.bytes,expanded.begin());
        }
        auto& slot=slots[id];
        if (out && !write(m,out,std::array<uint64_t,3>{old,0,0})) {
            if (fresh) slots.erase(id);
            return invalid;
        }
        if (size>old) slot.bytes.swap(expanded);
        if (init && (!slot.has_param || size>old)) {
            slot.param=param;
            slot.has_param=true;
        }
        return 0;
    }

    static uint32_t get(Memory& m,const Request& q,const Slot& slot) {
        Outputs outputs(m);
        Request data{};
        if (q[1]) {
            if (!read(m,q[1],data)) return invalid;
            const auto p=data[0], n=data[1], off=data[2];
            if (n && (off>slot.bytes.size() || n>slot.bytes.size()-off ||
                      !outputs.add(p,std::span(slot.bytes).subspan(off,n)))) return invalid;
        }
        if (q[2] && !outputs.add(q[2],slot.param)) return invalid;
        std::array<uint8_t,56> icon{};
        if (q[3]) {
            if (!read(m,q[3],icon)) return invalid;
            std::fill_n(icon.begin()+16,8,0);
            if (!outputs.add(q[3],icon)) return invalid;
        }
        return outputs.commit() ? 0 : invalid;
    }

    static uint32_t set(Memory& m,const Request& q,Slot& slot) {
        if (q[3]) throw std::runtime_error("unsupported_save_icon_write");
        Param param{};
        if (q[2] && !read(m,q[2],param)) return invalid;
        const auto count=q[1] ? std::max(1u,uint32_t(q[4])) : 0u;
        if (count>65536) throw std::runtime_error("save_descriptor_limit");
        if (count && !valid(q[1],sizeof(Request)*count)) return invalid;
        struct Change { size_t offset; Bytes bytes; };
        std::vector<Change> changes;
        size_t remaining=slot.bytes.size();
        for (uint32_t i=0;i<count;++i) {
            Request data{};
            if (!read(m,q[1]+sizeof(Request)*i,data)) return invalid;
            const auto p=data[0], n=data[1], off=data[2];
            if (!n) continue;
            if (!valid(p,n) || off>slot.bytes.size() || n>slot.bytes.size()-off || n>remaining)
                return invalid;
            remaining-=n;
            changes.push_back({off,Bytes(n)});
            if (m.read(p,changes.back().bytes)!=cpu::CopyResult::ok) return invalid;
        }
        for (auto& change : changes)
            std::memcpy(slot.bytes.data()+change.offset,change.bytes.data(),change.bytes.size());
        if (q[2]) { slot.param=param; slot.has_param=true; }
        return 0;
    }

public:
    template<class A> void checkpoint(A& ar) {
        ar(slots);
        if (slots.size()>64) throw std::runtime_error("invalid_save_slot_count");
        size_t remaining=total_limit;
        for (const auto& [_,s] : slots) {
            if (s.bytes.empty() || s.bytes.size()>slot_limit || s.bytes.size()>remaining)
                throw std::runtime_error("invalid_save_size");
            remaining-=s.bytes.size();
        }
    }
    uint32_t dispatch(unsigned op,Memory& m,const Regs& r,bool ready) {
        Request q{};
        if (op==222) return r.rsi ? missing : invalid;
        if (!r.rdi) return invalid;
        if (op==229) {
            // Sync takes only (user, slot). Set writes through to this
            // session's store, so there is no pending journal to flush.
            std::array<uint32_t,2> sync{};
            if (!read(m,r.rdi,sync)) return invalid;
            if (!ready) return uninitialized;
            return slots.contains(key(sync[0],sync[1])) ? 0 : not_ready;
        }
        if (op==221) {
            std::array<char,32> name{};
            if (!read(m,r.rdi,q) || !read(m,q[1],name) || !std::memchr(name.data(),0,name.size())) return invalid;
            const std::string_view path(name.data());
            if (path.empty() || path=="." || path==".." || path.find_first_of("/\\:")!=path.npos) return invalid;
            return missing;
        }
        if (op==228 && !read(m,r.rdi,q)) return invalid;
        if (!ready) return uninitialized;
        if (op==223) return write(m,r.rdi,0.0f) ? 0 : invalid;
        if (op!=228 && !read(m,r.rdi,q)) return invalid;
        if (op==226) return setup(m,q,r.rsi);
        const auto found=slots.find(key(q[0],op==227 ? q[4] : q[4]>>32));
        if (found==slots.end()) return not_ready;
        return op==227 ? get(m,q,found->second) : set(m,q,found->second);
    }
};
}
