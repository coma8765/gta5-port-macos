#pragma once
#include "services/scoped_clock.hpp"
#include "services/scoped_resolver.hpp"
#include "services/scoped_web.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <bit>
#include <charconv>
#include <ctime>
#include <optional>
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
// AnyPS5 7251c7a8 libSceHttp/{Export.cpp,src/HttpErrors.hpp}. Separate
// offers keep the original HTTP slots stable.
inline constexpr std::array<std::string_view, 5> scoped_http_response_nids{
    "1e2BNwI-XzE", // sceHttpSendRequest
    "0a2TBNfE3BU", // sceHttpGetStatusCode
    "P5pdoykPYTk", // sceHttpReadData
    "aCYPMSUIaP8", // sceHttpGetAllResponseHeaders
    "yuO2H2Uvnos", // sceHttpGetResponseContentLength
};
inline constexpr std::array<std::string_view, 16> network_net_nids{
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
    "Rbvt+5Y2iEw", // sceNetNtohs
    "zJGf8xjFnQE", // sceNetSocketAbort
};
inline constexpr std::array<std::string_view, 6> scoped_net_extra_nids{
    "xphrZusl78E", // sceNetGetsockopt
    "PIWqhn9oSxc", // sceNetAccept
    "OXXX4mUk3uk", // sceNetConnect
    "hoOAofhhRvE", // sceNetGetsockname
    "kOj1HiAGE54", // sceNetListen
    "rMyh97BU5pY", // sceNetGetMemoryPoolStats
};
inline constexpr std::array<std::string_view, 3> network_ctl_nids{
    "obuxdTiwkF8", // sceNetCtlGetInfo
    "Z4wwCFiBELQ", // sceNetCtlTerm
    "JO4yuTuMoKI", // sceNetCtlGetNatInfo
};

class ScopedNetwork {
    using Mem = cpu::GuestMemory;
    using Reg = cpu::Registers;
    uint32_t next_poll = 0x4000;
    uint64_t next_http_poll = 0x710000000ull;
    std::set<uint32_t> polls;
    // SceTypes.hpp NetEpollEvent. Only the guest's opaque data survives
    // registration. The resolver supplies the identity and readiness mask.
    struct Event { uint32_t events, reserved; uint64_t ident, data; };
    static_assert(sizeof(Event) == 24);
    std::map<uint64_t, uint32_t> http_polls;
    static constexpr uint32_t pending = 0x80431025, disconnected = 0x80431063, aborted = 0x80431080;
    struct Reply {
        uint32_t status;
        uint64_t headers;
        std::string body;
        size_t offset{};
        std::string block() const {
            return "HTTP/1.1 " + std::to_string(status) + " \r\nContent-Length: " +
                   std::to_string(body.size()) + "\r\n\r\n";
        }
    };
    struct Child {
        uint32_t context;
        bool request;
        uint32_t result = pending;
        std::optional<Reply> reply{};
    };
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
    static uint32_t response(Child& child, std::string_view nid, Mem& m, const Reg& r) {
        constexpr uint32_t invalid = 0x804311fe;
        const auto& [send, status, data, headers, length] = scoped_http_response_nids;
        if (nid == network_http_nids[0]) {
            if (child.result == pending) child.result = aborted;
            return 0;
        }
        if (nid == send) {
            if (child.result != pending) return child.result;
            if (!http_body_readable(m, r.rsi, r.rdx)) return invalid;
            return child.result = child.reply ? 0 : disconnected;
        }
        // Pending, cancelled and disconnected requests never publish data.
        if (child.result) return child.result;
        auto& reply = child.reply.value();
        if (nid == status) return put(m, r.rsi, reply.status) ? 0 : invalid;
        if (nid == data) {
            const auto n = std::min<uint64_t>(r.rdx, reply.body.size() - reply.offset);
            if (!n) return 0;
            if (!write(m, r.rsi, {reinterpret_cast<const uint8_t*>(reply.body.data()+reply.offset), n}))
                return invalid;
            reply.offset += n;
            return uint32_t(n);
        }
        auto pair = [&](auto first, uint64_t second) {
            if (r.rsi <= r.rdx ? r.rdx-r.rsi < sizeof(first) : r.rsi-r.rdx < sizeof(second)) return invalid;
            return scoped_io::writable<decltype(first)>(m, r.rsi) && scoped_io::writable<uint64_t>(m, r.rdx) &&
                   put(m, r.rsi, first) && put(m, r.rdx, second) ? 0u : invalid;
        };
        if (nid == length) return pair(uint32_t{}, reply.body.size()); // known length, independent of cursor
        if (nid == headers) {
            std::string block;
            if (!string(m, reply.headers, block, 128) || block != reply.block()) return invalid;
            auto aliases = [&](uint64_t out) {
                return out < reply.headers ? reply.headers-out < sizeof(uint64_t) : out-reply.headers <= block.size();
            };
            if (aliases(r.rsi) || aliases(r.rdx)) return invalid;
            return pair(reply.headers, block.size()+1); // HTTP/1 includes the trailing NUL
        }
        throw std::runtime_error("unsupported_network_http");
    }
    uint32_t http(std::string_view nid, size_t i, Mem& m, const Reg& r, ScopedWeb& web) {
        constexpr uint32_t invalid = 0x804311fe, bad = 0x80431100, full = 0x80431022;
        const auto id = uint32_t(r.rdi);
        std::erase_if(children, [&](const auto& v){ return !web.contexts.contains(v.second.context); });
        std::erase_if(http_polls, [&](const auto& v){ return !web.contexts.contains(v.second); });
        switch (i) {
        case 1: return 0; // offline header no-op
        case 6: case 7:
            if (children.contains(id) && children.at(id).request == (i == 7)) children.erase(id);
            return 0;
        case 9: return put(m, r.rsi, uint32_t{}) ? 0 : invalid;
        case 12: case 13: return uri(m, r, i == 13);
        }
        if (web.contexts.empty()) return 0x80431001;
        switch (i) {
        case 0: case network_http_nids.size(): {
            auto it = children.find(id);
            if (it == children.end() || !it->second.request) return bad;
            return response(it->second, nid, m, r);
        }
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
    ScopedResolver resolver;

    // Only a host fixture can supply a response and its guest header storage.
    // Normal sessions have no transport and always complete sends offline.
    bool supply_http_response(Mem& m, uint32_t id, uint32_t status, uint64_t headers, std::string_view body) {
        auto it = children.find(id);
        if (it == children.end() || !it->second.request || it->second.result != pending || it->second.reply ||
            status < 100 || status > 599 || body.size() > (1u << 20)) return false;
        Reply reply{status, headers, std::string(body)};
        const auto block = reply.block();
        if (!write(m, headers, {reinterpret_cast<const uint8_t*>(block.c_str()), block.size()+1})) return false;
        it->second.reply = std::move(reply);
        return true;
    }

    template<class A> void checkpoint(A& ar) {
        ar(next_poll, next_http_poll, polls, http_polls, children, resolver);
        for (const auto& [id, child] : children) {
            const auto& reply = child.reply;
            const bool valid_result = child.result == pending || child.result == aborted ||
                                      (reply ? child.result == 0 : child.result == disconnected);
            if (!id || !child.context || !valid_result || (!child.request && (reply || child.result != pending)) ||
                (reply && (!reply->headers || reply->status < 100 || reply->status > 599 ||
                           reply->body.size() > (1u << 20) || reply->offset > reply->body.size() ||
                           (reply->offset && child.result)))) throw std::runtime_error("invalid_http_response");
        }
        for (const auto& [_, lookup] : resolver.active)
            for (const auto& [eid, watch] : lookup.watches)
                if (!polls.contains(eid)) throw std::runtime_error("unknown_resolver_poll");
    }
    uint64_t dispatch(std::string_view nid, Mem& m, const Reg& r, uint64_t error_slot, ScopedWeb& web) {
        if (nid == network_ctl_nids[1]) return r.rax; // void, live session clears registrations
        if (nid == network_ctl_nids[2]) {
            uint32_t size{};
            if (!scoped_io::get(m, r.rdi, size)) return 0x80412107;
            return size == 16 ? 0x80412108 : 0x80412111;
        }
        const uint32_t id = uint32_t(r.rdi);
        if (nid == network_ctl_nids[0])
            return !r.rsi ? 0x80412107 : (id < 1 || id > 21) ? 0x80412106 : 0x80412108;
        auto index = [&](const auto& ids) { return size_t(std::ranges::find(ids, nid)-ids.begin()); };
        // The Net and POSIX tables are disjoint. A known Net call does
        // not need to walk either the HTTP or POSIX table.
        const auto n = index(network_net_nids);
        const bool net = n < network_net_nids.size() || std::ranges::count(scoped_net_extra_nids, nid);
        auto p = network_posix_nids.size();
        if (!net) {
            const auto h = index(network_http_nids);
            if (h < network_http_nids.size() || std::ranges::count(scoped_http_response_nids, nid))
                return http(nid, h, m, r, web);
            p = index(network_posix_nids);
            if (p == network_posix_nids.size()) throw std::runtime_error("unsupported_scoped_network");
        }
        auto fail = [&](uint32_t code) -> uint64_t {
            if (error_slot && !put(m, error_slot, code)) throw std::runtime_error("scoped_errno_write_denied");
            if (net) return n == 8 ? 0u : 0x80410100u | code;
            return p >= 14 && p <= 18 && p != 16 ? UINT64_MAX : UINT32_MAX;
        };
        if (net && n == network_net_nids.size()) {
            if (nid == scoped_net_extra_nids[5]) {
                const auto pool = web.pools.find(id);
                if (pool == web.pools.end()) return fail(9);
                if (!r.rsi) return fail(22);
                // The offline pool reserves a size but has no traffic buffers.
                return put(m, r.rsi, std::array<uint64_t, 3>{pool->second}) ? 0 : fail(14);
            }
            // Accept preflights addrlen before looking up its listener.
            if (nid == scoped_net_extra_nids[1] && r.rsi && !scoped_io::writable<uint32_t>(m, r.rdx))
                return fail(14);
            // Socket creation reports ENETDOWN, so no descriptor is a socket.
            return fail(9);
        }
        if (n == 7) return htons(uint16_t(id));
        if (n == 14) return ntohs(uint16_t(id));
        if (n == 15) return fail(9); // no socket could have been opened offline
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
            // AnyPS5 libSceNet/Export.cpp:3687. Net stops at the first
            // whitespace, even if the following guest page is inaccessible.
            // POSIX inet_pton still requires a NUL-terminated input string.
            std::array<char,256> text;
            size_t len = 0;
            bool whitespace = false;
            for (;; ++len) {
                uint8_t byte{};
                if (len == text.size() || r.rsi > UINT64_MAX-len ||
                    !read(m,r.rsi+len,{&byte,1})) return fail(14);
                if (!byte) break;
                if (net && std::string_view(" \t\r\n\v\f").find(char(byte)) != std::string_view::npos) {
                    whitespace = true;
                    break;
                }
                text[len] = char(byte);
            }
            text[len] = 0;
            if (net) {
                const std::string_view head(text.data(),len);
                const auto colon = head.rfind(':');
                const bool dotted = id == 28 && colon != head.npos && head.find('.',colon) != head.npos;
                if (id == 28 && !dotted && whitespace) return 0;
                if (id == 2 || dotted) {
                    const auto start = dotted ? colon+1 : 0;
                    for (size_t i=start; i+1<len; ++i)
                        if (text[i]=='0' && (i==start || text[i-1]=='.') &&
                            text[i+1]>='0' && text[i+1]<='9') return 0;
                    if (dotted && inet_pton(AF_INET,text.data()+start,bytes.data()) != 1) return 0;
                }
            }
            if (inet_pton(af,text.data(),bytes.data()) != 1) return 0;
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
        if (n == 3) {
            if (!polls.erase(id)) return fail(9);
            for (auto& [_, lookup] : resolver.active) lookup.watches.erase(id);
            return 0;
        }
        if (n == 4) {
            if (!r.rsi || int32_t(r.rdx)<=0) return fail(22);
            if (!polls.contains(id)) return fail(9);
            // Each poll observes a completion once. A failed output copy
            // leaves that event pending for retry, even after a partial batch.
            uint32_t count = 0;
            for (auto& [rid, lookup] : resolver.active) {
                auto it = lookup.watches.find(id);
                if (it == lookup.watches.end()) continue;
                auto& watch = it->second;
                if (!(watch.mask & 1) || watch.reported == lookup.completions) continue;
                const auto offset = sizeof(Event) * count;
                const uint32_t flags = 0x10001u | (lookup.hangup ? 0x10u : 0); // DESCID | IN | optional HUP
                if (r.rsi > UINT64_MAX - offset || !put(m, r.rsi + offset, Event{flags, 0, rid, watch.data}))
                    return count ? count : fail(14);
                watch.reported = lookup.completions;
                if (++count == uint32_t(r.rdx)) break;
            }
            return count;
        }
        if (n == 1) {
            const auto op = uint32_t(r.rsi);
            if (op-1 >= 3) return fail(22);
            if (op != 3) {
                if (!r.rcx) return fail(22);
                uint32_t mask{};
                if (!scoped_io::get(m, r.rcx, mask)) return fail(14);
                if (!mask) return fail(22);
            }
            const auto target = resolver.active.find(uint32_t(r.rdx));
            if (!polls.contains(id) || target == resolver.active.end()) return fail(9);
            auto& watches = target->second.watches;
            if (op == 3) return watches.erase(id) ? 0 : fail(2);
            const bool exists = watches.contains(id);
            if (op == 1 && exists) return fail(48);
            if (op == 2 && !exists) return fail(2);
            Event event{};
            if (!scoped_io::get(m, r.rcx, event)) return fail(14);
            auto& watch = watches[id];
            watch.mask = event.events;
            watch.data = event.data;
            return 0;
        }
        if (n == 13 || p == 21) {
            const uint32_t family = net ? uint32_t(r.rsi) : id;
            const uint32_t type = uint32_t(net ? r.rdx : r.rsi);
            if (family != 2 && family != 28) return fail(47);
            if (type != 1 && type != 2 && type != 3 && !(net && (type==6 || type==10))) return fail(43);
            return fail(50); // ENETDOWN
        }
        if (p == 2) {
            std::array<int64_t,2> now{};
            if (auto error = read_scoped_clock(id, now)) return fail(error);
            return put(m,r.rsi,now) ? 0 : fail(14);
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
        if (p == 16) {
            // AnyPS5 Socket.cpp SelectDescriptors and SocketPoll.hpp SelectSetBytes.
            // The offline console accepts writes to stdout and stderr immediately.
            std::array<uint8_t, 16> timeout{};
            if (r.r8 && !read(m, r.r8, timeout)) return fail(14);
            const auto [sec, usec] = std::bit_cast<std::array<int64_t, 2>>(timeout);
            if (int32_t(id) < 0 || sec < 0 || usec < 0 || usec >= 1000000) return fail(22);
            if (id > 1024) return fail(78); // extended sets unsupported
            const std::array<uint64_t, 3> pointers{r.rsi, r.rdx, r.rcx};
            const size_t bytes = ((id + 63) / 64) * 8;
            std::array<uint8_t, 128> bits{};
            uint8_t writable = 0;
            for (size_t i = 0; bytes && i < pointers.size(); ++i) {
                if (!pointers[i]) continue;
                if (!read(m, pointers[i], std::span(bits).first(bytes))) return fail(14);
                const size_t used = (id + 7) / 8;
                if (id % 8) bits[used - 1] &= uint8_t((1u << (id % 8)) - 1);
                if ((bits[0] & ~7u) || std::any_of(bits.begin() + 1, bits.begin() + used,
                                                  [](uint8_t b) { return b != 0; })) return fail(9);
                if (i == 1) writable = bits[0] & 6;
            }
            // Waiting requires scheduler integration. Never consume a delay here.
            if (!writable && (!r.r8 || sec || usec)) return fail(78);
            bits.fill(0);
            for (size_t i = 0; bytes && i < pointers.size(); ++i) {
                bits[0] = i == 1 ? writable : 0;
                if (pointers[i] && !write(m, pointers[i], std::span(bits).first(bytes))) return fail(14);
            }
            return std::popcount(writable);
        }
        // Descriptor-based operations cannot target host sockets or files.
        return fail(9);
    }
};
}
