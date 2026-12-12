#include "runtime/preflight.hpp"

#include "ps5/content.hpp"
#include "ps5/loader.hpp"

#include <stdexcept>
#include <string_view>
#include <utility>

namespace ps5::runtime {
namespace {
using std::string_view;

// Buffer the entire document so a limit failure never publishes partial JSON.
struct Json {
    std::string data;

    Json& operator<<(string_view text) {
        if (text.size() > (16u << 20) - data.size()) throw std::length_error("report_limit");
        data.append(text);
        return *this;
    }

    Json& operator<<(uint64_t number) { return *this << std::to_string(number); }

    void quote(string_view text) {
        constexpr char hex[] = "0123456789abcdef";
        *this << "\"";
        while (!text.empty()) {
            unsigned char c = text.front();
            size_t n = 1;
            if (c < 32) {
                char escape[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
                *this << string_view(escape, sizeof escape);
            } else {
                if (c == '"' || c == '\\') *this << "\\";
                // ELF names can contain arbitrary bytes. Reject invalid UTF-8
                // instead of silently conflating distinct symbol identities.
                if (c >= 128) {
                    n = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
                    if (c < 0xc2 || c > 0xf4 || text.size() < n)
                        throw std::runtime_error("invalid_report_utf8");
                    unsigned char second = text[1];
                    if ((c == 0xe0 && second < 0xa0) || (c == 0xed && second >= 0xa0) ||
                        (c == 0xf0 && second < 0x90) || (c == 0xf4 && second >= 0x90))
                        throw std::runtime_error("invalid_report_utf8");
                    for (size_t i = 1; i < n; ++i)
                        if ((text[i] & 0xc0) != 0x80) throw std::runtime_error("invalid_report_utf8");
                }
                *this << text.substr(0, n);
            }
            text.remove_prefix(n);
        }
        *this << "\"";
    }

    void array(const auto& items, auto emit) {
        *this << "[";
        bool first = true;
        for (const auto& item : items) {
            if (!first) *this << ",";
            first = false;
            emit(item);
        }
        *this << "]";
    }

    void names(const std::vector<std::string>& items) {
        array(items, [&](auto& name) { quote(name); });
    }
};

void descriptor(Json& j, const content::Application& app) {
    j << R"({"entry":)"; j.quote(app.entry);
    j << R"(,"title_id":)"; j.quote(app.title_id);
    j << R"(,"title":)"; j.quote(app.title);
    j << R"(,"version":)"; j.quote(app.version);
    j << R"(,"test_nids":)"; j.names(app.test_nids);
    j << "}";
}

void segment(Json& j, const loader::Segment& s) {
    j << R"({"offset":)" << s.offset << R"(,"vaddr":)" << s.vaddr
      << R"(,"filesz":)" << s.filesz << R"(,"memsz":)" << s.memsz
      << R"(,"flags":)" << s.flags << R"(,"align":)" << s.align << "}";
}

void mapping(Json& j, const loader::Mapping& image) {
    const auto& m = image.module;
    j << R"({"name":)"; j.quote(image.name);
    j << R"(,"module_kind":)"; j.quote(m.module_kind);
    j << R"(,"soname":)"; j.quote(m.soname);
    j << R"(,"abi":)" << m.abi << R"(,"bias":)" << image.bias
      << R"(,"entry":)" << m.entry << R"(,"entry_size":)" << m.entry_size
      << R"(,"wrapper_records":)" << m.wrapper_records << R"(,"elf_offset":)" << m.elf_offset
      << R"(,"elf_type":)" << m.elf_type << R"(,"program_headers":)" << m.program_headers
      << R"(,"segments":)";
    j.array(m.segments, [&](auto& s) { segment(j, s); });
    j << R"(,"tls":)";
    if (m.tls) segment(j, *m.tls);
    else j << "null";
    j << R"(,"dependencies":)"; j.names(m.dependencies);
    j << R"(,"candidates":)";
    j.array(m.candidates, [&](const loader::Candidate& c) {
        j << R"({"dependency":)"; j.quote(c.dependency);
        j << R"(,"path":)"; j.quote(c.path);
        j << R"(,"reason":)"; j.quote(c.reason);
        j << R"(,"selected":)" << (c.reason.empty() ? "true" : "false");
        j << R"(,"soname":)"; j.quote(c.soname);
        j << R"(,"dependencies":)"; j.names(c.dependencies);
        j << R"(,"abi":)" << c.abi << R"(,"exports":)" << c.exports << "}";
    });
    j << R"(,"exports":)";
    j.array(image.exports, [&](auto& symbol) {
        j << R"({"name":)"; j.quote(symbol.first);
        j << R"(,"address":)" << symbol.second << "}";
    });
    j << R"(,"relocation_counts":{)";
    bool first = true;
    for (auto [type, count] : m.relocation_counts) {
        if (!first) j << ",";
        first = false;
        j.quote(std::to_string(type));
        j << ":" << count;
    }
    j << "}}";
}

void check(Json& j, const content::Tree& tree, const std::string& entry) {
    uint64_t remaining = 256u << 20;
    auto plan = loader::plan(entry, [&](string_view path) -> std::optional<content::Bytes> {
        auto item = tree.stat(path);
        if (!item) return std::nullopt;
        if (item->directory) throw std::runtime_error("not_regular_file");
        if (item->size > (64u << 20) || item->size > remaining)
            throw std::runtime_error("module_read_limit");
        remaining -= item->size;
        return tree.read(path, 0, item->size);
    });
    plan.blockers.emplace_back("backend_unqualified");
    j << R"(,"status":"blocked","last_stage":"static_check","reason":)";
    j.quote(plan.blockers.front());
    j << R"(,"blockers":)"; j.names(plan.blockers);
    j << R"(,"modules":)";
    j.array(plan.modules, [&](auto& image) { mapping(j, image); });
    j << R"(,"initialization":)"; j.names(plan.initialization);
    j << R"(,"bindings":)";
    j.array(plan.bindings, [&](const loader::Binding& b) {
        j << R"({"module":)"; j.quote(b.module);
        j << R"(,"symbol":)"; j.quote(b.symbol);
        j << R"(,"provider":)"; j.quote(b.provider);
        j << R"(,"reason":)"; j.quote(b.reason);
        j << R"(,"target":)" << b.target << R"(,"type":)" << b.type
          << R"(,"value":)" << b.value << R"(,"deferred":)" << (b.deferred ? "true" : "false") << "}";
    });
}
}

Report preflight(const std::filesystem::path& source, Request request) {
    string_view stage = "none";
    try {
        auto tree = content::open_tree(source);
        stage = "source_opened";
        auto app = content::describe(*tree);
        stage = "identified";
        Json j;
        j << R"({"schema_version":1,"executed":false,"descriptor":)";
        descriptor(j, app);
        if (request == Request::inspect)
            j << R"(,"track":"inspect","status":"pass","reason":"ok","last_stage":"identified")";
        else {
            j << R"(,"track":"check")";
            check(j, *tree, app.entry);
        }
        j << "}";
        return {std::move(j.data), true};
    } catch (const std::exception& e) {
        // Only stable error codes belong in reports, never host paths.
        string_view reason = e.what();
        if (reason.empty() || reason.size() > 128 ||
            reason.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789") != reason.npos)
            reason = "preflight_failed";
        Json j;
        j << R"({"schema_version":1,"executed":false,"status":"fail","track":)";
        j.quote(request == Request::inspect ? "inspect" : "check");
        j << R"(,"last_stage":)";
        j.quote(stage);
        j << R"(,"reason":)"; j.quote(reason);
        j << "}";
        return {std::move(j.data), false};
    }
}
}
