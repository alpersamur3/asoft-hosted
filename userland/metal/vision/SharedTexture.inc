// visionOS: shared textures for wakeboardd (the compositor server). Inserted by stage-vision.py before NBDeviceMethods in
// NativeBridgeMetalFrontend.mm; the device methods that go with it (SharedTextureDevice.inc) are inserted into NBDeviceMethods.
//
// wakeboardd makes every swapchain texture, display-tap texture and HMD transition texture with -newSharedTextureWithDescriptor:
// (storage Private, MTLTextureType2D or 2DArray, a colour format or Depth32Float, the usage its client asked), names its owner with
// -setOwnerWithIdentity: (zero is success) and hands the texture to its client through -iosurface, or -isShareable and
// -newSharedTextureHandle's -ioSurface. The runtime makes a texture over an IOSurface only for a 2D, one-level, one-sample, one-slice
// colour texture (Gap::TextureOverBuffer), so:
//   - such a descriptor is made over a new IOSurface (rows of 64 bytes, the surface's own pages are the texels, as for Core
//     Animation's surfaces) and -iosurface answers it;
//   - any other (an array, a depth or stencil format, multisampled, with levels) is a plain texture of the device, with an IOSurface of
//     the size of its slices stacked kept beside it (CPU-visible, never the GPU's texels): -isShareable and -newSharedTextureHandle
//     answer that surface. Told once, as a harmless note ("shared texture served ...").
// The surface carries the descriptor it was made for (property AsoftMTLTexture), so -newSharedTextureWithHandle: in another process
// makes the same texture over the same pages.
static bool sharedDepthStencil(NSUInteger format) {return format==250 || format==252 || format==253 || format==255 || format==260 || format==261;}
// Bytes of a texel (a stencil, depth or colour format of one texel an element); 0: the layout is not known here.
static NSUInteger sharedBytesPerTexel(NSUInteger format) {
 switch(format) {
  case 1: case 10: case 11: case 12: case 13: case 14: case 253: return 1;
  case 20: case 22: case 23: case 24: case 25: case 30: case 31: case 32: case 33: case 34: case 40: case 41: case 42: case 43: case 250: return 2;
  case 53: case 54: case 55: case 60: case 62: case 63: case 64: case 65: case 70: case 71: case 72: case 73: case 74: case 80: case 81:
  case 90: case 91: case 92: case 93: case 94: case 252: case 255: return 4;
  case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115: case 260: return 8;
  case 123: case 124: case 125: return 16;
 }
 return 0;
}
static uint32_t sharedFourcc(NSUInteger format) {
 if(format==80 || format==81)return 0x42475241;   // 'BGRA'
 if(format==115)return 0x52476841;                // 'RGhA'
 return 0;
}
#define NB_SHARED_NOTE(...) do{static std::atomic<int> sharedTold{0};if(sharedTold.fetch_add(1)<6)NBLOG(__VA_ARGS__);}while(0)
static const char kSharedSurfaceKey=0;
// Who called: the image file's last 10 characters and the offset in it, then the nearest symbol (dladdr), as one short note.
// The texture shapes served over an IOSurface's pages: 2D, and a 2D array of one slice (the same image, one layer; visionOS's swapchain
// textures are all f81/f252 2DArray length 1), of one level and one sample, a colour format.
static bool sharedGpuShape(NSUInteger type,NSUInteger arrayLength,NSUInteger samples,NSUInteger levels,NSUInteger format) {
 return (type==MTLTextureType2D || type==MTLTextureType2DArray) && arrayLength<=1 && samples<=1 && levels<=1 && !sharedDepthStencil(format);
}

// A texture made smaller than asked (visionShrunkTexture) keeps the asked size as its virtual one: it reports it, and a replaceRegion of
// the asked size (wakeboardd's logo sheet, 8184x8184, uploaded whole) is averaged down into the texture it has, by whole factors.
// Only four-byte colour formats; anything else is left to the runtime's own refusal.
static bool visionWake();
static bool visionCensusOn();
static bool visionIcoOn();
static void visionProbe(NBTexture *t,int kind);
static bool visionPbWant(id tex,int n);
static void visionMipWrite(id texture,char kind,NSUInteger level);
static void visionShareDirty(id texture);
static void visionShareRows(const char *when);
static void visionShareGpu(id buffer,id texture);
static void visionShareDone(id buffer);
static size_t shareNeed(MTLTextureDescriptor *d);
static void visionMipSeen(id encoder,id texture);
static void visionMipRepair(id encoder);
static void visionPbBegin(id encoder,MTLRenderPassDescriptor *d,int n);
static void visionPbAfter(id encoder);
static void visionLogoMips(NBTexture *t);
static bool visionVirtualReplace(id texture,MTLRegion r,uint64_t slice,const void *bytes,NSUInteger row) {
 NBTexture *t=(NBTexture *)texture;
 const NmbTextureDescriptor real=t.descriptor;
 if(!bytes || !real.width || !real.height || t.virtualWidth<real.width || t.virtualHeight<real.height || r.size.depth>1)return false;
 if(sharedBytesPerTexel((NSUInteger)real.format)!=4)return false;
 const uint64_t fx=(t.virtualWidth+real.width-1)/real.width,fy=(t.virtualHeight+real.height-1)/real.height;
 if(row<r.size.width*4)return false;
 const uint64_t ox=r.origin.x/fx,oy=r.origin.y/fy;
 uint64_t ow=(r.size.width+fx-1)/fx,oh=(r.size.height+fy-1)/fy;
 if(ox>=real.width || oy>=real.height)return false;
 if(ox+ow>real.width)ow=real.width-ox;
 if(oy+oh>real.height)oh=real.height-oy;
 std::vector<uint8_t> out((size_t)ow*oh*4);
 const uint8_t *source=(const uint8_t *)bytes;
 for(uint64_t y=0;y<oh;y++) {
  const uint64_t y0=y*fy,y1=std::min<uint64_t>(y0+fy,r.size.height);
  for(uint64_t x=0;x<ow;x++) {
   const uint64_t x0=x*fx,x1=std::min<uint64_t>(x0+fx,r.size.width);
   uint32_t sum[4]={0,0,0,0};uint32_t n=0;
   for(uint64_t sy=y0;sy<y1;sy++) {
    const uint8_t *line=source+sy*row+x0*4;
    for(uint64_t sx=x0;sx<x1;sx++,line+=4){sum[0]+=line[0];sum[1]+=line[1];sum[2]+=line[2];sum[3]+=line[3];n++;}
   }
   uint8_t *o=&out[((size_t)y*ow+x)*4];
   if(n){for(int c=0;c<4;c++)o[c]=(uint8_t)((sum[c]+n/2)/n);}
  }
 }
 const uint64_t region[6]={ox,oy,0,ow,oh,1};
 static std::atomic<int> told{0};
 if(told.fetch_add(1)<4)NBLOG(@"native-metal: txvr %lux%lu -> %lux%lu of %lux%lu",(unsigned long)r.size.width,(unsigned long)r.size.height,(unsigned long)ow,(unsigned long)oh,
                              (unsigned long)real.width,(unsigned long)real.height);
 const bool replaced=nmb_texture_replace(t.handle,region,0,slice,out.data(),ow*4,0,(uint64_t)ow*oh*4);
 static std::atomic<int> probed{0};
 if(replaced && visionCensusOn() && visionWake() && probed.fetch_add(1)==0){visionProbe(t,2);visionLogoMips(t);}
 return replaced;
}

// Which textures are made over a surface (newTextureWithDescriptor:iosurface:plane:), once a shape: G made, R refused at step.
// Facts first: kind, format, type, size, usage, the surface's fourcc, planes and size, the plane asked for.
static void visionSurfaceNote(char kind,MTLTextureDescriptor *d,IOSurfaceRef surface,NSUInteger plane,uint32_t step) {
 if(!d || (kind!='R' && !visionCensusOn()))return;   // kit 56: a refusal is still said
 static std::mutex lock;static std::vector<uint64_t> seen;
 uint64_t key=1469598103934665603ull;
 const uint64_t parts[]={(uint64_t)kind,(uint64_t)d.pixelFormat,(uint64_t)d.textureType,(uint64_t)d.width,(uint64_t)d.height,(uint64_t)d.usage,
                         surface?(uint64_t)IOSurfaceGetPixelFormat(surface):0,(uint64_t)plane,step};
 for(uint64_t part:parts)key=(key^part)*1099511628211ull;
 {
  std::lock_guard<std::mutex> guard(lock);
  if(seen.size()>=32 || std::find(seen.begin(),seen.end(),key)!=seen.end())return;
  seen.push_back(key);
 }
 const uint32_t fourcc=surface?IOSurfaceGetPixelFormat(surface):0;
 NBLOG(@"native-metal: tos %c f%lu t%lu %lux%lu u%lx s%c%c%c%c p%lu/%lu %lux%lu%s%u",kind,(unsigned long)d.pixelFormat,(unsigned long)d.textureType,(unsigned long)d.width,
       (unsigned long)d.height,(unsigned long)d.usage,(char)(fourcc>>24),(char)(fourcc>>16),(char)(fourcc>>8),(char)fourcc,(unsigned long)plane,
       surface?(unsigned long)IOSurfaceGetPlaneCount(surface):0ul,surface?(unsigned long)IOSurfaceGetWidth(surface):0ul,
       surface?(unsigned long)IOSurfaceGetHeight(surface):0ul,kind=='R'?" step":"",kind=='R'?step:0u);
}

// ---- kit 12: pixel truth in wakeboardd. Every note is at most 45 characters (the problem rows keep 18 at the start and 27 at the end).
// px: the 5x5 grid of a render target's texels, read three ways (cpu: the surface's memory as the kernel's present path copies it, cpf:
// the same after the CPU cache lines of the rows are flushed, gpu: the runtime's own readback), once per class at 2, 6, 14, 30, 62 s.
// rp: one render-pass shape, once: its colour 0 texture, load/store/clear, draws, and the textures bound for the fragment stage at its
// first draw (S stx = shared 2D array over a surface, T tos = a 2D texture over a surface, P plain; the number is the width).
static bool visionWake() {
 static const bool wake=[]{const char *program=getprogname();const bool on=program && (!strcmp(program,"wakeboardd") || !strcmp(program,"backboardd"));
  if(visionCensusOn())NBLOG(@"native-metal: wk %s %d",program?program:"?",on?1:0);return on;}();
 return wake;
}
static const char *visionKind(id texture) {
 if(![texture isKindOfClass:[NBTexture class]])return "other";
 NBTexture *t=(NBTexture *)texture;
 if(!t.surface)return "plain";
 return t.descriptor.type==MTLTextureType2DArray?"stx":"tos";
}
static char visionKindLetter(id texture) {
 const char *kind=visionKind(texture);
 return kind[0]=='s'?'S':kind[0]=='t'?'T':kind[0]=='p'?'P':'O';
}
static void visionHex(const uint8_t *p,MTLPixelFormat format,char out[9]);
static id<MTLTexture> sharedTextureOn(id<MTLDevice> device,MTLTextureDescriptor *d,IOSurfaceRef surface,bool gpu);
static std::atomic<int> gRpLines{0},gRpSeq{0},gPxLines{0},gPxSeq{0},gMiscLines{0},gBoundRounds{0},gRpbSeen{0},gStLines{0};
// kit 16: the layer-table fix of the display composite is on unless this file exists (the switch).
static bool visionFixOff() {static const bool off=access("/private/var/ngpu/debug/vision-fix-off",F_OK)==0;return off;}
static std::atomic<int> gPassN[2];          // passes begun into a tos (0) and an stx (1) texture, all of them
static std::atomic<double> gClrAlpha[2];    // the clear alpha of the last one
static std::mutex gBoundLock;
static NSArray *gBoundTos;                  // the textures bound (any path) in the last pass into a tos texture
static NSString *visionTexDesc(id t) {
 if(!t || t==(id)[NSNull null])return @"nil";
 return [NSString stringWithFormat:@"%c%lu",visionKindLetter(t),(unsigned long)([t respondsToSelector:@selector(width)]?[(id<MTLTexture>)t width]:0)];
}
// ---- kit 21: the pass census of backboardd and RealityLauncher. Three windows of the process's own render-pass count: A passes 2000-2400,
// B 20000-20400, C 101-500 (the start; RealityLauncher may never reach A). Per distinct colour-0 target one row set: its shape, the passes,
// draws, vertices (count*instances) and instances, the first 6 distinct vertex/fragment function pairs; the compute dispatches and blit copies
// of the window (by function name / by destination); the pipelines made and refused; refused command buffers; passes with a render target
// array length above 1; pipelines made with a vertex amplification count above 1. Rows: "cen<W><ord> ..." (every row at most 46 characters).
static NSString *visionClip(NSString *text,NSUInteger room);
static bool visionPlainColour(id texture);
static int visionPeek(id<MTLTexture> t,const char *tag);
static void visionPeekTexels(id<MTLTexture> t,int ord,const double *vp);
static bool visionCen() {
 static const bool on=[]{const char *p=getprogname();return p && (!strcmp(p,"backboardd") || !strcmp(p,"RealityLauncher") || !strcmp(p,"RealityEnvironment") || !strcmp(p,"MobileSafari"));}();
 return on && visionCensusOn();
}
@interface VCen : NSObject {
@public
 int win;NSString *key;NSString *cv,*cf;NSMutableArray *names;uint64_t draws,verts,inst;NBTexture *tex;
 double vpx,vpy,vpw,vph;NSString *sc,*ds,*cull,*sref;
 int vsrc,store,cmpDone;NSMutableDictionary *ftex;
 int arr,ampN,ampNull,ampDraws,ampSeen;uint32_t ampMap[4];NSString *dinfo;   // kit 36
 id dtex;NSMutableArray *utex;NSMutableString *fbuf;int nsamp,nubuf;   // kit 37: textures made resident by useResource, fragment buffers, fragment samplers
}
@end
@implementation VCen
@end
struct CenTarget {std::string desc;int ord=0;uint64_t passes=0,draws=0,verts=0,inst=0;std::vector<std::string> names;bool rb=false;};
struct CenWin {std::map<std::string,CenTarget> map;int next=0;uint64_t dispatches=0,blits=0;std::map<std::string,uint64_t> cp,bd;bool emitted=false;};
static std::mutex gCenLock;
static std::mutex gLastLock;static std::map<uintptr_t,std::string> gLastW;static std::map<uintptr_t,std::vector<std::string>> gDepthHist;
static CenWin gCenWin[5];                       // 0 A, 1 B, 2 C, 3 D, 4 E (kit 36: only its fragment-texture rows are kept)
static std::atomic<int> gCenPass{0},gCenCur{-1};
static std::atomic<uint64_t> gCenPipe[2][2],gCenKept,gCenAmp,gCenRefuse,gCenRta2,gCenMip,gCenDskip,gMipOk;
static std::atomic<uint64_t> gMipStale{0},gMipFix{0};   // kit 43
extern "C" uint64_t nmb_function_dtm_overrides(void);   // kit 51: functions given DisableTriangleMerging false
static std::atomic<uint64_t> gCtx{0},gCtxNil{0},gPnullDistinct{0};   // kit 49: compressed-format textures asked / refused; distinct null pipelines
static std::atomic<uint64_t> gCskip{0},gPnull{0},gPskip{0};   // kit 46: compute dispatches dropped, pipelines answered null, draws they skipped   // [render/compute][made/refused]
extern "C" bool nmb_device_attach_probe(NmbDevice *device,uint64_t *out);
extern "C" void nmb_amplified_draw_counts(uint64_t *out);
extern "C" bool nmb_texture_usage_probe(NmbTexture *texture,uint64_t *out);
extern "C" size_t nmb_texture_format_report(NmbTexture *texture,char *out,size_t size);
static std::atomic<uint64_t> gPrefuse,gPrefuseDraws,gPrefuseCalls;
// ---- kit 31: what CoreRE asks and is told ----
// sel<k>: every selector the objects lack (answered nil), whole, with how often it was sent. fam<k>: each GPU family a caller (image) asked supportsFamily:
// for, the answer, how often. cap: what the device answers a renderer branches on. pr<k>: the reflection the first material pipelines answered.
// icb: newIndirectCommandBufferWithDescriptor: asks. Switch asoft-fam=N (or /private/var/ngpu/debug/fam-N): CoreRE alone is told Apple4..AppleN.
static void visionRows(const char *tag,int k,const char *label,const std::string &text,int maxRows);
static std::mutex gMissLock;static std::map<std::string,uint64_t> gMissCount;
static void visionMissingCall(const char *cls,const char *sel) {
 if(!visionCensusOn())return;
 std::lock_guard<std::mutex> g(gMissLock);
 if(gMissCount.size()<64 || gMissCount.count(std::string(cls)+" "+sel))gMissCount[std::string(cls)+" "+sel]++;
}
static std::mutex gFamLock;static std::map<std::pair<std::string,long>,uint64_t> gFamAsked;static std::map<void *,std::string> gFamImage;
static std::map<void *,uintptr_t> gFamOffset;static std::map<std::pair<std::string,long>,std::vector<uintptr_t>> gFamSites;
static std::string visionImageOf(void *address) {   // gFamLock held
 auto it=gFamImage.find(address);
 if(it!=gFamImage.end())return it->second;
 Dl_info info;std::string name="?";uintptr_t off=0;
 if(dladdr(address,&info) && info.dli_fname){const char *b=strrchr(info.dli_fname,'/');name=b?b+1:info.dli_fname;if(name.size()>16)name=name.substr(0,16);off=(uintptr_t)address-(uintptr_t)info.dli_fbase;}
 if(gFamImage.size()<4096){gFamImage.emplace(address,name);gFamOffset.emplace(address,off);}
 return name;
}
static int visionFamTarget(void);
static void visionFamilyNote(void *address,long family) {
 if(!visionCensusOn() || (!visionCen() && !visionWake()))return;
 std::lock_guard<std::mutex> g(gFamLock);
 const std::string image=visionImageOf(address);
 gFamAsked[{image,family}]++;
 auto &sites=gFamSites[{image,family}];
 if(sites.size()<12){const uintptr_t off=gFamOffset.count(address)?gFamOffset[address]:0;if(std::find(sites.begin(),sites.end(),off)==sites.end())sites.push_back(off);}
}
static bool visionFamClaim(void *address,long family) {
 const bool inRange=family>=1004 && family<=1010;
 if(!inRange && family!=3003 && family!=5001)return false;
 const int claim=visionFamTarget();   // asoft-fam=N: Apple4..AppleN are YES (default 7; 0 = the old answers), Common3 from Apple4, Metal3 from Apple7
 if(!claim)return false;
 {std::lock_guard<std::mutex> g(gFamLock);const std::string image=visionImageOf(address);
  if(image=="RenderBox")return false;   // RenderBox keeps its Apple3-and-above NO
  if(image!="CoreRE" && !visionOn("fam-all"))return false;}   // other images keep the old answers (asoft-fam-all=1: every image)
 if(inRange){if(family==1004 && !visionOn("tile"))return false;return family<=1000+claim;}   // Apple4 stays NO: asoft-tile=1 claims it (CoreRE then takes its tile-shader paths)
 if(family==3003)return claim>=4;
 return claim>=7 && visionOn("metal3");   // Metal3 only with asoft-metal3=1 / metal3-on: mesh shaders and function pointers are not served
}
// The switches (asoft-<name>=<value>) are read from the kernel's boot-args (sysctl kern.bootargs) and from the text file /private/var/ngpu/debug/switches
// (the same tokens, space or newline separated: no 511-character limit, no rebuild); <name>-off and <name>-on files in the same folder are read too.
static const std::string &visionSwitchText(void) {
 static const std::string text=[]{
  std::string all;
  char args[1024]={0};size_t size=sizeof args;
  if(!sysctlbyname("kern.bootargs",args,&size,NULL,0))all=std::string(" ")+args+" ";
  if(FILE *f=fopen("/private/var/ngpu/debug/switches","r")){char buf[2048];size_t n=fread(buf,1,sizeof buf-1,f);buf[n]=0;fclose(f);for(size_t i=0;i<n;i++)if(buf[i]=='\n'||buf[i]=='\r'||buf[i]=='\t')buf[i]=' ';all+=" ";all+=buf;all+=" ";}
  return all;}();
 return text;
}
static bool visionToken(const char *token) {   // the whole token, not a prefix of a longer one
 const std::string &all=visionSwitchText();
 const std::string key=std::string(" ")+token+" ";
 return all.find(key)!=std::string::npos;
}
static int visionFamTarget(void) {   // asoft-fam=N: CoreRE is told Apple4..AppleN (default 7; 0 = the old answers; up to 10)
 static const int target=[]{
  for(int n=10;n>=0;n--){char key[24],file[64];snprintf(key,sizeof key,"asoft-fam=%d",n);snprintf(file,sizeof file,"/private/var/ngpu/debug/fam-%d",n);
   if(visionToken(key) || access(file,F_OK)==0)return n;}
  return ASOFT_FAM_DEFAULT_TOKEN;}();
 return target;
}
static bool visionOff(const char *name) {
 static std::mutex lock;static std::map<std::string,bool> known;
 std::lock_guard<std::mutex> g(lock);
 auto it=known.find(name);
 if(it!=known.end())return it->second;
 char key[48],file[96];snprintf(key,sizeof key,"asoft-%s=0",name);snprintf(file,sizeof file,"/private/var/ngpu/debug/%s-off",name);
 const bool off=visionToken(key) || access(file,F_OK)==0;
 known[name]=off;
 return off;
}
static bool visionOn(const char *name) {
 static std::mutex lock;static std::map<std::string,bool> known;
 std::lock_guard<std::mutex> g(lock);
 auto it=known.find(name);
 if(it!=known.end())return it->second;
 char key[48],file[96];snprintf(key,sizeof key,"asoft-%s=1",name);snprintf(file,sizeof file,"/private/var/ngpu/debug/%s-on",name);
 const bool on=visionToken(key) || access(file,F_OK)==0;
 known[name]=on;
 return on;
}
static bool visionDiag() {static const bool on=visionOn("diag");return on;}   // kit 42: asoft-diag=1: the census's per-draw dumps (window E, ew, fx, cmp, dz)
static bool visionProbeOn() {static const bool on=visionOn("probe");return on;}   // kit 42: asoft-probe=1: the draw search of kit 40 (it skips draws)
// kit 56: the one-time and periodic census and read-back rows, and the work behind them, only with asoft-census=1 (or census-on);
// asoft-diag=1 and asoft-probe=1 ask for dumps the census carries, so they turn it on too. Functional work never asks.
static bool visionCensusOn() {static const bool on=visionOn("census") || visionDiag() || visionProbeOn();return on;}
static bool visionIcoOn() {static const bool on=visionOn("icorow");return on;}   // kit 56: the ico rows are off unless asoft-icorow=1
static std::mutex gLenientLock;static std::map<std::string,int> gLenientSeen;
static NSMethodSignature *visionLenientSignature(id self,SEL sel) {(void)self;(void)sel;return [NSMethodSignature signatureWithObjCTypes:"Q@:"];}
static void visionLenientForward(id self,NSInvocation *invocation) {
 uint64_t zero=0;
 if(invocation.methodSignature.methodReturnLength>0 && invocation.methodSignature.methodReturnLength<=8)[invocation setReturnValue:&zero];
 const std::string key=std::string(class_getName(object_getClass(self)))+" "+sel_getName(invocation.selector);
 int k=-1;
 {std::lock_guard<std::mutex> g(gLenientLock);if(gLenientSeen.size()<40 && gLenientSeen.emplace(key,0).second)k=(int)gLenientSeen.size()-1;}
 if(k>=0){NBLOG(@"native-metal: sel! %d n",k);visionRows("sel!",k,"s",key,4);}
}
static NSUncaughtExceptionHandler *gPrevExceptionHandler;
static void visionExceptionHandler(NSException *e) {
 static std::atomic<bool> once{false};
 if(!once.exchange(true)) {
  std::string text=std::string(e.name.UTF8String?:"?")+": "+(e.reason.UTF8String?:"-");
  NBLOG(@"native-metal: exc %s",text.substr(0,30).c_str());
  visionRows("exc",0,"r",text,10);
  NSArray *stack=e.callStackReturnAddresses;
  std::string frames;for(NSNumber *n in stack){if(frames.size()>100)break;char b[24];snprintf(b,sizeof b,"%llx ",(unsigned long long)n.unsignedLongLongValue);frames+=b;}
  visionRows("exc",1,"f",frames,3);
 }
 if(gPrevExceptionHandler)gPrevExceptionHandler(e);
}
static void visionInstallExceptionRows(void) {
 static std::atomic<bool> done{false};
 if(done.exchange(true))return;
 gPrevExceptionHandler=NSGetUncaughtExceptionHandler();
 NSSetUncaughtExceptionHandler(visionExceptionHandler);
}
@interface NBArchitecture : NBObject
@property(nonatomic,copy) NSString *name;
@end
@implementation NBArchitecture
@end
// An Apple GPU's architecture name is applegpu_g<N><p|g|s|d>; this device is not one, and the value is an Apple-shaped placeholder (asoft-arch=0: Unknown).
static id visionArchitecture(void) {
 static NBArchitecture *a;static dispatch_once_t once;
 dispatch_once(&once,^{a=[NBArchitecture new];a.name=visionOff("arch")?@"Unknown":@"applegpu_g14g";});
 return a;
}
@interface NBFunctionReflection : NBObject
@property(nonatomic,strong) NSArray *list;
@property(nonatomic) NSUInteger type;
@end
@implementation NBFunctionReflection
- (NSArray *)bindings {return _list;}
- (NSArray *)arguments {return _list;}
- (NSArray *)vertexBindings {return _type==1?_list:@[];}
- (NSArray *)fragmentBindings {return _type==2?_list:@[];}
- (NSArray *)vertexArguments {return _type==1?_list:@[];}
- (NSArray *)fragmentArguments {return _type==2?_list:@[];}
- (NSString *)userAnnotation {return nil;}
@end
extern "C" NmbReflection *nmb_function_reflection(const NmbFunction *);
static std::atomic<uint64_t> gFrAsked{0},gFrNil{0};
static std::atomic<int> gFrnRows{0};
struct FrxEntry {std::string key,fn;uint64_t n;};
static std::mutex gFrxLock;static std::vector<FrxEntry> gFrx;
// kit 35: the distinct reasons a function reflection was refused (the type and the metadata key of the text), each with how often and one function.
static void visionFrxNote(const std::string &fn,const std::string &text) {
 std::string key=text;
 const size_t r=text.find("Reflection ("),e=text.find(')',r==std::string::npos?0:r),k=text.find(" key ");
 if(r!=std::string::npos && e!=std::string::npos)key=text.substr(r+12,e-r-12)+(k!=std::string::npos?" /"+text.substr(k+5,24):"");
 int idx=-1;
 {std::lock_guard<std::mutex> g(gFrxLock);
  for(size_t i=0;i<gFrx.size();i++)if(gFrx[i].key==key){gFrx[i].n++;return;}
  if(gFrx.size()>=30)return;
  gFrx.push_back({key,fn,1});idx=(int)gFrx.size()-1;}
 NBLOG(@"native-metal: frx%d %s",idx,fn.substr(0,30).c_str());
 visionRows("frx",idx,"e",key,3);
}
static void visionFrxRows(const char *when) {
 std::lock_guard<std::mutex> g(gFrxLock);
 for(size_t i=0;i<gFrx.size();i++)NBLOG(@"native-metal: frxn %s %zu n%llu",when,i,(unsigned long long)gFrx[i].n);
}
static id visionFunctionReflection(id fn,NSUInteger options) {
 static const char key=0;
 gFrAsked++;
 id cached=objc_getAssociatedObject(fn,&key);
 if(cached)return cached==[NSNull null]?nil:cached;
 if(visionOff("fr"))return nil;
 NBFunction *f=fn;
 NSDictionary *json=nil;char reason='h';   // h: no handle, d: the metallib has no reflection data (Metal answers nil too), f: the translator refused
 if(f.handle) {
  reason='f';
  NmbReflection *r=nmb_function_reflection(f.handle);
  if(r){json=reflectionJSON(r,"function");if(json && json[@"nodata"]){json=nil;reason='d';}}
 }
 NBFunctionReflection *result=nil;
 if(json){result=[NBFunctionReflection new];result.list=reflectionArguments(json[@"bindings"]);result.type=(NSUInteger)f.functionType;}
 else {
  gFrNil++;
  const int n=gFrnRows++;
  if(n<8 && visionCensusOn()) {
   NBLOG(@"native-metal: frn%d %c %@",n,reason,visionClip(f.name?:@"-",34));
   if(reason=='f')visionRows("frn",n,"e",std::string(lastError().UTF8String?:"-"),3);
  }
  if(reason=='f' && visionCensusOn())visionFrxNote(f.name.UTF8String?:"?",std::string(lastError().UTF8String?:"-"));
 }
 objc_setAssociatedObject(fn,&key,result?:(id)[NSNull null],OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 static std::atomic<int> k{0};
 const int i=k++;
 if(i<6 && visionCensusOn())NBLOG(@"native-metal: fr%d o%lx b%lu %@",i,(unsigned long)options,(unsigned long)result.list.count,visionClip(f.name?:@"-",26));
 return result;
}
// kit 34: tile shaders are not served. A tile pipeline is refused at its creation (the client falls back to its non-tile path, as it must for a device
// without them); tile calls that arrive anyway are counted and dropped; a pipeline the encoder does not know is described (fp rows).
static std::atomic<uint64_t> gTileCalls{0},gTilePipes{0},gFpCount{0};
static std::mutex gFpLock;static std::map<std::string,int> gFpSeen;
static void visionTileCall(id encoder) {(void)encoder;gTileCalls++;}
static id visionTilePipelineRefuse(id descriptor,NSError **error,const char *how) {
 const int n=(int)gTilePipes++;
 if(n<4) {
  NSString *name=nil;
  if([descriptor respondsToSelector:@selector(tileFunction)])name=[[descriptor tileFunction] name];
  NBLOG(@"native-metal: tp%d %s %@ s%lu",n,how,visionClip(name?:@"-",26),(unsigned long)([descriptor respondsToSelector:@selector(rasterSampleCount)]?[descriptor rasterSampleCount]:0));
 }
 if(error)*error=nbError(@"tile render pipelines are not supported");
 return nil;
}
static void visionForeignPipeline(id encoder,id state) {
 gFpCount++;
 const std::string cls=state?object_getClassName(state):"nil";
 NSString *label=(state && [state respondsToSelector:@selector(label)])?[state label]:nil;
 VCen *c=((NBEncoder *)encoder).cen;
 int k=-1;
 {std::lock_guard<std::mutex> g(gFpLock);
  const std::string key=cls+"|"+(label?label.UTF8String:"");
  if(gFpSeen.size()<6 && gFpSeen.emplace(key,0).second)k=(int)gFpSeen.size()-1;}
 if(k<0)return;
 NBLOG(@"native-metal: fp%d %s",k,cls.c_str());
 std::string text=std::string(label?label.UTF8String:"-")+" | "+(c&&c->key?c->key.UTF8String:"?")+" | "+(state?[[state description] UTF8String]:"nil");
 visionRows("fp",k,"d",text,5);
}
static std::atomic<uint64_t> gPrCalls,gPrPtr,gPrWanted,gIcbNew,gIcbNil;
static id (*gIcbBase)(id,SEL,id,NSUInteger,NSUInteger);
static id visionIcbAsk(id self,SEL cmd,id d,NSUInteger count,NSUInteger options) {
 gIcbNew++;
 id r=gIcbBase?gIcbBase(self,cmd,d,count,options):nil;
 if(!r)gIcbNil++;
 static std::atomic<int> told{0};
 if(visionCensusOn() && told++<3)NBLOG(@"native-metal: icb ask max%lu opt%lx %s",(unsigned long)count,(unsigned long)options,r?"object":"nil");
 return r;
}
static void visionIcbWrap(Class base,Class cls) {
 SEL s=sel_registerName("newIndirectCommandBufferWithDescriptor:maxCommandCount:options:");
 Method m=class_getInstanceMethod(base,s);
 if(!m)return;
 gIcbBase=(id (*)(id,SEL,id,NSUInteger,NSUInteger))method_getImplementation(m);
 class_addMethod(cls,s,(IMP)visionIcbAsk,method_getTypeEncoding(m));
}
static void visionPipeReflection(MTLRenderPipelineDescriptor *d,MTLPipelineOption options,MTLAutoreleasedRenderPipelineReflection *reflection,bool made) {
 gPrCalls++;if(reflection)gPrPtr++;if(options&3)gPrWanted++;
 if(!visionCen() || !made)return;
 NSString *vn=d.vertexFunction.name?:@"-";
 if(![vn hasPrefix:@"vsMXI"] && ![vn containsString:@"CALayer"] && ![vn containsString:@"MRLighting"] && ![vn hasPrefix:@"vsMR"])return;
 static std::atomic<int> k{0};
 const int i=k++;
 if(i>=6)return;
 NSUInteger vb=0,fb=0,va=0,fa=0;
 id r=reflection?*reflection:nil;
 if(r) {
  if([r respondsToSelector:@selector(vertexBindings)])vb=[[r vertexBindings] count];
  if([r respondsToSelector:@selector(fragmentBindings)])fb=[[r fragmentBindings] count];
  if([r respondsToSelector:@selector(vertexArguments)])va=[[r vertexArguments] count];
  if([r respondsToSelector:@selector(fragmentArguments)])fa=[[r fragmentArguments] count];
 }
 NBLOG(@"native-metal: pr%d o%lx r%d%s vb%lu fb%lu va%lu fa%lu",i,(unsigned long)options,reflection?1:0,r?"+":"-",(unsigned long)vb,(unsigned long)fb,(unsigned long)va,(unsigned long)fa);
 NBLOG(@"native-metal: pr%d %@",i,visionClip(vn,38));
}
static std::string visionAskDevice(const char *name,long long arg,bool hasArg) {
 id dev=(id)gDeviceObject;
 SEL s=sel_registerName(name);
 if(![dev respondsToSelector:s])return "n";
 NSMethodSignature *sig=[dev methodSignatureForSelector:s];
 if(!sig || sig.methodReturnLength>8 || sig.methodReturnLength==0)return "?";
 NSInvocation *inv=[NSInvocation invocationWithMethodSignature:sig];
 inv.target=dev;inv.selector=s;
 if(hasArg)[inv setArgument:&arg atIndex:2];
 [inv invoke];
 uint64_t out=0;[inv getReturnValue:&out];
 return std::to_string((unsigned long long)out);
}
static void visionCapRows(void) {
 static std::atomic<bool> done{false};
 if(done.exchange(true) || !gDeviceObject)return;
 NBLOG(@"native-metal: cap name %@",visionClip([(id<MTLDevice>)gDeviceObject name]?:@"-",36));
 id arch=[(id)gDeviceObject respondsToSelector:@selector(architecture)]?[(id)gDeviceObject architecture]:nil;
 NBLOG(@"native-metal: cap arch %@",visionClip(arch&&[arch respondsToSelector:@selector(name)]?[arch name]:@"-",36));
 struct Q {const char *key;const char *sel;long long arg;bool has;};
 static const Q qs[]={
  {"a1","supportsFamily:",1001,1},{"a2","supportsFamily:",1002,1},{"a3","supportsFamily:",1003,1},{"a4","supportsFamily:",1004,1},{"a5","supportsFamily:",1005,1},
  {"a6","supportsFamily:",1006,1},{"a7","supportsFamily:",1007,1},{"a8","supportsFamily:",1008,1},{"a9","supportsFamily:",1009,1},
  {"c1","supportsFamily:",3001,1},{"c2","supportsFamily:",3002,1},{"c3","supportsFamily:",3003,1},{"m3","supportsFamily:",5001,1},{"m4","supportsFamily:",5002,1},
  {"x1","supportsFamily:",2001,1},{"x2","supportsFamily:",2002,1},
  {"ab","argumentBuffersSupport",0,0},{"rw","readWriteTextureSupport",0,0},{"rr1","supportsRasterizationRateMapWithLayerCount:",1,1},
  {"rr2","supportsRasterizationRateMapWithLayerCount:",2,1},{"va1","supportsVertexAmplificationCount:",1,1},{"va2","supportsVertexAmplificationCount:",2,1},
  {"va4","supportsVertexAmplificationCount:",4,1},{"lay","supportsLayeredRendering",0,0},{"pss","areProgrammableSamplePositionsSupported",0,0},
  {"bar","supportsShaderBarycentricCoordinates",0,0},{"pull","supportsPullModelInterpolation",0,0},{"m32","supports32BitMSAA",0,0},
  {"bc","supportsBCTextureCompression",0,0},{"dl","supportsDynamicLibraries",0,0},{"rdl","supportsRenderDynamicLibraries",0,0},
  {"fp","supportsFunctionPointers",0,0},{"fpr","supportsFunctionPointersFromRender",0,0},{"rt","supportsRaytracing",0,0},
  {"mb","supportsPrimitiveMotionBlur",0,0},{"um","hasUnifiedMemory",0,0},{"mbl","maxBufferLength",0,0},{"sp","sparseTileSizeInBytes",0,0},
  {"ts1","supportsTextureSampleCount:",1,1},{"ts2","supportsTextureSampleCount:",2,1},{"ts4","supportsTextureSampleCount:",4,1},{"ts8","supportsTextureSampleCount:",8,1},
  {"d24","isDepth24Stencil8PixelFormatSupported",0,0},{"rog","areRasterOrderGroupsSupported",0,0},{"mesh","supportsMeshShaders",0,0},
  {"icb","supportsIndirectCommandBuffers",0,0},{"qlod","supportsQueryTextureLOD",0,0},{"f32","supports32BitFloatFiltering",0,0},
  {"ycc","supportsYCBCRFormats",0,0},{"mrt","supportsMemorylessRenderTargets",0,0}};
 std::string text;
 for(const Q &q:qs){text+=q.key;text+="=";text+=visionAskDevice(q.sel,q.arg,q.has);text+=" ";}
 visionRows("cap",0,"v",text,12);
}
static void visionMissingFamRows(const char *when) {
 std::vector<std::pair<uint64_t,std::string>> miss;
 {std::lock_guard<std::mutex> g(gMissLock);for(auto &p:gMissCount)miss.push_back({p.second,p.first});}
 std::sort(miss.begin(),miss.end(),[](auto &a,auto &b){return a.first>b.first;});
 for(size_t k=0;k<miss.size() && k<14;k++){
  NBLOG(@"native-metal: sel%zu %s n%llu",k,when,(unsigned long long)miss[k].first);
  visionRows("sel",(int)k,"s",miss[k].second,5);
 }
 std::vector<std::pair<uint64_t,std::string>> fams;
 {std::lock_guard<std::mutex> g(gFamLock);
  for(auto &p:gFamAsked){char b[64];snprintf(b,sizeof b,"%s %ld",p.first.first.c_str(),p.first.second);fams.push_back({p.second,b});}}
 std::sort(fams.begin(),fams.end(),[](auto &a,auto &b){return a.first>b.first;});
 for(size_t k=0;k<fams.size() && k<30;k++)NBLOG(@"native-metal: fam%zu %s x%llu",k,fams[k].second.c_str(),(unsigned long long)fams[k].first);
 NBLOG(@"native-metal: cenP %s refl req %llu ptr %llu want %llu",when,(unsigned long long)gPrCalls.load(),(unsigned long long)gPrPtr.load(),(unsigned long long)gPrWanted.load());
 NBLOG(@"native-metal: cq %s mode %llu disp %llu ran %llu pend %llu",when,(unsigned long long)gCqMode.load(),(unsigned long long)gCqDisp.load(),(unsigned long long)gCqRan.load(),(unsigned long long)gCqPend.load());
 visionFrxRows(when);
 NBLOG(@"native-metal: fr %s asked %llu nil %llu",when,(unsigned long long)gFrAsked.load(),(unsigned long long)gFrNil.load());
 if(!strcmp(when,"t420") || !strcmp(when,"t180")) {
  std::lock_guard<std::mutex> g(gFamLock);
  int rows=0;
  for(auto &p:gFamSites) {
   if(p.first.first!="CoreRE" && p.first.first!="FusedDepth")continue;
   for(uintptr_t off:p.second){if(rows++>=110)break;NBLOG(@"native-metal: fams %s %ld +%lx",p.first.first.c_str(),p.first.second,(unsigned long)off);}
  }
 }
 NBLOG(@"native-metal: tile %s calls %llu pipes %llu fp %llu",when,(unsigned long long)gTileCalls.load(),(unsigned long long)gTilePipes.load(),(unsigned long long)gFpCount.load());
 NBLOG(@"native-metal: icb %s new %llu nil %llu fam%d",when,(unsigned long long)gIcbNew.load(),(unsigned long long)gIcbNil.load(),visionFamTarget());
}
static void visionRows(const char *tag,int k,const char *label,const std::string &text,int maxRows);
static void visionNullRows(const char *when);
static void visionCensusPipeRows(const char *when) {
 if(!strcmp(when,"t180") || !strcmp(when,"t420")){visionNullRows(when);visionShareRows(when);}
 if(!strcmp(when,"t180")){visionCapRows();visionMissingFamRows(when);}
 else if(!strcmp(when,"t420"))visionMissingFamRows(when);
 NBLOG(@"native-metal: cenP %s prefuse %llu draws %llu calls %llu",when,(unsigned long long)gPrefuse.load(),(unsigned long long)gPrefuseDraws.load(),(unsigned long long)gPrefuseCalls.load());
 NBLOG(@"native-metal: cenP %s rm%llu rf%llu cm%llu cf%llu k%llu",when,(unsigned long long)gCenPipe[0][0].load(),(unsigned long long)gCenPipe[0][1].load(),
       (unsigned long long)gCenPipe[1][0].load(),(unsigned long long)gCenPipe[1][1].load(),(unsigned long long)gCenKept.load());
 NBLOG(@"native-metal: cenP %s amp%llu rta2 %llu ref%llu",when,(unsigned long long)gCenAmp.load(),(unsigned long long)gCenRta2.load(),
       (unsigned long long)gCenRefuse.load());
 NBLOG(@"native-metal: cenP %s mipsoft %llu dskip %llu mipok %llu mipstale %llu mipfix %llu",when,(unsigned long long)gCenMip.load(),(unsigned long long)gCenDskip.load(),(unsigned long long)gMipOk.load(),(unsigned long long)gMipStale.load(),(unsigned long long)gMipFix.load());
 NBLOG(@"native-metal: cenP %s cskip %llu pnull %llu pskip %llu",when,(unsigned long long)gCskip.load(),(unsigned long long)gPnull.load(),(unsigned long long)gPskip.load());
 NBLOG(@"native-metal: cenP %s pdist %llu ctx %llu nil %llu",when,(unsigned long long)gPnullDistinct.load(),(unsigned long long)gCtx.load(),(unsigned long long)gCtxNil.load());
 NBLOG(@"native-metal: cenP %s dtm %llu",when,(unsigned long long)nmb_function_dtm_overrides());
 for(int k=0;k<3;k++){static const char *nm[3]={"va","si","fc"};
  NBLOG(@"native-metal: cenP %s %s %llu %llums off%d",when,nm[k],(unsigned long long)gReflCalls[k].load(),(unsigned long long)(gReflNs[k].load()/1000000),visionReflOff(k)?1:0);}
 NBLOG(@"native-metal: cenP %s refl spec %llu",when,(unsigned long long)gReflSpec.load());
 {   // kit 29: amplified draws, the draws they made (one a view), and those in a layered pass
  uint64_t a[3]={0,0,0};nmb_amplified_draw_counts(a);
  NBLOG(@"native-metal: cenP %s amp%s dr %llu vw %llu ly %llu",when,visionAmpOn()?"":"-off",(unsigned long long)a[0],(unsigned long long)a[1],(unsigned long long)a[2]);
 }
 {   // kit 27: lr = VK_KHR_dynamic_rendering_local_read listed; ro = VK_EXT_rasterization_order_attachment_access listed/enabled; fl = attachment_feedback_loop_layout listed/enabled; ti = shader_tile_image listed/enabled; mv = multiview listed
  uint64_t w[8]={0};
  if(nmb_device_attach_probe(gDevice,w))NBLOG(@"native-metal: cenP %s ext lr%llu ro%llu/%llu fl%llu/%llu ti%llu/%llu mv%llu",when,(unsigned long long)w[0],(unsigned long long)w[1],(unsigned long long)w[2],(unsigned long long)w[3],(unsigned long long)w[4],(unsigned long long)w[5],(unsigned long long)w[6],(unsigned long long)w[7]);}
}
static void visionCensusFail(bool compute,const char *vertex,const char *fragment,const char *why) {
 static std::atomic<int> k{0};
 const int i=k++;
 if(i>=20)return;
 NBLOG(@"native-metal: cenF%d %c v %.34s",i,compute?'c':'r',vertex?vertex:"-");
 NBLOG(@"native-metal: cenF%d f %.38s",i,fragment?fragment:"-");
 const std::string w=why?why:"-";
 for(size_t o=0,r=1;o<w.size() && r<=3;o+=36,r++)NBLOG(@"native-metal: cenF%d e%zu %s",i,r,w.substr(o,36).c_str());
}
static void visionCensusPipeCount(bool made,bool compute,const char *fragment,const char *vertex,const char *why) {
 if(!visionCen() || compute)return;   // compute: counted where its pipeline is noted (made) and in computeRefused (refused)
 gCenPipe[0][made?0:1]++;
 if(!made)visionCensusFail(false,vertex,fragment,why);
}
static void visionCensusComputeFail(NSString *name,NSString *why) {
 if(!visionCen())return;
 gCenPipe[1][1]++;
 visionCensusFail(true,name.UTF8String,"-",why.UTF8String);
}
static void visionComputeNote(NSString *name,id state) {
 if(!state)return;
 if(visionCen())gCenPipe[1][0]++;
 objc_setAssociatedObject(state,"vcn",name?:@"-",OBJC_ASSOCIATION_RETAIN_NONATOMIC);   // kit 46: in every process (the refusal rows name the kernel)
}
static void visionCensusKept() {if(visionCen())gCenKept++;}
static void visionRows(const char *tag,int k,const char *label,const std::string &text,int maxRows);
// kit 25: a draw the runtime refuses because a vertex buffer is not bound is skipped and counted (the buffer keeps its other passes);
// the first 8 distinct by vertex function say what is bound (dkN rows).

static void visionVtxBind(id encoder,NSUInteger index,NSUInteger length,NSUInteger offset,char kind) {
 NBRenderEncoder *e=(NBRenderEncoder *)encoder;
 if(!visionCen())return;
 if(!e.vbind)e.vbind=[NSMutableDictionary dictionary];
 if(kind=='O'){
  NSArray *old=e.vbind[@(index)];
  e.vbind[@(index)]=@[old?old[0]:@0,@(offset),@"O"];
 } else e.vbind[@(index)]=@[@(length),@(offset),[NSString stringWithFormat:@"%c",kind]];
}
static bool visionDrawFail(NSDictionary *bound,id state,const char *what,const char *error,NSString *params) {
 // kit 28: a refused draw never takes the command buffer with it. Only a Vulkan or device failure still does.
 const std::string text=error?error:"";
 std::string low=text;for(char &c:low)c=(char)tolower((unsigned char)c);
 if(low.find("vulkan")!=std::string::npos||low.find("device lost")!=std::string::npos||low.find("out of device")!=std::string::npos||low.find("out of host")!=std::string::npos||text.empty())return false;
 const bool noBuf=text.find("no buffer is bound at index")!=std::string::npos;
 gCenDskip++;
 if(!visionCensusOn())return true;
 static std::mutex lock;static std::vector<std::string> seen;static std::vector<uint64_t> counts;
 NSArray *names=state?objc_getAssociatedObject(state,"vpn"):nil;
 NSString *vn=names.count>1?names[1]:@"-";
 int k;
 {
  std::lock_guard<std::mutex> g(lock);
  const std::string key=noBuf?std::string("B ")+(vn.UTF8String?:"-"):text.substr(0,90);
  size_t at=std::find(seen.begin(),seen.end(),key)-seen.begin();
  if(at<seen.size()){counts[at]++;return true;}
  if(seen.size()>=10)return true;
  seen.push_back(key);counts.push_back(1);k=(int)seen.size()-1;
 }
 NBLOG(@"native-metal: dk%d vf %@",k,visionClip(vn,36));
 NBLOG(@"native-metal: dk%d %s %@",k,what,visionClip(params,30));
 visionRows("dk",k,"e",text,noBuf?2:4);
 if(!noBuf)return true;
 NSArray *keys=[bound.allKeys sortedArrayUsingSelector:@selector(compare:)];
 if(!keys.count)NBLOG(@"native-metal: dk%d none bound",k);
 int shown=0;
 for(NSNumber *i in keys){
  if(shown++>=12)break;
  NSArray *v=bound[i];
  NBLOG(@"native-metal: dk%d b%@ l%@ o%@ %@",k,i,v[0],v[1],v[2]);
 }
 return true;
}
// kit 46: a refusal the runtime makes of a compute dispatch, a render pipeline or a draw is no failure of the command buffer or the process: the same filter
// as kit 28's draws and kit 30's passes (a Vulkan or device failure still counts as one).
static bool visionRefusalSwallows(const std::string &text) {
 std::string low=text;for(char &c:low)c=(char)tolower((unsigned char)c);
 return !text.empty() && low.find("vulkan")==std::string::npos && low.find("device lost")==std::string::npos &&
        low.find("out of device")==std::string::npos && low.find("out of host")==std::string::npos;
}
// kit 56: in every process that dropped a dispatch or skipped a draw, the totals once a minute when they changed.
static void visionSkipStart(void) {
 static std::atomic<bool> started{false};
 if(started.load(std::memory_order_relaxed) || started.exchange(true))return;
 dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
 dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,60*NSEC_PER_SEC),60*NSEC_PER_SEC,NSEC_PER_SEC);
 dispatch_source_set_event_handler(timer,^{
  static uint64_t last[2];
  const uint64_t now[2]={gCskip.load(),gPskip.load()};
  if(k56Changed(last,now,2))NBLOG(@"native-metal: cskip %llu pskip %llu",(unsigned long long)now[0],(unsigned long long)now[1]);
 });
 dispatch_resume(timer);
 objc_setAssociatedObject([NSObject class],"skipTimer",(id)timer,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
// A refused compute dispatch is dropped and counted (cenP cskip). The first 10 distinct (kernel, text) pairs are said: ck<k> kn <kernel>, ck<k> <what>, ck<k> e<n> the text.
// The kernel is the name the encoder's last pipeline was made with ("vcn"; "?" when the process keeps none).
static bool visionComputeFail(id encoder,const char *what,const char *error) {
 const std::string text=error?error:"";
 if(!visionRefusalSwallows(text))return false;
 gCskip++;
 visionSkipStart();
 NSString *kn=encoder?objc_getAssociatedObject(encoder,"vcn"):nil;
 static std::mutex lock;static std::vector<std::string> seen;
 int k=-1;
 {
  std::lock_guard<std::mutex> g(lock);
  const std::string key=std::string(kn.UTF8String?:"-")+"|"+text.substr(0,90);
  if(std::find(seen.begin(),seen.end(),key)!=seen.end() || seen.size()>=10)return true;
  seen.push_back(key);k=(int)seen.size()-1;
 }
 NBLOG(@"native-metal: ck%d kn %@",k,visionClip(kn?:@"?",36));
 NBLOG(@"native-metal: ck%d %s",k,what);
 visionRows("ck",k,"e",text,5);
 return true;
}
// A render pipeline the translator makes none of: where the filter allows, a pipeline that draws nothing is answered in its place (the render server aborts on nil),
// and a draw with it is skipped (dskip, pskip). Said: `pnull <vertex>/<fragment>` (each clipped to 17), then pnull<k> v / f / e rows, the first 64 distinct pairs (kit 53; the rows have a sender's count of their own).
// asoft-pnull=0 gives nil back.
static bool visionPipeNull(MTLRenderPipelineDescriptor *d,NSString *why) {
 if(visionOff("pnull"))return false;
 std::string text=why.UTF8String?why.UTF8String:"";
 const size_t cut=text.find(" | frag ");
 if(cut!=std::string::npos)text.resize(cut);
 if(!visionRefusalSwallows(text))return false;
 gPnull++;
 NSString *vn=d.vertexFunction.name?:@"-",*fn=d.fragmentFunction.name?:@"-";
 static std::mutex lock;static std::vector<std::string> seen;
 const std::string key=std::string(vn.UTF8String?:"-")+"/"+(fn.UTF8String?:"-");
 int k=-1;
 {
  std::lock_guard<std::mutex> g(lock);
  // A pipeline refused while the rows are quiet is not counted as said: its next loud refusal says it.
  if(!tQuietProblems && std::find(seen.begin(),seen.end(),key)==seen.end() && seen.size()<64){seen.push_back(key);k=(int)seen.size()-1;gPnullDistinct++;}
 }
 if(k>=0) {
  NBLOG(@"native-metal: pnull %@/%@",visionClip(vn,17),visionClip(fn,17));
  // kit 56: the full names only where the row above clipped one; the reason rows with the census.
  if(visionCensusOn() || vn.length>17 || fn.length>17) {
   NBLOG(@"native-metal: pnull%d v %@",k,visionClip(vn,36));
   NBLOG(@"native-metal: pnull%d f %@",k,visionClip(fn,36));
  }
  if(visionCensusOn())visionRows("pnull",k,"e",text,8);
 }
 return true;
}
// kit 49: the compressed-format textures a process asks for (BC 130-153, PVRTC 160-167, EAC/ETC2 170-181, ASTC 186-235): `ctx<k> f<format> t<type> <w>x<h> l<levels> u<usage> <ok|nil>`, the
// first 24 distinct (format, type, size, made?), and a total in `cenP ... ctx N nil N`. In the census processes. asoft-ctx=0 turns it off.
static void visionCtexNote(MTLTextureDescriptor *d,bool made) {
 const NSUInteger f=d.pixelFormat;
 if(!((f>=130 && f<=153) || (f>=160 && f<=167) || (f>=170 && f<=181) || (f>=186 && f<=235)) || !visionCen() || visionOff("ctx"))return;
 gCtx++;if(!made)gCtxNil++;
 static std::mutex lock;static std::vector<std::string> seen;
 char key[96];snprintf(key,sizeof key,"f%lu t%lu %lux%lu l%lu u%lu %s",(unsigned long)f,(unsigned long)d.textureType,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.mipmapLevelCount,(unsigned long)d.usage,made?"ok":"nil");
 int k=-1;
 {
  std::lock_guard<std::mutex> g(lock);
  if(std::find(seen.begin(),seen.end(),key)==seen.end() && seen.size()<24){seen.push_back(key);k=(int)seen.size()-1;}
 }
 if(k>=0)NBLOG(@"native-metal: ctx%d %s",k,key);
}
static void visionNullSkip(void) {gCenDskip++;gPskip++;visionSkipStart();}
// kit 59: fragment explicit imageblocks (CoreRE's window breakthrough). The translator holds the imageblock's bytes in two RGBA32Uint color
// attachments, 6 and 7, which the pipelines carry; a pass that sets imageblockSampleLength gets them here (cleared, not stored), one pair a
// size and sample count (a multisampled pass has an imageblock a sample). Rows: `bt pipe` (the first such pipeline), `bt pass <w>x<h>
// ib<length> s<samples>` (the first such pass of one sample and of more), `bt no pass ...` (a pass it cannot be
// given to, or a draw in a pass without them: skipped, as before). asoft-breakthrough=0 refuses the pipelines again.
static void visionImageblockSaid(int which,NSString *text) {
 static std::atomic<uint32_t> said{0};
 if(!(said.fetch_or(1u<<which)&(1u<<which)))NBLOG(@"native-metal: %@",text);
}
__attribute__((constructor)) static void visionImageblockStart(void) {
 if(visionOff("breakthrough"))setenv("METAL2VULKAN_FRAGMENT_IMAGEBLOCK","0",1);
}
// kit 60: every render pipeline that is not made says why in one row, always on, once a distinct row (the first 24): `bt no <name> s<n> <reason>`
// for the breakthrough's pipelines, `pn why <reason>` for any other. `bt ok <name> s<n>` once a breakthrough fragment function and sample count.
static bool visionBtName(MTLRenderPipelineDescriptor *d) {
 return [d.fragmentFunction.name containsString:@"Breakthrough"] || [d.vertexFunction.name containsString:@"Breakthrough"];
}
static bool visionOnce(std::vector<std::string> &said,const std::string &what,size_t limit) {
 static std::mutex lock;std::lock_guard<std::mutex> g(lock);
 if(said.size()>=limit || std::find(said.begin(),said.end(),what)!=said.end())return false;
 said.push_back(what);return true;
}
// kit 61: the breakthrough's imageblock chain (the fsBreakthroughMesh functions: clear, breakers, breakees, store) draws whole or not at
// all. A half-filled layer texture drew black icons on the phone (kit 60: the draws of a pipeline refused, the others drawn).
// kit 64: whole or not in one configuration, a sample count and color 0 format. CoreRE also asks for its mesh pipelines against the
// camera's main pass (four samples, the view's color), which Metal itself refuses (one half written to a color of four channels), and
// draws them only in its own single-sample R16Float pass: that refusal must not stop the chain there. A refusal skips every pipeline of
// an imageblock in its own configuration (`bt off s<n> c<format>`).
static K62Broken gBtBroken;
static bool visionImageblockBroken(uint64_t key) {return gBtBroken.has(key);}
static uint64_t visionBtKey(MTLRenderPipelineDescriptor *d) {
 return k62Key(d.rasterSampleCount,d.colorAttachments[0].pixelFormat);
}
static void visionRefusedWhy(MTLRenderPipelineDescriptor *d,NSString *why) {
 const bool chain=[d.fragmentFunction.name containsString:@"BreakthroughMesh"];
 if(chain)gBtBroken.add(visionBtKey(d));
 if(tQuietProblems)return;   // not marked as said: the next loud refusal says it
 static std::vector<std::string> said;
 auto say=[](const char *row){if(visionOnce(said,row,48))NBLOG(@"native-metal: %s",row);};
 // kit 61: a breakthrough pipeline's row names its function and samples: `bt no <name> s<n> <reason>`.
 char head[47]="pn why ",name[17],rows[2][47],row[47];
 if(visionBtName(d)) {
  k61Short(d.fragmentFunction.name.UTF8String,name);
  snprintf(head,sizeof head,"bt no %s s%lu ",name,(unsigned long)d.rasterSampleCount);
  if(chain) {
   snprintf(row,sizeof row,"bt off s%lu c%lu: one of chain refused",(unsigned long)d.rasterSampleCount,(unsigned long)d.colorAttachments[0].pixelFormat);
   say(row);
  }
  k62State(name,d.rasterSampleCount,d.colorAttachments[0].pixelFormat,d.colorAttachments[0].writeMask,d.colorAttachments[1].pixelFormat,
           d.depthAttachmentPixelFormat,d.stencilAttachmentPixelFormat,row);
  say(row);
 }
 const int n=k62Reason(head,why.UTF8String,rows);
 for(int i=0;i<n;i++)say(rows[i]);
}
static void visionBtOk(MTLRenderPipelineDescriptor *d) {
 if(tQuietProblems || ![d.fragmentFunction.name containsString:@"Breakthrough"])return;
 // kit 61: the sample count is in the row, and no two rows are alike (a row like the one before it reaches nobody).
 char name[17],row[47];k61Short(d.fragmentFunction.name.UTF8String,name);
 snprintf(row,sizeof row,"bt ok %s s%lu c%lu",name,(unsigned long)d.rasterSampleCount,(unsigned long)d.colorAttachments[0].pixelFormat);
 static std::vector<std::string> said;
 if(visionOnce(said,row,24))NBLOG(@"native-metal: %s",row);
}
// kit 64: `bt use s<n> c<format>`, the configurations an imageblock pipeline is set in (the first 6).
static void visionBtUse(uint64_t key) {
 static std::atomic<uint64_t> last{0};
 if(last.exchange(key,std::memory_order_relaxed)==key)return;
 char row[47];snprintf(row,sizeof row,"bt use s%u c%u",(unsigned)(key>>32),(unsigned)key);
 static std::vector<std::string> said;
 if(visionOnce(said,row,6))NBLOG(@"native-metal: %s",row);
}
static bool visionImageblockWords(MTLRenderPassDescriptor *d) {
 return d.colorAttachments[6].texture.pixelFormat==MTLPixelFormatRGBA32Uint && d.colorAttachments[7].texture.pixelFormat==MTLPixelFormatRGBA32Uint;
}
static MTLRenderPassDescriptor *visionImageblockPass(MTLRenderPassDescriptor *d,id<MTLDevice> device) {
 if(!d || visionOff("breakthrough") || ![d respondsToSelector:@selector(imageblockSampleLength)] || !d.imageblockSampleLength)return d;
 if(d.colorAttachments[6].texture || d.colorAttachments[7].texture)return d;
 NSUInteger width=0,height=0,samples=1;
 for(unsigned i=0;i<6 && !width;i++) {
  MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
  if(c.texture){width=MAX(c.texture.width>>c.level,(NSUInteger)1);height=MAX(c.texture.height>>c.level,(NSUInteger)1);samples=c.texture.sampleCount;}
 }
 if(!width && d.depthAttachment.texture) {
  MTLRenderPassDepthAttachmentDescriptor *z=d.depthAttachment;
  width=MAX(z.texture.width>>z.level,(NSUInteger)1);height=MAX(z.texture.height>>z.level,(NSUInteger)1);samples=z.texture.sampleCount;
 }
 if(!width){width=d.renderTargetWidth;height=d.renderTargetHeight;}
 if(!width){samples=MAX(d.defaultRasterSampleCount,(NSUInteger)1);}
 if(!width || !height || d.renderTargetArrayLength>1) {
  visionImageblockSaid(2,[NSString stringWithFormat:@"bt no pass %lux%lu s%lu l%lu",(unsigned long)width,(unsigned long)height,(unsigned long)samples,(unsigned long)d.renderTargetArrayLength]);
  return d;
 }
 static std::mutex lock;static std::map<std::tuple<NSUInteger,NSUInteger,NSUInteger>,std::pair<id<MTLTexture>,id<MTLTexture>>> kept;
 std::pair<id<MTLTexture>,id<MTLTexture>> words;
 {
  std::lock_guard<std::mutex> g(lock);
  const auto key=std::make_tuple(width,height,samples);
  auto it=kept.find(key);
  if(it!=kept.end())words=it->second;
  else {
   MTLTextureDescriptor *t=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint width:width height:height mipmapped:NO];
   t.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;t.storageMode=MTLStorageModePrivate;
   if(samples>1){t.textureType=MTLTextureType2DMultisample;t.sampleCount=samples;}
   words.first=[device newTextureWithDescriptor:t];words.second=[device newTextureWithDescriptor:t];
   if(!words.first || !words.second){visionImageblockSaid(3,[NSString stringWithFormat:@"bt no memory %lux%lu",(unsigned long)width,(unsigned long)height]);return d;}
   if(kept.size()>=4)kept.clear();   // a pass keeps its own textures
   kept[key]=words;
  }
 }
 MTLRenderPassDescriptor *with=[d copy];
 for(unsigned k=0;k<2;k++) {
  MTLRenderPassColorAttachmentDescriptor *c=with.colorAttachments[6+k];
  c.texture=k?words.second:words.first;c.loadAction=MTLLoadActionClear;c.storeAction=MTLStoreActionDontCare;c.clearColor=MTLClearColorMake(0,0,0,0);
 }
 visionImageblockSaid(samples>1?5:1,[NSString stringWithFormat:@"bt pass %lux%lu ib%lu s%lu c%lu",(unsigned long)width,(unsigned long)height,(unsigned long)d.imageblockSampleLength,(unsigned long)samples,(unsigned long)d.colorAttachments[0].texture.pixelFormat]);
 return with;
}
// kit 51: what draws hit each null pipeline (`pnd<k> <vert>/<frag>`, then `pnd<k> n<direct> i<indexed> x<indirect> p<patch> m<instanced>`), told at t180 and t420.
#include <array>
static std::mutex gPndLock;static std::map<std::string,std::array<uint64_t,5>> gPndCounts;static std::vector<std::string> gPndOrder;
static NSString *visionPnullKey(MTLRenderPipelineDescriptor *d) {
 NSString *vn=d.vertexFunction.name?:@"-",*fn=d.fragmentFunction.name?:@"-";
 return [NSString stringWithFormat:@"%@/%@",vn,fn];
}
static void visionNullKind(id state,int kind,NSUInteger inst) {
 if(!visionCensusOn())return;
 NSString *key=state?objc_getAssociatedObject(state,"pnk"):nil;
 const std::string k=key.UTF8String?key.UTF8String:"?";
 std::lock_guard<std::mutex> g(gPndLock);
 auto it=gPndCounts.find(k);
 if(it==gPndCounts.end()){
  if(gPndOrder.size()>=64)return;
  gPndOrder.push_back(k);it=gPndCounts.emplace(k,std::array<uint64_t,5>{}).first;
 }
 if(kind>=0 && kind<4)it->second[kind]++;
 if(inst>1)it->second[4]++;
}
static void visionNullRows(const char *when) {
 std::lock_guard<std::mutex> g(gPndLock);
 for(size_t k=0;k<gPndOrder.size();k++) {
  const std::string &name=gPndOrder[k];const auto &c=gPndCounts[name];
  const size_t cut=name.find('/');
  NSString *vn=[NSString stringWithUTF8String:name.substr(0,cut).c_str()],*fn=cut==std::string::npos?@"-":[NSString stringWithUTF8String:name.substr(cut+1).c_str()];
  NBLOG(@"native-metal: pnd%zu %s %@/%@",k,when,visionClip(vn,17),visionClip(fn,17));
  NBLOG(@"native-metal: pnd%zu n%llu i%llu x%llu p%llu m%llu",k,(unsigned long long)c[0],(unsigned long long)c[1],(unsigned long long)c[2],(unsigned long long)c[3],(unsigned long long)c[4]);
 }
}
// kit 46: one row of what the physical device offers (the bridge's nmb_device_feature_report: vkf hdr<ext>/<feature> dsb<feature>/<limit> st<4 digits> rwf<r><w>), 8 s after the
// process starts and, if its device is not yet made, every 5 s after that. In the processes the census watches.
extern "C" size_t nmb_device_feature_report(NmbDevice *device,char *out,size_t size);
static void visionFeatureRow(int tries) {
 const char *program=getprogname();
 if(!visionCen() && !(program && !strcmp(program,"backboardd")))return;   // kit 56: backboardd's one vkf row stays
 if(!gDevice) {
  if(tries<40)dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionFeatureRow(tries+1);});
  return;
 }
 char text[128]={};
 if(nmb_device_feature_report(gDevice,text,sizeof text))NBLOG(@"native-metal: %s",text);
}
__attribute__((constructor)) static void visionFeatureStart(void) {
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,8*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionFeatureRow(0);});
}
static thread_local std::string gSetPipeName;
static void visionSetPipeName(id state) {
 NSArray *pn=state?objc_getAssociatedObject(state,"vpn"):nil;
 gSetPipeName=pn.count>=3?std::string([pn[1] UTF8String]?:"-")+"|"+([pn[2] UTF8String]?:"-"):std::string("-");
}
static void visionCensusRefuse(NSString *what) {   // kit 27: each distinct refusal text, whole (up to 5 rows of 36 characters), the first 10
 if(!visionCen())return;
 gCenRefuse++;
 static std::mutex lock;static std::vector<std::string> seen;
 const std::string t=what.UTF8String?what.UTF8String:"-";
 int k=-1;
 {std::lock_guard<std::mutex> g(lock);
  for(size_t i=0;i<seen.size();i++)if(seen[i]==t){k=-2;break;}
  if(k==-1 && seen.size()<10){seen.push_back(t);k=(int)seen.size()-1;}}
 if(k>=0){visionRows("cenR",k,"e",t,5);if(t.compare(0,22,"setRenderPipelineState")==0)visionRows("cenR",k,"n",gSetPipeName.empty()?std::string("-"):gSetPipeName,3);}
}
static void visionCensusEmit(int w,bool partial) {
 std::vector<CenTarget> v;uint64_t disp=0,blits=0;std::vector<std::pair<uint64_t,std::string>> cp,bd;
 {
  std::lock_guard<std::mutex> g(gCenLock);
  CenWin &W=gCenWin[w];
  if(W.emitted || (partial && W.map.empty() && !W.dispatches && !W.blits))return;
  W.emitted=true;disp=W.dispatches;blits=W.blits;
  for(auto &p:W.map)v.push_back(p.second);
  for(auto &p:W.cp)cp.push_back({p.second,p.first});
  for(auto &p:W.bd)bd.push_back({p.second,p.first});
 }
 std::sort(v.begin(),v.end(),[](const CenTarget &a,const CenTarget &b){return a.passes>b.passes;});
 std::sort(cp.begin(),cp.end(),[](auto &a,auto &b){return a.first>b.first;});
 std::sort(bd.begin(),bd.end(),[](auto &a,auto &b){return a.first>b.first;});
 const char L=(char)('A'+w);
 NBLOG(@"native-metal: cen%c hdr n%d tg%zu c%llu b%llu%s",L,gCenPass.load(),v.size(),(unsigned long long)disp,(unsigned long long)blits,partial?" part":"");
 for(size_t k=0;k<v.size() && k<10;k++) {
  const CenTarget &t=v[k];
  NBLOG(@"native-metal: cen%c%d %s",L,t.ord,t.desc.c_str());
  NBLOG(@"native-metal: cen%c%d p%llu d%llu v%llu i%llu",L,t.ord,(unsigned long long)t.passes,(unsigned long long)t.draws,(unsigned long long)t.verts,
        (unsigned long long)t.inst);
  int j=0;
  for(const std::string &pair:t.names) {
   const size_t cut=pair.find('\x01');
   NSString *vn=[NSString stringWithUTF8String:pair.substr(0,cut).c_str()]?:@"?",*fn=cut==std::string::npos?@"-":([NSString stringWithUTF8String:pair.substr(cut+1).c_str()]?:@"?");
   NBLOG(@"native-metal: cen%c%d v%d %@",L,t.ord,j,visionClip(vn,36));
   NBLOG(@"native-metal: cen%c%d f%d %@",L,t.ord,j,visionClip(fn,36));
   j++;
  }
 }
 for(size_t k=0;k<cp.size() && k<6;k++)NBLOG(@"native-metal: cen%c c%zu n%llu %@",L,k,(unsigned long long)cp[k].first,visionClip([NSString stringWithUTF8String:cp[k].second.c_str()],28));
 for(size_t k=0;k<bd.size() && k<6;k++)NBLOG(@"native-metal: cen%c b%zu n%llu %s",L,k,(unsigned long long)bd[k].first,bd[k].second.c_str());
}
// kit 30: a render pass the runtime refuses. The encoder swallows its calls (counted: cenP prefuse N draws N calls N) and the command buffer
// goes on, unless the device failed (a Vulkan error or a lost device still fails it). The first 8 distinct refusals are described whole:
// cenQ<k> p<j><r> rows, one part p<j> a line of the pass (ra: render target array length and size; c<i>: a colour attachment with its
// load/store actions; R: its resolve; d, s: depth and stencil), each texture as kind+surface id, WxH, format, type, samples, array
// length, level.slice, mu = Metal usage, u/a/x = the image's Vulkan usage bits, aspects, flags (1 resolve image, 2 linear plane, 4 image).
static bool visionPassSwallows(NSString *why) {
 std::string low=why.UTF8String?why.UTF8String:"";
 for(char &c:low)c=(char)tolower((unsigned char)c);
 return low.find("vulkan")==std::string::npos && low.find("device lost")==std::string::npos && low.find("out of device")==std::string::npos &&
        low.find("out of host")==std::string::npos && !low.empty();
}
static void visionSwallowed(const char *what) {
 gPrefuseCalls++;
 if(what && !strncmp(what,"draw",4))gPrefuseDraws++;
}
static std::string visionAttachmentDesc(id tex,NSUInteger level,NSUInteger slice) {
 if(!tex)return "nil";
 char b[200];
 if(![tex isKindOfClass:[NBTexture class]]){snprintf(b,sizeof b,"other");return b;}
 NBTexture *t=tex;uint64_t u[3]={0,0,0};
 const bool probed=t.handle && nmb_texture_usage_probe(t.handle,u);
 const NSUInteger samples=[t respondsToSelector:@selector(sampleCount)]?[(id<MTLTexture>)t sampleCount]:1;
 snprintf(b,sizeof b,"%c%u %lux%lu f%lu t%lu s%lu a%lu l%lu.%lu mu%lx u%llx a%llx x%llx%s",visionKindLetter(t),t.surface?(unsigned)IOSurfaceGetID(t.surface):0u,
          (unsigned long)t.width,(unsigned long)t.height,(unsigned long)t.pixelFormat,(unsigned long)[(id<MTLTexture>)t textureType],(unsigned long)samples,
          (unsigned long)[(id<MTLTexture>)t arrayLength],(unsigned long)level,(unsigned long)slice,(unsigned long)[(id<MTLTexture>)t usage],
          (unsigned long long)u[0],(unsigned long long)u[1],(unsigned long long)u[2],probed?"":"?");
 return b;
}
static std::vector<std::string> visionPassDescribe(MTLRenderPassDescriptor *d) {
 std::vector<std::string> parts;char b[200];
 snprintf(b,sizeof b,"ra%lu w%lu h%lu",(unsigned long)d.renderTargetArrayLength,(unsigned long)d.renderTargetWidth,(unsigned long)d.renderTargetHeight);
 parts.push_back(b);
 for(unsigned i=0;i<8;i++) {
  MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
  if(!c.texture)continue;
  snprintf(b,sizeof b,"c%u ld%lu st%lu ",i,(unsigned long)c.loadAction,(unsigned long)c.storeAction);
  parts.push_back(b+visionAttachmentDesc(c.texture,c.level,c.slice));
  if(c.resolveTexture)parts.push_back("R"+std::to_string(i)+" "+visionAttachmentDesc(c.resolveTexture,c.resolveLevel,c.resolveSlice));
 }
 MTLRenderPassDepthAttachmentDescriptor *dep=d.depthAttachment;
 if(dep.texture) {
  snprintf(b,sizeof b,"d ld%lu st%lu rf%lu ",(unsigned long)dep.loadAction,(unsigned long)dep.storeAction,(unsigned long)dep.depthResolveFilter);
  parts.push_back(b+visionAttachmentDesc(dep.texture,dep.level,dep.slice));
  if(dep.resolveTexture)parts.push_back("Rd "+visionAttachmentDesc(dep.resolveTexture,dep.resolveLevel,dep.resolveSlice));
 }
 MTLRenderPassStencilAttachmentDescriptor *st=d.stencilAttachment;
 if(st.texture) {
  snprintf(b,sizeof b,"s ld%lu st%lu rf%lu ",(unsigned long)st.loadAction,(unsigned long)st.storeAction,(unsigned long)st.stencilResolveFilter);
  parts.push_back(b+visionAttachmentDesc(st.texture,st.level,st.slice));
  if(st.resolveTexture)parts.push_back("Rs "+visionAttachmentDesc(st.resolveTexture,st.resolveLevel,st.resolveSlice));
 }
 return parts;
}
static void visionPassRefused(id encoder,NSString *why) {
 gPrefuse++;
 if(!visionCensusOn())return;
 MTLRenderPassDescriptor *d=((NBRenderEncoder *)encoder).passCopy;
 std::vector<std::string> parts;
 if(d)parts=visionPassDescribe(d);
 std::string key=why.UTF8String?why.UTF8String:"-";
 for(const std::string &x:parts)key+="|"+x;
 int k;
 {
  static std::mutex lock;static std::vector<std::string> seen;
  std::lock_guard<std::mutex> g(lock);
  if(std::find(seen.begin(),seen.end(),key)!=seen.end() || seen.size()>=8)return;
  seen.push_back(key);k=(int)seen.size()-1;
 }
 NBLOG(@"native-metal: cenQ%d n%llu %s",k,(unsigned long long)gPrefuse.load(),d?"pass":"nopass");
 for(size_t j=0;j<parts.size() && j<10;j++){char label[8];snprintf(label,sizeof label,"p%zu.",j);visionRows("cenQ",k,label,parts[j],4);}
 visionRows("cenQ",k,"e",why.UTF8String?why.UTF8String:"-",6);
}
static void visionMipcTick(void) {
 static uint64_t last[4]={~0ull,~0ull,~0ull,~0ull};static int quiet=0;
 const uint64_t now[4]={gMipOk.load(),gMipStale.load(),gMipFix.load(),gCenMip.load()};
 if(memcmp(now,last,sizeof now)!=0 || ++quiet>=4) {
  quiet=0;memcpy(last,now,sizeof now);
  NBLOG(@"native-metal: mipc %s pid %d ok%llu stale%llu fix%llu soft%llu",getprogname(),(int)getpid(),(unsigned long long)now[0],(unsigned long long)now[1],(unsigned long long)now[2],(unsigned long long)now[3]);
 }
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionMipcTick();});
}
static void visionCensusBegin(id encoder,MTLRenderPassDescriptor *d) {
 if(!visionCen() || !d)return;
 if([encoder isKindOfClass:[NBRenderEncoder class]])((NBRenderEncoder *)encoder).passCopy=[d copy];
 const int n=++gCenPass;
 static dispatch_once_t once;
 dispatch_once(&once,^{   // a window the process never reaches is said anyway, partial, after 3 and 7 minutes
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,180*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
   visionCensusEmit(2,true);visionCensusEmit(0,true);visionCensusPipeRows("t180");});
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,420*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
   visionCensusEmit(2,true);visionCensusEmit(0,true);visionCensusEmit(1,true);visionCensusEmit(3,true);visionCensusPipeRows("t420");});
  // kit 45: the mip counters: a start row (process and pid) now, then a row every 15 s when they changed and at least every 60 s. A chain of dispatch_after
  // (kit 44's dispatch_source was released when this block ended, which cancels it).
  NBLOG(@"native-metal: mipc start %s pid %d",getprogname(),(int)getpid());
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionMipcTick();});
 });
 MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[0];
 id tex=c.texture;
 {   // kit 37: the last pass into each colour texture, and the passes of each depth texture
  char lw[96];snprintf(lw,sizeof lw,"n%d %lux%lu",n,(unsigned long)([tex respondsToSelector:@selector(width)]?[(id<MTLTexture>)tex width]:0),(unsigned long)([tex respondsToSelector:@selector(height)]?[(id<MTLTexture>)tex height]:0));
  std::lock_guard<std::mutex> g(gLastLock);
  if(tex && gLastW.size()<4096)gLastW[(uintptr_t)tex]=lw;
  id dt=d.depthAttachment.texture;
  if(dt && (gDepthHist.count((uintptr_t)dt) || gDepthHist.size()<256)) {
   auto &h=gDepthHist[(uintptr_t)dt];
   char hb[96];snprintf(hb,sizeof hb,"n%d %s ld%lu st%lu",n,lw+strcspn(lw," ")+1,(unsigned long)d.depthAttachment.loadAction,(unsigned long)d.depthAttachment.storeAction);
   if(h.size()<12)h.push_back(hb);
  }
 }
 if(d.renderTargetArrayLength>1) {
  const uint64_t seen=gCenRta2++;
  if(seen<6)NBLOG(@"native-metal: cenM n%d ra%lu %s %@",n,(unsigned long)d.renderTargetArrayLength,tex?visionKind(tex):"none",tex?visionTexDesc(tex):@"-");
 }
 if(n==100 || n==1000)visionCensusPipeRows(n==100?"n100":"n1000");
 const bool closeC=n==501,closeA=n==2401,closeB=n==20401,closeD=n==30401;
 if(closeC || closeA || closeB || closeD) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,400*NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
   visionCensusEmit(closeC?2:closeA?0:closeD?3:1,false);
   visionCensusPipeRows(closeC?"n501":closeA?"n2401":closeD?"n30401":"n20401");
  });
 }
 int w=(n>=2000 && n<=2400)?1:(n>=20000 && n<=20400)?2:(n>=101 && n<=500)?3:(n>=30000 && n<=30400)?4:(n>=60000 && n<=60400 && visionDiag())?5:0;
 if(w==4 && [tex isKindOfClass:[NBTexture class]]) {   // kit 30: window D lists the scene-side targets only: not the 1920x1080 f81 layers, not the 776x24 strips
  NBTexture *x=tex;
  if((x.width==1920 && x.height==1080 && x.pixelFormat==81) || (x.width==776 && x.height==24))w=0;
 }
 gCenCur.store(w?w-1:-1);
 const bool pbT=visionPbWant(tex,n);   // kit 40: the presented layer target is a census pass of its own (window 6)
 if(!w && pbT)w=6;
 if(!w)return;
 char desc[96];
 if([tex isKindOfClass:[NBTexture class]]) {
  NBTexture *t=tex;
  const NSUInteger samples=[t respondsToSelector:@selector(sampleCount)]?[(id<MTLTexture>)t sampleCount]:1;
  snprintf(desc,sizeof desc,"%c%u %lux%lu f%lu t%lu s%lu a%lu l%lu",visionKindLetter(t),t.surface?(unsigned)IOSurfaceGetID(t.surface):0u,(unsigned long)t.width,
           (unsigned long)t.height,(unsigned long)t.pixelFormat,(unsigned long)[(id<MTLTexture>)t textureType],(unsigned long)samples,
           (unsigned long)d.renderTargetArrayLength,(unsigned long)c.slice);
 } else snprintf(desc,sizeof desc,"%s a%lu",tex?"other":"none",(unsigned long)d.renderTargetArrayLength);
 VCen *cen=[VCen new];
 cen->win=w;cen->key=[NSString stringWithUTF8String:desc];cen->names=[NSMutableArray array];
 cen->tex=[tex isKindOfClass:[NBTexture class]]?tex:nil;
 cen->store=(int)c.storeAction;
 cen->arr=(int)d.renderTargetArrayLength;
 cen->dtex=d.depthAttachment.texture;
 {   // kit 36: the pass's depth and stencil attachments (format/load/clear/store) and its colour 0 actions
  MTLRenderPassDepthAttachmentDescriptor *dp=d.depthAttachment;MTLRenderPassStencilAttachmentDescriptor *sp=d.stencilAttachment;
  char b[120];
  snprintf(b,sizeof b,"d%lu/%lu/%g/%lu s%lu/%lu/%lu/%lu c%lu/%lu",dp.texture?(unsigned long)dp.texture.pixelFormat:0ul,(unsigned long)dp.loadAction,dp.clearDepth,
           (unsigned long)dp.storeAction,sp.texture?(unsigned long)sp.texture.pixelFormat:0ul,(unsigned long)sp.loadAction,(unsigned long)sp.clearStencil,
           (unsigned long)sp.storeAction,(unsigned long)c.loadAction,(unsigned long)c.storeAction);
  cen->dinfo=[NSString stringWithUTF8String:b];
 }
 ((NBEncoder *)encoder).cen=cen;
 if(pbT)visionPbBegin(encoder,d,n);
}
static void visionCensusPipe(id encoder,id state) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 NSArray *pn=state?objc_getAssociatedObject(state,"vpn"):nil;
 c->cv=pn.count>=3?pn[1]:(state?@"?":@"nil");
 c->cf=pn.count>=3?pn[2]:@"?";
 if(c->tex && pn.count>=3){std::lock_guard<std::mutex> g(gLastLock);auto f=gLastW.find((uintptr_t)c->tex);if(f!=gLastW.end() && f->second.find(' ',f->second.find(' ')+1)==std::string::npos)f->second+=std::string(" ")+[pn[2] UTF8String];}
}
static std::atomic<int> gDvRows{0};
static void visionCenState(id encoder,int kind,NSString *text) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 if(kind==1)c->sc=text;else if(kind==2)c->ds=text;else if(kind==3)c->cull=text;else if(kind==4)c->sref=text;
}
static void visionCenViewport(id encoder,double x,double y,double w,double h) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 c->vpx=x;c->vpy=y;c->vpw=w;c->vph=h;c->vsrc=1;
}
static void visionCenUse(id encoder,id resource) {   // kit 37: useResource, the way an argument buffer's textures are made resident
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 if([resource isKindOfClass:[NBTexture class]]){if(!c->utex)c->utex=[NSMutableArray array];if(c->utex.count<24 && ![c->utex containsObject:resource])[c->utex addObject:resource];}
 else c->nubuf++;
}
static void visionCenFragBuf(id encoder,id buffer,NSUInteger offset,NSUInteger index) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c || !buffer)return;
 if(!c->fbuf)c->fbuf=[NSMutableString string];
 if(c->fbuf.length<60)[c->fbuf appendFormat:@"%lu:%lu@%lu ",(unsigned long)index,(unsigned long)[(id<MTLBuffer>)buffer length],(unsigned long)offset];
}
static void visionCenFragSampler(id encoder,NSUInteger index) {(void)index;VCen *c=((NBEncoder *)encoder).cen;if(c)c->nsamp++;}
static void visionCenAmp(id encoder,NSUInteger count,const uint32_t *maps) {   // kit 36: what setVertexAmplificationCount:viewMappings: was given
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 c->ampN=(int)count;c->ampNull=maps?0:1;c->ampSeen++;
 for(int i=0;i<4;i++)c->ampMap[i]=maps?maps[i]:0;
}
static void visionCenViewports(id encoder,double x,double y,double w,double h,NSUInteger n) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 c->vpx=x;c->vpy=y;c->vpw=w;c->vph=h;c->vsrc=(int)n;
}
static std::atomic<int> gCmpPasses{0};
static void visionCenFragTex(id encoder,id texture,NSUInteger index) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 if(!c->ftex)c->ftex=[NSMutableDictionary dictionary];
 if(texture)c->ftex[@(index)]=texture;else [c->ftex removeObjectForKey:@(index)];
}
// kit 35: the textures a compose draw samples: each one's description, and (once the command buffer is done) a 5x5 grid of its first two slices.
__attribute__((unused)) static void visionCmpRows(NSDictionary *bound,int k,const char *tag) {
 for(NSNumber *slot in [bound.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
  id<MTLTexture> x=bound[slot];
  if(![(id)x isKindOfClass:[NBTexture class]]){NBLOG(@"native-metal: %s%d t%@ foreign %s",tag,k,slot,object_getClassName(x));continue;}
  NBTexture *tt=(NBTexture *)x;
  const size_t w=tt.width,h=tt.height,bpt=sharedBytesPerTexel((NSUInteger)tt.pixelFormat);
  const NSUInteger layers=tt.textureType==MTLTextureType2DArray?std::min<NSUInteger>(tt.arrayLength,2):1;
  char nz[48]="-";
  if(bpt && bpt<=8 && !sharedDepthStencil((NSUInteger)tt.pixelFormat) && w>=5 && h>=5 && tt.textureType!=MTLTextureType3D && tt.textureType!=MTLTextureTypeCube && tt.textureType!=MTLTextureTypeCubeArray && [tt sampleCount]<=1) {
   static const double at[5]={0.1,0.3,0.5,0.7,0.9};
   std::vector<uint8_t> line(w*bpt);
   nz[0]=0;
   for(NSUInteger l=0;l<layers;l++) {
    int n=0;
    for(int j=0;j<5;j++) {
     [x getBytes:line.data() bytesPerRow:w*bpt bytesPerImage:w*bpt fromRegion:MTLRegionMake3D(0,(size_t)(at[j]*h),0,w,1,1) mipmapLevel:0 slice:l];
     for(int i=0;i<5;i++){const uint8_t *p=&line[(size_t)(at[i]*w)*bpt];bool any=false;for(size_t b=0;b<bpt;b++)if(p[b])any=true;if(any)n++;}
    }
    char b[12];snprintf(b,sizeof b,"%s%d",l?"/":"",n);strncat(nz,b,sizeof nz-strlen(nz)-1);
   }
  }
  NBLOG(@"native-metal: %s%d t%@ %c%u %lux%lu f%lu a%lu nz=%s",tag,k,slot,visionKindLetter(tt),tt.surface?(unsigned)IOSurfaceGetID(tt.surface):0u,(unsigned long)w,(unsigned long)h,
        (unsigned long)tt.pixelFormat,(unsigned long)tt.arrayLength,nz);
 }
}
// ---- kit 37: what a pass drew from. Textures are described when a draw is made and read inside the same command buffer, after the pass
// (25 single texels of a 5x5 grid of slice 0, copied by a blit), the writes our side saw into a surface, the last pass into a texture, the depth
// texture's passes, and the per-process summary row.
static std::mutex gSurfLock;static std::map<uint32_t,uint64_t> gSurfWrites;
static void visionSurfWrite(id texture) {
 if(!visionCensusOn())return;
 if(![texture isKindOfClass:[NBTexture class]] || !((NBTexture *)texture).surface)return;
 std::lock_guard<std::mutex> g(gSurfLock);
 gSurfWrites[IOSurfaceGetID(((NBTexture *)texture).surface)]++;
}
static std::string visionTexLine(id texture) {
 if(![texture isKindOfClass:[NBTexture class]])return std::string("foreign ")+object_getClassName(texture);
 NBTexture *t=texture;uint64_t w=0;
 if(t.surface){std::lock_guard<std::mutex> g(gSurfLock);auto it=gSurfWrites.find(IOSurfaceGetID(t.surface));if(it!=gSurfWrites.end())w=it->second;}
 char b[160];
 snprintf(b,sizeof b,"%c%u %lux%lu f%lu t%lu a%lu m%lu w%llu",visionKindLetter(t),t.surface?(unsigned)IOSurfaceGetID(t.surface):0u,(unsigned long)t.width,(unsigned long)t.height,
          (unsigned long)t.pixelFormat,(unsigned long)[(id<MTLTexture>)t textureType],(unsigned long)[(id<MTLTexture>)t arrayLength],(unsigned long)[(id<MTLTexture>)t mipmapLevelCount],
          (unsigned long long)w);
 return b;
}
static std::atomic<int> gCopyEntries{0};
static void visionCopyRegister(id encoder,const char *tag,int k,NSDictionary *bound,NSArray *extra) {
 NSMutableArray *list=objc_getAssociatedObject(encoder,"d3");
 if(!list){list=[NSMutableArray array];objc_setAssociatedObject(encoder,"d3",list,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 NSMutableArray *items=[NSMutableArray array];
 for(NSNumber *slot in [bound.allKeys sortedArrayUsingSelector:@selector(compare:)])[items addObject:@[[NSString stringWithFormat:@"t%@",slot],bound[slot]]];
 for(NSUInteger i=0;i<extra.count && i<8;i++)[items addObject:@[[NSString stringWithFormat:@"u%lu",(unsigned long)i],extra[i]]];
 int shown=0;
 for(NSArray *it in items) {
  if(shown++>=14)break;
  id tex=it[1];
  NBLOG(@"native-metal: %s%d %@ %s",tag,k,it[0],visionTexLine(tex).c_str());
  if(![tex isKindOfClass:[NBTexture class]])continue;
  std::string last;
  {std::lock_guard<std::mutex> g(gLastLock);auto f=gLastW.find((uintptr_t)tex);if(f!=gLastW.end())last=f->second;}
  NBLOG(@"native-metal: %sw%d %@ %.30s",tag,k,it[0],last.empty()?"never a target":last.c_str());
  if(gCopyEntries.fetch_add(1)<400)[list addObject:@{@"tag":[NSString stringWithUTF8String:tag],@"k":@(k),@"s":it[0],@"t":tex}];
 }
}
// kit 40: the bytes of a block and its size in texels, for every format a copy to a buffer takes (0: not known). Extended range, ASTC, BC and ETC/EAC
// textures are read by their blocks: the count of non-zero bytes says whether anything but zero was ever written there.
static size_t visionReadShape(NSUInteger f,int *bw,int *bh) {
 *bw=1;*bh=1;
 if(f==552 || f==553)return 8;
 if(f==554 || f==555)return 4;
 static const int ab[14][2]={{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}};
 static const int off[14]={0,1,2,3,4,6,7,8,9,10,11,12,13,14};
 for(int base:{186,204,222})for(int i=0;i<14;i++)if(f==(NSUInteger)(base+off[i])){*bw=ab[i][0];*bh=ab[i][1];return 16;}
 *bw=4;*bh=4;
 switch(f) {
  case 130: case 131: case 140: case 141: case 170: case 171: case 176: case 177: case 178: case 179: return 8;
  case 132: case 133: case 134: case 135: case 142: case 143: case 150: case 151: case 152: case 153: case 172: case 173: case 174: case 175: return 16;
 }
 *bw=1;*bh=1;
 if(sharedDepthStencil(f))return 0;
 const size_t b=sharedBytesPerTexel(f);
 return b>16?0:b;
}
static const char *visionReadWhy(NBTexture *t,size_t bytes) {
 const MTLTextureType ty=[(id<MTLTexture>)t textureType];
 if(sharedDepthStencil((NSUInteger)t.pixelFormat))return "ns:depth/stencil";
 if(!bytes)return "ns:format";
 if([(id<MTLTexture>)t sampleCount]>1)return "ns:multisample";
 if(ty!=MTLTextureType2D && ty!=MTLTextureType2DArray)return "ns:type";
 if(t.width<5 || t.height<5)return "ns:tiny";
 return nullptr;
}
static void visionCopyFlush(id encoder) {
 NSMutableArray *list=objc_getAssociatedObject(encoder,"d3");
 if(!list)return;
 objc_setAssociatedObject(encoder,"d3",nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 id<MTLCommandBuffer> cb=(id<MTLCommandBuffer>)((NBEncoder *)encoder).commandBuffer;
 if(!cb || !list.count)return;
 static const double at[5]={0.1,0.3,0.5,0.7,0.9};
 id<MTLBlitCommandEncoder> blit=nil;
 NSMutableArray *done=[NSMutableArray array];
 for(NSDictionary *e in list) {
  NBTexture *t=e[@"t"];
  int bw=1,bh=1;
  const size_t bpt=visionReadShape((NSUInteger)t.pixelFormat,&bw,&bh);
  const char *why=visionReadWhy(t,bpt);
  if(why) {
   NBLOG(@"native-metal: %@r%@ %@ nz=- (%s f%lu)",e[@"tag"],e[@"k"],e[@"s"],why,(unsigned long)t.pixelFormat);
   continue;
  }
  id<MTLBuffer> buffer=[(id<MTLDevice>)gDeviceObject newBufferWithLength:25*bpt options:MTLResourceStorageModeShared];
  if(!buffer)continue;
  if(!blit)blit=[cb blitCommandEncoder];
  if(!blit)return;
  for(int j=0;j<5;j++)for(int i=0;i<5;i++) {
   const size_t ox=((size_t)(at[i]*t.width)/(size_t)bw)*(size_t)bw,oy=((size_t)(at[j]*t.height)/(size_t)bh)*(size_t)bh;
   const size_t sw=std::min<size_t>((size_t)bw,(size_t)t.width-ox),sh=std::min<size_t>((size_t)bh,(size_t)t.height-oy);
   [blit copyFromTexture:(id<MTLTexture>)t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(ox,oy,0) sourceSize:MTLSizeMake(sw,sh,1)
      toBuffer:buffer destinationOffset:(j*5+i)*bpt destinationBytesPerRow:bpt destinationBytesPerImage:bpt];
  }
  [done addObject:@[e[@"tag"],e[@"k"],e[@"s"],buffer,@(bpt)]];
 }
 if(!blit)return;
 [blit endEncoding];
 [cb addCompletedHandler:^(id<MTLCommandBuffer> d0) {(void)d0;
  for(NSArray *x in done) {
   id<MTLBuffer> buffer=x[3];const size_t bpt=[x[4] unsignedLongValue];
   const uint8_t *p=(const uint8_t *)buffer.contents;int n=0,nzb=0;
   for(int q=0;q<25;q++){bool any=false;for(size_t b=0;b<bpt;b++)if(p[q*bpt+b]){any=true;nzb++;}if(any)n++;}
   char hex[40]="";for(size_t b=0;b<bpt && b<8;b++){char h[4];snprintf(h,sizeof h,"%02X",p[12*bpt+b]);strncat(hex,h,sizeof hex-strlen(hex)-1);}
   NBLOG(@"native-metal: %@r%@ %@ nz=%d/25 b%d/%zu c=%s",x[0],x[1],x[2],n,nzb,(size_t)25*bpt,hex);
  }
 }];
}
// ---- kit 40: which draw paints the black pixels of the presented 1080p layer target ----
// Phase 0: the first 6 passes into a 1920x1080 f81 surface from pass 40000 on are copied whole (after the pass, by a blit in the same command buffer):
// each is read as a 48x27 grid (a texel every 40 px) and the grid with most non-black points gives up to 6 probe texels, exactly black (rgb 0) with a
// non-black neighbour 40 px away (bp rows, bm: the map). Phase 1: the plug-in cannot read a texel in the middle of a pass (the pass is one render
// encoder on the runtime's side), so the draws are told apart by passes: per target pass of a command buffer (slot 0..2: its order among the target
// passes of that buffer) one frame runs the pass with its first L draws only (the rest skipped, as NATIVE_METAL_SKIP_DRAWS does) and reads the probes
// after it, in the same command buffer. L=0 gives the texels before the pass's draws, L=all the final ones, then a bisection finds the first
// draw after which a probe differs from the L=0 value (bs rows: one per frame tested, so a few dozen frames of a pass with draws left out).
// A found draw is then run once whole with its state and every texture it samples described and read (bd rows); a pass whose probes never change
// is run once with all draws skipped and every draw recorded (bc: the draws whose scissor and viewport cover a probe; bz: the depth and stencil there).
@interface VPb : NSObject {
@public
 NBTexture *tex;int n,slot,mode,limit,draws,detail;
 id depth,stencil;int cload,cstore,dload,dstore,sload,sstore;double cdepth;unsigned cstencil;
 NSMutableArray *rec;int cover[6];
}
@end
@implementation VPb
@end
struct PbSlot {int st=0,lo=0,hi=0,D=0,pending=0,tests=0,since=0;uint8_t v0[6][4],vh[6][4];};
static std::mutex gPbLock;
static PbSlot gPbSlot[3];
static int gPbN=0,gPbX[6],gPbY[6],gPbPhase=0,gPbGridReq=0,gPbGridDone=0,gPbBestScore=-1;
static uint8_t gPbBest[27][48][4];
static std::atomic<int> gPbRows{0};
static bool visionPbWant(id tex,int n) {
 if(n<40000 || gPbPhase>=2 || !visionProbeOn() || ![tex isKindOfClass:[NBTexture class]])return false;
 NBTexture *t=tex;
 return t.width==1920 && t.height==1080 && t.pixelFormat==81 && t.surface;
}
static void visionPbFormats() {   // once: the formats the Home grid's textures use, as this device makes them
 static const NSUInteger fm[]={552,554,550,115,70,81,190};
 for(int k=0;k<7;k++) {
  const NSUInteger f=fm[k];
  MTLTextureDescriptor *d=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)f width:64 height:64 mipmapped:NO];
  d.storageMode=MTLStorageModePrivate;
  d.usage=(f>=186 && f<=236)?MTLTextureUsageShaderRead:(MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget);
  id<MTLTexture> t=[(id<MTLDevice>)gDeviceObject newTextureWithDescriptor:d];
  if(!t) {
   NBLOG(@"native-metal: fmt%d f%lu nil (not made)",k,(unsigned long)f);
   const char *why=nmb_last_error();visionRows("fmt",k,"e",why?why:"-",3);
   continue;
  }
  char rep[240]="?";
  if([(id)t isKindOfClass:[NBTexture class]] && ((NBTexture *)t).handle)nmb_texture_format_report(((NBTexture *)t).handle,rep,sizeof rep);
  NBLOG(@"native-metal: fmt%d f%lu made",k,(unsigned long)f);
  visionRows("fmt",k,"v",rep,3);
 }
 NBLOG(@"native-metal: fmtX XR sampled: float sample/gather/read mapped");
 NBLOG(@"native-metal: fmtX by lower::texture::extended_unorm per");
 NBLOG(@"native-metal: fmtX texture word (src); bias 384 scale 510");
 NBLOG(@"native-metal: fmtX missing support: newTexture is nil, not 0");
}
static void visionPbGrid(int n,int draws,int slot,const uint8_t *img) {
 uint8_t g[27][48][4];int black=0,non=0;
 for(int j=0;j<27;j++)for(int i=0;i<48;i++){memcpy(g[j][i],img+((size_t)(j*40+20)*1920+(size_t)(i*40+20))*4,4);
  if(!g[j][i][0] && !g[j][i][1] && !g[j][i][2])black++;else non++;}
 NBLOG(@"native-metal: bg%d n%d s%d d%d bk%d nb%d",gPbGridDone,n,slot,draws,black,non);
 std::lock_guard<std::mutex> lk(gPbLock);
 gPbGridDone++;
 if(black>0 && non>gPbBestScore){gPbBestScore=non;memcpy(gPbBest,g,sizeof g);}
 if(gPbGridDone<6)return;
 if(gPbBestScore<0){NBLOG(@"native-metal: bp none: no grid had an exactly black texel");gPbPhase=2;return;}
 std::vector<std::pair<int,int>> cand;
 for(int j=0;j<27;j++)for(int i=0;i<48;i++) {
  if(gPbBest[j][i][0] || gPbBest[j][i][1] || gPbBest[j][i][2])continue;
  bool nb=false;
  const int dx[4]={-1,1,0,0},dy[4]={0,0,-1,1};
  for(int q=0;q<4;q++){const int a=i+dx[q],b=j+dy[q];if(a<0||b<0||a>=48||b>=27)continue;if(gPbBest[b][a][0]||gPbBest[b][a][1]||gPbBest[b][a][2])nb=true;}
  if(nb)cand.push_back({i,j});
 }
 {std::string row;
  for(int j=0;j<27;j++){row.clear();for(int i=0;i<48;i++)row+=(gPbBest[j][i][0]||gPbBest[j][i][1]||gPbBest[j][i][2])?'#':'.';visionRows("bm",j,"r",row,2);}}
 if(cand.empty()){NBLOG(@"native-metal: bp none: %d black texels, none beside a non-black one",black);gPbPhase=2;return;}
 const int want=std::min<int>(6,(int)cand.size());
 for(int k=0;k<want;k++) {
  const auto &c=cand[(size_t)k*cand.size()/want];
  gPbX[k]=c.first*40+20;gPbY[k]=c.second*40+20;
  NBLOG(@"native-metal: bp%d %d,%d (of %zu)",k,gPbX[k],gPbY[k],cand.size());
 }
 gPbN=want;gPbPhase=1;
}
static void visionPbBegin(id encoder,MTLRenderPassDescriptor *d,int n) {
 NBEncoder *e=(NBEncoder *)encoder;
 VPb *p=[VPb new];
 p->tex=(NBTexture *)d.colorAttachments[0].texture;p->n=n;p->limit=0x7fffffff;p->mode=0;p->detail=-1;p->slot=0;
 id cb=e.commandBuffer;
 if(cb){@synchronized(cb){NSNumber *c=objc_getAssociatedObject(cb,"pbslot");const int s=c?c.intValue:0;objc_setAssociatedObject(cb,"pbslot",@(s+1),OBJC_ASSOCIATION_RETAIN_NONATOMIC);p->slot=s;}}
 p->depth=d.depthAttachment.texture;p->stencil=d.stencilAttachment.texture;
 p->cload=(int)d.colorAttachments[0].loadAction;p->cstore=(int)d.colorAttachments[0].storeAction;
 p->dload=(int)d.depthAttachment.loadAction;p->dstore=(int)d.depthAttachment.storeAction;p->cdepth=d.depthAttachment.clearDepth;
 p->sload=(int)d.stencilAttachment.loadAction;p->sstore=(int)d.stencilAttachment.storeAction;p->cstencil=d.stencilAttachment.clearStencil;
 static dispatch_once_t once;
 dispatch_once(&once,^{dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionPbFormats();});});
 {
  std::lock_guard<std::mutex> g(gPbLock);
  if(gPbPhase==0){if(gPbGridReq<6){gPbGridReq++;p->mode=1;}}
  else if(gPbPhase==1 && p->slot<3) {
   PbSlot &s=gPbSlot[p->slot];
   if(s.pending && n-s.since>800)s.pending=0;   // its pass never came back
   if(!s.pending && s.st<5) {
    s.pending=1;s.since=n;
    if(s.st==0){p->mode=2;p->limit=0;}
    else if(s.st==1){p->mode=2;}
    else if(s.st==2){p->mode=2;p->limit=(s.lo+s.hi)/2;}
    else if(s.st==3){p->mode=3;p->detail=s.lo;}
    else if(s.st==4){p->mode=4;p->limit=0;p->rec=[NSMutableArray array];}
   }
  }
 }
 if(p->mode)objc_setAssociatedObject(encoder,"pb",p,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void visionPbDetail(id encoder,VCen *c,VPb *p) {
 NBRenderEncoder *re=(NBRenderEncoder *)encoder;
 const int k=p->slot;
 uint8_t b0[4]={},b1[4]={};int pj=-1;
 {std::lock_guard<std::mutex> g(gPbLock);PbSlot &s=gPbSlot[k];
  for(int j=0;j<gPbN;j++)if(memcmp(s.v0[j],s.vh[j],4)){pj=j;memcpy(b0,s.v0[j],4);memcpy(b1,s.vh[j],4);break;}}
 char b[200];
 snprintf(b,sizeof b,"bd%d n%d draw %d p%d %02x%02x%02x%02x>%02x%02x%02x%02x",k,p->n,p->detail,pj,b0[2],b0[1],b0[0],b0[3],b1[2],b1[1],b1[0],b1[3]);
 NBLOG(@"native-metal: %s",b);
 visionRows("bd",k,"p",std::string(c->cf.UTF8String?:"?")+" "+std::string(c->key.UTF8String?:"?"),3);
 visionRows("bd",k,"v",std::string(c->cv.UTF8String?:"-"),2);
 NSArray *pn=objc_getAssociatedObject(re.curState,"vpn");
 NSString *fk=objc_getAssociatedObject(re.curState,"vfk");
 char s[300];
 snprintf(s,sizeof s,"%s sc%s v%llu i%llu ds%s sr%s vp%g,%g,%gx%g",pn.count>3?[pn[3] UTF8String]:"-",c->sc.UTF8String?:"def",(unsigned long long)c->verts,(unsigned long long)c->inst,
          c->ds.UTF8String?:"-",c->sref.UTF8String?:"-",c->vpx,c->vpy,c->vpw,c->vph);
 visionRows("bd",k,"s",s,7);
 visionRows("bd",k,"k",fk.UTF8String?:"-",8);
 snprintf(s,sizeof s,"fb %s smp%d ub%d cu%s",c->fbuf.length?c->fbuf.UTF8String:"-",c->nsamp,c->nubuf,c->cull.UTF8String?:"-");
 visionRows("bd",k,"b",s,3);
 visionCopyRegister(encoder,"bdt",k,c->ftex?[c->ftex copy]:@{},c->utex?[c->utex copy]:nil);
}
static void visionPbCover(VCen *c,VPb *p,int i) {
 double sx=0,sy=0,sw=1920,sh=1080;
 if(c->sc){unsigned long a,b,w,h;if(sscanf(c->sc.UTF8String,"%lu,%lu,%lux%lu",&a,&b,&w,&h)==4){sx=a;sy=b;sw=w;sh=h;}}
 double vx=0,vy=0,vw=1920,vh=1080;
 if(c->vsrc>0){vx=c->vpx;vy=c->vpy;vw=c->vpw;vh=c->vph;}
 unsigned mask=0;
 for(int k=0;k<gPbN;k++) {
  const double x=gPbX[k],y=gPbY[k];
  if(x>=sx && x<sx+sw && y>=sy && y<sy+sh && x>=vx && x<vx+vw && y>=vy && y<vy+vh){mask|=1u<<k;p->cover[k]++;}
 }
 if(mask && p->rec.count<36) {
  NSString *cf=visionClip(c->cf?:@"-",14),*cv=visionClip(c->cv?:@"-",12),*ds=visionClip(c->ds?:@"-",22);
  [p->rec addObject:[NSString stringWithFormat:@"%d m%x %@/%@ %@ sr%@",i,mask,cv,cf,ds,c->sref?:@"-"]];
 }
}
static BOOL visionPbSkip(id encoder) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return NO;
 VPb *p=objc_getAssociatedObject(encoder,"pb");
 if(!p)return NO;
 const int i=p->draws++;
 if(p->mode==3 && i==p->detail)visionPbDetail(encoder,c,p);
 if(p->mode==4)visionPbCover(c,p,i);
 return i>=p->limit;
}
static void visionPbDone(VPb *p,const uint8_t *b,int N,bool depth) {
 uint8_t cur[6][4];
 for(int k=0;k<N;k++)memcpy(cur[k],b+k*16,4);
 std::lock_guard<std::mutex> g(gPbLock);
 PbSlot &s=gPbSlot[p->slot];
 s.pending=0;s.tests++;
 auto changed=[&](bool vs0)->int{int x=-1;for(int k=0;k<N;k++)if(memcmp(cur[k],vs0?s.v0[k]:s.vh[k],4)){x=k;break;}return x;};
 char row[160];
 if(p->mode==2) {
  if(s.st==0) {
   memcpy(s.v0,cur,sizeof cur);s.st=1;
   snprintf(row,sizeof row,"bs%d t%d L0 D%d before %02x%02x%02x%02x ld%d",p->slot,s.tests,p->draws,cur[0][2],cur[0][1],cur[0][0],cur[0][3],p->cload);
  } else if(s.st==1) {
   s.D=p->draws;
   const int x=changed(true);
   if(x<0 || s.D<1){s.st=4;snprintf(row,sizeof row,"bs%d t%d all D%d NO CHANGE p0 %02x%02x%02x%02x",p->slot,s.tests,s.D,cur[0][2],cur[0][1],cur[0][0],cur[0][3]);}
   else {memcpy(s.vh,cur,sizeof cur);s.lo=0;s.hi=s.D;s.st=(s.hi-s.lo<=1)?3:2;
    snprintf(row,sizeof row,"bs%d t%d all D%d change p%d %02x%02x%02x%02x",p->slot,s.tests,s.D,x,cur[x][2],cur[x][1],cur[x][0],cur[x][3]);}
  } else {
   const int x=changed(true);
   if(x>=0){s.hi=p->limit;memcpy(s.vh,cur,sizeof cur);}else s.lo=p->limit;
   if(s.hi-s.lo<=1)s.st=3;
   snprintf(row,sizeof row,"bs%d t%d L%d D%d ch%d lo%d hi%d",p->slot,s.tests,p->limit,p->draws,x>=0?1:0,s.lo,s.hi);
  }
  if(gPbRows.fetch_add(1)<90)NBLOG(@"native-metal: %s",row);
 } else if(p->mode==3) {
  s.st=5;
  const int x=changed(false);
  NBLOG(@"native-metal: bd%d aft D%d draws, probes now %s the found value",p->slot,p->draws,x<0?"at":"off");
 } else if(p->mode==4) {
  s.st=5;
  for(int k=0;k<N;k++) {
   float df;memcpy(&df,b+(6+k)*16,4);
   NBLOG(@"native-metal: bz%d p%d %d,%d c%02x%02x%02x%02x d%g s%u%s",p->slot,k,gPbX[k],gPbY[k],cur[k][2],cur[k][1],cur[k][0],cur[k][3],depth?df:0.0,(unsigned)b[(12+k)*16],depth?"":" (not read)");
  }
 }
}
static void visionPbAfter(id encoder) {
 NBEncoder *e=(NBEncoder *)encoder;
 VPb *p=objc_getAssociatedObject(encoder,"pb");
 if(!p)return;
 objc_setAssociatedObject(encoder,"pb",nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 id<MTLCommandBuffer> cb=(id<MTLCommandBuffer>)e.commandBuffer;
 NBTexture *t=p->tex;
 if(!cb || !t)return;
 if(p->mode==1) {
  const size_t w=t.width,h=t.height;
  id<MTLBuffer> buffer=[(id<MTLDevice>)gDeviceObject newBufferWithLength:w*h*4 options:MTLResourceStorageModeShared];
  if(!buffer)return;
  id<MTLBlitCommandEncoder> blit=[cb blitCommandEncoder];
  if(!blit)return;
  [blit copyFromTexture:(id<MTLTexture>)t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(w,h,1) toBuffer:buffer destinationOffset:0
     destinationBytesPerRow:w*4 destinationBytesPerImage:w*h*4];
  [blit endEncoding];
  const int n=p->n,d=p->draws,s=p->slot;
  [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {(void)done;visionPbGrid(n,d,s,(const uint8_t *)buffer.contents);}];
  return;
 }
 if(gPbN<=0)return;
 const int N=gPbN;
 if(p->mode==4) {   // the draws that cover a probe, and the pass's depth and stencil
  char b[200];
  snprintf(b,sizeof b,"bc%d n%d D%d cov %d,%d,%d,%d,%d,%d ld%d st%d",p->slot,p->n,p->draws,p->cover[0],p->cover[1],p->cover[2],p->cover[3],p->cover[4],p->cover[5],p->cload,p->cstore);
  NBLOG(@"native-metal: %s",b);
  NSMutableString *all=[NSMutableString string];
  for(NSString *r in p->rec){[all appendString:r];[all appendString:@";"];}
  visionRows("bc",p->slot,"d",all.length?all.UTF8String:"no draw covers a probe",30);
  snprintf(b,sizeof b,"bz%d d ld%d st%d clr%g s ld%d st%d clr%u",p->slot,p->dload,p->dstore,p->cdepth,p->sload,p->sstore,p->cstencil);
  NBLOG(@"native-metal: %s",b);
 }
 id<MTLBuffer> buf=[(id<MTLDevice>)gDeviceObject newBufferWithLength:18*16 options:MTLResourceStorageModeShared];
 if(!buf)return;
 memset(buf.contents,0,18*16);
 id<MTLBlitCommandEncoder> blit=[cb blitCommandEncoder];
 if(!blit)return;
 for(int k=0;k<N;k++)
  [blit copyFromTexture:(id<MTLTexture>)t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake((NSUInteger)gPbX[k],(NSUInteger)gPbY[k],0) sourceSize:MTLSizeMake(1,1,1)
     toBuffer:buf destinationOffset:(NSUInteger)k*16 destinationBytesPerRow:4 destinationBytesPerImage:4];
 bool depth=false;
 if(p->mode==4) {
  id dt=p->depth,st=p->stencil;
  const bool dok=[dt isKindOfClass:[NBTexture class]] && (((NBTexture *)dt).pixelFormat==252 || ((NBTexture *)dt).pixelFormat==260) && ((((NBTexture *)dt).descriptor.options>>4)&15)!=3 &&
                 ((NBTexture *)dt).width>=1920 && ((NBTexture *)dt).height>=1080 && [(id<MTLTexture>)dt sampleCount]==1 && [(id<MTLTexture>)dt textureType]==MTLTextureType2D;
  const bool sok=[st isKindOfClass:[NBTexture class]] && (((NBTexture *)st).pixelFormat==253 || ((NBTexture *)st).pixelFormat==260 || ((NBTexture *)st).pixelFormat==261) &&
                 ((((NBTexture *)st).descriptor.options>>4)&15)!=3 && ((NBTexture *)st).width>=1920 && ((NBTexture *)st).height>=1080 && [(id<MTLTexture>)st sampleCount]==1 &&
                 [(id<MTLTexture>)st textureType]==MTLTextureType2D;
  if(dok) {
   depth=true;
   for(int k=0;k<N;k++)
    [blit copyFromTexture:(id<MTLTexture>)dt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake((NSUInteger)gPbX[k],(NSUInteger)gPbY[k],0) sourceSize:MTLSizeMake(1,1,1)
       toBuffer:buf destinationOffset:(NSUInteger)(6+k)*16 destinationBytesPerRow:4 destinationBytesPerImage:4
       options:((NBTexture *)dt).pixelFormat==260?MTLBlitOptionDepthFromDepthStencil:MTLBlitOptionNone];
  }
  if(sok) {
   for(int k=0;k<N;k++)
    [blit copyFromTexture:(id<MTLTexture>)st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake((NSUInteger)gPbX[k],(NSUInteger)gPbY[k],0) sourceSize:MTLSizeMake(1,1,1)
       toBuffer:buf destinationOffset:(NSUInteger)(12+k)*16 destinationBytesPerRow:1 destinationBytesPerImage:1
       options:((NBTexture *)st).pixelFormat==253?MTLBlitOptionNone:MTLBlitOptionStencilFromDepthStencil];
  }
 }
 [blit endEncoding];
 [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {(void)done;visionPbDone(p,(const uint8_t *)buf.contents,N,depth);}];
}
// kit 35: the 224x192 target, copied by a blit that follows its pass in the same command buffer, then read once the buffer is done.
static void visionAfterPass(id encoder) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(visionCensusOn()){visionPbAfter(encoder);visionCopyFlush(encoder);}
 visionMipRepair(encoder);
 if(!visionCensusOn())return;
 NSDictionary *d2=objc_getAssociatedObject(encoder,"d2");
 if(!d2)return;
 objc_setAssociatedObject(encoder,"d2",nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 NBTexture *tex=d2[@"t"];const int ord=[d2[@"o"] intValue];
 id<MTLCommandBuffer> cb=(id<MTLCommandBuffer>)e.commandBuffer;
 const size_t w=tex.width,h=tex.height,bpt=sharedBytesPerTexel((NSUInteger)tex.pixelFormat);
 const NSUInteger layers=tex.textureType==MTLTextureType2DArray?std::min<NSUInteger>(tex.arrayLength,2):1;
 if(!cb || !bpt || bpt>8 || w<8 || h<8 || w*h*bpt*layers>(4u<<20))return;
 id<MTLBuffer> buffer=[(id<MTLDevice>)gDeviceObject newBufferWithLength:w*h*bpt*layers options:MTLResourceStorageModeShared];
 if(!buffer)return;
 id<MTLBlitCommandEncoder> blit=[cb blitCommandEncoder];
 if(!blit)return;
 for(NSUInteger l=0;l<layers;l++)
  [blit copyFromTexture:(id<MTLTexture>)tex sourceSlice:l sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(w,h,1) toBuffer:buffer
      destinationOffset:l*w*h*bpt destinationBytesPerRow:w*bpt destinationBytesPerImage:w*h*bpt];
 [blit endEncoding];
 [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {(void)done;
  const uint8_t *base=(const uint8_t *)buffer.contents;
  static const double at[5]={0.1,0.3,0.5,0.7,0.9};
  for(NSUInteger l=0;l<layers;l++) {
   const uint8_t *img=base+l*w*h*bpt;
   int grid=0,block=0,total=0;
   for(int j=0;j<5;j++)for(int i=0;i<5;i++){const uint8_t *p=img+((size_t)(at[j]*h)*w+(size_t)(at[i]*w))*bpt;bool any=false;for(size_t b=0;b<bpt;b++)if(p[b])any=true;if(any)grid++;}
   const size_t x0=w/2>=16?w/2-16:0,y0=h/2>=16?h/2-16:0;
   for(size_t y=y0;y<y0+32 && y<h;y++)for(size_t x=x0;x<x0+32 && x<w;x++){const uint8_t *p=img+(y*w+x)*bpt;bool any=false;for(size_t b=0;b<bpt;b++)if(p[b])any=true;total++;if(any)block++;}
   NBLOG(@"native-metal: st D%dp L%lu %lux%lu g=%d/25 c32=%d/%d",ord,(unsigned long)l,(unsigned long)w,(unsigned long)h,grid,block,total);
  }
 }];
}
static std::atomic<int> gEwDraws{0},gEwCa{0},gFxN{0};
static void visionCensusDraw(id encoder) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 c->draws++;
 if(objc_getAssociatedObject(((NBRenderEncoder *)encoder).curState,"vamp"))c->ampDraws++;
 if(c->win==5 && c->cf && ([c->cf containsString:@"fsCALayer"] || [c->cf containsString:@"fsRealityPbr"] || [c->cf containsString:@"fsUnlit"] || [c->cf containsString:@"fsSurface"])) {
  // kit 37: window E (passes 60000-60400): the first 8 fsCALayer draws and the first 6 of the others: target, state, constants, every texture bound or made resident
  const bool ca=[c->cf containsString:@"fsCALayer"];
  int k=-1;
  if(ca){const int n=gEwCa++;if(n<8)k=10+n;}else{const int n=gEwDraws++;if(n<6)k=n;}
  if(k>=0) {
   NBRenderEncoder *re=(NBRenderEncoder *)encoder;
   visionRows("ew",k,"p",std::string(c->cf.UTF8String?:"?")+" "+std::string(c->key.UTF8String?:"?"),3);
   visionRows("ew",k,"v",std::string(c->cv.UTF8String?:"-"),2);
   NSArray *pn=objc_getAssociatedObject(re.curState,"vpn");
   NSString *fk=objc_getAssociatedObject(re.curState,"vfk");
   char b[260];
   snprintf(b,sizeof b,"%s sc%s v%llu i%llu ds%s sr%s",pn.count>3?[pn[3] UTF8String]:"-",c->sc.UTF8String?:"def",(unsigned long long)c->verts,(unsigned long long)c->inst,c->ds.UTF8String?:"-",c->sref.UTF8String?:"-");
   visionRows("ew",k,"s",b,6);
   visionRows("ew",k,"k",fk.UTF8String?:"-",8);
   snprintf(b,sizeof b,"fb %s smp%d ub%d",c->fbuf.length?c->fbuf.UTF8String:"-",c->nsamp,c->nubuf);
   visionRows("ew",k,"b",b,3);
   visionCopyRegister(encoder,"ewt",k,c->ftex?[c->ftex copy]:@{},c->utex?[c->utex copy]:nil);
  }
 }
 if(visionDiag() && c->cf && objc_getAssociatedObject(((NBRenderEncoder *)encoder).curState,"vfb") && gFxN.load()<8) {   // kit 39: a draw by a pipeline made after a refusal of its vertex function
  const int k=gFxN++;
  if(k<8) {
   NBRenderEncoder *re=(NBRenderEncoder *)encoder;
   visionRows("fx",k,"p",std::string(c->cf.UTF8String?:"?")+" w"+std::to_string(c->win)+" "+std::string(c->key.UTF8String?:"?"),3);
   visionRows("fx",k,"v",std::string(c->cv.UTF8String?:"-"),2);
   NSString *fk=objc_getAssociatedObject(re.curState,"vfk");
   visionRows("fx",k,"k",fk.UTF8String?:"-",8);
   visionCopyRegister(encoder,"fxt",k,c->ftex?[c->ftex copy]:@{},c->utex?[c->utex copy]:nil);
  }
 }
 if(c->win==4 && c->cv && c->tex && [c->cv containsString:@"CALayer"] && gDvRows.load()<4) {   // kit 32: the state a CALayer draw runs in
  const int k=gDvRows++;
  if(k<4) {
   NSArray *pn=objc_getAssociatedObject(((NBRenderEncoder *)encoder).curState,"vpn");
   NSString *src=c->vsrc==0?@"def":c->vsrc==1?@"set":[NSString stringWithFormat:@"set%d",c->vsrc];
   NSString *text=[NSString stringWithFormat:@"%lux%lu vp %@ %g,%g,%gx%g sc%@ v%llu i%llu st%d cu%@ ds%@ %@",(unsigned long)c->tex.width,(unsigned long)c->tex.height,src,c->vpx,c->vpy,c->vpw,c->vph,
                   c->sc?:@"def",(unsigned long long)c->verts,(unsigned long long)c->inst,c->store,c->cull?:@"-",c->ds?:@"-",pn.count>3?pn[3]:@"-"];
   visionRows("dv",k,"v",text.UTF8String,8);
  }
 }
 if(visionDiag() && !c->cmpDone && c->cf && [c->cf containsString:@"Compose"] && c->ftex.count && gCmpPasses.load()<3) {   // kit 35 (kit 36: any Compose function; kit 37: read inside the command buffer)
  c->cmpDone=1;
  const int k=gCmpPasses++;
  if(k<3) {
   NBLOG(@"native-metal: cmp%d %@ %lux%lu f%lu",k,visionClip(c->cf,22),(unsigned long)c->tex.width,(unsigned long)c->tex.height,(unsigned long)c->tex.pixelFormat);
   visionCopyRegister(encoder,"cmp",k,[c->ftex copy],nil);
  }
 }
  if(c->cv && c->names.count<6) {
  NSString *k=[NSString stringWithFormat:@"%@\x01%@",c->cv,c->cf?:@"-"];
  if(![c->names containsObject:k])[c->names addObject:k];
 }
}
static void visionCensusVerts(id encoder,NSUInteger count,NSUInteger instances) {
 VCen *c=((NBEncoder *)encoder).cen;
 if(!c)return;
 c->verts+=(uint64_t)count*instances;c->inst+=instances;
}
static void visionCensusComputeSet(id encoder,id state) {
 NSString *n=state?objc_getAssociatedObject(state,"vcn"):nil;
 objc_setAssociatedObject(encoder,"vcn",n?:@"?",OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void visionCensusDispatch(id encoder) {
 const int w=gCenCur.load();
 if(w<0)return;
 NSString *n=objc_getAssociatedObject(encoder,"vcn");
 std::lock_guard<std::mutex> g(gCenLock);
 gCenWin[w].dispatches++;gCenWin[w].cp[n?n.UTF8String:"?"]++;
}
static void visionCensusBlit(id destination) {
 const int w=gCenCur.load();
 if(w<0)return;
 char desc[48]="?";
 if([destination isKindOfClass:[NBTexture class]]) {
  NBTexture *t=destination;
  snprintf(desc,sizeof desc,"%c%u %lux%lu f%lu",visionKindLetter(t),t.surface?(unsigned)IOSurfaceGetID(t.surface):0u,(unsigned long)t.width,(unsigned long)t.height,
           (unsigned long)t.pixelFormat);
 }
 std::lock_guard<std::mutex> g(gCenLock);
 gCenWin[w].blits++;gCenWin[w].bd[desc]++;
}
static void visionCensusEnd(id encoder) {
 NBEncoder *e=(NBEncoder *)encoder;
 VCen *c=e.cen;
 if(!c)return;
 e.cen=nil;
 const int w=c->win-1;
 if(c->win>5)return;   // kit 40: window 6 is the presented target's own
 if(c->win<=5 && (c->arr>1 || c->ampDraws>0 || c->ampSeen>0)) {   // kit 36: the layered or amplified passes (distinct by shape and setting), 10 at most
  static std::mutex lock;static std::map<std::string,int> seen;
  char key[200];
  snprintf(key,sizeof key,"%s a%d n%d/%d m%u,%u,%u,%u d%d",c->key.UTF8String?:"?",c->arr,c->ampN,c->ampNull,c->ampMap[0],c->ampMap[1],c->ampMap[2],c->ampMap[3],c->ampDraws>0?1:0);
  int k=-1;
  {std::lock_guard<std::mutex> g(lock);
   if(seen.size()<24 && seen.emplace(key,1).second)k=(int)seen.size()-1;}
  if(k>=0) {
   char b[200];
   snprintf(b,sizeof b,"%s ra%d n%d %s m%u,%u,%u,%u ad%d/%llu",c->key.UTF8String?:"?",c->arr,c->ampN,c->ampNull?"null":"maps",c->ampMap[0],c->ampMap[1],c->ampMap[2],c->ampMap[3],
            c->ampDraws,(unsigned long long)c->draws);
   visionRows("amp",k,"p",b,4);
   visionRows("amp",k,"d",c->dinfo.UTF8String?:"-",2);
   visionRows("amp",k,"s",std::string("cu")+(c->cull.UTF8String?:"-")+" ds"+(c->ds.UTF8String?:"-"),3);
   visionRows("amp",k,"f",std::string(c->cv.UTF8String?:"-")+"/"+(c->cf.UTF8String?:"-"),3);
   if(c->dtex && visionDiag()) {   // kit 37: the passes (so far) of the depth texture this one tests against
    std::string hist;
    {std::lock_guard<std::mutex> g(gLastLock);auto f=gDepthHist.find((uintptr_t)c->dtex);
     if(f!=gDepthHist.end())for(const std::string &x:f->second)hist+=x+" | ";}
    visionRows("dz",k,"h",hist.empty()?std::string("none"):hist,6);
    if([(id)c->dtex isKindOfClass:[NBTexture class]]) {
     NBTexture *dt=(NBTexture *)c->dtex;
     NBLOG(@"native-metal: dz%d m%d %lux%lu f%lu u%lx o%lx sr%@",k,((dt.descriptor.options>>4)&15)==3?1:0,(unsigned long)dt.descriptor.width,(unsigned long)dt.descriptor.height,
           (unsigned long)dt.descriptor.format,(unsigned long)dt.descriptor.usage,(unsigned long)dt.descriptor.options,c->sref?:@"-");
    }
   }
  }
 }
 if(w==4)return;
 bool readback=false,readbackD=false;int ord=0;
 {
  std::lock_guard<std::mutex> g(gCenLock);
  CenWin &W=gCenWin[w];
  const std::string k=c->key.UTF8String;
  auto it=W.map.find(k);
  if(it==W.map.end()){CenTarget t;t.desc=k;t.ord=W.next++;it=W.map.emplace(k,t).first;}
  CenTarget &t=it->second;
  t.passes++;t.draws+=c->draws;t.verts+=c->verts;t.inst+=c->inst;
  for(NSString *pair in c->names) {
   const std::string s=pair.UTF8String;
   if(t.names.size()<6 && std::find(t.names.begin(),t.names.end(),s)==t.names.end())t.names.push_back(s);
  }
  ord=t.ord;
  NBTexture *tex=c->tex;
  if(!t.rb && tex && tex.width>=256 && tex.height>=256 && (c->draws>=2 || t.passes>=5) && visionPlainColour(tex) &&
     (![tex respondsToSelector:@selector(sampleCount)] || [(id<MTLTexture>)tex sampleCount]<=1)) {t.rb=true;readback=true;}
  // kit 31: window D's small targets that were drawn into (the 224x192 two-layer CALayer target, the 384x216 f25 depth-as-colour one)
  else if(!t.rb && w==3 && tex && tex.width<256 && c->draws>=2 && tex.width>=64 && ![tex isKindOfClass:[NSNull class]] &&
     (![tex respondsToSelector:@selector(sampleCount)] || [(id<MTLTexture>)tex sampleCount]<=1) && !sharedDepthStencil((NSUInteger)tex.pixelFormat) &&
     sharedBytesPerTexel((NSUInteger)tex.pixelFormat)>0 && sharedBytesPerTexel((NSUInteger)tex.pixelFormat)<=8) {t.rb=true;readbackD=true;}
  else if(!t.rb && w==3 && tex && tex.width>=256 && tex.width<=512 && tex.height<256 && c->draws>=2 && !sharedDepthStencil((NSUInteger)tex.pixelFormat) &&
     sharedBytesPerTexel((NSUInteger)tex.pixelFormat)>0 && sharedBytesPerTexel((NSUInteger)tex.pixelFormat)<=8 &&
     (![tex respondsToSelector:@selector(sampleCount)] || [(id<MTLTexture>)tex sampleCount]<=1)) {t.rb=true;readbackD=true;}
 }
 if(readback && e.commandBuffer) {
  NBTexture *tex=c->tex;
  [e.commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> done) {(void)done;
   dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
    usleep(5000);
    char tag[16];snprintf(tag,sizeof tag,"C%c%d",'A'+w,ord);
    visionPeek((id<MTLTexture>)tex,tag);
   });
  }];
 }
 if(readbackD && e.commandBuffer) {
  NBTexture *tex=c->tex;
  objc_setAssociatedObject(encoder,"d2",@{@"t":tex,@"o":@(ord)},OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  const double v0=c->vpx,v1=c->vpy,v2=c->vpw,v3=c->vph;
  [e.commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> done) {(void)done;
   dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
    usleep(5000);
    const double vp[4]={v0,v1,v2,v3};
    visionPeekTexels((id<MTLTexture>)tex,ord,vp);
   });
  }];
 }
}
// kit 56: without the census, what visionLayerTableFix reads and nothing else: the note "tos" (a 2D texture over a surface as colour 0),
// fragment buffer 0 and the fragment textures 0..4. wakeboardd only: the composite it stands in for is wakeboardd's.
static void visionPassLight(id encoder,MTLRenderPassDescriptor *d) {
 static const bool wakeboardd=!strcmp(getprogname(),"wakeboardd");
 if(!wakeboardd || !d || visionFixOff())return;
 NBEncoder *e=(NBEncoder *)encoder;
 id texture=d.colorAttachments[0].texture;
 if(![texture isKindOfClass:[NBTexture class]] || !e.commandBuffer)return;
 NBTexture *t=(NBTexture *)texture;
 if(!t.surface || t.descriptor.type==MTLTextureType2DArray)return;
 e.rpNote=@"tos";e.rpRec=[NSMutableDictionary new];e.rpN=0;
}
static void visionPassBegin(id encoder,MTLRenderPassDescriptor *d) {
 visionCensusBegin(encoder,d);
 if(!visionCensusOn()){visionPassLight(encoder,d);return;}
 if(!visionWake() || !d)return;
 NBEncoder *e=(NBEncoder *)encoder;
 MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[0];
 id texture=c.texture;
 if(gRpbSeen.fetch_add(1)<6) {   // the first passes of the process, whatever they render into
  NBLOG(@"native-metal: rpb %s %@ %lux%lu",texture?object_getClassName(texture):"nil",texture?visionTexDesc(texture):@"-",
        (unsigned long)d.renderTargetArrayLength,(unsigned long)([texture respondsToSelector:@selector(height)]?[(id<MTLTexture>)texture height]:0));
 }
 if(!texture || ![texture isKindOfClass:[NBTexture class]] || !e.commandBuffer)return;
 NBTexture *t=(NBTexture *)texture;
 const MTLClearColor cc=c.clearColor;
 if(t.surface){const int cls=t.descriptor.type==MTLTextureType2DArray?1:0;gPassN[cls]++;gClrAlpha[cls]=cc.alpha;}
// kit 19: every process, targets of 1280x720 or more (the layer's size and the display's): the passes at the sparse numbers 1-5, 30, 300,
// 3000, 30000 are noted at their end, and the target's texels sampled once the command buffer is done.
 bool bkTag=false;
 if(t.width>=1280 && t.height>=720) {
  static std::atomic<int> seq{0};
  const int idx=++seq;
  if(idx<=5 || idx==30 || idx==300 || idx==3000 || idx==30000) {
   objc_setAssociatedObject(encoder,"bk",@{@"i":@(idx),@"t":texture},OBJC_ASSOCIATION_RETAIN_NONATOMIC);
   bkTag=true;
  }
 }
 if(gRpLines.load()>=100 && !bkTag)return;
 e.rpNote=[NSString stringWithFormat:@"%s t%lu %lux%lu f%lu s%lu",visionKind(texture),(unsigned long)t.descriptor.type,(unsigned long)t.width,(unsigned long)t.height,
           (unsigned long)t.pixelFormat,(unsigned long)c.slice];
 e.rpExtra=[NSString stringWithFormat:@"ld%lu st%lu clr(%g,%g,%g,%g)",(unsigned long)c.loadAction,(unsigned long)c.storeAction,cc.red,cc.green,cc.blue,cc.alpha];
 e.rpKey=[NSString stringWithFormat:@"%lu.%lu",(unsigned long)c.loadAction,(unsigned long)c.storeAction];
 e.rpDraws0=e.commandBuffer->encodedWork.draws;
 e.rpBound=[NSMutableDictionary new];
 e.rpTex=[NSMutableArray new];
 e.rpNotes=[NSMutableArray new];
 e.rpRec=[NSMutableDictionary new];
 e.rpVb=[NSMutableArray new];
 e.rpMat=nil;e.rpFrag=nil;e.rpN=0;
 MTLRenderPassDepthAttachmentDescriptor *dep=d.depthAttachment;
 if(dep.texture && [dep.texture isKindOfClass:[NBTexture class]]) {
  e.rpRec[@"depthTex"]=dep.texture;e.rpRec[@"depthClr"]=@(dep.clearDepth);e.rpRec[@"depthLoad"]=@(dep.loadAction);e.rpRec[@"depthStore"]=@(dep.storeAction);
 }
 e.rpRec[@"queue"]=(id)e.commandBuffer.commandQueue;
 e.rpRec[@"cinfo"]=[NSString stringWithFormat:@"c ld%lu st%lu clr%g,%g,%g,%g s%lu l%lu",(unsigned long)c.loadAction,(unsigned long)c.storeAction,
                    cc.red,cc.green,cc.blue,cc.alpha,(unsigned long)c.slice,(unsigned long)c.level];
 e.rpRec[@"rtarr"]=@(d.renderTargetArrayLength);
}
// Every way a pass reaches a resource is noted, with the state at each of its first four draws: t<stage><index> a texture (nil too), b a
// buffer (its length), y bytes (their length), s a sampler, u<kind> a resource made resident by useResource (a count). stage C compute, V vertex, F fragment.
static void visionPassRecord(id encoder,NSString *key,id value) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(!visionCensusOn() || !e.rpNote || !e.rpRec)return;
 if(value)e.rpRec[key]=value;else [e.rpRec removeObjectForKey:key];
}
static MTLCullMode visionPassCull(id encoder,MTLCullMode mode) {
 visionPassRecord(encoder,@"cull",@(mode));
 return mode;
}
static void visionPassBind(id encoder,id texture,NSUInteger index,uint32_t stage) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(!visionCensusOn()) {
  if(e.rpNote && stage==2 && index<5) {
   NSString *key=[NSString stringWithFormat:@"texF%lu",(unsigned long)index];
   if(texture)e.rpRec[key]=texture;else [e.rpRec removeObjectForKey:key];
  }
  return;
 }
 if(!e.rpNote || e.rpBound.count>=24)return;
 const char sc=stage==2?'F':stage==1?'V':'C';
 e.rpBound[[NSString stringWithFormat:@"t%c%lu",sc,(unsigned long)index]]=visionTexDesc(texture);
 visionPassRecord(encoder,[NSString stringWithFormat:@"tex%c%lu",sc,(unsigned long)index],texture);
 if(texture && e.rpTex.count<8)[e.rpTex addObject:texture];
}
static void visionPassBuffer(id encoder,id buffer,NSUInteger offset,NSUInteger index,uint32_t stage) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(!visionCensusOn()) {
  if(e.rpNote && stage==2 && index==0) {
   if(buffer)e.rpRec[@"bufF0"]=@[buffer,@(offset)];else [e.rpRec removeObjectForKey:@"bufF0"];
  }
  return;
 }
 if(!e.rpNote || e.rpBound.count>=24)return;
 const char sc=stage==2?'F':stage==1?'V':'C';
 e.rpBound[[NSString stringWithFormat:@"b%c%lu",sc,(unsigned long)index]]=buffer?[NSString stringWithFormat:@"%lu",(unsigned long)[(id<MTLBuffer>)buffer length]]:@"nil";
 visionPassRecord(encoder,[NSString stringWithFormat:@"buf%c%lu",sc,(unsigned long)index],buffer?@[buffer,@(offset)]:nil);
}
static void visionPassSampler(id encoder,id sampler,NSUInteger index,uint32_t stage) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(!visionCensusOn() || !e.rpNote || e.rpBound.count>=24)return;
 const char sc=stage==2?'F':stage==1?'V':'C';
 e.rpBound[[NSString stringWithFormat:@"s%c%lu",sc,(unsigned long)index]]=sampler?@"1":@"nil";
 visionPassRecord(encoder,[NSString stringWithFormat:@"smp%c%lu",sc,(unsigned long)index],sampler);
}
static void visionPassBytes(id encoder,const void *bytes,NSUInteger length,NSUInteger index,uint32_t stage) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(!visionCensusOn() || !e.rpNote || e.rpBound.count>=24)return;
 e.rpBound[[NSString stringWithFormat:@"y%c%lu",stage==2?'F':stage==1?'V':'C',(unsigned long)index]]=[NSString stringWithFormat:@"%lu",(unsigned long)length];
 if(!bytes)return;
 const float *f=(const float *)bytes;
 if(stage==2 && length>=16 && !e.rpFrag)e.rpFrag=[NSString stringWithFormat:@"%.3g %.3g %.3g %.3g",f[0],f[1],f[2],f[3]];   // the first fragment bytes
 if(stage==1 && index==1 && length>=64)   // the per-view matrix (column-major): diagonal, translation column and its w
  e.rpMat=[NSString stringWithFormat:@"%.2g %.2g %.2g %.2g|%.2g %.2g %.2g %.2g",f[0],f[5],f[10],f[15],f[12],f[13],f[14],f[11]];
}
static void visionPassUse(id encoder,id resource) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(!visionCensusOn() || !e.rpNote || !resource)return;
 const char letter=[resource isKindOfClass:[NBTexture class]]?visionKindLetter(resource):'B';
 NSString *key=[NSString stringWithFormat:@"u%c",letter];
 e.rpBound[key]=[NSString stringWithFormat:@"%d",[e.rpBound[key] intValue]+1];
 if(letter!='B' && e.rpTex.count<8)[e.rpTex addObject:resource];
}
// A buffer's first 16 floats as four rows of four (its host memory, as the draw reads it).
static NSArray *visionFloatRows(id<MTLBuffer> buffer,NSUInteger offset) {
 NSMutableArray *rows=[NSMutableArray array];
 if(!buffer || ![buffer respondsToSelector:@selector(contents)])return rows;
 const uint8_t *base=(const uint8_t *)[buffer contents];
 if(!base || offset+16>buffer.length)return rows;
 const size_t floats=std::min<size_t>(16,(buffer.length-offset)/4);
 const float *f=(const float *)(base+offset);
 for(size_t r=0;r*4<floats;r++) {
  [rows addObject:[NSString stringWithFormat:@"%.3g %.3g %.3g %.3g",f[r*4],r*4+1<floats?f[r*4+1]:0.f,r*4+2<floats?f[r*4+2]:0.f,r*4+3<floats?f[r*4+3]:0.f]];
 }
 return rows;
}
static void visionPassDraw(id encoder,uint64_t type,uint64_t start,uint64_t count,uint64_t instances,uint64_t base) {
 NBEncoder *e=(NBEncoder *)encoder;
 if(!visionCensusOn() || !e.rpNote)return;
 e.rpRec[@"draw"]=@[@(type),@(start),@(count),@(instances),@(base)];
 if(e.rpN<2) {   // vertex buffer 0 as this draw reads it
  NSArray *vb=e.rpRec[@"bufV0"];
  if(vb)[e.rpVb addObject:visionFloatRows(vb[0],[vb[1] unsignedIntegerValue])];
  else [e.rpVb addObject:@[]];
 }
}
// ---- kit 16: the layer table of rt_monocular_composite_encode_and_commit (the 64-byte fragment buffer 0 of the display composite).
// Read from composite_<N>_layers_frag_func of wakeboardd's default.metallib: N layers use slots 0..N-1, slot i = {float weight at
// 16+8i, u8 flip-Y flag at 20+8i} with the layer's texture at fragment texture index i; the output is w*tex + (1-(w*tex).a)*base
// (base = the vec4 at 0). wakeboardd packs the textures from index 0 but writes the intermission layer's weight into slot
// table[{0:4,1:1}] (0x1000d6360), so with the intermission alone (N=1) the weight lands in slot 4 and the shader reads slot 0 = 0.
// When the slots 0..N-1 carry no weight and the slots above them do, the active slots are moved down, in order, into 0..N-1 (a copy
// bound in place of the buffer; wakeboardd's own memory is not touched).
static bool visionLayerTableCompact(uint8_t *b,int n,char before[6],char after[6]) {
 int active[5],na=0;
 for(int i=0;i<5;i++) {
  float w;memcpy(&w,b+16+8*i,4);
  before[i]=w!=0.f?'1':'0';
  if(w!=0.f)active[na++]=i;
 }
 before[5]=0;memcpy(after,before,6);
 if(n<1 || n>5 || na==0)return false;
 for(int i=0;i<n;i++)if(before[i]=='1')return false;   // the slots of the layers carry a weight: nothing to move
 if(na>n)na=n;
 uint8_t moved[5][8];
 for(int k=0;k<na;k++)memcpy(moved[k],b+16+8*active[k],8);
 memset(b+16,0,40);
 for(int k=0;k<na;k++)memcpy(b+16+8*k,moved[k],8);
 for(int i=0;i<5;i++)after[i]=i<na?'1':'0';
 return true;
}
// kit 18: N>=2 experiment condition: the last layer's slot is empty and the stale slot 4 is not.
static bool w4empty(const uint8_t *t,int n) {
 float a,b;memcpy(&a,t+16+8*(n-1),4);memcpy(&b,t+16+8*4,4);
 return n<5 && a==0.f && b!=0.f;
}
static void visionLayerTableFix(NBEncoder *e) {
 if(visionFixOff() || ![e.rpNote hasPrefix:@"tos"])return;
 NSArray *fb=e.rpRec[@"bufF0"];
 if(!fb)return;
 id<MTLBuffer> original=fb[0];
 const NSUInteger offset=[fb[1] unsignedIntegerValue];
 if(!original || original.length<offset+64 || ![original contents])return;
 int n=0;
 while(n<5 && e.rpRec[[NSString stringWithFormat:@"texF%d",n]])n++;
 uint8_t table[64];memcpy(table,(const uint8_t *)[original contents]+offset,64);
 if(n>=2) {   // kit 18: N>=2 is read, not changed (wakeboardd's own table is right when its layer 0x84 is present: see visionLayerTableN)
  static std::atomic<int> told2{0};
  const int seq2=told2.fetch_add(1);
  if(visionCensusOn() && (seq2<3 || seq2%6000==0)) {
   float w[5];uint8_t fl[5];
   for(int i=0;i<5;i++){memcpy(&w[i],table+16+8*i,4);fl[i]=table[20+8*i];}
   float base[4];memcpy(base,table,16);
   NBLOG(@"native-metal: lw#%d n%d b %.3g %.3g %.3g %.3g",seq2,n,base[0],base[1],base[2],base[3]);
   NBLOG(@"native-metal: lw#%d 0:%.4g/%u 1:%.4g/%u",seq2,w[0],fl[0],w[1],fl[1]);
   NBLOG(@"native-metal: lw#%d 2:%.4g/%u 3:%.4g/%u 4:%.4g/%u",seq2,w[2],fl[2],w[3],fl[3],w[4],fl[4]);
   e.rpRec[@"probe"]=@(seq2);
  }
  // opt-in experiment: the file vision-fix-n2 moves the stale slot-4 weight into the last layer's slot when that slot is empty
  static const bool n2on=access("/private/var/ngpu/debug/vision-fix-n2",F_OK)==0;
  if(n2on && !visionFixOff() && w4empty(table,n)) {
   uint8_t moved8[8];memcpy(moved8,table+16+8*4,8);memcpy(table+16+8*(n-1),moved8,8);
   id<MTLBuffer> fixed2=[gDeviceObject newBufferWithBytes:table length:64 options:MTLResourceStorageModeShared];
   if(fixed2)[e buffer:fixed2 offset:0 index:0 stage:2];
  }
  return;
 }
 if(n!=1)return;   // kit 17: only the one-layer composite (the Apple logo) is moved
 char before[6],after[6];
 const bool moved=visionLayerTableCompact(table,n,before,after);
 static std::atomic<int> told{0};
 const int seq=told.fetch_add(1);
 static std::atomic<int> movedN{0};
 if(moved)movedN++;
 if(visionCensusOn() && (seq<3 || seq%6000==0))NBLOG(@"native-metal: lt #%d mv%d n%d %s>%s",seq,movedN.load(),n,before,after);
 if(!moved)return;
 id<MTLDevice> dev=gDeviceObject;
 id<MTLBuffer> fixed=[dev newBufferWithBytes:table length:64 options:MTLResourceStorageModeShared];
 if(fixed)[e buffer:fixed offset:0 index:0 stage:2];
}
static void visionPassFirstDraw(id encoder) {   // called by every draw
 NBEncoder *e=(NBEncoder *)encoder;
 visionLayerTableFix(e);
 if(!visionCensusOn() || e.rpN++>=4)return;
 NSMutableString *line=[NSMutableString string];
 for(NSString *key in [[e.rpBound allKeys] sortedArrayUsingSelector:@selector(compare:)])[line appendFormat:@"%@=%@ ",key,e.rpBound[key]];
 [e.rpNotes addObject:line.length?line:@"-"];
}
static void visionLines(int n,NSString *tag,NSString *text) {   // one note per 30 characters
 NSArray *words=[text componentsSeparatedByString:@" "];
 NSMutableString *line=[NSMutableString string];
 for(NSString *w in words) {
  if(!w.length)continue;
  if(line.length+w.length>30){gRpLines++;NBLOG(@"native-metal: rp%d %@ %@",n,tag,line);[line setString:@""];}
  if(line.length)[line appendString:@" "];
  [line appendString:w];
 }
 if(line.length){gRpLines++;NBLOG(@"native-metal: rp%d %@ %@",n,tag,line);}
}
// ---- kit 14: the composite of the tos pass, run again by the plug-in itself (on its own command buffers, once, about 4 s after the first
// such pass) with wakeboardd's own pipeline, buffer, sampler and draw, but on sources and targets it makes: st <tag> nz a c lines.
//   A  real stx layer -> plain 2D target       V  real stx layer as a 2D view -> plain 2D target
//   S1/S2 the known source (0.25,0.5,0.75,1): an stx-like shared 2D array over a surface / a plain 2D array
//   B1/B2 S1/S2 -> plain 2D target             D1/D2 S1/S2 -> a tos-like 2D texture over a surface        D0 real stx layer -> tos-like
static int visionPeek(id<MTLTexture> t,const char *tag) {
 if(gStLines.load()>=700)return 0;
 const size_t w=t.width,h=t.height;
 if(w<5 || h<5){NBLOG(@"native-metal: st %s small",tag);return 0;}
 static const double at[5]={0.1,0.3,0.5,0.7,0.9};
 std::vector<uint8_t> grid(100),line(w*4);
 for(int j=0;j<5;j++) {
  const size_t y=(size_t)(at[j]*h);
  [t getBytes:line.data() bytesPerRow:w*4 bytesPerImage:w*4 fromRegion:MTLRegionMake3D(0,y,0,w,1,1) mipmapLevel:0 slice:0];
  for(int i=0;i<5;i++)memcpy(&grid[(j*5+i)*4],&line[(size_t)(at[i]*w)*4],4);
 }
 int nonzero=0,alpha=0;
 for(int i=0;i<25;i++){const uint8_t *p=&grid[i*4];if(p[0]|p[1]|p[2])nonzero++;if(p[3])alpha++;}
 char centre[9];visionHex(&grid[12*4],t.pixelFormat,centre);
 gStLines++;
 NBLOG(@"native-metal: st %s nz=%d/25 a=%d/25 c=%s",tag,nonzero,alpha,centre);
 return nonzero+alpha;
}
// kit 31: any 1..8-byte colour format, every layer up to two: 25 sampled texels a layer, how many have a non-zero byte, the centre texel in hex.
static void visionPeekTexels(id<MTLTexture> t,int ord,const double *vp) {
 if(gStLines.load()>=700)return;
 const size_t w=t.width,h=t.height;
 const size_t bpt=sharedBytesPerTexel((NSUInteger)t.pixelFormat);
 if(w<5 || h<5 || !bpt || bpt>8)return;
 // the last draw's viewport (the pixels the pass drew into), clipped to the texture; the whole texture where none was set
 double vx=vp?vp[0]:0,vy=vp?vp[1]:0,vw=vp?vp[2]:0,vh=vp?vp[3]:0;
 if(vw<2 || vh<2){vx=0;vy=0;vw=(double)w;vh=(double)h;}
 vx=std::max(0.0,std::min(vx,(double)w-1));vy=std::max(0.0,std::min(vy,(double)h-1));
 vw=std::min(vw,(double)w-vx);vh=std::min(vh,(double)h-vy);
 const NSUInteger layers=t.textureType==MTLTextureType2DArray?std::min<NSUInteger>(t.arrayLength,2):1;
 static const double at[5]={0.1,0.3,0.5,0.7,0.9};
 std::vector<uint8_t> line(w*bpt);
 for(NSUInteger layer=0;layer<layers;layer++) {
  int nonzero=0,inView=0;char centre[20]={0};
  for(int j=0;j<5;j++) {
   const size_t y=(size_t)(at[j]*h),vy2=(size_t)(vy+at[j]*vh);
   for(int pass=0;pass<2;pass++) {
    const size_t row=pass?vy2:y;
    [t getBytes:line.data() bytesPerRow:w*bpt bytesPerImage:w*bpt fromRegion:MTLRegionMake3D(0,row,0,w,1,1) mipmapLevel:0 slice:layer];
    for(int i=0;i<5;i++) {
     const size_t x=pass?(size_t)(vx+at[i]*vw):(size_t)(at[i]*w);
     const uint8_t *p=&line[x*bpt];
     bool any=false;for(size_t b=0;b<bpt;b++)if(p[b])any=true;
     if(any){if(pass)inView++;else nonzero++;}
     if(pass && i==2 && j==2)for(size_t b=0;b<bpt;b++)snprintf(centre+b*2,3,"%02x",p[b]);
    }
   }
  }
  gStLines++;
  NBLOG(@"native-metal: st D%d %lux%lu L%lu nz=%d/25 vp=%d/25 f%lu",ord,(unsigned long)w,(unsigned long)h,(unsigned long)layer,nonzero,inView,(unsigned long)t.pixelFormat);
  NBLOG(@"native-metal: st D%dL%luc %lg,%lg %lgx%lg %s",ord,(unsigned long)layer,vx,vy,vw,vh,centre);
 }
}
static id<MTLTexture> visionTestTexture(id<MTLDevice> device,NSUInteger w,NSUInteger h,MTLPixelFormat format,bool array,bool surfaceBacked) {
 MTLTextureDescriptor *d=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
 d.usage=MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget;
 if(array){d.textureType=MTLTextureType2DArray;d.arrayLength=1;}
 if(!surfaceBacked)return [device newTextureWithDescriptor:d];
 NSDictionary *props=@{(id)kIOSurfaceWidth:@(w),(id)kIOSurfaceHeight:@(h),(id)kIOSurfaceBytesPerElement:@4,(id)kIOSurfacePixelFormat:@(0x42475241u)};
 IOSurfaceRef surface=IOSurfaceCreate((__bridge CFDictionaryRef)props);
 if(!surface)return nil;
 d.storageMode=MTLStorageModePrivate;
 id<MTLTexture> t=sharedTextureOn(device,d,surface,true);
 CFRelease(surface);
 return t;
}
static void visionClear(id<MTLCommandQueue> queue,id<MTLTexture> t,MTLClearColor c) {
 MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
 pass.colorAttachments[0].texture=t;pass.colorAttachments[0].loadAction=MTLLoadActionClear;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
 pass.colorAttachments[0].clearColor=c;
 id<MTLCommandBuffer> cb=[queue commandBuffer];
 [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
 [cb commit];[cb waitUntilCompleted];
}
static int visionComposite(id<MTLCommandQueue> queue,NSDictionary *rec,id<MTLTexture> src,id<MTLTexture> dst,const char *tag) {
 if(!src || !dst){gStLines++;NBLOG(@"native-metal: st %s no texture",tag);return 0;}
 MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
 pass.colorAttachments[0].texture=dst;pass.colorAttachments[0].loadAction=MTLLoadActionClear;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
 pass.colorAttachments[0].clearColor=MTLClearColorMake(0,0,0,0);
 id depth=rec[@"depthTex"];
 if(depth) {
  pass.depthAttachment.texture=depth;pass.depthAttachment.loadAction=(MTLLoadAction)[rec[@"depthLoad"] unsignedIntegerValue];
  pass.depthAttachment.storeAction=(MTLStoreAction)[rec[@"depthStore"] unsignedIntegerValue];pass.depthAttachment.clearDepth=[rec[@"depthClr"] doubleValue];
 }
 id<MTLCommandBuffer> cb=[queue commandBuffer];
 id<MTLRenderCommandEncoder> enc=[cb renderCommandEncoderWithDescriptor:pass];
 [enc setRenderPipelineState:rec[@"p"]];
 if(rec[@"ds"])[enc setDepthStencilState:rec[@"ds"]];
 NSArray *vp=rec[@"vp"];
 if(vp)[enc setViewport:(MTLViewport){[vp[0] doubleValue],[vp[1] doubleValue],[vp[2] doubleValue],[vp[3] doubleValue],[vp[4] doubleValue],[vp[5] doubleValue]}];
 NSArray *sc=rec[@"sc"];
 if(sc)[enc setScissorRect:(MTLScissorRect){[sc[0] unsignedIntegerValue],[sc[1] unsignedIntegerValue],[sc[2] unsignedIntegerValue],[sc[3] unsignedIntegerValue]}];
 if(rec[@"cull"])[enc setCullMode:(MTLCullMode)[rec[@"cull"] unsignedIntegerValue]];
 if(rec[@"wind"])[enc setFrontFacingWinding:(MTLWinding)[rec[@"wind"] unsignedIntegerValue]];
 for(NSString *key in rec.allKeys) {
  if([key hasPrefix:@"bufF"]){NSArray *b=rec[key];[enc setFragmentBuffer:b[0] offset:[b[1] unsignedIntegerValue] atIndex:(NSUInteger)[[key substringFromIndex:4] integerValue]];}
  if([key hasPrefix:@"bufV"]){NSArray *b=rec[key];[enc setVertexBuffer:b[0] offset:[b[1] unsignedIntegerValue] atIndex:(NSUInteger)[[key substringFromIndex:4] integerValue]];}
  if([key hasPrefix:@"smpF"])[enc setFragmentSamplerState:rec[key] atIndex:(NSUInteger)[[key substringFromIndex:4] integerValue]];
  if([key hasPrefix:@"texF"] && ![key isEqualToString:@"texF0"])[enc setFragmentTexture:rec[key] atIndex:(NSUInteger)[[key substringFromIndex:4] integerValue]];
  if([key hasPrefix:@"texV"])[enc setVertexTexture:rec[key] atIndex:(NSUInteger)[[key substringFromIndex:4] integerValue]];
 }
 [enc setFragmentTexture:src atIndex:0];
 NSArray *draw=rec[@"draw"];
 [enc drawPrimitives:(MTLPrimitiveType)[draw[0] unsignedIntegerValue] vertexStart:[draw[1] unsignedIntegerValue] vertexCount:[draw[2] unsignedIntegerValue]
       instanceCount:[draw[3] unsignedIntegerValue]];
 [enc endEncoding];
 [cb commit];[cb waitUntilCompleted];
 return visionPeek(dst,tag);
}
__attribute__((unused)) static void visionReplay(NSDictionary *rec) {
 id<MTLCommandQueue> queue=(id<MTLCommandQueue>)rec[@"queue"];
 id<MTLTexture> real=rec[@"texF0"];
 NSArray *fbuf=rec[@"bufF0"];
 if(!queue || !real || !rec[@"p"] || !rec[@"draw"] || !fbuf){gStLines++;NBLOG(@"native-metal: st skip q%d t%d p%d d%d",queue?1:0,real?1:0,rec[@"p"]?1:0,rec[@"draw"]?1:0);return;}
 id<MTLDevice> device=gDeviceObject;
 const NSUInteger w=((NBTexture *)real).width,h=((NBTexture *)real).height;
 const MTLPixelFormat format=(MTLPixelFormat)[(NBTexture *)real pixelFormat];
 id<MTLTexture> plain=visionTestTexture(device,w,h,format,false,false);
 id<MTLTexture> plainArray=visionTestTexture(device,w,h,format,true,false);
 if(!plain || !plainArray){gStLines++;NBLOG(@"native-metal: st no test textures");return;}
 visionClear(queue,plainArray,MTLClearColorMake(0.25,0.5,0.75,1));
 visionPeek(plainArray,"S2");
 // B2: wakeboardd's own pipeline, state and layer table (with the fix, unless it is off) on the known source -> a plain 2D target
 NSMutableDictionary *r=[rec mutableCopy];
 id<MTLBuffer> original=fbuf[0];
 const NSUInteger offset=[fbuf[1] unsignedIntegerValue];
 if(!visionFixOff() && original.length>=offset+64 && [original contents]) {
  uint8_t table[64];memcpy(table,(const uint8_t *)[original contents]+offset,64);
  int n=0;
  while(n<5 && rec[[NSString stringWithFormat:@"texF%d",n]])n++;
  char before[6],after[6];
  if(visionLayerTableCompact(table,n,before,after)) {
   id<MTLBuffer> fixed=[device newBufferWithBytes:table length:64 options:MTLResourceStorageModeShared];
   if(fixed)r[@"bufF0"]=@[fixed,@0];
  }
 }
 visionComposite(queue,r,plainArray,plain,"B2");
 // D2: the same into a tos-like 2D texture over an IOSurface (decisive for "writes into a surface-backed target vanish")
 id<MTLTexture> over=visionTestTexture(device,w,h,format,false,true);
 if(over)visionComposite(queue,r,plainArray,over,"D2");
 else NBLOG(@"native-metal: st D2 no surface texture");
 gStLines++;
}
static void visionProbe(NBTexture *t,int kind);
// ---- kit 20: what backboardd (any process) draws into a large target, row by row (every row at most 46 characters after "bk#<n> ").
static NSString *visionClip(NSString *text,NSUInteger room) {   // keeps the start and the end of a long name
 if(!text)return @"-";
 if(text.length<=room)return text;
 const NSUInteger head=room/2-1,tail=room-head-1;
 return [NSString stringWithFormat:@"%@~%@",[text substringToIndex:head],[text substringFromIndex:text.length-tail]];
}
static void visionBufferRows(int idx,const char *name,NSArray *rec) {   // the first 64 bytes of a bound buffer, 4 words a row
 id<MTLBuffer> b=rec?rec[0]:nil;
 const NSUInteger offset=rec?[rec[1] unsignedIntegerValue]:0;
 if(!b){NBLOG(@"native-metal: bk#%d %s unbound",idx,name);return;}
 if(![b respondsToSelector:@selector(contents)] || ![b contents] || b.length<offset+4){NBLOG(@"native-metal: bk#%d %s len%lu private",idx,name,(unsigned long)b.length);return;}
 uint32_t w[16]={};
 memcpy(w,(const uint8_t *)[b contents]+offset,std::min<size_t>(64,b.length-offset));
 NBLOG(@"native-metal: bk#%d %s len%lu off%lu",idx,name,(unsigned long)b.length,(unsigned long)offset);
 for(int r=0;r<4;r++)NBLOG(@"native-metal: bk#%d %s.%d %x %x %x %x",idx,name,r,w[r*4],w[r*4+1],w[r*4+2],w[r*4+3]);
}
static bool visionPlainColour(id texture) {   // a 2D / 2D-array colour texture of 4-byte texels, which getBytes below may read into a w*4 row
 if(![texture isKindOfClass:[NBTexture class]])return false;
 NBTexture *t=(NBTexture *)texture;
 const NSUInteger type=[(id<MTLTexture>)t textureType];
 return (type==MTLTextureType2D || type==MTLTextureType2DArray) && sharedBytesPerTexel((NSUInteger)t.pixelFormat)==4 && !sharedDepthStencil((NSUInteger)t.pixelFormat);
}
static void visionBkDetail(int idx,NSDictionary *rec,NSMutableArray *sampled) {
 NBLOG(@"native-metal: bk#%d %@ ra%@",idx,rec[@"cinfo"]?:@"c ?",rec[@"rtarr"]?:@0);
 id depth=rec[@"depthTex"];
 if(depth) {
  NBTexture *z=depth;
  NBLOG(@"native-metal: bk#%d z sid=%u f%lu ld%@ st%@ c%g",idx,[z isKindOfClass:[NBTexture class]]&&z.surface?(unsigned)IOSurfaceGetID(z.surface):0u,
        (unsigned long)[(id<MTLTexture>)z pixelFormat],rec[@"depthLoad"],rec[@"depthStore"],[rec[@"depthClr"] doubleValue]);
 } else NBLOG(@"native-metal: bk#%d z none",idx);
 id ds=rec[@"ds"];
 NSString *dn=ds?objc_getAssociatedObject(ds,"vdn"):nil;
 NBLOG(@"native-metal: bk#%d ds %@",idx,ds?(dn?:@"no note"):@"unset");
 NSArray *vp=rec[@"vp"],*sc=rec[@"sc"],*dw=rec[@"draw"];
 if(vp)NBLOG(@"native-metal: bk#%d vp %g %g %gx%g z%g-%g",idx,[vp[0] doubleValue],[vp[1] doubleValue],[vp[2] doubleValue],[vp[3] doubleValue],[vp[4] doubleValue],[vp[5] doubleValue]);
 else NBLOG(@"native-metal: bk#%d vp unset",idx);
 if(sc)NBLOG(@"native-metal: bk#%d sc %@ %@ %@x%@",idx,sc[0],sc[1],sc[2],sc[3]);else NBLOG(@"native-metal: bk#%d sc unset",idx);
 NBLOG(@"native-metal: bk#%d cull %@ wind %@",idx,rec[@"cull"]?:@"-",rec[@"wind"]?:@"-");
 if(dw)NBLOG(@"native-metal: bk#%d draw ty%@ s%@ n%@ i%@ b%@",idx,dw[0],dw[1],dw[2],dw[3],dw[4]);else NBLOG(@"native-metal: bk#%d draw none",idx);
 id p=rec[@"p"];
 NSArray *pn=p?objc_getAssociatedObject(p,"vpn"):nil;
 if(pn.count>=4) {
  NBLOG(@"native-metal: bk#%d pl %@",idx,visionClip(pn[0],40));
  NBLOG(@"native-metal: bk#%d vf %@",idx,visionClip(pn[1],40));
  NBLOG(@"native-metal: bk#%d ff %@",idx,visionClip(pn[2],40));
  NBLOG(@"native-metal: bk#%d %@",idx,pn[3]);
 } else NBLOG(@"native-metal: bk#%d pl %@",idx,p?@"no note":@"unset");
 for(int i=0;i<5;i++) {
  id t=rec[[NSString stringWithFormat:@"texF%d",i]];
  if(!t)continue;
  if(![t isKindOfClass:[NBTexture class]]){NBLOG(@"native-metal: bk#%d t%d other",idx,i);continue;}
  NBTexture *tt=t;
  NBLOG(@"native-metal: bk#%d t%d %s sid=%u %lux%lu f%lu",idx,i,visionKind(tt),tt.surface?(unsigned)IOSurfaceGetID(tt.surface):0u,(unsigned long)tt.width,
        (unsigned long)tt.height,(unsigned long)tt.pixelFormat);
  if(visionPlainColour(tt))[sampled addObject:@[@(i),tt]];
 }
 visionBufferRows(idx,"f0",rec[@"bufF0"]);
 visionBufferRows(idx,"v0",rec[@"bufV0"]);
}
static void visionPassEnd(id encoder) {
 NBEncoder *e=(NBEncoder *)encoder;
 visionCensusEnd(encoder);
 if(NSDictionary *bk=visionCensusOn()?objc_getAssociatedObject(encoder,"bk"):nil) {
  objc_setAssociatedObject(encoder,"bk",nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  const int idx=[bk[@"i"] intValue];
  NBTexture *target=bk[@"t"];
  NBCommandBuffer *buffer=e.commandBuffer;
  if(buffer && [target isKindOfClass:[NBTexture class]]) {
   const uint64_t draws=buffer->encodedWork.draws-e.rpDraws0;
   NBLOG(@"native-metal: bk#%d %s sid=%u %lux%lu f%lu t%lu d%llu",idx,visionKind(target),target.surface?(unsigned)IOSurfaceGetID(target.surface):0u,
         (unsigned long)target.width,(unsigned long)target.height,(unsigned long)target.pixelFormat,(unsigned long)[(id<MTLTexture>)target textureType],
         (unsigned long long)draws);
   NSMutableArray *sampled=[NSMutableArray array];
   if(idx<=3 || idx==30 || idx==300 || idx==3000)visionBkDetail(idx,e.rpRec,sampled);
   // The readback is taken from the command buffer's completed handler, 5 ms after it (the runtime's own getBytes: the GPU's image of the
   // target; for a surface-backed target also the surface's memory, with and without a cache flush: px rows kind bk). waitUntilCompleted
   // answers at once on a command buffer that is not committed yet, which is where this pass ends, so it is not used.
   [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
    const long status=(long)[done status];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
     usleep(5000);
     NBLOG(@"native-metal: bk#%d rb done st%ld +5ms gpu",idx,status);
     char name[16];snprintf(name,sizeof name,"B%d",idx);
     if(target.surface && gPxLines.load()<200){visionProbe(target,4);}
     else visionPeek((id<MTLTexture>)target,name);
     if(target.surface)visionPeek((id<MTLTexture>)target,name);
     for(NSArray *entry in sampled) {
      char tag[16];snprintf(tag,sizeof tag,"B%dt%d",idx,[entry[0] intValue]);
      visionPeek((id<MTLTexture>)entry[1],tag);
     }
    });
   }];
  }
  if(!strcmp(getprogname(),"backboardd"))e.rpNote=nil;   // the generic rows of the pass are not wanted for it: its rp rows were small targets
 }
 if(!e.rpNote)return;
 NSString *note=e.rpNote;e.rpNote=nil;
 if(!visionCensusOn())return;
 const uint64_t draws=e.commandBuffer->encodedWork.draws-e.rpDraws0;
 if([note hasPrefix:@"tos"]) {
  {std::lock_guard<std::mutex> guard(gBoundLock);gBoundTos=[e.rpTex copy];}
  if(e.rpRec[@"probe"]) {   // kit 18: what the N>=2 composite samples, read back once its command buffer is done
   NSMutableArray *layers=[NSMutableArray array];
   for(int i=0;i<5;i++){id t=e.rpRec[[NSString stringWithFormat:@"texF%d",i]];if(!t)break;[layers addObject:t];}
   const int tag=[e.rpRec[@"probe"] intValue];
   NBCommandBuffer *buffer=e.commandBuffer;
   [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {(void)done;
   dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
    usleep(5000);
    for(NSUInteger i=0;i<layers.count;i++) {
     NBTexture *t=layers[i];
     if(![t isKindOfClass:[NBTexture class]]){NBLOG(@"native-metal: lp#%d i%lu other",tag,(unsigned long)i);continue;}
     NBLOG(@"native-metal: lp#%d i%lu %s sid=%u %lux%lu f%lu",tag,(unsigned long)i,visionKind(t),t.surface?(unsigned)IOSurfaceGetID(t.surface):0u,
           (unsigned long)t.width,(unsigned long)t.height,(unsigned long)t.pixelFormat);
     NBLOG(@"native-metal: lp#%d i%lu t%lu L%lu a%lu m%lu",tag,(unsigned long)i,(unsigned long)[(id<MTLTexture>)t textureType],(unsigned long)[(id<MTLTexture>)t arrayLength],
           (unsigned long)[(id<MTLTexture>)t usage],(unsigned long)[(id<MTLTexture>)t mipmapLevelCount]);
     char name[12];snprintf(name,sizeof name,"L%lu#%d",(unsigned long)i,tag);
     visionPeek((id<MTLTexture>)t,name);
    }
   });
   }];
  }
  // kit 17: the st replay is gone (the fix is proven on the phone)
 }
 static std::mutex lock;static std::vector<uint64_t> seen;
 NSString *all=[NSString stringWithFormat:@"%@|%@|%llu|%@",note,e.rpKey,(unsigned long long)draws,[e.rpNotes componentsJoinedByString:@"/"]];
 uint64_t key=1469598103934665603ull;
 for(const char *c=all.UTF8String;*c;c++)key=(key^(uint8_t)*c)*1099511628211ull;
 {
  std::lock_guard<std::mutex> guard(lock);
  if(seen.size()>=24 || std::find(seen.begin(),seen.end(),key)!=seen.end())return;
  seen.push_back(key);
 }
 const int n=++gRpSeq;
 gRpLines+=2;
 NBLOG(@"native-metal: rp%d %@",n,note);
 NBLOG(@"native-metal: rp%d %@ d=%llu",n,e.rpExtra,(unsigned long long)draws);
 int i=0;
 for(NSString *line in e.rpNotes)visionLines(n,[NSString stringWithFormat:@"d%d",++i],line);
 if(e.rpFrag){gRpLines++;NBLOG(@"native-metal: rp%d fb %@",n,e.rpFrag);}
 if(e.rpMat){gRpLines++;NBLOG(@"native-metal: rp%d m %@",n,e.rpMat);}
 // kit 14: the state the draws ran with
 NSDictionary *rec=e.rpRec;
 NSArray *vp=rec[@"vp"],*sc=rec[@"sc"],*draw=rec[@"draw"];
 gRpLines+=3;
 if(vp)NBLOG(@"native-metal: rp%d vp %g %g %gx%g z%g-%g",n,[vp[0] doubleValue],[vp[1] doubleValue],[vp[2] doubleValue],[vp[3] doubleValue],[vp[4] doubleValue],[vp[5] doubleValue]);
 else NBLOG(@"native-metal: rp%d vp unset",n);
 if(sc)NBLOG(@"native-metal: rp%d sc %lu %lu %lux%lu",n,(unsigned long)[sc[0] unsignedIntegerValue],(unsigned long)[sc[1] unsignedIntegerValue],(unsigned long)[sc[2] unsignedIntegerValue],(unsigned long)[sc[3] unsignedIntegerValue]);
 else NBLOG(@"native-metal: rp%d sc unset",n);
 NBLOG(@"native-metal: rp%d cull %@ wind %@ draw %@",n,rec[@"cull"]?:@"-",rec[@"wind"]?:@"-",draw?[NSString stringWithFormat:@"%@/%@/%@/%@",draw[0],draw[1],draw[2],draw[3]]:@"-");
 id depth=rec[@"depthTex"];
 gRpLines++;
 if(depth)NBLOG(@"native-metal: rp%d dep %@ f%lu ld%@ clr%@",n,visionTexDesc(depth),(unsigned long)[(id<MTLTexture>)depth pixelFormat],rec[@"depthLoad"],rec[@"depthClr"]);
 else NBLOG(@"native-metal: rp%d dep none",n);
 NSArray *fbuf=rec[@"bufF0"];
 if(fbuf) {
  int r=0;
  for(NSString *row in visionFloatRows(fbuf[0],[fbuf[1] unsignedIntegerValue])){gRpLines++;NBLOG(@"native-metal: rp%d fbuf%d %@",n,r++,row);}
 }
 int di=0;
 for(NSArray *rows in e.rpVb) {
  di++;
  int r=0;
  for(NSString *row in rows){gRpLines++;NBLOG(@"native-metal: rp%d vb%d.%d %@",n,di,r++,row);}
 }
}
// Views of a texture over a surface, and textures put into argument buffers: said (a few times) with their results.
static void visionViewNote(id source,id view) {
 if(!visionCensusOn() || !visionWake() || gMiscLines.load()>=8)return;
 gMiscLines++;
 if(!view)NBLOG(@"native-metal: tv %c nil",visionKindLetter(source));
 else NBLOG(@"native-metal: tv %c->%c t%lu f%lu",visionKindLetter(source),visionKindLetter(view),(unsigned long)[(id<MTLTexture>)view textureType],(unsigned long)[(id<MTLTexture>)view pixelFormat]);
}
static void visionArgTexture(id texture,NSUInteger index) {
 if(!visionCensusOn() || !visionWake() || gMiscLines.load()>=8)return;
 gMiscLines++;
 NBLOG(@"native-metal: arg i%lu %@ f%lu",(unsigned long)index,visionTexDesc(texture),(unsigned long)(texture?[(id<MTLTexture>)texture pixelFormat]:0));
}
// The logo sheet's levels, about 10 s after its upload (its mips are made by then): of each of eight levels, how many of an 8x8 grid of
// texels have a non-zero alpha. A level of 0 where the level below it has some is a mip chain that was never filled.
static void visionLogoMips(NBTexture *t) {
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  const NSUInteger levels=[(id<MTLTexture>)t mipmapLevelCount];
  const size_t bw=t.descriptor.width,bh=t.descriptor.height;
  NSMutableString *line=[NSMutableString stringWithFormat:@"n%lu",(unsigned long)levels];
  static const int pick[8]={0,1,2,4,6,8,10,12};
  for(int k=0;k<8;k++) {
   const int L=pick[k];
   if((NSUInteger)L>=levels){[line appendString:@" -"];continue;}
   const size_t w=std::max<size_t>(1,bw>>L),h=std::max<size_t>(1,bh>>L);
   int count=0;
   std::vector<uint8_t> row(w*4);
   for(int j=0;j<8;j++) {
    const size_t y=std::min(h-1,(size_t)((j+0.5)*h/8));
    [t getBytes:row.data() bytesPerRow:w*4 bytesPerImage:w*4 fromRegion:MTLRegionMake3D(0,y,0,w,1,1) mipmapLevel:L slice:0];
    for(int i=0;i<8;i++)if(row[std::min(w-1,(size_t)((i+0.5)*w/8))*4+3])count++;
   }
   [line appendFormat:@" %d",count];
  }
  gPxLines++;
  NBLOG(@"native-metal: px%d lv %@",++gPxSeq,line);
 });
}
static void visionHex(const uint8_t *p,MTLPixelFormat format,char out[9]) {
 const bool bgra=format==MTLPixelFormatBGRA8Unorm || format==MTLPixelFormatBGRA8Unorm_sRGB;
 snprintf(out,9,"%02X%02X%02X%02X",bgra?p[2]:p[0],p[1],bgra?p[0]:p[2],p[3]);
}
// kind 0 tos, 1 stx, 2 logo (a plain texture: the runtime's readback only).
static void visionProbe(NBTexture *t,int kind) {
 const size_t w=t.descriptor.width,h=t.descriptor.height;
 const MTLPixelFormat format=(MTLPixelFormat)t.descriptor.format;
 if(w<5 || h<5 || sharedBytesPerTexel((NSUInteger)format)!=4)return;
 static const double at[5]={0.1,0.3,0.5,0.7,0.9};
 IOSurfaceRef surface=t.surface;
 const int n=++gPxSeq;
 gPxLines+=surface?4:2;
 const size_t row=t.rowBytes;
 NBLOG(@"native-metal: px%d %s sid=%u r%lu o%lu %lux%lu",n,kind==2?"logo":kind==3?"bnd":kind==4?"bk":kind==1?"stx":"tos",surface?(unsigned)IOSurfaceGetID(surface):0u,(unsigned long)row,(unsigned long)t.offset,(unsigned long)w,(unsigned long)h);
 auto report=[&](const char *name,const std::vector<uint8_t> &grid) {   // 25 texels, 4 bytes each, row-major
  int nonzero=0,alpha=0;
  for(int i=0;i<25;i++){const uint8_t *p=&grid[i*4];if(p[0]|p[1]|p[2])nonzero++;if(p[3])alpha++;}
  char centre[9];visionHex(&grid[12*4],format,centre);
  NBLOG(@"native-metal: px%d %s nz=%d/25 a=%d/25 c=%s",n,name,nonzero,alpha,centre);
 };
 if(surface) {
  uint8_t *base=(uint8_t *)IOSurfaceGetBaseAddress(surface);
  if(base && row) {
   for(int pass=0;pass<2;pass++) {
    std::vector<uint8_t> grid(100);
    for(int j=0;j<5;j++) {
     const size_t y=(size_t)(at[j]*h);
     uint8_t *line=base+t.offset+y*row;
     if(pass==1)sys_dcache_flush(line,row);
     for(int i=0;i<5;i++)memcpy(&grid[(j*5+i)*4],line+(size_t)(at[i]*w)*4,4);
    }
    report(pass?"cpf":"cpu",grid);
   }
  }
 }
 std::vector<uint8_t> grid(100),line(w*4);
 for(int j=0;j<5;j++) {
  const size_t y=(size_t)(at[j]*h);
  [t getBytes:line.data() bytesPerRow:w*4 bytesPerImage:w*4 fromRegion:MTLRegionMake3D(0,y,0,w,1,1) mipmapLevel:0 slice:0];
  for(int i=0;i<5;i++)memcpy(&grid[(j*5+i)*4],&line[(size_t)(at[i]*w)*4],4);
 }
 report("gpu",grid);
 if(surface && kind!=2) {   // a sparse 64x36 scan of the surface's memory: texels with colour, and their bounding cells
  uint8_t *base=(uint8_t *)IOSurfaceGetBaseAddress(surface);
  if(base && row) {
   int count=0,gx0=64,gy0=36,gx1=-1,gy1=-1;
   for(int gy=0;gy<36;gy++) {
    const size_t y=(size_t)gy*h/36+h/72;
    const uint8_t *line=base+t.offset+y*row;
    for(int gx=0;gx<64;gx++) {
     const uint8_t *p=line+((size_t)gx*w/64+w/128)*4;
     if(p[0]|p[1]|p[2]){count++;gx0=std::min(gx0,gx);gy0=std::min(gy0,gy);gx1=std::max(gx1,gx);gy1=std::max(gy1,gy);}
    }
   }
   gPxLines++;
   NBLOG(@"native-metal: px%d scan nzs=%d/2304 bb=%d,%d,%d,%d",n,count,count?gx0:-1,count?gy0:-1,count?gx1:-1,count?gy1:-1);
  }
 }
}
// kit 20: what a render pipeline and a depth state were made from, kept on the objects (associated "vpn" / "vdn") for the bk rows.
// ---- kit 22: why a render pipeline was refused, and a generateMipmaps the runtime cannot filter (kept alive, said).
static void visionRows(const char *tag,int k,const char *label,const std::string &text,int maxRows) {   // 36 characters a row
 for(size_t o=0;o<text.size() && (int)(o/36)<maxRows;o+=36)NBLOG(@"native-metal: %s%d %s%zu %s",tag,k,label,o/36+1,text.substr(o,36).c_str());
}
extern "C" size_t nmb_xr_srgb_mips(uint64_t format,uint64_t width,uint64_t height,uint64_t levels,const uint8_t *src,size_t srcLen,uint8_t *out,size_t cap);
// kit 42: BGR10_XR_sRGB / BGRA10_XR_sRGB hold raw integer codes a blit cannot filter: the level 0 the app uploads is kept (a copy) and the levels
// below are made from it in linear light by the bridge (nmb_xr_srgb_mips), then uploaded; a texture whose level 0 came another way keeps the runtime's
// nearest-code chain.
static void visionXrSrgbKeep(id texture,MTLRegion r,NSUInteger level,NSUInteger slice,const void *bytes,NSUInteger row) {
 if(level!=0 || slice!=0 || !bytes || ![texture isKindOfClass:[NBTexture class]])return;
 NBTexture *t=texture;
 const NSUInteger f=t.pixelFormat;
 if((f!=553 && f!=555) || t.textureType!=MTLTextureType2D || t.mipmapLevelCount<2)return;
 if(r.origin.x || r.origin.y || r.size.width!=t.width || r.size.height!=t.height)return;
 const size_t texel=f==553?8:4,w=t.width,h=t.height;
 NSMutableData *d=[NSMutableData dataWithLength:w*h*texel];
 for(size_t y=0;y<h;y++)memcpy((uint8_t *)d.mutableBytes+y*w*texel,(const uint8_t *)bytes+y*row,w*texel);
 objc_setAssociatedObject(t,"xrs",d,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static bool visionXrSrgbMips(id texture) {
 if(![texture isKindOfClass:[NBTexture class]])return false;
 NBTexture *t=texture;
 NSData *d=objc_getAssociatedObject(t,"xrs");
 if(!d)return false;
 const NSUInteger f=t.pixelFormat,levels=t.mipmapLevelCount;
 const size_t texel=f==553?8:4,w=t.width,h=t.height;
 std::vector<uint8_t> out(d.length);
 const size_t n=nmb_xr_srgb_mips(f,w,h,levels,(const uint8_t *)d.bytes,d.length,out.data(),out.size());
 if(!n)return false;
 size_t off=0;
 for(NSUInteger l=1;l<levels;l++) {
  const size_t lw=std::max<size_t>(1,w>>l),lh=std::max<size_t>(1,h>>l);
  if(off+lw*lh*texel>n)return false;
  [t replaceRegion:MTLRegionMake2D(0,0,lw,lh) mipmapLevel:l withBytes:out.data()+off bytesPerRow:lw*texel];
  off+=lw*lh*texel;
 }
 static std::atomic<int> told{0};
 if(visionCensusOn() && told.fetch_add(1)<4)NBLOG(@"native-metal: mipcpu f%lu l%lu %zux%zu linear",(unsigned long)f,(unsigned long)levels,w,h);
 gMipOk++;
 visionMipWrite(t,'G',0);
 return true;
}
// ---- kit 43: the mip chain of a texture whose level 0 changed ----
// Every write to a texture of more than one level is told to a ledger: R/r replaceRegion level 0 / below, B/b buffer copy, T/t texture copy, P a render pass,
// G generateMipmaps (A: made by the plug-in below). A texture whose level 0 was written since its last chain, whose lower levels no one wrote and that no pass
// renders to, is STALE: a sampler reading below level 0 reads zero. When a draw binds one, the plug-in makes its chain itself after the pass (a blit in the
// same command buffer; the draw that found it is the one frame that shows it), counted as mipstale / mipfix. asoft-mipfix=0 turns the repair off; the
// ledger rows (mist) say under asoft-diag=1 which way each of the first textures was written.
@interface VMipL : NSObject {
@public
 char hist[44];int n;int dirty0,explicit_,rt,gen,flagged;
}
@end
@implementation VMipL
@end
// kit 55: how level 0 was last written, for the ico rows: R replaceRegion, B a blit, P a render pass, C a compute write; g: a mip chain made since.
static void visionK55Write(NBTexture *t,char kind,NSUInteger level) {
 if(kind=='G' || kind=='A')t.k55g=1;
 else if(level==0){t.k55w=kind=='T'?'B':kind;t.k55g=0;}
}
static void visionMipWrite(id texture,char kind,NSUInteger level) {
 visionShareDirty(texture);
 if(![texture isKindOfClass:[NBTexture class]])return;
 NBTexture *t=texture;
 if(visionIcoOn())visionK55Write(t,kind,level);
 if(t.mipmapLevelCount<2)return;
 VMipL *l=objc_getAssociatedObject(t,"mipl");
 if(!l){l=[VMipL new];objc_setAssociatedObject(t,"mipl",l,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 @synchronized(l) {
  if(l->n<(int)sizeof l->hist-1 && (l->n==0 || l->hist[l->n-1]!=kind)){l->hist[l->n++]=kind;l->hist[l->n]=0;}
  switch(kind) {
   case 'R': case 'B': case 'T': l->dirty0=1;break;
   case 'r': case 'b': case 't': l->explicit_=1;break;
   case 'P': if(level==0){l->rt=1;l->dirty0=1;}else l->explicit_=1;break;
   case 'G': case 'A': l->dirty0=0;l->explicit_=0;l->gen++;break;
  }
 }
}
static bool visionMipEligible(NBTexture *t) {
 int bw=1,bh=1;
 const size_t b=visionReadShape((NSUInteger)t.pixelFormat,&bw,&bh);
 return b>0 && bw==1 && bh==1 && t.textureType==MTLTextureType2D && [(id<MTLTexture>)t sampleCount]==1 && !(t.usage&MTLTextureUsageShaderWrite && false);
}
static void visionMipSeen(id encoder,id texture) {
 if(![texture isKindOfClass:[NBTexture class]])return;
 NBTexture *t=texture;
 if(t.mipmapLevelCount<2)return;
 VMipL *l=objc_getAssociatedObject(t,"mipl");
 if(!l)return;
 bool stale;
 @synchronized(l){stale=l->dirty0 && !l->explicit_ && !l->rt;}
 if(!stale || !visionMipEligible(t) || visionOff("mipfix"))return;
 NSMutableArray *pending=objc_getAssociatedObject(encoder,"mipst");
 if(!pending){pending=[NSMutableArray array];objc_setAssociatedObject(encoder,"mipst",pending,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 if(pending.count<8 && ![pending containsObject:t])[pending addObject:t];
}
static void visionMipRepair(id encoder) {
 NSMutableArray *pending=objc_getAssociatedObject(encoder,"mipst");
 if(!pending.count)return;
 objc_setAssociatedObject(encoder,"mipst",nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 id<MTLCommandBuffer> cb=(id<MTLCommandBuffer>)((NBEncoder *)encoder).commandBuffer;
 if(!cb)return;
 id<MTLBlitCommandEncoder> blit=nil;
 for(NBTexture *t in pending) {
  VMipL *l=objc_getAssociatedObject(t,"mipl");
  char hist[44]="";
  bool go;
  @synchronized(l){go=l->dirty0 && !l->explicit_ && !l->rt;strlcpy(hist,l->hist,sizeof hist);if(go){l->dirty0=0;l->gen++;if(l->n<(int)sizeof l->hist-1){l->hist[l->n++]='A';l->hist[l->n]=0;}}}
  if(!go)continue;
  const uint64_t k=gMipStale++;
  if(!blit)blit=[cb blitCommandEncoder];
  if(!blit)return;
  [blit generateMipmapsForTexture:(id<MTLTexture>)t];
  gMipFix++;
  if(visionDiag() && k<10)NBLOG(@"native-metal: mist%llu f%lu %lux%lu l%lu h:%s",(unsigned long long)k,(unsigned long)t.pixelFormat,(unsigned long)t.width,(unsigned long)t.height,(unsigned long)t.mipmapLevelCount,hist);
 }
 if(blit)[blit endEncoding];
}
static std::mutex gMipOkLock;static std::map<std::string,uint64_t> gMipOkBy;
static void visionMipmapOk(unsigned format,unsigned type,unsigned levels,unsigned w,unsigned h,unsigned ms) {   // kit 41: a chain the runtime made
 gMipOk++;
 if(!visionCensusOn())return;
 char key[64];snprintf(key,sizeof key,"f%u t%u l%u %ux%u ms%u",format,type,levels,w,h,ms);
 bool first=false;int k=0;
 {std::lock_guard<std::mutex> g(gMipOkLock);auto it=gMipOkBy.find(key);if(it==gMipOkBy.end() && gMipOkBy.size()<16){gMipOkBy[key]=0;first=true;k=(int)gMipOkBy.size()-1;}
  if(gMipOkBy.count(key))gMipOkBy[key]++;}
 if(first)NBLOG(@"native-metal: mipok%d f%u l%u %ux%u ms%u t%u",k,format,levels,w,h,ms,type);
}
static void visionMipmapSoft(const char *what,const char *error) {
 gCenMip++;
 static std::atomic<int> told{0};
 const int i=told++;
 if(i>=8)return;
 std::string w=what?what:"?";
 if(w.size()>27)w=w.substr(27);
 NBLOG(@"native-metal: mip%d %.40s",i,w.c_str());
 visionRows("mip",i,"e",error?error:"-",5);
}
static void visionPipelineDescRows(MTLRenderPipelineDescriptor *d,int k) {   // the descriptor as received
 NBLOG(@"native-metal: pf%d g amp%lu ras%lu tp%lu d%lu s%lu rz%d",k,(unsigned long)d.maxVertexAmplificationCount,(unsigned long)d.rasterSampleCount,
       (unsigned long)d.inputPrimitiveTopology,(unsigned long)d.depthAttachmentPixelFormat,(unsigned long)d.stencilAttachmentPixelFormat,d.rasterizationEnabled?1:0);
 for(unsigned i=0;i<8;i++) {
  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];if(a.pixelFormat==MTLPixelFormatInvalid)continue;
  NBLOG(@"native-metal: pf%d c%u f%lu m%lu b%d",k,i,(unsigned long)a.pixelFormat,(unsigned long)a.writeMask,a.blendingEnabled?1:0);
 }
 MTLVertexDescriptor *v=d.vertexDescriptor;
 if(!v)NBLOG(@"native-metal: pf%d vd nil",k);
 else {
  unsigned used=0;
  for(unsigned i=0;i<31;i++) {
   MTLVertexAttributeDescriptor *a=v.attributes[i];if(a.format==MTLVertexFormatInvalid)continue;
   used++;
   NBLOG(@"native-metal: pf%d a%u f%lu o%lu b%lu",k,i,(unsigned long)a.format,(unsigned long)a.offset,(unsigned long)a.bufferIndex);
  }
  for(unsigned b=0;b<31;b++) {
   MTLVertexBufferLayoutDescriptor *l=v.layouts[b];
   if(!l.stride && l.stepFunction==MTLVertexStepFunctionPerVertex && l.stepRate==1)continue;
   NBLOG(@"native-metal: pf%d L%u s%lu f%lu r%lu",k,b,(unsigned long)l.stride,(unsigned long)l.stepFunction,(unsigned long)l.stepRate);
  }
  if(!used)NBLOG(@"native-metal: pf%d vd empty",k);
 }
}
static std::mutex gRefLock;static std::vector<std::string> gRefusedVf;   // kit 39: vertex functions of pipelines refused so far
static void visionPipelineFailDiag(MTLRenderPipelineDescriptor *d,NSString *why) {
 if(!visionCensusOn())return;
 if(d.vertexFunction.name.UTF8String){std::lock_guard<std::mutex> g(gRefLock);const std::string v=d.vertexFunction.name.UTF8String;
  if(gRefusedVf.size()<32 && std::find(gRefusedVf.begin(),gRefusedVf.end(),v)==gRefusedVf.end())gRefusedVf.push_back(v);}
 static std::mutex lock;static std::vector<std::string> seen;
 NSString *vn=d.vertexFunction.name?:@"-",*fn=d.fragmentFunction.name?:@"-";
 std::string key=std::string(vn.UTF8String?:"-")+"|"+std::string(why.UTF8String?:"").substr(0,200);
 if(fn.length>1 && fn.UTF8String) {
  const std::string f=fn.UTF8String;size_t p;
  while((p=key.find(f))!=std::string::npos)key.erase(p,f.size());
 }
 int k;
 {
  std::lock_guard<std::mutex> g(lock);
  if(seen.size()>=6 || std::find(seen.begin(),seen.end(),key)!=seen.end())return;
  seen.push_back(key);k=(int)seen.size()-1;
 }
 NBLOG(@"native-metal: pf%d vf %@",k,visionClip(vn,38));
 NBLOG(@"native-metal: pf%d ff %@",k,visionClip(fn,38));
 visionRows("pf",k,"e",why.UTF8String?why.UTF8String:"-",17);
 visionPipelineDescRows(d,k);
 NBFunction *vf=[(id)d.vertexFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.vertexFunction:nil;
 if(vf) {
  visionRows("pf",k,"k",vf.constantsText.empty()?std::string("none"):vf.constantsText,40);
  if([vf respondsToSelector:@selector(vertexAttributes)]) {
   NSArray *attrs=[(id<MTLFunction>)vf vertexAttributes];
   for(MTLVertexAttribute *a in attrs)NBLOG(@"native-metal: pf%d s%lu t%lu act%d",k,(unsigned long)a.attributeIndex,(unsigned long)a.attributeType,a.active?1:0);
   if(!attrs.count)NBLOG(@"native-metal: pf%d s none",k);
  } else NBLOG(@"native-metal: pf%d s unanswered",k);
 }
 // kit 38: the fragment function's own constants, whole, and both stages' linked functions (name, specialised name, own constants)
 NBFunction *ff=[(id)d.fragmentFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.fragmentFunction:nil;
 if(ff)visionRows("pf",k,"f",ff.constantsText.empty()?std::string("none"):ff.constantsText,40);
 for(int st=0;st<2;st++) {
  MTLLinkedFunctions *lf=st?d.fragmentLinkedFunctions:d.vertexLinkedFunctions;
  if(!lf)continue;
  NSArray<id<MTLFunction>> *pub=lf.functions,*prv=lf.privateFunctions;
  NBLOG(@"native-metal: pf%d %cl %lu+%lu b%lu g%lu",k,st?'f':'v',(unsigned long)pub.count,(unsigned long)prv.count,(unsigned long)lf.binaryFunctions.count,(unsigned long)lf.groups.count);
  int shown=0;
  for(int pass=0;pass<2;pass++)for(id<MTLFunction> fn in (pass?prv:pub)) {
   if(shown>=6)break;
   shown++;
   NBFunction *nf=[(id)fn isKindOfClass:[NBFunction class]]?(NBFunction *)fn:nil;
   NBLOG(@"native-metal: pf%d %cl%d %c %@",k,st?'f':'v',shown,pass?'p':'u',visionClip(fn.name?:@"-",30));
   if(nf && !nf.constantsText.empty())visionRows("pf",k,st?"fL":"vL",nf.constantsText,3);
  }
 }
}
// kit 24: the first 6 render pipelines made are said with the descriptor as received (pf6..pf11); a vertex function made with no
// vertex attribute at all (the bridge then gives it a layout of its own attributes) is said once by name (pfbN vdfallback).
static void visionPipelineOkDiag(MTLRenderPipelineDescriptor *d) {
 static std::mutex lock;static std::vector<std::string> seen,fallback;
 NSString *vn=d.vertexFunction.name?:@"-",*fn=d.fragmentFunction.name?:@"-";
 const std::string key=std::string(vn.UTF8String?:"-")+"|"+std::string(fn.UTF8String?:"-");
 bool empty=true;
 if(d.vertexDescriptor)for(unsigned i=0;i<31 && empty;i++)if(d.vertexDescriptor.attributes[i].format!=MTLVertexFormatInvalid)empty=false;
 int k=-1,j=-1;
 {
  std::lock_guard<std::mutex> g(lock);
  if(empty && d.vertexFunction && fallback.size()<12) {
   const std::string v=vn.UTF8String?:"-";
   if(std::find(fallback.begin(),fallback.end(),v)==fallback.end()){fallback.push_back(v);j=(int)fallback.size()-1;}
  }
  if(seen.size()<6 && std::find(seen.begin(),seen.end(),key)==seen.end()){seen.push_back(key);k=6+(int)seen.size()-1;}
 }
 if(j>=0)NBLOG(@"native-metal: pfb%d vdfallback %@",j,visionClip(vn,30));
 if(k<0)return;
 NBLOG(@"native-metal: pf%d ok vf %@",k,visionClip(vn,34));
 NBLOG(@"native-metal: pf%d ok ff %@",k,visionClip(fn,34));
 visionPipelineDescRows(d,k);
}
static void visionK55Pipe(MTLRenderPipelineDescriptor *d,id state);   // kit 55, at the end of this file
static void visionPipelineNote(MTLRenderPipelineDescriptor *d,id state) {
 visionK55Pipe(d,state);
 if(!visionCensusOn())return;   // the rest only marks the state for rows
 if(visionCen() && state && d.vertexFunction.name.UTF8String) {   // kit 39: made after a refusal of a pipeline with the same vertex function: a fallback candidate
  std::lock_guard<std::mutex> g(gRefLock);
  if(std::find(gRefusedVf.begin(),gRefusedVf.end(),std::string(d.vertexFunction.name.UTF8String))!=gRefusedVf.end())objc_setAssociatedObject(state,"vfb",@1,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 }
 if(visionCen() && state && [(id)d.fragmentFunction isKindOfClass:[NBFunction class]]){const std::string &ct=((NBFunction *)d.fragmentFunction).constantsText;
  objc_setAssociatedObject(state,"vfk",[NSString stringWithUTF8String:ct.c_str()]?:@"-",OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 if(visionCen() && state && d.maxVertexAmplificationCount>1){gCenAmp++;objc_setAssociatedObject(state,"vamp",@1,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 if(visionCen() && state)visionPipelineOkDiag(d);
 if((!visionWake() && !visionCen()) || !state)return;
 MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[0];
 NSString *blend=[NSString stringWithFormat:@"bl%d s%lu/%lu d%lu/%lu o%lu/%lu m%lu f%lu",a.blendingEnabled?1:0,(unsigned long)a.sourceRGBBlendFactor,
   (unsigned long)a.sourceAlphaBlendFactor,(unsigned long)a.destinationRGBBlendFactor,(unsigned long)a.destinationAlphaBlendFactor,
   (unsigned long)a.rgbBlendOperation,(unsigned long)a.alphaBlendOperation,(unsigned long)a.writeMask,(unsigned long)a.pixelFormat];
 objc_setAssociatedObject(state,"vpn",@[d.label?:@"-",d.vertexFunction.name?:@"-",d.fragmentFunction.name?:@"-",blend],OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void visionDepthNote(MTLDepthStencilDescriptor *d,id state) {
 if(!visionCensusOn() || !visionWake() || !state)return;
 NSString *sten=d.frontFaceStencil?[NSString stringWithFormat:@" sc%lu/%lu/%lu/%lu wm%lx",(unsigned long)d.frontFaceStencil.stencilCompareFunction,(unsigned long)d.frontFaceStencil.stencilFailureOperation,
   (unsigned long)d.frontFaceStencil.depthFailureOperation,(unsigned long)d.frontFaceStencil.depthStencilPassOperation,(unsigned long)d.frontFaceStencil.writeMask]:@"";
 if(d.frontFaceStencil && d.backFaceStencil)sten=[sten stringByAppendingFormat:@" rm%lx b%lu/%lu/%lu/%lu wm%lx rm%lx",(unsigned long)d.frontFaceStencil.readMask,(unsigned long)d.backFaceStencil.stencilCompareFunction,
   (unsigned long)d.backFaceStencil.stencilFailureOperation,(unsigned long)d.backFaceStencil.depthFailureOperation,(unsigned long)d.backFaceStencil.depthStencilPassOperation,
   (unsigned long)d.backFaceStencil.writeMask,(unsigned long)d.backFaceStencil.readMask];
 objc_setAssociatedObject(state,"vdn",[NSString stringWithFormat:@"cmp%lu w%d%@",(unsigned long)d.depthCompareFunction,d.depthWriteEnabled?1:0,sten],OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static std::atomic<uint64_t> gProbeNext[2];
static std::atomic<int> gProbeStep[2];
static void visionProbeCommit(NBCommandBuffer *cb,NSSet *written) {
 if(!visionCensusOn() || !visionWake() || gPxLines.load()>=64)return;
 for(NBTexture *t in written) {
  if(![t isKindOfClass:[NBTexture class]] || !t.surface)continue;
  const int kind=t.descriptor.type==MTLTextureType2DArray?1:0;
  const uint64_t now=nowUs();
  uint64_t due=gProbeNext[kind].load();
  if(!due){gProbeNext[kind].compare_exchange_strong(due,now+2000000ull);continue;}
  if(now<due)continue;
  const int step=gProbeStep[kind].load();
  if(!gProbeNext[kind].compare_exchange_strong(due,now+(2000000ull<<(step<6?step+1:6))))continue;
  gProbeStep[kind]++;
  NBCommandBuffer *buffer=cb;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
   [buffer waitUntilCompleted];
   usleep(30000);
   visionProbe(t,kind);
   gPxLines++;
   NBLOG(@"native-metal: px%d pass n=%d clr.a=%.3g",gPxSeq.load(),gPassN[kind].load(),gClrAlpha[kind].load());
   if(kind==0 && gBoundRounds.fetch_add(1)<1) {   // what the pass into the display texture had bound, read back
    NSArray *bound;
    {std::lock_guard<std::mutex> guard(gBoundLock);bound=gBoundTos;}
    if(!bound.count){gPxLines++;NBLOG(@"native-metal: px%d bnd none",gPxSeq.load());}
    int shown=0;
    for(NBTexture *b in bound) {
     if(![b isKindOfClass:[NBTexture class]] || shown>=3)continue;
     shown++;
     visionProbe(b,3);
    }
   }
  });
  break;
 }
}
static void visionCallerNote(const char *what,void *address) {
 Dl_info info={};
 if(!dladdr(address,&info)) {NB_SHARED_NOTE(@"native-metal: %s ? %p",what,address);return;}
 const char *file=info.dli_fname?info.dli_fname:"?";
 const size_t length=strlen(file);
 NB_SHARED_NOTE(@"native-metal: %s %s+%lx %s",what,length>10?file+length-10:file,(unsigned long)((char *)address-(char *)info.dli_fbase),info.dli_sname?info.dli_sname:"-");
}
// wakeboardd only: a texture of 128 MiB or more that the device refuses for lack of memory is made at half the size (down to an eighth)
// instead of nil (a nil texture in a blit fails the whole command buffer). The asker's idea of its size then differs: told as a problem.
static NmbTexture *visionShrunkTexture(MTLTextureDescriptor *d,NmbTextureDescriptor *out,NSString *why) {
 const char *program=getprogname();
 const bool wake=program && !strcmp(program,"wakeboardd");
 const unsigned long long base=(unsigned long long)d.width*d.height*(d.arrayLength?d.arrayLength:1)*4;
 const bool allocation=[why containsString:@"allocation"] || [why containsString:@"memory"];
 // Facts first: w = wakeboardd, b = base level MiB, a = the error is an allocation one, L = levels asked.
 static std::atomic<int> told{0};
 if(told.fetch_add(1)<6)NBLOG(@"native-metal: txr w%d b%lluM a%d L%lu",wake?1:0,base>>20,allocation?1:0,(unsigned long)d.mipmapLevelCount);
 if(base<(128ull<<20) || !allocation)return nullptr;
 // A texture of a mip chain is a third larger than its base level, and one blob of the guest holds at most 65532 pages of 4 KiB (the
 // kext's MaxBlobEntries, 255.9 MiB where no two pages are adjacent): wakeboardd's 8184x8184 LogoSpriteSheet (base 255.5 MiB) with
 // its 13 levels is 341 MiB. The base level alone fits, so the first retry keeps the size and drops the levels below it.
 if(d.mipmapLevelCount>1) {
  MTLTextureDescriptor *flat=[d copy];flat.mipmapLevelCount=1;
  NmbTextureDescriptor made;
  if(textureDescriptor(flat,&made)) {
   NmbTexture *handle=nmb_texture_new(gDevice,&made);
   if(handle) {
    *out=made;
    NBLOG(@"native-metal: txlev %lux%lu L%lu asked L%lu",(unsigned long)d.width,(unsigned long)d.height,(unsigned long)flat.mipmapLevelCount,(unsigned long)d.mipmapLevelCount);
    return handle;
   }
  }
 }
 // Then, for wakeboardd only, halved sizes (its sprite sheet and noise are sampled by normalised coordinates).
 if(!wake)return nullptr;
 MTLTextureDescriptor *smaller=[d copy];smaller.mipmapLevelCount=1;const NSUInteger asked=d.mipmapLevelCount;
 for(int step=0;step<3;step++) {
  smaller.width=smaller.width>1?smaller.width/2:1;smaller.height=smaller.height>1?smaller.height/2:1;
  smaller.mipmapLevelCount=asked>(NSUInteger)(step+1)?asked-(NSUInteger)(step+1):1;   // the chain the halved sheet still has
  NmbTextureDescriptor made;
  if(!textureDescriptor(smaller,&made))return nullptr;
  NmbTexture *handle=nmb_texture_new(gDevice,&made);
  if(handle) {
   *out=made;
   NBLOG(@"native-metal: txsmall %lux%lu asked %lux%lu",(unsigned long)smaller.width,(unsigned long)smaller.height,(unsigned long)d.width,(unsigned long)d.height);
   return handle;
  }
 }
 return nullptr;
}

// The surface kept beside a plain texture that was asked for as a shared one.
static IOSurfaceRef sharedSurfaceOf(id texture) {
 id held=objc_getAssociatedObject(texture,&kSharedSurfaceKey);
 return held?(__bridge IOSurfaceRef)held:nullptr;
}
static IOSurfaceRef sharedSurfaceCreate(MTLTextureDescriptor *d,bool gpu,NSUInteger bytes) {
 const NSUInteger width=d.width?d.width:1,height=d.height?d.height:1;
 const NSUInteger slices=(d.arrayLength>1?d.arrayLength:1)*(d.sampleCount>1?d.sampleCount:1)*(d.mipmapLevelCount>1?2:1);
 const NSUInteger row=(width*bytes+63)&~(NSUInteger)63;
 NSMutableDictionary *properties=[@{(__bridge id)kIOSurfaceWidth:@(width),(__bridge id)kIOSurfaceHeight:@(height*slices),
                                    (__bridge id)kIOSurfaceBytesPerElement:@(bytes),(__bridge id)kIOSurfaceBytesPerRow:@(row),
                                    (__bridge id)kIOSurfaceAllocSize:@(std::max<size_t>(row*height*slices,shareNeed(d)))} mutableCopy];
 if(sharedFourcc((NSUInteger)d.pixelFormat))properties[(__bridge id)kIOSurfacePixelFormat]=@(sharedFourcc((NSUInteger)d.pixelFormat));
 // What Metal's own -newSharedTextureWithDescriptor: puts into the creation properties (read at 0x197a5c048..0x197a5c408 of the cache's Metal):
 // the device's registry ID and the texture's layout under kMetal* keys. +[MTLSharedTextureHandle initWithIOSurface:label:] (0x197a6bcbc,
 // helper 0x197a6bd74) answers nil unless IOSurfaceCopyValue(surface, kIOSurfaceCreationProperties)[@"kMetalRegistryID"] equals the registry
 // ID of the first device of the process; the other end's -newSharedTextureWithHandle: reads the rest.
 NSMutableDictionary *metalKeys=[@{@"kMetalRegistryID":@(gRegistryID),@"kMetalTextureType":@((NSUInteger)d.textureType),
   @"kMetalTexturePixelFormat":@((NSUInteger)d.pixelFormat),@"kMetalTextureWidth":@(width),@"kMetalTextureHeight":@(height),
   @"kMetalTextureDepth":@(d.depth?d.depth:1),@"kMetalTextureMipmapLevelCount":@(d.mipmapLevelCount?d.mipmapLevelCount:1),
   @"kMetalTextureSampleCount":@(d.sampleCount?d.sampleCount:1),@"kMetalTextureArrayLength":@(d.arrayLength?d.arrayLength:1),
   @"kMetalTextureResourceOptions":@((NSUInteger)d.resourceOptions),@"kMetalTextureUsage":@((NSUInteger)d.usage),
   @"kMetalTextureSparseValue":@0,@"kMetalTextureGPUOptimization":@0,@"kMetalTextureSwizzleKey":@0,@"kMetalTextureRotation":@0,
   @"kMetalTextureFootprint":@0,@"kMetalTextureResourceIndex":@0,@"kMetalTextureWriteAccessPattern":@0} mutableCopy];
 [properties addEntriesFromDictionary:metalKeys];
 NSMutableDictionary *withInfo=[properties mutableCopy];
 withInfo[@"AsoftMTLTexture"]=@{@"type":@((NSUInteger)d.textureType),@"format":@((NSUInteger)d.pixelFormat),@"width":@(width),@"height":@(height),
                                @"array":@(d.arrayLength),@"samples":@(d.sampleCount),@"levels":@(d.mipmapLevelCount),
                                @"usage":@((NSUInteger)d.usage),@"gpu":@(gpu)};
 IOSurfaceRef surface=IOSurfaceCreate((__bridge CFDictionaryRef)withInfo);
 if(!surface)surface=IOSurfaceCreate((__bridge CFDictionaryRef)properties);   // a kernel that keeps no property of its own: made without
 if(surface) {
  // Where the surface does not give its creation properties back under kIOSurfaceCreationProperties, set them (the handle reads them there).
  // The same keys as values of the kernel surface itself: any process that looks the surface up reads them (IOSurfaceCopyValue).
  for(NSString *name in metalKeys) {
   CFTypeRef have=IOSurfaceCopyValue(surface,(__bridge CFStringRef)name);
   if(have)CFRelease(have);else IOSurfaceSetValue(surface,(__bridge CFStringRef)name,(__bridge CFTypeRef)metalKeys[name]);
  }
  CFTypeRef haveInfo=IOSurfaceCopyValue(surface,CFSTR("AsoftMTLTexture"));
  if(haveInfo)CFRelease(haveInfo);else IOSurfaceSetValue(surface,CFSTR("AsoftMTLTexture"),(__bridge CFTypeRef)withInfo[@"AsoftMTLTexture"]);
  CFStringRef *key=(CFStringRef *)dlsym(RTLD_DEFAULT,"kIOSurfaceCreationProperties");
  if(key && *key) {
   CFTypeRef have=IOSurfaceCopyValue(surface,*key);
   if(have)CFRelease(have);else IOSurfaceSetValue(surface,*key,(__bridge CFDictionaryRef)properties);
  }
 }
 return surface;
}
// The descriptor a surface was made for, from the first source that has it: (1) the nested AsoftMTLTexture value, (2) the kMetal* keys of the
// surface's creation properties (kIOSurfaceCreationProperties, what Metal's _newDescriptorForSharedTexture: reads), (3) the kMetal* keys as
// values of the surface (IOSurfaceSetValue at creation), then the surface's own pixel format and size. `sources` gets one bit for each of
// (1), (2), (3) that had anything (for the refusal note).
static MTLTextureDescriptor *sharedDescriptorRead(IOSurfaceRef surface,bool *gpu,unsigned *sources) {
 unsigned seen=0;
 NSDictionary *info=CFBridgingRelease(IOSurfaceCopyValue(surface,CFSTR("AsoftMTLTexture")));
 if(![info isKindOfClass:[NSDictionary class]])info=nil;else seen|=1;
 CFStringRef *creationKey=(CFStringRef *)dlsym(RTLD_DEFAULT,"kIOSurfaceCreationProperties");
 NSDictionary *creation=creationKey&&*creationKey?CFBridgingRelease(IOSurfaceCopyValue(surface,*creationKey)):nil;
 if(![creation isKindOfClass:[NSDictionary class]])creation=nil;
 if(creation[@"kMetalTextureType"])seen|=2;
 if(!info && [creation[@"AsoftMTLTexture"] isKindOfClass:[NSDictionary class]]){info=creation[@"AsoftMTLTexture"];seen|=1;}
 id (^metal)(NSString *)=^id(NSString *key) {
  id value=creation[key];
  if(value)return value;
  CFTypeRef direct=IOSurfaceCopyValue(surface,(__bridge CFStringRef)key);
  return CFBridgingRelease(direct);
 };
 if(CFBridgingRelease(IOSurfaceCopyValue(surface,CFSTR("kMetalTextureType"))))seen|=4;
 if(sources)*sources=seen;
 MTLTextureDescriptor *d=[MTLTextureDescriptor new];
 if(info) {
  d.textureType=(MTLTextureType)[info[@"type"] unsignedIntegerValue];
  d.pixelFormat=(MTLPixelFormat)[info[@"format"] unsignedIntegerValue];
  d.width=[info[@"width"] unsignedIntegerValue];d.height=[info[@"height"] unsignedIntegerValue];
  d.arrayLength=[info[@"array"] unsignedIntegerValue];d.sampleCount=[info[@"samples"] unsignedIntegerValue];
  d.mipmapLevelCount=[info[@"levels"] unsignedIntegerValue];d.usage=(MTLTextureUsage)[info[@"usage"] unsignedIntegerValue];
  d.storageMode=MTLStorageModePrivate;*gpu=[info[@"gpu"] boolValue];
  return d;
 }
 id type=metal(@"kMetalTextureType"),format=metal(@"kMetalTexturePixelFormat");
 if([type respondsToSelector:@selector(unsignedIntegerValue)] && [format respondsToSelector:@selector(unsignedIntegerValue)]) {
  d.textureType=(MTLTextureType)[type unsignedIntegerValue];d.pixelFormat=(MTLPixelFormat)[format unsignedIntegerValue];
  d.width=[metal(@"kMetalTextureWidth") unsignedIntegerValue];d.height=[metal(@"kMetalTextureHeight") unsignedIntegerValue];
  if(!d.width)d.width=IOSurfaceGetWidth(surface);
  if(!d.height)d.height=IOSurfaceGetHeight(surface);
  d.arrayLength=[metal(@"kMetalTextureArrayLength") unsignedIntegerValue];d.sampleCount=[metal(@"kMetalTextureSampleCount") unsignedIntegerValue];
  d.mipmapLevelCount=[metal(@"kMetalTextureMipmapLevelCount") unsignedIntegerValue];
  d.usage=(MTLTextureUsage)[metal(@"kMetalTextureUsage") unsignedIntegerValue];
  d.storageMode=MTLStorageModePrivate;
  *gpu=sharedGpuShape((NSUInteger)d.textureType,d.arrayLength,d.sampleCount,d.mipmapLevelCount,(NSUInteger)d.pixelFormat);
  return d;
 }
 const uint32_t fourcc=IOSurfaceGetPixelFormat(surface);
 const MTLPixelFormat format2=fourcc==0x42475241?MTLPixelFormatBGRA8Unorm:fourcc==0x52476841?MTLPixelFormatRGBA16Float:MTLPixelFormatInvalid;
 if(format2==MTLPixelFormatInvalid || IOSurfaceGetPlaneCount(surface))return nil;
 d.textureType=MTLTextureType2D;d.pixelFormat=format2;d.width=IOSurfaceGetWidth(surface);d.height=IOSurfaceGetHeight(surface);
 d.usage=MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget;d.storageMode=MTLStorageModePrivate;*gpu=true;
 return d;
}
// The texture of a descriptor over `surface`: over its pages where the runtime takes one, else a plain texture of the device that keeps the
// surface beside it. nil with the reason when the device makes no texture at all.
// kit 19: one row for every shared texture a process makes or opens (C = made here, H = opened from a handle; G = over the surface's pages,
// P = plain with the surface beside it), the first 24 of a process: the surface's id, size, format, type, array length.
static thread_local char tShareKind='?';
static void visionShareNote(MTLTextureDescriptor *d,IOSurfaceRef surface,char shape) {
 if(!visionCensusOn())return;
 static std::atomic<int> told{0};
 if(told.fetch_add(1)>=24)return;
 NBLOG(@"native-metal: sh %c%c sid=%u %lux%lu f%lu t%lu a%lu",tShareKind,shape,surface?(unsigned)IOSurfaceGetID(surface):0u,(unsigned long)d.width,
       (unsigned long)d.height,(unsigned long)d.pixelFormat,(unsigned long)d.textureType,(unsigned long)d.arrayLength);
}
// ---- kit 51: a plain ("P") shared texture keeps its content in the IOSurface beside it, copied there by the producer and back by each consumer.
// The producer (newSharedTextureWithDescriptor: of a shape the runtime cannot put over the surface's pages: levels, arrays, ASTC, depth) marks the
// texture dirty when something writes it (replaceRegion, blits, mipmaps, a render attachment, a compute write); a timer (every 250 ms) copies each
// dirty texture whole (every level and slice, in blocks, packed) into the surface pages and says so in the surface's value AsoftSeq. A consumer's
// newSharedTextureWithHandle: texture over the same surface (made empty) is filled from the pages whenever AsoftSeq is not what it last read.
// kit 53: a command is encoded long before the GPU runs it, so a GPU write (a render attachment or resolve, a blit, mipmaps, a compute
// write) also marks the texture when its command buffer has completed (-finish, not a completed handler: the render server's handlers may run
// at submission), and a CPU write marks it when replaceRegion returns. Entries of textures that are gone are dropped (their surface with
// them); depth, stencil, multisampled and unknown formats are never copied and get no entry.
// Rows: shx tot n<entries> p<pruned> o<copies out> i<copies in> f<failures> (and ns<never copied> full<refused, table full> when not 0);
// shx<k> <sid> <C|H> m<levels>/<slices> f<format> b<KiB> w<copies out> r<copies in>; shp<k>: the centre texel after a copy in (uncompressed).
// asoft-share=0 turns it off.
struct ShareSeg {NSUInteger slice,level,w,h,d;size_t offset,row,rows;};
static bool shareLayout(NSUInteger type,NSUInteger format,NSUInteger w,NSUInteger h,NSUInteger depth,NSUInteger levels,NSUInteger array,
                        std::vector<ShareSeg> &segs,size_t *total) {
 int bw=1,bh=1;
 const size_t bpb=visionReadShape(format,&bw,&bh);
 if(!bpb || sharedDepthStencil(format) || type==4)return false;
 NSUInteger slices=array?array:1;
 if(type==5)slices=6;else if(type==6)slices=6*(array?array:1);
 if(levels<1)levels=1;
 size_t at=0;
 for(NSUInteger s=0;s<slices;s++)for(NSUInteger l=0;l<levels;l++) {
  ShareSeg g={};g.slice=s;g.level=l;g.w=std::max<NSUInteger>(1,w>>l);g.h=std::max<NSUInteger>(1,h>>l);g.d=type==7?std::max<NSUInteger>(1,(depth?depth:1)>>l):1;
  g.row=((g.w+bw-1)/bw)*bpb;g.rows=(g.h+bh-1)/bh;
  g.offset=at;at+=(g.row*g.rows*g.d+15)&~(size_t)15;
  segs.push_back(g);
 }
 *total=at;
 return true;
}
static size_t shareNeed(MTLTextureDescriptor *d) {
 std::vector<ShareSeg> segs;size_t total=0;
 if(!shareLayout((NSUInteger)d.textureType,(NSUInteger)d.pixelFormat,d.width,d.height,d.depth,d.mipmapLevelCount,d.arrayLength,segs,&total))return 0;
 return total;
}
@interface VShare : NSObject {
@public
 __weak id tex;const void *key;IOSurfaceRef surface;char role;int k;unsigned sid;
 std::vector<ShareSeg> segs;size_t total;NSUInteger type,format,w,h,depth,levels,array;
 ShareClock clock;uint64_t seq,seen,writes,reads,probes;
}
@end
@implementation VShare
- (void)dealloc {if(surface)CFRelease(surface);}
@end
static const char kShareOwnKey=0;   // kit 56: on a producer's texture, its entry (set once, when the entry goes into the table)
// The table is never destroyed (the timer and completions may run while the process exits).
static std::mutex gShareLock;static std::vector<VShare *> &gShares=*new std::vector<VShare *>();static bool gShareTimer=false;
static id<MTLCommandQueue> gShareQueue;
static std::atomic<int> gShareOwn{0},gShareSerial{0};   // live producer entries (the writes' fast path), entries ever made
static std::atomic<uint64_t> gShareOuts{0},gShareIns{0},gShareFails{0},gSharePruned{0},gShareFull{0},gShareNs{0};
static double shareNow(void) {return CFAbsoluteTimeGetCurrent();}
static uint64_t shareSeqRead(IOSurfaceRef surface) {
 CFTypeRef v=IOSurfaceCopyValue(surface,CFSTR("AsoftSeq"));
 uint64_t n=0;
 if(v){if(CFGetTypeID(v)==CFNumberGetTypeID())CFNumberGetValue((CFNumberRef)v,kCFNumberSInt64Type,&n);CFRelease(v);}
 return n;
}
// kit 54: a row is sent synchronously and a slow sender can take seconds over one, so no row is sent from the copy timer's thread.
static void shareSay(NSString *row) {dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{NBLOG(@"%@",row);});}
static bool shareCopyOut(VShare *e,id<MTLTexture> t) {
 if(!gShareQueue)gShareQueue=[(id<MTLDevice>)gDeviceObject newCommandQueue];
 if(!gShareQueue || IOSurfaceGetAllocSize(e->surface)<e->total)return false;
 id<MTLBuffer> buffer=[(id<MTLDevice>)gDeviceObject newBufferWithLength:e->total options:MTLResourceStorageModeShared];
 id<MTLCommandBuffer> cb=buffer?[gShareQueue commandBuffer]:nil;
 id<MTLBlitCommandEncoder> blit=cb?[cb blitCommandEncoder]:nil;
 if(!blit)return false;
 for(const ShareSeg &g:e->segs) {
  [blit copyFromTexture:t sourceSlice:g.slice sourceLevel:g.level sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(g.w,g.h,g.d)
     toBuffer:buffer destinationOffset:g.offset destinationBytesPerRow:g.row destinationBytesPerImage:g.row*g.rows];
 }
 [blit endEncoding];[cb commit];[cb waitUntilCompleted];
 if(cb.error)return false;
 if(IOSurfaceLock(e->surface,0,nullptr)!=0)return false;
 memcpy(IOSurfaceGetBaseAddress(e->surface),buffer.contents,e->total);
 IOSurfaceUnlock(e->surface,0,nullptr);
 e->seq++;e->writes++;
 int64_t n=(int64_t)e->seq;
 CFNumberRef number=CFNumberCreate(nullptr,kCFNumberSInt64Type,&n);
 IOSurfaceSetValue(e->surface,CFSTR("AsoftSeq"),number);CFRelease(number);
 return true;
}
static bool shareCopyIn(VShare *e,id<MTLTexture> t) {
 if(!gShareQueue)gShareQueue=[(id<MTLDevice>)gDeviceObject newCommandQueue];
 if(!gShareQueue || IOSurfaceGetAllocSize(e->surface)<e->total)return false;
 if(IOSurfaceLock(e->surface,kIOSurfaceLockReadOnly,nullptr)!=0)return false;
 id<MTLBuffer> buffer=[(id<MTLDevice>)gDeviceObject newBufferWithBytes:IOSurfaceGetBaseAddress(e->surface) length:e->total options:MTLResourceStorageModeShared];
 IOSurfaceUnlock(e->surface,kIOSurfaceLockReadOnly,nullptr);
 id<MTLCommandBuffer> cb=buffer?[gShareQueue commandBuffer]:nil;
 id<MTLBlitCommandEncoder> blit=cb?[cb blitCommandEncoder]:nil;
 if(!blit)return false;
 for(const ShareSeg &g:e->segs) {
  [blit copyFromBuffer:buffer sourceOffset:g.offset sourceBytesPerRow:g.row sourceBytesPerImage:g.row*g.rows sourceSize:MTLSizeMake(g.w,g.h,g.d)
     toTexture:t destinationSlice:g.slice destinationLevel:g.level destinationOrigin:MTLOriginMake(0,0,0)];
 }
 // The centre texel of level 0 of slice 0 after the copy, for the shp row (uncompressed formats only).
 int bw=1,bh=1;const size_t bpb=visionReadShape(e->format,&bw,&bh);
 id<MTLBuffer> probe=nil;
 if(visionCensusOn() && bw==1 && bh==1 && bpb<=16 && e->probes<3)probe=[(id<MTLDevice>)gDeviceObject newBufferWithLength:16 options:MTLResourceStorageModeShared];
 if(probe)[blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(e->w/2,e->h/2,0) sourceSize:MTLSizeMake(1,1,1) toBuffer:probe destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:16];
 [blit endEncoding];[cb commit];[cb waitUntilCompleted];
 if(cb.error){shareSay([NSString stringWithFormat:@"native-metal: shp%d %u copy in failed",e->k,e->sid]);return false;}
 e->reads++;
 if(probe) {
  e->probes++;
  const uint8_t *p=(const uint8_t *)probe.contents;char hex[40]="";int nz=0;
  for(size_t b=0;b<bpb;b++){char h[4];snprintf(h,sizeof h,"%02X",p[b]);if(b<8)strncat(hex,h,sizeof hex-strlen(hex)-1);if(p[b])nz++;}
  shareSay([NSString stringWithFormat:@"native-metal: shp%d %u f%lu ctr=%s nz%d",e->k,e->sid,(unsigned long)e->format,hex,nz]);
 }
 return true;
}
// Drops the entries whose texture is gone. Under gShareLock; the caller declares `dead` and `held` before its lock, so that neither an
// entry (its surface) nor a last reference to a texture is released under it.
static void sharePruneLocked(std::vector<VShare *> &dead,std::vector<id> &held) {
 const size_t gone=sharePrune(gShares,[&](VShare *e){id t=e->tex;if(t)held.push_back(t);return t!=nil;},dead);
 gSharePruned+=gone;
 for(size_t i=dead.size()-gone;i<dead.size();i++)if(dead[i]->role=='C')gShareOwn--;
}
static VShare *shareOwn(id texture) {   // the producer's entry of this texture: no lock, no walk of the table
 return objc_getAssociatedObject(texture,&kShareOwnKey);
}
static void visionShareRows(const char *when);
static void shareTick(void) {
 static double lastRows=0;
 std::vector<VShare *> dead,work;std::vector<id> held;
 {
  std::lock_guard<std::mutex> g(gShareLock);
  sharePruneLocked(dead,held);
  const double now=shareNow();
  for(VShare *e:gShares) {
   if(e->role=='C') {
    if(!e->clock.dirty && e->writes==1 && now-e->clock.lastCopy>=4.0)shareMark(e->clock,now);   // kit 58: one copy more after the first, for a write whose mark was missed (was four: White Sands' 52 textures were copied for minutes)
    if(shareDue(e->clock,now))work.push_back(e);
   } else if(shareSeqRead(e->surface)!=e->seen)work.push_back(e);
  }
 }
 for(VShare *e:work) {
  id<MTLTexture> t=e->tex;
  if(!t)continue;
  if(e->role=='C') {
   {std::lock_guard<std::mutex> g(gShareLock);shareTake(e->clock,shareNow());}
   if(shareCopyOut(e,t))gShareOuts++;else gShareFails++;
  } else {
   const uint64_t seq=shareSeqRead(e->surface);
   if(seq){if(shareCopyIn(e,t))gShareIns++;else gShareFails++;e->seen=seq;}
  }
 }
 // kit 54: after the copies, in a block of its own (the first tick's up to 24 rows took 49 s in RealityEnvironment, before its copies).
 if(shareNow()-lastRows>=60.0){lastRows=shareNow();dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionShareRows("tk");});}
}
static void shareStart(void) {
 if(gShareTimer)return;
 gShareTimer=true;
 // kit 54: USER_INITIATED (was UTILITY): a low-priority process (RealityEnvironment) gets little CPU, and the copies are what its picture waits for.
 dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0));
 dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),250*NSEC_PER_MSEC,50*NSEC_PER_MSEC);
 dispatch_source_set_event_handler(timer,^{shareTick();});
 dispatch_resume(timer);
 objc_setAssociatedObject([NSObject class],"shareTimer",(id)timer,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void visionShareRegister(id texture,MTLTextureDescriptor *d,IOSurfaceRef surface,char role) {
 if(!texture || !surface || visionOff("share"))return;
 VShare *e=[VShare new];
 e->type=(NSUInteger)d.textureType;e->format=(NSUInteger)d.pixelFormat;e->w=d.width;e->h=d.height;e->depth=d.depth;
 e->levels=d.mipmapLevelCount?d.mipmapLevelCount:1;e->array=d.arrayLength;
 if(!shareLayout(e->type,e->format,e->w,e->h,e->depth,e->levels,e->array,e->segs,&e->total)){gShareNs++;return;}
 e->tex=texture;e->key=(__bridge const void *)texture;e->surface=(IOSurfaceRef)CFRetain(surface);e->role=role;e->sid=(unsigned)IOSurfaceGetID(surface);
 if(role=='C')shareMark(e->clock,shareNow());
 std::vector<VShare *> dead;std::vector<id> held;
 std::lock_guard<std::mutex> g(gShareLock);
 if(gShares.size()>=256)sharePruneLocked(dead,held);
 if(gShares.size()<256) {
  e->k=gShareSerial++;
  gShares.push_back(e);
  if(role=='C'){objc_setAssociatedObject(texture,&kShareOwnKey,e,OBJC_ASSOCIATION_RETAIN);gShareOwn++;}
 } else gShareFull++;
 shareStart();
}
// A CPU write, or a GPU write being encoded.
static void visionShareDirty(id texture) {
 if(!texture || !gShareOwn.load())return;
 VShare *e=shareOwn(texture);
 if(!e)return;
 std::lock_guard<std::mutex> g(gShareLock);
 shareMark(e->clock,shareNow());
}
// A GPU write in this command buffer: a producer's entry is remembered on it, and marked again when the buffer has completed.
static void visionShareGpu(id buffer,id texture) {
 if(!buffer || !texture || !gShareOwn.load())return;
 NBCommandBuffer *cb=buffer;
 VShare *e=shareOwn(texture);
 if(!e)return;
 std::lock_guard<std::mutex> g(gShareLock);
 if(!cb.sharesWritten)cb.sharesWritten=[NSMutableArray array];
 if([cb.sharesWritten indexOfObjectIdenticalTo:e]==NSNotFound)[cb.sharesWritten addObject:e];
}
static void visionShareDone(id buffer) {
 NBCommandBuffer *cb=buffer;
 NSArray *written=cb.sharesWritten;   // every buffer ends here: no lock for one that wrote none (its encoding happened before its commit)
 if(!written)return;
 std::lock_guard<std::mutex> g(gShareLock);
 cb.sharesWritten=nil;
 for(VShare *e in written)shareMark(e->clock,shareNow());
}
static void visionShareRows(const char *when) {
 if(!gShareSerial.load() && !gShareNs.load())return;
 std::vector<VShare *> dead;std::vector<id> held;
 NSMutableArray<NSString *> *rows=[NSMutableArray array];
 {
  std::lock_guard<std::mutex> g(gShareLock);
  sharePruneLocked(dead,held);
  if(!visionCensusOn()) {   // kit 56: the totals only, and only when they changed
   static uint64_t last[7];
   const uint64_t now[7]={gShares.size(),gSharePruned.load(),gShareOuts.load(),gShareIns.load(),gShareFails.load(),gShareNs.load(),gShareFull.load()};
   if(!k56Changed(last,now,7))return;
  }
  [rows addObject:[NSString stringWithFormat:@"native-metal: shx tot n%zu p%llu o%llu i%llu f%llu %s",gShares.size(),(unsigned long long)gSharePruned.load(),
                   (unsigned long long)gShareOuts.load(),(unsigned long long)gShareIns.load(),(unsigned long long)gShareFails.load(),when]];
  if(gShareNs.load() || gShareFull.load())
   [rows addObject:[NSString stringWithFormat:@"native-metal: shx tot ns%llu full%llu %s",(unsigned long long)gShareNs.load(),(unsigned long long)gShareFull.load(),when]];
  int shown=0;
  for(VShare *e:gShares) {
   if(!visionCensusOn() || shown++>=24)break;
   [rows addObject:[NSString stringWithFormat:@"native-metal: shx%d %u %c m%lu/%zu f%lu b%zuK w%llu r%llu %s",e->k,e->sid,e->role,(unsigned long)e->levels,e->segs.size(),
                    (unsigned long)e->format,e->total/1024,(unsigned long long)e->writes,(unsigned long long)e->reads,when]];
  }
 }
 for(NSString *row in rows)NBLOG(@"%@",row);   // outside the lock: a row is sent to the plug-in's text line
}

static id<MTLTexture> sharedTextureOn(id<MTLDevice> device,MTLTextureDescriptor *d,IOSurfaceRef surface,bool gpu) {
 ftSharedSeen(surface);   // FrameTrace.inc
 NSString *why=nil;
 if(gpu) {
  MTLTextureDescriptor *shared=[d copy];shared.storageMode=MTLStorageModeShared;
  id<MTLTexture> texture=[device newTextureWithDescriptor:shared iosurface:surface plane:0];
  if(texture) {
   visionShareNote(d,surface,'G');
   if(visionCensusOn())NB_SHARED_NOTE(@"native-metal: stx G f%lu t%lu %lux%lu u%lx",(unsigned long)d.pixelFormat,(unsigned long)d.textureType,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.usage);
   return texture;
  }
  why=lastError();
 }
 id<MTLTexture> texture=[device newTextureWithDescriptor:d];
 if(!texture) {
  NB_SHARED_NOTE(@"native-metal: shared texture refused: type %lu format %lu %lux%lu x%lu slices, %lu samples: the device makes no texture of it (%@)",
                 (unsigned long)d.textureType,(unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,
                 (unsigned long)d.arrayLength,(unsigned long)d.sampleCount,lastError());
  return nil;
 }
 objc_setAssociatedObject(texture,&kSharedSurfaceKey,(__bridge id)surface,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 visionShareNote(d,surface,'P');
 visionShareRegister(texture,d,surface,tShareKind=='C'?'C':'H');
 if(visionCensusOn())NB_SHARED_NOTE(@"native-metal: stx P f%lu t%lu %lux%lux%lu s%lu L%lu%s",(unsigned long)d.pixelFormat,(unsigned long)d.textureType,(unsigned long)d.width,(unsigned long)d.height,
                (unsigned long)(d.arrayLength?d.arrayLength:1),(unsigned long)d.sampleCount,(unsigned long)d.mipmapLevelCount,why?" refused":"");
 return texture;
}
// What -newSharedTextureHandle answers. CoreComposite's CCMetalTextureStorage (wakeboardd's intermediate data, in the newLayer: reply) puts
// the handle into an NSXPC reply with -encodeObject:forKey:, which throws unless the class is NSSecureCoding, and the client decodes it as
// Metal's own MTLSharedTextureHandle. So the answer is the real class made with -initWithIOSurface:label: (it takes a mach port for the
// surface). Only if that refuses is the stand-in below used: it encodes, but the client cannot decode it.
@protocol NBRealSharedTextureHandle
- (id)initWithIOSurface:(IOSurfaceRef)surface label:(NSString *)label;
@end
@interface NBSharedTextureHandle : NBObject <NSSecureCoding>
@property(nonatomic) IOSurfaceRef ioSurface;
@end
@implementation NBSharedTextureHandle
+ (BOOL)supportsSecureCoding {return YES;}
- (void)encodeWithCoder:(NSCoder *)coder {[coder encodeObject:self.label forKey:@"label"];}
- (instancetype)initWithCoder:(NSCoder *)coder {self=[super init];if(self)self.label=[coder decodeObjectOfClass:NSString.class forKey:@"label"];return self;}
- (void)dealloc {if(_ioSurface)CFRelease(_ioSurface);}
@end
static uint64_t sharedDefaultRegistryID() {
 NSArray *all=MTLCopyAllDevices();
 return all.count?[all[0] registryID]:0;
}
static id sharedHandleFor(IOSurfaceRef surface,NSString *label,NSUInteger type,NSUInteger format) {
 Class real=objc_getClass("MTLSharedTextureHandle");
 id handle=real?[(id<NBRealSharedTextureHandle>)[real alloc] initWithIOSurface:surface label:label]:nil;
 if(handle) return handle;
 // Key facts first (the log keeps the start and the end of a note): why nil, the layout, the three registry IDs the check compares.
 uint64_t seen=0;
 CFStringRef *creation=(CFStringRef *)dlsym(RTLD_DEFAULT,"kIOSurfaceCreationProperties");
 CFTypeRef props=creation&&*creation?IOSurfaceCopyValue(surface,*creation):nullptr;
 id value=[(__bridge id)props isKindOfClass:[NSDictionary class]]?((__bridge NSDictionary *)props)[@"kMetalRegistryID"]:nil;
 if([value respondsToSelector:@selector(unsignedLongLongValue)])seen=[value unsignedLongLongValue];
 NB_SHARED_NOTE(@"native-metal: hdl nil cls=%d props=%d t%lu f%lu reg s%llx o%llx d%llx",real!=nil,props!=nullptr,(unsigned long)type,(unsigned long)format,
                (unsigned long long)seen,(unsigned long long)gRegistryID,(unsigned long long)sharedDefaultRegistryID());
 if(props)CFRelease(props);
 NBSharedTextureHandle *stand=[NBSharedTextureHandle new];
 stand.ioSurface=(IOSurfaceRef)CFRetain(surface);stand.label=label;
 return stand;
}
@implementation NBTexture (VisionShared)
- (BOOL)isShareable {return self.surface!=nullptr || sharedSurfaceOf(self)!=nullptr;}
- (id)newSharedTextureHandle {
 IOSurfaceRef surface=self.surface?self.surface:sharedSurfaceOf(self);
 if(!surface) {
  NB_SHARED_NOTE(@"native-metal: hdl nil surface=0 t%lu f%lu %lux%lu (texture has no surface)",(unsigned long)self.textureType,
                 (unsigned long)self.pixelFormat,(unsigned long)self.width,(unsigned long)self.height);
  return nil;
 }
 return sharedHandleFor(surface,self.label,(NSUInteger)self.textureType,(NSUInteger)self.pixelFormat);
}
@end

// ---- kit 37: Metal's load action DontCare keeps the attachment's texels (asoft-dcload=0 restores Vulkan's DONT_CARE), and each process that loaded the plug-in says
// what it did at 3 and 7 minutes.
static bool visionDcLoad(void) {static const bool on=!visionOff("dcload");return on;}
static std::atomic<int> gDcl{0};
static void visionDcLoadNote(id texture,int kind) {
 if(!visionCensusOn() || gDcl.fetch_add(1)>=6)return;
 NBTexture *t=texture;
 NBLOG(@"native-metal: dcl %d %lux%lu f%lu",kind,(unsigned long)t.width,(unsigned long)t.height,(unsigned long)t.pixelFormat);
}
static void visionPsRow(const char *when) {
 if(!visionCensusOn())return;
 const char *p=getprogname();
 NBLOG(@"native-metal: ps %s %s q%llu cb%llu rp%llu dr%llu tx%llu stx%llu pres%llu",when,p?p:"?",(unsigned long long)gPsQ.load(),(unsigned long long)gCommits.load(),
       (unsigned long long)gPasses.load(),(unsigned long long)gDraws.load(),(unsigned long long)gPsTx.load(),(unsigned long long)gSurfaceTextures.load(),(unsigned long long)gPsPres.load());
}
__attribute__((constructor)) static void visionPsStart(void) {
 static dispatch_once_t once;
 dispatch_once(&once,^{
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,180*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionPsRow("t180");});
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,420*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionPsRow("t420");});
 });
}

#include <mach/mach_time.h>
#include <os/lock.h>
// ---- kit 53: the head pose as backboardd's virtual headset input has it, to prove the route in one run. -[RSVirtualHMDInput handleEvent:]
// (RealitySimulation) is wrapped: the original is always called with the same arguments; the object's pose translation (float4 at +0x10),
// quaternion x, y, z, w (float4 at +0x20) and valid byte (+0x50) are the offsets its own code stores to.
// kit 54: the event path (backboardd's input thread) only counts, under an unfair lock, and never sends a row; a timer prints them, one
// 1 s after the first pose and then at most every 10 s while events come:
//   hmd n<calls> p<calls that stored a pose> a<mean>/<max> q<x>,<y>,<z>,<w>   age of a pose event on arrival, ms; q x1000 (q on a row of
//   hmd u<mean>/<max> f<frames>                                               its own when clipped); age when a frame applies the pose
// n, p and f count since the start, the ages since the last row; a? / u?: IOHIDEventGetTimeStamp is missing. `hmd cls1 flag<0|1|?>` when
// installed (flag: os_feature VisionVirtualPlatform/routeHIDEvents); `hmd cls0` when the class or method is not there after 120 s.
// asoft-hmdrow=0 turns the rows off.
// kit 54: with the flag off the synthetic input driver makes the key and digitizer (touch) inputs and no RSVirtualHMDInput, so pose events
// reach nothing. -[RSSyntheticNaturalInputDriver headsetDidUpdate:withFrameDescription:] is wrapped, and the first call for a driver that
// has none makes one, stores it in the driver's own _virtualHMDInput (the driver passes it every frame and releases it) and adds it to the
// driver's event forwarder. The other inputs are not touched. `hmd add ok`, or `hmd add no <reason>` with nothing changed.
// asoft-hmdadd=0 turns it off.
typedef uintptr_t (*HmdHandleFn)(id,SEL,void *);   // x0 is handed through, so a method that answers a BOOL or an object still does
typedef void (*HmdUpdateFn)(id,SEL,id,id);
typedef uint64_t (*HmdStampFn)(void *);
static HmdHandleFn gHmdOriginal;
static HmdUpdateFn gHmdUseOriginal,gHmdDriverOriginal;
static HmdStampFn gHmdStamp;
static os_unfair_lock gHmdLock=OS_UNFAIR_LOCK_INIT;
static HmdStats gHmdStats;                  // under gHmdLock
static uintptr_t visionHmdHandle(__unsafe_unretained id self,SEL _cmd,void *event) {
 const uint8_t *object=(const uint8_t *)(__bridge const void *)self;
 uint8_t before[32];memcpy(before,object+0x10,sizeof before);
 const uint8_t was=object[0x50];
 const uintptr_t result=gHmdOriginal(self,_cmd,event);
 // It stored a pose: the pose's bytes changed, or the valid byte came on (a head at rest sends the same pose again).
 const bool posed=(!was && object[0x50]) || memcmp(before,object+0x10,sizeof before)!=0;
 const uint64_t stamp=posed && gHmdStamp && event?gHmdStamp(event):0;
 float q[4];memcpy(q,object+0x20,sizeof q);
 const uint64_t now=mach_absolute_time();
 os_unfair_lock_lock(&gHmdLock);
 hmdEvent(gHmdStats,posed,q,stamp,now);
 os_unfair_lock_unlock(&gHmdLock);
 return result;
}
// The frame that applies a pose: the valid byte is set before the call, which applies the pose and clears it.
static void visionHmdUse(__unsafe_unretained id self,SEL _cmd,__unsafe_unretained id headset,__unsafe_unretained id frame) {
 if(((const uint8_t *)(__bridge const void *)self)[0x50]) {
  const uint64_t now=mach_absolute_time();
  os_unfair_lock_lock(&gHmdLock);
  hmdUse(gHmdStats,now);
  os_unfair_lock_unlock(&gHmdLock);
 }
 gHmdUseOriginal(self,_cmd,headset,frame);
}
static void visionHmdTick(void) {          // the timer's block only, never concurrent with itself
 static HmdClock clock;
 static mach_timebase_info_data_t base;
 if(!base.denom){mach_timebase_info(&base);clock.lastRow=shareNow();}
 const double msPerTick=(double)base.numer/(double)base.denom/1e6;
 const uint64_t ticks=mach_absolute_time();
 const double now=shareNow();
 HmdStats s;
 os_unfair_lock_lock(&gHmdLock);
 const bool due=hmdRowDue(clock,gHmdStats,now,ticks,msPerTick);
 if(due)s=hmdTake(gHmdStats);
 os_unfair_lock_unlock(&gHmdLock);
 if(!due)return;
 char rows[3][64];
 const int count=hmdRows(s,msPerTick,gHmdStamp!=nullptr,rows);
 for(int i=0;i<count;i++)NBLOG(@"native-metal: %s",rows[i]);
}
// ---- the driver ----
@protocol NBHidEventForwarder
- (void)addEventListener:(id)listener;
@end
static constexpr size_t kHmdForwarderAt=0x10,kHmdInputAt=0x50;   // the driver's _hidEventForwarder and _virtualHMDInput
static Ivar gHmdForwarderIvar,gHmdInputIvar;
static std::mutex gHmdAddLock;
static bool gHmdAddGaveUp;                 // under gHmdAddLock
static void visionHmdAddRow(const char *why) {   // never sent on the caller's thread
 NSString *row=why?[NSString stringWithFormat:@"native-metal: hmd add no %s",why]:@"native-metal: hmd add ok";
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{NBLOG(@"%@",row);});
}
static Ivar visionHmdIvar(Class cls,size_t offset,const char *name,const char *type) {
 unsigned count=0;Ivar found=nullptr;
 Ivar *ivars=class_copyIvarList(cls,&count);
 for(unsigned i=0;i<count;i++) {
  const char *n=ivar_getName(ivars[i]),*e=ivar_getTypeEncoding(ivars[i]);
  if(ivar_getOffset(ivars[i])==(ptrdiff_t)offset && n && !strcmp(n,name) && e && !strcmp(e,type))found=ivars[i];
 }
 free(ivars);
 return found;
}
static void visionHmdDriverUpdate(__unsafe_unretained id self,SEL _cmd,__unsafe_unretained id headset,__unsafe_unretained id frame);
// The first frame of a driver without the input (on the frame's thread, after the original: the only reader of the ivar each frame).
static __attribute__((noinline)) void visionHmdAdd(id driver) {
 std::lock_guard<std::mutex> g(gHmdAddLock);
 if(gHmdAddGaveUp || object_getIvar(driver,gHmdInputIvar))return;
 const char *why=nullptr;
 id forwarder=object_getIvar(driver,gHmdForwarderIvar),input=nil;
 if(!forwarder)why="nofwd";
 else if(strcmp(object_getClassName(forwarder),"RSHIDEventForwarder"))why="fwdclass";
 else if(![forwarder respondsToSelector:@selector(addEventListener:)])why="fwdsel";
 else if(!(input=[[objc_getClass("RSVirtualHMDInput") alloc] init]))why="init";
 if(why) {       // nothing changed: the original goes back and no later frame tries
  gHmdAddGaveUp=true;
  Method method=class_getInstanceMethod(object_getClass(driver),sel_registerName("headsetDidUpdate:withFrameDescription:"));
  if(method && method_getImplementation(method)==(IMP)visionHmdDriverUpdate)method_setImplementation(method,(IMP)gHmdDriverOriginal);
  visionHmdAddRow(why);
  return;
 }
 object_setIvarWithStrongDefault(driver,gHmdInputIvar,input);   // +1 for the ivar, which the driver's .cxx_destruct releases
 // -addEventListener: takes the lock -processEvent: holds over the listeners: from another queue, so that the frame never waits for it.
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
  [(id<NBHidEventForwarder>)forwarder addEventListener:input];
  visionHmdAddRow(nullptr);
 });
}
static void visionHmdDriverUpdate(__unsafe_unretained id self,SEL _cmd,__unsafe_unretained id headset,__unsafe_unretained id frame) {
 gHmdDriverOriginal(self,_cmd,headset,frame);
 if(*(void *const *)((const uint8_t *)(__bridge const void *)self+kHmdInputAt))return;   // every later frame ends here
 visionHmdAdd(self);
}
// The class's own method only: an inherited one is another class's too.
static Method visionHmdMethod(Class cls,const char *name) {
 const SEL selector=sel_registerName(name);
 unsigned count=0;Method method=nullptr;
 Method *methods=class_copyMethodList(cls,&count);
 for(unsigned i=0;i<count;i++)if(sel_isEqual(method_getName(methods[i]),selector))method=methods[i];
 free(methods);
 return method;
}
static bool visionHmdUpdateShape(Method method) {   // -(void)headsetDidUpdate:(id) withFrameDescription:(id)
 if(!method || method_getNumberOfArguments(method)!=4)return false;
 char result[8]={},first[8]={},second[8]={};
 method_getReturnType(method,result,sizeof result);method_getArgumentType(method,2,first,sizeof first);method_getArgumentType(method,3,second,sizeof second);
 return result[0]=='v' && first[0]=='@' && second[0]=='@';
}
static void visionHmdAddInstall(Class input,char flag) {
 if(flag=='1')return;   // the driver makes its own
 if(flag!='0'){visionHmdAddRow("flag?");return;}
 Class cls=objc_getClass("RSSyntheticNaturalInputDriver");
 if(!cls){visionHmdAddRow("class");return;}
 Method method=visionHmdMethod(cls,"headsetDidUpdate:withFrameDescription:");
 if(!visionHmdUpdateShape(method)){visionHmdAddRow("shape");return;}
 gHmdForwarderIvar=visionHmdIvar(cls,kHmdForwarderAt,"_hidEventForwarder","@\"RSHIDEventForwarder\"");
 gHmdInputIvar=visionHmdIvar(cls,kHmdInputAt,"_virtualHMDInput","@\"RSVirtualHMDInput\"");
 if(!gHmdForwarderIvar){visionHmdAddRow("fwdivar");return;}
 if(!gHmdInputIvar || !class_getInstanceMethod(cls,sel_registerName("virtualHMDInput"))){visionHmdAddRow("ivar");return;}
 if(!class_getInstanceMethod(input,sel_registerName("handleEvent:"))){visionHmdAddRow("listener");return;}
 gHmdDriverOriginal=(HmdUpdateFn)method_getImplementation(method);   // kept before the swap: a frame may come at once
 method_setImplementation(method,(IMP)visionHmdDriverUpdate);
}
// True when there is nothing left to try: installed, or the method is of a shape this wrapper must not stand in for.
static bool visionHmdInstall(void) {
 Class cls=objc_getClass("RSVirtualHMDInput");
 if(!cls)return false;
 Method method=visionHmdMethod(cls,"handleEvent:");
 if(!method)return false;
 char result[8]={},argument[8]={};
 method_getReturnType(method,result,sizeof result);method_getArgumentType(method,2,argument,sizeof argument);
 if(!result[0] || !strchr("vBcCsSiIlLqQ@^",result[0]) || (argument[0]!='@' && argument[0]!='^') || method_getNumberOfArguments(method)!=3 ||
    class_getInstanceSize(cls)<0x51) {NBLOG(@"native-metal: hmd cls1 shape? %c%c",result[0]?result[0]:'-',argument[0]?argument[0]:'-');return true;}
 typedef bool (*FeatureFn)(const char *,const char *);
 FeatureFn feature=(FeatureFn)dlsym(RTLD_DEFAULT,"_os_feature_enabled_impl");
 const char flag=feature?(feature("VisionVirtualPlatform","routeHIDEvents")?'1':'0'):'?';
 if(!visionOff("hmdrow")) {
  gHmdStamp=(HmdStampFn)dlsym(RTLD_DEFAULT,"IOHIDEventGetTimeStamp");
  gHmdOriginal=(HmdHandleFn)method_getImplementation(method);   // kept before the swap: a call may come at once
  method_setImplementation(method,(IMP)visionHmdHandle);
  Method use=visionHmdMethod(cls,"headsetDidUpdate:withFrameDescription:");
  if(visionHmdUpdateShape(use)) {
   gHmdUseOriginal=(HmdUpdateFn)method_getImplementation(use);
   method_setImplementation(use,(IMP)visionHmdUse);
  }
  dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
  dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,0),500*NSEC_PER_MSEC,100*NSEC_PER_MSEC);
  dispatch_source_set_event_handler(timer,^{visionHmdTick();});
  dispatch_resume(timer);
  objc_setAssociatedObject([NSObject class],"hmdTimer",(id)timer,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  NBLOG(@"native-metal: hmd cls1 flag%c",flag);
 }
 if(!visionOff("hmdadd"))visionHmdAddInstall(cls,flag);
 return true;
}
// RealitySimulation may load after the plug-in, and a row reaches nobody before the device is made (the problem hook): every 250 ms.
static void visionHmdTry(double began) {
 if(visionOff("hmdrow") && visionOff("hmdadd"))return;
 const bool heard=native_bridge_metal_problem_hook!=nullptr;
 if(heard && visionHmdInstall())return;
 if(CFAbsoluteTimeGetCurrent()-began>=120.0){if(heard)NBLOG(@"native-metal: hmd cls0");return;}
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,250*NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionHmdTry(began);});
}
__attribute__((constructor)) static void visionHmdStart(void) {
 const char *program=getprogname();
 if(!program || strcmp(program,"backboardd"))return;
 const double began=CFAbsoluteTimeGetCurrent();
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,250*NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionHmdTry(began);});
}

#include <mach-o/dyld.h>
// ---- kit 55: one switch and three rows, in backboardd only, to settle two faults in one run.
// asoft-occl=0 turns RealityKit's occlusion culling off (default: culling untouched). CoreRE (24N120) reads the byte
// OcclusionCullingFeatureFlags::isOcclusionCullingEnabled()::gOcclusionCullingEnabled on every OcclusionCullingSystem::update, and its
// only other writer is that function's dispatch_once block, which stores the default com.apple.re.enableOcclusionCulling when there is one
// (read through -[NSUserDefaults standardUserDefaults]). Both are set: the default in the registration domain (no file is written), for a
// block that has not run yet, and the byte itself, for one that has; the byte is looked at again every 10 s. One row: `occl off was<n>
// once<0|1>`, or `occl fail <reason>` with nothing written.
// asoft-occl=2 (automatic): culling is untouched, default included, until ark_* draws have been seen and then stop for two whole windows
// (k55AutoWindow, ShareLogic.inc) and an occ sample row has gone out in that state, or 30 s more; then as =0, the one row being
// `occl auto t<n>`. It counts the ark_* draws also with asoft-arkrow=0.
// Rows, every 10 s (all from one utility-queue timer, never from a render thread; "t" counts the windows):
//   occ t<n> d<query draws> s<command buffers sampled> q<instances in them>
//   occ t<n> cpu<non-zero>/<bytes> gpu<non-zero>/<bytes>   the result bytes as the CPU reads the buffer itself after the buffer completed
//     (cpu priv: private storage, not read), and as a blit copy at the pass's end has them
//   occ t<n> m<storage mode> L<length> o<offset> e<samples lost>
//   ark t<n> <name><draws> ... tot<draws>   asoft-arkrow=0 off; asoft-occrow=0 off
//   ico hdr t<n> n<sampled> d<draws>   then per texture: ico<k> <fn> b<blend> f<format> <w>x<h> l<levels>
//   ico<k> <t<slot>|u> w<R|B|P|C|-> g<chain made> s<surface> r<repair skipped> c<level 0,1,2>   (0 zero, k opaque black, x other, - none)
//     off unless asoft-icorow=1 (kit 56)
// kit 56: without the census the occ and ark rows go out only while ark_* draws were seen in the last 5 minutes, once a minute (and in the
// window they appear, and, under asoft-occl=2, in every window without one): the ark counts add up between rows, the occ sample too.
static const uint64_t kK55CullByte=0x1ec055080ull,kK55OnceToken=0x1ed8a1150ull,kK55AdrpAt=0x1d3ed4378ull,kK55LdrbAt=0x1d3ed437cull;
static const size_t kK55OccMost=16384;
static const int kK55IcoMost=12,kK55IcoOtherMost=4;
@interface VK55Occ : NSObject {
@public
 NBBuffer *buffer[4],*copy[4];NSUInteger offset[4],length[4];bool dirty[4];int n;uint64_t instances;
}
@end
@implementation VK55Occ
@end
@interface VK55Ico : NSObject {
@public
 NBTexture *texture;unsigned fn,format,w,h,levels,window;int k,slot;bool blend,surface,skipped;char wrote,made;
}
@end
@implementation VK55Ico
@end
static std::mutex gK55Lock;
static std::atomic<uint64_t> gK55ArkN[kK55Arks+1],gK55OccDraws,gK55IcoDraws;
static std::atomic<int> gK55IcoCount;static std::atomic<unsigned> gK55IcoWindow{1};
static int gK55IcoOther;                                    // under gK55Lock
static NSMutableArray<VK55Ico *> *gK55IcoPending;           // under gK55Lock
static std::atomic<double> gK55OccNext;
static std::atomic<bool> gK56OccLive{false};   // the query results are sampled (kit 56)
static struct {uint64_t samples,instances,cpuNz,cpuN,gpuNz,gpuN,lost,length,offset;int mode;bool priv;} gK55OccSum;   // under gK55Lock
static unsigned visionK55Rows() {   // 1 occ, 2 ark, 4 ico; 0 outside backboardd
 static const unsigned on=[]{
  const char *p=getprogname();
  if(!p || strcmp(p,"backboardd"))return 0u;
  return (visionOff("occrow")?0u:1u)|(visionOff("arkrow")?0u:2u)|(visionIcoOn()?4u:0u);
 }();
 return on;
}
static int visionK55Occl() {   // 0 culling untouched, 1 off from the start (asoft-occl=0), 2 automatic (asoft-occl=2); backboardd only
 static const int mode=[]{
  const char *p=getprogname();
  if(!p || strcmp(p,"backboardd"))return 0;
  return visionOff("occl")?1:visionToken("asoft-occl=2")?2:0;
 }();
 return mode;
}
static void visionK55Pipe(MTLRenderPipelineDescriptor *d,id state) {
 const unsigned on=visionK55Rows();
 const bool automatic=visionK55Occl()==2;
 if((!on && !automatic) || !d || ![state isKindOfClass:[NBRenderPipeline class]])return;
 uint32_t kind=k55Kind(d.fragmentFunction.name.UTF8String,d.vertexFunction.name.UTF8String,d.colorAttachments[0].blendingEnabled);
 if(!(on&1))kind&=~kK55Occ;
 if(!(on&3) && !automatic)kind&=~(0xfu<<kK55ArkShift);   // the occ rows go by the ark draws too (kit 56)
 if(!(on&4))kind&=~((0xfu<<kK55IcoShift)|kK55Blend);
 ((NBRenderPipeline *)state).k55=kind;
}
static void visionK55IcoTake(id object,int slot,unsigned fn,bool blend) {
 if(![object isKindOfClass:[NBTexture class]])return;
 NBTexture *t=object;
 const unsigned window=gK55IcoWindow.load();
 if(t.k55win==window || gK55IcoCount.load()>=kK55IcoMost)return;
 const int shape=k55Shape((unsigned long)[(id<MTLTexture>)t textureType],t.width,t.height,[(id<MTLTexture>)t sampleCount]);
 if(!shape)return;
 std::lock_guard<std::mutex> g(gK55Lock);
 if(t.k55win==window || gK55IcoCount.load()>=kK55IcoMost || (shape==2 && gK55IcoOther>=kK55IcoOtherMost))return;
 t.k55win=window;
 if(shape==2)gK55IcoOther++;
 VK55Ico *s=[VK55Ico new];
 NBTexture *root=t;   // a view's writes are its parent's
 for(int i=0;i<4 && [(id)root.parent isKindOfClass:[NBTexture class]];i++)root=(NBTexture *)root.parent;
 s->texture=t;s->fn=fn;s->blend=blend;s->slot=slot;s->k=gK55IcoCount.fetch_add(1);s->window=window;
 s->format=(unsigned)t.pixelFormat;s->w=(unsigned)t.width;s->h=(unsigned)t.height;s->levels=(unsigned)t.mipmapLevelCount;
 s->wrote=root.k55w?root.k55w:'-';s->made=root.k55g;s->surface=root.surface!=nullptr;
 VMipL *l=objc_getAssociatedObject(root,"mipl");
 if(l)@synchronized(l){s->skipped=l->dirty0 && !l->explicit_ && l->rt;}
 if(!gK55IcoPending)gK55IcoPending=[NSMutableArray array];
 [gK55IcoPending addObject:s];
}
// Called by a draw whose pipeline is marked (the only cost of every other draw is that test).
static void visionK55Draw(id encoder,NSUInteger instances) {
 NBRenderEncoder *e=(NBRenderEncoder *)encoder;
 const uint32_t kind=e.k55;
 const unsigned ark=(kind>>kK55ArkShift)&0xf,ico=(kind>>kK55IcoShift)&0xf;
 if(ark){gK55ArkN[ark]++;if(!gK56OccLive.load(std::memory_order_relaxed))gK56OccLive=true;}
 if((kind&kK55Occ) && gK56OccLive.load(std::memory_order_relaxed)) {
  gK55OccDraws++;
  NBCommandBuffer *cb=e.commandBuffer;
  NBBuffer *buffer=(NBBuffer *)e->k55fb;
  const NSUInteger offset=e->k55fo;
  VK55Occ *s=cb.k55occ;
  if(!s) {   // at most one command buffer a second
   const double now=shareNow();double next=gK55OccNext.load();
   if(now>=next && gK55OccNext.compare_exchange_strong(next,now+1.0)){s=[VK55Occ new];cb.k55occ=s;}
  }
  if(s && buffer && offset<buffer.length) {
   std::lock_guard<std::mutex> g(gK55Lock);
   s->instances+=instances?instances:1;
   int i=0;
   while(i<s->n && !(s->buffer[i]==buffer && s->offset[i]==offset))i++;
   if(i==s->n && s->n<4){s->buffer[i]=buffer;s->offset[i]=offset;s->n++;}
   if(i<s->n)s->dirty[i]=true;
  }
 }
 if(ico) {
  gK55IcoDraws++;
  if(gK55IcoCount.load()<kK55IcoMost) {
   const bool blend=(kind&kK55Blend)!=0;
   for(int i=0;i<8;i++)if(e->k55tex[i])visionK55IcoTake(e->k55tex[i],i,ico,blend);
   for(int i=0;i<6;i++)if(e->k55use[i])visionK55IcoTake(e->k55use[i],-1,ico,blend);
  }
 }
}
// At the end of an encoder: the result bytes its query draws wrote are copied, in the same command buffer.
static void visionK55AfterPass(id encoder) {
 NBCommandBuffer *cb=((NBEncoder *)encoder).commandBuffer;
 VK55Occ *s=cb.k55occ;
 if(!s)return;
 int which[4],count=0;
 {std::lock_guard<std::mutex> g(gK55Lock);
  for(int i=0;i<s->n;i++)if(s->dirty[i]){s->dirty[i]=false;which[count++]=i;}}   // cleared before the blit: its own end comes back here
 if(!count)return;
 NBBuffer *made[4];
 for(int j=0;j<count;j++) {
  const int i=which[j];
  size_t n=s->buffer[i].length-s->offset[i];
  if(n>kK55OccMost)n=kK55OccMost;
  n&=~(size_t)3;
  made[j]=n?(NBBuffer *)[(id<MTLDevice>)gDeviceObject newBufferWithLength:n options:MTLResourceStorageModeShared]:nil;
  s->copy[i]=made[j];s->length[i]=n;
 }
 id<MTLBlitCommandEncoder> blit=[(id<MTLCommandBuffer>)cb blitCommandEncoder];
 if(!blit)return;
 for(int j=0;j<count;j++)if(made[j]) {
  const int i=which[j];
  [blit copyFromBuffer:(id<MTLBuffer>)s->buffer[i] sourceOffset:s->offset[i] toBuffer:(id<MTLBuffer>)made[j] destinationOffset:0 size:s->length[i]];
 }
 [blit endEncoding];
}
// From -finish, when the GPU is done.
static void visionK55Done(id buffer) {
 NBCommandBuffer *cb=buffer;
 VK55Occ *s=cb.k55occ;
 if(!s)return;
 cb.k55occ=nil;
 const bool failed=cb.failedLocally || ((id<MTLCommandBuffer>)cb).error!=nil;
 std::lock_guard<std::mutex> g(gK55Lock);
 if(failed || !s->n){gK55OccSum.lost++;return;}
 gK55OccSum.samples++;gK55OccSum.instances+=s->instances;
 for(int i=0;i<s->n;i++) {
  if(!s->copy[i])continue;
  const size_t n=s->length[i];
  const MTLStorageMode mode=((id<MTLBuffer>)s->buffer[i]).storageMode;
  gK55OccSum.mode=(int)mode;gK55OccSum.length=s->buffer[i].length;gK55OccSum.offset=s->offset[i];
  const uint8_t *cpu=mode==MTLStorageModePrivate?nullptr:(const uint8_t *)s->buffer[i].contents;
  if(cpu){gK55OccSum.cpuNz+=k55NonZero(cpu+s->offset[i],n);gK55OccSum.cpuN+=n;} else gK55OccSum.priv=true;
  if(const uint8_t *gpu=(const uint8_t *)s->copy[i].contents){gK55OccSum.gpuNz+=k55NonZero(gpu,n);gK55OccSum.gpuN+=n;}
 }
}
// The timer's thread: the centre texel of levels 0, 1 and 2 of each texture taken, by a command buffer on a queue of the plug-in's own.
static void visionK55IcoRead() {
 NSArray<VK55Ico *> *list;
 {std::lock_guard<std::mutex> g(gK55Lock);list=gK55IcoPending;gK55IcoPending=nil;}
 if(!list.count || !native_bridge_metal_problem_hook)return;
 static id<MTLCommandQueue> queue;
 if(!queue)queue=[(id<MTLDevice>)gDeviceObject newCommandQueue];
 for(VK55Ico *s in list) {
  int bw=1,bh=1;
  const size_t bpb=visionReadShape(s->format,&bw,&bh);
  char c[4]={'-','-','-',0};
  // A surface-backed texture is not read: a blit of one counts as a write of its surface here.
  if(queue && bpb && bpb<=16 && !s->surface && !sharedDepthStencil(s->format)) {
   const unsigned levels=s->levels<3?s->levels:3;
   id<MTLBuffer> texels=[(id<MTLDevice>)gDeviceObject newBufferWithLength:48 options:MTLResourceStorageModeShared];
   id<MTLCommandBuffer> cb=texels?[queue commandBuffer]:nil;
   id<MTLBlitCommandEncoder> blit=cb?[cb blitCommandEncoder]:nil;
   if(blit) {
    memset(texels.contents,0,48);
    for(unsigned l=0;l<levels;l++) {
     const unsigned lw=std::max(s->w>>l,1u),lh=std::max(s->h>>l,1u);
     const unsigned x=(lw/2)/(unsigned)bw*(unsigned)bw,y=(lh/2)/(unsigned)bh*(unsigned)bh;
     [blit copyFromTexture:(id<MTLTexture>)s->texture sourceSlice:0 sourceLevel:l sourceOrigin:MTLOriginMake(x,y,0)
                sourceSize:MTLSizeMake(std::min<unsigned>((unsigned)bw,lw-x),std::min<unsigned>((unsigned)bh,lh-y),1) toBuffer:texels destinationOffset:16*l
    destinationBytesPerRow:16 destinationBytesPerImage:16];
    }
    [blit endEncoding];[cb commit];[cb waitUntilCompleted];
    const bool rgba8=s->format==70 || s->format==71 || s->format==80 || s->format==81;
    for(unsigned l=0;l<levels;l++)c[l]=cb.error?'!':k55Texel((const uint8_t *)texels.contents+16*l,bpb,rgba8);
   }
  }
  char slot[8];if(s->slot<0)strlcpy(slot,"u",sizeof slot);else snprintf(slot,sizeof slot,"t%d",s->slot);
  NBLOG(@"native-metal: ico%d %s b%d f%u %ux%u l%u",s->k,k55IcoName(s->fn),s->blend?1:0,s->format,s->w,s->h,s->levels);
  NBLOG(@"native-metal: ico%d v%u %s w%c g%d s%d r%d c%s",s->k,s->window,slot,s->wrote,s->made?1:0,s->surface?1:0,s->skipped?1:0,c);
 }
}
static bool visionK55OccRows(unsigned window) {   // true: a row with sampled result bytes was sent
 const uint64_t draws=gK55OccDraws.exchange(0);
 decltype(gK55OccSum) s;
 {std::lock_guard<std::mutex> g(gK55Lock);s=gK55OccSum;gK55OccSum={};}
 NBLOG(@"native-metal: occ t%u d%llu s%llu q%llu",window,(unsigned long long)draws,(unsigned long long)s.samples,(unsigned long long)s.instances);
 if(!s.samples && !s.lost)return false;
 if(s.priv && !s.cpuN)NBLOG(@"native-metal: occ t%u cpu priv gpu%llu/%llu",window,(unsigned long long)s.gpuNz,(unsigned long long)s.gpuN);
 else NBLOG(@"native-metal: occ t%u cpu%llu/%llu gpu%llu/%llu",window,(unsigned long long)s.cpuNz,(unsigned long long)s.cpuN,(unsigned long long)s.gpuNz,(unsigned long long)s.gpuN);
 NBLOG(@"native-metal: occ t%u m%d L%llu o%llu e%llu",window,s.mode,(unsigned long long)s.length,(unsigned long long)s.offset,(unsigned long long)s.lost);
 return s.samples!=0;
}
static void visionK55ArkTick(unsigned window,bool say,bool keep,uint64_t *arkDraws,uint64_t *allDraws) {
 static uint64_t lastDraws,lastSkipped;static uint32_t ever;
 static uint64_t sum[kK55Arks+1],sumAll;   // since the last row
 uint64_t now[kK55Arks+1]={0};
 *arkDraws=0;
 for(unsigned i=1;i<=kK55Arks;i++){now[i]=gK55ArkN[i].exchange(0);*arkDraws+=now[i];if(now[i])ever|=1u<<i;}
 const uint64_t draws=gDraws.load(),skipped=gPskip.load();
 const uint64_t total=(draws-lastDraws)+(skipped-lastSkipped);
 lastDraws=draws;lastSkipped=skipped;
 *allDraws=total;
 for(unsigned i=1;i<=kK55Arks;i++)sum[i]+=now[i];
 sumAll+=total;
 if(say) {
  char rows[6][48];
  const int n=k55ArkRows(sum,ever,sumAll,window,rows);
  for(int i=0;i<n;i++)NBLOG(@"native-metal: %s",rows[i]);
 }
 if(say || !keep){for(unsigned i=1;i<=kK55Arks;i++)sum[i]=0;sumAll=0;}
}
// The culling switch. Answers true once there is nothing left to try (its one row said).
static uint8_t *gK55CullByte;
static bool visionK55Cull(double began,unsigned autoWindow) {   // autoWindow: the window asoft-occl=2 fired in, else 0
 static bool registered=false;
 if(!registered) {
  registered=true;
  [[NSUserDefaults standardUserDefaults] registerDefaults:@{@"com.apple.re.enableOcclusionCulling":@NO}];
 }
 const char *fail=nullptr;
 intptr_t slide=0;bool found=false;
 for(uint32_t i=0;i<_dyld_image_count();i++) {
  const char *name=_dyld_get_image_name(i);
  if(name && strstr(name,"/CoreRE.framework/CoreRE")){slide=_dyld_get_image_vmaddr_slide(i);found=true;break;}
 }
 if(!found) {
  if(CFAbsoluteTimeGetCurrent()-began<120.0)return false;
  fail="noimage";
 }
 static uint8_t was;static int once;static bool written=false;
 if(!fail && !written) {
  const uint32_t adrp=*(const uint32_t *)(uintptr_t)(kK55AdrpAt+slide),ldrb=*(const uint32_t *)(uintptr_t)(kK55LdrbAt+slide);
  if(!k55ReadsByte(adrp,kK55AdrpAt,ldrb,kK55CullByte))fail="code";
  else {
   uint8_t *byte=(uint8_t *)(uintptr_t)(kK55CullByte+slide);
   was=*(volatile uint8_t *)byte;
   once=*(const volatile int64_t *)(uintptr_t)(kK55OnceToken+slide)==-1?1:0;
   if(was>1)fail="value";
   else {*(volatile uint8_t *)byte=0;gK55CullByte=byte;written=true;}
  }
 }
 if(!native_bridge_metal_problem_hook)return false;   // a row reaches nobody before the device is made
 if(fail)NBLOG(@"native-metal: occl fail %s",fail);
 else if(autoWindow)NBLOG(@"native-metal: occl auto t%u",autoWindow);
 else NBLOG(@"native-metal: occl off byte was%u once%d",was,once);
 return true;
}
static void visionK55Tick(double began) {   // the timer's block only, every 250 ms
 static unsigned tick;static bool culled=false;
 tick++;
 const bool census=visionCensusOn();
 if(census)gK56OccLive=true;
 static K55Auto watch;static unsigned autoWindow=0;static double autoBegan=0;
 const int occl=visionK55Occl();
 const bool cull=occl==1 || autoWindow!=0;
 if(cull && !culled)culled=visionK55Cull(autoWindow?autoBegan:began,autoWindow);
 if(cull && tick%40==0 && gK55CullByte && *(volatile uint8_t *)gK55CullByte) {
  *(volatile uint8_t *)gK55CullByte=0;
  NBLOG(@"native-metal: occl again t%u",tick/40);
 }
 const unsigned on=visionK55Rows();
 if((!on && occl!=2) || !gDeviceObject)return;
 if((on&4) && tick%4==0)visionK55IcoRead();
 if(!native_bridge_metal_problem_hook)return;
 if(tick%40==0) {
  static K56Arks recent;
  bool arkNow=false;
  for(unsigned i=1;i<=kK55Arks;i++)if(gK55ArkN[i].load())arkNow=true;
  const K56Window w=k56ArkWindow(recent,tick/40,arkNow,occl==2 && watch.drawn && !watch.fired && !arkNow,census);
  gK56OccLive=w.live;
  const bool sampleSent=(on&1) && w.print && visionK55OccRows(tick/40);
  // asoft-occl=2 waits for a sample row of the window it is counting: an unsaid window's sample is not carried into the next one's.
  if(occl==2 && !w.print){std::lock_guard<std::mutex> g(gK55Lock);gK55OccSum={};gK55OccDraws=0;}
  uint64_t ark=0,all=0;
  if((on&3) || occl==2)visionK55ArkTick(tick/40,(on&2)!=0 && w.print,w.live,&ark,&all);
  // The write itself is the next tick's (250 ms on), after this window's rows.
  if(occl==2 && k55AutoWindow(watch,ark,all,sampleSent)){autoWindow=tick/40;autoBegan=CFAbsoluteTimeGetCurrent();}
 }
 if((on&4) && tick%120==0) {
  NBLOG(@"native-metal: ico hdr v%u n%d d%llu",gK55IcoWindow.load(),gK55IcoCount.load(),(unsigned long long)gK55IcoDraws.exchange(0));
  std::lock_guard<std::mutex> g(gK55Lock);
  gK55IcoWindow++;gK55IcoCount=0;gK55IcoOther=0;
 }
}
__attribute__((constructor)) static void visionK55Start(void) {
 const char *program=getprogname();
 if(!program || strcmp(program,"backboardd"))return;
 const double began=CFAbsoluteTimeGetCurrent();
 dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
 dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,0),250*NSEC_PER_MSEC,50*NSEC_PER_MSEC);
 dispatch_source_set_event_handler(timer,^{@autoreleasepool{visionK55Tick(began);}});
 dispatch_resume(timer);
 objc_setAssociatedObject([NSObject class],"k55Timer",(id)timer,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
// kit 56: one row (more where it does not fit) from each of the three processes a run is about, saying what ran: the kit, and the words
// that are on or off against the default.
static void visionK56Say(double began) {
 if(!gDeviceObject || !native_bridge_metal_problem_hook) {
  if(CFAbsoluteTimeGetCurrent()-began<120.0)dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionK56Say(began);});
  return;
 }
 const char *words[16];int n=0;
 if(visionOn("census"))words[n++]="census";
 if(visionDiag())words[n++]="diag";
 if(visionProbeOn())words[n++]="probe";
 if(visionIcoOn())words[n++]="icorow";
 if(visionOff("occl"))words[n++]="occl=0";
 if(visionToken("asoft-occl=2"))words[n++]="occl=2";
 static const char *const off[][2]={{"share","share=0"},{"pnull","pnull=0"},{"mipfix","mipfix=0"},{"dcload","dcload=0"},{"hmdrow","hmdrow=0"},
                                    {"hmdadd","hmdadd=0"},{"occrow","occrow=0"},{"arkrow","arkrow=0"},
                                    {"breakthrough","breakthrough=0"}};
 for(const auto &o:off)if(visionOff(o[0]) && n<16)words[n++]=o[1];
 char rows[4][48];
 const int count=k56KitRows(words,n,rows);
 for(int i=0;i<count;i++)NBLOG(@"native-metal: %s",rows[i]);
}
__attribute__((constructor)) static void visionK56Start(void) {
 const char *p=getprogname();
 if(!p || (strcmp(p,"backboardd") && strcmp(p,"wakeboardd") && strcmp(p,"RealityEnvironment")))return;
 const double began=CFAbsoluteTimeGetCurrent();
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{visionK56Say(began);});
}
