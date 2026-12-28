# OCap 标准便携版构建 / Building the OCap standard packages

发布页提供 NVIDIA 和 AMD 两个 Windows x64 标准便携包。两个包共用 OCap 播放器和着色器，GPU 组件分别来自对应的 [Veyra 2.2.7 官方标准便携包](https://github.com/Likely7/Veyra-NRVideo/releases/tag/v2.2.7)。每个包的 `app/OCap-build.json` 记录编译提交、打包提交、原版 ZIP 的 SHA-256 和 GitHub Actions 构建编号。

Both packages use the same OCap player and shaders. Each keeps the launcher, update worker, QML, Qt, FFmpeg, GPU files, models and notices from its respective upstream archive. The built-in updater follows upstream. Use this fork's release page to keep the OCap changes.

## 构建与打包 / Build and package

1. Check out the release tag or the `sourceCommit` listed in `app/OCap-build.json`. The [standard workflow](../../../.github/workflows/ocap-standard.yml) specifies the toolchain, pinned dependencies, commands and build order. The Windows steps use an isolated x64 MSVC environment with Qt 6.8.3, Ninja and short paths under `C:\ocap`, `C:\b` and `C:\v` on the hosted runner.
2. Generate the libdovi header from the pinned dovi_tool revision as in the Linux job. The Windows job builds the static dependencies with the [release triplet](../standard/triplets/ocap-static.cmake) and Xbox overlay. It builds the patched FFmpeg import libraries, stages GPU and capture SDKs, and applies the Chiaki patches in sequence. [inputs.py](../standard/inputs.py) contains the pinned archive identities. [optical_flow.py](../standard/optical_flow.py) records the Ninja adaptations for FidelityFX 1.1.4.
3. [build.py](../standard/build.py) configures the `x64-release` preset and builds the player, engine and DXIL shaders. The `ocap-standard-core` artifact contains these replacement files and their digests. The application version includes the OCap revision. The launcher and GameSub retain the numeric host version.
4. The [publication workflow](../../../.github/workflows/ocap-publish.yml) pins the completed run and its source commit. [assemble.py](assemble.py) reads the two upstream packages separately, checks the vendor manifests, replaces the player and shaders, and updates the file inventories. Only publication files may change between the build and release commits. [publish.py](publish.py) publishes a draft after matching all three uploaded sizes and SHA-256 digests against the outputs.

## 源码与许可 / Source and notices

- This tag contains the OCap changes, the exact build scripts and the project source. See [LICENSE](../../../LICENSE), [NOTICE.md](../../../NOTICE.md), [third-party notices](../../../THIRD_PARTY_NOTICES.md) and each package's `app/licenses` directory.
- The FFmpeg 9.0.2 build uses the [pinned overlay](../../ci/make-ffmpeg-overlay.py) and [three local patches](../../ffmpeg/). The upstream [FFmpeg source archive](https://github.com/Likely7/Veyra-NRVideo/releases/download/v2.2.6-sources/FFmpeg-9.0.2-Veyra-patched-source.zip) has SHA-256 `e5d28cdf201a287964e146cf68a36ce1576ba3fa68bfd506ee633fa00305c268`.
- The pinned [Chiaki source](../../remoteplay/dependency-lock.json) uses the [full patch series](../../remoteplay/patches/), including the packet statistics change. See the [Moonlight lock](../../moonlight/dependency-lock.json), [Xbox overlay](../../xbox/vcpkg-overlay/), [GPU SDK list](../../ci/fetch-sdks.ps1) and the [upstream dependency source archives](https://github.com/Likely7/Veyra-NRVideo/releases/tag/v2.2.6-sources).
- Source and dependency instructions are also available from the GitHub source archives attached automatically to this release.
