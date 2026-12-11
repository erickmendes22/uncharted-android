// Strict AOT lowering for Remill's atomic regions. A memory barrier does not
// make a separate read/modify/write atomic. Keep State writes on the successful
// CAS path so retries cannot modify guest flags or source registers.
#pragma once
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <string>
#include <functional>
#include <set>
#include <vector>

namespace ps4aot {
struct AtomicLoweringResult {
  size_t native_regions{}, cas_loops{}, rejected_regions{};
  std::vector<std::string> errors;
};

inline bool AtomicName(llvm::StringRef name) {
  return name.starts_with("__remill_compare_exchange_memory_") ||
         name.starts_with("__remill_fetch_and_") ||
         name.starts_with("__remill_add_and_fetch_") ||
         name.starts_with("__remill_sub_and_fetch_") ||
         name.starts_with("__remill_or_and_fetch_") ||
         name.starts_with("__remill_and_and_fetch_") ||
         name.starts_with("__remill_xor_and_fetch_");
}

// Native CMPXCHG may branch to update RAX before its atomic_end. Prove every
// path contains exactly one native RMW and reaches an end, with no plain guest
// accesses in the region. Only State/local effects and acyclic branches pass.
inline bool IsNativeAtomicRegion(llvm::CallInst* begin) {
  using Key=std::pair<llvm::Instruction*,bool>;
  std::set<Key> active,done;
  unsigned visits=0;
  std::function<bool(llvm::Instruction*,bool)> Visit=[&](llvm::Instruction* inst,bool rmw) {
    const Key key{inst,rmw};
    if(done.count(key)) return true;
    if(!inst || ++visits>2048 || active.count(key)) return false;
    active.insert(key);
    bool okay=true;
    if(auto* call=llvm::dyn_cast<llvm::CallInst>(inst)) {
      const auto* fn=call->getCalledFunction();
      if(!fn) return false;
      const auto name=fn->getName();
      if(name=="__remill_atomic_end") {
        active.erase(key);if(rmw)done.insert(key);return rmw;
      }
      if(AtomicName(name)) {if(rmw)return false;rmw=true;}
      else if(name.starts_with("llvm.lifetime.")) {
        okay=!call->arg_empty() && llvm::isa<llvm::AllocaInst>(
          llvm::getUnderlyingObject(call->getArgOperand(call->arg_size()-1)));
      } else if(name.starts_with("llvm.")) okay=!call->mayHaveSideEffects();
      else okay=name.starts_with("__remill_flag_computation_") ||
                name.starts_with("__remill_compare_") || name.starts_with("__remill_undefined_");
    } else if(auto* store=llvm::dyn_cast<llvm::StoreInst>(inst)) {
      const auto* object=llvm::getUnderlyingObject(store->getPointerOperand());
      okay=!store->isVolatile() && !store->isAtomic() &&
           (object==begin->getFunction()->getArg(0) || llvm::isa<llvm::AllocaInst>(object));
    } else if(auto* load=llvm::dyn_cast<llvm::LoadInst>(inst)) {
      const auto* object=llvm::getUnderlyingObject(load->getPointerOperand());
      okay=!load->isVolatile() && !load->isAtomic() &&
           (object==begin->getFunction()->getArg(0) || llvm::isa<llvm::AllocaInst>(object));
    } else if(auto* branch=llvm::dyn_cast<llvm::BranchInst>(inst)) {
      for(unsigned i=0;i<branch->getNumSuccessors();++i)
        if(!Visit(&branch->getSuccessor(i)->front(),rmw)) return false;
      active.erase(key);done.insert(key);return true;
    } else okay=!inst->mayHaveSideEffects() && !inst->isTerminator();
    if(!okay || !Visit(inst->getNextNode(),rmw)) return false;
    active.erase(key);done.insert(key);return true;
  };
  return Visit(begin->getNextNode(),false);
}

inline AtomicLoweringResult LowerAtomicRegions(llvm::Module& module) {
  AtomicLoweringResult result;
  auto* begin_fn=module.getFunction("__remill_atomic_begin");
  if(!begin_fn) return result;
  llvm::SmallVector<llvm::CallInst*,32> begins;
  for(auto* user:begin_fn->users())
    if(auto* call=llvm::dyn_cast<llvm::CallInst>(user)) begins.push_back(call);
  for(auto* begin:begins) {
    if(IsNativeAtomicRegion(begin)) {++result.native_regions;continue;}
    auto Reject=[&](const char* reason) {
      ++result.rejected_regions;
      result.errors.push_back(begin->getFunction()->getName().str()+": "+reason);
    };
    llvm::CallInst *end=nullptr,*read=nullptr,*write=nullptr;
    llvm::SmallVector<llvm::StoreInst*,16> state_stores;
    llvm::SmallVector<llvm::LoadInst*,16> state_loads;
    bool bad=false,has_native=false,has_local_store=false;
    for(auto* inst=begin->getNextNode();inst;inst=inst->getNextNode()) {
      if(auto* call=llvm::dyn_cast<llvm::CallInst>(inst)) {
        auto* fn=call->getCalledFunction();
        if(!fn) {bad=true;break;}
        const auto name=fn->getName();
        if(name=="__remill_atomic_end") {end=call;break;}
        if(name=="__remill_atomic_begin") {bad=true;break;}
        if(name.starts_with("__remill_read_memory_")) {
          if(read || !call->getType()->isIntegerTy()) {bad=true;break;}
          read=call;
        } else if(name.starts_with("__remill_write_memory_")) {
          if(write || call->arg_size()!=3 || !call->getArgOperand(2)->getType()->isIntegerTy()) {bad=true;break;}
          write=call;
        } else if(AtomicName(name)) has_native=true;
        else if(name.starts_with("llvm.lifetime.")) {
          if(call->arg_empty() || !llvm::isa<llvm::AllocaInst>(
              llvm::getUnderlyingObject(call->getArgOperand(call->arg_size()-1)))) {bad=true;break;}
        }
        else if(!name.starts_with("llvm.") &&
                !name.starts_with("__remill_flag_computation_") &&
                !name.starts_with("__remill_undefined_") &&
                !name.starts_with("__remill_compare_")) {bad=true;break;}
        else if(name.starts_with("llvm.") && call->mayHaveSideEffects()) {bad=true;break;}
      } else if(auto* store=llvm::dyn_cast<llvm::StoreInst>(inst)) {
        const auto* object=llvm::getUnderlyingObject(store->getPointerOperand());
        if(store->isVolatile() || store->isAtomic()) {bad=true;break;}
        if(object==begin->getFunction()->getArg(0)) state_stores.push_back(store);
        else if(llvm::isa<llvm::AllocaInst>(object)) has_local_store=true;
        else {bad=true;break;}
      } else if(auto* load=llvm::dyn_cast<llvm::LoadInst>(inst)) {
        if(load->isVolatile() || load->isAtomic()) {bad=true;break;}
        state_loads.push_back(load);
      } else if(inst->mayHaveSideEffects() || inst->isTerminator()) {bad=true;break;}
    }
    if(bad || !end) {Reject("atomic region is not a proven single block");continue;}
    // Native-only regions have already passed the whole-CFG proof above.
    // Reaccepting a rejected native region here would allow two distinct RMWs
    // to masquerade as one atomic transaction.
    if(has_native || has_local_store || !read || !write || read->getArgOperand(1)!=write->getArgOperand(1) ||
       read->getType()!=write->getArgOperand(2)->getType() || !read->comesBefore(write)) {
      Reject("atomic region is not one matching integer read/write");continue;
    }
    const auto bits=read->getType()->getIntegerBitWidth();
    if(bits!=8 && bits!=16 && bits!=32 && bits!=64) {Reject("unsupported atomic operand width");continue;}
    // Delaying State stores is valid only if no later read can observe one.
    // Unknown aliases are rejected, instead of guessing from numeric offsets.
    for(auto* store:state_stores) {
      if(store->comesBefore(read)) {bad=true;break;}
      for(auto* load:state_loads)
        if(store->comesBefore(load)) {bad=true;break;}
    }
    if(bad) {Reject("atomic region reads State after writing it");continue;}
    auto* function=begin->getFunction();
    auto* before=read->getParent();
    auto* loop=before->splitBasicBlock(read,"aot.atomic.retry");
    auto* success=loop->splitBasicBlock(end,"aot.atomic.done");
    for(auto* store:state_stores) store->moveBefore(end->getIterator());
    read->moveBefore(before->getTerminator()->getIterator());
    llvm::IRBuilder<> entry(&*function->getEntryBlock().getFirstInsertionPt());
    auto* expected_slot=entry.CreateAlloca(read->getType(),nullptr,"aot.atomic.expected");
    llvm::IRBuilder<> head(&*loop->getFirstInsertionPt());
    auto* expected=head.CreatePHI(read->getType(),2,"aot.atomic.old");
    read->replaceAllUsesWith(expected);
    expected->addIncoming(read,before);
    llvm::IRBuilder<> at_write(write);
    at_write.CreateStore(expected,expected_slot);
    auto* ptr=llvm::PointerType::get(module.getContext(),0);
    auto cas=module.getOrInsertFunction("__remill_compare_exchange_memory_"+std::to_string(bits),
        llvm::FunctionType::get(write->getType(),
            {write->getArgOperand(0)->getType(),write->getArgOperand(1)->getType(),ptr,read->getType()},false));
    auto* memory=at_write.CreateCall(cas,{write->getArgOperand(0),write->getArgOperand(1),
                                        expected_slot,write->getArgOperand(2)});
    auto* actual=at_write.CreateLoad(read->getType(),expected_slot,"aot.atomic.observed");
    auto* equal=at_write.CreateICmpEQ(actual,expected,"aot.atomic.committed");
    write->replaceAllUsesWith(memory);write->eraseFromParent();
    loop->getTerminator()->eraseFromParent();
    llvm::IRBuilder<>(loop).CreateCondBr(equal,success,loop);
    expected->addIncoming(actual,loop);
    ++result.cas_loops;
  }
  return result;
}
} // namespace ps4aot
