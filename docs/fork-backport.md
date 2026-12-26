# Fork audit and backport pass: the runbook (2026-11-29)

How to run one pass over every OneiOS and OneOS fork (and every look-alike repo that is not a GitHub fork), turn
what is worth taking into small non-overlapping pull requests, merge them, and bring `docs/forks.md`, `README.md`
and the iOSOnAnd tracker up to date. Written so that the owner or an orchestrator agent can paste it as it is.
The record of each pass (what was found, taken, refused) stays in [docs/forks.md](forks.md); this file is the method.

Every step follows [CLAUDE.md](../CLAUDE.md): builds and tests on the build laptop, no Python, no `sleep` or wait
loops (long jobs in tmux, followed with the Monitor tool), no qemu boots, no Apple files, no personal data. A pass
that only reads changes nothing; a backport that is not booted on a phone says "not booted" everywhere it is named.

## 0. When to run a pass, and what it produces

Run one when any of these is true:

- the last survey in `docs/forks.md` is older than about three days, or a fork announced a device or a fix;
- before a release that should carry fork work (Phase 4 ends with the release);
- an issue or a tracker page names a repo that `docs/forks.md` does not know.

A pass produces, in order:

1. **A census** (Phase 1): every fork (depth 1 and 2) of `akshaynexus/OneiOS` and `akshaynexus/OneOS`, every
   non-fork repo that carries OneiOS code, their new commits since the last pass, and the open PRs and issues;
   each candidate marked new, known, already here, or refused before.
2. **Shards** (Phase 2): one worktree, branch and PR per subsystem, no two touching the same file.
3. **Merged `main`** (and a bumped `app/` when `OneOS` changed), each PR having passed the guardrails (Phase 3).
4. **Synced records** (Phase 4): a new dated survey section in `docs/forks.md`, `README.md`'s tracker blocks from
   `scripts/tracker/sync-readme.sh`, the iOSOnAnd tracker's `supported_by` and status rows.
5. **A release** with a changelog that names what came from which fork.

## 1. Phase 1: the network census

All commands run from the checkout's root with `gh` signed in (`gh auth status`) and `jq` on `PATH`; no Python.
The census goes to `out/fork-pass/DATE/` (git-ignored).

```sh
P=out/fork-pass/$(date -u +%F); mkdir -p "$P"
LAST=2026-11-28T00:00:00Z     # the date of the last survey section in docs/forks.md
```

### 1a. Direct forks and depth-2 subforks

```sh
for root in akshaynexus/OneiOS akshaynexus/OneOS; do
  gh api "repos/$root/forks?per_page=100" --paginate \
    --jq '.[] | [.full_name, .pushed_at, .default_branch, .parent.full_name // "", (.forks_count|tostring)] | @tsv'
done | sort -u > "$P/forks-1.tsv"

# the forks of every fork that has any (forks_count > 0)
awk -F'\t' '$5 > 0 { print $1 }' "$P/forks-1.tsv" | while read -r r; do
  gh api "repos/$r/forks?per_page=100" --paginate \
    --jq '.[] | [.full_name, .pushed_at, .default_branch, .parent.full_name // "", (.forks_count|tostring)] | @tsv'
done | sort -u > "$P/forks-2.tsv"

cat "$P/forks-1.tsv" "$P/forks-2.tsv" | awk -F'\t' -v last="$LAST" '$2 >= last' > "$P/pushed-since.tsv"
```

A depth-3 fork is rare; repeat the second block on `forks-2.tsv` when any of its rows has `forks_count > 0`.

### 1b. Non-fork repos (the gap a fork listing misses)

A port that was uploaded as a fresh repo (a copy, not "Fork" on GitHub) never shows up in 1a. That is how
`Clysmic590/OneIOS-s25plus` (Galaxy S25+) and `SuperManzDev/OneiOS` were found only on 2026-11-29. Search names,
descriptions, READMEs and code:

```sh
for q in 'oneios in:name' 'oneios in:description' 'xnuhost in:readme' 'oneios in:readme' \
         '"iOS on Android" galaxy in:readme' 'OneOS oneios in:readme'; do
  gh api -X GET search/repositories -f q="$q" -f per_page=100 \
    --jq '.items[] | select(.fork | not) | [.full_name, .pushed_at, .default_branch, (.description // "" | gsub("[\t\n]"; " "))] | @tsv'
done | sort -u -t "$(printf '\t')" -k1,1 > "$P/search-repos.tsv"

# code search finds repos whose name and README say nothing (needs gh signed in)
for q in xnuhost drm2kgsl oneios-tool OneiOSDisplay; do
  gh search code "$q" --limit 100 --json repository --jq '.[].repository.nameWithOwner'
done | sort -u > "$P/search-code.txt"
```

Drop `akshaynexus/*` and the repos 1a already has:

```sh
cut -f1 "$P/forks-1.tsv" "$P/forks-2.tsv" | tr 'A-Z' 'a-z' | sort -u > "$P/known-forks.txt"
{ cut -f1 "$P/search-repos.tsv"; cat "$P/search-code.txt"; } | tr 'A-Z' 'a-z' | sort -u \
  | grep -v '^akshaynexus/' | comm -23 - "$P/known-forks.txt" > "$P/non-forks.txt"
```

### 1c. Open and recent PRs and issues

```sh
for r in akshaynexus/OneiOS akshaynexus/OneOS; do
  gh pr list -R "$r" --state open --limit 100 --json number,title,author,headRepositoryOwner,updatedAt \
    --jq ".[] | [\"$r\", .number, .author.login, .updatedAt, .title] | @tsv"
  gh pr list -R "$r" --state merged --search "merged:>=${LAST%T*}" --limit 100 --json number,title \
    --jq ".[] | [\"$r merged\", .number, .title] | @tsv"
  gh issue list -R "$r" --state open --limit 100 --json number,title,updatedAt \
    --jq ".[] | [\"$r issue\", .number, .updatedAt, .title] | @tsv"
done > "$P/prs-issues.tsv"
```

An open PR from a fork is reviewed as a PR (its own author keeps it), not re-ported by a shard.

### 1d. New commits per repo, and the cross-check against docs/forks.md

```sh
cut -f1 "$P/pushed-since.tsv" | cat - "$P/non-forks.txt" | sort -u | while read -r r; do
  remote=f-$(printf '%s' "$r" | tr '/A-Z' '-a-z')
  git remote get-url "$remote" >/dev/null 2>&1 || git remote add "$remote" "https://github.com/$r.git"
  git fetch --quiet --no-tags "$remote" || { echo "$r	fetch-failed"; continue; }
  git for-each-ref --format='%(refname:short)' "refs/remotes/$remote" | while read -r b; do
    n=$(git rev-list --count --since="$LAST" "$b" --not --remotes=origin)
    [ "$n" = 0 ] || printf '%s\t%s\t%s\n' "$r" "$b" "$n"
  done
done > "$P/new-commits.tsv"
```

A non-fork repo often shares no history with `origin` (a fresh `git init` of a copied tree): `rev-list --not` then
counts every commit. Compare trees instead: `git diff --stat origin/main "$b" -- runtime kernel userland tools`,
and read the repo's own commits after its first.

Then the cross-check, so nothing already ported or refused is audited twice:

```sh
: > "$P/candidates.tsv"
while IFS=$'\t' read -r r b n; do
  printf '%s\t%s\t%s\tforks.md mentions the repo: %s\n' "$r" "$b" "$n" "$(grep -ci -- "$r" docs/forks.md || true)"
  # each new commit: named in forks.md already (Ported, Already here, Not taken), or in a commit message of main?
  git log --format='%h%x09%s' --since="$LAST" "$b" --not --remotes=origin | while IFS=$'\t' read -r h s; do
    if grep -q -- "$h" docs/forks.md; then v=known
    elif [ -n "$(git log origin/main --oneline --grep="$h" -1)" ]; then v=in-main
    else v=NEW; fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$v" "$r" "$b" "$h" "$s" >> "$P/candidates.tsv"
  done
done < "$P/new-commits.tsv" > "$P/census.tsv"
sort -u "$P/candidates.tsv" | awk -F'\t' '$1 == "NEW"' | cut -f2- > "$P/new.tsv"   # what Phase 2 triages
```

Short SHAs are matched as text: a fork that rewrote its history gets new SHAs for old work, so read each NEW
commit's subject against the last section of `docs/forks.md` before calling it new. A candidate refused in an earlier pass is skipped unless its reason no longer holds; say so.

## 2. Phase 2: sharding the work across worktree agents

One coordinator does Phase 1 and the triage; it then starts one implementation agent per shard, each in its own
worktree and branch off `origin/main`. **No two shards edit the same file**; a candidate that needs files of two
shards goes to the earlier shard of the table, and the later one is told to leave those files alone.

| Shard | Branch | Owns (paths) | Typical fork work |
|---|---|---|---|
| 1. Runtime hot path | `port/runtime-hotpath-DATE` | `runtime/xnuhost/src/{task,cpu,mem,hostmem,hostcalls,virtio_gpu,display,frame_path,perf}.rs`, `runtime/xnuhost/stub/`, `runtime/abi/`, `runtime/core/` | lost-wakeup fixes, fewer syscalls per frame, lock scope (rewritten from C into Rust) |
| 2. Wi-Fi / BT / HAL bridges | `port/bridges-DATE` | `runtime/bridges/` (all but `thermal/`), `drivers/` | HAL versions, AIDL clients, audio/encoder fixes |
| 3. Kernel, drivers, kernelgen | `port/kernel-DATE` | `kernel/patches/oneios-hosted/`, `kernel/build-*.sh`, `kernel/prelink/`, `tools/oneios-tool/crates/oneios-kernel/`, `tests/kernelgen/` | hosted patches (renumbered at the end of `series`), board archives |
| 4. Multi-device profiles, drm2kgsl, loader | `port/devices-DATE` | `profiles/host-*.toml`, `runtime/xnuhost/src/config.rs` **rows of other phones only**, `runtime/xnuhost/drm2kgsl/`, `runtime/xnuhost/src/gpu3d*`, `runtime/loader/`, `runtime/bridges/thermal/`, `tools/oneios-tool/crates/oneios-phone/src/host.rs`, `scripts/port/`, `docs/s25.md`, `docs/s26.md`, `docs/a56*.md` | a new phone's host row, its SoC facts, stand-in tests |
| 5. Metal-RT frontend | `port/metal-rt-DATE` | `userland/metal/` | Metal plug-in fixes, rebased onto `userland/metal/rt` (never the legacy 624bab3 stack) |
| 6. Tooling, CI, docs | `port/tooling-DATE` | `tools/oneios-tool/` (but the crates of shards 3 and 4), `.github/`, `scripts/` (but `scripts/port/`), `docs/` (but `forks.md` and the device docs of shard 4) | `oneios-tool` commands, CI fixes |
| 7. OneOS app / switcher | branch `port/app-DATE` in `akshaynexus/OneOS` (base `oneios`) | the `app/` submodule's repo only | switch script, manager UI; the OneiOS side bumps `app/` in Phase 4 |

`docs/forks.md`, `README.md` and the `app/` pointer are the coordinator's, written in Phase 4 after the merges.
Each shard updates the docs of its own area in its own PR (CLAUDE.md "Keep the docs up to date").

### 2a. The audit coordinator prompt (paste as it is; fill the brackets)

```text
You are the audit coordinator of a OneiOS fork backport pass ([DATE]). Read CLAUDE.md, docs/forks.md and
docs/fork-backport.md first, and follow them over anything here.

1. Run docs/fork-backport.md Phase 1 exactly (1a-1d) into out/fork-pass/[DATE]/, with LAST=[last survey date].
   Report the census: every repo pushed since LAST (forks and non-forks), its branches with new commits, and for
   each candidate commit: NEW, known (named in docs/forks.md), already here (same change in origin/main), or refused
   before (say the earlier reason and whether it still holds).
2. Triage every NEW candidate against Phase 3. Each gets one verdict: TAKE (which shard, which files), TAKE OPT-IN
   (behind which switch or which phone's row, default off on the S24 Ultra), DEFER (what proof is missing: a phone
   boot, a kernel build, an owner decision) or REFUSE (which guardrail). Owner decisions (disabling a capability,
   a backend change, a new S24 Ultra default) are questions to the owner, never a TAKE.
3. Write one implementation brief per shard of Phase 2 that has a TAKE, with the exact commits, the files the shard
   owns and the files it must not touch. Start the shards in parallel (one worktree each, base origin/main).
4. Give this rule to every helper: fix, do not only probe; no Python; no sleep or wait loops; no qemu boots; no
   Apple files; no email address or personal detail in anything; pathspec commits only.
5. When the shards report, run Phase 3's checklist on each PR yourself, then Phase 4. Do not merge a PR that fails
   a guardrail; send it back with the finding.
Finish with: the census table, the per-shard PR links, what was refused and why, and what is left.
```

### 2b. The implementation worktree prompt (one per shard)

```text
You implement shard [N: NAME] of the OneiOS fork backport pass [DATE], in your own worktree on branch
[port/NAME-DATE] from origin/main. Read CLAUDE.md, runtime/RUST.md and docs/fork-backport.md Phase 3 first.

Take exactly these candidates: [repo commit -> what it fixes, one line each]. You own only: [paths]. Do not edit:
[the other shards' paths], docs/forks.md, README.md, the app/ pointer.

- Rewrite a C runtime change into the matching Rust module (runtime/RUST.md); never paste C into runtime/.
- A new behaviour is opt-in and off on the S24 Ultra unless the brief says an A/B phone boot already proved it.
- Credit each fork commit in the commit message (repo and short SHA) and in the doc you update.
- Build and test on the build laptop (ssh akshay@100.76.16.53): export CARGO_TARGET_DIR=/home/akshay/Documents/
  GitHub/OneiOS/out/cargo-target (one shared target dir for every worktree: a private target/ per worktree is
  12-40 GB) and TMPDIR=/home/akshay/Documents/GitHub/OneiOS/out/tmp. Long jobs in tmux with their log ending in
  EXIT=$?, followed with the Monitor tool; no sleep, no wait loops, no qemu boots.
- Run the fast host tests of your area (runtime/host-tests.sh, kernel/tests/host.sh, tools' cargo test),
  .github/scripts/check-tracked-files.sh and .github/scripts/check-invariants.sh.
- Commit with a pathspec only (git commit -- <your paths>), never git add -A. Update the docs of your area in the
  same commit (CLAUDE.md table). Say "not booted on a phone" and list the log lines a phone boot must show.
- Open the PR against main with pull_request_create. Do not merge it and do not watch it.
- Stopped early (limits, an error)? Commit or archive your diff (git status, git diff > out/fork-pass/[DATE]/
  [shard].patch) before anything removes the worktree.
End with: PR <full URL>, head <SHA>, checks and reviews <state>.
```

## 3. Phase 3: the guardrails and the triage matrix

Every PR passes all of these before it merges. A candidate that cannot pass is DEFER or REFUSE, with the reason in
`docs/forks.md`.

- **No unbooted S24 Ultra default flips.** `runtime/xnuhost/src/config.rs` (the S24 Ultra row and the global
  defaults), `kernel/patches/oneios-hosted/display/OneiOSDisplay.cpp`, `userland/metal/rt/RtSwitches.inc` and the
  capability flags of `userland/metal/rt/bridge/src/abi/device.rs` keep their values; new behaviour comes behind a
  switch, default off, or in another phone's row, until an A/B phone boot compares `frame:`, `touch:` and `thermal:`
  lines (CLAUDE.md, 2026-11-29).
- **Boot-arg first.** Every XNU diagnostic or optional hook checks its boot-arg or enabled gate before it evaluates
  caller arguments or casts or dereferences an IOKit/XNU pointer (no `OSDynamicCast(...)` or `((T *) p)->field` in
  an unguarded call's arguments). `kernel/tests/host.sh` and `.github/scripts/check-invariants.sh` enforce it.
- **No backend downgrade, no capability off, without the owner.** Never `metal2vulkan-rt` -> legacy `624bab3`, never
  a working capability flag (`supportsExtendedXR10Formats`, ...) turned off as a stopgap; ask the owner first
  (`scripts/release/release.sh` refuses a legacy release without `ONEIOS_ALLOW_LEGACY_METAL=1`).
- **Never copied:** `vm_compressor=4` or anything that lets iOS's RAM swap (the no-swap rule: fixed, locked RAM);
  Framework-takeover, CFS or freezer tuning, PerfLock or thermal-admission stacks (the way back to One UI: no
  realtime threads, no cgroup or OOM changes, nothing under `/sys/power`); Python scripts of any kind; a fork's
  README framing, its `app/` pin or `.gitmodules` redirect; one-boot probes (log lines that fix nothing).
- **C runtime patches are rewritten in Rust** in the matching module (`runtime/RUST.md`), with a host test.
- **Kernel changes** are numbered hosted patches under `#if XNU_HOSTED`, appended to `series` with a comment; an
  assert is never silenced without the reason in the patch.
- **No Apple files** (`.github/scripts/check-tracked-files.sh`), no email address or personal detail.

| Candidate looks like | Verdict | Where |
|---|---|---|
| A bug fix in shared code (lost wakeup, leak, busy loop, a wrong size), host-testable | TAKE | its shard; a host test that failed before |
| A speed-up on the S24 Ultra's path that changes timing or what reaches the GPU or display | TAKE OPT-IN | switch default off; the PR lists the A/B lines |
| A new phone: host row, SoC facts, stand-in tests | TAKE | shard 4; S24 Ultra row untouched |
| A fork's own S24 Ultra defaults (`GIVEN_KEYS`, panel, GPU profile) | DEFER | owner and an A/B boot |
| A Metal change on the non-rt `metal2vulkan` stack | DEFER | a dedicated Metal pass rebased on `userland/metal/rt` |
| A different VM architecture (native Gunyah/crosvm), takeover/thermal experiments | REFUSE | docs/forks.md, with the reason |
| Python, a one-boot probe, swap, Apple files | REFUSE | — |
| Already in `main` under another name | "Already here" | docs/forks.md names the commit of `main` |

Each PR's checklist, run by the coordinator before merging:

```sh
git diff --name-only origin/main...HEAD                    # only the shard's paths?
git diff origin/main...HEAD -- runtime/xnuhost/src/config.rs kernel/patches/oneios-hosted/display/OneiOSDisplay.cpp \
  userland/metal/rt/RtSwitches.inc userland/metal/rt/bridge/src/abi/device.rs   # empty, or other phones' rows only
git diff origin/main...HEAD | grep -nE '^\+.*(vm_compressor|python3|SCHED_FIFO|/sys/power|oom_score_adj)' || true
.github/scripts/check-tracked-files.sh && .github/scripts/check-invariants.sh
```

## 4. Phase 4: merge, docs, tracker, release

1. **Link and merge one PR at a time**, in shard order (1 to 6). After each merge, rebase the next onto the new
   `main` (`git fetch origin && git rebase origin/main`) and rerun its host tests before merging it. Merge with
   `pull_request_merge`; then remove the shard's worktree and branch (after archiving any uncommitted diff).
2. **`OneOS` changed** (shard 7 merged into `akshaynexus/OneOS` `oneios`): bump the submodule in OneiOS:
   `git -C app fetch origin oneios && git -C app checkout origin/oneios && git commit -- app` with the app commits
   in the message, and update `docs/releases.md` (and `oneos/interface.md` if the ABI changed).
3. **`docs/forks.md`**: a new section `## The survey of DATE (branch)` at the top, same form as the earlier ones:
   the method (the Phase 1 commands run), then one table row per repo: pushed, new since the last pass, and
   **Ported** / **Already here** / **Not taken** with the commit SHAs and reasons; then "What a phone must show".
   A new device or a new non-fork repo also gets a row in `scripts/tracker/devices.tsv`.
4. **The iOSOnAnd tracker** (the `/track` skill, `.claude/skills/track/SKILL.md`, and its update setting): for each
   device a merged port touched, `fork-sync --repo akshaynexus/OneiOS --device SLUG --best-result "..."` and the
   repo's `supported_by` tier; a state changes only for what a phone boot proved (built or host-tested changes no
   state). The sources are pushed commits (`blob/<sha>/docs/forks.md`). Ask before any image upload.
5. **README.md from the tracker**, after the tracker is updated:

   ```sh
   scripts/tracker/sync-readme.sh --status          # what the tracker says now, per device of devices.tsv
   scripts/tracker/sync-readme.sh                   # the two blocks it would write (dry run)
   scripts/tracker/sync-readme.sh --write           # replace them in README.md
   scripts/tracker/sync-readme.sh --check           # exit 0: README.md matches the tracker
   git commit -- README.md scripts/tracker/devices.tsv
   ```

   `--write` replaces only the lines between `<!-- tracker:s24-ultra:start -->` / `<!-- tracker:s24-ultra:end -->`
   and `<!-- tracker:devices:start -->` / `<!-- tracker:devices:end -->` (each marker on its own line; the first
   pair is the `home` row of `devices.tsv`). README.md without them is refused: add the two pairs once, the first
   under "Status" or "What works", the second under "## Devices" in place of the hand-kept table. The script's
   header comment has every option; `scripts/tracker/test-sync-readme.sh` is its offline test (jq and
   `oneios-tool json`).
6. **Full host tests** on the build laptop, in tmux, followed with the Monitor tool: `runtime/host-tests.sh`,
   `kernel/tests/host.sh`, `cargo test --manifest-path tools/oneios-tool/Cargo.toml`,
   `scripts/tracker/test-sync-readme.sh`, `.github/scripts/check-tracked-files.sh`,
   `.github/scripts/check-invariants.sh`.
7. **The release**, from the build laptop at a `main` commit that is on `origin/main`:

   ```sh
   scripts/bg.sh release scripts/release/release.sh VERSION --skip-tests   # the tests ran in step 6
   ```

   (`--skip-tests` only because step 6 ran them on this commit.) Then the changelog: a row in `docs/releases.md`
   (what each fork contributed, with the repo and commit, "not booted on a phone" for what was not), pushed, and
   the same text added to the GitHub release (`gh release edit vVERSION --notes-file NOTES`, keeping the notes
   `release.sh` wrote first). Then the tracker's release update (`update s24-ultra --text "OneiOS vVERSION: ..."`).
8. **Tell the forks**: a short comment on a fork's PR or issue that names what was taken (with the `main` commit),
   so its maintainer can drop their copy. Never paste personal details.

What a pass leaves behind: merged PRs, the `docs/forks.md` section, an up-to-date README (`--check` exits 0), the
tracker updated, the release, and no worktree, branch or remote (`git remote remove f-...`) left over.
