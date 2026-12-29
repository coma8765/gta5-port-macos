#pragma once

bool cache_operation(std::string_view name) {
    return name.starts_with("clzero ") || name.starts_with("clflush ") || name.starts_with("clwb ");
}

// Exercise the first and last bytes of each native line. For SIB forms
// the nominal base can be unmapped while the final address is valid.
void seed_cache(const Op& op, Model& m, uc_engine* u, unsigned k) {
    const std::string_view name = op.name;
    if (!cache_operation(name) && !name.starts_with("prefetcht1 ")) return;
    const bool zero = name.starts_with("clzero ");
    const unsigned reg = zero ? 0 : 7;
    m.r[reg] = data + (k == 62 ? 4096 : 2*k) + (k & 1);
    if (zero && op.bytes[0] == 0x67) m.r[0] |= 1ULL << 32;
    if (name.find("r8*8") != name.npos) m.r[7] -= 8*m.r[8];
    m.readonly = k == 60;
    check(uc_reg_write(u,regs[reg],&m.r[reg]));
}

void check_cache(const Op& op, const Model& m, const State& before, Memory& mem, uint64_t pc, unsigned k) {
    const std::string_view name = op.name;
    if (name.starts_with("prefetcht1 ")) {
        if (!m.ok || !(before == m)) throw std::runtime_error(op.name);
        return;
    }
    if (!cache_operation(name)) return;
    const bool zero = name.starts_with("clzero ");
    const bool fault = k == 62 || (zero && k == 60);
    State expected = before;
    if (zero && !fault) std::memset(expected.bytes.data() + (k < 32 ? 0 : 64), 0, 64);
    if (m.ok == fault || !(expected == m)) throw std::runtime_error(op.name);

    // Re-decode a retry without a supplied length. Do not use privileged
    // Unicorn memory copies to simulate guest protection.
    if (k != 60 && k != 62) return;
    struct Denied {
        Memory& mem;
        CopyResult status;
        CopyResult fetch(uint64_t a, std::span<uint8_t> b) { return mem.fetch(a,b); }
        CopyResult probe_read(uint64_t, size_t n) {
            if (n != 1) throw std::runtime_error("cache probe width");
            return status;
        }
        CopyResult write(uint64_t, std::span<const uint8_t> bytes) {
            if (bytes.size() != 64) throw std::runtime_error("CLZERO width");
            for (const auto byte : bytes) if (byte) throw std::runtime_error("CLZERO payload");
            return status;
        }
    } denied{mem, k == 60 ? CopyResult::protected_access : CopyResult::unmapped};
    const auto step = cache_step(mem.u,denied,pc);
    const auto detail = zero ? (k == 60 ? "write_protected" : "write_unmapped")
                             : (k == 60 ? "read_protected" : "read_unmapped");
    const auto address = data + (k == 62 ? 4096 : zero ? 64 : 120);
    if (step.next || step.fault != address || !step.detail || std::strcmp(step.detail,detail))
        throw std::runtime_error(op.name);
}
