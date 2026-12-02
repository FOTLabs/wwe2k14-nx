// Original FOTLabs motion identity. The same renderer drives the Switch and the
// offline preview: evergreen ridges, contour lines, a brass compass and dust.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include "fotlabs_intro_art.h"

namespace fotlabs::intro {
inline constexpr int kWidth = 1280, kHeight = 720;
inline constexpr double kDuration = 5.2;
inline constexpr float kPi = 3.14159265358979323846f;
inline float Ease(float a, float b, float t) {
  const float x = std::clamp((t-a)/(b-a), 0.0f, 1.0f);
  return x*x*(3.0f-2.0f*x);
}
inline uint32_t Colour(int r, int g, int b) {
  return 0xff000000u | uint32_t(r) | uint32_t(g)<<8 | uint32_t(b)<<16;
}
inline constexpr uint32_t kGold = 0xff8ebfdfu, kPale = 0xffc7e4f2u;

struct Mask {
  int w, h;
  std::vector<uint8_t> pixels;
  template<size_t N> Mask(int width, int height, const uint8_t (&runs)[N]) : w(width), h(height) {
    pixels.reserve(size_t(w)*h);
    for (size_t i=0; i+1<N; i+=2) pixels.insert(pixels.end(), runs[i], runs[i+1]);
  }
};

class Renderer {
  std::vector<uint32_t> background_;
  Mask title_{art::kTitleWidth, art::kTitleHeight, art::kTitleRle};
  Mask subtitle_{art::kSubtitleWidth, art::kSubtitleHeight, art::kSubtitleRle};
  Mask url_{art::kUrlWidth, art::kUrlHeight, art::kUrlRle};
  Mask north_{art::kNorthWidth, art::kNorthHeight, art::kNorthRle};
  Mask notice_{art::kNoticeWidth, art::kNoticeHeight, art::kNoticeRle};
  Mask credit_{art::kCreditWidth, art::kCreditHeight, art::kCreditRle};
  uint32_t* pixels_ = nullptr;
  size_t pitch_ = 0;
  float fade_ = 1;

  void Pixel(int x, int y, uint32_t c, float alpha) {
    if (x<0 || x>=kWidth || y<0 || y>=kHeight) return;
    const int a = std::clamp(int(alpha*fade_*255), 0, 255);
    if (!a) return;
    uint32_t& d = pixels_[size_t(y)*pitch_+x];
    const int r = ((c&255)*a+(d&255)*(255-a))/255;
    const int g = (((c>>8)&255)*a+((d>>8)&255)*(255-a))/255;
    const int b = (((c>>16)&255)*a+((d>>16)&255)*(255-a))/255;
    d = Colour(r,g,b);
  }
  void Line(float ax, float ay, float bx, float by, uint32_t c, float alpha) {
    const int steps = std::max(1, int(std::ceil(std::max(std::abs(bx-ax),std::abs(by-ay)))));
    for (int i=0; i<=steps; ++i) {
      const float f=float(i)/steps, x=ax+(bx-ax)*f, y=ay+(by-ay)*f;
      const int ix=int(std::floor(x)), iy=int(std::floor(y));
      const float fx=x-ix, fy=y-iy;
      Pixel(ix,iy,c,alpha*(1-fx)*(1-fy)); Pixel(ix+1,iy,c,alpha*fx*(1-fy));
      Pixel(ix,iy+1,c,alpha*(1-fx)*fy); Pixel(ix+1,iy+1,c,alpha*fx*fy);
    }
  }
  void Circle(float cx, float cy, float radius, float begin, float end, uint32_t c, float alpha) {
    const int n=std::max(1,int((end-begin)*radius/3));
    float x=cx+std::cos(begin)*radius, y=cy+std::sin(begin)*radius;
    for (int i=1;i<=n;++i) {
      const float angle=begin+(end-begin)*i/n;
      const float nx=cx+std::cos(angle)*radius, ny=cy+std::sin(angle)*radius;
      Line(x,y,nx,ny,c,alpha); x=nx; y=ny;
    }
  }
  void Triangle(float ax,float ay,float bx,float by,float cx,float cy,uint32_t c,float alpha) {
    const float area=(bx-ax)*(cy-ay)-(by-ay)*(cx-ax);
    if (std::abs(area)<0.01f) return;
    const int y0=std::max(0,int(std::floor(std::min({ay,by,cy}))));
    const int y1=std::min(kHeight-1,int(std::ceil(std::max({ay,by,cy}))));
    for(int y=y0;y<=y1;++y) {
      float intersections[3]; int n=0;
      auto edge=[&](float x0,float yy0,float x1,float yy1) {
        if ((y>=yy0 && y<yy1)||(y>=yy1 && y<yy0))
          intersections[n++]=x0+(y-yy0)*(x1-x0)/(yy1-yy0);
      };
      edge(ax,ay,bx,by); edge(bx,by,cx,cy); edge(cx,cy,ax,ay);
      if(n<2) continue;
      const int left=std::max(0,int(std::ceil(std::min(intersections[0],intersections[1]))));
      const int right=std::min(kWidth-1,int(std::floor(std::max(intersections[0],intersections[1]))));
      for(int x=left;x<=right;++x) Pixel(x,y,c,alpha);
    }
  }
  void Text(const Mask& m, float y, float alpha, bool gold=true, float reveal=1, float sweep=-1000) {
    const int ox=(kWidth-m.w)/2, oy=int(y);
    for(int row=0;row<m.h;++row) for(int x=0;x<m.w;++x) {
      const uint8_t coverage=m.pixels[size_t(row)*m.w+x];
      if(!coverage) continue;
      const float edge=std::clamp((reveal*(m.w+90)-x)/65.0f,0.0f,1.0f);
      const float light=std::max(0.0f,1-std::abs(float(ox+x)-sweep)/95.0f);
      const uint32_t col=gold ? Colour(220+int(light*26),191+int(light*43)-row*18/m.h,143+int(light*60)-row*22/m.h)
                              : Colour(167,184,163);
      Pixel(ox+x,oy+row,col,alpha*edge*coverage/255.0f);
    }
  }
  void Ridge(int layer,float drift,float rise,float alpha) {
    constexpr float heights[3][17] = {
      {382,350,373,290,339,230,348,317,353,264,322,358,276,335,243,347,388},
      {438,410,451,384,447,349,438,391,452,364,444,409,343,414,378,449,416},
      {509,480,522,475,539,492,546,515,551,480,523,464,511,470,531,498,516}
    };
    const uint32_t colours[]={Colour(48,64,51),Colour(29,46,37),Colour(16,32,27)};
    for(int x=0;x<kWidth;++x) {
      const float f=std::clamp((x+drift)/80.0f,0.0f,15.999f);
      const int i=int(f);
      const int y0=int(heights[layer][i]+(heights[layer][i+1]-heights[layer][i])*(f-i)+rise);
      for(int y=std::max(y0,0);y<kHeight;++y) Pixel(x,y,colours[layer],alpha);
    }
  }
  void Pine(float x,float ground,float height,float alpha) {
    const uint32_t c=Colour(9,24,21);
    Line(x,ground-height,x,ground,c,alpha);
    for(int i=0;i<5;++i) {
      const float top=ground-height+height*0.14f*i;
      const float half=height*(0.08f+0.027f*i);
      Triangle(x,top,x-half,top+height*0.37f,x+half,top+height*0.37f,c,alpha);
    }
  }

public:
  Renderer() : background_(size_t(kWidth)*kHeight) {
    uint32_t random=0x46f07ab5;
    for(int y=0;y<kHeight;++y) for(int x=0;x<kWidth;++x) {
      random=random*1664525u+1013904223u;
      const float nx=(x-640)/790.0f, ny=(y-285)/590.0f;
      const float glow=std::max(0.0f,1-nx*nx-ny*ny);
      const int grain=int(random>>29)-3;
      background_[size_t(y)*kWidth+x]=Colour(
        std::clamp(10+int(26*glow)+grain,0,255),
        std::clamp(18+int(28*glow)+grain,0,255),
        std::clamp(17+int(15*glow)+grain,0,255));
    }
  }

  void Draw(uint32_t* pixels,size_t pitch,double seconds) {
    pixels_=pixels; pitch_=pitch;
    const float t=float(seconds);
    fade_=Ease(0,0.55f,t)*(1-Ease(4.6f,float(kDuration),t));
    for(int y=0;y<kHeight;++y) {
      uint32_t* row=pixels+size_t(y)*pitch;
      for(int x=0;x<kWidth;++x) {
        const uint32_t c=background_[size_t(y)*kWidth+x];
        row[x]=Colour(int((c&255)*fade_),int(((c>>8)&255)*fade_),int(((c>>16)&255)*fade_));
      }
    }
    const float chart=Ease(0.15f,1.9f,t);
    for(int ring=0;ring<18;++ring) {
      const float radius=110+ring*31.0f;
      float lastx=0,lasty=0;
      const int count=int(145*chart);
      for(int i=0;i<=count;++i) {
        const float a=i*(2*kPi/145);
        const float r=radius+15*std::sin(a*3+ring*.27f)+8*std::cos(a*7+ring*.15f);
        const float x=665+std::cos(a)*r*1.65f+t*1.7f, y=270+std::sin(a)*r*.76f;
        if(i) Line(lastx,lasty,x,y,kGold,.105f);
        lastx=x; lasty=y;
      }
    }
    const float land=Ease(0.12f,1.3f,t);
    Ridge(0,t*1.2f,14*(1-land),land*.7f);
    Ridge(1,t*2.1f,20*(1-land),land*.85f);
    Ridge(2,t*3.4f,28*(1-land),land);
    Pine(45-t*2,640,225,land*.9f); Pine(122-t*2,656,148,land*.9f);
    Pine(1200+t*2,645,220,land*.9f); Pine(1130+t*2,665,136,land*.9f);

    const float etch=Ease(.45f,1.9f,t), alpha=Ease(.45f,1.2f,t);
    const float cx=640,cy=254;
    Circle(cx,cy,125,-kPi/2,-kPi/2+2*kPi*etch,kGold,.65f*alpha);
    Circle(cx,cy,133,kPi/2,kPi/2+2*kPi*etch,kGold,.20f*alpha);
    Circle(cx,cy,99,-kPi/2,-kPi/2+2*kPi*etch,kGold,.18f*alpha);
    for(int tick=0;tick<int(60*etch);++tick) {
      const float a=tick*kPi/30-kPi/2, r=tick%5 ? 120.0f : 115.0f;
      Line(cx+std::cos(a)*r,cy+std::sin(a)*r,cx+std::cos(a)*125,cy+std::sin(a)*125,kGold,(tick%5?.35f:.7f)*alpha);
    }
    const float turn=(1-Ease(.7f,2.25f,t))*.85f;
    for(int point=0;point<8;++point) {
      const float a=point*kPi/4-kPi/2+turn, size=point%2 ? 54.0f : 86.0f;
      const float px=cx+std::cos(a)*size, py=cy+std::sin(a)*size;
      const float sx=std::cos(a+kPi/2)*10,sy=std::sin(a+kPi/2)*10;
      Triangle(cx,cy,px,py,cx+sx,cy+sy,kGold,.57f*alpha);
      Triangle(cx,cy,px,py,cx-sx,cy-sy,kGold,.19f*alpha);
    }
    Circle(cx,cy,6,0,2*kPi,kPale,.9f*alpha);
    Text(north_,96,alpha*.8f);

    // Route points light in sequence, approaching the compass from the west.
    constexpr float route[][2]={{182,403},{238,367},{299,383},{355,336},{410,352},{469,300}};
    const float route_reveal=Ease(.3f,1.65f,t)*5;
    for(int i=0;i<5;++i) if(route_reveal>i) {
      const float f=std::min(1.0f,route_reveal-i);
      const float x=route[i][0]+(route[i+1][0]-route[i][0])*f;
      const float y=route[i][1]+(route[i+1][1]-route[i][1])*f;
      Line(route[i][0],route[i][1],x,y,kGold,.35f);
      Circle(route[i][0],route[i][1],2,0,2*kPi,kGold,.65f);
    }
    const float title=Ease(1.15f,2.15f,t);
    const float sweep=-200+Ease(2.2f,3.5f,t)*1700;
    Text(title_,365+12*(1-title),title,true,Ease(1.15f,2.1f,t),sweep);
    const float caption=Ease(2.05f,2.8f,t);
    Line(500,490,500+280*caption,490,kGold,.35f*caption);
    Text(subtitle_,516,caption*.85f);
    Text(credit_,53,Ease(.45f,1.2f,t)*.85f);
    Text(notice_,576,Ease(.55f,1.25f,t)*.95f);
    Text(url_,643,Ease(2.6f,3.2f,t)*.8f,false);
    // Deterministic drifting pollen. No allocations, simulation threads or RNG
    // state survives the intro.
    for(int i=0;i<62;++i) {
      const float x=std::fmod(i*173.7f+23*std::sin(float(i))+t*(3+i%5),1280.0f);
      const float y=std::fmod(i*79.3f+720-t*(5+i%7),720.0f);
      const float pulse=.35f+.2f*std::sin(t*1.4f+i);
      Pixel(int(x),int(y),kPale,pulse*Ease(.5f,1.5f,t));
      if(i%3==0) Pixel(int(x)+1,int(y),kGold,pulse*.3f);
    }
  }
};

// Original ambient sting: a low wind bed and three soft, bell-like harmonics.
// Used identically by the Switch and the preview; no external recording.
class Sound {
  uint32_t noise_=0x46f07ab5;
  float wind_=0;
public:
  int16_t Sample(double t) {
    noise_=noise_*1664525u+1013904223u;
    wind_=.985f*wind_+.015f*(float(int32_t(noise_))/2147483648.0f);
    const double envelope=Ease(0,.7f,float(t))*(1-Ease(4.1f,float(kDuration),float(t)));
    double value=wind_*.09;
    value+=std::sin(t*2*kPi*73.416)*.018;
    constexpr double notes[]={293.665,440.0,587.33};
    for(int i=0;i<3;++i) {
      const double age=t-(1.05+i*.20);
      if(age>0) value+=std::sin(age*2*kPi*notes[i])*std::exp(-age*1.4)*
          (1-std::exp(-age*32))*.055;
    }
    return int16_t(std::clamp(value*envelope,-.5,.5)*32767);
  }
};
}  // namespace fotlabs::intro
