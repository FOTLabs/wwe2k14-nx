#include "fotlabs_intro.h"

#if defined(__SWITCH__)
#include "fotlabs_intro_render.h"
#include <cstdlib>
#include <memory>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <switch.h>

REXCVAR_DEFINE_BOOL(fotlabs_intro, true, "FOTLabs", "Play the short FOTLabs adventure intro at startup");
REXCVAR_DEFINE_BOOL(fotlabs_intro_audio, true, "FOTLabs", "Play the FOTLabs intro's quiet original ambient sting");
REXCVAR_DECLARE(bool, audio_mute);

namespace fotlabs::intro {
namespace {
class Audio {
  static constexpr size_t kSamples=4800, kBuffers=3, kBytes=kSamples*2*sizeof(int16_t);
  AudioOutBuffer buffers_[kBuffers]{};
  bool open_=false;
  bool service_=false;
  size_t next_=0;
  Sound sound_;
  void Queue(AudioOutBuffer& b) {
    auto* p=static_cast<int16_t*>(b.buffer);
    for(size_t i=0;i<kSamples;++i) {
      const int16_t value=sound_.Sample(double(next_++)/48000.0);
      p[2*i]=p[2*i+1]=value;
    }
    b.next=nullptr; b.data_offset=0; b.data_size=kBytes;
    audoutAppendAudioOutBuffer(&b);
  }
public:
  void Open() {
    if(!REXCVAR_GET(fotlabs_intro_audio)||REXCVAR_GET(audio_mute)) return;
    if(R_FAILED(audoutInitialize())) return;
    service_=true;
    for(auto& b:buffers_) {
      b.buffer=std::aligned_alloc(0x1000,(kBytes+0xfff)&~size_t(0xfff));
      if(!b.buffer) return;
      b.buffer_size=(kBytes+0xfff)&~size_t(0xfff);
    }
    // The first buffers are ready before starting audio, so playback begins at
    // the same point as the visual clock without waiting for an empty device.
    for(auto& b:buffers_) Queue(b);
    open_=R_SUCCEEDED(audoutStartAudioOut());
  }
  void Pump() {
    if(!open_) return;
    AudioOutBuffer* b=nullptr; u32 count=0;
    while(R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&b,&count)) && count && b) {
      AudioOutBuffer* next=b->next;
      Queue(*b);
      while(next) { b=next; next=b->next; Queue(*b); }
    }
  }
  ~Audio() {
    if(service_) {
      if(open_) audoutStopAudioOut();
      bool flushed=false;
      audoutFlushAudioOutBuffers(&flushed);
      audoutExit();
    }
    for(auto& b:buffers_) std::free(b.buffer);
  }
};
}

void Play() {
  if(!REXCVAR_GET(fotlabs_intro)) return;
  Framebuffer fb{};
  Result rc=framebufferCreate(&fb,nwindowGetDefault(),kWidth,kHeight,PIXEL_FORMAT_RGBA_8888,2);
  if(R_FAILED(rc)) { REXLOG_WARN("[FOTLabs] intro framebuffer unavailable ({:#x}); continuing",rc); return; }
  if(R_FAILED(framebufferMakeLinear(&fb))) { framebufferClose(&fb); return; }
  const bool hid=R_SUCCEEDED(hidInitialize());
  PadState pad{};
  if(hid) { padConfigureInput(1,HidNpadStyleSet_NpadStandard); padInitializeAny(&pad); }
  const char* ending="complete";
  {
    Renderer renderer;
    Audio audio;
    audio.Open();
    const u64 start=armGetSystemTick();
    for(;;) {
      if(!appletMainLoop()) { ending="closing"; break; }
      const double t=double(armTicksToNs(armGetSystemTick()-start))/1e9;
      if(t>=kDuration) break;
      if(hid) {
        padUpdate(&pad);
        const u64 skip=HidNpadButton_A|HidNpadButton_B|HidNpadButton_Plus|HidNpadButton_Minus;
        if(t>.35 && (padGetButtonsDown(&pad)&skip)) { ending="skipped"; break; }
      }
      audio.Pump();
      if(appletGetFocusState()!=AppletFocusState_InFocus) { ending="lost focus"; break; }
      u32 stride=0;
      auto* pixels=static_cast<uint32_t*>(framebufferBegin(&fb,&stride));
      renderer.Draw(pixels,stride/sizeof(uint32_t),t);
      framebufferEnd(&fb);
      // Wall-clock animation, capped at 30 fps without changing any clocks.
      const double target=(std::floor(t*30)+1)/30;
      const double now=double(armTicksToNs(armGetSystemTick()-start))/1e9;
      if(target>now) svcSleepThread(s64((target-now)*1e9));
    }
  }  // Audio stops and its buffers, artwork and scratch memory are released.
  u32 stride=0;
  auto* pixels=static_cast<uint8_t*>(framebufferBegin(&fb,&stride));
  for(int y=0;y<kHeight;++y) std::fill_n(reinterpret_cast<uint32_t*>(pixels+size_t(y)*stride),kWidth,0xff000000u);
  framebufferEnd(&fb);
  framebufferClose(&fb);
  if(hid) hidExit();
  REXLOG_INFO("[FOTLabs] adventure intro {}; display/audio released before game setup",ending);
}
}
#else
namespace fotlabs::intro { void Play() {} }
#endif
