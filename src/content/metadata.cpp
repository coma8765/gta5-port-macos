#include "internal.hpp"

#include <algorithm>
#include <charconv>
#include <map>

namespace ps5::content {
namespace {
[[noreturn]] void invalid() { throw std::runtime_error("invalid_metadata"); }

struct Value {
    char kind = 0;
    std::string text;
    std::string_view number; // Borrow from the bounded input for exact integer parsing.
    std::map<std::string, Value, std::less<>> object;
    std::vector<Value> array;

    const Value* get(std::string_view key) const {
        if (kind != '{') invalid();
        auto it = object.find(key);
        return it == object.end() ? nullptr : &it->second;
    }
    const std::string& string() const {
        if (kind != '"' || text.empty() || text.find('\0') != text.npos) invalid();
        return text;
    }
    std::string field(std::string_view key, std::string fallback = {}) const {
        auto child = get(key);
        return child ? child->string() : fallback;
    }
};

// Bounded param.json reader. Reject duplicate keys after decoding escapes,
// including when one spelling of an entry path is hidden behind a Unicode escape.
class Parser {
    std::string_view in;
    size_t nodes = 0;

    char pop() {
        if (in.empty()) invalid();
        char c = in.front();
        in.remove_prefix(1);
        return c;
    }
    bool take(std::string_view s) {
        if (!in.starts_with(s)) return false;
        in.remove_prefix(s.size());
        return true;
    }
    void space() {
        while (!in.empty() && std::string_view(" \r\n\t").find(in.front()) != in.npos) pop();
    }
    void digits() {
        size_t n = in.find_first_not_of("0123456789");
        if (!n) invalid();
        in.remove_prefix(std::min(n, in.size()));
    }
    unsigned hex() {
        auto s = in.substr(0, 4);
        unsigned n;
        if (s.size() != 4 || std::from_chars(s.data(), s.data()+4, n, 16).ptr != s.data()+4)
            invalid();
        in.remove_prefix(4);
        return n;
    }
    std::string string() {
        if (pop() != '"') invalid();
        std::string out;
        while (!take("\"")) {
            unsigned char c = pop();
            if (c < 32) invalid();
            if (c == '\\') {
                if (take("u")) {
                    auto code = hex();
                    if (code >= 0xd800 && code <= 0xdfff) {
                        if (code > 0xdbff || !take("\\u")) invalid();
                        auto low = hex();
                        if (low < 0xdc00 || low > 0xdfff) invalid();
                        code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
                    }
                    detail::utf8(out, code);
                } else {
                    auto i = std::string_view("\"\\/bfnrt").find(pop());
                    if (i == in.npos) invalid();
                    out += "\"\\/\b\f\n\r\t"[i];
                }
            } else if (c < 128) {
                out += char(c);
            } else {
                if (c < 0xc2 || c > 0xf4) invalid();
                int count = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
                unsigned code = c & (63 >> count);
                for (int i = 0; i < count; ++i) {
                    unsigned char next = pop();
                    if ((next & 0xc0) != 0x80) invalid();
                    code = (code << 6) | (next & 63);
                }
                if ((count == 2 && code < 0x800) || (count == 3 && code < 0x10000) ||
                    (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff) invalid();
                detail::utf8(out, code);
            }
        }
        return out;
    }
    Value value(unsigned depth) {
        space();
        if (depth > 32 || ++nodes > 16384 || in.empty()) invalid();
        Value result;
        result.kind = in.front();
        if (take("{")) {
            space();
            if (take("}")) return result;
            do {
                space();
                auto key = string();
                space();
                if (!take(":") || !result.object.emplace(key, value(depth+1)).second) invalid();
                space();
            } while (take(","));
            if (!take("}")) invalid();
        } else if (take("[")) {
            space();
            if (take("]")) return result;
            do {
                result.array.push_back(value(depth+1));
                space();
            } while (take(","));
            if (!take("]")) invalid();
        } else if (result.kind == '"') {
            result.text = string();
        } else if (!take("true") && !take("false") && !take("null")) {
            const auto start = in;
            take("-");
            if (!take("0")) digits();
            if (take(".")) digits();
            if (take("e") || take("E")) {
                if (!take("+")) take("-");
                digits();
            }
            result.number = start.substr(0, start.size() - in.size());
        }
        return result;
    }
public:
    explicit Parser(std::string_view bytes) : in(bytes) {}
    Value parse() {
        take("\xef\xbb\xbf");
        auto result = value(0);
        space();
        if (!in.empty()) invalid();
        return result;
    }
};
}

// The little-endian outer headers locate a big-endian CNT. Only inspect
// its table and a unique, unflagged param.json record.
PackageVersions detail::package_versions(const Volume& volume, std::string_view magic) {
    const auto header = volume.read(0, 0x60);
    View outer{header};
    if (outer.text(0, 4) != magic) invalid();
    uint64_t base, available;
    if (magic == "\x7f" "FIH") {
        base = outer.get<uint64_t>(0x58);
        if (outer.get<uint64_t>(0x10) != 0x10000 || base <= 0x10000 || base > volume.length ||
            base - 0x10000 != outer.get<uint64_t>(0x18)) invalid();
        available = volume.length - base;
    } else if (magic == "\x7f" "LIH") {
        base = outer.get<uint64_t>(0x30);
        available = outer.get<uint64_t>(0x38);
        const auto next = outer.get<uint64_t>(0x40);
        if (outer.get<uint64_t>(0x18) != volume.length || base < header.size() ||
            base > next || next > volume.length || next - base != available ||
            volume.length - next != outer.get<uint64_t>(0x48)) invalid();
    } else invalid();

    if (available < 0x30) invalid();
    const auto container = volume.read(base, 0x30);
    View cnt{container};
    if (cnt.text(0, 4) != "\x7f" "CNT") invalid();
    const auto count = __builtin_bswap32(cnt.get<uint32_t>(0x10));
    const auto table = __builtin_bswap32(cnt.get<uint32_t>(0x18));
    const auto body = __builtin_bswap64(cnt.get<uint64_t>(0x20));
    const auto size = __builtin_bswap64(cnt.get<uint64_t>(0x28));
    if (!count || count > 4096 || body < 0x5a0 || body > available ||
        size > available - body || table < body || table - body > size ||
        count * 32 > size - (table - body)) invalid();

    const auto entries = volume.read(base + table, count * 32);
    uint64_t offset = 0, length = 0;
    for (size_t i = 0; i < entries.size(); i += 32) {
        const auto row = View{entries}.slice(i, 32);
        if (__builtin_bswap32(row.get<uint32_t>(0)) != 0x2000) continue;
        if (length || row.get<uint64_t>(8)) invalid();
        offset = __builtin_bswap32(row.get<uint32_t>(16));
        length = __builtin_bswap32(row.get<uint32_t>(20));
        if (offset < table + entries.size() || offset > body + size ||
            !length || length > (1u << 20) || length > body + size - offset) invalid();
    }
    if (!length) invalid();
    // A second record must not alias a public field to a different entry.
    for (size_t i = 0; i < entries.size(); i += 32) {
        const auto row = View{entries}.slice(i, 32);
        if (__builtin_bswap32(row.get<uint32_t>(0)) == 0x2000) continue;
        const uint64_t other = __builtin_bswap32(row.get<uint32_t>(16));
        const auto bytes = __builtin_bswap32(row.get<uint32_t>(20));
        if (bytes && other < offset + length && offset < other + bytes) invalid();
    }
    auto raw = volume.read(base + offset, length);
    while (!raw.empty() && !raw.back()) raw.pop_back();
    if (raw.empty()) invalid();
    const auto data = Parser(View{raw}.text(0, raw.size())).parse();
    auto version = data.field("contentVersion");
    if (version.size() != 10 || version[2] != '.' || version[6] != '.' ||
        version.find_first_not_of("0123456789.") != version.npos ||
        std::count(version.begin(), version.end(), '.') != 2) invalid();
    auto hex_version = [&](std::string_view name) {
        auto value = data.field(name);
        if (value.size() != 18 || !value.starts_with("0x") ||
            value.find_first_not_of("0123456789ABCDEFabcdef", 2) != value.npos) invalid();
        return value;
    };
    return {version, hex_version("sdkVersion"), hex_version("requiredSystemSoftwareVersion")};
}

// Scenario metadata identifies scenarios only. It cannot establish which
// chunks are present or supply chunk IDs missing from a package table.
void validate_playgo_scenario(std::span<const uint8_t> bytes, uint16_t expected_count) try {
    if (bytes.empty() || bytes.size() > (1u << 20)) invalid();
    const auto root = Parser({reinterpret_cast<const char*>(bytes.data()), bytes.size()}).parse();
    auto integer = [](const Value& object, std::string_view key) {
        const auto* field = object.get(key);
        if (!field || field->number.empty()) invalid();
        const auto number = field->number;
        const auto end = number.data() + number.size();
        uint16_t value{};
        const auto parsed = std::from_chars(number.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) invalid();
        return value;
    };
    const auto count = integer(root, "scenarioCount");
    if (!count || (expected_count && count != expected_count) ||
        integer(root, "scenarioDefaultId") >= count) invalid();
    const auto* scenarios = root.get("scenarios");
    if (!scenarios || scenarios->kind != '[' || scenarios->array.size() != count) invalid();
    std::vector<bool> seen(count);
    for (const auto& scenario : scenarios->array) {
        const auto id = integer(scenario, "id");
        if (id >= count || seen[id]) invalid();
        seen[id] = true;
    }
} catch (const std::runtime_error&) {
    throw std::runtime_error("invalid_playgo_metadata");
}

static Bytes metadata_bytes(const Tree& tree) {
    constexpr std::string_view path = "sce_sys/param.json";
    const auto info = tree.stat(path);
    if (!info) return {};
    if (info->directory || !info->size || info->size > (1 << 20)) invalid();
    return tree.read(path, 0, info->size);
}

// A patch can contain just a few assets, without an entry or metadata.
std::string detail::directory_title(const Tree& tree) {
    const auto raw = metadata_bytes(tree);
    if (raw.empty()) return {};
    return Parser(View{raw}.text(0, raw.size())).parse().field("titleId");
}

Application describe(const Tree& tree) {
    const auto raw = metadata_bytes(tree);
    if (raw.empty()) throw std::runtime_error("missing_metadata");
    auto data = Parser(detail::View{raw}.text(0, raw.size())).parse();
    Application app;
    app.entry = data.field("entry", "eboot.bin");
    app.title_id = data.field("titleId");
    app.version = data.field("contentVersion");
    // AnyPS5 7251c7a8 AppMetadata/ParamJsonParser.cpp:374-387. Absent
    // parameters are zero. Both signed and unsigned 32-bit spellings are valid.
    for (size_t i = 0; i < app.user_defined_params.size(); ++i) {
        const auto* field = data.get("userDefinedParam" + std::to_string(i + 1));
        if (!field) continue;
        const auto number = field->number;
        if (number.empty()) invalid();
        int64_t value{};
        const auto end = number.data() + number.size();
        const auto parsed = std::from_chars(number.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end || value < INT32_MIN || value > UINT32_MAX)
            invalid();
        app.user_defined_params[i] = static_cast<uint32_t>(value);
    }
    if (auto localized = data.get("localizedParameters")) {
        auto language = localized->field("defaultLanguage");
        auto selected = localized->get(language);
        if (language.empty() || !selected || !selected->get("titleName")) invalid();
        app.title = selected->field("titleName");
    }
    if (auto nids = data.get("test_nids")) {
        if (nids->kind != '[') invalid();
        for (const auto& nid : nids->array) app.test_nids.push_back(nid.string());
    }
    detail::validate(app.entry);
    auto entry = tree.stat(app.entry);
    if (!entry) throw std::runtime_error("missing_entry");
    if (entry->directory || !entry->size) throw std::runtime_error("invalid_entry");
    return app;
}
}
