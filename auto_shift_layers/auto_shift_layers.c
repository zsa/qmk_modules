// Copyright 2026 ZSA Technology Labs, Inc <@zsa>
// SPDX-License-Identifier: GPL-2.0-or-later

#include QMK_KEYBOARD_H
#include "auto_shift_layers.h"

ASSERT_COMMUNITY_MODULES_MIN_API_VERSION(1, 0, 0);

#ifndef ZSA_AUTO_SHIFT_LAYERS
#    error "auto_shift_layers: list the layers in config.h, e.g. #define ZSA_AUTO_SHIFT_LAYERS {2}"
#endif

static const uint8_t listed_layers[] = ZSA_AUTO_SHIFT_LAYERS;

bool        zsa_auto_shift_layers_mode = true;
static bool last_want                  = false;
static bool disable_pending            = false;

static bool want_auto_shift(void) {
    uint8_t top = get_highest_layer(layer_state | default_layer_state);
    for (uint8_t i = 0; i < ARRAY_SIZE(listed_layers); i++) {
        if (listed_layers[i] == top) {
            return true;
        }
    }
    return false;
}

static void set_layers_mode(bool on) {
    zsa_auto_shift_layers_mode = on;
    disable_pending            = false;
    last_want                  = on && want_auto_shift();
    if (last_want) {
        autoshift_enable();
    } else {
        autoshift_disable();
    }
}

// Presses always continue so process_auto_shift settles any held key under the new state.
bool process_record_auto_shift_layers(uint16_t keycode, keyrecord_t *record) {
    if (!record->event.pressed) {
        return true;
    }

    switch (keycode) {
        case ZSA_AUTO_SHIFT_LAYERS_ON:
            set_layers_mode(true);
            return true;
        case ZSA_AUTO_SHIFT_LAYERS_OFF:
            set_layers_mode(false);
            return true;
        case ZSA_AUTO_SHIFT_LAYERS_TOGGLE:
            set_layers_mode(!zsa_auto_shift_layers_mode);
            return true;
        case AS_TOGG:
        case AS_ON:
        case AS_OFF:
            // process_auto_shift runs after modules and applies the key itself.
            zsa_auto_shift_layers_mode = false;
            disable_pending            = false;
            return true;
    }

    if (disable_pending) {
        disable_pending = false;
        autoshift_disable();
    }
    return true;
}

// Polled rather than hooked on layer change so layer_state_set_user additions (tri-layer) are seen.
void housekeeping_task_auto_shift_layers(void) {
    if (!zsa_auto_shift_layers_mode) {
        return;
    }
    bool want = want_auto_shift();
    if (want == last_want) {
        return;
    }
    last_want = want;
    if (want) {
        disable_pending = false;
        autoshift_enable();
    } else {
        // Disabling while a key is held strands it; the next press settles it first.
        disable_pending = true;
    }
}
