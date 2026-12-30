#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e. Offline variants of AnyPS5 7251c7a8 libSceMouse,
// libSceAudioIn and libSceWebBrowserDialog. No host input, UI or cookies.
inline constexpr std::array<std::string_view, 4> mouse_nids{
    "Qs0wWulgl7U", "RaqxZIf6DvE", "cAnT0Rw-IwU", "x8qnXqh-tiM"};
inline constexpr std::array<std::string_view, 4> audio_in_nids{
    "5NE8Sjc7VC8", "LozEOU8+anM", "Jh6WbHhnI68", "BohEAQ7DlUE"};
inline constexpr std::array<std::string_view, 8> browser_nids{
    "jqb7HntFQFc", "FraP7debcdg", "O7dIZQrwVFY", "h1dR-t5ISgg",
    "PSK+Eik919Q", "vCaW0fgVQmc", "Cya+jvTtPqg", "ocHtyBwHfys"};
inline constexpr std::array<std::string_view, 1> browser_cookie_nids{"TZnDVkP91Rg"};

class ScopedPeripherals {
    bool initialized{}, opened{}, pending{};
    struct Port { uint32_t samples{}, bytes{}; };
    std::array<Port, 8> ports{};
    uint32_t status{};
    bool dialog_open{};

    template<size_t N>
    static bool read(cpu::GuestMemory& m, uint64_t a, std::array<uint8_t,N>& out) {
        return a && a <= UINT64_MAX-(N-1) && m.read(a,out)==cpu::CopyResult::ok;
    }
    static uint64_t field(std::span<const uint8_t> data, size_t offset) {
        uint64_t v{};
        std::memcpy(&v, data.data()+offset, sizeof(v));
        return v;
    }
    static bool clear(std::span<const uint8_t> bytes) {
        return std::ranges::all_of(bytes, [](uint8_t b){ return b==0; });
    }
    static bool nonempty_text(cpu::GuestMemory& m, uint64_t address, size_t limit) {
        std::array<uint8_t,1> ch{};
        for (size_t i=0; i<limit && i<=UINT64_MAX-address; ++i) {
            if (!read(m,address+i,ch)) return false;
            if (!ch[0]) return i!=0;
        }
        return false;
    }

    // mouse_impl.cpp: Initialize, Open, Close, Read. Opening queues one
    // disconnected 40-byte sample at offline time zero, then no more input.
    uint32_t mouse(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) {
        const auto& [init, open, close, sample] = mouse_nids;
        constexpr uint32_t bad_arg=0x80df0001;
        if (nid==init) { initialized=true; return 0; }
        if (!initialized) return 0x80df0005;
        if (nid==open) {
            std::array<uint8_t,8> param{};
            if (int32_t(r.rdi)<0 || uint32_t(r.rsi) || uint32_t(r.rdx) ||
                (r.rcx && (!read(m,r.rcx,param) || param[0]>1))) return bad_arg;
            if (opened) return 0x80df0004;
            opened=pending=true;
            return 1;
        }
        if (!opened || uint32_t(r.rdi)!=1) return 0x80df0003;
        if (nid==close) { opened=pending=false; return 0; }
        if (!r.rsi || !uint32_t(r.rdx) || uint32_t(r.rdx)>64) return bad_arg;
        if (!pending) return 0;
        if (r.rsi>UINT64_MAX-39 || m.write(r.rsi,std::array<uint8_t,40>{})!=cpu::CopyResult::ok)
            return bad_arg;
        pending=false;
        return 1;
    }

    // AudioIn/Export.cpp formatOf, checkArguments, openPort and findPort.
    // The offline device returns one silent block without wall-clock pacing.
    uint32_t audio(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) {
        const auto& [open, input, close, silent] = audio_in_nids;
        constexpr uint32_t base=0x30000000;
        if (nid==open) {
            const uint32_t samples=r.rcx, rate=r.r8, channels=r.r9&15, encoding=r.r9&0xf0;
            if (samples!=128 && samples!=256) return 0x80260102;
            if (rate!=16000 && rate!=48000) return 0x80260103;
            if (uint32_t(r.rsi)>5) return 0x80260104;
            if (uint32_t(r.rdx) || channels>2 || encoding>16) return 0x80260106;
            for (size_t i=ports.size(); i-- > 0;) {
                if (ports[i].samples) continue;
                ports[i]={samples,samples*(channels==2 ? 2u : 1u)*(encoding ? 4u : 2u)};
                return base+uint32_t(i);
            }
            return 0x80260107;
        }
        const uint32_t slot=r.rdi&255;
        if ((r.rdi&0x7f000000)!=base || slot>=ports.size()) return 0x80260101;
        auto& port=ports[slot];
        if (!port.samples) return 0x80260109;
        if (nid==silent) return 1; // AUDIO_IN_SILENT_STATE_DEVICE_NONE on an open offline port.
        if (nid==close) { port={}; return 0; }
        if (!r.rsi) return 0;
        constexpr std::array<uint8_t,2048> silence{};
        if (!port.bytes || port.bytes>silence.size() || r.rsi>UINT64_MAX-(port.bytes-1) ||
            m.write(r.rsi,std::span(silence).first(port.bytes))!=cpu::CopyResult::ok) return 0x80260105;
        return port.samples;
    }

    // WebBrowserDialog/Export.cpp and CommonDialog.hpp. A valid open
    // immediately finishes as canceled. Preserve all unrelated result bytes.
    uint32_t browser(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) {
        const auto& [init, open, content, update, close, result, reset, terminate] = browser_nids;
        constexpr uint32_t uninitialized=0x80b80003, invalid=0x80b8000a, fault=0x80b8000d;
        if (nid==init) {
            if (status) return 0x80b80004;
            status=1;
            return 0;
        }
        if (nid==update) { dialog_open=false; return status; }
        if (nid==result) {
            std::array<uint8_t,256> out{};
            if (!read(m,r.rdi,out)) return fault;
            if (!clear(std::span(out).subspan(16))) return invalid;
            if (auto ext=field(out,8)) {
                std::array<uint8_t,2096> extra{};
                if (!read(m,ext,extra)) return fault;
                if (field(extra,0)!=extra.size() || !clear(std::span(extra).subspan(2060,4)) ||
                    !clear(std::span(extra).last(20))) return invalid;
            }
            if (!status) return uninitialized;
            if (status!=3) return 0x80b80005;
            constexpr auto canceled=std::bit_cast<std::array<uint8_t,4>>(uint32_t{1});
            return m.write(r.rdi,canceled)==cpu::CopyResult::ok ? 0 : fault;
        }
        if (!status) return uninitialized;
        if (nid==terminate) { status=0; dialog_open=false; return 0; }
        if (nid==close) { dialog_open=false; return 0x80b8000b; }
        if (nid==browser_cookie_nids.front()) {
            // The offline dialog checks cookie arguments but retains no text.
            if (dialog_open) return 0x80b80006;
            std::array<uint8_t,280> param{};
            if (!read(m,r.rdi,param)) return fault;
            if (field(param,0)!=param.size() || !clear(std::span(param).subspan(24)) ||
                !nonempty_text(m,field(param,8),2048) || !nonempty_text(m,field(param,16),4096))
                return invalid;
            return 0;
        }
        if (nid==reset) {
            if (!r.rdi) return fault;
            if (dialog_open) return 0x80b80006;
            std::array<uint8_t,264> param{};
            if (!read(m,r.rdi,param)) return fault;
            return field(param,0)==param.size() && clear(std::span(param).subspan(8)) ? 0 : invalid;
        }
        if (nid==content) {
            std::array<uint8_t,424> list{};
            if (!read(m,r.rsi,list)) return fault;
            if (field(list,0)!=list.size() || !clear(std::span(list).last(256))) return invalid;
            bool found=false;
            for (unsigned i=0;i<20;++i) {
                if (auto address=field(list,8+8*i)) {
                    if (!nonempty_text(m,address,256)) return invalid;
                    found=true;
                }
            }
            if (!found) return invalid;
        }
        std::array<uint8_t,1> probe{};
        if (!read(m,r.rdi,probe)) return fault;
        status=3;
        dialog_open=true;
        return 0;
    }
public:
    void reset(uint64_t id) {
        if (id == 0xa9) initialized = opened = pending = false;
        if (id == 0xab) { status = 0; dialog_open = false; }
    }

    template<class A> void checkpoint(A& ar) { ar(initialized,opened,pending,ports,status,dialog_open); }
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& mem, const cpu::Registers& r) {
        if (std::ranges::count(mouse_nids,nid)) return mouse(nid,mem,r);
        if (std::ranges::count(audio_in_nids,nid)) return audio(nid,mem,r);
        if (std::ranges::count(browser_nids,nid) || nid==browser_cookie_nids.front()) return browser(nid,mem,r);
        throw std::runtime_error("unsupported_scoped_peripheral");
    }
};
}
