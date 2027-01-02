#include "gpu/commands.hpp"
#include "gpu/sync.hpp"
#include "gpu/predicated_call.hpp"
#include "gpu/draw_packet.hpp"

#include <algorithm>
#include <bitset>
#include <limits>
#include <set>
#include <string_view>

namespace ps5::gpu {
void Error::at_word(const char* where, std::span<const Word> words) {
    stage = where;
    if (offset < words.size()) operation = words[offset];
}

void Error::locate(Address commands, Address vertex, Address fragment) {
    if (!stage || !operation) return;
    const std::string_view name(stage);
    Address base;
    if (name == "packet") base = commands;
    else if (name == "vertex") base = vertex;
    else if (name == "fragment") base = fragment;
    else return;
    if (offset <= (std::numeric_limits<Address>::max() - base) / sizeof(Word))
        word_address = base + offset * sizeof(Word);
}

namespace {
void check_range(Address address, std::size_t bytes, std::size_t offset) {
    if (bytes && bytes - 1 > std::numeric_limits<Address>::max() - address)
        throw Error{"range_overflow", offset, address, bytes};
}

class Memory {
    std::vector<Snapshot> ranges;
public:
    explicit Memory(std::span<const Snapshot> input) try {
        if (input.size() > 65536) throw Error{"snapshot_limit", 0};
        for (auto range : input) {
            if (range.data.empty()) continue;
            check_range(range.address, range.data.size(), 0);
            ranges.push_back(range);
        }
        std::ranges::sort(ranges, {}, &Snapshot::address);
        for (std::size_t i = 1; i < ranges.size(); ++i) {
            const auto& prev = ranges[i-1];
            if (ranges[i].address - prev.address < prev.data.size())
                throw Error{"overlapping_snapshot", 0, ranges[i].address};
        }
    } catch (Error& e) {
        e.stage = "resource";
        throw;
    }

    void read(Address address, std::span<uint8_t> out, std::size_t offset) const {
        check_range(address, out.size(), offset);
        auto it = std::ranges::upper_bound(ranges, address, {}, &Snapshot::address);
        if (it != ranges.begin()) --it;
        while (!out.empty()) {
            if (it == ranges.end() || address < it->address || address - it->address >= it->data.size())
                throw Error{"missing_range", offset, address, out.size()};
            auto data = it->data.subspan(address - it->address);
            const auto n = std::min(data.size(), out.size());
            std::copy_n(data.begin(), n, out.begin());
            out = out.subspan(n);
            if (!out.empty()) address += n;
            ++it;
        }
    }
};

Packet next_packet(std::span<const Word> words, std::size_t& cursor) {
    const auto offset = cursor;
    const Word header = words[offset];
    if ((header >> 30) != 3) throw Error{"expected_type3", offset};
    const auto length = 2 + ((header >> 16) & 0x3fff);
    if (length > words.size() - offset) throw Error{"truncated_packet", offset};
    cursor += length;
    return {offset, (header >> 8) & 0xff, words.subspan(offset + 1, length - 1)};
}

Address pointer(std::span<const Word> words) {
    return (Address(words[1]) << 32) | words[0];
}

void validate(Packet& p, const Memory& memory, std::size_t& budget) {
    const auto w = p.payload;
    switch (p.opcode) {
    case 0x9f: // CX
    case 0x63: // SH
    case 0x64: { // UC
        if (w.size() != 4 || w[2] != 0x80000000 || (w[0] & 3) || !w[3] || w[3] > 0x3fff)
            throw Error{"unsupported_table", p.offset};
        p.address = pointer(w);
        const auto bytes = 8 * w[3];
        if (bytes > budget) throw Error{"table_limit", p.offset};
        budget -= bytes;
        std::vector<uint8_t> data(bytes);
        memory.read(p.address, data, p.offset);
        for (std::size_t i = 0; i < bytes; i += 4)
            p.pairs.push_back(data[i] | (Word(data[i+1]) << 8) |
                              (Word(data[i+2]) << 16) | (Word(data[i+3]) << 24));
        break;
    }
    case 0x76:
        if (w.size() < 2 || w[0] >= 0x400 || w.size()-1 > 0x400 - w[0])
            throw Error{"unsupported_sh_range", p.offset};
        p.first_register = 0x2c00 + w[0];
        break;
    case 0x2d:
        if (w.size() != 2) throw Error{"invalid_draw", p.offset};
        break;
    case 0x49:
        if (w.size() != 7) throw Error{"invalid_release", p.offset};
        break;
    }
}
}

std::vector<Packet> inspect(Submission input, RegisterTables tables) try {
    if (input.words.size() > 65536) throw Error{"invalid_count", 0, 0, 0, "metadata"};
    std::vector<Packet> stream;
    for (std::size_t cursor = 0; cursor < input.words.size();)
        stream.push_back(next_packet(input.words, cursor));
    const Memory memory(input.snapshots);
    std::size_t budget = 65536 * sizeof(Word); // bound repeated table expansion
    for (auto& p : stream) {
        const bool cx_or_sh = p.opcode == 0x9f || p.opcode == 0x63;
        if (cx_or_sh && tables == RegisterTables::c1_uc_only) continue;
        if ((cx_or_sh || p.opcode == 0x64) && (input.words[p.offset] & 0xff))
            throw Error{"unsupported_table", p.offset};
        if (tables == RegisterTables::defer_empty_sh && p.opcode == 0x63 &&
            p.payload.size() == 4 && !p.payload[3]) continue;
        validate(p, memory, budget);
    }
    return stream;
} catch (Error& e) {
    if (!e.stage) e.at_word("packet", input.words);
    throw;
}

// Bank-relative indices in the generated fixtures. Keep the three banks
// disjoint even if a malformed table tries to write past the last register.
namespace {
constexpr Word sh = 0x2c00, cx = 0xa000, uc = 0xc000;
constexpr Word bank_size = 0x400;
}

struct RegisterFile {
    DrawState draw;
    // At most one new page per changed word and one directory per event.
    // Both are bounded by inspect's word and expansion limits.
    static constexpr Word page_size = 64;
    using Page = std::array<std::optional<Word>, page_size>;
    std::array<std::shared_ptr<Page>, 3 * bank_size / page_size> pages;

    static Word index(Word reg) {
        if (reg - sh < bank_size) return reg - sh;
        if (reg - cx < bank_size) return reg - cx + bank_size;
        if (reg - uc < bank_size) return reg - uc + 2 * bank_size;
        return 3 * bank_size;
    }

    std::optional<Word> get(Word reg) const {
        const auto i = index(reg);
        if (i >= 3 * bank_size || !pages[i / page_size]) return {};
        return (*pages[i / page_size])[i % page_size];
    }

    void set(Word reg, Word value) {
        const auto i = index(reg);
        auto& page = pages.at(i / page_size);
        if (!page) page = std::make_shared<Page>();
        else if (page.use_count() > 1) page = std::make_shared<Page>(*page);
        (*page)[i % page_size] = value;
    }
};

std::optional<Word> CommandEvent::get(Word absolute) const {
    return state ? state->get(absolute) : std::nullopt;
}

Word CommandEvent::require(Word absolute) const {
    if (auto value = get(absolute)) return *value;
    throw Error{"missing_register", offset, absolute};
}

namespace {
bool direct_sh_table(std::span<const Word> words, const Packet& table) {
    return words[table.offset] == 0xc0036300 && table.address &&
           table.address <= (Address{1} << 48) - table.pairs.size() * sizeof(Word);
}

bool released_table(const Packet& table, const std::set<Address>& releases) {
    // A previous standalone release can invalidate pre-execution table bytes.
    const auto first = releases.lower_bound(table.address > 7 ? table.address - 7 : 0);
    return first != releases.end() && *first < table.address + table.pairs.size() * sizeof(Word);
}

// The no-restore subset of delayed_grid and fold_indexed_compute. Prove
// freshness from this list, never from registers left by an earlier launch.
bool fresh_compute_table(std::span<const Word> words, const Packet& table, Word users,
                         const RegisterFile& state, const std::set<Address>& releases) {
    if (!direct_sh_table(words, table) || released_table(table, releases)) return false;
    for (Word reg = 0x204; reg <= 0x206; ++reg)
        if (state.get(sh + reg).value_or(0)) return false;

    constexpr std::array<Word, 7> required{0x207, 0x208, 0x209, 0x20c, 0x20d, 0x212, 0x213};
    std::bitset<required.size()> seen;
    bool resource3 = false;
    const auto& pairs = table.pairs;
    for (size_t i = 0; i < pairs.size(); i += 2) {
        const auto reg = pairs[i], value = pairs[i+1];
        // Checksum writes can repeat. Only the zero RSRC3 form is known.
        if (reg == 0x22a) continue;
        if (reg == 0x228 && !value) {
            resource3 = true;
            continue;
        }
        const auto it = std::ranges::find(required, reg);
        if (it == required.end() || seen.test(it - required.begin())) return false;
        seen.set(it - required.begin());
        if (reg <= 0x209 && !value) return false;
        if (reg == 0x20c && (i+3 >= pairs.size() || pairs[i+2] != 0x20d ||
                            !(value || pairs[i+3]))) return false;
        if (reg == 0x213 && ((value >> 1) & 31) != users) return false;
    }
    return seen.all() && (users != 16 || resource3);
}

constexpr size_t graphics_barrier_packets = 11;

// The cache pair from decode_scoped_graphics_sync orders the upcoming
// buffer launch. It neither completes the previous barrier nor authorizes
// the rest of an independent_direct_run.
bool prelaunch_cache_pair(std::span<const Word> words, std::span<const Packet> body,
                          size_t i, const RegisterFile& state, const std::set<Address>& releases) {
    constexpr std::array<Word, 10> cache{
        0xc0004600, 0x2c, 0xc0065800, 0x4000, 0xfffffffe, 0xff, 1, 0, 0x19, 0};
    if (i + 3 >= body.size()) return false;
    const auto tail = words.subspan(body[i].offset);
    const auto& bank = body[i+2];
    const auto& grid = body[i+3];
    return tail.size() >= cache.size() && std::ranges::equal(tail.first(cache.size()), cache) &&
           words[bank.offset] == 0xc0087600 && bank.payload[0] == 0x240 &&
           words[grid.offset] == 0xc0031500 && grid.payload[0] && grid.payload[1] == 1 &&
           grid.payload[2] == 1 && grid.payload[3] == 0x41 &&
           fresh_compute_table(words, body[i-1], 8, state, releases);
}

// No-restore leading_grid subset. Check the group counts against the
// volume descriptor as in plan_scoped_r16_upload. This proves packet
// geometry only, without reading constants or authorizing a memory access.
bool leading_volume_grid(std::span<const Word> words, std::span<const Packet> body, size_t i,
                         const RegisterFile& state, const std::set<Address>& releases) {
    const auto barrier = i + 3;
    const auto delayed = barrier + graphics_barrier_packets;
    if (i < 2 || delayed >= body.size()) return false;
    const auto& bank = body[i-1];
    const auto& next = body[i+2];
    const auto grid = body[i].payload;
    const auto follow = body[delayed].payload;
    // The ordinary barrier decoder below must consume all eleven packets
    // and prove scratch ownership before the second dispatch can be emitted.
    if (words[bank.offset] != 0xc0107600 || bank.payload[0] != 0x240 ||
        grid[3] != 0x41 ||
        words[next.offset] != 0xc00e7600 || next.payload[0] != 0x240 ||
        words[body[barrier].offset] != 0xc0004600 || body[barrier].payload[0] != 0x407 ||
        words[body[barrier+1].offset] != 0xc0004600 ||
        words[body[delayed].offset] != 0xc0031500 || !follow[0] ||
        follow[1] != 1 || follow[2] != 1 || follow[3] != 0x41 ||
        !fresh_compute_table(words, body[i-2], 16, state, releases) ||
        !fresh_compute_table(words, body[i+1], 14, state, releases)) return false;

    const auto& first = body[i-2];
    const auto& second = body[i+1];
    if (first.address < second.address + second.pairs.size()*sizeof(Word) &&
        second.address < first.address + first.pairs.size()*sizeof(Word)) return false;

    const auto u = bank.payload.subspan(1);
    if (state.get(sh+0x212) != 0x402c00c1 || state.get(sh+0x213) != 0xba0 ||
        state.get(sh+0x207) != 8 || state.get(sh+0x208) != 8 || state.get(sh+0x209) != 1 ||
        (u[1] & ~0xc00000ffu) != (11u << 20) || (u[2] & ~0x0fffcfffu) ||
        u[3] != 0xa0900004 || u[4] > 0x1fff || u[5] != 0x700000 || u[6] || u[7]) return false;
    const Word x = 1 + (u[1] >> 30) + 4 * (u[2] & 4095);
    const Word y = 1 + (u[2] >> 14), z = 1 + u[4];
    // Bound each axis before multiplying, including the padded tile count.
    return x <= 2048 && y <= 2048 && z <= 2048 &&
           grid[0] == (x+7)/8 && grid[1] == (y+7)/8 && grid[2] == z &&
           Address(grid[0]) * grid[1] * z <= 65536 &&
           Address((x+31)/32) * ((y+31)/32) * ((z+31)/32) <= 128 &&
           (u[9] >> 16) == 2 && u[10] == Address(x)*y*z && u[11] == 0xb004;
}

// The indexed planner consumes one CX table after the run. The reducer
// applies its pairs in order, with no observer inside the packet. For a
// single launch require complete, contiguous color-0 records even when
// identical. Their INFO word can be replaced with the address. Paired
// stores still require stable INFO and allow identical partial writes.
// This proves register state only, not a usable attachment or draw.
bool ordered_context_restore(std::span<const Word> pairs, const RegisterFile& state, bool single) {
    constexpr std::array<Word, 16> fields{
        0x318, 0x31b, 0x31c, 0x31d, 0x31e, 0x31f, 0x321, 0x323,
        0x324, 0x325, 0x390, 0x398, 0x3a0, 0x3a8, 0x3b0, 0x3b8};
    bool changed = false;
    for (size_t i = 0; i < pairs.size(); i += 2) {
        if (state.get(cx + pairs[i]) == pairs[i+1]) continue;
        if (single && pairs[i] == 0x31c) continue;
        if (pairs[i] != 0x318 && pairs[i] != 0x321 && pairs[i] != 0x325) return false;
        changed = true;
    }
    if (!single && !changed) return true;

    std::span<const Word> last;
    for (size_t i = 0; i < pairs.size();) {
        if (std::ranges::find(fields, pairs[i]) == fields.end()) {
            i += 2;
            continue;
        }
        if (pairs.size() - i < 2 * fields.size()) return false;
        last = pairs.subspan(i, 2 * fields.size());
        for (size_t j = 0; j < fields.size(); ++j) {
            if (last[2*j] != fields[j]) return false;
            if (fields[j] >= 0x390 && fields[j] <= 0x3a8 && last[2*j+1] > 255) return false;
        }
        i += last.size();
    }
    if (last.empty()) return false;
    for (size_t i = 0; i < last.size(); i += 2)
        if (state.get(cx + last[i]) != last[i+1]) return false;
    return true;
}

constexpr std::array<Word, 10> partial_flush{
    0xc0004600, 0x407, 0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103c0};

// A mixed run restores one complete context list, not color records.
// Check the ordered register layout and the resulting snapshot, not values
// specific to an attachment or program.
bool mixed_context_restore(std::span<const Word> pairs, const RegisterFile& state) {
    constexpr std::array<Word, 16> fields{
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x1a, 0x1b,
        0x1c, 0x1d, 0x1e, 0x02, 0x05, 0x07, 0x0b, 0x0a};
    if (pairs.size() != fields.size() * 2) return false;
    for (size_t i = 0; i < fields.size(); ++i)
        if (pairs[2*i] != fields[i] || state.get(cx + fields[i]) != pairs[2*i+1]) return false;
    return true;
}

// Only paired buffer stores own the stronger acquire. Both ordinary
// forms require a restore. This does not prove any dispatch writes.
bool direct_run_flush(std::span<const Word> words, std::span<const Packet> packets,
                      size_t i, const RegisterFile& state, const std::set<Address>& releases,
                      std::span<const OrderedEvent> ordered, size_t validated_cache) {
    const auto tail = words.subspan(packets[i].offset);
    if (i < 4 || tail.size() < partial_flush.size()) return false;
    const auto flush = tail.first(partial_flush.size());
    const bool ordinary = flush.back() == partial_flush.back();
    if (!ordinary && flush.back() != 0x103e0) return false;
    if (!std::equal(flush.begin(), flush.end()-1, partial_flush.begin())) return false;

    // Register writes do not end a run of launches.
    auto dispatch_from_end = [&](size_t n) {
        if (ordered.size() < n) return false;
        const auto* event = std::get_if<CommandEvent>(&ordered[ordered.size()-n]);
        return event && event->kind == CommandKind::dispatch;
    };
    const bool mixed = ordinary && dispatch_from_end(2);
    const size_t count = ordinary && !mixed ? 1 : 2;
    if (ordered.size() < count || dispatch_from_end(count+1)) return false;
    const auto* restore = words[packets[i-1].offset] == 0xc0039f00 ? &packets[i-1] : nullptr;
    if (ordinary && !restore) return false;
    if (restore) {
        if (!restore->address ||
            restore->address > (Address{1} << 48) - restore->pairs.size() * sizeof(Word) ||
            released_table(*restore, releases)) return false;
        if (mixed ? !mixed_context_restore(restore->pairs, state)
                  : !ordered_context_restore(restore->pairs, state, ordinary)) return false;
    }

    auto overlaps = [](const Packet& a, const Packet& b) {
        return a.address < b.address + b.pairs.size() * sizeof(Word) &&
               b.address < a.address + a.pairs.size() * sizeof(Word);
    };
    const size_t end = restore ? i-1 : i;
    const size_t length = count * 3 + (mixed ? 2 : 0);
    if (end < length) return false;
    const size_t start = end - length;
    // Only the already validated prelaunch pair may separate the
    // first table from its bank. The second binding must be adjacent.
    if (mixed && validated_cache != start+1) return false;
    const auto launches = ordered.last(count);
    for (size_t n = 0; n < count; ++n) {
        const auto* launch = std::get_if<CommandEvent>(&launches[n]);
        const size_t j = n == 0 ? start : end-3;
        const size_t bank_index = j + (mixed && n == 0 ? 3 : 1);
        const auto& table = packets[j];
        const auto& bank = packets[bank_index];
        const auto& grid = packets[bank_index+1];
        const Word users = ordinary && n == count-1 ? 12 : 8;
        if (words[grid.offset] != 0xc0031500 || grid.payload[1] != 1 || grid.payload[3] != 0x41 ||
            words[bank.offset] != (users == 12 ? 0xc00c7600 : 0xc0087600) || bank.payload[0] != 0x240 ||
            !launch || launch->kind != CommandKind::dispatch || launch->offset != grid.offset ||
            !launch->state || !fresh_compute_table(words, table, users, *launch->state, releases)) return false;
        for (size_t k = 0; k < table.pairs.size(); k += 2)
            if (table.pairs[k] != 0x22a && launch->get(sh + table.pairs[k]) != table.pairs[k+1])
                return false;
        for (size_t k = 0; k < users; ++k)
            if (launch->get(sh + 0x240 + k) != bank.payload[k+1]) return false;
        if (restore && overlaps(table, *restore)) return false;
    }
    return count == 1 || !overlaps(packets[start], packets[end-3]);
}

struct DepthPrefix {
    size_t call{};
    std::vector<Snapshot> available;
    call_detail::Evidence proof{};
};

// The parent reducer has validated the sync stream. Its scratch writes
// stay inside the command buffer. Account for every external effect before
// sampling either allocation. Earlier draws have no proven write set here.
void verify_call_prefix(Submission input, Address commands, std::span<const Packet> body,
                        size_t i, std::span<const OrderedEvent> events,
                        const std::set<Address>& releases, call_detail::Evidence& proof) {
    using call_detail::require;
    for (auto address : releases) proof.writes.push_back({address, 8});
    for (const auto& item : events) {
        const auto* launch = std::get_if<CommandEvent>(&item);
        if (!launch) continue;
        require(launch->kind == CommandKind::dispatch && launch->state && proof.writes.size() < max_submission_resources);
        const auto it = std::ranges::lower_bound(body, launch->offset, {}, &Packet::offset);
        require(it != body.end() && it - body.begin() >= 2 && it->offset == launch->offset);
        const auto& bank = it[-1];
        const auto users = bank.payload.size() - 1;
        require((users == 8 || users == 12) && bank.opcode == 0x76 && bank.payload[0] == 0x240);
        const auto index = size_t(it - body.begin());
        const bool cached = users == 8 && index >= 4 && it[-2].opcode == 0x58 &&
                            prelaunch_cache_pair(input.words, body, index-3, *launch->state, releases);
        const auto& table = it[cached ? -4 : -2];
        require(fresh_compute_table(input.words, table, users, *launch->state, releases));
        proof.exact({table.address, table.pairs.size() * sizeof(Word)});
        const auto output = proof.store(*launch, bank.payload.subspan(1));
        proof.record_write(output);
    }
    proof.protect({commands, input.words.size_bytes()});
    for (const auto& packet : body) {
        if (packet.pairs.empty()) continue;
        const BufferRange table{packet.address, packet.pairs.size() * sizeof(Word)};
        require(!call_detail::overlaps(proof.child, table) && !call_detail::overlaps(proof.predicate, table));
        proof.protect(table);
    }
    // A later pixel association must not consume a stale allocation.
    if (std::ranges::any_of(body.subspan(i+1), [](const Packet& p) {
            return p.opcode == 0x27 || p.opcode == 0x35 || p.opcode == 0x2d;
        })) {
        for (auto r : input.snapshots) proof.stable({r.address, r.data.size()});
    }
}

// Scratch writes are confined to the protected parent. The only other
// synchronization writers allowed before a second call are fully owned
// qword labels. A generic release may have a different or unknown extent.
void verify_call_releases(std::span<const OrderedEvent> events, const call_detail::Evidence& proof) {
    using call_detail::require;
    std::set<Address> seen;
    for (const auto& item : events) {
        const auto* event = std::get_if<SyncEvent>(&item);
        if (!event || event->kind != SyncOp::standalone_release) continue;
        const auto& w = event->standalone_words;
        require((w[0] & ~0x06000000u) == 0x528 && !w[6] &&
                (w[1] == 0x40000000 || (w[1] == 0x60000000 && !w[4] && !w[5])) &&
                event->address && seen.insert(event->address).second);
        const auto it = std::ranges::find(proof.memory, event->address, &Snapshot::address);
        require(it != proof.memory.end() && it->data.size() == 8);
    }
}

std::vector<Word> verified_child(Submission input, Address commands, std::span<const Packet> body,
                                 size_t i, std::span<const OrderedEvent> events,
                                 const std::set<Address>& releases, DepthPrefix& prefix,
                                 const std::function<bool(Snapshot)>& indexed_input) {
    using call_detail::require;
    using namespace ps5::runtime::live_profile;
    require(i && i+1 < body.size() && input.words[body[i-1].offset] == 0xc0022000 &&
            input.words[body[i+1].offset] == 0xc0022000 && releases.size() <= max_submission_resources &&
            body[i].payload.size() == 3 && input.snapshots.size() <= max_submission_resources);
    const auto jump = scoped_predicated_jump(input.words.subspan(body[i-1].offset, 12));
    require(jump.count <= max_submission_words);
    // Never use another IB as registration, scalar or table evidence.
    // Rebuild only the visible owners, retaining every prior read and write.
    auto& available = prefix.available;
    available.clear();
    for (auto r : input.snapshots) {
        const auto reserved = [&](const Packet& packet) {
            if (packet.offset == body[i].offset || packet.opcode != 0x3f || packet.payload.size() != 3)
                return false;
            const BufferRange target{pointer(packet.payload), (packet.payload[2] & 0xfffffu) * sizeof(Word)};
            return call_detail::overlaps(target, {r.address, r.data.size()});
        };
        if (!std::ranges::any_of(body, reserved) && (!indexed_input || indexed_input(r)))
            available.push_back(r);
    }
    auto& proof = prefix.proof;
    const auto prior_predicate = proof.predicate;
    proof.memory = available;
    proof.child = {jump.child, jump.count * sizeof(Word)};
    proof.predicate = {jump.predicate, 8};
    require(!call_detail::overlaps(proof.child, proof.predicate));
    if (indexed_input) {
        // The adjacent queue proof accounted for both draws and every
        // preceding packet. Only disjoint, unused owners remain visible.
        require(!prefix.call);
    } else if (prefix.call) {
        verify_call_releases(events, proof);
        proof.separate(proof.child);
        // The same unchanged predicate may be sampled again. Neither
        // predicate may double as a register table.
        if (proof.predicate.address != prior_predicate.address) proof.separate(proof.predicate);
    } else {
        verify_call_prefix(input, commands, body, i, events, releases, proof);
    }
    const auto child = proof.read_exact(proof.child);
    const auto predicate = proof.read_exact(proof.predicate);
    if (std::ranges::all_of(predicate, [](auto byte) { return byte == 0; })) return {};
    std::vector<Word> words(jump.count);
    std::memcpy(words.data(), child.data(), proof.child.bytes);
    // Depth one. Nested calls (including cycles) are rejected before
    // decoding any referenced tables. Never look up a skipped child's bytes.
    validate_scoped_jump_child(words);
    for (size_t at = 0; at < words.size();) {
        const auto p = next_packet(words, at);
        if (p.opcode != 0x63 && p.opcode != 0x64 && p.opcode != 0x9f) continue;
        require(p.payload.size() == 4 && p.payload[3] && p.payload[3] <= 0x3fff);
        const BufferRange table{pointer(p.payload), p.payload[3] * 8ull};
        require(!call_detail::overlaps(proof.child, table) && !call_detail::overlaps(proof.predicate, table) &&
                !call_detail::overlaps(prior_predicate, table));
        proof.read_exact(table);
    }
    return words;
}

// Only changes representable at the parent boundary may escape the call.
// ApplyContextState saves and clears CX alone. A balanced pop discards
// those local writes, leaving SH, UC and instance changes in effect.
bool return_from_child(std::span<const Word> words, std::span<const Snapshot> memory,
                       RegisterFile& state, auto write, const auto& depth) {
    using call_detail::require;
    bool pushed = false, depth_event = false, validated = false;
    for (const auto& p : inspect({words, memory})) {
        const auto header = words[p.offset];
        const auto w = p.payload;
        if (header == 0xc0031068) {
            require(!pushed && w[0] == 3 && !w[1] && !w[2] && !w[3]);
            pushed = true;
        } else if (header == 0xc0004600 && pushed && !depth_event && w[0] == 0x2c) {
            // The pop remains blocked until the complete pass is proven inert.
            depth_event = true;
        } else if (header == 0xc0012d00 && pushed && depth_event && w[0] == 3 && w[1] == 2) {
            // offline_depth requires clean graphics queue history. A cleared
            // CX bank does not establish that no pixel shader was inherited.
            if (!depth || state.get(sh + 8) || state.get(sh + 9))
                throw Error{"unproven_depth_shader_state", p.offset};
            depth(words);
            validated = true;
            depth_event = false;
        } else if (header == 0xc0011068) {
            require(pushed && !depth_event && w[0] == 2 && !w[1]);
            pushed = false;
        } else if ((header & 0xffff) == 0x1000) {
            require(std::ranges::all_of(w, [](Word v) { return !v; }));
        } else if (header == 0xc0002f00) {
            state.draw.update(words.subspan(p.offset, 2), p.offset);
        } else if (header == 0xc0036300 || header == 0xc0036400 || header == 0xc0039f00) {
            const auto bank = p.opcode == 0x63 ? sh : p.opcode == 0x64 ? uc : cx;
            for (size_t j = 0; j < p.pairs.size(); j += 2) {
                const Word reg = p.pairs[j];
                require(reg < bank_size && (bank != uc || (reg != 0x342 && reg != 0x243)));
                if (bank == cx) require(pushed);
                else write(bank, reg, p.pairs[j+1]);
            }
        } else if (p.opcode == 0x76 && !(header & 255)) {
            for (size_t j = 1; j < w.size(); ++j) write(sh, w[0]+j-1, w[j]);
        } else {
            require(false);
        }
    }
    require(!pushed);
    return validated;
}

// Verify a complete bounded store, independently of the dispatch geometry.
// program() checks registration and ownership, then read through S_ENDPGM
// from that same allocation. Only the declared scalar loads are consumed.
BufferRange volume_store(call_detail::Evidence& proof, const CommandEvent& launch,
                         std::span<const Word> u, Word side) {
    using call_detail::require;
    using namespace ps5::runtime::live_profile;
    require(launch.require(sh+0x212) == 0x402c00c1 && launch.require(sh+0x213) == 0xba0 &&
            launch.require(sh+0x207) == 8 && launch.require(sh+0x208) == 8 && launch.require(sh+0x209) == 1 &&
            launch.count == (side+7)/8 && launch.dispatch_y == (side+7)/8 && launch.dispatch_z == side);
    proof.program(launch);
    const Address entry = (Address(launch.require(sh+0x20d)) << 40) | (Address(launch.require(sh+0x20c)) << 8);
    std::array<Word, scoped_extra_words> code{};
    std::memcpy(code.data(), resource_range(entry, sizeof(code), proof.memory).data(), sizeof(code));
    require(decode_scoped_extra(code) == ScopedExtraKernel::volume);

    const Float4Buffer cb(u.subspan(12), 3);
    const BufferRange constants{cb.address(), cb.size_bytes()};
    auto input = [&](BufferRange range) {
        proof.separate(range);
        return proof.read_exact(range);
    };
    const auto bytes = input(constants);
    std::array<Word, 12> values{};
    std::memcpy(values.data(), bytes.data(), 3*sizeof(Word));
    std::memcpy(values.data()+4, bytes.data()+16, 8*sizeof(Word));
    require(values[8] == side && values[9] == side && values[10] == side);
    const auto source = scoped_volume_bytes(u.subspan(8,4), std::span(values).first(3),
                                            std::span(values).subspan(8,3));
    require(u[10] == source.bytes);
    const auto plan = encode_volume(u, values, input(source));
    return {plan.address, plan.footprint};
}

// The timestamps bracketing a wait and both closing releases need distinct
// qword owners. Keep these writes with the preceding grids and releases.
void owned_release(std::span<const Word> words, const Packet& release, call_detail::Evidence& proof,
                   Word control = 0x60000000) {
    using call_detail::require;
    const auto w = release.payload;
    require(words[release.offset] == 0xc0064900 && w[0] == 0x06000528 && w[1] == control &&
            !w[4] && !w[5] && !w[6]);
    const BufferRange output{pointer(w.subspan(2)), 8};
    require(output.address && !(output.address % 8));
    proof.exact(output);
    proof.record_write(output);
}

// The normal reducer already consumed the predicate reset, three complete
// graphics barriers and both partial flushes. Match their exact positions
// against the frozen launch events so no intervening writes can be hidden.
bool depth_volume_grid(Submission input, std::span<const Packet> body, size_t i,
                       const CommandEvent& grid, std::span<const OrderedEvent> events,
                       const std::set<Address>& releases, DepthPrefix& prefix) try {
    using call_detail::require;
    auto& proof = prefix.proof;
    const auto words = input.words;
    size_t cursor = prefix.call + 2;
    require(i + 1 < body.size());
    auto take = [&](Word header) -> const Packet& {
        require(cursor <= i && words[body[cursor].offset] == header);
        return body[cursor++];
    };
    auto barrier = [&] {
        // A partial flush starts with the same event but lacks the second.
        require(take(0xc0004600).payload[0] == 0x407 && take(0xc0004600).payload[0] == 0x410);
        cursor += graphics_barrier_packets - 2;
    };
    auto launch = [&](Word side) {
        const Word users = side ? 16 : 12;
        const auto& table = take(0xc0036300);
        const auto& bank = take(users == 12 ? 0xc00c7600 : 0xc0107600);
        require(bank.payload[0] == 0x240);
        if (side == 1) barrier();
        const auto& packet = take(0xc0031500);
        require(packet.payload[3] == 0x41);
        const CommandEvent* event = &grid;
        if (packet.offset != grid.offset) {
            const auto it = std::ranges::find_if(events, [&](const OrderedEvent& item) {
                const auto* e = std::get_if<CommandEvent>(&item);
                return e && e->offset == packet.offset;
            });
            require(it != events.end());
            event = &std::get<CommandEvent>(*it);
        }
        require(event->kind == CommandKind::dispatch && event->state &&
                fresh_compute_table(words, table, users, *event->state, releases));
        const BufferRange owner{table.address, table.pairs.size()*sizeof(Word)};
        proof.exact(owner);
        // verified_child protected every parent and taken-child table.
        // Only this packet may refer to the allocation as a table.
        require(std::ranges::count_if(proof.inputs, [&](BufferRange read) {
            return call_detail::overlaps(owner, read);
        }) == 1);
        const auto u = bank.payload.subspan(1);
        if (side) {
            const auto target = volume_store(proof, *event, u, side);
            proof.exact(target);
            proof.record_write(target);
        } else {
            proof.record_write(proof.store(*event, u));
            const auto tail = words.subspan(take(0xc0004600).offset);
            require(tail.size() >= partial_flush.size() &&
                    std::ranges::equal(tail.first(partial_flush.size()), partial_flush));
            ++cursor;
        }
    };
    barrier();
    take(0xc0039f00);
    launch(0);
    barrier();
    launch(0);
    launch(1);
    launch(16);

    // No consumer can use the pre-store snapshots beyond the release.
    // A following wait requires a separate history proof.
    require(cursor == i+1 && (i+2 == body.size() || words[body[i+2].offset] == 0xc0021018));
    owned_release(words, body[cursor], proof);
    return true;
} catch (const Error&) {
    return false;
} catch (const std::runtime_error&) {
    return false;
}

bool terminated_marker(const Packet& p) {
    // scoped_copy::append_marker zero-pads the terminated text to a word.
    bool terminated = false;
    for (Word word : p.payload) {
        if (terminated) return false;
        for (unsigned byte = 0; byte < 4; ++byte, word >>= 8) {
            if (!(word & 0xff)) terminated = true;
            else if (terminated) return false;
        }
    }
    return terminated;
}

// Return only the enclosed sync packets for the marked direct runs in
// scoped_indexed_plan.hpp. Reduction already checked the table resource,
// command aliases and dispatches, and froze each grid's register state.
std::span<const Packet> marked_grid_flush(std::span<const Word> words,
                                         std::span<const Packet> packets, size_t i, bool image) {
    bool partial = image;
    if (!image) {
        if (i < 3) return {};
        const bool paired = words[packets[i-2].offset] == 0xc00c7600;
        const size_t prefix = paired ? 5 : 3;
        if (i < prefix) return {};
        const auto& table = packets[i-prefix];
        if (!direct_sh_table(words, table)) return {};
        // The second launch inherits the SH table but replaces all twelve users.
        for (size_t j = i-prefix+1; j < i; j += 2) {
            const auto& bank = packets[j];
            const auto& grid = packets[j+1];
            if (words[bank.offset] != (paired ? 0xc00c7600 : 0xc0087600) || bank.payload[0] != 0x240 ||
                words[grid.offset] != 0xc0031500 || grid.payload[3] != 0x41)
                return {};
        }
        partial = paired;
    }

    constexpr std::array<Word, 15> flush{
        0xc0004600, 0x407,
        0xc0004600, 0x410,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x380,
        0xc0017904, 0x342, 0xc2000000};
    const auto expected = std::span{flush}.subspan(partial ? 0 : 2);
    const auto tail = words.subspan(packets[i].offset + 1 + packets[i].payload.size());
    if (tail.size() < expected.size() ||
        !std::ranges::equal(tail.first(expected.size()), expected)) return {};
    return packets.subspan(i+1, partial ? 3 : 2);
}

// Decode only the forms emitted by runtime/agc_{event,scratch,patch,acquire}.hpp.
// Compare the entire header, including the special 0x04 flags on both DCB tags.
SyncEvent decode_generic_standalone(const Packet& p, Word header) {
    const auto w = p.payload;
    if (w.size() != 7) throw Error{"invalid_standalone_packet", p.offset};
    std::array<Word, 7> raw{};
    std::ranges::copy(w, raw.begin());
    if (header == 0xc0065800u) {
        if ((w[0] & ~0x86007fc0u) || w[2] > 0xff || w[4] > 0xffffff || w[5] > 0xffff ||
            (w[6] & ~0x7ffffu) || ((w[6] & 0x4000u) && !(w[6] & 0x8000u)))
            throw Error{"invalid_standalone_acquire", p.offset};
        const auto blocks = uint64_t(w[1]) | (uint64_t(w[2]) << 32);
        const auto page = uint64_t(w[3]) | (uint64_t(w[4]) << 32);
        const bool whole = (w[0] & 0x04004000u) != 0;
        if (whole ? (page != 1 || blocks != (uint64_t{1} << 40) - 2) : false)
            throw Error{"invalid_standalone_acquire", p.offset};
        return {SyncOp::standalone_acquire, p.offset, page << 8, blocks << 8,
                uint32_t(w[5]), w[6], w[0], raw, 0};
    }
    if (header == 0xc0064900u) {
        constexpr Word action_mask = 0x3f | 0x700 | 0xfff000 | 0x06000000;
        if ((w[0] & ~action_mask) || (w[1] & ~0xe7030000u) || w[6] > 0x7ffffff)
            throw Error{"invalid_standalone_release", p.offset};
        const auto index = (w[0] >> 8) & 7;
        const auto encoded_action = w[0] & 0x3f;
        const auto control = (w[0] >> 12) & 0xfff;
        if ((index != 5 && index != 6) || (encoded_action >= 0x2f && index != 6) ||
            ((control & 0x300) == 0x100))
            throw Error{"invalid_standalone_release", p.offset};
        const auto address = uint64_t(w[2]) | (uint64_t(w[3]) << 32);
        const auto value = uint64_t(w[4]) | (uint64_t(w[5]) << 32);
        const auto interrupt = (w[1] >> 24) & 7;
        const auto data_select = (w[1] >> 29) & 7;
        const auto bad_alignment = address &&
            ((data_select == 2 || data_select == 3) ? (address % 8 != 0) : (address % 4 != 0));
        if (interrupt == 4 ? (address || value) : (data_select == 5 ? (w[5] != 0) : false) ||
            (interrupt != 4 && bad_alignment))
            throw Error{"invalid_standalone_release", p.offset};
        return {SyncOp::standalone_release, p.offset, address, 0, 0, w[1], w[0], raw, value};
    }
    throw Error{"unsupported_sync", p.offset};
}

// Both graphics barriers have the same ordered scratch effects. Keep
// original packet offsets and cache controls, including both WRITE_DATA acquires.
void record_scratch(std::span<const Packet> packets, Address label, std::vector<OrderedEvent>& ordered) {
    ordered.emplace_back(SyncEvent{SyncOp::nop, packets[0].offset, label, 32});
    SyncEvent clear{SyncOp::write_data, packets[1].offset, label, 4};
    // Immediate DMA is journaled as a symbolic dword write, never executed.
    std::ranges::copy(packets[1].payload, clear.standalone_words.begin());
    ordered.emplace_back(clear);
    ordered.emplace_back(SyncEvent{SyncOp::release_mem, packets[2].offset, label, 4, 1, 0, packets[2].payload[0]});
    ordered.emplace_back(SyncEvent{SyncOp::wait_begin, packets[3].offset, label, 4});
    ordered.emplace_back(SyncEvent{SyncOp::wait_reg_mem, packets[4].offset, label, 4, 1, UINT32_MAX});
    ordered.emplace_back(SyncEvent{SyncOp::wait_end, packets[5].offset});
    for (const auto& acquire : packets.subspan(6))
        ordered.emplace_back(decode_generic_standalone(acquire, 0xc0065800));
}

// The zero-initialized subset of indexed_write_label. Require ownership
// by this physical NOP even if every address in a forged sequence agrees.
bool record_marked_barrier(std::span<const Word> words, Address commands,
                           std::span<const Packet> packets, std::vector<OrderedEvent>& ordered) {
    if (!commands || packets.size() < 12) return false;
    const auto at = packets.front().offset;
    const auto nop = at + 6;
    const Address label = (commands + nop * 4 + 11) & ~Address{7};
    const Word lo = Word(label), hi = Word(label >> 32);
    const Word blocks = ((lo & 255) + 32 + 255) / 256;
    const auto gcr = packets[10].payload.back();
    if (gcr != 0x300 && gcr != 0x320) return false;
    const std::array<Word, 62> envelope{
        0xc0004600, 0x407, 0xc0004600, 0x410, 0xc0004600, 0x2e,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0033700, 0x100200, lo, hi, 0,
        0xc0064900, 0x52d, 0x20010000, lo, hi, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi, lo,
        0xc0053c00, 0x13, lo, hi, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x80000000, blocks, 0, Word(label >> 8), Word(label >> 40), 0x19, 0x9000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, gcr,
        0xc0017904, 0x342, 0xc2000000};
    const auto remaining = words.subspan(at);
    if (remaining.size() < envelope.size() ||
        !std::ranges::equal(remaining.first(envelope.size()), envelope)) return false;
    for (const auto& event : packets.first(3))
        ordered.emplace_back(SyncEvent{SyncOp::event_write, event.offset, 0, 0, event.payload[0]});
    record_scratch(packets.subspan(3, 8), label, ordered);
    return true;
}

// The contiguous, zero-initialized subset of indexed_barrier and
// decode_scoped_graphics_sync. No restores, external labels or range grants.
// Validate the entire envelope before recording even the first event.
bool record_graphics_barrier(std::span<const Word> words, Address commands,
                             std::span<const Packet> packets, std::vector<OrderedEvent>& ordered,
                             Word flip_gcr = 0) {
    if (!commands) return false;
    const auto at = packets.front().offset;
    const auto tail = words.subspan(at);
    const auto nop = at + 8;
    const Address label = (commands + nop * 4 + 11) & ~Address{7};
    const Word lo = Word(label), hi = Word(label >> 32);
    // Ordinary barriers retain their two graphics GCRs. After a checked
    // flip each barrier has a single, position-specific cache operation.
    if (!flip_gcr && (tail.size() < 55 || (tail[54] != 0x103c0 && tail[54] != 0x103e0))) return false;
    const Word gcr = flip_gcr ? flip_gcr : tail[54];
    const std::array<Word, 55> expected{
        0xc0004600, 0x407, 0xc0004600, 0x410, 0xc0004600, 0x2e, 0xc0004600, 0x2c,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0xc0000000, 0, 0, lo, hi, 4,
        0xc0064900, 0x06000514, 0x20000000, lo, hi, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi, lo,
        0xc0053c00, 0x06000013, lo, hi, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, gcr};
    const auto mismatch = std::ranges::mismatch(expected, tail);
    if (mismatch.in1 != expected.end()) {
        if (!flip_gcr) return false;
        if (mismatch.in2 == tail.end()) throw Error{"incomplete_sync", words.size()};
        const auto offset = at + (mismatch.in2 - tail.begin());
        const auto next = std::ranges::upper_bound(packets, offset, {}, &Packet::offset);
        throw Error{"unsupported_sync", next[-1].offset};
    }

    for (const auto& event : packets.first(4))
        ordered.emplace_back(SyncEvent{SyncOp::event_write, event.offset, 0, 0, event.payload[0]});
    record_scratch(packets.subspan(4, 7), label, ordered);
    return true;
}

// The two barriers each own one aligned scratch label inside the protected
// parent. Only the final timestamp and interrupt may write external memory.
void record_flip_sync(std::span<const Word> words, Address commands, std::span<const Packet> packets,
                      call_detail::Evidence& proof, std::vector<OrderedEvent>& ordered) {
    for (Word gcr : {0x103e0u, 0x1c3e1u}) {
        if (packets.empty()) throw Error{"incomplete_sync", words.size()};
        if (!record_graphics_barrier(words, commands, packets, ordered, gcr))
            throw Error{"unsupported_sync", packets.front().offset};
        packets = packets.subspan(graphics_barrier_packets);
    }
    for (Word control : {0x60000000u, 0x42000000u}) {
        if (packets.empty()) throw Error{"incomplete_sync", words.size()};
        const auto& release = packets.front();
        try {
            owned_release(words, release, proof, control);
        } catch (const Error&) {
            throw Error{"unsupported_sync", release.offset};
        }
        auto event = decode_generic_standalone(release, words[release.offset]);
        event.bytes = 8;
        ordered.emplace_back(event);
        packets = packets.subspan(1);
    }
    if (!packets.empty()) throw Error{"unsupported_operation", packets.front().offset};
}

SyncEvent decode_sync(const Packet& p, Word header, Address commands) {
    const auto w = p.payload;
    const auto at = p.offset;
    switch (header) {
    case 0xc0004600:
        if (w[0] == 0x410 || w[0] == 46 || w[0] == 44)
            return {SyncOp::event_write, at, 0, 0, w[0]};
        break;
    case 0xc0081000:
        if (std::ranges::all_of(w, [](Word v){ return !v; })) {
            const auto label = (commands + at * 4 + 11) & ~Address{7};
            return {SyncOp::nop, at, label, 32};
        }
        break;
    case 0xc0033700:
        if (w[0] == 0x100200 && !w[3])
            return {SyncOp::write_data, at, pointer(w.subspan(1)), 4, w[3]};
        break;
    case 0xc0064900:
        if ((w[0] == 0x514 || w[0] == 0x52d) && w[1] == 0x20010000 && w[4] == 1 && !w[5] && !w[6])
            return {SyncOp::release_mem, at, pointer(w.subspan(2)), 4, w[4], 0, w[0]};
        break;
    case 0xc0027904:
        if (w[0] == 0x342 && (w[1] >> 16) == 0xc801)
            return {SyncOp::wait_begin, at, (Address(w[1] & 0xffff) << 32) | w[2], 4};
        break;
    case 0xc0053c00:
        if (w[0] == 0x13 && w[3] == 1 && w[4] == UINT32_MAX && w[5] == 0x19)
            return {SyncOp::wait_reg_mem, at, pointer(w.subspan(1)), 4, w[3], w[4]};
        break;
    case 0xc0017904:
        if (w[0] == 0x342 && w[1] == 0xc8000000) return {SyncOp::wait_end, at};
        break;
    case 0xc0065800:
        if (w[0] == 0x80000000 && (w[1] == 1 || w[1] == 2) && !w[2] && w[4] <= 0xff &&
            w[5] == 0x19 && w[6] == 0x9000)
            return {SyncOp::acquire_range, at, pointer(w.subspan(3)) << 8, w[1] * 256, 0, w[6]};
        if (w[0] == 0x7fc0 && w[1] == 0xfffffffe && w[2] == 0xff && w[3] == 1 && !w[4] &&
            w[5] == 0x19 && (w[6] == 0x320 || w[6] == 0xc3a1))
            return {SyncOp::acquire_global, at, 256, pointer(w.subspan(1)) << 8, 0, w[6]};
        break;
    default:
        throw Error{"unsupported_operation", at};
    }
    throw Error{"unsupported_sync", at};
}

}

std::vector<CommandEvent> CommandReducer::reduce(Submission input) {
    return reduce_impl(input, 0, nullptr);
}

std::vector<OrderedEvent> CommandReducer::reduce_ordered(Submission input, Address commands,
                                                          DrawSupport support) {
    std::vector<OrderedEvent> ordered;
    reduce_impl(input, commands, &ordered, nullptr, FramePolicy::profiled, support);
    return ordered;
}

std::vector<OrderedEvent> CommandReducer::reduce_generic_ordered(Submission input, Address commands) {
    std::vector<OrderedEvent> ordered;
    reduce_impl(input, commands, &ordered, nullptr, FramePolicy::generic, DrawSupport::mixed);
    return ordered;
}

FrameCommands CommandReducer::reduce_frame(Submission input, Address commands, FramePolicy policy) {
    FrameCommands frame{};
    reduce_impl(input, commands, &frame.events, &frame, policy);
    return frame;
}

std::vector<CommandEvent> CommandReducer::reduce_impl(Submission input, Address commands,
                                                       std::vector<OrderedEvent>* ordered,
                                                       FrameCommands* frame, FramePolicy policy,
                                                       DrawSupport support,
                                                       const std::function<void(std::span<const Word>)>& depth,
                                                       const WaitProof& wait, const FlipProof& flip,
                                                       const SetupProof& setup) try {
    auto current = state;
    std::shared_ptr<RegisterFile> pending;
    std::vector<CommandEvent> events;
    SyncState sync;
    if (ordered && (commands % 4 || commands >= (Address{1} << 48) ||
                    input.words.size_bytes() > (Address{1} << 48) - commands))
        throw Error{"invalid_command_range", 0, commands, input.words.size_bytes(), "metadata"};
    auto emit = [&](CommandEvent event) {
        // Only the history reader can prove a launch against this exact
        // frozen state. Reject before publishing the event on failure.
        if (setup.packet && (!setup.launch || !setup.launch(event)))
            throw Error{"unproven_launch_writes", event.offset};
        if (ordered) ordered->emplace_back(event);
        else events.push_back(event);
        pending.reset();
    };
    const auto packets = inspect(input);
    std::span<const Packet> body = packets;
    if (frame) {
        const bool reset_packet = !body.empty() && input.words[0] == 0xc0001200;
        if ((!reset_packet && policy != FramePolicy::generic) ||
            (reset_packet && body[0].payload[0] > 15))
            throw Error{"unsupported_frame_reset", 0};
        const size_t flip_index = reset_packet ? 1 : 0;
        const size_t flip_offset = reset_packet ? 2 : 0;
        const size_t prefix_count = flip_index + 1;
        if (body.size() < prefix_count || input.words[flip_offset] != 0xc004105c)
            throw Error{reset_packet ? "unsupported_frame_flip" : "unsupported_frame_reset", flip_offset};
        const auto w = body[flip_index].payload;
        const auto argument = pointer(w.subspan(3));
        // Generic decoding records a positive port and nonnegative slot.
        // Only the consumer has the current registration for this submission.
        const bool valid_request = policy == FramePolicy::generic
            ? w[0] && w[0] <= INT32_MAX && w[1] <= INT32_MAX
            : w[0] == 1 && w[1] <= 1;
        if (!valid_request || w[2] != 1 || argument)
            throw Error{"unsupported_frame_flip", flip_offset};
        if (body.size() == prefix_count) throw Error{"missing_frame_body", input.words.size()};
        frame->reset_state = reset_packet ? body[0].payload[0] : no_frame_reset_packet;
        frame->flip = {body[flip_index].offset, w[0], w[1], w[2], argument};
        current.reset(); // Commit the reset only if the entire body is valid.
        auto packet_count = body.size() - prefix_count;
        if (policy == FramePolicy::generic) {
            const auto& terminal = body.back();
            if (input.words[terminal.offset] == 0xc0021018u) {
                if (terminal.payload.size() != 3 || terminal.payload[2])
                    throw Error{"invalid_rendering_wait", terminal.offset};
                frame->rendering_wait = RenderingWaitRequest{
                    terminal.offset, terminal.payload[0], terminal.payload[1]};
                --packet_count;
            }
        }
        // Retain the original command base and extent for label and alias checks.
        body = body.subspan(prefix_count, packet_count);
    }
    const bool mixed = support == DrawSupport::mixed;
    Address remaining = generic_vertex_budget;
    auto writable = [&]() -> RegisterFile& {
        if (!pending) {
            pending = current ? std::make_shared<RegisterFile>(*current)
                              : std::make_shared<RegisterFile>();
            current = pending;
        }
        return *pending;
    };
    // Only adjacent marked image runs can retain their SH table. Packet
    // indices expire on any intervening operation, including a register write.
    size_t image_marker = body.size(), replacement_bank = body.size();
    auto marker = [&](size_t i) {
        return i < body.size() && (input.words[body[i].offset] & 0xc000ffff) == 0xc000102c;
    };
    // A scratch write requires command ownership throughout the
    // submission. Index reads and standalone releases can also alias it.
    auto overlaps_commands = [&](Address address, size_t bytes) {
        return bytes && (address < commands ? commands - address < bytes
                                             : address - commands < input.words.size_bytes());
    };
    size_t indexed_marker = body.size(), delayed_grid = body.size();
    size_t prelaunch_event = body.size(), validated_cache = body.size();
    std::set<Address> releases;
    // A journal-proven wait can authorize a terminal call after the
    // volume stores or the indexed draws. Neither path permits nesting.
    bool called = false;
    DepthPrefix prefix;
    size_t volume_wait = body.size(), terminal_call = body.size();
    bool scratch_owned = false, command_alias = false;
    auto check_alias = [&](Address address, size_t bytes, size_t offset) {
        if (!overlaps_commands(address, bytes)) return;
        if (scratch_owned) throw Error{"sync_label", offset, address, bytes};
        command_alias = true;
    };
    auto owns_commands = [&] {
        if (!scratch_owned && std::ranges::any_of(input.snapshots, [&](const Snapshot& r) {
                return overlaps_commands(r.address, r.data.size());
            })) command_alias = true;
        return !command_alias;
    };
    auto record_flush = [&](std::span<const Packet> flush) {
        // Keep 0x407 local to validated runs, outside generic sync decoding.
        for (const auto& event : flush.first(flush.size()-1))
            ordered->emplace_back(SyncEvent{SyncOp::event_write, event.offset, 0, 0, event.payload[0]});
        const auto& acquire = flush.back();
        ordered->emplace_back(decode_generic_standalone(acquire, input.words[acquire.offset]));
    };
    for (size_t i = 0; i < body.size(); ++i) {
        const auto& p = body[i];
        const auto header = input.words[p.offset];
        // The adjacent queue proof checks the wait against the original
        // packet order and the releases already reduced on this queue.
        // Keep one register file, command extent and sync stream throughout.
        if (setup.packet) {
            setup.packet(i, *ordered);
            if (header == 0xc0021018 && !sync.active() && !p.payload[2]) continue;
        }
        // Only the checked return and reset can reach this terminal flip.
        // Reserve its entire allocation against both child and parent reads,
        // prior stores and every trailing release. No display data is sampled.
        if (i == terminal_call + 2) {
            if (!flip || header != 0xc004105c) throw Error{"unsupported_operation", p.offset};
            const auto w = p.payload;
            const auto slot = flip({p.offset, w[0], w[1], w[2], pointer(w.subspan(3))});
            auto& proof = prefix.proof;
            try {
                proof.separate(slot);
                // The indexed color slot was already proved and written.
                // Its pre-draw snapshot is absent from the call's view.
                if (!setup.packet) proof.read_exact(slot);
            } catch (const Error&) {
                throw Error{"unsupported_operation", p.offset};
            }
            record_flip_sync(input.words, commands, body.subspan(i+1), proof, *ordered);
            break;
        }
        if (i == volume_wait && wait) {
            // depth_volume_grid proved the preceding timestamp allocation.
            // Its ordinary sync event must still own that exact parent packet.
            const auto* prior = std::get_if<SyncEvent>(&ordered->back());
            auto& proof = prefix.proof;
            if (!prior || prior->kind != SyncOp::standalone_release ||
                prior->offset != body[i-1].offset || prior->address != proof.writes.back().address ||
                header != 0xc0021018 || p.payload[2] || i+1 == body.size())
                throw Error{"unsupported_operation", p.offset};

            const auto& next = body[i+1];
            try {
                owned_release(input.words, next, proof);
            } catch (const Error&) {
                throw Error{"invalid_wait_release", next.offset};
            }
            wait({p.offset, p.payload[0], p.payload[1]}, proof.writes);
            ordered->emplace_back(decode_generic_standalone(next, input.words[next.offset]));

            // Leave both SET_PREDICATION packets to the normal state
            // reducer. verified_child checks the complete triplet.
            ++i;
            if (i+1 == body.size()) break;
            if (i+2 >= body.size() || input.words[body[i+1].offset] != 0xc0022000 ||
                input.words[body[i+2].offset] != 0xc0023f01)
                throw Error{"unsupported_operation", body[i+1].offset};
            terminal_call = i+2;
            continue;
        }
        if (!frame && policy == FramePolicy::generic && !sync.active() && marker(i)) {
            if (!terminated_marker(p)) throw Error{"unsupported_operation", p.offset};
            if (i == indexed_marker) {
                if (!owns_commands() || !record_marked_barrier(input.words, commands, body.subspan(i+1), *ordered))
                    throw Error{"unsupported_operation", p.offset};
                scratch_owned = true;
                i += 12; // Three events, eight scratch packets and the marker pop.
                continue;
            }
            const auto flush = marked_grid_flush(input.words, body, i, i == image_marker);
            if (flush.empty()) throw Error{"unsupported_operation", p.offset};
            record_flush(flush);
            const bool image = i == image_marker;
            i += flush.size() + 1;
            if (image) {
                if (marker(i+1)) image_marker = i+1;
                else replacement_bank = i+1;
            }
            continue;
        }
        const auto packet = input.words.subspan(p.offset, 1 + p.payload.size());
        const bool draw_op = p.opcode == 0x2d || p.opcode == 0x35 || p.opcode == 0x27;
        auto write = [&](Word bank, Word index, Word value) {
            if (index >= bank_size || (allowed && !allowed(bank + index)))
                throw Error{"unsupported_register", p.offset};
            const auto reg = bank + index;
            if (current && current->get(reg) == value) return;
            writable().set(reg, value);
            if (reg == uc + 0x243) pending->draw.type = value;
        };
        if (!frame && mixed && policy == FramePolicy::generic && header == 0xc0023f01 &&
            !sync.active() && (!called || i == terminal_call) && owns_commands()) {
            try {
                const auto child = verified_child(input, commands, body, i, *ordered, releases, prefix,
                                                  setup.call_input);
                const auto memory = setup.packet ? prefix.proof.memory : input.snapshots;
                if (!child.empty() && return_from_child(child, memory, writable(), write, depth))
                    prefix.call = i;
                if (setup.packet) terminal_call = i;
                called = true;
                continue;
            } catch (const std::runtime_error&) {
                throw Error{"unsupported_operation", p.offset};
            } catch (const Error& error) {
                throw Error{error.reason, p.offset};
            }
        }
        if ((header & 0xff) && !(ordered && p.opcode == 0x79) && !(mixed && draw_op))
            throw Error{"unsupported_operation", p.offset};
        // Indirect tables are read from the pre-execution snapshots. A table
        // aliasing the mutable command buffer could see a stale scratch label.
        if (ordered && overlaps_commands(p.address, p.pairs.size() * sizeof(Word)))
            throw Error{"sync_table_alias", p.offset, p.address, p.pairs.size() * sizeof(Word)};
        auto draw_state = current ? current->draw : DrawState{};
        const bool updated = mixed && draw_state.update(packet, p.offset);
        const bool direct = mixed && !(header & 0xff) && (p.opcode == 0x69 || p.opcode == 0x79);
        if (sync.active() && (updated || draw_op || direct || p.opcode == 0x76 ||
                              !p.pairs.empty() || p.opcode == 0x15))
            throw Error{"sync_order", p.offset};
        if (updated) {
            if (p.opcode == 0x7a) write(uc, 0x243, draw_state.type);
            else writable().draw = draw_state;
            continue;
        }
        const auto w = p.payload;
        if (direct || p.opcode == 0x76) {
            const auto bank = p.opcode == 0x69 ? cx : p.opcode == 0x76 ? sh : uc;
            // UC 0x342 carries queue control tags, not plain register data.
            if (w.size() < 2 || w[0] >= bank_size || w.size() - 1 > bank_size - w[0] ||
                (bank == uc && w[0] <= 0x342 && w.size() - 1 > 0x342 - w[0]))
                throw Error{"unsupported_register", p.offset};
            for (Word i = 1; i < w.size(); ++i) write(bank, w[0] + i - 1, w[i]);
            continue;
        }
        switch (p.opcode) {
        case 0x9f:
        case 0x63:
        case 0x64: {
            const auto bank = p.opcode == 0x9f ? cx : p.opcode == 0x63 ? sh : uc;
            for (std::size_t i = 0; i < p.pairs.size(); i += 2)
                write(bank, p.pairs[i], p.pairs[i+1]);
            break;
        }
        case 0x27: case 0x35: case 0x2d: {
            if (!mixed && p.opcode != 0x2d) throw Error{"unsupported_operation", p.offset};
            const auto operands = draw_state.decode(packet, p.offset);
            CommandEvent draw{CommandKind::draw, p.offset, operands.count, current};
            draw.packet = operands;
            const auto work = Address(draw.count) * operands.instances;
            if (mixed) {
                if (work > remaining || (operands.automatic && !generic_draw_range(draw.count, draw.first_vertex())))
                    throw Error{"unsupported_draw", p.offset};
                remaining -= work;
            } else {
                const bool range = policy == FramePolicy::generic
                    ? generic_draw_range(draw.count, draw.first_vertex())
                    : ordered_draw_range(draw.count, draw.first_vertex());
                if (!range || (!ordered && draw.count != 3) || operands.initiator != 2 || operands.instances != 1)
                    throw Error{"unsupported_draw", p.offset};
            }
            if (!frame && policy == FramePolicy::generic && !operands.automatic) {
                check_alias(operands.address, operands.bytes, p.offset);
                if (!operands.predicated && !operands.initiator && !(draw_state.type & 0xc0))
                    indexed_marker = i+1;
            }
            draw.reduced_offset = draw.offset;
            draw.reduced_state = current;
            emit(draw);
            break;
        }
        case 0x15:
            // Check even a flattened grid before the ordinary 1D fallback.
            if (prefix.call && (input.words[body[i-1].offset] == 0xc0107600 ||
                                (current && current->get(sh+0x213) == 0xba0 &&
                                 i+1 < body.size() && input.words[body[i+1].offset] == 0xc0064900))) {
                if (w.size() != 4 || !owns_commands()) throw Error{"unsupported_dispatch", p.offset};
                CommandEvent grid{CommandKind::dispatch, p.offset, w[0], current, false, w[1], w[2]};
                if (!depth_volume_grid(input, body, i, grid, *ordered, releases, prefix))
                    throw Error{"unsupported_dispatch", p.offset};
                volume_wait = i + 2;
                emit(grid);
                continue;
            }
            if (!frame && policy == FramePolicy::generic && w.size() == 4 && w[2] > 1 &&
                current && leading_volume_grid(input.words, body, i, *current, releases) && owns_commands()) {
                emit({CommandKind::dispatch, p.offset, w[0], current, false, w[1], w[2]});
                continue;
            }
            // agc_compute_dispatch may also set USE_THREAD_DIMENSIONS.
            if (w.size() != 4 || !w[0] || !w[1] || w[2] != 1 ||
                (w[3] != 0x41 && w[3] != 0x61))
                throw Error{"unsupported_dispatch", p.offset};
            // Unmarked direct runs in scoped_indexed_plan own different
            // flushes. Only the nine-user form requires a preceding draw.
            if (!frame && policy == FramePolicy::generic && i >= 2 &&
                w[3] == 0x41 && w[0] <= UINT32_MAX / w[1] && body[i-1].payload[0] == 0x240) {
                constexpr std::array<Word, 12> full{
                    0xc0004600, 0x407, 0xc0004600, 0x410,
                    0xc0065800, 0x02007fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x8000};
                const auto bank = input.words[body[i-1].offset];
                const auto tail = input.words.subspan(p.offset + 5);
                auto matches = [&](Word users, std::span<const Word> flush) {
                    return tail.size() >= flush.size() && std::ranges::equal(tail.first(flush.size()), flush) &&
                           fresh_compute_table(input.words, body[i-2], users, *current, releases) && owns_commands();
                };
                if ((bank == 0xc0097600 && indexed_marker < i && matches(9, full)) ||
                    (bank == 0xc00c7600 && matches(12, partial_flush))) {
                    const size_t packets = bank == 0xc0097600 ? 3 : 2;
                    emit({CommandKind::dispatch, p.offset, w[0], current, false, w[1], w[2]});
                    record_flush(body.subspan(i+1, packets));
                    i += packets;
                    continue;
                }
            }
            // independent_direct_run permits an immediate fourteen-user
            // replacement only when that grid has its own marked flush.
            if (!frame && policy == FramePolicy::generic && w[3] == 0x41 && i >= 2 &&
                input.words[body[i-1].offset] == 0xc00e7600 && body[i-1].payload[0] == 0x240 &&
                (direct_sh_table(input.words, body[i-2]) ||
                 (i-1 == replacement_bank && marker(i+1))) &&
                w[0] <= UINT32_MAX / w[1]) {
                image_marker = i+1;
            } else if (w[1] != 1 && (i != delayed_grid || w[3] != 0x41 || w[0] > UINT32_MAX / w[1])) {
                throw Error{"unsupported_dispatch", p.offset};
            }
            emit({CommandKind::dispatch, p.offset, w[0], current, w[3] == 0x61, w[1], w[2]});
            break;
        default:
            if (!ordered) throw Error{"unsupported_operation", p.offset};
            if (i == prelaunch_event && !sync.active() && current &&
                prelaunch_cache_pair(input.words, body, i, *current, releases)) {
                validated_cache = i;
                record_flush(body.subspan(i, 2));
                ++i;
                continue;
            }
            if (policy == FramePolicy::generic && !sync.active() &&
                (header == 0xc0065800u || header == 0xc0064900u)) {
                const auto event = decode_generic_standalone(p, header);
                if (!frame && event.kind == SyncOp::standalone_release && event.address) {
                    check_alias(event.address, 8, p.offset);
                    releases.insert(event.address);
                }
                ordered->emplace_back(event);
                continue;
            }
            if (!frame && policy == FramePolicy::generic && !sync.active() &&
                header == 0xc0004600 && w[0] == 0x407 && owns_commands()) {
                if (current && direct_run_flush(input.words, body, i, *current, releases,
                                                *ordered, validated_cache)) {
                    record_flush(body.subspan(i, 2));
                    ++i;
                    continue;
                }
                if (!record_graphics_barrier(input.words, commands, body.subspan(i), *ordered))
                    throw Error{"unsupported_sync", p.offset};
                scratch_owned = true;
                // These eleven packets journal only sync effects. No SH write
                // can intervene, and only the immediately following grid qualifies.
                const auto next = i + graphics_barrier_packets;
                // Only one SH table may separate this validated barrier
                // from the event. The table is applied by the normal loop.
                prelaunch_event = next + 1;
                if (i >= 2 && next < body.size() && input.words[body[next].offset] == 0xc0031500 &&
                    body[next].payload[1] > 1 && input.words[body[i-1].offset] == 0xc00e7600 &&
                    body[i-1].payload[0] == 0x240 &&
                    fresh_compute_table(input.words, body[i-2], 14, *current, releases)) {
                    delayed_grid = next;
                }
                i = next - 1;
                continue;
            }
            const auto event = decode_sync(p, header, commands);
            sync.advance(event, SyncState::Mode::validate);
            ordered->emplace_back(event);
        }
    }
    sync.finish();
    state = current;
    return events;
} catch (Error& e) {
    if (!e.stage) e.at_word("packet", input.words);
    throw;
}

Triangle decode_triangle(Submission input) try {
    if (input.words.size() > 65536) throw Error{"invalid_count", 0, 0, 0, "metadata"};
    const Memory memory(input.snapshots);
    // Synthetic registers: clear, blend, texture low/high, linear RGBA8 tag.
    std::array<Word, 5> registers{};
    std::bitset<5> written;
    std::size_t address_offset = 0;
    Triangle state{};
    enum class Stage { setup, release, done };
    auto stage = Stage::setup;
    // Validate each operation before parsing any later packet header.
    for (std::size_t cursor = 0; cursor < input.words.size();) {
        auto p = next_packet(input.words, cursor);
        const bool allowed = stage == Stage::setup ? (p.opcode == 0x76 || p.opcode == 0x2d)
                                                    : stage == Stage::release && p.opcode == 0x49;
        if (!allowed || (input.words[p.offset] & 0xff))
            throw Error{"unsupported_operation", p.offset};
        std::size_t budget = 0;
        validate(p, memory, budget);
        auto w = p.payload;
        if (p.opcode == 0x76) {
            auto index = p.first_register - 0x2c00;
            for (Word value : w.subspan(1)) {
                if (index >= registers.size() || (index == 1 && value > 1) ||
                    (index == 4 && value != 1))
                    throw Error{"unsupported_state", p.offset};
                if (index == 2 || index == 3) address_offset = p.offset;
                registers[index] = value;
                written.set(index++);
            }
        } else if (p.opcode == 0x2d) {
            if (!written.all()) throw Error{"incomplete_state", p.offset};
            if (w[0] != 3 || w[1] != 2) throw Error{"unsupported_draw", p.offset};
            state.clear_rgba = registers[0];
            state.source_over = registers[1];
            // Only the final binding is consumed. Diagnose its last address write.
            state.texture_address = pointer(std::span(registers).subspan(2));
            memory.read(state.texture_address, state.texture, address_offset);
            state.count = w[0];
            stage = Stage::release;
        } else {
            if (!w[0] || !std::ranges::all_of(w.subspan(1), [](Word v){ return v == 0; }))
                throw Error{"unsupported_fence", p.offset};
            state.fence = w[0];
            state.fence_offset = p.offset;
            stage = Stage::done;
        }
    }
    if (stage != Stage::done) throw Error{"incomplete_triangle", input.words.size()};
    return state;
} catch (Error& e) {
    if (!e.stage) e.at_word("packet", input.words);
    throw;
}
}
