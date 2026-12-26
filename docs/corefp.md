# The FairPlay kit on a staged image set (Apple Music's libCoreFP.so, from the phone)

Owner: corefp. Code: `tools/oneios-tool/crates/oneios-corefp/src/{unpack,elf,deps,patch,place}.rs`,
`tools/oneios-tool/crates/oneios-tool/src/build_fairplay.rs`; the phone's root verb
`app/app-android/app/src/full/assets/root/oneios_root.sh` (`corefp-place`); the app's screen is
`OneiosCorefp` + `OneiosJob.placeCorefp` — the iOS 27 page's menu, "Put Apple Music's FairPlay kit into
the image". Kernel: `kernel/patches/oneios-hosted/fairplay` (series 0118), hosted 0124. Runtime: the boot
addon's `liboneios-fairplay.dylib` companion (PR #208, [sapd.md](sapd.md)).

## What this is, in one paragraph

Apple ships its CoreFoundation port ("CoreFP") inside **Apple Music for Android** as
`lib/arm64-v8a/libCoreFP.so` and its siblings. It is an ARM64 **Android ELF** importing only bionic libc
(`__errno`, `malloc`, `dlopen`, ...; `corefp deps`), and it holds **no FairPlay key code**. The FairPlay
channel on OneiOS is two other pieces: the kernel's software **FairPlayIOKit** bridge (series 0118, default
on, `oneios-fairplay=1`: `fairplayd` finds the service and its IOKit channel completes instead of hanging)
and the **`liboneios-fairplay.dylib`** companion that hosted 0124 injects into `fairplayd.H2` (the runtime's
boot addon carries it). The libCoreFP.so set is the **audit artifact** of the FairPlayIOKit selector map a
staged boot prints (`oneios-fairplay: selector N from NAME`), and the package a phone-side tool can check
against. This kit places it into the image set so the record is on the phone, whatever put the set there; it
adds nothing iOS loads at boot.

The honest boundary is unchanged from [userland.md](userland.md) 4a and [sapd.md](sapd.md): the DRM key and
attestation operations (content keys, playback licenses, Secure Enclave attestation, a purchase bypass) need
Apple's server-issued keys for a recognised device — no Apple device key, no SEP — so they stay refused
(`0xe00002c7`, logged). A working channel and the software device-identity surface are the claim.

## The two ways to place it

| Where the set is | Command | What it reads |
|---|---|---|
| A PC checkout | `oneios-tool build image … --patch-fairplay` (make-image), or `oneios-tool image fairplay-patch SET` on an already-built set ([image-format.md](image-format.md) 6) | a local extracted set in `inputs/corefp` or `out/corefp`, or an APK/XAPK given with `--libs` |
| **The phone** (a staged set in `/data/local/tmp/oneios/image`) | the app: iOS 27's menu → **Put Apple Music's FairPlay kit into the image**; or `oneios_root.sh corefp-place APK` | the **installed Apple Music package** on the phone (the app reads its base APK from `PackageManager`) |

The phone path calls the staged runtime's `oneios-tool image corefp-place` (`crates/oneios-corefp/src/place.rs`),
which writes **only into an empty `DIR`** (root makes `$STAGE/cp/out`): `overlay/userland/corefp/lib/arm64-v8a/*.so`,
the `corefp.json` record, a `STAGED.txt` note, and `manifest.json` — the staged set's manifest with one
`{"path","size","sha256","role":"overlay"}` entry per new file. It prints one `@@COREFP file: PATH SHA256 BYTES`
line per file and the last line `@@COREFP placed: N files; manifest.json SHA BYTES; CoreFP SHA`; a package with
no `libCoreFP.so` is `@@COREFP none: WHY` (status 0, `DIR` left empty) and a fault is `@@COREFP error: WHY`
(status 1). A **readable** package that simply holds no `libCoreFP.so` is the `none`; a corrupt APK, a member
that will not open, or a failed write is the `error` (status 1), so the app can say "retry" rather than "no
library here". The extraction folder in `/tmp` is removed when the run ends, success or failure. Root checks
every file line against the file on disk, refuses anything it did not name, moves the
files into `image/overlay/userland/corefp/`, and rewrites `image.sha256`, `image.ids` and `manifest.json`
**atomically** — so a state between the moves fails the switch's own preflight rather than booting half-placed.
It never touches the kernel, `kernel.prev/`, or the runtime.

The APK input is the package's **base APK** (a split install keeps `libCoreFP.so` in it); the image's build is
read only, and a set the kit is not for is left as it was. A second run replaces each entry rather than
duplicating it.

## What a phone must show

After the place the set passes the switch's check (`oneios_root.sh status` → `image: manifest.json and the n
files it lists agree`; the preflight hashes every file). The kit itself changes nothing a running iOS loads,
so the boot check is the existing one, from a session's log (`oneios-tool corefp boot LOG`, or
`phone pull-log`): `oneios-fairplay: FairPlayIOKit started in software: ...`, then the selector lines, and the
report free of `fairplayd`'s `error = 3` and the lockdownd/accountsd hang. The kit's own files are only read by
a tool that asks for them.

`oneios-tool image patches --stage /data/local/tmp/oneios` reports the same three facts without a boot:
`kernel-fairplay` (the staged `image/kernel.kc` names `oneios-fairplay`), `shim-fairplay`
(`addons/liboneios-fairplay.dylib` is in the add-on in play and, for the image set's own sidecar, its CDHash is
in `overlay/userland/owner-trust.json`) and `corefp-kit` (`image/manifest.json` lists entries under
`overlay/userland/corefp/` and those files are staged).

## Tested, and not

Host-tested (`cargo test -p oneios-corefp`, and the app's
`OneiosScriptTest.corefpPlacePutsTheKitIntoTheStagedSetAndTheSetStillHolds` under `/bin/sh` and the other sh
shells): the extraction from the **real Apple Music 7.1.0-beta package** (`inputs/corefp/apple-music.apkm`,
25 `.so` files, the record's `libCoreFP.so` SHA-256), the manifest merge (an existing entry replaced, not
duplicated), the exact `@@COREFP` lines, and the root verb's refuse-and-leave-as-it-was cases (a stray file, a
wrong SHA-256, an older tool, a failing tool, `none`). `tools/oneios-tool/tests/corefp/run.sh` adds eight
`corefp-place` checks. **Not** run on a phone through this app path yet: the Mac drives the phone boot. Nothing
is distributed: the `.so` set stays Apple's, git-ignored on a PC, and the kit is placed from whatever the phone
already installed.
