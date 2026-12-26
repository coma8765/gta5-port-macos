// Compile with clang++ -std=c++20 -O3. Inputs and outputs belong in a private directory.
#include <charconv>
#include <string_view>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <vector>
using U = uint64_t;
struct Block {
    U owner, pc, end, count, kind;
    std::vector<unsigned> reads, writes;
};
struct Total {
    U self{}, visits{}, entered{}, nested{}, reads{}, writes{}, cuts{}, matched{};
    double share{}, inclusive{}, isolated{};
};
struct Caller { U owner, resume; };
static void check(bool ok) { if (!ok) throw std::runtime_error("invalid trace"); }
template<class T>
std::vector<T> read_all(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const auto n = std::filesystem::file_size(path);
    check(n && n % sizeof(T) == 0);
    std::vector<T> data(n / sizeof(T));
    check(bool(f.read(reinterpret_cast<char*>(data.data()), n)));
    return data;
}

int main(int argc, char** argv) {
    check(argc == 5);
    auto parse = [](std::string_view s) {
        U value{};
        auto end = s.data() + s.size();
        auto result = std::from_chars(s.data(), end, value);
        check(result.ec == std::errc{} && result.ptr == end && value);
        return value;
    };
    const U first = parse(argv[3]), last = parse(argv[4]);
    check(first <= last && last < UINT64_MAX);
    std::ifstream meta(argv[2]);
    std::vector<Block> sites;
    U id;
    while (meta >> id) {
        if (id >= sites.size()) sites.resize(id + 1);
        auto& b = sites.at(id);
        meta >> b.owner >> b.pc >> b.end >> b.count >> b.kind;
        check(bool(meta) && b.count <= 255);
        b.reads.resize(b.count+1);
        b.writes.resize(b.count+1);
        for (unsigned i=1; i<=b.count; ++i)
            check(bool(meta >> b.reads[i] >> b.writes[i]));
    }
    check(meta.eof());
    for (U frame=first; frame<=last; ++frame) {
        auto name = std::string(argv[1]) + "/n0-" + std::to_string(frame);
        auto data = read_all<uint32_t>(name+".bin");
        auto ns = read_all<U>(name+".ns");
        std::vector<Total> totals(1);
        for (const auto& b:sites) if (b.owner >= totals.size()) totals.resize(b.owner+1);
        std::vector<Caller> stack;
        std::map<std::pair<U,U>,U> edges;
        U call=0, lost=0;
        const Block* prev = nullptr;
        bool full = false;
        for (size_t start=0, end; start<data.size(); start=end) {
            check(data[start] & 256);
            U n=0, home=sites.at(data[start]>>9).owner;
            bool uniform=true;
            for (end=start; end<data.size() && (end==start || !(data[end]&256)); ++end) {
                n += data[end]&255;
                if (sites.at(data[end]>>9).owner != home) uniform = false;
            }
            double duration=ns.at(call++);
            if (uniform) totals[home].isolated+=duration;
            for (size_t i=start; i<end; ++i) {
                const auto& b=sites.at(data[i]>>9);
                U r=data[i]&255;
                check(b.reads.size()>r);
                auto& t=totals[b.owner];
                t.cuts += r!=b.count;
                t.visits++;
                if (!r) continue;
                // A discontinuity without a matched CALL/RET ends the inferred stack.
                if (prev && full && prev->kind==1) {
                    ++edges[{prev->owner,b.owner}];
                    ++t.entered;
                    if (stack.size()>=128) { ++lost; stack.clear(); }
                    stack.push_back({prev->owner,prev->end});
                } else if (prev && full && prev->kind==2) {
                    if (!stack.empty() && stack.back().resume==b.pc && stack.back().owner==b.owner) {
                        ++totals[prev->owner].matched;
                        stack.pop_back();
                    } else { lost+=!stack.empty(); stack.clear(); }
                } else if (prev && b.owner!=prev->owner) {
                    lost+=!stack.empty();
                    stack.clear();
                }
                t.self+=r;
                t.reads+=b.reads[r];
                t.writes+=b.writes[r];
                const double alloc=duration*r/n;
                t.share+=alloc;
                t.inclusive+=alloc;
                t.nested+=r;
                for (size_t j=0;j<stack.size();++j) {
                    U parent=stack[j].owner;
                    if (parent==b.owner) continue;
                    bool duplicate=false;
                    for (size_t k=0;k<j;++k) duplicate |= stack[k].owner==parent;
                    if (!duplicate) {
                        totals[parent].nested+=r;
                        totals[parent].inclusive+=alloc;
                    }
                }
                prev=&b;
                full=r==b.count;
            }
        }
        check(call==ns.size());
        for (size_t i=0; i<totals.size(); ++i) {
            auto& t=totals[i];
            if (t.visits) std::cout<<"F "<<frame<<" "<<i<<" "<<t.self<<" "<<t.nested<<" "<<t.visits<<" "
                <<t.entered<<" "<<t.matched<<" "<<t.reads<<" "<<t.writes<<" "<<t.cuts<<" "
                <<t.share<<" "<<t.inclusive<<" "<<t.isolated<<"\n";
        }
        for (auto [key, weight]:edges)
            std::cout<<"C "<<frame<<" "<<key.first<<" "<<key.second<<" "<<weight<<"\n";
        std::cout<<"L "<<frame<<" "<<lost<<"\n";
    }
}
