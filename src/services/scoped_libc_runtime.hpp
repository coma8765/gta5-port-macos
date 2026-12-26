#pragma once
#include "services/heap.hpp"
#include "services/scoped_system_extra.hpp"
#include "services/scoped_vsnprintf.hpp"
#include "services/scoped_scan.hpp"
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <set>
#include <string>

namespace ps5::services {
// ps5rs 6122a08e, AnyPS5 7251c7a8 libc (Strings, StringExtensions,
// Formatting, Multibyte, LocaleSupport, StandardExceptions, StdioExtras).
inline constexpr std::array<std::string_view,36> libc_runtime_nids{
    "O4L+0oCN9zA", // _FSinh
    "vZkmJmvqueY", // _Lockfilelock
    "0x7rx8TKy2Y", // _Unlockfilelock
    "jAO1IJKMhE4", // _ZNSt12bad_weak_ptrD1Ev
    "oe9tS0VztYk", // _ZNSt13runtime_errorD2Ev
    "hEQ2Yi4PJXA", // _ZNSt6locale16_GetgloballocaleEv
    "QW2jL1J5rwY", // _ZNSt6locale5facet9_RegisterEv
    "hqi8yMOCmG0", // _ZNSt8_LocinfoC1EPKc
    "p6LrHjIQMdk", // _ZNSt8_LocinfoD1Ev
    "N2f485TmJms", // _ZNSt8ios_base7failureD1Ev
    "P8F2oavZXtY", // _ZNSt8ios_baseD2Ev
    "bRujIheWlB0", // _ZSt14_Throw_C_errori
    "V23qt24VPVs", // _ZSt17iostream_categoryv
    "Q1BL70XVV0o", // _ZSt18uncaught_exceptionv
    "vYWK2Pz8vGE", // _ZSt7_FiopenPKcNSt5_IosbIiE9_OpenmodeEi
    "bZx+FFSlkUM", // _ZdlPvSt11align_val_t
    "nwujzxOPXzQ", // _ZdlPvmSt11align_val_t
    "3yxLpdKD0RA", // _ZnwmSt11align_val_t
    "3cUUypQzMiI", // __cxa_begin_catch
    "hMAe+TWS9mQ", // __dynamic_cast
    "SRI6S9B+-a4", // atof
    "NesIgTmfF0Q", // bsearch
    "fffwELXNVFA", // fprintf
    "aZK8lNei-Qw", // fputc
    "gkWgn0p1AfU", // freopen
    "npLpPTaSuHg", // fscanf
    "m5wN+SwZOR4", // putchar
    "QMFyLoqNxIg", // setvbuf
    "jMB7EFyu30Y", // sincos
    "1Pk0qZQGeWo", // sscanf
    "2vDqwBlpF-o", // strtod
    "oVkZ8W8-Q8A", // strtok
    "-LFO7jhD5CE", // ungetc
    "pDBDcY6uLSA", // vfprintf
    "jbz9I9vkqkk", // vsprintf
    "sOOMlZoy1pg", // wcsrtombs
};

class ScopedLibcRuntime {
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    std::map<uint64_t,uint64_t> cursor, aligned;
    struct Lock { uint64_t owner, depth; };
    std::map<uint64_t, Lock> locks;
    std::set<uint64_t> facets;

    static void require(bool ok) {
        if (!ok) throw std::runtime_error("invalid_libc_runtime_memory");
    }
    static std::string string(Memory& m, uint64_t at) {
        std::string s;
        for (unsigned i = 0; i < 65536; ++i) {
            char c{};
            require(at <= UINT64_MAX-i && scoped_io::get(m, at+i, c));
            if (!c) return s;
            s += c;
        }
        throw std::runtime_error("libc_string_limit");
    }
    // Read only a possible C-locale subject sequence and its required
    // lookahead. strtod below decides conversion and the exact end pointer,
    // including rollback for incomplete prefixes and exponents.
    static std::string number_prefix(Memory& m, uint64_t at) {
        std::string s;
        char c{};
        auto next = [&] {
            require(at <= UINT64_MAX - s.size() && scoped_io::get(m, at + s.size(), c));
        };
        auto append = [&] {
            if (s.size() >= 65535) throw std::runtime_error("libc_string_limit");
            s += c;
        };
        auto take = [&] { append(); next(); };
        auto sign = [&] { if (c == '+' || c == '-') take(); };
        next();
        while (c == ' ' || (c >= '\t' && c <= '\r')) take();
        sign();
        if ((c | 32) == 'i' || (c | 32) == 'n') {
            const bool nan = (c | 32) == 'n';
            const std::string_view word = nan ? "nan" : "infinity";
            for (size_t i = 0; i < word.size(); ++i) {
                if ((c | 32) != word[i]) return s;
                if (!nan && i + 1 == word.size()) { append(); return s; }
                take();
            }
            // The host accepts arbitrary payload bytes up to a closing ')'.
            if (c == '(') {
                do { take(); } while (c && c != ')');
                if (c == ')') append();
            }
            return s;
        }
        bool hex = false, digits = false;
        if (c == '0') {
            take();
            hex = (c | 32) == 'x';
            if (hex) take();
            digits = !hex;
        }
        auto decimal = [&] { return c >= '0' && c <= '9'; };
        auto mantissa = [&] {
            while (decimal() || (hex && (c | 32) >= 'a' && (c | 32) <= 'f')) {
                digits = true;
                take();
            }
        };
        mantissa();
        if (c == '.') { take(); mantissa(); }
        if (digits && (c | 32) == (hex ? 'p' : 'e')) {
            take();
            sign();
            while (decimal()) take();
        }
        return s;
    }
    uint64_t tokenize(Memory& m, const Regs& r) {
        const auto delim = string(m,r.rsi);
        auto at = r.rdi;
        if (!at) {
            auto it = cursor.find(r.fs);
            if (it == cursor.end()) return 0;
            at = it->second;
        }
        // Stop at the first token boundary. Copying the suffix on every
        // call both probes unrelated guest pages and takes quadratic time.
        std::array<bool,256> separator{};
        for (unsigned char c : delim) separator[c] = true;
        uint64_t start{};
        for (unsigned i=0; i<65536; ++i) {
            uint8_t c{};
            require(at <= UINT64_MAX-i && scoped_io::get(m,at+i,c));
            if (!c) { cursor.erase(r.fs); return start; }
            if (!separator[c]) {
                if (!start) start = at+i;
            } else if (start) {
                require(at+i != UINT64_MAX);
                auto [it, inserted] = cursor.try_emplace(r.fs);
                if (!scoped_io::put(m,at+i,uint8_t{})) {
                    if (inserted) cursor.erase(it);
                    throw std::runtime_error("invalid_libc_runtime_memory");
                }
                it->second = at+i+1;
                return start;
            }
        }
        throw std::runtime_error("libc_string_limit");
    }
    static uint64_t convert(Memory& m, const Regs& r) {
        uint64_t p{};
        require(scoped_io::get(m,r.rsi,p));
        std::string text;
        for (unsigned i=0; i<65536; ++i) {
            uint16_t u{};
            require(scoped_io::get(m,p,u));
            // Guest wcsrtombs encodes individual 16-bit units, including surrogates.
            const unsigned n = u < 128 ? 1 : u < 2048 ? 2 : 3;
            if (r.rdi && n > r.rdx - text.size()) break;
            if (!u) { p=0; break; }
            if (n==3) text += char(0xe0 | (u>>12));
            if (n>1) text += char((n==2 ? 0xc0 : 0x80) | ((u>>6)&63));
            text += char(n==1 ? u : 0x80 | (u&63));
            if (i==65535 || p>UINT64_MAX-2) throw std::runtime_error("libc_string_limit");
            p+=2;
        }
        if (r.rdi) {
            const auto n = text.size() + !p;
            require(scoped_io::writable<uint64_t>(m,r.rsi) && r.rdi <= UINT64_MAX-n);
            require(!n || r.rdi+n <= r.rsi || (r.rdi >= r.rsi && r.rdi-r.rsi >= 8));
            if (n) require(m.write(r.rdi,{reinterpret_cast<const uint8_t*>(text.c_str()),n}) == cpu::CopyResult::ok);
            require(scoped_io::put(m,r.rsi,p));
        }
        return text.size();
    }
public:
    template<class A> void checkpoint(A& ar) { ar(cursor,aligned,locks,facets); }
    static float scaled_sinh(float x, float y) {
        if (std::isnan(x)) return x;
        if (std::isnan(y)) return y;
        if (std::isfinite(x) && y==0) return x*y;
        return float(std::sinh(double(x))*y);
    }
    static double number(Memory& m, const Regs& r, bool endptr) {
        auto s = number_prefix(m,r.rdi);
        char* end{};
        // A guest overflow must not leak ERANGE into the host caller.
        const int saved = errno;
        const auto d = std::strtod(s.c_str(),&end);
        errno = saved;
        if (endptr && r.rsi) require(scoped_io::put(m,r.rsi,r.rdi+uint64_t(end-s.c_str())));
        return d;
    }
    static void trig(Memory& m, const Regs& r, double x) {
        using namespace scoped_io;
        require(writable<double>(m,r.rdi) && writable<double>(m,r.rsi));
        require(put(m,r.rdi,std::sin(x)) && put(m,r.rsi,std::cos(x)));
    }
    // Standard streams discard output. Use the existing format decoder
    // with zero output capacity to compute the return count.
    uint64_t dispatch(std::string_view nid, Memory& m, const Regs& r, Heap& heap,
                      uint64_t console, bool stream) {
        using namespace scoped_io;
        const auto& [fsinh, lock, unlock, weak, runtime, global, facet, loc, endloc, failure,
            ios, raise, category, uncaught, open, del, sized_del, create, caught, cast, atof_id,
            search, print, putc_id, reopen, scan, character, buffer, trig_id, sscanf_id, strtod_id,
            token, unget, vprint, vsprint, wide] = libc_runtime_nids;
        if (nid==token) return tokenize(m,r);
        if (nid==wide) return convert(m,r);
        if (nid==sscanf_id) return scoped_sscanf(m,r);
        if (nid==endloc) require(r.rdi != 0);
        if (nid==weak || nid==endloc) return r.rax;
        if (nid==uncaught) return 0; // no guest unwinder is active
        if (nid==raise) throw std::runtime_error("guest_throw_c_error");
        if (nid==caught) throw std::runtime_error("unsupported_guest_begin_catch");
        if (nid==global) throw std::runtime_error("unsupported_guest_classic_locale");
        if (nid==category) throw std::runtime_error("unsupported_guest_iostream_category");
        if (nid==ios) throw std::runtime_error("unsupported_ios_base_cleanup");
        if (nid==cast) {
            if (!r.rdi || (r.rsi && r.rsi==r.rdx)) return r.rdi;
            throw std::runtime_error("unsupported_guest_rtti_cast");
        }
        if (nid==runtime || nid==failure) {
            uint64_t message{};
            require(r.rdi && r.rdi<=UINT64_MAX-8 && get(m,r.rdi+8,message));
            if (message) throw std::runtime_error("unsupported_exception_message_release");
            return r.rax;
        }
        if (nid==loc) {
            if (string(m,r.rsi)!="C") throw std::runtime_error("unsupported_guest_locale");
            require(put(m,r.rdi,std::array<uint8_t,64>{}));
            return r.rax;
        }
        if (nid==facet) {
            uint64_t table{};
            require(get(m,r.rdi,table) && table);
            if (facets.size()>=1024 || !facets.insert(r.rdi).second)
                throw std::runtime_error("invalid_locale_facet");
            return r.rax;
        }
        if (nid==create) {
            const auto a=r.rsi, size=std::max<uint64_t>(1,r.rdi);
            if (!std::has_single_bit(a) || a > Heap::capacity || size > Heap::capacity-(a-1))
                throw std::runtime_error("invalid_aligned_new");
            const auto base=heap.malloc(size+a-1);
            if (!base) throw std::runtime_error("aligned_new_exhausted");
            const auto result=(base+a-1)&~(a-1);
            if (!aligned.emplace(result,base).second) {
                heap.free(base);
                throw std::runtime_error("aligned_heap_collision");
            }
            return result;
        }
        if (nid==del || nid==sized_del) {
            if (!r.rdi) return r.rax;
            const auto it=aligned.find(r.rdi);
            if (it==aligned.end()) throw std::runtime_error("invalid_aligned_delete");
            heap.free(it->second);
            aligned.erase(it);
            return r.rax;
        }
        if (nid==search) {
            if (!r.rdx) return 0;
            throw std::runtime_error("unsupported_bsearch_guest_comparator");
        }
        if (nid==open || nid==reopen) return 0; // no writable/rebound streams
        if (nid==lock || nid==unlock) {
            if (!r.rdi || (!stream && r.rdi!=console)) throw std::runtime_error("invalid_guest_stream");
            if (nid==lock) {
                auto& l=locks[r.rdi];
                if (l.depth && l.owner!=r.fs) throw std::runtime_error("scoped_lock_wait");
                if (l.depth==UINT64_MAX) throw std::runtime_error("stream_lock_limit");
                l.owner=r.fs;
                ++l.depth;
            } else {
                auto it=locks.find(r.rdi);
                if (it==locks.end() || it->second.owner!=r.fs) throw std::runtime_error("stream_lock_owner");
                if (!--it->second.depth) locks.erase(it);
            }
            return r.rax;
        }
        if (nid==character || (nid==putc_id && console && r.rsi==console)) return uint8_t(r.rdi);
        if (nid==buffer) return ((console && r.rdi==console)||stream) && uint32_t(r.rdx)<=2 ? 0 : UINT32_MAX;
        if (nid==putc_id || nid==unget || nid==scan) return UINT32_MAX;
        if (nid==print || nid==vprint || nid==vsprint) {
            if (nid!=vsprint && (!console || r.rdi!=console)) return UINT32_MAX;
            auto args=r;
            args.rsi = nid==vsprint ? 4097 : 0;
            args.rdx = r.rsi;
            args.rcx = r.rdx;
            if (nid==print) args=r;
            if (nid==print) return scoped_format(m,args,FormatSource::discard);
            return scoped_format(m,args,FormatSource::va_list);
        }
        throw std::runtime_error("unsupported_libc_runtime");
    }
};
}
