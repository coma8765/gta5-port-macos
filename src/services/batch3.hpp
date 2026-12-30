#pragma once
#include "ps5/cpu.hpp"
#include "services/scoped_json.hpp"
#include "services/scoped_media.hpp"
#include "services/scoped_web_owned.hpp"
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// NIDs from ps5rs 6122a08. ABI and constants from AnyPS5 7251c7a8,
// core/libs/prx/<library>/Export.cpp and NpTrophy2/src/TrophyInfo.cpp.
struct Batch3 {
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    using Pair = std::array<uint64_t,2>;
    struct Entry { std::string_view library, nid; unsigned symbol; };
    static constexpr std::string_view check_callback_nid = "iQw3iQPhvUQ";
    static constexpr Entry entries[] = {
        {"libSceNet", "beRjXBn-z+o", 213},
        {"libSceNet", "HQOwnfMGipQ", 214},
        {"libSceNet", "9wO9XrMsNhc", 215},
        {"libSceNet", "45ggEzakPJQ", 217},
        {"libSceNetCtl", check_callback_nid, 362},
        {"libSceNetCtl", "uBPlr0lbuiI", 363},
        {"libSceNetCtl", "UJ+Z7Q+4ck0", 364},
        {"libSceNetCtl", "0cBgduPRR+M", 365},
        {"libSceNetCtl", "Rqm2OnZMCz0", 366},
        {"libSceNpAuth", "H8wG9Bk-nPc", 380},
        {"libSceNpAuth", "cE7wIsqXdZ8", 382},
        {"libSceNpAuth", "RdsFVsgSpZY", 383},
        {"libSceNpTrophy2", "EwNylPdWUTM", 433},
        {"libSceNpTrophy2", "fYapWA9xVmA", 435},
        {"libSceNpUniversalDataSystem", "jZCqWFgMehE", 441},
        {"libSceNpWebApi2", "lQOCF84lvzw", 462},
        {"libSceNpWebApi2", "OOY9+ObfKec", 463},
        {"libSceNpCppWebApi", "iLnckwH2WBQ", 469},
        {"libSceNpCppWebApi", "0YED2+p7aiI", 470},
        {"libSceNpCppWebApi", "5f9xDKxYjbY", 471},
        {"libSceNpCppWebApi", "XFQNeE+EwJU", 472},
        {"libSceNpCppWebApi", "BBoN-+1fjTA", 473},
        {"libSceNpCppWebApi", "veRySWMcttw", 474},
        {"libSceNpCppWebApi", "b+v7BB12y5I", 475},
        {"libSceNpCppWebApi", "+0jo0J7h4CM", 476},
        {"libSceNpCppWebApi", "13KoEaVmuJ8", 477},
        {"libSceNpCppWebApi", "wi2nosL6l1k", 478},
        {"libSceNpCppWebApi", "jxC6X62V4Yw", 479},
        {"libSceNpCppWebApi", "d-chdeX3Qmc", 480},
        {"libSceNpCppWebApi", "enuMll33T24", 481},
        {"libSceNpCppWebApi", "9OV-NYh2TAs", 482},
        {"libSceNpCppWebApi", "76U8Y1XJ5CE", 484},
        {"libSceNpCppWebApi", "yOUuI64kBuc", 485},
        {"libSceNpCppWebApi", "tnym874g8jE", 486},
        {"libSceNpCppWebApi", "RQfqM1BZuoc", 487},
        {"libSceNpCppWebApi", "5HZxpDKT1Xs", 489},
        {"libSceNpCppWebApi", "MRwiBFUbp1A", 492},
        {"libSceNpCppWebApi", "WU4eHoqbTKg", 494},
        {"libSceNpCppWebApi", "JFt2-LCxt4Y", 495},
        {"libSceJson2", json_legacy_nid, 507},
    };
    static bool accepts(std::string_view module, std::string_view library, std::string_view nid) noexcept {
        if (!module.ends_with(".prx") || module.substr(0,module.size()-4) != library) return false;
        for (auto& e : entries) if (e.nid == nid) return e.library == library;
        return false;
    }

    struct Callback {
        uint64_t target{}, user{};
        bool pending{};
    };
    std::array<Callback,8> callbacks{};
    template<class A> void checkpoint(A& ar) {
        for (auto& cb : callbacks) ar(cb.target, cb.user, cb.pending);
    }
    void reset_callbacks() { callbacks = {}; }
    // Claim in slot order before entering the guest. Changes made during
    // a callback affect the next poll, including a nested one.
    void collect_disconnected(auto take) {
        for (auto& cb : callbacks) {
            if (!cb.pending) continue;
            cb.pending = false;
            take(cb.target, cb.user);
        }
    }

private:
    template<class T> static bool put(Memory& m, uint64_t p, const T& v) {
        return p && p <= UINT64_MAX-(sizeof(v)-1) &&
            m.write(p,{reinterpret_cast<const uint8_t*>(&v),sizeof(v)}) == cpu::CopyResult::ok;
    }

    static uint64_t net(unsigned op, Memory& m, const Regs& r, uint64_t slot) {
        if (!slot || slot > UINT64_MAX-3) throw std::runtime_error("batch3_missing_errno");
        if (op == 214) {
            (void)web_owned::Update(m).read<uint32_t>(slot);
            return slot;
        }
        // Existing socket creation always fails ENETDOWN. No live descriptors.
        uint32_t error = 9;
        if (op != 217) {
            const uint32_t mask = op == 213 ? 0x20080 : 0xc2;
            if (uint32_t(r.rcx) & ~mask) error = 45;
            else if (!r.rsi && r.rdx) error = 22;
            else if (r.rdx > INT32_MAX) error = 40;
        }
        if (!put(m,slot,error)) throw std::runtime_error("batch3_errno_write");
        const auto result = 0x80410100u | error;
        return op == 217 ? uint64_t(result) : uint64_t(int64_t(int32_t(result)));
    }

    uint32_t control(unsigned op, Memory& m, const Regs& r) {
        constexpr uint32_t bad = 0x80412107;
        const uint32_t id = r.rdi;
        switch (op) {
        case 362:
            for (const auto& cb : callbacks)
                if (cb.pending) throw std::runtime_error("netctl_disconnected_callback_requires_guest_dispatch");
            return 0;
        case 363: return put(m,r.rdi,0u) ? 0 : bad;
        case 364:
            if (!r.rdi || !r.rdx) return bad;
            for (uint32_t i=0; i<callbacks.size(); ++i) {
                if (callbacks[i].target) continue;
                if (!put(m,r.rdx,i)) return bad;
                callbacks[i] = {r.rdi,r.rsi,true};
                return 0;
            }
            return 0x80412103;
        case 365:
            if (!r.rsi) return bad;
            if (id == 2 || id == 3) return 0x8041210f;
            if (id != 1) throw std::runtime_error("unsupported_netctl_event");
            return put(m,r.rsi,0u) ? 0 : bad;
        case 366:
            if (id >= callbacks.size()) return 0x80412105;
            if (!callbacks[id].target) return 0x80412104;
            callbacks[id] = {};
            return 0;
        default: throw std::runtime_error("unsupported_netctl_operation");
        }
    }

    static uint32_t auth(unsigned op, Memory& m, const Regs& r, ScopedMedia& media) {
        // Auth V3 uses the same offline state machine as authorization code V3.
        if (op == 383) return media.dispatch(media_auth_nids[1],m,r);
        const uint32_t id = r.rdi;
        if (!id || id >= media.next_request || id > media.requests.size() || media.requests[id-1] == 3)
            return op == 380 ? 0 : 0x80550306; // deletion is idempotent
        auto& state = media.requests[id-1];
        if (op == 380) state = 3;
        else if (!state) state = 4;
        else if (state == 1 || state == 2) state = 5;
        return 0;
    }

    static uint32_t trophy(Memory& m, const Regs& r) {
        // The ScopedMedia array exposes exactly one locked record, ID 0.
        if (!r.rcx && !r.r8) throw std::runtime_error("invalid_trophy_output");
        if (uint32_t(r.rdx)) return 0x8055390a;
        std::array<uint8_t,1312> details{}, before{};
        std::array<uint8_t,32> data{};
        details[4]=4;
        std::memcpy(details.data()+32,"Trophy",6);
        std::memcpy(details.data()+160,"Trophy",6);
        if (r.rcx) {
            if (r.rcx > UINT64_MAX-1311 || (r.r8 && r.r8 >= r.rcx && r.r8-r.rcx < details.size()) ||
                (r.r8 && r.r8 < r.rcx && r.rcx-r.r8 < data.size()) ||
                m.read(r.rcx,before) != cpu::CopyResult::ok || !put(m,r.rcx,details))
                throw std::runtime_error("invalid_trophy_memory");
        }
        if (r.r8 && !put(m,r.r8,data)) {
            if (r.rcx && !put(m,r.rcx,before)) throw std::runtime_error("trophy_restore_failed");
            throw std::runtime_error("invalid_trophy_memory");
        }
        return 0;
    }

    static uint64_t web(unsigned op, Memory& m, const Regs& r) {
        using namespace web_owned;
        using web_detail::field;
        Update tx(m);
        const auto self = r.rdi;
        switch (op) {
        case 469: case 473:
            tx.put(self,Pair{});
            tx.commit();
            return 0;
        case 470: case 472: case 477: case 479: case 489: case 492: case 494:
            return 0x80552907; // signed out, no response or restriction decision
        case 471: case 478:
            tx.put(self,Handle{});
            break;
        case 474:
            if (!r.rsi) return 0x80553503;
            if (!tx.read<uint64_t>(r.rsi)) return 0x80553502;
            if (tx.read<uint64_t>(self,8)) return 0x8055350f;
            if (!r.rdx || !r.rcx) return 0x80553503;
            if (!r.r8 || !tx.read<uint64_t>(r.r8)) return 0x80553512;
            // Same guest-local presence marker as scoped_web_owned.hpp.
            tx.put(field(self,8),field(self,8));
            tx.commit();
            return 0;
        case 475: {
            const auto source = tx.read<Handle>(r.rsi);
            if (self <= field(r.rsi,23) && r.rsi <= field(self,23))
                throw std::runtime_error("web_owned_alias");
            tx.adjust(source[0],0,true,r.rsi);
            tx.put(self,source);
            break;
        }
        case 476: case 484:
            tx.adjust(tx.read<uint64_t>(self),0,false,self);
            break;
        case 480: case 495: return tx.read<uint64_t>(self) != 0;
        case 481: return tx.read<uint64_t>(self);
        case 482: return field(self,0x38);
        case 485: case 487: {
            // Only locally constructed objects have no external resources.
            const auto object = tx.read<Pair>(self);
            if (object[0] || (object[1] && (op == 487 || object[1] != field(self,8))))
                throw std::runtime_error("unsupported_web_external_destructor");
            return 0;
        }
        case 486: return 0x80553508; // not started
        default: throw std::runtime_error("unsupported_batch3_web");
        }
        tx.commit();
        return r.rax;
    }

public:
    uint64_t dispatch(std::string_view nid, Memory& m, Regs& r, uint64_t slot = 0,
                      ScopedMedia* media = nullptr, ScopedJson* json = nullptr) {
        unsigned op{};
        for (auto& entry : entries) if (entry.nid == nid) { op = entry.symbol; break; }
        if (!op) throw std::runtime_error("unknown_batch3_nid");
        if (op <= 217) return net(op,m,r,slot);
        if (op <= 366) return control(op,m,r);
        if (op <= 383) {
            if (!media) throw std::runtime_error("missing_np_auth_state");
            return auth(op,m,r,*media);
        }
        if (op == 433) return trophy(m,r);
        if (op == 435 || op == 441) {
            // Both providers issue the fixed handle 1. No asynchronous work
            // exists to cancel, so abort on that handle is idempotent.
            if (uint32_t(r.rdi) != 1) throw std::runtime_error("unsupported_np_abort_handle");
            return 0;
        }
        if (op == 462 || op == 463) return 0x80553406; // WebApi2 unavailable
        if (op == 507) {
            if (!json) throw std::runtime_error("missing_json_state");
            if (const auto error = json->legacy_status(m, r)) return error;
            // Only live dispatch can execute a guest allocator.
            throw std::runtime_error("unsupported_json_legacy_allocator_callback");
        }
        return web(op,m,r);
    }
};
}
