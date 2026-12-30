#pragma once
#include "services/batch3_auth.hpp"
#include "ps5/cpu.hpp"
#include "services/scoped_web.hpp"
#include "services/batch9_ajm.hpp"
#include "services/batch7_acm.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e export identifiers. Guest layouts and status codes follow
// AnyPS5 7251c7a8 core/libs/SceTypes.hpp and the indicated PRX providers.
inline constexpr std::array<std::string_view, 6> media_acm_nids{
    "8fe55ktlNVo", // sceAcmBatchStartBuffers
    "RLN3gRlXJLE", // sceAcmBatchWait
    "ZIXln2K3XMk", // sceAcmContextCreate
    "jBgBjAj02R8", // sceAcmContextDestroy
    "u70oWo92SYQ", // sceAcm_ConvReverb_SharedInput
    "KovqaFbmtsM", // sceAcm_FFT
};
inline constexpr std::array<std::string_view, 14> media_ajm_nids{
    "NVDXiUesSbA", // sceAjmBatchCancel
    "WfAiBW8Wcek", // sceAjmBatchErrorDump
    "uJ3m8INuikg", // sceAjmBatchJobClearContext
    "39WxhR-ePew", // sceAjmBatchJobDecode
    "SJ3i0DXP8vg", // sceAjmBatchJobDecodeSplit
    "JkdNCocpu1M", // sceAjmBatchJobGetResampleInfo
    "ezM2OhNxzck", // sceAjmBatchJobInitialize
    "SkEwpiu3tZg", // sceAjmBatchJobSetGaplessDecode
    "5ldnD16rYZw", // sceAjmBatchJobSetResampleParametersEx
    "5tOfnaClcqM", // sceAjmBatchStart
    "-qLsfDAywIY", // sceAjmBatchWait
    "AxoDrINp4J8", // sceAjmInstanceCreate
    "RbLbuKv8zho", // sceAjmInstanceDestroy
    "AxhcqVv5AYU", // sceAjmStrError
};
inline constexpr std::array<std::string_view, 8> media_ngs_nids{
    "3pCNbVM11UA", // sceNgs2CalcWaveformBlock
    "hyVLT2VlOYk", // sceNgs2ParseWaveformData
    "U546k6orxQo", // sceNgs2RackCreateWithAllocator
    "lCqD7oycmIM", // sceNgs2RackDestroy
    "mPYgU4oYpuY", // sceNgs2SystemCreateWithAllocator
    "u-WrYDaJA3k", // sceNgs2SystemDestroy
    "AQkj7C0f3PY", // sceNgs2SystemResetOption
    "-TOuuAQ-buE", // sceNgs2VoiceGetState
};
inline constexpr std::array<std::string_view, 2> media_savedialog_nids{
    "yEiJ-qqr6Cg", // sceSaveDataDialogGetResult
    "YuH2FA7azqQ", // sceSaveDataDialogTerminate
};
inline constexpr std::array<std::string_view, 3> media_save_nids{
    "dyIhnXq-0SM", // sceSaveDataDirNameSearch
    "c88Yy54Mx0w", // sceSaveDataSaveIcon
    "85zul--eGXs", // sceSaveDataSetParam
};
inline constexpr std::array<std::string_view, 3> media_auth_nids{
    "N+mr7GjTvr8", // sceNpAuthCreateAsyncRequest
    "KI4dHLlTNl0", // sceNpAuthGetAuthorizationCodeV3
    "gjSyfzSsDcE", // sceNpAuthPollAsync
};
inline constexpr std::array<std::string_view, 8> media_web_nids{
    "egOOvrnF6mI", // sceNpWebApi2AddHttpRequestHeader
    "3EI-OSJ65Xc", // sceNpWebApi2CreateRequest
    "vvzWO-DvG1s", // sceNpWebApi2DeleteRequest
    "QafxeZM3WK4", // sceNpWebApi2PushEventDeletePushContext
    "TjAutbrkr60", // sceNpWebApi2SetRequestTimeout
    "hksbskNToEA", // sceNpWebApi2GetHttpResponseHeaderValue
    "HwP3aM+c85c", // sceNpWebApi2GetHttpResponseHeaderValueLength
    "Xweb+naPZ8Y", // sceNpWebApi2GetMemoryPoolStats
};
inline constexpr std::array<std::string_view, 2> media_trophy_nids{
    "4IzqhhUQ3nk", // sceNpTrophy2GetGameInfo
    "y3zHpdZO6ME", // sceNpTrophy2GetTrophyInfoArray
};
inline constexpr std::array<std::string_view, 1> media_intent_nids{
    "rPl0INNc-M8", // sceNpGameIntentGetPropertyValueString
};

// Muted, offline endpoints. No codec, host IO, guest callbacks or memory
// outside the checked guest interface. State and tokens belong to one session.
class ScopedMedia {
    friend struct Batch3;
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    std::array<uint32_t, 32> contexts{};
    std::array<uint32_t, 32> completed{};
    uint32_t next_context = 1;
    // Retain retired IDs so stale handles cannot alias new requests.
    std::array<uint8_t, 256> requests{};
    uint32_t next_request = 1;

    template<class T> static bool read(Memory& m, uint64_t a, T& v) {
        return a && a <= UINT64_MAX - (sizeof(v)-1) &&
               m.read(a, {reinterpret_cast<uint8_t*>(&v), sizeof(v)}) == cpu::CopyResult::ok;
    }
    template<class T> static bool write(Memory& m, uint64_t a, const T& v) {
        return a && a <= UINT64_MAX - (sizeof(v)-1) &&
               m.write(a, {reinterpret_cast<const uint8_t*>(&v), sizeof(v)}) == cpu::CopyResult::ok;
    }
    static bool string(Memory& m, uint64_t p, std::string* out = nullptr) {
        for (size_t i=0; i<4096 && p<=UINT64_MAX-i; ++i) {
            uint8_t b{};
            if (!read(m,p+i,b)) return false;
            if (!b) return true;
            if (out) out->push_back(char(b));
        }
        return false;
    }

    // libSceAcm/Export.cpp:996-1068. Synchronous batches, scoped to the owning context.
    uint32_t acm(size_t i, Memory& m, const Regs& r) {
        constexpr uint32_t pointer = 0x81940006, context = 0x81940002;
        if (i == 2) {
            auto slot = std::ranges::find(contexts, 0u);
            if (slot == contexts.end() || !next_context) throw std::runtime_error("acm_context_limit");
            if (!write(m, r.rdi, next_context)) return pointer;
            *slot = next_context++;
            return 0;
        }
        if (i == 4) return acm7::reverb(m,r);
        if (i == 5) return acm7::encode(m,r);
        if (i == 0 && (!r.rdx || r.rcx || !r.r8)) return pointer;
        auto slot = std::ranges::find(contexts, uint32_t(r.rdi));
        if (!uint32_t(r.rdi) || slot == contexts.end()) return context;
        auto& last = completed[slot - contexts.begin()];
        if (i == 3) { *slot = last = 0; return 0; }
        if (i == 1) {
            if (!uint32_t(r.rsi) || uint32_t(r.rsi) > last) throw std::runtime_error("acm_wait_without_batch");
            return 0;
        }
        return acm7::start(m,r,last);
    }

    // libSceAjm.native/src/Ajm.cpp:2399-2708. Never claim a decoder
    // instance was allocated or that PCM is available.
    static uint64_t ajm(size_t i, Memory& m, const Regs& r, bool context) {
        constexpr uint32_t invalid = 0x80930005, bad_context = 0x80930002;
        if (i == 13) return 0; // muted StrError, no host pointer
        if (i == 1) return !r.rsi || write(m,r.rsi,std::array<uint8_t,32>{}) ? 0 : invalid;
        if (i >= 2 && i <= 8) {
            std::array<uint64_t,3> info{};
            if (!read(m,r.rdi,info) || !info[0] || info[1]>info[2]) return invalid;
            if (i==2) return ajm9::append(ajm9::Job::clear,m,r,info);
            if (i==3) return ajm9::append(ajm9::Job::decode,m,r,info);
            if (i==4) return ajm9::append(ajm9::Job::split,m,r,info);
            if (i==6) return ajm9::append(ajm9::Job::initialize,m,r,info);
            return 0x80930012; // unsupported job kind
        }
        if (i == 11) {
            if (!r.rcx) return invalid;
            if ((r.rdx & 0x380) >= 0x180 || (r.rdx & 0x2400)==0x2000 ||
                (r.rdx & 0xf0000000ffffc000ULL)) return 0x8093000c;
        }
        if (!context) return bad_context;
        if (i == 11) return 0x80930007;
        if (i == 12) return 0x80930003;
        if (i == 9) {
            std::array<uint64_t,3> info{};
            if (!r.r8 || !read(m,r.rsi,info) || !info[0] || !info[1] || info[1]>info[2]) return invalid;
            // Ajm.native/include/Api.hpp priority bounds.
            if (int32_t(r.rdx)<20 || int32_t(r.rdx)>100) return 0x8093000e;
            if (info[0]>UINT64_MAX-info[1]) return invalid;
            return 0x80930007;
        }
        return 0x80930004;
    }

    // libSceNgs2.native/src/{System,Rack,Voice,Atrac9}.cpp.
    static uint32_t ngs(size_t i, Memory& m, const Regs& r) {
        constexpr uint32_t output = 0x804a8010, allocator = 0x804a8023;
        switch (i) {
        case 0: {
            std::array<uint32_t,6> fmt{};
            std::array<uint32_t,10> block{};
            uint32_t result = 0;
            if (!read(m,r.rdi,fmt)) result = 0x804a8431;
            else if (fmt[0] >= 0x10 && fmt[0] <= 0x1b) {
                constexpr uint32_t bytes[]{1,1,2,2,3,3,4,4,4,4,8,8};
                const auto stride = fmt[1] * bytes[fmt[0]-0x10];
                block[0] = uint32_t(r.rsi) * stride;
                block[2] = uint32_t(r.rdx) * stride;
                block[6] = uint32_t(r.rdx);
            } else result = 0x804a8432;
            return write(m,r.rcx,block) ? result : output;
        }
        case 1:
            return write(m,r.rdx,std::array<uint8_t,232>{}) ? 0x804a8430 : output;
        case 2: case 4: {
            std::array<uint64_t,3> callbacks{};
            if (!read(m,i==2 ? r.rcx : r.rsi,callbacks) || !callbacks[0]) return allocator;
            if (!(i==2 ? r.r8 : r.rdx)) return output;
            return i==2 ? 0x804a8201 : allocator;
        }
        case 3: case 5:
            if (r.rsi && !write(m,r.rsi,std::array<uint8_t,64>{})) return output;
            return i==3 ? 0x804a8202 : 0x804a8201;
        case 6: {
            std::array<uint32_t,36> option{};
            option[0]=144;
            option[27]=512;
            option[28]=256;
            option[29]=48000;
            option[30]=8;
            return write(m,r.rdi,option) ? 0 : output;
        }
        default: return 0x804a8203;
        }
    }

    // libSceNpAuth/Export.cpp:72,110,155. Exactly one running poll.
    uint32_t auth(size_t i, Memory& m, const Regs& r) {
        constexpr uint32_t invalid = 0x80550301;
        if (i == 0) {
            if (next_request > requests.size()) throw std::runtime_error("np_auth_request_limit");
            return next_request++;
        }
        if (!r.rsi || (i == 1 && !r.rdx)) return invalid;
        const uint32_t id = r.rdi;
        if (!id || id >= next_request || id > requests.size()) return 0x80550306;
        auto& state = requests[id-1];
        if (state == 3) return 0x80550306; // retired by final module unload
        if (state >= 4) return batch3_auth_state(state, i, m, r);
        if (i == 1) {
            if (state) return invalid;
            state = 1;
            return 0;
        }
        if (!state) return 0x80550307;
        if (state == 1) { state=2; return 1; }
        if (!write(m,r.rsi,0x80550006u)) return invalid;
        state = 6;
        return 0;
    }

    // AnyPS5 7251c7a8 libSceNpWebApi2/Export.cpp:193-290,320-419.
    // Only local request metadata is retained. No transport or push delivery.
    static uint32_t web(size_t i, Memory& m, const Regs& r, ScopedWeb* session) {
        constexpr uint32_t invalid = 0x80553402, invalid_context = 0x80553404;
        if (i == 3) return 0; // Reference push deletion is idempotent.
        // No response exists, even if request headers have already been
        // supplied. Both queries return unavailable without touching outputs.
        if (i == 5 || i == 6) return 0x80553406;
        ScopedWeb::Header header;
        if (!i && (!string(m, r.rsi, &header.name) || !string(m, r.rdx, &header.value))) return invalid;
        if (i == 1) {
            if (!r.rsi || !r.rdx || !r.rcx) return invalid;
            if (r.r8) {
                uint64_t first{}, second{};
                if (!read(m,r.r8,first)) return invalid;
                if (first) {
                    if (r.r8 > UINT64_MAX-8 || !read(m,r.r8+8,second)) return invalid;
                    if (!second) return 0x80553408;
                }
            }
            if (!r.r9) return invalid;
        }
        const uint32_t user = i == 1 ? uint32_t(r.rdi) : uint32_t(r.rdi >> 32);
        if (!session) return invalid_context;
        auto lib = session->libraries.find(i == 7 ? uint32_t(r.rdi) : user >> 16);
        if (lib == session->libraries.end()) return invalid_context;
        if (i == 7) {
            // A null destination only probes the library ID. No pool bytes
            // are allocated by the offline implementation.
            const std::array<uint64_t, 4> stats{lib->second.pool_size};
            return !r.rsi || write(m, r.rsi, stats) ? 0 : invalid;
        }
        auto owner = lib->second.users.find(user);
        if (owner == lib->second.users.end()) return 0x80553405;
        auto& state = owner->second;
        if (i == 1) {
            if (state.requests.size() >= 32) throw std::runtime_error("webapi_request_limit");
            uint64_t id;
            do {
                id = (uint64_t(user) << 32) | state.next_request;
                state.next_request = state.next_request == INT32_MAX ? 1 : state.next_request + 1;
            } while (state.requests.contains(id));
            // Failed copy-out consumes a slot but never creates a live request.
            auto inserted = state.requests.try_emplace(id).first;
            if (write(m, r.r9, id)) return 0;
            state.requests.erase(inserted);
            return invalid;
        }
        auto request = state.requests.find(r.rdi);
        if (request == state.requests.end()) return 0x80553406;
        if (i == 2) state.requests.erase(request);
        else if (i == 4) request->second.timeout = uint32_t(r.rsi);
        else {
            auto& headers = request->second.headers;
            size_t bytes = header.name.size() + header.value.size();
            for (const auto& h : headers) bytes += h.name.size() + h.value.size();
            if (headers.size() >= 32 || bytes > 8192) throw std::runtime_error("webapi_header_limit");
            headers.push_back(std::move(header));
        }
        return 0;
    }

    // libSceSaveData.native/Export.cpp. The store has no mounts and no
    // directories. Preserve pointer, capacity and reserved fields on search.
    static uint32_t save(size_t i, Memory& m, const Regs& r, bool ready) {
        constexpr uint32_t invalid = 0x809f0000;
        if (!ready) return 0x809f0001;
        if (i == 0) {
            std::array<uint64_t,8> cond{};
            std::array<uint32_t,14> result{};
            std::array<uint8_t,32> name{};
            std::array<uint8_t,12> title{};
            if (!read(m,r.rdi,cond) || !read(m,r.rsi,result)) return invalid;
            const auto key = uint32_t(cond[3]);
            if ((key > 3 && key != 5) || (cond[3]>>32)>1) return invalid;
            if (cond[1] && !read(m,cond[1],title)) return invalid;
            if (cond[2] && (!read(m,cond[2],name) || !std::memchr(name.data(),0,name.size()))) return invalid;
            result[0] = result[5] = 0;
            return write(m,r.rsi,result) ? 0 : invalid;
        }
        std::array<uint8_t,16> point{};
        if (!read(m,r.rdi,point) || !std::memchr(point.data(),0,point.size())) return invalid;
        std::array<uint64_t,7> icon{};
        if (i == 1 ? !read(m,r.rsi,icon) || !icon[0] : !r.rdx) return invalid;
        return 0x809f0004;
    }

    // libSceNpTrophy2/src/{GameInfo,TrophyInfo}.cpp. No package, so
    // expose one placeholder bronze record and zero unlocks. Restore
    // earlier outputs on a late fault. Argument seven follows the return PC.
    static uint32_t trophy(bool array, Memory& m, const Regs& r) {
        const uint64_t a = array ? r.r8 : r.rdx, b = array ? r.r9 : r.rcx;
        uint64_t count{};
        if (array) {
            if (!r.rsp || r.rsp>UINT64_MAX-8 || !read(m,r.rsp+8,count) || !count)
                throw std::runtime_error("invalid_trophy_count");
            if (uint32_t(r.rdx) || !uint32_t(r.rcx)) {
                if (!write(m,count,0u)) throw std::runtime_error("invalid_trophy_memory");
                return 0;
            }
        } else if (!a && !b) throw std::runtime_error("invalid_trophy_output");
        auto emit = [&](auto details, auto data) {
            auto old_a = details;
            auto old_b = data;
            if ((a && !read(m,a,old_a)) || (b && !read(m,b,old_b)) || (a && !write(m,a,details)))
                throw std::runtime_error("invalid_trophy_memory");
            const bool copied = !b || write(m,b,data);
            if (!copied || (array && !write(m,count,1u))) {
                if (copied && b && !write(m,b,old_b)) throw std::runtime_error("trophy_restore_failed");
                if (a && !write(m,a,old_a)) throw std::runtime_error("trophy_restore_failed");
                throw std::runtime_error("invalid_trophy_memory");
            }
        };
        if (array) {
            std::array<uint8_t,1312> details{};
            details[4]=4;
            std::memcpy(details.data()+32,"Trophy",6);
            std::memcpy(details.data()+160,"Trophy",6);
            emit(details,std::array<uint8_t,32>{});
        } else {
            std::array<uint8_t,152> details{};
            details[0]=details[4]=details[20]=1;
            std::memcpy(details.data()+24,"Game",4);
            emit(details,std::array<uint8_t,24>{});
        }
        return 0;
    }
public:
    template<class A> void checkpoint(A& ar) { ar(contexts,next_context,requests,next_request,completed); }
    void reset(uint32_t module) {
        if (module == 0x10b) { contexts.fill(0); completed.fill(0); }
        if (module == 0x9d) {
            // Retire issued IDs only. Never let stale requests alias a later load.
            for (size_t i=0; i<requests.size() && i+1<next_request; ++i) requests[i]=3;
        }
    }
    uint64_t dispatch(std::string_view nid, Memory& m, const Regs& r,
                      bool intent_ready=false, bool ajm_ready=false, bool save_ready=false, ScopedWeb* session=nullptr) {
        static_assert(std::endian::native == std::endian::little);
        const auto index = [&](const auto& ids) { return size_t(std::ranges::find(ids,nid)-ids.begin()); };
        if (auto i=index(media_acm_nids); i<media_acm_nids.size()) return acm(i,m,r);
        if (auto i=index(media_ajm_nids); i<media_ajm_nids.size()) return ajm(i,m,r,ajm_ready);
        if (auto i=index(media_ngs_nids); i<media_ngs_nids.size()) return ngs(i,m,r);
        if (auto i=index(media_auth_nids); i<media_auth_nids.size()) return auth(i,m,r);
        if (auto i=index(media_web_nids); i<media_web_nids.size()) return web(i,m,r,session);
        if (auto i=index(media_save_nids); i<media_save_nids.size()) return save(i,m,r,save_ready);
        if (auto i=index(media_trophy_nids); i<media_trophy_nids.size()) return trophy(i!=0,m,r);
        // ExtraSave::call never opens the dialog in scoped sessions.
        if (nid == media_savedialog_nids[0]) return 0x80b80005;
        if (nid == media_savedialog_nids[1]) return 0x80b80003;
        if (nid == media_intent_nids[0]) {
            if (!intent_ready) return 0x80553802;
            uint8_t ch{};
            if (!r.rdi || !r.rcx || !read(m,r.rsi,ch) || !ch || !write(m,r.rdx,uint8_t{})) return 0x80553804;
            return 0x80553807;
        }
        throw std::runtime_error("unsupported_scoped_media");
    }
};
}
