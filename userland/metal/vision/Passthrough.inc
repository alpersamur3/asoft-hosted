// The camera in place of the synthetic room (notes/VISIONOS-CAMERA.md). Off unless asoft-cam=1: then backboardd leaves the room out and its
// frame keeps its alpha through wakeboardd to the scan-out, and the Android app shows the phone's camera behind it.
// The first part is plain C++ (tests/passthrough_test.cc compiles it on the host); the second is Objective-C, put after SharedTexture.inc by
// stage-vision.py.
//
// How visionOS 27.2 (24N120) draws a virtual headset's room, read in RealityFusion.framework:
//  - renderSyntheticEnvironment.rerendergraph: one Mesh node (material pass SyntheticEnvironmentUnlit: vsUnlit/fsUnlit, opaque, one sample)
//    draws the room, and nothing else, into a target of its own, SyntheticEnvironmentColor;
//  - composeSyntheticEnvironment.rerendergraph: one full-screen draw (fullScreen2Vert/fsCompose, both factors OneMinusDestinationAlpha/One)
//    puts that target UNDER the finished frame, whose colour is premultiplied. No other material of the system names fsCompose.
// So leaving out the one fsCompose draw leaves the frame as it was before the room: premultiplied colour and the alpha of what visionOS drew.
// wakeboardd's composite_<N>_layers_frag_func is out = w*tex + (1-(w*tex).a)*base with base (0,0,0,0) here, which keeps that alpha.
// The room's own draws are then work for nothing. They are known by where they go, not by what they look like: a pass whose colour 0 is a
// texture an fsCompose draw has sampled, and in it only opaque one-sample vsUnlit/fsUnlit draws. asoft-cam-room=0 keeps them.
// Glass is not touched: CoreRE's blur provider draws the room a second time, small, into a target of its own (SyntheticColor), which the
// kernel kernelSFBBilerpDownsample4xWithPassthrough reads: glass goes on showing the blurred room.
// Rows (10 s apart; asoft-cam-rows=0 off):
//   backboardd: cam t<n> c<fsCompose draws left out> r<room draws left out> k<fsCompose draws whose texture 0 was not seen>
//   wakeboardd: cam a t<n> op<opaque> cl<clear> mid<between> pm<colour above its alpha> of<points>   the display's surface after the composite
#ifndef VISION_PASSTHROUGH_LOGIC
#define VISION_PASSTHROUGH_LOGIC
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
enum : uint32_t {kCamCompose=1u,kCamRoom=2u};
struct CamBlend {bool on;unsigned rgbSource,rgbDestination,rgbOperation,alphaSource,alphaDestination,alphaOperation;};
// MTLBlendFactorOne 1, MTLBlendFactorOneMinusDestinationAlpha 9, MTLBlendOperationAdd 0.
static inline bool camUnder(const CamBlend &b) {
 return b.on && b.rgbSource==9 && b.rgbDestination==1 && b.rgbOperation==0 && b.alphaSource==9 && b.alphaDestination==1 && b.alphaOperation==0;
}
// What a pipeline can be: the compose draw (names and blend state), or a draw a room is made of (which it only is in the room's pass).
static inline uint32_t camKind(const char *fragment,const char *vertex,const CamBlend &b,unsigned long samples) {
 if(!fragment || !vertex)return 0;
 if(!strcmp(fragment,"fsCompose") && !strcmp(vertex,"fullScreen2Vert") && camUnder(b))return kCamCompose;
 if(!strcmp(fragment,"fsUnlit") && !strcmp(vertex,"vsUnlit") && !b.on && samples<=1)return kCamRoom;
 return 0;
}
// The alpha of a picture of 8-bit sRGB pixels (alpha in byte 3) whose colour was premultiplied in linear light: a colour byte is then at
// most the sRGB code of its alpha. Two codes are given away to rounding.
struct CamAlpha {unsigned opaque=0,clear=0,between=0,over=0,points=0;};
static inline unsigned camSrgb(unsigned alpha) {
 const double a=alpha/255.0;
 return (unsigned)std::lround(255.0*(a<=0.0031308?12.92*a:1.055*std::pow(a,1/2.4)-0.055));
}
static inline void camAlphaRow(CamAlpha &sum,const uint8_t *row,size_t width,size_t step) {
 if(!step)return;
 for(size_t x=step/2;x<width;x+=step) {
  const uint8_t *p=row+x*4;
  const unsigned a=p[3];
  if(a==255)sum.opaque++;else if(!a)sum.clear++;else sum.between++;
  const unsigned most=camSrgb(a)+2;
  if(p[0]>most || p[1]>most || p[2]>most)sum.over++;
  sum.points++;
 }
}
// One caller in `period` seconds gets true.
static inline bool camDue(std::atomic<double> &next,double now,double period) {
 double at=next.load();
 return now>=at && next.compare_exchange_strong(at,now+period);
}
#endif
#ifdef __OBJC__
static unsigned visionCamMode() {   // 1 backboardd: leave the compose draw out; 2 and the room's draws; 4 wakeboardd: the alpha row
 static const unsigned mode=[]{
  const char *p=getprogname();
  if(!p || !visionOn("cam"))return 0u;
  if(!strcmp(p,"backboardd"))return visionOff("cam-room")?1u:3u;
  if(!strcmp(p,"wakeboardd"))return visionOff("cam-rows")?0u:4u;
  return 0u;
 }();
 return mode;
}
static std::atomic<uint64_t> gCamCompose,gCamRoom,gCamBlind;
static std::atomic<double> gCamNext;
static std::atomic<unsigned> gCamWindow;
static NBTexture *visionCamRoot(id texture) {   // a view's texels are its parent's
 if(![texture isKindOfClass:[NBTexture class]])return nil;
 NBTexture *t=texture;
 for(int i=0;i<4 && [(id)t.parent isKindOfClass:[NBTexture class]];i++)t=(NBTexture *)t.parent;
 return t;
}
static void visionCamPipe(MTLRenderPipelineDescriptor *d,id state) {
 if(!(visionCamMode()&3) || !d || ![state isKindOfClass:[NBRenderPipeline class]])return;
 MTLRenderPipelineColorAttachmentDescriptor *c=d.colorAttachments[0];
 const CamBlend b={(bool)c.blendingEnabled,(unsigned)c.sourceRGBBlendFactor,(unsigned)c.destinationRGBBlendFactor,(unsigned)c.rgbBlendOperation,
                   (unsigned)c.sourceAlphaBlendFactor,(unsigned)c.destinationAlphaBlendFactor,(unsigned)c.alphaBlendOperation};
 ((NBRenderPipeline *)state).cam=camKind(d.fragmentFunction.name.UTF8String,d.vertexFunction.name.UTF8String,b,d.rasterSampleCount);
}
static void visionCamPass(id encoder,MTLRenderPassDescriptor *d) {
 if((visionCamMode()&6) && [encoder isKindOfClass:[NBRenderEncoder class]])((NBRenderEncoder *)encoder).camTarget=d.colorAttachments[0].texture;
}
static void visionCamRows(void) {
 if(!camDue(gCamNext,CFAbsoluteTimeGetCurrent(),10) || visionOff("cam-rows"))return;
 const unsigned window=gCamWindow++;
 NBLOG(@"native-metal: cam t%u c%llu r%llu k%llu",window,(unsigned long long)gCamCompose.exchange(0),(unsigned long long)gCamRoom.exchange(0),
       (unsigned long long)gCamBlind.exchange(0));
}
// Called by a draw whose pipeline is marked (the only cost of every other draw is that test). True: the draw is left out.
static bool visionCamDraw(id encoder) {
 NBRenderEncoder *e=(NBRenderEncoder *)encoder;
 const unsigned mode=visionCamMode();
 if(e.cam==kCamCompose) {
  NBTexture *room=visionCamRoot(e->k55tex[0]);
  if(room)room.camRoom=YES;else gCamBlind++;
  gCamCompose++;
  visionCamRows();
  return true;
 }
 if(e.cam!=kCamRoom || !(mode&2))return false;
 if(!e.camPass)e.camPass=visionCamRoot(e.camTarget).camRoom?2:1;
 if(e.camPass!=2)return false;
 gCamRoom++;
 return true;
}
// wakeboardd, at the end of a pass into the display's surface: 27 of its rows are copied in the same command buffer and read when it is done.
static void visionCamAfterPass(id encoder) {
 if(!(visionCamMode()&4) || ![encoder isKindOfClass:[NBRenderEncoder class]])return;
 NBRenderEncoder *e=(NBRenderEncoder *)encoder;
 id object=e.camTarget;
 if(![object isKindOfClass:[NBTexture class]])return;
 NBTexture *t=object;
 const unsigned long format=(unsigned long)t.pixelFormat;
 if(!t.surface || t.descriptor.type!=MTLTextureType2D || t.width<1280 || t.height<720 || (format!=70 && format!=71 && format!=80 && format!=81))return;
 if(!camDue(gCamNext,CFAbsoluteTimeGetCurrent(),10))return;
 id<MTLCommandBuffer> cb=(id<MTLCommandBuffer>)e.commandBuffer;
 const size_t rows=27,width=t.width,height=t.height,bytes=width*4;
 id<MTLBuffer> buffer=cb?[(id<MTLDevice>)gDeviceObject newBufferWithLength:rows*bytes options:MTLResourceStorageModeShared]:nil;
 id<MTLBlitCommandEncoder> blit=buffer?[cb blitCommandEncoder]:nil;
 if(!blit)return;
 for(size_t i=0;i<rows;i++)
  [blit copyFromTexture:(id<MTLTexture>)t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,(2*i+1)*height/(2*rows),0) sourceSize:MTLSizeMake(width,1,1)
     toBuffer:buffer destinationOffset:i*bytes destinationBytesPerRow:bytes destinationBytesPerImage:bytes];
 [blit endEncoding];
 [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
  const unsigned window=gCamWindow++;
  if(done.error){NBLOG(@"native-metal: cam a t%u lost",window);return;}
  CamAlpha sum;
  for(size_t i=0;i<rows;i++)camAlphaRow(sum,(const uint8_t *)buffer.contents+i*bytes,width,width/48);
  NBLOG(@"native-metal: cam a t%u op%u cl%u mid%u",window,sum.opaque,sum.clear,sum.between);
  NBLOG(@"native-metal: cam a t%u pm%u of%u",window,sum.over,sum.points);
 }];
}
#endif
