#include "rgb_count.hpp"
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>

#include "progression.hpp"
#include "direct_flip.hpp"
#include "cpu/uma_reads.hpp"
#include "runtime/uma_capture.hpp"
#include "realtime.hpp"
#include "gpu/completion_label.hpp"
#include "gpu/fill_dispatch.hpp"
#include "gpu/metal/ordered_frame.hpp"
#include "macos/guest_tiles.hpp"
#include "runtime/submission_registration.hpp"
#ifdef PS5_ARM_OUTER_CLOCK
#include "runtime/outer_clock.hpp"
#include "runtime/draw_snapshot_stats.hpp"
#endif
#include "../gpu/save.hpp"

#include <algorithm>
#include <zlib.h>
#include <chrono>
#include <cstdlib>
#include <cinttypes>
#include <charconv>
#include <condition_variable>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <mach-o/dyld.h>
#include <pthread/qos.h>
#include <sstream>
#include <sys/stat.h>
#include <thread>

namespace ps5::runtime::live_profile {
namespace {
using namespace gpu;
using namespace std::chrono_literals;
using Path = std::filesystem::path;

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void save(const Path& file, std::string_view text) {
    save_capture(file.c_str(), {reinterpret_cast<const uint8_t*>(text.data()), text.size()});
}

std::string sha256(std::span<const uint8_t> bytes) {
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> hash{};
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), hash.data());
    std::ostringstream value;
    value << std::hex << std::setfill('0');
    for (auto byte : hash) value << std::setw(2) << unsigned(byte);
    return value.str();
}

std::string sampled_filename(size_t index) {
    return "linear-sampled-" + std::to_string(index) + ".rgba";
}

std::string attachment_filename(size_t index) {
    return "initial-attachment-" + std::to_string(index) + ".tiled";
}

std::string progression_receipt(const Result& result, std::span<const uint8_t> bytes) {
    auto receipt = registration_receipt(result, bytes);
    if (!result.draw_inputs || !receipt.starts_with(R"({"status":"matched")")) return receipt;
    if (result.draw_inputs->sampled_backings.empty() && result.draw_inputs->initial_attachments.empty())
        return receipt;
    std::ostringstream suffix;
    suffix << R"(,"sampled_backings":[)";
    for (size_t index = 0; index < result.draw_inputs->sampled_backings.size(); ++index) {
        const auto& backing = result.draw_inputs->sampled_backings[index];
        if (index) suffix << ',';
        suffix << R"({"descriptor":[)";
        for (size_t i = 0; i < backing.descriptor.size(); ++i) {
            if (i) suffix << ',';
            suffix << backing.descriptor[i];
        }
        suffix << R"(],"address":)" << backing.resource.address
               << R"(,"bytes":)" << backing.payload().size()
               << R"(,"file":")" << sampled_filename(index)
               << R"(","sha256":")" << sha256(backing.payload()) << R"("})";
    }
    suffix << ']';
    if (!result.draw_inputs->initial_attachments.empty()) {
        suffix << R"(,"initial_attachments":[)";
        for (size_t i = 0; i < result.draw_inputs->initial_attachments.size(); ++i) {
            const auto& backing = result.draw_inputs->initial_attachments[i];
            std::vector<uint8_t> scratch;
            const auto payload = backing.snapshot(scratch);
            const auto& surface = backing.surface;
            if (i) suffix << ',';
            suffix << R"({"address":)" << surface.address << R"(,"width":)" << surface.width
                   << R"(,"height":)" << surface.height << R"(,"format":)" << unsigned(surface.format)
                   << R"(,"bytes":)" << payload.size() << R"(,"file":")" << attachment_filename(i)
                   << R"(","sha256":")" << sha256(payload) << R"("})";
        }
        suffix << ']';
    }
    suffix << '}';
    require(!receipt.empty() && receipt.back() == '}', "invalid_registration_receipt");
    receipt.pop_back();
    return receipt + suffix.str();
}

std::vector<uint8_t> read_file(const Path& path, size_t maximum, size_t expected = 0) {
    const auto fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    require(fd >= 0, "completion_file_open_failed");
    struct File {
        int fd;
        ~File() { close(fd); }
    } file{fd};
    struct stat st{};
    require(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
            uint64_t(st.st_size) <= maximum && (!expected || uint64_t(st.st_size) == expected),
            "completion_file_size");
    std::vector<uint8_t> bytes(static_cast<size_t>(st.st_size));
    size_t done = 0;
    while (done < bytes.size()) {
        const auto size = read(fd, bytes.data() + done, bytes.size() - done);
        if (size < 0 && errno == EINTR) continue;
        require(size > 0, "completion_file_read_failed");
        done += size;
    }
    return bytes;
}

NSDictionary* object(id value) {
    require([value isKindOfClass:[NSDictionary class]], "invalid_completion_object");
    return value;
}

NSArray* array(NSDictionary* value, NSString* key, size_t size) {
    id entry = value[key];
    require([entry isKindOfClass:[NSArray class]] && [entry count] == size, "completion_entry_count");
    return entry;
}

uint64_t number(NSDictionary* value, NSString* key) {
    id entry = value[key];
    require([entry isKindOfClass:[NSNumber class]] &&
            CFGetTypeID((__bridge CFTypeRef)entry) != CFBooleanGetTypeID() &&
            !CFNumberIsFloatType((__bridge CFNumberRef)entry) && ![[entry stringValue] hasPrefix:@"-"],
            "invalid_completion_integer");
    return [entry unsignedLongLongValue];
}

std::string string(NSDictionary* value, NSString* key) {
    id entry = value[key];
    require([entry isKindOfClass:[NSString class]] && [entry UTF8String] != nullptr,
            "invalid_completion_string");
    const std::string text = [entry UTF8String];
    require(text.size() == [entry lengthOfBytesUsingEncoding:NSUTF8StringEncoding], "invalid_completion_string");
    return text;
}

struct ExpectedResource {
    size_t bytes{}, offset{}, version{};
    std::optional<TiledSurface> surface;
    bool last_draw{};
};
struct ExpectedEffects {
    std::map<Address, ExpectedResource> resources;
    std::vector<RealtimeLabel> labels;
};

ExpectedEffects effects(const FrameCommands& frame, const SubmissionCapture& capture) {
    ExpectedEffects result;
    for (const auto& item : frame.events) {
        if (const auto* command = std::get_if<CommandEvent>(&item)) {
            const auto surface = command->kind == CommandKind::draw
                ? std::optional{tiled_target(*command, TiledFormatPolicy::compiled)} : std::nullopt;
            const auto extent = surface
                ? BufferRange{surface->address, surface->size}
                : [&] {
                    const auto fill = FillDispatch(*command, FillBudget::ordered_frame).destination();
                    return BufferRange{fill.address, fill.size};
                }();
            auto& resource = result.resources[extent.address];
            require(!resource.bytes || resource.bytes == extent.bytes, "completion_resource_extent_changed");
            require(!surface || !resource.surface || resource.surface == surface, "completion_resource_layout_changed");
            if (surface) resource.surface = surface;
            resource.bytes = extent.bytes;
            resource.offset = command->offset;
            resource.last_draw = surface.has_value();
            ++resource.version;
            continue;
        }
        const auto& sync = std::get<SyncEvent>(item);
        try {
            if (const auto label = completion_label(sync, capture.commands))
                result.labels.push_back({sync.address, sync.offset, label->bytes, label->value});
        } catch (const gpu::Error& error) {
            if (std::string_view(error.reason) == "unsupported_completion_release_payload")
                throw std::runtime_error("unsupported_live_release_effect");
            if (std::string_view(error.reason) == "completion_label_outside_dcb_scratch")
                throw std::runtime_error("completion_scratch_label_outside_dcb");
            throw std::runtime_error(error.reason);
        }
    }
    return result;
}

bool overlaps(Address a, size_t asize, Address b, size_t bsize) {
    return a <= b ? b - a < asize : a - b < bsize;
}

auto reserve_frame(QueueCompletion& completions, const FrameCommands& frame) {
    const auto& wait = frame.rendering_wait;
    // The wait follows the flip packet and may name the ticket being reserved.
    return completions.reserve(frame.flip.buffer, wait ? std::optional<uint32_t>{wait->index} : std::nullopt);
}

struct PublicationTrace {
    uint64_t checked{}, copied{}, released{};
    static uint64_t now() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
};

void write_effects(cpu::Engine& engine, const auto& resources, std::span<const RealtimeLabel> labels,
                   std::stop_token cancel, PublicationTrace* trace = nullptr,
                   const cpu::GpuLease* direct = nullptr,
                   std::shared_ptr<const cpu::GpuVersion> retained = {}) {
    // Deferred work may have waited on the renderer. Check the entire set
    // again on the engine owner before making the first guest write.
    for (const auto& resource : resources)
        require(engine.gpu_writable(resource.address,
                    retained && resource.address == retained->lease.address ? retained->lease.size : resource.bytes.size()),
                "completion_resource_unwritable");
    for (const auto& label : labels)
        require(engine.gpu_writable(label.address, label.bytes), "completion_label_unwritable");
    require(!cancel.stop_requested(), "cancelled");
    if (trace) trace->checked = PublicationTrace::now();
    const auto write = [&](Address address, std::span<const uint8_t> bytes) {
        require(engine.memory().write(address, bytes) == cpu::CopyResult::ok, "completion_guest_write_failed");
    };
    for (const auto& resource : resources) {
        if (retained && resource.address == retained->lease.address) continue;
        if (direct && resource.address == direct->address) cpu::commit_gpu(engine, *direct);
        else write(resource.address, resource.bytes);
    }
    // Install the delayed writer before making any release observable.
    if (retained) cpu::retain_gpu(engine, std::move(retained));
    if (trace) trace->copied = PublicationTrace::now();
    // Release labels publish the completed resource writes to the guest.
    for (const auto& label : labels) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(uint64_t)>>(label.value);
        write(label.address, std::span(bytes).first(label.bytes));
    }
    if (trace) trace->released = PublicationTrace::now();
}

bool apply(NSDictionary* document, const Path& completed, const Result& result, cpu::Engine& engine,
           std::string_view digest, std::string_view receipt_digest, std::stop_token cancel) {
    const auto& capture = *result.submission_for_file();
    const auto decoded = decode_dynamic_frame_metadata(capture);
    require(decoded.decoded && decoded.frame && result.submission_registration, "invalid_completion_frame");
    const auto& frame = *decoded.frame;
    const auto& registration = *result.submission_registration;
    const auto attachment = match_registered_attachment(frame, registration);
    const auto flip = object(document[@"flip"]);
    require(number(document, @"version") == 1 && string(document, @"capture_sha256") == digest &&
            string(document, @"registration_sha256") == receipt_digest &&
            string(document, @"status") == "gpu_completed" && string(document, @"origin") == "live" &&
            [document[@"presented"] isEqual:@NO] &&
            number(document, @"queue") == capture.queue_id && number(document, @"sequence") == capture.sequence &&
            number(document, @"submit_pc") == capture.submit_pc &&
            number(document, @"dcb_address") == capture.commands.address &&
            number(document, @"dcb_words") == capture.commands.words.size() &&
            number(flip, @"handle") == frame.flip.handle &&
            number(flip, @"slot") == frame.flip.buffer &&
            number(flip, @"packet_word_offset") == frame.flip.offset &&
            number(flip, @"attachment_writer_packet_word_offset") == attachment.draw_offset &&
            number(flip, @"address") == attachment.surface.address &&
            number(flip, @"width") == attachment.surface.width &&
            number(flip, @"height") == attachment.surface.height &&
            number(flip, @"row_bytes") == attachment.surface.row_bytes(),
            "completion_submission_mismatch");

    auto expected = effects(frame, capture);
    const auto final = expected.resources.find(attachment.surface.address);
    require(final != expected.resources.end() && final->second.last_draw &&
            final->second.offset == attachment.draw_offset,
            "completion_flip_writer_mismatch");
    std::vector<Resource> writes;
    std::vector<uint8_t> pixels;
    const auto command_bytes = capture.commands.words.size() * sizeof(Word);
    size_t total = 0;
    for (id value in array(document, @"resources", expected.resources.size())) {
        const auto row = object(value);
        const auto address = number(row, @"address");
        const auto it = expected.resources.find(address);
        require(it != expected.resources.end(), "unexpected_completion_resource");
        const auto& effect = it->second;
        require(effect.bytes <= 64 * 1024 * 1024 - total &&
                number(row, @"bytes") == effect.bytes &&
                number(row, @"writer_packet_word_offset") == effect.offset &&
                number(row, @"version") == effect.version &&
                string(row, @"writer") == (effect.last_draw ? "draw" : "fill") &&
                engine.gpu_writable(address, effect.bytes),
                "invalid_completion_resource");
        require(!overlaps(address, effect.bytes, capture.commands.address, command_bytes) &&
                std::ranges::none_of(capture.resources, [&](const auto& r) {
                    return overlaps(address, effect.bytes, r.address, r.bytes.size());
                }) && std::ranges::none_of(writes, [&](const auto& write) {
                    return overlaps(address, effect.bytes, write.address, write.bytes.size());
                }), "completion_resource_alias");

        const auto path = string(row, @"file");
        require(!path.empty() && Path(path).filename() == path && path != "." && path != "..",
                "invalid_completion_filename");
        const auto layout = string(row, @"layout");
        require(layout == "sw_64kb_r_x" || (!effect.surface && layout == "raw"),
                "completion_resource_layout_mismatch");
        if (layout == "sw_64kb_r_x") {
            const auto format = string(row, @"format");
            require(format == "rgba8_unorm" || format == "rg16_float" || format == "rgba16_float",
                    "completion_surface_format_mismatch");
            const auto kind = format == "rgba8_unorm" ? TiledPixelFormat::rgba8_unorm :
                              format == "rg16_float" ? TiledPixelFormat::rg16_float : TiledPixelFormat::rgba16_float;
            const auto width = number(row, @"width"), height = number(row, @"height");
            require(width <= 16384 && height <= 16384, "completion_surface_shape_mismatch");
            const auto surface = color_tiles(address, Word(width), Word(height), kind);
            require(surface.size == effect.bytes && number(row, @"pixel_bytes") == surface.pixel_bytes() &&
                    (!effect.surface || *effect.surface == surface), "completion_surface_shape_mismatch");
        }
        const auto write_size = effect.bytes;
        auto bytes = read_file(completed / path, write_size, write_size);
        require(sha256(bytes) == string(row, @"sha256"), "completion_resource_hash_mismatch");
        if (address == attachment.surface.address) {
            pixels = macos::detile_rgba8({0x8000000022000000ULL, 0, attachment.surface.width,
                                         attachment.surface.height, 0, 0, 0, bytes});
        }
        writes.push_back({address, std::move(bytes)});
        expected.resources.erase(it);
        total += write_size;
    }
    require(!pixels.empty() && expected.resources.empty(), "missing_completion_resource");
    size_t index = 0;
    for (id value in array(document, @"labels", expected.labels.size())) {
        const auto& label = expected.labels.at(index++);
        const auto row = object(value);
        require(number(row, @"address") == label.address &&
                number(row, @"packet_word_offset") == label.offset &&
                engine.gpu_writable(label.address, label.bytes), "completion_label_mismatch");
        size_t byte_index = 0;
        for (id value in array(row, @"bytes", label.bytes)) {
            require([value isKindOfClass:[NSNumber class]] &&
                    !CFNumberIsFloatType((__bridge CFNumberRef)value) &&
                    [value unsignedLongLongValue] == ((label.value >> (8 * byte_index)) & 255),
                    "completion_label_bytes_mismatch");
            ++byte_index;
        }
        require(std::ranges::none_of(writes, [&](const auto& write) {
            return overlaps(label.address, label.bytes, write.address, write.bytes.size());
        }), "completion_label_alias");
    }
    require(!cancel.stop_requested(), "cancelled");
    save_capture((completed.parent_path() / "verified.rgba").c_str(), pixels);
    write_effects(engine, writes, expected.labels, cancel);
    for (size_t i = 0; i < pixels.size(); i += 4)
        if (pixels[i] || pixels[i + 1] || pixels[i + 2]) return true;
    return false;
}
}

// Serialize from the same bytes written by --capture-submission. Extra
// receipt fields remain compatible with the ordered replay registration input.
std::string registration_receipt(const Result& result, std::span<const uint8_t> bytes) {
    const auto& registration = result.submission_registration;
    if (!registration) return R"({"status":"registration_not_observed"})";

    std::ostringstream out;
    try {
        const auto& capture = *result.submission_for_file();
        const auto decoded = decode_dynamic_frame_metadata(capture);
        if (!decoded.frame) return R"({"status":"frame_not_decoded"})";
        const auto& frame = *decoded.frame;
        const auto attachment = match_registered_attachment(frame, *registration);
        const bool legacy = !registration->start && registration->addresses.size() == 2;
        out << R"({"status":"matched","version":)" << (legacy ? 1 : 2)
            << R"(,"capture_sha256":")" << sha256(bytes)
            << R"(","queue":)" << capture.queue_id
            << R"(,"sequence":)" << capture.sequence << R"(,"submit_pc":)" << capture.submit_pc
            << R"(,"dcb_address":)" << capture.commands.address
            << R"(,"dcb_words":)" << capture.commands.words.size()
            << R"(,"handle":)" << registration->handle << R"(,"slot":)" << frame.flip.buffer;
        if (!legacy) out << R"(,"slot_start":)" << registration->start;
        out << R"(,"slot_addresses":[)";
        for (size_t i = 0; i < registration->addresses.size(); ++i)
            out << (i ? "," : "") << registration->addresses[i];
        out << R"(],"flip_packet_word_offset":)" << frame.flip.offset
            << R"(,"attachment_draw_word_offset":)" << attachment.draw_offset
            << R"(,"address":)" << attachment.surface.address << R"(,"width":)" << attachment.surface.width
            << R"(,"height":)" << attachment.surface.height
            << R"(,"row_bytes":)" << attachment.surface.width * 4;
        if (result.submission_suspend_after)
            out << R"(,"queue_initial_state":"after_suspend","suspend_after_sequence":)"
                << *result.submission_suspend_after;
        out << '}';
    } catch (const gpu::Error& error) {
        out << R"({"status":"rejected","reason":)" << std::quoted(error.reason) << '}';
    }
    return out.str();
}

std::string record_live_submission(const Path& directory, const Result& result,
                                   std::vector<uint8_t>* retained) {
    const auto& capture = *result.submission_for_file();
    const auto frame = directory / std::to_string(capture.sequence);
    require(mkdir(frame.c_str(), 0700) == 0, "progression_frame_directory_failed");
    auto bytes = encode_submission(capture);
    save_capture((frame / "frame.ps5s").c_str(), bytes);
    const auto receipt = progression_receipt(result, bytes);
    if (result.draw_inputs && receipt.starts_with(R"({"status":"matched")")) {
        for (size_t i = 0; i < result.draw_inputs->sampled_backings.size(); ++i)
            save_capture((frame / sampled_filename(i)).c_str(), result.draw_inputs->sampled_backings[i].payload());
        for (size_t i = 0; i < result.draw_inputs->initial_attachments.size(); ++i) {
            std::vector<uint8_t> scratch;
            save_capture((frame / attachment_filename(i)).c_str(), result.draw_inputs->initial_attachments[i].snapshot(scratch));
        }
    }
    const auto text = receipt + "\n";
    save(frame / "registration.json", text);
    if (retained) *retained = std::move(bytes);
    return sha256({reinterpret_cast<const uint8_t*>(text.data()), text.size()});
}

void LiveProgression::record(const Result& result) {
    record_live_submission(directory, result);
}

SubmissionDisposition LiveProgression::submit(const Result& result, cpu::Engine& engine,
                                              std::stop_token cancel) {
    @autoreleasepool {
        const auto& capture = *result.submission_for_file();
        const auto& registered = *result.submission_registration;
        require(capture.sequence == last_sequence + 1 && capture.sequence > last_sequence,
                "live_submission_out_of_order");
        if (!registration) registration = registered;
        require(*registration == registered, "live_registration_changed");
        const auto decoded = decode_dynamic_frame_metadata(capture);
        require(decoded.decoded && decoded.frame, "invalid_completion_frame");
        (void)match_registered_attachment(*decoded.frame, registered);
        require(decoded.frame->reset_state != no_frame_reset_packet ||
                (capture.sequence > 1 && result.submission_suspend_after == capture.sequence - 1),
                "live_frame_initial_state_unverified");
        auto ticket = reserve_frame(completions, *decoded.frame);
        const auto frame = directory / std::to_string(capture.sequence);
        const auto bytes = encode_submission(capture);
        const auto receipt = progression_receipt(result, bytes);
        const auto persisted = read_file(frame / "frame.ps5s", bytes.size(), bytes.size());
        require(persisted == bytes, "progression_capture_changed");
        const auto receipt_file = read_file(frame / "registration.json", 65536);
        const std::string receipt_text(receipt_file.begin(), receipt_file.end());
        require(receipt_text == receipt + "\n", "progression_registration_changed");
        const auto receipt_digest = sha256(receipt_file);
        require(receipt.starts_with(R"({"status":"matched")"), "live_submission_registration_unmatched");
        save(frame / "ready", "1\n");

        const auto completed = frame / "completion";
        const auto manifest = completed / "completion.json";
        const auto expires = std::chrono::steady_clock::now() + 10min;
        while (!std::filesystem::exists(manifest)) {
            require(!cancel.stop_requested(), "cancelled");
            require(!std::filesystem::exists(frame / "renderer.failed"), "live_submission_renderer_failed");
            require(std::chrono::steady_clock::now() < expires, "live_submission_completion_timeout");
            std::this_thread::sleep_for(100ms);
        }
        const auto json = read_file(manifest, 1024 * 1024);
        NSData* data = [NSData dataWithBytes:json.data() length:json.size()];
        bool nonblack{};
        completions.publish(ticket, [&] {
            nonblack = apply(object([NSJSONSerialization JSONObjectWithData:data options:0 error:nullptr]),
                             completed, result, engine, sha256(bytes), receipt_digest, cancel);
        });
        last_sequence = capture.sequence;
        std::ostringstream lifecycle;
        lifecycle << R"({"slot":)" << decoded.frame->flip.buffer << R"(,"ticket":)" << ticket.slot_ticket
                  << R"(,"readback_retired":true,"presented":false,"render_wait_ticket":)" << ticket.wait_ticket
                  << "}\n";
        save(frame / "flip-lifecycle.json", lifecycle.str());
        save(frame / "accepted", nonblack ? "nonblack\n" : "black\n");
        if (!controlled) return nonblack ? SubmissionDisposition::stop : SubmissionDisposition::resume;
        controlling = controlling || nonblack;
        if (!controlling) return SubmissionDisposition::resume;

        const auto command = frame / "step-control";
        const auto control_deadline = std::chrono::steady_clock::now() + 10min;
        while (!std::filesystem::exists(command)) {
            require(!cancel.stop_requested(), "cancelled");
            require(!std::filesystem::exists(frame / "renderer.failed"), "live_submission_renderer_failed");
            require(std::chrono::steady_clock::now() < control_deadline, "live_step_control_timeout");
            std::this_thread::sleep_for(50ms);
        }
        const auto control = read_file(command, 96);
        const std::string text(control.begin(), control.end());
        const auto action = step_control(text, receipt_digest);
        if (action == StepControl::stop) return SubmissionDisposition::stop;
        if (action == StepControl::cross) {
            require(cross_frame.empty(), "live_cross_not_released");
            cross_frame = frame;
            cross_pulse = CrossPulse::press;
        } else require(action == StepControl::advance, "invalid_live_step_control");
        return SubmissionDisposition::resume;
    }
}

namespace {
using Clock = std::chrono::steady_clock;

uint64_t ns(Clock::time_point time) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

uint64_t us(Clock::duration elapsed) {
    return std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
}

void validate_destinations(const ExpectedEffects& expected, const RealtimeSubmission& submission,
                           const cpu::Engine& engine) {
    const auto& capture = submission.capture;
    constexpr size_t budget = 64u * 1024 * 1024;
    size_t remaining = budget;
    Address previous_end = 0;
    for (const auto& [address, effect] : expected.resources) {
        require(effect.bytes <= remaining && address >= previous_end &&
                engine.gpu_writable(address, effect.bytes), "realtime_resource_extent");
        previous_end = address + effect.bytes;
        remaining -= effect.bytes;
        const auto aliases = [&](Address base, size_t bytes) {
            return bytes && overlaps(address, effect.bytes, base, bytes);
        };
        for (const auto* buffer : {&capture.commands, &capture.vertex, &capture.fragment})
            require(!aliases(buffer->address, buffer->words.size() * sizeof(Word)), "realtime_resource_alias");
        for (const auto& resource : capture.resources)
            require(!aliases(resource.address, resource.bytes.size()), "realtime_resource_alias");
        for (const auto& backing : submission.sampled_backings)
            require(!aliases(backing.resource.address, backing.payload().size()), "realtime_resource_alias");
    }
    for (const auto& label : expected.labels) {
        check_resource_range(label.address, label.bytes);
        for (const auto& backing : submission.sampled_backings)
            if (backing.lease)
                require(!overlaps(label.address, label.bytes, backing.resource.address, backing.lease->size),
                        "realtime_label_alias");
        require(label.address % label.bytes == 0 && engine.gpu_writable(label.address, label.bytes),
                "realtime_label_extent");
        for (const auto& [address, effect] : expected.resources)
            require(!overlaps(label.address, label.bytes, address, effect.bytes), "realtime_label_alias");
    }
}

void validate_completion(const RealtimeCompletion& completed, const RealtimeSubmission& submission,
                         ExpectedEffects& expected) {
    const auto& capture = submission.capture;
    const auto& frame = submission.frame;
    const auto& attachment = submission.attachment;
    const auto& surface = attachment.surface;
    require(completed.queue == capture.queue_id && completed.sequence == capture.sequence &&
            completed.flip_handle == frame.flip.handle && completed.flip_slot == frame.flip.buffer &&
            completed.flip_offset == frame.flip.offset && completed.attachment_writer_offset == attachment.draw_offset &&
            completed.surface == surface && completed.byte_storage && completed.rgba.size() == size_t(surface.row_bytes()) * surface.height,
            "realtime_completion_identity");
    require(completed.labels == expected.labels && completed.resources.size() == expected.resources.size(),
            "realtime_completion_effects");
    for (const auto& output : completed.resources) {
        const auto entry = expected.resources.find(output.address);
        require(entry != expected.resources.end(), "realtime_completion_resource");
        const auto& effect = entry->second;
        if (output.resident) {
            const auto& version = *output.resident;
            require(submission.resident_output && submission.resident_output->address == output.address &&
                    output.bytes.empty() && effect.last_draw && effect.surface == version.surface &&
                    version.sequence == capture.sequence && version.queue == capture.queue_id &&
                    version.surface.address == output.address && version.surface.size == submission.resident_output->size,
                    "invalid_resident_writer");
        }
        require(output.size() == effect.bytes && output.writer_offset == effect.offset &&
                output.version == effect.version && output.last_draw == effect.last_draw,
                "realtime_completion_writer");
        expected.resources.erase(entry);
    }
}
}

static auto frame_effects(const RealtimeSubmission& submission) {
    const auto& attachment = submission.attachment;
    auto expected = effects(submission.frame, submission.capture);
    const auto final = expected.resources.find(attachment.surface.address);
    require(final != expected.resources.end() && final->second.last_draw &&
            final->second.surface == attachment.surface && final->second.offset == attachment.draw_offset,
            "realtime_flip_writer");
    return expected;
}

void validate_session_completion(const RealtimeSubmission& submission, const RealtimeCompletion& completed,
                                 const cpu::Engine& engine) {
    auto expected = frame_effects(submission);
    validate_destinations(expected, submission, engine);
    validate_completion(completed, submission, expected);
}

struct RealtimeProgression::State {
    struct Work {
        std::shared_ptr<const Result> snapshot;
        DynamicFrameMetadata decoded;
        RegisteredAttachment attachment;
        // Deferred submissions borrow this ticket and its decoded frame until retirement.
        std::unique_ptr<const gpu::metal::AdmittedFrame> admitted;
        std::optional<RealtimeSubmission> submission;
        std::stop_token cancel;
        RealtimeCompletion completion;
        std::exception_ptr error;
        uint64_t renderer_us{}, prepare_us{};
        bool prepared{};
        bool done{};
    };

#ifdef PS5_ARM_OUTER_CLOCK
    DrawSnapshotStats snapshots;
#endif
    RealtimeRender render;
    RealtimeFrameObserver observe;
    std::optional<services::VideoBuffers::Registration> registration;
    QueueCompletion completions{gpu::video_slot_count};
    Word queue{}, last_sequence{};
    std::mutex mutex;
    std::condition_variable changed;
    std::shared_ptr<Work> active;
    bool closing{};
    RealtimePrepare prepare;
    std::thread preparer, worker;

    State(RealtimeRender renderer, RealtimeFrameObserver observer, RealtimePrepare prep)
        : render(std::move(renderer)), observe(std::move(observer)), prepare(std::move(prep)),
          worker([this] { run(false); }) {}

    ~State() {
        {
            std::lock_guard lock(mutex);
            closing = true;
        }
        changed.notify_all();
        if (preparer.joinable()) preparer.join();
        worker.join();
#ifdef PS5_ARM_OUTER_CLOCK
        snapshots.report();
#endif
    }

    void run(bool preparing) {
        // Match the guest launch thread's advisory QoS while running Metal work.
        (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [&] {
                return active ? active->prepared != preparing : closing;
            });
            if (!active) return;
            auto request = active;
            auto& work = *request;
            lock.unlock();
            @autoreleasepool {
                const auto start = Clock::now();
                try {
                    require(!work.cancel.stop_requested(), "cancelled");
                    if (preparing) prepare(*work.submission, work.cancel);
                    else work.completion = render(*work.submission, work.cancel);
                } catch (...) {
                    work.error = std::current_exception();
                }
                (preparing ? work.prepare_us : work.renderer_us) = us(Clock::now() - start);
            }
            lock.lock();
            // Handoff after cache lookup and enqueue. Never publish a partial
            // frame or release the guest write fence on a preparation error.
            if (preparing && !work.error) work.prepared = true;
            else {
                work.done = true;
                active = nullptr;
            }
            changed.notify_all();
        }
    }

    bool enqueue(const std::shared_ptr<Work>& work, auto&& install_fence) {
        std::unique_lock lock(mutex);
        require(!active && !closing, "realtime_submission_queue_busy");
        if (prepare && !preparer.joinable()) preparer = std::thread([this] { run(true); });
        // Complete all fallible admission steps before installing the callback.
        // No worker can access the request until this mutex is released.
        require(!work->cancel.stop_requested(), "cancelled");
        const bool pending = install_fence();
        work->prepared = !prepare;
        active = work;
        changed.notify_all();
        return pending;
    }

    void await(Work& work) {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return work.done; });
        if (work.error) std::rethrow_exception(work.error);
    }
};

RealtimeProgression::RealtimeProgression(RealtimeRender render, RealtimeFrameObserver observer, RealtimePrepare prepare) {
    require(bool(render), "realtime_renderer_missing");
    state = std::make_shared<State>(std::move(render), std::move(observer), std::move(prepare));
}

RealtimeProgression::~RealtimeProgression() = default;

SubmissionDisposition RealtimeProgression::submit(const Result& input, cpu::Engine& engine,
                                                  std::stop_token cancel, bool defer) try {
    const auto start = Clock::now();
    auto request = std::make_shared<State::Work>();
    request->cancel = cancel;
    if (defer) request->snapshot = std::make_shared<Result>(input);
    const auto& result = defer ? *request->snapshot : input;
    require(!cancel.stop_requested(), "cancelled");
    require(result.submission_for_file() && result.submission_registration && result.draw_inputs,
            "realtime_unverified_draw_inputs");
    // Generic compiled replay can consume the verified register capture
    // when the optional profile-specific enrichment has no matching profile.
    const auto& capture = *result.submission_for_file();
    const auto& registered = *result.submission_registration;
    auto& s = *state;
    require(capture.origin == Origin::live && capture.sequence == s.last_sequence + 1 &&
            capture.sequence > s.last_sequence && (!s.last_sequence || s.queue == capture.queue_id),
            "realtime_submission_out_of_order");
    if (!s.registration) s.registration = registered;
    require(*s.registration == registered, "realtime_registration_changed");

    const auto& decoded = request->decoded = decode_dynamic_frame_metadata(capture);
    require(decoded.decoded && decoded.frame, "realtime_submission_decode");
    const auto& frame = *decoded.frame;
    const auto& attachment = request->attachment = match_registered_attachment(frame, registered);
    const bool after_suspend = frame.reset_state == no_frame_reset_packet;
    require(!after_suspend || (capture.sequence > 1 && result.submission_suspend_after == capture.sequence - 1),
            "live_frame_initial_state_unverified");
    request->admitted.reset(new gpu::metal::AdmittedFrame(capture, frame));
    auto& submission = request->submission.emplace(RealtimeSubmission{
        capture, registered, frame, attachment, result.draw_inputs->sampled_backings, after_suspend,
        result, request->admitted.get(), request->snapshot});

    auto expected = frame_effects(submission);
    validate_destinations(expected, submission, engine);
    const auto* flag = std::getenv("PS5_UMA_CONFLICTS");
    const bool conflicts = flag && std::string_view(flag) == "1";
    for (const auto& backing : submission.sampled_backings) {
        if (!backing.lease) continue;
        require(cpu::current_gpu(engine, *backing.lease, false), "realtime_stale_input");
        if (!conflicts) defer = false;
    }

    const auto& surface = attachment.surface;
    const auto mode = direct_flip_mode(surface, std::getenv("PS5_UMA_DIRECT"), flag);
    if (mode != DirectFlip::staged) {
        submission.direct_flip = cpu::pin_gpu(engine, surface.address, surface.size, true);
        if (submission.direct_flip && mode == DirectFlip::synchronous) defer = false;
    }

    const auto* resident = std::getenv("PS5_UMA_RESIDENT");
    const auto* watch = std::getenv("PS5_UMA_WATCH");
    if (resident && std::string_view(resident) == "1" && !(watch && std::string_view(watch) == "1")) {
        const auto prior = cpu::gpu_version(engine);
        if (prior) defer = false;
        for (const auto& [address, effect] : expected.resources) {
            if (address == surface.address || !effect.last_draw || !effect.surface ||
                effect.bytes > 8u * 1024 * 1024 ||
                size_t(effect.surface->row_bytes()) * effect.surface->height != effect.bytes) continue;
            if (prior && prior->texture && prior->texture->surface == *effect.surface &&
                cpu::current_gpu(engine, prior->lease, true)) {
                submission.resident_output = prior->lease;
            } else {
                if (prior) engine.finish_gpu_writes();
                submission.resident_output = cpu::pin_gpu(engine, address, effect.bytes, true);
            }
            if (submission.resident_output) {
                defer = false;
                break;
            }
        }
    }
    auto ticket = reserve_frame(s.completions, frame);
    std::vector<cpu::GpuWriteRange> ranges;
    if (defer) {
        for (const auto& [address, resource] : expected.resources) ranges.push_back({address, resource.bytes});
        // The single queue joins before the next capture. Each borrowed
        // input stays pinned until this request has completed. Direct flips
        // are already covered by the expected resource writers above.
        for (const auto& backing : submission.sampled_backings)
            if (const auto& l = backing.lease)
                ranges.push_back({l->address, l->size, {}, true});
        // Even a full-width terminal label poll must join successful work.
        for (const auto& label : expected.labels) ranges.push_back({label.address, label.bytes});
    }
    auto publish = [owner = state, request, &engine, expected = std::move(expected),
                    start, ticket, cancel]() mutable {
        const auto join = Clock::now();
#ifdef PS5_ARM_OUTER_CLOCK
        OuterClock::Scope publication(OuterClock::publication, ns(join));
#endif
        auto& s = *owner;
        auto& work = *request;
        try {
#ifdef PS5_ARM_OUTER_CLOCK
            OuterClock::Scope wait(OuterClock::wait, ns(join));
#endif
            s.await(work);
        } catch (const gpu::Error& e) {
            throw std::runtime_error(e.reason);
        }
        // A failed check destroys the transaction on this owner thread,
        // after the worker has joined and before guest execution can resume.
        auto transaction = std::move(work.completion.direct_flip);
        const auto& submission = *work.submission;
        const auto& capture = submission.capture;
        const auto& frame = submission.frame;
        require(!cancel.stop_requested(), "cancelled");
        validate_completion(work.completion, submission, expected);
        const auto* direct = transaction ? &::ps5::live::flip_lease(*transaction) : nullptr;
        if (direct) {
            const auto& pinned = submission.direct_flip;
            const auto& surface = submission.attachment.surface;
            require(pinned && direct->owner == pinned->owner && direct->generation == pinned->generation &&
                    direct->address == surface.address && direct->size == surface.size &&
                    direct->offset == pinned->offset && cpu::current_gpu(engine, *direct, true),
                    "stale_direct_flip");
            require(std::ranges::any_of(work.completion.resources, [&](const auto& r) {
                return r.address == direct->address && r.last_draw && r.bytes.data() == direct->data() &&
                       r.bytes.size() == direct->size;
            }), "invalid_direct_flip");
        }
        require(!cancel.stop_requested(), "cancelled");

        const bool trace = uma::tracing();
        std::shared_ptr<cpu::GpuVersion> retained;
        for (const auto& resource : work.completion.resources) {
            if (!resource.resident) continue;
            const auto& lease = *submission.resident_output;
            require(cpu::current_gpu(engine, lease, true), "stale_resident_output");
            retained = std::make_shared<cpu::GpuVersion>();
            retained->lease = lease;
            retained->sequence = capture.sequence;
            retained->texture = resource.resident;
            retained->materialize = [texture = resource.resident, lease, trace] {
                const auto start = trace ? PublicationTrace::now() : 0;
                texture->materialize({lease.data(), lease.size});
                if (trace)
                    std::fprintf(stderr, "uma_materialize\t%u\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\n",
                                 texture->sequence, lease.address, lease.size, PublicationTrace::now() - start);
            };
        }
        PublicationTrace times;
        const auto writes_start = Clock::now();
        s.completions.publish(ticket, [&] {
            write_effects(engine, work.completion.resources, work.completion.labels, cancel,
                          trace ? &times : nullptr, direct, std::move(retained));
            if (transaction) ::ps5::live::commit_flip(*transaction);
        });
        s.last_sequence = capture.sequence;
        s.queue = capture.queue_id;
        const auto retired = Clock::now();
        if (s.observe) {
            const auto& completed = work.completion;
            s.observe({capture.queue_id, capture.sequence, frame.flip.buffer, frame.flip.offset,
                       capture.sequence, ns(start), ns(retired), work.renderer_us, completed.gpu_us,
                       us(retired - writes_start), completed.plan_us, completed.encode_us,
                       completed.wait_us, completed.readback_us, completed.gpu_commit_ns,
                       completed.gpu_complete_ns, ticket.slot_ticket, ticket.wait_ticket,
                       completed.prefix_encode_us, completed.gpu_overlap_us,
                       completed.split, ns(join), completed.terminal_draws,
                       completed.inline_draws, completed.zero_draws, completed.display, work.prepare_us, completed.shader_wait_us,
                       completed.host_timing}, completed.rgba, submission.result);
        }
        if (trace) {
            const auto observed = PublicationTrace::now();
            unsigned frame_number = 0;
#ifdef PS5_ARM_OUTER_CLOCK
            frame_number = OuterClock::current_return();
#endif
            size_t bytes = 0, labels = 0;
            static const bool watch = [] {
                const auto* value = std::getenv("PS5_UMA_WATCH");
                return value && std::string_view(value) == "1";
            }();
            std::vector<cpu::GpuWriteRange> outputs;
            for (const auto& resource : work.completion.resources) {
                const auto size = resource.size();
                bytes += size;
                uint64_t generation = 0, base = 0;
                for (const auto& m : submission.result.draw_inputs->output_mappings) {
                    if (resource.address >= m.base && size <= m.size && resource.address - m.base <= m.size - size) {
                        generation = m.generation;
                        base = m.base;
                        break;
                    }
                }
                std::fprintf(stderr, "uma_output\t%u\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%zu\n",
                             capture.sequence, resource.address, generation, base, size);
                if (watch) outputs.push_back({resource.address, size});
            }
            if (watch) {
                cpu::watch_uma_outputs(engine, capture.sequence, outputs);
                std::fprintf(stderr, "uma_watch\t%u\n", capture.sequence);
            }
            for (const auto& label : work.completion.labels) labels += label.bytes;
            std::fprintf(stderr, "uma_publish\t%u\t%u\t%u\t%zu\t%zu\t%" PRIu64 "\t%" PRIu64
                         "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\n",
                         capture.queue_id, capture.sequence, frame_number, bytes, labels, ns(join),
                         ns(writes_start), times.checked, times.copied, times.released, ns(retired), observed);
        }
    };
#ifdef PS5_ARM_OUTER_CLOCK
    if (defer && OuterClock::measuring()) s.snapshots.observe(input, result);
#endif
    const bool pending = s.enqueue(request, [&] {
        return defer && engine.defer_gpu_writes(ranges, publish);
    });
    if (pending) return SubmissionDisposition::pending;
    // With no fence the owner stays paused until publication.
    publish();
    return SubmissionDisposition::resume;
} catch (const gpu::Error& e) {
    throw std::runtime_error(e.reason);
}

std::string read_validation_profile(const char* filename) {
    char executable[PATH_MAX];
    uint32_t size = sizeof(executable);
    require(!_NSGetExecutablePath(executable, &size), "profile_executable_path_failed");
#ifdef PS5_STATIC_FIXTURES
    const auto path = std::filesystem::path(PS5_STATIC_FIXTURES) / filename;
#else
    const auto path = std::filesystem::canonical(executable).parent_path() / "fixtures" / filename;
#endif
    const auto bytes = read_file(path, ProfileReader::max_bytes);
    return {bytes.begin(), bytes.end()};
}

RealtimeGameplay::RealtimeGameplay(Path path, bool compact_readbacks, bool advance, bool record)
    : directory(std::move(path)), benchmark(std::in_place,
          GameplayProfile::parse(read_validation_profile("gameplay.profile")), advance, record),
      source([this] { return sample_script(); }), compact(compact_readbacks) {
    require(mkdir(directory.c_str(), 0700) == 0, "realtime_gameplay_directory_create_failed");
}

void RealtimeGameplay::failed(const Result& result, std::string_view reason) {
    if (!benchmark || reason != "realtime_shader_cache_miss" ||
        std::filesystem::exists(directory / std::to_string(result.submission_for_file()->sequence))) return;
    record_live_submission(directory, result);
    save(directory / std::to_string(result.submission_for_file()->sequence) / "failed", reason);
}

void RealtimeGameplay::retired(const Result& result, cpu::Engine& engine, std::stop_token cancel,
                               const RealtimeFrameTiming& timing, std::span<const uint8_t> rgba) {
    if (hold.retire())
        std::clog << "PAD_RELEASE " << timing.sequence << " samples=" << hold_samples << std::endl;
    if (!observe(timing, rgba, [&] { return sha256(rgba); })) return;
    const bool intro = benchmark->intro(timing);
    if (!nonblack_pixels) {
        last_color.clear();
        return;
    }

    const auto digest = sha256(rgba);
    if (digest == last_color && (intro || benchmark->allow_compact())) return;
    const auto frame = directory / std::to_string(timing.sequence);
    const auto& capture = *result.submission_for_file();
    const auto decoded = decode_dynamic_frame_metadata(capture);
    require(decoded.decoded && decoded.frame && result.submission_registration,
            "realtime_gameplay_registration_missing");
    const auto attachment = match_registered_attachment(*decoded.frame, *result.submission_registration);
    const auto& surface = attachment.surface;
    std::string receipt_digest;
    if (compact && (intro || benchmark->allow_compact())) {
        require(mkdir(frame.c_str(), 0700) == 0, "progression_frame_directory_failed");
        uLongf size = compressBound(rgba.size());
        std::vector<uint8_t> compressed(size);
        require(compress2(compressed.data(), &size, rgba.data(), rgba.size(), Z_BEST_SPEED) == Z_OK,
                "realtime_readback_compression_failed");
        compressed.resize(size);
        save_capture((frame / "pixels.z").c_str(), compressed);
        save(frame / "hash", digest);
        const auto receipt = registration_receipt(result, encode_submission(capture)) + "\n";
        save(frame / "registration.json", receipt);
        receipt_digest = sha256({reinterpret_cast<const uint8_t*>(receipt.data()), receipt.size()});
    } else {
        receipt_digest = record_live_submission(directory, result);
        std::vector<uint8_t> tiled(surface.size);
        require(engine.memory().read(surface.address, tiled) == cpu::CopyResult::ok,
                "realtime_gameplay_guest_read_failed");
        save_capture((frame / "selected-flip.rgba").c_str(), rgba);
        save_capture((frame / "guest-completed.tiled").c_str(), tiled);

        std::ostringstream lifecycle;
        lifecycle << R"({"slot":)" << timing.slot << R"(,"ticket":)" << timing.display_ticket
                  << R"(,"readback_retired":true,"presented":false,"render_wait_ticket":)" << timing.render_wait_ticket
                  << R"(,"nonblack_pixels":)" << nonblack_pixels << R"(,"rgba_sha256":")" << digest
                  << R"(","registration_sha256":")" << receipt_digest
                  << R"(","guest_tiled_sha256":")" << sha256(tiled) << R"("})" << '\n';
        save(frame / "flip-lifecycle.json", lifecycle.str());
        save(frame / "accepted", "nonblack\n");
    }
    if (intro || hold.active()) {
        last_color = digest;
        return;
    }
    last_color = digest;

    StepControl action{};
    if (auto scripted = benchmark->captured(timing, nonblack_pixels, digest)) {
        action = *scripted;
        if (action == StepControl::cross)
            save(frame / "step-control", "cross\n" + receipt_digest + "\n");
    } else {
        const auto command = frame / "step-control";
        std::clog << "RT_DECISION " << timing.sequence << '\n' << std::flush;
        const auto deadline = Clock::now() + 10min;
        while (!std::filesystem::exists(command)) {
            require(!cancel.stop_requested(), "cancelled");
            require(Clock::now() < deadline, "realtime_gameplay_control_timeout");
            std::this_thread::sleep_for(50ms);
        }
        const auto control = read_file(command, 96);
        const std::string_view text{reinterpret_cast<const char*>(control.data()), control.size()};
        manual_buttons = 0;
        if (text.starts_with("pad-") && text.size() == 74 && text.substr(8) == "\n" + receipt_digest + "\n") {
            const auto result = std::from_chars(text.data() + 4, text.data() + 8, manual_buttons, 16);
            require(result.ec == std::errc{} && result.ptr == text.data() + 8, "invalid_manual_pad");
            action = StepControl::advance;
        } else action = step_control(text, receipt_digest);
    }
    if (action == StepControl::stop) {
        finish = true;
        return;
    }
    require(action != StepControl::invalid, "invalid_live_step_control");
    if (action == StepControl::cross || action == StepControl::jump_right) {
        require(cross_frame.empty(), "live_cross_not_released");
        cross_frame = frame;
        cross_pulse = CrossPulse::press;
    }
    if (action == StepControl::right || action == StepControl::jump_right ||
        action == StepControl::left || action == StepControl::hold_cross || action == StepControl::wiggle) {
        hold.start(action);
        hold_samples = 0;
        const auto label = action == StepControl::wiggle ? "PAD_WIGGLE " :
                           action == StepControl::left ? "PAD_LEFT " :
                           action == StepControl::hold_cross ? "PAD_CROSS " : "PAD_RIGHT ";
        std::clog << label << timing.sequence << std::endl;
    }
}

services::Pad::Input RealtimeGameplay::sample_script() {
    services::Pad::Input input{};
    if (manual_buttons) {
        input.buttons = manual_buttons;
        if (manual_buttons & 0x80) input.left_x = 0;
        if (manual_buttons & 0x20) input.left_x = 255;
        if (manual_buttons & 0x10) input.left_y = 0;
        if (manual_buttons & 0x40) input.left_y = 255;
    }
    if (hold.active()) {
        ++hold_samples;
        if (hold.action == StepControl::hold_cross) {
            input.buttons = 0x4000;
        } else {
            const bool left = hold.left();
            input.buttons = left ? 0x80 : 0x20;
            input.left_x = left ? 0 : 255;
        }
    }
    switch (next_cross_sample(cross_pulse)) {
    case CrossPulse::press:
        save(cross_frame / "cross-pressed", "1\n");
        input.buttons |= 0x4000;
        break;
    case CrossPulse::release:
        save(cross_frame / "cross-released", "1\n");
        cross_frame.clear();
        break;
    case CrossPulse::idle:
        break;
    }
    return input;
}

services::Pad::Input LiveProgression::sample_pad() {
    switch (next_cross_sample(cross_pulse)) {
    case CrossPulse::press:
        save(cross_frame / "cross-pressed", "1\n");
        return {.buttons = 0x4000};
    case CrossPulse::release:
        save(cross_frame / "cross-released", "1\n");
        cross_frame.clear();
        break;
    case CrossPulse::idle:
        break;
    }
    return {};
}
}
