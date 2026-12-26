// SPDX-License-Identifier: MIT
//! test_xnuhost.c's test_virtio_input: the configuration space, and events kept until the guest posts buffers, handed
//! over at a report boundary.
use std::sync::Arc;

use xh_core::mmio::MmioDevice;
use xh_core::virtio::testing::{self, Driver, GuestRam};

use super::*;

#[test]
fn config_and_events() {
    testing::install();
    let ram = GuestRam::new(1 << 20);
    let dev = create(0, 43).unwrap();
    assert_eq!(dev.mmio_read(8, 4), 18);
    set_abs(&dev, 0x35, 0, 1439, 10);
    set_abs(&dev, 0x36, 0, 3119, 10);
    dev.mmio_write(0x100, 1, 0x12); // select ABS_INFO
    dev.mmio_write(0x101, 1, 0x36);
    assert!(dev.mmio_read(0x102, 1) == 20 && dev.mmio_read(0x108 + 4, 4) == 3119);
    dev.mmio_write(0x100, 1, 0x11); // EV_BITS of EV_ABS
    dev.mmio_write(0x101, 1, 3);
    assert!(dev.mmio_read(0x102, 1) == 7 && dev.mmio_read(0x108 + 6, 1) & 0x60 == 0x60);
    dev.mmio_write(0x101, 1, 1); // EV_KEY: volume down is key 114
    assert!(dev.mmio_read(0x108 + 14, 1) & (1 << 2) != 0);
    dev.mmio_write(0x100, 1, 1);
    assert_eq!(dev.mmio_read(0x108, 4), 0x6965_6e4f); // "Onei"
    let mut d = Driver::up(dev.clone() as Arc<dyn MmioDevice>, 0, 2, 8, ram.pa(0x10000)).unwrap();
    // events before the guest posts buffers are kept, and handed over at the report boundary
    event(&dev, 3, 0x35, 700);
    event(&dev, 3, 0x36, 1500);
    event(&dev, 0, 0, 0);
    assert_eq!(d.used_idx(0), 0);
    for i in 0..4 {
        d.send(0, &[(ram.pa(0x50000 + i * 8), 8, true)], i == 3);
    }
    assert_eq!(d.used_idx(0), 3);
    let ev = |i: usize| {
        let b = ram.read(0x50000 + i * 8, 8);
        (
            u16::from_le_bytes([b[0], b[1]]),
            u16::from_le_bytes([b[2], b[3]]),
            i32::from_le_bytes([b[4], b[5], b[6], b[7]]),
        )
    };
    assert!(ev(0) == (3, 0x35, 700) && ev(1).2 == 1500 && ev(2).0 == 0);
    event(&dev, 1, 116, 1); // the power key, no report yet
    assert_eq!(d.used_idx(0), 3);
    event(&dev, 0, 0, 0);
    assert!(d.used_idx(0) == 4 && ev(3).0 == 1 && ev(3).1 == 116); // only one buffer was left: the report waits
    d.send(0, &[(ram.pa(0x50000), 8, true)], true);
    assert!(d.used_idx(0) == 5 && ev(0).0 == 0);
    assert_eq!(backlog(&dev), 0);
}

fn drain_events(d: &mut Driver, ram: &GuestRam, slots: usize) -> Vec<(u16, u16, i32)> {
    let mut out = Vec::new();
    let read_ev = |addr: u64| {
        let b = ram.read((addr - ram.pa(0)) as usize, 8);
        (
            u16::from_le_bytes([b[0], b[1]]),
            u16::from_le_bytes([b[2], b[3]]),
            i32::from_le_bytes([b[4], b[5], b[6], b[7]]),
        )
    };
    while let Some((id, _)) = d.reap(0) {
        out.push(read_ev(d.desc_addr(0, id)));
    }
    for i in 0..slots {
        d.send(0, &[(ram.pa(0x50000 + i * 8), 8, true)], false);
    }
    d.kick(0);
    loop {
        let mut more = false;
        while let Some((id, _)) = d.reap(0) {
            let addr = d.desc_addr(0, id);
            out.push(read_ev(addr));
            d.send(0, &[(addr, 8, true)], false);
            more = true;
        }
        d.kick(0);
        if !more {
            return out;
        }
    }
}

#[test]
fn test_input_coalescing() {
    use crate::input::ev::{ABS_PRESSURE, ABS_TILT_X, ABS_TILT_Y, ABS_X, ABS_Y, BTN_TOUCH};

    testing::install();

    // 1. Motion merge + swipe-start preservation + lift preservation.
    {
        let ram = GuestRam::new(1 << 20);
        let dev = create(0, 43).unwrap();
        let mut d = Driver::up(dev.clone() as Arc<dyn MmioDevice>, 0, 2, 16, ram.pa(0x10000)).unwrap();
        event(&dev, EV_ABS, ABS_MT_TRACKING_ID, 5); // contact down
        event(&dev, EV_SYN, SYN_REPORT, 0);
        for x in [10, 20, 30, 40] {
            event(&dev, EV_ABS, ABS_MT_POSITION_X, x);
            event(&dev, EV_ABS, ABS_MT_POSITION_Y, x + 1);
            event(&dev, EV_MSC, MSC_TIMESTAMP, x * 100);
            event(&dev, EV_SYN, SYN_REPORT, 0);
        }
        event(&dev, EV_ABS, ABS_MT_TRACKING_ID, -1); // contact lift
        event(&dev, EV_SYN, SYN_REPORT, 0);
        // Kept: down (2) + first motion (4, swipe-start preserved) + latest motion (4, 20/30 merged) + lift (2) = 12.
        assert_eq!(backlog(&dev), 12);
        assert_eq!(merged(&dev), 2);
        let got = drain_events(&mut d, &ram, 8);
        assert_eq!(
            got,
            vec![
                (EV_ABS, ABS_MT_TRACKING_ID, 5),
                (EV_SYN, SYN_REPORT, 0),
                (EV_ABS, ABS_MT_POSITION_X, 10),
                (EV_ABS, ABS_MT_POSITION_Y, 11),
                (EV_MSC, MSC_TIMESTAMP, 1000),
                (EV_SYN, SYN_REPORT, 0),
                (EV_ABS, ABS_MT_POSITION_X, 40),
                (EV_ABS, ABS_MT_POSITION_Y, 41),
                (EV_MSC, MSC_TIMESTAMP, 4000),
                (EV_SYN, SYN_REPORT, 0),
                (EV_ABS, ABS_MT_TRACKING_ID, -1),
                (EV_SYN, SYN_REPORT, 0),
            ]
        );
    }

    // 2. Multi-slot: identical explicit slot sequence merges; slot mismatch, implicit->explicit switch,
    //    and code/order mismatch stay separate.
    {
        let ram = GuestRam::new(1 << 20);
        let dev = create(0, 43).unwrap();
        let mut d = Driver::up(dev.clone() as Arc<dyn MmioDevice>, 0, 2, 32, ram.pa(0x10000)).unwrap();
        // Matching explicit multi-slot sequence coalesces.
        for x in [100, 200] {
            event(&dev, EV_ABS, ABS_MT_SLOT, 0);
            event(&dev, EV_ABS, ABS_MT_POSITION_X, x);
            event(&dev, EV_ABS, ABS_MT_SLOT, 1);
            event(&dev, EV_ABS, ABS_MT_POSITION_X, x + 50);
            event(&dev, EV_SYN, SYN_REPORT, 0);
        }
        assert_eq!(merged(&dev), 1);
        assert_eq!(backlog(&dev), 5);
        // Different slot value must NOT merge.
        event(&dev, EV_ABS, ABS_MT_SLOT, 0);
        event(&dev, EV_ABS, ABS_MT_POSITION_X, 300);
        event(&dev, EV_ABS, ABS_MT_SLOT, 2);
        event(&dev, EV_ABS, ABS_MT_POSITION_X, 350);
        event(&dev, EV_SYN, SYN_REPORT, 0);
        assert_eq!(merged(&dev), 1);
        assert_eq!(backlog(&dev), 10);
        // Implicit-slot motion followed by an explicit slot switch must NOT merge across two reports.
        for x in [10, 20] {
            event(&dev, EV_ABS, ABS_MT_POSITION_X, x);
            event(&dev, EV_ABS, ABS_MT_SLOT, 1);
            event(&dev, EV_ABS, ABS_MT_POSITION_X, x + 1);
            event(&dev, EV_SYN, SYN_REPORT, 0);
        }
        assert_eq!(merged(&dev), 1);
        assert_eq!(backlog(&dev), 18);
        // Key event (BTN_TOUCH) and different field order must NOT merge.
        event(&dev, EV_ABS, ABS_MT_POSITION_X, 500);
        event(&dev, EV_KEY, BTN_TOUCH, 1);
        event(&dev, EV_SYN, SYN_REPORT, 0);
        event(&dev, EV_ABS, ABS_MT_POSITION_X, 510);
        event(&dev, EV_KEY, BTN_TOUCH, 1);
        event(&dev, EV_SYN, SYN_REPORT, 0);
        assert_eq!(merged(&dev), 1);
        assert_eq!(backlog(&dev), 24);
        let got = drain_events(&mut d, &ram, 16);
        assert_eq!(got.len(), 24);
        assert_eq!(got[1], (EV_ABS, ABS_MT_POSITION_X, 200));
        assert_eq!(got[3], (EV_ABS, ABS_MT_POSITION_X, 250));
    }

    // 3. Partial-report safety: a partially drained oldest report must never be overwritten by a newer report.
    {
        let ram = GuestRam::new(1 << 20);
        let dev = create(0, 43).unwrap();
        let mut d = Driver::up(dev.clone() as Arc<dyn MmioDevice>, 0, 2, 16, ram.pa(0x10000)).unwrap();
        // Post only 2 buffers so the 4-event report drains halfway (X, Y) and leaves (TS, SYN) queued with partial=true.
        d.send(0, &[(ram.pa(0x50000), 8, true)], false);
        d.send(0, &[(ram.pa(0x50008), 8, true)], true);
        event(&dev, EV_ABS, ABS_MT_POSITION_X, 11);
        event(&dev, EV_ABS, ABS_MT_POSITION_Y, 12);
        event(&dev, EV_MSC, MSC_TIMESTAMP, 100);
        event(&dev, EV_SYN, SYN_REPORT, 0);
        assert_eq!(d.used_idx(0), 2);
        assert_eq!(backlog(&dev), 2); // tail of partially drained report: TS(100), SYN
                                      // Queue a 2-event report with identical tail length and code (extreme boundary case): partial=true blocks merge.
        event(&dev, EV_ABS, ABS_MT_POSITION_X, 22);
        event(&dev, EV_SYN, SYN_REPORT, 0);
        assert_eq!(merged(&dev), 0);
        assert_eq!(backlog(&dev), 4);
        // Queue another matching 2-event report: the second report is complete (older > 0), so it CAN coalesce with it.
        event(&dev, EV_ABS, ABS_MT_POSITION_X, 33);
        event(&dev, EV_SYN, SYN_REPORT, 0);
        assert_eq!(merged(&dev), 1);
        assert_eq!(backlog(&dev), 4);
        let got = drain_events(&mut d, &ram, 8);
        assert_eq!(
            got,
            vec![
                (EV_ABS, ABS_MT_POSITION_X, 11),
                (EV_ABS, ABS_MT_POSITION_Y, 12),
                (EV_MSC, MSC_TIMESTAMP, 100),
                (EV_SYN, SYN_REPORT, 0),
                (EV_ABS, ABS_MT_POSITION_X, 33),
                (EV_SYN, SYN_REPORT, 0),
            ]
        );
    }

    // 4. S Pen non-merge: stylus axes (ABS_X/Y/PRESSURE/TILT_X/TILT_Y) are never coalesced by virtio_input.
    {
        let dev = create(0, 44).unwrap();
        for x in [1000, 1100, 1200] {
            event(&dev, EV_ABS, ABS_X, x);
            event(&dev, EV_ABS, ABS_Y, x + 5);
            event(&dev, EV_ABS, ABS_PRESSURE, 2000);
            event(&dev, EV_ABS, ABS_TILT_X, 10);
            event(&dev, EV_ABS, ABS_TILT_Y, -5);
            event(&dev, EV_SYN, SYN_REPORT, 0);
        }
        assert_eq!(merged(&dev), 0);
        assert_eq!(backlog(&dev), 18);
    }
}

#[test]
fn drain_batches_full_report_before_single_interrupt() {
    testing::install();
    let ram = GuestRam::new(1 << 20);
    let dev = create(0, 45).unwrap();
    let mut d = Driver::up(dev.clone() as Arc<dyn MmioDevice>, 0, 2, 16, ram.pa(0x10000)).unwrap();
    // Post 8 empty buffers so a full 6-event report can drain immediately on SYN_REPORT.
    for i in 0..8 {
        d.send(0, &[(ram.pa(0x50000 + i * 8), 8, true)], i == 7);
    }
    // Clear any prior ISR bits.
    let isr_before = dev.mmio_read(0x60, 4);
    if isr_before != 0 {
        dev.mmio_write(0x64, 4, isr_before);
    }
    // Queue 5 non-SYN events: no descriptor is returned and no interrupt is raised mid-report.
    for &(kind, code, val) in &[
        (EV_ABS, ABS_MT_SLOT, 0),
        (EV_ABS, ABS_MT_POSITION_X, 500),
        (EV_ABS, ABS_MT_POSITION_Y, 900),
        (EV_ABS, ABS_MT_PRESSURE, 64),
        (EV_MSC, MSC_TIMESTAMP, 12345),
    ] {
        event(&dev, kind, code, val);
    }
    assert_eq!(d.used_idx(0), 0);
    assert_eq!(dev.mmio_read(0x60, 4), 0);
    // SYN_REPORT drains all 6 events via push_quiet and raises ISR_QUEUE once at the end.
    event(&dev, EV_SYN, SYN_REPORT, 0);
    assert_eq!(d.used_idx(0), 6);
    assert_eq!(backlog(&dev), 0);
    assert_eq!(dev.mmio_read(0x60, 4) & 1, 1);
}
