#include "provider_catalog.hpp"
#include <cerrno>
#include <cstdio>
#include <ctime>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("batch10 line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,4096> data{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> bytes) override {
        if (!p || p > data.size() || bytes.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data(), data.data()+p, bytes.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> bytes) override {
        if (!p || p > data.size() || bytes.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+p, bytes.data(), bytes.size());
        return cpu::CopyResult::ok;
    }
    uint64_t word(size_t p) const {
        uint64_t value;
        std::memcpy(&value,data.data()+p,sizeof(value));
        return value;
    }
};
void catalog() {
    using namespace loader;
    const auto options = provider_catalog(session_providers(nullptr));
    std::set<uint64_t> seen;
    auto verify = [&](std::string_view module, std::string_view library, uint16_t version,
                      std::initializer_list<std::string_view> nids) {
        const auto it = std::ranges::find_if(options.native_dependencies,[&](const auto& d) {
            return d.dependency==module && d.library==library;
        });
        check(it!=options.native_dependencies.end() && it->abi==0x209 &&
              it->module_bits==version && it->library_bits==1 && it->startup==NativeStartup::stateless);
        for (auto nid : nids) {
            check(std::ranges::count(it->exports,nid,&NativeExport::nid)==1);
            const auto& e=*std::ranges::find(it->exports,nid,&NativeExport::nid);
            check(e.kind==SymbolKind::function && e.address && seen.insert(e.address).second);
            if (library=="libSceAudioOut2") check(scoped_audio_call(e.address,module,nid));
            if (library=="libSceHttp" || library=="libSceHttp2") check(scoped_web_call(e.address,module,nid));
            if (nid=="SRI6S9B+-a4") check(extended_import(e.address,module,nid).service==ExtendedService::libc);
        }
    };
    verify("libSceAudioOut.prx", "libSceAudioOut2", 257, {
        "on6ZH7Abo10", "PE2zHMqLSHs", "aII9h5nli9U", "cd+Rtw+D1x8",
    });
    verify("libSceAvPlayer.native.prx", "libSceAvPlayer", 256, {
        "o9eWRkSL+M4", "HD1YKVU26-M", "hdTyRzCXQeQ", "d8FcbzfAdQw", "ODJK2sn9w4A",
        "ET4Gr-Uu07s", "ZC17w3vB5Lo", "NkJwDzKmIlw", "Wnp1OVcrZgk", "KMcEa+rHsIo",
        "UbQoYawOsfY", "XC9wM+xULz8", "JdksQu8pNdQ", "9y5v+fGN4Wk", "w5moABNwnRY",
    });
    verify("libSceCommonDialog.prx", "libSceCommonDialog", 257, {
        "uoUpLGNkygk",
    });
    verify("libSceGameLiveStreaming.prx", "libSceGameLiveStreaming", 257, {
        "kvYEw2lBndk", "9yK6Fk8mKOQ",
    });
    verify("libSceHttp.prx", "libSceHttp", 257, {
        "A9cVMUtEp4Y", "Ik-KpLTlf7Q",
    });
    verify("libSceHttp2.prx", "libSceHttp2", 257, {
        "3JCe3lCbQ8A",
    });
    verify("libSceImeDialog.prx", "libSceImeDialog", 257, {
        "IADmD4tScBY", "x01jxu+vxlc", "gyTyVn+bXMw", "CRD+jSErEJQ", "NUeBrN7hzf0",
    });
    verify("libSceJson2.prx", "libSceJson2", 257, {
        "PR5k1penBLM", "-hJRce8wn1U", "cK6bYHf-Q5E", "RujUxbr3haM", "OcAgPxcq5Vk",
    });
    verify("libc.prx", "libc", 257, {
        "bzQExy189ZI", "8G2LB+A3rzg", "3GPpjQdAMTw", "9rAeANT2tyE", "SRI6S9B+-a4",
        "Ovb2dSJOAuE",
    });
    check(seen.size()==41);
}
void audio_test(Memory& m) {
    using namespace std::chrono;
    services::ScopedAudio audio;
    auto call = [&](unsigned i, cpu::Registers r) { return audio.dispatch(services::scoped_audio2_nids[i],m,r); };
    check(!call(0,{}));
    check(!call(1,{.rdi=128}));
    check(!call(3,{.rdi=128,.rcx=256}));
    const auto ctx=m.word(256);
    cpu::Registers a{.fs=1,.rdi=ctx,.rsi=1}, b{.fs=2,.rdi=ctx,.rsi=1};
    steady_clock::time_point wake, second;
    const auto now=steady_clock::now()+seconds(1);
    check(!call(12,a));
    check(!audio.blocking_push(a,wake,now) && wake>now);
    check(!audio.blocking_push(b,second,now) && second==wake);
    check(!audio.blocking_push(a,second,now) && second==wake);
    check(audio.blocking_push(a,second,wake)==0);
    check(!audio.blocking_push(b,second,wake) && second-wake==wake-now);
    check(!call(4,a));
    check(audio.blocking_push(b,wake,second)==0x80260503u);
    check(call(12,a)==0x80260503u && call(11,a)==0x80260503u && call(8,{.rdi=1})==0x80260503u);
}
}
int main(int argc,char**) {
    catalog();
    Memory m;
    audio_test(m);
    services::ScopedDialogs dialogs;
    check(!dialogs.dispatch("uoUpLGNkygk",m,0));
    check(dialogs.dispatch("uoUpLGNkygk",m,0)==0x80b80002);
    services::ScopedOptional stream;
    check(stream.dispatch("kvYEw2lBndk",m,{})==0x80a00002);
    check(!stream.dispatch("kvYEw2lBndk",m,{.rdi=0x4000}));
    check(stream.dispatch("kvYEw2lBndk",m,{.rdi=0x4000})==0x80a00003);
    check(!stream.dispatch("9yK6Fk8mKOQ",m,{}));
    check(stream.dispatch("9yK6Fk8mKOQ",m,{})==0x80a00004);
    services::ScopedJson json;
    auto j=[&](unsigned index,uint64_t self,uint64_t arg=0) {
        return json.dispatch(services::scoped_json_nids[index],m,{.rdi=self,.rsi=arg},0x1234);
    };
    check(!j(0,512) && m.word(512)==0x1234);
    check(!j(2,544) && !j(3,544,512) && !j(5,608));
    check(j(8,608)==0x80848110 && !j(7,608,544) && m.data[608]==1);
    check(!j(8,608) && !m.data[608] && !j(7,608,544));
    check(!j(6,608) && !m.data[608] && j(8,608)==0x80848110 && !j(1,512));
    auto number=[&] { return services::ScopedLibcRuntime::number(m,{.rdi=768},false); };
    std::memcpy(m.data.data()+768,"1e9999",7);
    errno=EDOM;
    check(std::isinf(number()) && errno==EDOM);
    std::memcpy(m.data.data()+768,"-13.25x",8);
    check(number()==-13.25);
    if (argc>1) {
        auto bench=[](int symbol,auto operation) {
            constexpr unsigned count=200000;
            const auto start=std::clock();
            for (unsigned i=0; i<count; ++i) {
                const auto v=operation();
                asm volatile("" : : "m"(v) : "memory");
            }
            std::printf("%d %.2f\n",symbol,1e9*(std::clock()-start)/CLOCKS_PER_SEC/count);
        };
        bench(8,number);
        std::memcpy(m.data.data()+800,"-13.25x",8);
        bench(9,[&]{return services::guest_strcmp(m,768,800);});
        bench(510,[&]{return j(5,608);});
        services::ScopedGuestDialogs ime;
        bench(246,[&]{return ime.dispatch("IADmD4tScBY",m,{});});
        services::ScopedAv av;
        check(!av.dispatch("o9eWRkSL+M4",m,{.rdi=1024,.rsi=1640}));
        const auto player=m.word(1640);
        bench(550,[&]{return av.dispatch("UbQoYawOsfY",m,{.rdi=player});});
        bench(542,[&]{return av.dispatch("hdTyRzCXQeQ",m,{.rdi=player});});
        services::ScopedAudio audio;
        check(!audio.dispatch(services::scoped_audio2_nids[0],m,{}));
        check(!audio.dispatch(services::scoped_audio2_nids[3],m,{.rdi=128,.rcx=256}));
        const auto context=m.word(256);
        bench(178,[&]{return audio.dispatch("PE2zHMqLSHs",m,{.rdi=context});});
    }
}
