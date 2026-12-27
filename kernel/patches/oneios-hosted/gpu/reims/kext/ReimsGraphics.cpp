/*
 * ReimsGraphics, the device half (ASoftware, hosted iOS 27). SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Upstream's ReimsGraphics.cpp (reims-vgpu guest/kext/src, acb4725 tree) is an IOFramebuffer driver that also owns the device's
 * control ring. Here the ring's code is cut out of it unchanged by line range (marked "upstream N-M" below), and the rest is ours:
 * the start (registers and region from the platform device, the interrupt lines from the device tree), the work loop's pass, the
 * events the accelerator needs, the stop. No display, no pointer, no VideoToolbox service.
 */
#include "ReimsGraphics.hpp"
#include "RgfxAccelerator.hpp"
#include "RgfxAnswerLook.hpp"
#include "RgfxCompletionArm.hpp"
#include "RgfxControlRing.hpp"
#include "RgfxFeatures.hpp"
#include "RgfxLifecycleAnswers.hpp"
#include "RgfxRegionMapping.hpp"
#include "RgfxSurfaceHold.hpp"
#include "RgfxAccelTypes.hpp"
#include "RgfxTrace.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/libkern.h>

#define super IOService
// the big tables live in `big` (ReimsGraphics.hpp)
#define lifecycleWaiters (big->lifecycleWaiters)
#define deferredAnswers (big->deferredAnswers)
OSDefineMetaClassAndStructors(ReimsGraphics, IOService);

// ArmCpu (the GIC): a handler for one SPI, run in the primary interrupt context before the EOI (DroidVMVirtioGpu.cpp's).
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback,
                                      uint64_t *router);
// OneiOSReims.cpp: the interrupt lines of the device node.
extern "C" uint32_t oneios_reims_intids(uint32_t out[4]);

namespace {
// upstream 49-57
// The control ring's byte ring is a power of two, so an index wraps with a mask.
constexpr UInt32 kRingBytes = RGFX_CONTROL_RING_DATA_SIZE;
constexpr UInt32 kRingMask = kRingBytes - 1;
static_assert((kRingBytes & kRingMask) == 0, "the ring size is not a power of two");
constexpr UInt32 kHeaderBytes = sizeof(RgfxMsgHeader);

// A message's size is a multiple of this.
constexpr UInt32 kMsgAlign = 8;

// upstream 75-83, 88-156
// The ring header's fields, by their offset in it (each in a 64-byte line).
constexpr UInt32 kRingProducer = __builtin_offsetof(RgfxRingHeader, producer);
constexpr UInt32 kRingConsumer = __builtin_offsetof(RgfxRingHeader, consumer);
constexpr UInt32 kRingConsumerIdle = __builtin_offsetof(RgfxRingHeader, consumer_idle);
constexpr UInt32 kRingProducerWaiting = __builtin_offsetof(RgfxRingHeader, producer_waiting);
constexpr UInt32 kRingArmed = __builtin_offsetof(RgfxRingHeader, armed);
constexpr UInt32 kRingGuestClockOffset = __builtin_offsetof(RgfxRingHeader, guest_clock_offset_ns);
constexpr UInt32 kRingGuestClockBound = __builtin_offsetof(RgfxRingHeader, guest_clock_bound_ns);


// How long a command waits for ring space, and then for its answer. Both keep a deadline, as
// neither waits for the host's work: the ring's room frees as the host's reader takes messages
// off it into the contexts' lanes, which it does behind no compile, so a ring full for 5 s is a
// host that stopped reading; and the asks answered within kAnswerTimeoutMs are the display's
// commands, which the host's display answers on no context's lane, and the kept pipeline
// answers at the start (seedSharedPipelines), which the host reads from its store before any
// process runs, a short seed costing only a cold compile later. A wait behind a compile has no
// deadline (RgfxAnswerWait.hpp).
constexpr UInt32 kPostTimeoutMs = 5000;
constexpr UInt32 kAnswerTimeoutMs = 5000;
// How often the control ring's room line is logged at most, while posts sleep for room: a summary,
// at most once a minute (docs/conventions.md).
constexpr UInt32 kRoomLogMs = 60000;

// Answers carry the device's status; a payload the driver cannot read is
// answered with this one.
constexpr UInt32 kStatusUnreadable = 0xffffffff;

// The ring's header fields: atomic, as the protocol orders them.
inline UInt64 load64(const volatile UInt8 *p)
{
	return __atomic_load_n(reinterpret_cast<const volatile UInt64 *>(p), __ATOMIC_ACQUIRE);
}

inline void store64(volatile UInt8 *p, UInt64 value)
{
	__atomic_store_n(reinterpret_cast<volatile UInt64 *>(p), value, __ATOMIC_RELEASE);
}

inline UInt32 load32(const volatile UInt8 *p)
{
	return __atomic_load_n(reinterpret_cast<const volatile UInt32 *>(p), __ATOMIC_ACQUIRE);
}

inline void store32(volatile UInt8 *p, UInt32 value)
{
	__atomic_store_n(reinterpret_cast<volatile UInt32 *>(p), value, __ATOMIC_RELEASE);
}

inline void fullFence()
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

// Ring 0's submit ring as RgfxControlRing.hpp writes it: the rings' mapping, and the
// write-combined one of the data's span (null where none was made: every word then goes through
// the rings' mapping).
struct ControlWords {
	volatile UInt8 *rings;
	volatile UInt8 *combined;

	void data(UInt32 at, UInt64 word, bool viaCombined)
	{
		volatile UInt8 *p = viaCombined && combined ? combined + (at - kRgfxControlWcFrom)
		                                            : rings + at;
		*reinterpret_cast<volatile UInt64 *>(p) = word;
	}
	void storeFence() { rgfxStoreFence(); }
	void publish(UInt64 count) { store64(rings + RGFX_CONTROL_SUBMIT_OFFSET + kRingProducer, count); }
	void fullFence() { ::fullFence(); }
	UInt32 consumerIdle() { return load32(rings + RGFX_CONTROL_SUBMIT_OFFSET + kRingConsumerIdle); }
};

// A payload's 32-bit field, little-endian as x86-64 is.
inline UInt32 field32(const volatile UInt8 *payload, UInt32 offset)
{
	return *reinterpret_cast<const volatile UInt32 *>(payload + offset);
}
} // namespace

// upstream 235-401
// MARK: - Registers and the control rings

UInt32 ReimsGraphics::readRegister(UInt32 offset) const
{
	return rgfxRegisterRead32(registers + offset);
}

void ReimsGraphics::writeRegister(UInt32 offset, UInt32 value)
{
	rgfxRegisterWriteBarrier();
	rgfxRegisterWrite32(registers + offset, value);
}

volatile UInt8 *ReimsGraphics::ring(UInt32 offset) const
{
	return rings + offset;
}

// Puts one command on ring 0 if it fits, without blocking: callable with a
// spin lock held. The doorbell rings only when the host's consumer sleeps. A head's
// commands go on display 0's ring, as do all of the ring's calls below.
bool ReimsGraphics::tryPost(UInt32 type, const void *message, UInt32 size, UInt64 *seqno,
                            UInt64 *waiterSeqno)
{
	if (isHead())
		return device->tryPost(type, message, size, seqno, waiterSeqno);
	if (size < kHeaderBytes || size % kMsgAlign || size > kLifecycleMessageMax || !ready)
		return false;
	IOSimpleLockLock(submitLock);
	const bool written = writeLocked(type, message, size, seqno, waiterSeqno);
	const bool bell = written && publishLocked();
	IOSimpleLockUnlock(submitLock);
	if (bell)
		ringControl();
	return written;
}

// Writes one command at the producer's place if it fits, submitLock held, without publishing
// it: false where the ring has no room for it.
bool ReimsGraphics::writeLocked(UInt32 type, const void *message, UInt32 size, UInt64 *seqno,
                                UInt64 *waiterSeqno)
{
	volatile UInt8 *header = ring(RGFX_CONTROL_SUBMIT_OFFSET);
	ControlWords words = {rings, controlData};
	UInt64 used = produced - load64(header + kRingConsumer);
	UInt32 offset = static_cast<UInt32>(produced) & kRingMask;
	UInt32 tail = kRingBytes - offset;
	UInt32 pad = tail < size ? tail : 0;
	if (used > kRingBytes || kRingBytes - used < static_cast<UInt64>(pad) + size)
		return false;
	if (pad) {
		// A message never wraps: type 0 pads to the ring's end. When 8
		// bytes are left, they hold its type and size alone.
		const UInt32 padHeader[4] = {RGFX_MSG_PAD, pad, 0, 0};
		rgfxControlWrite(words, offset, padHeader, pad >= kHeaderBytes ? 16 : 8);
		produced += pad;
		offset = 0;
	}
	UInt64 s = nextSeqno++;
	if (waiterSeqno)
		__atomic_store_n(waiterSeqno, s, __ATOMIC_RELEASE);
	// The caller filled the payload fields; the header is stamped here.
	const RgfxMsgHeader h = {type, size, s};
	rgfxControlWrite(words, offset, &h, kHeaderBytes);
	rgfxControlWrite(words, offset + kHeaderBytes, static_cast<const UInt8 *>(message) + kHeaderBytes,
	                 size - kHeaderBytes);
	produced += size;
	if (seqno)
		*seqno = s;
	return true;
}

// Publishes what writeLocked wrote, submitLock held, after it: whether the host's consumer sleeps,
// and ringControl is to wake it once the lock is let go (rgfxControlPublishWantsBell).
bool ReimsGraphics::publishLocked()
{
	ControlWords words = {rings, controlData};
	return rgfxControlPublishWantsBell(words, produced);
}

// Ring 0's doorbell, out of submitLock: its write exits to the host, which no other CPU's post
// waits out.
void ReimsGraphics::ringControl()
{
	writeRegister(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
}

// Puts one command on ring 0, waiting for space (waitForRoom): thread context only. A message
// that can never fit is refused at once.
IOReturn ReimsGraphics::post(UInt32 type, const void *message, UInt32 size, UInt64 *seqno,
                             UInt64 *waiterSeqno)
{
	if (isHead())
		return device->post(type, message, size, seqno, waiterSeqno);
	if (size < kHeaderBytes || size % kMsgAlign || size > kLifecycleMessageMax)
		return kIOReturnBadArgument;
	uint64_t deadline = 0;
	clock_interval_to_deadline(kPostTimeoutMs, kMillisecondScale, &deadline);
	for (;;) {
		const UInt64 mark = roomMark();
		if (tryPost(type, message, size, seqno, waiterSeqno))
			return kIOReturnSuccess;
		if (!ready)
			return kIOReturnNotReady;
		if (askForRoom() && tryPost(type, message, size, seqno, waiterSeqno))
			return kIOReturnSuccess;
		if (!waitForRoom(mark, deadline)) {
			// Once per command type a boot: every post meets a ring that stays full.
			static char site;
			if (rgfxFirstCalls(&site, type, 1))
				IOLog("ReimsGraphics: command %u: the control ring stayed full\n", type);
			return ready ? kIOReturnTimeout : kIOReturnNotReady;
		}
	}
}

UInt64 ReimsGraphics::roomMark() const
{
	return rgfxRingRoomMark(isHead() ? device->room : room);
}

bool ReimsGraphics::askForRoom()
{
	if (isHead())
		return device->askForRoom();
	if (!submitRoom)
		return false;
	store32(ring(RGFX_CONTROL_SUBMIT_OFFSET) + kRingProducerWaiting, 1);
	fullFence();
	return true;
}

bool ReimsGraphics::waitForRoom(UInt64 mark, uint64_t deadline)
{
	if (isHead())
		return device->waitForRoom(mark, deadline);
	uint64_t backstop = 0;
	nanoseconds_to_absolutetime(static_cast<uint64_t>(rgfxRingRoomBackstopUs(submitRoom)) * 1000,
	                            &backstop);
	rgfxRingRoomWait(room);
	bool log = false;
	RgfxRingRoomStats seen = {};
	IOLockLock(stateLock);
	if (ready && rgfxRingRoomSleeps(room, mark)) {
		const uint64_t from = mach_absolute_time();
		const wait_result_t r = IOLockSleepDeadline(
		    stateLock, &room, rgfxRingRoomSleepUntil(from, backstop, deadline), THREAD_UNINT);
		uint64_t ns = 0, nowNs = 0;
		const uint64_t to = mach_absolute_time();
		absolutetime_to_nanoseconds(to - from, &ns);
		absolutetime_to_nanoseconds(to, &nowNs);
		log = rgfxRingRoomNote(roomStats, ns, r == THREAD_AWAKENED, nowNs,
		                       static_cast<uint64_t>(kRoomLogMs) * 1000000ull);
		seen = roomStats;
	}
	IOLockUnlock(stateLock);
	rgfxRingRoomDone(room);
	if (log)
		IOLog("ReimsGraphics: control ring room: %llu sleeps (%llu woken by a pass), %llu us "
		      "asleep in all, %llu us at most; %llu SUBMIT_ROOM records taken\n",
		      seen.sleeps, seen.woken, seen.sleptNs / 1000, seen.mostNs / 1000,
		      __atomic_load_n(&roomRecords, __ATOMIC_RELAXED));
	return ready && mach_absolute_time() < deadline;
}

// Sends a display-control command and waits for its answer, COMPLETE or DISPLAYS, which the
// work loop hands over: thread context only, never on the work loop.
// upstream 471-703 (command() at 402-470 is the display's)
IOReturn ReimsGraphics::postLifecycle(UInt32 type, const void *message, UInt32 size,
                                      UInt32 replyType, void *reply, UInt32 replyCapacity,
                                      UInt32 *replyLength, UInt64 *seqno, UInt32 timeoutMs,
                                      const UInt32 *seedOrder)
{
	if (replyLength)
		*replyLength = 0;
	if (!replyType)
		return post(type, message, size, seqno);
	// An answer the event handler would drop: no thread waits for it, as none would wake.
	if (!rgfxLifecycleAnswer(replyType)) {
		IOLog("ReimsGraphics: lifecycle %u: no event of type %u answers a waiter\n", type,
		      replyType);
		return kIOReturnUnsupported;
	}

	// Take a waiter of the ask's kind, so the answer finds this thread once the message is on the
	// ring. Both waits, for the waiter and for the answer, are in `timeoutMs`'s mode
	// (RgfxAnswerWait.hpp), and end where the device stops: quiesce wakes them.
	uint64_t deadline = 0;
	if (rgfxWaitHasDeadline(timeoutMs))
		clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
	const UInt32 interruptible =
	    rgfxWaitInterruptible(timeoutMs) ? THREAD_INTERRUPTIBLE : THREAD_UNINT;
	// Sleeps on `event` under stateLock until woken, or past the deadline where there is one.
	auto sleepOn = [this, deadline, interruptible](void *event) {
		const wait_result_t r =
		    deadline ? IOLockSleepDeadline(stateLock, event, deadline, interruptible)
		             : IOLockSleep(stateLock, event, interruptible);
		return r == THREAD_TIMED_OUT     ? kRgfxSleepTimedOut
		       : r == THREAD_INTERRUPTED ? kRgfxSleepInterrupted
		                                 : kRgfxSleepWoken;
	};
	auto upNow = [this] { return answers(); };
	const RgfxWaiterKind kind = rgfxWaiterKind(type);
	LifecycleWaiter *w = nullptr;
	IOLockLock(stateLock);
	const RgfxWaitEnd took = rgfxAwait(
	    [this, kind, &w] {
		    const int32_t at = rgfxFreeWaiter(
		        kind, [this](uint32_t i) { return lifecycleWaiters[i].replyType == 0; });
		    w = at >= 0 ? &lifecycleWaiters[at] : nullptr;
		    return w != nullptr;
	    },
	    upNow, [&sleepOn, this] { return sleepOn(lifecycleWaiters); });
	// No waiter, the message not posted: kIOReturnBusy where the wait for one ended at its
	// deadline or at the thread's abort, so the caller never takes it for a message posted and
	// unanswered (kIOReturnTimeout, kIOReturnAborted below).
	if (took != kRgfxWaitAnswered) {
		IOLockUnlock(stateLock);
		if (took == kRgfxWaitStopped)
			return kIOReturnNotReady;
		static char untaken;
		if (rgfxFirstCalls(&untaken, (static_cast<UInt64>(type) << 32) | took, 1))
			IOLog("ReimsGraphics: lifecycle %u: every waiter of its kind is taken, %s\n", type,
			      took == kRgfxWaitTimedOut ? "past its deadline" : "and its thread aborted");
		return kIOReturnBusy;
	}
	w->seqno = 0;
	w->replyType = replyType;
	w->length = 0;
	w->done = false;
	w->seed = seedOrder != nullptr;
	w->order = seedOrder ? *seedOrder : 0;
	IOLockUnlock(stateLock);

	UInt64 s = 0;
	IOReturn r = post(type, message, size, &s, &w->seqno);
	// Most answers come within tens of microseconds: looked for here first (RgfxAnswerLook.hpp).
	if (r == kIOReturnSuccess)
		lookForAnswer(w);
	IOLockLock(stateLock);
	// Each waiter sleeps on its own `done`, so an answer wakes only the thread it is for, not
	// every waiter (which, with many in flight, would herd on stateLock and starve the work loop
	// that delivers the answers). The free event below stays the shared array, a slot's seekers'.
	if (r == kIOReturnSuccess)
		r = rgfxWaitReturn(rgfxAwait([w] { return w->done; }, upNow,
		                             [&sleepOn, w] { return sleepOn(&w->done); }));
	if (r == kIOReturnSuccess) {
		UInt32 n = w->length < replyCapacity ? w->length : replyCapacity;
		memcpy(reply, w->reply, n);
		if (replyLength)
			*replyLength = n;
	}
	w->replyType = 0;
	w->seqno = 0;
	w->seed = false;
	IOLockWakeup(stateLock, lifecycleWaiters, false);
	IOLockUnlock(stateLock);
	// Once per command type and end a boot (docs/conventions.md).
	static char unanswered;
	if ((r == kIOReturnTimeout || r == kIOReturnAborted || r == kIOReturnNotReady) &&
	    rgfxFirstCalls(&unanswered, (static_cast<UInt64>(type) << 32) | static_cast<UInt32>(r),
	                   1))
		IOLog("ReimsGraphics: lifecycle %u (seqno %llu): no answer: %s\n", type, s,
		      r == kIOReturnTimeout   ? "its deadline passed"
		      : r == kIOReturnAborted ? "its thread was aborted"
		                              : "the device stopped");
	if (seqno)
		*seqno = s;
	return r;
}

IOReturn ReimsGraphics::postDeferred(UInt32 context, UInt32 type, const void *message,
                                     UInt32 size, UInt64 *seqno, const UInt8 *key)
{
	IOLockLock(stateLock);
	const int slot = deferredAnswers.reserve(context, key);
	IOLockUnlock(stateLock);
	if (slot < 0)
		return kIOReturnNoResources;
	UInt64 s = 0;
	// The slot's seqno is stamped before the device can see the create, so its answer finds it.
	IOReturn r = post(type, message, size, &s, deferredAnswers.seqnoOf(slot));
	if (r != kIOReturnSuccess) {
		IOLockLock(stateLock);
		deferredAnswers.cancel(slot);
		IOLockUnlock(stateLock);
	}
	if (seqno)
		*seqno = s;
	return r;
}

IOReturn ReimsGraphics::takeDeferred(UInt32 context, UInt64 waitFor, UInt32 timeoutMs, UInt8 *out,
                                     UInt32 capacity, UInt32 *length, UInt32 *count)
{
	uint64_t deadline = 0;
	if (rgfxWaitHasDeadline(timeoutMs))
		clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
	const UInt32 interruptible =
	    rgfxWaitInterruptible(timeoutMs) ? THREAD_INTERRUPTIBLE : THREAD_UNINT;
	IOLockLock(stateLock);
	const RgfxWaitEnd end = rgfxAwait(
	    [this, context, waitFor] {
		    return waitFor == 0 ||
		           deferredAnswers.state(context, waitFor) != DeferredAnswers::kWaiting;
	    },
	    [this] { return answers(); },
	    [this, deadline, interruptible] {
		    const wait_result_t r =
		        deadline
		            ? IOLockSleepDeadline(stateLock, &deferredAnswers, deadline, interruptible)
		            : IOLockSleep(stateLock, &deferredAnswers, interruptible);
		    return r == THREAD_TIMED_OUT     ? kRgfxSleepTimedOut
		           : r == THREAD_INTERRUPTED ? kRgfxSleepInterrupted
		                                     : kRgfxSleepWoken;
	    });
	*length = deferredAnswers.take(context, out, capacity, count);
	IOLockUnlock(stateLock);
	const IOReturn r = rgfxWaitReturn(end);
	// Once per end a boot (docs/conventions.md).
	static char unanswered;
	if (r != kIOReturnSuccess && rgfxFirstCalls(&unanswered, static_cast<UInt32>(r), 1))
		IOLog("ReimsGraphics: context %u: no answer to its deferred create (seqno %llu): %s\n",
		      context, waitFor,
		      r == kIOReturnTimeout   ? "its deadline passed"
		      : r == kIOReturnAborted ? "its thread was aborted"
		                              : "the device stopped");
	return r;
}

void ReimsGraphics::dropDeferred(UInt32 context)
{
	IOLockLock(stateLock);
	deferredAnswers.drop(context);
	IOLockWakeup(stateLock, &deferredAnswers, false);
	IOLockUnlock(stateLock);
}

void ReimsGraphics::forgetDeferred(UInt64 seqno)
{
	IOLockLock(stateLock);
	deferredAnswers.forget(seqno);
	IOLockUnlock(stateLock);
}

bool ReimsGraphics::findSharedPipeline(const UInt8 *key, UInt64 seqno, UInt64 objId,
                                       RgfxPipelineReflection *out)
{
	if (!sharedPipelines)
		return false;
	IOLockLock(stateLock);
	const bool found = sharedPipelines->find(key, seqno, objId, out);
	IOLockUnlock(stateLock);
	return found;
}

void ReimsGraphics::learnSharedPipeline(const UInt8 *reply, UInt32 length)
{
	if (!sharedPipelines)
		return;
	IOLockLock(stateLock);
	sharedPipelines->learn(reply, length);
	IOLockUnlock(stateLock);
}

void ReimsGraphics::seedSharedPipelines()
{
	if (!sharedPipelines || !pipelineAnswersTaken)
		return;
	// A query's answers fill at most a quarter of the completion ring, so its other events go on.
	constexpr UInt32 kSeedBatch = 64;
	static_assert(kSeedBatch * SharedPipelines::kKeyedReplyBytes <= kRingBytes / 4,
	              "a seed's answers leave the completion ring room");
	UInt32 handed = 0;
	while (handed < SharedPipelines::kSeeds) {
		RgfxPipelineAnswersQuery query;
		bzero(&query, sizeof(query));
		query.first = handed;
		query.most = kSeedBatch;
		RgfxComplete reply;
		bzero(&reply, sizeof(reply));
		UInt32 length = 0;
		const UInt32 order = handed;
		IOReturn r = postLifecycle(RGFX_CMD_PIPELINE_ANSWERS, &query, sizeof(query),
		                           RGFX_EVT_COMPLETE, &reply, sizeof(reply), &length, nullptr,
		                           kAnswerTimeoutMs, &order);
		if (r != kIOReturnSuccess || length < sizeof(reply) || reply.status > kSeedBatch) {
			IOLog("ReimsGraphics: the device's kept pipeline answers stop at %u (0x%x, %u)\n",
			      handed, r, reply.status);
			break;
		}
		handed += reply.status;
		if (reply.status < kSeedBatch)
			break;
	}
	IOLockLock(stateLock);
	const UInt32 kept = sharedPipelines->size();
	IOLockUnlock(stateLock);
	IOLog("ReimsGraphics: %u pipeline answers of earlier runs from the device, %u kept\n", handed,
	      kept);
}
// upstream 830-833
void ReimsGraphics::serviceAction(OSObject *owner, IOInterruptEventSource *, int)
{
	static_cast<ReimsGraphics *>(owner)->service();
}
// upstream 961-1062
// The completion ring drained, then its interrupt armed and the ring looked at again, so an event
// published meanwhile is never left without one; armed only where something changed since the
// last arm found it empty (RgfxCompletionArm.hpp): in the work loop's gate (service, takeAction).
void ReimsGraphics::takeCompletions()
{
	struct Ring {
		ReimsGraphics *self;
		volatile UInt8 *events;
		uint64_t producer() { return load64(events + kRingProducer); }
		void take(uint64_t end) { self->drainEvents(end); }
		void arm()
		{
			store32(events + kRingArmed, 1);
			fullFence();
		}
	} completions = {this, ring(RGFX_CONTROL_COMPLETE_OFFSET)};
	rgfxTakeAndArm(completions, consumed, armedAt);
}

// A waiter's take of the completion ring (lookForAnswer), in the work loop's gate as the work
// loop's own; the rest of service() follows at the interrupt the record raised.
IOReturn ReimsGraphics::takeAction(OSObject *owner, void *, void *, void *, void *)
{
	ReimsGraphics *self = static_cast<ReimsGraphics *>(owner);
	if (self->ready)
		self->takeCompletions();
	return kIOReturnSuccess;
}

// Looks for `w`'s answer for at most kRgfxAnswerLookNs (RgfxAnswerLook.hpp), taking the
// completion ring in the work loop's gate where it holds a record the work loop has not taken,
// and the gate is free (lookGate's attemptAction): it never waits for it, as its holder may wait
// for a lock this thread's caller holds (the event hooks take the release table's lock and the
// pipe clients'), which only the sleep's deadline below bounds. A device that stops meanwhile ends
// the look: its caller then waits as before.
void ReimsGraphics::lookForAnswer(const LifecycleWaiter *w)
{
	IOCommandGate *gate = lookGate;
	if (!ready || !gate)
		return;
	gate->retain();
	volatile UInt8 *events = ring(RGFX_CONTROL_COMPLETE_OFFSET);
	uint64_t span = 0;
	nanoseconds_to_absolutetime(kRgfxAnswerLookNs, &span);
	rgfxLookForAnswer(
	    mach_absolute_time() + span, [] { return mach_absolute_time(); },
	    [this, w] {
		    return !__atomic_load_n(&ready, __ATOMIC_RELAXED) ||
		           __atomic_load_n(&w->done, __ATOMIC_ACQUIRE);
	    },
	    [events] { return load64(events + kRingProducer) != load64(events + kRingConsumer); },
	    [this, gate] {
		    return gate->attemptAction(&ReimsGraphics::takeAction, this) == kIOReturnSuccess;
	    },
	    [] { rgfxAnswerLookPause(); });
	gate->release();
}

void ReimsGraphics::drainEvents(UInt64 end)
{
	volatile UInt8 *header = ring(RGFX_CONTROL_COMPLETE_OFFSET);
	volatile UInt8 *bytes = header + RGFX_RING_HEADER_SIZE;
	const UInt64 from = consumed;
	while (consumed != end) {
		static char outOfRange;
		if (end - consumed > kRingBytes) {
			if (rgfxFirstCalls(&outOfRange, 0, 1))
				IOLog("ReimsGraphics: the completion ring's producer is out of range; skipping to "
				      "it\n");
			consumed = end;
			break;
		}
		UInt32 offset = static_cast<UInt32>(consumed % kRingBytes);
		UInt32 tail = kRingBytes - offset;
		if (tail < kHeaderBytes) {
			// Too few bytes for a header: the producer padded to the end.
			consumed += tail;
			continue;
		}
		const volatile UInt8 *m = bytes + offset;
		UInt32 type = field32(m, 0);
		UInt32 size = field32(m, 4);
		UInt64 seqno = *reinterpret_cast<const volatile UInt64 *>(m + 8);
		if (type == RGFX_MSG_PAD) {
			consumed += tail;
			continue;
		}
		if (size < kHeaderBytes || size % kMsgAlign || size > tail || size > end - consumed) {
			static char malformed;
			if (rgfxFirstCalls(&malformed, type, 1))
				IOLog("ReimsGraphics: malformed event (type %u, size %u); skipping the ring's "
				      "contents\n",
				      type, size);
			consumed = end;
			break;
		}
		handleEvent(type, seqno, m + kHeaderBytes, size - kHeaderBytes);
		consumed += size;
	}
	if (consumed != from)
		store64(header + kRingConsumer, consumed);
}
// upstream 1391-1482
bool ReimsGraphics::answerLifecycle(UInt32 type, UInt64 seqno, const volatile UInt8 *payload,
                                    UInt32 size)
{
	if (seqno == 0)
		return false;
	bool found = false;
	IOLockLock(stateLock);
	// A seed's answers (seedSharedPipelines): into the shared pipelines, in the order they come.
	for (UInt32 i = 0; type == RGFX_EVT_PIPELINE_REFLECTION && i < kLifecycleWaiters && !found;
	     i++) {
		LifecycleWaiter &w = lifecycleWaiters[i];
		if (!w.seed || w.done || __atomic_load_n(&w.seqno, __ATOMIC_ACQUIRE) != seqno)
			continue;
		found = true;
		UInt8 reply[SharedPipelines::kKeyedReplyBytes];
		RgfxMsgHeader h = {type, size + kHeaderBytes, seqno};
		UInt32 n = size + kHeaderBytes < sizeof(reply) ? size + kHeaderBytes : sizeof(reply);
		memcpy(reply, &h, kHeaderBytes);
		for (UInt32 b = kHeaderBytes; b < n; b++)
			reply[b] = payload[b - kHeaderBytes];
		if (sharedPipelines)
			sharedPipelines->seed(reply, n, w.order);
		w.order++;
	}
	for (UInt32 i = 0; i < kLifecycleWaiters && !found; i++) {
		LifecycleWaiter &w = lifecycleWaiters[i];
		if (w.replyType != type || w.done ||
		    __atomic_load_n(&w.seqno, __ATOMIC_ACQUIRE) != seqno)
			continue;
		found = true;
		RgfxMsgHeader h = {type, size + kHeaderBytes, seqno};
		UInt32 n = size + kHeaderBytes < kLifecycleReplyMax ? size + kHeaderBytes
		                                                    : kLifecycleReplyMax;
		memcpy(w.reply, &h, kHeaderBytes);
		for (UInt32 b = kHeaderBytes; b < n; b++)
			w.reply[b] = payload[b - kHeaderBytes];
		w.length = n;
		w.done = true;
		// Only the thread this answer is for: its own `done` event, one thread.
		IOLockWakeup(stateLock, &w.done, true);
	}
	// Else a deferred create's (postDeferred), kept for its process to take; its waiters, if any,
	// look again. The shared pipelines take the device's own answer (RgfxSharedPipelines::
	// answered): one posted for a kept answer whose pipeline the device did not make forgets the
	// kept answer, so the next equal create waits for its own, and a made pipeline's keyed answer
	// replaces the kept one, so a kept answer the device answers otherwise (a seed of an earlier
	// run) answers no later create.
	bool refused = false;
	UInt8 refusedKey[DeferredAnswers::kKeyBytes];
	if (!found && deferredAnswers.answer(RgfxMsgHeader{type, size + kHeaderBytes, seqno},
	                                     payload, size, &refused, refusedKey)) {
		found = true;
		if (sharedPipelines) {
			UInt8 reply[SharedPipelines::kKeyedReplyBytes];
			RgfxMsgHeader h = {type, size + kHeaderBytes, seqno};
			UInt32 n = size + kHeaderBytes < sizeof(reply) ? size + kHeaderBytes : sizeof(reply);
			memcpy(reply, &h, kHeaderBytes);
			for (UInt32 b = kHeaderBytes; b < n; b++)
				reply[b] = payload[b - kHeaderBytes];
			sharedPipelines->answered(reply, n, refused ? refusedKey : nullptr);
		}
		IOLockWakeup(stateLock, &deferredAnswers, false);
	}
	IOLockUnlock(stateLock);
	return found;
}

// Hands a display-control answer (a COMPLETE or a DISPLAYS) to its command() thread, matched by
// seqno. A COMPLETE no command() waits for (a PRESENT_SURFACE's, which the pipe clients take
// instead) matches no waiter and is dropped.
void ReimsGraphics::answer(UInt64 seqno, UInt32 status)
{
	if (seqno == 0)
		return;
	IOLockLock(stateLock);
	for (UInt32 i = 0; i < kControlWaiters; i++) {
		ControlWaiter &w = controlWaiters[i];
		if (w.waiting && !w.done && __atomic_load_n(&w.seqno, __ATOMIC_ACQUIRE) == seqno) {
			w.status = status;
			w.done = true;
			// Only the thread this answer is for: its own `done` event, one thread.
			IOLockWakeup(stateLock, &w.done, true);
			break;
		}
	}
	IOLockUnlock(stateLock);
}

// Takes the displays' modes from a DISPLAYS answer (RgfxDisplayTable.hpp, rgfxListDisplays), and
// where the host took DISPLAY_SCALE each one's host screen's scale, the record after its own, into
// display 0's framebuffer and each head's (takeListing). Where the framebuffer took MULTI_DISPLAY,
// the start's first answer fixes how many displays the kext drives. Returns the answer's status.
// upstream 3629-3748
void ReimsGraphics::setQueueInterrupt(OSObject *target, QueueInterruptHook hook,
                                      QueueInterruptHook filter)
{
	if (!hook)
		target = nullptr;
	if (target)
		target->retain();
	// The filter holds no reference of its own: it lets go of the old target before the
	// reference below goes.
	if (queueFilterLock) {
		IOInterruptState is = IOSimpleLockLockDisableInterrupt(queueFilterLock);
		queueFilterTarget = target;
		queueFilter = target ? filter : nullptr;
		IOSimpleLockUnlockEnableInterrupt(queueFilterLock, is);
	}
	IOSimpleLockLock(interruptLock);
	OSObject *old = queueTarget;
	queueTarget = target;
	queueHook = target ? hook : nullptr;
	IOSimpleLockUnlock(interruptLock);
	if (old)
		old->release();
}

void ReimsGraphics::setReleaseAnswer(OSObject *target, ReleaseAnswerHook hook)
{
	if (!hook)
		target = nullptr;
	if (target)
		target->retain();
	IOSimpleLockLock(interruptLock);
	OSObject *old = releaseTarget;
	releaseTarget = target;
	releaseHook = target ? hook : nullptr;
	IOSimpleLockUnlock(interruptLock);
	if (old)
		old->release();
}

IOReturn ReimsGraphics::postAnswered(UInt32 type, const void *message, UInt32 size,
                                     UInt64 *waiterSeqno)
{
	return post(type, message, size, nullptr, waiterSeqno);
}

IOReturn ReimsGraphics::postReleases(const RgfxBlockRelease *releases, UInt32 count,
                                     UInt64 *const *waiterSeqnos, UInt32 *posted)
{
	static_assert(sizeof(RgfxBlockRelease) % kMsgAlign == 0 &&
	                  sizeof(RgfxBlockRelease) <= kLifecycleMessageMax,
	              "a release is not a whole message");
	return postRun(RGFX_CMD_BLOCK_RELEASE, releases, sizeof(*releases), count, waiterSeqnos,
	               posted);
}

IOReturn ReimsGraphics::postRun(UInt32 type, const void *messages, UInt32 size, UInt32 count,
                                UInt64 *const *waiterSeqnos, UInt32 *posted)
{
	*posted = 0;
	const UInt8 *bytes = static_cast<const UInt8 *>(messages);
	// Each message's type and size, the run's or, with `type` 0, its own header's.
	auto at = [&](size_t offset, UInt32 *t, UInt32 *n) {
		*t = type;
		*n = size;
		if (type == 0) {
			RgfxMsgHeader h;
			memcpy(&h, bytes + offset, sizeof(h));
			*t = h.type;
			*n = h.size;
		}
	};
	size_t length = 0;
	for (UInt32 i = 0; i < count; i++) {
		UInt32 t = 0, n = 0;
		at(length, &t, &n);
		if (n < kHeaderBytes || n % kMsgAlign || n > kLifecycleMessageMax)
			return kIOReturnBadArgument;
		length += n;
	}
	uint64_t deadline = 0;
	clock_interval_to_deadline(kPostTimeoutMs, kMillisecondScale, &deadline);
	// As many as fit, under one hold of the ring's lock and with one doorbell at most: whether
	// all are posted. `next` is where the first not yet posted lies.
	size_t next = 0;
	auto look = [&]() {
		UInt32 n = 0;
		IOSimpleLockLock(submitLock);
		while (*posted + n < count) {
			UInt32 t = 0, m = 0;
			at(next, &t, &m);
			if (!writeLocked(t, bytes + next, m, nullptr,
			                 waiterSeqnos ? waiterSeqnos[*posted + n] : nullptr))
				break;
			next += m;
			n++;
		}
		const bool bell = n && publishLocked();
		IOSimpleLockUnlock(submitLock);
		if (bell)
			ringControl();
		*posted += n;
		return *posted == count;
	};
	while (*posted < count) {
		if (!ready)
			return kIOReturnNotReady;
		const UInt64 mark = roomMark();
		if (look() || (askForRoom() && look()))
			break;
		if (!waitForRoom(mark, deadline)) {
			UInt32 t = 0, m = 0;
			at(next, &t, &m);
			static char site;
			if (rgfxFirstCalls(&site, t, 1))
				IOLog("ReimsGraphics: command %u: the control ring stayed full\n", t);
			return ready ? kIOReturnTimeout : kIOReturnNotReady;
		}
	}
	return kIOReturnSuccess;
}

// ---- ours --------------------------------------------------------------------------------------------------------------------

void ReimsGraphics::kickWorkLoop()
{
	if (kick)
		kick->interruptOccurred(nullptr, nullptr, 0);
}

// The device's interrupt line (a level SPI the host drives), in the primary interrupt context before the EOI: upstream's vector
// filter (the accelerator looks at its queues' completion rings, queueFilter), then the work loop's pass (kick), as upstream's
// filterAction at 839-849 did for the MSI-X vector.
void ReimsGraphics::spiHandler(void *context)
{
	ReimsGraphics *self = static_cast<ReimsGraphics *>(context);
	if (!self || !__atomic_load_n(&self->ready, __ATOMIC_ACQUIRE))
		return;
	if (self->queueFilterLock) {
		IOSimpleLockLock(self->queueFilterLock);
		if (self->queueFilter)
			self->queueFilter(self->queueFilterTarget);
		IOSimpleLockUnlock(self->queueFilterLock);
	}
	self->kickWorkLoop();
}

// The lines refused while the GIC was not up: tried again every 20 ms for up to 60 s (asoft).
void ReimsGraphics::spiLater(void *context, int)
{
	ReimsGraphics *self = static_cast<ReimsGraphics *>(context);
	uint32_t intids[4] = {};
	const uint32_t n = oneios_reims_intids(intids);
	for (uint32_t i = 0; i < n; i++) {
		IOReturn r = kIOReturnNotReady;
		uint32_t waited = 0;
		while ((r = armcpu_spi_attach(intids[i], true, spiHandler, self, nullptr, nullptr)) == kIOReturnNotReady && waited < 60000) {
			IOSleep(20);
			waited += 20;
		}
		if (r == kIOReturnSuccess)
			__atomic_add_fetch(&self->intidCount, 1, __ATOMIC_RELAXED);
		IOLog("asoft-reims: interrupt %u: SPI %u attached after %u ms: %#x\n", i, intids[i], waited, r);
	}
	self->kickWorkLoop();
	self->release();
}

// upstream 856-892 without the displays: drains the completion ring, wakes the posts waiting for room, and gives the accelerator
// its look at the queues' rings.
void ReimsGraphics::service()
{
	if (!ready)
		return;
	takeCompletions();
	if (rgfxRingRoomPass(room)) {
		IOLockLock(stateLock);
		IOLockWakeup(stateLock, &room, false);
		IOLockUnlock(stateLock);
	}
	IOSimpleLockLock(interruptLock);
	OSObject *queues = queueTarget;
	QueueInterruptHook queuesHook = queueHook;
	if (queues)
		queues->retain();
	IOSimpleLockUnlock(interruptLock);
	if (queues) {
		queuesHook(queues);
		queues->release();
	}
}

// upstream 1064-1267 without the display's, the pointer's and the VideoToolbox's events: the accelerator's.
void ReimsGraphics::handleEvent(UInt32 type, UInt64 seqno, const volatile UInt8 *payload, UInt32 size)
{
	switch (type) {
	case RGFX_EVT_COMPLETE: {
		if (answerLifecycle(type, seqno, payload, size))
			return;
		UInt32 status = size >= sizeof(uint32_t) ? field32(payload, 0) : kStatusUnreadable;
		// A block release's, which no thread waits for: the accelerator's.
		IOSimpleLockLock(interruptLock);
		OSObject *releases = releaseTarget;
		ReleaseAnswerHook releasesHook = releaseHook;
		if (releases)
			releases->retain();
		IOSimpleLockUnlock(interruptLock);
		if (releases) {
			const bool released = releasesHook(releases, seqno, status);
			releases->release();
			if (released)
				return;
		}
		answer(seqno, status);
		return;
	}
	case RGFX_EVT_SUBMIT_ROOM:
		__atomic_fetch_add(&roomRecords, 1, __ATOMIC_RELAXED);
		return;
	case RGFX_EVT_SURFACE_HOLD_LOWERED:
		return;
	default:
		if (rgfxLifecycleAnswer(type))
			answerLifecycle(type, seqno, payload, size);
		return;
	}
}

bool ReimsGraphics::start(IOService *provider)
{
	pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci)
		return false;
	device = this;
	if (!big) {
		big = static_cast<Big *>(IOMalloc(sizeof(Big)));
		if (big)
			bzero(big, sizeof(Big));
	}
	if (!big)
		return false;
	submitLock = IOSimpleLockAlloc();
	interruptLock = IOSimpleLockAlloc();
	queueFilterLock = IOSimpleLockAlloc();
	stateLock = IOLockAlloc();
	if (!submitLock || !interruptLock || !queueFilterLock || !stateLock)
		return false;
	if (!sharedPipelines)
		sharedPipelines = static_cast<SharedPipelines *>(IOMalloc(sizeof(SharedPipelines)));
	if (sharedPipelines)
		sharedPipelines->clear();
	started = false;
	nextSeqno = 1;
	taken = false;
	submitRoom = false;
	pipelineAnswersTaken = false;
	roomStats = {};
	roomRecords = 0;
	bootScreenSeqno = 0;
	pci->setMemoryEnable(true);
	pci->setBusMasterEnable(true);

	UInt32 count = 0;
	registerMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
	if (!registerMap) {
		IOLog("asoft-reims: the register block is not mapped\n");
		goto fail;
	}
	registers = reinterpret_cast<volatile UInt8 *>(registerMap->getVirtualAddress());
	{
		const UInt32 magic = readRegister(RGFX_REG_MAGIC), version = readRegister(RGFX_REG_VERSION);
		IOLog("asoft-reims: registers mapped at %p: MAGIC %#x (want %#x), VERSION %u (want %u)\n", registers, magic, RGFX_MAGIC, version,
		      RGFX_VERSION);
		if (magic != RGFX_MAGIC) {
			IOLog("asoft-reims: not the device: magic %#x\n", magic);
			goto fail;
		}
		if (version != RGFX_VERSION) {
			IOLog("asoft-reims: the device speaks wire version %u, this kext %u: not starting\n", version, RGFX_VERSION);
			goto fail;
		}
	}
	region = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
	if (!region) {
		IOLog("asoft-reims: no region\n");
		goto fail;
	}
	region->retain();
	regionSize = (static_cast<UInt64>(readRegister(RGFX_REG_REGION_SIZE_HI)) << 32) | readRegister(RGFX_REG_REGION_SIZE_LO);
	if (regionSize > region->getLength())
		regionSize = region->getLength();
	if (regionSize <= RGFX_ALLOCATIONS_OFFSET) {
		IOLog("asoft-reims: the region is too small: %#llx bytes\n", regionSize);
		goto fail;
	}
	ringMap = region->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache, 0, RGFX_ALLOCATIONS_OFFSET);
	if (!ringMap) {
		IOLog("asoft-reims: the region's rings are not mapped\n");
		goto fail;
	}
	rings = reinterpret_cast<volatile UInt8 *>(ringMap->getVirtualAddress());
	IOLog("asoft-reims: region mapped: %#llx bytes (of %#llx), rings at %p\n", regionSize, region->getLength(), rings);
	if (kRgfxControlWriteCombines) {
		IODeviceMemory *span = IODeviceMemory::withRange(region->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone) + kRgfxControlWcFrom,
		                                                 kRgfxControlWcTo - kRgfxControlWcFrom);
		if (span) {
			controlDataMap = span->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache, 0,
			                                           kRgfxControlWcTo - kRgfxControlWcFrom);
			span->release();
		}
		if (controlDataMap)
			controlData = reinterpret_cast<volatile UInt8 *>(controlDataMap->getVirtualAddress());
	}
	workLoop = IOWorkLoop::workLoop();
	if (workLoop)
		kick = IOInterruptEventSource::interruptEventSource(this, serviceAction);
	if (!kick || workLoop->addEventSource(kick) != kIOReturnSuccess) {
		IOLog("asoft-reims: no work loop\n");
		goto fail;
	}
	lookGate = IOCommandGate::commandGate(this);
	if (lookGate && workLoop->addEventSource(lookGate) != kIOReturnSuccess)
		OSSafeReleaseNULL(lookGate);

	// The device from scratch, then the features the kext takes of the host's offer (upstream 2083-2161, without the display's).
	taken = true;
	writeRegister(RGFX_REG_STATUS, RGFX_STATUS_RESET);
	{
		uint64_t offered = (static_cast<uint64_t>(readRegister(RGFX_REG_FEATURES_HI)) << 32) | readRegister(RGFX_REG_FEATURES_LO);
		if (const uint64_t first = rgfxDriverFeaturesFirst(offered)) {
			writeRegister(RGFX_REG_DRIVER_FEATURES_HI, static_cast<UInt32>(first >> 32));
			offered = (static_cast<uint64_t>(readRegister(RGFX_REG_FEATURES_HI)) << 32) | readRegister(RGFX_REG_FEATURES_LO);
		}
		const uint64_t wanted = rgfxDriverFeatures(offered, 0);
		writeRegister(RGFX_REG_DRIVER_FEATURES_LO, static_cast<UInt32>(wanted));
		writeRegister(RGFX_REG_DRIVER_FEATURES_HI, static_cast<UInt32>(wanted >> 32));
		const uint64_t took = (static_cast<uint64_t>(readRegister(RGFX_REG_DRIVER_FEATURES_HI)) << 32) | readRegister(RGFX_REG_DRIVER_FEATURES_LO);
		IOLog("asoft-reims: features offered %#llx, taken %#llx of %#llx\n", offered, took, wanted);
		setProperty("RgfxFeaturesOffered", offered, 64);
		setProperty("RgfxFeaturesWanted", wanted, 64);
		setProperty("RgfxFeaturesTaken", took, 64);
		submitRoom = (took & RGFX_FEATURE_SUBMIT_ROOM) != 0;
		pipelineAnswersTaken = (took & (RGFX_FEATURE_PIPELINE_KEYS | RGFX_FEATURE_PIPELINE_ANSWERS)) ==
		                       (RGFX_FEATURE_PIPELINE_KEYS | RGFX_FEATURE_PIPELINE_ANSWERS);
		const UInt32 offeredExt = readRegister(RGFX_REG_FEATURES_EXT);
		writeRegister(RGFX_REG_DRIVER_FEATURES_EXT, rgfxDriverFeaturesExt(offeredExt, 0));
		const UInt32 tookExt = readRegister(RGFX_REG_DRIVER_FEATURES_EXT);
		IOLog("asoft-reims: features 64 to 95 offered %#x, taken %#x\n", offeredExt, tookExt);
		setProperty("RgfxFeaturesExtOffered", offeredExt, 32);
		setProperty("RgfxFeaturesExtTaken", tookExt, 32);
	}
	produced = load64(ring(RGFX_CONTROL_SUBMIT_OFFSET) + kRingProducer);
	consumed = load64(ring(RGFX_CONTROL_COMPLETE_OFFSET) + kRingConsumer);
	armedAt = kRgfxNotArmed;
	writeRegister(RGFX_REG_STATUS, RGFX_STATUS_DRIVER_READY);
	ready = true;
	kick->enable();
	// The interrupt lines (one edge SPI the host pulses, no ack register: droidvm,intid of the node); the ring is re-armed and looked at again as with MSI.
	{
		uint32_t intids[4] = {};
		const uint32_t n = oneios_reims_intids(intids);
		bool later = false;
		for (uint32_t i = 0; i < n; i++) {
			const IOReturn r = armcpu_spi_attach(intids[i], true, spiHandler, this, nullptr, nullptr);
			if (r == kIOReturnNotReady) {
				later = true;
				break;
			}
			if (r == kIOReturnSuccess)
				intidCount++;
			IOLog("asoft-reims: interrupt %u: SPI %u attached: %#x\n", i, intids[i], r);
		}
		// This starts from bsd_init's board start, before ArmCpu's GIC is up (armcpu_gic_ready 0: kIOReturnNotReady, G1 run 2,
		// 2026-12-15): the lines are attached from a thread once it is.
		if (later) {
			thread_t thread = nullptr;
			retain();
			if (kernel_thread_start(reinterpret_cast<thread_continue_t>(&ReimsGraphics::spiLater), this, &thread) == KERN_SUCCESS) {
				thread_deallocate(thread);
				IOLog("asoft-reims: the GIC is not up yet: the interrupt line is attached from a thread once it is\n");
			} else {
				release();
				IOLog("asoft-reims: the GIC is not up yet and no thread could wait for it: no interrupt line\n");
			}
		}
		if (!n)
			IOLog("asoft-reims: no interrupt lines in the node: the work loop runs on the waiters' own looks only\n");
	}
	kickWorkLoop();
	seedSharedPipelines();
	__atomic_store_n(&started, true, __ATOMIC_RELEASE);
	(void)count;
	IOLog("asoft-reims: device started (region %#llx bytes)\n", regionSize);
	return true;
fail:
	__atomic_store_n(&started, false, __ATOMIC_RELEASE);
	quiesce();
	teardown();
	return false;
}

void ReimsGraphics::stop(IOService *provider)
{
	__atomic_store_n(&started, false, __ATOMIC_RELEASE);
	quiesce();
	super::stop(provider);
	teardown();
}

// upstream 2302-2333 without the vector's source.
void ReimsGraphics::quiesce()
{
	if (stateLock) {
		IOLockLock(stateLock);
		__atomic_store_n(&ready, false, __ATOMIC_RELEASE);
		for (ControlWaiter &w : controlWaiters)
			IOLockWakeup(stateLock, &w.done, false);
		for (LifecycleWaiter &w : lifecycleWaiters)
			IOLockWakeup(stateLock, &w.done, false);
		IOLockWakeup(stateLock, controlWaiters, false);
		IOLockWakeup(stateLock, lifecycleWaiters, false);
		IOLockWakeup(stateLock, &deferredAnswers, false);
		IOLockWakeup(stateLock, &room, false);
		IOLockUnlock(stateLock);
		rgfxSurfaceLocksStopped();
		rgfxSharedTexturesStopped();
	} else {
		ready = false;
	}
	if (!workLoop)
		return;
	if (kick) {
		kick->disable();
		workLoop->removeEventSource(kick);
	}
	if (lookGate)
		workLoop->removeEventSource(lookGate);
}

void ReimsGraphics::teardown()
{
	if (registers && taken)
		writeRegister(RGFX_REG_STATUS, RGFX_STATUS_RESET);
	taken = false;
	OSSafeReleaseNULL(kick);
	OSSafeReleaseNULL(lookGate);
	OSSafeReleaseNULL(workLoop);
}

void ReimsGraphics::releaseMappings()
{
	OSSafeReleaseNULL(controlDataMap);
	OSSafeReleaseNULL(ringMap);
	OSSafeReleaseNULL(region);
	OSSafeReleaseNULL(registerMap);
	rings = nullptr;
	controlData = nullptr;
	registers = nullptr;
}

void ReimsGraphics::free()
{
	releaseMappings();
	if (sharedPipelines) {
		IOFree(sharedPipelines, sizeof(SharedPipelines));
		sharedPipelines = nullptr;
	}
	if (big) {
		IOFree(big, sizeof(Big));
		big = nullptr;
	}
	if (submitLock) {
		IOSimpleLockFree(submitLock);
		submitLock = nullptr;
	}
	if (interruptLock) {
		IOSimpleLockFree(interruptLock);
		interruptLock = nullptr;
	}
	if (queueFilterLock) {
		IOSimpleLockFree(queueFilterLock);
		queueFilterLock = nullptr;
	}
	if (stateLock) {
		IOLockFree(stateLock);
		stateLock = nullptr;
	}
	super::free();
}
