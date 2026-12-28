#pragma once

namespace {
// Reuse the generated two-draw packet stream and scalar broadcast. The
// second draw observes the tiled store without consuming it as its target.
void tiled_store_test(cpu::Engine& engine, const services::ScopedMap& mappings,
        const gpu::SubmissionCapture& original, uint64_t descriptor, uint32_t cx,
        uint32_t image, const ScopedDispatchState& kernel) {
    constexpr uint32_t tile = 65536, size = 768*768*4;
    const auto output = image+5*tile;
    auto write_commands = [&](const auto& c) {
        engine.write(c.commands.address,{reinterpret_cast<const uint8_t*>(c.commands.words.data()),
                                        c.commands.words.size()*4});
    };
    auto read = [&](uint64_t at, size_t n) {
        std::vector<uint8_t> data(n);
        engine.read(at,data);
        return data;
    };
    const auto before = read(image,5*tile+size);
    for (std::string_view mode : {"linear","kernel","swizzle","local","grid","metadata","owner","rollback","commit"}) {
        auto input = original;
        auto& w = input.commands.words;
        const auto at = kernel.offset;
        w[at-9] = mode=="swizzle" ? 0xd1b00fac : 0xd1b00f2e;
        if (mode != "linear") {
            w[at-12] = (mode=="owner" ? image+80*tile : output)>>8;
            w[at-10] = (767u<<14)|191;
            w[at+1] = mode=="grid" ? 95 : 96;
            w[at+2] = 96;
            if (mode=="metadata") w[at-6] = 1;
            // Separate generated attachment with its own metadata.
            const std::array<uint32_t,12> table{0x318,(image+3*tile)>>8,0x31c,0x10008024,
                0x31e,0x180028,0x325,(image+4*tile)>>8,0x3b8,0x4dc6c000,0x95,0x800040};
            auto it = std::ranges::find(input.resources,cx,&gpu::Resource::address);
            check(it!=input.resources.end() && it->bytes.size()==sizeof(table));
            std::memcpy(it->bytes.data(),table.data(),sizeof(table));
        }
        write_commands(input);
        const auto plan = plan_scoped_indexed(input);
        std::vector<IndexedPassBindings> passes;
        scoped_indexed_draws(input,0,0,0,0,0,nullptr,plan.dispatches,nullptr,&passes);
        auto states = capture_indexed_compute(input,plan.dispatches,[&](auto) { return kernel.code; });
        if (mode=="kernel") states.at(0).code[0] ^= 1;
        if (mode=="local") states.at(0).threads[0] = 4;
        ScopedIndexedWork work;
        work.launches.push_back({states.at(0),{}});
        // Two attachment planes and two scratch writes precede the store.
        InterruptedCommit interrupted(engine,0,5);
        auto& host = mode=="rollback" ? static_cast<cpu::Engine&>(interrupted) : engine;
        ScopedWriteSet journal(host,mappings,input,descriptor);
        const auto label = plan.effects.back().address;
        const auto commands = read(input.commands.address,w.size()*4);
        auto pristine = [&] {
            check(read(input.commands.address,commands.size()) == commands);
            check(read(image,before.size()) == before && read(label,8)==std::vector<uint8_t>(8));
        };
        std::vector<uint8_t> staged(size);
        size_t seen = 0;
        auto draw = [&](const IndexedPassRequest& request) {
            if (seen++) {
                request.memory.read_ordered_image(output,staged);
                for (size_t i=0;i<size;i+=4)
                    check(!staged[i] && !staged[i+1] && staged[i+2]==255 && staged[i+3]==255);
                pristine();
            }
            return std::vector<uint8_t>(tile,0x35);
        };
        try {
            stage_ordered_indexed(host,mappings,input,descriptor,plan,journal,[]{return 0ull;},work,passes,draw);
            check(seen==2 && work.next==1);
            journal.commit();
            check(mode=="commit" && read(output,size)==staged && read(label,8).front()==31);
            write_commands(input);
            engine.write(image,before);
            engine.write(label,std::array<uint8_t,8>{});
        } catch (const gpu::Error& e) {
            const std::string_view reason = e.reason;
            if (mode=="linear") check(reason=="missing_indexed_pass_clear" && work.next==1);
            else if (mode=="kernel" || mode=="swizzle") check(reason=="unsupported_indexed_pass_grid" && !work.next);
            else throw;
            check(seen==1);
        } catch (const std::runtime_error& e) {
            const std::string_view reason = e.what();
            if (mode=="local") check(reason=="unsupported_scoped_compute_layout");
            else if (mode=="grid") check(reason=="invalid_scoped_dense_extent");
            else if (mode=="metadata") check(reason=="unsupported_scoped_dense_image");
            else if (mode=="owner") check(reason=="scoped_dense_missing_owner");
            else if (mode=="rollback") check(reason=="scoped_write_failed" && interrupted.failed_address()==output);
            else throw;
        }
        pristine();
    }
    write_commands(original);
}
}
