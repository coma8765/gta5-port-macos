#pragma once

// Generated register tables and scratch packets. No executable shader or
// attachment is implied by structural planning and register capture.
static void delayed_grid_tests(std::span<const uint32_t> scratch) {
    using W = uint32_t;
    gpu::SubmissionCapture c{gpu::Origin::live,1,1,0x400000,{0x100000,{}},{},{},{}};
    auto& words = c.commands.words;
    auto resource = [&](W address, std::initializer_list<W> pairs) {
        auto& r = c.resources.emplace_back();
        r.address = address;
        r.bytes.resize(pairs.size()*4);
        std::memcpy(r.bytes.data(),pairs.begin(),r.bytes.size());
    };
    constexpr W narrow = 0x200000, wide = 0x201000, uc = 0x202000, cx = 0x203000;
    resource(narrow,{0x20c,11,0x20d,0,0x212,1,0x213,0xb9c,0x207,8,0x208,8,0x209,1});
    resource(wide,{0x20c,22,0x20d,0,0x212,1,0x213,0xa0,0x207,64,0x208,1,0x209,1});
    resource(uc,{0x242,4,0x24a,0});
    resource(cx,{0x100,7});
    auto add = [&](std::initializer_list<W> data) { words.insert(words.end(),data); };
    auto barrier = [&] {
        add({0xc0004600,0x407,0xc0004600,0x410,0xc0004600,0x2e,0xc0004600,0x2c});
        const auto at = words.size();
        words.insert(words.end(),scratch.begin(),scratch.end());
        for (auto pos : {14,20,28,31}) words[at+pos] = W(c.commands.address+(at+1)*4);
    };
    std::vector<size_t> draws, launches;
    auto draw = [&] {
        add({0xc0036400,uc,0,0x80000000,2,0xc0002f00,1,0xc0012600,0x800000,0,
             0xc0001300,6,0xc0017a00,0x20000243,0x400});
        draws.push_back(words.size());
        add({0xc0033500,6,0,6,0});
    };
    auto grid = [&](bool extended) {
        add({0xc0036300,extended ? wide : narrow,0,0x80000000,7,
             extended ? 0xc0107600u : 0xc00e7600u,0x240});
        words.resize(words.size()+(extended ? 16 : 14),W(launches.size()+1));
        barrier();
        launches.push_back(words.size());
        add({0xc0031500,2,extended ? 1u : 2u,1,0x41});
    };
    draw();
    grid(false);
    barrier();
    grid(true);
    barrier();
    draw();
    // A validated graphics rebind, then another draw in the same run.
    add({0xc0039f00,cx,0,0x80000000,1,0xc0036300,narrow,0,0x80000000,7,
         0xc0036400,uc,0,0x80000000,2,0xc0017600,0x8c,123,
         0xc0039f00,cx,0,0x80000000,1,0xc0017600,0xc,456});
    draw();
    while (launches.size() < 64) {
        grid(false);
        barrier();
        if (draws.size() < 11) draw();
    }
    add({0xc0064900,0x528,0x42000000,0x300000,0,42,0,0});
    auto pre = c;
    pre.resources.clear();
    const auto first = scoped_detail::scan_indexed(pre,true);
    const auto plan = plan_scoped_indexed(c);
    for (auto p : {&first,&plan})
        check(!p->handle && !p->offscreen_draw && !p->offscreen_dispatch &&
              p->draws == draws && p->dispatches == launches && p->pre_wait_count == draws.size());
    auto fold = [&] {
        return capture_indexed_compute(c,launches,[](auto pair) {
            std::array<W,scoped_extra_words> prefix{};
            prefix[0] = pair[1];
            return prefix;
        });
    };
    const auto states = fold();
    check(states.size() == launches.size());
    for (size_t i=0; i<states.size(); ++i)
        check(states[i].offset == launches[i] && states[i].user[13] == i+1 &&
              states[i].code[0] == (i == 1 ? 22 : 11) && states[i].threads[0] == (i == 1 ? 64 : 8));
    std::vector<IndexedPassBindings> passes;
    check(scoped_indexed_draws(c,0,0,0,0,0,nullptr,launches,nullptr,&passes).empty());
    check(passes.size() == draws.size() && passes[2].sh.at(0x8c) == 123 && passes[2].sh.at(0xc) == 456);
    // Missing shape evidence must not inherit the preceding grid's state.
    c.resources[1].bytes[48] = 0x0a;
    try { (void)fold(); check(false); }
    catch (const gpu::Error& e) {
        check(std::string_view(e.reason) == "invalid_delayed_compute_state" && e.offset == launches[1]);
    }
    for (auto at : {launches[1]-54, launches[1]+1, launches[1]+4}) {
        auto bad = c;
        bad.commands.words[at] = 0;
        for (bool preliminary : {true,false}) {
            try { (void)scoped_detail::scan_indexed(bad,preliminary); check(false); }
            catch (const gpu::Error& e) { check(e.offset == (at < launches[1] ? at-1 : launches[1])); }
        }
    }

    // A full direct bank launches before a separately bound grid and
    // its barrier. Neither binding may inherit a missing workgroup axis.
    c.resources[1].bytes[48] = 9;
    words.clear();
    draws.clear();
    launches.clear();
    add({0xc0036300,wide,0,0x80000000,7,0xc0107600,0x240});
    words.resize(words.size()+16,1);
    launches.push_back(words.size());
    add({0xc0031500,3,2,4,0x41});
    grid(false);
    barrier();
    draw();
    barrier();
    add({0xc0064900,0x528,0x42000000,0x300000,0,42,0,0});
    check(scoped_detail::scan_indexed(c,true).dispatches==launches);
    check(plan_scoped_indexed(c).dispatches==launches);
    const auto leading=fold();
    check(leading.size()==2 && leading[0].code[0]==22 && leading[1].code[0]==11);
    check(leading[0].leading_grid && !leading[1].leading_grid);
    passes.clear();
    check(scoped_indexed_draws(c,0,0,0,0,0,nullptr,launches,nullptr,&passes).empty());
    check(passes.size()==1);
    for (size_t i : {0u,1u}) {
        auto& axis=c.resources[1-i].bytes[48];
        axis=10;
        try { (void)fold(); check(false); }
        catch (const gpu::Error& e) { check(e.offset==launches[i]); }
        axis=9;
    }
    for (auto pos : {launches[0]+1,launches[0]+4,launches[1]-55}) {
        auto bad=c;
        bad.commands.words[pos]=0;
        for (bool preliminary : {true,false}) {
            try { (void)scoped_detail::scan_indexed(bad,preliminary); check(false); }
            catch (const gpu::Error& e) { check(e.offset==launches[0]); }
        }
    }
    // A volume program must explicitly disable shared VGPRs in the
    // same table. A preceding register value cannot supply the proof.
    auto& sh=c.resources[1].bytes;
    auto reg=[&](size_t off,W value){ std::memcpy(sh.data()+off,&value,4); };
    reg(28,0xba0);
    auto denied=[&]{
        try { (void)fold(); check(false); }
        catch (const gpu::Error& e) {
            check(std::string_view(e.reason)=="invalid_r16_upload_resources" && e.offset==launches[0]);
        }
    };
    denied();
    sh.resize(64);
    words[4]=8;
    reg(56,0x228);
    reg(60,1);
    denied();
    reg(60,0);
    check(fold().size()==launches.size());

    // Independent dispatches can reach a conditional child before any
    // draw, then resume with more work after a full graphics barrier.
    words.clear();
    draws.clear();
    launches.clear();
    constexpr W first_guard = 0x210000, last_guard = 0x210010;
    resource(first_guard,{0,0});
    resource(last_guard,{0,0});
    auto call = [&](W guard) {
        const auto at = words.size();
        add({0xc0022000,0x31100,guard,0,0xc0023f01,0x220000,0,0x0f200004,
             0xc0022000,0x1100,0,0});
        return at;
    };
    auto bind = [&] { add({0xc0036300,narrow,0,0x80000000,7}); };
    auto direct = [&](W slots) {
        add({0xc0007600 | (slots << 16),0x240});
        words.resize(words.size()+slots,W(launches.size()+1));
        launches.push_back(words.size());
        add({0xc0031500,2,1,slots == 14 ? 2u : 1u,0x41});
    };
    auto flush = [&](W cache) {
        add({0xc0004600,0x407,0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,cache});
    };
    grid(false);
    const auto early = call(first_guard);
    barrier();
    for (W n : {8u,14u}) {
        bind();
        direct(n);
        barrier();
    }
    bind();
    direct(12);
    bind();
    direct(12);
    flush(0x103c0);
    for (W n : {8u,4u,4u}) {
        bind();
        direct(n);
    }
    bind();
    const auto event = words.size();
    add({0xc0004600,0x2c,0xc0065800,0x4000,0xfffffffe,0xff,1,0,0x19,0});
    direct(8);
    bind();
    direct(12);
    add({0xc0039f00,cx,0,0x80000000,1});
    flush(0x103e0);
    draw();
    barrier();
    call(first_guard);
    const auto late = call(last_guard);
    barrier();
    draw();
    barrier();
    add({0xc0064900,0x528,0x42000000,0x300000,0,42,0,0});
    auto raw = c;
    raw.resources.clear();
    const auto structural = scoped_detail::scan_indexed(raw,true);
    const auto resolved = plan_scoped_indexed(c);
    for (const auto* p : {&structural,&resolved}) {
        check(p->draws == draws && p->dispatches == launches && !p->handle);
        check(p->buffer_continuations.empty() && p->sync.acquires == 10);
    }
    const auto registers = fold();
    check(registers.size() == launches.size() && registers[7].user[0] == 8 &&
          registers[7].user[4] == 6 && registers[8].user[4] == 9);
    passes.clear();
    check(scoped_indexed_draws(c,0,0,0,0,0,nullptr,launches,nullptr,&passes).empty());
    check(passes.size() == draws.size());
    auto refuse = [&](const auto& input, bool preliminary, size_t fault = SIZE_MAX) {
        try { (void)scoped_detail::scan_indexed(input,preliminary); check(false); }
        catch (const gpu::Error& e) { check(fault == SIZE_MAX || e.offset == fault); }
    };
    refuse(raw,false,early);
    for (auto guard : {early,late}) {
        auto bad = c;
        auto& bytes = bad.resources[guard == early ? 4 : 5].bytes;
        bytes.back() = 1;
        refuse(bad,false,guard);
        bytes.assign(16,0);
        refuse(bad,false,guard);
    }
    for (bool preliminary : {true,false}) {
        auto bad = c;
        bad.commands.words[words.size()-5] = first_guard;
        refuse(bad,preliminary,words.size()-8); // The last predicate cannot hide an earlier alias.
        for (auto pos : {early+9,late+13,launches[1]+2,launches[2]+4,launches[4]-15,
                         launches[6]+3,event+1,event+3,event+8,draws.front()-16}) {
            bad = c;
            bad.commands.words[pos] = 0;
            refuse(bad,preliminary);
        }
        bad = c;
        bad.commands.words.resize(event+7);
        refuse(bad,preliminary);
    }
}
