#include "gpu/capture_draw_inputs.hpp"
#include "alpha_submission.hpp"
#include "color_submission.hpp"
#include "filter_submission.hpp"
#include "mixed_sequence.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;

void check(bool ok) {
    if (!ok) throw std::runtime_error("draw input capture failed");
}

SubmissionCapture stripped() {
    auto c = observed_fixture();
    check(std::erase_if(c.resources, [](const auto& r) {
        return r.address >= 0x12000 && r.address <= 0x16000;
    }) == 5);
    return c;
}

void change(SubmissionCapture& c, Address table, Word index, Word value, bool key = false) {
    auto it = std::ranges::find(c.resources, table, &Resource::address);
    check(it != c.resources.end());
    auto& bytes = it->bytes;
    for (std::size_t i = 0; i < bytes.size(); i += 8) {
        Word reg;
        std::memcpy(&reg, bytes.data()+i, sizeof(Word));
        if (reg != index) continue;
        std::memcpy(bytes.data()+i+(key ? 0 : 4), &value, sizeof(Word));
        return;
    }
    throw std::runtime_error("missing fixture register");
}

struct Source {
    SubmissionCapture original = observed_fixture();
    std::vector<Address> calls;

    Resource operator()(Address address, std::size_t size) {
        check(std::ranges::find(calls, address) == calls.end());
        calls.push_back(address);
        const auto& data = original.resources;
        const auto it = std::ranges::find(data, address, &Resource::address);
        check(it != data.end() && it->bytes.size() == size);
        return *it;
    }
};

void restore() {
    Source source;
    auto c = stripped();
    c.origin = Origin::live; // generated values exercise both metadata paths
    c.queue_id = 4;
    c.sequence = 7;
    const auto saved = c;
    const auto restored = capture_draw_inputs(c, source);
    check(source.calls.size() == 5 && c == saved);
    check(restored.origin == c.origin && restored.queue_id == 4 && restored.sequence == 7 &&
          restored.submit_pc == c.submit_pc && restored.commands == c.commands &&
          restored.vertex == c.vertex && restored.fragment == c.fragment);
    check(restored.resources.size() == source.original.resources.size());
    for (auto& resource : source.original.resources)
        check(std::ranges::find(restored.resources, resource) != restored.resources.end());
    const auto roundtrip = decode_submission(encode_submission(restored));
    check(roundtrip == restored);
    for (auto& range : draw_requirements(roundtrip).ranges) check(range.captured);
    check(capture_draw_inputs(roundtrip, source) == restored && source.calls.size() == 5);

    std::vector<Snapshot> memory;
    for (const auto& r : restored.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({restored.commands.words, memory},
                                                      restored.commands.address);
    for (auto& event : frame.events) {
        auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw || draw->kind != CommandKind::draw) continue;
        PrimitiveViews views(*draw, memory);
        check(views.checked_vertices().records == draw->count);
        check(views.viewport() == std::array<float,2>{320,180});
        check(views.dimensions() == std::array<int32_t,2>{320,180});
        if (draw->count == 6) {
            check(parameter_buffer(*draw).load<2>(0, memory) == std::array<Word,2>{0x3e000000,0x3f800000});
            check(phase_buffer(*draw).load<1>(0x570, memory)[0] == 0);
        }
    }
}

void partial() {
    auto c = stripped();
    change(c, 0x31000, 0x80, 0x81, true);
    c.resources.push_back({0x1556c, std::vector<uint8_t>(12)});
    Source source;
    const auto result = capture_draw_inputs(c, source);
    check(result.commands == c.commands && source.calls.size() == 4);
    check(std::ranges::find(source.calls, 0x15570) == source.calls.end());
    const auto plan = draw_requirements(result);
    check(plan.draws[0].missing_window_offset && !plan.draws[1].missing_window_offset);
}

void reject(std::string_view expected, unsigned count, auto setup, auto corrupt) {
    auto c = stripped();
    setup(c);
    const auto original = c;
    Source source;
    try {
        capture_draw_inputs(c, [&](Address a, std::size_t size) {
            std::optional<Resource> result = source(a, size);
            if (source.calls.size() == count) corrupt(result);
            return result;
        });
    } catch (const Error& e) {
        if (e.reason != expected) throw;
        check(c == original && source.calls.size() == count);
        return;
    }
    throw std::runtime_error("invalid capture accepted");
}

void alpha_inputs() {
    auto c = stripped();
    set_alpha_submission(c);
    // Deliberately make image words resemble scalar descriptors into
    // a fill destination. Never interpret these fields as SMEM pointers.
    for (Word first : {0x18, 0x1c}) {
        change(c, 0x30000, first, 0);
        change(c, 0x30000, first+1, 0x100002);
        change(c, 0x30000, first+2, first == 0x18 ? 91 : 1);
        change(c, 0x30000, first+3, 0x4dfac);
    }
    Source source;
    const auto staged = capture_draw_inputs(c, source);
    check(source.calls.size() == 3 && staged.resources.size() == c.resources.size()+3);
    for (const auto address : source.calls)
        check(address == 0x12000 || address == 0x13000 || address == 0x14000);

    reject("invalid_alpha_binding", 0, [](auto& invalid) {
        set_alpha_submission(invalid);
        auto r = std::ranges::find(invalid.resources, 0x300040000ull, &Resource::address);
        check(r != invalid.resources.end());
        r->bytes.at(11*4+2) ^= 2;
    }, [](auto&){});
}

void selectors_at(SubmissionCapture& c, Address address) {
    // All three draws still share one pair, now above the 32-bit boundary.
    for (Address table : {0x30000, 0x33000, 0x36000}) {
        change(c, table, 0x96, Word(address));
        change(c, table, 0x97, Word(address >> 32));
    }
}

// Continue after the final streamed draw with the same registered kernel.
// Rebind the destination explicitly and keep the other compute registers.
void append_fill(SubmissionCapture& c, Address address, Word records = 64, Word control = 0x4bfac) {
    constexpr Address kernel = 0x300000000;
    auto& words = c.commands.words;
    words.insert(words.end(), {
        0xc0027600, 0x20c, Word(kernel >> 8), Word(kernel >> 40),
        0xc0087600, 0x240, Word(address), Word(address >> 32) | 0x100000, records, control,
        1, 1, 1, 1, 0xc0031500, records, 1, 1, 0x61});
}

void geometry_capture() {
    auto c = stripped();
    auto code = std::ranges::find(c.resources, 0x300040000ull, &Resource::address);
    check(code != c.resources.end());
    // Keep the registered prefetch but make profile identification fail.
    const Word unknown = 0xdeadbeef;
    std::memcpy(code->bytes.data() + sizeof(Word), &unknown, sizeof(Word));
    Source source;
    const auto before = c;
    const auto staged = capture_geometry_inputs(c, source);
    check(c == before && source.calls.size() == 3);
    check(staged.resources.size() == c.resources.size() + 3);
    for (const auto address : {Address{0x12000}, Address{0x13000}, Address{0x14000}})
        check(std::ranges::find(staged.resources, address, &Resource::address) != staged.resources.end());

    auto overlap = stripped();
    append_fill(overlap, 0x12000);
    const auto overlap_before = overlap;
    size_t provider_calls = 0;
    try {
        (void)capture_geometry_inputs(overlap, [&](Address address, std::size_t size) {
            ++provider_calls;
            return std::optional<Resource>{};
        });
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "fill_resource_alias");
        check(provider_calls == 0 && overlap == overlap_before);
    }
    if (provider_calls != 0 || overlap != overlap_before)
        throw std::runtime_error("geometry fill overlap was not rejected atomically");

    auto missing_header = stripped();
    check(std::erase_if(missing_header.resources, [](const auto& resource) {
        return resource.address == 0x300010000;
    }) == 1);
    const auto missing_header_before = missing_header;
    provider_calls = 0;
    bool header_rejected = false;
    try {
        (void)capture_geometry_inputs(missing_header, [&](Address, std::size_t) {
            ++provider_calls;
            return std::optional<Resource>{};
        });
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "missing_fill_header");
        check(provider_calls == 0 && missing_header == missing_header_before);
        header_rejected = true;
    }
    if (!header_rejected) throw std::runtime_error("generic fill header loss was accepted");

    auto output = stripped();
    append_fill(output, 0x700000000);
    const auto output_before = output;
    provider_calls = 0;
    try {
        (void)capture_geometry_inputs(output, [&](Address, std::size_t) {
            ++provider_calls;
            return std::optional<Resource>{};
        }, [&](const BufferExtent& extent, std::size_t offset) {
            if (extent.address == 0x700000000)
                throw Error{"unowned_fill_output", offset, extent.address, extent.size, "resource"};
        });
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "unowned_fill_output");
        check(error.address == 0x700000000 && error.bytes == 64 * 16);
        check(provider_calls == 0 && output == output_before);
        return;
    }
    throw std::runtime_error("geometry fill ownership accepted");
}

void mixed_roundtrip() {
    // Release the original resources and the encoded file before auditing
    // the decoded frame, including the compute overwrite after draw 19.
    auto staged = [] {
        auto c = mixed_sequence::color_frame(false);
        auto color = mixed_sequence::resource(c, 0x154e0);
        std::erase(c.resources, color);
        unsigned reads = 0;
        auto result = capture_draw_inputs(c, [&](Address address, std::size_t size) {
            check(address == color.address && size == color.bytes.size());
            ++reads;
            return color;
        });
        check(reads == 1 && mixed_sequence::resource(result, color.address) == color);
        return result;
    }();
    const auto restored = decode_submission(encode_submission(staged));
    check(restored == staged);
    staged = {};
    const auto plan = draw_requirements(restored);
    check(plan.draws.size() == 19 && plan.draws.back().color);
    for (const auto& range : plan.ranges) check(range.captured);
    Source source;
    check(capture_draw_inputs(restored, source) == restored && source.calls.empty());

    auto unchanged = [](auto&){};
    reject("missing_fill_header", 0, [](auto& c) {
        const auto start = c.commands.words.size();
        append_fill(c, 0x500000000);
        c.commands.words[start+2] = Word(0x600000000ull >> 8);
        check(draw_requirements(c).draws.size() == 3);
    }, unchanged);
    reject("invalid_fill_code", 0, [](auto& c) {
        mixed_sequence::resource(c, 0x300000000).bytes.pop_back();
    }, unchanged);
    reject("invalid_fill_index", 0, [](auto& c) {
        mixed_sequence::resource(c, 0x300000000).bytes[3] ^= 1;
    }, unchanged);
}

void interleaved() {
    constexpr Address first = 0x200000000;
    constexpr Word records = 24576;
    constexpr Address end = first + records * 16;
    constexpr Address later = 0x500000000;
    auto unchanged = [](auto&){};

    // This dispatch cannot supply any of the earlier draw inputs, nor
    // can it overwrite an existing table, code snapshot or the commands.
    for (Address at : {Address{0x12004}, Address{0x30000}, Address{0x300020000}, Address{0x100000000}}) {
        reject("fill_resource_alias", 0, [=](auto& c) { append_fill(c, at); }, unchanged);
    }
    // Only the draw after the late fill requests this selector pair.
    reject("fill_resource_alias", 0, [=](auto& c) {
        append_fill(c, later);
        auto& words = c.commands.words;
        words.insert(words.end(), {0xc0027600, 0x96, Word(later), Word(later >> 32), 0xc0012d00, 12, 2});
        const auto plan = draw_requirements(c);
        check(plan.draws.size() == 4 && plan.ranges.at(plan.draws.back().selectors).address == later);
    }, unchanged);

    // Equal bases with unequal lengths and partial intersections on
    // either edge are ambiguous, including between two late writes.
    for (Address at : {first, first - 1020, end - 4}) {
        reject("partial_fill_alias", 0, [=](auto& c) { append_fill(c, at); }, unchanged);
    }
    reject("partial_fill_alias", 0, [=](auto& c) {
        append_fill(c, later);
        append_fill(c, later, 128);
    }, unchanged);
    reject("invalid_fill_grid", 0, [=](auto& c) { append_fill(c, later, 65); }, unchanged);
    reject("invalid_fill_grid", 0, [=](auto& c) {
        append_fill(c, later, max_fill_threads + 64);
    }, unchanged);
    reject("invalid_fill_destination", 0, [=](auto& c) {
        append_fill(c, later, 64, 0);
        check(draw_requirements(c).draws.size() == 3);
    }, unchanged);
    reject("fill_batch_limit", 0, [=](auto& c) {
        for (size_t i = 4; i <= max_fill_steps; ++i) append_fill(c, first, records);
    }, unchanged);

    auto c = stripped();
    append_fill(c, first, records); // exact overwrite of a prefix destination
    append_fill(c, end);            // immediately adjacent
    c.commands.words.insert(c.commands.words.end(), {0xc0012d00, 12, 2});
    append_fill(c, end);
    c.commands.words.insert(c.commands.words.end(), {0xc0012d00, 12, 2});
    const auto before = c;
    Source source;
    const auto staged = capture_draw_inputs(c, source);
    check(c == before && staged.commands == c.commands && source.calls.size() == 5);
    const auto plan = draw_requirements(decode_submission(encode_submission(staged)));
    check(plan.draws.size() == 5 && plan.ranges.size() == 5);
    for (auto& draw : plan.draws)
        check(plan.ranges.at(draw.selectors).captured && draw.selectors == plan.draws[0].selectors);
}

void fill_aliases() {
    constexpr Address first = 0x200000000;
    constexpr Address last = 0x200300000;
    constexpr Address extent = 3 * 2 * 65536; // padded tiles, not just visible pixels
    auto unchanged = [](auto&){};
    for (Address address : {first, first - 4, first + extent - 4, last + 16}) {
        reject("fill_resource_alias", 0, [=](auto& c) {
            selectors_at(c, address);
        }, unchanged);
    }

    // An existing snapshot would invalidate the same batch even when
    // the five new requests are all disjoint from the destination.
    reject("fill_resource_alias", 0, [=](auto& c) {
        c.resources.push_back({last + 4, {0,0,0,0}});
    }, unchanged);

    // An unknown output format has no safe staging extent. Keep the
    // diagnostic report available independently of capture eligibility.
    reject("invalid_fill_destination", 0, [](auto& c) {
        auto format = std::ranges::find(c.commands.words, 0x4bfac);
        check(format != c.commands.words.end());
        *format = 0;
        check(draw_requirements(c).draws.size() == 3);
    }, unchanged);

    // The phase descriptor begins outside the fourth fill, but its active
    // load lands exactly on the first word. Earlier inputs must not be read.
    reject("fill_resource_alias", 0, [=](auto& c) {
        constexpr Address base = last - 0x570;
        change(c, 0x30000, 0x18, Word(base));
        change(c, 0x30000, 0x19, 0x100000 | Word(base >> 32));
    }, unchanged);

    // Only the final draw uses this selector. Preflight must still reject
    // it before calling the provider for any of the first draw's inputs.
    reject("fill_resource_alias", 0, [=](auto& c) {
        change(c, 0x36000, 0x96, Word(first));
        change(c, 0x36000, 0x97, Word(first >> 32));
    }, unchanged);

    // Exact adjacency on either side is safe. Relocate the source snapshot
    // as well, then verify all three draws resolve the same restored bytes.
    for (Address address : {first - 8, first + extent}) {
        auto c = stripped();
        selectors_at(c, address);
        const auto saved = c;
        Source source;
        auto& data = source.original.resources;
        const auto pair = std::ranges::find(data, 0x12000, &Resource::address);
        check(pair != data.end());
        pair->address = address;
        const auto restored = capture_draw_inputs(c, source);
        check(c == saved && source.calls.size() == 5);
        check(std::ranges::count(source.calls, address) == 1);
        check(std::ranges::find(restored.resources, *pair) != restored.resources.end());
        const auto plan = draw_requirements(restored);
        check(plan.draws.size() == 3);
        for (const auto& draw : plan.draws) {
            const auto& range = plan.ranges.at(draw.selectors);
            check(range.captured && range.address == address && range.size == 8);
        }
    }
}

void color_inputs() {
    Source source;
    set_color_submission(source.original);
    auto c = source.original;
    check(std::erase_if(c.resources, [](const auto& r) { return r.address == 0x154e0; }) == 1);
    const auto plan = draw_requirements(c);
    const auto& first = plan.draws.front();
    check(first.parameters && first.phase && !first.filter_step);
    check(!plan.draws[1].color && !plan.draws[2].color);
    const auto& rgba = plan.ranges.at(first.color.value());
    check(!rgba.captured && rgba.address == 0x154e0 && rgba.size == 16);
    const auto staged = decode_submission(encode_submission(capture_draw_inputs(c, source)));
    check(staged == source.original && source.calls == std::vector<Address>{0x154e0});
    check(capture_draw_inputs(staged, source) == staged && source.calls.size() == 1);

    auto reject = [&](const char* reason, auto mutate) {
        auto bad = c;
        mutate(bad);
        try {
            capture_draw_inputs(bad, source);
        } catch (const Error& e) {
            if (std::string_view(e.reason) != reason) throw;
            check(source.calls.size() == 1);
            return;
        }
        throw std::runtime_error("invalid color input accepted");
    };
    reject("buffer_bounds", [](auto& bad) { change(bad, 0x30000, 0x1a, 90); });
    reject("overlapping_draw_inputs", [](auto& bad) { change(bad, 0x30000, 0x1c, 0x154ec); });
    reject("unsupported_input_control", [](auto& bad) {
        change(bad, 0x31000, 0x1b6, 2);
        change(bad, 0x31000, 0x191, 0);
    });
}

void filter_inputs() {
    using fragment_resource::Profile;
    constexpr Address scalar = 0x15584;
    constexpr Address entry = 0x300040000;
    for (const auto axis : {FilterAxis::horizontal, FilterAxis::vertical}) {
        auto c = stripped();
        set_filter_submission(c, axis);
        // A stale modulation pair must not become a dependency of either filter.
        change(c, 0x30000, 0x1e, 0);
        Source source;
        set_filter_submission(source.original, axis);
        check(std::erase_if(c.resources, [](const auto& r) { return r.address == scalar; }) == 1);
        const auto before = c;
        const auto plan = draw_requirements(c);
        check(plan.draws.size() == 3 && plan.ranges.size() == 4);
        const auto index = plan.draws.front().filter_step.value();
        const auto& step = plan.ranges.at(index);
        check(!step.captured && step.address == scalar && step.size == sizeof(Word));
        for (const auto& draw : plan.draws) check(!draw.parameters && !draw.phase);
        check(!plan.draws[1].filter_step && !plan.draws[2].filter_step);
        const auto staged = decode_submission(encode_submission(capture_draw_inputs(c, source)));
        check(before == c && source.calls.size() == 4 && std::ranges::count(source.calls, scalar) == 1);
        check(draw_requirements(staged).ranges.at(index).captured);
        check(capture_draw_inputs(staged, source) == staged && source.calls.size() == 4);

        std::vector<Snapshot> memory;
        for (const auto& r : staged.resources) memory.push_back({r.address, r.bytes});
        const auto frame = CommandReducer{}.reduce_frame({staged.commands.words, memory}, staged.commands.address);
        const auto& first = plan.draws.front();
        auto event = std::ranges::find_if(frame.events, [&](const auto& e) {
            auto* draw = std::get_if<CommandEvent>(&e);
            return draw && draw->offset == first.offset;
        });
        check(event != frame.events.end());
        const auto& draw = std::get<CommandEvent>(*event);
        const auto routed = resolve_draw_fragment(staged, draw, 1);
        const bool horizontal = axis == FilterAxis::horizontal;
        check(routed.profile == (horizontal ? Profile::horizontal_filter : Profile::vertical_filter));
        check(routed.code.address == entry && routed.code.words.size() ==
              (horizontal ? horizontal_filter_words : vertical_filter_words));
        check(decode_filter(routed.code.words).axis() == axis);
        check(std::bit_cast<float>(phase_buffer(draw).load<1>(0x584, memory)[0]) == 1.375f);

        // A missing final scalar cannot publish the earlier vertex ranges.
        Source unavailable;
        try {
            capture_draw_inputs(c, [&](Address address, size_t bytes) -> std::optional<Resource> {
                if (address == scalar) return {};
                return unavailable(address, bytes);
            });
            throw std::runtime_error("accepted missing filter scalar");
        } catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_draw_input" && e.address == scalar &&
                  e.bytes == sizeof(Word) && unavailable.calls.size() == 3 && c == before);
        }

        // Invalid route, ISA or descriptor must fail before even the shared
        // vertex ranges can reach a provider.
        auto bad = [&](std::string_view reason, auto mutate) {
            reject(reason, 0, [&](auto& invalid) {
                set_filter_submission(invalid, axis);
                mutate(invalid);
            }, [](auto&){});
        };
        bad("buffer_bounds", [](auto& invalid) { change(invalid, 0x30000, 0x1a, 90); });
        bad("unsupported_input_control", [](auto& invalid) {
            change(invalid, 0x31000, 0x1b6, 2);
            change(invalid, 0x31000, 0x191, 0);
        });
        bad("fill_resource_alias", [](auto& invalid) {
            constexpr Address base = 0x200000000 - 0x584;
            change(invalid, 0x30000, 0x18, Word(base));
            change(invalid, 0x30000, 0x19, 0x100000 | Word(base >> 32));
        });
        auto corrupt = [&](size_t pc, std::string_view reason) {
            auto code = std::ranges::find(c.resources, entry, &Resource::address);
            check(code != c.resources.end());
            code->bytes.at(4*pc) ^= 1;
            try {
                capture_draw_inputs(c, source);
                throw std::runtime_error("accepted corrupted filter");
            } catch (const Error& e) {
                if (e.reason != reason) throw;
                check(e.offset == pc && e.word_address == entry + 4*pc && source.calls.size() == 4);
            }
            code->bytes.at(4*pc) ^= 1;
        };
        corrupt(1, "unsupported_fragment_profile");
        corrupt(3, "invalid_filter_load");
        corrupt(horizontal ? 11 : 9, "invalid_filter_dimension");
        corrupt(routed.code.words.size()-1, "missing_filter_end");
    }
    for (const Word length : {16u,432u}) {
        reject("invalid_fragment_code", 0, [&](auto& c) {
            set_filter_submission(c, FilterAxis::vertical);
            for (auto& r : c.resources) {
                if (r.address == entry) r.bytes.resize(length);
                if (r.address == entry+65536) std::memcpy(r.bytes.data()+68, &length, sizeof(length));
            }
        }, [](auto&){});
    }
}
}

int main() try {
    alpha_inputs();
    restore();
    geometry_capture();
    mixed_roundtrip();
    interleaved();
    partial();
    fill_aliases();
    color_inputs();
    filter_inputs();
    auto unchanged = [](auto&){};
    reject("missing_draw_input", 5, unchanged, [](auto& r){ r.reset(); });
    reject("provider_failure", 4, unchanged, [](auto&){ throw Error{"provider_failure", 0}; });
    reject("wrong_draw_input", 2, unchanged, [](auto& r){ r->address += 4; });
    reject("wrong_draw_input", 3, unchanged, [](auto& r){ r->bytes.pop_back(); });
    reject("wrong_draw_input", 1, unchanged, [](auto& r){ r->bytes.push_back(0); });
    reject("overlapping_draw_inputs", 0, [](auto& c){
        change(c, 0x30000, 0x1c, 0x15570); // 8-byte pair overlaps 4-byte phase
    }, unchanged);
    reject("overlapping_draw_inputs", 0, [](auto& c){
        change(c, 0x30000, 0x1c, 0x15570);
        c.resources.push_back({0x15570, std::vector<uint8_t>(8)});
    }, unchanged);
    reject("overlapping_submission_buffers", 0, [](auto& c){
        c.resources.push_back({0x12004, {0,0,0,0}});
    }, unchanged);
    reject("overlapping_submission_buffers", 0, [](auto& c){
        change(c, 0x30000, 0x96, 4);
        change(c, 0x30000, 0x97, Word(c.commands.address >> 32));
    }, unchanged);
    reject("invalid_submission_resource_count", 0, [](auto& c){
        while (c.resources.size() <= max_submission_resources - 5)
            c.resources.push_back({0x800000 + c.resources.size(), {0}});
    }, unchanged);
    reject("submission_too_large", 0, [](auto& c){
        c.resources.push_back({0x800000, {0}});
        c.resources.back().bytes.resize(1 + max_submission_bytes - encode_submission(c).size());
        check(encode_submission(c).size() == max_submission_bytes);
    }, unchanged);
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
