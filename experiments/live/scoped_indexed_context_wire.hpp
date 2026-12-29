#pragma once
#include "scoped_indexed_draw.hpp"
#include "../gpu/indexed_pair.hpp"

namespace ps5::runtime::live_profile {
// ICW1 is private compiler input. Bind the complete inventory digest and
// canonical banks to the selected packet. Never read state from a pack.
inline std::vector<uint8_t> indexed_context_wire(size_t ordinal, const IndexedPassBindings& pass,
                                                const gpu::IndexedManifestHash& inventory) {
    if (ordinal >= 4096 || pass.draw >= 65536) throw std::runtime_error("invalid_window_selection");
    std::vector<uint8_t> out{'I','C','W','1'};
    auto word = [&](uint32_t v) {
        for (int i=0;i<4;++i) out.push_back(uint8_t(v>>(8*i)));
    };
    word(ordinal);
    word(pass.draw);
    out.insert(out.end(),inventory.begin(),inventory.end());
    for (const auto* bank : {&pass.cx,&pass.sh,&pass.uc}) {
        if (bank->size()>4096) throw std::runtime_error("invalid_window_bank");
        word(bank->size());
        for (auto [k,v] : *bank) { word(k); word(v); }
    }
    return out;
}

inline IndexedPassBindings decode_indexed_context(const gpu::SubmissionCapture& capture,
                                                  size_t ordinal, std::span<const uint8_t> in) {
    auto require = [](bool ok) { if (!ok) throw std::runtime_error("invalid_indexed_context"); };
    auto word = [&]() {
        require(in.size()>=4);
        uint32_t v=0;
        for (int i=0;i<4;++i) v |= uint32_t(in[i])<<(8*i);
        in=in.subspan(4);
        return v;
    };
    require(word()==0x31574349 && ordinal<4096 && word()==ordinal);
    IndexedPassBindings pass{};
    pass.draw=word();
    require(in.size()>=32);
    in=in.subspan(32);
    for (auto* bank : {&pass.cx,&pass.sh,&pass.uc}) {
        const auto n=word();
        require(n<=4096);
        for (size_t i=0;i<n;++i) {
            const auto k=word();
            require(bank->empty() || bank->rbegin()->first<k);
            bank->emplace(k,word());
        }
    }
    require(in.empty());
    // Reconstruct index controls from packet boundaries, never from the
    // requested ordinal or a search for opcodes in arbitrary payloads.
    gpu::DrawState state{.instances=0};
    size_t count=0;
    uint32_t handle=0, slot=0;
    std::span<const uint32_t> words(capture.commands.words);
    for (size_t at=0;at<words.size();) {
        const auto op=words[at];
        const auto n=2+((op>>16)&0x3fff);
        require(op>>30==3 && n<=words.size()-at);
        const auto p=words.subspan(at,n);
        if (op==0xc0021018) {
            require(!handle && p[1] && p[2]<gpu::video_slot_count && !p[3]);
            if (count>ordinal) {
                require(pass.index.count);
                return pass;
            }
            handle=p[1];
            slot=p[2];
        } else if (op==0xc004105c) {
            require(handle && p[1]==handle && p[2]==slot && p[3]==1 && pass.index.count);
            return pass;
        }
        if (op==0xc0033500 || op==0xc0042700) {
            if (count++==ordinal) {
                // SET_UCONFIG_REG_PAIRS can change INDEX_TYPE through a
                // table outside the projection. The authenticated UC bank
                // includes those writes in command order.
                state.type=indexed_detail::get(pass.uc,0x243);
                require(at==pass.draw && !(state.type&0xc0) &&
                        indexed_detail::get(pass.uc,0x242)==4);
                pass.index=state.decode(p,at);
                require(!pass.index.predicated && !pass.index.initiator && !(pass.index.count%3));
            }
        } else if (op==0xc0002f00 || op==0xc0012600 || op==0xc0001300 ||
                   (op==0xc0017a00 && p[1]!=0x10000242)) {
            require(state.update(p,at));
        }
        at+=n;
    }
    throw std::runtime_error("invalid_indexed_context");
}
}
