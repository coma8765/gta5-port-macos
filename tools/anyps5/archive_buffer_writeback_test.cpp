#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("buffer output mismatch at " + std::to_string(at.line()));
}

// CPU translation only. The output is never issued or read back.
int main() {
    constexpr Address base = 0x70000;
    SubmissionCapture capture{};
    capture.origin = Origin::generated;
    capture.resources = {{base-4,{1,2,3,4}}, {base+4,{5,6,7,8}}};
    for (Word op : {0xe0102000u,0xe0c82000u,0xe0c86000u}) {
        const bool store = op == 0xe0102000u;
        const PixelWriteback output(capture,base,store ? OutputKind::buffer : OutputKind::counter);
        std::vector<Word> code{0x7e000281,0x7e080280,op,0x80010004,0xbf8c3f70,
                               0xf800180f,0,0xbf810000};
        std::array<Word,8> bank{base,4<<16,1,0x1014fac,base,4<<16,1,0x1014fac};
        auto get = [&](unsigned reg) -> std::optional<Word> {
            if (reg == 0x2c0b) return 8u<<1;
            if (reg >= 0x2c0c && reg < 0x2c14) return bank[reg-0x2c0c];
            return {};
        };
        PixelRequest request;
        request.linked = true;
        request.formats = 9;
        auto plan = [&](std::span<const Snapshot> memory) {
            request.resources(get,memory);
            return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request,&output).source;
        };
        std::array<uint8_t,4> a{}, b{};
        std::array<Snapshot,2> reads{{{base-4,a},{base+4,b}}};
        const auto original = plan(reads);
        check(original.contains(store ? "destination[0]" : "atomic_fetch_add_explicit"));
        std::swap(reads[0],reads[1]);
        check(plan(reads) == original);
        // Each partial intersection must reject in either order. Use
        // byte equality as an independent oracle for these small ranges.
        auto invalid = [&](std::string_view reason) {
            try { plan(reads); }
            catch (const Error& error) {
                check(std::string_view(error.reason) == reason);
                return;
            }
            throw std::runtime_error("accepted invalid rebound range");
        };
        for (Address start = base-4; start <= base+4; ++start) {
            bool overlap = false;
            for (unsigned i = 0; i < 4; ++i)
                for (unsigned j = 0; j < 4; ++j)
                    overlap |= start+i == base+j;
            reads = {{{start,b},{base+16,a}}};
            for (unsigned order = 0; order < 2; ++order) {
                if (overlap) invalid("output_alias");
                else check(plan(reads) == original);
                std::swap(reads[0],reads[1]);
            }
        }
        reads[0].address = UINT64_MAX-1;
        invalid("range_overflow");
        reads[0].address = base-4;
        check(plan(reads) == original);

        auto rejected = [&](std::string_view reason) {
            try { plan(reads); }
            catch (const std::runtime_error& error) {
                check(std::string_view(error.what()) == reason);
                return;
            }
            throw std::runtime_error("accepted stale or repeated output");
        };
        // The unselected group is still valid. Rebinding the selected
        // group to a different, disjoint address must not change ownership.
        bank[4] += 8;
        rejected("buffer binding mismatch");
        bank[4] = base;
        check(plan(reads) == original);
        // A full wait does not authorize another writer, even through
        // another group or with a different operation on the same DWORD.
        code.insert(code.begin()+5,{store ? 0xe0c82000u : 0xe0102000u,0x80000004});
        rejected("unsupported output program");
    }
}
