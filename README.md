<p align="center"><img src="docs/bubble.png" width="150" alt="lily cam bubble"></p>

<h1 align="center">lily cam</h1>

An ethereal 2000s-style camera app for the PS Vita, written in C with vita2d.
Pure colour grades, no overlays: hikari, yuki, yoru, hatsukoi, kioku, mizu and umi.
Photos go straight to the Vita Photos app.

## Try the looks

**[Open the live preview](https://bruno-viana.github.io/lilycam/)**: the same filter code as the app,
running in your browser. Use the sample photo or pick one of your own to see each look on it.

## On the Vita

<p align="center">
  <img src="docs/vita_home.png" width="49%" alt="lily cam bubble on the home screen">
  <img src="docs/vita_livearea.png" width="49%" alt="lily cam LiveArea">
</p>

## Controls

| Button | Action |
| --- | --- |
| R / ✕ | Shutter |
| L / → , ← | Next / previous look |
| ↑ / ↓ | Exposure |
| △ | Gallery |
| □ | Grid (off / 3×3 / 4×4) |
| ○ | Flip camera |
| SELECT | Hide / show UI |
| START | Exit |

Touch: tap a thumbnail to pick a look, swipe sideways to change look, drag up/down
on the picture for exposure, and use the round buttons on the right for gallery,
flip, grid and night mode.

## Building

Needs [VitaSDK](https://vitasdk.org) with `VITASDK` set:

```sh
mkdir build && cd build
cmake ..
make
```

This produces `lilycam.vpk`. `vita-pack-vpk` breaks on paths containing spaces,
so build from a path without them.

`tools/host_preview.c` compiles `src/filter.c` for the host so you can render the
looks onto ordinary PNGs before building for the device.

## Install

Grab `lilycam.vpk` from the Releases page and install it with VitaShell.

