// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Shenandoah-style region based GC for CoreCLR (libclrgcshen).
// Design and stages: docs/design/features/shenandoah-gc.md.
//
// Concurrent cycle (the default; needs the barriers of the forked runtime, GCShenConcurrent=0
// disables it):
//   init mark (STW):          markTams = top, scan the roots, enable the software write watch.
//   concurrent mark:          trace from the roots; rescan the pages the mutator dirtied.
//   new objects (STW, short): retire the allocation contexts (the regions are parseable up
//                             to newObjectsTop), when much was allocated during marking.
//   concurrent new objects:   mark and trace the objects allocated so far during marking.
//   final mark (STW):         trace the objects allocated since, the dirty pages and
//                             the roots again; weak references and finalization; select the
//                             collection set (cset), evacuate the objects the roots refer to and
//                             update the roots; the load reference barrier now evacuates too.
//   concurrent evacuation:    copy every live cset object (forwarding pointer in its
//                             MethodTable slot, installed with a CAS: the mutator may race).
//   concurrent coalescing:    fill the dead space of the other regions with free objects.
//   init update refs (STW):   end evacuation; record the top of every region.
//   concurrent update refs:   update every heap reference to the cset (CAS: the mutator may
//                             store to the same field).
//   final update refs (STW):  update the roots, free the cset.
//   concurrent reset:         clear the marking bitmap for the next cycle.
// With GCShenConcurrent=0 (or without the barriers) the same phases run in a single pause.
//
// Full GC (stop-the-world mark-compact, see FullCollect): when the evacuation runs out of
// memory (the cycle ends with it), when allocations still fail after a regular cycle, and
// for GC.Collect(compacting: true).

#ifndef __SHENHEAP_H__
#define __SHENHEAP_H__

namespace Shen
{

// Object layout facts shared with the VM (64-bit only).
const size_t ObjHeaderSize   = sizeof(ObjHeader);      // the header precedes the object
const size_t MinObjectSize   = 3 * sizeof(uint8_t*);   // header + MethodTable + one slot
const size_t ObjectAlignment = sizeof(uint8_t*);
const uintptr_t ForwardedBit = 0x2;                     // in the MethodTable slot

inline size_t AlignObject(size_t size)
{
    return (size + ObjectAlignment - 1) & ~(ObjectAlignment - 1);
}

enum class RegionKind : uint8_t
{
    Free,           // not in use (its memory may still be committed)
    Regular,        // small objects, may be evacuated
    Pinned,         // POH objects, never evacuated
    HumongousStart, // first region of a humongous object, never evacuated
    HumongousCont,  // continuation of a humongous object
};

// A spin lock. Enter() is for locks whose holders never wait for a suspension and are
// held briefly: waiters spin in whatever GC mode they are in. EnterAllowingSuspension()
// is for the GC lock, whose holder suspends the EE: a waiting thread in cooperative mode
// periodically switches to preemptive mode so that the suspension can proceed.
class SpinLock
{
    volatile int32_t m_held = 0;
public:
    void Enter();
    void EnterAllowingSuspension();
    bool TryEnter() { return Interlocked::CompareExchange(&m_held, 1, 0) == 0; }
    void Leave() { VolatileStore((int32_t*)&m_held, (int32_t)0); }
    bool IsHeld() const { return m_held != 0; }
};

class SpinLockHolder
{
    SpinLock* m_lock;
public:
    explicit SpinLockHolder(SpinLock* lock, bool allowSuspension = false) : m_lock(lock)
    {
        if (allowSuspension)
            m_lock->EnterAllowingSuspension();
        else
            m_lock->Enter();
    }
    ~SpinLockHolder() { m_lock->Leave(); }
};

struct Region
{
    uint8_t*   start;            // region base; the first object starts at start + ObjHeaderSize
    uint8_t*   top;              // end of the parseable objects (bumped with a CAS in the
                                 // evacuation regions)
    uint8_t*   tams;             // top at the end of the last finished marking: the complete
                                 // bitmap has the marks of [start, tams)
    uint8_t*   markTams;         // top when the marking in progress started: the objects at
                                 // or above it were allocated during marking (implicitly live)
    uint8_t*   newObjectsTop;    // top at the pause after concurrent marking: the objects of
                                 // [markTams, newObjectsTop) are marked and traced concurrently,
                                 // and the dirty pages of [start, newObjectsTop) rescanned
    uint8_t*   newObjectsScanned; // [markTams, newObjectsScanned) was marked and traced (the
                                 // region is done); final mark marks the objects above it
    uint8_t*   updateWatermark;  // top at init update refs: [start, updateWatermark) is updated
    size_t     liveBytes;        // bytes of marked objects (marking in progress or last one)
    uint32_t   humongousCount;   // HumongousStart: number of regions of the object
    RegionKind kind;             // written last when a region is (re)initialized; read with
                                 // VolatileLoad by concurrent readers
    bool       committed;
    bool       everUsed;         // false: memory is fresh from the OS (all zero)
    bool       inCset;
    bool       pinnedThisCycle;  // contains an object pinned by a root at the last final mark
    bool       isAllocRegion;    // currently a mutator/pinned/evacuation allocation region
    bool       isEvacRegion;     // receives evacuated objects in the current cycle
    bool       needsCoalesce;    // the dead space of [start, tams) still has to be filled
    bool       needsUpdate;      // the references of [start, updateWatermark) still have to
                                 // be updated
    bool       bitmapsDirty;     // free region whose bitmaps may still have marks
    int64_t    freedTicks;       // free region: when it was freed (QueryPerformanceCounter)
    bool       compactible;      // full GC: the live objects slide (Regular, not pinned)
    uint8_t*   compactTop;       // full GC: the top of the region after the compaction
    bool       selfCompact;      // full GC: compactible with pinned objects: the objects slide
                                 // within the region, around the pinned ones
    uint32_t   pinBegin;         // full GC: its pinned objects, m_pinnedObjects[pinBegin, pinEnd)
    uint32_t   pinEnd;

    // Starts (offsets from start) of the allocation chunks handed out since tams (or
    // earlier), in increasing order. Objects in a chunk are contiguous from its start. Used to
    // find the object containing an address while other threads allocate.
    uint32_t*  chunkStarts;
    volatile uint32_t chunkCount;

    // Lazily built (per pause) object start cache for interior pointer lookups:
    // bricks[i] = start of the object containing start + i * BrickSize.
    uint8_t**  bricks;
    uint64_t   bricksEpoch;
};

// Finalization queues.
class FinalizeQueue
{
public:
    bool Initialize();
    bool Register(Object* obj);                     // registered (not yet finalizable)
    Object* GetNextFinalizable();
    size_t FinalizableCount();

    // Pause only.
    template <typename TFn> void ForEachRegistered(TFn fn);
    template <typename TFn> void ForEachFinalizable(TFn fn);
    // Moves the registered entries for which isDead returns true to the f-reachable
    // queues (or drops them if the finalizer must not run). Returns true if any moved.
    template <typename TIsDead> bool ScanForFinalization(TIsDead isDead);
    void WalkFinalizable(fq_walk_fn fn);

private:
    struct Array
    {
        Object** items = nullptr;
        size_t count = 0;
        size_t capacity = 0;
        bool Push(Object* obj);
    };

    SpinLock m_lock;
    Array m_registered;
    Array m_finalizable;          // non-critical, ready to run
    Array m_criticalFinalizable;  // critical, run after the non-critical ones
};

} // namespace Shen

#endif // __SHENHEAP_H__
