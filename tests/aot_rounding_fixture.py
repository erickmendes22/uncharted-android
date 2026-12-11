"""Known x86 code and assertions for real Remill AOT E2E rounding checks.

The caller uses the existing synthetic SELF preparation and bundle pipeline.
No game bytes or measured workload parameters are present.
"""

SNIPPETS = {
    # LDMXCSR [rdi]; FLDCW [rdi+4]; CVTSS2SI( float[rdi+8] );
    # STMXCSR [rsi]; FNSTCW [rsi+4]; RET.
    0x200: "0fae17d96f04f30f104708f30f2dc00fae1ed97e04c3",
    # FLD float[rdi+8]; FRNDINT; FSTP float[rsi+8]. CVTTSS2SI only
    # transports the already integral result back to the native test driver.
    0x240: "0fae17d96f04d94708d9fcd95e080fae1ed97e04f30f2c4608c3",
    # FNINIT resets the x87 domain to nearest while leaving MXCSR unchanged.
    0x280: "0fae17d96f04dbe3f30f104708f30f2dc00fae1ed97e04c3",
    # EMMS uses the pinned aggregate undefined_f80 ABI; all roots must still pack.
    0x2c0: "0f77b85a5a0000c3",
}

CHECKS = r'''
    struct MixedInput { uint32_t mxcsr; uint16_t fcw, pad; float value; } mixed;
    struct MixedOutput { uint32_t mxcsr; uint16_t fcw, pad; float rounded; } output;
    static_assert(offsetof(MixedInput,value)==8 && offsetof(MixedOutput,rounded)==8);
    const int mixed_expected[2][4]={{2,1,2,1},{-2,-2,-1,-1}};
    for(unsigned sign=0;sign<2;++sign)for(unsigned sse=0;sse<4;++sse)
        for(unsigned x87=0;x87<4;++x87) {
            mixed={0x1f80u|(sse<<13),uint16_t(0x037f|(x87<<10)),0,sign?-1.5f:1.5f};
            const uint64_t params[]={reinterpret_cast<uintptr_t>(&mixed),reinterpret_cast<uintptr_t>(&output)};
            output={};
            CHECK(uint32_t(guest_call(0x400200,params,2))==uint32_t(mixed_expected[sign][sse]));
            CHECK(((output.mxcsr>>13)&3)==sse); CHECK(((output.fcw>>10)&3)==x87);
            output={};
            CHECK(uint32_t(guest_call(0x400240,params,2))==uint32_t(mixed_expected[sign][x87]));
            CHECK(((output.mxcsr>>13)&3)==sse); CHECK(((output.fcw>>10)&3)==x87);
            output={};
            CHECK(uint32_t(guest_call(0x400280,params,2))==uint32_t(mixed_expected[sign][sse]));
            CHECK(((output.mxcsr>>13)&3)==sse); CHECK(((output.fcw>>10)&3)==0);
        }
    const auto emms=guest_aot_call_checked(0x4002c0,nullptr,0,nullptr);
    CHECK(emms.status==0); CHECK(emms.rax==0x5a5a);
'''
