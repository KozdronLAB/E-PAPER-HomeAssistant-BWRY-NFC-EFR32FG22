# SPDX-License-Identifier: GPL-3.0-or-later
"""Task 1.3: contract names in const.py == components/bwry22/bwry22_bridge_proto.h (actions, args, events, errors)."""
from __future__ import annotations

from pathlib import Path
import re

from custom_components.bwry22 import const

HEADER = Path(__file__).resolve().parents[1] / "components" / "bwry22" / "bwry22_bridge_proto.h"


def _block(src: str, decl: str) -> str:
    m = re.search(re.escape(decl) + r"[^=]*=\s*\{(.*?)\};", src, re.S)
    assert m, decl
    return m.group(1)


def parse_header(src: str) -> dict:
    """Contract tables of the controller header."""
    proto = int(re.search(r"constexpr int PROTO = (\d+);", src).group(1))
    names = re.findall(r'"([^"]*)"', _block(src, "const char *EV_NAMES"))
    fields = re.findall(r'"([^"]*)"', _block(src, "const char *EV_FIELDS"))
    assert len(names) == len(fields)
    events = {n: tuple(f.split("|")) if f else () for n, f in zip(names, fields, strict=True)}
    err_values = dict(re.findall(r'const char \*(ERR_\w+) = "(\w+)";', src))
    errors = tuple(err_values[n] for n in re.findall(r"ERR_\w+", _block(src, "const char *ERRORS[]")))
    actions = {}
    for row in re.findall(r"\{(\"bwry22_[^}]*)\}", _block(src, "const char *ACTIONS[][6]")):
        items = re.findall(r'"([^"]*)"', row)
        actions[items[0].removeprefix("bwry22_")] = tuple(items[1:])
    return {"proto": proto, "events": events, "errors": errors, "actions": actions}


def compare(parsed: dict) -> list[str]:
    """Differences between the header tables and const.py (empty = in sync)."""
    diff = []
    if parsed["proto"] != const.PROTO:
        diff.append(f"proto {parsed['proto']} != {const.PROTO}")
    if parsed["actions"] != const.ACTIONS:
        diff.append(f"actions {parsed['actions']} != {const.ACTIONS}")
    if parsed["events"] != const.EVENTS:
        diff.append(f"events {set(parsed['events'].items()) ^ set(const.EVENTS.items())}")
    if set(parsed["errors"]) != set(const.ERRORS) or len(parsed["errors"]) != len(const.ERRORS):
        diff.append(f"errors {set(parsed['errors']) ^ set(const.ERRORS)}")
    return diff


def test_const_matches_header() -> None:
    assert compare(parse_header(HEADER.read_text())) == []


def test_confirmations_use_known_names() -> None:
    for action, (event, cmd) in const.CONFIRMATIONS.items():
        assert action in const.ACTIONS and event in const.EVENTS
        assert cmd is None or "cmd" in const.EVENTS[event]
    assert set(const.ACTIONS) - set(const.CONFIRMATIONS) == {"sync"}


def test_detects_renamed_name() -> None:
    """A deliberately changed name in the header (action, argument, event, field, error) is reported."""
    src = HEADER.read_text()
    for old, new in (('"bwry22_adopt"', '"bwry22_adoptx"'), ('"auto_update", nullptr', '"autoupdate", nullptr'),
                     ('"sync_done"', '"sync_end"'), ('"crc|ms"', '"crc|msec"'),
                     ('ERR_POOL_FULL = "pool_full"', 'ERR_POOL_FULL = "pool_busy"'),
                     ("PROTO = 1;", "PROTO = 2;")):
        assert old in src, old
        assert compare(parse_header(src.replace(old, new, 1))), old
