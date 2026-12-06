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
#include <math.h>
#include "gceventstatus.h"
#include "softwarewritewatch.h"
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
    // Run the cycles concurrently with the mutator: concurrent marking (software write
    // watch), concurrent evacuation (the load reference barrier evacuates too) and
    // concurrent reference updating, on the control thread. Needs the barriers, i.e. the
    // forked runtime. 0: every cycle runs in a single pause on the thread that triggers it.
    // The default where the runtime negotiates the barriers.
    bool     concurrent;
    bool     concurrentRequested;  // GCShenConcurrent=1 set explicitly
    // Concurrent mode: mark in a single pause; evacuation and reference updating stay
    // concurrent (isolates concurrent marking problems).
    bool     stwMark;
    // Concurrent mode: GC.Collect waits for a full concurrent cycle instead of running a
    // stop-the-world one.
    bool     inducedConcurrent;
    // Concurrent mode: start the next cycle as soon as the previous one ends (stress).
    bool     continuous;
    // Concurrent mode: sleep this many milliseconds before each concurrent phase and yield
    // often during the phases (stress: the mutator runs longer in every phase).
    uint32_t phaseDelayMs;
    // Regions with at least this percentage of garbage are evacuated.
    uint32_t garbagePercent;
    // Evacuate every region that has any garbage (stress).
    bool     aggressive;
    // Verify the heap at the start and at the end of each cycle, the marking (every object
    // a marked object refers to is marked) and the from-space copies (poisoned when they
    // are evacuated, so that a use of a stale reference faults or is detected).
    bool     verify;
    // GCShenVerify=2: also report the stack roots that still refer to from-space at final
    // update refs.
    bool     reportStaleRoots;
    // Print statistics at exit (stderr).
    bool     stats;
    // Log the cycles and their phases (stderr).
    bool     trace;
    // Minimum allocation budget between cycles, in bytes.
    size_t   minBudget;
    // Concurrent mode: start a cycle early enough to finish before the allocation budget or
    // the free regions run out, from the allocation rate and the duration of the last
    // cycles (like the adaptive heuristic of OpenJDK's Shenandoah). 0: only when they are out.
    bool     adaptive;
    // GC worker threads in the pauses (0: the number of processors, at most 8) and in the
    // concurrent phases (0: a quarter of the pause workers, at least 1).
    uint32_t parallelThreads;
    uint32_t concThreads;
    // Every cycle is a full GC (stop-the-world mark-compact; stress).
    bool     fullGC;
    // Stress the out of memory protocol of the evacuation: in each cycle with a collection
    // set, the evacuation runs out of memory after a random number (1..N) of copies.
    uint32_t evacOOMStress;
    size_t newObjectsScanThreshold;  // GCShenConcNewObjectsMB
    // Concurrent mode: delay the allocations of a thread (at most PacingMaxDelayMs each time
    // it takes a new chunk) that allocates faster than the running cycle progresses (like the
    // pacer of OpenJDK's Shenandoah), instead of only stalling it until the cycle ends.
    bool     pacing;
    // Free regions are returned to the OS this long after they were freed (0: right after
    // the cycle that freed them; -1 never), and all of them after an aggressive or
    // low-memory GC.Collect.
    int64_t  uncommitDelayMs;
    // Full GC: the least live data, in regions, of a slice planned and moved by one pause
    // worker (each slice leaves the rest of its last destination region unused).
    uint32_t fullSliceRegions;
    // GC overhead limit (OpenJDK Shenandoah: ShenandoahNoProgressThreshold and
    // ShenandoahCriticalFreeThreshold): after this many full GCs in a row without progress, an
    // allocation that fails ends in OutOfMemoryException without another collection. 0: never.
    // A full GC makes progress if it leaves criticalFreePercent of the heap free for the mutator
    // (the free regions above the evacuation reserve), or if the mutator allocated that much
    // since the previous full GC (see Heap::RecordProgress).
    uint32_t noProgressThreshold;
    uint32_t criticalFreePercent;
};

static Config g_config;

// Set when the EE asked for the barrier requirements (GC_GetBarrierRequirements). A runtime
// that does not know about the export never installs the barriers, so the cycles must not
// run concurrently there, whatever the configuration says.
static bool g_barrierRequirementsQueried;

// Statistics (GCShenStats=1). The barrier counters are only updated when enabled.
struct Stats
{
    volatile int64_t cycles;
    volatile int64_t concurrentCycles;   // started as concurrent cycles
    volatile int64_t degeneratedCycles;  // concurrent cycles finished in a pause
    volatile int64_t fullGCs;            // stop-the-world mark-compact collections
    volatile int64_t evacuationOOMs;     // cycles whose evacuation ran out of memory (then a full GC)
    volatile int64_t overheadLimitOOMs;  // allocations failed by the GC overhead limit
    volatile int64_t compactedBytes;     // moved by the full GCs
    volatile int64_t updateRefsPhases;
    volatile int64_t csetRegions;
    volatile int64_t evacuatedBytes;
    volatile int64_t mutatorEvacuations; // objects evacuated by the load reference barrier
    volatile int64_t evacuationRaces;    // copies discarded because another thread won
    volatile int64_t freedRegions;       // dead at marking + cset
    volatile int64_t uncommittedRegions; // free regions returned to the OS
    volatile int64_t precleanedPages;    // dirty pages rescanned during concurrent marking
    volatile int64_t finalMarkPages;     // dirty pages rescanned at final mark
    volatile int64_t concurrentNewObjectBytes; // allocated during marking, traced concurrently
    volatile int64_t finalMarkNewObjectBytes;  // ... traced at final mark
    volatile int64_t allocationStalls;   // allocations that waited for the running cycle
    volatile int64_t pacingDelays;       // allocations delayed by the pacing
    volatile int64_t pacingDelayUs;      // ... in total
    volatile int64_t budgetTriggers;     // concurrent cycles started: the budget was spent
    volatile int64_t regionTriggers;     // ... the free regions ran low
    volatile int64_t adaptiveTriggers;   // ... predicted to run out during a cycle
    volatile int64_t lrbSlowCalls;
    volatile int64_t lrbForwarded;       // slow path calls that returned a forwardee
    volatile int64_t bulkCopies;
    volatile int64_t bulkCopyFixups;     // references fixed by the bulk copy barrier
    volatile int64_t staleRoots;         // roots still referring to from-space at final update refs
    volatile int64_t pauses;
    volatile int64_t totalPauseUs;
    volatile int64_t maxPauseUs;
};

static Stats g_stats;

// The MethodDesc of the frame of the last stale root found at final update refs (for debuggers).
void* volatile g_lastStaleRootMethod;

static void PrintStats()
{
    fprintf(stderr,
        "[shenandoah] cycles: %lld, concurrent: %lld, degenerated: %lld, update-refs phases: %lld, cset regions: %lld, evacuated: %lld KB, freed regions: %lld\n"
        "[shenandoah] full gcs: %lld, evacuation out of memory: %lld, moved by full gcs: %lld KB, gc overhead limit: %lld\n"
        "[shenandoah] triggers: budget %lld, free regions %lld, adaptive %lld, pacing delays: %lld (%lld ms)\n"
        "[shenandoah] objects allocated during marking: %lld KB traced concurrently, %lld KB at final mark\n"
        "[shenandoah] evacuated by the mutator: %lld objects, evacuation races: %lld, dirty pages: %lld precleaned, %lld at final mark, allocation stalls: %lld\n"
        "[shenandoah] lrb slow calls: %lld (forwarded: %lld), bulk copies: %lld (fixed refs: %lld), stale roots: %lld\n"
        "[shenandoah] pauses: %lld, total pause: %lld us, max pause: %lld us, uncommitted regions: %lld\n",
        (long long)g_stats.cycles, (long long)g_stats.concurrentCycles, (long long)g_stats.degeneratedCycles,
        (long long)g_stats.updateRefsPhases, (long long)g_stats.csetRegions,
        (long long)(g_stats.evacuatedBytes / 1024), (long long)g_stats.freedRegions,
        (long long)g_stats.fullGCs, (long long)g_stats.evacuationOOMs, (long long)(g_stats.compactedBytes / 1024), (long long)g_stats.overheadLimitOOMs,
        (long long)g_stats.budgetTriggers, (long long)g_stats.regionTriggers, (long long)g_stats.adaptiveTriggers,
        (long long)g_stats.pacingDelays, (long long)(g_stats.pacingDelayUs / 1000),
        (long long)(g_stats.concurrentNewObjectBytes / 1024), (long long)(g_stats.finalMarkNewObjectBytes / 1024),
        (long long)g_stats.mutatorEvacuations, (long long)g_stats.evacuationRaces,
        (long long)g_stats.precleanedPages, (long long)g_stats.finalMarkPages,
        (long long)g_stats.allocationStalls,
        (long long)g_stats.lrbSlowCalls, (long long)g_stats.lrbForwarded,
        (long long)g_stats.bulkCopies, (long long)g_stats.bulkCopyFixups, (long long)g_stats.staleRoots,
        (long long)g_stats.pauses, (long long)g_stats.totalPauseUs, (long long)g_stats.maxPauseUs,
        (long long)g_stats.uncommittedRegions);
}

// Called from GC_Initialize: the EE asks for the barrier requirements before it calls
// IGCHeap::Initialize.
static void LoadConfig()
{
    // GCShenConcurrentWindow is the knob of an earlier stage: an alias.
    int64_t concurrent = GetConfig("GCShenConcurrent", GetConfig("GCShenConcurrentWindow", -1));
    g_config.concurrent = concurrent != 0;
    g_config.concurrentRequested = concurrent > 0;
    g_config.stwMark = GetConfig("GCShenStwMark", 0) != 0;
    g_config.inducedConcurrent = GetConfig("GCShenInducedConcurrent", 0) != 0;
    g_config.continuous = GetConfig("GCShenContinuous", 0) != 0;
    g_config.phaseDelayMs = (uint32_t)min(max((int64_t)0, GetConfig("GCShenPhaseDelayMs", 0)), (int64_t)1000);
    g_config.garbagePercent = (uint32_t)min((int64_t)100, GetConfig("GCShenGarbagePercent", 25));
    g_config.aggressive = GetConfig("GCShenAggressive", 0) != 0;
    int64_t verifyLevel = GetConfig("GCShenVerify", 0);
    g_config.verify = verifyLevel >= 1;
    g_config.reportStaleRoots = verifyLevel >= 2;
    g_config.stats = GetConfig("GCShenStats", 0) != 0;
    g_config.trace = GetConfig("GCShenTrace", 0) != 0;
    g_config.adaptive = GetConfig("GCShenAdaptive", 1) != 0;
    g_config.fullGC = GetConfig("GCShenFull", 0) != 0;
    g_config.parallelThreads = (uint32_t)min(max((int64_t)0, GetConfig("GCShenParallelThreads", 0)), (int64_t)64);
    g_config.concThreads = (uint32_t)min(max((int64_t)0, GetConfig("GCShenConcThreads", 0)), (int64_t)64);
    g_config.evacOOMStress = (uint32_t)min(max((int64_t)0, GetConfig("GCShenEvacOOMStress", 0)), (int64_t)0x7fffffff);
    g_config.pacing = GetConfig("GCShenPacing", 1) != 0;
    g_config.uncommitDelayMs = GetConfig("GCShenUncommitDelayMs", 5000);
    g_config.fullSliceRegions = (uint32_t)min(max((int64_t)0, GetConfig("GCShenFullSliceRegions", 8)), (int64_t)1 << 20);
    g_config.noProgressThreshold = (uint32_t)min(max((int64_t)0, GetConfig("GCShenNoProgressThreshold", 5)), (int64_t)1000000);
    g_config.criticalFreePercent = (uint32_t)min(max((int64_t)0, GetConfig("GCShenCriticalFreePercent", 1)), (int64_t)100);
    // Megabytes allocated during concurrent marking above which the new objects are marked
    // concurrently (0: always, -1: never).
    int64_t newObjectsMB = GetConfig("GCShenConcNewObjectsMB", 8);
    g_config.newObjectsScanThreshold = (newObjectsMB < 0) ? SIZE_MAX : (size_t)min(newObjectsMB, (int64_t)1 << 20) << 20;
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
const int     MaxNewObjectsRounds = 4;           // see ConcurrentMarkNewObjects
const size_t  StallBudgetFactor = 4;             // see CheckBudget
const uint32_t PacingMaxDelayMs = 10;            // see Pace
const size_t  CardByteShift = 11;

// gc_pause_mode and set_pause_mode_status of the stock GC (gcpriv.h), as GCSettings.LatencyMode
// and the EE know them.
const int PauseBatch = 0;
const int PauseInteractive = 1;
const int PauseLowLatency = 2;
const int PauseSustainedLowLatency = 3;
const int PauseNoGC = 4;
const int SetPauseModeSuccess = 0;
const int SetPauseModeNoGC = 1;
// gc_loh_compaction_mode
const int32_t LohCompactionDefault = 1;
const int32_t LohCompactionOnce = 2;

// States of a no GC region.
const int32_t NoGCNone = 0;
const int32_t NoGCStarting = 1;     // StartNoGCRegion is collecting / checking the free memory
const int32_t NoGCActive = 2;
const int32_t NoGCEnded = 3;        // ended by a cycle: EndNoGCRegion reports how
const size_t  CardBundleByteShift = 21;

static uint8_t* g_heapStart;
static uint8_t* g_heapEnd;
static Region*  g_regions;
static size_t   g_regionCount;
// Mark bitmaps: 1 bit per 8 bytes of the reserved range. They swap roles at final mark.
static uint64_t* g_completeBitmap;               // last finished marking: [start, tams)
static uint64_t* g_markingBitmap;                // marking in progress: [start, markTams)
static volatile uint32_t g_gcState;              // GC_STATE_* (read by the barriers)
// Final mark .. init update refs: the load reference barrier evacuates the cset objects
// that are not forwarded yet.
static volatile bool g_evacuationInProgress;
static MethodTable* g_freeObjectMT;

inline RegionKind KindOf(const Region* r)
{
    return VolatileLoad(&r->kind);
}

// VolatileStore for fields declared volatile.
template <typename T>
inline void VolatileSet(T volatile* p, T value)
{
    VolatileStore(const_cast<T*>(p), value);
}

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
// header and the fields are overwritten with a non-canonical address pattern. Using a
// stale reference (a missed load reference barrier) to read a reference field then faults
// on the first dereference, and a write through a stale reference (which would be lost)
// is detected at final update refs, which checks that every old copy is still intact.
//
// The length of an array or string is kept: a thread that lost the race to evacuate the
// object computes the size of its (discarded) copy from it, possibly after the winner
// poisoned the rest.
//------------------------------------------------------------------------------------------

const uintptr_t PoisonPattern = (uintptr_t)0xBAADF00DBAADF00DULL;

inline uint8_t* PoisonStart(MethodTable* mt, uint8_t* o)
{
    return o + (mt->HasComponentSize() ? 2 : 1) * sizeof(uintptr_t);
}

static void PoisonFromSpaceCopy(uint8_t* o, size_t size, MethodTable* mt)
{
    *(uintptr_t*)(o - ObjHeaderSize) = PoisonPattern;
    for (uint8_t* p = PoisonStart(mt, o); p < o - ObjHeaderSize + size; p += sizeof(uintptr_t))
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
    MethodTable* mt = ObjectMT(Forwardee(o));
    size_t size = ObjectSize(Forwardee(o));
    bool intact = (*(uintptr_t*)(o - ObjHeaderSize) == PoisonPattern);
    for (uint8_t* p = PoisonStart(mt, o); intact && (p < o - ObjHeaderSize + size); p += sizeof(uintptr_t))
    {
        intact = (*(uintptr_t*)p == PoisonPattern);
    }
    if (!intact)
    {
        fprintf(stderr, "[shenandoah] from-space copy %p (to-space %p, MT %p) was modified after its evacuation\n",
            (void*)o, (void*)Forwardee(o), (void*)mt);
        FatalError("Shenandoah GC verify: the mutator wrote to a from-space copy (missed load reference barrier)");
    }
}

//------------------------------------------------------------------------------------------
// Mark bitmaps
//
// The marking bitmap is written by the marking threads (atomically). The complete bitmap is read
// by any thread (object lookups) and, during evacuation, gets the marks of the copies from
// every evacuating thread: those updates are atomic.
//------------------------------------------------------------------------------------------

inline size_t MarkBitIndex(const uint8_t* o)
{
    return (size_t)(o - g_heapStart) >> 3;
}

inline bool IsMarkedIn(const uint64_t* bitmap, const uint8_t* o)
{
    size_t bit = MarkBitIndex(o);
    uint64_t word = __atomic_load_n(&bitmap[bit >> 6], __ATOMIC_RELAXED);
    return (word & ((uint64_t)1 << (bit & 63))) != 0;
}

// Marking bitmap (marking threads). Returns true if the bit was already set.
inline bool TestAndSetMarkIn(uint64_t* bitmap, const uint8_t* o)
{
    size_t bit = MarkBitIndex(o);
    uint64_t mask = (uint64_t)1 << (bit & 63);
    uint64_t* word = &bitmap[bit >> 6];
    if ((__atomic_load_n(word, __ATOMIC_RELAXED) & mask) != 0)
    {
        return true;
    }
    return (__atomic_fetch_or(word, mask, __ATOMIC_RELAXED) & mask) != 0;
}

inline void AtomicSetMark(uint64_t* bitmap, const uint8_t* o)
{
    size_t bit = MarkBitIndex(o);
    __atomic_fetch_or(&bitmap[bit >> 6], (uint64_t)1 << (bit & 63), __ATOMIC_SEQ_CST);
}

inline void AtomicClearMark(uint64_t* bitmap, const uint8_t* o)
{
    size_t bit = MarkBitIndex(o);
    __atomic_fetch_and(&bitmap[bit >> 6], ~((uint64_t)1 << (bit & 63)), __ATOMIC_SEQ_CST);
}

inline uint64_t* RegionBitmap(uint64_t* bitmap, const Region* r)
{
    return &bitmap[((size_t)(r->start - g_heapStart) >> 3) >> 6];
}

const size_t BitmapWordsPerRegion = (RegionSize >> 3) >> 6;

inline void ClearRegionBitmap(uint64_t* bitmap, Region* r)
{
    memset(RegionBitmap(bitmap, r), 0, BitmapWordsPerRegion * sizeof(uint64_t));
}

// Calls fn(o) for every marked object of the region, in address order. Nobody may change
// the marks of the region meanwhile.
template <typename TFn>
inline void ForEachMarkedObject(uint64_t* bitmap, Region* r, TFn fn)
{
    uint64_t* words = RegionBitmap(bitmap, r);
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
static uint8_t* FindPreviousMarked(uint64_t* bitmap, Region* r, uint8_t* p)
{
    uint64_t* words = RegionBitmap(bitmap, r);
    size_t bit = (size_t)(p - r->start) >> 3;
    size_t w = bit >> 6;
    uint64_t bits = __atomic_load_n(&words[w], __ATOMIC_RELAXED) & (~(uint64_t)0 >> (63 - (bit & 63)));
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
        bits = __atomic_load_n(&words[w], __ATOMIC_RELAXED);
    }
}

// Returns the first marked object in [from, limit) (both in the region of 'from', limit at
// most the end of the region), or null.
static uint8_t* FindNextMarked(uint64_t* bitmap, Region* r, uint8_t* from, uint8_t* limit)
{
    uint64_t* words = RegionBitmap(bitmap, r);
    size_t bit = (size_t)(from - r->start) >> 3;
    size_t endBit = (size_t)(limit - r->start + 7) >> 3;
    while (bit < endBit)
    {
        size_t w = bit >> 6;
        uint64_t bits = __atomic_load_n(&words[w], __ATOMIC_RELAXED) & (~(uint64_t)0 << (bit & 63));
        if (bits != 0)
        {
            size_t found = (w << 6) + (size_t)__builtin_ctzll(bits);
            return (found < endBit) ? r->start + (found << 3) : nullptr;
        }
        bit = (w + 1) << 6;
    }
    return nullptr;
}

//------------------------------------------------------------------------------------------
// Reference slots in an address range
//------------------------------------------------------------------------------------------

// Calls fn(slot) for the reference slots of the object 'o' that are in [lo, hi) (lo and
// hi pointer aligned). Like GCDescEnumerateRefSlots, without visiting the other slots of
// large arrays.
template <typename TFn>
static void EnumerateRefSlotsInRange(MethodTable* mt, uint8_t* o, size_t size, uint8_t* lo, uint8_t* hi, TFn fn)
{
    CGCDesc*       map = CGCDesc::GetCGCDescFromMT(mt);
    CGCDescSeries* cur = map->GetHighestSeries();
    ptrdiff_t      cnt = (ptrdiff_t)map->GetNumSeries();

    if (cnt >= 0)
    {
        CGCDescSeries* last = map->GetLowestSeries();
        do
        {
            uint8_t** slot = (uint8_t**)(o + cur->GetSeriesOffset());
            uint8_t** stop = (uint8_t**)((uint8_t*)slot + cur->GetSeriesSize() + size);
            if ((uint8_t*)slot < lo)
                slot = (uint8_t**)lo;
            if ((uint8_t*)stop > hi)
                stop = (uint8_t**)hi;
            for (; slot < stop; slot++)
            {
                fn(slot);
            }
            cur--;
        } while (cur >= last);
    }
    else
    {
        // Repeating pattern (array of value types with references): one pattern per element.
        uint8_t* base = o + cur->startoffset;
        uint8_t* end  = o + size - sizeof(void*);
        size_t stride = 0;
        for (ptrdiff_t i = 0; i > cnt; i--)
        {
            stride += (size_t)(cur->val_serie + i)->nptrs * sizeof(void*) + (size_t)(cur->val_serie + i)->skip;
        }
        if (stride == 0)
        {
            FatalError("Shenandoah GC: invalid repeating GC descriptor");
        }
        uint8_t* element = base;
        if (lo > base)
        {
            element = base + ((size_t)(lo - base) / stride) * stride;
        }
        for (; (element < end) && (element < hi); element += stride)
        {
            uint8_t** slot = (uint8_t**)element;
            for (ptrdiff_t i = 0; i > cnt; i--)
            {
                HALF_SIZE_T skip  = (cur->val_serie + i)->skip;
                HALF_SIZE_T nptrs = (cur->val_serie + i)->nptrs;
                uint8_t**   stop  = slot + nptrs;
                for (; slot < stop; slot++)
                {
                    if (((uint8_t*)slot >= lo) && ((uint8_t*)slot < hi))
                    {
                        fn(slot);
                    }
                }
                slot = (uint8_t**)((uint8_t*)stop + skip);
            }
        }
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

    size_t Count() const { return m_count; }

    // Moves up to count items from the top of this stack to to. Returns the number moved.
    size_t MoveTo(MarkStack& to, size_t count)
    {
        count = min(count, m_count);
        for (size_t i = 0; i < count; i++)
        {
            to.Push(m_items[--m_count]);
        }
        return count;
    }
};

//------------------------------------------------------------------------------------------
// GC worker threads
//
// Run(n, fn) calls fn(worker) on n workers, worker 0 being the calling thread, and returns
// when every call returned. The workers are created at initialization (non-suspendable
// threads, like the server GC's) and wait for work on their own events.
//------------------------------------------------------------------------------------------

class WorkerPool
{
public:
    void Initialize(uint32_t count)
    {
        m_count = 1;
        if (count <= 1)
        {
            return;
        }
        m_startEvents = new (nothrow) GCEvent[count];
        m_args = new (nothrow) ThreadArg[count];
        if ((m_startEvents == nullptr) || (m_args == nullptr) || !m_doneEvent.CreateAutoEventNoThrow(FALSE))
        {
            return;
        }
        for (uint32_t i = 1; i < count; i++)
        {
            m_args[i].pool = this;
            m_args[i].id = i;
            if (!m_startEvents[i].CreateAutoEventNoThrow(FALSE) ||
                !GCToEEInterface::CreateThread(&ThreadStart, &m_args[i], false, ".NET Shenandoah GC worker"))
            {
                break;
            }
            m_count = i + 1;
        }
    }

    uint32_t Count() const { return m_count; }

    template <typename TFn>
    void Run(uint32_t n, TFn& fn)
    {
        n = max((uint32_t)1, min(n, m_count));
        if (n == 1)
        {
            fn(0);
            return;
        }
        m_task = [](void* context, uint32_t worker) { (*(TFn*)context)(worker); };
        m_context = &fn;
        VolatileStore((int32_t*)&m_pending, (int32_t)(n - 1));
        for (uint32_t i = 1; i < n; i++)
        {
            m_startEvents[i].Set();
        }
        fn(0);
        while (VolatileLoad(&m_pending) != 0)
        {
            m_doneEvent.Wait(INFINITE, FALSE);
        }
    }

private:
    struct ThreadArg
    {
        WorkerPool* pool;
        uint32_t id;
    };

    static void ThreadStart(void* arg)
    {
        ThreadArg* a = (ThreadArg*)arg;
        a->pool->ThreadLoop(a->id);
    }

    void ThreadLoop(uint32_t id)
    {
        while (true)
        {
            m_startEvents[id].Wait(INFINITE, FALSE);
            m_task(m_context, id);
            if (Interlocked::Decrement(&m_pending) == 0)
            {
                m_doneEvent.Set();
            }
        }
    }

    uint32_t m_count = 1;
    GCEvent* m_startEvents = nullptr;
    ThreadArg* m_args = nullptr;
    GCEvent m_doneEvent;
    volatile int32_t m_pending = 0;
    void (*m_task)(void*, uint32_t) = nullptr;
    void* m_context = nullptr;
};

//------------------------------------------------------------------------------------------
// The heap
//------------------------------------------------------------------------------------------

enum class CollectReason
{
    Induced,      // GC.Collect
    Budget,       // the allocation budget is spent
    OutOfMemory,  // no region left
    Compact,      // no region left after a regular cycle: full GC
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
    bool IsConcurrentGCInProgress() override { return VolatileLoad(&m_cycleActive) && !VolatileLoad(&m_cycleStw); }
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
    int GetGcLatencyMode() override;
    int SetGcLatencyMode(int newLatencyMode) override;
    int GetLOHCompactionMode() override { return VolatileLoad(&m_lohCompactionMode); }
    void SetLOHCompactionMode(int newLOHCompactionMode) override { VolatileSet(&m_lohCompactionMode, (int32_t)newLOHCompactionMode); }
    bool RegisterForFullGCNotification(uint32_t, uint32_t) override { return false; }
    bool CancelFullGCNotification() override { return false; }
    int WaitForFullGCApproach(int) override { return wait_full_gc_na; }
    int WaitForFullGCComplete(int) override { return wait_full_gc_na; }
    unsigned WhichGeneration(Object* obj) override { return max_generation; }
    int CollectionCount(int generation, int get_bgc_fgc_count) override;
    int StartNoGCRegion(uint64_t totalSize, bool lohSizeKnown, uint64_t lohSize, bool disallowFullBlockingGC) override;
    int EndNoGCRegion() override;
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
    int RefreshMemoryLimit() override;
    enable_no_gc_region_callback_status EnableNoGCRegionCallback(NoGCRegionCallbackFinalizerWorkItem* callback, uint64_t callbackThreshold) override;
    FinalizerWorkItem* GetExtraWorkForFinalization() override
    {
        return Interlocked::ExchangePointer(&m_finalizerWork, (FinalizerWorkItem*)nullptr);
    }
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
    Region* TakeFreeRegion(RegionKind kind, bool useReserve = false);
    size_t FreeRegionCount() const { return (m_maxRegions > m_usedRegionCount) ? m_maxRegions - m_usedRegionCount : 0; }
    Region* TakeHumongousRegions(size_t size, bool useReserve);
    bool CommitRegion(Region* r);
    void FreeRegion(Region* r);
    void ReleaseUnusedRegion(Region* r);
    static void PrepareBitmaps(Region* r);
    bool PublishChunk(Region* r, uint8_t* chunkStart);
    uint8_t* AllocateDirect(Region** allocRegion, RegionKind kind, size_t size, bool useReserve);
    uint8_t* AllocateChunk(gc_alloc_context* acontext, size_t size, bool useReserve);
    uint8_t* TryAllocate(gc_alloc_context* acontext, size_t size, uint32_t flags, bool useReserve);
    void RetireAllocContext(gc_alloc_context* acontext);
    void RetireAllocContexts();
    static void RetireAllocContextCallback(gc_alloc_context* acontext, void* param);
    static void ZeroIfReused(Region* r, uint8_t* start, size_t size);

    // requests
    bool UseControlThread();
    bool EnsureControlThread();
    void CheckBudget();
    void StartPacing(bool start);
    void Pace();
    bool AdaptiveTrigger();
    void RecordCycleStart();
    void RecordCycleEnd(bool measured);
    void HandleAllocationFailure(int attempt);
    void RecordProgress(bool full);
    bool GCOverheadLimitExceeded();
    void CollectInline(CollectReason reason, uint32_t gcReason = UINT32_MAX);
    void RequestFullCycle(bool stw, bool compact, uint32_t gcReason);
    template <typename TCond> void WaitForCycles(TCond cond);
    static void ControlThreadStart(void* arg);
    void ControlThreadLoop();

    // cycle driver
    void RunCycle(bool stw, bool induced, bool full, uint32_t gcReason);
    void FireCycleEndEvents();
    template <typename TFn> void RunPause(TFn fn);
    template <typename TFn> void RunConcurrent(TFn fn);
    void SuspendForPause();
    void ResumeAfterPause();
    bool Checkpoint(size_t& counter);
    void Trace(const char* phase);

    // phases
    void InitMark(bool concurrentMarking);
    bool ConcurrentMark(bool concurrent);
    void FinalMark();
    void CompleteMarking(bool concurrentMarking);
    bool ConcurrentEvacuate(bool concurrent);
    bool ConcurrentCoalesce(bool concurrent);
    void InitUpdateRefs();
    bool ConcurrentUpdateRefs(bool concurrent);
    void FinalUpdateRefs();
    void EndCycle();
    bool ResetMarkingBitmap(bool concurrent);

    // full GC (stop-the-world mark-compact)
    void FullCollect(bool standalone);
    void ResolveForwardedRoots();
    void PlanCompaction();
    void PlanCompactSlice(uint32_t begin, uint32_t end);
    void MoveCompactSlice(uint32_t begin, uint32_t end);
    template <typename TFn> void ParallelForCompactSlices(TFn fn);
    void UpdateReferencesForCompaction();
    void MoveObjects();
    void FinishCompaction();
    static uint8_t* CompactedAddress(uint8_t* o);
    static uint8_t* CompactedAddressOfReference(uint8_t* p, bool interior);
    static void CompactRelocateCallback(Object** ppObject, ScanContext* sc, uint32_t flags);

    // marking
    void MarkObject(uint8_t* o, MarkStack* stack);
    void ScanObject(uint8_t* o, MarkStack* stack);
    bool DrainMarkStack(bool concurrent);
    void MarkWorker(uint32_t worker, bool concurrent);
    void ShareMarkWork(MarkStack& local);
    bool TakeMarkWork(MarkStack& local);
    template <typename TFn> bool ParallelForRegions(bool concurrent, TFn fn);
    template <typename TFn> bool ParallelForRegionsByWorker(bool concurrent, TFn fn);
    template <typename TBefore> bool MarkAndTraceNewObjects(Region* r, uint8_t* from, uint8_t* to, MarkStack* stack, size_t& counter, TBefore before);
    void MarkNewObjects();
    bool ScanDirtyPages(bool concurrent);
    void PrepareNewObjectsScan();
    bool ConcurrentMarkNewObjects(bool concurrent);
    void ScanDirtyPage(Region* r, uint8_t* pageStart, uint8_t* pageEnd);
    void ScanDependentHandles(ScanContext* sc);
    void SetWriteWatch(bool enable);
    void ClearWriteWatchTable();
    void FreeDeadRegions();
    static void PromoteCallback(Object** ppObject, ScanContext* sc, uint32_t flags);

    // evacuation and reference updating
    void SelectCollectionSet();
    uint8_t* EvacuateObject(uint8_t* o);
    bool EnterEvacuation();
    void LeaveEvacuation();
    uint8_t* ResolveAfterEvacuationOOM(uint8_t* o);
    uint8_t* EvacuationAllocate(size_t size);
    Region* TakeEvacuationRegion();
    void CoalesceDeadSpace(Region* r);
    void UpdateRoots(bool countStaleRoots);
    static void RelocateCallback(Object** ppObject, ScanContext* sc, uint32_t flags);
    static void CountStaleRootCallback(Object** ppObject, ScanContext* sc, uint32_t flags);
    static uint8_t* RelocateAddress(uint8_t* p, bool interior);
    static uint8_t* ResolveCsetObject(uint8_t* o);

    // verification and budget
    void VerifyHeap(const char* when);
    void VerifyMarking();
    static void VerifyRootMarkedCallback(Object** ppObject, ScanContext* sc, uint32_t flags);
    void ComputeBudget();

    // object lookups
    uint8_t* FindObjectAtPause(uint8_t* p);
    static uint8_t* FindObjectConcurrent(uint8_t* p);
    template <typename TFn> static void ForEachObjectBelow(Region* r, uint8_t* end, TFn fn);
    template <typename TFn> static void ForEachLiveObject(Region* r, TFn fn);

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
    size_t m_freeHint = 0;
    size_t m_usedRegionCount = 0;
    volatile size_t m_maxRegions = 0;                    // regions that the commit limit allows
    // Free regions only the GC may take: the evacuation always has somewhere to copy to, and
    // a cycle can always reclaim the regions with the most garbage, even when the mutator
    // filled the heap (otherwise every region could end up partly live and none evacuable).
    volatile size_t m_mutatorReserve = 0;
    volatile size_t m_triggerFreeRegions = 0;             // concurrent mode: start a cycle at this many free regions
    volatile size_t m_lastCycleFreedRegions = SIZE_MAX;  // regions the last cycle freed
    volatile size_t m_stallFreeRegions = 0;               // ... and wait for the running one at this many
    // GC overhead limit (see Config::noProgressThreshold): the free regions above the reserve
    // a cycle must leave to make progress, the bytes the mutator must allocate between two full
    // GCs, the full GCs in a row that made no progress, and the allocated bytes at the end of
    // the last full GC (GC thread only).
    volatile size_t m_criticalFreeRegions = 1;
    volatile uint64_t m_criticalAllocatedBytes = 1;
    volatile int32_t m_noProgressFullGCs = 0;
    uint64_t m_allocatedAtLastFullGC = 0;
    uint32_t* m_csetCandidates = nullptr;
    uint32_t* m_nextCompactible = nullptr;       // full GC: index of the next compactible region
    // Full GC: the compactible regions in contiguous index ranges [begin, end) of about the
    // same live size, planned and moved by the pause workers independently.
    struct CompactSlice
    {
        uint32_t begin;
        uint32_t end;
    };
    static const uint32_t MaxCompactSlices = 64;
    CompactSlice m_compactSlices[MaxCompactSlices];
    uint32_t m_compactSliceCount = 0;
    volatile size_t m_allocatedSinceCycle = 0;   // since the last init mark
    uint64_t m_totalAllocatedBytes = 0;

    // evacuation (m_evacLock; the evacuation region's top is bumped with a CAS)
    SpinLock m_evacLock;
    Region* volatile m_evacRegion = nullptr;
    Region** m_evacReserve = nullptr;        // regions reserved at final mark
    size_t m_evacReserveCount = 0;
    size_t m_evacReserveUsed = 0;
    // Out of memory during the evacuation (see EvacuateObject): once set, no object is
    // evacuated any more and the cycle ends with a full GC.
    volatile int32_t m_evacThreads = 0;      // threads copying an object
    volatile int32_t m_evacOOM = 0;
    volatile int64_t m_evacOOMCountdown = 0; // GCShenEvacOOMStress

    // requests (m_requestLock)
    SpinLock m_requestLock;
    volatile bool m_cycleRequested = false;      // the budget asks for a concurrent cycle
    uint64_t m_fullRequested = 0;                // tickets of the requests for a full cycle
    bool m_cycleRunning = false;                 // the control thread took a request (m_requestLock)
    bool m_fullRequestStw = false;               // a pending full cycle request wants a pause
    uint32_t m_fullRequestReason = reason_induced; // gc_reason of the last full cycle request
    // GC events (GCStart_V2 at the first pause of a cycle, GCEnd_V1 at its end)
    uint32_t m_cycleReason = reason_alloc_soh;
    uint32_t m_cycleIndex = 0;
    bool m_startEventPending = false;
    bool m_fullRequestCompact = false;           // a pending full cycle request wants a full GC
    volatile uint64_t m_fullCompleted = 0;       // last ticket served
    volatile bool m_degenerateRequested = false; // finish the running cycle in one pause
    volatile uint64_t m_cyclesCompleted = 0;
    volatile bool m_cycleActive = false;         // init mark .. the end of the cycle

    // control thread
    enum : int32_t { ControlThreadNotStarted, ControlThreadRunning, ControlThreadFailed };
    volatile int32_t m_controlThreadState = ControlThreadNotStarted;
    GCEvent m_controlEvent;
    GCEvent m_cycleDoneEvent;

    // cycle state (owned by the thread that runs the cycle)
    SpinLock m_gcLock;                      // inline cycles
    volatile bool m_gcInProgress = false;   // set by the EE around suspensions
    volatile bool m_inPause = false;        // the EE is suspended and a pause runs
    volatile int32_t m_gcStarted = 0;
    bool m_eeSuspended = false;             // the cycle has the EE suspended
    bool m_degenerated = false;             // the rest of the cycle runs in the current pause
    volatile bool m_cycleStw = false;       // the cycle started as a stop-the-world cycle
    bool m_inducedCycle = false;
    size_t m_allocatedAtNewObjectsScan = 0; // m_allocatedSinceCycle at PrepareNewObjectsScan
    bool m_skipNewObjects = false;          // concurrent marking: objects above markTams are live
    bool m_markingActive = false;           // final mark: IsPromoted reads the marking bitmap
    bool m_resolveForwarded = false;        // full GC after an evacuation: marking resolves forwarded objects
    bool m_inFullGC = false;
    // GCSettings.LargeObjectHeapCompactionMode (gc_loh_compaction_mode of the stock GC):
    // CompactOnce makes the next blocking GC.Collect a full GC (which compacts the regions of
    // the large objects that are not humongous), then goes back to the default.
    volatile int32_t m_lohCompactionMode = LohCompactionDefault;
    // Full GC: the objects pinned by the roots (sorted when planning).
    SpinLock m_pinnedLock;
    uint8_t** m_pinnedObjects = nullptr;
    uint32_t m_pinnedCount = 0;
    uint32_t m_pinnedCapacity = 0;
    bool m_pinnedOverflow = false;          // out of memory for the list: no region with
                                            // pinned objects is compacted
    void RecordPinnedObject(uint8_t* o);
    bool IsPinnedInFullGC(const Region* r, uint8_t* o) const;
    void PlanSelfCompact(Region* r);
    void MoveSelfCompact(Region* r);
    size_t m_fullGCCount = 0;
    bool m_writeWatchEnabled = false;
    bool m_haveCset = false;
    bool m_foundFinalizers = false;
    bool m_enableFinalization = false;      // after the pause
    int64_t m_pauseStart = 0;
    int64_t m_suspendedAt = 0;
    size_t m_pauseCount = 0;
    size_t m_budget = 0;
    // adaptive heuristic: written by the thread that runs the cycles, read by the allocators
    int64_t m_cycleStartTicks = 0;
    uint64_t m_allocatedAtCycleStart = 0;
    double m_avgAllocRate = 0;                   // bytes per second between cycle starts
    double m_avgCycleSeconds = 0;                // concurrent cycles that did not degenerate
    size_t m_cyclesMeasured = 0;
    volatile int64_t m_lastCycleEndTicks = 0;
    volatile size_t m_allocatedAtCycleEnd = 0;   // m_allocatedSinceCycle then
    volatile size_t m_expectedCycleAllocation = 0; // bytes allocated during an average cycle
    volatile uint64_t m_avgCycleMicros = 0;
    volatile uint64_t m_lastCycleMicros = 0;
    // Pacing of the running concurrent cycle (see Pace): when it started, how long it is
    // expected to take, and how many bytes the mutator may allocate until it ends.
    volatile int64_t m_paceStartTicks = 0;
    volatile uint64_t m_paceMicros = 0;
    volatile size_t m_paceAvailable = 0;
    size_t m_liveAfterLastGC = 0;
    size_t m_markedBytes = 0;
    volatile size_t m_gcCount = 0;
    uint64_t m_brickEpoch = 1;
    size_t m_lastGCStartTime = 0;
    size_t m_lastGCDuration = 0;

    // GC.GetGCMemoryInfo: the last cycle of each kind (like last_recorded_gc_info of the stock
    // GC). A cycle started concurrently is a background GC, a stop-the-world one a full
    // blocking GC; there are no ephemeral GCs. Generation 2 is the regular regions, the large
    // object heap the humongous ones.
    struct LastGCInfo
    {
        uint64_t index;
        uint32_t generation;
        bool concurrent;
        bool compaction;
        uint64_t heapSize;
        uint64_t committed;
        uint64_t promoted;
        uint64_t finalizable;
        uint32_t memoryLoad;
        double pausePercentage;
        uint64_t pause100ns[2];           // the first pause, the other ones (100 ns)
        uint64_t genSize[total_generation_count][2];   // before, after
    };
    LastGCInfo m_lastFullBlockingGC = {};
    LastGCInfo m_lastBackgroundGC = {};
    SpinLock m_gcInfoLock;
    uint64_t m_cyclePause100ns[2] = {};
    uint32_t m_cyclePauses = 0;
    uint64_t m_cycleGenSizeBefore[total_generation_count] = {};
    int64_t m_lastCycleEndForPauseTicks = 0;
    size_t m_hardLimit = 0;
    uint64_t m_physicalMemory = 0;
    bool m_physicalRestricted = false;           // a container limit
    void SetCommitLimit(size_t hardLimit);
    template <typename TFn> int RunWhenNoCycle(TFn fn);
    void HeapSizesByGeneration(uint64_t* sizes);
    void UncommitFreeRegions(bool all);
    // Aggressive or low-memory GC.Collect calls, and the last count served: a cycle that
    // starts after such a call returns every free region to the OS when it ends.
    volatile int32_t m_uncommitRequests = 0;
    // GCSettings.LatencyMode (PauseBatch: the cycles run in a single pause).
    volatile int32_t m_latencyMode = PauseInteractive;
    // GC.TryStartNoGCRegion. While a region is active (or starting) the allocation budget
    // starts no cycle; allocating past the budget of the region (small objects or large
    // ones, as in the stock GC), or any cycle (an induced one, an allocation failure), ends
    // it. A registered callback withholds part of the budgets: reaching what is left
    // schedules the callback on the finalizer thread and gives the withheld part back.
    SpinLock m_noGCLock;
    volatile int32_t m_noGCState = NoGCNone;
    int32_t m_noGCEndStatus = 0;             // NoGCEnded: what EndNoGCRegion returns
    int32_t m_noGCSavedLatencyMode = PauseInteractive;
    uint64_t m_noGCStart[2] = {};           // small, large object bytes allocated at the start
    uint64_t m_noGCBudget[2] = {};          // bytes the region allows
    volatile uint64_t m_noGCLimit[2] = {};   // the budgets minus what the callback withholds
    NoGCRegionCallbackFinalizerWorkItem* m_noGCCallback = nullptr;
    volatile uint64_t m_totalUohAllocatedBytes = 0;
    FinalizerWorkItem* volatile m_finalizerWork = nullptr;
    void NoGCAllocated(uint64_t* allocated);
    bool CheckNoGCRegion();
    void EndNoGCRegionForCycle(uint32_t gcReason);
    void EndNoGCRegionLocked(int32_t endStatus);
    void ScheduleFinalizerWork(FinalizerWorkItem* work);
    uint64_t NoGCAvailableBytes();
    int ActivateNoGCRegion(const uint64_t* budget, uint64_t needed);
    bool NoGCRegionHoldsCycles()
    {
        int32_t state = VolatileLoad(&m_noGCState);
        return (state == NoGCStarting) || (state == NoGCActive);
    }
    int32_t m_uncommitServed = 0;
    int32_t m_cycleUncommitRequests = 0;
    void RecordGCInfo(bool concurrent);
    int64_t m_totalPauseDuration = 0;
    int64_t m_qpf = 1;
    size_t m_staleRoots = 0;
    MarkStack m_markStack;                  // also the shared pool of the marking workers
    SpinLock m_markLock;                    // m_markStack while the workers mark
    volatile size_t m_sharedMarkCount = 0;  // m_markStack count, read without the lock
    volatile int32_t m_activeMarkers = 0;
    volatile int32_t m_markAborted = 0;
    MarkStack* m_workerStacks = nullptr;    // per worker
    WorkerPool m_workers;
    uint32_t m_pauseThreads = 1;            // workers in the pauses
    uint32_t m_concThreads = 1;             // workers in the concurrent phases
    FinalizeQueue m_finalizeQueue;
    GCEvent m_waitForGCEvent;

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

// The physical memory and the heap hard limit, as the stock GC computes them (gc.cpp:
// compute_hard_limit, compute_memory_settings): GCHeapHardLimit, else the sum of the limits
// per object heap (the small and large object ones required), else the same as percentages
// of the memory, else GCHeapHardLimitPercent, else in a container 75% of its memory (at
// least 20 MB). The object heaps of Shenandoah share their regions: only the sum counts.
// False if the settings are invalid.
static bool ComputeMemoryLimits(uint64_t* physical, bool* restricted, size_t* hardLimit)
{
    *restricted = false;
    *physical = GCConfig::GetGCTotalPhysicalMemory();
    if (*physical == 0)
    {
        *physical = GCToOSInterface::GetPhysicalMemoryLimit(restricted);
    }
    size_t limit = (size_t)GCConfig::GetGCHeapHardLimit();
    size_t soh = (size_t)GCConfig::GetGCHeapHardLimitSOH();
    size_t loh = (size_t)GCConfig::GetGCHeapHardLimitLOH();
    size_t poh = (size_t)GCConfig::GetGCHeapHardLimitPOH();
    if ((soh != 0) || (loh != 0) || (poh != 0))
    {
        if ((soh == 0) || (loh == 0))
        {
            return false;
        }
        limit = soh + loh + poh;
    }
    else
    {
        uint64_t sohPercent = GCConfig::GetGCHeapHardLimitSOHPercent();
        uint64_t lohPercent = GCConfig::GetGCHeapHardLimitLOHPercent();
        uint64_t pohPercent = GCConfig::GetGCHeapHardLimitPOHPercent();
        if ((sohPercent != 0) || (lohPercent != 0) || (pohPercent != 0))
        {
            if ((sohPercent == 0) || (sohPercent >= 100) || (lohPercent == 0) || (lohPercent >= 100) ||
                (pohPercent >= 100) || (sohPercent + lohPercent + pohPercent >= 100))
            {
                return false;
            }
            limit = (size_t)(*physical * sohPercent / 100) + (size_t)(*physical * lohPercent / 100) +
                    (size_t)(*physical * pohPercent / 100);
        }
    }
    if (limit == 0)
    {
        uint64_t percent = GCConfig::GetGCHeapHardLimitPercent();
        if ((percent > 0) && (percent < 100))
        {
            limit = (size_t)(*physical * percent / 100);
        }
    }
    if ((limit == 0) && *restricted)
    {
        limit = (size_t)max((uint64_t)20 * 1024 * 1024, *physical * 75 / 100);
    }
    *hardLimit = limit;
    return true;
}

// Runs fn when no cycle runs or is requested (a request made before: by the budget, an
// allocation failure, GC.Collect), and returns its result. A cycle may start right after.
template <typename TFn>
int Heap::RunWhenNoCycle(TFn fn)
{
    while (true)
    {
        uint64_t completed = VolatileLoad(&m_cyclesCompleted);
        if (UseControlThread())
        {
            SpinLockHolder holder(&m_requestLock);
            if (!m_cycleRunning && !m_cycleRequested && (m_fullRequested == m_fullCompleted))
            {
                return fn();
            }
        }
        else
        {
            // Inline cycles run under the GC lock.
            SpinLockHolder holder(&m_gcLock, /* allowSuspension */ true);
            return fn();
        }
        WaitForCycles([&]() { return VolatileLoad(&m_cyclesCompleted) != completed; });
    }
}

// The limits that follow from the hard limit (heap lock held, or initialization).
void Heap::SetCommitLimit(size_t hardLimit)
{
    m_hardLimit = hardLimit;
    m_commitLimit = (hardLimit != 0) ? hardLimit : (size_t)m_physicalMemory;
    m_commitLimit = max(m_commitLimit, 4 * RegionSize);
    size_t maxRegions = min(g_regionCount, m_commitLimit / RegionSize);
    VolatileSet(&m_mutatorReserve, min(max((size_t)3, maxRegions / 20), maxRegions / 4));
    VolatileSet(&m_triggerFreeRegions, m_mutatorReserve + maxRegions / 4);
    VolatileSet(&m_stallFreeRegions, m_mutatorReserve + max((size_t)1, maxRegions / 16));
    VolatileSet(&m_criticalFreeRegions, max((size_t)1, maxRegions * g_config.criticalFreePercent / 100));
    VolatileSet(&m_criticalAllocatedBytes, max((uint64_t)1, (uint64_t)maxRegions * RegionSize / 100 * g_config.criticalFreePercent));
    VolatileSet(&m_maxRegions, maxRegions);
}

// GC.RefreshMemoryLimit: the hard limit again from the settings (AppContext.SetData can
// change them) and the memory of the container. Between cycles (a cycle sizes its evacuation
// with the limits); a limit below the committed memory is refused, as in the stock GC.
int Heap::RefreshMemoryLimit()
{
    if (GCConfig::GetGCTotalPhysicalMemory() != 0)
    {
        return refresh_success;
    }
    GCConfig::RefreshHeapHardLimitSettings();
    return RunWhenNoCycle([&]()
    {
        uint64_t physical;
        bool restricted;
        size_t hardLimit;
        if (!ComputeMemoryLimits(&physical, &restricted, &hardLimit))
        {
            return (int)refresh_hard_limit_invalid;
        }
        SpinLockHolder holder(&m_heapLock);
        if ((hardLimit != 0) && (hardLimit < m_committedBytes))
        {
            return (int)refresh_hard_limit_too_low;
        }
        m_physicalMemory = physical;
        m_physicalRestricted = restricted;
        SetCommitLimit(hardLimit);
        return (int)refresh_success;
    });
}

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

    if (g_config.concurrent && !g_barrierRequirementsQueried)
    {
        // The runtime did not ask for the barrier requirements: it has no load reference
        // barrier, so every cycle has to complete in one pause.
        g_config.concurrent = false;
        if (g_config.concurrentRequested)
        {
            GCToEEInterface::LogErrorToHost("Shenandoah GC: the runtime does not support load reference barriers, GCShenConcurrent is ignored");
        }
    }

    // As the stock GC: the batch latency mode without concurrent collections.
    m_latencyMode = g_config.concurrent ? PauseInteractive : PauseBatch;

    // Reserve the heap range.
    size_t hardLimit;
    if (!ComputeMemoryLimits(&m_physicalMemory, &m_physicalRestricted, &hardLimit))
    {
        GCToEEInterface::LogErrorToHost("Shenandoah GC: invalid heap hard limit settings");
        return E_FAIL;
    }
    uint64_t physical = m_physicalMemory;
    size_t reserve = (size_t)GCConfig::GetGCRegionRange();
    if (reserve == 0)
    {
        reserve = (size_t)min(max(physical * 2, (uint64_t)16 << 30), (uint64_t)256 << 30);
    }
    reserve = (reserve + RegionSize - 1) & ~(RegionSize - 1);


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
        r->markTams = r->start;
        r->newObjectsTop = r->start;
        r->newObjectsScanned = r->start;
        r->updateWatermark = r->start;
        r->kind = RegionKind::Free;
    }

    // Mark bitmaps: reserved for the whole range, committed with the regions.
    size_t bitmapSize = reserve >> 6;
    g_completeBitmap = (uint64_t*)GCToOSInterface::VirtualReserve(bitmapSize, GCToOSInterface::GetPageSize(), 0);
    g_markingBitmap = (uint64_t*)GCToOSInterface::VirtualReserve(bitmapSize, GCToOSInterface::GetPageSize(), 0);
    if ((g_completeBitmap == nullptr) || (g_markingBitmap == nullptr))
    {
        return E_OUTOFMEMORY;
    }

    SetCommitLimit(hardLimit);

    m_evacReserve = new (nothrow) Region*[g_regionCount];
    m_csetCandidates = new (nothrow) uint32_t[g_regionCount];
    m_nextCompactible = new (nothrow) uint32_t[g_regionCount];
    if ((m_evacReserve == nullptr) || (m_csetCandidates == nullptr) || (m_nextCompactible == nullptr))
    {
        return E_OUTOFMEMORY;
    }

    if (g_config.concurrent)
    {
        // Software write watch table (one byte per 4 KB page), written by the write barriers
        // during concurrent marking. They write it for any heap address, so it covers the
        // whole reserved range; its pages only get memory when they are written.
        size_t tableSize = SoftwareWriteWatch::GetTableByteSize(g_heapStart, g_heapEnd);
        uint8_t* table = (uint8_t*)GCToOSInterface::VirtualReserve(tableSize, GCToOSInterface::GetPageSize(), 0);
        if ((table == nullptr) || !GCToOSInterface::VirtualCommit(table, tableSize))
        {
            return E_OUTOFMEMORY;
        }
        SoftwareWriteWatch::InitializeUntranslatedTable(table, g_heapStart);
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

    if (!m_waitForGCEvent.CreateManualEventNoThrow(TRUE) || !m_controlEvent.CreateAutoEventNoThrow(FALSE) ||
        !m_cycleDoneEvent.CreateManualEventNoThrow(FALSE))
    {
        return E_FAIL;
    }

    if (!m_finalizeQueue.Initialize())
    {
        return E_OUTOFMEMORY;
    }

    // GC worker threads.
    uint32_t processors = max((uint32_t)1, GCToEEInterface::GetCurrentProcessCpuCount());
    uint32_t pauseThreads = (g_config.parallelThreads != 0) ? g_config.parallelThreads : min(processors, (uint32_t)8);
    uint32_t concThreads = (g_config.concThreads != 0) ? g_config.concThreads : max((uint32_t)1, pauseThreads / 4);
    m_workers.Initialize(max(pauseThreads, concThreads));
    m_pauseThreads = min(pauseThreads, m_workers.Count());
    m_concThreads = min(concThreads, m_workers.Count());
    m_workerStacks = new (nothrow) MarkStack[m_workers.Count()];
    if (m_workerStacks == nullptr)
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
    if (!GCToOSInterface::VirtualCommit(RegionBitmap(g_completeBitmap, r), BitmapWordsPerRegion * sizeof(uint64_t)) ||
        !GCToOSInterface::VirtualCommit(RegionBitmap(g_markingBitmap, r), BitmapWordsPerRegion * sizeof(uint64_t)))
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
    r->bitmapsDirty = false;
    m_committedBytes += RegionSize;
    return true;
}

static void InitRegionForUse(Region* r, RegionKind kind, uint8_t* top)
{
    r->top = top;
    r->tams = r->start;
    r->markTams = r->start;
    r->newObjectsTop = r->start;
    r->newObjectsScanned = r->start;
    r->updateWatermark = r->start;
    r->liveBytes = 0;
    r->humongousCount = 0;
    r->inCset = false;
    r->pinnedThisCycle = false;
    r->isAllocRegion = false;
    r->isEvacRegion = false;
    r->needsCoalesce = false;
    r->needsUpdate = false;
    r->chunkCount = 0;
    r->bricksEpoch = 0;
    // Last: a concurrent reader that sees the new kind sees the fields above (x64 keeps
    // stores in order; VolatileStore keeps the compiler from moving them after it).
    VolatileStore(&r->kind, kind);
}

// A region taken from the free list must have clean bitmaps: its old marks would describe
// objects that no longer exist. Heap lock held (or pause).
void Heap::PrepareBitmaps(Region* r)
{
    if (r->bitmapsDirty)
    {
        ClearRegionBitmap(g_completeBitmap, r);
        ClearRegionBitmap(g_markingBitmap, r);
        r->bitmapsDirty = false;
    }
}

// Heap lock held.
Region* Heap::TakeFreeRegion(RegionKind kind, bool useReserve)
{
    if (!useReserve && (FreeRegionCount() <= m_mutatorReserve))
    {
        // The last free regions are kept for the evacuation (see m_mutatorReserve).
        return nullptr;
    }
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
        PrepareBitmaps(r);
        InitRegionForUse(r, kind, r->start);
        m_usedRegionCount++;
        return r;
    }
    return nullptr;
}

// Heap lock held. Returns the first region of a run large enough for the object.
Region* Heap::TakeHumongousRegions(size_t size, bool useReserve)
{
    size_t count = (size + RegionSize - 1) >> RegionShift;
    if (FreeRegionCount() < count + (useReserve ? 0 : m_mutatorReserve))
    {
        return nullptr;
    }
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
            for (size_t j = runStart + 1; j <= i; j++)
            {
                PrepareBitmaps(&g_regions[j]);
                InitRegionForUse(&g_regions[j], RegionKind::HumongousCont, g_regions[j].start);
            }
            Region* first = &g_regions[runStart];
            PrepareBitmaps(first);
            InitRegionForUse(first, RegionKind::HumongousStart, first->start + size);
            first->humongousCount = (uint32_t)count;
            m_usedRegionCount += count;
            return first;
        }
    }
    return nullptr;
}

// Pause only. The bitmaps are cleared when the region is taken again (or by the
// concurrent reset).
void Heap::FreeRegion(Region* r)
{
    assert(r->kind != RegionKind::Free);
    InitRegionForUse(r, RegionKind::Free, r->start);
    r->everUsed = true;
    r->bitmapsDirty = true;
    r->freedTicks = m_pauseStart;
    m_usedRegionCount--;
    g_stats.freedRegions++;
    size_t index = (size_t)(r - g_regions);
    if (index < m_freeHint)
    {
        m_freeHint = index;
    }
}

// Pause only: returns an evacuation reserve region that received no object.
void Heap::ReleaseUnusedRegion(Region* r)
{
    InitRegionForUse(r, RegionKind::Free, r->start);
    r->freedTicks = m_pauseStart;
    m_usedRegionCount--;
    size_t index = (size_t)(r - g_regions);
    if (index < m_freeHint)
    {
        m_freeHint = index;
    }
}

// Returns free regions to the OS: all of them, or those freed at least uncommitDelayMs ago.
// Not during a cycle (the concurrent reset clears the bitmaps of free regions); the mutators
// may take free regions meanwhile, so each region is checked and decommitted under the heap
// lock. Memory committed again later reads as zero (everUsed false, clean bitmaps).
void Heap::UncommitFreeRegions(bool all)
{
    if (!all && (g_config.uncommitDelayMs < 0))
    {
        return;
    }
    int64_t freedBefore = INT64_MAX;
    if (!all)
    {
        int64_t now = GCToOSInterface::QueryPerformanceCounter();
        freedBefore = now - g_config.uncommitDelayMs * GCToOSInterface::QueryPerformanceFrequency() / 1000;
    }
    size_t count = 0;
    uint8_t* writeWatch = g_config.concurrent ? SoftwareWriteWatch::GetTable() : nullptr;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((KindOf(r) != RegionKind::Free) || !r->committed || (r->freedTicks > freedBefore))
        {
            continue;
        }
        SpinLockHolder holder(&m_heapLock);
        if ((r->kind != RegionKind::Free) || !r->committed)
        {
            continue;
        }
        GCToOSInterface::VirtualDecommit(r->start, RegionSize);
        GCToOSInterface::VirtualDecommit(RegionBitmap(g_completeBitmap, r), BitmapWordsPerRegion * sizeof(uint64_t));
        GCToOSInterface::VirtualDecommit(RegionBitmap(g_markingBitmap, r), BitmapWordsPerRegion * sizeof(uint64_t));
        if (writeWatch != nullptr)
        {
            memset(&writeWatch[(size_t)r->start >> SOFTWARE_WRITE_WATCH_AddressToTableByteIndexShift], 0,
                   RegionSize >> SOFTWARE_WRITE_WATCH_AddressToTableByteIndexShift);
        }
        r->committed = false;
        r->everUsed = false;
        r->bitmapsDirty = false;
        m_committedBytes -= RegionSize;
        count++;
    }
    if (count != 0)
    {
        g_stats.uncommittedRegions += count;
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

// Pause only: makes every allocation context parseable (the allocation regions stay: their
// objects end at top, and new allocations start there).
void Heap::RetireAllocContexts()
{
    GCToEEInterface::GcEnumAllocContexts(&RetireAllocContextCallback, this);
}

// Heap lock held. Carves 'size' bytes from the allocation region (taking a new one if
// needed). Returns the object pointer.
uint8_t* Heap::AllocateDirect(Region** allocRegion, RegionKind kind, size_t size, bool useReserve)
{
    Region* r = *allocRegion;
    if ((r == nullptr) || ((size_t)(RegionEnd(r) - r->top) < size) || (r->chunkCount == MaxChunksPerRegion))
    {
        if (r != nullptr)
        {
            r->isAllocRegion = false;
        }
        *allocRegion = nullptr;
        r = TakeFreeRegion(kind, useReserve);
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
uint8_t* Heap::AllocateChunk(gc_alloc_context* acontext, size_t size, bool useReserve)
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
        r = TakeFreeRegion(RegionKind::Regular, useReserve);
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

uint8_t* Heap::TryAllocate(gc_alloc_context* acontext, size_t size, uint32_t flags, bool useReserve)
{
    uint8_t* obj = nullptr;
    Region* zeroRegion = nullptr;
    uint8_t* zeroStart = nullptr;
    size_t zeroSize = 0;
    size_t accounted = 0;
    bool uoh = false;            // counts against the large object budget of a no GC region

    {
        SpinLockHolder holder(&m_heapLock);

        if (size >= HumongousThreshold)
        {
            Region* r = TakeHumongousRegions(size, useReserve);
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
                uoh = true;
            }
        }
        else if ((flags & GC_ALLOC_PINNED_OBJECT_HEAP) != 0)
        {
            obj = AllocateDirect(&m_pinnedRegion, RegionKind::Pinned, size, useReserve);
            if (obj != nullptr)
            {
                zeroRegion = m_pinnedRegion;
                zeroStart = obj - ObjHeaderSize;
                zeroSize = size;
                acontext->alloc_bytes_uoh += (int64_t)size;
                accounted = size;
                uoh = true;
            }
        }
        else if (((flags & GC_ALLOC_LARGE_OBJECT_HEAP) != 0) || (size >= DirectAllocThreshold))
        {
            obj = AllocateDirect(&m_mutatorRegion, RegionKind::Regular, size, useReserve);
            if (obj != nullptr)
            {
                zeroRegion = m_mutatorRegion;
                zeroStart = obj - ObjHeaderSize;
                zeroSize = size;
                uoh = (flags & GC_ALLOC_LARGE_OBJECT_HEAP) != 0;
                if (uoh)
                    acontext->alloc_bytes_uoh += (int64_t)size;
                else
                    acontext->alloc_bytes += (int64_t)size;
                accounted = size;
            }
        }
        else
        {
            RetireAllocContext(acontext);
            obj = AllocateChunk(acontext, size, useReserve);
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
    if (uoh)
    {
        Interlocked::ExchangeAdd64((int64_t*)&m_totalUohAllocatedBytes, (int64_t)accounted);
    }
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

    // A thread whose only safepoints are its allocations (a loop of large allocations: no
    // call returns, no fully interruptible code) lets a pending suspension proceed here, as in
    // the allocation locks of the stock GC (WaitLongerNoInstru). Otherwise the pause of a
    // cycle waits until the thread calls out of managed code (seconds in GC tests).
    if (VolatileLoad(&g_fSuspensionPending) > 0)
    {
        if (GCToEEInterface::EnablePreemptiveGC())
        {
            GCToEEInterface::DisablePreemptiveGC();
        }
    }

    // Start a cycle when the budget is spent (or wait for the running one).
    CheckBudget();

    uint8_t* obj = TryAllocate(acontext, size, flags, /* useReserve */ false);
    for (int attempt = 0; (obj == nullptr) && (attempt < 3); attempt++)
    {
        if (GCOverheadLimitExceeded())
        {
            break;
        }
        // Out of regions: let a cycle free some and retry. The first retry follows a regular
        // cycle, the next ones a full GC; the last one may take the regions kept for the
        // evacuation (a cycle that has no room to evacuate ends with a full GC, which
        // compacts in place).
        HandleAllocationFailure(attempt);
        obj = TryAllocate(acontext, size, flags, /* useReserve */ attempt == 2);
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

// Calls fn(o, size) for each object of [start, end) of a non-free, non-humongous-
// continuation region ('end' is an object boundary: a top value). Safe while other threads
// allocate above 'end'.
template <typename TFn>
void Heap::ForEachObjectBelow(Region* r, uint8_t* end, TFn fn)
{
    if (r->kind == RegionKind::HumongousStart)
    {
        if (end > r->start)
        {
            uint8_t* o = r->start + ObjHeaderSize;
            fn(o, ObjectSize(o));
        }
        return;
    }
    uint8_t* last = end + ObjHeaderSize;
    for (uint8_t* o = r->start + ObjHeaderSize; o < last; )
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

// Pause only: calls fn(o, size) for each live object of a non-free, non-humongous-
// continuation region: the marked objects below tams, and every object above it (except
// the free objects).
template <typename TFn>
void Heap::ForEachLiveObject(Region* r, TFn fn)
{
    if (r->kind == RegionKind::HumongousStart)
    {
        uint8_t* o = r->start + ObjHeaderSize;
        if ((r->tams == r->start) || IsMarkedIn(g_completeBitmap, o))
        {
            fn(o, ObjectSize(o));
        }
        return;
    }
    uint8_t* tamsObject = r->tams + ObjHeaderSize;
    ForEachMarkedObject(g_completeBitmap, r, [&](uint8_t* o)
    {
        if (o < tamsObject)
        {
            fn(o, ObjectSizeMaybeForwarded(o));
        }
    });
    uint8_t* end = r->top + ObjHeaderSize;
    for (uint8_t* o = tamsObject; o < end; )
    {
        if (RawMT(o) == nullptr)
        {
            FatalError("Shenandoah GC: heap is not parseable (null MethodTable)");
        }
        size_t size = ObjectSizeMaybeForwarded(o);
        if (ObjectMT(o) != g_freeObjectMT)
        {
            fn(o, size);
        }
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
//  - Below tams the region has mark bits in the complete bitmap (objects that survived the
//    last marking, or were evacuated into it); the rest of [start, tams) are dead or free
//    objects.
//  - Above tams every object was allocated in a chunk recorded in chunkStarts, and the
//    objects of a chunk are contiguous from its start. An object that a thread can see
//    (it holds an interior pointer to it) is fully visible, and so are the objects
//    before it in its chunk (x64 total store order; they were allocated before it by
//    the same thread).
uint8_t* Heap::FindObjectConcurrent(uint8_t* p)
{
    Region* r = RegionOf(p);
    RegionKind kind = KindOf(r);
    while (kind == RegionKind::HumongousCont)
    {
        r--;
        kind = KindOf(r);
    }
    if (kind == RegionKind::Free)
    {
        return nullptr;
    }
    if (kind == RegionKind::HumongousStart)
    {
        uint8_t* o = r->start + ObjHeaderSize;
        return ((p >= o) && (p < o + ObjectSize(o))) ? o : nullptr;
    }

    if (p < r->tams + ObjHeaderSize)
    {
        uint8_t* o = FindPreviousMarked(g_completeBitmap, r, p);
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
        // Like the stock GC, which finds frozen (read-only) segments as well: the VM's
        // object validation (checked builds) expects frozen objects to be heap pointers.
        return IsInFrozenSegment((Object*)object);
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

// During final mark: marked by the marking in progress. Otherwise: alive at the last
// finished marking, or allocated since.
bool Heap::IsPromoted(Object* object)
{
    uint8_t* o = (uint8_t*)object;
    if (!InHeap(o))
    {
        return true;
    }
    if (m_markingActive)
    {
        if (m_resolveForwarded && RegionOf(o)->inCset && IsForwarded(o))
        {
            o = Forwardee(o);
        }
        return IsMarkedIn(g_markingBitmap, o);
    }
    Region* r = RegionOf(o);
    return (o >= r->tams + ObjHeaderSize) || IsMarkedIn(g_completeBitmap, o);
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
    uintptr_t mtWord = VolatileLoad((uintptr_t*)o);
    if ((mtWord & ForwardedBit) != 0)
    {
        if (g_config.stats)
            Interlocked::Increment(&g_stats.lrbForwarded);
        return (Object*)(mtWord & ~(uintptr_t)3);
    }
    if (VolatileLoad(&g_evacuationInProgress))
    {
        // The collector did not copy this object yet: the mutator copies it itself, so
        // that it never uses (or writes to) the from-space copy.
        Interlocked::Increment(&g_stats.mutatorEvacuations);
        return (Object*)g_heap->EvacuateObject(o);
    }
    if (g_heap->m_inFullGC)
    {
        // Full GC after an evacuation that ran out of memory (the VM reads handles through
        // the barrier while the stacks are scanned): the objects that were not evacuated
        // stay where they are.
        return obj;
    }
    // Every live object of the cset is evacuated by init update refs: the mutator reached a
    // dead object, the heap is corrupt.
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
    // A heap destination may be stored to by other threads meanwhile (and updated by the
    // GC): compare-and-swap. The stack or native memory belongs to this thread.
    bool heapDest = InHeap(dest);
    GCDescEnumerateRefSlots(mt, o, size, [&](uint8_t** slot)
    {
        if (((uint8_t*)slot >= s) && ((uint8_t*)slot < s + len))
        {
            Object** d = (Object**)((uint8_t*)dest + ((uint8_t*)slot - s));
            Object* value = VolatileLoadWithoutBarrier(d);
            if (value != nullptr)
            {
                Object* resolved = LoadReferenceBarrierSlow(value);
                if (resolved != value)
                {
                    if (heapDest)
                        Interlocked::CompareExchangePointer(d, resolved, value);
                    else
                        *d = resolved;
                    if (g_config.stats)
                        Interlocked::Increment(&g_stats.bulkCopyFixups);
                }
            }
        }
    });
}

//------------------------------------------------------------------------------------------
// Requests
//
// Without the concurrent mode (or when the control thread cannot be created) the thread
// that needs a cycle runs it in a single pause. In the concurrent mode the control thread
// runs every cycle: the allocation budget asks for a concurrent cycle without waiting;
// GC.Collect and allocation failures ask for a full cycle and wait for it, first making
// the running cycle finish in a pause ("degenerate").
//------------------------------------------------------------------------------------------

HRESULT Heap::GarbageCollect(int generation, bool low_memory_p, int mode)
{
    // GC.Collect(..., compacting: true), GCCollectionMode.Aggressive and low memory: a full
    // GC, which also compacts the regions that are not worth evacuating.
    bool compact = low_memory_p || ((mode & (collection_compacting | collection_aggressive)) != 0);
    if ((VolatileLoad(&m_lohCompactionMode) == LohCompactionOnce) && ((mode & collection_non_blocking) == 0))
    {
        compact = true;
    }
    uint32_t gcReason = low_memory_p ? reason_lowmemory : (compact ? reason_induced_compacting : reason_induced);
    if (low_memory_p || ((mode & collection_aggressive) != 0))
    {
        // Returns every free region to the OS at the end of the cycle.
        Interlocked::Increment(&m_uncommitRequests);
    }
    if (!UseControlThread())
    {
        CollectInline(compact ? CollectReason::Compact : CollectReason::Induced, gcReason);
        return S_OK;
    }
    RequestFullCycle(/* stw */ compact || !g_config.inducedConcurrent, compact, gcReason);
    return S_OK;
}

//------------------------------------------------------------------------------------------
// Latency modes and no GC regions
//------------------------------------------------------------------------------------------

int Heap::GetGcLatencyMode()
{
    int32_t state = VolatileLoad(&m_noGCState);
    return ((state == NoGCStarting) || (state == NoGCActive)) ? PauseNoGC : VolatileLoad(&m_latencyMode);
}

// As the stock workstation GC: low latency is accepted, sustained low latency only with the
// concurrent mode, and no mode changes during a no GC region. Batch makes the cycles run in a
// single pause; the low latency modes run them as the interactive mode does (concurrently).
int Heap::SetGcLatencyMode(int newLatencyMode)
{
    SpinLockHolder holder(&m_noGCLock);
    int32_t state = m_noGCState;
    if ((state == NoGCStarting) || (state == NoGCActive))
    {
        return SetPauseModeNoGC;
    }
    if ((newLatencyMode == PauseSustainedLowLatency) && !g_config.concurrent)
    {
        return SetPauseModeSuccess;
    }
    if ((newLatencyMode >= PauseBatch) && (newLatencyMode <= PauseSustainedLowLatency))
    {
        VolatileSet(&m_latencyMode, (int32_t)newLatencyMode);
    }
    return SetPauseModeSuccess;
}

// The small and large object bytes allocated so far.
void Heap::NoGCAllocated(uint64_t* allocated)
{
    // The total is added to first (TryAllocate): read it last, so it is not below the large.
    uint64_t large = VolatileLoad(&m_totalUohAllocatedBytes);
    uint64_t total = VolatileLoad(&m_totalAllocatedBytes);
    allocated[0] = total - large;
    allocated[1] = large;
}

// The free memory a no GC region can allocate in: the free regions except the evacuation
// reserve (a region not committed yet counts: the commit limit is in m_maxRegions).
uint64_t Heap::NoGCAvailableBytes()
{
    SpinLockHolder holder(&m_heapLock);
    size_t free = FreeRegionCount();
    return (free > m_mutatorReserve) ? (uint64_t)(free - m_mutatorReserve) * RegionSize : 0;
}

int Heap::StartNoGCRegion(uint64_t totalSize, bool lohSizeKnown, uint64_t lohSize, bool disallowFullBlockingGC)
{
    // The budgets, as in the stock GC: without the large object size, each of them is the
    // total; 5% more for the allocation contexts.
    uint64_t budget[2];
    budget[0] = lohSizeKnown ? totalSize - lohSize : totalSize;
    budget[1] = lohSizeKnown ? lohSize : totalSize;
    // The memory needed: a large object can take twice its size (a humongous one of just over
    // half a region gets a whole region; one below that ends regions with a gap), and the
    // regions of the allocations in progress may be nearly full.
    const uint64_t maxBytes = (uint64_t)m_maxRegions * RegionSize;
    if ((budget[0] > maxBytes) || (budget[1] > maxBytes))
    {
        return start_no_gc_too_large;
    }
    budget[0] += budget[0] / 20;
    budget[1] += budget[1] / 20;
    uint64_t needed = budget[0] + 2 * budget[1] + 2 * RegionSize;
    if (needed > maxBytes)
    {
        return start_no_gc_too_large;
    }

    {
        SpinLockHolder holder(&m_noGCLock);
        if ((m_noGCState == NoGCStarting) || (m_noGCState == NoGCActive))
        {
            return start_no_gc_in_progress;
        }
        m_noGCSavedLatencyMode = m_latencyMode;
        m_noGCCallback = nullptr;
        // From now on the allocation budget starts no cycle.
        VolatileSet(&m_noGCState, NoGCStarting);
    }

    if (!disallowFullBlockingGC)
    {
        // A full cycle in a pause first, as the stock GC does a full blocking GC.
        if (!UseControlThread())
        {
            CollectInline(CollectReason::Induced, reason_induced);
        }
        else
        {
            RequestFullCycle(/* stw */ true, /* compact */ false, reason_induced);
        }
    }

    // The region becomes active when no cycle runs or is requested: a cycle that starts
    // later ends it. Otherwise only the memory left free by the cycles so far counts.
    return RunWhenNoCycle([&]() { return ActivateNoGCRegion(budget, needed); });
}

// StartNoGCRegion, when no cycle runs: the region becomes active if the free memory is enough.
int Heap::ActivateNoGCRegion(const uint64_t* budget, uint64_t needed)
{
    SpinLockHolder holder(&m_noGCLock);
    assert(m_noGCState == NoGCStarting);
    if (NoGCAvailableBytes() < needed)
    {
        VolatileSet(&m_noGCState, NoGCNone);
        return start_no_gc_no_memory;
    }
    NoGCAllocated(m_noGCStart);
    for (int i = 0; i < 2; i++)
    {
        m_noGCBudget[i] = budget[i];
        VolatileSet(&m_noGCLimit[i], budget[i]);
    }
    VolatileSet(&m_noGCState, NoGCActive);
    return start_no_gc_success;
}

// m_noGCLock held. Ends the region (the callback, if any, is scheduled as abandoned: the
// finalizer thread then only frees it).
void Heap::EndNoGCRegionLocked(int32_t endStatus)
{
    VolatileSet(&m_latencyMode, m_noGCSavedLatencyMode);
    if (m_noGCCallback != nullptr)
    {
        m_noGCCallback->abandoned = true;
        m_noGCCallback->scheduled = true;
        ScheduleFinalizerWork(m_noGCCallback);
        m_noGCCallback = nullptr;
    }
    m_noGCEndStatus = endStatus;
    VolatileSet(&m_noGCState, (endStatus == end_no_gc_success) ? NoGCNone : NoGCEnded);
}

int Heap::EndNoGCRegion()
{
    SpinLockHolder holder(&m_noGCLock);
    int32_t state = m_noGCState;
    if (state == NoGCEnded)
    {
        VolatileSet(&m_noGCState, NoGCNone);
        return m_noGCEndStatus;
    }
    if (state != NoGCActive)
    {
        return end_no_gc_not_in_progress;
    }
    EndNoGCRegionLocked(end_no_gc_success);
    return end_no_gc_success;
}

// The callback runs on the finalizer thread once the region has allocated callbackThreshold
// bytes (the stock GC: the part of the two budgets above it is withheld, in proportion to
// them; when one of them runs out the callback is scheduled and the withheld bytes come back).
enable_no_gc_region_callback_status Heap::EnableNoGCRegionCallback(NoGCRegionCallbackFinalizerWorkItem* callback, uint64_t callbackThreshold)
{
    SpinLockHolder holder(&m_noGCLock);
    if (m_noGCState != NoGCActive)
    {
        return not_started;
    }
    if (m_noGCCallback != nullptr)
    {
        return already_registered;
    }
    uint64_t total = m_noGCBudget[0] + m_noGCBudget[1];
    if (total < callbackThreshold)
    {
        return insufficient_budget;
    }
    uint64_t withheldTotal = total - callbackThreshold;
    uint64_t withheld[2];
    withheld[0] = max((uint64_t)((double)m_noGCBudget[0] / (double)total * (double)withheldTotal), (uint64_t)1);
    withheld[1] = (uint64_t)((double)m_noGCBudget[1] / (double)total * (double)withheldTotal);
    uint64_t allocated[2];
    NoGCAllocated(allocated);
    for (int i = 0; i < 2; i++)
    {
        uint64_t used = allocated[i] - m_noGCStart[i];
        uint64_t left = (m_noGCLimit[i] > used) ? m_noGCLimit[i] - used : 0;
        if (left <= withheld[i])
        {
            return insufficient_budget;
        }
    }
    for (int i = 0; i < 2; i++)
    {
        VolatileSet(&m_noGCLimit[i], m_noGCLimit[i] - withheld[i]);
    }
    m_noGCCallback = callback;
    return succeed;
}

// CheckBudget, while a no GC region is starting or active (or ended): true if the budget is
// not to start a cycle. A region whose budget ran out schedules its callback or ends.
bool Heap::CheckNoGCRegion()
{
    int32_t state = VolatileLoad(&m_noGCState);
    if (state == NoGCStarting)
    {
        return true;
    }
    if (state != NoGCActive)
    {
        return false;
    }
    uint64_t allocated[2];
    NoGCAllocated(allocated);
    if ((allocated[0] - m_noGCStart[0] < VolatileLoad(&m_noGCLimit[0])) &&
        (allocated[1] - m_noGCStart[1] < VolatileLoad(&m_noGCLimit[1])))
    {
        return true;
    }
    SpinLockHolder holder(&m_noGCLock);
    if (m_noGCState != NoGCActive)
    {
        return m_noGCState == NoGCStarting;
    }
    NoGCAllocated(allocated);
    if ((allocated[0] - m_noGCStart[0] < m_noGCLimit[0]) && (allocated[1] - m_noGCStart[1] < m_noGCLimit[1]))
    {
        return true;
    }
    if ((m_noGCCallback != nullptr) && ((m_noGCLimit[0] != m_noGCBudget[0]) || (m_noGCLimit[1] != m_noGCBudget[1])))
    {
        // The callback threshold: the withheld budget comes back.
        VolatileSet(&m_noGCLimit[0], m_noGCBudget[0]);
        VolatileSet(&m_noGCLimit[1], m_noGCBudget[1]);
        m_noGCCallback->abandoned = false;
        m_noGCCallback->scheduled = true;
        ScheduleFinalizerWork(m_noGCCallback);
        m_noGCCallback = nullptr;
        if ((allocated[0] - m_noGCStart[0] < m_noGCLimit[0]) && (allocated[1] - m_noGCStart[1] < m_noGCLimit[1]))
        {
            return true;
        }
    }
    // Allocated more than the region allows: it ends, and the budget may start a cycle.
    EndNoGCRegionLocked(end_no_gc_alloc_exceeded);
    return false;
}

// When a cycle starts: it ends an active no GC region.
void Heap::EndNoGCRegionForCycle(uint32_t gcReason)
{
    if (VolatileLoad(&m_noGCState) != NoGCActive)
    {
        return;
    }
    SpinLockHolder holder(&m_noGCLock);
    if (m_noGCState != NoGCActive)
    {
        return;
    }
    bool induced = (gcReason == reason_induced) || (gcReason == reason_induced_noforce) ||
                   (gcReason == reason_induced_compacting) || (gcReason == reason_induced_aggressive) ||
                   (gcReason == reason_lowmemory) || (gcReason == reason_lowmemory_blocking) ||
                   (gcReason == reason_lowmemory_host) || (gcReason == reason_lowmemory_host_blocking);
    EndNoGCRegionLocked(induced ? end_no_gc_induced : end_no_gc_alloc_exceeded);
}

// Work for the finalizer thread (GetExtraWorkForFinalization).
void Heap::ScheduleFinalizerWork(FinalizerWorkItem* work)
{
    FinalizerWorkItem* prev;
    do
    {
        prev = VolatileLoad(&m_finalizerWork);
        work->next = prev;
    }
    while (Interlocked::CompareExchangePointer(&m_finalizerWork, work, prev) != prev);
    if (prev == nullptr)
    {
        GCToEEInterface::EnableFinalization(true);
    }
}

uint32_t Heap::WaitUntilGCComplete(bool bConsiderGCStart)
{
    if (m_gcInProgress || (bConsiderGCStart && VolatileLoad(&m_gcStarted)))
    {
        m_waitForGCEvent.Wait(INFINITE, FALSE);
    }
    return NOERROR;
}

bool Heap::UseControlThread()
{
    return g_config.concurrent && EnsureControlThread();
}

bool Heap::EnsureControlThread()
{
    int32_t state = VolatileLoad(&m_controlThreadState);
    if (state != ControlThreadNotStarted)
    {
        return state == ControlThreadRunning;
    }
    SpinLockHolder holder(&m_gcLock, /* allowSuspension */ true);
    if (m_controlThreadState == ControlThreadNotStarted)
    {
        bool created = GCToEEInterface::CreateThread(&ControlThreadStart, this, false, ".NET Shenandoah GC");
        if (!created)
        {
            GCToEEInterface::LogErrorToHost("Shenandoah GC: cannot create the control thread, every cycle runs in a single pause");
        }
        VolatileSet(&m_controlThreadState, created ? (int32_t)ControlThreadRunning : (int32_t)ControlThreadFailed);
    }
    return m_controlThreadState == ControlThreadRunning;
}

// Alloc, before it takes a new chunk or region.
void Heap::CheckBudget()
{
    if ((VolatileLoad(&m_noGCState) != NoGCNone) && CheckNoGCRegion())
    {
        // A no GC region is starting or has budget left.
        return;
    }
    bool budgetSpent = VolatileLoad(&m_allocatedSinceCycle) >= m_budget;
    if (!g_config.concurrent)
    {
        if (budgetSpent)
        {
            CollectInline(CollectReason::Budget);
        }
        return;
    }
    // Read before m_cycleActive (the control thread clears it before it counts the cycle as
    // completed): a stall below waits for the end of the cycle found active, not for the
    // end of a next one that nobody may request (pacing can wait in between).
    uint64_t completed = VolatileLoad(&m_cyclesCompleted);
    // A concurrent cycle also starts when the free regions run low: it has to finish (and
    // free its cset) before the mutator reaches the reserve.
    bool lowOnRegions = FreeRegionCount() <= m_triggerFreeRegions;
    bool early = false;
    if (!budgetSpent && !lowOnRegions)
    {
        if (VolatileLoad(&m_cycleActive) || VolatileLoad(&m_cycleRequested) || !AdaptiveTrigger())
        {
            return;
        }
        early = true;
    }
    if (!UseControlThread())
    {
        if (budgetSpent)
        {
            CollectInline(CollectReason::Budget);
        }
        return;
    }
    if (!VolatileLoad(&m_cycleActive))
    {
        if (!VolatileLoad(&m_cycleRequested))
        {
            VolatileSet(&m_cycleRequested, true);
            Interlocked::Increment(early ? &g_stats.adaptiveTriggers :
                                   (budgetSpent ? &g_stats.budgetTriggers : &g_stats.regionTriggers));
            m_controlEvent.Set();
        }
        return;
    }
    if (g_config.pacing && !VolatileLoad(&m_cycleStw))
    {
        Pace();
    }
    // The mutator allocated several budgets since the running cycle started (the collector
    // does not keep up: bound the growth of the heap), or is about to reach the evacuation
    // reserve: wait for the cycle to end (the cycle itself never waits for the mutator to
    // allocate). One budget is not enough: a cycle commonly lasts longer than it takes to
    // allocate the size of the live data, and the mutator would then wait for most cycles.
    // A stall for the free regions only when cycles free regions: when the last one freed
    // almost none (the garbage is in regions that cannot be evacuated, e.g. with pinned
    // objects), waiting for the running one would only slow the mutator down to a crawl;
    // the mutator then allocates down to the reserve, and the allocation failure runs a
    // full GC (or ends in OutOfMemoryException).
    bool overspent = VolatileLoad(&m_allocatedSinceCycle) / StallBudgetFactor >= m_budget;
    bool lowOnRegionsForStall = (FreeRegionCount() <= m_stallFreeRegions) &&
                                (VolatileLoad(&m_lastCycleFreedRegions) >= max((size_t)2, m_maxRegions / 256));
    if (!overspent && !lowOnRegionsForStall)
    {
        return;
    }
    Interlocked::Increment(&g_stats.allocationStalls);
    if (g_config.trace)
    {
        fprintf(stderr, "[shenandoah] cycle %zu: allocation stall (%zu MB allocated, budget %zu MB, %zu free regions, %zu MB live at the last marking)\n",
            (size_t)m_gcCount + 1, (size_t)(VolatileLoad(&m_allocatedSinceCycle) >> 20), m_budget >> 20, FreeRegionCount(),
            (size_t)(m_liveAfterLastGC >> 20));
    }
    WaitForCycles([&]() { return VolatileLoad(&m_cyclesCompleted) != completed; });
}

// A pause of a concurrent cycle (init mark, final mark): the bytes the mutator may allocate
// until the cycle ends without a stall (see CheckBudget): StallBudgetFactor budgets, or what
// it allocated since init mark plus the free regions above the stall threshold if fewer
// (final mark frees the regions found dead, which adds to them). At init mark also the start
// of the cycle and its expected duration: the average or the last one, whichever is longer
// (the cycles get longer while the heap grows), plus 25%.
void Heap::StartPacing(bool start)
{
    if (start)
    {
        VolatileSet(&m_paceStartTicks, GCToOSInterface::QueryPerformanceCounter());
        uint64_t expected = max(VolatileLoad(&m_avgCycleMicros), VolatileLoad(&m_lastCycleMicros));
        VolatileSet(&m_paceMicros, expected + expected / 4);
    }
    size_t free = FreeRegionCount();
    size_t regions = (free > m_stallFreeRegions) ? free - m_stallFreeRegions : 0;
    size_t available = VolatileLoad(&m_allocatedSinceCycle) + regions * RegionSize;
    VolatileSet(&m_paceAvailable, min(available, StallBudgetFactor * m_budget));
    if (g_config.trace)
    {
        fprintf(stderr, "[shenandoah] cycle %zu: pacing %zu MB over %llu ms (%zu MB allocated)\n",
            (size_t)m_gcCount + 1, (size_t)(VolatileLoad(&m_paceAvailable) >> 20),
            (unsigned long long)(VolatileLoad(&m_paceMicros) / 1000), (size_t)(VolatileLoad(&m_allocatedSinceCycle) >> 20));
    }
}

// The mutator, when it takes a new chunk during a concurrent cycle: it may allocate 10% of
// the bytes available for the cycle at once, 90% in proportion to the expected progress of
// the cycle (the time since it started over its expected duration T) and the rest after
// that, ever more slowly (the cycle takes longer than expected: it is unknown how long):
//
//     allowed(t) = 0.1 + 0.8 t/T                  for t <= T
//                  1 - 0.1 exp(-2 (t - T) / T)     for t > T
//
// A thread ahead of that waits for the cycle to catch up (in preemptive mode, at most
// PacingMaxDelayMs, less if the cycle ends meanwhile), then allocates anyway: the stall in
// CheckBudget bounds the heap when the collector really falls behind.
void Heap::Pace()
{
    uint64_t duration = VolatileLoad(&m_paceMicros);
    size_t available = VolatileLoad(&m_paceAvailable);
    if ((duration == 0) || (available == 0))
    {
        // No concurrent cycle measured yet.
        return;
    }
    double used = (double)VolatileLoad(&m_allocatedSinceCycle) / (double)available;
    // The time at which allowed(t) reaches used.
    double dueMicros;
    if (used <= 0.9)
    {
        dueMicros = (used - 0.1) / 0.8 * (double)duration;
    }
    else if (used < 1.0)
    {
        dueMicros = (double)duration * (1.0 + 0.5 * log(0.1 / (1.0 - used)));
    }
    else
    {
        dueMicros = 1e18;
    }
    int64_t now = GCToOSInterface::QueryPerformanceCounter();
    double elapsedMicros = (double)(now - VolatileLoad(&m_paceStartTicks)) * 1000000.0 / (double)m_qpf;
    double delayMicros = dueMicros - elapsedMicros;
    if (delayMicros < 1000.0)
    {
        return;
    }
    uint32_t delayMs = (uint32_t)min(delayMicros / 1000.0, (double)PacingMaxDelayMs);
    Interlocked::Increment(&g_stats.pacingDelays);
    bool toggled = GCToEEInterface::EnablePreemptiveGC();
    m_cycleDoneEvent.Wait(delayMs, FALSE);
    if (toggled)
    {
        GCToEEInterface::DisablePreemptiveGC();
    }
    int64_t waited = GCToOSInterface::QueryPerformanceCounter() - now;
    Interlocked::ExchangeAdd64(&g_stats.pacingDelayUs, (int64_t)((double)waited * 1000000.0 / (double)m_qpf));
}

// Concurrent mode, no cycle running: true if the mutator is expected to spend the rest of
// the budget, or of the free regions (except the evacuation reserve), before a cycle started
// now could finish. The expected allocation is the larger of the average rate and the rate
// since the last cycle (a spike), times the average cycle duration, plus a margin.
bool Heap::AdaptiveTrigger()
{
    if (!g_config.adaptive || (m_cyclesMeasured == 0))
    {
        return false;
    }
    size_t allocated = VolatileLoad(&m_allocatedSinceCycle);
    size_t budgetLeft = (m_budget > allocated) ? m_budget - allocated : 0;
    size_t freeRegions = FreeRegionCount();
    size_t regionsLeft = ((freeRegions > m_mutatorReserve) ? freeRegions - m_mutatorReserve : 0) * RegionSize;
    size_t available = min(budgetLeft, regionsLeft);

    size_t expected = VolatileLoad(&m_expectedCycleAllocation);
    int64_t since = GCToOSInterface::QueryPerformanceCounter() - VolatileLoad(&m_lastCycleEndTicks);
    uint64_t cycleMicros = VolatileLoad(&m_avgCycleMicros);
    if (since > 0)
    {
        // Bytes per microsecond since the last cycle, times the cycle duration.
        double micros = (double)since * 1000000.0 / (double)m_qpf;
        if (micros >= 1000.0)
        {
            size_t sinceEnd = allocated - min(allocated, VolatileLoad(&m_allocatedAtCycleEnd));
            expected = max(expected, (size_t)((double)sinceEnd / micros * (double)cycleMicros));
        }
    }
    // 25% for the variation of the cycle duration, and 5% of the budget for allocation spikes.
    size_t margin = expected / 4 + m_budget / 20;
    return available <= expected + margin;
}

// The thread that runs the cycles, when a cycle starts: the allocation rate since the last one.
void Heap::RecordCycleStart()
{
    int64_t now = GCToOSInterface::QueryPerformanceCounter();
    uint64_t allocated = VolatileLoad(&m_totalAllocatedBytes);
    if ((m_cycleStartTicks != 0) && (now > m_cycleStartTicks))
    {
        double seconds = (double)(now - m_cycleStartTicks) / (double)m_qpf;
        double rate = (double)(allocated - m_allocatedAtCycleStart) / seconds;
        m_avgAllocRate = (m_avgAllocRate == 0) ? rate : 0.7 * m_avgAllocRate + 0.3 * rate;
    }
    m_cycleStartTicks = now;
    m_allocatedAtCycleStart = allocated;
}

// When a cycle ends. Only the concurrent cycles that did not degenerate give the duration a
// cycle needs to run concurrently.
void Heap::RecordCycleEnd(bool measured)
{
    int64_t now = GCToOSInterface::QueryPerformanceCounter();
    if (measured && (now > m_cycleStartTicks))
    {
        double seconds = (double)(now - m_cycleStartTicks) / (double)m_qpf;
        m_avgCycleSeconds = (m_cyclesMeasured == 0) ? seconds : 0.7 * m_avgCycleSeconds + 0.3 * seconds;
        m_cyclesMeasured++;
        VolatileSet(&m_avgCycleMicros, (uint64_t)(m_avgCycleSeconds * 1000000.0));
        VolatileSet(&m_lastCycleMicros, (uint64_t)(seconds * 1000000.0));
        VolatileSet(&m_expectedCycleAllocation, (size_t)(m_avgAllocRate * m_avgCycleSeconds));
    }
    VolatileSet(&m_allocatedAtCycleEnd, VolatileLoad(&m_allocatedSinceCycle));
    VolatileSet(&m_lastCycleEndTicks, now);
}

void Heap::HandleAllocationFailure(int attempt)
{
    if (!UseControlThread())
    {
        // A cycle in a single pause, then full GCs. They may find that another thread
        // collected meanwhile.
        CollectInline((attempt == 0) ? CollectReason::OutOfMemory : CollectReason::Compact);
        return;
    }
    // Read before m_cycleActive, as in CheckBudget.
    uint64_t completed = VolatileLoad(&m_cyclesCompleted);
    if ((attempt == 0) && VolatileLoad(&m_cycleActive))
    {
        // The running cycle frees its cset at its end: finish it in a pause, then retry.
        VolatileSet(&m_degenerateRequested, true);
        WaitForCycles([&]() { return VolatileLoad(&m_cyclesCompleted) != completed; });
        return;
    }
    RequestFullCycle(/* stw */ true, /* compact */ attempt != 0, reason_oos_soh);
}

// The end of a cycle: did the program make progress (see Config::noProgressThreshold)? Any
// cycle that left the mutator criticalFreePercent of the heap in free regions above the
// reserve ends a run of full GCs without progress. A full GC that did not continues the run,
// unless the mutator allocated as much since the previous full GC.
//
// OpenJDK requires the free space (ShenandoahMetricsSnapshot::is_good_progress), in bytes of
// the mutator's free set. Here a free region is 4 MB and the reserve at least 3 of them: in a
// small heap (64 MB: 16 regions, 3 reserved) whose live data fills the regions left after a
// full GC, no cycle leaves a whole region above the reserve, yet the mutator keeps going on the
// space that the cycles free in the regions in use (LrbSmoke, memory-pressure). What it
// allocated between two full GCs tells that program (several MB in 64 MB) from one that
// thrashes (GCSimulator: at most 0.15% of 10 GB between the last full GCs before the OOM).
void Heap::RecordProgress(bool full)
{
    size_t free = FreeRegionCount();
    size_t reserve = VolatileLoad(&m_mutatorReserve);
    size_t available = (free > reserve) ? free - reserve : 0;
    bool progress = (available >= VolatileLoad(&m_criticalFreeRegions));
    if (full)
    {
        uint64_t allocated = VolatileLoad(&m_totalAllocatedBytes);
        uint64_t allocatedSince = allocated - m_allocatedAtLastFullGC;
        m_allocatedAtLastFullGC = allocated;
        progress = progress || (allocatedSince >= VolatileLoad(&m_criticalAllocatedBytes));
        if (!progress)
        {
            int32_t count = VolatileLoad(&m_noProgressFullGCs) + 1;
            VolatileSet(&m_noProgressFullGCs, count);
            if (g_config.trace)
            {
                fprintf(stderr, "[shenandoah] cycle %zu: full gc without progress (%zu regions free above the reserve, %zu needed; %llu KB allocated since the last full gc, %llu needed; %d in a row)\n",
                    (size_t)m_gcCount, available, (size_t)VolatileLoad(&m_criticalFreeRegions),
                    (unsigned long long)(allocatedSince >> 10), (unsigned long long)(VolatileLoad(&m_criticalAllocatedBytes) >> 10), count);
            }
        }
    }
    if (progress)
    {
        VolatileSet(&m_noProgressFullGCs, (int32_t)0);
    }
}

// An allocation that failed: true if it must end in OutOfMemoryException without another
// collection (the GC overhead limit). The heap stays full until something frees memory, but a
// failed allocation does not start a cycle: each failure takes back one of the full GCs
// without progress, so that the next one runs a full GC, which ends the run if the program
// freed memory meanwhile (e.g. it caught the exception and dropped its data).
bool Heap::GCOverheadLimitExceeded()
{
    int32_t threshold = (int32_t)g_config.noProgressThreshold;
    if (threshold == 0)
    {
        return false;
    }
    int32_t count = VolatileLoad(&m_noProgressFullGCs);
    if ((count < threshold) || (Interlocked::CompareExchange(&m_noProgressFullGCs, threshold - 1, count) != count))
    {
        return false;
    }
    Interlocked::Increment(&g_stats.overheadLimitOOMs);
    if (g_config.trace)
    {
        fprintf(stderr, "[shenandoah] allocation failed: %d full GCs in a row without progress (GC overhead limit)\n", count);
    }
    return true;
}

// Runs a full cycle in a single pause on the calling thread. gcReason: the gc_reason of the
// GC events (by default from reason).
void Heap::CollectInline(CollectReason reason, uint32_t gcReason)
{
    if (gcReason == UINT32_MAX)
    {
        gcReason = (reason == CollectReason::Induced) ? reason_induced :
                   ((reason == CollectReason::Budget) ? reason_alloc_soh : reason_oos_soh);
    }
    size_t gcCountBefore = VolatileLoad(&m_gcCount);
    size_t fullGCCountBefore = VolatileLoad(&m_fullGCCount);

    SpinLockHolder holder(&m_gcLock, /* allowSuspension */ true);

    if (((reason == CollectReason::Budget) || (reason == CollectReason::OutOfMemory)) &&
        (VolatileLoad(&m_gcCount) != gcCountBefore))
    {
        // Another thread collected meanwhile.
        return;
    }
    if ((reason == CollectReason::Compact) && (VolatileLoad(&m_fullGCCount) != fullGCCountBefore))
    {
        // Another thread ran a full GC meanwhile.
        return;
    }
    bool full = (reason == CollectReason::Compact) || g_config.fullGC;
    RunCycle(/* stw */ true, reason == CollectReason::Induced, full, gcReason);
    VolatileSet(&m_cyclesCompleted, m_cyclesCompleted + 1);
}

// Asks the control thread for a full cycle that starts after this call, and waits for it.
void Heap::RequestFullCycle(bool stw, bool compact, uint32_t gcReason)
{
    uint64_t ticket;
    {
        SpinLockHolder holder(&m_requestLock);
        ticket = ++m_fullRequested;
        m_fullRequestReason = gcReason;
        if (compact)
        {
            m_fullRequestCompact = true;
        }
        if (stw)
        {
            m_fullRequestStw = true;
            // Finish the running cycle quickly.
            VolatileSet(&m_degenerateRequested, true);
        }
    }
    m_controlEvent.Set();
    WaitForCycles([&]() { return VolatileLoad(&m_fullCompleted) >= ticket; });
}

// Waits in preemptive mode (the cycle suspends the EE) until cond() holds.
template <typename TCond>
void Heap::WaitForCycles(TCond cond)
{
    if (cond())
    {
        return;
    }
    bool toggled = GCToEEInterface::EnablePreemptiveGC();
    while (!cond())
    {
        // The event is reset when a cycle starts: the timeout covers a wake-up lost
        // between the check and the wait.
        m_cycleDoneEvent.Wait(10, FALSE);
    }
    if (toggled)
    {
        GCToEEInterface::DisablePreemptiveGC();
    }
}

void Heap::ControlThreadStart(void* arg)
{
    ((Heap*)arg)->ControlThreadLoop();
}

void Heap::ControlThreadLoop()
{
    while (true)
    {
        // Wakes up every second to return the regions freed long ago to the OS.
        uint32_t status = m_controlEvent.Wait(g_config.continuous ? 1 : 1000, FALSE);
        if ((status != WAIT_OBJECT_0) && !g_config.continuous)
        {
            UncommitFreeRegions(/* all */ false);
            continue;
        }
        while (true)
        {
            uint64_t target;
            bool stw;
            bool full;
            bool induced;
            uint32_t gcReason;
            {
                SpinLockHolder holder(&m_requestLock);
                target = m_fullRequested;
                stw = m_fullRequestStw;
                full = m_fullRequestCompact || g_config.fullGC;
                induced = (target != m_fullCompleted);
                gcReason = induced ? m_fullRequestReason : reason_alloc_soh;
                // The continuous mode (a test setting) waits while a no GC region starts or is
                // active; requested cycles run (and end the region).
                bool continuous = g_config.continuous && !NoGCRegionHoldsCycles();
                if (!induced && !m_cycleRequested && !continuous)
                {
                    break;
                }
                m_cycleRunning = true;
                m_fullRequestStw = false;
                m_fullRequestCompact = false;
                VolatileSet(&m_cycleRequested, false);
                VolatileSet(&m_degenerateRequested, false);
            }

            // The marking of this cycle starts after every request up to 'target'. The batch
            // latency mode runs every cycle in a pause.
            RunCycle(stw || full || (VolatileLoad(&m_latencyMode) == PauseBatch), induced, full, gcReason);

            {
                SpinLockHolder holder(&m_requestLock);
                m_cycleRunning = false;
                VolatileSet(&m_fullCompleted, target);
                VolatileSet(&m_cyclesCompleted, m_cyclesCompleted + 1);
            }
            m_cycleDoneEvent.Set();

            if (g_config.continuous)
            {
                break;
            }
        }
    }
}

//------------------------------------------------------------------------------------------
// Cycle driver
//------------------------------------------------------------------------------------------

void Heap::RunCycle(bool stw, bool induced, bool full, uint32_t gcReason)
{
    m_cycleReason = gcReason;
    m_cycleIndex = (uint32_t)(VolatileLoad(&m_gcCount) + 1);
    m_startEventPending = true;
    FIRE_EVENT(GCTriggered, gcReason);
    m_cycleDoneEvent.Reset();
    VolatileSet(&m_cycleStw, stw);
    m_degenerated = stw;
    m_inducedCycle = induced;
    m_haveCset = false;
    g_stats.cycles++;
    int64_t freedAtStart = VolatileLoad(&g_stats.freedRegions);
    int64_t fullGCsAtStart = g_stats.fullGCs;
    if (!stw)
    {
        g_stats.concurrentCycles++;
    }
    Trace(full ? "start (full gc)" : (stw ? "start (stop-the-world)" : "start (concurrent)"));
    RecordCycleStart();
    m_cyclePause100ns[0] = 0;
    m_cyclePause100ns[1] = 0;
    m_cyclePauses = 0;
    HeapSizesByGeneration(m_cycleGenSizeBefore);
    m_cycleUncommitRequests = VolatileLoad(&m_uncommitRequests);
    EndNoGCRegionForCycle(gcReason);

    if (full)
    {
        RunPause([&]() { FullCollect(/* standalone */ true); });
    }
    else if (!stw && !g_config.stwMark)
    {
        RunPause([&]() { InitMark(/* concurrentMarking */ true); });
        RunConcurrent([&](bool concurrent) { return ConcurrentMark(concurrent); });
        // Much allocated during marking: mark it concurrently rather than in the final mark
        // pause. The mutator allocates meanwhile: a few rounds shorten what is left.
        m_allocatedAtNewObjectsScan = 0;
        for (int round = 0; (round < MaxNewObjectsRounds) && !m_eeSuspended &&
            (VolatileLoad(&m_allocatedSinceCycle) - m_allocatedAtNewObjectsScan >= g_config.newObjectsScanThreshold); round++)
        {
            RunPause([&]() { PrepareNewObjectsScan(); });
            RunConcurrent([&](bool concurrent) { return ConcurrentMarkNewObjects(concurrent); });
        }
        RunPause([&]() { FinalMark(); });
    }
    else
    {
        RunPause([&]() { InitMark(/* concurrentMarking */ false); FinalMark(); });
    }

    if (m_haveCset)
    {
        RunConcurrent([&](bool concurrent) { return ConcurrentEvacuate(concurrent); });
        if (!VolatileLoad(&m_evacOOM))
        {
            RunConcurrent([&](bool concurrent) { return ConcurrentCoalesce(concurrent); });
        }
        // The load reference barrier may have run out of memory until this pause.
        RunPause([&]()
        {
            if (VolatileLoad(&m_evacOOM))
                FullCollect(/* standalone */ false);
            else
                InitUpdateRefs();
        });
        if (m_haveCset)
        {
            RunConcurrent([&](bool concurrent) { return ConcurrentUpdateRefs(concurrent); });
            RunPause([&]() { FinalUpdateRefs(); });
        }
    }
    else if (!full)
    {
        RunConcurrent([&](bool concurrent) { return ConcurrentCoalesce(concurrent); });
    }
    RunConcurrent([&](bool concurrent) { return ResetMarkingBitmap(concurrent); });

    if (m_degenerated && !stw)
    {
        g_stats.degeneratedCycles++;
    }
    RecordCycleEnd(/* measured */ !stw && !m_degenerated);
    FireCycleEndEvents();
    if (m_eeSuspended)
    {
        ResumeAfterPause();
    }
    // After a cycle requested by an aggressive GC.Collect: the free regions now include
    // what it freed. Before the cycle counts as completed, so the caller sees the memory
    // returned.
    bool uncommitAll = (m_cycleUncommitRequests != m_uncommitServed);
    m_uncommitServed = m_cycleUncommitRequests;
    UncommitFreeRegions(uncommitAll);
    RecordGCInfo(/* concurrent */ !stw);
    VolatileSet(&m_lastCycleFreedRegions, (size_t)(VolatileLoad(&g_stats.freedRegions) - freedAtStart));
    RecordProgress(/* full */ g_stats.fullGCs != fullGCsAtStart);
    VolatileSet(&m_cycleActive, false);
    Trace("end");
}

// GCEnd_V1 and GCHeapStats_V2 at the end of a cycle: generation 2 is the regular regions, the
// large object heap the humongous ones (the promoted bytes: what the marking found live).
void Heap::FireCycleEndEvents()
{
    m_startEventPending = false;
    FIRE_EVENT(GCEnd_V1, m_cycleIndex, (uint32_t)max_generation);
    if (EVENT_ENABLED(GCHeapStats_V2))
    {
        uint64_t regularBytes = 0, regularLive = 0, humongousBytes = 0, humongousLive = 0;
        for (size_t i = 0; i < g_regionCount; i++)
        {
            Region* r = &g_regions[i];
            RegionKind kind = r->kind;
            if (kind == RegionKind::HumongousStart)
            {
                humongousBytes += (uint64_t)(r->top - r->start);
                humongousLive += r->liveBytes;
            }
            else if ((kind != RegionKind::Free) && (kind != RegionKind::HumongousCont))
            {
                regularBytes += (uint64_t)(r->top - r->start);
                regularLive += r->liveBytes;
            }
        }
        FIRE_EVENT(GCHeapStats_V2,
            (uint64_t)0, (uint64_t)0, (uint64_t)0, (uint64_t)0,
            regularBytes, regularLive, humongousBytes, humongousLive, (uint64_t)0, (uint64_t)0,
            (uint64_t)0, (uint64_t)0, (uint32_t)0, GCToEEInterface::GetActiveSyncBlockCount(), (uint32_t)0);
    }
}

// Runs fn in a pause (the current one if the cycle degenerated).
template <typename TFn>
void Heap::RunPause(TFn fn)
{
    if (!m_eeSuspended)
    {
        SuspendForPause();
    }
    m_brickEpoch++;
    fn();
    if (!m_degenerated && (VolatileLoad(&m_degenerateRequested) || VolatileLoad(&m_evacOOM)))
    {
        // Stay suspended: the rest of the cycle runs in this pause (after an evacuation out
        // of memory: a full GC).
        m_degenerated = true;
    }
    if (!m_degenerated)
    {
        ResumeAfterPause();
    }
}

// Runs fn(true) concurrently with the mutator. fn returns false when a request made the
// cycle degenerate: the phase is then finished, like the rest of the cycle, in a pause
// (fn(false)). The phases can be restarted from their beginning.
template <typename TFn>
void Heap::RunConcurrent(TFn fn)
{
    if (!m_eeSuspended)
    {
        if (g_config.phaseDelayMs != 0)
        {
            GCToOSInterface::Sleep(g_config.phaseDelayMs);
        }
        if (fn(/* concurrent */ true))
        {
            return;
        }
        Trace("degenerate");
        m_degenerated = true;
        SuspendForPause();
    }
    // The previous phase may have changed the regions (object start caches).
    m_brickEpoch++;
    fn(/* concurrent */ false);
}

void Heap::SuspendForPause()
{
    VolatileStore((int32_t*)&m_gcStarted, (int32_t)1);
    m_pauseStart = GCToOSInterface::QueryPerformanceCounter();
    GCToEEInterface::SuspendEE(SUSPEND_FOR_GC);
    m_suspendedAt = GCToOSInterface::QueryPerformanceCounter();
    if (m_startEventPending)
    {
        // Like the background GC of the stock GC, a concurrent cycle is a gen2 GC of type
        // "background", with GCEnd_V1 when the cycle ends.
        m_startEventPending = false;
        FIRE_EVENT(GCStart_V2, m_cycleIndex, (uint32_t)max_generation, m_cycleReason,
            (uint32_t)(VolatileLoad(&m_cycleStw) ? gc_etw_type_ngc : gc_etw_type_bgc));
    }
    m_inPause = true;
    m_eeSuspended = true;
    m_lastGCStartTime = GetNow();
}

void Heap::ResumeAfterPause()
{
    int64_t pauseTicks = GCToOSInterface::QueryPerformanceCounter() - m_pauseStart;
    // 100 ns units, the same value for the total and the pauses of the cycle (GetGCMemoryInfo).
    int64_t pause100ns = pauseTicks * 10000000 / m_qpf;
    VolatileStore(&m_totalPauseDuration, m_totalPauseDuration + pause100ns);
    m_lastGCDuration = (size_t)(pauseTicks * 1000 / m_qpf);
    m_pauseCount++;
    int64_t pauseUs = pauseTicks * 1000000 / m_qpf;
    m_cyclePause100ns[(m_cyclePauses == 0) ? 0 : 1] += (uint64_t)pause100ns;
    m_cyclePauses++;
    g_stats.pauses++;
    g_stats.totalPauseUs += pauseUs;
    if (pauseUs > g_stats.maxPauseUs)
    {
        g_stats.maxPauseUs = pauseUs;
    }
    if (g_config.trace)
    {
        fprintf(stderr, "[shenandoah] cycle %zu: pause %lld us (suspension %lld us)\n", (size_t)m_gcCount + 1,
            (long long)pauseUs, (long long)((m_suspendedAt - m_pauseStart) * 1000000 / m_qpf));
    }

    m_inPause = false;
    m_eeSuspended = false;
    VolatileStore((int32_t*)&m_gcStarted, (int32_t)0);
    GCToEEInterface::RestartEE(TRUE);

    if (m_enableFinalization)
    {
        m_enableFinalization = false;
        GCToEEInterface::EnableFinalization(true);
    }
}

// Called often by the concurrent phases. Returns false if the cycle must degenerate.
bool Heap::Checkpoint(size_t& counter)
{
    if ((++counter & 0xff) != 0)
    {
        return true;
    }
    if (g_config.phaseDelayMs != 0)
    {
        GCToOSInterface::YieldThread(0);
    }
    return !VolatileLoad(&m_degenerateRequested);
}

void Heap::Trace(const char* what)
{
    if (g_config.trace)
    {
        fprintf(stderr, "[shenandoah] cycle %zu: %s%s\n", (size_t)m_gcCount + 1, what,
            m_eeSuspended ? " (paused)" : "");
    }
}

//------------------------------------------------------------------------------------------
// Marking
//
// Incremental update: the roots are scanned at init mark, then the objects are traced
// concurrently while the software write watch records the pages the mutator writes to.
// The dirty pages are rescanned concurrently (precleaning) and at final mark, which also
// rescans the roots and traces the objects allocated during marking (they are implicitly
// live while marking runs: m_skipNewObjects).
//------------------------------------------------------------------------------------------

void Heap::InitMark(bool concurrentMarking)
{
    Trace("init mark");
    VolatileSet(&m_cycleActive, true);
    RetireAllocContexts();
    if (g_config.verify)
    {
        VerifyHeap("before marking");
    }

    GCToEEInterface::DiagGCStart(max_generation, m_inducedCycle);
    GCToEEInterface::GcStartWork(max_generation, max_generation);

    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = r->kind;
        if ((kind != RegionKind::Free) && (kind != RegionKind::HumongousCont))
        {
            r->markTams = r->top;
            r->newObjectsTop = r->top;
            r->newObjectsScanned = r->top;
            r->liveBytes = 0;
            r->pinnedThisCycle = false;
        }
    }
    m_markedBytes = 0;
    m_foundFinalizers = false;
    VolatileSet(&m_allocatedSinceCycle, (size_t)0);
    m_skipNewObjects = false;

    if (!concurrentMarking)
    {
        // Final mark follows in the same pause.
        return;
    }
    StartPacing(/* start */ true);

    ScanContext sc;
    sc.promotion = TRUE;
    sc.thread_number = 0;
    sc.thread_count = 1;
    GCScan::GcScanRoots(&PromoteCallback, max_generation, max_generation, &sc);
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { PromoteCallback(pp, &sc, 0); });
    GCScan::GcScanHandles(&PromoteCallback, max_generation, max_generation, &sc);

    // Start recording the written pages.
    ClearWriteWatchTable();
    SetWriteWatch(true);
    m_skipNewObjects = true;
}

bool Heap::ConcurrentMark(bool concurrent)
{
    Trace("concurrent mark");
    if (!DrainMarkStack(concurrent))
    {
        return false;
    }
    if (concurrent)
    {
        // Preclean: less dirty pages left for final mark.
        for (int pass = 0; pass < 2; pass++)
        {
            if (!ScanDirtyPages(/* concurrent */ true) || !DrainMarkStack(/* concurrent */ true))
            {
                return false;
            }
        }
    }
    return true;
}

void Heap::FinalMark()
{
    Trace("final mark");
    RetireAllocContexts();

    CompleteMarking(/* concurrentMarking */ m_skipNewObjects);
    m_liveAfterLastGC = m_markedBytes;
    FreeDeadRegions();
    StartPacing(/* start */ false);

    // The marking becomes the complete marking: every object below top is described by it.
    uint64_t* finished = g_markingBitmap;
    g_markingBitmap = g_completeBitmap;
    g_completeBitmap = finished;
    m_markingActive = false;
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

    SelectCollectionSet();

    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = r->kind;
        if (((kind == RegionKind::Regular) || (kind == RegionKind::Pinned)) && !r->inCset && !r->isEvacRegion &&
            (r->tams > r->start))
        {
            r->needsCoalesce = true;
        }
    }

    m_enableFinalization |= m_foundFinalizers;

    // The reference updating needs no write watch: the mutator stores only to-space
    // references (the load reference barrier resolves every reference it loads, and the
    // bulk copy barrier the ones it copies, into the heap too).
    if (m_writeWatchEnabled)
    {
        SetWriteWatch(false);
    }

    if (m_haveCset)
    {
        // From now on the load reference barrier evacuates the cset objects it meets; the
        // roots are evacuated and updated before the mutator resumes.
        VolatileSet(&g_evacuationInProgress, true);
        g_gcState |= GC_STATE_HAS_FORWARDED;
        UpdateRoots(/* countStaleRoots */ false);
    }
    else
    {
        EndCycle();
        if (g_config.verify)
        {
            VerifyHeap("after marking");
        }
    }
}

// Final mark (and full GC): completes the marking in the marking bitmap: the objects
// allocated during marking, the dirty pages, the roots, finalization and weak references.
// m_markingActive stays set (IsPromoted reads the marking bitmap).
void Heap::CompleteMarking(bool concurrentMarking)
{
    m_skipNewObjects = false;
    m_markingActive = true;

    // Pinning is decided by the roots of this pause only.
    for (size_t i = 0; i < g_regionCount; i++)
    {
        g_regions[i].pinnedThisCycle = false;
    }

    // Objects allocated during marking: live, and traced (the mutator may have moved
    // references to unmarked objects into them).
    MarkNewObjects();
    if (m_writeWatchEnabled)
    {
        ScanDirtyPages(/* concurrent */ false);
    }
    DrainMarkStack(/* concurrent */ false);

    ScanContext sc;
    sc.promotion = TRUE;
    sc.thread_number = 0;
    sc.thread_count = 1;

    GCToEEInterface::BeforeGcScanRoots(max_generation, /* is_bgc */ concurrentMarking, /* is_concurrent */ false);

    GCScan::GcScanRoots(&PromoteCallback, max_generation, max_generation, &sc);
    DrainMarkStack(false);

    // Objects waiting for their finalizer to run are roots.
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { PromoteCallback(pp, &sc, 0); });
    DrainMarkStack(false);

    GCScan::GcScanHandles(&PromoteCallback, max_generation, max_generation, &sc);
    DrainMarkStack(false);

    GCScan::GcDhInitialScan(&PromoteCallback, max_generation, max_generation, &sc);
    DrainMarkStack(false);
    ScanDependentHandles(&sc);

    GCToEEInterface::AfterGcScanRoots(max_generation, max_generation, &sc);

    // Short weak references do not track objects through finalization.
    GCScan::GcShortWeakPtrScan(max_generation, max_generation, &sc);

    m_foundFinalizers = m_finalizeQueue.ScanForFinalization([](Object* obj) { return !IsMarkedIn(g_markingBitmap, (uint8_t*)obj); });
    if (m_foundFinalizers)
    {
        m_finalizeQueue.ForEachFinalizable([&](Object** pp) { PromoteCallback(pp, &sc, 0); });
        DrainMarkStack(false);
        ScanDependentHandles(&sc);
    }

    GCScan::GcWeakPtrScan(max_generation, max_generation, &sc);
    GCScan::GcWeakPtrScanBySingleThread(max_generation, max_generation, &sc);

    if (g_config.verify)
    {
        VerifyMarking();
    }
}

// The pause between concurrent marking and the concurrent marking of the new objects: the
// allocation contexts are retired, so [markTams, top) of every region is parseable, and
// stays so while the mutator allocates above top.
void Heap::PrepareNewObjectsScan()
{
    Trace("new objects");
    RetireAllocContexts();
    m_allocatedAtNewObjectsScan = VolatileLoad(&m_allocatedSinceCycle);
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = r->kind;
        if ((kind != RegionKind::Free) && (kind != RegionKind::HumongousCont))
        {
            r->newObjectsTop = r->top;
        }
    }
}

// Marks and traces the objects of [newObjectsScanned, newObjectsTop) of every region (from
// markTams in the first round), the work that final mark would otherwise do in its pause
// for the objects allocated during marking. Each round follows a short pause
// (PrepareNewObjectsScan); a few rounds shorten what the mutator allocated meanwhile.
// The mutator may store into the objects: the table byte of a page that holds only
// objects of the range is cleared before the objects that overlap it are traced (a store
// the trace misses dirties the page again). The first page of the range may hold older
// objects, and stays dirty if it is. The dirty pages of [start, newObjectsTop) are
// rescanned after each round and at final mark. Final mark marks and traces the objects
// above newObjectsScanned: a region that this phase did not finish (the cycle
// degenerated) has its objects marked again (no-ops: the marked ones were traced) and
// traced.
bool Heap::ConcurrentMarkNewObjects(bool concurrent)
{
    if (!concurrent)
    {
        // Final mark does it all.
        return true;
    }
    Trace("concurrent new objects");
    const size_t pageShift = SOFTWARE_WRITE_WATCH_AddressToTableByteIndexShift;
    const size_t pageSize = (size_t)1 << pageShift;
    uint8_t* table = SoftwareWriteWatch::GetTable();
    bool completed = ParallelForRegionsByWorker(/* concurrent */ true, [&](Region* r, size_t& counter, uint32_t worker)
    {
        RegionKind kind = KindOf(r);
        // A region taken since the pause has newObjectsTop == start.
        if ((kind == RegionKind::Free) || (kind == RegionKind::HumongousCont) ||
            (r->newObjectsTop <= r->newObjectsScanned))
        {
            return true;
        }
        uint8_t* nextPage = (uint8_t*)(((size_t)r->newObjectsScanned + pageSize - 1) & ~(pageSize - 1));
        bool finished = MarkAndTraceNewObjects(r, r->newObjectsScanned, r->newObjectsTop, &m_workerStacks[worker], counter,
            [&](uint8_t* objectEnd)
            {
                if (nextPage < objectEnd)
                {
                    do
                    {
                        VolatileStore(&table[(size_t)nextPage >> pageShift], (uint8_t)0);
                        nextPage += pageSize;
                    } while (nextPage < objectEnd);
                    MemoryBarrier();
                }
                return Checkpoint(counter);
            });
        if (!finished)
        {
            return false;
        }
        Interlocked::ExchangeAdd64(&g_stats.concurrentNewObjectBytes, (int64_t)(r->newObjectsTop - r->newObjectsScanned));
        r->newObjectsScanned = r->newObjectsTop;
        return true;
    });
    // The objects the traced ones refer to, for the drain (or for final mark).
    for (uint32_t w = 0; w < m_workers.Count(); w++)
    {
        m_workerStacks[w].MoveTo(m_markStack, m_workerStacks[w].Count());
    }
    if (!completed || !DrainMarkStack(/* concurrent */ true))
    {
        return false;
    }
    // Rescan the pages dirtied meanwhile, now with the new objects.
    return ScanDirtyPages(/* concurrent */ true) && DrainMarkStack(/* concurrent */ true);
}

// Marks the objects of [from, to) of r (object boundaries, parseable) that are not free
// objects, and traces those it marked: the objects they refer to are marked and pushed to
// 'stack' (the objects allocated during marking are skipped while m_skipNewObjects).
// before(objectEnd) runs before each object is read, and returns false to stop.
template <typename TBefore>
bool Heap::MarkAndTraceNewObjects(Region* r, uint8_t* from, uint8_t* to, MarkStack* stack, size_t& counter, TBefore before)
{
    uint8_t* end = to + ObjHeaderSize;
    for (uint8_t* o = from + ObjHeaderSize; o < end; )
    {
        if (RawMT(o) == nullptr)
        {
            FatalError("Shenandoah GC: heap is not parseable (null MethodTable)");
        }
        size_t size = ObjectSize(o);
        if (!before(o - ObjHeaderSize + size))
        {
            return false;
        }
        if ((ObjectMT(o) != g_freeObjectMT) && !TestAndSetMarkIn(g_markingBitmap, o))
        {
            Interlocked::ExchangeAdd64((int64_t*)&r->liveBytes, (int64_t)size);
            Interlocked::ExchangeAdd64((int64_t*)&m_markedBytes, (int64_t)size);
            ScanObject(o, stack);
        }
        o += size;
    }
    return true;
}

// Final mark: marks and traces the objects allocated since init mark (above
// newObjectsScanned, see ConcurrentMarkNewObjects), with the pause workers.
void Heap::MarkNewObjects()
{
    ParallelForRegionsByWorker(/* concurrent */ false, [&](Region* r, size_t& counter, uint32_t worker)
    {
        RegionKind kind = r->kind;
        if ((kind == RegionKind::Free) || (kind == RegionKind::HumongousCont) || (r->top <= r->newObjectsScanned))
        {
            return true;
        }
        MarkAndTraceNewObjects(r, r->newObjectsScanned, r->top, &m_workerStacks[worker], counter,
            [](uint8_t*) { return true; });
        Interlocked::ExchangeAdd64(&g_stats.finalMarkNewObjectBytes, (int64_t)(r->top - r->newObjectsScanned));
        return true;
    });
    for (uint32_t w = 0; w < m_workers.Count(); w++)
    {
        m_workerStacks[w].MoveTo(m_markStack, m_workerStacks[w].Count());
    }
}

// Rescans the reference slots, in the dirty pages, of the marked objects. Returns false if
// the cycle must degenerate (the pages not scanned yet stay dirty).
bool Heap::ScanDirtyPages(bool concurrent)
{
    const size_t pageShift = SOFTWARE_WRITE_WATCH_AddressToTableByteIndexShift;
    const size_t pageSize = (size_t)1 << pageShift;
    uint8_t* table = SoftwareWriteWatch::GetTable();
    size_t counter = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = KindOf(r);
        if ((kind == RegionKind::Free) || (kind == RegionKind::HumongousCont))
        {
            continue;
        }
        // Only [start, markTams) has marked objects, and [markTams, newObjectsTop) once the
        // objects allocated during marking are marked (a humongous object may span the next
        // regions). The objects above are traced at final mark.
        uint8_t* limit = r->newObjectsTop;
        for (uint8_t* page = r->start; page < limit; page += pageSize)
        {
            uint8_t* entry = &table[(size_t)page >> pageShift];
            if (VolatileLoad(entry) == 0)
            {
                continue;
            }
            *entry = 0;
            // The clear must be visible before the slots are read: a store the scan misses
            // dirties the page again.
            MemoryBarrier();
            ScanDirtyPage(r, page, min(page + pageSize, limit));
            if (concurrent)
                g_stats.precleanedPages++;
            else
                g_stats.finalMarkPages++;
            if (concurrent && !Checkpoint(counter))
            {
                return false;
            }
        }
    }
    return true;
}

void Heap::ScanDirtyPage(Region* r, uint8_t* pageStart, uint8_t* pageEnd)
{
    auto scan = [&](uint8_t* o)
    {
        MethodTable* mt = ObjectMT(o);
        if (!mt->ContainsGCPointers())
        {
            return;
        }
        EnumerateRefSlotsInRange(mt, o, ObjectSize(o), pageStart, pageEnd, [this](uint8_t** slot)
        {
            uint8_t* child = VolatileLoadWithoutBarrier(slot);
            if ((child != nullptr) && InHeap(child))
            {
                MarkObject(child, &m_markStack);
            }
        });
    };

    if (r->kind == RegionKind::HumongousStart)
    {
        uint8_t* o = r->start + ObjHeaderSize;
        if (IsMarkedIn(g_markingBitmap, o))
        {
            scan(o);
        }
        return;
    }

    // The marked object that starts before the page may extend into it.
    uint8_t* from = pageStart;
    uint8_t* o = FindPreviousMarked(g_markingBitmap, r, pageStart);
    if (o != nullptr)
    {
        if (o - ObjHeaderSize + ObjectSize(o) > pageStart)
        {
            scan(o);
        }
        from = o + ObjectAlignment;
    }
    while ((o = FindNextMarked(g_markingBitmap, r, from, pageEnd)) != nullptr)
    {
        scan(o);
        from = o + ObjectAlignment;
    }
}

void Heap::SetWriteWatch(bool enable)
{
    if (enable)
    {
        SoftwareWriteWatch::EnableForGCHeap();
    }
    else
    {
        SoftwareWriteWatch::DisableForGCHeap();
    }
    m_writeWatchEnabled = enable;
}

// Pause only: clears the table bytes of the committed regions (the others are never
// written).
void Heap::ClearWriteWatchTable()
{
    uint8_t* table = SoftwareWriteWatch::GetTable();
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->committed)
        {
            memset(&table[(size_t)r->start >> SOFTWARE_WRITE_WATCH_AddressToTableByteIndexShift], 0,
                   RegionSize >> SOFTWARE_WRITE_WATCH_AddressToTableByteIndexShift);
        }
    }
}

// Final mark: frees the regions without live objects (not the allocation regions, whose
// free part is still in use).
void Heap::FreeDeadRegions()
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        switch (r->kind)
        {
        case RegionKind::HumongousStart:
            if (!IsMarkedIn(g_markingBitmap, r->start + ObjHeaderSize))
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
            if ((r->liveBytes == 0) && !r->pinnedThisCycle && !r->isAllocRegion)
            {
                FreeRegion(r);
            }
            break;
        default:
            break;
        }
    }
}

// Marks 'o' and pushes it on 'stack' if it was not marked. Any marking thread.
void Heap::MarkObject(uint8_t* o, MarkStack* stack)
{
    Region* r = RegionOf(o);
    if (m_resolveForwarded && r->inCset && IsForwarded(o))
    {
        // Full GC after an evacuation: the copy is the object.
        o = Forwardee(o);
        r = RegionOf(o);
    }
    RegionKind kind = KindOf(r);
    if ((kind == RegionKind::Free) || (kind == RegionKind::HumongousCont))
    {
        fprintf(stderr, "[shenandoah] reference to %p: region kind %d\n", (void*)o, (int)kind);
        FatalError("Shenandoah GC: reference to a free region or into a humongous object");
    }
    if (m_skipNewObjects && (o >= r->markTams + ObjHeaderSize))
    {
        // Allocated during marking: live, traced at final mark.
        return;
    }
    if (TestAndSetMarkIn(g_markingBitmap, o))
    {
        return;
    }
    size_t size = ObjectSize(o);
    Interlocked::ExchangeAdd64((int64_t*)&r->liveBytes, (int64_t)size);
    Interlocked::ExchangeAdd64((int64_t*)&m_markedBytes, (int64_t)size);
    stack->Push(o);
}

// Marks the objects 'o' refers to (it is marked). Any marking thread.
void Heap::ScanObject(uint8_t* o, MarkStack* stack)
{
    MethodTable* mt = ObjectMT(o);
    if (mt->ContainsGCPointers())
    {
        GCDescEnumerateRefSlots(mt, o, ObjectSize(o), [this, stack](uint8_t** slot)
        {
            uint8_t* child = VolatileLoadWithoutBarrier(slot);
            if ((child != nullptr) && InHeap(child))
            {
                if (m_resolveForwarded && RegionOf(child)->inCset && IsForwarded(child))
                {
                    // Full GC after an evacuation (in a pause): the slot gets the copy.
                    child = Forwardee(child);
                    *slot = child;
                }
                MarkObject(child, stack);
            }
        });
    }
    if (mt->Collectible())
    {
        uint8_t* loaderAllocator = GCToEEInterface::GetLoaderAllocatorObjectForGC((Object*)o);
        if ((loaderAllocator != nullptr) && InHeap(loaderAllocator))
        {
            MarkObject(loaderAllocator, stack);
        }
    }
}

// Traces the objects of the mark stack. Concurrent: returns false (leaving the rest on the
// stack) if the cycle must degenerate. With several workers, they take objects from the mark
// stack (the shared pool) in batches and give some back when it runs empty while they have
// many; the marking ends when every worker is idle and the pool is empty.
bool Heap::DrainMarkStack(bool concurrent)
{
    uint32_t workers = concurrent ? m_concThreads : m_pauseThreads;
    size_t counter = 0;
    uint8_t* o;
    // A small amount of work (the common case for the many drains of final mark) stays on
    // this thread; a large one is handed to the workers.
    while ((workers <= 1 || m_markStack.Count() < 256) && m_markStack.Pop(&o))
    {
        if (concurrent && !Checkpoint(counter))
        {
            m_markStack.Push(o);
            return false;
        }
        ScanObject(o, &m_markStack);
    }
    if (m_markStack.Count() == 0)
    {
        return true;
    }

    VolatileSet(&m_sharedMarkCount, m_markStack.Count());
    VolatileSet(&m_activeMarkers, (int32_t)min(workers, m_workers.Count()));
    VolatileSet(&m_markAborted, (int32_t)0);
    auto body = [this, concurrent](uint32_t worker) { MarkWorker(worker, concurrent); };
    m_workers.Run(workers, body);
    return VolatileLoad(&m_markAborted) == 0;
}

void Heap::MarkWorker(uint32_t worker, bool concurrent)
{
    MarkStack& local = m_workerStacks[worker];
    size_t counter = 0;
    while (true)
    {
        uint8_t* o;
        while (local.Pop(&o))
        {
            if (((counter & 0xff) == 0xff) && VolatileLoad(&m_markAborted))
            {
                local.Push(o);
                ShareMarkWork(local);
                Interlocked::Decrement(&m_activeMarkers);
                return;
            }
            if (concurrent && !Checkpoint(counter))
            {
                // The cycle degenerates: the rest goes back to the mark stack.
                local.Push(o);
                VolatileSet(&m_markAborted, (int32_t)1);
                ShareMarkWork(local);
                Interlocked::Decrement(&m_activeMarkers);
                return;
            }
            if (!concurrent)
            {
                counter++;
            }
            ScanObject(o, &local);
            if (((counter & 0x3f) == 0) && (local.Count() > 64) && (VolatileLoad(&m_sharedMarkCount) == 0))
            {
                ShareMarkWork(local);
            }
        }
        if (!VolatileLoad(&m_markAborted) && TakeMarkWork(local))
        {
            continue;
        }

        // Idle: done when nobody works and the pool is empty (only a working thread adds
        // work, and it counts as active until its own stack is empty).
        Interlocked::Decrement(&m_activeMarkers);
        for (uint32_t spins = 0; ; spins++)
        {
            if (VolatileLoad(&m_markAborted))
            {
                return;
            }
            if (VolatileLoad(&m_sharedMarkCount) != 0)
            {
                Interlocked::Increment(&m_activeMarkers);
                if (TakeMarkWork(local))
                {
                    break;
                }
                Interlocked::Decrement(&m_activeMarkers);
            }
            else if ((VolatileLoad(&m_activeMarkers) == 0) && (VolatileLoad(&m_sharedMarkCount) == 0))
            {
                return;
            }
            if ((spins & 0x3f) == 0x3f)
                GCToOSInterface::YieldThread(0);
            else
                YieldProcessor();
        }
    }
}

// Gives half of 'local' (all of it once the marking is aborted) to the shared pool.
void Heap::ShareMarkWork(MarkStack& local)
{
    SpinLockHolder holder(&m_markLock);
    size_t count = VolatileLoad(&m_markAborted) ? local.Count() : local.Count() / 2;
    local.MoveTo(m_markStack, count);
    VolatileSet(&m_sharedMarkCount, m_markStack.Count());
}

bool Heap::TakeMarkWork(MarkStack& local)
{
    if (VolatileLoad(&m_sharedMarkCount) == 0)
    {
        return false;
    }
    SpinLockHolder holder(&m_markLock);
    size_t taken = m_markStack.MoveTo(local, 64);
    VolatileSet(&m_sharedMarkCount, m_markStack.Count());
    return taken != 0;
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
        if (g_heap->m_inFullGC)
        {
            g_heap->RecordPinnedObject(o);
        }
    }
    g_heap->MarkObject(o, &g_heap->m_markStack);
}

void Heap::ScanDependentHandles(ScanContext* sc)
{
    while (GCScan::GcDhUnpromotedHandlesExist(sc))
    {
        bool promoted = GCScan::GcDhReScan(sc);
        DrainMarkStack(false);
        if (!promoted)
        {
            break;
        }
    }
}

//------------------------------------------------------------------------------------------
// Evacuation
//------------------------------------------------------------------------------------------

// Final mark: selects the regions to evacuate and reserves the regions their live objects
// are copied to.
void Heap::SelectCollectionSet()
{
    m_haveCset = false;
    m_evacReserveCount = 0;
    m_evacReserveUsed = 0;

    // Free regions that can receive evacuated objects (committed or committable).
    size_t freeRegions = 0;
    size_t freeCommitted = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        if (g_regions[i].kind == RegionKind::Free)
        {
            freeRegions++;
            if (g_regions[i].committed)
            {
                freeCommitted++;
            }
        }
    }
    size_t committable = (m_commitLimit > m_committedBytes) ? (m_commitLimit - m_committedBytes) / RegionSize : 0;
    size_t available = freeCommitted + min(committable, freeRegions - freeCommitted);

    // A concurrent evacuation leaves half of the free regions (except the reserve the
    // mutator cannot use anyway) to the mutator.
    size_t maxEvacRegions = available;
    if (!m_degenerated && (available > m_mutatorReserve))
    {
        maxEvacRegions = m_mutatorReserve + (available - m_mutatorReserve) / 2;
    }
    if (maxEvacRegions < 3)
    {
        return;
    }
    // Objects are smaller than half a region, so every evacuation region but the last one
    // is at least half full when the next one is taken. One more region absorbs the
    // copies discarded by evacuation races.
    size_t evacBudget = (maxEvacRegions - 2) * (RegionSize / 2);
    size_t threshold = g_config.aggressive ? 1 : (RegionSize * g_config.garbagePercent) / 100;

    // The regions with the least live data first: the most space freed per byte copied.
    size_t candidates = 0;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind != RegionKind::Regular) || r->pinnedThisCycle || (r->liveBytes == 0) || r->isAllocRegion ||
            (RegionSize - r->liveBytes < threshold))
        {
            continue;
        }
        m_csetCandidates[candidates++] = (uint32_t)i;
    }
    qsort(m_csetCandidates, candidates, sizeof(uint32_t), [](const void* a, const void* b)
    {
        size_t la = g_regions[*(const uint32_t*)a].liveBytes;
        size_t lb = g_regions[*(const uint32_t*)b].liveBytes;
        return (la < lb) ? -1 : ((la > lb) ? 1 : 0);
    });

    size_t live = 0;
    size_t csetCount = 0;
    for (size_t c = 0; c < candidates; c++)
    {
        Region* r = &g_regions[m_csetCandidates[c]];
        if (live + r->liveBytes > evacBudget)
        {
            break;
        }
        r->inCset = true;
        live += r->liveBytes;
        csetCount++;
    }
    if (csetCount == 0)
    {
        return;
    }

    size_t needed = min(maxEvacRegions, (live + RegionSize / 2 - 1) / (RegionSize / 2) + 2);
    {
        SpinLockHolder holder(&m_heapLock);
        while (m_evacReserveCount < needed)
        {
            Region* r = TakeFreeRegion(RegionKind::Regular, /* useReserve */ true);
            if (r == nullptr)
            {
                break;
            }
            // Never an allocation region of the mutator, not coalesced; FindObjectConcurrent
            // finds the copies with the complete bitmap.
            r->tams = RegionEnd(r);
            r->isEvacRegion = true;
            r->isAllocRegion = true;
            m_evacReserve[m_evacReserveCount++] = r;
        }
    }
    if (m_evacReserveCount < needed)
    {
        for (size_t i = 0; i < m_evacReserveCount; i++)
        {
            ReleaseUnusedRegion(m_evacReserve[i]);
        }
        m_evacReserveCount = 0;
        for (size_t i = 0; i < g_regionCount; i++)
        {
            g_regions[i].inCset = false;
        }
        return;
    }
    m_haveCset = true;
    g_stats.csetRegions += csetCount;
    if (g_config.evacOOMStress != 0)
    {
        // A different point in every cycle (xorshift of the cycle number).
        uint64_t x = (uint64_t)m_gcCount * 0x9E3779B97F4A7C15ULL + 1;
        x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
        VolatileSet(&m_evacOOMCountdown, (int64_t)(1 + x % g_config.evacOOMStress));
    }
}

// Copies a live cset object, or returns the copy another thread made. Called by the
// collector and by the load reference barrier (any thread, concurrently): the copy that
// installs its forwarding pointer first wins.
//
// Out of memory (the protocol of OpenJDK's ShenandoahEvacOOMHandler): a thread that cannot
// allocate the copy sets m_evacOOM, which stops every new copy, and waits until the threads
// that were copying an object have left (each has installed its forwarding pointer or
// failed). From then on no object can be forwarded any more: the object is either forwarded
// (use the copy) or stays where it is, and its from-space copy is the object until the full
// GC that ends the cycle. Without the wait, a thread could use (and write to) the old copy
// while another one is still installing a copy made before that write.
uint8_t* Heap::EvacuateObject(uint8_t* o)
{
    uintptr_t mtWord = VolatileLoad((uintptr_t*)o);
    if ((mtWord & ForwardedBit) != 0)
    {
        return (uint8_t*)(mtWord & ~(uintptr_t)3);
    }
    if (!IsMarkedIn(g_completeBitmap, o))
    {
        fprintf(stderr, "[shenandoah] evacuating dead object %p (MT %p)\n", (void*)o, (void*)mtWord);
        FatalError("Shenandoah GC: reference to a dead object of the collection set");
    }
    if (!EnterEvacuation())
    {
        return ResolveAfterEvacuationOOM(o);
    }

    // The size comes from the MethodTable read above and the length (never poisoned):
    // another thread may poison the rest of the object meanwhile.
    MethodTable* mt = (MethodTable*)(mtWord & ~(uintptr_t)7);
    size_t size = mt->GetBaseSize();
    if (mt->HasComponentSize())
    {
        size += (size_t)((ArrayBase*)o)->GetNumComponents() * mt->RawGetComponentSize();
    }
    size = AlignObject(size);

    uint8_t* copy = EvacuationAllocate(size);
    if (copy == nullptr)
    {
        if (Interlocked::Exchange(&m_evacOOM, 1) == 0)
        {
            Interlocked::Increment(&g_stats.evacuationOOMs);
            if (g_config.trace)
                fprintf(stderr, "[shenandoah] cycle %zu: evacuation out of memory\n", (size_t)m_gcCount + 1);
        }
        LeaveEvacuation();
        return ResolveAfterEvacuationOOM(o);
    }
    // The header too (hash code, sync block index).
    memcpy(copy - ObjHeaderSize, o - ObjHeaderSize, size);
    *(uintptr_t*)copy = mtWord;
    AtomicSetMark(g_completeBitmap, copy);

    uintptr_t witness = (uintptr_t)Interlocked::CompareExchangePointer((void* volatile*)o,
        (void*)((uintptr_t)copy | ForwardedBit), (void*)mtWord);
    if (witness != mtWord)
    {
        // Another thread won: discard the copy.
        if ((witness & ForwardedBit) == 0)
        {
            FatalError("Shenandoah GC: the MethodTable of an object being evacuated changed");
        }
        AtomicClearMark(g_completeBitmap, copy);
        MakeFreeObject(copy - ObjHeaderSize, size);
        LeaveEvacuation();
        Interlocked::Increment(&g_stats.evacuationRaces);
        return (uint8_t*)(witness & ~(uintptr_t)3);
    }
    LeaveEvacuation();

    Interlocked::ExchangeAdd64(&g_stats.evacuatedBytes, (int64_t)size);
    if (g_config.verify)
    {
        PoisonFromSpaceCopy(o, size, mt);
    }
    return copy;
}

// Returns false (without entering) once the evacuation ran out of memory. Interlocked
// operations on both sides (full barriers): either this thread sees m_evacOOM, or the thread
// that sets it sees this thread in m_evacThreads and waits for it.
bool Heap::EnterEvacuation()
{
    if (VolatileLoad(&m_evacOOM) != 0)
    {
        return false;
    }
    Interlocked::Increment(&m_evacThreads);
    if (VolatileLoad(&m_evacOOM) != 0)
    {
        Interlocked::Decrement(&m_evacThreads);
        return false;
    }
    return true;
}

void Heap::LeaveEvacuation()
{
    Interlocked::Decrement(&m_evacThreads);
}

// After m_evacOOM: waits until no thread is copying an object, then returns the object
// that stays (forwarded or not, it can no longer change). The threads waited for never wait
// for a suspension (they copy and install a forwarding pointer), so the wait is short and
// may happen in cooperative mode.
uint8_t* Heap::ResolveAfterEvacuationOOM(uint8_t* o)
{
    for (uint32_t i = 0; VolatileLoad(&m_evacThreads) != 0; i++)
    {
        if ((i & 0xff) == 0xff)
            GCToOSInterface::YieldThread(0);
        else
            YieldProcessor();
    }
    uintptr_t mtWord = VolatileLoad((uintptr_t*)o);
    return ((mtWord & ForwardedBit) != 0) ? (uint8_t*)(mtWord & ~(uintptr_t)3) : o;
}

// Any thread: allocates 'size' bytes in the evacuation region (bump pointer with a CAS).
// Returns the object pointer.
uint8_t* Heap::EvacuationAllocate(size_t size)
{
    if ((VolatileLoad(&m_evacOOMCountdown) > 0) && (Interlocked::Decrement(&m_evacOOMCountdown) == 0))
    {
        // GCShenEvacOOMStress: as if the regions had run out.
        return nullptr;
    }
    while (true)
    {
        Region* r = VolatileLoad(&m_evacRegion);
        if (r != nullptr)
        {
            uint8_t* top = VolatileLoad(&r->top);
            if ((size_t)(RegionEnd(r) - top) >= size)
            {
                if (Interlocked::CompareExchangePointer((uint8_t* volatile*)&r->top, top + size, top) == top)
                {
                    return top + ObjHeaderSize;
                }
                continue;
            }
        }
        SpinLockHolder holder(&m_evacLock);
        if (m_evacRegion == r)
        {
            Region* next = TakeEvacuationRegion();
            if (next == nullptr)
            {
                return nullptr;
            }
            VolatileSet(&m_evacRegion, next);
        }
    }
}

// m_evacLock held.
Region* Heap::TakeEvacuationRegion()
{
    if (m_evacReserveUsed < m_evacReserveCount)
    {
        return m_evacReserve[m_evacReserveUsed++];
    }
    SpinLockHolder holder(&m_heapLock);
    Region* r = TakeFreeRegion(RegionKind::Regular, /* useReserve */ true);
    if (r == nullptr)
    {
        return nullptr;
    }
    r->tams = RegionEnd(r);
    r->isEvacRegion = true;
    r->isAllocRegion = true;
    return r;
}

bool Heap::ConcurrentEvacuate(bool concurrent)
{
    Trace("concurrent evacuation");
    if (VolatileLoad(&m_evacOOM))
    {
        return true;
    }
    bool completed = ParallelForRegions(concurrent, [&](Region* r, size_t& counter)
    {
        if (!r->inCset)
        {
            return true;
        }
        bool aborted = false;
        ForEachMarkedObject(g_completeBitmap, r, [&](uint8_t* o)
        {
            if (aborted || (concurrent && !Checkpoint(counter)) || VolatileLoad(&m_evacOOM))
            {
                aborted = true;
                return;
            }
            EvacuateObject(o);
        });
        return !aborted;
    });
    // Out of memory: the cycle ends with a full GC.
    return completed || VolatileLoad(&m_evacOOM);
}

// Replaces the dead objects of [start, tams) with free objects: the types of dead objects
// may be unloaded at the end of the cycle, and the regions must stay parseable.
void Heap::CoalesceDeadSpace(Region* r)
{
    uint8_t* next = r->start + ObjHeaderSize;   // next expected object pointer
    ForEachMarkedObject(g_completeBitmap, r, [&](uint8_t* o)
    {
        if (o > next)
        {
            MakeFreeObject(next - ObjHeaderSize, (size_t)(o - next));
        }
        next = o + ObjectSize(o);
    });
    if (next - ObjHeaderSize < r->tams)
    {
        MakeFreeObject(next - ObjHeaderSize, (size_t)(r->tams - (next - ObjHeaderSize)));
    }
}

bool Heap::ConcurrentCoalesce(bool concurrent)
{
    Trace("concurrent coalescing");
    return ParallelForRegions(concurrent, [&](Region* r, size_t& counter)
    {
        if (!r->needsCoalesce)
        {
            return true;
        }
        if (concurrent && !Checkpoint(counter))
        {
            return false;
        }
        CoalesceDeadSpace(r);
        r->needsCoalesce = false;
        return true;
    });
}

// Calls fn(r, counter) for every region, on the workers (in a concurrent phase, on the
// concurrent ones), each region on one worker; counter is the worker's Checkpoint counter.
// fn returns false to stop every worker (the cycle degenerates): returns false then.
template <typename TFn>
bool Heap::ParallelForRegions(bool concurrent, TFn fn)
{
    return ParallelForRegionsByWorker(concurrent, [&](Region* r, size_t& counter, uint32_t) { return fn(r, counter); });
}

// The same, with fn(r, counter, worker) (worker: the index of the worker, for its mark
// stack).
template <typename TFn>
bool Heap::ParallelForRegionsByWorker(bool concurrent, TFn fn)
{
    volatile int64_t next = 0;
    volatile int32_t stopped = 0;
    auto body = [&](uint32_t worker)
    {
        size_t counter = 0;
        while (VolatileLoad(&stopped) == 0)
        {
            size_t i = (size_t)Interlocked::ExchangeAdd64(&next, (int64_t)1);
            if (i >= g_regionCount)
            {
                return;
            }
            if (!fn(&g_regions[i], counter, worker))
            {
                VolatileSet(&stopped, (int32_t)1);
                return;
            }
        }
    };
    m_workers.Run(concurrent ? m_concThreads : m_pauseThreads, body);
    return VolatileLoad(&stopped) == 0;
}

//------------------------------------------------------------------------------------------
// Reference updating
//------------------------------------------------------------------------------------------

void Heap::InitUpdateRefs()
{
    Trace("init update refs");
    RetireAllocContexts();

    if (g_config.verify)
    {
        for (size_t i = 0; i < g_regionCount; i++)
        {
            Region* r = &g_regions[i];
            if (r->inCset)
            {
                ForEachMarkedObject(g_completeBitmap, r, [](uint8_t* o)
                {
                    if (!IsForwarded(o))
                    {
                        FatalError("Shenandoah GC verify: a live object of the collection set was not evacuated");
                    }
                });
            }
        }
    }

    // Every live cset object has its copy: the load reference barrier only resolves now.
    VolatileSet(&g_evacuationInProgress, false);
    VolatileSet(&m_evacOOMCountdown, (int64_t)0);
    m_evacRegion = nullptr;

    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->isEvacRegion)
        {
            if (r->top == r->start)
            {
                ReleaseUnusedRegion(r);
                continue;
            }
            // The copies are marked: they are the live objects of [start, top).
            r->tams = r->top;
            r->isEvacRegion = false;
            r->isAllocRegion = false;
        }
    }
    m_evacReserveCount = 0;
    m_evacReserveUsed = 0;

    // Objects allocated from now on only get to-space references.
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = r->kind;
        if ((kind == RegionKind::Free) || (kind == RegionKind::HumongousCont) || r->inCset)
        {
            continue;
        }
        r->updateWatermark = r->top;
        r->needsUpdate = (r->top > r->start);
    }
    g_stats.updateRefsPhases++;
}

// Updates the references to the cset in [start, updateWatermark) of every other region.
// The objects there are live or free (coalesced), or were allocated after final mark.
bool Heap::ConcurrentUpdateRefs(bool concurrent)
{
    Trace("concurrent update refs");
    return ParallelForRegions(concurrent, [&](Region* r, size_t& counter)
    {
        if (!r->needsUpdate)
        {
            return true;
        }
        bool aborted = false;
        ForEachObjectBelow(r, r->updateWatermark, [&](uint8_t* o, size_t size)
        {
            if (aborted || (concurrent && !Checkpoint(counter)))
            {
                aborted = true;
                return;
            }
            MethodTable* mt = ObjectMT(o);
            if (!mt->ContainsGCPointers())
            {
                return;
            }
            GCDescEnumerateRefSlots(mt, o, size, [concurrent](uint8_t** slot)
            {
                uint8_t* value = VolatileLoadWithoutBarrier(slot);
                if ((value == nullptr) || !InHeap(value) || !RegionOf(value)->inCset)
                {
                    return;
                }
                uintptr_t mtWord = VolatileLoad((uintptr_t*)value);
                if ((mtWord & ForwardedBit) == 0)
                {
                    fprintf(stderr, "[shenandoah] slot %p refers to unforwarded %p\n", (void*)slot, (void*)value);
                    FatalError("Shenandoah GC: heap reference to an unforwarded object of the collection set");
                }
                uint8_t* forwardee = (uint8_t*)(mtWord & ~(uintptr_t)3);
                if (concurrent)
                {
                    // The mutator may have stored a new (to-space) reference meanwhile.
                    Interlocked::CompareExchangePointer(slot, forwardee, value);
                }
                else
                {
                    *slot = forwardee;
                }
            });
        });
        if (aborted)
        {
            return false;
        }
        r->needsUpdate = false;
        return true;
    });
}

void Heap::FinalUpdateRefs()
{
    Trace("final update refs");
    RetireAllocContexts();

    m_staleRoots = 0;
    UpdateRoots(/* countStaleRoots */ true);

    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if (r->inCset)
        {
            if (g_config.verify)
            {
                ForEachMarkedObject(g_completeBitmap, r, VerifyFromSpaceCopy);
            }
            FreeRegion(r);
        }
    }
    g_gcState &= ~(uint32_t)GC_STATE_HAS_FORWARDED;

    EndCycle();
    if (g_config.verify)
    {
        VerifyHeap("after updating references");
    }
}

// The last pause of the cycle.
void Heap::EndCycle()
{
    VolatileSet(&m_gcCount, m_gcCount + 1);
    ComputeBudget();
    GCToEEInterface::GcDone(max_generation);
    GCToEEInterface::DiagGCEnd(m_gcCount, max_generation, 0, false);
}

// Clears the marking bitmap of the regions in use, and both bitmaps of the free regions
// (the next cycle's marking starts with a clean bitmap).
bool Heap::ResetMarkingBitmap(bool concurrent)
{
    Trace("concurrent reset");
    return ParallelForRegions(concurrent, [&](Region* r, size_t& counter)
    {
        RegionKind kind = KindOf(r);
        if (kind == RegionKind::Free)
        {
            if (r->bitmapsDirty)
            {
                SpinLockHolder holder(&m_heapLock);
                PrepareBitmaps(r);
            }
        }
        else if (kind != RegionKind::HumongousCont)
        {
            ClearRegionBitmap(g_markingBitmap, r);
        }
        return !concurrent || Checkpoint(counter);
    });
}

//------------------------------------------------------------------------------------------
// Full GC (stop-the-world mark-compact)
//
// The last resort when a cycle cannot free enough memory (allocation failures after a
// regular cycle, an evacuation out of memory), and GC.Collect(compacting: true). Marks the
// whole heap in one pause and slides the live objects of every Regular region that is not
// pinned towards the start of the heap, region after region in address order (Lisp 2
// style): an object never moves to a higher address, so moving the objects in address order
// never overwrites one that has not moved yet, and no free memory is needed.
//  1. Marking, as at final mark. After an evacuation that ran out of memory, the roots are
//     first resolved to the copies, and the marking resolves the heap references it meets
//     (some objects have a copy, the others stay where they are).
//  2. Planning: the new address of every live object. The new address of the first live
//     object of each 512-byte block is stored in the complete bitmap (the 64 bits of that
//     block, unused until the objects move); the others follow from it and the sizes.
//  3. Updating every reference (heap and roots) to the new addresses.
//  4. Moving the objects; the complete bitmap gets their marks at the new addresses.
//  5. Every region in use ends fully described by the complete bitmap below tams = top (in
//     the regions that were not compacted the dead objects become free objects).
//------------------------------------------------------------------------------------------

const size_t BlockShift = 9;   // 512 bytes of heap: one 64-bit word of a bitmap

void Heap::FullCollect(bool standalone)
{
    Trace("full gc");
    g_stats.fullGCs++;
    m_inFullGC = true;
    RetireAllocContexts();
    if (standalone)
    {
        VolatileSet(&m_cycleActive, true);
        VolatileSet(&m_allocatedSinceCycle, (size_t)0);
        if (g_config.verify)
        {
            VerifyHeap("before full gc");
        }
        GCToEEInterface::DiagGCStart(max_generation, m_inducedCycle);
        GCToEEInterface::GcStartWork(max_generation, max_generation);
    }

    // End the evacuation (no thread copies an object during a pause). The roots must refer
    // to the copies before the marking: the weak references and the finalization queues are
    // decided by the marks of the objects they refer to.
    bool forwarded = (g_gcState & GC_STATE_HAS_FORWARDED) != 0;
    VolatileSet(&g_evacuationInProgress, false);
    m_evacRegion = nullptr;
    m_evacReserveCount = 0;
    m_evacReserveUsed = 0;
    VolatileSet(&m_evacOOMCountdown, (int64_t)0);
    if (m_writeWatchEnabled)
    {
        // The marking visits every live object: the dirty pages are not needed.
        SetWriteWatch(false);
    }
    if (forwarded)
    {
        ResolveForwardedRoots();
    }

    m_mutatorRegion = nullptr;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = r->kind;
        if (kind == RegionKind::Free)
        {
            continue;
        }
        if (r->isEvacRegion && (r->top == r->start))
        {
            ReleaseUnusedRegion(r);
            continue;
        }
        r->isEvacRegion = false;
        r->isAllocRegion = (r == m_pinnedRegion);
        r->needsCoalesce = false;
        r->needsUpdate = false;
        // Pinned by the roots of this collection (RecordPinnedObject).
        r->pinnedThisCycle = false;
        if (kind != RegionKind::HumongousCont)
        {
            r->markTams = r->top;
            r->newObjectsTop = r->top;
            r->newObjectsScanned = r->top;
            r->liveBytes = 0;
            // After a final mark, the marking bitmap still has the marks of the previous one.
            ClearRegionBitmap(g_markingBitmap, r);
        }
    }

    m_markedBytes = 0;
    m_foundFinalizers = false;
    m_pinnedCount = 0;
    m_pinnedOverflow = false;
    m_resolveForwarded = forwarded;
    CompleteMarking(/* concurrentMarking */ false);
    m_resolveForwarded = false;
    m_liveAfterLastGC = m_markedBytes;
    FreeDeadRegions();

    ScanContext sc;
    sc.promotion = FALSE;
    sc.thread_number = 0;
    sc.thread_count = 1;
    GCScan::GcPromotionsGranted(max_generation, max_generation, &sc);

    // IsPromoted keeps reading the marking bitmap (old addresses) until the objects moved.
    PlanCompaction();
    UpdateReferencesForCompaction();
    MoveObjects();
    FinishCompaction();
    m_markingActive = false;

    g_gcState &= ~(uint32_t)GC_STATE_HAS_FORWARDED;
    m_haveCset = false;
    VolatileSet(&m_evacOOM, (int32_t)0);
    m_enableFinalization |= m_foundFinalizers;
    m_inFullGC = false;
    m_brickEpoch++;
    if (VolatileLoad(&m_lohCompactionMode) == LohCompactionOnce)
    {
        VolatileSet(&m_lohCompactionMode, LohCompactionDefault);
    }
    VolatileSet(&m_fullGCCount, m_fullGCCount + 1);

    EndCycle();
    if (g_config.verify)
    {
        VerifyHeap("after full gc");
    }
}

// Full GC after an evacuation: the roots that refer to a forwarded object get its copy.
void Heap::ResolveForwardedRoots()
{
    // RelocateAddress keeps the objects that were not evacuated (m_inFullGC).
    UpdateRoots(/* countStaleRoots */ false);
}

void Heap::PlanCompaction()
{
    // The compactible regions, and for each region the next compactible one.
    // The pinned objects in address order, and those of each region. The objects of a
    // region with pinned objects slide within the region only (its pinned objects stay).
    qsort(m_pinnedObjects, m_pinnedCount, sizeof(uint8_t*), [](const void* a, const void* b)
    {
        uint8_t* x = *(uint8_t* const*)a;
        uint8_t* y = *(uint8_t* const*)b;
        return (x < y) ? -1 : ((x > y) ? 1 : 0);
    });
    uint32_t unique = 0;
    for (uint32_t j = 0; j < m_pinnedCount; j++)
    {
        if ((unique == 0) || (m_pinnedObjects[unique - 1] != m_pinnedObjects[j]))
        {
            m_pinnedObjects[unique++] = m_pinnedObjects[j];
        }
    }
    m_pinnedCount = unique;
    for (size_t i = 0; i < g_regionCount; i++)
    {
        g_regions[i].pinBegin = 0;
        g_regions[i].pinEnd = 0;
    }
    for (uint32_t j = 0; j < m_pinnedCount; j++)
    {
        Region* r = RegionOf(m_pinnedObjects[j]);
        if ((j == 0) || (RegionOf(m_pinnedObjects[j - 1]) != r))
        {
            r->pinBegin = j;
        }
        r->pinEnd = j + 1;
    }

    // The compactible regions, and for each region the next one that other regions compact
    // into (not one with pinned objects).
    uint32_t next = UINT32_MAX;
    size_t totalLive = 0;
    for (size_t i = g_regionCount; i-- > 0; )
    {
        Region* r = &g_regions[i];
        r->compactible = (r->kind == RegionKind::Regular) && (!r->pinnedThisCycle || !m_pinnedOverflow);
        r->selfCompact = r->compactible && r->pinnedThisCycle;
        r->compactTop = r->start;
        m_nextCompactible[i] = next;
        if (r->compactible)
        {
            if (!r->selfCompact)
            {
                next = (uint32_t)i;
            }
            totalLive += r->liveBytes;
        }
    }

    // The slices. Each one compacts into its own regions, so each leaves the rest of its last
    // destination region unused: a slice gets at least fullSliceRegions regions of live
    // objects (0: any amount, for the tests), which keeps that loss small.
    size_t slices = min((size_t)m_pauseThreads, (size_t)MaxCompactSlices);
    if (g_config.fullSliceRegions != 0)
    {
        slices = min(slices, totalLive / ((size_t)g_config.fullSliceRegions * RegionSize));
    }
    slices = max((size_t)1, slices);
    size_t target = totalLive / slices;
    uint32_t count = 0;
    uint32_t begin = 0;
    size_t live = 0;
    for (size_t i = 0; (i < g_regionCount) && (count + 1 < slices); i++)
    {
        Region* r = &g_regions[i];
        if (!r->compactible)
        {
            continue;
        }
        live += r->liveBytes;
        if (live >= target)
        {
            m_compactSlices[count++] = { begin, (uint32_t)(i + 1) };
            begin = (uint32_t)(i + 1);
            live = 0;
        }
    }
    m_compactSlices[count++] = { begin, (uint32_t)g_regionCount };
    m_compactSliceCount = count;
    if (g_config.trace)
    {
        fprintf(stderr, "[shenandoah] full gc: %u slices, %zu MB live\n", count, totalLive >> 20);
    }

    ParallelForCompactSlices([&](uint32_t b, uint32_t e) { PlanCompactSlice(b, e); });
}

template <typename TFn>
void Heap::ParallelForCompactSlices(TFn fn)
{
    volatile int32_t next = 0;
    auto body = [&](uint32_t)
    {
        while (true)
        {
            int32_t s = Interlocked::Increment(&next) - 1;
            if (s >= (int32_t)m_compactSliceCount)
            {
                return;
            }
            fn(m_compactSlices[s].begin, m_compactSlices[s].end);
        }
    };
    m_workers.Run(m_pauseThreads, body);
}

// The plan of the slice [begin, end): the new address of the first live object of each block
// (in the complete bitmap's word of the block), and the new top of each region (compactTop).
// The slices are disjoint: an object goes to its own region or an earlier compactible region
// of its slice (the destination never passes the region being planned), and a block is in
// one region.
void Heap::PlanCompactSlice(uint32_t begin, uint32_t end)
{
    Region* dest = nullptr;
    uint8_t* cursor = nullptr;   // where the next object (its header) goes
    size_t lastBlock = SIZE_MAX;
    for (size_t i = begin; i < end; i++)
    {
        Region* r = &g_regions[i];
        if (!r->compactible)
        {
            continue;
        }
        if (r->selfCompact)
        {
            PlanSelfCompact(r);
            continue;
        }
        if (dest == nullptr)
        {
            dest = r;
            cursor = r->start;
        }
        ForEachMarkedObject(g_markingBitmap, r, [&](uint8_t* o)
        {
            size_t size = ObjectSize(o);
            if (cursor + size > RegionEnd(dest))
            {
                // The rest of the region stays unused (objects are smaller than a region).
                dest->compactTop = cursor;
                uint32_t n = m_nextCompactible[dest - g_regions];
                if (n > i)
                {
                    FatalError("Shenandoah GC: full GC planned past the region being planned");
                }
                dest = &g_regions[n];
                cursor = dest->start;
            }
            size_t block = (size_t)(o - g_heapStart) >> BlockShift;
            if (block != lastBlock)
            {
                g_completeBitmap[block] = (uint64_t)(uintptr_t)cursor;
                lastBlock = block;
            }
            cursor += size;
        });
    }
    if (dest != nullptr)
    {
        dest->compactTop = cursor;
    }
}

// Full GC, root scanning: an object pinned by a root (any thread).
void Heap::RecordPinnedObject(uint8_t* o)
{
    SpinLockHolder holder(&m_pinnedLock);
    if (m_pinnedCount == m_pinnedCapacity)
    {
        uint32_t capacity = max((uint32_t)256, m_pinnedCapacity * 2);
        uint8_t** list = new (nothrow) uint8_t*[capacity];
        if (list == nullptr)
        {
            m_pinnedOverflow = true;
            return;
        }
        if (m_pinnedCount != 0)
        {
            memcpy(list, m_pinnedObjects, m_pinnedCount * sizeof(uint8_t*));
        }
        delete[] m_pinnedObjects;
        m_pinnedObjects = list;
        m_pinnedCapacity = capacity;
    }
    m_pinnedObjects[m_pinnedCount++] = o;
}

// Full GC, after planning: is the object one of the pinned objects of its region?
bool Heap::IsPinnedInFullGC(const Region* r, uint8_t* o) const
{
    uint32_t lo = r->pinBegin;
    uint32_t hi = r->pinEnd;
    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        if (m_pinnedObjects[mid] < o)
            lo = mid + 1;
        else
            hi = mid;
    }
    return (lo < r->pinEnd) && (m_pinnedObjects[lo] == o);
}

// The plan of a compactible region with pinned objects: the objects between two pinned ones
// (or the region start) slide towards the start of that range, the pinned ones stay. An
// object never leaves its range: the range held all of its live objects. The space left
// before a pinned object becomes a free object; it is made of the dead objects of the range,
// so it is empty or large enough for one.
void Heap::PlanSelfCompact(Region* r)
{
    uint8_t* cursor = r->start;
    size_t lastBlock = SIZE_MAX;
    ForEachMarkedObject(g_markingBitmap, r, [&](uint8_t* o)
    {
        uint8_t* header = o - ObjHeaderSize;
        if (IsPinnedInFullGC(r, o))
        {
            size_t gap = (size_t)(header - cursor);
            if ((gap != 0) && (gap < MinObjectSize))
            {
                FatalError("Shenandoah GC: full GC left a gap too small for a free object");
            }
            cursor = header;
        }
        size_t block = (size_t)(o - g_heapStart) >> BlockShift;
        if (block != lastBlock)
        {
            g_completeBitmap[block] = (uint64_t)(uintptr_t)cursor;
            lastBlock = block;
        }
        cursor += ObjectSize(o);
    });
    r->compactTop = cursor;
}

// Moves the objects of a region planned by PlanSelfCompact (the same walk), in address order:
// every object moved before one ends at or before its new address.
void Heap::MoveSelfCompact(Region* r)
{
    uint8_t* cursor = r->start;
    int64_t moved = 0;
    ForEachMarkedObject(g_markingBitmap, r, [&](uint8_t* o)
    {
        size_t size = ObjectSize(o);
        uint8_t* header = o - ObjHeaderSize;
        if (IsPinnedInFullGC(r, o))
        {
            if (header != cursor)
            {
                MakeFreeObject(cursor, (size_t)(header - cursor));
            }
            cursor = header;
        }
        else if (cursor != header)
        {
            memmove(cursor, header, size);
            moved += (int64_t)size;
        }
        AtomicSetMark(g_completeBitmap, cursor + ObjHeaderSize);
        cursor += size;
    });
    if (cursor != r->compactTop)
    {
        FatalError("Shenandoah GC: full GC moved objects differently than planned");
    }
    Interlocked::ExchangeAdd64(&g_stats.compactedBytes, moved);
}

// Full GC, before the objects move: the new address of a live object.
uint8_t* Heap::CompactedAddress(uint8_t* o)
{
    Region* r = RegionOf(o);
    if (!r->compactible)
    {
        return o;
    }
    if (!IsMarkedIn(g_markingBitmap, o))
    {
        fprintf(stderr, "[shenandoah] full gc: reference to unmarked %p\n", (void*)o);
        FatalError("Shenandoah GC: full GC found a reference to a dead object");
    }
    size_t block = (size_t)(o - g_heapStart) >> BlockShift;
    uint8_t* limit = o + ObjectAlignment;
    uint8_t* x = FindNextMarked(g_markingBitmap, r, g_heapStart + (block << BlockShift), limit);
    uint8_t* cursor = (uint8_t*)(uintptr_t)g_completeBitmap[block];
    if (r->selfCompact)
    {
        // Consecutive objects, except that a pinned one stays (see PlanSelfCompact).
        while (x != o)
        {
            cursor += ObjectSize(x);
            x = FindNextMarked(g_markingBitmap, r, x + ObjectAlignment, limit);
            if (g_heap->IsPinnedInFullGC(r, x))
            {
                cursor = x - ObjHeaderSize;
            }
        }
        return cursor + ObjHeaderSize;
    }
    // From the first live object of the block, whose new address the plan recorded, follow
    // the plan: consecutive objects, except that an object that does not fit in the rest of
    // its destination region goes to the start of the next compactible region.
    while (x != o)
    {
        cursor += ObjectSize(x);
        x = FindNextMarked(g_markingBitmap, r, x + ObjectAlignment, limit);
        Region* dest = RegionOf(cursor - 1);
        if (cursor + ObjectSize(x) > RegionEnd(dest))
        {
            cursor = g_regions[g_heap->m_nextCompactible[dest - g_regions]].start;
        }
    }
    return cursor + ObjHeaderSize;
}

// 'p' is an object pointer, or an interior pointer when 'interior'.
uint8_t* Heap::CompactedAddressOfReference(uint8_t* p, bool interior)
{
    if (!InHeap(p) || !RegionOf(p)->compactible)
    {
        return p;
    }
    uint8_t* o = p;
    if (interior)
    {
        // The object the marking found for it (its layout has not changed since).
        o = g_heap->FindObjectAtPause(p);
        if (o == nullptr)
        {
            return p;
        }
    }
    return CompactedAddress(o) + (p - o);
}

void Heap::CompactRelocateCallback(Object** ppObject, ScanContext* sc, uint32_t flags)
{
    uint8_t* p = (uint8_t*)*ppObject;
    if (p == nullptr)
    {
        return;
    }
    uint8_t* updated = CompactedAddressOfReference(p, (flags & GC_CALL_INTERIOR) != 0);
    if (updated != p)
    {
        *ppObject = (Object*)updated;
    }
}

void Heap::UpdateReferencesForCompaction()
{
    ParallelForRegions(/* concurrent */ false, [&](Region* r, size_t& counter)
    {
        RegionKind kind = r->kind;
        if ((kind == RegionKind::Free) || (kind == RegionKind::HumongousCont))
        {
            return true;
        }
        ForEachMarkedObject(g_markingBitmap, r, [](uint8_t* o)
        {
            MethodTable* mt = ObjectMT(o);
            if (!mt->ContainsGCPointers())
            {
                return;
            }
            GCDescEnumerateRefSlots(mt, o, ObjectSize(o), [](uint8_t** slot)
            {
                uint8_t* value = *slot;
                if ((value != nullptr) && InHeap(value))
                {
                    *slot = CompactedAddress(value);
                }
            });
        });
        return true;
    });

    ScanContext sc;
    sc.promotion = FALSE;
    sc.thread_number = 0;
    sc.thread_count = 1;
    GCScan::GcScanRoots(&CompactRelocateCallback, max_generation, max_generation, &sc);
    // Handles of all kinds, including the sync block cache's weak references.
    GCScan::GcScanHandles(&CompactRelocateCallback, max_generation, max_generation, &sc);
    m_finalizeQueue.ForEachRegistered([&](Object** pp) { CompactRelocateCallback(pp, &sc, 0); });
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { CompactRelocateCallback(pp, &sc, 0); });
}

void Heap::MoveObjects()
{
    ParallelForCompactSlices([&](uint32_t b, uint32_t e) { MoveCompactSlice(b, e); });
}

void Heap::MoveCompactSlice(uint32_t begin, uint32_t end)
{
    // The complete bitmap of the compacted regions now gets the marks at the new addresses
    // (the plan in it was read by the reference updating, which is over).
    for (size_t i = begin; i < end; i++)
    {
        if (g_regions[i].compactible)
        {
            ClearRegionBitmap(g_completeBitmap, &g_regions[i]);
        }
    }

    Region* dest = nullptr;
    uint8_t* cursor = nullptr;
    int64_t moved = 0;
    for (size_t i = begin; i < end; i++)
    {
        Region* r = &g_regions[i];
        if (!r->compactible)
        {
            continue;
        }
        if (r->selfCompact)
        {
            MoveSelfCompact(r);
            continue;
        }
        if (dest == nullptr)
        {
            dest = r;
            cursor = r->start;
        }
        // The same walk as PlanCompactSlice. The source of an object is never overwritten
        // before it moves: everything moved before it ends at or before its new address,
        // which is at or before its old one. Other slices only touch their own regions.
        ForEachMarkedObject(g_markingBitmap, r, [&](uint8_t* o)
        {
            size_t size = ObjectSize(o);
            if (cursor + size > RegionEnd(dest))
            {
                if (cursor != dest->compactTop)
                {
                    FatalError("Shenandoah GC: full GC moved objects differently than planned");
                }
                dest = &g_regions[m_nextCompactible[dest - g_regions]];
                cursor = dest->start;
            }
            uint8_t* header = o - ObjHeaderSize;
            if (cursor != header)
            {
                // The header too (hash code, sync block index).
                memmove(cursor, header, size);
                moved += (int64_t)size;
            }
            AtomicSetMark(g_completeBitmap, cursor + ObjHeaderSize);
            cursor += size;
        });
    }
    if ((dest != nullptr) && (cursor != dest->compactTop))
    {
        FatalError("Shenandoah GC: full GC moved objects differently than planned");
    }
    Interlocked::ExchangeAdd64(&g_stats.compactedBytes, moved);
}

void Heap::FinishCompaction()
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = r->kind;
        if ((kind == RegionKind::Free) || (kind == RegionKind::HumongousCont))
        {
            r->compactible = false;
            continue;
        }
        bool compacted = r->compactible;
        r->compactible = false;
        if (compacted)
        {
            if (r->compactTop == r->start)
            {
                FreeRegion(r);
                continue;
            }
            r->top = r->compactTop;
            r->liveBytes = (size_t)(r->top - r->start);
        }
        else
        {
            // Not compacted: the marks become the complete marking, and the dead objects
            // free objects (their types may be unloaded after this collection).
            memcpy(RegionBitmap(g_completeBitmap, r), RegionBitmap(g_markingBitmap, r), BitmapWordsPerRegion * sizeof(uint64_t));
        }
        r->tams = r->top;
        r->markTams = r->top;
        r->newObjectsTop = r->top;
        r->newObjectsScanned = r->top;
        r->updateWatermark = r->start;
        r->chunkCount = 0;
        r->inCset = false;
        if (!compacted && (kind != RegionKind::HumongousStart) && (r->top > r->start))
        {
            CoalesceDeadSpace(r);
        }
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
        o = FindPreviousMarked(g_completeBitmap, r, p);
        if ((o == nullptr) || (p >= o + ObjectSizeMaybeForwarded(o)))
        {
            FatalError("Shenandoah GC: interior pointer into a dead object of the collection set");
        }
    }
    return ResolveCsetObject(o) + (p - o);
}

// The to-space copy of a live cset object (evacuated now during evacuation).
uint8_t* Heap::ResolveCsetObject(uint8_t* o)
{
    uintptr_t mtWord = VolatileLoad((uintptr_t*)o);
    if ((mtWord & ForwardedBit) != 0)
    {
        return (uint8_t*)(mtWord & ~(uintptr_t)3);
    }
    if (VolatileLoad(&g_evacuationInProgress))
    {
        return g_heap->EvacuateObject(o);
    }
    if (g_heap->m_inFullGC)
    {
        // Not evacuated (out of memory): the object stays where it is.
        return o;
    }
    fprintf(stderr, "[shenandoah] reference to unforwarded %p\n", (void*)o);
    FatalError("Shenandoah GC: reference to an unforwarded object of the collection set");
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
    g_heap->m_staleRoots++;
    g_stats.staleRoots++;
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

// Pause only: updates (at final mark: evacuates and updates) every root that refers to the
// cset.
void Heap::UpdateRoots(bool countStaleRoots)
{
    ScanContext sc;
    sc.promotion = FALSE;
    sc.thread_number = 0;
    sc.thread_count = 1;

    // Stacks. At final update refs a frame may legitimately still hold a from-space
    // reference: in fully interruptible code a thread can stop between loading a reference
    // from the heap and passing it through the load reference barrier. Such roots are
    // updated like any other and counted (GCShenStats); what detects a reference used
    // without the barrier is the from-space poisoning of GCShenVerify.
    GCScan::GcScanRoots(countStaleRoots ? &CountStaleRootCallback : &RelocateCallback,
                        max_generation, max_generation, &sc);

    // Handles (all kinds, including the sync block cache's weak references).
    GCScan::GcScanHandles(&RelocateCallback, max_generation, max_generation, &sc);

    m_finalizeQueue.ForEachRegistered([&](Object** pp) { RelocateCallback(pp, &sc, 0); });
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { RelocateCallback(pp, &sc, 0); });
}

//------------------------------------------------------------------------------------------
// Verification (GCShenVerify=1)
//------------------------------------------------------------------------------------------

// Pause only: checks the live objects (outside the cset) and their references.
void Heap::VerifyHeap(const char* when)
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind == RegionKind::Free) || (r->kind == RegionKind::HumongousCont) || r->inCset)
        {
            continue;
        }
        ForEachLiveObject(r, [when](uint8_t* o, size_t size)
        {
            if (IsForwarded(o))
            {
                fprintf(stderr, "[shenandoah] verify %s: %p\n", when, (void*)o);
                FatalError("Shenandoah GC verify: forwarded object outside of the collection set");
            }
            MethodTable* mt = ObjectMT(o);
            if (!mt->SanityCheck())
            {
                fprintf(stderr, "[shenandoah] verify %s: %p\n", when, (void*)o);
                FatalError("Shenandoah GC verify: invalid MethodTable");
            }
            if (!mt->ContainsGCPointers())
            {
                return;
            }
            GCDescEnumerateRefSlots(mt, o, size, [when, o](uint8_t** slot)
            {
                uint8_t* value = *slot;
                if ((value == nullptr) || !InHeap(value))
                {
                    return;
                }
                Region* target = RegionOf(value);
                if ((target->kind == RegionKind::Free) || (target->kind == RegionKind::HumongousCont) || target->inCset)
                {
                    fprintf(stderr, "[shenandoah] verify %s: object %p, slot %p, value %p, region kind %d, cset %d\n",
                        when, (void*)o, (void*)slot, (void*)value, (int)target->kind, (int)target->inCset);
                    FatalError("Shenandoah GC verify: reference to a free region or to the collection set");
                }
                if (!ObjectMT(value)->SanityCheck())
                {
                    fprintf(stderr, "[shenandoah] verify %s: object %p, slot %p, value %p\n", when, (void*)o, (void*)slot, (void*)value);
                    FatalError("Shenandoah GC verify: reference to an invalid object");
                }
            });
        });
    }
}

// Final mark, after the weak references are cleared: every object a marked object or a
// root refers to is marked.
void Heap::VerifyMarking()
{
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        if ((r->kind == RegionKind::Free) || (r->kind == RegionKind::HumongousCont))
        {
            continue;
        }
        ForEachMarkedObject(g_markingBitmap, r, [](uint8_t* o)
        {
            MethodTable* mt = ObjectMT(o);
            if (!mt->SanityCheck())
            {
                fprintf(stderr, "[shenandoah] verify marking: %p\n", (void*)o);
                FatalError("Shenandoah GC verify: marked object with an invalid MethodTable");
            }
            if (mt->ContainsGCPointers())
            {
                GCDescEnumerateRefSlots(mt, o, ObjectSize(o), [o](uint8_t** slot)
                {
                    uint8_t* value = *slot;
                    if ((value != nullptr) && InHeap(value) && !IsMarkedIn(g_markingBitmap, value))
                    {
                        fprintf(stderr, "[shenandoah] verify marking: object %p (MT %p), slot %p refers to unmarked %p\n",
                            (void*)o, (void*)ObjectMT(o), (void*)slot, (void*)value);
                        FatalError("Shenandoah GC verify: a marked object refers to an unmarked object");
                    }
                });
            }
            if (mt->Collectible())
            {
                uint8_t* loaderAllocator = GCToEEInterface::GetLoaderAllocatorObjectForGC((Object*)o);
                if ((loaderAllocator != nullptr) && InHeap(loaderAllocator) && !IsMarkedIn(g_markingBitmap, loaderAllocator))
                {
                    FatalError("Shenandoah GC verify: the loader allocator of a marked object is not marked");
                }
            }
        });
    }

    ScanContext sc;
    sc.promotion = FALSE;
    sc.thread_number = 0;
    sc.thread_count = 1;
    GCScan::GcScanRoots(&VerifyRootMarkedCallback, max_generation, max_generation, &sc);
    m_finalizeQueue.ForEachRegistered([&](Object** pp) { VerifyRootMarkedCallback(pp, &sc, 0); });
    m_finalizeQueue.ForEachFinalizable([&](Object** pp) { VerifyRootMarkedCallback(pp, &sc, 0); });
}

void Heap::VerifyRootMarkedCallback(Object** ppObject, ScanContext* sc, uint32_t flags)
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
    if (!IsMarkedIn(g_markingBitmap, o))
    {
        fprintf(stderr, "[shenandoah] verify marking: root %p (flags 0x%x) refers to unmarked %p\n",
            (void*)ppObject, flags, (void*)o);
        FatalError("Shenandoah GC verify: a root refers to an unmarked object");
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
    GCToOSInterface::GetMemoryStatus(m_physicalRestricted ? m_physicalMemory : 0, &load, &available, nullptr);
    return load;
}

// The bytes in use by generation: 2 the regular regions, the large object heap the humongous ones.
void Heap::HeapSizesByGeneration(uint64_t* sizes)
{
    for (int i = 0; i < total_generation_count; i++)
    {
        sizes[i] = 0;
    }
    for (size_t i = 0; i < g_regionCount; i++)
    {
        Region* r = &g_regions[i];
        RegionKind kind = r->kind;
        if (kind == RegionKind::HumongousStart)
        {
            sizes[loh_generation] += (uint64_t)(r->top - r->start);
        }
        else if ((kind != RegionKind::Free) && (kind != RegionKind::HumongousCont))
        {
            sizes[max_generation] += (uint64_t)(r->top - r->start);
        }
    }
}

// At the end of a cycle, after its last pause.
void Heap::RecordGCInfo(bool concurrent)
{
    LastGCInfo info = {};
    info.index = m_cycleIndex;
    info.generation = max_generation;
    info.concurrent = concurrent;
    info.compaction = true;   // the cycles evacuate or compact
    uint64_t sizes[total_generation_count];
    HeapSizesByGeneration(sizes);
    for (int i = 0; i < total_generation_count; i++)
    {
        info.genSize[i][0] = m_cycleGenSizeBefore[i];
        info.genSize[i][1] = sizes[i];
        info.heapSize += sizes[i];
    }
    info.committed = m_committedBytes;
    info.promoted = m_liveAfterLastGC;
    info.finalizable = m_finalizeQueue.FinalizableCount();
    info.memoryLoad = GetMemoryLoad();
    info.pause100ns[0] = m_cyclePause100ns[0];
    info.pause100ns[1] = m_cyclePause100ns[1];
    // The pause time of the cycle against the time since the end of the previous one.
    int64_t now = GCToOSInterface::QueryPerformanceCounter();
    if ((m_lastCycleEndForPauseTicks != 0) && (now > m_lastCycleEndForPauseTicks))
    {
        double elapsedMicros = (double)(now - m_lastCycleEndForPauseTicks) * 1000000.0 / (double)m_qpf;
        info.pausePercentage = min(100.0, (double)(info.pause100ns[0] + info.pause100ns[1]) / 10.0 * 100.0 / elapsedMicros);
    }
    m_lastCycleEndForPauseTicks = now;

    SpinLockHolder holder(&m_gcInfoLock);
    if (concurrent)
    {
        m_lastBackgroundGC = info;
    }
    else
    {
        m_lastFullBlockingGC = info;
    }
}

void Heap::GetMemoryInfo(uint64_t* highMemLoadThresholdBytes, uint64_t* totalAvailableMemoryBytes,
                         uint64_t* lastRecordedMemLoadBytes, uint64_t* lastRecordedHeapSizeBytes,
                         uint64_t* lastRecordedFragmentationBytes, uint64_t* totalCommittedBytes,
                         uint64_t* promotedBytes, uint64_t* pinnedObjectCount,
                         uint64_t* finalizationPendingCount, uint64_t* index, uint32_t* generation,
                         uint32_t* pauseTimePct, bool* isCompaction, bool* isConcurrent,
                         uint64_t* genInfoRaw, uint64_t* pauseInfoRaw, int kind)
{
    LastGCInfo info = {};   // ephemeral: none
    {
        SpinLockHolder holder(&m_gcInfoLock);
        if (kind == gc_kind_full_blocking)
        {
            info = m_lastFullBlockingGC;
        }
        else if (kind == gc_kind_background)
        {
            info = m_lastBackgroundGC;
        }
        else if (kind == gc_kind_any)
        {
            info = (m_lastBackgroundGC.index > m_lastFullBlockingGC.index) ? m_lastBackgroundGC : m_lastFullBlockingGC;
        }
    }

    uint64_t physical = m_physicalMemory;
    *highMemLoadThresholdBytes = physical * 90 / 100;
    *totalAvailableMemoryBytes = (m_hardLimit != 0) ? m_hardLimit : physical;
    *lastRecordedMemLoadBytes = physical * info.memoryLoad / 100;
    *lastRecordedHeapSizeBytes = info.heapSize;
    *lastRecordedFragmentationBytes = 0;
    *totalCommittedBytes = info.committed;
    *promotedBytes = info.promoted;
    *pinnedObjectCount = 0;
    *finalizationPendingCount = info.finalizable;
    *index = info.index;
    *generation = info.generation;
    *pauseTimePct = (uint32_t)(info.pausePercentage * 100);
    *isCompaction = info.compaction;
    *isConcurrent = info.concurrent;
    int n = 0;
    for (int i = 0; i < total_generation_count; i++)
    {
        genInfoRaw[n++] = info.genSize[i][0];   // size before
        genInfoRaw[n++] = 0;                    // fragmentation before
        genInfoRaw[n++] = info.genSize[i][1];   // size after
        genInfoRaw[n++] = 0;                    // fragmentation after
    }
    // TimeSpan units (100 ns).
    pauseInfoRaw[0] = info.pause100ns[0];
    pauseInfoRaw[1] = info.pause100ns[1];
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
        ForEachLiveObject(r, [&](uint8_t* o, size_t size)
        {
            if (keepGoing)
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
    if ((req->Version < GC_BARRIER_REQUIREMENTS_VERSION) || !Shen::g_config.concurrent)
    {
        // Without the barriers every cycle completes in one pause.
        Shen::g_config.concurrent = false;
        req->Flags = GC_BARRIER_FLAG_NONE;
        return;
    }
    req->Flags = GC_BARRIER_FLAG_LOAD_REFERENCE;
    req->GcState = &Shen::g_gcState;
    req->LoadReferenceBarrierSlow = &Shen::LrbSlowEntry;
    req->LoadReferenceBarrierBulkCopy = &Shen::LrbBulkCopyEntry;
}
