// Standalone: cc -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread
#include "../src/runtime_memory.c"
#include <assert.h>

int main(void) {
    static Vma maps[512];
    vmas = maps;
    vma_count = sizeof(maps) / sizeof(*maps);
    for (unsigned i = 0; i < vma_count; ++i) {
        uintptr_t a = 0x1000000000ULL + i * 65536;
        maps[i] = (Vma){a, a + ((i % 4) ? 65536 : 32768),
                        i % 7 ? KIND_DIRECT : KIND_RESERVED, 0, 0, 0};
    }
    unsigned state = 71;
    for (unsigned round = 0; round < 80; ++round) {
        for (unsigned j = 0; j < 12000; ++j) {
            state = state * 1664525u + 1013904223u;
            uintptr_t addr = maps[(state >> 16) % vma_count].start + (state & 65535);
            uint64_t bytes = (j % 2) ? 96 : (state >> 12);
            assert(runtime_memory_is_mapped(addr, bytes) == covered(addr, addr + bytes, 0));
            runtime_disabled_optimizations = 1;
            uint64_t limit = runtime_memory_clamp(addr, bytes);
            uintptr_t a=0,b=0,c=0,d=0;
            int mapped=0,actual=0;
            int found = runtime_memory_region(addr,&a,&b,&mapped);
            runtime_disabled_optimizations = 0;
            assert(runtime_memory_clamp(addr, bytes) == limit);
            assert(runtime_memory_region(addr,&c,&d,&actual) == found);
            assert(a == c && b == d && mapped == actual);
        }
        assert(runtime_memory_is_mapped(maps[1].start, 1) == (round % 2 == 0));
        write_lock();
        maps[1].kind = round % 2 ? KIND_DIRECT : KIND_RESERVED;
        assert(runtime_memory_is_mapped(maps[1].start, 1) == (round % 2 != 0));
        write_unlock();
        assert(runtime_memory_is_mapped(maps[1].start, 1) == (round % 2 != 0));
    }
    puts("PASS: mapping cache, holes, reserved regions, span and generation changes");
}
