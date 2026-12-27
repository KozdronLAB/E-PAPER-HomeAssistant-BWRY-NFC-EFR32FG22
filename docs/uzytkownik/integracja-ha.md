# Integracja Home Assistant „BWRY 2.2 HA”

Integracja `bwry22` obsługuje koordynator w **trybie mostu** (`mode: bridge`): wyświetlacze e-paper pojawiają się w HA
dopiero po dodaniu (bez stałych, pustych slotów), każdy jako osobne urządzenie z własnymi encjami, a treść (tekst,
dashboard, grafika) liczy Home Assistant. Koordynator tylko przekazuje ramki i polecenia przez radio.

Wymagania: Home Assistant **2026.11** lub nowszy, integracja ESPHome ze skonfigurowanym koordynatorem, YAML koordynatora
w trybie mostu (`controller/esphome/koordynator-bwry22-most.yaml`). Koordynator ze starszym YAML-em
trybu slotów najpierw migrujesz – opis w sekcji [Koordynator w trybie slotów](#koordynator-w-trybie-slotów).

## Instalacja (Marketplace)

Od Home Assistant **2026.11** sklep z dodatkami społeczności jest wbudowany w HA jako **Marketplace** (zastąpił HACS).

[![Otwórz repozytorium w Marketplace Twojego Home Assistant](https://my.home-assistant.io/badges/marketplace_repository.svg)](https://my.home-assistant.io/redirect/marketplace_repository/?owner=KozdronLAB&repository=E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22&category=integration)

Ręcznie:

1. *Ustawienia → Marketplace* → w prawym górnym rogu **Dodaj z linku** → w polu *GitHub link* wpisz
   `https://github.com/KozdronLAB/E-PAPER-HomeAssistant-BWRY-NFC-EFR32FG22` → **Dodaj**. Przy pierwszym dodaniu Marketplace poprosi o połączenie z kontem GitHub (kod
   jednorazowy na github.com) – to wymóg Marketplace dla każdego repozytorium dodawanego z linku.
2. Otwórz **BWRY 2.2 HA** na liście → **Zainstaluj** → potwierdź wersję.
3. Po instalacji HA od razu otwiera dodawanie integracji (albo dodaj ją później – sekcja niżej). Restart jest
   potrzebny tylko przy aktualizacji (Marketplace zgłasza to w *Naprawach* z przyciskiem restartu).

**Home Assistant starszy niż 2026.11** (przed Marketplace, z HACS): v1.0 wymaga HA **2026.11** (`hacs.json`) –
najpierw zaktualizuj HA. Repozytorium ma te same pliki dla HACS (*HACS → menu ⋮ → Niestandardowe repozytoria* → ten
sam adres, kategoria **Integracja**), ale HACS odmówi instalacji na HA starszym niż 2026.11.

Bez Marketplace/HACS: skopiuj katalog `custom_components/bwry22/` z wydania do `config/custom_components/` i uruchom
HA ponownie (aktualizacje wtedy ręcznie).

## Dodanie koordynatora

1. Koordynator musi być dodany w integracji **ESPHome** (*Ustawienia → Urządzenia i usługi → ESPHome*). W opcjach
   urządzenia ESPHome (*Konfiguruj*) włącz **„Zezwól urządzeniu na wykonywanie akcji Home Assistant”** – bez tego
   zdarzenia koordynatora nie docierają do HA (Repairs zgłosi „Brak zdarzeń ze koordynatora”).
2. *Ustawienia → Urządzenia i usługi → Dodaj integrację → BWRY 2.2 HA*.
3. Wybierz urządzenie ESPHome koordynatora → Zatwierdź. Powstaje urządzenie **koordynatora** (pod urządzeniem ESPHome) i od
   razu pierwsza synchronizacja: wyświetlacze, które koordynator ma już w tablicy, pojawiają się jako urządzenia.

Komunikaty flow:

| Komunikat | Co zrobić |
|---|---|
| „Koordynator nie jest połączony” | koordynator offline albo bez akcji `bwry22_*` – sprawdź urządzenie ESPHome |
| „Koordynator nie jest w trybie mostu” | YAML w trybie slotów – patrz [migracja](#koordynator-w-trybie-slotów) |
| „Ten koordynator jest już skonfigurowany” | jeden wpis na koordynator; dwa koordynatory = dwa wpisy, każdy ze swoimi wyświetlaczami |

Zmiana urządzenia ESPHome tego samego koordynatora (np. po ponownym dodaniu w ESPHome): wpis integracji → ⋮ →
**Skonfiguruj ponownie**.

## Dodanie wyświetlacza

**Parowanie** (zalecane): na urządzeniu **ESPHome** koordynatora (np. „koordynator-bwry22”, sekcja *Sterowanie*) włącz
**Pairing mode** (tryb parowania, sam wyłącza się po 5 min; encje urządzenia ESPHome koordynatora mają w v1.0 nazwy
angielskie – Pairing mode, Nodes, Discovered nodes itd. – a encje integracji polskie) i włóż baterie do wyświetlacza (albo
poczekaj na jego zgłoszenie). W *Ustawienia → Urządzenia i usługi* pojawi się powiadomienie **„Wykryto wyświetlacz
e-paper <EUI>”** z sygnałem i wersją firmware'u → **Dodaj** → nadaj nazwę. Urządzenie i encje powstają dopiero po
potwierdzeniu. **Ignoruj** ukrywa ten EUI w kolejnych wykryciach (cofnięcie: strona integracji → zignorowane → „Przestań ignorować”).

**Po EUI**: wpis integracji → **Konfiguruj** → wpisz EUI z naklejki (16 cyfr szesnastkowych, `:` i `-` dozwolone) i
opcjonalnie nazwę.

Po dodaniu integracja włącza obrazy, ustawia zapisany interwał i wysyła pierwszą treść (tekst z nazwą). Wyświetlacz
pokazuje ją po najbliższym zgłoszeniu (domyślnie co 60 s, odświeżenie ekranu ok. 20 s).

**Usunięcie**: urządzenie wyświetlacza → ⋮ → **Usuń**. Integracja najpierw usuwa EUI z tablicy koordynatora (koordynator
musi być połączony), potem urządzenie z HA. Wyświetlacz można później sparować ponownie.

## Treść ekranu

Encja **Źródło treści** wybiera, co rysuje HA:

| Źródło | Ustawienia | Uwagi |
|---|---|---|
| Tekst | Linia 1–3, Kolor akcentu, nazwa urządzenia w nagłówku | układ jak w trybie slotów; zmiana tekstu = nowa ramka |
| Dashboard | **Adres obrazu**: pełny adres zrzutu 212×104 (np. Puppet `http://<host>:10000/<widok>?viewport=212x104&format=png`) | bez ditheringu – projektuj widok 212×104 w 4 kolorach panelu (czarny, biały, czerwony, żółty) |
| Grafika | **Adres obrazu**: dowolny PNG/JPEG z sieci lub HA | skalowanie i dithering Floyd–Steinberg do 4 kolorów |

- **Okres odświeżania** (min): 0 = tylko na żądanie (zmiana ustawień, przycisk **Odśwież teraz**), inaczej co N minut.
- Ramka z takim samym CRC jak na ekranie nie jest wysyłana (oszczędza baterię).
- Źródło treści, linie, adres obrazu, okres i **Odśwież teraz** są w sekcji *Sterowanie* strony urządzenia (bez
  przewijania do *Konfiguracji*). Pole tekstowe zapisuje wartość po Enter albo po kliknięciu poza polem.
- **Podgląd ekranu** (encja obrazu) pokazuje ostatnią wysłaną ramkę; **Status treści** – co się dzieje (renderowanie,
  w kolejce, wysłano, bez zmian, czeka na bufor, **Brak adresu obrazu** – źródło Dashboard/Grafika bez adresu, **Zły
  adres** – adres nie zaczyna się od `http://`/`https://`, błąd pobierania itd.).
- **Ekran aktualny** = wyświetlacz zgłosił CRC ostatniej ramki.

## LED, identyfikacja

- **LED RGB** i **LED biała** (światła): włączenie = impuls przy najbliższym zgłoszeniu (kolor RGB: zapalają się kanały >= połowy
  najsilniejszego), czas z **Czas świecenia LED** (100–10 000 ms). Encja wraca na wyłączoną po wysłaniu.
- **Identyfikuj** – mignięcie białą diodą (znalezienie egzemplarza).

## NFC i przyłożenie telefonu

Encje NFC są tylko dla wyświetlaczy z anteną NFC (zgłaszają `nfc_caps`).

| Rekord NFC | Zapisuje |
|---|---|
| Bez zmian | nic (stan fabryczny tagu) |
| Tag HA | tag Home Assistant (`https://www.home-assistant.io/tag/...`) – przyłożenie telefonu z aplikacją HA = zdarzenie tagu |
| Tag HA + stan | jak wyżej, z krótkim stanem |
| Własny URL | adres z encji **NFC: własny URL** (`http://`/`https://`, limit rozmiaru – za długi = status „Rekord za duży”) |

**NFC: status** pokazuje wynik zapisu (zapisano, bez zmian, brak tagu, za niska bateria…). Zapis odbywa się przy
najbliższym zgłoszeniu.

**Przyłożenia** (firmware 0x0008+): przełącznik **Zgłaszanie przyłożeń** (domyślnie włączony), encja zdarzenia
**Przyłożenie NFC** (`tap`, `tap_late` = zgłoszone z opóźnieniem) i wyzwalacz urządzenia **„Przyłożono telefon”** w
edytorze automatyzacji. Zdarzenie szyny `bwry22_event` (`type: nfc_tapped`, `device_id`, `eui`) do automatyzacji YAML.

## Firmware wyświetlaczy

Encja **Firmware** (aktualizacja) porównuje wersję wyświetlacza z wydaniem wbudowanym w koordynator (`node_firmware:` w
YAML). **Zainstaluj** kolejkuje aktualizację; postęp widać w encji, wyświetlacz pobiera obraz przy kolejnych
zgłoszeniach i potwierdza go po restarcie; nowy firmware, który się nie potwierdzi, wyświetlacz sam wycofuje (wraca do poprzedniej wersji). Błędy koordynatora
(`fw_busy`, `fw_blocked`, `fw_current`…) widać w komunikacie akcji.

## Encje

Nazwy `entity_id` poniżej dla koordynatora „koordynator-bwry22” i wyświetlacza o domyślnej nazwie „E-paper FC9366” (po
zmianie nazwy urządzenia HA proponuje nowe `entity_id`). Kategoria: K = konfiguracja, D = diagnostyka; „wył.” =
domyślnie wyłączona (włączasz w ustawieniach encji).

### Koordynator

Koordynator ma dwa urządzenia: **urządzenie ESPHome** (encje wbudowane w firmware koordynatora – działają także bez
integracji) i pod nim **urządzenie integracji** (tylko to, czego ESPHome nie pokazuje). Integracja nie dubluje encji
ESPHome; wersja 0.1.0 miała własne kopie (tryb parowania, wyświetlacze, tablica pełna, bufory zajęte, utracone
zdarzenia, wydanie firmware'u) – 1.0.0 usuwa je z rejestru przy starcie, automatyzacje przepnij na encje ESPHome.

Encje ESPHome (nazwy z YAML, `<koordynator>` = nazwa urządzenia ESPHome, np. `koordynator_bwry22`):

| Encja | entity_id | Kat. | Opis |
|---|---|---|---|
| Pairing mode | `switch.<koordynator>_pairing_mode` | – | nowe wyświetlacze w zasięgu → powiadomienia „Wykryto” (wyłącza się po `pairing_timeout`) |
| Nodes | `sensor.<koordynator>_nodes` | D | liczba wyświetlaczy w tablicy |
| Discovered nodes | `sensor.<koordynator>_discovered_nodes` | D | wykryte, jeszcze niedodane |
| Table full | `binary_sensor.<koordynator>_table_full` | D | problem: brak miejsca na kolejny wyświetlacz (też Repairs) |
| Frame buffers used | `sensor.<koordynator>_frame_buffers_used` | D | zajęte bufory ramek |
| Events dropped | `sensor.<koordynator>_events_dropped` | D | zdarzenia utracone od startu koordynatora |
| Node firmware release | `sensor.<koordynator>_node_firmware_release` | D | wersja wbudowanego `.bwfw` |
| Heap free, Heap largest block, Table generation | `sensor.<koordynator>_heap_free` … | D | diagnostyka pamięci i tablicy |

Encje integracji (urządzenie „koordynator-bwry22” pod urządzeniem ESPHome):

| Encja | entity_id | Kat. | Opis |
|---|---|---|---|
| Limit wyświetlaczy | `sensor.koordynator_bwry22_display_limit` | D | `max_nodes` z YAML |
| Bufory ramek | `sensor.koordynator_bwry22_frame_buffers` | D | liczba buforów ramek w koordynatorze |
| Połączenie z mostem | `binary_sensor.koordynator_bwry22_bridge_connection` | D | koordynator połączony i zsynchronizowany |

### Wyświetlacz

| Encja | entity_id | Kat. | Opis |
|---|---|---|---|
| Źródło treści | `select.e_paper_fc9366_content_source` | – | Tekst / Dashboard / Grafika |
| Linia 1, 2, 3 | `text.e_paper_fc9366_line_1` … `_line_3` | – | tekst (źródło Tekst) |
| Kolor akcentu | `select.e_paper_fc9366_accent_colour` | K | czerwony / żółty / czarny |
| Adres obrazu | `text.e_paper_fc9366_picture_url` | – | adres dashboardu lub grafiki |
| Okres odświeżania | `number.e_paper_fc9366_refresh_period` | – | 0–1440 min, 0 = na żądanie |
| Odśwież teraz | `button.e_paper_fc9366_refresh_now` | – | renderuje i wysyła od razu |
| Podgląd ekranu | `image.e_paper_fc9366_screen_preview` | – | ostatnia wysłana ramka |
| Status treści | `sensor.e_paper_fc9366_content_status` | – | etap/wynik renderowania i wysyłki |
| Ekran aktualny | `binary_sensor.e_paper_fc9366_screen_up_to_date` | – | ekran pokazuje ostatnią ramkę |
| Interwał | `number.e_paper_fc9366_check_in_interval` | K | 5–3600 s; krócej = szybsza reakcja, krótsza bateria |
| LED RGB, LED biała | `light.e_paper_fc9366_rgb_led`, `light.e_paper_fc9366_white_led` | – | impuls LED |
| Czas świecenia LED | `number.e_paper_fc9366_led_duration` | K | 100–10 000 ms |
| Identyfikuj | `button.e_paper_fc9366_identify` | K | mignięcie białą diodą |
| Bateria | `sensor.e_paper_fc9366_battery` | – | % (3,0 V = 100 %, 2,4 V = 0 %) |
| Temperatura | `sensor.e_paper_fc9366_temperature` | – | czujnik w MCU (orientacyjny) |
| Napięcie baterii | `sensor.e_paper_fc9366_battery_voltage` | D | V |
| Siła sygnału | `sensor.e_paper_fc9366_signal_strength` | D | dBm u koordynatora |
| Ostatni kontakt | `sensor.e_paper_fc9366_last_contact` | D | znacznik czasu ostatniego zgłoszenia |
| Połączenie | `binary_sensor.e_paper_fc9366_connection` | D | rozłączony po 2,5 interwału (min. 3 min) bez zgłoszenia |
| Check-iny | `sensor.e_paper_fc9366_check_ins` | D, wył. | licznik od startu HA |
| Firmware (wersja) | `sensor.e_paper_fc9366_firmware` | D, wył. | np. `0x0008` |
| Jakość łącza | `sensor.e_paper_fc9366_link_quality` | D, wył. | LQI |
| Firmware | `update.e_paper_fc9366_firmware` | K | aktualizacja przez radio |
| Rekord NFC | `select.e_paper_fc9366_nfc_record` | K | tylko z NFC |
| NFC: własny URL | `text.e_paper_fc9366_nfc_custom_url` | K | tylko z NFC |
| NFC: status | `sensor.e_paper_fc9366_nfc_status` | D | tylko z NFC |
| Zgłaszanie przyłożeń | `switch.e_paper_fc9366_tap_reporting` | – | tylko firmware z przyłożeniami |
| Przyłożenie NFC | `event.e_paper_fc9366_nfc_tap` | – | tylko firmware z przyłożeniami |

## Problemy (Repairs)

Integracja zgłasza w *Ustawienia → Naprawy*; każdy problem znika sam po ustaniu przyczyny.

| Problem | Przyczyna | Co zrobić |
|---|---|---|
| Brak zdarzeń ze koordynatora | koordynator połączony, ale nie odpowiada na synchronizację w 30 s | włącz w ESPHome „Zezwól urządzeniu na wykonywanie akcji Home Assistant”, sprawdź `mode: bridge`, logi ESPHome |
| Koordynator niedostępny | brak połączenia > 10 min | zasilanie, Wi-Fi; wyświetlacze trzymają ostatni obraz |
| Tablica koordynatora pełna | `max_nodes` wyświetlaczy w tablicy | usuń nieużywany wyświetlacz albo zwiększ `max_nodes` w YAML |
| Niezgodna wersja koordynatora | inny kontrakt mostu (`proto`) niż integracja | zaktualizuj integrację albo YAML koordynatora do tego samego wydania; do tego czasu polecenia są wstrzymane |
| Wyświetlacza nie ma w koordynatorze | urządzenie w HA, a EUI nie ma w tablicy (np. wyczyszczona pamięć koordynatora) | **Napraw** → *Dodaj ponownie do koordynatora* albo *Usuń urządzenie* |

**Diagnostyka**: wpis integracji lub urządzenie → ⋮ → **Pobierz diagnostykę**. Plik zawiera stan synchronizacji,
tablicę, ustawienia, liczniki i ostatnie zdarzenia; hasła, klucze, dane logowania i tokeny w URL, własny URL NFC i
stan NFC są zastąpione `**REDACTED**`. Dołącz go do zgłoszenia problemu.

Brak zgłoszeń wyświetlacza: sprawdź baterie (Napięcie baterii > 2,4 V) i odległość od koordynatora (Siła sygnału lepsza niż ok. −85 dBm); po restarcie koordynatora wyświetlacz bywa słyszany ponownie dopiero po kilku minutach.

## Koordynator w trybie slotów

Integracja nie obsługuje trybu slotów (stałe encje `bwry_2_2_ha_<n>_*` z YAML). Koordynator w trybie slotów z opcją
`slot_export: true` flow rozpoznaje i proponuje zapis ustawień slotów do migracji; bez tej opcji kończy się
komunikatem z adresem instrukcji. Przejście na tryb mostu zachowuje parowanie wyświetlaczy (koordynator importuje
tablicę slotów) – kroki, mapowanie encji i powrót: [migracja-most.md](migracja-most.md).
