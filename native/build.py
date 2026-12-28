#!/usr/bin/env python3
"""Build xum native bridges for macOS, Linux, and Windows (native + cross-compile).

Features:
  - Parallel per-TU `.o` compilation via ThreadPoolExecutor
  - Content-hash incremental `.o` and link-stamp cache under `native/.cache/`
  - Shared-TU deduplication (e.g. `xum_apple_shared.m` compiled once)
  - Symbol visibility stripping & dead-code elimination flags

Usage:
  python3 native/build.py [--target host|macos|linux|windows] [--out-dir <dir>]

Targets:
  macos   -> libxum_apple_media.dylib, libxum_apple_ai.dylib,
             libxum_av1_plugin.dylib (optional), libxum_audio_bridge.dylib,
             libxum_portable_media.dylib, libxum_onnx_bridge.dylib
  linux   -> libxum_portable_media.so, libxum_onnx_bridge.so,
             libxum_audio_bridge.so, libxum_av1_plugin.so (optional)
  windows -> xum_portable_media.dll, xum_onnx_bridge.dll,
             xum_audio_bridge.dll, xum_av1_plugin.dll (optional)
"""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
CACHE_ROOT = HERE / ".cache"

APPLE_MEDIA_SRCS = [
    HERE / "videotoolbox" / "xum_apple_media.m",
    HERE / "videotoolbox" / "xum_metal_abr.m",
    HERE / "videotoolbox" / "xum_metal_dual.m",
    HERE / "videotoolbox" / "xum_metal_proc.m",
    HERE / "videotoolbox" / "xum_metal_grid.m",
    HERE / "videotoolbox" / "xum_metal_motion.m",
    HERE / "videotoolbox" / "xum_metal_nle.m",
    HERE / "videotoolbox" / "xum_metal_decode.m",
    HERE / "videotoolbox" / "xum_apple_shared.m",
    HERE / "videotoolbox" / "xum_apple_capture.m",
    HERE / "videotoolbox" / "xum_apple_live_enc.m",
]
APPLE_MEDIA_FRAMEWORKS = [
    "Foundation",
    "AVFoundation",
    "CoreAudio",
    "ScreenCaptureKit",
    "Metal",
    "VideoToolbox",
    "CoreMedia",
    "CoreVideo",
    "IOSurface",
    "CoreGraphics",
    "CoreText",
]
APPLE_AI_SRCS = [
    HERE / "videotoolbox" / "xum_metal_vision.m",
    HERE / "videotoolbox" / "xum_metal_coreml.m",
    HERE / "videotoolbox" / "xum_apple_shared.m",
]
APPLE_AI_FRAMEWORKS = [
    "Foundation",
    "Metal",
    "VideoToolbox",
    "CoreMedia",
    "CoreVideo",
    "IOSurface",
    "CoreGraphics",
    "Vision",
    "CoreML",
]

AV1_SRC = HERE / "av1" / "xum_av1_plugin.c"
AUDIO_SRC = HERE / "audio" / "xum_audio_bridge.c"
WHISPER_SRC = HERE / "audio" / "xum_whisper_bridge.c"
SOUND_AI_SRC = HERE / "audio" / "xum_sound_ai.m"
PORTABLE_DIR = HERE / "portable"
PORTABLE_SRC = PORTABLE_DIR / "xum_portable_media.c"
PORTABLE_VIDEO_SRC = PORTABLE_DIR / "xum_portable_video.c"
PORTABLE_IMG_SRC = PORTABLE_DIR / "xum_portable_img.c"
PORTABLE_CAPTURE_SRC = PORTABLE_DIR / "xum_portable_capture.c"
AI_DIR = HERE / "ai"
ONNX_SRC = AI_DIR / "xum_onnx_bridge.c"

WARN_FLAGS = ["-O3", "-Wall", "-Wextra", "-Wno-unused-parameter"]
MAC_LINK_OPT_FLAGS = ["-Wl,-exported_symbol,_xum_*", "-Wl,-dead_strip", "-Wl,-x"]
GNU_SECTION_FLAGS = ["-ffunction-sections", "-fdata-sections"]
GNU_LINK_GC_FLAGS = ["-Wl,--gc-sections", "-Wl,-s"]


def require_file(path: Path, label: str):
    if not path.is_file():
        raise FileNotFoundError(f"Missing required {label} source: {path}")


def run_cmd(cmd, cwd=None):
    subprocess.run(cmd, check=True, cwd=cwd)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def compute_headers_digest() -> str:
    h = hashlib.sha256()
    hdrs = sorted(HERE.rglob("*.h"))
    for p in hdrs:
        if ".cache" in p.parts:
            continue
        rel = p.relative_to(HERE).as_posix()
        h.update(rel.encode("utf-8"))
        h.update(b"\0")
        h.update(p.read_bytes())
        h.update(b"\0")
    return h.hexdigest()


def compiler_fingerprint(cc: str) -> str:
    try:
        out = subprocess.check_output([cc, "--version"], stderr=subprocess.STDOUT, text=True)
        return sha256_bytes(f"{cc}\n{out}".encode("utf-8", errors="replace"))[:16]
    except Exception:
        return sha256_bytes(cc.encode("utf-8"))[:16]


def obj_cache_key(cc_fp: str, headers_digest: str, src: Path, cflags) -> str:
    h = hashlib.sha256()
    h.update(cc_fp.encode("utf-8"))
    h.update(b"\0")
    h.update(headers_digest.encode("utf-8"))
    h.update(b"\0")
    h.update(src.resolve().as_posix().encode("utf-8"))
    h.update(b"\0")
    h.update("\x1f".join(cflags).encode("utf-8"))
    h.update(b"\0")
    h.update(src.read_bytes())
    return h.hexdigest()[:16]


def link_stamp_path(cache_dir: Path, out_path: Path) -> Path:
    path_tag = sha256_bytes(str(out_path.resolve()).encode("utf-8"))[:8]
    return cache_dir / f"{out_path.name}.{path_tag}.stamp.json"


def stamp_matches(stamp_file: Path, out_path: Path, expected_hash: str) -> bool:
    if not out_path.is_file() or not stamp_file.is_file():
        return False
    try:
        data = json.loads(stamp_file.read_text(encoding="utf-8"))
        st = out_path.stat()
        return (
            data.get("hash") == expected_hash
            and data.get("size") == st.st_size
            and data.get("mtime_ns") == st.st_mtime_ns
        )
    except Exception:
        return False


def write_stamp(stamp_file: Path, out_path: Path, link_hash: str):
    st = out_path.stat()
    stamp_file.parent.mkdir(parents=True, exist_ok=True)
    tmp = stamp_file.with_suffix(".tmp")
    tmp.write_text(
        json.dumps({"hash": link_hash, "size": st.st_size, "mtime_ns": st.st_mtime_ns}),
        encoding="utf-8",
    )
    tmp.replace(stamp_file)


def atomic_link(out_path: Path, link_fn, link_hash: str, cache_dir: Path, codesign_macos: bool = False):
    """Link into a same-filesystem .tmp staging directory, optionally codesign, atomically replace, and stamp."""
    sf = link_stamp_path(cache_dir, out_path)
    if stamp_matches(sf, out_path, link_hash):
        print(f"Up-to-date {out_path}")
        return
    out_path.parent.mkdir(parents=True, exist_ok=True)
    stage_dir = Path(tempfile.mkdtemp(prefix=f".{out_path.name}.", suffix=".tmp", dir=str(out_path.parent)))
    staged = stage_dir / out_path.name
    try:
        link_fn(staged, stage_dir)
        if not staged.is_file():
            raise RuntimeError(f"Linker did not produce expected artifact: {staged}")
        if codesign_macos:
            run_cmd(["codesign", "--force", "--sign", "-", str(staged)])
        staged.replace(out_path)
        write_stamp(sf, out_path, link_hash)
    finally:
        shutil.rmtree(stage_dir, ignore_errors=True)
    print(f"Built {out_path}")


def compile_objects_parallel(cache_dir: Path, jobs):
    """Compile unique (cc, cflags, src, obj_path) tasks in parallel with atomic `.o` placement.

    `jobs` is a dict mapping `obj_path` -> (cmd_list, cwd_or_None).
    """
    cache_dir.mkdir(parents=True, exist_ok=True)
    pending = [(obj_path, cmd, cwd) for obj_path, (cmd, cwd) in jobs.items() if not obj_path.is_file()]
    if not pending:
        return
    max_workers = max(1, min(len(pending), os.cpu_count() or 4))

    def _compile_one(item):
        obj_path, cmd, cwd = item
        fd, tmp_name = tempfile.mkstemp(prefix=f".{obj_path.stem}.", suffix=".o.tmp", dir=str(obj_path.parent))
        os.close(fd)
        tmp_obj = Path(tmp_name)
        try:
            real_cmd = [str(tmp_obj) if tok == "__OUT_OBJ__" else tok for tok in cmd]
            run_cmd(real_cmd, cwd=cwd)
            if not tmp_obj.is_file():
                raise RuntimeError(f"Compiler did not produce object file: {tmp_obj}")
            tmp_obj.replace(obj_path)
        finally:
            if tmp_obj.exists():
                try:
                    tmp_obj.unlink()
                except OSError:
                    pass
        return obj_path

    with ThreadPoolExecutor(max_workers=max_workers) as pool:
        futs = [pool.submit(_compile_one, item) for item in pending]
        first_err = None
        for fut in as_completed(futs):
            try:
                fut.result()
            except Exception as exc:
                if first_err is None:
                    first_err = exc
        if first_err is not None:
            raise first_err


def has_av1_headers(inc_dirs) -> bool:
    has_svt = any((Path(d) / "svt-av1" / "EbSvtAv1Enc.h").is_file() for d in inc_dirs)
    has_dav1d = any((Path(d) / "dav1d" / "dav1d.h").is_file() for d in inc_dirs)
    return has_svt and has_dav1d


def query_compiler_sysroot(cc: str) -> str:
    try:
        out = subprocess.check_output([cc, "-print-sysroot"], stderr=subprocess.DEVNULL, text=True).strip()
        return out
    except Exception:
        return ""


def collect_unique_dirs(candidates):
    seen = set()
    dirs = []
    for raw in candidates:
        if not raw:
            continue
        p = Path(raw)
        if p.is_dir():
            s = str(p)
            if s not in seen:
                seen.add(s)
                dirs.append(s)
    return dirs


def compute_link_hash(cc_fp: str, link_flags, obj_keys) -> str:
    payload = cc_fp + "\0" + "\x1f".join(link_flags) + "\0" + "\x1f".join(obj_keys)
    return sha256_bytes(payload.encode("utf-8"))[:20]


# ---------------------------------------------------------------------------
# macOS target (Apple Silicon / Darwin)
# ---------------------------------------------------------------------------
def build_macos(out_dir: Path):
    if sys.platform != "darwin":
        raise RuntimeError("Target 'macos' requires a macOS host with Xcode/xcrun toolchain")

    cc = subprocess.check_output(["xcrun", "--find", "clang"], text=True).strip()
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    mac_inc_dirs = collect_unique_dirs(["/opt/homebrew/include", "/usr/local/include"])

    cache_dir = CACHE_ROOT / f"macos-{platform.machine()}"
    headers_digest = compute_headers_digest()
    cc_fp = compiler_fingerprint(cc + f"|{sdk}")

    compile_jobs = {}

    def plan_tu(src: Path, cflags):
        key = obj_cache_key(cc_fp, headers_digest, src, cflags)
        obj_path = cache_dir / f"{src.stem}.{key}.o"
        if obj_path not in compile_jobs:
            compile_jobs[obj_path] = ([cc, *cflags, "-c", str(src), "-o", "__OUT_OBJ__"], None)
        return obj_path, key

    # Validate sources
    for src in APPLE_MEDIA_SRCS:
        require_file(src, "Apple Metal/VideoToolbox")
    for src in APPLE_AI_SRCS:
        require_file(src, "Apple ANE Vision/CoreML")
    require_file(AUDIO_SRC, "audio bridge")
    require_file(WHISPER_SRC, "whisper audio bridge")
    require_file(PORTABLE_SRC, "portable media bridge")
    require_file(PORTABLE_VIDEO_SRC, "portable video codec bridge")
    require_file(PORTABLE_IMG_SRC, "portable image codec bridge")
    require_file(PORTABLE_CAPTURE_SRC, "portable capture bridge")
    require_file(ONNX_SRC, "ONNX AI bridge")

    # Shared ObjC flags so xum_apple_shared.m compiles ONCE across apple_media & apple_ai
    objc_flags = [*WARN_FLAGS, "-fobjc-arc", "-isysroot", sdk]
    media_objs = [plan_tu(s, objc_flags) for s in APPLE_MEDIA_SRCS]
    ai_objs = [plan_tu(s, objc_flags) for s in APPLE_AI_SRCS]

    av1_objs = None
    if AV1_SRC.is_file() and has_av1_headers(mac_inc_dirs):
        av1_cflags = [*WARN_FLAGS, "-isysroot", sdk, "-I", str(PORTABLE_DIR)]
        for d in mac_inc_dirs:
            av1_cflags += ["-I", d]
        av1_objs = [plan_tu(AV1_SRC, av1_cflags)]

    audio_cflags = [*WARN_FLAGS, "-isysroot", sdk, "-I", str(PORTABLE_DIR)]
    for d in mac_inc_dirs:
        audio_cflags += ["-I", d]
    audio_objs = [plan_tu(AUDIO_SRC, audio_cflags), plan_tu(WHISPER_SRC, audio_cflags)]
    has_sound_ai = SOUND_AI_SRC.is_file()
    if has_sound_ai:
        sound_cflags = [*audio_cflags, "-fobjc-arc"]
        audio_objs.append(plan_tu(SOUND_AI_SRC, sound_cflags))

    port_cflags = [*WARN_FLAGS, "-isysroot", sdk, "-I", str(PORTABLE_DIR)]
    port_objs = [
        plan_tu(s, port_cflags)
        for s in (PORTABLE_SRC, PORTABLE_VIDEO_SRC, PORTABLE_IMG_SRC, PORTABLE_CAPTURE_SRC)
    ]

    onnx_cflags = [*WARN_FLAGS, "-isysroot", sdk, "-I", str(PORTABLE_DIR), "-I", str(AI_DIR)]
    onnx_objs = [plan_tu(ONNX_SRC, onnx_cflags)]

    # Compile all uncached .o files in parallel
    compile_objects_parallel(cache_dir, compile_jobs)

    # Link targets (each skipped if stamp matches)
    def link_dylib(name: str, objs, link_extra):
        out_path = out_dir / name
        base_link = [
            "-dynamiclib",
            "-isysroot", sdk,
            "-install_name", f"@rpath/{name}",
            *MAC_LINK_OPT_FLAGS,
            *link_extra,
        ]
        lhash = compute_link_hash(cc_fp, base_link, [k for _, k in objs])

        def _link(staged: Path, _stage_dir: Path):
            cmd = [cc, *base_link, *[str(o) for o, _ in objs], "-o", str(staged)]
            run_cmd(cmd)

        atomic_link(out_path, _link, lhash, cache_dir, codesign_macos=True)

    # 1. libxum_apple_media.dylib
    media_fw = []
    for fw in APPLE_MEDIA_FRAMEWORKS:
        media_fw += ["-framework", fw]
    link_dylib("libxum_apple_media.dylib", media_objs, media_fw)

    # 1b. libxum_apple_ai.dylib
    ai_fw = []
    for fw in APPLE_AI_FRAMEWORKS:
        ai_fw += ["-framework", fw]
    link_dylib("libxum_apple_ai.dylib", ai_objs, ai_fw)

    # 2. libxum_av1_plugin.dylib (optional)
    if av1_objs is not None:
        link_dylib("libxum_av1_plugin.dylib", av1_objs, ["-lpthread"])
    else:
        print("Skipping optional macOS AV1 plugin bridge (svt-av1/dav1d headers not found)")

    # 3. libxum_audio_bridge.dylib
    audio_link = []
    if has_sound_ai:
        audio_link += [
            "-framework", "Foundation",
            "-framework", "AVFoundation",
            "-framework", "CoreMedia",
            "-framework", "SoundAnalysis",
        ]
    audio_link += ["-framework", "AudioToolbox", "-lpthread"]
    link_dylib("libxum_audio_bridge.dylib", audio_objs, audio_link)

    # 4. libxum_portable_media.dylib
    link_dylib("libxum_portable_media.dylib", port_objs, ["-lpthread", "-lm"])

    # 5. libxum_onnx_bridge.dylib
    link_dylib("libxum_onnx_bridge.dylib", onnx_objs, ["-lpthread", "-lm"])


# ---------------------------------------------------------------------------
# Linux target (native or CC cross-compile)
# ---------------------------------------------------------------------------
def resolve_linux_compiler() -> str:
    env_cc = os.environ.get("LINUX_CC")
    if env_cc:
        return env_cc
    if sys.platform.startswith("linux"):
        for cand in (
            os.environ.get("CC"),
            shutil.which("cc"),
            shutil.which("gcc"),
            shutil.which("clang"),
        ):
            if cand:
                return cand
        raise RuntimeError("No C compiler found for Linux target (set LINUX_CC/CC or install cc/gcc/clang)")
    for cand in (
        shutil.which("aarch64-linux-gnu-gcc"),
        "/opt/homebrew/bin/aarch64-linux-gnu-gcc",
        "/usr/local/bin/aarch64-linux-gnu-gcc",
        shutil.which("x86_64-linux-gnu-gcc"),
        os.environ.get("CC"),
    ):
        if cand and (Path(cand).is_file() or shutil.which(cand)):
            return cand
    raise RuntimeError(
        "No Linux cross-compiler found (set LINUX_CC or install aarch64-linux-gnu-gcc / x86_64-linux-gnu-gcc)"
    )


def build_linux(out_dir: Path):
    cc = resolve_linux_compiler()

    cand_inc = []
    for env_key in ("LINUX_INCLUDE_DIR", "C_INCLUDE_PATH"):
        val = os.environ.get(env_key, "")
        if val:
            cand_inc.extend(val.split(os.pathsep))
    sysroot = query_compiler_sysroot(cc)
    if sysroot:
        cand_inc.extend([
            str(Path(sysroot) / "usr" / "include"),
            str(Path(sysroot) / "include"),
        ])
    if sys.platform.startswith("linux"):
        cand_inc.extend(["/usr/include", "/usr/local/include"])
    linux_inc_dirs = collect_unique_dirs(cand_inc)

    cache_dir = CACHE_ROOT / f"linux-{Path(cc).name}"
    headers_digest = compute_headers_digest()
    cc_fp = compiler_fingerprint(cc)
    compile_jobs = {}

    def plan_tu(src: Path, cflags):
        key = obj_cache_key(cc_fp, headers_digest, src, cflags)
        obj_path = cache_dir / f"{src.stem}.{key}.o"
        if obj_path not in compile_jobs:
            compile_jobs[obj_path] = ([cc, *cflags, "-c", str(src), "-o", "__OUT_OBJ__"], None)
        return obj_path, key

    require_file(PORTABLE_SRC, "portable media bridge")
    require_file(PORTABLE_VIDEO_SRC, "portable video codec bridge")
    require_file(PORTABLE_IMG_SRC, "portable image codec bridge")
    require_file(PORTABLE_CAPTURE_SRC, "portable capture bridge")
    require_file(ONNX_SRC, "ONNX AI bridge")
    require_file(AUDIO_SRC, "audio bridge")
    require_file(WHISPER_SRC, "whisper audio bridge")

    base_cf = [*WARN_FLAGS, "-fPIC", *GNU_SECTION_FLAGS]
    port_cf = [*base_cf, "-I", str(PORTABLE_DIR)]
    port_objs = [
        plan_tu(s, port_cf)
        for s in (PORTABLE_SRC, PORTABLE_VIDEO_SRC, PORTABLE_IMG_SRC, PORTABLE_CAPTURE_SRC)
    ]

    onnx_cf = [*base_cf, "-I", str(PORTABLE_DIR), "-I", str(AI_DIR)]
    onnx_objs = [plan_tu(ONNX_SRC, onnx_cf)]

    audio_cf = [*base_cf, "-I", str(PORTABLE_DIR)]
    for d in linux_inc_dirs:
        if d != "/usr/include":
            audio_cf += ["-I", d]
    audio_objs = [plan_tu(AUDIO_SRC, audio_cf), plan_tu(WHISPER_SRC, audio_cf)]

    av1_objs = None
    if AV1_SRC.is_file() and has_av1_headers(linux_inc_dirs):
        av1_objs = [plan_tu(AV1_SRC, audio_cf)]

    compile_objects_parallel(cache_dir, compile_jobs)

    def link_so(name: str, objs, libs):
        out_path = out_dir / name
        base_link = ["-shared", "-fPIC", *GNU_LINK_GC_FLAGS]
        lhash = compute_link_hash(cc_fp, [*base_link, *libs], [k for _, k in objs])

        def _link(staged: Path, _stage_dir: Path):
            run_cmd([cc, *base_link, *[str(o) for o, _ in objs], *libs, "-o", str(staged)])

        atomic_link(out_path, _link, lhash, cache_dir)

    link_so("libxum_portable_media.so", port_objs, ["-ldl", "-lpthread", "-lm"])
    link_so("libxum_onnx_bridge.so", onnx_objs, ["-ldl", "-lpthread", "-lm"])
    link_so("libxum_audio_bridge.so", audio_objs, ["-ldl", "-lpthread", "-lm"])
    if av1_objs is not None:
        link_so("libxum_av1_plugin.so", av1_objs, ["-ldl", "-lpthread"])
    else:
        print("Skipping optional Linux AV1 plugin bridge (svt-av1/dav1d headers not found)")


# ---------------------------------------------------------------------------
# Windows target (native MSVC/MinGW/Clang or MinGW-w64 cross-compile)
# ---------------------------------------------------------------------------
def resolve_windows_compiler() -> str:
    env_cc = os.environ.get("WIN_CC")
    if env_cc:
        return env_cc
    if sys.platform in ("win32", "cygwin", "msys"):
        for cand in (os.environ.get("CC"), shutil.which("gcc"), shutil.which("clang"), shutil.which("cl")):
            if cand:
                return cand
        raise RuntimeError("No Windows C compiler found (set WIN_CC or install gcc/clang/cl)")
    for cand in (
        shutil.which("x86_64-w64-mingw32-gcc"),
        "/opt/homebrew/bin/x86_64-w64-mingw32-gcc",
        "/usr/local/bin/x86_64-w64-mingw32-gcc",
        shutil.which("x86_64-w64-mingw32-clang"),
    ):
        if cand and Path(cand).is_file():
            return cand
    raise RuntimeError(
        "No Windows cross-compiler found (set WIN_CC or install x86_64-w64-mingw32-gcc)"
    )


def build_windows(out_dir: Path):
    cc = resolve_windows_compiler()
    cc_name = Path(cc).name.lower()
    is_msvc = Path(cc).stem.lower() == "cl"
    is_mingw_gcc = (not is_msvc) and ("mingw" in cc_name or "gcc" in cc_name)

    cand_inc = []
    win_inc_env = os.environ.get("WIN_INCLUDE_DIR", "")
    if win_inc_env:
        cand_inc.extend(win_inc_env.split(os.pathsep))
    if not is_msvc:
        sysroot = query_compiler_sysroot(cc)
        if sysroot:
            sr = Path(sysroot)
            cand_inc.extend([
                str(sr / "x86_64-w64-mingw32" / "include"),
                str(sr / "include"),
                str(sr / "mingw" / "include"),
            ])
    if sys.platform in ("win32", "cygwin", "msys"):
        cand_inc.extend(["/mingw64/include", "C:/msys64/mingw64/include"])
    win_inc_dirs = collect_unique_dirs(cand_inc)

    cache_dir = CACHE_ROOT / f"windows-{Path(cc).name}"
    headers_digest = compute_headers_digest()
    cc_fp = compiler_fingerprint(cc)

    require_file(PORTABLE_SRC, "portable media bridge")
    require_file(PORTABLE_VIDEO_SRC, "portable video codec bridge")
    require_file(PORTABLE_IMG_SRC, "portable image codec bridge")
    require_file(PORTABLE_CAPTURE_SRC, "portable capture bridge")
    require_file(ONNX_SRC, "ONNX AI bridge")
    require_file(AUDIO_SRC, "audio bridge")
    require_file(WHISPER_SRC, "whisper audio bridge")

    if is_msvc:
        def _compile_win_msvc(src, out_name: str, extra_incs=None, extra_libs=None):
            extra_incs = extra_incs or []
            src_list = [str(s) for s in src] if isinstance(src, (list, tuple)) else [str(src)]
            out_path = out_dir / out_name
            flags = ["/nologo", "/O2", "/W3", "/LD", "/Gy", "/Gw", f"/I{PORTABLE_DIR}"]
            for inc in extra_incs:
                flags.append(f"/I{inc}")
            link_tail = ["/link", "/OPT:REF", "/OPT:ICF"]
            h = hashlib.sha256()
            h.update((cc_fp + headers_digest + "\x1f".join(flags + link_tail)).encode("utf-8"))
            for s in src_list:
                h.update(Path(s).read_bytes())
            lhash = h.hexdigest()[:20]

            def _build(staged: Path, stage_dir: Path):
                run_cmd([cc, *flags, *src_list, f"/Fe:{staged}", *link_tail], cwd=str(stage_dir))

            atomic_link(out_path, _build, lhash, cache_dir)

        _compile_win_msvc([PORTABLE_SRC, PORTABLE_VIDEO_SRC, PORTABLE_IMG_SRC, PORTABLE_CAPTURE_SRC], "xum_portable_media.dll")
        _compile_win_msvc(ONNX_SRC, "xum_onnx_bridge.dll", extra_incs=[AI_DIR])
        _compile_win_msvc([AUDIO_SRC, WHISPER_SRC], "xum_audio_bridge.dll")
        if AV1_SRC.is_file() and has_av1_headers(win_inc_dirs):
            _compile_win_msvc(AV1_SRC, "xum_av1_plugin.dll", extra_incs=win_inc_dirs)
        else:
            print("Skipping optional Windows AV1 plugin bridge (svt-av1/dav1d headers not found for Windows target)")
        return

    compile_jobs = {}

    def plan_tu(src: Path, cflags):
        key = obj_cache_key(cc_fp, headers_digest, src, cflags)
        obj_path = cache_dir / f"{src.stem}.{key}.o"
        if obj_path not in compile_jobs:
            compile_jobs[obj_path] = ([cc, *cflags, "-c", str(src), "-o", "__OUT_OBJ__"], None)
        return obj_path, key

    base_cf = [*WARN_FLAGS, *GNU_SECTION_FLAGS, "-I", str(PORTABLE_DIR)]
    port_objs = [
        plan_tu(s, base_cf)
        for s in (PORTABLE_SRC, PORTABLE_VIDEO_SRC, PORTABLE_IMG_SRC, PORTABLE_CAPTURE_SRC)
    ]
    onnx_objs = [plan_tu(ONNX_SRC, [*base_cf, "-I", str(AI_DIR)])]
    audio_objs = [plan_tu(AUDIO_SRC, base_cf), plan_tu(WHISPER_SRC, base_cf)]
    av1_objs = None
    if AV1_SRC.is_file() and has_av1_headers(win_inc_dirs):
        av1_cf = [*base_cf]
        for inc in win_inc_dirs:
            av1_cf += ["-I", str(inc)]
        av1_objs = [plan_tu(AV1_SRC, av1_cf)]

    compile_objects_parallel(cache_dir, compile_jobs)

    def link_dll(name: str, objs, extra_libs=None):
        extra_libs = extra_libs or []
        out_path = out_dir / name
        base_link = ["-shared", *GNU_LINK_GC_FLAGS]
        if is_mingw_gcc:
            base_link.extend(["-static-libgcc", "-static"])
        lhash = compute_link_hash(cc_fp, [*base_link, *extra_libs], [k for _, k in objs])

        def _link(staged: Path, _stage_dir: Path):
            run_cmd([cc, *base_link, *[str(o) for o, _ in objs], *extra_libs, "-o", str(staged)])

        atomic_link(out_path, _link, lhash, cache_dir)

    # 1. xum_portable_media.dll (includes Windows Media Foundation H.264 dec/enc MFT libs)
    link_dll("xum_portable_media.dll", port_objs, ["-lgdi32", "-luser32", "-lwinmm", "-lmfplat", "-lmfuuid", "-lole32", "-lm"])
    # 2. xum_onnx_bridge.dll
    link_dll("xum_onnx_bridge.dll", onnx_objs, ["-lm"])
    # 3. xum_audio_bridge.dll (preserves Windows Media Foundation AAC MFT libs)
    link_dll("xum_audio_bridge.dll", audio_objs, ["-lmfplat", "-lmfuuid", "-lole32", "-lm"])
    # 4. xum_av1_plugin.dll (optional)
    if av1_objs is not None:
        link_dll("xum_av1_plugin.dll", av1_objs)
    else:
        print("Skipping optional Windows AV1 plugin bridge (svt-av1/dav1d headers not found for Windows target)")


def resolve_host_target() -> str:
    if sys.platform == "darwin":
        return "macos"
    if sys.platform.startswith("linux"):
        return "linux"
    if sys.platform in ("win32", "cygwin", "msys"):
        return "windows"
    raise RuntimeError(f"Unsupported host platform: {sys.platform}")


def parse_args(argv):
    parser = argparse.ArgumentParser(description="Build xum native bridges for macOS, Linux, or Windows.")
    parser.add_argument(
        "--target",
        choices=("host", "macos", "linux", "windows"),
        default="host",
        help="Target OS to build native bridges for (default: host)",
    )
    parser.add_argument(
        "--out-dir",
        default=str(HERE),
        help="Output directory for compiled shared libraries (default: native/)",
    )
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(argv if argv is not None else sys.argv[1:])
    try:
        target = resolve_host_target() if args.target == "host" else args.target
        out_dir = Path(args.out_dir).resolve()
        if target == "macos":
            build_macos(out_dir)
        elif target == "linux":
            build_linux(out_dir)
        elif target == "windows":
            build_windows(out_dir)
        else:
            raise RuntimeError(f"Unknown build target: {target}")
        return 0
    except subprocess.CalledProcessError as exc:
        print(f"ERROR: native build command failed with exit code {exc.returncode}: {exc.cmd}", file=sys.stderr)
        return exc.returncode or 1
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
