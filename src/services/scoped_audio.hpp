#pragma once
#include "services/guest_clock.hpp"
#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

namespace ps5::services {
// AnyPS5 7251c7a8 core/libs/SceTypes.hpp:521-562,648-656 and
// prx/libSceAudioOut/src/{AudioOut,AudioOut2Context,AudioOut2Port,AudioOut2User}.cpp.
inline constexpr std::array<std::string_view, 14> scoped_audio2_nids{
    "g2tViFIohHE", "t5YrizufpQc", "pDmme7Bgm6E", "0x6o1VVAYSY", "on6ZH7Abo10",
    "xywYcRB7nbQ", "IaZXJ9M79uo", "JK2wamZPzwM", "cd+Rtw+D1x8", "8XTArSPyWHk",
    "gatEUKG+Ea4", "aII9h5nli9U", "PE2zHMqLSHs", "R7d0F1g2qsU"};
inline constexpr std::array<std::string_view, 6> scoped_audio_nids{
    "JfEPXVxhFqA", "ekNvsT22rsY", "s1--uE9mBFw", "QOQtbeDqsT4", "b+uAV89IlxE", "GrQ9s4IrNaQ"};

// Muted endpoint. Validate PCM while the guest is paused, then discard it.
// Only guest-visible queue occupancy and port lifetimes survive a call.
class ScopedAudio {
    friend struct Batch4;
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Us = std::chrono::microseconds;
    static constexpr uint32_t invalid = 0x80260502, bad_handle = 0x80260503;
    struct Context {
        uint64_t id{};
        uint32_t grain{}, depth{};
        Time end{};
        auto duration() const { return std::chrono::nanoseconds(uint64_t(grain) * 1000000000 / 48000); }
        void enqueue(Time now) { end = std::max(end, now) + duration(); }
        Time next_room() const { return end - duration() * (depth - 1); }
        uint32_t level(Time now) const {
            if (end <= now) return 0;
            return uint32_t(1 + (end - now - Clock::duration{1}) / duration());
        }
    };
    struct Port { uint64_t owner{}; uint32_t channels{}, sample_bytes{}; };
    struct Legacy {
        uint32_t frames{}, rate{}, channels{}, sample_bytes{};
        bool main{}, closed_main{};
        Time end{};
        uint32_t type{};
    };
    bool initialized{}, legacy_initialized{};
    uint64_t next_context{0x100000000ull}, next_user{1};
    std::array<Context, 16> contexts{};
    std::array<Port, 64> ports{};
    std::array<uint64_t, 64> users{};
    std::array<Legacy, 32> legacy{};
    // Blocked threads with a grain already committed. A timer retry must
    // complete that call without submitting the same grain a second time.
    struct Submitted { uint64_t context; Time until; };
    std::map<uint64_t, Submitted> submitted;

    const Context* context(uint64_t id) const {
        const auto i = std::ranges::find(contexts, id, &Context::id);
        return id && i != contexts.end() ? &*i : nullptr;
    }
    static bool samples(cpu::GuestMemory& memory, uint64_t ptr, uint64_t bytes) {
        if (!ptr) return true;
        if (!bytes || bytes > (1u << 20) || ptr > UINT64_MAX - (bytes - 1)) return false;
        // Typical 256-frame grains fit here, including 12-channel floats.
        // Keep one checked copy for larger grains and crossing page tails.
        std::array<uint8_t, 12288> grain;
        if (bytes <= grain.size())
            return memory.read(ptr, std::span(grain).first(bytes)) == cpu::CopyResult::ok;
        std::vector<uint8_t> pcm(bytes);
        return memory.read(ptr, pcm) == cpu::CopyResult::ok;
    }
public:
    // The archive encodes steady_clock time points relative to its epoch.
    template<class A> void checkpoint(A& ar) {
        ar(initialized, legacy_initialized, next_context, next_user, contexts, ports, users, legacy, submitted);
        if (submitted.size() > 65) throw std::runtime_error("invalid_audio_checkpoint");
        for (const auto& c : contexts)
            if (c.id && (!c.grain || c.grain > 12000 || !c.depth))
                throw std::runtime_error("invalid_audio_checkpoint");
        for (const auto& p : legacy)
            if (p.frames && (!p.rate || !p.channels || p.channels > 8))
                throw std::runtime_error("invalid_audio_checkpoint");
    }

    // AnyPS5 AudioOut2Context.cpp:502-550 waits for room both before and
    // after a blocking push. Sleep only the guest thread on the scoped timer.
    std::optional<uint32_t> blocking_push(const cpu::Registers& r, Time& wake, Time now = GuestClock::steady_now()) {
        auto c = std::ranges::find(contexts, r.rdi, &Context::id);
        if (auto it = submitted.find(r.fs); it != submitted.end()) {
            if (it->second.context != r.rdi) throw std::runtime_error("changed_audio_push");
            if (c != contexts.end() && it->second.until > now) {
                wake = it->second.until;
                return std::nullopt;
            }
            submitted.erase(it);
            return c == contexts.end() ? bad_handle : 0;
        }
        if (!r.rdi || c == contexts.end()) return bad_handle;
        if (c->level(now) >= c->depth) {
            wake = c->next_room();
            return std::nullopt;
        }
        c->enqueue(now);
        if (c->level(now) < c->depth) return 0;
        wake = c->next_room();
        submitted.emplace(r.fs, Submitted{r.rdi, wake});
        return std::nullopt;
    }

    uint32_t delay_us(std::string_view nid, const cpu::Registers& r) const {
        const auto now = GuestClock::steady_now();
        auto until = [now](Time t) -> uint32_t {
            if (t <= now) return 0;
            return uint32_t(std::min<int64_t>(UINT32_MAX, std::chrono::ceil<Us>(t - now).count()));
        };
        if (nid == scoped_audio2_nids[11] && uint32_t(r.rsi)) {
            const auto* c = context(r.rdi);
            if (c && c->level(now) >= c->depth)
                return until(c->next_room());
        }
        const auto index = uint32_t(r.rdi) - 1u;
        if (nid == scoped_audio_nids[3] && index < legacy.size() && legacy[index].frames)
            return until(legacy[index].end - Us(r.rsi ? 40000 : 0));
        return 0;
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        auto read = [&](uint64_t at, auto& out) {
            return at && at <= UINT64_MAX - (sizeof(out) - 1) &&
                memory.read(at, {reinterpret_cast<uint8_t*>(&out), sizeof(out)}) == cpu::CopyResult::ok;
        };
        auto write = [&](uint64_t at, const auto& value) {
            return at && at <= UINT64_MAX - (sizeof(value) - 1) &&
                memory.write(at, {reinterpret_cast<const uint8_t*>(&value), sizeof(value)}) == cpu::CopyResult::ok;
        };
        const auto& [init, reset, query, create, destroy, user_create, user_destroy, port_create,
                     port_destroy, attributes, state, push, advance, level] = scoped_audio2_nids;
        const auto& [legacy_init, open, close, output, volume, port_state] = scoped_audio_nids;
        if (nid == init || nid == legacy_init) {
            if (nid == init && initialized) return 0x80268004u;
            if (nid == legacy_init && legacy_initialized) return 0x8026000eu;
            initialized = true;
            if (nid == legacy_init) legacy_initialized = true;
            return 0;
        }
        using Params = std::array<uint32_t, 16>;
        if (nid == reset) return write(r.rdi, Params{8, 0, 0, 1, 256}) ? 0 : invalid;
        if (nid == query) {
            uint32_t count{};
            if (!read(r.rdi, count)) return invalid;
            if (!r.rsi) return 0x80268001u;
            return write(r.rsi, 61196ull + 2912ull * count) ? 0 : invalid;
        }
        if (nid == create) {
            Params p{};
            if (!read(r.rdi, p) || p[4] > 12000) return invalid;
            auto slot = std::ranges::find(contexts, 0, &Context::id);
            if (slot == contexts.end() || next_context == UINT64_MAX)
                throw std::runtime_error("scoped_audio_context_limit");
            if (!write(r.rcx, next_context)) return invalid;
            *slot = {next_context++, p[4] ? p[4] : 256u, p[3] ? p[3] : 1u, GuestClock::steady_now()};
            return 0;
        }
        if (nid == user_create) {
            auto slot = std::ranges::find(users, 0);
            if (slot == users.end() || next_user == UINT64_MAX)
                throw std::runtime_error("scoped_audio_user_limit");
            if (!write(r.rsi, next_user)) return invalid;
            *slot = next_user++;
            return 0;
        }
        if (nid == user_destroy) {
            for (auto& user : users) if (user == r.rdi) user = 0;
            return 0;
        }
        if (nid == destroy || nid == push || nid == advance || nid == level || nid == port_create) {
            auto c = std::ranges::find(contexts, r.rdi, &Context::id);
            if (!r.rdi || c == contexts.end()) return bad_handle;
            if (nid == destroy) {
                for (auto& port : ports) if (port.owner == c->id) port = {};
                *c = {};
                return 0;
            }
            if (nid == port_create) {
                Params p{};
                if (!read(r.rsi, p)) return invalid;
                const auto channels = (p[1] >> 8) & 15u, type = p[1] & 127u;
                const bool fold = channels == 1 || channels == 2 || channels == 8 || channels == 12;
                if (!uint16_t(p[0])) {
                    const bool flag = (p[1] & 128u) && channels != 8;
                    if (flag || !fold || type > 1) {
                        if (!write(r.rdx, UINT64_MAX)) return invalid;
                        return flag ? 0x80268001u : 0x8026800eu;
                    }
                } else if ((!fold && channels != 6) || type > 1 || p[1] > 0xfff)
                    throw std::runtime_error("unsupported_audio_format");
                auto slot = std::ranges::find(ports, 0, &Port::owner);
                if (slot == ports.end()) throw std::runtime_error("scoped_audio_port_limit");
                if (!write(r.rdx, uint64_t(slot - ports.begin() + 1))) return invalid;
                *slot = {c->id, channels, type ? 2u : 4u};
                return 0;
            }
            if (nid == advance) return 0; // No device-backed advanced queue.
            const auto now = GuestClock::steady_now();
            const auto queued = c->level(now);
            if (nid == level) {
                if ((r.rsi && !write(r.rsi, queued)) ||
                    (r.rdx && !write(r.rdx, c->depth - queued))) return invalid;
                return 0;
            }
            if (queued >= c->depth) return 0x80260507u;
            c->enqueue(now);
            return 0;
        }
        if (nid == port_destroy || nid == state || nid == attributes) {
            if (!r.rdi || r.rdi > ports.size()) return bad_handle;
            auto& port = ports[r.rdi - 1];
            const auto* c = context(port.owner);
            if (!c) return bad_handle;
            if (nid == port_destroy) { port = {}; return 0; }
            if (nid == state)
                return write(r.rsi, Params{1u | (port.channels << 16), 127}) ? 0 : invalid;
            const auto count = uint32_t(r.rdx);
            if (count > 64 || (count && (!r.rsi || r.rsi > UINT64_MAX - (24ull * count - 1)))) return invalid;
            for (uint32_t i = 0; i < count; ++i) {
                std::array<uint64_t, 3> a{};
                if (!read(r.rsi + i * 24, a)) return invalid;
                if (!a[1]) continue;
                if (uint32_t(a[0]) == 0 && a[2] == 8) {
                    uint64_t pcm{};
                    if (!read(a[1], pcm) || !samples(memory, pcm, c->grain * port.channels * port.sample_bytes))
                        return invalid;
                }
                if (uint32_t(a[0]) == 1 && a[2] == port.channels * 4 &&
                    !samples(memory, a[1], a[2])) return invalid;
            }
            return 0;
        }
        if (nid == open) {
            const auto type = uint32_t(r.rsi), frames = uint32_t(r.rcx), rate = uint32_t(r.r8);
            const auto format = uint8_t(r.r9);
            if (type > 4 && type != 10 && type != 126 && type != 127) return 0x8026000au;
            if (!frames) return 0x80260006u;
            if (!rate) return 0x80260008u;
            if (format > 7) return 0x80260007u;
            constexpr uint32_t channels[]{1,2,8,1,2,8,8,8};
            const auto bytes = format < 3 || format == 6 ? 2u : 4u;
            if ((type == 10 && channels[format] > 2) || uint64_t(frames) * channels[format] * bytes > (1u << 20) ||
                frames > rate) throw std::runtime_error("unsupported_legacy_audio_buffer");
            auto slot = std::ranges::find(legacy, 0, &Legacy::frames);
            if (slot == legacy.end()) return 0x80260005u;
            *slot = {frames, rate, channels[format], bytes, type == 0, false, GuestClock::steady_now(), type};
            return uint64_t(slot - legacy.begin() + 1);
        }
        if (nid != close && nid != output && nid != volume && nid != port_state)
            throw std::runtime_error("unsupported_scoped_audio");
        if ((nid == volume && !r.rdx) || (nid == port_state && !r.rsi)) return 0x80260004u;
        const auto index = uint32_t(r.rdi) - 1u;
        if (index >= legacy.size()) return 0x80260003u;
        auto& port = legacy[index];
        if (!port.frames) return (nid == volume || nid == port_state) && port.closed_main ? 0x80260001u : 0x80260003u;
        if (nid == port_state) {
            // AudioOut.cpp:882-931. Legacy routes report at most stereo.
            // The remaining bytes of AudioOutPortState are reserved or zero.
            struct State {
                uint16_t output;
                uint8_t channel, reserved;
                int16_t volume;
                uint16_t reroutes;
                uint64_t flag, active;
            } info{};
            static_assert(sizeof(State) == 24);
            info.volume = 127;
            switch (port.type) {
            case 0: case 1: case 126: info.output = 1; info.channel = std::min(2u, port.channels); break;
            case 2: case 3: info.output = 0x40; info.channel = 1; break;
            case 4: case 10: info.output = 4; info.channel = 1; break;
            case 127: info.output = 0x80; break;
            default: throw std::runtime_error("invalid_audio_port_type");
            }
            return write(r.rsi, info) ? 0 : 0x80260004u;
        }
        if (nid == close) {
            const auto main = port.main;
            port = {};
            port.closed_main = main;
            return 0;
        }
        if (nid == output) {
            if (!samples(memory, r.rsi, uint64_t(port.frames) * port.channels * port.sample_bytes))
                return 0x80260004u;
            if (r.rsi) port.end = std::max(port.end, GuestClock::steady_now()) + Us(1000000ull * port.frames / port.rate);
            return port.frames;
        }
        if (!uint8_t(r.rsi)) return 0x80260013u;
        for (unsigned i = 0; i < port.channels; ++i) {
            if (!(r.rsi & (1u << i))) continue;
            uint32_t v{};
            if (r.rdx > UINT64_MAX - i * 4 || !read(r.rdx + i * 4, v)) return 0x80260004u;
            if (port.main && v > 32768) return 0x80260009u;
        }
        return 0;
    }
};
}
