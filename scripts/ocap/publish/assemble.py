"""Assemble OCap standard ZIPs from a pinned build and two audited upstream packages."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import zipfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "standard"))
from inputs import ARCHIVES, KEY, ORIGINAL, PROJECT, ROOT, check, digest, official_package

portable = runpy.run_path(str(PROJECT / "scripts/package-portable-update.py"))
PLAYER = portable["PLAYER"]
MANIFEST = "package-manifest.json"
CORE = ROOT / "compiled"
OUT = ROOT / "out"


def git(*args):
    return subprocess.check_output(["git", *args], cwd=PROJECT, text=True, encoding="utf-8", timeout=90).strip()


def build_metadata():
    meta = json.loads((CORE / "build.json").read_bytes())
    check(meta["run"] == os.environ["BUILD_RUN"] and meta["commit"] == os.environ["BUILD_SHA"],
          "Unexpected build identity")
    check(meta["version"] == os.environ["OCAP_VERSION"] and
          re.fullmatch(re.escape(ORIGINAL) + r"-OCap\.[1-9][0-9]*", meta["version"]), "Wrong revision")
    diff = git("diff", "--name-only", meta["commit"], "HEAD", "--", ".",
               ":(exclude)scripts/ocap/publish/**", ":(exclude).github/workflows/ocap-publish.yml")
    check(not diff, f"Build inputs changed since compilation: {diff}")
    files = meta["files"]
    check(PLAYER in files and "shaders/CaptureSdr.dxil" in files, "Incomplete build")
    for name, expected in files.items():
        check(portable["safe_path"](name) and
              (name == PLAYER or (name.startswith("shaders/") and name.endswith(".dxil"))), name)
        check(digest(CORE / name) == expected, f"Corrupt build input: {name}")
    return meta


def imports(path):
    out = subprocess.check_output(["dumpbin.exe", "/nologo", "/dependents", path], timeout=45)
    return set(re.findall(rb"(?im)^\s*([\w.-]+\.dll)\s*$", out.lower()))


def check_imports(src, app, vendor):
    reference = ROOT / (vendor + "-player.exe")
    with src.open(app + PLAYER) as stream, reference.open("xb") as file:
        shutil.copyfileobj(stream, file)
    updated, original = imports(CORE / PLAYER), imports(reference)
    check({b"qt6core.dll", b"dolby_vision.dll", b"avcodec-63.dll"} <= updated, "Player imports")
    # Older MSVC toolsets can select a different Windows API set for CreateFile2.
    added = updated - original
    if b"api-ms-win-core-file-l1-2-0.dll" in added:
        symbols = subprocess.check_output(["dumpbin.exe", "/nologo", "/imports:api-ms-win-core-file-l1-2-0.dll",
                                           CORE / PLAYER], timeout=45)
        check(b"CreateFile2" in symbols, "Unexpected file contract")
        added.remove(b"api-ms-win-core-file-l1-2-0.dll")
    check(not added, f"New runtime dependencies: {sorted(added)}")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def json_bytes(value):
    return (json.dumps(value, ensure_ascii=False, indent=2) + "\n").encode("utf-8")


def record(name, content):
    return {"path": name, "size": len(content), "sha256": sha(content)}


def payload(meta, stock, version, vendor, src):
    app = stock.stem + "/app/"
    manifest = json.loads(src.read(app + MANIFEST))
    check(manifest["version"] == ORIGINAL and manifest["gpuPackage"] == vendor and
          manifest["variant"] == "Standard", "Incorrect upstream edition")
    rows = {entry["path"]: entry for entry in manifest["files"]}
    check(len(rows) == len(manifest["files"]), "Duplicate upstream paths")
    check(rows["dolby_vision.dll"]["sha256"].lower() == meta["libdovi"], "libdovi mismatch")
    check_imports(src, app, vendor)
    stock_shaders = {p for p in rows if p.startswith("shaders/") and p.endswith(".dxil")}
    # The build enumerates every shader target. The shipping player only adds
    # the direct SDR capture pass to the upstream package's shader list.
    new_shaders = stock_shaders | {"shaders/CaptureSdr.dxil"}
    missing = new_shaders - set(meta["files"])
    check(not missing, f"Missing compiled shaders: {missing}")
    runtime_paths = {n for n in rows if n.startswith(("runtime/", "runtime_local/"))}
    required = "runtime/" + vendor.lower() + "-vfg/nvVFXVideoFrameGeneration.dll"
    check(required in runtime_paths, "Missing vendor-specific frame generation library")
    print(f"{vendor}: retaining {len(runtime_paths)} original runtime files, {len(new_shaders)} rebuilt shaders")
    changes = {name: (CORE / name).read_bytes() for name in new_shaders | {PLAYER}}
    changes["NOTICE.md"] = (PROJECT / "NOTICE.md").read_bytes()
    changes["OCap-build.json"] = json_bytes(dict(
        edition=version, gpuPackage=vendor, repository=os.environ["GITHUB_REPOSITORY"],
        sourceCommit=meta["commit"], releaseCommit=git("rev-parse", "HEAD"),
        buildRun=meta["run"], upstream="Likely7/Veyra-NRVideo", upstreamAsset=stock.name,
        upstreamSha256=ARCHIVES[vendor], upstreamCommit=manifest["baseCommit"],
        changes="OCap player and its DXIL shaders. Vendor runtimes, launcher and update worker are unchanged.",
    ))
    for name, data in changes.items():
        rows[name] = record(name, data)
    manifest.update(candidate=version, baseCommit=meta["commit"], files=[rows[k] for k in sorted(rows)])
    portable["check_vendor_vfg_paths"](vendor, ORIGINAL, rows)
    changes[MANIFEST] = json_bytes(manifest)
    return changes, rows


def inspect_output(path, prefix, rows, original_root, expected):
    with zipfile.ZipFile(path) as src:
        names = src.namelist()
        check(len(names) == len({n.casefold() for n in names}), "Duplicate ZIP entries")
        check(all(n.startswith(prefix) and portable["safe_path"](n) for n in names), "Unsafe ZIP paths")
        check({n[len(prefix):] for n in names} == set(expected), "Missing or extra entries")
        portable["reject_startup_music"](names)
        for name, value in expected.items():
            with src.open(prefix + name) as file:
                actual = hashlib.file_digest(file, "sha256").hexdigest()
            check(actual == value.lower(), f"Incorrect contents: {name}")
        for name, row in rows.items():
            check(src.getinfo(prefix + "app/" + name).file_size == row["size"], name)
        for name, data in original_root.items():
            check(src.read(prefix + name) == data, name)
        check(portable["get_trust"](src.read(prefix + "portable-update-trust.json"), False) == KEY,
              "Incorrect update key")


def assemble(meta, vendor):
    version = meta["version"]
    stock = official_package(vendor)
    portable["inspect_bundle"](stock, ORIGINAL, vendor, False, KEY)
    prefix = portable["stem"](version, vendor) + "/"
    destination = OUT / (prefix[:-1] + ".zip")
    with zipfile.ZipFile(stock) as src:
        changes, rows = payload(meta, stock, version, vendor, src)
        roots = {name: src.read(stock.stem + "/" + name) for name in (
            "Veyra.exe", "portable-package.txt", "current-version.txt", "portable-update-trust.json",
            "app/" + portable["WORKER"])}
        text = (HERE / "start.txt").read_text("utf-8").replace("@VERSION@", version).replace("@GPU@", vendor)
        roots["START-HERE.txt"] = text.replace("\n", "\r\n").encode("utf-8-sig")
        expected = {name: sha(data) for name, data in roots.items()}
        expected.update({"app/" + name: entry["sha256"] for name, entry in rows.items()})
        expected["app/" + MANIFEST] = sha(changes[MANIFEST])
        # Stream runtime files directly from the authenticated archive. Never extract
        # user data, mix vendor directories or re-sign executable payloads.
        with zipfile.ZipFile(destination, "x", zipfile.ZIP_DEFLATED, compresslevel=3, allowZip64=False) as out:
            for name, data in roots.items():
                out.writestr(prefix + name, data)
            for name in sorted(set(rows) | {MANIFEST}):
                target = prefix + "app/" + name
                if name in changes:
                    out.writestr(target, changes[name])
                else:
                    with src.open(stock.stem + "/app/" + name) as old, out.open(target, "w") as new:
                        shutil.copyfileobj(old, new, length=1024 * 1024)
    inspect_output(destination, prefix, rows, roots, expected)
    print(f"{vendor}: {len(expected)} files, {destination.stat().st_size} bytes, {digest(destination)}")
    return destination


def main():
    meta = build_metadata()
    OUT.mkdir(exist_ok=False)
    assets = [assemble(meta, gpu) for gpu in ARCHIVES]
    checksums = "".join(f"{digest(path)}  {path.name}\n" for path in assets)
    (OUT / "SHA256SUMS.txt").write_text(checksums, encoding="ascii", newline="\n")
    print(checksums)


if __name__ == "__main__":
    main()
