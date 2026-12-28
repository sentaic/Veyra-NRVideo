"""Configure the standard player and produce the fork's replacement binaries."""
from pathlib import Path
import json
import os
import re
import shutil
import subprocess

from inputs import KEY, ORIGINAL, PROJECT, ROOT, check, digest, execute

BUILD = Path("C:/b")
PY = ROOT / "py"
PREFIX = Path("C:/v/installed/ocap-static")
PLAYER = "veyra_qml_ui.exe"


def configure():
    gen = ROOT / "genproto"
    gen.mkdir(exist_ok=True)
    os.environ["PYTHONPATH"] = str(gen)
    os.environ["NANOPB_PB2_NO_REBUILD"] = "1"
    os.environ["PKG_CONFIG_PATH"] = f"{PREFIX}/lib/pkgconfig;{PREFIX}/share/pkgconfig"
    os.environ["PATH"] = f"{PY}/Scripts;{ROOT}/mingw64/bin;" + os.environ["PATH"]
    np = ROOT / "chiaki-patched/third-party/nanopb/generator/proto"
    protoc = PY / "Lib/site-packages/protoc/data"
    execute(protoc / "bin/protoc.exe", f"-I{np}", f"-I{protoc}/include",
            f"--python_out={gen}", np / "nanopb.proto")
    version = os.environ["OCAP_VERSION"]
    check(re.fullmatch(re.escape(ORIGINAL) + r"-OCap\.[1-9][0-9]*", version), version)
    options = {
        "VEYRA_BUILD_QML_UI": "ON", "VEYRA_DISPLAY_VERSION": version, "VEYRA_OCAP_PATCH": "OFF",
        "VEYRA_ENABLE_EXPERIMENTAL_DLSSNR": "ON", "VEYRA_ENABLE_REMOTEPLAY": "ON",
        "VEYRA_ENABLE_XBOX": "ON", "VEYRA_ENABLE_MOONLIGHT": "ON", "VEYRA_ENABLE_LIBDOVI": "ON",
        "VEYRA_UPDATE_PUBLIC_KEY": KEY,
        "VEYRA_DLSS_SDK_ROOT": PROJECT / "third_party_local/nvidia/DLSS_SDK_310.9.16",
        "VEYRA_FFMPEG_ROOT": "C:/v/installed/x64-windows",
        "VEYRA_CUDA_DRIVER_INCLUDE_DIR": ROOT / "cuda/nvidia/cuda_runtime/include",
        "VEYRA_ORT_DML_ROOT": ROOT / "ort-dml", "VEYRA_FIDELITYFX_ROOT": ROOT / "ffx1/sdk",
        "VEYRA_RP_CHIAKI_SOURCE_DIR": ROOT / "chiaki-patched",
        "VEYRA_RP_CHIAKI_VERIFY_DIR": ROOT / "chiaki",
        "VEYRA_MOONLIGHT_SOURCE_DIR": ROOT / "moon",
        "VEYRA_MAGEWELL_SDK_DIR": ROOT / "mw/app/SDKv3",
        "VEYRA_DECKLINK_SDK_DIR": ROOT / "obs/plugins/decklink/win/decklink-sdk",
        "VEYRA_LIBASS_ROOT": PREFIX, "VEYRA_LIBDOVI_ROOT": ROOT / "dovi",
        "CMAKE_PREFIX_PATH": os.environ["QT_ROOT_DIR"] + ";" + str(PREFIX),
        "CMAKE_AUTOGEN_PARALLEL": "2", "CMAKE_POLICY_VERSION_MINIMUM": "3.5",
        "OPENSSL_USE_STATIC_LIBS": "TRUE", "OPENSSL_MSVC_STATIC_RT": "TRUE",
        "OPENSSL_ROOT_DIR": PREFIX, "OPENSSL_INCLUDE_DIR": PREFIX / "include",
        "LIB_EAY_RELEASE": PREFIX / "lib/libcrypto.lib", "SSL_EAY_RELEASE": PREFIX / "lib/libssl.lib",
        "PKG_CONFIG_EXECUTABLE": ROOT / "mingw64/bin/pkg-config.exe",
        "PROTOBUF_PROTOC_EXECUTABLE": PY / "Scripts/protoc.exe",
    }
    for prefix in ("PYTHON", "Python", "Python3"):
        options[prefix + "_EXECUTABLE"] = PY / "Scripts/python.exe"
    args = [f"-D{name}={value}".replace("\\", "/") for name, value in options.items()]
    execute("cmake", "--preset", "x64-release", "-S", PROJECT, "-B", BUILD, *args, cwd=PROJECT)
    graph = (BUILD / "build.ninja").read_text("utf-8").replace("\\", "/")
    for flag in ("ENABLE_REMOTEPLAY ENABLE_XBOX ENABLE_MOONLIGHT HAS_MAGEWELL HAS_DECKLINK "
                 "HAVE_LIBDOVI ENABLE_DEINTERLACE HAS_LIBASS HAS_AMD_OF HAVE_CUDA_DRIVER_HEADERS "
                 "HAS_VFG_AMD_DML HAS_AMF HAS_AMF_HQ_SCALER HAS_FSR HAS_RIFE_DML HAS_XESS "
                 "HAS_XESS_SR EXPERIMENTAL_LOCAL_DLSSNR").split():
        check("-DVEYRA_" + flag + "=1" in graph, "Standard feature missing: " + flag)
    check("src/source/FastMjpegDecoder.cpp.obj:" in graph, "Missing parallel MJPEG decoder")
    check(f'-DVEYRA_GAMESUB_SELFTEST_VERSION=/"{ORIGINAL}/"' in graph, "Wrong GameSub host")
    check("CMAKE_BUILD_TYPE:STRING=Release" in (BUILD / "CMakeCache.txt").read_text("utf-8"), "Build type")


def compile_core():
    listing = subprocess.check_output(["ninja", "-C", BUILD, "-t", "targets", "all"], timeout=60)
    shaders = sorted(set(re.findall(r"(?m)^(veyra_shader_\w+):", listing.decode("utf-8"))))
    check(shaders, "No shader targets configured")
    execute("cmake", "--build", BUILD, "--parallel", "2", "--target", *shaders, timeout=880)
    # Keep the two large target groups independently resumable.
    for target in ("veyra_engine", "veyra_qml_ui"):
        execute("cmake", "--build", BUILD, "--parallel", "2", "--target", target, timeout=885)


def stage():
    stage_dir = ROOT / "compiled"
    stage_dir.mkdir()
    player = BUILD / PLAYER
    version = os.environ["OCAP_VERSION"]
    check(version.encode("utf-16le") in player.read_bytes(), "Wrong EXE version")
    shutil.copyfile(player, stage_dir / PLAYER)
    for path in (BUILD / "shaders").rglob("*.dxil"):
        target = stage_dir / path.relative_to(BUILD)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target)
    for name in ("CaptureSdr", "PresentAdaptive_ps", "PresentBlit_ps", "YuvToLinearRgb", "ScaleBlit"):
        check((stage_dir / f"shaders/{name}.dxil").is_file(), "Missing shader " + name)
    metadata = dict(commit=os.environ["GITHUB_SHA"], version=version, run=os.environ["GITHUB_RUN_ID"],
                    libdovi=digest(ROOT / "dovi/bin/dolby_vision.dll"),
                    files={p.relative_to(stage_dir).as_posix(): digest(p) for p in stage_dir.rglob("*") if p.is_file()})
    (stage_dir / "build.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    print(f"Prepared {len(metadata['files'])} binaries from {metadata['commit']}")


if __name__ == "__main__":
    configure()
    compile_core()
    stage()
