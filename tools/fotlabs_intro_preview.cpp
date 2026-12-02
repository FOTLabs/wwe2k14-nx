#include "../app/src/intro/fotlabs_intro_render.h"
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <io.h>

int main(int argc, char** argv) {
  using namespace fotlabs::intro;
  _setmode(_fileno(stdout), _O_BINARY);
  if(argc>1 && std::strcmp(argv[1],"audio")==0) {
    Sound sound;
    for(int i=0;i<int(kDuration*48000);++i) {
      int16_t sample=sound.Sample(double(i)/48000);
      std::fwrite(&sample,sizeof(sample),1,stdout);
    }
    return 0;
  }
  Renderer renderer;
  // Guard each row as well as both ends to catch framebuffer overruns.
  constexpr size_t pitch=kWidth+16;
  std::vector<uint32_t> pixels(pitch*(kHeight+2),0xdeadbeefu);
  const bool still=argc>1;
  for(int i=0;i<(still?1:int(kDuration*30));++i) {
    renderer.Draw(pixels.data()+pitch,pitch,still?std::atof(argv[1]):double(i)/30);
    for(int y=0;y<kHeight;++y) {
      auto* row=pixels.data()+pitch*(y+1);
      for(int x=kWidth;x<int(pitch);++x) if(row[x]!=0xdeadbeefu) return 2;
      std::fwrite(row,sizeof(uint32_t),kWidth,stdout);
    }
    for(size_t x=0;x<pitch;++x)
      if(pixels[x]!=0xdeadbeefu || pixels[pitch*(kHeight+1)+x]!=0xdeadbeefu) return 3;
  }
  return std::ferror(stdout)?1:0;
}
