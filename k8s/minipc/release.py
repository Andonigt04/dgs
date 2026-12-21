#!/usr/bin/env python3
"""The list of what can be downloaded (cdn/releases/latest.json), with one more version in it.

    release.py <game|launcher> <version> <files...> < the list there is now > the new one
    release.py --tree <out_dir> <system> <package>     the package file by file, for updates (see below)

Which system each file is for is read from its name. Whoever downloads checks size and sha256.

UPDATES: a launcher that already has a version only downloads the files that changed. Each file of the game is kept ONCE,
named by its sha256 and gzipped (game/blobs/<sha256>.gz), and each version lists its files (game/<version>/files-<system>.json:
path, sha256, bytes, and whether it runs, or what it points to if it is a link). What is already on the server is not sent
again either: publishing a version that changes a little uploads a little.
"""
import gzip, hashlib, io, json, os, re, sys, tarfile, time, zipfile

KINDS = [(r'linux-x86_64\.tar\.gz$', 'linux', 'tar.gz'), (r'windows-x86_64\.zip$', 'windows', 'zip'), (r'\.rpm$', 'linux', 'rpm'),
         (r'\.deb$', 'linux', 'deb'), (r'\.AppImage$', 'linux', 'AppImage'), (r'\.exe$', 'windows', 'exe'), (r'\.msi$', 'windows', 'msi')]


def entry(path):
    name = os.path.basename(path)
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]*', name): raise SystemExit(f'that name cannot be served: {name}')
    for pattern, system, kind in KINDS:
        if re.search(pattern, name):
            with open(path, 'rb') as f: digest = hashlib.file_digest(f, 'sha256').hexdigest()
            return {'system': system, 'kind': kind, 'file': name, 'bytes': os.path.getsize(path), 'sha256': digest}
    raise SystemExit(f'what is this file for? {name}')


def members(package):
    """(path, bytes or None, runs, link) of each file of a .tar.gz or a .zip."""
    if package.endswith('.zip'):
        with zipfile.ZipFile(package) as z:
            for i in z.infolist():
                if not i.is_dir(): yield i.filename, z.read(i), False, None
        return
    with tarfile.open(package, 'r:gz') as t:
        for m in t:
            if m.isfile(): yield m.name, t.extractfile(m).read(), bool(m.mode & 0o111), None
            elif m.issym(): yield m.name, None, False, m.linkname


def tree(out, system, package):
    """Writes blobs/<sha256>.gz and files-<system>.json in out; gives what latest.json says of it."""
    os.makedirs(out + '/blobs', exist_ok=True); files = []
    for path, data, runs, link in members(package):
        path = path.lstrip('./')
        if not path or '..' in path.split('/') or path.startswith('/'): raise SystemExit(f'a path that would leave the folder: {path}')
        if link is not None:
            if link.startswith('/') or '..' in link.split('/'): raise SystemExit(f'a link that leaves the folder: {path} -> {link}')
            files.append({'path': path, 'link': link}); continue
        sha = hashlib.sha256(data).hexdigest(); blob = f'{out}/blobs/{sha}.gz'
        if not os.path.exists(blob):
            with open(blob + '.part', 'wb') as f: f.write(gzip.compress(data, 6, mtime=0))
            os.replace(blob + '.part', blob)
        files.append({'path': path, 'sha256': sha, 'bytes': len(data), 'packed': os.path.getsize(blob), **({'runs': True} if runs else {})})
    name = f'files-{system}.json'; text = json.dumps({'files': files}, indent=0).encode()
    open(f'{out}/{name}', 'wb').write(text)
    return {'system': system, 'file': name, 'bytes': len(text), 'sha256': hashlib.sha256(text).hexdigest(),
            'unpacked': sum(f.get('bytes', 0) for f in files), 'packed': sum(f.get('packed', 0) for f in {f['sha256']: f for f in files if 'sha256' in f}.values())}


if __name__ == '__main__':
    if sys.argv[1:2] == ['--tree']:
        print(json.dumps(tree(*sys.argv[2:5]))); sys.exit()
    what, version, *files = sys.argv[1:]
    trees = [json.loads(t) for t in os.environ.get('TREES', '').split('\n') if t.strip()]
    if what not in ('game', 'launcher') or not re.fullmatch(r'[0-9][A-Za-z0-9._-]*', version) or not files: raise SystemExit(__doc__)
    now = sys.stdin.read().strip(); all_of_it = json.loads(now) if now else {}
    if all_of_it.get(what, {}).get('version') == version: raise SystemExit(f'{what} {version} is already published, and a version is never changed: raise the number')
    all_of_it[what] = {'version': version, 'date': time.strftime('%Y-%m-%d'), 'files': [entry(f) for f in files], **({'trees': trees} if trees else {})}
    json.dump(all_of_it, sys.stdout, indent=1)
