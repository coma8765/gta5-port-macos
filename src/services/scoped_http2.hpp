#pragma once

#include "services/scoped_system_extra.hpp"
#include <vector>

namespace ps5::services {
// Both HTTP versions validate uploads without retaining their contents.
inline bool http_body_readable(cpu::GuestMemory& m, uint64_t p, uint64_t size) {
    if (!size) return true;
    if (!p || size > (16u << 20) || p > UINT64_MAX-(size-1)) return false;
    std::array<uint8_t, 4096> bytes;
    while (size) {
        const auto n = std::min<uint64_t>(size, bytes.size() - p % bytes.size());
        if (m.read(p, std::span(bytes).first(n)) != cpu::CopyResult::ok) return false;
        p += n;
        size -= n;
    }
    return true;
}

// ps5rs 6122a08e libSceHttp2.txt. AnyPS5 7251c7a8 libSceHttp2/{Export,
// Transport,Cookies}.cpp and tests/GuestHttp2.cpp (disconnected mode).
inline constexpr std::array<std::string_view, 26> scoped_http2_nids{
    "+wCt7fCijgk", "pDom5-078DA", "mmyOCxQMVYQ", "c8D9qIjo8EY", "otUQuZa-mv0",
    "rbqZig38AT8", "IZ-qjhRqvjk", "9XYJwCf3lEA", "-rdXUi2XW90", "o0DBQpFE13o", "QygCNNmbGss",
    "N4UfjvWJsMw", "O9ync3F-JVI", "5VlQSzXW-SQ", "jrVHsKCXA0g", "nrPfOE8TQu0",
    "jjFahkBPCYs", "-HIO4VT87v8", "izvHhqgDt44", "XPtW45xiLHk", "BJgi0CH7al4",
    "YrWX+DhPHQY", "FSAFOzi0FpM", "bEegosRhgM0", "B37SruheQ5Y", "EWcwMpbr5F8"
};

// Synchronous, session-local HTTP/2. No resolver, network transport, TLS
// engine, guest callback execution or persistent cookies.
class ScopedHttp2 {
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    static constexpr uint32_t bad_id = 0x817b1100, invalid = 0x817b11fe, bad_address = 0x817b1225,
                              unavailable = 0x817b1065, disconnected = 0x80431063, aborted = 0x817b1080;
    enum class Kind : uint8_t { context, templ, request, cookies };
    struct Settings {
        // Only header names are needed for replace/append. Discard private
        // header values, request bodies and URLs after input validation.
        std::vector<std::string> names;
        std::array<uint64_t, 2> redirect{}, ssl{};
        uint64_t length{};
        uint32_t box{}, flags = 0x3d, connect = 30000000, recv = 120000000, send = 120000000;
        bool auth = true, no_length{};
    };
    struct Handle {
        Kind kind{};
        uint32_t context{}, parent{};
        uint64_t pool{};
        Settings settings{};
        bool cancelled{};
        uint32_t result{};
    };
    std::map<uint32_t, Handle> handles;
    uint32_t next = 1;

    Handle* find(uint32_t id, Kind kind) {
        auto it = handles.find(id);
        return it == handles.end() || it->second.kind != kind ? nullptr : &it->second;
    }
    uint32_t add(Handle h) {
        // Preserve the scoped 32-context budget and never recycle stale IDs.
        if (h.kind == Kind::context && std::ranges::count_if(handles, [](const auto& e) {
                return e.second.kind == Kind::context;
            }) >= 32) throw std::runtime_error("scoped_http2_context_limit");
        if (handles.size() >= 512 || next > INT32_MAX) throw std::runtime_error("scoped_http2_handle_limit");
        handles.emplace(next, std::move(h));
        return next++;
    }
    static bool text(Memory& m, uint64_t p, size_t limit, std::string& out) {
        out.clear();
        for (size_t i = 0; i < limit; ++i) {
            char c{};
            if (p > UINT64_MAX-i || !scoped_io::get(m, p+i, c)) return false;
            if (!c) return true;
            if (c == '\r' || c == '\n') return false;
            out.push_back(c);
        }
        return false;
    }
    static uint32_t header(Handle* h, Memory& m, const Regs& r) {
        const auto mode = uint32_t(r.rcx);
        std::string key, value;
        if (mode > 1 || (r.rsi && !text(m, r.rsi, 256, key))) return invalid;
        for (auto& c : key) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (key == "connection") return 0x804311fe; // distinct HTTP error
        if (!h) return bad_id;
        if (h->result || h->cancelled || key.empty() || key.find_first_of(" \t:") != key.npos) return invalid;
        auto& names = h->settings.names;
        // GuestHttp2Options.cpp:106-108. Replacing with a null value
        // removes the previous field even though the call reports invalid.
        if (!r.rdx) {
            if (!mode) std::erase(names, key);
            return invalid;
        }
        if (!text(m, r.rdx, 8192, value)) return invalid;
        if (key == "proxy-connection" || key == "keep-alive" || key == "upgrade" ||
            key == "transfer-encoding" || key == "content-length" || (key == "te" && value != "trailers") ||
            (key == "host" && (value.empty() || value.find_first_of(" \t") != value.npos))) return invalid;
        if (!mode) std::erase(names, key);
        if (names.size() >= 64) return invalid;
        names.push_back(std::move(key));
        return 0;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(handles, next); }

    uint32_t init(const Regs& r, bool valid_ssl) {
        if (int32_t(r.rcx) <= 0) return invalid;
        if (!valid_ssl) return 0x8095f006;
        return add({.kind=Kind::context, .context=next, .pool=r.rdx});
    }
    uint32_t term(uint32_t id) {
        if (!find(id, Kind::context)) return bad_id;
        std::erase_if(handles, [id](const auto& e) { return e.second.context == id; });
        return 0;
    }

    uint32_t dispatch(std::string_view nid, Memory& m, const Regs& r) {
        const auto& [create, drop, request, remove, stats, send, abort, status, headers, length, read,
                     box, delete_box, flush, set_box, add_header, auth, connect, recv, timeout, redirect,
                     ssl, set_length, no_length, disable, enable] = scoped_http2_nids;
        const auto id = uint32_t(r.rdi), arg = uint32_t(r.rsi);
        if (nid == box) {
            if (r.rdi < 0x10000 || r.rdi > UINT64_MAX-0x3fff) return 0x817b121d;
            return add({.kind=Kind::cookies, .pool=r.rdi});
        }
        // Flush is idempotent even for an absent box. Offline boxes are empty.
        if (nid == flush) return 0;
        if (nid == delete_box) {
            if (!find(id, Kind::cookies)) return bad_id;
            handles.erase(id);
            return 0;
        }
        if (nid == stats) {
            const auto* ctx = find(id, Kind::context);
            // The ABI zeroes all 32 bytes even when the ID is invalid.
            if (!scoped_io::put(m, r.rsi, std::array<uint64_t, 4>{ctx ? ctx->pool : 0})) return bad_address;
            return ctx ? 0 : bad_id;
        }
        if (nid == create || nid == request) {
            const bool tmpl = nid == create;
            const auto* parent = find(id, tmpl ? Kind::context : Kind::templ);
            if (!parent) return bad_id;
            std::string input;
            if (tmpl) {
                if (uint32_t(r.rdx)-1 >= 3 || uint32_t(r.rcx) > 1 ||
                    (r.rsi && !text(m, r.rsi, 4096, input))) return invalid;
            } else if (!text(m, r.rsi, 64, input) || input.empty() ||
                       !text(m, r.rdx, 8192, input) || input.empty()) return invalid;
            Handle child{tmpl ? Kind::templ : Kind::request, parent->context, id, 0, parent->settings};
            if (!tmpl) child.settings.length = r.rcx;
            return add(std::move(child));
        }
        if (nid == drop) {
            if (!find(id, Kind::templ)) return bad_id;
            std::erase_if(handles, [id](const auto& e) { return e.first == id || e.second.parent == id; });
            return 0;
        }
        auto* h = find(id, Kind::request);
        if (nid == remove || nid == send || nid == abort || nid == status || nid == headers ||
            nid == length || nid == read) {
            if (!h) return bad_id;
            if (nid == remove) { handles.erase(id); return 0; }
            if (nid == abort) { h->cancelled = true; return 0; }
            if (nid == send) {
                if (h->result) return h->result;
                if (!http_body_readable(m, r.rsi, r.rdx)) return invalid;
                // Synchronous failure is terminal. A later abort cannot
                // change a completed send, and retries never reread a body.
                h->result = h->cancelled ? aborted : disconnected;
                return h->result;
            }
            if (!h->result || nid == length || nid == read) return unavailable;
            if (nid == headers) return h->result;
            return scoped_io::put(m, r.rsi, uint32_t{}) ? 0 : bad_address;
        }
        if (!h) h = find(id, Kind::templ);
        if (nid == add_header) return header(h, m, r);
        if (nid == enable || nid == disable) {
            if (arg & ~0x3du) return invalid;
            if (!h) h = find(id, Kind::context);
        }
        if (!h) return bad_id;
        if (h->result || h->cancelled) return invalid;
        auto& s = h->settings;
        if (nid == set_box) {
            if (arg && !find(arg, Kind::cookies)) return bad_id;
            s.box = arg;
        } else if (nid == enable) s.flags |= arg;
        else if (nid == disable) s.flags &= ~arg;
        else if (nid == auth) s.auth = arg != 0;
        else if (nid == set_length) { s.length = r.rsi; s.no_length = false; }
        else if (nid == no_length) s.no_length = true;
        else if (nid == redirect) s.redirect = {r.rsi, r.rdx};
        else if (nid == ssl) s.ssl = {r.rsi, r.rdx};
        else if (nid == connect || nid == recv || nid == timeout) {
            if (!arg) return invalid;
            (nid == connect ? s.connect : nid == recv ? s.recv : s.send) = arg;
        } else throw std::runtime_error("unsupported_scoped_http2");
        return 0;
    }
};
}
