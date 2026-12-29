#include "scoped_live.hpp"
#include "scoped_validation.hpp"
#include <stdexcept>
#include <vector>

using namespace ps5;
using namespace ps5::runtime::live_profile;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected validation diagnostic");
}

int main() {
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
    parse({"--validate-runtime", "--checkpoint-load", "x", "--checkpoint-save", "y",
           "--checkpoint-before-failure"}, true);
    parse({"--gpu-capture-dir", "x", "--validate-runtime"}, true);

    ScopedValidation v{};
    cpu::Exit exit{cpu::Reason::service, {.rip=42, .rsi=3, .rdx=4}, {}, 41};
    auto begin = [&](uint64_t event, std::string_view nid, std::string_view module = "libkernel.prx") {
        v.boundary();
        v.select(7, exit, event, event-1);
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
    v.select(0, exit, 803, 800);
    text = report("read_unmapped");
    check(has(R"("fault_address":0)") && has(R"("thread":0,"guest_pc":42)") && has(R"("current":null)"));
    check(has(R"("worker_evicted":0,"worker_history":[{"event":803,)"));

    // A worker's observations survive more than a full global window.
    v.boundary();
    cpu::Exit service{cpu::Reason::service, {.rip=51}, {}, 50};
    v.select(0, service, 804, 800);
    v.begin(804, service.state, "-2IRUCO--PM", "libkernel.prx");
    v.caller(88);
    v.returned(0);
    v.completed();
    v.boundary();
    v.select(0, service, 805, 801);
    v.begin(805, service.state, "QcteRwbsnV0", "libkernel.prx");
    v.sleep(250, true);
    for (unsigned i = 806; i < 1106; ++i) {
        v.boundary();
        v.select(7, service, i, i-5);
        v.begin(i, service.state, "other", "libkernel.prx");
        v.returned(1);
        v.completed();
    }
    v.boundary();
    v.select(0, service, 1106, 1101);
    v.sleep(250, false);
    v.boundary();
    v.select(0, exit, 1107, 1101);
    text = report("read_unmapped");
    check(has(R"("history":[{"event":850,)") && has(R"("return_pc":88,"sleep_us":null,"ticks":0)"));
    check(has(R"("service_count":801,"worker_services":1,"kind":"sleep_park")") &&
          has(R"("service_count":1101,"worker_services":1,"kind":"sleep_resume")"));
    v.boundary();
    v.select(7, exit, 1108, 1101);
    text = report("read_unmapped");
    check(has(R"("worker_evicted":1071,"worker_history":[{"event":1075,)") && !has("sleep_park"));
    v.retired();
    v.boundary();
    v.select(7, exit, 1109, 1101);
    text = report("read_unmapped");
    check(has(R"("worker_evicted":0,"worker_history":[{"event":1109,)"));
    const gpu::Error gpu{"unsupported_scoped_submission", 8, 123, 16, "packet", 73};
    text = report(gpu.reason, &gpu);
    check(has(R"("gpu":{"offset":8,"address":123,"bytes":16,"operation":73,"stage":"packet"})"));
}
