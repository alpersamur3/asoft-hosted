/*
 * ReimsGraphics, the platform-device form (ASoftware, hosted iOS 27).
 *
 * Upstream's ReimsGraphics.hpp is the reims-graphics device's DISPLAY driver (an IOFramebuffer on
 * the PCI function) and, inside it, the device's control ring: the one ring to the host besides
 * the command queues' own, which the accelerator posts the Metal processes' object lifecycle on.
 * Our display path stays (virtio-gpu 2D), so this class keeps only the device half, with the same
 * member names and the same code as upstream's (ReimsGraphics.cpp here is upstream's functions
 * from the same file, cut out unchanged; shim/README.md lists which). It is a plain IOService on
 * RgfxPlatformDevice (the platform node /arm-io/reims-gpu), not an IOFramebuffer. The display
 * members the accelerator's files call are inline stand-ins that answer "no display".
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * Upstream: reims-vgpu guest/kext/src/ReimsGraphics.hpp (LGPL-3.0-or-later OR GPL-2.0-or-later).
 */

#ifndef REIMS_GRAPHICS_HPP_
#define REIMS_GRAPHICS_HPP_

#include <IOKit/IOCommandGate.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread_call.h>

#include "RgfxAnswerWait.hpp"
#include "RgfxDeferredAnswers.hpp"
#include "RgfxRingRoom.hpp"
#include "RgfxSharedPipelines.hpp"
#include "reims_graphics_wire.h"

// The IOReturn of a wait for the host's answer that ended as `end` (RgfxAnswerWait.hpp).
inline IOReturn rgfxWaitReturn(RgfxWaitEnd end)
{
	return end == kRgfxWaitAnswered  ? kIOReturnSuccess
	       : end == kRgfxWaitTimedOut ? kIOReturnTimeout
	       : end == kRgfxWaitAborted  ? kIOReturnAborted
	                                  : kIOReturnNotReady;
}

class RgfxAccelerator;

class ReimsGraphics : public IOService {
	OSDeclareDefaultStructors(ReimsGraphics);

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;

	// ---- the display's members the accelerator's files call: no display here ----
	bool currentScanout(UInt32 *, UInt32 *, UInt32 *, UInt64 *) { return false; }
	bool ownsScanout(task_t) { return false; }
	void scanoutOwnerMoved(task_t) {}
	RgfxAccelerator *copyAccelerator() { return nullptr; }
	// The device answers for display 0 only as the owner of the rings; it drives none.
	UInt32 drivenDisplays() const { return 0; }
	ReimsGraphics *copyDisplay(UInt32) { return nullptr; }
	void nameAccelerator(const char *) {}
	bool displayColor() const { return false; }
	bool assignedLengthExported() const { return false; }
	void lockPresents() {}
	void unlockPresents() {}
	typedef void (*PipeVblankHook)(OSObject *client, UInt64 count, UInt64 time, UInt64 next);
	typedef void (*PipePresentHook)(OSObject *client, UInt64 seqno, UInt32 status, UInt64 time);
	IOReturn postPresent(UInt32, UInt32, UInt32, UInt64 *) { return kIOReturnUnsupported; }
	IOReturn postDisplayColor(UInt32, UInt32, UInt32, const UInt8 *) { return kIOReturnUnsupported; }
	bool addPipe(OSObject *, PipeVblankHook, PipePresentHook) { return false; }
	void removePipe(OSObject *) {}
	void setPipeVblankEnabled(OSObject *, bool) {}

	// ---- the device's: as upstream ----
	bool hasStarted() const { return __atomic_load_n(&started, __ATOMIC_ACQUIRE); }
	bool isHead() const { return false; }
	bool answers() const { return __atomic_load_n(&ready, __ATOMIC_ACQUIRE); }

	UInt64 roomMark() const;
	bool waitForRoom(UInt64 mark, uint64_t deadline);
	bool askForRoom();

	typedef void (*QueueInterruptHook)(OSObject *target);
	void setQueueInterrupt(OSObject *target, QueueInterruptHook hook, QueueInterruptHook filter);

	typedef bool (*ReleaseAnswerHook)(OSObject *target, UInt64 seqno, UInt32 status);
	void setReleaseAnswer(OSObject *target, ReleaseAnswerHook hook);
	IOReturn postReleases(const RgfxBlockRelease *releases, UInt32 count,
	                      UInt64 *const *waiterSeqnos, UInt32 *posted);
	IOReturn postRun(UInt32 type, const void *messages, UInt32 size, UInt32 count,
	                 UInt64 *const *waiterSeqnos, UInt32 *posted);
	IOReturn postAnswered(UInt32 type, const void *message, UInt32 size, UInt64 *waiterSeqno);

	static constexpr UInt32 kLifecycleMessageMax = RGFX_CONTROL_RING_DATA_SIZE / 2;
	static constexpr UInt32 kLifecycleReplyMax = 128;
	static constexpr UInt32 kLifecycleNoDeadline = kRgfxWaitNoDeadline;
	static constexpr UInt32 kLifecycleUntilAnswered = kRgfxWaitUntilAnswered;
	IOReturn postLifecycle(UInt32 type, const void *message, UInt32 size, UInt32 replyType,
	                       void *reply, UInt32 replyCapacity, UInt32 *replyLength, UInt64 *seqno,
	                       UInt32 timeoutMs, const UInt32 *seedOrder = nullptr);
	IOReturn postDeferred(UInt32 context, UInt32 type, const void *message, UInt32 size,
	                      UInt64 *seqno, const UInt8 *key = nullptr);
	IOReturn takeDeferred(UInt32 context, UInt64 waitFor, UInt32 timeoutMs, UInt8 *out,
	                      UInt32 capacity, UInt32 *length, UInt32 *count);
	void dropDeferred(UInt32 context);
	bool findSharedPipeline(const UInt8 *key, UInt64 seqno, UInt64 objId,
	                        RgfxPipelineReflection *out);
	void learnSharedPipeline(const UInt8 *reply, UInt32 length);
	void seedSharedPipelines();
	void forgetDeferred(UInt64 seqno);

	// The device's own: what the platform device's interrupt line calls (shim, ReimsGraphics.cpp).
	static void spiHandler(void *self);
	// The lines the GIC refused before it was up (ArmCpu: kIOReturnNotReady), attached from a thread of their own (asoft).
	static void spiLater(void *self, int wait);

private:
	static constexpr UInt32 kControlWaiters = 8;
	struct ControlWaiter {
		UInt64 seqno;
		UInt32 status;
		bool waiting;
		bool done;
	};
	struct LifecycleWaiter {
		UInt64 seqno;
		UInt32 replyType;
		UInt32 length;
		bool done;
		bool seed;
		UInt32 order;
		UInt8 reply[kLifecycleReplyMax];
	};
	static constexpr UInt32 kLifecycleWaiters = kRgfxLifecycleWaiters;
	static constexpr UInt32 kDeferredAnswers = 256;
	static constexpr UInt32 kDeferredPerContext = 64;
	typedef RgfxDeferredAnswers<kDeferredAnswers, kDeferredPerContext, kLifecycleReplyMax>
	    DeferredAnswers;
	typedef RgfxSharedPipelines<256, 8> SharedPipelines;

	UInt32 readRegister(UInt32 offset) const;
	void writeRegister(UInt32 offset, UInt32 value);
	volatile UInt8 *ring(UInt32 offset) const;
	bool tryPost(UInt32 type, const void *message, UInt32 size, UInt64 *seqno,
	             UInt64 *waiterSeqno = nullptr);
	IOReturn post(UInt32 type, const void *message, UInt32 size, UInt64 *seqno,
	              UInt64 *waiterSeqno = nullptr);
	bool writeLocked(UInt32 type, const void *message, UInt32 size, UInt64 *seqno,
	                 UInt64 *waiterSeqno);
	bool publishLocked();
	void ringControl();
	void kickWorkLoop();

	static void serviceAction(OSObject *owner, IOInterruptEventSource *sender, int count);
	void service();
	void takeCompletions();
	static IOReturn takeAction(OSObject *owner, void *, void *, void *, void *);
	void lookForAnswer(const LifecycleWaiter *w);
	void drainEvents(UInt64 end);
	void handleEvent(UInt32 type, UInt64 seqno, const volatile UInt8 *payload, UInt32 size);
	void answer(UInt64 seqno, UInt32 status);
	bool answerLifecycle(UInt32 type, UInt64 seqno, const volatile UInt8 *payload, UInt32 size);

	void quiesce();
	void teardown();
	void releaseMappings();

	IOPCIDevice *pci;
	IOMemoryMap *registerMap;
	volatile UInt8 *registers;
	IODeviceMemory *region;
	UInt64 regionSize;
	IOMemoryMap *ringMap;
	volatile UInt8 *rings;
	IOMemoryMap *controlDataMap;
	volatile UInt8 *controlData;
	IOWorkLoop *workLoop;
	IOInterruptEventSource *kick;
	IOCommandGate *lookGate;

	IOSimpleLock *submitLock;
	UInt64 produced;
	UInt64 nextSeqno;
	UInt64 consumed;
	UInt64 armedAt;

	RgfxRingRoom room;
	bool submitRoom;
	bool pipelineAnswersTaken;
	RgfxRingRoomStats roomStats;
	UInt64 roomRecords;
	UInt64 bootScreenSeqno;

	IOLock *stateLock;
	ControlWaiter controlWaiters[kControlWaiters];
	// The big tables (upstream's are members; XNU asserts an OSObject class at most 16 KiB): one allocation made at the start
	// (ReimsGraphics.cpp names them lifecycleWaiters and deferredAnswers through macros).
	struct Big {
		LifecycleWaiter lifecycleWaiters[kLifecycleWaiters];
		DeferredAnswers deferredAnswers;
	};
	Big *big;
	ReimsGraphics *device;
	SharedPipelines *sharedPipelines;

	IOSimpleLock *interruptLock;
	OSObject *queueTarget;
	QueueInterruptHook queueHook;
	IOSimpleLock *queueFilterLock;
	OSObject *queueFilterTarget;
	QueueInterruptHook queueFilter;
	OSObject *releaseTarget;
	ReleaseAnswerHook releaseHook;

	UInt32 intidCount;
	UInt32 intids[4];

	bool ready;
	bool taken;
	bool started;
};

#endif // REIMS_GRAPHICS_HPP_
