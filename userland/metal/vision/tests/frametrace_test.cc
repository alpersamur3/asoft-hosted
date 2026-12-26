// Host test of FrameTraceLogic.inc, and the synthetic logs frametrace.py is tested on (frametrace_test.py): with a folder as the
// argument it writes one log a case there (normal, h1, h1fill, h2, h3, h3race, h4hole, h4lost), made by the same ring, detectors and
// row writer as the plug-in's.
#include "../FrameTraceLogic.inc"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace asoft_ft;

static uint32_t picture(int n) {return fold18((uint32_t)n*2654435761u);}

// Three swapchain links (sids 48, 50, 52), three display surfaces (2, 3, 4), one frame a 16 ms. Bad frames 2100..2159.
static void scenario(const char *dir,const char *name) {
 const std::string c=name;
 Ring bb,wb;Screen screen;Present present;
 int link[3]={0,0,0},shown[3]={0,0,0};unsigned trios=0,loops=0,holes=0,empties=0,fills=0;
 int event=0;
 for(int n=1;n<=2200;n++) {
  const uint32_t t=1000000+n*16u;
  const int L=n%3;const uint32_t sid=48+2*L;
  const bool bad=n>=2100 && n<2160 && c!="normal" && c!="unreadable";
  Rec p;p.ms=t;p.tsid=sid;p.a=2;p.draws=40;p.flags=kSignalOrHole;
  const bool undrawn=bad && (c=="h1" || c=="h1fill" || c=="nobb");
  if(undrawn) {
   present.empty(&event);empties++;
   p.tsid=0;p.a=kLoadNone;p.draws=0;
   if(c=="h1fill") {
    const uint32_t to=present.target();assert(to==sid);
    link[L]=link[(to==48?52:to-2)/2-24];fills++;present.filled(to);
    p.tsid=to;p.flags|=kFillOrLoop;p.h1=picture(link[L]);
   } else present.skipped();
   bb.add(p);
  } else {
   const bool stale=bad && c=="h2";
   link[L]=stale?link[L]:n;                       // h2: drawn from the constants the link's last turn used
   p.h1=picture(link[L]);p.h2=picture(link[L]+100000);
   present.drawn(sid);present.empty(&event);
   bb.add(p);
  }
  // the composite, 8 ms after
  const int d=n%3;
  int from=L;
  if(bad && c=="h3" && n%4==1)from=(L+1)%3;       // now and then the oldest link instead of the newest
  Rec r;r.ms=t+8;r.tsid=2+d;r.ssid=48+2*from;r.draws=1;r.h1=picture(link[from]);
  if(bad && c=="h3race" && n%2)r.h1=picture(link[from]-3);   // sampled before the draw: the link's previous picture
  if(bad && c=="h4hole" && n%4==1)continue;        // swapped without a composite
  if(!(bad && c=="h4lost" && n%2))shown[d]=(int)r.h1;
  r.h2=(uint32_t)shown[d];
  if(screen.back(r.h2)){r.flags|=kFillOrLoop;loops++;}
  if(screen.trio(r.ms,r.h2,r.h1) && n>=2100)trios++;
  if(screen.hole(r.tsid)){r.flags|=kSignalOrHole;holes++;}
  wb.add(r);

 }
 // the loop of three wakes a dump where the screen loops; nothing else does
 if(c=="h1" || c=="h2")assert(trios>0);
 if(c=="normal" || c=="h1fill")assert(trios==0);
 if(c=="nobb")bb=Ring();
 if(c=="unreadable"){Ring same;for(Rec x:wb.newest(kRing)){x.h1=54321;same.add(x);}wb=same;}
 char path[512];snprintf(path,sizeof path,"%s/%s.log",dir,name);
 FILE *f=fopen(path,"w");assert(f);
 for(int p=0;p<2;p++) {
  char totals[64];snprintf(totals,sizeof totals,"e%u f%u w0 x0 h%u l%u",p?0:empties,p?0:fills,p?holes:0,p?loops:0);
  // nobb (kit 59 on the S25): backboardd said only that it ran and why it took no pass
  if(!p && c=="nobb") {
   fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem Fb0 on trace1 fill1\n");
   fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem Fb0P p900 n0 s300 g600 t0\n");
   fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem Fb0C c2000 e0 m900\n");
   fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem Fb0W b0 k0 v120\n");
  }
  // the dump of a burst: what came before frame 2170
  std::vector<Rec> recs;
  for(const Rec &x:(p?wb:bb).newest(kRing))if(x.ms<=1000000+2170*16u)recs.push_back(x);
  for(const std::string &row:rows(p?'w':'b',1,recs,p?40:90,totals)) {
   assert(row.size()<=kRowMost);
   fprintf(f,"[779000.000] guest     oneios-gpu-text: %s[%d] problem %s\n",p?"wakeboardd":"backboardd",p?39:68,row.c_str());
  }
 }
 fclose(f);
}

// A static scene with a blinking caret on two display surfaces, one link composited many times (kit 59 on the S25): no dump by
// itself, and no verdict against anything in a dump made at a set time.
static void caret(const char *dir) {
 Ring bb,wb;Screen screen;int woke=0;unsigned loops=0,holes=0;
 int link=0,content=1,drawnContent[3]={1,1,1};
 for(int n=1;n<=900;n++) {
  const uint32_t t=1000000+n*16u;
  if(n%3==0) {   // the caret: a new client picture in the next link, every third composite
   content=3-content;link=(link+1)%3;drawnContent[link]=content;
   Rec p;p.ms=t-8;p.tsid=54+2*link;p.a=2;p.draws=40;p.flags=kSignalOrHole;p.h1=picture(content);bb.add(p);
  }
  Rec r;r.ms=t;r.tsid=2+n%2;r.ssid=54+2*link;r.draws=1;r.h1=picture(drawnContent[link]);r.h2=picture(10+drawnContent[link]);
  if(screen.back(r.h2)){r.flags|=kFillOrLoop;loops++;}
  holes+=screen.hole(r.tsid);
  woke+=screen.trio(t,r.h2,r.h1);
  wb.add(r);
 }
 assert(woke==0 && holes==0 && loops>100);
 char path[512];snprintf(path,sizeof path,"%s/caret.log",dir);
 FILE *f=fopen(path,"w");assert(f);
 for(int p=0;p<2;p++)for(const std::string &row:rows(p?'w':'b',1,(p?wb:bb).newest(p?120:270),p?40:90,"e0 f0 w0 x0 h0 l0"))
  fprintf(f,"[1.0] guest oneios-gpu-text: %s[%d] problem %s\n",p?"wakeboardd":"backboardd",p?39:68,row.c_str());
 fclose(f);
}

// asoft-stale: backboardd stops drawing for 60 frames and keeps presenting; wakeboardd composites the last new picture.
static void replaced(const char *dir) {
 Ring bb,wb;Screen screen;Stale stale;unsigned n1=0,loops=0;
 uint64_t stamp[3]={0,0,0},next=100;int content[3]={0,0,0};
 for(int n=1;n<=300;n++) {
  const uint32_t t=1000000+n*16u;const int L=n%3;const bool drawn=!(n>=200 && n<260);
  Rec p;p.ms=t;p.tsid=48+2*L;p.a=2;p.draws=40;p.flags=kSignalOrHole;
  if(drawn){content[L]=n;stamp[L]=++next;p.h1=picture(n);}
  else {p.tsid=0;p.a=kLoadNone;p.draws=0;}
  bb.add(p);
  const int good=stale.good?(int)(stale.good-48)/2:L;
  const int what=stale.pick(48+2*L,stamp[L],stamp[good]);
  const int shown=what==1?(int)(stale.good-48)/2:L;
  Rec r;r.ms=t+8;r.tsid=2+n%3;r.ssid=48+2*L;r.draws=(uint8_t)(1+(what==1?32:what==2?16:0));
  r.h1=picture(content[L]);r.h2=picture(content[shown]);
  assert(content[shown]>=(drawn?n:199));   // never older than the last picture drawn
  n1+=what==1;
  if(screen.back(r.h2)){r.flags|=kFillOrLoop;loops++;}
  wb.add(r);
 }
 assert(n1==40 && loops==0);   // the other 20 ask for the good one itself
 char path[512];snprintf(path,sizeof path,"%s/repaired.log",dir);
 FILE *f=fopen(path,"w");assert(f);
 for(int p=0;p<2;p++)for(const std::string &row:rows(p?'w':'b',1,(p?wb:bb).newest(p?120:270),p?40:90,"e0 f0 w0 x0 h0 l0"))
  fprintf(f,"[1.0] guest oneios-gpu-text: %s[%d] problem %s\n",p?"wakeboardd":"backboardd",p?39:68,row.c_str());
 fclose(f);
}

static void units() {
 assert(fold18(0)==1 && fold18(0x3ffff)!=0);
 std::vector<uint8_t> img(1920*4*1080,0);
 const uint32_t black=hashPicture(img.data(),1920,1080,1920*4);
 for(size_t i=0;i<img.size();i+=4)img[i]=(uint8_t)(i>>9);
 assert(black && hashPicture(img.data(),1920,1080,1920*4)!=black && !hashPicture(nullptr,1920,1080,7680));
 Ring *ring=new Ring();for(int i=0;i<5000;i++){Rec r;r.ms=i;ring->add(r);}
 assert(ring->newest(3).size()==3 && ring->newest(3)[0].ms==4997 && ring->newest(9999).size()==kRing);
 Screen s;assert(!s.back(1) && !s.back(2) && !s.back(3) && s.back(1) && s.back(2) && !s.back(2) && !s.back(9));
 Screen h;int n=0;for(uint32_t x:{2u,3u,4u,2u,3u,4u,2u})n+=h.hole(x);assert(n==0);assert(h.hole(4));assert(!h.hole(2));
 Screen two;n=0;for(uint32_t x:{2u,3u,2u,3u,2u})n+=two.hole(x);assert(n==0);assert(two.hole(2));   // a ring of two (the S25, kit 59)
 // what wakes a dump: three pictures in order, twice within 200 ms, nothing new sampled
 auto wakes=[](std::vector<uint32_t> pictures,uint32_t step,std::vector<uint32_t> sources) {
  Screen x;int fired=0;for(size_t i=0;i<pictures.size();i++)fired+=x.trio(1000+(uint32_t)i*step,pictures[i],sources[i%sources.size()]);
  return fired;
 };
 assert(wakes({1,2,3,1,2,3},16,{7})>0);
 assert(wakes({1,1,2,2,3,3,1,1,2,2,3},16,{7})>0);            // repeats of one picture count once
 assert(wakes({1,2,3,1,2,3},60,{7})==0);                     // too slow
 assert(wakes({1,2,1,2,1,2,1,2},16,{7,8})==0);               // a caret
 assert(wakes({1,1,1,1,2,2,2,2,1,1,1,1},16,{7})==0);         // a hover ring on and off
 assert(wakes({1,2,3,4,5,6,7,8},16,{7})==0);                 // a drag
 assert(wakes({1,2,3,1,2,3},16,{7,8,9,10,11,12,13})==0);     // new client pictures all the way
 const std::vector<uint32_t> at=times("300,360,420,999 asoft-x=1");assert(at.size()==3 && at[0]==300 && at[2]==420);
 assert(times("240 ").size()==1 && times("x").empty() && times("").empty() && times("0,5").size()==1);
 Present p;int ev=0,other=0;
 for(int i=0;i<100;i++){p.drawn(48+2*(i%3));assert(!p.empty(&ev));}
 assert(p.target()==50);                                 // after 48 (i=99) comes 50
 assert(p.empty(&ev) && p.target()==50);
 for(int i=0;i<200;i++){p.drawn(48);assert(!p.empty(&other));assert(!p.empty(&other));}   // twice a frame: not taken
 // long rows: many records and a large gap in time still fit
 // a long run of empty presents does not turn the fill off
 {Present q;int e=0;for(int i=0;i<100;i++){q.drawn(48+2*(i%3));assert(!q.empty(&e));}
  for(int i=0;i<2000;i++)assert(q.empty(&e));}
 // asoft-stale
 {Stale s;
  assert(s.pick(54,1,0)==0 && s.pick(56,2,1)==0 && s.pick(58,3,2)==0);     // new pictures
  assert(s.pick(58,3,3)==0 && s.pick(58,3,3)==0);                          // one composited again: itself
  assert(s.pick(54,1,3)==1 && s.pick(54,1,3)==1 && s.pick(56,2,3)==1);     // handed over unwritten: the last new one (58)
  assert(s.good==58);
  assert(s.pick(58,3,3)==0);                                               // the good one itself
  assert(s.pick(54,9,3)==0 && s.good==54);                                 // drawn again: taken
  assert(s.pick(56,2,11)==2);                                              // old, and the good one has been written since
  Stale none;assert(none.pick(54,0,0)==0 && none.pick(56,0,0)==0 && none.pick(54,0,0)==0);   // never stamped: not judged
  Stale lost;lost.pick(54,1,0);lost.pick(56,2,1);lost.pick(58,3,2);int one=0;
  for(int i=0;i<700;i++)one+=lost.pick(54+2*(i&1),1+(i&1),3)==1;
  assert(lost.off && one<=600);}
 std::vector<Rec> many;for(int i=0;i<900;i++){Rec r;r.ms=(uint32_t)(i*5000);r.tsid=(uint32_t)(100000+i%40);r.draws=255;r.h1=0x3ffff;r.h2=1;many.push_back(r);}
 const std::vector<std::string> out=rows('b',2,many,90,"e4294967295 f4294967295 w4294967295 x1 h1 l1");
 for(const std::string &row:out)assert(row.size()<=kRowMost);
 size_t records=0;for(const std::string &row:out)records+=row[3]==':';
 assert(records==90);
}

// What backboardd bound: a camera (the same), a clock (new each frame) and a window whose bytes take three values in turn ("cycle"),
// keep moving ("fresh") or are patched after the draw ("patched").
static void slots(const char *dir,const char *name) {
 const std::string c=name;
 std::vector<Frame> frames(12);
 for(int n=0;n<12;n++) {
  auto bind=[&](int stage,int index,float x,float y) {
   Bind b;b.stage=(uint8_t)stage;b.index=(uint8_t)index;b.f[0]=1;b.f[12]=x;b.f[13]=y;
   b.enc=b.com=b.done=hashBytes((const uint8_t *)b.f,sizeof b.f);
   frames[n].b.push_back(b);
  };
  bind(1,0,5,5);
  bind(2,3,1000.f+n,0);
  bind(1,30,c=="fresh"?100.f+n:100.f+n%3,7);
  if(c=="patched")frames[n].b.back().enc^=1;
  frames[n].draws=2;
 }
 std::vector<const Frame *> h;for(const Frame &f:frames)h.push_back(&f);
 const std::vector<std::string> out=slotRows(0,h);
 for(const std::string &row:out)assert(row.size()<=kRowMost);
 assert(out[0]=="Fb0Q n12 k3 s1 c"+std::string(c=="fresh"?"0 w2":"1 w1"));
 bool value=false;for(const std::string &row:out)value|=row=="Fb0v s1 i30 f12 102 101 100" || row=="Fb0v s1 i30 f12 111 110 109";
 assert(value);
 FILE *f=fopen((std::string(dir)+"/slot-"+c+".log").c_str(),"w");assert(f);
 for(const std::string &row:out)fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem %s\n",row.c_str());
 fclose(f);
}

// One window's transform in a ring of three slots, one of them not brought up to date (A A B), among a camera, a clock and a jitter of
// period eight: only the window is found, whatever order the draws come in.
static void period(const char *dir,bool stale) {
 std::vector<Frame> frames(12);
 for(int n=0;n<12;n++) {
  auto bind=[&](uint64_t pipe,int index,float at40) {
   Bind b;b.stage=1;b.index=(uint8_t)index;b.pipe=pipe;b.at=0x1000u*(uint64_t)(n%3+1);b.f[0]=1;b.f[40]=at40;
   b.enc=b.com=b.done=hashBytes((const uint8_t *)b.f,64);
   frames[n].b.push_back(b);
  };
  const float window=stale && n%3==0?300.f:500.f;
  if(n&1){bind(7,28,window);bind(8,28,1000.f+n);bind(9,2,(float)(n%8));bind(9,3,5);}
  else {bind(9,2,(float)(n%8));bind(9,3,5);bind(8,28,1000.f+n);bind(7,28,window);}
 }
 std::vector<const Frame *> h;for(const Frame &f:frames)h.push_back(&f);
 const std::vector<std::string> out=periodRows(0,h,[](const Bind &b){return Who{b.pipe==7?"window quad":"other","CoreRE+1234"};});
 for(const std::string &row:out)assert(row.size()<=kRowMost);
 assert(out[0]==std::string("Fb0M n12 k4 p")+(stale?"1":"0"));
 if(stale) {
  assert(out[1]=="Fb0p s1 i28 o0 f40 x1 e0" && out[4]=="Fb0l window quad" && out[5]=="Fb0c CoreRE+1234");
  assert(out[6].compare(0,14,"Fb0z off a0 en")==0);
  assert(out[2]=="Fb0q 500 500 300" || out[2]=="Fb0q 500 300 500" || out[2]=="Fb0q 300 500 500");
 }
 FILE *f=fopen((std::string(dir)+(stale?"/period-stale.log":"/period-none.log")).c_str(),"w");assert(f);
 for(const std::string &row:out)fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem %s\n",row.c_str());
 fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem Fb0Q n12 k4 s2 c1 w1\n");
 fclose(f);
}

static void burst() {
 Burst b;bool fired=false;
 for(int i=0;i<50;i++)fired|=b.add((uint32_t)i*500);                 // two returns a second (a caret): never
 assert(!fired);
 Burst q;for(int i=0;i<9;i++)assert(!q.add(10000u+(uint32_t)i*50));
 assert(q.add(10500));
}

// The poison: a slot the CPU writes again, and one it does not.
static void poison() {
 alignas(16) uint8_t ring[2][64]={};
 const float one=1.f;
 Poison p;p.arm((uint64_t)(uintptr_t)ring[0]+8);p.arm((uint64_t)(uintptr_t)ring[1]+8);
 p.done(ring[0],64);p.done(ring[1],64);
 memcpy(ring[0]+8,&one,4);   // the CPU fills slot 0 again, slot 1 it leaves
 p.seen(ring[0],64);p.seen(ring[1],64);p.seen(ring[1],64);
 const auto &a=p.at[(uint64_t)(uintptr_t)ring[0]+8],&b=p.at[(uint64_t)(uintptr_t)ring[1]+8];
 assert(a.written==1 && a.left==0 && a.last==1.f);
 assert(b.written==0 && b.left==1);
 assert(poisonRows(2,p).size()==2 && poisonRows(2,p)[0].compare(0,7,"Fb2Z a=")==0);
}
// The texture flow: a link pass that samples a ring of three, one of them not written for two frames.
static void flow(const char *dir) {
 std::vector<TexFrame> frames(12);
 for(uint32_t n=0;n<12;n++) {
  TexFrame &f=frames[n];f.frame=n+1;f.ms=1000+17*n;f.cbs=2;f.done=2;
  TexPass scene;scene.id=101+n%3;scene.draws=436;
  TexPass last;last.id=kSurface|56;last.draws=2;last.link=true;
  f.passes={scene,last};
  f.uses.push_back({7,1,2,0,101+n%3,0});
  f.uses.push_back({7,1,2,1,201+n%3,n%3==2?3u:0u});
 }
 std::vector<const TexFrame *> h;for(const TexFrame &f:frames)h.push_back(&f);
 const std::vector<std::string> out=texRows(1,h,1766500000123ull,860000000);
 std::string all;for(const std::string &row:out){assert(row.size()<=kRowMost);all+=row+"\n";}
 assert(out[0]=="Fb1w 1766500000.123 m 860000000");
 assert(all.find("Fb1y n12 k2 r2 a1 e0")!=std::string::npos);
 assert(all.find("Fb1x p1 s2 i1 203 202 201 a3 0 0")!=std::string::npos);
 assert(all.find("Fb1k p1 s56 n2 < 103:0 203:3")!=std::string::npos);
 assert(all.find("Fb1k p0 103 n436 <")!=std::string::npos);
 assert(all.find("Fb1o p0 c 103 102 101 n 436 436 436")!=std::string::npos);
 assert(all.find("Fb1b n16 d16 e0")!=std::string::npos);
 const std::vector<std::string> heap=heapRows(1,{{101,{5,0,100}},{102,{5,50,100}},{103,{5,300,10}}});
 assert(heap[0]=="Fb1h n3 o1 101+102");
 FILE *f=fopen((std::string(dir)+"/flow.log").c_str(),"w");assert(f);
 for(const std::string &row:out)fprintf(f,"[1.0] guest oneios-gpu-text: backboardd[68] problem %s\n",row.c_str());
 fclose(f);
}
int main(int argc,char **argv) {
 if(argc>1)flow(argv[1]);
 poison();
 burst();
 if(argc>1)for(const char *name:{"cycle","fresh","patched"})slots(argv[1],name);
 if(argc>1){period(argv[1],true);period(argv[1],false);}
 units();
 if(argc>1)caret(argv[1]);
 if(argc>1)replaced(argv[1]);
 if(argc>1)for(const char *name:{"normal","h1","h1fill","h2","h3","h3race","h4hole","h4lost","nobb","unreadable"})scenario(argv[1],name);
 puts("frametrace_test: ok");
 return 0;
}
