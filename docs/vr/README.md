# VR port notes

Target: `bio4.exe` 1.1.0 (Steam), sha256 `dd227815...bbd9e0`, x86, D3D9. Work happens on the `vr` branch; VR is off by default.

## Building

VR is left out of the build by default. To compile it in, get the submodules and turn on `BuildVR`. The `Enabled` setting in `dinput8.ini` then switches VR on or off when the game starts.

```
git submodule update --init
msbuild re4_tweaks.sln /p:Configuration=Release /p:BuildVR=true
```

For Visual Studio, set a `BuildVR=true` environment variable and restart it. The build also makes `openxr_loader.dll`.

## Decisions

| Decision | Evidence |
|---|---|
| Transport is D3D9Ex -> D3D11 shared textures, with `D3DPOOL_MANAGED` emulated by our device wrapper | `tools/xr_bridge_test`: 40/40 readbacks correct. 120 HD-sized DXT5 textures used 0 MB of address space, against 652 MB for the game's current path and 1153 MB for 9On12. Textures survived `Reset` |
| Stereo replays the recorded GX queue once per eye | See M0 results |
| Eye offset is applied to `GXSetProjection`'s recorded matrix | `GXSetProjection_Impl` copies all 16 values (depth terms are remapped), so `P * T(-eye)` works without touching any model matrix |

## Address registry (1.1.0, base 0x400000)

Shipped code finds these by signature; the addresses are for reference only.

| What | Address |
|---|---|
| `GX_RenderThread` | 0x955200 |
| Call replaced by our hook (frame begin 0x93A0B0) | 0x955471 |
| Queue being played, pointer | 0x11D1A38 |
| Queue layout | data 0x300000 bytes, then read offset, write offset, count |
| Command layout | function pointer, u16 size, arguments from +8 |
| `GXCopyDisp` command (composite, present, cleanup) | 0x953700 |
| `GXSetProjection` command | 0x953FC0 |
| Per-frame `GXCopyTex` set / counters | 0x10ECB89 / 0x10ECB8A, 0x10ECB8B |
| Copy clear colour / depth | 0xC7D870 / 0xC7D874 |
| `CameraMove` | 0x59F410 |
| `cObjWep::drawLaserSight` | 0x73EA60 |

## Test tools

- `tools/xr_bridge_test`: `build.bat`, then `classic`, `ex`, `on12`, `xrprobe` or `xr [seconds]`.
- `VRReplayTest` in the `[DEBUG]` section of `dinput8.ini`: 1 = queue statistics, 2 = replay unchanged and compare, 3 = replay from two eyes.

## M0 results (2026-12-22)

RTX 4070 Ti SUPER, HD Project, 1600x900.

- **Queue size:** up to about 1.4 MB of 3 MB in the village (up to ~63,000 commands per frame). Frames split across queues appear only while loading.
- **Projection:** one perspective projection per gameplay frame; everything else is orthographic.
- **Cost:** 60 fps held with every frame played twice, about 5 ms of render-thread CPU per pass. GPU cost at headset resolution is not measured yet.
- **Arguments:** no frame's recorded arguments changed during playback (checked by hash every 120 frames).
- **Unchanged replay:** identical when the picture is still. In motion it first differed by up to 84% of pixels, because `GXCopyTex` keeps 24 screen-copy slots across frames and the filters blend the previous image from them. With one set of slots per eye this fell to 0.03% or less (max delta 11 of 255). The source of that remainder is not identified.
- **Eye offset:** disparity is larger for near objects, as expected.
- **Address space:** about 1.8 GB free in the village on the plain D3D9 device.

Open:

- `xr` mode of the bridge test needs a connected headset. Without one the runtime refuses with `WirelessHmdNotConnected`.
- The gameplay HUD and the radio, manual and game-over screens draw with the perspective projection, so they shift with the eye offset. They need the panel path.
- Motion blur is applied in `GXCopyDisp`, outside the replayed part.

Test launch: `bio4.exe -load 1 -room r101`. `-room r101` alone starts a new game, with the intro and the manual.

## Running on D3D9Ex (2026-12-22)

Village, HD Project, both eyes drawn every frame.

| Device and size | Free address space | Speed |
|---|---|---|
| D3D9, 1600x900 | 1.8 GB | 60 fps |
| D3D9Ex, 2560x1440 | 2.4 GB | 60 fps |
| D3D9Ex, 3920x3920 (Steam Frame) | 2.2 GB | 56-57 fps, GPU about 72% busy, including the test's image readbacks |

`FixDisplayMode` replaces any resolution the monitor doesn't support, so the headset's size has to come from `RenderWidth`/`RenderHeight` in `[VR]`, not from the game's `config.ini`.

The bridge test passed on the Steam Frame: 1800 frames in 15 s, eye separation 64.8 mm, field of view about 110 x 110 degrees per eye.

## M1 progress: stereo path (2026-12-22)

How a frame reaches the headset:

1. `CameraMove` (game thread): `VRCamera` adds the predicted head pose to the game camera, widens the culling volume, and tags the projection matrix (element [3][0]) with the view's index. The game's own camera is put back before its next update.
2. Render thread: `StereoReplay` finds the tag. Tagged frames are played once per eye with that view. Untagged frames (cutscenes, menus, loading) are played once and go to a virtual screen.
3. `XRSession` thread: submits the newest finished images at the headset's rate.

- The game scales its 448-line screen by width only (`g_rateHeight`) and shows lines 56-392. In the headset every frame uses `height / 448`, because the screen filters break when the image is taller than 4:3. The game thread saves and restores this value around its shadow pass, so the saved copies have to be set as well (r206 was squashed to 3/4 height otherwise).
- Everything recorded after `GXDoPostProcess` is 2D and is moved onto a panel 2.5 m away, clipped to the visible lines. The panel stays put in the room and only follows once the player looks or steps well away from it: head-locked text (item pickups) caused dizziness. Exception: projections with a depth range of 10000 or more (fades, filters).
- `DBG_CINESCO_OFF` hides the letterbox bars.

Tested with the simulated headset (`VRReplayTest = 4`) at 3920x3920 in r101: gameplay, HUD, radio call, options menu. 55.9-57.5 fps with the options menu open over the world, including image readbacks. Then tested on the Steam Frame: depth, scale and head tracking are right in most rooms.

Known gaps: motion blur is not handled; world scale is 1000 units per metre, which looked right in the headset.

Speed on an RTX 4070 Ti SUPER in r101, in the headset: 46-50 images per second with 8x antialiasing, 60 with 4x.

OpenXR must not be started while the graphics device is being created: loading the runtime then can deadlock with the driver. `StereoReplay` starts it after 60 frames.

`CameraMove` doesn't run while the game is paused, so a hook on the main loop's `TaskScheduler` call applies the head pose in that case.

### Item pickups

`sceAtGetItem` (0x6BB720) copies the screen once, hides the world (`Flags_DISP`, `STA_SUSPEND`), loads a light environment for the item and draws the copy behind it. One flat copy can't work for two eyes and a moving head: showing it with the current head pose drags the room along with the head, and holding the old pose leaves cut-off edges and mismatched eyes. `VRCamera` keeps drawing the world instead:

- `Trans` and `Render` run with the display flags and lights from before the pickup. The game's logic keeps its own.
- The copy (`ItemExamine::Ot::drawBuffer`) only writes depth, so the item stays in front. The item's lights are put back at that point.
- `EspTrans` only draws the item's effects while `STA_ITEM_GET` is set, so it runs a second time for the others.
- `DPF_FILTER` is also read by the render thread, so it is changed once and not switched back and forth.

`STA_SUSPEND` is also set when enemies grab the player, so it must not be used to freeze the view.

### First person

Used while the player is in control, and for the animations that keep the game's camera near the character. Scopes, binoculars, mounted guns and scripted cameras go to the virtual screen, like cutscenes (`IsFirstPerson`). Ladders and other actions follow the `CinemaActions` setting, camera pans during play `CinemaPans`. A pan is recognised by the game using another camera than its usual one (`CamCtrl->m_pExtraCamera_250`), or a fixed camera while the controls are stopped. Cuts between the two fade in from black.

- `s_roomYaw` is the direction in the game's world that the player's room faces. The right stick turns it around the player's eyes. The body's direction never turns the view.
- Movement: the entries for standing, walking, running, turning, aiming and the knife in the player's state table (0xC1BCD0) are wrapped. The body eases towards the head's direction, the game is told to walk forward or back, and the resulting step is pointed where the stick points relative to the head. The game's collision checks run afterwards.
- Really walking more than 25 cm away from the character moves the character along.
- The quick turn is instant.
- When the player steps away, the body follows to within 4 cm. The view moves along only as far as the body really got, so walls don't drag it.
- While aiming, the head also raises and lowers the gun: the arms' height (`s_aimHeight`, 0xC7A7D4) goes from -1 (61 degrees down) to 1 (71 degrees up). The stick adds to it. The game's sway has its own centre (`cPlWep::m_CenterX_28`), which has to move along.
- While aiming, head turns also turn the gun, and the stick turns the view once the gun is about 35 degrees to the side.
- After the virtual screen or a jump of more than 1.5 m, the view faces the way the character does.
- While walking and aiming the eyes are 1.65 m above the feet, not at the animated head, so there is no head bob. In other states the view eases to the head bone (part 4).
- The head bone and everything below it are shrunk into the chest (part 2) while `Trans` prepares the models. Including the neck tears the collar.
- Holding the right stick down recentres in `VRCamera`. Recentring with the headset's own button moves the session's space, and `VRCamera` follows it.
- `GLOBAL_WK::deltaTime_70` is in 1/30 s.
- With mouse and keyboard, the left stick fields of `JOY` hold the mouse's movement.
- `pCard` (0x1222304) exists while the load or save screen is open. That screen draws itself outside the normal 2D pass, so it needs the virtual screen.

### Screen effects

- `GX_VIConfigure_Impl` (0x976960) resets the scale of the game's 448 lines in every frame, while the game thread places its filters with it. That stretched the filters and showed characters several times over in cutscenes. `StereoReplay` puts the scale back right after the call.
- Heat haze and splashes show a copy of the screen, projected with `C_MTXLightPerspective` (0x973530) for a picture with 336 lines. It is corrected for 448 lines and for each eye's projection. The orthographic variants still assume 336 lines. How far haze shifts pixels (`GXSetIndTexMtx`) is a part of the whole image, so it is scaled down to the eye's wider view.

Checked with the simulated headset: walking and running in all directions (the steps match the stick to within a few degrees and the body follows the head to within 2), quick turn, stepping around, aiming up and down, a camera pan, heat haze in r111, the r206 cutscene, pause menu, load screen and back, scope camera and back. Not checked there: the fade, recentring with the headset's button, ladders, `CinemaActions`, `Esp18` haze, and whether splashes still show their outline. Only Leon has been tried.

Item pickups were confirmed comfortable in the headset.

Motion controllers (`MotionControllers`, off by default): `XRInput` reads them, `VRGamepad` adds them to the game's first XInput pad, and the right one's aim pose points the gun (`AimPlayer`). Shots still start at the character's gun, not at the hand. Checked only with a simulated hand; the input paths were accepted by SteamVR.
