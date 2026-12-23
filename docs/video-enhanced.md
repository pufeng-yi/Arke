# Enhanced Space previews for Windows x64

[中文说明](#中文说明)

This experimental branch adds a local FFmpeg decoder to Arke's video host. Select a video and press Space. Arke still handles rendering, playback controls and file switching. Previewing a file does not create a transcoded copy or launch a separate player.

## Build both components

Use an x64 Native Tools Command Prompt for Visual Studio with the C++ desktop workload and a Windows SDK. Install Python 3.9+ and the MSVC Rust toolchain pinned in [rust-toolchain.toml](../rust-toolchain.toml). Extract a matching [FFmpeg 8.1 win64 LGPL shared SDK](https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases) outside the checkout. The SDK root must contain `include`, MSVC import libraries in `lib`, runtime DLLs in `bin` and `LICENSE.txt`.

From the repository root, replace the example SDK location with your extracted folder.

```bat
cargo build --locked --release --bin arke
python tools\build-video.py "C:\SDK\ffmpeg"
```

For a faster development build, use these two commands instead.

```bat
cargo build --locked --profile release-fast --bin arke
python tools\build-video.py "C:\SDK\ffmpeg" --app-dir "target\release-fast"
```

Run `arke.exe` from the selected output directory. To test with isolated preferences, create an empty `data` folder next to the executable before first launch. Keep the entire `video` subdirectory alongside it. The helper builds `arke_ffmpeg.dll` and copies the matching avcodec 62, avformat 62, avutil 60, swresample 6 and swscale 9 DLLs and the SDK license. A Cargo build alone lacks the decoder needed for formats such as AVI, MKV and WebM.

## Behavior and limits

- MP4, M4V, MOV and WMV with matching headers try Media Foundation first. A media error on open or missing video dimensions triggers the compatibility decoder.
- Other recognized video files, including MPEG program streams labeled as AVI, go directly to FFmpeg. The decoder probes the file contents through a read-only file handle and denies nested opens. Arke still uses its normal file classification before opening a preview.
- Decoding uses the CPU. The compatibility path limits source frames to 4,096 × 2,304 pixels in total, with a maximum of 8,192 pixels per side. The decoder uses XAudio2 for audio. Without a usable audio device or decoder it can still show video.
- Seeking and replay depend on the container and its index. Encrypted media, streaming playlists, subtitles and HDR fidelity are outside the scope of this build.

## 中文说明

这是 Windows x64 的非官方实验分支。选中视频后按空格，沿用 Arke 的预览界面、播放控制和文件切换。程序直接读取视频，不生成转码副本。

准备好带 C++ 桌面工作负载的 Visual Studio、Windows SDK、仓库指定的 Rust 工具链、Python 3.9 或更高版本，以及 FFmpeg 8.1 的 win64 LGPL shared 开发包。在 Visual Studio 的 x64 本机工具命令提示符中进入仓库根目录，按上面的命令编译主程序和解码模块。将示例路径换成解压后含 `include`、`lib`、`bin` 和 `LICENSE.txt` 的目录。

使用时保留 `arke.exe` 旁的整个 `video` 文件夹。只编译主程序会缺少 AVI、MKV、WebM 等格式所需的解码库。首次启动前可在旁边新建空的 `data` 文件夹，独立保存测试配置。

文件头匹配的 MP4、M4V、MOV 和 WMV 优先走系统解码，遇到媒体打开失败或没有画面尺寸时再尝试 FFmpeg。其他已识别的视频由 FFmpeg 按内容探测，可以处理部分后缀错误的文件。增强解码会使用 CPU，跳转精度取决于视频索引。
