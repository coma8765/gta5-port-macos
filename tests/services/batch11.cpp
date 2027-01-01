#include "services/batch11.hpp"
#include "services/scoped_sort.hpp"
#include "services/fallback_libc.hpp"
#include "services/random.hpp"
#include "services/scalar_math.hpp"
#include "services/scoped_split_math.hpp"
#include "services/scoped_wide.hpp"
#include <ctime>
#include "services/scoped_libc_runtime.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("batch11_test_failed " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8192> data{};
    uint64_t denied_read = UINT64_MAX;
    void reject(std::string_view reason, auto action) {
        const auto original = data;
        try { action(); }
        catch (const std::runtime_error& e) { check(reason == e.what() && original == data); return; }
        check(false);
    }
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (p == denied_read) return cpu::CopyResult::protected_access;
        if (p > data.size() || out.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    uint64_t denied{};
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        if (p > data.size() || in.size() > data.size() - p) return cpu::CopyResult::unmapped;
        if (p==denied) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + p, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};

void sort_failures() {
    constexpr uint64_t base = 129;
    for (size_t key : {2,4}) {
        const cpu::Registers args{.rdi=base, .rsi=5, .rdx=key+1, .rcx=4096};
        for (bool native : {false,true}) {
            Memory m;
            for (size_t i=0; i<args.rsi; ++i) m.data[base+i*args.rdx] = uint8_t(5-i);
            services::ScopedSort sort;
            auto finish = [&] {
                if (native) return sort.finish_unsigned_key(m, key);
                for (;;) {
                    const auto [a,b] = sort.operands();
                    if (sort.resume(m, int(m.data[a])-int(m.data[b]))) return;
                }
            };
            sort.begin(m, args);
            m.reject("invalid_sort_state", [&] { sort.finish_unsigned_key(m, 3); });
            if (key == 2) m.reject("invalid_sort_state", [&] { sort.finish_unsigned_key(m, 4); });
            ++m.data[base + args.rsi * args.rdx - 1];
            m.reject("sort_input_changed", finish);
            sort.begin(m, args);
            m.denied_read = base;
            m.reject("sort_read_denied", finish);
            m.reject("sort_read_denied", [&] { sort.begin(m, args); });
            m.denied_read = 0;
            sort.begin(m, args);
            m.denied = base;
            m.reject("sort_write_denied", finish);
            m.reject("invalid_sort_state", finish);
        }
    }
}

void checked_records() {
    Memory m;
    // Three-byte records with duplicate keys. Check the full permutation
    // without requiring a particular ordering of records with equal keys.
    using Row = std::array<uint8_t, 3>;
    using Rows = std::array<Row, 5>;
    const Rows input{{{3,1,11}, {0,2,12}, {1,3,13}, {3,4,14}, {0,5,15}}};
    constexpr uint64_t base = 129;
    const cpu::Registers args{.rdi=base, .rsi=input.size(), .rdx=sizeof(Row), .rcx=4096};
    auto invalid = [&](uint64_t at, uint64_t count, uint64_t width, uint64_t cmp, std::string_view why) {
        services::ScopedSort pending;
        m.reject(why, [&] { pending.begin(m, {.rdi=at, .rsi=count, .rdx=width, .rcx=cmp}); });
    };
    invalid(0,2,3,4096,"invalid_sort_extent");
    invalid(base,2,0,4096,"invalid_sort_extent");
    invalid(base,4097,1,8191,"invalid_sort_extent");
    invalid(base,4096,256,1,"sort_read_denied"); // full 1 MiB is legal, but unmapped here
    invalid(base,2,524289,1,"invalid_sort_extent");
    invalid(base,2,UINT64_MAX,1,"invalid_sort_extent");
    invalid(UINT64_MAX-4,2,3,4096,"invalid_sort_extent");
    invalid(base,2,3,0,"unsupported_sort_comparator");
    invalid(base,2,3,base+5,"unsupported_sort_comparator");
    invalid(m.data.size()-5,2,3,4096,"sort_read_denied");
    services::ScopedSort sort;
    auto finish = [&] {
        const auto snapshot = m.data;
        for (unsigned steps=0;; ++steps) {
            check(steps < 15 && snapshot==m.data);
            auto [a,b] = sort.operands();
            for (auto p : {a,b})
                check(p>=base && p<base+sizeof(input) && (p-base)%sizeof(Row)==0);
            if (sort.resume(m,int(m.data[a])-int(m.data[b]))) break;
        }
    };
    m.data.fill(0xa5);
    std::memcpy(m.data.data()+base,input.data(),sizeof(input));
    sort.begin(m,args);
    m.reject("invalid_sort_state", [&] { sort.begin(m,args); });
    m.denied=base;
    m.reject("sort_write_denied", finish);
    m.denied=0;
    sort.begin(m,args);
    ++m.data[base+1];
    m.reject("sort_input_changed", finish);
    --m.data[base+1];
    sort.begin(m,args);
    finish();
    m.reject("invalid_sort_state", [&] { sort.resume(m,0); });
    Rows sorted{};
    std::memcpy(sorted.data(),m.data.data()+base,sizeof(sorted));
    check(std::ranges::is_permutation(input,sorted) &&
          std::ranges::is_sorted(sorted,{},[](const Row& row) { return row[0]; }) &&
          m.data[base-1]==0xa5 && m.data[base+sizeof(input)]==0xa5);
}
}

int main(int argc, char**) {
    using namespace services;
    checked_records();
    sort_failures();
    Memory m;
    auto str = [&](size_t p) { return reinterpret_cast<char*>(&m.data.at(p)); };
    auto stops = [&](std::string_view reason, auto call) {
        const auto before = m.data;
        try { call(); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && before == m.data);
            return;
        }
        check(false);
    };
    check(batch11_primary(50,snprintf_nid) && batch11_primary(78,sprintf_s_nid) &&
          batch11_primary(126,qsort_nid) && !batch11_primary(78,snprintf_nid) &&
          !batch11_primary(50,qsort_nid));
    cpu::Registers r{};
    r.rdi=128; r.rsi=32; r.rdx=256; r.rcx=512; r.r8=2; r.r9=3; r.rsp=1024;
    std::strcpy(str(256),"%s/%d/%d/%d");
    std::strcpy(str(512),"abc");
    m.data[1032]=4;
    auto format = [&](std::string_view id) { return batch11_dispatch(id,m,r); };
    check(format(snprintf_nid)==9 && !std::strcmp(str(128),"abc/2/3/4"));
    r.rsi=4;
    check(format(snprintf_nid)==9 && !std::strcmp(str(128),"abc"));
    auto constraint = [&] {
        stops("unsupported_sprintf_s_constraint_handler",[&]{ format(sprintf_s_nid); });
    };
    constraint();
    r.rdi=r.rsi=0;
    check(format(snprintf_nid)==9);
    constraint();
    r.rdi=512; r.rsi=10;
    stops("snprintf_overlap",[&]{ format(snprintf_nid); });
    r.rdi=128;
    check(format(sprintf_s_nid)==9 && !std::strcmp(str(128),"abc/2/3/4"));
    std::strcpy(str(256),"%n");
    constraint();
    std::strcpy(str(256),"%s");
    r.rcx=0;
    constraint();
    std::strcpy(str(256),"%f");
    stops("unsupported_vsnprintf_format",[&]{ format(snprintf_nid); });

    cpu::Registers q{};
    q.rdi=2048; q.rsi=5; q.rdx=4; q.rcx=3000; q.rax=97;
    const uint8_t cmp[]{0x8b,7,0x3b,6,0x0f,0x97,0xc0,0x1c,0,0x0f,0xbe,0xc0,0xc3};
    const uint32_t keys[]{7,0xffffffff,0,7,0x80000000}, sorted[]{0,7,7,0x80000000,0xffffffff};
    std::memcpy(str(2048),keys,sizeof(keys));
    auto sort = [&]{ return batch11_dispatch(qsort_nid,m,q); };
    stops("unsupported_sort_comparator",sort);
    std::memcpy(str(3000),cmp,sizeof(cmp));
    m.denied=2048;
    stops("sort_write_denied",sort);
    m.denied=0;
    check(sort()==97 && !std::memcmp(str(2048),sorted,sizeof(sorted)));
    q.rdi=UINT64_MAX-4;
    stops("invalid_sort_extent",sort);
    q.rsi=0;
    check(sort()==97);
    q.rsi=1;
    check(sort()==97);

    ScopedLibcRuntime runtime;
    std::strcpy(str(32),",");
    std::strcpy(str(64),",a,b,c");
    auto token = [&](uint64_t p) {
        cpu::Registers t{};
        t.rdi=p; t.rsi=32; t.fs=1;
        return runtime.dispatch("oVkZ8W8-Q8A",m,t,0,false);
    };
    check(token(64)==65 && !m.data[66]);
    m.denied=68;
    stops("invalid_libc_runtime_memory",[&]{ token(0); });
    m.denied=0;
    check(token(0)==67 && token(0)==69 && !token(0));
    m.data[8190]='x'; m.data[8191]=',';
    check(token(8190)==8190 && !m.data[8191]);
    stops("invalid_libc_runtime_memory",[&]{ token(0); });

    check(guest_remainderf(7,2)==-1);
    check(scoped_split("3+UPM-9E6xY",m,r,1.75f)==0.75f);
    float f{};
    std::memcpy(&f,str(128),sizeof(f));
    check(f==1);
    check(scoped_split("0WMHDb5Dt94",m,r,-2.5)==-0.5);
    double d{};
    std::memcpy(&d,str(128),sizeof(d));
    check(d==-2);
    Random rng;
    check(rng.next()==0x1851f42d);
    rng.seed(1);
    check(rng.next()==0x1851f42d);

    if (argc>1) {
        auto bench = [](int id, auto call) {
            std::array<double,5> times{};
            uint64_t sum{};
            for (auto& elapsed : times) {
                const auto start=std::clock();
                for (unsigned i=0; i<200000; ++i) sum+=call(i);
                elapsed=double(std::clock()-start)*1e9/CLOCKS_PER_SEC/200000;
            }
            std::sort(times.begin(),times.end());
            std::printf("%d,%.2f,%llu\n",id,times[2],static_cast<unsigned long long>(sum));
        };
        std::strcpy(str(256),"v=%u");
        for (auto id : {103,57}) bench(id,[&](unsigned i) {
            r.rcx=i;
            return format(id==103 ? snprintf_nid : sprintf_s_nid);
        });
        bench(54,[&](unsigned){ return rng.next(); });
        std::strcpy(str(512),"abcdefgh");
        cpu::Registers a{};
        a.rdi=512; a.rsi='h'; a.rdx=8;
        bench(11,[&](unsigned i){ a.rdi=512+(i&1); return scoped_wide(strlen_nid,m,a); });
        bench(10,[&](unsigned i){ a.rsi='g'+(i&1); return fallback_libc("8u8lPzUEq+U",m,a); });
        a.rdi=128; a.rsi=512;
        bench(50,[&](unsigned i){ a.rdx=12+(i&1); return fallback_libc("6sJWiWSRuqk",m,a); });
        bench(94,[&](unsigned){ m.data[66]=','; return token(64); });
    }
}
