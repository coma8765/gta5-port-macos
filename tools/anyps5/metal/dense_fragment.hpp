#pragma once
#include "metal_stage.hpp"
#include "bridge_bindings.hpp"
#include <regex>
#include <sstream>
#include <unordered_set>

namespace bridge {
// One complete 8x8 tile per threadgroup. Lane numbers are quad-major,
// independent of how the device assigns threads to the two native SIMD groups.
inline constexpr auto dense_vote = R"(
inline uint4 denseVote(threadgroup uint2* masks, thread uint& offset, uint part, uint lane, bool yes) {
    // Alternate two pairs. By the next barrier all readers are finished
    // with the old pair, so the following vote can overwrite it.
    offset ^= 2u;
    masks += offset;
    uint bits = uint(yes) << (lane & 31u);
    uint2 vote = simd_or(lane < 32u ? uint2(bits,0u) : uint2(0u,bits));
    if (simd_is_first()) masks[part] = vote;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint2 result = masks[0] | masks[1];
    return uint4(result,0u,0u);
}
)";

// Only the pinned Cross structured-control emission is accepted. A barrier
// must be reached unconditionally, under a wave vote, or in a counted loop
// with a single shared induction variable and one tail exit.
inline void dense_control(const std::vector<std::string>& lines) {
    using namespace std;
    vector<size_t> stack;
    unordered_set<string> votes;
    static const regex vote(R"(uint4 (_[0-9]+) = spvSubgroupBallot\()");
    static const regex uniform(R"(if \(!\(\((_[0-9]+)\.x \| \1\.y\) != 0u\)\))");
    static const regex counted(R"(if \(int\((_[0-9]+)\) < int\(([0-9]+)u\)\))");
    static const regex init(R"(uint (_[0-9]+) = 0u;)");
    for (size_t i=0; i<lines.size(); ++i) {
        auto& line=lines[i];
        if (line=="{") {
            require_binding(i>0,"unstructured block");
            stack.push_back(i-1);
        } else if (line=="}") {
            require_binding(!stack.empty(),"unbalanced block");
            stack.pop_back();
        }
        require_binding(line.find("return")==string::npos && line.find("goto")==string::npos,
                        "early exit in dense fragment");
        if (line.find("spvSubgroupBallot(")==string::npos) continue;
        smatch m;
        require_binding(regex_search(line,m,vote,regex_constants::match_continuous),"conditional vote call");
        require_binding(line.find("spvSubgroupBallot(",m.length())==string::npos,"nested vote");
        const auto name=m[1].str();
        for (auto head:stack) {
            if (lines[head]=="for (;;)") {
                require_binding(head && regex_match(lines[head-1],m,init),"missing loop counter");
                const auto counter=m[1].str();
                size_t depth=0, tail=0, increments=0, exits=0, nested=0;
                for (size_t j=head+1; j<lines.size(); ++j) {
                    auto& l=lines[j];
                    if (l=="{") {
                        ++depth;
                        if (depth>1 && !nested && lines[j-1]=="for (;;)") nested=depth;
                    }
                    if (l=="}") {
                        if (depth==nested) nested=0;
                        if (!--depth) break;
                    }
                    if (!nested && (l=="continue;" || l=="break;")) ++exits;
                    if (depth==1 && regex_match(l,m,counted) && m[1]==counter && stoul(m[2])<65536)
                        tail=j;
                    if (l==counter+"++;") ++increments;
                    else if (l.starts_with(counter) && l.size()>counter.size()) {
                        const auto ch=l[counter.size()];
                        require_binding(ch>='0' && ch<='9',"mutable wave counter");
                    }
                }
                require_binding(tail && i<tail && increments==1 && exits==2,"divergent loop");
                auto next=find(lines.begin()+tail,lines.end(),counter+"++;");
                require_binding(next!=lines.end() && lines.end()-next>=8 &&
                    vector<string>(next+1,next+8)==vector<string>{"continue;","}","else","{","break;","}","}"},
                    "noncanonical loop exit");
            } else {
                size_t branch=head;
                if (lines[head]=="else") {
                    size_t depth=0;
                    while (branch) {
                        const auto& l=lines[--branch];
                        if (l=="}") ++depth;
                        if (l=="{" && !--depth) { --branch; break; }
                    }
                }
                require_binding(branch<lines.size() && regex_match(lines[branch],m,uniform) &&
                                votes.contains(m[1].str()),"divergent vote");
            }
        }
        votes.insert(name);
    }
    require_binding(stack.empty() && !votes.empty(),"missing dense ballots");
}

inline std::string dense_source(std::string s) {
    using namespace std;
    auto replace=[&](const string& x,const string& y) {
        auto pos=s.find(x);
        require_binding(pos!=string::npos,"dense ABI mismatch: "+x);
        s.replace(pos,x.size(),y);
    };
    auto start=s.find("\nvoid _");
    auto entry=s.find("fragment archive_main_out archive_main(");
    require_binding(start<entry && entry!=string::npos,"unsupported fragment entry");
    auto body=s.find("\n{\n",start), end=s.find("\n}\n",body);
    require_binding(body<end && end<entry,"unsupported fragment body");
    vector<string> lines;
    istringstream stream(s.substr(body+3,end-body-3));
    for (string l; getline(stream,l);)
        if (l.find_first_not_of(' ')!=string::npos) lines.push_back(l.substr(l.find_first_not_of(' ')));
    dense_control(lines);
    require_binding(s.find("spvSubgroupBallot(",end)==string::npos &&
                    s.find("spvSubgroupBallot(",s.find("spvSubgroupBallot(")+1)>=body,
                    "unexpected ballot outside fragment body");
    require_binding(s.find("float4 in_param_0 [[user(locn0)]];")!=string::npos &&
                    s.find("float4 out_mrt_0 [[color(0)]];")!=string::npos,
                    "expected float4 input and output");
    auto fn=s.substr(start+6,s.find('(',start)-start-6);
    auto call=s.find("\n    "+fn+"(",entry);
    require_binding(call!=string::npos && s.find(fn+"(",body)==call+5 &&
                    s.find(fn+"(",call+6)==string::npos &&
                    s.find("if (",entry)==string::npos && s.find("for (",entry)==string::npos &&
                    s.find("while (",entry)==string::npos,"conditional fragment call");
    s.insert(body+3,"    uint denseOffset = 0u;\n");
    replace("void "+fn+"(","void "+fn+"(threadgroup uint2* masks, uint part, uint lane, ");

    replace("    "+fn+"(","    "+fn+"(masks, part, lane, ");
    replace(" [[color(0)]]","");
    replace(" [[user(locn0)]]","");
    replace("fragment archive_main_out archive_main(archive_main_in in [[stage_in]], ",
            "kernel void archive_main(device float4* dst [[buffer(28)]], device const float4* attributes [[buffer(29)]], uint lane [[thread_index_in_threadgroup]], uint part [[simdgroup_index_in_threadgroup]], ");
    if (s.find(" [[thread_index_in_simdgroup]]")!=string::npos)
        replace(", uint gl_SubgroupInvocationID [[thread_index_in_simdgroup]]","");
    replace("    archive_main_out out = {};",R"(    threadgroup uint2 masks[4];
    uint gl_SubgroupInvocationID = lane;
    uint pixel = (lane & 1u) + ((lane & 12u) >> 1u) + ((lane & 2u) << 2u) + (lane & 48u);
    archive_main_in in = {attributes[pixel]};
    archive_main_out out = {};)");
    replace("simd_is_helper_thread()","false");
    replace("    return out;","    if (!gl_HelperInvocation) dst[pixel] = out.out_mrt_0;");
    if (s.find("discard_fragment()")!=string::npos)
        replace("gl_HelperInvocation = true, discard_fragment();\n    }\n}",
                "gl_HelperInvocation = true;\n    }\n}");
    auto def=s.find("inline uint4 spvSubgroupBallot(");
    require_binding(def!=string::npos,"missing ballot helper");
    auto close=s.find("\n}\n",def);
    require_binding(close<body && close!=string::npos,"unterminated ballot helper");
    s.replace(def,close+3-def,dense_vote);
    while (s.find("spvSubgroupBallot(")!=string::npos)
        replace("spvSubgroupBallot(","denseVote(masks, denseOffset, part, lane, ");
    require_binding(s.find("discard_fragment")==string::npos &&
                    s.find("[[user(")==string::npos && s.find("[[color(")==string::npos,
                    "unexpected fragment interface");
    return s;
}
}
