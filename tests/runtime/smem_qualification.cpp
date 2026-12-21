// Offline evidence only. A serialized submission grants no live read authority.
#include "runtime/smem_plan.hpp"
#include "../gpu/mixed_sequence.hpp"

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <string_view>
#include <utility>
#include <iostream>
#include <sstream>
#include <set>
#include <stdexcept>

namespace {
using namespace ps5::gpu;
using ps5::runtime::smem::Plan;

void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

Plan reads(const SubmissionCapture& capture, bool direct = false) {
    validate_submission(capture);
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                    capture.commands.address, FramePolicy::generic);
    if (direct) return ps5::runtime::smem::roots(capture, frame);
    return ps5::runtime::smem::plan(capture, frame);
}

// The file validator already requires disjoint resources. Each request
// must fit one actual snapshot, not a concatenation of unrelated neighbors.
std::size_t owners(const SubmissionCapture& capture, const Plan& plan) {
    std::set<Address> roots;
    for (auto [address, bytes, root] : plan) {
        const auto it = std::ranges::find_if(capture.resources, [&](const Resource& r) {
            return (!root || root == r.address) && bytes && bytes <= r.bytes.size() && address >= r.address &&
                   address - r.address <= r.bytes.size() - bytes;
        });
        require(it != capture.resources.end(), "unbacked scalar read");
        roots.insert(it->address);
    }
    return roots.size();
}

void required(const SubmissionCapture&, const Plan&, std::istream&);

void controls() {
    using namespace mixed_sequence;
    auto c = fixture(false, 1, false, true);
    c.commands.words.resize(8); // Generated reset and flip prefix only.
    std::erase_if(c.resources, [](const Resource& r) {
        return r.address >= 0x40000 && r.address < 0x50000;
    });
    Plan expected;
    Word ordinal = 0;
    auto append = [&](Word size, std::initializer_list<std::pair<Word, Word>> loads) {
        const Address pc = 0x500000000ULL + 0x20000 * ++ordinal;
        const Address root = 0x600000000ULL + 0x1000 * ordinal;
        Words shader;
        for (auto [offset, width] : loads) {
            // s_load_dwordx4/x8 s[32:...], s[20:21], immediate
            const Word op = width == 32 ? 3 : 2;
            shader.insert(shader.end(), {(0x3du << 26) | (op << 18) | (32u << 6) | 10u,
                                         (125u << 25) | offset});
            shader.push_back(0xbf8cc07fu); // s_waitcnt lgkmcnt(0) before reusing s32
            expected.push_back({root + offset, width, root});
        }
        shader.push_back(0xbf810000);
        program(c, pc, shader);
        draw(c, ordinal, pc, 0, 1);
        auto& w = c.commands.words;
        w.insert(w.end()-3, {0xc0017600, 0x0b, 22u << 1, 0xc0067600, 0x1c, 0, 0, 0, 0,
                            Word(root), Word(root >> 32)});
        c.resources.push_back(bytes(root, Words(size / 4, ordinal)));
    };
    append(32, {{0,16},{16,16}});
    append(48, {{32,16},{0,32},{32,16}});
    append(64, {{0,32},{48,16},{32,16}});
    append(128, {{112,16},{64,32},{0,32},{96,16},{32,32}});
    const auto saved = encode_submission(c);
    auto restored = decode_submission(saved);
    require(restored == c, "resource identity changed on round trip");
    const auto plan = reads(restored);
    require(reads(restored, true) == expected, "wrong first pass");
    require(plan == expected, "wrong draw order, address, width or multiplicity");
    require(owners(restored, plan) == 4, "wrong number of backing snapshots");
    require(restored == c, "planner changed the submission");
    const auto inventory = std::to_string(restored.resources.size() - 1) + " 128";
    std::istringstream complete(inventory);
    required(restored, plan, complete);
    auto partial = plan;
    partial.pop_back();
    bool rejected = false;
    try {
        std::istringstream gap(inventory);
        required(restored, partial, gap);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected, "accepted missing interior bytes");
    // Keep a valid PS5S but split one dword across two resources.
    auto& tail = restored.resources.back();
    auto last = tail.bytes.back();
    tail.bytes.pop_back();
    restored.resources.push_back({tail.address + tail.bytes.size(), {last}});
    validate_submission(restored);
    try {
        (void)owners(restored, plan);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("accepted a read crossing resource identities");
}

// A separate trusted inventory names required roots by zero-based resource
// index and exact byte count. Only reads in this capture can cover them.
void required(const SubmissionCapture& c, const Plan& plan, std::istream& input) {
    std::set<std::size_t> indices;
    while (input >> std::ws && !input.eof()) {
        std::size_t index, size;
        require(bool(input >> index >> size) && index < c.resources.size() &&
                indices.insert(index).second, "invalid expected root");
        const auto& r = c.resources[index];
        require(size && size == r.bytes.size(), "wrong resource extent");
        std::vector<bool> covered(size);
        for (auto [address, bytes, root] : plan) {
            if (root != r.address || address < r.address || address - r.address >= size) continue;
            const auto start = address - r.address;
            require(bytes <= size - start, "cross-resource request");
            std::fill_n(covered.begin() + start, bytes, true);
        }
        require(std::ranges::find(covered, false) == covered.end(), "missing required scalar bytes");
    }
    require(input.eof() && !input.bad() && !indices.empty(), "invalid expected inventory");
}

void qualify(const char* path, const char* inventory = nullptr) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    require(size > 0 && size <= std::streamoff(max_submission_bytes), "invalid submission size");
    std::vector<uint8_t> bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    require(bool(file.read(reinterpret_cast<char*>(bytes.data()), bytes.size())), "short submission");
    const auto c = decode_submission(bytes);
    require(c.origin == Origin::live, "expected archived live submission");
    const auto direct = reads(c, true);
    owners(c, direct);
    if (inventory) {
        std::ifstream input(inventory);
        required(c, direct, input);
    }
    const auto plan = reads(c);
    const auto count = owners(c, plan);
    auto tagged = plan;
    std::erase_if(tagged, [](const auto& r) { return !r.root; });
    require(tagged == direct, "direct reads changed between passes");
    require(encode_submission(c) == bytes, "submission changed");
    std::cout << (inventory ? "checked " : "inventory ") << "sequence=" << c.sequence << " resources=" << c.resources.size()
              << " reads=" << plan.size() << " roots=" << count << '\n';
}
}

int main(int argc, char** argv) try {
    controls();
    if (argc > 1 && std::string_view(argv[1]) == "--require") {
        require(argc == 4, "usage: --require expected.txt frame.ps5s");
        qualify(argv[3], argv[2]);
    } else {
        for (int i = 1; i < argc; ++i) qualify(argv[i]);
    }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
