#pragma once

#include "services/heap.hpp"

#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace ps5::runtime::live_profile::allocation_inventory {
using services::Heap;
using services::AllocationTrace;
using namespace std::string_view_literals;

struct Report {
    // A retired callable keeps its slot reserved. A freed address may be
    // reused and is no longer a double free candidate once allocated again.
    std::map<uint64_t, uint64_t> live;
    std::set<uint64_t> freed;
    std::map<std::string_view, size_t> findings;
    uint64_t secondary{}, bytes{}, peak{}, allocations{}, releases{}, maps{}, unmaps{}, events{}, first{};
    uint64_t direct_request{}, direct_gap{};
    bool began{}, ended{}, truncated{};

    void issue(std::string_view label) {
        if (findings.empty()) first = events;
        ++findings[label];
    }

    bool operation(std::string_view op, uint64_t a, uint64_t b) {
        constexpr auto offset = Heap::secondary_base - Heap::base;
        if (op == "alloc") {
            const auto limit = a < Heap::capacity ? Heap::capacity : offset + secondary;
            if (!b || (a | b) % Heap::alignment || (a >= Heap::capacity && a < offset) ||
                a >= limit || b > limit - a) return false;
            const auto next = live.lower_bound(a);
            if ((next != live.end() && next->first < a + b) ||
                (next != live.begin() && std::prev(next)->first + std::prev(next)->second > a)) {
                issue("heap_overlap");
                return true;
            }
            live.emplace_hint(next, a, b);
            freed.erase(freed.lower_bound(a), freed.lower_bound(a + b));
            bytes += b;
            peak = std::max(peak, bytes);
            ++allocations;
        } else if (op == "free" || op == "invalid_free" || op == "retire") {
            auto block = live.find(a);
            if (op == "invalid_free" || block == live.end()) {
                issue(freed.contains(a) ? "double_free" : "invalid_free");
            } else if (op == "free") {
                bytes -= block->second;
                live.erase(block);
                freed.insert(a);
                ++releases;
            }
        } else if (op == "map") ++maps;
        else if (op == "unmap") ++unmaps;
        else {
            static constexpr std::string_view labels[]{
                "direct_exhausted", "reservation_overlap",
                "invalid_realloc", "exhausted", "fragmented", "alignment", "request_limit",
                "map_virtual_overlap", "map_physical_overlap", "map_slot_overlap", "map_budget",
                "map_allocation", "map_reservation", "map_arguments", "map_slot_read",
                "map_slot_write", "map_metadata", "map_address", "direct_ledger", "direct_reserve"
            };
            const auto it = std::ranges::find(labels, op);
            if (it == std::end(labels)) return false;
            if (op == "direct_exhausted" && !direct_request) {
                direct_request = a;
                direct_gap = b;
            }
            issue(*it);
        }
        return true;
    }

    bool record(std::string_view row) {
        // Exactly one session. Missing records invalidate lifetime inference.
        const auto token = [&]() {
            const auto field = row.substr(0, row.find(' '));
            row.remove_prefix(field.size() + (field.size() != row.size()));
            return field;
        };
        const auto number = [&](uint64_t& result) {
            const auto field = token();
            auto end = field.data() + field.size();
            auto parsed = std::from_chars(field.data(), end, result);
            return parsed.ec == std::errc{} && parsed.ptr == end;
        };
        uint64_t index{}, a{}, b{};
        if (ended || truncated || !number(index)) return false;
        const auto op = token();
        if (!number(a) || !number(b) || !row.empty()) return false;
        if (!began) {
            if (op != "begin" || index || a != 1 || (b != Heap::secondary_capacity &&
                b != Heap::expanded_capacity)) return false;
            secondary = b;
            began = true;
            return true;
        }
        if (index != events + 1) return false;
        if (op == "end" || op == "truncated") {
            ended = op == "end";
            truncated = !ended;
            return !a && !b;
        }
        return ++events <= AllocationTrace::limit && operation(op, a, b);
    }

    void print(std::string_view status) const {
        std::cout << R"({"executed":false,"mode":"allocation_trace","status":")" << status
                  << R"(","events":)" << events << R"(,"allocations":)" << allocations
                  << R"(,"frees":)" << releases << R"(,"peak_heap_bytes":)" << peak
                  << R"(,"retained_heap_bytes":)" << bytes << R"(,"maps":)" << maps
                  << R"(,"unmaps":)" << unmaps << R"(,"findings":{)";
        bool comma = false;
        for (const auto& [label, count] : findings) {
            if (comma) std::cout << ',';
            std::cout << '"' << label << "\":" << count;
            comma = true;
        }
        std::cout << '}';
        if (direct_request)
            std::cout << R"(,"first_direct_failure":{"requested_bytes":)" << direct_request
                      << R"(,"largest_eligible_bytes":)" << direct_gap << '}';
        if (first) std::cout << R"(,"first_finding_event":)" << first;
        std::cout << "}\n";
    }
};

inline int analyze(const char* path) {
    std::ifstream file;
    if (std::string_view(path) != "-") file.open(path);
    std::istream& in = file.is_open() ? file : std::cin;
    auto fail = [](std::string_view code) {
        std::cout << R"({"executed":false,"mode":"allocation_trace","status":")" << code << "\"}\n";
        return 1;
    };
    if (!file.is_open() && std::string_view(path) != "-") return fail("unreadable");
    Report session, legacy;
    std::array<char, 8192> line{};
    size_t total = 0;
    while (in.getline(line.data(), line.size())) {
        total += in.gcount();
        if (total > (64u << 20)) return fail("trace_limit");
        std::string_view row(line.data(), in.gcount() - !in.eof());
        if (row.ends_with('\r')) row.remove_suffix(1);
        constexpr auto prefix = "PS5_ALLOC "sv;
        if (row.starts_with(prefix)) {
            if (!session.record(row.substr(prefix.size()))) return fail("invalid_trace");
        } else if (row.starts_with("SCOPED_MAP_FAILURE reason=") ||
                   row.starts_with("SCOPED_DIRECT_FAILURE reason=")) {
            // Legacy diagnostics have no lifetime stream. Conflict detail
            // lines describe the same failed request and must not be counted.
            const auto reason = row.substr(row.find('=') + 1);
            const auto split = reason.find(" result=");
            const auto kind = row.starts_with("SCOPED_MAP_") ? "map_" : "direct_";
            ++legacy.events;
            if (split == reason.npos || !legacy.operation(kind + std::string(reason.substr(0, split)), 0, 0))
                return fail("invalid_trace");
        }
    }
    if (in.bad() || !in.eof()) return fail("read_error");
    if (!session.began && !legacy.events) return fail("no_trace");
    if (!session.began) legacy.print("failures_only");
    else if (!session.ended) {
        session.print(session.truncated ? "truncated" : "incomplete");
        return 1;
    } else session.print("complete");
    return std::cout ? 0 : 1;
}
}
