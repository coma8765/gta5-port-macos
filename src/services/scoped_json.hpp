#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
inline constexpr auto json_legacy_nid = "Cxwy7wHq4J0";
// ps5rs data/stubs/by_library/libSceJson2.txt, lifecycle imports only.
inline constexpr std::array<std::string_view, 9> scoped_json_nids{
    "-hJRce8wn1U", "OcAgPxcq5Vk", "WSOuge5IsCg", "I2QC8PYhJWY", "Eu95jmqn5Rw",
    "cK6bYHf-Q5E", "RujUxbr3haM", "IXW-z8pggfg", "PR5k1penBLM"
};

// ABI reference: AnyPS5 7251c7a8 libSceJson2/{include/Api.hpp,Export.cpp}.
// The live callback bridge separately owns legacy default objects and
// mutexes. Both initialization ABIs share the session and guest flags.
class ScopedJson {
    friend struct Batch3;
    struct Parameters {
        uint64_t allocator{}, user_data{}, file_buffer_size{};
        uint32_t float_format = 2;
        std::array<uint32_t, 3> reserved{};
    };
    static_assert(sizeof(Parameters) == 0x28 && offsetof(Parameters, float_format) == 0x18);
    static_assert(std::endian::native == std::endian::little);
    static constexpr uint32_t not_initialized = 0x80848110u, already_initialized = 0x80848111u,
                              invalid_argument = 0x80848120u;
    bool initialized{};

    template<class T>
    static T load(cpu::GuestMemory& memory, uint64_t address) {
        std::array<uint8_t, sizeof(T)> bytes{};
        if (!address || address > UINT64_MAX - (sizeof(T) - 1) ||
            memory.read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_json_memory");
        return std::bit_cast<T>(bytes);
    }

    template<class T>
    static void store(cpu::GuestMemory& memory, uint64_t address, T value) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(T)>>(value);
        if (!address || address > UINT64_MAX - (sizeof(T) - 1) ||
            memory.write(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_json_memory");
    }

public:
    template<class A> void checkpoint(A& ar) { ar(initialized); }

    uint32_t legacy_status(cpu::GuestMemory& memory, const cpu::Registers& r) const {
        if (initialized || load<uint8_t>(memory, r.rdi)) return already_initialized;
        if (!r.rsi) return invalid_argument;
        return load<uint64_t>(memory, r.rsi) ? 0 : 0x80848102;
    }
    bool owns(cpu::GuestMemory& memory, uint64_t self) const {
        return initialized && load<uint8_t>(memory, self);
    }
    void publish_legacy(cpu::GuestMemory& memory, uint64_t self, bool ready) {
        if (initialized == ready || bool(load<uint8_t>(memory, self)) == ready)
            throw std::runtime_error("changed_json_initializer");
        store(memory, self, uint8_t(ready));
        initialized = ready;
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                      uint64_t allocator_vptr) {
        const auto& [allocator_ctor, allocator_dtor, params_ctor, set_allocator, set_size,
                     init_ctor, init_dtor, initialize, terminate] = scoped_json_nids;
        if (nid == allocator_ctor) {
            if (!allocator_vptr) throw std::runtime_error("invalid_json_memory");
            store(memory, r.rdi, allocator_vptr);
        } else if (nid == allocator_dtor) {
            return 0;
        } else if (nid == params_ctor) {
            store(memory, r.rdi, Parameters{});
        } else if (nid == set_allocator || nid == set_size) {
            auto params = load<Parameters>(memory, r.rdi);
            if (nid == set_allocator) {
                params.allocator = r.rsi;
                params.user_data = r.rdx;
            } else {
                params.file_buffer_size = r.rsi;
            }
            store(memory, r.rdi, params);
        } else if (nid == init_ctor) {
            store(memory, r.rdi, uint8_t{0});
        } else if (nid == initialize) {
            if (initialized || load<uint8_t>(memory, r.rdi)) return already_initialized;
            if (!r.rsi) return invalid_argument;
            const auto params = load<Parameters>(memory, r.rsi);
            if (!params.allocator || params.float_format > 2 || !load<uint64_t>(memory, params.allocator))
                return invalid_argument;
            store(memory, r.rdi, uint8_t{1});
            initialized = true;
        } else if (nid == terminate || nid == init_dtor) {
            if (!initialized || !load<uint8_t>(memory, r.rdi))
                return nid == terminate ? not_initialized : 0;
            store(memory, r.rdi, uint8_t{0});
            initialized = false;
        } else {
            throw std::runtime_error("unsupported_json_call");
        }
        return 0;
    }
};
} // namespace ps5::services
