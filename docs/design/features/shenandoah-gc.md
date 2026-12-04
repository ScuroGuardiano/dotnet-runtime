# Shenandoah dla CoreCLR — plan (fork `dotnet/runtime`, baza `v10.0.15`)

Status: **etapy 1–5 ukończone** (bariery L1–L6, L8, L10, L11; `libclrgcshen.so` z regionami i ewakuacją; z `GCShenConcurrent=1` współbieżny marking, współbieżna ewakuacja i współbieżny update-refs, zweryfikowane zatruwaniem i weryfikacją markingu; domyślnie cykl STW), następny jest etap 6 (heurystyki, Full GC), patrz §6. Platforma docelowa prototypu: **linux-x64**.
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
[init-update-refs STW] (krótka) -> koniec ewakuacji (LRB tylko rozwiązuje forwarding), update-watermark = top
 concurrent update-refs -> poprawianie pól heapu (CAS F->T) do update-watermark regionu
[final-update-refs STW] -> strony brudne od final-mark (kopie heap→heap) + korzenie, gc_state=0, zwrot regionów cset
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
| L6 | kod C++ VM czytający pola obiektów (mirrory `object.h`, statyki, sync blocki, refleksja, …) | centralnie: `OBJECTREF`/`REF<T>` w release na linux-x64 to klasa z LRB (`USE_LRB_OBJECTREFS`, `vars.hpp`); surowe odczyty poprawione ręcznie (etap 4) |
| L11 | ładunki referencji z heapu, które JIT typuje jako `byref` (element tablicy statyk wątkowych w `fgExpandThreadLocalAccessForCall`) | JIT: przy wymaganym LRB ładunek ma typ `TYP_REF` (etap 4) |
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


### Następne kroki (etap 6)
1. Heurystyki startu cyklu (adaptive: tempo alokacji vs czas cyklu), zamiast stałego budżetu.
2. Full GC (STW mark-compact) jako ostatni fallback zamiast `FatalError` przy braku regionów
   w ewakuacji; wiele wątków GC.
3. Zdarzenia ETW/EventPipe dla faz; tryb współbieżny jako domyślny po pomiarach (koszt: bariery
   wyłączają ReadyToRun).
