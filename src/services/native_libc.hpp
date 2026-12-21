#pragma once

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

namespace ps5::services {
// NIDs from claimore22/ps5rs 6122a08e, data/stubs/by_library/libc.txt.
// SysV signatures from boykopovar/AnyPS5 7251c7a8, core/libs/prx/libc/
// include/Api.hpp and src/FileAndHeap.cpp (fclose, fread, ftell).
inline constexpr std::string_view fclose_nid = "uodLYyUip20";
inline constexpr std::string_view fread_nid = "lbB+UlZqVG0";
inline constexpr std::string_view ftell_nid = "Qazy8LmXTvw";
inline constexpr std::string_view pure_virtual_nid = "zr094EQ39Ww";
inline constexpr std::string_view doraise_nid = "tyHd3P7oDrU";
inline constexpr std::string_view gxx_personality_nid = "XwLA5cTHjt4";
inline constexpr std::string_view longjmp_nid = "lKEN2IebgJ0";
inline constexpr std::array native_libc_nids{fclose_nid, fread_nid, ftell_nid};

// AnyPS5 src/exception/Runtime.cpp:697, StandardExceptions.cpp:429,
// Personality.cpp:4 and src/JumpBuffer.cpp:108.
// These are callable addresses for diagnostic stops only. In particular,
// personality normally returns an unwind decision, which we cannot supply.
enum class NativeLibcTerminal { pure_virtual, doraise, personality, jump };
struct NativeLibcTrap {
    NativeLibcTerminal operation;
    std::string_view nid;
    const char* reason;
    static constexpr auto kind = loader::SymbolKind::function;
};
inline constexpr std::array native_libc_terminals{
    NativeLibcTrap{NativeLibcTerminal::pure_virtual, pure_virtual_nid, "unsupported_libc_cxa_pure_virtual"},
    NativeLibcTrap{NativeLibcTerminal::doraise, doraise_nid, "unsupported_libc_exception_doraise"},
    NativeLibcTrap{NativeLibcTerminal::personality, gxx_personality_nid, "unsupported_libc_gxx_personality_v0"},
    NativeLibcTrap{NativeLibcTerminal::jump, longjmp_nid, "unsupported_libc_longjmp"},
};

// One instance per session. The owner supplies immutable binary streams and
// opaque guest FILE* tokens. Closed tokens remain retired until session end.
class NativeLibc {
    struct Stream {
        std::vector<uint8_t> bytes;
        size_t position{};
        bool closed{};
        // The quota charge survives a restore even if vector capacity changes.
        size_t charged{};
    };
    std::map<uint64_t, Stream> streams;
    size_t resident{};

    Stream& lookup(uint64_t token) {
        auto it = streams.find(token);
        if (it == streams.end() || it->second.closed)
            throw std::runtime_error("native_libc_invalid_stream");
        return it->second;
    }

    uint64_t read(cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto size = r.rsi, count = r.rdx;
        if (!size || !count) return 0;
        constexpr uint64_t max_request = 1u << 20;
        if (count > max_request / size) throw std::runtime_error("native_libc_fread_limit");
        const auto request = size * count;
        if (!r.rdi || r.rdi > UINT64_MAX - request)
            throw std::runtime_error("native_libc_invalid_destination");
        auto& stream = lookup(r.rcx);
        const auto remaining = std::span<const uint8_t>(stream.bytes).subspan(stream.position);
        const auto bytes = remaining.first(std::min<size_t>(remaining.size(), request));
        if (!bytes.empty() && memory.write(r.rdi, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("native_libc_fread_write_denied");
        // A final partial element advances the stream but is not counted.
        stream.position += bytes.size();
        return bytes.size() / size;
    }

public:
    template<class A> void checkpoint(A& ar) {
        ar(streams);
        if (!ar.loading()) return;
        resident = 0;
        for (const auto& [token, stream] : streams) {
            if (!token || stream.position > stream.bytes.size() || stream.charged < stream.bytes.size() ||
                stream.charged > (64u << 20) - resident)
                throw std::runtime_error("checkpoint_libc_stream");
            resident += stream.charged;
        }
    }

    void preopen(uint64_t token, std::vector<uint8_t> bytes) {
        constexpr size_t budget = 64u << 20;
        if (!token || streams.contains(token)) throw std::invalid_argument("native_libc_invalid_token");
        if (streams.size() >= 128 || bytes.capacity() > budget - resident)
            throw std::runtime_error("native_libc_stream_limit");
        const auto size = bytes.capacity();
        streams.emplace(token, Stream{std::move(bytes), 0, false, size});
        resident += size;
    }

    // Caller qualifies the libc binding before passing its bare NID. Return
    // the guest RAX value only for completed operations. Fail closed on calls
    // that would need errno, a guest exception unwinder or saved CPU context.
    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        if (nid == fread_nid) return read(memory, r);
        if (nid == ftell_nid) return lookup(r.rdi).position;
        if (nid == fclose_nid) {
            auto& stream = lookup(r.rdi);
            resident -= stream.charged;
            stream = Stream{{}, 0, true};
            return 0;
        }
        for (const auto& trap : native_libc_terminals)
            if (nid == trap.nid) throw std::runtime_error(trap.reason);
        throw std::runtime_error("unsupported_native_libc");
    }
};
}
