# Universal Shapr3D Patcher

Uniwersalny, sygnaturowy patcher in-memory dla **Shapr3D 26.x** (UWP / .NET Native,
`Shapr3D.dll`). Działa bez hard-coded adresów: odnajduje funkcje i obiekt licencji
po wzorcach bajtowych, więc ten sam plik EXE można użyć po aktualizacji Shapr3D
(dopóki wzorce się nie zmienią).

> Używaj tylko na własnym komputerze i na własną odpowiedzialność. Patch modyfikuje
> pamięć działającej aplikacji; nie zmienia danych na serwerze Shapr3D.

## Szybki start

1. Uruchom Shapr3D.
2. Uruchom `run.bat` (dwuklik) i wybierz plan `0`–`5`.
3. Patcher zostaje w tle i utrzymuje wybrany plan (także po odświeżeniu konta
   lub restarcie Shapr3D).

Albo z wiersza poleceń:

```bat
UniversalShapr3DPatcher.exe --plan 4
UniversalShapr3DPatcher.exe --plan 4 --once
UniversalShapr3DPatcher.exe --plan 1 --no-wait
```

## Plany

| wartość | plan |
|---:|---|
| 0 | Basic / Free |
| 1 | Pro |
| 2 | Edu |
| 3 | Solo |
| 4 | Studio |
| 5 | Custom Plan |

Wartość `0` ustawia poprawny `Nullable` z wartością `0`; Shapr3D może wyświetlić
„Free” zamiast „Basic”, zależnie od dodatkowego warunku w UI.

## Zmiana planu w locie

Patcher zapisuje wybór do `plan.txt` obok EXE. Działający tryb watch odczytuje ten
plik co 250 ms, więc **nie trzeba zabijać starej instancji**:

```bat
echo 3 > plan.txt
```

Nowa instancja uruchomiona z `--plan N` również aktualizuje `plan.txt`, dzięki czemu
wszystkie działające kopie patchera ustawiają ten sam plan (koniec walki dwóch
watcherów o różne wartości). Jeśli patcher już działa, nowe uruchomienie tylko
zapisze `plan.txt` i zakończy się komunikatem `Patcher juz dziala (PID ...)` —
nie powstanie drugie okno ani druga pętla watch.

## Co patchuje

### Kod (sygnatury bajtowe)

| patch | co robi |
|---|---|
| `feature stub` | funkcja `xor al,al; ret` → `xor al,al; inc al; ret` (zwraca `true`) |
| `project limit` | funkcja limitu projektów → `xor rax,rax` + `sete al` (zwraca `1`) |
| `permission gate 25CA` | NOP na `jne +4` — zawsze ścieżka permisywna |
| `JT export gate` | `test al,al` → `inc al`, wymusza gałąź eksportu JT |
| `legacy project count` | zwraca `0` zamiast liczby projektów (patch ze starego 26.221) |
| `legacy bubble jump` | przeskok w funkcji bąbelka (patch ze starego 26.221) |
| `legacy bubble message` | ID komunikatu `0xF` → `0xE` (patch ze starego 26.221) |
| `limited banner bubble` | przeskakuje gałąź budującą bąbelek „Limited Access Version” do epilogu funkcji |
| `plan display override` | wymusza wybrany plan w funkcji `plan -> nazwa` (`sub_182B194F0`), dzięki czemu dashboard, przełącznik zespołów i tooltipy pokazują właściwą nazwę planu (np. „Studio”); patch jest idempotentny i aktualizuje się przy zmianie planu w locie |
| `invite button title` | NOP-uje oba warunki w getterze `get_InviteOrUpgradeButtonTitle`, przez co przycisk w karcie zespołu pokazuje „Invite Members…” zamiast „Upgrade…” (dla planów płatnych, poza Edu) |

Wszystkie wzorce są opcjonalne poza pierwszym; jeśli w przyszłej wersji
któryś zniknie, patcher wypisze `not found` i będzie działał dalej.
Patch `limited banner bubble` wybiera właściwe wystąpienie po położeniu epilogu
funkcji (sygnatura ma dwa trafienia w `.text`), więc nie zależy od stałego RVA.

### Obiekt licencji (plan)

Plan (`SubscriptionDisplayTier`) jest polem **obiektu `MTTeam`** (`IMTTeam`),
nie `MTAccount`. `MTAccount+0x90` to zwykła referencja — wpisanie tam wartości
planu uszkadza stertę GC i powoduje crash w `mrt100_app.dll` przy ładowaniu
projektu. Patcher **nigdy** nie dotyka `MTAccount+0x90`.

Układ `MTTeam` (26.230):

```
MTTeam
  +0x90  Nullable<SubscriptionDisplayTier>  (hasValue)
  +0x94  plan (0..5)
  +0xA0  Name (String)
```

Patcher zapisuje `qword [team+0x90] = (plan << 32) | 1`.

W 26.230 istnieje **kilka klonów `MTTeam`** (dashboard, account state,
project service). Patcher zbiera **wszystkie** dokładne klony i zapisuje plan do
każdego — inaczej część checków nadal czyta klon z planem `0`.

Team jest znajdowany dwustopniowo:

1. ścieżką menedżera (szybko):
   `manager+0x68 -> +0x8 -> +0x8 -> +0x8 -> +0x60`,
2. jeśli ścieżka się zmieni — skanem sterty wokół menedżera, po sygnaturze
   obiektu: MT w `Shapr3D.dll`, `+0x90` = 0/1, `+0x94` = 0..5,
   `+0xA0` = poprawny `String`, flagi `+0x78=0x10001`, `+0x80=1`, `+0x190=0x101`.

Zapis jest wykonywany przy wstrzymanych wątkach Shapr3D i po ponownej walidacji
wskaźnika — GC może przenosić obiekty między skanem a zapisem.

### Etykieta planu (display override)

Sam zapis `Team+0x94` nie wystarcza dla UI: dashboard buduje etykietę przez
`sub_182B193F0(team)` (odczyt `+0x94`), a wynik trafia do cache widoku. Dlatego
patcher dodatkowo patchuje **funkcję mapującą tier → nazwę** (`sub_182B194F0`):

```asm
; oryginał
83 F9 06        cmp  ecx, 6        ; tier
73 60           jae  default
; po patchu
6A xx           push imm8          ; wybrany plan
59              pop  rcx
90 90           nop; nop
```

Dzięki temu **każde** miejsce, które pyta o nazwę planu (dashboard, team
switcher, tooltipy, serializacja), dostaje nazwę wybranego planu — niezależnie od
tego, którą kopię `MTTeam` akurat widzi UI. Patch jest display-only: liczbowe
checki uprawnień nadal czytają `Team+0x94`.

## Tryby

```text
--plan 0..5         wybór planu (bez tego: menu interaktywne)
--once              zastosuj raz i zakończ
--no-wait           nie czekaj na Shapr3D, tylko zgłoś błąd
--pid N             wybierz konkretny proces
--no-code-patches   tylko plan, bez patchy kodu
--dump-account      pokaz strukture MTAccount i wszystkie MTTeam
--scan-file DLL     analiza pliku DLL bez uruchamiania Shapr3D
```

`--dump-account` czyta żywy proces (bez patchowania) i wypisuje m.in.
`MTAccountManager`, `MTAccount`, pole `+0x35`, oraz wszystkie klony `MTTeam`
z planem i nazwą.

`--scan-file` jest przydatne po aktualizacji: pokazuje, które sygnatury nadal
pasują i jaki układ obiektu licencji wykryto.

## Budowanie

Wymagany Visual Studio 2022 (x64). Uruchom:

```bat
build.bat
```

`build_noadmin.bat` buduje wariant `UniversalShapr3DPatcher_noadmin.exe` z
manifestem `asInvoker` — wygodny do testów bez UAC (zapis do pamięci Shapr3D
działa też bez podniesionych uprawnień; tylko manifest wymaga administratora).

Wariantu `_noadmin` używa się dokładnie tak samo jak zwykłego:

```bat
UniversalShapr3DPatcher_noadmin.exe --plan 4
UniversalShapr3DPatcher_noadmin.exe --plan 4 --once
UniversalShapr3DPatcher_noadmin.exe --plan 4 --no-wait
```

* `--plan 4` wybiera Studio; wybór trafia też do `plan.txt`, więc działający
  watcher może później zmienić plan bez restartu.
* Jeśli `OpenProcess` zostanie odrzucony (np. Shapr3D działa podniesiony lub pod
  innym użytkownikiem), użyj `UniversalShapr3DPatcher.exe` jako Administrator.

albo ręcznie:

```bat
call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
cl /nologo /EHsc /std:c++17 /O2 /MT /DNDEBUG /W3 UniversalShapr3DPatcher.cpp ^
   /Fe:UniversalShapr3DPatcher.exe /link /SUBSYSTEM:CONSOLE
```

## Weryfikacja

Sprawdzone na:

* `26.221.12592.0` — analiza statyczna, wszystkie sygnatury i układ licencji.
* `26.230.12636.0` — analiza statyczna + test runtime: zapis planów `0..5` do
  `MTTeam+0x90`, odczyt potwierdzony, projekt otwiera się bez crashu,
  import otwiera natywny dialog pliku, brak bąbelka „Limited Access Version”.

```
[+] feature stub             RVA 0x1CB0980 (221) / 0x1CC92E0 (230)
[+] project limit            RVA 0x2C7BCD0 (221) / 0x2CC4D80 (230)
[+] permission gate 25CA     RVA 0x25CA03A (221) / 0x25FFF5A (230)
[+] JT export gate           RVA 0x26EDA89 (221) / 0x2727D79 (230)
[+] legacy project count     RVA 0x2C7BD3D (221) / 0x2CC4DED (230)
[+] legacy bubble jump       RVA 0x2C701B5 (221) / 0x2CB9345 (230)
[+] legacy bubble message    RVA 0x2C703F7 (221) / 0x2CB9425 (230)
[+] limited banner bubble    RVA 0x2C70004 (221) / 0x2CB9194 (230)
[+] manager static           RVA 0x1521988 (221) / 0x1505918 (230)
```

## Struktura `MTAccount` / `MTTeam`

`MTAccount` to wewnętrzna klasa managed, nie publiczny typ WinRT:

```
[Shapr3D.dll+0x1505918]  -> MTAccountManager
[MTAccountManager+0x18]  -> MTAccount
```

Zaobserwowane pola `MTAccount` (26.230):

```
+0x00  MethodTable
+0x08  ref        +0x10  ref        +0x18  ref
+0x20  ref (kolekcja)
+0x28  bool=1     +0x29  bool=1
+0x35  bool       <- stan konta / bramka Edu; 0 = normalny
+0x48  ref -> MTAccountManager
+0x68  ref
+0x90  ref / native handle  <- NIE wpisywać tu planu!
+0xC8  ref        +0xF8  ref
+0x130 ref
+0x140 int=4      +0x144 int=-1
+0x190 tablica int
```

Plan jest na `MTTeam` (`+0x90` Nullable header, `+0x94` wartość), nie na
`MTAccount`. Pełny opis: [ANALIZA.md](ANALIZA.md).

## Ograniczenia

* To patch klienta, nie serwera. Nie omija limitów/uprawnień weryfikowanych
  wyłącznie po stronie Shapr3D.
* Etykieta planu w dashboardzie jest wymuszana patchem `plan display override`
  i pokazuje wybrany plan (np. „Studio 1 member”) nawet gdy cache widoku powstał
  wcześniej.
* Przycisk w karcie zespołu („Upgrade…” / „Invite…”) zależy od bajtu konta
  `+0x35` i planu wybranego zespołu (`Team+0x94`). Dla płatnych planów poza Edu
  patcher patchuje getter `get_InviteOrUpgradeButtonTitle`, dzięki czemu przycisk
  pokazuje prawdziwy, zlokalizowany napis **„Invite Members…”**. Dla Basic/Free
  (`0`) i Edu (`2`) oryginalne zachowanie („Upgrade…”) zostaje. Kliknięcie nadal
  wykonuje akcję przypisaną do przycisku w danej wersji UI.

### Etykieta przycisku: „Upgrade…” → „Invite Members…”

Getter `get_InviteOrUpgradeButtonTitle` (26.221: `sub_182AD36C0`, RVA
`0x2AD36C0`) wybiera napis tak:

```asm
80 78 35 00   cmp  byte [account+0x35], 0
74 ??         je   upgrade          ; flaga konta = 0  -> "Upgrade…"
83 B9 94 00 00 00 02   cmp dword [team+0x94], 2
0F 94 C0      sete al
84 C0         test al, al
75 ??         jne  upgrade          ; plan Edu (2)     -> "Upgrade…"
              ; w przeciwnym razie -> "Invite…"
```

Patcher NOP-uje oba skoki (`74 ??` → `90 90`, `75 ??` → `90 90`), więc getter
zawsze schodzi do gałęzi „Invite…”. Sygnatura
`80 78 35 00 ?? ?? 83 B9 ?? ?? ?? ?? 02 0F 94 C0 84 C0 ?? ??` jest unikalna
w 26.221 i 26.230. Dla planów `0`/`2` patcher przywraca oryginalne bajty skoków
(ze snapshotu `.text`), więc te plany nadal pokazują „Upgrade…”.

Patch jest **trwały** (kod, nie napis) — nie trzeba go powtarzać przy
nawigacji/przerenderowaniu dashboardu.
* Jeśli przyszła wersja zmieni wzorce, `--scan-file` wskaże, co przestało pasować.
  Szczegóły analizy: [ANALIZA.md](ANALIZA.md).
