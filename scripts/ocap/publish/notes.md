## 下载与升级 / Download and upgrade

基于 [Veyra 2.2.7](https://github.com/Likely7/Veyra-NRVideo/releases/tag/v2.2.7) 的 OCap 采集增强版。按 Veyra 实际使用的显卡下载一份标准便携包，包内包含对应的 GPU 运行组件。

Choose the GPU used by Veyra. Each Windows x64 ZIP includes the corresponding GPU runtimes.

| 显卡 / GPU | 标准便携版 / Portable |
| --- | --- |
| **NVIDIA** | [下载 ZIP / Download ZIP](@ASSETS@/Veyra-@VERSION@-NVIDIA-win64-portable.zip) |
| **AMD** | [下载 ZIP / Download ZIP](@ASSETS@/Veyra-@VERSION@-AMD-win64-portable.zip) |

**[SHA256SUMS.txt](@ASSETS@/SHA256SUMS.txt)** · [构建记录 / Build](@REPO@/actions/runs/@RUN@) · [对应源码 / Source](@REPO@/tree/v@VERSION@) · [第三方许可 / Notices](@REPO@/blob/v@VERSION@/THIRD_PARTY_NOTICES.md)

1. 退出旧版，将 ZIP 完整解压到新目录，运行 **`Veyra.exe`**。请勿覆盖旧目录。
2. 如需保留设置、预设和 LUT，请把原有的 `runtime_local/user-data-2.0.0` 与 `runtime_local/luts` 复制到新目录中的相同位置。已有字幕库可把整个 `GameSub` 文件夹复制到 `Veyra.exe` 旁。
3. 在「采集卡」选择设备支持的分辨率、帧率和 **MJPEG** 格式，点击「连接并开始」。OCap 版本请从本仓库下载，应用内更新仍指向上游。

<details>
<summary>English installation instructions</summary>

Close the previous version, extract the entire ZIP to a new folder and run **`Veyra.exe`**. To migrate settings, presets and LUTs, copy `runtime_local/user-data-2.0.0` and `runtime_local/luts` to the same paths. Existing `GameSub` libraries can be copied beside `Veyra.exe`.

Select a supported resolution, frame rate and MJPEG format for the capture card. Download OCap releases from this fork. The built-in updater follows upstream releases.

</details>

## 更新日志（中文）

- **MJPEG 采集支持并行解码和 AVX2 加速**，复用压缩帧缓冲。切换采集规格时丢弃残留半帧，解码回退时保留当前画面。
- **SDR 预览减少中间纹理读写**。关闭增强时，采集画面的色彩转换与输出合并为一步。修正了缩放时的边缘采样。
- **视频解码按硬件支持的输出格式选择路径**，首次打开文件和中途重开解码器时均生效，并保留上游的隔行视频处理。
- **同步 [上游 2.2.7](https://github.com/Likely7/Veyra-NRVideo/blob/v2.2.7/docs/RELEASE_NOTES_2.2.7.md)** 的在线视频与直播直连、全屏录制、G-SYNC 兼容和采集音频改进。

## Changelog (English)

- Parallel MJPEG decoding with AVX2 and reusable compressed-frame buffers. Capture mode changes discard partial frames, and decoder fallback preserves the current image.
- Unenhanced SDR preview combines color conversion and output, reducing intermediate texture traffic. The scaler also handles edge samples more accurately.
- File playback checks the hardware output format when opening or reopening the decoder while retaining upstream interlaced video handling.
- Includes the 2.2.7 updates for direct streaming, fullscreen recording, G-SYNC compatibility and capture audio.

OCap is maintained in this fork. Original Veyra by Likely7 and contributors. [Build instructions and dependency sources](@REPO@/blob/v@VERSION@/scripts/ocap/publish/README.md)
