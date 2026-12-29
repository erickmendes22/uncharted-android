// Inspect only this benchmark's synthetic translation. Linux test binary only.
extern "C" void inspect_guest(uintptr_t guest) {
    const auto& st=t_host.fex->CurrentFrame->State;
    const auto *l1=reinterpret_cast<const uint64_t*>(st.L1Pointer);
    uint32_t biggest=0;
    const uint8_t* chosen=nullptr;
    for(unsigned i=0;i<2048;i++){
        auto index=(((guest+i)<<4)&st.L1Mask)>>3;
        if(l1[index+1]!=guest+i) continue;
        auto p=reinterpret_cast<const uint8_t*>(l1[index]);
        uint32_t adr;
        std::memcpy(&adr,p,4);
        if((adr&0x9f000000u)!=0x10000000u) continue;
        int delta=(int32_t)((((adr>>5)&0x7ffffu)<<2 | ((adr>>29)&3u))<<11)>>11;
        if(delta>=0 || delta < -65536) continue;
        uint32_t bytes;
        std::memcpy(&bytes,p+delta,4);
        if(bytes>biggest && bytes<=65536){ biggest=bytes; chosen=p+delta; }
    }
    if(chosen){
        auto* out=fopen(".cpu/jit.bin","wb");
        if(out){fwrite(chosen,1,biggest,out);fclose(out);}
    }
}
