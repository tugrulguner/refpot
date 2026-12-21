from __future__ import annotations

import hashlib
import os
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class ReleaseContractTests(unittest.TestCase):
    def test_metadata_has_single_version_and_honest_platform_bounds(self) -> None:
        data = tomllib.loads((ROOT / "pyproject.toml").read_text())
        project = data["project"]
        self.assertEqual(project["version"], "0.1.3")
        self.assertEqual(project["requires-python"], ">=3.11,<3.15")
        self.assertEqual(project["license"], "MIT")
        self.assertIn("LICENSE", project["license-files"])
        self.assertEqual(project["authors"], [{"name": "Tugrul Guner"}])
        self.assertNotIn("Windows", " ".join(project["classifiers"]))
        self.assertNotIn("Free Threading", " ".join(project["classifiers"]))

    def test_required_workflows_are_pinned_and_scoped(self) -> None:
        ci = (ROOT / ".github/workflows/ci.yml").read_text()
        wheels = (ROOT / ".github/workflows/wheels.yml").read_text()
        release = (ROOT / ".github/workflows/release.yml").read_text()
        for version in ("3.11", "3.12", "3.13", "3.14"):
            self.assertIn(f"'{version}'", ci)
            self.assertIn(f"python: '{version}'", wheels)
        self.assertIn("ubuntu-latest, macos-latest", ci)
        self.assertIn("contents: write", release)
        self.assertIn("gh release create", release)
        self.assertIn("--latest", release)
        self.assertNotIn("--prerelease", release)
        self.assertIn("id-token: write", release)
        self.assertIn("environment: pypi", release)
        self.assertIn("uv sync --all-groups --locked", ci)
        self.assertNotIn("windows-latest", wheels)
        self.assertNotIn("3.14t", wheels)
        for workflow in (ci, wheels, release):
            for line in workflow.splitlines():
                if "uses:" in line and "./.github/" not in line:
                    self.assertRegex(line, r"@[0-9a-f]{40} # v")

    def test_changelog_requires_current_pr_fragments_and_unique_orphan(self) -> None:
        workflow = (ROOT / ".github/workflows/changelog.yml").read_text()
        config = tomllib.loads((ROOT / "pyproject.toml").read_text())["tool"]["towncrier"]
        self.assertIn("labeled, unlabeled", workflow)
        self.assertIn("skip-changelog", workflow)
        self.assertIn("orphan slug collision", workflow)
        self.assertEqual(config["directory"], "changelog.d")
        version = tomllib.loads((ROOT / "pyproject.toml").read_text())["project"]["version"]
        self.assertNotIn(
            "changelog.d/+engine-package.added.md", (ROOT / "CHANGELOG.md").read_text()
        )
        self.assertRegex(
            (ROOT / "CHANGELOG.md").read_text(),
            rf"(?m)^## \[{version}\] - \d{{4}}-\d{{2}}-\d{{2}}$",
        )
        self.assertIn("must be unique", (ROOT / "CONTRIBUTING.md").read_text())

    def test_release_verifier_accepts_version_and_rejects_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "pyproject.toml").write_text((ROOT / "pyproject.toml").read_text())
            version = tomllib.loads((ROOT / "pyproject.toml").read_text())["project"]["version"]
            (root / "CHANGELOG.md").write_text(
                f"# Changelog\n\n## [{version}] - 2026-10-12\n\n- Prepared.\n"
            )
            env = dict(os.environ, RELEASE_TAG=f"v{version}")
            good = subprocess.run(
                [sys.executable, str(ROOT / "scripts/verify_release.py")],
                cwd=root,
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(good.returncode, 0, good.stderr)
            bad = subprocess.run(
                [sys.executable, str(ROOT / "scripts/verify_release.py")],
                cwd=root,
                env=dict(env, RELEASE_TAG="v9.9.9"),
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(bad.returncode, 0)

    def test_wheel_collection_rejects_incomplete_or_mismatched_inputs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dist = root / "dist"
            dist.mkdir()
            source = dist / "refpot-1.2.3.tar.gz"
            source.write_bytes(b"source")
            digest = hashlib.sha256(source.read_bytes()).hexdigest()
            manifest = dist / "SOURCE-SHA256SUMS"
            manifest.write_text(f"{digest}  ./{source.name}\n")
            lanes = root / "lanes"
            for minor in range(11, 15):
                for platform, tag in (
                    ("macos_arm64", "macosx_11_0_arm64"),
                    ("manylinux_x86_64", "manylinux_2_28_x86_64"),
                ):
                    lane = lanes / f"wheel-42-88-{platform}-cp3.{minor}"
                    lane.mkdir(parents=True)
                    wheel = lane / f"refpot-1.2.3-cp3{minor}-cp3{minor}-{tag}.whl"
                    wheel.write_bytes(b"wheel")

            def collect(**override: str) -> int:
                env = dict(os.environ, SOURCE_SHA256=digest, SOURCE_ID="88", GITHUB_RUN_ID="42")
                env.update(override)
                return subprocess.run(
                    [sys.executable, str(ROOT / "scripts/wheel_inputs.py"), str(dist), str(lanes)],
                    env=env,
                    capture_output=True,
                ).returncode

            self.assertNotEqual(collect(SOURCE_ID=""), 0)
            self.assertNotEqual(collect(SOURCE_ID="99"), 0)
            self.assertNotEqual(collect(GITHUB_RUN_ID="51"), 0)
            source.write_bytes(b"changed")
            manifest.write_text(
                f"{hashlib.sha256(source.read_bytes()).hexdigest()}  ./{source.name}\n"
            )
            self.assertNotEqual(collect(), 0)
            source.write_bytes(b"source")
            self.assertNotEqual(collect(), 0)
            manifest.write_text(f"{digest}  ./{source.name}\n")
            target = lanes / "wheel-42-88-macos_arm64-cp3.11"
            original = next(target.iterdir())
            extra = target / "refpot-1.2.3-cp312-cp312-macosx_11_0_arm64.whl"
            extra.write_bytes(b"duplicate")
            self.assertNotEqual(collect(), 0)
            original.unlink()
            self.assertNotEqual(collect(), 0)
            extra.unlink()
            self.assertNotEqual(collect(), 0)
            target.rmdir()
            self.assertNotEqual(collect(), 0)
            target.mkdir()
            original.write_bytes(b"wheel")
            self.assertFalse(list(dist.glob("*.whl")))
            self.assertEqual(collect(), 0)
            self.assertEqual(len(list(dist.glob("*.whl"))), 8)

    def test_retry_uses_original_source_not_consumer_attempt(self) -> None:
        wheels = (ROOT / ".github/workflows/wheels.yml").read_text()
        producer, consumers = wheels.split("\n  wheel:\n")
        self.assertNotIn("github.run_attempt", consumers)
        self.assertIn("source_id: ${{ steps.upload.outputs.artifact-id }}", producer)
        self.assertIn("artifact-ids: ${{ needs.source.outputs.source_id }}", consumers)
        self.assertIn("SOURCE_SHA256: ${{ needs.source.outputs.sha256 }}", consumers)
        self.assertIn(
            "wheel-${{ github.run_id }}-${{ needs.source.outputs.source_id }}-", consumers
        )

    def test_release_routes_exact_wheels_sdist_and_avoids_artifact_collisions(self) -> None:
        wheels = (ROOT / ".github/workflows/wheels.yml").read_text()
        release = (ROOT / ".github/workflows/release.yml").read_text()
        ci = (ROOT / ".github/workflows/ci.yml").read_text()
        self.assertIn("name: source-dist-${{ github.run_id }}-${{ github.run_attempt }}", wheels)
        self.assertIn("needs: source", wheels)
        self.assertIn("package-dir: ${{ env.SOURCE_ROOT }}", wheels)
        self.assertIn('"$SOURCE_ROOT"/tests/test_database.py', wheels)
        assembly = release.split("\n  artifacts:\n")[1].split("Write SHA-256 manifest")[0]
        self.assertNotIn("github.run_attempt", assembly)
        self.assertNotIn("merge-multiple: true", assembly)
        self.assertIn("artifact-ids: ${{ needs.wheels.outputs.source_id }}", assembly)
        self.assertIn(
            "pattern: wheel-${{ github.run_id }}-${{ needs.wheels.outputs.source_id }}-*", assembly
        )
        self.assertIn("python3 scripts/wheel_inputs.py dist lanes", assembly)
        self.assertNotIn("uv build --sdist", release)
        self.assertIn("uv build", ci)
        self.assertIn("twine check dist/*.whl dist/*.tar.gz", ci)
        self.assertIn("dist/*.whl dist/*.tar.gz", release)

    def test_artifact_validator_checks_real_built_distributions(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            dist = Path(temporary)
            wheel = dist / "refpot-0.1.1-py3-none-any.whl"
            with zipfile.ZipFile(wheel, "w") as archive:
                for name in (
                    "refpot/__init__.py",
                    "refpot/_core.pyi",
                    "refpot/sql.py",
                    "refpot/_sql.pyi",
                    "refpot/_sql.cpython-311-test.so",
                    "refpot/py.typed",
                    "refpot-0.1.1.dist-info/licenses/LICENSE",
                    "refpot-0.1.1.dist-info/METADATA",
                ):
                    archive.writestr(
                        name,
                        "Metadata-Version: 2.4\nName: refpot\nVersion: 0.1.1\nLicense-Expression: MIT\n\n"
                        if name.endswith("METADATA")
                        else "test",
                    )
            sdist = dist / "refpot-0.1.1.tar.gz"
            with tarfile.open(sdist, "w:gz") as archive:
                for name in (
                    "src/refpot/native/core.cpp",
                    "src/refpot/native/relational_bindings.cpp",
                    "src/refpot/native/relational/sql.hpp",
                    "src/refpot/native/relational/foundation.hpp",
                    "src/refpot/native/relational/operators.hpp",
                    "src/refpot/native/model/model.hpp",
                    "src/refpot/tests/test_sql_database.py",
                    "src/refpot/examples/sql_preview.py",
                    "src/refpot/CMakeLists.txt",
                    "src/refpot/LICENSE",
                    "src/refpot/tests/test_database.py",
                    "src/scripts/verify_artifacts.py",
                ):
                    data = b"test"
                    import io

                    info = tarfile.TarInfo(name)
                    info.size = len(data)
                    archive.addfile(info, io.BytesIO(data))
            result = subprocess.run(
                [sys.executable, "scripts/verify_artifacts.py", str(dist)],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            with zipfile.ZipFile(wheel) as archive:
                self.assertTrue(
                    any(name.endswith("licenses/LICENSE") for name in archive.namelist())
                )
            digest = hashlib.sha256(wheel.read_bytes()).hexdigest()
            self.assertEqual(len(digest), 64)
            with zipfile.ZipFile(wheel) as archive:
                payloads = {name: archive.read(name) for name in archive.namelist()}
            with zipfile.ZipFile(wheel, "w") as archive:
                for name, data in payloads.items():
                    if not name.endswith(".so"):
                        archive.writestr(name, data)
            rejected = subprocess.run(
                [sys.executable, "scripts/verify_artifacts.py", str(dist)],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(rejected.returncode, 0, "wheel omitted SQL native extension")

    def test_public_release_claims_and_install_path_are_consistent(self) -> None:
        sources = [
            ROOT / "README.md",
            ROOT / "AGENTS.md",
            ROOT / "ROADMAP.md",
            ROOT / "docs/releasing.md",
            ROOT / "docs/package-contract.md",
            ROOT / "docs/package-recommendation.md",
            ROOT / "skills/refpot-database/SKILL.md",
            ROOT / "website/src/content/docs/index.mdx",
            ROOT / "website/src/content/docs/package.md",
            ROOT / "website/src/content/docs/status.md",
            ROOT / "website/public/llms.txt",
        ]
        sources.extend((ROOT / "website/public/docs").glob("*.md"))
        sources.append(ROOT / "website/src/content/docs/package-contract.md")
        text = "\n".join(path.read_text() for path in sources)
        self.assertNotIn("not published on PyPI", text)
        self.assertIn("python -m pip install refpot", text)
        checklist = (ROOT / "docs/releasing.md").read_text()
        self.assertNotIn("PyPI currently serves", checklist)
        self.assertIn("explicit maintainer approval", checklist)
        self.assertIn("Starting with 0.1.3", (ROOT / "docs/sql-preview.md").read_text())
        for example in ("sql_agent.py", "sql_preview.py", "sql_evolution.py", "sql_persistence.py"):
            with self.subTest(example=example):
                intro = (ROOT / "examples" / example).read_text().splitlines()[0]
                self.assertNotIn("unreleased", intro.casefold())
                self.assertIn("Requires RefPot 0.1.2 or later", intro)
        design = (ROOT / "docs/maintained-sql-design.md").read_text().splitlines()[2]
        self.assertNotIn("unreleased", design.casefold())
        self.assertIn("available since RefPot 0.1.2", design)
        self.assertIn("0.1.2", text)
        self.assertIn("Requires RefPot 0.1.2 or later", text)
        for durable in (
            "README.md",
            "docs/package-contract.md",
            "docs/package-recommendation.md",
            "docs/usage.md",
        ):
            value = (ROOT / durable).read_text().lower()
            self.assertNotIn("not yet published", value)
            self.assertNotIn("current public latest", value)
        self.assertIn("experimental alpha", text)
        self.assertIn("qualification remains limited", text.lower())
        homepage = (ROOT / "website/src/content/docs/index.mdx").read_text()
        self.assertIn("INSTALL FROM PYPI", homepage)
        self.assertNotIn("SOURCE BUILD", homepage)
        roadmap = (ROOT / "ROADMAP.md").read_text()
        self.assertIn(
            "Publish version 0.1.1 as a normal latest GitHub release and on PyPI", roadmap
        )


if __name__ == "__main__":
    unittest.main()
