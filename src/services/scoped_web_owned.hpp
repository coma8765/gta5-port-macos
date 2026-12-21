#pragma once
#include "services/scoped_web_members.hpp"
#include <algorithm>

namespace ps5::services {
namespace web_owned {
// AnyPS5 7251c7a8 libSceNpCppWebApi/Export.cpp line references below.
// ps5rs 6122a08e export IDs. Group specializations by ABI and ownership.
enum class Op {
    init, text, two, body, board, text_body,
    info, allocate, terminate, cloud, factory, ranking_init,
    ranking_push, ranking_destroy, ranking_users, ranking_body, str_destroy, str_assign,
    str_vector, str_push, reserve, copy, copy_str, wrap,
    release, release_vec, release_str, member, push,
};
struct Method { std::string_view nid; Op op; uint16_t offset{}; };
inline constexpr std::array<Method, 126> methods{{
    {"9IygJEdu7Lg", Op::init}, // 4005
    {"-uzJDP09EZA", Op::init}, // 6362
    {"V0rY+DfuHcc", Op::init}, // 6380
    {"eHckgiQ4UwY", Op::init}, // 6398
    {"bFVvlb12HRo", Op::init}, // 6416
    {"VW+Fo-JVvOk", Op::text}, // 689
    {"xIdBBTvAz7o", Op::text}, // 1370
    {"URZOfbC4fzU", Op::text}, // 3679
    {"UWIQyDcz1hs", Op::text}, // 3883
    {"8bDoKOYvyrM", Op::text}, // 6340
    {"ZZpDSZob2Bs", Op::two}, // 3074
    {"4TiZy24yFoQ", Op::body}, // 747
    {"E8pPjlz943E", Op::body}, // 2897
    {"8sRfYnV7XlA", Op::board}, // 569
    {"XuVY56j7GM0", Op::text_body}, // 3062
    {"4XkrdavSRUg", Op::text_body}, // 3728
    {"Ep1uD0m4qR0", Op::text_body}, // 3762
    {"Wf8UPh4tq1g", Op::info}, // 1404
    {"hH7KHku1lqs", Op::allocate}, // 1165
    {"ehMuSPAqlVQ", Op::allocate}, // 1444
    {"RZcseJ3THfY", Op::allocate}, // 3506
    {"wp8+c84G5Xw", Op::allocate}, // 3603
    {"D3tUMw-ZqcM", Op::allocate}, // 8003
    {"26SufKG5x4M", Op::terminate}, // 1172
    {"Dinz9rnAyzA", Op::terminate}, // 1453
    {"cSLbQUQO2Ns", Op::terminate}, // 3534
    {"umm5m+mXiZs", Op::terminate}, // 3612
    {"wFcm6bgWB9Q", Op::cloud}, // 3570
    {"6FK4IOnANkc", Op::cloud}, // 3608
    {"jaVd5xkK0tU", Op::factory}, // 7924
    {"bEwJsewIngA", Op::factory}, // 7941
    {"AcHirYSl0HA", Op::ranking_init}, // 7961
    {"owrpOxU0eoE", Op::ranking_push}, // 7965
    {"N78k-Vryooc", Op::ranking_destroy}, // 7976
    {"F5yaU6TEU8g", Op::ranking_users}, // 7980
    {"xZ2OF6809Mk", Op::ranking_body}, // 8016
    {"DNmJw98YzUU", Op::str_destroy}, // 1943
    {"tKzyAw3ywjo", Op::str_assign}, // 1951
    {"7VnK1K-gAEU", Op::str_vector}, // 2802
    {"iTIgJfwD0MY", Op::str_push}, // 3155
    {"dWSZKX9yF6E", Op::reserve}, // 7499
    {"2mjk15s2JDg", Op::copy}, // 7087
    {"anOM+-Ryi+o", Op::copy_str}, // 8166
    {"d2JuGu+UcU8", Op::wrap}, // 8170
    {"syDD+xcUmEs", Op::release}, // 1748
    {"GJu2OLJK5Eo", Op::release}, // 1768
    {"gxlgckSr7z4", Op::release}, // 1792
    {"4Wq-RRWM+q0", Op::release}, // 2771
    {"7Bc6AIhycYA", Op::release}, // 2798
    {"AawHDpsapd4", Op::release}, // 2842
    {"EviQs3RBmoM", Op::release}, // 2905
    {"NCe1Kgd6Jlo", Op::release}, // 2969
    {"Zkxpy0zdodA", Op::release}, // 3078
    {"gVfZ1j2bhPM", Op::release}, // 3139
    {"gw7fieR8fC4", Op::release}, // 3147
    {"1wpCXuFzH10", Op::release}, // 3367
    {"NYIdgQKy4fs", Op::release}, // 4586
    {"QdU3cirVIdE", Op::release}, // 4616
    {"T23YLQIlyFY", Op::release}, // 4638
    {"i1GAPIM3DL8", Op::release}, // 4755
    {"tCi2HGtNZYc", Op::release}, // 4791
    {"1FITx-pXXA0", Op::release}, // 5942
    {"9VDL1bE1nFM", Op::release}, // 6001
    {"aEt4aNpeLwQ", Op::release}, // 6181
    {"s+xL+l2aMsg", Op::release}, // 6257
    {"IdPdE-du09Y", Op::release}, // 6699
    {"GbhE629vwg8", Op::release}, // 6711
    {"9AOMjk-ovyE", Op::release}, // 6719
    {"WAKEa6sKXJM", Op::release}, // 6723
    {"E+AhHrpXb-8", Op::release}, // 6727
    {"U2aZV5ZkjyI", Op::release}, // 6735
    {"A+BSZ1YgF2o", Op::release}, // 6747
    {"tpz4YwJwqcQ", Op::release}, // 6759
    {"QcImFaI26pw", Op::release}, // 6771
    {"NaCmgKItIgo", Op::release}, // 6779
    {"nZNxsX9uPfk", Op::release}, // 6791
    {"SWVe+Akobhk", Op::release}, // 6803
    {"u5GYBCMlh-I", Op::release}, // 6815
    {"2d4md5rdtQc", Op::release}, // 6835
    {"1CXuBSTalPk", Op::release}, // 6843
    {"ysAnsG6EfkM", Op::release_vec}, // 1804
    {"53DH+ZDnTP4", Op::release_vec}, // 2775
    {"83kEPQNWy8A", Op::release_vec}, // 2817
    {"V1jgl1b2Qog", Op::release_vec}, // 3033
    {"qtagaBorsKQ", Op::release_vec}, // 3212
    {"vFMRb8-gA7I", Op::release_vec}, // 3244
    {"4AFThLW28xQ", Op::release_vec}, // 3303
    {"qiD2PU2Jstc", Op::release_vec}, // 3311
    {"uwhztB49KOQ", Op::release_vec}, // 3319
    {"d1eEjWR60wk", Op::release_vec}, // 3327
    {"ZuRinzzVx1M", Op::release_vec}, // 4126
    {"m6o+BHqSlG8", Op::release_vec}, // 4771
    {"tZ+2Lm15pOE", Op::release_vec}, // 4795
    {"6QL0WMBsvbs", Op::release_vec}, // 5975
    {"73I4BBiAx3c", Op::release_vec}, // 7091
    {"1ZOjxb5kVLs", Op::release_vec}, // 7095
    {"IJPH53bfhlo", Op::release_vec}, // 7245
    {"XfjRijeQEDo", Op::release_vec}, // 7259
    {"5KRRH0MFHz4", Op::release_vec}, // 7281
    {"rFFxx44Zmtc", Op::release_vec}, // 7299
    {"CfoCiLo7xX8", Op::release_vec}, // 7313
    {"dKUBHYQlhMw", Op::release_vec}, // 7327
    {"FQowxL1xbgc", Op::release_vec}, // 8158
    {"m7ykSknwnRg", Op::release_str}, // 3175
    {"W12G2P+s074", Op::member, 0x30}, // 460
    {"JFkvxXYRVS0", Op::member, 0x30}, // 2940
    {"ZQzXwokCnUE", Op::member, 0x228}, // 3497
    {"Kc4x2uy0FFk", Op::member, 0x1e0}, // 3558
    {"BHvfIGdarBQ", Op::member, 0x30}, // 3641
    {"nbRU58b2L1E", Op::member, 0x30}, // 3782
    {"tdt1pcVlfac", Op::member, 0x30}, // 3940
    {"hUZIRxBcMGU", Op::member, 0x208}, // 4212
    {"dv8KUvfjc8c", Op::member, 0x30}, // 6197
    {"fGZkGHlpjeI", Op::member, 0x30}, // 6470
    {"m2Z378C5GDU", Op::member, 0x30}, // 6474
    {"7X3wSywr7+0", Op::push}, // 2809
    {"BoakAg6TFe4", Op::push}, // 2884
    {"Jxct84SbIMg", Op::push}, // 2948
    {"oQrvxj3qQq8", Op::push}, // 4779
    {"Vn4-DjtH6XY", Op::push}, // 7235
    {"OW0SLrs6odM", Op::push}, // 7249
    {"TRnNxoUlj70", Op::push}, // 7271
    {"iYFKnyetU4Q", Op::push}, // 7289
    {"d0Dclzb-DnI", Op::push}, // 7303
    {"C7UDvuDYXaQ", Op::push}, // 7317
    {"RzJr+LF13gI", Op::push}, // 8162
}};

using Handle = std::array<uint64_t, 3>;
constexpr uint64_t magic = 0x434e507056656342ULL;

// Paused guest only. Reserve all old bytes before any mutation, including
// the count, output handle and vector length. Never call a guest deleter.
class Update {
    struct Write {
        uint64_t at;
        size_t size;
        std::array<uint8_t,64> before{}, after{};
    };
    cpu::GuestMemory& m;
    std::array<Write,4> pending{};
    size_t used{};
public:
    explicit Update(cpu::GuestMemory& memory) : m(memory) {}
    template<class T> T read(uint64_t at, uint16_t offset=0) {
        std::array<uint8_t,sizeof(T)> bytes;
        web_detail::field(at, offset + sizeof(T) - 1);
        if (m.read(at + offset, bytes) != cpu::CopyResult::ok) throw std::runtime_error("web_owned_read");
        return std::bit_cast<T>(bytes);
    }
    template<class T> void put(uint64_t at, T value) {
        static_assert(sizeof(T) <= 64);
        const auto last = web_detail::field(at, sizeof(T)-1);
        for (size_t i=0; i<used; ++i)
            if (pending[i].at <= last && at <= pending[i].at + (pending[i].size-1))
                throw std::runtime_error("web_owned_alias");
        auto& w = pending.at(used++);
        w.at = at;
        w.size = sizeof(T);
        if (m.read(at, {w.before.data(),w.size}) != cpu::CopyResult::ok) throw std::runtime_error("web_owned_read");
        std::ranges::copy(std::bit_cast<std::array<uint8_t,sizeof(T)>>(value), w.after.begin());
    }
    void commit() {
        for (size_t i=0; i<used; ++i) {
            const auto& w = pending[i];
            if (m.write(w.at, {w.after.data(),w.size}) == cpu::CopyResult::ok) continue;
            while (i) {
                const auto& old = pending[--i];
                if (m.write(old.at, {old.before.data(),old.size}) != cpu::CopyResult::ok)
                    throw std::runtime_error("web_owned_rollback");
            }
            throw std::runtime_error("web_owned_write");
        }
    }
    void adjust(uint64_t object, unsigned offset, bool retain, uint64_t handle) {
        if (!object) return;
        if (offset==0x38 && read<uint64_t>(object)==magic) offset=0x30;
        const auto at = web_detail::field(object,offset);
        if (at%4 || (at <= web_detail::field(handle,23) && handle <= at+3))
            throw std::runtime_error("web_owned_alias");
        const auto count = read<int32_t>(at);
        if (count < (retain ? 0 : 1) || (retain && count==INT32_MAX))
            throw std::runtime_error("web_owned_count");
        if (!retain && count==1) throw std::runtime_error("web_owned_final_release");
        put(at, int32_t(count+(retain ? 1 : -1)));
    }
};
} // namespace web_owned

inline constexpr auto web_owned_nids = [] {
    std::array<std::string_view, web_owned::methods.size()> ids{};
    for (size_t i=0; i<ids.size(); ++i) ids[i]=web_owned::methods[i].nid;
    return ids;
}();

inline uint64_t scoped_web_owned(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace web_owned;
    using web_detail::field;
    const auto it = std::ranges::find(methods,nid,&Method::nid);
    if (it==methods.end()) throw std::runtime_error("unsupported_web_owned");
    const auto op=it->op;
    Update tx(memory);
    const auto a=r.rdi, b=r.rsi;
    auto word=[&](uint64_t p, uint16_t offset=0){return tx.read<uint64_t>(p,offset);};
    constexpr uint32_t invalid=0x80553503, missing=0x80553502, exhausted=0x80553504;
    auto result=r.rax;
    switch(op) {
    case Op::init: case Op::text: case Op::two: case Op::body: case Op::board:
    case Op::text_body: case Op::info: case Op::allocate: {
        if (!b) return invalid;
        if (!word(b)) return missing;
        if (word(a,8)) return 0x8055350f;
        if (op==Op::allocate) return exhausted; // No offline implementation heap.
        if ((op==Op::text || op==Op::two || op==Op::text_body || op==Op::info) && !r.rdx) return invalid;
        if (op==Op::two && !r.rcx) return invalid;
        if (op==Op::body || op==Op::board || op==Op::text_body || op==Op::info) {
            const auto body=op==Op::body ? r.rdx : op==Op::info ? r.r8 : r.rcx;
            if (!body || !word(body)) return 0x80553512;
        }
        // Guest-local non-null marker for presence-only parameters.
        tx.put(field(a,8),field(a,8));
        result=0;
        break;
    }
    case Op::factory: return !a || !b ? invalid : exhausted;
    case Op::terminate:
        if (!word(a,8)) return 0x80553510;
        throw std::runtime_error("web_owned_parameter_free");
    case Op::cloud:
        if (!word(a,8)) return missing;
        [[fallthrough]];
    case Op::str_assign: return b ? exhausted : invalid;
    case Op::str_destroy:
        if (word(a,8)) throw std::runtime_error("web_owned_string_free");
        tx.put(field(a,8),std::array<uint64_t,2>{});
        break;
    case Op::str_vector:
        tx.put(a,Handle{0,0,b});
        tx.put(field(a,0x38),int32_t{});
        break;
    case Op::ranking_init:
        tx.put(a,std::array<uint64_t,8>{0,0,0,a,a,a,0,b});
        break;
    case Op::ranking_destroy:
        if (word(a,24)!=a || word(a,40)!=a) throw std::runtime_error("web_owned_ranking_free");
        break;
    case Op::ranking_users: return exhausted;
    case Op::ranking_body: {
        const auto state=word(a,8);
        if (!state) break;
        const auto target=field(state,8);
        const auto prior=word(target);
        const auto src=tx.read<Handle>(b);
        if (prior!=src[0]) {
            tx.adjust(prior,0,false,target);
            tx.adjust(src[0],0,true,b);
            tx.put(target,src);
        }
        tx.put(field(state,32),uint8_t{1});
        break;
    }
    case Op::release: case Op::release_vec: case Op::release_str:
        tx.adjust(word(a),op==Op::release ? 0 : op==Op::release_vec ? 0x30 : 0x38,false,a);
        break;
    case Op::member: case Op::copy: case Op::copy_str: case Op::wrap: {
        const auto src=op==Op::wrap ? a : field(b,it->offset);
        const auto value=op==Op::wrap ? Handle{b,r.rdx,r.rcx} : tx.read<Handle>(src);
        if (op!=Op::wrap && a<=field(src,23) && b<=field(a,23)) throw std::runtime_error("web_owned_alias");
        tx.adjust(value[0],op==Op::wrap || op==Op::copy_str ? 0x38 : 0x30,true,src);
        tx.put(a,value);
        if (op==Op::member) result=a;
        break;
    }
    case Op::ranking_push: case Op::push: case Op::str_push: case Op::reserve: {
        if (op==Op::reserve && int32_t(b)<0) return 0;
        uint64_t slot;
        if (op==Op::ranking_push) {
            const auto begin=word(a,24), end=word(a,40), cap=word(a,32);
            if (!begin || begin>end || end>cap || (end-begin)%24 || (cap-end)%24)
                throw std::runtime_error("web_owned_ranking_range");
            if (end==cap) return exhausted;
            slot=end;
            tx.put(field(a,40),end+24);
        } else {
            const auto head=word(a), body=head==magic ? a : head;
            if (!body) return exhausted;
            const bool strings=op!=Op::push;
            if (word(body)!=magic || tx.read<uint32_t>(body,0x34)!=(strings ? 2u : 1u))
                throw std::runtime_error("web_owned_vector_kind");
            const auto data=word(body,0x38), size=word(body,0x40), cap=word(body,0x48);
            const uint64_t stride=strings ? 32 : 24;
            if (size>cap || (cap && !data) || cap>(UINT64_MAX-data)/stride)
                throw std::runtime_error("web_owned_vector_range");
            if (op==Op::reserve) return uint32_t(b)<=cap ? 0 : exhausted;
            if (size==cap) return exhausted;
            slot=data+size*stride;
            if (slot<=field(body,79) && body<=slot+stride-1) throw std::runtime_error("web_owned_alias");
            tx.put(field(body,0x40),size+1);
            if (strings) {
                if (word(b,8)) return exhausted;
                tx.put(slot,std::array<uint64_t,4>{0,0,0,word(body,8)});
                result=0;
                break;
            }
        }
        const auto value=tx.read<Handle>(b);
        tx.adjust(value[0],0,true,b);
        tx.put(slot,value);
        result=0;
        break;
    }
    }
    tx.commit();
    return result;
}
} // namespace ps5::services
