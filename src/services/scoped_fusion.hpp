#pragma once
#include "services/scoped_shader.hpp"

namespace ps5::services {
// AnyPS5 7251c7a8, libSceAgc/Misc/src/ShaderFusion.cpp. The guest owns
// the fixed result and SH scratch. Never follow unregistered guest pointers.
struct ScopedFusion {
    using Image = ScopedShader::Image;
    using Entry = ScopedShader::Entry;
    using View = std::span<const uint8_t>;
    static constexpr uint32_t incompatible = 0x8a6c0008u;
    static constexpr auto bad_half = "invalid_agc_shader_half";
    static constexpr auto bad_program = "invalid_agc_shader_program";
    static constexpr auto bad_output = "invalid_agc_fusion_output";
    cpu::GuestMemory& memory;
    const cpu::Registers& r;
    ScopedShader& shaders;

    static void require(bool ok, const char* message) {
        if (!ok) throw std::runtime_error(message);
    }
    template<class T = uint32_t> static T get(View bytes, size_t offset) {
        require(offset <= bytes.size() && sizeof(T) <= bytes.size()-offset, bad_half);
        return ScopedShader::get<T>(bytes, offset);
    }
    template<class T> static void put(Image& bytes, size_t offset, T value) {
        require(offset <= bytes.size() && sizeof(T) <= bytes.size()-offset, bad_half);
        std::memcpy(bytes.data()+offset, &value, sizeof(value));
    }
    Image read(uint64_t address, size_t bytes, const char* message) const {
        Image result(bytes);
        require(memory.read(address, result) == cpu::CopyResult::ok, message);
        return result;
    }
    const Entry& half(uint64_t at, auto&& owned) const {
        auto it = shaders.live.find(at);
        require(it != shaders.live.end(), bad_half);
        const auto& item = it->second;
        require(owned(at,item.image.size(),false) && owned(item.record.code,item.code_size,true) &&
                read(at,item.image.size(),bad_half)==item.image, bad_half);
        return item;
    }
    // Registered section ranges were validated at relocation or restore.
    static View section(const Entry& item, size_t field, size_t bytes) {
        if (!bytes) return {};
        const size_t offset = get<uint64_t>(item.image,field)-item.record.header;
        require(offset <= item.image.size() && bytes <= item.image.size()-offset,bad_half);
        return View(item.image).subspan(offset,bytes);
    }
    static View registers(const Entry& item) {
        return section(item,32,8u*item.image[92]);
    }
    static size_t reg(View regs, uint32_t offset, unsigned skip = 0) {
        for (size_t i=0;i<regs.size();i+=8)
            if (get(regs,i)==offset && !skip--) return i+4;
        throw std::runtime_error("invalid_agc_shader_register");
    }
    static void address_pair(Image& sh, uint32_t lo, uint64_t address) {
        const size_t low=reg(sh,lo), high=reg(sh,lo+1);
        require(high==low+8 && !(address&255) && address<ScopedShader::end,bad_program);
        put(sh,low,uint32_t(address>>8));
        put(sh,high,(get(sh,high)&0xffffff00u)|uint32_t(address>>40));
    }
    static Image merge(const Entry& front, const Entry& back, bool gs) {
        const auto a=registers(front), b=registers(back);
        Image result(b.begin(),b.end());
        const uint32_t first=gs ? 0x8a : 0x10a;
        const auto a1=get(a,reg(a,first)), a2=get(a,reg(a,first+1));
        const auto b1=get(b,reg(b,first)), b2=get(b,reg(b,first+1));
        const auto va=4*((a1&63)+1), vb=4*((b1&63)+1);
        const auto ta=va+8*(a2>>28), tb=vb+8*(b2>>28);
        const auto shared=std::max(va,vb)>=std::max(ta,tb) ? 0u :
            (std::max(ta,tb)-std::min(ta,tb)+7)/64;
        auto maximum=[](uint32_t x,uint32_t y,uint32_t mask) {
            return (y&~mask)|std::max(x&mask,y&mask);
        };
        uint32_t r1=maximum(a1,b1,63);
        r1=maximum(a1,r1,3u<<(gs ? 29 : 28));
        const uint32_t mask=0x0800003eu | (gs ? 1u<<18 : 0u);
        uint32_t r2=(b2&~(mask|0xf0000000u))|(a2&mask)|(shared<<28);
        if (gs) r2=maximum(a2,r2,3u<<16);
        if (!gs) {
            for(unsigned i=0;i<2;++i) put(result,reg(b,0x100,i),get(a,reg(a,0x100,i)));
            address_pair(result,0x148,front.record.code);
        }
        for (size_t i=0;i<b.size();i+=8) {
            if (get(b,i)==first && (gs || i+4==reg(b,first))) put(result,i+4,r1);
            if (get(b,i)==first+1 && (gs || i+4==reg(b,first+1))) put(result,i+4,r2);
        }
        return result;
    }
    void output(uint64_t at,size_t n,size_t align) const {
        require(at && !(at%align) && at<=ScopedShader::end-n &&
                !shaders.hits_header(at,n) && !shaders.hits_code(at,n),bad_output);
    }
    void publish(View header, View scratch) const {
        const auto original=read(r.rcx,scratch.size(),bad_output);
        require(memory.write(r.rcx,scratch)==cpu::CopyResult::ok,bad_output);
        try {
            require(memory.write(r.rdi,header)==cpu::CopyResult::ok,bad_output);
        } catch (...) {
            require(memory.write(r.rcx,original)==cpu::CopyResult::ok,"shader_rollback_failed");
            throw;
        }
    }
    // The trailer records the executable extent. Exclude code-end padding
    // and the final indirect transfer, then fall through NOPs into the back.
    Image link(const Entry& front,const Entry& back,size_t& offset) const {
        auto code=read(front.record.code,front.code_size,bad_program);
        require(code.size()>=24,bad_program);
        size_t trailer=code.size()-24;
        while (std::memcmp(code.data()+trailer,"barefoot",8)) {
            require(trailer!=0,bad_program);
            --trailer;
        }
        const size_t bytes=get(code,trailer+20);
        require(bytes && !(bytes%4) && bytes<=trailer,bad_program);
        size_t end=bytes;
        while (end && get(code,end-4)==0xbf9f0000u) end-=4;
        require(end && (get(code,end-4)==0xbe802006u || get(code,end-4)==0xbefd2106u),bad_program);
        end-=4;
        offset=(end+255)&~size_t{255};
        require(offset+back.code_size<=ScopedShader::max_code,bad_program);
        // Embedded front constants require instruction-aware PC relocation.
        // Never silently discard them, or scan literal words as opcodes.
        require(!get(front.image,72),"unsupported_agc_fusion_constants");
        code.resize(offset+back.code_size);
        for (size_t i=end;i<offset;i+=4) put(code,i,0xbf800000u);
        require(memory.read(back.record.code,std::span(code).subspan(offset))==cpu::CopyResult::ok,bad_program);
        return code;
    }
    static Image metadata(const Entry& front, const Entry& back, const Image& sh, size_t bytes) {
        Image header(back.image.begin(),back.image.begin()+96);
        header[90]=2;
        put(header,16,uint64_t{});
        put(header,68,uint32_t(bytes));
        put(header,80,get(front.image,80));
        put(header,84,std::max(get<uint16_t>(front.image,84),get<uint16_t>(back.image,84)));
        // Build a self-contained relative header; the standard registration
        // relocator validates the same nested fields on checkpoint restore.
        auto append=[&](size_t field,View src,size_t alignment) {
            size_t at=(header.size()+alignment-1)&~(alignment-1);
            require(at+src.size()<=ScopedShader::max_header,bad_half);
            header.resize(at);
            put(header,field,src.empty()?uint64_t{}:uint64_t(at-field));
            header.insert(header.end(),src.begin(),src.end());
            return at;
        };
        append(32,sh,4);
        append(24,section(back,24,8u*back.image[91]),4);
        append(40,section(back,40,get<uint16_t>(back.image,88)),4);
        append(48,section(front,48,4ull*get(front.image,80)),4);
        append(56,section(back,56,4u*get<uint16_t>(back.image,86)),4);
        const bool has_user=get<uint64_t>(back.image,8)!=0;
        const auto user=append(8,section(back,8,has_user?56:0),8);
        if (has_user) {
            const auto old=get<uint64_t>(back.image,8)-back.record.header;
            for (unsigned i=0;i<5;++i)
                append(user+8*i,section(back,old+8*i,2u*get<uint16_t>(back.image,old+44+2*i)),2);
        }
        put(header,64,uint32_t(header.size()));
        return header;
    }
    uint32_t geometry(const Entry& front,const Entry& back,Image& sh,
                      auto&& owned,auto&& allocate,auto&& release) {
        size_t offset{};
        const Image code=link(front,back,offset);
        auto header=metadata(front,back,sh,code.size());
        const size_t header_start=(code.size()+7)&~size_t{7};
        const size_t total=header_start+header.size();
        auto build=[&](uint64_t base) {
            Entry pending{{base+header_start,base,2},uint32_t(code.size()),header};
            auto relocated=sh;
            address_pair(relocated,0x88,base+offset);
            std::copy(relocated.begin(),relocated.end(),pending.image.begin()+96);
            pending.pair=ScopedShader::relocate(pending.image,base+header_start,base,0);
            return pending;
        };
        auto emit=[&](const Entry& entry) {
            Image result(entry.image.begin(),entry.image.begin()+96);
            put(result,32,r.rcx);
            publish(result,registers(entry));
        };
        const auto key=std::pair{front.record.header,back.record.header};
        if (auto cached=shaders.fusions.find(key); cached!=shaders.fusions.end()) {
            const auto& item=shaders.live.at(cached->second);
            const auto base=item.record.code;
            if (item.code_size==code.size() && item.record.header==base+header_start &&
                owned(base,code.size(),true) && owned(item.record.header,header.size(),false) &&
                item.image==build(base).image && read(item.record.header,header.size(),bad_half)==item.image &&
                read(base,code.size(),bad_program)==code) {
                emit(item);
                return 0;
            }
        }
        require(shaders.live.size()<shaders.max_entries &&
                header.size()<=shaders.max_metadata-shaders.retained,"shader_registration_limit");
        const uint64_t base=allocate(total);
        require(base,"shader_registration_limit");
        try {
            output(base,total,256);
            require(!ScopedShader::overlaps(base,total,r.rdi,96) &&
                    !ScopedShader::overlaps(base,total,r.rcx,sh.size()) &&
                    owned(base,code.size(),true) && owned(base+header_start,header.size(),false),bad_output);
            auto pending=build(base);
            const auto saved=read(base,total,bad_output);
            Image block(total);
            std::copy(code.begin(),code.end(),block.begin());
            std::copy(pending.image.begin(),pending.image.end(),block.begin()+header_start);
            const auto address=base+header_start;
            auto [cache,created]=shaders.fusions.try_emplace(key,0);
            bool written=false;
            try {
                shaders.live.emplace(address,pending);
                shaders.index(pending,true);
                require(memory.write(base,block)==cpu::CopyResult::ok,bad_output);
                written=true;
                emit(pending);
            } catch (...) {
                shaders.index(pending,false);
                shaders.live.erase(address);
                if (created) shaders.fusions.erase(cache);
                if (written) require(memory.write(base,saved)==cpu::CopyResult::ok,"shader_rollback_failed");
                throw;
            }
            cache->second=address;
            shaders.retained+=header.size();
        } catch (...) {
            release(base,total);
            throw;
        }
        return 0;
    }
    uint32_t run(auto&& owned, auto&& allocate, auto&& release) {
        const auto& front=half(r.rsi,owned);
        const auto& back=half(r.rdx,owned);
        const bool gs=front.record.type==4;
        if ((!gs && front.record.type!=5) || back.record.type!=front.record.type+2) return incompatible;
        auto stages=[](const Entry& item) {
            require(get<uint16_t>(item.image,88)>=16,bad_half);
            return get(section(item,40,16),12);
        };
        if ((stages(front)^stages(back)) & (1u<<(gs ? 22 : 21))) return incompatible;
        auto sh=merge(front,back,gs);
        output(r.rdi,96,8);
        output(r.rcx,sh.size(),4);
        require(!ScopedShader::overlaps(r.rdi,96,r.rcx,sh.size()),bad_output);
        if (gs) return geometry(front,back,sh,owned,allocate,release);
        Image header(back.image.begin(),back.image.begin()+96);
        header[90]=3;
        put(header,8,uint64_t{});
        put(header,32,r.rcx);
        publish(header,sh);
        return 0;
    }
};

inline uint32_t fuse_shader(cpu::GuestMemory& memory,const cpu::Registers& regs,
    ScopedShader& shaders,auto&& owned,auto&& allocate,auto&& release) {
    return ScopedFusion{memory,regs,shaders}.run(owned,allocate,release);
}
}
