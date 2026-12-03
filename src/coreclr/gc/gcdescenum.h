// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Enumeration of the object reference slots of an object, from its GCDesc.
// Equivalent to go_through_object in gc.cpp, as a reusable template that works
// with both the VM's MethodTable and the GC environment's MethodTable.
// Used by the load reference barrier support (docs/design/features/shenandoah-gc.md).

#ifndef _GCDESCENUM_H_
#define _GCDESCENUM_H_

#include "gcdesc.h"

//------------------------------------------------------------------------
// GCDescEnumerateRefSlots: Calls fn(Object** slot) for every object reference
// slot of the object 'o' (pointer to the MethodTable slot), whose total size
// (as computed by the GC, including the object header) is 'size'.
//
// Arguments:
//    pMT  - the object's MethodTable; must have ContainsGCPointers()
//    o    - the object
//    size - the object's size
//    fn   - callable taking (uint8_t** slot)
//
// Notes:
//    Collectible types also implicitly reference their LoaderAllocator object;
//    that reference is not a slot and is not reported here.
//
template <typename TMethodTable, typename TFn>
inline void GCDescEnumerateRefSlots(TMethodTable* pMT, uint8_t* o, size_t size, TFn fn)
{
    CGCDesc*       map = CGCDesc::GetCGCDescFromMT((MethodTable*)pMT);
    CGCDescSeries* cur = map->GetHighestSeries();
    ptrdiff_t      cnt = (ptrdiff_t)map->GetNumSeries();

    if (cnt >= 0)
    {
        CGCDescSeries* last = map->GetLowestSeries();
        do
        {
            uint8_t** slot = (uint8_t**)(o + cur->GetSeriesOffset());
            uint8_t** stop = (uint8_t**)((uint8_t*)slot + cur->GetSeriesSize() + size);
            for (; slot < stop; slot++)
            {
                fn(slot);
            }
            cur--;
        } while (cur >= last);
    }
    else
    {
        // Repeating pattern: array of value types containing references.
        // The object ends 'sizeof(ObjHeader)' (one pointer) before o + size.
        uint8_t** slot = (uint8_t**)(o + cur->startoffset);
        uint8_t*  end  = o + size - sizeof(void*);
        while ((uint8_t*)slot < end)
        {
            for (ptrdiff_t i = 0; i > cnt; i--)
            {
                HALF_SIZE_T skip  = (cur->val_serie + i)->skip;
                HALF_SIZE_T nptrs = (cur->val_serie + i)->nptrs;
                uint8_t**   stop  = slot + nptrs;
                for (; slot < stop; slot++)
                {
                    fn(slot);
                }
                slot = (uint8_t**)((uint8_t*)stop + skip);
            }
        }
    }
}

#endif // _GCDESCENUM_H_
