#pragma once
#include "runtime/smem_plan.hpp"
#include "services/shader.hpp"
#include "cpu/paused_read.hpp"
#include <algorithm>

namespace ps5::runtime::smem {

// One recording, owner only. Discard the prefix on a failed append. Successful
// snapshots are still guesses until checked against the paused submission.
struct DrawPrefix {
    std::vector<gpu::Word> words;
    uint64_t generation{}, dcb{}, bottom{};

    bool append(cpu::Engine& engine, const DynamicAgcState& state) {
        const auto& base = state.baseline();
        const auto& draw = state.last_draw();
        if (!base || !draw || base->generation != state.generation() ||
            draw->generation != base->generation || draw->dcb != base->dcb ||
            draw->bottom != base->bottom || draw->top != base->top || base->bottom % 4 ||
            base->cursor < base->bottom || base->cursor - base->bottom != base->words.size() * 4 ||
            draw->draw_packet < base->cursor || draw->draw_packet % 4 ||
            draw->draw_end < draw->draw_packet || draw->draw_end - draw->draw_packet != 12 ||
            draw->draw_end > draw->up || draw->up > base->top) return false;
        const auto first = words.size();
        if (!first) {
            generation = base->generation;
            dcb = base->dcb;
            bottom = base->bottom;
        }
        if (generation != base->generation || dcb != base->dcb || bottom != base->bottom ||
            first > (draw->draw_packet - bottom) / 4 ||
            (draw->draw_end - bottom) / 4 > gpu::max_submission_words) return false;
        words.resize((draw->draw_end - bottom) / 4);
        if (!read(engine, bottom + first * 4, std::span(words).subspan(first)) ||
            (!first && !std::ranges::equal(base->words, std::span(words).first(base->words.size()))))
            return false;

        for (size_t i = first; i < words.size();) {
            const auto header = words[i];
            if (header == 0x80000000) { ++i; continue; }
            const size_t length = 2 + ((header >> 16) & 0x3fff);
            if (header >> 30 != 3 || length > words.size() - i ||
                (i < base->words.size() && i + length > base->words.size())) return false;
            const auto op = (header >> 8) & 255;
            if (op == 0x2d) {
                return header == 0xc0012d00 && i + 3 == words.size() &&
                       words[i + 1] == draw->draw_count && words[i + 2] == 2;
            }
            if (op == 0x27 || op == 0x35 || (op == 0x12 && i)) return false;
            if (op == 0x76) {
                const auto reg = words[i + 1];
                if ((header & 255) || length < 3 || reg >= 0x400 || length - 2 > 0x400 - reg)
                    return false;
                for (size_t j = 0; j < length - 2; ++j) write(reg + j, words[i + 2 + j]);
            } else if (op == 0x63) {
                if (header != indirect::sh || words[i + 3] != 0x80000000) return false;
                const auto* list = state.lookup(bottom + i * 4, header);
                const auto table = words[i + 1] | (uint64_t(words[i + 2]) << 32);
                const auto count = words[i + 4];
                std::array<gpu::Word, 2 * 512> pairs;
                if (!list || list->dcb != dcb || !list->drawn || list->pending ||
                    list->table != table || list->count != count || !count || count > list->capacity ||
                    count > pairs.size() / 2 || table % 4 || table < draw->up || table > draw->top ||
                    count > (draw->top - table) / 8 || 2 * count > gpu::max_submission_words - table_words ||
                    !read(engine, table, std::span(pairs).first(2 * count))) return false;
                table_words += 2 * count;
                for (size_t j = 0; j < 2 * count; j += 2) {
                    if (pairs[j] >= 0x400) return false;
                    write(pairs[j], pairs[j + 1]);
                }
            }
            i += length;
        }
        return false;
    }

    bool snapshot(cpu::Engine& engine, const services::Shader& shaders, DirectInput& out,
                  uint64_t& header, gpu::Word& high) const {
        const auto config = sh[0xb];
        const auto count = ((config >> 1) & 31) | (((config >> 27) & 1) << 5);
        if (count > 32 || config >> 28) return false;
        // LO, HI, user count and the declared SGPRs starting at SH offset 12.
        const auto required = (3ull << 8) | (((2ull << count) - 1) << 11);
        if ((known & required) != required) return false;
        const auto program = shaders.registered_program({8, sh[8], 9, sh[9]});
        if (!program || program->record.type != 1 || !program->sizes.code || program->sizes.code > 65536 ||
            !cpu::unfenced_read(engine, program->record.header, program->sizes.header) ||
            !cpu::unfenced_read(engine, program->record.code, program->sizes.code) ||
            !shaders.verified(engine.memory(), program->record.header)) return false;
        out.code.address = program->record.code;
        out.code.bytes.resize(program->sizes.code);
        if (engine.memory().read(out.code.address, out.code.bytes) != cpu::CopyResult::ok) return false;
        header = program->record.header;
        high = sh[9];
        out.entry = (uint64_t(high & 255) << 40) | (uint64_t(sh[8]) << 8);
        out.count = count;
        std::copy_n(sh.begin() + 12, count, out.users.begin());
        return true;
    }

private:
    std::array<gpu::Word, 12 + 32> sh{};
    uint64_t known{};
    size_t table_words{};

    void write(gpu::Word reg, gpu::Word value) {
        if (reg < 8 || reg >= sh.size()) return;
        known |= 1ull << reg;
        sh[reg] = value;
    }
    static bool read(cpu::Engine& engine, uint64_t address, std::span<gpu::Word> data) {
        return cpu::unfenced_read(engine, address, data.size_bytes()) &&
               engine.memory().read(address, {reinterpret_cast<uint8_t*>(data.data()), data.size_bytes()})
                   == cpu::CopyResult::ok;
    }
};
}
