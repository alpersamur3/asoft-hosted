# vm16k: 16 KiB VM pages (0182) and the cache file's kernel half (0190) for iOS 16.7.16 (20H392)

Both patches are the iOS 27 line's files (asoft/g1-kernel-020-16k 7eca4a2), unchanged, at the end of `asoft-patches/series`. Both are off without
their boot argument: `asoft-vm-16k=1` (VM pages of 16 KiB, four entries of the 4 KiB tables; a fault maps the whole page; `asoft-fill-16k=0` keeps
4 KiB fills) and `asoft-cache-file=1|2` (added by an engine that has `src/cachefile.c` and was given the table of this guest's dyld cache).

Base: 76b8b2b, the shipped kernel. Its unchanged relink from the same inputs (`small-core.sh`, `small-link.sh GUEST ctl`): xnu.macho 81caa4534f6dc5f2, shipped 81caa4534f6dc5f2.
Deleted link inputs were taken from copies with the recorded hashes (`g16k-inputs.sh`).

| kernel | xnu.macho | bytes | kernel.kc | kit |
|---|---|---|---|---|
| shipped (a2b80047) made again | 81caa4534f6dc5f2 | 24565664 | a2b80047df5bd625 | 021f4ea8fa700428 |
| 0182 only | 5fa18f1879af56bc | 24567840 | 094cbda62bbca473 | fa16e47a51e4517f |
| 0182 + 0190 | 5cc35cfc286abe83 | 24568800 | a15e7dccb3368dac | 568fe92e2e9b26ea |

0182 changes six objects (mach_loader, arm_init, commpage, vm_shared_region, pmap, hosted_user); 0190 changes pmap's structure at its end only, and
adds two host calls after 0171's. Kits: `kc.sh` (the shipped kit with `kernel/xnu.macho` replaced). Tests and what they showed: the note of the
native-speed work, M1-16k-other-guests.md. Not run on a phone.
