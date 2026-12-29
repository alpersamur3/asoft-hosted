#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""A fake engine and guest for `asoft-gpu-host --serve`: plays what xnuhost and the guest kext do.

Engine side: makes the RAM memfd (RAM, then the device's 1 GiB region), a SOCK_SEQPACKET wire, starts the host
with --serve, reads READY, sends MMIO_READ / MMIO_WRITE, collects IRQ messages.
Guest side (the reims-graphics wire the kext speaks, reims-vgpu's device/tests/peer.rs): checks MAGIC, VERSION,
FEATURES, REGION_SIZE; STATUS reset, DRIVER_READY; ring 0 GET_DISPLAYS; a queue (BLOCK_GRANT x2, QUEUE_CREATE);
an empty COMMAND_BUFFER whose CB_COMPLETE arrives with its interrupt as IRQ messages. The region is the
guest's own mapping of the same memfd at the region offset, so what it writes there is what the library reads.

usage: fake_guest.py HOST_BINARY [--lib PATH] [--no-queue]
Exit 0 only when every check passed.
"""
import mmap, os, socket, struct, subprocess, sys, threading, time, queue

MAGIC = b"ASGW"
WIRE_VERSION = 1
OP_HELLO, OP_INFO, OP_PING, OP_BYE = 1, 2, 3, 4
OP_MMIO_READ, OP_MMIO_VALUE, OP_MMIO_WRITE = 0x10, 0x11, 0x12
OP_READY, OP_IRQ = 0x100, 0x101

RAM_BASE = 0x8000_0000
RAM_SIZE = 256 << 20
REGION_SIZE = 1 << 30
REGION_OFF = RAM_SIZE

REG_MAGIC, REG_VERSION, REG_FEATURES_LO, REG_FEATURES_HI, REG_STATUS = 0, 4, 8, 12, 0x10
REG_REGION_LO, REG_REGION_HI, REG_DOORBELL = 0x14, 0x18, 0x20
RGFX_MAGIC = 0x5846_4752
CONTROL_SUBMIT, CONTROL_COMPLETE, CONTROL_DATA = 0x0, 0x1_0000, 0x8000
ALLOC = 0x40_0000
QSUB, QCOMP, QDATA = ALLOC, ALLOC + 0x10_0000, 0x1_0000
CMD_GET_DISPLAYS, CMD_QUEUE_CREATE, CMD_BLOCK_GRANT, CMD_COMMAND_BUFFER = 1, 0x200, 0x2F3, 0x300
EVT_COMPLETE, EVT_DISPLAYS, EVT_CB_COMPLETE = 0x100, 0x101, 0x400
fails = []


def check(cond, what):
    print(("ok    " if cond else "FAIL  ") + what, flush=True)
    if not cond:
        fails.append(what)
    return cond


class Engine:
    def __init__(self, host, lib):
        self.memfd = os.memfd_create("fake-ram", 0)
        os.ftruncate(self.memfd, RAM_SIZE + REGION_SIZE)
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.sock = a
        os.set_inheritable(b.fileno(), True)
        os.set_inheritable(self.memfd, True)
        cmd = [host, "--serve", str(b.fileno()), str(self.memfd), "--ram-base", hex(RAM_BASE), "--ram-size", str(RAM_SIZE),
               "--region-off", str(REGION_OFF), "--region-pa", hex(RAM_BASE + RAM_SIZE), "--region-size", str(REGION_SIZE)]
        if lib:
            cmd += ["--lib", lib]
        if os.environ.get("ASOFT_GDB"):  # a backtrace of a crash of the host, for debugging the harness's runs
            cmd = ["gdb", "-batch", "-ex", "handle SIGPIPE nostop noprint", "-ex", "run", "-ex", "x/2i $pc", "-ex", "p $rsp", "-ex", "p $_siginfo._sifields._sigfault.si_addr", "-ex", "p $sp", "-ex", "frame 4", "-ex", "p $sp", "-ex", "frame 5", "-ex", "p $sp", "-ex", "frame 7", "-ex", "p $sp", "-ex", "frame 8", "-ex", "p $sp", "-ex", "frame 9", "-ex", "p $sp", "-ex", "frame 11", "-ex", "p $sp", "-ex", "frame 12", "-ex", "p $sp", "-ex", "frame 13", "-ex", "p $sp", "-ex", "frame 14", "-ex", "p $sp", "-ex", "frame 15", "-ex", "p $sp", "-ex", "frame 25", "-ex", "p $sp", "--args"] + cmd
        self.proc = subprocess.Popen(cmd, pass_fds=(b.fileno(), self.memfd))
        b.close()
        self.replies = queue.Queue()
        self.irqs = []
        self.irq_cv = threading.Condition()
        self.ready = queue.Queue()
        self.rx = threading.Thread(target=self.rx_loop, daemon=True)
        self.rx.start()
        # The guest's mapping of the region: the same bytes the library maps.
        self.region = mmap.mmap(self.memfd, REGION_SIZE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=REGION_OFF)

    def rx_loop(self):
        while True:
            try:
                m = self.sock.recv(70000)
            except OSError:
                return
            if not m:
                self.ready.put(None)
                return
            magic, ver, op, ln, st = struct.unpack_from("<4sHHIi", m)
            assert magic == MAGIC and ver == WIRE_VERSION and len(m) == 16 + ln, (magic, ver, ln, len(m))
            p = m[16:]
            if op == OP_READY:
                self.ready.put((st, p))
            elif op == OP_IRQ:
                with self.irq_cv:
                    self.irqs.append(struct.unpack("<II", p))
                    self.irq_cv.notify_all()
            else:
                self.replies.put((op, st, p))

    def send(self, op, payload=b""):
        self.sock.send(struct.pack("<4sHHIi", MAGIC, WIRE_VERSION, op, len(payload), 0) + payload)

    def rd(self, off, size=4):
        self.send(OP_MMIO_READ, struct.pack("<IIQ", 0, size, off))
        op, st, p = self.replies.get(timeout=30)
        assert op == OP_MMIO_VALUE and st == 0, (op, st)
        return struct.unpack("<Q", p)[0]

    def wr(self, off, val, size=4):
        self.send(OP_MMIO_WRITE, struct.pack("<IIQQ", 0, size, off, val))

    def wait_irqs(self, n, timeout=30):
        end = time.time() + timeout
        with self.irq_cv:
            while len(self.irqs) < n and time.time() < end:
                self.irq_cv.wait(0.05)
            return len(self.irqs) >= n

    # --- region memory
    def u64(self, off):
        return struct.unpack_from("<Q", self.region, off)[0]

    def u32(self, off):
        return struct.unpack_from("<I", self.region, off)[0]

    def put32(self, off, v):
        struct.pack_into("<I", self.region, off, v)

    def put64(self, off, v):
        struct.pack_into("<Q", self.region, off, v)


class Ring:
    def __init__(self, name, sub, comp, sdata, cdata, rid):
        self.name, self.sub, self.comp, self.sdata, self.cdata, self.rid = name, sub, comp, sdata, cdata, rid
        self.produced = self.consumed = self.seqno = 0


PROC = None


def wait_for(cond, what, timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        if cond():
            return True
        if PROC is not None and PROC.poll() is not None:
            print(f"  the host process is gone: exit status {PROC.returncode} (negative = signal)", flush=True)
            return check(False, "host died while waiting for: " + what)
        time.sleep(0.001)
    return check(False, "timeout: " + what)


def post(e, ring, msg):
    wait_for(lambda: e.u32(ring.sub + 0x80) == 1, ring.name + ": host consumer asleep")
    ring.seqno += 1
    m = bytearray(msg)
    struct.pack_into("<IIQ", m, 0, struct.unpack_from("<I", m)[0], len(m), ring.seqno)
    at = ring.sub + 256 + ring.produced % ring.sdata
    assert ring.produced % ring.sdata + len(m) <= ring.sdata, "script fills the ring"
    e.region[at:at + len(m)] = m
    ring.produced += len(m)
    e.put64(ring.sub, ring.produced)
    if e.u32(ring.sub + 0x80) == 1:
        e.wr(REG_DOORBELL, ring.rid)
    return ring.seqno


def arm(e, ring):
    e.put32(ring.comp + 0xC0, 1)
    return e.u64(ring.comp) != ring.consumed


def take(e, ring):
    if not wait_for(lambda: e.u64(ring.comp) != ring.consumed, ring.name + ": an answer"):
        print(f"  {ring.name}: submit producer {e.u64(ring.sub)} consumer {e.u64(ring.sub + 0x40)} idle {e.u32(ring.sub + 0x80)}; "
              f"complete producer {e.u64(ring.comp)} consumer {e.u64(ring.comp + 0x40)} armed {e.u32(ring.comp + 0xC0)}")
        raise RuntimeError("no answer on " + ring.name)
    while True:
        at = ring.comp + 256 + ring.consumed % ring.cdata
        typ, size = struct.unpack_from("<II", e.region, at)
        body = bytes(e.region[at:at + size])
        ring.consumed += size
        e.put64(ring.comp + 0x40, ring.consumed)
        if typ == 0:  # PAD
            continue
        return typ, body


def main():
    args = sys.argv[1:]
    host = args[0]
    lib = args[args.index("--lib") + 1] if "--lib" in args else None
    global PROC
    e = Engine(host, lib)
    PROC = e.proc
    try:
        r = e.ready.get(timeout=120)
        if not check(r is not None and r[0] == 0, "READY status 0 (device made)"):
            print("READY said:", r)
            return finish(e)
        info = r[1]
        check(len(info) == 40, "READY payload is 40 bytes")
        magic, ver, feat, region_size, flags, pid, regblk, vectors = struct.unpack("<IIQQIIII", info)
        print(f"READY: magic {magic:#x} version {ver} features {feat:#x} region {region_size:#x} flags {flags:#x} pid {pid} "
              f"register block {regblk} vectors {vectors}")
        check(region_size == REGION_SIZE, "READY region size is 1 GiB")
        check(flags & 1 and flags & 2, "READY flags: RAM mapped, region in the memory fd")
        check(vectors == 1 and regblk == 4096, "READY: 1 vector, 4096-byte register block")

        check(e.rd(REG_MAGIC) == RGFX_MAGIC, "MMIO_READ MAGIC through the wire = 'RGFX'")
        version = e.rd(REG_VERSION)
        print("VERSION register =", version)
        check(version == ver, "MMIO_READ VERSION = READY's")
        feats = e.rd(REG_FEATURES_LO) | e.rd(REG_FEATURES_HI) << 32
        print(f"FEATURES register = {feats:#x}")
        check(feats == feat, "MMIO_READ FEATURES = READY's")
        rs = e.rd(REG_REGION_LO) | e.rd(REG_REGION_HI) << 32
        check(rs == REGION_SIZE, f"MMIO_READ REGION_SIZE = {rs:#x}")
        check(e.rd(REG_MAGIC, 8) & 0xFFFFFFFF == RGFX_MAGIC, "an 8-byte read splits into two 32-bit reads")
        check(e.rd(0x900) == 0, "past the library's 0x800 decoded bytes reads 0")

        if "--regs-only" in args:
            return finish(e)

        # the kext's start: reset, rings' counts, driver ready
        e.wr(REG_STATUS, 0)
        e.rd(REG_STATUS)
        ctl = Ring("ring0", CONTROL_SUBMIT, CONTROL_COMPLETE, CONTROL_DATA, CONTROL_DATA, 0)
        ctl.produced = e.u64(ctl.sub)
        ctl.consumed = e.u64(ctl.comp + 0x40)
        e.wr(REG_STATUS, 1)
        st = e.rd(REG_STATUS)
        print("STATUS after DRIVER_READY =", st)
        check(st & 1 == 1, "STATUS reads DRIVER_READY")
        check(not arm(e, ctl), "control ring armed, nothing pending")

        n0 = len(e.irqs)
        post(e, ctl, struct.pack("<IIQ", CMD_GET_DISPLAYS, 16, 0))
        check(e.wait_irqs(n0 + 2), "GET_DISPLAYS: the interrupt arrived as IRQ messages")
        typ, body = take(e, ctl)
        check(typ == EVT_DISPLAYS and len(body) >= 88, f"GET_DISPLAYS answered EVT_DISPLAYS, {len(body)} bytes")
        while arm(e, ctl):  # the kext arms again and looks again after each drain
            take(e, ctl)
        print("IRQ messages so far:", e.irqs[n0:])
        check(e.irqs[n0:n0 + 2] == [(0, 1), (0, 0)], "IRQ pulse: vector 0 level 1 then level 0")

        if "--no-queue" in args:
            return finish(e)

        CONTEXT = 7
        qid = (CONTEXT << 40) | 1
        span = 256 + QDATA
        for off in (QSUB, QCOMP):
            e.region[off:off + 256] = bytes(256)
            post(e, ctl, struct.pack("<IIQIIQQ", CMD_BLOCK_GRANT, 40, 0, CONTEXT, 0, off, span))
        n1 = len(e.irqs)
        post(e, ctl, struct.pack("<IIQQQQIIII", CMD_QUEUE_CREATE, 56, 0, qid, QSUB, QCOMP, QDATA, QDATA, 2, 0))
        check(e.wait_irqs(n1 + 2), "QUEUE_CREATE: interrupt")
        typ, body = take(e, ctl)
        status = struct.unpack_from("<I", body, 16)[0]
        check(typ == EVT_COMPLETE and status == 0, f"QUEUE_CREATE answered COMPLETE status {status}")
        while arm(e, ctl):
            take(e, ctl)

        q = Ring("queue", QSUB, QCOMP, QDATA, QDATA, QSUB)
        check(not arm(e, q), "queue completion ring armed")
        n2 = len(e.irqs)
        post(e, q, struct.pack("<IIQQQQ", CMD_COMMAND_BUFFER, 40, 0, qid, 0x100, 0))
        got = e.wait_irqs(n2 + 2)
        seen = []
        while True:  # CB_SUBMITTED (0x405) comes first where the guest asked for it, then CB_COMPLETE (0x400)
            typ, body = take(e, q)
            seen.append(typ)
            if typ == EVT_CB_COMPLETE:
                break
            arm(e, q)
        cb = struct.unpack_from("<Q", body, 16)[0]
        stat = struct.unpack_from("<I", body, 40)[0]
        print(f"queue records: {[hex(t) for t in seen]}; CB_COMPLETE size {len(body)} cb {cb:#x} status {stat}; IRQs {e.irqs[n2:]}")
        check(seen[-1] == EVT_CB_COMPLETE and cb == 0x100, "an empty COMMAND_BUFFER completed (CB_COMPLETE for cb 0x100)")
        check(stat == 0, "CB_COMPLETE status OK")
        check(got and e.irqs[n2:n2 + 2] == [(0, 1), (0, 0)], "its interrupt arrived as an IRQ pulse")
        while arm(e, q):
            take(e, q)
        e.wr(REG_STATUS, 0)
        e.rd(REG_STATUS)
        return finish(e)
    except Exception as ex:  # noqa
        import traceback
        traceback.print_exc()
        fails.append(repr(ex))
        return finish(e)


def finish(e):
    try:
        e.send(OP_BYE)
        e.proc.wait(timeout=60)
    except Exception:
        e.proc.kill()
    print("host exit code:", e.proc.returncode)
    check(e.proc.returncode == 0, "the host ended cleanly on BYE")
    print("RESULT:", "PASS" if not fails else "FAIL " + "; ".join(fails))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
