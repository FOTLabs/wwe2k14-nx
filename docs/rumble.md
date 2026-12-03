# HD rumble (2026-11-09)

WWE 2K14 drives the Xbox 360's two motors, each with a strength only: the left one is heavy and slow, the right one
light and fast. Each Joy-Con and each side of a Pro Controller has an HD rumble actuator that plays two bands at once
(low and high), each with its own amplitude and frequency. Before this change both motors went straight through:
the left motor's strength became the low band at a fixed 160 Hz, the right motor's the high band at a fixed 320 Hz,
with the same value in both hands. Every changed value was a blocking HID call on the game thread.

## The mapping

| 360 motor | Low band | High band | Hands |
|---|---|---|---|
| Left (heavy) | main: 160 Hz soft, falling to 120 Hz at full | `blend` share at twice its pitch (some edge) | full left, `other_hand` right |
| Right (light) | `blend` share at half its pitch (some body) | main: 260 Hz soft, rising to 320 Hz at full | full right, `other_hand` left |

A band fed by both motors takes the amplitude-weighted mix of their frequencies. A lone Joy-Con gets both motors at
full strength. Low-band frequencies are kept to 41-626 Hz and high-band ones to 82-1252 Hz (the actuator's range).

Shaping per motor (`sdk/include/rex/input/rumble_shaper.h`):

- Gate: values below `gate` (15 %) are dropped. WWE keeps a low rumble on during play, which was felt as a constant
  buzz. The rest is rescaled from the gate up, then curved (x^2), so light buzzes stay light.
- Attack is instant. Each rise adds a kick (`kick`, a share of the rise) that fades (`kick_ms`): a slam lands hard and short.
- Held at `sustain` of the hit, then faded with time constant `fade_ms` (300) towards `fade_floor` (0). A constant
  rumble is felt as it starts, then goes quiet, so only changes (hits) keep being felt. A new rise brings it back in
  proportion to its size (a rise of 0.25 after the curve brings it all the way back), so small wobbles in a held
  value stay quiet.
- Release with time constant `release_ms` when the game lowers a motor, ending at exact silence.
- The highest value the game set between two ticks counts, so a pulse shorter than a tick is still felt.

## Where it runs

`SwitchInputDriver::SetDeviceVibration` only stores the values (atomics). A rumble thread (priority 0x2C, the last
core of the process, 3 when there is one, else 2) ticks every 8 ms while anything rumbles. It sends only when the
shaped value changes, and it sleeps on a condition variable while every pad is still. It is started by the game's
first non-zero vibration. It logs `Rumble: thread started on core N`, each controller it sets up, and once, how often
the game set vibration in 3 s.

It stops a pad:

- when the game sets zero (after the release);
- after `input_rumble_hold_ms` (1000) without the game setting vibration (a stall, or a pause that stops pad updates);
- when `input_rumble` is off, or the SDK menus / dialogs have the input;
- at once when the app leaves focus (HOME, sleep, an applet), with no release;
- at exit: the destructor stops the thread, then sends silence to every actuator it set up.

## Cvars (`app/sa2_switch.toml`, all apply at once)

`input_rumble` (true there; the code default is false), `input_rumble_strength` 50, `input_rumble_gate` 15,
`input_rumble_fade_ms` 300, `input_rumble_fade_floor` 0, `input_rumble_low_hz` 160, `input_rumble_low_hz_hit` 120,
`input_rumble_high_hz` 260, `input_rumble_high_hz_hit` 320, `input_rumble_blend` 10, `input_rumble_other_hand` 50,
`input_rumble_kick` 60, `input_rumble_kick_ms` 60, `input_rumble_sustain` 50, `input_rumble_release_ms` 40,
`input_rumble_hold_ms` 1000.

The first version (b29a8430) had strength 70, sustain 75, no gate and no fade, and a high band at 320-420 Hz. On the
console it buzzed constantly during play (2026-11-10). The next defaults were softer, and the gate and the fade were
added. To tune: still too much, raise `input_rumble_gate` (20-30) or lower `input_rumble_fade_ms` (150). Hits too weak,
raise `input_rumble_strength`. To keep some of the held rumble, set `input_rumble_fade_floor` (20-30).

`sa2_switch.toml` is only written next to the NRO when there is no `wwe2k14.toml` there. On an existing install, add the
lines by hand. `input_rumble = true` is the one that matters, because the rest default to the same values in code.

## Checked

- `sdk/tests/rumble_shaper_test.cpp` on PC: hit, settle, release to silence, sub-tick pulse, pitch, hand weighting,
  no sends once settled. It prints a trace of a slam.
- `input_system.cpp` compiled with the PC build's flags, and `switch_input_driver.cpp` with the Switch build's flags
  (syntax only).
- The first version was felt on a console: too strong, constant buzz. This version hasn't been felt yet.

## What to feel on the console

- Normal play: quiet between hits. No constant buzz.
- Slams, suplexes and finishers: a short, deep thump that dies away within about a second, even if the game holds it.
- Light hits and taps: a brighter, lighter tick, more in the right hand.
- Handheld, Joy-Cons in the grip, and a Pro Controller should all rumble, left and right differently.
- Pause, HOME and quitting: rumble stops at once, and nothing keeps buzzing after resuming or exiting.
- If the log's "set vibration N times in 3 s" is small (the game only calls on changes), and long rumbles cut off
  after a second, raise `input_rumble_hold_ms` or set it to 0.
