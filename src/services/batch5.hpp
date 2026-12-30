#pragma once
#include "ps5/cpu.hpp"
#include "services/batch5_save.hpp"
#include "services/extra_save.hpp"
#include "services/scoped_app_content.hpp"
#include "services/scoped_input.hpp"
#include "services/scoped_pad.hpp"
#include "services/scoped_playgo.hpp"
#include <bit>
#include <set>

namespace ps5::services {
// ps5rs 6122a08 stubs. ABI and error codes from AnyPS5 7251c7a8
// core/libs/SceTypes.hpp and the corresponding PRX Export.cpp files.
struct Batch5 {
    using Memory=cpu::GuestMemory;
    using Regs=cpu::Registers;
    struct Entry { std::string_view module,library,nid; unsigned symbol; };
    static constexpr std::string_view format_nid="a5N7lAG0y2Q", sync_nid="wiT9jeC7xPw";
    static constexpr std::string_view signin_result_nid="nqG7rqnYw1U";
    static constexpr Entry entries[]={
        {"libScePlayGo.prx", "libScePlayGo", "73fF1MFU8hA", 63},
        {"libScePlayGo.prx", "libScePlayGo", "gUPGiOQ1tmQ", 68},
        {"libSceAppContent.prx", "libSceAppContent", "5bvvbUSiFs4", 71},
        {"libSceAppContent.prx", "libSceAppContent", "7gxh+5QubhY", 72},
        {"libSceAppContent.prx", "libSceAppContent", "ZiATpP9gEkA", 73},
        {"libSceAppContent.prx", "libSceAppContent", "VANhIWcqYak", 74},
        {"libSceAppContent.prx", "libSceAppContent", "3rHWaV-1KC4", 75},
        {"libSceAppContent.prx", "libSceAppContent", format_nid, 76},
        {"libSceUserService.prx", "libSceUserService", "rnEhHqG-4xo", 113},
        {"libSceUserService.prx", "libSceUserService", "ZKJtxdgvzwg", 114},
        {"libSceUserService.prx", "libSceUserService", "-3Y5GO+-i78", 115},
        {"libSceUserService.prx", "libSceUserService", "qWYHOFwqCxY", 116},
        {"libSceUserService.prx", "libSceUserService", "hD-H81EN9Vg", 117},
        {"libSceUserService.prx", "libSceUserService", "O6IW1-Dwm-w", 118},
        {"libSceAppContent.prx", "libSceAppContent", "Gl6w5i0JokY", 204},
        {"libSceAppContent.prx", "libSceAppContent", "SaKib2Ug0yI", 205},
        {"libSceSaveData.native.prx", "libSceSaveData_native", "2mfSRGdshtk", 221},
        {"libSceSaveData.native.prx", "libSceSaveData_native", "j8xKtiFj0SY", 222},
        {"libSceSaveData.native.prx", "libSceSaveData_native", "8EA5OMIL1lQ", 223},
        {"libSceSaveData.native.prx", "libSceSaveData_native", "oQySEUfgXRA", 226},
        {"libSceSaveData.native.prx", "libSceSaveData_native", "QwOO7vegnV8", 227},
        {"libSceSaveData.native.prx", "libSceSaveData_native", "cduy9v4YmT4", 228},
        {"libSceSaveData.native.prx", "libSceSaveData_native", sync_nid, 229},
        {"libSceIme.prx", "libSceIme", scoped_keyboard_nids[0], 230},
        {"libSceIme.prx", "libSceIme", scoped_keyboard_nids[1], 231},
        {"libSceIme.prx", "libSceIme", "eaFXjfJv3xs", 232},
        {"libSceIme.prx", "libSceIme", "PMVehSlfZ94", 233},
        {"libSceIme.prx", "libSceIme", "-4GCfYdNF1s", 234},
        {"libScePad.prx", "libScePad", "fCWdlnmB1Ks", 239},
        {"libScePad.prx", "libScePad", "znaWI0gpuo8", 245},
        {"libSceAppContent.prx", "libSceAppContent", "99b82IKXpH4", 257},
        {"libSceUserService.prx", "libSceUserService", "woNpu+45RLk", 386},
        {"libSceSigninDialog.prx", "libSceSigninDialog", "Bw31liTFT3A", 400},
        {"libSceSigninDialog.prx", "libSceSigninDialog", signin_result_nid, 401},
        {"libSceSigninDialog.prx", "libSceSigninDialog", "mlYGfmqE3fQ", 405},
        {"libSceSigninDialog.prx", "libSceSigninDialog", "LXlmS6PvJdU", 410},
        {"libSceSigninDialog.prx", "libSceSigninDialog", "JlpJVoRWv7U", 418},
        {"libSceContentExport.prx", "libSceContentExport", "0GnN4QCgIfs", 532},
        {"libSceContentExport.prx", "libSceContentExport", "+KDWny9Y-6k", 533},
        {"libSceContentSearch.prx", "libSceContentSearch", "dPj4ZtRcIWk", 534},
        {"libSceContentSearch.prx", "libSceContentSearch", "1xSZodB2geA", 535},
        {"libSceContentDelete.prx", "libSceContentDelete", "zoxb0wEChEM", 536},
        {"libSceContentDelete.prx", "libSceContentDelete", "5XLSih32qHA", 537},
        {"libSceRemoteplay.prx", "libSceRemoteplay", scoped_remoteplay_nids[0], 538},
        {"libSceRemoteplay.prx", "libSceRemoteplay", scoped_remoteplay_nids[1], 539},
        {"libSceRemoteplay.prx", "libSceRemoteplay", scoped_remoteplay_nids[2], 540},
    };
    static bool accepts(std::string_view module,std::string_view library,std::string_view nid) noexcept {
        for (const auto& e:entries)
            if (e.nid==nid) return e.module==module && e.library==library;
        return false;
    }
private:
    batch5_detail::SaveMemory saves;
    std::set<uint32_t> keyboards;
    ScopedRemoteplay remoteplay;
    uint32_t signin{};
    bool exporting{},searching{},deleting{};

    static uint32_t chunks(unsigned op,Memory& m,const Regs& r,const ScopedPlayGo& playgo) {
        using namespace batch5_detail;
        constexpr uint32_t pointer=0x80b2000a, size=0x80b2000b;
        if (uint32_t(r.rdi)!=1) return 0x80b20009;
        const auto count=uint32_t(r.rdx);
        // GetChunkId limits the caller's capacity to 1000, independently
        // of the package count. With a null list it returns the full count.
        if (op==63) {
            if (!r.rcx) return pointer;
            if (!r.rsi) return write(m,r.rcx,playgo.chunk_count()) ? 0 : pointer;
            if (!count || count>1000) return size;
            static constexpr auto ids=[]{
                std::array<uint16_t,1000> values{};
                for (uint16_t i=0;i<1000;++i) values[i]=i;
                return std::bit_cast<std::array<uint8_t,2000>>(values);
            }();
            const auto written=std::min(count,playgo.chunk_count());
            const auto amount=std::bit_cast<std::array<uint8_t,4>>(written);
            Outputs out(m);
            return out.add(r.rsi,std::span(ids).first(written*2)) && out.add(r.rcx,amount) &&
                out.commit() ? 0 : pointer;
        }
        if (!r.rsi) return pointer;
        if (!count) return size;
        if (count>65536) throw std::runtime_error("playgo_validation_limit");
        if (!valid(r.rsi,4ull*count)) return pointer;
        for (uint32_t i=0;i<count;++i) {
            uint32_t todo{};
            if (!read(m,r.rsi+4*i,todo)) return pointer;
            if (!playgo.known_chunk(uint16_t(todo))) return 0x80b2000c;
            const auto locus=uint8_t(todo>>16);
            if (locus!=0 && locus!=2 && locus!=3) return 0x80b20010;
        }
        return 0;
    }

    static uint32_t application(unsigned op,Memory& m,const Regs& r,const ScopedAppContent& app) {
        using namespace batch5_detail;
        constexpr uint32_t invalid=0x80d90002, missing=0x80d90005;
        if (!app.load_count()) throw std::runtime_error("app_content_module_not_loaded");
        if (!app.initialized()) return 0x80d90001;
        if (op==257) {
            const auto id=uint32_t(r.rdi);
            if (!r.rsi || id>app.user_defined_params().size()) return invalid;
            // SKU flag requires an entitlement source separate from param.json.
            if (!id) throw std::runtime_error("missing_app_integer_metadata");
            return write(m,r.rsi,app.user_defined_params()[id-1]) ? 0 : invalid;
        }
        if (op<=74) {
            std::array<uint8_t,20> label{};
            if (((op==71 || op==74) && !r.rdx) || !read(m,r.rsi,label) ||
                label[17] || label[18] || label[19]) return invalid;
            return missing; // no add-on catalogue, never perform downloads or deletes
        }
        std::array<char,16> mount{};
        if (!read(m,r.rdi,mount)) return invalid;
        if (op==75) return missing;
        const bool temporary=app.mounted() && !std::strncmp(mount.data(),"/temp0",16);
        // Formatting preserves the mount. The scoped namespace is always
        // empty and has no backing directory to clear on the host.
        if (op==76) return temporary ? 0 : 0x80d90004;
        uint64_t probe{};
        if (!r.rsi || (op==205 && !read(m,r.rsi,probe))) return invalid;
        if (op==204 || !temporary) return 0x80d90004;
        return write(m,r.rsi,uint64_t{}) ? 0 : invalid;
    }

    uint32_t lifecycle(unsigned op,Memory& m,const Regs& r) {
        using namespace batch5_detail;
        const uint32_t user=r.rdi;
        switch (op) {
        case 232: {
            std::array<uint8_t,32> param{};
            if (!read(m,r.rsi,param)) return 0x80bc0031;
            if (user==UINT32_MAX) return 0x80bc0010;
            if (keyboards.size()>=4 || !keyboards.insert(user).second) return 0x80bc0001;
            return 0;
        }
        case 233: return keyboards.erase(user) ? 0 : 0x80bc0002;
        case 234:
            if (keyboards.empty()) return 0x80bc0002;
            return r.rdi ? 0 : 0x80bc0022; // no keyboard events in this profile
        case 400: return signin;
        case 401:
            if (!signin) return 0x80b80003;
            if (signin!=3) return 0x80b80005;
            return write(m,r.rdi,std::array<uint32_t,4>{1}) ? 0 : 0x80b8000d;
        case 405:
            if (signin) return 0x80b80004;
            signin=1;
            return 0;
        case 410:
            if (!signin) return 0x80b80003;
            reset_signin();
            return 0;
        case 418: {
            if (!signin) return 0x80b80003;
            uint8_t probe{};
            if (!read(m,r.rdi,probe)) return 0x80b8000d;
            signin=3; // finished, user canceled. No change to NP identity.
            return 0;
        }
        case 532: {
            std::array<uint64_t,6> params{};
            if (!read(m,r.rdi,params) || !params[0] || !params[1] || params[4] || params[5])
                throw std::runtime_error("invalid_content_export_init");
            if (exporting) throw std::runtime_error("content_export_already_initialized");
            exporting=true;
            return 0;
        }
        case 533:
            if (!exporting) return 0x809d3004;
            exporting=false;
            return 0;
        case 534: {
            if (searching) return 0x809d1002;
            uint64_t size{};
            if (!read(m,r.rdi,size) || !size || size%16384) return 0x809d1003;
            searching=true;
            return 0;
        }
        case 535:
            if (!searching) return 0x809d1001;
            searching=false;
            return 0;
        case 536: {
            std::array<uint64_t,6> params{};
            if (!read(m,r.rdi,params) || params[1]!=16384) return 0x809d5001;
            if (deleting) return 0x809d5003;
            deleting=true;
            return 0;
        }
        case 537:
            if (!deleting) return 0x809d5002;
            deleting=false;
            return 0;
        default: throw std::runtime_error("unknown_batch5_nid");
        }
    }

    uint64_t run(std::string_view nid,Memory& m,const Regs& r,const ScopedPlayGo* playgo,
                 const ScopedAppContent* app,const ScopedPad* pad,ExtraSave* save) {
        static_assert(std::endian::native==std::endian::little);
        unsigned op{};
        for (const auto& e:entries) if (e.nid==nid) { op=e.symbol; break; }
        if (op==63 || op==68) {
            if (!playgo || !playgo->load_count()) throw std::runtime_error("playgo_module_not_loaded");
            return chunks(op,m,r,*playgo);
        }
        if ((op>=71 && op<=76) || op==204 || op==205 || op==257) {
            if (!app) throw std::runtime_error("missing_app_content_state");
            return application(op,m,r,*app);
        }
        if ((op>=113 && op<=118) || op==386) {
            if (uint32_t(r.rdi)!=ScopedUser::initial_user) return 0x80960009;
            if (!r.rsi) return 0x80960005;
            if (op==386) throw std::runtime_error("missing_user_age_level");
            const uint32_t value=op==115 || op==116 || op==118;
            return batch5_detail::write(m,r.rsi,value) ? 0 : 0x80960005;
        }
        if (op==222) return save ? save->event(m,r.rsi) : (r.rsi ? 0x809f0008 : 0x809f0000);
        if (op>=221 && op<=229) return saves.dispatch(op,m,r,save && save->is_initialized());
        if (op==230 || op==231) return scoped_keyboard(nid,m,r,keyboards);
        if (op>=538 && op<=540) return remoteplay.dispatch(nid,m,r);
        if (op==239 || op==245) {
            if (!pad) throw std::runtime_error("missing_pad_state");
            if (op==245 && !pad->initialized()) return 0x80920005;
            if (!pad->known_handle(uint32_t(r.rdi))) return 0x80920003;
            // PadState.cpp reports two zero int32 values without live hardware.
            const bool ok=op==239 ? batch5_detail::write(m,r.rsi,uint8_t{}) :
                                    batch5_detail::write(m,r.rsi,std::array<int32_t,2>{});
            return ok ? 0 : 0x80920001;
        }
        return lifecycle(op,m,r);
    }
public:
    void reset_signin() { signin=0; }
    template<class A> void checkpoint(A& ar) { ar(saves,keyboards,signin,exporting,searching,deleting,remoteplay); }
    uint64_t dispatch(std::string_view nid,Memory& m,Regs& r,const ScopedPlayGo& playgo,
                      const ScopedAppContent& app,const ScopedPad& pad,ExtraSave& save) {
        return run(nid,m,r,&playgo,&app,&pad,&save);
    }
    uint64_t dispatch(std::string_view nid,Memory& m,Regs& r) {
        return run(nid,m,r,nullptr,nullptr,nullptr,nullptr);
    }
};
}
