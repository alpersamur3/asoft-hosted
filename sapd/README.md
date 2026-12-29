# tools/sapd

The App Store's storefront-signing service, in Rust (OneiOS's port of ipatool v2.7.0's SAP engine;
docs/sapd.md). On the iOS boot it listens on `127.0.0.1:8099` and signs the App Store / Weather chain's
requests so the catalog can be browsed without an Apple ID.

Build and everything else: `docs/sapd.md`, `oneios-tool build guest sapd`, `scripts/sapd/host-test.sh`.
The legacy `scripts/sapd/build.sh` entry point only dispatches to the Rust build.

Subcommands: `sapd serve` (the HTTP service, default), `sapd assets fetch DIR` (verify and reuse a complete
cache of the four pinned Apple files, downloading only when it is absent or invalid).

**Boundary (docs/sapd.md): it signs, it does not decrypt or bypass.** Apple's servers decide what a
signature may buy; content/install/streaming stay server-gated.

The four Apple files (CoreFP, CommerceKit, CommerceCore, CoreFP.icxs) and the Unicorn build output are
**Apple's / GPL code and are never committed** — they live only in git-ignored `out/` and `inputs/`.
Everything in this directory is source, scripts and docs.

Credit: the engine is a clean Rust re-implementation of `github.com/majd/ipatool/v2@v2.7.0`
`internal/sap` (MIT); the iOS patch in `patches/` is ipatool's; the inject libraries it pairs with
(`inject_mescal.m`, `inject_store.c`) are `oosexgang/hakios-xnu-kernel`'s (MIT for its own work) and are
built from a pinned hakios commit by `oneios-tool build guest sapd --component inject` (docs/references.md).