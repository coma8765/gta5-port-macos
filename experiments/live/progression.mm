#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>

#include "progression.hpp"
#include "gpu/fill_dispatch.hpp"
#include "macos/guest_tiles.hpp"
#include "runtime/submission_registration.hpp"
#include "../gpu/save.hpp"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <map>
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

std::string progression_receipt(const Result& result, std::span<const uint8_t> bytes) {
    auto receipt = registration_receipt(result, bytes);
    if (!result.draw_inputs || result.draw_inputs->sampled_backings.empty() ||
        !receipt.starts_with(R"({"status":"matched")")) return receipt;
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
               << R"(,"bytes":)" << backing.resource.bytes.size()
               << R"(,"file":")" << sampled_filename(index)
               << R"(","sha256":")" << sha256(backing.resource.bytes) << R"("})";
    }
    suffix << "]}";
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
struct Label {
    Address address{};
    size_t offset{}, bytes{};
    uint64_t value{};
};
struct ExpectedEffects {
    std::map<Address, ExpectedResource> resources;
    std::vector<Label> labels;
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
        if (sync.kind == SyncOp::write_data || sync.kind == SyncOp::release_mem) {
            const auto base = capture.commands.address;
            const auto size = capture.commands.words.size() * sizeof(Word);
            require(sync.address >= base && sync.address - base <= size - 4 && sync.bytes == 4,
                    "completion_scratch_label_outside_dcb");
            result.labels.push_back({sync.address, sync.offset, 4, sync.value});
        } else if (sync.kind == SyncOp::standalone_release) {
            const auto data_select = sync.mask >> 29;
            const auto interrupt = (sync.mask >> 24) & 7;
            require(interrupt == 0 && data_select <= 2, "unsupported_live_release_effect");
            if (data_select && sync.address)
                result.labels.push_back({sync.address, sync.offset, 4 * size_t(data_select), sync.standalone_value});
        }
    }
    return result;
}

bool overlaps(Address a, size_t asize, Address b, size_t bsize) {
    return a <= b ? b - a < asize : a - b < bsize;
}

bool apply(NSDictionary* document, const Path& completed, const Result& result, cpu::Engine& engine,
           std::string_view digest, std::string_view receipt_digest, std::stop_token cancel) {
    const auto& capture = *result.submission_for_file();
    const auto decoded = decode_dynamic_frame_metadata(capture);
    require(decoded.decoded && decoded.frame && result.submission_registration, "invalid_completion_frame");
    const auto& frame = *decoded.frame;
    const auto& registration = *result.submission_registration;
    const auto attachment = match_registered_attachment(frame, registration);
    require(!frame.rendering_wait || frame.rendering_wait->index < registration.addresses.size(),
            "invalid_live_rendering_wait");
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
    auto write = [&](Address address, std::span<const uint8_t> bytes) {
        require(engine.memory().write(address, bytes) == cpu::CopyResult::ok,
                "completion_guest_write_failed");
    };
    for (const auto& resource : writes) write(resource.address, resource.bytes);
    for (const auto& label : expected.labels) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(uint64_t)>>(label.value);
        write(label.address, std::span(bytes).first(label.bytes));
    }
    for (size_t i = 0; i < pixels.size(); i += 4)
        if (pixels[i] || pixels[i + 1] || pixels[i + 2]) return true;
    return false;
}
}

void LiveProgression::record(const Result& result) {
    const auto& capture = *result.submission_for_file();
    const auto frame = directory / std::to_string(capture.sequence);
    require(mkdir(frame.c_str(), 0700) == 0, "progression_frame_directory_failed");
    const auto bytes = encode_submission(capture);
    save_capture((frame / "frame.ps5s").c_str(), bytes);
    const auto receipt = progression_receipt(result, bytes);
    if (result.draw_inputs && receipt.starts_with(R"({"status":"matched")")) {
        for (size_t i = 0; i < result.draw_inputs->sampled_backings.size(); ++i)
            save_capture((frame / sampled_filename(i)).c_str(), result.draw_inputs->sampled_backings[i].resource.bytes);
    }
    save(frame / "registration.json", receipt + "\n");
}

SubmissionDisposition LiveProgression::submit(const Result& result, cpu::Engine& engine,
                                              std::stop_token cancel) {
    @autoreleasepool {
        const auto& capture = *result.submission_for_file();
        const auto& registered = *result.submission_registration;
        require(capture.sequence == last_sequence + 1 && capture.sequence > last_sequence,
                "live_submission_out_of_order");
        if (!registration) registration = registered;
        require(registration->handle == registered.handle && registration->addresses == registered.addresses &&
                registration->attribute == registered.attribute, "live_registration_changed");
        const auto decoded = decode_dynamic_frame_metadata(capture);
        require(decoded.decoded && decoded.frame, "invalid_completion_frame");
        (void)match_registered_attachment(*decoded.frame, registered);
        require(decoded.frame->reset_state != no_frame_reset_packet ||
                (capture.sequence > 1 && result.submission_suspend_after == capture.sequence - 1),
                "live_frame_initial_state_unverified");
        auto& slot = slots.at(decoded.frame->flip.buffer);
        require(slot.issued == slot.retired, "live_flip_slot_still_reserved");
        const auto ticket = ++slot.issued;

        // The driver captures the rendering wait after reserving the flip
        // at its earlier packet offset. A wait for the current slot may
        // name this ticket. The synchronous completion retires it before
        // the modeled terminal wait can allow another submission.
        const auto& wait = decoded.frame->rendering_wait;
        require(!wait || wait->index < slots.size(), "invalid_live_rendering_wait");
        const auto wait_ticket = wait ? slots.at(wait->index).issued : 0;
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
        const bool nonblack = apply(object([NSJSONSerialization JSONObjectWithData:data options:0 error:nullptr]),
                                    completed, result, engine, sha256(bytes), receipt_digest, cancel);
        slot.retired = ticket;
        require(!wait || slots.at(wait->index).retired >= wait_ticket, "live_rendering_wait_pending");
        last_sequence = capture.sequence;
        std::ostringstream lifecycle;
        lifecycle << R"({"slot":)" << decoded.frame->flip.buffer << R"(,"ticket":)" << ticket
                  << R"(,"readback_retired":true,"presented":false,"render_wait_ticket":)" << wait_ticket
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
