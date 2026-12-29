#include "runtime/bounded.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"

#include <algorithm>
#include <bit>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

static void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template <typename F>
static void rejects(std::string_view expected, F operation) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        if (error.what() == expected) return;
        throw;
    }
    throw std::runtime_error("unexpected native startup acceptance");
}

static void module_tls() {
    auto engine = cpu::unicorn();
    constexpr uint64_t first = 0x1000000, second = 0x2000000;
    std::array<loader::Mapping, 3> images{};
    auto& main = images.front();
    auto& library = images.back();
    main.bias = 0x800000;
    library.bias = 0x900000;
    for (auto* image : {&main, &library}) {
        image->module.segments.push_back({0, 0, 4096, 4096, 6, 4096});
        engine->map(image->bias, 4096, 6);
    }
    main.module.tls = loader::Segment{0, 0, 8, 10, 4, 8};
    library.module.tls = loader::Segment{64, 64, 8, 24, 4, 64};
    const auto layout = native_tls_layout(images, first);
    require(layout.resolve(first, 1, 0) == first - native_tls_layout(main, first).block &&
            layout.resolve(first, 3, 0) == first - 64 &&
            layout.resolve(first, 3, 23) == first - 41, "wrong TLS packing");
    for (auto id : {0, 2, 4})
        rejects("invalid_tls_index", [&] { layout.resolve(first, id, 0); });
    rejects("invalid_tls_index", [&] { layout.resolve(first, 3, 24); });
    rejects("invalid_tls_index", [&] { layout.resolve(first, 1, UINT64_MAX); });
    rejects("native_tls_address", [&] { layout.resolve(layout.pages, 1, 0); });

    // Model relocation after layout verification. The second thread must
    // start from the image template even after the first thread writes TLS.
    using Word = std::array<uint8_t, 8>;
    auto read = [&](uint64_t address) {
        Word bytes{};
        engine->read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    engine->write(main.bias, std::bit_cast<Word>(library.bias));
    engine->write(library.bias + 64, std::bit_cast<Word>(main.bias));
    for (auto fs : {first, second}) {
        install_native_tls(*engine, images, fs, layout);
        require(read(fs) == fs && read(fs - 16) == library.bias && read(fs - 64) == main.bias &&
                read(fs - 56) == 0 && read(fs - 8) == 0, "incorrect TLS template");
        engine->write(fs - 64, std::bit_cast<Word>(fs));
        engine->write(fs - 56, std::bit_cast<Word>(fs));
    }
    require(read(first - 56) == first && read(second - 56) == second, "shared TLS data");

    library.module.tls->align = 8192;
    const auto aligned = native_tls_layout(images, first);
    require(aligned.pages == 8192, "missing TLS alignment padding");
    rejects("native_tls_address", [&] { aligned.resolve(first + 4096, 3, 0); });
    rejects("native_tls_layout_mismatch", [&] { install_native_tls(*engine, images, first, layout); });
    library.module.tls->offset++;
    rejects("invalid_scoped_tls_template", [&] { native_tls_layout(images, first); });
    library.module.tls->offset--;
    library.module.tls->memsz = 1u << 20;
    rejects("invalid_scoped_tls", [&] { native_tls_layout(images, first); });
    main.module.tls.reset();
    const auto full = native_tls_layout(images, first);
    require(full.resolve(first, 3, 0) == first - (1u << 20), "wrong maximum TLS placement");
    rejects("invalid_tls_index", [&] { full.resolve(first, 1, 0); });
}

static void malformed_entries(loader::Plan plan, const std::vector<uint8_t>& bytes) {
    constexpr size_t start = 0x1000, calls = start + 48;
    auto bad = bytes;
    bad[start + 1] = 0x56; // Saved r14 instead of r12.
    rejects("native_entry_unverified", [&] { verify_native_process(plan, bad); });
    bad = bytes;
    bad[start + 14] = 0x2f; // argc overwrites argv in r13d.
    rejects("native_entry_unverified", [&] { verify_native_process(plan, bad); });
    bad = bytes;
    bad[calls - 1] = 0x50; // Extra push misaligns the first CALL.
    rejects("native_entry_unverified", [&] { verify_native_process(plan, bad); });

    auto truncated = plan;
    for (auto& segment : truncated.modules.front().module.segments)
        if (segment.offset == 0x1000) segment.filesz = calls + 29 - segment.offset;
    rejects("native_entry_unverified", [&] { verify_native_process(truncated, bytes); });
    auto unsupported = plan;
    unsupported.modules.front().module.abi++;
    rejects("native_abi_unverified", [&] { verify_native_process(unsupported, bytes); });
    auto mismatch = plan;
    mismatch.bindings.front().symbol_index++;
    rejects("native_slot_unverified", [&] { verify_native_process(mismatch, bytes); });
    plan.bindings.front().target += 8;
    rejects("native_slot_unverified", [&] { verify_native_process(plan, bytes); });
    plan.bindings.clear();
    rejects("incomplete_bindings", [&] { verify_native_process(plan, bytes); });
}

static void service_return(const std::vector<uint8_t>& bytes, std::string_view base) {
    constexpr uint64_t service = 0x70001000, callbacks = 0x70000000;
    loader::LinkOptions options;
    options.native_dependencies.push_back({"libc.prx", "libc", "libc", 0x101, 1, 0x209,
        loader::NativeStartup::stateless, {{"bzQExy189ZI", loader::SymbolKind::function, service}}});
    options.select_requested_dependencies = true;
    options.native_dependencies.push_back({"unused.prx", "unused", "unused", 0x101, 1, 0x209,
                                           loader::NativeStartup::stateless, {}});
    auto plan = loader::plan_typed("eboot.bin", [&](std::string_view name)
        -> std::optional<std::vector<uint8_t>> {
        if (name == "eboot.bin") return bytes;
        return std::nullopt;
    }, options);
    if (!plan.blockers.empty()) throw std::runtime_error(plan.blockers.front());
    const auto process = verify_native_process(plan, bytes);
    const auto prefix = process.environment;
    const auto& image = plan.modules.front();
    const bool shifted = base == "0x9000", frameless = base == "0x5000";
    require(process.frame_bytes == (frameless ? 24 : 40), "wrong CRT stack depth");
    if (frameless) {
        require(prefix.resume_pc == process.entry_pc + 53 && process.init_return == process.entry_pc + 78,
                "wrong frameless CRT call sites");
        malformed_entries(plan, bytes);
    }
    require(image.module.entry == (shifted ? 0x9020 : frameless ? 0x5000 : 0x2000) &&
            plan.bindings.size() == (shifted ? 3 : 2), "unexpected native probe layout");

    auto engine = cpu::unicorn();
    for (const auto& s : image.module.segments) {
        if (!s.memsz) continue;
        const auto address = image.bias + s.vaddr;
        engine->map(address & ~4095ull, ((address % 4096 + s.memsz + 4095) & ~4095ull), s.flags);
        engine->write(address, std::span(bytes).subspan(s.offset, s.filesz));
    }
    PreparedStartup startup;
    relocate(*engine, plan, startup);
    require(startup.targets.at(service)->target == prefix.slot &&
            !startup.targets.contains(service + 1), "wrong native service slot");
    engine->write(service + 1, std::array<uint8_t, 1>{0xc3});
    startup.init_env = InitEnv{service, prefix.resume_pc};
    engine->map(callbacks, 4096, 5);
    engine->write(callbacks, std::array<uint8_t, 2>{0xcc, 0xcc});
    engine->map(0x7ffee000, 8192, 6);
    const auto fs = install_native_tls(*engine, plan.modules.front(), main_thread_fs, process.tls);
    const std::array<std::string, 2> args{"alpha", "beta"};
    startup.entry = native_entry(*engine, process, args, 0x7fff0000, fs, callbacks, callbacks + 1);

    Result result;
    run_prepared(*engine, startup, result, {},
                 std::chrono::steady_clock::now() + std::chrono::seconds(1));
    // check_marker requires zero before the guest CALL to begin. The guest
    // then loads the incremented sentinel before the final five-byte CALL.
    require(result.init_env_returned && result.reason == "unresolved_call" &&
            result.target == "8G2LB+A3rzg#D#E" && result.return_pc == startup.entry.rip + (frameless ? 89 : 61) &&
            result.exit.state.rax == 1 && result.exit.state.rsp == startup.entry.rsp - (frameless ? 32 : 48),
            "native service did not return through guest-owned initialization");
}

int main(int argc, char** argv) try {
    require(argc == 2 || argc == 3, "expected native fixture");
    std::ifstream input(argv[1], std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    if (argc == 3) {
        service_return(bytes, argv[2]);
        return 0;
    }
    module_tls();
    auto plan = loader::plan("eboot.bin", [&](auto) { return bytes; });
    const auto process = verify_native_process(plan, bytes);
    const auto prefix = process.environment;
    // Pinned LLD link map and independent disassembly of native.py.
    require(prefix.slot == 0x806220 && prefix.resume_pc == 0x802019 &&
            plan.bindings.size() == 1 && plan.bindings.front().deferred &&
            plan.bindings.front().symbol == "probe", "wrong native import");
    auto& main = plan.modules.front().module;
    // Keep all RIP-relative destinations fixed while moving the entry body.
    auto padded = bytes;
    std::copy_n(bytes.begin() + 0x1000, 50, padded.begin() + 0x1005);
    constexpr std::array<uint8_t, 5> header{0xf3, 0x0f, 0x1e, 0xfa, 0x90};
    std::copy(header.begin(), header.end(), padded.begin() + 0x1000);
    for (auto end : {25, 33, 40, 45, 50}) {
        std::array<uint8_t, 4> offset{};
        std::copy_n(bytes.begin() + 0x1000 + end - 4, 4, offset.begin());
        offset = std::bit_cast<decltype(offset)>(std::bit_cast<uint32_t>(offset) - 5u);
        std::copy(offset.begin(), offset.end(), padded.begin() + 0x1005 + end - 4);
    }
    const auto moved = verify_native_process(plan, padded);
    require(moved.environment.slot == prefix.slot && moved.environment.resume_pc == prefix.resume_pc + 5 &&
            moved.init_return == process.init_return + 5,
            "shifted native entry lost call site");
    padded[0x1004] = 0xeb;
    rejects("native_entry_unverified", [&] { verify_native_process(plan, padded); });
    auto bad = bytes;
    bad[0x1000 + 34] = 0x8b; // A GOT load cannot qualify an address-only callback.
    rejects("native_entry_unverified", [&] { verify_native_process(plan, bad); });
    require(verify_native_process(plan, bad, {.callback_load = true}).environment.slot == prefix.slot,
            "callback load required unrelated capabilities");
    bad = bytes;
    bad[24] ^= 1;
    rejects("native_image_mismatch", [&] { verify_native_process(plan, bad); });
    bad = bytes;
    bad[0x100a] = 0xcc;
    rejects("native_entry_unverified", [&] { verify_native_process(plan, bad); });
    bad = bytes;
    bad[0x102e] ^= 1;
    rejects("native_init_owner_unverified", [&] { verify_native_process(plan, bad); });
    bad = bytes;
    bad[0x1112] ^= 1;
    rejects("native_slot_unverified", [&] { verify_native_process(plan, bad); });
    rejects("native_text_truncated", [&] { verify_native_process(plan, std::span(bytes).first(4096)); });
    bad = bytes;
    // Retarget the callback forwarding CALL to the same DT_INIT as the final CALL.
    auto delta = std::bit_cast<std::array<uint8_t, 4>>(int32_t(*main.init - main.entry - 33));
    std::copy(delta.begin(), delta.end(), bad.begin() + 0x101d);
    rejects("duplicate_initializer", [&] { verify_native_process(plan, bad); });
    plan.initialization.clear();
    rejects("incomplete_initialization", [&] { verify_native_process(plan, bytes); });
    plan.initialization.push_back("eboot.bin");
    main.init_array_size = 8;
    rejects("native_initializers_unverified", [&] { verify_native_process(plan, bytes); });
    main.init_array_size = 0;

    auto engine = cpu::unicorn();
    main.tls = loader::Segment{};
    rejects("native_tls_template_unverified", [&] { verify_native_process(plan, bytes); });
    main.tls.reset();
    const auto fs = install_native_tls(*engine, plan.modules.front(), main_thread_fs, process.tls);
    for (const auto& s : main.segments) {
        auto address = 0x800000 + s.vaddr;
        engine->map(address & ~4095ull, 4096, s.flags);
        engine->write(address, std::span(bytes).subspan(s.offset, s.filesz));
    }
    engine->map(0x70000000, 4096, 5);
    // Generated probe is a real guest function with an INT3 followed by RET.
    engine->write(0x70000000, std::array<uint8_t, 4>{0xcc, 0xcc, 0xcc, 0xc3});
    using Word = std::array<uint8_t, 8>;
    engine->map(0x7ffee000, 8192, 6);
    const std::array<std::string, 2> args{"alpha", "beta"};
    auto prepare = [&](auto argv, uint64_t tcb = 0x60000000) {
        return native_entry(*engine, process, argv, 0x7fff0000, tcb, 0x70000000, 0x70000001);
    };
    engine->write(prefix.slot, std::bit_cast<Word>(uint64_t{0x70000003}));
    rejects("native_target_invalid", [&] { prepare(args); });
    engine->write(prefix.slot, std::bit_cast<Word>(uint64_t{0x70000002}));
    rejects("native_argument_invalid", [&] { prepare(std::array{std::string(4096, 'x')}); });
    rejects("native_tls_uninitialized", [&] { prepare(args, fs + 4096); });
    auto regs = prepare(args);
    auto read = [&](uint64_t address) {
        Word word{};
        engine->read(address, word);
        return std::bit_cast<uint64_t>(word);
    };
    require(!engine->began_execution() && regs.rip == 0x802000 && regs.rdi == 0x7ffeffd0 &&
            regs.rsp == 0x7ffeffc8 && regs.rsi == 0x70000001 && regs.fs == 0x60000000 &&
            read(regs.rsp) == 0x70000000 && read(regs.rdi) == 2 &&
            read(regs.rdi + 8) == 0x7ffefffa && read(regs.rdi + 16) == 0x7ffefff5 &&
            !read(regs.rdi + 24) && !read(0x806200), "wrong native initial state");
    auto thread = engine->create(regs);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto first = engine->run(thread, 100, deadline);
    require(first.reason == cpu::Reason::service && first.trap_pc == 0x70000002 &&
            first.state.rip == 0x70000003 && first.state.rsi == 0x70000001 &&
            first.state.rsp == regs.rsp - 48 && read(first.state.rsp) == prefix.resume_pc &&
            !read(0x806200), "wrong first transfer or early constructor");
    // Only this generated probe resumes. Its own code checks argv, callback,
    // TLS self pointer and the constructor's initial state.
    auto after = engine->run(thread, 100, deadline);
    require(after.reason == cpu::Reason::service && after.trap_pc == 0x802038 &&
            after.state.rax == 1 && read(0x806200) == 1, "initializer did not run exactly once");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
