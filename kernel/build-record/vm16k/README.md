# vm16k: 16 KiB VM pages (0182) and the cache file's kernel half (0190) for watchOS 27.2 (24S118)

Both patches are the iOS 27 line's files (asoft/g1-kernel-020-16k 7eca4a2), unchanged, at the end of `asoft-patches/series`. Both are off without
their boot argument: `asoft-vm-16k=1` (VM pages of 16 KiB, four entries of the 4 KiB tables; a fault maps the whole page; `asoft-fill-16k=0` keeps
4 KiB fills) and `asoft-cache-file=1|2` (added by an engine that has `src/cachefile.c` and was given the table of this guest's dyld cache).

Base: 0fa2606, the shipped kernel. Its unchanged relink from the same inputs (`small-core.sh`, `small-link.sh GUEST ctl`): xnu.macho 6e4e2b6b843bc015, shipped 6e4e2b6b843bc015.
Deleted link inputs were taken from copies with the recorded hashes (`g16k-inputs.sh`).

| kernel | xnu.macho | bytes | kernel.kc | kit |
|---|---|---|---|---|
| shipped (78b0da6e) made again | 6e4e2b6b843bc015 | 24546168 | 78b0da6ef6f8392e | 80b50d9ffef10bc0 |
| 0182 only | ab2bcdfa145b7d1d | 24564728 | fc6d4f77986690a6 | 7b0feb48204529cb |
| 0182 + 0190 | 81e472f48e5bc4f6 | 24565688 | 1abef2895dc1aaa4 | e1d93d0f5eb6cf99 |

0182 changes six objects (mach_loader, arm_init, commpage, vm_shared_region, pmap, hosted_user); 0190 changes pmap's structure at its end only, and
adds two host calls after 0171's. Kits: `kc.sh` (the shipped kit with `kernel/xnu.macho` replaced). Tests and what they showed: the note of the
native-speed work, M1-16k-other-guests.md. Not run on a phone.
