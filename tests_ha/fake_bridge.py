# SPDX-License-Identifier: GPL-3.0-or-later
"""FakeBridge: the controller in bridge mode as seen by HA through the ESPHome integration (contract `proto: 1`).

Models the bridge table and the validation of every action from `docs/deweloper/kontrakt-mostu.md`: actions have
no response, every result (also an error) is an `esphome.bwry22_<event>` bus event with `proto`, `seq`, `eui` and
the `device_id` of the controller device; all values are strings.
"""
from __future__ import annotations

import base64
import binascii
from collections.abc import Callable
import re
import zlib

BRIDGE_ACTIONS = ("adopt", "remove", "set_node", "led", "set_nfc", "set_tap", "put_frame", "fw_install", "pairing",
                  "sync")
FRAME_BYTES = 5512
_HEX8 = re.compile(r"^[0-9a-f]{8}$")


def norm_eui(s: str) -> str | None:
    """Like the controller's parse_eui: any case, ':'/'-' allowed; None if malformed or zero."""
    h = re.sub(r"[:\-]", "", str(s)).lower()
    if not re.fullmatch(r"[0-9a-f]{16}", h) or int(h, 16) == 0:
        return None
    return h


def _node_defaults() -> dict[str, str]:
    return {"batt_mv": "0", "temp_c": "", "rssi": "0", "lqi": "0", "crc": "00000000", "fw": "0", "ota": "0",
            "interval": "60", "nfc_caps": "0", "nfc_crc": "00000000", "tap_count": "0", "img": "0",
            "last_seen_s": "-1", "flags": "1", "origin_slot": "0", "pending": "0"}


class FakeBridge:
    """Bridge table + event emitter. `emit(name, data)` is wired by the test fixture to the HA bus."""

    def __init__(self, *, max_nodes: int = 128, buffers: int = 4, fw_release: int = 8,
                 caps: str = "nfc,tap,fw", proto: int = 1) -> None:
        self.table: dict[str, dict[str, str]] = {}
        self.seq = 0
        self.gen = 0
        self.max_nodes, self.buffers, self.fw_release, self.caps, self.proto = (max_nodes, buffers, fw_release,
                                                                                caps, proto)
        self.buffers_used = 0
        self.dropped = 0
        self.pairing = False
        self.calls: list[tuple[str, dict]] = []
        self.emit: Callable[[str, dict[str, str]], None] = lambda name, data: None
        self.mute = False  # all events lost (no subscriber)
        self.drop: set[str] = set()  # event names to lose (seq still advances -> gap)
        self.slots: list[dict[str, str]] = []  # slot mode export content

    # ------------------------------------------------------------ events
    def event(self, name: str, eui: str = "", /, **data) -> None:
        self.seq += 1
        if self.mute or name in self.drop:
            self.dropped += 1
            return
        self.emit(name, {"proto": str(self.proto), "seq": str(self.seq), "eui": eui,
                         **{k: str(v) for k, v in data.items()}})

    def restart(self) -> None:
        """Controller reboot: seq starts from 1 again, table persists (NVS)."""
        self.seq = 0
        self.pairing = False
        self.buffers_used = 0

    def checkin(self, eui: str, **fields) -> None:
        node = self.table[eui]
        node.update({k: str(v) for k, v in fields.items()})
        node["last_seen_s"] = "0"
        self.event("checkin", eui, **{k: node[k] for k in (
            "batt_mv", "temp_c", "rssi", "lqi", "crc", "fw", "ota", "interval", "nfc_caps", "nfc_crc", "tap_count",
            "img")})

    def discover(self, eui: str, fw: int = 8, rssi: int = -60) -> None:
        self.event("discovered", eui, fw=fw, rssi=rssi)

    def _error(self, cmd: str, eui: str, reason: str) -> None:
        self.event("error", eui, cmd=cmd, reason=reason)

    # ------------------------------------------------------------ actions
    def handle(self, action: str, data: dict) -> None:  # noqa: C901 - one branch per contract action
        self.calls.append((action, dict(data)))
        if action == "pairing":
            en = int(data["enable"])
            if en not in (0, 1):
                return self._error("pairing", "", "value_range")
            self.pairing = bool(en)
            return self.event("pairing", "", enable=en)
        if action == "sync":
            for e, d in self.table.items():
                self.event("node", e, **d)
            return self.event("sync_done", "", nonce=data["nonce"], gen=self.gen, count=len(self.table),
                              max_nodes=self.max_nodes, buffers=self.buffers, buffers_used=self.buffers_used,
                              dropped=self.dropped, caps=self.caps, fw_release=self.fw_release,
                              table_full=int(len(self.table) >= self.max_nodes))
        if action == "slot_export":
            for s in self.slots:
                self.event("slot", s.get("eui", ""), **{k: v for k, v in s.items() if k != "eui"})
            return self.event("slot_export_done", "", count=len(self.slots))

        raw = data.get("eui", "")
        eui = norm_eui(raw)
        if eui is None:
            return self._error(action, raw, "bad_eui")
        if action == "adopt":
            if eui in self.table:
                return self.event("adopted", eui, gen=self.gen, new=0, origin_slot=self.table[eui]["origin_slot"])
            if len(self.table) >= self.max_nodes:
                return self._error("adopt", eui, "table_full")
            self.table[eui] = _node_defaults()
            self.gen += 1
            return self.event("adopted", eui, gen=self.gen, new=1, origin_slot=0)
        node = self.table.get(eui)
        if node is None:
            return self._error(action, eui, "unknown_eui")
        if action == "remove":
            origin = node["origin_slot"]
            del self.table[eui]
            self.gen += 1
            return self.event("removed", eui, gen=self.gen, origin_slot=origin)
        if action == "set_node":
            interval, image, auto = int(data["interval"]), int(data["image"]), int(data["auto_update"])
            if interval != 0 and not 5 <= interval <= 3600:
                return self._error(action, eui, "interval_range")
            if image not in (-1, 0, 1) or auto not in (-1, 0, 1):
                return self._error(action, eui, "value_range")
            before = dict(node)
            flags = int(node["flags"])
            if interval:
                node["interval"] = str(interval)
            if image != -1:
                flags = (flags | 1) if image else (flags & ~1)
            if auto != -1:
                flags = (flags | 8) if auto else (flags & ~8)
            node["flags"] = str(flags)
            changed = node != before
            self.gen += changed
            return self.event("updated", eui, gen=self.gen, changed=int(changed), cmd="set_node")
        if action == "led":
            mask, ms = int(data["mask"]), int(data["ms"])
            if not 0 <= mask <= 15:
                return self._error(action, eui, "mask_range")
            if not 0 <= ms <= 10000 or (ms == 0 and mask != 0):
                return self._error(action, eui, "ms_range")
            return self.event("queued", eui, cmd="led")
        if action == "set_nfc":
            mode, min_iv = int(data["mode"]), int(data["min_interval"])
            if not 0 <= mode <= 3:
                return self._error(action, eui, "mode_range")
            if min_iv != 0 and not 300 <= min_iv <= 86400:
                return self._error(action, eui, "interval_range")
            if mode and node["nfc_caps"] == "0":
                return self._error(action, eui, "nfc_unsupported")
            if len(str(data.get("state", ""))) > 64 or len(str(data.get("url", ""))) > 160 or (
                    mode == 3 and not str(data.get("url", "")).startswith(("http://", "https://"))):
                return self._error(action, eui, "nfc_size")
            return self.event("queued", eui, cmd="set_nfc")
        if action == "set_tap":
            en, fb = int(data["enable"]), int(data["feedback"])
            if en not in (-1, 0, 1) or fb not in (-1, 0, 1):
                return self._error(action, eui, "value_range")
            if int(node["fw"]) < 8:
                return self._error(action, eui, "tap_unsupported")
            flags = int(node["flags"])
            if en != -1:
                flags = (flags | 2) if en else (flags & ~2)
            if fb != -1:
                flags = (flags | 4) if fb else (flags & ~4)
            changed = str(flags) != node["flags"]
            node["flags"] = str(flags)
            self.gen += changed
            return self.event("updated", eui, gen=self.gen, changed=int(changed), cmd="set_tap")
        if action == "put_frame":
            crc = str(data["crc"])
            if not _HEX8.match(crc):
                return self._error(action, eui, "bad_crc")
            if not int(node["flags"]) & 1:
                return self._error(action, eui, "image_disabled")
            if int(data["offset"]) != 0:
                return self._error(action, eui, "offset")
            try:
                frame = base64.b64decode(str(data["data"]), validate=True)
            except (binascii.Error, ValueError):
                return self._error(action, eui, "bad_data")
            if len(frame) > FRAME_BYTES:
                return self._error(action, eui, "bad_data")
            if node["img"] in ("0", "3") and self.buffers_used >= self.buffers:
                return self._error(action, eui, "pool_full")
            if len(frame) == FRAME_BYTES:
                if f"{zlib.crc32(frame) & 0xFFFFFFFF:08x}" != crc:
                    return self._error(action, eui, "crc_mismatch")
                if node["img"] in ("0", "3"):
                    self.buffers_used += 1
                node["img"] = "1"
                node["pending"] = str(int(node["pending"]) | 1)
                return self.event("frame", eui, crc=crc, ms=5)
            return None  # partial chunk: waits for the rest (frame_timeout not modelled)
        if action == "fw_install":
            force = int(data["force"])
            if self.fw_release == 0:
                return self._error(action, eui, "fw_none")
            if int(node["fw"]) < 3 or not int(node["ota"]) & 1:
                return self._error(action, eui, "fw_unsupported")
            if int(node["fw"]) == self.fw_release and not force:
                return self._error(action, eui, "fw_current")
            return self.event("queued", eui, cmd="fw_install")
        return None  # unknown action: the real controller has no such service
