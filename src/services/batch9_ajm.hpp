#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <vector>

namespace ps5::services::ajm9 {
// AnyPS5 7251c7a8 libSceAjm.native/src/Ajm.cpp, PackedJob and AppendLoaded.
// These private records describe a job only. Recording never dereferences
// codec input/output pointers or publishes a decoder completion.
struct Record {
    uint8_t kind, inputs, outputs, parameters;
    uint32_t instance;
    uint64_t flags, sideband;
    uint32_t sideband_bytes, bytes;
};
static_assert(sizeof(Record)==32 && std::endian::native==std::endian::little);
enum class Job { clear, initialize, decode, split, codec_info };
inline uint32_t append(Job kind, cpu::GuestMemory& m, const cpu::Registers& r,
                       const std::array<uint64_t,3>& info) {
    constexpr uint32_t invalid=0x80930005, full=0x80930007;
    const auto [base,offset,capacity]=info;
    if (kind==Job::codec_info && r.rcx>UINT32_MAX) return invalid;
    if (offset>capacity) return full;
    if (base>UINT64_MAX-offset) return invalid;
    const auto dst=base+offset;
    auto copy_in=[&](uint64_t p,std::span<uint8_t> to) {
        return to.empty() || (p && p<=UINT64_MAX-(to.size()-1) &&
                             m.read(p,to)==cpu::CopyResult::ok);
    };
    Record header{};
    header.instance=uint32_t(r.rsi);
    header.sideband_bytes=8;
    if (kind==Job::clear) {
        header.kind=2;
        header.sideband=r.rdx;
    } else if (kind==Job::initialize) {
        header.kind=1;
        header.sideband=r.r8;
        header.parameters=uint8_t(std::min<uint64_t>(16,r.rcx));
    } else if (kind==Job::codec_info) {
        // Ajm.cpp:2617. RUN_GET_CODEC_INFO has no input or PCM buffers.
        header.kind=4;
        header.flags=1ull<<11;
        header.sideband=r.rdx;
        header.sideband_bytes=uint32_t(r.rcx);
    } else {
        if (kind==Job::split && (r.rcx>255 || r.r9>255)) return invalid;
        std::array<uint8_t,8> result;
        if (!r.rsp || r.rsp>UINT64_MAX-15 || !copy_in(r.rsp+8,result)) return invalid;
        header.kind=4;
        header.flags=1ull<<47;
        header.sideband=std::bit_cast<uint64_t>(result);
        header.sideband_bytes=24;
        header.inputs=kind==Job::split ? uint8_t(r.rcx) : 1;
        header.outputs=kind==Job::split ? uint8_t(r.r9) : 1;
    }
    header.bytes=sizeof(Record)+16*(header.inputs+header.outputs)+((header.parameters+7u)&~7u);
    if (header.bytes>capacity-offset) return full;
    if (dst>UINT64_MAX-(header.bytes-1) ||
        (dst<=r.rdi ? r.rdi-dst<header.bytes : dst-r.rdi<sizeof(info))) return invalid;
    // AppendLoaded requires write access to the entire batch descriptor,
    // even when only its offset will change.
    if (m.write(r.rdi,std::bit_cast<std::array<uint8_t,sizeof(info)>>(info))!=cpu::CopyResult::ok)
        return invalid;
    // At most 510 descriptors of 16 bytes each. Copy guest lists before
    // publication, even if the caller stored them inside the output span.
    std::vector<uint8_t> record(header.bytes);
    std::memcpy(record.data(),&header,sizeof(header));
    auto payload=std::span(record).subspan(sizeof(header));
    if (kind==Job::initialize && r.rdx) {
        if (!copy_in(r.rdx,payload.first(header.parameters))) return invalid;
    } else if (kind==Job::decode) {
        const std::array<uint64_t,4> io{r.rdx,r.rcx,r.r8,r.r9};
        std::memcpy(payload.data(),io.data(),sizeof(io));
    } else if (kind==Job::split) {
        const auto n=16u*header.inputs;
        if (!copy_in(r.rdx,payload.first(n)) || !copy_in(r.r8,payload.subspan(n))) return invalid;
    }
    std::vector<uint8_t> prior(header.bytes);
    if (!copy_in(dst,prior) || m.write(dst,record)!=cpu::CopyResult::ok) return invalid;
    const auto next=std::bit_cast<std::array<uint8_t,8>>(offset+header.bytes);
    if (m.write(r.rdi+8,next)!=cpu::CopyResult::ok) {
        if (m.write(dst,prior)!=cpu::CopyResult::ok) throw std::runtime_error("ajm_record_rollback_failed");
        return invalid;
    }
    return 0;
}
}
