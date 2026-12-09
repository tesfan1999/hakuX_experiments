# FMV overlay profiling experiment

This branch adds opt-in timing around the Xbox NV2A video-overlay path in
`hw/xbox/hle/pb/pbdraw.c`. It does not change synchronization or rendering.

## Build

Follow [android/README.md](android/README.md) for the full native-core and APK
build. The important detail is to rebuild `hakuxcore`, run
`bash tools/native/app-libs.sh`, and then assemble the APK; otherwise Gradle
will package the previous native library.

Build from branch `fmv-overlay-profiling`.

## Capture

Install and launch the experimental APK on the Retroid Pocket Mini V2. With
ADB connected:

```sh
adb shell setprop debug.hakux.fmvprof 1
adb logcat -c
adb logcat -v threadtime -s hakuX-fmv-prof
```

Start the same prerendered cutscene in KOTOR or the Mafia 1 Xbox port and let
it play for 10-20 seconds. The profiler emits up to 600 samples per path, each with:

- `wait`: time spent in `coh_pend_wait` waiting for pending GPU copies to
  land in guest memory.
- `upload`: total time spent in `hle_draw_overlay_upload`.
- `cpu_yuv` in `convert` samples: time spent in the scalar BT.601 YUY2/UYVY-to-RGBA
  conversion for the overlay path.
- `texture-convert` samples: the same CPU conversion when a title uploads movie
  frames as YUV textures rather than using the NV2A overlay.
- input/output dimensions and source pitch.

Stop the log capture with Ctrl+C, then disable the property:

```sh
adb shell setprop debug.hakux.fmvprof 0
```

## Interpreting results

- Consistently high `wait` with low `upload`: investigate the overlay
  coherence dependency and whether the wait is necessary for every frame.
- High `cpu_yuv` in either `convert` or `texture-convert`: optimize the CPU
  YUV converter first; both paths share the same scalar conversion routine.
- High `upload` but low `cpu_yuv`: inspect overlay arena allocation, memory
  copies, and the Vulkan upload path.
- `texture-convert` samples without overlay samples: the title is likely using
  the YUV texture path, not the NV2A overlay path.
- Neither is high, or no samples appear: this overlay path is not the
  demonstrated bottleneck; next trace the movie's guest decoder and its
  presentation path instead. No samples may also mean the game does not use
  the modeled NV2A overlay.

Do not remove or bypass `coh_pend_wait` based on intuition alone. It protects
correctness when the GPU has pending writes to the video surface.
