# Shenandoah dla CoreCLR — plan (fork `dotnet/runtime`, baza `v10.0.15`)

Status: **etapy 1–14 ukończone** (bariery L1–L8, L10, L11 z inline fast path w JIT, także w kodzie ReadyToRun z barierami z crossgen2, kompilowanym z danymi PGO jak oficjalny framework, z opcjonalnym wczytaniem adresu słowa stanu przed pętlą; `libclrgcshen.so` z regionami, domyślnie współbieżnym markingiem, ewakuacją i update-refs, pacingiem alokacji, heurystyką adaptacyjną, wieloma wątkami GC i równoległym full GC jako fallbackiem; SATB odłożone; oficjalne testy `src/tests/GC` i `src/tests/JIT` przechodzą poza ograniczeniami środowiska i braku generacji; limit narzutu GC), patrz §6. Platforma docelowa prototypu: **linux-x64**.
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
[new-objects STW] (krótka, 0–4 razy) -> wycofanie kontekstów alokacji: regiony parsowalne do top
 concurrent new-objects -> mark + trace obiektów zaalokowanych w czasie markingu (do tego top)
[final-mark STW] -> obiekty zaalokowane od ostatniej rundy, korzenie + brudne strony, finalizacja, słabe handle, dependent handles,
                    wybór collection set (cset) z pominięciem regionów z pinami,
                    ewakuacja korzeni, gc_state=EVACUATION|HAS_FORWARDED
 concurrent evac -> wątki GC kopiują żywe obiekty z cset; mutator robi to samo w LRB (wyścig CAS-em)
[init-update-refs STW] (krótka) -> koniec ewakuacji (LRB tylko rozwiązuje forwarding), update-watermark = top
 concurrent update-refs -> poprawianie pól heapu (CAS F->T) do update-watermark regionu
[final-update-refs STW] -> korzenie, gc_state=0, zwrot regionów cset
```
Degenerated GC (STW dokończenie bieżącego cyklu) i Full GC (STW mark-compact) jako fallback
przy porażce alokacji/ewakuacji — tak jak w Shenandoah (etap 6).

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

SATB był opcjonalną częścią etapu 7 i został odłożony (wymaga zmian w CoreLib i JIT; patrz
„Następne kroki").

### 2.2 Load Reference Barrier (LRB)

Niezmiennik (strong to-space invariant): **mutator nigdy nie używa wskaźnika z from-space**.
Każda referencja wczytana z pamięci, która może być heapem, przechodzi przez
`LRB(obj)`: jeśli `gc_state & HAS_FORWARDED` i `obj` w cset → zwróć forwardee (ewakuuj, jeśli trzeba).

Miejsca, w których wartość referencji „wchodzi" do mutatora z heapu:

| # | Źródło | Gdzie obsłużone |
|---|---|---|
| L1 | `GT_IND<ref>` (pola, elementy tablic, statyki, `Unsafe.As`, `GCHandle.InternalGet`) | JIT, faza `fgInsertLoadReferenceBarriers` (po morph/opt, przed GC polls); bez bariery, gdy wartość jest tylko porównywana z `null` (etap 7) |
| L2 | kopie struktur z GC refami z heapu do lokali/argumentów/returnów (`GT_BLK`) | JIT, ta sama faza: kopia do temp + LRB każdego slotu GC |
| L3 | `_target` delegata ładowany w `Lowering::LowerDelegateInvoke` | JIT, lowering: wywołanie LRB wstawione przed `PUTARG_*` |
| L4 | `Interlocked.CompareExchange/Exchange` na `object` | JIT nie intrinsyfikuje (zawsze FCALL), VM: bariera CAS (§2.3) |
| L5 | `JIT_ByRefWriteBarrier` (CpObj z nieznanym celem — może trafić na stos) | konstrukcyjnie: po fazie LRB źródło CpObj z celem poza stosem to zawsze lokal (`noway_assert` w codegen; kopia z heapu do tempa fazy idzie na stos zwykłymi `movsq`, etap 12) |
| L6 | kod C++ VM czytający pola obiektów (mirrory `object.h`, statyki, sync blocki, refleksja, …) | centralnie: `OBJECTREF`/`REF<T>` w release na linux-x64 to klasa z LRB (`USE_LRB_OBJECTREFS`, `vars.hpp`); surowe odczyty poprawione ręcznie (etap 4) |
| L11 | ładunki referencji z heapu, które JIT typuje jako `byref` (element tablicy statyk wątkowych w `fgExpandThreadLocalAccessForCall`) | JIT: przy wymaganym LRB ładunek ma typ `TYP_REF` (etap 4) |
| L7 | kod prekompilowany (ReadyToRun) | crossgen2 `--load-reference-barriers` (ta sama faza JIT, helper `READYTORUN_HELPER_LoadReferenceBarrier`), obraz z flagą `READYTORUN_FLAG_LOAD_REFERENCE_BARRIERS`; VM używa kodu obrazu tylko, gdy flaga zgadza się z wymaganiem GC (etap 11) |
| L8 | ręcznie pisane stuby asm czytające referencje | audyt linux-x64: brak (etap 2) |
| L10 | nietypowane kopie masowe z heapu (`Span<T>.CopyTo`, unbox `Nullable<T>`, `CopyValueClass`, `Array.Copy`, `MemberwiseClone`) do stosu, pamięci natywnej i heapu | VM `InlinedMemmoveGCRefsHelper` → `GcBarrierRequirements::LoadReferenceBarrierBulkCopy` (GC zna układ obiektu źródłowego; cel w heapie: CAS) |
| L9 | runtime async (`CORJIT_FLAG_ASYNC`, faza po rationalize) | nieobsługiwane — odrzucane |

Kopie *heap→heap* (memmove z referencjami: `Array.Copy`, `MemberwiseClone`, `CopyValueClass`)
mogłyby przenieść wskaźnik from-space do obiektu, którego concurrent update-refs nie odwiedzi
(zaalokowanego po init-update-refs) albo już odwiedził. Od etapu 6 bariera kopii masowych (L10)
obejmuje też cel w heapie, jak arraycopy/clone barrier w OpenJDK: wątek kopiujący zamienia
sloty from-space celu na to-space CAS-em, zanim dojdzie do safepointu. Mutator zapisuje więc do
heapu tylko referencje to-space, a update-refs nie potrzebuje write-watch. `ASSIGN_BYREF`
kopiuje zawsze z lokala, w którym LRB już zadziałało (L5). (Etapy 3–5 dopuszczały wskaźniki
from-space z takich kopii i doskanowywały strony brudne w final-update-refs, co przy
intensywnych zapisach zamieniało tę pauzę w skan prawie całego heapu.)

Byrefy (interior pointers): nie mogą leżeć w heapie, więc pochodzą z (a) korzeni — poprawianych
w pauzach — albo (b) obiektów już po LRB (to-space). Wymagany: wyszukiwacz początku obiektu
dla interior pointerów w regionach cset (pauzy) — patrz §3.4.

**Fast path (etap 7, linux-x64).** JIT sprawdza stan GC sam i woła helper tylko wtedy, gdy heap
może zawierać referencje do obiektów przeniesionych:

```
test byte ptr [rip+state], 2   ; CORINFO_EE_INFO::gcLoadBarrierState / gcLoadBarrierStateMask
je   DONE
call CORINFO_HELP_LOAD_REF_BARRIER   ; referencja w RAX na wejściu i na wyjściu
DONE:
```

Helper (`JIT_LoadReferenceBarrier`, asm) zachowuje wszystkie rejestry ogólne poza RAX, więc
dla alokatora rejestrów jest wywołaniem `NoGC` z wąskim kill setem (RAX + rejestry wektorowe,
maskowe i APX). Gdy słowo stanu jest poza zasięgiem 32-bitowego przesunięcia od kodu, JIT woła
helper bezwarunkowo (helper sprawdza stan sam).

Kod ReadyToRun nie zna adresu słowa stanu: czyta go z komórki importu, którą runtime wypełnia
przy ładowaniu obrazu (etap 12). Rejestr roboczy R11 jest wtedy w kill secie każdego wywołania
bariery:

```
mov  r11, qword ptr [rip+komórka]   ; CORINFO_EE_INFO::gcLoadBarrierStateIndirection
test byte ptr [r11], 2
je   DONE
call qword ptr [rip+komórka helpera]
DONE:
```

W pętli bez wywołań JIT może zamiast tego wczytać adres raz przed pętlą i podać go barierze
w R11 (etap 14, `JitLoadRefBarrierHoistState=1`; domyślnie wyłączone, bo w pomiarach było
wolniej).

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

LRB aktywne ⇒ (a) każda metoda JIT-owana z `CORJIT_FLAG_GC_LOAD_BARRIERS`, (b) kod R2R tylko z
obrazów z flagą `READYTORUN_FLAG_LOAD_REFERENCE_BARRIERS` (inne moduły są JIT-owane; etap 11),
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
Full GC kompaktuje je w obrębie regionu: obiekty przesuwają się wokół przypiętych (etap 8).

### 3.5 Interfejs `IGCHeap`
Pełna implementacja wymagana przez EE (alokacja, `GarbageCollect`, finalizacja, `IsPromoted`,
frozen segments, `GetGeneration` (zawsze 0 lub 2), statystyki, `DiagWalkHeap`; od etapu 8 także no GC
region, latency modes, `RefreshMemoryLimit`, `GetGCMemoryInfo` per rodzaj GC i uncommit).
Handle table: reuse `gchandletable.cpp` z istniejącego GC (kompilowane do naszej biblioteki).

## 4. Etapy

| Etap | Zakres | Kryterium ukończenia |
|---|---|---|
| **1** | Infrastruktura barier: flaga JIT, helper `CORINFO_HELP_LOAD_REF_BARRIER`, faza JIT (L1–L4), negocjacja GC↔EE, wyłączenie R2R, tryb `DOTNET_GCForceLoadBarriers=1` (LRB weryfikujące z klasycznym GC) | testy na oficjalnym 10.0.15 z podmienionym `libcoreclr`/`libclrjit`: zielone, licznik LRB > 0, brak różnic wyników; stress GC (`GCgen0size`) |
| 2 | L5 (asm), L8 audyt stubów linux-x64, bariera CAS w FCALL | j.w. + testy wielowątkowe CAS |
| 3 | `libclrgcshen.so`: regiony, alokacja, pauza 1 (STW mark + ewakuacja cset + korzenie), okno z `HAS_FORWARDED` (mutator przez LRB), pauza 2 (STW update-refs + weryfikacja korzeni) | aplikacje testowe działają na nowym GC |
| 4 | Audyt C++ VM (L6) + tryb weryfikacyjny: „poison from-space" (MT from-space → trujące MT, każde użycie bez LRB = natychmiastowy crash) | stress z ewakuacją w każdym cyklu |
| 5 | Współbieżny marking (write-watch), współbieżna ewakuacja, update-refs | pauzy niezależne od heapu na benchmarkach |
| 6 | Heurystyki (adaptive/static/aggressive/compact), pacing, degenerated/full fallback, wiele wątków GC, ETW/EventPipe, tryb współbieżny domyślny | pomiary GcBench vs klasyczny GC |
| 7 | Optymalizacje: inline fast-path LRB w JIT, specjalna konwencja wywołania helpera, eliminacja redundantnych LRB, pacing alokacji, równoległy full GC (SATB odłożone) | koszt LRB poza cyklem bliski zeru (ReadBench), brak stalli przy 1 GB żywych danych (GcBench) |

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
  wołany tylko z kodu JIT. (Etap 12: sama kopia z heapu do tempa fazy też bywa `CpObj`, z celem na
  stosie i bez stuba; `noway_assert` dopuszcza ją od tej pory.)
- **L8** (stuby asm linux-x64): przejrzane wszystkie `vm/amd64/*.S`. Żaden stub nie przekazuje do
  kodu zarządzanego referencji wczytanej z heapu.
  - Dispatch czyta tylko MethodTable obiektów, a te zawsze są to-space.
  - `DynamicHelper_ReturnIndirConst` służy wyłącznie R2R, które jest wyłączone. (Etap 11: R2R z
    barierami jest włączone, a ten helper czyta box statyku bez bariery, więc przy wymaganym LRB box
    trafia do POH.)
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

### Etap 3 — ukończony (tryb STW domyślny, okno eksperymentalne)

`src/coreclr/gc/shenandoah/shenheap.{h,cpp}` → `libclrgcshen.so` (target `clrgcshen` w
`gc/CMakeLists.txt`, tylko linux-x64; dzieli z klasycznym GC tablicę handli, `gcscan`, `gcconfig`,
ale nie `gc.cpp`). Uruchamianie: `DOTNET_GCName=libclrgcshen.so` (plik w katalogu runtime) albo
`DOTNET_GCPath=/ścieżka/libclrgcshen.so`.

- **Heap:** rezerwacja `clamp(2×RAM, 16 GB, 256 GB)` (albo `GCRegionRange`), regiony 4 MB
  (Free/Regular/Pinned(POH)/Humongous start+cont), bitmapa marków 1 bit / 8 B, karty i card bundles
  w pełni zacommitowane (bariera zapisu ich nie używa: `ephemeral_low = ephemeral_high = ~0`, ale
  helpery EE do bulk copy piszą karty), limit commitu = `GCHeapHardLimit` albo RAM.
- **Alokacja:** chunki 8 KB dla kontekstów alokacji (koniec kontekstu 16 B przed końcem chunka, więc
  przy wycofaniu zawsze jest miejsce na obiekt free), obiekty ≥ 4 KB/LOH bezpośrednio, ≥ 2 MB jako
  humongous; zerowanie poza lockiem i tylko w regionach używanych wcześniej; rejestracja
  finalizowalnych w `Alloc`; początki chunków zapisywane w regionie (dla wyszukiwania obiektu
  współbieżnie z alokacją). Budżet: `max(GCgen0size albo 32 MB, żywe po ostatnim cyklu)`.
- **Pauza 1:** wycofanie kontekstów, mark (kolejność jak w klasycznym GC: korzenie → f-reachable →
  handle → dependent handles → short weak → finalizacja → ponowny mark → long weak → sync blocki),
  zwolnienie martwych regionów, wybór cset (Regular, bez pinów, śmieci ≥ `GCShenGarbagePercent`
  (25), suma żywych ≤ (wolne − 1)·R/2 — zawsze się mieści), wypełnienie martwych przerw obiektami
  free, ewakuacja (kopia z nagłówkiem, forwarding `kopia | 0b10` w slocie MT), aktualizacja korzeni
  (stosy z interior pointerami, wszystkie handle, kolejki finalizacji), `tams = top`.
- **Pauza 2:** aktualizacja wszystkich slotów w regionach spoza cset, ponowna aktualizacja korzeni,
  zwolnienie cset.
- **Tryby:** domyślnie (`GCShenConcurrentWindow=0`) pauza 2 następuje od razu po pauzie 1 — GC nie
  żąda barier, więc **działa także na oficjalnym, niezmodyfikowanym runtime 10.0.15** (R2R włączone).
  `GCShenConcurrentWindow=1` zostawia mutator w oknie z `HAS_FORWARDED` (zamyka je wątek kontrolny po
  `GCShenWindowMs` (2) ms albo alokacja 1/`GCShenWindowBudgetDivisor` (4) budżetu).
- **Diagnostyka:** `GCShenStats=1` (statystyki na stderr przy wyjściu), `GCShenVerify=1` (weryfikacja
  heapu przed markiem i po pauzie 2, **zatruwanie from-space**: nagłówek i pola starej kopii →
  `0xBAADF00DBAADF00D`, w pauzie 2 sprawdzenie, że nikt nie pisał do starych kopii),
  `GCShenVerify=2` (dodatkowo wypisuje korzenie stosu wskazujące w cset w pauzie 2),
  `GCShenAggressive=1` (cset = każdy region ze śmieciami). Konserwatywne skanowanie stosu jest
  odrzucane przy starcie (konserwatywnych korzeni nie da się aktualizować).

Wyniki (`run-smoke.sh`, 22 tryby zielone): fork + nowy GC (domyślnie, verify+aggressive, budżet
512 KB, FullOpts, hard limit 256 MB) oraz **oficjalny runtime + nowy GC** (`GCPath`, też z verify):
~381 cykli na przebieg, ~740 regionów cset, ~100 MB ewakuowanych. Dodatkowo `dotnet build`
(MSBuild + Roslyn, oficjalne SDK 10.0.404) z nowym GC w trybach domyślnym, verify+aggressive i z
małym budżetem: kompilacja bez błędów, zbudowana aplikacja przechodzi testy.

Ustalenia z trybu z oknem (dlatego jest wyłączony domyślnie):
- LRB faktycznie pracuje: ~0,9–1,2 mln rozwiązań forwardingu na przebieg smoke testu, bariera
  bulk copy poprawia referencje (48 na przebieg); smoke test przechodzi w trybach domyślnym,
  FullOpts i aggressive.
- **Korzenie stosu wskazujące w cset w pauzie 2 są legalne:** w kodzie *fully interruptible*
  (np. Instrumented Tier0) wątek może się zatrzymać między `tmp = [heap]` a `tmp = LRB(tmp)`, a `tmp`
  jest raportowany jako żywy. Pauza 2 i tak go aktualizuje, więc to nie błąd; wykrywanie
  pominiętych barier robi zatruwanie from-space, nie weryfikacja korzeni.
- **L6 jest realne:** zatruwanie od razu znalazło `CastCache::TryGet` (VM czyta tablicę cache
  rzutowań przez `*s_pTableRef`, czyli surowo ze statyka w heapie), a w trybie MinOpts / z długim
  oknem crash przy formatowaniu stack trace wyjątku (kod VM czyta/pisze `_stackTrace` wyjątku
  surowo). Bez audytu VM okno grozi czytaniem nieaktualnych danych i **zgubionymi zapisami** do
  starych kopii.

### Etap 4 — ukończony (audyt VM, L6; okno nadal opcjonalne)

Narzędzie: **zatruwanie from-space** (`GCShenVerify=1` w trybie z oknem). Po ewakuacji w pauzie 1
nagłówek i pola starej kopii są nadpisywane wzorcem `0xBAADF00DBAADF00D` (zostaje tylko
forwarding pointer w slocie MT). Użycie nieaktualnej referencji kończy się więc od razu: odczyt
pola referencyjnego daje adres niekanoniczny (SIGSEGV z `si_code == SI_KERNEL`, raportowany przez
runtime jako `NullReferenceException`), a pauza 2 sprawdza, czy każda stara kopia nadal jest
nietknięta (zapis do niej = zgubiony zapis mutatora, `FatalError`).

Co zrobiono:
- **L6 centralnie:** na linux-x64 (`USE_LRB_OBJECTREFS` w `switches.h`) `OBJECTREF`/`REF<T>` jest
  także w release klasą (`OBJECTREF_IS_CLASS`, dotąd tylko z `USE_CHECKED_OBJECTREFS`), a bariera
  (`ObjectRefLoadBarrier` w `vars.hpp`: test `g_gc_lrb_state` + slow path GC) stoi w konstruktorze
  kopiującym, w przypisaniu, w `operator->`, w porównaniach, w jawnym konstruktorze z `Object*`/`TADDR`
  i w `STRINGREFToObject`. Każdy odczyt pola `OBJECTREF` obiektu przez kod C++ VM przechodzi więc
  przez LRB, bez zmian w tysiącach miejsc użycia. Pliki z warunkami na `USE_CHECKED_OBJECTREFS`,
  które dotyczą samego typu (`object.h`, `common.h`, `gcinterface.h`, `runtimehandles.h`, …), używają
  teraz `OBJECTREF_IS_CLASS`. Maszyneria debugowa (`frames.cpp`, `threads.h`) zostaje przy
  `USE_CHECKED_OBJECTREFS`. Slow path weryfikujący (`GCForceLoadBarriers`) pomija obiekty w trakcie
  GC (stock GC kompaktuje, a VM czyta wtedy obiekty, np. przy skanowaniu).
- **L11 (JIT):** rozwinięcie dostępu do statyk wątkowych (`fgExpandThreadLocalAccessForCall`)
  wczytywało element `object[]` tablicy TLS (obiekt ze statykami typu) jako `TYP_BYREF`, więc faza
  LRB go pomijała. Kod czytał wtedy statyki wątkowe ze starej kopii. Objaw: `ArrayPool.Shared`
  (TLS) przy interpolacji stringów → `NullReferenceException` w trybie okno+verify. Przy wymaganym
  LRB ładunek ma teraz typ `TYP_REF`.
- **L6 ręcznie:** surowe odczyty tej samej tablicy w VM (`GetThreadLocalStaticBase`,
  `GetThreadLocalStaticBaseNoCreate`) i boksu statyki wątkowej typu wartościowego
  (`Thread::GetStaticFieldAddrNoCreate`, profiler) przechodzą przez `ObjectRefLoadBarrier`.
  Przegląd surowych `*(Object**)` w VM: pozostałe trafienia albo budują `OBJECTREF` (bariera
  w konstruktorze), albo czytają korzenie (argumenty na stosie, uchwyty), które GC aktualizuje
  w pauzie 1, albo tylko porównują z `NULL`.
- **Bezpieczeństwo konfiguracji:** oficjalny runtime nie wywołuje `GC_GetBarrierRequirements`, więc
  nie ma barier. GC otwiera okno tylko wtedy, gdy EE zapytał o wymagania (i je przyjął, inaczej
  start się nie udaje). W przeciwnym razie `GCShenConcurrentWindow` jest ignorowane z komunikatem
  (tryb `shen-official-window`). Statystyka „windows closed” nazywa się teraz „update-refs phases”
  (liczy pauzy 2 także bez okna).
- **Testy:** nowy test `vm` w LrbSmoke (`VmPaths.cs`): refleksja (`FieldInfo`, `MethodInfo.Invoke`,
  `Activator`), wyjątki (filtry, rethrow, `AggregateException`, wyjątki runtime'u), sync blocki
  (`lock` z rywalizacją, `Monitor.Wait/Pulse`, stabilność `GetHashCode` po relokacji),
  `DynamicMethod`, `Expression.Compile` (kompilowane i interpretowane), `Regex` Compiled,
  marshaling (`DllImport` ze stringami i tablicami, `StructureToPtr`/`PtrToStructure`), `GCHandle`
  (wszystkie typy), `ConditionalWeakTable`, finalizery ze wskrzeszeniem, `System.Text.Json`,
  `dynamic`, `[ThreadStatic]`/`ThreadLocal`/`AsyncLocal` na 4 wątkach, `MakeGenericType`,
  `Array.Copy` z rzutowaniem, `ValueType.Equals`, `Enum`, internowanie stringów.
  `run-smoke.sh` ma 10 nowych trybów okna: `shen-window` (bez verify), `shen-window-verify`,
  `-fullopts`, `-minopts`, `-osr`, `-small` (budżet 512 KB), `-long` (okno 20 ms),
  `shen-official-window` oraz `checked-jit-window-verify` i `checked-jit-window-stress` (JitStress=2).

Wyniki: `run-smoke.sh` — **wszystkie tryby zielone** (32, z checked JIT), wynik identyczny
z oficjalnym runtime. W trybie okno+verify+aggressive: ~2,8 mln wywołań slow path LRB i ~1,1 mln
rozwiązanych forwardingów na przebieg, 0 naruszeń zatruwania. Z budżetem 256 KB ~720 cykli z oknem
na przebieg. `dotnet build` (MSBuild + Roslyn, `--no-incremental`, bez serwerów kompilacji) na
forku z oknem+verify+aggressive: 3 przebiegi bez błędów plus jeden z budżetem 256 KB, a zbudowana
aplikacja daje wynik identyczny z oficjalnym runtime.

Dlaczego okno jest nadal **opcjonalne** (`GCShenConcurrentWindow=1`): wymaga barier, a te
wyłączają ReadyToRun (L7), więc start aplikacji jest wolniejszy. Samo okno daje niewiele: pauza 1
nadal robi marking i ewakuację. Opłaci się dopiero przy pracy współbieżnej (etap 5), wtedy też
zmieni się domyślna wartość.

Znane ograniczenia: DAC/debugger czyta pamięć procesu bezpośrednio i w czasie okna może zobaczyć
starą kopię obiektu (tylko odczyt, dane sprzed ewakuacji). Interpreter i runtime async są nadal
odrzucane (§2.4).

### Etap 5 — ukończony (praca współbieżna, `GCShenConcurrent=1`)

Cykl (`RunCycle` w `shenheap.cpp`) wykonuje wątek kontrolny GC, gdy włączony jest tryb
`GCShenConcurrent=1` (dawny `GCShenConcurrentWindow=1` jest jego aliasem). Bez tego trybu albo bez
barier (oficjalny runtime) te same fazy wykonują się w jednej pauzie na wątku, który zażądał cyklu.

| Faza | Rodzaj | Co robi |
|---|---|---|
| init mark | pauza | wycofanie kontekstów alokacji, `markTams = top`, skan korzeni (stosy, kolejka f-reachable, handle), wyczyszczenie i włączenie software write watch (SWW) |
| concurrent mark | współbieżnie | trace z bitmapą marków w toku; obiekty ≥ `markTams` są żywe niejawnie i nie są śledzone; dwa przebiegi precleanu (strony brudne wg SWW) |
| final mark | pauza | mark i trace obiektów zaalokowanych w czasie markingu, strony brudne, korzenie ponownie, dependent handles, short weak, finalizacja, long weak, sync blocki; zwolnienie martwych regionów; zamiana bitmap (marking → complete), `tams = top`; wybór cset i rezerwa regionów ewakuacji; ewakuacja i aktualizacja korzeni; `HAS_FORWARDED`, `g_evacuationInProgress` |
| concurrent evacuation | współbieżnie | wątek GC kopiuje żywe obiekty cset; mutator robi to samo w slow path LRB; wygrywa CAS na slocie MT, przegrana kopia staje się obiektem free |
| concurrent coalescing | współbieżnie | martwe przerwy w `[start, tams)` pozostałych regionów → obiekty free (typy martwych obiektów mogą zostać wyładowane, regiony muszą być parsowalne) |
| init update refs | pauza | koniec ewakuacji (LRB tylko rozwiązuje), zwrot nieużytej rezerwy, `updateWatermark = top` |
| concurrent update refs | współbieżnie | poprawienie (CAS) każdego slotu wskazującego w cset w `[start, updateWatermark)` regionów spoza cset |
| final update refs | pauza | poprawienie stron brudnych od final mark (patrz niżej), korzenie, weryfikacja starych kopii, zwolnienie cset |
| concurrent reset | współbieżnie | wyczyszczenie bitmapy marking (i obu bitmap regionów zwolnionych) |

Najważniejsze decyzje i niezmienniki:
- **Dwie bitmapy.** Complete (ostatni zakończony marking, opisuje `[start, tams)`) i marking (w toku,
  `[start, markTams)`); zamieniają się rolami w final mark. Wyszukiwanie obiektu współbieżnie z
  alokacją (`FindObjectConcurrent`) korzysta z complete poniżej `tams` i z listy chunków powyżej.
  Regiony ewakuacji mają `tams = koniec regionu` (kopie są znakowane w complete atomowo), więc
  wyszukiwanie działa także w trakcie ewakuacji.
- **Incremental update na SWW (§2.1).** Zapis po zeskanowaniu obiektu brudzi stronę; skan strony
  czyści bajt tabeli, wykonuje pełną barierę pamięci, a potem czyta sloty, więc zapis albo jest
  widoczny dla skanu, albo ponownie brudzi stronę. Final mark skanuje pozostałe strony i ponownie
  korzenie. Obiekty zaalokowane w czasie markingu są w final mark znakowane i śledzone (mutator
  mógł przenieść do nich jedyną referencję do nieoznakowanego obiektu).
- **Kopie heap→heap a update refs.** Kopie pamięci z referencjami z heapu do heapu (memmove
  z referencjami, `MemberwiseClone`, `Array.Copy`) nie przechodzą przez LRB, więc mogą wpisać
  wskaźnik from-space do obiektu zaalokowanego po init update refs (powyżej `updateWatermark`,
  update refs go nie odwiedza) albo do obiektu już poprawionego. Wszystkie te ścieżki brudzą SWW
  (`InlinedSetCardsAfterBulkCopyHelper`). SWW zostaje więc włączone od final mark do final update
  refs, a ta pauza poprawia sloty na brudnych stronach wszystkich regionów. Błąd znaleziony przez
  `GCShenVerify=1` w trybie `GCShenContinuous`: pierwsza wersja wyłączała SWW po markingu.
  Weryfikacja wskazała tablicę zaalokowaną tuż za `updateWatermark` z referencją do zwolnionego
  regionu cset.
- **Rezerwa ewakuacji.** Final mark rezerwuje `⌈żywe / (R/2)⌉ + 2` wolnych regionów (obiekty mają
  mniej niż R/2, więc każdy zamknięty region ewakuacji jest wypełniony w ponad połowie, a jeden
  region zapasu pokrywa kopie z przegranych wyścigów). Cset jest ograniczony do połowy wolnych
  regionów (druga połowa zostaje dla mutatora), w cyklu zdegenerowanym do całości. Alokacja w
  regionie ewakuacji to bump pointer z CAS; po wyczerpaniu rezerwy GC bierze wolny region spod
  locka heapu.
- **Rezerwa mutatora i kolejność cset.** Mutator nie może zająć ostatnich
  `min(max(3, 5% regionów), 25% regionów)` wolnych regionów (liczonych wg limitu commitu); bierze je
  tylko GC. Bez tego mutator w czasie cyklu zapełniał wszystkie regiony, każdy region miał trochę
  żywych danych i żaden cykl nie miał dokąd kopiować (OOM przy 36 MB żywych w heapie 160 MB).
  Cset jest wybierany od regionów z najmniejszą ilością żywych danych (najwięcej miejsca na bajt
  kopii), a w trybie współbieżnym cykl startuje także wtedy, gdy wolnych regionów zostaje mniej niż
  rezerwa + 25%. Kompaktowanie w miejscu (Full GC) przy jeszcze ciaśniejszym heapie to etap 6.
- **Degeneracja.** Każda faza współbieżna sprawdza co 256 jednostek pracy, czy ktoś zażądał
  dokończenia cyklu (`m_degenerateRequested`: porażka alokacji, `GC.Collect` w trybie STW). Wtedy
  GC zawiesza EE i kończy fazę oraz resztę cyklu w jednej pauzie. Wszystkie fazy są idempotentne
  (ewakuacja pomija obiekty z forwardingiem, update refs region po regionie, coalescing i reset
  według flag regionów).
- **Pacing i żądania.** Budżet alokacji (jak w etapie 3) uruchamia cykl współbieżny bez czekania.
  Gdy mutator zaalokuje cały budżet w czasie trwającego cyklu, czeka na jego koniec
  („allocation stall”). `GC.Collect` czeka na pełny cykl, który zaczął się po wywołaniu: domyślnie
  STW (degeneruje trwający), z `GCShenInducedConcurrent=1` współbieżny. Porażka alokacji najpierw
  degeneruje trwający cykl, potem żąda pełnego cyklu STW.
- **Wyładowywanie LoaderAllocatorów.** `IsConcurrentGCInProgress()` zwraca `true` od init mark do
  końca cyklu. EE (jak przy BGC) opóźnia wtedy zwolnienie LoaderAllocatora o jeden cykl, więc
  MethodTable martwych obiektów żyją, dopóki coalescing ich nie zastąpi.
- **Weryfikacja (`GCShenVerify=1`).** Heap na początku i na końcu cyklu (tylko żywe obiekty),
  domknięcie markingu (dzieci i LoaderAllocator oznakowanego obiektu są oznakowane, korzenie stosu
  i kolejki finalizacji wskazują obiekty oznakowane), forwarding każdego żywego obiektu cset
  w init update refs, nietknięte stare kopie (zatruwanie z etapu 4; długość tablicy zostaje,
  bo z niej przegrany wątek liczy rozmiar kopii).

Nowe knoby: `GCShenConcurrent`, `GCShenStwMark` (marking w jednej pauzie, reszta współbieżnie),
`GCShenInducedConcurrent`, `GCShenContinuous` (cykl za cyklem, stres), `GCShenPhaseDelayMs`
(uśpienie przed każdą fazą współbieżną i częste oddawanie procesora, stres), `GCShenTrace`
(fazy na stderr). Usunięte: `GCShenWindowMs`, `GCShenWindowBudgetDivisor`.

Wyniki:
- `run-smoke.sh`: **wszystkie 39 trybów zielone** (z checked JIT), wynik identyczny z oficjalnym
  runtime. Tryby współbieżne z `GCShenVerify=1` (weryfikacja markingu i heapu w każdym cyklu,
  zatruwanie from-space): `shen-conc-continuous` ~1300 cykli na przebieg, `-fullopts`/`-minopts`/`-osr`
  1500–2600, `checked-jit-conc-verify`/`-stress` (JitStress=2) ~3800–5200;
  `shen-conc-degenerate` ~40 cykli zdegenerowanych w losowych fazach; `shen-conc-pressure`
  (128 MB limitu, ~30 MB żywych wymienianych przez 4 wątki).
- Na przebieg w trybie `Continuous`: ~360 tys. obiektów ewakuowanych przez mutator (slow path LRB),
  dziesiątki wyścigów ewakuacji, ~1,8 GB ewakuowanych, ~115 tys. referencji poprawionych
  na stronach brudnych w final update refs (kopie heap→heap).
- `dotnet build` (MSBuild + Roslyn, oficjalne SDK 10.0.404, `--no-incremental`, bez serwerów
  kompilacji) na forku z `GCShenConcurrent=1 GCShenVerify=1 GCShenAggressive=1`: dwa przebiegi bez
  błędów, zbudowany DLL **bitowo identyczny** z budowanym na oficjalnym runtime, a jego wynik
  identyczny.
- Pauzy (bez verify) to skan korzeni i przegląd tablic regionów: typowo poniżej 10 ms w teście
  smoke, który co chwilę woła `GC.Collect`. Pomiary na benchmarkach i zależność od rozmiaru heapu:
  etap 6.

Ograniczenia: jeden wątek GC; brak Full GC (kompaktowania w miejscu), więc przy heapie
ciasnym względem żywych danych (`memory-pressure` z limitem 96 MB) kończy się pamięć tam, gdzie
klasyczny GC jeszcze kompaktuje; porażka alokacji podczas ewakuacji przez GC (wyczerpana rezerwa
i brak wolnych regionów) kończy proces `FatalError`.


### Etap 6 — ukończony (Full GC, heurystyki, wątki GC, zdarzenia; tryb współbieżny domyślny)

**Full GC (STW mark-compact, `FullCollect`).** Ostatni fallback zamiast `FatalError`. Używany:
- gdy alokacja zawodzi po zwykłym cyklu (druga i trzecia próba; trzecia może sięgnąć po rezerwę
  ewakuacji);
- gdy ewakuacji zabraknie pamięci (cykl kończy się full GC);
- dla `GC.Collect` z `compacting`, `Aggressive` albo niską pamięcią;
- w każdym cyklu z `GCShenFull=1`.

Kompaktowanie w stylu Lisp 2, region po regionie w kolejności adresów:
- Przesuwane są regiony `Regular` bez pinów z tego cyklu. Obiekt nigdy nie trafia pod wyższy
  adres, a obiekt, który nie mieści się do końca regionu docelowego, przechodzi na początek
  następnego regionu kompaktowanego.
- Nowy adres pierwszego żywego obiektu każdego bloku 512 B trafia do słowa bitmapy complete.
  Pozostałe adresy wylicza się, idąc po oznakowanych obiektach bloku.
- Fazy: marking (wspólny z final mark), zwolnienie martwych regionów, plan, poprawienie
  referencji (heap równolegle, korzenie, handle), przesunięcie (`memmove`, marki pod nowymi
  adresami), domknięcie regionów (`tams = top`, przerwy w nieprzesuwanych regionach → obiekty
  free).

**Brak pamięci w ewakuacji** (protokół jak `ShenandoahEvacOOMHandler` w OpenJDK):
- Wątek ewakuujący (GC albo mutator w LRB) jest w zasięgu licznika `m_evacThreads`.
- Porażka ustawia `m_evacOOM`, wątek opuszcza zasięg i czeka, aż licznik spadnie do zera, po
  czym zwraca forwardee albo sam obiekt (pełne bariery, schemat Dekkera).
- Cykl kończy się pauzą z full GC. Przed markingiem rozwiązuje on referencje do obiektów już
  skopiowanych (korzenie, sloty heapu, `IsPromoted`), a nieskopiowane zostają na miejscu.
- LRB wywołane przez VM w trakcie full GC (skan stosu → `ObjectFromHandle`) zwraca obiekt bez
  zmian. Błąd znaleziony przez `GCShenEvacOOMStress` przy rdzeniu w gdb.

**Heurystyka adaptacyjna** (`GCShenAdaptive`, domyślnie włączona). Cykl startuje także wtedy,
gdy przewidywana alokacja w czasie cyklu przekracza to, co zostało:
- przewidywana alokacja = max(średnie tempo, tempo od końca poprzedniego cyklu) × średni czas
  cyklu (średnie ważone 0,7/0,3);
- to, co zostało = min(reszta budżetu, wolne regiony − rezerwa mutatora);
- margines: 25% przewidywanej alokacji + 5% budżetu.

**Stalle alokacji.** Mutator czeka na koniec trwającego cyklu tylko wtedy, gdy:
- wolnych regionów zostało ≤ rezerwa + 1/16 regionów, albo
- od startu cyklu zaalokował ponad **4 budżety** (`StallBudgetFactor`).

Pierwsza wersja (stall po jednym budżecie) zatrzymywała mutator w prawie każdym cyklu: cykl
trwa zwykle dłużej, niż mutator potrzebuje na zaalokowanie rozmiaru żywych danych. GcBench
pokazał wtedy pojedyncze operacje trwające ~600 ms.

**Wątki GC.**
- Pula wątków jest tworzona przy inicjalizacji (`GCToEEInterface::CreateThread`, wątki
  nie-zawieszalne). `GCShenParallelThreads` (pauzy, domyślnie min(CPU, 8)), `GCShenConcThreads`
  (fazy współbieżne, domyślnie ¼ wątków pauz, co najmniej 1).
- Równoległe są: marking (lokalne stosy wątków, wspólna pula pod lockiem, licznik aktywnych do
  terminacji), ewakuacja, coalescing, update refs, reset bitmap, znakowanie nowych obiektów oraz
  poprawianie referencji w full GC. Regiony są rozdzielane atomowym licznikiem
  (`ParallelForRegions`); marki i `liveBytes` są atomowe.

**Znakowanie obiektów zaalokowanych w czasie markingu poza pauzą** (nowe; GcBench pokazał, że
final mark to w ~95% właśnie ta praca: przy ~1 GB/s alokacji pauza rosła do 140–190 ms).
- Gdy w czasie markingu zaalokowano ponad `GCShenConcNewObjectsMB` (domyślnie 8 MB), po
  concurrent mark idzie krótka pauza (~50–100 µs: wycofanie kontekstów alokacji, `newObjectsTop
  = top`).
- Potem współbieżnie, równolegle: mark i trace obiektów `[newObjectsScanned, newObjectsTop)`.
  Bajt write-watch strony zawierającej wyłącznie takie obiekty jest czyszczony przed trace'em
  obiektów, które na nią zachodzą (zapis, którego trace nie zobaczy, ponownie brudzi stronę).
  Pierwsza strona zakresu (wspólna ze starszymi obiektami) nie jest czyszczona.
- Strony brudne są potem doskanowywane w zakresie `[start, newObjectsTop)`, jeszcze
  współbieżnie i ponownie w final mark.
- Do 4 rund (każda z pauzą). Final mark znakuje już tylko obiekty powyżej `newObjectsScanned`,
  także równolegle. Region niedokończony przez degenerację jest w final mark przechodzony
  ponownie: znakowanie oznakowanych to no-op, a ich trace już się odbył.

**Update refs bez write-watch.** Bariera kopii masowych obejmuje także cel w heapie (§2.2, L10):
wątek kopiujący poprawia sloty from-space celu CAS-em. Zniknęły więc:
- doskanowywanie stron brudnych w final update refs,
- write-watch od final mark do końca cyklu.

Wcześniej pauza final update refs przy intensywnych zapisach skanowała setki tysięcy stron.
Preclean stron dla update refs, który też wypróbowałam, nie nadążał za mutatorem, który
nie czekał już na stalle.

**Zdarzenia (ETW/EventPipe)** przez `IGCToCLREventSink`, jak w klasycznym GC:
- `GCTriggered(reason)` na starcie cyklu;
- `GCStart_V2(index, depth 2, reason, type)` w pierwszej pauzie cyklu: typ `BGC` dla cyklu
  współbieżnego, `NGC` dla STW;
- `GCEnd_V1` i `GCHeapStats_V2` na końcu cyklu (gen2 = regiony zwykłe, LOH = humongous,
  „promoted” = bajty znalezione żywe przez marking);
- `GCSuspendEE`/`GCRestartEE` emituje VM.

Powody: `alloc_soh` (budżet, wątek kontrolny), `induced`, `induced_compacting`, `lowmemory`,
`oos_soh` (porażka alokacji). Sprawdzone `EventListener`em w GcBench (`events`), zgodnie
z klasycznym GC.

**Tryb współbieżny domyślny** tam, gdzie runtime negocjuje LRB (fork). `GCShenConcurrent=0`
wyłącza go. Na oficjalnym runtime każdy cykl jest w jednej pauzie, a komunikat pojawia się
tylko przy jawnym `GCShenConcurrent=1`.

Poprawka: `GC.GetTotalPauseDuration()` zwracało czas w jednostkach 0,1 ms zamiast 100 ns
(1 ms zamiast ~600 ms).

Nowe knoby: `GCShenFull`, `GCShenEvacOOMStress`, `GCShenAdaptive`, `GCShenParallelThreads`,
`GCShenConcThreads`, `GCShenConcNewObjectsMB`. Nowe tryby `run-smoke.sh`:
- `shen-default`, `shen-official-default`;
- `shen-conc-new-objects` i `shen-conc-threads` (rundy nowych obiektów w każdym cyklu, 4 wątki);
- `shen-full`, `shen-full-threads`;
- `shen-pressure-full`, `shen-conc-pressure-full` (64 MB limitu);
- `shen-conc-evac-oom`, `shen-conc-evac-oom-threads`.

**Pomiary** (`GcBench`, 15 s, 2 wątki robocze, 4 vCPU, 16 GB RAM, bez limitu heapu; „stopy” =
przerwy ≥ 1 ms widziane przez wątek-sondę, czyli pauzy i stalle; klasyczny GC = oficjalny 10.0.15
z domyślną konfiguracją workstation):

| Żywe dane | GC | przepustowość (tys. op/s) | alokacja (MB/s) | suma stopów | max stop | najdłuższa operacja |
|---|---|---|---|---|---|---|
| 64 MB | klasyczny | 590 | 813 | 9505 ms | 127 ms | 127 ms |
| 64 MB | Shenandoah STW (`GCShenConcurrent=0`) | 372 | 523 | 12222 ms | 112 ms | 112 ms |
| 64 MB | Shenandoah (domyślnie) | 1655 | 2324 | 987 ms | 37 ms | 37 ms |
| 256 MB | klasyczny | 291 | 401 | 9431 ms | 221 ms | 221 ms |
| 256 MB | Shenandoah STW | 344 | 483 | 11776 ms | 453 ms | 453 ms |
| 256 MB | Shenandoah | 1363 | 1913 | 682 ms | 62 ms | 62 ms |
| 1024 MB | klasyczny | 265 | 365 | 8664 ms | 289 ms | 290 ms |
| 1024 MB | Shenandoah STW | 327 | 459 | 10247 ms | 1847 ms | 1847 ms |
| 1024 MB | Shenandoah | 985 | 1383 | 403 ms | 91 ms | 846 ms (2 stalle) |

Wkład znakowania nowych obiektów poza pauzą (`GCShenConcNewObjectsMB=-1` wyłącza): 256 MB —
max stop 145 → 62 ms, suma 2326 → 682 ms, przepustowość 1050 → 1363 tys. op/s; 1024 MB — max
stop 448 → 91 ms. `GCShenAdaptive=0` daje przy tym stałym obciążeniu wyniki w granicach szumu
(cykle i tak idą jeden za drugim). Przed usunięciem write-watch z update refs i zmianą stalli
(256 MB): max stop 189 ms, suma 3,8 s, 40 stalli, przepustowość 528 tys. op/s.

Uwaga do interpretacji: GcBench to celowo najgorszy przypadek dla GC generacyjnego (losowe
podmiany referencji w dużej, starej tablicy: wiele referencji stare → młode, a każdy obiekt żyje
długo). Klasyczny GC spędza w nim ~60% czasu w pauzach. To nie jest ogólne porównanie
wydajności. Pokazuje natomiast, że pauzy Shenandoah nie rosną proporcjonalnie do heapu, w
przeciwieństwie do STW: 37/62/91 ms wobec 112/453/1847 ms.

Wyniki testów:
- `run-smoke.sh`: **wszystkie 49 trybów zielone**, z checked JIT, wynik identyczny z oficjalnym runtime.
- Tryby współbieżne z weryfikacją w każdym cyklu, na przebieg:
  - ~300 tys. kopii masowych, ~330 tys. referencji poprawionych barierą kopii do heapu;
  - `shen-conc-evac-oom` ~1500 cykli, z czego ~230 kończy full GC po braku pamięci w ewakuacji;
  - `shen-conc-pressure-full` ~11 tys. cykli przy 64 MB limitu;
  - `checked-jit-conc-verify`/`-stress` 3300–4200 cykli.
- Pierwsze uruchomienie pełnego smoke dało dwa fałszywe alarmy w trybach z checked JIT
  (`NullReferenceException` przy statykach wątkowych). Przyczyną był nieaktualny `libclrjit.so`
  w `artifacts/bin/coreclr/linux.x64.Checked`, zbudowany przed poprawką L11 z etapu 4. Etap 5
  testował JIT z `artifacts/obj/coreclr/linux.x64.Checked/jit`. Ten sam błąd wystąpił z GC
  i libcoreclr z etapu 5; po instalacji aktualnego JIT oba tryby przechodzą.

Ograniczenia:
- Final mark nadal rośnie z tempem alokacji (ogon po ostatniej rundzie: ~90 ms przy 1 GB żywych
  i ~1,4 GB/s alokacji).
- Przy 1 GB żywych cykl trwa dłużej, niż mutator potrzebuje na 4 budżety: zdarzają się stalle
  (~0,8 s). Brak pacingu proporcjonalnego (OpenJDK `ShenandoahPacer`): mutator albo nie czeka,
  albo czeka do końca cyklu.
- W full GC plan i przesuwanie obiektów są jednowątkowe (marking i poprawianie referencji w
  heapie są równoległe). Full GC nie kompaktuje regionów humongous, POH ani regionów z pinami.
- Brak `GCGlobalHeapHistory`/`GCPerHeapHistory`. `GCHeapStats_V2` nie liczy finalizacji, pinów
  ani handle'i.


### Etap 7 — ukończony (szybkie bariery, pacing, równoległy full GC; SATB odłożone)

**Inline fast path LRB (linux-x64, §2.2).**
- `CORINFO_EE_INFO` dostał `gcLoadBarrierState` i `gcLoadBarrierStateMask` (nowy GUID JIT-EE,
  SuperPMI zapisuje i odtwarza oba pola; `CorInfoTypes.cs` też). VM wypełnia je adresem słowa
  stanu GC (`g_gc_lrb_state`) i bitem `GC_STATE_HAS_FORWARDED` tylko wtedy, gdy GC zażądał LRB.
  Ten bit zmienia się wyłącznie w pauzach, więc test bez bariery pamięci wystarcza.
- Argument helpera ma własną konwencję (`WellKnownArg::LoadRefBarrierObject` → RAX, czyli ten
  sam rejestr co wynik). Wcześniejsza konwencja (argument w RDI) wymuszała `mov rax, rdi` i
  rozlewanie zmiennych indukcyjnych wokół wywołania w pętlach.
- `CORINFO_HELP_LOAD_REF_BARRIER` jest `isNoGC`; kill set: `RBM_LOAD_REF_BARRIER_TRASH`
  (RAX + rejestry wektorowe, maskowe i APX), także w `emitGetGCRegsKilledByNoGCCall`.
- Asm stub `JIT_LoadReferenceBarrier` (`jithelpers_fast.S`) sprawdza `null` i stan, a slow
  path GC woła z ramką RBP i zachowanymi rejestrami argumentów/scratch. Poza linux-x64 zostaje
  dotychczasowy helper C++.
- Codegen (`genLoadRefBarrierFastPath`): `test byte ptr [rip+state], 2` / `je DONE` / `call`.
  Etykieta za wywołaniem powstaje przez `genDefineTempLabel` z RAX oznaczonym jako referencja
  GC (wcześniej wstawienie etykiety w środek grupy instrukcji kończącej blok dawało assert
  checked JIT `emitAddLabel`). Brak fast path dla wywołań pośrednich, fast tail call i komórki
  pośredniej oraz gdy słowo stanu jest poza zasięgiem RIP-relative.
- `DOTNET_JitLoadRefBarrierFastPath=0` wyłącza test (każdy load woła helper).

**Eliminacja zbędnych LRB.** `GT_IND<ref>`, którego jedynym użyciem jest porównanie `==`/`!=`
z `null`, nie dostaje bariery: kopia from-space jest `null` dokładnie wtedy, gdy oryginał.

**Pacing alokacji** (`GCShenPacing`, domyślnie włączony; jak `ShenandoahPacer` w OpenJDK, ale
oparty na czasie):
- W init mark i final mark GC wylicza, ile mutator może zaalokować do końca cyklu bez stalla:
  min(zaalokowane od startu cyklu + (wolne regiony − próg stalla) × 4 MB, 4 budżety).
- Oczekiwany czas cyklu T = max(średni, ostatni) × 1,25. Dozwolony ułamek w chwili t:
  0,1 + 0,8·t/T do T, potem 1 − 0,1·e^(−2(t−T)/T).
- Wątek, który bierze nowy chunk alokacji, a wyprzedza tę krzywą, czeka (w trybie
  preemptive, na zdarzeniu końca cyklu) do momentu, w którym krzywa go dogoni, najwyżej
  10 ms naraz. Stall do końca cyklu zostaje ostatecznością (4 budżety albo próg wolnych
  regionów).
- Statystyki: liczba i łączny czas opóźnień w linii `triggers`.

**Równoległy full GC.**
- Regiony kompaktowane są dzielone na ciągłe zakresy indeksów („slice'y”) o podobnej sumie
  `liveBytes`, po jednym na wątek pauzy. Wątki biorą slice'y atomowym licznikiem i robią
  plan, a potem przesunięcie, każdy w swoim slice'ie niezależnie.
- Poprawność: obiekt trafia do swojego regionu albo do wcześniejszego regionu kompaktowanego
  tego samego slice'a (cel nigdy nie wyprzedza planowanego regionu; sprawdzane `FatalError`).
  Blok 512 B leży w jednym regionie, więc zapisy planu do bitmapy complete są rozłączne.
  Poprawianie referencji (już równoległe) czyta plan dopiero po zakończeniu planowania.
- Koszt: każdy slice zostawia niezapełnioną resztę swojego ostatniego regionu docelowego.
  Slice dostaje więc co najmniej `GCShenFullSliceRegions` (domyślnie 8) regionów żywych
  danych; `0` daje slice na każdy wątek niezależnie od rozmiaru (dla testów).

**Poprawki znalezione przy testach etapu 7:**
- Wyścig w stallu alokacji, odsłonięty przez pacing: `CheckBudget` czytał licznik
  zakończonych cykli *po* sprawdzeniu `m_cycleActive` (a pacing może czekać pomiędzy). Gdy
  cykl skończył się w tym oknie, mutator czekał na następny, o który nikt nie prosił, i kręcił
  się na ustawionym zdarzeniu (4 wątki LrbSmoke przy 64 MB limitu). Licznik jest teraz czytany
  przed `m_cycleActive` (wątek kontrolny zeruje flagę przed zwiększeniem licznika); to samo w
  `HandleAllocationFailure`, gdzie okno było minimalne.
- `IsHeapPointer` uznaje obiekty segmentów frozen (jak klasyczny GC). Wychodziło to tylko z
  checked VM, który waliduje każdy `OBJECTREF`, np. pusty string z frozen heap.

**Checked VM.** Zestaw checked `libcoreclr` + release `System.Private.CoreLib` z paczki 10.0.15
nie startuje (także na klasycznym GC, bez barier): `StaticsHelpers` w CoreLib zna układ
`MethodTable`, który pod `_DEBUG` jest inny. Checked CoreLib wymaga buildu zarządzanego (feedy
dnceng niedostępne), więc testy zostają przy checked JIT + release VM.

**Pomiary** (4 vCPU, jak w etapie 6).

`ReadBench` (3 s na test, 4096 węzłów, poza cyklami GC, ns/op):

| test | bez barier (`GCShenConcurrent=0`) | fast path (domyślnie) | helper przy każdym loadzie (`JitLoadRefBarrierFastPath=0`) |
|---|---|---|---|
| tablica referencji + pole | 0,56 | 0,83 | 1,74 |
| lista (pointer chasing) | 6,95 | 7,01 | 7,01 |
| drzewo binarne | 79,4 | 83,9 | 98,6 |
| `Dictionary` | 8,13 | 10,29 | 23,08 |

Fast path zostawia z narzutu LRB ~0,3 ns na load w ciasnej pętli i 1–27% na całych testach.
Bez niego narzut na `Dictionary` to ~2,8×. (Dla porównania: weryfikujące wywołanie slow path
przy każdym loadzie, `GCForceLoadBarriers=1`, dawało 8 i 79 ns/op na tablicy i `Dictionary`.)

`GcBench` (15 s, 2 wątki robocze; porównanie z tabelą etapu 6):

| Żywe dane | przepustowość (tys. op/s) | suma stopów | max stop | najdłuższa operacja | stalle | opóźnienia pacingu |
|---|---|---|---|---|---|---|
| 64 MB | 1708 (etap 6: 1655) | 946 ms | 23 ms | 23 ms | 0 | 0 |
| 256 MB | 1438 (1363) | 660 ms | 66 ms | 66 ms | 0 | 0 |
| 1024 MB | 959 (985) | 283 ms | 107 ms | **117 ms** (etap 6: 846 ms) | 0 | 947 (4,2 s łącznie) |
| 1024 MB, `GCShenPacing=0` | 950 | 332 ms | 69 ms | 1805 ms | 2 | 0 |

Przy 1 GB żywych danych pacing zamienia stalle ~1,8 s na wiele opóźnień ≤ 10 ms, bez straty
przepustowości. Przy 64 i 256 MB cykle nadążają i pacing nic nie robi.

Full GC w każdym cyklu (`GCShenFull=1 GCShenConcurrent=0`, GcBench 1024 MB, 4 wątki pauz):

| plan i przesuwanie | średnia pauza | max pauza | przepustowość |
|---|---|---|---|
| 1 wątek pauz w ogóle | 898 ms | 1476 ms | 386 tys. op/s |
| 4 wątki, jeden slice (jak w etapie 6) | 829 ms | 1193 ms | 408 tys. op/s |
| 4 wątki, 4 slice'y (domyślnie) | 694 ms | 979 ms | 464 tys. op/s |


Wyniki testów:
- `run-smoke.sh`: **wszystkie 53 tryby zielone** (z checked JIT), wynik identyczny z oficjalnym
  runtime. Nowe tryby:
  - `shen-full-slices` (4 slice'y niezależnie od rozmiaru);
  - `shen-conc-no-fast-path`, `checked-jit-conc-no-fast-path` (helper przy każdym loadzie);
  - `shen-conc-pressure-no-pacing`.
- Poza smoke:
  - full GC z 4 slice'ami i weryfikacją w każdym cyklu (2–4 slice'y na cykl);
  - tryb współbieżny z 64 MB limitu i wymuszonymi slice'ami: ~550 full GC na przebieg, 2×;
  - brak pamięci w ewakuacji z 4 wątkami i slice'ami: 666 full GC na przebieg.
- Checked JIT: `JitStress=2`, weryfikacja w trybie ciągłym z tieringiem i bez, wymuszone bariery.


Ograniczenia:
- Fast path tylko na linux-x64 (inne architektury wołają helper C++ dla każdego loadu).
- Final mark nadal rośnie z tempem alokacji (SATB odłożone).
- Full GC nie kompaktuje regionów humongous, POH ani regionów z pinami (regiony z pinami: etap 8).

### Etap 8 — oficjalne testy `src/tests/GC` (linux-x64)

**Harness** (`src/tests/shenandoah/runtime-tests`, opis w README).
- Drzewo testów buduje Arcade z feedów dnceng, a te są tu niedostępne. Harness buduje
  oryginalne `.csproj`/`.ilproj` zwykłym SDK .NET 10 z nuget.org. Własne
  `Directory.Build.props/targets` podstawia przez `DirectoryBuildPropsPath`/`DirectoryBuildTargetsPath`:
  - xunit z nuget.org;
  - `CoreCLRTestLibrary` w każdym teście;
  - runner refleksyjny metod `[Fact]` dla testów bez `Main`.
- Właściwości `CLRTest*` i warunki linux-x64/CoreCLR ewaluuje MSBuild (cel `ShenDescribe`).
- Wykluczenia `issues.targets` ewaluuje `issues-excludes.pl`.
- Merged runnery są pomijane: każdy test działa we własnym procesie, po 2 naraz.

**Błędy znalezione przez testy i naprawione:**

| Test | Przyczyna | Poprawka |
|---|---|---|
| `API/GC/GetGCMemoryInfo` | każdy rodzaj GC zwracał ten sam rekord | osobne rekordy ostatniego cyklu STW (`full_blocking`) i współbieżnego (`background`); `ephemeral` zawsze pusty (brak generacji) |
| `API/GC/Collect_Aggressive*` | pamięć nigdy nie wracała do OS | uncommit wolnych regionów: po `GCShenUncommitDelayMs` (domyślnie 5 s, wątek kontrolny budzi się co sekundę) i wszystkich na końcu cyklu `Aggressive`/low memory; ponowny commit daje wyzerowane strony (`mmap`), więc `everUsed=false` |
| `API/GCSettings/InputValidation` | `LatencyMode` ignorowany | tryby jak w stock workstation: `LowLatency` przyjmowany, `SustainedLowLatency` tylko w trybie współbieżnym, domyślnie `Batch` bez współbieżności; `Batch` wykonuje cykle w jednej pauzie |
| `API/NoGCRegion/*` | brak no GC region | budżety SOH/LOH jak w stock (+5%, nieznany LOH = oba po całości); wymaga wolnych regionów na SOH + 2×LOH (fragmentacja humongous); dowolny cykl kończy region (`induced`/`alloc_exceeded`); callback wstrzymuje część budżetów i trafia na wątek finalizera (`GetExtraWorkForFinalization`) |
| `API/Refresh/Refresh` | `RefreshMemoryLimit` był stubem | limity liczone jak w stock: `GCHeapHardLimit`, sumy per object heap, procenty, 75% pamięci kontenera; zmiana między cyklami (`RunWhenNoCycle`), limit poniżej zacommitowanej pamięci odrzucany |
| `Features/LOHCompaction/lohpin` | regiony z pinami nigdy nie kompaktowane | full GC przesuwa obiekty regionu z pinami w obrębie regionu, wokół przypiętych (lista pinów z korzeni pauzy, posortowana; luka przed pinem = martwe obiekty zakresu, więc 0 albo ≥ min. obiekt); `CompactOnce` robi z następnego blokującego `GC.Collect` full GC |
| `API/GC/GetTotalPauseDuration` | zaokrąglenia µs×10 vs ticki | pauzy cyklu w jednostkach 100 ns, tych samych co suma |
| `Scenarios/GCSimulator_270` (40% danych przypiętych) | prawie każdy region miał pin, cykle nic nie zwalniały, a każdy chunk czekał na koniec cyklu (livelock) | stall przy niskiej liczbie wolnych regionów tylko wtedy, gdy ostatni cykl zwolnił ≥ max(2, regiony/256); inaczej alokacja schodzi do rezerwy i niepowodzenie alokacji uruchamia full GC; livelock znika, ale test pozostaje niedeterministyczny (²) |
| (zawieszenia 2,9 s) | pętla dużych alokacji bez safepointu | slow path alokacji przepuszcza oczekujące zawieszenie (jak `WaitLongerNoInstru` w stock) |

**Wyniki** (fork, 2 testy naraz; `verify` = `GCShenVerify=1 GCShenContinuous=1`):

| Zestaw | stock GC | Shenandoah | STW (`GCShenConcurrent=0`) | verify |
|---|---|---|---|---|
| priorytet 0 (105 uruchamianych) | 105 | 105 | 105 | 104¹ |
| priorytet 0+1 bez GCSimulatora (175) | 175 | 175 | 175 | 175¹ |
| GCSimulator, co 10. konfiguracja (43), 1 test naraz | 43 | 42² | – | – |

² `GCSimulator_270` (40% danych przypiętych) przechodzi w 1 z 3 przebiegów (14–27 s). Po full GC
żywe dane mają 6,5 GB, a wolne zostają tylko 152 regiony z 2576: piny rozsiane po regionach nie
pozwalają zwolnić całych regionów, a luk przed pinami alokator nie używa (stock je wykorzystuje
przez free listy).

Druga próbka (co 5. konfiguracja, 47 uruchomionych): 43 przechodzą, a 4 przekraczają 300 s.
Dwie z nich (45 i 275) kończą się na stock `OutOfMemoryException`, dwie pozostałe (285 i 295)
opisuje „Ograniczenia" poniżej.

¹ Testy zakładające brak innych GC (`GCHandleCollector/Usage`, `GetTotalPauseDuration`)
przechodzą lub nie w zależności od tego, kiedy trafi cykl trybu ciągłego. To oczekiwane.

Ograniczenia:
- Konfiguracje GCSimulatora potrzebują wielu GB. Przy 2 równoległych testach i limicie cgroup
  14 GB OOM-killer zabija także stock GC. Przykład: `GCSimulator_257`, gdzie stock rzuca
  `OutOfMemoryException` przy ~10 GB.
- Brak generacji ma swoją cenę. Konfiguracje 285 i 295 (`-lt 3/4 -f`, ok. 9 GB żywych danych przy
  limicie 10,3 GB, czyli 75% cgroup, tym samym co w stock) przekraczają 300 s, a stock kończy je w
  35–45 s. Każdy cykl Shenandoah musi oznaczyć całe 9 GB, żeby odzyskać najwyżej ok. 1 GB; stock
  zbiera krótkożyjące dane tanio w gen0. W trybie STW 55 s z 60 s to pauzy.
- (Naprawione w etapie 9: limit narzutu GC.) Przy zapełnionej stercie Shenandoah nie rzucał szybko `OutOfMemoryException`: kolejne full GC
  zwalniają po trochę, więc alokacje się udają. Tam, gdzie stock kończy się OOM (45, 257, 275),
  Shenandoah wpada w timeout.
- Cały GC działa jako generacja 2. `CollectionCount(0/1)` liczy cykle tak jak `CollectionCount(2)`,
  a `ephemeral` w `GetGCMemoryInfo` jest pusty.

### Etap 9 — testy `src/tests/JIT` i limit narzutu GC (linux-x64)

**Harness dla testów JIT.** `runtime-tests` buduje teraz również `src/tests/JIT` (6700
projektów, z czego 2536 w IL).
- `Main` testów C# generuje, tak jak w drzewie testów, `XUnitWrapperGenerator`
  (`src/tests/Common`). Generator uwzględnia `[Fact]`, `[Theory]` i atrybuty filtrów
  (`ActiveIssue`, `ConditionalFact`, `SkipOnCoreClr`, `OuterLoop`…).
- Te atrybuty pochodzą z pakietu `Microsoft.DotNet.XUnitExtensions`, który jest tylko na feedach
  dnceng. `build` pobiera jego źródła z VMR `dotnet/dotnet` w commicie przypiętym przez
  `eng/Version.Details.xml` i buduje bibliotekę sam.
- Test IL bez `.entrypoint` (w drzewie: biblioteka wołana przez merged runner) jest budowany jako
  biblioteka. Uruchamia go `ShenILRunner`, który refleksją stosuje te same reguły co generator.
- `Microsoft.NET.Sdk.IL` i ilasm pochodzą z nuget.org.
- Projekty są budowane partiami, bo jeden przebieg MSBuild po 6500 projektach urósł do 6 GB i
  zabił go OOM-killer.

Nie buduje się 8 z 6509 projektów, bo potrzebują pakietów spoza nuget.org albo testera
`debuginfo`.

**Błąd znaleziony i naprawiony:** `JIT/Directed/tailcall/more_tailcalls` kończył się przepełnieniem
stosu.
- Stub `CallTailCallTarget` przenośnych tailcalli zapisuje adres powrotu z wywołania celu
  (`StubHelpers.NextCallReturnAddress`, w JIT etykieta `GT_LABEL` przy najbliższym wywołaniu).
  Dzięki temu dispatcher rozpoznaje kolejny tailcall z celu.
- Z LRB stub ładuje argumenty z bufora przez barierę, więc etykietę przejmowało wywołanie helpera
  LRB. Każdy tailcall przez helper otwierał wtedy nowy dispatcher i stos rósł bez końca.
- Poprawka: `genDefinePendingCallLabel` pomija `CORINFO_HELP_LOAD_REF_BARRIER`, tak jak już
  pomija inne helpery wstawiane przed właściwym wywołaniem (walidator CFG, `VIRTUAL_FUNC_PTR`,
  memset/memcpy).

**Wyniki** (priorytet 0+1, 4 testy naraz):

| Tryb | PASS | FAIL | SKIP |
|---|---|---|---|
| stock GC | 6417 | 63 | 146 |
| Shenandoah | 6416 | 64 | 146 |
| verify (`GCShenVerify=1 GCShenContinuous=1`) | 6416 | 64 | 146 |

- (Natywne biblioteki: etap 10.) 63 porażki są wspólne ze stock GC. Prawie wszystkie to testy z natywnymi bibliotekami, które
  drzewo testów buduje CMake-iem (`jit64/hfa`, `callconv`, `StructABI`, `SIMD/Vector3Interop`…:
  `DllNotFoundException`). Reszta (np. `forceinlining`, wrażliwe na optymalizacje) pada tak samo
  na stock.
- Jedyna różnica to `JIT/Methodical/tailcall_v4/hijacking`. Ten test pada też na stock GC z
  `DOTNET_ReadyToRun=0` (a przechodzi z `TC_OnStackReplacement=0`).
  - Bez R2R `DispatchTailCalls` z CoreLib jest kompilowany w tier0 z OSR. Po przejściu OSR pętla
    dispatchera woła cel z innej głębokości stosu, a test sprawdza właśnie stałość adresu
    argumentu.
  - Shenandoah zawsze wyłącza kod R2R, bo nie ma w nim LRB (bariera L7, §2). Etap 11: z
    frameworkiem skompilowanym z barierami test przechodzi.

**Testy GC z nowym harnessem** (generator zamiast runnera refleksyjnego, z limitem narzutu GC):
stock 175, Shenandoah 175, STW 175, verify 174 z 175 (`GCHandleCollector/Usage`, przypis ¹ etapu 8).

**Limit narzutu GC (szybki `OutOfMemoryException`)**, wzorowany na OpenJDK
(`ShenandoahNoProgressThreshold=5`, `ShenandoahCriticalFreeThreshold=1`; `shenandoah_globals.hpp`,
`ShenandoahHeap::allocate_memory`, `ShenandoahMetricsSnapshot::is_good_progress`):
- Cykl robi postęp, jeśli ponad rezerwą ewakuacji zostawia co najmniej `GCShenCriticalFreePercent`
  (1%) sterty w wolnych regionach. Taki cykl zeruje licznik.
- Full GC, który tyle nie zostawił, i tak robi postęp, jeśli od poprzedniego full GC mutator
  zaalokował co najmniej 1% sterty. Inaczej zwiększa licznik.
- Po `GCShenNoProgressThreshold` (5) full GC bez postępu z rzędu nieudana alokacja od razu kończy
  się `OutOfMemoryException`, bez kolejnego GC.
- Nieudana alokacja nie uruchamia cyklu, więc każda taka porażka cofa licznik o jeden. Następna
  nieudana alokacja znów uruchomi full GC, który wyzeruje licznik, jeśli program złapał wyjątek i
  zwolnił pamięć.
- Skąd drugi warunek: OpenJDK wymaga samego wolnego miejsca, liczonego w bajtach wolnych w
  partycji mutatora. Tam regiony są małe (od 256 KB), a rezerwa ewakuacji to ok. 5% sterty. Tu
  region ma 4 MB, a rezerwa to co najmniej 3 regiony. Na stercie 64 MB (16 regionów, 3 w
  rezerwie) z ok. 36 MB żywych danych żaden cykl nie zostawia całego regionu ponad rezerwą.
  Program mimo to działa dalej na miejscu, które cykle zwalniają w zajętych regionach (smoke
  `shen-conc-pressure-full`: 3–8 MB alokacji między kolejnymi full GC, bez drugiego warunku OOM).
  W GCSimulatorze przed OOM między ostatnimi full GC mutator alokuje 0–14 MB, czyli najwyżej
  0,15% sterty 10 GB.

Konfiguracje GCSimulatora blisko limitu (1 test naraz, timeout 300 s, z limitem 4 przebiegi na
konfigurację):

| Konfiguracja | stock GC | Shenandoah przed limitem | Shenandoah z limitem |
|---|---|---|---|
| 45, 257, 275 (`-lt 2`, dane rosną bez końca) | OOM po 47–78 s | timeout | OOM po 35–49 s |
| 270 (40% danych przypiętych) | PASS 23 s | 1 z 3 przebiegów | 3 z 4 PASS (13–17 s), raz OOM po 30 s |
| 285 (ok. 9 GB żywych danych przy limicie 10,3 GB) | PASS 34–43 s | timeout | OOM po 53–68 s |
| 295 (jak 285) | PASS 34–43 s | timeout | 2 z 4 PASS (24–30 s), 2 razy OOM po 38–42 s |

- 270, 285 i 295 nadal przegrywają ze stock GC, ale już nie wiszą do timeoutu.
- Shenandoah potrzebuje zapasu: rezerwy ewakuacji (5% sterty) plus 1% wolnego miejsca. Bez
  generacji każdy cykl znakuje całe 9 GB, a stock mieści te dane w limicie.
- OpenJDK ma ten sam kompromis: przy stercie zapełnionej żywymi danymi Shenandoah rzuca
  `OutOfMemoryError` po `ShenandoahNoProgressThreshold` full GC bez postępu.

### Etap 10 — natywne komponenty testów i poprawki harnessu (linux-x64)

**Natywne biblioteki testów.** `run-runtime-tests.sh build` buduje projekty CMake z `src/tests`
tak jak `src/tests/build.sh` (`eng/native/gen-buildsys.sh`, clang): 39 bibliotek w kilka sekund,
w drzewie `<out>/native` odpowiadającym `src/tests`. Każdy test kopiuje biblioteki swojego
`CMakeProjectReference`, tak jak `CopyNativeProjectBinaries` w drzewie testów.

**Poprawki harnessu znalezione przy okazji:**
- `CORE_ROOT`: `JIT/Directed/tls/TestTLSWithLoadedDlls` sam uruchamia `corerun -l <biblioteka>`.
  `run` składa `CORE_ROOT` z frameworka testowanego runtime'u i `corerun` z buildu (`CORERUN`).
  Proces potomny dziedziczy ustawienia, więc też działa na Shenandoah.
- `JIT/Regression/JitBlue/Runtime_101046` ma `.csproj` i `.ilproj` o tej samej nazwie (C# to
  źródło referencyjne IL). Oba pisały do tych samych katalogów `bin`/`obj`. Wariant IL buduje się
  teraz do `<nazwa>_il` i w wynikach występuje jako `Runtime_101046_il`.
- Klasyfikacja testów IL: `il_libraries` nie rozwijał `$(MSBuildProjectName)` w `Compile`, więc
  768 z 840 projektów IL uznanych za biblioteki miało `.entrypoint`. Szły przez `ShenILRunner`
  zamiast jako exe. Dwa z nich (`Runtime_106607`, `Runtime_84522`, klasa niepubliczna) przechodziły
  bez uruchomienia czegokolwiek. Teraz bibliotek IL jest 72. Runner, który nie znajdzie żadnego
  przypadku testowego, zwraca błąd.

**Wyniki** (pełne przebiegi `src/tests/JIT`, priorytet 0+1, 4 testy naraz):

| Tryb | PASS | FAIL | SKIP |
|---|---|---|---|
| stock GC | 6474 | 6 | 146 |
| Shenandoah | 6473 | 7 | 146 |
| verify (`GCShenVerify=1 GCShenContinuous=1`) | 6473 | 7 | 146 |

- Jedyna różnica względem stock to nadal `tailcall_v4/hijacking` (etap 9: R2R wyłączone, OSR;
  z frameworkiem z barierami przechodzi, etap 11).
- 6 porażek wspólnych ze stock GC:
  - `forceinlining/AttributeConflict` i `PositiveCases` sprawdzają decyzje inliningu.
  - `Arrays/misc/arrres_il_r`, `b16102` i `ObjectStackAllocationTests` mają własne asercje.
  - `Runtime_101046_il` pada też na oficjalnym runtime 10.0.15. Natywna funkcja (clang) zakłada,
    że wywołujący rozszerzył `int16` ze znakiem, a JIT podaje wartość z `ldind.u2` bez
    rozszerzenia. W `issues.targets` test jest wykluczony tylko dla mono i wasm/Apple.
- Nie buduje się 7 z 6509 projektów (pakiety spoza nuget.org, tester `debuginfo`).

### Etap 11 — ReadyToRun z barierami (crossgen2, linux-x64)

Do tej pory współbieżny Shenandoah wyłączał R2R (L7), więc cały framework był JIT-owany przy
starcie. Teraz crossgen2 kompiluje kod z LRB, a VM używa kodu obrazu tylko wtedy, gdy jego bariery
pasują do GC.

- **Format R2R** (`inc/readytorun.h`, `ReadyToRunConstants.cs`):
  - helper `READYTORUN_HELPER_LoadReferenceBarrier = 0x34` → `CORINFO_HELP_LOAD_REF_BARRIER`
    (`readytorunhelpers.h`);
  - flaga nagłówka `READYTORUN_FLAG_LOAD_REFERENCE_BARRIERS = 0x100`.
  - Wersja formatu się nie zmienia. Runtime bez tej zmiany nie zna helpera 0x34, więc nie
    rozwiąże fixupów takiego obrazu.
- **crossgen2 `--load-reference-barriers`** (tylko linux-x64):
  - ustawia `CORJIT_FLAG_GC_LOAD_BARRIERS`, więc ta sama faza JIT wstawia bariery;
  - mapuje helper na `ReadyToRunHelper.LoadReferenceBarrier` i oznacza obraz flagą;
  - w obrazie kompozytowym flaga jest w nagłówku obrazu kompozytowego.
- **Bez inline fast path w kodzie R2R** (wersja 1, fast path dodaje etap 12). `getEEInfo` w crossgen2 nie podaje adresu
  stanu GC (`gcLoadBarrierState = null`), więc JIT woła helper przy każdym loadzie, a helper sam
  sprawdza null i stan.
  - Komórka helpera jest importem *eager* (`EagerImports`): adres jest rozwiązywany przy ładowaniu
    obrazu, bez thunka delay-load.
  - Dlatego wąski kill set helpera (tylko RAX) zostaje poprawny: `call [rip+komórka]` nie zużywa
    rejestru.
  - Gorące metody i tak są rekompilowane w tier1 z inline fast path.
- **VM** (`ReadyToRunInfo::Initialize`): obraz (dla komponentu: jego obraz kompozytowy) jest
  używany tylko, gdy `READYTORUN_FLAG_LOAD_REFERENCE_BARRIERS` == `UseLoadReferenceBarrier()`.
  - Obraz bez barier pod współbieżnym Shenandoah, albo z barierami bez LRB (stock GC, Shenandoah
    STW), jest odrzucany. Moduł działa wtedy dalej, JIT-owany.
  - `DOTNET_ReadyToRunLogFile` zapisuje każdą decyzję.
  - `EEConfig::DisableReadyToRun` (etap 1) usunięte.
- **Znaleziony i naprawiony błąd: statyk typu wartościowego spoza version bubble.**
  - Kod R2R pobiera adres takiego pola z dynamicznego helpera VM (fixup `FieldAddress`,
    `getHelperForInitializedStatic` → `DynamicHelpers::CreateReturnIndirConst`). Helper czyta box
    ze slotu statyku *bez bariery* i zwraca `box + 8`.
  - Między ewakuacją boxa a aktualizacją slotu (update-refs) daje to adres kopii from-space, a
    zapisy przez niego giną. Przy stockowym GC (kompaktowanie STW) problem nie istnieje.
  - Box trafia do zwykłej sterty, jeśli struktura ma referencje (bez referencji: FOH). Dotyczy to
    np. `public static` pól-struktur z innych assembly.
  - Poprawka: przy wymaganym LRB `MethodTable::AllocateRegularStaticBox` alokuje box w POH, jak
    dla `[FixedAddressValueType]`. Shenandoah nigdy nie ewakuuje regionów `Pinned`.
  - Typy kolekcjonowalne i statyki wątkowe idą przez zarządzany helper
    (`StaticFieldAddressUnbox_Dynamic`), który ma bariery.
  - Test `src/tests/shenandoah/r2r/StaticsTest`: 20 mln inkrementacji `Statics.S.Count` w kodzie R2R
    pod ciągłym współbieżnym GC.
    - Przed poprawką: wynik 14 477 240 (28% zapisów utraconych, box przesunięty 500 razy), a
      `GCShenVerify` zgłasza „the mutator wrote to a from-space copy".
    - Po poprawce: wynik dokładny w 4 trybach.
- Pozostałe ścieżki R2R przejrzane pod kątem odczytów referencji z heapu przez VM. Żadna nie
  zwraca kodowi R2R referencji wczytanej z heapu bez bariery:
  - fixupy dają uchwyty, MethodTable, adresy pinowanych magazynów statyków i słowników (loader
    heap);
  - helpery R2R to te same implementacje co dla JIT;
  - stringi to `IND(IND(komórka))` z LRB w kodzie.
- **Budowanie bez Arcade**:
  - `src/tests/shenandoah/crossgen2/build-crossgen2.sh` buduje crossgen2 z tego repozytorium
    zwykłym SDK i z nuget.org. `build.props`/`build.targets` zastępują `Directory.Build.*`
    repozytorium, a klasę `System.SR` generują z `Resources.resx`.
  - `compile-framework.sh` kompiluje 172 assembly frameworka 10.0.15 w ~75 s na 4 rdzeniach.
    Wejście już jest R2R; crossgen2 kompiluje IL ponownie.
  - CoreLib ma tyle samo metod co bez barier (43 906), a kod jest większy o 12,6%.
  - Sparse checkout potrzebuje `src/libraries/Common/src` i `src/tools/illink/src/ILLink.Shared`.

**Start aplikacji** (Console + LINQ + `System.Text.Json`, mediana z 30 naprzemiennych uruchomień):

| Konfiguracja | Start |
|---|---|
| oficjalny framework, stock GC | 75,6 ms |
| oficjalny framework, Shenandoah STW (bez LRB, R2R używane) | 76,3 ms |
| framework z naszego crossgen2 **bez** barier (bez danych PGO/mibc), stock GC | 88,6 ms |
| **framework z barierami, Shenandoah współbieżny** | **100,5 ms** |
| oficjalny framework, Shenandoah współbieżny (wszystko JIT, stan sprzed etapu 11) | 284,1 ms |
| framework z barierami, stock GC (obrazy odrzucone, wszystko JIT) | 263,5 ms |

- Start pod współbieżnym Shenandoah jest 2,8× szybszy.
- Z pozostałych ~25 ms różnicy ~13 ms to brak danych PGO (oficjalny build kompiluje z `.mibc`).
  Reszta to wywołania helpera bez fast path i praca współbieżnego GC. Dane PGO dodaje etap 13.
- Z `TieredCompilation=0` (mediana z 10 uruchomień): ~120 ms zamiast ~530 ms.

**Testy:**
- `run-smoke.sh` z `LRB_FRAMEWORK`: 66/66.
  - 13 nowych trybów sprawdza decyzję o obrazach w logu R2R: przyjęte/odrzucone zgodnie z GC,
    także pod verify+aggressive, z wieloma wątkami, degeneracją, full GC i OOM ewakuacji.
  - Z `TieredCompilation=0` kod R2R działa do końca programu.
- `tailcall_v4/hijacking` przechodzi pod Shenandoah i verify.
- `src/tests/GC` (priorytet 0+1, bez GCSimulator, jak w etapie 8):
  - Shenandoah: 175 PASS / 28 SKIP;
  - verify (`GCShenVerify=1 GCShenContinuous=1`): 175 PASS / 28 SKIP.
- `src/tests/JIT` w trybie verify: 6474 PASS / 6 FAIL / 146 SKIP. Porażki to dokładnie te 6, które
  występują ze stock GC, więc różnica z etapu 10 (`hijacking`) zniknęła.
- `r2r/run-r2r-statics.sh`: 4/4.

### Etap 12 — inline fast path LRB w kodzie ReadyToRun (linux-x64)

W etapie 11 kod R2R wołał helper bariery przy każdym loadzie referencji, bo nie znał adresu
słowa stanu GC. Teraz testuje stan inline, jak kod JIT, a adres słowa czyta z komórki importu:

```
mov  r11, qword ptr [rip+komórka]   ; READYTORUN_HELPER_IndirectGCLoadBarrierState
test byte ptr [r11], 2              ; READYTORUN_GCLoadBarrierStateMask = GC_STATE_HAS_FORWARDED
je   DONE
call qword ptr [rip+komórka helpera]
DONE:
```

- **Format R2R**: `READYTORUN_HELPER_IndirectGCLoadBarrierState = 0x04` (nie helper, tylko
  komórka, jak `IndirectTrapThreads`) i stała `READYTORUN_GCLoadBarrierStateMask = 0x2`
  (`static_assert` z `GC_STATE_HAS_FORWARDED` w VM).
  - Komórka jest importem *eager*: VM wpisuje do niej `g_gc_lrb_state` przy ładowaniu obrazu
    (`jitinterface.cpp`, ten sam `switch` co `IndirectTrapThreads`).
  - Obraz z barierami jest przyjmowany tylko przy wymaganym LRB (etap 11), więc `g_gc_lrb_state`
    wskazuje wtedy już na słowo stanu GC i się nie zmienia.
  - Obrazy z etapu 11 działają dalej (nie odwołują się do komórki), ale runtime sprzed etapu 12 nie
    rozwiąże komórki 0x04 w nowych obrazach.
- **JIT-EE**: `CORINFO_EE_INFO::gcLoadBarrierStateIndirection` (nowy GUID, superpmi,
  `CorInfoTypes.cs`). crossgen2 podaje komórkę i maskę, gdy kompiluje z barierami. VM podaje
  `null` (JIT w runtime dalej testuje słowo bezpośrednio, `test byte ptr [rip+state], 2`).
- **JIT**:
  - `Compiler::compLoadRefBarrierUsesStateCell()`: komórka zamiast adresu i włączony fast path.
  - Tylko wtedy R11 (`REG_LOAD_REF_BARRIER_STATE`) dochodzi do kill setu wywołania bariery, i w
    LSRA (`compHelperCallKillSet`), i w GC info (`emitGetGCRegsKilledByNoGCCall`). Kill set w JIT
    runtime się nie zmienia. R11 nie jest argumentem ani wynikiem helpera.
  - `genLoadRefBarrierFastPath` przyjmuje wywołanie przez komórkę helpera (zawarte
    `IND(adres)`), jeśli cel nie używa R11. Wywołanie bez fast path zostaje, gdy cel potrzebuje
    R11, przy komórce pośredniej (R2R delay-load) i przy fast tail callu.
  - `mov r11` jest w każdym miejscu bariery (7 bajtów), także w pętli. Wyniesienie go z pętli
    wymagałoby węzła IR zamiast sekwencji w codegen.
- **Znaleziony i naprawiony błąd (z etapu 2): za ostry `noway_assert` w `genCodeForCpObj`.**
  - Checked JIT podczas kompilacji frameworka: assert w `MsQuicConfiguration+CacheKey:Equals(object)`
    (unbox struktury 176 B z 3 referencjami).
  - Faza LRB kopiuje strukturę z heapu do tempa i nakłada barierę na każdy slot. Kopia większa niż
    próg unrollu (64–256 B, zależnie od ISA) i z mniej niż 4 referencjami (od 4 przejmuje ją
    `CORINFO_HELP_BULK_WRITEBARRIER`) jest `CpObj` ze źródłem w heapie i celem na stosie.
  - Taka kopia to zwykłe `movsq`, bez stuba `ASSIGN_BYREF`, więc jest poprawna. Assert wymagał
    jednak źródła-lokala bez względu na cel.
  - W Release kompilacja FullOpts takiej metody kończyła się błędem i JIT ponawiał ją w MinOpts
    (sprawdzone na JIT bez poprawki: crossgen2 tworzy listing FullOpts bez kodu, potem MinOpts).
    Kod był poprawny, ale nieoptymalizowany: w R2R i w tier1.
  - Poprawka: assert sprawdza źródło tylko dla celu poza stosem (`dstOnStack`). Test: `LrbSmoke`
    `huge-structs` (struktura 320 B z 3 referencjami: unbox, pole, element tablicy).
- **Weryfikacja kodu**:
  - Disassembly (crossgen2 `--codegenopt JitDisasm`) jak wyżej.
  - System.Text.Json: 4026 wywołań bariery w 3052 metodach, wszystkie z fast path.
  - Framework (172 assembly) kompiluje się Checked JIT-em bez assertów (przed poprawką CpObj:
    171/172).
  - Framework jest większy o 5,6% niż z etapu 11 (61,5 → 64,9 MB), CoreLib o 4%.

**Wydajność** (mikrobenchmark, kod R2R z `TieredCompilation=0`, współbieżny Shenandoah poza
cyklem, 1024 obiekty w cache, ns na element, mediana z 9 przebiegów):

| Kod | Lista (`n = n.Next`) | Tablica (`a[i]`, `a[i].Payload is string`) |
|---|---|---|
| R2R bez barier, stock GC | 1,59 | 3,73 |
| **R2R z barierami, fast path (etap 12)** | **1,60** | **4,39** (+18%) |
| R2R z barierami, zawsze helper (etap 11) | 1,90 (+19%) | 6,40 (+71%) |

- W liście koszt bariery chowa się w zależności load → load; w tablicy są dwie bariery na element.
- Kod JIT (tier1) robi tablicę w 1,62 ns niezależnie od barier: R2R woła
  `CORINFO_HELP_READYTORUN_ISINSTANCEOF` dla `is string`, JIT porównuje MethodTable inline.
- Start aplikacji (hello: Console + LINQ + JSON) się nie zmienia: mediana 91,0 → 91,8 ms
  (30 naprzemiennych uruchomień), z `TieredCompilation=0` różnica sparowana +1 ms przy rozrzucie
  ±7 ms. Start to głównie ładowanie typów, fixupy i JIT, a gorący kod i tak trafia do tier1.

**Testy:**
- `run-smoke.sh` z `LRB_FRAMEWORK` i Checked JIT: 66/66 (obrazy przyjęte/odrzucone zgodnie z GC).
- `r2r/run-r2r-statics.sh`: 4/4.
- `src/tests/GC` (priorytet 0+1, bez GCSimulator, 2 testy naraz):
  - Shenandoah: 175 PASS / 28 SKIP;
  - verify (`GCShenVerify=1 GCShenContinuous=1`): 174 PASS / 1 FAIL / 28 SKIP. Porażka to
    `GCHandleCollector/Usage` z przypisu ¹ etapu 8 (zakłada brak innych GC). Uruchomiony
    osobno pod verify pada 8/8 także z frameworkiem z etapu 11, więc nie jest regresją.
- `src/tests/JIT` w trybie verify (priorytet 0+1, 4 naraz): 6474 PASS / 6 FAIL / 146 SKIP,
  dokładnie te same testy co w etapie 11 (porażki jak ze stock GC).

### Etap 13 — framework z barierami skompilowany z danymi PGO (`.mibc`, linux-x64)

Oficjalny build kompiluje framework z profilami scenariuszy (statyczne PGO). Etap 11 ich nie
miał, co dawało część różnicy w starcie względem oficjalnego frameworka. Teraz framework z
barierami powstaje z tymi samymi danymi i tak samo jak w oficjalnym buildzie.

- **Dane**: paczka `optimization.linux-x64.MIBC.Runtime` w wersji z `eng/Version.Details.props`
  (`1.0.0-prerelease.26080.1`), z publicznego feedu dnceng `dotnet10-transport` (na nuget.org jej
  nie ma).
  - W paczce jest 6 profili scenariuszy: Adhoc, FirstTimeXP, FSharp, HelloWorld, OrchardCore i
    TechEmpower.
  - Feed przekierowuje pobieranie na host blobów (`*.vsblob.vsassets.io`), więc sieć sesji musi
    przepuszczać oba hosty.
- **Scalanie jak w `crossgen-corelib.proj`**: `dotnet-pgo merge --compressed false` daje
  `StandardOptimizationData.mibc` (17,9 MB); wynik jest deterministyczny.
  - dotnet-pgo jest budowany z tego repozytorium, zwykłym SDK i z nuget.org
    (`crossgen2/build-dotnet-pgo.sh`, te same `build.props`/`build.targets` co crossgen2).
  - `crossgen2/get-mibc.sh` pobiera paczkę i scala ją.
- **Kompilacja jak w oficjalnym buildzie**: crossgen2 `-m StandardOptimizationData.mibc
  --embed-pgo-data` (`crossgen-corelib.proj` dla CoreLib, `eng/codeOptimization.targets` dla
  reszty frameworka). `compile-framework.sh` z `MIBC=<plik>`; `BARRIERS=0` kompiluje bez barier
  do porównań.
  - Profil wskazuje, co prekompilować, m.in. instancje generyczne. Daje też liczniki bloków i
    profile klas (układ bloków, guarded devirtualization).
  - `--embed-pgo-data` zapisuje profil w obrazie (sekcja `PgoInstrumentationData`), z którego
    korzysta tier1 w runtime.
- **Zgodność z oficjalnym buildem**: nasz crossgen2 *bez* barier, z tymi danymi, daje praktycznie
  te same obrazy co oficjalne.
  - CoreLib 15 566 848 B vs 15 577 896 B, `System.Linq` 686 592 B vs 696 656 B.
  - Suma 172 assembly: 59,95 MB vs 61,63 MB; oficjalne pliki są dodatkowo podpisane.
  - Start jest taki sam (tabela niżej).
- **Rozmiar z barierami**: 67,5 MB zamiast 64,9 MB bez PGO, CoreLib 16,97 MB zamiast 15,69 MB.
  Profil dodaje do obrazów metody, których bez niego nie ma, prawie wyłącznie instancje
  generyczne: `System.Linq` ma 1533 skompilowane metody zamiast 1059 (generycznych 1483 zamiast
  1010).
- **JIT przy starcie** (Console + LINQ + `System.Text.Json`, `System.Runtime.JitInfo`,
  deterministyczne):

  | Framework | Metody kompilowane przez JIT | Bajty IL |
  |---|---|---|
  | oficjalny, stock GC | 137 | 8564 |
  | **z barierami i PGO, Shenandoah współbieżny** | **137** | **8564** |
  | z barierami bez PGO (etap 12), Shenandoah współbieżny | 257 | 12 891 |

  Pod współbieżnym Shenandoah JIT kompiluje teraz przy starcie dokładnie te same metody co przy
  oficjalnym frameworku ze stock GC.

**Start aplikacji** (ta sama aplikacja, mediana z 80 naprzemiennych uruchomień):

| Konfiguracja | Start | p25–p75 |
|---|---|---|
| oficjalny framework, stock GC | 77,3 ms | 70,5–85,5 |
| nasz crossgen2 bez barier, z PGO, stock GC | 77,7 ms | 68,5–86,9 |
| framework z barierami bez PGO (etap 12), Shenandoah współbieżny | 86,9 ms | 80,1–99,4 |
| **framework z barierami i PGO, Shenandoah współbieżny** | **79,1 ms** | 72,8–87,7 |

- Mediany różnic w parach: PGO −7,5 ms względem etapu 12; nasz build bez barier −1,2 ms względem
  oficjalnego (szum).
- Współbieżny Shenandoah startuje 5 ms wolniej niż oficjalny framework ze stock GC (mediana
  różnic w parach; rozrzut ±10 ms). Przed etapem 11 (wszystko JIT) start trwał 284 ms.
- Pozostała różnica to kod bariery w R2R (obrazy z barierami są o 13% większe niż bez nich,
  przy tych samych danych PGO) i praca współbieżnego GC.

**Testy:**
- Kompilacja frameworka z PGO Checked JIT-em: 172/172 bez assertów.
- `run-smoke.sh` z `LRB_FRAMEWORK` (framework z barierami i PGO) i Checked JIT: 66/66.
- `r2r/run-r2r-statics.sh`: 4/4.
- `src/tests/GC` (priorytet 0+1, bez GCSimulator, 2 testy naraz):
  - Shenandoah: 175 PASS / 28 SKIP;
  - verify: 174 PASS / 1 FAIL / 28 SKIP. Porażka to znowu `GCHandleCollector/Usage` (przypis ¹
    etapu 8).
- `src/tests/JIT` w trybie verify (priorytet 0+1, 4 naraz): 6474 PASS / 6 FAIL / 146 SKIP,
  dokładnie te same testy co w etapie 12.

### Etap 14 — adres słowa stanu wczytywany przed pętlą w kodzie R2R (linux-x64, domyślnie wyłączone)

Bariera w kodzie R2R ładuje adres słowa stanu z komórki importu przy każdym wywołaniu
(`mov r11, [rip+komórka]`, etap 12). Adres się nie zmienia, więc w pętli wystarczy go wczytać raz
przed nią. Optymalizacja jest zrobiona i przetestowana, ale w pomiarach pętle zwolniły, więc
domyślnie jest wyłączona. Włącza ją `JitLoadRefBarrierHoistState=1` (w crossgen2
`--codegenopt JitLoadRefBarrierHoistState=1`). Wyłączona daje framework bajt w bajt identyczny
z JIT-em etapu 13.

- **IR**: wywołanie bariery w pętli z wyniesieniem dostaje drugi argument,
  `WellKnownArg::LoadRefBarrierState`, przekazywany w R11 (`REG_LOAD_REF_BARRIER_STATE`). Reszta
  barier go nie ma: inline check sam ładuje adres z komórki, więc ich kod się nie zmienia.
- **Faza LRB** (`LrbStateHoisting`, `loadrefbarriers.cpp`) działa po optymalizacjach pętli, więc
  sama wyznacza pętle (DFS i pętle naturalne; graf przepływu się nie zmienia). Pętla się
  kwalifikuje, gdy:
  - nie ma w niej wywołań ani niczego, co zabija rejestry caller-saved: bariery zapisu GC,
    operacji blokowych, intrinsików zamienianych na wywołania;
  - ma preheader, czyli jedną krawędź wejścia z bloku `BBJ_ALWAYS` w tym samym regionie EH;
    po fazach pętli preheadery nie są już gwarantowane;
  - leży cała w regionie EH nagłówka.

  Bariery dostają lokal `TYP_I_IMPL` najbardziej zewnętrznej kwalifikującej się pętli wokół
  nich. Lokal jest ustawiany w jej preheaderze ładowaniem komórki (`IND` niezmienny, bez faultu).
- **Codegen**: z argumentem zostaje samo `test byte ptr [r11], 2`. R11 nadal jest w kill secie
  bariery, choć helper go zachowuje. Pierwsza wersja podawała adres każdej barierze i nie
  miała tego killa. Alokator zaczął wtedy trzymać w R11 inne wartości żyjące w poprzek barier i
  przy następnej barierze musiał je spillować, także poza pętlami (System.Linq: 223 metody
  większe). W pętli jest więc `mov r11, reg` zamiast ładowania komórki:

  ```
  mov  rdx, qword ptr [rip+komórka]   ; preheader
  LOOP: ...
  mov  r11, rdx
  test byte ptr [r11], 2
  je   DONE
  call qword ptr [rip+komórka helpera]
  ```
- **Zasięg**: w CoreLib 242 pętle, czyli 405 z 46 851 barier (0,9%). Żaden adres nie trafia na
  stos, 8 pętli trzyma go w rejestrze callee-saved. W System.Linq jest jedna taka metoda, w
  System.Text.Json trzy, w System.Collections pięć.

**Pomiar.** `ReadBench` R2R, `TieredCompilation=0`, współbieżny Shenandoah, Intel Xeon 2,1 GHz
(AVX-512), 4 vCPU w maszynie wirtualnej. Miarą jest minimum z kilku przeplatanych uruchomień,
sparowane przy tym samym położeniu kodu. JIT nie wyrównuje pętli w obrazach AOT, a położenie
metody potrafi zmienić czas o ±10%. Dlatego benchmark ma metodę wypełniającą o różnej długości,
która przesuwa pętle o 16, 32 i 48 B. Test A/A (dwie kopie
identycznego binarium) różni się o ≤1% dla tablicy i listy, ale dla drzewa nawet o 5%.

| Pętla | etap 13 (ns/op, minimum) | wyniesienie, `mov r11, reg` | wyniesienie, adres stale w R11 (bez killa) |
|---|---|---|---|
| tablica (`a[i].Value`) | 0,537–0,576 | +1…+14% | +7…+10% |
| lista (pointer chasing) | 5,08–5,19 | +6,5…+14% | +12…+18% |
| drzewo (wyszukiwanie BST) | 60,6–65,5 | w szumie (−9…+13%) | w szumie |

- Forma z `mov r11, reg` jest wolniejsza przy każdym z 4 położeń, a forma bez killa przy obu
  zmierzonych (przesunięcie 0 i 32 B). Dużego zysku nie należało oczekiwać: ścieżką krytyczną
  obu pętli jest load elementu (`a[i]`, `n.Next`), a ładowanie komórki od niego nie zależy.
- Przyczyny nie dało się zbadać, bo maszyna wirtualna nie udostępnia liczników PMU. Na innych
  procesorach wynik może być inny, dlatego kod został, z przełącznikiem.
- Uwaga do etapu 13: crossgen2 miał wtedy w swoim katalogu Release JIT sprzed poprawki CpObj z
  etapu 12. W `System.Net.Quic` metoda `MsQuicConfiguration.CacheKey.Equals` była więc
  skompilowana w MinOpts (poprawnie, tylko wolniej). Pozostałe 171 obrazów jest identycznych z
  obrazami JIT-u z poprawką, a pomiarów startu to nie dotyczy (Quic nie jest ładowany).


**Testy** z frameworkiem skompilowanym z `JitLoadRefBarrierHoistState=1`:
- Framework Checked JIT-em: 172/172 obrazów bez assertów. Release: 172/172, z czego 37 różni się
  od obrazów bez przełącznika, a łączny rozmiar jest ten sam (67 547 292 B).
- Smoke (`LRB_FRAMEWORK`): 66/66. `r2r/run-r2r-statics.sh`: 4/4.
- `LrbSmoke` skompilowany R2R z przełącznikiem (7 z 498 barier z adresem z rejestru, w pętlach
  `Arrays`, `Atomics`, `BulkCopies` i async `MoveNext`) uruchomiony z `TieredCompilation=0` pod
  współbieżnym Shenandoah z `GCShenVerify` i agresywną heurystyką, w 4 trybach (ciągłe cykle,
  `PhaseDelayMs=2`, `GCgen0size=0x80000`, oba naraz): exit 100, wynik jak bez przełącznika.
- `src/tests/GC`: Shenandoah 175 PASS / 28 SKIP; verify 174 PASS / 1 FAIL
  (`GCHandleCollector/Usage`) / 28 SKIP, jak w etapie 13.
- `src/tests/JIT` w trybie verify: 6474 PASS / 6 FAIL / 146 SKIP, dokładnie te same testy co w
  etapie 13.

### Następne kroki
1. Krótszy final mark przy dużym tempie alokacji: SATB (bariera zapisu przed nadpisaniem w
   JIT i CoreLib) albo kolejka nowych wartości zamiast brudzenia stron.
2. Fast path LRB na arm64 i Windows x64.
3. Kompaktowanie regionów humongous w full GC; `GCGlobalHeapHistory`/`GCPerHeapHistory`.
4. Alokacja w lukach regionów z pinami (po full GC i między cyklami): bez niej dużo pinów
   rozsianych po stercie ją fragmentuje (`GCSimulator_270`).
5. Tryb generacyjny (jak generational Shenandoah w OpenJDK): przy dużej ilości żywych danych
   blisko limitu każdy cykl znakuje całą stertę (`GCSimulator_285/295`).
6. Kolejne katalogi `src/tests` (baseservices, interop) przez `runtime-tests`.
7. Ocena `JitLoadRefBarrierHoistState=1` (etap 14) na innych procesorach i z licznikami PMU.
   Jeśli tam się opłaci, kolejnym krokiem byłby kill set bez R11 tylko w pętlach z wyniesieniem.
