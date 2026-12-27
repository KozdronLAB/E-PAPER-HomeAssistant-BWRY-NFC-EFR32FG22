# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 KozdronLAB
"""Display platform `bwry22`: 212 x 104 landscape, black/white/red/yellow.

Without `node_id` one display renders every slot of the controller (shared frame buffer); inside a lambda
`id(<this display>).node()` is the slot being drawn. Without lambda/pages the built-in layout is used
(`big_font` required, `header_font` / `small_font` optional). With `node_id` the display renders only that slot
(the pre-slot-pool behaviour).
"""

import esphome.codegen as cg
from esphome.components import display, font
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_LAMBDA, CONF_MODE, CONF_PAGES
import esphome.final_validate as fv

from . import CONF_BWRY22_ID, Bwry22Controller, Bwry22Node, bwry22_ns

DEPENDENCIES = ["bwry22"]

CONF_NODE_ID = "node_id"
CONF_FLIP = "flip"
CONF_HEADER_FONT = "header_font"
CONF_BIG_FONT = "big_font"
CONF_SMALL_FONT = "small_font"

Bwry22Display = bwry22_ns.class_("Bwry22Display", display.DisplayBuffer)


def _validate_layout(config):
    if CONF_LAMBDA not in config and CONF_PAGES not in config and CONF_BIG_FONT not in config:
        raise cv.Invalid(
            "bwry22 display: give a lambda/pages, or big_font (+ header_font, small_font) for the built-in layout"
        )
    return config


CONFIG_SCHEMA = cv.All(
    display.FULL_DISPLAY_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(Bwry22Display),
            cv.GenerateID(CONF_BWRY22_ID): cv.use_id(Bwry22Controller),
            # omit: render every slot (shared buffer); set: render only this slot
            cv.Optional(CONF_NODE_ID): cv.use_id(Bwry22Node),
            # mirror along the 212-px axis, same as tools/make_image.py --flip
            cv.Optional(CONF_FLIP, default=False): cv.boolean,
            cv.Optional(CONF_HEADER_FONT): cv.use_id(font.Font),
            cv.Optional(CONF_BIG_FONT): cv.use_id(font.Font),
            cv.Optional(CONF_SMALL_FONT): cv.use_id(font.Font),
        }
    ).extend(cv.polling_component_schema("never")),
    cv.has_at_most_one_key(CONF_PAGES, CONF_LAMBDA),
    _validate_layout,
)


def _final_validate(config):
    for hub in fv.full_config.get().get("bwry22", []) or []:
        if isinstance(hub, dict) and hub.get(CONF_MODE) == "bridge":
            raise cv.Invalid(
                "display: platform: bwry22 is not available in bwry22 mode: bridge - frames are rendered in Home "
                "Assistant and sent with bwry22_put_frame"
            )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await display.register_display(var, config)
    if CONF_NODE_ID in config:
        node = await cg.get_variable(config[CONF_NODE_ID])
        cg.add(var.set_node(node))
        cg.add(node.set_display(var))
    else:
        controller = await cg.get_variable(config[CONF_BWRY22_ID])
        cg.add(var.set_controller(controller))
        cg.add(controller.set_shared_display(var))
    cg.add(var.set_flip(config[CONF_FLIP]))
    if CONF_LAMBDA not in config and CONF_PAGES not in config:
        fonts = []
        for key in (CONF_HEADER_FONT, CONF_BIG_FONT, CONF_SMALL_FONT):
            fonts.append(await cg.get_variable(config[key]) if key in config else cg.nullptr)
        cg.add(var.set_fonts(*fonts))
        cg.add(var.set_default_layout(True))
    await display.add_writer(var, config)
