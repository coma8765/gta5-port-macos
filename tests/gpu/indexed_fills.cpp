#include "../../experiments/gpu/indexed_execution.hpp"
#include "../../experiments/gpu/indexed_htile_fill.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed fill mismatch");
}

constexpr Word ah = 0x20000, ac = 0x21000, bh = 0x30000, bc = 0x31000;
constexpr Word dst0 = 0x40000, dst1 = 0x50000, cb0 = 0x60000, cb1 = 0x70000;
constexpr Word size = 1024;

// Synthetic registered compute programs with the same instruction builders
// as the scalar and vector broadcasts in scoped_indexed_compute.cpp.
void shader(SubmissionCapture& c, Word header, Word entry, bool vector) {
    Resource h{header,std::vector<uint8_t>(size)};
    auto put = [&](size_t offset, Word value){ std::memcpy(h.bytes.data()+offset,&value,4); };
    put(0,0x34333231); put(4,0x18); put(16,entry); put(32,header+96);
    put(64,size); put(68,size); put(92,2);
    put(96,0x20c); put(100,entry>>8); put(104,0x20d);
    c.resources.push_back(std::move(h));
    const Word index = vector ? 4 : 0, scalar = vector ? 12 : 106, data = vector ? 0 : 1;
    std::vector<Word> code{
        0xd7460000u | index, 8u | (134u<<9) | (256u<<18),
        0xf4200002u | (scalar<<6) | (vector ? 2u<<18 : 0u), 0xfa000000u, 0xbf8cc07fu};
    for (Word i=0; i<(vector ? 4u : 1u); ++i)
        code.push_back(0x7e000200u | ((data+i)<<17) | (scalar+i));
    code.insert(code.end(),{vector ? 0xe01c2000u : 0xe0102000u,
                            0x80000000u | (data<<8) | index,0xbf810000u});
    Resource r{entry,std::vector<uint8_t>(size)};
    std::memcpy(r.bytes.data(),code.data(),code.size()*4);
    c.resources.push_back(std::move(r));
}

SubmissionCapture fixture() {
    SubmissionCapture c{};
    c.commands.address = 0x10000;
    c.commands.words = {
        0xc0067600,0x204,0,0,0,64,1,1,
        0xc0027600,0x20c,ac>>8,0, 0xc0027600,0x212,0x402c0040,0x90,
        0xc0087600,0x240,dst0,4<<16,256,0x14204,cb0,16<<16,1,0x4dfac,
        0xc0031500,4,1,1,0x41,
        0xc0027600,0x20c,bc>>8,0, 0xc0027600,0x212,0x402c0081,0x90,
        0xc0087600,0x240,dst1,16<<16,64,0x14204,cb1,16<<16,1,0x4dfac,
        0xc0031500,1,1,1,0x41
    };
    shader(c,ah,ac,false);
    shader(c,bh,bc,true);
    c.resources.push_back({dst0,std::vector<uint8_t>(size,0xaa)});
    c.resources.push_back({dst1,std::vector<uint8_t>(size,0xbb)});
    c.resources.push_back({cb0,{1,2,3,4}});
    c.resources.push_back({cb1,{5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20}});
    return c;
}

void visit(const SubmissionCapture& c, auto&& test) {
    const auto before = c;
    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address,r.bytes});
    auto q = CommandReducer{}.reduce_indexed({c.commands.words,memory},c.commands.address);
    test(std::get<GridStep>(q.steps.front()),std::get<GridStep>(q.steps.back()),memory);
    check(c==before);
}

void rejects(std::string_view reason, auto action) {
    try { action(); }
    catch (const Error& e) { check(e.reason==reason); return; }
    throw std::runtime_error("indexed fill should reject");
}

void bad(std::string_view reason, auto mutate) {
    auto c = fixture();
    mutate(c);
    visit(c,[&](auto& a, auto& b, auto& memory) {
        rejects(reason,[&]{ indexed_fills(c,a,b,memory); });
        rejects(reason,[&]{ indexed_fill_extents(c,a,b,memory); });
    });
}
}

void queue_pair(bool acquire) {
    auto c = fixture();
    auto& w = c.commands.words;
    if (acquire) w.insert(w.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    w.insert(w.end(),{0xc0002f00,1,0xc0012600,0x80000,0,0xc0001300,6,
                      0xc0017a00,0x20000243,0x400,0xc0033500,6,0,6,0});
    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address,r.bytes});
    auto q = CommandReducer{}.reduce_indexed({w,memory},c.commands.address);
    auto run = [&] {
        return execute_indexed_passes(c,q,[&](auto batch,auto current) -> IndexedPassResult {
            check(acquire && batch.size()==1 && batch.front().ordinal==0);
            const auto first = resource_range(dst0,size,current);
            const auto second = resource_range(dst1,size,current);
            check(first[0]==1 && first.back()==4 && second[0]==5 && second[4]==0xbb && second[16]==5);
            return {{{dst0,{first.begin(),first.end()}}},1,1};
        });
    };
    if (!acquire) rejects("missing_indexed_acquire",run);
    else {
        const auto result = run();
        check(result.grids==2 && result.writes.size()==2);
        q.steps.erase(q.steps.begin()+1);
        rejects("invalid_indexed_fill_pair",run);
    }
    check(c.resources[4].bytes.front()==0xaa && c.resources[5].bytes.front()==0xbb);
}

void htile_producer() {
    auto c = fixture();
    constexpr Word records = 8192, bytes = records*4;
    c.commands.words.resize(31);
    c.commands.words[20] = records;
    c.commands.words[27] = records/64;
    c.resources[4].bytes.resize(bytes,0xaa);
    c.resources[6].bytes.assign(16,0);
    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address,r.bytes});
    const auto q = CommandReducer{}.reduce_indexed({c.commands.words,memory},c.commands.address);
    const IndexedComputeAccess read{{cb0,16u<<16,1,0x4dfac},true,false,true};
    const IndexedComputeAccess write{{dst0,4u<<16,records,0x14204},false,true};
    const std::vector<IndexedGridProof> proofs{{26,{read,write},{},{},c.commands.address}};
    const std::vector<Resource> committed{{dst0,std::vector<uint8_t>(bytes)}};
    const auto result = indexed_htile_fill(c,q,committed,proofs);
    check(result && result->address==dst0 && result->bytes==bytes);
    auto reject = [&](auto mutate) {
        auto capture=c;
        auto queue=q;
        auto writes=committed;
        auto proof=proofs;
        mutate(capture,queue,writes,proof);
        check(!indexed_htile_fill(capture,queue,writes,proof));
    };
    reject([](auto& c,auto&,auto&,auto&){c.resources[6].bytes[0]=1;});
    reject([](auto& c,auto&,auto&,auto&){c.resources[1].bytes[0]^=1;});
    reject([](auto& c,auto&,auto&,auto&){--c.commands.words[27];});
    reject([](auto&,auto&,auto& w,auto&){w.front().bytes.back()=1;});
    reject([](auto&,auto&,auto& w,auto&){w.front().bytes.pop_back();});
    reject([](auto&,auto&,auto& w,auto&){w.clear();});
    for (auto address : {cb0,ac,ah,dst0+4})
        reject([&](auto&,auto&,auto& w,auto&){w.push_back({address,{0,0,0,0}});});
    reject([](auto&,auto&,auto&,auto& p){p.clear();});
    reject([](auto&,auto&,auto&,auto& p){++p.front().segment;});
    reject([](auto&,auto&,auto&,auto& p){++p.front().offset;});
    reject([](auto&,auto&,auto&,auto& p){p.front().accesses[0].written=true;});
    reject([](auto&,auto&,auto&,auto& p){p.front().accesses[1].descriptor[2]++;});
    reject([](auto&,auto& q,auto&,auto&){q.steps.push_back(IndexedDrawStep{});});
    reject([](auto&,auto& q,auto&,auto&){q.steps.push_back(SyncStep{SyncStep::release,31,8,dst0});});
    reject([](auto&,auto& q,auto&,auto& p){
        auto later = std::get<GridStep>(q.steps.front());
        later.offset = 31;
        q.steps.push_back(later);
        auto duplicate = p.front();
        duplicate.offset = 31;
        p.push_back(duplicate);
    });
}

void inline_producer() {
    using indexed_fills_detail::inline_fill_word;
    auto make = [](Word src, Word literal = 0) {
        auto c = fixture();
        auto& w = c.commands.words;
        w.resize(22);
        w[14] = 0x402c0000;
        w[15] = 0x88;
        w[16] = 0xc0047600;
        w.insert(w.end(),{0xc0031500,4,1,1,0x41});
        std::vector<Word> code{0xd7460000, 4u | (134u<<9) | (256u<<18),
                               0x7e000200u | (1u<<17) | src};
        if (src == 255) code.push_back(literal);
        code.insert(code.end(),{0xe0102000, (128u<<24) | (1u<<8), 0xbf810000});
        auto& bytes = c.resources[1].bytes;
        bytes.assign(size,0);
        std::memcpy(bytes.data(),code.data(),code.size()*4);
        return c;
    };
    for (Word src : {128u,192u,193u,208u,255u}) {
        const auto c = make(src,0xabababab);
        visit(c,[&](auto& grid,auto&,auto& memory) {
            const Word expected = src==255 ? 0xabababab : src<=192 ? src-128 : 192u-src;
            check(inline_fill_word(c,grid,memory)==expected);
            const BufferRange backing{dst0,size};
            IndexedGridProof proof{grid.offset,{{indexed_cmask_descriptor(grid,backing),false,true}},
                                   {},{},c.commands.address};
            auto resolve = [&] { return indexed_metadata_fill(c,grid,proof,memory,backing); };
            const auto metadata = resolve();
            check(metadata && metadata->value == expected && !metadata->constants.bytes);
            ++proof.segment;
            check(!resolve());
            --proof.segment;
            ++proof.offset;
            check(!resolve());
            --proof.offset;
            proof.accesses.front().read = true;
            check(!resolve());
            auto stale = c.resources[1].bytes;
            stale[8] ^= 1;
            memory[1].data = stale;
            rejects("changed_indexed_fill_program",[&]{inline_fill_word(c,grid,memory);});
        });
    }
    auto reject = [&](std::string_view reason, auto mutate) {
        auto c = make(128);
        mutate(c);
        visit(c,[&](auto& grid,auto&,auto& memory) {
            rejects(reason,[&]{inline_fill_word(c,grid,memory);});
        });
    };
    reject("invalid_indexed_fill_origin",[](auto& c){ c.commands.words[2]=1; });
    reject("unsupported_indexed_fill_layout",[](auto& c){ c.commands.words[15]=0x90; });
    reject("invalid_indexed_fill_buffer",[](auto& c){ c.commands.words[19]=8<<16; });
    reject("invalid_indexed_fill_buffer",[](auto& c){ c.commands.words[20]--; });
    reject("invalid_indexed_fill_buffer",[](auto& c){ c.commands.words[21]^=1; });
    reject("invalid_indexed_fill_extent",[](auto& c){ c.resources[4].bytes.push_back(0); });
    reject("indexed_fill_read_alias",[](auto& c){ c.commands.words[18]=ac; });
    for (size_t i : {0u,4u,8u,12u,16u,20u})
        reject("unsupported_indexed_fill_kernel",[&](auto& c){
            c.resources[1].bytes[i] ^= i==8 ? 0x80 : 1;
        });
}

int main() {
    inline_producer();
    htile_producer();
    queue_pair(true);
    queue_pair(false);
    const auto c = fixture();
    visit(c,[&](auto& a, auto& b, auto& memory) {
        auto extents = indexed_fill_extents(c,a,b,memory);
        check(extents[0].address==dst0 && extents[1].address==dst1 &&
              extents[0].bytes==size && extents[1].bytes==size);
        std::vector<uint8_t> prior(size,0x72), value{23,45,67,89};
        memory[5].data = prior;
        memory[6].data = value;
        const auto staged = indexed_fills(c,a,b,memory);
        check(staged[0].address==dst0 && staged[1].address==dst1 &&
              staged[0].bytes.size()==size && staged[1].bytes.size()==size);
        for (Word i=0; i<size; ++i) {
            check(staged[0].bytes[i]==value[i%4]);
            check(staged[1].bytes[i]==(i%16<4 ? 5+i%16 : 0x72));
            check(prior[i]==0x72);
        }
        rejects("invalid_indexed_fill_pair",[&]{ indexed_fills(c,b,a,memory); });
        for (size_t slot=0; slot<4; ++slot) {
            auto stale = c.resources[slot].bytes;
            stale.back() ^= 1;
            memory[slot].data = stale;
            rejects("changed_indexed_fill_program",[&]{ indexed_fills(c,a,b,memory); });
            rejects("changed_indexed_fill_program",[&]{ indexed_fill_extents(c,a,b,memory); });
            memory[slot].data = c.resources[slot].bytes;
        }
    });
    bad("invalid_indexed_fill_pair",[](auto& x) {
        auto& w = x.commands.words;
        w.insert(w.begin()+31,{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    });
    bad("invalid_indexed_fill_grid",[](auto& x){ x.commands.words[28]=2; });
    bad("invalid_indexed_fill_grid",[](auto& x){ x.commands.words[53]=0x61; });
    bad("invalid_indexed_fill_origin",[](auto& x){ x.commands.words[3]=1; });
    bad("unsupported_indexed_fill_layout",[](auto& x){ x.commands.words[5]=32; });
    bad("unsupported_indexed_fill_layout",[](auto& x){ x.commands.words[38]^=2; });
    bad("invalid_indexed_fill_buffer",[](auto& x){ x.commands.words[19]=8<<16; });
    bad("invalid_indexed_fill_buffer",[](auto& x){ x.commands.words[42]=6<<16; });
    bad("invalid_indexed_fill_buffer",[](auto& x){ x.commands.words[43]++; });
    bad("invalid_indexed_fill_buffer",[](auto& x){ x.commands.words[44]^=1; });
    bad("invalid_indexed_fill_extent",[](auto& x){ x.resources[5].bytes.push_back(1); });
    bad("unsupported_indexed_fill_kernel",[](auto& x){ x.resources[1].bytes[0]^=1; });
    bad("unsupported_indexed_fill_kernel",[](auto& x){ x.resources[3].bytes[0]^=1; });
    bad("indexed_fill_write_alias",[](auto& x){ x.commands.words[41]=dst0; });
    bad("indexed_fill_read_alias",[](auto& x){ x.commands.words[45]=dst0+8; });
    bad("indexed_fill_read_alias",[](auto& x){ x.commands.words[22]=dst1+4; });
    bad("indexed_fill_read_alias",[](auto& x){ x.commands.words[45]=dst1; });
    for (Word addr : {bh,bc})
        bad("indexed_fill_read_alias",[&](auto& x){ x.commands.words[18]=addr; });
    for (Word addr : {ah,ac})
        bad("indexed_fill_read_alias",[&](auto& x){ x.commands.words[41]=addr; });
    for (auto index : {4,5,6,7})
        bad("missing_range",[&](auto& x){ x.resources[index].bytes.pop_back(); });
}
