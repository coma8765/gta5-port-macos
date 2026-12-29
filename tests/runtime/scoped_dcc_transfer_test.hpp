#pragma once

#include "scoped_image_copy.hpp"

namespace {
void dcc_transfer_test() {
    constexpr uint64_t slot=0x100000, base=0x2800000, source=base+65536,
        target=base+0x100000, keys=base+0x400000, metadata=keys+65536;
    constexpr size_t mip=2*65536, slice=mip+256*256*4, bytes=6*slice;
    auto engine=cpu::unicorn();
    engine->map(slot,16384,6);
    engine->protect_data(slot,16384,6);
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(base));
    services::ScopedMap mappings;
    auto all=[](auto,auto){return true;};
    check(!mappings.map(*engine,{.rdi=slot,.rsi=8<<20,.rdx=0x32,.rcx=0x10},all,all));
    gpu::SubmissionCapture capture{gpu::Origin::live,1,1,0x100,{base,{0x80000000}},{},{},{}};
    engine->write(base,std::bit_cast<std::array<uint8_t,4>>(0x80000000u));
    engine->write(source,std::vector<uint8_t>(slice,0x39));
    engine->write(source+slice,std::vector<uint8_t>(slice,0x72));
    engine->write(keys,std::vector<uint8_t>(slice/256,0xff));
    auto read=[&](uint64_t address) {
        std::array<uint8_t,1> b;
        engine->read(address,b);
        return b.front();
    };
    auto plan=[&](unsigned layer,uint64_t input=source,uint64_t output_keys=metadata) {
        ScopedCopyShader shader{};
        shader.array=true;
        shader.grid={32,32,1};
        shader.constants=base+256;
        shader.destination=shader.constants+44;
        shader.source={uint32_t(input>>8),0xc2200000,0x3fc03f,0x91b003ac,0,0x700080,0x6b0000,keys>>16};
        std::array<uint32_t,8> dst{target>>8,0xc2200000,0x3fc03f,0xd1b003ac,5,0x700080,0x6b0000,
                                   uint32_t(output_keys>>16)};
        std::array<uint32_t,12> args{0,0,layer,0,0,0,0,0,256,256,1,dst[0]};
        return plan_dcc_copy(shader,args,dst);
    };
    enum Case { swapped_keys, source_alias, metadata_alias, stale, publish };
    for (auto mode:{swapped_keys,source_alias,metadata_alias,stale,publish}) {
        ScopedWriteSet journal(*engine,mappings,capture,base+16);
        size_t budget=bytes+bytes/256;
        auto copy=[&](const auto& op){stage_dcc_copy(journal,mappings,op,budget,15);};
        copy(plan(0));
        check(!budget);
        if (mode!=stale && mode!=publish) {
            try {
                if (mode==metadata_alias)
                    journal.stage(metadata,std::vector<uint8_t>(bytes/256,0xff));
                else if (mode==swapped_keys) copy(plan(5,source,metadata+65536));
                else journal.stage(source,std::array<uint8_t,4>{});
                check(false);
            } catch (const std::runtime_error& e) {
                const auto reason=mode==swapped_keys?"mismatched_scoped_copy_planes":"scoped_write_input_alias";
                if (std::string_view(e.what())!=reason) throw;
            }
            check(!read(target+mip) && !read(metadata));
            continue;
        }
        copy(plan(5));
        copy(plan(0,source+slice));
        check(!budget && journal.size()==2);
        std::vector<uint8_t> pixels(bytes), flags(bytes/256);
        journal.read_ordered_image(target,pixels);
        journal.read_ordered_image(metadata,flags);
        check(pixels[mip]==0x72 && !pixels[slice+mip] && pixels.back()==0x39);
        check(std::ranges::all_of(flags,[](auto b){return b==0xff;}));
        check(!read(target+mip) && !read(metadata));
        if (mode==stale) {
            engine->write(metadata,std::array<uint8_t,1>{1});
            try { journal.commit(); check(false); }
            catch (const std::runtime_error& e) { check(std::string_view(e.what())=="stale_scoped_write_target"); }
            check(!read(target+mip) && read(metadata)==1);
            engine->write(metadata,std::array<uint8_t,1>{0});
        } else {
            journal.commit();
            check(read(target+mip)==0x72 && read(target+bytes-1)==0x39 && read(metadata)==0xff);
        }
    }
}
}
