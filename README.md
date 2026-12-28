# reflex2warp

**NVIDIA Reflex 2 Frame Warp for DLSS games, as a ReShade add-on.**

English | [简体中文](README.zh-CN.md)

> [!WARNING]
> **Own presentation does not support the RTSS / MSI Afterburner on-screen display.** Close RivaTuner Statistics Server (RTSS) or exclude the game in RTSS and restart the game. While RTSS is loaded, the add-on uses **In the game's frames** and keeps your saved preference.

Reflex2Warp brings Frame Warp (NVIDIA's Latewarp runtime, the technology behind Reflex 2) to D3D12 games that use DLSS but never shipped with it. The add-on captures each game frame and can update the camera at your display's refresh rate. This can smooth out turning and movement even with the game capped at 30 fps, whether you play with a mouse, a gamepad or the keyboard. When the HUD can be told apart from the 3D image, the HUD stays in place while the world turns. It also works with DLSS Frame Generation, including Multi Frame Generation.

> [!IMPORTANT]
> **Experimental.** Testing so far covers **Monster Hunter Wilds: Ascendance Beta test**, **Onimusha: Way of the Sword**, **Vodka**, **Stellar Blade** and **Warhammer 40,000: Darktide**. The regular release of Monster Hunter Wilds remains untested. Please [report results from other games](https://github.com/JeanueOW/reflex2warp/issues).

> [!WARNING]
> **Single-player and offline games only.** The add-on hooks the game's NVIDIA libraries (NGX, Streamline, NvAPI). In online games with anti-cheat this can get your account banned.

## Features

- **Own presentation.** A click-through overlay updates the view independently of the game. By default it follows the display. You can also choose how often to submit a warp.
- **Works with DLSS Frame Generation.** Each generated picture gets a camera interpolated between the two game frames. The add-on uses the game's UI mask or HUD-less picture to keep the HUD in place. Tested with multipliers from 2x to 6x. In games whose menu only switches Frame Generation on, you can choose the multiplier here.
- **Mouse, gamepad and keyboard.** Between game frames the view follows the game's own camera, both rotation and position ("warp for movement"), so stick turns, walking and running are smoothed too.
- **Latency reduction slider.** Adjust how far the camera advances when Frame Generation is off.
- **HUD protection.** Reflex2Warp uses the game's HUD-less image when available, or copies the frame just before the HUD is drawn. It can pause the warp for large menus.
- **Automatic calibration.** When the game supplies camera matrices, the add-on can measure mouse sensitivity and read the field of view. It can also estimate the third-person pivot from scene depth.

## Requirements

- Windows 10 or 11 with an NVIDIA GeForce RTX GPU and a recent driver.
- [ReShade](https://reshade.me) 6.x **with full add-on support**, latest version (Reflex2Warp uses ReShade API 20).
- A D3D12 game with **DLSS Super Resolution on**, running in **borderless** or windowed mode. DLSS Frame Generation can stay on.
- `nvngx_latewarp.dll`, NVIDIA's Frame Warp runtime. **It is not included.** It ships with games that support Reflex 2 Frame Warp, such as THE FINALS; [Warp Lab's README](https://github.com/chasmlol/reflex2-warp-lab#1-get-the-reflex-2-files-from-the-finals) shows how to download just NVIDIA's files from your own Steam account. Tested with version 310.7.0.

The add-on prefers camera and projection matrices from Streamline or DLSS. In compatible Unreal Engine 4 games it can also read the rendered view from the game's shaders. If no camera is available, set the field of view and calibrate the mouse with F9. With Frame Generation off, DLSS depth can still help protect the character, and own presentation can estimate turns from background motion.

## Installation

**Upgrading from v0.7.1 or earlier?** Close the game and replace both `reflex2warp.addon64` and `reflex2warp_input.exe`. The mouse helper changed in v0.7.2. Keep your `Reflex2Warp.ini`.

1. Install ReShade **with full add-on support** for the game's executable and choose DirectX 12.
2. Download the latest `reflex2warp-v*.zip` from [Releases](https://github.com/JeanueOW/reflex2warp/releases) and extract `reflex2warp.addon64` and `reflex2warp_input.exe` next to the game's executable (where ReShade's `dxgi.dll` is).
3. Copy `nvngx_latewarp.dll` into the folder that holds the game's `nvngx_dlss.dll`, then **restart the game**. NGX looks for feature DLLs only when the game starts.
   - Not sure which folder? Start the game once with DLSS on and open the ReShade menu → **Add-ons** → **Reflex2Warp**: the *DLSS folder* line shows it.
   - Unreal Engine games usually keep it somewhere like `Engine\Plugins\...\DLSS\Binaries\ThirdParty\Win64`.
4. In the game, turn DLSS on and use borderless window mode. Frame Generation can stay on.

## Usage

| Key | Action |
|---|---|
| **F8** | Turn Frame Warp on or off |
| **F9** | Calibrate the sensitivity: press, turn exactly 360 degrees, press again (switches the sensitivity to manual) |
| **F10** | Write what the game does to screen-sized textures over the next two frames (draws, compute, barriers, copies, clears) to `ReShade.log`, to see how its HUD is drawn |
| **Home** | ReShade menu → **Add-ons** → **Reflex2Warp**: settings and status |

- **Turn the camera with the mouse a few times** after you enter the game. With camera data, Reflex2Warp measures the sensitivity, saves it and reuses it on the next launch. Check *Sensitivity* under *Status*. If it says *fallback value*, calibrate with F9.
- **Playing in third person?** Leave **Reduce character ghosting** on to protect the character during camera turns. To smooth walking, running and strafing as well, enable **Smooth background motion as you move** under **Third-person games**. These switches work independently.
- **Using DLSS Frame Generation?** We recommend **In the game's frames** for lower input latency. It felt more responsive in testing with **Monster Hunter Wilds: Ascendance Beta test**. The hint below **Presentation** turns from yellow to green when you select it. The add-on never switches modes automatically.
- **With Frame Generation**, both modes use automatic timing and hide **Latency reduction**. Leave **Use Reflex markers** on for mouse turns. The add-on limits large corrections to reduce exposed edges. A quick turn can still outrun the visible scene, particularly at a low game frame rate.
- **Latency reduction** (without Frame Generation):
  - **Own presentation** samples the latest mouse position even at 0% when the game supplies a matching Streamline camera and the camera follows the mouse. Leave **Use Reflex markers** and **Between frames, follow the game's camera** on. A higher setting allows more correction on fast turns and can expose more of the screen edges. Stick turns and movement follow the game's camera.
  - **In the game's frames**: 0 % turns each frame towards newer input by one game frame at most (up to 16.7 ms) and keeps the exposed edge within about 7 % of the screen's width. Games with several frames of latency would otherwise turn a fast pan by many degrees per frame, expose a wide strip of the older image and show near objects twice. Higher values follow the input further; 100 % follows it all the way, limited only by *Largest correction*.
- **Menus.** While a mouse cursor is visible, Reflex2Warp pauses and hides the overlay. For other menus, it checks *Largest HUD share of the screen* (default 40%). With Frame Generation off, a previously reliable HUD source can trigger a pause above this limit. With Frame Generation on, the game's own UI alpha mask must exceed the limit for three consecutive game frames to trigger a menu pause. Smaller menus and the image behind translucent panels can stay fixed together.
- **Frame Generation.** *Status* shows the game's frame rate and the rate including generated pictures. **Own presentation** also shows Warp submissions per second. The multiplier can come from a DLSS-G report matched to the game camera or from an estimate based on observed presents. With a fixed multiplier, aim for a game frame rate × multiplier that matches the refresh rate, for example 40 fps × 6 at 240 Hz (see [Limitations](#limitations)).
- While the ReShade menu is open its cursor is visible, so Reflex2Warp pauses and hides the overlay. **Advanced → Debug → Test turn** adds a fixed turn to every frame, even with the menu open, to check the warp and the HUD handling.
- The main panel includes presentation, latency, third-person settings and status. Settings are saved in `Reflex2Warp.ini` next to the add-on.

### Settings

| Setting | What it does |
|---|---|
| **Presentation** | **Own presentation** (default) updates the view at the display's refresh rate or a manual submission rate. **In the game's frames** warps each picture in place at most once, at the rate the game and Frame Generation supply pictures. |
| **Latency reduction** | Applies when Frame Generation is off. In Own presentation, matched mouse turns use the latest input at 0%. Higher settings allow larger corrections. In the game's frames, 0% follows newer input for up to one game frame and 100% aims at the newest input. |
| **Draw ahead** | **0.70** by default. Page Up / Page Down adjust by 0.10. Lower it if the view still springs back when you stop or turn round. |
| **Draw ahead vertically too** | Off by default. Turn it on if hands, weapon or edges flicker when you move the mouse up and down or in circles. |
| **Show pictures evenly** | On by default, for Frame Generation in the game's frames. Shows every picture the same time after the game hands it over, so the hand-overs are even. It refuses DLSS-G's flip-metering change only while the add-on warps in the game's frames, so DLSS-G hands its pictures over one by one instead of all at once and each follows newer mouse input. |
| **Third-person games → Reduce character ghosting** | On by default. Uses game depth and a third-person pivot to keep the character steady during turns and movement. A manual first-person weapon mask takes precedence. |
| **Third-person games → Smooth background motion as you move** | Off by default. Enable this to smooth the scenery while walking, running or strafing in third person. With it off, Frame Warp only follows camera turns in third person. |
| **Frame Generation → Multiplier** | **Game's setting** by default. Choose 2x to 6x: how many pictures you see for each one the game draws. For games with Streamline whose menu only switches Frame Generation on. It changes at once, up to what the card and NVIDIA's `nvngx_dlssg.dll` allow; multipliers above 2x need an RTX 50 card. If the game runs with an older file and NVIDIA has already downloaded a newer one to this PC, choosing more puts the newer one into the game's Streamline folder. That counts from the game's next start, and the game's own file stays there as `nvngx_dlssg.old.dll` (later backups are `nvngx_dlssg.old2.dll`, `nvngx_dlssg.old3.dll`, and so on). To undo this, set **Multiplier** back to **Game's setting**, delete the newer `nvngx_dlssg.dll` and restore `nvngx_dlssg.old.dll` in its place. Every extra picture takes graphics card time and slows the game itself, so pick the lowest multiplier that fills the screen's refresh rate. |
| Advanced → Presentation → Warp submissions per second | 0 follows the display (default). Set 1–500 to request a manual rate in own presentation. On a 240 Hz display you can try 360 or 480. Higher rates use more GPU time. |
| … Tell the NVIDIA driver the presenter runs outside the game's frames | Marks the presenter queue as out of band so Reflex can distinguish its work from the game's frames. |
| … NVIDIA low-latency queue for the presenter | On by default. Calls NVIDIA's low-latency queue hint (`NvAPI_D3D12_SetCreateCommandQueueLowLatencyHint`, a reserved driver call made for DLSS Frame Generation queues) before the presenter's queue is created, so its GPU work gets in sooner when the game keeps the GPU busy. Changing it re-creates the queue. |
| … Frames queued ahead (FG) | With Frame Generation off, the presenter uses 1 and targets the next available refresh. With Frame Generation on, the default is 2 (1–3). Each step above 1 advances the target by one submission interval. |
| Advanced → Camera → Measure the sensitivity from the game's camera | On by default. Turn it off to type the sensitivity in, or calibrate it with F9 (which turns this off). |
| … Use UE4 view matrices when the game supplies no camera | Experimental, on by default in standard packaged Unreal game folders. Turn it off to compare with the mouse and motion fallback. |
| … Between frames, follow the game's camera | On by default in both modes. Uses the game's camera for gamepad turns and movement. With Frame Generation in the game's frames, only an XInput stick is followed; other controllers keep the camera followed as before. Turn this off to follow only mouse turns around the estimated orbit pivot. |
| … and its movement (warp for movement) | On by default. Enables movement in first person. In third person, also enable **Smooth background motion as you move** on the main panel. Turning this off disables movement in both views. |
| … Field of view from the game | Uses the game's projection from Streamline, DLSS or a matched UE4 view. Otherwise the manual value applies (default 90° horizontal). |
| … Largest correction | Maximum angle per picture. With Frame Generation, field of view and available depth can lower this limit. |
| … Use the game's depth / Third-person pivot | **Auto (camera or scene depth)** estimates the orbit distance and, with matching Streamline cameras and depth, the shoulder offset. Without camera matrices, the distance is relative and can change with the projection. In Unreal Engine games a manual pivot distance is in metres; values saved in centimetres should be divided by 100. |
| … Use Reflex markers for the frame's mouse position | Estimates the input used by the game from Reflex markers. In Own presentation or with Frame Generation, a matching Streamline camera provides a fallback mouse sample if the marker is missing. |
| Advanced → HUD and weapon → Keep the HUD in place | Enables HUD separation. Leave both *HUD-less picture from Streamline or DLSS-G* and *Copy the picture before the HUD is drawn* on to detect UI draws before frame interpolation. |
| … HUD colour difference / HUD border / Largest HUD share of the screen | Adjust the colour threshold, border width in pixels and maximum HUD area. Without Frame Generation, a large difference can pause warp for a menu if the source worked before. Otherwise the whole picture can move. With Frame Generation, the GPU checks each difference mask before use. |
| … Keep the first-person weapon in place | Marks near pixels (weapon, hands) as not warped, using the DLSS depth. Off by default; needs *Weapon depth* tuned per game. |
| … Pause while … | When Frame Warp pauses by itself: while a mouse cursor is visible, in frames without DLSS. |
| Advanced → Frame generation and artefacts → Warp with DLSS Frame Generation on | On by default. Interpolates the camera for generated pictures. Turn this off to pause Frame Warp while Frame Generation runs. |
| … Clean warp (experimental) | **Auto** (default) tries to reduce dotted edges on small turns when the target view is already in the input history. **Prefer for small turns** can also freeze a live or predicted view, which can increase input latency. **Off** always uses the matrix buffer. |
| … Edge blur | Off by default (`EdgeBlur=0`). Zero preserves Latewarp’s native edge transition. Positive values up to 2 soften exposed edges along the direction of the turn, avoiding detected HUD and protected foreground pixels. |
| … First-person near exclusion | Default 0.75 (0 off): metres in Unreal Engine games, elsewhere game units (usually metres). First-person cameras only: what is nearer, such as hands and weapon, is not warped. With Frame Generation, DLSS motion vectors and depth from DLSS's own copy (no Streamline depth tag), the add-on tells a wall or lamp right in front of you from the weapon by its motion and warps it with the scene. If the far end of a long weapon still drags during turns, raise it. |
| Advanced → Debug → Show | Shows HUD coverage in magenta or the character or weapon mask in green. Close the ReShade menu to see the overlay. |

`Reflex2Warp.ini` also has `PresentMode` (1 own presentation, 0 in the game's frames), `PresentFpsCap` (0 follows the display, 1–500 in the panel), `PresentLowLatencyQueue`, `PresentQueuedFrames` (1–3), `LatencyReduction` (0–1), `DrawAheadVertical` (1/0), `ShowEvenly` (1/0, default 1), `FrameGenerationMultiplier` (2–6, 0 for the game's own), `FollowGameCamera`, `WarpMovement` (1/0), `WarpMovementThirdPerson` (1/0), `ProtectCharacter` (1/0, default 1), `FrameGenerationSupport` (1/0), `HudRepair` (1/0, default 1), `EdgeBlur` (0–2), `NearExclusion`, `SensitivityAuto`, `GameSmoothingOff` (1/0, Atomic Heart only), `ViewTrace` (1/0, default 0: writes the view of each picture to `Reflex2Warp_views0.csv` to `Reflex2Warp_views3.csv` in turn, once at least 500 pictures are written and Frame Generation stops) and `TraceKey` (default 121 = F10).

### Draw ahead

During a turn, the add-on estimates how fast the mouse moves and brakes from about the last 12 ms of reports. It predicts a fraction of the time from input to warp, minus the delay selected by Latency reduction. Drawing closer to the final view leaves less for the warp to correct and exposes less of the edges. Set the share to 0 to disable it.

The game's frames on their way to the screen cannot be taken back when your hand stops or turns round. The lead therefore never exceeds the distance in which your hand could stop, judged by its hardest recent braking, plus the small angle the warp can return. Fast swings lead by less than steady turns.

With Frame Generation in the game's own frames, the warp corrects each picture to where the mouse really was at the predicted moment. This keeps errors of the prediction from showing as uneven steps.

Some games smooth the mouse: each frame turns the camera only part of the way and leaves the rest for the next one. The add-on measures that share while you turn and corrects from where the camera really got to. Learning the share needs a Streamline camera with Reflex markers, and the correction is used only with Frame Generation or in Own presentation.

The game's own camera and aim run ahead because the add-on changes the relative mouse reports the game reads. When you stop, it returns exactly the extra counts. This works across engines using the add-on's in-process Raw Input path. Buffered Raw Input and the helper fallback are unsupported. Controllers are never predicted.

**Draw ahead vertically too** defaults to off because games discard movement past the highest and lowest angle they let you look at, and returning the extra counts there bounces the view. The add-on finds these limits when you reach them and stops leading at them from then on; the limits are learnt only with a Streamline camera and Reflex markers. Without vertical lead the warp alone has to follow you up and down. In fast circles that can need more than it may correct, which shows as flicker around hands and weapon.

### Reading Warp and camera status

**Warp** counts successful submissions per second. If opening ReShade pauses the overlay, **Last active Warp** keeps the last reading. **Distinct pictures used** counts new source pictures. **Refresh** shows the display rate. The GPU and Windows compositor can limit throughput or skip updates before scanout. Submitting 480 times per second to a 240 Hz display does not change the display rate or generate new animation frames.

**UE4 view matrices** means the add-on found a matching camera in the game's D3D12 view constants. It checks the projection, render size and temporal jitter when available, then pairs the pose with DLSS depth in either presentation mode. Streamline may still show *no current camera constants*. Check **UE4 view** under **Status** for the count of matched DLSS frames and reasons for misses. A custom shader layout, GPU-only constants or competing views can prevent a match. The detector targets UE4 perspective views with reversed depth.

With Frame Generation off, in **Own presentation** at 0% **Latency reduction**, every refresh of a UE4 picture aims along one timeline. DLSS timestamps can vary by a few milliseconds, so at 30 fps on a 240 Hz display a picture stays for 7, 8 or 9 refreshes. A picture's first refresh can therefore show a view slightly before its own camera. This avoids a repeated or doubled step when the next picture appears. Timestamps more than 4 ms (or a quarter of a frame) off a steady pace are used as measured.

**DLSS relative depth (no camera matrices)** means that the add-on found matching depth from DLSS Super Resolution without a camera pose. With Frame Generation off, use automatic pivot detection and **Reduce character ghosting** in either mode. **Last character mask  depth only** confirms a mask was used. A cut or a brief loss of depth can leave a picture unwarped.

In **Own presentation**, keep **Between frames, follow the game's camera** on and start with **Latency reduction** at **0%**. Under **DLSS background in the last active second**, compare the pictures sampled with those used for turn estimates. The add-on checks whether distant objects on both sides agree. Moving scenery and abrupt turns can still cause errors. This estimates rotation only. If the estimate is unavailable, or in **In the game's frames**, this fallback uses the mouse. Camera matrices take priority when available.

**Direct DLSS** appears when the add-on receives camera matrices directly from DLSS. It pairs the camera and depth from the same evaluation. Missing cameras and changes of shot can interrupt correction. Without depth, the add-on limits rotation and skips translation.

For an over-the-shoulder view, stand still and turn horizontally and vertically. **Status → Off-axis pivot** appears when several camera samples agree on a point away from the centre of the screen. The camera moves around this point as it turns, following the geometry of [Frame Warp v0.5.0](https://github.com/chasmlol/reflex2-framewarp-reshade/blob/v0.5.0/README.md#third-person-cameras). Reflex2Warp estimates the offset from the game's camera motion. If the samples disagree, it falls back to the usual orbit distance. To compare camera rotation alone, leave **Third-person pivot** on **Auto** and turn off both options under **Third-person games**.

With **Reduce character ghosting** and automatic pivot estimation enabled, the add-on can estimate the orbit distance from a central foreground silhouette over several frames when the camera position alone is inconclusive. **Status** shows **from scene depth** while this estimate is in use. If a few samples miss the subject, the add-on keeps the confirmed distance and rebuilds the mask from each new picture's depth. If the matching depth is missing altogether during this time, the picture stays unwarped to avoid pulling the subject along with the background. A camera cut resets the estimate.

Check the green mask under **Advanced → Debug → Show** to see which pixels are protected. Occlusion or a background at a similar depth can hide the subject, and nearby objects can be included. The `automatic foreground` entry in the ReShade log counts pictures with a mask, a held distance or missing depth, and reports interruptions in protection. A mask can still miss part of the subject.

With Frame Generation off and **Latency reduction** at **0%** in **Own presentation**, a third-person mask allows more horizontal correction during a measured or steady pan. Fast turns may expose more of the previous view at the sides of the screen.

For direct DLSS cameras without a UE4 view, **Own presentation** at **0%** with Frame Generation off starts each picture at its original view. **Turn changes** counts extra submissions where the estimated rotation at the centre of a distant image changed by at least 0.25 pixels. In **In the game's frames**, the count measures corrections of that size at submission. A late update may still refine them. **Peak turn** estimates the largest rotation in the last active second. These numbers measure camera motion only.

### Checking Clean warp

`CleanWarp` in `Reflex2Warp.ini` accepts 0 (Off), 1 (Auto) or 2 (Prefer for small turns). The default applies to existing settings files too.

Under **Status**, **Clean warp** shows how often the add-on used fixed cameras during the last active second. Hover over the reason below it for the full breakdown. **0% is normal** with **In the game's frames** and Frame Generation off in Auto. That combination keeps updating the view until the GPU runs the warp, within the frame's limit (see **Latency reduction**). In **Own presentation**, Auto also keeps updating the view when the next refresh is due or recent GPU waits exceed the time left.

Large turns, visible parallax or missing character protection during an orbit can also keep late updates active. Auto keeps the same matrix buffer path for direct DLSS cameras with depth to avoid a jump when the rendering path changes. If the runtime rejects fixed cameras, subsequent frames use the matrix buffer until the feature is recreated.

## How it works

In short:

1. Reflex2Warp hooks the game's NGX (`_nvngx.dll`) and creates Latewarp (NGX feature 15) inside the game's own NGX context, on the same D3D12 device. It never initialises NGX itself, which is why `nvngx_latewarp.dll` has to sit next to `nvngx_dlss.dll`.
2. At every game `Present` it captures the finished or HUD-less image, the HUD layer, the optional character or weapon mask, the depth and the camera from Streamline or DLSS. With DLSS Frame Generation, the pictures between two Reflex present markers form one group. Each generated picture gets a camera part of the way between the previous game frame and the current one.
3. A presenter thread with its own high-priority D3D12 queue runs Latewarp at the selected submission rate. It picks the newest finished frame or, with Frame Generation, each picture in turn. A click-through window uses a DXGI flip-discard HWND swap chain with the game’s colour space or an scRGB fallback. A high-resolution timer targets the game monitor’s refresh rate or the manual cap. The presenter uses sync interval zero and allows tearing when supported.
4. Without Frame Generation the presenter pairs each matching Streamline camera with its input timestamp and mouse counts. Before each submission, including repeats of a finished picture, it calculates the turn from that reference to the latest Raw Input counts. The camera history still supplies movement and stick turns. For a third-person turn the add-on separates the camera's orbit from travel and rebuilds the orbit around the character once.

When **Mouse input** shows `running (in-process Raw Input)`, a high-priority thread forwards mouse packets to the game window. Latewarp uses the newest arrivals. Camera references use counts from successful packet reads. Games without per-message mouse registration, buffered readers and failed takeovers fall back to `reflex2warp_input.exe` via shared memory.

**Status** shows **Source age** from the picture's input reference to its first target time. **Last active mouse sample** counts submissions using matched live mouse input and how often the turn changed on repeats by at least 0.25 pixels at the centre of a distant image. These counters cannot measure input-to-display latency. Without a matching camera, the presenter falls back to camera interpolation, direct DLSS or mouse history, depending on the data available.

With Frame Generation, the add-on estimates the camera of each generated picture between two real frames. When following a matching Streamline camera, it uses the real frame at the end of the group as the reference for mouse movement. It saves the counts and timestamp together, estimates how far the camera has already turned, then applies newer input. Reflex markers approximate when the game read the mouse. Some games (Unreal Engine 4) read it after the marker. The add-on tells from the camera and then uses the later counts. If a marker is missing, the add-on takes a sample when the camera arrives. Without a reliable pair, it can follow the game's measured turn. Mouse-only mode interpolates the reference counts.

**In the game's frames** compensates for pictures submitted closer together than their estimated display intervals. It samples input again just before the GPU runs an eligible mouse warp. If that update is unavailable, the submitted view remains valid. **Own presentation** samples just before submitting each refresh. In either mode, the warp and the edge fill use the same view.

The add-on limits correction by field of view, depth and *Largest correction*. Small mouse turns stay within that budget. On fast reversals, the net turn sets the direction and the distance travelled in both directions limits the correction. Fast pans can still lag behind the mouse when a larger turn would expose too much of the screen edge.

In `ReShade.log`, `FG mouse` counts updates at GPU arrival, how many changed the submitted angle, fallbacks to the submitted view and mouse refreshes in Own presentation. These counts cannot measure input-to-display latency.

To tell a mouse turn from a menu, Reflex2Warp compares the horizontal and vertical input histories separately with the camera's turns. It allows a short delay between the input and the response. Turning left and back to the starting point still counts as motion. On the Streamline path, automatic sensitivity uses matching samples and skips stretches with large reversals.

With Dynamic Multi Frame Generation, the number of pictures can change from one game frame to the next. When DLSS-G provides a generated picture index, count and camera transform, Reflex2Warp uses the count only if the transform identifies a unique recent Streamline camera and the present marker identifies the same frame. It keeps that count fixed for the group. Missing or ambiguous reports leave the marker-based estimate in use.

When the game tags no depth for Streamline, Reflex2Warp matches DLSS Super Resolution depth to each group using the game's present markers. If the GPU is still writing this group's depth, generated pictures can briefly reuse the previous group's depth and character mask. This requires consecutive frames, continuous camera motion and data no older than 100 ms. The original game picture never borrows that pair.

When a game provides depth, motion vectors or a HUD-less image only while tagging them in Streamline, the add-on saves available copies by frame number for the group. It skips correction when the game cameras are discontinuous or the depth needed for character protection has gone stale.

Some games send depth and HUD-less images without frame numbers. If those tags remain valid until presentation and immediately precede a numbered camera on the same thread and viewport, Reflex2Warp can match them to that camera. It reads them on the first picture of the matching group and uses its own copies for the rest. Explicit frame numbers take priority.

Both presentation modes use the game's per-pixel opacity when Streamline provides matching full-size UI and HUD-less images. This works with Frame Generation on or off. **HUD border** leaves these edges alone. Each generated picture may show a moving label at the old or new position. When consecutive renders are available, the add-on checks which position matches the visible lettering and selects one complete mask. Newly appearing translucent text over a high-contrast background can still show a fringe.

With Frame Generation, if Streamline supplies no HUD-less tag, the add-on can capture a full-size HUD-less scene and UI alpha directly from DLSS-G. **Status** shows *DLSS-G UI alpha* when this works. A short gap in this source can leave a picture unwarped to keep the HUD still.

In SDR, both presentation modes use the opacity of each DLSS-G UI pixel. The add-on measures the UI colour from the pictures with and without the HUD in the same DLSS-G call. This lets the scene move behind translucent panels without relying on the colour of a separate UI texture. Nearly opaque letters stay fixed, and **HUD border** does not expand this layer. If the picture with the HUD is unavailable or incompatible, the add-on estimates the colour from the current picture and the HUD-less scene. Fast motion can make this estimate less accurate. **HUD border** still applies to direct DLSS-G masks in HDR and to difference masks. DLSS-G receives a corrected HUD copy only in SDR and only for paired pictures, so faint UI no longer leaves dotted doubles in generated pictures (**Give Frame Generation a finer HUD mask**, `HudRepair`; turn it off if the HUD flickers). If what the game's UI mask leaves out covers more than a quarter of the screen, it is taken for an effect over the picture and left to the scene. UI parts that follow something in the world, such as item and objective markers, move with the scene instead of staying in place. A large panel, such as a popup, stays in place or moves as a whole.

In `ReShade.log`, `FG UI inputs:` counts SDR pictures that had a matching colour reference (`paired with backbuffer`) or used the opacity fallback (`alpha only`). If presentation stalls, look for `Latewarp NGX EvaluateFeature:` to identify calls that took at least 20 ms and the presentation mode in use. This measures CPU time spent in the call, including any wait for other add-ons.

Without native opacity data, the add-on can compare a briefly tagged HUD-less scene with a copy the game draws the UI over before interpolation. **Status** shows *paired before interpolation* when it identifies this sequence. Otherwise it can estimate the original picture from the timing of the group. Generated pictures share this difference mask and keep their own UI colours.

If the difference covers too much of the screen, a recent valid mask can bridge a missed update. New or moving UI may briefly lag behind. In **Own presentation**, if both masks fail or a normally available HUD source briefly drops out, the presenter shows the current picture without moving it on repeat refreshes. Background motion can briefly look less smooth. Games that supply no HUD-less scene can still warp the whole picture.

**In the game's frames** updates the back buffer directly. Without Frame Generation, the Streamline path follows mouse input or the game's camera for stick turns, by one game frame (up to 16.7 ms) past the frame's own input at 0 % **Latency reduction**, and further at higher values. Direct DLSS camera timestamps come from rendering. The add-on follows the measured turn for up to 16 ms from the picture's timestamp and uses matching mouse input to refine the prediction. A generated picture stays as drawn when the game cameras around it are uncertain.

Both modes can supply a matrix buffer to Latewarp. **Clean warp** instead supplies both cameras when recording a small correction. It requires a turn below 1.9° and low estimated parallax, including eye movement around a third-person character. These are add-on heuristics based on synthetic tests with Latewarp 310.7.0. The runtime chooses how to render each warp. Other versions may behave differently.

The details are in the commented source: [src/warp.cpp](src/warp.cpp) (capture, presenter and camera targets), [src/hud_capture.cpp](src/hud_capture.cpp) (how the HUD-less image is found), [src/hooks.cpp](src/hooks.cpp) (NGX, Streamline and Reflex hooks) and [src/overlay.cpp](src/overlay.cpp) (the presentation window).

## Limitations

- Both modes correct the **camera**. Objects and animations still update at the rate the game and Frame Generation supply pictures. The edges of near objects can show filled-in gaps while you move.
- **Reduce character ghosting** estimates the silhouette from the orbit distance and depth. Turn the camera a few times for the automatic pivot estimate. With matching Streamline motion vectors the add-on estimates a separate outline for each generated picture, including when the camera orbits a stationary character. Camera cuts and missing vectors fall back to depth. Nearby objects may also be held in place, and fine hair or obscured details may be missed. Protection does not generate new animation frames.
- Gamepad turns and movement depend on the camera poses the game supplies. The add-on can extrapolate by at most one game frame (up to 50 ms). It does not read the sticks directly. With Frame Generation in the game's own frames, motion that comes from neither the mouse nor an XInput stick (cutscenes, falls, walking with the mouse at rest) stays as Frame Generation drew it, so that it moves evenly. Other controllers keep the camera followed as before.
- At the default submission rate with DLSS Frame Generation, the overlay shows each of its pictures for whole refreshes. When the game's frame rate × the multiplier is below the refresh rate, pictures stay on screen for one or two refreshes in turn (30 fps × 6 = 180 pictures a second at 240 Hz), so animation, such as a third-person character, looks less even than with Frame Generation alone on a variable-refresh display. Cap the game so that the product matches the refresh rate (40 fps × 6 at 240 Hz), or set the display to that refresh rate.
- D3D12 only, and DLSS must be on.
- Own presentation draws in a window on top of the game, so it may not work in exclusive fullscreen. Use borderless window mode.
- At full GPU load the presenter competes with the game for GPU time. The *late frames* percentage can rise and motion can stutter. Try leaving the GPU some headroom with a game frame-rate cap. With Frame Generation on, you can also try setting *Frames queued ahead (FG)* to 3. The presenter runs Latewarp once per submission. Multiply *takes* on the *presenter GPU work* line by submissions per second to estimate its GPU time per second.
- HUD detection is not perfect: in some games the HUD turns with the image, or the image behind translucent panels does not. Check with **Advanced → Debug → Show**, or press F10 and read the log.
- The weapon mask is a simple depth threshold that needs tuning per game.

## Tested games

| Game | Notes |
|---|---|
| Monster Hunter Wilds: Ascendance Beta test | RE Engine. The HUD-less picture is copied just before the game draws its HUD. Borderless window, `nvngx_latewarp.dll` 310.7.0. Tested with DLSS Frame Generation off and on (2x up to 6x). Not tested in the regular release of Monster Hunter Wilds. |
| Onimusha: Way of the Sword | RE Engine, with REFramework installed: REFramework lists the game's DLLs in its `_storage_` copies, and since v0.4.1 Reflex2Warp finds its mouse helper and settings next to its real file. The HUD-less picture is copied just before the game draws its HUD. HDR output (RenoDX) works, `nvngx_latewarp.dll` 310.7.0. |
| Vodka | Tested both presentation modes with DLSS Frame Generation off and on, including 6x Multi Frame Generation. |
| Stellar Blade | The UE4 camera was detected even when Streamline supplied no camera constants. Check **Status** for **UE4 view matrices**. With the DLSS 5 add-on and Frame Generation both active, watch for HUD colour shifts during turns and stutter in **Own presentation**. |
| Warhammer 40,000: Darktide | With DLSS Frame Generation off, Frame Warp smoothed gamepad turns. Keep **Advanced → Camera → Between frames, follow the game's camera** enabled. The v0.7.3 fix for skipped warps with Frame Generation on still needs in-game confirmation. |
| Atomic Heart | Unreal Engine 4, first person. **Auto** under **Third-person pivot** keeps the pivot on the camera in this game, because walking looked like a third-person orbit to the estimate. Hands and weapon are held by **First-person near exclusion**. The game smooths the mouse even with the engine's `bEnableMouseSmoothing=False`. The add-on also sets the game's own `ah.Input.EnableMouseSmoothing=0` in `%LOCALAPPDATA%\AtomicHeart\Saved\Config\WindowsNoEditor\Engine.ini` and `bEnableMouseSmoothing=False` in two sections of `Input.ini` in the same folder, which counts from the next start. `GameSmoothingOff=0` leaves the game's files alone. Its menu has no multiplier, and as installed it makes 2x only: choose more under **Frame Generation → Multiplier**. Played with 2x Frame Generation at 4K. |

Tried it in another game? Please [open an issue](https://github.com/JeanueOW/reflex2warp/issues) with the results, even if it did not work.

## Troubleshooting

| The panel shows | Meaning |
|---|---|
| `creating Frame Warp failed: 0xBAD00004 feature not found` | NGX cannot find `nvngx_latewarp.dll`. Put it in the folder shown on the *DLSS folder* line and restart the game. |
| `waiting for the game's first DLSS frame` | DLSS has not run yet. Make sure DLSS is on; *NGX hooked* should say yes. |
| `DLSS Frame Generation is on: Frame Warp pauses` | *Warp with DLSS Frame Generation on* is off under **Advanced → Frame generation and artefacts**. Turn it on, or turn Frame Generation off. |
| `DLSS Frame Generation: waiting for stable frame markers` | Frame Generation is on, but its presents cannot be grouped by the game's Reflex markers yet. This usually settles within a few seconds; if it stays, please open an issue with the `frame generation:` lines from `ReShade.log`. |
| `Last second` and `Last active second` | In the game's frames, the panel reports the share of pictures warped and the share with HUD separation. **Status** shows how many groups matched the camera. Check `FG timing:` and `FG UI inputs:` in `ReShade.log` for skipped pictures and missing UI data. |
| `Frames warped` | Both modes count each picture submitted with a valid warp view once, including generated pictures. Repeated refreshes do not add to the total. The count survives pauses and mode switches. If the panel pauses capture, close it, turn the camera, then reopen it to compare. With Frame Generation, check `FG depth:` and `FG timing:` in `ReShade.log` if the count stays flat. |
| `HUD: waiting for a mask` | **Own presentation** is keeping the current picture still while HUD data is missing. If this persists, check that both HUD sources are enabled under **Advanced → HUD and weapon** and look for `FG HUD:` in `ReShade.log`. |
| `mouse helper ... is not running` | **Mouse input** under **Status** shows the launch error or exit code; search `ReShade.log` for `mouse helper` to see which folders were searched. Keep `reflex2warp_input.exe` next to the add-on, and check that security software did not block it. With REFramework (RE Engine games), Windows lists the game's DLLs in its `_storage_` copies; Reflex2Warp looks next to the add-on's real file, so keep both files in the game's folder. Once the status says `running (Raw Input)`, *Motion events* should rise as you move the mouse. If it says `exited (code 0x…)`, please open an issue with the `mouse helper` lines from `ReShade.log`. |
| `finding the native command list behind ReShade's proxy failed` | Wrong ReShade version. Install the latest ReShade with full add-on support. |
| `RTSS is not supported with Own presentation` | **Own presentation does not support the RTSS / MSI Afterburner on-screen display.** Close RivaTuner Statistics Server (RTSS) or exclude the game in RTSS and restart the game. While RTSS is loaded, the add-on uses **In the game's frames** and keeps your saved preference. |
| `Own presentation: not shown (...)` | The reason is in the parentheses. Messages like `the overlay cannot present the ... colour space` mean the overlay could not be created; switch *Presentation* to *In the game's frames* meanwhile. |
| *Distinct pictures used* is yellow | The overlay picks up fewer pictures than expected. Compare it with the lower of the source picture rate (including Frame Generation) and the Warp submission rate. If it stays far below that, please include *Status* and the `own presentation:` lines from `ReShade.log` in an issue. |
| `last warp followed the mouse` while using a gamepad | Check that **Between frames, follow the game's camera** is enabled and that the mouse is still. Check `camera:` in the `capture:` lines of the log for a matching Streamline camera. |

More is in `ReShade.log` in the game folder: search for `Reflex2Warp:`. Overlay creation, the Streamline tags the game sends, the HUD source and the F10 traces are all logged there.

When you report a problem, please include the game, your GPU, driver and ReShade versions, the panel's *Status* section and the `Reflex2Warp:` lines from `ReShade.log`.

## Building from source

You need Visual Studio 2022 or its Build Tools with **Desktop development with C++** and **C++ CMake tools for Windows**, plus Git.

```bat
git clone https://github.com/JeanueOW/reflex2warp.git
cd reflex2warp
build.bat
```

The first build fetches MinHook and the NGX SDK headers (from NVIDIA's public Streamline repository) into `deps\`. The add-on and the mouse helper land in `bin\`; `build.bat <folder>` puts them in another folder, such as the game's. `build.bat --check` also builds and runs the developer checks in `tools\` (they need a D3D12 GPU).

| Folder | Contents |
|---|---|
| `src/` | The add-on |
| `input_helper/` | `reflex2warp_input.exe`, the Raw Input mouse helper |
| `third_party/` | ReShade add-on API and Dear ImGui headers |
| `tools/` | Developer checks: `check_shaders.cpp` compiles the add-on's shaders and creates its root signatures and pipeline states on the local GPU; `check_frame_generation.cpp` checks how Frame Generation's presents are grouped and the order the presenter shows them in; `check_composite.cpp` runs the capture and composition passes on synthetic D3D12 textures |

## Credits

- [MFG Unlock 1.13.0](https://github.com/mavismmg/MFGAdaUnlock-RenoDx/releases/tag/1.13.0) by mavismmg for the ideas of checking mouse response per axis at different delays and matching DLSS-G picture counts to Streamline camera transforms.
- [tomk134](https://github.com/tomk134) for the public Reflex 2 Frame Warp notes on fixed camera matrices, mirrored borders and third-person orbit artefacts.
- [Warp Lab](https://github.com/chasmlol/reflex2-warp-lab) by chasmlol: the Latewarp integration and the findings on how the runtime works.
- [reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade) by chasmlol inspired the real-frame mouse reference, timing for grouped pictures, GPU-synchronised input update, HUD composition, first-person near mask and edge fill. Its mouse forwarding and HWND presentation also informed this implementation.
- [Reshade-Asynchronous-Reprojection](https://github.com/xPoiler/Reshade-Asynchronous-Reprojection) by xPoiler: the ideas for capturing a HUD-less image and presenting from an overlay (ideas only, no code).
- [ReShade](https://github.com/crosire/reshade) by crosire, [Dear ImGui](https://github.com/ocornut/imgui) and [MinHook](https://github.com/TsudaKageyu/minhook).

## License

[MIT](LICENSE). Third-party code keeps its own licence; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). No NVIDIA runtime files are included in this repository or its releases.

Reflex2Warp is not affiliated with or endorsed by NVIDIA or Capcom. NVIDIA, GeForce RTX, DLSS and Reflex are trademarks of NVIDIA Corporation.
