# ARM64 `arm64e` -> `arm64` (ARMv8.0) Lowering (`oneios-tool a64`)

How OneiOS lowers `arm64e` iOS 26/27 userland Mach-O binaries and split dyld shared caches down to non-PAC ARMv8.0
(`arm64`) for older Qualcomm, MediaTek, and Exynos Project Treble devices (such as Xiaomi Mi A3 `laurel_sprout` /
SM6125), while leaving Galaxy S24 Ultra (`arm64e`, full hardware PAC/LSE/RCpc) defaults untouched.

- Source provenance: ported from [`akshaynexus/iOSPlus10`](https://github.com/akshaynexus/iOSPlus10) (`tools/op10tool/src/`,
  branch `laurel-sprout`, MIT license) into [`tools/oneios-tool/crates/oneios-a64/`](../tools/oneios-tool/crates/oneios-a64/).
- Project Treble hardware backend: [treble.md](treble.md)
- Host tool reference: [tools/oneios-tool/README.md](../tools/oneios-tool/README.md)

## 1. Why Lowering Is Needed on ARMv8.0–8.2 Treble Hardware

Modern iOS 26/27 userlands ship exclusively as `arm64e` binaries and split `dyld_shared_cache_arm64e` caches compiled for
Apple Silicon (FEAT_PAuth, FEAT_LSE, FEAT_LRCPC / LRCPC2, FEAT_FP16, FEAT_DIT, FEAT_SB). Newer Android flagships such
as the Galaxy S24 Ultra (Snapdragon 8 Gen 3, ARMv9.2) execute these instructions natively.

Older Project Treble phones with ARMv8.0–8.2 CPUs (for example Cortex-A73 / Cortex-A53 / Kryo 260 on SM6125) lack
hardware PAC, LSE atomics, RCpc loads, and scalar FP16:

- **Hint-space PAC & BTI** (`paciasp`, `pacibsp`, `autiasp`, `autibsp`, `xpaclri`, `bti`): execute natively as `NOP` on
  ARMv8.0 and stay untouched.
- **Non-hint PAC** (`pacia`, `pacib`, `autia`, `autib`, `xpaci`, `xpacd`, `pacga`, `braa`/`brab`/`blraa`/`blrab`,
  `retaa`/`retab`, `ldraa`/`ldrab`) and **slide info v5 authenticated rebases**: trap with `SIGILL` or fail rebase on
  non-PAC hardware unless lowered.
- **FEAT_LRCPC / LRCPC2** (`ldapr*`, zero-offset `ldapur*`/`stlur*`) and **system barriers/registers** (`msr/mrs DIT`,
  `sb`): lower cleanly one-for-one to `ldar`/`stlr`, `nop`/`movz #0`, and `isb`.
- **FEAT_LSE atomics** (`cas`, `casp`, `swp`, `ldadd`, `ldclr`, `ldeor`, `ldset`, `ldsmax`, `ldsmin`, `ldumax`,
  `ldumin`) and **hot FEAT_FP16 scalar ops** (`fcmp`/`fcmpe Hn, Hm|#0.0`, `fmov Hd, #imm8`): lowered out-of-line to
  position-independent ARMv8.0 LL/SC or `fcvt`/`fcmp`/`fmov` trampolines placed in unused `r-x` zero slack (or
  explicitly approved `--dead-image` `__text`), eliminating millions of per-minute kernel `SIGILL` emulation traps.
- **`libobjc` method-cache bucket race**: on ARMv8.0, `ldp`/`stp` is only 64-bit single-copy atomic, not 128-bit atomic.
  With PAC removed, the two PAC-modifier `eor` instructions in `objc_msgSend`'s hit path are rewritten to
  `cbz x17, miss; nop` so a partially written bucket with `imp == 0` retries instead of jumping to `0`.

## 2. Safety & Determinism Guarantees

Every lowering pass in `oneios-a64` enforces strict safety invariants:

1. **Never in place**: `a64 lower` copies inputs into a fresh `--out` directory and refuses to overwrite an existing
   non-empty output directory.
2. **Code-proven rewrites only**: executable sections are analyzed with `LC_FUNCTION_STARTS`, control-flow walking, and
   `llvm-mc` decoding (`-mcpu=cortex-a73` vs full A-profile). Data-in-code islands next to undecodable words are never
   rewritten.
3. **Cache header protection**: dyld shared cache headers, mapping tables, and image/subcache tables are reserved so
   trampolines never overwrite header zero runs that dyld validates.
4. **Dead-image load-time code refusal**: any `--dead-image` candidate whose Mach-O contains non-empty initializer or
   `+load` sections (`__mod_init_func` / type `0x09`, `0x15`, `__init_offsets` / type `0x16`, `__objc_nlclslist`,
   `__objc_nlcatlist`) is refused, because dyld still executes load-time code if a live daemon links against it.
5. **Darwin 128-byte red-zone preservation**: every trampoline reserves a 176-byte stack frame (`TRAMP_FRAME = 176`:
   128-byte red zone + 48 bytes of spill slots), and live-`x30` sites route through a 4-word stub that saves `x30` at
   `[sp, #-144]!` below the red zone before calling the shared trampoline.
6. **Integrity resealing**:
   - `corecrypto` `__fips_hmacs` sections whose original HMAC-SHA256 matches the original `__text` are resealed over
     the lowered `__text` (pure-Rust RFC 2104 HMAC-SHA256 using `sha2`, zero extra crates).
   - Every Mach-O and dyld shared cache `CodeDirectory` is rehashed in place (or rebuilt at `--page-shift 12` for 4 KiB
     kernels), and lowered standalone Mach-Os update their `cpusubtype` (thin and fat header) to `CPU_SUBTYPE_ARM64_ALL`
     (`0`).

## 3. Commands

All commands live under `oneios-tool a64` (built with `cargo build --release --manifest-path tools/oneios-tool/Cargo.toml`):

```sh
# 1. Self-test LSE and FP16 trampolines under qemu-aarch64 (-cpu max vs -cpu cortex-a53)
oneios-tool a64 selftest
oneios-tool a64 selftest --words out/lower/lse-words.txt --out out/selftest

# 2. Census: count non-ARMv8.0 instructions, LSE forms, slack bytes, and slide info v5
oneios-tool a64 census \
  --cache inputs/dsc/dyld_shared_cache_arm64e \
  --root inputs/os-tree \
  --out out/a64-census

# 3. Lower a dyld shared cache and/or Mach-O tree (add --plan for a dry run)
oneios-tool a64 lower \
  --cache inputs/dsc/dyld_shared_cache_arm64e \
  --macho inputs/os-tree \
  --out out/a64-lowered \
  --rules all \
  --page-shift 0

# 3b. Emit a compact binary A64T v1 runtime page-patch sidecar table (zero-slack only; sealed APFS images stay untouched)
oneios-tool a64 lower \
  --cache out/ios27-cache/dyld_shared_cache_arm64e \
  --runtime-table out/a64-patch-table-24A446.bin

# 4. Independently verify every changed word, trampoline target, signature page, and slide chain
oneios-tool a64 verify \
  --orig inputs/dsc/dyld_shared_cache_arm64e \
  --lowered out/a64-lowered \
  --macho-orig inputs/os-tree

# 5. Run dyld + kernel preflight checks on a cache (prints per-subcache failure reasons)
oneios-tool a64 preflight --cache out/a64-lowered/dyld_shared_cache_arm64e
```

### Rule Flags (`--rules`)

Comma-separated subset of:

| Rule | Rewrites |
|---|---|
| `pac` | Non-hint PAC instructions (`pacia*`/`autia*`/`xpac*`/`pacga`/`braa*`/`blraa*`/`retaa*`/`ldraa*`) and `objc_msgSend` bucket-race guard |
| `rcpc` | `LDAPR*` -> `LDAR*`; zero-offset non-sign-extending `LDAPUR*`/`STLUR*` -> `LDAR*`/`STLR*` |
| `lse` | FEAT_LSE atomics (`cas`/`casp`/`swp`/`ldadd`/`ldclr`/`ldeor`/`ldset`/`ldsmax`/`ldsmin`/`ldumax`/`ldumin`) -> `bl` trampoline or `b` x30-saving stub |
| `fp16` | Scalar FP16 `fcmp`/`fcmpe` and `fmov Hd, #imm8` -> trampoline |
| `sysreg` | `msr/mrs DIT` -> `nop` / `movz #0`; `sb` -> `isb` |
| `slide` | dyld shared cache slide info v5 authenticated rebases -> plain rebases |
| `all` | Enables all six rules above (default) |

## 4. Verification Status

- **Offline lowering (`--out DIR`) (2026-11-30)**: **Host-tested only** (not yet booted on a non-PAC phone through
  OneiOS; Galaxy S24 Ultra defaults are completely untouched).
- **Runtime `A64T` v1 sidecar table (`--runtime-table FILE` + `non-pac-emu`) (2026-11-30, phone-booted on the Xiaomi Mi
  A3):** eliminates the need to modify sealed APFS `os.img`/`systemos.img` or weaken AMFI/trust caches. `oneios-tool a64
  lower --runtime-table` generates a ~24 MiB binary table keyed by SHA-256 of Apple's original 4 KiB pages (plus unslid
  VA for all-zero trampoline slack pages, reserving 16 KiB-aligned subcache preflight headers, standalone Mach-O headers, and
  `libcorecrypto` FIPS `__TEXT`). `xnuhost` auto-discovers `<stage>/config/a64-patch-table.bin` (or `--set a64-table=`)
  when `non-pac-emu` is active and applies LSE/FP16/`objc_msgSend` trampolines inside `user_text_fixup` and
  `on_user_task_map`, while the task stub (`stub/src/fp16.rs`) handles residual scalar FP16/`FJCVTZS` and
  `arm64_emu_a13.rs` covers remaining A13 ISA classes (`FCMA`, `FHM`, `DotProd`, `RDM`, `SHA3`, `AdvSIMD FP16`, `RCpc2`,
  `DIT`/`SB`). Standalone binaries keep their 16 KiB signed header run unrewritten (`note_signed_header_run`, skipping
  `MH_DYLIB_IN_CACHE` shared-cache dylibs). [laurel-sprout.md](laurel-sprout.md) 7, `docs/switches.md` `non-pac-emu` &
  `a64-table`.
- **Shared-cache dylib page 0 (2026-12-01, host-tested only, not booted):** page 0 of a dyld shared-cache dylib
  (`MH_DYLIB` + `MH_DYLIB_IN_CACHE`) has code right after its load commands. The table now lowers it past
  `32 + sizeofcmds` (`table::dsc_dylib_header_end_word`, which mirrors `xh_core::insn`) and never touches the header or
  load commands. It still puts no trampoline on any Mach-O header page. On the `24B156` cache, 103 such pages get edits
  (`87099 hash pages, 1569293 edits`, against 86994 and 1568273 before). Host test: `lower::tests::runtime_table_lowers_dsc_dylib_header_page_past_load_commands`.
  Evidence and the staging commands are in [laurel-sprout.md](laurel-sprout.md) 7, last part.
- **Host tests (`cargo test --manifest-path tools/oneios-tool/Cargo.toml -p oneios-a64`)**:
  - `a64::tests`: LSE, FP16 compare/move, LDAPR, PAC, hint space, `objc_msgSend` bucket race, control-flow walker, and
    `Rules::parse`.
  - `a64test::tests`: synthetic trampoline generation and full `qemu-aarch64` differential execution (`-cpu max` native
    vs `-cpu cortex-a53` lowered trampolines and x30 stubs across registers, `NZCV`, `FPSR`, 128-byte red zone, and
    memory).
  - `table::tests` & `lower::tests`: `A64T` v1 binary round-trip, malformed-table rejection, FIPS/Mach-O header
    exclusion, duplicate-hash deduplication & collision refusal, synthetic cache runtime-table byte-for-byte parity with
    offline `a64 lower`, RFC 4231 HMAC-SHA256 and FIPS 180-4 SHA-1 vectors, slide info v5 plain conversion, zero-slot
    allocation, dyld header preservation and `preflight` subcache diagnostics,
    `dead_image_with_load_time_code_is_refused`, branch reach limits, and full `llvm-mc`-backed synthetic Mach-O
    lowering + verification + determinism round-trip.
  - `lib::tests`: clap CLI parsing for all five `oneios-tool a64` subcommands.
- **Expected proof lines when later booted on a non-PAC ARMv8.0–8.2 Treble device**:
  - `oneios-tool a64 verify`: `Problems: none`, `new code: invalid on cortex-a73 | 0`, `slide auth entries left | 0`,
    `signature pages that do not match | 0`, `dyld preflight: files that fail | 0`.
  - `oneios-tool a64 preflight`: `dyld preflight: N of N files pass`.
  - On-device boot (`xnuhost.log` / `ioslog`): dyld maps all lowered subcaches with no `SIGILL` on PAC/LSE/RCpc sites.
