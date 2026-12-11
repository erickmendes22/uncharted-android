// Links the real transformed LLVM IR and production memory/atomic intrinsics.
// Concurrency tests establish atomicity, not representative game performance.
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <cfenv>
#include <cmath>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {
void* aot_locked_inc(void*,uint64_t,void*);
void* aot_locked_xadd(void*,uint64_t,void*);
void* __remill_compare_exchange_memory_64(void*,uint64_t,uint64_t*,uint64_t);
void* __remill_compare_exchange_memory_32(void*,uint64_t,uint32_t*,uint32_t);
void* __remill_compare_exchange_memory_128(void*,uint64_t,unsigned __int128*,const unsigned __int128*);
void* __remill_fetch_and_add_64(void*,uint64_t,uint64_t*);
void* __remill_add_and_fetch_64(void*,uint64_t,uint64_t*);
void* __remill_xor_and_fetch_32(void*,uint64_t,uint32_t*);
int __remill_fpu_get_rounding();
void __remill_fpu_set_rounding(int);
int __remill_fpu_exception_test(int);
void __remill_fpu_exception_clear(int);
void __remill_fpu_exception_raise(int);
double __remill_read_memory_f128(void*,uint64_t);
void* __remill_write_memory_f128(void*,uint64_t,double);
double __remill_undefined_f128();
int __remill_fpu_exception_test_and_clear(int,int);
[[noreturn]] void ps4rt_escape(int kind,uint64_t) { _exit(kind==7?77:88); }
}
static unsigned checks;
#define CHECK(c) do {++checks;if(!(c)){std::fprintf(stderr,"atomic execution check failed %s:%d: %s\n",__FILE__,__LINE__,#c);std::abort();}} while(0)
int main() {
    const int modes[]={FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO};
    for(int i=0;i<4;++i) {
        __remill_fpu_set_rounding(i);CHECK(std::fegetround()==modes[i]);
        CHECK(__remill_fpu_get_rounding()==i);
    }
    __remill_fpu_set_rounding(0);
    __remill_fpu_exception_clear(0x3f);
    CHECK(std::feraiseexcept(FE_INVALID|FE_DIVBYZERO)==0);
    CHECK((__remill_fpu_exception_test(0x3f)&5)==5);
    CHECK(__remill_fpu_exception_test_and_clear(5,1)==5);
    CHECK(__remill_fpu_exception_test(5)==4);
    __remill_fpu_exception_clear(4);
    CHECK(__remill_fpu_exception_test(0x3f)==0);
    __remill_fpu_exception_raise(5);
    CHECK((__remill_fpu_exception_test(0x3f)&5)==5);
    __remill_fpu_exception_clear(5);
    CHECK(__remill_fpu_exception_test(0x3f)==0);
    alignas(64) std::array<uint8_t,128> bytes{};
    // The pinned Remill names this scalar f128 but defines it as double8B.
    // Exercise its actual return-by-value ABI on deliberately unaligned bytes.
    const double scalar=123.25;
    bytes.fill(0xa5);
    CHECK(__remill_write_memory_f128(nullptr,reinterpret_cast<uint64_t>(bytes.data()+1),scalar)==nullptr);
    CHECK(__remill_read_memory_f128(nullptr,reinterpret_cast<uint64_t>(bytes.data()+1))==scalar);
    CHECK(bytes[0]==0xa5 && bytes[9]==0xa5);
    CHECK(__remill_undefined_f128()==0);
    using U128=unsigned __int128;
    alignas(16) U128 pair=(U128(17)<<64)|29;
    U128 expected_pair=pair, desired_pair=(U128(31)<<64)|41;
    CHECK(__remill_compare_exchange_memory_128(nullptr,reinterpret_cast<uint64_t>(&pair),&expected_pair,&desired_pair)==nullptr);
    CHECK(pair==desired_pair && expected_pair==((U128(17)<<64)|29));
    expected_pair=0;
    __remill_compare_exchange_memory_128(nullptr,reinterpret_cast<uint64_t>(&pair),&expected_pair,&desired_pair);
    CHECK(expected_pair==pair && pair==desired_pair);
    for(unsigned size:{4u,8u})for(unsigned off=0;off+size<=16;++off) {
        bytes.fill(0xa5);uint64_t v=17;std::memcpy(bytes.data()+off,&v,size);
        uint64_t expected=17;
        if(size==8)__remill_compare_exchange_memory_64(nullptr,reinterpret_cast<uint64_t>(bytes.data()+off),&expected,39);
        else {uint32_t e=17;__remill_compare_exchange_memory_32(nullptr,reinterpret_cast<uint64_t>(bytes.data()+off),&e,39);expected=e;}
        v=0;std::memcpy(&v,bytes.data()+off,size);CHECK(v==39);CHECK(expected==17);
        expected=17;
        if(size==8)__remill_compare_exchange_memory_64(nullptr,reinterpret_cast<uint64_t>(bytes.data()+off),&expected,51);
        else {uint32_t e=17;__remill_compare_exchange_memory_32(nullptr,reinterpret_cast<uint64_t>(bytes.data()+off),&e,51);expected=e;}
        CHECK(expected==39);
        for(unsigned i=0;i<bytes.size();++i)if(i<off||i>=off+size)CHECK(bytes[i]==0xa5);
    }
    for(unsigned off:{0u,1u,7u,8u}) {
        bytes.fill(0);const uint64_t address=reinterpret_cast<uint64_t>(bytes.data()+off);
        uint64_t value=4;__remill_fetch_and_add_64(nullptr,address,&value);CHECK(value==0);
        value=5;__remill_add_and_fetch_64(nullptr,address,&value);CHECK(value==9);
        std::memcpy(&value,bytes.data()+off,8);CHECK(value==9);
    }
    uint32_t xor_value=0xff;bytes.fill(0);uint32_t initial=0x0f;std::memcpy(bytes.data()+3,&initial,4);
    __remill_xor_and_fetch_32(nullptr,reinterpret_cast<uint64_t>(bytes.data()+3),&xor_value);
    CHECK(xor_value==0xf0);
    for(unsigned off:{0u,1u,7u,8u}) {
        bytes.fill(0);std::atomic<unsigned> bad{};
        std::vector<std::thread> workers;
        for(unsigned t=0;t<6;++t)workers.emplace_back([&,t]{
            uint64_t state[2]{};const auto address=reinterpret_cast<uint64_t>(bytes.data()+off);
            for(unsigned i=0;i<20000;++i) {
                if(t&1) {state[0]=1;aot_locked_xadd(state,address,nullptr);}
                else {aot_locked_inc(state,address,nullptr);if(state[1]!=state[0]+1)++bad;}
            }
        });
        for(auto&thread:workers)thread.join();
        uint64_t value;std::memcpy(&value,bytes.data()+off,8);CHECK(value==120000);CHECK(bad==0);
    }
    // A wider CAS must not lose concurrent aligned updates of neighbouring
    // bytes. Both values fit in one 16-byte granule and share its CAS storage.
    bytes.fill(0);std::thread neighbour([&]{
        auto* value=reinterpret_cast<uint32_t*>(bytes.data()+12);
        for(unsigned i=0;i<50000;++i)__atomic_fetch_add(value,1u,__ATOMIC_SEQ_CST);
    });
    for(unsigned i=0;i<50000;++i){uint64_t one=1;__remill_fetch_and_add_64(nullptr,reinterpret_cast<uint64_t>(bytes.data()+3),&one);}
    neighbour.join();uint64_t wide;uint32_t narrow;
    std::memcpy(&wide,bytes.data()+3,8);std::memcpy(&narrow,bytes.data()+12,4);
    CHECK(wide==50000);CHECK(narrow==50000);
    const pid_t child=fork();CHECK(child>=0);
    if(child==0){uint64_t one=1;__remill_fetch_and_add_64(nullptr,reinterpret_cast<uint64_t>(bytes.data()+13),&one);_exit(99);}
    int status=0;CHECK(waitpid(child,&status,0)==child);CHECK(WIFEXITED(status));CHECK(WEXITSTATUS(status)==77);
    std::printf("production atomic intrinsics + lowered IR PASS %u checks; 480000 concurrent RMWs, overlap and split rejection\n",checks);
}
