# BWRY 2.2 HA – wyświetlacze e-paper do Home Assistant

**Małe, kolorowe ekrany e-paper na baterie, które pokazują to, co chcesz z Home Assistant.** Tekst, mini-dashboard
albo grafika w 4 kolorach (czarny, biały, czerwony, żółty), diody LED do powiadomień i NFC do przyłożenia telefonu.
Zestaw z zaprogramowanym koordynatorem ESP32-C6 działa po dodaniu integracji do HA.

*English version: [English summary](#english-summary).*

<img src="docs/img/zdjecia/bwry22_pogoda_front.jpg" alt="Wyświetlacz BWRY 2.2 HA z dashboardem pogody z Home Assistant" width="800">

*Wyświetlacz e-paper 2,2" z dashboardem pogody liczonym w Home Assistant (zdjęcie prawdziwego urządzenia).*

[![Otwórz repozytorium w Marketplace Twojego Home Assistant](https://my.home-assistant.io/badges/marketplace_repository.svg)](https://my.home-assistant.io/redirect/marketplace_repository/?owner=KozdronLAB&repository=E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22&category=integration)

**Kup:** [www.kozdronlab.pl](https://www.kozdronlab.pl) · **Kontakt:** [kozdrond@gmail.com](mailto:kozdrond@gmail.com) ·
**Pomoc:** [Issues](https://github.com/KozdronLAB/E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22/issues)

## Co dostajesz

| Pakiet | Zawartość | Dla kogo |
|---|---|---|
| **Zestaw startowy** | wyświetlacz(e) e-paper 2,2" z wgranym firmware'em BWRY + **koordynator ESP32-C6 zaprogramowany fabrycznie** | początkujący: zasilasz, łączysz z Wi-Fi, dodajesz w HA |
| **Pojedynczy wyświetlacz** | wyświetlacz e-paper 2,2" z wgranym firmware'em BWRY | masz już koordynator albo budujesz własny z dowolnej płytki ESP32-C6 |

<img src="docs/img/zdjecia/bwry22_zestaw_esp32c6.jpg" alt="Zestaw: wyświetlacz e-paper i koordynator ESP32-C6" width="420">
<img src="docs/img/zdjecia/bwry22_zestaw_seria.jpg" alt="Kilka wyświetlaczy e-paper i jeden koordynator ESP32-C6" width="420">

*Zestaw: wyświetlacz + zaprogramowany koordynator ESP32-C6 (z lewej); jeden koordynator obsługuje wiele wyświetlaczy (z
prawej).*

Wyświetlacz e-paper: ekran 2,2" 212 × 104 px w 4 kolorach, zasilanie 2× CR2450, dioda RGB i biała, tag NFC, radio
IEEE 802.15.4 (2,4 GHz) do koordynatora. Ekran trzyma obraz bez prądu; wyświetlacz zgłasza się co 60 s (ustawialne
5–3600 s) i rysuje nowy obraz w ok. 20 s.

## Jak to działa

```text
Home Assistant ── integracja „BWRY 2.2 HA” ── Wi-Fi ── koordynator ESP32-C6 ── radio 802.15.4 ── wyświetlacze e-paper
 (treść liczy HA: tekst, dashboard, grafika)            (tylko przekazuje)                     (do 128 na koordynator)
```

## Szybki start w 5 krokach (zestaw z zaprogramowanym koordynatorem)

Potrzebujesz: Home Assistant **2026.11 lub nowszy** (z wbudowanym Marketplace), Wi-Fi 2,4 GHz, ładowarkę USB 5 V.

1. **Zasil koordynator** kablem USB. Postaw go w miarę centralnie, ok. 1 m od routera.
2. **Wi-Fi:** telefonem połącz się z siecią **„BWRY22 Setup”** – otworzy się strona, na której wybierasz swoją sieć i
   wpisujesz hasło. (Albo przez USB: w Chrome/Edge otwórz [ESPHome Web](https://web.esphome.io/) → *Connect* →
   ustawienie Wi-Fi.)
3. **ESPHome w HA:** *Ustawienia → Urządzenia oraz usługi* pokaże wykryte urządzenie ESPHome **„Koordynator BWRY 2.2 HA”** →
   *Skonfiguruj* → *Zatwierdź*. Potem w tym wpisie ESPHome → *Konfiguruj* → zaznacz **„Zezwól urządzeniu na
   wykonywanie akcji Home Assistant”** (bez tego koordynator nie przekaże zdarzeń).
4. **Integracja z Marketplace:** przycisk *Open in Home Assistant* powyżej albo *Ustawienia → Marketplace →*
   **Dodaj z linku** → wklej `https://github.com/KozdronLAB/E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22` → *Dodaj* →
   **BWRY 2.2 HA** → *Zainstaluj*. Przy pierwszym dodaniu z linku Marketplace poprosi o połączenie z kontem GitHub
   (jednorazowy kod). Potem *Dodaj integrację* → **BWRY 2.2 HA** → wybierz koordynator.
   HA starszy niż 2026.11 (z HACS): najpierw zaktualizuj HA – ten sam adres da się dodać w HACS → *Niestandardowe
   repozytoria* (kategoria *Integracja*), ale v1.0 wymaga HA 2026.11.
5. **Wyświetlacz:** na urządzeniu ESPHome koordynatora włącz **Pairing mode**, włóż baterie do wyświetlacza → pojawi się
   powiadomienie **„Wykryto wyświetlacz e-paper”** → **Dodaj** → nadaj nazwę. Po chwili ekran pokaże tę nazwę.
   (Encje urządzenia ESPHome koordynatora mają w v1.0 nazwy angielskie – *Pairing mode*, *Nodes* … – encje integracji
   i wyświetlaczy są po polsku.)

Gotowe. Treść ustawiasz na stronie urządzenia wyświetlacza w sekcji *Sterowanie*: **Źródło treści** (Tekst /
Dashboard / Grafika), linie tekstu albo **Adres obrazu**, **Okres odświeżania** i **Odśwież teraz**.

<img src="docs/img/ha_urzadzenie_wyswietlacza.png" alt="Strona wyświetlacza e-paper w Home Assistant" width="760">

*Wyświetlacz w Home Assistant (zrzut z wersji przedpremierowej; w 1.0 w „Sterowanie” są też Źródło treści, Adres
obrazu i Okres odświeżania).*

**Własny koordynator** zamiast zestawu (dowolna płytka ESP32-C6): wgraj plik `koordynator-bwry22-fabryczny-*.factory.bin`
z [wydań](https://github.com/KozdronLAB/E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22/releases) przez
[ESPHome Web](https://web.esphome.io/) albo zbuduj
[`controller/esphome/koordynator-bwry22-fabryczny.yaml`](controller/esphome/koordynator-bwry22-fabryczny.yaml) w ESPHome
Device Builder (ESPHome 2026.12.x); dalej kroki 2–5.

## Co pokazać na ekranie

<img src="docs/img/zdjecia/bwry22_dom.jpg" alt="Dashboard: temperatury w domu" width="270">
<img src="docs/img/zdjecia/bwry22_energia.jpg" alt="Dashboard: energia i bateria domowa" width="270">
<img src="docs/img/zdjecia/bwry22_pogoda_front.jpg" alt="Dashboard: pogoda" width="270">

*Przykładowe dashboardy z Home Assistant na wyświetlaczu: temperatury w domu, energia, pogoda.*

- **Tekst:** 3 linie + kolor akcentu; zmiana tekstu = nowy obraz (np. z automatyzacji).
- **Dashboard:** zrzut widoku HA 212 × 104 px w 4 kolorach (np. dodatkiem Puppet:
  `http://<host>:10000/<widok>?viewport=212x104&format=png`), odświeżany co N minut. Projektuj w 4 kolorach panelu,
  bez szarości i cieni.
- **Grafika:** dowolny PNG/JPEG z adresu (tabliczka na drzwi, etykieta pudełka, obrazek) – HA dopasuje go i zamieni
  na 4 kolory.
- **LED** RGB i biała do powiadomień, **NFC**: tag HA albo własny adres, **przyłożenie telefonu** jako wyzwalacz
  automatyzacji, **aktualizacje firmware'u** wyświetlaczy z HA (przez radio).

Instrukcja integracji z pełną listą encji: [docs/uzytkownik/integracja-ha.md](docs/uzytkownik/integracja-ha.md) ·
przejście ze starego trybu slotów: [docs/uzytkownik/migracja-most.md](docs/uzytkownik/migracja-most.md).

## FAQ

**Jak długo działają baterie?** Szacunek z obliczeń przy zgłoszeniu co 60 s i do ok. 10 odświeżeń ekranu dziennie:
kilka lat na 2× CR2450. Dokładnego pomiaru prądu snu jeszcze nie zrobiliśmy – podamy wynik, gdy będzie. Najwięcej
energii zużywa odświeżanie ekranu i krótki interwał zgłoszeń.

**Jaki jest zasięg?** W mieszkaniu w testach wystarczał jeden koordynator; pomiarów w metrach jeszcze nie mamy. Radio
pracuje na kanale 802.15.4 nr 25 (poza kanałami Wi-Fi 1–11). HA pokazuje siłę sygnału każdego wyświetlacza.

**Ile wyświetlaczy na jeden koordynator?** Domyślnie do 128 (ustawienie `max_nodes`, maksymalnie 256). Kilka koordynatorów
= kilka wpisów integracji.

**Czy działa bez Home Assistant?** Nie – treść liczy Home Assistant, a koordynator tylko ją przekazuje. Potrzebny jest
HA z integracją ESPHome (wbudowaną) i tą integracją.

**Jak szybko zmienia się obraz?** Przy najbliższym zgłoszeniu wyświetlacza (domyślnie do 60 s) + ok. 20 s rysowania.
E-paper nie nadaje się do zegara z sekundami.

**Dlaczego nie znajduję integracji w wyszukiwarce Marketplace?** W v1.0 integracja nie jest w katalogu Marketplace –
dodajesz ją z linku (przycisk *Open in Home Assistant* albo *Dodaj z linku*, krok 4). Tak dodane repozytorium działa
jak każde inne, także przy aktualizacjach.

**Czy wyświetlacz ma przycisk?** Nie. Do interakcji służy NFC: przyłożenie telefonu wyzwala automatyzację.

## Dla zaawansowanych

- Wyświetlacz to układ **Silicon Labs EFR32FG22** z **odblokowanym debugiem SWD** – możesz zrobić kopię, wgrać
  własny firmware (Simplicity SDK albo inne narzędzia SWD) i wrócić do firmware'u BWRY z własnej kopii. Obraz
  fabryczny wyświetlacza nie jest publikowany – bez kopii kupujący dostaje obraz przywracania na prośbę (numer seryjny
  albo EUI-64 na [kozdrond@gmail.com](mailto:kozdrond@gmail.com)). Pady, sondy, kopia, przywrócenie i zasoby sprzętowe: **[docs/sprzet/programowanie.md](docs/sprzet/programowanie.md)**.
- Aktualizacje radiowe przyjmują tylko obrazy podpisane kluczem BWRY; własny firmware wgrywasz przez SWD.
- Komponent ESPHome koordynatora: [`components/bwry22/`](components/bwry22/) (`external_components` z tagu wydania),
  YAML trybu mostu: [`controller/esphome/koordynator-bwry22-most.yaml`](controller/esphome/koordynator-bwry22-most.yaml).
  Kontrakt mostu `proto: 1`, firmware wyświetlaczy 0x0008.

[<img src="docs/img/plytka_dol_pady_swd.jpg" alt="Pady SWD na spodzie płytki: A2 SWDIO, A3 SWCLK, B8 RESETn" width="420">](docs/sprzet/programowanie.md)

*Pady SWD na spodzie płytki (A2 SWDIO, A3 SWCLK, B8 RESETn) – kliknij, aby przejść do instrukcji programowania.*

## Wsparcie

Problem albo pytanie: [zgłoś Issue](https://github.com/KozdronLAB/E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22/issues).
Dołącz wersję HA, wersję integracji i plik diagnostyki (*urządzenie → ⋮ → Pobierz diagnostykę* – hasła i tokeny są w
nim ukryte). Sprawy zakupu i reklamacji: [kozdrond@gmail.com](mailto:kozdrond@gmail.com) ·
[www.kozdronlab.pl](https://www.kozdronlab.pl).

## Licencje – po ludzku

| Część | Licencja | Co możesz |
|---|---|---|
| Integracja HA, komponent ESPHome, YAML koordynatora, testy | GPL-3.0-or-later | używać, zmieniać, udostępniać; zmienione wersje udostępniasz na tej samej licencji z kodem źródłowym |
| Dokumentacja i zdjęcia | CC BY-NC-SA 4.0 | kopiować i przerabiać niekomercyjnie, z podaniem autora |
| Firmware wyświetlacza na urządzeniu kupionym od KozdronLAB | PolyForm Noncommercial 1.0.0 **+ wyjątek dla kupujących** | używać do **dowolnego celu, także w firmie**, z aktualizacjami od KozdronLAB; **sprzedać** lub oddać urządzenie razem z firmware'em |
| Same pliki firmware'u wyświetlacza (`.bwfw` z wydań, obrazy przywracania) osobno | PolyForm Noncommercial 1.0.0 | używać i dzielić się niekomercyjnie; kopiowanie, rozpowszechnianie lub sprzedaż samego firmware'u albo użycie na innym sprzęcie w celach komercyjnych – tylko za zgodą KozdronLAB |

Po ludzku: **kupiłeś wyświetlacz – używasz go, jak chcesz** (w domu, w biurze, w firmie) i możesz go
odsprzedać z firmware'em. Ograniczenie dotyczy tylko samego firmware'u: nie wolno go kopiować, rozpowszechniać ani
sprzedawać osobno albo wgrywać komercyjnie na inny sprzęt. Kupione urządzenie jest Twoje: możesz też wgrać na nie
swój firmware ([programowanie.md](docs/sprzet/programowanie.md)). Szczegóły: [LICENSE](LICENSE), [NOTICE.md](NOTICE.md). Nazwy
„BWRY 2.2 HA” i „KozdronLAB” nie są licencjonowane do użycia na innych produktach.

## English summary

**BWRY 2.2 HA** brings small battery-powered 2.2" e-paper displays (212×104, black/white/red/yellow) into Home
Assistant: text, a mini dashboard or a picture, RGB + white LED, NFC tag with a phone-tap trigger, over-the-air
display firmware updates.

- **Packages:** starter kit (display(s) with BWRY firmware + **pre-flashed ESP32-C6 coordinator**) or single displays.
  Buy: [www.kozdronlab.pl](https://www.kozdronlab.pl) · contact: [kozdrond@gmail.com](mailto:kozdrond@gmail.com).
- **Quick start (kit):** power the coordinator over USB → join Wi-Fi via the **"BWRY22 Setup"** access point (or USB
  Improv on web.esphome.io) → HA discovers the ESPHome device; add it and enable *"Allow the device to perform Home
  Assistant actions"* → install **BWRY 2.2 HA** from the **Marketplace** (*Settings → Marketplace → Add from link*,
  this repository URL – a custom repository, not listed in the catalog yet) and add the integration → turn on the coordinator's
  **Pairing mode**, insert the display batteries → *"E-paper display discovered"* → **Add**.
- **Requirements:** Home Assistant 2026.11+ (built-in Marketplace; older HA with HACS: update HA first), ESPHome
  integration, 2.4 GHz Wi-Fi; own coordinator builds: ESPHome 2026.12.x. The coordinator's ESPHome entities keep
  English names in v1.0 (Pairing mode, Nodes, …); integration entities are Polish/English by HA language.
- **Advanced:** the display is a Silicon Labs EFR32FG22 with **SWD debug unlocked** – back up, flash your own
  firmware, restore BWRY from your backup (the display factory image is not published; buyers get a restore image for
  their unit on request via e-mail): [docs/sprzet/programowanie.md](docs/sprzet/programowanie.md) (English
  summary at its end). OTA accepts only BWRY-signed images.
- **Support:** GitHub Issues. **Licences:** integration/component GPL-3.0-or-later; docs CC BY-NC-SA 4.0; display
  firmware binaries PolyForm Noncommercial 1.0.0 **with a purchaser exception**: a device bought from KozdronLAB may
  be used with its BWRY firmware for any purpose, including business use, and resold with it; only copying,
  distributing or selling the firmware itself separately or on other hardware is restricted (see [LICENSE](LICENSE)).
  Documentation is in Polish.
