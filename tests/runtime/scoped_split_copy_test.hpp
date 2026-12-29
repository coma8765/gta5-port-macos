#pragma once

#include "scoped_image_copy.hpp"
#include "scoped_linear_transfer_test.hpp"

namespace {
void split_copy_test() {
    using namespace ps5;
    using namespace ps5::runtime::live_profile;
    constexpr uint64_t slot = 0x100000, base = services::ScopedVm::base;
    constexpr size_t tile = 65536, slice = 2*tile, extent = 2*slice;
    constexpr uint64_t image = base + 8*tile, source = base + tile, label = base + 128;
    auto engine = cpu::unicorn();
    engine->map(slot,16384,6);
    engine->protect_data(slot,16384,6);
    auto store = [&](uint64_t address, uint64_t value) {
        engine->write(address,std::bit_cast<std::array<uint8_t,8>>(value));
    };
    auto read = [&](uint64_t address) {
        std::array<uint8_t,1> b;
        engine->read(address,b);
        return b.front();
    };
    services::ScopedMap mappings;
    auto all = [](auto,auto) { return true; };
    auto map = [&](uint64_t at, size_t size, unsigned prot = 0x32) {
        store(slot,at);
        check(!mappings.map(*engine,{.rdi=slot,.rsi=size,.rdx=prot,.rcx=0x10,.r8=at-base},all,all));
    };
    auto reserve = [&](services::ScopedVm& vm, uint64_t at, size_t size) {
        store(slot,at);
        check(!vm.reserve(engine->memory(),slot,size,0x10,tile));
    };
    map(base,4*tile);
    map(image,3*tile);
    services::ScopedVm vm, separate;
    reserve(vm,image,extent);
    reserve(separate,image,3*tile);
    reserve(separate,image+3*tile,tile);
    gpu::SubmissionCapture capture{gpu::Origin::live,1,1,0x100,{base,{0x80000000}},{},{},{}};
    store(base,0x80000000);
    auto journal = [&](const services::ScopedVm* owner) {
        return ScopedWriteSet(*engine,mappings,capture,base+16,owner);
    };
    linear_transfer_test(*engine,mappings,[&]{return journal(&vm);},source,source+tile,label);
    auto deny = [&](std::string_view reason, auto action) {
        try { action(); }
        catch (const gpu::Error& e) {
            if (reason != e.reason) throw std::logic_error(e.reason);
            check(!e.address && e.bytes == extent && e.offset == 15);
            return;
        } catch (const std::runtime_error& e) { if (reason != e.what()) throw; return; }
        check(false);
    };
    auto view = [&](auto owner, uint64_t at = image) {
        journal(owner).check_standard_view({at,extent},15);
    };
    auto read_slice = [&](auto owner, uint64_t at) {
        std::vector<uint8_t> data(extent);
        journal(owner).read_copy_slice(at,data,15);
    };
    deny("scoped_copy_unmapped_range",[&]{ read_slice(&vm,image); });
    deny("scoped_copy_unmapped_range",[&]{ view(&vm); });
    map(image+3*tile,tile);
    deny("scoped_copy_split_mapping",[&]{ view(&separate); });
    deny("scoped_copy_split_mapping",[&]{ view(nullptr); });
    deny("scoped_copy_split_mapping",[&]{ read_slice(&separate,image); });
    deny("scoped_copy_split_mapping",[&]{ read_slice(nullptr,image); });
    for (unsigned i : {0u,1u}) {
        const uint64_t at = image + (i+1)*extent;
        reserve(vm,at,extent);
        const size_t cut = i ? tile : tile/2;
        map(at,cut);
        map(at+cut,extent-cut,i ? 2 : 0x32);
        deny("scoped_copy_invalid_tile_owner",[&]{ view(&vm,at); });
        deny("scoped_copy_invalid_tile_owner",[&]{ read_slice(&vm,at); });
    }

    {
        std::vector<uint8_t> data(extent);
        auto expired = vm;
        auto j = journal(&expired);
        j.read_copy_slice(image,data,15);
        check(!expired.munmap(image,extent));
        deny("stale_scoped_copy_reservation",[&]{ j.commit(); });
        auto other = journal(&vm);
        other.read_copy_slice(image,data,15);
        deny("invalid_scoped_image_input",[&]{ other.read_ordered_image(image,data); });
        deny("invalid_scoped_dense_image",[&]{ other.stage_standard_slice(image,data); });
        auto partial = journal(&vm);
        partial.stage(image+3*tile,std::array<uint8_t,4>{});
        deny("invalid_scoped_image_input",[&]{ partial.read_copy_slice(image,data,15); });
        deny("closed_scoped_write_set",[&]{ partial.commit(); });
    }

    // A full linear R8 copy observes all four source tiles through
    // one reservation even when the final tile has a separate owner.
    {
        constexpr auto out = base+4*tile;
        map(out,extent);
        ScopedCopyShader linear{};
        linear.constants = base+256;
        linear.destination = base+512;
        linear.source = {uint32_t(image>>8),0xc0500000,(511u<<14)|127,0x90000204,0,0x700000,0,0};
        std::ranges::copy(linear.source,linear.user.begin());
        linear.user[8]=uint32_t(linear.constants);
        linear.user[9]=uint32_t(linear.constants>>32)|(16u<<16);
        linear.user[10]=3;
        linear.user[11]=0x4dfac;
        linear.user[12]=uint32_t(linear.destination);
        linear.user[13]=uint32_t(linear.destination>>32);
        linear.grid={64,64,1};
        const std::array<uint32_t,12> dimensions{0,0,0,0,0,0,0,0,512,512,1,0};
        auto dest=linear.source;
        dest[0]=uint32_t(out>>8);
        auto raw=[](auto& a){return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));};
        const std::array<gpu::Snapshot,2> inputs{{{linear.constants,raw(dimensions)},{linear.destination,raw(dest)}}};
        std::vector<uint8_t> original(extent,0x51), result(extent);
        std::fill(original.begin()+3*tile,original.end(),0xb7);
        engine->write(image,original);
        auto batch = journal(&vm);
        size_t budget=extent;
        stage_image_copy(*engine,mappings,batch,linear,inputs,budget);
        check(!budget && !read(out));
        batch.commit();
        engine->read(out,result);
        check(result==original);
        engine->write(image,std::vector<uint8_t>(extent));

        // Reverse direction. The final 64 KiB now has a distinct writer.
        std::swap(linear.source[0],dest[0]);
        linear.user[0]=linear.source[0];
        linear.dispatch_offset=15;
        auto reverse = [&](auto& j) {
            size_t remaining=extent;
            stage_image_copy(*engine,mappings,j,linear,inputs,remaining);
            check(!remaining);
        };
        auto denied=journal(&separate);
        deny("scoped_copy_split_mapping",[&]{reverse(denied);});
        deny("closed_scoped_write_set",[&]{denied.commit();});
        for (auto address : {out,image}) {
            ScopedWriteSet alias(*engine,mappings,capture,address+extent-8,&vm);
            try { alias.read_copy_slice(address,result,15); check(false); }
            catch (const gpu::Error& e) {
                check(std::string_view(e.reason)=="agc_descriptor_alias" && e.address==address);
            }
            deny("closed_scoped_write_set",[&]{ alias.commit(); });
        }
        auto stale=journal(&vm);
        reverse(stale);
        engine->write(out+extent-1,std::array<uint8_t,1>{0});
        deny("stale_scoped_image_input",[&]{ stale.commit(); });
        check(!read(image) && !read(image+3*tile));
        engine->write(out,original);
        auto pending=journal(&vm);
        reverse(pending);
        check(!read(image) && !read(image+3*tile));
        std::ranges::fill(result,0);
        pending.read_ordered_image(image,result);
        check(result==original);
        pending.commit();
        engine->read(image,result);
        check(result==original);
        engine->write(image,std::vector<uint8_t>(extent));
    }

    // Two padded RGBA32_UINT layers. Only layer one crosses the cut.
    ScopedCopyShader shader{};
    shader.source = {uint32_t(source>>8),0xc4b00000,16,0x90900fac,0,0x700000,0,0};
    shader.array = true;
    shader.grid = {9,1,1};
    shader.constants = base+256;
    shader.destination = base+512;
    std::array<uint32_t,12> args{0,0,0,0,0,0,0,0,68,1,1,0};
    auto dst = shader.source;
    dst[0] = uint32_t(image>>8);
    dst[3] = 0xd0900fac;
    dst[4] = 1;
    auto bytes = [](const auto& a) {
        return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    std::array<gpu::Snapshot,2> memory{{{shader.constants,bytes(args)},{shader.destination,bytes(dst)}}};
    engine->write(source,std::vector<uint8_t>(slice,0x35));
    auto copy = [&](ScopedWriteSet& j, unsigned layer) {
        args[2] = layer;
        size_t budget = slice;
        stage_image_copy(*engine,mappings,j,shader,memory,budget);
        check(!budget);
    };
    const std::array<uint8_t,4> mark{1,2,3,4};
    {
        auto j = journal(&vm);
        j.stage(image+3*tile,mark);
        deny("partial_scoped_write_overlap",[&]{ copy(j,1); });
        std::vector<uint8_t> incomplete(slice);
        deny("invalid_scoped_image_input",[&]{ j.read_ordered_image(image+slice,incomplete); });
        deny("closed_scoped_write_set",[&]{ j.commit(); });
    }
    {
        auto j = journal(&vm);
        j.protect_draw_input(image+3*tile,4);
        deny("scoped_write_input_alias",[&]{ copy(j,1); });
        deny("closed_scoped_write_set",[&]{ j.commit(); });
    }
    {
        auto j = journal(&vm);
        copy(j,1);
        deny("scoped_write_input_alias",[&]{ j.stage(image+3*tile,mark); });
        deny("closed_scoped_write_set",[&]{ j.commit(); });
    }
    {
        auto expired = vm;
        auto j = journal(&expired);
        copy(j,0);
        check(!expired.munmap(image,extent));
        deny("stale_scoped_copy_reservation",[&]{ j.commit(); });
    }
    {
        auto j = journal(&vm);
        j.stage(label,mark);
        copy(j,0);
        copy(j,1);
        store(image+extent-8,7);
        deny("stale_scoped_write_target",[&]{ j.commit(); });
        check(!read(label) && !read(image) && !read(image+slice) && !read(image+3*tile));
        store(image+extent-8,0);
    }
    // Inject a late write failure after the label and first tile reached
    // memory. The journal must roll back both and the attempted tile.
    {
        struct Fault final : cpu::GuestMemory {
            cpu::GuestMemory& ram;
            unsigned writes{};
            explicit Fault(cpu::GuestMemory& ram) : ram(ram) {}
            cpu::CopyResult read(uint64_t a, std::span<uint8_t> b) override { return ram.read(a,b); }
            cpu::CopyResult write(uint64_t a, std::span<const uint8_t> b) override {
                const auto result = ram.write(a,b);
                if (++writes == 3) throw std::runtime_error("late_tile_failure");
                return result;
            }
        };
        struct Proxy final : cpu::Engine {
            cpu::Engine& cpu;
            Fault fault;
            explicit Proxy(cpu::Engine& e) : cpu(e), fault(e.memory()) {}
            cpu::GuestMemory& memory() override { return fault; }
            bool gpu_readable(uint64_t a, uint64_t n) const override { return cpu.gpu_readable(a,n); }
            bool gpu_writable(uint64_t a, uint64_t n) const override { return cpu.gpu_writable(a,n); }
            void map(uint64_t,uint64_t,unsigned) override { check(false); }
            void write(uint64_t,std::span<const uint8_t>) override { check(false); }
            void read(uint64_t,std::span<uint8_t>) override { check(false); }
            unsigned create(cpu::Registers) override { throw std::logic_error("unexpected create"); }
            void set_r11(unsigned,uint64_t) override { check(false); }
            cpu::Exit run(unsigned,uint64_t,std::chrono::steady_clock::time_point,uint64_t) override {
                throw std::logic_error("unexpected run");
            }
            bool began_execution() const override { return false; }
            void cancel() override { check(false); }
        } proxy(*engine);
        ScopedWriteSet j(proxy,mappings,capture,base+16,&vm);
        j.stage(label,mark);
        copy(j,1);
        deny("late_tile_failure",[&]{ j.commit(); });
        check(proxy.fault.writes == 6 && !read(label) && !read(image+slice) && !read(image+3*tile));
    }
    auto j = journal(&vm);
    j.stage(label,mark);
    copy(j,0);
    copy(j,1);
    std::vector<uint8_t> staged(slice);
    j.read_ordered_image(image+slice,staged);
    check(staged.front()==0x35 && staged[tile]==0x35 && !staged.back());
    deny("partial_scoped_image_dependency",[&]{
        j.read_ordered_image(image+slice,std::span(staged).first(tile));
    });
    check(!read(label) && !read(image+3*tile));
    j.commit();
    check(read(label)==1 && read(image)==0x35 && read(image+slice)==0x35 &&
          read(image+3*tile)==0x35 && !read(image+extent-1));

    // Reverse the transfer. Layer one is now a single two-tile input,
    // crossing the mapping cut, and the original source is a separate
    // fully owned destination. Preserve all inactive texels and padding.
    dst = shader.source;
    shader.source[0] = uint32_t((image+slice)>>8);
    shader.array = false;
    check(mappings.covers_virtual(image+slice,slice) && !mappings.owns_virtual(image+slice,slice) &&
          mappings.owns_virtual(source,slice));
    const std::vector<uint8_t> prior(slice,0xa6);
    auto expected = prior;
    const auto layout = scoped_copy_layout(dst);
    check(layout.offset(64,0)==tile);
    for (unsigned x=0; x<68; ++x)
        std::fill_n(expected.begin()+layout.offset(x,0),16,x<64 ? 0x35 : 0x79);
    for (bool stale : {true,false}) {
        engine->write(source,prior);
        engine->write(image+3*tile,std::vector<uint8_t>(tile,0x79));
        store(label,0);
        auto reverse = journal(&vm);
        reverse.stage(label,mark);
        copy(reverse,0);
        reverse.read_ordered_image(source,staged);
        check(staged==expected);
        engine->read(source,staged);
        check(staged==prior && !read(label));
        if (stale) {
            store(image+3*tile,7);
            deny("stale_scoped_image_input",[&]{ reverse.commit(); });
            engine->read(source,staged);
            check(staged==prior && !read(label) && read(image+3*tile)==7);
        } else {
            reverse.commit();
            engine->read(source,staged);
            check(staged==expected && read(label)==1 && read(image+slice)==0x35 && read(image+3*tile)==0x79);
        }
    }
}
}
