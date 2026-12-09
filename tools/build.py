#!/usr/bin/env python3
"""Headless C++23 module builder for Sable (no CMake required)."""

import argparse
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

STD_CPPM_CANDIDATES = [
    Path("/usr/lib/llvm-20/share/libc++/v1/std.cppm"),
    Path("/usr/lib/llvm-19/share/libc++/v1/std.cppm"),
    Path("/usr/share/libc++/v1/std.cppm"),
    Path("/usr/local/share/libc++/v1/std.cppm"),
]


def find_compiler(requested: str | None) -> str:
    if requested:
        return requested
    for name in ("clang++-20", "clang++-19", "clang++"):
        if shutil.which(name):
            return name
    sys.exit("error: no Clang C++23 compiler found (install clang-19 and libc++-19-dev)")


def find_std_cppm() -> Path:
    for p in STD_CPPM_CANDIDATES:
        if p.is_file():
            return p
    sys.exit("error: libc++ std.cppm not found (install libc++-19-dev)")


def parse_backends(spec: str) -> tuple[bool, bool, bool]:
    tokens = {t.strip().lower() for t in spec.split(",") if t.strip()}
    if not tokens or "all" in tokens:
        return True, True, True
    valid = {"windows", "win", "pe", "linux", "elf", "uefi", "bios", "efi"}
    unknown = tokens - valid
    if unknown:
        sys.exit(f"error: unknown backend(s): {', '.join(sorted(unknown))} (expected: all, windows, linux, uefi)")
    win = bool(tokens & {"windows", "win", "pe"})
    lin = bool(tokens & {"linux", "elf"})
    uefi = bool(tokens & {"uefi", "bios", "efi"})
    if not (win or lin or uefi):
        sys.exit("error: at least one backend must be enabled")
    return win, lin, uefi


def maybe_regenerate_stdlib() -> None:
    stdlib_dir = ROOT / "stdlib"
    stdlib_ixx = ROOT / "src" / "stdlib.ixx"
    gen_script = ROOT / "tools" / "generate-stdlib-module.py"
    if not gen_script.is_file() or not stdlib_dir.is_dir():
        return
    latest_src = max((p.stat().st_mtime for p in stdlib_dir.rglob("*") if p.is_file()), default=0.0)
    if not stdlib_ixx.is_file() or latest_src > stdlib_ixx.stat().st_mtime:
        subprocess.run([sys.executable, str(gen_script)], check=True)


def run_cmd(cmd: list[str], label: str) -> None:
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if proc.returncode != 0:
        sys.stderr.write(f"FAILED: {label}\n{proc.stdout}\n")
        raise RuntimeError(f"build failed at {label}")


def needs_rebuild(out: Path, inputs: list[Path]) -> bool:
    if not out.is_file():
        return True
    out_mtime = out.stat().st_mtime
    return any(inp.stat().st_mtime > out_mtime for inp in inputs if inp.exists())


def main() -> int:
    parser = argparse.ArgumentParser(description="Build Sable natively with Clang C++23 modules")
    parser.add_argument("--backends", default="all", help="Backends to compile in: all, or comma-separated windows,linux,uefi")
    parser.add_argument("--debug", action="store_true", help="Build unoptimized Debug binary with symbols")
    parser.add_argument("--out", type=Path, default=None, help="Output binary path (default: bin/sable)")
    parser.add_argument("--obj-dir", type=Path, default=None, help="Intermediate object/PCM directory")
    parser.add_argument("--compiler", default=None, help="C++ compiler binary (default: auto-detect clang++-19/20)")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4, help="Parallel compile jobs")
    parser.add_argument("--clean", action="store_true", help="Clean cached PCM/object files before building")
    args = parser.parse_args()

    win, lin, uefi = parse_backends(args.backends)
    cxx = find_compiler(args.compiler)
    std_cppm = find_std_cppm()

    tag = ("all" if (win and lin and uefi) else
           "-".join(k for k, on in (("win", win), ("linux", lin), ("uefi", uefi)) if on))
    mode = "debug" if args.debug else "release"
    obj_dir = args.obj_dir or (ROOT / "obj" / f"linux-{mode}-{tag}")
    pcm_dir = obj_dir / "pcm"
    out_bin = args.out or (ROOT / "bin" / "sable")

    if args.clean and obj_dir.exists():
        shutil.rmtree(obj_dir)
    pcm_dir.mkdir(parents=True, exist_ok=True)
    out_bin.parent.mkdir(parents=True, exist_ok=True)

    maybe_regenerate_stdlib()

    common_flags = [
        "-std=c++23",
        "-stdlib=libc++",
        f"-DSABLE_BACKEND_WINDOWS={int(win)}",
        f"-DSABLE_BACKEND_LINUX={int(lin)}",
        f"-DSABLE_BACKEND_UEFI={int(uefi)}",
        "-ffunction-sections",
        "-fdata-sections",
        f"-fprebuilt-module-path={pcm_dir}",
        *(["-O0", "-g", "-DOPUS_DEBUG"] if args.debug else ["-O3", "-DNDEBUG"]),
    ]

    # Invalidate cache if compiler/flags changed
    stamp_file = obj_dir / ".flags"
    stamp_val = f"{cxx}\n" + " ".join(common_flags)
    if not stamp_file.is_file() or stamp_file.read_text() != stamp_val:
        for f in obj_dir.rglob("*"):
            if f.is_file():
                f.unlink()
        stamp_file.write_text(stamp_val)

    t0 = time.perf_counter()

    # Step 1: std module
    std_pcm = pcm_dir / "std.pcm"
    std_obj = obj_dir / "std.o"
    if needs_rebuild(std_pcm, [std_cppm]):
        print("[std] precompiling std.cppm")
        run_cmd([cxx, *common_flags, "-Wno-reserved-module-identifier",
                 "-Wno-reserved-user-defined-literal", "-x", "c++-module",
                 "--precompile", str(std_cppm), "-o", str(std_pcm)], "std.pcm")
    if needs_rebuild(std_obj, [std_pcm]):
        run_cmd([cxx, "-std=c++23", *(["-O0", "-g"] if args.debug else ["-O3"]),
                 "-ffunction-sections", "-fdata-sections",
                 "-c", str(std_pcm), "-o", str(std_obj)], "std.o")

    # Module DAG grouped into parallel build layers
    backend_layer: list[tuple[str, str, list[str]]] = []
    backend_deps: list[str] = []
    if win:
        backend_layer.append(("sable.pe", "src/pe.ixx", ["sable.ast", "sable.types"]))
        backend_deps.append("sable.pe")
    if lin:
        backend_layer.append(("sable.elf", "src/elf.ixx", ["sable.ast", "sable.types"]))
        backend_deps.append("sable.elf")
    if uefi:
        backend_layer.append(("sable.uefi", "src/uefi.ixx", ["sable.ast", "sable.types"]))
        backend_deps.append("sable.uefi")

    layers: list[list[tuple[str, str, list[str]]]] = [
        [
            ("sable.types", "src/types.ixx", []),
            ("sable.stdlib", "src/stdlib.ixx", []),
        ],
        [
            ("sable.ast", "src/ast.ixx", ["sable.types"]),
            ("sable.errors", "src/errors.ixx", ["sable.types"]),
            ("sable.lexer", "src/lexer.ixx", ["sable.types"]),
            ("sable.x64", "src/x64.ixx", ["sable.types"]),
        ],
        [
            ("sable.parser", "src/parser.ixx", ["sable.types", "sable.lexer", "sable.ast", "sable.errors"]),
            ("sable.vectorize", "src/vectorize.ixx", ["sable.x64"]),
            ("sable.warnings", "src/warnings.ixx", ["sable.types", "sable.ast"]),
            *backend_layer,
        ],
        [
            ("sable.project", "src/project.ixx", ["sable.lexer", "sable.parser", "sable.ast"]),
            ("sable.codegen", "src/codegen.ixx", [
                "sable.types", "sable.ast", "sable.errors", "sable.x64",
                "sable.lexer", "sable.parser", "sable.stdlib", "sable.vectorize",
            ]),
        ],
        [
            ("sable", "src/sable.ixx", [
                "sable.types", "sable.lexer", "sable.parser", "sable.ast",
                "sable.codegen", "sable.x64", *backend_deps, "sable.errors", "sable.warnings",
            ]),
        ],
        [
            ("main", "src/main.ixx", ["sable", *backend_deps, "sable.project"]),
        ],
    ]

    obj_files = [std_obj]
    compile_obj_flags = ["-std=c++23", *(["-O0", "-g"] if args.debug else ["-O3"]),
                          "-ffunction-sections", "-fdata-sections", f"-fprebuilt-module-path={pcm_dir}"]

    def build_module(item: tuple[str, str, list[str]]) -> Path:
        mod_name, src_rel, deps = item
        src_path = ROOT / src_rel
        out_pcm = pcm_dir / f"{mod_name}.pcm"
        out_obj = obj_dir / f"{mod_name}.o"
        dep_pcms = [std_pcm, *(pcm_dir / f"{d}.pcm" for d in deps)]
        if needs_rebuild(out_pcm, [src_path, *dep_pcms]):
            print(f"[{mod_name}] compiling {src_rel}")
            run_cmd([cxx, *common_flags, "-x", "c++-module", "--precompile",
                     str(src_path), "-o", str(out_pcm)], f"{mod_name}.pcm")
        if needs_rebuild(out_obj, [out_pcm]):
            run_cmd([cxx, *compile_obj_flags, "-c", str(out_pcm), "-o", str(out_obj)], f"{mod_name}.o")
        return out_obj

    try:
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            for layer in layers:
                if not layer:
                    continue
                obj_files.extend(list(pool.map(build_module, layer)))
    except RuntimeError:
        return 1

    if needs_rebuild(out_bin, obj_files):
        print(f"[link] {out_bin}")
        link_cmd = [
            cxx, *(str(o) for o in obj_files),
            "-stdlib=libc++", "-fuse-ld=lld", "-Wl,--gc-sections", "-pthread",
            *([] if args.debug else ["-Wl,--strip-all"]),
            "-o", str(out_bin),
        ]
        try:
            run_cmd(link_cmd, "link")
        except RuntimeError:
            return 1

    elapsed = time.perf_counter() - t0
    size = out_bin.stat().st_size
    enabled = ", ".join(k for k, on in (("windows", win), ("linux", lin), ("uefi/bios", uefi)) if on)
    print(f"Built {out_bin} ({size:,} bytes, {elapsed:.2f}s) [backends: {enabled}]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
