// From build-oneios-net.py (stage_transport), written out by a helper of the port and kept by hand since.
/// DroidVMVirtioNet.c's lines that change:
/// - 256-entry RX/TX virtqueues (8192 B ring layout: desc @ 0, avail @ 4096, used @ 5120) for 300+ Mbps bursts
/// - Multicast RX filter + jumbo 0x88b5 AWDL control frames on TX
/// - Mid-loop RX descriptor refill (every 32 frames) + batched `droidvm_net_if_flush()` (32x fewer DLIL locks)
/// - NAPI interrupt suppression (`VIRTQ_AVAIL_F_NO_INTERRUPT` set while polling, re-armed + re-checked before sleep)
/// - Normal worker priority (instead of background `-40`) so UI rendering does not starve Wi-Fi RX
pub const NET_TRANSPORT: &[(&str, &str)] = &[
    (
        "            if (broadcast || ours) {\n",
        "            if (broadcast || ours || (dst[0] & 1)) {   // OneiOS (build-oneios-net.py): multicast too\n",
    ),
    (
        "    if (!droidvm_net.up || length == 0 || length > DROIDVM_NET_FRAME) { droidvm_net_tx_drops++; return -1; }\n",
        "    const uint8_t *raw = (const uint8_t *)frame;\n    const unsigned max_len = (raw && length >= 14 && raw[12] == 0x88 && raw[13] == 0xb5) ? (DROIDVM_NET_BUFFER - DROIDVM_NET_HDR) : DROIDVM_NET_FRAME;\n    if (!droidvm_net.up || !raw || length == 0 || length > max_len) { droidvm_net_tx_drops++; return -1; }\n",
    ),
    (
        "extern void droidvm_net_if_input(const void *frame, unsigned length);\n",
        "extern void droidvm_net_if_input(const void *frame, unsigned length);\nextern void droidvm_net_if_flush(void);\n",
    ),
    (
        "    DROIDVM_NET_QUEUE = 64,          // descriptors per queue (<= crosvm's QueueNumMax)\n",
        "    DROIDVM_NET_QUEUE = 256,         // descriptors per queue (<= xnuhost QSIZE 1024)\n    DROIDVM_NET_RING = 8192,         // 2 pages: desc 0..4096, avail 4096..5120, used 5120..8192\n    DROIDVM_NET_AVAIL = 4096,\n    DROIDVM_NET_USED = 5120,\n    DROIDVM_NET_REFILL_BATCH = 32,\n",
    ),
    (
        "    if (!droidvm_dma_alloc(&droidvm_net_dma, 2 * 4096 + 2 * data)) return false;\n    uint8_t *at = (uint8_t *)droidvm_net_dma.base;\n    droidvm_net_rx_ring = at;\n    droidvm_net_tx_ring = at + 4096;\n    droidvm_net_rx_data = (uint8_t (*)[DROIDVM_NET_BUFFER])(at + 2 * 4096);\n    droidvm_net_tx_data = (uint8_t (*)[DROIDVM_NET_BUFFER])(at + 2 * 4096 + data);\n",
        "    if (!droidvm_dma_alloc(&droidvm_net_dma, 2 * DROIDVM_NET_RING + 2 * data)) return false;\n    uint8_t *at = (uint8_t *)droidvm_net_dma.base;\n    droidvm_net_rx_ring = at;\n    droidvm_net_tx_ring = at + DROIDVM_NET_RING;\n    droidvm_net_rx_data = (uint8_t (*)[DROIDVM_NET_BUFFER])(at + 2 * DROIDVM_NET_RING);\n    droidvm_net_tx_data = (uint8_t (*)[DROIDVM_NET_BUFFER])(at + 2 * DROIDVM_NET_RING + data);\n",
    ),
    (
        "static uint8_t droidvm_net_rx_ring[4096] __attribute__((aligned(4096)));\nstatic uint8_t droidvm_net_tx_ring[4096] __attribute__((aligned(4096)));\n",
        "static uint8_t droidvm_net_rx_ring[DROIDVM_NET_RING] __attribute__((aligned(4096)));\nstatic uint8_t droidvm_net_tx_ring[DROIDVM_NET_RING] __attribute__((aligned(4096)));\n",
    ),
    (
        "    memset(page, 0, 4096);\n    *(volatile uint16_t *)(page + 1024) = VIRTQ_AVAIL_F_NO_INTERRUPT;   // this driver polls\n    uint64_t physical = net_pa(page);\n    net_barrier();\n    net_write32(0x38, DROIDVM_NET_QUEUE);\n    net_write64(0x80, physical);\n    net_write64(0x90, physical + 1024);\n    net_write64(0xa0, physical + 2048);\n",
        "    memset(page, 0, DROIDVM_NET_RING);\n    *(volatile uint16_t *)(page + DROIDVM_NET_AVAIL) = VIRTQ_AVAIL_F_NO_INTERRUPT;\n    uint64_t physical = net_pa(page);\n    net_barrier();\n    net_write32(0x38, DROIDVM_NET_QUEUE);\n    net_write64(0x80, physical);\n    net_write64(0x90, physical + DROIDVM_NET_AVAIL);\n    net_write64(0xa0, physical + DROIDVM_NET_USED);\n",
    ),
    (
        "    volatile uint16_t *available = (volatile uint16_t *)(droidvm_net_rx_ring + 1024);\n    for (uint16_t i = 0; i < DROIDVM_NET_QUEUE; ++i) {\n",
        "    volatile uint16_t *available = (volatile uint16_t *)(droidvm_net_rx_ring + DROIDVM_NET_AVAIL);\n    for (uint16_t i = 0; i < DROIDVM_NET_QUEUE; ++i) {\n",
    ),
    (
        "    volatile uint16_t *tx_used = (volatile uint16_t *)(droidvm_net_tx_ring + 2048);\n",
        "    volatile uint16_t *tx_used = (volatile uint16_t *)(droidvm_net_tx_ring + DROIDVM_NET_USED);\n",
    ),
    (
        "    volatile uint16_t *available = (volatile uint16_t *)(droidvm_net_tx_ring + 1024);\n",
        "    volatile uint16_t *available = (volatile uint16_t *)(droidvm_net_tx_ring + DROIDVM_NET_AVAIL);\n",
    ),
    (
        "    volatile uint16_t *available = (volatile uint16_t *)(droidvm_net_rx_ring + 1024);\n    volatile uint16_t *used = (volatile uint16_t *)(droidvm_net_rx_ring + 2048);\n    const volatile uint32_t *ring = (const volatile uint32_t *)(droidvm_net_rx_ring + 2052);\n",
        "    volatile uint16_t *available = (volatile uint16_t *)(droidvm_net_rx_ring + DROIDVM_NET_AVAIL);\n    volatile uint16_t *used = (volatile uint16_t *)(droidvm_net_rx_ring + DROIDVM_NET_USED);\n    const volatile uint32_t *ring = (const volatile uint32_t *)(droidvm_net_rx_ring + DROIDVM_NET_USED + 4);\n",
    ),
    (
        "            ++returned;\n        }\n        ++droidvm_net.rx_used;\n    }\n    if (returned) {\n        net_barrier();\n        available[1] = (uint16_t)(head + returned);\n        net_barrier();\n        net_write32(0x50, 0);\n        // Acknowledge the device interrupt only when there was activity. An MMIO read every idle poll is a hypervisor trap\n        // (VM exit) that, at a 1 ms cadence, starves other kernel work; the queues are set NO_INTERRUPT so there is nothing\n        // to ack when idle anyway. The used-ring index above lives in guest RAM, so the idle poll touches no MMIO.\n        uint32_t interrupts = net_read32(0x60) & 3;\n        if (interrupts) net_write32(0x64, interrupts);\n    }\n",
        "            ++returned;\n            if (returned >= DROIDVM_NET_REFILL_BATCH) {\n                droidvm_net_if_flush();\n                net_barrier();\n                head = (uint16_t)(head + returned);\n                available[1] = head;\n                net_barrier();\n                net_write32(0x50, 0);\n                returned = 0;\n            }\n        }\n        ++droidvm_net.rx_used;\n    }\n    droidvm_net_if_flush();\n    if (returned) {\n        net_barrier();\n        available[1] = (uint16_t)(head + returned);\n        net_barrier();\n        net_write32(0x50, 0);\n        uint32_t interrupts = net_read32(0x60) & 3;\n        if (interrupts) net_write32(0x64, interrupts);\n    }\n",
    ),
    (
        "    *(volatile uint16_t *)(droidvm_net_rx_ring + 1024) = on ? 0 : VIRTQ_AVAIL_F_NO_INTERRUPT;\n",
        "    *(volatile uint16_t *)(droidvm_net_rx_ring + DROIDVM_NET_AVAIL) = on ? 0 : VIRTQ_AVAIL_F_NO_INTERRUPT;\n",
    ),
    (
        "        const bool want = droidvm_net.interrupt && droidvm_net_irq;\n        if (want != on) net_rx_interrupts_on(on = want);\n        const uint64_t seen = __atomic_load_n(&droidvm_net_irq_counts[0], __ATOMIC_RELAXED), frames = droidvm_net_rx_packets;\n        net_rx_poll();\n        if (guarded && droidvm_net_rx_packets != frames) droidvm_net_irq_counts[3] = droidvm_net_irq_counts[3] + 1;\n        guarded = false;\n        if (!on) {\n            IOSleep(DROIDVM_NET_POLL_MS);\n            continue;\n        }\n",
        "        const bool want = droidvm_net.interrupt && droidvm_net_irq;\n        if (on) net_rx_interrupts_on(on = false);\n        const uint64_t frames = droidvm_net_rx_packets;\n        net_rx_poll();\n        if (guarded && droidvm_net_rx_packets != frames) droidvm_net_irq_counts[3] = droidvm_net_irq_counts[3] + 1;\n        guarded = false;\n        if (!want) {\n            IOSleep(DROIDVM_NET_POLL_MS);\n            continue;\n        }\n        const uint64_t seen = __atomic_load_n(&droidvm_net_irq_counts[0], __ATOMIC_RELAXED);\n        net_rx_interrupts_on(on = true);\n        if (*(volatile uint16_t *)(droidvm_net_rx_ring + DROIDVM_NET_USED + 2) != droidvm_net.rx_used) continue;\n",
    ),
    (
        "        struct { int importance; } precedence = {.importance = -40};\n",
        "        struct { int importance; } precedence = {.importance = 0};\n",
    ),
];
