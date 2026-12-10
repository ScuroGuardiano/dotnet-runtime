// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "configuration.h"
#include "gcheaputilities.h"
#include "appdomain.hpp"
#include "hostinformation.h"

#include "../gc/env/gcenv.ee.h"
#include "../gc/env/gctoeeinterface.standalone.inl"
#include <minipal/log.h>

// These globals are variables used within the GC and maintained
// by the EE for use in write barriers. It is the responsibility
// of the GC to communicate updates to these globals to the EE through
// GCToEEInterface::StompWriteBarrierResize and GCToEEInterface::StompWriteBarrierEphemeral.
GPTR_IMPL_INIT(uint32_t, g_card_table,      nullptr);
GPTR_IMPL_INIT(uint8_t,  g_lowest_address,  nullptr);
GPTR_IMPL_INIT(uint8_t,  g_highest_address, nullptr);
GVAL_IMPL_INIT(GCHeapType, g_heap_type,     GC_HEAP_INVALID);
uint8_t* g_ephemeral_low  = (uint8_t*)1;
uint8_t* g_ephemeral_high = (uint8_t*)~0;
uint8_t* g_region_to_generation_table = nullptr;
uint8_t  g_region_shr = 0;
bool g_region_use_bitwise_write_barrier = false;

#ifdef FEATURE_MANUALLY_MANAGED_CARD_BUNDLES
uint32_t* g_card_bundle_table = nullptr;
#endif

// This is the global GC heap, maintained by the VM.
GPTR_IMPL(IGCHeap, g_pGCHeap);

GcDacVars g_gc_dac_vars;
GPTR_IMPL(GcDacVars, g_gcDacGlobals);

#ifdef FEATURE_USE_SOFTWARE_WRITE_WATCH_FOR_GC_HEAP

uint8_t* g_write_watch_table = nullptr;
bool g_sw_ww_enabled_for_gc_heap = false;

#endif // FEATURE_USE_SOFTWARE_WRITE_WATCH_FOR_GC_HEAP

GVAL_IMPL_INIT(ee_alloc_context, g_global_alloc_context, {});

thread_local ee_alloc_context::PerThreadRandom ee_alloc_context::t_random = PerThreadRandom();

enum GC_LOAD_STATUS {
    GC_LOAD_STATUS_BEFORE_START,
    GC_LOAD_STATUS_START,
    GC_LOAD_STATUS_DONE_LOAD,
    GC_LOAD_STATUS_GET_VERSIONINFO,
    GC_LOAD_STATUS_CALL_VERSIONINFO,
    GC_LOAD_STATUS_DONE_VERSION_CHECK,
    GC_LOAD_STATUS_GET_INITIALIZE,
    GC_LOAD_STATUS_LOAD_COMPLETE
};

// Load status of the GC. If GC loading fails, the value of this
// global indicates where the failure occurred.
GC_LOAD_STATUS g_gc_load_status = GC_LOAD_STATUS_BEFORE_START;

// The version of the GC that we have loaded.
VersionInfo g_gc_version_info;

// The module that contains the GC.
PTR_VOID g_gc_module_base;

// Load reference barrier state. See gcheaputilities.h and docs/design/features/shenandoah-gc.md.
static uint32_t s_gc_lrb_state_none = 0;
volatile uint32_t* g_gc_lrb_state = &s_gc_lrb_state_none;
GcLoadReferenceBarrierSlowFn g_gc_lrb_slow = nullptr;
GcLoadReferenceBarrierBulkCopyFn g_gc_lrb_bulk_copy = nullptr;

bool GCHeapUtilities::s_useThreadAllocationContexts;

// GC entrypoints for the linked-in GC. These symbols are invoked
// directly if we are not using a standalone GC.
extern "C" void LOCALGC_CALLCONV GC_VersionInfo(/* Out */ VersionInfo* info);
extern "C" HRESULT LOCALGC_CALLCONV GC_Initialize(
    /* In  */ IGCToCLR* clrToGC,
    /* Out */ IGCHeap** gcHeap,
    /* Out */ IGCHandleManager** gcHandleManager,
    /* Out */ GcDacVars* gcDacVars
);

#ifndef DACCESS_COMPILE

PTR_VOID GCHeapUtilities::GetGCModuleBase()
{
    assert(g_gc_module_base);
    return g_gc_module_base;
}

namespace
{
// This block of code contains all of the state necessary to handle incoming
// EtwCallbacks before the GC has been initialized. This is a tricky problem
// because EtwCallbacks can appear at any time, even when we are just about
// finished initializing the GC.
//
// The below lock is taken by the "main" thread (the thread in EEStartup) and
// the "ETW" thread, the one calling EtwCallback. EtwCallback may or may not
// be called on the main thread.
DangerousNonHostedSpinLock g_eventStashLock;

GCEventLevel g_stashedLevel = GCEventLevel_None;
GCEventKeyword g_stashedKeyword = GCEventKeyword_None;
GCEventLevel g_stashedPrivateLevel = GCEventLevel_None;
GCEventKeyword g_stashedPrivateKeyword = GCEventKeyword_None;

BOOL g_gcEventTracingInitialized = FALSE;

// FinalizeLoad is called by the main thread to complete initialization of the GC.
// At this point, the GC has provided us with an IGCHeap instance and we are preparing
// to "publish" it by assigning it to g_pGCHeap.
//
// This function can proceed concurrently with StashKeywordAndLevel below.
void FinalizeLoad(IGCHeap* gcHeap, IGCHandleManager* handleMgr, PTR_VOID pGcModuleBase)
{
    g_pGCHeap = gcHeap;

    {
        DangerousNonHostedSpinLockHolder lockHolder(&g_eventStashLock);

        // Ultimately, g_eventStashLock ensures that no two threads call ControlEvents at any
        // point in time.
        g_pGCHeap->ControlEvents(g_stashedKeyword, g_stashedLevel);
        g_pGCHeap->ControlPrivateEvents(g_stashedPrivateKeyword, g_stashedPrivateLevel);
        g_gcEventTracingInitialized = TRUE;
    }

    g_pGCHandleManager = handleMgr;
    g_gcDacGlobals = &g_gc_dac_vars;
    g_gc_load_status = GC_LOAD_STATUS_LOAD_COMPLETE;
    g_gc_module_base = pGcModuleBase;
    LOG((LF_GC, LL_INFO100, "GC load successful\n"));

    StressLog::AddModule((uint8_t*)pGcModuleBase);
}

void StashKeywordAndLevel(bool isPublicProvider, GCEventKeyword keywords, GCEventLevel level)
{
    DangerousNonHostedSpinLockHolder lockHolder(&g_eventStashLock);
    if (!g_gcEventTracingInitialized)
    {
        if (isPublicProvider)
        {
            g_stashedKeyword = keywords;
            g_stashedLevel = level;
        }
        else
        {
            g_stashedPrivateKeyword = keywords;
            g_stashedPrivateLevel = level;
        }
    }
    else
    {
        if (isPublicProvider)
        {
            g_pGCHeap->ControlEvents(keywords, level);
        }
        else
        {
            g_pGCHeap->ControlPrivateEvents(keywords, level);
        }
    }
}

#ifdef FEATURE_STANDALONE_GC
HMODULE LoadStandaloneGc(LPCWSTR libFileName, LPCWSTR libFilePath)
{
    LIMITED_METHOD_CONTRACT;
    HMODULE result = nullptr;

    if (libFilePath)
    {
        return CLRLoadLibrary(libFilePath);
    }

    //
    // This is not a security feature.
    // The libFileName originates either from an environment variable or from the runtimeconfig.json
    // These are trusted locations, and therefore even if it is a relative path, there is no security risk.
    //
    // However, users often don't know the absolute path to their coreclr module, especially on production.
    // Therefore we allow referencing it from an arbitrary location through libFilePath instead. Users, however
    // are warned that they should keep the file in a secure location such that it cannot be tampered.
    //
    if (!ValidateModuleName(libFileName))
    {
        LOG((LF_GC, LL_INFO100, "Invalid GC name found %s\n", libFileName));
        return nullptr;
    }

    // The APP_CONTEXT_BASE_DIRECTORY is always set by the host. In cases
    // where the runtime is activated as a component, the base directory
    // will be an empty string. If the base directory is an empty string, skip it.
    SString appBase;
    if (HostInformation::GetProperty("APP_CONTEXT_BASE_DIRECTORY", appBase)
        && u16_strlen(appBase.GetUnicode()) != 0)
    {
        PathString libPath = appBase.GetUnicode();
        libPath.Append(libFileName);

        LOG((LF_GC, LL_INFO100, "Loading standalone GC from appBase %s\n", libPath.GetUTF8()));

        LPCWSTR libraryName = libPath.GetUnicode();
        result = CLRLoadLibrary(libraryName);
    }

    if (result == nullptr)
    {
        // Look for the standalone GC module next to the clr binary
        PathString libPath;
        IfFailThrow(GetClrModuleDirectory(libPath));
        libPath.Append(libFileName);

        LOG((LF_GC, LL_INFO100, "Loading standalone GC by coreclr %s\n", libPath.GetUTF8()));

        LPCWSTR libraryName = libPath.GetUnicode();
        result = CLRLoadLibrary(libraryName);
    }

    return result;
}
#endif // FEATURE_STANDALONE_GC

#ifdef FEATURE_STANDALONE_GC
// The standalone GC module, if one was loaded.
HMODULE g_gc_standalone_module = nullptr;
#endif // FEATURE_STANDALONE_GC

// Loads and initializes a standalone GC, given the path to the GC
// that we should load. Returns S_OK on success and the failed HRESULT
// on failure.
//
// See Documentation/design-docs/standalone-gc-loading.md for details
// on the loading protocol in use here.
HRESULT LoadAndInitializeGC(LPCWSTR standaloneGCName, LPCWSTR standaloneGCPath)
{
    LIMITED_METHOD_CONTRACT;

#ifndef FEATURE_STANDALONE_GC
    LOG((LF_GC, LL_FATALERROR, "EE not built with the ability to load standalone GCs"));
    return E_FAIL;
#else
    HMODULE hMod = LoadStandaloneGc(standaloneGCName, standaloneGCPath);
    g_gc_standalone_module = hMod;
    if (!hMod)
    {
        HRESULT err = GetLastError();
#ifdef LOGGING
        LPCWSTR standaloneGCNameLogging = standaloneGCName ? standaloneGCName : W("");
        LPCWSTR standaloneGCPathLogging = standaloneGCPath ? standaloneGCPath : W("");
        MAKE_UTF8PTR_FROMWIDE(standaloneGCNameUtf8, standaloneGCNameLogging);
        MAKE_UTF8PTR_FROMWIDE(standaloneGCPathUtf8, standaloneGCPathLogging);
        LOG((LF_GC, LL_FATALERROR, "Load of %s or %s failed\n", standaloneGCNameUtf8, standaloneGCPathUtf8));
#endif // LOGGING
        return __HRESULT_FROM_WIN32(err);
    }

    // a standalone GC dispatches virtually on GCToEEInterface, so we must instantiate
    // a class for the GC to use.
    IGCToCLR* gcToClr = new (nothrow) standalone::GCToEEInterface();
    if (!gcToClr)
    {
        return E_OUTOFMEMORY;
    }

    g_gc_load_status = GC_LOAD_STATUS_DONE_LOAD;
    GC_VersionInfoFunction versionInfo = (GC_VersionInfoFunction)GetProcAddress(hMod, "GC_VersionInfo");
    if (!versionInfo)
    {
        HRESULT err = GetLastError();
        LOG((LF_GC, LL_FATALERROR, "Load of `GC_VersionInfo` from standalone GC failed\n"));
        return __HRESULT_FROM_WIN32(err);
    }

    g_gc_load_status = GC_LOAD_STATUS_GET_VERSIONINFO;
    g_gc_version_info.MajorVersion = EE_INTERFACE_MAJOR_VERSION;
    g_gc_version_info.MinorVersion = 0;
    g_gc_version_info.BuildVersion = 0;
    versionInfo(&g_gc_version_info);
    g_gc_load_status = GC_LOAD_STATUS_CALL_VERSIONINFO;

    if (g_gc_version_info.MajorVersion < GC_INTERFACE_MAJOR_VERSION)
    {
        LOG((LF_GC, LL_FATALERROR, "Loaded GC has incompatible major version number (expected at least %d, got %d)\n",
            GC_INTERFACE_MAJOR_VERSION, g_gc_version_info.MajorVersion));
        return E_FAIL;
    }

    if ((g_gc_version_info.MajorVersion == GC_INTERFACE_MAJOR_VERSION) &&
        (g_gc_version_info.MinorVersion < GC_INTERFACE_MINOR_VERSION))
    {
        LOG((LF_GC, LL_INFO100, "Loaded GC has lower minor version number (%d) than EE was compiled against (%d)\n",
            g_gc_version_info.MinorVersion, GC_INTERFACE_MINOR_VERSION));
    }

    LOG((LF_GC, LL_INFO100, "Loaded GC identifying itself with name `%s`\n", g_gc_version_info.Name));
    g_gc_load_status = GC_LOAD_STATUS_DONE_VERSION_CHECK;
    GC_InitializeFunction initFunc = (GC_InitializeFunction)GetProcAddress(hMod, "GC_Initialize");
    if (!initFunc)
    {
        HRESULT err = GetLastError();
        LOG((LF_GC, LL_FATALERROR, "Load of `GC_Initialize` from standalone GC failed\n"));
        return __HRESULT_FROM_WIN32(err);
    }

    g_gc_load_status = GC_LOAD_STATUS_GET_INITIALIZE;
    IGCHeap* heap;
    IGCHandleManager* manager;
    HRESULT initResult = initFunc(gcToClr, &heap, &manager, &g_gc_dac_vars);
    if (initResult == S_OK)
    {
        PTR_VOID pGcModuleBase;

#if TARGET_WINDOWS
        pGcModuleBase = (PTR_VOID)hMod;
#else
        pGcModuleBase = (PTR_VOID)PAL_GetSymbolModuleBase((PVOID)initFunc);
#endif

        FinalizeLoad(heap, manager, pGcModuleBase);
    }
    else
    {
        LOG((LF_GC, LL_FATALERROR, "GC initialization failed with HR = 0x%X\n", initResult));
    }

    return initResult;
#endif // FEATURE_STANDALONE_GC
}

// Initializes a non-standalone GC. The protocol for initializing a non-standalone GC
// is similar to loading a standalone one, except that the GC_VersionInfo and
// GC_Initialize symbols are linked to directory and thus don't need to be loaded.
//
// The major and minor versions are still checked in debug builds - it must be the case
// that the GC and EE agree on a shared version number because they are built from
// the same sources.
HRESULT InitializeDefaultGC()
{
    LIMITED_METHOD_CONTRACT;

    LOG((LF_GC, LL_INFO100, "Standalone GC location not provided, using provided GC\n"));

    g_gc_load_status = GC_LOAD_STATUS_DONE_LOAD;
    GC_VersionInfo(&g_gc_version_info);
    g_gc_load_status = GC_LOAD_STATUS_CALL_VERSIONINFO;

    // the default GC builds with the rest of the EE. By definition, it must have been
    // built with the same interface version.
    assert(g_gc_version_info.MajorVersion == GC_INTERFACE_MAJOR_VERSION);
    assert(g_gc_version_info.MinorVersion == GC_INTERFACE_MINOR_VERSION);
    g_gc_load_status = GC_LOAD_STATUS_DONE_VERSION_CHECK;

    IGCHeap* heap;
    IGCHandleManager* manager;
    HRESULT initResult = GC_Initialize(nullptr, &heap, &manager, &g_gc_dac_vars);
    if (initResult == S_OK)
    {
        FinalizeLoad(heap, manager, GetClrModuleBase());
    }
    else
    {
        LOG((LF_GC, LL_FATALERROR, "GC initialization failed with HR = 0x%X\n", initResult));
    }


    return initResult;
}

//------------------------------------------------------------------------------------------
// Load reference barrier negotiation.
//------------------------------------------------------------------------------------------

// With GCForceLoadBarriers the state word permanently says that the heap may contain
// forwarded objects, so every barrier executes the slow path, which only verifies the
// reference it is given. This exercises the whole barrier pipeline (JIT expansion,
// helper calls, GC info around them, ReadyToRun being disabled) with any GC.
uint32_t s_gc_lrb_state_forced = GC_STATE_HAS_FORWARDED;
bool s_gc_lrb_stats = false;
LONG64 s_gc_lrb_slow_calls = 0;
LONG64 s_gc_lrb_bulk_copy_calls = 0;

Object* LOCALGC_CALLCONV VerifyingLoadReferenceBarrierSlow(Object* obj)
{
    STATIC_CONTRACT_NOTHROW;
    STATIC_CONTRACT_GC_NOTRIGGER;
    STATIC_CONTRACT_MODE_COOPERATIVE;

    if (s_gc_lrb_stats)
    {
        InterlockedIncrement64(&s_gc_lrb_slow_calls);
    }

    // VM code copies object references during the stock GC's pauses too (GC callbacks),
    // when objects may be in the middle of being compacted: nothing to verify then.
    if (GCHeapUtilities::IsGCInProgress())
    {
        return obj;
    }

    // The fast path filters out null. Any other value must be a well-formed object.
    MethodTable* pMT = obj->GetGCSafeMethodTable();
    if ((pMT == nullptr) || !pMT->SanityCheck())
    {
        EEPOLICY_HANDLE_FATAL_ERROR_WITH_MESSAGE(COR_E_EXECUTIONENGINE,
            W("Load reference barrier: the loaded reference is not a valid object."));
    }

    return obj;
}

// The stock GC cannot find the object containing an interior pointer while other
// threads allocate, so with GCForceLoadBarriers the bulk copy barrier only counts the
// copies that a real load reference barrier GC would have to fix up.
void LOCALGC_CALLCONV CountingLoadReferenceBarrierBulkCopy(void* dest, const void* src, size_t len)
{
    STATIC_CONTRACT_NOTHROW;
    STATIC_CONTRACT_GC_NOTRIGGER;
    STATIC_CONTRACT_MODE_COOPERATIVE;

    if (s_gc_lrb_stats)
    {
        InterlockedIncrement64(&s_gc_lrb_bulk_copy_calls);
    }
}

void PrintLoadReferenceBarrierStats()
{
    minipal_log_print_error("[GC] load reference barrier slow path calls: %lld, bulk copies: %lld\n",
        (long long)VolatileLoad(&s_gc_lrb_slow_calls), (long long)VolatileLoad(&s_gc_lrb_bulk_copy_calls));
}

// Determines whether the loaded GC (or the GCForceLoadBarriers knob) requires a load
// reference barrier and, if so, sets up g_gc_lrb_state / g_gc_lrb_slow and disables
// everything that cannot honor the barrier. Called once, after the GC initialized.
HRESULT InitializeLoadReferenceBarrier()
{
    LIMITED_METHOD_CONTRACT;

    GcBarrierRequirements req = {};
    req.Version = GC_BARRIER_REQUIREMENTS_VERSION;

#ifdef FEATURE_STANDALONE_GC
    if (g_gc_standalone_module != nullptr)
    {
        GC_GetBarrierRequirementsFunction getRequirements =
            (GC_GetBarrierRequirementsFunction)GetProcAddress(g_gc_standalone_module, "GC_GetBarrierRequirements");
        if (getRequirements != nullptr)
        {
            getRequirements(&req);
        }
    }
#endif // FEATURE_STANDALONE_GC

    if ((req.Flags & ~(uint32_t)GC_BARRIER_FLAG_LOAD_REFERENCE) != 0)
    {
        LOG((LF_GC, LL_FATALERROR, "GC requires unknown barriers (flags 0x%x)\n", req.Flags));
        return E_FAIL;
    }

    if ((req.Flags & GC_BARRIER_FLAG_LOAD_REFERENCE) != 0)
    {
        if ((req.GcState == nullptr) || (req.LoadReferenceBarrierSlow == nullptr) ||
            (req.LoadReferenceBarrierBulkCopy == nullptr))
        {
            LOG((LF_GC, LL_FATALERROR, "GC requires a load reference barrier but did not provide its state or slow paths\n"));
            return E_FAIL;
        }
    }
    else if (CLRConfig::GetConfigValue(CLRConfig::EXTERNAL_GCForceLoadBarriers) != 0)
    {
        req.Flags = GC_BARRIER_FLAG_LOAD_REFERENCE;
        req.GcState = &s_gc_lrb_state_forced;
        req.LoadReferenceBarrierSlow = &VerifyingLoadReferenceBarrierSlow;
        req.LoadReferenceBarrierBulkCopy = &CountingLoadReferenceBarrierBulkCopy;
        s_gc_lrb_stats = CLRConfig::GetConfigValue(CLRConfig::EXTERNAL_GCLoadBarrierStats) != 0;
    }

    if ((req.Flags & GC_BARRIER_FLAG_LOAD_REFERENCE) == 0)
    {
        return S_OK;
    }

    // Every way of executing managed code must honor the barrier, or the heap is
    // silently corrupted. Refuse to start instead.
#if !defined(TARGET_AMD64) || !defined(TARGET_UNIX)
    LOG((LF_GC, LL_FATALERROR, "Load reference barriers are only supported on linux-x64\n"));
    return E_FAIL;
#else
#ifdef FEATURE_INTERPRETER
    {
        CLRConfigStringHolder interpreter(CLRConfig::GetConfigValue(CLRConfig::EXTERNAL_Interpreter));
        LPCWSTR interpreterValue = interpreter;
        if ((interpreterValue != nullptr) && (interpreterValue[0] != W('\0')))
        {
            LOG((LF_GC, LL_FATALERROR, "Load reference barriers are not supported by the interpreter\n"));
            return E_FAIL;
        }
    }
#endif // FEATURE_INTERPRETER

    // Precompiled code is used only when compiled with load reference barriers
    // (READYTORUN_FLAG_LOAD_REFERENCE_BARRIERS, see ReadyToRunInfo::Initialize).

    g_gc_lrb_state = req.GcState;
    g_gc_lrb_slow = req.LoadReferenceBarrierSlow;
    g_gc_lrb_bulk_copy = req.LoadReferenceBarrierBulkCopy;

    if (s_gc_lrb_stats)
    {
        atexit(PrintLoadReferenceBarrierStats);
    }

    return S_OK;
#endif
}

} // anonymous namespace

// Loads (if necessary) and initializes the GC. If using a standalone GC,
// it loads the library containing it and dynamically loads the GC entry point.
// If using a non-standalone GC, it invokes the GC entry point directly.
HRESULT GCHeapUtilities::LoadAndInitialize()
{
    LIMITED_METHOD_CONTRACT;

    // When running on a single-proc Intel system, it's more efficient to use a single global
    // allocation context for SOH allocations than to use one for every thread.
#if (defined(TARGET_X86) || defined(TARGET_AMD64)) && !defined(TARGET_UNIX)
#if DEBUG
    bool useGlobalAllocationContext = (CLRConfig::GetConfigValue(CLRConfig::INTERNAL_GCUseGlobalAllocationContext) != 0);
#else
    bool useGlobalAllocationContext = false;
#endif
    s_useThreadAllocationContexts = !useGlobalAllocationContext && (IsServerHeap() || ::g_SystemInfo.dwNumberOfProcessors != 1 || CPUGroupInfo::CanEnableGCCPUGroups());
#else
    s_useThreadAllocationContexts = true;
#endif

    // we should only call this once on startup. Attempting to load a GC
    // twice is an error.
    assert(g_pGCHeap == nullptr);

    // we should not have attempted to load a GC already. Attempting a
    // load after the first load already failed is an error.
    assert(g_gc_load_status == GC_LOAD_STATUS_BEFORE_START);
    g_gc_load_status = GC_LOAD_STATUS_START;

    LPCWSTR standaloneGCName = Configuration::GetKnobStringValue(W("System.GC.Name"), CLRConfig::EXTERNAL_GCName);
    LPCWSTR standaloneGCPath = Configuration::GetKnobStringValue(W("System.GC.Path"), CLRConfig::EXTERNAL_GCPath);
    g_gc_dac_vars.major_version_number = GC_INTERFACE_MAJOR_VERSION;
    g_gc_dac_vars.minor_version_number = GC_INTERFACE_MINOR_VERSION;
    HRESULT hr;
    if (!standaloneGCName && !standaloneGCPath)
    {
        hr = InitializeDefaultGC();
    }
    else
    {
        hr = LoadAndInitializeGC(standaloneGCName, standaloneGCPath);
    }

    if (SUCCEEDED(hr))
    {
        hr = InitializeLoadReferenceBarrier();
    }

    return hr;
}

void GCHeapUtilities::RecordEventStateChange(bool isPublicProvider, GCEventKeyword keywords, GCEventLevel level)
{
    CONTRACTL {
      MODE_ANY;
      NOTHROW;
      GC_NOTRIGGER;
      CAN_TAKE_LOCK;
    } CONTRACTL_END;

    StashKeywordAndLevel(isPublicProvider, keywords, level);
}

#endif // DACCESS_COMPILE
