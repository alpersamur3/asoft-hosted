import re, subprocess, collections, sys, json
PAT = r'oneios[-_][A-Za-z0-9_-]*|OneiOS[A-Za-z0-9_]+|ONEIOS_[A-Z0-9_]+|liboneios[A-Za-z0-9_-]*'
rx = re.compile(r'(?<![A-Za-z0-9_])(' + PAT + ')')
def git_tokens(repo, rev=None, paths=()):
    cmd = ['git', '-C', repo, 'grep', '-I', '-o', '-E', '-h' if False else '-n', PAT]
    if rev: cmd.append(rev)
    if paths: cmd += ['--'] + list(paths)
    out = subprocess.run(cmd, capture_output=True, text=True, errors='replace').stdout
    toks = collections.defaultdict(set)
    for line in out.splitlines():
        # rev:path:line:match  or path:line:match
        parts = line.split(':')
        if rev: parts = parts[1:]
        path, tok = parts[0], parts[-1]
        tok = tok.rstrip('-_')
        if tok: toks[tok].add(path)
    return toks
up = set(git_tokens('/root/work/oneios', 'c2d281a')) | set(git_tokens('/root/oneios-upstream-1206/src', '6d824401'))
trees = {'kernel': git_tokens('/root/oneios-sms-kernel/src'),
         'engine': git_tokens('/root/oneios-sync-1206/engine'),
         'app': git_tokens('/mnt/d/asoft-android/wt/sms-migrated')}
res = {}
for t, d in trees.items():
    for tok, files in d.items():
        if tok not in up:
            res.setdefault(tok, {})[t] = sorted(files)
print('upstream tokens:', len(up))
for tok in sorted(res, key=str.lower):
    where = '; '.join('%s: %s' % (t, ', '.join(f.split('/')[-1] for f in fs[:4]) + (' +%d' % (len(fs) - 4) if len(fs) > 4 else '')) for t, fs in res[tok].items())
    print('%-42s %s' % (tok, where[:170]))
json.dump(res, open('/root/wo-sms/ours-tokens.json', 'w'), indent=1)
