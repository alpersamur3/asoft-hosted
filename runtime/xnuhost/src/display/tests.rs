// SPDX-License-Identifier: MIT
//! tests/test_display_mode.c: the real display module against a stand-in helper on the real socket: where the guest's
//! mode comes from; and direct frames, the helper being the display helper's own protocol code (oneios-display's xhd):
//! it says it is direct, gets guest RAM and the table, copies a frame from scattered guest pages and answers; one that
//! never answers is answered for. The display's state is once per process: each case runs in a process of its own
//! (the test binary runs itself again with XH_DISPLAY_CASE naming the case).
use std::os::fd::{AsFd, AsRawFd};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU32, AtomicU64};
use std::sync::mpsc;
use std::time::Instant;

use oneios_display::sys as dsys;
use oneios_display::xhd::{self, Direct, Rect, DONE_FAILED};

use super::*;

const CASE: &str = "XH_DISPLAY_CASE";

/// Runs `body` in a child process with `case` set (the test's name `name`); in that child, runs it.
fn in_child(name: &str, case: &str, body: impl FnOnce(&Path)) {
    if let Ok(c) = std::env::var(CASE) {
        if c == case {
            let dir = PathBuf::from(std::env::var("XH_DISPLAY_DIR").unwrap());
            let ok = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| body(&dir))).is_ok();
            use std::io::Write;
            let _ = std::io::stdout().flush();
            // SAFETY: the end of this child process (its threads, the accept thread among them, are not joined).
            unsafe { libc::_exit(if ok { 0 } else { 1 }) };
        }
        return;
    }
    let dir = std::env::temp_dir().join(format!("xnuhost-display-{}-{case}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let me = std::env::current_exe().unwrap();
    let status = std::process::Command::new(me)
        .args([format!("display::tests::{name}").as_str(), "--exact", "--nocapture", "--test-threads=1"])
        .env(CASE, case)
        .env("XH_DISPLAY_DIR", &dir)
        .status()
        .unwrap();
    let _ = std::fs::remove_dir_all(&dir);
    println!("{case}: {}", if status.success() { "ok" } else { "FAILED" });
    assert!(status.success(), "{case}: {status}");
}

fn config(dir: &Path, mode: Mode, (w, h, hz): (u32, u32, u32), fallback: Option<&str>) -> Config {
    let mut c = Config::new();
    c.mode = mode;
    c.session = dir.to_string_lossy().into_owned();
    (c.scale, c.width, c.height, c.hz) = (3, w, h, hz);
    if let Some(f) = fallback {
        c.set("panel-fallback", f).unwrap();
    }
    c
}

/// The helper: reports `report` (w, h, hz), then takes the hello: its frame's width, height, stride, format and the
/// memfd's size.
fn helper(path: PathBuf, report: (u32, u32, u32)) -> Option<(u32, u32, u32, u32, i64)> {
    let fd = xhd::connect(&path, 3000, &xhd::no_stop).ok()?;
    xhd::send_panel(fd.as_fd(), report.0, report.1, report.2, 0).ok()?;
    dsys::poll_one(fd.as_fd(), libc::POLLIN, 15000, true).ok()?;
    let mut packet = [0u8; Message::BYTES];
    let got = dsys::recv_packet(fd.as_fd(), &mut packet, 0).ok()?;
    let m = Message::parse(&packet[..got.length]).filter(|m| m.is(Kind::Hello))?;
    let (size, _) = dsys::file_size(got.fds.first()?.as_fd()).ok()?;
    Some((m.a, m.b, m.c, m.d, size))
}

/// One case: the frame, the hello and the time as expected.
#[allow(clippy::too_many_arguments)]
fn mode_case(
    name: &str,
    case: &str,
    mode: Mode,
    pinned: (u32, u32, u32),
    report: (u32, u32, u32),
    fallback: Option<&str>,
    want: (u32, u32, u32),
    most_s: f64,
) {
    in_child(name, case, |dir| {
        let c = config(dir, mode, pinned, fallback);
        let path = dir.join("display.sock");
        let helper = std::thread::spawn(move || helper(path, report));
        let t0 = Instant::now();
        let got = init(&c).expect("display init");
        assert_eq!(got, want, "guest mode");
        assert!(t0.elapsed().as_secs_f64() <= most_s, "took {:?}", t0.elapsed());
        let (w, h, stride, format, size) = helper.join().unwrap().expect("the helper's hello");
        assert!(w == want.0 && h == want.1 && stride == want.0 * 4 && format == 1);
        // what the guest's scanout has to fit: 17.97 MB at 1440x3120
        assert_eq!(size, (want.0 * 4 * want.1) as i64);
        let d = get().unwrap();
        assert!(d.width == want.0 && d.height == want.1 && d.stride == want.0 * 4);
    });
}

#[test]
fn a_session_takes_the_helpers_report() {
    let name = "a_session_takes_the_helpers_report";
    mode_case(name, "report", Mode::Takeover, (0, 0, 0), (1440, 3120, 120), None, (1440, 3120, 120), 5.0);
}

#[test]
fn another_panels_report() {
    // not the default: only the report can give this
    let name = "another_panels_report";
    mode_case(name, "another", Mode::Takeover, (0, 0, 0), (1260, 2800, 90), None, (1260, 2800, 90), 5.0);
    // the base S25's PA1 panel
    mode_case(name, "s25", Mode::Takeover, (0, 0, 0), (1080, 2340, 120), None, (1080, 2340, 120), 5.0);
}

#[test]
fn a_configured_mode_wins() {
    let name = "a_configured_mode_wins";
    mode_case(name, "configured", Mode::Takeover, (1080, 2340, 60), (1440, 3120, 120), None, (1080, 2340, 60), 1.0);
}

#[test]
fn a_bench_run_assumes() {
    let name = "a_bench_run_assumes";
    // the S24 Ultra's, without waiting
    mode_case(name, "bench", Mode::Bench, (0, 0, 0), (1440, 3120, 120), None, (1440, 3120, 120), 1.0);
    // panel-fallback= is what a bench run assumes (the Galaxy S25's and A56's panel), without waiting
    let f = Some("1080x2340@120");
    mode_case(name, "fallback", Mode::Bench, (0, 0, 0), (1440, 3120, 120), f, (1080, 2340, 120), 1.0);
    // a helper's report still wins over panel-fallback=
    mode_case(name, "report-wins", Mode::Takeover, (0, 0, 0), (1440, 3120, 120), f, (1440, 3120, 120), 5.0);
}

// ---- direct frames -----------------------------------------------------------------------------------------------------
const RAM_PA: u64 = 0x8_0000_0000;
const RAM_BYTES: usize = 0x40000;
const DW: u32 = 16;
const DH: u32 = 40;
const DSTRIDE: u32 = 80;

/// The display's own call of input.rs's touch-to-frame end is counted by input.rs: LAST_SHOWN changes.
static ANSWERED: AtomicU32 = AtomicU32::new(0);
static ANSWERED_SEQ: AtomicU64 = AtomicU64::new(0);

/// The helper: direct, copies the frame from guest RAM, compares it with the guest's pages 3, 1, 2 (4 KiB each, in that
/// order), answers (answer 1: done, 2: done with DONE_FAILED, 0: never). (copied and right, its seq)
fn direct_helper(
    path: PathBuf,
    answer: u32,
    ram: &'static [u8],
    allow_drain: Option<mpsc::Receiver<()>>,
) -> Option<(bool, u64)> {
    let fd = xhd::connect(&path, 3000, &xhd::no_stop).ok()?;
    xhd::send_panel(fd.as_fd(), DW, DH, 120, xhd::PANEL_DIRECT).ok()?;
    let frame = xhd::recv_hello(fd.as_fd(), 3000).ok()?;
    if let Some(gate) = allow_drain {
        gate.recv_timeout(std::time::Duration::from_secs(3)).expect("test producer must release helper");
    }
    let mut d = Direct::new();
    let mut damage = Rect::EMPTY;
    for _ in 0..300 {
        if d.pending.is_some() || !xhd::drain_direct(fd.as_fd(), frame.width, frame.height, &mut damage, Some(&mut d)) {
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(10));
    }
    let p = d.pending?;
    let mut dst = vec![0u8; (DW * 4 * DH) as usize];
    let done = d.copy_direct(&mut dst, DW as usize * 4, DW, DH, false, None);
    let mut ok = done.is_ok_and(|r| r.w == DW && r.h == DH);
    for y in 0..DH as u64 {
        for x in 0..DW as u64 * 4 {
            let at = y * DSTRIDE as u64 + x;
            let page = match at / 4096 {
                0 => 3,
                1 => 1,
                _ => 2,
            };
            ok &= dst[(y * DW as u64 * 4 + x) as usize] == ram[(page * 4096 + at % 4096) as usize];
        }
    }
    if answer != 0 {
        let _ = xhd::send_done(fd.as_fd(), p.seq, if answer == 2 { DONE_FAILED } else { 0 });
    }
    std::thread::sleep(std::time::Duration::from_millis(400)); // still connected while xnuhost waits (or gives up)
    Some((ok, p.seq))
}

fn wait_for(mut f: impl FnMut() -> bool) -> bool {
    for _ in 0..300 {
        if f() {
            return true;
        }
        std::thread::sleep(std::time::Duration::from_millis(10));
    }
    f()
}

fn direct_case(case: &str, answer: u32) {
    in_child("direct_frames", case, |dir| {
        // pinned: the report comes later, to the reader
        let c = config(dir, Mode::Takeover, (DW, DH, 120), None);
        let ram_fd = dsys::memfd("test-ram", RAM_BYTES).unwrap();
        let mut map = Map::new(ram_fd.as_fd(), RAM_BYTES, true).unwrap();
        for (i, b) in map.bytes_mut().iter_mut().enumerate() {
            *b = (i * 7 + i / 4096) as u8;
        }
        let map: &'static Map = Box::leak(Box::new(map));
        init(&c).expect("display init");
        let path = dir.join("display.sock");
        let helper = std::thread::spawn(move || direct_helper(path, answer, map.bytes(), None));
        set_ram(ram_fd.as_raw_fd(), RAM_PA, RAM_BYTES as u64);
        assert!(wait_for(direct), "the helper is direct");
        let segs = Arc::new(vec![Entry::new(RAM_PA + 0x3000, 0x1000), Entry::new(RAM_PA + 0x1000, 0x2000)]); // pages 3, then 1 and 2
        let outside = Arc::new(vec![Entry::new(RAM_PA + RAM_BYTES as u64, 0x1000)]);
        let done: Done = std::sync::Arc::new(|seq| {
            ANSWERED_SEQ.store(seq, Ordering::SeqCst);
            ANSWERED.fetch_add(1, Ordering::SeqCst);
        });
        assert!(!post(&outside, 0, DSTRIDE, DW, DH, [0, 0, DW, DH], 1, &done)); // not RAM: not posted
        assert!(post(&segs, 0, DSTRIDE, DW, DH, [0, 0, DW, DH], 2, &done));
        assert!(wait_for(|| ANSWERED.load(Ordering::SeqCst) != 0));
        let (ok, seq) = helper.join().unwrap().expect("the helper copied a frame");
        assert!(ANSWERED_SEQ.load(Ordering::SeqCst) == 2 && ok && seq == 2);
        if answer == 2 {
            // it said it could not copy: xnuhost copies again
            assert!(wait_for(|| !direct()), "no longer direct");
        }
    });
}

#[test]
fn direct_frames() {
    // the helper copies from guest RAM and answers; a helper that could not copy one turns them off; a helper that
    // never answers is answered for
    direct_case("answers", 1);
    direct_case("cannot-copy", 2);
    direct_case("never-answers", 0);
}

/// display-ack=send: the guest's flush is answered as soon as the frame's message is on the helper's socket, and the
/// helper's own answer later is recorded, not answered again. A helper that falls `DIRECT_SLOTS - 1` frames behind
/// (never answers) takes the last frames back to the done answer (then the 100 ms timeout answers it).
#[test]
fn the_send_answer() {
    in_child("the_send_answer", "answers-at-the-send", |dir| {
        let mut c = config(dir, Mode::Takeover, (DW, DH, 120), None);
        c.set("display-ack", "send").unwrap();
        let ram_fd = dsys::memfd("test-ram", RAM_BYTES).unwrap();
        let mut map = Map::new(ram_fd.as_fd(), RAM_BYTES, true).unwrap();
        for (i, b) in map.bytes_mut().iter_mut().enumerate() {
            *b = (i * 7 + i / 4096) as u8;
        }
        let map: &'static Map = Box::leak(Box::new(map));
        init(&c).expect("display init");
        let path = dir.join("display.sock");
        let helper = std::thread::spawn(move || direct_helper(path, 1, map.bytes(), None));
        set_ram(ram_fd.as_raw_fd(), RAM_PA, RAM_BYTES as u64);
        assert!(wait_for(direct), "the helper is direct");
        let segs = Arc::new(vec![Entry::new(RAM_PA + 0x3000, 0x1000), Entry::new(RAM_PA + 0x1000, 0x2000)]); // pages 3, then 1 and 2
        let done: Done = std::sync::Arc::new(|seq| {
            ANSWERED_SEQ.store(seq, Ordering::SeqCst);
            ANSWERED.fetch_add(1, Ordering::SeqCst);
        });
        assert!(post(&segs, 0, DSTRIDE, DW, DH, [0, 0, DW, DH], 2, &done));
        // the send answered it, at once and with the frame's seq
        assert_eq!(ANSWERED.load(Ordering::SeqCst), 1, "answered at the send");
        assert_eq!(ANSWERED_SEQ.load(Ordering::SeqCst), 2);
        let (ok, seq) = helper.join().unwrap().expect("the helper copied a frame");
        assert!(ok && seq == 2);
        // the helper's own answer is recorded only: no second answer
        std::thread::sleep(std::time::Duration::from_millis(200));
        assert_eq!(ANSWERED.load(Ordering::SeqCst), 1, "no second answer after the helper's");
    });
    in_child("the_send_answer", "falls-behind", |dir| {
        let mut c = config(dir, Mode::Takeover, (DW, DH, 120), None);
        c.set("display-ack", "send").unwrap();
        let ram_fd = dsys::memfd("test-ram", RAM_BYTES).unwrap();
        let map: &'static Map = Box::leak(Box::new(Map::new(ram_fd.as_fd(), RAM_BYTES, true).unwrap()));
        init(&c).expect("display init");
        let path = dir.join("display.sock");
        let (release_drain, allow_drain) = mpsc::channel();
        let helper = std::thread::spawn(move || direct_helper(path, 0, map.bytes(), Some(allow_drain))); // never answers
        set_ram(ram_fd.as_raw_fd(), RAM_PA, RAM_BYTES as u64);
        assert!(wait_for(direct));
        let segs = Arc::new(vec![Entry::new(RAM_PA + 0x3000, 0x1000), Entry::new(RAM_PA + 0x1000, 0x2000)]); // pages 3, then 1 and 2
        let done: Done = std::sync::Arc::new(|seq| {
            ANSWERED_SEQ.store(seq, Ordering::SeqCst);
            ANSWERED.fetch_add(1, Ordering::SeqCst);
        });
        // the first DIRECT_SLOTS - 1 frames out unconfirmed are answered at the send
        for seq in 2..2 + (DIRECT_SLOTS as u64 - 1) {
            assert!(post(&segs, 0, DSTRIDE, DW, DH, [0, 0, DW, DH], seq, &done), "seq {seq} posted");
            assert_eq!(ANSWERED.load(Ordering::SeqCst), (seq - 1) as u32, "seq {seq} answered at the send");
        }
        // the next one: the helper is DIRECT_SLOTS - 1 frames behind, the slot table would recycle over an unread
        // frame: it is answered the old way, by the reader's timeout
        assert!(post(&segs, 0, DSTRIDE, DW, DH, [0, 0, DW, DH], 5, &done));
        assert_eq!(ANSWERED.load(Ordering::SeqCst), DIRECT_SLOTS - 1, "not answered at the send");
        // A helper drains all ready packets and picks the newest; don't let it finish an earlier batch
        // while the producer is still posting the frames meant to demonstrate this backlog.
        release_drain.send(()).unwrap();
        assert!(wait_for(|| ANSWERED.load(Ordering::SeqCst) == DIRECT_SLOTS), "answered by the timeout");
        let (ok, seq) = helper.join().unwrap().expect("the helper copied a frame");
        assert_eq!(seq, 5, "the helper must pick the newest queued frame");
        assert!(ok, "the helper must copy the expected pixels");
    });
}

/// The posted frame (only it) ends a touch's wait for the guest's next frame, as a copied one does (flush).
#[test]
fn a_posted_frame_ends_the_touch_wait() {
    in_child("a_posted_frame_ends_the_touch_wait", "shown", |dir| {
        let c = config(dir, Mode::Takeover, (DW, DH, 120), None);
        let ram_fd = dsys::memfd("test-ram", RAM_BYTES).unwrap();
        let map: &'static Map = Box::leak(Box::new(Map::new(ram_fd.as_fd(), RAM_BYTES, true).unwrap()));
        init(&c).expect("display init");
        let path = dir.join("display.sock");
        let helper = std::thread::spawn(move || direct_helper(path, 1, map.bytes(), None));
        set_ram(ram_fd.as_raw_fd(), RAM_PA, RAM_BYTES as u64);
        assert!(wait_for(direct));
        let done: Done = std::sync::Arc::new(|_| {});
        let before = crate::input::last_shown_ns();
        assert!(!post(
            &Arc::new(vec![Entry::new(RAM_PA + RAM_BYTES as u64, 0x1000)]),
            0,
            DSTRIDE,
            DW,
            DH,
            [0, 0, DW, DH],
            1,
            &done
        ));
        assert_eq!(crate::input::last_shown_ns(), before); // not posted: no frame shown
        assert!(post(&Arc::new(vec![Entry::new(RAM_PA, 0x3000)]), 0, DSTRIDE, DW, DH, [0, 0, DW, DH], 2, &done));
        assert_ne!(crate::input::last_shown_ns(), before);
        let _ = helper.join();
    });
}

/// display-post=serial and display-present=ahb (docs/switches.md): the helper is sent "options" right after the hello,
/// with OPTION_SERIAL_POST and OPTION_PRESENT_AHB as asked. At the defaults (apart, ahb) the options say ahb alone; with
/// apart and window nothing comes between the hello and the first flush.
#[test]
fn the_serial_post_option() {
    for (case, serial, ahb) in [("post-apart", false, true), ("post-serial", true, true), ("post-window", false, false)]
    {
        in_child("the_serial_post_option", case, |dir| {
            let mut c = config(dir, Mode::Takeover, (0, 0, 0), None);
            if serial {
                c.set("display-post", "serial").unwrap();
            }
            if !ahb {
                c.set("display-present", "window").unwrap();
            }
            let options = (if serial { OPTION_SERIAL_POST } else { 0 }) | (if ahb { OPTION_PRESENT_AHB } else { 0 });
            let path = dir.join("display.sock");
            let helper = std::thread::spawn(move || {
                let fd = xhd::connect(&path, 3000, &xhd::no_stop).ok()?;
                xhd::send_panel(fd.as_fd(), 1440, 3120, 120, 0).ok()?;
                let mut kinds = Vec::new();
                while kinds.len() < 3 && !kinds.contains(&Kind::Flush) {
                    let revents = dsys::poll_one(fd.as_fd(), libc::POLLIN, 15000, true).ok()?;
                    if revents == 0 {
                        break;
                    }
                    let mut packet = [0u8; Message::BYTES];
                    let got = dsys::recv_packet(fd.as_fd(), &mut packet, 0).ok()?;
                    let m = Message::parse(&packet[..got.length])?;
                    if m.is(Kind::Options) {
                        assert_eq!(m.a, options);
                    }
                    kinds.push(m.kind()?);
                }
                Some(kinds)
            });
            init(&c).expect("display init");
            let kinds = helper.join().unwrap().expect("the helper's messages");
            let want = if options != 0 {
                vec![Kind::Hello, Kind::Options, Kind::Flush]
            } else {
                vec![Kind::Hello, Kind::Flush]
            };
            assert_eq!(kinds, want);
        });
    }
}

/// The KMS back end's mode: the panel's largest, then its fastest, then the preferred one; never a zero mode (a
/// connector list the kernel did not copy reads as zeros).
#[test]
fn kms_mode_is_the_largest_then_fastest() {
    let m = |w: u16, h: u16, hz: u32, preferred: bool| kms::ModeInfo {
        hdisplay: w,
        vdisplay: h,
        vrefresh: hz,
        kind: if preferred { kms::MODE_TYPE_PREFERRED } else { 0 },
        ..Default::default()
    };
    // a lower One UI resolution at the same rate, listed first and preferred, does not win over the native size
    let list =
        [m(1080, 2340, 120, true), m(1440, 3120, 60, false), m(1440, 3120, 120, false), m(720, 1560, 120, false)];
    let picked = kms::pick_mode(&list).unwrap();
    assert_eq!((picked.hdisplay, picked.vdisplay, picked.vrefresh), (1440, 3120, 120));
    let tie = [m(1440, 3120, 120, false), m(1440, 3120, 120, true)];
    assert_eq!(kms::pick_mode(&tie).unwrap().kind, kms::MODE_TYPE_PREFERRED);
    assert!(kms::pick_mode(&[kms::ModeInfo::default(); 32]).is_none());
    // vrefresh takes precedence; when 0, mode_hz computes from clock / (htotal * vtotal)
    assert_eq!(kms::mode_hz(&m(1440, 3120, 60, false)), 60);
    let derived = kms::ModeInfo { clock: 576_000, htotal: 1500, vtotal: 3200, ..Default::default() };
    assert_eq!(kms::mode_hz(&derived), 120);
    assert_eq!(kms::mode_hz(&kms::ModeInfo::default()), 0);
}

/// A flip's completion is found among the events read from the descriptor (struct drm_event records), whatever comes
/// before it; a vblank event alone or a short read is not one.
#[test]
fn kms_flip_event_is_found() {
    let event = |kind: u32, len: u32| {
        let mut e = vec![0u8; (len as usize).max(8)];
        e[..4].copy_from_slice(&kind.to_ne_bytes());
        e[4..8].copy_from_slice(&len.to_ne_bytes());
        e
    };
    assert!(kms::flip_completed(&event(kms::EVENT_FLIP_COMPLETE, 32)));
    let mut two = event(0x01, 32); // DRM_EVENT_VBLANK
    two.extend(event(kms::EVENT_FLIP_COMPLETE, 32));
    assert!(kms::flip_completed(&two));
    assert!(!kms::flip_completed(&event(0x01, 32)));
    assert!(!kms::flip_completed(&[0u8; 4]));
    assert!(!kms::flip_completed(&event(0x01, 0))); // a zero length ends the walk instead of looping
}

/// Damage tracking: the first frame of a geometry has no baseline (copy it all); the next compares tile by tile, so an
/// unchanged frame is empty (skipped), a changed tile is its 64x64 rectangle, a commit makes the frame the baseline,
/// and a resolution/stride change starts over.
#[test]
fn damage_track_skips_unchanged_and_marks_changed_tiles() {
    let mut t = DamageTrack::new();
    assert!(!t.prepare(720, 1560, 2880), "the first frame of a geometry has no baseline");
    t.scratch.fill(0);
    t.scratch[0] = 0x1234;
    assert!(t.prepare(720, 1560, 2880), "same geometry on the next frame");
    assert!(!t.valid);
    t.commit(3);
    assert!(t.valid);
    assert_eq!(t.epoch, 3);
    assert!(t.diff().is_empty(), "an unchanged frame is skipped");
    // The second tile of the first row changes: its rectangle only.
    t.scratch[1] = 0x5678;
    assert_eq!(t.diff().rects(), &[(64, 0, 64, 64)]);
    // Two adjacent tiles on one row merge into one rectangle.
    t.scratch[2] = 0x9abc;
    t.scratch[0] = 0xdead;
    assert_eq!(t.diff().rects(), &[(0, 0, 192, 64)]);
    // A tile of the next row (12 tiles a row at 720 px) merges into the strip above it.
    t.scratch[12] = 0xbeef;
    let merged = t.diff();
    assert_eq!(merged.rects(), &[(0, 0, 192, 128)]);
    t.commit(3);
    assert!(t.diff().is_empty(), "after a commit the frame is the baseline");
    // A resolution (and stride) change: no baseline can be compared with, the grid is rebuilt.
    assert!(!t.prepare(1080, 2340, 4320));
    assert!(!t.valid);
    assert_eq!((t.w, t.h, t.stride), (1080, 2340, 4320));
    assert_eq!(t.baseline.len(), t.scratch.len());
    assert!(t.baseline.iter().all(|&h| h == 0));
    // A stride that cannot hold the rows is not a frame the tile grid describes.
    assert!(!t.prepare(720, 1560, 720 * 4 - 4));
}

#[test]
fn damage_track_rejects_tiles_after_fallback_during_hash() {
    let mut track = DamageTrack::new();
    assert!(!track.prepare(128, 64, 512));
    track.commit(4);
    let full = DamageSet::full(128, 64);
    let identical = track.diff();
    assert!(track.damage_at_epoch(4, identical, full).is_empty());
    assert_eq!(track.damage_at_epoch(5, identical, full).rects(), full.rects());

    track.scratch[1] = 1;
    let partial = track.diff();
    assert_eq!(track.damage_at_epoch(4, partial, full).rects(), &[(64, 0, 64, 64)]);
    assert_eq!(track.damage_at_epoch(5, partial, full).rects(), full.rects());
}

/// The KMS buffers (2026-11-28): a frame is written into a buffer neither on the panel nor the target of the flip in
/// flight, flipped at once when no flip is in flight, else kept as ready for the flip thread, and a newer frame
/// written while one is ready replaces it; the first copy into each buffer is the whole frame, then each copies its
/// damage plus what it missed.
#[test]
fn kms_chain_never_waits_with_three_buffers() {
    let full = (0, 0, 1440, 3120);
    let mut c = Chain::new(3, 1440, 3120);
    // frame 1: no flip in flight, written into a buffer that is not the panel's (0), flipped at once
    c.damage(full);
    let (b1, r) = c.begin().unwrap();
    assert_ne!(b1, 0);
    assert_eq!(r.bbox(), full);
    assert_eq!(c.written(b1), Some(b1));
    let s1 = c.next_flip_seq();
    c.flipped(b1, s1, 0);
    // frame 2 while that flip is in flight: the third buffer, kept as ready
    c.damage((0, 100, 1440, 50));
    let (b2, r) = c.begin().unwrap();
    assert!(b2 != 0 && b2 != b1);
    assert_eq!(r.bbox(), full); // never written: all of it
    assert_eq!(c.written(b2), None);
    assert_eq!(c.ready, Some(b2));
    // frame 3, the flip still in flight: the ready frame is written over (never shown), not waited for
    c.damage((0, 200, 1440, 10));
    let (b3, r) = c.begin().unwrap();
    assert_eq!(b3, b2);
    assert_eq!(r.rects(), &[(0, 200, 1440, 10)]); // what changed since b2 was written
    assert_eq!(c.replaced, 1);
    assert_eq!(c.written(b3), None);
    // the flip's event: b1 is on the panel, b3 is flipped next
    assert!(c.accept_flip_event(s1));
    assert_eq!(c.flip_done(), Some(b3));
    assert_eq!(c.front, b1);
    let s2 = c.next_flip_seq();
    c.flipped(b3, s2, 10);
    // frame 4: the only free buffer is 0, which missed everything since the start
    c.damage((10, 10, 20, 20));
    let (b4, r) = c.begin().unwrap();
    assert_eq!(b4, 0);
    assert_eq!(r.bbox(), full);
    // b1 (now the panel's) missed frames 2-4's damage: written next once free
    assert_eq!(c.stale[b1].rects(), &[(0, 100, 1440, 50), (0, 200, 1440, 10), (10, 10, 20, 20)]);
}

/// With two buffers a frame waits while the flip is in flight (begin gives none) and gets the other buffer once it
/// completed; an EBUSY (a commit of the driver's own, no event) keeps the panel's buffer and retries after
/// BUSY_RETRY_MS (not FLIP_WAIT_MS); a flip past FLIP_WAIT_MS is overdue.
#[test]
fn kms_chain_two_buffers_and_busy() {
    let mut c = Chain::new(2, 100, 100);
    c.damage((0, 0, 100, 100));
    let (b, _) = c.begin().unwrap();
    assert_eq!(b, 1);
    assert_eq!(c.written(b), Some(1));
    let s1 = c.next_flip_seq();
    c.flipped(1, s1, 1_000);
    c.damage((0, 0, 5, 5));
    assert!(c.begin().is_none());
    assert!(!c.overdue(1_000 + FLIP_WAIT_MS as i64 * 1000 - 1));
    assert!(c.overdue(1_000 + FLIP_WAIT_MS as i64 * 1000));
    assert_eq!(c.flip_done(), None);
    assert_eq!(c.front, 1);
    let (b, r) = c.begin().unwrap();
    assert_eq!((b, r.bbox()), (0, (0, 0, 100, 100)));
    // EBUSY: the panel keeps 1, 0 waits as ready, retries at BUSY_RETRY_MS (4 ms, not 50 ms)
    c.busy(0, 5_000);
    assert_eq!(c.front, 1);
    assert_eq!(c.inflight_len, 0);
    assert!(c.pending_busy);
    assert_eq!(c.ready, Some(0));
    assert_eq!(c.pending_deadline_ms(), BUSY_RETRY_MS);
    assert!(!c.overdue(5_000 + BUSY_RETRY_MS as i64 * 1000 - 1));
    assert!(c.overdue(5_000 + BUSY_RETRY_MS as i64 * 1000));
    // A late flip event during EBUSY backoff indicates the blocking commit finished -> retry immediately
    assert!(c.accept_flip_event(s1));
    assert_eq!(c.flip_done(), Some(0));
    assert_eq!(c.front, 1);
    assert!(!c.pending_busy);
    // a copy that failed leaves its buffer holding nothing of the frame
    c.failed(0, (0, 0, 100, 100));
    assert_eq!(c.stale[0].rects(), &[(0, 0, 100, 100)]);
}

/// Stale `DRM_EVENT_FLIP_COMPLETE` from an earlier overdue flip carries an older `user_data` sequence and must NOT
/// prematurely complete the next flip (which would free a buffer still being scanned out).
#[test]
fn kms_flip_event_seq_ignores_stale_completion() {
    let flip_ev = |seq: u64| {
        let mut e = vec![0u8; 32];
        e[..4].copy_from_slice(&kms::EVENT_FLIP_COMPLETE.to_ne_bytes());
        e[4..8].copy_from_slice(&32u32.to_ne_bytes());
        e[8..16].copy_from_slice(&seq.to_ne_bytes());
        e
    };
    assert_eq!(kms::flip_completed_seq(&flip_ev(7)), Some(7));
    // Multiple events in one read(): highest user_data wins
    let mut batch = flip_ev(4);
    batch.extend(flip_ev(6));
    assert_eq!(kms::flip_completed_seq(&batch), Some(6));

    let mut c = Chain::new(3, 1440, 3120);
    c.damage((0, 0, 1440, 3120));
    let (b1, _) = c.begin().unwrap();
    let s1 = c.next_flip_seq();
    c.flipped(b1, s1, 0);
    // Flip 1 is late, but is not taken as done until its own event arrives.
    assert_eq!(c.note_late(FLIP_WAIT_MS as i64 * 1000), 1);
    assert!(c.accept_flip_event(s1));
    assert_eq!(c.flip_done(), None);
    let (b2, _) = c.begin().unwrap();
    let s2 = c.next_flip_seq();
    assert!(s2 > s1);
    c.flipped(b2, s2, 60_000);
    // Stale event from Flip 1 arrives: MUST be ignored so Flip 2 stays pending and front (b1) is not overwritten
    assert!(!c.accept_flip_event(s1));
    assert!(!c.accept_flip_event(0));
    assert!(!c.accept_flip_event(s2 + 1));
    // Matching event for Flip 2 completes it
    assert!(c.accept_flip_event(s2));
    assert_eq!(c.flip_done(), None);
    assert_eq!(c.front, b2);
}

/// A newer synchronous DRM write (e.g. Camera RGBA16F `scanout_write` or 2D `flush`) supersedes any older queued
/// `DrmJob` (both untaken jobs in the queue and a job already popped by `xh-drm-copy` while waiting for `drm_write`),
/// so stale BGRA UI states can never flash over a newer frame.
#[test]
fn drm_queue_supersedes_stale_bgra_job_on_sync_frame() {
    let dummy_done: Done = std::sync::Arc::new(|_| {});
    let make_job = |seq: u64, rect: super::Rect| DrmJob {
        entries: Arc::default(),
        offset: 0,
        stride: 1440 * 4,
        size: (1440, 3120),
        damage: DamageSet::from_rect(rect),
        seq,
        posted_us: 1_000,
        acked: false,
        done: dummy_done.clone(),
    };
    let mut q = DrmQueue::default();
    // Case A: untaken BGRA job superseded by a newer sync frame -> popped for damage union & fence retirement
    let (g1, ack1, wake1) = q.post(make_job(10, (0, 0, 100, 100)), false).unwrap();
    assert!(!ack1);
    assert!(wake1, "empty mailbox wakes the worker even without early ACK");
    assert!(q.is_current(g1));
    let old = q.supersede().expect("untaken job returned");
    assert_eq!(old.seq, 10);
    assert_eq!(old.damage.bbox(), (0, 0, 100, 100));
    assert!(!old.acked);
    assert!(q.take().is_none());
    assert!(!q.is_current(g1));

    // Case B: xh-drm-copy already popped job 11, then sync frame supersedes before copy acquires drm_write
    let (g2, _, _) = q.post(make_job(11, (10, 20, 30, 40)), false).unwrap();
    let (popped_gen, popped_job) = q.take().unwrap();
    assert_eq!((popped_gen, popped_job.seq), (g2, 11));
    assert!(q.is_current(popped_gen));
    assert!(q.supersede().is_none()); // queue already empty, but generation bumped
    assert!(!q.is_current(popped_gen)); // xh-drm-copy sees stale gen and skips drawing old pixels

    // Case C: two rapid async posts preserve disjoint damage but only notify once. The rectangles are far apart on
    // purpose: DamageSet merges rectangles that touch (even at a corner), so a touching pair would come back as one.
    let (g3, _, wake3) = q.post(make_job(12, (0, 0, 50, 50)), false).unwrap();
    let (g4, _, wake4) = q.post(make_job(13, (200, 200, 50, 50)), false).unwrap();
    assert!(wake3 && !wake4);
    assert!(!q.is_current(g3) && q.is_current(g4));
    let (_, merged) = q.take().unwrap();
    assert_eq!(merged.seq, 13);
    assert_eq!(merged.damage.rects(), &[(200, 200, 50, 50), (0, 0, 50, 50)]);

    // Case D: display-ack=send on DRM path: empty mailbox acks at enqueue, a second unpopped frame falls back to done
    // backpressure while preserving merged damage, and once popped the next frame acks at enqueue again.
    let (g_send1, ack_send1, wake_send1) = q.post(make_job(20, (0, 0, 40, 40)), true).unwrap();
    assert!(ack_send1, "empty DRM mailbox answers at enqueue under display-ack=send");
    // Disjoint again: a corner-touching pair would be merged into one rectangle by DamageSet.
    let (g_send2, ack_send2, wake_send2) = q.post(make_job(21, (200, 200, 40, 40)), true).unwrap();
    assert!(!ack_send2, "second unpopped frame falls back to done backpressure");
    assert!(wake_send1 && !wake_send2);
    assert!(!q.is_current(g_send1) && q.is_current(g_send2));
    let (_, j_merged) = q.take().unwrap();
    assert_eq!((j_merged.seq, j_merged.acked), (21, false));
    assert_eq!(j_merged.damage.rects(), &[(200, 200, 40, 40), (0, 0, 40, 40)]);
    let (_, ack_send3, wake_send3) = q.post(make_job(22, (0, 0, 10, 10)), true).unwrap();
    assert!(ack_send3, "once copy thread popped prior job, next frame acks at enqueue again");
    assert!(wake_send3, "draining the mailbox rearms its next wake");
    let (_, j_acked) = q.take().unwrap();
    assert_eq!((j_acked.seq, j_acked.acked), (22, true));

    // Case E: close() retires any queued job and rejects subsequent posts so `xh-drm-copy` exits cleanly.
    let (g5, _, _) = q.post(make_job(14, (0, 0, 10, 10)), false).unwrap();
    assert!(q.is_current(g5));
    let closed_job = q.close().expect("queued job returned on close");
    assert_eq!(closed_job.seq, 14);
    assert!(q.closed);
    assert!(q.post(make_job(15, (0, 0, 10, 10)), true).is_none());
}

#[test]
fn drm_damage_avoids_copying_the_gap_and_bounds_fragmentation() {
    let mut damage = DamageSet::EMPTY;
    damage.add((0, 0, 64, 64));
    damage.add((1376, 3056, 64, 64));
    assert_eq!(damage.rects(), &[(0, 0, 64, 64), (1376, 3056, 64, 64)]);
    assert_eq!(damage.bbox(), (0, 0, 1440, 3120));
    // A tile touching the first one extends it (damage.rs merges rectangles that overlap or touch).
    damage.add((64, 0, 64, 64));
    assert_eq!(damage.rects(), &[(1376, 3056, 64, 64), (0, 0, 128, 64)]);
    // Up to MAX_DAMAGE_RECTS separate regions are kept; the next folds them into the box of them all.
    let mut many = DamageSet::EMPTY;
    for i in 0..damage::MAX_DAMAGE_RECTS as u32 {
        many.add((i * 16, 0, 8, 8));
    }
    assert_eq!(many.rects().len(), damage::MAX_DAMAGE_RECTS);
    many.add((900, 900, 10, 10));
    assert_eq!(many.rects(), &[(0, 0, 910, 910)], "the ninth becomes the box of them all");
    // A whole-frame write absorbs later partial damage.
    let mut full = DamageSet::full(1440, 3120);
    full.add((10, 20, 30, 40));
    assert_eq!(full.rects(), &[(0, 0, 1440, 3120)]);
}

#[test]
fn drm_damage_copy_clips_and_stops_at_the_first_error() {
    let mut buf = [0u8; 16 * 16 * 4];
    let base = NonNull::new(buf.as_mut_ptr()).unwrap();
    // SAFETY: buf is live for the duration of the calls below.
    let frame = unsafe { Frame::new(base, buf.len(), 16, 16, 16 * 4, pixels::BGRX8) };
    let mut damage = DamageSet::from_rect((0, 0, 2, 2));
    damage.add((14, 14, 4, 4));
    damage.add((18, 0, 2, 2));
    let mut calls = Vec::new();
    assert!(!copy_damage(&frame, damage, true, |rect| {
        calls.push(rect);
        calls.len() != 2
    }));
    assert_eq!(calls, [(0, 0, 2, 2), (14, 14, 2, 2)]);
    calls.clear();
    assert!(copy_damage(&frame, damage, true, |rect| {
        calls.push(rect);
        true
    }));
    assert_eq!(calls, [(0, 0, 2, 2), (14, 14, 2, 2)], "off-screen rectangles are skipped");
    calls.clear();
    assert!(copy_damage(&frame, damage, false, |rect| {
        calls.push(rect);
        true
    }));
    assert_eq!(calls, [(0, 0, 16, 16)], "synchronous copy still gets one clipped rectangle");
    assert!(copy_damage(&frame, DamageSet::EMPTY, true, |rect| rect == (0, 0, 0, 0)));
}

/// Samsung LTPO panel VRR / LFD sysfs helper: silent no-op on non-Samsung devices, read-only when already
/// unrestricted or `display-vrr=off` or unknown format, and clears + cleanly restores a stuck `client=disp` cap.
#[test]
fn samsung_panel_vrr_parse_uncap_and_restore() {
    let dir = std::env::temp_dir().join(format!("xnuhost-panel-vrr-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();

    // 1. Non-Samsung (no vrr / vrr_lfd files): silent no-op
    assert!(panel_vrr::PanelVrr::init_at(&dir, true).is_none());

    // 2. Live S24 Ultra unrestricted output: parsed and left untouched (zero writes)
    let vrr_path = dir.join("vrr");
    let lfd_path = dir.join("vrr_lfd");
    std::fs::write(&vrr_path, "120 1\n").unwrap();
    let unrestricted = "\
scope=normal: LFD freq: 1.0hz ~ 120.0hz, div: 240 ~ 2
client=fac, scope=normal: fix=0, scalability=0, min_div=0, max_div=0
client=disp, scope=normal: fix=0, scalability=0, min_div=0, max_div=0
client=input, scope=normal: fix=0, scalability=0, min_div=0, max_div=0
";
    std::fs::write(&lfd_path, unrestricted).unwrap();
    assert_eq!(panel_vrr::parse_vrr("120 1\n"), Some((120, 1)));
    assert_eq!(
        panel_vrr::parse_lfd_summary(unrestricted).as_deref(),
        Some("scope=normal: LFD freq: 1.0hz ~ 120.0hz, div: 240 ~ 2")
    );
    // Multi-block S24 Ultra mcd_panel vrr_lfd format where early client blocks have blank `scope=normal:` lines.
    let s24_lfd = "\
- client: fac
scope=normal: 
scope=lpm: 

- client: disp
scope=normal: 

[result]
scope=normal: LFD freq: 1.0hz ~ 120.0hz, div: 240 ~ 2
scope=lpm: LFD freq: 1.0hz ~ 30.0hz, div: 30 ~ 1
";
    assert_eq!(
        panel_vrr::parse_lfd_summary(s24_lfd).as_deref(),
        Some("scope=normal: LFD freq: 1.0hz ~ 120.0hz, div: 240 ~ 2")
    );
    let mut pv = panel_vrr::PanelVrr::init_at(&dir, true).expect("Samsung panel detected");
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), unrestricted);
    pv.restore();
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), unrestricted);

    // 3. Capped client=disp with auto=false: strictly read-only
    let capped = "\
scope=normal: LFD freq: 60.0hz ~ 60.0hz, div: 4 ~ 4
client=disp, scope=normal: fix=3, scalability=0, min_div=2, max_div=4
";
    std::fs::write(&lfd_path, capped).unwrap();
    let mut pv_off = panel_vrr::PanelVrr::init_at(&dir, false).expect("Samsung panel detected");
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), capped);
    pv_off.restore();
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), capped);

    // 4. Capped client=disp with auto=true: clears cap and restores original on close
    let mut pv_auto = panel_vrr::PanelVrr::init_at(&dir, true).expect("Samsung panel detected");
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), "client=disp scope=normal fix=0 min_div=0 max_div=0\n");
    pv_auto.restore();
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), "client=disp scope=normal fix=3 min_div=2 max_div=4\n");

    // 5. Unknown vrr_lfd format: strictly read-only
    let unknown = "custom-panel-driver v1\n";
    std::fs::write(&lfd_path, unknown).unwrap();
    let mut pv_unk = panel_vrr::PanelVrr::init_at(&dir, true).expect("detected");
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), unknown);
    pv_unk.restore();
    assert_eq!(std::fs::read_to_string(&lfd_path).unwrap(), unknown);

    // 6. Boot-arg toggle parsing (when env var is not set)
    let mut cfg = Config::default();
    assert!(panel_vrr::vrr_auto(&cfg));
    cfg.boot_args = "-v display-vrr=off".into();
    assert!(!panel_vrr::vrr_auto(&cfg));
    cfg.boot_args = "-v oneios-display-vrr=0".into();
    assert!(!panel_vrr::vrr_auto(&cfg));
    cfg.boot_args = "-v display-vrr=auto".into();
    assert!(panel_vrr::vrr_auto(&cfg));

    let _ = std::fs::remove_dir_all(&dir);
}

/// xnuhost's frame into a buffer's view: B,G,R,X rows as they are, only the rectangle, clipped to the frame.
#[test]
fn kms_copy_frame_rect() {
    let (w, h) = (8u32, 4u32);
    let mut src: Vec<u8> = (0..w * h * 4).map(|i| i as u8).collect();
    let mut dst = vec![0u8; (16 * h) as usize * 4]; // a wider stride, as a dumb buffer's pitch
                                                    // SAFETY: both buffers live to the end of the test.
    let (s, t) = unsafe {
        (
            Frame::new(NonNull::new(src.as_mut_ptr()).unwrap(), src.len(), w, h, w * 4, pixels::BGRX8),
            Frame::new(NonNull::new(dst.as_mut_ptr()).unwrap(), dst.len(), w, h, 16 * 4, pixels::BGRX8),
        )
    };
    assert!(copy_frame(&s, &t, (2, 1, 3, 2)));
    for row in 0..h as usize {
        for x in 0..w as usize {
            let want = if (1..3).contains(&row) && (2..5).contains(&x) { src[row * 32 + x * 4] } else { 0 };
            assert_eq!(dst[row * 64 + x * 4], want, "row {} x {}", row, x);
        }
    }
    // a rectangle past the frame is clipped, not a panic
    assert!(copy_frame(&s, &t, (6, 3, 100, 100)));
    assert_eq!(dst[3 * 64 + 7 * 4], src[3 * 32 + 7 * 4]);
}

/// Treble DRM connector power-on decisions: non-zero DPMS or Qualcomm SDE `lp` (LP1/LP2/OFF) are forced back to 0
/// (ON), zeroed `bl_scale`/`sv_bl_scale` ranges are restored to range max, and already-ON or unrelated properties are
/// left untouched.
#[test]
fn kms_treble_connector_power_fix() {
    let mut raw = [0u8; 32];
    raw[..4].copy_from_slice(b"DPMS");
    assert_eq!(kms::prop_name(&raw), "DPMS");
    raw = [b'x'; 32];
    assert_eq!(kms::prop_name(&raw).len(), 32);

    assert_eq!(kms::connector_power_fix("DPMS", 0, 0, None), None);
    assert_eq!(kms::connector_power_fix("DPMS", 3, 0, None), Some(0));
    assert_eq!(kms::connector_power_fix("lp", 0, 0, None), None);
    assert_eq!(kms::connector_power_fix("lp", 1, 0, None), Some(0));
    assert_eq!(kms::connector_power_fix("lp", 3, 0, None), Some(0));
    assert_eq!(kms::connector_power_fix("bl_scale", 0, kms::PROP_RANGE, Some(1024)), Some(1024));
    assert_eq!(kms::connector_power_fix("bl_scale", 1024, kms::PROP_RANGE, Some(1024)), None);
    assert_eq!(kms::connector_power_fix("sv_bl_scale", 0, kms::PROP_RANGE, Some(65535)), Some(65535));
    assert_eq!(kms::connector_power_fix("bl_scale", 0, 0, Some(1024)), None); // not a range prop
    assert_eq!(kms::connector_power_fix("CRTC_ID", 89, 0, None), None);
}

#[test]
fn kms_sde_panel_power_requires_distinct_mutable_enum_choices() {
    fn entry(value: u64, name: &str) -> kms::PropertyEnum {
        let mut name_bytes = [0; 32];
        name_bytes[..name.len()].copy_from_slice(name.as_bytes());
        kms::PropertyEnum { value, name: name_bytes }
    }
    const ENUM: u32 = 1 << 3;
    const IMMUTABLE: u32 = 1 << 2;
    let modes = [entry(7, "ON"), entry(4, "LP2"), entry(2, "LP1")];
    let prop = kms::SdePanelPower::discover(33, ENUM, &modes).unwrap();
    assert_eq!((prop.on(), prop.lp1()), (7, 2));
    assert!(kms::SdePanelPower::discover(0, ENUM, &modes).is_none());
    assert!(kms::SdePanelPower::discover(33, 0, &modes).is_none());
    assert!(kms::SdePanelPower::discover(33, ENUM | IMMUTABLE, &modes).is_none());
    assert!(kms::SdePanelPower::discover(33, ENUM, &modes[..2]).is_none());
    assert!(kms::SdePanelPower::discover(33, ENUM, &[entry(7, "ON"), entry(7, "LP1")]).is_none());
    assert!(kms::SdePanelPower::discover(33, ENUM, &[entry(7, "ON"), entry(2, "ON"), entry(1, "LP1")]).is_none());

    let mut calls = Vec::new();
    assert!(prop.transition(7, 2, |property, value, flags| {
        calls.push((property, value, flags));
        true
    }));
    assert_eq!(calls, [(33, 2, kms::ATOMIC_ALLOW_MODESET | kms::ATOMIC_TEST_ONLY), (33, 2, kms::ATOMIC_ALLOW_MODESET)]);
    assert!(prop.transition(2, 7, |property, value, flags| {
        calls.push((property, value, flags));
        true
    }));
    assert_eq!(
        calls[2..],
        [(33, 7, kms::ATOMIC_ALLOW_MODESET | kms::ATOMIC_TEST_ONLY), (33, 7, kms::ATOMIC_ALLOW_MODESET)]
    );
    assert!(!prop.transition(7, 4, |_, _, _| panic!("unknown transition")));
    assert!(prop.transition(7, 7, |_, _, _| panic!("unnecessary transition")));

    let mut n = 0;
    assert!(!prop.transition(7, 2, |_, _, _| {
        n += 1;
        false
    }));
    assert_eq!(n, 1);
    n = 0;
    assert!(!prop.transition(7, 2, |_, _, flags| {
        n += 1;
        flags & kms::ATOMIC_TEST_ONLY != 0
    }));
    assert_eq!(n, 2);
}

/// Pipelined 2-deep `Present::Atomic` (`MAX_INFLIGHT = 2`, Qualcomm `RETIRE_FENCE` + `posted_start`) with 4 buffers:
/// - Commit 1 (buf 1) and Commit 2 (buf 2) are both submitted ahead of TE (`inflight_len == 2`);
/// - Frame 3 copies into free buffer 3 with zero waits and parks as `ready`;
/// - When Commit 1's `RETIRE_FENCE` signals (`retire_up_to_seq(s1, &[s1])`), `front` advances to 1, `inflight_len` drops to
///   1, and `begin_submit()` immediately pops Frame 3 (buf 3) so Commit 3 pipelines ahead of the next TE;
/// - `EBUSY` backoff (`4 ms`) preserves any newer `ready` frame and retries when `inflight[0]` retires or overdue.
#[test]
fn kms_chain_pipelined_atomic_retire_fence_four_buffers() {
    let full = (0, 0, 1440, 3120);
    let mut c = Chain::new(4, 1440, 3120);
    c.set_max_inflight(MAX_INFLIGHT);
    assert_eq!(c.max_inflight, 2);

    // Frame 1 -> buf 1, submitted immediately (1 in flight).
    c.damage(full);
    let (b1, r1) = c.begin().unwrap();
    assert_eq!((b1, r1.bbox()), (1, full));
    assert!(c.queue_ready(b1));
    assert_eq!(c.begin_submit(), Some(1));
    let s1 = c.next_flip_seq();
    c.finish_submit_ok(1, s1, 10_000, None);
    assert_eq!(c.inflight_len, 1);

    // Frame 2 while Commit 1 is in flight -> buf 2, ALSO immediately submittable (2 in flight, pipelined ahead of TE!).
    c.damage((0, 10, 1440, 20));
    let (b2, r2) = c.begin().unwrap();
    assert_eq!((b2, r2.bbox()), (2, full));
    assert!(c.queue_ready(b2), "max_inflight=2 must pipeline 2nd commit while 1st transfers");
    assert_eq!(c.begin_submit(), Some(2));
    let s2 = c.next_flip_seq();
    c.finish_submit_ok(2, s2, 14_000, None);
    assert_eq!(c.inflight_len, 2);

    // Frame 3 while 2 commits are in flight -> picks 4th buffer (buf 3) with ZERO wait and parks in `ready`.
    c.damage((0, 30, 1440, 20));
    let (b3, r3) = c.begin().unwrap();
    assert_eq!((b3, r3.bbox()), (3, full));
    assert!(!c.queue_ready(b3));
    assert_eq!(c.ready, Some(3));
    assert_eq!(c.replaced, 0);

    // Commit 1's RETIRE_FENCE signals -> front advances to 1, inflight_len drops to 1, Frame 3 submits immediately!
    let done1 = c.retire_up_to_seq(s1, &[s1]).expect("commit 1 retired");
    assert_eq!(done1.buf, 1);
    assert_eq!(c.front, 1);
    assert_eq!(c.inflight_len, 1);
    assert!(c.can_submit());
    assert_eq!(c.begin_submit(), Some(3));

    // Suppose Commit 3 hits EBUSY -> parks in `ready`, keeps Commit 2 in flight, clears on Commit 2 retire.
    c.finish_submit_busy(3, 18_000);
    assert_eq!(c.inflight_len, 1);
    assert!(c.pending_busy);
    assert_eq!(c.ready, Some(3));
    let done2 = c.retire_up_to_seq(s2, &[s2]).expect("commit 2 retired");
    assert_eq!(done2.buf, 2);
    assert!(!c.pending_busy);
    assert_eq!(c.begin_submit(), Some(3));
    c.finish_submit_sync(3);
    assert_eq!(c.front, 3);
}

/// Single-in-flight asynchronous `Present::Flip` (`max_inflight = 1`, `DRM_MODE_PAGE_FLIP_EVENT`) with 4 dumb buffers:
/// - Commit 1 is submitted immediately; while it is in flight, `can_submit()` stays `false` so a 2nd commit is never
///   sent prematurely;
/// - Frame 2 copies into buffer 2 and parks as `ready`; Frame 3 copies into free buffer 3 WITHOUT evicting `ready`
///   mid-copy (so `xh-drm-flip` still has an immediately submittable frame if Commit 1 completes mid-copy), and only
///   replaces `ready` when Frame 3 finishes (`queue_ready(3)`);
/// - On `DRM_EVENT_FLIP_COMPLETE` for `s1`, `front` advances to 1 and `begin_submit()` pops the freshest frame (3);
/// - `EBUSY` backoff (`4 ms`) preserves `ready` and retries immediately on `BUSY_RETRY_MS` or a late flip event.
#[test]
fn kms_chain_atomic_four_buffers_single_inflight_mailbox() {
    let full = (0, 0, 1440, 3120);
    let mut c = Chain::new(4, 1440, 3120);
    c.set_max_inflight(1);
    assert_eq!(c.max_inflight, 1);

    // Frame 1 -> buf 1, submitted immediately (1 in flight).
    c.damage(full);
    let (b1, r1) = c.begin().unwrap();
    assert_eq!((b1, r1.bbox()), (1, full));
    assert!(c.queue_ready(b1));
    assert_eq!(c.begin_submit(), Some(1));
    let s1 = c.next_flip_seq();
    c.finish_submit_ok(1, s1, 10_000, None);
    assert_eq!(c.inflight_len, 1);

    // Frame 2 while Commit 1 is in flight -> buf 2, parked in `ready` (MUST NOT submit a 2nd commit while 1 is active).
    c.damage((0, 10, 1440, 20));
    let (b2, r2) = c.begin().unwrap();
    assert_eq!((b2, r2.bbox()), (2, full));
    assert!(!c.queue_ready(b2), "must not submit 2nd commit while 1st is in flight");
    assert!(!c.can_submit());
    assert_eq!(c.ready, Some(2));
    assert_eq!(c.replaced, 0);

    // Frame 3 while Commit 1 is STILL in flight -> picks free buffer 3 WITHOUT clearing `ready = Some(2)` mid-copy!
    c.damage((0, 30, 1440, 20));
    let (b3, r3) = c.begin().unwrap();
    assert_eq!((b3, r3.bbox()), (3, full));
    assert_eq!(c.ready, Some(2), "4th buffer keeps ready intact while xh-drm-copy runs");
    assert_eq!(c.replaced, 0);
    // When Frame 3 finishes copying, `queue_ready(3)` atomically swaps the mailbox to buffer 3.
    assert!(!c.queue_ready(b3));
    assert_eq!(c.ready, Some(3));
    assert_eq!(c.replaced, 1);

    // Commit 1's `DRM_EVENT_FLIP_COMPLETE` arrives -> front advances to 1, freshest frame (3) is submitted immediately.
    assert!(c.accept_flip_event(s1));
    let done1 = c.retire_up_to_seq(s1, &[s1]).expect("commit 1 retired");
    assert_eq!(done1.buf, 1);
    assert_eq!(c.front, 1);
    assert_eq!(c.inflight_len, 0);
    assert!(c.can_submit());
    assert_eq!(c.begin_submit(), Some(3));

    // Suppose submitting buf 3 hits EBUSY -> parks back in `ready`, arms 4 ms backoff, and retries on overdue/event.
    c.finish_submit_busy(3, 18_000);
    assert_eq!(c.inflight_len, 0);
    assert!(c.pending_busy);
    assert_eq!(c.ready, Some(3));
    assert_eq!(c.next_deadline_us(18_000), Some(BUSY_RETRY_MS as i64 * 1000));
    assert!(c.busy_overdue(18_000 + BUSY_RETRY_MS as i64 * 1000));
    assert!(!c.oldest_inflight_overdue(18_000 + BUSY_RETRY_MS as i64 * 1000));
    // Late flip event clears EBUSY backoff immediately.
    assert!(c.accept_flip_event(s1));
    assert_eq!(c.flip_done(), Some(3));
    assert!(!c.pending_busy);

    // Queue Commit 2 and verify `clear_inflight()` resets state cleanly (e.g. on close() / fallback).
    let s2 = c.next_flip_seq();
    c.flipped(3, s2, 20_000);
    assert_eq!(c.inflight_len, 1);
    c.clear_inflight();
    assert_eq!(c.inflight_len, 0);
}

/// Primary plane selection for `Present::Atomic` prefers the exact plane `SETCRTC` bound to `(crtc, initial_fb)`,
/// then an active `PRIMARY` plane on `crtc`, then any compatible `PRIMARY` plane, skipping overlays/other CRTCs.
#[test]
fn kms_atomic_select_primary_plane_ranking() {
    use kms::{select_primary_plane, PlaneCandidate, PLANE_TYPE_OVERLAY, PLANE_TYPE_PRIMARY};
    let mk = |plane_id, crtc_id, fb_id, possible_crtcs, plane_type, fb_prop| PlaneCandidate {
        plane_id,
        crtc_id,
        fb_id,
        possible_crtcs,
        plane_type,
        fb_prop,
        is_virtual_smart_plane: false,
        xin_id: None,
        supports_xrgb8888: true,
    };
    let planes = [
        // Overlay on CRTC 0 (bit 0) -> never selected
        mk(10, 99, 0, 0b01, Some(PLANE_TYPE_OVERLAY), Some(100)),
        // Primary plane on CRTC 1 (bit 1) -> wrong CRTC
        mk(11, 100, 77, 0b10, Some(PLANE_TYPE_PRIMARY), Some(101)),
        // Compatible unused primary plane on CRTC 0 -> rank 1
        mk(12, 0, 0, 0b11, Some(PLANE_TYPE_PRIMARY), Some(102)),
        // Active plane bound by SETCRTC to (crtc=99, fb=77) -> rank 3 (wins!)
        mk(13, 99, 77, 0b01, Some(PLANE_TYPE_PRIMARY), Some(103)),
    ];
    assert_eq!(select_primary_plane(&planes, 99, 0, 77), Some((13, 103)));
    // Without initial_fb match, active CRTC primary (rank 2) still beats unused compatible primary (rank 1).
    assert_eq!(select_primary_plane(&planes, 99, 0, 55), Some((13, 103)));
    // With only rank-1 plane remaining, selects plane 12.
    assert_eq!(select_primary_plane(&planes[..3], 99, 0, 77), Some((12, 102)));
    // Wrong crtc_idx bit -> None.
    assert_eq!(select_primary_plane(&planes, 99, 2, 77), None);

    // Pre-modeset (`initial_fb == 0`, all planes detached `crtc_id == 0`): dedicated plane (`possible_crtcs == crtc_bit`)
    // beats shared planes, and equal-specificity ties pick the lowest `plane_id` deterministically.
    let detached = [
        mk(105, 0, 0, 0b11, Some(PLANE_TYPE_PRIMARY), Some(17)),
        mk(93, 0, 0, 0b11, Some(PLANE_TYPE_PRIMARY), Some(17)),
    ];
    assert_eq!(select_primary_plane(&detached, 201, 0, 0), Some((93, 17)));
    let dedicated = [detached[0], mk(99, 0, 0, 0b01, Some(PLANE_TYPE_PRIMARY), Some(17))];
    assert_eq!(select_primary_plane(&dedicated, 201, 0, 0), Some((99, 17)));
}

/// Async unlocked KMS commit ownership (`drm_events_main` submits while `xh-drm-copy` only copies):
/// - `submitting` reserves a buffer while `Mutex<Drm>` is dropped across `kms::atomic_flip`/`PAGE_FLIP`/`SETCRTC`,
///   so `begin()` never overwrites it and 4 buffers still leave a free buffer for `xh-drm-copy` with zero waits;
/// - if a newer frame lands in `ready` while an older commit is unlocked and hits `EBUSY` (or permanent fallback),
///   `finish_submit_busy` / `finish_submit_requeue` keeps the newer `ready` frame and counts the older one as replaced.
#[test]
fn kms_chain_async_submitting_reservation_and_newer_ready_wins() {
    let full = (0, 0, 1440, 3120);
    let mut c = Chain::new(4, 1440, 3120);
    c.set_max_inflight(1);

    // Frame 1 copied -> queued as ready; `can_submit` is true immediately.
    c.damage(full);
    let (b1, _) = c.begin().unwrap();
    assert_eq!(b1, 1);
    assert!(c.queue_ready(b1));
    assert_eq!(c.begin_submit(), Some(1));
    assert_eq!(c.submitting, Some(1));
    assert!(c.is_busy(1));
    assert!(!c.can_submit());

    // While Commit 1 is unlocked (`submitting == Some(1)`), `xh-drm-copy` copies Frame 2 into buffer 2 (not 0 or 1!).
    c.damage((0, 0, 100, 100));
    let (b2, _) = c.begin().unwrap();
    assert_eq!(b2, 2);
    assert!(!c.queue_ready(b2)); // Commit 1 still submitting -> waits for flip thread
    assert_eq!(c.ready, Some(2));

    // Commit 1 finishes ok -> moves into `inflight[0]`, `submitting` clears; Frame 2 waits in `ready` (`max_inflight=1`).
    let s1 = c.next_flip_seq();
    c.finish_submit_ok(1, s1, 1_000, None);
    assert_eq!(c.submitting, None);
    assert_eq!(c.inflight_len, 1);
    assert!(!c.can_submit());

    // Commit 1 retires -> front advances to 1, Frame 2 begins submitting immediately.
    let done1 = c.retire_up_to_seq(s1, &[s1]).unwrap();
    assert_eq!(done1.buf, 1);
    assert_eq!(c.front, 1);
    assert!(c.can_submit());
    assert_eq!(c.begin_submit(), Some(2));
    assert_eq!(c.submitting, Some(2));

    // While Commit 2 is unlocked (`front=1, submitting=2`), buffer 0 is FREE (zero wait!) for Frame 3.
    c.damage((0, 200, 100, 100));
    let (b3, _) = c.begin().unwrap();
    assert_eq!(b3, 0);
    assert!(!c.queue_ready(b3));
    assert_eq!(c.ready, Some(0));

    // Commit 2 hits EBUSY while newer Frame 3 (buf 0) is already in `ready`: Frame 3 MUST win!
    c.finish_submit_busy(2, 5_000);
    assert_eq!(c.submitting, None);
    assert!(c.pending_busy);
    assert_eq!(c.inflight_len, 0);
    assert_eq!(c.ready, Some(0), "newer frame in ready must not be overwritten by older EBUSY frame");
    assert_eq!(c.replaced, 1);

    // Backoff expires -> Frame 3 starts submitting immediately.
    c.pending_busy = false;
    assert_eq!(c.begin_submit(), Some(0));
    // Permanent error step-down while no newer frame arrived restores buf 0 to `ready`.
    c.finish_submit_requeue(0);
    assert_eq!(c.submitting, None);
    assert_eq!(c.ready, Some(0));

    // Synchronous path (`Present::Atomic` with `flags = 0` or `SETCRTC`): `finish_submit_sync` advances `front` directly.
    assert_eq!(c.begin_submit(), Some(0));
    c.finish_submit_sync(0);
    assert_eq!(c.submitting, None);
    assert_eq!(c.front, 0);
}

/// Issue #109 teardown / headless quiesce: when an SHM display helper disconnects (EOF), xnuhost marks the display
/// headless and drops GPU/vCPU boost immediately; reconnecting clears headless; and `display::close()` shuts down the
/// active helper socket so `oneios-display` sees EOF immediately and outstanding direct frames are retired.
#[test]
fn helper_disconnect_and_close_quiesce_headless() {
    in_child("helper_disconnect_and_close_quiesce_headless", "shm", |dir| {
        let c = config(dir, Mode::Takeover, (DW, DH, 120), None);
        let ram_fd = dsys::memfd("test-ram", RAM_BYTES).unwrap();
        let _map = Map::new(ram_fd.as_fd(), RAM_BYTES, true).unwrap();
        init(&c).expect("display init");
        set_ram(ram_fd.as_raw_fd(), RAM_PA, RAM_BYTES as u64);
        assert!(!is_headless(), "fresh SHM display before any helper disconnect is not headless");

        // 1. Helper connects, becomes direct, then drops its socket -> headless=true + GPU_VCPU_BOOST cleared.
        let path = dir.join("display.sock");
        let fd1 = dsys::seqpacket_connect(&path).expect("helper 1 connect");
        let mut buf = [0u8; Message::BYTES];
        let _ = dsys::recv_packet(fd1.as_fd(), &mut buf, 0).expect("hello 1");
        Message::new(Kind::Panel, DW, DH, 120, PANEL_DIRECT).send(fd1.as_fd(), &[], 0).unwrap();
        assert!(wait_for(direct), "helper 1 direct");
        assert!(!is_headless());
        crate::cpu::GPU_VCPU_BOOST.store(1024, Ordering::Relaxed);
        drop(fd1);
        assert!(wait_for(is_headless), "disconnect must mark display headless");
        // The reader publishes headless before it answers pending frames and clears the boost.
        assert!(
            wait_for(|| crate::cpu::GPU_VCPU_BOOST.load(Ordering::Relaxed) == 0),
            "disconnect must clear GPU_VCPU_BOOST"
        );

        // 2. Replacement helper reconnects -> headless clears; display::close() must immediately EOF peer & retire frames.
        let fd2 = dsys::seqpacket_connect(&path).expect("helper 2 connect");
        let _ = dsys::recv_packet(fd2.as_fd(), &mut buf, 0).expect("hello 2");
        Message::new(Kind::Panel, DW, DH, 120, PANEL_DIRECT).send(fd2.as_fd(), &[], 0).unwrap();
        assert!(wait_for(|| direct() && !is_headless()), "reconnected helper clears headless");

        let done: Done = std::sync::Arc::new(|seq| {
            ANSWERED_SEQ.store(seq, Ordering::SeqCst);
            ANSWERED.fetch_add(1, Ordering::SeqCst);
        });
        let segs = Arc::new(vec![Entry::new(RAM_PA, 0x3000)]);
        assert!(post(&segs, 0, DSTRIDE, DW, DH, [0, 0, DW, DH], 42, &done));
        close();
        assert!(is_headless(), "display::close() marks headless");
        assert_eq!(ANSWERED_SEQ.load(Ordering::SeqCst), 42, "display::close() must retire outstanding frames");

        // Drain any already-queued packets (options/memory/flush/frame) and verify peer gets EOF immediately.
        let mut saw_eof = false;
        for _ in 0..16 {
            let revents = dsys::poll_one(fd2.as_fd(), libc::POLLIN, 500, false).unwrap();
            assert_ne!(revents, 0, "helper socket must wake immediately on display::close()");
            match dsys::recv_packet(fd2.as_fd(), &mut buf, libc::MSG_DONTWAIT) {
                Ok(r) if r.length == 0 => {
                    saw_eof = true;
                    break;
                }
                Ok(_) => continue,
                Err(_) => {
                    saw_eof = true;
                    break;
                }
            }
        }
        assert!(saw_eof, "display::close() must send EOF on the active helper socket");
    });
}

fn make_mode(w: u16, h: u16, hz: u32, name: &str) -> kms::ModeInfo {
    let mut m = kms::ModeInfo { hdisplay: w, vdisplay: h, vrefresh: hz, ..Default::default() };
    let bytes = name.as_bytes();
    let n = bytes.len().min(m.name.len());
    m.name[..n].copy_from_slice(&bytes[..n]);
    m
}

/// Atomic initial modeset (`DRM_IOCTL_MODE_ATOMIC | DRM_MODE_ATOMIC_ALLOW_MODESET`): verifies single-plane and
/// Qualcomm dual-SSPP `LM_SPLIT` (`0..720` + `720..1440`) property array layouts, `without_split` fallback, 2- and
/// 3-object flip arrays, capability blob parsers, partner SSPP selection, and `ModeInfo::name` formatting.
#[test]
fn kms_atomic_modeset_arrays_and_mode_name() {
    use kms::{
        build_flip_arrays, build_modeset_arrays, caps_has_src_split, caps_is_virtual_smart_plane, caps_xin_id,
        mode_name, select_split_partners, AtomicFenceKind, AtomicModesetProps, AtomicTarget, PlaneCandidate,
        PlaneProps, PLANE_TYPE_OVERLAY, PLANE_TYPE_PRIMARY,
    };
    let plane_93 = PlaneProps {
        plane: 93,
        fb_id: 17,
        crtc_id: 20,
        src_x: 9,
        src_y: 10,
        src_w: 11,
        src_h: 12,
        crtc_x: 13,
        crtc_y: 14,
        crtc_w: 15,
        crtc_h: 16,
        zpos: Some(41),
        alpha: Some((42, 255)),
        blend_op: Some((43, 1)),
        multirect_mode: Some((44, 0)),
        rotation: Some((45, 1)),
    };
    let plane_94 = PlaneProps { plane: 94, fb_id: 117, ..plane_93 };
    let mut props = AtomicModesetProps {
        conn_crtc_id: 20,
        conn_frame_trigger: None,
        crtc_active: 22,
        crtc_mode_id: 23,
        target: AtomicTarget {
            plane: 93,
            fb_prop: 17,
            split_plane: None,
            fence: AtomicFenceKind::ConnRetireFence { connector: 68, prop: 75 },
        },
        left: plane_93,
        right: None,
        split_zpos: None,
    };
    let arr = build_modeset_arrays(68, 201, &props, 555, 77, 1440, 3120, (1440, 3120));
    assert_eq!(arr.objs, vec![68, 201, 93]);
    assert_eq!(arr.count_props, vec![1, 2, 10]);
    assert_eq!(arr.count_props.iter().sum::<u32>() as usize, arr.props.len());
    assert_eq!(arr.props, vec![20, 22, 23, 17, 20, 9, 10, 11, 12, 13, 14, 15, 16]);
    assert_eq!(arr.values, vec![201, 1, 555, 77, 201, 0, 0, 1440u64 << 16, 3120u64 << 16, 0, 0, 1440, 3120]);

    // With Qualcomm `frame_trigger_mode = default (0)` normalized on connector 68 (e.g. from stale posted_start 2):
    props.conn_frame_trigger = Some((74, 2, 0));
    let arr_ft = build_modeset_arrays(68, 201, &props, 555, 77, 1440, 3120, (1440, 3120));
    assert_eq!(arr_ft.objs, vec![68, 201, 93]);
    assert_eq!(arr_ft.count_props, vec![2, 2, 10]);
    assert_eq!(arr_ft.props[..4], [20, 74, 22, 23]);
    assert_eq!(arr_ft.values[..4], [201, 0, 1, 555]);

    // Qualcomm connector `RETIRE_FENCE` single-plane flip arrays (pipelined max_inflight = 2):
    assert_eq!(props.target.max_inflight(), 2);
    assert!(props.target.uses_fence());
    let flip = build_flip_arrays(props.target, 88, 0x1234_5678);
    assert_eq!(flip.len, 2);
    assert_eq!(&flip.objs[..flip.len], &[93, 68]);
    assert_eq!(&flip.count_props[..flip.len], &[1, 1]);
    assert_eq!(&flip.props[..flip.len], &[17, 75]);
    assert_eq!(&flip.values[..flip.len], &[88, 0x1234_5678]);

    // Dual-SSPP `LM_SPLIT` modeset (Left 0..720 on plane 93 + Right 720..1440 on plane 94, same fb 77):
    let mut split_props = props;
    split_props.right = Some(plane_94);
    split_props.split_zpos = Some((0, 0));
    split_props.target.split_plane = Some((94, 117));
    let arr_split = build_modeset_arrays(68, 201, &split_props, 555, 77, 1440, 3120, (1440, 3120));
    assert_eq!(arr_split.objs, vec![68, 201, 93, 94]);
    assert_eq!(arr_split.count_props, vec![2, 2, 15, 15]);
    assert_eq!(arr_split.count_props.iter().sum::<u32>() as usize, arr_split.props.len());
    // Left plane slice (props[4..19]): SRC_X=0, SRC_W=720<<16, CRTC_X=0, CRTC_W=720, zpos=0, alpha=255, blend_op=1, multirect=0, rot=1
    assert_eq!(
        &arr_split.values[4..19],
        &[77, 201, 0, 0, 720u64 << 16, 3120u64 << 16, 0, 0, 720, 3120, 0, 255, 1, 0, 1]
    );
    // Right plane slice (props[19..34]): SRC_X=720<<16, SRC_W=720<<16, CRTC_X=720, CRTC_W=720, zpos=0, alpha=255, blend_op=1, multirect=0, rot=1
    assert_eq!(
        &arr_split.values[19..34],
        &[77, 201, 720u64 << 16, 0, 720u64 << 16, 3120u64 << 16, 720, 0, 720, 3120, 0, 255, 1, 0, 1]
    );
    let scaled_split = build_modeset_arrays(68, 201, &split_props, 555, 77, 1080, 2340, (720, 1560));
    assert_eq!(&scaled_split.values[6..14], &[180 << 16, 390 << 16, 360 << 16, 1560 << 16, 0, 0, 540, 2340]);
    assert_eq!(&scaled_split.values[21..29], &[540 << 16, 390 << 16, 360 << 16, 1560 << 16, 540, 0, 540, 2340]);
    // Dual-SSPP per-frame flip atomically updates BOTH planes' FB_ID + connector RETIRE_FENCE:
    let flip_split = build_flip_arrays(split_props.target, 88, 0x1234_5678);
    assert_eq!(flip_split.len, 3);
    assert_eq!(&flip_split.objs[..flip_split.len], &[93, 94, 68]);
    assert_eq!(&flip_split.count_props[..flip_split.len], &[1, 1, 1]);
    assert_eq!(&flip_split.props[..flip_split.len], &[17, 117, 75]);
    assert_eq!(&flip_split.values[..flip_split.len], &[88, 88, 0x1234_5678]);

    // `without_split` cleanly restores single-plane primary state:
    let fallback = split_props.without_split(plane_93);
    assert!(fallback.right.is_none());
    assert!(fallback.split_zpos.is_none());
    assert!(fallback.target.split_plane.is_none());
    assert_eq!(fallback.target.plane, 93);

    // `DRM_MODE_PROP_BITMASK` is `1 << 5` (`0x20`, e.g. `rotation` where `rotate-0` has bit index 0 -> mask `1`),
    // NOT `1 << 4` (`0x10` = `DRM_MODE_PROP_BLOB`). Ordinary enums (`0x08`, e.g. `blend_op` / `frame_trigger_mode`)
    // pass their raw enum value unchanged.
    assert_eq!(kms::PROP_BITMASK, 0x20);
    assert_eq!(kms::prop_enum_value(0x20, 0), Some(1)); // rotation "rotate-0" -> DRM_MODE_ROTATE_0 (1)
    assert_eq!(kms::prop_enum_value(0x20, 2), Some(4)); // rotation "rotate-180" -> 1 << 2
    assert_eq!(kms::prop_enum_value(0x08, 0), Some(0)); // enum "none" / "not_defined" -> 0
    assert_eq!(kms::prop_enum_value(0x08, 2), Some(2)); // enum "posted_start" -> 2
    assert_eq!(kms::prop_enum_value(0x10, 0), Some(0)); // PROP_BLOB (0x10) must NOT be treated as bitmask

    // Qualcomm `capabilities` blob parsers:
    let crtc_caps = "max_linewidth=2560\nhas_src_split=1\nsmart_dma_rev=smart_dma_v2p5\n\0";
    assert!(caps_has_src_split(crtc_caps));
    assert!(!caps_has_src_split("max_linewidth=2560\nhas_src_split=0\n"));
    assert!(!caps_has_src_split("max_linewidth=2560\n"));
    assert!(!caps_is_virtual_smart_plane("max_linewidth=5120\nxin_id=4\n"));
    assert!(caps_is_virtual_smart_plane("primary_smart_plane_id=93\nxin_id=4\n"));
    assert_eq!(caps_xin_id("max_linewidth=5120\nxin_id=4\n"), Some(4));

    // Dual-SSPP partner plane selection: skips virtual SmartDMA slaves, same xin_id, cursor, wrong CRTC, non-XRGB8888;
    // prefers unused physical OVERLAY over other CRTC's unused PRIMARY.
    let split_cands = [
        // Primary itself
        PlaneCandidate {
            plane_id: 93,
            crtc_id: 201,
            fb_id: 77,
            possible_crtcs: 0b11,
            plane_type: Some(PLANE_TYPE_PRIMARY),
            fb_prop: Some(17),
            is_virtual_smart_plane: false,
            xin_id: Some(0),
            supports_xrgb8888: true,
        },
        // SmartDMA virtual slave of plane 93 -> MUST skip!
        PlaneCandidate {
            plane_id: 94,
            crtc_id: 0,
            fb_id: 0,
            possible_crtcs: 0b11,
            plane_type: Some(PLANE_TYPE_OVERLAY),
            fb_prop: Some(17),
            is_virtual_smart_plane: true,
            xin_id: Some(0),
            supports_xrgb8888: true,
        },
        // Same xin_id as primary -> MUST skip!
        PlaneCandidate {
            plane_id: 95,
            crtc_id: 0,
            fb_id: 0,
            possible_crtcs: 0b11,
            plane_type: Some(PLANE_TYPE_OVERLAY),
            fb_prop: Some(17),
            is_virtual_smart_plane: false,
            xin_id: Some(0),
            supports_xrgb8888: true,
        },
        // Bound to another CRTC (202) -> MUST skip!
        PlaneCandidate {
            plane_id: 96,
            crtc_id: 202,
            fb_id: 88,
            possible_crtcs: 0b11,
            plane_type: Some(PLANE_TYPE_OVERLAY),
            fb_prop: Some(17),
            is_virtual_smart_plane: false,
            xin_id: Some(1),
            supports_xrgb8888: true,
        },
        // Cursor plane (type 2) -> MUST skip!
        PlaneCandidate {
            plane_id: 97,
            crtc_id: 0,
            fb_id: 0,
            possible_crtcs: 0b11,
            plane_type: Some(2),
            fb_prop: Some(17),
            is_virtual_smart_plane: false,
            xin_id: Some(2),
            supports_xrgb8888: true,
        },
        // Missing XRGB8888 -> MUST skip!
        PlaneCandidate {
            plane_id: 98,
            crtc_id: 0,
            fb_id: 0,
            possible_crtcs: 0b11,
            plane_type: Some(PLANE_TYPE_OVERLAY),
            fb_prop: Some(17),
            is_virtual_smart_plane: false,
            xin_id: Some(3),
            supports_xrgb8888: false,
        },
        // Unused PRIMARY of another CRTC -> valid fallback (#2)
        PlaneCandidate {
            plane_id: 99,
            crtc_id: 0,
            fb_id: 0,
            possible_crtcs: 0b11,
            plane_type: Some(PLANE_TYPE_PRIMARY),
            fb_prop: Some(17),
            is_virtual_smart_plane: false,
            xin_id: Some(4),
            supports_xrgb8888: true,
        },
        // Unused independent physical OVERLAY -> preferred (#1!)
        PlaneCandidate {
            plane_id: 100,
            crtc_id: 0,
            fb_id: 0,
            possible_crtcs: 0b11,
            plane_type: Some(PLANE_TYPE_OVERLAY),
            fb_prop: Some(17),
            is_virtual_smart_plane: false,
            xin_id: Some(5),
            supports_xrgb8888: true,
        },
    ];
    assert_eq!(select_split_partners(&split_cands, 93, Some(0), 201, 0), vec![100, 99]);

    // Qualcomm CRTC `output_fence` (preferred release fence, signals at `ctl_done_irq`) beats `RETIRE_FENCE`
    // (`wr_ptr_irq`), which beats standard `OUT_FENCE_PTR`, which beats `PAGE_FLIP_EVENT`.
    let conn_retire = vec![(53u32, u64::MAX, "RETIRE_FENCE".to_owned())];
    let crtc_all = vec![(19u32, 0u64, "OUT_FENCE_PTR".to_owned()), (203u32, u64::MAX, "output_fence".to_owned())];
    assert_eq!(
        kms::pick_atomic_fence(68, &conn_retire, 201, &crtc_all, 22),
        AtomicFenceKind::CrtcSdeOutputFence { crtc: 201, prop: 203 }
    );
    assert_eq!(
        kms::pick_atomic_fence(68, &conn_retire, 201, &crtc_all[..1], 22),
        AtomicFenceKind::ConnRetireFence { connector: 68, prop: 53 }
    );
    assert_eq!(
        kms::pick_atomic_fence(68, &[], 201, &crtc_all[..1], 22),
        AtomicFenceKind::CrtcOutFence { crtc: 201, prop: 19 }
    );
    assert_eq!(
        kms::pick_atomic_fence(68, &[], 201, &[], 22),
        AtomicFenceKind::PageFlipEvent { crtc: 201, active_prop: 22 }
    );
    let sde_out_target = AtomicTarget {
        plane: 93,
        fb_prop: 17,
        split_plane: Some((144, 17)),
        fence: AtomicFenceKind::CrtcSdeOutputFence { crtc: 201, prop: 203 },
    };
    assert_eq!(sde_out_target.max_inflight(), 2);
    assert!(sde_out_target.uses_fence());
    let flip_sde_out = build_flip_arrays(sde_out_target, 88, 0xfeed_face);
    assert_eq!(flip_sde_out.len, 3);
    assert_eq!(&flip_sde_out.objs[..3], &[93, 144, 201]);
    assert_eq!(&flip_sde_out.props[..3], &[17, 17, 203]);
    assert_eq!(&flip_sde_out.values[..3], &[88, 88, 0xfeed_face]);

    // Standard DRM CRTC `OUT_FENCE_PTR` and `PAGE_FLIP_EVENT` fallbacks (max_inflight = 1):
    let out_target = AtomicTarget {
        plane: 93,
        fb_prop: 17,
        split_plane: None,
        fence: AtomicFenceKind::CrtcOutFence { crtc: 201, prop: 24 },
    };
    assert_eq!(out_target.max_inflight(), 1);
    assert!(out_target.uses_fence());
    let flip_out = build_flip_arrays(out_target, 88, 0xdead_beef);
    assert_eq!(flip_out.len, 2);
    assert_eq!(&flip_out.objs[..flip_out.len], &[93, 201]);
    assert_eq!(&flip_out.props[..flip_out.len], &[17, 24]);
    assert_eq!(&flip_out.values[..flip_out.len], &[88, 0xdead_beef]);

    let ev_target = AtomicTarget {
        plane: 93,
        fb_prop: 17,
        split_plane: None,
        fence: AtomicFenceKind::PageFlipEvent { crtc: 201, active_prop: 22 },
    };
    assert_eq!(ev_target.max_inflight(), 1);
    assert!(!ev_target.uses_fence());
    let flip_ev = build_flip_arrays(ev_target, 88, 0);
    assert_eq!(flip_ev.len, 2);
    assert_eq!(&flip_ev.objs[..flip_ev.len], &[93, 201]);
    assert_eq!(&flip_ev.props[..flip_ev.len], &[17, 22]);
    assert_eq!(&flip_ev.values[..flip_ev.len], &[88, 1]);

    let m = make_mode(1440, 3120, 120, "1440x3120x120xcmdHS");
    assert_eq!(mode_name(&m), "1440x3120x120xcmdHS");
    let empty = kms::ModeInfo::default();
    assert_eq!(mode_name(&empty), "");
    let full = make_mode(1440, 3120, 120, "0123456789abcdef0123456789abcdef");
    assert_eq!(mode_name(&full), "0123456789abcdef0123456789abcdef");
}

/// Samsung LTPO `msm_drm` modeset bounce guard: verifies `pick_bounce_mode` selects a same-resolution alternate
/// refresh mode (avoiding both target and stuck VRR rate when possible, never picking a different resolution) and
/// `panel_vrr::needs_modeset_bounce` / `read_vrr_hz_at` trigger only when VRR is strictly below the target Hz.
#[test]
fn kms_pick_bounce_mode_and_vrr_bounce_trigger() {
    use kms::{mode_name, pick_bounce_mode, pick_mode};
    let s24u_modes = [
        make_mode(1440, 3120, 120, "1440x3120x120xcmdHS"),
        make_mode(1440, 3120, 80, "1440x3120x80xcmdHS"),
        make_mode(1440, 3120, 60, "1440x3120x60xcmdHS"),
        make_mode(1440, 3120, 30, "1440x3120x30xcmdHS"),
        make_mode(1080, 2340, 120, "1080x2340x120xcmdHS"),
    ];
    let target = pick_mode(&s24u_modes).expect("pick 1440x3120@120");
    assert_eq!(mode_name(&target), "1440x3120x120xcmdHS");

    // Stuck at 30 Hz -> picks 80 Hz (same res, != 120, != 30, highest).
    let b1 = pick_bounce_mode(&s24u_modes, &target, Some(30)).expect("bounce mode");
    assert_eq!(mode_name(&b1), "1440x3120x80xcmdHS");

    // Stuck at 80 Hz -> avoids 80 Hz and picks 60 Hz.
    let b2 = pick_bounce_mode(&s24u_modes, &target, Some(80)).expect("bounce mode");
    assert_eq!(mode_name(&b2), "1440x3120x60xcmdHS");

    // 2-rate panel [120, 60] stuck at 60 Hz -> still bounces via 60 Hz.
    let two_rate = [s24u_modes[0], s24u_modes[2]];
    let b3 = pick_bounce_mode(&two_rate, &target, Some(60)).expect("2-rate fallback bounce");
    assert_eq!(mode_name(&b3), "1440x3120x60xcmdHS");

    // Different-resolution modes are never picked (would mismatch fb dimensions).
    let diff_res = [s24u_modes[0], s24u_modes[4]];
    assert!(pick_bounce_mode(&diff_res, &target, Some(30)).is_none());

    // VRR bounce trigger checks.
    assert!(panel_vrr::needs_modeset_bounce(Some(30), 120));
    assert!(panel_vrr::needs_modeset_bounce(Some(60), 120));
    assert!(!panel_vrr::needs_modeset_bounce(Some(120), 120));
    assert!(!panel_vrr::needs_modeset_bounce(None, 120));

    // Sysfs `read_vrr_hz_at` with temporary directory.
    let dir = std::env::temp_dir().join(format!("oneios-vrr-bounce-test-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    assert_eq!(panel_vrr::read_vrr_hz_at(&dir), None);
    std::fs::write(dir.join("vrr"), "30 1\n").unwrap();
    assert_eq!(panel_vrr::read_vrr_hz_at(&dir), Some(30));
    std::fs::write(dir.join("vrr"), "120 1\n").unwrap();
    assert_eq!(panel_vrr::read_vrr_hz_at(&dir), Some(120));
    let _ = std::fs::remove_dir_all(&dir);
}

/// Queued frames are not presentation evidence (SM8850 qualification). A session that queues 600 buffers but gets no
/// driver completion has 600 queued and 0 completed; only a signalled fence or the flip event retires a completion,
/// and an overdue retirement is not one.
#[test]
fn queued_frames_do_not_become_completed_frames() {
    let full = (0, 0, 64, 64);
    let mut c = Chain::new(3, 64, 64);
    for _ in 0..600 {
        c.damage(full);
        let (b, _) = c.begin().expect("a free buffer");
        assert_eq!(c.written(b), Some(b));
        c.queue_ready(b);
    }
    assert_eq!(c.queued, 600);
    assert_eq!(c.committed, 0);
    assert_eq!(c.completed, 0);

    // One successful commit is counted as committed, not completed until the driver confirms it.
    c.damage(full);
    let (b, _) = c.begin().expect("a free buffer");
    assert_eq!(c.written(b), Some(b));
    c.queue_ready(b);
    let b = c.begin_submit().expect("the mailbox is submittable");
    let seq = c.next_flip_seq();
    c.finish_submit_ok(b, seq, 0, None);
    assert_eq!(c.committed, 1);
    assert_eq!(c.completed, 0);
    assert!(c.retire_oldest_confirmed().is_some());
    assert_eq!(c.completed, 1);

    // An overdue commit remains outstanding and does not count as a completion.
    c.damage(full);
    let b = c.begin().expect("a free buffer").0;
    let _ = c.written(b);
    let seq = c.next_flip_seq();
    c.flipped_commit(b, seq, 0, None);
    assert_eq!(c.note_late(i64::from(FLIP_WAIT_MS) * 1000), 1);
    assert!(c.is_busy(b));
    assert_eq!(c.completed, 1);

    // An event for another sequence is stale, even when newer.
    assert!(!c.accept_flip_event(seq - 1));
    assert!(!c.accept_flip_event(seq + 1));
}

#[test]
fn kms_timeout_keeps_both_buffers_owned_until_actual_completion() {
    let mut c = Chain::new(2, 64, 64);
    c.flipped_commit(1, 1, 0, None);
    let late_at = i64::from(FLIP_WAIT_MS) * 1000;
    let lost_at = i64::from(FLIP_LOST_MS) * 1000;
    assert_eq!(c.note_late(late_at), 1);
    assert_eq!(c.note_late(late_at + 1), 0);
    assert_eq!(c.next_deadline_us(late_at), Some(lost_at - late_at));
    assert!(c.begin().is_none());
    assert!(!c.completion_lost(lost_at - 1));
    assert!(c.completion_lost(lost_at));
    assert!(c.begin().is_none());
    assert_eq!(c.front, 0);
    assert!(c.accept_flip_event(1));
    assert_eq!(c.retire_oldest_confirmed().unwrap().buf, 1);
    assert_eq!(c.begin().unwrap().0, 0);
    assert_eq!(c.completed, 1);
}

#[test]
fn kms_fence_completion_requires_successful_sync_file_status() {
    for (statuses, expected) in [
        (&[Ok(1)][..], true),
        (&[Ok(0)][..], false),
        (&[Ok(-libc::ECANCELED)][..], false),
        (&[Err(libc::EIO)][..], false),
        (&[Err(libc::EINTR), Ok(1)][..], true),
        (&[Err(libc::EINTR), Err(libc::EIO)][..], false),
    ] {
        let mut results = statuses.iter().copied();
        assert_eq!(
            kms::fence_completed_by(|| results
                .next()
                .expect("unexpected retry")
                .map_err(std::io::Error::from_raw_os_error)),
            expected,
            "{statuses:?}",
        );
        assert!(results.next().is_none(), "missed retry: {statuses:?}");
    }
}

#[test]
fn readable_non_sync_file_cannot_confirm_a_kms_fence() {
    let readable = dsys::memfd("not-a-kms-fence", 1).unwrap();
    assert!(!kms::fence_completed(readable.as_raw_fd()));
}

#[test]
fn fence_error_cannot_free_a_buffer_but_later_confirmed_commit_can() {
    let mut c = Chain::new(3, 64, 64);
    c.set_max_inflight(2);
    c.flipped_commit(1, 1, 0, None);
    assert!(c.retire_up_to_seq(1, &[]).is_none());
    assert!(c.retire_up_to_seq(3, &[3]).is_none());
    assert_eq!(c.front, 0);
    assert!(c.is_busy(1));
    assert_eq!(c.completed, 0);
    c.flipped_commit(2, 2, 1, None);
    assert!(c.begin().is_none());
    assert_eq!(c.retire_up_to_seq(2, &[2]).unwrap().buf, 1);
    assert_eq!(c.completed, 0);
    assert_eq!(c.retire_up_to_seq(2, &[2]).unwrap().buf, 2);
    assert_eq!(c.completed, 1);
    assert_eq!(c.begin().unwrap().0, 0);
}

#[test]
fn atomic_fallback_waits_for_prior_commit_then_legacy_busy_keeps_ownership() {
    let mut c = Chain::new(3, 64, 64);
    c.set_max_inflight(2);
    c.flipped_commit(1, 1, 0, None);
    let back = c.begin().unwrap().0;
    assert_eq!(back, 2);
    assert!(c.queue_ready(back));
    assert_eq!(c.begin_submit(), Some(back));
    c.finish_submit_atomic_failed(back);
    assert!(!c.take_atomic_fallback());
    assert!(!c.can_submit());
    assert!(c.is_busy(0) && c.is_busy(1));
    assert!(c.retire_up_to_seq(1, &[1]).is_some());
    assert!(c.take_atomic_fallback());
    assert_eq!(c.front, 1);
    assert_eq!(c.begin_submit(), Some(back));
    c.finish_submit_busy(back, 12_000);
    assert!(!c.can_submit());
    assert_eq!(c.ready, Some(back));
    assert!(c.is_busy(1));
    assert!(!c.take_atomic_fallback());
    assert!(c.busy_overdue(12_000 + i64::from(BUSY_RETRY_MS) * 1000));
}

#[test]
fn unknown_helper_geometry_defers_to_the_host_without_losing_direct_frames() {
    let mut report = [0u8; config::PANEL_REPORT_SIZE];
    report[..4].copy_from_slice(b"XHDP");
    report[16..20].copy_from_slice(&PANEL_DIRECT.to_le_bytes());
    assert_eq!(helper_panel_packet(&report), Some((None, PANEL_DIRECT)));
    report[4..8].copy_from_slice(&1260u32.to_le_bytes());
    report[8..12].copy_from_slice(&2800u32.to_le_bytes());
    report[12..16].copy_from_slice(&90u32.to_le_bytes());
    let (panel, flags) = helper_panel_packet(&report).unwrap();
    let p = panel.unwrap();
    assert_eq!((p.width, p.height, p.hz, flags), (1260, 2800, 90, PANEL_DIRECT));
    report[0] = b'B';
    assert!(helper_panel_packet(&report).is_none());
}

#[test]
fn drm_copy_stage_timings_separate_queue_wait_from_pixel_work() {
    let mut stages = super::DrmCopyStages::default();
    stages.dequeued(10, 30); // superseded after dequeue: mailbox timing only
    stages.dequeued(40, 50);
    stages.prepared(40, 50, 95, 175, 185);
    assert_eq!((stages.mailbox.n, stages.mailbox.max_ns), (2, 20_000));
    assert_eq!((stages.before_copy.n, stages.before_copy.max_ns), (1, 45_000));
    assert_eq!((stages.pixel_copy.n, stages.pixel_copy.max_ns), (1, 80_000));
    assert_eq!((stages.post_to_prepare.n, stages.post_to_prepare.max_ns), (1, 145_000));
}

#[test]
fn drm_copy_packed_bgrx_spans_only_the_clipped_rows() {
    const STRIDE: usize = 16;
    let mut src = [0u8; 4 * STRIDE];
    for (i, b) in src.iter_mut().enumerate() {
        *b = i as u8;
    }
    let mut dst = [0xff; 4 * STRIDE];
    // SAFETY: backing arrays live until after the copy and do not alias.
    let (s, d) = unsafe {
        (
            Frame::new(NonNull::new(src.as_mut_ptr()).unwrap(), src.len(), 4, 4, 16, pixels::BGRX8),
            Frame::new(NonNull::new(dst.as_mut_ptr()).unwrap(), dst.len(), 4, 4, 16, pixels::BGRX8),
        )
    };
    assert!(copy_frame(&s, &d, (0, 2, 8, 5))); // both width and height clamp to the native view
    assert_eq!(&dst[..2 * STRIDE], &[0xff; 2 * STRIDE]);
    assert_eq!(&dst[2 * STRIDE..], &src[2 * STRIDE..]);
}

#[test]
fn drm_copy_centers_1080x2340_guest_on_1440x3120_panel() {
    const PANEL_W: u32 = 1440;
    const PANEL_H: u32 = 3120;
    const GUEST_W: u32 = 1080;
    const GUEST_H: u32 = 2340;
    const PANEL_STRIDE: u32 = PANEL_W * 4;
    const PANEL_FILL: u8 = 0xa5;
    const GUEST_FILL: u8 = 0x3c;

    let mut panel = vec![PANEL_FILL; (PANEL_STRIDE * PANEL_H) as usize];
    let mut guest_pixels = vec![GUEST_FILL; (GUEST_W * GUEST_H * 4) as usize];
    // SAFETY: the guest backing buffer remains allocated for the lifetime of its non-owning Frame view.
    let guest = unsafe {
        Frame::new(
            NonNull::new(guest_pixels.as_mut_ptr()).unwrap(),
            guest_pixels.len(),
            GUEST_W,
            GUEST_H,
            GUEST_W * 4,
            pixels::BGRX8,
        )
    };
    let drm = Drm {
        fd: dsys::memfd("test-drm-view", 1).unwrap(),
        crtc: 0,
        connector: 0,
        mode: kms::ModeInfo { hdisplay: PANEL_W as u16, vdisplay: PANEL_H as u16, ..Default::default() },
        bufs: vec![DrmBuf { fb: 1, map: panel.as_mut_ptr(), handle: 0, len: panel.len() as u64 }],
        chain: Chain::new(1, PANEL_W, PANEL_H),
        // Model the legacy fallback specifically: SETCRTC scans out a panel-sized buffer, while the guest copy stays
        // at 1080x2340 and must be centered inside that buffer.
        present: Present::SetCrtc,
        atomic: None,
        w: PANEL_W,
        h: PANEL_H,
        stride: PANEL_STRIDE,
        panel_vrr: None,
        closed: false,
        late: 0,
        flipped_later: 0,
        waited: 0,
        commit_hist: crate::perf::Hist::default(),
        flip_hist: crate::perf::Hist::default(),
        interval_hist: crate::perf::Hist::default(),
        last_retire_us: 0,
        last_note_us: 0,
        damage_epoch: 0,
    };
    let panel_view = drm.view(&guest, 0).expect("the guest frame fits the panel");

    let (offset_x, offset_y) = drm_center_offset(PANEL_W, PANEL_H, GUEST_W, GUEST_H);
    assert_eq!((offset_x, offset_y), (180, 390));
    let clip = drm_dirty_clip(PANEL_W, PANEL_H, GUEST_W, GUEST_H, (0, 0, GUEST_W, GUEST_H));
    assert_eq!((clip.x1, clip.y1, clip.x2, clip.y2), (180, 390, 1260, 2730));
    assert!(copy_frame(&guest, &panel_view, (0, 0, GUEST_W, GUEST_H)));

    let pixel = |x: u32, y: u32| {
        let start = (y as usize * PANEL_STRIDE as usize) + x as usize * 4;
        &panel[start..start + 4]
    };
    assert_eq!(pixel(0, 0), &[PANEL_FILL; 4], "copy must not start at the panel's top-left corner");
    assert_eq!(pixel(offset_x, offset_y), &[GUEST_FILL; 4], "guest's top-left pixel must be centered");
    assert_eq!(
        pixel(offset_x + GUEST_W - 1, offset_y + GUEST_H - 1),
        &[GUEST_FILL; 4],
        "guest's bottom-right pixel must reach the opposite centered edge"
    );
    assert_eq!(pixel(PANEL_W - 1, PANEL_H - 1), &[PANEL_FILL; 4], "unused panel border remains untouched");
}

#[test]
fn drm_src_leaves_default_and_mismatched_geometry_alone() {
    let panel = (1080, 2340);
    assert_eq!(drm_src(false, (720, 1560), panel), panel);
    assert_eq!(drm_src(true, (720, 1560), panel), (720, 1560));
    assert_eq!(drm_src(true, panel, panel), panel);
    assert_eq!(drm_src(true, (720, 1280), panel), panel);
    assert_eq!(drm_src(true, (1440, 3120), panel), panel);
    assert_eq!(drm_src(true, (0, 0), panel), panel);
}

#[test]
fn drm_blit_requires_a_complete_native_linear_frame() {
    let native = (1440, 3120);
    let pitch = 5888;
    let offset = 4096;
    let end = offset + (native.1 - 1) * pitch + native.0 * 4;
    assert_eq!(
        drm_blit_layout(native, native, offset.into(), pitch, [4096, end - 4096]),
        Some((offset, u64::from(end)))
    );
    assert_eq!(drm_blit_layout(native, native, offset.into(), pitch, [end - 1]), None);
    assert_eq!(drm_blit_layout(native, (1080, 2340), 0, pitch, [end]), None);
    assert_eq!(drm_blit_layout(native, native, 1, pitch, [end]), None);
    assert_eq!(drm_blit_layout(native, native, 0, 5756, [end]), None);
    assert_eq!(drm_blit_layout(native, native, 1u64 << 32, pitch, [end]), None);
    assert_eq!(drm_blit_layout(native, native, 0, pitch, [65 << 20]), None);
}

#[test]
fn drm_cpu_fit_downscales_all_rows_without_touching_padding() {
    let mut dst = [0xa5; 32];
    // SAFETY: `dst` remains live and this test is the only writer.
    let frame = unsafe { Frame::new(NonNull::new(dst.as_mut_ptr()).unwrap(), dst.len(), 3, 2, 16, pixels::BGRX8) };
    let mut read_rows = Vec::new();
    assert!(fit_bgrx((6, 4), &frame, &mut FitScratch::default(), |y, row| {
        read_rows.push(y);
        for (x, pixel) in row.as_chunks_mut::<4>().0.iter_mut().enumerate() {
            *pixel = [x as u8, y as u8, 7, 9];
        }
        true
    }));
    assert_eq!(read_rows, [0, 2]);
    assert_eq!(&dst[..16], &[0, 0, 7, 9, 2, 0, 7, 9, 4, 0, 7, 9, 0xa5, 0xa5, 0xa5, 0xa5]);
    assert_eq!(&dst[16..], &[0, 2, 7, 9, 2, 2, 7, 9, 4, 2, 7, 9, 0xa5, 0xa5, 0xa5, 0xa5]);
}

#[test]
fn drm_cpu_fit_clears_letterbox_and_rejects_short_slots() {
    let mut dst = [0xa5; 72];
    let mut make = |len| {
        // SAFETY: the test owns the live backing bytes until their last use.
        unsafe { Frame::new(NonNull::new(dst.as_mut_ptr()).unwrap(), len, 4, 4, 18, pixels::BGRX8) }
    };
    assert!(!fit_bgrx((8, 4), &make(69), &mut FitScratch::default(), |_, _| panic!("do not read source")));
    assert!(fit_bgrx((8, 4), &make(72), &mut FitScratch::default(), |_, row| {
        row.fill(0xff);
        true
    }));
    for y in 0..4 {
        let r = &dst[y * 18..(y + 1) * 18];
        assert_eq!(&r[..16], &[if y == 0 || y == 3 { 0 } else { 0xff }; 16]);
        assert_eq!(&r[16..], &[0xa5; 2]);
    }
}

#[test]
fn drm_cpu_fit_keeps_unmodified_pixels_after_partial_shadow_update() {
    let mut shadow = [0u8; 6 * 4 * 4];
    let mut first = [0u8; 3 * 2 * 4];
    let mut next = [0u8; 3 * 2 * 4];
    for (i, pixel) in shadow.as_chunks_mut::<4>().0.iter_mut().enumerate() {
        *pixel = [i as u8, 0x75, 0x9b, 0xff];
    }
    // SAFETY: these arrays remain live; the synthetic guest and fitted writer are serialized.
    let source =
        unsafe { Frame::new(NonNull::new(shadow.as_mut_ptr()).unwrap(), shadow.len(), 6, 4, 24, pixels::BGRX8) };
    // SAFETY: each output has a separate, live buffer owned only by this test.
    let before = unsafe { Frame::new(NonNull::new(first.as_mut_ptr()).unwrap(), first.len(), 3, 2, 12, pixels::BGRX8) };
    // SAFETY: each output has a separate, live buffer owned only by this test.
    let after = unsafe { Frame::new(NonNull::new(next.as_mut_ptr()).unwrap(), next.len(), 3, 2, 12, pixels::BGRX8) };
    let mut scratch = FitScratch::default();
    assert!(copy_fitted_shadow(&source, &before, &mut scratch));
    // Emulate one damaged scanout pixel, then present into a different KMS slot.
    let replacement = [0xdf, 0xaa, 0xc6, 0xff];
    // SAFETY: the test is the only reader/writer of the shadow and the fitting call returned.
    unsafe { source.bytes_mut()[8..12].copy_from_slice(&replacement) };
    assert!(copy_fitted_shadow(&source, &after, &mut scratch));
    assert_ne!(&first[4..8], &replacement);
    first[4..8].copy_from_slice(&replacement);
    assert_eq!(next, first);
}

#[test]
fn drm_fit_stats_count_panel_bytes_and_only_the_fitted_write_time() {
    let mut stats = FitStats::default();
    let size = (1080, 2340);
    let bytes = 1080 * 2340 * 4;
    assert!(stats.record(100, 300, size).is_none());
    assert!(stats.record(1_000, 1_100, size).is_none());
    let first = stats.record(10_000_100, 10_000_500, size).unwrap();
    assert_eq!((first.writes, first.bytes, first.copy_us), (2, 2 * bytes, 300));
    assert_eq!((stats.writes, stats.bytes, stats.copy_us), (1, bytes, 400));
}

#[test]
fn packed_visible_span_excludes_padding_after_last_row() {
    assert_eq!(drm_frame_span((1080, 2340), 0, 4352, 10186752), Some(10183648));
    assert!(drm_frame_span((1080, 2340), 0, 4352, 10183647).is_none());
    assert_eq!(drm_frame_span((2, 2), 64, 16, 4096), Some(88));
}

#[test]
fn damage_track_bypasses_hashing_during_active_full_motion_and_resumes_at_idle() {
    let mut track = DamageTrack::new();
    assert!(!track.prepare(1440, 3120, 1440 * 4));
    // First frame always hashes to build baseline.
    let (do_hash, _) = track.begin_frame(1_000_000);
    assert!(do_hash);
    track.commit(0);

    // 120 Hz active full-frame motion (8.3 ms later, >= 50% changed) arms motion bypass.
    let (do_hash, gap) = track.begin_frame(1_008_333);
    assert!(do_hash);
    assert!(gap < MOTION_GAP_US);
    track.note_diff(gap, &DamageSet::full(1440, 3120));
    for i in 1..=u64::from(MOTION_BYPASS_FRAMES) {
        let (do_hash, _) = track.begin_frame(1_008_333 + (i as i64) * 8_333);
        assert!(!do_hash, "active motion frame {i} should bypass tile hashing");
    }
    // After MOTION_BYPASS_FRAMES frames, the periodic probe hashes once.
    let probe_t = 1_008_333 + (i64::from(MOTION_BYPASS_FRAMES) + 1) * 8_333;
    let (do_hash, _) = track.begin_frame(probe_t);
    assert!(do_hash, "periodic probe must re-enable hashing");

    // Re-arm motion bypass, then simulate motion pausing (>= MOTION_GAP_US): bypass clears immediately.
    track.note_diff(8_333, &DamageSet::full(1440, 3120));
    let (do_hash, gap) = track.begin_frame(probe_t + MOTION_GAP_US + 1_000);
    assert!(do_hash, "pause >= MOTION_GAP_US must resume tile hashing immediately");
    track.note_diff(gap, &DamageSet::from_rect((0, 0, 64, 64)));
    let (do_hash, _) = track.begin_frame(probe_t + MOTION_GAP_US + 9_333);
    assert!(do_hash, "small partial damage must stay in tile-diff mode");
}
