# Shenandoah dla CoreCLR — plan (fork `dotnet/runtime`, baza `v10.0.15`)

Status: **etap 1 ukończony** (infrastruktura barier, L1–L4), patrz §6. Platforma docelowa prototypu: **linux-x64**.
Pozostałe architektury: kod ma kompilować się wszędzie, ale tryb LRB jest odrzucany
przy starcie poza linux-x64 (patrz „Bramka bezpieczeństwa").

## 0. Cel i definicja „Shenandoah"

Shenandoah (OpenJDK, JEP 189) to regionowy GC, który **kompaktuje współbieżnie z mutatorem**:
pauzy nie zależą od rozmiaru heapu. Kluczowe mechanizmy:

| Mechanizm | OpenJDK | Ten fork |
|---|---|---|
| Heap | regiony stałego rozmiaru, humongous dla dużych obiektów | to samo (nowy standalone GC `libclrgcshen.so`) |
| Marking | współbieżny, SATB (pre-write barrier) | współbieżny, **incremental update** na istniejącym *software write-watch* (patrz §2.1) |
| Ewakuacja | współbieżna, mutator ewakuuje sam przez LRB | to samo |
| Bariera odczytu | Load Reference Barrier przy każdym load referencji | **nowa** — JIT + helpery VM + audyt C++ VM |
| Forwarding | w mark word | w slocie MethodTable (bity niskie), patrz §3.3 |
| Update refs | współbieżny, potem pauza final-update-refs | to samo + doskanowanie stron z write-watch |

Źródła: Flood i in., PPPJ 2016 (doi:10.1145/2972206.2972210); JEP 189; R. Kennke,
„Shenandoah GC in JDK 13, Part 1: Load reference barriers" (Red Hat Developer, 2019).

## 1. Fazy cyklu GC (docelowo)

```
[init-mark STW]  -> skan korzeni (stosy, handle, statyki w handle'ach), włącz write-watch, gc_state=MARKING
 concurrent mark -> trace z mark bitmapą per region, TAMS per region (alokacje po TAMS = żywe)
 concurrent preclean -> ponowny skan stron brudnych wg write-watch (zmniejsza final-mark)
[final-mark STW] -> skan korzeni + brudnych stron, finalizacja, słabe handle, dependent handles,
                    wybór collection set (cset) z pominięciem regionów z pinami,
                    ewakuacja korzeni, gc_state=EVACUATION|HAS_FORWARDED
 concurrent evac -> wątki GC kopiują żywe obiekty z cset; mutator robi to samo w LRB (wyścig CAS-em)
[init-update-refs STW] (krótka) -> gc_state=UPDATE_REFS|HAS_FORWARDED, reset write-watch
 concurrent update-refs -> poprawianie pól heapu (CAS F->T) do update-watermark regionu
[final-update-refs STW] -> korzenie + strony brudne od init-update-refs, gc_state=0, zwrot regionów cset
```
Degenerated GC (STW dokończenie bieżącego cyklu) i Full GC (STW mark-compact) jako fallback
przy porażce alokacji/ewakuacji — tak jak w Shenandoah.

## 2. Bariery — co i gdzie

### 2.1 Marking: dlaczego incremental-update, a nie SATB

SATB wymaga zalogowania **starej** wartości przy *każdym* nadpisaniu referencji w heapie,
w tym zapisach `null`. W CoreCLR wiele ścieżek nadpisuje sloty referencji bez bariery:
- JIT pomija barierę dla zapisu `null` i obiektów frozen (`GCInfo::gcIsWriteBarrierCandidate`),
- `SpanHelpers.ClearWithReferences` / `Array.Clear` zerują sloty jako `nint`,
- inicjalizacja bloków (`InitBlk`) struktur z referencjami w heapie,
- kod C++ VM.

Natomiast **post-write barrier + software write-watch** (`FEATURE_USE_SOFTWARE_WRITE_WATCH_FOR_GC_HEAP`,
włączone na x64/arm64) jest już utrzymywany przez *wszystkie* ścieżki zapisu referencji (JIT, memmove
z referencjami, VM) — dokładnie na nim opiera się dzisiejszy background GC. Zapisy `null` nie
muszą być widoczne dla incremental-update. Koszt: final-mark musi doskanować brudne strony —
łagodzone współbieżnym preclean (jak `revisit_written_pages` w BGC).

SATB zostaje jako opcjonalny etap 7 (wymaga zmian w CoreLib i JIT).

### 2.2 Load Reference Barrier (LRB)

Niezmiennik (strong to-space invariant): **mutator nigdy nie używa wskaźnika z from-space**.
Każda referencja wczytana z pamięci, która może być heapem, przechodzi przez
`LRB(obj)`: jeśli `gc_state & HAS_FORWARDED` i `obj` w cset → zwróć forwardee (ewakuuj, jeśli trzeba).

Miejsca, w których wartość referencji „wchodzi" do mutatora z heapu:

| # | Źródło | Gdzie obsłużone |
|---|---|---|
| L1 | `GT_IND<ref>` (pola, elementy tablic, statyki, `Unsafe.As`, `GCHandle.InternalGet`) | JIT, faza `fgInsertLoadReferenceBarriers` (po morph/opt, przed GC polls) |
| L2 | kopie struktur z GC refami z heapu do lokali/argumentów/returnów (`GT_BLK`) | JIT, ta sama faza: kopia do temp + LRB każdego slotu GC |
| L3 | `_target` delegata ładowany w `Lowering::LowerDelegateInvoke` | JIT, lowering: wywołanie LRB wstawione przed `PUTARG_*` |
| L4 | `Interlocked.CompareExchange/Exchange` na `object` | JIT nie intrinsyfikuje (zawsze FCALL), VM: bariera CAS (§2.3) |
| L5 | `JIT_ByRefWriteBarrier` (CpObj z nieznanym celem — może trafić na stos) | konstrukcyjnie: źródło CpObj to zawsze lokal po fazie LRB (`noway_assert` w codegen) |
| L6 | kod C++ VM czytający pola obiektów (mirrory `object.h`, statyki, sync blocki, refleksja, …) | audyt VM, etap 4 |
| L7 | kod prekompilowany (ReadyToRun) | **wyłączony** gdy LRB aktywne |
| L8 | ręcznie pisane stuby asm czytające referencje | audyt linux-x64: brak (etap 2) |
| L10 | nietypowane kopie masowe heap→stos/native (`Span<T>.CopyTo`, unbox `Nullable<T>`, `CopyValueClass`) | VM `InlinedMemmoveGCRefsHelper` → `GcBarrierRequirements::LoadReferenceBarrierBulkCopy` (GC zna układ obiektu źródłowego) |
| L9 | runtime async (`CORJIT_FLAG_ASYNC`, faza po rationalize) | nieobsługiwane — odrzucane |

Kopie *heap→heap* (memmove z referencjami, `ASSIGN_BYREF` do heapu, `MemberwiseClone`) mogą
przenieść wskaźnik from-space do innego obiektu. Jest to dopuszczalne: heap może zawierać
wskaźniki from-space do końca update-refs, a każdy odczyt przejdzie przez LRB. Wyścig z
concurrent update-refs zamyka final-update-refs: doskanowanie stron brudnych wg write-watch
(te ścieżki zawsze go aktualizują).

Byrefy (interior pointers): nie mogą leżeć w heapie, więc pochodzą z (a) korzeni — poprawianych
w pauzach — albo (b) obiektów już po LRB (to-space). Wymagany: wyszukiwacz początku obiektu
dla interior pointerów w regionach cset (pauzy) — patrz §3.4.

### 2.3 Bariera CAS

`CAS(addr, cmp, new)` może fałszywie zawieść, gdy `*addr` = kopia from-space obiektu `cmp`.
Gorzej: wynik po LRB == `cmp`, więc wywołujący uzna sukces. Algorytm (jak w OpenJDK):
```
loop:
  w = cas(addr, cmp, new)
  if w == cmp: return w
  if !(state & HAS_FORWARDED) or w == null or cmp == null: return LRB(w)
  if LRB(w) != cmp: return LRB(w)       // prawdziwa porażka
  cas(addr, w, cmp)                     // self-heal slotu; ignoruj wynik
  goto loop
```

### 2.4 Bramka bezpieczeństwa

LRB aktywne ⇒ (a) każda metoda JIT-owana z `CORJIT_FLAG_GC_LOAD_BARRIERS`, (b) R2R wyłączone,
(c) brak interpretera, (d) linux-x64. Złamanie dowolnego warunku = fail-fast przy starcie,
nigdy cicha korupcja heapu.

## 3. Standalone GC `libclrgcshen.so`

### 3.1 Negocjacja z EE
Nowy, opcjonalny eksport biblioteki GC:
```c
extern "C" void GC_GetBarrierRequirements(GcBarrierRequirements* req);
```
Brak symbolu ⇒ klasyczny GC, nic się nie zmienia (pełna zgodność z `libclrgc.so`).
Struktura zawiera: flagi wymaganych barier, wskaźnik na `gc_state`, slow path LRB i CAS.
Nie zmieniamy vtable `IGCHeap`.

### 3.2 Heap
Regiony 2^n (domyślnie 4 MB, konfigurowalne), mapa region→stan (empty, regular, humongous-start/cont,
pinned, cset, trash). Alokacja: `gc_alloc_context` (TLAB) z regionów; humongous bezpośrednio.
Mark bitmapa: 1 bit / 8 B, TAMS per region. Liveness per region → heurystyka wyboru cset.

### 3.3 Forwarding
Slot MethodTable (offset 0): `mt | 0b10` oznacza „forwarded, reszta to adres to-space".
Instalacja CAS-em po skopiowaniu. Bit 0 jest bitem markowania klasycznego GC — Shenandoah
go nie używa (osobna bitmapa), ale `GetGCSafeMethodTable` maskuje oba bity.

### 3.4 Interior pointers i piny
Przy pauzach: dla byrefów/pinned locali wyszukiwanie początku obiektu przez skan regionu od
startu (heap jest parsowalny po `fix_allocation_contexts`) z cache „brick" budowanym leniwie.
Regiony z obiektami przypiętymi (pinned locals, pinned handles, POH) nigdy nie trafiają do cset.

### 3.5 Interfejs `IGCHeap`
Pełna implementacja wymagana przez EE (alokacja, `GarbageCollect`, finalizacja, `IsPromoted`,
frozen segments, `GetGeneration` (zawsze 0 lub 2), statystyki, `DiagWalkHeap`, no-GC region → NYI z `E_NOTIMPL`).
Handle table: reuse `gchandletable.cpp` z istniejącego GC (kompilowane do naszej biblioteki).

## 4. Etapy

| Etap | Zakres | Kryterium ukończenia |
|---|---|---|
| **1** | Infrastruktura barier: flaga JIT, helper `CORINFO_HELP_LOAD_REF_BARRIER`, faza JIT (L1–L4), negocjacja GC↔EE, wyłączenie R2R, tryb `DOTNET_GCForceLoadBarriers=1` (LRB weryfikujące z klasycznym GC) | testy na oficjalnym 10.0.15 z podmienionym `libcoreclr`/`libclrjit`: zielone, licznik LRB > 0, brak różnic wyników; stress GC (`GCgen0size`) |
| 2 | L5 (asm), L8 audyt stubów linux-x64, bariera CAS w FCALL | j.w. + testy wielowątkowe CAS |
| 3 | `libclrgcshen.so`: regiony, alokacja, pauza 1 (STW mark + ewakuacja cset + korzenie), okno z `HAS_FORWARDED` (mutator przez LRB), pauza 2 (STW update-refs + weryfikacja korzeni) | aplikacje testowe działają na nowym GC |
| 4 | Audyt C++ VM (L6) + tryb weryfikacyjny: „poison from-space" (MT from-space → trujące MT, każde użycie bez LRB = natychmiastowy crash) | stress z ewakuacją w każdym cyklu |
| 5 | Współbieżny marking (write-watch), współbieżna ewakuacja, update-refs | pauzy niezależne od heapu na benchmarkach |
| 6 | Heurystyki (adaptive/static/aggressive/compact), pacing, degenerated/full fallback, ETW/EventPipe | |
| 7 | Optymalizacje: inline fast-path LRB w JIT, specjalna konwencja wywołania helpera, eliminacja redundantnych LRB, opcjonalnie SATB | |

## 5. Jak budować i testować (etap 1)

Feedy dnceng i `ci.dot.net` nie są potrzebne: budujemy tylko natywne `libcoreclr.so` i `libclrjit.so`
(`src/coreclr/build-runtime.sh -x64 -release -component runtime -component jit`) i nakładamy je na
oficjalny runtime 10.0.15 (ta sama wersja ⇒ zgodne `System.Private.CoreLib.dll`).
Szczegóły w `src/tests/shenandoah/README.md`.

## 6. Dziennik postępu

### Etap 1 — ukończony

Zaimplementowane:
- `gc/gcinterface.h`: `GcBarrierRequirements`, `GC_STATE_*`, opcjonalny eksport `GC_GetBarrierRequirements`.
- VM: negocjacja w `GCHeapUtilities::LoadAndInitialize` (`InitializeLoadReferenceBarrier`), bramka bezpieczeństwa
  (linux-x64, interpreter wyłączony), wyłączenie R2R, `GCHeapUtilities::LoadReferenceBarrier` dla kodu VM,
  helper `JIT_LoadReferenceBarrier`, flaga `CORJIT_FLAG_GC_LOAD_BARRIERS`, bariera CAS w
  `COMInterlocked::CompareExchangeObject` / LRB wyniku w `ExchangeObject`.
  Tryb testowy `DOTNET_GCForceLoadBarriers=1` (LRB weryfikujące MethodTable każdej wczytanej referencji),
  `DOTNET_GCLoadBarrierStats=1` (licznik na stderr przy wyjściu — uwaga: narzędzia traktujące stderr jako błąd, np. zadanie `Csc` w MSBuild, zgłoszą wtedy błąd).
- JIT: `CORINFO_HELP_LOAD_REF_BARRIER`, nowy GUID JIT-EE, faza `PHASE_INSERT_LOAD_REF_BARRIERS`
  (`jit/loadrefbarriers.cpp`, L1+L2), bariera `_target` w `Lowering::LowerDelegateInvoke` (L3),
  brak intrinsyfikacji `Interlocked` na referencjach (L4), odrzucanie metod runtime-async (L9).

Weryfikacja (`src/tests/shenandoah`):
- `LrbSmoke`: wynik identyczny z oficjalnym 10.0.15 w 14 trybach (plain, LRB, częste GC, FullOpts, MinOpts,
  OSR, Server GC, Checked JIT, `JitStress` 1/2/0x47/0x1000/0x2000, losowe dzielenie drzew); ~8,5 mln wywołań LRB na przebieg.
- MSBuild + Roslyn uruchomione na forku z `GCForceLoadBarriers=1` (~18 mln barier w samym `csc`) kompilują
  `LrbSmoke` do **bitowo identycznego** DLL jak oficjalny runtime.
- Przegląd asemblera: kopie struktur (bariera na każdym slocie `TYP_REF` wg układu GC), delegaty
  (LRB `_target` przed `PUTARG_*`, NRE dla `null` po ewaluacji argumentów).
- Błąd znaleziony przez Checked JIT i naprawiony: po `gtSplitTree` przeniesiony load miał nieaktualne flagi efektów ubocznych.

Ograniczenie tej weryfikacji: z klasycznym GC bariera jest tożsamością, więc testy dowodzą, że wstawianie barier
**nie psuje** kodu (GC info, rejestry, kolejność wyjątków), ale nie dowodzą **kompletności** (brak pominiętych loadów).
Kompletność sprawdzi tryb „poison from-space" w etapie 4.


### Etap 2 — ukończony
- **L5** (`JIT_ByRefWriteBarrier`): zamknięte konstrukcyjnie, bez zmian w asm. Faza LRB zamienia
  każdy load struktury spod adresu, który nie jest adresem lokala, na kopię do tempa, więc źródłem
  `CpObj` jest zawsze lokal. Pilnuje tego `noway_assert` w `genCodeForCpObj` (xarch): naruszenie
  oznacza nieudaną kompilację, a nie cichą kopię nieaktualnych referencji. Na linux-x64 stub jest
  wołany tylko z kodu JIT.
- **L8** (stuby asm linux-x64): przejrzane wszystkie `vm/amd64/*.S`. Żaden stub nie przekazuje do
  kodu zarządzanego referencji wczytanej z heapu.
  - Dispatch czyta tylko MethodTable obiektów, a te zawsze są to-space.
  - `DynamicHelper_ReturnIndirConst` służy wyłącznie R2R, które jest wyłączone.
  - `Load_*`/`Store_*` należą do interpretera, który jest odrzucany.
  - Statyki zwracają byrefy, z których JIT czyta z LRB.
- **L10 (nowe): nietypowane kopie masowe heap → stos/pamięć natywna.** Dotyczy
  `Buffer.Memmove<T>` (`Span<T>.CopyTo`, `List<T>.CopyTo`), rozpakowania `Nullable<T>` w
  `CastHelpers` i `CopyValueClass` w VM. Wszystkie te ścieżki przechodzą przez
  `InlinedMemmoveGCRefsHelper`, które nie zna typu, a w skopiowanym obszarze mogą być i referencje,
  i zwykłe liczby.
  - Nowe pole `GcBarrierRequirements::LoadReferenceBarrierBulkCopy(dest, src, len)` jest wołane,
    gdy cel leży poza heapem, źródło w heapie, a stan ma `HAS_FORWARDED`.
  - GC znajduje obiekt zawierający `src` i nakłada LRB na sloty celu odpowiadające slotom
    referencji. Walker GCDesc jest w `gc/gcdescenum.h`.
  - Wymaganie: znajdowanie obiektu musi być bezpieczne współbieżnie z alokacją (§3.4).
  - Kopie heap → heap nie potrzebują bariery (§2.2).
  - W trybie `GCForceLoadBarriers` stockowy GC nie umie bezpiecznie znaleźć obiektu poza pauzą,
    więc bariera tylko liczy wywołania.
- **CAS:** nowy test `cas-contention` (4 wątki, 20k CAS, `GC.Collect(0)` co 1024 iteracje) sprawdza
  niezmiennik „liczba sukcesów = suma inkrementów".
- **Testy:** nowy test `bulk-copies`; 15/15 trybów `run-smoke.sh` zielonych, około 9,1M wywołań
  LRB i 9 kopii masowych poza heap na przebieg.

### Następne kroki (etap 3)
`libclrgcshen.so`. Bariera ma działać z mutatorem już w etapie 3, więc cykl ma dwie pauzy:
1. **Pauza 1 (STW):**
   - mark z korzeni, finalizacja, weak/dependent handles, sync blocki;
   - „coalesce & fill" martwych zakresów obiektami free;
   - wybór cset (regiony bez pinów, z dużą ilością śmieci) i ewakuacja wszystkich żywych obiektów cset;
   - aktualizacja korzeni (stosy, handle, kolejka finalizacji);
   - start mutatora z `HAS_FORWARDED`.
2. **Okno:** heap zawiera wskaźniki from-space, każdy load przechodzi przez LRB, które tylko
   rozwiązuje forwarding.
3. **Pauza 2 (STW, update-refs):**
   - przejście po wszystkich obiektach poza cset i poprawienie slotów;
   - weryfikacja, że żaden korzeń nie wskazuje w cset (wykrywa pominięte LRB);
   - zwolnienie cset i wyczyszczenie `HAS_FORWARDED`.

Etap 5 zamienia wnętrza pauz na pracę współbieżną.
