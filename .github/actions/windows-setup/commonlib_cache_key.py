"""Fingerprint the configured MSVC/Ninja CommonLibSSE build before cache restore."""

import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path


def cache_key(build: Path) -> str:
    configuration = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    cache = dict(re.findall(r"^([\w-]+):\w+=(.*)$", configuration, re.M))
    if cache.get("CMAKE_MSVC_DEBUG_INFORMATION_FORMAT") != "Embedded":
        raise ValueError("The archive cache requires embedded debug information (/Z7)")
    root = Path(cache["CMAKE_HOME_DIRECTORY"])
    revision = subprocess.check_output(
        ["git", "-C", root / "extern/CommonLibSSE-NG", "rev-parse", "HEAD"], text=True
    ).strip()
    # Expand response files too, including the librarian's list of objects.
    database = json.loads(
        subprocess.check_output([cache["CMAKE_MAKE_PROGRAM"], "-C", build, "-t", "compdb", "-x"])
    )
    commands = []
    for entry in database:
        output = Path(entry["output"])
        if "CommonLibSSE.dir" in output.parts or output == Path("lib/CommonLibSSE.lib"):
            commands.append(entry["command"])
    if not commands:
        raise ValueError("Missing configured CommonLibSSE build rules")
    rules = "\n".join(commands).replace(str(build), "<build>").replace(build.as_posix(), "<build>")
    compiler_file = next((build / "CMakeFiles").glob("*/CMakeCXXCompiler.cmake"))
    compiler = compiler_file.read_text(encoding="utf-8")
    version = re.search(r'^set\(CMAKE_CXX_COMPILER_VERSION "([^"]+)"\)', compiler, re.M).group(1)

    # The port ABIs include their transitive dependencies. The vendored hde64
    # decoder comes from FetchContent, outside both vcpkg and the submodule.
    status = (Path(cache["VCPKG_INSTALLED_DIR"]) / "vcpkg/status").read_text(encoding="utf-8")
    abis = sorted(re.findall(r"^Abi: (\S+)$", status, re.M))
    if not abis:
        raise ValueError("Missing installed vcpkg ABIs")
    files = [
        root / name for name in ("CMakeLists.txt", "plugin/CMakeLists.txt", "vcpkg.json", "vcpkg-configuration.json")
    ]
    files.extend(sorted((root / "cmake/triplets").glob("*.cmake")))
    if "hde64.c" in rules:
        hde = Path(cache.get("FETCHCONTENT_SOURCE_DIR_HDE64") or build / "_deps/hde64-src") / "src/hde"
        files.extend(hde / name for name in ("hde64.c", "hde64.h", "pstdint.h", "table64.h"))
    hashes = [hashlib.sha256(path.read_bytes()).hexdigest() for path in files]
    environment = {
        name: os.getenv(name) for name in ("VCToolsVersion", "WindowsSDKVersion", "INCLUDE", "CL", "_CL_", "LIB")
    }
    inputs = [revision, version, rules, environment, abis, hashes]
    return hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()


if __name__ == "__main__":
    print(cache_key(Path(sys.argv[1]).resolve()))
