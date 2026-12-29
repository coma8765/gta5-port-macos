#include "offline_stream.hpp"
#include "capture_stream.hpp"
#include "diagnostics.hpp"
#include "offline_analysis.hpp"
#include "offline_render.hpp"
#include "offline_compute.hpp"
#include "offline_control.hpp"

#include <charconv>
#include <fstream>
#include <iostream>
#include <sstream>

namespace ps5::gpu {
namespace {
using namespace stream;
using Bytes = std::vector<uint8_t>;

Bytes read_file(const fs::path& path, size_t limit) {
    require(fs::is_regular_file(path), "missing_capture_file");
    const auto size = fs::file_size(path);
    require(size && size <= limit, "invalid_capture_file_size");
    std::ifstream input(path, std::ios::binary);
    Bytes bytes(size);
    require(input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) &&
            input.peek() == std::char_traits<char>::eof(), "capture_read_failed");
    return bytes;
}

struct Entry {
    fs::path file;
    Word queue{}, serial{}, checksum{}, ranges{};
    bool retired{}, fresh_graphics{};
    std::optional<OfflineDisplay> display;
    std::vector<uint64_t> ticks;
};

struct Prefix {
    size_t length{};
    uint32_t crc{};
    Order order;
    bool seen_graphics{}, missing_prefix{};
};

std::vector<Entry> journal(const fs::path& directory, Prefix& prefix) {
    auto bytes = read_file(directory / index_name, max_journal);
    std::string_view data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    require(data.starts_with("PS5GPU 1\n"), "invalid_capture_version");
    data.remove_prefix(9);
    constexpr std::string_view gap = "missing_prefix\n";
    const bool missing_prefix = data.starts_with(gap);
    if (missing_prefix) data.remove_prefix(gap.size());
    Order order;
    std::vector<Entry> entries;
    bool pending = false, seen_graphics = false, limited = false;
    while (!data.empty()) {
        const auto start = bytes.size() - data.size();
        auto n = data.find('\n');
        require(n <= 128 + video_slot_count * 21, "truncated_capture_record");
        auto line = data.substr(0, n);
        data.remove_prefix(n + 1);
        auto field = [&] {
            auto cut = line.find(' ');
            auto value = line.substr(0, cut);
            line = cut == line.npos ? std::string_view{} : line.substr(cut + 1);
            return value;
        };
        auto number = [&]<class T = uint32_t>(T value = {}) {
            auto token = field();
            require(!token.empty(), "missing_capture_field");
            const auto end = token.data() + token.size();
            auto result = std::from_chars(token.data(), end, value);
            require(result.ec == std::errc{} && result.ptr == end, "invalid_capture_field");
            return value;
        };
        auto kind = field();
        require(!limited || kind == "end", "invalid_capture_limit");
        if (kind == "capture_limit") {
            require(!pending, "invalid_capture_limit");
            limited = true;
        } else if (kind == "submit") {
            require(!pending && entries.size() < max_events && number() == entries.size()+1,
                    "invalid_capture_order");
            auto& item = entries.emplace_back();
            item.file = directory / std::to_string(entries.size()) / "frame.ps5s";
            item.queue = number();
            item.serial = number();
            order.observe(item.queue, item.serial);
            item.checksum = number();
            item.ranges = number();
            pending = true;
        } else if (kind == "fresh_graphics") {
            require(pending && !seen_graphics && entries.back().queue == 1 &&
                    entries.back().serial != 1 && !entries.back().fresh_graphics &&
                    !entries.back().display && entries.back().ticks.empty(),
                    "unexpected_fresh_graphics");
            entries.back().fresh_graphics = true;
        } else if (kind == "suspend") {
            require(!pending, "suspend_before_retirement");
            auto queue = number();
            order.observe(queue, number());
        } else if (kind == "display" || kind == "display_range") {
            require(pending && !entries.back().display && entries.back().ticks.empty(),
                    "unexpected_display_registration");
            auto& display = entries.back().display.emplace();
            display.handle = number();
            display.width = number();
            display.height = number();
            Word count = 2;
            if (kind == "display_range") {
                display.start = number();
                count = number();
                require(valid_video_range(display.start, count), "invalid_display_registration");
            }
            display.addresses.resize(count);
            for (auto& address : display.addresses) address = number(uint64_t{});
            display.mode = number();
            display.pitch = number();
            display.format = number();
            display.validate();
        } else if (kind == "clock") {
            require(pending && entries.back().ticks.size() < max_submission_words, "invalid_capture_clock");
            entries.back().ticks.push_back(number(uint64_t{}));
        } else if (kind == "retire") {
            require(pending && number() == entries.size(), "invalid_capture_retirement");
            seen_graphics |= entries.back().queue == 1;
            entries.back().retired = true;
            pending = false;
        } else if (kind == "end") {
            require(number() == entries.size() && number() == checksum(std::span(bytes).first(start)) &&
                    line.empty() && data.empty(), "capture_index_mismatch");
            prefix = {bytes.size(), checksum(bytes), std::move(order), seen_graphics, missing_prefix || limited};
            return entries;
        } else throw Error{"unknown_capture_record", start};
        require(line.empty(), "trailing_capture_field");
    }
    throw Error{"unfinished_capture", bytes.size()};
}

std::vector<Entry> inventory(const fs::path& path, Prefix& prefix) {
    if (!fs::is_directory(path)) {
        require(!fs::exists(path.parent_path() / "ranges.bin"), "stream_directory_required");
        return {{path}};
    }
    require(!fs::exists(path / "ranges.bin"), "stream_directory_required");
    if (fs::exists(path / index_name)) return journal(path, prefix);
    require(!fs::exists(path / rejection_name), "missing_stream_index");
    if (fs::exists(path / "frame.ps5s")) return {{path / "frame.ps5s"}};
    // Legacy progression directories use decimal sequence numbers. Never
    // infer cross-queue order from file timestamps or lexical sorting.
    std::map<uint64_t, fs::path> ordered;
    for (auto& child : fs::directory_iterator(path)) {
        const auto& p = child.path();
        const bool dir = child.is_directory();
        require(!dir || !fs::exists(p / "ranges.bin"), "missing_stream_index");
        if (!dir && p.extension() != ".ps5s") continue;
        const auto name = (dir ? p.filename() : p.stem()).string();
        uint64_t ordinal{};
        auto end = name.data() + name.size();
        auto r = std::from_chars(name.data(), end, ordinal);
        if (dir && r.ptr != end && !fs::exists(p / "frame.ps5s")) continue;
        require(r.ec == std::errc{} && r.ptr == end && ordinal && ordered.size() < max_events &&
                ordered.emplace(ordinal, dir ? p / "frame.ps5s" : p).second, "ambiguous_capture_order");
    }
    std::vector<Entry> result;
    for (auto& [ordinal, file] : ordered) result.push_back({file});
    return result;
}

std::vector<BufferRange> extend(std::span<const uint8_t> data, SubmissionCapture& capture) {
    auto next = [&] {
        require(data.size() >= 8, "truncated_capture_range");
        uint64_t n{};
        for (int i = 0; i < 8; ++i) n |= uint64_t(data[i]) << (8*i);
        data = data.subspan(8);
        return n;
    };
    const auto count = next(), missing = next();
    require(count <= max_ranges && missing <= max_ranges, "too_many_capture_ranges");
    std::map<Address, Address> occupied;
    auto insert = [&](Address start, size_t size) {
        if (!size) return;
        require(size-1 <= UINT64_MAX-start, "capture_range_overflow");
        auto end = start + (size-1);
        auto it = occupied.lower_bound(start);
        require((it == occupied.end() || it->first > end) &&
                (it == occupied.begin() || std::prev(it)->second < start), "overlapping_capture_ranges");
        occupied.emplace(start, end);
    };
    for (auto* b : {&capture.commands, &capture.vertex, &capture.fragment})
        insert(b->address, b->words.size()*4);
    for (auto& b : capture.resources) insert(b.address, b.bytes.size());
    size_t remaining = max_payload;
    for (size_t i = 0; i < count; ++i) {
        auto base = next(), size = next();
        require(size && size <= remaining && size <= data.size(), "invalid_capture_range");
        insert(base, size);
        capture.resources.push_back({base, Bytes(data.begin(), data.begin()+size)});
        data = data.subspan(size);
        remaining -= size;
    }
    std::vector<BufferRange> unresolved;
    for (size_t i = 0; i < missing; ++i) unresolved.push_back({next(), next()});
    require(data.empty(), "trailing_capture_range");
    return unresolved;
}

// Validate the entire envelope before passing any bytes to the renderer.
bool diagnostic(const fs::path& path, Prefix& prefix, size_t count, OfflineRenderer* renderer) {
    auto bytes = read_file(path, rejection_limit);
    std::span<const uint8_t> data(bytes);
    auto take = [&](size_t n) {
        require(n <= data.size(), "truncated_rejection");
        auto result = data.first(n);
        data = data.subspan(n);
        return result;
    };
    auto number = [&] {
        auto b = take(8);
        uint64_t value{};
        for (unsigned i = 0; i < 8; ++i) value |= uint64_t(b[i]) << (8*i);
        return value;
    };
    auto word = [&] {
        auto value = number();
        require(value <= UINT32_MAX, "invalid_rejection_field");
        return Word(value);
    };
    auto token = [&] {
        auto field = take(number());
        std::string_view text(reinterpret_cast<const char*>(field.data()), field.size());
        require(diagnostic_token(text), "invalid_rejection_token");
        return text;
    };
    require(bytes.size() >= 13, "truncated_rejection");
    data = data.last(8);
    require(number() == checksum(std::span(bytes).first(bytes.size()-8)), "rejection_checksum");
    data = std::span(bytes).first(bytes.size()-8);
    auto magic = take(5);
    require(std::string_view(reinterpret_cast<const char*>(magic.data()), 5) == "PS5R\1",
            "invalid_rejection_version");
    require(number() == count && number() == prefix.length && number() == prefix.crc,
            "rejection_prefix_mismatch");
    const auto stage = token(), reason = token();
    const auto complete = word(), fresh = word(), slots = word();
    require(complete <= 1 && fresh <= 1 && slots <= video_slot_count, "invalid_rejection_flags");
    std::optional<OfflineDisplay> display;
    if (slots) {
        auto& d = display.emplace();
        d.handle = word(); d.width = word(); d.height = word();
        d.mode = word(); d.pitch = word(); d.format = word(); d.start = word();
        for (Word i = 0; i < slots; ++i) d.addresses.push_back(number());
        d.validate();
    }
    auto samples = number();
    require(samples <= max_submission_words, "invalid_capture_clock");
    std::vector<uint64_t> ticks;
    for (size_t i = 0; i < samples; ++i) ticks.push_back(number());
    const auto size = number();
    require(size <= max_submission_bytes && (size || (!complete && !fresh && !slots && !samples && data.empty())),
            "invalid_rejection_snapshot");
    std::ostringstream row;
    row << R"({"type":"rejected_attempt","after":)" << count
        << R"(,"stage":")" << stage << R"(","reason":")" << reason << '"'
        << R"(,"commands_complete":)" << std::boolalpha << bool(size)
        << R"(,"resources_complete":)" << bool(complete);
    std::optional<SubmissionCapture> capture;
    if (size) {
        capture = decode_submission(take(size));
        prefix.order.observe(capture->queue_id, capture->sequence);
        require(!fresh || (!prefix.seen_graphics && capture->queue_id == 1 && capture->sequence != 1),
                "unexpected_fresh_graphics");
        const auto missing = extend(data, *capture);
        require(!complete || missing.empty(), "invalid_rejection_completeness");
        row << R"(,"queue_id":)" << capture->queue_id << R"(,"sequence":)" << capture->sequence
            << R"(,"missing_ranges":)" << missing.size();
    }
    if (prefix.missing_prefix) row << R"(,"prefix_complete":false)";
    std::string_view outcome = (!complete || prefix.missing_prefix) ? "missing_evidence" : "not_requested";
    if (renderer && complete) {
        outcome = "mismatch";
        try {
            std::move(*renderer).replay_rejected(*capture, ticks, display ? &*display : nullptr, fresh);
            row << R"(,"unexpected_success":true)";
        } catch (const Error& e) {
            const std::string_view actual = e.stage ? e.stage : "capture";
            const std::string_view observed = e.reason;
            if (observed == "missing_release_timestamp" || observed == "missing_range" ||
                observed == "missing_write_backing" || observed == "missing_ordered_frame_artifacts") outcome = "missing_evidence";
            else if (stage == actual && reason == observed) outcome = "reproduced";
            row << R"(,"observed":{"failed":true)";
            diagnostic_fields(row, e);
            row << '}';
        }
    }
    std::cout << row.str() << R"(,"replay":")" << outcome << "\"}\n";
    return !renderer || outcome == "reproduced";
}

void error_record(size_t index, const Error& error) {
    std::cout << R"({"type":"error","index":)" << index;
    diagnostic_fields(std::cout, error);
    std::cout << "}\n";
}
}

int offline_stream(const char* input, const char* output, const char* probe_index, const char* probe_offset) {
    size_t index{}, failures{};
    try {
        Prefix prefix;
        auto entries = inventory(input, prefix);
        const auto sidecar = fs::path(input) / rejection_name;
        const bool rejected = prefix.length && !probe_index && fs::exists(sidecar);
        if (prefix.missing_prefix) {
            std::cout << "{\"type\":\"missing_prefix\",\"prefix_complete\":false}\n";
            require(!probe_index, "missing_capture_prefix");
        }
        require(!entries.empty() || rejected || prefix.missing_prefix, "no_submissions");
        require(!rejected || entries.empty() || entries.back().retired, "rejection_after_pending");
        auto decimal = [](std::string_view field) {
            size_t value{};
            const auto end = field.data() + field.size();
            const auto r = std::from_chars(field.data(), end, value);
            require(r.ec == std::errc{} && r.ptr == end, "invalid_dispatch_selection");
            return value;
        };
        const size_t selected = probe_index ? decimal(probe_index) : 0;
        if (probe_index) require(selected && selected <= entries.size(), "invalid_dispatch_index");
        std::optional<OfflineRenderer> renderer;
        if (output && !prefix.missing_prefix) {
            require(mkdir(output, 0700) == 0, "output_directory_create");
            renderer.emplace(output);
        }
        // A checkpoint may start after sync-only records. Require explicit
        // evidence from the live executor before accepting a late start.
        bool first_graphics = true, clean_graphics = false;
        Order legacy;
        OfflineAnalysis analysis;
        for (const auto& entry : entries) {
            ++index;
            if (selected && index != selected && (probe_offset || entry.queue != 1)) continue;
            try {
                auto bytes = read_file(entry.file, max_submission_bytes);
                if (entry.queue) require(submission_checksum(bytes) == entry.checksum, "capture_submission_checksum");
                auto snapshot = decode_submission(bytes);
                std::vector<BufferRange> missing;
                if (entry.queue) {
                    require(snapshot.queue_id == entry.queue && snapshot.sequence == entry.serial,
                            "capture_position_mismatch");
                    auto ranges = read_file(entry.file.parent_path() / "ranges.bin", range_limit);
                    require(checksum(ranges) == entry.ranges, "capture_resource_checksum");
                    missing = extend(ranges, snapshot);
                } else legacy.observe(snapshot.queue_id, snapshot.sequence);
                std::ostringstream row;
                row << R"({"type":"submission","index":)" << index
                    << R"(,"queue_id":)" << snapshot.queue_id << R"(,"sequence":)" << snapshot.sequence
                    << R"(,"submit_pc":)" << snapshot.submit_pc
                    << R"(,"origin":")" << (snapshot.origin == Origin::live ? "live" : "generated") << '"';
                if (entry.queue) row << R"(,"retired_at_capture":)" << std::boolalpha << entry.retired
                                     << R"(,"clock_samples":)" << entry.ticks.size();
                if (entry.display) {
                    const auto& d = *entry.display;
                    row << R"(,"display":{"handle":)" << d.handle << R"(,"width":)" << d.width
                        << R"(,"height":)" << d.height << R"(,"mode":)" << d.mode
                        << R"(,"pitch":)" << d.pitch << R"(,"format":)" << d.format
                        << R"(,"start":)" << d.start << R"(,"addresses":[)";
                    for (size_t i = 0; i < d.addresses.size(); ++i)
                        row << (i ? "," : "") << d.addresses[i];
                    row << "]}";
                }
                if (entry.queue == 1 && first_graphics) {
                    first_graphics = false;
                    clean_graphics = entry.serial == 1 || entry.fresh_graphics;
                    if (entry.fresh_graphics) row << R"(,"fresh_graphics":true)";
                }
                if (selected && !probe_offset && index != selected) {
                    try {
                        offline::decode_scoped_sync(snapshot.commands.words, snapshot.commands.address);
                        clean_graphics &= entry.retired && missing.empty();
                    } catch (const offline::SyncDecodeError&) { clean_graphics = false; }
                    continue;
                }
                if (selected && !probe_offset) {
                    offline::ComputeStream stream{std::move(snapshot), entry.ticks, clean_graphics,
                                                  entry.display ? &*entry.display : nullptr};
                    auto report = [&] {
                        std::cout << R"({"type":"compute_probe","diagnostic_only":true,"stream_executed":false)"
                                  << R"(,"index":)" << index << R"(,"dispatches":)" << stream.dispatches
                                  << R"(,"barriers":)" << stream.barriers << R"(,"branches":)" << stream.branches
                                  << R"(,"skipped_branches":)" << stream.skipped
                                  << R"(,"unavailable_timestamps":)" << stream.unavailable
                                  << R"(,"unresolved_in_submission":)" << missing.size();
                        if (stream.flip) std::cout << R"(,"requested_slot":)" << *stream.flip
                                                   << R"(,"all_backing_bytes_zero":)" << std::boolalpha
                                                   << *stream.zero_backing;
                        std::cout << R"(,"writes":[)";
                        bool comma = false;
                        for (const auto& r : stream.writes) {
                            if (comma) std::cout << ',';
                            comma = true;
                            std::cout << R"({"address":)" << r.address << R"(,"bytes":)" << r.bytes.size()
                                      << R"(,"crc32":)" << checksum(r.bytes) << '}';
                        }
                        std::cout << "]}\n";
                    };
                    try { stream.run(true); }
                    catch (const Error&) { report(); throw; }
                    report();
                    return std::cout ? 0 : 1;
                }
                if (selected) {
                    const auto offset = decimal(probe_offset);
                    const auto dispatch = offline::isolated_dispatch(snapshot, offset);
                    const auto result = offline::compute_kernel(snapshot, dispatch);
                    std::cout << R"({"type":"dispatch_probe","diagnostic_only":true,"stream_executed":false)"
                              << R"(,"index":)" << index << R"(,"packet_offset":)" << offset
                              << R"(,"address":)" << result.address << R"(,"bytes":)" << result.bytes.size()
                              << R"(,"crc32":)" << checksum(result.bytes)
                              << R"(,"unresolved_in_submission":)" << missing.size() << "}\n";
                    return std::cout ? 0 : 1;
                }
                if (renderer) {
                    if (!missing.empty()) throw Error{"missing_capture_dependency", 0, missing[0].address,
                                                      missing[0].bytes, "resource"};
                    auto emitted = renderer->submit(snapshot, entry.file, entry.ticks,
                                                    entry.display ? &*entry.display : nullptr, entry.fresh_graphics);
                    if (auto image = renderer->last_image()) {
                        row << R"(,"image":{"width":)" << image->width << R"(,"height":)" << image->height
                            << R"(,"nonblack_pixels":)" << image->nonblack_pixels
                            << R"(,"rgba_crc32":)" << image->crc32
                            << R"(,"registered_flip":)" << std::boolalpha << image->registered_flip;
                        if (image->display_memory) row << R"(,"source":"display_memory")";
                        row << '}';
                    }
                    row << R"(,"images":)" << emitted << R"(,"writes":[)";
                    bool comma = false;
                    for (const auto& write : renderer->completed_writes()) {
                        if (comma) row << ',';
                        row << R"({"address":)" << write.address << R"(,"bytes":)" << write.bytes
                            << R"(,"crc32":)" << write.crc32 << '}';
                        comma = true;
                    }
                    row << ']';
                } else {
                    row << R"(,"unresolved":[)";
                    for (size_t i = 0; i < missing.size(); ++i) {
                        if (i) row << ',';
                        row << R"({"address":)" << missing[i].address << R"(,"bytes":)" << missing[i].bytes << '}';
                    }
                    row << R"(],"control":)";
                    offline::ControlInventory control(snapshot, entry.display ? &*entry.display : nullptr, row);
                    row << R"(,"analysis":)";
                    analysis.submit(snapshot, row, entry.ticks.size(), index, entry.retired && missing.empty());
                }
                std::cout << row.str() << "}\n";
            } catch (const Error& e) {
                if (renderer || selected) throw;
                ++failures;
                error_record(index, e);
            }
        }
        const auto frames = renderer ? renderer->frames() : 0;
        const auto blanks = renderer ? renderer->blank_flips() : 0;
        const bool matched = !rejected || diagnostic(sidecar, prefix, index, renderer ? &*renderer : nullptr);
        std::cout << R"({"type":"summary","mode":")" << (output ? "render" : "analyze_all")
                  << R"(","submissions":)" << index << R"(,"failed_inputs":)" << failures
                  << R"(,"blank_flips":)" << blanks
                  << R"(,"frames":)" << frames << "}\n";
        return (output && prefix.missing_prefix) || !matched || failures || !std::cout ? 1 : 0;
    } catch (const Error& e) {
        error_record(index, e);
    } catch (const std::exception&) {
        error_record(index, Error{"offline_io_failure", 0});
    }
    return 1;
}
}
