#include "gpu/submission.hpp"
#include "gpu/alias.hpp"

#ifdef PS5_ARM_CAPTURE_COSTS
#include "gpu/submission_probe.hpp"
#include <algorithm>
#include <chrono>
#include <new>
#endif

#include <limits>
#include <zlib.h>

namespace ps5::gpu {
namespace {
constexpr Word magic = 0x53355350; // PS5S, little endian
constexpr Word version = 1;
constexpr std::size_t header_bytes = 32, descriptor_bytes = 12, crc_bytes = 4;

void check_count(std::size_t count) {
    if (count > max_submission_resources) throw Error{"invalid_submission_resource_count", 28};
}

void check_header(const SubmissionCapture& capture) {
    if (capture.origin != Origin::generated && capture.origin != Origin::live)
        throw Error{"invalid_submission_origin", 8};
    if (!capture.queue_id) throw Error{"invalid_submission_queue", 12};
    if (!capture.sequence) throw Error{"invalid_submission_sequence", 16};
    if (!capture.submit_pc) throw Error{"invalid_submission_pc", 20};
}

Word checksum(std::span<const uint8_t> bytes) {
    return crc32(0, bytes.data(), static_cast<uInt>(bytes.size()));
}

struct Reader {
    std::span<const uint8_t> bytes;
    std::size_t offset = 0;

    std::span<const uint8_t> take(std::size_t size) {
        if (size > bytes.size() - offset) throw Error{"truncated_submission", bytes.size()};
        auto result = bytes.subspan(offset, size);
        offset += size;
        return result;
    }

    Word word() {
        const auto data = take(4);
        Word result = 0;
        for (unsigned i = 0; i < 4; ++i) result |= Word(data[i]) << (8*i);
        return result;
    }

    Address wide() {
        const auto low = word();
        return low | (Address(word()) << 32);
    }
};
}

#ifdef PS5_ARM_CAPTURE_COSTS
thread_local SubmissionProbe* SubmissionProbe::active = nullptr;

SubmissionProbe::SubmissionProbe(bool enable) noexcept
    : records(enable ? new (std::nothrow) Record[capacity] : nullptr), previous(active) {
    active = enable ? this : nullptr;
}

SubmissionProbe::~SubmissionProbe() { active = previous; }

// Only Layout::disjoint reaches this table. Preserve empty word slots and
// resource order. No payload contents or borrowed pointers survive the call.
bool SubmissionProbe::match(BufferRange commands, BufferRange vertex, BufferRange fragment,
                            std::span<const BufferRange> resources) noexcept {
    auto same = [](BufferRange a, BufferRange b) {
        return a.address == b.address && a.bytes == b.bytes;
    };
    for (std::size_t i = 0; i < used; ++i) {
        const auto& r = records[i];
        if (r.count == resources.size() && same(r.commands, commands) && same(r.vertex, vertex) &&
            same(r.fragment, fragment) &&
            std::equal(resources.begin(), resources.end(), r.resources.begin(), same))
            return true;
    }
    if (!records || used == capacity) {
        ++overflow;
        return false;
    }
    auto& r = records[used++];
    r.commands = commands;
    r.vertex = vertex;
    r.fragment = fragment;
    r.count = resources.size();
    std::copy(resources.begin(), resources.end(), r.resources.begin());
    return false;
}
#endif

void validate_ranges(BufferRange commands, BufferRange vertex, BufferRange fragment,
                     std::span<const BufferRange> resources, Layout layout) {
#ifdef PS5_ARM_CAPTURE_COSTS
    using Clock = std::chrono::steady_clock;
    auto* const probe = SubmissionProbe::active;
    const auto validation_start = probe ? Clock::now() : Clock::time_point{};
#endif
    check_count(resources.size());
    std::array<BufferRange, 3 + max_submission_resources> seen;
    std::size_t count = 0, offset = header_bytes;
    auto add = [&](BufferRange range, bool words, bool optional) {
        const auto [address, size] = range;
        if (!size && (!optional || address))
            throw Error{"empty_submission_buffer", offset, address, size};
        if (words && (address % 4 || size % 4))
            throw Error{"unaligned_submission_buffer", offset, address, size};
        if (words && size / 4 > max_submission_words)
            throw Error{"invalid_submission_word_count", offset + 8, address, size};
        if (offset + descriptor_bytes + crc_bytes > max_submission_bytes ||
            size > max_submission_bytes - offset - descriptor_bytes - crc_bytes)
            throw Error{"submission_too_large", offset + 8, address, size};
        if (size) {
            if (size - 1 > std::numeric_limits<Address>::max() - address)
                throw Error{"submission_address_overflow", offset, address, size};
            for (std::size_t i = 0; i < count; ++i) {
                const auto [start, length] = seen[i];
                if (start <= address ? address - start < length : start - address < size)
                    throw Error{"overlapping_submission_buffers", offset, address, size};
            }
            // Resources must remain mutually disjoint for the GPU memory map.
            // Check generated word buffers against all copies after the read.
            if (!words || layout == Layout::disjoint) seen[count++] = range;
        }
        offset += descriptor_bytes + size;
    };
    add(commands, true, false);
    add(vertex, true, true);
    add(fragment, true, true);
    for (auto range : resources) add(range, false, false);
#ifdef PS5_ARM_CAPTURE_COSTS
    if (probe) {
        using std::chrono::nanoseconds;
        const auto end = Clock::now();
        const auto elapsed = std::chrono::duration_cast<nanoseconds>(end - validation_start).count();
        ++probe->calls;
        probe->validation_ns += elapsed;
        probe->ranges += resources.size() + 1 + (vertex.bytes != 0) + (fragment.bytes != 0);
        // On success every retained range was compared with every earlier
        // one. Generated word buffers precede resources and never enter seen.
        if (count) probe->comparisons += count * (count - 1) / 2;
        if (layout == Layout::generated_draw) ++probe->generated;
        if (layout == Layout::disjoint) {
            const auto before = Clock::now();
            const bool repeat = probe->match(commands, vertex, fragment, resources);
            probe->matching_ns += std::chrono::duration_cast<nanoseconds>(Clock::now() - before).count();
            if (repeat) {
                ++probe->repeats;
                probe->repeated_ns += elapsed;
            }
        }
    }
#endif
}

void validate_submission(const SubmissionCapture& capture, Layout layout) {
    check_header(capture);
    check_count(capture.resources.size());
    std::array<BufferRange, max_submission_resources> resources;
    std::size_t count = 0;
    for (const auto& resource : capture.resources)
        resources[count++] = {resource.address, resource.bytes.size()};
    auto range = [](const WordBuffer& buffer) {
        return BufferRange{buffer.address, buffer.words.size() * sizeof(Word)};
    };
    validate_ranges(range(capture.commands), range(capture.vertex), range(capture.fragment),
                    std::span{resources}.first(count), layout);
    if (layout == Layout::generated_draw) {
        const WordBuffer* buffers[]{&capture.commands, &capture.vertex, &capture.fragment};
        for (std::size_t i = 0; i < std::size(buffers); ++i) {
            const auto& buffer = *buffers[i];
            for (std::size_t j = 0; j < i; ++j)
                check_alias(buffer.address, buffer.words, buffers[j]->address, buffers[j]->words,
                            capture.sequence - 1);
            for (const auto& resource : capture.resources)
                check_alias(buffer.address, buffer.words, resource.address, resource.bytes,
                            capture.sequence - 1);
        }
    }
}

std::vector<uint8_t> encode_submission(const SubmissionCapture& capture) {
    validate_submission(capture);
    std::vector<uint8_t> bytes;
    auto append = [&](Word value) {
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(uint8_t(value >> (8*i)));
    };
    auto wide = [&](Address value) {
        append(Word(value));
        append(Word(value >> 32));
    };
    append(magic);
    append(version);
    append(Word(capture.origin));
    append(capture.queue_id);
    append(capture.sequence);
    wide(capture.submit_pc);
    append(Word(capture.resources.size()));
    for (auto buffer : {&capture.commands, &capture.vertex, &capture.fragment}) {
        wide(buffer->address);
        append(Word(buffer->words.size()));
        for (auto word : buffer->words) append(word);
    }
    for (const auto& resource : capture.resources) {
        wide(resource.address);
        append(Word(resource.bytes.size()));
        bytes.insert(bytes.end(), resource.bytes.begin(), resource.bytes.end());
    }
    append(checksum(bytes));
    return bytes;
}

SubmissionCapture decode_submission(std::span<const uint8_t> bytes) {
    if (bytes.size() > max_submission_bytes) throw Error{"submission_too_large", max_submission_bytes};
    if (bytes.size() < header_bytes + crc_bytes) throw Error{"truncated_submission", bytes.size()};
    const auto end = bytes.size() - crc_bytes;
    Reader in{bytes.first(end)};
    if (in.word() != magic) throw Error{"invalid_submission_magic", 0};
    if (in.word() != version) throw Error{"unsupported_submission_version", 4};
    if (checksum(in.bytes) != Reader{bytes, end}.word()) throw Error{"submission_crc_mismatch", end};
    SubmissionCapture capture;
    capture.origin = Origin(in.word());
    capture.queue_id = in.word();
    capture.sequence = in.word();
    capture.submit_pc = in.wide();
    check_header(capture);
    const auto count = in.word();
    check_count(count);

    // Borrow inline payloads until every descriptor and the exact file size pass preflight.
    std::array<BufferRange, 3 + max_submission_resources> ranges;
    std::array<std::span<const uint8_t>, 3 + max_submission_resources> payloads;
    for (std::size_t i = 0; i < 3 + count; ++i) {
        const auto address = in.wide();
        const auto units = in.word();
        if (i < 3 && units > max_submission_words)
            throw Error{"invalid_submission_word_count", in.offset - 4, address};
        const std::size_t size = i < 3 ? units * 4 : units;
        ranges[i] = {address, size};
        payloads[i] = in.take(size);
    }
    if (in.offset != end) throw Error{"trailing_submission_data", in.offset};
    validate_ranges(ranges[0], ranges[1], ranges[2], std::span{ranges}.subspan(3, count));

    std::size_t i = 0;
    for (auto buffer : {&capture.commands, &capture.vertex, &capture.fragment}) {
        buffer->address = ranges[i].address;
        Reader words{payloads[i++]};
        buffer->words.resize(words.bytes.size() / 4);
        for (auto& word : buffer->words) word = words.word();
    }
    capture.resources.reserve(count);
    for (; i < 3 + count; ++i)
        capture.resources.push_back({ranges[i].address, {payloads[i].begin(), payloads[i].end()}});
    return capture;
}
}
