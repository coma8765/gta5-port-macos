#include "gpu/indexed_compute_buffers.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed compute buffers mismatch");
}

constexpr Word header = 0x20000, code = 0x21000, eud = 0x30000;
constexpr Word ro = 0x40000, rw = 0x41000, extended = 0x42000, output = 0x43000, cb = 0x44000;
using Sharp = std::array<Word,4>;
constexpr Sharp direct_read{ro, 4u<<16, 8, 0x14204};
constexpr Sharp direct_write{rw, 2u<<16, 8, 0xb204};
constexpr Sharp table_read{extended, 2u<<16, 8, 0xb004};
constexpr Sharp table_write{output, 4u<<16, 4, 0x14004};
constexpr Sharp constant{cb, 16u<<16, 2, 0x4dfac};

struct Fixture {
    SubmissionCapture c{};
    std::vector<IndexedComputeAccess> accesses{
        IndexedComputeAccess{table_write,true,true}, IndexedComputeAccess{direct_read,true,false},
        IndexedComputeAccess{constant,true,false}, IndexedComputeAccess{direct_write,false,true},
        IndexedComputeAccess{table_read,true,false}};

    Fixture() {
        Resource h{header,std::vector<uint8_t>(256)};
        auto put = [&](size_t pos, auto value) { std::memcpy(h.bytes.data()+pos,&value,sizeof(value)); };
        put(0,0x34333231u); put(4,0x18u); put(8,header+112); put(16,code);
        put(32,header+96); put(64,256u); put(68,32u); put(92,2u);
        put(96,0x20cu); put(100,code>>8); put(104,0x20du);
        // Direct and extended V#s in both the read-only and RW Sharp tables.
        put(112,header+168); put(120,header+192); put(128,header+196); put(144,header+200);
        put(152,uint16_t{12}); put(156,uint16_t{11}); put(158,uint16_t{2});
        put(160,uint16_t{2}); put(164,uint16_t{1}); put(178,uint16_t{8});
        put(192,uint16_t{0x8000}); put(194,uint16_t{0x8020});
        put(196,uint16_t{0x8004}); put(198,uint16_t{0x8024}); put(200,uint16_t{0x8028});
        c.resources.push_back(std::move(h));
        c.resources.push_back({code,std::vector<uint8_t>(32)});
        const std::array table{table_read,table_write,constant};
        Resource data{eud,std::vector<uint8_t>(sizeof(table))};
        std::memcpy(data.bytes.data(),table.data(),sizeof(table));
        c.resources.push_back(std::move(data));
        for (const auto& a : accesses) {
            const auto& d = a.descriptor;
            c.resources.push_back({d[0],std::vector<uint8_t>((d[1]>>16)*d[2],0x33)});
        }
        c.commands.address = 0x10000;
        auto& w = c.commands.words;
        w = {0xc0027600,0x20c,code>>8,0, 0xc0017600,0x213,10u<<1, 0xc00a7600,0x240};
        for (auto d : {direct_read,direct_write}) w.insert(w.end(),d.begin(),d.end());
        w.insert(w.end(),{eud,0, 0xc0031500,1,1,1,0x41});
    }

    std::vector<uint8_t>& data(Word address) {
        return std::ranges::find(c.resources,address,&Resource::address)->bytes;
    }

    void table_output(Sharp d) {
        accesses[0].descriptor = d;
        std::memcpy(data(eud).data()+16,d.data(),16);
    }
    IndexedComputeBuffers resolve(const SubmissionCapture& current, bool mixed = false) const {
        std::vector<Snapshot> memory;
        for (const auto& r : current.resources) memory.push_back({r.address,r.bytes});
        const auto queue = CommandReducer{}.reduce_indexed({c.commands.words,memory},c.commands.address);
        return resolve_indexed_compute_buffers(c,std::get<GridStep>(queue.steps.at(0)),memory,accesses,mixed);
    }
};

void reject(std::string_view reason, auto change) {
    Fixture f;
    change(f);
    const auto before = f.c;
    try { (void)f.resolve(f.c); }
    catch (const Error& e) { check(reason == e.reason && f.c == before); return; }
    throw std::runtime_error("unverified compute buffers accepted");
}

void mixed_buffers() {
    Fixture f;
    auto& h = f.data(header);
    auto put = [&](size_t pos, auto value) { std::memcpy(h.data()+pos,&value,sizeof(value)); };
    put(136,Address(header+202));
    put(152,uint16_t{100});
    put(160,uint16_t{1});
    put(162,uint16_t{1});
    put(178,uint16_t{12});
    put(192,uint16_t{0});      // direct sampled image
    put(194,uint16_t{0x8060}); // buffer at EUD word 64
    put(196,uint16_t{32});     // extended storage image
    put(200,uint16_t{0x8008}); // direct constant buffer
    put(202,uint16_t{0x8068}); // extended sampler
    auto& table = f.data(eud);
    table.resize(400);
    std::memcpy(table.data()+64*4,table_read.data(),16);
    std::memcpy(table.data()+72*4,table_write.data(),16);
    auto& w = f.c.commands.words;
    w[6] = 14u<<1;
    w[7] = 0xc00e7600;
    w.insert(w.begin()+17,constant.begin(),constant.end());
    f.accesses = {{table_read,true,false},{constant,true,false,true}};
    auto denied = [&](const SubmissionCapture& current, std::string_view reason, bool mixed = true) {
        try { (void)f.resolve(current,mixed); }
        catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("unproven mixed buffer accepted");
    };
    denied(f.c,"invalid_indexed_compute_layout",false);
    const auto result = f.resolve(f.c,true);
    check(result.eud.address == eud && result.eud.bytes == 400 &&
          result.buffers.size() == 2 && result.reads.size() == 2 && result.writes.empty() &&
          result.buffers[0].address == extended && result.buffers[1].address == cb);

    // Reflected normalized constants must still match the original typed V#.
    f.accesses[1].descriptor[3] = 0;
    denied(f.c,"unverified_indexed_compute_descriptor");
    f.accesses[1].descriptor = constant;
    auto current = f.c;
    for (auto& r : current.resources) if (r.address == cb) r.bytes.back() ^= 1;
    denied(current,"changed_indexed_compute_constant");
    current = f.c;
    for (auto& r : current.resources) if (r.address == eud) r.bytes.back() ^= 1;
    denied(current,"changed_indexed_compute_table");

    // V#-shaped words in an image, sampler or undeclared EUD slot do not
    // establish a buffer binding. A read-only declaration cannot write.
    f.accesses[0].written = true;
    denied(f.c,"unverified_indexed_compute_descriptor");
    f.accesses[0].written = false;
    std::memcpy(table.data()+96*4,direct_write.data(),16);
    for (auto d : {direct_read,table_write,direct_write}) {
        f.accesses[0].descriptor = d;
        denied(f.c,"unverified_indexed_compute_descriptor");
    }
    f.accesses[0].descriptor = table_read;
    put(202,uint16_t{0x8010}); // direct sampler beyond the SH user span
    denied(f.c,"invalid_indexed_compute_users");
}
}

int main() {
    mixed_buffers();
    // A direct-only compute header uses the absent pointer sentinel.
    Fixture direct;
    auto& h = direct.data(header);
    auto put16 = [&](size_t at, uint16_t value) { std::memcpy(h.data()+at,&value,2); };
    put16(152,0); put16(178,0xffff);
    put16(158,1); put16(160,1); put16(164,0);
    direct.accesses = {direct.accesses[1],direct.accesses[3]};
    const auto resolved = direct.resolve(direct.c);
    check(!resolved.eud.bytes && resolved.writes.size()==1 && resolved.writes[0].address==rw);
    put16(178,0);
    check(!indexed_compute_layout(header,h));
    put16(178,0xffff);
    put16(196,4); // Eight words, disjoint from the first buffer.
    const auto image = indexed_compute_layout(header,h);
    check(image && image->direct_rw_images == std::vector<Word>{4} && image->direct_rw_buffers.empty());
    put16(196,6); // Disjoint but not aligned to a direct scan slot.
    check(!indexed_compute_layout(header,h));
    put16(196,2);
    check(!indexed_compute_layout(header,h));

    // Capturing a mixed table does not authorize storage image execution.
    put16(152,16); put16(178,12);
    put16(192,0); put16(196,32); put16(200,0x802c);
    put16(164,1); put16(162,1);
    const Address samplers = header + 202;
    std::memcpy(h.data()+136,&samplers,8);
    put16(202,0x8028);
    const auto mixed = captured_compute_layout(header,h);
    check(mixed && mixed->direct_images == std::vector<Word>{0} &&
          mixed->rw_images == std::vector<Word>{0} && mixed->rw_buffers.empty() &&
          mixed->samplers == std::vector<Word>{8} && mixed->buffers == std::vector<Word>{12});
    check(!indexed_compute_layout(header,h));
    put16(202,0x8026);
    check(!captured_compute_layout(header,h)); // overlaps storage image
    put16(202,0x8028);
    put16(152,15);
    check(!captured_compute_layout(header,h)); // truncated final buffer
    put16(152,16); put16(178,4);
    check(!captured_compute_layout(header,h)); // EUD pointer overlaps direct image

    Fixture shared;
    auto& table = shared.data(eud);
    auto& lane = shared.accesses[2].descriptor;
    lane[0] = eud-4;
    lane[2] = 1;
    std::memcpy(table.data()+32,lane.data(),16);
    table.insert(table.begin(),4,0);
    shared.c.resources[2].address = eud-4;
    const auto shared_view = shared.resolve(shared.c);
    check(shared_view.buffers[2].bytes.size()==16 && shared_view.eud.address==eud);

    Fixture f;
    auto current = f.c;
    const auto layout = indexed_compute_layout(header,f.data(header));
    check(layout && layout->direct_rw_buffers == std::vector<Word>{4} &&
          layout->rw_buffers == std::vector<Word>{4});
    auto pixel = f.data(header);
    pixel[90] = 1;
    check(!indexed_pixel_layout(header,pixel));
    // An acquired previous pass may replace input or output data, never the
    // program or descriptor table. Unwritten bytes use the current version.
    for (auto& r : current.resources) if (r.address == ro || r.address == output) r.bytes[0] = 42;
    f.accesses[1].specialized = true;
    bool stale = false;
    try { (void)f.resolve(current); }
    catch (const Error& e) { stale = std::string_view(e.reason) == "changed_indexed_compute_constant"; }
    check(stale);
    f.accesses[1].specialized = false;
    const auto result = f.resolve(current);
    check(result.eud.address == eud && result.eud.bytes == 48 && result.buffers.size() == 5);
    check(result.buffers[0].bytes[0] == 42 && result.buffers[1].bytes[0] == 42 &&
          result.buffers[3].stride == 2 && result.buffers[3].records == 8);
    check(result.reads.size() == 4 && result.reads[0].address == output &&
          result.reads[1].address == ro && result.reads[2].address == cb &&
          result.reads[3].address == extended && result.reads[3].bytes == 16);
    check(result.writes.size() == 2 && result.writes[0].address == output &&
          result.writes[1].address == rw && result.writes[0].bytes == 16);
    for (auto& r : current.resources) if (r.address == header || r.address == code || r.address == eud) {
        r.bytes.back() ^= 1;
        bool rejected = false;
        try { (void)f.resolve(current); }
        catch (const Error& e) {
            rejected = std::string_view(e.reason) ==
                (r.address == eud ? "changed_indexed_compute_table" : "changed_indexed_shader");
        }
        check(rejected);
        r.bytes.back() ^= 1;
    }
    for (size_t i : {1,2,4})
        reject("unverified_indexed_compute_descriptor",[&](auto& x) { x.accesses[i].written = true; });
    for (size_t i = 0; i < 4; ++i)
        reject("unverified_indexed_compute_descriptor",[&](auto& x) { x.accesses[0].descriptor[i] ^= 1; });
    reject("invalid_indexed_compute_users",[](auto& x) { x.c.commands.words[6] = 9u<<1; });
    reject("invalid_indexed_compute_pointer",[](auto& x) { x.c.commands.words[17] += 2; });
    reject("missing_range",[](auto& x) { x.data(eud).pop_back(); });
    reject("missing_range",[](auto& x) { x.data(extended).pop_back(); });
    reject("indexed_write_extent_mismatch",[](auto& x) { x.data(output).push_back(0); });
    reject("indexed_write_extent_mismatch",[](auto& x) { x.data(rw).pop_back(); });
    reject("ambiguous_indexed_compute_descriptor",[](auto& x) { x.table_output(direct_write); });
    reject("indexed_compute_buffer_alias",[](auto& x) { x.table_output({eud,4u<<16,12,0x14204}); });
    reject("indexed_compute_buffer_alias",[](auto& x) { x.table_output({code,4u<<16,8,0x14204}); });
    reject("indexed_compute_buffer_alias",[](auto& x) { x.table_output({ro,4u<<16,8,0x14004}); });
    reject("indexed_compute_buffer_alias",[](auto& x) { x.table_output({rw,4u<<16,4,0x14204}); });
    reject("invalid_indexed_compute_buffer",[](auto& x) { x.table_output({output,4u<<16,4,0}); });
    reject("invalid_indexed_compute_buffer",[](auto& x) { x.table_output({output,4u<<16,4,0xb204}); });
    reject("invalid_indexed_compute_buffer",[](auto& x) { x.table_output({output,4u<<16,0,0x14204}); });
    reject("invalid_indexed_compute_buffer",[](auto& x) { x.table_output({output,4u<<16,UINT32_MAX,0x14204}); });
}
