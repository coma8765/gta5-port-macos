#include "runtime/agc_draw_inputs.hpp"
#include "runtime/agc_tables.hpp"
#include "gpu/raster.hpp"
#include "gpu/metal/observed_batch.hpp"
#include "runtime/bounded.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/session.hpp"
#include "runtime/agc_stream_topology.hpp"
#include "runtime/agc_surface_append.hpp"
#include "../gpu/color_submission.hpp"
#include "../gpu/filter_submission.hpp"
#include "../gpu/ordered_fixture.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5;
using namespace gpu;
using services::DirectMemory;
constexpr Address base = DirectMemory::base, page = 16384, scratch = 0x80000;
constexpr Address dcb = base + 3*page, capacity = 4*1024*1024, top = dcb + capacity;
constexpr Address sh = top - 8192, cx = top - 4096;
constexpr Address parameters = base + page - 8, constants = base + 0x1000;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

// Relocate active scalar loads, including inherited bindings after each
// restart. Rebuild the synchronization labels at the mapped DCB base.
SubmissionCapture fixture(bool filter, Address pair = parameters, bool color = false) {
    auto c = observed_fixture();
    if (color) set_color_submission(c);
    if (filter) set_filter_submission(c,FilterAxis::horizontal);
    c.origin = Origin::live;
    c.queue_id = 4;
    c.sequence = 17;
    auto& commands = c.commands;
    commands.address = dcb;
    const auto source = commands.words;
    commands.words.resize(8 + 4*28); // leading state and four fills
    auto cursor = source.begin()+commands.words.size();
    for (unsigned i = 0; i < 3; ++i) {
        ordered_fixture::barrier(commands);
        const auto start = std::find(cursor,source.end(),0xc0036300u);
        check(source.end()-start >= 18,"short draw fixture");
        cursor = start+18;
        const auto offset = commands.words.size();
        commands.words.insert(commands.words.end(),start,cursor);
        if (!i) {
            commands.words[offset+1] = sh;
            commands.words[offset+6] = cx;
        }
    }
    for (auto& r : c.resources) {
        if (r.address == 0x12000) r.address = base;
        if (r.address == 0x13000) r.address = base+8;
        if (r.address == 0x14000) r.address = base+16;
        if (r.address == 0x154e0 || r.address == 0x15570 || r.address == 0x15584) r.address += constants-0x15000;
        if (r.address == 0x16000) r.address = pair;
        if (r.address == 0x31000) r.address = cx;
        if (r.address != 0x30000 && r.address != 0x33000 && r.address != 0x36000) continue;
        if (r.address == 0x30000) r.address = sh;
        for (size_t pos = 0; pos+8 <= r.bytes.size(); pos += 8) {
            Word reg, value;
            std::memcpy(&reg,r.bytes.data()+pos,4);
            switch (reg) {
            case 0x96: value = base; break;
            case 0x8c: value = base+8; break;
            case 0x90: value = base+16; break;
            case 0x18: value = constants; break;
            case 0x1c: value = Word(pair); break;
            default: continue;
            }
            std::memcpy(r.bytes.data()+pos+4,&value,4);
        }
    }
    std::erase_if(c.resources,[&](const Resource& r) {
        return filter && (r.address == pair || r.address == constants+0x570);
    });
    return c;
}

struct Paused {
    std::unique_ptr<cpu::Engine> engine = cpu::unicorn();
    DirectMemory direct;
    Paused() {
        engine->map(scratch,page,6);
        for (Address physical : {Address{0},page,2*page,3*page,top-base,top-base+page}) {
            const auto size = physical == 3*page ? capacity : page;
            auto& memory = engine->memory();
            direct.allocate(memory,size,page,12,scratch);
            check(!direct.gpu_contains(base+physical,4) && !direct.gpu_contains(8,4),
                  "unmapped allocation authorized");
            engine->write(scratch+8,std::array<uint8_t,8>{});
            const bool cpu_only = physical == 2*page;
            direct.map_named(memory,scratch+8,size,cpu_only ? 2 : 0x32,0,physical,page,scratch+16,
                [&](Address address, auto data) { engine->map(address,data.size(),6); },cpu_only);
        }
        engine->protect_data(dcb,capacity,6);
        engine->protect_data(top+page,page,6);
        check(direct.mapped(base,page) && !direct.mapped(base+4,8) && !direct.mapped(base,2*page),
              "whole mapping check changed");
        check(direct.gpu_contains(base,page) && direct.gpu_contains(parameters,8) &&
              direct.gpu_contains(base+page,4), "valid subrange rejected");
        check(!direct.gpu_contains(base,0) && !direct.gpu_contains(base-1,2) &&
              !direct.gpu_contains(base+page-4,8) && !direct.gpu_contains(base,2*page) &&
              !direct.gpu_contains(UINT64_MAX-3,8) && !direct.gpu_contains(base,UINT64_MAX),
              "invalid subrange authorized");
        check(direct.cpu_contains(base+2*page,4) && !direct.gpu_contains(base+2*page,4),
              "CPU-only mapping authorized");
    }

    SubmissionCapture strip(const SubmissionCapture& original) {
        auto c = original;
        std::erase_if(c.resources,[&](const auto& r) {
            if (r.address < base || r.address >= base+page) return false;
            engine->write(r.address,r.bytes);
            return true;
        });
        return c;
    }

    void reject(const SubmissionCapture& c, std::string_view reason, Address address = 0) {
        const auto saved = c;
        try {
            (void)runtime::capture_agc_draw_inputs(*engine,direct,c,top);
        } catch (const Error& e) {
            if (e.reason != reason || (address && address != e.address)) throw;
            check(c == saved,"failed staging modified input");
            return;
        }
        throw std::runtime_error("invalid scalar capture accepted");
    }
};
}

// The generated service trap supplies a graphics boundary but has no
// session-owned DCB. Opting in must never resume it or change the rejection.
static void boundary(Origin origin, bool opt_in, bool match) {
    constexpr Address trap = 0x10000, ret = trap+16, stack = 0x20000, commands = 0x30000;
    auto engine = cpu::unicorn();
    engine->map(trap,4096,5);
    engine->map(stack,4096,6);
    engine->map(commands,16384,6);
    engine->write(trap,std::array<uint8_t,1>{0xcc});
    engine->write(stack,std::bit_cast<std::array<uint8_t,8>>(ret));
    engine->write(commands,std::bit_cast<std::array<uint8_t,8>>(std::array<Word,2>{0xc000ff00,1}));
    loader::Binding binding{};
    binding.deferred = true;
    runtime::PreparedStartup startup{};
    startup.origin = origin;
    startup.entry = {.rip = trap, .rsp = stack};
    startup.targets.emplace(trap,&binding);
    startup.graphics = runtime::GraphicsSite{trap,match ? ret : ret+1,&binding,[](const auto&){
        return runtime::SubmissionRanges{23,{commands,8},{},{},{{stack,8}}};
    }};
    runtime::Result result;
    // A reused report must never retain a save-only copy from an older run.
    result.draw_inputs.emplace().enriched = fixture(false);
    runtime::Limits limits;
    if (opt_in) limits.record_draw_inputs = true;
    unsigned calls{};
    bool observed{};
    limits.observe_submission = [&](const SubmissionCapture& c, auto addresses) {
        ++calls;
        observed = result.submission && &c == &*result.submission &&
                   c.queue_id == 23 && c.sequence == 1 && !result.graphics_error &&
                   c.resources.size() == 1 && c.resources.front().address == stack &&
                   addresses == std::array<uint64_t,2>{};
        if (opt_in) throw std::runtime_error("observer offline");
    };
    runtime::run_prepared(*engine,startup,result,limits,
                          std::chrono::steady_clock::now()+std::chrono::seconds(5));
    check(calls == unsigned(match) && observed == match,"wrong observer delivery");
    check(result.exit.state.rip == trap+1 && result.exit.reason == cpu::Reason::service,
          "capture resumed service");
    check(bool(result.draw_inputs) == (opt_in && match && origin == Origin::live),
          "wrong draw capture eligibility");
    if (!match) {
        check(!result.submission && !result.graphics_error,"mismatched submit site captured");
        return;
    }
    check(result.submission && result.submission->resources.size() == 1 &&
          result.graphics_error && result.reason == "unsupported_operation" &&
          std::string_view(result.graphics_error->reason) == result.reason,
          "diagnostic changed submit outcome");
    check(&result.submission_for_file() == &result.submission,"unverified DCB replaced original");
    if (result.draw_inputs)
        check(std::string_view(result.draw_inputs->reason) == "unverified_dcb","missing fallback reason");
}

// Replay validation owns target resolution after the captured CX append.
static void surface_append_consumption() {
    using namespace runtime;
    namespace reg = runtime::indirect;
    auto original = observed_fixture();
    constexpr Address old_table = 0x37000, descriptor = 0x90000;
    constexpr Address input = descriptor + 512, layout = descriptor + 1024;
    const Address bottom = original.commands.address, tail = bottom + capacity - page;
    auto& commands = original.commands.words;
    const auto entry = std::ranges::find(commands, Word(old_table));
    check(entry != commands.end() && entry != commands.begin() && entry[-1] == reg::cx,
          "missing final CX packet");
    const auto offset = size_t(entry - commands.begin() - 1);
    const auto table = std::ranges::find(original.resources, old_table, &Resource::address);
    check(table != original.resources.end(), "missing final CX table");
    std::array<Word, 2 * SurfaceAppend::pairs> color{};
    std::memcpy(color.data(), table->bytes.data(), sizeof(color));
    check(color[0] == 0x318 && color[4] == 0x3b0, "unexpected generated target registers");
    const auto count = commands[offset + 4];
    const auto extent = (count + SurfaceAppend::pairs) * 8;
    const auto packet = bottom + offset * sizeof(Word);
    const auto end = bottom + commands.size() * sizeof(Word);
    commands[offset + 1] = Word(tail);
    commands[offset + 2] = Word(tail >> 32);
    const auto prefix = table->bytes;
    original.resources.erase(table);

    auto engine = cpu::unicorn();
    engine->map(bottom, capacity, 6);
    engine->protect_data(bottom, capacity, 6);
    engine->map(descriptor, page, 6);
    auto put = [&](Address address, const auto& data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    put(descriptor, std::array{bottom, bottom + capacity, end, tail});
    put(layout, color);
    const auto sp = input - 72;
    PlatformCall copy{Service::cx_copy, 1, 0x410000, sp, 16, input, 0x411000};
    copy.callers = PlatformCall::Callers{sp + 56, sp + 216, copy.length, 0x412000};
    auto add = copy;
    add.service = Service::cx_add;
    add.return_pc += 16;
    const cpu::Registers args{.rsp = sp, .rdi = tail + count * 8, .rsi = input,
                              .rdx = sizeof(color), .rbp = copy.callers->rbp};
    const cpu::Registers publish{.rsp = sp, .rdi = packet, .rsi = 16, .rbp = add.callers->rbp};
    const CommandAllocation allocation{descriptor, bottom, 1, end, tail};
    const SubmissionRanges ranges{original.queue_id, {bottom, commands.size() * sizeof(Word)},
                                   {}, {}, {{tail, extent}}};
    auto snapshot = [&] {
        return snapshot_submission(engine->memory(), Origin::generated, original.submit_pc,
                                   original.sequence, ranges);
    };
    auto seed = [&](const auto& values) {
        engine->write(bottom, {reinterpret_cast<const uint8_t*>(commands.data()), commands.size() * sizeof(Word)});
        engine->write(tail, prefix);
        put(args.rdi, std::array<Word, color.size()>{});
        put(input, values);
    };
    auto compare = [&](const auto& values) {
        seed(values);
        RegisterList reference{packet, tail, count, 0, count + 16};
        PublishedList old{reg::cx};
        check(old.extend(*engine, reference) &&
              valid_viewport<16>(*engine, layout, input, args.rdi, false), "reference rejected copy");
        const auto copy_return = services::guest_memcpy(engine->memory(), args.rdi, args.rsi, args.rdx);
        reference.pending = 16;
        check(old.copied(*engine, reference) &&
              valid_viewport<16>(*engine, layout, input, args.rdi, true), "reference rejected suffix");
        const auto copied = snapshot();
        const auto add_return = agc_cx_add(*engine, publish);
        reference.count += reference.pending;
        reference.pending = 0;
        check(old.extend(*engine, reference), "reference rejected add");
        const auto published = snapshot();

        seed(values);
        SurfaceAppend typed;
        RegisterList active{packet, tail, count, 0, count + 16};
        PublishedList saved{reg::cx};
        check(saved.extend(*engine, active), "typed prefix missing");
        const auto before = snapshot();
        auto reject = [&](CommandAllocation owner) {
            try {
                typed.apply(*engine, owner, copy, args, layout, active, saved);
            } catch (const std::runtime_error&) {
                check(snapshot() == before && active.count == count && !active.pending &&
                      !saved.list.pending && saved.retained(*engine), "failed copy changed capture or list");
                return;
            }
            throw std::runtime_error("invalid typed copy accepted");
        };
        reject({descriptor, bottom, 1, end + 4, tail});
        ++saved.list.capacity;
        reject(allocation);
        --saved.list.capacity;
        engine->protect_data(tail, page, 4);
        reject(allocation);
        engine->protect_data(tail, page, 6);
        check(typed.apply(*engine, allocation, copy, args, layout, active, saved) == copy_return &&
              snapshot() == copied && active.count == count && active.pending == 16, "copy differs from reference");
        check(typed.apply(*engine, allocation, add, publish, layout, active, saved) == add_return &&
              active.count == reference.count && !active.pending && saved.bytes == old.bytes &&
              snapshot() == published, "publication differs from reference");
        return published;
    };

    auto complete = [&](const SubmissionCapture& raw) {
        auto copy = raw;
        copy.resources.insert(copy.resources.end(), original.resources.begin(), original.resources.end());
        return copy;
    };
    check(ObservedBatch(complete(compare(color))).draw_count() == 3, "valid target failed decode");
    auto reject_target = [&](auto values, std::string_view reason) {
        const auto raw = compare(values);
        const auto saved = encode_submission(raw);
        const auto enriched = complete(raw);
        try {
            (void)ObservedBatch(enriched);
        } catch (const Error& e) {
            if (e.reason != reason || e.draw_index != 2) throw;
            check(raw == decode_submission(saved) && snapshot() == raw,
                  "target rejection lost the raw command and CX capture");
            return;
        }
        throw std::runtime_error("unresolved target reached render preparation");
    };
    auto missing = color;
    missing[1] = 0x2005000; // No earlier writer for this target.
    reject_target(missing, "missing_tiled_clear");
    auto stale = color;
    stale[1] = 0x2001000; // Earlier target has a different established view.
    stale[5] = (315 << 14) | 179;
    reject_target(stale, "incompatible_surface_view");
}

// A submit can immediately follow the final checked draw. Build the CX
// relocation chain so the restored control really captures indirect tables.
static void published_register_boundary(Paused& paused) {
    namespace indirect = runtime::indirect;
    auto& engine = *paused.engine;
    auto put = [&](Address at, const auto& value) {
        engine.write(at,std::bit_cast<std::array<uint8_t,sizeof(value)>>(value));
    };
    Address cursor = dcb;
    auto list = [&](Word header, Address table, Word count) {
        runtime::RegisterList result{cursor,table,count};
        put(cursor,indirect::Packet{header,Word(table),Word(table >> 32),0x80000000u,count});
        cursor += sizeof(indirect::Packet);
        return result;
    };
    list(indirect::cx,cx,506);
    list(indirect::cx,top-0x4600,458);
    list(indirect::cx,top-0x4600+458*8,27);
    list(indirect::cx,top-0x5800,478);
    list(indirect::cx,top-0x5800+478*8,27);
    const auto context = list(indirect::cx,top-0x8400,35);
    const auto shader = list(indirect::sh,sh,6);
    constexpr Address entry = top-0x2d78, tail = top-0x8600;
    list(indirect::uc,top-0x3000,78);
    const auto config = list(indirect::uc,entry-24,4);
    runtime::PublishedDraws draws{};
    auto& draw = draws.fixed;
    draw = runtime::StaticDrawSync{cursor,entry,tail};
    put(cursor,std::array<Word,3>{0xc0012d00,6,2});
    cursor += 12;
    put(scratch,std::array<Address,4>{dcb,top,cursor,tail});
    put(entry,uint64_t{0x24a});
    draw.views.fill(0x31);
    put(tail,draw.views);
    put(tail+512+4096,draw.views);
    put(context.table,std::array<Word,2>{0x240,7});
    check(draw.pin(engine,dcb,context,shader,config),"could not pin generated draw");
    draw.finish_flush(cursor,context,shader,config);
    auto active = list(indirect::cx,context.table+35*8,71);
    active.capacity = 512-35;
    put(scratch+16,cursor);
    check(draws.context.extend(engine,active),"surface prefix not published");
    const auto last = active.table+active.count*8;
    put(last,std::array<Word,2>{0x241,9});
    active.pending = 1;
    check(draws.context.copied(engine,active),"last pair not copied");
    active.pending = 0;
    put(active.packet+16,Word(++active.count));
    check(draws.context.extend(engine,active),"last pair not published");

    runtime::AgcVertices vertices{};
    services::Shader shaders{};
    runtime::PausedRegisterCapture gate{engine,scratch,dcb,draws,vertices,shaders,paused.direct};
    const runtime::SubmissionRanges ranges{23,{dcb,cursor-dcb},{},{},{}};
    const auto original = runtime::snapshot_submission(engine.memory(),Origin::live,0x10000,1,ranges);
    for (unsigned edit : {1u,2u,0u}) {
        const bool changed = edit != 0;
        put(context.table+4,Word(edit == 1 ? 8 : 7));
        put(last+4,Word(edit == 2 ? 10 : 9));
        runtime::Result result;
        result.submission = runtime::snapshot_submission(engine.memory(),Origin::live,0x10000,1,ranges);
        check(result.submission == original,"register edit changed command snapshot");
        auto& record = result.draw_inputs.emplace();
        gate.append(*result.submission,&record);
        if (changed) {
            check(result.submission == original && !record.enriched && record.reason &&
                  std::string_view(record.reason) == "unverified_dcb","stale register reached capture");
        } else {
            const auto& resources = result.submission->resources;
            const auto it = std::ranges::find(resources,context.table,&Resource::address);
            const auto appended = std::ranges::find(resources,active.table,&Resource::address);
            check(resources.size() == 10 && it != resources.end() && appended != resources.end() &&
                  std::ranges::equal(appended->bytes,draws.context.data()) &&
                  std::ranges::equal(it->bytes,draw.context.bytes) && !record.enriched && record.reason &&
                  std::string_view(record.reason) == "missing_registered_resources",
                  "restored register tables missing");
        }
        const auto expected = *result.submission;
        runtime::Limits limits;
        unsigned calls{};
        bool observed{};
        limits.observe_submission = [&](const SubmissionCapture& c, auto) {
            ++calls;
            observed = &c == &*result.submission && c == expected;
        };
        result.notify_submission(limits,{});
        check(calls == 1 && observed && &result.submission_for_file() == &result.submission,
              "incorrect published draw observer delivery");
    }

    // Keep every published byte resident while shortening both the submitted
    // snapshot and its matching descriptor. Only the command extent changes.
    constexpr Address stream_tail = top-0x8b00;
    enum class Edit { none, snapshot, live };
    auto probe = [&](Address end, bool accepted, const char* why, Address descriptor = scratch,
                     Edit edit = Edit::none) {
        put(descriptor,std::array<Address,4>{dcb,top,end,stream_tail});
        const runtime::SubmissionRanges submitted{23,{dcb,end-dcb},{},{},{}};
        auto raw = runtime::snapshot_submission(engine.memory(),Origin::live,0x10000,1,submitted);
        if (edit == Edit::snapshot) raw.commands.words.back() ^= 1;
        if (edit == Edit::live) put(end-4,Word(raw.commands.words.back() ^ 1));
        auto capture = raw;
        runtime::DrawInputRecording recording;
        runtime::PausedRegisterCapture{engine,descriptor,dcb,draws,vertices,shaders,paused.direct}
            .append(capture,&recording);
        if (accepted) {
            check(capture.resources.size() == 10 && recording.reason &&
                  std::string_view(recording.reason) == "missing_registered_resources",why);
        } else {
            check(capture == raw && !recording.enriched && recording.reason &&
                  std::string_view(recording.reason) == "unverified_dcb",why);
        }
    };
    auto append = [&](runtime::StreamDispatch& dispatch, const auto& words) {
        const auto at = cursor;
        put(at,words);
        cursor += sizeof(words);
        put(scratch,std::array<Address,4>{dcb,top,cursor,stream_tail});
        check(dispatch.pin(engine,scratch,dcb,at,stream_tail,17),"compute fixture pin failed");
    };
    for (unsigned i = 0; i < 3; ++i) {
        const auto begin = cursor;
        auto& dispatch = i ? draws.cycle_compute.emplace() : draws.compute;
        append(dispatch,std::array<Word,10>{0xc0087600,0x240,Word(base),Word(base >> 32) | (16u << 16),17});
        probe(cursor,false,"partial compute upload enriched");
        append(dispatch,std::array<Word,22>{
            0xc0027600,0x20c,11,12,0xc0017600,0x212,13,0xc0017600,0x212,14,
            0xc0027600,0x216,15,16,0xc0017600,0x21b,17,0xc0037600,0x220,18,19,20});
        probe(cursor,false,"partial compute list enriched");
        const auto packet = cursor;
        append(dispatch,runtime::DispatchRestart::Packet{0xc0031500,17,1,1,0x61});
        if (i) {
            probe(cursor,false,"unpublished compute cycle enriched");
            check(draws.finish_cycle(engine,dcb),"compute cycle did not publish");
        }
        check(draws.ready(engine,dcb),"generated compute bytes not retained");
        probe(cursor,true,"exact dispatch end lost register resources");
        probe(packet,false,"omitted dispatch enriched");
        probe(cursor-4,false,"partial dispatch enriched");
        probe(begin,false,"omitted compute group enriched");
        probe(cursor,false,"foreign DCB descriptor enriched",scratch+128);
    }
    // Check cycle ownership independently of the initial dispatch.
    draws.compute = {};
    probe(cursor,false,"foreign cycle descriptor enriched",scratch+128);
    probe(cursor,true,"restored cycle range lost resources");

    const auto start = cursor;
    std::array<Word,26> pixel{0xc0187600,12,42};
    pixel.back() = 17;
    put(start,pixel);
    cursor += sizeof(pixel);
    put(scratch+16,cursor);
    {
        runtime::StreamTopology phase{nullptr,scratch,dcb,{cursor,stream_tail},{},{},{}};
        phase.phase = runtime::StreamTopology::Phase::config_copy;
        phase.pixel.emplace();
        check(phase.pin_pixel(engine),"could not pin generated pixel packet");
        phase.config_returned(draws);
        phase.config_returned(draws);
        check(draws.pixels.size() == 1,"pixel publication was not unique");
    }
    probe(cursor,true,"exact pixel end lost register resources");
    probe(start,false,"omitted pixel packet enriched");
    probe(cursor-4,false,"partial pixel packet enriched");
    probe(cursor,false,"changed submitted pixel word enriched",scratch,Edit::snapshot);
    probe(cursor,false,"changed resident pixel word enriched",scratch,Edit::live);
    probe(cursor,false,"changed pixel packet enriched");
    put(start,pixel);
    for (unsigned index : {0u,1u,2u}) {
        put(start+index*4,Word(pixel[index] ^ 1));
        probe(cursor,false,"changed pixel header or payload enriched");
        put(start,pixel);
    }
    // Isolate pixel ownership from the dispatch's foreign-buffer guard.
    draws.completed_cycles.clear();
    probe(cursor,false,"foreign pixel descriptor enriched",scratch+128);
    probe(cursor,true,"restored pixel packet lost resources");
    draws = {};
    probe(start,true,"queue reset retained stale pixel evidence");
}

static void save_only(Paused& paused, const SubmissionCapture& input, std::string_view failure,
                      bool registered = true, Address end = top) {
    runtime::Result result;
    result.submission = input;
    result.graphics_error = Error{"unsupported_operation",5};
    result.reason = "unsupported_operation";
    auto& record = result.draw_inputs.emplace();
    record.stage(*paused.engine,paused.direct,*result.submission,end,registered);
    check(result.submission == input && result.reason == "unsupported_operation" &&
          result.graphics_error && result.graphics_error->offset == 5,
          "recording changed runtime state");
    const auto& file = result.submission_for_file();
    if (failure.empty()) {
        check(!record.reason && file && file->resources.size() == input.resources.size()+5,
              "missing save-only copy");
        for (const auto& range : draw_requirements(decode_submission(encode_submission(*file))).ranges)
            check(range.captured,"incomplete staged capture");
    } else {
        check(&file == &result.submission && record.reason && record.reason == failure,
              "failure leaked partial file capture");
        check(encode_submission(*file) == encode_submission(input),"fallback bytes changed");
    }
}

// Rebuild the first generated draw from the paused DCB and its three
// indirect tables. Supply the fixture's program and vertex snapshots separately.
static void texture_state(Paused& paused, std::optional<Word> window, bool valid_dimensions) {
    auto& engine = *paused.engine;
    auto c = paused.strip(fixture(false));
    auto& words = c.commands.words;
    const auto first = std::ranges::find(words,0xc0012d00u);
    check(words.end()-first >= 3 && first-words.begin() >= 15 && first[-5] == 0xc0036400,
          "unexpected first draw layout");
    constexpr Address uc = top-3*4096;
    first[-4] = uc;
    words.erase(first+3,words.end());
    for (auto address : {sh,cx,Address{0x32000}}) {
        auto it = std::ranges::find(c.resources,address,&Resource::address);
        check(it != c.resources.end(),"missing register fixture");
        if (address == cx) {
            bool found = false;
            for (size_t i = 0; i+8 <= it->bytes.size(); i += 8) {
                Word reg;
                std::memcpy(&reg,it->bytes.data()+i,4);
                if (reg != 0x80) continue;
                // Keep packet lengths fixed while omitting the window write.
                const std::array<Word,2> pair{window ? 0x80u : 0x81u,window.value_or(0)};
                std::memcpy(it->bytes.data()+i,pair.data(),8);
                found = true;
            }
            check(found,"missing window fixture");
        }
        engine.write(address == 0x32000 ? uc : address,it->bytes);
        c.resources.erase(it);
    }
    const auto size = words.size()*sizeof(Word);
    engine.write(dcb,{reinterpret_cast<const uint8_t*>(words.data()),size});
    const std::array<int32_t,2> dims = valid_dimensions ? std::array{257,113} : std::array{0,0};
    engine.write(base+16,std::bit_cast<std::array<uint8_t,8>>(dims));
    runtime::Result result;
    result.submission = runtime::snapshot_submission(engine.memory(),c.origin,c.submit_pc,c.sequence,
        {c.queue_id,{dcb,size},{},{},{}});
    auto& original = *result.submission;
    check(runtime::capture_agc_tables(engine,original,uc,top),"table capture failed");
    original.resources.insert(original.resources.end(),c.resources.begin(),c.resources.end());
    auto& recording = result.draw_inputs.emplace();
    recording.stage(engine,paused.direct,original,top,true);
    check(recording.enriched && !recording.reason,"texture input capture failed");
    engine.write(base+16,std::array<uint8_t,8>{});
    const auto saved = decode_submission(encode_submission(*result.submission_for_file()));
    const auto plan = draw_requirements(saved);
    check(plan.draws.size() == 1 && plan.draws[0].missing_window_offset == !window,
          "window presence changed");
    std::vector<Snapshot> memory;
    for (const auto& r : saved.resources) memory.push_back({r.address,r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({saved.commands.words,memory},dcb);
    const auto& draw = std::get<CommandEvent>(frame.events.back());
    check(draw.get(0xa080) == window,"window value changed");
    const auto raw = PrimitiveViews(draw,memory).dimensions_buffer().load<2>(0,memory);
    check(std::bit_cast<std::array<int32_t,2>>(raw) == dims,"dimension bytes changed");
    auto expect = [](auto read, std::string_view reason) {
        try { read(); }
        catch (const Error& e) { if (reason == e.reason) return; throw; }
        check(reason.empty(),"missing texture state diagnostic");
    };
    expect([&] { check(PrimitiveViews(draw,memory).dimensions() == dims,"wrong texture dimensions"); },
           valid_dimensions ? "" : "invalid_primitive_dimensions");
    expect([&] { resolve_raster(draw,320,180); },
           !window ? "unknown_window_offset" : *window ? "unsupported_window_offset" : "");
}

// The phase and color addresses share a V#. Move it so the 16-byte
// load crosses a boundary while the phase remains readable separately.
static void move_constants(SubmissionCapture& c, Address rgba) {
    auto it = std::ranges::find(c.resources,sh,&Resource::address);
    check(it != c.resources.end(),"missing SH table");
    for (size_t pos = 0; pos+8 <= it->bytes.size(); pos += 8) {
        Word reg;
        std::memcpy(&reg,it->bytes.data()+pos,4);
        if (reg != 0x18) continue;
        Word start = Word(rgba-ColorProgram::color_offset);
        std::memcpy(it->bytes.data()+pos+4,&start,4);
        return;
    }
    throw std::runtime_error("missing phase descriptor");
}

static void color_inputs(Paused& paused) {
    const auto original = fixture(false,parameters,true);
    auto missing = paused.strip(original);
    const auto saved = missing;
    constexpr auto active = constants + ColorProgram::color_offset;
    const auto rgba = std::ranges::find(original.resources,active,&Resource::address);
    check(rgba != original.resources.end() && rgba->bytes.size() == 16,"bad RGBA fixture");
    auto& engine = *paused.engine;

    // Five other active intervals must remain unchanged. No bytes between
    // the independent RGBA and phase snapshots may enter the saved PS5S.
    runtime::Result result;
    result.submission = missing;
    auto& record = result.draw_inputs.emplace();
    record.stage(engine,paused.direct,*result.submission,top,true);
    check(record.enriched && !record.reason && result.submission == saved,"color capture failed");
    // Exercise the same observer delivery as the service boundary while
    // a successful enriched copy is present. The two resource sets differ.
    runtime::Limits limits;
    limits.record_draw_inputs = true;
    constexpr std::array<uint64_t,2> targets{0x200000000,0x200100000};
    unsigned calls{};
    bool observed{};
    limits.observe_submission = [&](const SubmissionCapture& c, auto addresses) {
        ++calls;
        observed = &c == &*result.submission && c == saved && c.queue_id == 4 &&
                   c.sequence == 17 && addresses == targets;
        throw std::runtime_error("offline observer");
    };
    result.notify_submission(limits,targets);
    check(calls == 1 && observed && !result.graphics_error && result.reason.empty() &&
          &result.submission_for_file() == &record.enriched,"observer altered file capture");
    const auto output = decode_submission(encode_submission(*result.submission_for_file()));
    check(output.resources.size() == saved.resources.size()+6 &&
          output.resources.size() == original.resources.size(),"wrong active range count");
    for (const auto& r : original.resources)
        check(std::ranges::find(output.resources,r) != output.resources.end(),"incorrect color data");

    auto partial = missing;
    partial.resources.push_back({active,{rgba->bytes.begin(),rgba->bytes.end()-1}});
    save_only(paused,partial,"overlapping_submission_buffers");
    auto overlap = missing;
    move_constants(overlap,parameters-12);
    save_only(paused,overlap,"overlapping_draw_inputs");

    auto moved = missing;
    const auto edge = top+page-16;
    move_constants(moved,edge);
    paused.reject(moved,"draw_input_not_visible",edge);
    save_only(paused,moved,"draw_input_not_visible");
    auto supplied = moved;
    supplied.resources.push_back({edge,rgba->bytes});
    paused.reject(supplied,"draw_input_not_visible",edge);
    auto inactive = paused.strip(fixture(false));
    move_constants(inactive,edge);
    save_only(paused,inactive,{}); // Same inaccessible bytes, no active RGBA instruction.
    engine.protect_data(top,page,6);
    engine.write(edge,rgba->bytes);
    const auto exact = runtime::capture_agc_draw_inputs(engine,paused.direct,moved,top);
    check(std::ranges::find(exact.resources,Resource{edge,rgba->bytes}) != exact.resources.end(),
          "exact RGBA at mapping end rejected");
    move_constants(moved,edge+4);
    paused.reject(moved,"unowned_draw_input",edge+4);

    // A four-byte overlap of the last DCB bytes is still forbidden.
    // Both the phase and the second part of RGBA are now GPU-readable.
    for (Address address : {top-4,sh,cx,top-3*4096-256}) {
        move_constants(moved,address);
        save_only(paused,moved,"draw_input_dcb_alias");
    }

    // Reload the color fixture after the modulation control. Mutating
    // only the very last byte must invalidate an existing snapshot.
    missing = paused.strip(original);
    missing.resources.push_back(*rgba);
    save_only(paused,missing,{}); // Verify the resident vector before reading the other five ranges.
    engine.write(active+15,std::array<uint8_t,1>{0xfe});
    paused.reject(missing,"stale_draw_input",active);
    save_only(paused,missing,"stale_draw_input");
}

// Both calls use the same INT3/RET stub and DCB address in one Unicorn
// context. A valid second snapshot gets its own sequence. A rejected
// second descriptor must not expose the first capture to file selection.
static void second_submit_snapshot(bool valid_second) {
    using namespace std::chrono_literals;
    constexpr Address text = 0x10000, stack = 0x20000, commands = 0x30000;
    constexpr Address trap = text + 0x20, first_return = text + 5;
    auto engine = cpu::unicorn();
    engine->map(text,4096,5);
    engine->map(stack,4096,6);
    engine->map(commands,4096,6);
    engine->write(text,std::array<uint8_t,10>{0xe8,0x1b,0,0,0,0xe8,0x16,0,0,0});
    engine->write(trap,std::array<uint8_t,2>{0xcc,0xc3});
    engine->write(commands,std::bit_cast<std::array<uint8_t,8>>(std::array<Word,2>{0xc000ff00,1}));
    const auto initial_sp = stack + 4096;
    const auto thread = engine->create({.rip = text, .rsp = initial_sp});
    runtime::Session session(*engine,std::array{thread},4,32,std::chrono::steady_clock::now()+5s);
    const auto allowed = std::array{runtime::Trap{trap,trap+1}};
    auto event = session.dispatch(allowed);
    check(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == trap,
          "first generated submit missing");
    runtime::Result result;
    result.snapshot_attempt(engine->memory(),Origin::generated,trap,1,{1,{commands,8},{},{},{}});
    result.draw_inputs.emplace().enriched = *result.submission;
    result.dynamic_frame.emplace();
    result.submission_registration.emplace();
    result.graphics_error.emplace("previous_error",0);
    const auto first_file = encode_submission(*result.submission_for_file());
    engine->set_rax(thread,0);
    event = session.dispatch({},first_return);
    check(event.exit.reason == cpu::Reason::stopped && event.exit.state.rip == first_return &&
          event.exit.state.rsp == initial_sp && event.exit.state.rax == 0,
          "first generated RET did not complete");
    event = session.dispatch(allowed);
    check(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == trap,
          "second generated submit missing");
    if (valid_second) {
        result.snapshot_attempt(engine->memory(), Origin::generated, trap, 2, {1,{commands,8},{},{},{}});
        const auto second_file = encode_submission(*result.submission_for_file());
        auto previous = decode_submission(first_file);
        ++previous.sequence;
        check(previous == decode_submission(second_file) && first_file != second_file &&
              !result.submission_registration && !result.dynamic_frame &&
              !result.graphics_error && !result.draw_inputs,
              "reused command buffer did not receive fresh snapshot identity");
        return;
    }
    try {
        result.snapshot_attempt(engine->memory(),Origin::generated,trap,2,
                                {1,{commands,4100},{},{},{}});
        throw std::runtime_error("unmapped second command range accepted");
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "command_range" && error.draw_index == 1,
              "failure did not identify the second attempt");
    }
    check(!result.submission_for_file() && !result.submission_registration && !result.dynamic_frame &&
          !result.graphics_error && !result.draw_inputs &&
          decode_submission(first_file).sequence == 1, "second attempt could publish the first frame");
}

int main() try {
    second_submit_snapshot(true);
    second_submit_snapshot(false);
    surface_append_consumption();
    {
        const auto ordinary = fixture(false);
        std::vector<Snapshot> snapshots;
        for (const auto& resource : ordinary.resources) snapshots.push_back({resource.address, resource.bytes});
        auto commands = ordinary.commands.words;
        const auto reset = CommandReducer{}.reduce_frame({commands, snapshots}, dcb, FramePolicy::generic);
        check(reset.reset_state == commands.at(1) && reset.flip.offset == 2, "explicit reset fixture changed");
        commands.erase(commands.begin(), commands.begin() + 2);
        const auto followup = CommandReducer{}.reduce_frame({commands, snapshots}, dcb + 8, FramePolicy::generic);
        check(followup.reset_state == no_frame_reset_packet && followup.flip.offset == 0 &&
              followup.events.size() == reset.events.size(), "bare flip lost packet offsets");
        try {
            CommandReducer{}.reduce_frame({commands, snapshots}, dcb + 8);
            throw std::runtime_error("strict reducer accepted a missing reset packet");
        } catch (const Error& e) {
            check(std::string_view(e.reason) == "unsupported_frame_reset", "wrong strict reset diagnostic");
        }
    }
    boundary(Origin::live,false,true);
    boundary(Origin::live,true,true);
    boundary(Origin::generated,true,true);
    boundary(Origin::live,true,false);
    Paused paused;
    auto& engine = *paused.engine;
    auto original = fixture(false);
    auto missing = paused.strip(original);
    save_only(paused,missing,"draw_input_not_visible");
    paused.reject(missing,"draw_input_not_visible",base);
    paused.reject(original,"draw_input_not_visible",base);
    engine.protect_data(base,page,6);
    paused.reject(fixture(false,base+page),"draw_input_not_visible",base+page);
    engine.protect_data(base+page,page,6);
    check(engine.gpu_readable(base+page-4,8),"adjacency control");
    for (Address address : {base+page-4, base+page*2}) {
        auto misplaced = fixture(false,address);
        paused.reject(misplaced,"unowned_draw_input",address);
        std::erase_if(misplaced.resources,[&](const auto& r){ return r.address == address; });
        paused.reject(misplaced,"unowned_draw_input",address);
    }
    save_only(paused,missing,{});
    save_only(paused,missing,"missing_registered_resources",false);
    save_only(paused,missing,"unverified_dcb",true,top-4);
    // No scalar may consume the command allocation. Include both edges,
    // unused space, a descriptor gap and bytes already present as SH or CX.
    for (Address pair : {dcb-4, dcb, dcb+page, top-3*4096-256, sh-512, sh, cx, top-8, top-4}) {
        auto alias = fixture(false,pair);
        std::erase_if(alias.resources,[&](const auto& r){ return r.address == pair && r.bytes.size() == 8; });
        save_only(paused,alias,"draw_input_dcb_alias");
    }
    auto present = fixture(false,dcb+page);
    save_only(paused,present,"draw_input_dcb_alias");
    auto partial = missing;
    partial.resources.push_back({parameters,std::vector<uint8_t>(4)});
    save_only(paused,partial,"overlapping_submission_buffers");
    auto bad = missing;
    bad.origin = Origin::generated;
    paused.reject(bad,"expected_live_submission");
    bad = missing;
    std::erase_if(bad.resources,[](const auto& r){ return r.address == 0x300050000; });
    paused.reject(bad,"missing_fragment_header");

    // GPU-visible pages cannot authorize a read for a different session.
    try {
        (void)runtime::capture_agc_draw_inputs(engine,DirectMemory{},original,top);
        throw std::runtime_error("non-owned present scalars accepted");
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "unverified_dcb") throw;
    }
    for (bool filter : {false,true}) {
        original = fixture(filter);
        missing = paused.strip(original);
        const auto saved = missing;
        const auto result = runtime::capture_agc_draw_inputs(engine,paused.direct,missing,top);
        check(missing == saved && result.resources.size() == original.resources.size(),"incorrect staging");
        for (const auto& r : original.resources)
            check(std::ranges::find(result.resources,r) != result.resources.end(),"wrong captured range");
        check(decode_submission(encode_submission(result)) == result,"roundtrip failed");
        check(runtime::capture_agc_draw_inputs(engine,paused.direct,result,top) == result,
              "existing active ranges duplicated");
        auto normalized = result;
        normalized.resources = original.resources;
        check(normalized == original,"capture metadata changed");

        // A one-byte change in the high selector is stale even when every
        // scalar was captured. No previously checked input is trusted.
        engine.write(base+7,std::array<uint8_t,1>{1});
        paused.reject(result,"stale_draw_input",base);
        engine.write(base+7,std::array<uint8_t,1>{0});

        // A wider existing snapshot supplies only the active scalar. Its
        // unrelated padding is not another authorization to inspect memory.
        const Address active = constants + (filter ? 0x584 : 0x570);
        auto it = std::ranges::find(result.resources,active,&Resource::address);
        check(it != result.resources.end() && it->bytes.size() == 4,"missing scalar");
        Resource padded{active-4,std::vector<uint8_t>(12,0xcd)};
        std::memcpy(padded.bytes.data()+4,it->bytes.data(),4);
        missing.resources.push_back(padded);
        auto restored = runtime::capture_agc_draw_inputs(engine,paused.direct,missing,top);
        check(std::ranges::find(restored.resources,padded) != restored.resources.end(),"padding changed");
        engine.write(active+3,std::array<uint8_t,1>{0xff});
        save_only(paused,missing,"stale_draw_input");
        paused.reject(missing,"stale_draw_input",active);
        paused.reject(result,"stale_draw_input",active);
    }
    color_inputs(paused);
    for (bool valid : {false,true}) {
        texture_state(paused,0,valid);
        texture_state(paused,3,valid);
        texture_state(paused,std::nullopt,valid);
    }
    published_register_boundary(paused);
    check(!engine.began_execution(),"capture ran guest code");
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
}
