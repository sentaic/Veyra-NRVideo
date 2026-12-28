"""Stage the additional SDK and streaming inputs for a Windows standard build."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import zipfile

PROJECT = Path(__file__).resolve().parents[3]
ROOT = Path("C:/ocap")
ORIGINAL = "2.2.7"
KEY = "984321f24a445f642c368a3a0d218dff75820138766a0b8e4c1281f3b871daa2"
ARCHIVES = {
    "NVIDIA": "88e885d700775a23e3b74984df49e75db18b2a964aea2383e43f7fdef76a5246",
    "AMD": "e6f00217348964583a304571446edc3c4dd4ab8a9b3469088e859e3c899c7fe8",
}


def check(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path, algorithm="sha256"):
    with path.open("rb") as file:
        return hashlib.file_digest(file, algorithm).hexdigest()


def execute(*command, cwd=ROOT, timeout=360):
    subprocess.run(command, cwd=cwd, check=True, timeout=timeout)


def fetch(url, file, sha=None):
    print("Fetching", file.name, flush=True)
    file.parent.mkdir(parents=True, exist_ok=True)
    execute("curl.exe", "-fsSL", "--proto", "=https", "--proto-redir", "=https",
            "--connect-timeout", "30", "--max-time", "540", "-o", file, url, timeout=560)
    if sha:
        check(digest(file) == sha, f"Digest mismatch for {file}")
    return file


def official_package(vendor):
    name = f"Veyra-{ORIGINAL}-{vendor}-win64-portable.zip"
    return fetch(f"https://github.com/Likely7/Veyra-NRVideo/releases/download/v{ORIGINAL}/{name}",
                 ROOT / name, ARCHIVES[vendor])


def checkout(url, commit, path, *, sparse=None, modules=False):
    check(url.startswith("https://github.com/") and re.fullmatch("[0-9a-f]{40}", commit), url)
    execute("git", "init", "-q", path)
    git = ["git", "-C", path]
    execute(*git, "config", "core.autocrlf", "false")
    # The hosted Windows image allows symlink creation. Chiaki has directory
    # symlinks for Switch resources, which must remain Git link text during staging.
    execute(*git, "config", "core.symlinks", "false")
    execute(*git, "remote", "add", "origin", url)
    if sparse:
        execute(*git, "sparse-checkout", "set", "--cone", sparse)
    execute(*git, "fetch", "--depth", "1", *(["--filter=blob:none"] if sparse else []), "origin", commit)
    execute(*git, "-c", "advice.detachedHead=false", "checkout", "-q", commit)
    if modules:
        execute(*git, "-c", "core.symlinks=false", "submodule", "update", "--init",
                "--recursive", "--depth", "1", "--jobs", "2", timeout=720)


def setup_streams():
    moon = json.loads((PROJECT / "scripts/moonlight/dependency-lock.json").read_text())["moonlight_common_c"]
    checkout(moon["repository"], moon["commit"], ROOT / "moon", modules=True)
    ps = json.loads((PROJECT / "scripts/remoteplay/dependency-lock.json").read_text())
    pristine, patched = ROOT / "chiaki", ROOT / "chiaki-patched"
    checkout(ps["chiaki_repository"], ps["chiaki_commit"], pristine, modules=True)
    # A separate worktree copy preserves the pristine gitlinks required by the verifier.
    import shutil
    shutil.copytree(pristine, patched, symlinks=True)
    for patch in sorted((PROJECT / "scripts/remoteplay/patches").glob("*.patch")):
        execute("git", "-C", patched, "apply", patch)


def setup_capture():
    checkout("https://github.com/obsproject/obs-studio.git",
             "fcd1910bf5116b69404a6ecdda6efedd1d00ebdf", ROOT / "obs",
             sparse="plugins/decklink/win/decklink-sdk")
    archive = fetch("https://github.com/dscharrer/innoextract/releases/download/1.9/innoextract-1.9-windows.zip",
                    ROOT / "inno.zip", "6989342c9b026a00a72a38f23b62a8e6a22cc5de69805cf47d68ac2fec993065")
    with zipfile.ZipFile(archive) as src:
        extractor = src.extract("innoextract.exe", ROOT)
    mw = fetch("https://www.magewell.com/files/sdk/Magewell_Capture_SDK_Windows_3.3.1.1596.zip",
               ROOT / "mw.zip", "b463ee004050c05f06bd2a0ba0b906c2ca4d5d4d65f57d4e9da57e00b2096c5a")
    with zipfile.ZipFile(mw) as src:
        installer = src.extract("trunk/Build/Output/MWCaptureSDK.exe", ROOT)
    # innoextract matches the native Windows paths recorded in the installer.
    execute(extractor, "-q", "-d", ROOT / "mw", "-I", r"app\SDKv3\Include", installer)
    check((ROOT / "mw/app/SDKv3/Include/LibMWCapture/MWCapture.h").is_file(), "Missing Magewell headers")


def setup_dml():
    for package, version, dest, include, header, expected in [
        ("microsoft.ml.onnxruntime.directml", "1.24.4", "ort", "build/native/include/",
         "dml_provider_factory.h", "6633b2bf8f79be17d55e84c9a76bad4729fc8abd53148bc28f407d24ff106460"
         "574b4a05c7e958ed9099a927675528505fa12dc588b64f754eb585dc9814d5e0"),
        ("microsoft.ai.directml", "1.15.4", "dml", "include/",
         "DirectML.h", "fde767f56904abc90fd53f65d8729c918ab7f6e3c5e1ecdd479908fc02b4535c"
         "f2b0860f7ab2acb9b731d6cb809b72c3d5d4d02853fb8f5ea022a47bc44ef285"),
    ]:
        file = fetch(f"https://api.nuget.org/v3-flatcontainer/{package}/{version}/{package}.{version}.nupkg",
                     ROOT / (dest + ".nupkg"))
        check(digest(file, "sha512") == expected, "Incorrect NuGet input: " + package)
        target = ROOT / "ort-dml" / dest / include
        target.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(file) as src:
            for info in src.infolist():
                if info.filename.lower().startswith(include) and info.filename.lower().endswith(".h"):
                    (target / Path(info.filename).name).write_bytes(src.read(info))
        check((target / header).is_file(), "Missing DirectML header: " + header)


def setup_dovi():
    # Link to the exact DLL already present in the two upstream portable archives.
    stock = official_package("NVIDIA")
    prefix = ROOT / "dovi"
    library = prefix / "bin/dolby_vision.dll"
    library.parent.mkdir(exist_ok=True, parents=True)
    with zipfile.ZipFile(stock) as src:
        library.write_bytes(src.read(stock.stem + "/app/dolby_vision.dll"))
        check(json.loads(src.read(stock.stem + "/portable-update-trust.json"))["publicKey"] == KEY,
              "Unexpected update verification key")
    (prefix / "lib").mkdir(exist_ok=True)
    output = subprocess.check_output(["dumpbin", "/nologo", "/exports", library], timeout=45)
    symbols = re.findall(rb"(?m)^\s*\d+\s+[0-9A-F]+\s+[0-9A-F]+\s+(dovi_\w+)", output)
    check(b"dovi_rpu_free" in symbols and len(symbols) > 10, "Missing libdovi exports")
    definition = prefix / "lib/dolby_vision.def"
    definition.write_bytes(b"LIBRARY dolby_vision.dll\nEXPORTS\n" + b"\n".join(symbols) + b"\n")
    execute("lib.exe", "/nologo", "/machine:x64", "/def:" + str(definition),
            "/out:" + str(prefix / "lib/dolby_vision.dll.lib"))


def setup_pkgconfig():
    # vcpkg may skip fetching its auxiliary tools on a binary cache hit.
    package = "mingw-w64-x86_64-pkgconf-1~2.5.1-1-any.pkg.tar.zst"
    archive = fetch("https://mirror.msys2.org/mingw/mingw64/" + package, ROOT / "pkgconfig.tar.zst")
    check(digest(archive, "sha512") == "2e604ccb004e2afa151e870112c95cab7106e43ee3cdfe67ac8815f3ec6754cc"
          "bc25211732eec8ac9ffe491071c63c9af18c8fa2bbfd6521a1b467bb11b1da03", "pkgconf digest mismatch")
    execute("cmake", "-E", "tar", "xf", archive)
    check((ROOT / "mingw64/bin/pkg-config.exe").is_file(), "Missing pkg-config.exe")


if __name__ == "__main__":
    ROOT.mkdir(parents=True, exist_ok=True)
    os.environ["GIT_CONFIG_COUNT"] = "1"
    os.environ["GIT_CONFIG_KEY_0"] = "core.autocrlf"
    os.environ["GIT_CONFIG_VALUE_0"] = "false"
    for prepare in (setup_pkgconfig, setup_capture, setup_dml, setup_streams, setup_dovi):
        print("::group::" + prepare.__name__, flush=True)
        prepare()
        print("::endgroup::", flush=True)
