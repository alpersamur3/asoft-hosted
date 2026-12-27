// SPDX-License-Identifier: LGPL-3.0-or-later
// ASoftware, hosted iOS 27: the accelerator's members that belong to upstream's display (RgfxAcceleratorSurfaces.cpp and
// RgfxSurfaceUserClient.cpp: IOAccel surfaces, the framebuffer's scanout and the grants of it to a client). Our display path is the
// virtio-gpu 2D one, so the reims device drives no display: no scanout, no grant, no IOAccel surface.
#include "RgfxAccelerator.hpp"

IOReturn RgfxAccelerator::registerSurface(RgfxSurfaceUserClient *, UInt32)
{
	return kIOReturnUnsupported;
}
void RgfxAccelerator::unregisterSurface(RgfxSurfaceUserClient *) {}
bool RgfxAccelerator::currentScanout(Scanout *, UInt32)
{
	return false;
}
bool RgfxAccelerator::ownsScanout(task_t, UInt32)
{
	return false;
}
UInt32 RgfxAccelerator::surfaceDisplay(UInt32)
{
	return 0;
}
IOReturn RgfxAccelerator::grantSurfaceScanout(RgfxAcceleratorUserClient *, UInt32, task_t, UInt32, Scanout *)
{
	return kIOReturnNotPermitted;
}
void RgfxAccelerator::revokeGrants(const void *) {}
bool RgfxAccelerator::grantedRange(const void *, UInt64, UInt64)
{
	return false;
}
void RgfxAccelerator::scanoutOwnerMoved(task_t) {}
