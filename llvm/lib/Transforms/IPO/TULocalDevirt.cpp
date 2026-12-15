//===- TULocalDevirt.cpp - Devirtualize calls on module-local types -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass devirtualizes virtual calls made through a virtual table pointer
// that is known, via llvm.assume(llvm.type.test(%vtable, %typeid)), to point
// into a virtual table compatible with a type identifier that is local to the
// module. Type identifiers that are distinct metadata nodes (as opposed to
// metadata strings) cannot be referenced from other modules; frontends use
// them for types that are not visible outside of the translation unit, such as
// C++ classes with internal linkage. Since no other translation unit can
// derive from such a type, all virtual tables compatible with the type
// identifier are known within the module, even without whole program
// visibility.
//
// For each virtual call on a module-local type identifier, the pass determines
// the set of possible callees from the virtual tables carrying the type
// identifier:
// - If there is a single possible callee, the call is made direct.
// - If there are only a few possible callees, the call is turned into a
//   sequence of comparisons of the virtual table pointer against the address
//   points of the virtual tables, each guarding a direct call to the
//   corresponding callee. This exposes the callees to the inliner, and the
//   comparisons allow later passes to resolve other virtual calls on the same
//   object.
//
// Finally, all type tests on module-local type identifiers are removed, as
// nothing else makes use of them outside of LTO pipelines.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/IPO/TULocalDevirt.h"
#include "IPOOptions.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/TypeMetadataUtils.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/CallPromotionUtils.h"
#include "llvm/Transforms/Utils/Local.h"

using namespace llvm;

#define DEBUG_TYPE "tu-local-devirt"

STATISTIC(NumSingleTarget,
          "Number of virtual calls devirtualized to their only possible callee");
STATISTIC(NumMultiTarget, "Number of virtual calls devirtualized to a "
                          "dispatch over their possible callees");

namespace {

/// The address point of a virtual table compatible with a type identifier.
struct AddressPoint {
  GlobalVariable *VTable;
  uint64_t Offset;
};

/// A possible callee of a virtual call, along with the address points of the
/// virtual tables through which it is called.
struct CallTarget {
  Function *Fn;
  SmallVector<Constant *, 2> AddressPoints;
};

/// A virtual call through the virtual table pointer \c VTable, which is known
/// to be compatible with \c TypeId.
struct VirtualCall {
  CallBase *CB;
  Value *VTable;
  Metadata *TypeId;
  uint64_t ByteOffset;
};

class TULocalDevirt {
public:
  TULocalDevirt(Module &M, FunctionAnalysisManager &FAM) : M(M), FAM(FAM) {}

  bool run();

private:
  void collectAddressPoints();
  bool findTargets(const VirtualCall &Call,
                   SmallVectorImpl<CallTarget> &Targets);
  bool devirtualize(const VirtualCall &Call,
                    MutableArrayRef<CallTarget> Targets);

  Module &M;
  FunctionAnalysisManager &FAM;

  /// The address points of the virtual tables compatible with each
  /// module-local type identifier, in module order.
  DenseMap<Metadata *, SmallVector<AddressPoint, 4>> AddressPoints;

  /// Module-local type identifiers that are attached to a global whose
  /// contents are not known. Calls on these are not devirtualized.
  SmallPtrSet<Metadata *, 4> IncompleteTypeIds;
};

} // end anonymous namespace

/// Return true if \p TypeId can only be referenced from within this module.
/// Distinct metadata nodes are never merged with nodes from other modules.
static bool isModuleLocalTypeId(const Metadata *TypeId) {
  const auto *N = dyn_cast<MDNode>(TypeId);
  return N && N->isDistinct();
}

void TULocalDevirt::collectAddressPoints() {
  SmallVector<MDNode *, 4> Types;
  for (GlobalObject &GO : M.global_objects()) {
    Types.clear();
    GO.getMetadata(LLVMContext::MD_type, Types);
    if (Types.empty())
      continue;

    // The virtual call targets can only be determined from constant virtual
    // tables whose initializer is known to be the one used at run time.
    auto *GV = dyn_cast<GlobalVariable>(&GO);
    bool IsKnownVTable =
        GV && GV->isConstant() && GV->hasDefinitiveInitializer();

    for (MDNode *Type : Types) {
      Metadata *TypeId = Type->getOperand(1).get();
      if (!isModuleLocalTypeId(TypeId))
        continue;
      auto *OffsetMD = dyn_cast<ConstantAsMetadata>(Type->getOperand(0));
      auto *Offset =
          OffsetMD ? dyn_cast<ConstantInt>(OffsetMD->getValue()) : nullptr;
      if (!IsKnownVTable || !Offset) {
        IncompleteTypeIds.insert(TypeId);
        continue;
      }
      AddressPoints[TypeId].push_back({GV, Offset->getZExtValue()});
    }
  }
}

bool TULocalDevirt::findTargets(const VirtualCall &Call,
                                SmallVectorImpl<CallTarget> &Targets) {
  auto It = AddressPoints.find(Call.TypeId);
  if (It == AddressPoints.end())
    return false;

  // A null slot does not provide a call target, as calling it is undefined,
  // unless null is a valid function address.
  const CallBase &CB = *Call.CB;
  bool NullSlotMayBeTarget = NullPointerIsDefined(
      CB.getFunction(),
      CB.getCalledOperand()->getType()->getPointerAddressSpace());

  Type *Int64Ty = Type::getInt64Ty(M.getContext());
  for (const AddressPoint &AP : It->second) {
    uint64_t SlotOffset = AP.Offset + Call.ByteOffset;
    auto [Fn, C] = getFunctionAtVTableOffset(AP.VTable, SlotOffset, M);
    if (!Fn) {
      if (!NullSlotMayBeTarget && isNullVTableSlot(AP.VTable, SlotOffset, M))
        continue;
      return false;
    }
    // Calls through an alias would need to call the alias, which may resolve
    // differently than its aliasee.
    if (C != Fn)
      return false;
    // Calls to pure virtual or deleted virtual functions are undefined.
    if (Fn->getName() == "__cxa_pure_virtual" ||
        Fn->getName() == "__cxa_deleted_virtual")
      continue;

    Constant *AddrPoint = ConstantExpr::getInBoundsGetElementPtr(
        Type::getInt8Ty(M.getContext()), AP.VTable,
        ConstantInt::get(Int64Ty, AP.Offset));
    auto *Target =
        find_if(Targets, [&](const CallTarget &T) { return T.Fn == Fn; });
    if (Target == Targets.end()) {
      Targets.push_back({Fn, {}});
      Target = std::prev(Targets.end());
    }
    Target->AddressPoints.push_back(AddrPoint);
  }
  return !Targets.empty();
}

bool TULocalDevirt::devirtualize(const VirtualCall &Call,
                                 MutableArrayRef<CallTarget> Targets) {
  CallBase &CB = *Call.CB;
  for (const CallTarget &T : Targets)
    if (!isLegalToPromote(CB, T.Fn))
      return false;

  Function &Caller = *CB.getFunction();
  unsigned MaxTargets = getIPOOptions(M).tu_local_devirt_max_targets;
  if (Targets.size() > 1) {
    if (Targets.size() > MaxTargets || Caller.hasOptSize() ||
        !isa<Instruction>(Call.VTable))
      return false;
    // The virtual table pointer is compared against the address points.
    for (const CallTarget &T : Targets)
      for (const Constant *AddrPoint : T.AddressPoints)
        if (AddrPoint->getType() != Call.VTable->getType())
          return false;
  }

  OptimizationRemarkEmitter ORE(&Caller);
  ORE.emit([&]() {
    OptimizationRemark R(DEBUG_TYPE, "Devirtualized", &CB);
    R << "devirtualized a call with " << ore::NV("NumTargets", Targets.size())
      << " possible target(s):";
    for (const CallTarget &T : Targets)
      R << " " << ore::NV("Target", T.Fn);
    return R;
  });

  // Check for all but one of the targets whether the virtual table pointer
  // matches one of the address points of the virtual tables calling it. The
  // remaining target, which is the one called through the largest number of
  // virtual tables, is called unconditionally: the type test guarantees that
  // the virtual table pointer is one of the address points.
  Value *OldCallee = CB.getCalledOperand();
  if (Targets.size() > 1) {
    llvm::stable_sort(Targets, [](const CallTarget &A, const CallTarget &B) {
      return A.AddressPoints.size() < B.AddressPoints.size();
    });
    for (const CallTarget &T : Targets.drop_back())
      promoteCallWithVTableCmp(CB, cast<Instruction>(Call.VTable), T.Fn,
                               T.AddressPoints, /*BranchWeights=*/nullptr);
    ++NumMultiTarget;
  } else {
    ++NumSingleTarget;
  }
  promoteCall(CB, Targets.back().Fn);
  RecursivelyDeleteTriviallyDeadInstructions(OldCallee);
  return true;
}

bool TULocalDevirt::run() {
  Function *TypeTestFunc =
      Intrinsic::getDeclarationIfExists(&M, Intrinsic::type_test);
  if (!TypeTestFunc || TypeTestFunc->use_empty())
    return false;

  // Collect the type tests on module-local type identifiers, along with the
  // virtual calls they apply to, before changing the IR.
  SmallVector<CallInst *, 16> LocalTypeTests;
  SmallVector<VirtualCall, 16> Calls;
  for (User *U : TypeTestFunc->users()) {
    auto *TypeTest = dyn_cast<CallInst>(U);
    if (!TypeTest || TypeTest->getCalledFunction() != TypeTestFunc)
      continue;
    auto *TypeIdMD = dyn_cast<MetadataAsValue>(TypeTest->getArgOperand(1));
    if (!TypeIdMD || !isModuleLocalTypeId(TypeIdMD->getMetadata()))
      continue;
    LocalTypeTests.push_back(TypeTest);

    Function &F = *TypeTest->getFunction();
    if (F.hasOptNone())
      continue;
    SmallVector<DevirtCallSite, 4> DevirtCalls;
    SmallVector<CallInst *, 1> Assumes;
    findDevirtualizableCallsForTypeTest(DevirtCalls, Assumes, TypeTest,
                                        FAM.getResult<DominatorTreeAnalysis>(F));
    Value *VTable = TypeTest->getArgOperand(0)->stripPointerCasts();
    for (const DevirtCallSite &DC : DevirtCalls)
      Calls.push_back(
          {&DC.CB, VTable, TypeIdMD->getMetadata(), DC.Offset});
  }
  if (LocalTypeTests.empty())
    return false;

  if (!Calls.empty())
    collectAddressPoints();

  SmallPtrSet<CallBase *, 16> Visited;
  for (const VirtualCall &Call : Calls) {
    CallBase &CB = *Call.CB;
    if (!Visited.insert(&CB).second || CB.getCalledFunction() ||
        CB.hasOperandBundles() || IncompleteTypeIds.contains(Call.TypeId))
      continue;
    SmallVector<CallTarget, 4> Targets;
    if (findTargets(Call, Targets))
      devirtualize(Call, Targets);
  }

  // Type tests are only used by whole program devirtualization and control
  // flow integrity, both of which require LTO for module-local type
  // identifiers to be useful. Remove them now that they are no longer needed.
  for (CallInst *TypeTest : LocalTypeTests) {
    for (User *U : make_early_inc_range(TypeTest->users()))
      if (auto *Assume = dyn_cast<AssumeInst>(U))
        Assume->eraseFromParent();
    if (TypeTest->use_empty()) {
      Value *VTable = TypeTest->getArgOperand(0);
      TypeTest->eraseFromParent();
      RecursivelyDeleteTriviallyDeadInstructions(VTable);
    }
  }
  return true;
}

PreservedAnalyses TULocalDevirtPass::run(Module &M,
                                         ModuleAnalysisManager &MAM) {
  auto &FAM = MAM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();
  if (!TULocalDevirt(M, FAM).run())
    return PreservedAnalyses::all();
  return PreservedAnalyses::none();
}
