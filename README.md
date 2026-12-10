# Warp Lab - a test bed for NVIDIA Reflex 2 Frame Warp

A small D3D12 aim trainer that calls NVIDIA's real Frame Warp runtime (`nvngx_latewarp.dll`) directly, with no Streamline and no game around it, plus a write-up of how the runtime works and a wrapper you can lift into another project.

![Warp Lab: scene at 19 fps, presented at 480 fps](docs/screenshots/shooting.png)

**No NVIDIA files are in this repository.** The runtime DLL ships with THE FINALS; you download it from your own Steam account with the commands below. The NGX SDK headers are fetched from NVIDIA's public Streamline repository when you build.

Not affiliated with NVIDIA or Embark Studios.

## What you need

- Windows 10/11 and a GeForce RTX card (RTX 20 series or newer).
- THE FINALS in your Steam library. It is free to play and does not need to be installed.
- Visual Studio 2022 or its Build Tools with "Desktop development with C++", including "C++ CMake tools for Windows".
- Git for Windows (with Git LFS, which its installer includes by default).

## 1. Get the Reflex 2 files from THE FINALS

This downloads 13 NVIDIA DLLs (about 107 MB) instead of the roughly 90 GB game, using [DepotDownloader](https://github.com/SteamRE/DepotDownloader).

Install DepotDownloader once:

```powershell
winget install SteamRE.DepotDownloader
```

Then, in a new terminal, from this folder:

```powershell
scripts\get-reflex2-files.cmd
```

A window opens showing a QR code. Scan it with the Steam mobile app and approve the sign-in. No password is typed. The files land in `finals-reflex2\`.

The script runs this one command, which you can also run yourself:

```powershell
DepotDownloader -app 2073850 -qr -filelist scripts\reflex2-files.txt -dir finals-reflex2
```

- `-app 2073850` is THE FINALS.
- `-filelist` points at [scripts/reflex2-files.txt](scripts/reflex2-files.txt), a list of patterns matching only NVIDIA's files (`sl.*.dll`, `nvngx*.dll` and similar). Everything else in the game is skipped.
- If the QR code will not scan in your terminal (it needs dark-on-light colours), use the script, which sets them. Or replace `-qr` with `-username <your steam name>` and DepotDownloader asks for the password and Steam Guard code itself.

What you get:

| File | What it is |
|---|---|
| `nvngx_latewarp.dll` | **The Frame Warp runtime.** The only file Warp Lab needs. |
| `sl.latewarp.dll` | Streamline plugin the game uses to drive it |
| `sl.reflex.dll`, `sl.pcl.dll`, `sl.common.dll`, `sl.interposer.dll` | Streamline core, Reflex and latency markers |
| `sl.dlss_g.dll`, `sl.deepdvc.dll`, `nvngx_dlssg.dll`, `nvngx_deepdvc.dll`, `nvngx_dlss.dll`, `nvngx_dlssd.dll`, `GFSDK_Aftermath_Lib.x64.dll` | Other NVIDIA features, not Frame Warp |

They sit under `finals-reflex2\Engine\Plugins\Runtime\Nvidia\...`. To check you have the build this repository was written against:

```powershell
Get-ChildItem finals-reflex2 -Recurse -Filter nvngx_latewarp.dll | Get-FileHash
```

The hash documented in [docs/FINDINGS.md](docs/FINDINGS.md) is `4CD075C1...A893D2` (v310.7.0, downloaded 10 December 2026). A newer game build may ship a newer runtime; the demo should still run, but the findings may no longer match.

## 2. Build

```powershell
.\build.bat
```

This fetches Dear ImGui 1.90.4 and the NGX SDK into `deps\`, builds `bin\warplab.exe`, and copies `nvngx_latewarp.dll` next to it.

## 3. Run

```powershell
bin\warplab.exe
```

Click the scene or press Tab to grab the mouse.

| Key | Action |
|---|---|
| F | Frame Warp on / off |
| Tab / Esc | grab / release the mouse |
| `[` `]` | added latency -/+ 10 ms |
| `-` `=` | scene frame-rate cap down / up |
| M | no-warp mask on the weapon on / off |
| WASD, left click | move, shoot |
| Space | freeze the scene (0 fps) while the warp keeps running |
| H | show pixels the runtime could not warp as black |

Set the scene cap low (say 20 fps) and add latency, then toggle F while turning: with the warp on, the picture follows the mouse at the presented rate even though the scene is rendered slowly and late.

On screen:
- **M1 box under the crosshair** lights up the moment a left click arrives. It is drawn after the warp, so it shows on the very next presented frame.
- **The gun** recoils and flashes only when a scene frame that includes the click reaches the screen. The gap between the two is the scene latency. "click to gun firing" under the box is that gap, measured for the last shot.
- **Top right:** scene frame rate, presented frame rate (only while Frame Warp is on), aim latency (how old the camera on screen is) and scene latency (how old everything else is). The numbers update once a second. They are measured inside the app, from input sample to the frame being handed over for display; GPU and monitor time come on top.

**Demo view.** Press Space to stop rendering new scene frames. Frame Warp keeps reprojecting the one frozen frame to wherever you look or walk, so you can turn away from it and see exactly how far a single frame stretches. The "view zoom-out" slider widens only the warp's target camera, which shrinks the warped frame inside the screen so its edges are visible without turning.

![Frozen scene, zoomed out: one frame reprojected, uncovered pixels in black](docs/screenshots/frozen-zoomed-out.png)

In this view, pixels the runtime could not warp are drawn black. Normally the runtime leaves the old, un-warped pixel there, which makes holes hard to tell apart from picture. To find them, the demo warps an image whose colours encode each pixel's own position, reads back which source pixel the runtime chose for every output pixel, and rebuilds the picture from that. The positions come from NVIDIA's runtime; the black fill and the rebuild are the demo's. Press H to switch back to the runtime's own output.

**Click registration.** With "clicks register on the next scene frame" ticked (the default), a click waits for the next scene frame to pick it up and fires along that frame's camera, as a real game does. Unticked, the click registers immediately at the present rate.

The demo has no guard band: the scene is rendered at exactly the screen's size and field of view, so what you see at the edges is the runtime's own behaviour.

`warplab.exe --selftest` runs the checks listed in [docs/FINDINGS.md](docs/FINDINGS.md) section 0 and writes the result to `warplab.log`. `--smoke` runs six seconds of scripted camera motion.

## How Frame Warp works

1. **The game renders a frame normally**, with whatever camera it had when rendering started. By the time that frame reaches the screen the mouse has moved on.
2. **Just before the frame is shown, the game hands the runtime three things:** the finished picture without the HUD, its depth buffer, and two cameras: the one the picture was rendered with and the newest one.
3. **The runtime reprojects the picture.** Each pixel has a depth, so its 3D position is known; the runtime moves every pixel to where it would appear from the newest camera. This is a compute job on the GPU and costs about 0.03 ms at 720p on an RTX 5090.
4. **Holes are not filled with anything new.** Turning reveals things the old frame never contained: a strip at the screen edge and slivers behind near objects. In those places the runtime leaves the original, un-warped pixel where it was. Around each hole it also switches a random scattering of pixels back to the un-warped picture, so the boundary is a dithered fade instead of a hard line.
5. **The HUD is drawn on top afterwards**, so it does not move. Parts of the scene that must not move either, such as the first-person weapon, are marked in a mask.

### What the runtime is not

This describes `nvngx_latewarp.dll` v310.7.0 driven directly on driver 616.56.

- **It is not a neural network.** The DLL is under 1 MB and contains four small hand-written GPU kernels. The only constant table in them is a 32x32 blue-noise pattern for the dither; there are no model weights.
- **It does not in-paint.** No kernel searches for, stretches or invents colour for a revealed area. In a measured warp (4 degree turn at 1280x720) every pixel of the revealed 40-column strip was exactly the un-warped pixel at the same screen position.
- **It keeps no memory of earlier frames.** Every call warps only the picture given in that call. Showing it an earlier frame that had already seen the revealed area changes nothing in the output.
- **It does not use motion vectors.** The input is accepted and no kernel reads it, so moving objects are warped as if they were static. (From reading the kernels; not tested at runtime.)

NVIDIA's launch post says holes are in-painted using "camera, color and depth data from prior frames". That does not match the points above as worded. Whether the game drives the runtime in a mode this demo does not trigger, or the launch driver delivers a newer runtime, is open: THE FINALS itself was never run or captured for this work. See [docs/FINDINGS.md](docs/FINDINGS.md) section 0b.

### How the game gets the newest camera in at the last moment

The game does not pass the camera when it records the warp. Its Streamline plugin gives the runtime a small GPU buffer instead, and the warp reads the camera from that buffer only when the GPU actually runs it. The plugin then holds the GPU queue until the game has sampled input for the next frame and written it into the buffer. So frame N is warped with the camera of frame N+1.

Warp Lab does the same thing on a small scale when "late camera feed" is ticked: it records the warp, reads the mouse once more, and overwrites the buffer just before submitting.

## What is and is not Reflex 2 here

- **Frame Warp: yes.** The real runtime, called the way the game's plugin calls it (one warp per presented image, camera through the GPU buffer).
- **Reflex Low Latency: no.** The demo does not use the Reflex SDK's frame pacing (`sl.reflex.dll` / the driver's low-latency mode).
- **Streamline: no.** The demo bypasses `sl.latewarp.dll` and talks to NGX directly. The plugin's behaviour is documented from static analysis only.

## Using it in your own project

[src/latewarp.h](src/latewarp.h) and [src/latewarp.cpp](src/latewarp.cpp) are a self-contained wrapper around NGX feature 15. The whole contract, on D3D12:

1. `NVSDK_NGX_D3D12_Init`, then `GetFeatureRequirements` for feature 15.
2. Create the feature with `Latewarp.Output.Width` / `Latewarp.Output.Height`.
3. Once per presented image, evaluate with the HUD-less colour, the depth buffer, an output texture with unordered access, `Latewarp.IsRenderedFrame = 0`, and the two cameras: either four `float[16]` matrices, or a 128-byte GPU buffer (`Latewarp.MatrixBuffer`) that you can overwrite after recording the call.
4. Re-bind your descriptor heaps afterwards; NGX replaces them on the command list.

Every parameter, the buffer layout, the kernels and the Streamline plugin's flow are in [docs/FINDINGS.md](docs/FINDINGS.md).

Whether you may ship NVIDIA's DLL with your own software is a question for NVIDIA's licence terms, not this repository.

## Files

- `src\latewarp.h/.cpp`: the NGX wrapper.
- `src\main.cpp`: the game, the self-test and the scripted run.
- `scripts\get-reflex2-files.cmd`, `scripts\reflex2-files.txt`: the download from THE FINALS.
- `scripts\fetch-deps.bat`: fetches ImGui and the NGX SDK into `deps\`.
- `build.bat`, `CMakeLists.txt`: MSVC + CMake + Ninja build.
- `docs\FINDINGS.md`: the full technical reference, with what was and was not verified.
- `tools\`: the extraction and IDA scripts used for the analysis. Their output is NVIDIA's code and is not included.

## Licence

MIT for the files in this repository; see [LICENSE](LICENSE).
