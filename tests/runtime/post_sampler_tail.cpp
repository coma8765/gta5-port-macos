#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_post_sampler_tail.hpp"
#include "runtime/agc_post_sampler_writer.hpp"
#include "services/memory.hpp"

#include <bit>
#include <cstring>
#include <sstream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t base = 0x400000;
constexpr uint64_t dcb = base + 0x200;
constexpr uint64_t top = base + 4 * 1024 * 1024;
constexpr uint64_t source = base + 0x3f7580;
constexpr uint64_t old_tail = base + 0x3f7500;
constexpr uint64_t destination = base + 0x3f7300;
constexpr uint64_t descriptor_destination = destination;
constexpr uint64_t cursor = base + 0x100;

template<class T>
void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

template<class T>
T get(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}

void expect_rejected(auto&& operation, const char* label) {
    try {
        operation();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(label);
}

void exercise_real_engine() {
    auto engine = cpu::unicorn();
    engine->map(base, 4 * 1024 * 1024, 6);
    engine->protect_data(base, 4 * 1024 * 1024, 6);
    put(*engine, dcb, std::array<uint64_t, 7>{base, top, cursor, top - 0x3000, 0, 0, 0});
    const uint64_t writer_sp = base + 0x1000, bias = 0x200000;
    PostSamplerWriter owner;
    owner.calls.resize(1);
    owner.index = 0;
    owner.generation = 7;
    owner.allocation = {dcb, base, 7, cursor, old_tail};
    owner.reserved_end = cursor;
    owner.calls.front().rsp = writer_sp;
    owner.pin.receiver = 0x710500;
    owner.pin.target = 0x750000;
    owner.pin.origin.invocation = 0x720000;
    owner.pin.intermediary_frame = writer_sp + 0xb8;
    owner.pin.producer_frame = writer_sp + 0x98;
    owner.profile.intermediary = owner.pin.target;
    owner.profile.call_return = 0x200100;
    owner.update_return = 0x200200;
    put(*engine, writer_sp + 0xb8, uint64_t{0x720000}); put(*engine, writer_sp + 0xc0, uint64_t{0x200100});
    put(*engine, 0x720008, uint64_t{0x200200}); put(*engine, 0x71ffe0, uint64_t{0x710500});
    put(*engine, writer_sp + 0x98, writer_sp + 0xb8); put(*engine, writer_sp + 0xa0, bias + 0x1c87c);
    put(*engine, writer_sp + 0x68, writer_sp + 0x98); put(*engine, writer_sp + 0x70, bias + 0x24edd);
    auto word = [&](uint64_t address) { return get<uint64_t>(*engine, address); };
    RestoredDrawSync restored;
    restored.tail = base + 0x400000 - 0x8a80;
    const auto seeded = PostSamplerTail::seed(owner, restored, owner.allocation, cursor, writer_sp, bias, word);
    if (seeded.source != source || seeded.destination != destination)
        throw std::runtime_error("wrong approved tail provenance");
    auto mismatch = seeded;
    cpu::Registers tail_args{};
    tail_args.rsp = writer_sp + 64; tail_args.rbp = writer_sp + 0x68;
    tail_args.rdi = destination; tail_args.rsi = source; tail_args.rdx = 512;
    if (mismatch.matches(tail_args, dcb, 8, cursor, destination, word) ||
        mismatch.matches(tail_args, dcb, 7, cursor, old_tail, word))
        throw std::runtime_error("wrong generation or live destination was accepted");
    std::array<uint8_t, 512> tail_bytes{};
    for (size_t i = 0; i < tail_bytes.size(); ++i) tail_bytes[i] = uint8_t(i ^ 0xa7);
    engine->write(source, tail_bytes);
    const VertexDescriptors descriptor = [] {
        VertexDescriptors bytes{};
        for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = uint8_t(0x40 + i);
        return bytes;
    }();
    for (const auto alternative : {PostSamplerTail::Alternative::vertex_copy,
                                   PostSamplerTail::Alternative::stream_views}) {
        auto tail = seeded;
        put(*engine, writer_sp + 0x70, bias + 0x24ee9);
        const PlatformCall vertex{Service::copy, 0x1c87c, 0x1c87c, 0, 0, dcb - 36, 32};
        const PlatformCall stream{Service::copy, 0x1c87c, 0x1c87c, 0, 0, dcb - 68, 32};
        auto select_word = [&](uint64_t address) { return word(address); };
        const auto selected_source = alternative == PostSamplerTail::Alternative::vertex_copy ? dcb - 36 : dcb - 68;
        cpu::Registers args{};
        args.rsp = writer_sp + 0x70; args.rbp = writer_sp + 0x98;
        args.rdi = destination; args.rsi = selected_source; args.rdx = 32;
        if (alternative == PostSamplerTail::Alternative::vertex_copy) {
            put(*engine, writer_sp + 0x98, uint64_t{writer_sp + 0xb8});
            put(*engine, writer_sp + 0xa0, bias + 0x1c87c);
        } else {
            put(*engine, writer_sp + 0x98, writer_sp + 0xd8); put(*engine, writer_sp + 0xa0, bias + 0x1a242);
        }
        if (services::guest_memcpy(engine->memory(), destination, source, tail_bytes.size()) != destination ||
            get<std::array<uint8_t, 512>>(*engine, destination) != tail_bytes)
            throw std::runtime_error("real 512-byte tail copy readback mismatch");
        tail.expected_vertices = get<VertexDescriptors>(*engine, source);
        tail.expected_valid = true;
        expect_rejected([&] { tail.complete_descriptor(7, cursor, destination, [&](uint64_t address, auto& bytes) {
            return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
        }); }, "early descriptor completion accepted");
        expect_rejected([&] { tail.complete_tail_copy(8, cursor, destination, tail.expected_vertices); },
                        "wrong generation tail completion accepted");
        expect_rejected([&] { tail.complete_tail_copy(7, cursor, destination + 8, tail.expected_vertices); },
                        "wrong destination tail completion accepted");
        tail.complete_tail_copy(7, cursor, destination, tail.expected_vertices);
        const auto selected = tail.select_descriptor(args, vertex, stream, writer_sp, bias, select_word);
        if (alternative == PostSamplerTail::Alternative::stream_views) {
            if (selected != PostSamplerTail::Alternative::none)
                throw std::runtime_error("unqualified stream descriptor was accepted");
            continue;
        }
        if (selected != alternative)
            throw std::runtime_error(alternative == PostSamplerTail::Alternative::vertex_copy
                ? "shared descriptor seam rejected vertex alternative" : "shared descriptor seam rejected stream alternative");
        tail.descriptor_selected(alternative, destination);
        engine->write(selected_source, descriptor);
        if (services::guest_memcpy(engine->memory(), destination, selected_source, descriptor.size()) != destination ||
            get<VertexDescriptors>(*engine, descriptor_destination) != descriptor)
            throw std::runtime_error("real selected descriptor32 readback mismatch");
        tail.descriptor_vertices = get<VertexDescriptors>(*engine, selected_source);
        tail.descriptor_valid = true;
        if (!tail.expected_valid || tail.expected_vertices == tail.descriptor_vertices)
            throw std::runtime_error("old and selected descriptor snapshots were not distinct");
        if (!tail.descriptor_effect_matches([&](uint64_t address, auto& bytes) {
                return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
            }))
            throw std::runtime_error("production descriptor effect predicate rejected readback");
        auto corrupted = descriptor;
        corrupted[0] ^= 1;
        engine->write(destination, corrupted);
        if (tail.descriptor_effect_matches([&](uint64_t address, auto& bytes) {
                return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
            }))
            throw std::runtime_error("corrupted descriptor destination was accepted");
        engine->write(destination, descriptor);
        if (tail.phase != 1 || tail.alternative == PostSamplerTail::Alternative::none || !tail.descriptor_destination)
            throw std::runtime_error("fixture lost selected descriptor state");
        tail.complete_descriptor(7, cursor, destination, [&](uint64_t address, auto& bytes) {
            return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
        });
        PlatformCall vertex_config{Service::uc_copy, 0x111, 0x222, 0x900000, 1, 0x900050, 16};
        vertex_config.callers = PlatformCall::Callers{0x900038, 0x900068, 0x333, bias + 0x1c887};
        PlatformCall stream_config = vertex_config;
        stream_config.callers->parent_resume = bias + 0x1a25b;
        const std::array candidates{vertex_config, stream_config};
        const std::array duplicate_candidates{vertex_config, vertex_config};
        put(*engine, writer_sp + 0x70, uint64_t{16});
        put(*engine, writer_sp + 0xa0, bias + 0x1c887);
        const auto selected_config = tail.select_config(candidates, Service::uc_copy, 0x222, 0x111,
                                                        0x900000, writer_sp + 0x30, bias + 0x1c887, word);
        if (!selected_config || selected_config->callers->parent_resume != bias + 0x1c887 ||
            tail.select_config(duplicate_candidates, Service::uc_copy, 0x222, 0x111,
                               0x900000, writer_sp + 0x30, bias + 0x1c887, word) ||
            tail.select_config(candidates, Service::uc_copy, 0x222, 0x111,
                               0x900000, writer_sp + 0x31, bias + 0x1c887, word))
            throw std::runtime_error("owned vertex config rebase identity mismatch");
        put(*engine, 0x71ffe0, uint64_t{0x710501});
        if (tail.select_config(candidates, Service::uc_copy, 0x222, 0x111,
                               0x900000, writer_sp + 0x30, bias + 0x1c887, word))
            throw std::runtime_error("wrong receiver passed config selector");
        put(*engine, 0x71ffe0, uint64_t{0x710500});
        put(*engine, 0x720008, uint64_t{0x200201});
        if (tail.select_config(candidates, Service::uc_copy, 0x222, 0x111,
                               0x900000, writer_sp + 0x30, bias + 0x1c887, word))
            throw std::runtime_error("wrong update return passed config selector");
        put(*engine, 0x720008, uint64_t{0x200200});
        put(*engine, writer_sp + 0x98, uint64_t{writer_sp + 0xc8});
        if (tail.select_config(candidates, Service::uc_copy, 0x222, 0x111,
                               0x900000, writer_sp + 0x30, bias + 0x1c887, word))
            throw std::runtime_error("wrong intermediary passed config selector");
        put(*engine, writer_sp + 0x98, uint64_t{writer_sp + 0xb8});
        const uint64_t config_slot = destination + 0x100;
        const uint64_t config_register = destination + 0x180;
        const UcPair pair{0x24a, 0};
        const uint64_t template_id = source + 0x300;
        engine->write(template_id, std::bit_cast<std::array<uint8_t, sizeof(uint32_t)>>(uint32_t{0x24a}));
        const auto rebased_copy = tail.rebase_config(vertex_config, writer_sp + 0x30, bias + 0x1c887, word);
        if (!rebased_copy) throw std::runtime_error("owned vertex config was not rebased");
        put(*engine, rebased_copy->source, uint64_t{0x24a});
        put(*engine, config_register, uint64_t{0x24a});
        if (!tail.vertex_config_matches(*engine, template_id, *rebased_copy, config_register, false,
                                        [&](uint64_t address, auto& bytes) {
                                            return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
                                        }, word))
            throw std::runtime_error("owned vertex config proof rejected copy");
        auto wrong_template = template_id;
        put(*engine, wrong_template + 8, uint32_t{0x24a ^ 1});
        if (tail.vertex_config_matches(*engine, wrong_template + 8, *rebased_copy, config_slot, false,
                                       [&](uint64_t address, auto& bytes) {
                                           return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
                                       }, word))
            throw std::runtime_error("wrong config template was accepted");
        engine->write(source + 0x200, std::bit_cast<std::array<uint8_t, sizeof(pair)>>(pair));
        if (services::guest_memcpy(engine->memory(), config_slot, source + 0x200, sizeof(pair)) != config_slot ||
            get<UcPair>(*engine, config_slot) != pair)
            throw std::runtime_error("real UC pair copy readback mismatch");
        put(*engine, rebased_copy->source, uint64_t{0x24b});
        if (tail.vertex_config_matches(*engine, template_id, *rebased_copy, config_register, false,
                                       [&](uint64_t address, auto& bytes) {
                                           return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
                                       }, word))
            throw std::runtime_error("wrong config source pair was accepted");
        put(*engine, rebased_copy->source, uint64_t{0x24a});
        if (tail.permits_config(Service::uc_add) || tail.permits_config(Service::copy))
            throw std::runtime_error("config service gate admitted premature/unrelated operation");
        if (!tail.permits_config(Service::uc_copy))
            throw std::runtime_error("config copy was not admitted");
        tail.config_copied();
        if (tail.permits_config(Service::uc_copy) || tail.permits_config(Service::copy))
            throw std::runtime_error("config service gate admitted duplicate/unrelated copy");
        expect_rejected([&] { tail.config_copied(); }, "duplicate config copy accepted");

        const uint64_t packet = agc_uc_indirect(*engine, {.rdi = dcb, .rsi = config_slot, .rdx = 0});
        if (!packet || get<indirect::Packet>(*engine, packet)[0] != indirect::uc)
        throw std::runtime_error("UC indirect packet was not emitted");
        auto rebased_add = vertex_config;
        rebased_add.service = Service::uc_add;
        const auto add_call = tail.rebase_config(rebased_add, writer_sp + 0x30, bias + 0x1c887, word);
        if (!add_call || !tail.vertex_config_matches(*engine, template_id, *add_call, config_register, true,
                                                      [&](uint64_t address, auto& bytes) {
                                                          return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
                                                      }, word))
            throw std::runtime_error("owned vertex config proof rejected add");
        put(*engine, config_register, uint64_t{0x24b});
        if (tail.vertex_config_matches(*engine, template_id, *add_call, config_register, true,
                                       [&](uint64_t address, auto& bytes) {
                                           return engine->memory().read(address, bytes) == cpu::CopyResult::ok;
                                       }, word))
            throw std::runtime_error("wrong config destination pair was accepted");
        put(*engine, config_register, uint64_t{0x24a});
        if (agc_uc_add(*engine, {.rdi = packet, .rsi = 1}) != 0 || get<indirect::Packet>(*engine, packet)[4] != 1)
            throw std::runtime_error("UC add did not publish");
        if (!tail.permits_config(Service::uc_add))
            throw std::runtime_error("config add was not admitted after copy");
        tail.config_added();
        if (tail.permits_config(Service::uc_add))
            throw std::runtime_error("config service gate admitted duplicate add");
        if (!tail.draw_ready()) throw std::runtime_error("owned draw was not ready after UC add");
        PlatformCall vertex_draw{Service::draw_auto, 0x444, 0x555, 0x910000, 0, 0, 6};
        vertex_draw.callers = PlatformCall::Callers{0x910018, 0x910038,
                                                    bias + 0x261d9f, bias + 0x261d9f};
        const std::array draw_candidates{vertex_draw};
        put(*engine, writer_sp + 0xa0, bias + 0x1c895);
        const auto selected_draw = tail.select_draw(draw_candidates, 0x555, 0x444, 0x910000,
                                                    writer_sp + 0x80, tail.profile.call_return, word);
        if (!selected_draw || selected_draw->rsp != writer_sp + 0x80 ||
            tail.select_draw(draw_candidates, 0x555, 0x444, 0x910001,
                             writer_sp + 0x80, tail.profile.call_return, word))
            throw std::runtime_error("owned vertex draw rebase identity mismatch");
        put(*engine, 0x71ffe0, uint64_t{0x710501});
        if (tail.select_draw(draw_candidates, 0x555, 0x444, 0x910000,
                             writer_sp + 0x80, tail.profile.call_return, word))
            throw std::runtime_error("wrong receiver passed draw selector");
        put(*engine, 0x71ffe0, uint64_t{0x710500});
        put(*engine, 0x720008, uint64_t{0x200201});
        if (tail.select_draw(draw_candidates, 0x555, 0x444, 0x910000,
                             writer_sp + 0x80, tail.profile.call_return, word))
            throw std::runtime_error("wrong update return passed draw selector");
        put(*engine, 0x720008, uint64_t{0x200200});
        put(*engine, writer_sp + 0x98, uint64_t{writer_sp + 0xc8});
        if (tail.select_draw(draw_candidates, 0x555, 0x444, 0x910000,
                             writer_sp + 0x80, tail.profile.call_return, word))
            throw std::runtime_error("wrong intermediary passed draw selector");
        put(*engine, writer_sp + 0x98, uint64_t{writer_sp + 0xb8});

        const auto committed = get<std::array<uint64_t, 7>>(*engine, dcb)[2];
        const auto draw_end = agc_draw_auto(*engine, {.rdi = dcb, .rsi = 6, .rdx = 0x40000000}, committed,
                                         DrawSource::initial);
        if (draw_end != committed || get<std::array<uint64_t, 7>>(*engine, dcb)[2] != committed + 12) {
        std::ostringstream message;
        message << "stream draw cursor mismatch " << std::hex << draw_end << " vs " << committed + 12
                << " committed=" << committed;
            throw std::runtime_error(message.str());
        }
        if (get<std::array<uint32_t, 3>>(*engine, committed) != std::array<uint32_t, 3>{0xc0012d00, 6, 2})
        throw std::runtime_error("stream draw packet mismatch");
        tail.published_draw();
        if (!tail.published || tail.destination != destination) throw std::runtime_error("owned draw publication mismatch");
        tail.complete();
        expect_rejected([&] { tail.tail_returned(); }, "cancelled/reset tail was re-armed");
    }
}
}

int main() {
    exercise_real_engine();
    return 0;
}
