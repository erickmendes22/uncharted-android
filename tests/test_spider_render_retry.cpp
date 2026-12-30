#include "../src/spider_aot/spider_cpu_wait.h"
#include <initializer_list>
#include <cassert>
#include <cstdio>

int main() {
    using namespace SpiderCpuWait;
    unsigned cases = 0;
    for (int wake : {0, EINTR, EAGAIN, EINVAL}) {
        ResultBackoff b;
        for (int i=0; i<100; ++i) {
            assert(b.Budget() == (i<2 ? 150000 : i<4 ? 300000 : 600000));
            b.Complete(ETIMEDOUT);
        }
        b.Complete(wake);
        assert(b.Budget()==ResultRetryNs);
    }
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
    for (bool retry : {false, true}) {
        for (int result : {0, EAGAIN, EINTR, ETIMEDOUT, EINVAL}) {
            for (unsigned stop = 0; stop <= 22; ++stop) {
                unsigned spins = 0, checks = 0, calls = 0;
                const unsigned n = RenderIdleBurst([&]{return checks++ < stop;},
                    [&]{++spins;}, [&]{++calls;return result;}, retry);
                const unsigned budget = retry ? 0 : 16;
                assert(spins == (stop < budget ? stop : budget));
                const unsigned remaining = stop - spins;
                const unsigned limit = result == ETIMEDOUT ? 4 : 1;
                assert(calls == n && n == (remaining < limit ? remaining : limit));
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
