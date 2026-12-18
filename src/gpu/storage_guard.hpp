#pragma once

#include "gpu/commands.hpp"

#include <algorithm>
#include <optional>
#include <span>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace ps5::gpu {

// The producer proof covers this narrow Vulkan storage-buffer pattern.
// Recheck it on the actual module before treating the sidecar as evidence.
inline std::size_t guarded_storage_load_count(std::span<const Word> words, Word set, Word binding,
                                              Word element, Word member) {
    if (member != 0) return 0;
    enum : Word {
        name = 5, memory_model = 14, entry_point = 15, execution_mode = 16, capability = 17,
        type_int = 21, type_array = 28,
        type_runtime_array = 29, type_struct = 30, type_pointer = 32, constant = 43,
        variable = 59, load = 61, access_chain = 65, in_bounds_access_chain = 66, array_length = 68, decorate = 71,
        member_decorate = 72, decoration_group = 73, group_member_decorate = 75,
        logical_and = 167, unsigned_less_than = 176, label = 248, branch = 249,
        branch_conditional = 250, switch_ = 251
    };
    constexpr Word storage_buffer = 12;
    const auto is_access_chain = [&](Word op) {
        return op == access_chain || op == in_bounds_access_chain;
    };
    struct Instruction {
        Word op, block;
        std::span<const Word> operands;
    };
    if (words.size() < 5 || words[0] != 0x07230203) return 0;
    std::vector<Instruction> instructions;
    std::unordered_map<Word, std::size_t> definitions;
    std::unordered_map<Word, std::vector<Word>> predecessors;
    Word block = 0;
    for (std::size_t i = 5; i < words.size();) {
        const Word count = words[i] >> 16, op = words[i] & 0xffff;
        if (!count || count > words.size() - i) return 0;
        const auto a = words.subspan(i + 1, count - 1);
        if (op == switch_ || (op >= decoration_group && op <= group_member_decorate)) return 0;
        if (op == capability && (a.size() != 1 || a[0] == 4441 || a[0] == 4442 || a[0] == 5347))
            return 0;
        if (op == label) {
            if (a.size() != 1) return 0;
            block = a[0];
        } else if (op == branch) {
            if (a.size() != 1) return 0;
            predecessors[a[0]].push_back(0);
        } else if (op == branch_conditional) {
            if (a.size() != 3 && a.size() != 5) return 0;
            predecessors[a[1]].push_back(a[0]);
            predecessors[a[2]].push_back(0);
        }
        const bool type = op == type_int || op == type_array || op == type_runtime_array ||
                          op == type_struct || op == type_pointer;
        const bool value = op == constant || op == variable || is_access_chain(op) ||
                           op == array_length || op == logical_and || op == unsigned_less_than;
        if (type || value) {
            const auto result = type ? 0u : 1u;
            if (a.size() <= result || !a[result] || a[result] >= words[3] ||
                !definitions.emplace(a[result], instructions.size()).second) return 0;
        }
        instructions.push_back({op, block, a});
        i += count;
    }
    const auto lookup = [&](Word id, Word op, std::size_t count) -> std::span<const Word> {
        const auto it = definitions.find(id);
        if (it == definitions.end()) return {};
        const auto& instruction = instructions[it->second];
        if (instruction.op != op || instruction.operands.size() != count) return {};
        return instruction.operands;
    };
    const auto u32 = [&](Word id) {
        const auto a = lookup(id, type_int, 3);
        return !a.empty() && a[1] == 32 && !a[2];
    };
    const auto literal = [&](Word id) -> std::optional<Word> {
        const auto a = lookup(id, constant, 3);
        return !a.empty() && u32(a[0]) ? std::optional<Word>{a[2]} : std::nullopt;
    };
    const auto decoration = [&](Word id, Word kind, std::optional<Word> value = {}) {
        return std::ranges::count_if(instructions, [&](const auto& ins) {
            const auto a = ins.operands;
            return ins.op == decorate && a.size() == (value ? 3u : 2u) &&
                   a[0] == id && a[1] == kind && (!value || a[2] == *value);
        }) == 1;
    };
    const auto points_to = [&](Word id, Word pointee) {
        const auto a = lookup(id, type_pointer, 3);
        return !a.empty() && a[1] == storage_buffer && a[2] == pointee;
    };

    Word root = 0;
    for (const auto& ins : instructions) {
        if (ins.op != variable || ins.operands.size() != 3) continue;
        const Word candidate = ins.operands[1];
        if (!decoration(candidate, 34, set) || !decoration(candidate, 33, binding)) continue;
        if (root || ins.operands[2] != storage_buffer) return 0;
        root = candidate;
    }
    if (!root) return 0;
    const auto var = lookup(root, variable, 3);
    const auto ptr = lookup(var[0], type_pointer, 3);
    if (ptr.empty() || ptr[1] != storage_buffer) return 0;
    const auto array = lookup(ptr[2], type_array, 3);
    if (array.empty()) return 0;
    const auto descriptor_count = literal(array[2]);
    if (!descriptor_count || element >= *descriptor_count) return 0;
    const auto structure = lookup(array[1], type_struct, 2);
    if (structure.empty() || !decoration(array[1], 2) || !decoration(structure[1], 6, 4))
        return 0;
    const auto tail = lookup(structure[1], type_runtime_array, 2);
    if (tail.empty() || !u32(tail[1])) return 0;
    if (std::ranges::count_if(instructions, [&](const auto& ins) {
            const auto a = ins.operands;
            return ins.op == member_decorate && a.size() == 4 &&
                   a[0] == array[1] && a[1] == 0 && a[2] == 35 && a[3] == 0;
        }) != 1) return 0;

    struct Handle { Word index; };
    struct Access { Word block; };
    std::unordered_map<Word, Handle> handles;
    std::unordered_map<Word, Access> accesses;
    for (const auto& ins : instructions) {
        const auto a = ins.operands;
        if (!is_access_chain(ins.op) || a.size() < 3 || a[2] != root) continue;
        if (a.size() != 4 || !points_to(a[0], array[1])) return 0;
        const auto index = literal(a[3]);
        if (!index || *index >= *descriptor_count) return 0;
        handles.emplace(a[1], Handle{*index});
    }
    const auto has_guard = [&](Word predicate, Word index, Word handle) {
        std::vector<Word> todo{predicate};
        std::unordered_set<Word> seen;
        while (!todo.empty()) {
            const Word id = todo.back();
            todo.pop_back();
            if (!seen.insert(id).second) continue;
            const auto conjunction = lookup(id, logical_and, 4);
            if (!conjunction.empty()) {
                todo.push_back(conjunction[2]);
                todo.push_back(conjunction[3]);
            }
            const auto check = lookup(id, unsigned_less_than, 4);
            if (check.empty() || check[2] != index) continue;
            const auto length = lookup(check[3], array_length, 4);
            if (!length.empty() && u32(length[0]) && length[2] == handle && !length[3])
                return true;
        }
        return false;
    };
    for (const auto& ins : instructions) {
        const auto a = ins.operands;
        if (!is_access_chain(ins.op) || a.size() < 3) continue;
        const auto handle = handles.find(a[2]);
        if (handle == handles.end() || handle->second.index != element) continue;
        const auto& incoming = predecessors[ins.block];
        if (a.size() != 5 || literal(a[3]) != 0 || !points_to(a[0], tail[1]) ||
            incoming.size() != 1 || !incoming.front() || !has_guard(incoming.front(), a[4], a[2]))
            return 0;
        accesses.emplace(a[1], Access{ins.block});
    }
    std::size_t loads = 0;
    for (const auto& ins : instructions) {
        // Names, annotations, and entry-point interface lists do not execute.
        // The scalar constant payload is literal and can equal a pointer ID.
        if (ins.op == name || ins.op == memory_model || ins.op == entry_point ||
            ins.op == execution_mode || ins.op == capability || ins.op == decorate ||
            ins.op == member_decorate || ins.op == constant) continue;
        const auto a = ins.operands;
        for (std::size_t j = 0; j < a.size(); ++j) {
            if (a[j] == root) {
                if (!((ins.op == variable && j == 1) ||
                      (is_access_chain(ins.op) && j == 2 && a.size() == 4))) return 0;
            }
            const auto handle = handles.find(a[j]);
            if (handle != handles.end() && handle->second.index == element) {
                if (!((is_access_chain(ins.op) && (j == 1 || (j == 2 && a.size() == 5))) ||
                      (ins.op == array_length && j == 2 && a.size() == 4 && !a[3]))) return 0;
            }
            const auto access = accesses.find(a[j]);
            if (access == accesses.end()) continue;
            if (is_access_chain(ins.op) && j == 1) continue;
            if (ins.op != load || j != 2 || ins.block != access->second.block ||
                a.size() < 3 || a[0] != tail[1]) return 0;
            ++loads;
        }
    }
    return loads;
}
}
