#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import os
import platform
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zipfile
from datetime import datetime, timezone
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
VALID_TARGETS = {
    "macos-aarch64",
    "linux-x86_64",
    "linux-aarch64",
    "windows-x86_64",
}


def run(command: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> str:
    completed = subprocess.run(
        command,
        cwd=cwd or ROOT,
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if completed.returncode != 0:
        if completed.stdout:
            print(completed.stdout, file=sys.stderr, end="")
        if completed.stderr:
            print(completed.stderr, file=sys.stderr, end="")
        raise SystemExit(f"error: command failed ({completed.returncode}): {' '.join(command)}")
    return completed.stdout


def host_target() -> tuple[str, str]:
    system = platform.system()
    if system == "Darwin":
        os_name = "macos"
    elif system == "Linux":
        os_name = "linux"
    elif system == "Windows":
        os_name = "windows"
    else:
        raise SystemExit(f"error: unsupported host operating system: {system}")

    machine = platform.machine().lower()
    if machine in {"x86_64", "amd64"}:
        arch = "x86_64"
    elif machine in {"arm64", "aarch64"}:
        arch = "aarch64"
    else:
        raise SystemExit(f"error: unsupported host architecture: {platform.machine()}")
    return os_name, arch


def read_versions() -> str:
    version = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
    manifest = (ROOT / "compiler/koral.toml").read_text(encoding="utf-8")
    package_section = re.search(
        r'(?ms)^\s*\[package\]\s*$\n(.*?)(?=^\s*\[|\Z)',
        manifest,
    )
    version_match = (
        re.search(r'^\s*version\s*=\s*"([^"]+)"\s*$', package_section.group(1), re.MULTILINE)
        if package_section
        else None
    )
    manifest_version = version_match.group(1) if version_match else None
    source = (ROOT / "compiler/koralc/driver/run.koral").read_text(encoding="utf-8")
    match = re.search(r'^#let koralc_version: String = "([^"]+)";$', source, re.MULTILINE)
    source_version = match.group(1) if match else ""
    if version != manifest_version or version != source_version:
        raise SystemExit(
            "error: version mismatch: "
            f"VERSION={version} manifest={manifest_version} source={source_version}"
        )
    return version


def tracked_files(root: Path) -> list[Path]:
    raw = run(["git", "ls-files", "-z", "std"]).encode("utf-8")
    paths = [root / os.fsdecode(item) for item in raw.split(b"\0") if item]
    symlinks = [path for path in paths if path.is_symlink()]
    if symlinks:
        raise SystemExit(f"error: tracked std file is a symlink: {symlinks[0]}")
    missing = [path for path in paths if not path.is_file()]
    if missing:
        raise SystemExit(f"error: tracked std file is missing: {missing[0]}")
    return paths


def validate_macho(binary: Path, arch: str) -> None:
    output = run(["file", str(binary)])
    token = "arm64" if arch == "aarch64" else "x86_64"
    if token not in output:
        raise SystemExit(f"error: Mach-O architecture mismatch: expected {token}, got {output.strip()}")
    dependencies = run(["otool", "-L", str(binary)]).splitlines()[1:]
    unexpected = []
    for line in dependencies:
        library = line.strip().split(" ", 1)[0]
        if not library.startswith(("/usr/lib/", "/System/Library/")):
            unexpected.append(library)
    if unexpected:
        raise SystemExit("error: unexpected macOS libraries: " + ", ".join(unexpected))


def validate_elf(binary: Path, arch: str) -> None:
    output = run(["file", str(binary)])
    token = "aarch64" if arch == "aarch64" else "x86-64"
    if token not in output.lower():
        raise SystemExit(f"error: ELF architecture mismatch: expected {token}, got {output.strip()}")
    dynamic = run(["ldd", str(binary)])
    for line in dynamic.splitlines():
        if "not found" in line:
            raise SystemExit(f"error: missing Linux library: {line.strip()}")


def validate_pe(binary: Path, arch: str) -> None:
    data = binary.read_bytes()
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise SystemExit("error: packaged Windows compiler is not an MZ executable")
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_offset + 8 > len(data):
        raise SystemExit("error: packaged Windows compiler PE header offset is out of range")
    if data[pe_offset:pe_offset + 4] != b"PE\0\0":
        raise SystemExit("error: packaged Windows compiler has no PE header")
    machine = struct.unpack_from("<H", data, pe_offset + 4)[0]
    expected = 0x8664 if arch == "x86_64" else 0xAA64
    if machine != expected:
        raise SystemExit(f"error: PE architecture mismatch: expected 0x{expected:x}, got 0x{machine:x}")


def prepare_binary(source: Path, destination: Path, os_name: str) -> None:
    shutil.copy2(source, destination)
    if os_name == "macos":
        run(["strip", "-x", str(destination)])
        run(["codesign", "--force", "--sign", "-", "--identifier", "org.koral.koralc", str(destination)])
        run(["codesign", "--verify", "--deep", "--strict", str(destination)])
    elif os_name == "linux":
        run(["strip", "--strip-all", str(destination)])
    if os_name != "windows":
        destination.chmod(0o755)


def fixed_zip_date(epoch: int) -> tuple[int, int, int, int, int, int]:
    moment = datetime.fromtimestamp(epoch, timezone.utc)
    year = max(1980, moment.year)
    return (year, moment.month, moment.day, moment.hour, moment.minute, moment.second)


def make_archive(package: Path, output: Path, epoch: int, os_name: str) -> None:
    files = sorted(
        (path for path in package.rglob("*") if path.is_file()),
        key=lambda path: path.relative_to(package.parent).as_posix(),
    )
    executable_names = {
        "koralc",
        "koralc.exe",
        "koral",
        "koral.exe",
        "koralfmt",
        "koralfmt.exe",
    }
    with zipfile.ZipFile(
        output,
        "w",
        compression=zipfile.ZIP_DEFLATED,
        compresslevel=9,
        strict_timestamps=True,
    ) as archive:
        for path in files:
            relative = path.relative_to(package.parent).as_posix()
            info = zipfile.ZipInfo(relative, fixed_zip_date(epoch))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.create_system = 0 if os_name == "windows" else 3
            permissions = 0o755 if path.name in executable_names else 0o644
            info.external_attr = (stat.S_IFREG | permissions) << 16
            archive.writestr(info, path.read_bytes(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)


def smoke_test(installed: Path, os_name: str, binary_name: str, clang: str, work: Path) -> None:
    binary = installed / "bin" / binary_name
    tool_binary_name = "koral.exe" if os_name == "windows" else "koral"
    fmt_binary_name = "koralfmt.exe" if os_name == "windows" else "koralfmt"
    tool_binary = installed / "bin" / tool_binary_name
    fmt_binary = installed / "bin" / fmt_binary_name
    for packaged_tool in (binary, tool_binary, fmt_binary):
        if os_name != "windows":
            packaged_tool.chmod(0o755)
    env = os.environ.copy()
    env["KORAL_CLANG"] = clang
    env["KORAL_HOME"] = str(installed)

    hello = work / "hello.koral"
    hello.write_bytes(
        'let main(): Int = {\n    println("Hello, World!");\n    return 0;\n};\n'.encode("utf-8")
    )
    output = run(
        [str(binary), "run", str(hello), "-o", str(work / "single-output")],
        cwd=work,
        env=env,
    )
    if "Hello, World!" not in output:
        raise SystemExit("error: extracted release did not run hello.koral")

    standalone = work / "standalone" / binary_name
    standalone.parent.mkdir()
    shutil.copy2(binary, standalone)
    if os_name != "windows":
        standalone.chmod(0o755)
    standalone_output = run(
        [
            str(standalone),
            "run",
            str(hello),
            "--std-config",
            str(installed / "std" / "koral.toml"),
            "-o",
            str(work / "standalone-output"),
        ],
        cwd=work,
        env=env,
    )
    if "Hello, World!" not in standalone_output:
        raise SystemExit("error: --std-config did not supply one complete runtime root")

    project = work / "project"
    project.mkdir()
    (project / "koral.toml").write_bytes(
        (
            "[package]\n"
            'name = "release_smoke"\n'
            f'version = "{read_versions()}"\n\n'
            "[main]\n"
            'entry = "main.koral"\n\n'
            "[modules.test]\n"
            'entry = "release_smoke_test.koral"\n'
        ).encode("utf-8")
    )
    (project / "main.koral").write_bytes(
        (
            "public let answer(): Int = 42;\n"
            "let main(): Void = println(answer().to_string());\n"
        ).encode("utf-8")
    )
    (project / "release_smoke_test.koral").write_bytes(
        (
            'using "std/testing" { ... };\n'
            'using "release_smoke" { answer };\n\n'
            "#test()\n"
            "let release_package_test(t: Test): Result[Void] = {\n"
            "    let _ = t;\n"
            "    #expect(answer() == 42) or return;\n"
            "    return pass();\n"
            "};\n"
        ).encode("utf-8")
    )
    run(
        [
            str(binary),
            "check",
            "--package-config",
            "koral.toml",
            "--target-module",
            "release_smoke",
        ],
        cwd=project,
        env=env,
    )
    run(
        [
            str(binary),
            "build",
            "--package-config",
            "koral.toml",
            "--target-module",
            "release_smoke",
            "-o",
            "package-output",
        ],
        cwd=project,
        env=env,
    )
    test_output = run(
        [
            str(binary),
            "test",
            "--package-config",
            "koral.toml",
            "--target-module",
            "release_smoke/test",
            "-o",
            "test-output",
        ],
        cwd=project,
        env=env,
    )
    if "1/1 tests passed" not in test_output:
        raise SystemExit("error: extracted release manifest test did not pass")

    tool_output = run([str(tool_binary), "version"], cwd=work, env=env)
    if read_versions() not in tool_output:
        raise SystemExit("error: extracted Koral project tool reports the wrong version")

    fmt_output = run(
        [str(fmt_binary), "--check", str(hello)],
        cwd=work,
        env=env,
    )
    if fmt_output:
        raise SystemExit("error: extracted koralfmt unexpectedly returned formatted-output text")

    project_format = work / "format-smoke"
    project_format.mkdir()
    format_source = project_format / "main.koral"
    format_source.write_bytes(b"let main(): Int={return 42;};\n")
    run(
        [str(tool_binary), "format", str(format_source)],
        cwd=project_format,
        env=env,
    )
    formatted_source = format_source.read_text(encoding="utf-8")
    if formatted_source == "let main(): Int={return 42;};\n":
        raise SystemExit("error: extracted Koral project tool did not invoke bundled koralfmt")


def build_native_tool(
    compiler: Path,
    manifest: Path,
    target_module: str,
    output_dir: Path,
    os_name: str,
) -> Path:
    env = os.environ.copy()
    env["KORAL_HOME"] = str(ROOT)
    run(
        [
            str(compiler),
            "build",
            "--package-config",
            str(manifest),
            "--target-module",
            target_module,
            "--release",
            "-o",
            str(output_dir),
        ],
        cwd=ROOT,
        env=env,
    )
    expected = output_dir / (
        f"{target_module}.exe" if os_name == "windows" else target_module
    )
    if expected.is_file():
        return expected
    raise SystemExit(
        f"error: failed to build native tool {target_module}; expected {expected}"
    )


def main() -> None:
    parser = argparse.ArgumentParser(description="Package a native Koral release")
    parser.add_argument("--compiler", required=True, type=Path)
    parser.add_argument("--output", type=Path, default=Path("dist"))
    parser.add_argument("--target", choices=sorted(VALID_TARGETS))
    parser.add_argument("--expected-commit")
    parser.add_argument("--expected-tag")
    parser.add_argument("--allow-dirty", action="store_true")
    parser.add_argument("--allow-untagged", action="store_true")
    args = parser.parse_args()

    os_name, arch = host_target()
    target = f"{os_name}-{arch}"
    if target not in VALID_TARGETS:
        raise SystemExit(f"error: unsupported release target: {target}")
    if args.target and args.target != target:
        raise SystemExit(f"error: requested target {args.target} does not match host {target}")

    compiler = args.compiler.resolve()
    if not compiler.is_file():
        raise SystemExit(f"error: compiler is not a file: {compiler}")
    if os_name != "windows" and not os.access(compiler, os.X_OK):
        raise SystemExit(f"error: compiler is not executable: {compiler}")

    version = read_versions()
    expected_version = f"koralc {version} ({target})"
    actual_version = run([str(compiler), "--version"]).strip()
    if actual_version != expected_version:
        raise SystemExit(
            f"error: compiler version mismatch: expected {expected_version}, got {actual_version}"
        )

    dirty = run(["git", "status", "--porcelain=v1", "--untracked-files=all"]).strip()
    if dirty and not args.allow_dirty:
        raise SystemExit(
            "error: worktree is dirty; release from a clean commit or pass --allow-dirty:\n"
            f"{dirty}"
        )

    commit = run(["git", "rev-parse", "HEAD"]).strip()
    if args.expected_commit and commit != args.expected_commit:
        raise SystemExit(
            f"error: expected commit {args.expected_commit}, but HEAD is {commit}"
        )
    tag_result = subprocess.run(
        ["git", "describe", "--tags", "--exact-match"],
        cwd=ROOT,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )
    tag = tag_result.stdout.strip() if tag_result.returncode == 0 else ""
    if args.expected_tag and tag != args.expected_tag:
        raise SystemExit(
            f"error: expected tag {args.expected_tag}, but HEAD is tagged {tag or 'nothing'}"
        )
    if tag != f"v{version}" and not args.allow_untagged:
        raise SystemExit(f"error: HEAD is not tagged v{version} (found: {tag or 'none'})")

    clang = os.environ.get("KORAL_CLANG") or shutil.which("clang")
    if not clang:
        raise SystemExit("error: clang is required for extracted-package smoke tests")

    output_dir = args.output.resolve()
    output_dir.mkdir(parents=True, exist_ok=True)
    package_name = f"koral-{version}-{target}"
    archive_name = f"{package_name}.zip"
    archive_path = output_dir / archive_name
    checksum_path = output_dir / f"{archive_name}.sha256"
    provenance_path = output_dir / f"{package_name}.provenance.txt"
    for path in (archive_path, checksum_path, provenance_path):
        if path.exists():
            raise SystemExit(f"error: output artifact already exists: {path}")

    source_epoch = int(run(["git", "log", "-1", "--format=%ct", "HEAD"]).strip())
    binary_name = "koralc.exe" if os_name == "windows" else "koralc"

    with tempfile.TemporaryDirectory(prefix="koral-package-") as temp:
        work = Path(temp)
        package = work / package_name
        (package / "bin").mkdir(parents=True)
        prepare_binary(compiler, package / "bin" / binary_name, os_name)
        tool_output_dir = work / "koral-tool-output"
        fmt_output_dir = work / "koralfmt-output"
        built_tool = build_native_tool(
            compiler,
            ROOT / "toolchain/koral/koral.toml",
            "koral",
            tool_output_dir,
            os_name,
        )
        built_fmt = build_native_tool(
            compiler,
            ROOT / "toolchain/koralfmt/koral.toml",
            "koralfmt",
            fmt_output_dir,
            os_name,
        )
        tool_binary_name = "koral.exe" if os_name == "windows" else "koral"
        fmt_binary_name = "koralfmt.exe" if os_name == "windows" else "koralfmt"
        prepare_binary(built_tool, package / "bin" / tool_binary_name, os_name)
        prepare_binary(built_fmt, package / "bin" / fmt_binary_name, os_name)

        for source in tracked_files(ROOT):
            relative = source.relative_to(ROOT)
            destination = package / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
        shutil.copy2(ROOT / "LICENSE", package / "LICENSE")
        shutil.copy2(ROOT / "VERSION", package / "VERSION")

        install_command = (
            f'& ".\\bin\\{binary_name}" --version'
            if os_name == "windows"
            else f'"./bin/{binary_name}" --version'
        )
        platform_dependencies = {
            "linux": (
                " On Linux, `std/url` requires the runtime soname `libidn2.so.0`; "
                "`std/tls` requires OpenSSL headers plus `libssl` and `libcrypto`. "
                "`idn2.h` and an unversioned libidn2 linker symlink are not required."
            ),
            "macos": "",
            "windows": "",
        }[os_name]
        (package / "INSTALL.md").write_bytes(
            (
                f"# Koral {version} ({target})\n\n"
                "Unpack this directory and invoke the bundled compiler from its root:\n\n"
                "```text\n"
                f"{install_command}\n"
                "```\n\n"
                "The compiler resolves `std/` and the C runtime from this package. Ordinary "
                "installed use should not point those resources at a source checkout. Use "
                "`--std-config` only when an alternate standard library is intentional.\n\n"
                "The package also contains `bin/koral` for project operations and "
                "`bin/koralfmt` for source formatting.\n\n"
                "A system C compiler is required."
                f"{platform_dependencies} Verify the Release archive against the published "
                "checksum before installing it.\n"
            ).encode("utf-8")
        )

        packaged_binary = package / "bin" / binary_name
        if os_name == "macos":
            validate_macho(packaged_binary, arch)
        elif os_name == "linux":
            validate_elf(packaged_binary, arch)
        else:
            validate_pe(packaged_binary, arch)

        make_archive(package, archive_path, source_epoch, os_name)
        extracted = work / "extracted"
        with zipfile.ZipFile(archive_path) as archive:
            archive.extractall(extracted)
        installed = extracted / package_name
        installed_binary = installed / "bin" / binary_name
        if os_name != "windows":
            installed_binary.chmod(0o755)
        if run([str(installed_binary), "--version"]).strip() != expected_version:
            raise SystemExit("error: extracted compiler reports the wrong version")
        smoke_test(installed, os_name, binary_name, clang, work)

    digest = hashlib.sha256(archive_path.read_bytes()).hexdigest()
    checksum_path.write_bytes(f"{digest}  {archive_name}\n".encode("utf-8"))

    clang_version = run([clang, "--version"]).splitlines()[0]
    provenance = [
        f"version={version}",
        f"source_commit={commit}",
        f"tag={tag or 'untagged'}",
        f"dirty={1 if dirty else 0}",
        f"target={target}",
        f"archive={archive_name}",
        f"sha256={digest}",
        f"clang={clang_version}",
        f"host_os={platform.system()}",
        f"host_release={platform.release()}",
        f"host_arch={platform.machine()}",
        f"koralc_version={actual_version}",
        f"source_epoch={source_epoch}",
    ]
    provenance_path.write_bytes(("\n".join(provenance) + "\n").encode("utf-8"))

    print(f"Created {archive_path}")
    print(f"Checksum {checksum_path}")
    print(f"Provenance {provenance_path}")


if __name__ == "__main__":
    main()
