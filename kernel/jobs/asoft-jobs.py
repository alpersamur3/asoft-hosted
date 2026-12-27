#!/usr/bin/env python3
"""asoft-jobs.py: the set's launchd job cache with chosen jobs made on-demand, as entries of a boot add-on (kernel 0094).

  asoft-jobs.py CACHE LIST ADDON_IN ADDON_OUT     add xpc/launchd.plist + xpc/asoft-jobs.txt to a copy of ADDON_IN
  asoft-jobs.py CACHE LIST --report               what the list would change, nothing written

CACHE  the OS volume's /System/Library/xpc/launchd.plist (binary plist, read only)
LIST   the data file: one launchd label a line ('#' comments); each job named loses RunAtLoad, KeepAlive and
       LaunchEvents, so launchd starts it only when a client looks up one of its MachServices. A line
       'keep-events LABEL' drops RunAtLoad/KeepAlive only (the job still starts on its LaunchEvents).
       A label also listed in NEVER below is refused: those must stay eager.
       A line 'env LABEL KEY=VALUE' adds KEY=VALUE to that job's EnvironmentVariables (any job, NEVER ones too: it
       does not change when the job starts). Used for the render server's GPU memory settings.
ADDON  NGPUADD2: "NGPUADD2", u32 count, u32 0, u64 total; per file u32 path bytes (NUL included), u32 mode, u64 size,
       u64 compressed size, path padded to 8, zlib stream padded to 8 (UniXNU scripts/make-gpu-addon.py's layout).
"""
import hashlib
import plistlib
import struct
import sys
import zlib

# The task's untouchables, and what the lock screen, calls, SMS, Bluetooth, Wi-Fi and notifications stand on.
NEVER = {
    'com.apple.CommCenter', 'com.apple.CommCenterRootHelper', 'com.apple.CommCenterMobileHelper',
    'com.apple.telephonyutilities.callservicesd', 'com.apple.akd', 'com.apple.apsd', 'com.apple.sharingd',
    'com.apple.chronod', 'com.apple.backboardd', 'com.apple.SpringBoard', 'com.apple.mobile.keybagd',
    'com.apple.bluetoothd', 'com.apple.wifid', 'com.apple.imagent', 'com.apple.identityservicesd',
    'com.apple.mDNSResponder', 'com.apple.configd', 'com.apple.securityd', 'com.apple.notifyd',
    'com.apple.usernotificationsd', 'com.apple.runningboardd', 'com.apple.lsd', 'com.apple.cfprefsd.xpc.daemon',
    'com.apple.mobile.installd', 'com.apple.coreservices.useractivityd', 'com.apple.locationd',
}
STRIP = ('RunAtLoad', 'KeepAlive', 'LaunchEvents')


def read_list(path):
    full, events, env = [], [], []
    for raw in open(path, encoding='utf-8'):
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        if line.startswith('keep-events '):
            events.append(line.split(None, 1)[1].strip())
        elif line.startswith('env '):
            words = line.split()
            if len(words) != 3 or '=' not in words[2] or words[2].startswith('='):
                sys.exit('bad env line: ' + line)
            key, value = words[2].split('=', 1)
            env.append((words[1], key, value))
        else:
            full.append(line)
    return full, events, env


def edit(cache_bytes, full, events, env=()):
    cache = plistlib.loads(cache_bytes)
    jobs = cache['LaunchDaemons']
    by_label = {v.get('Label'): v for v in jobs.values() if isinstance(v, dict)}
    bad = sorted((set(full) | set(events)) & NEVER)
    if bad:
        sys.exit('refused: the list names jobs that must stay eager: ' + ', '.join(bad))
    missing = sorted(l for l in set(full) | set(events) | {e[0] for e in env} if l not in by_label)
    changed = []
    for label in full + events:
        job = by_label.get(label)
        if job is None:
            continue
        keys = STRIP if label in full else STRIP[:2]
        gone = [k for k in keys if k in job]
        for k in gone:
            del job[k]
        if gone:
            changed.append((label, gone))
    for label, key, value in env:
        job = by_label.get(label)
        if job is not None:
            job.setdefault('EnvironmentVariables', {})[key] = value
            changed.append((label, ['env ' + key + '=' + value]))
    return cache, changed, missing


def eager(job):
    ka = job.get('KeepAlive')
    return bool(job.get('RunAtLoad')) or ka is True or (isinstance(ka, dict) and len(ka) > 0)


def pad(b):
    return b + b'\0' * (-len(b) % 8)


def addon_files(blob):
    if blob[:8] != b'NGPUADD2':
        sys.exit('not an NGPUADD2 add-on')
    count, _, total = struct.unpack_from('<IIQ', blob, 8)
    if total != len(blob):
        sys.exit('add-on size %d, header says %d' % (len(blob), total))
    at, files = 24, []
    for _ in range(count):
        nb, mode, size, packed = struct.unpack_from('<IIQQ', blob, at)
        at += 24
        name = blob[at:at + nb - 1].decode()
        at += (nb + 7) & ~7
        data = zlib.decompress(blob[at:at + packed])
        assert len(data) == size, name
        at += (packed + 7) & ~7
        files.append((name, mode, data))
    return files


def addon_blob(files):
    body = b''
    for name, mode, data in files:
        encoded = name.encode() + b'\0'
        assert 2 <= len(encoded) <= 160 and '..' not in name and not name.startswith('/'), name
        packed = zlib.compress(data, 9)
        body += struct.pack('<IIQQ', len(encoded), mode, len(data), len(packed)) + pad(encoded) + pad(packed)
    return b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(body)) + body


def main(argv):
    if len(argv) not in (3, 4) or (len(argv) == 3 and argv[2] != '--report'):
        sys.exit(__doc__)
    cache_bytes = open(argv[0], 'rb').read()
    full, events, env = read_list(argv[1])
    cache, changed, missing = edit(cache_bytes, full, events, env)
    jobs = [v for v in cache['LaunchDaemons'].values() if isinstance(v, dict)]
    before = sum(eager(v) for v in plistlib.loads(cache_bytes)['LaunchDaemons'].values() if isinstance(v, dict))
    print('cache %s: %d jobs, %d eager before, %d after; %d jobs changed; not in the cache: %s'
          % (hashlib.sha256(cache_bytes).hexdigest()[:16], len(jobs), before, sum(eager(v) for v in jobs), len(changed),
             ', '.join(missing) or 'none'))
    for label, gone in changed:
        print('  %-70s -%s' % (label, ','.join(gone)))
    if argv[2] == '--report':
        return
    edited = plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False)
    list_bytes = open(argv[1], 'rb').read()
    note = ('asoft-jobs: list %s (%s), cache %s -> %s, %d changes\n'
            % (argv[1].replace('\\', '/').rsplit('/', 1)[-1], hashlib.sha256(list_bytes).hexdigest()[:16],
               hashlib.sha256(cache_bytes).hexdigest()[:16], hashlib.sha256(edited).hexdigest()[:16], len(changed))).encode()
    files = [f for f in addon_files(open(argv[2], 'rb').read()) if not f[0].startswith('xpc/')]
    files += [('xpc/launchd.plist', 0o644, edited), ('xpc/asoft-jobs.txt', 0o644, note)]
    out = addon_blob(files)
    open(argv[3], 'wb').write(out)
    print('add-on %s: %d files, %d bytes; %s' % (argv[3], len(files), len(out), note.decode().strip()))


if __name__ == '__main__':
    main(sys.argv[1:])
