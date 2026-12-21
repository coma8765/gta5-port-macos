#pragma once
#include "services/scoped_web.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <charconv>
#include <ctime>
#include <unistd.h>

namespace ps5::services {
// ps5rs 6122a08e. Guest layouts and errors from AnyPS5 7251c7a8,
// libSceNet, libSceNetCtl, libSceHttp and libkernel/Socket, Time.
// No host sockets or DNS. inet_pton/ntop only convert local byte arrays.
inline constexpr std::array<std::string_view, 22> network_posix_nids{
    "3e+4Iv7IJ8U", // accept
    "KuOmgKoqCdY", // bind
    "lLMT9vJAck0", // clock_gettime
    "bY-PO6JhzhQ", // close
    "XVL8So3QJUk", // connect
    "8nY19bKoiZk", // fcntl
    "TXFFFiNldU8", // getpeername
    "HoLVWNanBBc", // getpid
    "RenI1lL1WFk", // getsockname
    "6O8EwYOgH9Y", // getsockopt
    "4n51s0zEf0c", // inet_pton
    "pxnCmagrtao", // listen
    "yS8U2TGCe1A", // nanosleep
    "0D4-FVvEikw", // pthread_cancel
    "Ez8xjo9UF4E", // recv
    "lUk6wrGXyMw", // recvfrom
    "T8fER+tIGgk", // select
    "fZOeZIOEmLw", // send
    "oBr313PppNE", // sendto
    "fFxGkxF2bVo", // setsockopt
    "TUuiYS2kE8s", // shutdown
    "TU-d9PfIHPM", // socket
};
inline constexpr std::array<std::string_view, 15> network_http_nids{
    "hvG6GfBMXg8", // sceHttpAbortRequest
    "EY28T2bkN7k", // sceHttpAddRequestHeader
    "qgxDBjorUxs", // sceHttpCreateConnectionWithURL
    "6381dWF+xsQ", // sceHttpCreateEpoll
    "Aeu5wVKkF9w", // sceHttpCreateRequestWithURL
    "Cnp77podkCU", // sceHttpCreateRequestWithURL2
    "P6A3ytpsiYc", // sceHttpDeleteConnection
    "qe7oZ+v4PWA", // sceHttpDeleteRequest
    "wYhXVfS2Et4", // sceHttpDestroyEpoll
    "0onIrKx9NIE", // sceHttpGetLastErrno
    "-xm7kZQNpHI", // sceHttpSetEpoll
    "s2-NPIvz+iA", // sceHttpSetNonblock
    "5LZA+KPISVA", // sceHttpUriBuild
    "IWalAn-guFs", // sceHttpUriParse
    "qISjDHrxONc", // sceHttpWaitRequest
};
inline constexpr std::array<std::string_view, 14> network_net_nids{
    "bErx49PgxyY", // sceNetBind
    "ZVw46bsasAk", // sceNetEpollControl
    "SF47kB2MNTo", // sceNetEpollCreate
    "Inp1lfL+Jdw", // sceNetEpollDestroy
    "drjIbDbA7UQ", // sceNetEpollWait
    "6Oc0bLsIYe0", // sceNetGetMacAddress
    "hLuXdjHnhiI", // sceNetGetSockInfo
    "iWQWrwiSt8A", // sceNetHtons
    "9vA2aW+CHuA", // sceNetInetNtop
    "8Kcp5d-q1Uo", // sceNetInetPton
    "304ooNZxWDY", // sceNetRecvfrom
    "gvD1greCu0A", // sceNetSendto
    "2mKX2Spso7I", // sceNetSetsockopt
    "Q4qBuN-c0ZM", // sceNetSocket
};
inline constexpr std::array<std::string_view, 2> network_ctl_nids{
    "obuxdTiwkF8", // sceNetCtlGetInfo
    "Z4wwCFiBELQ", // sceNetCtlTerm
};

class ScopedNetwork {
    using Mem = cpu::GuestMemory;
    using Reg = cpu::Registers;
    uint32_t next_poll = 0x4000;
    uint64_t next_http_poll = 0x710000000ull;
    std::set<uint32_t> polls;
    std::map<uint64_t, uint32_t> http_polls;
    struct Child { uint32_t context; bool request; };
    std::map<uint32_t, Child> children;

    static bool read(Mem& m, uint64_t p, std::span<uint8_t> out) {
        return p && p <= UINT64_MAX - (out.size()-1) && m.read(p, out) == cpu::CopyResult::ok;
    }
    static bool write(Mem& m, uint64_t p, std::span<const uint8_t> bytes) {
        return p && p <= UINT64_MAX - (bytes.size()-1) && m.write(p, bytes) == cpu::CopyResult::ok;
    }
    template<class T> static bool put(Mem& m, uint64_t p, T value) {
        return write(m, p, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
    }
    static bool string(Mem& m, uint64_t p, std::string& s, size_t limit = 4096) {
        uint8_t b{};
        while (s.size() < limit && read(m, p++, {&b, 1})) {
            if (!b) return true;
            s += char(b);
        }
        return false;
    }

    // SceTypes.hpp, libSceHttp/src/Uri.cpp. Restrict parsing to absolute
    // HTTP(S) URLs without userinfo or path canonicalization requirements.
    struct Uri {
        uint32_t opaque{}, pad{};
        std::array<uint64_t, 7> ptr{};
        uint16_t port{};
        std::array<uint8_t, 14> reserved{};
    };
    static_assert(sizeof(Uri) == 80);
    static uint32_t uri(Mem& m, const Reg& r, bool parse) {
        constexpr uint32_t bad = 0x80433060, invalid = 0x804311fe, short_buffer = 0x80431022;
        Uri u{};
        std::array<std::string, 7> f;
        auto& [scheme, user, password, host, path, query, fragment] = f;
        if (parse) {
            std::string url;
            if (!string(m, r.rsi, url)) return bad;
            if (!(r.rdi && r.rdx) && !r.rcx) return invalid;
            const auto colon = url.find("://");
            if (colon == url.npos) return bad;
            scheme = url.substr(0, colon);
            if (scheme != "http" && scheme != "https") return bad;
            u.port = scheme == "http" ? 80 : 443;
            auto end = url.find_first_of("/?#", colon+3);
            host = url.substr(colon+3, end-colon-3);
            if (auto pos = host.find(':'); pos != host.npos) {
                const auto last = host.data()+host.size();
                auto num = std::from_chars(host.data()+pos+1, last, u.port);
                if (num.ec != std::errc{} || num.ptr != last) return bad;
                host.resize(pos);
            }
            if (host.empty() || host.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != host.npos) return bad;
            if (end != url.npos) {
                path = url.substr(end);
                if (auto p = path.find('#'); p != path.npos) { fragment = path.substr(p); path.resize(p); }
                if (auto p = path.find('?'); p != path.npos) { query = path.substr(p); path.resize(p); }
                if (path.find("/.") != path.npos) return bad;
            }
            std::string pool;
            for (size_t i = 0; i < f.size(); ++i) {
                u.ptr[i] = r.rdx + pool.size();
                pool += f[i];
                pool.push_back(0);
            }
            if (r.rdi && r.rdx && r.r8 < pool.size()) return short_buffer;
            if (r.rcx && !put(m, r.rcx, pool.size())) return invalid;
            if (!r.rdi || !r.rdx) return 0;
            if (!write(m, r.rdx, {reinterpret_cast<const uint8_t*>(pool.data()), pool.size()})) return invalid;
            return put(m, r.rdi, u) ? 0 : invalid;
        }
        std::array<uint8_t, sizeof(Uri)> raw;
        if (!read(m, r.rcx, raw)) return bad;
        if (!r.rdi && !r.rsi) return invalid;
        u = std::bit_cast<Uri>(raw);
        constexpr int flags[]{5,16,32,2,8,64,128};
        for (size_t i = 0; i < f.size(); ++i)
            if ((r.r8 & flags[i]) && u.ptr[i] && !string(m, u.ptr[i], f[i])) return bad;
        std::string url;
        if ((r.r8 & 1) && !scheme.empty()) url = scheme + ":";
        if (u.opaque != 1) url += "//";
        url += user;
        if (!password.empty()) url += ":" + password;
        if (!user.empty() || !password.empty()) url += "@";
        url += host;
        if ((r.r8 & 4) && u.port && !(scheme=="http" && u.port==80) && !(scheme=="https" && u.port==443))
            url += ":" + std::to_string(u.port);
        url += path + query + fragment;
        if (r.rsi && !put(m, r.rsi, url.size()+1)) return invalid;
        if (!r.rdi) return 0;
        if (r.rdx <= url.size()) return short_buffer;
        return write(m, r.rdi, {reinterpret_cast<const uint8_t*>(url.c_str()), url.size()+1}) ? 0 : invalid;
    }
    uint32_t http(size_t i, Mem& m, const Reg& r, ScopedWeb& web) {
        constexpr uint32_t invalid = 0x804311fe, bad = 0x80431100, full = 0x80431022;
        const auto id = uint32_t(r.rdi);
        std::erase_if(children, [&](const auto& v){ return !web.contexts.contains(v.second.context); });
        std::erase_if(http_polls, [&](const auto& v){ return !web.contexts.contains(v.second); });
        switch (i) {
        case 0: case 1: return 0; // abort/header, offline no-ops
        case 6: case 7:
            if (children.contains(id) && children.at(id).request == (i == 7)) children.erase(id);
            return 0;
        case 9: return put(m, r.rsi, uint32_t{}) ? 0 : invalid;
        case 12: case 13: return uri(m, r, i == 13);
        }
        if (web.contexts.empty()) return 0x80431001;
        switch (i) {
        case 2: case 4: case 5: {
            uint32_t ctx{};
            if (i == 2) {
                if (!web.templates.contains(id)) return bad;
                ctx = web.templates.at(id);
            } else {
                if (!children.contains(id) || children.at(id).request) return bad;
                ctx = children.at(id).context;
            }
            if (children.size() >= 512 || web.next_http > INT32_MAX) return full;
            children.emplace(web.next_http, Child{ctx, i != 2});
            return web.next_http++;
        }
        case 3:
            if (!web.contexts.contains(id)) return bad;
            if (http_polls.size() >= 128 || next_http_poll == UINT64_MAX) return full;
            if (!put(m, r.rsi, next_http_poll)) return invalid;
            http_polls.emplace(next_http_poll++, id);
            return 0;
        case 8:
            if (!web.contexts.contains(id)) return bad;
            if (!r.rsi) return invalid;
            if (!http_polls.contains(r.rsi) || http_polls.at(r.rsi) != id) return bad;
            http_polls.erase(r.rsi);
            return 0;
        case 10: case 11: {
            if (!web.templates.contains(id) && !children.contains(id)) return bad;
            auto ctx = web.templates.contains(id) ? web.templates.at(id) : children.at(id).context;
            return i == 11 || (http_polls.contains(r.rsi) && http_polls.at(r.rsi) == ctx) ? 0 : bad;
        }
        case 14:
            if (!r.rdi || !r.rsi || int32_t(r.rdx) <= 0) return invalid;
            return http_polls.contains(r.rdi) ? 0 : bad; // bounded empty poll
        default: throw std::runtime_error("unsupported_network_http");
        }
    }

public:
    template<class A> void checkpoint(A& ar) {
        ar(next_poll, next_http_poll, polls, http_polls, children);
    }
    uint64_t dispatch(std::string_view nid, Mem& m, const Reg& r, uint64_t error_slot, ScopedWeb& web) {
        if (nid == network_ctl_nids[1]) return r.rax; // void, no callbacks
        const uint32_t id = uint32_t(r.rdi);
        if (nid == network_ctl_nids[0])
            return !r.rsi ? 0x80412107 : (id < 1 || id > 21) ? 0x80412106 : 0x80412108;
        auto index = [&](const auto& ids) { return size_t(std::ranges::find(ids, nid)-ids.begin()); };
        const auto h = index(network_http_nids);
        if (h < network_http_nids.size()) return http(h, m, r, web);
        const auto n = index(network_net_nids), p = index(network_posix_nids);
        const bool net = n < network_net_nids.size();
        if (!net && p == network_posix_nids.size()) throw std::runtime_error("unsupported_scoped_network");
        auto fail = [&](uint32_t code) -> uint64_t {
            if (error_slot && !put(m, error_slot, code)) throw std::runtime_error("scoped_errno_write_denied");
            if (net) return n == 8 ? 0u : 0x80410100u | code;
            return p >= 14 && p <= 18 && p != 16 ? UINT64_MAX : UINT32_MAX;
        };
        if (n == 7) return htons(uint16_t(id));
        if (n == 5) {
            if (!r.rdi || uint32_t(r.rsi)) return fail(22);
            constexpr std::array<uint8_t,6> mac{2,0x50,0x53,0x35,0,1};
            return write(m,r.rdi,mac) ? 0 : fail(14);
        }
        if (n == 6) {
            if ((uint32_t(r.rcx) & ~0x40u) || (int32_t(id)>=0 && !r.rsi) ||
                (r.rsi && int32_t(r.rdx) < (int32_t(id)<0))) return fail(22);
            return int32_t(id)<0 ? 0 : fail(9);
        }
        if (n == 8 || n == 9 || p == 10) {
            if (!r.rsi || (!r.rdx && (n != 9 || id == 28))) return fail(22);
            if (id != 2 && id != 28) return fail(47);
            const int af = id == 2 ? AF_INET : AF_INET6;
            std::array<uint8_t,16> bytes{};
            auto address = std::span(bytes).first(id==2 ? 4 : 16);
            if (n == 8) {
                if (!read(m,r.rsi,address)) return fail(14);
                char text[INET6_ADDRSTRLEN]{};
                if (!inet_ntop(af, bytes.data(), text, sizeof(text))) return fail(22);
                auto len = std::char_traits<char>::length(text)+1;
                if (len > uint32_t(r.rcx)) return fail(28);
                return write(m,r.rdx,{reinterpret_cast<const uint8_t*>(text),len}) ? r.rdx : fail(14);
            }
            std::string text;
            if (!string(m, r.rsi, text, 256)) return fail(14);
            if (net) {
                if (auto ws = text.find_first_of(" \t\r\n\v\f"); ws != text.npos) {
                    if (id == 28 && text.substr(0,ws).find('.') == text.npos) return 0;
                    text.resize(ws);
                }
                if (id == 2) for (size_t i=1; i<text.size(); ++i)
                    if (text[i-1]=='0' && (i==1 || text[i-2]=='.') && text[i]>='0' && text[i]<='9') return 0;
            }
            if (inet_pton(af,text.c_str(),bytes.data()) != 1) return 0;
            return !r.rdx || write(m,r.rdx,address) ? 1 : fail(14);
        }
        if (n == 2) {
            if (!r.rdi || uint32_t(r.rsi)) return fail(22);
            std::string name;
            if (!string(m, r.rdi, name, 256)) return fail(14);
            if (polls.size() >= 128 || next_poll > INT32_MAX) return fail(24);
            polls.insert(next_poll);
            return next_poll++;
        }
        if (n == 3) return polls.erase(id) ? 0 : fail(9);
        if (n == 4) {
            if (!r.rsi || int32_t(r.rdx)<=0) return fail(22);
            return polls.contains(id) ? 0 : fail(9);
        }
        if (n == 1) {
            if (uint32_t(r.rsi)-1 >= 3) return fail(22);
            if (uint32_t(r.rsi)!=3) {
                if (!r.rcx) return fail(22);
                std::array<uint8_t,4> mask{};
                if (!read(m,r.rcx,mask)) return fail(14);
                if (!std::bit_cast<uint32_t>(mask)) return fail(22);
            }
            return fail(9); // no sockets to register
        }
        if (n == 13 || p == 21) {
            const uint32_t family = net ? uint32_t(r.rsi) : id;
            const uint32_t type = uint32_t(net ? r.rdx : r.rsi);
            if (family != 2 && family != 28) return fail(47);
            if (type != 1 && type != 2 && type != 3 && !(net && (type==6 || type==10))) return fail(43);
            return fail(50); // ENETDOWN
        }
        if (p == 2) {
            clockid_t clock{};
            switch (id) {
            case 0: case 9: case 10: case 13: clock = CLOCK_REALTIME; break;
            case 4: case 5: case 7: case 8: case 11: case 12: clock = CLOCK_MONOTONIC; break;
            case 14: clock = CLOCK_THREAD_CPUTIME_ID; break;
            case 15: clock = CLOCK_PROCESS_CPUTIME_ID; break;
            default: return fail(22);
            }
            timespec now{};
            if (clock_gettime(clock,&now)) return fail(22);
            return put(m,r.rsi,std::array<int64_t,2>{now.tv_sec,id==13 ? 0 : now.tv_nsec}) ? 0 : fail(14);
        }
        if (p == 7) return uint32_t(getpid());
        if (p == 12) {
            std::array<uint8_t,16> raw{};
            if (!read(m,r.rdi,raw)) return fail(14);
            auto [sec,ns] = std::bit_cast<std::array<int64_t,2>>(raw);
            if (sec<0 || ns<0 || ns>=1000000000) return fail(22);
            if (sec || ns) return fail(78); // ENOSYS until scheduler supports delayed wake
            return 0;
        }
        if (p == 13) return 78; // pthread errors are returned directly
        if (p == 16 && int32_t(id)<=0) return id ? fail(22) : 0;
        // Descriptor-based operations cannot target host sockets or files.
        return fail(9);
    }
};
}
