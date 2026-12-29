#pragma once

#include "services/apr_read_budget.hpp"
#include "services/archive_probe.hpp"

#include "content/internal.hpp"
#include "services/guest_files.hpp"

#include "services/scoped_equeue.hpp"
#include "services/ampr_markers.hpp"
#include "services/ampr_counter.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <variant>
#include <algorithm>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libkernel.txt. Regular resolve calls
// only, followed by sceKernelAprGetFileSize and sceKernelAprGetFileStat.
inline constexpr std::array<std::string_view, 6> scoped_apr_nids{
    "WT-5NKy42fw", "gEpBkcwxUjw", "i3HWvW35jao", "w5fcCG+t31g", "WvEu7yl3Ivg", "ApkYaHb8Sek"
};
// SubmitCommandBuffer, AndGetId, AndGetResult, WaitCommandBuffer.
inline constexpr std::array<std::string_view, 4> scoped_apr_submit_nids{
    "eE4Szl8sil8", "qvMUCyyaCSI", "ASoW5WE-UPo", "rqwFKI4PAiM"
};

// AnyPS5 7251c7a8 libkernel/Apr/src/Apr.cpp _entryPath, _resolveAll,
// _resolve and _fail. One serialized session with a stable, read-only /app0.
class ScopedApr {
    GuestFiles& guest;
    ScopedEqueue* queues;
    AmprCounters* counters;
    static constexpr auto normal_budget = uint64_t(AprReadBudget::ordinary);
    uint64_t read_budget;
    const bool trace_reads = [] {
        const char* value = std::getenv("PS5_TRACE_APR_READS");
        return value && std::string_view(value) == "1";
    }();
    struct File { std::string name; uint64_t size; };
    std::vector<File> files;
    std::map<std::string, uint32_t, std::less<>> ids;
    size_t retained{};
    uint32_t error{};
    uint32_t issued{};
    std::map<uint32_t, uint32_t> failures;
    static constexpr uint32_t missing = UINT32_MAX;
    static constexpr size_t path_limit = 1024;

    uint32_t fail(uint32_t code) {
        error = code;
        return UINT32_MAX;
    }

    static bool store(cpu::GuestMemory& memory, uint64_t base, uint32_t index, auto value) {
        const uint64_t offset = uint64_t(index) * sizeof(value);
        using Bytes = std::array<uint8_t, sizeof(value)>;
        return base <= UINT64_MAX - offset - (sizeof(value) - 1) &&
               memory.write(base + offset, std::bit_cast<Bytes>(value)) == cpu::CopyResult::ok;
    }

    // A full 1024 bytes without a terminator is an unresolved name. A
    // failed copy is EFAULT and must not publish an ENOENT index.
    static bool copy_path(cpu::GuestMemory& memory, uint64_t address, std::string& text, size_t& budget) {
        for (size_t i = 0; i < path_limit; ++i) {
            if (!budget) throw std::runtime_error("apr_path_budget");
            --budget;
            uint8_t c{};
            if (address > UINT64_MAX - i ||
                memory.read(address + i, {&c, 1}) != cpu::CopyResult::ok) return false;
            if (!c) break;
            text.push_back(char(c));
        }
        return true;
    }

    uint32_t resolve(std::string_view path) {
        if (path.size() >= path_limit || !path.starts_with("/app0/")) return missing;
        path.remove_prefix(6);
        if (path.empty() || path.find(':') != path.npos) return missing;
        if (GuestFilePath::validate_relative(path)) return missing;
        if (const auto it = ids.find(path); it != ids.end()) return it->second;
        std::optional<content::Entry> entry;
        try { entry = guest.source().stat(path); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "not_directory") return missing;
            throw;
        }
        guest.check_cancel();
        if (!entry || entry->directory) return missing;
        if (files.size() >= 65536 || path.size() > (16u << 20) - retained)
            throw std::runtime_error("apr_registry_limit");
        const auto id = uint32_t(files.size());
        files.push_back({std::string(path), entry->size});
        ids.emplace(files.back().name, id);
        retained += path.size();
        return id;
    }

    struct Read {
        uint32_t file;
        uint64_t destination, size, offset;
    };

    struct Event { uint64_t queue, ident, data; };
    struct WriteAddress { uint64_t destination, value; };
    using Operation = std::variant<Read, Event, WriteAddress>;

    // Apr.cpp _execute, native reads, writes and events. Validate the entire immutable
    // snapshot before publishing outputs or running any command.
    std::vector<Operation> decode(std::span<const uint8_t> commands,
                                  std::optional<AmprCounters>& next) const {
        std::vector<Operation> ops;
        uint64_t budget = read_budget; // session work cap per submit
        while (!commands.empty()) {
            if (const auto n = ampr_marker_size(commands)) {
                commands = commands.subspan(n);
                continue;
            }
            if (commands.size() < 4) throw std::runtime_error("truncated_apr_command");
            const content::detail::View view{commands};
            const auto first = view.get<uint32_t>(0);
            if (first == 3 || first == 5) {
                const size_t size = first == 3 ? 24 : 40;
                if (commands.size() < size) throw std::runtime_error("truncated_apr_command");
                if (!counters) throw std::runtime_error("missing_apr_counters");
                if (!next) next.emplace(*counters);
                std::array<uint64_t, 5> packet{};
                std::memcpy(packet.data(), commands.data(), size);
                if (!ampr_counter(*next, packet, "apr_counter_would_block"))
                    throw std::runtime_error("invalid_apr_counter");
                commands = commands.subspan(size);
                continue;
            }
            if (first == 2) {
                // AprCommandBuffer.hpp WriteAddressCommand, shared by the
                // unversioned and 04_00 AMPR recorders. Only plain stores.
                if (commands.size() < 32) throw std::runtime_error("truncated_apr_command");
                const auto address = view.get<uint64_t>(8);
                if (view.get<uint32_t>(4) != 32 || !address || (address & 7) || view.get<uint32_t>(28))
                    throw std::runtime_error("invalid_apr_write_address");
                if (view.get<uint32_t>(24)) throw std::runtime_error("unsupported_apr_write_flags");
                ops.emplace_back(WriteAddress{address, view.get<uint64_t>(16)});
                commands = commands.subspan(32);
                continue;
            }
            if (first == 6) {
                // AprCommandBuffer.hpp WriteKernelEventQueueCommand (host encoding).
                if (!queues) throw std::runtime_error("missing_apr_equeue");
                if (commands.size() < 40) throw std::runtime_error("truncated_apr_command");
                if (view.get<uint32_t>(4) != 40 || !view.get<uint64_t>(8) || view.get<uint64_t>(32))
                    throw std::runtime_error("invalid_apr_event");
                ops.emplace_back(Event{view.get<uint64_t>(8), view.get<uint64_t>(16), view.get<uint64_t>(24)});
                commands = commands.subspan(40);
                continue;
            }
            const auto format = first & 0xc0000fffu;
            if (format != 0x428 && format != 0x528)
                throw std::runtime_error("unsupported_apr_command");
            const size_t length = format == 0x528 ? 24 : 20;
            if (commands.size() < length) throw std::runtime_error("truncated_apr_command");
            const auto file = view.get<uint32_t>(8);
            const auto packed = view.get<uint32_t>(16);
            const auto high = length == 24 ? view.get<uint32_t>(20) : 0u;
            if ((file & 0x80000000u) || (packed & 0x30000u) || high > 0xff)
                throw std::runtime_error("unsupported_apr_read_flags");
            const uint64_t destination = (uint64_t(packed & 0xffff) << 32) | view.get<uint32_t>(12);
            const uint64_t size = uint64_t(view.get<uint32_t>(4)) + 1;
            constexpr uint64_t limit = 0xf00000000000ull;
            if (destination > limit || size > limit - destination)
                throw std::runtime_error("invalid_apr_read_range");
            if (size > budget) {
                const auto prior = std::count_if(ops.begin(), ops.end(), [](const Operation& op) {
                    return std::holds_alternative<Read>(op);
                });
                throw AprReadBudgetError(prior + 1, size, budget, read_budget);
            }
            budget -= size;
            const uint64_t offset = (uint64_t(high) << 32) | (packed & 0xfffc0000u) | (first >> 12);
            ops.emplace_back(Read{file, destination, size, offset});
            commands = commands.subspan(length);
        }
        return ops;
    }

    struct StagedRead {
        content::Bytes data;
        bool failed{};
    };
    static uint64_t available(const Read& read, const File& file) {
        return std::min(read.size, file.size - std::min(file.size, read.offset));
    }

    // Consecutive small reads of one file can share path validation. Keep
    // all bytes private until the file and its exact path are rechecked.
    std::vector<StagedRead> stage_run(std::span<const Operation> ops, bool& enabled) const {
        using Run = content::detail::DirectoryRun;
        const auto id = std::get<Read>(ops.front()).file;
        if (id >= files.size()) return {};
        const auto& file = files[id];
        size_t count = 0, remaining = Run::max_bytes;
        for (const auto& op : ops) {
            const auto* read = std::get_if<Read>(&op);
            if (!read || read->file != id || !read->destination || read->offset >= file.size ||
                read->size > remaining || count == Run::max_reads) break;
            remaining -= read->size;
            ++count;
        }
        // One resolution on open and another during verification.
        if (count < 3) return {};
        std::vector<StagedRead> staged(count);
        try {
            auto run = content::detail::open_directory_run(guest.source(), file.name, file.size);
            if (!run) {
                enabled = false;
                return {};
            }
            for (size_t i = 0; i < count; ++i) {
                guest.check_cancel();
                const auto& read = std::get<Read>(ops[i]);
                try { staged[i].data = run->read(read.offset, available(read, file)); }
                catch (const std::runtime_error&) { staged[i].failed = true; }
            }
            run->verify();
        } catch (const std::runtime_error&) {
            guest.check_cancel();
            // No staged byte is trustworthy after a path or identity failure.
            for (auto& item : staged) item.failed = true;
        }
        return staged;
    }

    // Attempt only. A later command can still roll back the guest write.
    uint32_t execute(cpu::GuestMemory& memory, const Read& read, StagedRead* staged) const {
        size_t source = 0;
        if (!trace_reads) return read_file(memory, read, source, staged);
        auto report = [&](int status) {
            const int saved = errno;
            std::fprintf(stderr, "APR_READ_ATTEMPT file=%u offset=%llu requested=%llu source=%zu status=%d\n",
                         read.file, static_cast<unsigned long long>(read.offset),
                         static_cast<unsigned long long>(read.size), source, status);
            errno = saved;
        };
        try {
            const auto code = read_file(memory, read, source, staged);
            report(static_cast<int>(code));
            return code;
        } catch (...) {
            report(-1);
            throw;
        }
    }

    uint32_t read_file(cpu::GuestMemory& memory, const Read& read, size_t& source, StagedRead* staged) const {
        if (read.file >= files.size()) return 2;
        if (!read.destination) return 14;
        const auto& file = files[read.file];
        const auto count = available(read, file);
        content::Bytes data;
        try {
            if (staged) {
                source = staged->data.size();
                if (staged->failed || source != count) return 5;
                data = std::move(staged->data);
            } else if (read.size <= normal_budget) {
                if (count) data = guest.source().read(file.name, read.offset, count);
                source = data.size();
                if (data.size() != count) return 5;
            } else {
                // Stream bounded source reads into one staging buffer. A late
                // I/O fault must leave even the first guest page unchanged.
                constexpr uint64_t chunk = 4u << 20;
                // Reject holes before allocating a multi-GiB buffer. The final
                // checked write still validates permissions over the full range.
                if (read.size > uint64_t(AprReadBudget::large)) {
                    uint8_t byte;
                    const auto end = read.destination + read.size;
                    for (auto at = read.destination; at < end; at = (at | 4095ULL) + 1) {
                        guest.check_cancel();
                        if (memory.read(at, {&byte, 1}) != cpu::CopyResult::ok) return 14;
                    }
                }
                data.reserve(read.size);
                while (data.size() < count) {
                    const auto n = std::min(chunk, count - data.size());
                    guest.check_cancel();
                    auto part = guest.source().read(file.name, read.offset + data.size(), n);
                    source += part.size();
                    if (part.size() != n) return 5;
                    data.insert(data.end(), part.begin(), part.end());
                }
            }
        } catch (const std::runtime_error&) {
            guest.check_cancel();
            return 5;
        }
        guest.check_cancel();
        data.resize(read.size, 0); // _readFile zero-fills only the EOF suffix.
        if (memory.write(read.destination, data) != cpu::CopyResult::ok) return 14;
        archive_probe(memory, file.name, read.offset, read.destination, std::span(data).first(count));
        return 0;
    }

    // A counter submission must not expose a partial synchronization point.
    // The immutable command and read budgets also bound the undo journal.
    struct Journal final : cpu::GuestMemory {
        cpu::GuestMemory& memory;
        struct Undo { uint64_t address; content::Bytes prior; };
        std::vector<Undo> undo;
        explicit Journal(cpu::GuestMemory& source) : memory(source) {}
        cpu::CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
            return memory.read(address, bytes);
        }
        cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
            content::Bytes prior(bytes.size());
            if (auto status = memory.read(address, prior); status != cpu::CopyResult::ok) return status;
            undo.push_back({address, std::move(prior)});
            const auto result = memory.write(address, bytes);
            if (result != cpu::CopyResult::ok) undo.pop_back();
            return result;
        }
        void rollback() {
            for (auto it = undo.rbegin(); it != undo.rend(); ++it)
                if (memory.write(it->address, it->prior) != cpu::CopyResult::ok)
                    throw std::runtime_error("apr_rollback_failed");
        }
    };

    uint32_t publish(cpu::GuestMemory& memory, ScopedEqueue* events, const std::vector<Operation>& ops,
                     uint64_t id_out, uint64_t result_out, bool transactional) {
        const auto id = issued + 1;
        if ((id_out && !store(memory, id_out, 0, id)) ||
            (result_out && !store(memory, result_out, 0, uint32_t{}))) return fail(14);
        uint32_t status = 0;
        bool batch = true;
        for (size_t i = 0; i < ops.size(); ++i) {
            const auto& op = ops[i];
            if (const auto* event = std::get_if<Event>(&op)) {
                // Like Apr.cpp, signal in order even after a read failure.
                (void)events->trigger_ampr(event->queue, event->ident, event->data);
            } else if (const auto* write = std::get_if<WriteAddress>(&op)) {
                // Guest threads are paused throughout synchronous submission.
                // Publish one aligned qword after all preceding guest copies.
                if (!store(memory, write->destination, 0, write->value))
                    throw std::runtime_error("apr_write_address_denied");
            } else {
                std::vector<StagedRead> staged;
                if (batch && ops.size() - i >= 3) staged = stage_run(std::span(ops).subspan(i), batch);
                const auto publish_read = [&](const Operation& command, StagedRead* source) {
                    try {
                        const auto code = execute(memory, std::get<Read>(command), source);
                        if (code && !status) status = 0x80020000u | code;
                    } catch (const std::bad_alloc&) {
                        if (transactional) throw; // Roll back the entire counter submission.
                        // A plain submission already published its ticket.
                        if (!status) status = 0x8002000c; // ENOMEM
                    }
                };
                if (staged.empty()) publish_read(op, nullptr);
                else {
                    for (size_t j = 0; j < staged.size(); ++j) publish_read(ops[i+j], &staged[j]);
                    i += staged.size() - 1;
                }
            }
        }
        if (status) {
            failures.emplace(id, status);
            if (failures.size() > 4096) failures.erase(failures.begin());
        }
        issued = id;
        return 0;
    }

    // _submitGuest / _submit. Serialized synchronous completion, so priority
    // needs no queue and Wait only looks up the first recorded command error.
    uint32_t submit(cpu::GuestMemory& memory, uint64_t object, uint64_t id_out, uint64_t result_out) try {
        if (!object) return fail(22);
        std::array<uint8_t, 24> descriptor{};
        if (object > UINT64_MAX - 23 || memory.read(object, descriptor) != cpu::CopyResult::ok)
            return fail(14);
        const content::detail::View view{descriptor};
        const auto bytes = view.get<uint32_t>(4);
        const auto base = view.get<uint64_t>(16);
        if (bytes > view.get<uint32_t>(12) || (bytes && (!base || base > UINT64_MAX - (bytes - 1))))
            return fail(14);
        if (bytes > (1u << 20)) throw std::runtime_error("apr_command_budget");
        content::Bytes commands(bytes);
        if (bytes && memory.read(base, commands) != cpu::CopyResult::ok) return fail(14);
        std::optional<AmprCounters> next;
        const auto ops = decode(commands, next);
        if (issued == UINT32_MAX) throw std::runtime_error("apr_id_limit");
        if (!next) return publish(memory, queues, ops, id_out, result_out, false);

        std::optional<ScopedEqueue> events;
        if (std::any_of(ops.begin(), ops.end(), [](const auto& op) { return std::holds_alternative<Event>(op); }))
            events.emplace(*queues);
        Journal journal(memory);
        uint32_t result;
        try {
            result = publish(journal, events ? &*events : nullptr, ops, id_out, result_out, true);
        } catch (...) {
            journal.rollback();
            throw;
        }
        if (result) {
            journal.rollback();
            return result;
        }
        if (events) *queues = std::move(*events);
        *counters = *next;
        return 0;
    } catch (const std::bad_alloc&) {
        return fail(12); // ENOMEM, after any counter journal has rolled back.
    }

public:
    template<class A> void checkpoint(A& ar) {
        // The tree, queue and metadata references are bound by the new session.
        ar(files, error, issued, failures);
        if (!ar.loading()) return;
        ids.clear();
        retained = 0;
        for (const auto& file : files) {
            content::detail::validate(file.name);
            const auto entry = guest.source().stat(file.name);
            if (!entry || entry->directory || entry->size != file.size || ids.size() >= 65536 ||
                file.name.size() > (16u << 20) - retained ||
                !ids.emplace(file.name, uint32_t(ids.size())).second)
                throw std::runtime_error("checkpoint_apr_file");
            retained += file.name.size();
        }
    }

    explicit ScopedApr(GuestFiles& session, ScopedEqueue* events = nullptr,
                       AmprCounters* bank = nullptr, bool large_mappings = false)
        : ScopedApr(session, events, bank, large_mappings ? AprReadBudget::large : AprReadBudget::ordinary) {}

    ScopedApr(GuestFiles& session, ScopedEqueue* events, AmprCounters* bank, AprReadBudget budget)
        : guest(session), queues(events), counters(bank), read_budget(uint64_t(budget)) {}

    // On EAX == -1 the dispatcher must copy this positive errno to guest
    // thread state. Successful calls leave errno unchanged.
    uint32_t last_error() const { return error; }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        guest.check_cancel();
        static_assert(std::endian::native == std::endian::little);
        const auto& [plain_submit, with_id, with_result, wait] = scoped_apr_submit_nids;
        if (nid == plain_submit) return submit(memory, r.rdi, 0, 0);
        if (nid == with_id) return r.rdx ? submit(memory, r.rdi, r.rdx, 0) : fail(22);
        if (nid == with_result)
            return r.rdx && r.rcx ? submit(memory, r.rdi, r.rcx, r.rdx) : fail(22);
        if (nid == wait) {
            const auto it = failures.find(uint32_t(r.rdi));
            return it == failures.end() ? 0 : it->second;
        }
        const auto& [plain, sized, prefixed, both, get_size, get_stat] = scoped_apr_nids;
        if (nid == get_size || nid == get_stat) {
            const auto id = uint32_t(r.rdi);
            if (id >= files.size()) return fail(45);
            if (!r.rsi) return fail(22);
            const auto& file = files[id];
            if (nid == get_size) return store(memory, r.rsi, 0, file.size) ? 0 : fail(14);
            const auto result = guest.metadata.copy_out(memory, r.rsi, file.name, file.size, false);
            return result ? fail(result & 0xffff) : 0;
        }

        const bool each = nid == "C+Khtbbx2g8";
        if (each) nid = both;
        const bool prefix = nid == prefixed || nid == both;
        if (!prefix && nid != plain && nid != sized) throw std::runtime_error("unsupported_apr_call");
        const auto paths = prefix ? r.rsi : r.rdi;
        const auto count = uint32_t(prefix ? r.rdx : r.rsi);
        const auto outputs = prefix ? r.rcx : r.rdx;
        const auto sizes = nid == both ? r.r8 : nid == sized ? r.rcx : 0;
        const auto failed = nid == both ? r.r9 : nid == plain ? r.rcx : r.r8;
        // The prefixed sized entry also implements the IDs-only wrapper.
        if (!r.rdi || !paths || !outputs || ((each || nid == sized) && !sizes)) return fail(22);
        if (!count) return 0;
        if (count > 65536) throw std::runtime_error("apr_batch_limit");
        size_t budget = 8u << 20;
        std::string base;
        uint32_t resolved = 0;
        if (prefix && !copy_path(memory, r.rdi, base, budget)) return fail(14);
        for (uint32_t i = 0; i < count; ++i) {
            std::array<uint8_t, 8> pointer{};
            const auto offset = 8ull * i;
            if (paths > UINT64_MAX - offset - 7 ||
                memory.read(paths + offset, pointer) != cpu::CopyResult::ok) return fail(14);
            const auto address = std::bit_cast<uint64_t>(pointer);
            uint32_t id = missing;
            if (address && base.size() < path_limit) {
                std::string name = base;
                if (!copy_path(memory, address, name, budget)) return fail(14);
                id = resolve(name);
            }
            const uint64_t size = id == missing ? 0 : files[id].size;
            if (!store(memory, outputs, i, id) || (sizes && !store(memory, sizes, i, size))) return fail(14);
            if (each) {
                if (failed && !store(memory, failed, i, id == missing ? 0x80020002u : 0u)) return fail(14);
                resolved += id != missing;
            } else if (id == missing) {
                if (failed && !store(memory, failed, 0, i)) return fail(14);
                return fail(2);
            }
        }
        return resolved;
    }
};
}
