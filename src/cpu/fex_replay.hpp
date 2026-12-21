// Included inside unicorn.cpp's private namespace in diagnostic builds only.
// A single owner copies guest state into private engines. No disk snapshot,
// raw context pointer transfer, guest addresses or code in the report.
class FexReplay {
    using Bytes = std::array<uint8_t, 4096>;
    struct Page { unsigned flags; Bytes bytes; };
    using Pages = std::map<uint64_t, Page>;
    static constexpr int ids[]{
        UC_X86_REG_RAX, UC_X86_REG_RBX, UC_X86_REG_RCX, UC_X86_REG_RDX,
        UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
        UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
        UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15,
        UC_X86_REG_FS_BASE, UC_X86_REG_GS_BASE, UC_X86_REG_EFLAGS, UC_X86_REG_MXCSR,
        UC_X86_REG_RIP
    };
    using Registers = std::array<std::array<uint64_t, 4>, std::size(ids) + 16>;
    static int reg(size_t i) {
        return i < std::size(ids) ? ids[i] : UC_X86_REG_YMM0 + int(i - std::size(ids));
    }
    static Registers snapshot(CheckedEngine& e, unsigned thread) {
        Registers values{};
        auto* context = e.threads.at(thread).saved.get();
        for (size_t i = 0; i < values.size(); ++i)
            e.read_register(context, reg(i), values[i].data());
        return values;
    }
    static void restore(CheckedEngine& e, unsigned thread, const Registers& values) {
        auto* context = e.threads.at(thread).saved.get();
        e.spill_resident();
        // Reset unobserved engine state too. This is a GPR/AVX diagnostic,
        // not a snapshot of x87, device state or the guest OS.
        check(uc_context_restore(e.engine.get(), e.initial.get()));
        check(uc_context_save(e.engine.get(), context));
        for (size_t i = 0; i < values.size(); ++i) {
            auto value = values[i];
            e.write_register(context, reg(i), value.data());
        }
    }

    // Resolve only a complete ordinary page. Never probe the live engine's
    // MMIO, partial tail, pending GPU writes or executable writable mappings.
    static bool add_page(FexMemory& source, Pages& pages, uint64_t address) {
        const auto base = address & ~uint64_t{4095};
        if (pages.contains(base) || pages.size() >= 32) return false;
        const auto* p = source.lookup(base, 4096, 4);
        if (!p) return false;
        const bool x = source.lookup(base, 4096, 1);
        if (x && !source.immutable(base, 4096)) return false;
        auto& page = pages[base];
        page.flags = x ? 5 : source.lookup(base, 4096, 2) ? 6 : 4;
        std::copy_n(p, page.bytes.size(), page.bytes.begin());
        return true;
    }
    static void install(CheckedEngine& e, const Pages& pages) {
        for (const auto& [address, page] : pages) {
            e.map(address, page.bytes.size(), page.flags);
            e.write(address, page.bytes);
        }
    }
    static void reset(CheckedEngine& e, const Pages& pages) {
        for (const auto& [address, page] : pages)
            if (page.flags == 6) e.write(address, page.bytes);
    }

    static bool measure(CheckedEngine& source, unsigned thread, uint64_t pc, uint64_t budget,
                        uint64_t stop, uint64_t weight) {
        const auto service = source.threads.at(thread).service_stop;
        const auto state = snapshot(source, thread);
        Pages pages;
        auto& memory = *source.shared_memory;
        if (!add_page(memory, pages, pc) || !memory.immutable(pc, 1)) return false;
        if (service && !memory.immutable(service, 1)) return false;
        if (service && !pages.contains(service & ~uint64_t{4095}) &&
            !add_page(memory, pages, service)) return false;
        Unicorn ref;
        enable_arm64_batches(ref);
        enable_native_blocks(ref);
        ref.enable_native_instruction_guard();
        install(ref, pages);
        const auto a = ref.create({});
        ref.set_service_stop(a, service);
        auto execute = [&](CheckedEngine& e, unsigned id, uint64_t& ns) {
            reset(e, pages);
            restore(e, id, state);
            const auto start = Clock::now();
            auto out = e.run(id, budget, start + std::chrono::seconds(1), stop);
            ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
            return out;
        };
        uint64_t ns{};
        for (;;) {
            const auto out = execute(ref, a, ns);
            if (out.reason == Reason::budget) break;
            if (out.reason != Reason::fault || !out.fault_address ||
                !add_page(memory, pages, *out.fault_address)) return false;
            const auto base = *out.fault_address & ~uint64_t{4095};
            ref.map(base, 4096, pages.at(base).flags);
            ref.write(base, pages.at(base).bytes);
        }
        auto owner = fexcore();
        auto& trial = dynamic_cast<CheckedEngine&>(*owner);
        trial.enable_native_instruction_guard();
        install(trial, pages);
        const auto b = trial.create({});
        trial.set_service_stop(b, service);
        constexpr size_t samples = 21;
        std::array<uint64_t, samples> base{}, candidate{};
        for (size_t i = 0; i <= samples; ++i) {
            uint64_t t0{}, t1{};
            auto check = [&](CheckedEngine& e, unsigned id, uint64_t& time) {
                return execute(e, id, time).reason == Reason::budget && e.remaining == 0;
            };
            bool ran = (i & 1) ? check(ref, a, t0) && check(trial, b, t1)
                               : check(trial, b, t1) && check(ref, a, t0);
            if (!ran || snapshot(ref, a) != snapshot(trial, b)) return false;
            Bytes x{}, y{};
            for (const auto& [address, page] : pages) {
                if (page.flags != 6) continue;
                ref.read(address, x);
                trial.read(address, y);
                if (x != y) return false;
            }
            if (i) { base[i - 1] = t0; candidate[i - 1] = t1; }
        }
        std::sort(base.begin(), base.end());
        std::sort(candidate.begin(), candidate.end());
        std::fprintf(stderr, "FEX_REPLAY status=matched weight=%llu instructions=%llu pages=%zu "
            "samples=%zu unicorn_median_ns=%llu fex_median_ns=%llu\n",
            weight, budget, pages.size(), samples, base[samples/2], candidate[samples/2]);
        return true;
    }
    uint64_t after{}, frame{}, target{}, weight{};
    bool done{};
    std::map<uint64_t, uint64_t> heavy;
public:
    FexReplay() {
        std::fprintf(stderr, "FEX_REPLAY status=diagnostic_build\n");
        if (auto* s = std::getenv("PS5_FEX_REPLAY_AFTER")) after = std::strtoull(s, nullptr, 10);
    }
    void boundary(uint64_t sequence) {
        frame = sequence;
        if (after && frame == after + 1) {
            for (const auto& [pc, count] : heavy)
                if (count > weight) { target = pc; weight = count; }
            if (!weight) std::fprintf(stderr, "FEX_REPLAY status=no_budget_region\n");
        }
    }
    uint64_t before(CheckedEngine& e, unsigned thread, uint64_t budget, uint64_t stop) {
        if (!after || done || !e.shared_memory || e.retire || e.gpu_failure || budget < 64 ||
            (frame != after && frame != after + 1)) return 0;
        uint64_t pc{};
        e.read_register(e.threads.at(thread).saved.get(), UC_X86_REG_RIP, &pc);
        if (frame == after + 1 && weight && pc == target) {
            done = true;
            if (!measure(e, thread, pc, std::min<uint64_t>(budget, 1024), stop, weight))
                std::fprintf(stderr, "FEX_REPLAY status=rejected\n");
        }
        return pc;
    }
    void finish(uint64_t pc, Reason reason, uint64_t budget) {
        if (pc && frame == after && reason == Reason::budget) heavy[pc] += budget;
    }
};
