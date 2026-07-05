from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path


ROOT = Path(__file__).resolve().parent
NATIVE_DIR = ROOT / "native"
BUILD_ROOT = ROOT / "build" / "native"
RUNTIME_NATIVE_DIR = ROOT / "runtime" / "native"
ACTIVE_DLL_PATH_FILE = RUNTIME_NATIVE_DIR / "active_dll.json"
DEFAULT_OUTPUT_NAME = "wirehid_capture_native"
BUNDLED_DLL_NAME = f"{DEFAULT_OUTPUT_NAME}.dll"
NATIVE_SOURCES = (
    NATIVE_DIR / "CMakeLists.txt",
    NATIVE_DIR / "wirehid_capture.c",
    Path(__file__).resolve(),
)


def _find_executable(name: str) -> str | None:
    return shutil.which(name)


def _read_active_dll_path() -> Path | None:
    try:
        payload = json.loads(ACTIVE_DLL_PATH_FILE.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError, FileNotFoundError):
        legacy_path = BUILD_ROOT / f"{DEFAULT_OUTPUT_NAME}.dll"
        return legacy_path if legacy_path.exists() else None

    path_text = str(payload.get("dll_path", "")).strip()
    if not path_text:
        return None

    dll_path = Path(path_text)
    return dll_path if dll_path.exists() else None


def _native_sources_newer_than(dll_path: Path) -> bool:
    try:
        dll_mtime = dll_path.stat().st_mtime
    except OSError:
        return True
    for source in NATIVE_SOURCES:
        try:
            if source.stat().st_mtime > dll_mtime:
                return True
        except OSError:
            continue
    return False


def _write_active_dll_path(dll_path: Path) -> None:
    RUNTIME_NATIVE_DIR.mkdir(parents=True, exist_ok=True)
    ACTIVE_DLL_PATH_FILE.write_text(
        json.dumps(
            {
                "dll_path": str(dll_path),
                "updated_at": int(time.time()),
            },
            indent=2,
        ),
        encoding="utf-8",
    )


def get_active_dll_path() -> Path:
    if getattr(sys, "frozen", False):
        resource_root = Path(getattr(sys, "_MEIPASS", Path(sys.executable).resolve().parent))
        for candidate in (
            resource_root / "native" / BUNDLED_DLL_NAME,
            Path(sys.executable).resolve().parent / "native" / BUNDLED_DLL_NAME,
        ):
            if candidate.exists():
                return candidate

    dll_path = _read_active_dll_path()
    if dll_path is not None:
        return dll_path
    return BUILD_ROOT / f"{DEFAULT_OUTPUT_NAME}.dll"


def _make_build_identity(force: bool) -> tuple[Path, str]:
    python_tag = f"py{sys.version_info.major}{sys.version_info.minor}"
    if force:
        stamp = time.strftime("%Y%m%d_%H%M%S")
        output_name = f"{DEFAULT_OUTPUT_NAME}_{python_tag}_{stamp}"
    else:
        output_name = f"{DEFAULT_OUTPUT_NAME}_{python_tag}"
    return BUILD_ROOT / output_name, output_name


def build_native(force: bool = False) -> Path:
    if not force:
        current = _read_active_dll_path()
        if current is not None and not _native_sources_newer_than(current):
            return current

    cmake = _find_executable("cmake")
    gcc = _find_executable("gcc")
    ninja = _find_executable("ninja")
    mingw_make = _find_executable("mingw32-make")

    if not cmake or not gcc:
        missing = [name for name, value in {"cmake": cmake, "gcc": gcc}.items() if not value]
        raise RuntimeError(f"Missing required build tools: {', '.join(missing)}")
    if ninja:
        generator = "Ninja"
    elif mingw_make:
        generator = "MinGW Makefiles"
    else:
        raise RuntimeError("Missing required build tool: install 'ninja' or 'mingw32-make'.")

    build_dir, output_name = _make_build_identity(force=force)
    dll_path = build_dir / f"{output_name}.dll"
    build_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    compiler_dir = str(Path(gcc).parent)
    env["PATH"] = compiler_dir + os.pathsep + env.get("PATH", "")

    configure_cmd = [
        cmake,
        "-S",
        str(NATIVE_DIR),
        "-B",
        str(build_dir),
        "-G",
        generator,
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={gcc}",
        f"-DWIREHID_NATIVE_OUTPUT_NAME={output_name}",
    ]

    subprocess.run(configure_cmd, check=True, env=env)

    build_cmd = [cmake, "--build", str(build_dir)]
    result = subprocess.run(build_cmd, check=False, env=env, capture_output=True, text=True)
    if result.returncode != 0:
        details = "\n".join(part for part in (result.stdout.strip(), result.stderr.strip()) if part)
        raise RuntimeError(details or f"Native build failed with exit code {result.returncode}")

    if not dll_path.exists():
        raise RuntimeError(f"Build finished but DLL was not found at {dll_path}")

    _write_active_dll_path(dll_path)
    return dll_path


def main() -> int:
    force = "--force" in sys.argv
    print(build_native(force=force))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
