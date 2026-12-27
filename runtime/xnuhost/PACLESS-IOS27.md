# iOS 27 hosted mode on CPUs without pointer authentication (PAC)

Status: study plus prototype, 2026-12-11. Branch `pacless` (local, from asoft-hosted af739c6), directory `engine/runtime/xnuhost`.

## Verdict

Doable, and most of it is already built. PAC is made plain: every `pac*` is a nop, every `aut*`/`xpac*` the identity, `braa/blraa/retaa` plain `br/blr/ret`, `ldraa` a plain load, `pacga` an `eor`. This is exactly what an Armv8.3 core does with all keys disabled, so the semantics are known. 99.99997 percent of the non-HINT PAC words can be rewritten in place, one word for one word. What is left (one `ldraa` in the whole cache, JIT output, anything written at run time) goes to a SIGILL emulator, also built.

What is not proven: a boot on real PAC-less hardware, and user space on a PAC-less host past the first processes (see "What needs a phone" and "Risks").

## 1. The problem, measured (tools/depac/pacscan)

HINT-space PAC (`paciasp`, `autiasp`, `pacibsp`, `xpaclri` ...) already runs as a nop on a plain core and is left alone. Only the non-HINT forms trap.

| Binary | code words | PAC words a plain CPU cannot run |
|---|---|---|
| dyld shared cache, iOS 27 iPhone (4696 images, 81 files) | 905,237,559 | 32,514,710 (3.59 %) |
| kernel.kc, Dec 6 kit (135 images) | 7,788,017 | 429,610 (5.52 %) |
| xnu.macho (kernel only) | 2,539,256 | 67,272 (2.65 %) |
| launchd | 96,408 | 2,400 |

Shared cache by class: pac* 8.58 M, aut* 6.26 M, xpac* 1.87 M, pacga 728, braa/brab(z) 0.83 M, blraa/blrab(z) 8.24 M, retaa/b 6.74 M, ldraa/b 22 words, eret 0. LDAPR (Armv8.3 RCpc, not PAC but a PAC-less Armv8.2 core lacks it): 164 k, rewritten to LDAR. Other gaps, counted and not handled: fjcvtzs 1,141, fcmla 9,035, fcadd 16,239, ldapur/stlur 14. Only one word in the whole cache has no one-word rewrite (an out-of-range `ldraa`).

Where signed pointers live in data: the kernel's own chained fixups (patch 0001 `hosted_apply_chained_fixups` signs with `__builtin_ptrauth_sign_unauthenticated`, which becomes a nop once the code is rewritten) and user space's authenticated pointers in the cache (vtables, ObjC isa, GOT). User space already runs with user PAC off on narrow hosts (patch 0027 `hosted_user_pac_off`, boot arg `oneios-user-pac=0`): the kernel signs nothing it hands to user code, and `prctl(PR_PAC_SET_ENABLED_KEYS)` turns the keys off. That model (all pointers plain) is the one already proven on the S25. The stub ignores a failing prctl.

### Data in executable segments (the main hazard)

Whole `__TEXT` of a cache image is mapped r-x, and the kernel's text fixup works per page. The cache has 188.9 M words (720 MB) in non-code sections of executable segments; 10,330 of them look like PAC instructions (`__const` 6,798, `gcc_except_tab` 1,751, `swift5_typeref` 1,699, `__cstring` 10 ...). A rewrite by word pattern over a whole page would corrupt those. So the rewrite needs a code-range map: section ranges, about 12 k ranges for the cache, built from the Mach-O headers.

## 2. Routes

| | (a) rewrite before it runs | (b) SIGILL emulation only | (c) mix |
|---|---|---|---|
| Kernel and kexts | in memory at load, before the first instruction | 430 k trapping words, kernel on every call: too slow | a |
| User code | at the page's first executable entry (existing hook) | 32 M words in the cache; a trap costs a signal round trip (microseconds) and PAC code is in every call | a |
| JIT / runtime code | impossible (not file-backed) | the only way | b |
| Code signature, trust cache | not touched if done after validation (below) | not touched | same |
| Speed | free at run time, 1.3 us per 4 KiB page at the entry | slow | a |

Choice: (c), with (a) as the main path and (b) as the net for the leftovers and JIT.

Offline rewriting of the cache or binaries (what `pacscan --rewrite` can do, 11 s for the whole cache) is not the way: it changes the page hashes and the trust caches no longer match. It is useful only as a test.

Why the in-kernel hook is safe: kernel patch 0025 (`hosted_text_fix_page`) calls `xh_text_fixup()` once per file-backed page when it first enters with `VM_PROT_EXECUTE`, after the code-signature check, and `hosted_text_original()` hands the original words to any later hash. xnuhost already rewrites `mrs TPIDR*` and `svc` there. The depac rewrite is one more case in that same function.

Corecrypto's FIPS seal: `com.apple.kec.corecrypto` (and `com.apple.kernel`, and `libcorecrypto.dylib` in the cache) hash their own `__TEXT,__text` with HMAC-SHA256 (key one zero byte) and compare with `__TEXT,__fips_hmacs`. A rewritten kext panicked with "FIPS Kernel POST Failed (-2074)" (seen in the first PAC-less boots). Fix, built: `depac_seal.c` computes the same HMAC, and `xh_depac_macho` makes the seal again after the rewrite, if the seal was good before. For `libcorecrypto.dylib` in the cache, `pacscan` prints the `text-fixup=` line that patches the stored hash (the existing `text-fixup` config key carries it; the key length limit was raised to 256).

## 3. Design (what is in the branch)

- `src/depac.c/.h`: classify, rewrite (`depac_rewrite`, `depac_rewrite_code`) and emulate (`depac_emulate`) every PAC class plus LDAPR. Freestanding, so the task stub can include it.
- `src/depac_seal.c`: SHA-256, HMAC for the FIPS seal.
- `src/depac_macho.c`: `xh_depac_macho()` rewrites a thin MH_EXECUTE or an MH_FILESET kernel collection in memory, then re-seals the kexts that have a seal.
- `src/insn.c`: `xh_text_fixup` also rewrites PAC words when `xh_text_fixup_depac` is set.
- `src/sysreg.c` and `stub/stub.c`: SIGILL on a PAC word is emulated (kernel side and task side), then execution goes on at the next instruction.
- `src/main.c`, `config.c`: `depac=auto|on|off`. Auto turns it on when the host has no PAC (probe of the auxv/ID registers or no `XH_FEATURE_PAC`). It also adds `oneios-user-pac=0` to the boot args. The arm64e-without-PAC refusal is lifted when depac is on.
- `tools/depac/pacscan`: offline scanner (any Mach-O, kernel collection, dyld cache) and rewriter; `check_llvm.py` and `smoke.sh` are the tests.

## 4. Tests run

- Differential test against `llvm-objdump` (arm64e, all extensions): 2,000,000 words, 233,601 PAC and 58,219 LDAPR words found, 223,894 rewritten, 67,926 left for the emulator (random `ldraa` operands out of range), 0 disagreements.
- Rewritten cache (35 subcache files, 4.3 GB) and kernel.kc re-scan to 0 PAC words (the cache keeps its one `ldraa`).
- Smoke program (static aarch64 ELF in `tools/depac/smoke_*`, under qemu-user): the original on a PAC CPU, the same program rewritten at run time (57 words rewritten, 2 emulated) and the same program with everything emulated from SIGILL (55) print the same output. On `cortex-a53` the original is killed by SIGILL, as it must be.
- xnuhost host tests: 20,552 checks (new ones for classes, rewrite words, emulation, a synthetic Mach-O, SHA-256 and HMAC known answers, config), 2 failures that are identical on the unmodified baseline (`patch && ours`). The NDK build of `xnuhost` and the stub (8.4 KB, no PAC words inside) build.
- Real kernel under qemu-user 11.1.3, PAC-less CPU (`cortex-a710,pauth=off`; `-cpu max` is unusable here, it fails in the kernel for unrelated reasons): `--selftest` reports "PAC no", depac turns on, kernel rewritten in memory (426,772 words, 0 left to the emulator), and the guest boots through the kernel, mounts, starts launchd and its early boot tasks, the cache hashing and text fixups. The first PAC-less boots stopped at the FIPS seal; with the seal re-made, that panic is gone (the run in `depac-a710off2` was past that point when this was written). The control (`cortex-a710`, PAC on) boots the same way.
- Cost: 1.26 us per 4 KiB page (3.2 GB/s) for the rewrite at page entry, so the iOS 27 working set (a few hundred MB) costs well under a second.

## 5. Work still to do

1. Code-range map for the page fixup (Mach-O section parse at exec, or a per-image range list); until it is there `xh_text_fixup_depac` must stay off for the cache. About 3 days. This is the main correctness item.
2. Seal fix-ups for `libcorecrypto.dylib` in the cache and any other sealed image; check the cache's own seal for the stubbed images. 1 day.
3. The kernel patch side: confirm that `hosted_text_fix_page` is called for the PAC rewrite with the same original-words bookkeeping when more than a few words per page change (today a few per page; up to 1,000 here). 1 to 2 days.
4. Leftovers: LDAPR-class gaps already done; fjcvtzs (1,141 words), fcmla/fcadd (25 k words) need emulation, if the target core lacks FEAT_JSCVT or FEAT_FCMA. Armv8.2 PAC-less cores are the A75/A76/A77-class: JSCVT and FCMA are Armv8.3, so they are missing. 3 days for a SIMD/FP emulator; the words are mostly in a few media libraries.
5. JIT: JavaScriptCore emits PAC at run time. Either emulate from SIGILL (slow for hot code) or turn the JIT off for these hosts. Needs a decision; Safari/WebKit speed depends on it.
6. App side: `HostedSelftest.java` refuses phones without PAC; it must accept them when depac applies and check LSE and the crypto extension (FIPS needs the AES/SHA2 instructions).
7. Phone runs, see below. 3 to 5 days with debugging.

Total: about 3 weeks for one person to a first usable boot on a PAC-less phone, 1 to 2 more for speed.

## 6. Risks

- Data in text pages (above): if the map is wrong, silent corruption of constants, exception tables and Swift type data. A boundary page that holds code and data stays a small residual risk; fix by entering read faults without X and upgrading on the exec fault.
- Every sealed image needs its seal fixed; a missed one panics the kernel or aborts a process at start.
- JIT speed, and any other generated code (Rosetta-like paths, trampolines made by dyld).
- Cores without PAC are also old: no FEAT_LSE2/LRCPC2/JSCVT/FCMA, sometimes no crypto extension (A76 and N1 in qemu lack it and fail the FIPS POST on that alone), small TLB and cache. Speed on them is unknown.
- The kernel's fixups sign with `ptrauth_sign_unauthenticated`; after rewriting they are nops. Anything that compares a signed value to a stored signed value on the kernel side is unchanged (both plain). A signature carried across processes (a task with PAC on and a task with it off) would not match: all tasks must run the same way.
- Not tested on a real PAC-less device.

## 7. What needs a phone (for the lead; I did not touch any)

All steps use a phone that has PAC (the S25) to run the PAC-less path, which is the point: depac=on is the same code path.

1. Smoke program: `adb push /tmp/depac-smoke /data/local/tmp/` (smoke.sh in WSL leaves that static ELF), then `adb shell /data/local/tmp/depac-smoke`, `... depac-smoke rewrite`, `... depac-smoke trap`. All three must print the same lines (signauth, strip, braa, ... ldapr). On the S25 the first mode also checks the PAC path.
2. xnuhost with depac forced: run the usual rootless hosted start with `depac=on` in the xnuhost config (the key is new). Expected log: "depac: on" and "the kernel image rewritten in memory: N instructions". Compare boot time and the first launchd lines with a normal start.
3. Same with user pages rewritten (needs item 1 of the work list); compare the time to Home.
4. For a real PAC-less phone (any pre-2019 Armv8.2 SoC with the crypto extension): run `xnuhost --selftest` first; it should report "PAC no" and "depac: on".
