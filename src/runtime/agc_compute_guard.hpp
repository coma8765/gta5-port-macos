#pragma once
#include "ps5/cpu.hpp"
#include "agc_static_sample_copy.hpp"
#include "services/shader.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <optional>

namespace ps5::runtime {
// The queue writer checks the packet capacity. Also require this session's
// command allocation and preserve the three indirect register tables.
inline bool valid_command_buffer(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t expected_cursor,
                                 bool payload_lookup = false, uint64_t expected_tail = 0) {
    constexpr uint64_t size = 4 * 1024 * 1024;
    std::array<uint8_t, 32> data{};
    if (!dcb || dcb % 8 || !base || base > UINT64_MAX - size ||
        engine.memory().read(dcb, data) != cpu::CopyResult::ok) return false;
    const auto [bottom, top, up, down] = std::bit_cast<std::array<uint64_t, 4>>(data);
    return bottom == base && top == base + size && !((bottom | up | down) & 3) &&
           up >= bottom && (up < down || (payload_lookup && up == down)) && down <= top - 3 * 4096 &&
           (!expected_cursor || up == expected_cursor) && (!expected_tail || down == expected_tail) &&
           engine.gpu_readable(base, size);
}

// Both the dispatch and the sampler acquire lead to a sixteen-pair
// append on the current page. Pin the cursor before the guest resumes.
struct SurfaceUpload {
    uint64_t end{}, table{}, prefix{};

    using Pairs = std::array<uint8_t, 16 * 8>;
    std::optional<Pairs> published{};

    // A restarted list can start partway through a page above the
    // newest descriptor slot. Keep the DCB tail distinct from that list.
    uint64_t descriptor_tail{};

    // Only the checked surface CX add can publish this snapshot. Increasing
    // the list count by the same amount in another wrapper does not qualify.
    bool commit(cpu::Engine& engine, uint64_t current_table, uint64_t count) {
        Pairs pairs{};
        if (published || !table || table != current_table || table > UINT64_MAX - 4096 ||
            prefix > 512 - 16 || count != prefix + 16 ||
            engine.memory().read(table + prefix * 8, pairs) != cpu::CopyResult::ok) return false;
        published = pairs;
        return true;
    }

    // A later surface may append to the same page. Its sync starts at
    // a new cursor, but must not replace any previously committed pairs.
    bool retained(cpu::Engine& engine, uint64_t current_table, uint64_t current_tail,
                  uint64_t count) const {
        if (!published || table != current_table || descriptor_tail != current_tail ||
            !current_tail || current_tail > table || count > 512 || count < prefix + 16 ||
            prefix > 512 - 16 || table > UINT64_MAX - 4096) return false;
        Pairs bytes{};
        return engine.memory().read(table + prefix * 8, bytes) == cpu::CopyResult::ok &&
               bytes == *published;
    }

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t current_table,
                 uint64_t count, bool committed, const auto& cursor) const {
        if (!end || !table || table != current_table || prefix > 512 - 16 ||
            committed != published.has_value() || count != prefix + (committed ? 16 : 0))
            return false;
        const auto tail = descriptor_tail ? descriptor_tail : table;
        if (tail > table || tail < base) return false;
        if (published) {
            Pairs pairs{};
            if (!cursor.matches(engine, dcb, base, end, tail) ||
                engine.memory().read(table + prefix * 8, pairs) != cpu::CopyResult::ok ||
                pairs != *published) return false;
        } else if (!valid_command_buffer(engine, dcb, base, end, false, tail)) return false;
        return true;
    }
};

// A dispatch can restart the register lists instead of appending a viewport.
// In either case preserve the exact packet and its group count across the return.
struct DispatchRestart {
    using Packet = std::array<uint32_t, 5>;
    uint64_t packet{}, tail{};
    uint32_t groups{};

    bool intact(cpu::Engine& engine, uint64_t base, uint64_t end) const {
        if (!groups || !packet || packet < base || end < packet || end - packet != sizeof(Packet))
            return false;
        std::array<uint8_t, sizeof(Packet)> bytes{};
        return engine.memory().read(packet, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<Packet>(bytes) == Packet{0xc0031500, groups, 1, 1, 0x61};
    }

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t end) const {
        return tail && valid_command_buffer(engine, dcb, base, end, false, tail) &&
               intact(engine, base, end);
    }
};

// The flush after the static draw writes a descriptor, six SH runs and
// a dispatch. Freeze each append before the guest resumes. The sampler
// may advance the DCB, but cannot replace any of these commands.
template<uint64_t TailOffset>
class PublishedDispatch {
    bool writing{};
    std::optional<StaticSampleCopy> copied;
    static constexpr uint64_t reservation_bytes = 22 * sizeof(uint32_t);
    using Upload = std::array<uint32_t, 10>;
    using List = std::array<uint32_t, 22>;
    enum class Stage { empty, upload, list, dispatch };
    Stage stage{};
    uint64_t start{}, end{}, buffer{}, tail{};
    uint32_t records{};
    Upload upload{};
    List list{};

    static bool read(cpu::Engine& engine, uint64_t at, auto& words) {
        std::array<uint8_t, sizeof(words)> bytes{};
        if (engine.memory().read(at, bytes) != cpu::CopyResult::ok) return false;
        std::memcpy(words.data(), bytes.data(), bytes.size());
        return true;
    }

    bool intact(cpu::Engine& engine, uint64_t base) const {
        Upload current{};
        List registers{};
        const auto surface = uint64_t(upload[2]) | (uint64_t(upload[3] & 0xffff) << 32);
        return (!copied || copied->source_retained(engine)) &&
               read(engine, start, current) && current == upload &&
               engine.gpu_readable(surface, uint64_t(records) * 16) &&
               (stage == Stage::upload || (read(engine, start + sizeof(Upload), registers) && registers == list)) &&
               (stage != Stage::dispatch || DispatchRestart{packet, tail, records}.intact(engine, base, end));
    }

public:
    uint64_t packet{};
    unsigned sampler{};
    static constexpr uint64_t sampler_bytes = 16 + 148 + 64;

    // Two event packets, a scratch copy and two acquire packets.
    bool writer_matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t up,
                        uint64_t down, uint64_t reservation) const {
        if (stage != Stage::dispatch || !writing || buffer != dcb || down != tail ||
            up < end || base > UINT64_MAX - 0x400000 || tail != base + 0x400000 - TailOffset)
            return false;
        const auto completed = (sampler + 1) * sampler_bytes;
        if (reservation && (reservation < end || reservation - end != completed)) return false;
        return up - end == completed + (reservation ? reservation_bytes : 0) &&
               valid_command_buffer(engine, dcb, base, up, reservation != 0, tail) && intact(engine, base);
    }

    enum class Next { invalid, sampler, writer, complete };

    // Advance only on a completed global acquire. The packed binding number
    // belongs to the caller and need not equal the ordinal in this sequence.
    Next acquired(cpu::Engine& engine, uint64_t up, size_t count, unsigned copy_index) {
        if (stage != Stage::dispatch || writing || sampler >= count || copy_index + 1ull >= count ||
            copied.has_value() != (sampler > copy_index) || up < end || up > tail ||
            (copied && !copied->source_retained(engine)) ||
            up - end != (sampler + 1) * sampler_bytes + (copied ? reservation_bytes : 0))
            return Next::invalid;
        if (sampler == copy_index) {
            writing = true;
            return Next::writer;
        }
        return ++sampler == count ? Next::complete : Next::sampler;
    }

    bool resume_after_copy(cpu::Engine& engine, uint64_t up, const StaticSampleCopy& copy) {
        if (!writing || up < end || up > tail || up - end != (sampler + 1) * sampler_bytes + reservation_bytes ||
            copy.destination != up - reservation_bytes || !copy.copied(engine))
            return false;
        writing = false;
        copied = copy;
        ++sampler;
        return true;
    }

    bool retained(cpu::Engine& engine, uint64_t base) const {
        return stage == Stage::dispatch && intact(engine, base);
    }

    // Retained bytes can outlive the submitted command prefix. The pinned
    // tail identifies the allocation even if the descriptor has been reused.
    bool submitted(uint64_t dcb, uint64_t base, uint64_t up) const {
        return stage == Stage::dispatch && buffer == dcb && tail >= base &&
               tail - base == 0x400000 - TailOffset && start >= base && end <= up;
    }

    // Check the allocation and every previously emitted packet before the
    // next writer can mutate the DCB. A complete dispatch cannot be reused.
    bool can_append(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t up, uint64_t down) const {
        return stage != Stage::dispatch && base <= UINT64_MAX - 0x400000 &&
               down == base + 0x400000 - TailOffset &&
               valid_command_buffer(engine, dcb, base, up, false, down) &&
               (stage == Stage::empty || (buffer == dcb && tail == down && end == up && intact(engine, base)));
    }

    bool pin(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t at, uint64_t down, uint32_t count) {
        constexpr uint64_t size = 4 * 1024 * 1024;
        const auto bytes = stage == Stage::empty ? sizeof(Upload) :
                           stage == Stage::upload ? sizeof(List) : sizeof(DispatchRestart::Packet);
        if (stage == Stage::dispatch || !count || base > UINT64_MAX - size ||
            down != base + size - TailOffset || at < base || at > down - bytes ||
            !valid_command_buffer(engine, dcb, base, at + bytes, false, down)) return false;
        if (stage == Stage::empty) {
            Upload data{};
            if (!read(engine, at, data) || data[0] != 0xc0087600 || data[1] != 0x240 ||
                ((data[3] >> 16) & 0x3fff) != 16 || data[4] != count) return false;
            const auto surface = uint64_t(data[2]) | (uint64_t(data[3] & 0xffff) << 32);
            if (!engine.gpu_readable(surface, uint64_t(count) * 16)) return false;
            buffer = dcb;
            start = at;
            tail = down;
            records = count;
            upload = data;
            stage = Stage::upload;
        } else {
            if (at != end || buffer != dcb || tail != down || records != count || !intact(engine, base))
                return false;
            if (stage == Stage::upload) {
                List data{};
                if (!read(engine, at, data)) return false;
                size_t offset{};
                for (auto length : {2u, 1u, 1u, 2u, 1u, 3u}) {
                    if (data[offset] != (0xc0007600u | (length << 16))) return false;
                    offset += length + 2;
                }
                list = data;
                stage = Stage::list;
            } else {
                if (!DispatchRestart{at, down, count}.intact(engine, base, at + bytes)) return false;
                stage = Stage::dispatch;
            }
        }
        packet = at;
        end = at + bytes;
        return true;
    }

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t up, uint64_t down,
                 const auto& cursor) const {
        return packet && buffer == dcb && up >= end && !writing && tail == down &&
               up - end == sampler * sampler_bytes + (copied ? reservation_bytes : 0) &&
               base <= UINT64_MAX - 0x400000 && tail == base + 0x400000 - TailOffset &&
               cursor.matches(engine, dcb, base, up, tail) &&
               (stage == Stage::dispatch || valid_command_buffer(engine, dcb, base, end, false, tail)) &&
               intact(engine, base);
    }
};

using StaticDispatch = PublishedDispatch<0x8600>;
using StreamDispatch = PublishedDispatch<0x8b00>;

struct DispatchedSurface {
    using Dispatch = DispatchRestart::Packet;
    SurfaceUpload upload{};
    uint32_t groups{};

    DispatchedSurface() = default;
    DispatchedSurface(uint64_t packet, uint64_t table, uint64_t prefix, uint32_t groups)
        : upload{packet + sizeof(Dispatch), table, prefix}, groups(groups) {}

    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t current_table,
                 uint64_t count, bool committed, const auto& cursor) const {
        return upload.end >= sizeof(Dispatch) &&
               upload.matches(engine, dcb, base, current_table, count, committed, cursor) &&
               DispatchRestart{upload.end - sizeof(Dispatch), 0, groups}.intact(engine, base, upload.end);
    }
};

// The caller already verified the relocated compute shader. Its special
// section has a byte length, and only a single dword at +16 is required.
inline bool valid_compute_modifier(cpu::Engine& engine, uint64_t header, uint64_t modifier) {
    std::array<uint8_t, 96> fixed{};
    if (modifier != 0x21 || !header || header % 8 ||
        engine.memory().read(header, fixed) != cpu::CopyResult::ok) return false;
    uint64_t special;
    uint32_t size;
    uint16_t length;
    std::memcpy(&special, fixed.data() + 40, sizeof(special));
    std::memcpy(&size, fixed.data() + 64, sizeof(size));
    std::memcpy(&length, fixed.data() + 88, sizeof(length));
    if (size > services::Shader::max_header || header > UINT64_MAX - size ||
        length < 20 || length > size || special % 4 || special < header ||
        special - header < fixed.size() || special - header > size - length) return false;
    std::array<uint8_t, 4> value{};
    return engine.memory().read(special + 16, value) == cpu::CopyResult::ok &&
           std::bit_cast<uint32_t>(value) == modifier;
}
}
