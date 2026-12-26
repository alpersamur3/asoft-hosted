// From build-oneios-gpu.py (STAGED), written out by a helper of the port and kept by hand since.
/// DroidVMGpu.cpp's lines that change. Each anchor must be there exactly once.
pub const GPU: &[(&str, &str)] = &[
    ("#include \"NativeAdrenoMemory.h\"\n",
     concat!("#include \"NativeAdrenoMemory.h\"\n",
             "extern \"C\" bool oneios_adreno_wanted(void);\n",
             "extern \"C\" bool oneios_adreno_parent_bound(void);\n",
             "extern \"C\" void oneios_adreno_parent_slide(void);\n",
             "extern \"C\" void oneios_gpu_client_list(char *, size_t);\n")),
    // the start is OneiOSAdreno.cpp's decision (the host offers 3D, or oneios-gpu-metal), not two boot arguments
    ("    if (!bootArg(\"vgpu-3d\", 0) || bootArg(\"droidvm-gpu-metal\", 0) != 1) return;\n",
     "    if (!oneios_adreno_wanted()) return;\n"),
    // the bindings are for one kernel collection: nothing is registered under another class
    ("    if (!parent || parent->getClassSize() != 136) {droidvm_metal_publish[2] = uint32_t(kIOReturnNotFound); return;}\n",
     concat!("    if (!parent || parent->getClassSize() != 136) {droidvm_metal_publish[2] = uint32_t(kIOReturnNotFound); return;}\n",
             "    if (!oneios_adreno_parent_bound()) {droidvm_metal_publish[2] = uint32_t(kIOReturnNotPermitted); return;}\n")),
    // On the caller's thread (bsd_init's, in the board's late start), not on one of its own: registering a class holds
    // OSMetaClass's lock from preModLoad to postModLoad, and postModLoad takes the kext lock. A kext load on another
    // thread holds the kext lock and waits for the class lock: with the display's archive loading its graphics
    // family right after this start, the two threads stopped each other (seen: the boot hung at accelerator stage 2).
    (concat!("    thread_t thread = nullptr;\n",
             "    if (kernel_thread_start(publishThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);\n"),
     "    publishThread(nullptr, THREAD_AWAKENED);\n"),
    // the superclass link is the parent's link address until it is slid (OneiOSAdreno.cpp)
    (concat!("    native_adreno_accelerator_static_init();\n",
             "    status = OSMetaClass::postModLoad(handle);\n"),
     concat!("    native_adreno_accelerator_static_init();\n",
             "    oneios_adreno_parent_slide();\n",
             "    status = OSMetaClass::postModLoad(handle);\n")),
    // The grant's list is OneiOSAdreno.cpp's oneios_gpu_client_list: droidvm-gpu-clients, or without it the default there
    // ("*", every process, since 2026-11-12). The same list is
    // written for the plug-in as NativeAdrenoMetal.clients at every boot (0039), so the two gates never differ.
    // droidvm-gpu-clients= (empty) is backboardd alone; a list replaces the default; "*" is every process.
    ("    if (PE_parse_boot_argn(\"droidvm-gpu-clients\", clients, sizeof clients - 1)) {\n",
     concat!("    oneios_gpu_client_list(clients, sizeof clients);\n",
             "    {\n")),
];

/// DroidVMVirtioGpu3D.cpp's lines that change (hang, 2026-11-13): each blob's life goes to OneiOSAdreno.cpp, which
/// prints by client what kind the live blobs are, how old, and which closed ones the GPU's work in flight still holds
/// (oneios-gpu-kinds:, oneios-gpu-ages:; docs/gpu.md 5.1). The hooks are weak: without OneiOSAdreno.cpp nothing changes.
/// Each anchor must be there exactly once.
pub const GPU3D: &[(&str, &str)] = &[
    ("DroidVMClientMemory droidvm_virtgpu_client_memory[64];\n",
     concat!("DroidVMClientMemory droidvm_virtgpu_client_memory[64];\n",
             "// OneiOS: a blob made (its resource id, client slot, bytes, kind bits: 1 host-visible, 2 the caller's pages wired,\n",
             "// 4 this driver's pages in the caller's task, the blob flags << 4), closed while the GPU may still use it, and gone.\n",
             "void oneios_gpu_blob_made(uint32_t, uint32_t, uint64_t, uint32_t, task_t, uint64_t) __attribute__((weak));\n",
             "void oneios_gpu_blob_closed(uint32_t) __attribute__((weak));\n",
             "void oneios_gpu_blob_gone(uint32_t) __attribute__((weak));\n")),
    ("    c->resources[c->resourceCount++] = r;\n",
     concat!("    c->resources[c->resourceCount++] = r;\n",
             "    if (oneios_gpu_blob_made)\n",
             "        oneios_gpu_blob_made(r.id, c->slot, r.size, (r.hostVisible ? 1u : 0u) | (r.wired ? 2u : 0u) | (r.prepared ? 4u : 0u) |\n",
             "                             ((in.blob_flags & 0xfu) << 4), task, user);\n")),
    ("        c->closed[c->closedCount++] = {*r, c->sequence};\n",
     concat!("        c->closed[c->closedCount++] = {*r, c->sequence};\n",
             "        if (oneios_gpu_blob_closed) oneios_gpu_blob_closed(r->id);\n")),
    ("    countPages(c, r, -1);\n",
     concat!("    countPages(c, r, -1);\n",
             "    if (oneios_gpu_blob_gone) oneios_gpu_blob_gone(r.id);\n")),
    // ---- anywait: WAIT_FENCE_ANY and WAKE (gpu/WaitAny3D.inc), the counters of the 10 s report (OneiOSAdreno.cpp)
    ("volatile uint64_t droidvm_virtgpu_live[4];\n",
     concat!("volatile uint64_t droidvm_virtgpu_live[4];\n",
             "// OneiOS: WAIT_FENCE_ANY and WAKE (WaitAny3D.inc): [0] waits, [1] ended by a fence, [2] by a wake, [3] by the timeout, [4] us waited in all,\n",
             "// [5] WAKE ops, [6] of them that found a waiter, [7] refused, [8] ended without sleeping, [9] fences listed in all.\n",
             "volatile uint64_t droidvm_virtgpu_any_stats[10];\n",
             "// WAIT_FENCE: [0] calls, [1] with a timeout of 0 (a poll), [2] with a timeout (a wait).\n",
             "volatile uint64_t droidvm_virtgpu_wait_stats[4];\n",
             "// The process the display's holds name: how often it changed (droidvm_virtgpu_compositor_pid), and that process's\n",
             "// submissions: [0] fenced, [1] not fenced.\n",
             "volatile uint64_t droidvm_virtgpu_compositor_changes, droidvm_virtgpu_comp_submits[2];\n")),
    ("    uint64_t nextFence[MaxRings], completed[MaxRings];\n};\n",
     concat!("    uint64_t nextFence[MaxRings], completed[MaxRings];\n",
             "    uint64_t wakeSeq;                  // WAKE: the highest sequence given (fenceLock)\n",
             "    uint32_t anyWaiting;               // WAIT_FENCE_ANY calls inside their wait (atomic)\n",
             "    uint32_t anyUsers;                 // WAIT_FENCE_ANY and WAKE calls inside the client (atomic): the close waits for 0\n",
             "    bool closing;                      // the connection is closing: waits end (fenceLock)\n",
             "};\n")),
    ("IOReturn waitFence(Client *c, const droidvm_virtgpu_wait_fence &in) {\n    if (in.ring_idx >= MaxRings) return kIOReturnBadArgument;\n",
     concat!("IOReturn waitFence(Client *c, const droidvm_virtgpu_wait_fence &in) {\n    if (in.ring_idx >= MaxRings) return kIOReturnBadArgument;\n",
             "    __atomic_fetch_add(&droidvm_virtgpu_wait_stats[0], 1, __ATOMIC_RELAXED);\n",
             "    __atomic_fetch_add(&droidvm_virtgpu_wait_stats[in.timeout_ns ? 2 : 1], 1, __ATOMIC_RELAXED);\n")),
    ("// The handle goes now; the pages go once the GPU cannot be using them. A submission does not name the resources it uses, so\n",
     concat!(include_str!("../../../../../../kernel/patches/oneios-hosted/gpu/WaitAny3D.inc"),
             "// The handle goes now; the pages go once the GPU cannot be using them. A submission does not name the resources it uses, so\n")),
    ("    if (op > OpSurfaceAccess) { count(7); return kIOReturnUnsupported; }\n",
     "    if (op > OpWake) { count(7); return kIOReturnUnsupported; }\n"),
    ("    if (op == OpHold) {   // takes only gClientsLock: the hold's end comes from a thread other than the client's submitting one\n",
     concat!("    if (op == OpWaitFenceAny || op == OpWake) return anyCall(connection, op, in, inSize, out, outSize);   // anywait: no lock held while it sleeps\n",
             "    if (op == OpHold) {   // takes only gClientsLock: the hold's end comes from a thread other than the client's submitting one\n")),
    ("    c->holdCount = 0;\n    IOLockUnlock(gClientsLock);\n",
     concat!("    c->holdCount = 0;\n    IOLockUnlock(gClientsLock);\n",
             "    // anywait: the client is out of the table, so no WAIT_FENCE_ANY or WAKE can join it now; those inside end and leave before it is freed\n",
             "    IOLockLock(c->fenceLock);\n",
             "    c->closing = true;\n",
             "    IOLockUnlock(c->fenceLock);\n",
             "    for (uint32_t spins = 0; __atomic_load_n(&c->anyUsers, __ATOMIC_SEQ_CST) && spins < 5000; ++spins) { kick(); IOSleep(1); }\n",
             "    if (__atomic_load_n(&c->anyUsers, __ATOMIC_SEQ_CST)) IOLog(\"virtio-gpu: a WAIT_FENCE_ANY of a closing connection did not leave in 5 s\\n\");\n")),
    ("            droidvm_virtgpu_compositor_pid = c->pid;\n",
     concat!("            if (droidvm_virtgpu_compositor_pid != c->pid) __atomic_fetch_add(&droidvm_virtgpu_compositor_changes, 1, __ATOMIC_RELAXED);\n",
             "            droidvm_virtgpu_compositor_pid = c->pid;\n")),
    ("    if (!(in.flags & DROIDVM_VIRTGPU_EXEC_FENCE)) { out.fence = 0; return submitCommand(c, commands, in.size); }\n",
     concat!("    const bool fromCompositor = droidvm_virtgpu_compositor_pid && c->pid == droidvm_virtgpu_compositor_pid;\n",
             "    if (!(in.flags & DROIDVM_VIRTGPU_EXEC_FENCE)) {\n",
             "        if (fromCompositor) __atomic_fetch_add(&droidvm_virtgpu_comp_submits[1], 1, __ATOMIC_RELAXED);\n",
             "        out.fence = 0;\n",
             "        return submitCommand(c, commands, in.size);\n",
             "    }\n")),
    ("    out.fence = fence; count(5);\n",
     concat!("    out.fence = fence; count(5);\n",
             "    if (fromCompositor) __atomic_fetch_add(&droidvm_virtgpu_comp_submits[0], 1, __ATOMIC_RELAXED);\n")),
];

/// DroidVMVirtioGpu.cpp's lines that change (anywait): `kick`, which wakes every awaitReturn() as if the device had returned a command,
/// for WAKE and for a closing connection (DroidVMVirtioGpu3D.cpp WaitAny3D.inc). Each anchor must be there exactly once.
pub const TRANSPORT: &[(&str, &str)] = &[
    ("uint64_t features() { return negotiated; }\n",
     concat!("// OneiOS (anywait): wakes every waiter (awaitReturn) as if the device had returned a command. The waiters look at what they wait on\n",
             "// again and, finding nothing done, wait on: this is for a caller that changed that state itself (WAKE, a connection that closes).\n",
             "// `returned` counts what a waiter watches, so raising it ends the waits whatever thread keeps the watch: a spinning one sees it at\n",
             "// its next look, one asleep on the interrupt is woken here, the others sleep on `returned`.\n",
             "void kick() {\n",
             "    if (!lock) return;\n",
             "    IOLockLock(lock);\n",
             "    returned = returned + 1;\n",
             "    IOLockWakeup(lock, &returned, false);\n",
             "    IOLockUnlock(lock);\n",
             "    thread_wakeup_prim(reinterpret_cast<event_t>(&watching), FALSE, THREAD_AWAKENED);\n",
             "}\n",
             "uint64_t features() { return negotiated; }\n")),
];
