# Programowanie wyświetlacza e-paper (SWD) – dla zaawansowanych

Wyświetlacz e-paper BWRY 2.2 HA przychodzi z wgranym firmware'em BWRY i działa od razu z zestawem (koordynator
ESP32-C6). Ten dokument jest dla osób, które chcą **zrobić kopię**, **wgrać własny firmware** na układ Silicon Labs
EFR32FG22 albo **wrócić do firmware'u BWRY**. Do zwykłego używania z Home Assistant nic z tego nie jest potrzebne –
aktualizacje BWRY przychodzą przez radio. *English summary at the end.*

Oznaczenia pewności: **zweryfikowane** = sprawdzone na sprzęcie w tym projekcie; **hipoteza** = wniosek, którego nie
potwierdziliśmy; **nieznane** = nie badaliśmy.

## Co warto wiedzieć przed startem

- **Debug jest odblokowany.** Każda sprzedawana sztuka była raz programowana przez SWD (pełne skasowanie układu,
  potem obraz BWRY). Firmware BWRY, jego bootloader i nasze narzędzia produkcyjne **nigdy nie włączają blokady
  debugowania**, więc sonda SWD łączy się z układem od razu – bez kasowania i bez utraty danych.
- **Aktualizacje radiowe (OTA) przyjmują tylko obrazy podpisane kluczem BWRY** (Ed25519). Własny firmware wgrasz
  wyłącznie przez SWD. Po wgraniu własnego firmware'u wyświetlacz przestaje współpracować z BWRY 2.2 HA, dopóki nie
  przywrócisz kopii z kroku 1 albo obrazu przywracania od KozdronLAB (niżej).
- **Nie włączaj blokady debugowania** (np. polecenia „lock” w narzędziach producenta układu) – może być nieodwracalna
  albo wymagać skasowania całego układu.
- Pracuj **z wyjętymi bateriami**: płytka jest wtedy zasilana 3,3 V z sondy. **Nigdy 5 V.**

![Ramka baterii 2× CR2450 – styki „+” i „–” służą też do zasilania z sondy](../img/ramka_baterii_2xcr2450.jpg)

## Pady SWD i zasilanie

![Spód płytki – pady SWD A2/A3/B8](../img/plytka_dol_pady_swd.jpg)

| Pad na spodzie | Sygnał | Pin MCU (QFN40) | Status |
|---|---|---|---|
| A3 | SWCLK | 22 (PA01) | zweryfikowane |
| A2 | SWDIO | 23 (PA02) | zweryfikowane |
| B8 | RESETn | 11 | zweryfikowane |
| styk „+” baterii | 3,3 V z sondy (**baterie wyjęte**) | – | zweryfikowane |
| styk „–” baterii | GND (wspólna masa z sondą) | – | zweryfikowane |
| PA03 (pin 24) | SWO | – | pad nieznany (nie wyprowadziliśmy) |

![MCU z opisem pinów SWD](../img/top_mcu_swd_pins.jpg)

Pady są małe i **łatwo je oderwać** przy lutowaniu przewodów. Do więcej niż jednej, dwóch sesji zrób prosty przyrząd
z pogo-pinami: trzy igły do A2/A3/B8 (od spodu, przez okienko baterii) i dwie do styków baterii, płytka dociśnięta
w wycięciu dopasowanym do obrysu. Przy ręcznym podłączeniu przytrzymaj igły/przewody, zamiast je lutować.

## Sondy

Potrzebna jest sonda SWD dla Cortex-M33 (Arm Debug Interface v5, DPIDR `0x6ba02477`).

| Sonda | Narzędzie | Status w tym projekcie |
|---|---|---|
| Klon ST-Link V2 z firmware'em Hybridlink (tryb CMSIS-DAP) | pyOCD | **zweryfikowane** (wszystkie odczyty, wgrywanie obrazów, odczyt NFC) |
| Raspberry Pi Pico z `debugprobe` (CMSIS-DAP) | pyOCD, OpenOCD | opisane połączenie, **nietestowane** |
| SEGGER J-Link | Simplicity Commander, J-Link Commander | **nietestowane** (typowa sonda dla układów Silicon Labs) |
| Inne CMSIS-DAP / DAPLink | pyOCD, OpenOCD | **nietestowane** |
| ST-Link z oryginalnym firmware'em ST, Black Magic Probe | – | nie nadawały się do odblokowania nowego modułu (brak potrzebnych sekwencji); na odblokowanej sztuce **nietestowane** |

Połączenia:

| Sygnał | ST-Link V2 (złącze 2×5) | Pico + debugprobe | Płytka |
|---|---|---|---|
| SWCLK | pin 2 | GP2 (pin 4) | pad A3 |
| SWDIO | pin 4 | GP3 (pin 5) | pad A2 |
| RESETn | pin 1 (RST) | GP1 (pin 2) | pad B8 |
| 3,3 V | pin 7 lub 8 | 3V3 OUT (pin 36) | styk „+” baterii |
| GND | pin 5 lub 6 | GND (pin 38) | styk „–” baterii |
| 5 V | **nie podłączać** (9/10) | **nie podłączać** (VBUS, 3V3_EN) | – |

![Opis złącza ST-Link V2](../img/programator_stlink_v2_pinout.jpg)

Znany problem klonu ST-Link z Hybridlink: sonda potrafi się zawiesić i przestać zasilać płytkę – odłącz USB sondy na
ok. 10 s i podłącz do innego portu (bez koncentratora).

## Krok 1. Kopia zapasowa (zawsze przed zmianą firmware'u)

Zrób kopię **całej pamięci flash (256 KiB)** i **strony UserData (1 KiB)**. Odczyt przez SWD nie zmienia układu.
Przykład z pyOCD i ogólnym celem Cortex-M (tak czytaliśmy pamięć w projekcie):

```bash
pip install pyocd
pyocd list                                                     # sonda widoczna?
pyocd cmd -t cortex_m -c "savemem 0x00000000 0x40000 flash_<EUI>.bin"
pyocd cmd -t cortex_m -c "savemem 0x0FE00000 0x400 userdata_<EUI>.bin"
pyocd cmd -t cortex_m -c "read32 0x0FE08000 0x200" > devinfo_<EUI>.txt   # DEVINFO (m.in. EUI-64), tylko do wglądu
```

- Zrób kopię dwa razy i porównaj sumy (`sha256sum`) – identyczne = dobry kontakt.
- Kopię trzymaj osobno dla każdej sztuki (po EUI-64 z naklejki albo z HA). Strona UserData przechowuje 32 bajty
  fabryczne (0x00–0x1F) – nie nadpisuj jej.
- Jeśli `pyocd list` nie widzi sondy albo nie ma odpowiedzi: zamień SWCLK↔SWDIO, sprawdź masę i 3,3 V na styku „+”,
  przytrzymaj RESETn (pad B8) przy podłączaniu zasilania.

## Krok 2. Wgranie własnego firmware'u

EFR32FG22 to zwykły Cortex-M33; wgrywasz obraz pod adres 0 (bez bootloadera BWRY) albo za własnym bootloaderem.
Narzędzia, które obsługują tę rodzinę układów (**w tym projekcie nietestowane** – sprawdzaliśmy tylko własne
narzędzia na pyOCD):

- **Simplicity Commander** (Silicon Labs) z J-Link: `commander flash moj_firmware.hex --device EFR32FG22C121F256GM40`.
- **pyOCD** z pakietem urządzenia Silicon Labs (CMSIS-Pack z algorytmem flash): `pyocd pack install efr32fg22`, potem
  `pyocd flash -t <cel z pakietu> moj_firmware.hex`. Ogólny cel `cortex_m` **czyta** pamięć, ale **nie programuje**
  flasha (brak algorytmu flash).
- **OpenOCD**, **J-Link Commander** i inne programatory SWD – jeśli Twoja wersja ma koordynator flash dla EFR32 serii 2.

Po wgraniu własnego firmware'u wyświetlacz nie zgłosi się do koordynatora BWRY (to oczekiwane).

## Krok 3. Powrót do firmware'u BWRY

Są dwie drogi:

1. **Własna kopia z kroku 1** (zalecane): wgraj `flash_<EUI>.bin` z powrotem **pod adres 0** (plik ma 256 KiB i
   zawiera bootloader BWRY, aplikację, slot B i rekordy rozruchu), np.
   `commander flash flash_<EUI>.bin --address 0x0` albo `pyocd flash -t <cel z pakietu> --base-address 0 flash_<EUI>.bin`.
   Stronę UserData zostaw bez zmian (kopia `userdata_<EUI>.bin` służy tylko do odtworzenia, gdyby została skasowana).
2. **Obraz przywracania BWRY od KozdronLAB**: obraz fabryczny wyświetlacza **nie jest publikowany** w wydaniach.
   Jeśli nie masz kopii, napisz na [kozdrond@gmail.com](mailto:kozdrond@gmail.com) i podaj numer seryjny albo EUI-64
   wyświetlacza (z naklejki albo z Home Assistant) – kupujący dostaje obraz przywracania przygotowany dla swojej
   sztuki, z instrukcją wgrania pod adres 0.

> **Nietestowane.** Wgrywania narzędziami ogólnymi (Simplicity Commander, pyOCD z pakietem Silicon Labs, OpenOCD,
> J-Link) **nie sprawdziliśmy** – w projekcie obrazy wgrywa własne narzędzie, które nie jest publiczne. Kroki wynikają
> z układu pamięci i dokumentacji narzędzi. Jeśli coś nie zadziała, napisz w Issues – wyświetlacz z odblokowanym SWD
> zawsze da się zaprogramować ponownie.

Po wgraniu odłącz sondę i włóż baterie. Wyświetlacz mrugnie na zielono przy pierwszym zgłoszeniu; w Home Assistant
włącz *Pairing mode* na koordynatorze → pojawi się „Wykryto wyświetlacz e-paper” → **Dodaj**. Firmware BWRY ma
wbudowany klucz publiczny BWRY, więc po powrocie wyświetlacz znów przyjmuje aktualizacje radiowe.

## Układ pamięci firmware'u BWRY

| Adres | Rozmiar | Zawartość |
|---|---|---|
| 0x00000–0x03FFF | 16 KiB | bootloader BWRY (A/B, weryfikacja podpisu Ed25519) |
| 0x04000–0x1FFFF | 112 KiB | slot A: nagłówek obrazu 0x200 B + aplikacja |
| 0x20000–0x3BFFF | 112 KiB | slot B (aktualizacja radiowa) |
| 0x3C000–0x3FFFF | 2 × 8 KiB | rekordy rozruchu (boot control) |
| 0x0FE00000 | 1 KiB | UserData (dane fabryczne modułu, nie nadpisywać) |

## Zasoby sprzętowe (dla programistów)

| Góra płytki | Spód płytki |
|---|---|
| ![Płytka od góry: EFR32FG22, kwarc, złącze panelu, antena](../img/plytka_gora_calosc.jpg) | ![Płytka od spodu: diody RGB i biała, antena NFC](../img/plytka_dol_calosc_cewka_nfc.jpg) |

| Element | Szczegóły | Status |
|---|---|---|
| Płytka | RFRTx023L | zweryfikowane |
| MCU | Silicon Labs **EFR32FG22C121F256GM40** (QFN40), Cortex-M33, **256 KiB flash** (DEVINFO), **32 KiB RAM**, radio 2,4 GHz IEEE 802.15.4 | zweryfikowane |
| Kwarc | 38,4 MHz (HFXO) | zweryfikowane |
| Panel e-paper | PDI **EL021TS1**, 2,2", 104 × 212 px, 4 kolory (czarny, biały, żółty, czerwony), kontroler COG **0x0302**, 3-wire SPI | zweryfikowane |
| Panel – piny | SDA PC00, SCK PC01, CS PC02, DC PC03, RST PC04, zasilanie panelu PC06 (**niski = włączony**), BUSY PA07 (**wysoki = gotowy**) | zweryfikowane |
| Panel – ramka | 5512 B, 2 bity/piksel: `00` czarny, `01` biały, `10` żółty, `11` czerwony; odświeżenie ok. 20 s | zweryfikowane |
| LED | RGB + biała; zielona PB01, czerwona PB02, niebieska PB03, biała PB04 (aktywne wysokim); świecą tylko przy przełączaniu pompy ładunku PC07 (ok. 5 kHz) | zweryfikowane |
| NFC | NXP NTAG I²C 1k (**NT3H1101 lub NT3H2111** – wariantu nie rozstrzygnęliśmy), I²C adres 0x55, SDA PD02, SCL PD03, zasilanie taga z PC05, wyjście FD → PA08 (open-drain, aktywne niskie, potrzebny pull-up w MCU) | układ i piny zweryfikowane, wariant nieznany |
| Zasilanie | 2× CR2450 równolegle (ok. 3 V), przetwornica SOT-23-6 | zweryfikowane |
| Przycisk | **brak** (sprężyny to tylko styki baterii) | zweryfikowane |
| Zewnętrzna pamięć flash | brak | zweryfikowane |
| Antena | ścieżka PCB na krawędzi | zweryfikowane |
| Wolne GPIO | PA00, PA03–PA06, PB00, PD00, PD01 | piny wolne, **pady nieznane** |
| Prąd snu | < 0,1 mA (dokładna wartość w µA niezmierzona) | częściowo |


## Zgodność z innym oprogramowaniem

EFR32FG22 to układ z rodziny Silicon Labs EFR32 serii 2 (xG22). Uczciwie:

| Oprogramowanie | Stan |
|---|---|
| Firmware BWRY (ten projekt, własny kod bare-metal) | **zweryfikowane** – działa na każdej sprzedanej sztuce |
| Silicon Labs Simplicity SDK / Simplicity Studio (RAIL, Connect, przykłady peryferiów) | układ jest wspierany przez producenta; **nie testowaliśmy** na tej płytce |
| Gecko Bootloader | wspierany przez producenta dla tej rodziny; **nietestowany** (BWRY używa własnego bootloadera) |
| Zephyr i inne RTOS | tylko jeśli dany system wymienia EFR32FG22/xG22 na liście wspieranych układów; **nietestowane** |
| Stosy Zigbee / Thread / Matter | **nie sprawdzaliśmy**, czy mieszczą się w 256 KiB flash / 32 KiB RAM tego wariantu |
| Programatory SWD: OpenOCD, pyOCD, J-Link, CMSIS-DAP | odczyt przez pyOCD + CMSIS-DAP **zweryfikowany**; reszta jak w tabeli sond |

Własny firmware musi sam obsłużyć panel (sekwencja kontrolera COG 0x0302 – źródła sekwencji w
[NOTICE.md](../../NOTICE.md)), LED (pompa ładunku) i NFC. Kod źródłowy firmware'u BWRY nie jest częścią tego
repozytorium; licencja plików firmware'u: [LICENSE](../../LICENSE).

## English summary

- The e-paper display ships with BWRY firmware and **SWD debug unlocked**: BWRY firmware, its bootloader and our
  production tools never enable the debug lock. BWRY OTA accepts only images signed with the BWRY key – your own
  firmware goes in over SWD only.
- SWD pads (bottom): **A3 = SWCLK (PA01)**, **A2 = SWDIO (PA02)**, **B8 = RESETn**; power 3.3 V/GND on the battery
  contacts **with the batteries removed** (never 5 V). Pogo pins recommended; the pads tear off easily.
- Verified probe: ST-Link V2 clone with Hybridlink (CMSIS-DAP) + pyOCD. Raspberry Pi Pico debugprobe, J-Link,
  OpenOCD, Simplicity Commander: not tested here.
- Back up first: `pyocd cmd -t cortex_m -c "savemem 0 0x40000 flash.bin"` and UserData
  (`savemem 0x0FE00000 0x400`). Restore BWRY: flash your own `flash_<EUI>.bin`
  backup back at **address 0** (needs a tool with an EFR32 series 2 flash algorithm, e.g. Simplicity Commander or pyOCD
  with the Silicon Labs pack). The BWRY display factory image is **not published** in the releases; without a backup,
  buyers get a restore image for their unit on request: e-mail kozdrond@gmail.com with the serial number or EUI-64.
  **Not tested:** flashing with these generic tools has not been tried on hardware (the project flashes with its own,
  non-public tool) - keep your backup and report problems in Issues.
- Hardware: EFR32FG22C121F256GM40 (Cortex-M33, 256 KiB flash, 32 KiB RAM, 2.4 GHz 802.15.4), PDI EL021TS1 2.2"
  104×212 BWRY panel (COG 0x0302), RGB + white LED, NXP NTAG I²C 1k NFC (NT3H1101 or NT3H2111, variant unknown),
  2× CR2450, no button. Simplicity SDK, Gecko Bootloader, Zephyr and other stacks are supported by the MCU family
  but untested on this board.
