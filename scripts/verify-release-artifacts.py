#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import os
import re
import stat
import struct
import subprocess
import sys
import zipfile
from pathlib import Path, PurePosixPath


TARGETS = {
    "macos-aarch64": ("koralc", b"\xcf\xfa\xed\xfe", 0x0100000C),
    "linux-x86_64": ("koralc", b"\x7fELF", 62),
    "linux-aarch64": ("koralc", b"\x7fELF", 183),
    "windows-x86_64": ("koralc.exe", b"MZ", 0x8664),
}
MAX_ARCHIVE_SIZE = 64 * 1024 * 1024
MAX_MEMBER_SIZE = 32 * 1024 * 1024
MAX_MEMBER_COUNT = 4096
CHECKSUM_PATTERN = re.compile(r"([0-9a-f]{64})  (.+)\n\Z")


def fail(message: str) -> None:
    raise SystemExit(f"error: {message}")


def git_tracked_std(source_root: Path) -> dict[str, Path]:
    completed = subprocess.run(
        ["git", "-C", str(source_root), "ls-files", "-z", "--", "std"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if completed.returncode != 0:
        fail(f"git ls-files failed: {completed.stderr.decode('utf-8', errors='replace').strip()}")
    files: dict[str, Path] = {}
    for item in completed.stdout.split(b"\0"):
        if not item:
            continue
        relative = os.fsdecode(item)
        path = source_root / relative
        if path.is_symlink():
            fail(f"tracked std file is a symlink: {relative}")
        if not path.is_file():
            fail(f"tracked std file is missing: {relative}")
        files[relative] = path
    if not files:
        fail("git reported no tracked std files")
    return files


def parse_key_values(raw: bytes, description: str) -> dict[str, str]:
    if b"\r" in raw:
        fail(f"{description} contains CR line endings")
    if not raw.endswith(b"\n"):
        fail(f"{description} is missing its final newline")
    values: dict[str, str] = {}
    for line in raw.decode("utf-8").splitlines():
        if "=" not in line:
            fail(f"{description} contains an invalid line: {line!r}")
        key, value = line.split("=", 1)
        if not key or key in values:
            fail(f"{description} contains an invalid or duplicate key: {key!r}")
        values[key] = value
    return values


def validate_binary(data: bytes, target: str) -> None:
    _, magic, machine = TARGETS[target]
    if not data.startswith(magic):
        fail(f"{target} compiler has the wrong native format")
    if target.startswith("windows-"):
        if len(data) < 0x40:
            fail("Windows compiler is too small for a PE header")
        pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
        if pe_offset + 8 > len(data):
            fail("Windows compiler PE header offset is out of range")
        if data[pe_offset:pe_offset + 4] != b"PE\0\0":
            fail("Windows compiler has no PE header")
        actual_machine = struct.unpack_from("<H", data, pe_offset + 4)[0]
        if actual_machine != machine:
            fail(f"Windows compiler machine mismatch: 0x{actual_machine:x}")
    elif target.startswith("linux-"):
        if len(data) < 20 or struct.unpack_from("<H", data, 18)[0] != machine:
            label = "AArch64" if target == "linux-aarch64" else "x86-64"
            fail(f"Linux compiler is not an {label} ELF executable")
    else:
        if len(data) < 8 or struct.unpack_from("<I", data, 4)[0] != machine:
            fail("macOS compiler is not an arm64 Mach-O executable")


def safe_member_name(name: str) -> tuple[str, ...]:
    if "\\" in name or name.startswith("/"):
        fail(f"archive member has an unsafe path: {name!r}")
    path = PurePosixPath(name)
    if (
        not path.parts
        or any(part in {"", ".", ".."} for part in path.parts)
        or path.as_posix() != name
    ):
        fail(f"archive member has an unsafe path: {name!r}")
    return path.parts


def verify_archive(
    archive_path: Path,
    target: str,
    version: str,
    tracked_std: dict[str, Path],
    source_root: Path,
) -> tuple[str, dict[str, str]]:
    if archive_path.stat().st_size > MAX_ARCHIVE_SIZE:
        fail(f"archive is unexpectedly large: {archive_path.name}")
    digest = hashlib.sha256(archive_path.read_bytes()).hexdigest()
    package_name = f"koral-{version}-{target}"
    binary_name, _, _ = TARGETS[target]
    tool_binary_name = "koral.exe" if target.startswith("windows-") else "koral"
    fmt_binary_name = "koralfmt.exe" if target.startswith("windows-") else "koralfmt"
    expected_members = {
        f"{package_name}/{relative}" for relative in tracked_std
    }
    expected_members.update(
        {
            f"{package_name}/LICENSE",
            f"{package_name}/VERSION",
            f"{package_name}/INSTALL.md",
            f"{package_name}/bin/{binary_name}",
            f"{package_name}/bin/{tool_binary_name}",
            f"{package_name}/bin/{fmt_binary_name}",
        }
    )

    with zipfile.ZipFile(archive_path) as archive:
        infos = archive.infolist()
        if len(infos) > MAX_MEMBER_COUNT:
            fail(f"archive has too many members: {archive_path.name}")
        names = [info.filename for info in infos]
        if len(names) != len(set(names)):
            fail(f"archive contains duplicate members: {archive_path.name}")
        if set(names) != expected_members:
            missing = sorted(expected_members - set(names))
            extra = sorted(set(names) - expected_members)
            fail(
                f"archive member set mismatch for {target}; "
                f"missing={missing[:3]} extra={extra[:3]}"
            )
        total_size = 0
        for info in infos:
            parts = safe_member_name(info.filename)
            if parts[0] != package_name:
                fail(f"archive member has the wrong package root: {info.filename}")
            if info.flag_bits & 0x1:
                fail(f"archive member is encrypted: {info.filename}")
            if info.file_size > MAX_MEMBER_SIZE:
                fail(f"archive member is unexpectedly large: {info.filename}")
            total_size += info.file_size
            mode = (info.external_attr >> 16) & 0xFFFF
            file_type = stat.S_IFMT(mode)
            if file_type and not stat.S_ISREG(mode):
                fail(f"archive member is not a regular file: {info.filename}")
            executable = info.filename in {
                f"{package_name}/bin/{binary_name}",
                f"{package_name}/bin/{tool_binary_name}",
                f"{package_name}/bin/{fmt_binary_name}",
            }
            if executable and mode & 0o111 == 0:
                fail(f"compiler is not executable in archive: {info.filename}")
            if not executable and mode & 0o111:
                fail(f"non-compiler archive member is executable: {info.filename}")
        if total_size > MAX_ARCHIVE_SIZE:
            fail(f"uncompressed archive size is unexpectedly large: {archive_path.name}")
        if archive.testzip() is not None:
            fail(f"archive has a corrupt member: {archive_path.name}")

        for relative, source_path in tracked_std.items():
            member = f"{package_name}/{relative}"
            if archive.read(member) != source_path.read_bytes():
                fail(f"packaged std file differs from the source commit: {relative}")

        if archive.read(f"{package_name}/LICENSE") != (source_root / "LICENSE").read_bytes():
            fail(f"packaged LICENSE differs from the source commit: {target}")
        binary = archive.read(f"{package_name}/bin/{binary_name}")
        validate_binary(binary, target)
        tool_binary = archive.read(f"{package_name}/bin/{tool_binary_name}")
        validate_binary(tool_binary, target)
        fmt_binary = archive.read(f"{package_name}/bin/{fmt_binary_name}")
        validate_binary(fmt_binary, target)
        if archive.read(f"{package_name}/VERSION").decode("utf-8").strip() != version:
            fail(f"archive VERSION is not {version}: {target}")
        install = archive.read(f"{package_name}/INSTALL.md").decode("utf-8")
        if "KORAL_HOME" in install:
            fail(f"release install guide should not require KORAL_HOME: {target}")

    return digest, {
        "archive": archive_path.name,
        "binary": binary_name,
        "package": package_name,
    }


def verify_release(
    directory: Path,
    source_root: Path,
    tag: str,
    commit: str,
    version: str,
) -> None:
    if tag != f"v{version}":
        fail(f"tag {tag} does not match version {version}")
    if not re.fullmatch(r"[0-9a-f]{40}", commit):
        fail(f"invalid source commit: {commit}")
    if not directory.is_dir():
        fail(f"release directory does not exist: {directory}")
    if not source_root.is_dir():
        fail(f"source root does not exist: {source_root}")

    tracked_std = git_tracked_std(source_root)
    expected_files = {
        name
        for target in TARGETS
        for base in [f"koral-{version}-{target}"]
        for name in (f"{base}.zip", f"{base}.zip.sha256", f"{base}.provenance.txt")
    }
    entries = list(directory.iterdir())
    symlinks = [path.name for path in entries if path.is_symlink()]
    if symlinks:
        fail(f"release directory contains symlinks: {symlinks}")
    actual_files = {path.name for path in entries if path.is_file()}
    unexpected_entries = {path.name for path in entries} - expected_files
    if actual_files != expected_files or unexpected_entries:
        fail(
            "release directory has the wrong files; "
            f"missing={sorted(expected_files - actual_files)[:3]} "
            f"extra={sorted(unexpected_entries)[:3]}"
        )

    for target in TARGETS:
        package_name = f"koral-{version}-{target}"
        archive_path = directory / f"{package_name}.zip"
        digest, archive_metadata = verify_archive(
            archive_path,
            target,
            version,
            tracked_std,
            source_root,
        )

        checksum_raw = (directory / f"{archive_path.name}.sha256").read_bytes()
        checksum_match = CHECKSUM_PATTERN.fullmatch(checksum_raw.decode("ascii"))
        if checksum_match is None:
            fail(f"checksum file has invalid syntax or line endings: {archive_path.name}.sha256")
        if checksum_match.group(1) != digest or checksum_match.group(2) != archive_path.name:
            fail(f"checksum does not match archive: {archive_path.name}")

        provenance_path = directory / f"{package_name}.provenance.txt"
        provenance = parse_key_values(provenance_path.read_bytes(), provenance_path.name)
        expected_provenance = {
            "version": version,
            "source_commit": commit,
            "tag": tag,
            "dirty": "0",
            "target": target,
            "archive": archive_path.name,
            "sha256": digest,
            "koralc_version": f"koralc {version} ({target})",
        }
        for key, expected in expected_provenance.items():
            if provenance.get(key) != expected:
                fail(
                    f"{provenance_path.name} field {key} is "
                    f"{provenance.get(key)!r}, expected {expected!r}"
                )
        for key in ("clang", "swift", "host_os", "host_release", "host_arch", "source_epoch"):
            if not provenance.get(key):
                fail(f"{provenance_path.name} is missing {key}")
        print(
            f"verified {target}: {archive_path.stat().st_size} bytes "
            f"sha256={digest} binary={archive_metadata['binary']}"
        )


def main() -> None:
    parser = argparse.ArgumentParser(description="Verify a native Koral release matrix")
    parser.add_argument("--directory", type=Path, default=Path("dist"))
    parser.add_argument("--source-root", type=Path, default=Path("."))
    parser.add_argument("--tag", required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--version", required=True)
    args = parser.parse_args()
    verify_release(
        args.directory.resolve(),
        args.source_root.resolve(),
        args.tag,
        args.commit,
        args.version,
    )


if __name__ == "__main__":
    main()
