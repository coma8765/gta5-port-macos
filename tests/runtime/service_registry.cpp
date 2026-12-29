#include "runtime/service_registry.hpp"
#include "services/guest_files.hpp"
#include "provider_catalog.hpp"
#include "services/fallback_kernel.hpp"

#include <algorithm>
#include <bit>
#include <chrono>

using namespace ps5;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void rejects(std::string_view reason, auto call) {
    try {
        call();
    } catch (const std::runtime_error& error) {
        if (reason == error.what()) return;
        throw;
    }
    throw std::runtime_error("invalid ABI call succeeded");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 144> bytes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address >= services::Heap::base) address -= services::Heap::base;
        if (address > bytes.size() || out.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address >= services::Heap::base) address -= services::Heap::base;
        if (address > bytes.size() || in.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

loader::Binding binding(std::string_view nid, bool scoped = false) {
    using namespace runtime::live_profile;
    static const auto staged = provider_catalog(realtime_providers);
    static const auto session = provider_catalog(session_providers(nullptr));
    loader::Binding b{};
    for (const auto& dep : (scoped ? session : staged).native_dependencies) {
        for (const auto& offer : dep.exports) {
            if (offer.nid != nid) continue;
            check(!b.value && offer.kind == loader::SymbolKind::function, "ambiguous catalog entry");
            b.provider = dep.dependency;
            b.value = offer.address;
        }
    }
    check(b.value, "missing catalog entry");
    b.module = "eboot.bin";
    b.symbol = std::string(nid) + "#A#B";
    b.type = 7;
    b.target = 0x410000;
    b.required = {b.provider, 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, b.value};
    b.decision = loader::BindingDecision::bound;
    return b;
}

struct Session {
    services::Heap heap;
    services::Random random;
    services::Counter counter{services::GuestClock::steady_now() - std::chrono::seconds(4)};
    services::SystemStatus system;
    services::GameIntent intent;
    std::map<uint64_t, loader::Binding> bindings;
    bool scoped;
    runtime::ServiceRegistry registry;
    explicit Session(bool scoped = false)
        : scoped(scoped), registry(random, counter, system, intent, heap, targets()) {}
    std::map<uint64_t, const loader::Binding*> targets() {
        std::map<uint64_t, const loader::Binding*> result;
        for (auto nid : {services::malloc_nid, services::free_nid, services::realloc_nid,
                         services::operator_new_nid, services::operator_delete_nid, services::thread_id_nid,
                         services::srand_nid, services::rand_nid, services::hide_splash_nid,
                         services::counter_nid, services::counter_frequency_nid,
                         services::system_status_nid, services::game_intent_nid,
                         services::strlcpy_nid, services::strcmp_nid,
                         services::swprintf_nid, services::wcscpy_nid,
                         services::ngs2_query_nid, services::ngs2_create_nid,
                         services::ngs2_system_render_nid}) {
            auto b = binding(nid, scoped);
            result[b.value] = &bindings.emplace(b.value, b).first->second;
        }
        if (scoped) {
            for (auto nid : {services::calloc_nid, services::memalign_nid, services::array_new_nid, services::array_delete_nid,
                             services::aligned_new_nid, services::aligned_delete_nid,
                             services::sized_aligned_delete_nid}) {
                auto b = binding(nid, true);
                result[b.value] = &bindings.emplace(b.value, b).first->second;
            }
        }
        for (auto nid : {runtime::scoped_usleep_nid, services::scoped_equeue_nids.back()}) {
            auto b = binding(nid, scoped);
            result[b.value] = &bindings.emplace(b.value, b).first->second;
        }
        for (const auto& query : services::agc_sizes) {
            auto b = binding(query.nid, scoped);
            result[b.value] = &bindings.emplace(b.value, b).first->second;
        }
        return result;
    }
    Memory memory;

    uint64_t call(std::string_view nid, cpu::Registers r = {}) {
        const auto b = binding(nid, scoped);
        const auto value = registry.invoke(b.value, memory, r);
        registry.commit();
        return value;
    }
};

void file_bindings(Session& session) {
    struct Tree final : content::Tree {
        std::vector<content::Entry> list(std::string_view) const override {
            throw std::logic_error("unexpected list");
        }
        std::optional<content::Entry> stat(std::string_view path) const override {
            check(path == "data", "file path");
            return content::Entry{"data", 8};
        }
        content::Bytes read(std::string_view, uint64_t, size_t) const override {
            throw std::logic_error("unqualified read");
        }
    } tree;
    services::GuestFiles files(tree);
    const auto& [open, read, pread, seek, close, dents, entries] = services::fallback_file_nids;
    const auto fstat = services::scoped_fd_meta_nids[0];
    std::array imports{binding(open, session.scoped), binding(seek, session.scoped),
                       binding(fstat, session.scoped), binding(close, session.scoped),
                       binding(services::kernel_stat_nid, session.scoped),
                       binding(read, session.scoped)};
    imports.back().selected->source = loader::ProviderSource::guest;
    std::map<uint64_t, const loader::Binding*> targets;
    for (const auto& b : imports) targets.emplace(b.value, &b);
    runtime::ServiceRegistry registry(session.random, session.counter, session.system,
                                      session.intent, session.heap, targets, &files);
    Memory memory;
    std::ranges::copy(std::string_view("/app0/data"), memory.bytes.begin() + 1);
    auto call = [&](std::string_view nid, cpu::Registers regs) {
        const auto pc = binding(nid, session.scoped).value;
        check(!registry.contains(pc), "ordered file call exposed to launch reordering");
        return registry.invoke_file(pc, memory, regs);
    };
    const auto fd = call(open, {.rdi = 1});
    check(files.owns_fd(fd), "missing session descriptor");
    check(call(seek, {.rdi = fd, .rsi = 2}) == 2, "file seek");
    check(call(fstat, {.rdi = fd, .rsi = 16}) == 0 && memory.bytes[16 + 72] == 8, "descriptor stat");
    const auto descriptor = memory.bytes;
    memory.bytes[16 + 72] = 0;
    check(!call(services::kernel_stat_nid, {.rdi = 1, .rsi = 16}) && descriptor == memory.bytes,
          "path and descriptor metadata disagree");
    rejects("unknown_service_handler", [&] { call(read, {.rdi = fd, .rsi = 16, .rdx = 1}); });
    check(call(close, {.rdi = fd}) == 0 && !files.owns_fd(fd), "file close");
}

void allocations(Session& session) {
    using namespace services;
    auto& heap = session.heap;
    const auto pc = binding(malloc_nid, session.scoped).value;
    auto& registry = session.registry;
    auto& memory = session.memory;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
        return session.call(nid, {.rax = 77, .rdi = a, .rsi = b, .rdx = c});
    };
    const auto before = memory.bytes;
    check(registry.contains(pc) && !registry.independent(pc), "heap call reordered");
    const auto address = registry.invoke(pc, memory, {.rdi = 17});
    check(address == Heap::base && !heap.owns(address), "published before return");
    check(call(malloc_nid, 17) == address && heap.owns(address, 17), "aborted malloc consumed space");
    memory.bytes[0] = 42;
    check(!call(realloc_nid, address, UINT64_MAX) && heap.owns(address, 17), "failed resize freed source");
    rejects("invalid_heap_free", [&] { call(free_nid, address + 1); });
    check(heap.owns(address, 17) && memory.bytes[0] == 42, "bad free changed storage");
    const auto moved = call(realloc_nid, address, 32);
    check(moved == address + 32 && !heap.owns(address) && heap.owns(moved, 32) &&
          memory.bytes[32] == 42, "resize prefix or alignment");
    registry.invoke(binding(free_nid, session.scoped).value, memory, {.rdi = moved});
    check(heap.owns(moved) && call(free_nid, moved) == 77, "premature release or wrong void result");
    rejects("invalid_heap_free", [&] { call(free_nid, moved); });
    const auto p = call(operator_new_nid, Heap::capacity);
    rejects("operator_new_exhausted", [&] { call(operator_new_nid, 1); });
    check(!call(malloc_nid, 1) && call(operator_delete_nid, p) == 77, "new/delete arena");
    if (session.scoped) {
        const auto head = call(calloc_nid, 1, 1);
        const auto slot = binding(memalign_nid, true).value;
        check(slot % 16 == 0 && registry.contains(slot) && !registry.independent(slot), "memalign slot");
        for (unsigned type : {1, 6}) {
            auto eager = binding(memalign_nid, true);
            eager.type = type;
            check(registry.resolve(eager, slot).has_value(), "eager memalign");
        }
        check(!call(memalign_nid, UINT64_MAX, 1) && !call(memalign_nid, 32, UINT64_MAX),
              "memalign overflow");
        check(registry.invoke(slot, memory, {.rdi = 4096, .rsi = 33}) == head + 4096 &&
              !heap.owns(head + 4096), "aborted memalign");
        const auto block = call(memalign_nid, 4096, 33);
        check(block == head + 4096 && heap.owns(block, 33) && !heap.contains(block, 34),
              "memalign argument order or extent");
        rejects("invalid_aligned_delete", [&] { call(aligned_delete_nid, block, 4096); });
        check(call(free_nid, block) == 77 && !heap.owns(block), "memalign release");
        for (auto [request, offset] : {std::pair{0, 32}, std::pair{33, 64}}) {
            const auto empty = call(memalign_nid, request, 0);
            check(empty == head + offset && heap.owns(empty, 0), "default alignment rounding");
            call(free_nid, empty);
        }
        const auto aligned = call(aligned_new_nid, 33, 256);
        check(!memory.bytes[0] && aligned == head + 256 && heap.owns(aligned, 33), "aligned new");
        const auto gap = call(array_new_nid, 240);
        check(gap == head + 16 && heap.owns(gap, 240), "lost alignment gap");
        rejects("invalid_aligned_delete", [&] { call(aligned_delete_nid, aligned, 128); });
        rejects("invalid_heap_realloc", [&] { call(realloc_nid, aligned, 12); });
        rejects("invalid_heap_free", [&] { call(free_nid, aligned); });
        check(call(sized_aligned_delete_nid, aligned, 33, 256) == 77 &&
              call(array_delete_nid, gap) == 77 && call(free_nid, head) == 77 &&
              heap.candidate(Heap::capacity) == Heap::base, "aligned release coalescing");
    }
    memory.bytes = before;
}

void invalid_bindings(Session& session) {
    const auto valid = binding(services::rand_nid);
    const auto pc = valid.value;
    check(!session.registry.resolve(valid, pc + 1), "wrong trap");
    for (unsigned type : {1, 6, 7}) {
        auto scoped = valid;
        scoped.type = type;
        scoped.symbol = scoped.required.identifier = scoped.selected->identity.identifier =
            std::string(services::rand_nid) + "#a#-";
        check(session.registry.resolve(scoped, pc).has_value() && !services::rand_binding(scoped, pc),
              "scoped local IDs changed staged qualification");
    }
    auto reject = [&](auto mutate) {
        auto b = valid;
        mutate(b);
        check(!session.registry.resolve(b, pc), "invalid binding resolved");
    };
    reject([](auto& b) { b.symbol = b.required.identifier = b.selected->identity.identifier = "AAAAAAAAAAA#A#B"; });
    reject([](auto& b) { b.required.module = b.selected->identity.module = "libkernel.prx"; });
    reject([](auto& b) { b.selected->identity.version = "257/2"; });
    reject([](auto& b) { b.required.abi = 0; });
    reject([](auto& b) { b.selected.reset(); });
    reject([](auto& b) { ++b.selected->address; });
    reject([](auto& b) { b.deferred = true; });
    reject([](auto& b) { b.type = 8; });
    reject([](auto& b) { b.selected->source = loader::ProviderSource::guest; });
    reject([](auto& b) { b.required.kind = b.selected->identity.kind = loader::SymbolKind::data; });
    reject([](auto& b) { b.addend = 1; });
    reject([](auto& b) { b.decision = loader::BindingDecision::rejected; });
}
}

int main() {
    using namespace services;
    Session first, other(true);
    for (auto* session : {&first, &other}) {
        file_bindings(*session);
        allocations(*session);
        for (size_t i = 0; i < agc_sizes.size(); ++i) {
            const cpu::Registers args{.rdi = 1};
            check(session->call(agc_sizes[i].nid, args) == agc_size(i, args), "wrong AGC size handler");
        }
        const auto query = binding(ngs2_query_nid, session->scoped).value;
        const auto create = binding(ngs2_create_nid, session->scoped).value;
        const auto render = binding(ngs2_system_render_nid, session->scoped).value;
        auto& registry = session->registry;
        const auto sleep = binding(runtime::scoped_usleep_nid, session->scoped).value;
        const auto queue = binding(scoped_equeue_nids.back(), session->scoped).value;
        check(!registry.contains(sleep) && !registry.contains(queue) &&
              registry.wait(sleep) == runtime::KernelWait::sleep &&
              registry.wait(queue) == runtime::KernelWait::queue, "ordered kernel waits");
        check(!registry.contains(query) && !registry.contains(render) &&
              registry.audio(query) && registry.audio(query)->continuation() &&
              registry.audio(create) && !registry.audio(create)->continuation() &&
              registry.audio(render) && registry.audio(render)->service == runtime::Service::audio_render,
              "audio registration or ordering changed");
        Ngs2 system;
        DirectMemory mappings;
        check(!registry.audio(query)->invoke(system, true, session->memory, {.rsi=8}, mappings),
              "audio query failed");
        rejects("ngs2_module_not_loaded", [&] {
            registry.audio(render)->invoke(system, false, session->memory, {}, mappings);
        });
        session->memory = {};
        struct Site { uint64_t trap_pc; };
        const auto clock = binding(counter_nid, session->scoped).value;
        const auto hide = binding(hide_splash_nid, session->scoped).value;
        std::array sites{Site{hide}, Site{clock}, Site{sleep}, Site{clock}};
        check(session->registry.select(sites.begin(), sites.end(), clock) &&
              sites.front().trap_pc == clock && sites[1].trap_pc == hide &&
              !session->registry.select(sites.begin() + 1, sites.end(), clock),
              "launch selection crossed a service boundary");
        auto& data = session->memory.bytes;
        data[4] = 'a';
        data[8] = 'b';
        check(session->call(strcmp_nid, {.rdi=4, .rsi=8}) == UINT32_MAX, "strcmp result width");
        check(session->call(strlcpy_nid, {.rdi=16, .rsi=4, .rdx=2}) == 1 && data[16] == 'a',
              "strlcpy output");
        check(session->call(wcscpy_nid, {.rdi=32, .rsi=8}) == 32 && data[32] == 'b',
              "wcscpy return pointer");
        check(session->call(swprintf_nid, {.rdi=48, .rsi=4, .rdx=32}) == 1 && data[48] == 'b',
              "swprintf length");
    }
    invalid_bindings(first);
    // Simulate a rejected guest return. The next call must see the original state.
    first.registry.invoke(binding(hide_splash_nid).value, first.memory, {});
    rejects("unknown_service_handler", [&] { first.registry.invoke(0, first.memory, {}); });
    first.registry.commit();
    check(!first.system.splash_hidden(), "unverified return hid splash");
    first.registry.invoke(binding(rand_nid).value, first.memory, {});

    // Read before seeding, hide before querying status and read ticks before frequency.
    const auto initial = first.call(rand_nid);
    check(initial == 0x1851f42d && !first.call(hide_splash_nid), "default random or splash result");
    const auto ticks = first.call(counter_nid);
    check(ticks > UINT32_MAX && first.call(counter_frequency_nid) == Counter::frequency() &&
          first.call(counter_nid) >= ticks, "truncated or regressing counter");
    constexpr uint64_t marker = 0xdeadbeef12345678ULL;
    check(first.call(srand_nid, {.rax=marker, .rdi=0xffffffff00000000ULL}) == marker &&
          first.call(rand_nid) == 0 && first.call(rand_nid) == initial, "srand argument width or void return");
    check(first.system.splash_hidden() && !other.system.splash_hidden() && other.call(rand_nid) == initial,
          "session state leaked");

    auto& bytes = first.memory.bytes;
    bytes.fill(0xaa);
    const auto before = bytes;
    rejects("system_status_unwritable", [&] { first.call(system_status_nid, {.rdi=12}); });
    check(bytes == before && !first.call(system_status_nid, {.rdi=4}), "status retry");
    auto expected = before;
    std::fill_n(expected.begin() + 4, 136, 0);
    check(bytes == expected, "status output extent");

    check(first.call(game_intent_nid) == 0x80553804ULL, "intent error was not zero extended");
    rejects("game_intent_unreadable", [&] { first.call(game_intent_nid, {.rdi=112}); });
    auto initialize = [&] { return first.call(game_intent_nid, {.rdi=8}); };
    rejects("unsupported_game_intent_parameters", initialize);
    check(!first.intent.is_initialized() && bytes == expected, "failed intent changed state");
    bytes[8] = 40;
    check(!initialize() && first.intent.is_initialized() && !other.intent.is_initialized(), "intent retry");
    rejects("game_intent_already_initialized", initialize);
    check(first.intent.is_initialized(), "duplicate intent cleared session");

    // Each catalog must read the active guest's TCB on every call. Use the
    // returned identity to switch the same session's pthread key storage.
    constexpr uint64_t parent = 64, worker = 96;
    for (auto* session : {&first, &other}) {
        auto& memory = session->memory;
        auto put = [&](uint64_t at, uint64_t value) {
            check(memory.write(at, std::bit_cast<std::array<uint8_t, 8>>(value)) == cpu::CopyResult::ok,
                  "TLS fixture write");
        };
        auto self = [&](uint64_t fs) { return session->call(thread_id_nid, {.fs = fs}); };
        put(parent, parent);
        put(worker, worker);
        check(self(parent) == parent && self(worker) == worker, "guest thread identity");
        FallbackKernel kernel(nullptr, self(parent));
        kernel.register_thread(self(worker));
        check(!kernel.posix_key(scoped_posix_key_nids[0], memory, {.rdi = 32}) &&
              !kernel.posix_key(scoped_posix_key_nids[3], memory, {.rdi = 1, .rsi = marker}), "parent TLS");
        kernel.select_thread(self(worker));
        check(!kernel.dispatch(fallback_kernel_nids[6], memory, {.rdi = 1}) &&
              !kernel.dispatch(fallback_kernel_nids[7], memory, {.rdi = 1, .rsi = worker}), "worker TLS");
        kernel.select_thread(self(parent));
        check(kernel.posix_key(scoped_posix_key_nids[2], memory, {.rdi = 1}) == marker, "worker changed parent TLS");
        put(worker, parent);
        put(113, 113);
        const auto saved = memory.bytes;
        for (uint64_t fs : std::array<uint64_t, 5>{0, worker, 113, memory.bytes.size(), UINT64_MAX})
            rejects("invalid_thread_self", [&] { self(fs); });
        check(memory.bytes == saved && self(parent) == parent, "rejected TLS lookup changed state");
    }
    check(other.memory.write(worker, std::bit_cast<std::array<uint8_t, 8>>(worker)) == cpu::CopyResult::ok &&
          other.call(thread_id_nid, {.fs = worker}) == worker, "other session TLS recovery");
    rejects("invalid_thread_self", [&] { first.call(thread_id_nid, {.fs = worker}); });
}
