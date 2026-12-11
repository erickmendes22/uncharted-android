#include "../android/tools/ps4lift/aot_atomic_lowering.h"
#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/FileSystem.h>
#include <cstdio>
#include <cstdlib>

static unsigned checks;
#define CHECK(c) do {++checks;if(!(c)){std::fprintf(stderr,"atomic lowering check failed: %s:%d: %s\n",__FILE__,__LINE__,#c);std::abort();}} while(0)
static const char* declarations=R"(
declare ptr @__remill_atomic_begin(ptr)
declare ptr @__remill_atomic_end(ptr)
declare i64 @__remill_read_memory_64(ptr,i64)
declare ptr @__remill_write_memory_64(ptr,i64,i64)
declare ptr @__remill_compare_exchange_memory_64(ptr,i64,ptr,i64)
declare void @llvm.lifetime.start.p0(ptr)
declare void @llvm.lifetime.end.p0(ptr)
)";
static std::unique_ptr<llvm::Module> Parse(llvm::LLVMContext& ctx,const char* body) {
    llvm::SMDiagnostic diagnostic;
    auto m=llvm::parseAssemblyString(std::string(declarations)+body,diagnostic,ctx);
    if(!m)diagnostic.print("atomic gate",llvm::errs());
    CHECK(m);return m;
}
int main(int argc,char**argv) {
    llvm::LLVMContext ctx;
    auto m=Parse(ctx,R"(
define ptr @aot_locked_inc(ptr %state,i64 %addr,ptr %mem) {
entry:
  %begin=call ptr @__remill_atomic_begin(ptr %mem)
  %old=call i64 @__remill_read_memory_64(ptr %begin,i64 %addr)
  %next=add i64 %old,1
  %written=call ptr @__remill_write_memory_64(ptr %begin,i64 %addr,i64 %next)
  store i64 %old,ptr %state
  %field=getelementptr i8,ptr %state,i64 8
  store i64 %next,ptr %field
  %end=call ptr @__remill_atomic_end(ptr %written)
  ret ptr %end
}
define ptr @aot_locked_xadd(ptr %state,i64 %addr,ptr %mem) {
entry:
  %src=load i64,ptr %state
  %begin=call ptr @__remill_atomic_begin(ptr %mem)
  %old=call i64 @__remill_read_memory_64(ptr %begin,i64 %addr)
  %next=add i64 %old,%src
  store i64 %old,ptr %state
  %written=call ptr @__remill_write_memory_64(ptr %begin,i64 %addr,i64 %next)
  %end=call ptr @__remill_atomic_end(ptr %written)
  ret ptr %end
}
define ptr @aot_locked_native(ptr %state,i64 %addr,ptr %mem) {
entry:
  %expected=alloca i64
  %begin=call ptr @__remill_atomic_begin(ptr %mem)
  store i64 0,ptr %expected
  %cas=call ptr @__remill_compare_exchange_memory_64(ptr %begin,i64 %addr,ptr %expected,i64 1)
  %end=call ptr @__remill_atomic_end(ptr %cas)
  ret ptr %end
}
define ptr @aot_locked_native_branch(ptr %state,i64 %addr,ptr %mem) {
entry:
  %expected=alloca i64
  %begin=call ptr @__remill_atomic_begin(ptr %mem)
  call void @llvm.lifetime.start.p0(ptr %expected)
  store i64 0,ptr %expected
  %cas=call ptr @__remill_compare_exchange_memory_64(ptr %begin,i64 %addr,ptr %expected,i64 1)
  %got=load i64,ptr %expected
  %equal=icmp eq i64 %got,0
  br i1 %equal,label %done,label %failed
failed:
  store i64 %got,ptr %state
  br label %done
done:
  call void @llvm.lifetime.end.p0(ptr %expected)
  %end=call ptr @__remill_atomic_end(ptr %cas)
  ret ptr %end
}
)");
    const auto result=ps4aot::LowerAtomicRegions(*m);
    CHECK(result.cas_loops==2);CHECK(result.native_regions==2);CHECK(result.rejected_regions==0);
    CHECK(!llvm::verifyModule(*m,&llvm::errs()));
    unsigned phis=0,raw_writes=0,cas=0,state_stores=0;
    for(auto&function:*m)for(auto&block:function)for(auto&inst:block) {
        if(llvm::isa<llvm::PHINode>(inst))++phis;
        if(auto*call=llvm::dyn_cast<llvm::CallInst>(&inst))if(auto*fn=call->getCalledFunction()) {
            if(fn->getName().starts_with("__remill_write_memory"))++raw_writes;
            if(fn->getName().starts_with("__remill_compare_exchange"))++cas;
        }
        if(auto*store=llvm::dyn_cast<llvm::StoreInst>(&inst))
            if(llvm::getUnderlyingObject(store->getPointerOperand())==function.getArg(0)) {
                CHECK(block.getName()=="aot.atomic.done" || function.getName()=="aot_locked_native_branch");++state_stores;
            }
    }
    CHECK(phis==2);CHECK(raw_writes==0);CHECK(cas==4);CHECK(state_stores==4);
    if(argc==2) {
        std::error_code error;llvm::raw_fd_ostream out(argv[1],error,llvm::sys::fs::OF_None);
        CHECK(!error);m->print(out,nullptr);
    }
    const char* rejected[]={
R"(define ptr @bad(ptr %state,i64 %addr,ptr %mem) {
%b=call ptr @__remill_atomic_begin(ptr %mem)
%v=call i64 @__remill_read_memory_64(ptr %b,i64 %addr)
%w=call ptr @__remill_write_memory_64(ptr %b,i64 %addr,i64 %v)
%w2=call ptr @__remill_write_memory_64(ptr %w,i64 %addr,i64 %v)
%e=call ptr @__remill_atomic_end(ptr %w2)
ret ptr %e })",
R"(define ptr @bad(ptr %state,i64 %addr,ptr %mem) {
%b=call ptr @__remill_atomic_begin(ptr %mem)
%v=call i64 @__remill_read_memory_64(ptr %b,i64 %addr)
store i64 %v,ptr %state
%after=load i64,ptr %state
%w=call ptr @__remill_write_memory_64(ptr %b,i64 %addr,i64 %after)
%e=call ptr @__remill_atomic_end(ptr %w)
ret ptr %e })",
R"(define ptr @bad(ptr %state,i64 %addr,ptr %mem) {
%b=call ptr @__remill_atomic_begin(ptr %mem)
%v=call i64 @__remill_read_memory_64(ptr %b,i64 %addr)
%addr2=add i64 %addr,8
%w=call ptr @__remill_write_memory_64(ptr %b,i64 %addr2,i64 %v)
%e=call ptr @__remill_atomic_end(ptr %w)
ret ptr %e })",
R"(define ptr @bad(ptr %state,i64 %addr,ptr %mem) {
%expected=alloca i64
store i64 0,ptr %expected
%b=call ptr @__remill_atomic_begin(ptr %mem)
%first=call ptr @__remill_compare_exchange_memory_64(ptr %b,i64 %addr,ptr %expected,i64 1)
%other=add i64 %addr,8
%second=call ptr @__remill_compare_exchange_memory_64(ptr %first,i64 %other,ptr %expected,i64 1)
%e=call ptr @__remill_atomic_end(ptr %second)
ret ptr %e })"};
    for(const auto*body:rejected) {
        auto bad=Parse(ctx,body);const auto r=ps4aot::LowerAtomicRegions(*bad);
        CHECK(r.rejected_regions==1);CHECK(r.cas_loops==0);CHECK(!llvm::verifyModule(*bad,&llvm::errs()));
    }
    std::printf("strict atomic lowering PASS %u checks\n",checks);
}
