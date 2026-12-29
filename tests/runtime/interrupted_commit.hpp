#pragma once

// Inject one failure or cancellation during publication. The journal must restore
// both that surface and all preceding stores through the same guest API.
class InterruptedCommit final : public cpu::Engine {
    struct Memory final : cpu::GuestMemory {
        cpu::GuestMemory& guest;
        unsigned calls{}, fail_at;
        uint64_t failed_address{};
        std::stop_source* cancel{};
        Memory(cpu::GuestMemory& guest, unsigned fail_at) : guest(guest), fail_at(fail_at) {}
        cpu::CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
            return guest.read(address,bytes);
        }
        std::optional<bool> compare_snapshot(uint64_t address, std::span<const uint8_t> expected) override {
            std::vector<uint8_t> live(expected.size());
            if (read(address,live) != cpu::CopyResult::ok) return std::nullopt;
            return std::ranges::equal(live,expected);
        }
        cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
            if (++calls != fail_at) return guest.write(address,bytes);
            failed_address = address;
            if (cancel) {
                const auto status = guest.write(address,bytes);
                cancel->request_stop();
                return status;
            }
            check(guest.write(address,bytes.first(bytes.size()/2)) == cpu::CopyResult::ok);
            return cpu::CopyResult::protected_access;
        }
    } proxy;
    cpu::Engine& engine;
    uint64_t device;
public:
    explicit InterruptedCommit(cpu::Engine& engine, uint64_t device=0, unsigned fail_at=3)
        : proxy(engine.memory(),fail_at), engine(engine), device(device) {}
    InterruptedCommit(cpu::Engine& engine, std::stop_source& cancel, unsigned cancel_at)
        : InterruptedCommit(engine, 0, cancel_at) { proxy.cancel = &cancel; }
    unsigned calls() const { return proxy.calls; }
    uint64_t failed_address() const { return proxy.failed_address; }
    cpu::GuestMemory& memory() override { return proxy; }
    bool gpu_readable(uint64_t at, uint64_t n) const override { return engine.gpu_readable(at,n); }
    bool gpu_writable(uint64_t at, uint64_t n) const override { return engine.gpu_writable(at,n); }
    void map(uint64_t,uint64_t,unsigned) override { check(false); }
    void read(uint64_t at,std::span<uint8_t> bytes) override {
        check(device && at == device && bytes.size() == 65536);
        engine.read(at,bytes);
    }
    void write(uint64_t at,std::span<const uint8_t> bytes) override {
        check(device && at == device && bytes.size() == 65536);
        engine.write(at,bytes);
    }
    unsigned create(cpu::Registers) override { throw std::runtime_error("unexpected_create"); }
    void set_r11(unsigned,uint64_t) override { check(false); }
    cpu::Exit run(unsigned,uint64_t,std::chrono::steady_clock::time_point,uint64_t) override {
        throw std::runtime_error("unexpected_run");
    }
    bool began_execution() const override { return false; }
    void cancel() override { check(false); }
};
