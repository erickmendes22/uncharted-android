// Materialize undefined architectural values without crossing a host C ABI.
#pragma once

#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <string>

namespace ps4aot {

inline std::string DefineUndefinedF80(llvm::Module& module) {
  auto* function = module.getFunction("__remill_undefined_f80");
  if (!function) return "missing Remill undefined_f80 intrinsic";
  auto* type = function->getReturnType();
  if (function->arg_size() || function->isVarArg() || type->isVoidTy() || !type->isSized())
    return "unexpected Remill undefined_f80 intrinsic ABI";
  if (!function->isDeclaration()) return {};

  // The pinned semantics uses an aggregate { i64, i16 }, not an x86_fp80 or
  // fp128 C return. Zero is a valid choice for an architecturally undefined
  // value. Use the imported return type exactly, so both callers and definition
  // share the same LLVM ABI after retargeting. Each chunk owns this definition.
  function->setLinkage(llvm::GlobalValue::InternalLinkage);
  function->removeFnAttr(llvm::Attribute::OptimizeNone);
  function->removeFnAttr(llvm::Attribute::NoInline);
  function->removeFnAttr(llvm::Attribute::NoDuplicate);
  function->addFnAttr(llvm::Attribute::AlwaysInline);
  llvm::IRBuilder<> ir(llvm::BasicBlock::Create(module.getContext(), "", function));
  ir.CreateRet(llvm::Constant::getNullValue(type));
  return {};
}

} // namespace ps4aot
