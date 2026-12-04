// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Shenandoah-style region based GC for CoreCLR (libclrgcshen).
// Design and stages: docs/design/features/shenandoah-gc.md.
//
// Stage 3 cycle:
//   pause 1 (STW): mark from roots, weak references and finalization, fill dead space,
//                  select the collection set (cset), evacuate every live cset object
//                  (forwarding pointer in its MethodTable slot), update the roots;
//                  the mutator then resumes with GC_STATE_HAS_FORWARDED set.
//   window:        the heap may contain references to forwarded (from-space) objects;
//                  every reference the mutator loads goes through the load reference
//                  barrier, which returns the to-space copy.
//   pause 2 (STW): update every reference in the heap and in the roots, free the cset,
//                  clear GC_STATE_HAS_FORWARDED.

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
    uint8_t*   top;              // end of the parseable objects
    uint8_t*   tams;             // top at (last) mark start: [start, tams) has mark bits
    size_t     liveBytes;        // bytes of marked objects (last marking)
    uint32_t   humongousCount;   // HumongousStart: number of regions of the object
    RegionKind kind;
    bool       committed;
    bool       everUsed;         // false: memory is fresh from the OS (all zero)
    bool       inCset;
    bool       pinnedThisCycle;  // contains an object pinned by a root in the last marking
    bool       isAllocRegion;    // currently a mutator/pinned/evacuation allocation region

    // Starts (offsets from start) of the allocation chunks handed out since tams,
    // in increasing order. Objects in a chunk are contiguous from its start. Used to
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
