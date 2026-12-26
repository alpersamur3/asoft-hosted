
// ---- the frame trace and the empty-present fill (FrameTraceLogic.inc has the plain part; appended behind Passthrough.inc) ----
// asoft-frametrace=1: a ring of per-command-buffer records in backboardd and wakeboardd, sent as rows (frametrace.py reads them).
// A dump is sent
//   - once by itself: wakeboardd sees three different display pictures come back in order within 200 ms with no new client picture
//     (FrameTraceLogic.inc, Screen.trio), 180 s after its first command buffer or later;
//   - at set times: asoft-frametrace-at=A[,B[,C]], seconds after a process's first command buffer, 60 s apart or more. Nothing on the host can reach the
//     plug-in while the guest runs, so these are the way to ask: drag around those times.
// A dump of one process dumps the other (Darwin notification). Rows: 40 (wakeboardd) + 90 (backboardd) records a dump, four dumps at
// most; "on", and the totals (S, P, C, W rows) 20 s after the first command buffer and every minute after, eight times: under 700 rows
// of the kernel's 2000 a boot.
// asoft-framefill=1 (backboardd): a present with nothing drawn since the last one gets the last drawn picture copied into the next
// swapchain picture before its event is signalled, so the compositor cannot show that picture's old content.
//   - by the condition: wakeboardd saw an older display picture come back ten times within a second (180 s after its first command
//     buffer or later, 20 s apart): the records, and backboardd's bound bytes of its newest frames (Fb<d>Q/E/d/g/v, FrameTraceLogic.inc).
// asoft-nolatelatch=1 (backboardd, a test, off by default): CoreRE's anchor late latch is asked off.
// The repair, on unless asoft-stale=0 (no trace needed): backboardd stamps a swapchain picture's surface (AsoftStamp) at every write of
// it, and wakeboardd, asked to composite a picture whose stamp has not changed since it last composited it, composites the last new one
// (asoft_ft::Stale). No GPU work: another texture is bound. Writes that stamp: a render pass into it (colour or resolve) that draws or
// does not load, a blit's destination, a texture a kernel may write. With the stamps wrong the worst is today's picture or the last new
// one, and ten seconds of nothing but old ones turns the repair off.
#include <notify.h>
#include <libkern/OSCacheControl.h>
#include <objc/runtime.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <sys/time.h>
#include <deque>
#include <memory>
@interface VFt : NSObject {
@public
 asoft_ft::Rec rec;
 id<MTLTexture> target,source;
 uint8_t replaced;
}
@end
@implementation VFt
@end
static std::mutex gFtLock;
static asoft_ft::Ring *gFtRing;
static asoft_ft::Screen gFtScreen;
static asoft_ft::Present gFtPresent;
static std::map<uint32_t,id<MTLTexture>> &gFtLinks=*new std::map<uint32_t,id<MTLTexture>>();
static std::set<uint32_t> &gFtShared=*new std::set<uint32_t>();   // surfaces a shared texture of this process was made over
static std::mutex gFtSharedLock;
static uint32_t gFtEmpty,gFtFills,gFtWaited,gFtFailed,gFtHoles,gFtLoops,gFtDumps,gFtLastDump,gFtFirst;
static std::atomic<uint32_t> gFtPasses,gFtNoColour,gFtNarrow,gFtNotLink,gFtTaken,gFtCommits,gFtSignals,gFtPlain,gFtBlits,gFtComputes,gFtHostSets;
static thread_local bool tFtFilling;
static bool gFtAutoDone;
static int ftProc() {static const int p=!strcmp(getprogname(),"backboardd")?'b':!strcmp(getprogname(),"wakeboardd")?'w':0;return p;}
static uint32_t ftMs() {
 static const mach_timebase_info_data_t tb=[]{mach_timebase_info_data_t t={1,1};mach_timebase_info(&t);return t;}();
 return (uint32_t)(mach_absolute_time()*tb.numer/tb.denom/1000000u);
}
static bool ftTracing() {static const bool on=ftProc() && visionOn("frametrace");return on;}
static bool ftFilling() {static const bool on=ftProc()=='b' && visionOn("framefill");return on;}
static bool ftRepairing() {static const bool on=ftProc() && !visionOff("stale");return on;}
static bool ftActive() {return ftTracing() || ftFilling() || ftRepairing();}
// ---- what backboardd bound (FrameTraceLogic.inc, slotRows) ----
static bool ftSlots() {static const bool on=ftProc()=='b' && ftTracing();return on;}
// asoft-nolatelatch=1 (off by default, a test): CoreRE is told through its own preference not to move dragged things after encoding.
// Fb0g rows with e>0 and e of Fb0E say whether it patched; nothing proves yet that the late latch is the cause.
static void ftLateLatch() {
 static std::once_flag once;
 std::call_once(once,[]{
  if(ftProc()!='b' || !visionOn("nolatelatch"))return;
  [[NSUserDefaults standardUserDefaults] registerDefaults:@{@"enableAnchorLateLatching":@NO,@"com.apple.re.enableAnchorLateLatching":@NO}];
  shareSay(@"native-metal: Fb0L anchor latelatch asked off");
 });
}
// Tests, both off by default, asked through CoreRE's own preferences before it reads them (at the plug-in's load):
// asoft-carefull=1: CoreRE's CA layer renderer (the windows' contents) updates and draws every component every frame, without its
// selective update, selective render and dirty regions. A suspect for the three frozen states, nothing proves it.
// asoft-caremark=1: its dirty regions are highlighted: the screen shows that these preferences reach CoreRE at all.
__attribute__((constructor)) static void ftCareDefaults(void) {
 if(ftProc()!='b')return;
 const bool full=visionOn("carefull"),mark=visionOn("caremark");
 if(!full && !mark)return;
 @autoreleasepool {
  NSMutableDictionary *d=[NSMutableDictionary dictionary];
  for(NSString *prefix in @[@"",@"com.apple.re."]) {
   if(full)for(NSString *name in @[@"CAREEnableSelectiveComponentUpdate",@"CAREEnableSelectiveComponentRender",@"CAREEnableDirtyRegions"])
    d[[prefix stringByAppendingString:name]]=@NO;
   if(mark)d[[prefix stringByAppendingString:@"CAREHighlightDirtyRegions"]]=@YES;
  }
  [[NSUserDefaults standardUserDefaults] registerDefaults:d];
 }
}
@interface VFtB : NSObject {
@public
 id<MTLBuffer> buf[3][31];
 NSUInteger off[3][31];
 NSData *data[3][31];
 uint32_t dirty[3];
 uint64_t from[3][31][6];   // the callers of the last bind of a slot (an offset alone counts)
}
@end
@implementation VFtB
@end
struct FtFrame {
 asoft_ft::Frame f;
 std::vector<std::pair<const uint8_t *,uint32_t>> at;   // where each binding's bytes are (null: setBytes)
 std::vector<id> keep;
};
static std::mutex gFtSlotLock;
static asoft_ft::Poison &gFtPoison=*new asoft_ft::Poison();   // under gFtSlotLock
// asoft-framepoison=1 (off; a diagnostic that writes into the guest's ring: a float may show wrong for one frame)
static bool ftPoisoning() {static const bool on=ftSlots() && visionOn("framepoison");return on;}
static std::shared_ptr<FtFrame> &gFtNow=*new std::shared_ptr<FtFrame>();
static std::deque<std::shared_ptr<FtFrame>> &gFtHistory=*new std::deque<std::shared_ptr<FtFrame>>();   // committed frames, oldest first
static uint32_t gFtClosed,gFtSlotDumps,gFtSlotLast;
static const char kFtBound=0;
// ---- the texture flow (FrameTraceLogic.inc, texRows; backboardd with the trace) ----
struct FtTex { uint32_t id=0; bool writes=false; };
static bool ftShared(id texture);
@interface VFtT : NSObject {
@public
 FtTex bound[3][32];
 std::vector<FtTex> used;   // useResource
 uint32_t frame,pass;       // pass: 1 + its place in the frame; 0: none yet
 uint32_t taken,takenPass;  // of used: those already looked at in takenPass
}
@end
@implementation VFtT
@end
static std::shared_ptr<asoft_ft::TexFrame> &gTexNow=*new std::shared_ptr<asoft_ft::TexFrame>();
static std::deque<std::shared_ptr<asoft_ft::TexFrame>> &gTexHistory=*new std::deque<std::shared_ptr<asoft_ft::TexFrame>>();
static std::map<uint32_t,uint32_t> &gTexWritten=*new std::map<uint32_t,uint32_t>();   // texture: the frame that wrote it last
static std::map<uint32_t,asoft_ft::TexPlace> &gTexPlaces=*new std::map<uint32_t,asoft_ft::TexPlace>();
static std::set<const void *> &gTexBuffers=*new std::set<const void *>();   // command buffers counted in the current frame
static uint32_t gTexFrameNo=1,gTexSerial;
static std::set<std::tuple<uint64_t,uint32_t,uint32_t>> &gTexSeen=*new std::set<std::tuple<uint64_t,uint32_t,uint32_t>>();   // samples of the current frame
static const char kFtTexId=0,kFtTexBound=0;
// A texture's name: its IOSurface's id, else a number of the object the views were made of. gFtSlotLock held.
static uint32_t ftTexId(id texture) {
 if(![texture isKindOfClass:[NBTexture class]])return 0;
 NBTexture *t=(NBTexture *)texture;
 if(t.surface)return asoft_ft::kSurface|(uint32_t)IOSurfaceGetID(t.surface);
 while(t.parent && [t.parent isKindOfClass:[NBTexture class]])t=(NBTexture *)t.parent;
 NSNumber *number=objc_getAssociatedObject(t,&kFtTexId);
 if(!number){number=@(++gTexSerial);objc_setAssociatedObject(t,&kFtTexId,number,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 return number.unsignedIntValue;
}
static VFtT *ftTexBound(id encoder) {
 VFtT *b=objc_getAssociatedObject(encoder,&kFtTexBound);
 if(!b){b=[VFtT new];objc_setAssociatedObject(encoder,&kFtTexBound,b,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 return b;
}
static asoft_ft::TexFrame &ftTexFrame() {
 if(!gTexNow){gTexNow=std::make_shared<asoft_ft::TexFrame>();gTexNow->frame=gTexFrameNo;}
 return *gTexNow;
}
// A render target or a written texture; a render target of a placement heap is noted with its range.
static uint32_t ftTexWrite(id texture) {
 const uint32_t id_=ftTexId(texture);
 if(!id_)return 0;
 gTexWritten[id_]=gTexFrameNo;
 NBTexture *t=(NBTexture *)texture;
 if(t.parentHeap && t.parentHeap.type==MTLHeapTypePlacement && gTexPlaces.size()<200 && !gTexPlaces.count(id_))
  gTexPlaces[id_]={(uint64_t)(uintptr_t)(__bridge const void *)t.parentHeap,t.heapOffset,(uint64_t)t.width*t.height*t.arrayLength*t.sampleCount*4};   // the size at 4 bytes a pixel
 return id_;
}
// A pass of the current frame for this encoder; its command buffer is counted and followed once a frame. gFtSlotLock held.
static asoft_ft::TexPass &ftTexNewPass(VFtT *b,id buffer) {
 asoft_ft::TexFrame &f=ftTexFrame();
 if(f.passes.size()>=256)f.passes.pop_back();
 f.passes.push_back(asoft_ft::TexPass());
 b->frame=gTexFrameNo;b->pass=(uint32_t)f.passes.size();
 if(buffer && gTexBuffers.insert((__bridge const void *)buffer).second) {
  f.cbs++;
  std::shared_ptr<asoft_ft::TexFrame> keep=gTexNow;
  [(id<MTLCommandBuffer>)buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
   std::lock_guard<std::mutex> g(gFtSlotLock);
   keep->done++;if(done.status==MTLCommandBufferStatusError)keep->err++;
  }];
 }
 return f.passes.back();
}
static void ftTexPass(id encoder,MTLRenderPassDescriptor *d) {
 NBRenderEncoder *e=encoder;
 std::lock_guard<std::mutex> g(gFtSlotLock);
 asoft_ft::TexPass &p=ftTexNewPass(ftTexBound(encoder),e.commandBuffer);
 for(int i=0;i<4;i++) {
  MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
  if(!c.texture)continue;
  p.link=p.link || ftShared(c.texture) || ftShared(c.resolveTexture);
  uint32_t id_=0;
  if(c.storeAction!=MTLStoreActionDontCare && c.storeAction!=MTLStoreActionMultisampleResolve)id_=ftTexWrite(c.texture);
  if(c.resolveTexture){const uint32_t r=ftTexWrite(c.resolveTexture);if(r)id_=r;}
  if(!id_)id_=ftTexId(c.texture);
  if(!p.id)p.id=id_;else p.out.push_back(id_);
 }
 MTLRenderPassDepthAttachmentDescriptor *z=d.depthAttachment;
 if(z.texture)p.depth=z.storeAction!=MTLStoreActionDontCare?ftTexWrite(z.texture):ftTexId(z.texture);
}
static void ftTexBind(id encoder,id texture,NSUInteger index,uint32_t stage) {
 if(stage>2 || index>31)return;
 std::lock_guard<std::mutex> g(gFtSlotLock);
 VFtT *b=ftTexBound(encoder);
 b->bound[stage][index].id=ftTexId(texture);
 b->bound[stage][index].writes=stage==0 && texture && ([(id<MTLTexture>)texture usage]&MTLTextureUsageShaderWrite);
}
static void ftTexUse(id encoder,id resource,NSUInteger usage) {
 if(![resource isKindOfClass:[NBTexture class]])return;
 std::lock_guard<std::mutex> g(gFtSlotLock);
 VFtT *b=ftTexBound(encoder);
 const uint32_t id_=ftTexId(resource);
 for(const FtTex &t:b->used)if(t.id==id_)return;
 if(b->used.size()<256)b->used.push_back({id_,(usage&MTLResourceUsageWrite)!=0});
}
// A draw or a dispatch: what it may sample, once a pass and place.
static void ftTexDraw(id encoder,uint64_t pipe) {   // gFtSlotLock held
 VFtT *b=ftTexBound(encoder);
 const bool compute=![encoder isKindOfClass:[NBRenderEncoder class]];
 if(b->frame!=gTexFrameNo)b->pass=0;
 if(!b->pass && !compute)return;   // a pass begun in an earlier frame
 if(!b->pass)ftTexNewPass(b,((NBComputeEncoder *)encoder).commandBuffer);
 asoft_ft::TexFrame &f=ftTexFrame();
 if(b->pass>f.passes.size())return;
 asoft_ft::TexPass &p=f.passes[b->pass-1];
 p.draws++;
 auto take=[&](const FtTex &t,uint32_t stage,uint32_t index) {
  if(!t.id)return;
  if(t.writes) {
   gTexWritten[t.id]=gTexFrameNo;
   if(std::find(p.out.begin(),p.out.end(),t.id)==p.out.end() && p.out.size()<16)p.out.push_back(t.id);
   return;
  }
  auto written=gTexWritten.find(t.id);
  if(written==gTexWritten.end() || f.uses.size()>=3000)return;   // never rendered: an asset
  if(!gTexSeen.insert({pipe,(b->pass-1)<<16|stage<<8|index,t.id}).second)return;
  f.uses.push_back({pipe,(uint16_t)(b->pass-1),(uint8_t)stage,(uint8_t)index,t.id,gTexFrameNo-written->second});
 };
 for(uint32_t stage=0;stage<3;stage++)for(uint32_t i=0;i<32;i++)take(b->bound[stage][i],stage,i);
 if(b->takenPass!=b->pass){b->takenPass=b->pass;b->taken=0;}
 pipe=0;
 for(;b->taken<b->used.size();b->taken++)take(b->used[b->taken],compute?0:2,255);
}
static void ftTexFrameEnd(uint32_t now) {   // gFtSlotLock held
 if(!gTexNow)return;
 gTexNow->ms=now;gTexHistory.push_back(gTexNow);gTexNow.reset();gTexBuffers.clear();gTexSeen.clear();
 gTexFrameNo++;
 if(gTexHistory.size()>14)gTexHistory.pop_front();
}
static VFtB *ftBound(id encoder) {
 VFtB *b=objc_getAssociatedObject(encoder,&kFtBound);
 if(!b){b=[VFtB new];objc_setAssociatedObject(encoder,&kFtBound,b,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 return b;
}
// The first two frames are the plug-in's own; six above them reach past Metal's wrappers into the caller.
static void ftCallers(uint64_t out[6]) {
 void *frames[9]={0};
 const int n=backtrace(frames,9);
 for(int i=0;i<6;i++)out[i]=i+3<n?(uint64_t)(uintptr_t)frames[i+3]&0xfffffffffull:0;
}
static std::map<uint64_t,std::string> &gFtPipes=*new std::map<uint64_t,std::string>();   // under gFtSlotLock
// "Image+offset" of the first two callers that are not the plug-in's.
static std::string ftFrom(const uint64_t from[6]) {
 std::string out;int said=0;
 Dl_info own={};dladdr((const void *)&ftCallers,&own);
 for(int i=0;i<6 && said<2;i++) {
  Dl_info info={};
  if(!from[i] || !dladdr((const void *)(uintptr_t)from[i],&info) || !info.dli_fbase || info.dli_fbase==own.dli_fbase)continue;
  const char *slash=info.dli_fname?strrchr(info.dli_fname,'/'):nullptr;
  char one[40];
  snprintf(one,sizeof one,"%.10s+%llx",slash?slash+1:"?",(unsigned long long)(from[i]-(uint64_t)(uintptr_t)info.dli_fbase));
  if(said++)out+=" ";
  out+=one;
 }
 return out;
}
static void ftBind(id encoder,id buffer,NSUInteger offset,NSUInteger index,uint32_t stage) {
 if(stage>2 || index>30)return;
 VFtB *b=ftBound(encoder);
 b->buf[stage][index]=[buffer isKindOfClass:[NBBuffer class]]?buffer:nil;b->off[stage][index]=offset;b->data[stage][index]=nil;
 b->dirty[stage]|=1u<<index;
 ftCallers(b->from[stage][index]);
}
static void ftOffset(id encoder,NSUInteger offset,NSUInteger index,uint32_t stage) {
 if(stage>2 || index>30)return;
 VFtB *b=ftBound(encoder);
 b->off[stage][index]=offset;b->dirty[stage]|=1u<<index;
 ftCallers(b->from[stage][index]);
}
static void ftBindBytes(id encoder,const void *bytes,NSUInteger length,NSUInteger index,uint32_t stage) {
 if(stage>2 || index>30 || !bytes)return;
 VFtB *b=ftBound(encoder);
 b->buf[stage][index]=nil;b->data[stage][index]=[NSData dataWithBytes:bytes length:length<256?length:256];
 b->dirty[stage]|=1u<<index;
 ftCallers(b->from[stage][index]);
}
// A draw or a dispatch: what was bound since the one before is taken into the frame.
static void ftDrawn(id encoder) {
 VFtB *b=objc_getAssociatedObject(encoder,&kFtBound);
 std::lock_guard<std::mutex> g(gFtSlotLock);
 if(!gFtNow)gFtNow=std::make_shared<FtFrame>();
 FtFrame &frame=*gFtNow;
 frame.f.draws++;
 if(!b){ftTexDraw(encoder,0);return;}
 uint64_t pipe=0;
 if([encoder isKindOfClass:[NBRenderEncoder class]]) {
  id state=((NBRenderEncoder *)encoder).curState;
  pipe=(uint64_t)(uintptr_t)(__bridge const void *)state;
  if(pipe && !gFtPipes.count(pipe) && gFtPipes.size()<512) {
   NSString *label=[state respondsToSelector:@selector(label)]?[(id<MTLRenderPipelineState>)state label]:nil;
   gFtPipes[pipe]=label.UTF8String?label.UTF8String:"";
  }
 }
 ftTexDraw(encoder,pipe);
 for(uint32_t stage=0;stage<3;stage++) {
  uint32_t dirty=b->dirty[stage];b->dirty[stage]=0;
  for(uint32_t index=0;dirty;index++,dirty>>=1) {
   if(!(dirty&1) || frame.f.b.size()>=1500)continue;
   const uint8_t *p=nullptr;size_t n=0;id keep=nil;
   if(NSData *data=b->data[stage][index]){p=(const uint8_t *)data.bytes;n=data.length;keep=data;}
   else if(id<MTLBuffer> buffer=b->buf[stage][index]) {
    const uint8_t *base=(const uint8_t *)buffer.contents;const NSUInteger length=buffer.length,offset=b->off[stage][index];
    if(!base){frame.f.hidden++;continue;}
    if(offset>=length)continue;
    p=base+offset;n=length-offset<256?length-offset:256;keep=buffer;
   }
   if(!p || !n)continue;
   asoft_ft::Bind bind;
   bind.stage=(uint8_t)stage;bind.index=(uint8_t)index;
   memcpy(bind.f,p,n);
   bind.enc=asoft_ft::hashBytes(p,n<64?n:64);   // the hashes over 64 bytes: past them lies the next allocation
   bind.pipe=pipe;bind.at=(uint64_t)(uintptr_t)p;
   memcpy(bind.from,b->from[stage][index],sizeof bind.from);
   if(!gFtPoison.at.empty())gFtPoison.seen(p,n);
   frame.f.b.push_back(bind);
   frame.at.push_back({p,(uint32_t)n});
   frame.keep.push_back(keep);
  }
 }
}
// The commit that writes a link ends the frame (at most one every 12 ms: a frame may write more than one).
static void ftFrameEnd(id buffer) {
 std::shared_ptr<FtFrame> frame;
 {
  std::lock_guard<std::mutex> g(gFtSlotLock);
  const uint32_t now=ftMs();
  if(!gFtNow || now-gFtClosed<12)return;
  gFtClosed=now;frame=gFtNow;gFtNow.reset();
  ftTexFrameEnd(now);
  for(size_t i=0;i<frame->f.b.size();i++) {
   asoft_ft::Bind &b=frame->f.b[i];
   const uint8_t *p=frame->at[i].first;const size_t n=frame->at[i].second;
   b.com=asoft_ft::hashBytes(p,n<64?n:64);
   memcpy(b.f,p,n);
  }
  gFtHistory.push_back(frame);
  if(gFtHistory.size()>14)gFtHistory.pop_front();
 }
 [(id<MTLCommandBuffer>)buffer addCompletedHandler:^(id<MTLCommandBuffer>) {
  std::lock_guard<std::mutex> g(gFtSlotLock);
  for(size_t i=0;i<frame->at.size();i++)frame->f.b[i].done=asoft_ft::hashBytes(frame->at[i].first,frame->at[i].second<64?frame->at[i].second:64);
  if(!gFtPoison.at.empty())for(const auto &a:frame->at)gFtPoison.done(const_cast<uint8_t *>(a.first),a.second);
  frame->at.clear();frame->keep.clear();
 }];
}
// wakeboardd saw the pictures come back: the frames as they are now, six dumps at most, 20 s apart.
static void ftSlotDump() {
 std::vector<std::string> rows;
 {
  std::lock_guard<std::mutex> g(gFtSlotLock);
  const uint32_t now=ftMs();
  if(gFtSlotDumps>=6 || (gFtSlotDumps && now-gFtSlotLast<19000))return;
  std::vector<const asoft_ft::Frame *> frames;
  for(const auto &f:gFtHistory)frames.push_back(&f->f);
  std::vector<uint64_t> where;
  std::vector<const asoft_ft::TexFrame *> flow;
  for(const auto &f:gTexHistory)flow.push_back(f.get());
  struct timeval wall={};gettimeofday(&wall,nullptr);
  rows=asoft_ft::texRows(gFtSlotDumps,flow,(uint64_t)wall.tv_sec*1000+wall.tv_usec/1000,ftMs());
  for(const std::string &row:asoft_ft::heapRows(gFtSlotDumps,gTexPlaces))rows.push_back(row);
  const std::vector<std::string> periodic=asoft_ft::periodRows(gFtSlotDumps,frames,[](const asoft_ft::Bind &b) {
   auto name=gFtPipes.find(b.pipe);
   return asoft_ft::Who{name!=gFtPipes.end()?name->second:std::string(),ftFrom(b.from)};
  },&where);
  rows.insert(rows.end(),periodic.begin(),periodic.end());
  for(const std::string &row:asoft_ft::slotRows(gFtSlotDumps,frames))rows.push_back(row);
  if(ftPoisoning() && !where.empty()) {
   gFtPoison.at.clear();
   for(uint64_t a:where)gFtPoison.arm(a);
   const uint32_t dump=gFtSlotDumps;
   dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(8*NSEC_PER_SEC)),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
    std::vector<std::string> said;
    {std::lock_guard<std::mutex> g(gFtSlotLock);said=asoft_ft::poisonRows(dump,gFtPoison);}
    for(const std::string &row:said){NBLOG(@"native-metal: %s",row.c_str());usleep(10000);}
   });
  }
  gFtSlotDumps++;gFtSlotLast=now;
 }
 for(const std::string &row:rows) {
  NBLOG(@"native-metal: %s",row.c_str());
  usleep(10000);
 }
}
static asoft_ft::Burst gFtBurst;                                        // under gFtLock, wakeboardd
static asoft_ft::Stale gFtStale;                                        // under gFtLock, wakeboardd
static std::map<uint32_t,id<MTLTexture>> &gFtShown=*new std::map<uint32_t,id<MTLTexture>>();
static std::atomic<uint32_t> gFtReplaced,gFtOld;
static void ftStamp(IOSurfaceRef surface) {
 static std::atomic<uint64_t> next{mach_absolute_time()};
 if(surface)IOSurfaceSetValue(surface,CFSTR("AsoftStamp"),(__bridge CFTypeRef)@(++next));
}
static uint64_t ftStampOf(id<MTLTexture> texture) {
 IOSurfaceRef s=texture?((NBTexture *)texture).surface:nullptr;
 id value=s?CFBridgingRelease(IOSurfaceCopyValue(s,CFSTR("AsoftStamp"))):nil;
 return [value isKindOfClass:[NSNumber class]]?[(NSNumber *)value unsignedLongLongValue]:0;
}
// A full-screen texture over a surface. 0: not one.
static uint32_t ftSurface(id texture) {
 if(![texture isKindOfClass:[NBTexture class]])return 0;
 NBTexture *t=(NBTexture *)texture;
 if(!t.surface || t.width<1280)return 0;
 return (uint32_t)IOSurfaceGetID(t.surface);
}
// sharedTextureOn: a swapchain picture reaches backboardd this way (by handle), wakeboardd by making it. A view of it keeps the surface.
static void ftSharedSeen(IOSurfaceRef surface) {
 if(!surface || !ftActive())return;
 std::lock_guard<std::mutex> g(gFtSharedLock);
 gFtShared.insert((uint32_t)IOSurfaceGetID(surface));
}
// A swapchain picture, not another large surface of the process.
static bool ftShared(id texture) {
 const uint32_t sid=ftSurface(texture);
 if(!sid)return false;
 {
  std::lock_guard<std::mutex> g(gFtSharedLock);
  if(gFtShared.count(sid))return true;
 }
 CFTypeRef info=IOSurfaceCopyValue(((NBTexture *)texture).surface,CFSTR("AsoftMTLTexture"));
 if(!info)return false;
 CFRelease(info);
 std::lock_guard<std::mutex> g(gFtSharedLock);
 gFtShared.insert(sid);
 return true;
}
// The picture's sampled rows are written back and dropped from this CPU's cache first: another process's GPU wrote them, and a row
// read here before may still be answered by the cache (kit 59: one value for three different pictures, the whole boot).
static uint32_t ftPicture(id<MTLTexture> texture) {
 IOSurfaceRef s=texture?((NBTexture *)texture).surface:nullptr;
 if(!s || IOSurfaceGetBytesPerElement(s)!=4)return 0;
 uint8_t *base=(uint8_t *)IOSurfaceGetBaseAddress(s);
 const size_t width=IOSurfaceGetWidth(s),height=IOSurfaceGetHeight(s),row=IOSurfaceGetBytesPerRow(s);
 if(!base)return 0;
 for(size_t y=0;y<24;y++)sys_dcache_flush(base+(y*height/24+height/48)*row,width*4);
 return asoft_ft::hashPicture(base,width,height,row);
}
static void ftTotals(char *out,size_t size) {   // gFtLock held
 snprintf(out,size,"e%u f%u w%u x%u h%u l%u",gFtEmpty,gFtFills,gFtWaited,gFtFailed,gFtHoles,gFtLoops);
}
static void ftCounts() {
 char totals[64];
 {std::lock_guard<std::mutex> g(gFtLock);ftTotals(totals,sizeof totals);}
 NBLOG(@"native-metal: F%c0S %s",ftProc(),totals);
 usleep(20000);
 NBLOG(@"native-metal: F%c0P p%u n%u s%u g%u t%u",ftProc(),gFtPasses.load(),gFtNoColour.load(),gFtNarrow.load(),gFtNotLink.load(),gFtTaken.load());
 usleep(20000);
 NBLOG(@"native-metal: F%c0C c%u e%u m%u",ftProc(),gFtCommits.load(),gFtSignals.load(),gFtPlain.load());
 usleep(20000);
 NBLOG(@"native-metal: F%c0W b%u k%u v%u",ftProc(),gFtBlits.load(),gFtComputes.load(),gFtHostSets.load());
 usleep(20000);
 NBLOG(@"native-metal: F%c0R r%u s%u",ftProc(),gFtReplaced.load(),gFtOld.load());
}
// Said late (the problem hook is surely installed by then) and said again, whether or not anything was taken.
static void ftMinute(int left) {
 if(left<=0)return;
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)((left==8?20:60)*NSEC_PER_SEC)),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  NBLOG(@"native-metal: F%c0 on trace%d fill%d care%d%d",ftProc(),ftTracing(),ftFilling(),ftProc()=='b' && visionOn("carefull"),ftProc()=='b' && visionOn("caremark"));
  usleep(20000);
  ftCounts();
  ftMinute(left-1);
 });
}
static void ftDump() {
 std::vector<asoft_ft::Rec> recs;char totals[64];unsigned dump;
 const size_t most=ftProc()=='w'?40:90;
 {
  std::lock_guard<std::mutex> g(gFtLock);
  if(!gFtRing)return;
  recs=gFtRing->newest(3*most);
  ftTotals(totals,sizeof totals);
  dump=gFtDumps;
 }
 std::stable_sort(recs.begin(),recs.end(),[](const asoft_ft::Rec &a,const asoft_ft::Rec &b){return a.ms<b.ms;});
 for(const std::string &row:asoft_ft::rows((char)ftProc(),dump,recs,most,totals)) {
  NBLOG(@"native-metal: %s",row.c_str());
  usleep(10000);
 }
}
static void ftTrigger(bool post) {
 {
  std::lock_guard<std::mutex> g(gFtLock);
  const uint32_t now=ftMs();
  if(gFtDumps>=4 || (gFtDumps && now-gFtLastDump<30000))return;   // the two processes' timers differ by seconds
  gFtDumps++;gFtLastDump=now;
 }
 if(post)notify_post("com.asoft.frametrace");
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(700*NSEC_PER_MSEC)),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{ftDump();});
}
// At the process's first command buffer, whatever it draws into.
static void ftStart() {
 static std::once_flag once;
 std::call_once(once,[]{
  gFtFirst=ftMs();
  if(!ftTracing() && !ftFilling())return;
  ftMinute(8);
  if(!ftTracing())return;
  gFtRing=new asoft_ft::Ring();
  int token=0;
  if(ftSlots()) {
   int slots=0;
   notify_register_dispatch("com.asoft.frameslots",&slots,dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^(int){ftSlotDump();});
  }
  notify_register_dispatch("com.asoft.frametrace",&token,dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^(int){ftTrigger(false);});
  const std::string &words=visionSwitchText();
  const size_t at=words.find(" asoft-frametrace-at=");
  if(at==std::string::npos)return;
  for(uint32_t seconds:asoft_ft::times(words.c_str()+at+21))
   dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)seconds*(int64_t)NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{ftTrigger(true);});
 });
}
static VFt *ftOf(NBCommandBuffer *cb) {
 VFt *f=cb.ft;
 if(!f){f=[VFt new];cb.ft=f;}
 return f;
}
static void ftPassBegin(id encoder,MTLRenderPassDescriptor *d) {
 if(!ftActive())return;
 ftLateLatch();
 if(ftSlots())ftTexPass(encoder,d);
 gFtPasses++;
 NBRenderEncoder *e=encoder;
 id<MTLTexture> target=nil;
 if(ftProc()=='b') {   // the swapchain picture among the colour and resolve targets
  for(int i=0;i<4 && !target;i++) {
   MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
   if(ftShared(c.texture))target=c.texture;
   else if(ftShared(c.resolveTexture))target=c.resolveTexture;
  }
 } else if(ftSurface(d.colorAttachments[0].texture))target=d.colorAttachments[0].texture;
 if(!target) {
  id<MTLTexture> t0=d.colorAttachments[0].texture;
  if(![t0 isKindOfClass:[NBTexture class]])gFtNoColour++;
  else if(t0.width<1280)gFtNarrow++;
  else gFtNotLink++;
  return;
 }
 gFtTaken++;
 const uint32_t sid=ftSurface(target);
 e.ftSid=sid;e.ftLoad=(uint32_t)d.colorAttachments[0].loadAction;
 if(ftProc()=='w')e.ftOwn=!ftShared(target);   // the display's own surface: a composite
 VFt *f=ftOf(e.commandBuffer);
 if(f->rec.tsid!=sid){f->rec.tsid=sid;f->rec.draws=0;f->rec.a=asoft_ft::kLoadNone;}
 f->target=target;
}
// A link written outside a render pass (a blit's destination, a texture a compute encoder may write).
static void ftWrite(id buffer,id texture,bool compute) {
 if(ftSlots() && !compute && texture){std::lock_guard<std::mutex> g(gFtSlotLock);ftTexWrite(texture);}   // a blit; a kernel's writes count at its dispatch
 if(ftProc()!='b' || tFtFilling || !ftActive() || !buffer || !ftShared(texture))return;
 if(ftRepairing())ftStamp(((NBTexture *)texture).surface);
 (compute?gFtComputes:gFtBlits)++;
 NBCommandBuffer *cb=buffer;
 const uint32_t sid=ftSurface(texture);
 VFt *f=ftOf(cb);
 if(f->rec.tsid!=sid){f->rec.tsid=sid;f->rec.draws=0;f->rec.a=asoft_ft::kLoadNone;}
 if(!f->rec.draws)f->rec.draws=1;
 f->target=texture;
 std::lock_guard<std::mutex> g(gFtLock);
 gFtPresent.drawn(sid);
 if(ftFilling() && (gFtLinks.count(sid) || gFtLinks.size()<16))gFtLinks[sid]=texture;
}
// A fragment texture of wakeboardd's composite, before it is bound: the first swapchain picture of the pass is the client's layer.
static id<MTLTexture> ftStale(id encoder,id<MTLTexture> texture,uint32_t stage) {
 if(ftProc()!='w' || stage!=2 || !texture || (!ftRepairing() && !ftTracing()) || ![encoder isKindOfClass:[NBRenderEncoder class]])return texture;
 NBRenderEncoder *e=encoder;
 if(!e.ftSid || !e.ftOwn || e.ftLayer || !ftShared(texture))return texture;
 e.ftLayer=1;
 const uint32_t sid=ftSurface(texture);
 VFt *f=ftOf(e.commandBuffer);
 f->source=texture;f->rec.ssid=sid;   // recorded as asked
 if(!ftRepairing())return texture;
 const uint64_t stamp=ftStampOf(texture);
 std::lock_guard<std::mutex> g(gFtLock);
 auto held=gFtShown.find(gFtStale.good);
 const int what=gFtStale.pick(sid,stamp,held!=gFtShown.end()?ftStampOf(held->second):0);
 if(!what){if(gFtShown.count(sid) || gFtShown.size()<16)gFtShown[sid]=texture;return texture;}
 if(what==2){gFtOld++;f->replaced=16;return texture;}
 const uint32_t n=++gFtReplaced;f->replaced=32;
 if(n==1 || n==256 || n==4096 || n==65536)shareSay([NSString stringWithFormat:@"native-metal: Fw0R r%u s%u",n,gFtOld.load()]);
 return held->second;
}
static void ftConstants(NBRenderEncoder *e,const void *bytes,size_t length) {
 if(!bytes || !length || e.ftBinds>=12)return;
 e.ftBinds++;
 e.ftConst=asoft_ft::hashBytes((const uint8_t *)bytes,length<64?length:64,e.ftConst?e.ftConst:2166136261u);
}
static void ftBuffer(id encoder,id buffer,NSUInteger offset) {
 if(![encoder isKindOfClass:[NBRenderEncoder class]] || !((NBRenderEncoder *)encoder).ftSid || !ftTracing())return;
 if(![buffer isKindOfClass:[NBBuffer class]])return;
 const uint8_t *p=(const uint8_t *)[(id<MTLBuffer>)buffer contents];const NSUInteger length=[(id<MTLBuffer>)buffer length];
 if(p && offset<length)ftConstants(encoder,p+offset,length-offset);
}
static void ftBytes(id encoder,const void *bytes,NSUInteger length) {
 if(![encoder isKindOfClass:[NBRenderEncoder class]] || !((NBRenderEncoder *)encoder).ftSid || !ftTracing())return;
 ftConstants(encoder,bytes,length);
}
static void ftTexture(id encoder,id texture,uint32_t stage) {
 if(ftProc()!='w' || stage!=2 || !ftTracing() || ![encoder isKindOfClass:[NBRenderEncoder class]])return;
 NBRenderEncoder *e=encoder;
 if(!e.ftSid)return;
 const uint32_t sid=ftSurface(texture);
 if(!sid || sid==e.ftSid || !ftShared(texture))return;
 VFt *f=ftOf(e.commandBuffer);
 if(!f->source){f->source=texture;f->rec.ssid=sid;}   // the first bound is the client's layer
}
static void ftPassEnd(id encoder) {
 if(![encoder isKindOfClass:[NBRenderEncoder class]])return;
 NBRenderEncoder *e=encoder;
 const uint32_t sid=e.ftSid;
 if(!sid)return;
 e.ftSid=0;
 VFt *f=ftOf(e.commandBuffer);
 const uint32_t draws=f->rec.draws+e.ftDraws;
 f->rec.draws=(uint8_t)(draws>255?255:draws);
 if(f->rec.a!=2)f->rec.a=(uint8_t)(e.ftLoad&3);   // a clear stays said
 if(e.ftConst && !f->rec.h2)f->rec.h2=asoft_ft::fold18(e.ftConst);
 if(ftProc()=='b' && ftRepairing() && f->target && (e.ftDraws || e.ftLoad!=MTLLoadActionLoad))ftStamp(((NBTexture *)f->target).surface);
 if(ftProc()=='b' && (e.ftDraws || e.ftLoad==MTLLoadActionClear)) {
  std::lock_guard<std::mutex> g(gFtLock);
  gFtPresent.drawn(sid);
  if(ftFilling() && f->target && (gFtLinks.count(sid) || gFtLinks.size()<16))gFtLinks[sid]=f->target;
 }
}
static void ftHostSet() {if(ftTracing())gFtHostSets++;}
// An event encoded on a command buffer (before the runtime gets it).
static void ftEvent(id buffer,id event,uint64_t value,bool signal) {
 if(!ftTracing() && !ftFilling())return;
 NBCommandBuffer *cb=buffer;
 if(![event isKindOfClass:[NBSharedEvent class]]) {if(signal)gFtPlain++;return;}
 if(!signal) {
  id<MTLSharedEvent> peer=((NBSharedEvent *)event).peer;
  if(peer && [peer signaledValue]>=value) {
   if(ftTracing() && cb.ft)((VFt *)cb.ft)->rec.flags|=asoft_ft::kWaited;
   std::lock_guard<std::mutex> g(gFtLock);gFtWaited++;
  }
  return;
 }
 gFtSignals++;
 if(ftProc()!='b')return;
 id<MTLTexture> from=nil,to=nil;uint32_t toSid=0;bool empty=false;
 {
  std::lock_guard<std::mutex> g(gFtLock);
  empty=gFtPresent.empty((__bridge const void *)event);
  if(empty) {
   gFtEmpty++;
   if(ftFilling()) {
    toSid=gFtPresent.target();
    auto a=gFtLinks.find(gFtPresent.lastDrawn),b=gFtLinks.find(toSid);
    if(toSid && a!=gFtLinks.end() && b!=gFtLinks.end()){from=a->second;to=b->second;gFtFills++;gFtPresent.filled(toSid);}
   }
   if(!to)gFtPresent.skipped();
  }
 }
 VFt *f=cb.ft;
 if(f && f->rec.tsid)f->rec.flags|=asoft_ft::kSignalOrHole;
 if(empty) {
  f=ftOf(cb);
  f->rec.flags|=asoft_ft::kSignalOrHole;
  if(to) {   // an event is encoded with no encoder open, so a blit encoder of this buffer may run before it
   tFtFilling=true;
   id<MTLBlitCommandEncoder> blit=[(id<MTLCommandBuffer>)cb blitCommandEncoder];
   [blit copyFromTexture:from toTexture:to];
   [blit endEncoding];
   tFtFilling=false;
   if(ftRepairing())ftStamp(((NBTexture *)to).surface);
   f->rec.flags|=asoft_ft::kFillOrLoop;
   f->rec.tsid=toSid;f->target=to;
  }
 }
}
static void ftCommit(id buffer) {
 if(!ftTracing() && !ftFilling())return;   // the repair alone records nothing
 NBCommandBuffer *cb=buffer;
 gFtCommits++;
 ftStart();
 if(!ftTracing())return;
 const bool failed=[cb.label hasPrefix:@"Failed"];
 VFt *f=cb.ft;
 if(ftSlots() && f && f->rec.tsid)ftFrameEnd(buffer);
 if(failed){f=ftOf(cb);f->rec.flags|=asoft_ft::kFailed;std::lock_guard<std::mutex> g(gFtLock);gFtFailed++;}
 if(!f || (!f->rec.tsid && !(f->rec.flags&(asoft_ft::kFailed|asoft_ft::kSignalOrHole))))return;
 f->rec.ms=ftMs();
 f->rec.draws=(uint8_t)((f->rec.draws>15 && ftProc()=='w'?15:f->rec.draws)+f->replaced);
 const bool own=ftProc()=='w' && f->target && ftShared(f->target);   // a swapchain picture wakeboardd draws itself (the intermission)
 if(ftProc()=='w') {
  if(f->source)f->rec.h1=ftPicture(f->source);
  else f->rec.flags|=asoft_ft::kNoSource;
 }
 [(id<MTLCommandBuffer>)cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
  asoft_ft::Rec r=f->rec;
  if(done.status==MTLCommandBufferStatusError)r.flags|=asoft_ft::kError;
  const uint32_t picture=ftPicture(f->target);
  bool dump=false,burst=false;
  if(ftProc()=='b')r.h1=picture;
  else r.h2=picture;
  {
   std::lock_guard<std::mutex> g(gFtLock);
   if(!gFtRing)return;
   if(ftProc()=='w' && !own) {
    if(gFtScreen.back(picture)){r.flags|=asoft_ft::kFillOrLoop;gFtLoops++;burst=gFtBurst.add(r.ms) && r.ms-gFtFirst>=180000;}
    if(gFtScreen.hole(r.tsid)){r.flags|=asoft_ft::kSignalOrHole;gFtHoles++;}
    if(gFtScreen.trio(r.ms,picture,r.h1) && !gFtAutoDone && r.ms-gFtFirst>=180000){gFtAutoDone=true;dump=true;}
   }
   gFtRing->add(r);
  }
  f->source=nil;f->target=nil;
  if(burst) {   // ten returns in a second: backboardd's frames now, and the records of both
   static std::atomic<uint32_t> last{0};
   uint32_t before=last.load();
   if((!before || r.ms-before>=20000) && last.compare_exchange_strong(before,r.ms)){notify_post("com.asoft.frameslots");dump=true;}
  }
  if(dump)ftTrigger(true);
 }];
}
