#!/usr/bin/env python3
"""
Recursively bundles all non-system dynamic libraries (.dylib) into a macOS .app bundle's
Contents/Frameworks/ directory and rewrites install names to @executable_path/../Frameworks/
and @loader_path/ so the app runs 100% standalone without Homebrew.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path


def run(cmd):
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Command failed: {' '.join(cmd)}\n{res.stderr}")
    return res.stdout


def get_deps(binary_path: Path):
    out = run(["otool", "-L", str(binary_path)])
    deps = []
    lines = out.splitlines()[1:]  # skip header line
    for line in lines:
        line = line.strip()
        if not line:
            continue
        dep = line.split(" (", 1)[0].strip()
        deps.append(dep)
    return deps


def get_rpaths(binary_path: Path):
    out = run(["otool", "-l", str(binary_path)])
    rpaths = []
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if "cmd LC_RPATH" in line:
            for j in range(i + 1, min(i + 6, len(lines))):
                if "path " in lines[j]:
                    p = lines[j].strip().split("path ", 1)[1].split(" (offset", 1)[0].strip()
                    rpaths.append(p)
                    break
    return rpaths


def is_system_lib(dep: str) -> bool:
    return (
        dep.startswith("/System/Library/")
        or dep.startswith("/usr/lib/")
        or dep.startswith("@executable_path/")
    )


def resolve_dep(dep: str, parent_real_path: Path, parent_rpaths: list[str]) -> Path | None:
    if dep.startswith("/"):
        p = Path(dep)
        return p.resolve() if p.exists() else None
    if dep.startswith("@loader_path/"):
        rel = dep[len("@loader_path/"):]
        p = parent_real_path.parent / rel
        if p.exists():
            return p.resolve()
    if dep.startswith("@rpath/"):
        rel = dep[len("@rpath/"):]
        for rp in parent_rpaths:
            if rp.startswith("@loader_path"):
                rp_resolved = str(parent_real_path.parent) + rp[len("@loader_path"):]
            else:
                rp_resolved = rp
            p = Path(rp_resolved) / rel
            if p.exists():
                return p.resolve()
        # Homebrew fallback search
        for base in ["/opt/homebrew/lib", "/opt/homebrew/opt"]:
            p = Path(base) / rel
            if p.exists():
                return p.resolve()
    return None


def main():
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/App.app", file=sys.stderr)
        sys.exit(1)

    app_dir = Path(sys.argv[1]).resolve()
    exe_dir = app_dir / "Contents" / "MacOS"
    fw_dir = app_dir / "Contents" / "Frameworks"
    fw_dir.mkdir(parents=True, exist_ok=True)

    # Clear stale frameworks
    for old in fw_dir.glob("*.dylib"):
        old.unlink()

    main_exe = exe_dir / "MacLDACPlayer"
    if not main_exe.exists():
        raise FileNotFoundError(f"Executable not found: {main_exe}")

    # Map: real resolved source Path -> bundled filename in Contents/Frameworks/
    bundled: dict[Path, str] = {}
    # Queue of (bundled_path, original_source_path, is_main_exe)
    queue: list[tuple[Path, Path, bool]] = [(main_exe, main_exe, True)]
    visited: set[Path] = set()

    while queue:
        target_bin, orig_src, is_exe = queue.pop(0)
        if target_bin in visited:
            continue
        visited.add(target_bin)

        rpaths = get_rpaths(orig_src)
        deps = get_deps(target_bin)

        # Ensure writable for install_name_tool
        os.chmod(target_bin, os.stat(target_bin).st_mode | 0o200)

        if not is_exe:
            run(["install_name_tool", "-id", f"@loader_path/{target_bin.name}", str(target_bin)])

        for dep in deps:
            if is_system_lib(dep):
                continue
            # Skip self-id reference
            if not is_exe and dep == f"@loader_path/{target_bin.name}":
                continue

            resolved = resolve_dep(dep, orig_src, rpaths)
            if resolved is None:
                # Could be self-id with original path
                if not is_exe and Path(dep).name == target_bin.name:
                    continue
                raise RuntimeError(f"Could not resolve dependency '{dep}' of {orig_src}")

            if resolved not in bundled:
                # Use the basename from the original dep if nice (preserves ABI soname like libavcodec.63.dylib)
                soname = Path(dep).name if not dep.startswith("@") else resolved.name
                dst = fw_dir / soname
                if dst.exists() and resolved not in bundled:
                    soname = resolved.name
                    dst = fw_dir / soname
                shutil.copy2(resolved, dst)
                os.chmod(dst, 0o755)
                bundled[resolved] = soname
                queue.append((dst, resolved, False))

            soname = bundled[resolved]
            new_ref = f"@executable_path/../Frameworks/{soname}" if is_exe else f"@loader_path/{soname}"
            if dep != new_ref:
                run(["install_name_tool", "-change", dep, new_ref, str(target_bin)])

    # Ad-hoc sign every bundled dylib first
    dylibs = sorted(fw_dir.glob("*.dylib"))
    for d in dylibs:
        run(["codesign", "--force", "--sign", "-", str(d)])

    # Verify ZERO /opt/homebrew references remain
    for bin_path in [main_exe] + dylibs:
        for dep in get_deps(bin_path):
            if "/opt/homebrew" in dep or "/usr/local/" in dep:
                raise RuntimeError(f"Unbundled dependency still remains in {bin_path.name}: {dep}")

    print(f"==> Bundled {len(dylibs)} standalone dylibs into {fw_dir} (0 external Homebrew refs remaining!)")


if __name__ == "__main__":
    main()
