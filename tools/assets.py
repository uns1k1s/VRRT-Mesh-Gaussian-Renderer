"""Install the shared demo assets and optionally the remaining Garden files."""
import argparse
from hashlib import file_digest
import json
from pathlib import Path
import shutil
import subprocess
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = json.loads((ROOT / 'tools/assets.json').read_text())
REPO = 'uns1k1s/VRRT-MESH-GAUSSIAN-Renderer'


def digest(path):
    with path.open('rb') as stream:
        return file_digest(stream, 'sha256').hexdigest()


def install(name, cache, dest):
    package = MANIFEST['packages'][name]
    missing = []
    for entry in package['files']:
        path = dest / entry['path']
        if not path.resolve().is_relative_to(dest):
            raise SystemExit(f'Unexpected asset location: {path}')
        if path.exists():
            if digest(path) != entry['sha256']:
                raise SystemExit(f'Unexpected local file: {path}. Move it aside before retrying.')
        else:
            missing.append(entry)
    if not missing:
        print(f'{name} verified')
        return
    archive = cache / f'{name}.zip'
    if not archive.is_file() or digest(archive) != package['sha256']:
        if not shutil.which('gh'):
            raise SystemExit('Install GitHub CLI and run gh auth login or specify --cache with the scene packages.')
        cache.mkdir(exist_ok=True, parents=True)
        subprocess.run(['gh', 'release', 'download', MANIFEST['version'], '--repo', REPO,
                        '--pattern', archive.name, '--dir', cache, '--clobber'], check=True)
        if digest(archive) != package['sha256']:
            raise SystemExit(f'Failed package verification: {name}. Retry the download.')
    with ZipFile(archive) as z:
        for entry in missing:
            path = dest / entry['path']
            path.parent.mkdir(exist_ok=True, parents=True)
            tmp = path.with_suffix(path.suffix + '.partial')
            with z.open(entry['path']) as src, tmp.open('wb') as out:
                shutil.copyfileobj(src, out)
            if digest(tmp) != entry['sha256']:
                raise SystemExit(f'Failed asset verification: {path}')
            tmp.rename(path)
            print(entry['path'], entry.get('splats', 'HDR'))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--garden', action='store_true')
    parser.add_argument('--cache', type=Path, default=ROOT / 'out/downloads')
    parser.add_argument('--dest', type=Path, default=ROOT)
    options = parser.parse_args()
    install('demo', options.cache.resolve(), options.dest.resolve())
    if options.garden:
        install('garden', options.cache.resolve(), options.dest.resolve())
