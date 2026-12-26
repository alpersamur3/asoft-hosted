// visionOS: the plain C++ part of the frame trace (FrameTrace.inc), tested on the build machine (tests/frametrace_test.cc) and read by
// userland/metal/vision/frametrace.py. Why: while a finger is held the screen showed the last three pictures again in turn
// (notes/VISIONOS-HOSTED.md, the k17 drag video). One record a command buffer, in a fixed ring in memory in backboardd (the swapchain's
// producer) and wakeboardd (the compositor); nothing is logged until the returning pictures are recognised (or at a set time).
//
// Rows (each at most 46 characters; 64 digits "0-9A-Za-z+/", most significant first):
//   F<p><d>T i=sid ...            the surface ids behind the one-digit indices of this dump (p b|w, d the dump number)
//   F<p>0S e# f# w# x# h# l#      totals since start: empty presents, fills, waits already reached, failed buffers, holes, returns
//   F<p>0P p# n# s# g# t#         render passes: all, without a colour texture of ours, narrower than 1280, not a swapchain link, taken
//   F<p>0C c# e# m#                commits, shared events signalled, plain events signalled
//   F<p>0W b# k# v#                blit writes and compute writes of a link, values set on a shared event by the CPU
//   F<p><d>:ss bbbb R R R         records: ss the row's number, bbbb the first record's time (ms of mach time, 24 bits)
//     R = dt2 t a n f h1.3 h2.3   dt ms after the row's previous record; t the target's index (63 none)
//   F<p>0R r# s#                  composites given the last new picture instead of an old one, and old ones let through
//   wakeboardd adds 32 to n where the last new picture was composited instead of the asked one, 16 where the asked one was old but
//   could not be replaced
//   backboardd: a load action of the target's pass (0 don't care, 1 load, 2 clear, 3 no pass), n draws (63 = more), f flags,
//     h1 the target's picture when the GPU was done, h2 the first constants bound in the pass
//   wakeboardd: a the sampled layer's index (63 none), h1 the sampled picture at commit, h2 the display's picture when done
#include <stdint.h>
#include <stddef.h>
#include <functional>
#include <map>
#include <tuple>
#include <algorithm>
#include <set>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

namespace asoft_ft {
enum : uint8_t { kFailed=1, kError=2, kFillOrLoop=4, kWaited=8, kSignalOrHole=16, kNoSource=32 };
enum : uint8_t { kLoadNone=3 };
struct Rec { uint32_t ms=0,tsid=0,ssid=0,h1=0,h2=0; uint8_t a=kLoadNone,draws=0,flags=0; };
static const size_t kRing=4096,kRowMost=46;
static const char kDigits[]="0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz+/";

struct Ring {
 Rec r[kRing]; size_t made=0;
 void add(const Rec &x) {r[made++%kRing]=x;}
 // the newest n records, oldest first
 std::vector<Rec> newest(size_t n) const {
  size_t have=made<kRing?made:kRing; if(n>have)n=have;
  std::vector<Rec> out; out.reserve(n);
  for(size_t i=made-n;i<made;i++)out.push_back(r[i%kRing]);
  return out;
 }
};

static inline void put(std::string &s,uint32_t v,int digits) {for(int i=digits-1;i>=0;i--)s+=kDigits[(v>>(6*i))&63];}

// A picture's or a buffer's hash: 18 bits, never 0 (0 = not looked).
static inline uint32_t hashBytes(const uint8_t *p,size_t n,uint32_t h=2166136261u) {for(size_t i=0;i<n;i++)h=(h^p[i])*16777619u;return h;}
static inline uint32_t fold18(uint32_t h) {uint32_t v=(h^(h>>18))&0x3ffff;return v?v:1;}
// A sparse grid of 4-byte texels, 40 x 24 over the whole picture (rows of rowBytes).
static inline uint32_t hashPicture(const uint8_t *base,size_t width,size_t height,size_t rowBytes) {
 if(!base || !width || !height)return 0;
 uint32_t h=2166136261u;
 for(size_t y=0;y<24;y++)for(size_t x=0;x<40;x++)h=hashBytes(base+(y*height/24+height/48)*rowBytes+(x*width/40+width/80)*4,4,h);
 return fold18(h);
}

// The records of one dump as rows. At most maxRecordRows rows of records (the newest records), plus the table and the totals.
static inline std::vector<std::string> rows(char proc,unsigned dump,std::vector<Rec> recs,size_t maxRecordRows,const std::string &totals) {
 std::vector<std::string> out;
 if(recs.size()>maxRecordRows*3)recs.erase(recs.begin(),recs.end()-(ptrdiff_t)(maxRecordRows*3));
 std::vector<uint32_t> table; std::map<uint32_t,uint32_t> index;
 auto idx=[&](uint32_t sid)->uint32_t {
  if(!sid)return 63;
  auto it=index.find(sid); if(it!=index.end())return it->second;
  if(table.size()>=62)return 62;
  index[sid]=(uint32_t)table.size(); table.push_back(sid); return (uint32_t)table.size()-1;
 };
 const std::string head=std::string("F")+proc+kDigits[dump&63];
 std::vector<std::string> body; std::string row; uint32_t last=0; unsigned in=0,seq=0;
 for(const Rec &x:recs) {
  if(in && (in>=3 || x.ms<last || x.ms-last>4095)){body.push_back(row);in=0;}
  if(!in){row=head+":";put(row,seq++,2);put(row,x.ms&0xffffff,4);last=x.ms;}
  put(row,x.ms-last,2);put(row,idx(x.tsid),1);put(row,proc=='w'?idx(x.ssid):x.a,1);
  put(row,x.draws>63?63:x.draws,1);put(row,x.flags,1);put(row,x.h1,3);put(row,x.h2,3);
  last=x.ms;in++;
 }
 if(in)body.push_back(row);
 if(body.size()>maxRecordRows)body.erase(body.begin(),body.end()-(ptrdiff_t)maxRecordRows);   // gaps end rows early
 std::string t=head+"T";
 for(size_t i=0;i<table.size();i++) {
  std::string e=" "; e+=kDigits[i]; e+="="+std::to_string(table[i]);
  if(t.size()+e.size()>kRowMost){out.push_back(t);t=head+"T";}
  t+=e;
 }
 out.push_back(t);
 out.push_back((head+"S "+totals).substr(0,kRowMost));
 out.insert(out.end(),body.begin(),body.end());
 return out;
}

// wakeboardd, a composite after another. back: the display's picture returned after another one (marks the record). hole: the
// display's ring skipped a surface (swapped without being drawn). trio: what a dump is sent for: three different display pictures
// returned in the same order (A B C A B C, repeats of one picture counted once) within 200 ms, and no new client picture was
// sampled after the first of them was seen for the second time. A blinking caret or a hover ring (A B A B) is not that.
struct Screen {
 uint32_t h[4]={0,0,0,0}; uint32_t prev=0; std::map<uint32_t,uint32_t> next; unsigned wrong=0;
 struct Change { uint32_t ms,h; }; Change c[6]={}; unsigned changes=0;
 uint32_t seen[64]={}; unsigned seenAt=0; uint32_t freshMs=0;
 bool back(uint32_t picture) {
  const bool b=picture && picture!=h[0] && (picture==h[1] || picture==h[2] || picture==h[3]);
  h[3]=h[2];h[2]=h[1];h[1]=h[0];h[0]=picture;
  return b;
 }
 bool trio(uint32_t ms,uint32_t picture,uint32_t source) {
  if(source) {
   bool known=false; for(uint32_t x:seen)known|=x==source;
   if(!known){seen[seenAt++%64]=source;freshMs=ms;}
  }
  if(!picture || (changes && c[5].h==picture))return false;
  for(int i=0;i<5;i++)c[i]=c[i+1];
  c[5]={ms,picture}; changes++;
  if(changes<6 || ms-c[0].ms>200)return false;
  if(c[3].h!=c[0].h || c[4].h!=c[1].h || c[5].h!=c[2].h || c[0].h==c[1].h || c[1].h==c[2].h || c[0].h==c[2].h)return false;
  return freshMs<c[3].ms;
 }
 // The display's ring is learned from the order (two or three surfaces on the headsets seen).
 bool hole(uint32_t sid) {
  bool hole=false;
  if(prev && sid!=prev) {
   auto it=next.find(prev);
   if(it==next.end())next[prev]=sid;
   else if(it->second!=sid){hole=true;if(++wrong>=8){next.clear();wrong=0;}}
   else wrong=0;
  } else if(prev) {   // the same surface twice running, in a ring that is known to have another one
   hole=next.count(sid) && next.count(next[sid]);
  }
  prev=sid; return hole;
 }
};

// asoft-frametrace-at=A[,B[,C]]: up to three times in seconds (1 .. 86400).
static inline std::vector<uint32_t> times(const char *text) {
 std::vector<uint32_t> out; uint32_t v=0;
 for(;out.size()<3;text++) {
  if(*text>='0' && *text<='9'){if(v<=86400)v=v*10+(uint32_t)(*text-'0');continue;}
  if(v && v<=86400)out.push_back(v);
  v=0;
  if(*text!=',')break;
 }
 return out;
}

// backboardd: which swapchain picture is drawn, which present had nothing drawn before it, and the picture the fill would copy to.
struct Present {
 uint32_t serial=0,lastDrawn=0; bool gap=false; std::map<uint32_t,uint32_t> next;
 struct Event { uint32_t at=0,full=0,empty=0; bool seen=false,taken=false; };
 std::map<const void *,Event> events;
 void drawn(uint32_t sid) {
  if(!gap && lastDrawn && sid!=lastDrawn)next[lastDrawn]=sid;
  gap=false; lastDrawn=sid; serial++;
 }
 // A shared event's signal. true: nothing was drawn into the swapchain since this event's last signal, for an event that otherwise
 // follows drawing (one signalled more than once a frame is not taken).
 bool empty(const void *event) {
  Event &e=events[event];
  const bool none=e.seen && e.at==serial;
  e.seen=true; e.at=serial;
  if(!none){e.full++;return false;}
  e.empty++;
  if(e.full>=60 && e.full>=e.empty*4)e.taken=true;   // once: a long run of empty presents must not turn it off again
  return e.taken;
 }
 // The picture after the last drawn one in the ring (the one an empty present hands over); 0: not known.
 uint32_t target() const {auto it=next.find(lastDrawn);return it==next.end() || it->second==lastDrawn?0:it->second;}
 void filled(uint32_t sid) {lastDrawn=sid;}
 void skipped() {gap=true;}
};
// wakeboardd, the client's layer (asoft-stale): backboardd stamps a swapchain picture's surface at every write. A picture handed over
// again with the stamp it had when it was last composited holds what was already shown, from before the pictures shown since: the last
// picture that was new is composited instead, as long as nothing has written that one either.
struct Stale {
 uint32_t asked=0,good=0; bool stale=false,off=false; unsigned run=0; std::map<uint32_t,uint64_t> seen;
 // sid: the picture wakeboardd asks for, stamp: its surface's (0: none), goodStamp: the stamp now on `good`'s surface.
 // 0 composite the asked one; 1 composite `good`; 2 the asked one is old but `good` was written since: the asked one.
 int pick(uint32_t sid,uint64_t stamp,uint64_t goodStamp) {
  if(off)return 0;
  if(sid!=asked) {
   asked=sid; auto it=seen.find(sid);
   stale=stamp && it!=seen.end() && it->second==stamp && good && good!=sid;
  } else if(seen[sid]!=stamp)stale=false;
  seen[sid]=stamp;
  if(!stale){good=sid;run=0;return 0;}
  if(!goodStamp || goodStamp!=seen[good])return 2;
  if(++run>600){off=true;return 0;}   // ten seconds of old pictures only: the stamps are not to be trusted
  return 1;
 }
};
// ---- what the producer bound, frame by frame (asoft-frametrace=1, backboardd) ----
// The k19 run: three pictures in turn, every link drawn anew. Either the CPU bound three old states in turn, or it bound new ones and
// something else is old. A frame is what was bound at the draws and dispatches up to the commit that writes a link. A binding is one
// buffer range (or setBytes) as a draw saw it; its first 64 bytes are hashed when bound, at commit and when the GPU was done.
struct Bind { uint8_t stage=0,index=0; uint32_t enc=0,com=0,done=0; float f[64]={0};
 uint64_t pipe=0,at=0,from[6]={0}; };   // the pipeline, where the bytes are, the callers of the bind
struct Frame { std::vector<Bind> b; unsigned draws=0,hidden=0; };
// Ten returns of an older display picture within a second: what a dump is sent for.
struct Burst {
 uint32_t at[10]={0}; unsigned n=0;
 bool add(uint32_t ms) {at[n++%10]=ms;return n>=10 && ms-at[n%10]<=1000;}
};
// Rows of one dump from the newest frames (oldest first). A binding of a frame is "same" when the frame before bound those bytes too,
// "cycling" when not, but the frame three before did, and "new" otherwise (all by the bytes at commit).
//   Fb<d>Q n# k# s# c# w#     frames, and per frame: bindings, same, cycling, new
//   Fb<d>E e# a# h#          bindings changed between the draw and the commit, between the commit and the GPU's end; private buffers
//   Fb<d>d # # ...           draws and dispatches of the last frames
//   Fb<d>g s# i# c# w# e#    a stage (0 compute, 1 vertex, 2 fragment) and index: cycling, new, changed after the draw
//   Fb<d>v s# i# f# A B C    one of its values: the first 32-bit float that differs, in this frame and the two before
static inline std::vector<std::string> slotRows(unsigned dump,const std::vector<const Frame *> &h) {
 const std::string head=std::string("Fb")+kDigits[dump&63];
 std::vector<std::string> out; char line[128];
 auto say=[&](const char *text) {out.push_back((head+text).substr(0,kRowMost));};
 const size_t n=h.size();
 if(n<5){snprintf(line,sizeof line,"Q n%u short",(unsigned)n);say(line);return out;}
 struct Group { unsigned c=0,w=0,e=0; };
 std::map<uint32_t,Group> groups; unsigned k=0,same=0,cycle=0,fresh=0,changed=0,after=0,hidden=0;
 for(size_t i=3;i<n;i++) {
  std::set<uint32_t> one,three;
  for(const Bind &b:h[i-1]->b)one.insert(b.com);
  for(const Bind &b:h[i-3]->b)three.insert(b.com);
  hidden+=h[i]->hidden;
  for(const Bind &b:h[i]->b) {
   Group &g=groups[(uint32_t)b.stage<<8|b.index];
   k++;
   if(one.count(b.com))same++;
   else if(three.count(b.com)){cycle++;g.c++;}
   else {fresh++;g.w++;}
   if(b.enc!=b.com){changed++;g.e++;}
   if(b.done && b.done!=b.com)after++;
  }
 }
 const unsigned m=(unsigned)(n-3);
 snprintf(line,sizeof line,"Q n%u k%u s%u c%u w%u",(unsigned)n,k/m,same/m,cycle/m,fresh/m);say(line);
 snprintf(line,sizeof line,"E e%u a%u h%u",changed,after,hidden);say(line);
 std::string draws="d";
 for(size_t i=n>8?n-8:0;i<n;i++)draws+=" "+std::to_string(h[i]->draws);
 say(draws.c_str());
 std::vector<std::pair<uint32_t,Group>> order(groups.begin(),groups.end());
 std::stable_sort(order.begin(),order.end(),[](const std::pair<uint32_t,Group> &a,const std::pair<uint32_t,Group> &b) {
  if(a.second.c!=b.second.c)return a.second.c>b.second.c;
  if(a.second.e!=b.second.e)return a.second.e>b.second.e;
  return a.second.w>b.second.w;
 });
 unsigned said=0;
 for(const auto &g:order) {
  if(said>=8 || !(g.second.c+g.second.w+g.second.e))continue;
  said++;
  snprintf(line,sizeof line,"g s%u i%u c%u w%u e%u",g.first>>8,g.first&255,g.second.c,g.second.w,g.second.e);say(line);
 }
 // values: the k-th binding of a group in three frames running
 auto nth=[&](const Frame &f,uint32_t key,size_t want)->const Bind * {
  for(const Bind &b:f.b)if(((uint32_t)b.stage<<8|b.index)==key && !want--)return &b;
  return nullptr;
 };
 unsigned cycling=0,news=0;
 for(const auto &g:order) {
  const bool isCycle=g.second.c>0;
  if(isCycle?cycling>=5:(news>=3 || !g.second.w))continue;
  // the first of the group's bindings whose values differ between the newest three frames
  for(size_t at=0;;at++) {
   const Bind *a=nth(*h[n-1],g.first,at),*b=nth(*h[n-2],g.first,at),*c=nth(*h[n-3],g.first,at);
   if(!a || !b || !c)break;
   int j=0;while(j<16 && !memcmp(&a->f[j],&b->f[j],4) && !memcmp(&a->f[j],&c->f[j],4))j++;
   if(j==16)continue;
   snprintf(line,sizeof line,"v s%u i%u f%d %.4g %.4g %.4g",g.first>>8,g.first&255,j,(double)a->f[j],(double)b->f[j],(double)c->f[j]);say(line);
   (isCycle?cycling:news)++;
   break;
  }
 }
 return out;
}
// The signature of a slot that was not brought up to date: a float of one binding (the same pipeline, stage, index and ordinal in
// every frame) that repeats with period three over the newest nine frames and is not constant (A A B A A B, or A B C A B C). Ordinary
// motion, a clock or an anti-aliasing jitter of another period is not that. who: the callers and the pipeline's name, for one.
//   Fb<d>M n# k# p#            frames, bindings followed through all nine, of them with a periodic float
//   Fb<d>p s# i# o# f# x# e#   stage, index, ordinal; first float shown, periodic floats, frames of nine patched after the draw
//   Fb<d>q A B C               that float in the newest frame and the two before
//   Fb<d>a A B C               where the three were bound (the low 32 bits of the addresses: the ring's slots)
//   Fb<d>l name / Fb<d>c f f   the pipeline's label; the bind's callers
//   Fb<d>z off X end Y         the float's byte offset, and where the next bound bytes of the newest frame start (0: none above).
//                              off >= end: the float is past the block, the finding is the neighbour's.
// Poison (asoft-framepoison=1): does the CPU write the float at all, or does the ring slot only keep what it had?
//   Fb<d>Z a=X w# l# v#        after the GPU was done with a frame the float was set to 12345.678; at the next bind of that address:
//                              w times the CPU had written another value (v: the last), l times the pattern was left (not written).
static const uint32_t kPoison=0x4640e6b7u;
struct Poison {
 struct At { uint32_t rounds=0,written=0,left=0; bool pending=false; float last=0; };
 std::map<uint64_t,At> at;
 void arm(uint64_t a) {if(at.size()<24)at[a];}
 // a bind's bytes [p,p+n), at its draw
 void seen(const uint8_t *p,size_t n) {
  for(auto it=at.lower_bound((uint64_t)(uintptr_t)p);it!=at.end() && it->first+4<=(uint64_t)(uintptr_t)p+n;++it) {
   At &x=it->second;if(!x.pending)continue;
   uint32_t u;memcpy(&u,p+(it->first-(uint64_t)(uintptr_t)p),4);
   if(u==kPoison)x.left++;else{x.written++;memcpy(&x.last,&u,4);}
   x.pending=false;
  }
 }
 // the same bytes, after the GPU is done with them
 void done(uint8_t *p,size_t n) {
  for(auto it=at.lower_bound((uint64_t)(uintptr_t)p);it!=at.end() && it->first+4<=(uint64_t)(uintptr_t)p+n;++it) {
   At &x=it->second;if(x.pending || x.rounds>=16)continue;
   memcpy(p+(it->first-(uint64_t)(uintptr_t)p),&kPoison,4);
   x.pending=true;x.rounds++;
  }
 }
};
static inline std::vector<std::string> poisonRows(unsigned dump,const Poison &p) {
 std::vector<std::string> out;char line[128];
 for(const auto &a:p.at) {
  snprintf(line,sizeof line,"Fb%cZ a=%08x w%u l%u v%.6g",kDigits[dump&63],(unsigned)a.first,a.second.written,a.second.left,(double)a.second.last);
  out.push_back(std::string(line).substr(0,kRowMost));
 }
 return out;
}
struct Who { std::string pipe,from; };
static inline std::vector<std::string> periodRows(unsigned dump,const std::vector<const Frame *> &h,const std::function<Who(const Bind &)> &who,std::vector<uint64_t> *slots=nullptr) {
 const std::string head=std::string("Fb")+kDigits[dump&63];
 std::vector<std::string> out; char line[128];
 auto say=[&](const std::string &text) {out.push_back((head+text).substr(0,kRowMost));};
 const size_t n=h.size();
 if(n<9){snprintf(line,sizeof line,"M n%u short",(unsigned)n);say(line);return out;}
 typedef std::tuple<uint64_t,uint32_t,uint32_t> Key;   // pipeline, stage<<8|index, ordinal
 std::vector<std::map<Key,const Bind *>> of(9);
 for(size_t i=0;i<9;i++) {
  std::map<std::pair<uint64_t,uint32_t>,uint32_t> next;
  for(const Bind &b:h[n-1-i]->b) {   // of[0] is the newest
   const uint32_t where=(uint32_t)b.stage<<8|b.index;
   of[i][Key(b.pipe,where,next[{b.pipe,where}]++)]=&b;
  }
 }
 struct Found { Key key; const Bind *v[3]; unsigned f,floats,patched; float size; };
 std::vector<Found> found; unsigned followed=0;
 for(const auto &first:of[0]) {
  const Bind *v[9]; bool all=true;
  for(size_t i=0;i<9 && all;i++){auto it=of[i].find(first.first);all=it!=of[i].end();if(all)v[i]=it->second;}
  if(!all)continue;
  followed++;
  Found x={first.first,{v[0],v[1],v[2]},0,0,0,-1.f};
  for(unsigned j=0;j<64;j++) {
   auto bits=[&](size_t i){uint32_t u;memcpy(&u,&v[i]->f[j],4);return u;};
   if(bits(0)==bits(1) && bits(0)==bits(2))continue;
   bool three=true;for(size_t i=0;i<6 && three;i++)three=bits(i)==bits(i+3);
   if(!three)continue;
   x.floats++;
   // the float shown: the largest step among values that look like numbers (a position, not an id's bits)
   const float a=v[0]->f[j],b=v[1]->f[j],c=v[2]->f[j];
   auto plain=[](float q){const float m=q<0?-q:q;return q==0.f || (m>1e-6f && m<1e6f);};
   float size=0;if(plain(a) && plain(b) && plain(c)){const float p=a>b?a-b:b-a,q=a>c?a-c:c-a;size=p>q?p:q;}
   if(size>x.size){x.size=size;x.f=j;}
  }
  if(!x.floats)continue;
  for(size_t i=0;i<9;i++)x.patched+=v[i]->enc!=v[i]->com;
  found.push_back(x);
 }
 std::stable_sort(found.begin(),found.end(),[](const Found &a,const Found &b){return a.size>b.size;});
 snprintf(line,sizeof line,"M n%u k%u p%u",(unsigned)n,followed,(unsigned)found.size());say(line);
 std::set<std::pair<uint64_t,uint32_t>> said;   // one a pipeline and stage
 unsigned shown=0;
 for(const Found &x:found) {
  if(shown>=8 || !said.insert({std::get<0>(x.key),std::get<1>(x.key)}).second)continue;
  shown++;
  const uint32_t where=std::get<1>(x.key);
  snprintf(line,sizeof line,"p s%u i%u o%u f%u x%u e%u",where>>8,where&255,std::get<2>(x.key),x.f,x.floats,x.patched);say(line);
  snprintf(line,sizeof line,"q %.6g %.6g %.6g",(double)x.v[0]->f[x.f],(double)x.v[1]->f[x.f],(double)x.v[2]->f[x.f]);say(line);
  snprintf(line,sizeof line,"a %08x %08x %08x",(unsigned)x.v[0]->at,(unsigned)x.v[1]->at,(unsigned)x.v[2]->at);say(line);
  const Who w=who(*x.v[0]);
  say("l "+w.pipe);
  say("c "+w.from);
  uint64_t end=0;   // the next bound bytes above the newest frame's
  for(const Bind &b:h[n-1]->b)if(b.at>x.v[0]->at && (!end || b.at-x.v[0]->at<end))end=b.at-x.v[0]->at;
  snprintf(line,sizeof line,"z off %x end %x",x.f*4,(unsigned)end);say(line);
  if(slots && (!end || x.f*4<end))for(size_t i=0;i<3;i++)slots->push_back(x.v[i]->at+4*x.f);
 }
 return out;
}
// The texture flow (backboardd): every pass of a frame with what it wrote, and every sampled texture that was rendered before with its
// age, the frames since it was last written (0: this frame). A frame ends at the commit that writes a link.
//   Fb<d>w S.mmm m N                wall clock (gettimeofday) and the guest's millisecond clock, taken together
//   Fb<d>f N d d d...               the millisecond the oldest frame ended, then the steps to each later one
//   Fb<d>y n# k# r# a# e#           frames; sampled places; of them taking turns between textures; of those with an age of 2 or more;
//                                   places with one texture nobody wrote for 2 frames or more (a static picture, or a frozen one)
//   Fb<d>x p# s# i# A B C a x y z   a place taking turns: pass, stage (0 compute 1 vertex 2 fragment), index (255: useResource);
//                                   the texture in the newest frame and the two before (s#: an IOSurface), and their ages
//   Fb<d>k p# ID n# < T:a ...       the chain back from the link's pass: the pass, what it wrote, its draws, what it sampled
//   Fb<d>o p# c A B C n a b c       the pass with the most draws: its target and draws in the three newest frames
//   Fb<d>b n# d# e#                 command buffers of the eight frames before the newest two: in passes, finished, failed
//   Fb<d>h n# o# A+B                render targets placed in placement heaps, overlapping pairs, the first ones
struct TexPass { uint32_t id=0,depth=0,draws=0; bool link=false; std::vector<uint32_t> out; };
struct TexUse { uint64_t pipe; uint16_t pass; uint8_t stage,index; uint32_t tex,age; };
struct TexFrame { uint32_t frame=0,ms=0,cbs=0,done=0,err=0; std::vector<TexPass> passes; std::vector<TexUse> uses; };
struct TexPlace { uint64_t heap,off,size; };
static const uint32_t kSurface=0x80000000u;
static inline std::string texName(uint32_t id) {
 char s[16];if(!id)return "-";
 snprintf(s,sizeof s,id&kSurface?"s%u":"%u",id&~kSurface);return s;
}
static inline std::vector<std::string> heapRows(unsigned dump,const std::map<uint32_t,TexPlace> &places) {
 unsigned over=0;std::string named;
 for(auto a=places.begin();a!=places.end();++a)for(auto b=std::next(a);b!=places.end();++b)
  if(a->second.heap==b->second.heap && a->second.off<b->second.off+b->second.size && b->second.off<a->second.off+a->second.size && over++<3)
   named+=" "+texName(a->first)+"+"+texName(b->first);
 char line[64];snprintf(line,sizeof line,"Fb%ch n%u o%u",kDigits[dump&63],(unsigned)places.size(),over);
 return {(line+named).substr(0,kRowMost)};
}
static inline std::vector<std::string> texRows(unsigned dump,const std::vector<const TexFrame *> &h,uint64_t wallMs,uint32_t nowMs) {
 const std::string head=std::string("Fb")+kDigits[dump&63];
 std::vector<std::string> out;char line[160];
 auto say=[&](const std::string &text) {out.push_back((head+text).substr(0,kRowMost));};
 snprintf(line,sizeof line,"w %llu.%03u m %u",(unsigned long long)(wallMs/1000),(unsigned)(wallMs%1000),nowMs);say(line);
 const size_t n=h.size();
 for(size_t i=0;i<n;) {   // the frames' times
  std::string row="f "+std::to_string(h[i]->ms);
  uint32_t last=h[i]->ms;
  for(i++;i<n && row.size()<36;i++){row+=" "+std::to_string(h[i]->ms-last);last=h[i]->ms;}
  say(row);
 }
 if(n<9){snprintf(line,sizeof line,"y n%u short",(unsigned)n);say(line);return out;}
 // the sampled places of the nine newest frames, newest first
 typedef std::tuple<uint64_t,uint32_t,uint32_t> Key;   // pipeline (or pass), stage<<8|index, ordinal
 std::map<Key,std::vector<const TexUse *>> places;
 for(size_t i=0;i<9;i++) {
  std::map<std::pair<uint64_t,uint32_t>,uint32_t> next;
  for(const TexUse &u:h[n-1-i]->uses) {
   const uint64_t who=u.pipe?u.pipe:u.pass;const uint32_t where=(uint32_t)u.stage<<8|u.index;
   auto &p=places[Key(who,where,next[{who,where}]++)];
   p.resize(9,nullptr);p[i]=&u;
  }
 }
 unsigned k=0,rotating=0,old=0,still=0;
 std::vector<std::pair<uint32_t,const std::vector<const TexUse *> *>> turns;
 for(const auto &pl:places) {
  const auto &p=pl.second;
  if(!p[0] || !p[1] || !p[2])continue;
  k++;
  uint32_t oldest=0;bool differ=false;
  for(const TexUse *u:p)if(u){oldest=std::max(oldest,u->age);differ=differ || u->tex!=p[0]->tex;}
  if(!differ){if(p[0]->age>=2)still++;continue;}
  rotating++;
  if(oldest>=2)old++;
  if(oldest)turns.push_back({oldest,&p});
 }
 std::stable_sort(turns.begin(),turns.end(),[](const std::pair<uint32_t,const std::vector<const TexUse *> *> &a,
   const std::pair<uint32_t,const std::vector<const TexUse *> *> &b){return a.first>b.first;});
 snprintf(line,sizeof line,"y n%u k%u r%u a%u e%u",(unsigned)n,k,rotating,old,still);say(line);
 std::set<std::string> said;unsigned shown=0;
 for(const auto &t:turns) {
  const auto &p=*t.second;
  const std::string what=texName(p[0]->tex)+" "+texName(p[1]->tex)+" "+texName(p[2]->tex)+" a"+
   std::to_string(p[0]->age)+" "+std::to_string(p[1]->age)+" "+std::to_string(p[2]->age);
  if(shown>=14 || !said.insert(what).second)continue;
  shown++;
  snprintf(line,sizeof line,"x p%u s%u i%u ",p[0]->pass,p[0]->stage,p[0]->index);say(line+what);
 }
 // the chain back from the link, newest frame
 const TexFrame &f=*h[n-1];
 std::vector<size_t> todo;std::set<size_t> seen;
 for(size_t i=0;i<f.passes.size();i++)if(f.passes[i].link)todo.push_back(i);
 if(todo.empty())say("k none");
 for(size_t at=0;at<todo.size() && at<16;at++) {
  const size_t i=todo[at];
  if(!seen.insert(i).second)continue;
  const TexPass &p=f.passes[i];
  snprintf(line,sizeof line,"k p%u %s n%u <",(unsigned)i,texName(p.id?p.id:p.out.empty()?p.depth:p.out[0]).c_str(),p.draws);
  std::string row=line;std::set<uint32_t> in;unsigned rows=0;
  for(const TexUse &u:f.uses) {
   if(u.pass!=i || u.tex==p.id || !in.insert(u.tex).second)continue;
   const std::string one=" "+texName(u.tex)+":"+std::to_string(u.age);
   if(head.size()+row.size()+one.size()>kRowMost){if(rows<2)say(row);rows++;row="k p"+std::to_string(i)+" +";}
   row+=one;
   for(size_t w=i;w-->0;) {   // who wrote it in this frame, before this pass
    const TexPass &q=f.passes[w];
    if(q.id==u.tex || q.depth==u.tex || std::find(q.out.begin(),q.out.end(),u.tex)!=q.out.end()){todo.push_back(w);break;}
   }
  }
  if(rows<2)say(row);
 }
 // the pass with the most draws
 std::string ids,draws;size_t main=0;
 for(size_t i=0;i<f.passes.size();i++)if(f.passes[i].draws>f.passes[main].draws)main=i;
 for(size_t i=0;i<3;i++) {
  const TexFrame &g=*h[n-1-i];size_t m=0;
  for(size_t j=0;j<g.passes.size();j++)if(g.passes[j].draws>g.passes[m].draws)m=j;
  ids+=" "+(g.passes.empty()?std::string("-"):texName(g.passes[m].id));
  draws+=" "+std::to_string(g.passes.empty()?0:g.passes[m].draws);
 }
 say("o p"+std::to_string(main)+" c"+ids+" n"+draws);
 unsigned cbs=0,done=0,err=0;
 for(size_t i=n>10?n-10:0;i+2<n;i++){cbs+=h[i]->cbs;done+=h[i]->done;err+=h[i]->err;}
 snprintf(line,sizeof line,"b n%u d%u e%u",cbs,done,err);say(line);
 return out;
}
}  // namespace asoft_ft
