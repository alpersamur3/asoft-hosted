# Screen-off power measurements on the S24 Ultra

Use the same phone, firmware, radio state, brightness, temperature and charge level. Lock the screen first and sample one One UI control and one OneiOS session, with no user activity. Repeat each with the same background audio on the phone speaker. Keep sensors, notifications and thermal protections enabled. AOD, when available, is a separate scenario.

```sh
oneios-tool phone --serial SERIAL standby oneui-locked 60 > /tmp/oneui.tsv
oneios-tool phone --serial SERIAL standby ios-locked 60 > /tmp/oneios.tsv
```

Use wireless ADB and unplug USB for any battery comparison. Use discharge intervals only; the status, USB and raw current columns are retained so a charging result is not passed off as standby draw. Verify current sign/units on the device (the tool does not infer them). Compare charge-counter deltas over longer runs; a flat total or small delta can be sensor resolution, not zero consumption. Compare CPU busy share using differences in the same run, not absolute counters. ADB sampling itself wakes the device, so use the same cadence and an external measurement for final standby draw.

The command prints TSV with UTC Unix timestamps and waits five seconds between reads. It does not lock or wake the phone. Verify the panel was off and the guest state did not change before comparing. No AOD claim follows from a black frame, a reported connector mode or these samples alone. Start with a cool case; the sample run stops on a missing or above-40°C case readout, and also stops if session state changes.

## Always-On Display: OLED qualification

Always-On Display is not enabled by this change. OneiOS's generated guest device tree omits the stock
V54 `oled-display` and `supports-burnin-mitigation` properties (see [display identity](../kernel/patches/oneios-hosted/display/README.md)).
They alone would not provide a low-power scanout. The guest's framebuffer power selector 12 is logged
in raw form but returns unsupported on the current framebuffer subclass; the host protocol has only
off and on, so every nonzero request means normal on. Do not set a guest OLED/AOD capability until
the actual low-power path is qualified.

Qualcomm's [SDE source](https://android.googlesource.com/kernel/msm-extra/display-drivers/+/e7ab2aa8bd2f6f27b311ccada3722d20dee4bcef/msm/sde/sde_connector.c)
defines `ON`, `LP1`, and `LP2` in the `lp` enum. On the Treble DRM startup path, this runtime finds
the connector's actual ON and LP1 values instead of treating a nonzero value as proof of support. It
tests then commits **ON only** for a bound connector already in its advertised LP1 state. For other
states or if discovery or atomic ON fails, it keeps the existing legacy ON path. The runtime does not
add doze writes, panel brightness settings, or device defaults.

To qualify a stock OLED device for a later AOD default:

1. Compare the same internal DRM connector and mode during One UI awake, AOD and fully off. Record
   the connector's active mode and `lp` value in each state; an enum or a successful TEST_ONLY request
   does not establish scanout or power savings.
2. On the exact guest build, record the selector, raw request and render activity when genuinely
   entering dimmed AOD, waking, and fully turning off; do not infer guest state numbers from Qualcomm's enum.
3. Verify real low-frequency frame updates, reliable wake/return, sensor and thermal behavior, and a
   lower unplugged discharge rate versus the awake panel. LCD, bridges that cannot present in low
   power, and unknown devices must not advertise AOD.
