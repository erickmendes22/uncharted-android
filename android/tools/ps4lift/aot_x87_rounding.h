// Keep the independent x87 FCW and SSE MXCSR rounding domains separate while
// using Remill's native floating-point operations. SSE is the ambient domain;
// an x87 instruction temporarily selects FCW and restores MXCSR on return.
#pragma once

#include <llvm/ADT/DenseMap.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <string>
#include <vector>
extern "C" {
#include <xed/xed-interface.h>
}

namespace ps4aot {
struct X87RoundingResult {
  size_t selectors{};
  std::vector<llvm::Function*> wrappers;
  std::vector<std::string> errors;
};

inline bool IsX87Form(xed_iform_enum_t form) {
  if (form == XED_IFORM_INVALID) return false;
  return xed_iform_to_extension(form) == XED_EXTENSION_X87 ||
         xed_iform_to_isa_set(form) == XED_ISA_SET_SSE3X87 ||
         xed_iform_to_category(form) == XED_CATEGORY_X87_ALU ||
         xed_iform_to_category(form) == XED_CATEGORY_FCMOV;
}

// ISEL names are the XED iform names. Remill appends an operand width to
// scalable forms (Arch/X86/Arch.cpp); do not classify mnemonic prefixes.
inline xed_iform_enum_t SelectorForm(llvm::StringRef name) {
  if (!name.consume_front("ISEL_")) return XED_IFORM_INVALID;
  auto form = str2xed_iform_enum_t(name.str().c_str());
  if (form != XED_IFORM_INVALID) return form;
  for (const auto* suffix : {"_8", "_16", "_32", "_64"}) {
    auto base = name;
    if (base.consume_back(suffix)) {
      form = str2xed_iform_enum_t(base.str().c_str());
      if (form != XED_IFORM_INVALID) return form;
    }
  }
  return XED_IFORM_INVALID;
}

inline X87RoundingResult ScopeX87Rounding(llvm::Module& module,
                                         uint32_t fcw_offset, uint32_t mxcsr_offset) {
  xed_tables_init();
  X87RoundingResult result;
  llvm::DenseMap<llvm::Function*, llvm::Function*> wrappers;
  auto& context = module.getContext();
  auto* set_type = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                          {llvm::Type::getInt32Ty(context)}, false);
  auto set_rounding = module.getOrInsertFunction("__remill_fpu_set_rounding", set_type);
  if (const auto* function = llvm::dyn_cast<llvm::Function>(set_rounding.getCallee());
      !function || function->getFunctionType() != set_type) {
    result.errors.push_back("unexpected Remill rounding intrinsic ABI");
    return result;
  }
  for (auto& selector : module.globals()) {
    if (!IsX87Form(SelectorForm(selector.getName()))) continue;
    if (!selector.isConstant() || !selector.hasInitializer()) {
      result.errors.push_back("invalid x87 ISEL: " + selector.getName().str());
      continue;
    }
    auto* semantics = llvm::dyn_cast<llvm::Function>(
        selector.getInitializer()->stripPointerCasts());
    if (!semantics || semantics->isDeclaration() || semantics->arg_size() < 2 ||
        !semantics->getArg(1)->getType()->isPointerTy() ||
        !semantics->getReturnType()->isPointerTy() || semantics->isVarArg()) {
      result.errors.push_back("unexpected x87 semantics ABI: " + selector.getName().str());
      continue;
    }
    auto*& wrapper = wrappers[semantics];
    if (!wrapper) {
      wrapper = llvm::Function::Create(semantics->getFunctionType(),
          llvm::GlobalValue::InternalLinkage,
          "__ps4_x87_rounding_" + std::to_string(result.wrappers.size()), module);
      wrapper->setCallingConv(semantics->getCallingConv());
      // Do not copy readnone/speculatable attributes: changing the host rounding
      // mode is a side effect even when the original instruction only reads State.
      wrapper->addFnAttr(llvm::Attribute::AlwaysInline);
      llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "", wrapper));
      auto select = [&](llvm::Value* value, unsigned shift) {
        auto* mode = ir.CreateAnd(ir.CreateLShr(value, shift), 3);
        ir.CreateCall(set_rounding, {ir.CreateZExtOrTrunc(mode, ir.getInt32Ty())});
      };
      // x87 instructions cannot modify MXCSR. Preserve it before entering the
      // semantics, including its non-rounding bits: the pinned Remill FNINIT
      // writes legacy FSAVE::ds, which aliases FXSAVE64::mxcsr in State's union.
      // Reading MXCSR only after the semantics would restore the corrupted mode.
      auto* mxcsr_address = ir.CreateConstGEP1_64(ir.getInt8Ty(), wrapper->getArg(1),
                                                mxcsr_offset);
      auto* saved_mxcsr = ir.CreateAlignedLoad(ir.getInt32Ty(), mxcsr_address, llvm::Align(1));
      auto* fcw_address = ir.CreateConstGEP1_64(ir.getInt8Ty(), wrapper->getArg(1), fcw_offset);
      auto* fcw = ir.CreateAlignedLoad(ir.getInt16Ty(), fcw_address, llvm::Align(1));
      select(fcw, 10);
      llvm::SmallVector<llvm::Value*, 8> args;
      for (auto& arg : wrapper->args()) args.push_back(&arg);
      auto* call = ir.CreateCall(semantics, args);
      call->setCallingConv(semantics->getCallingConv());
      ir.CreateAlignedStore(saved_mxcsr, mxcsr_address, llvm::Align(1));
      select(saved_mxcsr, 13);
      ir.CreateRet(call);
      result.wrappers.push_back(wrapper);
    }
    selector.setInitializer(wrapper);
    ++result.selectors;
  }
  return result;
}

inline size_t CountX87ScopedInstructions(const X87RoundingResult& result) {
  size_t count = 0;
  for (const auto* wrapper : result.wrappers)
    for (const auto* user : wrapper->users())
      count += llvm::isa<llvm::CallBase>(user);
  return count;
}
} // namespace ps4aot
