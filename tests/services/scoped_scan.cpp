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
