// Consolidate checked lifted bitcode into the strict, constructor-free module ABI.
// This tool runs offline. Inputs, trace addresses and generated modules are private.
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>
#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include "guest_cpu_aot.h"

namespace {
llvm::cl::list<std::string> inputs("input", llvm::cl::OneOrMore);
llvm::cl::list<std::string> tables("table", llvm::cl::OneOrMore);
llvm::cl::opt<std::string> output("out", llvm::cl::Required);
llvm::cl::opt<std::string> metadata("metadata", llvm::cl::Required);
llvm::cl::opt<std::string> name("name", llvm::cl::Required);
llvm::cl::opt<std::string> sha256("sha256", llvm::cl::Required);
llvm::cl::opt<uint64_t> base("base", llvm::cl::Required);
llvm::cl::opt<uint64_t> size("size", llvm::cl::Required);
llvm::cl::opt<bool> no_tso("no-tso", llvm::cl::init(false));

bool Reject(const llvm::Twine &why) {
  llvm::errs() << "AOT bundle rejected: " << why << "\n";
  return false;
}

bool Bundle() {
  if (!no_tso || !size || base > UINT64_MAX - size || name.empty() ||
      sha256.size() != 64 || !std::all_of(sha256.begin(), sha256.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      })) return Reject("invalid identity, address range or memory-ordering policy");
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> merged;
  for (const auto &path : inputs) {
    llvm::SMDiagnostic error;
    auto part = llvm::parseIRFile(path, error, context);
    if (!part) { error.print("ps4aot-bundle", llvm::errs()); return false; }
    for (const char *initializer : {"llvm.global_ctors", "llvm.global_dtors"})
      if (auto *g = part->getGlobalVariable(initializer); g && g->getNumOperands())
        return Reject("initializers are not allowed: " + path);
    if (llvm::verifyModule(*part, &llvm::errs())) return Reject("invalid input IR");
    if (!merged) merged = std::move(part);
    else {
      if (merged->getDataLayoutStr() != part->getDataLayoutStr() ||
          merged->getTargetTriple() != part->getTargetTriple())
        return Reject("target/layout differs between inputs");
      if (llvm::Linker::linkModules(*merged, std::move(part))) return Reject("bitcode link failed");
    }
  }
  auto *layout = merged->getGlobalVariable("guest_aot_state_layout");
  if (!layout || !layout->isConstant() || !layout->hasInitializer())
    return Reject("missing constant State layout");
  const auto &dl = merged->getDataLayout();
  if (dl.getPointerSize() != 8 || dl.getTypeAllocSize(layout->getValueType()) != sizeof(GuestAotStateLayout))
    return Reject("State layout ABI size differs");
  auto *i32 = llvm::Type::getInt32Ty(context), *i64 = llvm::Type::getInt64Ty(context);
  auto *ptr = llvm::PointerType::get(context, 0);
  auto *entry_type = llvm::StructType::get(i64, ptr);
  std::map<uint64_t, llvm::Constant *> traces;
  for (const auto &symbol : tables) {
    auto *table = merged->getGlobalVariable(symbol);
    if (!table || !table->isConstant() || !table->hasInitializer())
      return Reject("missing constant trace table " + symbol);
    const auto *type = llvm::dyn_cast<llvm::ArrayType>(table->getValueType());
    if (!type) return Reject("trace table is not an array");
    for (uint64_t i = 0; i < type->getNumElements(); ++i) {
      auto *entry = table->getInitializer()->getAggregateElement(static_cast<unsigned>(i));
      if (!entry) return Reject("malformed trace table entry");
      auto *pc = llvm::dyn_cast_or_null<llvm::ConstantInt>(entry->getAggregateElement(0u));
      auto *fn = llvm::dyn_cast_or_null<llvm::Function>(entry->getAggregateElement(1u)->stripPointerCasts());
      if (!pc || !fn || fn->isDeclaration()) return Reject("trace has no native definition");
      const uint64_t address = pc->getZExtValue();
      if (address < base || address - base >= size) return Reject("trace lies outside the module range");
      // Duplicate local tails are equivalent code at the same guest PC. The first
      // definition suffices; explicit roots are unique in the checked root plan.
      traces.try_emplace(address, fn);
    }
  }
  if (traces.empty()) return Reject("empty trace table");
  std::vector<llvm::Constant *> entries;
  llvm::json::Array addresses;
  for (const auto &[address, fn] : traces) {
    entries.push_back(llvm::ConstantStruct::get(entry_type, {llvm::ConstantInt::get(i64, address), fn}));
    addresses.push_back(address);
  }
  auto *trace_type = llvm::ArrayType::get(entry_type, entries.size());
  auto *trace_data = new llvm::GlobalVariable(*merged, trace_type, true, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantArray::get(trace_type, entries), "guest_aot_traces");
  auto text = [&](const std::string &value, const char *symbol) -> llvm::Constant * {
    auto *data = llvm::ConstantDataArray::getString(context, value);
    return new llvm::GlobalVariable(*merged, data->getType(), true, llvm::GlobalValue::InternalLinkage,
                                    data, symbol);
  };
  auto *module_type = llvm::StructType::get(i32, i32, i32, i32, ptr, ptr, i64, i64, ptr, ptr, i64);
  if (dl.getTypeAllocSize(module_type) != sizeof(GuestAotModule)) return Reject("module ABI size differs");
  auto u32 = [&](uint32_t n) { return llvm::ConstantInt::get(i32, n); };
  auto *module = new llvm::GlobalVariable(*merged, module_type, true, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantStruct::get(module_type, {
          u32(GUEST_AOT_ABI_VERSION), u32(sizeof(GuestAotModule)), u32(GUEST_AOT_NO_TSO | GUEST_AOT_STRICT), u32(0),
          text(name, "guest_aot_name"), text(sha256, "guest_aot_identity"),
          llvm::ConstantInt::get(i64, base), llvm::ConstantInt::get(i64, size), layout, trace_data,
          llvm::ConstantInt::get(i64, traces.size())}), "guest_aot_module");
  // Only the getter is exported; guest traces remain address-dispatched, not public
  // ELF entry points. Runtime imports retain their original external visibility.
  for (auto &global : merged->global_values())
    if (!global.isDeclaration() && !global.getName().starts_with("llvm.")) {
      global.setLinkage(llvm::GlobalValue::InternalLinkage);
      global.setVisibility(llvm::GlobalValue::DefaultVisibility);
    }
  auto *getter = llvm::Function::Create(llvm::FunctionType::get(ptr, false),
      llvm::GlobalValue::ExternalLinkage, "guest_aot_module_v1", *merged);
  llvm::IRBuilder<>(llvm::BasicBlock::Create(context, "", getter)).CreateRet(module);
  if (llvm::verifyModule(*merged, &llvm::errs())) return Reject("invalid bundled IR");
  std::error_code ec;
  llvm::raw_fd_ostream out(output, ec);
  if (ec) return Reject(ec.message());
  llvm::WriteBitcodeToFile(*merged, out);
  llvm::raw_fd_ostream info(metadata, ec);
  if (ec) return Reject(ec.message());
  llvm::json::Object report{{"format", "BBAOT1"}, {"name", name.getValue()},
      {"boot_sha256", sha256.getValue()}, {"guest_base", base.getValue()},
      {"guest_size", size.getValue()}, {"no_tso", true}, {"strict", true},
      {"trace_count", traces.size()}, {"trace_addresses", std::move(addresses)}};
  info << llvm::formatv("{0:2}\n", llvm::json::Value(std::move(report)));
  llvm::outs() << "PASS: bundled " << traces.size() << " native trace entries\n";
  return true;
}
} // namespace

int main(int argc, char **argv) {
  llvm::cl::ParseCommandLineOptions(argc, argv);
  return Bundle() ? 0 : 2;
}
