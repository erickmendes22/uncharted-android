// SPDX-License-Identifier: GPL-2.0-or-later
// Same shader-IR producer and Info::RefreshFlatBuf for both backends. Build with
// BB_GUEST_AOT, or BB_SRT_INTERPRETER_TEST plus the legacy decoder/interpreter.
// Workload parameters are sensitivities, not an asserted captured SRT trace.
#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>

#include "common/logging/log.h"
#include "common/object_pool.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/passes/ir_passes.h"

#if !defined(BB_NATIVE_SRT) && !defined(BB_GUEST_AOT) && !defined(BB_SRT_INTERPRETER_TEST)
#error Select the native SRT backend or the legacy ARM interpreter host gate.
#endif

extern "C" { __thread sigjmp_buf* runtime_fault_recover = nullptr; }
void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
namespace Common::Log {
bool ShouldLog(Level) { return false; }
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) {}
}

namespace {
using namespace Shader;
using Op = IR::Opcode;
volatile sig_atomic_t faults = 0;

void Recover(int signal, siginfo_t*, void*) {
    if (!runtime_fault_recover) std::_Exit(128 + signal);
    faults = faults + 1;
    auto* point = runtime_fault_recover;
    runtime_fault_recover = nullptr;
    sigset_t set; sigemptyset(&set); sigaddset(&set, signal);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    siglongjmp(*point, 1);
}

void Hash(u64& h, u64 value) { h ^= value; h *= 0x100000001b3ULL; }
double Clock(clockid_t id) {
    timespec value{};
    if (clock_gettime(id, &value)) std::abort();
    return value.tv_sec * 1000.0 + value.tv_nsec * 1e-6;
}

struct Fixture {
    Common::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    Info info;
    IR::Program program{info};
    std::array<u32, 16> user{};
    std::array<std::array<u32, 2048>, 4> tables{};
    std::vector<std::pair<IR::Inst*, u32>> probes;
    std::vector<IR::Inst*> pointer_words;
    void* mapping = MAP_FAILED;
    size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));

    Fixture() {
        info.user_data = user;
        user[4] = 13; user[5] = 3;
        program.blocks.push_back(&block); program.post_order_blocks.push_back(&block);
        for (u32 table = 0; table < tables.size(); ++table)
            for (u32 word = 0; word < tables[table].size(); ++word)
                tables[table][word] = 0xA5A5A5A5u ^ (word * 0x9E3779B9u + table * 131u);
        Pointer(user.data(), tables[0].data());
    }
    ~Fixture() { if (mapping != MAP_FAILED) munmap(mapping, page * 2); }
    static void Pointer(u32* destination, const void* ptr) {
        const u64 tagged = reinterpret_cast<uintptr_t>(ptr) | 0xBEEF000000000000ULL;
        std::memcpy(destination, &tagged, 8);
    }
    IR::Value Inst(Op opcode, std::initializer_list<IR::Value> args) {
        block.AppendNewInst(opcode, args);
        return IR::Value{&block.back()};
    }
    IR::Value Imm(u32 v) { return IR::Value{v}; }
    IR::Value User(u32 index) {
        return Inst(Op::GetUserData, {IR::Value{static_cast<IR::ScalarReg>(index)}});
    }
    IR::Value Root() { return Inst(Op::CompositeConstructU32x2, {User(0), User(1)}); }
    IR::Value Read(IR::Value root, IR::Value offset, u32 expected, bool pointer = false) {
        auto value = Inst(Op::ReadConst, {root, offset});
        if (pointer) pointer_words.push_back(value.Inst());
        else probes.emplace_back(value.Inst(), expected);
        return value;
    }
    void Build(const std::string& kind, u32 words) {
        if (kind == "empty") {
            Optimization::FlattenExtendedUserdataPass(program); return;
        }
        auto root = Root();
        if (kind == "copy") {
            for (u32 i = 0; i < words; ++i) Read(root, Imm(i), tables[0][i]);
        } else if (kind == "window" || kind == "guarded") {
            auto lane = Inst(Op::LaneId, {});
            Inst(Op::ReadConst, {root, lane});
        } else if (kind == "tree") {
            for (u32 level = 0; level < 4; ++level) {
                for (u32 word = 0; word < words; ++word)
                    Read(root, Imm(word), tables[level][word]);
                if (level == 3) break;
                Pointer(tables[level].data() + words, tables[level + 1].data());
                const auto lo = Read(root, Imm(words), tables[level][words], true);
                const auto hi = Read(root, Imm(words + 1), tables[level][words + 1], true);
                root = Inst(Op::CompositeConstructU32x2, {lo, hi});
            }
        } else if (kind == "arithmetic") {
            for (u32 i = 0; i < words; ++i) {
                auto value = Inst(Op::IAdd32, {User(4), Imm(i)});
                value = Inst(Op::IMul32, {value, User(5)});
                value = Inst(Op::BitwiseXor32, {value, Imm(0x55)});
                value = Inst(Op::ShiftRightLogical32, {value, Imm(1)});
                value = Inst(Op::UMin32, {value, Imm(255)});
                const u32 result = std::min(((13u + i) * 3u ^ 0x55u) >> 1, 255u);
                Read(root, value, tables[0][result]);
            }
        } else std::abort();
        Optimization::FlattenExtendedUserdataPass(program);
        for (const auto& [inst, expected] : probes)
            if (info.flattened_ud_buf[inst->Flags<u16>()] != expected) std::abort();
        if (kind == "guarded") {
            mapping = mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (mapping == MAP_FAILED || page < ReadConstWindowDwords * sizeof(u32)) std::abort();
            auto* source = reinterpret_cast<u32*>(static_cast<char*>(mapping) + page) -
                           (ReadConstWindowDwords - 2);
            for (u32 i = 0; i < ReadConstWindowDwords; ++i) source[i] = tables[0][i];
            Pointer(user.data(), source);
            if (mprotect(static_cast<char*>(mapping) + page, page, PROT_NONE)) std::abort();
        }
        info.RefreshFlatBuf(); // equal warmup includes decode/fusion and fault recovery
        if (kind == "guarded") {
            if (faults != 3) std::abort();
            if (info.flattened_ud_buf.back() || info.flattened_ud_buf[info.flattened_ud_buf.size()-2])
                std::abort();
        }
    }

    u64 IrHash() const {
        std::unordered_map<const IR::Inst*, u32> ids;
        u32 next = 1;
        for (const auto& inst : block) ids.emplace(&inst, next++);
        u64 hash = 0xcbf29ce484222325ULL;
        for (const auto& inst : block) {
            Hash(hash, static_cast<u32>(inst.GetOpcode())); Hash(hash, inst.Flags<u64>());
            for (size_t i = 0; i < inst.NumArgs(); ++i) {
                const auto arg = inst.Arg(i);
                Hash(hash, static_cast<u32>(arg.Type()));
                if (arg.TryInst()) Hash(hash, ids.at(arg.Inst()));
                else if (arg.Type() == IR::Type::ScalarReg) Hash(hash, static_cast<u32>(arg.ScalarReg()));
                else Hash(hash, arg.U32());
            }
        }
        return hash;
    }

    u64 OutputHash() const {
        // Addresses differ between processes. Normalize only the explicitly
        // identified pointer words; every copied data word remains in the hash.
        u64 hash = 0xcbf29ce484222325ULL;
        for (u32 i = 16; i < info.flattened_ud_buf.size(); ++i) {
            const auto it = std::find_if(pointer_words.begin(), pointer_words.end(),
                [i](const IR::Inst* inst) { return inst->Flags<u16>() == i; });
            Hash(hash, it == pointer_words.end() ? info.flattened_ud_buf[i] :
                       (0x10000 + static_cast<u32>(it - pointer_words.begin())));
        }
        return hash;
    }
};

u32 Number(const char* value) {
    errno = 0; char* end = nullptr;
    const auto result = std::strtoul(value, &end, 10);
    if (errno || !end || *end || result == 0 || result > 1000000) std::abort();
    return static_cast<u32>(result);
}
double Percentile(std::vector<double> values, double q) {
    std::sort(values.begin(), values.end());
    return values[static_cast<size_t>((values.size() - 1) * q)];
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "usage: %s empty|copy|window|tree|arithmetic|guarded words walks batches\n", argv[0]);
        return 2;
    }
    const std::string kind = argv[1];
    const u32 words = Number(argv[2]), walks = Number(argv[3]), batches = Number(argv[4]);
    if (words > 1024) return 2;
    unsetenv("BB_SRT_FEX"); unsetenv("BB_SRT_COPY"); unsetenv("BB_SRT_CHECK");
    unsetenv("BB_SRT_STATS"); unsetenv("BB_DUMP_SHADERS"); unsetenv("BB_FLAT_PEEK");
    unsetenv("BB_RC_WINDOW");
    struct sigaction action{}; action.sa_sigaction = Recover; action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, nullptr) || sigaction(SIGBUS, &action, nullptr)) return 2;
    Fixture fixture; fixture.Build(kind, words);
    const u64 expected = fixture.OutputHash();
    const auto faults_before = faults;
    std::vector<double> cpu, wall;
    cpu.reserve(batches); wall.reserve(batches);
    for (u32 batch = 0; batch < batches; ++batch) {
        const double wall_begin = Clock(CLOCK_MONOTONIC);
        const double cpu_begin = Clock(CLOCK_PROCESS_CPUTIME_ID);
        for (u32 i = 0; i < walks; ++i) fixture.info.RefreshFlatBuf();
        cpu.push_back(Clock(CLOCK_PROCESS_CPUTIME_ID) - cpu_begin);
        wall.push_back(Clock(CLOCK_MONOTONIC) - wall_begin);
        if (fixture.OutputHash() != expected || runtime_fault_recover || faults != faults_before)
            std::abort();
    }
#if defined(BB_NATIVE_SRT) || defined(BB_GUEST_AOT)
    constexpr auto backend = "native-ir";
#else
    constexpr auto backend = "legacy-arm-interpreter";
#endif
    const double total_cpu = std::accumulate(cpu.begin(), cpu.end(), 0.0);
    const double total_wall = std::accumulate(wall.begin(), wall.end(), 0.0);
    std::printf("{\"backend\":\"%s\",\"case\":\"%s\",\"words\":%u,\"walks\":%u,"
        "\"batches\":%u,\"flat_dwords\":%zu,\"ud_bytes_per_walk\":%zu,"
        "\"ir_hash\":\"%016llx\",\"output_hash\":\"%016llx\",\"warmup_faults\":%d,"
        "\"cpu_ms_total\":%.9f,\"wall_ms_total\":%.9f,\"cpu_ms_per_batch\":%.9f,"
        "\"wall_ms_per_batch\":%.9f,\"cpu_p99_batch_ms\":%.9f,\"wall_p99_batch_ms\":%.9f",
        backend, kind.c_str(), words, walks, batches, fixture.info.flattened_ud_buf.size(),
        fixture.info.user_data.size_bytes(), static_cast<unsigned long long>(fixture.IrHash()),
        static_cast<unsigned long long>(expected), static_cast<int>(faults_before),
        total_cpu, total_wall, total_cpu / batches, total_wall / batches,
        Percentile(cpu, .99), Percentile(wall, .99));
    std::printf(",\"cpu_batches_ms\":[");
    for (size_t i = 0; i < cpu.size(); ++i) std::printf("%s%.9f", i ? "," : "", cpu[i]);
    std::printf("],\"wall_batches_ms\":[");
    for (size_t i = 0; i < wall.size(); ++i) std::printf("%s%.9f", i ? "," : "", wall[i]);
    std::puts("]}");
}
