#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path
from typing import Any

try:
    import tomllib
except ModuleNotFoundError:
    tomllib = None


ROOT = Path(__file__).resolve().parent.parent


def fail(message: str) -> None:
    raise SystemExit(f"error: {message}")


def host_target() -> str:
    system = platform.system()
    if system == "Darwin":
        os_name = "macos"
    elif system == "Linux":
        os_name = "linux"
    elif system == "Windows":
        os_name = "windows"
    else:
        fail(f"unsupported stage0 host operating system: {system}")

    machine = platform.machine().lower()
    if machine in {"x86_64", "amd64"}:
        arch = "x86_64"
    elif machine in {"arm64", "aarch64"}:
        arch = "aarch64"
    else:
        fail(f"unsupported stage0 host architecture: {platform.machine()}")
    return f"{os_name}-{arch}"


def read_manifest(path: Path) -> dict[str, Any]:
    if tomllib is not None:
        with path.open("rb") as stream:
            return tomllib.load(stream)

    import configparser

    parser = configparser.ConfigParser(interpolation=None)
    parser.read(path, encoding="utf-8")
    result: dict[str, Any] = {}
    for section in parser.sections():
        values: dict[str, Any] = {}
        for key, raw in parser.items(section):
            value = raw.strip()
            if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
                value = value[1:-1].replace("\\\"", "\"").replace("\\\\", "\\")
            elif value.isdigit():
                value = int(value)
            values[key] = value
        if section == "stage0":
            result["stage0"] = values
        elif section.startswith("targets."):
            targets = result.setdefault("targets", {})
            targets[section[len("targets.") :]] = values
    return result


def safe_zip_member(name: str) -> None:
    if "\\" in name or name.startswith("/"):
        fail(f"unsafe stage0 archive member: {name}")
    parts = Path(name).parts
    if any(part in {"", ".", ".."} for part in parts):
        fail(f"unsafe stage0 archive member: {name}")


def verify_archive(path: Path, expected_size: int, expected_sha256: str) -> None:
    actual_size = path.stat().st_size
    if actual_size != expected_size:
        fail(
            f"stage0 archive size mismatch: expected {expected_size}, "
            f"got {actual_size}"
        )
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != expected_sha256:
        fail(
            f"stage0 archive SHA-256 mismatch: expected {expected_sha256}, "
            f"got {digest}"
        )


def download_archive(url: str, archive: Path) -> None:
    archive.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=archive.parent, delete=False) as temporary:
        temporary_path = Path(temporary.name)
    try:
        curl = shutil.which("curl")
        if curl:
            completed = subprocess.run(
                [
                    curl,
                    "-fL",
                    "--retry",
                    "3",
                    "--connect-timeout",
                    "30",
                    "--output",
                    str(temporary_path),
                    url,
                ],
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            if completed.returncode != 0:
                fail(
                    "failed to download stage0 archive: "
                    + (completed.stderr.strip() or completed.stdout.strip())
                )
        else:
            request = urllib.request.Request(
                url,
                headers={"User-Agent": "Koral-stage0-resolver"},
            )
            with urllib.request.urlopen(request, timeout=60) as response:
                with temporary_path.open("wb") as output:
                    shutil.copyfileobj(response, output)
        temporary_path.replace(archive)
    finally:
        if temporary_path.exists():
            temporary_path.unlink()


def verify_package(package: Path, target: str, version: str) -> Path:
    binary_name = "koralc.exe" if target.startswith("windows-") else "koralc"
    binary = package / "bin" / binary_name
    required = (
        binary,
        package / "VERSION",
        package / "std" / "koral.toml",
        package / "std" / "koral_runtime.c",
        package / "std" / "runtime" / "koral_runtime_os.c",
        package / "std" / "runtime" / "koral_runtime_process.c",
        package / "std" / "runtime" / "koral_runtime_thread.c",
        package / "std" / "runtime" / "koral_runtime_net.c",
        package / "std" / "runtime" / "koral_runtime_unicode.c",
    )
    missing = [path for path in required if not path.is_file()]
    if missing:
        fail(f"stage0 package is incomplete; missing {missing[0]}")
    if not target.startswith("windows-"):
        binary.chmod(0o755)

    package_version = (package / "VERSION").read_text(encoding="utf-8").strip()
    if package_version != version:
        fail(
            f"stage0 package VERSION mismatch: expected {version}, "
            f"got {package_version}"
        )

    env = os.environ.copy()
    env["KORAL_HOME"] = str(package)
    completed = subprocess.run(
        [str(binary), "--version"],
        cwd=package,
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if completed.returncode != 0:
        fail(
            "stage0 compiler rejected --version: "
            + (completed.stderr.strip() or completed.stdout.strip())
        )
    identity = completed.stdout.strip()
    expected = f"koralc {version} ({target})"
    if identity != expected:
        fail(f"stage0 compiler identity mismatch: expected {expected}, got {identity}")
    return binary


def main() -> None:
    parser = argparse.ArgumentParser(description="Resolve and verify a pinned Koral stage0")
    parser.add_argument("--manifest", type=Path, default=ROOT / "bootstrap/stage0.toml")
    parser.add_argument("--cache-dir", type=Path, default=ROOT / ".verify-work/stage0")
    parser.add_argument("--target")
    parser.add_argument("--print", choices=("package", "koralc"), default="package")
    args = parser.parse_args()

    manifest_path = args.manifest.resolve()
    if not manifest_path.is_file():
        fail(f"stage0 manifest not found: {manifest_path}")
    manifest = read_manifest(manifest_path)
    stage0 = manifest.get("stage0")
    targets = manifest.get("targets")
    if not isinstance(stage0, dict) or not isinstance(targets, dict):
        fail("stage0 manifest has no stage0 or targets table")

    target = args.target or host_target()
    entry = targets.get(target)
    if not isinstance(entry, dict):
        fail(f"stage0 manifest has no entry for target {target}")

    version = str(stage0.get("version", "")).strip()
    archive_name = str(entry.get("archive", "")).strip()
    url = str(entry.get("url", "")).strip()
    sha256 = str(entry.get("sha256", "")).strip().lower()
    size = int(entry.get("size", 0))
    if not version or not archive_name or not url:
        fail(f"stage0 manifest entry is incomplete for {target}")
    if len(sha256) != 64:
        fail(f"stage0 manifest SHA-256 is invalid for {target}")
    if size <= 0:
        fail(f"stage0 manifest size is invalid for {target}")

    cache_dir = args.cache_dir.resolve()
    cache_dir.mkdir(parents=True, exist_ok=True)
    archive = cache_dir / archive_name
    if archive.is_file():
        verify_archive(archive, size, sha256)
    else:
        download_archive(url, archive)
        verify_archive(archive, size, sha256)

    with zipfile.ZipFile(archive) as source:
        for member in source.infolist():
            safe_zip_member(member.filename)
        package_name = f"koral-{version}-{target}"
        extracted = cache_dir / "extracted"
        package = extracted / package_name
        if not package.is_dir():
            extracted.mkdir(parents=True, exist_ok=True)
            source.extractall(extracted)
        if not package.is_dir():
            fail(f"stage0 archive has no package root {package_name}")

    binary = verify_package(package, target, version)
    if args.print == "koralc":
        print(binary)
    else:
        print(package)


if __name__ == "__main__":
    main()
