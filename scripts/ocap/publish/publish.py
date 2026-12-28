"""Publish a matching pair of ZIPs after GitHub confirms all asset digests."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "standard"))
from inputs import ARCHIVES, ORIGINAL, ROOT, check, digest

OUT = ROOT / "out"
REPO = "sentaic/Veyra-NRVideo"


def gh(*args):
    return subprocess.check_output(["gh", *args], timeout=1200, text=True, encoding="utf-8").strip()


def main():
    version = os.environ["OCAP_VERSION"]
    check(os.environ["GITHUB_REPOSITORY"] == REPO, "Wrong fork")
    check(re.fullmatch(re.escape(ORIGINAL) + r"-OCap\.[1-9][0-9]*", version), version)
    tag = "v" + version
    commit = os.environ["GITHUB_SHA"]
    repo_url = "https://github.com/" + REPO
    notes = (HERE / "notes.md").read_text("utf-8")
    for key, value in {"@ASSETS@": f"{repo_url}/releases/download/{tag}", "@REPO@": repo_url,
                       "@VERSION@": version, "@RUN@": os.environ["BUILD_RUN"]}.items():
        notes = notes.replace(key, value)
    files = [OUT / f"Veyra-{version}-{vendor}-win64-portable.zip" for vendor in ARCHIVES]
    files.append(OUT / "SHA256SUMS.txt")
    expected = {file.name: ("sha256:" + digest(file), file.stat().st_size) for file in files}
    check(set(OUT.iterdir()) == set(files), "Unexpected files in release directory")
    check(all(path.name in notes for path in files), "Missing asset link")
    title = f"Veyra {version} · MJPEG 并行解码与采集预览优化 / Parallel MJPEG & Capture Preview"
    api = f"repos/{REPO}/releases"
    existing = json.loads(gh("api", api))
    release = next((r for r in existing if r["tag_name"] == tag), None)
    if release:
        check(release["draft"] and release["target_commitish"] == commit and release["name"] == title,
              "The tag already belongs to a different build or a published release")
    else:
        check(not gh("api", f"repos/{REPO}/git/matching-refs/tags/{tag}", "--jq", ".[].ref"),
              "Existing tag, refusing to change its target")
        release = json.loads(gh("api", api, "-X", "POST", "-f", "tag_name=" + tag,
                                "-f", "target_commitish=" + commit, "-f", "name=" + title,
                                "-f", "body=" + notes, "-F", "draft=true"))
    endpoint = api + "/" + str(release["id"])
    uploaded = {row["name"]: row for row in release["assets"]}
    for file in files:
        row = uploaded.get(file.name)
        if not row:
            print(f"Uploading {file.name}", flush=True)
            gh("release", "upload", tag, str(file), "-R", REPO)
    remote = json.loads(gh("api", endpoint))
    actual = {row["name"]: (row["digest"], row["size"]) for row in remote["assets"]
              if row["state"] == "uploaded"}
    check(remote["draft"] and actual == expected and len(remote["assets"]) == len(files),
          "Upload is incomplete or differs from the local asset digest")
    published = json.loads(gh("api", endpoint, "-X", "PATCH", "-F", "draft=false",
                              "-F", "prerelease=false", "-f", "make_latest=true"))
    check(not published["draft"] and published["tag_name"] == tag, "Release not published")
    print(published["html_url"])
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
        print(f"### [{title}]({published['html_url']})", file=summary)
        for name, (checksum, size) in expected.items():
            print(f"- {name} ({size:,} bytes) — {checksum}", file=summary)


if __name__ == "__main__":
    main()
