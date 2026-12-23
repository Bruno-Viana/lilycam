<p align="center"><img src="docs/bubble.png" width="150" alt="lily cam bubble"></p>

<h1 align="center">lily cam</h1>

An ethereal 2000s-style camera app for the PS Vita, written in C with vita2d.
Pure colour grades, no overlays: hikari, yuki, yoru, hatsukoi, kioku, mizu, umi and ao.
The viewfinder and videos run at up to 60 fps in good light (the camera itself slows
down in the dark). Photos save instantly to the Vita Photos app, and video mode records
the filtered picture with sound.

See the [changelog](#changelog) for what's new.

## Try the looks

**[Open the live preview](https://bruno-viana.github.io/lilycam/)**: the same filter code as the app,
running in your browser. Use the sample photo or pick one of your own to see each look on it,
take photos and record short clips.

## On the Vita

<p align="center">
  <img src="docs/vita_home.png" width="49%" alt="lily cam bubble on the home screen">
  <img src="docs/vita_livearea.png" width="49%" alt="lily cam LiveArea">
</p>

## Controls

| Button | Action |
| --- | --- |
| R / ✕ | Shutter, silent (in video mode: start / stop recording) |
| L | Photo / video mode |
| → , ← | Next / previous look |
| ↑ / ↓ | Exposure |
| △ | Gallery (photos and videos) |
| □ | Grid (off / 3×3 / 4×4) |
| ○ | Flip camera |
| SELECT | Hide / show UI |
| START | Exit |

Touch: tap a thumbnail to pick a look, swipe sideways to change look, drag up/down
on the picture for exposure, and use the round buttons on the right for video mode,
gallery, flip, grid and night mode.

The look, grid and night mode you used last come back the next time you open it.

Hold the Vita upright to shoot vertical: the motion sensor turns photos and videos
so they're saved standing up, and a small arrow on screen marks which edge will be
the top.

## Gallery

△ opens a grid of everything lily cam has saved, newest first.

| Button | Action |
| --- | --- |
| D-pad, L / R | Move, page |
| ✕ | Open (in select mode: mark / unmark) |
| □ | Select mode: mark several |
| SELECT | Mark all / none (select mode) |
| △ | Delete the current item, or all marked ones (asks first) |
| ○ | Back to the camera (in select mode: cancel) |

Touch: tap to open, hold a picture to start selecting, drag to scroll, swipe
sideways in the viewer. Deleting removes lily cam's own copy; the copy exported to
the Photos app stays there.

## Video

Videos are recorded with the microphone through the Vita's hardware JPEG encoder (if
clips are silent, check that the Vita's own microphone mute is off). A clip keeps the
shape it was started in; turn the Vita to the other shape while recording and
that part is kept full size, lying on its side. The in-app player always fills the
screen, so hold the Vita the way it was held for the recording. They're saved as
MJPEG `.avi` files in `ux0:data/lilycam/videos/`. Open one in the gallery and press ✕
to play it with sound right on the Vita (✕ pause, ← → skip 5 s, L / R 15 s, drag the
bar to scrub, ○ back). On a PC they play in VLC, mpv or anything ffmpeg-based. The
Vita's own Videos app only accepts H.264 MP4, so it won't list them.
A recording stops on its own just under 2 GB.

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

## Changelog

### 1.40 (23 December 2026)

First update since 1.0.

**New**
- Video mode (L): records the filtered picture with sound, and plays it back full screen on the Vita
- New look: **ao**, the blue of 2000s console ads
- New gallery: photos and videos in one grid, with select and delete
- Vertical photos and videos: hold the Vita upright and they're saved standing up
- Your last look, grid and night mode are remembered

**Better**
- Photos save in the background, so the camera no longer freezes, and the shutter is silent
- Much faster picture processing: up to 60 fps in good light

**Fixed**
- The front camera is no longer upside down when held horizontally
- Two photos taken within the same second no longer overwrite each other

### 1.0 (4 December 2026)

First release: hikari, yuki, yoru, hatsukoi, kioku, mizu and umi.
