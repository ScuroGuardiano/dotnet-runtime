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
completes in one pause, so the GC needs no barriers. Knobs (hexadecimal, like every GC setting):

| Knob | Meaning |
|---|---|
| `DOTNET_GCShenStats=1` | print cycle, evacuation, barrier and pause statistics at exit (stderr) |
| `DOTNET_GCShenVerify=1` | verify the heap, poison from-space copies and check them at pause 2 |
| `DOTNET_GCShenAggressive=1` | evacuate every region that has garbage |
| `DOTNET_GCShenConcurrentWindow=1` | experimental: run the mutator between the two pauses (load reference barrier; unsafe until the VM audit, stage 4) |
