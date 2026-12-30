#include "services/scoped_peripherals.hpp"
#include "checkpoint/archive.hpp"

#include <cstdio>
#include <unistd.h>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("peripheral check at line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 4096> data{};
    bool protect{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address >= data.size() || out.size() > data.size()-address) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin()+address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (protect) return cpu::CopyResult::protected_access;
        if (address >= data.size() || in.size() > data.size()-address) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), data.begin()+address);
        return cpu::CopyResult::ok;
    }
    void put(size_t offset, uint64_t value) {
        std::memcpy(data.data()+offset, &value, sizeof(value));
    }
};
void roundtrip(services::ScopedPeripherals& state) {
    char path[] = "/tmp/peripherals-state-XXXXXX";
    const int fd = mkstemp(path);
    check(fd >= 0);
    close(fd);
    check(!unlink(path));
    struct Cleanup { const char* path; ~Cleanup(){ std::remove(path); } } cleanup{path};
    auto visit = [&](auto& ar){ ar(state); };
    checkpoint::Archive{}.save(path, {}, visit);
    state = {};
    checkpoint::Archive{}.load(path, {}, visit);
}
}
int main() {
    Memory m;
    services::ScopedPeripherals state;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0,
                    uint64_t d=0, uint64_t e=0, uint64_t f=0) {
        return state.dispatch(nid,m,{.rdi=a,.rsi=b,.rdx=c,.rcx=d,.r8=e,.r9=f});
    };
    check(call("RaqxZIf6DvE")==0x80df0005);
    check(!call("Qs0wWulgl7U") && !call("Qs0wWulgl7U"));
    check(call("RaqxZIf6DvE",UINT32_MAX)==0x80df0001);
    check(call("RaqxZIf6DvE",1,0,0,4090)==0x80df0001);
    m.data[8]=2;
    check(call("RaqxZIf6DvE",1,0,0,8)==0x80df0001);
    m.data[8]=1;
    check(call("RaqxZIf6DvE",1,0,0,8)==1 && call("RaqxZIf6DvE")==0x80df0004);
    check(call("x8qnXqh-tiM",2,8,2)==0x80df0003 && call("x8qnXqh-tiM",1,8,65)==0x80df0001);

    auto open = [&](uint32_t n=256,uint32_t rate=48000,uint32_t format=18) {
        return call("5NE8Sjc7VC8",1,0,0,n,rate,format);
    };
    check(open(127)==0x80260102 && open(128,44)==0x80260103 && open(256,16000,3)==0x80260106);
    check(call("5NE8Sjc7VC8",1,6,0,128,16000)==0x80260104);
    const auto handle=open();
    check(handle==0x30000007 && call("LozEOU8+anM",2,64)==0x80260101);
    check(call("BohEAQ7DlUE", 2)==0x80260101 && call("BohEAQ7DlUE", handle+1)==0x80260101);
    check(call("BohEAQ7DlUE",handle)==1 && call("BohEAQ7DlUE",handle-1)==0x80260109);
    check(!call("h1dR-t5ISgg") && call("FraP7debcdg",1)==0x80b80003);
    check(!call("jqb7HntFQFc") && call("jqb7HntFQFc")==0x80b80004);
    check(call("h1dR-t5ISgg")==1 && call("vCaW0fgVQmc",512)==0x80b80005);
    check(call("FraP7debcdg",4096)==0x80b8000d && !call("FraP7debcdg",1));
    roundtrip(state);
    check(call("BohEAQ7DlUE",handle)==1);

    m.data.fill(0xcd);
    const auto before=m.data;
    check(call("x8qnXqh-tiM",1,4070,1)==0x80df0001 && m.data==before);
    check(call("x8qnXqh-tiM",1,32,2)==1 && !call("x8qnXqh-tiM",1,32,2));
    auto expected=before;
    std::fill_n(expected.begin()+32,40,0);
    check(m.data==expected && !call("cAnT0Rw-IwU",1) && call("cAnT0Rw-IwU",1)==0x80df0003);
    check(!call("LozEOU8+anM",handle) && call("LozEOU8+anM",handle,2049)==0x80260105);
    check(m.data==expected && call("LozEOU8+anM",handle,128)==256);
    std::fill_n(expected.begin()+128,2048,0);
    check(m.data==expected);
    for (unsigned i=7;i-- > 0;) check(open(128,16000,0)==0x30000000+i);
    check(open()==0x80260107);
    check(!call("Jh6WbHhnI68",handle) && call("LozEOU8+anM",handle,128)==0x80260109);
    check(call("BohEAQ7DlUE",handle)==0x80260109);
    check(open(128,16000,0)==handle && call("LozEOU8+anM",handle,3000)==128);
    check(call("BohEAQ7DlUE",handle)==1);
    std::fill_n(expected.begin()+3000,256,0);
    check(m.data==expected);

    m.data.fill(0);
    m.put(8,264);
    check(call("Cya+jvTtPqg",8)==0x80b80006 && call("h1dR-t5ISgg")==3);
    check(!call("Cya+jvTtPqg",8));
    m.data[271]=1;
    check(call("Cya+jvTtPqg",8)==0x80b8000a);
    m.put(512,424);
    check(call("O7dIZQrwVFY",1,512)==0x80b8000a);
    m.put(520,3500);
    check(call("O7dIZQrwVFY",1,512)==0x80b8000a);
    m.data[3500]='a';
    check(!call("O7dIZQrwVFY",1,512));
    m.put(1032,1400);
    check(call("vCaW0fgVQmc",1024)==0x80b8000a);
    m.put(1400,2096);
    m.data[3495]=1;
    check(call("vCaW0fgVQmc",1024)==0x80b8000a);
    m.data[3495]=0;
    m.protect=true;
    expected=m.data;
    check(call("vCaW0fgVQmc",1024)==0x80b8000d && m.data==expected);
    m.protect=false;
    expected[1024]=1;
    check(!call("vCaW0fgVQmc",1024) && m.data==expected);
    check(call("PSK+Eik919Q")==0x80b8000b && !call("ocHtyBwHfys") && !call("h1dR-t5ISgg"));
}
