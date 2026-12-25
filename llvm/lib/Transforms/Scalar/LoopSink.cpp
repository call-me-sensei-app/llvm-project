//===-- LoopSink.cpp - Loop Sink Pass -------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass does the inverse transformation of what LICM does.
// It traverses all of the instructions in the loop's preheader and sinks
// them to the loop body where frequency is lower than the loop's preheader.
// This pass is a reverse-transformation of LICM. It differs from the Sink
// pass in the following ways:
//
// * It only handles sinking of instructions from the loop's preheader to the
//   loop's body
// * It uses alias set tracker to get more accurate alias info
// * It uses block frequency info to find the optimal sinking locations
//
// Overall algorithm:
//
// For I in Preheader:
//   InsertBBs = BBs that uses I
//   For BB in sorted(LoopBBs):
//     DomBBs = BBs in InsertBBs that are dominated by BB
//     if freq(DomBBs) > freq(BB)
//       InsertBBs = UseBBs - DomBBs + BB
//   For BB in InsertBBs:
//     Insert I at BB's beginning
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopSink.h"
#include "ScalarOptions.h"
#include "llvm/ADT/SetOperations.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/LoopIterator.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/MemorySSAUpdater.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/DebugProgramInstruction.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/IR/ProfDataUtils.h"
#include "llvm/Support/BranchProbability.h"
#include "llvm/Transforms/Scalar.h"
#include "llvm/Transforms/Scalar/DeadStoreElimination.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
using namespace llvm;
using namespace llvm::PatternMatch;

#define DEBUG_TYPE "loopsink"

STATISTIC(NumLoopSunk, "Number of instructions sunk into loop");
STATISTIC(NumLoopSunkCloned, "Number of cloned instructions sunk into loop");
STATISTIC(NumColdCallLoopsSplit,
          "Number of loops split to isolate cold clobbering calls");
STATISTIC(NumTrapExitsNarrowed,
          "Number of invariant header trap exits narrowed to loop latch");

/// Minimum hot-to-cold !prof branch weight ratio required to treat a
/// single-predecessor block with a may-write call as a cold slow path.
static constexpr uint64_t ColdCallHotToColdRatio = 64;

/// Return adjusted total frequency of \p BBs.
///
/// * If there is only one BB, sinking instruction will not introduce code
///   size increase. Thus there is no need to adjust the frequency.
/// * If there are more than one BB, sinking would lead to code size increase.
///   In this case, we add some "tax" to the total frequency to make it harder
///   to sink. E.g.
///     Freq(Preheader) = 100
///     Freq(BBs) = sum(50, 49) = 99
///   Even if Freq(BBs) < Freq(Preheader), we will not sink from Preheade to
///   BBs as the difference is too small to justify the code size increase.
///   To model this, The adjusted Freq(BBs) will be:
///     AdjustedFreq(BBs) = 99 / SinkFrequencyPercentThreshold%
static BlockFrequency adjustedSumFreq(const ScalarOptions &Opts,
                                      SmallPtrSetImpl<BasicBlock *> &BBs,
                                      BlockFrequencyInfo &BFI) {
  BlockFrequency T(0);
  for (BasicBlock *B : BBs)
    T += BFI.getBlockFreq(B);
  if (BBs.size() > 1)
    T /= BranchProbability(Opts.sink_freq_percent_threshold, 100);
  return T;
}

/// Return a set of basic blocks to insert sinked instructions.
///
/// The returned set of basic blocks (BBsToSinkInto) should satisfy:
///
/// * Inside the loop \p L
/// * For each UseBB in \p UseBBs, there is at least one BB in BBsToSinkInto
///   that domintates the UseBB
/// * Has minimum total frequency that is no greater than preheader frequency
///
/// The purpose of the function is to find the optimal sinking points to
/// minimize execution cost, which is defined as "sum of frequency of
/// BBsToSinkInto".
/// As a result, the returned BBsToSinkInto needs to have minimum total
/// frequency.
/// Additionally, if the total frequency of BBsToSinkInto exceeds preheader
/// frequency, the optimal solution is not sinking (return empty set).
///
/// \p ColdLoopBBs is used to help find the optimal sinking locations.
/// It stores a list of BBs that is:
///
/// * Inside the loop \p L
/// * Has a frequency no larger than the loop's preheader
/// * Sorted by BB frequency
///
/// The complexity of the function is O(UseBBs.size() * ColdLoopBBs.size()).
/// To avoid expensive computation, we cap the maximum UseBBs.size() in its
/// caller.
static SmallPtrSet<BasicBlock *, 2>
findBBsToSinkInto(const ScalarOptions &Opts, const Loop &L,
                  const SmallPtrSetImpl<BasicBlock *> &UseBBs,
                  const SmallVectorImpl<BasicBlock *> &ColdLoopBBs,
                  DominatorTree &DT, BlockFrequencyInfo &BFI) {
  SmallPtrSet<BasicBlock *, 2> BBsToSinkInto;
  if (UseBBs.size() == 0)
    return BBsToSinkInto;

  BBsToSinkInto.insert_range(UseBBs);
  SmallPtrSet<BasicBlock *, 2> BBsDominatedByColdestBB;

  // For every iteration:
  //   * Pick the ColdestBB from ColdLoopBBs
  //   * Find the set BBsDominatedByColdestBB that satisfy:
  //     - BBsDominatedByColdestBB is a subset of BBsToSinkInto
  //     - Every BB in BBsDominatedByColdestBB is dominated by ColdestBB
  //   * If Freq(ColdestBB) < Freq(BBsDominatedByColdestBB), remove
  //     BBsDominatedByColdestBB from BBsToSinkInto, add ColdestBB to
  //     BBsToSinkInto
  for (BasicBlock *ColdestBB : ColdLoopBBs) {
    BBsDominatedByColdestBB.clear();
    for (BasicBlock *SinkedBB : BBsToSinkInto)
      if (DT.dominates(ColdestBB, SinkedBB))
        BBsDominatedByColdestBB.insert(SinkedBB);
    if (BBsDominatedByColdestBB.size() == 0)
      continue;
    if (adjustedSumFreq(Opts, BBsDominatedByColdestBB, BFI) >
        BFI.getBlockFreq(ColdestBB)) {
      for (BasicBlock *DominatedBB : BBsDominatedByColdestBB) {
        BBsToSinkInto.erase(DominatedBB);
      }
      BBsToSinkInto.insert(ColdestBB);
      continue;
    }
    // Otherwise, see if we can stop the search through the cold BBs early.
    // Since the ColdLoopBBs list is sorted in increasing magnitude of
    // frequency the cold BB frequencies can only get larger. The
    // BBsToSinkInto set can only get smaller and have a smaller
    // adjustedSumFreq, due to the earlier checking. So once we find a cold BB
    // with a frequency at least as large as the adjustedSumFreq of the
    // current BBsToSinkInto set, the earlier frequency check can never be
    // true for a future iteration. Note we could do check this more
    // aggressively earlier, but in practice this ended up being more
    // expensive overall (added checking to the critical path through the loop
    // that often ended up continuing early due to an empty
    // BBsDominatedByColdestBB set, and the frequency check there was false
    // most of the time anyway).
    if (adjustedSumFreq(Opts, BBsToSinkInto, BFI) <=
        BFI.getBlockFreq(ColdestBB))
      break;
  }

  // Can't sink into blocks that have no valid insertion point.
  for (BasicBlock *BB : BBsToSinkInto) {
    if (BB->getFirstInsertionPt() == BB->end()) {
      BBsToSinkInto.clear();
      break;
    }
  }

  // If the total frequency of BBsToSinkInto is larger than preheader frequency,
  // do not sink.
  if (adjustedSumFreq(Opts, BBsToSinkInto, BFI) >
      BFI.getBlockFreq(L.getLoopPreheader()))
    BBsToSinkInto.clear();
  return BBsToSinkInto;
}

// Sinks \p I from the loop \p L's preheader to its uses. Returns true if
// sinking is successful.
// \p LoopBlockNumber is used to sort the insertion blocks to ensure
// determinism.
static bool
sinkInstruction(const ScalarOptions &Opts, Loop &L, Instruction &I,
                const SmallVectorImpl<BasicBlock *> &ColdLoopBBs,
                const SmallDenseMap<BasicBlock *, int, 16> &LoopBlockNumber,
                LoopInfo &LI, const SinkAndHoistDependencies &Deps,
                BlockFrequencyInfo &BFI) {
  // Compute the set of blocks in loop L which contain a use of I.
  SmallPtrSet<BasicBlock *, 2> BBs;
  for (auto &U : I.uses()) {
    Instruction *UI = cast<Instruction>(U.getUser());

    // We cannot sink I if it has uses outside of the loop.
    if (!L.contains(LI.getLoopFor(UI->getParent())))
      return false;

    if (!isa<PHINode>(UI)) {
      BBs.insert(UI->getParent());
      continue;
    }

    // We cannot sink I to PHI-uses, try to look through PHI to find the incoming
    // block of the value being used.
    PHINode *PN = dyn_cast<PHINode>(UI);
    BasicBlock *PhiBB = PN->getIncomingBlock(U);

    // If value's incoming block is from loop preheader directly, there's no
    // place to sink to, bailout.
    if (L.getLoopPreheader() == PhiBB)
      return false;

    BBs.insert(PhiBB);
  }

  // findBBsToSinkInto is O(BBs.size() * ColdLoopBBs.size()). We cap the max
  // BBs.size() to avoid expensive computation.
  // FIXME: Handle code size growth for min_size and opt_size.
  if (BBs.size() > Opts.max_uses_for_sinking)
    return false;

  // Find the set of BBs that we should insert a copy of I.
  SmallPtrSet<BasicBlock *, 2> BBsToSinkInto =
      findBBsToSinkInto(Opts, L, BBs, ColdLoopBBs, Deps.DT, BFI);
  if (BBsToSinkInto.empty())
    return false;

  // Return if any of the candidate blocks to sink into is non-cold.
  if (BBsToSinkInto.size() > 1 &&
      !llvm::set_is_subset(BBsToSinkInto, LoopBlockNumber))
    return false;

  // Copy the final BBs into a vector and sort them using the total ordering
  // of the loop block numbers as iterating the set doesn't give a useful
  // order. No need to stable sort as the block numbers are a total ordering.
  SmallVector<BasicBlock *, 2> SortedBBsToSinkInto;
  llvm::append_range(SortedBBsToSinkInto, BBsToSinkInto);
  if (SortedBBsToSinkInto.size() > 1) {
    llvm::sort(SortedBBsToSinkInto, [&](BasicBlock *A, BasicBlock *B) {
      return LoopBlockNumber.find(A)->second < LoopBlockNumber.find(B)->second;
    });
  }

  BasicBlock *MoveBB = *SortedBBsToSinkInto.begin();
  // I is moved rather than erased, drop it if it is a cached earliest escape.
  Deps.EEA.removeInstruction(&I);
  // FIXME: Optimize the efficiency for cloned value replacement. The current
  //        implementation is O(SortedBBsToSinkInto.size() * I.num_uses()).
  for (BasicBlock *N : ArrayRef(SortedBBsToSinkInto).drop_front(1)) {
    assert(LoopBlockNumber.find(N)->second >
               LoopBlockNumber.find(MoveBB)->second &&
           "BBs not sorted!");
    // Clone I and replace its uses.
    Instruction *IC = I.clone();
    IC->setName(I.getName());
    IC->insertBefore(N->getFirstInsertionPt());

    if (Deps.MSSAU.getMemorySSA()->getMemoryAccess(&I)) {
      // Create a new MemoryAccess and let MemorySSA set its defining access.
      MemoryAccess *NewMemAcc = Deps.MSSAU.createMemoryAccessInBB(
          IC, nullptr, N, MemorySSA::Beginning);
      if (NewMemAcc) {
        if (auto *MemDef = dyn_cast<MemoryDef>(NewMemAcc))
          Deps.MSSAU.insertDef(MemDef, /*RenameUses=*/true);
        else {
          auto *MemUse = cast<MemoryUse>(NewMemAcc);
          Deps.MSSAU.insertUse(MemUse, /*RenameUses=*/true);
        }
      }
    }

    // Replaces uses of I with IC in N, except PHI-use which is being taken
    // care of by defs in PHI's incoming blocks.
    I.replaceUsesWithIf(IC, [N](Use &U) {
      Instruction *UIToReplace = cast<Instruction>(U.getUser());
      return UIToReplace->getParent() == N && !isa<PHINode>(UIToReplace);
    });
    // Replaces uses of I with IC in blocks dominated by N
    replaceDominatedUsesWith(&I, IC, Deps.DT, N);
    LLVM_DEBUG(dbgs() << "Sinking a clone of " << I << " To: " << N->getName()
                      << '\n');
    NumLoopSunkCloned++;
  }
  LLVM_DEBUG(dbgs() << "Sinking " << I << " To: " << MoveBB->getName() << '\n');
  NumLoopSunk++;
  I.moveBefore(MoveBB->getFirstInsertionPt());

  if (MemoryUseOrDef *OldMemAcc = cast_or_null<MemoryUseOrDef>(
          Deps.MSSAU.getMemorySSA()->getMemoryAccess(&I)))
    Deps.MSSAU.moveToPlace(OldMemAcc, MoveBB, MemorySSA::Beginning);

  return true;
}

/// Sinks instructions from loop's preheader to the loop body if the
/// sum frequency of inserted copy is smaller than preheader's frequency.
static bool sinkLoopInvariantInstructions(Loop &L,
                                          const SinkAndHoistDependencies &Deps,
                                          LoopInfo &LI, BlockFrequencyInfo &BFI,
                                          ScalarEvolution *SE) {
  const ScalarOptions &Opts = getScalarOptions(L);
  BasicBlock *Preheader = L.getLoopPreheader();
  assert(Preheader && "Expected loop to have preheader");

  assert(Preheader->getParent()->hasProfileData() &&
         "Unexpected call when profile data unavailable.");

  const BlockFrequency PreheaderFreq = BFI.getBlockFreq(Preheader);
  // If there are no basic blocks with lower frequency than the preheader then
  // we can avoid the detailed analysis as we will never find profitable sinking
  // opportunities.
  if (all_of(L.blocks(), [&](const BasicBlock *BB) {
        return BFI.getBlockFreq(BB) > PreheaderFreq;
      }))
    return false;

  SinkAndHoistLICMFlags LICMFlags(/*IsSink=*/true, L,
                                  *Deps.MSSAU.getMemorySSA());

  bool Changed = false;

  // Sort loop's basic blocks by frequency
  SmallVector<BasicBlock *, 10> ColdLoopBBs;
  SmallDenseMap<BasicBlock *, int, 16> LoopBlockNumber;
  int i = 0;
  for (BasicBlock *B : L.blocks())
    if (BFI.getBlockFreq(B) < BFI.getBlockFreq(L.getLoopPreheader())) {
      ColdLoopBBs.push_back(B);
      LoopBlockNumber[B] = ++i;
    }
  llvm::stable_sort(ColdLoopBBs, [&](BasicBlock *A, BasicBlock *B) {
    return BFI.getBlockFreq(A) < BFI.getBlockFreq(B);
  });

  // Traverse preheader's instructions in reverse order because if A depends
  // on B (A appears after B), A needs to be sunk first before B can be
  // sinked.
  for (Instruction &I : llvm::make_early_inc_range(llvm::reverse(*Preheader))) {
    if (isa<PHINode>(&I))
      continue;
    // No need to check for instruction's operands are loop invariant.
    assert(L.hasLoopInvariantOperands(&I) &&
           "Insts in a loop's preheader should have loop invariant operands!");
    if (!canSinkOrHoistInst(I, Deps, &L, false, LICMFlags))
      continue;
    if (sinkInstruction(Opts, L, I, ColdLoopBBs, LoopBlockNumber, LI, Deps,
                        BFI)) {
      Changed = true;
      if (SE)
        SE->forgetBlockAndLoopDispositions(&I);
    }
  }

  return Changed;
}

/// If \p BI has >= ColdCallHotToColdRatio:1 !prof branch weights and its cold
/// successor is a single-predecessor block containing a non-debug,
/// non-lifetime may-write call, return that cold successor; otherwise nullptr.
static BasicBlock *getColdClobberingTarget(const CondBrInst &BI) {
  if (BI.getSuccessor(0) == BI.getSuccessor(1))
    return nullptr;
  uint64_t W0 = 0, W1 = 0;
  if (!extractBranchWeights(BI, W0, W1))
    return nullptr;
  BasicBlock *ColdSucc = nullptr;
  if (W0 >= ColdCallHotToColdRatio * std::max<uint64_t>(W1, 1))
    ColdSucc = BI.getSuccessor(1);
  else if (W1 >= ColdCallHotToColdRatio * std::max<uint64_t>(W0, 1))
    ColdSucc = BI.getSuccessor(0);
  else
    return nullptr;
  if (ColdSucc->getSinglePredecessor() != BI.getParent())
    return nullptr;
  for (Instruction &I : *ColdSucc) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && CI->mayWriteToMemory() && !isa<DbgInfoIntrinsic>(CI) &&
        !CI->isLifetimeStartOrEnd() && !CI->doesNotReturn() &&
        !CI->onlyAccessesInaccessibleMemory())
      return ColdSucc;
  }
  return nullptr;
}

/// Fast O(N) pre-check before requesting LoopInfo/AA/DT: returns true iff \p F
/// has a conditional branch with >= 64:1 !prof branch weights whose cold
/// single-predecessor target contains a may-write call (e.g. vector growth
/// slow paths).
static bool hasColdCallLoopSplitCandidate(Function &F) {
  if (F.isPresplitCoroutine() ||
      !getScalarOptions(F).enable_cold_call_loop_split || F.hasOptSize())
    return false;
  for (BasicBlock &BB : F) {
    if (auto *BI = dyn_cast<CondBrInst>(BB.getTerminator()))
      if (getColdClobberingTarget(*BI))
        return true;
  }
  return false;
}

/// Create a fresh distinct llvm.loop MDNode preserving llvm.loop.mustprogress
/// (if present) so the outer restart loop never shares an MDNode ID with the
/// inner fast loop.
static MDNode *cloneLoopMetadataForOuterLoop(MDNode *OrigLoopID,
                                             LLVMContext &Ctx) {
  if (!OrigLoopID)
    return nullptr;
  bool HasMustProgress = false;
  for (unsigned I = 1, E = OrigLoopID->getNumOperands(); I < E; ++I) {
    auto *MD = dyn_cast<MDNode>(OrigLoopID->getOperand(I));
    if (MD && MD->getNumOperands() >= 1) {
      if (auto *S = dyn_cast<MDString>(MD->getOperand(0)))
        if (S->getString() == "llvm.loop.mustprogress")
          HasMustProgress = true;
    }
  }
  if (!HasMustProgress)
    return nullptr;
  TempMDTuple Temp = MDNode::getTemporary(Ctx, {});
  MDNode *MustProgressMD =
      MDNode::get(Ctx, MDString::get(Ctx, "llvm.loop.mustprogress"));
  Metadata *Args[] = {Temp.get(), MustProgressMD};
  MDNode *NewID = MDNode::getDistinct(Ctx, Args);
  NewID->replaceOperandWith(0, NewID);
  return NewID;
}

static constexpr unsigned MaxColdSplitAAQueries = 1024;

/// Hoist loop-invariant loads and pure instructions out of \p InnerL into its
/// preheader \p OuterHeader when no instruction inside \p InnerL may clobber.
static bool hoistInvariantInstsFromInnerLoop(Loop &InnerL,
                                             BasicBlock *OuterHeader,
                                             LoopInfo &LI, DominatorTree &DT,
                                             AAResults &AA) {
  BasicBlock *Header = InnerL.getHeader();
  if (!Header || !InnerL.getLoopLatch() ||
      OuterHeader != InnerL.getLoopPreheader())
    return false;

  SmallVector<Instruction *, 16> MemWriters;
  bool HasLoopLocalAliasScopes = false;
  for (BasicBlock *BB : InnerL.blocks())
    for (Instruction &I : *BB) {
      if (isa<NoAliasScopeDeclInst>(&I))
        HasLoopLocalAliasScopes = true;
      if (I.mayWriteToMemory())
        MemWriters.push_back(&I);
    }

  // Determine which instructions in Header are guaranteed to execute on every
  // entry to Header (before the first instruction that may exit/throw/trap).
  SmallPtrSet<Instruction *, 16> GuaranteedInHeader;
  for (Instruction &I : *Header) {
    if (isa<PHINode>(&I) || I.isTerminator())
      continue;
    GuaranteedInHeader.insert(&I);
    if (!isGuaranteedToTransferExecutionToSuccessor(&I))
      break;
  }

  LoopBlocksRPO RPO(&InnerL);
  RPO.perform(&LI);

  bool AnyHoisted = false;
  unsigned AAQueries = 0;
  Instruction *InsertPt = OuterHeader->getTerminator();
  for (unsigned Iter = 0; Iter < 8; ++Iter) {
    // Keep BatchAA scoped to the read-only query phase of each round (no IR
    // mutations while BatchAA is live), then move collected instructions.
    SmallVector<std::pair<Instruction *, bool>, 8> ToHoist;
    {
      BatchAAResults BatchAA(AA);
      for (BasicBlock *BB : RPO) {
        for (Instruction &I : *BB) {
          if (isa<PHINode>(&I) || I.isTerminator() || isa<AllocaInst>(&I) ||
              isa<DbgInfoIntrinsic>(&I))
            continue;
          if (!InnerL.hasLoopInvariantOperands(&I))
            continue;

          bool Guaranteed = GuaranteedInHeader.contains(&I);
          if (auto *LoadI = dyn_cast<LoadInst>(&I)) {
            if (!LoadI->isSimple())
              continue;
            if (!Guaranteed &&
                !isSafeToSpeculativelyExecute(LoadI, InsertPt, nullptr, &DT))
              continue;
            MemoryLocation Loc = MemoryLocation::get(LoadI);
            if (HasLoopLocalAliasScopes) {
              // Do not rely on loop-local noalias scopes across iterations.
              Loc.AATags.Scope = nullptr;
              Loc.AATags.NoAlias = nullptr;
            }
            bool Clobbered = false;
            for (Instruction *W : MemWriters) {
              if (AAQueries >= MaxColdSplitAAQueries) {
                Clobbered = true;
                break;
              }
              ++AAQueries;
              if (isModSet(BatchAA.getModRefInfo(W, Loc))) {
                Clobbered = true;
                break;
              }
            }
            if (Clobbered)
              continue;
            ToHoist.push_back({LoadI, Guaranteed});
            continue;
          }

          if (I.mayReadOrWriteMemory() || I.mayHaveSideEffects())
            continue;
          if (!isSafeToSpeculativelyExecute(&I, InsertPt, nullptr, &DT))
            continue;
          ToHoist.push_back({&I, Guaranteed});
        }
      }
    }
    if (ToHoist.empty())
      break;
    for (auto [I, Guaranteed] : ToHoist) {
      if (auto *LoadI = dyn_cast<LoadInst>(I)) {
        if (!Guaranteed)
          LoadI->dropUBImplyingAttrsAndMetadata();
        if (HasLoopLocalAliasScopes) {
          LoadI->setMetadata(LLVMContext::MD_alias_scope, nullptr);
          LoadI->setMetadata(LLVMContext::MD_noalias, nullptr);
        }
      } else if (!Guaranteed) {
        I->dropUBImplyingAttrsAndMetadata();
        I->dropPoisonGeneratingAnnotations();
      }
      I->moveBefore(InsertPt->getIterator());
      I->updateLocationAfterHoist();
    }
    AnyHoisted = true;
  }
  return AnyHoisted;
}

/// If \p InnerL has a header bounds check `if (i >= inv_sz) trap()` (with no
/// side effects before the check) and latch exit `if (i + 1 == inv_bound)`,
/// move the initial check `i_start < inv_sz` to the preheader, tighten the
/// latch backedge condition to `i_next <u limit` where
/// `limit = select(i_start < inv_bound, umin(inv_bound, inv_sz), inv_sz)`,
/// and check `limit == inv_bound` on latch exit to branch to either the normal
/// exit or the trap block.
static bool narrowInvariantTrapExit(Loop &InnerL, DominatorTree &DT) {
  BasicBlock *PreH = InnerL.getLoopPreheader();
  BasicBlock *Header = InnerL.getHeader();
  BasicBlock *Latch = InnerL.getLoopLatch();
  if (!PreH || !Header || !Latch || Header == Latch ||
      !InnerL.isLCSSAForm(DT) || !isa<UncondBrInst>(PreH->getTerminator()))
    return false;

  auto *HdrBI = dyn_cast<CondBrInst>(Header->getTerminator());
  if (!HdrBI)
    return false;

  BasicBlock *Body = nullptr;
  BasicBlock *TrapBB = nullptr;
  bool TrapOnTrue = false;
  if (InnerL.contains(HdrBI->getSuccessor(0)) &&
      !InnerL.contains(HdrBI->getSuccessor(1))) {
    Body = HdrBI->getSuccessor(0);
    TrapBB = HdrBI->getSuccessor(1);
    TrapOnTrue = false;
  } else if (InnerL.contains(HdrBI->getSuccessor(1)) &&
             !InnerL.contains(HdrBI->getSuccessor(0))) {
    Body = HdrBI->getSuccessor(1);
    TrapBB = HdrBI->getSuccessor(0);
    TrapOnTrue = true;
  } else {
    return false;
  }

  // TrapBB must have single predecessor Header, no PHIs, and contain only
  // llvm.trap() + unreachable.
  if (TrapBB->getSinglePredecessor() != Header || !TrapBB->phis().empty())
    return false;
  bool SawTrap = false;
  for (Instruction &I : *TrapBB) {
    if (isa<DbgInfoIntrinsic>(&I) || isa<PseudoProbeInst>(&I))
      continue;
    if (auto *II = dyn_cast<IntrinsicInst>(&I)) {
      if (II->getIntrinsicID() == Intrinsic::trap && !SawTrap) {
        SawTrap = true;
        continue;
      }
    }
    if (isa<UnreachableInst>(&I) && SawTrap)
      continue;
    return false;
  }
  if (!SawTrap)
    return false;

  // Every instruction in Header before the branch must be pure and guaranteed
  // to transfer execution so skipping Header on i_start >= inv_sz is exact.
  for (Instruction &I : *Header) {
    if (isa<PHINode>(&I) || I.isTerminator() || isa<DbgInfoIntrinsic>(&I))
      continue;
    if (I.mayReadOrWriteMemory() || I.mayHaveSideEffects() ||
        !isGuaranteedToTransferExecutionToSuccessor(&I))
      return false;
  }

  // Match Header condition: Body is taken iff `IV <u InvSz`.
  // Require single use so HdrCmp cannot survive observing unfrozen InvSz
  // after HdrBI is rewritten in terms of FrozenSz.
  auto *HdrCmp = dyn_cast<ICmpInst>(HdrBI->getCondition());
  if (!HdrCmp || !HdrCmp->hasOneUse())
    return false;
  ICmpInst::Predicate BodyPred =
      TrapOnTrue ? HdrCmp->getInversePredicate() : HdrCmp->getPredicate();
  Value *IVVal = nullptr;
  Value *InvSz = nullptr;
  if (BodyPred == ICmpInst::ICMP_ULT) {
    IVVal = HdrCmp->getOperand(0);
    InvSz = HdrCmp->getOperand(1);
  } else if (BodyPred == ICmpInst::ICMP_UGT) {
    InvSz = HdrCmp->getOperand(0);
    IVVal = HdrCmp->getOperand(1);
  } else {
    return false;
  }

  auto *IV = dyn_cast<PHINode>(IVVal);
  if (!IV || IV->getParent() != Header || IV->getNumIncomingValues() != 2 ||
      !IV->getType()->isIntegerTy() || !InnerL.isLoopInvariant(InvSz))
    return false;
  Value *IVStart = IV->getIncomingValueForBlock(PreH);
  Value *IVNext = IV->getIncomingValueForBlock(Latch);
  if (!match(IVNext, m_Add(m_Specific(IV), m_SpecificInt(1))))
    return false;

  // Match Latch terminator: NormalExit taken iff `IVNext == InvBound`.
  auto *LatchBI = dyn_cast<CondBrInst>(Latch->getTerminator());
  if (!LatchBI)
    return false;
  BasicBlock *NormalExit = nullptr;
  bool ExitOnTrue = false;
  if (LatchBI->getSuccessor(1) == Header &&
      !InnerL.contains(LatchBI->getSuccessor(0))) {
    NormalExit = LatchBI->getSuccessor(0);
    ExitOnTrue = true;
  } else if (LatchBI->getSuccessor(0) == Header &&
             !InnerL.contains(LatchBI->getSuccessor(1))) {
    NormalExit = LatchBI->getSuccessor(1);
    ExitOnTrue = false;
  } else {
    return false;
  }

  // Require single use so LatchCmp cannot survive observing unfrozen InvBound
  // after LatchBI is rewritten in terms of FrozenBound / Limit.
  auto *LatchCmp = dyn_cast<ICmpInst>(LatchBI->getCondition());
  if (!LatchCmp || !LatchCmp->hasOneUse())
    return false;
  ICmpInst::Predicate ExitPred =
      ExitOnTrue ? LatchCmp->getPredicate() : LatchCmp->getInversePredicate();
  if (ExitPred != ICmpInst::ICMP_EQ)
    return false;
  Value *InvBound = nullptr;
  if (LatchCmp->getOperand(0) == IVNext)
    InvBound = LatchCmp->getOperand(1);
  else if (LatchCmp->getOperand(1) == IVNext)
    InvBound = LatchCmp->getOperand(0);
  else
    return false;
  if (!InnerL.isLoopInvariant(InvBound))
    return false;

  // Rewrite!
  Function &F = *Header->getParent();
  LLVMContext &Ctx = F.getContext();

  // Compute undef-safety checks and capture branch weights before mutating the
  // CFG (while DT is completely up to date).
  Instruction *OldPreTerm = PreH->getTerminator();
  bool NeedFreezeStart =
      !isGuaranteedNotToBeUndef(IVStart, nullptr, OldPreTerm, &DT);
  bool NeedFreezeSz =
      !isGuaranteedNotToBeUndef(InvSz, nullptr, OldPreTerm, &DT);
  bool NeedFreezeBound =
      !isGuaranteedNotToBeUndef(InvBound, nullptr, OldPreTerm, &DT);

  uint64_t HdrW0 = 0, HdrW1 = 0;
  bool HasHdrProf = extractBranchWeights(*HdrBI, HdrW0, HdrW1);
  uint64_t LatchW0 = 0, LatchW1 = 0;
  bool HasLatchProf = extractBranchWeights(*LatchBI, LatchW0, LatchW1);
  bool EmitTrapProf = HasHdrProf || HasLatchProf || F.hasProfileData();

  // Kill any debug variable records/intrinsics in TrapBB that reference values
  // defined inside InnerL, since TrapBB will become reachable from PreH where
  // inner-loop definitions do not dominate TrapBB.
  auto RefersToInnerLoop = [&](Value *V) {
    auto *Inst = dyn_cast_or_null<Instruction>(V);
    return Inst && InnerL.contains(Inst->getParent());
  };
  for (Instruction &I : llvm::make_early_inc_range(*TrapBB)) {
    for (DbgRecord &DR : I.getDbgRecordRange()) {
      if (auto *DVR = dyn_cast<DbgVariableRecord>(&DR)) {
        if (any_of(DVR->location_ops(), RefersToInnerLoop))
          DVR->setKillLocation();
        if (DVR->isDbgAssign() && RefersToInnerLoop(DVR->getAddress()))
          DVR->setKillAddress();
      }
    }
    if (auto *DVI = dyn_cast<DbgVariableIntrinsic>(&I)) {
      bool KillsLoc =
          any_of(DVI->getWrappedLocation().location_ops(), RefersToInnerLoop);
      if (auto *DAI = dyn_cast<DbgAssignIntrinsic>(DVI)) {
        auto AddrOps = RawLocationWrapper(DAI->getRawAddress()).location_ops();
        KillsLoc |= any_of(AddrOps, RefersToInnerLoop);
      }
      if (KillsLoc)
        DVI->eraseFromParent();
    }
  }

  DebugLoc HdrDL = HdrBI->getDebugLoc();
  DebugLoc LatchDL = LatchBI->getDebugLoc();

  // 1. Preheader check: if (IVStart <u InvSz) goto InnerPre else goto TrapBB.
  // Freeze values that may be undef so multiple comparisons observe one
  // consistent concrete value (preserving exact semantics under undef).
  BasicBlock *InnerPre =
      BasicBlock::Create(Ctx, PreH->getName() + ".trapok", &F, Header);
  Value *FrozenStart = IVStart;
  Value *FrozenSz = InvSz;
  {
    IRBuilder<> PreB(OldPreTerm);
    PreB.SetCurrentDebugLocation(HdrDL);
    if (NeedFreezeStart)
      FrozenStart = PreB.CreateFreeze(FrozenStart, "trap.start.fr");
    if (NeedFreezeSz)
      FrozenSz = PreB.CreateFreeze(FrozenSz, "trap.sz.fr");
    Value *StartOk = PreB.CreateICmpULT(FrozenStart, FrozenSz, "trap.start.ok");
    CondBrInst *PreBI = PreB.CreateCondBr(StartOk, InnerPre, TrapBB);
    if (HasHdrProf) {
      uint64_t OkW = TrapOnTrue ? HdrW1 : HdrW0;
      uint64_t TrapW = TrapOnTrue ? HdrW0 : HdrW1;
      setFittedBranchWeights(*PreBI, {OkW, TrapW}, /*IsExpected=*/false);
    } else if (EmitTrapProf) {
      setBranchWeights(*PreBI, {1000, 1}, /*IsExpected=*/false);
    }
    OldPreTerm->eraseFromParent();
  }
  IRBuilder<> InnerPreB(InnerPre);
  InnerPreB.SetCurrentDebugLocation(HdrDL);
  Value *FrozenBound = InvBound;
  if (NeedFreezeBound)
    FrozenBound = InnerPreB.CreateFreeze(FrozenBound, "trap.bound.fr");
  Value *StartLtBound =
      InnerPreB.CreateICmpULT(FrozenStart, FrozenBound, "start.lt.bound");
  Value *MinBoundSz = InnerPreB.CreateBinaryIntrinsic(
      Intrinsic::umin, FrozenBound, FrozenSz, nullptr, "trap.bound.min");
  Value *Limit =
      InnerPreB.CreateSelect(StartLtBound, MinBoundSz, FrozenSz, "trap.limit");
  InnerPreB.CreateBr(Header);

  for (PHINode &PN : Header->phis()) {
    if (&PN == IV && FrozenStart != IVStart)
      PN.setIncomingValueForBlock(PreH, FrozenStart);
    PN.replaceIncomingBlockWith(PreH, InnerPre);
  }

  // 2. Delete header trap branch: Header -> Body unconditionally.
  {
    IRBuilder<> HdrB(HdrBI);
    HdrB.SetCurrentDebugLocation(HdrDL);
    HdrB.CreateBr(Body);
    HdrBI->eraseFromParent();
    if (HdrCmp->use_empty()) {
      salvageDebugInfo(*HdrCmp);
      HdrCmp->eraseFromParent();
    }
  }

  // 3. Tighten latch exit to Limit using `IVNext <u Limit` (exact since
  //    FrozenStart <u Limit guarantees IV + 1 <= Limit without wrap, and avoids
  //    LSR's ICmpZero rewrite shifting the non-zero-start IV by +1).
  BasicBlock *CheckExit =
      BasicBlock::Create(Ctx, Latch->getName() + ".trapcheck", &F, NormalExit);
  {
    MDNode *LoopMD = LatchBI->getMetadata(LLVMContext::MD_loop);
    IRBuilder<> LatchB(LatchBI);
    LatchB.SetCurrentDebugLocation(LatchDL);
    Value *ContLoop = LatchB.CreateICmpULT(IVNext, Limit, "cont.limit");
    CondBrInst *NewLatchBI = LatchB.CreateCondBr(ContLoop, Header, CheckExit);
    if (LoopMD)
      NewLatchBI->setMetadata(LLVMContext::MD_loop, LoopMD);
    if (HasLatchProf) {
      uint64_t ContW = ExitOnTrue ? LatchW1 : LatchW0;
      uint64_t ExitW = ExitOnTrue ? LatchW0 : LatchW1;
      setFittedBranchWeights(*NewLatchBI, {ContW, ExitW}, /*IsExpected=*/false);
    }
    LatchBI->eraseFromParent();
    if (LatchCmp->use_empty()) {
      salvageDebugInfo(*LatchCmp);
      LatchCmp->eraseFromParent();
    }
  }
  {
    // CheckExit is only entered when IVNext == Limit, so IVNext == FrozenBound
    // is equivalent to Limit == FrozenBound (keeping IVNext single-use inside
    // Latch so LSR does not shift the IV by +1).
    IRBuilder<> ExB(CheckExit);
    ExB.SetCurrentDebugLocation(LatchDL);
    Value *HitNormal = ExB.CreateICmpEQ(Limit, FrozenBound, "hit.normal.exit");
    CondBrInst *CheckBI = ExB.CreateCondBr(HitNormal, NormalExit, TrapBB);
    if (EmitTrapProf)
      setBranchWeights(*CheckBI, {1000, 1}, /*IsExpected=*/false);
  }
  for (PHINode &ExitPN : NormalExit->phis())
    ExitPN.replaceIncomingBlockWith(Latch, CheckExit);

  ++NumTrapExitsNarrowed;
  return true;
}

/// Isolate cold clobbering calls (e.g. vector push_back/emplace_back growth
/// slow paths guarded by >= 64:1 !prof branch weights) out of an innermost
/// loop by turning it into an outer restart loop wrapping a clobber-free inner
/// fast loop, then hoisting newly invariant loads and narrowing invariant
/// header trap exits.
static bool splitColdCallLoopsAndHoist(Function &F, LoopInfo &LI,
                                       DominatorTree &DT,
                                       FunctionAnalysisManager &FAM) {
  if (F.isPresplitCoroutine())
    return false;

  SmallVector<Loop *, 4> CandidateLoops;
  SmallPtrSet<BasicBlock *, 8> ProcessedHeaders;
  auto EnqueueCandidates = [&]() {
    CandidateLoops.clear();
    SmallVector<Loop *, 4> PreorderLoops = LI.getLoopsInPreorder();
    for (Loop *L : llvm::reverse(PreorderLoops))
      if (L->isInnermost() && !ProcessedHeaders.contains(L->getHeader()))
        CandidateLoops.push_back(L);
  };
  EnqueueCandidates();

  bool ChangedAny = false;
  while (!CandidateLoops.empty()) {
    Loop *L = CandidateLoops.pop_back_val();
    BasicBlock *Header = L->getHeader();
    if (!ProcessedHeaders.insert(Header).second)
      continue;
    BasicBlock *Preheader = L->getLoopPreheader();
    BasicBlock *Latch = L->getLoopLatch();
    if (!Preheader || !Latch || Header == Latch || !L->isLoopSimplifyForm() ||
        !L->isLCSSAForm(DT) || L->getNumBlocks() > 64 ||
        !isa<UncondBrInst>(Preheader->getTerminator()) ||
        llvm::count(successors(Latch), Header) != 1)
      continue;

    // Reject loops with EH / indirectbr / allocas / blockaddress to keep CFG
    // rewriting simple and sound.
    bool UnsafeLoop = false;
    SmallPtrSet<BasicBlock *, 4> ColdEntries;
    for (BasicBlock *BB : L->blocks()) {
      Instruction *Term = BB->getTerminator();
      if (BB->hasAddressTaken() || BB->isEHPad() ||
          Term->isSpecialTerminator() || isa<IndirectBrInst>(Term)) {
        UnsafeLoop = true;
        break;
      }
      for (Instruction &I : *BB) {
        if (isa<AllocaInst, FuncletPadInst>(&I) ||
            I.getType()->isTokenLikeTy()) {
          UnsafeLoop = true;
          break;
        }
        if (auto *CB = dyn_cast<CallBase>(&I)) {
          if (CB->isConvergent() || CB->hasFnAttr(Attribute::ReturnsTwice)) {
            UnsafeLoop = true;
            break;
          }
        }
      }
      if (UnsafeLoop)
        break;

      if (BB == Header || BB == Latch)
        continue;
      BasicBlock *Pred = BB->getSinglePredecessor();
      if (!Pred || !L->contains(Pred))
        continue;
      auto *BI = dyn_cast<CondBrInst>(Pred->getTerminator());
      if (BI && getColdClobberingTarget(*BI) == BB)
        ColdEntries.insert(BB);
    }
    if (UnsafeLoop || ColdEntries.empty() || ColdEntries.size() > 4)
      continue;

    // Partition L into HotBlocks (reachable from Header without entering
    // ColdEntries) and ColdOnlyBlocks (L \ HotBlocks) in deterministic order.
    SmallSetVector<BasicBlock *, 32> HotBlocks;
    {
      SmallVector<BasicBlock *, 16> WL;
      WL.push_back(Header);
      HotBlocks.insert(Header);
      while (!WL.empty()) {
        BasicBlock *Cur = WL.pop_back_val();
        for (BasicBlock *Succ : successors(Cur)) {
          if (L->contains(Succ) && !ColdEntries.contains(Succ) &&
              HotBlocks.insert(Succ))
            WL.push_back(Succ);
        }
      }
    }
    if (!HotBlocks.contains(Latch))
      continue;

    SmallSetVector<BasicBlock *, 16> ColdOnlyBlocks;
    for (BasicBlock *BB : L->blocks())
      if (!HotBlocks.contains(BB))
        ColdOnlyBlocks.insert(BB);
    if (ColdOnlyBlocks.empty())
      continue;

    // Collect SharedTailBlocks: HotBlocks reachable from ColdOnlyBlocks
    // without revisiting Header.
    SmallSetVector<BasicBlock *, 8> SharedTailBlocks;
    {
      SmallVector<BasicBlock *, 8> WL;
      for (BasicBlock *C : ColdOnlyBlocks) {
        for (BasicBlock *Succ : successors(C)) {
          if (Succ == Header) {
            UnsafeLoop = true;
            break;
          }
          if (HotBlocks.contains(Succ) && SharedTailBlocks.insert(Succ))
            WL.push_back(Succ);
        }
        if (UnsafeLoop)
          break;
      }
      while (!WL.empty() && !UnsafeLoop) {
        BasicBlock *Cur = WL.pop_back_val();
        for (BasicBlock *Succ : successors(Cur)) {
          if (Succ == Header) {
            if (Cur != Latch)
              UnsafeLoop = true;
            continue;
          }
          if (ColdOnlyBlocks.contains(Succ)) {
            UnsafeLoop = true;
            break;
          }
          if (HotBlocks.contains(Succ) && SharedTailBlocks.insert(Succ))
            WL.push_back(Succ);
        }
      }
    }
    if (UnsafeLoop || !SharedTailBlocks.contains(Latch))
      continue;

    // Verify SharedTailBlocks forms a DAG (no irreducible internal cycles).
    {
      DenseMap<BasicBlock *, uint8_t> Color; // 0=unvisited, 1=visiting, 2=done
      for (BasicBlock *Start : SharedTailBlocks) {
        if (Color.lookup(Start) != 0)
          continue;
        SmallVector<std::pair<BasicBlock *, unsigned>, 8> Stack;
        Stack.push_back({Start, 0});
        Color[Start] = 1;
        while (!Stack.empty() && !UnsafeLoop) {
          auto &[Cur, SuccIdx] = Stack.back();
          Instruction *Term = Cur->getTerminator();
          if (SuccIdx >= Term->getNumSuccessors()) {
            Color[Cur] = 2;
            Stack.pop_back();
            continue;
          }
          BasicBlock *Succ = Term->getSuccessor(SuccIdx++);
          if (!SharedTailBlocks.contains(Succ))
            continue;
          uint8_t C = Color.lookup(Succ);
          if (C == 1) {
            UnsafeLoop = true;
            break;
          }
          if (C == 0) {
            Color[Succ] = 1;
            Stack.push_back({Succ, 0});
          }
        }
        if (UnsafeLoop)
          break;
      }
    }
    if (UnsafeLoop)
      continue;

    // Verify SharedTailBlocks is tiny and safe to duplicate.
    unsigned TailInstCount = 0;
    for (BasicBlock *T : SharedTailBlocks) {
      for (Instruction &I : *T) {
        if (isa<DbgInfoIntrinsic>(&I))
          continue;
        if (auto *CB = dyn_cast<CallBase>(&I)) {
          if (CB->cannotDuplicate() || CB->isInlineAsm()) {
            UnsafeLoop = true;
            break;
          }
        }
        if (!isa<PHINode>(&I))
          ++TailInstCount;
      }
      if (UnsafeLoop)
        break;
    }
    if (UnsafeLoop || TailInstCount > 32)
      continue;

    // Verify every user of any value defined in ColdOnlyBlocks is inside
    // ColdOnlyBlocks, outside L, or a PHINode in SharedTailBlocks.
    for (BasicBlock *C : ColdOnlyBlocks) {
      for (Instruction &I : *C) {
        for (User *U : I.users()) {
          auto *UI = dyn_cast<Instruction>(U);
          if (!UI)
            continue;
          BasicBlock *UBB = UI->getParent();
          if (!L->contains(UBB) || ColdOnlyBlocks.contains(UBB))
            continue;
          if (!SharedTailBlocks.contains(UBB) || !isa<PHINode>(UI)) {
            UnsafeLoop = true;
            break;
          }
        }
        if (UnsafeLoop)
          break;
      }
      if (UnsafeLoop)
        break;
    }
    if (UnsafeLoop)
      continue;

    // Profitability check: require at least one loop-invariant simple load in
    // HotBlocks that is clobbered by ColdOnlyBlocks and NOT by HotBlocks.
    // Scope BatchAA strictly to this read-only profitability scan before any
    // CFG mutations.
    bool HasProfitableLoad = false;
    {
      AAResults &AA = FAM.getResult<AAManager>(F);
      BatchAAResults BatchAA(AA);
      SmallVector<Instruction *, 16> HotWriters, ColdWriters;
      bool HotHasLoopLocalAliasScopes = false;
      for (BasicBlock *BB : HotBlocks)
        for (Instruction &I : *BB) {
          if (isa<NoAliasScopeDeclInst>(&I))
            HotHasLoopLocalAliasScopes = true;
          if (I.mayWriteToMemory())
            HotWriters.push_back(&I);
        }
      for (BasicBlock *BB : ColdOnlyBlocks)
        for (Instruction &I : *BB)
          if (I.mayWriteToMemory())
            ColdWriters.push_back(&I);
      if (ColdWriters.empty())
        continue;

      SmallPtrSet<Instruction *, 16> GuaranteedInHeader;
      for (Instruction &I : *Header) {
        if (isa<PHINode>(&I) || I.isTerminator())
          continue;
        GuaranteedInHeader.insert(&I);
        if (!isGuaranteedToTransferExecutionToSuccessor(&I))
          break;
      }

      unsigned AAQueries = 0;
      bool BudgetExhausted = false;
      Instruction *PreTerm = Preheader->getTerminator();
      for (BasicBlock *BB : HotBlocks) {
        for (Instruction &I : *BB) {
          auto *LoadI = dyn_cast<LoadInst>(&I);
          if (!LoadI || !LoadI->isSimple() ||
              !L->isLoopInvariant(LoadI->getPointerOperand()))
            continue;
          bool Guaranteed = GuaranteedInHeader.contains(LoadI);
          if (!Guaranteed &&
              !isSafeToSpeculativelyExecute(LoadI, PreTerm, nullptr, &DT))
            continue;
          MemoryLocation Loc = MemoryLocation::get(LoadI);
          if (HotHasLoopLocalAliasScopes) {
            Loc.AATags.Scope = nullptr;
            Loc.AATags.NoAlias = nullptr;
          }
          bool HotClobbers = false;
          for (Instruction *W : HotWriters) {
            if (AAQueries >= MaxColdSplitAAQueries) {
              BudgetExhausted = true;
              HotClobbers = true;
              break;
            }
            ++AAQueries;
            if (isModSet(BatchAA.getModRefInfo(W, Loc))) {
              HotClobbers = true;
              break;
            }
          }
          if (BudgetExhausted)
            break;
          if (HotClobbers)
            continue;
          bool ColdClobbers = false;
          for (Instruction *W : ColdWriters) {
            if (AAQueries >= MaxColdSplitAAQueries) {
              BudgetExhausted = true;
              break;
            }
            ++AAQueries;
            if (isModSet(BatchAA.getModRefInfo(W, Loc))) {
              ColdClobbers = true;
              break;
            }
          }
          if (BudgetExhausted)
            break;
          if (ColdClobbers) {
            HasProfitableLoad = true;
            break;
          }
        }
        if (HasProfitableLoad || BudgetExhausted)
          break;
      }
    }
    if (!HasProfitableLoad)
      continue;

    // --- Perform the CFG split ---
    LLVMContext &Ctx = F.getContext();

    // 1. Create OuterHeader between Preheader and Header.
    BasicBlock *OuterHeader =
        BasicBlock::Create(Ctx, Header->getName() + ".outer.hdr", &F, Header);
    DenseMap<PHINode *, PHINode *> HeaderToOuterPHI;
    for (PHINode &PN : Header->phis()) {
      Value *PreVal = PN.getIncomingValueForBlock(Preheader);
      auto *OuterPN = PHINode::Create(PN.getType(), 2, PN.getName() + ".outer",
                                      OuterHeader);
      OuterPN->addIncoming(PreVal, Preheader);
      PN.setIncomingValueForBlock(Preheader, OuterPN);
      PN.replaceIncomingBlockWith(Preheader, OuterHeader);
      HeaderToOuterPHI[&PN] = OuterPN;
    }
    Instruction *PreTerm = Preheader->getTerminator();
    PreTerm->replaceSuccessorWith(Header, OuterHeader);
    auto *OuterBr = UncondBrInst::Create(Header, OuterHeader);
    OuterBr->setDebugLoc(PreTerm->getDebugLoc());

    // 2. Clone SharedTailBlocks for the cold path and adapt any scoped noalias
    //    metadata declared within the cloned blocks.
    ValueToValueMapTy VMap;
    SmallVector<BasicBlock *, 8> ColdTailBlocks;
    for (BasicBlock *T : SharedTailBlocks) {
      BasicBlock *ColdT = CloneBasicBlock(T, VMap, ".coldtail", &F);
      VMap[T] = ColdT;
      ColdTailBlocks.push_back(ColdT);
    }
    {
      SmallVector<MDNode *> NoAliasScopes;
      identifyNoAliasScopesToClone(ColdTailBlocks, NoAliasScopes);
      if (!NoAliasScopes.empty())
        cloneAndAdaptNoAliasScopes(NoAliasScopes, ColdTailBlocks, Ctx,
                                   "coldtail");
    }

    // 3. Rewire ColdOnlyBlocks -> ColdTailBlocks, update PHIs in both copies,
    //    and add incoming edges to loop exit PHIs.
    for (BasicBlock *C : ColdOnlyBlocks) {
      Instruction *Term = C->getTerminator();
      for (unsigned S = 0, E = Term->getNumSuccessors(); S < E; ++S) {
        BasicBlock *Succ = Term->getSuccessor(S);
        if (SharedTailBlocks.contains(Succ))
          Term->setSuccessor(S, cast<BasicBlock>(VMap[Succ]));
      }
    }

    for (BasicBlock *T : SharedTailBlocks) {
      BasicBlock *ColdT = cast<BasicBlock>(VMap[T]);

      // Update ColdT's internal successors to point to cloned ColdTailBlocks.
      Instruction *ColdTerm = ColdT->getTerminator();
      for (unsigned S = 0, E = ColdTerm->getNumSuccessors(); S < E; ++S) {
        BasicBlock *Succ = ColdTerm->getSuccessor(S);
        if (SharedTailBlocks.contains(Succ))
          ColdTerm->setSuccessor(S, cast<BasicBlock>(VMap[Succ]));
      }

      // Filter PHIs in ColdT: keep only edges from ColdOnlyBlocks and
      // SharedTailBlocks (remapping SharedTailBlocks preds to ColdTailBlocks).
      for (PHINode &ColdPN : ColdT->phis()) {
        for (int K = static_cast<int>(ColdPN.getNumIncomingValues()) - 1;
             K >= 0; --K) {
          BasicBlock *IncBB = ColdPN.getIncomingBlock(K);
          if (SharedTailBlocks.contains(IncBB))
            ColdPN.setIncomingBlock(K, cast<BasicBlock>(VMap[IncBB]));
          else if (!ColdOnlyBlocks.contains(IncBB))
            ColdPN.removeIncomingValue(K, /*DeletePHIIfEmpty=*/false);
        }
      }

      // Filter PHIs in original T: remove edges from ColdOnlyBlocks.
      for (PHINode &OrigPN : T->phis()) {
        for (int K = static_cast<int>(OrigPN.getNumIncomingValues()) - 1;
             K >= 0; --K) {
          if (ColdOnlyBlocks.contains(OrigPN.getIncomingBlock(K)))
            OrigPN.removeIncomingValue(K, /*DeletePHIIfEmpty=*/false);
        }
      }

      // Update loop exit PHIs for exits reachable from T.
      SmallPtrSet<BasicBlock *, 4> HandledExits;
      for (BasicBlock *Succ : successors(T)) {
        if (L->contains(Succ) || !HandledExits.insert(Succ).second)
          continue;
        for (PHINode &ExitPN : Succ->phis()) {
          SmallVector<Value *, 2> ValsToAdd;
          for (unsigned K = 0, E = ExitPN.getNumIncomingValues(); K < E; ++K) {
            if (ExitPN.getIncomingBlock(K) == T) {
              Value *V = ExitPN.getIncomingValue(K);
              Value *RemappedV =
                  VMap.count(V) ? static_cast<Value *>(VMap[V]) : V;
              ValsToAdd.push_back(RemappedV);
            }
          }
          for (Value *V : ValsToAdd)
            ExitPN.addIncoming(V, ColdT);
        }
      }
    }

    // 4. Remap operands and debug records inside cloned ColdTailBlocks and
    //    register any cloned llvm.assume intrinsics in AssumptionCache.
    AssumptionCache *AC = FAM.getCachedResult<AssumptionAnalysis>(F);
    remapInstructionsInBlocks(ColdTailBlocks, VMap, AC);

    // 5. Rewire ColdLatch backedge from Header -> OuterHeader with distinct
    //    llvm.loop metadata, and populate OuterHeader PHIs.
    BasicBlock *ColdLatch = cast<BasicBlock>(VMap[Latch]);
    Instruction *ColdLatchTerm = ColdLatch->getTerminator();
    ColdLatchTerm->replaceSuccessorWith(Header, OuterHeader);
    if (MDNode *OrigLoopMD = ColdLatchTerm->getMetadata(LLVMContext::MD_loop))
      ColdLatchTerm->setMetadata(
          LLVMContext::MD_loop,
          cloneLoopMetadataForOuterLoop(OrigLoopMD, Ctx));
    for (PHINode &PN : Header->phis()) {
      PHINode *OuterPN = HeaderToOuterPHI[&PN];
      Value *LatchVal = PN.getIncomingValueForBlock(Latch);
      Value *ColdLatchVal = VMap.count(LatchVal)
                                ? static_cast<Value *>(VMap[LatchVal])
                                : LatchVal;
      OuterPN->addIncoming(ColdLatchVal, ColdLatch);
    }

    // 6. Invalidate stale dependent analyses (including ScalarEvolution,
    //    SCEVAA/AAManager, and LoopAnalysisManagerFunctionProxy) BEFORE
    //    LI.releaseMemory() while old Loop* objects are still live, rebuild
    //    DT & LI, form LCSSA, re-fetch fresh AA, hoist invariant loads into
    //    OuterHeader, and narrow any invariant header trap exit in the new
    //    inner loop!
    auto RebuildLoopState = [&]() {
      PreservedAnalyses PA;
      PA.preserve<DominatorTreeAnalysis>();
      PA.preserve<LoopAnalysis>();
      FAM.invalidate(F, PA);
      DT.recalculate(F);
      assert(DT.verify(DominatorTree::VerificationLevel::Fast) &&
             "DominatorTree invalid after cold-call loop split");
      LI.releaseMemory();
      LI.analyze(DT);
      if (VerifyLoopInfo)
        LI.verify();
      if (Loop *TopL = LI.getLoopFor(OuterHeader)) {
        while (TopL->getParentLoop())
          TopL = TopL->getParentLoop();
        formLCSSARecursively(*TopL, DT, &LI, nullptr);
        assert(TopL->isRecursivelyLCSSAForm(DT, LI) &&
               "Loop not in LCSSA form after cold-call loop split");
      }
    };
    RebuildLoopState();
    if (Loop *InnerL = LI.getLoopFor(Header)) {
      AAResults &FreshAA = FAM.getResult<AAManager>(F);
      bool Hoisted = hoistInvariantInstsFromInnerLoop(*InnerL, OuterHeader, LI,
                                                      DT, FreshAA);
      if (narrowInvariantTrapExit(*InnerL, DT)) {
        RebuildLoopState();
      } else if (Hoisted) {
        PreservedAnalyses PA;
        PA.preserve<DominatorTreeAnalysis>();
        PA.preserve<LoopAnalysis>();
        FAM.invalidate(F, PA);
      }
    }

    ++NumColdCallLoopsSplit;
    ChangedAny = true;
    // Rebuild remaining candidate list cleanly since LI was refreshed.
    EnqueueCandidates();
  }

  return ChangedAny;
}

PreservedAnalyses LoopSinkPass::run(Function &F, FunctionAnalysisManager &FAM) {
  bool Changed = false;
  bool CFGChanged = false;

  // Sink single-predecessor alloca stores that became exposed after
  // LowerConstantIntrinsicsPass + SimplifyCFG (e.g. libc++ std::vector
  // push_back/emplace_back slow-path lambda captures). This runs before the
  // F.hasProfileData() early exit because the sink is always strictly
  // beneficial (moves stores out of the predecessor into the sole successor
  // that uses the alloca, never duplicating or speculating work) without
  // requiring PGO profiles or modifying pass-pipeline structure.
  if (hasColdAllocaStoreSinkCandidate(F)) {
    AAResults &AA = FAM.getResult<AAManager>(F);
    DominatorTree &DT = FAM.getResult<DominatorTreeAnalysis>(F);
    auto *MSSARes = FAM.getCachedResult<MemorySSAAnalysis>(F);
    MemorySSA *MSSA = MSSARes ? &MSSARes->getMSSA() : nullptr;
    Changed |= sinkColdAllocaStores(F, AA, MSSA, DT);
    if (Changed && MSSA && VerifyMemorySSA)
      MSSA->verifyMemorySSA();
  }

  if (hasColdCallLoopSplitCandidate(F)) {
    DominatorTree &DT = FAM.getResult<DominatorTreeAnalysis>(F);
    LoopInfo &LI = FAM.getResult<LoopAnalysis>(F);
    if (splitColdCallLoopsAndHoist(F, LI, DT, FAM)) {
      Changed = true;
      CFGChanged = true;
    }
  }

  // Enable LoopSink only when runtime profile is available.
  // With static profile, the sinking decision may be sub-optimal.
  if (!F.hasProfileData()) {
    if (!Changed)
      return PreservedAnalyses::all();
    if (CFGChanged)
      return PreservedAnalyses::none();
    PreservedAnalyses PA;
    PA.preserveSet<CFGAnalyses>();
    PA.preserve<MemorySSAAnalysis>();
    return PA;
  }

  // If cold-call loop splitting mutated the CFG in a PGO function, invalidate
  // stale function analyses (BFI/MSSA/etc.) before running regular LoopSink.
  if (CFGChanged)
    FAM.invalidate(F, PreservedAnalyses::none());

  LoopInfo &LI = FAM.getResult<LoopAnalysis>(F);
  // Nothing to do if there are no loops.
  if (LI.empty()) {
    if (!Changed)
      return PreservedAnalyses::all();
    if (CFGChanged)
      return PreservedAnalyses::none();
    PreservedAnalyses PA;
    PA.preserveSet<CFGAnalyses>();
    PA.preserve<MemorySSAAnalysis>();
    return PA;
  }

  AAResults &AA = FAM.getResult<AAManager>(F);
  DominatorTree &DT = FAM.getResult<DominatorTreeAnalysis>(F);
  BlockFrequencyInfo &BFI = FAM.getResult<BlockFrequencyAnalysis>(F);
  MemorySSA &MSSA = FAM.getResult<MemorySSAAnalysis>(F).getMSSA();

  // We want to do a postorder walk over the loops. Since loops are a tree this
  // is equivalent to a reversed preorder walk and preorder is easy to compute
  // without recursion. Since we reverse the preorder, we will visit siblings
  // in reverse program order. This isn't expected to matter at all but is more
  // consistent with sinking algorithms which generally work bottom-up.
  SmallVector<Loop *, 4> PreorderLoops = LI.getLoopsInPreorder();

  do {
    Loop &L = *PreorderLoops.pop_back_val();

    BasicBlock *Preheader = L.getLoopPreheader();
    if (!Preheader)
      continue;

    MemorySSAUpdater MSSAU(&MSSA);
    EarliestEscapeAnalysis EEA(DT, &LI);
    SinkAndHoistDependencies Deps{AA, DT, MSSAU, EEA, /*ORE=*/nullptr};
    // Note that we don't pass SCEV here because it is only used to invalidate
    // loops in SCEV and we don't preserve (or request) SCEV at all making that
    // unnecessary.
    Changed |= sinkLoopInvariantInstructions(L, Deps, LI, BFI,
                                             /*ScalarEvolution*/ nullptr);
  } while (!PreorderLoops.empty());

  if (!Changed)
    return PreservedAnalyses::all();

  if (VerifyMemorySSA)
    MSSA.verifyMemorySSA();

  if (CFGChanged)
    return PreservedAnalyses::none();

  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  PA.preserve<MemorySSAAnalysis>();
  return PA;
}
