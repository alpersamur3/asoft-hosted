# Phone staging flow: a published release to a running iOS session

This runbook takes a published release (`vX.Y.Z`) to a booted iOS session on the Galaxy S24 Ultra (`SM-S928B`, KernelSU)
from the Mac, without the app's buttons. Every command below ran end to end on 2026-11-29 for `v0.1.49` (`fe85b695`)
on phone `R5CX315X6FT`, OneOS app `0.5.100` (versionCode 229), image set iOS 27.2.1 `24B156`. The results of that
boot are in [releases.md](releases.md) (the `v0.1.49` row). The app's own flow (Get the runtime, Update the kernel,
Activate) does the same steps; [building.md](building.md) section 6 has every `oneios-tool phone` option.

```sh
cd ~/Documents/GitRepos/OneiOS
T=tools/oneios-tool/target/release/oneios-tool    # cargo build --release --manifest-path tools/oneios-tool/Cargo.toml
V=0.1.49; D=/tmp/v0149                              # the release and a work folder outside the checkout
ROOT='sh /data/local/tmp/oneios/bin/oneios_root.sh' # the phone's root script ($STAGE=/data/local/tmp/oneios)
```

## 1. Download and check the release

```sh
mkdir -p $D && cd $D
gh release download v$V --repo minhmc2007/OneiOS \
    -p "oneios-runtime-$V-arm64.tar.zst" -p "oneios-runtime-$V-arm64.tar.zst.sha256"
shasum -a 256 -c oneios-runtime-$V-arm64.tar.zst.sha256     # must say OK
mkdir runtime && zstd -dc oneios-runtime-$V-arm64.tar.zst | tar -xf - -C runtime
grep -A6 '"kernels"' runtime/runtime.json                    # build ids and sha256 of kernel/xnu.macho and kernel/24B156/xnu.macho
cd -
```

## 2. Stage the runtime

```sh
$T phone status                       # session: none, @@RESULT ready 1
$T phone stage runtime $D/runtime     # @@OK finish runtime 0.1.49
```

## 3. Prelink the 24B156 kernel on the phone and activate it

The image set's `kernel.kc` is built on the phone from the runtime's `kernel/24B156/xnu.macho` and Apple's kernelcache
in `$STAGE/kb-24B156/` (kept by the app's Update the kernel). A release that changes `xnu.macho` needs this step even
when the build id stays the same (v0.1.49: `xnu-12377.121.6-ios-27.2.1-24B156-d98e1d96a4a9` as in v0.1.48, but
`xnu.macho` `37590de2…` for `a54761f3…`): `finish kernel` replaces `kernel-build/<build-id>/` itself, so no cache
needs removing by hand.

First check that the phone's prelink inputs are the repo's pins (all six must agree):

```sh
adb shell 'su -c "cd /data/local/tmp/oneios/kb-24B156 && sha256sum reviewed.json pairs.json stubs.json lead.json user.json profile.toml"'
for f in reviewed-24B156-v54.json pairs-24B156.json stubs-24B156.json lead/reviewed-lead-24B156-v54.json \
         user/reviewed-user-24B156-v54.json; do shasum -a 256 kernel/prelink/$f; done
shasum -a 256 kernel/unixnu/profiles/os/ios-27.2.1-24B156/profile.toml
```

Build (7 s on the phone; the end lines `stubs: 666 good, 0 bad`, `audit: ... 0 failures`, `EXIT=0`):

```sh
adb shell 'su -c "cd /data/local/tmp/oneios && rm -rf make-kernel/out && runtime/bin/oneios-tool prelink build \
  --kernel runtime/kernel/24B156/xnu.macho --kernelcache kb-24B156/kernelcache.macho \
  --profile kb-24B156/profile.toml --reviewed kb-24B156/reviewed.json \
  --more-reviewed kb-24B156/lead.json --more-reviewed kb-24B156/user.json \
  --pairs kb-24B156/pairs.json --stubs kb-24B156/stubs.json --xnuprelink kb-24B156/match \
  --out make-kernel/out --no-git --oneios-commit <release commit> --remove-work; echo EXIT=\$?"' > $D/prelink.log 2>&1
adb shell 'su -c "sha256sum /data/local/tmp/oneios/make-kernel/out/kernel.kc"'   # KC=<this sha256>
```

Activate it (the old set goes to `$STAGE/kernel.prev`, a receipt to `logs/update-<epoch>.log`):

```sh
adb shell "su -c '$ROOT finish kernel $KC xnu-12377.121.6-ios-27.2.1-24B156-d98e1d96a4a9 kb-24B156 kernel/24B156/xnu.macho'"
# @@OK finish kernel xnu-...-d98e1d96a4a9 (receipt logs/update-1795894229.log)
```

**Known fault (open):** `finish kernel` rewrites `manifest.json`'s `kernel.kc` entry but not its `kernel.kc.hashes`
entry (`manifest_rekernel` in the fork's `app-android/app/src/full/assets/root/oneios_root.sh` changes only the
`kernel.kc` lines; `image.sha256` is right). `phone status` still says `ready 1`, but `phone image-check` (and the
switch, which runs it first) refuses: `kernel.kc.hashes: manifest.json lists 68c1b77ba02fbd49, the staged file is
d7fcff70ed29205b`. Until the fork fixes the script (the APK pins its SHA-256), sync the entry from the staged file:

```sh
mkdir -p $D/kc-sync
adb shell 'su -c "cat /data/local/tmp/oneios/image/kernel.kc.hashes"' > $D/kc-sync/kernel.kc.hashes
$T phone manifest $D/kc-sync --stage   # manifest.json: the phone's, new entries: kernel.kc.hashes ...
```

## 4. Check before the switch

```sh
$T phone image-check   # image: manifest.json and the 21 files it lists agree
$T phone status        # @@RESULT kernel image <build-id> <KC> 1   and   @@RESULT ready 1
$T phone sums          # image/kernel.kc <KC>, image/kernel.kc.hashes, image/manifest.json, xnuhost.conf, version=0.1.49
adb shell 'su -c "cat /data/local/tmp/oneios/image/overlay/userland/xnuhost.conf"'   # no left-over debug switches
```

The v0.1.49 conf: `scale=3`, `boot-args-add=oneios-als-spu=1`, `session-mode=takeover`, `display=drm`.

## 5. Boot and capture

```sh
$T phone switch --version-code 229              # @@OK switch; One UI stops in about 40 s
$T phone log --follow --markers                 # first frame, backboardd, SpringBoard, a panic, as they come
# after the Lock Screen (beside the open session):
$T phone log --save $D/xnuhost.log
$T log summary $D/xnuhost.log; $T log gpu $D/xnuhost.log; $T log display $D/xnuhost.log; $T log perf $D/xnuhost.log
$T phone pull-log $D/ioslog                     # ioslog.txt, ioslog-health.txt, ioslog-keyboard.txt, ioslog-haptics.txt
```

`phone pull-log` beside an open session reads only the store's newest checkpoint. On 2026-11-29 it found no entry
of the running boot (`boot last: no entries in the store as read`, EXIT 1) and wrote an empty `ioslog.txt`: a count
of 0 from that file proves nothing. Then run it again after `phone return`, and meanwhile count the guest lines that
`xnuhost.log` carries (`guest     ...`). Use `command grep -a` (the log holds binary bytes):

```sh
for f in $D/xnuhost.log $D/ioslog/ioslog.txt; do
  command grep -a -c BufferOffsetAlignment $f                                  # 0
  command grep -a -c 'DisplayPipeStrideRequirements not found' $f              # 0
  command grep -a -cE 'PrimeShaders.*(VertexAttribute|TileAttachments|BadMagic)' $f   # 0
  command grep -a -c StorageTextureNumericType $f                              # 0
done
command grep -a -E 'frame: [0-9]+ s|host blobs|oneios-gpu-text' $D/xnuhost.log | tail   # latencies, blobs, GM/RP rows
```

`log summary` counts real panics (`0 panic(s)`); a plain `grep panic` also matches the boot-args and
`gPanicBase` notices.

## 6. Return, and roll a kernel back

```sh
$T phone return                                  # waits for "One UI restored in place"
adb shell "su -c '$ROOT restore kernel'"         # only with no session: kernel.prev becomes the live set (and the reverse)
$T phone image-check && $T phone sums            # the kept kernel.kc's sha256 again
```

`restore kernel` swaps the kept and the live set, so a second `restore kernel` undoes the first. The kept set's
`manifest.json` is the one from before its own activation; run `phone image-check` after a restore and sync it as
in section 3 if it names another `kernel.kc.hashes`.
