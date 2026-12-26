// SPDX-License-Identifier: MIT
//! The video encoder bridge's device (test_encoder.c): xnuhost's "droidvm,virtio-media" device over xh-core's real
//! transport, driven by a guest of plain memory ([`oneencoder::encctl::Guest`]) replaying exactly the V4L2 encoder
//! sequence UniXNU-droidvm's DroidVMVTHost.cpp issues: the message layout, the pool MMAP, and that the NV12 test
//! pattern reaches the stand-in encoder and comes back as an HEVC Annex-B access unit (VPS, SPS, PPS, IDR) that holds
//! the pattern's own samples. Twice: through the oneios-encoder helper process (the phone's arrangement, with the
//! stand-in in MediaCodec's place), and with the stand-in inside the device's process (xnuhost's encoder=sim and its
//! PC boots). No phone, no Android, no Apple files.
mod standin_reader;

use oneencoder::backend::{Backend, BitrateMode, EncoderConfig, Polled, Session};
use oneencoder::backend_helper::HelperBackend;
use oneencoder::backend_stub::StubBackend;
use oneencoder::encctl::{querybuf, Guest};
use oneencoder::pod::Pod;
use oneencoder::proto::*;
use std::collections::VecDeque;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use xh_core::bytes::le;

const W: u32 = 256;
const H: u32 = 256;

/// One session of one frame on a device over `backend`, as DroidVMVTHost.cpp runs it, its pictures `input` (NV12, or
/// P010: the guest's 10-bit pictures, 2026-11-23; the stand-in codes them 8-bit, from their high bytes).
fn run(backend: Arc<dyn Backend>, base: u64, input: u32) {
    let mut g = Guest::up(backend, base).expect("the device and its guest");
    assert_eq!(g.dev.mmio_read(0x08, 4), u64::from(MEDIA_VIRTIO_DEVICE_ID));
    assert_eq!(g.dev.mmio_read(0x100, 4), u64::from(MEDIA_CAP_VIDEO_M2M_MPLANE | MEDIA_CAP_STREAMING));

    let session = g.open().expect("OPEN");
    assert_ne!(session, 0);

    // ENUM_FMT, as the guest's transport lists each queue once at start (DroidVMVirtioMedia.c check()): OUTPUT takes
    // NV12 and P010, CAPTURE gives HEVC and H.264, and the list ends with an error.
    for (kind, index, format) in [
        (MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0, MEDIA_PIXFMT_NV12),
        (MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 1, MEDIA_PIXFMT_P010),
        (MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 2, 0),
        (MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 0, MEDIA_PIXFMT_HEVC),
        (MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 1, MEDIA_PIXFMT_H264),
        (MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 2, 0),
    ] {
        let mut fd = [0u32; 16]; // index, type, flags, description[32], pixelformat, mbus_code, reserved[3]
        (fd[0], fd[1]) = (index, kind);
        let status = g.ioctl(session, MEDIA_VIDIOC_ENUM_FMT, fd.as_bytes_mut());
        if format != 0 {
            assert!(status == 0 && fd[11] == format, "{kind} {index}");
        } else {
            assert_ne!(status, 0, "{kind} {index}");
        }
    }

    // S_FMT CAPTURE (HEVC) then OUTPUT (NV12 or P010), as startEncoder does.
    let mut cap = MediaV4l2Format {
        type_: MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        width: W,
        height: H,
        pixelformat: MEDIA_PIXFMT_HEVC,
        num_planes: 1,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_FMT, cap.as_bytes_mut()), 0);
    let mut out = MediaV4l2Format {
        type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
        width: W,
        height: H,
        pixelformat: input,
        num_planes: 1,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_FMT, out.as_bytes_mut()), 0);
    let bytes = if input == MEDIA_PIXFMT_P010 { 2 } else { 1 };
    assert_eq!((out.planes[0].sizeimage, out.planes[0].bytesperline), (W * H * 3 / 2 * bytes, W * bytes));
    // a format the device does not take: refused
    let mut bad = MediaV4l2Format { pixelformat: fourcc(b'Y', b'U', b'Y', b'V'), ..out };
    assert_ne!(g.ioctl(session, MEDIA_VIDIOC_S_FMT, bad.as_bytes_mut()), 0);

    // REQBUFS + QUERYBUF + MMAP for OUTPUT.
    let mut req = [2, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, MEDIA_MEMORY_MMAP, 0, 0];
    assert!(g.ioctl(session, MEDIA_VIDIOC_REQBUFS, req.as_bytes_mut()) == 0 && req[0] == 2);
    let qb = querybuf(&mut g, session, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0);
    let (out_buf, out_size) = g.mmap(session, qb.plane.m).expect("MMAP of the OUTPUT buffer");
    assert!(out_size >= u64::from(W * H * 3 / 2 * bytes));

    // REQBUFS + QUERYBUF + MMAP + QBUF for CAPTURE.
    let mut req = [4, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, MEDIA_MEMORY_MMAP, 0, 0];
    assert!(g.ioctl(session, MEDIA_VIDIOC_REQBUFS, req.as_bytes_mut()) == 0 && req[0] == 4);
    for i in 0..4 {
        let mut cb = querybuf(&mut g, session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, i);
        assert!(g.mmap(session, cb.plane.m).is_ok_and(|(_, size)| size != 0));
        assert_eq!(g.ioctl(session, MEDIA_VIDIOC_QBUF, cb.as_bytes_mut()), 0);
    }

    // STREAMON OUTPUT then CAPTURE: the backend opens.
    assert_eq!(g.stream_on(session, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE), 0);
    assert_eq!(g.stream_on(session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE), 0);

    // A NV12 test pattern (in P010: each value v as the 16-bit v << 8 | 0xc0, high byte v) into the OUTPUT buffer,
    // then QBUF it.
    let frame_len = (W * H * 3 / 2) as usize;
    let pattern: Vec<u8> = (0..frame_len).map(|i| (i * 7 + 13) as u8).collect();
    let sent: Vec<u8> = if bytes == 2 {
        pattern.iter().flat_map(|&v| (u16::from(v) << 8 | 0xc0).to_le_bytes()).collect()
    } else {
        pattern.clone()
    };
    g.write(out_buf, &sent);
    let mut qbo = MediaV4l2Buffer { type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, index: 0, sec: 1, ..Default::default() };
    qbo.plane.bytesused = sent.len() as u32;
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_QBUF, qbo.as_bytes_mut()), 0);

    // The events: a DQBUF of the returned OUTPUT buffer and a DQBUF of the coded CAPTURE buffer.
    let (mut saw_output, mut coded) = (false, None);
    for _ in 0..4 {
        if saw_output && coded.is_some() {
            break;
        }
        let (kind, sess, ev) = g.wait_event(Duration::from_secs(3)).expect("an event");
        assert!(sess == session && kind == MEDIA_EVT_DQBUF);
        let b = MediaV4l2Buffer::read_from(&ev[8..]);
        if b.type_ == MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE {
            saw_output = true;
        } else if b.type_ == MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE {
            assert!(b.flags & MEDIA_BUF_FLAG_KEYFRAME != 0);
            // MMAP the CAPTURE buffer again to read the bitstream (the same pool handle).
            let cb = querybuf(&mut g, session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, b.index);
            let (pa, _) = g.mmap(session, cb.plane.m).expect("MMAP of the CAPTURE buffer");
            coded = Some(g.read(pa, b.plane.bytesused as usize));
        }
    }
    let coded = coded.expect("a coded access unit");
    assert!(saw_output && !coded.is_empty());

    // The coded access unit: VPS (32), SPS (33), PPS (34), IDR (19), Annex-B, no larger than the coded buffer the
    // guest asks for; the slice's samples are the pattern's (at the PCM depth the stand-in wrote).
    assert!(coded.len() <= (W * H / 2 + 65536) as usize);
    let nals = standin_reader::split(&coded, true, 8);
    assert_eq!(nals.iter().map(|n| n.kind).collect::<Vec<_>>(), [32, 33, 34, 19]);
    let rbsp = standin_reader::rbsp(&nals[3], true);
    let mut picture = vec![0u8; frame_len];
    let (luma, chroma) = standin_reader::hevc_picture(&rbsp, W, H, &mut picture).expect("the stand-in's slice");
    assert!(standin_reader::same_picture(&picture, &pattern, W, H, luma, chroma));

    // ENCODER_CMD STOP -> drain -> EOS.
    let mut enc = [0u32; 10];
    enc[0] = MEDIA_ENC_CMD_STOP;
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_ENCODER_CMD, enc.as_bytes_mut()), 0);
    let mut saw_eos = false;
    for _ in 0..6 {
        let Some((kind, _, ev)) = g.wait_event(Duration::from_secs(3)) else { break };
        if kind == MEDIA_EVT_EVENT && le::u32(&ev, 8) == MEDIA_EVENT_EOS {
            saw_eos = true;
            break;
        }
    }
    assert!(saw_eos);
    let st = g.stats();
    assert!(st.sessions == 1 && st.frames_in == 1 && st.frames_out == 1 && st.errors == 0, "{st:?}");
    // the access unit counted by its path: 8-bit, or (the stand-in has no Main10) 10-bit as 8-bit
    assert_eq!(st.coded, if bytes == 2 { [0, 0, 1] } else { [1, 0, 0] }, "{st:?}");
    assert_eq!(st.refused, 0);

    // CLOSE, then more sessions than the device has slots, one after another: each close gives its slot back (the
    // guest's transport opens and closes one at start, VideoToolbox one for every picture).
    assert_eq!(g.close(session), Some(0));
    for _ in 0..5 {
        let again = g.open().expect("OPEN again");
        assert!(again != 0 && again != session);
        assert_eq!(g.close(again), Some(0));
    }
}

#[test]
fn through_the_helper_process() {
    run(HelperBackend::new(env!("CARGO_BIN_EXE_oneios-encoder")), 0x0a00_0000, MEDIA_PIXFMT_NV12);
}

#[test]
fn ten_bit_through_the_helper_process() {
    run(HelperBackend::new(env!("CARGO_BIN_EXE_oneios-encoder")), 0x0a00_2000, MEDIA_PIXFMT_P010);
}

#[test]
fn ten_bit_with_the_standin_in_process() {
    run(Arc::new(StubBackend), 0x0a00_3000, MEDIA_PIXFMT_P010);
}

#[test]
fn with_the_standin_in_process() {
    run(Arc::new(StubBackend), 0x0a00_1000, MEDIA_PIXFMT_NV12);
}

#[derive(Default)]
struct Recorded {
    opened: Vec<(u32, u32, u32, u32, EncoderConfig)>,
    feeds: Vec<(i64, bool)>,
    bitrates: Vec<u32>,
}

struct RecordingBackend {
    rec: Arc<Mutex<Recorded>>,
}

struct RecordingSession {
    rec: Arc<Mutex<Recorded>>,
    ready: VecDeque<(i64, bool)>,
}

impl Backend for RecordingBackend {
    fn name(&self) -> &'static str {
        "recording"
    }

    fn open(&self, codec: u32, input: u32, width: u32, height: u32) -> Option<Box<dyn Session>> {
        self.open_with_config(codec, input, width, height, &EncoderConfig::default())
    }

    fn open_with_config(
        &self,
        codec: u32,
        input: u32,
        width: u32,
        height: u32,
        config: &EncoderConfig,
    ) -> Option<Box<dyn Session>> {
        self.rec.lock().unwrap().opened.push((codec, input, width, height, *config));
        Some(Box::new(RecordingSession { rec: Arc::clone(&self.rec), ready: VecDeque::new() }))
    }
}

impl Session for RecordingSession {
    fn feed(&mut self, _frame: &[u8], pts_us: i64, force_key: bool) -> Result<(), i32> {
        self.rec.lock().unwrap().feeds.push((pts_us, force_key));
        self.ready.push_back((pts_us, force_key));
        Ok(())
    }

    fn drain(&mut self) -> Result<(), i32> {
        Ok(())
    }

    fn poll(&mut self, buf: &mut [u8]) -> Result<Polled, i32> {
        let Some((pts_us, key)) = self.ready.pop_front() else {
            return Ok(Polled::default());
        };
        buf[..5].copy_from_slice(&[0, 0, 0, 1, if key { 0x65 } else { 0x41 }]);
        Ok(Polled { bytes: 5, key, pts_us, eos: false })
    }

    fn wakes(&mut self, _wake: oneencoder::backend::Wakeup) -> bool {
        true
    }

    fn set_bitrate(&mut self, bitrate_bps: u32) -> Result<(), i32> {
        self.rec.lock().unwrap().bitrates.push(bitrate_bps);
        Ok(())
    }
}

fn build_ext_ctrls(entries: &[(u32, i32)]) -> Vec<u8> {
    let hdr = MediaV4l2ExtControls { which: 0x0099_0000, count: entries.len() as u32, ..Default::default() };
    let mut buf = hdr.as_bytes().to_vec();
    for &(id, value) in entries {
        let mut ctrl = [0u8; MEDIA_V4L2_EXT_CONTROL_BYTES];
        ctrl[0..4].copy_from_slice(&id.to_le_bytes());
        ctrl[12..16].copy_from_slice(&value.to_le_bytes());
        buf.extend_from_slice(&ctrl);
    }
    buf
}

#[test]
fn streaming_controls_and_force_key_flow_end_to_end() {
    let rec = Arc::new(Mutex::new(Recorded::default()));
    let backend = Arc::new(RecordingBackend { rec: Arc::clone(&rec) });
    let mut g = Guest::up(backend, 0x0a00_4000).expect("device");
    let session = g.open().expect("OPEN");

    // S_FMT H.264 + NV12
    let mut cap = MediaV4l2Format {
        type_: MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        width: 128,
        height: 128,
        pixelformat: MEDIA_PIXFMT_H264,
        num_planes: 1,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_FMT, cap.as_bytes_mut()), 0);
    let mut out = MediaV4l2Format {
        type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
        width: 128,
        height: 128,
        pixelformat: MEDIA_PIXFMT_NV12,
        num_planes: 1,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_FMT, out.as_bytes_mut()), 0);

    // S_CTRL: bitrate, CBR mode, GOP size + G_CTRL readback
    for (id, val) in [
        (MEDIA_CID_MPEG_VIDEO_BITRATE, 6_000_000),
        (MEDIA_CID_MPEG_VIDEO_BITRATE_MODE, MEDIA_MPEG_VIDEO_BITRATE_MODE_CBR as i32),
        (MEDIA_CID_MPEG_VIDEO_GOP_SIZE, 120),
    ] {
        let mut c = MediaV4l2Control { id, value: val };
        assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_CTRL, c.as_bytes_mut()), 0);
        let mut got = MediaV4l2Control { id, value: 0 };
        assert_eq!(g.ioctl(session, MEDIA_VIDIOC_G_CTRL, got.as_bytes_mut()), 0);
        assert_eq!(got.value, val);
    }

    // TRY_EXT_CTRLS validates without mutating state and rejects unknown CIDs.
    let mut try_ok = build_ext_ctrls(&[(MEDIA_CID_MPEG_VIDEO_BITRATE, 1_000_000)]);
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_TRY_EXT_CTRLS, &mut try_ok), 0);
    let mut check = MediaV4l2Control { id: MEDIA_CID_MPEG_VIDEO_BITRATE, value: 0 };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_G_CTRL, check.as_bytes_mut()), 0);
    assert_eq!(check.value, 6_000_000);
    let mut try_bad = build_ext_ctrls(&[(0xdead_beef, 1)]);
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_TRY_EXT_CTRLS, &mut try_bad), libc::EINVAL as u32);

    // S_EXT_CTRLS + G_EXT_CTRLS: repeat seq header + H.264 profile
    let mut ext =
        build_ext_ctrls(&[(MEDIA_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1), (MEDIA_CID_MPEG_VIDEO_H264_PROFILE, 4)]);
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_EXT_CTRLS, &mut ext), 0);
    let mut gext = build_ext_ctrls(&[(MEDIA_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 0)]);
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_G_EXT_CTRLS, &mut gext), 0);
    assert_eq!(le::u32(&gext, 32 + 12), 1);

    // S_PARM (1001/60000 -> 60 fps) + G_PARM readback
    let mut parm = MediaV4l2StreamParm {
        type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
        timeperframe_num: 1001,
        timeperframe_den: 60_000,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_PARM, parm.as_bytes_mut()), 0);
    assert_eq!(parm.capability, MEDIA_CAP_TIMEPERFRAME);
    let mut gparm = MediaV4l2StreamParm { type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, ..Default::default() };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_G_PARM, gparm.as_bytes_mut()), 0);
    assert_eq!((gparm.timeperframe_num, gparm.timeperframe_den), (1, 60));

    // Buffers + STREAMON
    let mut req = [2, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, MEDIA_MEMORY_MMAP, 0, 0];
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_REQBUFS, req.as_bytes_mut()), 0);
    let qb = querybuf(&mut g, session, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0);
    let (out_buf, _) = g.mmap(session, qb.plane.m).expect("MMAP output");
    let mut req = [4, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, MEDIA_MEMORY_MMAP, 0, 0];
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_REQBUFS, req.as_bytes_mut()), 0);
    for i in 0..4 {
        let mut cb = querybuf(&mut g, session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, i);
        assert!(g.mmap(session, cb.plane.m).is_ok());
        assert_eq!(g.ioctl(session, MEDIA_VIDIOC_QBUF, cb.as_bytes_mut()), 0);
    }
    assert_eq!(g.stream_on(session, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE), 0);
    assert_eq!(g.stream_on(session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE), 0);

    // Backend opened with exact propagated EncoderConfig.
    {
        let r = rec.lock().unwrap();
        assert_eq!(
            r.opened,
            [(
                MEDIA_PIXFMT_H264,
                MEDIA_PIXFMT_NV12,
                128,
                128,
                EncoderConfig {
                    bitrate_bps: 6_000_000,
                    gop_frames: Some(120),
                    fps: 60,
                    bitrate_mode: BitrateMode::Cbr,
                    prepend_headers: Some(true),
                },
            )]
        );
    }

    let frame = vec![0x80u8; 128 * 128 * 3 / 2];
    g.write(out_buf, &frame);
    let queue_frame = |g: &mut Guest, sec: i64, flags: u32| {
        let mut qbo =
            MediaV4l2Buffer { type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, index: 0, sec, flags, ..Default::default() };
        qbo.plane.bytesused = frame.len() as u32;
        assert_eq!(g.ioctl(session, MEDIA_VIDIOC_QBUF, qbo.as_bytes_mut()), 0);
        // Drain OUTPUT + CAPTURE DQBUFs and re-queue CAPTURE.
        let (mut saw_out, mut cap_key) = (false, None);
        for _ in 0..4 {
            if saw_out && cap_key.is_some() {
                break;
            }
            let (kind, _, ev) = g.wait_event(Duration::from_secs(2)).expect("event");
            assert_eq!(kind, MEDIA_EVT_DQBUF);
            let b = MediaV4l2Buffer::read_from(&ev[8..]);
            if b.type_ == MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE {
                saw_out = true;
            } else {
                cap_key = Some(b.flags & MEDIA_BUF_FLAG_KEYFRAME != 0);
                let mut cb = querybuf(g, session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, b.index);
                assert_eq!(g.ioctl(session, MEDIA_VIDIOC_QBUF, cb.as_bytes_mut()), 0);
            }
        }
        cap_key.expect("capture DQBUF")
    };

    // Frame 1: normal (not forced)
    assert!(!queue_frame(&mut g, 1, 0));
    // V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME -> Frame 2 forced keyframe; Frame 3 normal again
    let mut fk = MediaV4l2Control { id: MEDIA_CID_MPEG_VIDEO_FORCE_KEY_FRAME, value: 1 };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_CTRL, fk.as_bytes_mut()), 0);
    assert!(queue_frame(&mut g, 2, 0));
    assert!(!queue_frame(&mut g, 3, 0));
    // Per-buffer MEDIA_BUF_FLAG_KEYFRAME on QBUF -> Frame 4 forced keyframe
    assert!(queue_frame(&mut g, 4, MEDIA_BUF_FLAG_KEYFRAME));

    // Mid-stream bitrate change reaches Session::set_bitrate immediately.
    let mut br = MediaV4l2Control { id: MEDIA_CID_MPEG_VIDEO_BITRATE, value: 3_500_000 };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_CTRL, br.as_bytes_mut()), 0);

    {
        let r = rec.lock().unwrap();
        assert_eq!(r.feeds, [(1_000_000, false), (2_000_000, true), (3_000_000, false), (4_000_000, true)]);
        assert_eq!(r.bitrates, [3_500_000]);
    }
    assert_eq!(g.close(session), Some(0));
}

#[test]
fn streaming_h264_through_the_helper_process() {
    let backend = HelperBackend::new(env!("CARGO_BIN_EXE_oneios-encoder"));
    let mut g = Guest::up(backend, 0x0a00_5000).expect("device");
    let session = g.open().expect("OPEN");
    let mut cap = MediaV4l2Format {
        type_: MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        width: 128,
        height: 128,
        pixelformat: MEDIA_PIXFMT_H264,
        num_planes: 1,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_FMT, cap.as_bytes_mut()), 0);
    let mut out = MediaV4l2Format {
        type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
        width: 128,
        height: 128,
        pixelformat: MEDIA_PIXFMT_NV12,
        num_planes: 1,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_FMT, out.as_bytes_mut()), 0);
    let mut ext = build_ext_ctrls(&[
        (MEDIA_CID_MPEG_VIDEO_BITRATE, 4_000_000),
        (MEDIA_CID_MPEG_VIDEO_GOP_SIZE, 60),
        (MEDIA_CID_MPEG_VIDEO_BITRATE_MODE, MEDIA_MPEG_VIDEO_BITRATE_MODE_VBR as i32),
        (MEDIA_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1),
    ]);
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_EXT_CTRLS, &mut ext), 0);
    let mut parm = MediaV4l2StreamParm {
        type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
        timeperframe_num: 1,
        timeperframe_den: 60,
        ..Default::default()
    };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_PARM, parm.as_bytes_mut()), 0);

    let mut req = [2, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, MEDIA_MEMORY_MMAP, 0, 0];
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_REQBUFS, req.as_bytes_mut()), 0);
    let qb = querybuf(&mut g, session, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0);
    let (out_buf, _) = g.mmap(session, qb.plane.m).expect("MMAP output");
    let mut req = [4, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, MEDIA_MEMORY_MMAP, 0, 0];
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_REQBUFS, req.as_bytes_mut()), 0);
    for i in 0..4 {
        let mut cb = querybuf(&mut g, session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE, i);
        assert!(g.mmap(session, cb.plane.m).is_ok());
        assert_eq!(g.ioctl(session, MEDIA_VIDIOC_QBUF, cb.as_bytes_mut()), 0);
    }
    assert_eq!(g.stream_on(session, MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE), 0);
    assert_eq!(g.stream_on(session, MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE), 0);

    let mut fk = MediaV4l2Control { id: MEDIA_CID_MPEG_VIDEO_FORCE_KEY_FRAME, value: 1 };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_CTRL, fk.as_bytes_mut()), 0);
    let mut br = MediaV4l2Control { id: MEDIA_CID_MPEG_VIDEO_BITRATE, value: 2_500_000 };
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_S_CTRL, br.as_bytes_mut()), 0);

    let frame = vec![0x60u8; 128 * 128 * 3 / 2];
    g.write(out_buf, &frame);
    let mut qbo = MediaV4l2Buffer { type_: MEDIA_BUF_TYPE_VIDEO_OUTPUT_MPLANE, index: 0, sec: 1, ..Default::default() };
    qbo.plane.bytesused = frame.len() as u32;
    assert_eq!(g.ioctl(session, MEDIA_VIDIOC_QBUF, qbo.as_bytes_mut()), 0);

    let mut coded_len = 0u32;
    for _ in 0..4 {
        let (kind, _, ev) = g.wait_event(Duration::from_secs(3)).expect("event");
        assert_eq!(kind, MEDIA_EVT_DQBUF);
        let b = MediaV4l2Buffer::read_from(&ev[8..]);
        if b.type_ == MEDIA_BUF_TYPE_VIDEO_CAPTURE_MPLANE {
            assert!(b.flags & MEDIA_BUF_FLAG_KEYFRAME != 0);
            coded_len = b.plane.bytesused;
            break;
        }
    }
    assert!(coded_len > 0);
    assert_eq!(g.close(session), Some(0));
}
