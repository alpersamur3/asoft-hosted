#!/usr/bin/env python3
"""The Mac's GPU add-on (kernel.kc.gpuaddon, format NGPUADD2) with another plug-in bundle, and its trust list.

  addon.py OLD_ADDON OLD_TRUST BUNDLE OUT_DIR

The add-on holds the bundle as /Library/GPUBundles wants it (Contents/Info.plist, Contents/MacOS/NativeAdrenoMetal and
Contents/MacOS/libvulkan_freedreno.dylib) next to files the plug-in build does not make (the boot shim, unixnu-absentd).
Those are carried over as they are; the three bundle files are taken from BUNDLE (the build's flat
NativeAdrenoMetal.bundle). The bundle has no seal, so the trust list (overlay/userland/owner-trust.json) changes only
by the two Mach-O files' own CDHashes: the old ones, read from the files in OLD_ADDON, are replaced by the new ones.
Writes OUT_DIR/kernel.kc.gpuaddon, OUT_DIR/owner-trust.json and OUT_DIR/addon.json (what was replaced by what)."""
import hashlib
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
import zlib

PREFIX = 'GPUBundles/NativeAdrenoMetal.bundle/Contents/'
MEMBERS = {PREFIX + 'Info.plist': 'Info.plist', PREFIX + 'MacOS/NativeAdrenoMetal': 'NativeAdrenoMetal',
           PREFIX + 'MacOS/libvulkan_freedreno.dylib': 'libvulkan_freedreno.dylib'}


def pad(data):
    return data + bytes(-len(data) % 8)


def parse(blob):
    assert blob[:8] == b'NGPUADD2', 'not an NGPUADD2 add-on'
    count, flags, total = struct.unpack_from('<IIQ', blob, 8)
    assert flags == 0 and total == len(blob)
    files, offset = [], 24
    for _ in range(count):
        name_length, mode, size, packed_length = struct.unpack_from('<IIQQ', blob, offset)
        offset += 24
        name = blob[offset:offset + name_length]
        offset += name_length + (-name_length % 8)
        packed = blob[offset:offset + packed_length]
        offset += packed_length + (-packed_length % 8)
        data = zlib.decompress(packed)
        assert len(data) == size and name.endswith(b'\0')
        files.append((name, mode, data, packed))
    assert offset == total
    return files


def build(files):
    body = b''
    for name, mode, data, packed in files:
        body += struct.pack('<IIQQ', len(name), mode, len(data), len(packed)) + pad(name) + pad(packed)
    return b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(body)) + body


def cdhash(data):
    """The CDHash and signature page size of a signed Mach-O given as bytes."""
    with tempfile.NamedTemporaryFile() as f:
        f.write(data)
        f.flush()
        text = subprocess.run(['codesign', '--display', '--verbose=4', f.name], capture_output=True, text=True).stderr
    pick = lambda key: next((line.split('=', 1)[1] for line in text.splitlines() if line.startswith(key + '=')), None)
    value = pick('CDHash')
    assert value and len(value) == 40, 'no CDHash: ' + text[:200]
    assert pick('Page size') == '4096', 'the signature must use 4 KiB pages'
    return value


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    old_addon, old_trust, bundle, out = (pathlib.Path(a) for a in sys.argv[1:5])
    blob = old_addon.read_bytes()
    files = parse(blob)
    assert build(files) == blob, 'the add-on does not rebuild to its own bytes'
    names = [name.rstrip(b'\0').decode() for name, _, _, _ in files]
    trust = old_trust.read_text()
    report = {'old_addon_sha256': hashlib.sha256(blob).hexdigest(), 'old_trust_sha256': hashlib.sha256(trust.encode()).hexdigest(),
              'files': {}}
    for member, source in MEMBERS.items():
        assert names.count(member) == 1, 'the add-on has no ' + member
        index = names.index(member)
        name, mode, old, _ = files[index]
        new = (bundle / source).read_bytes()
        files[index] = (name, mode, new, zlib.compress(new, 9))
        entry = {'old': {'bytes': len(old), 'sha256': hashlib.sha256(old).hexdigest()},
                 'new': {'bytes': len(new), 'sha256': hashlib.sha256(new).hexdigest()}}
        if source != 'Info.plist':
            before, after = cdhash(old), cdhash(new)
            assert trust.count(before) == 1, f'the CDHash of the old {source} ({before}) is not in the trust list once'
            trust = trust.replace(before, after)
            entry['old']['cdhash'], entry['new']['cdhash'] = before, after
        report['files'][member] = entry
    result = build(files)
    assert len(result) <= 64 << 20, "over xnuhost's 64 MiB limit for the sidecar"
    assert parse(result) and json.loads(trust) is not None
    out.mkdir(parents=True, exist_ok=True)
    (out / 'kernel.kc.gpuaddon').write_bytes(result)
    (out / 'owner-trust.json').write_text(trust)
    report.update(addon_sha256=hashlib.sha256(result).hexdigest(), addon_bytes=len(result),
                  trust_sha256=hashlib.sha256(trust.encode()).hexdigest(), carried_over=[n for n in names if n not in MEMBERS])
    (out / 'addon.json').write_text(json.dumps(report, indent=2) + '\n')
    print('macos-metal: add-on %d files, %d bytes, sha256 %s (was %d bytes %s)' % (
        len(files), len(result), report['addon_sha256'], len(blob), report['old_addon_sha256'][:16]))
    for member, entry in report['files'].items():
        line = 'macos-metal:   %s: %d -> %d bytes' % (member.split('/')[-1], entry['old']['bytes'], entry['new']['bytes'])
        if 'cdhash' in entry['new']:
            line += ', CDHash %s -> %s' % (entry['old']['cdhash'], entry['new']['cdhash'])
        print(line)
    print('macos-metal:   carried over: ' + ', '.join(report['carried_over']))
    print('macos-metal: trust list sha256 %s (was %s)' % (report['trust_sha256'], report['old_trust_sha256'][:16]))


main()
