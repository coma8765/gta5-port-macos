#include "gpu/indexed_fetch.hpp"
#include "gpu/indexed_packet.hpp"

#include <array>
#include <stdexcept>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed fetch mismatch");
}

constexpr Address header = 0x100001000, table = 0x2fffffff0, attributes = 0x410000000;
constexpr Address first = 0x5ffffffd0, second = 0x600001000, limit = Address{1} << 48;

struct Fixture {
    std::array<uint8_t, 192> image{};
    std::array<Word,24> users{};
    std::array<Word,4> stream{Word(first), Word(first >> 32) | (16u << 16), 9, 0x5204};
    std::array<Word,4> other{Word(second), Word(second >> 32) | (4u << 16), 10, 0x5204};
    const std::vector<Word> indices = effective_indices(std::array<uint8_t,4>{6,1,4,1}, 1, 2);
    std::vector<std::pair<Address,size_t>> reads;

    void put(size_t offset, Address value, size_t n = 8) {
        for (size_t i = 0; i < n; ++i) image.at(offset + i) = uint8_t(value >> (8*i));
    }
    void pointer(Word at, Address address) {
        users.at(at) = Word(address);
        users.at(at+1) = Word(address >> 32);
    }
    explicit Fixture(Word words) {
        put(8, header+96);
        put(48, header+176);
        put(80, 4, 4);
        image[90] = 2;
        put(96, header+152);
        put(140, 11, 2);
        put(168, words-4, 2);
        put(172, words-2, 2);
        image[176] = 3;
        image[180] = 17;
        image[184] = 250;
        image[188] = 3;
        pointer(words-4, table);
        pointer(words-2, attributes);
    }

    bool mixed = false, zero_format = false;
    bool observe(const IndexedFetchLayout& layout, Word words, Address truncate = 0, Word instances = 1) {
        reads.clear();
        std::array<uint8_t,96> scratch{};
        return observe_indexed_fetch(layout, std::span(users).first(words), indices,
            [&](Address at, size_t n) -> std::span<const uint8_t> {
                reads.emplace_back(at,n);
                scratch.fill(0);
                if (mixed && at == attributes+68) scratch[3] = 4; // Only the most recent snapshot stays valid.
                if (at == attributes+12 || at == attributes+68) { scratch[0] = 0xe2; if (zero_format) scratch[1] = 0x26; }
                else if (at == attributes+1000) scratch[0] = 31;
                else if (at == table+32) std::memcpy(scratch.data(), stream.data(), 16);
                else if (at == table+496) std::memcpy(scratch.data(), other.data(), 16);
                else if (at != first && at != first+48 && at != first+12 && at != second+12) return {};
                check(n && n <= scratch.size());
                return std::span(scratch).first(n - (at == truncate));
            }, instances);
    }
};
}

int main() {
    for (Word n : {1u,2u}) {
        Fixture f(12+4*n);
        std::fill_n(f.image.begin()+152,22,0xff);
        f.put(80,2,4);
        f.put(168,8+4*n,2);
        f.put(172,10+4*n,2);
        f.put(104,header+184);
        f.put(128,header+186);
        f.put(142,1,2);
        f.put(148,n,2);
        f.put(184,0,2);
        f.put(186,0x8008,2);
        f.put(188,0x800c,2);
        const auto layout = indexed_vertex_layout(header,f.image);
        const auto captured = captured_vertex_layout(header,f.image);
        const auto fetch = indexed_fetch_layout(header,f.image);
        check(layout && layout->direct_fetch && captured && captured->direct_fetch &&
              !layout->words && layout->direct_images==std::vector<Word>{0} &&
              layout->direct_buffers.size()==n && fetch && fetch->semantics.size()==2);
        for (auto pos : {80,90,142,148,152,168,172,184,186}) {
            auto bad = f.image;
            bad[pos] ^= 1;
            check(!indexed_vertex_layout(header,bad));
        }
    }
    {
        Fixture f(8);
        f.put(80,0,4);
        f.put(48,0);
        std::fill_n(f.image.begin()+152,22,0xff);
        f.put(104,header+176);
        f.put(128,header+178);
        f.put(142,1,2);
        f.put(148,1,2);
        f.put(176,0,2);
        f.put(178,0x8008,2);
        const auto layout = indexed_fetch_layout(header,f.image);
        check(layout && layout->buffers==0xffff && layout->attributes==0xffff &&
              layout->semantics.empty() && !indexed_fetch_layout(header,f.image,true));
        const auto vertex = indexed_vertex_layout(header,f.image);
        const auto capture = captured_vertex_layout(header,f.image);
        check(vertex && capture && vertex->procedural && capture->procedural &&
              !vertex->words && vertex->pointer==0xffff &&
              vertex->direct_images==std::vector<Word>{0} &&
              vertex->direct_buffers==std::vector<Word>{8});
        for (auto pos : {80,90,136,138,140,142,144,146,148,152,162,168,172,176,178}) {
            auto bad = f.image;
            bad[pos] ^= 1;
            check(!indexed_fetch_layout(header,bad) && !indexed_vertex_layout(header,bad));
        }
        f.put(128,header+176);
        check(!indexed_fetch_layout(header,f.image));
    }
    for (Word words : {8u,24u}) {
        Fixture f(words);
        auto layout = indexed_fetch_layout(header, f.image);
        check(layout && layout->buffers == words-4 && layout->attributes == words-2 &&
              layout->semantics == std::vector<uint8_t>{3,17,250,3});
        f.image.fill(0); // Later captures may reclaim the registered image bytes.
        check(f.observe(*layout, words));
        // Effective indices 8,3,6,3. Duplicate slot 2 only reads its V# and data once.
        check(f.reads == std::vector<std::pair<Address,size_t>>{
            {attributes+12,4}, {table+32,16}, {first+48,96}, {attributes+68,4},
            {attributes+1000,4}, {table+496,16}, {second+12,24}, {attributes+12,4}});
        {
            Fixture empty(words);
            empty.stream[2] = 0;
            check(!empty.observe(*layout,words));
            empty.zero_format = true;
            check(empty.observe(*layout,words));
            check(std::ranges::none_of(empty.reads,[](auto r) { return r.first == first+48; }));
            check(std::ranges::find(empty.reads, std::pair<Address,size_t>{second+12,24}) != empty.reads.end());
            check(indexed_zero_fetch(0x26e0, first, 32, 0, 0x5204));
            check(indexed_zero_fetch(0x42020, first, 32, 0, 0x5204));
            check(!indexed_zero_fetch(0x42020, first, 20, 0, 0x5204));
            check(!indexed_zero_fetch(0x42020, limit-16, 32, 0, 0x5204));
        }
        f.mixed = true;
        check(f.observe(*layout,words) && std::ranges::count(f.reads, std::pair<Address,size_t>{first,16}) == 1);
        check(f.observe(*layout,words,0,5) && std::ranges::count(f.reads, std::pair<Address,size_t>{first,80}) == 1);
        check(!f.observe(*layout,words,first,5));
        const auto control = f.stream[3];
        f.stream[3] |= 1u << 28;
        check(!f.observe(*layout,words,0,10));
        f.stream[3] = control;
        f.stream[1] = (4u << 16) | Word(first >> 32);
        f.stream[2] = 14;
        check(f.observe(*layout,words,0,32) && std::ranges::count(f.reads, std::pair<Address,size_t>{first,56}) == 1);
        check(!f.observe(*layout,words,first,32));
        f.stream[1] = (16u << 16) | Word(first >> 32);
        f.stream[2] = 9;
        check(!f.observe(*layout,words,0,0) && f.reads.empty());
        check(!f.observe(*layout,words,0,UINT32_MAX) && f.reads.empty());
        f.mixed = false;
        for (Address at : {attributes+12, table+32, first+48, attributes+1000, table+496, second+12})
            check(!f.observe(*layout, words, at) && f.reads.back().first == at);
        check(!f.observe(*layout, words-1) && f.reads.empty());
        f.pointer(layout->buffers, table+4);
        check(!f.observe(*layout, words));
        f.pointer(layout->buffers, limit-32);
        check(!f.observe(*layout, words) && f.reads.size() == 1);
        f.pointer(layout->buffers, table);
        f.pointer(layout->attributes, limit-8);
        check(!f.observe(*layout, words) && f.reads.empty());
        f.pointer(layout->attributes, attributes);
        f.other[2] = 8;
        check(!f.observe(*layout, words) && f.reads.back().first == table+496);
        f.other = {0xfffffff0, 0x4ffff, 10, 0x5204};
        check(!f.observe(*layout, words) && f.reads.back().first == table+496);
    }
    Fixture f(8);
    check(!indexed_fetch_layout(header, std::span(f.image).first(191)));
    check(!indexed_fetch_layout(header+8, f.image));
    check(!indexed_fetch_layout(limit-96, f.image));
    for (auto flag : {2,4}) {
        Fixture bad(8);
        bad.image[179] = flag;
        check(!indexed_fetch_layout(header, bad.image));
    }
    for (auto offset : {8,48,96,168,172}) {
        Fixture bad(8);
        bad.put(offset, offset >= 168 ? 31 : header-8, offset >= 168 ? 2 : 8);
        check(!indexed_fetch_layout(header, bad.image));
    }
}
