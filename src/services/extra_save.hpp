#pragma once
#include "services/batch5_save.hpp"
#include "services/guest_clock.hpp"

#include <deque>
#include <optional>
#include <string>

namespace ps5::services {
// ps5rs 6122a08e libSceSaveData and libSceSaveDataDialog. Layouts, return
// codes and transaction IDs from AnyPS5 7251c7a8 SceTypes.hpp and
// libSceSaveData{,Dialog}.native/{Export.cpp,SaveData{,Dialog}.hpp}.
inline constexpr std::array<std::string_view, 5> extra_save_nids{
    "gjRZNnw0JPE", "lJUQuaKqoKY", "sDCBrmc61XU", "ie7qhZ4X0Cc", "S1GkePI17zQ"
};
inline constexpr std::array<std::string_view, 1> extra_dialog_nids{"4tPhsP6FpDI"};
inline constexpr std::array<std::string_view, 3> media_save_nids{
    "dyIhnXq-0SM", "c88Yy54Mx0w", "85zul--eGXs"
};
inline constexpr std::array<std::string_view, 6> scoped_save_plugin_nids{
    "z1JA8-iJt3k", // sceSaveDataBackup
    "RjMlsR8EXrw", // sceSaveDataTransferringMountPs4
    "65VH0Qaaz6s", // sceSaveDataGetMountInfo
    "XgvSuIdnMlw", // sceSaveDataGetParam
    "cGjO3wM3V28", // sceSaveDataLoadIcon
    "X4MYzukPc3g", // sceSaveDataDirNameSearchPs4
};

// The scoped store is private to one guest session. Names are keys only,
// never host paths. SaveDataMemory2 has its own independent numbered slots.
class ExtraSave {
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    using Name = std::array<char, 32>;
    using Param = std::array<uint8_t, 1328>;
    using Info = std::array<uint64_t, 6>;
    using Key = std::pair<uint32_t, std::string>;
    struct Data {
        Param param{};
        std::optional<std::vector<uint8_t>> icon;
    };
    struct Directory {
        Data saved;
        std::optional<Data> staged, backup;
        std::string point;
        uint64_t blocks{};
        uint32_t resource{};
        Data& current() { return staged ? *staged : saved; }
        Info info(const Data& data) const {
            const auto used = data.icon ? (data.icon->size() + 65535) / 65536 : 0;
            return {blocks, blocks - std::min<uint64_t>(blocks, used)};
        }
    };
    struct Event {
        uint32_t type{}, error{}, user{}, pad{};
        std::array<char, 12> title{};
        Name name{};
        std::array<uint8_t, 40> reserved{};
    };
    static_assert(sizeof(Event) == 100);
    std::map<Key, Directory> saves;
    std::deque<Event> events;
    uint32_t initializations{}, next_transaction{1};
    static constexpr uint32_t parameter = 0x809f0000, not_initialized = 0x809f0001,
                              busy = 0x809f0003, not_mounted = 0x809f0004, not_found = 0x809f0008,
                              no_space = 0x809f000a;
    static constexpr size_t limit = 64, icon_limit = 1u << 20;
    static constexpr uint64_t max_blocks = 16384;

    template<size_t N>
    static bool text(Memory& m, uint64_t p, std::array<char,N>& value) {
        return batch5_detail::read(m, p, value) && std::memchr(value.data(), 0, N);
    }
    static bool directory(Memory& m, uint64_t p, Name& name) {
        if (!text(m, p, name)) return false;
        const std::string_view s(name.data());
        return !s.empty() && s != "." && s != ".." && s.find_first_of("/\\:") == s.npos;
    }
    auto mounted(std::string_view point) {
        return std::ranges::find_if(saves, [&](const auto& e) {
            return !point.empty() && e.second.point == point;
        });
    }
    uint32_t backup(const Key& key, Directory* dir, uint32_t type) {
        if (events.size() == limit) return busy;
        Event e{type, 0, key.first};
        std::copy(key.second.begin(), key.second.end(), e.name.begin());
        // Export.cpp:2503. A missing source is reported by the event.
        if (dir) dir->backup = dir->saved;
        else e.error = 0x809f000b;
        events.push_back(e);
        return 0;
    }
    static bool matches(std::string_view name, std::string_view pattern) {
        if (pattern.empty()) return true;
        // SQL-style '%' and '_'. Both input lengths are bounded by 31.
        size_t p = 0, star = pattern.npos, retry = 0;
        for (size_t n = 0; n < name.size();) {
            if (p < pattern.size() && pattern[p] == '%') { star = ++p; retry = n; }
            else if (p < pattern.size() && (pattern[p] == '_' || pattern[p] == name[n])) { ++p; ++n; }
            else if (star != pattern.npos) { p = star; n = ++retry; }
            else return false;
        }
        return pattern.find_first_not_of('%', p) == pattern.npos;
    }
    template<class T> static std::span<const uint8_t> bytes(const T& v) {
        return {reinterpret_cast<const uint8_t*>(&v), sizeof(v)};
    }
    uint32_t search(Memory& m, const Regs& r, bool ps4) {
        using namespace batch5_detail;
        std::array<uint64_t,8> cond{};
        std::array<uint64_t,7> result{};
        if (!read(m,r.rdi,cond) || !read(m,r.rsi,result)) return parameter;
        result[0] &= ~uint64_t(UINT32_MAX);
        result[2] &= UINT32_MAX;
        // PS4 storage is absent. Do not follow the nested pointers.
        if (ps4) return write(m,r.rsi,result) ? 0 : parameter;
        const auto key = uint32_t(cond[3]), order = uint32_t(cond[3] >> 32);
        Name pattern{};
        std::array<char,12> title{};
        if ((key > 3 && key != 5) || order > 1 || (cond[1] && !read(m,cond[1],title)) ||
            (cond[2] && !text(m,cond[2],pattern))) return parameter;
        struct Match { Name name{}; Param param; Info info; };
        std::vector<Match> found;
        for (const auto& [id,dir] : saves) {
            if (title[0] || id.first != uint32_t(cond[0]) || !matches(id.second,pattern.data())) continue;
            auto& entry = found.emplace_back(Match{{},dir.saved.param,dir.info(dir.saved)});
            std::copy(id.second.begin(),id.second.end(),entry.name.begin());
        }
        auto rank = [key](const Match& e) -> int64_t {
            if (key == 2 || key == 5) return e.info[key == 5];
            if (key == 1) {
                uint32_t user{};
                std::memcpy(&user, e.param.data()+1280, sizeof(user));
                return user;
            }
            int64_t mtime{};
            std::memcpy(&mtime, e.param.data()+1288, sizeof(mtime));
            return mtime;
        };
        if (key) std::stable_sort(found.begin(),found.end(),[&](const auto& a,const auto& b) { return rank(a)<rank(b); });
        if (order) std::reverse(found.begin(),found.end());
        const size_t count = result[1] ? std::min<size_t>(found.size(),result[2]) : 0;
        result[0] |= found.size();
        result[2] |= uint64_t(count) << 32;
        Outputs outputs(m);
        auto column = [&]<class T>(uint64_t dest, T Match::*field, std::vector<T>& data) {
            if (!dest || !count) return true;
            for (size_t i=0; i<count; ++i) data.push_back(found[i].*field);
            return outputs.add(dest,{reinterpret_cast<const uint8_t*>(data.data()), count*sizeof(T)});
        };
        std::vector<Name> names;
        std::vector<Param> params;
        std::vector<Info> infos;
        return column(result[1],&Match::name,names) && column(result[3],&Match::param,params) &&
               column(result[4],&Match::info,infos) && outputs.add(r.rsi,bytes(result)) && outputs.commit() ? 0 : parameter;
    }

    static uint32_t param(Memory& m, const Regs& r, Param& data, bool get) {
        using namespace batch5_detail;
        struct Field { size_t offset, size; };
        constexpr Field fields[]{{0,1328},{0,128},{128,128},{256,1024},{1280,4},{1288,8}};
        const auto type = uint32_t(r.rsi);
        if (type >= std::size(fields) || !r.rcx) return parameter;
        const auto [offset, size] = fields[type];
        auto dst = std::span(data).subspan(offset,size);
        if (get) {
            Outputs outputs(m);
            return r.rcx >= size && outputs.add(r.rdx,dst) && (!r.r8 || outputs.add(r.r8,bytes(size))) &&
                   outputs.commit() ? 0 : parameter;
        }
        const bool string = type >= 1 && type <= 3;
        const size_t count = string ? std::min<size_t>(size-1,r.rcx) : size;
        Param value{};
        if (count > r.rcx || !valid(r.rdx,count) || m.read(r.rdx,std::span(value).first(count)) != cpu::CopyResult::ok)
            return parameter;
        if (string) std::fill(std::find(value.begin(),value.begin()+count,0),value.begin()+count,0);
        std::copy_n(value.begin(),size,dst.begin());
        if (type != 5) {
            const int64_t now = GuestClock::seconds_now();
            std::memcpy(data.data()+1288,&now,sizeof(now));
        }
        return 0;
    }
    static uint32_t icon(Memory& m, uint64_t at, const std::array<uint64_t,7>& desc, Directory& dir, bool load) {
        using namespace batch5_detail;
        auto& data = dir.current().icon;
        if (load) {
            if (!data) return not_found;
            const uint64_t size = data->size(), n = std::min(desc[1],size);
            Outputs outputs(m);
            return (!n || outputs.add(desc[0],std::span(*data).first(n))) && outputs.add(at+16,bytes(size)) &&
                   outputs.commit() ? 0 : parameter;
        }
        const auto n = std::min(desc[1],desc[2]);
        if (n > icon_limit || n > dir.blocks * 65536) return no_space;
        Bytes staged(n);
        if (n && (!valid(desc[0],n) || m.read(desc[0],staged) != cpu::CopyResult::ok)) return parameter;
        data = std::move(staged);
        return 0;
    }

public:
    bool is_initialized() const { return initializations != 0; }
    template<class A> void checkpoint(A& ar) {
        ar(initializations,next_transaction,saves,events);
        if (saves.size() > limit || events.size() > limit) throw std::runtime_error("invalid_scoped_save_count");
        for (const auto& [id,dir] : saves) {
            if (id.second.empty() || id.second.size() >= 32 || !dir.blocks || dir.blocks > max_blocks)
                throw std::runtime_error("invalid_scoped_save");
        }
    }
    uint32_t initialize() {
        if (initializations == UINT32_MAX) throw std::runtime_error("save_initialization_limit");
        ++initializations;
        return 0;
    }
    uint32_t terminate() {
        if (!initializations) return not_initialized;
        if (initializations == 1 && std::ranges::any_of(saves,[](const auto& e){ return !e.second.point.empty(); }))
            return busy;
        --initializations;
        return 0;
    }
    uint32_t create(bool live_initialized = false) {
        if (!initializations && !live_initialized) return not_initialized;
        if (next_transaction > INT32_MAX) throw std::runtime_error("save_transaction_limit");
        return next_transaction++;
    }
    uint32_t event(Memory& m, uint64_t at) {
        if (!at) return parameter;
        if (events.empty()) return not_found;
        if (!batch5_detail::write(m,at,events.front())) return parameter;
        events.pop_front();
        return 0;
    }
    uint32_t mount(Memory& m, const Regs& r) {
        using namespace batch5_detail;
        std::array<uint64_t,10> q{};
        Name name{};
        if (!r.rsi || !read(m,r.rdi,q) || !directory(m,q[1],name)) return parameter;
        const auto mode = uint32_t(q[4]);
        if (!(mode & 0x27)) throw std::runtime_error("unsupported_save_mount_mode");
        Key id{uint32_t(q[0]),name.data()};
        auto found = saves.find(id);
        const bool fresh = found == saves.end();
        if (!fresh && !found->second.point.empty()) return busy;
        if (!fresh && (mode & 4)) return 0x809f0007;
        if (fresh && !(mode & 0x24)) return not_found;
        const auto blocks = q[2] ? std::min(q[2],max_blocks) : max_blocks;
        std::array<uint64_t,8> result{};
        // Preserve the empty read-only namespace before initialization.
        if (!initializations || (fresh && saves.size() == limit)) {
            result[2] = blocks;
            return write(m,r.rsi,result) ? no_space : parameter;
        }
        for (unsigned i=0; i<16; ++i) {
            auto point = "/savedata" + std::to_string(i);
            if (mounted(point) != saves.end()) continue;
            std::memcpy(result.data(),point.c_str(),point.size()+1);
            result[3] = uint64_t(fresh) << 32;
            if (!write(m,r.rsi,result)) return parameter;
            auto& dir = saves[id];
            if (fresh) dir.blocks = blocks;
            dir.point = std::move(point);
            dir.resource = uint32_t(q[5]);
            return 0;
        }
        return 0x809f000c;
    }
    uint32_t unmount(Memory& m, const Regs& r) {
        const auto mode = uint32_t(r.rdi);
        if (mode != 2 && (mode & ~0x10001u)) throw std::runtime_error("unsupported_save_unmount");
        std::array<char,16> point{};
        if (!text(m,r.rsi,point)) return parameter;
        auto it = mounted(point.data());
        if (it == saves.end()) return not_mounted;
        auto& dir = it->second;
        if ((mode & 0x10000) && events.size() == limit) return busy;
        if (mode == 2 && !dir.staged) throw std::runtime_error("unsupported_save_invalidate");
        if (mode != 2 && dir.staged) dir.saved = std::move(*dir.staged);
        dir.staged.reset();
        dir.point.clear();
        return (mode & 0x10000) ? backup(it->first,&dir,1) : 0;
    }

    uint32_t call(std::string_view nid, Memory& m, const Regs& r,
                  bool live_initialized = false, bool dialog_initialized = false) {
        using namespace batch5_detail;
        const auto& [allocate, release, prepare, commit, remove] = extra_save_nids;
        const auto& [list, save_icon, set_param] = media_save_nids;
        const auto& [copy, transfer, info, get_param, load_icon, ps4] = scoped_save_plugin_nids;
        if (nid == extra_dialog_nids.front()) {
            std::array<uint8_t,120> data{};
            if (dialog_initialized && !read(m,r.rdi,data)) return 0x80b8000d;
            return 0x80b80006;
        }
        if (nid == allocate) return create(live_initialized);
        if (nid == transfer)
            return !r.rsi || write(m,r.rsi,std::array<uint64_t,8>{}) ? not_found : parameter;
        if (nid == ps4) return search(m,r,true);
        if (nid == copy || nid == remove) {
            std::array<uint64_t,8> request{};
            Name name{};
            std::array<char,12> title{};
            if (nid == remove && !initializations && !live_initialized) return not_initialized;
            if (!read(m,r.rdi,request) || !directory(m,request[2],name) ||
                (request[1] && !read(m,request[1],title))) return parameter;
            if (!initializations && !live_initialized) return not_initialized;
            if (title[0]) return not_found;
            Key id{uint32_t(request[0]),name.data()};
            auto it = saves.find(id);
            if (it != saves.end() && !it->second.point.empty()) return busy;
            if (nid == copy) return backup(id,it == saves.end() ? nullptr : &it->second,2);
            return saves.erase(id) ? 0 : not_found;
        }
        if (!initializations && !live_initialized && nid != info && nid != get_param && nid != load_icon)
            return not_initialized;
        if (nid == release) return 0;
        if (nid == list) return search(m,r,false);
        std::array<uint32_t,10> tx{};
        if (nid == commit) {
            if (r.rdi && (!read(m,r.rdi,tx) || tx[1])) return parameter;
            bool any = false;
            for (auto& [_,dir] : saves) {
                if (!dir.staged || dir.resource != tx[0]) continue;
                dir.saved = *dir.staged;
                any = true;
            }
            return any ? 0 : not_mounted;
        }
        if (nid != prepare && nid != info && nid != get_param && nid != set_param && nid != load_icon && nid != save_icon)
            throw std::runtime_error("unsupported_save_call");
        std::array<char,16> point{};
        std::array<uint64_t,7> desc{};
        if (!text(m,r.rdi,point)) return parameter;
        if (nid == prepare && r.rsi && (!read(m,r.rsi,tx) || tx[1])) return parameter;
        if ((nid == get_param || nid == set_param) && !r.rdx) return parameter;
        if ((nid == load_icon || nid == save_icon) && (!read(m,r.rsi,desc) || !desc[0])) return parameter;
        if (nid == info && !r.rsi) return parameter;
        auto it = mounted(point.data());
        if (it == saves.end()) return not_mounted;
        auto& dir = it->second;
        if (nid == prepare) {
            const auto resource = r.rsi ? tx[0] : dir.resource;
            if (dir.staged) return dir.resource == resource ? 0 : busy;
            dir.resource = resource;
            dir.staged = dir.saved;
            return 0;
        }
        if (nid == info) return write(m,r.rsi,dir.info(dir.current())) ? 0 : parameter;
        if (nid == get_param || nid == set_param) return param(m,r,dir.current().param,nid==get_param);
        return icon(m,r.rsi,desc,dir,nid==load_icon);
    }
};
}
