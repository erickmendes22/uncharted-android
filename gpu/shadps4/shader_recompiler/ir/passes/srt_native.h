// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <vector>

#include "common/types.h"

namespace Shader::Srt {

// Internal, portable walker IR. These are typed operations on dword values and
// guest pointers, not encodings or register numbers from a host/guest ISA.
enum class Opcode : u32 {
    Constant = 1,
    ReadFlat,
    Add,
    Subtract,
    Multiply,
    ShiftLeft,
    ShiftRight,
    And,
    Or,
    Xor,
    Not,
    Minimum,
    Maximum,
    Extract,
    EnterPointerImmediate,
    EnterPointerDynamic,
    LeavePointer,
    CopyImmediate,
    CopyDynamic,
    End,
    // The constant operand is resolved by the producer, so executing these
    // needs neither a Constant instruction nor a second value-stack operand.
    AddImmediate,
    SubtractImmediate,
    SubtractFromImmediate,
    MultiplyImmediate,
    ShiftLeftImmediate,
    ShiftLeftFromImmediate,
    ShiftRightImmediate,
    ShiftRightFromImmediate,
    AndImmediate,
    OrImmediate,
    XorImmediate,
    MinimumImmediate,
    MaximumImmediate,
};

struct Instruction {
    Opcode opcode{};
    u32 a{}, b{}, c{};
};

class Program {
public:
    // Validation resolves stack sizes, fault slots and byte displacements once.
    // Runtime never decodes machine instructions or dispatches generic operands.
    static std::shared_ptr<Program> Create(std::span<const Instruction> instructions,
                                         u32 flat_dwords);
    void Run(const u32* user_data, u32* flat) const;

    [[nodiscard]] u32 FlatDwords() const { return flat_dwords; }
    [[nodiscard]] size_t InstructionCount() const { return operations.size(); }
    [[nodiscard]] u32 LoadCount() const { return load_count; }
    [[nodiscard]] std::vector<Instruction> Instructions() const;

private:
    struct Operation {
        Instruction instruction;
        intptr_t displacement{};
        u32 fault_slot{};
    };
    std::vector<Operation> operations;
    std::unique_ptr<std::atomic<u8>[]> zero_loads;
    std::unique_ptr<std::atomic<u8>[]> scalar_copies;
    u32 flat_dwords{}, value_stack_size{}, pointer_stack_size{}, load_count{};
};

class Builder {
public:
    [[nodiscard]] size_t Mark() const { return instructions.size(); }
    void Rewind(size_t mark) { instructions.resize(mark); }
    void Emit(Opcode opcode, u32 a = 0, u32 b = 0, u32 c = 0) {
        instructions.push_back({opcode, a, b, c});
    }
    // Adjacent copies from the same pointer level are fused at emission time.
    // The executor retains one persistent fault/zero slot per original load.
    void Copy(u32 source_dword, u32 flat_dword, u32 count = 1);
    [[nodiscard]] std::shared_ptr<Program> Finish(u32 flat_dwords);

private:
    std::vector<Instruction> instructions;
};

struct DecodeResult {
    bool valid{};
    u32 flat_dwords{};
    std::shared_ptr<Program> program;
};

// Explicit little-endian fields, magic, format version and byte-order marker.
// No function address, C++ object representation, mutable fault state or ISA
// bytes are persisted. Empty programs are valid and need no walker.
[[nodiscard]] std::vector<u8> Encode(const std::shared_ptr<Program>& program, u32 flat_dwords);
[[nodiscard]] DecodeResult Decode(std::span<const u8> bytes);

} // namespace Shader::Srt
