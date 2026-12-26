# Xclipse RadeonSI test candidate (A56 / A57)

The source change in [PR #155](https://github.com/akshaynexus/OneiOS/pull/155)
removes stderr redirection from the Darwin RadeonSI startup path. The A57 fork
observed that call terminating its compositor under the normal guest sandbox.
The A56 black screen ([#98](https://github.com/akshaynexus/OneiOS/issues/98)) may
or may not have the same cause. OneiOS v0.1.69 still bundles the v0.1.68 guest
binaries, so swapping runtimes does not test #155's rebuilt code.

Build on a machine with the repository's [iOS tooling](building.md) and
the existing [Xclipse build prerequisites](a56-gpu.md). Use the linker stubs
from **your local iOS 16.5 20F66 guest image**; the current hosted Adreno job is
for iOS 27 and does not have those stubs. Do not upload the stubs, a shared
cache, or an Apple image. From a clean checkout of the candidate commit:

~~~sh
scripts/setup/get-references.sh mesa-droidvm
IOS_TBD="$PWD/out/ios16-tbd" \
  bash userland/metal-amd/build-test-candidate.sh build out/xclipse-20F66-test
bash userland/metal-amd/build-test-candidate.sh verify out/xclipse-20F66-test
~~~

This builds both arm64 Metal and GL plug-ins from the same pinned RadeonSI
source, uses the existing signing and Mach-O checks, and assembles a combined
sidecar and matching CDHash list. The output includes the exact OneiOS commit,
Mesa commit, #155 patch digest and a SHA-256 manifest. Verification checks
target and file integrity; it is not a signature attestation or a phone test.
CI runs a host-only fixture for those integrity checks; it does not build or
sign the guest binaries.

Use only on a matching **iPhone10,3 / 20F66** test install. Keep the known-good
Metal/GL pair and its sidecar for rollback. Compare the same image, kernel and
settings on SM-A566E and (where an A57 Hosted setup already exists) SM-A576B.
Check that the compositor survives GL startup, frames actually reach the panel,
touch works, and return to Android is clean. If the test fails, restore the
matching original pair and keep the separate iOS and host logs. This does not
change any phone defaults, add an A57 profile to upstream, or replace the
stable release assets.
