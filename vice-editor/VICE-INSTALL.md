# Vice Editor on Larp: install

Vice Editor is two parts:

- **Vice Recorder** (`ViceRecorder.dll`): records and plays back, inside the game. Larp loads it from its
  mods folder.
- **The editor** (Redemption Editor's editor core, `RedemptionEditorCore.dll`, and its ReShade add-on
  `RedemptionEditor.addon64`): the gallery, timeline and camera markers, drawn by ReShade.

## Files

| From the build | Goes to |
|---|---|
| `ViceRecorder.dll` | `Larp\mods\` |
| `RedemptionEditor.addon64`, `RedemptionEditorCore.dll` | `Larp\bin\` (beside `larp.exe`) |
| the `RedemptionEditor\` folder (fonts, FFmpeg DLLs) | `Larp\bin\RedemptionEditor\` |

## ReShade

1. Download ReShade **with full add-on support**, version 6.6.2 or newer (reshade.me).
2. Run its installer on `Larp\bin\larp.exe`, API **DirectX 10/11/12**. It writes `dxgi.dll` into `Larp\bin`.
3. If Menyoo is installed it is `dxgi.dll` already: before step 2, the installer would replace it. Instead, after step 2
   rename ReShade's `dxgi.dll` to `dxgi_chain.dll` and put Menyoo's `dxgi.dll` back (Menyoo loads
   `dxgi_chain.dll` itself). Without Menyoo, leave ReShade's `dxgi.dll` as it is.
4. In game, ReShade's overlay (Home) lists **Vice Editor** under Add-ons.

## Use

**F6** shows the Vice Editor panel (ReShade draws it; it needs no Menyoo):

- **Clips:** record, save the last minute, open a clip, play, In / Out points.
- **World:** time of day and weather, on the live game or the clip.
- **Lens / depth of field:** focus on the car in view (or a set distance), f-stop, blur strength,
  bokeh shape (circle, hexagon, octagon, anamorphic oval).
- **Export:** format (9:16, 16:9, 4:5, 1:1, 2.39:1, full), frame rate, samples per frame and shutter
  angle (motion blur), then *Export video*. The MP4 goes to `Videos\Vice Editor`. Each frame is
  rendered once per sample, so an export takes a while: 10 s at 30 fps with 16 samples is about
  10 minutes. If the video shows smears or doubled frames, raise *Settle frames*.

- The replay buffer keeps the last 60 seconds. **Shift+F4** saves them as a clip; **F4** starts a
  recording and **F4** again saves it. Clips go to `Documents\Vice Editor\Clips`.
- **F1** opens the editor (its gallery, then the timeline of the clip you open).
- In playback the world is held still and everything recorded that is still around moves as it did.
  Vehicles and objects replay well; people move but are not animated yet.
- Free camera (editor: Free Camera or Edit Camera): **W A S D** move, **Q / E** down / up, **arrows**
  look, **Shift** faster, **R / F** zoom.

## Not there yet

- The editor's own export dialog (F1): use the panel's Export (F6) instead.
- Lights you place yourself.
- Animated people, sounds and effects in playback.
- Projects (several clips on one timeline), clip compression, environment overrides.
- Entities that are gone (despawned) by the time you play a clip do not appear in it.
