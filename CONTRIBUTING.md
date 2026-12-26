# Contributing to OneiOS

PRs welcome — especially ports to other phones. This file is the whole process; [CLAUDE.md](CLAUDE.md) has the
working rules agents and humans both follow, [docs/forks.md](docs/forks.md) maps every known fork.

## How to send a PR

1. Fork, branch from `main`, keep the branch focused (one device or one fix).
2. Commit with a pathspec (`git commit -- <your paths>`), never `git add -A`.
3. Every change updates its docs in the same commit — [CLAUDE.md](CLAUDE.md) has the change-to-doc table
   (tl;dr: code + its README/section + tests, together).
4. Prove it: host tests (`runtime/host-tests.sh` and friends), and hardware validation for device changes.
   Say what ran and what didn't — "not run on the phone" is honest, silence is not.
5. Open the PR against `akshaynexus/OneiOS` `main`. Draft is fine while the phone proof is pending; mark what the
   phone run must show.

Hard nos: no Apple files in git (IPSWs, kernelcaches, kexts, `kernel.kc` — fetch scripts pull them to `out/` and
`inputs/`, both gitignored); no new Python (use `oneios-tool`, the Rust tool, or plain POSIX shell); no changing
the S24 Ultra defaults for another device's sake.

## Add a device

Follow the [device porting guide](docs/porting.md) from read-only hardware discovery through the host
tables, manifest, host tests and first hosted boot. Start with the Rust CLI's `phone status` and
`phone hw`, not the historical S25 probe. Check [known devices and forks](docs/forks.md) before
starting, and label what is host-tested versus confirmed on a real phone.
