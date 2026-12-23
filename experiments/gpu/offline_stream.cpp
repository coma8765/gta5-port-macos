#include "offline_stream.hpp"
#include "indexed_execution.hpp"
#include "gpu/indexed_segments.hpp"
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

std::vector<Entry> journal(const fs::path& directory) {
    auto bytes = read_file(directory / index_name, max_journal);
    std::string_view data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    require(data.starts_with("PS5GPU 1\n"), "invalid_capture_version");
    data.remove_prefix(9);
    Order order;
    std::vector<Entry> entries;
    bool pending = false, seen_graphics = false;
    while (!data.empty()) {
        const auto start = bytes.size() - data.size();
        auto n = data.find('\n');
        require(n <= 128, "truncated_capture_record");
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
        if (kind == "submit") {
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
        } else if (kind == "display") {
            require(pending && !entries.back().display && entries.back().ticks.empty(),
                    "unexpected_display_registration");
            auto& display = entries.back().display.emplace();
            display.handle = number();
            display.width = number();
            display.height = number();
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
            return entries;
        } else throw Error{"unknown_capture_record", start};
        require(line.empty(), "trailing_capture_field");
    }
    throw Error{"unfinished_capture", bytes.size()};
}

std::vector<Entry> inventory(const fs::path& path) {
    if (!fs::is_directory(path)) {
        require(!fs::exists(path.parent_path() / "ranges.bin"), "stream_directory_required");
        return {{path}};
    }
    require(!fs::exists(path / "ranges.bin"), "stream_directory_required");
    if (fs::exists(path / index_name)) return journal(path);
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

std::vector<BufferRange> extend(const Entry& item, SubmissionCapture& capture) {
    auto bytes = read_file(item.file.parent_path() / "ranges.bin", max_payload + 16 + 32 * max_ranges);
    require(checksum(bytes) == item.ranges, "capture_resource_checksum");
    std::span<const uint8_t> data(bytes);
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

void error_record(size_t index, const Error& error) {
    std::cout << R"({"type":"error","index":)" << index;
    diagnostic_fields(std::cout, error);
    std::cout << "}\n";
}
}

int offline_stream(const char* input, const char* output, const char* probe_index, const char* probe_offset) {
    size_t index{}, failures{};
    try {
        auto entries = inventory(input);
        require(!entries.empty(), "no_submissions");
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
        if (output) {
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
                    missing = extend(entry, snapshot);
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
                        << R"(,"addresses":[)" << d.addresses[0]
                        << ',' << d.addresses[1] << "]}";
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
        std::cout << R"({"type":"summary","mode":")" << (output ? "render" : "analyze_all")
                  << R"(","submissions":)" << index << R"(,"failed_inputs":)" << failures
                  << R"(,"blank_flips":)" << (renderer ? renderer->blank_flips() : 0)
                  << R"(,"frames":)" << (renderer ? renderer->frames() : 0) << "}\n";
        return failures || !std::cout ? 1 : 0;
    } catch (const Error& e) {
        error_record(index, e);
    } catch (const std::exception&) {
        error_record(index, Error{"offline_io_failure", 0});
    }
    return 1;
}
}


namespace ps5::gpu {
// Explicit analysis under queue-initial defaults for registers absent
// from the capture. Never infer a fresh live queue or retire a submission.
int probe_indexed_initial(const char* input, const char* pack) try {
    const auto entries = journal(input);
    require(entries.size() == 1 && entries.front().queue == 1,"expected_single_graphics_capture");
    const auto& item = entries.front();
    const auto bytes = read_file(item.file,max_submission_bytes);
    require(submission_checksum(bytes) == item.checksum,"capture_submission_checksum");
    auto capture = decode_submission(bytes);
    require(capture.queue_id == item.queue && capture.sequence == item.serial,"capture_position_mismatch");
    require(extend(item,capture).empty(),"missing_indexed_inputs");
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    const auto plan = plan_indexed_segments({capture.commands.words,memory},capture.commands.address);
    if (plan.flip || plan.segments.size() != 1) {
        size_t grids = 0;
        for (const auto& segment : plan.segments)
            for (const auto& step : segment.queue.steps)
                grids += std::holds_alternative<GridStep>(step);
        std::cout << R"({"mode":"indexed_plan","retired":false,"executed":false,"segments":)"
                  << plan.segments.size() << R"(,"draws":)" << plan.draws << R"(,"grids":)" << grids
                  << R"(,"pending_predicate":)" << (plan.before_flip ? "true" : "false");
        if (plan.flip)
            std::cout << R"(,"wait_offset":)" << plan.wait->offset << R"(,"flip_offset":)" << plan.flip->offset
                      << R"(,"requested_buffer":)" << plan.flip->buffer;
        std::cout << "}\n";
        return 1; // No shader pack was executed.
    }
    const auto& queue = plan.segments.front().queue;
    auto result = execute_indexed_passes(capture,queue,[&](const IndexedDrawStep& draw,
            std::span<const Snapshot> current, size_t ordinal) {
        const auto path = fs::path(pack) / ("pair"+std::to_string(ordinal));
        return replay_indexed_draw(capture,bytes,draw,current,path.c_str());
    });
    std::cout << R"({"mode":"indexed_initial","retired":false,"grids":)" << result.grids
              << R"(,"changed_pixels":[)";
    for (size_t i=0; i<result.changed_pixels.size(); ++i)
        std::cout << (i ? "," : "") << result.changed_pixels[i];
    std::cout << R"(],"distinct_rgb_capped_256":[)";
    for (size_t i=0; i<result.distinct_rgb.size(); ++i)
        std::cout << (i ? "," : "") << result.distinct_rgb[i];
    std::cout << R"(],"write_checksums":[)";
    for (size_t i=0; i<result.writes.size(); ++i)
        std::cout << (i ? "," : "") << checksum(result.writes[i].bytes);
    std::cout << "]}\n";
    return 0;
} catch (const Error& error) {
    error_record(1,error);
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
}
