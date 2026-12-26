# oneios-gui: OneiOS Studio

A desktop companion for `oneios-tool` and OneiOS's host scripts, for **Samsung / OneOS** phones (S24 Ultra, S25,
S26, A56) and **Android One / Project Treble** phones (Mi A3 `laurel_sprout`: standalone Treble Boot and the slot `_b`
GSI). It is built on [Rune](https://github.com/anomalyco/rune), Anomaly's GPU UI toolkit (`rune`, `rune-kit`,
`rune-theme-opencode`), and looks and behaves like OpenCode Desktop, whose components it adapts (see
[Credits](#credits)).

`tools/oneios-gui/` is a standalone Cargo package (its own `[workspace]`, lockfile and `target/`), separate from
`tools/oneios-tool/Cargo.toml`, so the CLI's dependencies and its no-`preserve_order` rule are untouched.

## The window

OpenCode Desktop's shell: a 44 pt title bar and a 240 pt sidebar on the deep backdrop, and the page in one raised
frame with 10 pt corners, inset 8 pt from the window's edges.

- **Title bar:** sidebar toggle, the connected phone's **mode badge** (one colour per mode everywhere: green
  `Treble Boot (iOS)` when `ro.oneios.treble.standalone=1`, blue `Samsung / OneOS`, purple `Treble / Android One`
  while Android runs, amber `Fastboot`), its xnuhost PID or "xnuhost idle", then the command palette, console and
  appearance buttons.
- **Sidebar:** the five pages as 28 pt rows (their `Ctrl` keycaps fade in on hover, a green dot marks a live log
  stream), the connected devices (click to make one active, Rescan beside the heading), and the repo path.
- **Pages** (one 48 pt header each, with breadcrumbs and the page's actions):
  1. **Home:** a card that says, in one sentence, what the phone is doing and what to press next, with that action as
     the one prominent button (Switch to iOS, Follow live xnuhost.log, Run hardware probe, ...); the phone's serial,
     SoC, slot, root and log count; the Samsung and Treble workflows as steps; the newest phone and saved logs.
  2. **Samsung / OneOS:** Switch to iOS (optional `--version-code`), Return to One UI, status, checksums, image check,
     display restart and `phone pull-log`; `phone stage runtime|runtime-asis` and `phone manifest DIR --stage`;
     `oneios-tool app install|stage-scripts|version|doctor`; the `xnuhost.conf` switch table (`phone conf
     show|set|unset|clear` and `oneios-tool switches --json`), filterable, one click per value.
  3. **Treble / Android One:** a live card (mode, slot, xnuhost) with telemetry, follow and pull; then four numbered
     steps: hardware probe (`phone hw`, `bridgectl treble`, `a64 selftest`), the non-PAC A64 table (`a64 lower`, stage
     to `config/a64-patch-table.bin`), the standalone launcher (`scripts/phone/treble-standalone.sh`
     start|stop|status), and the slot `_b` GSI (`scripts/treble/build-gsi.sh`), whose writes stay disabled until
     **Arm slot _b writes** is on (`--reboot` is a second switch, off by default; `export-img` is read-only and always
     available).
  4. **Build:** one-click `oneios-tool build all` (fetch, kernel, Metal RT/camera/sapd/FairPlay, runtime package,
     and image), or individual `oneios-tool build runtime`, kernel/prelink, image and OneOS APK actions, plus the fast host tests
     (`runtime/host-tests.sh` without `QEMU=1`, `kernel/tests/host.sh`, `cargo test` for oneios-tool); each row shows
     its last status and the running build's phase, completed work, measured speed, ETA or elapsed time. The same
     live progress appears in the console drawer.
  5. **Logs:** a 280 pt file panel (the phone's logs from `/data/local/tmp/oneios/logs/` and `session/`, each with
     follow on click and a Pull button; quick streams for `xnuhost`, `ioslog`, `dmesg`, `display`, `treble-init`; the saved logs
     under `out/session-logs/` and `out/logs/`; open any path) beside the log viewer: state (LIVE, FILE, ...), source
     and line counts, Save snapshot, **Copy selected / Copy shown / Copy all** and **Bug report** (Markdown, copied);
     search and the filter chips (All, Errors, GPU, Display, CPU/Perf, Non-PAC, Input) with live counts; Follow; the
     analyzers (`oneios-tool log summary|timeline|gpu|cpu|display|perf|stacks|panic`, and `phone pull-log` plus
     `Live iOS log` via `phone pull-log --live` and `ioslog health|keyboard|haptics`); a click selects a line, Shift+click a range.
- **Console drawer** (`Ctrl+J`): the phone/hub command's or the build's output, with Stop, Copy and Clear.
- **Notifications** stack at the bottom right and go by themselves (errors stay longer).

## Shortcuts

`mod` is Ctrl on Linux and Windows, Cmd on macOS (Rune's `Chord`).

| Shortcut | Action |
|---|---|
| `mod+1` .. `mod+5` | Home, Samsung / OneOS, Treble / Android One, Build, Logs |
| `mod+k` | Command palette (arrows and Enter, or click; Esc closes) |
| `mod+b` | Sidebar |
| `mod+j` | Console drawer |
| `mod+r` | Rescan ADB / Fastboot devices and the logs |
| `mod+shift+t` | Dark or light (follows the system until changed) |
| `escape` | Close the palette |

The bindings are the `SHORTCUTS` table in `src/ui/mod.rs`; a unit test parses every one.

## Performance

- **Nothing blocks the UI thread.** Device scans, `discover_session_logs`, opening and classifying a log file
  (`logs::load_log_file`), saving a snapshot, pulling a phone log, reading `xnuhost.conf` and the switch catalog all run
  on worker threads, which send a message and wake the window; `poll` drains them once a frame.
- **Streams are batched off the UI thread.** Each command or live log has one forwarder thread that drains up to
  1,024 events at a time; live log lines are classified there (`LogEntry::parse`), so the UI thread only appends.
- **No per-frame log scans.** The filtered rows and chip counts (`logs::LogView`) are updated as lines arrive
  (`append`), as the 30,000-line cap drops old lines (`drop_front`), and rebuilt only when the filter or the search text
  changes. Search matching allocates nothing (`contains_ignore_ascii_case`).
- **Only visible rows exist.** The log viewer and the consoles are Rune `virtual_rows` lists keyed by line number,
  appended without rekeying (`virtual_rows_append_only`) and rekeyed only when the view is replaced
  (`virtual_rows_version`). A log line's text is an `Arc<str>`: snapshots, copies and the bug report share it.
- **Rune redraws without re-running views:** hover, press and scrolling are handled by the runtime; a view runs only
  when state changes.

## Build, test, run

Rune needs the Linux desktop libraries for Vulkan, Wayland or X11 and fontconfig (`vulkan-loader`, `wayland`,
`libxkbcommon`, `libx11`, `libxcb`, `fontconfig`, `freetype2`). The first build fetches Rune from git (with Rune's
patched `winit`, `wgpu-hal`, `naga`, `sctk-adwaita`, `parley_engine` and AccessKit crates, as Rune requires).

```sh
cargo test   --manifest-path tools/oneios-gui/Cargo.toml
cargo clippy --manifest-path tools/oneios-gui/Cargo.toml --all-targets -- -D warnings
cargo build  --manifest-path tools/oneios-gui/Cargo.toml --release
./tools/oneios-gui/target/release/oneios-gui
```

### Release builds for Linux, Windows and macOS (from Linux)

`tools/oneios-gui/cross-build.sh [VERSION] [linux] [windows] [macos]` builds every target at once from the build
laptop. Each target gets its own `target-<name>/` folder, so the builds run in parallel. The results go to
`out/gui-release/VERSION/`: the Linux x86_64 `.tar.zst`, the Windows x86_64 `.zip`, a universal macOS (arm64 +
x86_64, merged with `lipo`) `.tar.zst`, and `SHA256SUMS`. Each target's log is `logs/<target>.log`.

- **Windows** is linked with MinGW-w64 (`x86_64-w64-mingw32-gcc`; `rustup target add x86_64-pc-windows-gnu`).
- **macOS** is cross-built the way the `macos_helios300` kexts are:
  - clang with `-isysroot` on xtool's `MacOSX26.5.sdk` (`xtool sdk`; override with `ONEIOS_MACOS_SDK`);
  - Apple's ld64 and lipo from cctools-port (`~/.local/share/helios300-cross/cctools`; override with `ONEIOS_CCTOOLS`);
  - `rustup target add aarch64-apple-darwin x86_64-apple-darwin`;
  - deployment target `ONEIOS_MACOS_MIN` (default 11.0).

The SDK stays on the build machine. The binaries are neither signed nor notarized, so on macOS the first start needs
right-click, Open.

`oneios-gui` finds the repository (or `ONEIOS_REPO`) and `oneios-tool` (`$ONEIOS_TOOL`,
`tools/oneios-tool/target/release/oneios-tool`, `PATH`, or a `cargo run` fallback).

## Layout of the code

| File | What |
|---|---|
| `src/device.rs` | ADB / Fastboot detection and classification, live `pidof xnuhost`, the phone's log inventory |
| `src/commands.rs` | Every `oneios-tool` / script invocation, live `phone log --follow`, the direct fallback and `dmesg` |
| `src/logs.rs` | Log classification, `LogView`, file loading, pulls, snapshots, the Markdown bug report |
| `src/conf.rs`, `src/paths.rs`, `src/runner.rs` | `xnuhost.conf` parsing, repo paths and `HOSTED_OUT` validation, the streaming runner with cancel |
| `src/ui/mod.rs` | State, worker messages, `poll`, shortcuts, actions |
| `src/ui/pal.rs`, `src/ui/widgets.rs` | OpenCode's tokens and components (adapted, see below) |
| `src/ui/shell.rs` | Window, title bar, sidebar, frame, drawer, toasts, command palette |
| `src/ui/{home,samsung,treble,build,logs,console}.rs` | The pages and the virtualized console |
| `assets/opencode-theme.json` | OpenCode Desktop's tokens, vendored unchanged |

## Credits

OneiOS Studio adapts code and design from [`anomalyco/opencode-rune`](https://github.com/anomalyco/opencode-rune)
(MIT License, Copyright (c) 2026 Anomaly) and runs on [`anomalyco/rune`](https://github.com/anomalyco/rune) (MIT,
Copyright (c) Anomaly), pinned at rev `45e2375524e64ba4b45ea3f1800056c8a6774f91`, the rev opencode-rune pins:

- `assets/opencode-theme.json`: opencode-rune `apps/desktop/assets/theme.json`, unchanged.
- `src/ui/pal.rs`: from `crates/opencode-ui/src/palette.rs` (`Pal` fields, `build()`'s token mapping, `elevation()`,
  `Elevate`, `ring_out`), `style.rs` and `widgets.rs` (the `UI`, `UI_MED`, `UI_SMALL`, `BODY`, `H1`, `H2`, `CODE`
  styles).
- `src/ui/widgets.rs`: `widgets.rs` (`button`, `badge`, `status_row`, `status_dot`, `modal`),
  `panel_chrome.rs` (`sidebar_header`, `filter_field_frame`, `tree_row_in`), `keymap/view.rs` (`chips`),
  `toast/view.rs` (`card`, `frame`), and opencode-rune's desktop shell: `shell/view/titlebar.rs` (`nav_button`),
  `sidebar.rs` (`action_row`), `sidebar/rows.rs` (`section_title`, `group_header`), `header.rs` (crumbs and `slash`),
  `home.rs` (`list_row`, `no_server_home`'s card, `empty`) and `mod.rs` (the raised session frame).
- `src/ui/shell.rs`: the window grammar of `shell/view/mod.rs`, `chrome.rs`, `titlebar.rs` and `sidebar.rs`
  (`TITLEBAR_H`, `SIDEBAR_W`, `INSET_START` / `INSET_END`, the 8 pt frame inset) and the toast placement of
  `toast/view.rs`.
