#include "gpu/indexed_packet.hpp"
#include "gpu/indexed_queue.hpp"
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_stream.hpp"
#include "gpu/indexed_visibility.hpp"
#include "gpu/shader/graphics_users.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed packet mismatch");
}

constexpr auto packet(Address base, Word type, Word capacity, Word first, Word count) {
    return std::array<Word,15>{0xc0002f00, 1, 0xc0012600, Word(base), Word(base >> 32),
                               0xc0001300, capacity, 0xc0017a00, 0x20000243, type,
                               0xc0033500, count, first, count, 0};
}

void indexed_visibility() {
    constexpr uint64_t ready = uint64_t{1} << 63;
    for (const uint64_t samples : {uint64_t{0},uint64_t{0x100000003ull},ready-1}) {
        const auto words = indexed_visibility_words(samples);
        check(words.size() == 32);
        for (size_t i=0; i<words.size(); i+=2) {
            check(words[i] == ready);
            check(words[i+1] == (ready | (i == 0 ? samples : 0)));
        }
    }
    for (const uint64_t overflow : {ready,ready+1}) {
        try { (void)indexed_visibility_words(overflow); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "invalid_indexed_sample_count");
            continue;
        }
        throw std::runtime_error("accepted overflowing visibility count");
    }

    constexpr Address a = 0x110000000ull, b = a+264;
    IndexedSegments plan;
    plan.queries = {{a,0,85,97,1},{b,105,190,202,2}};
    std::array<uint8_t,544> backing{};
    const std::span<const uint8_t> bytes(backing);
    const std::vector<Snapshot> memory{
        {a-8,bytes.first(8)}, {a,bytes.subspan(8,256)}, {a+256,bytes.subspan(264,8)},
        {b,bytes.subspan(272,256)}, {b+256,bytes.subspan(528,8)}, {b+264,bytes.last(8)}};
    auto bindings = memory;
    check(reserve_indexed_queries(plan,bindings) == std::set<Address>{a,a+256,b,b+256});
    check(bindings.size() == 2 && bindings.front().address == a-8 &&
          bindings.back().address == b+264 && bindings.front().data.data() == backing.data() &&
          bindings.back().data.data() == backing.data()+536);
    auto reject = [&](const IndexedSegments& candidate, std::vector<Snapshot> ranges) {
        const auto prior = ranges;
        try { (void)reserve_indexed_queries(candidate,ranges); }
        catch (const Error&) {
            check(ranges.size() == prior.size());
            for (size_t i=0; i<prior.size(); ++i)
                check(ranges[i].address == prior[i].address &&
                      ranges[i].data.size() == prior[i].data.size() &&
                      ranges[i].data.data() == prior[i].data.data());
            return;
        }
        throw std::runtime_error("accepted ambiguous visibility storage");
    };
    for (size_t index : {3,4}) {
        auto altered = memory;
        altered.erase(altered.begin()+index);
        reject(plan,altered);
        altered = memory;
        altered[index].data = bytes.first(memory[index].data.size()-1);
        reject(plan,altered);
        altered[index].data = bytes.first(memory[index].data.size()+1);
        reject(plan,altered);
        altered = memory;
        altered.push_back(memory[index]);
        reject(plan,altered);
        altered.back() = {memory[index].address+4,bytes.first(4)};
        reject(plan,altered);
    }
    auto merged = memory;
    merged.erase(merged.begin()+4);
    merged[3].data = bytes.subspan(272,264);
    reject(plan,merged);
    auto bad = plan;
    bad.queries[1].address = a;
    reject(bad,memory);
    bad.queries[1].address = (Address{1}<<48)-256;
    reject(bad,memory);
    bad = plan;
    bad.guard_inputs.push_back({b+260,4});
    reject(bad,memory);
}

void indexed_occlusion() {
    using Words = std::vector<Word>;
    constexpr Address base = 0x100000, result = 0x1ffffff80ull;
    constexpr auto draw = packet(0x200000,0x400,9,3,6);
    constexpr auto uma = IndexedTailPolicy::uma;
    auto query = [&](Address a) {
        Words w{0xc0423700,0x40100200,Word(a),Word(a>>32)};
        w.resize(68);
        w.insert(w.end(),{0xc0024600,0x139,Word(a),Word(a>>32),0xc0017600,0xc,22});
        w.insert(w.end(),draw.begin(),draw.end());
        w.insert(w.end(),{0xc0024600,0x139,Word(a+8),Word((a+8)>>32),0xc0017600,0xc,33,
                          0xc0064900,0x06200514,0x40000000,Word(a+256),Word((a+256)>>32),1,2,0});
        return w;
    };
    auto reject = [](auto action) {
        try { action(); }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted invalid indexed query");
    };
    const auto w = query(result);
    reject([&] { plan_indexed_segments({w,{}},base); });
    auto invalid = [&](const Words& bad) {
        reject([&] { plan_indexed_segments({bad,{}},base,uma); });
    };
    auto presented = w;
    presented.insert(presented.end(),{0xc0021018,1,0,0});
    presented.insert(presented.end(),draw.begin(),draw.end());
    presented.insert(presented.end(),{0xc004105c,1,0,1,13,0,
        0xc0064900,0x528,0x42000000,0x500000,0,9,0,0});
    try {
        (void)plan_indexed_segments({presented,{}},base,uma);
        throw std::runtime_error("accepted presented indexed query");
    } catch (const Error& e) { check(std::string_view(e.reason) == "unsupported_indexed_query_flip"); }
    auto child = w;
    child.insert(child.end(),draw.begin(),draw.end());
    static constexpr Word next = 0x400000;
    const Words root{0xc0017600,0xd,11,0xc00c3f00,1,0,0,0,0,0,0,next,0,Word(child.size()),0,0,0};
    const Snapshot snapshot{next,{reinterpret_cast<const uint8_t*>(child.data()),child.size()*4}};
    auto chain = [&] { return plan_indexed_segments({root,{&snapshot,1}},base,uma); };
    const auto plan = chain();
    const auto& steps = plan.segments.at(1).queue.steps;
    const size_t start = root.size();
    check(plan.draws == 2 && steps.size() == 2 && plan.queries.size() == 1 &&
          plan.queries.front() == IndexedOcclusionQuery{result,start,start+85,start+97,0x200000001ull});
    const auto& a = std::get<IndexedDrawStep>(steps[0]);
    const auto& b = std::get<IndexedDrawStep>(steps[1]);
    check(a.occlusion_address == result && a.indices.draw_offset == 85 &&
          b.occlusion_address == 0 && b.indices.draw_offset == w.size()+10 &&
          register_value(a.registers,0x2c0d) == 11 && register_value(a.registers,0x2c0c) == 22 &&
          register_value(b.registers,0x2c0c) == 33);
    // A terminal conditional jump can separate the end registers from
    // RELEASE_MEM. The child may restore registers before completing it.
    const Words release(w.end()-8,w.end());
    auto split_at = [&](size_t at, const Words& tail, IndexedTailPolicy policy, Address target, Word mode) {
        Words parent(w.begin(),w.begin()+at);
        parent.insert(parent.end(),{0xc00c3f00,mode,0,0,0,0,0,0,
                                    Word(target),Word(target>>32),Word(tail.size()),0,0,0});
        const Snapshot data{target,{reinterpret_cast<const uint8_t*>(tail.data()),tail.size()*4}};
        return plan_indexed_segments({parent,{&data,1}},base,policy);
    };
    auto split = [&](const Words& tail, IndexedTailPolicy policy, Address target = next, Word mode = 1) {
        return split_at(w.size()-8,tail,policy,target,mode);
    };
    constexpr size_t boundary = 97+14;
    auto continued = release;
    continued.insert(continued.end(),draw.begin(),draw.end());
    const auto across = split(continued,uma);
    check(across.draws == 2 && across.queries.size() == 1 && across.segments.size() == 2 &&
          across.queries.front() == IndexedOcclusionQuery{result,0,85,boundary,0x200000001ull});
    const auto& parent = across.segments.front();
    const auto& resumed = across.segments.back();
    check(parent.consumed == boundary && parent.queue.steps.size() == 1 &&
          resumed.offset == boundary && resumed.address == next && resumed.queue.steps.size() == 1);
    const auto& measured = std::get<IndexedDrawStep>(parent.queue.steps.front());
    const auto& later = std::get<IndexedDrawStep>(resumed.queue.steps.front());
    check(measured.occlusion_address == result && measured.indices.draw_offset == 85 &&
          register_value(measured.registers,0x2c0c) == 22 && later.occlusion_address == 0 &&
          later.indices.draw_offset == 8+10 && register_value(later.registers,0x2c0c) == 33);
    const auto exact = split(release,uma);
    check(exact.queries == across.queries && exact.segments.at(1).queue.steps.empty());
    reject([&] { split(continued,IndexedTailPolicy::reject); });
    reject([&] { split(continued,uma,next,0x301); });
    reject([&] { split({},uma); });
    reject([&] { split(continued,uma,result+256); });
    for (auto index : {0,1,2,3,4,7}) {
        auto wrong = continued;
        wrong[index] ^= 1;
        reject([&] { split(wrong,uma); });
    }
    const Words preamble{0xc0039f00,0x80004,1,0x80000000,0,
                         0xc0017600,0xd,44,0xc0017600,0xe,55};
    auto restored = preamble;
    restored.insert(restored.end(),continued.begin(),continued.end());
    const auto prefixed = split(restored,uma);
    check(prefixed.draws == 2 && prefixed.queries.size() == 1 && prefixed.segments.size() == 2 &&
          prefixed.queries.front() == IndexedOcclusionQuery{result,0,85,boundary+preamble.size(),0x200000001ull});
    const auto& after = prefixed.segments.back();
    check(after.offset == boundary && after.queue.steps.size() == 1);
    const auto& inherited = std::get<IndexedDrawStep>(after.queue.steps.front());
    check(inherited.occlusion_address == 0 && inherited.indices.draw_offset == preamble.size()+8+10 &&
          register_value(inherited.registers,0x2c0c) == 33 && register_value(inherited.registers,0x2c0d) == 44 &&
          register_value(inherited.registers,0x2c0e) == 55);
    for (auto index : {1,4,6,9,14}) {
        auto wrong = restored;
        if (index == 6 || index == 9) wrong[index] = 0x400; // Invalid SH range.
        else wrong[index] ^= 1; // Misaligned CX, missing table, or wrong release address.
        reject([&] { split(wrong,uma); });
    }
    auto premature = preamble;
    premature.insert(premature.end(),draw.begin(),draw.end());
    premature.insert(premature.end(),release.begin(),release.end());
    reject([&] { split(premature,uma); });
    reject([&] { split(preamble,uma); });
    reject([&] { split(Words(draw.begin(),draw.end()),uma); });
    reject([&] { split(Words(release.begin(),release.end()-1),uma); });

    // Growth after the begin event and its SH restore moves the entire
    // measured draw to the successor. Query offsets include the jump, while
    // the child's draw packet offsets remain local to its command buffer.
    constexpr size_t begin_end = 75, draw_boundary = begin_end + 14;
    auto split_draw = [&](const Words& tail) { return split_at(begin_end,tail,uma,next,1); };
    const Words suffix(w.begin()+begin_end,w.end());
    auto with_later = suffix;
    with_later.insert(with_later.end(),draw.begin(),draw.end());
    const auto moved = split_draw(with_later);
    check(moved.draws == 2 && moved.segments.size() == 2 && moved.queries.size() == 1 &&
          moved.queries.front() == IndexedOcclusionQuery{result,0,draw_boundary+10,draw_boundary+22,0x200000001ull});
    const auto& origin = moved.segments.front();
    const auto& continuation = moved.segments.back();
    check(origin.consumed == draw_boundary && origin.queue.steps.empty() &&
          continuation.offset == draw_boundary && continuation.address == next &&
          continuation.consumed == with_later.size() && continuation.queue.steps.size() == 2);
    const auto& selected = std::get<IndexedDrawStep>(continuation.queue.steps.front());
    const auto& unmeasured = std::get<IndexedDrawStep>(continuation.queue.steps.back());
    check(selected.occlusion_address == result && selected.indices.draw_offset == 10 &&
          register_value(selected.registers,0x2c0c) == 22 && unmeasured.occlusion_address == 0 &&
          unmeasured.indices.draw_offset == suffix.size()+10 && register_value(unmeasured.registers,0x2c0c) == 33);
    check(split_draw(suffix).queries == moved.queries);
    reject([&] { split_at(begin_end,suffix,IndexedTailPolicy::reject,next,1); });
    reject([&] { split_at(begin_end,suffix,uma,next,0x301); });
    reject([&] { split_at(begin_end,suffix,uma,result+256,1); });
    for (auto index : {0,10,15,16,17,18,22,23,24,25,26,29}) {
        auto wrong = suffix;
        wrong[index] ^= 1;
        reject([&] { split_draw(wrong); });
    }
    for (const auto& [offset,count] : {std::pair{0,15},std::pair{15,4},std::pair{22,8}}) {
        auto missing = suffix;
        missing.erase(missing.begin()+offset,missing.begin()+offset+count);
        reject([&] { split_draw(missing); });
    }
    reject([&] { split_draw({}); });
    reject([&] { split_draw(Words(suffix.begin(),suffix.end()-1)); });

    const Words after_draw(w.begin()+90,w.end());
    const auto split_end = split_at(90,after_draw,uma,next,1);
    check(split_end.queries.size() == 1 && split_end.draws == 1 &&
          split_end.queries.front() == IndexedOcclusionQuery{result,0,85,111,0x200000001ull} &&
          split_end.segments.back().queue.steps.empty());
    auto wrong_end = after_draw;
    wrong_end[2] ^= 8;
    reject([&] { split_at(90,wrong_end,uma,next,1); });

    const auto alias = query(base);
    std::copy(alias.begin(),alias.end(),child.begin());
    reject(chain);
    for (auto address : {Address{0},result+4,(Address{1}<<48)-256,base,Address{0x200000}})
        invalid(query(address));
    for (auto i : {0,1,4,67,68,69,70,71,72,75,85,90,91,92,93,94,97,98,99,100,101,104}) {
        auto bad = w;
        bad[i] ^= 1;
        invalid(bad);
    }
    for (size_t size = 1; size < w.size(); ++size)
        invalid(Words(w.begin(),w.begin()+size));
    auto bad = w;
    bad.insert(bad.begin()+90,draw.begin(),draw.end());
    invalid(bad);
    bad = w;
    bad.insert(bad.begin(),{0xc0021018,1,0,0});
    invalid(bad);
    bad = w;
    const auto overlap = query(result+256);
    bad.insert(bad.end(),overlap.begin(),overlap.end());
    invalid(bad);
    Words many;
    for (size_t i=0; i<256; ++i) {
        const auto item = query(result+264*i);
        many.insert(many.end(),item.begin(),item.end());
    }
    check(plan_indexed_segments({many,{}},base,uma).queries.size() == 256);
    const auto extra = query(result+264*256);
    many.insert(many.end(),extra.begin(),extra.end());
    invalid(many);
}

void indexed_ranges() {
    IndexedSnapshotBudget budget;
    check(!budget.charge((128u << 20) + 1));
    check(budget.charge(4u << 20) && budget.charge(128u << 20));
    for (int i = 0; i < 6; ++i) check(budget.charge(128u << 20));
    check(!budget.charge((124u << 20) + 1));
    check(budget.charge(124u << 20) && !budget.charge(1));
    using Bytes = std::vector<uint8_t>;
    const Bytes frame{1,2}, sidecar{3};
    check(indexed_identity(frame,sidecar) == Bytes{
        'P','S','5','I','1', 2,0,0,0,0,0,0,0, 1,2, 1,0,0,0,0,0,0,0, 3});
    check(indexed_identity(frame,sidecar) != indexed_identity(Bytes{1},Bytes{2,3}));
    check(indexed_identity(frame,sidecar) != indexed_identity(frame,Bytes{4}));
    const auto longer = indexed_identity(Bytes(256), {});
    check(longer.size() == 277 && longer[5] == 0 && longer[6] == 1);

    const SubmissionCapture initial{Origin::generated,1,1,1,{0x1000,{0x80000000}},
                                    {0x2000,{1}},{0x3000,{2}},{{0x4000,{1,2}}}};
    auto put = [](Bytes& bytes, uint64_t n) {
        for (unsigned i = 0; i < 8; ++i) bytes.push_back(uint8_t(n >> (8*i)));
    };
    auto ranges = [&](Address second, uint64_t size = 2) {
        Bytes bytes;
        put(bytes,2);
        put(bytes,1);
        put(bytes,0x100005000ull);
        put(bytes,1);
        bytes.push_back(7);
        put(bytes,second);
        put(bytes,size);
        bytes.insert(bytes.end(),{8,9});
        put(bytes,0x6000);
        put(bytes,48);
        return bytes;
    };
    const auto valid = ranges(0x100005001ull);
    auto capture = initial;
    auto unresolved = append_indexed_ranges(capture,valid);
    check(capture.resources.size() == 3 && capture.resources[0] == initial.resources[0] &&
          capture.resources[1] == Resource{0x100005000ull,{7}} &&
          capture.resources[2] == Resource{0x100005001ull,{8,9}});
    check(unresolved.size() == 1 && unresolved[0].address == 0x6000 && unresolved[0].bytes == 48);
    auto reject = [&](const Bytes& data, std::string_view why) {
        auto candidate = initial;
        try { (void)append_indexed_ranges(candidate,data); }
        catch (const Error& error) {
            check(why == error.reason && candidate == initial);
            return;
        }
        throw std::runtime_error("accepted invalid indexed ranges");
    };
    for (Address address : {0x1003ull,0x2003ull,0x2fffull,0x4001ull,0x100005000ull})
        reject(ranges(address),"overlapping_capture_ranges");
    reject(ranges(UINT64_MAX),"capture_range_overflow");
    reject(ranges(0x5000,0),"invalid_capture_range");
    reject(ranges(0x5000,128u << 20),"invalid_capture_range");
    auto truncated = valid;
    truncated.pop_back();
    reject(truncated,"truncated_capture_range");
    auto trailing = valid;
    trailing.push_back(0);
    reject(trailing,"trailing_capture_range");
    for (unsigned i : {1u,9u}) {
        Bytes excessive(16);
        excessive[i] = 17;
        reject(excessive,"too_many_capture_ranges");
    }
}

void selected_indices() {
    constexpr std::array<uint8_t,9> bytes{0, 0x34,0x12,0x78,0x56, 0xfe,0xff,0xff,0xff};
    const auto raw = std::span(bytes).subspan(1);
    check(effective_indices(raw.first(2), 1, 7) == std::vector<Word>{0x3b, 0x19});
    check(effective_indices(raw, 2, 1) == std::vector<Word>{0x1235, 0x5679, 0xffff, 0x10000});
    check(effective_indices(raw, 4, 1) == std::vector<Word>{0x56781235, UINT32_MAX});
    auto reject = [](std::span<const uint8_t> data, Word width, Word base, std::string_view why) {
        try { (void)effective_indices(data, width, base); }
        catch (const Error& error) { check(why == error.reason); return; }
        throw std::runtime_error("accepted invalid indices");
    };
    for (auto width : {0u, 3u, 8u}) reject(raw, width, 0, "invalid_index_width");
    reject({}, 1, 0, "invalid_index_extent");
    reject(raw.first(3), 2, 0, "invalid_index_extent");
    reject(raw.first(6), 4, 0, "invalid_index_extent");
    reject(raw, 4, 2, "index_overflow");
    reject(raw, 2, UINT32_MAX - 0xfffe, "index_overflow");
    reject(raw, 1, UINT32_MAX - 0xfe, "index_overflow");
    const std::vector<uint8_t> too_many(generic_vertex_budget + 1);
    reject(too_many, 1, 0, "index_limit");
}

void graphics_user_banks() {
    auto draw = [](std::vector<Word> words) {
        constexpr auto indices = packet(0x200000, 0x400, 6, 0, 6);
        words.insert(words.end(), indices.begin(), indices.end());
        const auto queue = CommandReducer{}.reduce_indexed({words, {}}, 0x100000);
        return std::get<IndexedDrawStep>(queue.steps.at(0));
    };
    // Both stages coexist. A present zero is a value and surplus words
    // after the count must not be consumed.
    const auto step = draw({0xc0047600, 0x8b, 0x30004, 0, 42, 77,
                            0xc0037600, 0x0b, 2, UINT32_MAX, 5});
    const auto vertex = graphics_users(step, true);
    const auto pixel = graphics_users(step, false);
    check(vertex.first_sgpr == 8 && vertex.words == std::vector<Word>{0,42});
    check(pixel.first_sgpr == 0 && pixel.words == std::vector<Word>{UINT32_MAX});
    check(graphics_users(draw({0xc0017600, 0x0b, 0}), false).words.empty());

    std::vector<Word> full{0xc0217600, 0x0b, 1u << 27};
    for (Word i = 0; i < 32; ++i) full.push_back(i + 100);
    const auto all = graphics_users(draw(full), false);
    check(all.words.size() == 32 && std::equal(all.words.begin(), all.words.end(), full.begin()+3));

    auto reject = [&](std::vector<Word> words, bool primitive, std::string_view reason, Word reg) {
        const auto bad = draw(words);
        try { (void)graphics_users(bad, primitive); }
        catch (const Error& e) {
            check(e.reason == reason && e.offset == words.size()+10 && e.address == reg);
            return;
        }
        throw std::runtime_error("accepted invalid stage users");
    };
    reject({0xc0017600, 0x4b, 0}, true, "missing_stage_user_count", 0x2c8b);
    reject({0xc0017600, 0x0b, 0x08000002}, false, "stage_user_count_overflow", 0x2c0b);
    reject({0xc0017600, 0x8b, 0x10000000}, true, "shared_vgpr_not_supported", 0x2c8b);
    reject({0xc0027600, 0x0b, 6, 9, 0xc0017600, 0x0e, 5}, false, "missing_stage_user_word", 0x2c0d);
    reject({0xc0017600, 0x8b, 2, 0xc0017600, 0x0c, 9}, true, "missing_stage_user_word", 0x2c8c);
}

void indexed_context_policy() {
    constexpr auto skip = IndexedRegisterPolicy::skip_invalid_context;
    constexpr Address base = 0x100000;
    constexpr Word table = 0x300000, child = 0x400000;
    constexpr Word cx = 0xc0039f00;
    using Words = std::vector<Word>;
    auto snapshot = [](Address address, const Words& words) -> Snapshot {
        return {address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*sizeof(Word)}};
    };
    const Words pairs{0x10,11, 0x11,22, 0x10010,99, 0x80000011,98, 0x12,33};
    const std::array memory{snapshot(table,pairs)};
    const Words initial{cx,table,0,0x80000000,1};
    Words stream{cx,table+8,0,0x80000000,4};
    const auto draw = packet(0x200000,0x400,9,3,6);
    stream.insert(stream.end(),draw.begin(),draw.end());
    CommandReducer reducer;
    check(reducer.reduce_indexed({initial,memory},base).skipped_context_pairs == 0);
    const auto prior = reducer.register_state();
    auto reject = [&](auto action) {
        const auto saved = reducer.register_state();
        try { action(); }
        catch (const Error& error) {
            check(std::string_view(error.reason) == "unsupported_register" && reducer.register_state() == saved);
            return;
        }
        throw std::runtime_error("accepted unsupported register");
    };
    reject([&] { (void)reducer.reduce_indexed({stream,memory},base); });
    const auto queue = reducer.reduce_indexed({stream,memory},base,skip);
    check(queue.skipped_context_pairs == 2 && queue.steps.size() == 1);
    auto verify = [](const auto& state) {
        check(register_value(state,0xa010) == 11 && register_value(state,0xa011) == 22 &&
              register_value(state,0xa012) == 33);
    };
    verify(std::get<IndexedDrawStep>(queue.steps.front()).registers);
    verify(reducer.register_state());
    check(register_value(prior,0xa010) == 11 && !register_value(prior,0xa011));
    reject([&] { (void)reducer.reduce_indexed({stream,memory},base); });

    // A second segment inherits the register file. Count skipped writes across both segments.
    Words root{cx,table,0,0x80000000,3,0xc00c3f00,1,0,0,0,0,0,0,
               child,0,Word(stream.size()),0,0,0};
    const std::array chain{memory.front(),snapshot(child,stream)};
    reject([&] { (void)plan_indexed_segments({root,chain},base); });
    reject([&] { (void)plan_indexed_segments({root,chain},base,IndexedTailPolicy::uma); });
    const auto plan = plan_indexed_segments({root,chain},base,IndexedTailPolicy::uma,skip);
    check(plan.skipped_context_pairs == 3 && plan.segments.size() == 2 && plan.draws == 1);
    check(plan.segments.front().queue.skipped_context_pairs == 1 &&
          plan.segments.back().queue.skipped_context_pairs == 2);
    verify(plan.final_state);
    verify(std::get<IndexedDrawStep>(plan.segments.back().queue.steps.at(0)).registers);

    auto unsupported = [&](Word header, Word index) {
        const Words bad{0x10,44,index,55};
        const std::array ranges{snapshot(table,bad)};
        const Words commands{header,table,0,0x80000000,2};
        reject([&] { (void)reducer.reduce_indexed({commands,ranges},base,skip); });
        reject([&] { (void)plan_indexed_segments({commands,ranges},base,IndexedTailPolicy::uma,skip); });
    };
    for (Word header : {0xc0036300u,0xc0036400u}) unsupported(header,0x10010);
    // Masking is only a skip predicate. It never authorizes tagged writes.
    for (Word index : {0x400u,0xffffu,0x70000012u,0x70000400u,0x7000ffffu}) unsupported(cx,index);
}

void indexed_uma_tail() {
    using Words = std::vector<Word>;
    constexpr Address base = 0x100000, src = 0x100400000ull, dst = 0x200800000ull;
    constexpr Address next = 0x800000;
    const auto draw = packet(0x200000, 0x400, 9, 3, 6);
    const Words stamp{0xc0064900, 0x528, 0x60000000, 0x500008, 0, 0, 0, 0};
    const auto batch = [&](Word n, size_t count = 2) {
        Words words(draw.begin(),draw.end());
        for (size_t i=0; i<count; ++i) {
            const Address delta = i*next;
            words.insert(words.end(),{0xc0055000,0x80000000,
                Word(src+delta),Word((src+delta)>>32),Word(dst+delta),Word((dst+delta)>>32),
                0x40000000u|n});
        }
        words.insert(words.end(),{0xc0021018,1,0,0,0xc004105c,1,0,1,13,0,
            0xc0064900,0x528,0x42000000,0x500000,0,9,0,0});
        return words;
    };
    constexpr size_t first = 15, second = first+7, wait = second+7;
    constexpr Word chunk = 1u<<20;
    static_assert(indexed_copy_budget == 64*chunk);
    const std::vector<uint8_t> backing(chunk+4);
    const auto snapshots = [&](size_t n, size_t count = 2) {
        auto bytes = std::span(backing).first(n);
        std::vector<Snapshot> result;
        for (size_t i=0; i<count; ++i) {
            result.push_back({src+i*next,bytes});
            result.push_back({dst+i*next,bytes});
        }
        return result;
    };
    const auto memory = snapshots(16);
    const auto words = batch(16);
    auto reject = [&](const Words& stream, std::span<const Snapshot> resources,
                      bool use_default = false) {
        try {
            if (use_default) (void)plan_indexed_segments({stream,resources},base);
            else (void)plan_indexed_segments({stream,resources},base,IndexedTailPolicy::uma);
        } catch (const Error&) { return; }
        throw std::runtime_error("accepted invalid indexed UMA tail");
    };
    reject(words,memory,true);
    for (bool timestamp : {false,true}) {
        auto stream = words;
        if (timestamp) stream.insert(stream.begin()+wait,stamp.begin(),stamp.end());
        const auto plan = plan_indexed_segments({stream,memory},base,IndexedTailPolicy::uma);
        check(plan.existing_display && plan.draws == 1 && plan.copies.size() == 2 &&
              plan.wait && plan.wait->offset == wait+(timestamp ? stamp.size() : 0) &&
              plan.flip && plan.flip->offset == plan.wait->offset+4);
        for (size_t i=0; i<2; ++i) {
            const auto& copy = plan.copies[i];
            check(copy.offset == first+i*7 && copy.source == src+i*next &&
                  copy.destination == dst+i*next && copy.bytes == 16);
        }
        if (timestamp) {
            const auto& step = std::get<SyncStep>(plan.segments.at(0).queue.steps.at(1));
            check(step.timestamp && step.offset == wait && step.address == 0x500008);
        }
    }
    for (size_t i=0; i<memory.size(); ++i) {
        auto altered = memory;
        altered[i].data = std::span(backing).first(20);
        reject(words,altered);
        altered[i].data = std::span(backing).first(12);
        reject(words,altered);
        auto unaligned = words;
        unaligned[first+7*(i/2)+2+2*(i%2)] += 2;
        altered = memory;
        altered[i].address += 2;
        reject(unaligned,altered);
    }
    reject(batch(14),snapshots(14));
    reject(batch(0),snapshots(0));
    for (const auto& [count,bytes] : {std::pair{71u,65536u},std::pair{64u,chunk},std::pair{128u,4u}}) {
        auto stream = batch(bytes,count);
        auto ranges = snapshots(bytes,count);
        reject(stream,ranges,true);
        const auto plan = plan_indexed_segments({stream,ranges},base,IndexedTailPolicy::uma);
        check(plan.existing_display && plan.copies.size() == count && plan.wait &&
              plan.wait->offset == first+7*count);
        for (size_t i=0; i<count; ++i) {
            const auto& copy = plan.copies[i];
            check(copy.offset == first+7*i && copy.bytes == bytes &&
                  copy.source == src+i*next && copy.destination == dst+i*next);
        }
        if (count*bytes == indexed_copy_budget) {
            // The final pair is still disjoint and exact, but four bytes over budget.
            stream[first+7*count-1] += 4;
            ranges[ranges.size()-2].data = backing;
            ranges.back().data = backing;
            try {
                (void)plan_indexed_segments({stream,ranges},base,IndexedTailPolicy::uma);
                check(false);
            } catch (const Error& error) {
                check(std::string_view(error.reason) == "invalid_indexed_copy" &&
                      error.offset == first+7*(count-1));
            }
        }
    }
    try {
        (void)plan_indexed_segments({batch(4,129),snapshots(4,129)},base,IndexedTailPolicy::uma);
        check(false);
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "invalid_indexed_copy" &&
              error.offset == first+7*128);
    }
    auto bad = words;
    bad[first+1] ^= 1;
    reject(bad,memory);
    bad = words;
    bad[second+6] ^= 0x40000000;
    reject(bad,memory);
    bad = words;
    bad[first+4] = bad[first+2];
    bad[first+5] = bad[first+3];
    reject(bad,memory);
    bad = words;
    bad[second+2] = bad[first+4];
    bad[second+3] = bad[first+5];
    reject(bad,memory);
    bad = words;
    bad[second+4] = Word(base+4);
    bad[second+5] = 0;
    auto alias = memory;
    alias.back().address = base+4;
    reject(bad,alias);
    bad = words;
    bad.insert(bad.begin()+wait,stamp.begin(),stamp.end());
    bad[wait+2] = 0x40000000; // Ordinary releases cannot separate copies from the wait.
    reject(bad,memory);
    bad = words;
    bad.insert(bad.begin()+second,0x80000000);
    reject(bad,memory);
    bad = words;
    bad.insert(bad.begin()+wait,draw.begin(),draw.end());
    reject(bad,memory);
    bad = words;
    bad.insert(bad.begin()+wait+4,draw.begin(),draw.end());
    reject(bad,memory);
    reject(Words(words.begin(),words.begin()+wait),memory);

    // A child DCB owns the display tail. Copy offsets include the entire
    // consumed root (draw and transfer), as well as the child's own draw.
    constexpr Word child = 0x110000;
    auto chain = [&](Words root, const Words& tail, bool use_default = false) {
        root.insert(root.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,Word(tail.size()),0,0,0});
        auto ranges = memory;
        ranges.push_back({child,{reinterpret_cast<const uint8_t*>(tail.data()),tail.size()*sizeof(Word)}});
        if (use_default) return plan_indexed_segments({root,ranges},base);
        return plan_indexed_segments({root,ranges},base,IndexedTailPolicy::uma);
    };
    const Words root(draw.begin(),draw.end());
    const auto chained = chain(root,words);
    const auto origin = root.size()+14;
    check(chained.segments.size()==2 && chained.segments.back().offset==origin &&
          chained.draws==2 && chained.existing_display && chained.copies.size()==2 &&
          chained.wait && chained.wait->offset==origin+wait &&
          chained.flip && chained.flip->offset==origin+wait+4);
    for (size_t i=0; i<2; ++i) {
        const auto& copy = chained.copies[i];
        check(copy.offset==origin+first+7*i && copy.source==src+i*next &&
              copy.destination==dst+i*next && copy.bytes==16);
    }
    try {
        (void)chain(root,words,true);
        check(false);
    } catch (const Error&) {}
    for (Word command : {Word(base),child}) {
        auto overlap = words;
        overlap[second+4] = command+4;
        overlap[second+5] = 0;
        try {
            (void)chain(root,overlap);
            check(false);
        } catch (const Error& error) {
            check(std::string_view(error.reason)=="indexed_copy_alias" && error.address==command+4);
        }
    }
    for (auto split : {wait, wait+4}) try {
        (void)chain(Words(words.begin(),words.begin()+split),Words(words.begin()+split,words.end()));
        check(false);
    } catch (const Error& error) {
        check(std::string_view(error.reason)=="unsupported_indexed_copy_order");
    }
}

void repeated_display_wait() {
    using Words = std::vector<Word>;
    constexpr Word root=0x100000, child=0x110000, predicate=0x120000;
    constexpr Word color=0x400000, mask=0x500000, cx=0x130000, sh=0x140000, uc=0x150000;
    Words context{0x318,color>>8,0x390,0,0x31b,0,0x31c,0xa828,0x31d,0,
                  0x31e,0x48,0x3b8,0x4dc6c000,0x3b0,(127<<14)|127,0x31f,mask>>8,
                  0x398,0,0x323,0,0x324,0,0x202,0xcc0020,0x8e,15};
    const Words final(context.begin(),context.end()-4);
    const Words shader{0xc8,0x300,0xc9,0}, config{0x242,17}, taken{1,0,0,0,0,0};
    Words pass{0xc0031068,3,0,0,0,0xc0004600,0x2e,
               0xc0039f00,cx,0,0x80000000,14,0xc0036300,sh,0,0x80000000,2,
               0xc0036400,uc,0,0x80000000,1,0xc0002f00,1,0xc0012d00,3,2,
               0xc0011068,2,0};
    const Words acquire{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0};
    const auto draw = packet(0x200000,0x400,9,3,6);
    Words w{0xc0021018,1,0,0};
    w.insert(w.end(),acquire.begin(),acquire.end());
    w.insert(w.end(),{0xc0031500,1,1,1,0x41});
    w.insert(w.end(),acquire.begin(),acquire.end());
    w.insert(w.end(),{0xc0039f00,cx+256,0,0x80000000,12});
    w.insert(w.end(),draw.begin(),draw.end());
    w.insert(w.end(),acquire.begin(),acquire.end());
    const auto again = w.size();
    w.insert(w.end(),{0xc0021018,1,0,0,
                      0xc0022000,0x31100,predicate,0,0xc0023f01,child,0,
                      0x0f200000u|Word(pass.size()),0xc0022000,0x1100,0,0,
                      0xc004105c,1,0,1,0,0,0xc0064900,0x528,0x42000000,0x180000,0,9,0,0});
    auto snapshot = [](Word a,const Words& words) -> Snapshot {
        return {a,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*sizeof(Word)}};
    };
    const std::array memory{snapshot(child,pass),snapshot(predicate,taken),snapshot(cx,context),
                            snapshot(cx+256,final),snapshot(sh,shader),snapshot(uc,config)};
    auto reject = [&](const Words& words, IndexedTailPolicy tail=IndexedTailPolicy::uma) {
        try { (void)plan_indexed_segments({words,memory},root,tail); }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted invalid repeated wait");
    };
    reject(w,IndexedTailPolicy::reject);
    const auto plan = plan_indexed_segments({w,memory},root,IndexedTailPolicy::uma);
    check(plan.wait && plan.wait->offset == 0 && plan.repeated_wait && plan.repeated_wait->offset == again &&
          plan.draws == 1 && !plan.existing_display && plan.before_flip && plan.before_flip->child == child &&
          plan.display_metadata && plan.display_metadata->cmask == mask && plan.depth_entries.empty() &&
          plan.guard_inputs.size() == 5 && register_value(plan.final_state,0x2cc8) == 0x300);
    // Growth precedes the entire display sequence. The branch discards
    // the parent's suffix, so only consumed words advance logical offsets.
    auto grown = [&](const Words& stream, size_t split, IndexedTailPolicy policy=IndexedTailPolicy::uma) {
        constexpr Word target = 0x160000;
        Words parent(draw.begin(),draw.end());
        parent.insert(parent.end(),stream.begin(),stream.begin()+split);
        const Words tail(stream.begin()+split,stream.end());
        parent.insert(parent.end(),{0xc00c3f00,1,0,0,0,0,0,0,target,0,Word(tail.size()),0,0,0,
                                    0x80000000,0x80000000});
        std::vector<Snapshot> ranges(memory.begin(),memory.end());
        ranges.push_back(snapshot(target,tail));
        return plan_indexed_segments({parent,ranges},root,policy);
    };
    const auto chained = grown(w,0);
    const auto origin = draw.size()+14;
    check(chained.segments.size()==2 && chained.segments.front().consumed==origin &&
          chained.segments.back().offset==origin && chained.draws==2 && !chained.existing_display &&
          chained.wait && chained.wait->offset==origin && chained.repeated_wait &&
          chained.repeated_wait->offset==origin+again && chained.flip && chained.flip->offset==origin+again+16 &&
          chained.display_metadata && chained.display_metadata->cmask==mask &&
          chained.guard_inputs.size()==5 && register_value(chained.final_state,0x2cc8)==0x300);
    const auto& steps = chained.segments.back().queue.steps;
    check(steps.size()==6 && std::get<GridStep>(steps[1]).offset==12 &&
          std::get<IndexedDrawStep>(steps[3]).indices.draw_offset==40 &&
          std::get<SyncStep>(steps.back()).offset==again+22);
    auto reject_growth = [&](const Words& stream, size_t split, IndexedTailPolicy policy=IndexedTailPolicy::uma) {
        try { (void)grown(stream,split,policy); }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted split display sequence");
    };
    reject_growth(w,0,IndexedTailPolicy::reject);
    reject_growth(w,4); // First wait in parent, otherwise valid child sequence.
    reject_growth(w,again);
    reject_growth(w,again+4); // Flip must stay in the same segment.
    Words overlay{0xc0064900,0x6000528,0x60000000,0x190000,0,0,0,0,
                   0xc0004600,0x407,0xc0004600,0x410,0xc0004600,0x2e,0xc0004600,0x2c};
    overlay.insert(overlay.end(),acquire.begin(),acquire.end());
    const auto first_overlay = overlay.size();
    for (Word k = 0; k < 3; ++k) {
        overlay.insert(overlay.end(),{0xc0017600,0xd,k+1});
        overlay.insert(overlay.end(),draw.begin(),draw.end());
    }
    overlay.insert(overlay.end(),{0xc0039f00,cx+256,0,0x80000000,12});
    auto display = [&](const Words& tail) {
        auto stream = w;
        stream.insert(stream.begin()+again+4,tail.begin(),tail.end());
        return stream;
    };
    const auto batch = grown(display(overlay),0);
    check(batch.draws==5 && batch.display_metadata && batch.display_metadata->cmask==mask &&
          batch.repeated_wait->offset==origin+again && batch.flip->offset==origin+again+16+overlay.size());
    const auto& events = batch.segments.back().queue.steps;
    for (size_t k = 0; k < 3; ++k) {
        const auto& step = std::get<IndexedDrawStep>(events.at(events.size()-4+k));
        check(step.indices.draw_offset==again+4+first_overlay+18*k+13 && !step.indices.automatic &&
              register_value(step.registers,0x2c0d)==k+1);
    }
    auto invalid_overlay = overlay;
    invalid_overlay.erase(invalid_overlay.begin()+16,invalid_overlay.begin()+first_overlay);
    reject_growth(display(invalid_overlay),0);
    invalid_overlay = overlay;
    invalid_overlay[2] = 0x40000000; // Ordinary signal instead of timestamp.
    reject_growth(display(invalid_overlay),0);
    invalid_overlay = overlay;
    invalid_overlay[first_overlay+1] = 0x400;
    reject_growth(display(invalid_overlay),0);
    for (const Words extra : {Words{0xc0031500,1,1,1,0x41},
                              Words{0xc0002f00,1,0xc0017a00,0x20000243,0x400,0xc0012d00,3,2},
                              Words{0xc0055000,0,0,0,0,0,0}}) {
        invalid_overlay = overlay;
        invalid_overlay.insert(invalid_overlay.begin()+first_overlay+18,extra.begin(),extra.end());
        reject_growth(display(invalid_overlay),0);
    }
    auto unguarded = display(overlay);
    const auto guard_at = unguarded.begin()+again+4+overlay.size();
    unguarded.erase(guard_at,guard_at+12);
    reject_growth(unguarded,0);

    // A guarded metadata pass can separate two acquired overlay batches.
    // Its confirmation belongs to the original display slot, even after growth.
    check(batch.overlay_waits.empty());
    Words phase(overlay.begin(),overlay.begin()+first_overlay);
    const auto guard = phase.size();
    phase.insert(phase.end(),w.begin()+again+4,w.begin()+again+16);
    phase.insert(phase.end(),{0xc0039f00,cx+256,0,0x80000000,12});
    const auto batches = phase.size();
    for (Word k = 0; k < 2; ++k) {
        phase.insert(phase.end(),acquire.begin(),acquire.end());
        phase.insert(phase.end(),{0xc0017600,0xd,k+5});
        phase.insert(phase.end(),draw.begin(),draw.end());
        phase.insert(phase.end(),{0xc0039f00,cx+256,0,0x80000000,12});
    }
    const auto stamp = phase.size();
    phase.insert(phase.end(),{0xc0064900,0x6000528,0x60000000,0x190008,0,0,0,0});
    const auto confirmation = phase.size();
    phase.insert(phase.end(),w.begin()+again,w.begin()+again+4);
    auto complete = [&](Words middle) {
        middle.insert(middle.end(),overlay.begin(),overlay.end());
        return display(middle);
    };
    for (bool active : {false,true}) {
        auto middle = phase;
        middle[guard+2] = predicate+(active ? 0 : 16);
        const auto result = grown(complete(middle),0);
        check(result.wait && result.wait->offset==origin && result.repeated_wait &&
              result.repeated_wait->offset==origin+again && result.overlay_waits.size()==1 &&
              result.draws==batch.draws+2 && result.depth_entries.empty() &&
              result.guard_inputs.size()==batch.guard_inputs.size()+(active ? 5 : 1) &&
              result.before_flip && result.before_flip->predicate==predicate &&
              result.display_metadata && result.display_metadata->cmask==mask &&
              result.flip && result.flip->offset==batch.flip->offset+phase.size());
        const auto& confirmed = result.overlay_waits.front();
        check(confirmed.offset==origin+again+4+confirmation &&
              confirmed.handle==result.wait->handle && confirmed.index==result.wait->index);
    }
    auto twice = phase;
    twice.insert(twice.end(),phase.begin(),phase.end());
    const auto more = grown(complete(twice),0);
    check(more.overlay_waits.size()==2 && more.draws==batch.draws+4 &&
          more.overlay_waits[1].offset==more.overlay_waits[0].offset+phase.size());
    Words many;
    for (size_t n=0; n<24; ++n) many.insert(many.end(),phase.begin(),phase.end());
    check(grown(complete(many),0).guard_inputs.size()==125);
    many.insert(many.end(),phase.begin(),phase.end());
    try { (void)grown(complete(many),0); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason)=="indexed_guard_limit"); }
    reject(complete(phase),IndexedTailPolicy::reject);
    reject_growth(complete(phase),again+4+confirmation);
    for (size_t field : {1,2,3}) {
        auto wrong = phase;
        wrong[confirmation+field] ^= 2;
        reject(complete(wrong));
    }
    auto omit = [&](size_t begin,size_t end) {
        auto missing = phase;
        missing.erase(missing.begin()+begin,missing.begin()+end);
        reject(complete(missing));
    };
    omit(guard-acquire.size(),guard);
    omit(guard,guard+12);
    omit(batches,batches+acquire.size());
    omit(batches,stamp);
    omit(confirmation,phase.size());
    auto broken = phase;
    broken[guard+9] = 0; // Missing predicate reset.
    reject(complete(broken));
    broken = phase;
    broken[guard+2] = predicate+32; // Predicate has no snapshot.
    reject(complete(broken));
    broken = phase;
    broken[guard+5] = child+4; // Taken child extends past its snapshot.
    reject(complete(broken));
    auto signal = phase;
    signal[stamp+2] = 0x40000000;
    reject(complete(signal));
    auto grid = phase;
    grid.insert(grid.begin()+batches+acquire.size(),{0xc0031500,1,1,1,0x41});
    reject(complete(grid));
    reject(display(phase)); // No final overlay.
    auto no_guard = complete(phase);
    const auto terminal = no_guard.begin()+again+4+phase.size()+overlay.size();
    no_guard.erase(terminal,terminal+12);
    reject(no_guard);
    for (auto i : {again+1,again+2,again+3}) {
        auto bad = w;
        bad[i] ^= 2;
        reject(bad);
        reject_growth(bad,0);
    }
    auto bad = w;
    bad.erase(bad.begin()+again-8,bad.begin()+again);
    reject(bad);
    bad = w;
    bad.insert(bad.begin()+again,draw.begin(),draw.end());
    reject(bad);
    bad = w;
    bad.insert(bad.begin()+again,{0xc0021018,1,0,0});
    reject(bad);
    for (size_t i : {1,25,27}) {
        context[i] ^= 0x100;
        reject(w);
        context[i] ^= 0x100;
    }
    pass[6] = 0x2c;
    reject(w);
    const auto& target = *plan.display_metadata;
    std::array<Resource,2> writes{{{color,std::vector<uint8_t>(target.color.size)},
                                   {mask,std::vector<uint8_t>(target.cmask_bytes,0xff)}}};
    validate_indexed_display_metadata(target,color,writes);
    auto invalid = [&](Address display) {
        try { validate_indexed_display_metadata(target,display,writes); }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted incomplete fast-clear elimination");
    };
    invalid(color+65536);
    writes[1].bytes.back() = 0;
    invalid(color);
    writes[1].bytes.pop_back();
    invalid(color);
}

void chained_display_guards() {
    using Words = std::vector<Word>;
    constexpr Word base = 0x100000, child = 0x110000, depth = 0x120000;
    constexpr Word yes = 0x130000, no = 0x140000, cx = 0x150000, sh = 0x160000, uc = 0x170000;
    const Words context{0,0x60,0x200,0,0x202,0,2,0,0x10,0x183,0x11,0x181,
                        0x12,0x4000,0x14,0x4000,0x13,0x6000,0x15,0x6000,
                        0x1a,1,0x1b,1,0x1c,1,0x1d,1};
    const Words shader{0xc8,0x300,0xc9,0}, config{0x242,17}, taken{0,1}, skipped{0,0};
    const Words pass{0xc0031068,3,0,0,0,0xc0004600,0x2c,
                     0xc0039f00,cx,0,0x80000000,14,0xc0036300,sh,0,0x80000000,2,
                     0xc0036400,uc,0,0x80000000,1,0xc0002f00,1,0xc0012d00,3,2,
                     0xc0011068,2,0};
    auto guard = [&](Words& w, Word predicate) {
        w.insert(w.end(),{0xc0022000,0x31100,predicate,0,0xc0023f01,depth,0,
                          0x0f200000u|Word(pass.size()),0xc0022000,0x1100,0,0});
    };
    const auto draw = packet(0x200000,0x400,9,3,6);
    const Words root(draw.begin(),draw.end());
    const Words wait{0xc0021018,1,0,0};
    const Words flip{0xc004105c,1,0,1,0,0,0xc0064900,0x528,0x42000000,0x180000,0,9,0,0};
    auto plan = [&](Words parent, const Words& tail) {
        parent.insert(parent.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,Word(tail.size()),0,0,0});
        auto snapshot = [](Word a,const Words& w) -> Snapshot {
            return {a,{reinterpret_cast<const uint8_t*>(w.data()),w.size()*sizeof(Word)}};
        };
        const std::array memory{snapshot(child,tail),snapshot(depth,pass),snapshot(yes,taken),
                                snapshot(no,skipped),snapshot(cx,context),snapshot(sh,shader),snapshot(uc,config)};
        return plan_indexed_segments({parent,memory},base);
    };
    auto reject = [&](const Words& parent, const Words& tail, std::string_view reason) {
        try { (void)plan(parent,tail); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted unsafe chained display");
    };
    constexpr size_t origin = 15+14;
    Words tail = wait;
    tail.insert(tail.end(),flip.begin(),flip.end());
    const auto plain = plan(root,tail);
    check(plain.existing_display && plain.draws == 1 && !plain.before_flip &&
          plain.wait && plain.wait->offset == origin && plain.flip && plain.flip->offset == origin+4);

    // The predicate observes zero in the future DCB's flip argument. The
    // later jump still must reject that DCB as a protected input.
    auto earlier = root;
    guard(earlier,child+8*4);
    reject(earlier,tail,"indexed_guard_alias");
    Words guarded;
    guard(guarded,yes);
    guarded.insert(guarded.end(),draw.begin(),draw.end());
    guarded.insert(guarded.end(),wait.begin(),wait.end());
    guard(guarded,no);
    guarded.insert(guarded.end(),flip.begin(),flip.end());
    const auto display = plan(root,guarded);
    check(display.existing_display && display.draws == 2 && display.segments.size() == 2 &&
          display.wait && display.wait->offset == origin+27 && display.flip && display.flip->offset == origin+43 &&
          display.before_flip && display.before_flip->predicate == no && display.guard_inputs.size() == 6);
    check(display.depth_entries.size() == 1 && display.depth_entries.front().first == origin);
    const auto& after = std::get<IndexedDrawStep>(display.segments.back().queue.steps.front());
    check(after.indices.draw_offset == 22 && register_value(after.registers,0x2cc8) == 0x300 &&
          register_value(after.registers,0xc242) == 17 && !register_value(after.registers,0xa010));
    auto bad = guarded;
    bad[2] = base+16;
    reject(root,bad,"indexed_guard_alias");
    bad = guarded;
    bad[31+2] = yes;
    reject(root,bad,"unsupported_indexed_predicate");
    tail.insert(tail.begin()+4,{0xc0031500,1,1,1,0x41});
    reject(root,tail,"invalid_indexed_flip");
    auto before = root;
    before.insert(before.end(),tail.begin(),tail.begin()+9);
    reject(before,flip,"invalid_indexed_flip");
}

void indexed_segments() {
    constexpr Address base = 0x100000, child = 0x100400000ull;
    using Words = std::vector<Word>;
    const auto indices = packet(0x200000, 0x400, 9, 3, 6);
    Words tail{0xc0021018, 1, 0, 0};
    tail.insert(tail.end(), indices.begin(), indices.end());
    tail.insert(tail.end(), {0xc004105c, 1, 0, 1, 0, 0,
                             0xc0064900, 0x528, 0x42000000, 0x500000, 0, 9, 0, 0});
    Words root{0xc0017600, 0xc, 77};
    root.insert(root.end(), indices.begin(), indices.end());
    root.insert(root.end(), {0xc00c3f00, 1, 0, 0, 0, 0, 0, 0,
                             Word(child), Word(child >> 32), Word(tail.size()), 0, 0, 0});
    auto snapshot = [](Address address, const Words& words) -> Snapshot {
        return {address, {reinterpret_cast<const uint8_t*>(words.data()), words.size()*sizeof(Word)}};
    };
    const auto target = snapshot(child, tail);
    const std::array memory{target};
    const auto plan = plan_indexed_segments({root, memory}, base);
    check(plan.segments.size() == 2 && plan.draws == 2);
    const auto& first = plan.segments[0];
    const auto& second = plan.segments[1];
    check(first.address == base && first.offset == 0 &&
          second.address == child && second.offset == root.size());
    const auto& draw = std::get<IndexedDrawStep>(first.queue.steps.at(0));
    check(draw.indices.draw_offset == 13 && register_value(draw.registers, 0x2c0c) == 77);
    const auto& steps = second.queue.steps;
    const auto it = std::find_if(steps.begin(), steps.end(), [](const auto& step) {
        return std::holds_alternative<IndexedDrawStep>(step);
    });
    check(it != steps.end());
    const auto& inherited = std::get<IndexedDrawStep>(*it);
    check(inherited.indices.draw_offset == 14 && register_value(inherited.registers, 0x2c0c) == 77);
    const auto& release = std::get<SyncStep>(steps.back());
    check(release.offset == 25 && release.kind == SyncStep::release && release.interrupt &&
          release.address == 0x500000 && release.value == 9);
    check(plan.wait && plan.wait->offset == 32 && plan.wait->handle == 1 && plan.wait->index == 0 &&
          plan.flip && plan.flip->offset == 51 && plan.flip->handle == 1 &&
          plan.flip->buffer == 0 && plan.flip->mode == 1 && !plan.before_flip);

    auto reject = [&](const Words& words, std::initializer_list<Snapshot> resources) {
        try { (void)plan_indexed_segments({words, resources}, base); }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted invalid indexed chain");
    };
    reject(root, {});
    reject(root, {{child, target.data.first(target.data.size()-1)}});
    reject(root, {target, {child + 4, target.data.subspan(4)}});
    auto cycle = root;
    cycle[28] = Word(root.size());
    reject(cycle, {snapshot(child, cycle)});
    auto alias = root;
    alias[26] = Word(base + 4);
    alias[27] = 0;
    reject(alias, {snapshot(base + 4, tail)});
    // A branch discards the suffix for execution, but it remains command storage.
    const Address suffix = base + root.size()*sizeof(Word);
    auto discarded = root;
    discarded.insert(discarded.end(), tail.begin(), tail.end());
    const auto skipped = plan_indexed_segments({discarded, memory}, base);
    check(skipped.draws == 2 && skipped.segments.at(1).offset == 32 &&
          skipped.wait && skipped.wait->offset == 32 && skipped.flip && skipped.flip->offset == 51);
    discarded[26] = Word(suffix);
    discarded[27] = 0;
    reject(discarded, {snapshot(suffix, tail)});

    const Words pair{0xc, 77};
    auto table_root = root, table_tail = tail;
    table_root.insert(table_root.end(), pair.begin(), pair.end());
    table_tail.insert(table_tail.begin()+4, {0xc0036300, Word(suffix), 0, 0x80000000, 1});
    table_root[28] = Word(table_tail.size());
    reject(table_root, {snapshot(suffix, pair), snapshot(child, table_tail)});

    auto call_root = root, call_tail = tail;
    call_tail.insert(call_tail.begin()+19, {0xc0022000, 0x31100, 0x600000, 2,
                                          0xc0023f01, 0x700000, 3, 0x0f200023,
                                          0xc0022000, 0x1100, 0, 0});
    call_root[28] = Word(call_tail.size());
    const std::array call_memory{snapshot(child, call_tail)};
    const auto call = plan_indexed_segments({call_root, call_memory}, base);
    check(call.wait && call.wait->offset == 32 && call.flip && call.flip->offset == 63 &&
          call.before_flip && call.before_flip->predicate == 0x200600000ull &&
          call.before_flip->child == 0x300700000ull && call.before_flip->count == 35);
    call_tail[23] = 0xc0023f00; // Unguarded call inside the predicate wrapper.
    reject(call_root, {snapshot(child, call_tail)});
    auto early = root;
    early.insert(early.begin()+18, tail.begin()+25, tail.end());
    reject(early, {target});
    auto mismatch = tail;
    mismatch[20] = 2;
    reject(root, {snapshot(child, mismatch)});
    auto over = root;
    over[4] = generic_vertex_budget / 6; // Valid alone, insufficient budget for the child.
    reject(over, {target});
    auto conditional = root;
    conditional[19] = 0x301;
    reject(conditional, {target});
    auto guarded = root;
    guarded.insert(guarded.begin()+18, {0xc0032200, 0x50000, 0, 0, 14});
    reject(guarded, {target});
}

void indexed_buffer_acquire() {
    using Words = std::vector<Word>;
    constexpr Address base = 0x100000;
    constexpr Word table = 0x200000, child = 0x300000;
    const std::array<uint8_t,8> pair{0x13,2,0,0, 0x90,0,0,0};
    const std::array<uint8_t,8> color{0x18,3,0,0, 0x55,0,0,0};
    const std::array<Snapshot,3> memory{{{table,pair},{table+8,color},{table+16,pair}}};
    const Words stream{0xc0036300,table,0,0x80000000,1,
                       0xc0087600,0x240,1,2,3,4,5,6,7,8,
                       0xc0031500,4,1,1,0x41, 0xc0004600,0x407,
                       0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103e0};
    const Words context{0xc0039f00,table,0,0x80000000,1};
    CommandReducer reducer;
    const Words empty{0xc0039f00,0x80004,1,0x80000000,0};
    for (const auto& restore : {Words{},context,empty}) {
        auto words = stream;
        words.insert(words.begin()+20, restore.begin(), restore.end());
        const auto queue = reducer.reduce_indexed({words,memory},base);
        check(queue.steps.size() == 3);
        const auto& grid = std::get<GridStep>(queue.steps[0]);
        const auto& flush = std::get<SyncStep>(queue.steps[1]);
        const auto& acquire = std::get<SyncStep>(queue.steps[2]);
        check(grid.offset == 15 && grid.x == 4 && register_value(grid.registers,0x2e40) == 1);
        check(flush.kind == SyncStep::event && flush.value == 0x407 && flush.offset == words.size()-10);
        check(acquire.kind == SyncStep::acquire && acquire.value == 0x103e0 && acquire.offset == flush.offset+2);
    }
    auto reject = [&](const Words& words) {
        const auto saved = reducer.register_state();
        try { (void)reducer.reduce_indexed({words,memory},base); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "unsupported_sync" && e.offset == words.size()-8 &&
                  reducer.register_state() == saved);
            return;
        }
        throw std::runtime_error("accepted unproven buffer acquire");
    };
    auto mutate = [&](size_t index, Word value) {
        auto words = stream;
        words[index] = value;
        reject(words);
    };
    mutate(0,0xc0039f00); // No fresh SH table, despite inherited SH values.
    auto single = stream;
    single[5] = 0xc0047600;
    single.erase(single.begin()+11,single.begin()+15);
    const auto one = reducer.reduce_indexed({single,memory},base);
    check(one.steps.size() == 3 && std::get<SyncStep>(one.steps.back()).value == 0x103e0);
    single[13] = 2;
    reject(single);
    single[13] = 1;
    single[6] = 0x241;
    reject(single);
    single[6] = 0x240;
    single.erase(single.begin(),single.begin()+5);
    reject(single);
    auto image = stream;
    image[5] = 0xc00c7600;
    image[17] = 3;
    image.insert(image.begin()+15,{9,10,11,12});
    image.insert(image.begin()+24,context.begin(),context.end());
    auto image_queue = reducer.reduce_indexed({image,memory},base);
    check(image_queue.steps.size() == 3 && std::get<GridStep>(image_queue.steps[0]).y == 3 &&
          std::get<SyncStep>(image_queue.steps.back()).value == 0x103e0);
    image[22] = 2;
    reject(image);
    image[22] = 1;
    image[6] = 0x241;
    reject(image);
    mutate(6,0x241);
    mutate(17,2);
    mutate(18,2);
    mutate(19,0x61);
    mutate(21,0x410);
    mutate(26,1); // Not the global acquire.
    mutate(29,0x103e1);
    for (Word header : {0xc0036300u,0xc0036400u}) {
        auto words = stream;
        words.insert(words.begin()+20, context.begin(), context.end());
        words[20] = header;
        reject(words);
        words[24] = 0; // An empty SH/UC list cannot restore context either.
        reject(words);
    }
    auto empty_gap = stream;
    empty_gap.insert(empty_gap.begin()+22, empty.begin(), empty.end());
    reject(empty_gap);
    auto repeated_empty = stream;
    repeated_empty.insert(repeated_empty.begin()+20, empty.begin(), empty.end());
    repeated_empty.insert(repeated_empty.begin()+20, empty.begin(), empty.end());
    reject(repeated_empty);
    auto gap = stream;
    gap.insert(gap.begin()+22, context.begin(), context.end());
    reject(gap);
    // Disjoint CX restores can split across two tables before the
    // partial flush. Both updates remain visible after the acquire.
    auto split = stream;
    split.insert(split.begin()+20,context.begin(),context.end());
    split.insert(split.begin()+25,{0xc0039f00,table+8,0,0x80000000,1});
    CommandReducer restored;
    const auto result = restored.reduce_indexed({split,memory},base);
    check(result.steps.size() == 3 && std::get<SyncStep>(result.steps[1]).offset == 30 &&
          std::get<SyncStep>(result.steps[2]).offset == 32 &&
          std::get<SyncStep>(result.steps[2]).value == 0x103e0 &&
          register_value(restored.register_state(),0xa213) == 0x90 &&
          register_value(restored.register_state(),0xa318) == 0x55 &&
          !register_value(std::get<GridStep>(result.steps[0]).registers,0xa318));
    auto altered = split;
    altered[26] = table+16; // Different addresses still restore the same register.
    reject(altered);
    for (size_t count : {24,29}) {
        altered = split;
        altered[count] = 0;
        reject(altered);
    }
    altered = split;
    altered[25] = 0xc0036400; // A UC table cannot stand in for the second CX restore.
    reject(altered);
    altered = split;
    altered.insert(altered.begin()+30,context.begin(),context.end());
    reject(altered);
    auto duplicate = stream;
    duplicate.insert(duplicate.begin()+20, context.begin(), context.end());
    duplicate.insert(duplicate.begin()+20, context.begin(), context.end());
    reject(duplicate);
    auto fake = stream;
    fake.insert(fake.begin()+20,{0xc0027600,0x10}); // Flush words are register data.
    reject(fake);
    const Words acquire(stream.begin()+22,stream.end());
    auto repeated = stream;
    repeated.insert(repeated.end(),acquire.begin(),acquire.end());
    reject(repeated);
    Words prefix(stream.begin(),stream.begin()+22);
    (void)reducer.reduce_indexed({prefix,memory},base);
    reject(acquire);
    reject(Words(stream.begin()+20,stream.end()));
    auto ordinary = acquire;
    ordinary.back() = 0x183c0;
    reject(ordinary); // Only valid inside a complete scratch sequence.
    auto after_flush = stream;
    after_flush.back() = 0x183c0;
    reject(after_flush);
    ordinary.back() = 0x103c0;
    check(reducer.reduce_indexed({ordinary,{}},base).steps.size() == 1);
    prefix.insert(prefix.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,8,0,0,0});
    const std::array<Snapshot,2> chain{{memory.front(),
        {child,{reinterpret_cast<const uint8_t*>(acquire.data()),acquire.size()*sizeof(Word)}}}};
    try { (void)plan_indexed_segments({prefix,chain},base); }
    catch (const Error& e) {
        check(std::string_view(e.reason) == "unsupported_sync" && e.offset == 0);
        return;
    }
    throw std::runtime_error("buffer flush leaked across indexed segments");
}

void automatic_draws() {
    constexpr std::array<Word,8> automatic{
        0xc0002f00, 3, 0xc0017a00, 0x20000243, 0x400, 0xc0012d00, 7, 2};
    check(!decode_indexed_packet(automatic) && !decode_queue_draw_packet(automatic,SIZE_MAX));
    for (size_t n=0; n<automatic.size(); ++n)
        check(!decode_queue_draw_packet(std::span(automatic).first(n)));
    for (size_t i=0; i<automatic.size(); ++i) {
        auto invalid = automatic;
        if (i == 1 || i == 6) invalid[i] = 0;
        else invalid[i] ^= 2;
        check(!decode_queue_draw_packet(invalid));
    }

    constexpr Address commands = 0x100000;
    constexpr auto indexed = packet(0x200000,0x401,12,0,9);
    std::vector<Word> words(indexed.begin(),indexed.end());
    words.insert(words.end(),automatic.begin(),automatic.end());
    words.insert(words.end(),{0xc0031500,1,2,3,0x41});
    words.insert(words.end(),indexed.begin(),indexed.end());
    CommandReducer reducer;
    const auto queue = reducer.reduce_indexed({words,{}},commands);
    check(queue.steps.size() == 4);
    const auto& first = std::get<IndexedDrawStep>(queue.steps[0]);
    const auto& middle = std::get<IndexedDrawStep>(queue.steps[1]);
    const auto& grid = std::get<GridStep>(queue.steps[2]);
    const auto& last = std::get<IndexedDrawStep>(queue.steps[3]);
    const auto& p = middle.indices;
    check(p.automatic && p.count == 7 && p.instances == 3 && p.draw_offset == 20 &&
          p.next_offset == 23 && !p.base && !p.address && !p.bytes &&
          !p.capacity && !p.first && !p.width);
    check(!first.indices.automatic && !last.indices.automatic && last.indices.draw_offset == 38);
    check(register_value(first.registers,0xc243) == 0x401 &&
          register_value(middle.registers,0xc243) == 0x400 && grid.offset == p.next_offset &&
          register_value(grid.registers,0xc243) == 0x400 && register_value(last.registers,0xc243) == 0x401);

    const auto saved = reducer.register_state();
    auto reject = [&](Word instances, Word count, Word control, std::string_view reason) {
        auto bad = automatic;
        bad[1] = instances;
        bad[6] = count;
        bad[7] = control;
        std::vector<Word> pair(automatic.begin(),automatic.end());
        pair.insert(pair.end(),bad.begin(),bad.end());
        try { (void)reducer.reduce_indexed({pair,{}},commands); }
        catch (const Error& e) {
            check(reason == e.reason && e.offset == automatic.size() && reducer.register_state() == saved);
            return;
        }
        throw std::runtime_error("accepted invalid automatic draw");
    };
    reject(1,3,0,"unsupported_indexed_draw");
    reject(UINT32_MAX,UINT32_MAX,2,"index_limit");
    reject(2,generic_vertex_budget/2,2,"index_limit");
    auto other = automatic;
    other[4] = 0x401;
    const auto plan = plan_indexed_segments({other,{}},commands);
    check(plan.draws == 1 && register_value(plan.final_state,0xc243) == 0x401);
}

void indexed_queue() {
    constexpr Address commands = 0x100000;
    const auto small = packet(0x200000, 0x400, 9, 3, 6);
    const auto large = packet(0x300000, 0x401, 12, 6, 6);
    std::vector<Word> words{0xc0017600, 0xc, 11};
    words.insert(words.end(), small.begin(), small.end());
    words.insert(words.end(), {0xc0004600, 0x407, 0xc0017600, 0xc, 22,
                               0xc0031500, 7, 5, 1, 0x41, 0xc0017600, 0xc, 33});
    words.insert(words.end(), large.begin(), large.end());

    CommandReducer reducer;
    const auto queue = reducer.reduce_indexed({words, {}}, commands);
    check(queue.steps.size() == 4);
    const auto& first = std::get<IndexedDrawStep>(queue.steps[0]);
    const auto& sync = std::get<SyncStep>(queue.steps[1]);
    const auto& grid = std::get<GridStep>(queue.steps[2]);
    const auto& last = std::get<IndexedDrawStep>(queue.steps[3]);
    auto value = [](const auto& state) {
        return register_value(state, 0x2c0c);
    };
    check(first.indices.draw_offset == 13 && first.indices.width == 2 && value(first.registers) == 11);
    check(sync.kind == SyncStep::event && sync.offset == 18 && sync.value == 0x407);
    check(grid.offset == 23 && grid.x == 7 && grid.y == 5 && grid.z == 1 &&
          grid.control == 0x41 && value(grid.registers) == 22);
    check(last.indices.draw_offset == 41 && last.indices.width == 4 && value(last.registers) == 33);

    check(register_value(first.registers, 0xc243) == 0x400 &&
          register_value(last.registers, 0xc243) == 0x401);
    auto multi = small;
    multi[1] = 128;
    CommandReducer instanced;
    const auto expanded = instanced.reduce_indexed({multi, {}}, commands);
    const auto packet_info = std::get<IndexedDrawStep>(expanded.steps.front()).indices;
    check(packet_info.instances == 128 && packet_info.count == first.indices.count &&
          packet_info.bytes == first.indices.bytes);
    const auto saved = reducer.register_state();
    for (Word instances : {UINT32_MAX, Word(generic_vertex_budget / packet_info.count)}) {
        multi[1] = instances;
        std::vector<Word> pair(multi.begin(), multi.end());
        pair.insert(pair.end(), multi.begin(), multi.end());
        bool limited = false;
        try { (void)reducer.reduce_indexed({pair, {}}, commands); }
        catch (const Error& e) { limited = std::string_view(e.reason) == "index_limit"; }
        check(limited && reducer.register_state() == saved);
    }
    auto reject = [&](std::initializer_list<Word> tail) {
        std::vector<Word> bad{0xc0017600, 0xc, 99};
        bad.insert(bad.end(), small.begin(), small.end());
        bad.insert(bad.end(), tail);
        bool failed = false;
        try { (void)reducer.reduce_indexed({bad, {}}, commands); }
        catch (const Error&) { failed = true; }
        check(failed && reducer.register_state() == saved && value(saved) == 33);
    };
    reject({0xc0031500, 7, 0, 1, 0x41});
    reject({0xc0031500, 7, 5, 1});
    reject({0xc0002f00, 1, 0xc0012600, 0x400000, 0});
    reject({0xc004105c, 1, 0, 1, 0, 0});
    reject({0xc0064900, 0x528, 0x42000000, 0x500000, 0, 1, 0, 0, 0xc0004600, 0x407});

    const std::array<Word,5> indirect{0xc0036300, Word(commands), Word(commands >> 32), 0x80000000, 1};
    const std::array<uint8_t,8> pair{12,0,0,0, 42,0,0,0};
    const std::array<Snapshot,1> snapshots{{{commands, pair}}};
    auto reject_address = [&](Address at, std::string_view expected) {
        try { (void)reducer.reduce_indexed({indirect, snapshots}, at); }
        catch (const Error& e) {
            check(expected == e.reason && reducer.register_state() == saved);
            return;
        }
        throw std::runtime_error("accepted invalid command range");
    };
    reject_address(0, "invalid_command_range");
    reject_address(commands, "sync_table_alias");
    (void)reducer.reduce_indexed({indirect, snapshots}, commands + 64);
    check(value(reducer.register_state()) == 42 && value(last.registers) == 33);

    const auto next = reducer.reduce_indexed({large, {}}, commands);
    check(value(std::get<IndexedDrawStep>(next.steps.at(0)).registers) == 42 &&
          value(first.registers) == 11 && value(grid.registers) == 22);
}
}

int main() {
    indexed_visibility();
    indexed_occlusion();
    indexed_ranges();
    selected_indices();
    graphics_user_banks();
    indexed_buffer_acquire();
    automatic_draws();
    indexed_queue();
    indexed_segments();
    chained_display_guards();
    repeated_display_wait();
    indexed_context_policy();
    indexed_uma_tail();
    constexpr Address limit = Address{1} << 48;
    std::array<Word,33> stream{};
    const auto small = packet(0x1234fffffffe, 0x400, 9, 3, 6);
    const auto large = packet(0x2234fffffffc, 0x401, 8, 2, 4);
    std::copy(small.begin(), small.end(), stream.begin()+2);
    std::copy(large.begin(), large.end(), stream.begin()+17);
    const auto a = decode_indexed_packet(stream, 2);
    check(a && a->draw_offset == 12 && a->next_offset == 17 && a->base == 0x1234fffffffe &&
          a->address == 0x123500000004 && a->width == 2 && a->bytes == 12 &&
          a->capacity == 9 && a->first == 3 && a->count == 6);
    const auto b = decode_indexed_packet(stream, a->next_offset);
    check(b && b->draw_offset == 27 && b->next_offset == 32 && b->base == 0x2234fffffffc &&
          b->address == 0x223500000004 && b->width == 4 && b->bytes == 16 &&
          b->capacity == 8 && b->first == 2 && b->count == 4);
    check(!decode_indexed_packet(stream, b->next_offset) && !decode_indexed_packet(stream, SIZE_MAX));
    for (std::size_t n = 0; n < small.size(); ++n)
        check(!decode_indexed_packet(std::span(stream).first(2+n), 2));

    for (auto i : {0,1,2,5,7,8,10,11,14}) {
        auto bad = small;
        bad[i] ^= 1;
        check(!decode_indexed_packet(bad));
    }
    for (Word type : {0u, 1u, 0x402u, 0x404u, 0x1401u})
        check(!decode_indexed_packet(packet(4096, type, 8, 2, 6)));
    for (Word width : {2u, 4u}) {
        const Word type = width == 2 ? 0x400 : 0x401;
        check(!decode_indexed_packet(packet(0, type, 8, 0, 1)));
        check(!decode_indexed_packet(packet(4096 + width/2, type, 8, 0, 1)));
        check(!decode_indexed_packet(packet(limit, type, 1, 0, 1)));
        check(!decode_indexed_packet(packet(UINT64_MAX - width + 1, type, 1, 0, 1)));
        // The selected element fits but the declared allocation does not.
        check(!decode_indexed_packet(packet(limit - width, type, 2, 0, 1)));
        check(!decode_indexed_packet(packet(4096, type, 8, 0, 0)));
        check(!decode_indexed_packet(packet(4096, type, 0, 0, 1)));
        check(!decode_indexed_packet(packet(4096, type, 8, 3, 6)));
        check(!decode_indexed_packet(packet(4096, type, 8, UINT32_MAX, 2)));
        check(!decode_indexed_packet(packet(4096, type, UINT32_MAX, 1, UINT32_MAX)));
        const auto bytes = uint64_t(UINT32_MAX) * width;
        const auto full = decode_indexed_packet(packet(limit - bytes, type, UINT32_MAX, 0, UINT32_MAX));
        check(full && full->bytes == bytes && full->address + full->bytes == limit);
        const auto last = decode_indexed_packet(packet(limit - bytes, type, UINT32_MAX, UINT32_MAX-1, 1));
        check(last && last->address == limit - width && last->bytes == width);
    }
}
