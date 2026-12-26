// Host test of Passthrough.inc's plain C++ part: which pipelines are the compose draw and the room's, and the alpha row's sums.
#include "../Passthrough.inc"
#include <cstdio>
#include <vector>
static int failed=0;
#define CHECK(x) do {if(!(x)){printf("FAILED %s:%d %s\n",__FILE__,__LINE__,#x);failed++;}} while(0)
int main() {
 const CamBlend under={true,9,1,0,9,1,0},over={true,1,5,0,1,5,0},off={false,1,0,0,1,0,0};
 CHECK(camKind("fsCompose","fullScreen2Vert",under,1)==kCamCompose);
 CHECK(camKind("fsCompose","fullScreen2Vert",under,4)==kCamCompose);
 CHECK(!camKind("fsCompose","fullScreen2Vert",over,1));          // the same functions put over the frame are not the room's composition
 CHECK(!camKind("fsCompose","fullScreen2Vert",off,1));
 CHECK(!camKind("fsCompose","fullScreenVert",under,1));
 CHECK(!camKind("fsComposeX","fullScreen2Vert",under,1));
 for(int i=0;i<6;i++){CamBlend b=under;unsigned *f[6]={&b.rgbSource,&b.rgbDestination,&b.rgbOperation,&b.alphaSource,&b.alphaDestination,&b.alphaOperation};*f[i]=3;CHECK(!camUnder(b));}
 CHECK(camKind("fsUnlit","vsUnlit",off,1)==kCamRoom);
 CHECK(!camKind("fsUnlit","vsUnlit",off,4));                     // visionOS's own scene is multisampled
 CHECK(!camKind("fsUnlit","vsUnlit",over,1));
 CHECK(!camKind("fsRealityPbr","vsRealityPbr",off,1));
 CHECK(!camKind(nullptr,"vsUnlit",off,1) && !camKind("fsUnlit",nullptr,off,1));
 CHECK(camSrgb(0)==0 && camSrgb(255)==255 && camSrgb(128)==188);
 // 48 points a row of 1920: opaque white, clear, half black (a shadow), half white premultiplied in linear light, and colour with no alpha
 const uint8_t kinds[5][4]={{255,255,255,255},{0,0,0,0},{0,0,0,128},{188,188,188,128},{40,40,40,0}};
 for(int k=0;k<5;k++) {
  std::vector<uint8_t> row(1920*4);
  for(size_t x=0;x<1920;x++)for(int c=0;c<4;c++)row[x*4+c]=kinds[k][c];
  CamAlpha sum;
  camAlphaRow(sum,row.data(),1920,1920/48);
  CHECK(sum.points==48);
  CHECK(sum.opaque==(k==0?48u:0u) && sum.clear==(k==1 || k==4?48u:0u) && sum.between==(k==2 || k==3?48u:0u));
  CHECK(sum.over==(k==4?48u:0u));
 }
 CamAlpha none;
 camAlphaRow(none,nullptr,1920,0);
 CHECK(none.points==0);
 std::atomic<double> next{0};
 CHECK(camDue(next,100,10) && !camDue(next,105,10) && camDue(next,110,10));
 if(!failed)printf("passthrough_test: ok\n");
 return failed!=0;
}
