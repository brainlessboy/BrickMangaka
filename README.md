# BrickPaint

A vector-based manga drawing app for the Trimui Brick Pro handheld (stock
firmware), drawn on with a Wacom tablet plugged into the USB-C port.
On the device the app is still called "MangaDraw".

## What it does

- A4 pages, stored as vector strokes (points with pressure), not pixels
- Pen sizes 0.1 to 2 mm, pressure sensitive or fineliner
- Pressure-sensitive eraser
- Zoom and pan with the sticks, full-page overview
- Library of books and pages with previews; books can be titled
- Everything is saved automatically

## Controls (drawing)

| Control | Action |
| --- | --- |
| Left stick | Pan |
| Right stick up / down | Zoom (around the pen cursor when it is visible) |
| Left stick press | Full-page overview; press the pen on the page to jump there |
| D-pad up / down | Pen size |
| L1 | Pen / eraser |
| L2 | Pressure sensitive / fineliner |
| B | Back to the book |
| MENU | Quit |

## Build and install

Needs [Zig](https://ziglang.org) (used as the cross compiler) and `sshpass`.

    ./build.sh               # builds build/mangadraw for the device
    ./deploy.sh [device-ip]  # builds, then copies the app to the SD card over SSH

The app lands in `/mnt/SDCARD/Apps/MangaDraw` and is started from the Apps
menu. Drawings are stored in `/mnt/SDCARD/MangaDraw`.

## Layout

- `src/main.c`: the whole app
- `app/`: launcher files copied to the device
- `vendor/`: SDL2 and SDL2_ttf headers, and the device's own copies of those
  libraries to link against
