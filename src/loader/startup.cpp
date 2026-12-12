#include "content/content.hpp"
#include "loader/module.hpp"

#include <iomanip>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>

namespace {
using namespace ps5::loader;
using std::cout;

void segment(Segment s) {
    cout << R"({"offset":)" << s.offset << R"(,"vaddr":)" << s.vaddr
         << R"(,"filesz":)" << s.filesz << R"(,"memsz":)" << s.memsz
         << R"(,"flags":)" << s.flags << "}";
}

void names(const std::vector<std::string>& list) {
    cout << "[";
    bool first = true;
    for (auto& name : list) {
        if (!first) cout << ",";
        first = false;
        cout << std::quoted(name);
    }
    cout << "]";
}

struct RelocationBlocker {
    std::string module;
    uint32_t type;
};

std::optional<RelocationBlocker> first_unsupported(const std::string& name, const Module& module) {
    for (auto [type, count] : module.relocation_counts)
        if (type != 8) return RelocationBlocker{name, type};
    return std::nullopt;
}

void report(const Module& m, const Stack& stack,
            const std::map<std::string, std::vector<std::string>>& graph,
            const std::vector<std::string>& unresolved,
            const std::optional<RelocationBlocker>& blocker) {
    const char* reason = "backend_unqualified";
    if (!unresolved.empty()) reason = "missing_dependency";
    else if (blocker) reason = "unsupported_relocation";
    cout << R"({"schema_version":1,"track":"startup","status":"blocked","reason":)"
         << std::quoted(reason) << R"(,"last_stage":"stack_initialized")"
         << R"(,"entry":)" << m.entry << R"(,"entry_size":)" << m.entry_size
         << R"(,"module_kind":)" << std::quoted(m.module_kind)
         << R"(,"elf_type":)" << m.elf_type << R"(,"elf_offset":)" << m.elf_offset
         << R"(,"wrapper_records":)" << m.wrapper_records
         << R"(,"program_headers":)" << m.program_headers
         << R"(,"stack_pointer":)" << stack.pointer << R"(,"stack_words":[)";
    for (size_t i = 0; i < stack.words.size(); ++i) cout << (i ? "," : "") << stack.words[i];
    cout << R"(],"segments":[)";
    for (size_t i = 0; i < m.segments.size(); ++i) {
        if (i) cout << ",";
        segment(m.segments[i]);
    }
    cout << R"(],"tls":)";
    if (m.tls) segment(*m.tls);
    else cout << "null";
    cout << R"(,"dependencies":)";
    names(m.dependencies);
    cout << R"(,"unresolved":)";
    names(unresolved);
    cout << R"(,"graph":{)";
    for (auto& [name, deps] : graph) {
        if (name != graph.begin()->first) cout << ",";
        cout << std::quoted(name) << ":";
        names(deps);
    }
    cout << R"(},"relocation_blocker":)";
    if (blocker)
        cout << R"({"module":)" << std::quoted(blocker->module) << R"(,"type":)" << blocker->type << "}";
    else cout << "null";
    cout << R"(,"relocation_counts":{)";
    for (auto [type, n] : m.relocation_counts) {
        if (type != m.relocation_counts.begin()->first) cout << ",";
        cout << '"' << type << R"(":)" << n;
    }
    // Only emit small relocation plans, keeping real-input reports bounded.
    cout << R"(},"relative":[)";
    if (m.relative.size() <= 64) {
        for (size_t i = 0; i < m.relative.size(); ++i) {
            if (i) cout << ",";
            cout << R"({"vaddr":)" << m.relative[i].vaddr
                 << R"(,"addend":)" << m.relative[i].addend << "}";
        }
    }
    cout << R"(],"relative_omitted":)" << (m.relative.size() > 64 ? "true" : "false") << "}\n";
}
}

int main(int argc, char** argv) {
    const char* stage = "none";
    auto fail = [&](const char* reason) {
        cout << R"({"schema_version":1,"track":"startup","status":"fail","reason":)"
             << std::quoted(reason) << R"(,"last_stage":)" << std::quoted(stage) << "}\n";
        return 1;
    };
    if (argc != 2) return fail("expected_source");
    try {
        auto source = ps5::content::open_source(argv[1]);
        stage = "source_opened";
        auto bytes = source("eboot.bin");
        if (!bytes) return fail("missing_entry");
        stage = "entry_read";
        auto main = inspect(*bytes);
        auto blocker = first_unsupported("eboot.bin", main);
        stage = "entry_inspected";
        std::map<std::string, std::vector<std::string>> graph{{"eboot.bin", main.dependencies}};
        auto pending = main.dependencies;
        std::set<std::string> seen{"eboot.bin"};
        std::vector<std::string> unresolved;
        for (size_t i = 0; i < pending.size(); ++i) {
            auto name = pending[i];
            if (!seen.insert(name).second) continue;
            if (seen.size() > 128) return fail("dependency_limit");
            if (auto child = source(name)) {
                auto module = inspect(*child, false);
                if (!blocker) blocker = first_unsupported(name, module);
                pending.insert(pending.end(), module.dependencies.begin(), module.dependencies.end());
                graph.emplace(name, std::move(module.dependencies));
            } else {
                unresolved.push_back(name);
            }
        }
        report(main, Stack{}, graph, unresolved, blocker);
        return 0;
    } catch (const std::filesystem::filesystem_error&) {
        return fail("source_io");
    } catch (const std::runtime_error& error) {
        return fail(error.what());
    }
}
