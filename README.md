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
- 📐 **Perspective helpers**: 1, 2 and 3 point, fisheye, isometric, grid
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
4. In the Brick's settings, make sure **USB Mode** is set to **Data Mode** and
   plug in the tablet. In Dock or Host Mode the Brick takes too little from
   the charger and the battery runs down while you draw.
5. Start **MangaDraw** from the Brick's Apps menu.

The [project page](https://brainlessboy.github.io/BrickMangaka/#install) has
the same steps in more detail. To update, copy a newer `Mangaka` folder over
the old one; your books are kept elsewhere on the card.

## Build it yourself

The whole app is one C file, `src/main.c`. It is compiled on your computer
for the Brick's processor (cross-compiled); nothing is built on the Brick
itself.

### What you need

| What | Why | How to get it |
|---|---|---|
| [Zig](https://ziglang.org/download/) | It is the compiler. Zig can build C for the Brick (64-bit ARM Linux) from any computer, so no separate toolchain is needed. | macOS: `brew install zig`. Linux: your package manager, or the download page. |
| `git` | To fetch the source. | Usually already there. |
| `zip` | Only for `package.sh`. | Usually already there. |
| `sshpass` | Only for `deploy.sh`. | macOS: `brew install sshpass`. Linux: your package manager. |

The scripts are developed and used on macOS with Zig 0.17. They are plain
shell scripts, so Linux should work the same way; on Windows, run them
inside WSL. Neither of those two has been tried.

You do **not** need SDL or any other library installed. Everything the build
links against comes with the repository:

| Folder | What is in it |
|---|---|
| `src/main.c` | The app. |
| `vendor/SDL2`, `vendor/SDL2_ttf` | The header files of SDL2 and SDL2_ttf. |
| `vendor/devicelib` | Copies of the Brick's own SDL2 and SDL2_ttf libraries. The app is linked against these and uses the ones on the Brick when it runs. |
| `vendor/stb` | Two single-header libraries that are compiled into the app (font outlines, image writing). |
| `app/` | What goes next to the program on the Brick: start script, menu entry, icon, fonts with their licences, certificates. |

### 1. Get the source

```sh
git clone https://github.com/brainlessboy/BrickMangaka.git
cd BrickMangaka
```

### 2. Compile

```sh
./build.sh
```

This runs one command:

```sh
zig cc -target aarch64-linux-gnu.2.33 -O2 -Wall -Wextra \
    -Ivendor/SDL2/include -Ivendor/SDL2_ttf \
    src/main.c -o build/mangadraw \
    -Lvendor/devicelib -lSDL2 -lSDL2_ttf -lm \
    -Wl,--allow-shlib-undefined
```

- `-target aarch64-linux-gnu.2.33` builds for 64-bit ARM Linux with glibc
  2.33, which is what the Brick's stock firmware has.
- `-I…` and `-L…` point at the headers and device libraries in `vendor/`.
- `--allow-shlib-undefined` lets the link pass although the device
  libraries need other libraries that only exist on the Brick.

The result is the program `build/mangadraw`. It only runs on the Brick, not
on your computer.

### 3. Put it on the Brick

Pick one of the two.

**As a folder to copy by hand** (the same thing the download gives you):

```sh
./package.sh
```

It compiles, gathers the program and the files from `app/` in a folder
called `Mangaka`, and packs that as `build/Mangaka.zip`. Install it as
described under [Install](#install).

**Straight over Wi-Fi**, which is quicker when you change the code often:

1. On the Brick, connect to Wi-Fi, switch on **Enable SSH** in the settings
   and note the Brick's IP address from its Wi-Fi settings.
2. If the app is running on the Brick, quit it first.
3. Run:

```sh
./deploy.sh <device-ip>
```

It compiles, then copies the `Mangaka` folder into `/mnt/SDCARD/Apps` on the
Brick over SSH. The script logs in as `root` with the password `tina`; that
is the stock firmware's standard login, not something specific to this
project.

### 4. Start it

Start **MangaDraw** from the Brick's Apps menu. What the program prints goes
to `log.txt` in the `Mangaka` folder on the card, which is the first place
to look if it does not start.

### Where things live on the Brick

| Path | What |
|---|---|
| `/mnt/SDCARD/Apps/Mangaka/` | The app: program, fonts, start script. Replaced by every install. |
| `/mnt/SDCARD/MangaDraw/` | Your books and pages. Never touched by an install. |
