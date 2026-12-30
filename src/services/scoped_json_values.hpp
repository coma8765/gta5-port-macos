#pragma once
#include "services/heap.hpp"
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <set>

namespace ps5::services {
// ps5rs 6122a08e libSceJson2. AnyPS5 7251c7a8 include/Api.hpp and
// Export.cpp 788-817, 850-915, 3082-3093, 3450-3689, 3824-3840, 3942-3950.
inline constexpr std::array<std::string_view,22> json_value_nids{
    "sZIoMRGO+jk","qBMjqyBn3OM","WTtYf+cNnXI","4zrm6VrgIAw",
    "a+W7HHlwpBs","OJPTonqdg0I","5JmzZt8twAo","ERuf9y0DY84",
    "S5JxQnoGF3E","9KUZFjI1IxA","cG1VE2HMl6c","epJ6x2LV0kU",
    "HwDt5lD9Bfo","L1KAkYWml-M","fSGHm9RjN5U","xhAcaIwnrgk",
    "ivMCitpSQNk","+isUKw4zud4","ZCd6IYoD3Bc","0CAesfH963Q",
    "DlWmn2ZQuWY","hoINmSMlYjI"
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
    struct Iterator { uint64_t owner{},data{},position{}; };
    std::map<uint64_t,Iterator> iterators;
    static constexpr size_t limit=65536;
    static constexpr size_t link_size=104,pair_offset=48,value_offset=64;
    static uint64_t head(const Entry& e) { return e.data+(e.kind==3?32:24); }
    static auto member(const Entry& e,uint64_t position) {
        return std::ranges::find_if(e.children,[&](const auto& item) {
            return item.second-value_offset==position;
        });
    }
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
    static Bytes pointer(uint64_t value) {
        Bytes b(8);
        word(b,0,value);
        return b;
    }
    // The iterator points at a link. Its Pair exposes a borrowed String
    // and the very same Value returned by operator[].
    static Bytes link(uint64_t node,const std::string& key,const Entry& value) {
        Bytes b(link_size+key.size()+1);
        word(b,24,node+link_size);
        word(b,32,key.size()|((key.size()+1ull)<<32));
        word(b,pair_offset,node+24);
        std::ranges::copy(value.header,b.begin()+value_offset);
        std::ranges::copy(key,b.begin()+link_size);
        return b;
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
    bool empty() const { return entries.empty() && iterators.empty(); }
    template<class A> void checkpoint(A& ar) {
        ar(entries,iterators);
        if (!ar.loading()) return;
        // Validate the ownership graph before any restored destructor may
        // retire an allocation. Verify live bytes and heap ownership at use.
        constexpr auto bad="invalid_json_checkpoint";
        if (entries.size()+iterators.size()>4096) throw std::runtime_error(bad);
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
                const size_t expected=(e.kind==3?32:24)+(atom.type==5?atom.text.size()+1:link_size);
                if (e.image.size()!=expected) throw std::runtime_error(bad);
                claim(e.data,e.image.size());
            } else if (e.data || !e.image.empty()) throw std::runtime_error(bad);
            for (const auto& [key,ptr]:e.children) {
                const auto found=entries.find(ptr);
                if (key.size()>limit || ptr<=value_offset || !children.insert(ptr).second || found==entries.end() ||
                    found->second.kind!=3 || found->second.model.atom.type==7)
                    throw std::runtime_error(bad);
                // The child claims its own 32-byte header.
                claim(ptr-value_offset,value_offset);
                claim(ptr+32,link_size-value_offset-32+key.size()+1);
            }
        }
        for (const auto& [p,it]:iterators) {
            claim(p,8);
            if (it.data) claim(it.data,8);
            else if (it.position) throw std::runtime_error(bad);
            if (!it.owner) continue; // Owner was retired. Only destruction is valid.
            auto found=entries.find(it.owner);
            if (found==entries.end() || found->second.model.atom.type!=7) throw std::runtime_error(bad);
            const auto& e=found->second;
            if (it.data && it.position!=head(e) && member(e,it.position)==e.children.end())
                throw std::runtime_error(bad);
        }
        uint64_t last{};
        for (auto [p,n]:spans) {
            if (p<=last) throw std::runtime_error(bad);
            last=p+(n-1);
        }
    }
    uint64_t dispatch(std::string_view nid,cpu::GuestMemory& m,const cpu::Registers& r,Heap& heap) {
        const auto& [from_string,init,destroy,assign,copy_object,object_init,object_destroy,
            index,parse,str_init,str_destroy,string_of,lookup,c_str,size,begin,end,unequal,
            dereference,str_copy,advance,iter_destroy]=json_value_nids;
        const auto a=r.rdi,b=r.rsi;
        auto get=[&](uint64_t addr,uint32_t kind)->Entry& {
            auto it=entries.find(addr);
            if (it==entries.end() || it->second.kind!=kind) throw std::runtime_error("unknown_json_object");
            auto& e=it->second;
            verify(m,heap,addr,e);
            for (auto& [key,p]:e.children) {
                const auto& child=entries.at(p);
                const auto node=p-value_offset;
                const auto expected=link(node,key,child);
                if (!heap.owns(node,expected.size()) || bytes(node,expected.size(),m)!=expected)
                    throw std::runtime_error("invalid_json_child");
                verify(m,heap,p,child);
            }
            return e;
        };
        auto string_value=[&](uint64_t at)->std::pair<const std::string&,uint64_t> {
            for (const auto& [addr,item]:entries) {
                if (item.kind==3 && item.model.atom.type==5 && item.data==at)
                    return {get(addr,3).model.atom.text,at+32};
                for (const auto& [key,p]:item.children)
                    if (p-value_offset+pair_offset==at) {
                        get(addr,item.kind);
                        return {key,p-value_offset+link_size};
                    }
            }
            const auto& s=get(at,1);
            return {s.model.atom.text,s.data+24};
        };
        if (nid==c_str) return string_value(a).second;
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
        auto aliases=[&](uint64_t at,size_t n) {
            for (const auto& [p,e]:entries) {
                if (overlap(at,n,p,e.header.size()) || (e.data && overlap(at,n,e.data,e.image.size())))
                    return true;
                for (const auto& [key,ptr]:e.children)
                    if (overlap(at,n,ptr-value_offset,link_size+key.size()+1)) return true;
            }
            for (const auto& [p,it]:iterators)
                if (overlap(at,n,p,8) || (it.data && overlap(at,n,it.data,8))) return true;
            return false;
        };
        auto require_target=[&](size_t width,bool create) {
            if (!a || a>UINT64_MAX-(width-1) || (heap.overlaps_arena(a,width) && !heap.contains(a,width)))
                throw std::runtime_error("invalid_json_target");
            if (create && aliases(a,width)) throw std::runtime_error("json_target_alias");
        };
        if (nid==size || nid==begin || nid==end) {
            // A parsed Value embeds its Object wrapper at the payload address.
            auto owner=nid==size?a:b;
            uint32_t kind=2;
            for (const auto& [p,e]:entries)
                if (e.kind==3 && e.model.atom.type==7 && e.data==owner) {
                    owner=p;
                    kind=3;
                    break;
                }
            const auto& e=get(owner,kind);
            if (nid==size) return e.children.size();
            if (entries.size()+iterators.size()>=4096) throw std::runtime_error("json_iterator_limit");
            require_target(8,true);
            const auto pos=nid==begin && !e.children.empty()?e.children.begin()->second-value_offset:head(e);
            const auto data=heap.malloc(8);
            try {
                if (data && aliases(data,8)) throw std::runtime_error("json_heap_alias");
                iterators.emplace(a,Iterator{owner,data,data?pos:0});
                if (data) write(m,data,pointer(pos));
                write(m,a,pointer(data));
            } catch (...) {
                iterators.erase(a);
                heap.free(data);
                throw;
            }
            return a;
        }
        if (nid==unequal || nid==dereference || nid==advance || nid==iter_destroy) {
            auto iterator=[&](uint64_t p)->Iterator& {
                auto found=iterators.find(p);
                if (found==iterators.end()) throw std::runtime_error("unknown_json_iterator");
                auto& it=found->second;
                if ((heap.overlaps_arena(p,8) && !heap.contains(p,8)) || bytes(p,8,m)!=pointer(it.data) ||
                    (it.data && (!heap.owns(it.data,8) || bytes(it.data,8,m)!=pointer(it.position))) ||
                    (nid!=iter_destroy && !it.owner)) throw std::runtime_error("stale_json_iterator");
                if (nid!=iter_destroy) get(it.owner,entries.at(it.owner).kind);
                return it;
            };
            auto& it=iterator(a);
            if (nid==iter_destroy) {
                write(m,a,Bytes(8));
                heap.free(it.data);
                iterators.erase(a);
                return r.rax;
            }
            if (nid==unequal) {
                const auto& other=iterator(b);
                return it.data && other.data && it.position!=other.position;
            }
            if (!it.data && nid==advance) return a;
            const auto& e=entries.at(it.owner);
            auto current=member(e,it.position);
            if (current==e.children.end()) throw std::runtime_error("json_iterator_end");
            if (nid==dereference) return it.position+pair_offset;
            const auto next=++current==e.children.end()?head(e):current->second-value_offset;
            write(m,it.data,pointer(next));
            it.position=next;
            return a;
        }
        const bool deleting=nid==destroy || nid==object_destroy || nid==str_destroy;
        const bool create=nid==init || nid==object_init || nid==copy_object || nid==from_string ||
            nid==str_init || nid==str_copy;
        if (!create && !deleting && nid!=assign && nid!=parse && nid!=index)
            throw std::runtime_error("unsupported_json_value_call");
        const uint32_t kind=(nid==str_init || nid==str_destroy || nid==str_copy)?1:
            (nid==copy_object || nid==object_init || nid==object_destroy || nid==index)?2:3;
        const size_t width=kind==3?32:8;
        require_target(width,create);
        auto* old=create?nullptr:&get(a,kind);
        bool child=false;
        for (auto& [p,e]:entries)
            for (auto& [key,ptr]:e.children) if (ptr==a) child=true;
        if (child && deleting) throw std::runtime_error("json_borrowed_destroy");
        auto retire=[&] {
            for (auto& [p,it]:iterators) if (it.owner==a) it.owner=0;
            for (auto& [key,p]:old->children) {
                heap.free(entries.at(p).data);
                heap.free(p-value_offset);
                entries.erase(p);
            }
            heap.free(old->data);
        };
        if (deleting) {
            write(m,a,Bytes(width));
            retire();
            entries.erase(a);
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
            else if (nid==from_string || nid==str_copy) model.atom={5,0,string_value(b).first};
            else if (nid==object_init) model.atom.type=7;
            else if (nid==copy_object || nid==assign) {
                auto& source=get(b,kind);
                model.atom=source.model.atom;
                for (auto& [k,p]:source.children) model.members.emplace(k,entries.at(p).model.atom);
            } else if (nid==index) {
                insert=string_value(b).first;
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
            if (aliases(p,n)) throw std::runtime_error("json_heap_alias");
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
                e.image.resize(shift+24+(atom.type==5?n:link_size));
                e.data=allocate(e.image.size());
                word(e.header,tag==3?16:0,e.data);
                if (shift) word(e.image,0,e.data+shift);
                if (atom.type==5) {
                    word(e.image,shift,e.data+shift+24);
                    word(e.image,shift+8,atom.text.size()|(uint64_t(n)<<32));
                    std::ranges::copy(atom.text,e.image.begin()+shift+24);
                    write(m,e.data,e.image);
                } else {
                    word(e.image,shift,head(e));
                    e.image[shift+24+97]=1; // End sentinel nil flag.
                }
            }
            return e;
        };
        try {
            if (entries.size()+iterators.size()+model.members.size()+1>4096) throw Exhausted{};
            std::map<uint64_t,Entry> pending;
            auto next=nid==index?*old:build(model.atom,kind);
            if (nid==index) model.members.emplace(insert,Atom{});
            uint64_t result=nid==assign?a:nid==parse?0:r.rax;
            for (auto& [key,value]:model.members) {
                const auto node=allocate(link_size+key.size()+1),p=node+value_offset;
                auto item=build(value,3);
                write(m,node,link(node,key,item));
                pending.emplace(p,std::move(item));
                next.children.emplace(key,p);
                if (nid==index) result=p;
            }
            if (next.model.atom.type==7) {
                word(next.image,kind==3?16:8,next.children.size());
                const auto offset=head(next)-next.data;
                const auto& c=next.children;
                word(next.image,offset+8,c.empty()?head(next):c.begin()->second-value_offset);
                word(next.image,offset+16,c.empty()?head(next):c.rbegin()->second-value_offset);
            }
            auto& root=pending.emplace(a,std::move(next)).first->second;
            if (root.model.atom.type==7) write(m,root.data,root.image);
            if (nid!=index) write(m,a,root.header);
            if (old && nid!=index) retire();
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
