"""Build the Windows x64 video module from an extracted FFmpeg 8.1 shared SDK."""
import argparse
import shutil
import subprocess
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "crates/platform/src/windows/video/decoder.cpp"
LIBRARIES = ("avcodec-62", "avformat-62", "avutil-60", "swresample-6", "swscale-9")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path, help="FFmpeg root containing bin, include and lib")
    parser.add_argument("--app-dir", type=Path, default=ROOT / "target/release",
                        help="folder containing the built arke.exe")
    args = parser.parse_args()
    sdk = args.sdk.resolve()
    app = args.app_dir.resolve()
    compiler = shutil.which("cl.exe")
    if not compiler:
        parser.error("Run from an x64 Native Tools Command Prompt for Visual Studio.")
    headers = sdk / "include"
    dlls = [sdk / "bin" / (name + ".dll") for name in LIBRARIES]
    libs = [sdk / "lib" / (name.split("-")[0] + ".lib") for name in LIBRARIES]
    license_file = sdk / "LICENSE.txt"
    for file in [app / "arke.exe", headers / "libavcodec/avcodec.h", license_file, *dlls, *libs]:
        if not file.is_file():
            parser.error(f"Missing {file}")

    work = ROOT / "target/video-build"
    work.mkdir(parents=True, exist_ok=True)
    module = work / "arke_ffmpeg.dll"
    subprocess.run([
        compiler, "/nologo", "/std:c++17", "/EHsc", "/W3", "/O2", "/MT", "/utf-8",
        "/LD", f"/I{headers}", str(SOURCE), "/link", "/MACHINE:X64", f"/OUT:{module}",
        *(str(lib) for lib in libs), "ole32.lib", "uuid.lib",
    ], cwd=work, check=True)

    dest = app / "video"
    dest.mkdir(exist_ok=True)
    for file in [*dlls, module]:
        shutil.copyfile(file, dest / file.name)
    shutil.copyfile(license_file, dest / "FFmpeg-LICENSE.txt")
    print(f"Video module ready in {dest}")


if __name__ == "__main__":
    main()
