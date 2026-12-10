// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

//------------------------------------------------------------------------
// Load reference barriers (LRB)
//
// When the GC relocates objects concurrently with managed code (Shenandoah-style
// concurrent evacuation), the heap may contain references to stale ("from-space")
// copies of objects. Managed code must never use such a reference: every object
// reference loaded from memory that may be the GC heap is passed through
// CORINFO_HELP_LOAD_REF_BARRIER, which returns the canonical copy of the object.
//
// The VM requests this with JIT_FLAG_GC_LOAD_BARRIERS. See
// docs/design/features/shenandoah-gc.md (section 2.2) for the full list of the
// places where references enter managed code; this file handles:
//
//   L1  GT_IND<ref> from an address that is not known to be a local, and
//   L2  struct loads (GT_BLK) containing object references, from an address
//       that is not known to be a local.
//
// L3 (the delegate instance loaded in Lowering::LowerDelegateInvoke) is handled
// in lowering, L4 (Interlocked on object references) by not expanding the
// intrinsic in the importer, so that the VM's CAS barrier is used.
//
// The phase runs late (after all HIR optimizations, before GC polls and
// rationalization), so no later HIR phase can create new heap reference loads.
// Each barrier is inserted as separate statements:
//
//     tmp = IND<ref>(addr)
//     tmp = CALL help.LOAD_REF_BARRIER(tmp)
//     ... original statement, with the IND replaced by tmp ...
//
// after splitting the original statement at the load (gtSplitTree), which keeps
// the evaluation order of everything else unchanged. Keeping the barrier call
// out of the original tree guarantees that it never ends up among the already
// morphed arguments of another call (where it would clobber argument registers),
// and avoids re-morphing already optimized trees.
//
// Struct loads are treated the same way, with the barrier applied to every object
// reference slot of the struct temp:
//
//     stmp = BLK(addr)
//     rtmp = LCL_FLD<ref>(stmp, offs)       } for each TYP_REF slot
//     rtmp = CALL help.LOAD_REF_BARRIER(rtmp) }
//     STORE_LCL_FLD<ref>(stmp, offs, rtmp)   }
//     ... original statement, with the BLK replaced by stmp ...
//
// This is correct but not fast; see the plan (stage 7) for the optimizations
// (inline fast path, special calling convention, redundant barrier elimination).
//------------------------------------------------------------------------

#include "jitpch.h"
#ifdef _MSC_VER
#pragma hdrstop
#endif

//------------------------------------------------------------------------
// lrbIsLocalAddress: Is the address known to point to a local of this method?
//
// Arguments:
//    addr - the address
//
// Return Value:
//    true if the address is the address of a local (memory that is never the GC heap).
//
static bool lrbIsLocalAddress(GenTree* addr)
{
    return addr->OperIs(GT_LCL_ADDR);
}

//------------------------------------------------------------------------
// lrbNeedsBarrier: Does the node load object references from memory that may be the GC heap?
//
// Arguments:
//    comp - compiler instance
//    node - the node
//
// Return Value:
//    true if the value produced by the node needs the load reference barrier.
//
static bool lrbNeedsBarrier(Compiler* comp, GenTree* node)
{
    if (node->OperIs(GT_IND))
    {
        if (!node->TypeIs(TYP_REF) || lrbIsLocalAddress(node->AsIndir()->Addr()))
        {
            return false;
        }

        // A reference that is only compared with null needs no barrier: a stale copy of an
        // object is null exactly when the canonical one is, and the value is used for nothing
        // else (reporting it to the GC is harmless).
        GenTree* const user = node->gtGetParent(nullptr);
        if ((user != nullptr) && user->OperIs(GT_EQ, GT_NE))
        {
            GenTree* const other = (user->gtGetOp1() == node) ? user->gtGetOp2() : user->gtGetOp1();
            if (other->IsIntegralConst(0))
            {
                JITDUMP("No load reference barrier for [%06u]: only compared with null\n", Compiler::dspTreeID(node));
                return false;
            }
        }

        return true;
    }

    if (node->OperIs(GT_BLK))
    {
        ClassLayout* layout = node->AsBlk()->GetLayout();
        if (!layout->HasGCPtr() || lrbIsLocalAddress(node->AsBlk()->Addr()))
        {
            return false;
        }

        for (unsigned slot = 0; slot < layout->GetSlotCount(); slot++)
        {
            if (layout->IsGCRef(slot))
            {
                return true;
            }
        }

        // Only byrefs: those never point to stale objects (they cannot live in the heap).
        return false;
    }

    if (node->OperIs(GT_CMPXCHG, GT_XCHG) && node->TypeIs(TYP_REF))
    {
        // The importer does not expand Interlocked on object references when load
        // reference barriers are required: the VM implements them with the CAS
        // barrier. A plain atomic on an object reference cannot be made correct here.
        IMPL_LIMITATION("Atomic operation on an object reference with load reference barriers");
    }

    return false;
}

//------------------------------------------------------------------------
// gtNewLoadRefBarrierCall: Create a call to the load reference barrier helper.
//
// Arguments:
//    obj - the object reference (TYP_REF)
//
// Return Value:
//    The (unmorphed) call. Its argument is passed in the register of the result
//    where the helper has a custom calling convention (see REG_LOAD_REF_BARRIER_OBJ).
//
GenTreeCall* Compiler::gtNewLoadRefBarrierCall(GenTree* obj)
{
    assert(obj->TypeIs(TYP_REF));
    GenTreeCall* call = gtNewHelperCallNode(CORINFO_HELP_LOAD_REF_BARRIER, TYP_REF);
    call->gtArgs.PushFront(this, NewCallArg::Primitive(obj).WellKnown(WellKnownArg::LoadRefBarrierObject));
    return call;
}

//------------------------------------------------------------------------
// fgInsertLoadReferenceBarrierBefore: Insert "lclNum = LOAD_REF_BARRIER(lclNum)" before a statement.
//
// Arguments:
//    block     - the block
//    stmt      - the statement to insert before
//    lclNum    - TYP_REF local holding the reference
//
void Compiler::fgInsertLoadReferenceBarrierBefore(BasicBlock* block, Statement* stmt, unsigned lclNum)
{
    GenTreeCall* call = gtNewLoadRefBarrierCall(gtNewLclvNode(lclNum, TYP_REF));
    fgMorphArgs(call);

    Statement* barrierStmt = fgNewStmtFromTree(gtNewTempStore(lclNum, call), stmt->GetDebugInfo());
    fgInsertStmtBefore(block, stmt, barrierStmt);
}

//------------------------------------------------------------------------
// fgInsertLoadReferenceBarriers: Insert load reference barriers for all loads of
// object references from memory that may be the GC heap.
//
// Returns:
//    Suitable phase status.
//
PhaseStatus Compiler::fgInsertLoadReferenceBarriers()
{
    if (!compUseLoadRefBarriers())
    {
        return PhaseStatus::MODIFIED_NOTHING;
    }

    if (compIsAsync())
    {
        // The async transformation runs after rationalization and introduces
        // loads from continuation objects that this phase does not see.
        IMPL_LIMITATION("Runtime async methods are not supported with load reference barriers");
    }

    bool     modified    = false;
    unsigned fixupRefTmp = BAD_VAR_NUM;

    for (BasicBlock* const block : Blocks())
    {
        for (Statement* const stmt : block->Statements())
        {
            // Repeatedly take the first node (in execution order) that needs a barrier.
            // Everything evaluated before it in the statement is split off first, and
            // its own operands therefore never need a barrier themselves (they would
            // have been found first).
            while (true)
            {
                GenTree* load = nullptr;
                for (GenTree* const node : stmt->TreeList())
                {
                    if (lrbNeedsBarrier(this, node))
                    {
                        load = node;
                        break;
                    }
                }

                if (load == nullptr)
                {
                    break;
                }

                JITDUMP("Inserting load reference barrier for [%06u] in " FMT_STMT " of " FMT_BB "\n", dspTreeID(load),
                        stmt->GetID(), block->bbNum);

                Statement* firstNewStmt = nullptr;
                GenTree**  loadUse      = nullptr;
                gtSplitTree(block, stmt, load, &firstNewStmt, &loadUse);
                assert((loadUse != nullptr) && (*loadUse == load));

                // Block ops inserted by the split need to be morphed since we are after morph.
                for (Statement* newStmt = firstNewStmt; (newStmt != nullptr) && (newStmt != stmt);
                     newStmt            = newStmt->GetNextStmt())
                {
                    fgMorphStmtBlockOps(block, newStmt);
                }

                if (load->OperIs(GT_IND))
                {
                    unsigned const tmpNum = lvaGrabTemp(true DEBUGARG("load reference barrier"));
                    lvaTable[tmpNum].lvType = TYP_REF;

                    Statement* const loadStmt =
                        fgNewStmtFromTree(gtNewTempStore(tmpNum, load), stmt->GetDebugInfo());
                    fgInsertStmtBefore(block, stmt, loadStmt);
                    // The split may have replaced operands of the load (e.g. a call computing
                    // the address) with locals: recompute the side effect flags.
                    gtUpdateStmtSideEffects(loadStmt);
                    fgInsertLoadReferenceBarrierBefore(block, stmt, tmpNum);

                    *loadUse = gtNewLclvNode(tmpNum, TYP_REF);
                }
                else
                {
                    assert(load->OperIs(GT_BLK));
                    ClassLayout* const layout = load->AsBlk()->GetLayout();

                    unsigned const structTmpNum = lvaGrabTemp(true DEBUGARG("load reference barrier struct"));
                    lvaSetStruct(structTmpNum, layout, /* unsafeValueClsCheck */ false);
                    lvaSetVarDoNotEnregister(structTmpNum DEBUGARG(DoNotEnregisterReason::LocalField));

                    Statement* const copyStmt =
                        fgNewStmtFromTree(gtNewStoreLclVarNode(structTmpNum, load), stmt->GetDebugInfo());
                    fgInsertStmtBefore(block, stmt, copyStmt);
                    gtUpdateStmtSideEffects(copyStmt);
                    fgMorphStmtBlockOps(block, copyStmt);

                    if (fixupRefTmp == BAD_VAR_NUM)
                    {
                        // Live only within the three statements below; shared by all fixups.
                        fixupRefTmp                  = lvaGrabTemp(false DEBUGARG("load reference barrier fixup"));
                        lvaTable[fixupRefTmp].lvType = TYP_REF;
                    }

                    for (unsigned slot = 0; slot < layout->GetSlotCount(); slot++)
                    {
                        if (!layout->IsGCRef(slot))
                        {
                            continue;
                        }

                        unsigned const offset = slot * TARGET_POINTER_SIZE;

                        GenTree* const slotLoad = gtNewLclFldNode(structTmpNum, TYP_REF, offset);
                        fgInsertStmtBefore(block, stmt,
                                           fgNewStmtFromTree(gtNewTempStore(fixupRefTmp, slotLoad),
                                                             stmt->GetDebugInfo()));

                        fgInsertLoadReferenceBarrierBefore(block, stmt, fixupRefTmp);

                        GenTree* const slotStore =
                            gtNewStoreLclFldNode(structTmpNum, TYP_REF, offset, gtNewLclvNode(fixupRefTmp, TYP_REF));
                        fgInsertStmtBefore(block, stmt, fgNewStmtFromTree(slotStore, stmt->GetDebugInfo()));
                    }

                    *loadUse = gtNewLclvNode(structTmpNum, TYP_STRUCT);
                }

                // The original statement changed: morph block ops that may now have a
                // local source, recompute its flags and resequence it.
                fgMorphStmtBlockOps(block, stmt);
                gtUpdateStmtSideEffects(stmt);
                gtSetStmtInfo(stmt);
                fgSetStmtSeq(stmt);

                modified = true;
            }
        }
    }

    return modified ? PhaseStatus::MODIFIED_EVERYTHING : PhaseStatus::MODIFIED_NOTHING;
}

#if defined(TARGET_AMD64) && defined(UNIX_AMD64_ABI)
//------------------------------------------------------------------------
// compLoadRefBarrierUsesStateCell: Does the inline check of the load reference barrier
// reach the GC state word through an indirection cell?
//
// Ahead-of-time code does not know the address of the state word: the runtime stores it in
// an import cell (READYTORUN_HELPER_IndirectGCLoadBarrierState), CORINFO_EE_INFO::
// gcLoadBarrierStateIndirection. The check then loads the address into
// REG_LOAD_REF_BARRIER_STATE, so every barrier call of the method kills that register too
// (see compHelperCallKillSet, emitGetGCRegsKilledByNoGCCall and genLoadRefBarrierFastPath).
//
// Return Value:
//    True if so; the answer is the same for the whole method.
//
bool Compiler::compLoadRefBarrierUsesStateCell()
{
    if (!compUseLoadRefBarriers() || (JitConfig.JitLoadRefBarrierFastPath() == 0))
    {
        return false;
    }

    const CORINFO_EE_INFO* const eeInfo = eeGetEEInfo();
    return (eeInfo->gcLoadBarrierState == nullptr) && (eeInfo->gcLoadBarrierStateIndirection != nullptr) &&
           (eeInfo->gcLoadBarrierStateMask != 0);
}
#endif // TARGET_AMD64 && UNIX_AMD64_ABI
