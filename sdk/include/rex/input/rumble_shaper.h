/**
 * @file        rex/input/rumble_shaper.h
 * @brief       Turns the Xbox 360's two vibration motors into HD rumble values
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rex::input {

// A 360 pad has two motors that only have a strength: the left one is heavy and slow (low frequency), the right one
// light and fast (high frequency). An HD rumble actuator (each Joy-Con, each side of a Pro Controller) plays two
// bands at once, each with its own amplitude and frequency. This header is portable (no libnx) so it is built and
// tested on a PC; the Switch input driver runs it on its rumble thread (switch_input_driver.cpp).
//
// What the shaping does, per motor:
// - A gate: values below it are dropped (the low background rumble the game keeps on during play), and the rest is
//   rescaled from the gate up, then a curve (x^2), so light buzzes stay light and hits stand out.
// - Instant attack plus a "kick" on each rise that fades (kick_ms): a slam lands hard and short, then settles.
// - A sustain level below full, which then fades (fade_ms) towards fade_floor while the game holds the motor: a
//   constant rumble is felt as it starts and then goes quiet, so only changes (hits) keep being felt. A new rise
//   brings it back, in proportion to how big the rise is.
// - A short release (release_ms), so a motor stops instead of cutting off with a click.
// - Pitch follows strength: the heavy motor's low band drops into a thump, the light motor's high band brightens.
//
// Each motor feeds both bands (blend): the heavy motor puts a bit of its second harmonic in the high band so it has
// some edge, and the light motor puts a bit of its sub-octave in the low band so it has some body. A band's frequency
// is the amplitude-weighted mix of what feeds it. The heavy motor favours the left hand and the light motor the right
// hand, as on a 360 pad (other_hand = how much the other hand feels); a lone Joy-Con gets both motors in full.
struct RumbleTuning {
  float strength = 0.50f;      // overall gain, 0-1
  float low_hz = 160.0f;       // heavy motor's pitch when soft
  float low_hz_hit = 120.0f;   // ...and at full strength
  float high_hz = 260.0f;      // light motor's pitch when soft
  float high_hz_hit = 320.0f;  // ...and at full strength
  float blend = 0.10f;         // each motor's share in the other band, 0-1
  float other_hand = 0.50f;    // each motor's share in the other hand, 0-1
  float kick = 0.60f;          // extra on a rise, 0-1 of the rise
  float kick_ms = 60.0f;       // the kick's fade time constant
  float sustain = 0.50f;       // held level relative to the hit, 0-1
  float fade_ms = 300.0f;      // a held rumble's fade time constant (0 = no fade)
  float fade_floor = 0.0f;     // where a held rumble fades to, 0-1 of sustain
  float gate = 0.15f;          // motor values below this (0-1) are dropped
  float release_ms = 40.0f;    // fall time constant when the game lowers a motor
};

// One HD rumble value, the same fields as libnx's HidVibrationValue.
struct RumbleValue {
  float amp_low = 0.0f;
  float freq_low = 160.0f;
  float amp_high = 0.0f;
  float freq_high = 320.0f;

  bool operator==(const RumbleValue& o) const {
    return amp_low == o.amp_low && freq_low == o.freq_low && amp_high == o.amp_high && freq_high == o.freq_high;
  }
  bool operator!=(const RumbleValue& o) const { return !(*this == o); }
  bool silent() const { return amp_low == 0.0f && amp_high == 0.0f; }
};

// What one controller is told: [0] the left actuator, [1] the right one, single for a lone Joy-Con.
struct RumbleFrame {
  RumbleValue hand[2];
  RumbleValue single;

  bool operator==(const RumbleFrame& o) const {
    return hand[0] == o.hand[0] && hand[1] == o.hand[1] && single == o.single;
  }
  bool operator!=(const RumbleFrame& o) const { return !(*this == o); }
  bool silent() const { return hand[0].silent() && hand[1].silent() && single.silent(); }
};

// The input_rumble_* cvars as a tuning (input_system.cpp). Read every step, so changes apply at once.
RumbleTuning RumbleTuningFromCvars();

// How long without a call from the game before a motor it left on is let go (input_rumble_hold_ms; 0 = never, as
// XInput holds a value until it is changed).
uint32_t RumbleHoldMs();

class RumbleShaper {
 public:
  // target_* are the motor speeds (0-65535) to follow, dt_ms the time since the last step. peak_* is the highest value
  // the game set since the last step, so a pulse shorter than a step is still felt.
  void Step(uint16_t left, uint16_t right, uint16_t peak_left, uint16_t peak_right, float dt_ms,
            const RumbleTuning& t) {
    heavy_.Step(left, std::max(left, peak_left), dt_ms, t);
    light_.Step(right, std::max(right, peak_right), dt_ms, t);
  }

  void Reset() {
    heavy_ = {};
    light_ = {};
  }

  bool idle() const { return heavy_.idle() && light_.idle(); }

  RumbleFrame Output(const RumbleTuning& t) const {
    const float h = heavy_.Amp(t);
    const float l = light_.Amp(t);
    const float fh = Lerp(t.low_hz, t.low_hz_hit, heavy_.Energy());
    const float fl = Lerp(t.high_hz, t.high_hz_hit, light_.Energy());
    const float blend = std::clamp(t.blend, 0.0f, 1.0f);
    const float other = std::clamp(t.other_hand, 0.0f, 1.0f);
    RumbleFrame frame;
    frame.hand[0] = Mix(h, l * other, fh, fl, blend);
    frame.hand[1] = Mix(h * other, l, fh, fl, blend);
    frame.single = Mix(h, l, fh, fl, blend);
    return frame;
  }

 private:
  struct Envelope {
    float level = 0.0f;  // follows the game's value (gated, curved)
    float kick = 0.0f;   // fading extra after a rise
    float held = 0.0f;   // 1 just after a rise, fading to fade_floor while the motor is held

    void Step(uint16_t raw, uint16_t peak, float dt_ms, const RumbleTuning& t) {
      const float target = Curve(raw, t.gate);
      const float top = Curve(peak, t.gate);
      kick *= Decay(dt_ms, t.kick_ms);
      const float floor = std::clamp(t.fade_floor, 0.0f, 1.0f);
      held = t.fade_ms > 0.0f ? floor + (held - floor) * Decay(dt_ms, t.fade_ms) : 1.0f;
      if (top > level) {
        // A rise, or a pulse that came and went since the last step: instant attack, and a kick for the rise. Small
        // wobbles in a held value only bring the held level back a little.
        const float rise = top - level;
        kick = std::max(kick, rise);
        held = std::max(held, std::min(1.0f, rise / kRetrigger));
        level = top;
      }
      if (target < level) {
        level += (target - level) * (1.0f - Decay(dt_ms, t.release_ms));
      }
      if (level < kFloor) level = 0.0f;
      if (kick < kFloor) kick = 0.0f;
    }
    float Amp(const RumbleTuning& t) const {
      const float a =
          level * held * std::clamp(t.sustain, 0.0f, 1.0f) + kick * std::clamp(t.kick, 0.0f, 1.0f);
      return std::min(1.0f, a) * std::clamp(t.strength, 0.0f, 1.0f);
    }
    float Energy() const { return std::min(1.0f, level + kick); }
    bool idle() const { return level == 0.0f && kick == 0.0f; }
  };

  static constexpr float kFloor = 0.01f;
  static constexpr float kRetrigger = 0.25f;  // a rise this big (curved) brings a held rumble fully back

  static float Curve(uint16_t raw, float gate) {
    gate = std::clamp(gate, 0.0f, 0.95f);
    const float x = (float(raw) / 65535.0f - gate) / (1.0f - gate);
    return x > 0.0f ? x * x : 0.0f;
  }
  static float Decay(float dt_ms, float tau_ms) {
    return tau_ms > 0.0f ? std::exp(-dt_ms / tau_ms) : 0.0f;
  }
  static float Lerp(float a, float b, float x) { return a + (b - a) * x; }
  static float Round(float v, float step) { return std::round(v / step) * step; }

  // heavy feeds the low band at fh and the high band at 2*fh; light feeds the high band at fl and the low band at fl/2.
  static RumbleValue Mix(float heavy, float light, float fh, float fl, float blend) {
    const float low_main = heavy, low_side = light * blend;
    const float high_main = light, high_side = heavy * blend;
    RumbleValue v;
    v.amp_low = Round(std::min(1.0f, low_main + low_side), 0.01f);
    v.amp_high = Round(std::min(1.0f, high_main + high_side), 0.01f);
    // Silent bands keep fixed frequencies, so a settled output compares equal and stops causing sends.
    if (v.amp_low > 0.0f) {
      const float f = (low_main * fh + low_side * fl * 0.5f) / (low_main + low_side);
      v.freq_low = Round(std::clamp(f, 41.0f, 626.0f), 1.0f);
    }
    if (v.amp_high > 0.0f) {
      const float f = (high_main * fl + high_side * fh * 2.0f) / (high_main + high_side);
      v.freq_high = Round(std::clamp(f, 82.0f, 1252.0f), 1.0f);
    }
    return v;
  }

  Envelope heavy_;
  Envelope light_;
};

}  // namespace rex::input
