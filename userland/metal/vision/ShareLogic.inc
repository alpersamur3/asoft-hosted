#include <atomic>
// The plain C++ part of the shared-texture copies and of the head pose row (no Objective-C, no Metal), put in front of
// SharedTexture.inc by stage-vision.py; tests/share_logic_test.cc compiles it on the host.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
// When a producer's texture is copied out: it is marked when something writes it (at once for a CPU write, at the command buffer's
// completion for the GPU's), and due when it has been quiet for 150 ms, or dirty for 2 s without a pause, at most once a second. The mark
// is cleared before the copy, so a write that completes during a copy makes another one due.
struct ShareClock {bool dirty=false;double firstDirty=0,lastDirty=0,lastCopy=0;};
static inline void shareMark(ShareClock &c,double now) {if(!c.dirty){c.dirty=true;c.firstDirty=now;}c.lastDirty=now;}
static inline bool shareDue(const ShareClock &c,double now) {return c.dirty && now-c.lastCopy>=1.0 && (now-c.lastDirty>=0.15 || now-c.firstDirty>=2.0);}
static inline void shareTake(ShareClock &c,double now) {c.dirty=false;c.lastCopy=now;}
// Moves the entries that are not alive to `dead` (the caller lets them go outside its lock), keeping the others' order.
template<class Table,class Alive> static size_t sharePrune(Table &table,Alive alive,Table &dead) {
 size_t kept=0,gone=0;
 for(size_t i=0;i<table.size();i++) {
  if(alive(table[i]))table[kept++]=table[i];
  else {dead.push_back(table[i]);gone++;}
 }
 table.resize(kept);
 return gone;
}
// kit 54: the head pose's counts. Times are ticks of one clock (msPerTick converts); a stamp of 0 is no stamp.
struct HmdAge {uint64_t n=0,sum=0,max=0;};
static inline void hmdAge(HmdAge &a,uint64_t stamp,uint64_t now) {
 if(!stamp)return;
 const uint64_t age=now>stamp?now-stamp:0;
 a.n++;a.sum+=age;if(age>a.max)a.max=age;
}
struct HmdStats {
 uint64_t calls=0,poses=0,frames=0;   // since the start
 uint64_t firstPose=0,stamp=0;        // when the first pose came; the latest pose's event stamp
 HmdAge arrived,used;                 // since the last row
 float q[4]={0,0,0,0};                // the latest pose's orientation
};
static inline void hmdEvent(HmdStats &s,bool posed,const float q[4],uint64_t stamp,uint64_t now) {
 s.calls++;
 if(!posed)return;
 s.poses++;
 if(!s.firstPose)s.firstPose=now;
 s.stamp=stamp;
 for(int i=0;i<4;i++)s.q[i]=q[i];
 hmdAge(s.arrived,stamp,now);
}
static inline void hmdUse(HmdStats &s,uint64_t now) {s.frames++;hmdAge(s.used,s.stamp,now);}
// The counts for a row; the ages start again.
static inline HmdStats hmdTake(HmdStats &s) {HmdStats row=s;s.arrived=HmdAge();s.used=HmdAge();return row;}
struct HmdClock {bool posed=false;double lastRow=0;uint64_t calls=0,frames=0;};
// A row is due 1 s after the first pose, and otherwise 10 s after the last one when something was counted since. now is in seconds.
static inline bool hmdRowDue(HmdClock &c,const HmdStats &s,double now,uint64_t ticks,double msPerTick) {
 const bool first=!c.posed && s.firstPose;
 if(first) {
  if((double)(ticks>s.firstPose?ticks-s.firstPose:0)*msPerTick<1000.0)return false;
  c.posed=true;
 } else if(now-c.lastRow<10.0 || (s.calls==c.calls && s.frames==c.frames))return false;
 c.lastRow=now;c.calls=s.calls;c.frames=s.frames;
 return true;
}
static inline void hmdAgeText(char *out,size_t size,const HmdAge &a,bool stamps,double msPerTick) {
 if(!stamps)snprintf(out,size,"?");
 else if(!a.n)snprintf(out,size,"-");
 else snprintf(out,size,"%.1f/%.1f",std::fmin((double)a.sum/(double)a.n*msPerTick,99999.0),std::fmin((double)a.max*msPerTick,99999.0));
}
static inline long hmdMilli(float v) {return std::isfinite(v)?std::lround(std::fmax(-1e6,std::fmin(1e6,(double)v))*1000.0):999999999L;}
// Up to three rows: the event counts with q (on its own row when the two would be clipped), and the frames' when a frame used a pose.
static inline int hmdRows(const HmdStats &s,double msPerTick,bool stamps,char rows[3][64]) {
 char a[24],u[24],q[48];
 hmdAgeText(a,sizeof a,s.arrived,stamps,msPerTick);
 hmdAgeText(u,sizeof u,s.used,stamps,msPerTick);
 snprintf(q,sizeof q,"q%ld,%ld,%ld,%ld",hmdMilli(s.q[0]),hmdMilli(s.q[1]),hmdMilli(s.q[2]),hmdMilli(s.q[3]));
 int n=0;
 snprintf(rows[n],64,"hmd n%llu p%llu a%s",(unsigned long long)s.calls,(unsigned long long)s.poses,a);
 if(s.poses) {
  const size_t at=strlen(rows[n]);
  if(at+1+strlen(q)<=46)snprintf(rows[n]+at,64-at," %s",q);
  else snprintf(rows[++n],64,"hmd %s",q);
 }
 n++;
 if(s.frames)snprintf(rows[n++],64,"hmd u%s f%llu",u,(unsigned long long)s.frames);
 return n;
}
// ---- kit 55: what the measuring rows count (occ, ark, ico) and the check in front of the occlusion culling switch ----
// A render pipeline's mark (0: not watched): occlusion query, one of the ark_* environment functions, or a function app icons may be drawn with.
static const uint32_t kK55Occ=1;
static const unsigned kK55ArkShift=4,kK55IcoShift=8;static const uint32_t kK55Blend=1u<<12;
static const unsigned kK55Arks=10;
static inline const char *k55ArkName(unsigned i) {   // 1..kK55Arks
 static const char *const names[kK55Arks+1]={"","base","sky","vegA","vegC","tree","watB","watP","rain","blur","oth"};
 return i<=kK55Arks?names[i]:"";
}
static inline const char *k55IcoName(unsigned i) {   // 1..5
 static const char *const names[6]={"","CALayer","CustomCALayer","RealityPbr","Unlit","Surface"};
 return i<=5?names[i]:"";
}
static inline uint32_t k55Kind(const char *fragment,const char *vertex,bool blend) {
 const char *f=fragment?fragment:"",*v=vertex?vertex:"";
 uint32_t kind=0;
 if(strstr(f,"FragmentQuery") || strstr(v,"OcclusionQuery"))kind|=kK55Occ;
 if(!strncmp(f,"ark_",4)) {
  static const char *const parts[9]={"ark_base","skydome","vegetationAnimated","vegetationCard","tree","waterBlend","waterPlane","rain","skyBoxBlur"};
  unsigned at=10;
  for(unsigned i=0;i<9;i++)if(strstr(f,parts[i])){at=i+1;break;}
  kind|=at<<kK55ArkShift;
 }
 unsigned ico=0;
 if(strstr(f,"CustomCALayer"))ico=2;
 else if(strstr(f,"CALayer"))ico=1;
 else if(!strncmp(f,"fsRealityPbr",12))ico=3;
 else if(!strncmp(f,"fsUnlit",7))ico=4;
 else if(!strncmp(f,"fsSurface",9))ico=5;
 if(ico)kind|=(ico<<kK55IcoShift)|(blend?kK55Blend:0);
 return kind;
}
// `ark t<window> <name><draws> ... tot<all draws>` over as many rows of at most 44 characters as it takes. A name is listed when it has ever drawn.
static inline int k55ArkRows(const uint64_t now[kK55Arks+1],uint32_t ever,uint64_t total,unsigned window,char rows[6][48]) {
 int n=0;
 size_t len=(size_t)snprintf(rows[0],48,"ark t%u",window);
 char word[40];
 for(unsigned i=1;i<=kK55Arks+1;i++) {
  if(i<=kK55Arks) {
   if(!(ever&(1u<<i)))continue;
   snprintf(word,sizeof word,"%s%llu",k55ArkName(i),(unsigned long long)now[i]);
  } else snprintf(word,sizeof word,"tot%llu",(unsigned long long)total);
  if(len+1+strlen(word)>44 && n<5){n++;len=(size_t)snprintf(rows[n],48,"ark t%u",window);}
  len+=(size_t)snprintf(rows[n]+len,48-len," %s",word);
 }
 return n+1;
}
static inline size_t k55NonZero(const uint8_t *p,size_t n) {size_t c=0;for(size_t i=0;i<n;i++)if(p[i])c++;return c;}
// One texel (or block): '0' every byte zero; 'k' black but not transparent (8-bit RGBA / BGRA only: colour bytes zero, alpha not); 'x' other.
static inline char k55Texel(const uint8_t *p,size_t n,bool rgba8) {
 if(!k55NonZero(p,n))return '0';
 if(rgba8 && n==4 && !p[0] && !p[1] && !p[2])return 'k';
 return 'x';
}
// Which textures the ico rows sample: 2D or 2D array, one sample, both sides 64..1024. 1: square (an icon's shape), 2: another shape.
static inline int k55Shape(unsigned long type,unsigned long w,unsigned long h,unsigned long samples) {
 if((type!=2 && type!=3) || samples>1 || w<64 || h<64 || w>1024 || h>1024)return 0;
 return w==h?1:2;
}
// The check in front of the write of CoreRE's culling byte: the function reading it must be the code that was disassembled, an adrp of the
// byte's page into x8 and, one instruction later, ldrb w21,[x8,#offset].
static inline bool k55ReadsByte(uint32_t adrp,uint64_t adrpAt,uint32_t ldrb,uint64_t byteAt) {
 if((adrp&0x9f00001fu)!=(0x90000000u|8u))return false;
 int64_t imm=(int64_t)((((adrp>>5)&0x7ffffu)<<2)|((adrp>>29)&3u));
 if(imm&0x100000)imm-=0x200000;
 const uint64_t page=(uint64_t)((int64_t)(adrpAt&~0xfffull)+imm*4096);
 return page==(byteAt&~0xfffull) && ldrb==(0x39400000u|(uint32_t)((byteAt&0xfff)<<10)|(8u<<5)|21u);
}
// asoft-occl=2 (automatic): told once per 10 s window the ark_* draws, all draws, and whether an occ sample row was just sent. True
// once, when culling is to be turned off: ark_* had drawn, then two whole windows in a row had none while other draws went on, and an
// occ sample row was sent in that state (or three further such windows, 30 s, passed without one). Never if ark_* never drew.
struct K55Auto {bool drawn=false,sampled=false,fired=false;unsigned quiet=0;};
static inline bool k55AutoWindow(K55Auto &a,uint64_t ark,uint64_t total,bool sampleSent) {
 if(a.fired)return false;
 if(ark)a.drawn=true;
 if(ark || !a.drawn || !total){a.quiet=0;a.sampled=false;return false;}
 a.quiet++;
 if(sampleSent)a.sampled=true;
 if(a.quiet<2 || (!a.sampled && a.quiet<5))return false;
 a.fired=true;
 return true;
}
// ---- kit 56: when the rows that stay without the census go out ----
// True, and `last` updated, when `now` differs from it (n values, both start at 0: nothing is said of nothing).
static inline bool k56Changed(uint64_t *last,const uint64_t *now,int n) {
 if(!memcmp(last,now,(size_t)n*sizeof *now))return false;
 memcpy(last,now,(size_t)n*sizeof *now);
 return true;
}
// The occ and ark rows, once a 10 s window. live: ark_* drew in this or one of the 29 windows before (5 minutes), so the query results
// are sampled. print: in the window it starts being live, then every 6th window, and each window `waiting` (asoft-occl=2 counting
// windows without ark_*, which needs the sample row). With the census: every window, always live.
struct K56Arks {bool seen=false,live=false;unsigned last=0;};
struct K56Window {bool live,print;};
static inline K56Window k56ArkWindow(K56Arks &a,unsigned window,bool ark,bool waiting,bool census) {
 if(ark){a.seen=true;a.last=window;}
 const bool live=a.seen && window-a.last<30;
 const bool began=live && !a.live;
 a.live=live;
 if(census)return {true,true};
 return {live,live && (began || waiting || window%6==0)};
}
// `kit 56 <word> ...` (`kit 68 plain` with none) over as many rows of at most 44 characters as it takes, four at most.
static inline int k56KitRows(const char *const *words,int count,char rows[4][48]) {
 int n=0;
 size_t len=(size_t)snprintf(rows[0],48,"kit 68");
 for(int i=0;i<(count?count:1);i++) {
  const char *word=count?words[i]:"plain";
  if(len+1+strlen(word)>44) {
   if(n==3)break;
   n++;len=(size_t)snprintf(rows[n],48,"kit 68");
  }
  len+=(size_t)snprintf(rows[n]+len,48-len," %s",word);
 }
 return n+1;
}

// kit 60: why a render pipeline was not made, as one row of at most 46 characters: `head` and then the translator's (or the driver's) own
// words, without the names of the pipeline it made none of, the linked functions' tail and the place in the metadata. What is still too
// long keeps its start and its end around a `~` (the end says which cause).
// kit 64: the error's own words, over two rows where one does not hold them: the second row's head ends in `+`. A descriptor error
// ("invalid descriptor: ColorAttachment { index: 0, metal: NilWithError }") is written "desc ColorAttachment 0 NilWithError".
static inline int k62Reason(const char *head,const char *why,char rows[2][47]) {
 std::string t=why?why:"";
 auto cutAt=[&t](const char *mark){const size_t at=t.find(mark);if(at!=std::string::npos)t.resize(at);};
 auto drop=[&t](const char *mark){const size_t n=strlen(mark);if(!t.compare(0,n,mark))t.erase(0,n);};
 auto swap=[&t](const char *from,const char *to){const size_t at=t.find(from);if(at!=std::string::npos)t.replace(at,strlen(from),to);};
 cutAt(" | frag ");
 drop("render pipeline: ");
 const size_t of=t.find("no pipeline of ");
 if(of!=std::string::npos) {const size_t colon=t.find(": ",of);if(colon!=std::string::npos)t.erase(0,colon+2);}
 drop("unsupported: ");
 drop("Imageblocks: ");
 cutAt(" at metadata");
 cutAt("; needs NotImplemented");
 swap("invalid descriptor: ","desc ");
 swap(" { index: "," ");
 swap(" { "," ");
 swap(", metal: "," ");
 swap(" }","");
 for(char &c:t)if(c=='\n' || c=='\t')c=' ';
 if(t.empty())t="no text";
 const size_t used=strlen(head),room=46-used,more=room-1;
 if(t.size()<=room) {snprintf(rows[0],47,"%s%s",head,t.c_str());return 1;}
 if(t.size()>room+more) {
  const size_t all=room+more,first=(all-1)/2;
  t=t.substr(0,first)+"~"+t.substr(t.size()-(all-1-first));
 }
 snprintf(rows[0],47,"%s%s",head,t.substr(0,room).c_str());
 snprintf(rows[1],47,"%s+%s",head,t.substr(room).c_str());
 return 2;
}

// kit 64: what a refused breakthrough pipeline was asked with: `bt at <name> s<n> c<format>/<write mask> [d<color 1>] z<depth> t<stencil>`.
static inline void k62State(const char *name,unsigned long samples,unsigned long c0,unsigned long mask,unsigned long c1,unsigned long depth,unsigned long stencil,char row[47]) {
 char second[12]="";
 if(c1)snprintf(second,sizeof second," d%lu",c1);
 snprintf(row,47,"bt at %s s%lu c%lu/%lx%s z%lu t%lu",name,samples,c0,mask,second,depth,stencil);
}

// kit 64: the configurations (a pass's samples and color 0 format, which every pipeline drawn in it shares) in which a pipeline of the
// imageblock chain was refused. Past the eighth every configuration counts as refused.
static inline uint64_t k62Key(unsigned long samples,unsigned long c0) {return (uint64_t)samples<<32 | (uint64_t)c0;}
struct K62Broken {
 std::atomic<uint64_t> keys[8]{};
 std::atomic<bool> all{false};
 void add(uint64_t key) {
  for(auto &slot:keys) {uint64_t none=0;if(slot.compare_exchange_strong(none,key) || none==key)return;}
  all=true;
 }
 bool has(uint64_t key) const {
  if(all.load(std::memory_order_relaxed))return true;
  for(const auto &slot:keys)if(slot.load(std::memory_order_relaxed)==key)return true;
  return false;
 }
};

// kit 61: a breakthrough function's name for the rows, without what they all share, at most 16 characters.
static inline void k61Short(const char *name,char out[17]) {
 std::string t=name?name:"-";
 for(const char *part:{"fsBreakthrough","ProgrammableBlending","Breakthrough"}) {
  const size_t at=t.find(part);
  if(at!=std::string::npos)t.erase(at,strlen(part));
 }
 snprintf(out,17,"%s",t.c_str());
}
