"""Build the Windows 2.2.6 overlay without redistributing stock GPU files.

Inputs are local files. Run with uv run --no-project scripts/ocap/package_patch.py --help.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import subprocess
import zipfile

ROOT = Path(__file__).resolve().parents[2]
PLAYER = "veyra_qml_ui.exe"
CRYPTO = "libcrypto-3-x64.dll"
STOCK = "4e3f6c75acf218e50b9a13fd416b5b719720c0d032f0bd509fbc491776d3318c"
OPENSSL = "510787885addf2ae963e2a0ce37d278592074ec2fca8cdef914e531852c54eae"
NOTICE = "7d5450cb2d142651b8afa315b5f238efc805dad827d91ba367d8516bc9d49e7a"
UPSTREAM = "d067f23f807371b27a68a2bff0fe96a706853135"
CAPTURE_SHADER = "shaders/CaptureSdr.dxil"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, timeout=90)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def windows_text(text):
    return (text.strip().replace("\r\n", "\n").replace("\n", "\r\n") + "\r\n").encode("utf-8-sig")


def check_inputs(build, manifests):
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    config = dict(re.findall(r"^([A-Za-z0-9_]+):\w+=(.*)$", cache, re.M))
    version = config["VEYRA_DISPLAY_VERSION"]
    require(re.fullmatch(r"2\.2\.6-OCap\.[1-9][0-9]*", version), "Expected an OCap build of 2.2.6")
    require(config.get("CMAKE_BUILD_TYPE") == "Release" and config.get("VEYRA_OCAP_PATCH") == "ON",
            "Expected the isolated Release build")
    require(not config.get("VEYRA_UPDATE_TEST_PORT") and config.get("VEYRA_UPDATE_PUBLIC_KEY") ==
            "984321f24a445f642c368a3a0d218dff75820138766a0b8e4c1281f3b871daa2",
            "The 2.2.6 release update verification key is required")
    graph = (build / "build.ninja").read_text(encoding="utf-8").replace("\\", "/")
    for target, options in (
        ("src/pipeline/VfgBackend.cpp", ["HAVE_CUDA_DRIVER_HEADERS", "HAS_VFG_AMD_DML"]),
        ("src/gfx/FsrSrBackend.cpp", ["HAS_AMF", "HAS_FSR", "HAS_XESS", "HAS_XESS_SR", "HAS_RIFE_DML"]),
        ("src/ngx/DlssSrBackend.cpp", ["EXPERIMENTAL_LOCAL_DLSSNR"]),
        ("src/base/RuntimePaths.cpp", ["OCAP_PATCH"]),
    ):
        line = re.search(r"(?m)^build [^\n]*?/" + re.escape(target) +
                         r"\.obj: [^\n]+\n(?:  CONFIG = Release\n)?  DEFINES = (.*)$", graph)
        require(line is not None, "Missing build rule for " + target)
        for flag in options:
            require(f"-DVEYRA_{flag}=1" in line[1].split(), "Disabled backend " + flag)

    shaders = {file.relative_to(build).as_posix() for file in (build / "shaders").rglob("*.dxil")}
    packages = set()
    for manifest in manifests:
        package = json.loads(manifest.read_text(encoding="utf-8-sig"))
        require(package["version"] == "2.2.6" and package["variant"] == "Standard", str(manifest))
        packages.add(package["gpuPackage"])
        files = {e["path"]: e["sha256"] for e in package["files"]}
        require(files.get(PLAYER) == STOCK and CRYPTO not in files, "Unknown base player or crypto library")
        original = {p for p in files if p.startswith("shaders/") and p.endswith(".dxil")}
        require(shaders == original | {CAPTURE_SHADER}, "Shader set differs from stock plus CaptureSdr")
        require(not any(p.lower().startswith("ocappatch/") for p in files), "Destination collision")
    require(packages == {"AMD", "NVIDIA"}, "Supply one stock manifest for each GPU edition")
    return version, sorted(shaders)


def source_archive(commit, finder):
    paths = ["apps", "assets/veyra.ico", "cmake", "config", "i18n", "include", "licenses", "resources",
             "scripts", "shaders", "src", "tests", "third_party", "tools", "CMakeLists.txt", "vcpkg.json",
             "CMakePresets.json", "LICENSE", "NOTICE.md", "THIRD_PARTY_NOTICES.md", ".github/workflows/windows-build.yml",
             ".github/workflows/windows-unit-tests.yml", "qml/Veyra/qmldir", "qml/Veyra/*.qml", "qml/Veyra/*.js"]
    raw = io.BytesIO(git("archive", "--format=zip", "-9", commit, "--", *paths))
    changes = git("diff", "--name-status", UPSTREAM, commit).decode()
    log = git("log", "--no-merges", "--format=%as %h %s", UPSTREAM + ".." + commit).decode()
    with zipfile.ZipFile(raw, "a", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        require(archive.comment == commit.encode(), "Unexpected source snapshot")
        for name in archive.namelist():
            require(not re.search(r"(?i)\.(dll|exe|zip|obj|onnx|lib|pdb|psd|7z|key|pfx|ptx|addon64|pt)$"
                                  r"|(^|/)(runtime_local|third_party_local|\.git)/", name), name)
        archive.writestr("CHANGES.txt", windows_text(f"Upstream {UPSTREAM}\nOCap {commit}\n\n{log}\n{changes}"))
        archive.writestr("FindFFMPEG.cmake", finder.read_bytes())
    with zipfile.ZipFile(raw) as archive:
        require(archive.testzip() is None, "Damaged source snapshot")
        for name in ("qml/Veyra/Main.qml", "apps/veyra-qml/main.cpp", "src/base/RuntimePaths.cpp",
                     "shaders/YuvToLinearRgb.hlsl", "scripts/ocap/package_patch.py"):
            require(archive.read(name) == git("show", commit + ":" + name), name)
    return raw.getvalue()


def create(args):
    build = args.build.resolve(strict=True)
    version, shaders = check_inputs(build, args.manifests)
    commit = git("rev-parse", "HEAD").decode().strip()
    require(not git("status", "--porcelain", "--untracked-files=no"), "Commit source changes before packaging")
    player = (build / PLAYER).read_bytes()
    require(player[:2] == b"MZ" and version.encode("utf-16-le") in player, "Mismatched player")
    crypto, license_text = args.crypto.read_bytes(), args.license.read_bytes()
    require(digest(crypto) == OPENSSL and digest(license_text) == NOTICE, "Unexpected OpenSSL build or notice")
    files = {PLAYER: player, CRYPTO: crypto}
    for path in shaders:
        image = (build / path).read_bytes()
        require(image[:4] == b"DXBC", path)
        files["OCapPatch/" + path] = image
    for path in ("LICENSE", "NOTICE.md", "THIRD_PARTY_NOTICES.md"):
        files["OCapPatch/" + path] = git("show", commit + ":" + path)
    files["OCapPatch/OPENSSL-LICENSE.txt"] = license_text
    for src, dest in (("user.txt", "使用说明.txt"), ("build.txt", "SOURCE.txt")):
        content = git("show", commit + ":scripts/ocap/" + src).decode()
        files["OCapPatch/" + dest] = windows_text(content.replace("@VERSION@", version).replace("@COMMIT@", commit))
    files["OCapPatch/source.zip"] = source_archive(commit, args.finder)
    sums = "".join(f"{digest(b)}  {k}\n" for k, b in sorted(files.items()))
    files["OCapPatch/SHA256SUMS.txt"] = sums.encode("utf-8")
    target = args.output / f"Veyra-{version}-win64-patch.zip"
    checksum = target.with_suffix(".zip.sha256")
    require(not target.exists() and not checksum.exists(), "Refusing to replace an existing patch")
    data = io.BytesIO()
    with zipfile.ZipFile(data, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path, payload in files.items():
            compression = zipfile.ZIP_STORED if path.endswith(".zip") else zipfile.ZIP_DEFLATED
            archive.writestr(path, payload, compress_type=compression, compresslevel=9)
    with zipfile.ZipFile(data) as archive:
        require(len(archive.namelist()) == len(set(p.casefold() for p in files)), "Duplicate path")
        for name in archive.namelist():
            require(archive.read(name) == files[name], "Corrupt entry " + name)
    with target.open("xb") as out:
        out.write(data.getbuffer())
    value = digest(data.getbuffer())
    with checksum.open("x", encoding="ascii") as out:
        out.write(f"{value}  {target.name}\n")
    print(target, len(files), "files", target.stat().st_size, "bytes", value)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("build", "crypto", "license", "finder", "output"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--manifests", nargs=2, type=Path, required=True)
    create(parser.parse_args())
