#pragma once
#include "services/heap.hpp"
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <set>

namespace ps5::services {
// ps5rs 6122a08e libSceJson2. AnyPS5 7251c7a8 include/Api.hpp and
// Export.cpp 3082-3093, 3450-3484, 3602-3689, 3824-3840, 3942-3950.
inline constexpr std::array<std::string_view,14> json_value_nids{
    "sZIoMRGO+jk","qBMjqyBn3OM","WTtYf+cNnXI","4zrm6VrgIAw",
    "a+W7HHlwpBs","OJPTonqdg0I","5JmzZt8twAo","ERuf9y0DY84",
    "S5JxQnoGF3E","9KUZFjI1IxA","cG1VE2HMl6c","epJ6x2LV0kU",
    "HwDt5lD9Bfo","L1KAkYWml-M"
};

// Bounded flat JSON. Unsupported grammar is distinct from malformed input.
// The guest-visible String/Text and Value layouts are kept in guest memory.
// Object storage is opaque and indexed per session, with stable Value addresses.
class ScopedJsonValues {
    using Bytes=std::vector<uint8_t>;
    struct Atom {
        uint32_t type{};
        uint64_t bits{};
        std::string text;
        template<class A> void checkpoint(A& ar) { ar(type,bits,text); }
    };
    struct Model {
        Atom atom;
        std::map<std::string,Atom> members;
        template<class A> void checkpoint(A& ar) { ar(atom,members); }
    };
    struct Entry {
        uint32_t kind{}; // 1 String, 2 Object, 3 Value
        Model model;
        Bytes header;
        uint64_t data{};
        Bytes image;
        std::map<std::string,uint64_t> children;
        template<class A> void checkpoint(A& ar) { ar(kind,model,header,data,image,children); }
    };
    std::map<uint64_t,Entry> entries;
    static constexpr size_t limit=65536;
    struct Syntax {};
    struct Exhausted {};
    struct Parser {
        std::string_view s;
        void space() {
            const auto n=s.find_first_not_of(" \t\r\n");
            s.remove_prefix(std::min(s.size(),n));
        }
        bool take(std::string_view token) {
            space();
            if (!s.starts_with(token)) return false;
            s.remove_prefix(token.size());
            return true;
        }
        std::string string() {
            if (!take("\"")) throw Syntax{};
            std::string out;
            while (!s.empty()) {
                auto ch=s.front();
                s.remove_prefix(1);
                if (ch=='"') return out;
                if (uint8_t(ch)<32) throw Syntax{};
                if (ch=='\\') {
                    if (s.empty()) throw Syntax{};
                    if (s.front()=='u') throw std::runtime_error("unsupported_json_unicode_escape");
                    const auto i=std::string_view("\"\\/bfnrt").find(s.front());
                    if (i==s.npos) throw Syntax{};
                    ch="\"\\/\b\f\n\r\t"[i];
                    s.remove_prefix(1);
                }
                out+=ch;
            }
            throw Syntax{};
        }
        Atom scalar() {
            if (take("null")) return {};
            if (take("false")) return {1,0,{}};
            if (take("true")) return {1,1,{}};
            if (s.starts_with('"')) return {5,0,string()};
            if (s.starts_with('[') || s.starts_with('{')) throw std::runtime_error("unsupported_json_nested");
            const bool negative=s.starts_with('-');
            const auto digits=s.substr(negative);
            if (digits.empty() || digits.front()<'0' || digits.front()>'9') throw Syntax{};
            if (digits.starts_with('0') && digits.size()>1 && digits[1]>='0' && digits[1]<='9') throw Syntax{};
            uint64_t value{};
            const auto [ptr,ec]=std::from_chars(digits.data(),digits.data()+digits.size(),value);
            s.remove_prefix(size_t(ptr-s.data()));
            if (ec!=std::errc{} || (negative && value>(1ull<<63)) || s.starts_with('.') ||
                s.starts_with('E') || s.starts_with('e')) throw std::runtime_error("unsupported_json_number");
            return {negative?2u:3u,negative?0-value:value,{}};
        }
        Model parse() {
            Model model{};
            if (take("{")) {
                model.atom.type=7;
                if (!take("}")) {
                    do {
                        auto key=string();
                        if (!take(":")) throw Syntax{};
                        if (!model.members.emplace(key,scalar()).second)
                            throw std::runtime_error("unsupported_json_duplicate_key");
                        if (model.members.size()>256) throw Exhausted{};
                    } while (take(","));
                    if (!take("}")) throw Syntax{};
                }
            } else model.atom=scalar();
            space();
            if (!s.empty()) throw Syntax{};
            return model;
        }
    };
    static Bytes bytes(uint64_t at, size_t size,cpu::GuestMemory& m) {
        Bytes b(size);
        if (!at || at>UINT64_MAX-(size-1) || m.read(at,b)!=cpu::CopyResult::ok)
            throw std::runtime_error("invalid_json_read");
        return b;
    }
    static std::string text(uint64_t at,cpu::GuestMemory& m) {
        std::string result;
        if (!at) return result;
        for (size_t i=0;i<limit;++i) {
            uint8_t ch{};
            if (i>UINT64_MAX-at || m.read(at+i,{&ch,1})!=cpu::CopyResult::ok)
                throw std::runtime_error("invalid_json_text");
            if (!ch) return result;
            result+=char(ch);
        }
        throw std::runtime_error("json_text_limit");
    }
    static void word(Bytes& bytes,size_t offset,uint64_t value) {
        std::memcpy(bytes.data()+offset,&value,8);
    }
    static void write(cpu::GuestMemory& m,uint64_t at,const Bytes& b) {
        if (!at || at>UINT64_MAX-(b.size()-1) || m.write(at,b)!=cpu::CopyResult::ok)
            throw std::runtime_error("invalid_json_write");
    }
    static void verify(cpu::GuestMemory& m, Heap& heap,uint64_t addr,const Entry& entry) {
        if ((heap.overlaps_arena(addr,entry.header.size()) && !heap.contains(addr,entry.header.size())) ||
            bytes(addr,entry.header.size(),m)!=entry.header ||
            (entry.data && (!heap.owns(entry.data,entry.image.size()) ||
              bytes(entry.data,entry.image.size(),m)!=entry.image)))
            throw std::runtime_error("stale_json_object");
    }
    static bool overlap(uint64_t a,size_t n,uint64_t b,size_t m) {
        return a<b ? b-a<n : a-b<m;
    }
public:
    bool empty() const { return entries.empty(); }
    template<class A> void checkpoint(A& ar) {
        ar(entries);
        if (!ar.loading()) return;
        // Validate the ownership graph before any restored destructor may
        // retire an allocation. Verify live bytes and heap ownership at use.
        constexpr auto bad="invalid_json_checkpoint";
        if (entries.size()>4096) throw std::runtime_error(bad);
        std::set<uint64_t> children;
        std::map<uint64_t,size_t> spans;
        auto claim=[&](uint64_t p,size_t n) {
            if (!p || !n || p>UINT64_MAX-(n-1) || !spans.emplace(p,n).second)
                throw std::runtime_error(bad);
        };
        for (const auto& [p,e]:entries) {
            const auto& atom=e.model.atom;
            if (e.kind<1 || e.kind>3 || e.header.size()!=(e.kind==3?32:8) ||
                (e.kind==1 && atom.type!=5) || (e.kind==2 && atom.type!=7) ||
                (atom.type>3 && atom.type!=5 && atom.type!=7) || atom.text.size()>limit ||
                e.children.size()>256 || (!e.children.empty() && atom.type!=7) ||
                !e.model.members.empty()) throw std::runtime_error(bad);
            claim(p,e.header.size());
            if (atom.type==5 || atom.type==7) {
                const size_t expected=(e.kind==3?32:24)+(atom.type==5?atom.text.size()+1:0);
                if (e.image.size()!=expected) throw std::runtime_error(bad);
                claim(e.data,e.image.size());
            } else if (e.data || !e.image.empty()) throw std::runtime_error(bad);
            for (const auto& [key,ptr]:e.children) {
                const auto found=entries.find(ptr);
                if (key.size()>limit || !children.insert(ptr).second || found==entries.end() ||
                    found->second.kind!=3 || found->second.model.atom.type==7)
                    throw std::runtime_error(bad);
            }
        }
        uint64_t last{};
        for (auto [p,n]:spans) {
            if (p<=last) throw std::runtime_error(bad);
            last=p+(n-1);
        }
    }
    uint64_t dispatch(std::string_view nid,cpu::GuestMemory& m,const cpu::Registers& r,Heap& heap) {
        const auto& [from_string,init,destroy,assign,copy_object,object_init,object_destroy,
            index,parse,str_init,str_destroy,string_of,lookup,c_str]=json_value_nids;
        const auto a=r.rdi,b=r.rsi;
        auto get=[&](uint64_t addr,uint32_t kind)->Entry& {
            auto it=entries.find(addr);
            if (it==entries.end() || it->second.kind!=kind) throw std::runtime_error("unknown_json_object");
            auto& e=it->second;
            verify(m,heap,addr,e);
            for (auto& [key,p]:e.children) {
                const auto& child=entries.at(p);
                if (!heap.owns(p,32)) throw std::runtime_error("invalid_json_child");
                verify(m,heap,p,child);
                (void)key;
            }
            return e;
        };
        // A borrowed String inside a Value has its own String header.
        auto string_entry=[&](uint64_t at)->const Entry& {
            for (const auto& [addr,item]:entries)
                if (item.kind==3 && item.model.atom.type==5 && item.data==at)
                    return get(addr,3);
            return get(at,1);
        };
        if (nid==c_str) {
            const auto& s=string_entry(a);
            return s.data+(s.kind==3?32:24);
        }
        if (nid==string_of) {
            auto& e=get(a,3);
            if (e.model.atom.type!=5) throw std::runtime_error("unsupported_json_default_string");
            return e.data;
        }
        if (nid==lookup) {
            const auto& e=get(a,3);
            auto it=e.children.find(text(b,m));
            if (it==e.children.end()) throw std::runtime_error("unsupported_json_default_value");
            return it->second;
        }
        const bool deleting=nid==destroy || nid==object_destroy || nid==str_destroy;
        const bool create=nid==init || nid==object_init || nid==copy_object || nid==from_string || nid==str_init;
        if (!create && !deleting && nid!=assign && nid!=parse && nid!=index)
            throw std::runtime_error("unsupported_json_value_call");
        const uint32_t kind=(nid==str_init || nid==str_destroy)?1:
            (nid==copy_object || nid==object_init || nid==object_destroy || nid==index)?2:3;
        const size_t width=kind==3?32:8;
        if (!a || a>UINT64_MAX-(width-1) ||
            (heap.overlaps_arena(a,width) && !heap.contains(a,width))) throw std::runtime_error("invalid_json_target");
        if (create) {
            for (auto& [p,e]:entries)
                if (overlap(a,width,p,e.header.size()) || (e.data && overlap(a,width,e.data,e.image.size())))
                    throw std::runtime_error("json_target_alias");
        }
        auto* old=create?nullptr:&get(a,kind);
        bool child=false;
        for (auto& [p,e]:entries)
            for (auto& [key,ptr]:e.children) if (ptr==a) child=true;
        if (child && deleting) throw std::runtime_error("json_borrowed_destroy");
        if (deleting) {
            write(m,a,Bytes(width));
            for (auto& [key,p]:old->children) {
                heap.free(entries.at(p).data);
                heap.free(p);
                entries.erase(p);
            }
            const auto data=old->data;
            entries.erase(a);
            heap.free(data);
            return r.rax;
        }
        if (nid==assign && a==b) return a;
        Model model{};
        std::string insert;
        try {
            if (nid==parse) {
                if (!r.rdx) throw Syntax{};
                if (r.rdx>limit || overlap(a,width,b,r.rdx)) throw std::runtime_error("invalid_json_parse_span");
                auto raw=bytes(b,r.rdx,m);
                model=Parser{{reinterpret_cast<const char*>(raw.data()),raw.size()}}.parse();
            } else if (nid==str_init) model.atom={5,0,text(b,m)};
            else if (nid==from_string) model.atom=string_entry(b).model.atom;
            else if (nid==object_init) model.atom.type=7;
            else if (nid==copy_object || nid==assign) {
                auto& source=get(b,kind);
                model.atom=source.model.atom;
                for (auto& [k,p]:source.children) model.members.emplace(k,entries.at(p).model.atom);
            } else if (nid==index) {
                insert=string_entry(b).model.atom.text;
                if (auto it=old->children.find(insert);it!=old->children.end()) return it->second;
                if (old->children.size()>=256) throw Exhausted{};
            }
            if (model.atom.text.size()>limit) throw Exhausted{};
            if (child && model.atom.type==7) throw std::runtime_error("unsupported_json_nested");
        } catch (Syntax&) { return 0x80848101; }
        catch (Exhausted&) { return 0x80848102; }
        std::vector<uint64_t> reserved;
        reserved.reserve(516);
        auto allocate=[&](size_t n) {
            auto p=heap.malloc(n);
            if (!p) throw Exhausted{};
            reserved.push_back(p);
            for (const auto& [addr,item]:entries)
                if (overlap(addr,item.header.size(),p,n) || (item.data && overlap(item.data,item.image.size(),p,n)))
                    throw std::runtime_error("json_heap_alias");
            return p;
        };
        auto build=[&](const Atom& atom,uint32_t tag) {
            Entry e{};
            e.kind=tag;
            e.model.atom=atom;
            e.header.resize(tag==3?32:8);
            if (tag==3) {
                word(e.header,16,atom.bits);
                word(e.header,24,uint64_t(atom.type)<<32);
            }
            const unsigned shift=tag==3?8:0;
            if (atom.type==5 || atom.type==7) {
                const auto n=atom.text.size()+1;
                e.image.resize(shift+24+(atom.type==5?n:0));
                e.data=allocate(e.image.size());
                word(e.header,tag==3?16:0,e.data);
                if (shift) word(e.image,0,e.data+shift);
                if (atom.type==5) {
                    word(e.image,shift,e.data+shift+24);
                    word(e.image,shift+8,atom.text.size()|(uint64_t(n)<<32));
                    std::ranges::copy(atom.text,e.image.begin()+shift+24);
                }
                write(m,e.data,e.image);
            }
            return e;
        };
        try {
            if (entries.size()+model.members.size()+1>4096) throw Exhausted{};
            std::map<uint64_t,Entry> pending;
            auto next=nid==index?*old:build(model.atom,kind);
            if (nid==index) model.members.emplace(insert,Atom{});
            uint64_t result=nid==assign?a:nid==parse?0:r.rax;
            for (auto& [key,value]:model.members) {
                auto p=allocate(32);
                auto item=build(value,3);
                write(m,p,item.header);
                pending.emplace(p,std::move(item));
                next.children.emplace(key,p);
                if (nid==index) result=p;
            }
            if (next.model.atom.type==7)
                word(next.image,kind==3?16:8,next.children.size());
            auto& root=pending.emplace(a,std::move(next)).first->second;
            for (auto& [p,e]:pending)
                if (p!=a && entries.contains(p)) throw std::runtime_error("json_heap_alias");
            if (root.model.atom.type==7) write(m,root.data,root.image);
            if (nid!=index) write(m,a,root.header);
            if (old && nid!=index) {
                for (auto& [key,p]:old->children) {
                    heap.free(entries.at(p).data);
                    heap.free(p);
                    entries.erase(p);
                }
                heap.free(old->data);
            }
            entries.erase(a);
            entries.merge(pending);
            return result;
        } catch (Exhausted&) {
            for (auto p:reserved) heap.free(p);
            if (nid==parse) return 0x80848102;
            throw std::runtime_error("json_heap_exhausted");
        } catch (...) {
            for (auto p:reserved) heap.free(p);
            throw;
        }
    }
};
}
