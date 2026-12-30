#include "ps5/loader.hpp"
#include "../../experiments/live/offline_dependencies.hpp"
#include "loader/native_imports.hpp"
#include "loader/initializers.hpp"
#include "loader/internal.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ps5::loader;
using Bytes = std::vector<uint8_t>;
using Files = std::map<std::string, Bytes>;
using Names = std::vector<std::string>;
namespace fs = std::filesystem;

static Bytes load(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("fixture missing");
    return Bytes(std::istreambuf_iterator<char>(file), {});
}

static void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("loader plan check at line " + std::to_string(line));
}

static Reader reader(const Files& files) {
    return [&files](std::string_view name) -> std::optional<Bytes> {
        if (auto i = files.find(std::string(name)); i != files.end()) return i->second;
        return std::nullopt;
    };
}

static Plan build(const Files& files, const LinkOptions& options) {
    return plan_typed("eboot.bin", reader(files), options);
}

static Plan build(const Files& files) {
    LinkOptions options;
    options.providers.push_back({{{}, 0, {}, SymbolKind::function, "service"},
                                 ProviderSource::runtime, 0x12340000});
    return build(files, options);
}

static void blocked(const Files& files, std::string_view reason) {
    auto p = build(files);
    check(!p.blockers.empty());
    if (p.blockers.front().find(reason) == std::string::npos) throw std::runtime_error(p.blockers.front());
}

// Apply a complete plan to sparse, initially unmapped test memory.
static std::map<uint64_t, uint8_t> apply_plan(const Files& files, const Plan& p) {
    for (const auto& reason : p.blockers) std::cerr << reason << '\n';
    check(p.blockers.empty());
    std::map<uint64_t, uint8_t> memory;
    for (const auto& image : p.modules) {
        const auto& source = files.at(image.name);
        for (auto s : image.module.segments) {
            check(s.filesz <= s.memsz);
            for (size_t i = 0; i < s.memsz; ++i)
                check(memory.emplace(image.bias + s.vaddr + i,
                                     i < s.filesz ? source.at(s.offset+i) : 0).second);
        }
    }
    for (const auto& b : p.bindings) {
        if (b.deferred) continue;
        check(b.reason.empty());
        for (size_t i = 0; i < 8; ++i) memory.at(b.target+i) = b.value >> (8*i);
    }
    return memory;
}

static void check_calls(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"eboot.bin")}, {"libfixture.so", load(root/"libfixture.so")}};
    auto p = build(files);
    check(p.blockers.empty() && p.modules.at(0).module.bind_now);
    check(p.bindings.size() == 1 && p.bindings[0].type == 7 && p.bindings[0].symbol == "work");
    check(p.bindings[0].value == p.modules.at(1).exports.at("work"));
    check(p.modules[1].callable("work") == p.bindings[0].value);
    check(p.modules[1].callable("fixture_error") == p.modules[1].exports.at("fixture_error"));
    files["libfixture.so"] = load(root/"object.so");
    blocked(files, "incompatible_callable:7:work");
    auto rejected = build(files);
    const auto& provider = rejected.modules.at(1);
    check(provider.exports.contains("fixture_error") && !provider.callable("fixture_error"));
    const auto& failure = rejected.bindings.at(0);
    check(!provider.callable("work") && !failure.deferred);
    check(failure.provider.empty() && failure.value == 0);
    files["libfixture.so"] = load(root/"text-object.so");
    blocked(files, "incompatible_callable:7:work");
    files["libfixture.so"] = load(root/"data-function.so");
    blocked(files, "unsupported_export:libfixture.so");
}

static void check_weak(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"weak")}, {"libfixture.so", load(root/"libfixture.so")}};
    for (bool present : {false, true}) {
        if (present) files["libfixture.so"] = load(root/"object.so");
        auto p = build(files);
        apply_plan(files, p);
        auto value = present ? p.modules.at(1).exports.at("optional") : 0;
        check(p.bindings.size() == 2);
        check(p.bindings[0].type == 6 && p.bindings[0].value == value);
        check(p.bindings[1].type == 1 && p.bindings[1].value == value + 3);
        for (const auto& b : p.bindings) {
            check(b.symbol == "optional" && !b.deferred && b.reason.empty());
            check(b.provider == (present ? "libfixture.so" : "undefined_weak"));
        }
    }
    files["eboot.bin"] = load(root/"strong");
    files["libfixture.so"] = load(root/"libfixture.so");
    blocked(files, "unresolved_symbol:6:optional");
}

static Plan typed(const Files& files, const SymbolIdentity& required, std::vector<Provider> providers) {
    LinkOptions options;
    options.imports[{"eboot.bin", 1}] = required;
    options.providers = std::move(providers);
    return build(files, options);
}

static void check_word(const std::map<uint64_t, uint8_t>& memory, uint64_t target, uint64_t expected) {
    for (unsigned i = 0; i < 8; ++i)
        check(memory.at(target+i) == uint8_t(expected >> (8*i)));
}

static void rejected(const Binding& b, std::string_view reason) {
    check(b.decision == BindingDecision::rejected && !b.deferred);
    check(!b.selected && b.provider.empty() && b.value == 0);
    check(b.reason == reason);
}

static void check_tls_module() {
    // Model an already mapped native graph. Non-TLS dependencies keep their indices.
    Plan graph;
    for (auto name : {"entry", "no_tls", "child"}) {
        Mapping image;
        image.name = name;
        image.bias = (graph.modules.size() + 1) * 0x10000;
        auto& m = image.module;
        m.elf_type = graph.modules.empty() ? 0xfe10 : 0xfe18;
        m.abi = 0x209;
        m.segments.push_back({0, 0, 0, 64, 6});
        if (image.name != "no_tls") {
            m.tls = Segment{0, 32, 0, 16, 4, 8};
            m.relocations.push_back({8, 0, 16, 0, false});
        }
        graph.modules.push_back(std::move(image));
    }
    auto linked = graph;
    link(linked, {}, {}, {});
    check(linked.blockers.empty() && linked.bindings.size() == 2);
    for (size_t n : {0, 1}) {
        const auto& b = linked.bindings[n];
        const auto& image = graph.modules[2*n];
        check(b.decision == BindingDecision::tls_module && b.value == 2*n + 1);
        check(!b.selected && !b.deferred && b.provider == image.name && b.target == image.bias + 8);
    }
    auto reject = [&](auto change, std::string_view reason = "unsupported_relocation") {
        auto plan = graph;
        change(plan.modules.back().module);
        link(plan, {}, {}, {});
        check(!plan.blockers.empty());
        rejected(plan.bindings.back(), reason);
    };
    reject([](Module& m) { m.tls.reset(); });
    reject([](Module& m) { m.tls->memsz = 0; });
    reject([](Module& m) { m.abi = 0; });
    reject([](Module& m) { m.elf_type = 3; });
    reject([](Module& m) { m.relocations[0].symbol = 1; });
    reject([](Module& m) { m.relocations[0].plt = true; });
    reject([](Module& m) { m.relocations[0].addend = -1; });
    reject([](Module& m) { m.relocations[0].type = 17; });
    reject([](Module& m) { m.relocations[0].vaddr = 57; }, "invalid_relocation_target");
    reject([](Module& m) { m.segments[0].flags = 4; }, "invalid_relocation_target");
    reject([](Module& m) { m.relocations.push_back({15, 0, 16, 0, false}); },
           "overlapping_relocations");
    reject([](Module& m) { m.compact_relative = true; m.relative.push_back({1, 0}); },
           "overlapping_relocations");
    LinkOptions invalid;
    invalid.scoped_native = true;
    link(graph, invalid, {}, {});
    rejected(graph.bindings.back(), "invalid_import_metadata");
}

static void check_legacy(const Files& files, const fs::path& root) {
    const std::map<std::string, uint64_t> services{{"service", 0x12340000}, {"work", 0x43210000},
                                                   {"other", 0x43210000}};
    auto p = plan("eboot.bin", reader(files), services);
    check(p.blockers.size() == 1);
    const auto& child = p.modules.at(2);
    check(child.name == "fakelib/child.so");
    int service = 0, calls = 0, addresses = 0;
    for (const auto& b : p.bindings) {
        if (b.symbol == "service") {
            ++service;
            check(b.module == child.name && b.type == 1 && b.addend == 3);
            rejected(b, "legacy_provider_untyped");
        } else if (b.symbol == "work") {
            calls += b.type == 7;
            addresses += b.type == 1;
            check(b.selected && b.selected->source == ProviderSource::guest);
            check(b.provider == child.name && b.value == child.exports.at("work"));
            check(b.decision == BindingDecision::bound && !b.deferred);
        }
    }
    check(service == 1 && calls == 1 && addresses == 1);

    Files imports{{"eboot.bin", load(root/"now")}};
    auto empty = plan("eboot.bin", reader(imports), {});
    check(empty.blockers.size() == 1 && empty.bindings.size() == 1);
    rejected(empty.bindings.front(), "unresolved_symbol");

    auto legacy_address = [&](const char* fixture, const char* symbol, unsigned type) {
        Files input{{"eboot.bin", load(root/fixture)}};
        auto failure = plan("eboot.bin", reader(input), services);
        check(failure.blockers.size() == 1 && failure.bindings.size() == 1);
        const auto& b = failure.bindings.front();
        check(b.symbol == symbol && b.type == type && b.required.kind == SymbolKind::unknown);
        rejected(b, "legacy_provider_untyped");
    };
    legacy_address("indirect", "work", 6);
    legacy_address("pointer", "other", 1);

    for (bool mixed : {false, true}) {
        if (mixed) imports["eboot.bin"] = load(root/"mixed");
        auto failure = plan("eboot.bin", reader(imports), services);
        check(failure.bindings.size() == (mixed ? 2u : 1u));
        check(failure.blockers.size() == failure.bindings.size());
        int jumps = 0;
        for (const auto& b : failure.bindings) {
            check(b.symbol == "work" && (b.type == 7 || b.type == 1));
            jumps += b.type == 7;
            rejected(b, "legacy_provider_untyped");
        }
        check(jumps == 1);
    }
}

static void check_defined(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"defined")}};
    auto normal = build(files, {});
    auto memory = apply_plan(files, normal);
    check(normal.bindings.size() == 1);
    const auto& b = normal.bindings.front();
    check(b.symbol == "_start" && b.type == 1 && b.target == 0x803330);
    check(b.selected && b.selected->source == ProviderSource::guest && b.provider == "eboot.bin");
    check_word(memory, b.target, 0x801288);

    const SymbolIdentity override_id{"audio", 0, "1", SymbolKind::function, "_start"};
    auto invalid = typed(files, override_id, {{override_id, ProviderSource::runtime, 0x12340000}});
    check(!invalid.blockers.empty() && invalid.bindings.size() == 1);
    rejected(invalid.bindings.front(), "invalid_import_metadata");

    LinkOptions options;
    options.providers.push_back({{{}, 0, {}, SymbolKind::function, "_start"},
                                 ProviderSource::runtime, 0x12340000});
    for (auto name : {"hidden", "internal"}) {
        files["eboot.bin"] = load(root/name);
        auto local = build(files, options);
        check(!local.modules.at(0).exports.contains("_start"));
        check(local.blockers.size() == 1 && local.bindings.size() == 1);
        check(local.bindings.front().symbol == "_start" && local.bindings.front().type == 1);
        rejected(local.bindings.front(), "unsupported_local_definition");
    }

    files["eboot.bin"] = load(root/"hidden-guest");
    files["entry.so"] = load(root/"entry.so");
    auto guest = build(files, {});
    check(guest.modules.size() == 2 && guest.modules[0].module.dependencies == Names{"entry.so"});
    check(!guest.modules[0].exports.contains("_start"));
    check(guest.modules[1].name == "entry.so" && guest.modules[1].callable("_start"));
    check(guest.bindings.size() == 1);
    const auto& relocation = guest.bindings.front();
    check(relocation.module == "eboot.bin" && relocation.symbol == "_start" && relocation.type == 1);
    check(guest.blockers == Names{"eboot.bin:unsupported_local_definition:1:_start"});
    rejected(relocation, "unsupported_local_definition");
}

static void check_protected(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"protected-entry")},
                {"protected.so", load(root/"protected.so")},
                {"external.so", load(root/"external.so")}};
    auto p = build(files, {});
    auto memory = apply_plan(files, p);
    check(p.modules.size() == 3 && p.bindings.size() == 2);
    const auto& entry = p.modules[0];
    const auto& library = p.modules[1];
    check(entry.name == "eboot.bin" && library.name == "protected.so");
    check(entry.exports.at("_start") != library.exports.at("_start"));
    for (const auto& b : p.bindings) {
        check(b.module == library.name || b.module == "external.so");
        const auto& expected = b.module == library.name ? library : entry;
        check(b.symbol == "_start" && b.type == 1 && b.decision == BindingDecision::bound);
        check(b.selected && b.selected->source == ProviderSource::guest && b.provider == expected.name);
        check_word(memory, b.target, expected.exports.at("_start"));
    }
    check(p.bindings[0].module != p.bindings[1].module);
}

static void check_got(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"indirect")}};
    const Provider data{{{}, 0, {}, SymbolKind::data, "work"}, ProviderSource::runtime, 0x12340000};
    const Provider function{{{}, 0, {}, SymbolKind::function, "work"}, ProviderSource::runtime, 0x43210000};
    auto failure = build(files, LinkOptions{{data}, {}});
    check(failure.blockers.size() == 1 && failure.bindings.size() == 1);
    check(failure.bindings.front().symbol == "work" && failure.bindings.front().type == 6);
    rejected(failure.bindings.front(), "incompatible_callable");

    auto bound = [&](const Plan& p, const Provider& expected) {
        auto memory = apply_plan(files, p);
        check(p.bindings.size() == 1);
        const auto& b = p.bindings.front();
        check(b.symbol == "work" && b.type == 6 && b.target == 0x802340);
        check(b.decision == BindingDecision::bound && b.selected && b.selected->source == ProviderSource::runtime);
        check(b.selected->identity.kind == expected.identity.kind && b.selected->address == expected.address);
        check_word(memory, b.target, expected.address);
    };
    bound(build(files, LinkOptions{{function}, {}}), function);

    // The NOTYPE GLOB_DAT load alone gives no evidence of the required kind.
    files["eboot.bin"] = load(root/"got-data");
    bound(typed(files, data.identity, {data}), data);
    for (const auto& offers : {std::vector{function, data}, std::vector{data, function}}) {
        bound(typed(files, function.identity, offers), function);
        bound(typed(files, data.identity, offers), data);

        auto invalid = offers;
        for (auto& offer : invalid)
            if (offer.identity.kind == SymbolKind::data) offer.address = 1ull << 47;
        bound(build(files, LinkOptions{invalid, {}}), function);

        auto ambiguous = build(files, LinkOptions{offers, {}});
        check(ambiguous.blockers.size() == 1 && ambiguous.bindings.size() == 1);
        const auto& b = ambiguous.bindings.front();
        check(b.symbol == "work" && b.type == 6 && b.required.kind == SymbolKind::unknown);
        rejected(b, "ambiguous_provider");
    }
}

static void check_pointer(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"pointer")}};
    const SymbolIdentity required{{}, 0, {}, SymbolKind::unknown, "other"};
    const Provider unknown{required, ProviderSource::runtime, 0x12340000};
    auto failure = typed(files, required, {unknown});
    check(failure.blockers.size() == 1 && failure.bindings.size() == 1);
    rejected(failure.bindings.front(), "unknown_provider_kind");

    const Provider data{{{}, 0, {}, SymbolKind::data, "other"}, ProviderSource::runtime, 0x43210000};
    for (const auto& offers : {std::vector{unknown, data}, std::vector{data, unknown}}) {
        auto p = typed(files, required, offers);
        auto memory = apply_plan(files, p);
        check(p.bindings.size() == 1);
        const auto& b = p.bindings.front();
        check(b.symbol == "other" && b.type == 1 && b.target == 0x803378);
        check(b.required.kind == SymbolKind::unknown && b.decision == BindingDecision::bound);
        check(b.selected && b.selected->identity.kind == SymbolKind::data && b.selected->address == data.address);
        check_word(memory, b.target, data.address);
    }
}

static void check_scoped_link(const fs::path& root) {
    // Reuse the generated provider but add a nested system call. Its raw
    // spelling is also a main-image import from a different source.
    Plan graph;
    graph.modules.resize(2);
    auto& main = graph.modules.front();
    auto& child = graph.modules.back();
    main.name = "eboot.bin";
    main.bias = 0x800000;
    main.module = inspect_scoped(load(root / "scoped"), main.native_imports);
    child.name = "Media/Modules/audio.prx";
    child.bias = 0x50000000;
    child.module = inspect_scoped(load(root / "guest-provider"), child.native_imports, false);
    main.module.candidates.push_back({"audio.prx", child.name, {}, {}, 0x209, {}});
    for (const auto& s : child.module.symbols) {
        if (!s.section) continue;
        child.exports.emplace(s.name, child.bias + s.value);
        if ((s.info & 15) == 2) child.functions.insert(s.name);
    }
    auto& m = child.module;
    const auto index = uint32_t(m.symbols.size());
    m.symbols.push_back({"PrintNumber#-#-", 0, 0, 0, 0x12, 0});
    m.dependencies.push_back("system.prx");
    m.candidates.push_back({"system.prx", "system.prx", "missing_dependency", {}, 0, {}});
    m.relocations = {{0x3590, 0, 7, index, true}};
    child.native_imports.modules[63] = {"System", "system.prx", 0x101};
    child.native_imports.libraries[63] = {"SystemLibrary", {}, 2};
    child.native_imports.symbols.push_back({"PrintNumber", 63, 63, 2, false, index});

    LinkOptions options;
    options.scoped_native = true;
    options.native_dependencies.push_back({"system.prx", "System", "SystemLibrary", 0x101, 2,
        0x209, NativeStartup::stateless, {{"PrintNumber", SymbolKind::function, 0x60000000}}});
    auto bind = [&] {
        auto result = graph;
        link(result, options, {}, result.modules.front().native_imports);
        return result;
    };
    auto result = bind();
    check(result.blockers.empty() && result.bindings.size() == 6);
    check(result.stateless_dependencies == std::set<std::string>{"system.prx"});
    for (const auto& b : result.bindings) {
        check(b.decision == BindingDecision::bound && b.selected);
        if (b.module == child.name) {
            check(b.provider == "runtime" && b.value == 0x60000000);
            check(b.required.module == "system.prx" && b.selected->source == ProviderSource::runtime);
        } else {
            check(b.provider == child.name && b.selected->source == ProviderSource::guest);
            check(b.required.module == "audio.prx");
            const auto suffix = b.symbol.ends_with("#a#-") ? "#-#A" : "#D#A";
            check(b.value == child.exports.at(b.symbol.substr(0, 11) + suffix));
        }
    }
    // Two paths to one guest library use different IDs for the same pair.
    auto diamond = graph;
    diamond.modules.emplace_back();
    auto& leaf = diamond.modules.back();
    leaf.name = "Media/Modules/time.prx";
    leaf.bias = 0x51000000;
    leaf.module = inspect_scoped(load(root / "guest-provider"), leaf.native_imports, false);
    leaf.module.native_exports->module.name = "Clock";
    leaf.module.native_exports->libraries.at(3).name = "ClockLibrary";
    leaf.module.relocations.clear();
    leaf.exports.emplace("PrintNumber#D#A", leaf.bias + leaf.module.entry);
    leaf.functions.emplace("PrintNumber#D#A");
    auto request = [&](Mapping& caller, uint8_t id) {
        auto& image = caller.module;
        image.dependencies.push_back("time.prx");
        image.candidates.push_back({"time.prx", leaf.name, {}, {}, 0x209, {}});
        const auto symbol = uint32_t(image.symbols.size());
        const char letter = native_alphabet[id];
        image.symbols.push_back({std::string("PrintNumber#") + letter + "#" + letter,
                                 0, 0, 0, 0x12, 0});
        image.segments.push_back({0, 0x8000, 0, 8, 6});
        image.relocations.push_back({0x8000, 0, 7, symbol, true});
        caller.native_imports.modules[id] = {"Clock", "time.prx", 0x102};
        caller.native_imports.libraries[id] = {"ClockLibrary", {}, 7};
        caller.native_imports.symbols.push_back({"PrintNumber", id, id, 2, false, symbol});
    };
    request(diamond.modules[0], 1);
    request(diamond.modules[1], 2);
    link(diamond, options, {}, diamond.modules.front().native_imports);
    check(diamond.blockers.empty() && diamond.bindings.size() == 8);
    check(diamond.bindings[5].symbol == "PrintNumber#B#B");
    check(diamond.bindings[7].symbol == "PrintNumber#C#C");
    for (auto i : {5, 7})
        check(diamond.bindings[i].provider == leaf.name &&
              diamond.bindings[i].value == leaf.exports.at("PrintNumber#D#A"));

    auto& system = options.native_dependencies.front();
    system.exports.clear();
    auto lazy = bind();
    check(lazy.blockers.empty() && lazy.bindings.back().deferred && !lazy.bindings.back().selected);
    m.bind_now = true;
    rejected(bind().bindings.back(), "unresolved_symbol");
    m.bind_now = false;
    system.exports.push_back({"PrintNumber", SymbolKind::function, main.bias + main.module.entry});
    check(bind().blockers.at(0) == "invalid_provider_address");
    system.exports.front().address = 0x60000000;
    ++system.library_bits;
    check(bind().blockers.at(0) == "version_mismatch");
    --system.library_bits;
    options.native_dependencies.push_back({"audio.prx", "AudioModule", "AudioLibrary"});
    check(bind().blockers.at(0) == "ambiguous_dependency");
    options.native_dependencies.pop_back();
    child.exports.erase("PrintNumber#D#A");
    check(bind().blockers.at(0) == "unresolved_symbol");
}

static void check_typed_calls(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"now")}};
    const SymbolIdentity required{"audio", 0, "1", SymbolKind::function, "work"};
    const Provider match{required, ProviderSource::runtime, 0x123456789abc};
    auto invalid = [&](const LinkOptions& options, std::string_view reason) {
        auto p = build(files, options);
        check(std::any_of(p.blockers.begin(), p.blockers.end(), [&](const auto& blocker) {
            return blocker.find(reason) != std::string::npos;
        }));
        for (const auto& b : p.bindings) check(!b.selected);
    };
    LinkOptions stale;
    stale.providers = {match};
    stale.imports[{"eboot.bin", 99}] = required;
    invalid(stale, "invalid_import_metadata");
    stale.imports.clear();
    stale.imports[{"eboot.bin", 1}] = required;
    stale.imports.at({"eboot.bin", 1}).identifier = "renamed";
    invalid(stale, "invalid_import_metadata");

    LinkOptions spoof;
    spoof.imports[{"eboot.bin", 1}] = required;
    spoof.providers = {match};
    spoof.providers.front().source = ProviderSource::guest;
    invalid(spoof, "invalid_provider_source");

    auto other = match;
    other.address = 0x43210000;
    auto reject = [&](std::vector<Provider> offers, std::string_view reason) {
        auto p = typed(files, required, offers);
        check(p.blockers.size() == 1 && p.bindings.size() == 1);
        const auto& b = p.bindings.front();
        check(b.target == 0x802398 && b.type == 7 && b.symbol == "work");
        rejected(b, reason);
    };
    reject({}, "unresolved_symbol");
    reject({match, other}, "ambiguous_provider");
    reject({other, match}, "ambiguous_provider");

    // Change one qualifier at a time. A mismatched offer must neither win
    // by insertion order nor make the unique matching offer ambiguous.
    auto collision = [&](SymbolIdentity identity, std::string_view reason, uint64_t address = 0x43210000) {
        other.address = address;
        other.identity = identity;
        reject({other}, reason);
        for (bool first : {false, true}) {
            auto p = typed(files, required, first ? std::vector{match, other} : std::vector{other, match});
            auto memory = apply_plan(files, p);
            check(p.bindings.size() == 1);
            const auto& b = p.bindings.front();
            check(b.decision == BindingDecision::bound && !b.deferred && b.selected);
            check(b.required.module == "audio" && b.required.abi == 0 && b.required.version == "1");
            check(b.required.identifier == "work" && b.required.kind == SymbolKind::function);
            check(b.selected->source == ProviderSource::runtime && b.selected->address == match.address);
            check(b.target == 0x802398 && b.type == 7 && b.addend == 0);
            check_word(memory, 0x802398, 0x123456789abc);
        }
    };
    collision({"video", 0, "1", SymbolKind::function, "work"}, "module_mismatch");
    collision({"audio", 1, "1", SymbolKind::function, "work"}, "abi_mismatch");
    collision({"audio", 0, "2", SymbolKind::function, "work"}, "version_mismatch");
    collision({"audio", 0, "1", SymbolKind::data, "work"}, "incompatible_callable");
    collision({{}, 0, "1", SymbolKind::function, "work"}, "module_mismatch");
    collision({"audio", {}, "1", SymbolKind::function, "work"}, "abi_mismatch");
    collision({"audio", 0, {}, SymbolKind::function, "work"}, "version_mismatch");
    collision({"audio", 0, "1", SymbolKind::unknown, "work"}, "incompatible_callable");

    // The writable GOT slot and the first address above the guest range.
    collision(required, "invalid_provider_address", 0x802398);
    collision(required, "invalid_provider_address", 1ull << 47);

    // The call constrains both uses of the same STT_NOTYPE import.
    files["eboot.bin"] = load(root/"mixed");
    auto untyped = required;
    untyped.kind = SymbolKind::unknown;
    auto data = match;
    data.identity.kind = SymbolKind::data;
    data.address = 0x43210000;
    auto mixed = typed(files, untyped, {data, match});
    auto writes = apply_plan(files, mixed);
    check(mixed.bindings.size() == 2);
    for (const auto& binding : mixed.bindings) {
        check(binding.symbol == "work" && binding.decision == BindingDecision::bound);
        check(binding.selected && binding.selected->identity.kind == SymbolKind::function);
        check(binding.selected->address == match.address);
        check((binding.type == 1 && binding.target == 0x803420) ||
              (binding.type == 7 && binding.target == 0x802418));
    }
    check_word(writes, 0x803420, match.address);
    check_word(writes, 0x802418, match.address);

    files["eboot.bin"] = load(root/"lazy");
    auto p = typed(files, required, {});
    auto memory = apply_plan(files, p);
    check(p.bindings.size() == 1);
    const auto& b = p.bindings.front();
    check(b.deferred && b.decision == BindingDecision::deferred && !b.selected);
    check(b.target == 0x8033c8 && b.type == 7 && b.reason == "unresolved_symbol");
    check_word(memory, 0x8033c8, 0x12d6); // original PLT trampoline
}

static void check_native_profile(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"native")}};
    const auto baseline = build(files, {});
    check(!baseline.blockers.empty() && baseline.stateless_dependencies.empty());
    LinkOptions options;
    options.native_dependencies = {
        {"audio.prx", "AudioModule", "AudioLibrary", 0x0102, 7, 0, NativeStartup::stateless,
         {{"PrintNumber", SymbolKind::function, 0x60000000}, {"SharedValue", SymbolKind::data, 0x62000000}}},
        {"time.prx", "TimeModule", "TimeLibrary", 0x0102, 7, 0, NativeStartup::stateless, {}}};
    auto plan = build(files, options);
    auto memory = apply_plan(files, plan);
    check(plan.modules.size() == 1 && plan.initialization == Names{"eboot.bin"});
    check(plan.stateless_dependencies == std::set<std::string>{"audio.prx", "time.prx"});
    check(plan.bindings.size() == 5);
    for (const auto& b : plan.bindings) {
        check(b.required.version == "258/7" && b.required.abi == 0);
        if (b.symbol == "CurrentTime#A#C") {
            check(b.deferred && !b.selected && b.required.module == "time.prx");
            check(b.type == 7 && b.target == 0x803598 && b.required.kind == SymbolKind::function);
        } else {
            check(!b.deferred && b.required.module == "audio.prx");
            check(b.selected && b.selected->source == ProviderSource::runtime);
            check(b.selected->identity.identifier == b.symbol && b.selected->identity.kind == b.required.kind);
        }
    }
    check_word(memory, 0x803560, 0x62000000);
    check_word(memory, 0x803568, 0x62000000);
    check_word(memory, 0x803570, 0x60000000);
    check_word(memory, 0x803590, 0x60000000);

    auto reject = [&](auto change, std::string_view error) {
        auto trial = options;
        change(trial.native_dependencies[0]);
        auto result = build(files, trial);
        check(!result.blockers.empty() && result.blockers.front() == error);
    };
    reject([](auto& d) { ++d.abi; }, "abi_mismatch");
    reject([](auto& d) { d.module = "Other"; }, "module_mismatch");
    reject([](auto& d) { d.library = "Other"; }, "module_mismatch");
    reject([](auto& d) { ++d.module_bits; }, "version_mismatch");
    reject([](auto& d) { ++d.library_bits; }, "version_mismatch");
    reject([](auto& d) { d.startup = NativeStartup::unknown; }, "unsupported_native_startup");
    reject([](auto& d) { d.exports.push_back(d.exports.at(0)); }, "ambiguous_provider");
    reject([](auto& d) { d.exports.at(0).address = 0x803570; }, "invalid_provider_address");
    reject([](auto& d) { d.exports.at(0).convention = NativeCallingConvention::none; },
           "calling_convention_mismatch");
    reject([](auto& d) { d.exports.at(1).convention = NativeCallingConvention::sysv_amd64; },
           "calling_convention_mismatch");
    reject([](auto& d) { d.exports.at(0) = {"PrintNumber", SymbolKind::data, 0x60000000}; },
           "eboot.bin:incompatible_callable:1:PrintNumber#D#E");
    reject([](auto& d) { d.exports.pop_back(); }, "eboot.bin:unresolved_symbol:1:SharedValue#D#E");

    auto revisions = options;
    auto old = revisions.native_dependencies.front();
    --old.module_bits;
    revisions.native_dependencies.insert(revisions.native_dependencies.begin(), old);
    check(build(files, revisions).blockers.empty());

    NativeImports inventory;
    inventory.modules[0] = {"AudioModule", "audio.prx", 258};
    inventory.libraries[0] = {"AudioLibrary", {}, 7};
    inventory.symbols.push_back({"PrintNumber", 0, 0, 2, true, 1});
    check(compare_native_imports(inventory, revisions.native_dependencies).exact == 1);
    revisions.native_dependencies.push_back(options.native_dependencies.front());
    const auto duplicate = compare_native_imports(inventory, revisions.native_dependencies);
    check(duplicate.ambiguous == 1 && !duplicate.exact && duplicate.eager_unmatched == 1);
    check(build(files, revisions).blockers.at(0) == "ambiguous_dependency");

    auto catalog = options;
    catalog.native_dependencies.push_back({"unused.prx", "Unused", "Unused", 0x0102, 7, 0,
                                           NativeStartup::stateless, {}});
    check(build(files, catalog).blockers.at(0) == "unknown_native_dependency");
    catalog.select_requested_dependencies = true;
    auto filtered = build(files, catalog);
    check(filtered.blockers.empty() && filtered.stateless_dependencies == plan.stateless_dependencies);
    check(filtered.bindings.size() == plan.bindings.size());
    catalog.native_dependencies.pop_back();
    catalog.native_dependencies.pop_back();
    check(build(files, catalog).blockers.at(0) == "missing_native_dependency");
    catalog.native_dependencies.push_back(catalog.native_dependencies.front());
    check(build(files, catalog).blockers.at(0) == "ambiguous_dependency");

    auto mixed = options;
    mixed.providers.push_back(*plan.bindings.front().selected);
    check(build(files, mixed).blockers.at(0) == "mixed_native_providers");
    auto partial = options;
    partial.native_dependencies.pop_back();
    check(build(files, partial).blockers.at(0) == "missing_native_dependency");
    partial.native_dependencies.push_back(partial.native_dependencies.at(0));
    check(build(files, partial).blockers.at(0) == "ambiguous_dependency");
    files.at("eboot.bin") = load(root/"native-visibility");
    for (const auto& trial : {options, LinkOptions{}}) {
        auto hidden = build(files, trial);
        check(hidden.bindings.size() == 5 && !hidden.blockers.empty());
        for (const auto& b : hidden.bindings) {
            rejected(b, "unsupported_import_visibility");
            check(!b.required.module && !b.required.version);
        }
    }
    files.at("eboot.bin") = load(root/"native-bad");
    check(build(files, options).blockers.at(0) == "unknown_native_suffix");
    files.at("eboot.bin") = load(root/"native-duplicate");
    check(build(files, options).blockers.at(0) == "ambiguous_native_tags");
}

static void check_native_placement(const fs::path& root) {
    // At bias 0x4000 the single file byte grows to [0x6000, 0x7001)
    // in memory and the writable mapping rounds up to 0x8000.
    Module library;
    library.segments.push_back({0x2000, 0x2000, 1, 0x1001, 6, 0x4000});
    auto place = [&](AddressRange range) {
        return native_bias(library, {}, {&range, 1}, 0x1000, 0xc000);
    };
    check(place({0x4000, 0x6000}) == 0x4000);
    check(place({0x8000, 0x9000}) == 0x4000);
    check(place({0x7000, 0x7001}) == 0x8000); // Zero-fill.
    check(place({0x7001, 0x8000}) == 0x8000); // Page padding.
    // Prefer the next aligned gap and wrap only if there is no room above.
    const Mapping previous{"first", library, 0x8000};
    check(native_bias(library, {&previous, 1}, {}, 0x1000, 0x10000) == 0xc000);
    check(native_bias(library, {&previous, 1}, {}, 0x1000, 0xc000) == 0x4000);
    library.segments.push_back({0, 0x3001, 0, 0xff, 0});
    check(place({0x7100, 0x8000}) == 0x4000); // Exact end of no-access tail.
    check(place({0x70ff, 0x7100}) == 0x8000);
    auto rejects = [](std::string_view reason, auto operation) {
        try { operation(); }
        catch (const std::runtime_error& e) { return e.what() == reason; }
        return false;
    };
    check(native_bias(library, {}, {}, 0x1000, 0x7100) == 0x4000);
    check(rejects("native_placement_exhausted", [&] { native_bias(library, {}, {}, 0x1000, 0x70ff); }));
    library.segments.back().vaddr = UINT64_MAX - 1;
    check(rejects("address_limit", [&] { place({0x1000, 0x2000}); }));

    // Use the eager chain as application PRXs. A second discovery for
    // static extraction must reproduce the addresses used by the live linker.
    Files files{{"eboot.bin", load(root / "bundle-main")},
                {"Media/Modules/audio.prx", load(root / "bundle-audio")},
                {"Media/Modules/time.prx", load(root / "bundle-time")}};
    LinkOptions options;
    options.scoped_native = true;
    options.native_reservations = {{0x50000000, 0x51000000}};
    auto discover = [&] {
        return inspect_application_mappings("eboot.bin", reader(files), options);
    };
    auto check_placement = [&](uint64_t first) {
        std::set<std::string> reads;
        const auto plan = plan_typed("eboot.bin", [&](std::string_view path) {
            check(reads.emplace(path).second);
            return reader(files)(path);
        }, options);
        const auto memory = apply_plan(files, plan);
        const auto images = discover();
        check(images.size() == 3 && plan.modules.size() == 3 && plan.bindings.size() == 3);
        check(images[0].bias == 0x800000 && images[1].bias == first && images[2].bias == first + 0x2000);
        for (size_t i = 0; i < images.size(); ++i)
            check(images[i].name == plan.modules[i].name && images[i].bias == plan.modules[i].bias);
        for (const auto& b : plan.bindings) {
            const size_t caller = b.module == "eboot.bin" ? 0 : 1;
            const auto address = images[caller + 1].callable(b.symbol.substr(0, 11) + "#D#A");
            check(b.selected && b.selected->source == ProviderSource::guest &&
                  b.selected->address == address && b.value == address);
            check_word(memory, images[caller].bias + b.offset, *address);
        }
    };
    check_placement(0x51000000);
    options.selected_reservations = [](const Plan& plan) {
        check(plan.bindings.size() == 3 && plan.bindings.back().selected);
        return std::vector<AddressRange>{{0x51000000, 0x51030000}};
    };
    check_placement(0x51030000);

    // Invalid policies must never leak provisional addresses or loop.
    auto blocked_layout = [&](const std::string& reason) {
        const auto blocked = build(files, options);
        check(blocked.modules.empty() && blocked.bindings.empty() && blocked.blockers == Names{reason});
        check(rejects(reason, discover));
    };
    options.selected_reservations = [](const Plan& plan) {
        return std::vector<AddressRange>{{plan.modules[1].bias, plan.modules[1].bias + 0x1000}};
    };
    blocked_layout("unstable_native_placement");
    options.selected_reservations = [](const Plan&) {
        return std::vector<AddressRange>{{0x51000000, plugin_first}};
    };
    blocked_layout("native_placement_exhausted");

    options.selected_reservations = nullptr;
    options.native_reservations.front().end = plugin_first;
    const auto failed = build(files, options);
    check(failed.modules.size() == 1 && !failed.blockers.empty() &&
          failed.blockers.front().find("native_placement_exhausted") != std::string::npos);
    check(rejects("native_placement_exhausted", discover));
}

static void check_application_library(const fs::path& root) {
    LinkOptions options;
    options.scoped_native = true;
    NativeImports imports;
    inspect_scoped(load(root / "scoped"), imports);
    Mapping guest;
    guest.name = "Media/Modules/audio.prx";
    guest.module = inspect_scoped(load(root / "guest-provider"), guest.native_imports, false);
    auto match = [&] { return match_application_library(guest, imports, "audio.prx", options); };
    check(imports.valid && guest.native_imports.valid && match().empty());
    // An absolute marker may sit inside the executable range by value.
    // Retain the symbol without publishing an address or callable entry.
    auto original = guest;
    index_exports(original);
    const auto index = uint32_t(guest.module.symbols.size());
    guest.module.symbols.push_back({"MarkerValue#D#A", guest.module.entry, 0, 0xfff1, 0x10, 0});
    check(match().empty());
    auto mapped = guest;
    index_exports(mapped);
    const auto& marker = mapped.module.symbols.at(index);
    check(!mapped.exports.contains(marker.name) && !mapped.callable(marker.name));
    check(mapped.exports == original.exports && guest_exports(mapped).size() == original.exports.size());
    check(mapped.callable("PrintNumber#D#A").has_value());
    auto reject = [](Mapping image) {
        try {
            index_exports(image);
        } catch (const std::runtime_error& e) {
            return std::string_view(e.what()) == "unsupported_export";
        }
        return false;
    };
    auto& extra = guest.module.symbols.back();
    guest.module.relocations.push_back({0, 0, 1, index, false});
    check(reject(guest));
    guest.module.relocations.pop_back();
    extra.section = 0xfff2;
    check(reject(guest));
    extra.section = 0xfff1;
    extra.size = 1;
    check(reject(guest));
    extra.size = 0;
    extra.info = 0x12;
    check(reject(guest));
    extra.info = 0x10;
    guest.module.elf_type = 3;
    check(reject(guest));
    guest.module.elf_type = 0xfe18;
    extra.name = guest.module.symbols.at(1).name;
    check(match() == "duplicate_export");
    guest.module.symbols.at(1).name = "UnusedValue#D#A";
    check(match() == "unresolved_symbol");
    guest.module.symbols.at(1).name = extra.name;
    guest.module.symbols.pop_back();
    options.scoped_native = false;
    check(match() == "unsupported_library_type");
    options.scoped_native = true;
    options.native_dependencies.push_back({"audio.prx", "AudioModule", "AudioLibrary"});
    check(match() == "ambiguous_dependency");
    options.native_dependencies.clear();
    auto& tags = *guest.module.native_exports;
    ++tags.module.version;
    check(match() == "version_mismatch");
    --tags.module.version;
    ++tags.libraries.at(3).version;
    check(match() == "version_mismatch");
    --tags.libraries.at(3).version;
    guest.name = "sce_module/audio.prx";
    check(match() == "unsupported_library_type");
    guest.name = "Media/Modules/audio.prx";
    auto& symbol = guest.module.symbols.at(1);
    symbol.info ^= 3;
    check(match() == "symbol_kind_mismatch");
    symbol.name.back() = 'B';
    check(match() == "unresolved_symbol");
    guest.module = inspect_scoped(load(root / "provider"), guest.native_imports, false);
    check(match() == "invalid_native_tags");
}

static void check_scoped_native(const fs::path& root) {
    Files files{{"eboot.bin", load(root / "scoped")}};
    LinkOptions options;
    options.native_dependencies = {
        {"audio.prx", "AudioModule", "AudioLibrary", 0x102, 7, 0x209, NativeStartup::stateless,
         {{"PrintNumber", SymbolKind::function, 0x60000000}, {"SharedValue", SymbolKind::data, 0x62000000}}},
        {"unused.prx", "Unused", "Unused", 0x102, 7, 0x209, NativeStartup::stateless, {}}};
    check(build(files, options).blockers.at(0) == "invalid_native_tags");
    options.select_requested_dependencies = true;
    check(build(files, options).blockers.at(0) == "invalid_native_tags");
    options.scoped_native = true;
    auto partial = build(files, options);
    check(partial.blockers.empty() && partial.stateless_dependencies == std::set<std::string>{"audio.prx"});
    check(partial.bindings.size() == 5);
    for (const auto& b : partial.bindings) {
        check(b.required.module == "audio.prx" && b.required.abi == 0x209);
        if (b.symbol == "PrintNumber#a#-") {
            check(b.required.version == "258/9" && !b.selected && b.deferred && b.type == 7);
        } else {
            check(b.required.version == "258/7" && b.selected && !b.deferred);
            check(b.value == (b.symbol == "SharedValue#-#-" ? 0x62000000 : 0x60000000));
        }
    }
    auto full = options;
    full.select_requested_dependencies = false;
    full.native_dependencies.insert(full.native_dependencies.begin(),
        {"audio.prx", "AudioModule", "TimeLibrary", 0x102, 9, 0x209, NativeStartup::stateless,
         {{"PrintNumber", SymbolKind::function, 0x61000000}}});
    auto complete = build(files, full);
    auto memory = apply_plan(files, complete);
    check_word(memory, 0x803590, 0x60000000);
    check_word(memory, 0x803598, 0x61000000);
    check_word(memory, 0x803560, 0x62000000);

    auto reject = [&](auto change, std::string_view why) {
        auto trial = full;
        change(trial.native_dependencies.front());
        auto bad = build(files, trial);
        check(bad.blockers.at(0) == why && bad.stateless_dependencies.empty());
        for (const auto& b : bad.bindings) check(!b.selected && !b.deferred);
    };
    reject([](auto& d) { ++d.abi; }, "abi_mismatch");
    reject([](auto& d) { ++d.module_bits; }, "version_mismatch");
    reject([](auto& d) { ++d.library_bits; }, "version_mismatch");
    reject([](auto& d) { d.module = "TimeModule"; }, "module_mismatch");
    reject([](auto& d) { d.startup = NativeStartup::unknown; }, "unsupported_native_startup");
    reject([](auto& d) { d.exports.push_back(d.exports.front()); }, "ambiguous_provider");
    reject([](auto& d) { d.exports.front().address = 0x60000000; }, "invalid_provider_address");
    auto duplicate = full;
    duplicate.native_dependencies.push_back(full.native_dependencies.front());
    check(build(files, duplicate).blockers.at(0) == "ambiguous_dependency");
    auto mixed = full;
    mixed.providers.push_back(*complete.bindings.front().selected);
    check(build(files, mixed).blockers.at(0) == "mixed_native_providers");
    auto wrong_kind = full;
    wrong_kind.native_dependencies.front().exports.front() = {"PrintNumber", SymbolKind::data, 0x61000000};
    check(build(files, wrong_kind).blockers.at(0) == "eboot.bin:incompatible_callable:7:PrintNumber#a#-");

    // Different revisions can share an NID. Only the exact pair may
    // contribute addresses, independently of the order of the catalog.
    auto revisions = full;
    auto& catalog = revisions.native_dependencies;
    auto alternate = catalog.front();
    alternate.exports.front().address = 0x63000000;
    ++alternate.module_bits;
    catalog.push_back(alternate);
    --alternate.module_bits;
    ++alternate.library_bits;
    catalog.push_back(alternate);
    --alternate.library_bits;
    ++alternate.abi;
    catalog.push_back(alternate);
    auto check_revision = [&] {
        const auto plan = build(files, revisions);
        check(plan.blockers.empty());
        check_word(apply_plan(files, plan), 0x803598, 0x61000000);
    };
    check_revision();
    std::ranges::reverse(catalog);
    check_revision();
    catalog.pop_back();
    check(build(files, revisions).blockers.at(0) == "abi_mismatch");
    catalog.erase(catalog.begin());
    check(build(files, revisions).blockers.at(0) == "version_mismatch");

    auto variant = [&](const char* name) {
        return build({{"eboot.bin", load(root / name)}}, options);
    };
    for (auto name : {"scoped-wide", "scoped-duplicate", "scoped-unknown", "scoped-invalid",
                      "scoped-legacy", "native-duplicate", "native-visibility"})
        check(variant(name).blockers.at(0) == "invalid_native_tags");
    check(variant("scoped-alias").blockers.at(0) == "ambiguous_native_tags");
    check(variant("scoped-addend").blockers.at(0) == "invalid_native_plt");
    check(variant("scoped-now").blockers.at(0) == "eboot.bin:unresolved_symbol:7:PrintNumber#a#-");
    auto eager = variant("scoped-eager");
    check(eager.blockers.at(0) == "eboot.bin:unresolved_symbol:1:SharedValue#a#-");
    for (const auto& b : eager.bindings)
        if (b.symbol == "PrintNumber#-#-") check(b.selected && b.value == 0x60000000);

    files["audio.prx"] = load(root / "audio.prx");
    files["audio.prx"][7] = 9;
    files["audio.prx"][8] = 2;
    auto guest = build(files, full);
    check(guest.modules.size() == 2 && guest.blockers.at(0) == "ambiguous_dependency");
    check(guest.stateless_dependencies.empty());

    auto nested = files.extract("audio.prx");
    nested.mapped()[16] = 0x18;
    nested.mapped()[17] = 0xfe;
    nested.key() = "sce_module/audio.prx";
    files.insert(std::move(nested));
    auto inventory = build(files, full);
    check(inventory.blockers.empty() && inventory.modules.size() == 1);
    const auto& c = inventory.modules.front().module.candidates.at(0);
    check(c.reason == "unsupported_library_type" && c.elf_type == 0xfe18 && c.abi == 0x209);
    check(inventory.stateless_dependencies == partial.stateless_dependencies);
    check_word(apply_plan(files, inventory), 0x803598, 0x61000000);
    LinkOptions empty;
    empty.scoped_native = true;
    auto missing = build(files, empty);
    check(missing.stateless_dependencies.empty() &&
          missing.blockers.at(0) == "eboot.bin:unsupported_library_type:sce_module/audio.prx");
    for (const auto& b : missing.bindings) check(!b.selected && b.deferred == (b.type == 7));
    auto provider = [&](const char* name) {
        auto graph = files;
        graph.at("sce_module/audio.prx") = load(root / name);
        auto plan = build(graph, empty);
        check(plan.modules.size() == 1 && plan.blockers == missing.blockers);
        const auto& candidate = plan.modules.front().module.candidates.at(0);
        check(candidate.soname.empty() && candidate.reason == "unsupported_library_type");
        return candidate.native_exports;
    };
    auto tags = provider("provider");
    check(tags && tags->module.name == "AudioModule" && tags->module.version == 0x102);
    check(tags->libraries.size() == 2 && tags->libraries.at(3).name == "AudioLibrary" &&
          tags->libraries.at(3).version == 7 && tags->libraries.at(63).name == "TimeLibrary" &&
          tags->libraries.at(63).version == 9);
    for (auto name : {"provider-duplicate", "provider-legacy", "provider-missing", "provider-id",
                      "provider-wide", "provider-collision", "provider-alias", "provider-offset",
                      "provider-unsafe"})
        check(!provider(name));
    files["sce_module/audio.prx"][8] ^= 1;
    check(build(files, full).blockers.at(0) == "abi_mismatch");
    files["sce_module/audio.prx"][8] ^= 1;
    files["audio.prx"] = files.at("sce_module/audio.prx");
    check(build(files, full).blockers.at(0) == "ambiguous_dependency");
    files.erase("sce_module/audio.prx");
    check(build(files, full).blockers.at(0) == "ambiguous_dependency");
    files.erase("audio.prx");
    files["fakelib/audio.sprx"] = {1,2,3,4,5,6,7,8};
    auto alias = build(files, full);
    check(alias.blockers.empty() && alias.modules.size() == 1);
    check(build(files, empty).blockers.front() == "eboot.bin:unsupported_wrapper:fakelib/audio.sprx");
    files["audio.prx"] = files.at("fakelib/audio.sprx");
    check(build(files, full).blockers.front() == "ambiguous_dependency");
    files.erase("audio.prx");
    files.erase("fakelib/audio.sprx");
    check(build(files, empty).blockers.at(0) == "eboot.bin:missing_dependency:audio.prx");
}

static void check_bundled(const fs::path& root) {
    const std::string audio = "sce_module/audio.prx", clock = "sce_module/time.prx";
    Files graph{{"eboot.bin", load(root / "bundle-main")}, {audio, load(root / "bundle-audio")},
                {clock, load(root / "bundle-time")}};
    LinkOptions options;
    options.scoped_native = true;
    auto guest = build(graph, options);
    auto memory = apply_plan(graph, guest);
    check(guest.modules.size() == 3 && guest.bindings.size() == 3);
    check(guest.initialization == Names{clock, audio, "eboot.bin"});
    const auto steps = initializer_plan(guest, 0x810, true);
    check(steps.size() == 3 && steps[0].index == 2 && steps[1].index == 1 &&
          steps[0].owner == InitializerOwner::loader && steps[1].owner == InitializerOwner::loader &&
          steps[2].owner == InitializerOwner::entry);
    for (const auto& b : guest.bindings) {
        const auto& provider = guest.modules.at(b.module == audio ? 2 : 1);
        check(b.provider == provider.name && b.selected && b.selected->source == ProviderSource::guest);
        check(b.value == provider.callable(b.symbol.substr(0, 11) + "#D#A"));
        check_word(memory, b.target, b.value);
    }
    const auto report = std::ranges::find(guest.bundled, audio, &BundledProvider::path);
    check(report != guest.bundled.end() && report->selected && report->importer == "eboot.bin" &&
          report->imports == 1 && report->eager == 1);

    // A required edge must preserve its failing descendant in the diagnostics
    // without publishing any tentative provider, even if its own exports match.
    auto rejected_graph = [&](const Files& files, std::string_view reason) {
        const auto plan = build(files, options);
        if (!std::ranges::any_of(plan.blockers, [&](const auto& error) {
            return error.find(reason) != error.npos;
        })) {
            for (const auto& error : plan.blockers) std::cerr << error << '\n';
            throw std::runtime_error("missing bundled blocker " + std::string(reason));
        }
        check(plan.modules.size() <= 1 && std::ranges::none_of(plan.bundled, &BundledProvider::selected));
        for (const auto& b : plan.bindings)
            check(b.module == "eboot.bin" && (!b.selected || b.selected->source == ProviderSource::runtime));
    };
    auto broken = graph;
    broken.erase(clock);
    rejected_graph(broken, "time.prx");
    for (auto [image, reason] : {std::pair{"bundle-time-cycle", "dependency_cycle"},
                                 {"bundle-time-soname", "identity_mismatch"},
                                 {"bundle-time-library", "module_mismatch"},
                                 {"bundle-time-nid", "unresolved_symbol"},
                                 {"bundle-time-version", "version_mismatch"},
                                 {"bundle-time-init", "invalid_initializer"},
                                 {"bundle-time-repeat", "duplicate_initializer"},
                                 {"bundle-time-excess", "invalid_scoped_tls"},
                                 {"bundle-time-data", "symbol_kind_mismatch"}}) {
        broken[clock] = load(root / image);
        rejected_graph(broken, reason);
    }
    broken = graph;
    broken.at(clock)[8] ^= 1; // ABI version of the transitive provider.
    rejected_graph(broken, "abi_mismatch");
    broken = graph;
    broken[audio] = load(root / "bundle-readonly");
    rejected_graph(broken, "invalid_relocation_target");
    broken = graph;
    broken["Media/Modules/audio.prx"] = graph.at(audio);
    rejected_graph(broken, "ambiguous_dependency");

    // Exact runtime functions win independently. A remaining function
    // binds to guest code only after the entire guest subgraph qualifies.
    options.native_dependencies.push_back({"audio.prx", "audio", "audioLibrary", 0x102, 7, 0x209,
        NativeStartup::stateless, {{"CurrentTime", SymbolKind::function, 0x71000000}}});
    const auto partial = build(graph, options);
    check(partial.blockers.empty() && partial.bindings.size() == 3 && partial.modules.size() == 3);
    check(partial.bindings[0].provider == audio && partial.bindings[1].provider == "runtime" &&
          partial.bindings[1].value == 0x71000000 && partial.bindings[2].provider == clock);
    check(!partial.stateless_dependencies.contains("audio.prx"));
    auto& exports = options.native_dependencies.front().exports;
    exports.push_back({"SharedValue", SymbolKind::data, 0x71000010});
    const auto conflict = build(graph, options);
    check(!conflict.blockers.empty() && conflict.modules.size() == 1 && conflict.bundled.size() == 1 &&
          !conflict.bundled.front().selected && conflict.bundled.front().reason == "runtime_object_conflict");
    exports.back() = {"PrintNumber", SymbolKind::function, 0x71000020};
    auto covered = build(graph, options);
    check(covered.blockers.empty() && covered.modules.size() == 1 && covered.bindings.size() == 2);
    check(covered.bindings[0].value == 0x71000020 && covered.bindings[1].value == 0x71000000);
    check(covered.bundled.size() == 1 && covered.bundled.front().reason == "runtime_covered" &&
          !covered.bundled.front().selected);
    exports.erase(exports.begin());
    broken = graph;
    broken.erase(clock);
    auto lazy = build(broken, options);
    check(lazy.blockers.empty() && lazy.modules.size() == 1 && lazy.bindings.size() == 2);
    check(lazy.bindings[0].value == 0x71000020 && lazy.bindings[1].deferred && !lazy.bindings[1].selected);
    check(std::ranges::any_of(lazy.bundled, [](const auto& item) {
        return !item.selected && item.reason.find("time.prx") != item.reason.npos;
    }));

    options.native_dependencies.clear();
    auto plugin = load(root / "bundle-plugin");
    auto load_plugin = [&](const Files& files) {
        return plan_plugin("Media/Plugins/plugin.prx", plugin, 1ull << 32, options, {}, reader(files));
    };
    auto overlap = plan_plugin("Media/Plugins/plugin.prx", plugin, guest.modules[1].bias, options, guest.modules);
    check(!overlap.blockers.empty() && overlap.bindings.empty());
    auto reuse = plan_plugin("Media/Plugins/plugin.prx", plugin, (1ull << 32) + (64ull << 20),
                             options, guest.modules);
    check(reuse.blockers.empty() && reuse.modules.size() == 1 && reuse.bindings.size() == 2 &&
          reuse.initialization == Names{"Media/Plugins/plugin.prx"});
    for (size_t i = 0; i < reuse.bindings.size(); ++i)
        check(reuse.bindings[i].provider == audio && reuse.bindings[i].value == guest.bindings[i].value);
    // A small template is valid at startup but cannot be appended to a
    // running thread's established layout. Retry without the dynamic TLS.
    broken[clock] = load(root / "bundle-time-tls");
    auto startup = build(broken, options);
    check(startup.blockers.empty() && startup.modules.size() == 3 && startup.modules[2].module.tls);
    auto tls = load_plugin(broken);
    check(!tls.blockers.empty() && tls.modules.size() <= 1 &&
          std::ranges::none_of(tls.bundled, &BundledProvider::selected));
    auto retry = load_plugin(graph);
    check(retry.blockers.empty() && retry.modules.size() == 3 && retry.bindings.size() == 3);
    check(retry.initialization == Names{clock, audio, "Media/Plugins/plugin.prx"});
    check(retry.bindings.back().provider == clock);
}

static void check_scoped_services(const fs::path& root) {
    LinkOptions options;
    options.scoped_native = true;
    options.native_dependencies.push_back({"libSceRtc.prx", "libSceRtc", "libSceRtc", 257, 1, 0x209,
        NativeStartup::stateless, {{"AnotherCall", SymbolKind::function, 0x71000000}}});
    ps5::runtime::live_profile::add_offline_dependencies(options);
    ps5::runtime::live_profile::extend_scoped_dependencies(options);
    auto trial = [&](const char* name) {
        return build({{"eboot.bin", load(root / name)}}, options);
    };
    auto lazy = [&](const char* fixture, const char* service) {
        const auto plan = trial(fixture);
        check(plan.blockers.empty() && plan.bindings.size() == 2);
        check(plan.stateless_dependencies == std::set<std::string>{
            service, "libSceRtc.prx", "libSceAudio3d.prx", "libSceRandom.prx"});
        for (const auto& b : plan.bindings)
            check(b.type == 7 && b.required.module == service && b.required.version == "257/1" &&
                  b.decision == BindingDecision::deferred && b.deferred && !b.selected && !b.value &&
                  b.reason == "unresolved_symbol");
    };
    lazy("services", "libSceRemoteplay.prx");
    lazy("rudp", "libSceRudp.prx");
    const auto rtc = trial("services-rtc");
    check(rtc.blockers.empty() && std::ranges::any_of(rtc.bindings, [](const auto& b) {
        return b.required.module == "libSceRtc.prx" && b.selected && b.selected->address == 0x71000000;
    }));
    for (auto name : {"services-now", "services-data", "services-audio",
                      "rudp-unused", "rudp-data", "rudp-now"})
        check(trial(name).blockers.at(0) == "unsupported_native_startup");
    check(trial("services-cross").blockers.at(0) == "module_mismatch");
    for (auto name : {"libSceRemoteplay.prx", "libSceRtc.prx", "libSceAudio3d.prx", "libSceRudp.prx"}) {
        const auto fixture = std::string_view(name) == "libSceRudp.prx" ? "rudp" : "services";
        auto& catalog = options.native_dependencies;
        auto dep = std::ranges::find(catalog, name, &NativeDependency::dependency);
        check(dep != catalog.end());
        ++dep->module_bits;
        check(trial(fixture).blockers.at(0) == "version_mismatch");
        --dep->module_bits;
        auto guest = load(root / name);
        guest[7] = 9;
        guest[8] = 2;
        guest[16] = 0x18;
        guest[17] = 0xfe;
        check(build({{"eboot.bin", load(root / fixture)}, {"sce_module/" + std::string(name), guest}},
                    options).blockers.at(0) == "ambiguous_dependency");
    }
}

static void check_offline(const fs::path& root) {
    LinkOptions options;
    options.scoped_native = true;
    ps5::runtime::live_profile::add_offline_dependencies(options);
    std::set<std::string> names, unused;
    for (const auto& dep : options.native_dependencies) {
        check(names.insert(dep.dependency).second && dep.exports.empty());
        check(dep.abi == 0x209 && dep.library_bits == 1);
        if (dep.startup == NativeStartup::offline_unused) unused.insert(dep.dependency);
        else check(dep.startup == NativeStartup::offline_lazy);
    }
    check(names.size() == 30 && names.contains("libSceVrSetupDialog.prx") &&
           !names.contains("libSceAmpr.prx") && !names.contains("libSceMsgDialog.native.prx") &&
           !names.contains("libSceAppContent.prx") && !names.contains("libScePlayGo.prx"));
    check(unused == std::set<std::string>{"libSceIme.prx", "libSceRandom.prx", "libSceContentExport.prx"});
    Files files{{"eboot.bin", load(root / "offline")}};
    auto plan = build(files, options);
    unused.insert("libSceSsl.prx");
    check(plan.blockers.empty() && plan.stateless_dependencies == unused && plan.bindings.size() == 2);
    for (const auto& b : plan.bindings) {
        check(b.required.module == "libSceSsl.prx" && b.required.version == "513/1");
        check(b.type == 7 && b.deferred && b.decision == BindingDecision::deferred &&
              !b.selected && !b.value && b.reason == "unresolved_symbol");
    }
    auto reject = [&](const char* name, std::string_view reason) {
        auto bad = build({{"eboot.bin", load(root / name)}}, options);
        check(bad.blockers.at(0) == reason && bad.stateless_dependencies.empty());
    };
    reject("offline-now", "unsupported_native_startup");
    reject("offline-unused-call", "unsupported_native_startup");
    // The extended catalog accepts both unreferenced and lazy-only IME.
    // No synthetic return address is offered for an unsupported function.
    auto extended = options;
    ps5::runtime::live_profile::extend_scoped_dependencies(extended);
    const auto quiet = build(files, extended);
    check(quiet.blockers.empty() && quiet.stateless_dependencies == unused);
    auto trial = [&](const char* name) {
        return build({{"eboot.bin", load(root / name)}}, extended);
    };
    const auto lazy = trial("offline-unused-call");
    check(lazy.blockers.empty() && lazy.stateless_dependencies == unused &&
          std::ranges::count_if(lazy.bindings, [](const auto& b) {
              return b.required.module == "libSceIme.prx" && b.decision == BindingDecision::deferred &&
                     b.deferred && !b.selected && !b.value && b.reason == "unresolved_symbol";
          }) == 1);
    check(trial("offline-cross").blockers.at(0) == "module_mismatch");
    check(trial("offline-wrong-version").blockers.at(0) == "version_mismatch");
    // Ensure the new IME policy is consulted before SSL for the eager case.
    std::ranges::reverse(extended.native_dependencies);
    check(trial("offline-ime-now").blockers.at(0) == "unsupported_native_startup");
    reject("offline-cross", "module_mismatch");
    reject("offline-wrong-version", "version_mismatch");
    reject("offline-duplicate", "invalid_native_tags");
    auto change = [&](auto edit, std::string_view reason) {
        auto trial = options;
        auto& catalog = trial.native_dependencies;
        auto ssl = std::ranges::find(catalog, "libSceSsl.prx", &NativeDependency::dependency);
        check(ssl != catalog.end());
        edit(catalog, ssl);
        check(build(files, trial).blockers.at(0) == reason);
    };
    change([](auto& c, auto it) { c.erase(it); }, "eboot.bin:missing_dependency:libSceSsl.prx");
    change([](auto& c, auto it) { c.push_back(*it); }, "ambiguous_dependency");
    change([](auto&, auto it) { ++it->abi; }, "abi_mismatch");
    change([](auto&, auto it) { ++it->module_bits; }, "version_mismatch");
    change([](auto&, auto it) { it->module = "unknown"; }, "module_mismatch");
    change([](auto&, auto it) {
        it->exports.push_back({"MissingCall", SymbolKind::function, 0x70000000});
    }, "invalid_offline_exports");

    auto swapped = options;
    for (auto& dep : swapped.native_dependencies)
        if (dep.module == "libSceIme") dep.library = "libSceRandom";
    check(build(files, swapped).blockers.at(0) == "module_mismatch");

    auto& guest = files["sce_module/libSceSsl.prx"];
    guest = load(root / "libSceSsl.prx");
    guest[7] = 9;
    guest[8] = 2;
    check(build(files, options).blockers.at(0) == "ambiguous_dependency");
    guest[16] = 0x18;
    guest[17] = 0xfe;
    check(build(files, options).blockers.at(0) == "ambiguous_dependency");
}

static void check_console_lazy(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"calls/lazy")},
                {"libfixture.so", load(root/"calls/libfixture.so")}};
    auto& bytes = files.at("eboot.bin");
    bytes.at(16) = 0x10;
    bytes.at(17) = 0xfe;
    auto p = build(files, {});
    check(p.modules.size() == 2 && p.blockers.empty() && p.bindings.size() == 1);
    const auto& b = p.bindings.front();
    check(b.symbol == "work" && b.type == 7 && b.decision == BindingDecision::deferred);
    check(b.deferred && b.reason == "insufficient_import_evidence");
    check(!b.selected && b.provider.empty() && b.value == 0);

    // The same SONAME and symbol point to an object. Missing qualifiers
    // cannot erase the independent JUMP_SLOT function requirement.
    files.at("libfixture.so") = load(root/"calls/object.so");
    auto conflict = build(files, {});
    check(conflict.modules.size() == 2 && conflict.bindings.size() == 1);
    check(conflict.blockers == Names{"eboot.bin:incompatible_callable:7:work"});
    rejected(conflict.bindings.front(), "incompatible_callable");

    // Runtime offers with incomplete import evidence still undergo validation.
    files.erase("libfixture.so");
    bytes = load(root/"lazy");
    bytes.at(16) = 0x10;
    bytes.at(17) = 0xfe;
    Provider fn{{"audio", 0, "1", SymbolKind::function, "work"}, ProviderSource::runtime, 0x12340000};
    rejected(build(files, LinkOptions{{fn, fn}, {}}).bindings.at(0), "ambiguous_provider");
    SymbolIdentity partial{"video", 0, {}, SymbolKind::function, "work"};
    rejected(typed(files, partial, {fn}).bindings.at(0), "module_mismatch");
    fn.address = 1ull << 47;
    rejected(build(files, LinkOptions{{fn}, {}}).bindings.at(0), "invalid_provider_address");
    fn.source = ProviderSource::guest;
    rejected(build(files, LinkOptions{{fn}, {}}).bindings.at(0), "invalid_provider_source");
}

static void check_console_imports(const fs::path& root) {
    // Give a generated PIE the console ELF type. Keep its ordinary dynamic
    // symbols, so there is no implicit module or version evidence.
    Files files{{"eboot.bin", load(root/"typed-strong")}};
    auto& bytes = files.at("eboot.bin");
    bytes.at(16) = 0x10;
    bytes.at(17) = 0xfe;
    SymbolIdentity id{"audio", 0, "1", SymbolKind::data, "optional"};
    Provider provider{id, ProviderSource::runtime, 0x12340000};
    auto missing = build(files, LinkOptions{{provider}, {}});
    check(missing.bindings.size() == 3 && missing.blockers.size() == 3);
    for (const auto& b : missing.bindings) {
        rejected(b, "insufficient_import_evidence");
        check(b.symbol_index == 1 && b.kind_evidence == "st_info");
    }
    for (auto partial : {SymbolIdentity{"audio", 0, {}, SymbolKind::data, "optional"},
                         SymbolIdentity{{}, 0, "1", SymbolKind::data, "optional"}})
        rejected(typed(files, partial, {provider}).bindings.at(0), "insufficient_import_evidence");
    rejected(typed(files, id, {provider, provider}).bindings.at(0), "ambiguous_provider");
    auto bound = typed(files, id, {provider});
    auto memory = apply_plan(files, bound);
    check_word(memory, 0x8033b0, 0x1233fffd);
    check_word(memory, 0x8033b8, 0x12340000);
    check_word(memory, 0x8033c0, 0x12340003);

    bytes = load(root/"pointer");
    bytes.at(16) = 0x10;
    bytes.at(17) = 0xfe;
    id.identifier = provider.identity.identifier = "other";
    id.kind = SymbolKind::unknown;
    rejected(typed(files, id, {provider}).bindings.at(0), "insufficient_import_evidence");
    id.kind = SymbolKind::data;
    auto explicit_kind = typed(files, id, {provider});
    check(explicit_kind.bindings.at(0).kind_evidence == "import_descriptor");
    check_word(apply_plan(files, explicit_kind), 0x803378, provider.address);
}

static void check_typed_data(const fs::path& root) {
    Files files{{"eboot.bin", load(root/"typed-weak")}};
    const SymbolIdentity required{"audio", 0, "1", SymbolKind::data, "optional"};
    const Provider data{required, ProviderSource::runtime, 0x12340000};
    for (bool present : {false, true}) {
        auto p = typed(files, required, present ? std::vector{data} : std::vector<Provider>{});
        auto memory = apply_plan(files, p);
        check(p.bindings.size() == 3);
        for (int i = 0; i < 3; ++i) {
            const auto& b = p.bindings[i];
            check(b.type == 1 && b.symbol == "optional" && b.addend == (i-1)*3);
            check(b.target == 0x8033b0ull + 8*i && !b.deferred && b.selected.has_value() == present);
            check(b.decision == (present ? BindingDecision::bound : BindingDecision::weak_zero));
        }
        check_word(memory, 0x8033b0, present ? 0x1233fffd : 0xfffffffffffffffdull);
        check_word(memory, 0x8033b8, present ? 0x12340000 : 0);
        check_word(memory, 0x8033c0, present ? 0x12340003 : 3);
    }

    files["eboot.bin"] = load(root/"typed-strong");
    auto function = data;
    function.identity.kind = SymbolKind::function;
    for (bool offered : {false, true}) {
        auto p = typed(files, required, offered ? std::vector{function} : std::vector<Provider>{});
        check(p.bindings.size() == 3 && !p.blockers.empty());
        for (const auto& b : p.bindings)
            rejected(b, offered ? "incompatible_data" : "unresolved_symbol");
    }

    for (std::string name : {"readonly", "cross-end", "overflow"}) {
        files["eboot.bin"] = load(root/name);
        auto p = typed(files, required, {});
        check(p.blockers.size() == 1 && p.bindings.size() == 3);
        check(p.bindings[0].addend == -3);
        if (name == "overflow") check(p.bindings[0].offset == UINT64_MAX);
        rejected(p.bindings[0], name == "overflow" ? "relocation_target_overflow" : "invalid_relocation_target");
        check(p.bindings[1].decision == BindingDecision::weak_zero);
        check(p.bindings[2].decision == BindingDecision::weak_zero);
    }
}

static void check_compact(const fs::path& root) {
    constexpr uint64_t count = 65537, start = 4096, slots = 0x4000000;
    constexpr auto jump = start + count * 24;
    Files files{{"eboot.bin", load(root / "compact")}};
    auto& elf = files.at("eboot.bin");
    auto put = [](Bytes& bytes, size_t offset, uint64_t value) {
        check(offset + 8 <= bytes.size());
        std::memcpy(bytes.data() + offset, &value, 8);
    };
    auto corrupt = [&](size_t offset, uint64_t value, std::string_view reason) {
        uint64_t old;
        std::memcpy(&old, elf.data() + offset, 8);
        put(elf, offset, value);
        blocked(files, reason);
        put(elf, offset, old);
    };
    {
        auto p = build(files);
        check(p.blockers.empty() && p.bindings.size() == 1 && p.bindings.front().deferred);
        const auto& image = p.modules.at(0);
        const auto& m = image.module;
        check(m.compact_relative && m.relocations.size() == 1 && m.relocations.front().plt);
        check(m.relocation_counts.at(8) == count && m.relative.size() == count);
        check(m.relocation_counts.at(7) == 1 && image.bias == 0x800000);
        auto inventory = count_relocations(elf);
        check(inventory.rela.at(8) == count && inventory.plt.at(7) == 1);
        for (size_t i = 0; i < count; ++i) {
            const auto& r = m.relative[i];
            check(r.vaddr == slots + 8 * (i + 1) && r.value(image.bias) == 0x800000 + i - count);
        }
    }
    corrupt(start, slots + 8, "overlapping_relocations");
    corrupt(start, slots + 9, "overlapping_relocations");
    corrupt(start, UINT64_MAX, "invalid_relative");
    corrupt(start, slots + 8 * (count + 3) - 7, "invalid_relative");
    corrupt(start + 8, (1ull << 32) | 8, "invalid_relative");
    corrupt(jump, slots + 1, "overlapping_relocations");
    corrupt(jump, slots + count * 8 + 7, "overlapping_relocations");
    corrupt(jump + 8, 8, "unsupported_plt_relative");
    corrupt(256 + 24, count * 24 - 1, "invalid_rela");
    corrupt(256 + 56, jump - 24, "overlapping_relocation_tables");
    corrupt(256 + 80, 7, "duplicate_relocation_tag");
    // The virtual range fits before adding the ET_DYN bias, but not after.
    constexpr uint64_t high = (1ull << 47) - 0x100000;
    put(elf, 64 + 56 + 16, high);
    for (size_t i = 0; i <= count; ++i) put(elf, start + i * 24, high + i * 8);
    blocked(files, "address_limit");
    elf = load(root / "compact");

    // Keep a symbol relocation in ordinary RELA ahead of the PLT record.
    put(elf, start + 8, (1ull << 32) | 6);
    put(elf, start + 16, 0);
    LinkOptions options;
    options.providers.push_back({{{}, 0, {}, SymbolKind::function, "work"},
                                 ProviderSource::runtime, 0x70000000});
    auto mixed = build(files, options);
    check(mixed.blockers.empty() && mixed.bindings.size() == 2);
    check(mixed.bindings[0].type == 6 && mixed.bindings[1].type == 7);
    check(mixed.modules.at(0).module.relative.size() == count - 1);
    for (size_t i = 0; i < count; ++i) put(elf, start + i * 24 + 8, (1ull << 32) | 6);
    blocked(files, "invalid_rela");

    elf = load(root / "compact");
    put(elf, 256 + 24, (count - 1) * 24);
    {
        auto small = build(files);
        check(small.blockers.empty() && !small.modules.at(0).module.compact_relative);
        check(small.bindings.size() == count && small.bindings.front().decision == BindingDecision::relative);
    }
    constexpr size_t limit = 1u << 21;
    elf = load(root / "compact-limit");
    blocked(files, "relocation_scan_limit"); // One PLT record over the combined cap.
    put(elf, 256 + 72, 0);
    corrupt(start + (limit - 1) * 24, UINT64_MAX, "invalid_relative");
    put(elf, start + 16, uint64_t(-0x800001));
    {
        auto full = build(files);
        check(full.blockers.empty() && full.bindings.empty());
        const auto& image = full.modules.at(0);
        check(image.module.relative.size() == limit);
        check(image.module.relative.back().value(image.bias) == UINT64_MAX);
    }
    elf = load(root / "compact-main");
    files["child.so"] = load(root / "compact-child");
    auto inventory = count_relocations(elf); // Combined scan one record above the old cap.
    check(inventory.rela.at(8) == limit / 2 && inventory.plt.at(7) == 1);
    blocked(files, "child.so:relocation_scan_limit");
    put(files.at("child.so"), 256 + 24, limit / 2 * 24);
    auto pair = build(files);
    check(pair.blockers.empty() && pair.modules.size() == 2 && pair.bindings.size() == 2);
    check(pair.modules[0].module.relative.size() + pair.modules[1].module.relative.size() == limit);
}

int main(int argc, char** argv) {
    check(argc == 3);
    fs::path fixtures(argv[1]), extra(argv[2]);
    check_tls_module();
    check_compact(extra);
    check_protected(extra);
    check_defined(extra);
    check_got(extra);
    check_pointer(extra);
    check_scoped_link(extra);
    check_typed_calls(extra);
    check_typed_data(extra);
    check_native_profile(extra);
    check_native_placement(extra);
    check_application_library(extra);
    check_scoped_native(extra);
    check_bundled(extra);
    check_offline(extra);
    check_scoped_services(extra);
    check_console_lazy(extra);
    check_console_imports(extra);
    check_calls(extra/"calls");
    check_weak(extra/"calls");
    Files files{{"eboot.bin", load(fixtures/"A/eboot.bin")}};
    auto a = build(files);
    auto memory = apply_plan(files, a);
    check(a.modules.size() == 1 && !a.modules[0].bias && memory.at(0x400008) == 0xcc);
    check(a.initialization == Names{"eboot.bin"} && a.bindings.empty());
    files["eboot.bin"] = load(fixtures/"B/eboot.bin");
    blocked(files, "missing_dependency:libfixture.so");
    files["libfixture.so"] = load(fixtures/"B/libfixture.so");
    auto b = build(files);
    memory = apply_plan(files, b);
    check(b.initialization == Names{"libfixture.so", "eboot.bin"});
    check(b.modules.size() == 2 && b.modules[1].exports.at("fixture_error") == 0x50001252);
    check(memory.at(0x50001252) == 0xb8 && memory.at(0x8012a8 + 17) == 0xcc);
    auto& main = b.modules[0].module;
    check(main.tls && main.tls->filesz == 4 && files.at("eboot.bin").at(main.tls->offset) == 4);
    check(b.bindings.size() == 1 && b.bindings[0].target == 0x8033a8);
    check(b.bindings[0].value == 0x8033b0 && memory.at(0x8033a8) == 0xb0 && memory.at(0x8033b0) == 9);

    // Even a matching SONAME does not authorize an alternate file name.
    auto alias = files;
    for (auto& [path, data] : alias) {
        std::string_view from = "libfixture.so", to = "fixture01.prx";
        auto at = std::search(data.begin(), data.end(), from.begin(), from.end());
        check(at != data.end() && from.size() == to.size());
        std::copy(to.begin(), to.end(), at);
    }
    // Application modules share the exact-name, identity and ambiguity checks.
    Files app{{"eboot.bin", alias.at("eboot.bin")},
              {"Media/Modules/fixture01.sprx", alias.at("libfixture.so")},
              {"Media/Modules/extra/fixture01.prx", alias.at("libfixture.so")}};
    blocked(app, "missing_dependency:fixture01.prx");
    const std::string path = "Media/Modules/fixture01.prx";
    app[path] = files.at("libfixture.so"); // Original SONAME does not match.
    blocked(app, "identity_mismatch:" + path);
    app[path] = alias.at("libfixture.so");
    auto resolved = build(app);
    check(resolved.blockers.empty() && resolved.initialization == Names{path, "eboot.bin"});
    app["sce_module/fixture01.prx"] = app.at(path);
    blocked(app, "ambiguous_dependency");
    app.erase("sce_module/fixture01.prx");
    app.at(path)[16] = 0x18;
    app.at(path)[17] = 0xfe;
    blocked(app, "unsupported_library_type:" + path);
    check(build(app).modules.size() == 1);

    alias["fakelib/fixture01.sprx"] = alias.at("libfixture.so");
    alias.erase("libfixture.so");
    blocked(alias, "identity_mismatch:fakelib/fixture01.sprx");
    auto& opaque = alias.at("fakelib/fixture01.sprx");
    opaque.insert(opaque.begin(), 32, 0);
    blocked(alias, "unsupported_wrapper:fakelib/fixture01.sprx");

    auto broken = files;
    auto& elf = broken.at("eboot.bin");
    auto ph = main.elf_offset + 64;
    // The first LOAD has both file and virtual offsets zero, but the PIE
    // bias cannot satisfy a 16 MiB alignment requirement.
    uint64_t align = 1u << 24;
    std::memcpy(elf.data() + ph + 56 + 48, &align, 8);
    blocked(broken, "misaligned_bias");
    align = 4096;
    std::memcpy(elf.data() + ph + 56 + 48, &align, 8);
    elf[ph + 2*56 + 4] = 7;
    blocked(broken, "unsupported_permissions");
    elf[ph + 2*56 + 4] = 5;
    elf[ph + 4*56 + 4] = 4;
    blocked(broken, "invalid_relative");
    elf[ph + 4*56 + 4] = 6;
    elf[ph + 5*56 + 8] ^= 1;
    blocked(broken, "segment_backing_mismatch");

    files.erase("libfixture.so");
    files["sce_module/libfixture.so"] = load(extra/"libfixture.so");
    files["fakelib/child.so"] = load(extra/"child.so");
    check_legacy(files, extra);
    auto p = build(files);
    memory = apply_plan(files, p);
    check(p.initialization == Names{"fakelib/child.so", "sce_module/libfixture.so", "eboot.bin"});
    auto child = p.modules.at(2);
    auto last = child.module.segments.back();
    check(last.memsz >= last.filesz + 128 && memory.at(child.bias + last.vaddr + last.memsz - 1) == 0);
    check(p.bindings.size() == 5);
    for (auto& r : p.bindings) {
        if (r.symbol == "lazy") check(r.deferred && r.type == 7 && r.reason == "unresolved_symbol");
        else if (r.symbol == "work") {
            check(r.provider == child.name && r.value == child.exports.at("work"));
            check_word(memory, r.target, child.exports.at("work"));
        } else if (r.symbol == "service") {
            check(r.provider == "runtime" && r.value == 0x12340003);
            check(r.selected && r.selected->source == ProviderSource::runtime);
            check(r.selected->identity.kind == SymbolKind::function && r.selected->address == 0x12340000);
            check_word(memory, r.target, 0x12340003);
        } else check(r.type == 8);
    }
    auto inventory = files;
    auto& library = inventory.at("sce_module/libfixture.so");
    library[7] = 9;
    library[16] = 0x18;
    library[17] = 0xfe;
    blocked(inventory, "unsupported_library_type:sce_module/libfixture.so");
    auto report = build(inventory);
    check(report.modules.size() == 1);
    const auto& candidate = report.modules.front().module.candidates.at(0);
    check(candidate.abi == 9 && candidate.soname == "libfixture.so" && candidate.exports == 1);
    check(candidate.dependencies == Names{"child.so"});
    inventory.at("eboot.bin") = library;
    blocked(inventory, "unsupported_elf");

    auto& nested = files["fakelib/child.so"];
    nested[8] ^= 1;
    blocked(files, "abi_mismatch:fakelib/child.so");
    nested[8] ^= 1;
    files["child.so"] = nested;
    blocked(files, "ambiguous_dependency");
    files.erase("child.so");

    // Locate both linker-produced RELA records independently of the loader.
    auto& rels = child.module.relocations;
    check(rels.size() == 2);
    std::vector<Bytes::iterator> entries;
    for (size_t i = 0; i < rels.size(); ++i) {
        uint64_t info = (uint64_t(rels[i].symbol) << 32) | rels[i].type;
        uint64_t words[] = {rels[i].vaddr, info, uint64_t(rels[i].addend)};
        auto raw = reinterpret_cast<const uint8_t*>(words);
        auto it = std::search(nested.begin(), nested.end(), raw, raw + sizeof words);
        check(it != nested.end());
        entries.push_back(it);
    }
    auto target = rels[0].vaddr + 1;
    std::memcpy(&*entries[1], &target, sizeof target);
    blocked(files, "overlapping_relocations");
    target = UINT64_MAX;
    std::memcpy(&*entries[1], &target, sizeof target);
    blocked(files, "relocation_target_overflow");
    std::memcpy(&*entries[1], &rels[1].vaddr, sizeof target);
    entries[0][8] = 42;
    entries[1][8] = 11;
    blocked(files, "fakelib/child.so:unsupported_relocation:42:");
}
