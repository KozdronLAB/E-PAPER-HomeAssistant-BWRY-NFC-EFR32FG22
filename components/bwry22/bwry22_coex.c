// SPDX-License-Identifier: GPL-3.0-or-later
// C shim: esp_coex_i154.h has no extern "C" guard, so the PTI setter is called from C.
#include "sdkconfig.h"
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
#include "esp_coex_i154.h"

// Apply an 802.15.4 coexistence priority to the arbiter immediately. esp_ieee802154_receive() does not
// re-apply the RX-scene priority while the radio is already receiving, so a changed coex config would
// otherwise only take effect at the next TX/RX scene change.
void bwry22_coex_pti_set(int event) { esp_coex_ieee802154_txrx_pti_set((ieee802154_coex_event_t) event); }
#endif
