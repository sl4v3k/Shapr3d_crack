# Analiza: licencja Shapr3D 26.x i patch uniwersalny

Cel: zastąpić patch z hard-coded offsetami uniwersalnym patcherem sygnaturowym
z wyborem planu `0..5`, który działa również po aktualizacji Shapr3D.

Analiza wykonana na:

* `26.221.12592.0` — `Shapr3D.dll` (RVA z oryginalnego patchera),
* `26.230.12636.0` — zainstalowany `Shapr3D.dll` (weryfikacja runtime),
* `26.203.12356.0` — pełna dekompilacja Hex-Rays (`Shapr3D.dll.c`).

## 1. Co robił stary patcher

Stary program (`Shapr3D-26.221.12592.0 ... --inmemory-patcher`) wpisywał bajty
pod stałe RVA w `Shapr3D.dll`:

| RVA (26.221) | oryginał | patch | znaczenie |
|---|---|---|---|
| `0x1CB0980` | `32 C0 C3` | `32 C0 FE C0 C3` | globalna funkcja-feature zwraca `true` |
| `0x2C7BCD0` | `83 FA 0C 0F 94 C0 C3` | `48 33 C0` | helper limitu zwraca `1` |
| `0x2C7BD3D` | `48 8B 44 24 20` | `33 C0 90 90 90` | zwraca `0` zamiast liczby projektów |
| `0x25CA043` | `75 04` (`jne +4`) | `90 90` | zawsze ścieżka permisywna |
| `0x26EDA92` | `84 C0` (`test al,al`) | `FE C0` (`inc al`) | wymusza gałąź eksportu JT |
| `0x2C701B5` | `E9 47 02 00 00` | `E9 33 02 00 00` | przeskok w funkcji bąbelka UI |
| `0x2C703F7` | `BA 0F 00 00 00` | `BA 0E 00 00 00` | **ID komunikatu UI**, nie plan |

Wnioski:

* `0x2C703F7` nie jest wartością planu. To `mov edx, 0xF` (ID komunikatu)
  zmieniane na `0xE`.
* `0x2C701B5` i `0x2C703F7` dotyczą funkcji budującej górny bąbelek
  („Limited Access Version” / „Upgrade”), a nie obiektu licencji.
* Patch `0x2C701B5` **nie usuwa bąbelka** w 26.230: oba cele skoku
  (`0x2CB9591` i `0x2CB957D`) leżą wewnątrz tej samej funkcji, która i tak
  wywołuje `add overlay`. Dlatego potrzebny jest nowy patch (patrz §6).
* Sam display helper planu (`0x2B193F0` / `0x2B194F0`) tylko mapuje wartość
  na nazwę. Patchowanie go nie przyznaje uprawnień.

## 2. Plan / enum

`sub_182AD4000` (26.203) mapuje wartość na nazwę. Zakres potwierdzony:

| wartość | plan |
|---:|---|
| 0 | Basic / Free |
| 1 | Pro |
| 2 | Edu |
| 3 | Solo |
| 4 | Studio |
| 5 | Custom Plan |

## 3. Struktura `MTAccount` (26.230, runtime)

`MTAccount` nie jest publicznym typem WinRT — to wewnętrzna klasa managed.
Menedżer konta jest singletonem:

```
[Shapr3D.dll + 0x1505918]        -> MTAccountManager (statyczny obiekt)
[MTAccountManager + 0x18]        -> MTAccount
```

Zaobserwowany układ `MTAccount` (offset → zawartość):

```
MTAccount
  +0x00  MethodTable (Shapr3D.dll+0x1368F0)
  +0x08  ref  (kolekcja/lista)
  +0x10  ref
  +0x18  ref
  +0x20  ref  (kolekcja)
  +0x28  bool = 1
  +0x29  bool = 1
  +0x35  bool  <- stan konta / bramka „Edu”; 0 = normalny
  +0x48  ref -> MTAccountManager (back-reference)
  +0x68  ref  (obiekt, MT = Shapr3D.dll+0x94FA8)
  +0x90  ref / native handle  <- NIE wpisywać tu planu!
  +0xC8  ref  (obiekt, MT = Shapr3D.dll+0x147078)
  +0xF8  ref  (obiekt, MT = Shapr3D.dll+0x147078)
  +0x130 ref
  +0x140 int = 4
  +0x144 int = -1
  +0x190 tablica int (7, 1, 2, 3, 4, ...)
```

Najważniejsze:

* `MTAccount+0x90` to **referencja**, nie `Nullable<plan>`. Wpisanie tam
  `(plan << 32) | 1` nadpisuje wskaźnik i uszkadza stertę GC — objawia się to
  crashem `mrt100_app.dll` (`0xc0000005`) przy ładowaniu projektu.
* `MTAccount+0x35` jest czytane przez `sub_182741BD0` (zwraca
  `*(uint8_t*)(account + 0x35)`), m.in. w funkcji bąbelka i w checku Edu.
  W normalnym stanie jest `0`.

## 4. Struktura `MTTeam` i miejsce planu

Plan (`SubscriptionDisplayTier`) należy do obiektu **`MTTeam`** (`IMTTeam`),
nie do `MTAccount`.

```
MTTeam
  +0x00  MethodTable
  +0x60  ref
  +0x68  ref
  +0x78  0x10001
  +0x80  1
  +0x88  String  TeamID
  +0x90  Nullable<SubscriptionDisplayTier> header (hasValue = 1)
  +0x94  plan (0..5)
  +0x98  bool (4-byte)
  +0x9C  bool
  +0xA0  String  Name ("slavek's Team")
  +0xA8  bool
  +0xAC  bool
  +0xB0  bool
  +0xB4  bool
  +0x100 bool
  +0x140 bool
  +0x150 bool
  +0x160 ref
  +0x190 0x101
```

Zapis planu:

```
qword [team + 0x90] = (plan << 32) | 1
```

`1` w niskim bajcie oznacza „Nullable ma wartość”; plan jest w górnym dwordzie.
Przykład Studio (4): `0x0000000400000001`.

W 26.230 istnieje **kilka klonów `MTTeam`** (dashboard, account state, project
service). Przed poprawką jeden miał plan `4`, a pozostałe `0` — dlatego część
funkcji nadal zachowywała się jak Free. Patcher zbiera **wszystkie** dokładne
klony i zapisuje plan do każdego.

Ścieżka szybka (może się zmienić po odświeżeniu konta):

```
manager+0x68 -> +0x8 -> +0x8 -> +0x8 -> +0x60 -> MTTeam
```

Fallback: skan sterty wokół menedżera po sygnaturze obiektu (MT w
`Shapr3D.dll`, `+0x90` = 0/1, `+0x94` = 0..5, `+0xA0` = poprawny `String`,
`+0x78 = 0x10001`, `+0x80 = 1`, `+0x190 = 0x101`).

## 5. Uprawnienia `IMTTeam`

Metadata .NET Native zawiera gettery:

```
IMTTeam.get_IndividualSubscription
IMTTeam.get_SeatBasedSubscription
IMTTeam.get_CreditBasedSubscription
IMTTeam.get_SubscriptionDisplayTier
IMTTeam.get_EnterpriseImportExport
IMTTeam.get_LagrangeSolver
IMTTeam.get_SyncForbidden
IMTTeam.get_PrivateCloud
IMTTeam.get_EnhanceScreenshot
IMTTeam.get_PrusaExport
IMTTeam.get_BambuExport
IMTTeam.get_OrcaExport
IMTTeam.get_IncrementalSync
IMTTeam.get_ZstdCompression
IMTTeam.get_MultiTierIntroductionEnabled
IMTTeam.get_ReferralProgramV1
IMTTeam.get_StudioTierExperiment
IMTTeam.get_Spaces
IMTTeam.get_Users
IMTTeam.get_Plans
```

Są to 4-bajtowe bool-e w obiekcie `MTTeam` (obserwowane pod offsetami
`+0x98..+0xB4`, `+0x100`, `+0x140`, `+0x150`). Dokładne przypisanie
nazwa→offset nie jest jeszcze odwzorowane 1:1; plan `+0x94` plus patche kodu
wystarczają w testach do działania:

* tworzenia projektu (`DashboardPage_NewProject`),
* importu (`DashboardPage_Import` → natywny dialog Open),
* eksportów,
* wizualizacji.

## 6. Bąbelek „Limited Access Version” — dlaczego zostawał

Funkcja budująca górny bąbelek (26.230 RVA `0x2CB9140`, 26.221 `0x2C700xx`)
obsługuje kilka komunikatów:

| StringLiteral | klucz |
|---|---|
| `0x160FA30` | `Overlay.InfoBubble.unlockAll` = „Limited Access Version” |
| `0x160FA80` | `Overlay.InfoBubble.UpgradeFromEDU.message` |
| `0x160F9E0` | `Overlay.InfoBubble.upgrade` |
| `0x160F990` | `Overlay.InfoBubble.seeDetails` |
| `0x160F938` | `Overlay.InfoBubble.getDiscount` |
| `0x160FAE8` | `GracePeriod.InfoBubble.seeDetails` |

Gałąź „unlockAll” jest wybierana, gdy którykolwiek z warunków zawiedzie:

```c
if (sub_1825FFEB0()
 && !sub_182741BD0()          // MTAccount+0x35 == 0
 && sub_182940680()
 && sub_1823DF5A0(...)
 && count > 0)
    /* getDiscount */
else
    /* unlockAll = Limited Access Version */
```

Wszystkie te checki dotyczą stanu subskrypcji/konta, nie samego pola planu.
Dlatego ustawienie `MTTeam+0x94 = 4` nie usuwa bąbelka.

### 6.1. Dlaczego bąbelek powstaje i jak go naprawdę usunąć

Budowniczy bąbelka (26.231 `sub_182CBA850`, RVA `0x2CBA850`) sprawdza
**skopiowaną** subskrypcję na obiekcie strony:

```c
if (pageVM + 0xC0) {                       // hasValue kopii Nullable
    NullableGet(pageVM + 0xC0, &payload);
    if (payload.tier == 1)                 // Edu
        bubble(unlockAll + UpgradeFromEDU.message);
    else if (dateValid(payload.expiration))
        bubble(inGracePeriod + GracePeriod.seeDetails);
    else
        state(16);                         // brak bąbelka
} else {
    /* checki uprawnień → „Limited Access Version” / „Upgrade” */
}
```

Kluczowy jest `pageVM + 0xC0`: to 88-bajtowa kopia
`Nullable<SubscriptionInfo>` z `MTUserProperties+0x38`, tworzona **raz**, przy
budowie strony. Gdy jest pusta (`hasValue == 0`), aplikacja idzie ścieżką
uprawnień i pokazuje „Limited Access Version”.

Kolejność zdarzeń przy starcie Shapr3D jest niekorzystna: project page VM
powstaje bardzo wcześnie (zanim konto/`MTUserProperties` zostanie wypełnione),
więc jego kopia bywa pusta mimo poprawnego obiektu licencji. Test
`--no-code-patches` z poprawnym tierem (plan 2, tier 1) nadal pokazuje
„Limited Access Version” — czyli sam zapis bloku nie wystarcza.

Dlatego patcher robi dwie niezależne rzeczy:

1. **wypełnia prawdziwy obiekt licencji** (`MTUserProperties+0x38`) — z niego
   korzystają feature-checki i inne ścieżki aplikacji;
2. **bubble gate** — gdy kopia na page VM jest pusta, budowniczy bąbelka
   dostaje ścieżkę dokładnie taką, jak dla licencji perpetualnej
   (`state 16` = brak bąbelka). Wypełniona kopia zachowuje oryginalną logikę
   aplikacji (Edu / karencja / brak bąbelka).

### 6.1a. Bubble gate — pusty snapshot ≠ „Limited Access”

Budowniczy (26.231 `sub_182CBA850`) testuje flagę kopii i przy zerze spada do
gałęzi uprawnień:

```asm
41 38 87 C0 00 00 00   cmp  byte [r15+0xC0], al   ; kopia ma wartość?
0F 85 rel32            jne  has_value
<gałąź uprawnień>      ; -> „Limited Access Version”
has_value:
  getter; tier==1 -> bąbelek Edu
          data ważna -> bąbelek karencji
          inaczej -> state(16)  ; brak bąbelka
```

Licencja perpetualna (tier ustawiony, daty zerowe — dokładnie to zapisuje
patcher) kończy w `state(16)`. Patch wpisuje `E9 rel32` na **początku gałęzi
uprawnień** (adres fall-through po `jne`), więc pusta kopia zachowuje się jak
ważna licencja bez terminu, a wypełniona kopia nadal wchodzi przez nietknięte
`jne` w oryginalną logikę (Edu / karencja / `state 16`).

Adresowanie jest strukturalne, nie po RVA:

* kotwica `C0 00 00 00 0F 85` (disp32 `0xC0` z `cmp` + `jne`) jest unikalna
  w `.text` w 26.221 i 26.231;
* ogon `state(16)` jest szukany **wewnątrz funkcji z `.pdata`**: wzorzec
  `mov rcx,[reg+disp]; cmp byte [rcx],0; mov edx,imm32; call`, po którym
  natychmiast następuje epilog funkcji (`add rsp` + `pop` + `ret`). Blok
  `state(15)` powyżej ma po sobie sprawdzanie dat, więc nie pasuje.

Wynik: 26.221 `0x2C70004 → 0x2C703ED`, 26.231 `0x2CBA8A4 → 0x2CBAC8D`.

Że kopia na page VM jest jednak wypełniana, gdy blok zdążył powstać przed
budową strony, potwierdza plan 2 (tier `1`): aplikacja pokazuje wtedy swój
bąbelek „For Educational Purposes Only”. Pusta kopia (start z przywróconym
projektem) daje `state(16)`, czyli brak bąbelka.

### 6.2. `Nullable<SubscriptionInfo>` — układ 88 bajtów

Z konstruktora `sub_182906860` (26.221, RVA `0x2906860`):

```c
RhpInitMultibyte(dst, 0, 88);          // dst = Nullable<SubscriptionInfo>
RhpCopyMultibyte(dst + 8, &value, 80); // payload 80 B
 dst[0] = 1;                           // hasValue
```

czyli `hasValue` jest pod `+0x00`, a payload (80 B) pod `+0x08`. Payload:

| offset | typ | znaczenie |
|---:|---|---|
| `+0x00` | ref | SubscriptionID (może być `0`) |
| `+0x08` | int | tier subskrypcji |
| `+0x0C` | int | pole serwerowe (typ/okres) |
| `+0x10` | int | pole serwerowe (porównywane z `3` w checku feature 0) |
| `+0x18` | DateTimeOffset | data początkowa + flaga `Nullable` pod `+0x28` |
| `+0x30` | DateTimeOffset | data końcowa + flaga `Nullable` pod `+0x40` |
| `+0x48` | bool | flaga (m.in. ścieżka Edu) |

Konstruktor mapuje typ subskrypcji z serwera na tier:

```c
switch (serverType) {
  case 0: tier = 0; break;   // Free
  case 1: tier = 3; break;   // Pro
  case 2: tier = 2; break;   // Solo
  case 3: tier = 1; break;   // Edu
}
// osobna gałąź seat-based (Studio) ustawia tier = 4
// osobna gałąź credit-based ustawia tier = 4
```

Nazwy enumu (z tabeli metadanych): `Free, Edu, Solo, Pro, Studio, Enterprise`,
czyli **kolejność tierów subskrypcji to 0 Free, 1 Edu, 2 Solo, 3 Pro, 4 Studio,
5 Enterprise** — inna niż enum wyświetlany w UI (`0 Basic, 1 Pro, 2 Edu,
3 Solo, 4 Studio, 5 Custom`). Stąd mapowanie w `SubscriptionPlanValue()`.

Patcher zapisuje `hasValue = 1` i tier; daty zostają zerowe. Sprawdzone na
`26.231`: wyzerowane daty dają gałąź `state 16` (bez bąbelka karencji), a
wpisanie przyszłej daty również nie tworzy bąbelka (data nie jest „w okresie
karencji”), więc wersja z zerami jest bezpieczniejsza i stabilna.

> Uwaga: sam obiekt licencji nie zastępuje wszystkich checków. Limit projektów
> w tej wersji jest liczony osobną ścieżką (helper `cmp edx,12; sete al; ret`
> + licznik starych projektów), dlatego patche `project limit`,
> `feature stub` i `legacy project count` nadal są potrzebne. Test
> `--no-code-patches` z poprawnym tierem pokazuje paywall
> „Create unlimited projects with Shapr3D Solo” — czyli te checki nie czytają
> `Nullable<SubscriptionInfo>`, tylko własne flagi.

## 7. Podejście uniwersalne

1. Znajdź `Shapr3D.exe` po nazwie procesu i modułu (nie po heurystyce).
2. Wczytaj sekcję `.text` przez `ReadProcessMemory`.
3. Znajdź sygnatury z wildcardami; dla planu wylicz:
   * `staticRva` z `lea rel32`,
   * offset wartości planu z `cmp dword [r8+disp], 2`.
4. Zbierz wszystkie `MTTeam` (ścieżką menedżera lub skanem sterty) i zapisz
   plan przy wstrzymanych wątkach, po ponownej walidacji wskaźnika.
5. W trybie watch utrzymuj **obiekt licencji** i plan zespołów: pierwsze 30 s
   co 3 ms (page VM kopiuje blok tuż po starcie), potem co 50 ms; co ~5 s pełny
   rescan klonów Team, bo Shapr3D tworzy nowe klony po odświeżeniu konta.
   Ponieważ page VM potrafi skopiować pusty blok zanim konto się pojawi,
   budowniczy bąbelka ma dodatkowy patch `bubble gate` (sekcja 6.1a): pusta
   kopia kończy w `state(16)`, tak jak pełna licencja perpetualna.
6. `plan.txt` obok EXE jest wspólnym źródłem wyboru — działający watcher
   przełącza plan bez restartu i bez walki dwóch instancji (plik czytany co
   250 ms).

## 8. Sygnatury i wyniki

| element | 26.221 RVA | 26.230 RVA | 26.231 RVA |
|---|---:|---:|---:|
| feature stub | `0x1CB0980` | `0x1CC92E0` | `0x1CC92E0` |
| project limit | `0x2C7BCD0` | `0x2CC4D80` | `0x2CC64A0` |
| permission gate 25CA | `0x25CA03A` | `0x25FFF5A` | `0x260028A` |
| JT export gate | `0x26EDA89` | `0x2727D79` | `0x27280D9` |
| legacy project count | `0x2C7BD3D` | `0x2CC4DED` | `0x2CC64FD` |
| legacy bubble | 221 only (`0xF`) | not applicable (`0x10`) | not applicable (`0x10`) |
| subscription fill | `0x25D587B` | — | `0x260BA8B` |
| plan pattern | `0x2AD4850`** | `0x2B19D40`** | `0x2B1A8B0`** |
| manager static | `0x1521988` | `0x1505918` | `0x1505918` |

Wersja 26.231.12704.0 `#965bd644`: SHA256
`1F73ED095F2C542B8828232611A516C7FE759272E75F07043EA36576D7E18939`
(`Shapr3D.dll`, 52 823 552 B, `.text` `0x16CC000`, `.pdata` 136 600 funkcji).

\* RVA epilogu wyliczany przez patch (dopasowanie funkcji + `.pdata`), nie jest stałą w kodzie.
\** Trafienie wzorca C (`sub_...` mapujące tier → nazwę); RVA może się różnić między przebudowami.

Test runtime na 26.230 i 26.231:

```
manager = 0x188967EADB0
account = 0x188967EAE28   ([manager+0x18])
team    = 0x188968F0D08   ("slavek's Team")
[team+0x90] = 0x0000000400000001   (Studio, hasValue=1)
```

Po patchu (26.230/26.231):

* projekt tworzy się i otwiera bez crashu `mrt100_app.dll`,
* import otwiera natywny dialog wyboru pliku (UIA: okno „Open”),
* eksporty i wizualizacja działają,
* brak bąbelka „Limited Access Version” w otwartym projekcie (plany 0, 1, 3, 4,
  5; plan 2 Edu pokazuje bąbelek Edu — tak zachowuje się prawdziwa licencja Edu),
* `--once` na 26.231: `project limit` patchowany pod `0x2CC64A0`, plan 4
  zapisany do wszystkich znalezionych `MTTeam`,
* dashboard po powrocie z projektu (26.231, plany 0–5):

| plan | karta | przycisk |
|---:|---|---|
| 0 | „Free · 1 member” | „Upgrade” |
| 1 | „Pro · 1 member” | „Invite Members” |
| 2 | „Edu · 1 member” | „Upgrade” |
| 3 | „Solo · 1 member” | „Invite Members” |
| 4 | „Studio · 1 member” | „Invite Members” |
| 5 | „Custom Plan · 1 member” | „Invite Members” |

Testy powtarzalne: plan 4 otwarcie projektu + `New Project` 4/4 bez bąbelka i
bez paywalla; blok licencji w pamięci utrzymuje się (`01 … tier`).

### 8.0.1. `.pdata` — dlaczego dopasowania są odporne na przebudowę

Sam wzorzec bajtowy nie wystarcza, gdy ta sama sekwencja występuje w kilku
funkcjach. Patcher czyta więc tablicę `RUNTIME_FUNCTION` z `.pdata`
(`BeginAddress`, `EndAddress`) i używa jej jako dodatkowego warunku:

* `feature stub` i `project limit` muszą zaczynać się dokładnie w
  `BeginAddress` — to odrzuca `mov al,1; ret` będące końcówką większej funkcji,
* `subscription fill` jest znajdowany po kształcie
  (`mov rcx,[manager+0x28]; mov rcx,[rcx+0x10]; ... mov r8d,0x58; ...
  lea rb?,[rax+0x38]`) — offsety `0x28/0x10/0x38` są **odczytywane z kodu**,
  a nie zaszyte; jeśli wzorzec zniknie, obiekt jest szukany po odcisku
  (GUID + e-mail + stringi konta) skanem sterty wokół menedżera,
* `project limit` znajduje funkcję 7-bajtową po rozmiarze z `.pdata` i treści
  (`cmp edx,imm; sete al; ret` lub jej warianty po patchu), więc kolejność
  helperów `sete`/`setne` nie ma znaczenia — w 26.231 jest odwrotna niż w
  26.221/26.230.

Etykieta planu: dashboard liczy ją przez `sub_182B193F0` (czyta `MTTeam+0x94`)
i zapisuje wynik w cache widoku. Sam późny zapis pamięci nie odświeża cache,
dlatego patcher dodatkowo nadpisuje *funkcję mapującą tier → nazwę*
(`sub_182B194F0`): `cmp ecx,6; jae default` → `push imm8; pop rcx; nop; nop`.
Dzięki temu każde zapytanie o nazwę planu (dashboard, team switcher, tooltipy)
zwraca wybrany plan, niezależnie od tego, którą kopię `MTTeam` widzi UI.
Zweryfikowane runtime: karta zespołu pokazuje „Studio  1 member”.

## 8a. Przycisk „Upgrade…” w dashboardzie (analiza historyczna)

> Rozwiązanie opisane w 8b (patch gettera) zastąpiło wnioski z tej sekcji.

Karta zespołu pokazuje nazwę planu oraz link „Upgrade…”. Ten link **nie** jest
wyliczany z planu zespołu (`MTTeam+0x94`) — po ustawieniu wszystkich klonów na
plan 4 i pełnym przebudowaniu strony (otwarcie projektu → powrót do dashboardu)
nadal się pokazuje.

Z metadanych .NET Native (`Shapr3D.dll`) widać właściwe źródło: strona dashboardu
ma właściwość `ShouldShowUpgradeButton`, a serwis konta wystawia
`HasSubscription` / `CanUpgradeSubscription` / `NextAvailableSubscriptionTier`
oraz pola `_subscriptionTier`, `_isComplimentarySubscription`,
`<HasSubscription>k__BackingField`. To stan **konta** (z usługi Shapr3D), a nie
plan zespołu. Dlatego link zostaje, dopóki konto nie jest „subscribed”.

Aby go ukryć uniwersalnie, trzeba osobnego patcha gettera
`get_ShouldShowUpgradeButton` (zwracać `false`) albo wymuszenia
`HasSubscription = true` w serwisie konta. Oba wymagają znalezienia adresu tej
funkcji/obiektu sygnaturą — nie jest to ten sam obiekt co `MTTeam`, więc obecny
patch planu tego nie obejmuje.

### 8b. Rozwiązanie właściwe: patch gettera `get_InviteOrUpgradeButtonTitle`

Getter (26.221: `sub_182AD36C0`, RVA `0x2AD36C0`) wybiera tytuł przycisku:

```asm
sub rsp, 0x28
lea rax, [manager_static]        ; 0x181521988 (26.221)
mov rdx, [rax]
mov rax, [rdx+0x18]              ; MTAccount
80 78 35 00            cmp  byte [rax+0x35], 0
74 2b                  je   L_upgrade       ; flaga konta = 0 -> "Upgrade…"
83 b9 94 00 00 00 02   cmp  dword [rcx+0x94], 2
0f 94 c0               sete al
84 c0                  test al, al
75 1d                  jne  L_upgrade       ; plan Edu (2) -> "Upgrade…"
                       ; fallthrough -> "Invite…"
```

Patcher NOP-uje oba skoki warunkowe (`74 ??`, `75 ??` → `90 90`), więc getter
zawsze schodzi do gałęzi `Invite`, która ładuje prawdziwy, zlokalizowany napis
`Dashboard.Teams.InviteButton.title` („Invite Members…”).

* Sygnatura: `80 78 35 00 ?? ?? 83 B9 ?? ?? ?? ?? 02 0F 94 C0 84 C0 ?? ??`
  — unikalna w 26.221 i 26.230 (1 trafienie w każdej).
* Offsety patchy: `+4` (pierwszy `je`) i `+18` (drugi `jne`).
* Plan `> 0` i `!= 2` → NOP-y (Invite). Plan `0` lub `2` → przywrócenie
  oryginalnych bajtów skoków ze snapshotu `.text` (Free/Edu celowo widzą Upgrade).

To patch **kodu**, więc jest trwały — nie znika przy nawigacji ani
przerenderowaniu dashboardu (w przeciwieństwie do podmiany HSTRING).
Zweryfikowane runtime: plan 4 → „Studio · 1 member” + „Invite Members…”;
plan 2 → „Edu · 1 member” + „Upgrade…”.

**Dlaczego wcześniejsza podmiana tekstu była zła:** napis `Upgrade…` jest
odtwarzany od zera przy każdym przerenderowaniu (nowe bufory HSTRING), więc
trzeba było skanować całą prywatną stertę (~1 GB) cyklicznie, co kosztowało
kilkanaście sekund na przebieg. Patch gettera usuwa ten problem u źródła.

## 9. Czego nie robimy

* Nie zapisujemy planu pod `MTAccount+0x90` — to referencja, nie Nullable.
* Patchujemy display helper planu (`sub_182B194F0`), ale wyłącznie po to, by UI
  pokazywało właściwą nazwę — nie zmienia to logiki uprawnień.
* Patch etykiety dotyczy gettera `get_InviteOrUpgradeButtonTitle` (wybór napisu),
  nie zmienia stanu subskrypcji ani danych konta.
* Nie podmieniamy już tekstu w pamięci HSTRING — patch kodu jest trwały i tańszy.
* Nie traktujemy `0x2C703F7` jako planu — to ID komunikatu UI.
* Nie modyfikujemy plików ani bazy Shapr3D; wszystko dzieje się w pamięci.

## 10. Odporność na kolejne wersje

Po aktualizacji uruchom:

```bat
UniversalShapr3DPatcher.exe --scan-file "C:\...\Shapr3D.dll"
```

Skan pokazuje, które sygnatury nadal mają 1 trafienie, a które zniknęły.
Zasady, które utrzymują uniwersalność:

* **żadnych zaszytych RVA** — adresy są liczone z `rel32`/`disp32`,
* **wildcardy na displacementach i paddingach**, które kompilator może zmienić,
* **findery strukturalne** dla funkcji jednowierszowych (`.pdata` + treść),
* **wybór epilogu po `.pdata`**, a nie po odległości od przypadkowego trafienia,
* **gate po semantyce** (np. `legacy bubble` tylko dla message id `0xF`),
* **wykrywanie stanu „already patched”** dla każdego wariantu (nowy, stary
  5-bajtowy stub, stary `xor rax,rax` w project limit), więc restart patchera
  nie psuje już działającej instancji,
* **idempotentne sygnatury** — region patchowany jest wildcardem, dzięki czemu
  ponowne uruchomienie i zmiana planu w locie nadal trafiają w to samo miejsce.

Offset planu jest wyliczany z wzorca `cmp dword [r8+disp],2`, więc jego zmiana
nie wymaga zmian w kodzie. Resolver Teamu ma fallback skanem sterty, więc zmiana
ścieżki `manager+0x68 -> ... -> +0x60` nie łamie patchera.
