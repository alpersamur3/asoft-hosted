#!/usr/bin/env python3
"""A macOS GPU add-on (kernel.kc.gpuaddon, format NGPUADD2) with another Turnip library, and its trust list.

  macos-addon-turnip.py OLD_ADDON NEW_LIBRARY OLD_TRUST OLD_CDHASH NEW_CDHASH OUT_DIR

Every other file of the add-on is carried over as it is (the plug-in, the boot shim, the stand-in). The bundle has no
seal, so only the library's own CDHash changes: OLD_CDHASH is replaced by NEW_CDHASH in the trust list
(overlay/userland/owner-trust.json). Writes OUT_DIR/kernel.kc.gpuaddon and OUT_DIR/owner-trust.json."""
import hashlib
import pathlib
import struct
import sys
import zlib

LIBRARY = 'GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib'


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


def main():
    if len(sys.argv) != 7:
        sys.exit(__doc__)
    old_addon, library, old_trust, old_cdhash, new_cdhash, out = sys.argv[1:7]
    blob = pathlib.Path(old_addon).read_bytes()
    files = parse(blob)
    assert build(files) == blob, 'the add-on does not rebuild to its own bytes'
    names = [name.rstrip(b'\0').decode() for name, _, _, _ in files]
    assert names.count(LIBRARY) == 1, 'the add-on has no Turnip library'
    data = pathlib.Path(library).read_bytes()
    index = names.index(LIBRARY)
    old = files[index]
    files[index] = (old[0], old[1], data, zlib.compress(data, 9))
    result = build(files)
    assert len(result) <= 64 << 20, "over xnuhost's 64 MiB limit for the sidecar"
    trust = pathlib.Path(old_trust).read_text()
    assert len(old_cdhash) == 40 and len(new_cdhash) == 40
    assert trust.count(old_cdhash) == 1, 'the old CDHash is not in the trust list (once)'
    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    (out / 'kernel.kc.gpuaddon').write_bytes(result)
    (out / 'owner-trust.json').write_text(trust.replace(old_cdhash, new_cdhash))
    print('add-on: %d files, %d bytes, sha256 %s (was %s)' % (len(files), len(result), hashlib.sha256(result).hexdigest(),
                                                             hashlib.sha256(blob).hexdigest()[:16]))
    print('library: %d bytes sha256 %s (was %d bytes %s)' % (len(data), hashlib.sha256(data).hexdigest()[:16], len(old[2]),
                                                             hashlib.sha256(old[2]).hexdigest()[:16]))
    print('trust: sha256 %s, %s -> %s' % (hashlib.sha256((out / 'owner-trust.json').read_bytes()).hexdigest(), old_cdhash, new_cdhash))


main()
