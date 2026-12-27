# Migracja z trybu slotów na tryb mostu (integracja HA)

Dotyczy koordynatora z YAML-em trybu slotów (starsza konfiguracja sprzed integracji, stałe urządzenia „BWRY 2.2 HA
1…N” z encjami `bwry_2_2_ha_<n>_*`). Po migracji wyświetlaczami zarządza integracja „BWRY 2.2 HA”
([integracja-ha.md](integracja-ha.md)): urządzenie na wyświetlacz, bez pustych slotów, treść liczona w HA.

**Wyświetlacze nie wymagają ponownego parowania** – koordynator przy pierwszym starcie w trybie mostu importuje
tablicę slotów (EUI i stan firmware'u) i jej nie zmienia, więc powrót do slotów jest możliwy w każdej chwili.

> **Uwaga – nowe `entity_id`.** Integracja tworzy nowe urządzenia i encje (`text.kuchnia_line_1` zamiast
> `text.bwry_2_2_ha_1_line_1`). Automatyzacje, skrypty i karty dashboardu używające starych encji trzeba poprawić –
> mapowanie w [tabeli poniżej](#mapowanie-encji). Zrób listę takich miejsc przed krokiem 3
> (*Ustawienia → Encje*, wyszukaj `bwry_2_2_ha_`, otwórz encję → *Powiązane*).

## Krok 1. Eksport ustawień w YAML-u slotów

W ESPHome Device Builder otwórz YAML koordynatora i w sekcji `bwry22:` dopisz:

```yaml
bwry22:
  # ...dotychczasowe opcje bez zmian...
  slot_export: true
```

**Install → Wirelessly**. Opcja dodaje tylko akcję `bwry22_slot_export` (nazwy, linie tekstu, akcent, interwał,
NFC, przyłożenia, automatyczna aktualizacja, a z potokiem obrazów `content_sources:` także źródło treści, adres obrazu
i okres odświeżania każdego zajętego slotu); działanie koordynatora się nie zmienia. Komponent starszy niż wydanie
1.0.0 nie eksportuje źródła, adresu ani okresu – po migracji ustaw je wtedy ręcznie na urządzeniu wyświetlacza.

W integracji ESPHome (*Ustawienia → Urządzenia i usługi → ESPHome → koordynator → Konfiguruj*) włącz **„Zezwól
urządzeniu na wykonywanie akcji Home Assistant”** – bez tego zdarzenia koordynatora nie docierają do HA.

## Krok 2. Integracja i zapis ustawień slotów

1. Zainstaluj integrację z Marketplace ([integracja-ha.md](integracja-ha.md#instalacja-marketplace); wymagany HA
   2026.11 lub nowszy).
2. *Dodaj integrację → BWRY 2.2 HA* → wybierz urządzenie ESPHome koordynatora.
3. Integracja rozpozna tryb slotów z eksportem i pokaże krok **„Koordynator w trybie slotów – zapis ustawień do
   migracji”** → **Zatwierdź**. Komunikat końcowy podaje liczbę zapisanych slotów.

Powstaje wpis integracji bez wyświetlaczy (koordynator nie ma jeszcze akcji mostu). Jeśli koordynator zostanie w trybie
slotów dłużej niż 10 minut, Repairs przypomni o kroku 3 („Koordynator nie jest w trybie mostu”).

Bez kroku 1 (koordynator bez `slot_export`) flow kończy się komunikatem „nie jest w trybie mostu” – możesz wtedy
przejść od razu do kroku 3; wyświetlacze dostaną ustawienia domyślne i nazwy z EUI („Migracja bez zapisu”).

## Krok 3. YAML trybu mostu

1. Zachowaj kopię obecnego YAML-a (Builder → koordynator → ⋮ → *Download YAML*) – to Twoja droga powrotu.
2. Zamień zawartość na `controller/esphome/koordynator-bwry22-most.yaml` z wydania, **zostawiając te same**
   `esphome: name:` i sekrety (`kzl_api_key`, Wi-Fi, OTA): ta sama nazwa = to samo urządzenie ESPHome w HA, więc wpis
   integracji z kroku 2 go rozpozna. Przenieś też swoją wartość `node_firmware:` i `channel:`/`pan_id:`, jeśli je
   zmieniałeś.
3. **Install → Wirelessly**.

## Krok 4. Przejęcie wyświetlaczy

Gdy koordynator wróci online z akcjami mostu, integracja sama wykonuje synchronizację: każdy wyświetlacz z tablicy
pojawia się jako urządzenie. Wyświetlacz z `origin_slot` (numer dawnego slotu), dla którego w kroku 2 zapisano
ustawienia, dostaje nazwę urządzenia, linie tekstu, kolor akcentu, źródło treści, adres obrazu, okres odświeżania,
interwał, rekord NFC, przyłożenia i automatyczną aktualizację tego slotu; integracja wysyła je do koordynatora i rysuje ekran w HA. Ekran zmieni się przy najbliższym
zgłoszeniu (do ~1 interwału).

Jeśli nic się nie dzieje po kilku minutach: wpis integracji → ⋮ → **Skonfiguruj ponownie** → wybierz ten sam
koordynator (wymusza nową synchronizację), a w Repairs sprawdź „Brak zdarzeń ze koordynatora”.

Sprawdź: liczba w encji **Wyświetlacze** koordynatora = liczba zajętych slotów, każdy wyświetlacz ma **Ostatni kontakt**
z ostatnich minut, a **Ekran aktualny** = włączony po zgłoszeniu.

## Krok 5. Sprzątanie starych encji

Po przejściu na tryb mostu stare urządzenia „BWRY 2.2 HA 1…N” i encje `bwry_2_2_ha_<n>_*` są niedostępne. Jeśli
integracja ESPHome ich sama nie usunęła: *Ustawienia → Encje* → wyszukaj `bwry_2_2_ha_` → zaznacz → **Usuń**;
puste urządzenia slotów usuń w *Urządzenia* (⋮ → Usuń). Popraw automatyzacje i dashboardy według tabeli.

Opcję `slot_export: true` możesz zostawić w zachowanej kopii YAML-a slotów – nie przeszkadza.

## Mapowanie encji

Stare `entity_id` dla slotu 3, nowe dla wyświetlacza o nazwie „Kuchnia” (HA tworzy `entity_id` z nazwy urządzenia).
Pełny opis nowych encji: [integracja-ha.md](integracja-ha.md#encje).

| Encja slotu | Stare `entity_id` | Nowa encja (integracja) | Nowe `entity_id` |
|---|---|---|---|
| Line 1 | `text.bwry_2_2_ha_3_line_1` | Linia 1 | `text.kuchnia_line_1` |
| Line 2 | `text.bwry_2_2_ha_3_line_2` | Linia 2 | `text.kuchnia_line_2` |
| Line 3 | `text.bwry_2_2_ha_3_line_3` | Linia 3 | `text.kuchnia_line_3` |
| Accent colour | `select.bwry_2_2_ha_3_accent_colour` | Kolor akcentu | `select.kuchnia_accent_colour` |
| Refresh display | `button.bwry_2_2_ha_3_refresh_display` | Odśwież teraz | `button.kuchnia_refresh_now` |
| LED RGB | `light.bwry_2_2_ha_3_led_rgb` | LED RGB | `light.kuchnia_rgb_led` |
| LED white | `light.bwry_2_2_ha_3_led_white` | LED biała | `light.kuchnia_white_led` |
| LED duration | `number.bwry_2_2_ha_3_led_duration` | Czas świecenia LED | `number.kuchnia_led_duration` |
| Interval | `number.bwry_2_2_ha_3_interval` | Interwał | `number.kuchnia_check_in_interval` |
| Min refresh interval | `number.bwry_2_2_ha_3_min_refresh_interval` | brak – ramka o tym samym CRC nie jest wysyłana; okresowe odświeżanie: Okres odświeżania | `number.kuchnia_refresh_period` |
| Battery voltage | `sensor.bwry_2_2_ha_3_battery_voltage` | Napięcie baterii | `sensor.kuchnia_battery_voltage` |
| Battery (estimate) | `sensor.bwry_2_2_ha_3_battery_estimate` | Bateria | `sensor.kuchnia_battery` |
| Temperature | `sensor.bwry_2_2_ha_3_temperature` | Temperatura | `sensor.kuchnia_temperature` |
| RSSI | `sensor.bwry_2_2_ha_3_rssi` | Siła sygnału | `sensor.kuchnia_signal_strength` |
| Last seen | `sensor.bwry_2_2_ha_3_last_seen` | Ostatni kontakt | `sensor.kuchnia_last_contact` |
| Check-ins | `sensor.bwry_2_2_ha_3_check_ins` | Check-iny (domyślnie wyłączona) | `sensor.kuchnia_check_ins` |
| Display up to date | `binary_sensor.bwry_2_2_ha_3_display_up_to_date` | Ekran aktualny | `binary_sensor.kuchnia_screen_up_to_date` |
| EUI | `sensor.bwry_2_2_ha_3_eui` | brak encji – EUI to numer seryjny urządzenia (*Informacje o urządzeniu*) | – |
| Identify | `button.bwry_2_2_ha_3_identify` | Identyfikuj | `button.kuchnia_identify` |
| Remove | `button.bwry_2_2_ha_3_remove` | brak encji – urządzenie → ⋮ → **Usuń** | – |
| Firmware | `update.bwry_2_2_ha_3_firmware` | Firmware | `update.kuchnia_firmware` |
| Firmware rollback | `binary_sensor.bwry_2_2_ha_3_firmware_rollback` | brak osobnej encji – po wycofaniu encja Firmware pokazuje starą wersję i znów proponuje nowszą tylko z nowym wydaniem | – |

Encje pakietu treści (`content_sources:`), jeśli były używane: *Content source* → **Źródło treści**
(`select.kuchnia_content_source`), adres dashboardu/grafiki → **Adres obrazu** (`text.kuchnia_picture_url`).

Encje koordynatora:

| Encja slotów | Odpowiednik w integracji |
|---|---|
| Pairing mode (`switch.koordynator_bwry_2_2_ha_pairing_mode`) | **Tryb parowania** urządzenia koordynatora integracji (`switch.koordynator_bwry22_pairing_mode`) |
| Pairing status, Discovered nodes | powiadomienia „Wykryto wyświetlacz e-paper” w *Urządzenia i usługi* |
| Add node EUI | wpis integracji → **Konfiguruj** → EUI |
| Wi-Fi signal, Uptime, Restart | bez zmian – encje urządzenia ESPHome koordynatora |

Nowe w integracji (bez odpowiednika w slotach): Status treści, Podgląd ekranu, Połączenie, Jakość łącza, Firmware
(wersja), Rekord NFC / NFC: własny URL / NFC: status, Zgłaszanie przyłożeń, Przyłożenie NFC.

## Powrót do trybu slotów

1. Builder → wgraj zachowaną kopię YAML-a slotów (**Install → Wirelessly**). Tablica slotów jest nietknięta przez
   import – wyświetlacze wracają do swoich slotów bez parowania.
2. Wpis integracji usuń (*Urządzenia i usługi → BWRY 2.2 HA → ⋮ → Usuń*) albo zostaw wyłączony; usunięcie wpisu nie
   zmienia koordynatora.
3. Stare encje slotów wracają z dotychczasowymi `entity_id`, jeśli nie zostały usunięte w kroku 5; usunięte HA utworzy
   ponownie (sprawdź `entity_id` w automatyzacjach).

Wyświetlacze dodane dopiero w trybie mostu nie są w tablicy slotów – po powrocie sparuj je ponownie (*Pairing mode*).
