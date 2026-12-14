# Auto Shift Layers

Turns auto shift on while the highest active layer (including the default
layer) is one of a listed set, and off otherwise. A mode key turns that
behaviour (*layers mode*) on and off; turning it off also turns auto shift off.

## Setup

`config.h`:

```c
#define ZSA_AUTO_SHIFT_LAYERS {2, 4}
#define AUTO_SHIFT_DISABLED_AT_STARTUP
```

`AUTO_SHIFT_DISABLED_AT_STARTUP` is needed so the first poll starts from auto
shift off; without it, auto shift stays on until the first listed layer is
entered and left.

`keymap.json`:

```json
{
    "modules": ["zsa/auto_shift_layers"]
}
```

The module enables auto shift itself (`AUTO_SHIFT_ENABLE`).

## Mode key

`ZSA_AUTO_SHIFT_LAYERS_TOGGLE` (alias `Z_AS_LT`) toggles layers mode, which is
on at boot. Turning it off turns auto shift off; turning it on applies the layer
rule straight away. `ZSA_AUTO_SHIFT_LAYERS_ON` (`Z_AS_ON`) and
`ZSA_AUTO_SHIFT_LAYERS_OFF` (`Z_AS_OF`) set the mode directly.
`zsa_auto_shift_layers_mode` holds the current mode, e.g. for an indicator
LED; treat it as read-only and use the keys to change it.

## Behaviour

- Leaving a listed layer disables auto shift on the next key press rather than
  immediately, so a key still held from the listed layer is settled with auto
  shift on.
- Holding an unlisted layer over a listed one turns auto shift off.
- `AS_TOGG`, `AS_ON` and `AS_OFF` turn layers mode off, then work as usual.
  Auto shift stays where they leave it until a mode key turns layers mode back
  on.
