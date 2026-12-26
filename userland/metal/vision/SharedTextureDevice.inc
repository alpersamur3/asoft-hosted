// The device's shared-texture methods (see SharedTexture.inc), inserted into NBDeviceMethods.
- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)d {
 if(!d){NB_SHARED_NOTE(@"native-metal: shared texture refused: no descriptor");return nil;}
 NSUInteger bytes=sharedBytesPerTexel((NSUInteger)d.pixelFormat);
 // ASTC (186..200 sRGB, 204..218 LDR, 222..235 HDR; 4x4 ... 12x12; kit 48 added the first two, f190 and f204 were refused at kit 47): a plain texture of the device, in the device's native ASTC_*_SFLOAT block format; the
 // IOSurface kept beside it only needs to be big enough (one byte a texel covers every block size, 4x4 is 16 bytes a block).
 if(!bytes && d.pixelFormat>=186 && d.pixelFormat<=235 && !visionOff("astchdr")) {bytes=1;if(visionCensusOn())NB_SHARED_NOTE(@"native-metal: stx A f%lu t%lu",(unsigned long)d.pixelFormat,(unsigned long)d.textureType);}
 if(!bytes) {
  NB_SHARED_NOTE(@"native-metal: stx D f%lu t%lu u%lu",(unsigned long)d.pixelFormat,(unsigned long)d.textureType,(unsigned long)d.usage);
  return nil;
 }
 const bool gpu=sharedGpuShape((NSUInteger)d.textureType,d.arrayLength,d.sampleCount,d.mipmapLevelCount,(NSUInteger)d.pixelFormat);
 IOSurfaceRef surface=sharedSurfaceCreate(d,gpu,bytes);
 if(!surface) {
  NB_SHARED_NOTE(@"native-metal: shared texture refused: no IOSurface of %lux%lu x%lu slices (format %lu)",(unsigned long)d.width,(unsigned long)d.height,
                 (unsigned long)d.arrayLength,(unsigned long)d.pixelFormat);
  return nil;
 }
 tShareKind='C';
 id<MTLTexture> texture=sharedTextureOn((id<MTLDevice>)self,d,surface,gpu);
 CFRelease(surface);
 return texture;
}
// A handle of this plug-in's (or a surface of another maker, 2D colour) is the texture over the same surface in this process.
- (id<MTLTexture>)newSharedTextureWithHandle:(id)handle {
 SEL selector=sel_registerName("ioSurface");
 IOSurfaceRef surface=[handle respondsToSelector:selector]?((IOSurfaceRef (*)(id,SEL))objc_msgSend)(handle,selector):nullptr;
 bool gpu=false;unsigned sources=0;
 MTLTextureDescriptor *d=surface?sharedDescriptorRead(surface,&gpu,&sources):nil;
 if(!d) {
  // Facts first and short (the log keeps the start and the end): H = handle path, the surface's fourcc, the type it carried, its size,
  // and which of the three sources (nested property, creation properties, surface values) had anything, as bits 1, 2, 4.
  NB_SHARED_NOTE(@"native-metal: stx H f%x %lux%lu p%u%s",surface?(unsigned)IOSurfaceGetPixelFormat(surface):0,
                 surface?(unsigned long)IOSurfaceGetWidth(surface):0ul,surface?(unsigned long)IOSurfaceGetHeight(surface):0ul,sources,surface?"":" nosurf");
  return nil;
 }
 tShareKind='H';
 return sharedTextureOn((id<MTLDevice>)self,d,surface,gpu);
}
