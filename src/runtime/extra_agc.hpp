#pragma once
#include "runtime/agc_queue.hpp"
#include <stdexcept>
#include <string_view>

namespace ps5::runtime {
// ps5rs 6122a08e libSceAgc NIDs. AnyPS5 7251c7a8 libSceAgc:
// Patch/{WaitRegMem,Jump,Branch}, Command/{Memory,Packet}, DcbState/{Workload,
// Marker}, DcbDraw/IndexBuffer, Acb/Control, Misc/{Debug,Semaphore,PacketInfo}.
inline constexpr std::array<std::string_view, 29> extra_agc_nids{
    "eAy8eGNsCuU", "y5K5tPktiL8", // WRITE_DATA cache policy
    "tmy-+rBpspY", "EJBA4dbmvfg", "d4NZIlguzv0", // destination and async address
    "n485EBnIWmk", "7nOoijNPvEU", // WAIT_REG_MEM comparison and reference
    "Ikfdt-rIqCE", "7Wa3aeJgeVU", "rP5xLdOf26k", // jump, then, else (_0300)
    "W0WEyog0f74", "s+VGAMDQ0AQ", // acquire engine, data payload range
    "N7M3+N-sBCw", "8Kly1JrJUlw", "BYcSvEsINWU", "pxx-GoOSdw4", // push/set span
    "LFSPFmGc9Hg", "rVOmPz2RBlg", // active
    "hEK26Wdny6s", "opR1JeJZCBU", // complete
    "FneFypEDRgY", "FcgdDM3MB+k", // inactive
    "-KRzWekV120", "GPbUp9jXQa8", // index size, wait until safe
    "RTpj-tIlvZc", "SwI6QxqwAC0", "T6xuVw0KUJo", // instrumentation, debug
    "OQTgEXyihvA", "hFQ9pUxoLQ4" // AMM semaphore memory and label
};

class ExtraAgc {
    uint32_t instrumentation_{}, last_debug_id_{};
    uint64_t semaphore_base_{}, semaphore_bytes_{};

    static void check(bool ok) {
        if (!ok) throw std::runtime_error("invalid_extra_agc_argument");
    }
    template<class T>
    static T read(cpu::GuestMemory& mem, uint64_t addr) {
        std::array<uint8_t, sizeof(T)> data{};
        check(addr && addr <= UINT64_MAX - sizeof(T) && mem.read(addr, data) == cpu::CopyResult::ok);
        return std::bit_cast<T>(data);
    }
    template<class T>
    static void write(cpu::GuestMemory& mem, uint64_t addr, const T& value) {
        check(addr && addr <= UINT64_MAX - sizeof(T) &&
              mem.write(addr, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value)) == cpu::CopyResult::ok);
    }

    static uint64_t patch(cpu::GuestMemory& mem, std::string_view nid, const cpu::Registers& r) {
        const auto p = r.rdi;
        check(!(p & 3) && p <= UINT64_MAX - 64);
        const auto header = read<uint32_t>(mem, p);
        const auto arg = static_cast<uint8_t>(r.rsi);
        auto word = [&](unsigned i) { return read<uint32_t>(mem, p + i * 4); };
        if (nid == "W0WEyog0f74") {
            if ((header & 0xff00u) != 0x5800u) return 0x8a6c000cu;
            write(mem, p + 4, (word(1) & 0x7fffffffu) | (uint32_t(arg) << 31));
        } else if (nid == "Ikfdt-rIqCE" || nid == "7Wa3aeJgeVU" || nid == "rP5xLdOf26k") {
            const unsigned field = nid == "Ikfdt-rIqCE" ? 1 : nid == "7Wa3aeJgeVU" ? 8 : 11;
            // Patch/src/{Jump,Branch}.cpp: the _0300 exports insert a
            // cache policy before the address. Jump takes a full uint64_t,
            // while both branch arms take the low byte of the register.
            const auto policy = field == 1 ? r.rsi : uint64_t(arg);
            const auto address = r.rdx;
            const auto size = uint32_t(r.rcx);
            check(header == (field == 1 ? 0xc0023f00u : 0xc00c3f00u));
            check(policy <= 3 && address && !(address & 3) && size <= 0xfffff);
            const auto pos = p + field * 4;
            const auto prior = read<std::array<uint32_t, 3>>(mem, pos);
            const auto control = (prior[2] & ~((3u << 28) | 0xfffffu)) | (uint32_t(policy) << 28) | size;
            // This is one checked guest CPU write. GPU read-only command
            // storage remains read-only to the GPU. Never follow the target.
            write(mem, pos, std::array<uint32_t, 3>{uint32_t(address), uint32_t(address >> 32), control});
        } else if (nid == "n485EBnIWmk" || nid == "7nOoijNPvEU") {
            const auto flags = header & 4;
            check(header == (0xc0027900u | flags) && word(1) == 0x342);
            const auto tag = word(2) >> 16;
            check(tag == 0xc801 || tag == 0xc802);
            const auto end = tag == 0xc801 ? 11 : 13;
            check(word(4) == (end == 11 ? 0xc0053c00u : 0xc0079300u));
            check(word(end) == (0xc0017900u | flags) && word(end + 1) == 0x342 &&
                  word(end + 2) == 0xc8000000u);
            if (nid == "n485EBnIWmk") {
                check(arg <= 6);
                write(mem, p + 20, (word(5) & ~7u) | arg);
            } else write(mem, p + 32, uint32_t(r.rsi));
        } else {
            check((header & 0xff00u) == 0x3700u);
            if (nid == "d4NZIlguzv0") write(mem, p + 8, uint64_t(r.rsi));
            else if (nid == "eAy8eGNsCuU" || nid == "y5K5tPktiL8") {
                check(arg <= 3);
                write(mem, p + 4, (word(1) & ~(3u << 25)) | (uint32_t(arg) << 25));
            } else {
                const bool async = nid == "EJBA4dbmvfg";
                const auto old = word(1);
                check(arg <= (async ? 15 : 31) && (arg || !(old & (1u << 20))));
                const auto mask = async ? 0xf00u : 0x40000f00u;
                const auto dest = async ? uint32_t(arg) << 8 : ((arg & 1u) << 30) | ((arg & 30u) << 7);
                write(mem, p + 4, (old & ~mask) | dest);
            }
        }
        return 0;
    }

    static uint64_t workload(cpu::Engine& engine, const cpu::Registers& r, bool registered,
                             bool active, bool complete) {
        if (!r.rdi || !registered) return 0;
        const auto id = uint32_t(r.rdx);
        std::array<uint32_t, 18> packet{};
        packet[1] = uint32_t(r.rsi);
        const unsigned count = active ? 18 : complete ? 12 : 9;
        packet[0] = 0xc0001000u | ((count - 2u) << 16);
        if (active) {
            const auto n = uint32_t(r.rcx);
            if (!n || n > 63 || !r.rdx || r.rdx > UINT64_MAX - 4 * n) return 0;
            std::array<uint32_t, 63> ids{};
            if (engine.memory().read(r.rdx, {reinterpret_cast<uint8_t*>(ids.data()), n * 4}) != cpu::CopyResult::ok)
                return 0;
            uint64_t mask = 0;
            for (unsigned i = 0; i < n; ++i) {
                if (ids[i] > 63 || (mask & (uint64_t{1} << ids[i]))) return 0;
                mask |= uint64_t{1} << ids[i];
            }
            packet[2] = uint32_t(mask);
            packet[3] = uint32_t(mask >> 32);
        } else if (complete) {
            if (id > 63) return 0;
            const auto clear = ~(uint64_t{1} << id);
            packet[2] = id;
            packet[3] = uint32_t(clear);
            packet[4] = uint32_t(clear >> 32);
        }
        return append_agc_packet(engine, r.rdi, std::span(packet).first(count), 0);
    }

public:
    template<class A> void checkpoint(A& ar) { ar(instrumentation_, semaphore_base_, semaphore_bytes_, last_debug_id_); }

    uint32_t last_debug_id() const { return last_debug_id_; }

    uint64_t call(std::string_view nid, cpu::Engine& engine, const cpu::Registers& r,
                  bool workload_registered, bool video_registered) {
        auto& mem = engine.memory();
        const auto p = r.rdi, addr = r.rsi;
        const auto n = uint32_t(r.rdx);
        if (nid == "RTpj-tIlvZc") {
            instrumentation_ = uint32_t(p);
            return 0;
        }
        if (nid == "SwI6QxqwAC0") return instrumentation_;
        if (nid == "T6xuVw0KUJo") {
            // Misc/src/Debug.cpp reports a diagnostic, not a CPU exception.
            last_debug_id_ = uint32_t(p);
            return 0;
        }
        if (nid == "OQTgEXyihvA") {
            if (semaphore_bytes_) return 0x8a6c0048u;
            if ((p | addr) & 0x3fff) return 0x8a6c0002u;
            if (addr) {
                // Bound temporary storage before zeroing the entire region in one checked write.
                check(p && p <= UINT64_MAX - addr && addr <= (16u << 20));
                check(mem.write(p, std::vector<uint8_t>(addr)) == cpu::CopyResult::ok);
            }
            semaphore_base_ = p;
            semaphore_bytes_ = addr;
            return 0;
        }
        if (nid == "hFQ9pUxoLQ4") {
            if (!semaphore_bytes_) return 0x8a6c0049u;
            if (uint32_t(p) >= semaphore_bytes_ / 32) return 0x8a6c000bu;
            write(mem, addr, semaphore_base_ + uint64_t(uint32_t(p)) * 32);
            return 0;
        }
        if (nid == "s+VGAMDQ0AQ") {
            check(!(p & 7) && !(addr & 3) && addr <= UINT64_MAX - 8);
            const auto header = read<uint32_t>(mem, addr);
            const uint64_t bytes = (header >> 14) & 0xfffc;
            std::array<uint64_t, 2> range{};
            if (n) range = {addr + 8, bytes};
            else if (~header & 0x3fff0000u) range = {addr + 4, bytes + 4};
            write(mem, p, range);
            return 0;
        }
        if (nid == "-KRzWekV120")
            return append_agc_packet(engine, p, std::array{0xc0017a00u, 0x20000243u,
                0x400u | (uint32_t(addr) & 3u) | ((n & 3u) << 6)});
        if (nid == "GPbUp9jXQa8") {
            if (p && !video_registered) return 0;
            return append_agc_packet(engine, p, std::array{0xc0021018u, uint32_t(addr), n, 0u});
        }
        if (nid == "LFSPFmGc9Hg" || nid == "rVOmPz2RBlg")
            return workload(engine, r, workload_registered, true, false);
        if (nid == "hEK26Wdny6s" || nid == "opR1JeJZCBU")
            return workload(engine, r, workload_registered, false, true);
        if (nid == "FneFypEDRgY" || nid == "FcgdDM3MB+k")
            return workload(engine, r, workload_registered, false, false);
        const bool set = nid == "BYcSvEsINWU" || nid == "pxx-GoOSdw4";
        if (set || nid == "N7M3+N-sBCw" || nid == "8Kly1JrJUlw") {
            check(n < 65536 && (!n || (addr && addr <= UINT64_MAX - n)));
            const auto payload = n / 4 + 1;
            std::vector<uint32_t> packet(payload + (set ? 3 : 1));
            packet[0] = 0xc000102cu | ((payload - 1) << 16);
            if (n) check(mem.read(addr, {reinterpret_cast<uint8_t*>(packet.data() + 1), n}) == cpu::CopyResult::ok);
            if (set) packet[payload + 1] = 0xc0001030u;
            return append_agc_packet(engine, p, packet, 0);
        }
        for (auto patch_nid : std::span(extra_agc_nids).first<11>())
            if (nid == patch_nid) return patch(mem, nid, r);
        throw std::runtime_error("unknown_extra_agc_call");
    }
};
}
