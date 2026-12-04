// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Shenandoah-style region based GC for CoreCLR (libclrgcshen). See shenheap.h and
// docs/design/features/shenandoah-gc.md.
//
// Conventions used throughout this file:
//  - An object pointer 'o' points at the MethodTable slot; the object header is at o - 8.
//  - An object of size s occupies the bytes [o - 8, o - 8 + s). Consecutive objects:
//    the next object pointer is o + s.
//  - For interior pointer lookups an object "owns" [o, o + s), like the stock GC does, so
//    a pointer just past the end of an array's data still belongs to the array.
//  - Region::top is the address of the header of the next object to allocate, so the
//    objects of a region are the object pointers in [start + 8, top + 8).

#include "common.h"
#include "gcenv.h"
#include "gc.h"
#include "gcenv.inl"
#include "gcscan.h"
#include "gcdesc.h"
#include "gcdescenum.h"
#include "gcconfig.h"
#include "objecthandle.h"
#include "handletable.h"
#include "gceventstatus.h"
#include "shenheap.h"

#ifndef HOST_64BIT
#error The Shenandoah GC supports 64-bit targets only
#endif

#ifndef DLLEXPORT
#define DLLEXPORT __attribute__ ((visibility ("default")))
#endif

#define GC_EXPORT extern "C" DLLEXPORT

extern void PopulateHandleTableDacVars(GcDacVars* dacVars);

namespace Shen
{

//------------------------------------------------------------------------------------------
// Configuration (DOTNET_GCShen* environment variables, hexadecimal like all GC settings)
//------------------------------------------------------------------------------------------

static int64_t GetConfig(const char* key, int64_t defaultValue)
{
    int64_t value;
    if (GCToEEInterface::GetIntConfigValue(key, nullptr, &value))
    {
        return value;
    }
    return defaultValue;
}

struct Config
{
    // Leave the mutator running between the two pauses (exercises the load reference
    // barrier). 0: complete every cycle in a single pause (no barriers are requested).
    bool     concurrentWindow;
    // Close the window after this many milliseconds (control thread)...
    uint32_t windowMs;
    // ...or after this fraction (1/n) of the allocation budget was allocated.
    uint32_t windowBudgetDivisor;
    // Regions with at least this percentage of garbage are evacuated.
    uint32_t garbagePercent;
    // Evacuate every region that has any garbage (stress).
    bool     aggressive;
    // Verify the heap after each pause, and fail fast if a root refers to a forwarded
    // object at pause 2 (a missed load reference barrier).
    bool     verify;
    // GCShenVerify=2: also report the stack roots that still refer to from-space at pause 2.
    bool     reportStaleRoots;
    // Print statistics at exit (stderr).
    bool     stats;
    // Minimum allocation budget between cycles, in bytes.
    size_t   minBudget;
};

static Config g_config;

// Set when the EE asked for the barrier requirements (GC_GetBarrierRequirements). A runtime
// that does not know about the export never installs the barriers, so the concurrent
// window must stay closed there, whatever the configuration says.
static bool g_barrierRequirementsQueried;

// Statistics (GCShenStats=1). The barrier counters are only updated when enabled.
struct Stats
{
    volatile int64_t cycles;            // pause 1
    volatile int64_t windowsClosed;     // pause 2 (update references), with or without a window
    volatile int64_t csetRegions;
    volatile int64_t evacuatedBytes;
    volatile int64_t freedRegions;      // dead at marking + cset
    volatile int64_t lrbSlowCalls;
    volatile int64_t lrbForwarded;      // slow path calls that returned a forwardee
    volatile int64_t bulkCopies;
    volatile int64_t bulkCopyFixups;    // references fixed by the bulk copy barrier
    volatile int64_t staleRootsAtPause2;
    volatile int64_t totalPauseUs;
    volatile int64_t maxPauseUs;
};

static Stats g_stats;

// The MethodDesc of the frame of the last stale root found at pause 2 (for debuggers).
void* volatile g_lastStaleRootMethod;

static void PrintStats()
{
    fprintf(stderr,
        "[shenandoah] cycles: %lld, update-refs phases: %lld, cset regions: %lld, evacuated: %lld KB, freed regions: %lld\n"
        "[shenandoah] lrb slow calls: %lld (forwarded: %lld), bulk copies: %lld (fixed refs: %lld), stale roots at pause 2: %lld\n"
        "[shenandoah] total pause: %lld us, max pause: %lld us\n",
        (long long)g_stats.cycles, (long long)g_stats.windowsClosed, (long long)g_stats.csetRegions,
        (long long)(g_stats.evacuatedBytes / 1024), (long long)g_stats.freedRegions,
        (long long)g_stats.lrbSlowCalls, (long long)g_stats.lrbForwarded,
        (long long)g_stats.bulkCopies, (long long)g_stats.bulkCopyFixups, (long long)g_stats.staleRootsAtPause2,
        (long long)g_stats.totalPauseUs, (long long)g_stats.maxPauseUs);
}

// Called from GC_Initialize: the EE asks for the barrier requirements before it calls
// IGCHeap::Initialize.
static void LoadConfig()
{
    // Off by default until the VM no longer reads heap references without the barrier
    // (docs/design/features/shenandoah-gc.md, L6).
    g_config.concurrentWindow = GetConfig("GCShenConcurrentWindow", 0) != 0;
    g_config.windowMs = (uint32_t)max((int64_t)1, GetConfig("GCShenWindowMs", 2));
    g_config.windowBudgetDivisor = (uint32_t)max((int64_t)1, GetConfig("GCShenWindowBudgetDivisor", 4));
    g_config.garbagePercent = (uint32_t)min((int64_t)100, GetConfig("GCShenGarbagePercent", 25));
    g_config.aggressive = GetConfig("GCShenAggressive", 0) != 0;
    int64_t verifyLevel = GetConfig("GCShenVerify", 0);
    g_config.verify = verifyLevel >= 1;
    g_config.reportStaleRoots = verifyLevel >= 2;
    g_config.stats = GetConfig("GCShenStats", 0) != 0;
    size_t gen0size = (size_t)GCConfig::GetGen0Size();
    g_config.minBudget = (gen0size != 0) ? max(gen0size, (size_t)(256 * 1024)) : (size_t)(32 * 1024 * 1024);
}

//------------------------------------------------------------------------------------------
// Global state also used by the barriers (kept as plain globals for speed).
//------------------------------------------------------------------------------------------

const int     RegionShift = 22;                  // 4 MB regions
const size_t  RegionSize  = (size_t)1 << RegionShift;
const size_t  BrickShift  = 12;                  // object start cache granularity: 4 KB
const size_t  BricksPerRegion = RegionSize >> BrickShift;
const size_t  MinChunkSize = 8 * 1024;           // allocation context chunk
const size_t  DirectAllocThreshold = 4 * 1024;   // larger objects get their own chunk
const size_t  HumongousThreshold = RegionSize / 2;
const uint32_t MaxChunksPerRegion = 2048;
const size_t  CardByteShift = 11;
const size_t  CardBundleByteShift = 21;

static uint8_t* g_heapStart;
static uint8_t* g_heapEnd;
static Region*  g_regions;
static size_t   g_regionCount;
static uint64_t* g_markBitmap;                   // 1 bit per 8 bytes of the reserved range
static volatile uint32_t g_gcState;              // GC_STATE_* (read by the barriers)
static MethodTable* g_freeObjectMT;

inline bool InHeap(const void* p)
{
    return ((const uint8_t*)p >= g_heapStart) && ((const uint8_t*)p < g_heapEnd);
}

inline size_t RegionIndex(const void* p)
{
    return (size_t)((const uint8_t*)p - g_heapStart) >> RegionShift;
}

inline Region* RegionOf(const void* p)
{
    return &g_regions[RegionIndex(p)];
}

inline uint8_t* RegionEnd(const Region* r)
{
    return r->start + RegionSize;
}

inline MethodTable* RawMT(uint8_t* o)
{
    return (MethodTable*)*(uintptr_t*)o;
}

inline bool IsForwarded(uint8_t* o)
{
    return (*(uintptr_t*)o & ForwardedBit) != 0;
}

inline uint8_t* Forwardee(uint8_t* o)
{
    return (uint8_t*)(*(uintptr_t*)o & ~(uintptr_t)3);
}

// Size of an object that is not forwarded.
inline size_t ObjectSize(uint8_t* o)
{
    MethodTable* mt = (MethodTable*)((uintptr_t)RawMT(o) & ~(uintptr_t)7);
    size_t size = mt->GetBaseSize();
    if (mt->HasComponentSize())
    {
        size += (size_t)((ArrayBase*)o)->GetNumComponents() * mt->RawGetComponentSize();
    }
    return AlignObject(size);
}

// Size of an object that may be forwarded (its copy has the same size).
inline size_t ObjectSizeMaybeForwarded(uint8_t* o)
{
    return ObjectSize(IsForwarded(o) ? Forwardee(o) : o);
}

inline MethodTable* ObjectMT(uint8_t* o)
{
    return (MethodTable*)((uintptr_t)RawMT(o) & ~(uintptr_t)7);
}

// Makes [header, header + size) a free object (size >= MinObjectSize).
inline void MakeFreeObject(uint8_t* header, size_t size)
{
    assert(size >= MinObjectSize);
    uint8_t* o = header + ObjHeaderSize;
    *(MethodTable**)o = g_freeObjectMT;
    // Free objects are arrays of bytes: base size MinObjectSize, component size 1.
    *(uint32_t*)(o + sizeof(MethodTable*)) = (uint32_t)(size - MinObjectSize);
}

[[noreturn]] static void FatalError(const char* message)
{
    fprintf(stderr, "%s\n", message);
    fflush(stderr);
    GCToEEInterface::LogErrorToHost(message);
    GCToOSInterface::DebugBreak();
    GCToEEInterface::HandleFatalError((unsigned int)COR_E_EXECUTIONENGINE);
    while (true) {}
}

//------------------------------------------------------------------------------------------
// From-space poisoning (GCShenVerify=1)
//
// After an object is evacuated, its old copy keeps only the forwarding pointer: the
// header and every field are overwritten with a non-canonical address pattern. Using a
// stale reference (a missed load reference barrier) to read a reference field then faults
// on the first dereference, and a write through a stale reference (which would be lost)
// is detected at pause 2, which checks that every old copy is still intact.
//------------------------------------------------------------------------------------------

const uintptr_t PoisonPattern = (uintptr_t)0xBAADF00DBAADF00DULL;

static void PoisonFromSpaceCopy(uint8_t* o, size_t size)
{
    *(uintptr_t*)(o - ObjHeaderSize) = PoisonPattern;
    for (uint8_t* p = o + sizeof(uintptr_t); p < o - ObjHeaderSize + size; p += sizeof(uintptr_t))
    {
        *(uintptr_t*)p = PoisonPattern;
    }
}

static void VerifyFromSpaceCopy(uint8_t* o)
{
    if (!IsForwarded(o))
    {
        FatalError("Shenandoah GC verify: a live object of the collection set lost its forwarding pointer");
    }
    size_t size = ObjectSize(Forwardee(o));
    bool intact = (*(uintptr_t*)(o - ObjHeaderSize) == PoisonPattern);
    for (uint8_t* p = o + sizeof(uintptr_t); intact && (p < o - ObjHeaderSize + size); p += sizeof(uintptr_t))
    {
        intact = (*(uintptr_t*)p == PoisonPattern);
    }
    if (!intact)
    {
        fprintf(stderr, "[shenandoah] from-space copy %p (to-space %p, MT %p) was modified during the window\n",
            (void*)o, (void*)Forwardee(o), (void*)ObjectMT(Forwardee(o)));
        FatalError("Shenandoah GC verify: the mutator wrote to a from-space copy (missed load reference barrier)");
    }
}

//------------------------------------------------------------------------------------------
// Mark bitmap
//------------------------------------------------------------------------------------------

inline size_t MarkBitIndex(const uint8_t* o)
{
    return (size_t)(o - g_heapStart) >> 3;
}

inline bool IsMarked(const uint8_t* o)
{
    size_t bit = MarkBitIndex(o);
    return (g_markBitmap[bit >> 6] & ((uint64_t)1 << (bit & 63))) != 0;
}

// Returns true if the bit was already set. Pauses only (single threaded).
inline bool TestAndSetMark(const uint8_t* o)
{
    size_t bit = MarkBitIndex(o);
    uint64_t mask = (uint64_t)1 << (bit & 63);
    uint64_t& word = g_markBitmap[bit >> 6];
    if (word & mask)
    {
        return true;
    }
    word |= mask;
    return false;
}

inline uint64_t* RegionBitmap(const Region* r)
{
    return &g_markBitmap[((size_t)(r->start - g_heapStart) >> 3) >> 6];
}

const size_t BitmapWordsPerRegion = (RegionSize >> 3) >> 6;

inline void ClearRegionMarks(Region* r)
{
    memset(RegionBitmap(r), 0, BitmapWordsPerRegion * sizeof(uint64_t));
}

// Calls fn(o) for every marked object of the region, in address order.
template <typename TFn>
inline void ForEachMarkedObject(Region* r, TFn fn)
{
    uint64_t* words = RegionBitmap(r);
    for (size_t w = 0; w < BitmapWordsPerRegion; w++)
    {
        uint64_t bits = words[w];
        while (bits != 0)
        {
            size_t bit = (size_t)__builtin_ctzll(bits);
            bits &= bits - 1;
            fn(r->start + (((w << 6) + bit) << 3));
        }
    }
}

// Returns the closest marked object at or before 'p' in the region of 'p', or null.
static uint8_t* FindPreviousMarked(Region* r, uint8_t* p)
{
    uint64_t* words = RegionBitmap(r);
    size_t bit = (size_t)(p - r->start) >> 3;
    size_t w = bit >> 6;
    uint64_t bits = words[w] & (~(uint64_t)0 >> (63 - (bit & 63)));
    while (true)
    {
        if (bits != 0)
        {
            size_t top = 63 - (size_t)__builtin_clzll(bits);
            return r->start + (((w << 6) + top) << 3);
        }
        if (w == 0)
        {
            return nullptr;
        }
        w--;
        bits = words[w];
    }
}

//------------------------------------------------------------------------------------------
// Spin lock
//------------------------------------------------------------------------------------------

void SpinLock::Enter()
{
    for (uint32_t i = 0; !TryEnter(); i++)
    {
        while (m_held != 0)
        {
            if ((++i & 0xff) == 0)
                GCToOSInterface::YieldThread(0);
            else
                YieldProcessor();
        }
    }
}

void SpinLock::EnterAllowingSuspension()
{
    for (uint32_t i = 0; !TryEnter(); i++)
    {
        while (m_held != 0)
        {
            if ((++i & 0x3f) == 0)
            {
                // Let a pending suspension proceed: the lock holder may be waiting for it.
                bool toggled = GCToEEInterface::EnablePreemptiveGC();
                GCToOSInterface::YieldThread(0);
                if (toggled)
                {
                    GCToEEInterface::DisablePreemptiveGC();
                }
            }
            else
            {
                YieldProcessor();
            }
        }
    }
}

//------------------------------------------------------------------------------------------
// Finalization queues
//------------------------------------------------------------------------------------------

bool FinalizeQueue::Array::Push(Object* obj)
{
    if (count == capacity)
    {
        size_t newCapacity = (capacity == 0) ? 1024 : capacity * 2;
        Object** newItems = new (nothrow) Object*[newCapacity];
        if (newItems == nullptr)
        {
            return false;
        }
        if (count != 0)
        {
            memcpy(newItems, items, count * sizeof(Object*));
        }
        delete[] items;
        items = newItems;
        capacity = newCapacity;
    }
    items[count++] = obj;
    return true;
}

bool FinalizeQueue::Initialize()
{
    return true;
}

bool FinalizeQueue::Register(Object* obj)
{
    SpinLockHolder holder(&m_lock);
    return m_registered.Push(obj);
}

Object* FinalizeQueue::GetNextFinalizable()
{
    SpinLockHolder holder(&m_lock);
    if (m_finalizable.count != 0)
    {
        return m_finalizable.items[--m_finalizable.count];
    }
    if (m_criticalFinalizable.count != 0)
    {
        return m_criticalFinalizable.items[--m_criticalFinalizable.count];
    }
    return nullptr;
}

size_t FinalizeQueue::FinalizableCount()
{
    return m_finalizable.count + m_criticalFinalizable.count;
}

template <typename TFn>
void FinalizeQueue::ForEachRegistered(TFn fn)
{
    for (size_t i = 0; i < m_registered.count; i++)
    {
        fn(&m_registered.items[i]);
    }
}

template <typename TFn>
void FinalizeQueue::ForEachFinalizable(TFn fn)
{
    for (size_t i = 0; i < m_finalizable.count; i++)
    {
        fn(&m_finalizable.items[i]);
    }
    for (size_t i = 0; i < m_criticalFinalizable.count; i++)
    {
        fn(&m_criticalFinalizable.items[i]);
    }
}

template <typename TIsDead>
bool FinalizeQueue::ScanForFinalization(TIsDead isDead)
{
    bool found = false;
    size_t kept = 0;
    for (size_t i = 0; i < m_registered.count; i++)
    {
        Object* obj = m_registered.items[i];
        if (!isDead(obj))
        {
            m_registered.items[kept++] = obj;
            continue;
        }

        MethodTable* mt = ((Object*)obj)->GetGCSafeMethodTable();
        assert(mt->HasFinalizer());

        if (GCToEEInterface::EagerFinalized(obj))
        {
            // Dropped: the EE finalized it already.
        }
        else if ((obj->GetHeader()->GetBits() & BIT_SBLK_FINALIZER_RUN) != 0)
        {
            // GC.SuppressFinalize: drop it, and reset the bit so that it is queued again
            // if it is resurrected and re-registered.
            obj->GetHeader()->ClrBit(BIT_SBLK_FINALIZER_RUN);
        }
        else
        {
            Array& target = mt->HasCriticalFinalizer() ? m_criticalFinalizable : m_finalizable;
            if (!target.Push(obj))
            {
                FatalError("Shenandoah GC: out of memory growing the finalization queue");
            }
            found = true;
        }
    }
    m_registered.count = kept;
    return found;
}

void FinalizeQueue::WalkFinalizable(fq_walk_fn fn)
{
    for (size_t i = 0; i < m_finalizable.count; i++)
    {
        fn(false, m_finalizable.items[i]);
    }
    for (size_t i = 0; i < m_criticalFinalizable.count; i++)
    {
        fn(true, m_criticalFinalizable.items[i]);
    }
}

//------------------------------------------------------------------------------------------
// Growable mark stack
//------------------------------------------------------------------------------------------

class MarkStack
{
    uint8_t** m_items = nullptr;
    size_t m_count = 0;
    size_t m_capacity = 0;
public:
    void Push(uint8_t* o)
    {
        if (m_count == m_capacity)
        {
            size_t newCapacity = (m_capacity == 0) ? 64 * 1024 : m_capacity * 2;
            uint8_t** newItems = new (nothrow) uint8_t*[newCapacity];
            if (newItems == nullptr)
            {
                FatalError("Shenandoah GC: out of memory growing the mark stack");
            }
            if (m_count != 0)
            {
                memcpy(newItems, m_items, m_count * sizeof(uint8_t*));
            }
            delete[] m_items;
            m_items = newItems;
            m_capacity = newCapacity;
        }
        m_items[m_count++] = o;
    }

    bool Pop(uint8_t** o)
    {
        if (m_count == 0)
        {
            return false;
        }
        *o = m_items[--m_count];
        return true;
    }
};

//------------------------------------------------------------------------------------------
// The heap
//------------------------------------------------------------------------------------------

enum class CollectReason
{
    Induced,      // GC.Collect
    Budget,       // the allocation budget is spent
    CloseWindow,  // finish the open window (pause 2 only)
    OutOfMemory,  // no region left: finish the cycle in the same pause
};

class Heap : public IGCHeapInternal
{
public:
    // ---- IGCHeap ----
    bool IsValidSegmentSize(size_t) override { return true; }
    bool IsValidGen0MaxSize(size_t size) override { return size >= 64 * 1024; }
    size_t GetValidSegmentSize(bool) override { return RegionSize; }
    void SetReservedVMLimit(size_t) override {}

    void WaitUntilConcurrentGCComplete() override {}
    bool IsConcurrentGCInProgress() override { return false; }
    void TemporaryEnableConcurrentGC() override {}
    void TemporaryDisableConcurrentGC() override {}
    bool IsConcurrentGCEnabled() override { return false; }
    HRESULT WaitUntilConcurrentGCCompleteAsync(int) override { return S_OK; }

    size_t GetNumberOfFinalizable() override { return m_finalizeQueue.FinalizableCount(); }
    Object* GetNextFinalizable() override { return m_finalizeQueue.GetNextFinalizable(); }

    void GetMemoryInfo(uint64_t* highMemLoadThresholdBytes, uint64_t* totalAvailableMemoryBytes,
                       uint64_t* lastRecordedMemLoadBytes, uint64_t* lastRecordedHeapSizeBytes,
                       uint64_t* lastRecordedFragmentationBytes, uint64_t* totalCommittedBytes,
                       uint64_t* promotedBytes, uint64_t* pinnedObjectCount,
                       uint64_t* finalizationPendingCount, uint64_t* index, uint32_t* generation,
                       uint32_t* pauseTimePct, bool* isCompaction, bool* isConcurrent,
                       uint64_t* genInfoRaw, uint64_t* pauseInfoRaw, int kind) override;
    uint32_t GetMemoryLoad() override;
    int GetGcLatencyMode() override { return 1; /* pause_interactive */ }
    int SetGcLatencyMode(int newLatencyMode) override { return 0; /* set_pause_mode_success */ }
    int GetLOHCompactionMode() override { return 0; }
    void SetLOHCompactionMode(int) override {}
    bool RegisterForFullGCNotification(uint32_t, uint32_t) override { return false; }
    bool CancelFullGCNotification() override { return false; }
    int WaitForFullGCApproach(int) override { return wait_full_gc_na; }
    int WaitForFullGCComplete(int) override { return wait_full_gc_na; }
    unsigned WhichGeneration(Object* obj) override { return max_generation; }
    int CollectionCount(int generation, int get_bgc_fgc_count) override;
    int StartNoGCRegion(uint64_t, bool, uint64_t, bool) override { return start_no_gc_no_memory; }
    int EndNoGCRegion() override { return end_no_gc_not_in_progress; }
    size_t GetTotalBytesInUse() override;
    uint64_t GetTotalAllocatedBytes() override { return VolatileLoad(&m_totalAllocatedBytes); }
    HRESULT GarbageCollect(int generation, bool low_memory_p, int mode) override;
    unsigned GetMaxGeneration() override { return max_generation; }
    void SetFinalizationRun(Object* obj) override { obj->GetHeader()->SetBit(BIT_SBLK_FINALIZER_RUN); }
    bool RegisterForFinalization(int gen, Object* obj) override;
    int GetLastGCPercentTimeInGC() override { return 0; }
    size_t GetLastGCGenerationSize(int) override { return m_liveAfterLastGC; }
    HRESULT Initialize() override;
    bool IsPromoted(Object* object) override;
    bool IsHeapPointer(void* object, bool small_heap_only) override;
    unsigned GetCondemnedGeneration() override { return max_generation; }
    bool IsGCInProgressHelper(bool bConsiderGCStart) override
    {
        return m_gcInProgress || (bConsiderGCStart && VolatileLoad(&m_gcStarted));
    }
    unsigned GetGcCount() override { return (unsigned)VolatileLoad(&m_gcCount); }
    bool IsThreadUsingAllocationContextHeap(gc_alloc_context*, int) override { return true; }
    bool IsEphemeral(Object*) override { return false; }
    uint32_t WaitUntilGCComplete(bool bConsiderGCStart) override;
    void FixAllocContext(gc_alloc_context* acontext, void* arg, void* heap) override;
    size_t GetCurrentObjSize() override { return GetTotalBytesInUse(); }
    void SetGCInProgress(bool fInProgress) override { m_gcInProgress = fInProgress; }
    bool RuntimeStructuresValid() override { return GCScan::GetGcRuntimeStructuresValid(); }
    void SetSuspensionPending(bool fSuspensionPending) override
    {
        if (fSuspensionPending)
            Interlocked::Increment(&g_fSuspensionPending);
        else
            Interlocked::Decrement(&g_fSuspensionPending);
    }
    void SetYieldProcessorScalingFactor(float) override {}
    void Shutdown() override {}
    size_t GetLastGCStartTime(int) override { return m_lastGCStartTime; }
    size_t GetLastGCDuration(int) override { return m_lastGCDuration; }
    size_t GetNow() override { return (size_t)GCToOSInterface::GetLowPrecisionTimeStamp(); }
    Object* Alloc(gc_alloc_context* acontext, size_t size, uint32_t flags) override;
    void PublishObject(uint8_t*) override {}
    void SetWaitForGCEvent() override { m_waitForGCEvent.Set(); }
    void ResetWaitForGCEvent() override { m_waitForGCEvent.Reset(); }
    bool IsLargeObject(Object* pObj) override { return ObjectSize((uint8_t*)pObj) >= LARGE_OBJECT_SIZE; }
    void ValidateObjectMember(Object*) override {}
    Object* NextObj(Object* object) override;
    Object* GetContainingObject(void* pInteriorPtr, bool fCollectedGenOnly) override;
    void DiagWalkObject(Object* obj, walk_fn fn, void* context) override;
    void DiagWalkObject2(Object* obj, walk_fn2 fn, void* context) override;
    void DiagWalkHeap(walk_fn fn, void* context, int gen_number, bool walk_large_object_heap_p) override;
    void DiagWalkSurvivorsWithType(void*, record_surv_fn, void*, walk_surv_type, int) override {}
    void DiagWalkFinalizeQueue(void* gc_context, fq_walk_fn fn) override { m_finalizeQueue.WalkFinalizable(fn); }
    void DiagScanFinalizeQueue(fq_scan_fn fn, ScanContext* context) override;
    void DiagScanHandles(handle_scan_fn fn, int gen_number, ScanContext* context) override
    {
        GCScan::GcScanHandlesForProfilerAndETW(max_generation, context, fn);
    }
    void DiagScanDependentHandles(handle_scan_fn fn, int gen_number, ScanContext* context) override
    {
        GCScan::GcScanDependentHandlesForProfilerAndETW(max_generation, context, fn);
    }
    void DiagDescrGenerations(gen_walk_fn fn, void* context) override;
    void DiagTraceGCSegments() override {}
    void DiagGetGCSettings(EtwGCSettingsInfo* settings) override { memset(settings, 0, sizeof(*settings)); }
    bool StressHeap(gc_alloc_context*) override { return false; }
    segment_handle RegisterFrozenSegment(segment_info* pseginfo) override;
    void UnregisterFrozenSegment(segment_handle seg) override;
    bool IsInFrozenSegment(Object* object) override;
    void ControlEvents(GCEventKeyword keyword, GCEventLevel level) override
    {
        GCEventStatus::Set(GCEventProvider_Default, keyword, level);
    }
    void ControlPrivateEvents(GCEventKeyword keyword, GCEventLevel level) override
    {
        GCEventStatus::Set(GCEventProvider_Private, keyword, level);
    }
    unsigned int GetGenerationWithRange(Object* object, uint8_t** ppStart, uint8_t** ppAllocated, uint8_t** ppReserved) override;
    int64_t GetTotalPauseDuration() override { return VolatileLoad(&m_totalPauseDuration); }
    void EnumerateConfigurationValues(void* context, ConfigurationValueFunc configurationValueFunc) override
    {
        GCConfig::EnumerateConfigurationValues(context, configurationValueFunc);
    }
    void UpdateFrozenSegment(segment_handle seg, uint8_t* allocated, uint8_t* committed) override;
    int RefreshMemoryLimit() override { return 0; /* refresh_success */ }
    enable_no_gc_region_callback_status EnableNoGCRegionCallback(NoGCRegionCallbackFinalizerWorkItem*, uint64_t) override
    {
        return not_started;
    }
    FinalizerWorkItem* GetExtraWorkForFinalization() override { return nullptr; }
    uint64_t GetGenerationBudget(int) override { return m_budget; }
    size_t GetLOHThreshold() override { return LARGE_OBJECT_SIZE; }
    void DiagWalkHeapWithACHandling(walk_fn fn, void* context, int gen_number, bool walk_large_object_heap_p) override
    {
        DiagWalkHeap(fn, context, gen_number, walk_large_object_heap_p);
    }
    void NullBridgeObjectsWeakRefs(size_t, void*) override {}

    // ---- IGCHeapInternal ----
    int GetNumberOfHeaps() override { return 1; }
    int GetHomeHeapNumber() override { return 0; }
    size_t GetPromotedBytes(int) override { return m_markedBytes; }
    bool IsPromoted2(Object* object, bool) override { return IsPromoted(object); }

    // ---- barriers ----
    static Object* LoadReferenceBarrierSlow(Object* obj);
    static void LoadReferenceBarrierBulkCopy(void* dest, const void* src, size_t len);

private:
    // allocation
    Region* TakeFreeRegion(RegionKind kind);
    Region* TakeHumongousRegions(size_t size);
    bool CommitRegion(Region* r);
    void FreeRegion(Region* r);
    bool PublishChunk(Region* r, uint8_t* chunkStart);
    uint8_t* AllocateDirect(Region** allocRegion, RegionKind kind, size_t size);
    uint8_t* AllocateChunk(gc_alloc_context* acontext, size_t size);
    uint8_t* TryAllocate(gc_alloc_context* acontext, size_t size, uint32_t flags);
    void RetireAllocContext(gc_alloc_context* acontext);
    void RetireAllocRegions();
    static void RetireAllocContextCallback(gc_alloc_context* acontext, void* param);
    static void ZeroIfReused(Region* r, uint8_t* start, size_t size);

    // cycle
    void Collect(CollectReason reason);
    void Pause1();
    void Pause2();
    void Mark();
    void DrainMarkStack();
    void MarkObject(uint8_t* o);
    void ScanDependentHandles(ScanContext* sc);
    void SelectCollectionSet();
    void CoalesceDeadSpace(Region* r);
    void Evacuate();
    uint8_t* EvacuationAllocate(size_t size);
    void UpdateRoots(bool countStaleRoots);
    void UpdateHeapReferences();
    void VerifyHeap(const char* when);
    void ComputeBudget();
    static void PromoteCallback(Object** ppObject, ScanContext* sc, uint32_t flags);
    static void RelocateCallback(Object** ppObject, ScanContext* sc, uint32_t flags);
    static void CountStaleRootCallback(Object** ppObject, ScanContext* sc, uint32_t flags);
    static uint8_t* RelocateAddress(uint8_t* p, bool interior);

    // object lookups
    uint8_t* FindObjectAtPause(uint8_t* p);
    static uint8_t* FindObjectConcurrent(uint8_t* p);
    template <typename TFn> static void ForEachObject(Region* r, TFn fn);

    // control thread
    static void ControlThreadStart(void* arg);
    void ControlThreadLoop();
    void EnsureControlThread();

    // reserved range
    size_t m_reserveSize = 0;
    size_t m_committedBytes = 0;
    size_t m_commitLimit = 0;
    uint8_t* m_cardTable = nullptr;
    uint8_t* m_cardBundleTable = nullptr;

    // allocation state (m_heapLock)
    SpinLock m_heapLock;
    Region* m_mutatorRegion = nullptr;
    Region* m_pinnedRegion = nullptr;
    Region* m_evacRegion = nullptr;
    size_t m_freeHint = 0;
    size_t m_usedRegionCount = 0;
    volatile size_t m_allocatedSinceCycle = 0;
    uint64_t m_totalAllocatedBytes = 0;

    // cycle state (m_gcLock)
    SpinLock m_gcLock;
    volatile bool m_gcInProgress = false;   // set by the EE around suspensions
    volatile bool m_inPause = false;        // the EE is suspended and a pause runs
    size_t m_pauseCount = 0;
    volatile int32_t m_gcStarted = 0;
    volatile bool m_windowOpen = false;
    uint64_t m_windowOpenedAt = 0;
    size_t m_budget = 0;
    size_t m_liveAfterLastGC = 0;
    size_t m_markedBytes = 0;
    volatile size_t m_gcCount = 0;
    uint64_t m_brickEpoch = 1;
    bool m_foundFinalizers = false;
    size_t m_lastGCStartTime = 0;
    size_t m_lastGCDuration = 0;
    int64_t m_totalPauseDuration = 0;
    int64_t m_qpf = 1;
    size_t m_staleRootsAtPause2 = 0;
    MarkStack m_markStack;
    FinalizeQueue m_finalizeQueue;
    GCEvent m_waitForGCEvent;
    GCEvent m_controlEvent;
    bool m_controlThreadStarted = false;

    // frozen segments
    struct FrozenSegment
    {
        uint8_t* start;
        uint8_t* allocated;
        uint8_t* reserved;
        FrozenSegment* next;
    };
    SpinLock m_frozenLock;
    FrozenSegment* m_frozenSegments = nullptr;
};

static Heap* g_heap;

//------------------------------------------------------------------------------------------
// Initialization
//------------------------------------------------------------------------------------------

HRESULT Heap::Initialize()
{
    g_freeObjectMT = GCToEEInterface::GetFreeObjectMethodTable();
    g_gc_pFreeObjectMethodTable = g_freeObjectMT;
    g_num_processors = GCToOSInterface::GetTotalProcessorCount();
    m_qpf = GCToOSInterface::QueryPerformanceFrequency();

    if (GCConfig::GetConservativeGC())
    {
        // Conservative roots cannot be updated, and every root must be updated.
        GCToEEInterface::LogErrorToHost("Shenandoah GC: conservative stack scanning is not supported");
        return E_FAIL;
    }

    if (g_config.concurrentWindow && !g_barrierRequirementsQueried)
    {
        // The runtime did not ask for the barrier requirements: it has no load reference
        // barrier, so every cycle has to complete in one pause.
        g_config.concurrentWindow = false;
        GCToEEInterface::LogErrorToHost("Shenandoah GC: the runtime does not support load reference barriers, GCShenConcurrentWindow is ignored");
    }

    // Reserve the heap range.
    uint64_t physical = GCToOSInterface::GetPhysicalMemoryLimit();
    size_t reserve = (size_t)GCConfig::GetGCRegionRange();
    if (reserve == 0)
    {
        reserve = (size_t)min(max(physical * 2, (uint64_t)16 << 30), (uint64_t)256 << 30);
    }
    reserve = (reserve + RegionSize - 1) & ~(RegionSize - 1);

    size_t hardLimit = (size_t)GCConfig::GetGCHeapHardLimit();
    m_commitLimit = (hardLimit != 0) ? hardLimit : (size_t)physical;
    m_commitLimit = max(m_commitLimit, 4 * RegionSize);

    uint8_t* heap = (uint8_t*)GCToOSInterface::VirtualReserve(reserve, RegionSize, 0);
    if (heap == nullptr)
    {
        GCToEEInterface::LogErrorToHost("Shenandoah GC: cannot reserve the heap range");
        return E_OUTOFMEMORY;
    }
    m_reserveSize = reserve;
    g_heapStart = heap;
    g_heapEnd = heap + reserve;
    g_regionCount = reserve >> RegionShift;

    g_regions = new (nothrow) Region[g_regionCount];
    if (g_regions == nullptr)
    {
        return E_OUTOFMEMORY;
    }
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        memset(r, 0, sizeof(*r));
        r->start = heap + (i << RegionShift);
        r->top = r->start;
        r->tams = r->start;
        r->kind = RegionKind::Free;
    }

    // Mark bitmap: reserved for the whole range, committed with the regions.
    size_t bitmapSize = reserve >> 6;
    g_markBitmap = (uint64_t*)GCToOSInterface::VirtualReserve(bitmapSize, GCToOSInterface::GetPageSize(), 0);
    if (g_markBitmap == nullptr)
    {
        return E_OUTOFMEMORY;
    }

    // Card table and card bundles: the GC does not use them (it is not generational), but
    // the write barriers and the EE's bulk copy helpers write them for heap addresses.
    size_t cardTableSize = reserve >> CardByteShift;
    size_t cardBundleSize = (reserve >> CardBundleByteShift) + 1;
    m_cardTable = (uint8_t*)GCToOSInterface::VirtualReserve(cardTableSize, GCToOSInterface::GetPageSize(), 0);
    m_cardBundleTable = (uint8_t*)GCToOSInterface::VirtualReserve(cardBundleSize, GCToOSInterface::GetPageSize(), 0);
    if ((m_cardTable == nullptr) || (m_cardBundleTable == nullptr) ||
        !GCToOSInterface::VirtualCommit(m_cardTable, cardTableSize) ||
        !GCToOSInterface::VirtualCommit(m_cardBundleTable, cardBundleSize))
    {
        return E_OUTOFMEMORY;
    }

    g_gc_lowest_address = g_heapStart;
    g_gc_highest_address = g_heapEnd;
    g_gc_card_table = (uint32_t*)(m_cardTable - ((size_t)g_heapStart >> CardByteShift));
#ifdef FEATURE_MANUALLY_MANAGED_CARD_BUNDLES
    g_gc_card_bundle_table = (uint32_t*)(m_cardBundleTable - ((size_t)g_heapStart >> CardBundleByteShift));
#endif

    if (!m_waitForGCEvent.CreateManualEventNoThrow(TRUE) || !m_controlEvent.CreateAutoEventNoThrow(FALSE))
    {
        return E_FAIL;
    }

    if (!m_finalizeQueue.Initialize())
    {
        return E_OUTOFMEMORY;
    }

    ComputeBudget();

    // No generations: the ephemeral range is empty, so the write barrier never marks cards.
    WriteBarrierParameters args = {};
    args.operation = WriteBarrierOp::Initialize;
    args.is_runtime_suspended = true;
    args.requires_upper_bounds_check = false;
    args.card_table = g_gc_card_table;
#ifdef FEATURE_MANUALLY_MANAGED_CARD_BUNDLES
    args.card_bundle_table = g_gc_card_bundle_table;
#endif
    args.lowest_address = g_heapStart;
    args.highest_address = g_heapEnd;
    args.ephemeral_low = (uint8_t*)~(uintptr_t)0;
    args.ephemeral_high = (uint8_t*)~(uintptr_t)0;
    GCToEEInterface::StompWriteBarrier(&args);

    if (g_config.stats)
    {
        atexit(PrintStats);
    }

    GCScan::GcRuntimeStructuresValid(TRUE);
    return S_OK;
}

void Heap::ComputeBudget()
{
    // Allow the heap to grow by the size of the live data (but at least minBudget) before
    // the next cycle, bounded by what can still be committed.
    size_t budget = max(g_config.minBudget, m_liveAfterLastGC);
    size_t used = m_usedRegionCount * RegionSize;
    if (m_commitLimit > used)
    {
        budget = min(budget, max((m_commitLimit - used) / 2, g_config.minBudget));
    }
    m_budget = budget;
}

//------------------------------------------------------------------------------------------
// Regions
//------------------------------------------------------------------------------------------

bool Heap::CommitRegion(Region* r)
{
    if (r->committed)
    {
        return true;
    }
    if (m_committedBytes + RegionSize > m_commitLimit)
    {
        return false;
    }
    if (!GCToOSInterface::VirtualCommit(r->start, RegionSize))
    {
        return false;
    }
    if (!GCToOSInterface::VirtualCommit(RegionBitmap(r), BitmapWordsPerRegion * sizeof(uint64_t)))
    {
        GCToOSInterface::VirtualDecommit(r->start, RegionSize);
        return false;
    }
    if (r->chunkStarts == nullptr)
    {
        r->chunkStarts = new (nothrow) uint32_t[MaxChunksPerRegion];
        r->bricks = new (nothrow) uint8_t*[BricksPerRegion];
        if ((r->chunkStarts == nullptr) || (r->bricks == nullptr))
        {
            return false;
        }
    }
    r->committed = true;
    r->everUsed = false;
    m_committedBytes += RegionSize;
    return true;
}

static void InitRegionForUse(Region* r, RegionKind kind)
{
    r->kind = kind;
    r->top = r->start;
    r->tams = r->start;
    r->liveBytes = 0;
    r->humongousCount = 0;
    r->inCset = false;
    r->pinnedThisCycle = false;
    r->isAllocRegion = false;
    r->chunkCount = 0;
    r->bricksEpoch = 0;
}

// Heap lock held.
Region* Heap::TakeFreeRegion(RegionKind kind)
{
    for (size_t i = m_freeHint; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->kind != RegionKind::Free)
        {
            continue;
        }
        if (!CommitRegion(r))
        {
            return nullptr;
        }
        m_freeHint = i + 1;
        InitRegionForUse(r, kind);
        m_usedRegionCount++;
        return r;
    }
    return nullptr;
}

// Heap lock held. Returns the first region of a run large enough for the object.
Region* Heap::TakeHumongousRegions(size_t size)
{
    size_t count = (size + RegionSize - 1) >> RegionShift;
    size_t runStart = 0, runLength = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        if (g_regions[i].kind != RegionKind::Free)
        {
            runLength = 0;
            continue;
        }
        if (runLength == 0)
        {
            runStart = i;
        }
        if (++runLength == count)
        {
            // Only the regions that are not committed yet count against the limit.
            size_t toCommit = 0;
            for (size_t j = runStart; j <= i; j++)
            {
                toCommit += g_regions[j].committed ? 0 : RegionSize;
            }
            if (m_committedBytes + toCommit > m_commitLimit)
            {
                return nullptr;
            }
            for (size_t j = runStart; j <= i; j++)
            {
                if (!CommitRegion(&g_regions[j]))
                {
                    return nullptr;
                }
            }
            Region* first = &g_regions[runStart];
            InitRegionForUse(first, RegionKind::HumongousStart);
            first->humongousCount = (uint32_t)count;
            first->top = first->start + size;
            for (size_t j = runStart + 1; j <= i; j++)
            {
                InitRegionForUse(&g_regions[j], RegionKind::HumongousCont);
                g_regions[j].top = g_regions[j].start;
            }
            m_usedRegionCount += count;
            return first;
        }
    }
    return nullptr;
}

// Pause only (or heap lock held).
void Heap::FreeRegion(Region* r)
{
    assert(r->kind != RegionKind::Free);
    ClearRegionMarks(r);
    InitRegionForUse(r, RegionKind::Free);
    r->everUsed = true;
    m_usedRegionCount--;
    g_stats.freedRegions++;
    size_t index = (size_t)(r - g_regions);
    if (index < m_freeHint)
    {
        m_freeHint = index;
    }
}

// Records an allocation chunk (heap lock held). Returns false if the region cannot
// record more chunks.
bool Heap::PublishChunk(Region* r, uint8_t* chunkStart)
{
    uint32_t count = r->chunkCount;
    if (count == MaxChunksPerRegion)
    {
        return false;
    }
    r->chunkStarts[count] = (uint32_t)(chunkStart - r->start);
    VolatileStore((uint32_t*)&r->chunkCount, count + 1);
    return true;
}

void Heap::ZeroIfReused(Region* r, uint8_t* start, size_t size)
{
    if (r->everUsed)
    {
        memset(start, 0, size);
    }
}

//------------------------------------------------------------------------------------------
// Allocation
//------------------------------------------------------------------------------------------

// Fills the unused part of an allocation context with a free object and empties it.
void Heap::RetireAllocContext(gc_alloc_context* acontext)
{
    uint8_t* ptr = acontext->alloc_ptr;
    uint8_t* limit = acontext->alloc_limit;
    if ((ptr != nullptr) && (limit != nullptr))
    {
        // The chunk ends MinObjectSize - ObjHeaderSize after the limit (see AllocateChunk).
        uint8_t* chunkEnd = limit + (MinObjectSize - ObjHeaderSize);
        uint8_t* header = ptr - ObjHeaderSize;
        size_t remaining = (size_t)(chunkEnd - header);
        assert(remaining >= MinObjectSize);
        MakeFreeObject(header, remaining);
        acontext->alloc_bytes -= (int64_t)(limit - ptr);
    }
    acontext->alloc_ptr = nullptr;
    acontext->alloc_limit = nullptr;
}

void Heap::RetireAllocContextCallback(gc_alloc_context* acontext, void* param)
{
    ((Heap*)param)->RetireAllocContext(acontext);
}

void Heap::FixAllocContext(gc_alloc_context* acontext, void* arg, void* heap)
{
    RetireAllocContext(acontext);
}

// Pause only: the allocation regions keep their objects, new allocations take new regions.
void Heap::RetireAllocRegions()
{
    Region* regions[] = { m_mutatorRegion, m_pinnedRegion, m_evacRegion };
    for (Region* r : regions)
    {
        if (r != nullptr)
        {
            r->isAllocRegion = false;
        }
    }
    m_mutatorRegion = nullptr;
    m_pinnedRegion = nullptr;
    m_evacRegion = nullptr;
}

// Heap lock held. Carves 'size' bytes from the allocation region (taking a new one if
// needed). Returns the object pointer.
uint8_t* Heap::AllocateDirect(Region** allocRegion, RegionKind kind, size_t size)
{
    Region* r = *allocRegion;
    if ((r == nullptr) || ((size_t)(RegionEnd(r) - r->top) < size) || (r->chunkCount == MaxChunksPerRegion))
    {
        if (r != nullptr)
        {
            r->isAllocRegion = false;
        }
        *allocRegion = nullptr;
        r = TakeFreeRegion(kind);
        if (r == nullptr)
        {
            return nullptr;
        }
        r->isAllocRegion = true;
        *allocRegion = r;
    }

    uint8_t* header = r->top;
    PublishChunk(r, header);
    r->top = header + size;
    return header + ObjHeaderSize;
}

// Heap lock held. Gives the allocation context a new chunk and allocates 'size' bytes
// from it. Returns the object pointer.
uint8_t* Heap::AllocateChunk(gc_alloc_context* acontext, size_t size)
{
    Region* r = m_mutatorRegion;
    size_t needed = size + MinObjectSize;   // leave room for the free object at retirement
    if ((r == nullptr) || ((size_t)(RegionEnd(r) - r->top) < needed) || (r->chunkCount == MaxChunksPerRegion))
    {
        if (r != nullptr)
        {
            r->isAllocRegion = false;
        }
        m_mutatorRegion = nullptr;
        r = TakeFreeRegion(RegionKind::Regular);
        if (r == nullptr)
        {
            return nullptr;
        }
        r->isAllocRegion = true;
        m_mutatorRegion = r;
    }

    size_t chunkSize = min(max(MinChunkSize, needed), (size_t)(RegionEnd(r) - r->top));
    uint8_t* chunkStart = r->top;
    PublishChunk(r, chunkStart);
    r->top = chunkStart + chunkSize;

    uint8_t* obj = chunkStart + ObjHeaderSize;
    acontext->alloc_ptr = obj + size;
    // Keep MinObjectSize bytes at the end of the chunk for the free object that fills
    // the unused space when the context is retired.
    acontext->alloc_limit = chunkStart + chunkSize - (MinObjectSize - ObjHeaderSize);
    acontext->alloc_bytes += (int64_t)(acontext->alloc_limit - obj);
    return obj;
}

uint8_t* Heap::TryAllocate(gc_alloc_context* acontext, size_t size, uint32_t flags)
{
    uint8_t* obj = nullptr;
    Region* zeroRegion = nullptr;
    uint8_t* zeroStart = nullptr;
    size_t zeroSize = 0;
    size_t accounted = 0;

    {
        SpinLockHolder holder(&m_heapLock);

        if (size >= HumongousThreshold)
        {
            Region* r = TakeHumongousRegions(size);
            if (r != nullptr)
            {
                // The memory of every region of the run must be zero.
                for (uint32_t i = 0; i < r->humongousCount; i++)
                {
                    Region* part = r + i;
                    if (part->everUsed)
                    {
                        memset(part->start, 0, RegionSize);
                    }
                }
                obj = r->start + ObjHeaderSize;
                acontext->alloc_bytes_uoh += (int64_t)size;
                accounted = size;
            }
        }
        else if ((flags & GC_ALLOC_PINNED_OBJECT_HEAP) != 0)
        {
            obj = AllocateDirect(&m_pinnedRegion, RegionKind::Pinned, size);
            if (obj != nullptr)
            {
                zeroRegion = m_pinnedRegion;
                zeroStart = obj - ObjHeaderSize;
                zeroSize = size;
                acontext->alloc_bytes_uoh += (int64_t)size;
                accounted = size;
            }
        }
        else if (((flags & GC_ALLOC_LARGE_OBJECT_HEAP) != 0) || (size >= DirectAllocThreshold))
        {
            obj = AllocateDirect(&m_mutatorRegion, RegionKind::Regular, size);
            if (obj != nullptr)
            {
                zeroRegion = m_mutatorRegion;
                zeroStart = obj - ObjHeaderSize;
                zeroSize = size;
                if ((flags & GC_ALLOC_LARGE_OBJECT_HEAP) != 0)
                    acontext->alloc_bytes_uoh += (int64_t)size;
                else
                    acontext->alloc_bytes += (int64_t)size;
                accounted = size;
            }
        }
        else
        {
            RetireAllocContext(acontext);
            obj = AllocateChunk(acontext, size);
            if (obj != nullptr)
            {
                zeroRegion = m_mutatorRegion;
                zeroStart = obj - ObjHeaderSize;
                // The whole chunk up to (excluding) the header slot of the object after it.
                zeroSize = (size_t)(acontext->alloc_limit + (MinObjectSize - ObjHeaderSize) - zeroStart);
                accounted = zeroSize;
            }
        }
    }

    if (obj == nullptr)
    {
        return nullptr;
    }

    // Zero outside of the lock: the chunk belongs to this thread only. Nobody else can
    // look at it before the object allocated in it is published.
    if (zeroRegion != nullptr)
    {
        ZeroIfReused(zeroRegion, zeroStart, zeroSize);
    }

    Interlocked::ExchangeAdd64((int64_t*)&m_totalAllocatedBytes, (int64_t)accounted);
    Interlocked::ExchangeAdd64((int64_t*)&m_allocatedSinceCycle, (int64_t)accounted);
    return obj;
}

Object* Heap::Alloc(gc_alloc_context* acontext, size_t size, uint32_t flags)
{
    size = AlignObject(max(size, MinObjectSize));

    // Room left in the allocation context: allocate in place (the EE expects this).
    if (((flags & GC_ALLOC_USER_OLD_HEAP) == 0) && (size < DirectAllocThreshold) &&
        (acontext->alloc_ptr != nullptr) && (acontext->alloc_ptr + size <= acontext->alloc_limit))
    {
        uint8_t* obj = acontext->alloc_ptr;
        acontext->alloc_ptr += size;
        if (((flags & GC_ALLOC_FINALIZE) != 0) && !m_finalizeQueue.Register((Object*)obj))
        {
            acontext->alloc_ptr -= size;
            return nullptr;
        }
        return (Object*)obj;
    }

    // Start or finish a cycle when the budget says so.
    if (VolatileLoad(&m_windowOpen) &&
        (VolatileLoad(&m_allocatedSinceCycle) >= m_budget / g_config.windowBudgetDivisor))
    {
        Collect(CollectReason::CloseWindow);
    }
    else if (VolatileLoad(&m_allocatedSinceCycle) >= m_budget)
    {
        Collect(CollectReason::Budget);
    }

    uint8_t* obj = TryAllocate(acontext, size, flags);
    for (int attempt = 0; (obj == nullptr) && (attempt < 3); attempt++)
    {
        // Out of regions: complete a full cycle (freeing the cset too) and retry. The
        // first attempts may find that another thread collected meanwhile.
        Collect(CollectReason::OutOfMemory);
        obj = TryAllocate(acontext, size, flags);
    }
    if (obj == nullptr)
    {
        return nullptr;
    }

    if (((flags & GC_ALLOC_FINALIZE) != 0) && !m_finalizeQueue.Register((Object*)obj))
    {
        // The memory stays allocated but must be a valid object.
        MakeFreeObject(obj - ObjHeaderSize, size);
        return nullptr;
    }

    return (Object*)obj;
}

bool Heap::RegisterForFinalization(int gen, Object* obj)
{
    if ((obj->GetHeader()->GetBits() & BIT_SBLK_FINALIZER_RUN) != 0)
    {
        // Re-registration of an object whose finalization was suppressed: it is still
        // in the registered queue.
        obj->GetHeader()->ClrBit(BIT_SBLK_FINALIZER_RUN);
        return true;
    }
    return m_finalizeQueue.Register(obj);
}

//------------------------------------------------------------------------------------------
// Object lookups
//------------------------------------------------------------------------------------------

// Calls fn(o, size) for each object of a non-free, non-humongous-continuation region.
// The region must be parseable (pause, allocation contexts retired, not evacuated).
template <typename TFn>
void Heap::ForEachObject(Region* r, TFn fn)
{
    if (r->kind == RegionKind::HumongousStart)
    {
        uint8_t* o = r->start + ObjHeaderSize;
        fn(o, ObjectSize(o));
        return;
    }
    uint8_t* end = r->top + ObjHeaderSize;
    for (uint8_t* o = r->start + ObjHeaderSize; o < end; )
    {
        if (RawMT(o) == nullptr)
        {
            FatalError("Shenandoah GC: heap is not parseable (null MethodTable)");
        }
        size_t size = ObjectSizeMaybeForwarded(o);
        fn(o, size);
        o += size;
    }
}

// Pause only: the object containing 'p' (an address in the heap), or null.
uint8_t* Heap::FindObjectAtPause(uint8_t* p)
{
    Region* r = RegionOf(p);
    if (r->kind == RegionKind::HumongousCont)
    {
        while (r->kind == RegionKind::HumongousCont)
        {
            r--;
        }
    }
    if (r->kind == RegionKind::Free)
    {
        return nullptr;
    }
    if (r->kind == RegionKind::HumongousStart)
    {
        uint8_t* o = r->start + ObjHeaderSize;
        return ((p >= o) && (p < o + ObjectSize(o))) ? o : nullptr;
    }

    uint8_t* first = r->start + ObjHeaderSize;
    if ((p < first) || (p >= r->top + ObjHeaderSize))
    {
        return nullptr;
    }

    if (r->bricksEpoch != m_brickEpoch)
    {
        // bricks[i] = the object that contains start + i * 4K (or the first object).
        size_t brick = 0;
        uint8_t* end = r->top + ObjHeaderSize;
        for (uint8_t* o = first; o < end; )
        {
            size_t size = ObjectSizeMaybeForwarded(o);
            while ((brick < BricksPerRegion) && (r->start + (brick << BrickShift) < o + size))
            {
                // The first brick starts before the first object (at start + 8).
                r->bricks[brick] = o;
                brick++;
            }
            o += size;
        }
        while (brick < BricksPerRegion)
        {
            r->bricks[brick++] = nullptr;
        }
        r->bricksEpoch = m_brickEpoch;
    }

    uint8_t* o = r->bricks[(size_t)(p - r->start) >> BrickShift];
    if (o == nullptr)
    {
        return nullptr;
    }
    while (true)
    {
        size_t size = ObjectSizeMaybeForwarded(o);
        if (p < o + size)
        {
            return (p >= o) ? o : nullptr;
        }
        o += size;
    }
}

// Any time: the object containing 'p'. Safe while other threads allocate.
//  - Below tams the region has mark bits (objects that survived the last marking, or
//    were evacuated into it); the rest of [start, tams) are free objects.
//  - Above tams every object was allocated in a chunk recorded in chunkStarts, and the
//    objects of a chunk are contiguous from its start. An object that a thread can see
//    (it holds an interior pointer to it) is fully visible, and so are the objects
//    before it in its chunk (x64 total store order; they were allocated before it by
//    the same thread).
uint8_t* Heap::FindObjectConcurrent(uint8_t* p)
{
    Region* r = RegionOf(p);
    while (r->kind == RegionKind::HumongousCont)
    {
        r--;
    }
    if (r->kind == RegionKind::Free)
    {
        return nullptr;
    }
    if (r->kind == RegionKind::HumongousStart)
    {
        uint8_t* o = r->start + ObjHeaderSize;
        return ((p >= o) && (p < o + ObjectSize(o))) ? o : nullptr;
    }

    if (p < r->tams + ObjHeaderSize)
    {
        uint8_t* o = FindPreviousMarked(r, p);
        if ((o == nullptr) || (p >= o + ObjectSizeMaybeForwarded(o)))
        {
            return nullptr;
        }
        return o;
    }

    uint32_t count = VolatileLoad(&r->chunkCount);
    uint32_t offset = (uint32_t)(p - r->start);
    // Last chunk that starts at or before p (headers: the object at chunk start + 8).
    uint32_t lo = 0, hi = count;
    while (lo < hi)
    {
        uint32_t mid = (lo + hi) / 2;
        if (r->chunkStarts[mid] + ObjHeaderSize <= offset)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
    {
        return nullptr;
    }
    uint8_t* o = r->start + r->chunkStarts[lo - 1] + ObjHeaderSize;
    while (true)
    {
        if (RawMT(o) == nullptr)
        {
            return nullptr;
        }
        size_t size = ObjectSize(o);
        if (p < o + size)
        {
            return o;
        }
        o += size;
    }
}

Object* Heap::GetContainingObject(void* pInteriorPtr, bool fCollectedGenOnly)
{
    uint8_t* p = (uint8_t*)pInteriorPtr;
    if (!InHeap(p))
    {
        return nullptr;
    }
    return (Object*)(m_inPause ? FindObjectAtPause(p) : FindObjectConcurrent(p));
}

bool Heap::IsHeapPointer(void* object, bool small_heap_only)
{
    if (!InHeap(object))
    {
        return false;
    }
    Region* r = RegionOf(object);
    if (r->kind == RegionKind::Free)
    {
        return false;
    }
    if (small_heap_only)
    {
        return r->kind == RegionKind::Regular;
    }
    return true;
}

bool Heap::IsPromoted(Object* object)
{
    uint8_t* o = (uint8_t*)object;
    if (!InHeap(o))
    {
        return true;
    }
    return IsMarked(o);
}

Object* Heap::NextObj(Object* object)
{
    uint8_t* o = (uint8_t*)object;
    if (!InHeap(o))
    {
        return nullptr;
    }
    Region* r = RegionOf(o);
    if (r->kind != RegionKind::Regular && r->kind != RegionKind::Pinned)
    {
        return nullptr;
    }
    uint8_t* next = o + ObjectSize(o);
    if (next >= r->top + ObjHeaderSize)
    {
        return nullptr;
    }
    return (Object*)next;
}

//------------------------------------------------------------------------------------------
// Load reference barrier
//------------------------------------------------------------------------------------------

Object* Heap::LoadReferenceBarrierSlow(Object* obj)
{
    if (g_config.stats)
        Interlocked::Increment(&g_stats.lrbSlowCalls);
    uint8_t* o = (uint8_t*)obj;
    if (!InHeap(o))
    {
        return obj;
    }
    Region* r = RegionOf(o);
    if (!r->inCset)
    {
        return obj;
    }
    if (IsForwarded(o))
    {
        if (g_config.stats)
            Interlocked::Increment(&g_stats.lrbForwarded);
        return (Object*)Forwardee(o);
    }
    // Every live object of the cset was evacuated at pause 1: the mutator reached a dead
    // object, the heap is corrupt.
    FatalError("Shenandoah GC: load reference barrier found an unforwarded object in the collection set");
}

void Heap::LoadReferenceBarrierBulkCopy(void* dest, const void* src, size_t len)
{
    if (g_config.stats)
        Interlocked::Increment(&g_stats.bulkCopies);
    uint8_t* s = (uint8_t*)src;
    uint8_t* o = FindObjectConcurrent(s);
    if (o == nullptr)
    {
        FatalError("Shenandoah GC: bulk copy barrier cannot find the source object");
    }
    MethodTable* mt = ObjectMT(o);
    if (!mt->ContainsGCPointers())
    {
        return;
    }
    size_t size = ObjectSize(o);
    if (s + len > o + size)
    {
        FatalError("Shenandoah GC: bulk copy barrier source spans several objects");
    }
    GCDescEnumerateRefSlots(mt, o, size, [&](uint8_t** slot)
    {
        if (((uint8_t*)slot >= s) && ((uint8_t*)slot < s + len))
        {
            Object** d = (Object**)((uint8_t*)dest + ((uint8_t*)slot - s));
            Object* value = *d;
            if (value != nullptr)
            {
                Object* resolved = LoadReferenceBarrierSlow(value);
                if (resolved != value)
                {
                    *d = resolved;
                    if (g_config.stats)
                        Interlocked::Increment(&g_stats.bulkCopyFixups);
                }
            }
        }
    });
}

//------------------------------------------------------------------------------------------
// Cycle driver
//------------------------------------------------------------------------------------------

HRESULT Heap::GarbageCollect(int generation, bool low_memory_p, int mode)
{
    Collect(low_memory_p ? CollectReason::OutOfMemory : CollectReason::Induced);
    return S_OK;
}

uint32_t Heap::WaitUntilGCComplete(bool bConsiderGCStart)
{
    if (m_gcInProgress || (bConsiderGCStart && VolatileLoad(&m_gcStarted)))
    {
        m_waitForGCEvent.Wait(INFINITE, FALSE);
    }
    return NOERROR;
}

// Runs a pause. Budget: start a cycle (finishing the open window first). CloseWindow:
// finish the open window only. Induced/OutOfMemory: like Budget, and OutOfMemory (and
// every reason when the window is disabled) also finishes the new cycle in the same pause.
// A thread that waited for the lock while another one did the same work returns.
void Heap::Collect(CollectReason reason)
{
    size_t gcCountBefore = VolatileLoad(&m_gcCount);

    SpinLockHolder holder(&m_gcLock, /* allowSuspension */ true);

    if ((reason != CollectReason::Induced) && (VolatileLoad(&m_gcCount) != gcCountBefore))
    {
        return;
    }
    if ((reason == CollectReason::CloseWindow) && !m_windowOpen)
    {
        return;
    }

    bool startCycle = (reason != CollectReason::CloseWindow);
    bool finishCycle = (reason == CollectReason::OutOfMemory) || !g_config.concurrentWindow;

    EnsureControlThread();

    VolatileStore((int32_t*)&m_gcStarted, (int32_t)1);
    int64_t pauseStart = GCToOSInterface::QueryPerformanceCounter();
    GCToEEInterface::SuspendEE(SUSPEND_FOR_GC);
    m_inPause = true;
    m_lastGCStartTime = GetNow();

    if (m_windowOpen)
    {
        Pause2();
    }

    m_foundFinalizers = false;
    if (startCycle)
    {
        Pause1();
        if (finishCycle && m_windowOpen)
        {
            Pause2();
        }
    }

    int64_t pauseTicks = GCToOSInterface::QueryPerformanceCounter() - pauseStart;
    m_totalPauseDuration += pauseTicks * 1000 * 10 / m_qpf; // 100ns units
    m_lastGCDuration = (size_t)(pauseTicks * 1000 / m_qpf);
    m_pauseCount++;
    int64_t pauseUs = pauseTicks * 1000000 / m_qpf;
    g_stats.totalPauseUs += pauseUs;
    if (pauseUs > g_stats.maxPauseUs)
        g_stats.maxPauseUs = pauseUs;

    m_inPause = false;
    VolatileStore((int32_t*)&m_gcStarted, (int32_t)0);
    GCToEEInterface::RestartEE(TRUE);

    if (m_foundFinalizers)
    {
        GCToEEInterface::EnableFinalization(true);
    }
    if (m_windowOpen)
    {
        m_controlEvent.Set();
    }
}

void Heap::EnsureControlThread()
{
    if (m_controlThreadStarted || !g_config.concurrentWindow)
    {
        return;
    }
    m_controlThreadStarted = true;
    if (!GCToEEInterface::CreateThread(&ControlThreadStart, this, false, ".NET Shenandoah GC"))
    {
        // Without the control thread the window is closed by allocations only.
        m_controlThreadStarted = false;
    }
}

void Heap::ControlThreadStart(void* arg)
{
    ((Heap*)arg)->ControlThreadLoop();
}

// Closes the window after g_config.windowMs when the mutator does not allocate enough
// to close it itself.
void Heap::ControlThreadLoop()
{
    while (true)
    {
        m_controlEvent.Wait(INFINITE, FALSE);
        while (VolatileLoad(&m_windowOpen))
        {
            GCToOSInterface::Sleep(g_config.windowMs);
            if (VolatileLoad(&m_windowOpen))
            {
                Collect(CollectReason::CloseWindow);
            }
        }
    }
}

//------------------------------------------------------------------------------------------
// Pause 1: mark, select the collection set, evacuate, update the roots
//------------------------------------------------------------------------------------------

void Heap::MarkObject(uint8_t* o)
{
    Region* r = RegionOf(o);
    if (r->kind == RegionKind::Free || r->kind == RegionKind::HumongousCont)
    {
        FatalError("Shenandoah GC: reference to a free region or into a humongous object");
    }
    if (TestAndSetMark(o))
    {
        return;
    }
    size_t size = ObjectSize(o);
    r->liveBytes += size;
    m_markedBytes += size;
    m_markStack.Push(o);
}

void Heap::DrainMarkStack()
{
    uint8_t* o;
    while (m_markStack.Pop(&o))
    {
        MethodTable* mt = ObjectMT(o);
        if (mt->ContainsGCPointers())
        {
            GCDescEnumerateRefSlots(mt, o, ObjectSize(o), [this](uint8_t** slot)
            {
                uint8_t* child = *slot;
                if ((child != nullptr) && InHeap(child))
                {
                    MarkObject(child);
                }
            });
        }
        if (mt->Collectible())
        {
            uint8_t* loaderAllocator = GCToEEInterface::GetLoaderAllocatorObjectForGC((Object*)o);
            if ((loaderAllocator != nullptr) && InHeap(loaderAllocator))
            {
                MarkObject(loaderAllocator);
            }
        }
    }
}

void Heap::PromoteCallback(Object** ppObject, ScanContext* sc, uint32_t flags)
{
    uint8_t* o = (uint8_t*)*ppObject;
    if ((o == nullptr) || !InHeap(o))
    {
        return;
    }
    if ((flags & GC_CALL_INTERIOR) != 0)
    {
        o = g_heap->FindObjectAtPause(o);
        if (o == nullptr)
        {
            return;
        }
    }
    if ((flags & GC_CALL_PINNED) != 0)
    {
        RegionOf(o)->pinnedThisCycle = true;
    }
    g_heap->MarkObject(o);
}

void Heap::ScanDependentHandles(ScanContext* sc)
{
    while (GCScan::GcDhUnpromotedHandlesExist(sc))
    {
        bool promoted = GCScan::GcDhReScan(sc);
        DrainMarkStack();
        if (!promoted)
        {
            break;
        }
    }
}

void Heap::Mark()
{
    ScanContext sc;
    sc.promotion = TRUE;
    sc.thread_number = 0;
    sc.thread_count = 1;

    GCToEEInterface::BeforeGcScanRoots(max_generation, /* is_bgc */ false, /* is_concurrent */ false);

    GCScan::GcScanRoots(&PromoteCallback, max_generation, max_generation, &sc);
    DrainMarkStack();

    // Objects waiting for their finalizer to run are roots.
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { PromoteCallback(pp, &sc, 0); });
    DrainMarkStack();

    GCScan::GcScanHandles(&PromoteCallback, max_generation, max_generation, &sc);
    DrainMarkStack();

    GCScan::GcDhInitialScan(&PromoteCallback, max_generation, max_generation, &sc);
    DrainMarkStack();
    ScanDependentHandles(&sc);

    GCToEEInterface::AfterGcScanRoots(max_generation, max_generation, &sc);

    // Short weak references do not track objects through finalization.
    GCScan::GcShortWeakPtrScan(max_generation, max_generation, &sc);

    m_foundFinalizers = m_finalizeQueue.ScanForFinalization([](Object* obj) { return !IsMarked((uint8_t*)obj); });
    if (m_foundFinalizers)
    {
        m_finalizeQueue.ForEachFinalizable([&](Object** pp) { PromoteCallback(pp, &sc, 0); });
        DrainMarkStack();
        ScanDependentHandles(&sc);
    }

    GCScan::GcWeakPtrScan(max_generation, max_generation, &sc);
    GCScan::GcWeakPtrScanBySingleThread(max_generation, max_generation, &sc);
}

// Replaces the dead space of a surviving region with free objects (the types of dead
// objects may be unloaded before the region is looked at again), and lowers top to the
// end of the last live object.
void Heap::CoalesceDeadSpace(Region* r)
{
    uint8_t* next = r->start + ObjHeaderSize;   // next expected object pointer
    ForEachMarkedObject(r, [&](uint8_t* o)
    {
        if (o > next)
        {
            MakeFreeObject(next - ObjHeaderSize, (size_t)(o - next));
        }
        next = o + ObjectSize(o);
    });
    r->top = next - ObjHeaderSize;
}

void Heap::SelectCollectionSet()
{
    // Free regions that can receive evacuated objects (committed or committable).
    size_t freeRegions = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        if (g_regions[i].kind == RegionKind::Free)
        {
            freeRegions++;
        }
    }
    size_t committable = (m_commitLimit > m_committedBytes) ? (m_commitLimit - m_committedBytes) / RegionSize : 0;
    size_t usableFree = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        if (g_regions[i].kind == RegionKind::Free && g_regions[i].committed)
        {
            usableFree++;
        }
    }
    usableFree += min(committable, freeRegions - usableFree);

    // Objects are smaller than half a region, so each evacuation region is at least
    // half full: live bytes up to (usable - 1) * RegionSize / 2 always fit.
    size_t evacBudget = (usableFree > 1) ? (usableFree - 1) * (RegionSize / 2) : 0;
    size_t threshold = g_config.aggressive ? 1 : (RegionSize * g_config.garbagePercent) / 100;

    size_t evacuated = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind != RegionKind::Regular) || r->pinnedThisCycle || (r->liveBytes == 0))
        {
            continue;
        }
        size_t garbage = RegionSize - r->liveBytes;
        if ((garbage < threshold) || (evacuated + r->liveBytes > evacBudget))
        {
            continue;
        }
        r->inCset = true;
        g_stats.csetRegions++;
        evacuated += r->liveBytes;
    }
}

// Pause only: bump allocation in the evacuation region.
uint8_t* Heap::EvacuationAllocate(size_t size)
{
    Region* r = m_evacRegion;
    if ((r == nullptr) || ((size_t)(RegionEnd(r) - r->top) < size))
    {
        if (r != nullptr)
        {
            r->isAllocRegion = false;
            r->tams = r->top;
        }
        r = TakeFreeRegion(RegionKind::Regular);
        if (r == nullptr)
        {
            FatalError("Shenandoah GC: out of regions during evacuation");
        }
        r->isAllocRegion = true;
        m_evacRegion = r;
    }
    uint8_t* header = r->top;
    r->top += size;
    return header + ObjHeaderSize;
}

void Heap::Evacuate()
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (!r->inCset)
        {
            continue;
        }
        ForEachMarkedObject(r, [this](uint8_t* o)
        {
            size_t size = ObjectSize(o);
            uint8_t* copy = EvacuationAllocate(size);
            Region* to = RegionOf(copy);
            // Copy the header too (hash code, sync block index).
            memcpy(copy - ObjHeaderSize, o - ObjHeaderSize, size);
            TestAndSetMark(copy);
            to->liveBytes += size;
            g_stats.evacuatedBytes += size;
            *(uintptr_t*)o = (uintptr_t)copy | ForwardedBit;
            if (g_config.verify)
            {
                PoisonFromSpaceCopy(o, size);
            }
        });
    }
    if (m_evacRegion != nullptr)
    {
        m_evacRegion->isAllocRegion = false;
        m_evacRegion->tams = m_evacRegion->top;
        m_evacRegion = nullptr;
    }
}

// 'p' is an object pointer, or an interior pointer when 'interior'. Returns the address
// it must be updated to (p itself when it does not point into the cset).
uint8_t* Heap::RelocateAddress(uint8_t* p, bool interior)
{
    if (!InHeap(p))
    {
        return p;
    }
    Region* r = RegionOf(p);
    if (!r->inCset)
    {
        return p;
    }
    uint8_t* o = p;
    if (interior)
    {
        o = FindPreviousMarked(r, p);
        if ((o == nullptr) || (p >= o + ObjectSizeMaybeForwarded(o)))
        {
            FatalError("Shenandoah GC: interior pointer into a dead object of the collection set");
        }
    }
    if (!IsForwarded(o))
    {
        FatalError("Shenandoah GC: reference to an unforwarded object of the collection set");
    }
    return Forwardee(o) + (p - o);
}

void Heap::RelocateCallback(Object** ppObject, ScanContext* sc, uint32_t flags)
{
    uint8_t* p = (uint8_t*)*ppObject;
    if (p == nullptr)
    {
        return;
    }
    uint8_t* updated = RelocateAddress(p, (flags & GC_CALL_INTERIOR) != 0);
    if (updated != p)
    {
        *ppObject = (Object*)updated;
    }
}

void Heap::CountStaleRootCallback(Object** ppObject, ScanContext* sc, uint32_t flags)
{
    uint8_t* p = (uint8_t*)*ppObject;
    if ((p == nullptr) || !InHeap(p) || !RegionOf(p)->inCset)
    {
        return;
    }
    g_heap->m_staleRootsAtPause2++;
    g_stats.staleRootsAtPause2++;
    g_lastStaleRootMethod = sc->pMD;
    if (g_config.reportStaleRoots && ((flags & GC_CALL_INTERIOR) == 0))
    {
        uint8_t* o = IsForwarded(p) ? Forwardee(p) : p;
        MethodTable* mt = ObjectMT(o);
        fprintf(stderr, "[shenandoah] stale root: kind %d, flags 0x%x, thread %p, slot %p, value %p, forwarded %d, MT %p, base size %u, pMD %p\n",
            (int)sc->dwEtwRootKind, flags, (void*)sc->thread_under_crawl, (void*)ppObject, (void*)p, (int)IsForwarded(p),
            (void*)mt, (unsigned)mt->GetBaseSize(), sc->pMD);
    }
    RelocateCallback(ppObject, sc, flags);
}

void Heap::UpdateRoots(bool countStaleRoots)
{
    ScanContext sc;
    sc.promotion = FALSE;
    sc.thread_number = 0;
    sc.thread_count = 1;

    // Stacks. At pause 2 a frame may legitimately still hold a from-space reference: in
    // fully interruptible code a thread can stop between loading a reference from the heap
    // and passing it through the load reference barrier. Such roots are updated like any
    // other and counted (GCShenStats); what detects a reference used without the barrier
    // is the from-space poisoning of GCShenVerify.
    GCScan::GcScanRoots(countStaleRoots ? &CountStaleRootCallback : &RelocateCallback,
                        max_generation, max_generation, &sc);

    // Handles (all kinds, including the sync block cache's weak references).
    GCScan::GcScanHandles(&RelocateCallback, max_generation, max_generation, &sc);

    m_finalizeQueue.ForEachRegistered([&](Object** pp) { RelocateCallback(pp, &sc, 0); });
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { RelocateCallback(pp, &sc, 0); });
}

void Heap::Pause1()
{
    g_stats.cycles++;
    GCToEEInterface::DiagGCStart(max_generation, false);
    GCToEEInterface::GcStartWork(max_generation, max_generation);

    // Make every region parseable.
    GCToEEInterface::GcEnumAllocContexts(&RetireAllocContextCallback, this);
    RetireAllocRegions();

    if (g_config.verify)
    {
        VerifyHeap("before marking");
    }

    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->kind != RegionKind::Free)
        {
            ClearRegionMarks(r);
            r->liveBytes = 0;
            r->pinnedThisCycle = false;
            r->inCset = false;
        }
    }
    m_brickEpoch++;
    m_markedBytes = 0;

    Mark();

    // Free the dead regions. Surviving regions get their dead space filled.
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        switch (r->kind)
        {
        case RegionKind::HumongousStart:
            if (r->liveBytes == 0)
            {
                uint32_t count = r->humongousCount;
                for (uint32_t j = 0; j < count; j++)
                {
                    FreeRegion(r + j);
                }
            }
            break;
        case RegionKind::Regular:
        case RegionKind::Pinned:
            if ((r->liveBytes == 0) && !r->pinnedThisCycle)
            {
                FreeRegion(r);
            }
            break;
        default:
            break;
        }
    }

    SelectCollectionSet();

    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (((r->kind == RegionKind::Regular) || (r->kind == RegionKind::Pinned)) && !r->inCset)
        {
            CoalesceDeadSpace(r);
        }
    }

    Evacuate();

    bool haveCset = false;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        if (g_regions[i].inCset)
        {
            haveCset = true;
            break;
        }
    }

    if (haveCset)
    {
        UpdateRoots(/* countStaleRoots */ false);
    }

    // Everything below top has mark bits now; later allocations are recorded as chunks.
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->kind != RegionKind::Free)
        {
            r->tams = r->top;
            r->chunkCount = 0;
        }
    }

    ScanContext sc;
    sc.promotion = FALSE;
    sc.thread_number = 0;
    sc.thread_count = 1;
    GCScan::GcPromotionsGranted(max_generation, max_generation, &sc);

    m_liveAfterLastGC = m_markedBytes;
    m_allocatedSinceCycle = 0;
    m_gcCount++;

    if (haveCset)
    {
        g_gcState |= GC_STATE_HAS_FORWARDED;
        m_windowOpen = true;
        m_windowOpenedAt = GetNow();
    }
    ComputeBudget();

    GCToEEInterface::GcDone(max_generation);
    GCToEEInterface::DiagGCEnd(m_gcCount, max_generation, 0, false);
}

//------------------------------------------------------------------------------------------
// Pause 2: update references, free the collection set
//------------------------------------------------------------------------------------------

void Heap::UpdateHeapReferences()
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind == RegionKind::Free) || (r->kind == RegionKind::HumongousCont) || r->inCset)
        {
            continue;
        }
        ForEachObject(r, [](uint8_t* o, size_t size)
        {
            MethodTable* mt = ObjectMT(o);
            if (!mt->ContainsGCPointers())
            {
                return;
            }
            GCDescEnumerateRefSlots(mt, o, size, [](uint8_t** slot)
            {
                uint8_t* value = *slot;
                if ((value != nullptr) && InHeap(value) && RegionOf(value)->inCset)
                {
                    if (!IsForwarded(value))
                    {
                        FatalError("Shenandoah GC: heap reference to an unforwarded object of the collection set");
                    }
                    *slot = Forwardee(value);
                }
            });
        });
    }
}

void Heap::Pause2()
{
    g_stats.windowsClosed++;
    GCToEEInterface::GcEnumAllocContexts(&RetireAllocContextCallback, this);
    RetireAllocRegions();

    UpdateHeapReferences();
    UpdateRoots(/* countStaleRoots */ true);

    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->inCset)
        {
            if (g_config.verify)
            {
                ForEachMarkedObject(r, VerifyFromSpaceCopy);
            }
            FreeRegion(r);
        }
    }

    g_gcState &= ~(uint32_t)GC_STATE_HAS_FORWARDED;
    m_windowOpen = false;

    if (g_config.verify)
    {
        VerifyHeap("after updating references");
    }

}

//------------------------------------------------------------------------------------------
// Verification (GCShenVerify=1)
//------------------------------------------------------------------------------------------

void Heap::VerifyHeap(const char* when)
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind == RegionKind::Free) || (r->kind == RegionKind::HumongousCont) || r->inCset)
        {
            continue;
        }
        ForEachObject(r, [](uint8_t* o, size_t size)
        {
            if (IsForwarded(o))
            {
                FatalError("Shenandoah GC verify: forwarded object outside of the collection set");
            }
            MethodTable* mt = ObjectMT(o);
            if (!mt->SanityCheck())
            {
                FatalError("Shenandoah GC verify: invalid MethodTable");
            }
            if (!mt->ContainsGCPointers())
            {
                return;
            }
            GCDescEnumerateRefSlots(mt, o, size, [](uint8_t** slot)
            {
                uint8_t* value = *slot;
                if ((value == nullptr) || !InHeap(value))
                {
                    return;
                }
                Region* target = RegionOf(value);
                if ((target->kind == RegionKind::Free) || (target->kind == RegionKind::HumongousCont) || target->inCset)
                {
                    FatalError("Shenandoah GC verify: reference to a free region or to the collection set");
                }
                if (!ObjectMT(value)->SanityCheck())
                {
                    FatalError("Shenandoah GC verify: reference to an invalid object");
                }
            });
        });
    }
}

//------------------------------------------------------------------------------------------
// Statistics and diagnostics
//------------------------------------------------------------------------------------------

int Heap::CollectionCount(int generation, int get_bgc_fgc_count)
{
    return (int)VolatileLoad(&m_gcCount);
}

size_t Heap::GetTotalBytesInUse()
{
    size_t total = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->kind != RegionKind::Free && r->kind != RegionKind::HumongousCont)
        {
            total += (size_t)(r->top - r->start);
        }
    }
    return total;
}

uint32_t Heap::GetMemoryLoad()
{
    uint32_t load = 0;
    uint64_t available = 0;
    GCToOSInterface::GetMemoryStatus(0, &load, &available, nullptr);
    return load;
}

void Heap::GetMemoryInfo(uint64_t* highMemLoadThresholdBytes, uint64_t* totalAvailableMemoryBytes,
                         uint64_t* lastRecordedMemLoadBytes, uint64_t* lastRecordedHeapSizeBytes,
                         uint64_t* lastRecordedFragmentationBytes, uint64_t* totalCommittedBytes,
                         uint64_t* promotedBytes, uint64_t* pinnedObjectCount,
                         uint64_t* finalizationPendingCount, uint64_t* index, uint32_t* generation,
                         uint32_t* pauseTimePct, bool* isCompaction, bool* isConcurrent,
                         uint64_t* genInfoRaw, uint64_t* pauseInfoRaw, int kind)
{
    uint64_t total = GCToOSInterface::GetPhysicalMemoryLimit();
    *highMemLoadThresholdBytes = total * 90 / 100;
    *totalAvailableMemoryBytes = total;
    *lastRecordedMemLoadBytes = total * GetMemoryLoad() / 100;
    *lastRecordedHeapSizeBytes = GetTotalBytesInUse();
    *lastRecordedFragmentationBytes = 0;
    *totalCommittedBytes = m_committedBytes;
    *promotedBytes = m_liveAfterLastGC;
    *pinnedObjectCount = 0;
    *finalizationPendingCount = m_finalizeQueue.FinalizableCount();
    *index = m_gcCount;
    *generation = max_generation;
    *pauseTimePct = 0;
    *isCompaction = true;
    *isConcurrent = false;
    for (int i = 0; i < total_generation_count * 4; i++)
    {
        genInfoRaw[i] = 0;
    }
    pauseInfoRaw[0] = (uint64_t)m_lastGCDuration * 10000;
    pauseInfoRaw[1] = 0;
}

void Heap::DiagWalkObject(Object* obj, walk_fn fn, void* context)
{
    uint8_t* o = (uint8_t*)obj;
    MethodTable* mt = ObjectMT(o);
    if (!mt->ContainsGCPointers())
    {
        return;
    }
    GCDescEnumerateRefSlots(mt, o, ObjectSize(o), [&](uint8_t** slot)
    {
        if (*slot != nullptr)
        {
            fn((Object*)*slot, context);
        }
    });
}

void Heap::DiagWalkObject2(Object* obj, walk_fn2 fn, void* context)
{
    uint8_t* o = (uint8_t*)obj;
    MethodTable* mt = ObjectMT(o);
    if (!mt->ContainsGCPointers())
    {
        return;
    }
    GCDescEnumerateRefSlots(mt, o, ObjectSize(o), [&](uint8_t** slot)
    {
        if (*slot != nullptr)
        {
            fn(obj, slot, context);
        }
    });
}

// Pause only (diagnostics walk the heap with the EE suspended).
void Heap::DiagWalkHeap(walk_fn fn, void* context, int gen_number, bool walk_large_object_heap_p)
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind == RegionKind::Free) || (r->kind == RegionKind::HumongousCont) || r->inCset)
        {
            continue;
        }
        bool keepGoing = true;
        ForEachObject(r, [&](uint8_t* o, size_t size)
        {
            if (keepGoing && (RawMT(o) != g_freeObjectMT))
            {
                keepGoing = fn((Object*)o, context);
            }
        });
        if (!keepGoing)
        {
            return;
        }
    }
}

void Heap::DiagScanFinalizeQueue(fq_scan_fn fn, ScanContext* context)
{
    m_finalizeQueue.ForEachRegistered([&](Object** pp) { fn(pp, context, 0); });
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { fn(pp, context, 0); });
}

void Heap::DiagDescrGenerations(gen_walk_fn fn, void* context)
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind == RegionKind::Free) || (r->kind == RegionKind::HumongousCont))
        {
            continue;
        }
        fn(context, max_generation, r->start, r->top, RegionEnd(r));
    }
}

unsigned int Heap::GetGenerationWithRange(Object* object, uint8_t** ppStart, uint8_t** ppAllocated, uint8_t** ppReserved)
{
    uint8_t* o = (uint8_t*)object;
    if (!InHeap(o))
    {
        *ppStart = *ppAllocated = *ppReserved = nullptr;
        return max_generation;
    }
    Region* r = RegionOf(o);
    while (r->kind == RegionKind::HumongousCont)
    {
        r--;
    }
    *ppStart = r->start;
    *ppAllocated = r->top;
    *ppReserved = (r->kind == RegionKind::HumongousStart) ? r->start + r->humongousCount * RegionSize : RegionEnd(r);
    return max_generation;
}

//------------------------------------------------------------------------------------------
// Frozen segments (outside of the reserved range, never collected)
//------------------------------------------------------------------------------------------

segment_handle Heap::RegisterFrozenSegment(segment_info* pseginfo)
{
    FrozenSegment* seg = new (nothrow) FrozenSegment;
    if (seg == nullptr)
    {
        return nullptr;
    }
    seg->start = (uint8_t*)pseginfo->pvMem;
    seg->allocated = seg->start + pseginfo->ibAllocated;
    seg->reserved = seg->start + pseginfo->ibReserved;
    if (InHeap(seg->start))
    {
        delete seg;
        return nullptr;
    }
    SpinLockHolder holder(&m_frozenLock);
    seg->next = m_frozenSegments;
    m_frozenSegments = seg;
    return (segment_handle)seg;
}

void Heap::UnregisterFrozenSegment(segment_handle handle)
{
    SpinLockHolder holder(&m_frozenLock);
    for (FrozenSegment** pp = &m_frozenSegments; *pp != nullptr; pp = &(*pp)->next)
    {
        if (*pp == (FrozenSegment*)handle)
        {
            FrozenSegment* seg = *pp;
            *pp = seg->next;
            delete seg;
            return;
        }
    }
}

void Heap::UpdateFrozenSegment(segment_handle handle, uint8_t* allocated, uint8_t* committed)
{
    SpinLockHolder holder(&m_frozenLock);
    ((FrozenSegment*)handle)->allocated = allocated;
}

bool Heap::IsInFrozenSegment(Object* object)
{
    uint8_t* o = (uint8_t*)object;
    if (InHeap(o))
    {
        return false;
    }
    SpinLockHolder holder(&m_frozenLock);
    for (FrozenSegment* seg = m_frozenSegments; seg != nullptr; seg = seg->next)
    {
        if ((o >= seg->start) && (o < seg->reserved))
        {
            return true;
        }
    }
    return false;
}

//------------------------------------------------------------------------------------------
// Barrier entry points for the EE
//------------------------------------------------------------------------------------------

static Object* LOCALGC_CALLCONV LrbSlowEntry(Object* obj)
{
    return Heap::LoadReferenceBarrierSlow(obj);
}

static void LOCALGC_CALLCONV LrbBulkCopyEntry(void* dest, const void* src, size_t len)
{
    Heap::LoadReferenceBarrierBulkCopy(dest, src, len);
}

} // namespace Shen

//------------------------------------------------------------------------------------------
// Exports
//------------------------------------------------------------------------------------------

GC_EXPORT
void LOCALGC_CALLCONV GC_VersionInfo(/* InOut */ VersionInfo* info)
{
    g_runtimeSupportedVersion = *info;
    g_oldMethodTableFlags = g_runtimeSupportedVersion.MajorVersion < 2;
    info->MajorVersion = GC_INTERFACE_MAJOR_VERSION;
    info->MinorVersion = GC_INTERFACE_MINOR_VERSION;
    info->BuildVersion = 0;
    info->Name = "Shenandoah GC";
}

GC_EXPORT
HRESULT LOCALGC_CALLCONV GC_Initialize(
    /* In  */ IGCToCLR* clrToGC,
    /* Out */ IGCHeap** gcHeap,
    /* Out */ IGCHandleManager** gcHandleManager,
    /* Out */ GcDacVars* gcDacVars)
{
    g_theGCToCLR = clrToGC;

    GCConfig::Initialize();
    if (!GCToOSInterface::Initialize())
    {
        GCToEEInterface::LogErrorToHost("Failed to initialize GCToOSInterface");
        return E_FAIL;
    }

    IGCHandleManager* handleManager = CreateGCHandleManager();
    if (handleManager == nullptr)
    {
        return E_OUTOFMEMORY;
    }

    Shen::LoadConfig();

    Shen::Heap* heap = new (nothrow) Shen::Heap();
    if (heap == nullptr)
    {
        return E_OUTOFMEMORY;
    }

    g_gc_heap_type = GC_HEAP_WKS;
    gcDacVars->major_version_number = 2;
    gcDacVars->minor_version_number = 0;
    PopulateHandleTableDacVars(gcDacVars);

    Shen::g_heap = heap;
    g_theGCHeap = heap;
    *gcHandleManager = handleManager;
    *gcHeap = heap;
    return S_OK;
}

GC_EXPORT
void LOCALGC_CALLCONV GC_GetBarrierRequirements(/* InOut */ GcBarrierRequirements* req)
{
    Shen::g_barrierRequirementsQueried = true;
    if ((req->Version < GC_BARRIER_REQUIREMENTS_VERSION) || !Shen::g_config.concurrentWindow)
    {
        // Without the barriers every cycle completes in one pause.
        Shen::g_config.concurrentWindow = false;
        req->Flags = GC_BARRIER_FLAG_NONE;
        return;
    }
    req->Flags = GC_BARRIER_FLAG_LOAD_REFERENCE;
    req->GcState = &Shen::g_gcState;
    req->LoadReferenceBarrierSlow = &Shen::LrbSlowEntry;
    req->LoadReferenceBarrierBulkCopy = &Shen::LrbBulkCopyEntry;
}
