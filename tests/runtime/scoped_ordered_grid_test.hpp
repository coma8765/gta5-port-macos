#pragma once

#include "scoped_copy_program_test.hpp"

// Prefix the generated two-pass stream with a delayed image copy and two
// independent buffer fills. Only the fills may share a partial flush.
static void ordered_grid_test(cpu::Engine& engine, const services::ScopedMap& mappings,
        gpu::SubmissionCapture input, uint32_t descriptor, const ScopedDispatchState& clear) {
    using W = uint32_t;
    constexpr W tile = 65536, base = 0x1000000;
    constexpr W source = base+6*tile, target = base+9*tile, buffer = base+14*tile;
    constexpr W copy = base+0x8000, fill = base+0x9000, args = base+0xa000;
    constexpr W image = base+0xa100, scalar = base+0xa200, sh = base+0xb000;
    auto& words = input.commands.words;
    auto add = [&](W at, const std::vector<W>& data) {
        auto& r = input.resources.emplace_back();
        r.address = at;
        r.bytes.resize(data.size()*4);
        std::memcpy(r.bytes.data(),data.data(),r.bytes.size());
    };
    add(copy,generated_copy_program(true,32));
    add(fill,{0xd7460000,8|(134<<9)|(256<<18),0xf4200002|(106<<6),0xfa000000,
              0xbf8cc07f,0x7e02026a,0xe0102000,0x80000100,0xbf810000,0,0,0,0,0,0,0});
    add(0x12000,{clear.code.begin(),clear.code.end()});
    add(args,{0,0,1,0,0,0,0,0,68,1,1,0});
    add(image,{target>>8,0xc4b00000,16,0xd0900fac,1,0x700000,0,0});
    add(scalar,{0x71717171});
    add(sh,{0x20c,copy>>8,0x20d,0,0x212,9,0x213,0xb9c,0x207,8,0x208,8,0x209,1});
    add(sh+256,{0x20c,fill>>8,0x20d,0,0x212,1,0x213,0x90,0x207,64,0x208,1,0x209,1});
    std::vector<W> prefix{0xc0036300,sh,0,0x80000000,7,0xc00e7600,0x240,
        source>>8,0xc4b00000,16,0x90900fac,0,0x700000,0,0,args,16<<16,3,0x4dfac,image,0};
    const auto pad = std::ranges::find(words,0xc0081000u);
    check(pad != words.end() && pad-words.begin() >= 8 && words.end()-pad >= 47);
    std::vector<size_t> scratch;
    auto barrier = [&] {
        scratch.push_back(prefix.size()+8);
        prefix.insert(prefix.end(),pad-8,pad+47);
    };
    barrier();
    prefix.insert(prefix.end(),{0xc0031500,9,1,1,0x41});
    barrier();
    for (W address : {buffer,buffer+256})
        prefix.insert(prefix.end(),{0xc0036300,sh+256,0,0x80000000,7,0xc0087600,0x240,
            address,4<<16,64,0x14204,scalar,16<<16,1,0x4dfac,0xc0031500,1,1,1,0x41});
    prefix.insert(prefix.end(),{0xc0004600,0x407,0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103e0});
    input.commands.address -= 4*prefix.size();
    for (auto at : scratch)
        for (auto pos : {14,20,28,31}) prefix[at+pos] = W(input.commands.address+4*(at+1));
    words.insert(words.begin(),prefix.begin(),prefix.end());
    engine.write(input.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    engine.write(source,std::vector<uint8_t>(2*tile,0x35));
    const auto plan = plan_scoped_indexed(input);
    check(plan.dispatches.size() == 4 && plan.buffer_continuations == std::vector<size_t>{plan.dispatches[2]});
    std::vector<IndexedPassBindings> passes;
    scoped_indexed_draws(input,0,0,0,0,0,nullptr,plan.dispatches,nullptr,&passes);
    auto verify = [&](auto pair) -> std::optional<services::Shader::Program> {
        const W address = pair[1]<<8;
        check(address == copy || address == fill || address == 0x12000);
        const auto& r = *std::ranges::find(input.resources,address,&gpu::Resource::address);
        return services::Shader::Program{{0,address,0},{0,r.bytes.size()}};
    };
    for (std::string_view mode : {"stale","missing","ok"}) {
        auto ordered = plan;
        auto work = capture_indexed_work(input,plan.dispatches,verify);
        if (mode == "missing") ordered.buffer_continuations.clear();
        if (mode == "stale") ++work.launches.front().copy->dispatch_offset;
        ScopedWriteSet journal(engine,mappings,input,descriptor);
        size_t seen = 0;
        try {
            stage_ordered_indexed(engine,mappings,input,descriptor,ordered,journal,[]{return 0ull;},
                work,passes,[&](const IndexedPassRequest& r) {
                    check(r.ordinal == seen && work.next == 3+seen);
                    ++seen;
                    std::vector<uint8_t> pixels(2*tile);
                    r.memory.read_ordered_image(target+2*tile,pixels);
                    check(pixels.front()==0x35 && pixels[tile]==0x35 && !pixels.back());
                    for (W address : {buffer,buffer+256}) {
                        std::array<uint8_t,256> data{};
                        r.memory.read_ordered_image(address,data);
                        check(std::ranges::all_of(data,[](auto b){ return b==0x71; }));
                    }
                    return std::vector<uint8_t>(tile,0x35);
                });
            check(mode == "ok" && seen == 2 && work.next == 4);
            journal.discard();
        } catch (const gpu::Error& e) {
            check(!seen);
            if (mode == "missing") check(std::string_view(e.reason) == "missing_indexed_pass_acquire" &&
                                         e.offset == plan.dispatches[2]);
            else if (mode == "stale") check(std::string_view(e.reason) == "mismatched_indexed_copy");
            else throw;
        }
        for (W address : {buffer,buffer+256,target+2*tile}) {
            std::array<uint8_t,4> original{};
            engine.read(address,original);
            check(original == std::array<uint8_t,4>{});
        }
    }
    engine.write(source,std::vector<uint8_t>(2*tile));
    engine.write(input.commands.address,std::vector<uint8_t>(4*prefix.size()));
}
