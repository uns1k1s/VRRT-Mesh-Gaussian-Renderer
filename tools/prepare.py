"""Prepare the renderer SDK from verified source packages. No system installation."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import io
import json
from pathlib import Path
import shutil
import subprocess
import time
from urllib.request import urlopen
from zipfile import ZipFile

from PIL import Image

HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE / 'dependencies.json').read_text())
VOLUME = '51f52f21e5578384585050390821a0a486dcb81e11a716fa7b92fbb6515ba852'


def download(cache, name):
    package = LOCK[name]
    url = package['url']
    path = cache / url.rsplit('/', 1)[1]
    if path.is_file() and sha256(path.read_bytes()).hexdigest() == package['sha256']:
        print(f'{name} verified')
        return path
    tmp = path.with_suffix('.partial')
    for attempt in range(3):
        try:
            with urlopen(url, timeout=120) as response, tmp.open('wb') as out:
                shutil.copyfileobj(response, out)
            if sha256(tmp.read_bytes()).hexdigest() != package['sha256']:
                raise ValueError('SHA-256 mismatch')
            tmp.replace(path)
            return path
        except (OSError, ValueError) as err:
            if attempt == 2:
                raise SystemExit(f'{name} failed ({url}). Check network or package integrity and rerun. {err}')
            time.sleep(2 ** attempt)


def unpack(package, dest, folder=None):
    with ZipFile(package) as archive:
        prefix = folder if folder is not None else archive.namelist()[0]
        for name in archive.namelist():
            if name.startswith(prefix) and not name.endswith('/'):
                path = dest / name[len(prefix):]
                if not path.resolve().is_relative_to(dest.resolve()):
                    raise ValueError(name)
                path.parent.mkdir(parents=True, exist_ok=True)
                data = archive.read(name)
                if not path.exists() or path.read_bytes() != data:
                    path.write_bytes(data)


def generate_taa(package, dest):
    template = (HERE / 'fast_taa.hlsl.in').read_text(encoding='utf8')
    with ZipFile(package) as repo:
        base = repo.namelist()[0] + 'Shaders/'
        sources = {name: repo.read(base + name).decode('utf8').splitlines()
                   for name in ('Taa.cs.hlsl', 'Shared.hlsli')}
    lines = []
    for line in template.splitlines(keepends=True):
        token = line.lstrip()
        if token.startswith('@'):
            name, number = token[1:].split('#')
            line = line.removesuffix(token) + sources[name][int(number) - 1].strip() + '\n'
        lines.append(line)
    dest.write_bytes(''.join(lines).encode('utf8'))


def pack_stbn(package, dest):
    dest.mkdir(parents=True, exist_ok=True)
    with ZipFile(package) as repo:
        base = repo.namelist()[0]
        (dest / 'STBN-LICENSE.txt').write_bytes(repo.read(base + 'License.txt'))
        with ZipFile(io.BytesIO(repo.read(base + 'Assets/STBN.zip'))) as images:
            data = bytearray()
            for index in range(64):
                name = f'STBN/stbn_scalar_2Dx1Dx1D_128x128x64x1_{index}.png'
                with Image.open(io.BytesIO(images.read(name))) as layer:
                    if layer.size != (128, 128):
                        raise ValueError(name)
                    data.extend(layer.getchannel(0).tobytes())
    if sha256(data).hexdigest() != VOLUME:
        raise ValueError('Unexpected STBN volume')
    (dest / 'stbn.u8').write_bytes(data)


def build_omm(files, source, build):
    unpack(files['omm'], source)
    for name in ('glm', 'lz4', 'stb', 'xxHash', 'ShaderMake'):
        unpack(files[name], source / 'external' / name)
    subprocess.run(['cmake', '-S', source, '-B', build, '-G', 'Visual Studio 17 2022', '-A', 'x64',
                    '-DSHADERMAKE_FIND_COMPILERS=OFF', '-DOMM_STATIC_LIBRARY=OFF', '-DOMM_ENABLE_TESTS=OFF', '-DOMM_BUILD_VIEWER=OFF',
                    '-DOMM_BUILD_OMM_GPU_NVRHI=OFF', '-DOMM_ENABLE_PRECOMPILED_SHADERS_DXIL=OFF',
                    '-DOMM_ENABLE_PRECOMPILED_SHADERS_SPIRV=OFF'], check=True)
    subprocess.run(['cmake', '--build', build, '--config', 'Release', '--target', 'omm-lib',
                    '--parallel', '4', '--', '/nr:false'], check=True)
    shutil.copytree(source / 'libraries/omm-lib/include', build / 'include', dirs_exist_ok=True)
    for name in ('libraries/omm-lib/Release/omm-lib.lib', 'bin/Release/omm-lib.dll'):
        if not (build / name).is_file():
            raise FileNotFoundError(build / name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk', type=Path, default=Path('out/sdk'))
    parser.add_argument('--cache', type=Path, default=Path('out/downloads'))
    args = parser.parse_args()
    cache, sdk = args.cache.resolve(), args.sdk.resolve()
    cache.mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor(max_workers=5) as pool:
        jobs = {name: pool.submit(download, cache, name) for name in LOCK}
        files = {name: job.result() for name, job in jobs.items()}
    third = sdk / 'third_party'
    for name, subdir in [('headers', 'directx-headers'), ('math', 'directxmath'), ('imgui', 'imgui')]:
        unpack(files[name], third / subdir)
    unpack(files['gizmo'], sdk / 'sources/ImGuizmo')
    gizmo = third / 'ImGuizmo'
    gizmo.mkdir(parents=True, exist_ok=True)
    for name in ('ImGuizmo.cpp', 'ImGuizmo.h'):
        shutil.copy2(sdk / 'sources/ImGuizmo/src' / name, gizmo / name)
    unpack(files['DXC'], third / 'dxc/bin', 'bin/x64/')
    unpack(files['DXC'], third / 'dxc/include', 'inc/')
    unpack(files['Agility'], sdk / 'Agility/include', 'build/native/include/')
    unpack(files['Agility'], sdk / 'Agility/bin/x64', 'build/native/bin/x64/')
    sharc = sdk / 'external/SHARC'
    unpack(files['sharc'], sharc)
    (sharc / 'PROVENANCE.md').write_text(LOCK['sharc']['url'] + '\n\n'
                                        'This software contains source code provided by NVIDIA Corporation.\n')
    pack_stbn(files['stbn'], sdk / 'local-shaders/vrrt')
    generate_taa(files['sample'], sdk / 'local-shaders/fast_taa.hlsl')
    for name in ('nri', 'mathlib', 'nrd_shadermake', 'nvtx', 'amdags', 'nvapi', 'd3d12ma'):
        unpack(files[name], sdk / 'sources' / name)
    unpack(files['Agility'], sdk / 'sources/agilitysdk', '')
    build_omm(files, sdk / 'sources/omm', sdk / 'OMM')
    print(f'SDK ready at {sdk}')


if __name__ == '__main__':
    main()

