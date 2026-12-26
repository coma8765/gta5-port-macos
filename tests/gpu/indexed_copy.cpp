#include "../../experiments/gpu/indexed_copy.hpp"

using namespace ps5::gpu;
namespace {
void check(bool value) {
    if (!value) throw std::runtime_error("indexed copy assertion");
}
void reject(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("accepted invalid indexed copy");
}

void copy_views(bool tiled) {
    constexpr Address src = 0x10000010000ull, dst = 0x10000030000ull, cb = 0x100050000ull;
    const Word w = tiled ? 128 : 256, h = tiled ? 128 : 8;
    const Word bytes = w*h*(tiled ? 4 : 1);
    const Word layout = 0xc0000001u | ((tiled ? 27u : 5u) << 20);
    const Word dims = ((w-1) >> 2) | ((h-1) << 14);
    std::array<Word,14> user{Word(src>>8),layout,dims,tiled ? 0x9000022cu : 0x90000204u,
        0,0x700000,0,0,Word(cb),0x100001,3,0x4dfac,Word(cb+44),1};
    std::array<Word,19> data{0,0,0,0,0,0,0,0,w,h,1,Word(dst>>8),layout,dims,
        tiled ? 0x91b0022cu : 0x90000204u,0,0x700000,0,0};
    std::array<Word,3> grid{w/8,h/8,1};
    auto raw = [](const auto& d) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(d.data()),sizeof(d));
    };
    auto live = data;
    std::vector<uint8_t> before(bytes), source(bytes), target(bytes,0xad);
    source[0] = 11;
    source[8*(tiled ? 4 : 1)] = 22;
    source.back() = 33;
    const std::array original{Snapshot{cb,raw(data)},Snapshot{src,before},Snapshot{dst,target}};
    std::array current{Snapshot{cb,raw(live)},Snapshot{src,source},Snapshot{dst,target}};
    std::vector<BufferRange> reserved;
    auto resolve = [&] { return indexed_copy_detail::views(user,grid,original,current,reserved); };
    const auto view = resolve();
    check(view.output.address == dst && view.output.bytes == bytes && bool(view.tiles) == tiled);
    const auto out = indexed_copy_detail::materialize(view);
    check(out.address == dst && out.bytes[0] == 11 && out.bytes[tiled ? 256 : 8] == 22);
    check(target.front() == 0xad && before.front() == 0 && source.front() == 11);
    if (!tiled) check(out.bytes == source);
    ++grid[0];
    reject("invalid_indexed_copy_extent",resolve);
    --grid[0];
    ++live[8];
    reject("changed_indexed_copy_input",resolve);
    --live[8];
    ++live[12];
    reject("changed_indexed_copy_input",resolve);
    --live[12];
    user[12] -= 4;
    reject("indexed_copy_alias",resolve);
    user[12] += 4;
    reserved.push_back({dst+bytes-1,4});
    reject("indexed_copy_alias",resolve);
    reserved.clear();
    for (unsigned i : {1u,2u}) {
        const auto saved = current[i];
        current[i].data = saved.data.first(bytes-1);
        reject("missing_range",resolve);
        current[i] = saved;
    }
    user[0] = Word(dst>>8);
    reject("indexed_copy_alias",resolve);
}

void reject_unverified_program() {
    // A registered compute program with the correct size is insufficient.
    // The generated zero code must never grant copy or writeback authority.
    constexpr Word header = 0x200000, code = 0x300000;
    SubmissionCapture c{};
    c.commands.address = 0x100000;
    c.commands.words = {
        0xc0067600,0x204,0,0,0,8,8,1,
        0xc0027600,0x20c,code >> 8,0,
        0xc0027600,0x212,0x402c0101,0xb9c,
        0xc0031500,16,16,1,0x41
    };
    Resource h{header,std::vector<uint8_t>(320)};
    auto put = [&](size_t at, Word value) { std::memcpy(h.bytes.data()+at,&value,4); };
    put(0,0x34333231); put(4,0x18); put(16,code); put(32,header+96);
    put(64,320); put(68,336); put(92,2);
    put(96,0x20c); put(100,code >> 8); put(104,0x20d);
    c.resources = {h, Resource{code,std::vector<uint8_t>(336)}};
    auto now = c.resources;
    const std::array memory{Snapshot{header,now[0].bytes},Snapshot{code,now[1].bytes}};
    auto grid = [&] {
        const auto q = CommandReducer{}.reduce_indexed({c.commands.words,memory},c.commands.address);
        return std::get<GridStep>(q.steps.at(0));
    };
    auto step = grid();
    auto verify = [&](std::string_view reason) {
        reject(reason,[&] { indexed_copy_2d_extent(c,step,memory); });
        reject(reason,[&] { indexed_copy_2d(c,step,memory); });
    };
    verify("unsupported_indexed_copy_kernel");
    for (auto& r : now) {
        r.bytes.back() ^= 1;
        verify("changed_indexed_copy_program");
        r.bytes.back() ^= 1;
    }
    ++step.x;
    verify("invalid_indexed_copy_grid");
    c.commands.words[5] = 4;
    step = grid();
    verify("unsupported_indexed_copy_layout");
    c.commands.words[2] = 1;
    step = grid();
    verify("invalid_indexed_copy_origin");
}
}
int main() {
    copy_views(false);
    copy_views(true);
    reject_unverified_program();
}
