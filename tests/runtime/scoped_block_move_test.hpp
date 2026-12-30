#pragma once
#include "scoped_copy_plan.hpp"

// Assemble a block permutation using a disjoint set of temporaries and
// a different scalar pair from the constant-buffer descriptor.
namespace {
std::vector<uint32_t> generated_permutation() {
    using W=uint32_t;
    std::vector<W> code;
    auto emit=[&](W x){ code.push_back(x); };
    auto sop=[&](W op,W d,W a,W b){ emit((op<<23)|(d<<16)|(b<<8)|a); };
    auto unary=[&](W op,W d,W a){ emit(0x7e000000|(d<<17)|(op<<9)|a); };
    auto binary=[&](W op,W d,W a,W b){ emit((op<<25)|(d<<17)|(b<<9)|a); };
    auto ternary=[&](W op,W d,W a,W b,W c=0,W mask=0){
        emit((op<<16)|(mask<<8)|d); emit(a|(b<<9)|(c<<18));
    };
    auto memory=[&](W op,W slot,W index,W data){
        emit((op<<18)|(2<<12)); emit(0x80000000|(slot<<16)|(data<<8)|index);
    };
    constexpr W zero=128, vcc=106, width=24;
    auto v=[](W i){return i+256;};
    emit(0xbf800000);
    emit(0xf4240006|(width<<6)); emit(125u<<25); emit(0xbf8cc07f);
    unary(6,1,width);
    sop(0x11e,107,16,134);
    emit(0xf4200006|(vcc<<6)); emit((125u<<25)|8); emit(0xbf8cc07f);
    ternary(0xd76d,2,106,107,v(0));
    emit(0xbf070000|(width<<8)|zero);
    unary(43,3,v(1));
    sop(0x10b,12,126,zero);
    binary(8,4,255,3); emit(0x4f800000);
    unary(7,5,v(4));
    ternary(0xd576,6,width,v(5),zero,vcc);
    binary(0x3e,197,zero,7);
    binary(0x26,8,zero,6);
    binary(1,9,v(8),6);
    ternary(0xd56a,10,v(9),v(5));
    binary(0x26,11,v(5),10);
    binary(0x25,12,v(5),10);
    binary(1,13,v(12),11);
    ternary(0xd56a,14,v(13),v(2));
    ternary(0xd569,15,width,v(14));
    binary(0x26,16,v(2),15);
    binary(0x3e,198,249,15); emit(0x06068e00|2);
    binary(0x3e,195,width,16);
    sop(0x10f,vcc,14,vcc);
    binary(0x28,17,zero,14);
    ternary(0xd528,18,193,v(17),14,vcc);
    ternary(0xd501,19,193,v(18),12);
    binary(0x3e,212,width+1,19);
    const auto branch=code.size();
    emit(0xbf880000);
    memory(0x380c,0,19,20);
    memory(0x380e,1,2,24);
    ternary(0xd569,21,width,v(19));
    binary(0x26,21,zero,21);
    emit(0xbf8c3f71);
    ternary(0xd569,22,width,v(20));
    ternary(0xd76d,23,v(21),v(2),v(22));
    emit(0xbf8c3f70);
    memory(0x381e,2,23,24);
    code[branch]|=code.size()-branch-1;
    emit(0xbf810000);
    return code;
}

void block_move_test() {
    using W=uint32_t;
    constexpr W base=0x2000000, slot=0x100000, table=base+4096, source=base+8192,
                target=base+12288, cb=base+16384, shader=base+20480, registers=base+24576;
    auto host=cpu::unicorn();
    host->map(slot,16384,6);
    host->protect_data(slot,16384,6);
    host->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(base)));
    services::ScopedMap mappings;
    auto all=[](auto...){return true;};
    check(!mappings.map(*host,{.rdi=slot,.rsi=65536,.rdx=0x32,.rcx=0x10},all,all));
    gpu::SubmissionCapture frame{gpu::Origin::live,1,1,0x100,{base,{}},{},{},{}};
    auto bytes=[](const auto& data) {
        return std::span(reinterpret_cast<const uint8_t*>(data.data()),data.size()*sizeof(data[0]));
    };
    auto resource=[&](W address,const std::vector<W>& data) {
        const auto b=bytes(data);
        frame.resources.push_back({address,{b.begin(),b.end()}});
        host->write(address,b);
    };
    const auto code=generated_permutation();
    verify_block_move(bytes(code),32,0);
    auto reject=[](auto action, std::string_view expected) {
        try { action(); }
        catch (const gpu::Error& e) { check(e.reason==expected); return; }
        check(false);
    };
    for (size_t n=0;n<code.size();++n)
        reject([&]{verify_block_move(bytes(code).first(n*4),32,0);},"unsupported_block_move_program");
    auto wrong=code;
    wrong[wrong.size()-2]^=1u<<16;
    reject([&]{verify_block_move(bytes(wrong),32,0);},"unsupported_block_move_program");
    reject([&]{verify_block_move(bytes(code),16,0);},"unsupported_block_move_program");
    resource(shader,code);
    resource(registers,{0x20c,shader>>8,0x20d,0,0x212,7,0x213,block_move_resource2,
                        0x207,64,0x208,1,0x209,1});
    auto& words=frame.commands.words;
    words={0xc0036300,registers,0,0x80000000,7,0xc0107600,0x240,
           table,4<<16,9,0x5204,source,16<<16,70,0x5204,target,16<<16,77,0x5204,
           cb,16<<16,1,0x4dfac};
    const std::array<size_t,1> grids{words.size()};
    words.insert(words.end(),{0xc0031500,1,1,1,0x41});
    // Rebind all four descriptors after an interrupted barrier. The
    // constants occupy slots 12–15 here, unlike an image copy.
    {
        auto split=frame;
        auto& w=split.commands.words;
        w={0xc0002f00,1,0xc0017a00,0x20000243,0x400,0xc0042700,3,base+32768,0,3,0};
        w.insert(w.end(),words.begin(),words.begin()+grids[0]);
        w[w.size()-4]=0; // Stale constants address.
        constexpr W child=base+40960;
        const auto cut=w.size()+8;
        const W restore[]{0xc0036300,0,0,0x80000000,0,0xc0017600,0x24f,0xc0031500};
        append_copy_barrier(w,child,0,restore,cut);
        w.insert(w.end(),words.begin()+5,words.end());
        const auto grid=w.size()-5;
        const W link[]{0xc00c3f00,1,0,0,0,0,0,0,child,0,W(w.size()-cut),0,0,0};
        const auto chain=IndexedCommandChain::compiler_tail(split.commands,link);
        const auto plan=scoped_detail::scan_indexed(split,false,nullptr,&chain);
        check(plan.dispatches==std::vector<size_t>{grid});
        auto bind=[&] {
            return capture_indexed_work(split,plan.dispatches,[&](auto pair) {
                check(pair[1]==shader>>8);
                return std::optional<services::Shader::Program>{{{0,shader,0},{0,bytes(code).size()}}};
            });
        };
        const auto work=bind();
        check(work.launches.size()==1 && work.launches[0].move &&
              work.launches[0].move->buffers[3].address==cb);
        w[grid-4]=0;
        reject(bind,"invalid_block_move_layout");
    }
    host->write(base,bytes(words));
    auto prepare=[&]{
        return capture_indexed_work(frame,grids,[&](auto pair)->std::optional<services::Shader::Program>{
            check(pair[1]==shader>>8);
            return services::Shader::Program{{0,shader,0},{0,bytes(code).size()}};
        });
    };
    std::vector<uint8_t> input(70*16), original(77*16,0xcd);
    for (size_t i=0;i<input.size();++i) input[i]=uint8_t(i*71+i/16);
    host->write(source,input);
    const std::array<W,4> controls{7,9,3,0};
    host->write(cb,bytes(controls));
    std::array<W,9> map{9,8,7,6,5,4,3,2,1};
    auto expected=original;
    for (W i=3;i<63;++i)
        std::copy_n(input.begin()+16*i,16,expected.begin()+16*(map[i/7]*7+i%7));
    auto read=[&] { auto out=original; host->read(target,out); return out; };
    // A short user bank cannot inherit a constant buffer from a prior launch.
    auto repeated=frame;
    auto& chain=repeated.commands.words;
    chain.insert(chain.end(),words.begin()+5,words.begin()+19);
    chain[words.size()]=0xc00c7600;
    const std::array<size_t,2> offsets{grids[0],chain.size()};
    chain.insert(chain.end(),words.end()-5,words.end());
    reject([&]{capture_indexed_compute(repeated,offsets,[](auto) {
        return std::array<W,scoped_extra_words>{};
    });},"incomplete_block_move_bank");
    const auto dst=words[15];
    words[15]=source;
    reject(prepare,"block_move_alias");
    words[15]=dst;
    reject([&]{ block_move_grid(0,64,std::array<W,4>{0,9,0,0},map,70,77); },
           "invalid_block_move_bounds");
    reject([&]{ block_move_grid(0,64,std::array<W,4>{1,9,UINT32_MAX,0},map,70,77); },
           "invalid_block_move_bounds");
    for (std::string_view mode : {"collision","bounds","budget","traffic","stale","valid"}) {
        auto indices=map;
        if (mode=="collision") indices[1]=indices[0];
        if (mode=="bounds") indices[1]=UINT32_MAX;
        host->write(table,bytes(indices));
        host->write(target,original);
        auto work=prepare();
        ScopedWriteSet journal(*host,mappings,frame,base+512);
        auto stage=[&]{work.stage(*host,mappings,frame,journal,grids[0]);};
        if (mode=="budget" || mode=="traffic") {
            (mode=="budget" ? work.budget : work.move_budget)=work.launches[0].move->bytes-1;
            reject(stage,"block_move_budget");
            check(work.next==0 && read()==original);
            continue;
        }
        if (mode=="collision" || mode=="bounds") {
            // Failure must discard even an earlier, unrelated private write.
            journal.stage(base+32768,std::array<uint8_t,4>{1,2,3,4});
            reject(stage,mode=="collision" ? "block_move_collision" : "invalid_block_move_bounds");
            check(work.next==0 && read()==original);
            try { journal.commit(); check(false); } catch (const std::runtime_error&) {}
            std::array<uint8_t,4> untouched{};
            host->read(base+32768,untouched);
            check(untouched==std::array<uint8_t,4>{});
            continue;
        }
        if (mode=="valid") {
            // An earlier producer has staged the table but guest memory
            // still contains colliding indices. Only ordered reads work.
            host->write(table,bytes(std::array<W,9>{}));
            journal.stage(table,bytes(map));
        }
        const auto move_bytes=work.launches[0].move->bytes;
        work.budget=move_bytes;
        work.move_budget=move_bytes;
        stage();
        check(work.budget==move_bytes-original.size() && !work.move_budget);
        check(work.next==1 && read()==original);
        auto result=original;
        journal.read_ordered_image(target,result);
        check(result==expected);
        if (mode=="stale") {
            host->write(target,std::array<uint8_t,1>{0});
            try { journal.commit(); check(false); }
            catch (const std::runtime_error& e) { check(std::string_view(e.what())=="stale_scoped_write_target"); }
            check(!read().front());
        } else {
            journal.commit();
            check(read()==expected);
        }
    }
}
}
