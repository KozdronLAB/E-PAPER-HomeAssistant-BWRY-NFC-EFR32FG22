# SPDX-License-Identifier: GPL-3.0-or-later
"""Fixtures for the bwry22 integration tests (pytest-homeassistant-custom-component)."""
from __future__ import annotations

from pathlib import Path

import custom_components
import pytest

# pytest-homeassistant-custom-component ships its own `custom_components` package (testing_config); put this
# repository's integration directory first so `custom_components.bwry22` and the HA loader find it.
_OURS = str(Path(__file__).resolve().parents[1] / "custom_components")
if _OURS not in custom_components.__path__:
    custom_components.__path__.insert(0, _OURS)


@pytest.fixture(autouse=True)
def auto_enable_custom_integrations(enable_custom_integrations, hass):
    # the real ESPHome integration (and its heavy dependencies) is not set up in tests
    hass.config.components.add("esphome")
    yield


# ---------------------------------------------------------------- fake ESPHome controller (path S)
from dataclasses import dataclass, field  # noqa: E402
from types import SimpleNamespace  # noqa: E402

from homeassistant.core import HomeAssistant, ServiceCall  # noqa: E402
from homeassistant.helpers import device_registry as dr  # noqa: E402
from pytest_homeassistant_custom_component.common import MockConfigEntry  # noqa: E402

from fake_bridge import BRIDGE_ACTIONS, FakeBridge  # noqa: E402


@dataclass
class Controller:
    """One fake controller: ESPHome config entry + device + `esphome.<name>_bwry22_*` services + FakeBridge."""

    hass: HomeAssistant
    entry: MockConfigEntry
    device_id: str
    fake: FakeBridge
    name: str
    mode: str
    services: list[str] = field(default_factory=list)

    @property
    def prefix(self) -> str:
        return self.name.replace("-", "_")

    def register(self) -> None:
        actions = {"bridge": BRIDGE_ACTIONS, "slots_export": ("slot_export",), "slots": ()}[self.mode]
        for a in actions:
            async def svc(call: ServiceCall, a: str = a) -> None:
                self.fake.handle(a, dict(call.data))

            svc_name = f"{self.prefix}_bwry22_{a}"
            self.hass.services.async_register("esphome", svc_name, svc)
            self.services.append(svc_name)
        # every ESPHome device has unrelated actions too
        self.hass.services.async_register("esphome", f"{self.prefix}_other", lambda call: None)
        self.services.append(f"{self.prefix}_other")

    def unregister(self) -> None:
        for s in self.services:
            self.hass.services.async_remove("esphome", s)
        self.services.clear()

    def rename(self, name: str) -> None:
        """Device renamed in the ESPHome YAML: new service prefix after reconnect."""
        self.unregister()
        self.name = name
        self.entry.runtime_data.device_info.name = name
        self.register()

    def set_available(self, up: bool) -> None:
        self.entry.runtime_data.available = up


@pytest.fixture
def make_controller(hass: HomeAssistant):
    """Factory: make_controller(name, mac, mode='bridge', **FakeBridge kwargs) -> Controller."""

    def make(name: str = "koordynator-bwry22", mac: str = "02:00:00:b2:22:01", mode: str = "bridge",
             **kw) -> Controller:
        entry = MockConfigEntry(domain="esphome", title=name, unique_id=mac,
                                data={"host": "127.0.0.1", "port": 6053}, options={"allow_service_calls": False})
        entry.add_to_hass(hass)
        dev = dr.async_get(hass).async_get_or_create(
            config_entry_id=entry.entry_id, name=name, manufacturer="Espressif",
            connections={(dr.CONNECTION_NETWORK_MAC, mac)})
        entry.runtime_data = SimpleNamespace(
            device_info=SimpleNamespace(name=name, mac_address=mac), available=True)
        fake = FakeBridge(**kw)
        ctrl = Controller(hass, entry, dev.id, fake, name, mode)

        def emit(ev: str, data: dict[str, str]) -> None:
            hass.bus.async_fire(f"esphome.bwry22_{ev}", {"device_id": ctrl.device_id, **data})

        fake.emit = emit
        ctrl.register()
        return ctrl

    return make


@pytest.fixture
def controller(make_controller) -> Controller:
    return make_controller()


@pytest.fixture
def fake(controller: Controller) -> FakeBridge:
    return controller.fake


@pytest.fixture
def add_entry(hass: HomeAssistant):
    """Factory: add_entry(controller) -> loaded bwry22 config entry for that controller (without the flow)."""

    async def add(ctrl: Controller) -> MockConfigEntry:
        entry = MockConfigEntry(domain="bwry22", title=ctrl.name, unique_id=ctrl.entry.unique_id,
                                data={"esphome_entry_id": ctrl.entry.entry_id})
        entry.add_to_hass(hass)
        assert await hass.config_entries.async_setup(entry.entry_id)
        await hass.async_block_till_done()
        return entry

    return add


@pytest.fixture
async def entry(controller: Controller, add_entry) -> MockConfigEntry:
    return await add_entry(controller)
