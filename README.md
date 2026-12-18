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

You need a **Trimui Brick Pro** (stock firmware), a **Wacom One S** pen tablet
on its USB-C port, and a computer with [Zig](https://ziglang.org) and
`sshpass`. Switch on SSH in the Brick's settings, then:

```sh
./deploy.sh <device-ip>
```

The app is built and copied to the SD card. Start it from the Brick's
**Apps** menu, where it is called **MangaDraw**.
