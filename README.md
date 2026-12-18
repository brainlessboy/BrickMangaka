# BrickMangaka

**A manga studio that fits in your pocket.** BrickMangaka turns a Trimui Brick
Pro handheld and a small Wacom tablet into a drawing desk for comics: A4
pages, ink, screen tones, panels, speech bubbles, sound words, speed lines
and perspective helpers. Finished pages leave the device as vector PDFs,
straight into your Google Drive.

Everything you draw is stored as vectors, not pixels. Zoom in until a
0.1 mm line fills the screen and it is still sharp; print it at any size and
it stays sharp too.

> On the device the app appears in the Apps menu as **MangaDraw**. That is
> the same thing; the name on the tin is just older than the name of the
> project.

---

## Contents

1. [What you need](#what-you-need)
2. [Five-minute tour](#five-minute-tour)
3. [The library: books and pages](#the-library-books-and-pages)
4. [Drawing](#drawing)
5. [Colours and tones](#colours-and-tones)
6. [Lasso fill and select](#lasso-fill-and-select)
7. [Layers](#layers)
8. [Panels](#panels)
9. [Bubbles](#bubbles)
10. [Text and sound words](#text-and-sound-words)
11. [Effects](#effects)
12. [Perspective helpers](#perspective-helpers)
13. [Export to PDF and Google Drive](#export-to-pdf-and-google-drive)
14. [Install](#install)
15. [Where things are stored](#where-things-are-stored)
16. [Troubleshooting](#troubleshooting)
17. [For developers](#for-developers)
18. [Licence](#licence)
19. [Credits](#credits)

---

## What you need

| Thing | Notes |
| --- | --- |
| **Trimui Brick Pro** | Stock firmware. 1024 × 768 screen. |
| **Wacom One S pen tablet** (CTC4110WL) | Plugged into the USB-C port. Other Wacom tablets that Linux recognises may work but are untried. |
| **SD card** | The app and all drawings live on it. |
| **Wi-Fi** | Only for sending PDFs to Google Drive. Drawing works without it. |
| **A computer** | Only for installing. See [Install](#install). |

---

## Five-minute tour

1. Plug the tablet into the Brick and start **MangaDraw** from the Apps menu.
2. You are in the **library**. Press **A** to make a book, **A** again to
   open it, and **A** once more to add and open the first page.
3. **Draw.** The pen is pressure sensitive. The left stick pans, the right
   stick zooms.
4. Press **L1** for the eraser, **L1** again for the pen.
5. Press the **first glowing button** at the top of the Brick for colours and
   tones, the **second** for layers.
6. Press **B** to go back to the book. Nothing needs saving; it already is.
7. In the book, press **R1** to turn the selected page into a PDF.

That is the whole loop. The rest of this document is detail.

---

## The library: books and pages

Your work is organised as **books**, and books contain **pages**.

### Library (list of books)

Each book is a row showing its title, its page count and thumbnails of its
first pages.

| Button | Action |
| --- | --- |
| D-pad up / down | Choose a book |
| A | Open the book, or make a new one on the last row |
| Y | Edit the title |
| X, then X again | Delete the book |
| R1 | Export the whole book as one PDF |
| MENU | Quit |

### Inside a book (grid of pages)

| Button | Action |
| --- | --- |
| D-pad | Choose a page |
| A | Open the page, or add a new one on the "+" tile |
| Y | Pick the page up; move it with the D-pad; A or Y puts it down |
| X, then X again | Delete the page |
| R1 | Export this page as a PDF |
| B | Back to the library |

Deleting always asks for a second press of X. Any other button cancels.

### Typing

Titles, layer names and bubble text are typed on an on-screen keyboard: move
with the D-pad and press A, or simply tap the keys with the pen. **B**
deletes a letter, **Y** is done.

---

## Drawing

A page is a sheet of A4 (210 × 297 mm). All sizes in the app are real
millimetres on that sheet.

### Controls

| Control | Action |
| --- | --- |
| Pen | Draw |
| Left stick | Pan |
| Right stick up / down | Zoom, centred on the pen cursor when it is visible |
| Left stick press | Show the whole page. Tap anywhere with the pen to jump back in at that spot |
| D-pad up / down | Pen size |
| D-pad left / right | Opacity |
| L1 | Pen / eraser |
| L2 | Variant of the current tool (see below) |
| R1 | Undo |
| R2 | Redo |
| X | Lasso fill on / off |
| Y | Select and transform on / off |
| First top button | Colours and tones |
| Second top button | Layers |
| B | Back to the book |
| MENU | Quit (everything is saved) |

### The top bar

Five small boxes at the top of the screen tell you where you are: the
current **tool**, the **pen size** in mm, the **opacity** in percent, the
**colour or tone**, and the name of the **layer** you are drawing on.

### The cursor

A circle the size of your pen tip, with cross-hairs reaching to the edges of
the screen. What you see is what the line will be.

### Pen

- **Sizes:** 0.1, 0.3, 0.5, 0.7, 1, 2, 5, 10 and 20 mm.
- **Opacity:** 10, 25, 50, 75 or 100 %. Separate see-through strokes build
  up where they overlap.
- **L2 switches the pen's character:**
  - *Pressure pen:* the line swells and thins with how hard you press.
  - *Fineliner:* always the full width, like a technical pen.

### Eraser

- **L2 switches the eraser's character**, the same way it does for the pen:
  - *Rubbing:* takes ink away where you rub, pressure sensitive, like
    painting with paper. It only touches the layer you are on.
  - *Whole strokes:* every line or filled shape the eraser touches
    disappears completely. It is truly removed from the page, not painted
    over. The icon shows a wavy line crossed out.
- The eraser is a small circle of fixed size on the screen. For a finer
  eraser, zoom in.

### Zoom

You can zoom in until the thinnest pen (0.1 mm) is six pixels wide. Because
the page is vectors, drawing stays fast no matter how many lines are on it.

### Undo and redo

**R1** takes back the last thing you did, as often as you like. **R2** puts
drawn strokes back.

---

## Colours and tones

The **first top button** opens the chooser. Tap a swatch with the pen, or
move with the D-pad and press A.

- **32 colours** in four rows.
- **16 tones** below them. A tone is what the pen draws *with* instead of
  solid ink:

| Tone | Looks like |
| --- | --- |
| Dots | Classic screen tone in several densities |
| Fading dots | Dots that thin out towards the top or the bottom of the shape |
| Crossed lines | Hatching |
| Line patches | *Kakeami*, the patchwork hatching of manga backgrounds |
| Rope | Twisted lines |
| Sparkles | For the shiny moments |
| Bubbles | Scattered rings |
| Splatter | Ink flicked from a brush |

Tones combine with any colour and with the lasso fill, so "fill this jacket
with 30 % dots" is two button presses and one loop of the pen.

---

## Lasso fill and select

### Lasso fill (X)

Draw the outline of a shape; when the pen comes back to the starting point,
the shape fills with the current colour, opacity and tone.

- **Dragging** the pen draws freehand.
- **Lifting** the pen and putting it down elsewhere adds a straight edge.
- Mix both freely: straight-edged polygons, freehand blobs, or a bit of each.
- **R1** removes the last piece of an outline in progress.

### Select and transform (Y)

Draw a loop around some strokes. A frame appears around them.

| Control | Action |
| --- | --- |
| Drag inside / corners / sides | Move, scale, rotate |
| L2 | Switch between scaling and free distortion of the corners |
| A | Apply |
| B | Cancel |

---

## Layers

The **second top button** opens the layers menu. A page is a stack of
layers; the top of the list is the top of the stack.

There are two families:

- **Ink layers** are what you draw on. Up to six per page.
- **Object layers** each hold one object that you shape with handles instead
  of drawing: **panels**, a **bubble**, a **text**, an **effect** or a
  **helper**. Up to 48 layers of all kinds together.

| Button | Action |
| --- | --- |
| D-pad up / down | Choose a layer |
| A | Work on that layer |
| Y | Name it (capital letters) |
| L1 | Show / hide |
| R1 / R2 | Move it up / down in the stack |
| X, then X again | Delete it |
| D-pad right | Go to the buttons on the right: add a layer, or change the object's settings |
| B | Close |

Everything in the menu can also be tapped with the pen.

### Working with an object

When an object layer is active, the pen stops drawing and moves handles
instead:

- **Blue squares** are corners: drag to resize.
- **Blue round knobs** are special points: a bubble's tail, the centre of an
  effect, a vanishing point.
- **Orange knobs** belong to text: where it sits and how far it is turned.
- **Drag the object itself** to move it.
- **R1** undoes the last change.

A hidden layer is not drawn, not exported, and cannot be edited.

---

## Panels

Panels are made the way you would mask a sheet with tape. Every strip of
**masking tape** covers the drawing beneath it in page colour; whatever
stays uncovered is your panels, and they get a black border.

A new panels layer starts with tape along the four edges of the page, which
gives you the margin.

- **Drag the pen across the page** to lay a new strip. Nearly level or
  upright strips snap exactly level or upright.
- **Tap a strip** to choose it; drag its ends or its body to move it.
- **D-pad up / down** changes the tape width in millimetres.

Settings: OUTLINE (0.3 to 2 mm), LINE STYLE (solid, double, none), tape
WIDTH, REMOVE THIS TAPE, and START AGAIN.

New ink and effect layers slip in *under* the panels layer, so the tape cuts
them off cleanly at the borders.

---

## Bubbles

One bubble per layer.

| Setting | Choices |
| --- | --- |
| SHAPE | Round, box, shout (spiky), cloud |
| COLOURS | White with black line, black with white line, black with black line |
| LINE | 0.3 to 1.2 mm |
| LINE STYLE | Solid, or dashed for a whisper |
| TAIL | Pointed, or a trail of small bubbles for a thought |
| TEXT SIZE | 2 to 28 mm |
| EDIT TEXT | Opens the keyboard (or press A on the page) |
| FONT | Bubble Sans (for talking) or Bangers (for shouting), each regular, bold or italic |

Handles: corners for the size, a round knob for the tip of the tail, another
for how wide the tail is where it leaves the bubble, and the orange pair for
the text's position and angle inside. The text wraps to the bubble and can
have several lines.

In the text editor, **L1 / R1** change the size and **X** the style.

---

## Text and sound words

A text layer is lettering without a bubble: captions, titles, and the
*DOOM*s and *WHAM*s.

| Setting | Choices |
| --- | --- |
| TEXT SIZE | 2 to 28 mm |
| FILL | Opens the chooser: any colour, any tone |
| OUTLINE | Opens the chooser: any colour, any tone |
| OUTLINE WIDTH | None, or 0.2 to 3 mm |
| EDIT TEXT | Opens the keyboard |
| FONT | Bubble Sans (for talking) or Bangers (for shouting), each regular, bold or italic |

The frame sits around the letters and turns with them. Drag the corners to
set the width at which lines break, the orange knob to turn the text, and
anywhere inside to move it.

The letters are vector outlines, so toned fills and fat outlines stay crisp
and quick at any zoom.

---

## Effects

| Kind | What it is |
| --- | --- |
| FOCUS LINES | Lines from the edge of the box towards a centre, leaving the middle open |
| SPEED LINES | Parallel streaks in the direction of the knob |
| BURST | A spiky flash around the knob |

Settings: KIND, LINES (40 to 220), WIDTH, OPEN MIDDLE, COLOUR (black or
white). The box limits the effect; the round knob is its centre or its
direction.

---

## Perspective helpers

A **helper** layer draws construction lines to work along.

| Kind | What it draws |
| --- | --- |
| ONE POINT | Lines to one vanishing point, and the horizon through it |
| TWO POINT | Two vanishing points; the horizon runs through both |
| THREE POINT | A third point above or below |
| SPHERIC | The curved lines of a fisheye view |
| GRID | Squares of 2, 5, 10, 20 or 40 mm |

- The **round knobs are the vanishing points.** Drag them anywhere, also
  outside the box or off the page. The lines always spread evenly over the
  box.
- Settings: KIND, LINES (8 to 64), WIDTH, COLOUR (each vanishing point its
  own colour, all blue, or all black).

> **Helpers are ordinary objects and will be in your PDF.** Hide the layer
> (L1 in the layers menu) before exporting if you do not want them there.

---

## Export to PDF and Google Drive

**R1** in a book exports the selected page. **R1** in the library exports
the whole selected book as one PDF with a page per page.

The PDF is a true vector file: lines are lines, tones are repeating
patterns, text is outlines. It prints sharp at any size.

### Without Google Drive

The PDF is written to `MangaDraw/export/` on the SD card, named after the
book (`My_book.pdf`, or `My_book_p03.pdf` for a single page).

### With Google Drive

The first time you press R1, the Brick shows a **QR code** and a short
**code**:

1. Scan the QR code with your phone (or open `google.com/device`).
2. Type the code shown on the Brick.
3. Choose your Google account and allow access.

The Brick notices by itself and says "Connected". Press **R1** again. From
now on every export goes to a folder called **MangaDraw** in your Google
Drive. Once it has arrived, the copy on the SD card is deleted; a newer
export replaces an older one of the same name.

Good to know:

- The app can only see files **it uploaded itself**. It cannot read the rest
  of your Drive.
- If the upload fails (no Wi-Fi, say), the PDF stays in `export/` and the
  bottom line tells you.
- **B** on the sign-in screen means "not now"; exports then stay on the SD
  card until the app is restarted.
- To disconnect, delete `gdrive_token.txt` from the app folder, or remove the
  app under "third-party access" in your Google account.

Setting this up needs two extra files next to the app; see
[Google Drive setup](#google-drive-setup).

---

## Install

There is no ready-made download yet; the app is built from this repository.
You need a Mac or Linux computer with:

- [Zig](https://ziglang.org) (used as the cross compiler)
- `sshpass`
- the Brick on the same Wi-Fi, with SSH switched on in its settings

Then:

```sh
./build.sh                 # builds build/mangadraw for the device
./deploy.sh <device-ip>    # builds, then copies the app to the SD card
```

The app lands in `/mnt/SDCARD/Apps/MangaDraw` and shows up in the Brick's
**Apps** menu as MangaDraw.

### Installing by hand

If you would rather not use SSH, build with `./build.sh`, then make a folder
`Apps/MangaDraw` on the SD card and copy into it:

- `build/mangadraw`
- everything in `app/` (`config.json`, `launch.sh`, `icon.png`, the
  fonts and their licences, `cacert.pem`)

### Updating

Run `./deploy.sh` again. Your drawings are in a different folder and are not
touched. If the app is running, quit it first (MENU).

### Google Drive setup

Sending to Google Drive needs two files in the app folder on the SD card.
`deploy.sh` does not copy them, so put them there once by hand:

| File | What it is |
| --- | --- |
| `cacert.pem` | The list of trusted certificates, from `app/` in this repository |
| `gdrive_client.txt` | The app's identity at Google: the client ID on the first line, the client secret on the second |

The identity comes from a Google Cloud project with the **Google Drive API**
enabled and an OAuth client of type **"TVs and Limited Input devices"**,
using the scope `drive.file`. While that project is in "Testing", only the
accounts listed as test users can sign in, and a sign-in lasts seven days.

Without `gdrive_client.txt` the app never mentions Google and simply saves
PDFs to the SD card.

---

## Where things are stored

On the SD card:

```
Apps/MangaDraw/            the app
    mangadraw              the program
    launch.sh, config.json, icon.png
    BubbleSans.otf         the lettering fonts (and their licences)
    Bangers.ttf
    cacert.pem             for secure connections
    gdrive_client.txt      the app's identity at Google (optional)
    gdrive_token.txt       your sign-in, written by the app
    log.txt                what the app did last time

MangaDraw/                 your work
    book_0001/
        title.txt
        page_0001.mdp      one file per page
    export/                PDFs that were not sent to Google Drive
```

To back up your work, copy the `MangaDraw` folder. To move it to another
Brick, copy it there.

Pages are saved continuously while you draw. There is no save button because
there is nothing left to save.

---

## Troubleshooting

| Problem | Try this |
| --- | --- |
| The pen does nothing | Check the cable. The app looks for the tablet once a second, so it can be plugged in at any time; `log.txt` has a line starting with `pen:` when it was found. |
| The pen does not draw, but handles appear | An object layer is active. Open the layers menu and choose an ink layer. |
| Nothing can be drawn at all | The active layer is hidden. Show it with L1 in the layers menu. |
| R1 does not show the Google screen | `gdrive_client.txt` is missing from the app folder, or you pressed B ("not now") earlier; restart the app. |
| "Access blocked" on the phone | The Google project is in "Testing" and your account is not on its list of test users. |
| "Not sent, is the Wi-Fi on?" | The PDF is safe in `MangaDraw/export/`. Fix the Wi-Fi and press R1 again. |
| Helper lines in the PDF | Hide the helper layer before exporting. |
| Something else | Look at `Apps/MangaDraw/log.txt`. |

---

## For developers

The whole app is one C file, `src/main.c`, on SDL2.

```
src/main.c        the app
app/              launcher files, fonts and certificates copied to the device
vendor/SDL2*      SDL2 and SDL2_ttf headers
vendor/devicelib  the device's own SDL2 libraries, to link against
vendor/stb        stb_truetype (lettering) and stb_image_write (PDF compression)
build.sh          cross-compiles for the device with zig cc
deploy.sh         builds and copies to the SD card over SSH
```

### How it works, briefly

- **Strokes** are lists of points with pressure. A page file is a log of
  them; drawing appends, undo cuts the end off.
- **Rendering** turns strokes and objects into simple shapes (tapered lines
  and filled outlines) and paints them per layer. Panning and zooming reuse
  the picture on screen while a fresh one is made in the background.
- **Tones** are computed per pixel from the position on the page, so they
  never shimmer or shift when you zoom.
- **Text** is laid out and drawn from the font's own outlines.
- **PDF export** builds each page at a very high virtual zoom and writes the
  shapes out as PDF drawing commands: layers as transparency groups, eraser
  strokes as masks, tones as tiling patterns.
- **Google Drive** uses the OAuth "device" sign-in and plain HTTPS requests
  through the `curl` that comes with the device.

### Running on a Mac

For development the app also builds and runs on macOS with Homebrew's SDL2:

```sh
cc -O2 -I/opt/homebrew/include/SDL2 src/main.c -o mangadraw_mac \
   -L/opt/homebrew/lib -lSDL2 -lSDL2_ttf -lm
MANGADRAW_DATA=./data ./mangadraw_mac
```

`MANGADRAW_DATA` says where books are kept. The keyboard stands in for the
buttons (arrows, Return = A, Backspace = B, X, E = L1, F = L2, C and G = the
top buttons, Esc = quit). The pen is only read on the device, so the Mac
build is for looking at pages and menus, not for drawing.

### Device facts

Trimui Brick Pro, Allwinner A133P (four Cortex-A53 cores), 1 GB RAM,
1024 × 768, Linux 4.9, glibc 2.33, SDL2 2.30.8. The build targets exactly
that: `zig cc -target aarch64-linux-gnu.2.33`.

---

## Licence

BrickMangaka is released under the [MIT License](LICENSE): use it, change it,
share it, sell what you make with it. The parts it builds on keep their own
licences, listed below.

---

## Credits

- [SDL2](https://libsdl.org) and SDL2_ttf (zlib licence)
- [stb](https://github.com/nothings/stb) by Sean Barrett (public domain)
- Certificate list from the [curl project](https://curl.se/docs/caextract.html) (Mozilla's, MPL 2.0)
- Lettering fonts: [Bangers](https://github.com/googlefonts/bangers) by the Bangers Project Authors (SIL Open Font License 1.1), and [Bubble Sans](https://github.com/abayemes/bubblesans) by the Bubble Sans Project Authors (SIL Open Font License 1.1)
