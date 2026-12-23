"""Make the patched MicroLink tree the firmware builds against (decision D2).

third_party/microlink stays exactly as upstream (commit ebfd26a). This script
copies it to OUT and applies every patches/*.patch in name order with
`git apply`. It stops with a non-zero exit code (and the firmware's CMake
configure step with it) as soon as one patch does not apply.

OUT is rebuilt only when the inputs change: a SHA-256 over the upstream tree,
the patch files and this script is kept in OUT/.patched-from. Nothing under OUT
is meant to be edited; change the patches instead.

Usage: python apply_patches.py --src third_party/microlink --patches patches --out .cache/D-microlink
"""
import argparse
import hashlib
import os
import pathlib
import shutil
import subprocess
import sys
import time

STAMP = '.patched-from'


def tree_digest(src, patches):
    h = hashlib.sha256()
    for path in sorted(p for p in src.rglob('*') if p.is_file()):
        h.update(path.relative_to(src).as_posix().encode() + b'\0')
        h.update(hashlib.sha256(path.read_bytes()).digest())
    for path in patches:
        h.update(b'patch\0' + path.name.encode() + b'\0')
        h.update(hashlib.sha256(path.read_bytes()).digest())
    h.update(hashlib.sha256(pathlib.Path(__file__).read_bytes()).digest())
    return h.hexdigest()


def git_apply(tree, patch, check):
    env = dict(os.environ)
    # Never let git find a repository above the copy: paths are relative to it
    env['GIT_CEILING_DIRECTORIES'] = str(tree.parent)
    args = ['git', 'apply', '--whitespace=nowarn', '-p1']
    if check:
        args.append('--check')
    return subprocess.run(args + [str(patch)], cwd=tree, env=env, capture_output=True, text=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', required=True, type=pathlib.Path)
    ap.add_argument('--patches', required=True, type=pathlib.Path)
    ap.add_argument('--out', required=True, type=pathlib.Path)
    a = ap.parse_args()
    src, out = a.src.resolve(), a.out.resolve()
    patches = sorted(a.patches.resolve().glob('*.patch'))
    if not (src / 'components' / 'microlink' / 'CMakeLists.txt').is_file():
        sys.exit(f'apply_patches: {src} is not a MicroLink tree')

    digest = tree_digest(src, patches)
    stamp = out / STAMP
    if stamp.is_file() and stamp.read_text().split('\n', 1)[0] == digest:
        print(f'apply_patches: {out} is up to date ({len(patches)} patches)')
        return

    tmp = out.with_name(out.name + '.tmp')
    if tmp.exists():
        shutil.rmtree(tmp)
    shutil.copytree(src, tmp)
    for patch in patches:
        for check in (True, False):
            r = git_apply(tmp, patch, check)
            if r.returncode != 0:
                sys.stderr.write(f'\napply_patches: ERROR: {patch.name} does not apply to {src}\n'
                                 f'{r.stdout}{r.stderr}\n')
                shutil.rmtree(tmp, ignore_errors=True)
                sys.exit(1)
        print(f'apply_patches: applied {patch.name}')
    (tmp / STAMP).write_text(digest + '\n' + '\n'.join(p.name for p in patches) + '\n')
    if out.exists():
        shutil.rmtree(out)
    for left in range(20, -1, -1):      # Windows: a virus scanner may still hold a new file for a moment
        try:
            tmp.rename(out)
            break
        except PermissionError:
            if left == 0:
                raise
            time.sleep(0.25)
    print(f'apply_patches: {out} rebuilt ({len(patches)} patches)')


if __name__ == '__main__':
    main()
