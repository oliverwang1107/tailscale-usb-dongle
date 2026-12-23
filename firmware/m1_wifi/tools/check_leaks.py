"""Look for the secret values in project files, in plain, octal, hex and base64 form.

Usage: python check_leaks.py [path ...]   (default: whole project, without secrets/, backup/ and .git/)
Prints file names and the key name only, never a value. Compiled output inside build/ holds the
values by design, so there only text logs are checked.
"""
import base64, pathlib, sys

ROOT = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
from gen_secrets import LIMITS, load_env  # noqa: E402


def forms(value):
    raw = value.encode('utf-8')
    yield raw
    yield ''.join(f'\\{b:03o}' for b in raw).encode()
    yield raw.hex().encode()
    yield ' '.join(f'{b:02x}' for b in raw).encode()
    yield base64.b64encode(raw).rstrip(b'=')


def main():
    env = load_env(ROOT / 'secrets' / 'tailnet.env')
    roots = [pathlib.Path(p).resolve() for p in sys.argv[1:]] or [ROOT]
    skip = {ROOT / 'secrets', ROOT / 'backup', ROOT / '.git', ROOT / '.cache'}
    hits = files = 0
    for root in roots:
        for f in (root.rglob('*') if root.is_dir() else [root]):
            if not f.is_file() or any(s in f.parents for s in skip):
                continue
            if 'build' in f.parts and not (f.suffix in ('.log', '.txt', '.json', '.ninja') or 'log' in f.parts):
                continue
            try:
                data = f.read_bytes()
            except OSError:
                print('unreadable', f)
                continue
            files += 1
            for key in LIMITS:
                if env.get(key) and any(x in data for x in forms(env[key])):
                    hits += 1
                    print('LEAK', key, f)
    print(f'{files} files checked, {hits} leaks')
    sys.exit(1 if hits else 0)


if __name__ == '__main__':
    main()
