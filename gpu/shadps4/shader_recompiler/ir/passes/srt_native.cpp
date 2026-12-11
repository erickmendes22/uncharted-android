// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(BB_NATIVE_SRT) || defined(BB_GUEST_AOT)

#include "shader_recompiler/ir/passes/srt.h"
#include "common/serdes.h"
#include "common/shader_cache_version.h"

#include <algorithm>
#include <array>
#include <csetjmp>
#include <cstdlib>
#include <cstring>
#include <limits>

extern "C" __thread sigjmp_buf* runtime_fault_recover;

namespace Shader::Srt {
namespace {

constexpr std::array<u8, 8> Magic{'B', 'B', 'S', 'R', 'T', 'I', 'R', 0};
constexpr u32 Version = Common::ShaderCacheVersion::NativeSrt;
constexpr u32 ByteOrder = 0x01020304;
constexpr size_t HeaderBytes = 24;
constexpr size_t InstructionBytes = 16;
constexpr u32 MaxInstructions = 1u << 20;
constexpr u32 MaxLoads = 1u << 20;
constexpr u32 MaxStack = 1u << 16;

bool ValidFlatSize(u32 size) { return size >= 16 && size <= 0x10000; }

intptr_t ImmediateDisplacement(u32 dword) {
    // Immediate offsets in the old emitter occupy a signed 32-bit displacement.
    // Dynamic offsets instead wrap their dword shift in u32 and zero-extend it.
    return static_cast<s32>(dword << 2);
}

bool ContiguousImmediateRange(u32 start, u32 count) {
    return count && (start << 2) <= static_cast<u32>(std::numeric_limits<s32>::max()) &&
           static_cast<s64>(ImmediateDisplacement(start)) +
                            (static_cast<s64>(count) - 1) * 4 <=
                        std::numeric_limits<s32>::max();
}

void Append32(std::vector<u8>& out, u32 value) {
    for (u32 shift = 0; shift != 32; shift += 8) out.push_back(static_cast<u8>(value >> shift));
}

u32 Read32(std::span<const u8> bytes, size_t offset) {
    return u32{bytes[offset]} | (u32{bytes[offset + 1]} << 8) |
           (u32{bytes[offset + 2]} << 16) | (u32{bytes[offset + 3]} << 24);
}

enum class FaultSite : u8 { None, Load, Block };

// Guest addresses can deliberately fault, including zero after a stale pointer
// load. This is the runtime's hardware-fault boundary, not a C++ nonnull contract.
// Keep UBSan on the IR/stack/range machinery and ASan on these memory accesses;
// only UBSan's memcpy nonnull precondition is inapplicable to speculative reads.
// noinline also prevents those assumptions from escaping into the caller.
__attribute__((noinline, no_sanitize("undefined")))
u64 SpeculativeLoad(uintptr_t address, bool wide) {
    if (wide) {
        u64 value;
        std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
        return value;
    }
    u32 value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}

__attribute__((noinline, no_sanitize("undefined")))
void SpeculativeCopy(u32* destination, uintptr_t source, size_t bytes) {
    std::memcpy(destination, reinterpret_cast<const void*>(source), bytes);
}

} // namespace

std::shared_ptr<Program> Program::Create(std::span<const Instruction> instructions,
                                       u32 flat_dwords) {
    if (!ValidFlatSize(flat_dwords) || instructions.empty() ||
        instructions.size() > MaxInstructions || instructions.back().opcode != Opcode::End) {
        return {};
    }
    auto program = std::make_shared<Program>();
    program->flat_dwords = flat_dwords;
    program->operations.reserve(instructions.size());
    u32 values = 0, pointers = 0, loads = 0;
    for (size_t i = 0; i < instructions.size(); ++i) {
        const auto& op = instructions[i];
        u32 read_values = 0, write_values = 0, added_loads = 0;
        bool plain = false;
        switch (op.opcode) {
        case Opcode::Constant:
            if (op.b || op.c) return {};
            write_values = 1;
            break;
        case Opcode::ReadFlat:
            if (op.a >= flat_dwords || op.b || op.c) return {};
            write_values = added_loads = 1;
            break;
        case Opcode::Add:
        case Opcode::Subtract:
        case Opcode::Multiply:
        case Opcode::ShiftLeft:
        case Opcode::ShiftRight:
        case Opcode::And:
        case Opcode::Or:
        case Opcode::Xor:
        case Opcode::Minimum:
        case Opcode::Maximum:
            read_values = 2;
            write_values = 1;
            plain = true;
            break;
        case Opcode::Not:
            read_values = write_values = 1;
            plain = true;
            break;
        case Opcode::AddImmediate:
        case Opcode::SubtractImmediate:
        case Opcode::SubtractFromImmediate:
        case Opcode::MultiplyImmediate:
        case Opcode::ShiftLeftImmediate:
        case Opcode::ShiftLeftFromImmediate:
        case Opcode::ShiftRightImmediate:
        case Opcode::ShiftRightFromImmediate:
        case Opcode::AndImmediate:
        case Opcode::OrImmediate:
        case Opcode::XorImmediate:
        case Opcode::MinimumImmediate:
        case Opcode::MaximumImmediate:
            if (op.b || op.c) return {};
            read_values = write_values = 1;
            break;
        case Opcode::Extract:
            read_values = 3;
            write_values = 1;
            plain = true;
            break;
        case Opcode::EnterPointerImmediate:
            if (op.b || op.c || !ContiguousImmediateRange(op.a, 1)) return {};
            ++pointers;
            added_loads = 1;
            break;
        case Opcode::EnterPointerDynamic:
            read_values = 1;
            ++pointers;
            added_loads = 1;
            plain = true;
            break;
        case Opcode::LeavePointer:
            if (!pointers) return {};
            --pointers;
            plain = true;
            break;
        case Opcode::CopyImmediate:
            if (!pointers || !ContiguousImmediateRange(op.a, op.c) ||
                op.b > flat_dwords || op.c > flat_dwords - op.b) return {};
            added_loads = op.c;
            break;
        case Opcode::CopyDynamic:
            if (!pointers || op.a >= flat_dwords || op.b || op.c) return {};
            read_values = added_loads = 1;
            break;
        case Opcode::End:
            if (i + 1 != instructions.size() || values || pointers) return {};
            plain = true;
            break;
        default:
            return {};
        }
        if ((plain && (op.a || op.b || op.c)) || values < read_values ||
            added_loads > MaxLoads - loads) return {};
        values = values - read_values + write_values;
        if (values > MaxStack || pointers > MaxStack) return {};
        program->value_stack_size = std::max(program->value_stack_size, values);
        program->pointer_stack_size = std::max(program->pointer_stack_size, pointers);
        program->operations.push_back({op, ImmediateDisplacement(op.a), loads});
        loads += added_loads;
    }
    program->load_count = loads;
    program->zero_loads = std::make_unique<std::atomic<u8>[]>(loads);
    program->scalar_copies = std::make_unique<std::atomic<u8>[]>(instructions.size());
    for (u32 i = 0; i < loads; ++i) program->zero_loads[i].store(0, std::memory_order_relaxed);
    for (size_t i = 0; i < instructions.size(); ++i)
        program->scalar_copies[i].store(0, std::memory_order_relaxed);
    return program;
}

std::vector<Instruction> Program::Instructions() const {
    std::vector<Instruction> result;
    result.reserve(operations.size());
    for (const auto& op : operations) result.push_back(op.instruction);
    return result;
}

void Builder::Copy(u32 source_dword, u32 flat_dword, u32 count) {
    if (!instructions.empty()) {
        auto& previous = instructions.back();
        if (previous.opcode == Opcode::CopyImmediate &&
            u64{previous.a} + previous.c == source_dword &&
            u64{previous.b} + previous.c == flat_dword &&
            u64{previous.c} + count <= std::numeric_limits<u32>::max() &&
            ContiguousImmediateRange(previous.a, previous.c + count)) {
            previous.c += count;
            return;
        }
    }
    Emit(Opcode::CopyImmediate, source_dword, flat_dword, count);
}

std::shared_ptr<Program> Builder::Finish(u32 flat_dwords) {
    Emit(Opcode::End);
    return Program::Create(instructions, flat_dwords);
}

void Program::Run(const u32* user_data, u32* flat) const {
    // Normal programs need no allocation per walk. Deeper validated expressions
    // retain support without the fixed 64-slot stack of the old ISA interpreter.
    std::array<u32, 64> local_values;
    std::array<uintptr_t, 64> local_pointers;
    const auto extra_values = value_stack_size > local_values.size()
        ? std::make_unique_for_overwrite<u32[]>(value_stack_size) : nullptr;
    const auto extra_pointers = pointer_stack_size > local_pointers.size()
        ? std::make_unique_for_overwrite<uintptr_t[]>(pointer_stack_size) : nullptr;
    u32* const values = extra_values ? extra_values.get() : local_values.data();
    uintptr_t* const pointers = extra_pointers ? extra_pointers.get() : local_pointers.data();
    volatile size_t current_op = 0;
    volatile u32 current_load = 0;
    volatile FaultSite fault_site = FaultSite::None;
    // Each retry permanently zeros one load or disables one block copy. The
    // shared state is atomic because the same shader can run on several workers.
    for (size_t attempt = 0; attempt <= load_count + operations.size(); ++attempt) {
        sigjmp_buf recovery;
        sigjmp_buf* const saved = runtime_fault_recover;
        if (sigsetjmp(recovery, 0)) {
            runtime_fault_recover = saved;
            if (fault_site == FaultSite::Block) {
                scalar_copies[current_op].store(1, std::memory_order_relaxed);
            } else if (fault_site == FaultSite::Load) {
                zero_loads[current_load].store(1, std::memory_order_relaxed);
            } else {
                // Stores/invalid output buffers and bugs are not speculative
                // guest loads. Never hide them or fall back to a guest engine.
                std::abort();
            }
            continue;
        }
        runtime_fault_recover = &recovery;
        u32 value_top = 0, pointer_top = 0;
        uintptr_t pointer = reinterpret_cast<uintptr_t>(user_data);
        for (size_t i = 0; i < operations.size(); ++i) {
            current_op = i;
            fault_site = FaultSite::None;
            const auto& operation = operations[i];
            const auto& op = operation.instruction;
            // Keep the small state/zero check in the scalar-copy loop even as
            // the arithmetic switch grows. The memory primitive itself stays
            // noinline to preserve its explicit speculative-fault boundary.
            const auto load = [&](uintptr_t address, u32 slot, bool wide)
                __attribute__((always_inline)) -> u64 {
                if (zero_loads[slot].load(std::memory_order_relaxed)) return 0;
                current_load = slot;
                fault_site = FaultSite::Load;
                std::atomic_signal_fence(std::memory_order_seq_cst);
                const u64 result = SpeculativeLoad(address, wide);
                std::atomic_signal_fence(std::memory_order_seq_cst);
                fault_site = FaultSite::None;
                return result;
            };
            switch (op.opcode) {
            case Opcode::Constant: values[value_top++] = op.a; break;
            case Opcode::ReadFlat:
                values[value_top++] = static_cast<u32>(load(
                    reinterpret_cast<uintptr_t>(flat + op.a), operation.fault_slot, false));
                break;
            case Opcode::Not: values[value_top - 1] = ~values[value_top - 1]; break;
            case Opcode::Extract: {
                const u32 count = values[--value_top] & 31;
                const u32 offset = values[--value_top] & 31;
                values[value_top - 1] = (values[value_top - 1] >> offset) & ((1u << count) - 1);
                break;
            }
            case Opcode::Add: {
                const u32 right = values[--value_top];
                values[value_top - 1] += right;
                break;
            }
            case Opcode::Subtract: {
                const u32 right = values[--value_top];
                values[value_top - 1] -= right;
                break;
            }
            case Opcode::Multiply: {
                const u32 right = values[--value_top];
                values[value_top - 1] *= right;
                break;
            }
            case Opcode::ShiftLeft: {
                const u32 right = values[--value_top];
                values[value_top - 1] <<= (right & 31);
                break;
            }
            case Opcode::ShiftRight: {
                const u32 right = values[--value_top];
                values[value_top - 1] >>= (right & 31);
                break;
            }
            case Opcode::And: {
                const u32 right = values[--value_top];
                values[value_top - 1] &= right;
                break;
            }
            case Opcode::Or: {
                const u32 right = values[--value_top];
                values[value_top - 1] |= right;
                break;
            }
            case Opcode::Xor: {
                const u32 right = values[--value_top];
                values[value_top - 1] ^= right;
                break;
            }
            case Opcode::Minimum: {
                const u32 right = values[--value_top];
                values[value_top - 1] = std::min(values[value_top - 1], right);
                break;
            }
            case Opcode::Maximum: {
                const u32 right = values[--value_top];
                values[value_top - 1] = std::max(values[value_top - 1], right);
                break;
            }
            case Opcode::AddImmediate: values[value_top - 1] += op.a; break;
            case Opcode::SubtractImmediate: values[value_top - 1] -= op.a; break;
            case Opcode::SubtractFromImmediate:
                values[value_top - 1] = op.a - values[value_top - 1]; break;
            case Opcode::MultiplyImmediate: values[value_top - 1] *= op.a; break;
            case Opcode::ShiftLeftImmediate: values[value_top - 1] <<= (op.a & 31); break;
            case Opcode::ShiftLeftFromImmediate:
                values[value_top - 1] = op.a << (values[value_top - 1] & 31); break;
            case Opcode::ShiftRightImmediate: values[value_top - 1] >>= (op.a & 31); break;
            case Opcode::ShiftRightFromImmediate:
                values[value_top - 1] = op.a >> (values[value_top - 1] & 31); break;
            case Opcode::AndImmediate: values[value_top - 1] &= op.a; break;
            case Opcode::OrImmediate: values[value_top - 1] |= op.a; break;
            case Opcode::XorImmediate: values[value_top - 1] ^= op.a; break;
            case Opcode::MinimumImmediate:
                values[value_top - 1] = std::min(values[value_top - 1], op.a); break;
            case Opcode::MaximumImmediate:
                values[value_top - 1] = std::max(values[value_top - 1], op.a); break;
            case Opcode::EnterPointerImmediate:
            case Opcode::EnterPointerDynamic: {
                const uintptr_t offset = op.opcode == Opcode::EnterPointerImmediate
                    ? static_cast<uintptr_t>(operation.displacement)
                    : static_cast<u32>(values[--value_top] << 2);
                pointers[pointer_top++] = pointer;
                pointer = load(pointer + offset, operation.fault_slot, true) & 0xFFFFFFFFFFFFULL;
                break;
            }
            case Opcode::LeavePointer: pointer = pointers[--pointer_top]; break;
            case Opcode::CopyImmediate:
                if (op.c > 1 && !scalar_copies[i].load(std::memory_order_relaxed)) {
                    fault_site = FaultSite::Block;
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                    SpeculativeCopy(flat + op.b, pointer + operation.displacement,
                                    size_t{op.c} * sizeof(u32));
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                    fault_site = FaultSite::None;
                } else {
                    for (u32 word = 0; word < op.c; ++word) {
                        const u32 value = static_cast<u32>(load(
                            pointer + operation.displacement + size_t{word} * sizeof(u32),
                            operation.fault_slot + word, false));
                        flat[op.b + word] = value;
                    }
                }
                break;
            case Opcode::CopyDynamic: {
                const u32 byte_offset = values[--value_top] << 2;
                const u32 value = static_cast<u32>(load(pointer + byte_offset,
                                                       operation.fault_slot, false));
                flat[op.a] = value;
                break;
            }
            case Opcode::End:
                runtime_fault_recover = saved;
                return;
            }
        }
        std::abort(); // Create requires one final End.
    }
    std::abort(); // A bounded, validated walk must either finish or make fault progress.
}

std::vector<u8> Encode(const std::shared_ptr<Program>& program, u32 flat_dwords) {
    if (!ValidFlatSize(flat_dwords) || (program && program->FlatDwords() != flat_dwords)) return {};
    const auto instructions = program ? program->Instructions() : std::vector<Instruction>{};
    std::vector<u8> out;
    out.reserve(HeaderBytes + instructions.size() * InstructionBytes);
    out.insert(out.end(), Magic.begin(), Magic.end());
    Append32(out, Version);
    Append32(out, ByteOrder);
    Append32(out, flat_dwords);
    Append32(out, static_cast<u32>(instructions.size()));
    for (const auto& op : instructions) {
        Append32(out, static_cast<u32>(op.opcode));
        Append32(out, op.a);
        Append32(out, op.b);
        Append32(out, op.c);
    }
    return out;
}

DecodeResult Decode(std::span<const u8> bytes) {
    if (bytes.size() < HeaderBytes || !std::equal(Magic.begin(), Magic.end(), bytes.begin()) ||
        Read32(bytes, 8) != Version || Read32(bytes, 12) != ByteOrder) return {};
    const u32 flat = Read32(bytes, 16), count = Read32(bytes, 20);
    if (!ValidFlatSize(flat) || count > MaxInstructions ||
        bytes.size() != HeaderBytes + size_t{count} * InstructionBytes) return {};
    if (!count) return {true, flat, {}};
    std::vector<Instruction> instructions;
    instructions.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        const size_t offset = HeaderBytes + size_t{i} * InstructionBytes;
        instructions.push_back({static_cast<Opcode>(Read32(bytes, offset)), Read32(bytes, offset + 4),
                                Read32(bytes, offset + 8), Read32(bytes, offset + 12)});
    }
    auto program = Program::Create(instructions, flat);
    return {static_cast<bool>(program), flat, std::move(program)};
}

} // namespace Shader::Srt

namespace Shader {

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    const auto bytes = Srt::Encode(walker_func, flattened_bufsize_dw);
    ASSERT(!bytes.empty());
    const u32 size = static_cast<u32>(bytes.size());
    const std::array<u8, 4> length{static_cast<u8>(size), static_cast<u8>(size >> 8),
                                  static_cast<u8>(size >> 16), static_cast<u8>(size >> 24)};
    Serialization::Writer writer{ar};
    writer.Write(length.data(), length.size());
    writer.Write(bytes.data(), bytes.size());
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    if (ar.RemainingBytes() < sizeof(u32)) return false;
    std::array<u8, 4> length{};
    Serialization::Reader{ar}.Read(length.data(), length.size());
    const u32 size = u32{length[0]} | (u32{length[1]} << 8) |
                    (u32{length[2]} << 16) | (u32{length[3]} << 24);
    if (size > ar.RemainingBytes()) return false;
    auto decoded = Srt::Decode({ar.CurrPtr(), size});
    if (!decoded.valid) return false;
    ar.Advance(size);
    walker_func = std::move(decoded.program);
    walker_func_size = walker_func ? size : 0;
    flattened_bufsize_dw = decoded.flat_dwords;
    return true;
}

} // namespace Shader

#endif // native SRT backend
