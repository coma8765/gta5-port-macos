#include "services/scoped_scan.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_scan_test");
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,12288> data{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> b) override {
        if (a>data.size() || b.size()>data.size()-a) return cpu::CopyResult::unmapped;
        std::memcpy(b.data(),data.data()+a,b.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> b) override {
        if (a>data.size() || b.size()>data.size()-a) return cpu::CopyResult::unmapped;
        if (a==4000) return cpu::CopyResult::protected_access;
        std::memcpy(data.data()+a,b.data(),b.size());
        return cpu::CopyResult::ok;
    }
    uint32_t word(size_t a) const {
        uint32_t out{};
        std::memcpy(&out,data.data()+a,4);
        return out;
    }
};
}

int main() {
    Memory m;
    auto fixture=[&](const char* input, const char* format) {
        m.data.fill(0xa5);
        std::strcpy(reinterpret_cast<char*>(m.data.data()+32),input);
        std::strcpy(reinterpret_cast<char*>(m.data.data()+512),format);
        const uint64_t arg5=1184;
        std::memcpy(m.data.data()+1608,&arg5,8);
        return cpu::Registers{.rsp=1600,.rdi=32,.rsi=512,.rdx=1120,.rcx=1136,.r8=1152,.r9=1168};
    };
    auto scan=[&](const char* input, const char* format) {
        return scoped_sscanf(m,fixture(input,format));
    };
    check(scoped_sscanf_nid=="1Pk0qZQGeWo");
    check(scan("-125","%d")==1 && m.word(1120)==uint32_t(-125) && m.data[1124]==0xa5);
    check(scan(" 0xAF/077 | -1 99 123456789abcdef0"," %i/%ho | %hhu %d %llx")==5);
    check(m.word(1120)==175 && m.word(1136)==0xa5a5003f && m.word(1152)==0xa5a5a5ff);
    check(m.word(1168)==99 && m.word(1184)==0x9abcdef0 && m.word(1188)==0x12345678);
    check(scan("12% red fox","%*2u%% %3s%4c")==2);
    check(!std::memcmp(m.data.data()+1120,"red",4) && !std::memcmp(m.data.data()+1136," fox",4));
    check(m.data[1140]==0xa5 && m.data[1124]==0xa5);
    check(scan("12 hello","%u %x")==1 && m.word(1120)==12 && m.data[1136]==0xa5);
    check(scan("12abc","%2d%c")==2 && m.word(1120)==12 && m.data[1136]=='a');
    check(scan("","%d")==UINT32_MAX && scan("123","%*d%c")==0 && scan("!","%u")==0);
    auto stops=[&](cpu::Registers r, std::string_view expected) {
        const auto saved=m.data;
        try { scoped_sscanf(m,r); }
        catch (const std::runtime_error& e) { check(e.what()==expected && saved==m.data); return; }
        check(false);
    };
    stops(fixture("7 8","%u %n"),"unsupported_scan_format");
    // The fifth conversion reads its double destination pointer from the guest stack.
    auto f32=[&](size_t at) { return std::bit_cast<float>(m.word(at)); };
    auto f64=[&](size_t at) {
        return std::bit_cast<double>(m.word(at) | (uint64_t(m.word(at+4))<<32));
    };
    check(scan("  -.125\t+2.5e+1","%f\t%f")==2 && f32(1120)==-0.125f && f32(1136)==25.f &&
          m.data[1119]==0xa5 && m.data[1124]==0xa5 && m.data[1140]==0xa5);
    check(scan("1. 3E-1 -0 7 1.0000000000000002","%e%g%f%u%lf")==5 &&
          f32(1120)==1.f && f32(1136)==0.3f && m.word(1152)==0x80000000 &&
          m.word(1168)==7 && f64(1184)==1.0000000000000002 && m.data[1192]==0xa5);
    check(scan(" -1.25+3.5e2x","%*5f%6lf%c")==2 && f64(1120)==350. && m.data[1128]==0xa5 &&
          m.data[1136]=='x' && m.data[1137]==0xa5);
    check(scan(" 12.375","%4f%u")==2 && f32(1120)==12.3f && m.word(1136)==75);
    check(scan(" \t","%f")==UINT32_MAX && scan("1","%*f%f")==0 && m.data[1120]==0xa5);
    check(scan("bad","%f")==0 && m.data[1120]==0xa5);
    check(scan("7.25 ?","%f %lf")==1 && f32(1120)==7.25f && m.data[1136]==0xa5);
    check(scan("0x1.8p+1 -0X1P-2 INF -nan(payload)","%a%lA%G%F")==4 &&
          f32(1120)==3.f && f64(1136)==-0.25 && m.word(1152)==0x7f800000 && m.word(1168)==0x7fc00000);
    check(scan("0x","%f")==0 && scan("nan(open","%f")==0 && m.data[1120]==0xa5);
    check(scan("1e+x","%E%c")==2 && f32(1120)==1.f && m.data[1136]=='x');
    // An invalid conversion or destination rolls back the entire mixed scan.
    stops(fixture("1 2","%f%n"),"unsupported_scan_format");
    for (auto format : {"%u%hf","%u%llf","%u%zf","%u%Lf"})
        stops(fixture("1 2",format),"unsupported_scan_format");
    stops(fixture("1","%0f"),"invalid_scan_width");
    stops(fixture("1","%4097lf"),"scan_width_limit");
    auto floats=fixture("3 1.25 -2.75","%d%lf%f");
    floats.r8=4000;
    stops(floats,"scan_write_denied");
    floats.r8=m.data.size()-3;
    stops(floats,"scan_read_denied");
    floats.r8=m.data.size()-4;
    check(scoped_sscanf(m,floats)==3 && f64(1136)==1.25 && f32(floats.r8)==-2.75f);
    floats=fixture("2 3.5","%f%lf");
    floats.rcx=m.data.size()-7;
    stops(floats,"scan_read_denied");
    floats.rcx=m.data.size()-8;
    check(scoped_sscanf(m,floats)==2 && f64(floats.rcx)==3.5);
    // A guest pointer occupies eight bytes even when its value fits in one.
    check(scan(" 0x1234abCd56789012","%p")==1 && m.word(1120)==0x56789012 &&
          m.word(1124)==0x1234abcd && m.data[1119]==0xa5 && m.data[1128]==0xa5);
    check(scan("0X0/FFFFFFFFFFFFFFFF","%p/%p")==2 && !m.word(1120) && !m.word(1124) &&
          m.word(1136)==UINT32_MAX && m.word(1140)==UINT32_MAX);
    check(scan("  0XfEabcd","%4p%2p%c")==3 && m.word(1120)==0xfe &&
          m.word(1136)==0xab && m.data[1152]=='c');
    check(scan("0xAF99 1 2 3 123456789","%*4p%p%u%u%u%p")==5 &&
          m.word(1120)==0x99 && m.word(1184)==0x23456789 && m.word(1188)==1);
    check(scan("","%p")==UINT32_MAX && scan("!","%p")==0 && m.data[1120]==0xa5);
    check(scan("-0x1 +a","%p%p")==2 && m.word(1120)==UINT32_MAX &&
          m.word(1124)==UINT32_MAX && m.word(1136)==10 && !m.word(1140));
    check(scan("0x","%p")==UINT32_MAX && scan("0X7","%2p")==UINT32_MAX);
    check(scan("+0x","%p")==0 && scan("0xg","%p")==0 && scan("(nil)","%p")==0);
    check(scan("1 ?","%p%p")==1 && m.word(1120)==1 && !m.word(1124) && m.data[1136]==0xa5);
    stops(fixture("7 0x10000000000000000","%u%p"),"scan_integer_overflow");
    stops(fixture("7 8","%p%n"),"unsupported_scan_format");
    stops(fixture("7 8","%p%lp"),"unsupported_scan_format");
    stops(fixture("7 8","%p%hp"),"unsupported_scan_format");
    auto pointers=fixture("abcdef1234567890 0xf","%p%p");
    pointers.rcx=4000;
    stops(pointers,"scan_write_denied");
    pointers.rcx=m.data.size()-7;
    stops(pointers,"scan_read_denied");
    pointers.rcx=UINT64_MAX-6;
    stops(pointers,"scan_read_denied");
    pointers.rcx=m.data.size()-8;
    check(scoped_sscanf(m,pointers)==2 && m.word(pointers.rcx)==15 && !m.word(pointers.rcx+4));
    check(scan("7 hi","%u %s")==2 && m.word(1120)==7 &&
          !std::memcmp(m.data.data()+1136,"hi",3) && m.data[1139]==0xa5);
    check(scan(" \tred\r\nfox:9 rest","%*s%s%c")==2 &&
          !std::memcmp(m.data.data()+1120,"fox:9",6) && m.data[1136]==' ');
    check(scan("one two three four five","%s%s%s%s%s")==5 &&
          !std::memcmp(m.data.data()+1184,"five",5) && m.data[1189]==0xa5);
    check(scan(" \t\r\n","%s")==UINT32_MAX && m.data[1120]==0xa5);
    check(scan("only","%s%s")==1 && !std::memcmp(m.data.data()+1120,"only",5) && m.data[1136]==0xa5);
    stops(fixture("ok 7","%s %n"),"unsupported_scan_format");
    stops(fixture("ok x","%s %ls"),"unsupported_scan_string");
    stops(fixture("ok x","%s %hs"),"unsupported_scan_string");
    stops(fixture("abc","%0s"),"invalid_scan_width");
    stops(fixture("abc","%4097s"),"scan_width_limit");
    stops(fixture("18446744073709551616","%llu"),"scan_integer_overflow");
    // Protected final destination: both earlier stores must be rolled back.
    auto strings=fixture("left 42 right","%s%u%s");
    strings.r8=4000;
    stops(strings,"scan_write_denied");
    strings.r8=m.data.size()-5; // token fits, terminating NUL does not
    stops(strings,"scan_read_denied");
    strings.r8=0;
    stops(strings,"scan_read_denied");
    strings.r8=UINT64_MAX;
    stops(strings,"scan_read_denied");
    // The maximum accepted input and output each fill one page including NUL.
    auto longest=fixture("","%s");
    longest.rdi=4096;
    longest.rdx=8192;
    std::memset(m.data.data()+4096,'x',4096);
    stops(longest,"scan_unterminated");
    m.data[8191]=0;
    check(scoped_sscanf(m,longest)==1 &&
          !std::memcmp(m.data.data()+4096,m.data.data()+8192,4096));
    auto r=fixture("11 22","%d%d");
    r.rcx=4000;
    stops(r,"scan_write_denied");
    r.rcx=UINT64_MAX;
    stops(r,"scan_read_denied");
    r=fixture("1 2 3 4 5","%u%u%u%u%u");
    r.rsp=UINT64_MAX;
    stops(r,"scan_stack_overflow");
    r.rax=1;
    stops(r,"unsupported_scan_arguments");
}
