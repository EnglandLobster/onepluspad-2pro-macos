// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GopScale.h"
#include <vector>
#include <cassert>
#include <cstdio>
#include <cmath>
#include <random>
using namespace gopcompose;
static uint32_t blend(uint32_t a,uint32_t b,unsigned w){uint32_t p=0xff000000;for(unsigned k=0;k<24;k+=8)p|=((((a>>k)&255)*(256-w)+((b>>k)&255)*w+128)/256)<<k;return p;}
static gopscale::Axis ref(int d,int origin,int span,int s,int n){long double pos=((static_cast<long double>(d)-origin+.5L)*n/span-.5L);if(pos<=0)return{unsigned(s),unsigned(s),0};if(pos>=n-1)return{unsigned(s+n-1),unsigned(s+n-1),0};int lo=int(floorl(pos));return{unsigned(s+lo),unsigned(s+lo+1),unsigned(floorl((pos-lo)*256))};}
int main(){
 std::mt19937 rng(42);Tables tables;tables.init();
 for(int i=0;i<10000;i++){uint32_t a=rng(),b=rng();unsigned w=rng()%257;assert(gopscale::lerp(a,b,w)==blend(a,b,w));}
 for(auto wh:std::vector<std::pair<int,int>>{{1,1},{2,2},{7,13},{23,17},{1696,1200},{3840,2716}}){
  int sw=wh.first,sh=wh.second,dw=sw<100?31:3392,dh=sw<100?29:2400;
  std::vector<uint32_t>pixels(sw*sh),out(dw+2,0xdeadbeef),cache(sw*2);for(auto &p:pixels)p=rng()|0xff000000;
  std::vector<uint8_t>raw(sw*8);std::vector<gopscale::Axis>map(dw);RowSource s{(uint8_t*)pixels.data(),uint64_t(sw*4),unsigned(sw),unsigned(sh),kFormatBGRA};
  auto g=gopscale::resolve({},sw,sh,dw,dh);assert(gopscale::identity(g,sw,sh,dw,dh)==(sw==dw&&sh==dh));
  for(int x=0;x<dw;x++){map[x]=gopscale::axis(x,0,dw,0,sw);auto q=ref(x,0,dw,0,sw);assert(map[x].lo==q.lo&&map[x].hi==q.hi&&abs(int(map[x].weight)-int(q.weight))<=1);}
  gopscale::Rows rows{cache.data(),cache.data()+sw,-1,-1};
  for(int y=0;y<dh;y++){
   gopscale::row(out.data()+1,raw.data(),y,0,dw,s,g,map.data(),rows,tables);assert(out.front()==0xdeadbeef&&out.back()==0xdeadbeef);
   auto yy=gopscale::axis(y,0,dh,0,sh);
   for(int x=0;x<dw;x++){auto xx=map[x];uint32_t a=blend(pixels[yy.lo*sw+xx.lo],pixels[yy.lo*sw+xx.hi],xx.weight),b=blend(pixels[yy.hi*sw+xx.lo],pixels[yy.hi*sw+xx.hi],xx.weight);assert(out[x+1]==blend(a,b,yy.weight));}
  }
 }
 Pipeline p;SwapLayers s;s.mask=1;s.surface[0]=(void*)1;s.geometry={{1,2,3,4},{5,6,7,8}};LayerChange c;auto j=p.swapJob(s,true,8,true,&c);assert(j.geometry.source==s.geometry.source&&j.geometry.destination==s.geometry.destination);Job r;assert(p.forcedRefreshJob(&r)&&r.geometry.source==s.geometry.source);
 uint32_t pixel=0xffa1b2c3;RowSource one{(uint8_t*)&pixel,4,1,1,kFormatBGRA};BaseGeometry g{{0,0,1,1},{2,1,3,2}};uint32_t rowsmem[2],line[8];uint8_t raw[8];gopscale::Axis xm[8];for(int x=2;x<5;x++)xm[x]=gopscale::axis(x,2,3,0,1);gopscale::Rows rows{rowsmem,rowsmem+1,-1,-1};
 for(int y=0;y<4;y++){gopscale::row(line,raw,y,0,8,one,g,xm,rows,tables);for(int x=0;x<8;x++)assert(line[x]==((y>=1&&y<3&&x>=2&&x<5)?pixel:kBlack));}
 puts("scaling: native/HiDPI sizes, bilinear channels, clipping, singleton rows, cache bounds and queued geometry passed");
}
