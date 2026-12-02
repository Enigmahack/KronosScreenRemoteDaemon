# KronosScreenRemoteDaemon TODO

## Nautilus front-panel input mapping (not started)

Hardware-captured 2026-11-24 on a real Nautilus. Full map and method:
`kronosology/docs/hardware/nks4_button_codes.md` (Nautilus section) and
`kronosology/docs/hardware/nautilus_scan_tables.md`.

The named `BUTTON` command uses the Kronos-only `btn_table[]` in `source/screenremote.c`
(codes 1-78), so it resolves the wrong names on a Nautilus. Raw `BTN <code>` already works
with the codes below. To do:

- Add a Nautilus button table, selected when the daemon's `FAMILY=NAUTILUS`:

  | Code | Button |
  |---:|---|
  | 1 | MODE |
  | 2 | PAGE |
  | 13 | DYNAMICS |
  | 14 | unnamed black button, switches which parameter set the knobs control |
  | 15 | LATCH |
  | 16 | ARP |
  | 17 | DRUM |
  | 18 | AUDIO IN |
  | 19 | SHIFT (modifier, alters other buttons) |
  | 20 | TAP |
  | 21 | MFX |
  | 22 | TFX |
  | 23 | - |
  | 24 | + |
  | 25 | SW1 (Kronos: 77) |
  | 26 | SW2 (Kronos: 78) |

- `KNOB n` on a Nautilus: 7 knobs, analog device codes 8-14 (Kronos has 8, codes 8-15).
  Clamp `n` to 1-7 there. Which parameter each knob controls depends on the mode set by
  button 14.
- Joystick X/Y = analog codes 1/2, same as Kronos (rest at 0x40).
- No sliders, value slider, ribbon, vector joystick or tempo controls on the Nautilus front
  panel; `SLIDER`/`VSLIDER`/`RIBBON`/`VECTOR`/`TEMPO` should be refused or no-op there.
- Rear pedal/footswitch jacks (codes 27/28) were not captured. They are analog, so they
  probably have no digital button equivalent. Unverified.
- Code 29 appears in the driver's analog table with no known control. Unidentified.

## Nautilus LED mirroring inside the daemon (low priority)

Decision 2026-11-24: the floating control surface just exposes each front-panel button as a
pressable object; the user reads the LED state on the physical unit. No LED mirror needed for
that. If it is ever wanted as a daemon feature:

- LED state is independent of function state in both directions (forced SetLED/ResetLED
  changes only the LED; verified). Mirror from the app's own calls, not from function state.
- Nothing in OA or OmapNKS4 stores LED state and no refresh trigger exists, so a hook must be
  installed before OA initialises the panel (module notifier on OA MODULE_STATE_COMING) and keep
  its own shadow table. Late hooks are blind to the initial state.
- LED map: `kronosology/docs/hardware/nautilus_led_map.md`; tooling: `nks4_dbg_tool.md`.
- SHIFT chords need no daemon work beyond the existing `BTN_DOWN`/`BTN`/`BTN_UP`: hold SHIFT
  (19) down, press the other button, release SHIFT. The UI should offer SHIFT as a
  hold/latch button. Verified with SHIFT+`+`/`-` (octave) vs `+`/`-` alone (semitone).
