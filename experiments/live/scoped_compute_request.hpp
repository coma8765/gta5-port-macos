#pragma once

#include "scoped_compute_queue.hpp"
#include <CommonCrypto/CommonDigest.h>

namespace ps5::runtime::live_profile {

// PS5C v1 wraps one disjoint PS5S. The digest covers the entire dispatch,
// including its queue/sequence, commands and ordered header/allocation pairs.
// It detects stale mixtures, not a malicious producer. No external lookups.
struct ScopedComputeRequest {
    ScopedComputeQueuePlan plan;
    std::map<uint64_t, std::vector<uint32_t>> programs;

    uint32_t users() const { return (plan.dispatch.resource2 >> 1) & 31u; }
    uint64_t pointer(size_t reg) const {
        const auto& user = plan.dispatch.user;
        if (reg % 2 || reg >= users() || reg + 1 >= users())
            throw std::runtime_error("missing_compute_user_pair");
        return user[reg] | (uint64_t(user[reg + 1]) << 32);
    }
    uint64_t caller() const { return uint64_t(plan.pair[1]) << 8 | uint64_t(plan.pair[3]) << 40; }

    static ScopedComputeRequest verify(const gpu::SubmissionCapture& packet) {
        ScopedComputeRequest result{plan_scoped_compute_queue(packet), {}};
        const auto& ranges = packet.resources;
        if (!packet.vertex.words.empty() || !packet.fragment.words.empty() ||
            ranges.empty() || ranges.size() % 2 || ranges.size() > 2 + result.users())
            throw std::runtime_error("invalid_compute_resources");
        for (size_t i = 0; i < ranges.size(); i += 2) {
            const auto& header = ranges[i];
            const auto& code = ranges[i + 1];
            if (header.bytes.size() < 96 || header.bytes.size() % 8 || header.address % 8 || header.bytes[90] ||
                header.address > (1ull << 48) - header.bytes.size() ||
                !code.address || code.address % 256 || code.bytes.size() % 4 ||
                code.bytes.size() > 65536 || code.address > (1ull << 48) - code.bytes.size())
                throw std::runtime_error("invalid_compute_extent");
            auto field = [&](size_t pos, auto value) {
                std::memcpy(&value, header.bytes.data() + pos, sizeof(value));
                return value;
            };
            const auto table = field(32, uint64_t{});
            const size_t bytes = header.bytes[92] * 8u;
            if (!scoped_shader_table(header, table, bytes) || field(16, uint64_t{}) != code.address ||
                field(68, uint32_t{}) != code.bytes.size())
                throw std::runtime_error("incomplete_compute_allocation");
            bool found = false;
            for (size_t j = 0; j < bytes; j += 8) {
                const auto at = table - header.address + j;
                const auto reg = field(at, 0u);
                if (reg != 0x20c && reg != 0x20d) continue;
                if (found || reg != 0x20c || j + 16 > bytes || field(at + 8, 0u) != 0x20d ||
                    field(at + 4, 0u) != uint32_t(code.address >> 8) ||
                    field(at + 12, 0u) != code.address >> 40)
                    throw std::runtime_error("invalid_compute_program_pair");
                found = true;
                j += 8;
            }
            if (!found || (!i && result.caller() != code.address))
                throw std::runtime_error("wrong_compute_program");
            if (i) {
                bool bound = false;
                for (unsigned r = 0; r + 1 < result.users(); r += 2)
                    bound |= result.pointer(r) == code.address;
                if (!bound) throw std::runtime_error("unbound_compute_target");
            }
            for (const auto& step : result.plan.effects) {
                if (step.kind != SyncStep::wait && step.kind != SyncStep::release) continue;
                for (auto resource : {&header, &code})
                    if (step.address < resource->address + resource->bytes.size() &&
                        resource->address < step.address + 8)
                        throw std::runtime_error("aliased_compute_resource");
            }
            auto& words = result.programs[code.address];
            words.resize(code.bytes.size() / 4);
            std::memcpy(words.data(), code.bytes.data(), code.bytes.size());
        }
        return result;
    }

    static constexpr size_t prefix = 8 + CC_SHA256_DIGEST_LENGTH;
    static std::vector<uint8_t> encode(const gpu::SubmissionCapture& packet) {
        (void)verify(packet);
        auto bytes = gpu::encode_submission(packet);
        bytes.insert(bytes.begin(), prefix, 0);
        std::memcpy(bytes.data(), "PS5C\1\0\0\0", 8);
        CC_SHA256(bytes.data() + prefix, CC_LONG(bytes.size() - prefix), bytes.data() + 8);
        return bytes;
    }

    static ScopedComputeRequest decode(std::span<const uint8_t> bytes) {
        if (bytes.size() <= prefix || bytes.size() > prefix + gpu::max_submission_bytes ||
            std::memcmp(bytes.data(), "PS5C\1\0\0\0", 8))
            throw std::runtime_error("invalid_compute_request");
        const auto body = bytes.subspan(prefix);
        std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest;
        CC_SHA256(body.data(), CC_LONG(body.size()), digest.data());
        if (!std::equal(digest.begin(), digest.end(), bytes.begin() + 8))
            throw std::runtime_error("stale_compute_request");
        return verify(gpu::decode_submission(body));
    }
};
}
