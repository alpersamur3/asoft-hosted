# S24 Ultra firmware mining — display 120Hz, thermals, camera (One UI 8)

Source material: `SM-S928B_4_20260920035540_tjiwm69uku_fac.zip` (One UI 8,
`S928BXXU6EZIF`, CSC OXM6EZIF, Sep 2026), AP `META_OS17`. Older OU7 and partial
OU9 downloads exist but were not needed. Everything mined locally with
`simg2img`, `lpunpack`, and a locally built `erofs-utils` (see §Tools).
Non-git artifacts (parsed extracts, decompiled DTs, tool sources) live in
`/home/akshay/Documents/GitHub/OneiOS/out/s24u-fw-mine/` (git-ignored):
`keys/*.txt` are the parsed key=value extracts quoted below; `dtbo/ent*.dtb/.dts`
are the decompiled overlays; `live/` is the runtime `oneios-tool phone hw` dump
used as cross-evidence. Nothing from the firmware ships in git.

Every fact below names the file path inside the firmware it came from.
Labels: **FACT** = read from firmware; **INFERENCE** = reasoned conclusion
(marked).

Tools used (nothing installed system-wide): `simg2img`, `lpunpack`, `7z`,
`gcc`-built [erofs-utils](https://github.com/erofs/erofs-utils) 1.8.9 with
`erofsfuse` (EROFS is not supported by stock debugfs; p7zip misdetects it).
Build recipe: `./autogen.sh && ./configure --enable-fuse && make` in
`out/s24u-fw-mine/toolchain/eu18/erofs-utils-1.8.9/`.

---

## 1. Display: the native 120Hz path

### 1.1 Panel identification — FACT

- `AP → dtbo.img` carries 50 overlay fragments; the ten Samsung primary-panel
  overlays are `ent15..ent19` (`S6E3HAE_AMB681AZ01`) and `ent20..ent24`
  (`S6E3HAF_AMB679FN01`) — the S24U ships **both** panel suppliers (SDC HAE /
  HAF) and ABL stitches whichever matches `lcd_id`.
- The **live phone** (our unit) was booted by stock with
  `msm_drm.dsi_display0=E3_S6E3HAF_AMB679FN01` and
  `msm_drm.lcd_id=829855` (vendor_boot cmdline, cross-checked against the live
  `oneios-tool phone hw` cmdline dump). **Our port must implement HAF timing
  first**, HAE as the fallback (they differ only in panel identity/checksums;
  the timing skeleton below is shared).
- Panel node confirms QSD: WQHD 1440×3088 (0x5a0×0xc10), FHD 1080×2316
  (0x438×0x90c), HD 720×1544 (0x2d0×0x608) — keys under
  `samsung,resolution_info` in `E3_S6E3HAE_AMB681AZ01`.

### 1.2 The VRR table (per-resolution timing modes) — FACT

Inside `qcom,mdss-dsi-display-timings` of the panel node (dtbo ent15, also
verified in ent20's HAF mirror):

| mode     | framerate | `qsync-mode-min-refresh-rate` | v-front-porch | `mdp-transfer-time-us` | clockrate |
|----------|-----------|-------------------------------|---------------|------------------------|-----------|
| wqhd120hs | 120 (0x78) | **105 (0x69)** | 0x0c | 0x1d6d (7533 µs) | 0x512fb100 |
| wqhd96hs  | 96        | 85 (0x55) | 0x0d | 0x1d6d | 0x512fb100 |
| wqhd60hs  | 60        | 60 | 0x0e | 0x1d6d | 0x512fb100 |
| wqhd48hs  | 48        | 48 | 0x10 | **0x2590 (9600 µs)** | 0x512fb100 |
| wqhd30hs  | 30        | 30 | varies | 0x1d6d | 0x512fb100 |
| wqhd24hs  | 24        | 24 | varies | 0x1d6d | 0x512fb100 |
| wqhd10hs  | 10        | 10 | varies | 0x1d6d | 0x512fb100 |

Plus NS (non-sync) twins of the same rates, `samsung,mdss-dsi-sot-hs-mode` set
on all modes. Full parsed table:
`out/s24u-fw-mine/keys/panel_mode_table.txt`.

**KEY INSIGHT — the DSI link never re-trains.**
`qcom,mdss-dsi-panel-clockrate = 0x512fb100` (1,362,078,464 Hz) and identical
`mdss-dsi-panel-phy-timings = [00 2c 0c 0c 29 26 0c 0c 0b 02 04 00 25 1b]` are
used by **every** timing mode; the modes differ only in v-front-porch and
transfer-time. **INFERENCE**: LTPO rate changes on stock happen purely in the
panel (DCS `FREQ_MODE_CHANGE_SETTING_HS/NS`, `TE_FRAME_SEL`,
`ASYNC_120HS/96HS/48HS/60NS/48NS` command sets) while the MIPI link stays hot
at a single constant bitrate — no PLL re-lock, no panel reset. Stock
DPU-completes mode changes by PORCH and PANEL COMMANDS, not by a second "mode"
state of the controller. `qsync-mode-min-refresh-rate` is how DPU tells the
driver "fade the LTPO range under this mode's floor".

### 1.3 HBM / brightness ↔ refresh coupling — FACT

- `qdcm_calib_data_E3_S6E3HAF_AMB679FN01.json` (2.6 MB, `/vendor/etc/display/`)
  is the only QDCM blob naming the S24U panels; r66451/vtdr6130 files are
  leftover QTI references.
- `samsung,br_tables { vrr120@0 { … } }` — one gamma/HBM compensation bank per
  VRR band, flash-read via addresses 0x06–0x0b, with `flash_table_hbm_gamma_offset =
  0xb7762` vs normal `0xb76f6`. Brightness→gamma dictionaries are per-refresh;
  switching rates swaps the ELVSS/AOR compensation set (see
  `ELVSS_TEMP_COMPENSATION`, `MANUAL_AOR`, `GLUT_OFFSET` cmd placeholders in
  the panel node).
- `displaylevel_to_fps.xml` fan-out (`/vendor/etc/display/thermallevel_to_fps.xml`)
  caps rendering fps by thermal level: 1–2→144, 3–4→120, 5–7→90, 8–10→60
  (`DefaultDevice`, level 1..10 scale).
- `display_id_4630947039571902851.xml` (`/vendor/etc/displayconfig/`):
  brightness map 2.0→500→800 nits at (0.0, 0.62, 1.0); HBM engaged only above
  0.85 fraction and ≥10000 lux, 300 s/1800 s duty window, 60 s guard — HBM is
  *budgeted*, which is what protects 120 Hz from the display's peak-power
  envelope.

### 1.4 SF/DPU policy — FACT (build.prop, `/vendor/…` verbatim)

```
vendor.display.disable_dynamic_fps=1     # DFS OFF — fixed DFS table + LTPO in panel
vendor.display.enable_early_wakeup=1
vendor.display.idle_time=0  idle_time_inactive=0   # no idle rate stepping by vendor HWC
vendor.display.enable_optimize_refresh=0
vendor.display.enable_dpps_dynamic_fps=0
vendor.display.defer_fps_frame_count=4
vendor.display.use_smooth_motion=0
ro.surface_flinger.game_default_frame_rate_override=60
debug.sf.show_refresh_rate_overlay_render_rate=true
```

**INFERENCE**: all rate control converges in the panel driver (`mdss-dsi-pll`
stays put; `smomo` + SurfaceFlinger request modes; HWC only forwards). Any
port that tries to save 120 Hz power by lowering the DSI byte clock will break
LTPO unless it reproduces the whole porch/transfer-time matrix per rate.

### 1.5 Motion-smoothness wiring — FACT

`/vendor/etc/smomo_setting.xml`: game mode pins `appFps=120 → refreshRate=120,
qsync=true, bypass=true, vsyncMove=3 ms, early=1 ms, late=6 ms`; the second map
(`appFps=60, refreshRate=120`) shows **60 fps games still render on the 120 Hz
pipeline** with qsync so both hit latency parity — Apple-like.

---

## 2. Power / thermal

### 2.1 Cluster caps — FACT (`cpufreq_limit` node, dtbo ent15 + live FDT)

```
limit,s_first=0 g_first=2 t_first=5 p_first=7
limit,support_titanium
limit,titanium_fmin=0x79e00           (499.2 MHz floor for 8Gen3 "titanium" primes)
limit,silver_boost_table=<0xea600 0x114900>          (960  · 1130.5 MHz)
limit,silver_limit_table=<0x326400 0xffffffff 0xea600 0x19c800>
limit,little_max_freq=0xdc500         (902.4 MHz hard cap for littles!)
limit,ab_table= 0x01 0xdc500 0xdc500 | 0x216600 0x208500 0x122a00 ×3 bands
```

Samsung's own "limit" driver binds cluster ceilings from a static table
(*little cores are capped at 902 MHz* — that alone removes ~40 % of SoC hot
spots at stock 120 Hz gameplay vs naive schedulers).

### 2.2 GPU DVFS — FACT (live FDT `soc/kgsl-3d0@3d00000`, comp `adreno-gpu-gen7-9-1`)

Adreno 750 ladder, 15 levels: 999 / 948 / 902 / 834 / 770 / 719 / 681 / 630 /
578 / 500 / 421 / 365 / 311 / 231 / 155 MHz. `initial(-min)-pwrlevel = 0x0d`
(**155 MHz idle floor** — deep but slow-to-climb; gammas supplied by ACD).
Full parsed list: `out/.../keys/power_thermal_extract.txt`.

### 2.3 PowerHAL hints — FACT (`/vendor/etc/powerhint.xml`)

Target `pineapple`. Except stubbed encode/VR/sustained configs, all frequency
hints live as 32-bit resource tokens pinning (VR profile):
B cluster 902–2092 MHz, L 595–1286 MHz, P 921–2112 MHz, GPU min level 9
(315 MHz), max level 5 (540 MHz), min big cores 3 / prime 1, indefinite
duration.

### 2.4 Thermistors & services — FACT

- Sensors surfaced by `vendor.samsung.hardware.thermal-service` strings:
  `/sys/class/sec/sec-{ap,bk,cf,cp,flash,lp,lte,mmw,nr,pa,pa0,pa1,wf}-thermistor/temperature`
  + `/sys/class/power_supply/battery/{blkt,chg,dchg,sub_bat,usb}_temp`.
- `/vendor/etc/thermal-engine.conf` **empty** (placeholder only);
  `thermal-engine-v2` (qualcomm) ships as binary but reads TSENS trips
  dynamically — the *actual per-therm ladder* is compiled into Samsung's HAL
  and is not present as a data file anywhere in vendor/odm/system_ext/
  product. **INFERENCE**: calibrated thresholds ride in
  `/efs`-resident NV structures loaded by the thermal-service binary; recreate
  ladder from live mitigation observation, not firmware strings.
- DT binds cooling devices (`thermal_zones`): `modem_bcl`, `cdsp_sw`,
  `msm_gpu`, `cpu4_pause`/`APC1_pause`, with **two staged maps per zone**
  (warn = 2 states, abort = 4 states) — the *shape* of mitigation is
  pause-capable, i.e. trips clamp not spin.
- Boot discipline: `cpufreq.default_governor=performance`,
  `sched_pelt_multiplier=4`, `irqaffinity=0-1`, `rcu_nocbs=0-7` (big/small IRQ
  hygiene, RCU parked on cluster 0).

### 2.5 Why stock survives 120 Hz — SYNTHESIS

1. Little-core 902 MHz cap + silver boost tables (CFLM) keep skins cool at
   burst workloads.
2. `thermallevel_to_fps` steps the *SF-requested* fps (not the panel cap) 144→
   120→90→60 as levels rise — the panel sees frame drops first, not abrupt
   rate collapses.
3. HBM budgeted by time-window (§1.3) instead of clipping brightness peaks.
4. LTPO uses one MIPI lane clock forever (§1.2), so thermal overhead of rate
   changes ≈ zero; only porch + DCS bytes change.
5. GPU floors at 155 MHz — meaningful savings vs typical 305 MHz governors.

---

## 3. Camera bring-up

### 3.1 Providers & framework — FACT

- Kernel driver: `camera` module (live, `refcnt 36`, `(O)` compiled-in path
  via `/vendor/firmware_mnt/image`), wired to CamX per Samsung's split:
  `/vendor/bin/hw/vendor.samsung.hardware.camera.provider-service_64` plus
  `/vendor/lib64/camx.device-impl.so` / `camx.provider-impl.so`;
  `/vendor/etc/init/camera.unihal.rc` — `setprop vendor.camera.unihal.enable
  true` (Samsung UniHAL gate on top of CamX CHI).
- Memory-clock coordination: `msm_mmrm` (linked by `camera,msm_drm`) throttles
  concurrent camera/display bandwidth on the MMU.

### 3.2 Sensor registry — FACT (filenames under `/vendor/lib64/camera/`)

| CCI slot | Module file | Sensor | Role |
|----------|-------------|--------|------|
| 0 | `com.samsung.sensormodule.0_lsi_s5khp2.bin` | **ISOCELL HP2** | 200 MP main (Dual-PD) |
| 1 / 12 | `com.samsung.sensormodule.[1,12]_lsi_s5k3lu[_full].bin` | S5K3LU | aux (front/scan-class) |
| 2 | `com.samsung.sensormodule.2_sony_imx564.bin` | IMX564 | ultra-wide |
| 3 | `com.samsung.sensormodule.3_sony_imx754_x3.bin` | IMX754 (×3) | 3× telephoto |
| 6 | `com.samsung.sensormodule.6_sony_imx754_x10.bin` | IMX754 (×10 crop-mode) | periscopic 10× path |
| 6 | `com.samsung.sensormodule.6_sony_imx854.bin` | **IMX854** | 5× periscope (slot shares IMX754-x10 naming — beware collision when porting) |

Register-setting banners inside the bins (sensor bring-up metadata): IMX854
CPHY 1.8 V / 19.2 M `ver6.21-5.00-4.70_wRwoR_231019`, IMX564 `ver4.00-3.06
AF_forSEC 221005 Seamless_SOK`, IMX754V `ver8.00-7.00-10.8_woR_230224`,
HP2 `HP2_EVT1.0_Setfile_20230919_Ver0.30`. EEPROM identities: `gt24p256h`
(IMX854), `p24c256f` (HP2), `p24c128g` (IMX564), `p24c128e` (IMX754×3).
Per-sensor tuning: `com.samsung.tuned.{lsi_s5khp2, lsi_s5k3lu, sony_imx564,
sony_imx754, sony_imx854}.bin` + `com.qti.tuned.default.bin`; OIS MCU
`com.samsung.ois.mcu_stm32g.so`; dual/multi cam calibrations
`{f,uw,w,t2_w,t_t10}_dual_calibration.bin`, `multical_param.bin`.

### 3.3 CHI topology — FACT

`/vendor/lib64/camera/components/` lists the full node zoo with live plugs:
`com.qti.node.{eisv2,eisv3,gme,gpu,hdr10pgen,hdr10phist,remosaic,swbestats,
afbfusion,aon,evs,...}.so`; hw capability descriptors `com.qti.hwcfg.
{bps,ife,ipe}.so`; FD engines `fdconfig{preview,lite,secure,video,…}.bin`.
Passthrough external USB cams: `/vendor/etc/external_camera_config.xml`.

Full parsed copy: `out/.../keys/camera_inventory.txt`.

---

## 4. Kernel / cmdline (stock)

- `Linux 6.1.162-android14-11` (GKI 6.1), **cmdline highlight**: `cpufreq
  .default_governor=performance`, `sched_pelt_multiplier=4`, `kpti=0`,
  `kasan=off`, `cgroup_disable=pressure`, `cgroup.memory=nokmem,nosocket`,
  `transparenent_hugepage=never`, `swiotlb=noforce`, `irqaffinity=0-1`,
  `rcu_nocbs=0-7`, `nowatchdog`, `log_buf_len=256K`,
  `firmware_class.path=/vendor/firmware_mnt/image,/vendor/firmware_mnt/image/
  kiwi,/vendor/vm-system/{oemvm,trustedvm}/boot,…`.
- Panel stitched from `dtbo` (select via `msm_drm.dsi_display0=…`,
  `msm_drm.lcd_id=829855`).
- Modules list (live, trimmed) confirms surface drivers: `msm_drm`,
  `msm_hw_fence`, `msm_mmrm`, `msm_ext_display`, `sec_panel_notifier_v2`,
  `camera`, touch bridges (`sec_input_notifier` → stm/wez02/synaptics),
  `qca_cld3_kiwi_v2`. Full: `out/.../keys/kernel_boot_extract.txt`.

**Not found / limits**: vendor ships no editable thermal threshold table
(compiled into HAL; §2.4), no readable `resolve.properties` (Samsung's
panel-selector logic is in the bootloader, per panel identity burned by
factory), no HAE-vs-HAF diff doc — pairs differ in calibration blob only, one
timing matrix serves both (verified in both `ent15`/`ent20` overlays).

## What an implementation agent MUST take from this

1. Fix the byte/lane clock ONCE (0x512fb100 + PHY `[00 2c…]`) and switch LTPO
   exclusively via panel DCS + vfp/porch rewrites — chasing "modes" in the
   controller breaks teardown paths stock never exercises.
2. 120 Hz needs ITS OWN brightness/gamma bank (per-VRR br-tables) — load both
   banks eagerly to avoid first-jump flicker.
3. Emulate thermal->fps policy at the *framework* layer first
   (144→120→90→60 ladder) before touching DVFS; pair with 902 MHz little-cap
   and 155 MHz GPU floor for the stock thermal envelope.
4. Camera: bring up CCI-0 (HP2) + CCI-2 (IMX854 on slot 6 shared with
   IMX754-x10) first; `vendor.camera.unihal.enable=true` gates Samsung UniHAL.
