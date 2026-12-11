// SPDX-License-Identifier: GPL-2.0-or-later
// This gate links the actual flattening producer, portable executor and cache
// codec. It deliberately supplies no guest_call, FEX, Xbyak or decoder symbols.
#include <array>
#include <cassert>
#include <csignal>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <source_location>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

#include "common/logging/log.h"
#include "common/object_pool.h"
#include "common/serdes.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/passes/srt_native.h"

#if !defined(BB_NATIVE_SRT) && !defined(BB_GUEST_AOT)
#error This gate must compile the portable native walker backend.
#endif

extern "C" {
__thread sigjmp_buf* runtime_fault_recover = nullptr;
}
void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
namespace Common::Log {
bool ShouldLog(Level) { return false; }
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) {}
} // namespace Common::Log

namespace {
using namespace Shader;
using Op = Srt::Opcode;
using IrOp = IR::Opcode;
size_t checks = 0;

void Check(bool value, std::source_location location = std::source_location::current()) {
    if (!value) {
        std::fprintf(stderr, "SRT check failed at %s:%u (after %zu checks)\n",
                     location.file_name(), location.line(), checks);
        std::abort();
    }
    ++checks;
}
void PutPointer(u32* words, const void* address) {
    const u64 tagged = reinterpret_cast<uintptr_t>(address) | 0xABCD000000000000ULL;
    std::memcpy(words, &tagged, sizeof(tagged));
}

struct Fixture {
    Common::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    Info info;
    IR::Program program{info};
    std::array<u32, 16> user{};
    std::array<u32, 1024> table{}, child{}, second{};
    std::vector<std::pair<IR::Inst*, u32>> expected;

    Fixture() {
        for (u32 i = 0; i < table.size(); ++i) {
            table[i] = 0x12345678u ^ (i * 0x9e3779b9u);
            child[i] = 0xE0D0C0B0u + i;
            second[i] = 0xA0B0C0D0u - i;
        }
        PutPointer(user.data(), table.data());
        PutPointer(user.data() + 2, second.data());
        user[4] = 17; user[5] = 3; user[6] = 5;
        info.user_data = user;
        program.blocks.push_back(&block);
        program.post_order_blocks.push_back(&block);
    }

    IR::Value Inst(IrOp opcode, std::initializer_list<IR::Value> args, u64 flags = 0) {
        block.AppendNewInst(opcode, args);
        block.back().SetFlags(flags);
        return IR::Value{&block.back()};
    }
    IR::Value Imm(u32 value) { return IR::Value{value}; }
    IR::Value User(u32 index) {
        return Inst(IrOp::GetUserData, {IR::Value{static_cast<IR::ScalarReg>(index)}});
    }
    IR::Value Root(u32 base = 0) {
        return Inst(IrOp::CompositeConstructU32x2, {User(base), User(base + 1)});
    }
    IR::Value Read(IR::Value base, IR::Value offset, u32 value, bool buffer = false) {
        IR::BufferInstInfo flags{};
        flags.sharp_source.Assign(1);
        auto result = Inst(buffer ? IrOp::ReadConstBuffer : IrOp::ReadConst,
                           {base, offset}, buffer ? flags.raw : 0);
        expected.emplace_back(result.Inst(), value);
        return result;
    }
    void Verify() const {
        for (const auto& [inst, value] : expected) {
            const u32 offset = inst->GetOpcode() == IrOp::ReadConstBuffer
                ? inst->Flags<IR::BufferInstInfo>().flatbuf_off_dw.Value()
                : inst->Flags<u16>();
            Check(offset >= 16 && offset < info.flattened_ud_buf.size());
            Check(info.flattened_ud_buf[offset] == value);
        }
    }
    void Generate() {
        Optimization::FlattenExtendedUserdataPass(program);
        Verify();
    }
};

u32 Arithmetic(IrOp opcode, u32 a, u32 b, u32 c = 0) {
    switch (opcode) {
    case IrOp::IAdd32: return a + b;
    case IrOp::ISub32: return a - b;
    case IrOp::IMul32: return a * b;
    case IrOp::ShiftLeftLogical32: return a << (b & 31);
    case IrOp::ShiftRightLogical32: return a >> (b & 31);
    case IrOp::BitwiseAnd32: return a & b;
    case IrOp::BitwiseOr32: return a | b;
    case IrOp::BitwiseXor32: return a ^ b;
    case IrOp::BitwiseNot32: return ~a;
    case IrOp::UMin32: return std::min(a, b);
    case IrOp::UMax32: return std::max(a, b);
    case IrOp::BitFieldUExtract: return (a >> (b & 31)) & ((1u << (c & 31)) - 1);
    default: std::abort();
    }
}

void TestProducerArithmetic() {
    const std::array binary{IrOp::IAdd32, IrOp::ISub32, IrOp::IMul32,
        IrOp::ShiftLeftLogical32, IrOp::ShiftRightLogical32, IrOp::BitwiseAnd32,
        IrOp::BitwiseOr32, IrOp::BitwiseXor32, IrOp::UMin32, IrOp::UMax32};
    // Real producer lowering: either input immediate, both variable, wraparound
    // and masked shift counts. The post-op mask bounds the actual source memory.
    for (const auto opcode : binary) for (u32 form = 0; form < 3; ++form) {
        Fixture f;
        const auto root = f.Root();
        const auto a = form == 0 ? f.Imm(3) : f.User(4);
        const auto b = form == 1 ? f.Imm(5) : f.User(5);
        auto result = f.Inst(opcode, {a, b});
        result = f.Inst(IrOp::BitwiseAnd32, {result, f.Imm(255)});
        u32 expected = Arithmetic(opcode, form == 0 ? 3 : f.user[4],
                                 form == 1 ? 5 : f.user[5]);
        if (opcode == IrOp::ShiftLeftLogical32 && form == 0)
            expected = 3u << ((f.user[5] << 3) & 31); // legacy sequence, intentionally retained
        f.Read(root, result, f.table[expected & 255]);
        f.Generate();
        Check(f.info.srt_info.walker_func != nullptr);
        // These real shader expressions encode their constants in the typed
        // operations; a separate Constant dispatch is never needed here.
        for (const auto& op : f.info.srt_info.walker_func->Instructions())
            Check(op.opcode != Op::Constant);
        const auto encoded = Srt::Encode(f.info.srt_info.walker_func,
                                         f.info.srt_info.flattened_bufsize_dw);
        const auto decoded = Srt::Decode(encoded);
        Check(decoded.valid && decoded.program);
        const auto before = f.info.flattened_ud_buf;
        f.info.flattened_ud_buf.assign(before.size(), 0);
        std::copy(f.user.begin(), f.user.end(), f.info.flattened_ud_buf.begin());
        decoded.program->Run(f.user.data(), f.info.flattened_ud_buf.data());
        Check(f.info.flattened_ud_buf == before);
        for (const u32 left : {0u, 1u, 17u, 0x80000000u, 0xffffffffu})
            for (const u32 right : {0u, 1u, 31u, 32u, 63u}) {
                f.user[4] = left; f.user[5] = right;
                u32 result_value = Arithmetic(opcode, form == 0 ? 3 : left,
                                             form == 1 ? 5 : right);
                if (opcode == IrOp::ShiftLeftLogical32 && form == 0)
                    result_value = 3u << ((right << 3) & 31);
                f.expected.front().second = f.table[result_value & 255];
                f.info.RefreshFlatBuf();
                f.Verify();
            }
    }
    for (u32 form = 0; form < 7; ++form) {
        Fixture f;
        const auto root = f.Root();
        const auto base = form & 1 ? f.Imm(0x1234) : f.User(4);
        const auto offset = form & 2 ? f.Imm(2) : f.User(5);
        const auto count = form & 4 ? f.Imm(4) : f.User(6);
        const auto result = f.Inst(IrOp::BitFieldUExtract, {base, offset, count});
        const u32 expected = Arithmetic(IrOp::BitFieldUExtract,
            form & 1 ? 0x1234 : f.user[4], form & 2 ? 2 : f.user[5],
            form & 4 ? 4 : f.user[6]);
        f.Read(root, result, f.table[expected]); f.Generate();
    }
    Fixture f;
    auto inverted = f.Inst(IrOp::BitwiseNot32, {f.User(4)});
    auto masked = f.Inst(IrOp::BitwiseAnd32, {inverted, f.Imm(255)});
    f.Read(f.Root(), masked, f.table[(~f.user[4]) & 255]);
    const auto first_lane = f.Inst(IrOp::ReadFirstLane, {f.User(5)});
    f.Read(f.Root(), first_lane, f.table[f.user[5]]);
    f.Generate();
}

void TestImmediateOperations() {
    struct Form { Op generic, immediate; bool constant_left; };
    const std::array forms{
        Form{Op::Add, Op::AddImmediate, false},
        Form{Op::Subtract, Op::SubtractImmediate, false},
        Form{Op::Subtract, Op::SubtractFromImmediate, true},
        Form{Op::Multiply, Op::MultiplyImmediate, false},
        Form{Op::ShiftLeft, Op::ShiftLeftImmediate, false},
        Form{Op::ShiftLeft, Op::ShiftLeftFromImmediate, true},
        Form{Op::ShiftRight, Op::ShiftRightImmediate, false},
        Form{Op::ShiftRight, Op::ShiftRightFromImmediate, true},
        Form{Op::And, Op::AndImmediate, false},
        Form{Op::Or, Op::OrImmediate, false},
        Form{Op::Xor, Op::XorImmediate, false},
        Form{Op::Minimum, Op::MinimumImmediate, false},
        Form{Op::Maximum, Op::MaximumImmediate, false},
    };
    const std::array values{0u, 1u, 17u, 31u, 32u, 63u, 0x80000000u, 0xffffffffu};
    std::array<u32, 256> data{};
    for (u32 i = 0; i < data.size(); ++i) data[i] = i ^ 0x13579BDFu;
    std::array<u32, 16> user{}; PutPointer(user.data(), data.data());
    for (const auto& form : forms) for (u32 constant : values) {
        const auto build = [&](bool immediate) {
            Srt::Builder builder;
            builder.Emit(Op::EnterPointerImmediate, 0);
            // Four byte-indexed loads compare every result bit, rather than
            // hiding differences behind one low-byte bounds mask.
            for (u32 byte = 0; byte < 4; ++byte) {
                if (!immediate && form.constant_left) builder.Emit(Op::Constant, constant);
                builder.Emit(Op::ReadFlat, 4);
                if (immediate) {
                    builder.Emit(form.immediate, constant);
                } else {
                    if (!form.constant_left) builder.Emit(Op::Constant, constant);
                    builder.Emit(form.generic);
                }
                builder.Emit(Op::Constant, byte * 8); builder.Emit(Op::ShiftRight);
                builder.Emit(Op::Constant, 255); builder.Emit(Op::And);
                builder.Emit(Op::CopyDynamic, 16 + byte);
            }
            builder.Emit(Op::LeavePointer);
            return builder.Finish(32);
        };
        const auto generic = build(false), immediate = build(true);
        Check(generic && immediate);
        Check(generic->InstructionCount() == immediate->InstructionCount() + 4);
        Check(generic->LoadCount() == immediate->LoadCount());
        const auto restored = Srt::Decode(Srt::Encode(immediate, 32));
        Check(restored.valid && restored.program);
        for (u32 value : values) {
            user[4] = value;
            std::array<u32, 32> a{}, b{}, c{};
            std::copy(user.begin(), user.end(), a.begin()); b = c = a;
            generic->Run(user.data(), a.data());
            immediate->Run(user.data(), b.data());
            restored.program->Run(user.data(), c.data());
            Check(a == b && b == c);
        }
        const std::array<Srt::Instruction, 2> underflow{{{form.immediate, constant}, {Op::End}}};
        Check(!Srt::Program::Create(underflow, 32));
        const std::array<Srt::Instruction, 3> invalid_operand{
            {{Op::Constant, 0}, {form.immediate, constant, 1}, {Op::End}}};
        Check(!Srt::Program::Create(invalid_operand, 32));
    }
}

void TestTreeWindowsAndCache() {
    Fixture f;
    const auto root = f.Root();
    for (u32 i = 0; i < 8; ++i) f.Read(root, f.Imm(i), f.table[i]);
    const auto duplicate = f.Read(root, f.Imm(2), f.table[2]);
    const auto buffer = f.Read(root, f.Imm(12), f.table[12], true);
    const auto from_buffer = f.Inst(IrOp::BitwiseAnd32, {buffer, f.Imm(31)});
    f.Read(root, from_buffer, f.table[f.table[12] & 31]);
    PutPointer(f.table.data() + 32, f.child.data());
    const auto lo = f.Read(root, f.Imm(32), f.table[32]);
    const auto hi = f.Read(root, f.Imm(33), f.table[33]);
    const auto nested = f.Inst(IrOp::CompositeConstructU32x2, {lo, hi});
    for (u32 i = 0; i < 4; ++i) f.Read(nested, f.Imm(i), f.child[i]);
    // A second nested pointer has a bind-time computed address.
    const auto dyn_offset = f.Inst(IrOp::IAdd32, {f.User(5), f.Imm(45)});
    PutPointer(f.table.data() + 48, f.child.data() + 16);
    const auto dlo = f.Read(root, dyn_offset, f.table[48]);
    const auto dhi = f.Read(root, f.Inst(IrOp::IAdd32, {dyn_offset, f.Imm(1)}), f.table[49]);
    const auto dynamic_child = f.Inst(IrOp::CompositeConstructU32x2, {dlo, dhi});
    f.Read(dynamic_child, f.User(6), f.child[21]);
    f.Read(f.Root(2), f.Imm(7), f.second[7]);
    const auto lane = f.Inst(IrOp::LaneId, {});
    const auto shifted = f.Inst(IrOp::ShiftRightLogical32, {lane, f.Imm(2)});
    const auto window_offset = f.Inst(IrOp::IAdd32, {shifted, f.Imm(7)});
    const auto window = f.Inst(IrOp::ReadConst, {root, window_offset});
    f.Generate();
    Check(duplicate.Inst()->Flags<u16>() == f.expected[2].first->Flags<u16>());
    const u32 window_flags = window.Inst()->Flags<u32>();
    Check((window_flags & ReadConstWindowFlag) != 0);
    Check((window_flags >> ReadConstWindowExtraShift) == 7);
    const u32 start = window_flags & 0xffff;
    for (u32 i = 0; i < ReadConstWindowDwords + 7; ++i)
        Check(f.info.flattened_ud_buf[start + i] == f.table[i]);
    bool fused = false, window_copy = false;
    for (const auto& op : f.info.srt_info.walker_func->Instructions()) {
        fused |= op.opcode == Op::CopyImmediate && op.c >= 8;
        window_copy |= op.opcode == Op::CopyImmediate && op.b == start &&
                       op.c == ReadConstWindowDwords + 7;
    }
    Check(fused && window_copy);

    Serialization::Archive ar;
    f.info.srt_info.Serialize(ar);
    Serialization::Writer{ar}.Write(u32{0xDEADBEEF});
    const auto bytes = ar.TakeOff();
    Serialization::Archive read{std::vector<u8>{bytes}};
    PersistentSrtInfo restored;
    Check(restored.Deserialize(read));
    u32 sentinel = 0; Serialization::Reader{read}.Read(sentinel);
    Check(sentinel == 0xDEADBEEF && read.RemainingBytes() == 0);
    const auto before = f.info.flattened_ud_buf;
    f.info.srt_info = restored;
    f.info.RefreshFlatBuf();
    Check(f.info.flattened_ud_buf == before);

    // Shared ownership survives the metadata object's destruction/copy. The
    // worker consumes this same typed handle; no executable memory is involved.
    auto retained = restored.walker_func;
    restored = {};
    f.info.srt_info = {};
    retained->Run(f.user.data(), f.info.flattened_ud_buf.data());
    Check(f.info.flattened_ud_buf == before);
    for (size_t length = 0; length < bytes.size() - sizeof(u32); ++length) {
        Serialization::Archive truncated{std::vector<u8>{bytes.begin(), bytes.begin() + length}};
        PersistentSrtInfo rejected;
        Check(!rejected.Deserialize(truncated));
    }
}

void TestValidationAndArithmeticEdges() {
    Fixture empty;
    empty.Generate();
    Check(!empty.info.srt_info.walker_func && empty.info.flattened_ud_buf.size() == 16);
    const auto encoded_empty = Srt::Encode({}, 16);
    Check(Srt::Decode(encoded_empty).valid && !Srt::Decode(encoded_empty).program);
    for (u32 mutation = 0; mutation < 24; ++mutation) {
        if (mutation >= 16 && mutation < 20) continue; // valid flat-size changes are not corruption
        auto corrupt = encoded_empty; corrupt[mutation] ^= 0x80;
        Check(!Srt::Decode(corrupt).valid);
    }
    auto invalid_flat = encoded_empty;
    invalid_flat[16] = invalid_flat[17] = invalid_flat[18] = invalid_flat[19] = 0;
    Check(!Srt::Decode(invalid_flat).valid);
    const std::array<u8, 8> legacy{0x48, 0x8B, 0x3F, 0x45, 0x31, 0xD2, 0xC3, 0x90};
    Check(!Srt::Decode(legacy).valid);
    const auto reject = [](std::initializer_list<Srt::Instruction> ops) {
        Check(!Srt::Program::Create(std::span{ops.begin(), ops.size()}, 32));
    };
    reject({{Op::LeavePointer}, {Op::End}});
    reject({{Op::Add}, {Op::End}});
    reject({{Op::Constant, 1}, {Op::End}});
    reject({{Op::EnterPointerImmediate, 0}, {Op::End}});
    reject({{Op::ReadFlat, 32}, {Op::End}});
    reject({{Op::CopyDynamic, 16}, {Op::End}});
    reject({{Op::EnterPointerImmediate, 0}, {Op::CopyImmediate, 0, 31, 2},
            {Op::LeavePointer}, {Op::End}});
    reject({{Op::EnterPointerImmediate, 0}, {Op::CopyImmediate, 0, 16, 0},
            {Op::LeavePointer}, {Op::End}});
    reject({{Op::EnterPointerImmediate, 0xffffffffu}, {Op::LeavePointer}, {Op::End}});
    reject({{Op::End}, {Op::End}});
    reject({{static_cast<Op>(999)}, {Op::End}});
    reject({{Op::End, 1}});

    std::array<u32, 64> data{};
    for (u32 i = 0; i < data.size(); ++i) data[i] = i ^ 0x12345678;
    std::array<u32, 16> user{}; PutPointer(user.data(), data.data() + 8);
    std::array<u32, 32> flat{};
    Srt::Builder b;
    b.Emit(Op::EnterPointerImmediate, 0);
    // Dynamic dword->byte conversion wraps in 32 bits, then zero-extends.
    b.Emit(Op::Constant, 0x40000005u); b.Emit(Op::CopyDynamic, 16);
    b.Copy(0x40000001u, 17); // immediate dword shift also wraps before its displacement check
    b.Emit(Op::Constant, 0xffffffffu); b.Emit(Op::Constant, 6); b.Emit(Op::Add);
    b.Emit(Op::CopyDynamic, 18);
    b.Emit(Op::Constant, 0xffffffffu); b.Emit(Op::Constant, 32); b.Emit(Op::ShiftRight);
    b.Emit(Op::Constant, 31); b.Emit(Op::And); b.Emit(Op::CopyDynamic, 19);
    b.Emit(Op::Constant, 0xFFFFFFFFu); b.Emit(Op::Constant, 0); b.Emit(Op::Constant, 32);
    b.Emit(Op::Extract); b.Emit(Op::CopyDynamic, 20);
    b.Emit(Op::LeavePointer);
    auto p = b.Finish(flat.size()); Check(p != nullptr); p->Run(user.data(), flat.data());
    Check(flat[16] == data[13] && flat[17] == data[9] && flat[18] == data[13]);
    Check(flat[19] == data[39] && flat[20] == data[8]);

    Srt::Builder deep;
    deep.Emit(Op::EnterPointerImmediate, 0);
    for (u32 i = 0; i < 96; ++i) deep.Emit(Op::Constant, 1);
    for (u32 i = 1; i < 96; ++i) deep.Emit(Op::Add);
    deep.Emit(Op::Constant, 31); deep.Emit(Op::And); deep.Emit(Op::CopyDynamic, 16);
    deep.Emit(Op::LeavePointer);
    auto large_stack = deep.Finish(flat.size()); Check(large_stack != nullptr);
    large_stack->Run(user.data(), flat.data()); Check(flat[16] == data[8]);
}

volatile sig_atomic_t faults = 0;
void Recover(int sig, siginfo_t*, void*) {
    if (!runtime_fault_recover) std::_Exit(128 + sig);
    faults = faults + 1;
    auto* recover = runtime_fault_recover;
    runtime_fault_recover = nullptr;
    sigset_t set; sigemptyset(&set); sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    siglongjmp(*recover, 1);
}

void TestFaultRecoveryAndConcurrency() {
    struct sigaction handler{};
    handler.sa_sigaction = Recover; handler.sa_flags = SA_SIGINFO;
    sigemptyset(&handler.sa_mask);
    Check(sigaction(SIGSEGV, &handler, nullptr) == 0);
    Check(sigaction(SIGBUS, &handler, nullptr) == 0);
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* mapped = static_cast<u32*>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Check(mapped != MAP_FAILED);
    for (size_t i = 0; i < page / 2; ++i) mapped[i] = static_cast<u32>(i + 100);
    std::array<u32, 16> user{};
    PutPointer(user.data(), mapped + page / 4 - 2);
    std::array<u32, 32> flat{};
    Srt::Builder builder;
    builder.Emit(Op::EnterPointerImmediate, 0); builder.Copy(0, 16, 4);
    builder.Emit(Op::LeavePointer);
    auto program = builder.Finish(flat.size()); Check(program != nullptr);
    Check(mprotect(reinterpret_cast<char*>(mapped) + page, page, PROT_NONE) == 0);
    sigjmp_buf outer;
    runtime_fault_recover = &outer;
    const auto before_faults = faults;
    program->Run(user.data(), flat.data());
    Check(runtime_fault_recover == &outer);
    runtime_fault_recover = nullptr;
    Check(faults - before_faults == 3); // bulk fails, then two individual words fail
    Check(flat[16] == mapped[page / 4 - 2] && flat[17] == mapped[page / 4 - 1]);
    Check(flat[18] == 0 && flat[19] == 0);
    Check(mprotect(reinterpret_cast<char*>(mapped) + page, page, PROT_READ | PROT_WRITE) == 0);
    mapped[page / 4] = 77; mapped[page / 4 + 1] = 88;
    const auto after_faults = faults;
    program->Run(user.data(), flat.data());
    Check(faults == after_faults && flat[18] == 0 && flat[19] == 0);
    // Fault state is session-local as in the ARM interpreter; cache restore
    // executes fresh loads against the current memory, not stale zero flags.
    auto restored = Srt::Decode(Srt::Encode(program, flat.size()));
    Check(restored.valid); restored.program->Run(user.data(), flat.data());
    Check(flat[18] == 77 && flat[19] == 88);
    Srt::Builder pointer_builder;
    pointer_builder.Emit(Op::EnterPointerImmediate, 0); pointer_builder.Copy(0, 16);
    pointer_builder.Emit(Op::LeavePointer);
    auto pointer_program = pointer_builder.Finish(flat.size()); Check(pointer_program != nullptr);
    Check(mprotect(mapped, page, PROT_NONE) == 0);
    const auto before_pointer_faults = faults;
    pointer_program->Run(mapped, flat.data());
    Check(faults - before_pointer_faults == 2 && flat[16] == 0);
    Check(mprotect(mapped, page, PROT_READ | PROT_WRITE) == 0);
    std::array<u32, 4> pointer_data{123, 456, 789, 10};
    PutPointer(mapped, pointer_data.data());
    const auto after_pointer_faults = faults;
    pointer_program->Run(mapped, flat.data());
    Check(faults == after_pointer_faults && flat[16] == 0);
    auto pointer_restored = Srt::Decode(Srt::Encode(pointer_program, flat.size()));
    Check(pointer_restored.valid); pointer_restored.program->Run(mapped, flat.data());
    Check(flat[16] == pointer_data[0]);
    Check(munmap(mapped, page * 2) == 0);

    std::array<std::thread, 4> workers;
    for (u32 i = 0; i < workers.size(); ++i) workers[i] = std::thread([&, i] {
        std::array<u32, 4> data{i + 1, i + 2, i + 3, i + 4};
        std::array<u32, 16> local_user{}; PutPointer(local_user.data(), data.data());
        std::array<u32, 32> local_flat{};
        for (u32 repeat = 0; repeat < 128; ++repeat) {
            restored.program->Run(local_user.data(), local_flat.data());
            assert(std::equal(data.begin(), data.end(), local_flat.begin() + 16));
            assert(runtime_fault_recover == nullptr);
        }
    });
    for (auto& worker : workers) worker.join();
    Check(true);
}
} // namespace

int main() {
    setenv("BB_SRT_FEX", "1", 1); // Must not select or even link a guest fallback in AOT.
    unsetenv("BB_DUMP_SHADERS"); unsetenv("BB_RC_WINDOW"); unsetenv("BB_FLAT_PEEK");
    TestProducerArithmetic();
    TestImmediateOperations();
    TestTreeWindowsAndCache();
    TestValidationAndArithmeticEdges();
    TestFaultRecoveryAndConcurrency();
    std::printf("PASS: %zu native SRT producer/execute/cache/fault checks\n", checks);
}
