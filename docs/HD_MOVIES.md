# Optional HD movie replacements (PC)

HD Movies replaces only the displayed FMV image with a user-supplied MP4. The original game still controls movie playback, audio, subtitles and progression. No ISO modification or replacement game data is required. This feature is independent of the HD texture pack.

## Using HD Movies

Place replacement videos in a `movies` directory next to `Grandia3.exe` (not inside the ISO):

```text
Grandia3.exe
avcodec-62.dll
avformat-62.dll
avutil-60.dll
swscale-9.dll
... (other DLLs from the matching FFmpeg SDK)
disc1.iso
movies/
    GRM01.mp4
    GRM02.mp4
    ...
```

Open the settings menu (F1) and enable **HD Movies**. The setting is saved in `grandia3.ini` as `hd_movies = 1` (`0` disables it). The option is built into PC builds and defaults to enabled on a new configuration. You can enable/disable it during playback. Missing files leave the original movie visible. GRM50 (the disc 2 intro) always uses `movies/GRM01.mp4`; no duplicate MP4 is needed. The logical movie ID stays GRM50.

Recommended encoding: MP4, H.264 (8-bit 4:2:0), progressive, original frame rate and duration. Tested with GRM01 at 1920x1008, 30000/1001 fps. Use the original movie's active image/aspect ratio (no added black bars); the renderer retains the original movie canvas and subtitle positioning. Audio tracks in replacement files are not used. Match the original cut and frame timing; the player does not retime edited footage. Videos must be obtained or prepared by the user from their own game data. No movies are included in this contribution.

## Building

HD Movies support is built into the PC executable by default. Android remains outside the scope of this feature. The existing build.py produces a Windows x86-64 executable; Linux is a cross-compilation host for Wine/Proton.

Install a maintained Python 3 (3.10 or later; Linux toolchain extraction requires `tarfile.data_filter`). Place your own USA disc 1 ISO at the repository root as `disc1.iso`, then run:

Windows:

```sh
python build.py
```

Linux (x86-64):

```sh
python3 build.py
```

Both operating systems use the existing build.py Ninja generator. `tools/hdmovies.py` prepares dependencies and the original EE/IOP code before Ninja runs. Missing LLVM-MinGW, Ninja and FFmpeg Windows x64 LGPL shared SDK archives are downloaded from pinned releases and SHA-256 checked. Existing installations are reused when compatible. Only the inputs necessary for code generation are extracted temporarily from the local ISO. The ISO is never modified, and generated sources are cached locally. An existing complete generated tree can be used without the ISO. No additional build script is needed.

The default output is `build/release/Grandia3.exe`, with matching FFmpeg DLLs and a `movies/` directory. Select the ISO in the game or use `--copy-iso` to copy it beside the executable (an existing output ISO is preserved). `--iso PATH` selects a different ISO, `--offline` prevents downloads, `--regenerate` refreshes generated code. Existing flags `--debug`, `--symbols`, `--out=NAME`, `--gen-only` and Ninja targets remain available. `LLVM_MINGW_BIN` and `NINJA` can override tool locations. `--gen-only` prepares inputs and writes the Ninja graph, but does not compile.

The FFmpeg SDK is stored in `third_party/ffmpeg/`; it must contain matching Windows headers, import libraries and DLLs (FFmpeg 8.1 ABI). Linux-native FFmpeg libraries cannot be linked into this Windows executable. No SDK binaries are committed.

A distributor of the FFmpeg-enabled executable must also ship its required DLLs and comply with the applicable FFmpeg and dependency license notices and source availability obligations. See [FFmpeg legal information](https://ffmpeg.org/legal.html). Merely selecting an LGPL archive does not complete redistribution compliance. Release packaging and licensing review are left to the maintainer; these scripts do not modify the release workflow.

## Implementation

- External MP4 picture selection uses the existing movie/audio clock. Audio is not decoded from MP4s, and the original MPEG-2 path continues to run.
- D3D11VA is attempted when the device exposes video support; otherwise the asynchronous Vulkan Video decoder is used where supported, with CPU decoding fallback. The D3D11VA path stays on the render thread; the asynchronous path uses a bounded six-frame queue and selects a frame by timestamp. Vulkan still reads decoded frames back into host memory (not zero-copy).
- The asynchronous renderer uploads planar Y/U/V data and converts it to RGB with a D3D11 pixel shader, when supported. Synthetic test patterns and real-frame comparisons validate colors against software conversion; CPU color conversion is retained if validation fails. Unsupported pixel formats also use software conversion.
- An early disc movie-header hint preloads the asynchronous queue before the original audio starts. It expires after five seconds if unused. The original movie remains the fallback if an external frame is not ready.
- GRM50 remaps only the replacement path, preserving its original audio, subtitles and clock.

## Diagnostics

Messages in `grandia3.log` are prefixed with `HDMovies:` and are event-based, not periodic sync dumps. On Linux, run `grep -i 'HDMovies:' build/release/grandia3.log`; on Windows use `findstr /I /C:"HDMovies:" build\release\grandia3.log`. Example from a successful asynchronous session (timing and backend vary):

```text
HDMovies: route: async Vulkan/CPU
HDMovies: preloading GRM01 (buffer=6)
HDMovies: opened GRM01.mp4 (1920x1008, h264, 29.970 fps)
HDMovies: requested backend: Vulkan Video (GPU decode + RAM readback)
HDMovies: async worker started GRM01 using Vulkan Video (GPU decode + RAM readback) (buffer=6)
HDMovies: preload GRM01 reused at 0.010 s (ready=yes, queued=5)
HDMovies: planar GPU color synthetic test passed (BT.709 limited / BT.601 full)
HDMovies: presenting GRM01 at 0.010 s using Vulkan Video (GPU decode + RAM readback) [async, buffer=6]
HDMovies: GPU color validated (planar Y/U/V, D3D11 pixel shader, synthetic + 2 video frames)
```

`ready=yes` indicates a preloaded frame was usable; `queued` counts frames remaining after selection. The GPU color validation line confirms the GPU conversion is enabled; a validation failure retains CPU colors. Decoder errors and fallback events are also logged. GRM50 can log `HDMovies: alias GRM50 -> GRM01.mp4` when opened. A missing replacement is normal and does not generate repeated error messages. These logs are not an end-to-end audio/video latency measurement.

Optional troubleshooting environment variables (set before starting the game):

| Variable | Value / behavior |
| --- | --- |
| `GRANDIA3_HD_DECODER` | `cpu` forces software decoding; `vulkan` prefers asynchronous Vulkan with CPU fallback; `d3d11` requests the D3D11VA route. Unset for automatic selection. |
| `GRANDIA3_HD_GPU_COLOR` | `0` disables GPU color conversion on the asynchronous path, without disabling Vulkan decoding. |
| `GRANDIA3_HD_PRELOAD` | `0` disables asynchronous preloading. |
| `GRANDIA3_HD_SYNC_MS` | Optional asynchronous video timestamp offset in milliseconds (clamped to +/-100; default 0). Positive advances video selection. |

## Validation and limitations

The working development version was tested with Grandia III: Open Skies v1.0.10 on Nobara Linux using Wine/Proton and an AMD RX 9070 XT. GRM01, GRM02 and GRM03 confirmed Vulkan decoding, GPU color validation and successful preloading (a frame ready at audio time 0.010 s, five queued frames remaining). Native Windows D3D11VA, the consolidated build integration, Android regression checks, other movie IDs and all save/skip/disc-change cases still need testing. Zero-copy and disabling original MPEG-2 decoding are intentionally out of scope.
