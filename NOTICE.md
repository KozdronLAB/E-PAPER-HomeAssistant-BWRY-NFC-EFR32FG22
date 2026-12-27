# Pochodzenie kodu i informacji (NOTICE)

Kod w `firmware/` i `tools/` napisano od nowa (KozdronLAB, 2026). Nie zawiera skopiowanych plików ani fragmentów z
OpenEPaperLink (CC BY-NC-SA 4.0), repozytorium dokumentacji georgestephanis (GitHub, GPL-2.0) ani bibliotek Pervasive Displays.
Z dokumentacji georgestephanis wzięto wyłącznie fakt sprzętowy (hipotezę przypisania pinów panelu dla płytki ContRD010A,
preset `contrd010a` w `tools/epdtool.py`), bez kodu.

## Firmware wyświetlacza na kupionych urządzeniach (wyjątek dla kupujących)

Pliki firmware'u wyświetlacza BWRY (`*.bwfw`, obrazy fabryczne) są na licencji PolyForm Noncommercial 1.0.0 z
wyjątkiem dla kupujących (pełny tekst w [LICENSE](LICENSE)): kto ma urządzenie sprzedane przez KozdronLAB z
wgranym firmware'em BWRY (pierwszy kupujący i każdy kolejny właściciel), może używać go z tym firmware'em i z
aktualizacjami wydanymi przez KozdronLAB do dowolnego celu, także w firmie, oraz sprzedać, pożyczyć lub oddać
urządzenie razem z firmware'em. Ograniczenie dotyczy tylko kopiowania, rozpowszechniania lub sprzedawania samego
firmware'u osobno albo na innym sprzęcie w celach komercyjnych.

*Purchaser exception: devices sold by KozdronLAB with BWRY firmware preinstalled may be used with that firmware (and
KozdronLAB updates) for any purpose, including business use, and resold with it; the firmware itself may not be
copied, distributed or sold separately or on other hardware for commercial purposes. Full text: [LICENSE](LICENSE).*

## Sekwencja sterowania panelem (COG 0x0302, QS_0F)
Kolejność rejestrów inicjalizacji (0x01, 0x00, 0x03, 0x06, 0x50, 0x60, 0x61, 0xE7, 0xE3, 0x4D, 0xB4, 0xB5, 0xE9, 0x30)
oraz procedura odczytu OTP (0xA4 15 00 01, 0xA1) to interfejs sprzętowy kontrolera wyświetlacza. Ta sama sekwencja jest
opublikowana przez Pervasive Displays na licencji BSD-2-Clause:

> EPD_Driver_BWRY — Copyright (c) 2012-2023 Pervasive Displays Inc. All rights reserved.
> Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
> following conditions are met: 1. Redistributions of source code must retain the above copyright notice, this list of
> conditions and the following disclaimer. 2. Redistributions in binary form must reproduce the above copyright notice,
> this list of conditions and the following disclaimer in the documentation and/or other materials provided with the
> distribution.
> THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
> INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
> DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
> SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
> SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
> WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
> OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Źródło: https://github.com/PervasiveDisplays/EPD_Driver_BWRY (src/EPD_Driver.cpp). Ta nota musi trafić do dokumentacji
dołączanej do sprzedawanego urządzenia.

Uwaga: do weryfikacji sekwencji czytano też `Pervasive_BWRY_Small` (nagłówek „All rights reserved, for exclusive use with
Pervasive Displays screens”) – z niego nic nie kopiować; panel w wyświetlaczu e-paper BWRY 2.2 HA jest ekranem Pervasive Displays.

## Nagłówki rejestrów MCU
`em_device.h` i pliki EFR32FG22 – Silicon Labs, licencja Zlib; CMSIS – Arm, Apache-2.0. Obie pozwalają na sprzedaż.

## Radio: Silicon Labs RAIL + emlib (`firmware/radio_hello`, `firmware/node_checkin`, `firmware/node_image`)
Źródło wszystkich plików: Simplicity SDK v2025.6.3 (Silicon Labs). Pliki SDK są linkowane/kompilowane bez zmian;
nic z nich nie skopiowano do repo. Sprawdzono nagłówek SPDX każdego użytego pliku (98 nagłówków + 11 źródeł):
tylko Zlib i Apache-2.0 (CMSIS), żadnego pliku MSLA.

| Plik (ścieżka w SDK) | Licencja |
|---|---|
| `platform/radio/rail_lib/autogen/librail_release/librail_efr32xg22_gcc_release.a` (sha256 LFS c94fa52d…) | Zlib |
| `platform/radio/rail_lib/chip/efr32/protocol_config/efr32xg22/ieee802154_efr32xg22_configurator_out.c/.h` | Zlib |
| `platform/radio/rail_lib/plugin/pa-conversions/pa_conversions_efr32.c`, `pa_curves_efr32.c` + nagłówki, `efr32xg22/sl_rail_util_pa_curves.h`, `efr32xg22/config/sl_rail_util_pa_config.h` | Zlib |
| `platform/radio/rail_lib/common/*.h`, `chip/efr32/efr32xg2x/*.h`, `protocol/ieee802154/*.h` (nagłówki) | Zlib |
| `platform/emlib/src/em_cmu.c`, `em_emu.c`, `em_ldma.c`, `em_prs.c`, `em_system.c`, `em_gpio.c` + `platform/emlib/inc/*.h` | Zlib |
| `platform/emlib/src/em_iadc.c`, `em_burtc.c` + `platform/emlib/inc/em_iadc.h`, `em_burtc.h` (tylko `node_checkin`: pomiar AVDD, zegar budzenia) | Zlib |
| `platform/service/power_manager/src/sleep_loop/sl_power_manager_hal_s2.c` – **nie kompilowany**; przeczytany jako wzorzec kolejności zegarów przy EM2 (SYSCLK→FSRCO przed snem, HFXO FORCEEN/RDY po wybudzeniu), sekwencja napisana od nowa w `node_checkin/main.c` | Zlib |
| `platform/common/src/sl_core_cortexm.c`, `platform/common/inc/*.h`, `platform/common/config/sl_core_config.h` | Zlib |
| `platform/Device/SiliconLabs/EFR32FG22/Source/system_efr32fg22.c` + `Include/*.h` | Zlib |
| `platform/driver/gpio/inc/sl_gpio.h`, `platform/peripheral/inc/sl_hal_gpio.h`, `platform/service/device_manager/inc/sl_device_gpio.h` (tylko nagłówki) | Zlib |
| `platform/CMSIS/Core/Include/*.h` (Arm) | Apache-2.0 |

Tekst Zlib (wymaga zachowania noty w źródłach, nie wymaga noty w produkcie binarnym; podajemy ją i tak):
> Copyright (c) Silicon Laboratories Inc. www.silabs.com (lata wg nagłówków plików). This software is provided 'as-is', without any express or
> implied warranty. In no event will the authors be held liable for any damages arising from the use of this software.
> Permission is granted to anyone to use this software for any purpose, including commercial applications, and to alter
> it and redistribute it freely, subject to the following restrictions: 1. The origin of this software must not be
> misrepresented; you must not claim that you wrote the original software. If you use this software in a product, an
> acknowledgment in the product documentation would be appreciated but is not required. 2. Altered source versions must
> be plainly marked as such, and must not be misrepresented as being the original software. 3. This notice may not be
> removed or altered from any source distribution.

Własny kod (KozdronLAB): `main.c`, `startup.c` (tablica wektorów wg numerów IRQ z nagłówka urządzenia), `stubs.c`
(minimalne `sl_gpio_*` oraz nieaktywne zaślepki sleeptimer/power manager – prototypy wg nagłówków Zlib),
`config/sl_component_catalog.h` i `config/timing_state.h` (puste). Nie użyto kodu OpenEPaperLink.
`firmware/node_checkin` = kopia `radio_hello` (te same pliki własne) + protokół KZL v1 (`docs/protocol-v1.md`, własny),
sen EM2 wg dokumentacji API RAIL (`rail.h`, grupa Sleep: `RAIL_ConfigSleepAlt`/`RAIL_Sleep`/`RAIL_Wake`, Zlib).
Sprawdzono SPDX nowych plików (`em_iadc.c/.h`, `em_burtc.c/.h`, `sl_power_manager_hal_s2.c`): Zlib.
`firmware/node_image` (Etap 3) = `node_checkin` (te same pliki SDK, żadnego nowego pliku SDK) + własne `kzl_proto.c/.h`
(pakowanie ramek KZL, CRC-32 IEEE z własną tablicą 4-bitową, automat transferu bloków) + kod obsługi panelu przeniesiony
z `firmware/app` (sekwencja rejestrów COG = interfejs PDI, nota BSD-2 powyżej; opóźnienia przepisane na SysTick).
`tools/proto_sim.py` – własny test hosta (kompiluje `kzl_proto.c` zwykłym `cc`, używa tylko biblioteki standardowej
Pythona). Nie użyto kodu OpenEPaperLink.

## Bootloader A/B i podpis firmware'u (`firmware/bootloader`, `firmware/common`, `firmware/node_app`, `tools/fwsign.py`)
Własny kod (KozdronLAB): bootloader, rekordy boot-control, weryfikacja nagłówka obrazu, zapis flash (MSC – ta sama
sekwencja rejestrów co we własnym `firmware/probe`), pobieranie OTA w aplikacji, `tools/fwsign.py` (Ed25519 napisany
od nowa wg opisu algorytmu w RFC 8032, tylko biblioteka standardowa Pythona). Rejestry: nagłówki urządzenia Silicon Labs
(Zlib) i CMSIS (Apache-2.0); żaden nowy plik SDK nie jest kompilowany w bootloaderze (tylko nagłówki), aplikacja używa
tych samych plików SDK co `node_image`. Żadnego kodu MSLA, żadnego Gecko Bootloadera.

**Monocypher 4.0.2** – weryfikacja podpisu Ed25519 (SHA-512) w bootloaderze. Pliki skopiowane bez zmian do
`firmware/third_party/monocypher/` (`monocypher.c/.h`, `monocypher-ed25519.c/.h`, `LICENCE.md`), źródło:
https://monocypher.org/download/monocypher-4.0.2.tar.gz (sha256 `38d07179738c0c90677dba3ceb7a7b8496bcfea758ba1a53e803fed30ae0879c`).
SPDX w każdym pliku: `BSD-2-Clause OR CC0-1.0` – wybieramy CC0-1.0 (domena publiczna; brak obowiązku noty), a dla
pewności nota BSD-2 jest zachowana w plikach i powtórzona tu:
> Copyright (c) 2017-2023, Loup Vaillant; Copyright (c) 2017-2019, Michael Savage; Copyright (c) 2017-2023, Fabio
> Scotoni. All rights reserved. Redistribution and use in source and binary forms, with or without modification, are
> permitted provided that the following conditions are met: 1. Redistributions of source code must retain the above
> copyright notice, this list of conditions and the following disclaimer. 2. Redistributions in binary form must
> reproduce the above copyright notice, this list of conditions and the following disclaimer in the documentation
> and/or other materials provided with the distribution. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
> CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
> MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
> CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
> BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
> INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
> (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
> POSSIBILITY OF SUCH DAMAGE. (Pełny tekst obu licencji: `firmware/third_party/monocypher/LICENCE.md`.)

Klucz prywatny podpisu NIE jest w repozytorium (`~/.config/bwry22/fw_signing_key`, `.gitignore`); w repo jest tylko
klucz publiczny `firmware/keys/fw_signing_dev.pub` (klucz deweloperski – przed sprzedażą wygenerować klucz produkcyjny,
patrz `docs/ota.md`).

Testy hosta (`tests/test_bootloader.py`, `tools/proto_sim.py`) kompilują te same pliki C zwykłym `cc`.
`tests/bl_timing_emu.py` (opcjonalny pomiar liczby instrukcji) używa biblioteki Unicorn (GPL-2.0) tylko jako narzędzia
na komputerze deweloperskim – nie trafia do produktu.

## Czcionka Roboto w integracji HA (`custom_components/bwry22/fonts/`)

`Roboto-Bold.ttf` i `Roboto-Medium.ttf` (Roboto 3.015, Google Fonts – te same kroje, które YAML koordynatora pobiera
przez `gfonts://Roboto@700` / `@500`) są dołączone do integracji dla układu „Tekst” renderowanego w HA. Licencja:
**SIL Open Font License 1.1** (pełny tekst z informacją o prawach autorskich: `custom_components/bwry22/fonts/OFL.txt`),
Copyright 2011 The Roboto Project Authors. Pliki bez zmian.

## Obraz startowy
Czcionka DejaVu Sans (licencja Bitstream Vera / public domain) – wolno osadzać w produkcie.

## Narzędzia produkcyjne (nie trafiają do klienta)
pyOCD (Apache-2.0), Hybridlink (MIT). Fakty o odblokowaniu DCI – Silicon Labs AN1190.
