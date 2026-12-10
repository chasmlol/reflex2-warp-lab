# Reflex 2 Frame Warp (Latewarp) - reverse-engineering reference

Binaries (from THE FINALS, Steam depot 2073851):

| File | SHA-256 |
|---|---|
| `nvngx_latewarp.dll` (NGX feature 15, snippets rel_310_7, v310.7.0) | 4CD075C1602458F731480DB39C8C84965FB15C36E77C5ECC3304A6C199A893D2 |
| `sl.latewarp.dll` (Streamline 2.12 plugin, id 6) | 21F2A6F702181D165A296A9865E3E60D01A9F3EA1BC49BF3744E6DD785934CE1 |
| `sl.reflex.dll` | 7E6E4CCC4B561BD449FB0DA90709D9B96B08C3F6F4697362CAAA359E72A58A67 |

All addresses are RVAs (image base 0x180000000). Sections A to C are **static analysis only** (IDA 9.3 on copies; nothing was loaded or run). Section 0 lists what was then checked against the real runtime on an RTX 5090.

Labels: **Observed** = directly in code/data. **Derived** = calculated from observed facts. **Inferred** = best explanation, not proven.

The decompiler listings and the extracted GPU kernels behind this document are NVIDIA's code and are not in this repository. The scripts that produced them are in `tools\`, so they can be regenerated from your own copy of the DLLs:
- `tools\fatbin.py`: extracts the four GPU kernels as PTX text (LZ4-decompressed from the CUDA fatbins in `.data`). The offsets in it are for the exact DLL hashed above.
- `tools\ptxparams.py`: lists which kernel-parameter offsets each PTX file reads.
- `tools\q.py`: idalib (IDA Pro 9) query tool used for strings, xrefs and decompilation.

---

## 0. Runtime checks (warplab `--selftest`, 1280x720, direct NGX on D3D12)

Camera A is the rendered frame, camera B (yaw +4 deg, pitch -1.5 deg, 12 cm sideways) is the target. Numbers are mean absolute difference per channel (0..255). Unwarped A against the true B render is 21.36.

| Claim from the static analysis | Test | Result |
|---|---|---|
| No "register frame" call is needed; one `IsRenderedFrame=0` evaluate is the whole contract | Fresh feature, a single warp call | Confirmed: 4.93 against true B |
| `Latewarp.MatrixBuffer` = 128 bytes, `[M, inverse(M)]`, M = target clip to rendered clip | Fresh feature, single call with the buffer and no pointer matrices | Confirmed: output identical to the pointer route (0.00) |
| The GPU reads the matrix buffer when it executes, not when the call is recorded | Buffer holds a no-op matrix during recording, real target written afterwards | Confirmed: output still warped to B (4.91) |
| `IsRenderedFrame=1` does no warp | Call with the flag set and target B | Confirmed: identical to A (0.00) |
| The feature keeps no image history | Warp with and without an earlier frame that had seen the revealed area, 4 variants | Confirmed: revealed-strip error 15.01 in all four |
| A hole is "filled" with the un-warped pixel at the same screen position; there is no search or extrapolation (A7) | Compared the warp output pixel by pixel with the un-warped frame A | Confirmed: in the 40 columns revealed by the turn, 100.0% of pixels are exactly A's pixel at that position and 0.0% match the true view |
| Output colours are point-sampled copies, never blended | 4000 warped pixels checked for an exact match in A nearby | 98.1% are exact copies of an A pixel within 80x40 px |
| Pixels near holes are randomly sent back to the un-warped frame (dither) | Share of un-warped pixels by column | 86.6% un-warped in columns 60 to 100 from the edge, beyond the 45-column revealed strip; 2.1% at the opposite edge |
| Equal target and rendered WorldToView becomes a passthrough | Target = A | Output identical to A, which an exact identity warp would also give; passthrough itself not distinguishable |
| Passing `Latewarp.Backbuffer` switches to a delta blend | Backbuffer = Hudless, UI alpha zero | Not distinguishable: the formula reduces to the plain warp with these inputs |

Additional observation: two fresh features give bit-identical output for the same inputs, while a second or third call on the same feature differs slightly (mean 1.19). Derived: this matches the per-call seed in A3 feeding a noise pattern in the fill.

Not checked at runtime: required resource states (the D3D12 debug layer was not run; NON_PIXEL_SHADER_RESOURCE inputs and an UNORDERED_ACCESS output work), and everything in sections B and C.

Cost: about 0.026 ms of GPU time per warp at 1280x720 (200 back-to-back evaluates, rough).

---

## 0b. Against NVIDIA's launch posts (read 10 Dec 2026)

Sources: NVIDIA's announcement and its THE FINALS latency guide (both dated 9 Dec 2026), plus Back2Gaming's test on driver 621.47 with LDAT and FrameView 2.0.

| What the posts say | What was found here | Verdict |
|---|---|---|
| "Reflex Frame Warp only reduces camera rotation latency, not mouse click latency." Back2Gaming measured click latency unchanged | The warp only moves pixels to a newer camera; nothing a click causes is touched | Agrees |
| The CPU "calculates the camera position of the next frame in the pipeline", and Frame Warp samples it and warps the frame just rendered | sl.latewarp warps frame N with the camera written by `slReflexSetCameraData` for frame N+1, through the async matrix buffer and fence (B4) | Agrees |
| Run uncapped with VSync off, because a cap "can disrupt when camera data is made available" | The GPU queue waits on that fence for the next frame's camera; a later next frame means a later or staler warp (B2, B4) | Consistent |
| Use above 70 FPS "to maintain optimal image quality" | Revealed areas show the old frame, so the visible error grows with frame time (A7) | Consistent |
| All GeForce RTX GPUs | Minimum architecture 0x160 (RTX 20 series); kernels for sm_75 and up (A8) | Agrees |
| Locks Reflex Low Latency on; not compatible with Frame Generation | sl.latewarp requires sl.reflex and takes its camera data from it (B3, C) | Agrees on Reflex; Frame Generation not examined |
| Holes are filled by "a latency-optimized predictive rendering algorithm that uses camera, color and depth data from prior frames to in-paint" | In this DLL, driven directly, a hole gets the un-warped pixel of the frame being warped, with a dithered edge. No earlier frame is stored or read (section 0, A7) | **Does not match as worded** |

On the last row, three explanations are open and none is proven:
1. The wording describes exactly this: the "prior frame" is the already-rendered frame being warped, and its colour is what fills the hole.
2. The game runs a mode this demo does not trigger. Kernel B has a mode (+380 = 4) that blends with whatever is already in the Output texture near screen edges; if the game reuses one Output texture, that would be the previous presented frame.
3. A newer runtime is delivered with the launch driver. NGX looked for an over-the-air copy of latewarp under `C:\ProgramData\NVIDIA\NGX\models\latewarp` before loading the game's DLL, and found none on this machine (driver 616.56, August 2026). The posts require "the latest Game Ready Driver"; Back2Gaming tested on 621.47.

Not checked: the game itself was never run, so nothing here is a capture of THE FINALS' actual output.

The game's own executables were downloaded to look for Embark's side of the integration (all validly signed by Embark Studios AB), but they cannot be read statically. In `Discovery-d.exe` and `Discovery-e.exe` the `.text`, `.rdata` and `.pdata` sections have entropy 8.00 (encrypted on disk), `Discovery-d.exe` carries `dnv0`..`dnv4` sections and both contain "denuvo" strings, and `runtime.dll` consists of `packer*` sections. No Frame Warp, Streamline or Reflex string is readable in any of the seven files. The protection was left alone, so what the game passes for the weapon mask, the UI layer and the fill mode remains unknown.

---

## A. nvngx_latewarp.dll

Entry points (Observed):
- `NVSDK_NGX_D3D12_CreateFeature` 0x159B0 -> `NGXLatewarp::CreateFeature` 0x16F70
- `NVSDK_NGX_D3D12_EvaluateFeature` 0x15B20 -> `NGXLatewarp::EvaluateFeature` 0x17230
- `NVSDK_NGX_D3D12_GetFeatureRequirements` 0x14730 -> 0x11CB0
- `NVSDK_NGX_D3D12_Init_Ext` 0x15C80 (verifies the caller module is nvngx.dll)
- `NGXLatewarp::Init` 0x19940; object ctor 0x169B0

NGX parameter vtable (MSVC emits overloaded virtuals in reverse declaration order):
- Set: +0 void*, +8 ID3D12Resource*, +16 ID3D11Resource*, +24 int, +32 unsigned, +40 double, +48 float, +56 ull.
- Get: +64 void**, +72 ID3D12Resource**, +80 ID3D11Resource**, +88 int*, +96 unsigned*, +104 double*, +112 float*, +120 ull*. +128 Reset.

### A1. Parameters

All read in `EvaluateFeature` 0x17230 unless noted. Every "required" failure returns 0xBAD00005. Observed.

| Parameter | Type | Required | Default |
|---|---|---|---|
| `Latewarp.Output.Width`, `Latewarp.Output.Height` (CreateFeature) | int | yes | - |
| `Output` | void* (ID3D12Resource) | yes | - |
| `Latewarp.HudlessColor` | void* | yes | - |
| `Depth` | void* | yes, even when IsRenderedFrame=1 | - |
| `Latewarp.Backbuffer`, `Latewarp.UIColorAlpha`, `MotionVectors`, `Latewarp.NoWarpMask` | void* | no | null |
| `Latewarp.{Output,HudlessColor,Backbuffer,UIColorAlpha,NoWarpMask}.Subrect.Base.X/.Base.Y/.Width/.Height`, `Latewarp.Depth.Subrect.*`, `Latewarp.MV.Subrect.*` | int | no | 0; all four zero = full texture |
| `Latewarp.EvalFlags` | unsigned | no | 0 |
| `Jitter.Offset.X`, `Jitter.Offset.Y` | float | no | 0.0 |
| `Latewarp.DepthInverted` | int | no | **1** |
| `Latewarp.IsRenderedFrame` | int | no | 0 |
| `Latewarp.FrameID` | unsigned | no | 0 |
| `Latewarp.UsePremultiplyUIAlpha` | unsigned | no | 0 |
| `Latewarp.MatrixBuffer` | void* (ID3D12Resource) | no | null |
| `Latewarp.WorldToViewMatrix`, `Latewarp.ViewToClipMatrix`, `Latewarp.PrevRenderedWorldToViewMatrix`, `Latewarp.PrevRenderedViewToClipMatrix` | void* to 16 floats, copied with no null check | all four, only when IsRenderedFrame==0 and MatrixBuffer is null | - |

- A negative, zero-size or out-of-bounds subrect logs an error and nulls that resource; fatal only for the three required resources (0x1A0A0).
- A null command list returns success immediately; an unknown handle returns 0xBAD00004.

### A2. Latewarp.EvalFlags

Only **bit 0** is read. It matters only when IsRenderedFrame==0 and the Output subrect is smaller than the Output texture: with bit 0 clear, the plain composite kernel first fills the whole Output texture, then the warp writes the subrect; with bit 0 set that pre-fill is skipped.

### A3. IsRenderedFrame, FrameID, state

- **IsRenderedFrame != 0:** no matrix parameter is read and nothing is warped. Only the composite kernel runs over the full Output texture. Output = Backbuffer if passed, otherwise UI over Hudless.
- **IsRenderedFrame == 0:** the warp runs on the Depth/Hudless/optional inputs of this call.
- **No image history is kept.** Per-instance state is the creation size, a counter incremented by 257 per evaluate (noise seed, kernel params +192), the last matrices (telemetry compare only), and the internal scatter buffer, cleared every warp.
- **Implicit promotion:** with pointer matrices, if every element of WorldToView equals PrevRenderedWorldToView within 1e-6 the call is treated as a rendered frame (the projection is not part of the test).
- **FrameID** is stored at kernel params +340 and read by no kernel. It has no effect on the image.

### A4. The four matrix pointers

- 16 float32 each, row-major storage, row-vector maths (D3D / DirectXMath style, translation in elements 12..14).
- `WorldToViewMatrix` / `ViewToClipMatrix` = the newest camera (warp target). `PrevRendered*` = the camera the passed colour and depth were rendered with.
- The host builds `M = inverse(ViewToClip) * inverse(WorldToView) * PrevRenderedWorldToView * PrevRenderedViewToClip`, computed camera-relative for precision. M maps new clip space to rendered clip space; `invM` is its inverse. A non-finite M leaves both as identity (no warp).
- Kernels transform `(ndc.x, ndc.y, depthSample, 1)` with `ndc.y = (1-v)*2-1` and depth taken raw from the red channel.
- **Path selection:** a single gather kernel (D) is used when the rotation between the cameras is below 2.0 degrees and the centre point stays on screen; otherwise scatter kernel A writes an internal R32G32_FLOAT buffer, then gather kernel B resolves it.

### A5. Latewarp.MatrixBuffer

- An `ID3D12Resource*` buffer; the DLL takes its GPU virtual address and passes it to the kernels (params +400).
- Used only when IsRenderedFrame==0. When non-null it replaces the four pointers, no host matrix maths runs, and the path is always scatter + gather.
- The kernels dereference it at GPU execution time.
- Layout, 128 bytes, no header, size not validated:

| Offset | Size | Content |
|---|---|---|
| 0 | 64 | M: new clip -> rendered clip (16 floats, row-major) |
| 64 | 64 | inverse(M): rendered clip -> new clip |

### A6. Resources

- **Inputs:** an SRV is created with typeless/sRGB/depth formats mapped to typed ones (D32 -> R32_FLOAT, D24 -> R24_UNORM_X8, RGBA8/BGRA8 typeless or sRGB -> UNORM, R10G10B10A2 -> UNORM, RGBA16 typeless -> FLOAT). No input-format whitelist.
- **Output:** the format must support typed UAV load and store, else "format %u is unsupported". Inferred: it must be created with ALLOW_UNORDERED_ACCESS.
- **Size:** the Output subrect must not exceed the creation size.
- **States:** the DLL issues no transition barriers and checks no states. Inferred: inputs shader-readable, Output in UNORDERED_ACCESS.
- **Side effect:** `SetDescriptorHeaps` is called on the app's command list. Re-bind heaps and pipeline state after Evaluate.
- **Kernel usage (from PTX):**
  - `MotionVectors` is never read.
  - `DepthInverted` only changes depth priority in the scatter resolve.
  - `NoWarpMask`: red > 0 means do not warp that pixel; sampled with 1, 5 or 9 taps depending on whether jitter is non-zero.
  - With `Backbuffer`: `out = Backbuffer(dst) + (Hudless(src) - Hudless(dst)) * (1 - UI.a(dst))`, saturated.
  - Without `Backbuffer`: `out = Hudless(src)*(1-a) + UI`.

Kernel parameter block `LatewarpParamsStruct` (408 bytes):

| Offset | Content |
|---|---|
| 0, 8, 16, 24, 32, 40, 48, 56 | Textures: Backbuffer, Hudless, UI, MV, Depth, scatter buffer, Output, NoWarpMask |
| 64 / 68 | Output texture W/H |
| 72, 88, 104, 120, 136, 152, 168 | Rects: Output, Backbuffer, Hudless, UI, Depth, MV, NoWarpMask |
| 184 / 188 | Depth W/H |
| 192 | Seed |
| 196 | float `outSubW*32/2160` |
| 200 / 264 | M / invM |
| 340 | FrameID |
| 344 / 348 | Jitter |
| 352 / 353 | depthInverted / backbuffer mode |
| 360, 364, 374 | jitter-nonzero, use-mask, premultiplied UI |
| 400 | MatrixBuffer GPU address |

### A7. The kernels in detail (from the sm_120 PTX)

**Kernel A, scatter** (runs over the depth image):
- Point-fetches depth, multiplies the pixel's NDC position by inverse(M), divides by w. A point that lands off screen writes nothing.
- Each source pixel writes 0, 1, 2 or 4 texels of the scatter buffer (a small splat sized by the gap to its neighbours), so stretched surfaces do not open pinholes.
- A texel holds 64 bits: the high word is the reprojected depth key shifted left one bit, plus a no-warp-mask bit; the low word is the offset back to the source pixel as two half-floats.
- Conflicts are resolved with a 64-bit max write (`sured.p.max`), so the nearest surface wins. There are no other atomics.
- A source pixel under the no-warp mask is not moved; it marks its own position.

**Kernel B, resolve** (runs over the output image):
- **Hole test:** the scatter texel at the output pixel is empty.
- **Hole or masked pixel:** output = Hudless at the pixel's own position with UI composited (or the Backbuffer unchanged in backbuffer mode). That is the whole "fill". B never reads depth and has no search loop over colour.
- **Otherwise:** output = Hudless at the source position given by the stored offset, point-sampled.
- **Dither:** two noise values (a 32x32 blue-noise table shifted by the per-call seed, or an integer hash) give a random probe direction scaled by R = `outputWidth*32/2160` pixels (about 19 px at 1280 wide). In the default mode the pixel is only warped if the scatter texels at both probes are non-empty, so pixels within about R of a hole randomly fall back to the un-warped picture.
- Three ints at params +376 (noise source), +380 (probe mode, 0 to 5) and +384 (probe shape) select this behaviour. Inferred: +380 is 0 in normal use; the host only writes 5 when a global that is never written exceeds 144.0, and the runtime measurements match mode 0. Mode 3 is a debug mode that injects synthetic holes; mode 4 blends with the existing contents of Output near screen edges.

**Kernel D, single gather** (rotation under 2 degrees): takes depth at the output pixel, applies M, point-samples Hudless there. If the source is off screen or masked it writes the un-warped pixel. No scatter buffer, no noise.

**Kernel C, composite:** UI over Hudless, or the Backbuffer, with no warp.

No kernel reads the motion vectors (+24), FrameID (+340) or jitter values (+344/+348). The only constant table in any kernel is the 1024-byte blue-noise pattern.

### A8. GetFeatureRequirements (0x11CB0)

- Accepts only feature id 15. `MinHWArchitecture` = 0x160 (Turing, RTX 20 series). `MinOSVersion` = "10.0.0".
- `FeatureSupported` = 0 when supported; bit 4 = adapter too old, bit 8 = OS too old.
- No driver-version check exists in this DLL. The kernels ship for sm_75, sm_86, sm_89 and sm_120.

---

## B. sl.latewarp.dll (what the game actually loads)

Plugin JSON: id 6, namespace "latewarp", requires sl.common / sl.pcl / sl.reflex, incompatible with sl.nvperf, `"hooks": []`.

Exports through `slGetPluginFunction`: slOnPluginLoad, slOnPluginStartup, slOnPluginShutdown, slSetData, `slLatewarpSetOptions` 0x42120, `slLatewarpPreSubmit` 0x42180, slIsSupported, slFreeResources, `slShouldSkipRender` 0x40100.

### B1. LatewarpOptions

StructType GUID **{F9147248-3EBC-4C44-9BE9-8DEE5E6C05F1}**, structVersion 1 to 3.

| Offset | Size | Use in plugin | Field |
|---|---|---|---|
| 0 / 8 / 24 | 8 / 16 / 8 | next, GUID, structVersion | BaseStructure |
| 32 | 4 | never read | not determined |
| 36 | 1 | evaluate runs only if non-zero | Inferred: `latewarpActive` |
| 40 | 8 | version >= 2; called on evaluate failure | Inferred: error callback |
| 48 | 1 | version >= 3 -> `Latewarp.UsePremultiplyUIAlpha` | Inferred: premultiplied-UI flag |

No field with the role of `predictiveRenderActive` is read by this plugin, and the layout does not match the mock header in NVIDIA's public sample.

### B2. slLatewarpPreSubmit(queue)

Does nothing unless the last evaluate set a pending flag. Otherwise it makes the caller's command queue wait (GPU-side `Wait`) on the async-matrix fence for value `frame + 1`. Call it once per frame after `slEvaluateFeature(kFeatureLatewarp, ...)` and before executing the command list that contains the warp.

### B3. Evaluate path

Tags consumed:

| Buffer type | Id | Required | NGX parameter |
|---|---|---|---|
| kBufferTypeScalingOutputColor | 4 | yes | `Output` |
| kBufferTypeHUDLessColor | 2 | yes | `Latewarp.HudlessColor` |
| kBufferTypeDepth | 0 | yes | `Depth` |
| kBufferTypeBackbuffer | 53 | optional | `Latewarp.Backbuffer` |
| kBufferTypeMotionVectors | 1 | optional | `MotionVectors` |
| kBufferTypeNoWarpMask | 54 | optional | `Latewarp.NoWarpMask` |
| kBufferTypeUIColorAndAlpha | 23 | optional | `Latewarp.UIColorAlpha` |

Per evaluate the plugin sets `Latewarp.MatrixBuffer` (its 128-byte async buffer), `Latewarp.IsRenderedFrame` = 0 always, `Latewarp.FrameID`, `Latewarp.DepthInverted` and `Jitter.Offset.*` from `sl::Constants`, the resources and all seven subrect groups, and `Latewarp.UsePremultiplyUIAlpha`. It never sets the four matrix pointers or `Latewarp.EvalFlags`.

- One NGX evaluate per `slEvaluateFeature`, on the caller's command list and thread.
- PCL markers: `eLateWarpPresentEnd` and `eLateWarpRenderSubmitStart` before, `eLateWarpRenderSubmitEnd` and `eLateWarpPresentStart`(frame+1) after.
- The "evaluate thread" and "present thread" named in the strings are vestigial: their pointers are never assigned, there is no Present hook and no re-warp at present. The only worker is the `sl.latewarp.asyncMatrixWatcher` watchdog.

### B4. Async matrix buffer (the "last moment" camera feed)

- Fence "sl.latewarp.asyncMatrix.fence" and buffer "sl.latewarp.asyncMatrix.buffer" (128 bytes, persistently mapped, starts as two identity matrices).
- **Writer:** a callback registered with sl.reflex runs synchronously inside `slReflexSetCameraData` on the game's thread. It computes M and inverse(M), copies them into the mapped buffer, then signals the fence with the frame id.
- **Timing (Derived):** frame N's warp is recorded holding only the buffer's GPU address. PreSubmit makes the queue wait for fence value N+1, signalled when the game calls `slReflexSetCameraData` for frame N+1. The GPU therefore executes frame N's warp with frame N+1's camera, the newest input available.
- **Watchdog:** every 50 ms, if the last signal is older than 100 ms the fence is signalled with UINT64_MAX so a stalled game cannot deadlock the GPU queue.

---

## C. sl.reflex.dll

Matches the public Streamline source (`source\plugins\sl.reflex\reflexEntry.cpp`) for these functions.

- **`slReflexSetCameraData(viewport, frame, cameraData)`** sends PCL marker `eCameraConstructed`, stores the data in a 6-entry ring, and calls the callback registered by sl.latewarp with (frame, cameraData). The application supplies all four matrices; sl.reflex derives nothing.
- **`ReflexCameraData`** {C83CBB02-B4E2-4260-9CA2-D0C3DE3A9684} v1: +32 worldToViewMatrix, +96 viewToClipMatrix, +160 prevRenderedWorldToViewMatrix, +224 prevRenderedViewToClipMatrix (row-major float4x4).
- **`slReflexGetPredictedCameraData`** is a first-order constant-velocity extrapolation of the camera (position `2*pos - prevPos`, rotation delta applied again, projection unchanged). Neither sl.latewarp nor the NGX DLL uses it; it is only something the game can ask for.

---

## Minimal call sequence for a direct-NGX D3D12 app

1. `NVSDK_NGX_D3D12_Init`, then `GetFeatureRequirements` for feature 15 (`FeatureSupported == 0` means supported).
2. Allocate parameters, set `Latewarp.Output.Width/Height`, `CreateFeature(cmdList, 15, params, &handle)`.
3. Per presented image, one evaluate with:
   - `Latewarp.HudlessColor`, `Depth` (shader-readable), `Output` (UAV), optionally `Latewarp.UIColorAlpha` and `Latewarp.NoWarpMask`.
   - `Latewarp.DepthInverted` (1 for reversed-Z), `Latewarp.IsRenderedFrame` = 0.
   - Camera by the four `float[16]` pointers, or by `Latewarp.MatrixBuffer` written as late as possible.
4. `EvaluateFeature`, then re-bind descriptor heaps and pipeline state.

## Differences from the community wrapper (xPoiler latewarp12.cpp)

| Wrapper | This runtime |
|---|---|
| A throwaway `IsRenderedFrame=1` evaluate before each warp | Unnecessary: there is no history, and the second call overwrites it |
| Passes `MotionVectors` and increments `Latewarp.FrameID` | Harmless: neither is read by any kernel |
| Passes `Latewarp.Backbuffer` | Switches to the delta blend, which needs a meaningful UIColorAlpha; omit for a plain warp |
| No `Latewarp.MatrixBuffer` | Works, but the camera is latched on the CPU at record time instead of at GPU execution |

## Not determined

- Required D3D12 resource states and the UAV-flag requirement (consumed inside the driver's `NvAPI_D3D12_LaunchCubinShader`).
- Behaviour when both `Latewarp.Backbuffer` and `Latewarp.UIColorAlpha` are null.
- Any minimum driver version.
- `LatewarpOptions` field names, the 4 bytes at +32, and where `predictiveRenderActive` lives.
- The runtime values of kernel params +376, +380 and +384 (read from the PTX side only; +380 = 0 is inferred).
