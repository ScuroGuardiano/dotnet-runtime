# Testy forka Shenandoah

Plan: `docs/design/features/shenandoah-gc.md`.

## Co jest testowane

`LrbSmoke` — deterministyczny program ćwiczący wszystkie ścieżki, którymi referencja z heapu
trafia do kodu zarządzanego, obsługiwane przez JIT (L1–L4): pola, tablice (też wielowymiarowe
i kowariantne), kopie struktur z referencjami (heap→lokal, argumenty na stosie i w rejestrach,
zwrot przez bufor, kopie przez `ref`), delegaty (zamknięte, closures, statyczne, multicast,
wiele argumentów na stosie, kolejność NRE dla `null`), `Interlocked` na referencjach (w tym
`null`, który JIT normalnie intrinsyfikuje), statyki i `[ThreadStatic]`, słabe referencje,
`ConditionalWeakTable`, `GCHandle`, kolekcje/LINQ, async, wątki z presją alokacji, nietypowane
kopie masowe heap→stos (`Span<T>.CopyTo`, `List<T>.CopyTo`, unbox `Nullable<T>`) oraz CAS pod
kontencją z GC.

`run-smoke.sh` porównuje wynik z oficjalnym runtime w trybach:

| tryb | co sprawdza |
|---|---|
| `fork-plain` | fork bez barier zachowuje się jak oryginał |
| `fork-lrb` | `DOTNET_GCForceLoadBarriers=1`: każdy load przez LRB (weryfikujące MT), kod R2R bez barier odrzucany (JIT) |
| `fork-lrb-gcstress-gen0` | j.w. + bardzo częste GC (poprawność GC info wokół wywołań barier) |
| `fork-lrb-fullopts` / `minopts` / `osr` | różne poziomy optymalizacji JIT |
| `fork-lrb-server-gc` | Server GC |
| `checked-jit-*` | Checked JIT (asserty), `JitStress`, losowe dzielenie drzew |

## Budowanie i uruchamianie

```bash
# natywne VM + JIT (bez feedów dnceng i bez SDK)
./src/coreclr/build-runtime.sh -x64 -release -component runtime -component jit
./src/coreclr/build-runtime.sh -x64 -checked -component jit
# test (dowolne SDK .NET 10, runtime 10.0.15 musi być zainstalowany)
dotnet build -c Release src/tests/shenandoah/LrbSmoke -o /tmp/lrbsmoke
src/tests/shenandoah/run-smoke.sh /opt/dotnet artifacts/bin/coreclr/linux.x64.Release /tmp/lrbsmoke/LrbSmoke.dll artifacts/bin/coreclr/linux.x64.Checked
```

Fork jest nakładany na oficjalny runtime **tej samej wersji** (10.0.15), więc
`System.Private.CoreLib.dll` z paczki pasuje do VM.

## Shenandoah-style GC (`libclrgcshen.so`)

`run-smoke.sh` also runs the smoke test on the region-based evacuating GC built from
`src/coreclr/gc/shenandoah` (copied into the fork overlay and loaded with `DOTNET_GCName`), and on
the official runtime with `DOTNET_GCPath` pointing at the built library. The cycles run concurrently
with the mutator by default where the runtime negotiates the load reference barrier (the fork); on
the official runtime, or with `GCShenConcurrent=0`, every cycle completes in one pause and the GC
needs no barriers. Knobs (hexadecimal, like every GC setting):

| Knob | Meaning |
|---|---|
| `DOTNET_GCShenStats=1` | print cycle, evacuation, barrier and pause statistics at exit (stderr) |
| `DOTNET_GCShenVerify=1` | verify the heap at the start and the end of every cycle and the marking at final mark, poison from-space copies and check them at final update refs |
| `DOTNET_GCShenAggressive=1` | evacuate every region that has garbage |
| `DOTNET_GCShenConcurrent=0` | every cycle in a single pause on the thread that needs it. The default (`1`, needs the load reference barrier, i.e. the forked runtime) runs the cycles concurrently with the mutator on a GC control thread: concurrent marking (software write watch), concurrent evacuation (the load reference barrier evacuates too) and concurrent reference updating. An explicit `1` on a runtime that does not negotiate barriers is ignored with a message. `GCShenConcurrentWindow` is an alias |
| `DOTNET_GCShenInducedConcurrent=1` | `GC.Collect` waits for a concurrent cycle (default: it finishes the running cycle and runs one in a single pause) |
| `DOTNET_GCShenStwMark=1` | mark in a single pause, evacuate and update references concurrently |
| `DOTNET_GCShenContinuous=1` | start the next cycle as soon as the previous one ends (stress) |
| `DOTNET_GCShenPhaseDelayMs=N` | sleep N ms before every concurrent phase and yield often during it (stress: the mutator runs longer in every phase) |
| `DOTNET_GCShenTrace=1` | log the cycles and their phases (stderr) |
| `DOTNET_GCShenAdaptive=0` | concurrent mode: start a cycle only when the allocation budget is spent or the free regions run low (default: also when the allocation rate predicts that they will run out before a cycle started now ends) |
| `DOTNET_GCShenConcNewObjectsMB=N` | concurrent mode: mark the objects allocated during marking concurrently (after a short pause, in up to 4 rounds) when more than N MB were allocated (default 8; `0`: always; a negative value: never, final mark does it) |
| `DOTNET_GCShenFull=1` | every cycle is a full GC (stop-the-world mark-compact; otherwise only the fallback when allocations fail after a regular cycle or the evacuation runs out of memory, and `GC.Collect` with `compacting`/`Aggressive`/low memory) |
| `DOTNET_GCShenEvacOOMStress=N` | make the evacuation of every cycle run out of memory after 1 to N copies (pseudo-random; stress for the out-of-memory protocol and the full GC that ends such a cycle) |
| `DOTNET_GCShenParallelThreads=N` | GC threads in the pauses (default: the number of CPUs, at most 8) |
| `DOTNET_GCShenConcThreads=N` | GC threads in the concurrent phases (default: a quarter of the pause threads, at least 1) |
| `DOTNET_GCShenPacing=0` | concurrent mode: no allocation pacing. By default a thread that takes a new allocation chunk while a cycle runs waits (at most 10 ms each time) when the heap allocated since the cycle started is ahead of the cycle's expected progress, so the free regions last until the cycle ends instead of the threads stalling until it does |
| `DOTNET_GCShenFullSliceRegions=N` | full GC: plan and move the objects in slices of contiguous regions, one per pause thread, each with at least N regions (4 MB) of live objects (default 8; `0`: a slice per pause thread whatever the live size, for the tests) |
| `DOTNET_GCShenUncommitDelayMs=N` | return the free regions to the OS N ms after they were freed (default 5000; `0`: at the end of the cycle that freed them; `-1`: never). `GC.Collect` with `GCCollectionMode.Aggressive` or low memory returns all of them at the end of its cycle |
| `DOTNET_GCShenNoProgressThreshold=N` | GC overhead limit: after N full GCs in a row without progress, a failed allocation throws `OutOfMemoryException` without another collection (default 5; `0`: never; OpenJDK: `ShenandoahNoProgressThreshold`) |
| `DOTNET_GCShenCriticalFreePercent=N` | a cycle makes progress if it leaves at least N% of the heap free above the evacuation reserve; a full GC also does if the program allocated N% of the heap since the previous one (default 1; OpenJDK: `ShenandoahCriticalFreeThreshold`) |
| `DOTNET_JitLoadRefBarrierFastPath=0` | JIT (linux-x64): call the load reference barrier helper for every reference load instead of testing the GC state inline first |
| `DOTNET_GCShenVerify=2` | also report stack roots still pointing into the collection set at final update refs (legal in fully interruptible code, informational) |

The `shen-conc*` modes run the concurrent cycles with `GCShenVerify=1`: from-space copies are
poisoned, so a reference that missed the load reference barrier (JIT or C++ VM code) makes the run
fail (crash, `NullReferenceException`, wrong output) or is reported at final update refs, and a
marking or reference updating error is reported by the verification. To find a missed barrier,
run the failing mode with
`DOTNET_EnableCrashReport=1 DOTNET_DbgEnableMiniDump=1` and symbolize the crashing frames of the
JSON crash report with `addr2line` on `libcoreclr.so.dbg`, or disassemble the managed method with
`DOTNET_JitDisasm` (an access to a field loaded without a following
`CORINFO_HELP_LOAD_REF_BARRIER` call is the bug).

### GcBench

`GcBench` (`dotnet build -c Release src/tests/shenandoah/GcBench -o /tmp/gcbench`) keeps a live set of
small object chains that worker threads replace (and check) all the time, and measures the
throughput, the stops seen by a probe thread (GC pauses and allocation stalls) and the slowest
worker operations: `dotnet GcBench.dll [live MB = 256] [seconds = 20] [worker threads = 2] [events]`.
With `events` an in-process `EventListener` also counts the GC events of the runtime
(`GCStart_V2`, `GCEnd_V1`, `GCHeapStats_V2`, `GCTriggered`). It exits with 100 when every check
passed.

### ReadBench

`ReadBench` (`dotnet build -c Release src/tests/shenandoah/ReadBench -o /tmp/readbench`) measures
the cost of the load reference barrier in read-heavy loops (array of references, `List<T>`, a binary
tree, `Dictionary<TKey, TValue>`) outside of GC cycles: `dotnet ReadBench.dll [seconds per test = 3]
[nodes = 4096]`, in ns per operation. Compare the fork in the default (concurrent) mode with
`DOTNET_GCShenConcurrent=0`, where the GC needs no barriers and the JIT emits none, and with
`DOTNET_JitLoadRefBarrierFastPath=0`. It exits with 100 when every check passed.

## Tests of the dotnet/runtime test tree (`runtime-tests`)

The test tree (`src/tests`) is built by the Arcade SDK from the dnceng feeds. `runtime-tests`
builds its projects with a plain .NET 10 SDK and nuget.org only instead: the test projects are
evaluated as they are (`CLRTest*` properties, `issues.targets`, the conditions for linux-x64
CoreCLR), with `Directory.Build.props`/`.targets` of `runtime-tests` in place of the tree's ones
(xunit from nuget.org, `CoreCLRTestLibrary` referenced by every test). As in the tree,
`XUnitWrapperGenerator` (`src/tests/Common`) generates the `Main` of the C# tests from their
`[Fact]` methods and their filter attributes (`ActiveIssue`, `ConditionalFact`, `SkipOnCoreClr`...).
Those come from `Microsoft.DotNet.XUnitExtensions`, which only the dnceng feeds have: `build`
fetches its sources at the commit `eng/Version.Details.xml` pins (VMR `dotnet/dotnet`) and builds
it. An IL test without `.entrypoint` (in the tree, a library called by a merged runner) is built as
a library and run by `ShenILRunner` (`tools/ILRunner.cs`), which applies the same rules by
reflection. Merged test runners are not built: their tests run one by one, each in its own process.
The native test components (the CMake projects under `src/tests`, e.g. the P/Invoke targets of
`JIT/jit64/hfa`, `callconv`, `StructABI`) are built first, as `src/tests/build.sh` does
(`eng/native/gen-buildsys.sh`, clang), into `<out>/native`; each test copies the libraries of its
`CMakeProjectReference` from there. An IL project next to a C# project of the same name (its
reference source) is built into `<name>_il` and reported as `<test>_il`.
`build` needs nuget.org, github.com, cmake and clang, and builds the projects in batches
(`BATCH=<n>`, default 600: one MSBuild run over the ~6500 JIT projects grows past 6 GB).

```bash
cd src/tests/shenandoah/runtime-tests
# describe and build every project under src/tests/GC (into /tmp/rt), and the exclusions of issues.targets
./run-runtime-tests.sh build /tmp/rt GC
# or the JIT tests (src/tests/JIT is not in the default sparse checkout: git sparse-checkout add src/tests/JIT)
./run-runtime-tests.sh build /tmp/jit JIT
# run the priority 0 tests on the fork overlay with Shenandoah, 2 at a time
JOBS=2 ./run-runtime-tests.sh run /tmp/rt /tmp/overlay shen DOTNET_GCName=libclrgcshen.so
```

`run` writes `<out>/results/<name>.txt` (`<test> PASS|FAIL|TIMEOUT|SKIP <exit code> <seconds>
[reason]`) and the output of each test to `<out>/logs/<name>/`. Settings: `PRIORITY=1` (also the
priority 1 tests, among them the GCSimulator configurations), `LONG=1` (the long-running GC tests),
`FILTER=<regex>` (test paths), `FILTER_OUT=<regex>` (test paths left out), `TIMEOUT=<seconds>` (default 600), `JOBS=<n>`,
`CORERUN=<path>` (default `artifacts/bin/coreclr/linux.x64.Release/corerun`: with the framework of
the runtime under test it makes `CORE_ROOT`, for the tests that start `corerun` themselves). More than 2 jobs can
run out of memory on a small machine (the GC tests size their heaps from the physical memory).
`SKIP=<regex>` at `build` leaves projects out (default `/GC/Stress/`, the reliability framework
driven by its own configuration).

## ReadyToRun z barierami (`crossgen2/`, `r2r/`)

Kod R2R jest używany tylko wtedy, gdy jego bariery pasują do GC: obraz skompilowany
`crossgen2 --load-reference-barriers` ma flagę `READYTORUN_FLAG_LOAD_REFERENCE_BARRIERS` i jest
przyjmowany tylko przy wymaganym LRB (współbieżny Shenandoah, `GCForceLoadBarriers`), a obraz bez
niej tylko bez LRB. Odrzucony obraz działa dalej, tylko z JIT. `DOTNET_ReadyToRunLogFile=<plik>`
zapisuje decyzję dla każdego modułu (`load reference barriers do not match the GC`).

```bash
# crossgen2 z tego repozytorium, zwykłym SDK i z nuget.org (bez Arcade); potrzebuje
# libjitinterface_x64.so i libclrjit_unix_x64_x64.so z buildu natywnego (nagłówek skryptu)
src/tests/shenandoah/crossgen2/build-crossgen2.sh
# dane PGO jak w oficjalnym buildzie: dotnet-pgo z tego repozytorium, paczka
# optimization.linux-x64.MIBC.Runtime (wersja z eng/Version.Details.props) z publicznego feedu
# dnceng, scalona do StandardOptimizationData.mibc; sieć musi przepuszczać pkgs.dev.azure.com
# i host blobów, na który feed przekierowuje pobieranie (*.vsblob.vsassets.io)
src/tests/shenandoah/crossgen2/build-dotnet-pgo.sh
src/tests/shenandoah/crossgen2/get-mibc.sh /tmp/mibc
# framework 10.0.15 z barierami (~75 s na 4 rdzeniach; wejście może już być R2R); z MIBC jak
# oficjalny build (-m <mibc> --embed-pgo-data), bez MIBC bez danych PGO
MIBC=/tmp/mibc/StandardOptimizationData.mibc \
    src/tests/shenandoah/crossgen2/compile-framework.sh /opt/dotnet/shared/Microsoft.NETCore.App/10.0.15 /tmp/fxlrb
# dodatkowe opcje crossgen2 po katalogu wyjściowym, np. adres słowa stanu wczytywany przed
# pętlami (etap 14, domyślnie wyłączone): ... /tmp/fxlrb --codegenopt JitLoadRefBarrierHoistState=1
# smoke także z tym frameworkiem (tryby r2r-*: obrazy przyjęte/odrzucone zgodnie z GC)
LRB_FRAMEWORK=/tmp/fxlrb src/tests/shenandoah/run-smoke.sh /opt/dotnet artifacts/bin/coreclr/linux.x64.Release /tmp/lrbsmoke/LrbSmoke.dll
# statyk-struktura spoza version bubble (fixup FieldAddress) pod współbieżnym GC;
# <overlay> = fork nałożony na 10.0.15 z frameworkiem z /tmp/fxlrb
src/tests/shenandoah/r2r/run-r2r-statics.sh <overlay>
```

`r2r/StaticsTest` sprawdza jedyną ścieżkę R2R, w której VM sam czyta referencję z heapu dla
skompilowanego kodu: helper adresu statyku typu wartościowego spoza version bubble
(`DynamicHelpers::CreateReturnIndirConst`). Box takiego statyku jest przy wymaganym LRB
alokowany w POH, inaczej zapisy przez adres kopii from-space giną (bez poprawki: 28% inkrementacji
utraconych, a `GCShenVerify` zgłasza zapis do from-space).
