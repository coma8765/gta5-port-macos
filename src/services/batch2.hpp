#pragma once
#include "ps5/cpu.hpp"
#include "services/scoped_time.hpp"
#include "services/guest_files.hpp"
#include "services/scoped_numbers.hpp"
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <string_view>
#include <vector>
#if defined(__APPLE__)
#include <CommonCrypto/CommonRandom.h>
#endif

namespace ps5::services {
// ps5rs 6122a08e libc.txt. ABI references below are relative to
// AnyPS5 7251c7a8 core/libs/prx/libc. Existing terminal NIDs stay with
// scoped_libc_extra and native_libc. No host FILE*, object or TLS pointers.
struct Batch2 {
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    using Id = std::string_view;
    static constexpr size_t limit = 1 << 20;
    static constexpr Id thread_exit_nid = "BKSCW2bCACA";
    template<class A> void checkpoint(A&) {}

    static bool accepts(Id module, Id library, Id nid) noexcept {
        if (module != "libc.prx" || library != "libc" || nid.size() != 11) return false;
        static constexpr Id ids[] = {
            "CjQROLB88a4", // __signbitf
            "QaTrhMKUT18", // nexttowardf
            "3m2ro+Di+Ck", // nextafterf
            "Nmtr628eA3A", // _ZSt14_Random_devicev
            "HNnWdT43ues", // swscanf
            thread_exit_nid, // __cxa_thread_atexit
            "RePA3bDBJqo", // erff
            "q0F6yS-rCms", // strcspn
            "YNzNkJzYqEg", // strncpy_s
            "5Xa2ACNECdo", // strcpy_s
            "NFLs+dRJGNg", // memcpy_s
            "xENtRue8dpI", // strtof
            "Uq5K8tl8I9U", // _ZNSt6locale7classicEv
            "enqPGLfmVNU", // strtok_r
            "5bBacGLyLOs", // gmtime_s
            "fiiNDnNBKVY", // localtime_s
            "Av3zjWi64Kw", // strftime
            "24m4Z4bUaoY", // sscanf_s
            "K+gcnFFJKVc", // strcat_s
            "kDZvoVssCgQ", // strpbrk
            "QxqK-IdpumU", // _Getpmbstate
            "zS94yyJRSUs", // _Getpwcstate
            "-9SIhUr4Iuo", // _Mbtowcx
            "stv1S3BKfgw", // _Wctombx
            "-VVn74ZyhEs", // difftime
            "NU-T4QowTNA", // _ZSt18_Xinvalid_argumentPKc
            "3QIPIh-GDjw", // rewind
            "0hlfW1O4Aa4", // localeconv
            "GlelR9EEeck", // cbrtf
            "Y5DhuDKGlnQ", // log2
            "C6gWCWJKM+U", // lroundf
            "1t1-JoZ0sZQ", // sinhf
            "H+8UBOwfScI", // __powidf2
            "EiMkgQsOfU0", // __powisf2
        };
        return std::ranges::find(ids,nid) != std::end(ids);
    }

    static uint64_t add(uint64_t p, uint64_t n) {
        if (!p || p > UINT64_MAX-n) throw std::runtime_error("batch2_invalid_address");
        return p+n;
    }
    static void read(Memory& m, uint64_t p, std::span<uint8_t> b) {
        if (b.empty()) return;
        add(p,b.size()-1);
        if (m.read(p,b)!=cpu::CopyResult::ok) throw std::runtime_error("batch2_read_denied");
    }
    static void write(Memory& m, uint64_t p, std::span<const uint8_t> b) {
        if (b.empty()) return;
        add(p,b.size()-1);
        if (m.write(p,b)!=cpu::CopyResult::ok) throw std::runtime_error("batch2_write_denied");
    }
    template<class T> static T load(Memory& m, uint64_t p) {
        std::array<uint8_t,sizeof(T)> b;
        read(m,p,b);
        return std::bit_cast<T>(b);
    }
    template<class T> static void store(Memory& m, uint64_t p, const T& v) {
        write(m,p,std::bit_cast<std::array<uint8_t,sizeof(T)>>(v));
    }
    static bool overlap(uint64_t a, size_t n, uint64_t b, size_t k) {
        return n && k && (a<=b ? b-a<n : a-b<k);
    }
    static std::string text(Memory& m, uint64_t p, size_t count=SIZE_MAX, bool wide=false) {
        std::string s;
        for (size_t i=0;i<count;++i) {
            if (i>=limit) throw std::runtime_error("batch2_string_limit");
            const unsigned c=wide ? load<uint16_t>(m,add(p,2*i)) : load<uint8_t>(m,add(p,i));
            if (!c) break;
            if (wide && c>127) throw std::runtime_error("unsupported_swscanf_non_ascii");
            s.push_back(char(c));
        }
        return s;
    }

    // include/SonyCrt.hpp. Return the guest constraint error and apply
    // its required clearing. No guest constraint callback is registered.
    static uint64_t copy(Id nid, Memory& m, const Regs& r) {
        const auto dst=r.rdi, cap=r.rsi, src=r.rdx, count=r.rcx;
        constexpr uint64_t max_size=UINT64_MAX>>3;
        const bool bulk=nid=="NFLs+dRJGNg", counted=nid=="YNzNkJzYqEg";
        if (!dst || cap>max_size || (!bulk && !cap)) return 22;
        auto violation=[&](unsigned code) {
            if (bulk && cap>limit) throw std::runtime_error("memcpy_s_clear_limit");
            write(m,dst,std::vector<uint8_t>(bulk ? cap : 1));
            return code;
        };
        if (!src || ((bulk || counted) && count>max_size)) return violation(22);
        if (bulk) {
            if (count>cap) return violation(34);
            if (overlap(dst,count,src,count)) return violation(22);
            if (count>limit) throw std::runtime_error("memcpy_s_limit");
            std::vector<uint8_t> bytes(count);
            read(m,src,bytes);
            write(m,dst,bytes);
            return 0;
        }
        const size_t used=nid=="K+gcnFFJKVc" ? text(m,dst,cap).size() : 0;
        if (used==cap) return violation(22);
        const auto bound=counted ? count : UINT64_MAX;
        const auto s=text(m,src,std::min(cap-used,bound));
        if (s.size()>=cap-used) return violation(34);
        const auto out=add(dst,used);
        if (overlap(out,s.size()+1,src,s.size()+(s.size()<bound))) return violation(22);
        write(m,out,{reinterpret_cast<const uint8_t*>(s.c_str()),s.size()+1});
        return 0;
    }

    // Strings.cpp and StringExtensions.cpp. Stop reading at first match.
    static uint64_t search(Id nid, Memory& m, const Regs& r) {
        const bool tokenize=nid=="enqPGLfmVNU";
        const auto p=tokenize && !r.rdi ? load<uint64_t>(m,r.rdx) : r.rdi;
        if (tokenize && !p) return 0;
        std::array<bool,256> delim{};
        for (unsigned char c:text(m,r.rsi)) delim[c]=true;
        uint64_t start=0;
        for (size_t i=0;i<limit;++i) {
            const auto at=add(p,i);
            const auto c=load<uint8_t>(m,at);
            if (c && !delim[c]) {
                if (!start) start=at;
                continue;
            }
            if (!tokenize) return nid=="q0F6yS-rCms" ? i : c ? at : 0;
            if (!start && c) continue;
            if (overlap(p,i+1,r.rdx,8)) throw std::runtime_error("strtok_r_state_alias");
            const auto next=add(at,c!=0);
            if (c) store(m,at,uint8_t{});
            try { store(m,r.rdx,next); }
            catch (...) {
                if (c) store(m,at,c);
                throw;
            }
            return start;
        }
        throw std::runtime_error("batch2_search_limit");
    }

    // Scoped TCB page is zero-initialized per thread. The existing time
    // slots begin at +0xf80. Reserve +0xd00..+0xeff for libc here.
    static uint64_t slot(const Regs& r, unsigned offset) {
        if (!r.fs || r.fs%4096) throw std::runtime_error("batch2_invalid_tcb");
        return add(r.fs,offset);
    }
    static uint64_t locale(Id nid, Memory& m, const Regs& r) {
        // LocaleSupport.cpp. Initial C locale, stateless ASCII only.
        using ShiftState=std::array<uint8_t,16>; // Multibyte.cpp StateSize
        if (nid=="QxqK-IdpumU" || nid=="zS94yyJRSUs") {
            const auto p=slot(r,nid=="QxqK-IdpumU" ? 0xe00 : 0xe80);
            (void)load<ShiftState>(m,p);
            return p;
        }
        if (nid=="-9SIhUr4Iuo" || nid=="stv1S3BKfgw") {
            const bool decode=nid=="-9SIhUr4Iuo";
            if ((decode && !r.rdx) || load<ShiftState>(m,decode ? r.rcx : r.rdx)!=ShiftState{})
                throw std::runtime_error("unsupported_multibyte_state");
            const uint16_t c=decode ? load<uint8_t>(m,r.rsi) : uint16_t(r.rsi);
            if (c>127) throw std::runtime_error("unsupported_multibyte_character");
            if (decode) store(m,r.rdi,c);
            else store(m,r.rdi,uint8_t(c));
            return !decode || c!=0;
        }
        // core/libs/SceTypes.hpp SonyLconv and src/SonyCrt.cpp.
        struct Conventions {
            uint64_t money[7];
            uint8_t flags[14], pad[2];
            uint64_t fields[9];
            char strings[16];
        } v{};
        static_assert(offsetof(Conventions,fields)==0x48 && offsetof(Conventions,strings)==0x90);
        const auto p=slot(r,0xd00), empty=p+0x90;
        std::ranges::fill(v.money,empty);
        std::ranges::fill(v.flags,127);
        std::ranges::fill(v.fields,empty);
        v.fields[0]=empty+1;
        v.fields[5]=empty+3;
        v.fields[6]=empty+9;
        std::memcpy(v.strings,"\0.\0false\0true",14);
        store(m,p,v);
        return p;
    }
    // Time.cpp timer first, guest struct tm second. Keep the same UTC
    // policy as scoped_time, without overwriting gmtime's static result.
    static uint64_t calendar(Memory& m, const Regs& r, bool local) {
        using namespace scoped_calendar;
        if (!r.rdi || !r.rsi) return 0;
        const auto seconds=load<int64_t>(m,r.rdi);
        constexpr int64_t cycle=146097LL*86400;
        const std::time_t reduced=(seconds%cycle+cycle)%cycle;
        std::tm t{};
        if (!::gmtime_r(&reduced,&t)) return 0;
        const auto year=t.tm_year+400*(seconds/cycle-(seconds%cycle<0));
        if (year<INT32_MIN || year>INT32_MAX) return 0;
        const auto zone=slot(r,0xdc0);
        if (overlap(zone,4,r.rsi,sizeof(GuestTm))) throw std::runtime_error("batch2_zone_alias");
        const GuestTm result{t.tm_sec,t.tm_min,t.tm_hour,t.tm_mday,t.tm_mon,int32_t(year),
                             t.tm_wday,t.tm_yday,local ? 0 : -1,0,0,zone};
        const auto old=load<uint32_t>(m,zone);
        write(m,zone,utc);
        try { store(m,r.rsi,result); }
        catch (...) { store(m,zone,old); throw; }
        return r.rsi;
    }

    static uint64_t format_time(Memory& m, const Regs& r) {
        const auto t=load<scoped_calendar::GuestTm>(m,r.rcx);
        if (unsigned(t.sec)>60 || unsigned(t.min)>59 || unsigned(t.hour)>23 ||
            t.mday<1 || t.mday>31 || unsigned(t.mon)>11 || t.year< -900 || t.year>8099 ||
            unsigned(t.wday)>6 || unsigned(t.yday)>365)
            throw std::runtime_error("unsupported_strftime_fields");
        auto fmt=text(m,r.rdx,4096);
        if (fmt.size()==4096) throw std::runtime_error("strftime_limit");
        for (size_t i=0;i<fmt.size();++i) {
            if (fmt[i]!='%') continue;
            if (i+1==fmt.size()) throw std::runtime_error("unsupported_strftime_format");
            // The scoped calendar is UTC. Expand only an actual conversion,
            // leaving %% to strftime and never passing a guest tm_zone to it.
            if (fmt[i+1]=='Z') {
                fmt.replace(i,2,"UTC");
                i+=2;
            } else if (Id("%aAbBCdDeFhHIjmMnprRStTuUwWyY").find(fmt[++i])==Id::npos)
                throw std::runtime_error("unsupported_strftime_format");
        }
        if (!r.rsi) return 0;
        std::tm v{};
        v.tm_sec=t.sec; v.tm_min=t.min; v.tm_hour=t.hour; v.tm_mday=t.mday;
        v.tm_mon=t.mon; v.tm_year=t.year; v.tm_wday=t.wday; v.tm_yday=t.yday;
        std::vector<char> out(std::min<uint64_t>(r.rsi,65536));
        const auto n=std::strftime(out.data(),out.size(),fmt.c_str(),&v);
        if (n || fmt.empty()) write(m,r.rdi,{reinterpret_cast<uint8_t*>(out.data()),n+1});
        return n;
    }

    // Formatting.cpp and ScanningWide.cpp. Stage all assignments before
    // writing guest memory. Variadic arguments are guest GP slots only.
    static uint64_t scan(Memory& m, const Regs& r, bool wide) {
        if (r.rax&255) throw std::runtime_error("unsupported_scan_arguments");
        const auto input=text(m,r.rdi,4096,wide), fmt=text(m,r.rsi,4096,wide);
        if (input.size()==4096 || fmt.size()==4096) throw std::runtime_error("batch2_scan_limit");
        const std::array args{r.rdx,r.rcx,r.r8,r.r9};
        size_t arg=0, pos=0;
        auto next=[&]() {
            if (arg>=64) throw std::runtime_error("batch2_scan_argument_limit");
            const auto i=arg++;
            return i<4 ? args[i] : load<uint64_t>(m,add(r.rsp,8*(i-3)));
        };
        struct Output { uint64_t p; std::vector<uint8_t> bytes, old; };
        std::vector<Output> outputs;
        auto stage=[&](uint64_t p,std::vector<uint8_t> bytes) {
            std::vector<uint8_t> old(bytes.size());
            read(m,p,old);
            outputs.push_back({p,std::move(bytes),std::move(old)});
        };
        auto space=[](char c){ return c==' ' || (c>='\t' && c<='\r'); };
        auto skip=[&]{ while (space(input[pos])) ++pos; };
        bool converted=false, eof=false, cleared=false;
        for (size_t f=0;f<fmt.size();) {
            const auto ch=fmt[f++];
            if (space(ch)) { skip(); continue; }
            if (ch!='%' || fmt[f]=='%') {
                if (ch=='%') ++f;
                if (pos==input.size()) { eof=true; break; }
                if (input[pos++]!=ch) break;
                continue;
            }
            const bool suppress=fmt[f]=='*';
            if (suppress) ++f;
            size_t width=0;
            if (fmt[f]=='0') throw std::runtime_error("unsupported_scan_width");
            while (fmt[f]>='0' && fmt[f]<='9') {
                width=10*width+fmt[f++]-'0';
                if (width>4096) throw std::runtime_error("batch2_scan_width");
            }
            const auto begin=f;
            if (fmt[f]=='l' || fmt[f]=='h') {
                ++f;
                if (fmt[f]==fmt[f-1]) ++f;
            } else if (Id("jzt").find(fmt[f])!=Id::npos) ++f;
            const auto len=Id(fmt).substr(begin,f-begin);
            const char kind=fmt[f++];
            if (Id("diuoxXscfFeEgGaA").find(kind)==Id::npos) throw std::runtime_error("unsupported_batch2_scan_format");
            if (kind!='c') skip();
            if (pos==input.size()) { eof=true; break; }
            const auto end=std::min(input.size(),pos+(width ? width : kind=='c' ? 1 : 4096));
            if (kind=='c' || kind=='s') {
                if (!len.empty() && len!="l") throw std::runtime_error("unsupported_scan_length");
                const auto start=pos;
                while (pos<end && (kind=='c' || !space(input[pos]))) ++pos;
                if (!suppress) {
                    const auto dst=next();
                    const size_t units=pos-start+(kind=='s'), stride=len=="l" ? 2 : 1;
                    if (!wide) {
                        const auto capacity=uint32_t(next());
                        const size_t wanted=kind=='c' ? (width ? width : 1) : units;
                        if (capacity<wanted) {
                            if (capacity) {
                                stage(dst,std::vector<uint8_t>(stride));
                                cleared=true;
                            }
                            break;
                        }
                    }
                    std::vector<uint8_t> bytes(units*stride);
                    for (size_t i=start;i<pos;++i) {
                        if (stride==2 && uint8_t(input[i])>127) throw std::runtime_error("unsupported_scan_encoding");
                        bytes[(i-start)*stride]=input[i];
                    }
                    stage(dst,std::move(bytes));
                }
            } else if (Id("fFeEgGaA").find(kind)!=Id::npos) {
                if (!len.empty() && len!="l") throw std::runtime_error("unsupported_scan_length");
                const auto part=input.substr(pos,end-pos);
                char* tail{};
                errno=0;
                std::vector<uint8_t> bytes(len.empty() ? 4 : 8);
                if (len.empty()) {
                    const float value=std::strtof(part.c_str(),&tail);
                    std::memcpy(bytes.data(),&value,4);
                } else {
                    const double value=std::strtod(part.c_str(),&tail);
                    std::memcpy(bytes.data(),&value,8);
                }
                if (errno==ERANGE) throw std::runtime_error("batch2_scan_range");
                if (tail==part.c_str()) break;
                pos+=tail-part.c_str();
                if (!suppress) stage(next(),std::move(bytes));
            } else {
                const unsigned base=kind=='i' ? 0 : kind=='o' ? 8 : kind=='x'||kind=='X' ? 16 : 10;
                const auto part=input.substr(pos,end-pos);
                char* tail{};
                errno=0;
                const bool sign=kind=='i'||kind=='d';
                const uint64_t value=sign ? uint64_t(std::strtoll(part.c_str(),&tail,base))
                                          : std::strtoull(part.c_str(),&tail,base);
                if (errno==ERANGE) throw std::runtime_error("batch2_scan_range");
                if (tail==part.c_str()) break;
                pos+=tail-part.c_str();
                if (!suppress) {
                    const size_t n=len.empty() ? 4 : len=="hh" ? 1 : len=="h" ? 2 : 8;
                    std::vector<uint8_t> bytes(n);
                    std::memcpy(bytes.data(),&value,n);
                    stage(next(),std::move(bytes));
                }
            }
            converted=true;
        }
        size_t done=0;
        try {
            for (const auto& out:outputs) { write(m,out.p,out.bytes); ++done; }
        } catch (...) {
            while (done) { const auto& out=outputs[--done]; write(m,out.p,out.old); }
            throw;
        }
        return eof && !converted ? UINT32_MAX : outputs.size()-cleared;
    }

    // Math.cpp. x86-64 SysV passes long double in a 16-byte stack
    // slot. Compare the 80-bit value exactly, even for a sub-ULP step.
    static float toward(Memory& m, const Regs& r, float x) {
        const auto mant=load<uint64_t>(m,add(r.rsp,8));
        const auto se=load<uint16_t>(m,add(r.rsp,16));
        const int exp=se&0x7fff;
        const bool neg=se>>15;
        if ((mant>>63)!=unsigned(exp!=0) || (exp==0x7fff && (mant<<1)))
            throw std::runtime_error("unsupported_nexttowardf_extended");
        if (std::isnan(x)) return x+x;
        if (!mant && x==0) return neg ? -0.f : 0.f;
        int xe=0;
        uint64_t xm=0;
        if (std::isinf(x)) { xe=0x7fff; xm=1ull<<63; }
        else if (x!=0) {
            const float fraction=std::frexp(std::abs(x),&xe);
            xe+=16382;
            xm=uint64_t(std::ldexp(double(fraction),64));
        }
        if (std::signbit(x)==neg && xe==exp && xm==mant) return x;
        const bool larger=exp>xe || (exp==xe && mant>xm);
        const bool up=neg!=std::signbit(x) ? !neg : larger!=neg;
        return std::nextafter(x,up ? INFINITY : -INFINITY);
    }
    template<class T> static T power(T base, int32_t exponent) {
        uint32_t n=exponent<0 ? 0u-uint32_t(exponent) : uint32_t(exponent);
        T value=1;
        while (n) {
            if (n&1) value*=base;
            n>>=1;
            if (n) base*=base;
        }
        return exponent<0 ? T(1)/value : value;
    }

    static float parse_float(Memory& m, const Regs& r, uint64_t error_slot) {
        const auto s=text(m,r.rdi,4096);
        if (s.size()==4096) throw std::runtime_error("strtof_limit");
        char* end{};
        errno=0;
        float value=std::strtof(s.c_str(),&end);
        const bool range=errno==ERANGE;
        if (range && !error_slot) throw std::runtime_error("unsupported_strtof_guest_erange");
        size_t used=end-s.c_str();
        if (!used) {
            const auto first=s.find_first_not_of(" \t\r\n\v\f");
            if (first!=s.npos && s[first]=='-' && first+1<s.size()) value=-0.f;
        } else if (std::isnan(value)) {
            const auto first=s.find_first_not_of(" \t\r\n\v\f");
            used=first+(s[first]=='-' || s[first]=='+')+3;
            value=scoped_number_detail::nan_value<float>(s[first]=='-',Id(s).substr(used),used);
        }
        if (range) {
            const auto old=load<uint32_t>(m,error_slot);
            store(m,error_slot,uint32_t(34));
            try { if (r.rsi) store(m,r.rsi,add(r.rdi,used)); }
            catch (...) { store(m,error_slot,old); throw; }
        } else if (r.rsi) store(m,r.rsi,add(r.rdi,used));
        return value;
    }

    struct SaveErrno {
        int prior=errno;
        ~SaveErrno() { errno=prior; }
    };
    // AnyPS5 7251c7a8 libc/include/Api.hpp:1331 and libc/src/
    // RuntimeSupport.cpp:200-204, HostEntropy.cpp:18-46. SysV unsigned int(void).
    // A failed fill must never expose a partial word to the guest.
    static uint32_t random_device(auto fill) {
        SaveErrno guard;
        uint32_t word;
        if (fill(&word, sizeof(word)) != 0)
            throw std::runtime_error("random_device_entropy_failed");
        return word;
    }
    uint64_t dispatch_live(Id nid, cpu::Engine& e, unsigned thread, Regs& r,
                           GuestFiles* files=nullptr, uint64_t error_slot=0) {
        if (nid=="CjQROLB88a4") return (std::bit_cast<uint32_t>(e.scalar_args(thread)[0])>>31)*0x8000;
        SaveErrno guard;
        if (nid=="Y5DhuDKGlnQ") {
            const auto x=e.double_arg(thread);
            if (!(x>0)) throw std::runtime_error("unsupported_log2_domain");
            e.set_double_result(thread,std::log2(x));
        } else if (nid=="1t1-JoZ0sZQ") {
            const auto x=e.scalar_args(thread)[0];
            const auto y=std::sinh(x);
            if (std::isfinite(x) && std::isinf(y)) throw std::runtime_error("unsupported_sinhf_overflow");
            e.set_scalar_result(thread,y);
        } else if (nid=="C6gWCWJKM+U") {
            const auto x=e.scalar_args(thread)[0];
            const auto y=x<0 ? x-0x1.fffffep-2f : x+0x1.fffffep-2f;
            return y>=-0x1p63f && y<0x1p63f ? uint64_t(int64_t(y)) : uint64_t(INT64_MIN);
        } else if (nid=="QaTrhMKUT18") {
            e.set_scalar_result(thread,toward(e.memory(),r,e.scalar_args(thread)[0]));
        } else if (nid=="3m2ro+Di+Ck") {
            const auto [x,y]=e.scalar_args(thread);
            e.set_scalar_result(thread,std::nextafter(x,y));
        } else if (nid=="GlelR9EEeck") e.set_scalar_result(thread,std::cbrt(e.scalar_args(thread)[0]));
        else if (nid=="RePA3bDBJqo") e.set_scalar_result(thread,std::erf(e.scalar_args(thread)[0]));
        else if (nid=="H+8UBOwfScI") e.set_double_result(thread,power(e.double_arg(thread),int32_t(r.rdi)));
        else if (nid=="EiMkgQsOfU0") e.set_scalar_result(thread,power(e.scalar_args(thread)[0],int32_t(r.rdi)));
        else if (nid=="xENtRue8dpI") e.set_scalar_result(thread,parse_float(e.memory(),r,error_slot));
        else if (nid=="-VVn74ZyhEs") {
            const auto diff=int64_t(r.rdi)>=int64_t(r.rsi) ? double(r.rdi-r.rsi) : -double(r.rsi-r.rdi);
            e.set_double_result(thread,diff);
        } else if (nid=="3QIPIh-GDjw" && files) {
            files->rewind(r.rdi);
        } else return dispatch(nid,e.memory(),r);
        return r.rax;
    }

    uint64_t dispatch(Id nid, Memory& m, Regs& r) {
        if (nid=="q0F6yS-rCms" || nid=="kDZvoVssCgQ" || nid=="enqPGLfmVNU") return search(nid,m,r);
        if (nid=="YNzNkJzYqEg" || nid=="5Xa2ACNECdo" || nid=="NFLs+dRJGNg" || nid=="K+gcnFFJKVc")
            return copy(nid,m,r);
        if (nid=="QxqK-IdpumU" || nid=="zS94yyJRSUs" || nid=="-9SIhUr4Iuo" ||
            nid=="stv1S3BKfgw" || nid=="0hlfW1O4Aa4") return locale(nid,m,r);
        if (nid=="Nmtr628eA3A") {
#if defined(__APPLE__)
            // macOS getentropy(2) recommends CommonCrypto for random data.
            // Request a fresh word each time. No user-space entropy cache.
            static_assert(kCCSuccess == 0);
            return random_device(::CCRandomGenerateBytes);
#else
            throw std::runtime_error("unsupported_offline_random_device_entropy");
#endif
        }
        SaveErrno guard;
        if (nid=="HNnWdT43ues" || nid=="24m4Z4bUaoY") return scan(m,r,nid=="HNnWdT43ues");
        if (nid=="5bBacGLyLOs" || nid=="fiiNDnNBKVY") return calendar(m,r,nid=="fiiNDnNBKVY");
        if (nid=="Av3zjWi64Kw") return format_time(m,r);
        if (nid==thread_exit_nid) throw std::runtime_error("thread_exit_requires_context");
        if (nid=="Uq5K8tl8I9U") throw std::runtime_error("unsupported_guest_classic_locale");
        if (nid=="NU-T4QowTNA") throw std::runtime_error("unsupported_libc_invalid_argument");
        if (nid=="3QIPIh-GDjw") throw std::runtime_error("unsupported_guest_rewind_stream");
        if (accepts("libc.prx","libc",nid)) throw std::runtime_error("batch2_requires_live_xmm");
        throw std::runtime_error("unknown_batch2_service");
    }
};
}
