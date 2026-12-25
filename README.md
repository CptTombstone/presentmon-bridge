# presentmon-bridge

Lightweight, stateless Windows C++17 CLI bridge wrapping Intel's **PresentMon Service SDK** (`PresentMonSharedService` / `PresentMonAPI2Loader`) for [Latency Lab](https://github.com/CptTombstone/latency-lab).

## Features

- **Per-run CLI lifecycle** controlled via JSON-lines on `stdout` and `"stop"` on `stdin` (plus `Ctrl+C` / `CTRL_BREAK_EVENT`).
- **Swapchain-verified lock-on:** Polls Win32 process snapshots (`CreateToolhelp32Snapshot`) for `--process`, calls `pmStartTrackingProcess()`, and waits for the first presented frame from `pmConsumeFrames()` before emitting `locked` (eliminating focus and swapchain races in tools like `LosslessScaling.exe`).
- **Dual queries on one session:**
  - `pmRegisterFrameQuery` capturing PresentMon 2.x per-frame timing, pipeline stages, software latency (`MsPcLatency`, `MsClickToPhotonLatency`, `MsAllInputToPhotonLatency`, `InstrumentedLatency`), `PresentMode`, `FrameType`, and `MsAnimationError` into a Latency Lab–compatible CSV.
  - `pmRegisterDynamicQuery` polling vendor-agnostic hardware telemetry (`GPUPower`, `GPUUtilization`, `GPUTemperature`, `GPUFrequency`, `GPUMemorySizeUsed`, `CPUUtilization`, `CPUFrequency`, `CPUPower`, `CPUTemperature`) via `PresentMonSharedService` for NVIDIA, AMD, and Intel GPUs.
- **Introspection-driven:** Queries `pmGetIntrospectionRoot()` at startup to detect available metrics, select the active GPU adapter, and normalize units (`TimeInSeconds` in seconds, `GPUMemorySizeUsed` in bytes, power in Watts, clocks in MHz).

## Requirements

- Windows 10/11 x64
- Visual Studio Build Tools (MSVC C++17) + CMake 3.20+
- Intel PresentMon Service installed (`PresentMonSharedService` running) with SDK at `C:\Program Files\Intel\PresentMon\SDK`

## Build

```powershell
cmake -S . -B build
cmake --build build --config Release
```

To point at a custom PresentMon SDK path:

```powershell
cmake -S . -B build -DPRESENTMON_SDK_DIR="D:/SDK/PresentMon"
cmake --build build --config Release
```

The build links the MSVC runtime statically (`/MT` in Release) and copies `PresentMonAPI2Loader.dll` next to `build/Release/presentmon-bridge.exe` automatically (never bundling `PresentMonAPI2.dll`).

## Releases (GitHub Actions)

Releases are built and published automatically by [`.github/workflows/release.yml`](.github/workflows/release.yml) on `windows-latest`:

- **Tag-push release:** Pushing a `v*` tag triggers a Release build against the pinned Intel PresentMon `v2.6.1` SDK (SHA-256 verified), runs CLI smoke tests (`--version` and `--help`), packages `presentmon-bridge-win64.zip` (`presentmon-bridge.exe`, `PresentMonAPI2Loader.dll`, `THIRD_PARTY_NOTICES.txt`) + `presentmon-bridge-win64.zip.sha256`, and publishes the GitHub Release via `gh release create`.
- **Version consistency guard:** On tag pushes, CI verifies that the Git tag matches `v<PROJECT_VERSION>` in `CMakeLists.txt` and fails fast on mismatch.
- **Manual dry run:** Use **Actions -> Build and Release presentmon-bridge -> Run workflow** (`workflow_dispatch`) with `publish: false` (default) to test a build without publishing a release, or `publish: true` to publish.

To cut a new release:

```powershell
# 1. Bump project(presentmon-bridge VERSION X.Y.Z LANGUAGES CXX) in CMakeLists.txt
# 2. Commit and push main
git tag v0.2.0
git push origin v0.2.0
```

## Usage

```powershell
.\build\Release\presentmon-bridge.exe `
  --process LosslessScaling.exe `
  --output capture.csv `
  --telemetry-output telemetry.json `
  --poll-ms 250 `
  --wait-timeout-sec 30
```

### CLI Options

| Flag | Required | Default | Description |
| --- | --- | --- | --- |
| `--process <exe>` | Yes | — | Case-insensitive process executable name (e.g. `Cyberpunk2077.exe`, `LosslessScaling.exe`) |
| `--output <path.csv>` | Yes | — | Output path for PresentMon-compatible frame CSV |
| `--telemetry-output <path.json>` | No | — | Optional JSON summary of polled hardware telemetry and run metadata |
| `--poll-ms <int>` | No | `250` | Hardware telemetry polling interval in milliseconds (`50`–`5000`) |
| `--wait-timeout-sec <int>` | No | `0` | Seconds to wait for lock-on before timing out (`0` = wait indefinitely until `stop`) |
| `--require-fullscreen` | No | `false` | Require the tracked PID to own a visible monitor-sized window before locking |
| `--wait-for-start` | No | `false` | Lock onto the swapchain (emitting `locked`), then discard frames until `start\n` arrives on `stdin` before writing CSV rows and accumulating telemetry |
| `--lock-min-fps <float>` | No | `20.0` | Minimum sustained FPS per swapchain over `--lock-window-ms` before locking (`0` = immediate lock on first frame) |
| `--lock-window-ms <int>` | No | `1000` | Sliding window duration (ms) for sustained-stream lock gating (max inter-frame gap `200 ms`) |
| `--auto-stop-idle-ms <int>` | No | `0` | Auto-stop failsafe: stop cleanly if no locked-swapchain frames arrive for N ms (or fullscreen window disappears for 1000 ms when `--require-fullscreen` is set); `0` = disabled |
| `--inspect` | No | `false` | Print PresentMon SDK version, selected GPU, registered metrics, and a sample telemetry poll as JSON |
| `--version` | No | — | Print build version string (e.g. `v0.2.0`) to `stdout` and exit `0` |
| `--help`, `-h` | No | — | Print usage and exit |

### Control Protocol (`stdout` / `stdin`)

One unbuffered JSON object per line on `stdout`:

- `{"event":"session_open","api_version":"...","gpu":"..."}`
- `{"event":"waiting_for_process","process":"LosslessScaling.exe"}`
- `{"event":"waiting_for_frames","process":"LosslessScaling.exe","pid":1234}`
- `{"event":"locked","process":"LosslessScaling.exe","pid":1234,"frames":0,"swapchain":"0x...","lock_fps":144.0,"fullscreen_window":{"w":2560,"h":1440}}`
- `{"event":"recording_started","process":"LosslessScaling.exe","pid":1234,"swapchain":"0x..."}` (emitted when `--wait-for-start` receives `start\n` on `stdin`)
- `{"event":"recording","frames":240,"gpu_power_w":310.5,"gpu_load_pct":98.0,...}` (periodic ~1s heartbeat)
- `{"event":"stopped","stop_reason":"stdin","frames":1850,"output":"...","telemetry_summary":{...}}` (`stop_reason`: `"stdin"`, `"signal"`, `"idle_timeout"`, or `"fullscreen_lost"`)
- `{"event":"error","code":"...","message":"..."}`

Send `stop\n` on `stdin` (or `Ctrl+C` / `CTRL_BREAK_EVENT`) to flush remaining frames, write `--telemetry-output`, close the session cleanly, and exit `0`.
