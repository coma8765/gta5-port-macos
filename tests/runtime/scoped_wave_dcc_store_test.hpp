#pragma once
#include "scoped_wave_memory.hpp"

namespace {
void test_wave_dcc_store() {
    using W = uint32_t;
    constexpr size_t volume = 4u<<20, count = volume/256;
    constexpr uint64_t start = 0x4000000, planes = start+0x20000, keys = start+0x10000;
    auto host = cpu::unicorn();
    host->map(slot,guest_page,6);
    host->protect_data(slot,guest_page,6);
    host->write(slot,std::bit_cast<std::array<uint8_t,8>>(start));
    services::ScopedMap owners;
    auto all = [](auto...){ return true; };
    check(!owners.map(*host,{.rdi=slot,.rsi=planes-start+4*volume,.rdx=0x32,.rcx=0x10},all,all));
    constexpr std::array<W,5> packet{0xc0031500,1,1,1,0x41};
    host->write(start,std::bit_cast<std::array<uint8_t,sizeof(packet)>>(packet));
    gpu::SubmissionCapture frame{gpu::Origin::live,1,1,0x8100000,
        {start,{packet.begin(),packet.end()}},{},{},{}};
    auto bind = [&]{ return ScopedWriteSet(*host,owners,frame,start+512); };
    auto view = [](unsigned i) {
        const auto color = planes+i*volume, meta = keys+i*count;
        return std::array<W,8>{W(color>>8),(3u<<30)|(71u<<20),15u|(63u<<14),
            0xa1b00fac,63,0x700001,0x6b0000u|(W(meta>>8)<<24),W(meta>>16)};
    };
    auto store = [](ScopedWaveMemory& wave, const auto& d) {
        std::array<W,4> rgba{0x3f800000,0,0,0};
        wave.image(true,d,std::array<W,3>{0,0,1},15,rgba);
    };
    auto rejects = [](auto action, std::string_view reason) {
        try { action(); }
        catch (const std::runtime_error& error) { check(error.what()==reason); return; }
        throw std::runtime_error("accepted_invalid_wave_dcc_store");
    };
    auto byte = [&](uint64_t address) {
        std::array<uint8_t,1> b{};
        host->read(address,b);
        return b[0];
    };
    constexpr size_t written = 65536+0x800; // Z=1, reversed layer bit
    constexpr std::array<uint8_t,4> modes{0,0x40,0x10,0xff};
    std::vector<uint8_t> raw(volume,0x5a);
    raw[256]=0x73;
    for (unsigned i=0; i<4; ++i) {
        host->write(planes+i*volume,raw);
        host->write(keys+i*count,std::vector<uint8_t>(count,modes[i]));
    }
    // Change the raw padding or the final key after bind but before
    // staging. Commit must still compare the original compressed planes.
    for (auto address : {planes+volume-1,keys+count-1}) {
        auto journal = bind();
        ScopedWaveMemory wave(journal);
        store(wave,view(0));
        const auto old = byte(address);
        host->write(address,std::array<uint8_t,1>{0x80});
        wave.stage();
        rejects([&]{journal.commit();},"stale_scoped_write_target");
        check(byte(planes+written)==0x5a && byte(keys)==0 && byte(address)==0x80);
        host->write(address,std::array<uint8_t,1>{old});
    }
    {
        auto journal = bind();
        ScopedWaveMemory wave(journal);
        store(wave,view(0));
        auto other = view(1);
        other[6]=view(0)[6]; // two disjoint colors sharing one key plane
        rejects([&]{store(wave,other);},"scoped_wave_image_alias");
        check(!journal.size());
    }
    auto saved = [&] {
        auto journal = bind();
        ScopedWaveMemory wave(journal);
        wave.begin_recording();
        for (unsigned i=0; i<4; ++i) store(wave,view(i));
        wave.stage();
        check(journal.size()==8 && journal.bytes()==4*(volume+count));
        for (unsigned i=0; i<4; ++i)
            check(byte(planes+i*volume+written)==0x5a && byte(keys+i*count)==modes[i]);
        journal.commit();
        return std::move(wave).save();
    }();
    std::vector<uint8_t> got(volume), meta(4*count);
    auto check_keys = [&] {
        host->read(keys,meta);
        check(std::ranges::all_of(meta,[](uint8_t k){return k==0xff;}));
    };
    check_keys();
    // Compare the complete allocation, including untouched layers and
    // padded regions. ClearSingle replicates the first physical texel.
    for (unsigned i=0; i<4; ++i) {
        auto expected = raw;
        if (i<2) {
            std::ranges::fill(expected,0);
            if (i==1) for (size_t n=7; n<volume; n+=8) expected[n]=0x3c;
        } else if (i==2) {
            for (size_t n=256; n<512; n+=8) expected[n]=0x73;
        }
        std::fill_n(expected.begin()+written,8,0);
        expected[written+1]=0x3c;
        host->read(planes+i*volume,got);
        check(got==expected);
    }
    // Replay validates current metadata even on the last output. A miss
    // there cannot stage earlier colors. A new valid clear must replace
    // old padding while retaining only the recorded eight-byte store.
    host->write(keys,std::vector<uint8_t>(count,0xc0));
    host->write(keys+4*count-1,std::array<uint8_t,1>{0x20});
    {
        auto journal = bind();
        ScopedWaveMemory wave(journal);
        rejects([&]{wave.replay(saved,{});},"unsupported_scoped_wave_dcc_keys");
        check(!journal.size() && byte(keys)==0xc0 && byte(planes+1)==0);
    }
    host->write(keys+4*count-1,std::array<uint8_t,1>{0xff});
    host->write(planes+4*volume-1,std::array<uint8_t,1>{0x77});
    {
        auto journal = bind();
        ScopedWaveMemory wave(journal);
        check(wave.replay(saved,{}) && journal.size()==8);
        journal.commit();
    }
    check_keys();
    check(byte(planes+1)==0x3c && byte(planes+volume-1)==0x3c &&
          byte(planes+written+1)==0x3c && byte(planes+written+7)==0 &&
          byte(planes+4*volume-1)==0x77);

    // One thin slice, 64x64 RGBA16. Complete logical coverage writes
    // whole blocks in the lower half and leaves the upper half raw.
    auto thin = view(0);
    thin[4]=0;
    constexpr size_t slice=65536;
    auto fill = [&](ScopedWaveMemory& wave, unsigned n) {
        std::array<W,4> zero{};
        for (unsigned i=0; i<n; ++i)
            wave.image(true,thin,std::array<W,3>{i%64,i/64,0},15,zero);
    };
    auto reset = [&](uint8_t sentinel, uint8_t key) {
        host->write(planes,std::vector<uint8_t>(slice,sentinel));
        host->write(keys,std::vector<uint8_t>(slice/256,key));
    };
    auto verify = [&](uint8_t sentinel) {
        std::vector<uint8_t> data(slice), expected(slice,sentinel), tags(slice/256);
        std::fill_n(expected.begin(),slice/2,0);
        host->read(planes,data);
        host->read(keys,tags);
        check(data==expected && std::ranges::all_of(tags,[](uint8_t k){return k==0xff;}));
    };
    reset(0x47,0x20);
    for (unsigned missing : {1u,64u}) {
        auto journal=bind();
        ScopedWaveMemory wave(journal);
        fill(wave,4096-missing);
        rejects([&]{wave.stage();},"unsupported_scoped_wave_dcc_keys");
        check(!journal.size() && byte(keys)==0x20 && byte(planes)==0x47);
    }
    {
        auto journal=bind();
        ScopedWaveMemory wave(journal);
        fill(wave,4096);
        wave.stage();
        journal.commit();
        verify(0x47);
    }
    reset(0x63,0xc0);
    auto complete = [&] {
        auto journal=bind();
        ScopedWaveMemory wave(journal);
        wave.begin_recording();
        fill(wave,4096);
        wave.stage();
        journal.commit();
        verify(0x63);
        return std::move(wave).save();
    }();
    reset(0x75,0);
    host->write(keys+1,std::array<uint8_t,1>{0xff});
    {
        auto journal=bind();
        ScopedWaveMemory wave(journal);
        check(wave.replay(complete,{}));
        journal.commit();
        verify(0x75);
    }
}
}
