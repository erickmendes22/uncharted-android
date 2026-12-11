// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <initializer_list>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Shader::EldenStartup {
// Operate on a Vulkan-validated module. The caller must validate the result.
// These local rewrites do not touch memory, interfaces, execution modes or FP arithmetic.
// SPIR-V core opcode values are used so the helper is independently testable.
struct IntegerRewrite {
    std::vector<std::uint32_t> words;
    unsigned wide_products{}, integer_selects{}, expanded_products{};
};
inline IntegerRewrite RewriteIntegerPaths(std::span<const std::uint32_t> in,
                                          bool expand_products=false, bool graphics=false) {
    using U=std::uint32_t;
    using W=std::vector<U>;
    IntegerRewrite result;
    if(in.size()<5 || in[0]!=0x07230203u || !in[3] || in[3]>1000000) return result;
    std::unordered_map<U,std::span<const U>> defs;
    std::vector<std::span<const U>> instructions;
    U uint32=0, pair=0, vec2=0, float32=0, boolean=0;
    bool compute=false;
    unsigned entries=0;
    for(std::size_t i=5;i<in.size();) {
        const U n=in[i]>>16, op=in[i]&65535;
        if(!n || n>in.size()-i) return {};
        auto a=in.subspan(i,n); instructions.push_back(a);
        if(op==15 && n>=4) { ++entries; compute=a[1]==5 || (graphics && a[1]<5); }
        if(op>=19 && op<=39 && n>=2) defs[a[1]]=a;
        if(op==21 && n==4 && a[2]==32 && a[3]==0) uint32=a[1];
        if(op==22 && n==3 && a[2]==32) float32=a[1];
        if(op==20 && n==2) boolean=a[1];
        if((op==43 || op==113 || op==124 || op==128 || op==132 || op==169) && n>=3) defs[a[2]]=a;
        i+=n;
    }
    if(entries!=1 || !compute || !uint32) return result;
    for(auto a:instructions) {
        if(a.size()==4 && (a[0]&65535)==30 && a[2]==uint32 && a[3]==uint32) pair=a[1];
        if(a.size()==4 && (a[0]&65535)==23 && a[2]==uint32 && a[3]==2) vec2=a[1];
    }
    const auto get=[&](U id,U op,U n)->std::span<const U> {
        auto it=defs.find(id);
        if(it==defs.end() || it->second.size()!=n || (it->second[0]&65535)!=op) return {};
        return it->second;
    };
    const auto u64=[&](U id) { auto a=get(id,21,4);return !a.empty()&&a[2]==64&&a[3]==0; };
    U next=in[3]; W extra, body;
    const auto emit=[](W& out,U op,std::initializer_list<U> a){out.push_back((U(a.size()+1)<<16)|op);out.insert(out.end(),a);};
    const auto constant=[&](U bits)->U {
        for(auto a:instructions) if(a.size()==4 && (a[0]&65535)==43 && a[1]==uint32 && a[3]==bits) return a[2];
        for(std::size_t i=0;i<extra.size();i+=4) if(extra[i+3]==bits) return extra[i+2];
        const U id=next++;emit(extra,43,{uint32,id,bits});return id;
    };
    const auto op2=[&](U op,U a,U b)->U {const U id=next++;emit(body,op,{uint32,id,a,b});return id;};
    const auto product=[&](U type,U id,U a,U b) {
        if(!expand_products) {emit(body,151,{type,id,a,b});return;}
        // Exact unsigned 32x32 -> (low,high), using bounded 16-bit partial products.
        const U mask=constant(65535), shift=constant(16);
        const U a0=op2(199,a,mask), a1=op2(194,a,shift), b0=op2(199,b,mask), b1=op2(194,b,shift);
        const U w0=op2(132,a0,b0), t=op2(128,op2(132,a1,b0),op2(194,w0,shift));
        const U w1=op2(128,op2(132,a0,b1),op2(199,t,mask));
        const U hi=op2(128,op2(128,op2(132,a1,b1),op2(194,t,shift)),op2(194,w1,shift));
        const U lo=op2(128,op2(196,w1,shift),op2(199,w0,mask));
        emit(body,80,{type,id,lo,hi});++result.expanded_products;
    };
    bool functions=false;
    std::size_t function_offset=0;
    for(auto a:instructions) {
        const U op=a[0]&65535;
        if(op==54 && !functions) {functions=true;function_offset=body.size();}
        if(functions && op==124 && a.size()==4 && vec2 && pair && a[1]==vec2) {
            // bitcast<u32x2>(u64(a)*u64(b)+0). The old chain becomes dead;
            // other users of it are unaffected. Validator rejects wrong input types.
            auto mul=get(a[3],132,5);
            if(mul.empty()) {
                const auto add=get(a[3],128,5);
                if(!add.empty() && u64(add[1])) {
                    for(unsigned side=3;side<=4;++side) {
                        const auto z=get(add[side],43,5);
                        if(!z.empty() && z[1]==add[1] && !z[3] && !z[4]) mul=get(add[7-side],132,5);
                    }
                }
            }
            if(!mul.empty() && u64(mul[1])) {
                const auto x=get(mul[3],113,4), y=get(mul[4],113,4);
                if(!x.empty() && !y.empty() && x[1]==mul[1] && y[1]==mul[1]) {
                    const U m=next++,lo=next++,hi=next++;
                    product(pair,m,x[3],y[3]);
                    emit(body,81,{uint32,lo,m,0});emit(body,81,{uint32,hi,m,1});
                    emit(body,80,{vec2,a[2],lo,hi});++result.wide_products;continue;
                }
            }
        }
        if(functions && op==124 && a.size()==4 && float32 && boolean && a[1]==uint32) {
            const auto sel=get(a[3],169,6);
            if(!sel.empty() && sel[1]==float32) {
                const auto arm=[&](U id)->U {
                    auto cast=get(id,124,4);if(!cast.empty()&&cast[1]==float32)return cast[3];
                    auto c=get(id,43,4);if(!c.empty()&&c[1]==float32)return constant(c[3]);
                    return 0;
                };
                const U x=arm(sel[4]),y=arm(sel[5]);
                if(x && y) {emit(body,169,{uint32,a[2],sel[3],x,y});++result.integer_selects;continue;}
            }
        }
        if(functions && expand_products && op==151 && a.size()==5 && pair && a[1]==pair) {
            product(pair,a[2],a[3],a[4]);continue;
        }
        body.insert(body.end(),a.begin(),a.end());
    }
    if(!functions || (!result.wide_products && !result.integer_selects && !result.expanded_products)) return {};
    result.words.assign(in.begin(),in.begin()+5);result.words[3]=next;
    result.words.insert(result.words.end(),body.begin(),body.begin()+function_offset);
    result.words.insert(result.words.end(),extra.begin(),extra.end());
    result.words.insert(result.words.end(),body.begin()+function_offset,body.end());
    return result;
}
// SPIR-V <=1.3 lists only Input/Output globals in OpEntryPoint and rejects
// NonWritable on Function variables. Preserve executable code and resource
// decorations; the Vulkan validator checks the resulting module.
inline std::vector<std::uint32_t> TrySpirv13(std::span<const std::uint32_t> in, bool graphics=false) {
    using U=std::uint32_t;
    if(in.size()<5 || in[0]!=0x07230203u || in[1]<=0x00010300u) return {};
    constexpr U OpVariable=59, OpDecorate=71, FunctionStorage=7, NonWritable=24;
    std::unordered_set<U> io, function_variables;
    for(std::size_t i=5;i<in.size();) {
        const U n=in[i]>>16,op=in[i]&65535;
        if(!n || n>in.size()-i) return {};
        if(op==OpVariable && n>=4) {
            if(in[i+3]==1 || in[i+3]==3)io.insert(in[i+2]);
            if(in[i+3]==FunctionStorage)function_variables.insert(in[i+2]);
        }
        i+=n;
    }
    std::vector<U> out(in.begin(),in.begin()+5);out[1]=0x00010300u;
    unsigned entries=0;
    for(std::size_t i=5;i<in.size();) {
        const U n=in[i]>>16,op=in[i]&65535;
        if(op==OpDecorate && n==3 && in[i+2]==NonWritable && function_variables.contains(in[i+1])) {
            i+=n;
            continue;
        }
        if(op!=15)out.insert(out.end(),in.begin()+i,in.begin()+i+n);
        else {
            if(n<4 || (in[i+1]!=5 && !(graphics && in[i+1]<5)) || ++entries!=1)return {};
            U j=3;
            for(;j<n;++j) {
                const U v=in[i+j];
                if(!(v&255)||!(v&65280)||!(v&16711680)||!(v&4278190080u)){++j;break;}
            }
            if(j>n)return {};
            const auto at=out.size();out.insert(out.end(),in.begin()+i,in.begin()+i+j);
            for(;j<n;++j)if(io.contains(in[i+j]))out.push_back(in[i+j]);
            out[at]=(U(out.size()-at)<<16)|15;
        }
        i+=n;
    }
    return entries==1?out:std::vector<U>{};
}
} // namespace Shader::EldenStartup
