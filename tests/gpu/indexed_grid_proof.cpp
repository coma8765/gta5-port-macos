#include "gpu/indexed_grid_proof.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
void conflict(IndexedGridHazards& history, const IndexedComputeBuffers& next,
              std::optional<IndexedComputeImage> image = {}) {
    try { history.validate(next,image,37); }
    catch (const Error& e) {
        if (std::string_view(e.reason) == "missing_indexed_acquire" && e.offset == 37) return;
    }
    throw std::runtime_error("indexed grid hazard missing");
}

IndexedComputeBuffers access(BufferRange r, bool read, bool write) {
    IndexedComputeBuffers b{};
    if (read) b.reads.push_back(r);
    if (write) b.writes.push_back(r);
    return b;
}
}

int main() {
    IndexedGridHazards history;
    const auto read = access({0x20000,32},true,false);
    const auto write = access({0x20000,32},false,true);
    const auto both = access({0x20000,32},true,true);
    history.validate(read,{},0);
    history.validate(read,{},1);
    history.validate(access({0x20020,16},false,true),{},2); // adjacent
    conflict(history,write); // WAR, including non-adjacent dispatches
    conflict(history,access({0x1fffc,8},false,true));
    conflict(history,access({0x20024,4},true,false)); // RAW
    history.acquire();
    history.validate(both,{},3);
    conflict(history,read);
    conflict(history,write);
    history.acquire();
    history.validate(write,{},4);
    conflict(history,write); // WAW
    conflict(history,access({0x1fff0,64},true,false));

    IndexedComputeBuffers table{};
    table.eud = {0x20010,8};
    conflict(history,table);
    history.acquire();
    history.validate(table,{},5);
    history.validate(read,{},6);
    conflict(history,write);

    IndexedComputeImage image{};
    image.range = {0x20000,65536};
    conflict(history,{},image);
    history.acquire();
    history.validate({},image,7);
    conflict(history,table);
    conflict(history,{},image);
    conflict(history,access({0x2fffc,4},true,false));
    conflict(history,write);
    history.validate(access({0x30000,4},false,true),{},8);

    // A late conflict must not record any part of the rejected grid.
    auto rejected = access({0x40000,4},true,false);
    conflict(history,rejected,image);
    history.validate(access({0x40000,4},false,true),{},9);
    history.acquire();
    history.validate({},image,10);
}
