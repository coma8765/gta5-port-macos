#include "scoped_live.hpp"
#include "scoped_validation.hpp"
#include <stdexcept>
#include <vector>

using namespace ps5;
using namespace ps5::runtime::live_profile;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected validation diagnostic");
}

struct Dispatch {
    unsigned owner, ticks;
    void checkpoint_dispatch(auto& inspect) {
        inspect(0, 0, 0, 0, std::optional{owner}, cpu::Registers{}, 0, ticks);
    }
};

int main() {
    Dispatch dispatch{7, 42};
    check(ScopedValidation::dispatched(dispatch, 41, 7));
    check(!ScopedValidation::dispatched(dispatch, 42, 7)); // saved import
    check(!ScopedValidation::dispatched(dispatch, 41, 8)); // timer after another worker's slice

    auto parse = [](std::vector<std::string> flags, bool valid) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(int(argv.size()), argv.data()) == valid);
        return options;
    };
    check(!parse({}, true).validate_runtime);
    auto opt = parse({"--validate-runtime"}, true);
    check(opt.validate_runtime && !opt.enabled());
    parse({"--validate-runtime", "--validate-runtime"}, false);
    parse({"--validate-runtime", "yes"}, false);
    parse({"--validate-runtime", "--native-checkpoint", "--checkpoint-load", "x",
           "--checkpoint-save", "y", "--checkpoint-after-init"}, true);
    parse({"--gpu-capture-dir", "x", "--validate-runtime"}, true);

    ScopedValidation v{};
    cpu::Exit exit{cpu::Reason::service, {.rip=42, .rsi=3, .rdx=4}, {}, 41};
    auto begin = [&](uint64_t event, std::string_view nid, std::string_view module = "libkernel.prx") {
        v.boundary();
        v.select(7, exit, event, event-1, true);
        v.begin(event, exit.state, nid, module);
    };
    auto report = [&](std::string_view reason, const gpu::Error* gpu = nullptr) {
        std::ostringstream s;
        v.report(s, reason, 1234, 1200, gpu);
        auto text = s.str();
        check(text.back() == '\n' && text.find('\n') == text.size()-1);
        return text;
    };
    begin(1, "6UgtwV+0zb4");
    v.caller(75);
    v.provider_error();
    v.returned(0x80020016);
    for (unsigned i = 2; i <= 800; ++i) {
        begin(i, "unknown");
        v.caller(i);
        v.returned(0x80020016); // opaque return, no status contract
    }
    begin(801, "waiting");
    begin(802, "Q3VBxCXhUHs", "libc.prx\n\"");
    auto text = report("invalid_scoped_memory_range");
    auto has = [&](std::string_view s) { return text.find(s) != std::string::npos; };
    check(has(R"("current":{"event":802,"thread":7)") && has(R"("return_pc":null)") &&
          has(R"("args":[0,3,4,0,0,0])") && has(R"("finding":"invalid_destination_range")"));
    check(has(R"("module":"libc.prx\u000a\u0022")") && has(R"("service":"memcpy")"));
    check(has(R"("history":[{"event":546,)") && !has(R"("event":545,)"));
    check(has(R"("last_provider_error":{"event":1,)") && has(R"("finding":"null_thread_output")"));
    check(has(R"("status":"no_direct_return")") && has(R"("status":"provider_error")"));
    v.boundary();
    text = report("scoped_workers_blocked");
    check(has(R"("current":null)") && has(R"("category":"synchronization")"));
    exit.fault_address = 0;
    exit.reason = cpu::Reason::fault;
    v.select(0, exit, 803, 800, true);
    text = report("read_unmapped");
    check(has(R"("fault_address":0)") && has(R"("thread":0,"guest_pc":42)") && has(R"("current":null)"));
    check(has(R"("worker_evicted":0,"worker_history":[{"event":803,)"));

    // A worker's observations survive more than a full global window.
    v.boundary();
    cpu::Exit service{cpu::Reason::service, {.rip=51}, {}, 50};
    v.select(0, service, 804, 800, true);
    v.begin(804, service.state, "-2IRUCO--PM", "libkernel.prx");
    v.caller(88);
    v.returned(0);
    v.completed();
    v.boundary();
    v.select(0, service, 805, 801, true);
    v.begin(805, service.state, "QcteRwbsnV0", "libkernel.prx");
    v.lifecycle.start(0);
    v.lifecycle.start(7);
    v.lifecycle.dispatch(0, 1, false);
    v.sleep(250, true, 3, 5);
    for (unsigned i = 806; i < 1106; ++i) {
        v.boundary();
        v.lifecycle.dispatch(7, i, true);
        v.lifecycle.dispatch(7, i+1, false);
        v.select(7, service, i, i-5, true);
        v.begin(i, service.state, "other", "libkernel.prx");
        v.returned(1);
        v.completed();
    }
    v.boundary();
    v.select(0, service, 1106, 1101, false);
    v.sleep(250, false, 4, 8);
    v.completed();
    v.boundary();
    v.select(0, exit, 1107, 1102, true);
    text = report("read_unmapped");
    check(has(R"("history":[{"event":850,)") && has(R"("return_pc":88,"sleep_us":null,"ticks":0)"));
    check(has(R"("service_count":801,"worker_services":1,"kind":"sleep_park")") &&
          has(R"("service_count":1101,"worker_services":1,"kind":"sleep_resume")"));
    v.boundary();
    v.select(7, exit, 1108, 1101, true);
    text = report("read_unmapped");
    check(has(R"("worker_evicted":1071,"worker_history":[{"event":1075,)"));
    check(has("sleep_park") && has(R"("dispatches":601,"budget_exits":300,"worker_dispatches":1,"worker_budget_exits":0)"));
    check(has(R"("apr_completions":4,"semaphore_transitions":8,"completed":true)") &&
          has(R"("next_fresh":{"event":1107,)"));
    v.lifecycle.retire(7);
    v.retired();
    v.lifecycle.start(7);
    v.boundary();
    v.select(7, exit, 1109, 1101, true);
    text = report("read_unmapped");
    check(has(R"("worker_evicted":0,"worker_history":[{"event":1109,)"));
    check(has(R"("gpr_source":"fresh","gpr":{"previous_event":null,)"));

    // Exercise every bit, a saved retry with stale values, and an unrelated
    // worker. A high-half change hides the low-half decrement at full width.
    auto sample = [&](unsigned id, unsigned event, uint64_t value, bool fresh = true) {
        v.boundary();
        auto& r = service.state;
        r.rax = r.rcx = r.rdx = r.rsp = r.rbp = r.rsi = r.rdi = r.r8 = r.r9 = r.r11 = value;
        v.select(id, service, event, 0, fresh);
        text = report("unresolved_call");
    };
    sample(8, 1110, 2);
    check(has(R"("u64":{"zero":0,"changed":null,"decrement":null})"));
    sample(9, 1111, 77);
    sample(8, 1112, 99, false);
    check(has(R"("gpr_source":"saved","gpr":null)"));
    sample(8, 1113, 1);
    check(has(R"("previous_event":1110,"u64":{"zero":0,"changed":1023,"decrement":1023})"));
    sample(8, 1114, 1ull << 32);
    check(has(R"("previous_event":1113,"u64":{"zero":0,"changed":1023,"decrement":0},"u32":{"zero":1023,"changed":1023,"decrement":1023})"));
    sample(8, 1115, 0);
    check(has(R"("previous_event":1114,"u64":{"zero":1023,"changed":1023,"decrement":0},"u32":{"zero":1023,"changed":0,"decrement":0})"));
    sample(8, 1116, UINT64_MAX);
    check(has(R"("previous_event":1115,"u64":{"zero":0,"changed":1023,"decrement":0},"u32":{"zero":0,"changed":1023,"decrement":0})"));
    v.boundary();
    cpu::Exit cancelled{cpu::Reason::cancelled, {}, "deadline"};
    v.select(8, cancelled, 1117, 0, false);
    text = report("deadline");
    check(has(R"("gpr_source":"unavailable","gpr":null)"));
    sample(8, 1118, 3);
    check(!has(R"("previous_event":1116,)") && !has(R"("previous_event":1117,)"));
    struct Reader {
        mutable unsigned reads{};
        std::optional<cpu::PreservedGprs> observe_preserved_gprs(unsigned id) const {
            ++reads;
            if (id == 9) return std::nullopt;
            if (id != 8) throw std::runtime_error("unavailable");
            return cpu::PreservedGprs{1, 2, 3, 4, 5};
        }
    } reader;
    auto observe = [&](const cpu::Exit& e, bool fresh, unsigned id = 8) {
        return ScopedValidation::sample_preserved(reader, id, e, fresh);
    };
    check(!observe(service, false) && !observe(exit, false));
    check(!observe(cancelled, true) && reader.reads == 0);
    const auto bank = observe(service, true);
    check(bank && *bank == std::array<uint64_t, 5>{1, 2, 3, 4, 5});
    cpu::Exit rejected{cpu::Reason::fault, {}, "unknown_service"};
    check(observe(exit, true) == bank && observe(rejected, true) == bank);
    const auto missing = observe(service, true, 9);
    check(!missing && !observe(exit, true, 10) && reader.reads == 5);
    v.boundary();
    v.select(8, service, 1119, 0, true, bank);
    v.boundary();
    v.select(8, service, 1120, 0, false);
    v.boundary();
    v.select(8, service, 1121, 0, true, std::array<uint64_t, 5>{1ull << 32, 2, 2, 4, 4});
    text = report("unresolved_call");
    check(has(R"("preserved":{"previous_event":1119,"u64":{"zero":0,"changed":21,"decrement":20},"u32":{"zero":1,"changed":21,"decrement":21})"));
    v.boundary();
    v.select(8, service, 1122, 0, true, missing); // missing sample breaks only the extra bank
    v.boundary();
    v.select(8, service, 1123, 0, true, bank);
    text = report("unresolved_call");
    check(has(R"("gpr":{"previous_event":1122,)") && !has(R"("preserved":{"previous_event":1122,)"));
    // No other worker advances during these sleeps. Keep the first 64
    // pairs despite continued execution and a full turn of both tails.
    for (unsigned i = 0; i < 160; ++i) {
        v.boundary();
        if (!(i % 2)) v.lifecycle.dispatch(7, i, false);
        v.select(7, service, 1200+i, 1200+i/2, !(i % 2));
        v.sleep(1, !(i % 2), 4, 8);
        if (i % 2) v.completed();
    }
    for (unsigned i = 0; i < 300; ++i) {
        v.boundary();
        v.select(7, service, 1360+i, 1280+i, true);
        v.begin(1360+i, service.state, "other", "libkernel.prx");
        v.returned(0);
        v.completed();
    }
    v.boundary();
    text = report("success");
    check(has(R"("seen":160,"omitted":16,"samples":[{"ordinal":1,)"));
    check(has(R"("ordinal":128,)") && !has(R"("ordinal":129,)") && !has(R"("ordinal":144,)"));
    check(has(R"("ordinal":145,)") && has(R"("ordinal":160,)") && has(R"("next_fresh":{"event":1360,)"));
    check(has(R"("ordinal":1,"dispatches":602,"budget_exits":300,"worker_dispatches":1,)") &&
          has(R"("ordinal":2,"dispatches":602,"budget_exits":300,"worker_dispatches":1,)"));
    for (unsigned i = 0; i < 18; ++i) {
        v.select(7, service, 1700+i, 1580+i, true);
        v.sleep(0, false, 4, 8);
        v.completed();
        v.lifecycle.retire(7);
        v.retired();
        v.boundary();
        v.lifecycle.start(7);
    }
    v.select(7, service, 1800, 1598, true);
    v.sleep(0, false, 4, 8);
    text = report("success");
    check(text.size() < 512 * 1024);
    check(has(R"("retired_dropped":2,)") && has(R"("generation":3,"retired":true,"seen":161,)"));
    check(!has(R"("generation":11,"retired":true)") && has(R"("generation":13,"retired":true)"));
    check(has(R"("generation":21,"retired":false,"seen":1,)") &&
          has(R"("event":1800,"service_count":1598,"worker_services":0,)"));
    const gpu::Error gpu{"unsupported_scoped_submission", 8, 123, 16, "packet", 73};
    text = report(gpu.reason, &gpu);
    check(has(R"("gpu":{"offset":8,"address":123,"bytes":16,"operation":73,"stage":"packet"})"));
}
