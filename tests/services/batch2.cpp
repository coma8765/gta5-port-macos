#include "services/batch2.hpp"
#include "services/scoped_libc_extra.hpp"
#include "services/native_libc.hpp"
#include <cstdio>
#include <ctime>


using namespace ps5;
namespace {
void check(bool value,int line=__builtin_LINE()) {
    if (!value) throw std::logic_error("batch2 test line "+std::to_string(line));
}
struct Tree final : content::Tree {
    std::vector<content::Entry> list(std::string_view) const override { return {}; }
    std::optional<content::Entry> stat(std::string_view p) const override {
        check(p=="test");
        return content::Entry{"test",1};
    }
    content::Bytes read(std::string_view, uint64_t, size_t n) const override { return content::Bytes(n,65); }
};
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,16384> bytes{};
    uint64_t deny=0;
    cpu::CopyResult read(uint64_t p,std::span<uint8_t> b) override {
        if (!p || p>=bytes.size() || b.size()>bytes.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(b.data(),bytes.data()+p,b.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p,std::span<const uint8_t> b) override {
        if (!p || p>=bytes.size() || b.size()>bytes.size()-p || p==deny) return cpu::CopyResult::protected_access;
        std::memcpy(bytes.data()+p,b.data(),b.size());
        return cpu::CopyResult::ok;
    }
    template<class T,size_t N> void put(size_t p,const T (&s)[N]) { std::memcpy(bytes.data()+p,s,sizeof(s)); }
    std::string_view str(size_t p) { return reinterpret_cast<char*>(bytes.data()+p); }
};
struct Engine final : cpu::Engine {
    Memory mem;
    float x{},y{};
    double d{};
    cpu::GuestMemory& memory() override { return mem; }
    std::array<float,2> scalar_args(unsigned) override { return {x,y}; }
    void set_scalar_result(unsigned,float a) override { x=a; }
    double double_arg(unsigned,unsigned) override { return d; }
    void set_double_result(unsigned,double a) override { d=a; }
    void map(uint64_t,uint64_t,unsigned) override { check(false); }
    void write(uint64_t,std::span<const uint8_t>) override { check(false); }
    void read(uint64_t,std::span<uint8_t>) override { check(false); }
    unsigned create(cpu::Registers) override { throw std::logic_error("create"); }
    void set_r11(unsigned,uint64_t) override { check(false); }
    cpu::Exit run(unsigned,uint64_t,std::chrono::steady_clock::time_point,uint64_t) override { throw std::logic_error("run"); }
    bool began_execution() const override { return false; }
    void cancel() override { check(false); }
};
}
int main() {
    using B=services::Batch2;
    Engine e;
    auto& m=e.mem;
    B b;
    cpu::Registers r{.rsp=500,.fs=4096};
    auto call=[&](std::string_view id) {
        check(B::accepts("libc.prx","libc",id));
        return b.dispatch_live(id,e,0,r);
    };
    auto reject=[&](std::string_view id,std::string_view why) {
        try { call(id); }
        catch (const std::runtime_error& ex) { check(ex.what()==why); return; }
        check(false);
    };
    check(!B::accepts("libc","libc","CjQROLB88a4") && !B::accepts("libc.prx","libx","CjQROLB88a4"));
    check(!B::accepts("libc.prx","libc","uMei1W9uyNo"));
    for (auto [nid,reason]:std::array<std::pair<std::string_view,std::string_view>,7>{{
        {"XKRegsFpEpk","guest_libc_return_from_main"}, {"uMei1W9uyNo","guest_libc_exit"},
        {"eT2UsmTewbU","unsupported_libc_bad_alloc"}, {"ozMAr28BwSY","unsupported_libc_out_of_range"},
        {"tQIo+GIPklo","unsupported_libc_length_error"}, {"MELi-cKqWq0","unsupported_libc_bad_function_call"},
        {"lKEN2IebgJ0","unsupported_libc_longjmp"}}}) {
        check(!B::accepts("libc.prx","libc",nid));
        try {
            if (nid==services::longjmp_nid) services::NativeLibc{}.dispatch(nid,m,r);
            else services::scoped_libc_extra(nid,m,r);
            check(false);
        } catch (const std::runtime_error& ex) { check(reason==ex.what()); }
    }
    e.x=-0.f; check(call("CjQROLB88a4")==0x8000);
    e.d=8; call("Y5DhuDKGlnQ"); check(e.d==3);
    e.d=-2; reject("Y5DhuDKGlnQ","unsupported_log2_domain");
    e.x=1; call("1t1-JoZ0sZQ"); check(std::abs(e.x-1.1752012f)<1e-6f);
    e.x=-1.5; check(call("C6gWCWJKM+U")==uint64_t(-2));
    e.x=INFINITY; check(call("C6gWCWJKM+U")==uint64_t(INT64_MIN));
    e.x=8; call("GlelR9EEeck"); check(std::abs(e.x-2)<1e-6f);
    e.x=0; call("RePA3bDBJqo"); check(e.x==0);
    e.x=1; e.y=2; call("3m2ro+Di+Ck"); check(e.x==0x1.000002p0f);
    B::store(m,508,uint64_t(0x8000000000000001ull)); B::store(m,516,uint16_t(16383));
    e.x=1; call("QaTrhMKUT18"); check(e.x==0x1.000002p0f);
    B::store(m,508,uint64_t(0)); B::store(m,516,uint16_t(0x8000));
    e.x=0; call("QaTrhMKUT18"); check(std::signbit(e.x));
    e.d=2; r.rdi=uint32_t(-3); call("H+8UBOwfScI"); check(e.d==.125);
    e.x=-1; r.rdi=0x80000000; call("EiMkgQsOfU0"); check(e.x==1);
    r.rdi=INT64_MAX; r.rsi=INT64_MAX-1; call("-VVn74ZyhEs"); check(e.d==1);
    m.put(100," -2.25end"); r.rdi=100; r.rsi=200;
    call("xENtRue8dpI"); check(e.x==-2.25f && B::load<uint64_t>(m,200)==106);
    m.put(100,"abc"); m.put(200,"bc"); check(call("q0F6yS-rCms")==1 && call("kDZvoVssCgQ")==101);
    m.put(200,"z"); check(call("q0F6yS-rCms")==3 && !call("kDZvoVssCgQ"));
    m.put(100,",ab,cd"); m.put(200,","); r.rdx=300;
    m.deny=300; reject("enqPGLfmVNU","batch2_write_denied"); check(m.str(100)==",ab,cd"); m.deny=0;
    check(call("enqPGLfmVNU")==101 && m.str(101)=="ab");
    r.rdi=0; check(call("enqPGLfmVNU")==104 && !call("enqPGLfmVNU"));
    m.put(100,"abc"); r.rdi=200; r.rsi=7; r.rdx=100; r.rcx=2;
    check(!call("YNzNkJzYqEg") && m.str(200)=="ab");
    check(!call("5Xa2ACNECdo") && m.str(200)=="abc");
    check(!call("K+gcnFFJKVc") && m.str(200)=="abcabc");
    check(call("K+gcnFFJKVc")==34 && m.bytes[200]==0);
    check(!call("NFLs+dRJGNg") && m.bytes[201]=='b');
    r.rdx=201; check(call("NFLs+dRJGNg")==22 && !m.bytes[201] && !m.bytes[206]);
    r.rdi=UINT64_MAX; r.rdx=100; reject("NFLs+dRJGNg","batch2_invalid_address");
    r.rdi=100; r.rsi=200; r.rdx=300; r.rcx=400; r.r8=4;
    m.put(100,"42 abc"); m.put(200,"%d %s");
    m.deny=400; reject("24m4Z4bUaoY","batch2_write_denied"); check(B::load<int>(m,300)!=42); m.deny=0;
    check(call("24m4Z4bUaoY")==2 && B::load<int>(m,300)==42 && m.str(400)=="abc");
    r.r8=3; check(call("24m4Z4bUaoY")==1 && m.bytes[400]==0);
    m.put(100,"1.5 7 8 9 -2.5"); m.put(200,"%f%d%d%d%lf");
    r.r8=600; r.r9=700; B::store(m,508,uint64_t(800));
    check(call("24m4Z4bUaoY")==5 && B::load<float>(m,300)==1.5f && B::load<double>(m,800)==-2.5);
    m.put(100,u"ab xy"); m.put(200,u"%x %ls");
    check(call("HNnWdT43ues")==2 && B::load<int>(m,300)==171 && B::load<uint16_t>(m,402)=='y');
    B::store(m,100,int64_t(-1));
    check(call("5bBacGLyLOs")==200 && B::load<services::scoped_calendar::GuestTm>(m,200).isdst==-1);
    check(call("fiiNDnNBKVY")==200 && B::load<services::scoped_calendar::GuestTm>(m,200).isdst==0);
    m.put(300,"%Y-%m-%d %H:%M:%S"); r.rdi=400; r.rsi=20; r.rcx=200;
    check(call("Av3zjWi64Kw")==19 && m.str(400)=="1969-12-31 23:59:59");
    m.put(300,"%Z"); m.put(400,"keep"); r.rsi=3;
    check(!call("Av3zjWi64Kw") && m.str(400)=="keep");
    r.rsi=0;
    check(!call("Av3zjWi64Kw") && m.str(400)=="keep");
    r.rsi=4;
    B::store(m,200+offsetof(services::scoped_calendar::GuestTm,zone),UINT64_MAX);
    check(call("Av3zjWi64Kw")==3 && m.str(400)=="UTC");
    m.deny=400; reject("Av3zjWi64Kw","batch2_write_denied"); m.deny=0;
    m.put(300,"%Y %%Z %Z %%%Z"); r.rsi=20;
    check(call("Av3zjWi64Kw")==16 && m.str(400)=="1969 %Z UTC %UTC");
    m.put(300,"%Z%"); reject("Av3zjWi64Kw","unsupported_strftime_format");
    m.put(300,"%Z%Q"); reject("Av3zjWi64Kw","unsupported_strftime_format");
    m.put(300,"%Z");
    B::store(m,200,int32_t(61));
    reject("Av3zjWi64Kw","unsupported_strftime_fields");
    B::store(m,200,int32_t(59));
    const auto mb=call("QxqK-IdpumU"), wc=call("zS94yyJRSUs");
    check(mb!=wc && mb==call("QxqK-IdpumU"));
    r.fs=8192; check(mb!=call("QxqK-IdpumU")); r.fs=4096;
    m.put(100,"A"); r.rdi=200; r.rsi=100; r.rdx=1; r.rcx=mb;
    check(call("-9SIhUr4Iuo")==1 && B::load<uint16_t>(m,200)=='A');
    r.rsi='B'; r.rdx=wc; check(call("stv1S3BKfgw")==1 && m.bytes[200]=='B');
    r.rsi=128; reject("stv1S3BKfgw","unsupported_multibyte_character");
    const auto lc=call("0hlfW1O4Aa4");
    check(m.str(B::load<uint64_t>(m,lc+72))=="." && m.str(B::load<uint64_t>(m,lc+120))=="true");
    check(!B::accepts("libc.prx","libc","mDIHE-aaRaI")); // separate entropy estimate
#if defined(__APPLE__)
    {
        const auto before=m.bytes;
        const auto saved=r;
        r.rdi=r.rsi=r.rax=UINT64_MAX;
        errno=EDOM;
        for (unsigned i=0; i<16; ++i) {
            // All 32-bit words are valid, including zero and repeated values.
            check(call("Nmtr628eA3A")<=UINT32_MAX && errno==EDOM);
        }
        check(m.bytes==before);
        r=saved;
        bool failed=false;
        try {
            (void)B::random_device([](void* p,size_t n) {
                check(n==4);
                std::memset(p,0xff,1);
                errno=EIO;
                return -1;
            });
        } catch (const std::runtime_error& ex) {
            failed=std::string_view(ex.what())=="random_device_entropy_failed";
        }
        check(failed && errno==EDOM);
    }
#else
    reject("Nmtr628eA3A","unsupported_offline_random_device_entropy");
#endif
    reject("BKSCW2bCACA","thread_exit_requires_context");
    reject("Uq5K8tl8I9U","unsupported_guest_classic_locale");
    reject("NU-T4QowTNA","unsupported_libc_invalid_argument");
    reject("3QIPIh-GDjw","unsupported_guest_rewind_stream");
    Tree tree;
    services::GuestFiles files(tree);
    m.put(100,"/app0/test"); m.put(200,"rb");
    auto stdio=[&](size_t i) { return files.dispatch(services::fallback_stdio_nids.at(i),m,r); };
    r.rdi=100; r.rsi=200;
    const auto token=stdio(0); check(token!=0);
    r.rdi=token;
    check(stdio(4)==65 && stdio(7)==1);
    (void)stdio(4); check(stdio(9));
    r.rdi=400; r.rsi=UINT64_MAX; r.rdx=2; r.rcx=token;
    check(!stdio(2)); r.rdi=token; check(stdio(10));
    b.dispatch_live("3QIPIh-GDjw",e,0,r,&files,700);
    check(!stdio(7) && !stdio(9) && !stdio(10) && stdio(4)==65);
    m.put(100,"1e90!"); r.rdi=100; r.rsi=200;
    b.dispatch_live("xENtRue8dpI",e,0,r,&files,700);
    check(std::isinf(e.x) && B::load<uint32_t>(m,700)==34 && B::load<uint64_t>(m,200)==104);
#ifdef BATCH2_TIMING
    for (std::string_view id:{"CjQROLB88a4","Y5DhuDKGlnQ","1t1-JoZ0sZQ"
#if defined(__APPLE__)
        ,"Nmtr628eA3A"
#endif
    }) {
        constexpr int n=200000;
        auto now=[] { timespec t{}; clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t); return t.tv_sec*1e9+t.tv_nsec; };
        const auto start=now();
        double sum=0;
        for (int i=0;i<n;++i) {
            e.x=(i%31-15)*0.0625f; e.d=2+(i%23);
            sum+=b.dispatch_live(id,e,0,r)+e.x+e.d;
        }
        if (id=="Nmtr628eA3A") std::printf("%s %.2f ns/call\n",id.data(),(now()-start)/n);
        else std::printf("%s %.2f ns/call checksum %.3f\n",id.data(),(now()-start)/n,sum);
    }
#endif
}
