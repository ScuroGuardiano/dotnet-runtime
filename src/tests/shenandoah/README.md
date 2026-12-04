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
| `fork-lrb` | `DOTNET_GCForceLoadBarriers=1`: każdy load przez LRB (weryfikujące MT), R2R wyłączone |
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
the official runtime with `DOTNET_GCPath` pointing at the built library: by default every cycle
completes in one pause (unless `GCShenConcurrent=1`), so the GC needs no barriers. Knobs (hexadecimal, like every GC setting):

| Knob | Meaning |
|---|---|
| `DOTNET_GCShenStats=1` | print cycle, evacuation, barrier and pause statistics at exit (stderr) |
| `DOTNET_GCShenVerify=1` | verify the heap at the start and the end of every cycle and the marking at final mark, poison from-space copies and check them at final update refs |
| `DOTNET_GCShenAggressive=1` | evacuate every region that has garbage |
| `DOTNET_GCShenConcurrent=1` | run the cycles concurrently with the mutator on a GC control thread: concurrent marking (software write watch), concurrent evacuation (the load reference barrier evacuates too) and concurrent reference updating (needs the load reference barrier, i.e. the forked runtime; ignored with a message on a runtime that does not negotiate barriers). `GCShenConcurrentWindow=1` is an alias |
| `DOTNET_GCShenInducedConcurrent=1` | `GC.Collect` waits for a concurrent cycle (default: it finishes the running cycle and runs one in a single pause) |
| `DOTNET_GCShenStwMark=1` | mark in a single pause, evacuate and update references concurrently |
| `DOTNET_GCShenContinuous=1` | start the next cycle as soon as the previous one ends (stress) |
| `DOTNET_GCShenPhaseDelayMs=N` | sleep N ms before every concurrent phase and yield often during it (stress: the mutator runs longer in every phase) |
| `DOTNET_GCShenTrace=1` | log the cycles and their phases (stderr) |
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
