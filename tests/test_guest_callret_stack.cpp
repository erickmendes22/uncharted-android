// Run as an AArch64 Linux executable (native or qemu-aarch64).
#include "../src/guest_callret_stack.h"
#include <cassert>
#include <csignal>
#include <cstdlib>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

namespace {
constexpr std::size_t Size = 4u << 20;
std::uintptr_t base;
volatile sig_atomic_t recovered;
void recover(int, siginfo_t* info, void* raw) {
    auto& regs = static_cast<ucontext_t*>(raw)->uc_mcontext.regs;
    if (info->si_code != SEGV_ACCERR || !GuestCallRet::AtBoundary(
            base, Size, regs[25], reinterpret_cast<std::uintptr_t>(info->si_addr))) _exit(90);
    regs[25] = GuestCallRet::Initial(base, Size);
    recovered = recovered + 1;
}
std::uintptr_t push(std::uintptr_t cursor) {
    asm volatile("mov x25, %1\n stp xzr, xzr, [x25, #-16]!\n mov %0, x25"
                 : "=r"(cursor) : "r"(cursor) : "x25", "memory");
    return cursor;
}
std::uintptr_t pop(std::uintptr_t cursor) {
    asm volatile("mov x25, %1\n ldp x9, x10, [x25], #16\n mov %0, x25"
                 : "=r"(cursor) : "r"(cursor) : "x25", "x9", "x10", "memory");
    return cursor;
}
}

int main() {
    base = reinterpret_cast<std::uintptr_t>(GuestCallRet::Allocate(Size));
    assert(base);
    auto child = fork();
    assert(child >= 0);
    if (!child) { push(base); _exit(99); }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    struct sigaction action{};
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = recover;
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGSEGV, &action, nullptr) == 0);
    const auto initial = GuestCallRet::Initial(base, Size);
    assert(push(base) == initial - 16);
    assert(pop(base + Size) == initial + 16);
    assert(recovered == 2);
    assert(!GuestCallRet::AtBoundary(base, Size, initial, base - 16));
    assert(!GuestCallRet::AtBoundary(base, Size, base, base - 4096));
    assert(munmap(reinterpret_cast<void*>(base - GuestCallRet::Guard), Size + 2 * GuestCallRet::Guard) == 0);
}
