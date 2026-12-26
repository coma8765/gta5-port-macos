#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::services {
// ps5rs 6122a08e libc sscanf. AnyPS5 7251c7a8 libc/src/Formatting.cpp
// ScanSource and ScanGuest. Narrow ASCII subset, destination pointers
// from the guest SysV registers and stack only. No host variadic calls.
inline constexpr std::string_view scoped_sscanf_nid = "1Pk0qZQGeWo";

inline uint64_t scoped_sscanf(cpu::GuestMemory& memory, const cpu::Registers& r) {
    static_assert(std::endian::native == std::endian::little);
    if (r.rax & 255) throw std::runtime_error("unsupported_scan_arguments");
    constexpr size_t limit = 4096;
    auto read = [&](uint64_t p, std::span<uint8_t> bytes) {
        if (!p || p > UINT64_MAX - (bytes.size()-1) || memory.read(p,bytes)!=cpu::CopyResult::ok)
            throw std::runtime_error("scan_read_denied");
    };
    auto text = [&](uint64_t p) {
        std::string result;
        for (size_t i=0; i<limit && p<=UINT64_MAX-i; ++i) {
            uint8_t byte{};
            read(p+i,{&byte,1});
            if (!byte) return result;
            result.push_back(char(byte));
        }
        throw std::runtime_error("scan_unterminated");
    };
    const auto input = text(r.rdi);
    const auto format = text(r.rsi);
    const std::array args{r.rdx,r.rcx,r.r8,r.r9};
    struct Output {
        uint64_t p;
        std::vector<uint8_t> bytes, prior;
    };
    std::vector<Output> outputs;
    auto assign = [&](std::vector<uint8_t> bytes) {
        const auto i = outputs.size();
        if (i >= 32) throw std::runtime_error("scan_assignment_limit");
        uint64_t p{};
        if (i < args.size()) p = args[i];
        else {
            const auto offset = 8 * (i - args.size() + 1);
            if (!r.rsp || r.rsp>UINT64_MAX-offset) throw std::runtime_error("scan_stack_overflow");
            read(r.rsp+offset,{reinterpret_cast<uint8_t*>(&p),8});
        }
        std::vector<uint8_t> prior(bytes.size());
        read(p,prior);
        outputs.push_back({p,std::move(bytes),std::move(prior)});
    };
    auto space = [](char v){ return v==' ' || (v>='\t' && v<='\r'); };
    auto digit = [](char v) -> unsigned {
        if (v>='0' && v<='9') return v-'0';
        if (v>='a' && v<='f') return v-'a'+10;
        if (v>='A' && v<='F') return v-'A'+10;
        return 16;
    };
    bool converted = false, exhausted = false;
    size_t pos = 0;
    auto skip = [&]{ while (pos<input.size() && space(input[pos])) ++pos; };
    for (size_t f=0; f<format.size();) {
        const auto ch = format[f++];
        if (space(ch)) { skip(); continue; }
        if (ch!='%' || format[f]=='%') {
            if (ch=='%') ++f;
            if (pos==input.size()) { exhausted=true; break; }
            if (input[pos]!=ch) break;
            ++pos;
            continue;
        }
        const bool suppress = format[f]=='*';
        if (suppress) ++f;
        const auto start=f;
        size_t width=0;
        while (digit(format[f])<10) {
            width=width*10+digit(format[f++]);
            if (width>limit) throw std::runtime_error("scan_width_limit");
        }
        if (start!=f && !width) throw std::runtime_error("invalid_scan_width");
        size_t length=4;
        if (format[f]=='h') {
            ++f; length=2;
            if (format[f]=='h') { ++f; length=1; }
        } else if (format[f]=='l') {
            ++f; length=8;
            if (format[f]=='l') ++f;
        } else if (std::string_view("jzt").find(format[f])!=std::string_view::npos) {
            ++f; length=8;
        }
        const char kind=format[f++];
        if (kind!='c') skip();
        if (kind=='c' || kind=='s') {
            if (length!=4) throw std::runtime_error("unsupported_scan_string");
            if (pos==input.size()) { exhausted=true; break; }
            const auto begin=pos;
            // text() requires a NUL inside the scan limit. A widthless %s
            // can consume at most limit-1 bytes, leaving room for its NUL
            // in the same checked assignment. Never truncate a longer input.
            const auto capacity=width ? width : (kind=='c' ? 1 : limit-1);
            const auto end=std::min(input.size(),pos+capacity);
            while (pos<end && (kind=='c' || !space(input[pos]))) ++pos;
            if (!suppress) {
                std::vector<uint8_t> bytes(input.begin()+begin,input.begin()+pos);
                if (kind=='s') bytes.push_back(0);
                assign(std::move(bytes));
            }
        } else {
            // %p consumes hexadecimal text and stores an LP64 guest word.
            // Keep the parsed bits as an integer, even for null or sentinel values.
            const bool pointer=kind=='p';
            if (pointer && length==4) length=sizeof(uint64_t);
            else if (std::string_view("diuoxX").find(kind)==std::string_view::npos)
                throw std::runtime_error("unsupported_scan_format");
            if (pos==input.size()) { exhausted=true; break; }
            const auto end=std::min(input.size(),pos+(width ? width : limit));
            const bool negative=input[pos]=='-';
            const bool sign=negative || input[pos]=='+';
            if (sign) ++pos;
            unsigned base=kind=='o' ? 8 : kind=='x' || kind=='X' || pointer ? 16 : 10;
            if (pos<end && input[pos]=='0' && (kind=='i' || base==16)) {
                if (pos+1<end && (input[pos+1]=='x' || input[pos+1]=='X')) {
                    pos+=2;
                    // AnyPS5 Formatting.cpp CheckHexPrefix: a bare prefix
                    // exhausted by EOF or width is an input failure for %p.
                    if (pointer && !sign && pos==end) { exhausted=true; break; }
                    base=16;
                } else if (kind=='i') base=8;
            }
            const auto begin=pos;
            uint64_t value=0;
            while (pos<end && digit(input[pos])<base) {
                const auto v=digit(input[pos++]);
                if (value>(UINT64_MAX-v)/base) throw std::runtime_error("scan_integer_overflow");
                value=value*base+v;
            }
            if (pos==begin) break;
            if (!suppress) {
                if ((kind=='i' || kind=='d') && value>uint64_t(INT64_MAX)+negative)
                    throw std::runtime_error("scan_integer_overflow");
                if (negative) value=0-value;
                std::vector<uint8_t> bytes(length);
                std::memcpy(bytes.data(),&value,length);
                assign(std::move(bytes));
            }
        }
        converted=true;
    }
    // Normal mismatch commits the completed assignments. Invalid pointers
    // and unsupported conversions leave all destinations untouched.
    for (size_t i=0; i<outputs.size(); ++i) {
        if (memory.write(outputs[i].p,outputs[i].bytes)==cpu::CopyResult::ok) continue;
        while (i) {
            --i;
            if (memory.write(outputs[i].p,outputs[i].prior)!=cpu::CopyResult::ok)
                throw std::runtime_error("scan_restore_failed");
        }
        throw std::runtime_error("scan_write_denied");
    }
    return exhausted && !converted ? UINT32_MAX : outputs.size();
}
}
