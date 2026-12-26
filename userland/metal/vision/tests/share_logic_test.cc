// Host test of ShareLogic.inc: when a shared texture's copy is due (dirty again after the GPU's completion), the prune of dead
// entries, and the head pose counts and rows.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "../ShareLogic.inc"
#define CHECK(x) do{if(!(x)){fprintf(stderr,"share_logic_test: line %d: %s\n",__LINE__,#x);exit(1);}}while(0)

int main() {
 // A GPU write: marked at encode, copied before the GPU wrote, marked again at completion, so copied once more.
 ShareClock c;
 CHECK(!shareDue(c,100.0));
 shareMark(c,100.0);
 CHECK(!shareDue(c,100.1));
 CHECK(shareDue(c,100.2));
 shareTake(c,100.2);
 CHECK(!shareDue(c,105.0));
 shareMark(c,100.5);                 // completion
 CHECK(!shareDue(c,101.0));          // at most one copy a second
 CHECK(shareDue(c,101.2));
 shareTake(c,101.2);
 CHECK(!shareDue(c,110.0));
 // A completion that arrives while the copy runs (after the take) stays dirty.
 shareMark(c,110.0);shareTake(c,110.2);shareMark(c,110.21);
 CHECK(c.dirty && shareDue(c,111.3));
 // Writes without a pause: due after 2 s.
 shareTake(c,120.0);
 for(int i=0;i<=20;i++)shareMark(c,121.0+i*0.1);
 CHECK(c.firstDirty==121.0);
 CHECK(shareDue(c,123.05));          // 50 ms after the last write, but dirty for over 2 s

 std::vector<int> table={1,-2,3,-4,-5,6},dead={-9};
 CHECK(sharePrune(table,[](int v){return v>0;},dead)==3);
 CHECK(table==(std::vector<int>{1,3,6}));
 CHECK(dead==(std::vector<int>{-9,-2,-4,-5}));
 CHECK(sharePrune(table,[](int v){return v>0;},dead)==0 && table.size()==3);
 std::vector<int> none;
 CHECK(sharePrune(none,[](int){return false;},dead)==0);

 // Head pose counts, with 1 tick = 1 us (msPerTick 0.001).
 const double ms=0.001;const float ahead[4]={0,0,0,1},turned[4]={0,1,0,0};
 HmdStats s;HmdClock k;k.lastRow=100.0;char rows[3][64];
 CHECK(!hmdRowDue(k,s,200.0,1,ms));                      // nothing counted
 hmdEvent(s,false,turned,0,1000);                        // a call that stored no pose
 CHECK(s.calls==1 && s.poses==0 && s.q[1]==0 && s.arrived.n==0);
 CHECK(!hmdRowDue(k,s,105.0,2000,ms));
 CHECK(hmdRowDue(k,s,111.0,3000,ms));                    // 10 s: a row without a pose
 CHECK(hmdRows(hmdTake(s),ms,true,rows)==1 && !strcmp(rows[0],"hmd n1 p0 a-"));
 hmdUse(s,5000);CHECK(s.frames==1 && s.used.n==0);       // no stamp yet
 s.frames=0;
 hmdEvent(s,true,ahead,1000000,1002000);                 // 2 ms old on arrival
 hmdEvent(s,true,ahead,1010000,1016000);                 // 6 ms
 hmdUse(s,1020000);                                      // the latest stamp: 10 ms at use
 CHECK(!hmdRowDue(k,s,111.5,1500000,ms));                // under 1 s after the first pose
 CHECK(hmdRowDue(k,s,112.1,2002000,ms));                 // 1 s after it, though the last row is recent
 HmdStats row=hmdTake(s);
 CHECK(s.arrived.n==0 && s.used.n==0 && s.poses==2 && s.stamp==1010000);
 CHECK(hmdRows(row,ms,true,rows)==2);
 CHECK(!strcmp(rows[0],"hmd n3 p2 a4.0/6.0 q0,0,0,1000"));
 CHECK(!strcmp(rows[1],"hmd u10.0/10.0 f1"));
 CHECK(!hmdRowDue(k,s,130.0,3000000,ms));                // nothing since
 hmdEvent(s,true,turned,0,3000000);                      // a pose without a stamp is counted, not aged
 CHECK(s.arrived.n==0 && s.q[1]==1);
 CHECK(!hmdRowDue(k,s,120.0,4000000,ms));                // within 10 s
 CHECK(hmdRowDue(k,s,122.2,5000000,ms));
 CHECK(hmdRows(s,ms,false,rows)==2 && !strcmp(rows[0],"hmd n4 p3 a? q0,1000,0,0") && !strcmp(rows[1],"hmd u? f1"));
 // Long counts: q on its own row; no row is longer than the sender keeps.
 s.calls=s.poses=s.frames=123456789;for(int i=0;i<4;i++)s.q[i]=-1;
 s.arrived.n=1;s.arrived.sum=s.arrived.max=~0ull>>1;s.used=s.arrived;
 CHECK(hmdRows(s,ms,true,rows)==3 && !strcmp(rows[1],"hmd q-1000,-1000,-1000,-1000"));
 for(int i=0;i<3;i++)CHECK(strlen(rows[i])<=46);
 HmdAge late;hmdAge(late,200,100);CHECK(late.n==1 && late.max==0);   // a stamp ahead of the clock
 // kit 55: marks of the watched pipelines.
 CHECK(k55Kind("fsFragmentQuery","vsOcclusionQuery",false)==kK55Occ);
 CHECK(k55Kind(nullptr,"vsOcclusionQuery",false)==kK55Occ);
 CHECK(k55Kind("fsOcclusion","vsOcclusion",false)==0);
 CHECK(k55Kind("fsCompose","fullScreen2Vert",true)==0);
 CHECK(k55Kind(nullptr,nullptr,false)==0);
 {const char *n[10]={"ark_base_Fragment","ark_skydomeAnimated_Fragment","ark_vegetationAnimated_Fragment","ark_vegetationCard_Fragment","ark_treeAnimated_Fragment",
                     "ark_waterBlend_Fragment","ark_waterPlane_Fragment","ark_rain_Fragment","ark_skyBoxBlur_Fragment","ark_wireframe_Fragment"};
  for(unsigned i=0;i<10;i++)CHECK(k55Kind(n[i],"v",true)==(i+1)<<kK55ArkShift);}
 CHECK(k55Kind("fsCALayer","vsCALayer",true)==((1u<<kK55IcoShift)|kK55Blend));
 CHECK(k55Kind("fsCustomCALayer","v",false)==2u<<kK55IcoShift);
 CHECK(k55Kind("fsRealityPbr","vsRealityPbr",false)==3u<<kK55IcoShift);
 CHECK(k55Kind("fsUnlit","vsUnlit",false)==4u<<kK55IcoShift);
 CHECK(!strcmp(k55IcoName(2),"CustomCALayer") && !strcmp(k55ArkName(10),"oth"));
 // The ark rows: names that have drawn, the total last, split at 44 characters.
 {uint64_t now[11]={0};char out[6][48];
  CHECK(k55ArkRows(now,0,2210,3,out)==1 && !strcmp(out[0],"ark t3 tot2210"));
  now[1]=12;now[3]=40;
  CHECK(k55ArkRows(now,(1u<<1)|(1u<<2)|(1u<<3),2210,3,out)==1 && !strcmp(out[0],"ark t3 base12 sky0 vegA40 tot2210"));
  for(int i=1;i<=10;i++)now[i]=9999999;
  const int n=k55ArkRows(now,0x7feu,99999999,180,out);
  CHECK(n>1 && n<=6);
  for(int i=0;i<n;i++)CHECK(strlen(out[i])<=44 && !strncmp(out[i],"ark t180 ",9));
  CHECK(strstr(out[n-1],"tot99999999"));}
 // Result bytes and texels.
 {const uint8_t z[8]={0},black[4]={0,0,0,255},red[4]={0,0,255,255},some[8]={0,0,0,1,0,0,0,0};
  CHECK(k55NonZero(z,8)==0 && k55NonZero(some,8)==1);
  CHECK(k55Texel(z,4,true)=='0' && k55Texel(black,4,true)=='k' && k55Texel(black,4,false)=='x' && k55Texel(red,4,true)=='x' && k55Texel(some,8,false)=='x');}
 CHECK(k55Shape(2,256,256,1)==1 && k55Shape(3,1024,1024,1)==1 && k55Shape(2,136,352,1)==2);
 CHECK(k55Shape(2,32,32,1)==0 && k55Shape(2,1920,1080,1)==0 && k55Shape(5,256,256,1)==0 && k55Shape(2,256,256,4)==0);
 // CoreRE's read of the culling byte: the two instructions as the 24N120 cache has them, and near misses.
 CHECK(k55ReadsByte(0xb00c0c08u,0x1d3ed4378ull,0x39420115u,0x1ec055080ull));
 CHECK(!k55ReadsByte(0xb00c0c08u,0x1d3ed4378ull,0x39420115u,0x1ec055081ull));
 CHECK(!k55ReadsByte(0xb00c0c08u,0x1d3ed4378ull,0x39420114u,0x1ec055080ull));
 CHECK(!k55ReadsByte(0xb00c0c08u,0x1d3ee4378ull,0x39420115u,0x1ec055080ull));
 CHECK(!k55ReadsByte(0xd503237fu,0x1d3ed4378ull,0x39420115u,0x1ec055080ull));
 // asoft-occl=2: drawn, then stopped: fires once, at the second whole quiet window when a sample row went out in the quiet.
 {K55Auto a;CHECK(!k55AutoWindow(a,40,900,true));CHECK(!k55AutoWindow(a,0,900,true));CHECK(k55AutoWindow(a,0,900,false));
  for(int i=0;i<8;i++)CHECK(!k55AutoWindow(a,0,900,true));
  CHECK(!k55AutoWindow(a,40,900,true));CHECK(!k55AutoWindow(a,0,900,true));CHECK(!k55AutoWindow(a,0,900,true));}
 // Without a sample row: 30 s after the two windows; a row sent while ark_* still drew does not count.
 {K55Auto a;CHECK(!k55AutoWindow(a,40,900,true));
  for(int i=0;i<4;i++)CHECK(!k55AutoWindow(a,0,900,false));
  CHECK(k55AutoWindow(a,0,900,false));}
 // Never drawn: never.
 {K55Auto a;for(int i=0;i<20;i++)CHECK(!k55AutoWindow(a,0,900,true));}
 // A pause of one window: not, and the count starts again.
 {K55Auto a;CHECK(!k55AutoWindow(a,40,900,false));
  for(int i=0;i<6;i++){CHECK(!k55AutoWindow(a,0,900,true));CHECK(!k55AutoWindow(a,7,900,true));}
  CHECK(!k55AutoWindow(a,0,900,false));CHECK(k55AutoWindow(a,0,900,true));}
 // Nothing drawn at all (total 0): not, and it breaks the run of quiet windows.
 {K55Auto a;CHECK(!k55AutoWindow(a,40,900,false));
  for(int i=0;i<20;i++)CHECK(!k55AutoWindow(a,0,0,true));
  CHECK(!k55AutoWindow(a,0,900,true));CHECK(!k55AutoWindow(a,0,0,true));CHECK(!k55AutoWindow(a,0,900,true));CHECK(k55AutoWindow(a,0,900,true));}
 // kit 56: totals are said when they change, and nothing is said of nothing.
 {uint64_t last[2]={0,0};const uint64_t zero[2]={0,0},one[2]={0,5},two[2]={1,5};
  CHECK(!k56Changed(last,zero,2));CHECK(k56Changed(last,one,2));CHECK(!k56Changed(last,one,2));CHECK(k56Changed(last,two,2));}
 // occ / ark rows: none before an ark draw; one when they appear, then one a minute; nothing 5 minutes after the last.
 {K56Arks a;
  for(unsigned w=1;w<13;w++){const K56Window r=k56ArkWindow(a,w,false,false,false);CHECK(!r.live && !r.print);}
  K56Window r=k56ArkWindow(a,13,true,false,false);CHECK(r.live && r.print);
  r=k56ArkWindow(a,14,true,false,false);CHECK(r.live && !r.print);
  r=k56ArkWindow(a,18,true,false,false);CHECK(r.live && r.print);
  int printed=0;for(unsigned w=19;w<200;w++)if(k56ArkWindow(a,w,false,false,false).print)printed++;
  CHECK(printed==4);                       // windows 24, 30, 36, 42 (the last ark window was 18)
  r=k56ArkWindow(a,200,false,false,false);CHECK(!r.live && !r.print);
  r=k56ArkWindow(a,201,true,false,false);CHECK(r.live && r.print);}
 // waiting (asoft-occl=2) prints every window while live; the census prints every window from the start.
 {K56Arks a;k56ArkWindow(a,1,true,false,false);CHECK(k56ArkWindow(a,2,false,true,false).print);CHECK(k56ArkWindow(a,3,false,true,false).print);}
 {K56Arks a;const K56Window r=k56ArkWindow(a,1,false,false,true);CHECK(r.live && r.print);}
 // the kit row
 {char rows[4][48];CHECK(k56KitRows(nullptr,0,rows)==1 && !strcmp(rows[0],"kit 68 plain"));
  const char *w[]={"census","icorow","occl=0","share=0","pnull=0","mipfix=0","dcload=0","hmdrow=0","hmdadd=0"};
  const int n=k56KitRows(w,9,rows);CHECK(n>1 && n<=4);
  for(int i=0;i<n;i++)CHECK(strlen(rows[i])<=44 && !strncmp(rows[i],"kit 68 ",7));
  CHECK(strstr(rows[0],"census") && strstr(rows[n-1],"hmdadd=0"));}
 // a refused pipeline's reason rows (kit 60; kit 64: over two rows)
 {char rows[2][47],name[17],head[47];
  CHECK(k62Reason("bt no ","render pipeline: the translator made no pipeline of vsBreakthroughMeshDraw, fsBreakthroughMeshDrawBreakersProgrammableBlending: unsupported: Imageblocks: FragmentData; needs NotImplemented at metadata of entry fsX | frag fsX linked 0+0",rows)==1);
  CHECK(!strcmp(rows[0],"bt no FragmentData"));
  k61Short("fsBreakthroughMeshDrawBreakeesProgrammableBlending",name);CHECK(!strcmp(name,"MeshDrawBreakees"));
  k61Short("fsSFBStencilBreakthrough",name);CHECK(!strcmp(name,"fsSFBStencil"));
  // the phone's refusal of kit 61 (`invalid des~hError }`), whole
  snprintf(head,sizeof head,"bt no %s s%u ","MeshDrawBreakers",4u);
  CHECK(k62Reason(head,"render pipeline: invalid descriptor: ColorAttachment { index: 0, metal: NilWithError }",rows)==2);
  CHECK(!strcmp(rows[0],"bt no MeshDrawBreakers s4 desc ColorAttachment") && !strcmp(rows[1],"bt no MeshDrawBreakers s4 + 0 NilWithError"));
  CHECK(k62Reason("bt no ","vkCreateGraphicsPipelines failed: An unknown error has occurred, due to an implementation or application bug",rows)==2);
  CHECK(strlen(rows[0])==46 && strlen(rows[1])<=46 && !strncmp(rows[1],"bt no +",7) && strstr(rows[1],"application bug"));
  CHECK(k62Reason("pn why ","",rows)==1 && !strcmp(rows[0],"pn why no text"));
  char row[47];k62State("MeshDrawBreakees",4,115,15,25,252,253,row);
  CHECK(!strcmp(row,"bt at MeshDrawBreakees s4 c115/f d25 z252 t253"));}
 // kit 64: a refusal stops the chain of its own samples and color format only
 {K62Broken b;CHECK(!b.has(k62Key(1,25)));b.add(k62Key(4,115));b.add(k62Key(4,115));
  CHECK(b.has(k62Key(4,115)) && !b.has(k62Key(1,25)) && !b.has(k62Key(4,25)) && !b.has(k62Key(1,115)));
  for(unsigned f=1;f<8;f++)b.add(k62Key(1,f));
  CHECK(!b.has(k62Key(1,25)));b.add(k62Key(1,9));CHECK(b.has(k62Key(1,25)));}
 puts("share_logic_test: ok");
 return 0;
}
