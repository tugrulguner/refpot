"""Check the producer digest before extraction and collect only its exact wheel set."""

import hashlib
import os
import re
import shutil
import sys
from pathlib import Path


def verify_source(dist: Path) -> str:
    (source,) = dist.glob("refpot-*.tar.gz")
    manifest = dist / "SOURCE-SHA256SUMS"
    if set(dist.iterdir()) != {source, manifest}:
        raise ValueError("unexpected source artifact contents")
    digest = hashlib.sha256(source.read_bytes()).hexdigest()
    if (
        digest != os.environ["SOURCE_SHA256"]
        or manifest.read_text() != f"{digest}  ./{source.name}\n"
    ):
        raise ValueError("source does not match the canonical build")
    print(f"Verified {source.name} sha256={digest}")
    return source.name.removesuffix(".tar.gz")


def collect(dist: Path, lanes: Path, package: str) -> None:
    # The artifact service checks each archive digest. Keep directories separate
    # until every lane has supplied exactly one correctly labelled wheel.
    run, source = os.environ["GITHUB_RUN_ID"], os.environ["SOURCE_ID"]
    if not all(re.fullmatch(r"[1-9][0-9]*", value) for value in (run, source)):
        raise ValueError("missing run or source identity")
    platforms = {
        "macos_arm64": r"macosx_\d+_\d+_arm64",
        "manylinux_x86_64": r"manylinux_\d+_\d+_x86_64",
    }
    wheels: list[Path] = []
    if len(list(lanes.iterdir())) != 8:
        raise ValueError("expected eight wheel artifacts")
    for minor in range(11, 15):
        for platform, pattern in platforms.items():
            lane = lanes / f"wheel-{run}-{source}-{platform}-cp3.{minor}"
            (wheel,) = lane.iterdir()
            prefix = f"{package}-cp3{minor}-cp3{minor}-"
            if not wheel.is_file() or not re.fullmatch(
                re.escape(prefix) + rf"{pattern}(?:\.{pattern})*\.whl", wheel.name
            ):
                raise ValueError(f"unexpected wheel in {lane}: {wheel.name}")
            wheels.append(wheel)
    for wheel in wheels:
        shutil.copyfile(wheel, dist / wheel.name)


if __name__ == "__main__":
    if len(sys.argv) not in (2, 3):
        raise SystemExit("usage: wheel_inputs.py DIST [LANES]")
    directory = Path(sys.argv[1])
    stem = verify_source(directory)
    if len(sys.argv) == 3:
        collect(directory, Path(sys.argv[2]), stem)
