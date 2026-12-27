# BWRY 2.2 HA – bezprzewodowe wyświetlacze e-paper dla Home Assistant

Bateryjne wyświetlacze e-paper 2,2″ (212×104, czarny / biały / czerwony / żółty) z NFC i diodą LED,
połączone radiowo z Home Assistant przez sterownik ESP32-C6.

> **Repozytorium w przygotowaniu.** Integracja Home Assistant, gotowy wsad dla ESP32-C6, instrukcja instalacji
> i opis programowania pojawią się tu w pierwszym wydaniu **v1.0.0**. Kliknij **Watch → Custom → Releases**,
> żeby dostać powiadomienie.

## Co potrafi

- dashboardy z Home Assistant na wyświetlaczu (np. pogoda, temperatura, energia), odświeżane automatycznie;
- tekst i grafika ustawiane z HA, 4 kolory;
- NFC: przyłożenie telefonu wyzwala automatyzację w HA;
- dioda LED RGB i biała sterowana z HA;
- praca na baterii, aktualizacje firmware'u przez radio;
- wiele wyświetlaczy na jednym sterowniku.

## Dla zaawansowanych

Wyświetlacz pracuje na mikrokontrolerze **Silicon Labs EFR32FG22** (ARM Cortex-M33, radio 2,4 GHz). Urządzenia
wysyłamy z oprogramowaniem BWRY, ale przez pady **SWD** można wgrać dowolny własny firmware. Opis padów
i procedury pojawi się w wydaniu v1.0.0.

## Kontakt i zakup

**KozdronLAB** – [www.kozdronlab.pl](https://www.kozdronlab.pl) · e-mail: [kozdrond@gmail.com](mailto:kozdrond@gmail.com) · pytania techniczne: zakładka **Issues**.

---

**EN:** Battery-powered 2.2″ 4-colour e-paper displays (EFR32FG22, NFC, LED) for Home Assistant via an ESP32-C6
controller. Integration, controller firmware and docs arrive with release v1.0.0.
