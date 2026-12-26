#!/bin/sh
# Test the exact guard and vnode reference path from the patch with host stubs.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
patch="$ROOT/kernel/patches/oneios-hosted/0132-verified-root-poweroff.patch"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/sys"
echo '#define MNT_RDONLY 0x00000001U
#define MNT_ROOTFS 0x00004000U' > "$t/sys/mount.h"
echo '#define RB_AUTOBOOT 0
#define RB_NOSYNC 0x04
#define RB_HALT 0x08
#define RB_UPSDELAY 0x200
#define RB_QUICK 0x400
#define RB_PANIC 0x800' > "$t/sys/reboot.h"
awk '/^diff --git/ { active=0 } /^\+\+\+ b\/bsd\/sys\/oneios_hosted_poweroff.h$/ { active=1; next }
     active && /^\+/ { print substr($0,2) }' "$patch" > "$t/sys/oneios_hosted_poweroff.h"
awk '/^\+oneios_hosted_immutable_root\(/ { active=1 }
     active && /^\+/ { print substr($0,2) }
     active && /^\+}$/ { exit }' "$patch" > "$t/immutable-root.inc"
cat > "$t/check.c" <<'C'
#include <assert.h>
#include <stddef.h>
#include <sys/oneios_hosted_poweroff.h>

#define NODEV (-1)
typedef int dev_t;
typedef struct fake_vnode { dev_t dev; int block; } *vnode_t;
typedef struct fake_mount { unsigned int mnt_flag; vnode_t devvp; } *mount_t;

static int acquired, released, verifier_calls, authorized;
static vnode_t vfs_devvp(mount_t mount) { if (mount->devvp) ++acquired; return mount->devvp; }
static int vnode_isblk(vnode_t vp) { return vp->block; }
static dev_t vnode_specrdev(vnode_t vp) { return vp->dev; }
static void vnode_put(vnode_t vp) { assert(vp); ++released; }
static int native_verified_block_root_authorized(dev_t dev) { assert(dev == 17); ++verifier_calls; return authorized; }

static int
#include "immutable-root.inc"

int main(void) {
    assert(oneios_hosted_normal_poweroff(RB_HALT));
    assert(!oneios_hosted_normal_poweroff(RB_AUTOBOOT));
    assert(!oneios_hosted_normal_poweroff(RB_HALT | RB_NOSYNC));
    assert(!oneios_hosted_normal_poweroff(RB_HALT | RB_QUICK));
    assert(!oneios_hosted_normal_poweroff(RB_HALT | RB_PANIC));
    assert(!oneios_hosted_normal_poweroff(RB_HALT | RB_UPSDELAY));
    assert(!oneios_hosted_normal_poweroff(RB_HALT | 0x4000));

    vnode_t dev = &(struct fake_vnode){.dev = 17, .block = 1};
    mount_t m = &(struct fake_mount){.mnt_flag = MNT_ROOTFS, .devvp = dev};

    assert(!oneios_hosted_immutable_root(m)); // writable root
    m->mnt_flag = MNT_RDONLY;
    assert(!oneios_hosted_immutable_root(m)); // read-only, not root
    m->mnt_flag = 0;
    assert(!oneios_hosted_immutable_root(m)); // writable Data
    assert(acquired == 0 && verifier_calls == 0);
    m->mnt_flag = MNT_ROOTFS | MNT_RDONLY;
    m->devvp = NULL;
    assert(!oneios_hosted_immutable_root(m)); // no backing vdev
    m->devvp = dev;
    dev->block = 0;
    assert(!oneios_hosted_immutable_root(m)); // not a block device
    dev->block = 1;
    dev->dev = NODEV;
    assert(!oneios_hosted_immutable_root(m)); // unknown device ID
    dev->dev = 17;
    assert(verifier_calls == 0);
    assert(!oneios_hosted_immutable_root(m)); // unverified device
    authorized = 1;
    assert(oneios_hosted_immutable_root(m));
    assert(verifier_calls == 2 && acquired == 4 && released == 4);
    return 0;
}
C
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$t" "$t/check.c" -o "$t/check"
"$t/check"
echo "hosted poweroff: exact halt, immutable root only, and balanced vdev reference"
