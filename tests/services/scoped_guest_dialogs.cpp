#include "services/scoped_guest_dialogs.hpp"

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("guest dialog at " + std::to_string(line));
}
constexpr uint64_t base = 0x200000000, param = base+8, text = base+160, out = base+184;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> data{};
    uint64_t denied{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> dst) override {
        if (p-base > data.size() || dst.size() > data.size()-(p-base)) return cpu::CopyResult::unmapped;
        std::memcpy(dst.data(), data.data()+(p-base), dst.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> src) override {
        if (p == denied) return cpu::CopyResult::protected_access;
        if (p-base > data.size() || src.size() > data.size()-(p-base)) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+(p-base), src.data(), src.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t p, auto value) {
        std::memcpy(data.data()+(p-base), &value, sizeof(value));
    }
    template<class T> T get(uint64_t p) {
        T result;
        std::memcpy(&result, data.data()+(p-base), sizeof(T));
        return result;
    }
};
}

int main() {
    Memory m;
    services::ScopedGuestDialogs d;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t e=0) {
        return d.dispatch(nid, m, {.rdi=a,.rsi=b,.rdx=c,.rcx=e});
    };
    constexpr uint32_t missing=0x80b8000d, invalid=0x80b8000a, uninitialized=0x80b80003;
    check(call("kFhuwHrIUqs")==0 && call("rKPTlHwGa4k", param)==uninitialized);
    check(call("JDwx3Bl4bB4")==0 && call("JDwx3Bl4bB4")==0x80b80004);
    check(call("rKPTlHwGa4k", UINT64_MAX)==missing && call("kFhuwHrIUqs")==1);
    check(call("rKPTlHwGa4k", base+255)==0 && call("kFhuwHrIUqs")==3);
    check(call("gDm5a6GSE94")==0 && call("gDm5a6GSE94")==uninitialized);

    check(call("dsqCVsNM0Zg")==0 && call("DHmwsa6S8Tc",77)==0);
    check(call("DfSCDRA3EjY")==missing && call("DfSCDRA3EjY",param)==invalid);
    m.put(param,48ull);
    m.put(param+44,uint32_t(param)-1060003575u);
    check(call("DfSCDRA3EjY",param)==uninitialized);
    check(call("0aR2aWmQal4")==0 && call("0aR2aWmQal4")==0x80b80004);
    check(call("LR5cwFMMCVE")==1 && call("r42bWcQbtZY",out)==0x80b80005);
    m.put(param+48,128u);
    m.put(param+52,services::ScopedUser::initial_user);
    m.put(param+88,0xfedcba9876543210ull);
    m.put(param+56,3u);
    check(call("DfSCDRA3EjY",param)==invalid);
    m.put(param+72,10u);
    m.put(param+64,UINT64_MAX);
    check(call("DfSCDRA3EjY",param)==0 && call("LR5cwFMMCVE")==3);
    m.put(param+96,1u);
    check(call("DfSCDRA3EjY",param)==invalid);
    m.put(out,UINT64_MAX);
    m.denied=out;
    const auto prior=m.data;
    check(call("r42bWcQbtZY",out)==invalid && m.data==prior);
    m.denied=0;
    check(call("r42bWcQbtZY",out)==1 && m.get<uint64_t>(out)==0xffffff0000000001ull);
    check(m.get<uint64_t>(out+8)==0xfedcba9876543210ull);
    check(call("m-I92Ab50W8")==0 && call("m-I92Ab50W8")==uninitialized);

    check(call("oBmw4xrmfKs")==0x80bc0107 && call("IADmD4tScBY")==0);
    check(call("NUeBrN7hzf0",0)==0x80bc0031 && call("NUeBrN7hzf0",param)==0x80bc0016);
    m.put(param+36,2048u);
    m.put(param+40,base+255);
    check(call("NUeBrN7hzf0",param)==0x80bc0017);
    m.put(param+40,text);
    m.put(text,65u);
    check(call("NUeBrN7hzf0",param,out)==0x80bc0031);
    check(call("NUeBrN7hzf0",param,param)==0 && call("NUeBrN7hzf0",param)==0x80bc0001);
    check(call("x01jxu+vxlc",out)==0x80bc0002);
    check(call("oBmw4xrmfKs")==0 && call("IADmD4tScBY")==2);
    check(call("x01jxu+vxlc",out)==0 && m.get<uint64_t>(out)==2);
    check(call("gyTyVn+bXMw")==0 && call("gyTyVn+bXMw")==0x80bc0107);
    check(call("NUeBrN7hzf0",param)==0 && call("IADmD4tScBY")==2);
    check(call("x01jxu+vxlc",out)==0 && m.get<uint64_t>(out)==1 && m.get<uint32_t>(text)==65);
    m.denied=out+4;
    const auto old=m.data;
    check(call("CRD+jSErEJQ",0,0,out,out+4)==0x80bc0031 && m.data==old);
    m.denied=0;
    check(call("CRD+jSErEJQ",0,0,out,out+4)==0);
    check(m.get<uint32_t>(out)==1920 && m.get<uint32_t>(out+4)==1080);
    check(call("JDwx3Bl4bB4")==0 && call("0aR2aWmQal4")==0);
    d.reset(0x10d);
    check(call("kFhuwHrIUqs")==0 && call("LR5cwFMMCVE")==1);
    d.reset(0xa8);
    check(call("LR5cwFMMCVE")==0 && call("IADmD4tScBY")==2);
    d.reset(0x96);
    check(call("IADmD4tScBY")==0);
}
