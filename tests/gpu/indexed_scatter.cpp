#include "../../experiments/gpu/indexed_execution.hpp"

#include <stdexcept>

using namespace ps5::gpu;
namespace scatter = indexed_scatter_detail;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed scatter mismatch");
}
void rejects(std::string_view expected, auto&& action) {
    try { action(); }
    catch (const Error& error) { check(error.reason == expected); return; }
    throw std::runtime_error("expected indexed scatter rejection");
}

constexpr Word header = 0x20000, code = 0x30000;
constexpr Address base = Address{3} << 32;
constexpr Word table = 0x40000, source = 0x50000, target = 0x60000, constants = 0x70000;
constexpr Word width = 13, groups = 6, records = 8*width+3;
constexpr std::array<Word,groups> mapping{4,2,7,0,5,3};

void put(Resource& r, size_t offset, Word value) {
    std::memcpy(r.bytes.data()+offset,&value,4);
}
SubmissionCapture fixture() {
    SubmissionCapture c{};
    c.commands.address = 0x10000;
    c.commands.words = {
        0xc0067600,0x204,0,0,0,64,1,1,
        0xc0027600,0x20c,code>>8,0,
        0xc0027600,0x212,0x402c0081,0xa0,
        0xc0107600,0x240,
        table,0x40003,groups,0x5204, source,0x100003,records,0x5204,
        target,0x100003,records,0x5204, constants,0x100003,1,0x4dfac,
        0xc0031500,2,1,1,0x41
    };
    auto add = [&](Address address, size_t n) -> Resource& {
        return c.resources.emplace_back(Resource{address,std::vector<uint8_t>(n)});
    };
    auto& h = add(header,112);
    put(h,0,0x34333231); put(h,4,0x18); put(h,16,code); put(h,32,header+96);
    put(h,64,112); put(h,68,512); put(h,92,2);
    put(h,96,0x20c); put(h,100,code>>8); put(h,104,0x20d);
    add(code,512); // Deliberately not a registered specialization.
    auto& indices = add(base+table,groups*4);
    for (Word i=0; i<groups; ++i) put(indices,i*4,mapping[i]);
    auto& data = add(base+source,records*16);
    for (size_t i=0; i<data.bytes.size(); ++i) data.bytes[i] = uint8_t(11*i+7);
    add(base+target,records*16);
    auto& parameters = add(base+constants,12); // No fourth dword is read.
    put(parameters,0,width); put(parameters,4,groups); put(parameters,8,3);
    return c;
}

void inspect(const SubmissionCapture& c, auto&& test) {
    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address,r.bytes});
    auto queue = CommandReducer{}.reduce_indexed({c.commands.words,memory},c.commands.address);
    check(queue.steps.size()==1);
    const auto& grid = std::get<GridStep>(queue.steps.front());
    const auto program = bind_indexed_program(c.resources,grid);
    test(grid,program,memory);
}

void standalone() {
    auto c = fixture();
    auto& w = c.commands.words;
    w.insert(w.begin(),{0xc0039f00,0,0,0x80000000,0});
    w.insert(w.end(),{0xc0064900,0x6000528,0x40000000,0x81000,0,2,0,0});
    auto reduce = [&]{ return CommandReducer{}.reduce_indexed({w,{}},c.commands.address); };
    auto queue = reduce();
    check(standalone_indexed_grid(queue));
    check(std::get<GridStep>(queue.steps[0]).offset == 39);
    check(!std::get<SyncStep>(queue.steps[1]).interrupt);
    rejects("unsupported_scatter_kernel",[&]{
        execute_indexed_passes(c,queue,[](auto,auto) -> IndexedPassResult {
            throw std::runtime_error("unexpected draw");
        });
    });
    rejects("unsupported_table",[&]{ ps5::gpu::inspect({w,{}}); });
    w[1] = 0x80004;
    w[2] = 1;
    check(standalone_indexed_grid(reduce()));
    rejects("unsupported_table",[&]{ ps5::gpu::inspect({w,{}}); });
    for (Word i : {0,1,3}) {
        w[i] ^= 1;
        rejects("unsupported_table",reduce);
        w[i] ^= 1;
    }
    for (Word header_word : {0xc0036300u,0xc0036400u}) {
        w[0] = header_word;
        check(standalone_indexed_grid(reduce()));
        rejects("unsupported_table",[&]{ ps5::gpu::inspect({w,{}}); });
    }
    w[0] = 0xc0039f00;
    w[4] = 1;
    rejects("missing_range",reduce);
    w[4] = 0;
    w[w.size()-6] = 0x60000000;
    check(!standalone_indexed_grid(reduce()));
    auto two = queue;
    two.steps.insert(two.steps.begin(),queue.steps.front());
    check(!standalone_indexed_grid(two));
    auto mixed = queue;
    mixed.steps.insert(mixed.steps.begin(),IndexedDrawStep{});
    check(!standalone_indexed_grid(mixed));
    queue.steps.pop_back();
    check(!standalone_indexed_grid(queue));
}

void empty_table_around_dispatch(Word header) {
    auto c = fixture();
    auto& w = c.commands.words;
    const auto at = w.size()-5;
    w.insert(w.end()-5,{header,0x80004,3,0x80000000,0});
    w.insert(w.end(),{header,0,1,0x80000000,0});
    auto reduce = [&]{ return CommandReducer{}.reduce_indexed({w,{}},c.commands.address); };
    const auto queue = reduce();
    check(queue.steps.size()==1 && !queue.skipped_context_pairs);
    const auto& grid = std::get<GridStep>(queue.steps.front());
    check(grid.offset==at+5 && grid.x==2 && grid.y==1 && grid.z==1 && grid.control==0x41);
    check(register_value(grid.registers,0x2e0c)==(code>>8));
    check(register_value(grid.registers,0x2e40)==table);
    check(register_value(grid.registers,0x2e4f)==0x4dfac);
    rejects("unsupported_table",[&]{ ps5::gpu::inspect({w,{}}); });
    for (Word field : {0u,1u,3u}) {
        w[w.size()-5+field] ^= 1;
        rejects("unsupported_table",reduce);
        w[w.size()-5+field] ^= 1;
    }
    w.back() = 1;
    rejects("missing_range",reduce);
}

void generated() {
    auto c = fixture();
    const auto before = c;
    inspect(c,[&](const GridStep& grid, const IndexedProgram& program, auto& memory) {
        rejects("unsupported_scatter_kernel",[&]{ indexed_scatter(c,grid,memory); });
        rejects("unsupported_scatter_kernel",[&]{ indexed_scatter_extent(c,grid,memory); });
        // Exercise the shared resource proof with a new ordered destination
        // version. The entry points above still reject the synthetic shader.
        std::vector<uint8_t> prior(records*16,0xab);
        memory[4].data = prior;
        const auto p = scatter::plan(c,grid,memory,program);
        check(p.output.address==base+target && p.output.bytes==prior.size());
        const auto result = p.stage();
        auto expected = prior;
        for (Word i=3; i<groups*width; ++i) {
            const auto to = mapping[i/width]*width + i%width;
            std::copy_n(c.resources[3].bytes.begin()+16*i,16,expected.begin()+16*to);
        }
        check(result.address==base+target && result.bytes==expected);
        check(std::ranges::all_of(prior,[](auto b){return b==0xab;}));
        auto bad = grid;
        bad.x = UINT32_MAX;
        rejects("invalid_scatter_grid",[&]{ scatter::plan(c,bad,memory,program); });
    });
    check(c==before);
}

void bad(std::string_view reason, auto mutate) {
    auto c = fixture();
    mutate(c);
    const auto before = c;
    inspect(c,[&](const GridStep& grid, const IndexedProgram& program, auto& memory) {
        rejects(reason,[&]{ scatter::plan(c,grid,memory,program); });
    });
    check(c==before);
}
}

int main() {
    standalone();
    for (Word header : {0xc0039f00u,0xc0036300u,0xc0036400u}) empty_table_around_dispatch(header);
    generated();
    for (Word divisor : {2u,3u,7u,13u,64u,511u,512u,513u,8191u,65537u,scatter::record_limit}) {
        const auto inverse = scatter::reciprocal(divisor);
        for (Word t=0; t<scatter::record_limit+63; ++t)
            check(scatter::quotient(t,divisor,inverse)==t/divisor);
    }
    rejects("invalid_scatter_division",[]{ scatter::quotient(64,3,0); });
    bad("invalid_scatter_width",[](auto& c){ put(c.resources[5],0,1); });
    bad("invalid_scatter_width",[](auto& c){ put(c.resources[5],0,0); });
    bad("invalid_scatter_bounds",[](auto& c){ put(c.resources[5],4,UINT32_MAX); });
    bad("invalid_scatter_bounds",[](auto& c){ put(c.resources[5],8,UINT32_MAX); });
    bad("invalid_scatter_bounds",[](auto& c){ c.commands.words[35]=1; });
    bad("duplicate_scatter_index",[](auto& c){ put(c.resources[2],20,mapping[0]); });
    bad("invalid_scatter_index",[](auto& c){ put(c.resources[2],20,8); });
    bad("invalid_scatter_index",[](auto& c){ put(c.resources[2],20,UINT32_MAX); });
    bad("invalid_scatter_origin",[](auto& c){ c.commands.words[2]=1; });
    bad("unsupported_scatter_layout",[](auto& c){ c.commands.words[5]=32; });
    bad("unsupported_scatter_layout",[](auto& c){ c.commands.words[15]^=1; });
    bad("invalid_scatter_buffer",[](auto& c){ c.commands.words[23]^=0x10000; });
    bad("invalid_scatter_buffer",[](auto& c){ c.commands.words[29]^=1; });
    bad("indexed_scatter_alias",[](auto& c){ c.commands.words[26]=source; });
    bad("invalid_scatter_extent",[](auto& c){ c.resources[4].bytes.push_back(0); });
    for (auto slot : {2,3,4,5})
        bad("missing_range",[&](auto& c){ c.resources[slot].bytes.pop_back(); });
}
