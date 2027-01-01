#pragma once
#include "scoped_wave_dispatch.hpp"

namespace {
void test_wave_buffer(cpu::Engine& engine, const services::ScopedMap& mappings, auto store, auto snapshot) {
    constexpr uint64_t code=base+0x1800;
    constexpr std::array<uint32_t,5> launch{0xc0031500,1,1,1,0x41};
    // llvm-mc -mcpu=gfx1010. Copy lane X and three scalar words into
    // four consecutive VGPRs, then store v[1:4] at record v0.
    constexpr auto move=[](unsigned dest,unsigned src) { return 0x7e000200u | (dest<<17) | src; };
    constexpr std::array<uint32_t,7> kernel{
        move(1,256),move(2,4),move(3,5),move(4,6),
        0xe01c2000,0x80000100,0xbf810000};
    constexpr uint32_t control=(75u<<12)|0xfac;
    store(dcb,launch);
    store(code,kernel);
    gpu::SubmissionCapture capture{gpu::Origin::live,1,1,0x8100000,{dcb,{launch.begin(),launch.end()}}};
    const auto bytes=std::bit_cast<std::array<uint8_t,sizeof(kernel)>>(kernel);
    capture.resources.push_back({code,{bytes.begin(),bytes.end()}});
    const ScopedWaveProgram binding{uint32_t(code>>8),uint32_t(code>>40),0};
    ScopedWaveCache cache;
    for (const auto at : {base+0x2000,base+0x3000}) {
        ScopedDispatchState state{};
        state.threads={64,1,1};
        state.resource2=0x380 | (7u<<1);
        state.user={lo(at),hi(at)|(16u<<16),65,control,17,0x80000000,0xffffffff};
        std::fill_n(state.present.begin(),7,true);
        std::ranges::copy(kernel,state.code.begin());
        std::array<uint32_t,65*4> data;
        data.fill(0x13579bdf);
        store(at,data);
        auto execute=[&](auto& batch,const auto& args) {
            stage_chain_dispatch(capture,args,binding,batch,&cache);
        };
        for (unsigned rep=0;rep<2;++rep) {
            ++state.user[4];
            auto expected=snapshot();
            ScopedWriteSet batch(engine,mappings,capture,descriptor);
            execute(batch,state);
            check(batch.size()==1 && snapshot()==expected);
            batch.commit();
            for (unsigned i=0;i<64;++i) {
                data[i*4]=i;
                std::copy_n(state.user.begin()+4,3,data.begin()+4*i+1);
            }
            std::memcpy(expected.data()+(at-base),data.data(),sizeof(data));
            check(snapshot()==expected);
        }
        auto reject=[&](auto args,std::string_view reason,bool stale=false) {
            auto before=snapshot();
            ScopedWriteSet batch(engine,mappings,capture,descriptor);
            try {
                execute(batch,args);
                if (stale) {
                    store(at+1024,9u);
                    before=snapshot();
                }
                batch.commit();
            } catch (const std::runtime_error& error) {
                check(error.what()==reason && snapshot()==before);
                return;
            }
            throw std::logic_error("accepted_invalid_wave_buffer");
        };
        auto bad=state;
        bad.user[3]^=1u<<12;
        reject(bad,"unsupported_scoped_wave_buffer");
        bad=state;
        bad.user[1]|=1u<<30;
        reject(bad,"unsupported_scoped_wave_buffer");
        bad=state;
        bad.user[2]=63;
        reject(bad,"invalid_scoped_wave_buffer_index");
        bad=state;
        bad.user[0]=lo(code);
        reject(bad,"scoped_write_input_alias");
        bad=state;
        bad.threads={32,2,1};
        reject(bad,"unsupported_scoped_wave_scatter");
        reject(state,"stale_scoped_write_target",true);
        // An untouched record changes between the first lane and staging.
        // A second read at stage time would silently lose that update.
        ScopedWriteSet batch(engine,mappings,capture,descriptor);
        ScopedWaveMemory memory(batch);
        memory.store_buffer(std::span(state.user).first<4>(),0,{1,2,3,4});
        store(at+1024,23u);
        const auto changed=snapshot();
        memory.stage();
        try { batch.commit(); throw std::logic_error("lost_buffer_update"); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what())=="stale_scoped_write_target" && snapshot()==changed);
        }
        check(!cache.hits());
    }
}
}
