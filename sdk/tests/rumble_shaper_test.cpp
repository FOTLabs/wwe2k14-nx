// rex/input/rumble_shaper.h: the 360 motor values shaped into HD rumble. Checks that a hit kicks, a held rumble fades
// out (constant rumble during play goes quiet), background values under the gate are silent, a release fades and ends
// at exact silence, a pulse shorter than a step is still felt, pitch follows
// strength, the hands are weighted, and a still output compares equal (so the driver stops sending). Prints a short
// trace of a slam for tuning by eye.
//
//   clang++ -O2 -std=c++20 -Isdk/include sdk/tests/rumble_shaper_test.cpp -o out/tools/rumble_shaper_test.exe
#include <cstdio>

#include <rex/input/rumble_shaper.h>

namespace rex::input {
// input_system.cpp's, not linked here.
RumbleTuning RumbleTuningFromCvars() { return {}; }
uint32_t RumbleHoldMs() { return 0; }
}  // namespace rex::input

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

}  // namespace

int main() {
  using namespace rex::input;
  const RumbleTuning t;  // the defaults, as in sa2_switch.toml
  constexpr float kDt = 8.0f;

  {
    RumbleShaper s;
    Check(s.Output(t).silent() && s.idle(), "starts silent");
    s.Step(65535, 0, 65535, 0, kDt, t);
    const RumbleFrame hit = s.Output(t);
    Check(hit.hand[0].amp_low > 0.49f, "a full slam hits at full strength in the left hand");
    Check(hit.hand[1].amp_low < hit.hand[0].amp_low, "the heavy motor favours the left hand");
    Check(hit.hand[0].freq_low <= t.low_hz_hit + 1.0f, "a full slam drops the low band to its hit pitch");
    Check(hit.hand[0].amp_high > 0.0f && hit.hand[0].freq_high > 200.0f, "the heavy motor adds a high-band edge");
    std::printf("slam, held (ms: left low amp/Hz, left high amp/Hz)\n");
    for (int i = 0; i < 200; ++i) {
      if (i % 8 == 0 && i < 128) {
        const RumbleValue& v = s.Output(t).hand[0];
        std::printf("  %4.0f: %.2f/%3.0f  %.2f/%3.0f\n", i * kDt, v.amp_low, v.freq_low, v.amp_high, v.freq_high);
      }
      s.Step(65535, 0, 0, 0, kDt, t);
    }
    const float held = s.Output(t).hand[0].amp_low;
    Check(held < hit.hand[0].amp_low, "a held rumble settles below the hit");
    Check(held < 0.02f, "...and a held rumble fades out (no constant buzz)");
    RumbleFrame prev = s.Output(t);
    s.Step(65535, 0, 0, 0, kDt, t);
    Check(prev == s.Output(t), "a settled rumble stops changing (no sends)");

    // A second slam while held is felt again in full.
    s.Step(0, 0, 0, 0, kDt, t);
    for (int i = 0; i < 10; ++i) s.Step(0, 0, 0, 0, kDt, t);
    s.Step(65535, 0, 65535, 0, kDt, t);
    Check(s.Output(t).hand[0].amp_low > 0.49f, "a new hit after a held one is felt in full");
    s.Step(65535, 0, 0, 0, kDt, t);
    s.Step(0, 0, 0, 0, kDt, t);
    const float falling = s.Output(t).hand[0].amp_low;
    Check(falling > 0.0f && falling < 0.5f, "a release fades rather than cuts");
    for (int i = 0; i < 60; ++i) s.Step(0, 0, 0, 0, kDt, t);
    Check(s.idle() && s.Output(t) == RumbleFrame{}, "a release ends at exact silence");
  }

  {
    RumbleShaper s;
    // The game set the light motor and cleared it again between two steps.
    s.Step(0, 0, 0, 40000, kDt, t);
    const RumbleFrame f = s.Output(t);
    Check(f.hand[1].amp_high > 0.1f, "a pulse shorter than a step is still felt");
    Check(f.hand[1].amp_high > f.hand[0].amp_high, "the light motor favours the right hand");
    Check(f.single.amp_high >= f.hand[1].amp_high, "a lone Joy-Con gets the motor in full");
  }

  {
    RumbleShaper soft, hard;
    soft.Step(0, 30000, 0, 30000, kDt, t);
    hard.Step(0, 65535, 0, 65535, kDt, t);
    Check(soft.Output(t).hand[1].freq_high < hard.Output(t).hand[1].freq_high, "a stronger light motor is brighter");
    Check(soft.Output(t).hand[1].amp_high < 0.15f, "a light buzz stays light (curve)");
  }

  {
    RumbleShaper s;
    for (int i = 0; i < 100; ++i) s.Step(9000, 9000, 9000, 9000, kDt, t);
    Check(s.Output(t).silent(), "a low background value under the gate is silent");
  }

  {
    RumbleTuning off = t;
    off.strength = 0.0f;
    RumbleShaper s;
    s.Step(65535, 65535, 65535, 65535, kDt, off);
    Check(s.Output(off).silent(), "strength 0 is silent");
  }

  std::printf(failures ? "%d failure(s)\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
