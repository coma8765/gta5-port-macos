#pragma once
#include "scoped_compute_submission.hpp"
#include "checkpoint/archive.hpp"
#include "scoped_stream.hpp"
#include "queue_completion.hpp"
#include <fstream>

namespace compute_queue_tests {
#include "interrupted_commit.hpp"

static void submission() {
    constexpr uint32_t slot=0x100000, base=0x1000000, desc=base+0x1000;
    constexpr uint32_t header=base+0x2000, code=base+0x3000, table=base+0x4000;
    constexpr uint32_t signal=base+0x5000, labels=base+0x6000, image=base+0x8000;
    auto engine=cpu::unicorn();
    engine->map(slot,0x4000,6);
    engine->protect_data(slot,0x4000,6);
    auto store=[&](uint32_t at, const auto& data) {
        engine->write(at,std::bit_cast<std::array<uint8_t,sizeof(data)>>(data));
    };
    store(slot,uint64_t(base));
    services::ScopedMap mappings;
    auto all=[](uint64_t,uint64_t) { return true; };
    check(!mappings.map(*engine,{.rdi=slot,.rsi=0x100000,.rdx=0x32,.rcx=0x10},all,all));
    auto owned=[&](uint64_t at,size_t n,bool) { return mappings.owns_virtual(at,n); };

    // Registered two-slice fill. Address each pixel by local XY and group Z.
    constexpr auto mov=[](unsigned dst,unsigned src) { return 0x7e000200u | (dst<<17) | src; };
    constexpr std::array<uint32_t,11> kernel{
        0xf40c0200,0xfa000000,0xbf8cc07f,mov(2,4),mov(3,242),mov(4,128),mov(5,128),
        mov(6,242),0xf0200f10,0x20300,0xbf810000};
    std::array<uint32_t,28> meta{};
    meta[0]=0x34333231;
    meta[1]=0x18;
    meta[8]=64;
    meta[16]=sizeof(meta);
    meta[17]=sizeof(kernel);
    meta[23]=2;
    meta[24]=0x20c;
    meta[26]=0x20d;
    store(header,meta);
    store(code,kernel);
    store(table,std::array<uint32_t,8>{image>>8,(3u<<30)|(56u<<20),1u|(7u<<14),
                                       0xa0000fac,1,0,0,0});
    services::ScopedShader shaders;
    check(!shaders.create(engine->memory(),slot+8,header,code,owned));

    gpu::SubmissionCapture input{gpu::Origin::live,compute_begin+1,1,0x100,{base,{}}};
    input.commands.words={
        0xc0064900,0x528,0x60000000,labels,0,0,0,0,
        0xc0064900,0x528,0x60000000,labels+8,0,0,0,0,
        0xc0027900,0x342,0xc8020000,signal,
        0xc0079300,0x13,signal,0,1,0,UINT32_MAX,UINT32_MAX,25,
        0xc0017900,0x342,0xc8000000,
        0xc0064900,0x528,0x60000000,labels+16,0,0,0,0,
        0xc0027600,0x20c,code>>8,0,
        0xc0017600,0x22a,1,
        0xc0027600,0x212,0,0xb84,
        0xc0017600,0x228,0,
        0xc0037600,0x207,8,8,1,
        0xc0027600,0x240,table,0,
        0xc0031500,1,1,2,0x41,
        0xc0004600,0x407,
        0xc0065800,0,0,0,0,0,25,0x103e0,
        0xc0064900,0x528,0x40000000,labels+24,0,5,6,0,
        0xc0064900,0x528,0x60000000,labels+32,0,0,0,0,
        0xc0064900,0x528,0x40000000,labels+40,0,0,0,0};
    const auto& words=input.commands.words;
    engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    store(desc,std::array<uint32_t,4>{base,0,uint32_t(words.size()),0});
    store(signal,uint64_t{0});
    std::array<uint64_t,6> expected_labels{};
    expected_labels.fill(UINT64_MAX);
    store(labels,expected_labels);
    std::array<uint8_t,4096> expected_image{};
    expected_image.fill(0x39);
    store(image,expected_image);
    auto verify=[&] {
        std::array<uint8_t,sizeof(expected_labels)> observed{};
        engine->read(labels,observed);
        check(std::bit_cast<decltype(expected_labels)>(observed)==expected_labels);
        std::array<uint8_t,4096> pixels{};
        engine->read(image,pixels);
        check(pixels==expected_image);
    };
    auto denied=[&](std::string_view why,auto action) {
        try { action(); }
        catch (const std::runtime_error& e) {
            check(why==e.what());
            verify();
            return;
        }
        check(false);
    };
    uint64_t now=100;
    auto ticks=[&] { verify(); return ++now; };
    auto prepare=[&](const auto& packet,uint64_t descriptor) {
        return ScopedComputeSubmission(*engine,mappings,shaders,packet,descriptor,owned,ticks);
    };
    denied("invalid_scoped_compute_wait",[&] { (void)prepare(input,signal); });
    denied("invalid_scoped_compute_alias",[&] { (void)prepare(input,code); });
    auto alias=input;
    alias.commands.words[3]=signal;
    denied("invalid_scoped_release_target",[&] { (void)prepare(alias,desc); });

    auto pending=prepare(input,desc);
    auto execute=[&] { return pending.execute(*engine,mappings,shaders,owned,ticks); };
    check(pending.queue()==input.queue_id && now==102 && !pending.ready(*engine,mappings));
    denied("unsatisfied_scoped_wait",execute);
    check(pending.defer(*engine,mappings)==2);
    expected_labels[0]=101;
    expected_labels[1]=102;
    verify();
    denied("invalid_scoped_compute_defer",[&]{(void)pending.defer(*engine,mappings);});
    // A different queue can allocate a disjoint view while the wait is blocked.
    // The timestamp prefix must stay published exactly once.
    store(slot,uint64_t(base+0x100000));
    check(!mappings.map(*engine,{.rdi=slot,.rsi=16u<<20,.rdx=0xf2,.rcx=0x10,.r8=0x100000},all,all));
    check(!pending.ready(*engine,mappings) && now==102);
    verify();

    // A checkpoint round trip must not revive owner identities for an
    // in-flight job, even with the same physical and virtual layout.
    char folder[]="compute-owners-XXXXXX";
    check(mkdtemp(folder)!=nullptr);
    const auto file=std::filesystem::path(folder)/"owners";
    services::ScopedMap restored;
    checkpoint::Archive{}.save(file.c_str(),{},[&](auto& ar){ ar(mappings); });
    checkpoint::Archive{}.load(file.c_str(),{},[&](auto& ar){ ar(restored); });
    std::filesystem::remove_all(folder);
    check(restored.mapped_bytes()==mappings.mapped_bytes());
    denied("stale_scoped_mapping",[&]{ (void)pending.ready(*engine,restored); });
    store(signal,uint64_t{0x100000001ull});
    check(!pending.ready(*engine,mappings) && now==102);
    store(signal,uint64_t{1});
    check(pending.ready(*engine,mappings));
    verify();
    store(code,kernel.front()^1u);
    denied("stale_scoped_compute_program",execute);
    store(code,kernel);

    // Change the signal after the dispatch has staged its stores. Commit
    // must reject the stale parent without publishing pixels or any labels.
    auto race=[&] {
        if (++now==104) store(signal,uint64_t{0});
        return now;
    };
    denied("stale_scoped_commands",[&] {
        (void)pending.execute(*engine,mappings,shaders,owned,race);
    });
    check(now==104 && !pending.ready(*engine,mappings));
    store(signal,uint64_t{1});
    now=200;
    const auto result=execute();
    check(result.releases==4 && result.waits==1 && result.acquires==1 && !result.dma &&
          !result.interrupt && !result.blank_flip && now==202);
    expected_labels={101,102,201,0x600000005ull,202,0};
    for (size_t y=0;y<16;++y)
        for (size_t x=0;x<8;++x) {
            const size_t at=256*y+4*x;
            expected_image[at]=expected_image[at+3]=255;
            expected_image[at+1]=expected_image[at+2]=0;
        }
    verify();

    // Reuse the first timestamp both before and after the dispatch. A
    // resumed journal must roll back to the visible prefix on a failed store.
    auto repeated=input;
    auto& commands=repeated.commands.words;
    commands[35]=commands[commands.size()-5]=labels;
    engine->write(base,{reinterpret_cast<const uint8_t*>(commands.data()),commands.size()*4});
    const auto rendered=expected_image;
    for (bool blocked : {false,true}) for (bool record : {false,true}) {
        namespace fs=std::filesystem;
        char dir[]="compute-wait-XXXXXX";
        std::optional<ScopedCapture> capture;
        if (record) check(mkdtemp(dir)!=nullptr);
        const auto path=fs::path(dir)/"events";
        expected_labels.fill(UINT64_MAX);
        expected_image.fill(0x39);
        store(labels,expected_labels);
        store(image,expected_image);
        store(signal,uint64_t(!blocked));
        if (record) {
            capture.emplace(path.c_str());
            capture->stage(*engine,desc,mappings,shaders,repeated,nullptr);
        }
        now=300;
        auto clock=[&] {
            const auto stamp=ticks();
            if (capture) capture->clock(stamp);
            return stamp;
        };
        ScopedComputeSubmission job(*engine,mappings,shaders,repeated,desc,owned,clock);
        std::optional<ScopedComputeSubmission> suspended;
        QueueCompletion queue(1);
        auto complete=[&](auto work) {
            auto ticket=queue.reserve();
            queue.publish(ticket,work);
            if (capture) capture->committed();
        };
        size_t releases=0;
        if (!job.ready(*engine,mappings)) {
            releases=defer_scoped_compute(std::move(job),*engine,mappings,suspended,capture,complete);
            if (capture) capture->publish();
            check(blocked && releases==2 && !suspended->ready(*engine,mappings));
            expected_labels[0]=301;
            expected_labels[1]=302;
            verify();
            store(signal,uint64_t{1});
            InterruptedCommit failed(*engine);
            denied("scoped_write_failed",[&] {
                (void)suspended->execute(failed,mappings,shaders,owned,clock);
            });
            check(failed.calls()==6);
            now=302;
        }
        check(bool(suspended)==blocked);
        complete([&] {
            const auto tail=(suspended ? *suspended : job).execute(*engine,mappings,shaders,owned,clock);
            check(tail.waits==1 && tail.acquires==1 && releases+tail.releases==6);
        });
        expected_labels={0,302,UINT64_MAX,0x600000005ull,304,UINT64_MAX};
        expected_image=rendered;
        verify();
        if (capture) {
            if (!blocked) capture->publish();
            capture->retire();
            capture->finish();
            std::ifstream log(path/gpu::stream::index_name);
            const std::string entries{std::istreambuf_iterator<char>(log),{}};
            check(blocked ? entries.starts_with("PS5GPU 1\ncapture_limit\nend 0 ")
                          : entries.find("retire 1\nend 1 ")!=std::string::npos);
            capture.reset();
            fs::remove_all(dir);
        }
    }
    engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    now=202;

    // Suspend another dispatch, then replace just the output page at
    // the same virtual and physical address with byte-identical contents.
    store(signal,uint64_t{0});
    auto stale=prepare(input,desc);
    check(stale.defer(*engine,mappings)==2);
    expected_labels[0]=203;
    expected_labels[1]=204;
    expected_image.fill(0x39);
    store(image,expected_image);
    services::ScopedDirect direct;
    constexpr uint64_t page=0x4000, offset=image-base;
    auto allocate=[&](uint64_t size) {
        check(!direct.dispatch(services::scoped_direct_nids[1],engine->memory(),
                              {.rdi=size,.rsi=page,.rdx=10,.rcx=slot}));
    };
    allocate(0x100000);
    auto replace_image=[&] {
        check(!mappings.release_direct(*engine,direct,offset,page));
        allocate(page);
        check(direct.contains(offset,page));
        store(slot,uint64_t{image});
        check(!mappings.map(*engine,{.rdi=slot,.rsi=page,.rdx=0x32,.rcx=0x10,.r8=offset},all,all));
        store(image,expected_image);
    };
    replace_image();
    store(signal,uint64_t{1});
    denied("stale_scoped_mapping",[&]{ (void)stale.ready(*engine,mappings); });
    denied("stale_scoped_mapping",[&]{ (void)stale.execute(*engine,mappings,shaders,owned,ticks); });
    check(now==204);

    // The image is now a separate owner. Replacing it again leaves every
    // command, program and label owner intact. Only the indirect store can
    // discover the change, and it must reject before publishing the tail.
    store(signal,uint64_t{0});
    auto indirect=prepare(input,desc);
    check(indirect.defer(*engine,mappings)==2);
    expected_labels[0]=205;
    expected_labels[1]=206;
    replace_image();
    store(signal,uint64_t{1});
    check(indirect.ready(*engine,mappings));
    denied("stale_scoped_mapping",[&]{ (void)indirect.execute(*engine,mappings,shaders,owned,ticks); });
    check(now==207);
}
}
