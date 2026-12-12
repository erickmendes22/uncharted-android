#include "../src/spider_aot/spider_cpu_wait.h"
#include <initializer_list>
#include <cassert>
#include <cstdio>

int main() {
    using namespace SpiderCpuWait;
    unsigned cases = 0;
    for (int result : {0, EAGAIN, EINTR, ETIMEDOUT, EINVAL}) {
        for (unsigned state : {0, 1, 2, 3, 4}) {
            for (auto gap : {0u, 1u, 23999u, 24000u, 24001u, 250000u}) {
                RenderRetry retry;
                retry.Completed(result, 1000000);
                const bool immediate = result == ETIMEDOUT && state == 1 && gap < SpinNs;
                assert(retry.Due(state, 1000000 + gap) == immediate);
                assert(!retry.Pending());
                assert(!retry.Due(1, 1000001 + gap));
                ++cases;
            }
        }
    }
    // A producer that changes the flag before the syscall must prevent sleep.
    alignas(4) std::uint32_t word = 2;
    errno = EDOM;
    assert(Park(&word, 1) == EAGAIN);
    assert(errno == EDOM);
    std::printf("Render retry: %u cases and state race passed\n", cases);
}
