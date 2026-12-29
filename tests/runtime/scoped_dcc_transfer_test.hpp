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
    check(!mappings.map(*engine,{.rdi=slot,.rsi=20<<20,.rdx=0x32,.rcx=0x10},all,all));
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
    // Multiple retained arrays coexist with a dense producer. Reusing a
    // pair costs nothing extra, while a fourth pair exceeds the copy cap.
    for (bool overflow:{true,false}) {
        ScopedWriteSet journal(*engine,mappings,capture,base+16);
        size_t budget=8u<<20;
        constexpr uint64_t dense=base+(16u<<20);
        journal.stage_dense_image(dense,std::vector<uint8_t>(4u<<20,0x35));
        for (size_t i=0;i<4;++i) {
            auto op=plan(0);
            op.target.color.address=base+(5u<<20)+i*bytes;
            op.target.keys.address=metadata+(i+1)*65536;
            if (i==3) {
                if (overflow) {
                    try { stage_dcc_copy(journal,mappings,op,budget,15); check(false); }
                    catch (const gpu::Error& e) { check(std::string_view(e.reason)=="scoped_copy_batch_budget"); }
                    check(!read(dense) && !read(base+(5u<<20)+mip));
                } else {
                    journal.commit();
                    check(read(dense)==0x35 && read(base+(5u<<20)+mip)==0x39);
                }
                break;
            }
            stage_dcc_copy(journal,mappings,op,budget,15);
            stage_dcc_copy(journal,mappings,op,budget,20);
            check(budget==(8u<<20)-(i+1)*(bytes+bytes/256));
        }
    }
    // One physical R32 per color block, and a larger scalar metadata
    // allocation. No early writeback, even across multiple array layers.
    enum Fill { unrelated, overwritten, incomplete, invalid_key, changed, success };
    for (auto mode:{unrelated,overwritten,incomplete,invalid_key,changed,success}) {
        ScopedWriteSet journal(*engine,mappings,capture,base+16);
        size_t budget=bytes+bytes/256;
        constexpr size_t allocation=12288;
        if (mode!=unrelated)
            journal.stage_scalar_fill(keys,allocation/4,mode==invalid_key ? 0x44444444 : 0x10101010);
        if (mode==unrelated || mode==overwritten)
            journal.stage(keys,std::vector<uint8_t>(allocation,0x10));
        const std::array<uint8_t,4> sample{1,2,3,4};
        journal.stage_strided_fill(source,(mode==incomplete ? mip : slice)/256,256,sample);
        try {
            stage_dcc_copy(journal,mappings,plan(0),budget,15);
            journal.stage_scalar_fill(keys,allocation/4,0x10101010);
            journal.stage_strided_fill(source,slice/256,256,std::array<uint8_t,4>{5,6,7,8});
            stage_dcc_copy(journal,mappings,plan(5),budget,20);
            check(!budget && (mode==success || mode==changed));
        } catch (const std::runtime_error& e) {
            if (mode==success || mode==changed) throw;
            check(std::string_view(e.what())==(mode==invalid_key ?
                "unsupported_scoped_copy_dcc_keys":"partial_scoped_image_dependency"));
            check(read(target+mip)==0x72 && read(keys)==0xff);
            continue;
        }
        check(read(target+mip)==0x72 && read(keys)==0xff && read(source)==0x39);
        if (mode==changed) {
            engine->write(keys+allocation-1,std::array<uint8_t,1>{9});
            try { journal.commit(); check(false); }
            catch (const std::runtime_error& e) { check(std::string_view(e.what())=="stale_scoped_write_target"); }
            check(read(target+mip)==0x72 && read(source)==0x39);
            continue;
        }
        journal.commit();
        check(read(source)==5 && read(source+4)==0x39 && read(keys+allocation-1)==0x10);
        check(read(target+mip)==1 && read(target+mip+4)==1 && read(target+bytes-1)==8);
    }
}
}
