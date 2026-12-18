"""Compile the FastVRRT REBLUR variants in a private build directory."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from functools import partial
import hashlib
import io
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import zipfile


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "shaders/vrrt/nrd/minimal"
PERMUTATIONS = SOURCE.parent / "native/permutations.json"
PIN = "8f12a22fc90e6a3c7f5da4c9c3103633c842963a"
STAGES = ("HitDistReconstruction", "PrePass", "TemporalAccumulation", "HistoryFix",
          "Blur", "PostBlur", "TemporalStabilization")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def extract(args, work):
    tree = subprocess.check_output(
        [args.git, "-C", args.nrd, "archive", "--format=zip", PIN, "Shaders"])
    with zipfile.ZipFile(io.BytesIO(tree)) as archive:
        archive.extractall(work)
    stage = work / "Shaders"
    for path in stage.rglob("*.hlsl*"):
        if path.suffix in (".hlsl", ".hlsli"):
            path.write_bytes(path.read_bytes().replace(b"\r\n", b"\n"))
    (stage / "NRDConfig.hlsli").write_bytes((args.nrd / "Shaders/NRDConfig.hlsli").read_bytes())
    # Changes store only local insertions and half-open line ranges in the pinned SDK.
    changes = json.loads(args.patch.read_text(encoding="utf8"))
    for name, change in changes.items():
        if Path(name).name != name or not name.startswith("REBLUR_"):
            raise ValueError(name)
        path = stage / name
        if sha(path) != change["before"]:
            raise ValueError(f"Unexpected SDK input: {name}")
        lines = path.read_bytes().splitlines(keepends=True)
        for first, end, text in reversed(change["edits"]):
            lines[first:end] = [text.encode("utf8")]
        path.write_bytes(b"".join(lines))
        if sha(path) != change["after"]:
            raise ValueError(f"REBLUR adaptation mismatch: {name}")
    return stage


def verify_shader(path):
    data = path.read_bytes()
    count = int.from_bytes(data[28:32], "little")
    if data[:4] != b"DXBC" or 32 + 4 * count > len(data):
        raise ValueError(f"Invalid shader container {path}")
    offsets = (int.from_bytes(data[i:i + 4], "little") for i in range(32, 32 + 4 * count, 4))
    if not {b"ILDB", b"DXIL"} <= {data[i:i + 4] for i in offsets}:
        raise ValueError(f"Missing DXIL or debug information in {path}")


def compile_shader(job, *, compiler, stage, mathlib, output):
    name = job["stage"]
    defines = ["NRD_INTERNAL", "NRD_MODE=NRD_MODE_RADIANCE", "NRD_SIGNAL=NRD_SIGNAL_" + job["lobes"],
               "M_STAGE=" + str(STAGES.index(name)), f"M_T0=t{job['input_count']}",
               f"M_T1=t{job['input_count'] + 1}", f"M_U0=u{job['output_count']}",
               f"M_U1=u{job['output_count'] + 1}"]
    if job["switch"]:
        defines.append(f"{job['switch']}={job['value']}")
    dest = output / job["file"]
    cmd = [compiler, "-T", "cs_6_0", "-E", "main", "-O3", "-all_resources_bound",
           "-Zi", "-Qembed_debug", "-Qstrip_reflect", "-I", stage, "-I", SOURCE, "-I", mathlib]
    for define in defines:
        cmd.extend(["-D", define])
    subprocess.run([*cmd, "-Fo", dest, stage / f"REBLUR_{name}.cs.hlsl"], check=True)
    verify_shader(dest)
    return {**job, "sha256": sha(dest)}


def current(output, inputs, jobs):
    try:
        manifest = json.loads((output / "manifest.json").read_text(encoding="utf8"))
        built = manifest.pop("permutations")
        if manifest != inputs or len(built) != len(jobs):
            return False
        for job, record in zip(jobs, built):
            if record != {**job, "sha256": sha(output / job["file"])}:
                return False
        return True
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return False


def build(args):
    output = args.output
    if args.revision != PIN:
        raise ValueError(f"REBLUR requires NRD commit {PIN}")
    head = subprocess.check_output([args.git, "-C", args.nrd, "rev-parse", "HEAD"], text=True).strip()
    if head != PIN:
        raise ValueError(f"Expected NRD commit {PIN}, found {head}")
    jobs = json.loads(PERMUTATIONS.read_text(encoding="utf8"))["permutations"]
    if len(jobs) != 27 or len({job["file"] for job in jobs}) != 27:
        raise ValueError("Expected 27 distinct REBLUR permutations")
    dxc = args.sdk / "third_party/dxc/bin"
    inputs = {
        "upstream": PIN,
        "sdk_config_sha256": sha(args.nrd / "Shaders/NRDConfig.hlsli"),
        "sources": {p.name: sha(p) for p in sorted(SOURCE.glob("*.hlsli"))},
        "patch_sha256": sha(args.patch),
        "builder_sha256": sha(Path(__file__)),
        "compiler": {f: sha(dxc / f) for f in ("dxc.exe", "dxcompiler.dll", "dxil.dll")},
        "mathlib": {p.relative_to(args.mathlib).as_posix(): sha(p) for p in sorted(args.mathlib.rglob("*"))
                    if p.is_file() and (p.suffix == ".hlsli" or "Guts" in p.relative_to(args.mathlib).parts)},
    }
    if current(output, inputs, jobs):
        print("FastVRRT REBLUR cache verified (27 shaders).")
        return
    output.parent.mkdir(parents=True, exist_ok=True)
    # Keep previous outputs intact if compilation fails.
    with TemporaryDirectory(prefix="reblur-", dir=output.parent) as tmp:
        work = Path(tmp)
        stage = extract(args, work)
        compile_one = partial(compile_shader, compiler=dxc / "dxc.exe", stage=stage,
                              mathlib=args.mathlib, output=work)
        with ThreadPoolExecutor(max_workers=3) as executor:
            built = list(executor.map(compile_one, jobs))
        manifest = work / "manifest.json"
        manifest.write_text(json.dumps({**inputs, "permutations": built}, indent=2) + "\n", encoding="utf8")
        output.mkdir(parents=True, exist_ok=True)
        for job in jobs:
            (work / job["file"]).replace(output / job["file"])
        manifest.replace(output / "manifest.json")
    print(f"{len(built)} optimized REBLUR shaders verified.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--nrd", type=Path, required=True)
    parser.add_argument("--mathlib", type=Path, required=True)
    parser.add_argument("--patch", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--git", default="git")
    parser.add_argument("--revision", default=PIN)
    args = parser.parse_args()
    args.sdk = args.sdk.resolve()
    args.nrd = args.nrd.resolve()
    args.mathlib = args.mathlib.resolve()
    args.output = (args.output or args.sdk / "denoiser/minimal").resolve()
    if not args.patch:
        args.patch = SOURCE / "changes.json"
        if not args.patch.exists():
            args.patch = args.sdk / "local-shaders/vrrt/nrd/minimal/changes.json"
    args.patch = args.patch.resolve()
    build(args)
