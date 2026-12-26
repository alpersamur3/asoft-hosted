# Shell and Rust build timings

Measured for [PR #118](https://github.com/akshaynexus/OneiOS/pull/118) on 2026-12-04 on the Linux build
laptop (Core i9-12900H, Btrfs, 20 logical CPUs). Times are elapsed seconds from Bash `time` and include
the verification each builder runs. The runs used local inputs and fresh output directories. Registry
and filesystem caches were available. The laptop was shared during the measurements.

| Work | Shell | Rust | Rust elapsed reduction |
|---|---:|---:|---:|
| 24B156 image set, first run of each | 23.381 s | 21.757 s | 6.9% |
| 24B156 image set, second run of each | 22.075 s | 20.228 s | 8.4% |
| 24B156 image set, mean of the two runs | 22.728 s | 20.993 s | 7.6% |
| Android runtime, empty Cargo target directories | 26.133 s | 17.271 s | 33.9% |
| Android runtime, reused Cargo target directories | 1.637 s | 1.498 s | 8.5% |

The image runs alternated shell, Rust, Rust, shell without resetting the OS cache. Each builder took the
same checked-out Metal bundle and kernel collection, generated a fresh Data seed and overlay, and verified
the set. The 22 manifest paths, sizes, and SHA-256s matched across all four runs. Their payloads totaled
18,335,129,073 bytes. The manifest itself includes the profile SHA-256, which changed when the profile's
comment was updated for the Rust command.

The runtime runs each used the same eight logical CPUs (`0,2,4,6,8,10,12,13`), NDK 28.2.13676358,
Rust 1.100.0, and virglrenderer `7e17c8e814e963912fc1e4e737137a31b5efa027`. Both built the
drm2kgsl renderer, Android helpers, display DEX and Gunyah runner. All four stages had the same 19
paths. Each passed the API 30 ELF check for six dynamic and eleven static binaries. The cold build
comparison is one pair across different commits and includes changes to the build scheduling. In that
pair, Rust used 91.296 user CPU seconds against 83.004 for the shell path while taking less wall time.

The benchmark covers image assembly and Android runtime staging. Network fetch, hosted-kernel compilation
and prelink, guest plug-in compilation, archive compression, and end-to-end `build all` concurrency were
outside the timings. No runtime was booted. Local measurement logs are `logs/rewrite-image-bench.log` and
`logs/rewrite-runtime-bench.log`. The local outputs include Apple files and stay under ignored `out/`.

## Reproduce

Start from the repository root on the build laptop with the prerequisites in [Building OneiOS](building.md).
Use a built version of the Rust CLI and pin it for both image paths. The measured binary's SHA-256 was
`80ae3a8c0bfec8789b582448b18d118d014da8b55ae1c0aba468e2c1156ac87e`, and the kernel
collection's SHA-256 was `ba16d37ed3e537fea3c5f98da8420a3c72874cba1931f8285210efb09fe10627`.
Use the existing [background job runner](../scripts/bg.sh) for the timed commands and retain its log and exit result.

```sh
repo=$PWD
bench=$(mktemp -d "$repo/out/build-workflow-bench.XXXXXX")
mkdir -p "$bench/shell-image" "$bench/rust-image" "$bench/shell-runtime" "$bench/rust-runtime"
git archive b6a1ddf8 scripts/image/build.sh scripts/lib/oneios-tool.sh userland/config profiles |
    tar -x -C "$bench/shell-image"
git archive c51bf439 userland/config profiles | tar -x -C "$bench/rust-image"
git archive 5dba3648 | tar -x -C "$bench/shell-runtime"
git archive c51bf439 | tar -x -C "$bench/rust-runtime"
cp "$repo/tools/oneios-tool/target/release/oneios-tool" "$bench/oneios-tool"
cp --reflink=auto "$repo/out/kernel/24B156/kernel.kc" "$bench/kernel.kc"
profile=profiles/ios-27.2.1-iPhone18,2.toml
export ONEIOS_TOOL="$bench/oneios-tool"
export INPUTS="$repo/inputs/24B156"
export ONEIOS_METAL_PLUGIN="$repo/out/guest-24B156/NativeAdrenoMetal.bundle"
export ONEIOS_HELPERS="$repo/out/userland/helpers"
unset COREFP_SRC ONEIOS_CAMERA_PLUGIN
```

`b6a1ddf8` carries the retired image script. The Android runtime shell baseline is its predecessor,
`5dba3648`, because `runtime/build.sh` in `b6a1ddf8` already invokes the Rust CLI.

Run the image pair twice, first shell then Rust, then Rust followed by shell. Use a new value of
`round` for the second pair. The shell command uses apfs-fuse to read the local OS image.

```sh
round=1
(
    cd "$bench/shell-image"
    export OUT="$bench/shell-image-$round"
    time bash scripts/image/build.sh "$profile" --kernel "$bench/kernel.kc" --no-pack
)
(
    cd "$bench/rust-image"
    time "$ONEIOS_TOOL" build image "$profile" --repo . --indir "$INPUTS" \
        --out "$bench/rust-image-$round/24B156" --kernel-kc "$bench/kernel.kc" \
        --no-fetch --no-pack --no-fairplay --no-sapd --no-camera --helpers "$ONEIOS_HELPERS"
)
```

Compare the image payload records with `oneios-tool json lines MANIFEST files path size sha256`.
For runtime, run the following pair with `cache=cold`, then Rust followed by shell with
`cache=warm`. Keep each code snapshot's Cargo targets between its runs. Use fresh stage folders.

```sh
export NDK="$HOME/Android/Sdk/ndk/28.2.13676358"
export VIRGL="$repo/external/virglrenderer"
export CARGO_NET_OFFLINE=true
unset XNUHOST_2D_ONLY WITH_GUNYAH
cpus=0,2,4,6,8,10,12,13
cache=cold
(
    cd "$bench/shell-runtime"
    time taskset -c "$cpus" bash runtime/build.sh --with-gunyah "$bench/stage-shell-$cache"
)
(
    cd "$bench/rust-runtime"
    time taskset -c "$cpus" env ONEIOS_ROOT="$PWD" "$ONEIOS_TOOL" build runtime \
        --with-gunyah "$bench/stage-rust-$cache"
)
```
