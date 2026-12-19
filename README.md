<p align="center">
  <img src="docs/header.png" alt="A pen tablet, a pen and a Trimui Brick Pro side by side" width="100%">
</p>

<h3 align="center"><em>"A full manga comic production in your pocket."</em></h3>

---

## What it can do

- 🖋 **Ink** with a pressure pen or a fineliner, in any size, colour and opacity
- 🌫 **Screen tones**: dots, fades, hatching, sparkles, splatter
- 🧽 **Erase** by rubbing, or by taking out whole strokes
- 🪄 **Lasso** to fill shapes, and to move, scale, rotate and distort
- 🗂 **Layers** for ink and for objects
- ▦ **Panels** laid out like masking tape
- 💬 **Speech bubbles** in every mood, with lettering
- 🔊 **Sound words** with tone fills and outlines
- ⚡ **Effects**: focus lines, speed lines, bursts
- 📐 **Perspective helpers**: 1, 2 and 3 point, fisheye, grid
- 📚 **Books and pages** that save themselves
- 📤 **Vector PDF export**, sent straight to your Google Drive
- 🔍 **All vector**: sharp at every zoom and every print size

## Install

You need a **Trimui Brick Pro** (stock firmware) with an SD card, a
**Wacom One S** pen tablet, and a USB-C cable to any computer.

1. Download [Mangaka.zip](https://github.com/brainlessboy/BrickMangaka/releases/latest/download/Mangaka.zip)
   and unpack it. Out comes one folder, `Mangaka`.
2. On the Brick, start **Apps → USB Storage** and connect it to the computer.
   The SD card shows up as a drive.
3. Copy the `Mangaka` folder into `Apps` on that drive, then eject the drive.
4. In the Brick's settings, set **USB Mode** to **Dock Mode** and plug in the tablet.
5. Start **MangaDraw** from the Brick's Apps menu.

The [project page](https://brainlessboy.github.io/BrickMangaka/#install) has
the same steps in more detail. To update, copy a newer `Mangaka` folder over
the old one; your books are kept elsewhere on the card.

To build it yourself you need [Zig](https://ziglang.org): `./package.sh`
makes `build/Mangaka.zip`, and `./deploy.sh <device-ip>` builds and copies
straight to a Brick with SSH switched on.
