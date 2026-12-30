#pragma once

#include "ps5/cpu.hpp"
#include "services/scoped_http2.hpp"

#include <array>
#include <bit>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <string>
#include <vector>

namespace ps5::services {
// libSceNet.txt PoolCreate/PoolDestroy, libSceSsl.txt Init/Term,
// libSceHttp.txt Init/Term/CreateTemplate/DeleteTemplate.
inline constexpr std::array<std::string_view, 24> scoped_web_nids{
    "dgJBaeJnGpo", "K7RlrTkI-mw", "hdpVEUDFW3s", "0K1yQ6Lv-Yc",
    "A9cVMUtEp4Y", "Ik-KpLTlf7Q", "0gYjPTR-6cY", "4I8vEpuEhZ8", "3JCe3lCbQ8A", "YiBUtz-pGkc",
    "+o9816YQhqQ", "bEvXpcEk200", "sk54bi6FtYM", "9X9+cneTGUU",
    "WV1GwM32NgY", "fIATVMo4Y1w", "MsaFhR+lPE4", "KJdPcOGmK58", "NNVf18SlbT8",
    "fY3QqeNkF8k", "hOnIlcGrO6g", "lxtHJMwBsaU", "PmyrbbJSFz0", "AAj9X+4aGYA"
};
// ps5rs 6122a08e libSceSsl.txt. The scoped service never opens an SSL
// connection, imports a trust store or issues guest certificate handles.
inline constexpr std::array<std::string_view, 10> scoped_ssl_nids{
    "-PoIzr3PEk0", "TDfQqO-gMbY", "qIvLs0gYxi0", "7whYpYfHP74", "dQReuBX9sD8",
    "RwXD8grHZHM", "R1ePzopYPYM", "7RBSTKGrmDA", "DOwXL+FQMEY", "kLB5aGoUJXg"
};

// AnyPS5 7251c7a8 core/libs/prx/ Export.cpp references:
// libSceNet:677,1578; libSceSsl:748; libSceHttp:226,247,287,415.
// Keep the requested budgets for statistics. No host pools or transport.
class ScopedWeb {
    friend class ScopedNetwork;
    struct Parents { uint32_t pool, ssl; };
    friend class ScopedMedia;
    // AnyPS5 7251c7a8 libSceNpWebApi2/Export.cpp. Each request belongs to
    // exactly one user. Erasing a user or library retires all its requests.
    struct Header { std::string name, value; };
    struct Request {
        uint32_t timeout{};
        std::vector<Header> headers;
    };
    struct User {
        uint32_t id{}, next_request = 1;
        std::map<uint64_t, Request> requests;
    };
    struct Library {
        uint64_t pool_size{};
        uint32_t next_user = 1;
        std::set<uint32_t> handles;
        std::map<uint32_t, User> users;
    };
    std::map<uint32_t, Library> libraries;
    uint32_t next_library = 1, next_push = 1;
    std::map<uint32_t, uint32_t> pools;
    std::map<uint32_t, uint64_t> ssl;
    ScopedHttp2 http2;
    std::map<uint32_t, Parents> contexts;
    std::map<uint32_t, uint32_t> templates;
    uint32_t next_pool = 1, next_ssl = 1, next_http = 1;

    // Default NetPool limit is 32. Other limits are scoped host budgets.
    static constexpr size_t context_limit = 32, template_limit = 128;
    static constexpr uint32_t before_init = 0x80431001, bad_id = 0x80431100,
        bad_value = 0x804311fe, exhausted = 0x80431022;

    // AnyPS5 7251c7a8 libSceSsl/{Export.cpp,SslTypes.hpp}. Empty contexts
    // have no in-use storage, authorities, peer certificates or names.
    uint32_t ssl_query(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) const {
        constexpr uint32_t invalid = 0x8095f007, bad_context = 0x8095f006,
                           not_found = 0x8095f004, bad_argument = 0x8095177a;
        const auto& [stats, ca, release, issuer, subject, free_name, count, entry, serial, pem] = scoped_ssl_nids;
        const auto ctx = ssl.find(uint32_t(r.rdi));
        if (nid == stats) {
            // The ABI also zeroes the full 32-byte result for a stale ID.
            std::array<uint64_t, 4> out{};
            if (ctx != ssl.end()) out[0] = ctx->second;
            if (!scoped_io::put(m, r.rsi, out)) return invalid;
            return ctx == ssl.end() ? bad_context : 0;
        }
        using Authorities = std::array<uint64_t, 3>;
        if (nid == release) {
            // Release clears the descriptor even after term. Never follow
            // its embedded pointers or release a caller-supplied address.
            Authorities descriptor{};
            return scoped_io::get(m, r.rsi, descriptor) && scoped_io::put(m, r.rsi, Authorities{})
                ? 0 : bad_argument;
        }
        if (nid == issuer || nid == subject) return 0; // null pointer, no peer
        if (nid == pem && (!r.rsi || !r.rcx)) return invalid;
        if (ctx == ssl.end()) return bad_context;
        if (nid == ca) return scoped_io::put(m, r.rsi, Authorities{}) ? not_found : invalid;
        // FreeSslCertName accepts any non-null token for a valid context.
        if (nid == free_name) return r.rsi ? 0 : invalid;
        if (nid == count || nid == entry || nid == serial || nid == pem) return invalid;
        throw std::runtime_error("unsupported_ssl_query");
    }

    // Upstream ignores both strings. Accept null, otherwise check a bounded
    // NUL-terminated guest span without retaining any guest or host pointer.
    static uint32_t string_error(cpu::GuestMemory& memory, uint64_t p, size_t limit) {
        if (!p) return 0;
        std::array<uint8_t, 1> byte{};
        for (size_t i = 0; i < limit; ++i) {
            if (p > UINT64_MAX - i || memory.read(p + i, byte) != cpu::CopyResult::ok) return 14;
            if (!byte[0]) return 0;
        }
        return 63;
    }

public:
    template<class A> void checkpoint(A& ar) {
        ar(libraries, next_library, next_push, pools, ssl, http2, contexts, templates,
           next_pool, next_ssl, next_http);
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory,
                      const cpu::Registers& r, uint64_t errno_address = 0) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [create, destroy, ssl_init, ssl_term, init, term, add, remove, init2, term2,
                     np_init, np_term, np_create, np_delete,
                 handle, drop_handle, filter, drop_filter, push, subscribe,
                 unsubscribe, subscribe_push, unsubscribe_push, start_push] = scoped_web_nids;
        const auto id = uint32_t(r.rdi);
        auto net_error = [&](uint32_t code) {
            if (errno_address && (errno_address > UINT64_MAX - 3 ||
                memory.write(errno_address, std::bit_cast<std::array<uint8_t, 4>>(code)) != cpu::CopyResult::ok))
                throw std::runtime_error("scoped_errno_write_denied");
            return 0x80410100u | code;
        };
        if (nid == create) {
            if (int32_t(r.rsi) <= 0) return net_error(22);
            if (pools.size() >= context_limit || next_pool > INT32_MAX) return net_error(23);
            if (const auto error = string_error(memory, r.rdi, 256)) return net_error(error);
            pools.emplace(next_pool, uint32_t(r.rsi));
            return next_pool++;
        }
        if (nid == destroy) return pools.erase(id) ? 0 : net_error(9);
        if (nid == ssl_init) {
            if (!r.rdi) return 0x80020016;
            if (ssl.size() >= context_limit || next_ssl > INT32_MAX) return 0x809517d5;
            ssl.emplace(next_ssl, r.rdi);
            return next_ssl++;
        }
        if (nid == ssl_term) return ssl.erase(id) ? 0 : 0x8095f006;
        if (std::ranges::count(scoped_ssl_nids, nid)) return ssl_query(nid, memory, r);
        if (nid == init2) return http2.init(r, ssl.contains(uint32_t(r.rsi)));
        if (nid == term2) return http2.term(id);
        if (std::ranges::count(scoped_http2_nids, nid)) return http2.dispatch(nid, memory, r);
        // AnyPS5 7251c7a8 libSceNpWebApi2/Export.cpp. Library and user
        // slots start at one. Only user handles carry a parent in bits 16..30.
        constexpr uint32_t invalid_context = 0x80553404;
        if (nid == np_init) {
            if (libraries.size() >= context_limit) return invalid_context;
            for (;;) {
                const auto slot = next_library;
                next_library = slot == 0x7fff ? 1 : slot + 1;
                auto [entry, inserted] = libraries.try_emplace(slot);
                if (inserted) {
                    entry->second.pool_size = r.rsi;
                    return slot;
                }
            }
        }
        if (nid == np_term) return libraries.erase(id) ? 0 : invalid_context;
        if (nid == np_create) {
            if (!id || id >= 0x8000) return 0x80553403;
            const auto user = uint32_t(r.rsi);
            if (user == UINT32_MAX) return 0x80553402;
            auto it = libraries.find(id);
            if (it == libraries.end()) return invalid_context;
            auto& lib = it->second;
            for (const auto& entry : lib.users)
                if (entry.second.id == user) return 0x8055340a;
            if (lib.users.size() >= context_limit) return 0x80553402;
            for (;;) {
                const auto slot = lib.next_user;
                lib.next_user = slot == 0xffff ? 1 : slot + 1;
                const auto handle = (id << 16) | slot;
                if (lib.users.emplace(handle, User{user, 1, {}}).second) return handle;
            }
        }
        if (nid == np_delete) {
            auto it = libraries.find(id >> 16);
            if (it == libraries.end()) return invalid_context;
            return it->second.users.erase(id) ? 0 : 0x80553405;
        }
        // Offline push subscriptions allocate IDs only. Guest callbacks and
        // filter pointers are never retained or invoked.
        if (nid == handle || nid == drop_handle) {
            auto it = libraries.find(id);
            if (it == libraries.end()) return invalid_context;
            auto& handles = it->second.handles;
            if (nid == drop_handle) return handles.erase(uint32_t(r.rsi)) ? 0 : 0x8055340d;
            if (handles.size() >= context_limit || next_push > INT32_MAX) return invalid_context;
            handles.insert(next_push);
            return next_push++;
        }
        if (nid == filter || nid == subscribe || nid == subscribe_push) {
            if (nid != filter && !r.rdx) return 0x80553402;
            if (next_push > INT32_MAX) return invalid_context;
            return next_push++;
        }
        if (nid == drop_filter || nid == unsubscribe || nid == unsubscribe_push) return 0;
        if (nid == push) return r.rsi ? 0x80553406 : 0x80553402;
        if (nid == start_push) {
            std::array<uint8_t, 37> context{};
            if (!r.rsi || r.rsi > UINT64_MAX - 36 ||
                memory.read(r.rsi, context) != cpu::CopyResult::ok) return 0x80553402;
            return 0;
        }
        if (nid == init) {
            // The scoped subset requires live parent IDs. Sizes are metadata
            // only, so a guest-supplied size can never drive host allocation.
            const auto ssl_id = uint32_t(r.rsi);
            if (!pools.contains(id) || !ssl.contains(ssl_id)) return bad_id;
            if (contexts.size() >= context_limit || next_http > INT32_MAX) return exhausted;
            contexts.emplace(next_http, Parents{id, ssl_id});
            return next_http++;
        }
        if (nid == term) {
            if (contexts.empty()) return before_init;
            if (!contexts.erase(id)) return bad_id;
            std::erase_if(templates, [id](const auto& item) { return item.second == id; });
            return 0;
        }
        if (nid == add) {
            if (contexts.empty()) return before_init;
            const auto it = contexts.find(id);
            if (it == contexts.end() || !pools.contains(it->second.pool) || !ssl.contains(it->second.ssl))
                return bad_id;
            if (templates.size() >= template_limit || next_http > INT32_MAX) return exhausted;
            if (string_error(memory, r.rsi, 4096)) return bad_value;
            templates.emplace(next_http, id);
            return next_http++;
        }
        if (nid == remove) return templates.erase(id) ? 0 : bad_id;
        throw std::runtime_error("unsupported_scoped_web");
    }
};
}
