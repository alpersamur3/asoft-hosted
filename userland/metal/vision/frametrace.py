#!/usr/bin/env python3
# Reads the frame trace rows of a hosted log (plug-in asoft-frametrace=1, userland/metal/vision/FrameTrace.inc) and says which of the
# four explanations the bad frames fit:
#   H1  a swapchain picture was presented with nothing drawn into it
#   H2  it was drawn, but from stale inputs (the picture it had before came out again)
#   H3  the compositor sampled another picture than the newest one, or sampled it before it was drawn
#   H4  the compositor's own display surface was swapped without being drawn (or the draw did not land)
#   H5  the frame's command buffer was refused: its draws were encoded and never submitted (flag ERROR); the rf rows say why
# usage: frametrace.py LOG [--links] [--list]   (--links: each swapchain picture alone; --list: every composite, one a line)
import collections
import re
import sys

DIGITS = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz+/"
FAILED, ERROR, FILL_OR_LOOP, WAITED, SIGNAL_OR_HOLE, NO_SOURCE = 1, 2, 4, 8, 16, 32
REPLACED, OLD = 64, 128
ROW = re.compile(r"oneios-gpu-text: ([^\[]+)\[(\d+)\] problem (F[bw].*?)\s*$")
Rec = collections.namedtuple("Rec", "ms tsid ssid a draws flags h1 h2")


def num(text):
    v = 0
    for c in text:
        v = v * 64 + DIGITS.index(c)
    return v


RF = re.compile(r"oneios-gpu-text: ([^\[]+\[\d+\]) problem (rf.*?)\s*$")


def refusals(lines):
    """-> one line a distinct refusal reason of a process, from the rf rows (Refusal.inc)"""
    seen = {}   # (process, k) -> [count, ms, kept, {part: text}, label]
    other = {}
    for line in lines:
        m = RF.search(line)
        if not m:
            continue
        who, row = m.groups()
        head = re.match(r"rf(\d+) n(\d+) t(\d+)( k)?$", row)
        part = re.match(r"rf(\d+)\.(\d) (.*)$", row)
        label = re.match(r"rfL(\d+) (.*)$", row)
        rest = re.match(r"rfx n(\d+)$", row)
        if rest:
            other[who] = int(rest.group(1))
            continue
        found = head or part or label
        if not found:
            continue
        e = seen.setdefault((who, int(found.group(1))), [0, 0, False, {}, ""])
        if head:
            e[0], e[1], e[2] = int(head.group(2)), int(head.group(3)), bool(head.group(4))
        elif part:
            e[3][int(part.group(2))] = part.group(3)
        else:
            e[4] = label.group(2)
    out = []
    for (who, k), (n, ms, kept, parts, label) in sorted(seen.items()):
        out.append("refused %s #%d x%d, last at %d ms%s: %s%s" % (who, k, n, ms, " (call dropped, buffer kept)" if kept else "",
                   "".join(parts[j].ljust(39) if j < max(parts) else parts[j] for j in sorted(parts)) or "(text rows missing)", " [%s]" % label if label else ""))
    out.extend("refused %s: %d more with other reasons" % (who, n) for who, n in sorted(other.items()))
    return out


def parse(lines):
    """-> records by process letter, the last totals by process letter, notes about rows that are missing"""
    recs = {"b": [], "w": []}
    totals, notes = {}, []   # totals[proc][kind] = {letter: count}, the newest row of each kind
    tables, body, seqs = {}, collections.defaultdict(list), collections.defaultdict(list)
    for line in lines:
        m = ROW.search(line)
        if not m:
            continue
        row = m.group(3)
        proc, key = row[1], (m.group(2), row[1], row[2])
        kind = row[3:4]
        if row[3:7] == " on ":
            notes.append("armed %s: %s" % (proc, row[7:]))
        elif kind == "T":
            t = tables.setdefault(key, {})
            for part in row[4:].split():
                if "=" in part:
                    i, sid = part.split("=", 1)
                    if sid.isdigit():
                        t[DIGITS.index(i)] = int(sid)
        elif proc == "b" and row[3:4] in "QEdgvMpqalczZwfxykobh" and row[4:5] == " ":
            notes.append("slots %s %s" % (row[2], row[3:]))
        elif kind == "D" and row[4:5] == " ":
            notes.append("dropped by backboardd's row filter: " + row[5:])
        elif kind in ("S", "P", "C", "W", "R") and row[4:5] == " ":
            totals.setdefault(proc, {})[kind] = {f[0]: int(f[1:]) for f in row[4:].split() if f[1:].isdigit()}
        elif kind == ":" and len(row) >= 10:
            seqs[key].append(num(row[4:6]))
            body[key].append((num(row[6:10]), row[10:]))
    for key, rows in body.items():
        _, proc, dump = key
        table = tables.get(key, {})
        missing = max(seqs[key]) - min(seqs[key]) + 1 - len(set(seqs[key]))
        if missing or key not in tables:
            notes.append("%s dump %s: %d record rows missing%s" % (proc, dump, missing, "" if key in tables else ", no table row"))
        for ms, data in rows:
            for o in range(0, len(data) - 11, 12):
                f = data[o:o + 12]
                try:
                    ms += num(f[0:2])
                    t, a = num(f[2]), num(f[3])
                    sid = table.get(t, 0)
                    ssid = table.get(a, 0) if proc == "w" else 0
                    draws, flags = num(f[4]), num(f[5])
                    if proc == "w" and draws >= 16:   # 32 the last new picture composited instead, 16 an old one let through
                        flags |= REPLACED if draws >= 32 else OLD
                        draws &= 15
                    recs[proc].append(Rec(ms, sid, ssid, 3 if proc == "w" else a, draws, flags, num(f[6:9]), num(f[9:12])))
                except ValueError:
                    notes.append("%s dump %s: a garbled record %r" % (proc, dump, f))
    for p in recs:
        recs[p] = sorted(set(recs[p]), key=lambda r: r.ms)
    return recs, totals, notes


def content(r):
    """a backboardd record that put a picture into its target"""
    return r.tsid and (r.draws > 0 or r.a == 2) and not r.flags & FILL_OR_LOOP


def classify(recs):
    """-> [(composite, class, why)] for every composite whose picture came back or whose ring skipped a surface"""
    wb, bb = recs["w"], recs["b"]
    links = {r.tsid for r in bb if r.tsid} | {r.ssid for r in wb if r.ssid}
    screen = [r for r in wb if r.tsid and r.tsid not in links]
    passes = [r for r in bb if content(r)]
    out = []
    for n, r in enumerate(screen):
        before = screen[max(0, n - 6):n]
        back = bool(before) and r.h2 and r.h2 != before[-1].h2 and any(p.h2 == r.h2 for p in before[-4:-1])
        between = set()
        for p in reversed(before):
            if p.h2 == r.h2:
                break
            between.add(p.h2)
        # A picture back after one other picture alone: a blinking caret or a hover ring, unless the link says otherwise (below).
        two = len(between) < 2
        hole = bool(r.flags & SIGNAL_OR_HOLE)
        if hole:
            out.append((r, "H4", "surface %d's turn: one of the display's ring was swapped without a composite" % r.tsid))
        if not back:
            continue
        latest = [p for p in passes if p.tsid == r.ssid and p.ms <= r.ms]
        if latest and latest[-1].flags & ERROR:
            out.append((r, "H5", "the frame's command buffer was refused: the last draw into link %d was never submitted" % r.ssid))
            continue
        if two:
            drawn = [p for p in passes if p.ms <= r.ms - 4]
            if not drawn or drawn[-1].tsid == r.ssid or drawn[-1].h1 == r.h1 or any(p.h1 == drawn[-1].h1 for p in screen[:n + 1]):
                continue
            out.append((r, "H3", "link %d sampled again while link %d had a newer picture" % (r.ssid, drawn[-1].tsid)))
            continue
        if r.draws == 0 or r.flags & (ERROR | NO_SOURCE):
            out.append((r, "H4", "the composite drew nothing or failed (draws %d, flags %d)" % (r.draws, r.flags)))
            continue
        old = [p for p in before if p.ssid and p.h1 == r.h1]
        if not old:
            if len(before) >= 4:
                out.append((r, "H4", "the sampled picture is new, the display shows an old one: the composite did not land"))
            else:
                out.append((r, "?", "too early in the dump"))
            continue
        earlier = [p for p in screen[:n] if p.ssid == r.ssid]
        if not earlier:
            out.append((r, "?", "link %d not sampled before in the dump" % r.ssid))
            continue
        since = earlier[-1].ms
        mine = [p for p in passes if p.tsid == r.ssid and since < p.ms <= r.ms]
        if mine:
            last = mine[-1]
            if last.h1 != r.h1:
                out.append((r, "H3", "link %d was sampled before backboardd's draw into it was done" % r.ssid))
            else:
                out.append((r, "H2", "link %d was drawn (%d draws) and holds an old picture again" % (r.ssid, last.draws)))
            continue
        sampled = {p.h1 for p in screen[:n + 1]}
        newer = [p for p in passes if p.tsid != r.ssid and since < p.ms <= r.ms - 4 and p.h1 not in sampled]
        if newer:
            out.append((r, "H3", "link %d sampled again while link %d had a newer picture" % (r.ssid, newer[-1].tsid)))
        else:
            out.append((r, "H1", "nothing drawn into link %d since it was last sampled" % r.ssid))
    return out, screen


def counts(totals):
    out = []
    for p, name in (("b", "backboardd"), ("w", "wakeboardd")):
        t = totals.get(p, {})
        if "S" in t:
            c = t["S"]
            out.append("%s since start: empty presents %d, filled %d, waits already reached %d, failed buffers %d, ring skips %d, returns %d"
                       % (name, c.get("e", 0), c.get("f", 0), c.get("w", 0), c.get("x", 0), c.get("h", 0), c.get("l", 0)))
        if "P" in t:
            c = t["P"]
            out.append("%s render passes %d: taken %d; not taken: no colour texture %d, narrower than 1280 %d, not a swapchain link %d"
                       % (name, c.get("p", 0), c.get("t", 0), c.get("n", 0), c.get("s", 0), c.get("g", 0)))
        if "R" in t:
            out.append("%s old pictures replaced %d, old ones let through %d" % (name, t["R"].get("r", 0), t["R"].get("s", 0)))
        if "C" in t or "W" in t:
            c, w = t.get("C", {}), t.get("W", {})
            out.append("%s command buffers %d, events signalled %d shared %d plain, link writes %d blit %d compute, values set by the CPU %d"
                       % (name, c.get("c", 0), c.get("e", 0), c.get("m", 0), w.get("b", 0), w.get("k", 0), w.get("v", 0)))
    return out


def blind(recs, screen):
    """why the records cannot say anything of the client's side, or None"""
    bb = [r for r in recs["b"] if r.tsid or r.flags & SIGNAL_OR_HOLE]
    if not bb:
        return "no backboardd records: cannot tell H1/H2/H3"
    if screen:
        near = [r for r in bb if screen[0].ms - 500 <= r.ms <= screen[-1].ms + 500]
        if not near:
            return "no backboardd records at the composites' time: cannot tell H1/H2/H3"
    sampled = [r for r in screen if r.ssid]
    if (len(sampled) >= 20 and len({r.ssid for r in sampled}) > 1 and len({r.h1 for r in sampled}) == 1
            and len({r.h2 for r in sampled}) > 3):
        return ("the sampled pictures read as one value for %d links while the display changed (unreadable): cannot tell H1/H2/H3"
                % len({r.ssid for r in sampled}))
    return None


def per_link(recs):
    """each swapchain picture alone, over its hand-overs to the compositor: did it come back with what it showed the time before,
    with other pictures shown in between, and was anything drawn into it since?"""
    wb = [r for r in recs["w"] if r.ssid and r.tsid]
    passes = [r for r in recs["b"] if content(r)]
    out = {}
    last = {}        # link -> the last composite of its previous hand-over
    for n, r in enumerate(wb):
        if n and wb[n - 1].ssid == r.ssid:
            last[r.ssid] = r
            continue
        t = out.setdefault(r.ssid, collections.Counter())
        t["handed"] += 1
        if r.flags & REPLACED:
            t["replaced"] += 1
        elif r.ssid in last:
            before = last[r.ssid]
            between = [p for p in wb[:n] if p.ms > before.ms]
            if r.h2 == before.h2 and any(p.h2 != r.h2 for p in between):
                if not recs["b"]:
                    t["old, backboardd unknown"] += 1
                elif [p for p in passes if p.tsid == r.ssid and p.ms <= r.ms][-1:] and [p for p in passes if p.tsid == r.ssid and p.ms <= r.ms][-1].flags & ERROR:
                    t["old, draw refused (H5)"] += 1
                elif any(p.tsid == r.ssid and before.ms < p.ms <= r.ms for p in passes):
                    t["old, though drawn (H2)"] += 1
                else:
                    t["old, not drawn (H1)"] += 1
            elif r.h2 != before.h2:
                t["new"] += 1
        last[r.ssid] = r
    return out


def link_lines(recs):
    return ["link %d: handed over %d: %s" % (sid, t["handed"],
            ", ".join("%s %d" % (k, t[k]) for k in ("new", "old, draw refused (H5)", "old, not drawn (H1)", "old, though drawn (H2)", "old, backboardd unknown",
                                                     "replaced") if t[k]) or "nothing to compare")
            for sid, t in sorted(per_link(recs).items())]


def slot_lines(rows):
    """the rows of what backboardd bound, dumped when the pictures came back, and what they say"""
    dumps = collections.OrderedDict()
    for row in rows:
        _, dump, rest = row.split(" ", 2)
        dumps.setdefault(dump, []).append(rest)
    out = []
    for dump, rest in dumps.items():
        out.extend("  slots %s: %s" % (dump, r) for r in rest)
        head = [r for r in rest if r.startswith("M ")]
        if head and " p" in head[0]:
            periodic = int(head[0].rsplit("p", 1)[1])
            out.append("PERIOD %s: %s" % (dump, "%d bindings hold floats that repeat every third frame (p, q, a, l, c rows: which, "
                       "their values, the ring slots, the pipeline, the binder)" % periodic if periodic else
                       "no followed binding repeats with period three in its first 256 bytes"))
        said = {r[0]: {f[0]: int(f[1:]) for f in r[2:].split() if f[1:].isdigit()} for r in rest if r[:2] in ("Q ", "E ")}
        q, e = said.get("Q", {}), said.get("E", {})
        if "c" not in q:
            out.append("SLOTS %s: too few frames" % dump)
            continue
        if q["c"]:
            text = "the CPU's own bytes take turns (%d of %d bindings a frame are those of three frames before, not of the last)" % (q["c"], q["k"])
        else:
            text = "no bound bytes come back every third frame: the CPU bound new or unchanged ones; the old state is elsewhere"
        if e.get("e"):
            text += "; %d changed between draw and commit (patched after encoding)" % e["e"]
        if e.get("a"):
            text += "; %d changed between commit and the GPU's end (written too late)" % e["a"]
        out.append("SLOTS %s: %s" % (dump, text))
    return out


def report(recs, totals, notes, listing=False, links=False, refused=()):
    lines = list(refused)
    events, screen = classify(recs)
    bb = recs["b"]
    why_blind = blind(recs, screen)
    if why_blind:
        events = [e for e in events if e[1] == "H4" and ("ring" in e[2] or "drew nothing" in e[2])]   # the compositor's alone
    empties = [r for r in bb if r.flags & SIGNAL_OR_HOLE and (r.a == 3 or r.flags & FILL_OR_LOOP)]
    filled = [r for r in empties if r.flags & FILL_OR_LOOP]
    failed = [r for r in bb if r.flags & FAILED]
    gaps = [(a.ms, b.ms - a.ms) for a, b in zip(screen, screen[1:]) if 100 < b.ms - a.ms < 3000]
    count = collections.Counter(c for _, c, _ in events)
    lines.append("records: backboardd %d, wakeboardd %d (composites %d)" % (len(bb), len(recs["w"]), len(screen)))
    armed = [n for n in notes if n.startswith("armed ")]
    lines.extend(sorted(set(armed)) or ["no 'on' row: the switches were not read, or the plug-in is not this one"])
    notes = [n for n in notes if n not in armed]
    lines.extend(counts(totals))
    lines.append("in the dumps: presents with nothing drawn %d (filled %d), buffers CoreRE calls failed %d, composite gaps over 100 ms %d"
                 % (len(empties), len(filled), len(failed), len(gaps)))
    lines.append("display surfaces in the dumps: %s; links sampled: %s"
                 % (sorted({r.tsid for r in screen}), sorted({r.ssid for r in screen if r.ssid})))
    replaced = [r for r in screen if r.flags & REPLACED]
    old = [r for r in screen if r.flags & OLD]
    lines.append("old pictures replaced by the last new one %d, old ones let through %d" % (len(replaced), len(old)))
    lines.extend(n for n in notes if n.startswith("dropped by "))
    notes = [n for n in notes if not n.startswith("dropped by ")]
    if links:
        lines.extend(link_lines(recs))
    lines.append("bad composites: " + (", ".join("%s %d" % (k, count[k]) for k in ("H5", "H1", "H2", "H3", "H4", "?") if count[k]) or "none"))
    for cls in ("H5", "H1", "H2", "H3", "H4"):
        for r, c, why in [e for e in events if e[1] == cls][:3]:
            lines.append("  %s at %d ms: %s" % (c, r.ms, why))
    ranked = [(count[k], k) for k in ("H5", "H1", "H2", "H3", "H4") if count[k]]
    total = sum(n for n, _ in ranked)
    if len(replaced) >= 3 and not events:
        verdict = "old pictures handed over and replaced (%d composites): nothing had written them (H1), none reached the screen" % len(replaced)
    elif why_blind:
        verdict = why_blind + ("; the compositor alone shows %d H4 events" % count["H4"] if count["H4"] else "")
    elif ranked and total >= 3:
        best_n, best = max(ranked)
        verdict = best if best_n >= 0.7 * total else "mixed (%s)" % " + ".join(k for _, k in sorted(ranked, reverse=True))
        if failed and best == "H1":
            verdict += " (with CoreRE's failed command buffers: render graph errors)"
    elif len(filled) >= 3:
        verdict = "H1, filled (nothing drawn before %d presents; no old picture reached the screen in the dumps)" % len(filled)
    elif len(empties) >= 3:
        verdict = "H1 (presents with nothing drawn; no bad composite in the dumps)"
    else:
        verdict = "none of the four seen in the dumps"
    lines.append("VERDICT: " + verdict)
    lines.extend(slot_lines([n for n in notes if n.startswith("slots ")]))
    notes = [n for n in notes if not n.startswith("slots ")]
    if notes:
        lines.append("notes: " + "; ".join(notes[:6]))
    if listing:
        why = {(r.ms, r.tsid): c for r, c, _ in events}
        for r in screen:
            lines.append("%9d display %d <- link %d draws %d flags %2d src %06o dst %06o %s"
                         % (r.ms, r.tsid, r.ssid, r.draws, r.flags, r.h1, r.h2, why.get((r.ms, r.tsid), "")))
    return "\n".join(lines)


def main():
    if len(sys.argv) < 2:
        print(__doc__ or "usage: frametrace.py LOG [--list]")
        return 2
    with open(sys.argv[1], errors="replace") as f:
        text = f.readlines()
    recs, totals, notes = parse(text)
    print(report(recs, totals, notes, "--list" in sys.argv, "--links" in sys.argv, refusals(text)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
