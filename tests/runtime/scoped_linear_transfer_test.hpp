#pragma once

namespace {
void linear_transfer_test(cpu::Engine& engine,services::ScopedMap& mappings,auto journal,
                          uint64_t source,uint64_t target,uint64_t label) {
    using W=uint32_t;
    constexpr size_t tile=65536;
    const auto surface=gpu::color_tiles(target,128,128,gpu::TiledPixelFormat::rg16_float);
    const auto view=[&](uint64_t at,bool rg,bool tiled) {
        return std::array<W,8>{W(at>>8),W(at>>40)|(rg ? 0xc1b00000u : 0xc0500000u),
            rg ? 0x1fc01fu : 0x3fc03fu,rg ? (tiled ? 0x91b0022cu : 0x9000022cu) : 0x90000204u,
            0,0x700000,0,0};
    };
    auto reject=[](std::string_view reason,auto action) {
        try { action(); }
        catch (const gpu::Error& e) {check(reason==e.reason);return;}
        catch (const std::runtime_error& e) {check(reason==e.what());return;}
        check(false);
    };
    auto read=[&](uint64_t at,size_t bytes=tile) {
        std::vector<uint8_t> result(bytes);
        engine.read(at,result);
        return result;
    };
    std::vector<uint8_t> initial(tile,0x37), first(tile,0x91), second(tile,0x2f);
    const std::array<uint8_t,4> mark{1,2,3,4};
    auto copy=[&](ScopedWriteSet& j,bool rg,size_t& budget,bool bad=false) {
        ScopedCopyShader shader{};
        shader.constants=label+64;
        shader.destination=label+128;
        shader.source=view(source,rg,false);
        const W size=rg ? 128 : 256;
        shader.grid={size/8,size/8,1};
        std::ranges::copy(shader.source,shader.user.begin());
        shader.user[8]=W(shader.constants);
        shader.user[9]=W(shader.constants>>32)|(16u<<16);
        shader.user[10]=3;
        shader.user[11]=0x4dfac;
        shader.user[12]=W(shader.destination);
        shader.user[13]=W(shader.destination>>32);
        const std::array<W,12> args{0,0,0,0,0,0,0,0,size,size,1,0};
        auto dst=view(target,rg,rg);
        if (bad) dst[5]=0x700001;
        auto raw=[](const auto& a){return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));};
        const std::array<gpu::Snapshot,2> memory{{{shader.constants,raw(args)},{shader.destination,raw(dst)}}};
        stage_image_copy(engine,mappings,j,shader,memory,budget);
    };
    for (bool stale : {true,false}) {
        engine.write(target,initial);
        engine.write(source,initial);
        engine.write(label,std::array<uint8_t,4>{});
        auto j=journal();
        for (auto draw:{1u,2u,3u}) j.pin_rg16(draw,0,surface);
        size_t budget=2*tile;
        check(j.read_rg16(1,0,surface)==initial);
        auto draw=[&](const auto& before,const auto& after) {
            j.stage_rg16_draw({source,tile},128,128,[&](auto prior){
                check(std::ranges::equal(prior,before));
                return after;
            });
            copy(j,true,budget);
        };
        draw(initial,first);
        check(j.read_rg16(2,0,surface)==first);
        draw(first,second);
        check(j.read_rg16(3,0,surface)==second && !budget);
        j.stage(label,mark);
        check(read(source)==initial && read(target)==initial);
        if (stale) {
            engine.write(target,mark);
            reject("stale_scoped_write_target",[&]{j.commit();});
            check(read(source)==initial && read(label,4)==std::vector<uint8_t>(4));
        } else {
            j.commit();
            check(read(target)==second && read(source)==second && std::ranges::equal(read(label,4),mark));
        }
    }
    for (bool rg : {false,true}) {
        size_t budget=tile;
        auto bad=journal();
        reject("invalid_scoped_linear_copy",[&]{copy(bad,rg,budget,true);});
        check(budget==tile);
        auto limited=journal();
        --budget;
        reject("scoped_copy_batch_budget",[&]{copy(limited,rg,budget);});
    }
    {
        auto j=journal();
        j.pin_rg16(3,0,surface);
        reject("scoped_write_input_alias",[&]{j.stage(target,mark);});
    }
    {
        auto j=journal();
        j.pin_rg16(3,0,surface);
        reject("unbound_indexed_rg16_sample",[&]{j.commit();});
    }
    {
        auto j=journal();
        for (size_t i=0;i<tile;++i) first[i]=uint8_t(i*7+i/256);
        engine.write(source,first);
        size_t budget=tile;
        copy(j,false,budget);
        check(read(target)==second && !budget);
        j.commit();
        check(read(target)==first);
    }
    engine.write(label,std::array<uint8_t,4>{});
}
}
