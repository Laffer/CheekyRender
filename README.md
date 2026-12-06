# CheekyRender (Laffer fork)

This is a fork of [ClarkCheekyKent/CheekyRender](https://github.com/ClarkCheekyKent/CheekyRender),
the OpenXR VR mod for Forza Horizon 6.

**Based on CheekyRender v0.2.3** (upstream commit
[`acc4ece`](https://github.com/ClarkCheekyKent/CheekyRender/commit/acc4ece), 2026-12-05).

Everything about the base mod (render
modes, launcher, setup, profiles, licensing) is documented in the
[upstream README](https://github.com/ClarkCheekyKent/CheekyRender#readme).

This page only lists what the fork adds or changes. Each change is a separate
commit, so any of them can be cherry-picked on its own.

## In-headset VR mod menu

A settings panel shown inside the headset, so you don't have to take the
headset off to tune things.

- Open or close it with the key left of **1** (`` ` `` / `~` on US layouts, `§` on
  Nordic, `^` on German). **Esc** also closes it. FH6 never sees the key.
- Use the mouse on the panel: click tabs, toggles and options, drag sliders,
  or use the wheel and the +/- buttons for fine steps. Mouse clicks don't reach
  the game while the menu is open.
- The mouse works at any Windows display scaling (tested at 100% and 150%).
- Changes apply live through the running launcher and are saved like
  changes made in the launcher.
- Forza-style pink and orange theme, plus a **Recenter** button.

Tabs:

| Tab | Settings |
| --- | --- |
| Rendering | VR mode (one row per mode, switch directly at runtime), DLSS-FG multiplier, Sync FPS, Frame buffering |
| View camera | Seat position X/Y/Z, FOV, VR scale, chase cam FOV, road bounce, body and impact motion, IPD offset, convergence |
| HUD | Floating HUD on/off, size, height, distance |
| Flat screen | Size, distance |
| Color tuning | All color-processing controls (exposure, contrast, saturation, filmic curve, ...) |
| Foveation | VRS mode and foveation region |
| Vehicle LOD | LOD override, distance scale, highest LOD for non-focus cars, high-detail car capacity |

Code: `src/openxr/vr_mod_menu.hpp`, hooked into `src/openxr/openxr_quad_compositor.cpp`.

## Mouse cursor on the VR menu screen

When FH6 shows its own mouse cursor (pause menu, map, settings), the OpenXR host
now draws it on the flat menu screen in the headset. Before this you couldn't see
where you were pointing. Code: `GameCursorTracker` in
`openxr_quad_compositor.cpp` and `ApplyMenuCursor` in `xrfb_quad.hlsl`.

## Steam version: daytime shadow "jumping" fixed

On the Steam build of FH6 (6.498.592.0), shadows flickered or jumped during the
day in **AFR v2** (full and half rate) and **AFR v3 DLSS-FG**. Mono and plain AFR were
not affected.

Cause: these modes use the per-eye shadow history, which needs two
descriptor tables in game memory. On Steam those tables are at different
offsets than on the build the address map was made from, so the per-eye
history rejected every frame and never turned on.

Fix: the stride table (`{0,32,32,32,32,32,8}`) is now found by its contents near the
signature-located address, and the starts table is taken 112 bytes before it (the same
layout as the reference build). Builds where the original offsets are valid are
unchanged.

The game log (`fh6-<pid>.log`) now writes a `Shadow history diag (5 s)` line
counting why the per-eye shadow history skipped frames, if it did. It also logs
`Native shadow per-eye history SELECTED` once it is working. A future game update
that breaks this should therefore be easy to diagnose.

## Smaller changes

- **Build:** `scripts/build.ps1` also accepts Visual Studio 2026 (VS 18) with the
  matching CMake generator, not only VS 2022.
- **Vehicle LOD log:** the "controls not found" message during loading is now
  shown sparsely and says it is normal until the open world loads. LOD itself
  works on Steam.

## Building

Same as upstream: run `.\build.ps1` and start `build\Release\CheekyRender.exe`.
For the AFR v3 DLSS-FG mode, the NVIDIA DLSS SDK must be unpacked in
`build\_deps\dlss-sdk` (see the upstream README for the exact SDK commit).
Without it, that mode shows a black screen and the log says `ngx-unavailable`.

## Credits

All of the VR mod itself is the work of ClarkCheekyKent. This fork only adds the
changes listed above. See `LICENSE` and `NOTICE.md`.
