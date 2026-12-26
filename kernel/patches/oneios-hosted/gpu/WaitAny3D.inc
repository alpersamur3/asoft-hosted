// WAIT_FENCE_ANY and WAKE (anywait). Not compiled on its own: tools/oneios-tool/crates/oneios-kernel/src/staged/gpu.rs (GPU3D) puts this
// text into the staged copy of DroidVMVirtioGpu3D.cpp, before closeResource, inside DroidVMVirtioGpu's anonymous namespace.
//
// Why. The Metal plug-in's completion thread waits for "any of N timeline semaphores" (the GPU's progress, the events it watches, and
// a CPU-signalled one that wakes it). Mesa cannot hand that to one kernel call, so it polled every semaphore with WAIT_FENCE and a
// timeout of 0: ~41 of the ~51 tunnel calls of a frame, 125 us each. These two ops replace the polling:
//   WAIT_FENCE_ANY: in {count, flags, timeout_ns, wake_seq} + count x {ring, fence}; out {result, index, wake_seq, completed}.
//     Returns when ANY listed fence has completed (result 0, index = the entry, completed = the ring's last completed fence), or the
//     client's wake sequence is greater than the wake_seq the caller sampled (result 1), or after timeout_ns (result 2). A fence
//     that is already done returns at once. Waits on the transport's one watch of the used ring (awaitReturn), like WAIT_FENCE,
//     and holds no lock while it sleeps: the client's lock (its other threads' submissions) and its fence lock are free.
//   WAKE: in {seq}: raises the client's wake sequence to seq (never lowers it) and wakes the waiters at once. The caller numbers its
//     wakes itself and samples the number BEFORE it looks at the state it will wait on; a wake that comes after the sample, even
//     before the wait call arrives, is seen by the wait ("greater than the sample"), so none is lost. A caller that keeps a count of
//     its waiters skips the call when there are none.
// Closing: the connection's close raises `closing`, wakes the waiters and waits until the last one has left before it frees the
// client, so a wait never touches a client that is gone.
}   // namespace (anonymous)
void kick();   // DroidVMVirtioGpu.cpp's (staged/gpu.rs TRANSPORT): wakes every awaitReturn() as if the device had returned a command
namespace {
enum : uint32_t { OpWaitFenceAny = DROIDVM_VIRTGPU_OPS + 2, OpWake = DROIDVM_VIRTGPU_OPS + 3, MaxAnyFences = 16 };
enum : uint32_t { AnyFence = 0, AnyWoken = 1, AnyTimeout = 2 };
struct WaitAnyHead { uint32_t count, flags; uint64_t timeoutNs, wakeSeq; };
struct WaitAnyEntry { uint32_t ring, pad; uint64_t fence; };
struct WaitAnyReply { uint32_t result, index; uint64_t wakeSeq, completed; };
static_assert(sizeof(WaitAnyHead) == 24 && sizeof(WaitAnyEntry) == 16 && sizeof(WaitAnyReply) == 24, "WAIT_FENCE_ANY wire ABI");
void anyCount(unsigned index, uint64_t n = 1) { __atomic_fetch_add(&droidvm_virtgpu_any_stats[index], n, __ATOMIC_RELAXED); }
IOReturn waitFenceAny(Client *c, const WaitAnyHead &in, const WaitAnyEntry *entries, WaitAnyReply &out) {
    for (uint32_t i = 0; i < in.count; ++i) if (entries[i].ring >= MaxRings) return kIOReturnBadArgument;
    const uint64_t begin = nowUsLocal(), timeoutUs = in.timeoutNs / 1000;
    out = {AnyTimeout, 0, 0, 0};
    anyCount(0);
    anyCount(9, in.count);
    __atomic_add_fetch(&c->anyWaiting, 1, __ATOMIC_SEQ_CST);   // before the first look at the wake sequence: see wakeClient
    unsigned slept = 0;
    for (;;) {
        const uint64_t seen = returns();   // before the look: a return after it ends the wait below at once
        uint32_t hit = in.count;
        uint64_t wake, completed = 0;
        bool closing;
        IOLockLock(c->fenceLock);
        reapFences(c);
        wake = c->wakeSeq;
        closing = c->closing;
        for (uint32_t i = 0; i < in.count; ++i) {
            const WaitAnyEntry &e = entries[i];
            // as waitFence: a fence the ring has not been given counts as done
            if (c->completed[e.ring] >= e.fence || e.fence > c->nextFence[e.ring]) { hit = i; completed = c->completed[e.ring]; break; }
        }
        IOLockUnlock(c->fenceLock);
        if (hit < in.count) {
            out = {AnyFence, hit, wake, completed};
            anyCount(1);
            // The closed resources the finished work held go now, unless a method of the client runs (it reaps them itself).
            if (IOLockTryLock(c->lock)) { reapPending(c); IOLockUnlock(c->lock); }
            break;
        }
        if (wake > in.wakeSeq || closing) { out = {AnyWoken, 0, wake, 0}; anyCount(2); break; }
        const uint64_t waited = nowUsLocal() - begin;
        if (waited >= timeoutUs) { out = {AnyTimeout, 0, wake, 0}; anyCount(3); break; }
        ++slept;
        awaitReturn(seen, begin + timeoutUs);
    }
    if (!slept) anyCount(8);
    anyCount(4, nowUsLocal() - begin);
    __atomic_sub_fetch(&c->anyWaiting, 1, __ATOMIC_SEQ_CST);
    return kIOReturnSuccess;
}
IOReturn wakeClient(Client *c, uint64_t seq) {
    anyCount(5);
    IOLockLock(c->fenceLock);
    if (seq > c->wakeSeq) c->wakeSeq = seq;
    IOLockUnlock(c->fenceLock);
    // A waiter counts itself in before it reads the wake sequence (under fenceLock), the waker raises the sequence (under
    // fenceLock) before it reads the count: one of the two sees the other, so a waiter that did not see this wake is counted here.
    if (__atomic_load_n(&c->anyWaiting, __ATOMIC_SEQ_CST)) { anyCount(6); kick(); }
    return kIOReturnSuccess;
}
// The two ops: looks the client up again under gClientsLock and counts itself in (anyUsers) there, so that the close, which takes the
// client out of the table under the same lock and then waits for anyUsers to reach 0, never frees it under a call.
IOReturn anyCall(void *connection, uint32_t op, const void *in, size_t inSize, void *out, size_t outSize) {
    Client *c = nullptr;
    IOLockLock(gClientsLock);
    for (uint32_t i = 0; i < MaxClients; ++i) if (gClients[i] && gClients[i]->connection == connection) { c = gClients[i]; break; }
    if (c) __atomic_add_fetch(&c->anyUsers, 1, __ATOMIC_SEQ_CST);
    IOLockUnlock(gClientsLock);
    if (!c) return kIOReturnNotReady;   // closed meanwhile
    IOReturn status = kIOReturnBadArgument;
    if (op == OpWake) {
        if (in && inSize == sizeof(uint64_t) && !outSize) {
            uint64_t seq;
            memcpy(&seq, in, sizeof seq);
            status = wakeClient(c, seq);
        }
    } else if (in && out && inSize >= sizeof(WaitAnyHead) && outSize == sizeof(WaitAnyReply)) {
        WaitAnyHead head;
        memcpy(&head, in, sizeof head);
        if (head.count <= MaxAnyFences && inSize == sizeof head + head.count * sizeof(WaitAnyEntry)) {
            WaitAnyEntry entries[MaxAnyFences];
            if (head.count) memcpy(entries, static_cast<const uint8_t *>(in) + sizeof head, head.count * sizeof(WaitAnyEntry));
            WaitAnyReply reply = {};
            status = waitFenceAny(c, head, entries, reply);
            memcpy(out, &reply, sizeof reply);
        }
    }
    if (status) anyCount(7);
    __atomic_sub_fetch(&c->anyUsers, 1, __ATOMIC_SEQ_CST);   // the last touch of c
    return status;
}
