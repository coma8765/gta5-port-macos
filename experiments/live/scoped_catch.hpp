#pragma once

#include "scoped_thread_exit.hpp"
#include "services/native_libc.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <map>
#include <optional>
#include <vector>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// A bounded subset of the x86-64 Itanium EH ABI. This reader handles one
// resident image and a frame-pointer chain. Never run a guest personality
// or interpret arbitrary DWARF expressions on the host.
class ScopedCatchTable {
    const loader::Mapping& image;
    const loader::Plan& plan;
    cpu::GuestMemory& memory;

    static void require(bool ok) {
        if (!ok) throw std::runtime_error("unsupported_guest_unwind_record");
    }
    static uint64_t add(uint64_t base, int64_t delta) {
        uint64_t value;
        require(!__builtin_add_overflow(base, delta, &value));
        return value;
    }
    // All metadata must be file-backed in a read-only load. Relocated
    // indirect pointers are the only data reads allowed in writable loads.
    uint64_t limit(uint64_t pc, bool data = false) const {
        require(pc >= image.bias);
        const auto offset = pc - image.bias;
        for (const auto& s : image.module.segments)
            if ((s.flags == 4 || (data && s.flags == 6)) && offset >= s.vaddr && offset - s.vaddr < s.filesz)
                return add(pc, s.filesz - (offset - s.vaddr));
        throw std::runtime_error("unbacked_guest_unwind_data");
    }
    template<class T> T read(uint64_t at, uint64_t end) const {
        std::array<uint8_t, sizeof(T)> bytes{};
        require(at <= end && end - at >= sizeof(T) && memory.read(at, bytes) == cpu::CopyResult::ok);
        return std::bit_cast<T>(bytes);
    }
    struct Cursor {
        const ScopedCatchTable& table;
        uint64_t pos, end;
        template<class T> T take() {
            auto result = table.read<T>(pos, end);
            pos += sizeof(T);
            return result;
        }
        uint8_t byte() { return take<uint8_t>(); }
        uint64_t relative() {
            const auto base = pos;
            return add(base, take<int32_t>());
        }
        uint32_t leb() {
            uint32_t value = 0;
            for (unsigned shift = 0; shift <= 28; shift += 7) {
                const auto b = byte();
                require(shift != 28 || b < 16);
                value |= uint32_t(b & 127) << shift;
                if (!(b & 128)) return value;
            }
            throw std::runtime_error("invalid_unwind_leb");
        }
    };

    Cursor record(uint64_t at) const {
        Cursor c{*this, at, limit(at)};
        const auto length = c.take<uint32_t>();
        require(length && length <= 4096 && length <= c.end - c.pos);
        c.end = c.pos + length;
        return c;
    }
    struct Entry { uint64_t start, stop, record; };
    Entry lookup(uint64_t pc) const {
        const auto& h = image.module.eh_frame_hdr;
        require(h && h->flags == 4 && h->filesz >= 12 && h->filesz <= h->memsz);
        const auto base = add(image.bias, h->vaddr);
        require(h->filesz <= limit(base) - base);
        Cursor c{*this, base, base + h->filesz};
        require(c.take<uint32_t>() == 0x3b031b01);
        const auto first = c.relative();
        const auto count = c.take<uint32_t>();
        require(count && count <= (c.end - c.pos) / 8);
        auto start = [&](uint32_t i) { return add(base, read<int32_t>(c.pos + i * 8ull, c.end)); };
        uint32_t lo = 0, hi = count;
        while (lo != hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (start(mid) <= pc) lo = mid + 1;
            else hi = mid;
        }
        require(lo > 0);
        const auto at = add(base, read<int32_t>(c.pos + (lo - 1) * 8ull + 4, c.end));
        const auto begin = start(lo - 1);
        require(at >= first && begin <= pc && (lo == 1 || start(lo - 2) < begin));
        return {begin, lo == count ? UINT64_MAX : start(lo), at};
    }

    bool common(uint64_t address) const {
        auto c = record(address);
        require(c.take<uint32_t>() == 0 && c.byte() == 1 && c.byte() == 'z');
        const auto format = c.byte();
        const bool handler = format == 'P';
        if (handler) require(c.byte() == 'L' && c.byte() == 'R');
        else require(format == 'R');
        require(!c.byte() && c.byte() == 1 && c.byte() == 0x78 && c.byte() == 16);
        if (handler) {
            require(c.byte() == 7 && c.byte() == 0x9b);
            const auto slot = c.relative();
            const auto pc = read<uint64_t>(slot, limit(slot, true));
            require(pc && std::ranges::any_of(plan.bindings, [&](const auto& b) {
                return b.target == slot && b.module == image.name && !b.deferred && b.value == pc &&
                       b.selected && b.selected->source == loader::ProviderSource::runtime &&
                       b.selected->address == pc && b.required.module == "libc.prx" &&
                       b.symbol.substr(0, 11) == services::gxx_personality_nid;
            }));
            require(c.byte() == 0x1b);
        } else require(c.byte() == 1);
        // pcrel sdata4, CFA = RSP+8, return PC = *(CFA-8).
        require(c.byte() == 0x1b && c.byte() == 12 && c.byte() == 7 &&
                c.byte() == 8 && c.byte() == 0x90 && c.byte() == 1);
        while (c.pos < c.end) require(!c.byte());
        return handler;
    }

    struct Rules {
        std::array<uint32_t, 16> saved{};
        uint32_t args{};
    };
    static Rules rules(Cursor c, uint64_t distance) {
        Rules result{};
        uint32_t reg = 7, offset = 8;
        uint64_t location = 0;
        while (c.pos < c.end && location <= distance) {
            const auto op = c.byte();
            if ((op & 0xc0) == 0x40) location += op & 63;
            else if ((op & 0xc0) == 0x80) {
                const auto index = op & 63;
                require(index == 3 || index == 6 || (index >= 12 && index <= 15));
                const auto slots = c.leb();
                require(slots >= 2 && slots <= UINT32_MAX / 8);
                result.saved[index] = slots * 8;
            } else switch (op) {
            case 0: break;
            case 2: location += c.byte(); break;
            case 3: location += c.take<uint16_t>(); break;
            case 4: location += c.take<uint32_t>(); break;
            case 12: reg = c.leb(); offset = c.leb(); break;
            case 13: reg = c.leb(); break;
            case 14: offset = c.leb(); break;
            case 46: result.args = c.leb(); break; // DW_CFA_GNU_args_size
            default: throw std::runtime_error("unsupported_guest_cfi");
            }
        }
        require(reg == 6 && offset == 16 && result.saved[6] == 16);
        return result;
    }

    // Typed LSDA with omitted LPStart, indirect pcrel sdata4 types and
    // ULEB128 call sites. Accept only a first, exact positive type filter.
    // A cleanup on the path to an outer handler must never be skipped.
    struct Handler { uint64_t pc, selector; };
    std::optional<Handler> match(uint64_t table, uint64_t start, uint64_t length,
                                 uint64_t pc, uint64_t type) const {
        Cursor c{*this, table, limit(table)};
        require(c.byte() == 0xff && c.byte() == 0x9b);
        const auto distance = c.leb();
        require(distance <= c.end - c.pos);
        const auto types = c.pos + distance;
        c.end = types;
        require(c.byte() == 1);
        const auto size = c.leb();
        require(size && size <= 65536 && size <= types - c.pos);
        const auto actions = c.end = c.pos + size;
        uint64_t last = 0, landing = 0, action = 0;
        bool covered = false;
        while (c.pos < actions) {
            const uint64_t from = c.leb(), bytes = c.leb(), target = c.leb(), index = c.leb();
            require(from >= last && from + bytes <= length && target < length);
            last = from + bytes;
            if (pc - start >= from && pc - start < last) {
                covered = true;
                landing = target;
                action = index;
            }
        }
        // A covered call with no landing pad and no action can unwind
        // through this frame. A landing pad without an action is a cleanup.
        if (covered && !landing && !action) return std::nullopt;
        if (!landing) throw std::runtime_error("unsupported_guest_cleanup");
        if (!action) return Handler{start + landing, 0};
        require(action <= types - actions);
        const auto filter = read<uint8_t>(actions + action - 1, types);
        require(filter > 0 && filter < 64 && types - actions >= action + 1 + 4 * filter);
        const auto where = types - 4 * filter;
        const auto delta = read<int32_t>(where, types);
        require(delta != 0);
        const auto slot = add(where, delta);
        const auto candidate = read<uint64_t>(slot, limit(slot, true));
        const auto& relocs = image.module.relative;
        auto it = std::ranges::lower_bound(relocs, slot - image.bias, {}, &loader::Relative::vaddr);
        require(it != relocs.end() && it->vaddr == slot - image.bias && it->value(image.bias) == candidate);
        if (!candidate || type != candidate) throw std::runtime_error("unsupported_guest_catch_type");
        require(limit(type, true) - type >= 16);
        return Handler{start + landing, filter};
    }

public:
    ScopedCatchTable(const loader::Mapping& owner, const loader::Plan& p, cpu::GuestMemory& m)
        : image(owner), plan(p), memory(m) {}

    // Restored SysV nonvolatiles, stack, handler and exception selector.
    struct Target { uint64_t sp, bp, bx, r12, r13, r14, r15, landing{}, selector{}; };
    // Check the entire route before the first cleanup changes guest state.
    std::vector<Target> find(const cpu::Registers& r, const cpu::JumpState& j, uint64_t caller,
                uint64_t bottom, uint64_t top) const {
        require(r.rsp >= bottom && r.rsp < top && top - r.rsp >= 8 && r.rsp % 16 == 8 &&
                read<uint64_t>(r.rsp, top) == caller);
        std::vector<Target> route;
        Target t{r.rsp + 8, r.rbp, j.rbx, j.r12, j.r13, j.r14, j.r15};
        for (unsigned depth = 0; depth < 64; ++depth) {
            require(caller && ScopedThreadExit::executable(image, caller - 1));
            const auto pc = caller - 1;
            const auto entry = lookup(pc);
            auto c = record(entry.record);
            const auto link = c.pos;
            const auto back = c.take<uint32_t>();
            require(back && back <= link && c.relative() == entry.start);
            const auto length = c.take<uint32_t>();
            require(length > pc - entry.start && length <= entry.stop - entry.start &&
                    ScopedThreadExit::executable(image, entry.start) &&
                    ScopedThreadExit::executable(image, entry.start + length - 1));
            const bool handler = common(link - back);
            require(c.byte() == (handler ? 4 : 0));
            const auto table = handler ? c.relative() : 0;
            const auto row = rules(c, pc - entry.start);
            require(t.bp >= t.sp && t.bp % 16 == 0 && t.bp <= top && top - t.bp >= 16);
            const auto cfa = t.bp + 16;
            if (handler) {
                if (const auto selected = match(table, entry.start, length, pc, r.rsi)) {
                    require(ScopedThreadExit::executable(image, selected->pc) && row.args <= t.bp - t.sp &&
                            row.args % 16 == 0);
                    auto landing = t;
                    landing.sp += row.args;
                    landing.landing = selected->pc;
                    landing.selector = selected->selector;
                    route.push_back(landing);
                    if (landing.selector) return route;
                }
            }
            auto restore = [&](uint64_t& value, unsigned index) {
                if (const auto offset = row.saved[index]) {
                    require(offset <= cfa - t.sp);
                    value = read<uint64_t>(cfa - offset, top);
                }
            };
            restore(t.bx, 3);
            restore(t.r12, 12);
            restore(t.r13, 13);
            restore(t.r14, 14);
            restore(t.r15, 15);
            restore(t.bp, 6);
            caller = read<uint64_t>(cfa - 8, top);
            t.sp = cfa;
        }
        throw std::runtime_error("guest_unwind_depth");
    }
};

// Service RET enters an immutable guest-only trampoline. All restored
// values and both destinations are validated before the first guest write.
struct ScopedCatch {
    static constexpr std::array<uint8_t, 21> code{
        0x48,0x89,0xc4,                   // mov rsp,rax
        0x5b,0x5d,                         // pop rbx,rbp
        0x41,0x5c,0x41,0x5d,0x41,0x5e,0x41,0x5f, // pop r12..r15
        0x58,0x5a,0x41,0x5b,0x5c,         // pop rax,rdx,r11,rsp
        0x41,0xff,0xe3                    // jmp r11
    };
private:
    using Target = ScopedCatchTable::Target;
    struct Pending {
        uint64_t fs, token, bottom, top;
        const loader::Mapping* image;
        std::vector<Target> route;
        size_t current{};
    };
    std::map<unsigned, Pending> pending;

    static void install(cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
                        uint64_t bottom, uint64_t token, uint64_t stub, const Target& t) {
        auto& memory = engine.memory();
        const std::array<uint64_t, 11> words{
            t.bx, t.bp, t.r12, t.r13, t.r14, t.r15, token, t.selector, t.landing, t.sp, stub};
        constexpr size_t scratch = sizeof(words) - sizeof(uint64_t);
        if (r.rsp < bottom || r.rsp - bottom < scratch || memory.write(r.rsp - scratch,
                std::bit_cast<std::array<uint8_t, sizeof(words)>>(words)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_guest_catch_stack");
        engine.set_rax(thread, r.rsp - scratch);
    }

public:
    bool cleaning(unsigned thread) const { return pending.contains(thread); }

    void transfer(cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
                  uint64_t caller, uint64_t bottom, uint64_t top, uint64_t token,
                  uint64_t stub, const loader::Mapping& image, const loader::Plan& plan) {
        if (cleaning(thread)) throw std::runtime_error("unsupported_nested_guest_catch");
        auto route = ScopedCatchTable(image, plan, engine.memory()).find(
            r, engine.jump_state(thread), caller, bottom, top);
        if (route.size() == 1)
            return install(engine, thread, r, bottom, token, stub, route.front());
        auto [it, inserted] = pending.emplace(thread, Pending{r.fs, token, bottom, top, &image, std::move(route)});
        try { install(engine, thread, r, bottom, token, stub, it->second.route.front()); }
        catch (...) { pending.erase(it); throw; }
    }

    void resume(cpu::Engine& engine, unsigned thread, const cpu::Registers& r,
                uint64_t bottom, uint64_t top, uint64_t stub, const loader::Mapping& image) {
        auto it = pending.find(thread);
        if (it == pending.end()) throw std::runtime_error("unsupported_libc_unwind_resume");
        auto& p = it->second;
        const auto& frame = p.route[p.current];
        if (r.fs != p.fs || r.rdi != p.token || &image != p.image || bottom != p.bottom ||
            top != p.top || r.rbp != frame.bp || r.rsp >= frame.sp || r.rsp % 16 != 8)
            throw std::runtime_error("invalid_guest_unwind_resume");
        const auto& next = p.route[p.current + 1];
        install(engine, thread, r, bottom, p.token, stub, next);
        if (++p.current + 1 == p.route.size()) pending.erase(it);
    }
};
}
