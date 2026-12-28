# Changelog

Format: [Keep a Changelog](https://keepachangelog.com/), wersje [SemVer](https://semver.org/) (`vX.Y.Z`, równa
`version` w `custom_components/bwry22/manifest.json`; zmiana kontraktu mostu `proto` = nowa wersja główna).

## [1.0.0] – nie wydano

Pierwsze publiczne wydanie.

- Integracja Home Assistant „BWRY 2.2 HA” (Marketplace – repozytorium dodawane z linku): koordynator w trybie mostu, wykrywanie i dodawanie wyświetlaczy
  e-paper, treść liczona w HA (tekst, dashboard, grafika), LED, NFC i przyłożenia telefonu, aktualizacja firmware'u
  wyświetlaczy, Repairs, diagnostyka, tłumaczenia PL/EN, migracja z trybu slotów.
- Komponent ESPHome `bwry22` i przykładowy YAML koordynatora w trybie mostu, plik fabryczny koordynatora (Improv / punkt
  dostępowy, przejęcie w ESPHome Device Builder).
- Kontrakt mostu `proto: 1`, firmware wyświetlaczy 0x0008, ESPHome 2026.12.x, Home Assistant ≥ 2026.11.0.
- Nazewnictwo (poprawione wydanie 1.0.0, 27.12.2026): płytka ESP32-C6 to **koordynator** (EN *coordinator*) –
  pliki `controller/esphome/koordynator-bwry22-*.yaml`, urządzenie ESPHome `koordynator-bwry22` („Koordynator BWRY 2.2
  HA”), załączniki `koordynator-bwry22-fabryczny-v1.0.0.factory.bin` / `.ota.bin`.
- Obraz fabryczny wyświetlacza (28.12.2026) nie jest już załącznikiem wydania; powrót do
  BWRY z własnej kopii albo obrazem przywracania wysłanym kupującemu na prośbę (numer seryjny / EUI-64,
  kozdrond@gmail.com) – [docs/sprzet/programowanie.md](docs/sprzet/programowanie.md). Załączniki: pliki koordynatora,
  `node_app_v0008.bwfw`, `SHA256SUMS`.
