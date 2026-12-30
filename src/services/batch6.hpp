#pragma once
#include "ps5/cpu.hpp"
#include "services/scoped_np_manager.hpp"
#include "services/scoped_offline.hpp"
#include "services/scoped_user.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// NIDs: ps5rs 6122a08e by_library. ABI references: AnyPS5 7251c7a8
// core/libs/{SceTypes.hpp,prx/<library>/Export.cpp} unless noted below.
// Serialized guest session. No device, network or account backend.
inline constexpr std::array<std::string_view,11> scoped_entitlement_nids{
    "lPDO62PpJIA", // sceNpEntitlementAccessGetSkuFlag
    "5LiMEPuW0DQ", // sceNpEntitlementAccessGetEntitlementKey
    "jautSRs4OdQ", // sceNpEntitlementAccessRequestUnifiedEntitlementInfo
    "M4XlLFnzQaQ", // sceNpEntitlementAccessPollUnifiedEntitlementInfo
    "uCZf2L27th8", // sceNpEntitlementAccessRequestUnifiedEntitlementInfoList
    "nAEqawEZG5s", // sceNpEntitlementAccessPollUnifiedEntitlementInfoList
    "M8icY9OwkKs", // sceNpEntitlementAccessRequestServiceEntitlementInfo
    "ShGBFuoSSsQ", // sceNpEntitlementAccessPollServiceEntitlementInfo
    "brbRxzr7qyI", // sceNpEntitlementAccessRequestServiceEntitlementInfoList
    "aFv8qms6XTM", // sceNpEntitlementAccessPollServiceEntitlementInfoList
    "Aqae0TjLvQU", // sceNpEntitlementAccessRequestConsumeServiceEntitlement
};
inline constexpr std::array<std::string_view,4> scoped_bandwidth_nids{
    "hqzi1IHdQQQ", // sceNpBandwidthTestInitStartDownload
    "mA0zsbqm+kA", // sceNpBandwidthTestInitStartUpload
    "BYIZGKm6bO4", // sceNpBandwidthTestGetStatus
    "pLr1fEQS1z8", // sceNpBandwidthTestShutdown
};

struct Batch6 {
    using Id = std::string_view;
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    static constexpr uint32_t invalid=0x80550003, signed_out=0x80550006;
    static constexpr uint32_t ent_parameter=0x80558003;
    bool ent_ready{}, shareplay_ready{};
    uint64_t premium_callback{}, share_callback{}, share_userdata{};

    template<class A> void checkpoint(A& ar) {
        ar(ent_ready,shareplay_ready,premium_callback,share_callback,share_userdata);
    }

    enum class Call {
        voice_delete, voice_start, bidi, close_font, addons, trials, addon, bitrate,
        share_register, share_remove, screenshot, ent_init, country, state, create,
        age, poll, premium_register, premium_remove, play_init, play_term,
        reachability, abort_request, transaction, sku, key, np_signed_out,
        abort_consume, delete_consume, bandwidth_status, bandwidth_shutdown,
        state_remove, tts, unknown
    };
    struct Binding { Id module,library,nid; Call call; };
    static constexpr auto entitlement=[](Id nid,Call op) {
        return Binding{"libSceNpEntitlementAccess.prx","libSceNpEntitlementAccess",nid,op};
    };
    static constexpr auto bandwidth=[](Id nid,Call op) {
        return Binding{"libSceNpUtility.prx","libSceNpUtility",nid,op};
    };
    static constexpr Binding bindings[] = {
        {"libSceVoice.prx","libSceVoice","b7kJI+nx2hg",Call::voice_delete},
        {"libSceVoice.prx","libSceVoice","54phPH2LZls",Call::voice_start},
        {"libSceFont-module.prx","libSceFont","6DFUkCwQLa8",Call::bidi},
        {"libSceFont-module.prx","libSceFont","vzHs3C8lWJk",Call::close_font},
        entitlement("TFyU+KFBv54",Call::addons),
        entitlement("y7JD1gfwyfA",Call::trials),
        entitlement("xddD23+8TfQ",Call::addon),
        {"libSceVoice.prx","libSceVoice","cJLufzou6bc",Call::bitrate},
        {"libSceShare.prx","libSceShare","Sygnk9dr5WQ",Call::share_register},
        {"libSceShare.prx","libSceShare","KnsfHKmZqFA",Call::share_remove},
        {"libSceShare.prx","libSceShare","ErH6tKS7fzE",Call::screenshot},
        entitlement("jO8DM8oyego",Call::ent_init),
        {"libSceNpManager.prx","libSceNpManager","JT+t00a3TxA",Call::country},
        {"libSceNpManager.prx","libSceNpManager","eQH7nWPcAgc",Call::state},
        {"libSceNpManager.prx","libSceNpManager","eiqMCt9UshI",Call::create},
        {"libSceNpManager.prx","libSceNpManager","+4DegjBqV1g",Call::age},
        {"libSceNpManager.prx","libSceNpManager","uqcPJLWL08M",Call::poll},
        {"libSceNpManager.prx","libSceNpManager","+yqjab2fUJA",Call::premium_register},
        {"libSceNpManager.prx","libSceNpManager","-Rjp3-YViXc",Call::premium_remove},
        {"libSceSharePlay.prx","libSceSharePlay","isruqthpYcw",Call::play_init},
        {"libSceSharePlay.prx","libSceSharePlay","UaLjloJinow",Call::play_term},
        {"libSceNpManager.prx","libSceNpManager","hw5KNqAAels",Call::reachability},
        {"libSceNpManager.prx","libSceNpManager","OzKvTvg3ZYU",Call::abort_request},
        entitlement("IQtb-TaIjSM",Call::transaction),
        entitlement("eOxGbG3sPb0",Call::np_signed_out),
        entitlement("69u+XqsoNd0",Call::np_signed_out),
        entitlement("HFcQl9TMcFQ",Call::abort_consume),
        entitlement("Z0eQj8m7XA8",Call::delete_consume),
        entitlement(scoped_entitlement_nids[0],Call::sku),
        entitlement(scoped_entitlement_nids[1],Call::key),
        entitlement(scoped_entitlement_nids[2],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[3],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[4],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[5],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[6],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[7],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[8],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[9],Call::np_signed_out),
        entitlement(scoped_entitlement_nids[10],Call::np_signed_out),
        bandwidth(scoped_bandwidth_nids[0],Call::np_signed_out),
        bandwidth(scoped_bandwidth_nids[1],Call::np_signed_out),
        bandwidth(scoped_bandwidth_nids[2],Call::bandwidth_status),
        bandwidth(scoped_bandwidth_nids[3],Call::bandwidth_shutdown),
        {"libSceNpManager.prx","libSceNpManager","M3wFXbYQtAA",Call::state_remove},
        {"libSceTextToSpeech2.prx","libSceTextToSpeech2","UOjiprYwVNw",Call::tts},
        {"libSceTextToSpeech2.prx","libSceTextToSpeech2","SoWHuVW0gpU",Call::tts},
        {"libSceTextToSpeech2.prx","libSceTextToSpeech2","2jiIxUmcsGo",Call::tts},
        {"libSceTextToSpeech2.prx","libSceTextToSpeech2","X0HZNbSiqyg",Call::tts},
        {"libSceTextToSpeech2.prx","libSceTextToSpeech2","t4e879M-cSw",Call::tts},
        {"libSceTextToSpeech2.prx","libSceTextToSpeech2","8ntsRd07EQA",Call::tts},
        {"libSceTextToSpeech2.prx","libSceTextToSpeech2","08JSg9p6bgQ",Call::tts},
    };
    static const Binding* lookup(Id nid) noexcept {
        if (nid.size()==11)
            for (const auto& b:bindings)
                if (b.nid.front()==nid.front() && b.nid==nid) return &b;
        return nullptr;
    }
    static bool accepts(Id module, Id library, Id nid) noexcept {
        const auto* b=lookup(nid);
        return b && module==b->module && library==b->library;
    }
    template<size_t N>
    static bool read(Memory& m,uint64_t p,std::array<uint8_t,N>& out) {
        return p && p<=UINT64_MAX-(N-1) && m.read(p,out)==cpu::CopyResult::ok;
    }
    static bool put(Memory& m,uint64_t p,uint32_t v) {
        return p && p<=UINT64_MAX-3 &&
            m.write(p,std::bit_cast<std::array<uint8_t,4>>(v))==cpu::CopyResult::ok;
    }

    // Manager-owned slots are shared with sceNpCreateRequest and
    // sceNpDeleteRequest. Poll is repeatable and never releases the ID.
    static uint32_t request(Call op,Memory& m,const Regs& r,ScopedNpManager& np) {
        if (op==Call::create) {
            std::array<uint8_t,8> size;
            if (!read(m,r.rdi,size)) return invalid;
            if (std::bit_cast<uint64_t>(size)!=0x18) return 0x80550011;
            const auto id=np.dispatch(scoped_np_manager_nids[1],m,r);
            const auto index=id-ScopedNpManager::first_id;
            if (index<32) np.async_live|=1u<<index;
            return id;
        }
        const auto id=uint32_t(r.rdi);
        if (!id || id>INT32_MAX || (op==Call::poll && !r.rsi)) return invalid;
        const auto index=id-ScopedNpManager::first_id;
        if (index>=32 || !(np.live&(1u<<index))) return 0x80550014;
        // Signed-out requests are already complete. Abort acknowledges
        // only a live request and does not delete or restart it.
        if (op==Call::abort_request) return 0;
        if (!(np.async_live&(1u<<index))) return 0x80550015;
        return put(m,r.rsi,signed_out) ? 0 : invalid;
    }

    uint32_t init_entitlement(Memory& m,const Regs& r) {
        if (ent_ready) return 0x817d0003;
        // NpEntitlementAccess{Init,Boot}Param each consist entirely of
        // reserved bytes. Do not publish readiness until both validate.
        std::array<uint8_t,32> init,boot;
        constexpr std::array<uint8_t,32> zero{};
        if (!read(m,r.rdi,init) || !read(m,r.rsi,boot) || init!=zero || boot!=zero)
            return 0x817d0002;
        ent_ready=true;
        return 0;
    }

    uint32_t share(Call op,Memory& m,const Regs& r,const ScopedOffline& offline) {
        if (!offline.loads) throw std::runtime_error("share_not_loaded");
        constexpr uint32_t bad=0x81960002, unsupported=0x81960007;
        if (op==Call::screenshot) {
            if (r.rsi && !put(m,r.rsi,UINT32_MAX)) return bad;
            return unsupported;
        }
        // Only a matching local subscription can be removed. Offline
        // capture always fails, so it cannot generate a content event.
        if (!r.rdi) return bad;
        if (op==Call::share_register) {
            if (share_callback) throw std::runtime_error("unsupported_multiple_share_callbacks");
            share_callback=r.rdi;
            share_userdata=r.rsi;
        } else {
            if (r.rdi!=share_callback) throw std::runtime_error("unregistered_share_callback");
            share_callback=share_userdata=0;
        }
        return 0;
    }

    uint32_t play_init(Memory& m,const Regs& r) {
        if (shareplay_ready) return 0x810e0003;
        if (r.rdi) {
            std::array<uint8_t,0x1800> heap;
            if (r.rsi<heap.size() || r.rdi>UINT64_MAX-(r.rsi-1) || !read(m,r.rdi,heap))
                return 0x810e0001;
        }
        shareplay_ready=true;
        return 0;
    }

    void reset_share() { share_callback = share_userdata = 0; }
    void reset_entitlement() { ent_ready=false; }
    uint64_t session6(Id nid,Memory& m,const Regs& r,ScopedNpManager& np,ScopedOffline& offline) {
        return handle(nid,m,r,&np,&offline);
    }
    uint64_t dispatch(Id nid,Memory& m,Regs& r) {
        return handle(nid,m,r,nullptr,nullptr);
    }
    uint32_t handle(Id nid,Memory& m,const Regs& r,ScopedNpManager* np,ScopedOffline* offline) {
        const auto* b=lookup(nid);
        const auto op=b ? b->call : Call::unknown;
        switch (op) {
        // libSceVoice is separate from VoiceQoS. There is no VoiceInit
        // provider or port creator in this profile. This gate precedes
        // argument handling for all three exports.
        case Call::voice_delete: case Call::voice_start: case Call::bitrate:
            return 0x804e0801;
        // libSceFont/include/FontTypes.hpp, src/{Open,Text}.cpp.
        case Call::bidi: {
            std::array<uint8_t,8> flags;
            if (!r.rdi || r.rdi>UINT64_MAX-0x3f || !read(m,r.rdi+0x38,flags) ||
                !put(m,r.rsi,flags[3])) return 0x80460002;
            return 0;
        }
        case Call::close_font:
            return 0x80460005; // No provider issues native font handles.
        case Call::tts:
            return 0x8002002d; // libSceTextToSpeech2 EOPNOTSUPP
        case Call::share_register: case Call::share_remove: case Call::screenshot:
            if (!offline) throw std::runtime_error("missing_share_session");
            return share(op,m,r,*offline);
        case Call::play_init: return play_init(m,r);
        case Call::play_term:
            if (!shareplay_ready) return 0x810e0004;
            shareplay_ready=false;
            return 0;
        case Call::ent_init: return init_entitlement(m,r);
        case Call::addons:
            // Empty local ownership set. No list entries can be produced.
            if ((!r.rsi && uint32_t(r.rdx)) || !put(m,r.rcx,0)) return ent_parameter;
            return 0;
        case Call::addon: {
            std::array<uint8_t,17> label;
            if (!r.rdx || !read(m,r.rsi,label)) return ent_parameter;
            return 0x80558007;
        }
        case Call::trials:
            if (!r.rdi) return 0x817d0002;
            // No authoritative trial metadata. Do not infer unrestricted
            // play from an empty local entitlement list.
            throw std::runtime_error("unsupported_entitlement_trial_state");
        case Call::transaction: return r.rdi ? signed_out : ent_parameter;
        case Call::sku: {
            // Without verified ownership there is no SKU to report. Leave
            // the flag untouched, just as for an absent local add-on.
            std::array<uint8_t,4> flag;
            return read(m,r.rdi,flag) ? 0x80558007 : ent_parameter;
        }
        case Call::key: return r.rsi && r.rdx ? 0x817d0007 : 0x817d0002;
        // No request ID or bandwidth context is issued while signed out.
        // Requests, polls and consumption all leave guest outputs alone.
        case Call::np_signed_out: return signed_out;
        case Call::bandwidth_status:
            if (r.rsi) put(m,r.rsi,0);
            return invalid;
        case Call::bandwidth_shutdown: return invalid;
        case Call::abort_consume:
            throw std::runtime_error("no_entitlement_request_to_abort");
        case Call::delete_consume:
            throw std::runtime_error("no_entitlement_request_to_delete");
        case Call::country:
            if (!r.rsi) return invalid;
            return uint32_t(r.rdi)==ScopedUser::initial_user || uint32_t(r.rdi)==UINT32_MAX
                ? signed_out : 0x80550007;
        case Call::age: return r.rdx ? signed_out : invalid;
        case Call::state: return put(m,r.rsi,1) ? 0 : invalid;
        case Call::create: case Call::poll: case Call::abort_request:
            if (!np) throw std::runtime_error("missing_np_manager_session");
            return request(op,m,r,*np);
        case Call::premium_register:
            if (!r.rdi) return invalid;
            if (premium_callback) return 0x80550008;
            premium_callback=r.rdi;
            return 0;
        case Call::premium_remove:
            if (!premium_callback) return 0x80550009;
            premium_callback=0;
            return 0;
        case Call::reachability:
            if (!np) throw std::runtime_error("missing_np_manager_session");
            return np->register_reachability(r.rdi, r.rsi);
        case Call::state_remove:
            if (!np) throw std::runtime_error("missing_np_manager_session");
            return np->remove_state(uint32_t(r.rdi));
        case Call::unknown: throw std::runtime_error("unknown_batch6_service");
        }
        throw std::runtime_error("unknown_batch6_service");
    }
};
}
