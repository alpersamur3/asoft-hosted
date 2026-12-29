#!/usr/bin/env python3
"""Our own names that said "oneios" become "asoft" (2026-12-07). Idempotent; only names upstream OneiOS never had
(checked against c2d281a and 6d824401 with tokens.py), only in the files listed per rule.

  rename-ours.py kernel|engine|app TREE [--check]
      kernel  a checkout of the hosted kernel tree (kernel/patches/oneios-hosted, drivers/, tools/oneios-tool)
      engine  a checkout of the engine (runtime/, drivers/)
      app     a checkout of the Android app
  rename-ours.py source FILE...   the same kernel rules on XNU or archive sources that already carry the patches
                                  (used by the build scripts; equal to applying the renamed patches)
--check: change nothing, print what would change, exit 1 if anything would.

Kept on purpose: upstream's names (oneios-enable-jobs, oneios-hid-buttons-builtin, ...), the tool's archive and build
folder names (build/oneios-baseband, liboneiosbaseband.a, OneiOSBaseband.cpp and its init symbol), internal C symbols and
counters inside upstream files (oneios_audio_*, oneios_hosted_disk_*, oneios_touch_*, oneios_baseband_start), the JNI name
OneiOSDisplay_nRunRing, the interface oneios_snd_host_volume.
"""
import os
import re
import subprocess
import sys

B = r'(?<![A-Za-z0-9_])'          # a name starts here
E = r'(?![A-Za-z0-9_])'           # ... and ends here (a '-' may follow: oneios-calltrace-max is one family)

PATCHES = r'kernel/patches/oneios-hosted/(00(7[0-6]|79|82)-[^/]*\.patch|series|README\.md)'
XNU = [  # 0070-0076, 0079 (our switch on upstream 0120), 0082
    (B + r'oneios-hw-model', 'asoft-hw-model'),
    (B + r'oneios-iobsd', 'asoft-iobsd'),
    (B + r'oneios_iobsd_after_resources' + E, 'asoft_iobsd_after_resources'),
    (B + r'oneios-calltrace', 'asoft-calltrace'),
    (B + r'oneios-rawopen', 'asoft-rawopen'),
    (B + r'oneios-log-private', 'asoft-log-private'),
    (B + r'oneios-logprivate', 'asoft-logprivate'),
    (B + r'oneios_log_private' + E, 'asoft_log_private'),
    (B + r'oneios-root-domain', 'asoft-root-domain'),
    (B + r'oneios-messages', 'asoft-messages'),
    (B + r'oneios_messages_', 'asoft_messages_'),
    (r'OneiOS hosted \((007[0-6]|0082)\)', r'ASoftware hosted (\1)'),
]
BASEBAND = [
    (B + r'oneios-baseband-boot', 'asoft-baseband-boot'),
    (r'(?<![A-Za-z0-9_/-])oneios-baseband(?![A-Za-z0-9_/])', 'asoft-baseband'),   # the switch, not build/oneios-baseband/
    (r'"ONEIOS BB: "', '"ASOFT BB: "'),
    (r'`ONEIOS BB: `', '`ASOFT BB: `'),
]
AUDIO_SWITCHES = [(B + r'oneios-audio-(host-volume|in-sources|safety|volume-db)' + E, r'asoft-audio-\1')]

KERNEL = [
    (PATCHES, XNU),
    (r'kernel/patches/oneios-hosted/README\.md',
     [(B + r'oneios-(hid-buttons|disk-unmap|display-pipe-align|bl-zero-off|timer-test|drivers-late)(?!-builtin)', r'asoft-\1')]
     + BASEBAND[:2] + AUDIO_SWITCHES),
    (r'kernel/patches/oneios-hosted/baseband/(OneiOSBaseband\.cpp|README\.md)', BASEBAND),
    (r'drivers/bridge/OneiOSBridge\.c', [(B + r'oneios-drivers-late', 'asoft-drivers-late')]),
    (r'kernel/patches/oneios-hosted/storage/OneiOSHostedDisk\.cpp', [(B + r'oneios-disk-unmap', 'asoft-disk-unmap')]),
    (r'kernel/patches/oneios-hosted/display/(OneiOSDisplay\.cpp|README\.md)',
     [(B + r'oneios-display-pipe-align', 'asoft-display-pipe-align')]),
    (r'kernel/patches/oneios-hosted/audio/(OneiOSAudio\.c|README\.md)', [(B + r'oneios-timer-test', 'asoft-timer-test')]),
    (r'(drivers/audio/README\.md|tools/oneios-tool/crates/oneios-kernel/src/(staged/audio|build_oneios_audio)\.rs'
     r'|tools/oneios-tool/tests/kernelgen/golden/synthetic/audio\.out)', AUDIO_SWITCHES),
    (r'(kernel/patches/oneios-hosted/hid/(OneiOSHidInput\.cpp|README\.md)|tools/oneios-tool/crates/oneios-kernel/'
     r'(src/staged/hid\.rs|tests/golden\.rs))', [(B + r'oneios-hid-buttons(?!-builtin)' + E, 'asoft-hid-buttons')]),
    (r'drivers/brightness/(OneiOSBacklight\.cpp|README\.md)', [(B + r'oneios-bl-zero-off', 'asoft-bl-zero-off')]),
]

ENGINE = [
    (r'.*', [
        (B + r'ONEIOS_THERMAL_HEAT(?=_FILE' + E + r'|' + E + r')', 'ASOFT_THERMAL_HEAT'),
        (B + r'ONEIOS_THERMAL_SKIN_ON_POWER' + E, 'ASOFT_THERMAL_SKIN_ON_POWER'),
        (B + r'ONEIOS_AUDIO_(MIC_KEEP|MIC_AHEAD_S|MEDIA_VOLUME)' + E, r'ASOFT_AUDIO_\1'),
        (B + r'ONEIOS_DISPLAY_CPU' + E, 'ASOFT_DISPLAY_CPU'),
        (B + r'ONEIOS_KGSL_NODE' + E, 'ASOFT_KGSL_NODE'),
        (B + r'oneios_kgsl_node' + E, 'asoft_kgsl_node'),
        (B + r'ONEIOS_PORT' + E, 'ASOFT_PORT'),
        (B + r'oneios-audio-stub' + E, 'asoft-audio-stub'),   # not oneios-probe: a real folder, D:\asoft-android\oneios-probe
        (B + r'oneios-(port|hport|bport|sport|tport|user)-XXXXXX', r'asoft-\1-XXXXXX'),
        (B + r'ONEIOS_BRIDGES_(BASEBAND|CALLAUDIO|CELLDATA|NETCFG|QMI|QMUX_PROXY|SMS_PDU)_H' + E, r'ASOFT_BRIDGES_\1_H'),
        (B + r'ONEIOS_BRIDGE_PORT_H' + E, 'ASOFT_BRIDGE_PORT_H'),
    ]),
    (r'drivers/bridge/OneiOSBridge\.c', [(B + r'oneios-drivers-late', 'asoft-drivers-late')]),
    (r'drivers/audio/README\.md', AUDIO_SWITCHES),
]

APP = [
    (r'.*', [(B + r'ONEIOS_PORT' + E, 'ASOFT_PORT')]),
    (r'setup/hosted27\.json',
     [(B + r'oneios-(disk-unmap|display-pipe-align|bl-zero-off|root-domain-grant|hid-buttons|messages-migrated)(?!-builtin)',
       r'asoft-\1')]),
]

SKIP = re.compile(r'(^|/)(build|\.gradle|\.cxx|target|external)/|\.(so|a|o|tar|apk|png|jpg|webp|jar|dex|bin|img)$')


def rules_for(table, path):
    out = []
    for pat, rules in table:
        if re.fullmatch(pat, path):
            out += rules
    return out


def apply(text, rules):
    n = 0
    for old, new in rules:
        text, k = re.subn(old, new, text)
        n += k
    return text, n


def main():
    kind = sys.argv[1]
    check = '--check' in sys.argv
    if kind == 'source':
        flat = [r for _, rs in KERNEL for r in rs]
        for f in [a for a in sys.argv[2:] if a != '--check']:
            t = open(f, encoding='utf-8', errors='surrogateescape', newline='').read()
            t2, n = apply(t, flat)
            if n and not check:
                open(f, 'w', encoding='utf-8', errors='surrogateescape', newline='').write(t2)
            print('%4d %s' % (n, f))
        return
    tree = sys.argv[2]
    table = {'kernel': KERNEL, 'engine': ENGINE, 'app': APP}[kind]
    files = subprocess.run(['git', '-C', tree, 'ls-files'], capture_output=True, text=True, check=True).stdout.split('\n')
    total = 0
    for f in files:
        if not f or SKIP.search(f):
            continue
        rules = rules_for(table, f)
        if not rules:
            continue
        p = os.path.join(tree, f)
        if os.path.islink(p) or not os.path.isfile(p):
            continue
        raw = open(p, 'rb').read()
        if b'\0' in raw[:8192]:
            continue
        t = raw.decode('utf-8', errors='surrogateescape')
        t2, n = apply(t, rules)
        if t2 != t:
            total += n
            print('%4d %s' % (n, f))
            if not check:
                open(p, 'wb').write(t2.encode('utf-8', errors='surrogateescape'))
    print('total', total)
    if check and total:
        sys.exit(1)


if __name__ == '__main__':
    main()
