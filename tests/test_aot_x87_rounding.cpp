// The production wrapper builder and real XED classifications; execution of
// actual lifted instructions is covered by aot_rounding_fixture.py's E2E input.
#include "../android/tools/ps4lift/aot_x87_rounding.h"
#include "../android/tools/ps4lift/aot_undefined_values.h"
#include <llvm/IR/Verifier.h>
#include <cstdio>
#include <cstdlib>

static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { \
  std::fprintf(stderr, "x87 rounding check failed at %d: %s\n", __LINE__, #c); std::abort(); \
} } while (false)

static llvm::Function* Semantics(llvm::Module& module, bool pure = true) {
  auto& context = module.getContext();
  auto* ptr = llvm::PointerType::get(context, 0);
  auto* fn = llvm::Function::Create(llvm::FunctionType::get(ptr, {ptr, ptr}, false),
      llvm::GlobalValue::InternalLinkage, "shared_semantics", module);
  if (pure) fn->setDoesNotAccessMemory();
  llvm::IRBuilder<>(llvm::BasicBlock::Create(context, "", fn)).CreateRet(fn->getArg(0));
  return fn;
}

static llvm::GlobalVariable* Selector(llvm::Module& module, const char* name,
                                     llvm::Function* function) {
  return new llvm::GlobalVariable(module, function->getType(), true,
      llvm::GlobalValue::ExternalLinkage, function, name);
}

int main() {
  xed_tables_init();
  unsigned classified = 0;
  for (unsigned value = XED_IFORM_INVALID + 1; value < XED_IFORM_LAST; ++value) {
    const auto form = static_cast<xed_iform_enum_t>(value);
    if (!ps4aot::IsX87Form(form)) continue;
    const std::string name = std::string("ISEL_") + xed_iform_enum_t2str(form);
    CHECK(ps4aot::SelectorForm(name) == form);
    ++classified;
  }
  CHECK(classified > 50);
  for (const auto* name : {"ISEL_FLDCW_MEMmem16", "ISEL_FNSTCW_MEMmem16", "ISEL_FNINIT",
                           "ISEL_FRNDINT", "ISEL_FCMOVB_ST0_X87", "ISEL_FISTTP_MEMmem32int_ST0",
                           "ISEL_FLDENV_MEMmem28", "ISEL_FNSTENV_MEMmem28"})
    CHECK(ps4aot::IsX87Form(ps4aot::SelectorForm(name)));
  CHECK(!ps4aot::IsX87Form(ps4aot::SelectorForm("ISEL_CVTSS2SI_GPR32d_MEMss")));
  CHECK(!ps4aot::IsX87Form(ps4aot::SelectorForm("ISEL_LDMXCSR_MEMd")));
  for (const auto* name : {"ISEL_FXRSTOR_MEMmfpxenv", "ISEL_FXRSTOR64_MEMmfpxenv",
                           "ISEL_XRSTOR_MEMmxsave", "ISEL_XRSTOR64_MEMmxsave"})
    CHECK(!ps4aot::IsX87Form(ps4aot::SelectorForm(name)));
  CHECK(!ps4aot::IsX87Form(ps4aot::SelectorForm("ISEL_NOT_A_REAL_XED_FORM")));

  llvm::LLVMContext context;
  llvm::Module module("rounding-domains", context);
  auto* original = Semantics(module);
  auto* first = Selector(module, "ISEL_FLDCW_MEMmem16", original);
  auto* alias = Selector(module, "ISEL_FNSTCW_MEMmem16", original);
  auto* sse = Selector(module, "ISEL_CVTSS2SI_GPR32d_MEMss", original);
  const auto result = ps4aot::ScopeX87Rounding(module, 32, 56);
  CHECK(result.errors.empty() && result.selectors == 2 && result.wrappers.size() == 1);
  const auto* wrapper = result.wrappers[0];
  CHECK(first->getInitializer() == wrapper && alias->getInitializer() == wrapper);
  CHECK(sse->getInitializer() == original);
  CHECK(!wrapper->doesNotAccessMemory());
  CHECK(wrapper->hasFnAttribute(llvm::Attribute::AlwaysInline));
  unsigned calls = 0, loads = 0, stores = 0;
  const llvm::LoadInst* saved_mxcsr = nullptr;
  for (const auto& block : *wrapper) for (const auto& inst : block) {
    if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      CHECK(calls == 0);
      CHECK(load->getAlign() == llvm::Align(1));
      CHECK(load->getType()->isIntegerTy(loads == 0 ? 32 : 16));
      const auto* gep = llvm::cast<llvm::GetElementPtrInst>(load->getPointerOperand());
      const auto* offset = llvm::cast<llvm::ConstantInt>(gep->getOperand(1));
      CHECK(offset->getZExtValue() == (loads == 0 ? 56u : 32u));
      if (!loads) saved_mxcsr = load;
      ++loads;
    }
    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      CHECK(calls == 2 && saved_mxcsr);
      CHECK(store->getAlign() == llvm::Align(1));
      CHECK(store->getValueOperand() == saved_mxcsr);
      CHECK(store->getPointerOperand() == saved_mxcsr->getPointerOperand());
      ++stores;
    }
    if (const auto* call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      CHECK(loads == 2);
      CHECK(call->getCalledFunction() == (calls == 1 ? original :
            module.getFunction("__remill_fpu_set_rounding")));
      if (calls == 2) CHECK(stores == 1);
      ++calls;
    }
  }
  CHECK(calls == 3 && loads == 2 && stores == 1);
  CHECK(ps4aot::CountX87ScopedInstructions(result) == 0);
  auto* trace = Semantics(module, false);
  auto* ret = trace->front().getTerminator();
  llvm::IRBuilder<>(ret).CreateCall(result.wrappers[0], {trace->getArg(0), trace->getArg(1)});
  CHECK(ps4aot::CountX87ScopedInstructions(result) == 1);
  CHECK(!llvm::verifyModule(module, &llvm::errs()));

  llvm::Module wrong("wrong-intrinsic", context);
  auto* i32 = llvm::Type::getInt32Ty(context);
  wrong.getOrInsertFunction("__remill_fpu_set_rounding", llvm::FunctionType::get(i32, {i32}, false));
  CHECK(!ps4aot::ScopeX87Rounding(wrong, 0, 8).errors.empty());

  llvm::Module undefined("undefined-f80-abi", context);
  auto* aggregate = llvm::StructType::get(context, {llvm::Type::getInt64Ty(context),
                                                  llvm::Type::getInt16Ty(context)});
  auto* undefined_type = llvm::FunctionType::get(aggregate, {}, false);
  auto* undefined_f80 = llvm::Function::Create(undefined_type,
      llvm::GlobalValue::ExternalLinkage, "__remill_undefined_f80", undefined);
  undefined_f80->addFnAttr(llvm::Attribute::NoInline);
  undefined_f80->addFnAttr(llvm::Attribute::OptimizeNone);
  undefined_f80->addFnAttr(llvm::Attribute::NoDuplicate);
  undefined_f80->setCallingConv(llvm::CallingConv::Fast);
  CHECK(ps4aot::DefineUndefinedF80(undefined).empty());
  CHECK(undefined_f80->getFunctionType() == undefined_type);
  CHECK(undefined_f80->getCallingConv() == llvm::CallingConv::Fast);
  CHECK(undefined_f80->hasInternalLinkage());
  CHECK(undefined_f80->hasFnAttribute(llvm::Attribute::AlwaysInline));
  CHECK(!undefined_f80->hasFnAttribute(llvm::Attribute::NoInline));
  CHECK(!undefined_f80->hasFnAttribute(llvm::Attribute::OptimizeNone));
  CHECK(!undefined_f80->hasFnAttribute(llvm::Attribute::NoDuplicate));
  CHECK(undefined_f80->size() == 1 && undefined_f80->front().size() == 1);
  const auto* return_value = llvm::cast<llvm::ReturnInst>(
      undefined_f80->front().getTerminator())->getReturnValue();
  CHECK(return_value->getType() == aggregate);
  CHECK(llvm::cast<llvm::Constant>(return_value)->isNullValue());
  CHECK(ps4aot::DefineUndefinedF80(undefined).empty() && undefined_f80->size() == 1);
  CHECK(!llvm::verifyModule(undefined, &llvm::errs()));

  llvm::Module missing("missing-undefined", context);
  CHECK(!ps4aot::DefineUndefinedF80(missing).empty());
  missing.getOrInsertFunction("__remill_undefined_f80",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false));
  CHECK(!ps4aot::DefineUndefinedF80(missing).empty());
  std::printf("x87 rounding wrappers: PASS %u checks, %u XED forms, exact IR/offset/domain guards\n",
              checks, classified);
}
