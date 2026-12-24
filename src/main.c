/*
 * MangaDraw - step 1
 * A4 page, one pressure-sensitive pen, vector strokes.
 * Left stick pans, right stick zooms. Pen comes from a Wacom tablet (evdev).
 *
 * The drawing is stored as strokes (points in page millimetres + pressure).
 * The screen is only a rendering of that data, so zooming never loses quality.
 */
#ifndef __ANDROID__ /* on Android the program is started from Java, through SDL */
#define SDL_MAIN_HANDLED
#endif
#include <SDL.h>
#include <SDL_ttf.h>
#define STB_TRUETYPE_IMPLEMENTATION
#include "../vendor/stb/stb_truetype.h" /* reads the shapes of letters out of a font file */
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../vendor/stb/stb_image_write.h" /* only its packing (zlib) is used, for the PDF export */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "../vendor/stb/stb_image.h" /* reads the pictures that are brought in: PNG and JPEG */
#include <stdarg.h>
#include <ctype.h>
#include <stddef.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <time.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef __ANDROID__ /* what the program reports goes to Android's log */
#define printf(...) SDL_Log(__VA_ARGS__)
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <linux/input.h>
#include <sys/ioctl.h>
#endif

/* ---------- document ---------- */

/* the paper of the open book, mm; a book without a setting is A4 upright */
static float page_w_mm = 210.0f, page_h_mm = 297.0f;
#define PAGE_W_MM page_w_mm
#define PAGE_H_MM page_h_mm

#define PRESSURE_MIN 0.15f /* at the lightest touch a line is this fraction of its full width */

typedef struct {
    float x, y; /* page position in mm */
    float p;    /* pressure 0..1 */
} Pt;

typedef struct {
    Pt *pts;
    int n, cap;
    float minx, miny, maxx, maxy; /* bounding box in mm, including line width */
    float erase_r; /* 0 for an ink line; for an eraser line, its radius in mm at full pressure */
    float width;   /* ink line: its width in mm at full pressure */
    uint32_t color; /* ink line: 0xRRGGBB */
    float opacity;  /* ink line: 1 = solid, less lets what is underneath show through */
    int layer;      /* number of the layer of the page it is on */
    long file_off;  /* where its record starts in the page file (undo cuts the file there) */
    float tone_pitch;   /* ink line: 0 = solid ink; otherwise a halftone, dots this many mm apart ... */
    float tone_density; /* ... covering this share of the area (0..1) */
    int fill;           /* 1 = a filled shape: the points are its outline (lasso fill) */
    int grad;           /* a filled shape: 0 = of one colour; 1 = a blend along a line, 2 = a blend from a centre
                           outwards. It runs from colour and opacity, at gx0 gy0, to color2 and opacity2, at gx1 gy1 */
    float gx0, gy0, gx1, gy1; /* in mm on the page */
    uint32_t color2;
    float opacity2;
    int brush;          /* ink line: the brush it was drawn with (0 = the round pen) */
    float *clip;        /* cut-outs, or NULL: the stroke shows only where all of them allow it. One after the other,
                           each as: 1 if it shows outside the shape (0: inside), the number of its corners, then
                           their x and y in mm. Selecting with the lasso cuts strokes in this way */
    int clip_len;       /* how many numbers that is */
    int grp;            /* 0, or the number of the group it came in when a layer was merged down into this one: an
                           eraser line of a group rubs only what its own group, and the groups numbered above it,
                           had drawn before it; an eraser line of no group rubs everything */
} Stroke;
/* the brushes: the round pen, three flat nibs (held upright, level, and slanted like a calligraphy pen), a brush
   that leaves scattered dots, and a rake of five fine points */
enum { BR_ROUND, BR_UPRIGHT, BR_LEVEL, BR_SLANT, BR_DOTS, BR_RAKE, BR_RAKE_LEVEL, BR_RAKE_UPRIGHT, /* BR_RAKE is the slanted one */
       BR_PENCIL, /* a pencil: its line keeps its width; pressing harder makes it more opaque */
       BR_BLUR,   /* no ink of its own: it softens what its layer holds under it */
       BR_SMEAR,  /* nor has this one: it drags what lies under it along its way */
       BRUSHES };
/* The last two change what was drawn before them instead of adding ink: 1 softens, 2 drags along. Their lines are
   kept like any other; what each one does is worked out once and kept too (see Patch), and laid down in its place
   among the others whenever the picture is made. */
static int brush_mod(int b) { return b == BR_BLUR ? 1 : b == BR_SMEAR ? 2 : 0; }
/*
 * A brush of one's own making is not one of that list: it is its settings, packed into the same number (so every
 * line carries the brush it was drawn with, and stays as it is when the brush is changed or thrown away later):
 *   OB_TIP     0 a round tip, 1..4 a flat one, flatter and flatter      OB_ANGLE  how the tip is held, in steps of 15 degrees
 *   OB_POINTS  how many points side by side, less one                   OB_PSIZE  how thick each of several points is, 0..2
 *   OB_SCAT    0 a line; 1..3 scattered dots, more and more             OB_STRAY  how far the dots stray, 0..2
 *   OB_PMIN    how thin the lightest touch is, see ob_pmin              OB_OPAC   pressing harder makes it more opaque
 *   OB_TIN, OB_TOUT  how long the line takes to swell at its start and to thin out at its end, 0..3
 */
#define OB_FLAG 0x40000000
#define OB_MASK 0x40ffffff
enum { OB_TIP, OB_ANGLE, OB_POINTS, OB_PSIZE, OB_SCAT, OB_STRAY, OB_PMIN, OB_OPAC, OB_TIN, OB_TOUT, OB_FIELDS };
static const unsigned char ob_shift[OB_FIELDS] = { 0, 3, 7, 10, 12, 14, 16, 19, 20, 22 }, ob_bits[OB_FIELDS] = { 3, 4, 3, 2, 2, 2, 3, 1, 2, 2 };
static const unsigned char ob_count[OB_FIELDS] = { 5, 12, 7, 3, 4, 3, 6, 2, 4, 4 }; /* how many values each can take */
static int brush_own(int b) { return b > 0 && (b & OB_FLAG) != 0; }
static int ob_get(int b, int f) { return (b >> ob_shift[f]) & ((1 << ob_bits[f]) - 1); }
static int ob_set(int b, int f, int v) { return (b & ~(((1 << ob_bits[f]) - 1) << ob_shift[f])) | (v << ob_shift[f]); }
static float ob_pmin(int b) { static const float m[8] = { 0.05f, 0.15f, 0.30f, 0.50f, 0.75f, 1.0f, 1.0f, 1.0f }; return m[ob_get(b, OB_PMIN)]; }
/* a number read from a file: a brush of one's own only if every setting is one there is */
static int ob_valid(uint32_t b)
{
    if (!(b & OB_FLAG) || (b & ~(uint32_t)OB_MASK)) return 0;
    for (int f = 0; f < OB_FIELDS; f++)
        if (ob_get((int)b, f) >= ob_count[f]) return 0;
    return 1;
}
#define OB_NEW (OB_FLAG | (1 << 16)) /* what a new one starts as: the round pen */
static int stroke_mod(const Stroke *s) { return (s->fill || s->erase_r > 0) ? 0 : brush_mod(s->brush); }
/* how far a softening line of radius R (pixels) averages: so many pixels to each side, three times over */
static int blur_r(float R) { int r = (int)(R * 0.5f + 0.5f); return r < 1 ? 1 : r; }
/* how long a dragging line carries what it picked up, in pixels: the stronger, the longer */
static float smear_len(float R, float strength) { return R * (0.2f + 1.0f * strength); }

static Stroke *strokes;
static int nstrokes, capstrokes;

/* half the width of a stroke (ink or eraser) at pressure p */
static float stroke_radius_mm(const Stroke *s, float p)
{
    float full = (s->erase_r > 0 && !s->fill) ? s->erase_r : 0.5f * s->width;
    float least = (s->erase_r <= 0 && !s->fill && brush_own(s->brush)) ? ob_pmin(s->brush) : PRESSURE_MIN;
    return full * (least + (1.0f - least) * p);
}

static void stroke_init(Stroke *s)
{
    memset(s, 0, sizeof(*s));
    s->width = 1.0f;
    s->opacity = 1.0f;
    s->minx = s->miny = 1e9f;
    s->maxx = s->maxy = -1e9f;
}

/* take a stroke out of the list; the last stroke moves into its place */
static void stroke_remove(int i)
{
    free(strokes[i].pts);
    free(strokes[i].clip);
    strokes[i] = strokes[--nstrokes];
}

static Stroke *stroke_begin(void)
{
    if (nstrokes == capstrokes) {
        capstrokes = capstrokes ? capstrokes * 2 : 256;
        strokes = realloc(strokes, (size_t)capstrokes * sizeof(Stroke));
        if (!strokes) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    Stroke *s = &strokes[nstrokes++];
    stroke_init(s);
    return s;
}

static void stroke_grow_bbox(Stroke *s, Pt pt)
{
    float r = stroke_mod(s) ? 0.5f * s->width : stroke_radius_mm(s, pt.p); /* (a softening or dragging line is as wide as it is set, however lightly it was drawn) */
    if (pt.x - r < s->minx) s->minx = pt.x - r;
    if (pt.y - r < s->miny) s->miny = pt.y - r;
    if (pt.x + r > s->maxx) s->maxx = pt.x + r;
    if (pt.y + r > s->maxy) s->maxy = pt.y + r;
}

static void stroke_add(Stroke *s, Pt pt)
{
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->pts = realloc(s->pts, (size_t)s->cap * sizeof(Pt));
        if (!s->pts) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    s->pts[s->n++] = pt;
    stroke_grow_bbox(s, pt);
}

static void strokes_clear(void)
{
    for (int i = 0; i < nstrokes; i++) { free(strokes[i].pts); free(strokes[i].clip); }
    nstrokes = 0;
}

/* are a stroke's cut-outs well formed? */
static int clip_ok(const float *c, int len)
{
    int i = 0;
    while (i + 2 <= len) {
        if (c[i] != 0 && c[i] != 1) return 0;
        if (!(c[i + 1] >= 3 && c[i + 1] <= 100000)) return 0;
        int n = (int)c[i + 1];
        if ((float)n != c[i + 1] || i + 2 + 2 * n > len) return 0;
        for (int k = 0; k < 2 * n; k++)
            if (!isfinite(c[i + 2 + k])) return 0;
        i += 2 + 2 * n;
    }
    return i == len;
}

/* does a stroke show at this spot of the page, as far as its cut-outs go? */
static int clip_has(const Stroke *s, float x, float y)
{
    for (int i = 0; i + 2 <= s->clip_len;) {
        int n = (int)s->clip[i + 1], in = 0;
        const float *q = s->clip + i + 2;
        for (int a = 0, b = n - 1; a < n; b = a++)
            if ((q[2 * a + 1] > y) != (q[2 * b + 1] > y) &&
                x < (q[2 * b] - q[2 * a]) * (y - q[2 * a + 1]) / (q[2 * b + 1] - q[2 * a + 1]) + q[2 * a]) in = !in;
        if (in == (s->clip[i] != 0)) return 0;
        i += 2 + 2 * n;
    }
    return 1;
}

/*
 * Layers. A page has up to MAX_LAYERS layers, stacked over the paper. Every
 * stroke belongs to one of them (by number); the eraser only takes ink off
 * its own layer. The numbers stay the same when the order changes.
 */
#define MAX_INK 6                   /* layers to draw on: each keeps a picture of its own in memory */
#define MAX_LAYERS 48               /* layers of all kinds */
#define MAX_RUNS 8                  /* pictures shared by object layers that follow each other in the stack */
#define MAX_BUFS (MAX_LAYERS + MAX_RUNS)
/* what a layer is: ink to draw on, or one object that is edited by its handles */
enum { OT_INK, OT_PANELS, OT_BUBBLE, OT_TEXT, OT_EFFECT, OT_GUIDE, OT_SOUND, OT_3D, OT_IMAGE };
/* a sound word is a text whose letters each have a size of their own */
#define IS_TEXT(t) ((t) == OT_TEXT || (t) == OT_SOUND)
#define OBJ_TEXT_MAX 160
#define LETTER_FAMILIES 4
#define LETTER_FONTS (LETTER_FAMILIES * 3) /* choices of lettering: four fonts, each regular, bold and italic */
#define LETTER_FILES LETTER_FONTS
#define PN_FONT 10                  /* the typewriter font of the page numbers: the bold one */
#define MAX_FRAMES 24
/* what a piece of a panels layer's tape is, kept in its n: 2 = a straight strip (from x, y, to x, y, width). The two
   frames are tape laid in a ring: middle x, y, half its width and height (to the middle of the tape), the tape's width,
   and for the rounded one how round its corners are (their radius). */
#define TAPE_ROUND 20     /* an oval */
#define TAPE_ROUNDED 21   /* a box with round corners */
/* Two more are no tape but panels that float: a shape filled with paper white, with the layer's outline, that lies on
   top of the tape and covers what is below. The box: its four corners, each where one wants it, in xy[8..15]. The oval:
   middle x, y, half its width and height. (Their xy[4] is 1: a width that means nothing.) */
#define FLOAT_BOX 22
#define FLOAT_OVAL 23
/* The same two with nothing in them: only the outline, what is below shows through. */
#define FLOAT_BOX_CLEAR 24
#define FLOAT_OVAL_CLEAR 25
/* And the free panel: a box of four corners that is tape like the strips, only of any shape. It is one with the tape
   and the other free panels it touches: one white shape with one outline. */
#define FREE_BOX 26
#define IS_FLOAT(n) ((n) >= FLOAT_BOX && (n) <= FREE_BOX)
#define FLOAT_ROUND(n) ((n) == FLOAT_OVAL || (n) == FLOAT_OVAL_CLEAR)
#define FLOAT_CLEAR(n) ((n) == FLOAT_BOX_CLEAR || (n) == FLOAT_OVAL_CLEAR)
typedef struct {
    float x0, y0, x1, y1;   /* its box on the page, mm (bubble, text, effect) */
    float tx, ty;           /* the tip of a bubble's tail; the centre or direction of an effect */
    int style;              /* which shape of bubble, which kind of effect */
    float line;             /* width of the outline, the panel borders or the effect lines, mm */
    float size;             /* height of the text, mm; for panels the gutter a cut leaves */
    float gap;              /* effects: how much of the middle stays open, 0..1 */
    int count;              /* effects: how many lines */
    uint32_t color;         /* of the text or the effect, 0xRRGGBB */
    uint32_t seed;          /* what the "random" parts of its shape are made from */
    char text[OBJ_TEXT_MAX];
    int nfr;                /* panels: the strips of tape, each with n = 2 and xy = from x, y, to x, y, width (mm) */
    struct { int n; float xy[16]; } fr[MAX_FRAMES];
    /* added later, at the end so that older pages still read right; all 0 = as before */
    float tail;             /* bubble: half the width of the tail where it leaves the bubble, as an angle; 0 = usual */
    float tdx, tdy;         /* bubble: where the text sits, from the middle of the bubble, mm */
    float rot;              /* bubble, text: how far the text is turned, radians */
    int font;               /* bubble, text: 0 regular, 1 bold, 2 italic */
    int look;               /* bubble: 0 white with a black line, 1 black with a white line, 2 black with a black line */
    int dash;               /* bubble: 1 = its line is dashed (a whisper) */
    int tailkind;           /* bubble: 0 a pointed tail, 1 small bubbles (a thought) */
    float oline;            /* text: the width of the outline round its letters, mm; 0 = none */
    uint32_t ocolor;        /* text: the colour of that outline */
    float tone, tdens;      /* text: what the letters are filled with, as a stroke's tone_pitch and tone_density */
    float otone, otdens;    /* text: the same for their outline */
    int align;              /* text: how its lines stand in the box: 0 centred, 1 left, 2 right, 3 block (both edges) */
} Obj;
/* a panels layer as it starts: tape along the four edges of the page, which leaves a margin of 12 mm */
static void panels_default(Obj *o)
{
    const float e[4][4] = { { 0, 0, PAGE_W_MM, 0 }, { PAGE_W_MM, 0, PAGE_W_MM, PAGE_H_MM },
                            { PAGE_W_MM, PAGE_H_MM, 0, PAGE_H_MM }, { 0, PAGE_H_MM, 0, 0 } };
    o->nfr = 4;
    for (int i = 0; i < 4; i++) {
        o->fr[i].n = 2;
        memcpy(o->fr[i].xy, e[i], sizeof(e[i]));
        o->fr[i].xy[4] = 24.0f; /* half of it lies off the page */
    }
}
static int lay_type[MAX_LAYERS];    /* by number */
static Obj lay_obj[MAX_LAYERS];     /* by number: the object of an object layer */
static float lay_text_h[MAX_LAYERS], lay_text_w[MAX_LAYERS]; /* by number: how high and wide a text layer's text is, in mm, as last drawn */
static int lay_n = 1;               /* how many layers the page has */
static int lay_order[MAX_LAYERS];   /* their numbers, from the bottom one to the top one */
static int lay_vis[MAX_LAYERS];     /* by number: shown or hidden */
static int lay_op[MAX_LAYERS];      /* by number: how opaque the whole layer is, in percent */
static int lay_active;              /* number of the layer being drawn on */
#define LAYER_NAME_MAX 32
static char lay_name[MAX_LAYERS][LAYER_NAME_MAX]; /* by number; "" = not named, shown as "Layer N" */

static void layers_default(void)
{
    lay_n = 1;
    lay_order[0] = 0;
    for (int i = 0; i < MAX_LAYERS; i++) { lay_vis[i] = 1; lay_op[i] = 100; lay_name[i][0] = 0; lay_type[i] = OT_INK; }
    lay_active = 0;
}

static int ink_count(void)
{
    int n = 0;
    for (int z = 0; z < lay_n; z++) n += lay_type[lay_order[z]] == OT_INK;
    return n;
}

static int layer_exists(int id)
{
    for (int z = 0; z < lay_n; z++)
        if (lay_order[z] == id) return 1;
    return 0;
}

/* ---------- storage ---------- */

/*
 * The library is a folder of books; a book is a folder of pages:
 *     <data>/book_0001/page_0001.mdp
 * A page file is the text "MDP1" followed by one record per stroke:
 * a 32-bit point count, then that many points (x mm, y mm, pressure as
 * 32-bit floats). Every finished stroke is appended to the file straight
 * away, so there is no "save" and a crash can lose at most the stroke in
 * progress.
 *
 * The eraser paints too: an eraser line is stored like an ink line and
 * takes away the ink that was put down before it, wherever it passes. Its
 * record starts with the count 0xFFFFFFFE and its radius in mm, followed by
 * a normal record. (0xFFFFFFFF + a position is an older "take this stroke
 * out" record that is still understood.)
 */
#define REC_REMOVE 0xFFFFFFFFu
#define REC_ERASER 0xFFFFFFFEu
#define REC_STROKE 0xFFFFFFFCu /* the record written today: kind (0 ink, 1 eraser), size in mm (ink width or
                                  eraser radius), colour, opacity, layer, then a normal record */
#define REC_STROKE2 0xFFFFFFF8u /* the record written today: as REC_STROKE, with the halftone's dot spacing in mm
                                   (0 = solid ink) and its density added after the layer */
#define REC_STROKE3 0xFFFFFFF3u /* as REC_STROKE2, with the brush added after the tone; written for lines drawn
                                   with another brush than the round pen */
#define REC_GRAD   0xFFFFFFF0u /* the blend of the filled shape that follows: its kind (1 along a line, 2 from a centre),
                                  the colour and the opacity it ends in, then where it starts and ends (x, y, x, y in mm) */
#define REC_GROUP  0xFFFFFFF1u /* the group of the stroke that follows (layers merged into one): its number */
#define REC_CLIP   0xFFFFFFF2u /* the cut-outs of the stroke that follows: how many numbers, then the numbers */
#define REC_LAYERS 0xFFFFFFFAu /* the layers: how many, then number + shown for each from bottom to top, then
                                  the number of the one being drawn on. The last such record counts. */
#define REC_LNAME  0xFFFFFFF9u /* a layer's name: its number, then 32 bytes of text. Written after REC_LAYERS. */
#define REC_OBJ    0xFFFFFFF7u /* an object layer: its number, its kind, a length, then that many bytes of its
                                  settings. Written after REC_LAYERS, and again whenever the object changes. */
#define REC_LOP    0xFFFFFFF6u /* a layer's opacity: its number, then percent. Written after REC_LAYERS, for layers
                                  that are not fully opaque. */
#define REC_PAPER  0xFFFFFFF5u /* the page's own paper: format, then 1 if it lies on its side. Written after
                                  REC_LAYERS, for a page that does not use the book's paper. */
#define REC_WIDTH  0xFFFFFFFDu /* + the ink line's width in mm, then a normal record; without it the width is 1 mm */
static char data_dir[512] = "/mnt/SDCARD/MangaDraw";
/* On a tablet the books may lie apart from the program's own folder (see store_take): this is the own one, which
   keeps what is passed to and from other programs: export/, import/, update/. Empty: it is data_dir. */
static char work_dir[512];
static const char *work(void) { return work_dir[0] ? work_dir : data_dir; }
static FILE *page_fp; /* the open page, for appending */
static long page_len; /* length of the open page's file */
static int page_legacy; /* the file holds records in older forms: rewrite it before editing */

static void book_path(char *out, size_t n, int book) { snprintf(out, n, "%s/book_%04d", data_dir, book); }
static void page_path(char *out, size_t n, int book, int page)
{
    snprintf(out, n, "%s/book_%04d/page_%04d.mdp", data_dir, book, page);
}

/*
 * The paper is a setting of the book too: its format and which way it lies.
 * What is drawn keeps its place measured from the top left corner. A page can
 * have a paper of its own, kept in the page file (REC_PAPER).
 */
typedef struct { int fmt, land; } Paper;
#define PAPER_FMTS 6
static const char *paper_name[PAPER_FMTS] = { "A5", "B5", "A4", "B4", "A3", "SQUARE" };
static const float paper_mm[PAPER_FMTS][2] = { { 148, 210 }, { 182, 257 }, { 210, 297 }, { 257, 364 }, { 297, 420 }, { 210, 210 } };
static Paper book_paper = { 2, 0 }; /* of the open book */
static Paper page_paper = { -1, 0 }; /* of the page that is loaded, where it has a paper of its own; fmt -1: the book's */
static uint32_t page_color = 0xffffff; /* the colour of the paper of the page that is loaded (0xRRGGBB) */
static int page_nopaper;  /* 1: the paper is hidden. The page is shown on white then, a PNG of it has no ground at all, a PDF a white one */
static int paper_force;   /* 1: the page is being made on black, for a picture without ground (see page_strips) */
#define PAPER_RGB (page_nopaper ? 0xffffffu : page_color)
#define PAPER_COLOR_REC 0xC0000000u /* a REC_PAPER record whose first number has these bits set holds that colour, not a format */

static void paper_apply(const Paper *c)
{
    if (c->fmt < 0) c = &book_paper;
    page_w_mm = paper_mm[c->fmt][c->land ? 1 : 0];
    page_h_mm = paper_mm[c->fmt][c->land ? 0 : 1];
}

/* read a book's paper and make it the paper everything is measured on */
static void paper_use(int book)
{
    char path[640];
    int v[2];
    book_paper = (Paper){ 2, 0 };
    snprintf(path, sizeof(path), "%s/book_%04d/format.txt", data_dir, book);
    FILE *f = fopen(path, "rb");
    if (f) {
        if (fscanf(f, "%d %d", &v[0], &v[1]) == 2 && v[0] >= 0 && v[0] < PAPER_FMTS) book_paper = (Paper){ v[0], v[1] != 0 };
        fclose(f);
    }
    paper_apply(&book_paper);
}

static void paper_save(int book, const Paper *c)
{
    char path[640];
    snprintf(path, sizeof(path), "%s/book_%04d/format.txt", data_dir, book);
    FILE *f = fopen(path, "wb");
    if (!f) { printf("cannot write %s: %s\n", path, strerror(errno)); return; }
    fprintf(f, "%d %d\n", c->fmt, c->land);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

static int page_create(int book, int page)
{
    char path[640];
    page_path(path, sizeof(path), book, page);
    FILE *f = fopen(path, "wb");
    if (!f) { printf("cannot create %s: %s\n", path, strerror(errno)); return 0; }
    fwrite("MDP1", 1, 4, f);
    fclose(f);
    return 1;
}

/* read a page into the stroke list */
static int pic_book; /* the book whose page is loaded: its folder holds the pictures of the page's image layers */
static void page_load(int book, int page)
{
    char path[640];
    pic_book = book;
    strokes_clear();
    layers_default();
    page_paper.fmt = -1; /* the book's paper, unless the file says otherwise */
    page_color = 0xffffff;
    page_nopaper = 0;
    paper_apply(&page_paper);
    page_len = 0;
    page_legacy = 0;
    page_path(path, sizeof(path), book, page);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char magic[4];
    long good = 0, meta = 0; /* meta: bytes spent on layer and object records */
    float *pclip = NULL;     /* cut-outs read, waiting for their stroke */
    int pclip_len = 0;
    long pclip_at = 0;
    int pgrp = 0;            /* the group read, waiting for its stroke */
    long pgrp_at = 0;
    int pgrad = 0;           /* the blend read, waiting for its filled shape */
    uint32_t pgrad_c = 0;
    float pgrad_v[5] = { 0 };
    long pgrad_at = 0;
    if (fread(magic, 1, 4, f) == 4 && memcmp(magic, "MDP1", 4) == 0) {
        good = 4;
        for (;;) {
            uint32_t n;
            long rec_start = ftell(f);
            if (fread(&n, 4, 1, f) != 1) break;
            if (n == REC_GROUP) {
                uint32_t g;
                if (fread(&g, 4, 1, f) != 1 || g < 1 || g > 255) break;
                pgrp = (int)g;
                pgrp_at = rec_start;
                continue;
            }
            if (n == REC_GRAD) { /* belongs to the filled shape that comes next */
                uint32_t h[2];
                if (fread(h, 4, 2, f) != 2 || fread(pgrad_v, 4, 5, f) != 5) break;
                pgrad = (h[0] == 1 || h[0] == 2) ? (int)h[0] : 0;
                for (int k = 0; k < 5; k++)
                    if (!isfinite(pgrad_v[k])) pgrad = 0;
                pgrad_v[0] = pgrad_v[0] < 0 ? 0 : pgrad_v[0] > 1 ? 1 : pgrad_v[0];
                pgrad_c = h[1] & 0xffffff;
                pgrad_at = rec_start;
                continue;
            }
            if (n == REC_CLIP) { /* belongs to the stroke that comes next; without it, it counts for nothing */
                uint32_t len;
                free(pclip);
                pclip = NULL;
                if (fread(&len, 4, 1, f) != 1 || len < 8 || len > (1u << 22)) break;
                pclip = malloc((size_t)len * 4);
                if (!pclip || fread(pclip, 4, len, f) != len || !clip_ok(pclip, (int)len)) break;
                pclip_len = (int)len;
                pclip_at = rec_start;
                continue;
            }
            if (n == REC_LAYERS) {
                uint32_t cnt, v[2 * MAX_LAYERS], act;
                if (fread(&cnt, 4, 1, f) != 1 || cnt < 1 || cnt > MAX_LAYERS) break;
                if (fread(v, 8, cnt, f) != cnt || fread(&act, 4, 1, f) != 1) break;
                layers_default();
                page_paper.fmt = -1; /* a paper of the page's own follows this record, if it has one */
                page_color = 0xffffff; /* and its colour */
                page_nopaper = 0;
                paper_apply(&page_paper);
                lay_n = 0;
                for (uint32_t i = 0; i < cnt; i++)
                    if (v[2 * i] < MAX_LAYERS && !layer_exists((int)v[2 * i])) {
                        lay_order[lay_n++] = (int)v[2 * i];
                        lay_vis[v[2 * i]] = v[2 * i + 1] != 0;
                    }
                if (lay_n == 0) layers_default();
                lay_active = (act < MAX_LAYERS && layer_exists((int)act)) ? (int)act : lay_order[lay_n - 1];
                good = ftell(f);
                meta += good - rec_start;
                continue;
            }
            if (n == REC_OBJ) {
                uint32_t h[3];
                Obj o;
                memset(&o, 0, sizeof(o));
                if (fread(h, 4, 3, f) != 3 || h[2] > (1u << 20)) break;
                size_t take = h[2] < sizeof(Obj) ? h[2] : sizeof(Obj), rest = h[2] - take;
                if (fread(&o, 1, take, f) != take) break;
                while (rest > 0 && fgetc(f) != EOF) rest--;
                if (rest > 0) break;
                if (h[0] < MAX_LAYERS && h[1] >= OT_PANELS && h[1] <= OT_IMAGE) {
                    float *fl[] = { &o.x0, &o.y0, &o.x1, &o.y1, &o.tx, &o.ty, &o.line, &o.size, &o.gap,
                                    &o.tail, &o.tdx, &o.tdy, &o.rot, &o.oline, &o.tone, &o.tdens, &o.otone, &o.otdens };
                    for (int i = 0; i < 18; i++)
                        if (!isfinite(*fl[i])) *fl[i] = 0;
                    o.oline = o.oline < 0 ? 0 : o.oline > 5 ? 5 : o.oline;
                    if (!(o.tone >= 0 && o.tone < 100) || !(o.tdens >= 0 && o.tdens <= 1)) o.tone = o.tdens = 0;
                    if (!(o.otone >= 0 && o.otone < 100) || !(o.otdens >= 0 && o.otdens <= 1)) o.otone = o.otdens = 0;
                    if (o.look < 0 || o.look > 2) o.look = 0;
                    o.dash = o.dash == 1;
                    o.tailkind = o.tailkind == 1;
                    o.line = o.line < 0.05f ? 0.05f : o.line > 10 ? 10 : o.line;
                    o.size = o.size < 0.5f ? 0.5f : o.size > 40 ? 40 : o.size;
                    o.gap = o.gap < 0 ? 0 : o.gap > 0.95f ? 0.95f : o.gap;
                    o.text[OBJ_TEXT_MAX - 1] = 0;
                    if (o.font < 0 || o.font >= LETTER_FONTS) o.font = 0;
                    if (o.nfr < 0 || o.nfr > MAX_FRAMES) o.nfr = 0;
                    for (int i = 0; i < o.nfr; i++) {
                        if ((o.fr[i].n < 0 || o.fr[i].n > 8) && o.fr[i].n != TAPE_ROUND && o.fr[i].n != TAPE_ROUNDED && !IS_FLOAT(o.fr[i].n)) o.fr[i].n = 0;
                        for (int k = 0; k < 16; k++)
                            if (!isfinite(o.fr[i].xy[k])) o.fr[i].n = 0;
                    }
                    if (h[1] == OT_GUIDE) { /* the second and third vanishing point are kept where panels keep their tape */
                        o.nfr = 0;
                        for (int k = 0; k < 4; k++)
                            if (!isfinite(o.fr[0].xy[k])) o.fr[0].xy[k] = 0;
                        if (o.style < 0 || o.style > 5) o.style = 0;
                    }
                    if (o.align < 0 || o.align > 3) o.align = 0;
                    if (h[1] == OT_3D) { /* its bodies are kept where panels keep their tape; the camera in style, font, rot, tail, tdx */
                        if (o.style < 0 || o.style > 2) o.style = 0;
                        if (o.font > 2) o.font = 1;
                        o.tail = o.tail < -1.5f ? -1.5f : o.tail > 1.5f ? 1.5f : o.tail;
                        o.tdx = o.tdx < 40 ? 40 : o.tdx > 3000 ? 3000 : o.tdx;
                        if (o.nfr > MAX_FRAMES - 1) o.nfr = MAX_FRAMES - 1; /* the last place holds more of the camera */
                        for (int k = 0; k < 16; k++)
                            if (!isfinite(o.fr[MAX_FRAMES - 1].xy[k])) o.fr[MAX_FRAMES - 1].xy[k] = 0;
                    }
                    if (h[1] == OT_SOUND) o.nfr = 0; /* its letters' sizes are kept where panels keep their tape */
                    if (h[1] == OT_IMAGE) { /* its four corners are kept there too */
                        o.nfr = 0;
                        if (o.style != 1) o.style = 0;
                        for (int k = 0; k < 8; k++)
                            if (!isfinite(o.fr[0].xy[k])) o.style = 0;
                    }
                    if (h[1] == OT_PANELS) {
                        int tape = o.nfr > 0;
                        for (int i = 0; i < o.nfr; i++)
                            if ((o.fr[i].n != 2 && o.fr[i].n != TAPE_ROUND && o.fr[i].n != TAPE_ROUNDED && !IS_FLOAT(o.fr[i].n)) || !(o.fr[i].xy[4] > 0.2f && o.fr[i].xy[4] < 300)) tape = 0;
                        if (!tape) panels_default(&o); /* panels of the first kind (cut frames) start again as tape */
                        if (o.style < 0 || o.style > 2) o.style = 0;
                    }
                    lay_type[h[0]] = (int)h[1];
                    lay_obj[h[0]] = o;
                }
                good = ftell(f);
                meta += good - rec_start;
                continue;
            }
            if (n == REC_PAPER) {
                uint32_t v[2];
                if (fread(v, 4, 2, f) != 2) break;
                if (v[0] < PAPER_FMTS) { page_paper = (Paper){ (int)v[0], v[1] != 0 }; paper_apply(&page_paper); }
                else if ((v[0] & 0xff000000u) == PAPER_COLOR_REC) { page_color = v[0] & 0xffffff; page_nopaper = v[1] == 1; } /* (a version that does not know it passes it over) */
                good = ftell(f);
                continue;
            }
            if (n == REC_LOP) {
                uint32_t v[2];
                if (fread(v, 4, 2, f) != 2) break;
                if (v[0] < MAX_LAYERS) lay_op[v[0]] = v[1] > 100 ? 100 : (int)v[1];
                good = ftell(f);
                continue;
            }
            if (n == REC_LNAME) {
                uint32_t id;
                char nm[LAYER_NAME_MAX];
                if (fread(&id, 4, 1, f) != 1 || fread(nm, 1, sizeof(nm), f) != sizeof(nm)) break;
                if (id < MAX_LAYERS) {
                    nm[LAYER_NAME_MAX - 1] = 0;
                    for (int i = 0; nm[i]; i++) {
                        if ((unsigned char)nm[i] < 32 || (unsigned char)nm[i] > 126) { nm[i] = 0; break; }
                        nm[i] = (char)toupper((unsigned char)nm[i]); /* layer names are capitals only */
                    }
                    memcpy(lay_name[id], nm, sizeof(nm));
                }
                good = ftell(f);
                continue;
            }
            if (n != REC_STROKE && n != REC_STROKE2 && n != REC_STROKE3) page_legacy = 1;
            if (n == REC_REMOVE) {
                uint32_t idx;
                if (fread(&idx, 4, 1, f) != 1) break;
                if (idx < (uint32_t)nstrokes) stroke_remove((int)idx);
                good = ftell(f);
                continue;
            }
            float erase_r = 0, width = 1.0f, opacity = 1.0f, tone[2] = { 0, 0 };
            int fill = 0;
            uint32_t color = 0, layer_no = 0, brush = 0;
            if (n == REC_STROKE || n == REC_STROKE2 || n == REC_STROKE3) {
                uint32_t kind;
                float size;
                int with_tone = (n == REC_STROKE2 || n == REC_STROKE3), with_brush = (n == REC_STROKE3);
                if (fread(&kind, 4, 1, f) != 1 || fread(&size, 4, 1, f) != 1 || fread(&color, 4, 1, f) != 1 ||
                    fread(&opacity, 4, 1, f) != 1 || fread(&layer_no, 4, 1, f) != 1) break;
                if (with_tone && fread(tone, 4, 2, f) != 2) break;
                if (with_brush && fread(&brush, 4, 1, f) != 1) break;
                if (brush >= BRUSHES && !ob_valid(brush)) brush = 0;
                if (fread(&n, 4, 1, f) != 1) break;
                if (!(tone[0] >= 0 && tone[0] < 100) || !(tone[1] >= 0 && tone[1] <= 1)) break;
                if (!(size > 0 && size < 1000) || !(opacity >= 0 && opacity <= 1) || kind > 2) break;
                if (kind == 1) erase_r = size; else width = size;
                fill = (kind == 2);
                if (fill && opacity == 0 && !pgrad) erase_r = 0.01f; /* the eraser's lasso: stored as a filled shape of no opacity, so a version that does not know it shows nothing there */
                color &= 0xffffff;
            } else if (n == REC_WIDTH) {
                if (fread(&width, 4, 1, f) != 1 || fread(&n, 4, 1, f) != 1) break;
                if (!(width > 0 && width < 1000)) break;
            } else if (n == REC_ERASER) {
                if (fread(&erase_r, 4, 1, f) != 1 || fread(&n, 4, 1, f) != 1) break;
                if (!(erase_r > 0 && erase_r < 1000)) break;
            }
            if (n == 0 || n > 4000000) break;
            Pt *pts = malloc((size_t)n * sizeof(Pt));
            if (!pts) break;
            if (fread(pts, sizeof(Pt), n, f) != n) { free(pts); break; } /* cut-off record: drop it */
            Stroke *s = stroke_begin();
            s->pts = pts;
            s->n = s->cap = (int)n;
            s->erase_r = erase_r;
            s->fill = fill;
            s->width = width;
            s->color = color;
            s->opacity = opacity;
            s->layer = (int)layer_no;
            s->file_off = rec_start;
            if (pgrad) { /* it is written after the cut-outs */
                if (fill) {
                    s->grad = pgrad;
                    s->color2 = pgrad_c;
                    s->opacity2 = pgrad_v[0];
                    s->gx0 = pgrad_v[1]; s->gy0 = pgrad_v[2]; s->gx1 = pgrad_v[3]; s->gy1 = pgrad_v[4];
                }
                s->file_off = pgrad_at;
                pgrad = 0;
            }
            if (pclip) { s->clip = pclip; s->clip_len = pclip_len; s->file_off = pclip_at; pclip = NULL; }
            if (pgrp) { s->grp = pgrp; s->file_off = pgrp_at; pgrp = 0; } /* it is written before the cut-outs */
            s->tone_pitch = tone[0];
            s->tone_density = tone[1];
            s->brush = (int)brush;
            for (uint32_t i = 0; i < n; i++) stroke_grow_bbox(s, pts[i]);
            good = ftell(f);
        }
    }
    free(pclip);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);
    /* remove a damaged tail so that new strokes are appended after good data */
    if (good >= 4 && size > good && truncate(path, good) != 0) printf("truncate %s: %s\n", path, strerror(errno));
    page_len = good;
    if (meta > 100000) page_legacy = 1; /* many changes to layers and objects have piled up: write the page afresh */
    /* every stroke must be on a layer the page has */
    for (int i = 0; i < nstrokes; i++) {
        Stroke *st = &strokes[i];
        if (st->layer < 0 || st->layer >= MAX_LAYERS) st->layer = lay_order[0];
        if (!layer_exists(st->layer)) lay_order[lay_n++] = st->layer;
    }
}

static void page_open_append(int book, int page)
{
    char path[640];
    page_path(path, sizeof(path), book, page);
    page_fp = fopen(path, "ab");
    if (!page_fp) printf("cannot open %s for saving: %s\n", path, strerror(errno));
}

/* write one stroke record; returns its length in bytes */
static long stroke_write(FILE *f, const Stroke *s)
{
    uint32_t n = (uint32_t)s->n;
    uint32_t brush = (s->fill || s->erase_r > 0 || s->brush < 0 || (s->brush >= BRUSHES && !brush_own(s->brush))) ? 0u : (uint32_t)s->brush;
    uint32_t head[2] = { brush ? REC_STROKE3 : REC_STROKE2, s->fill ? 2u : s->erase_r > 0 ? 1u : 0u }; /* kind: ink, eraser, filled shape */
    float size = (s->erase_r > 0 && !s->fill) ? s->erase_r : s->width;
    uint32_t layer_no = (uint32_t)s->layer;
    long more = 0;
    if (s->grp > 0) {
        uint32_t gh[2] = { REC_GROUP, (uint32_t)s->grp };
        fwrite(gh, 4, 2, f);
        more = 8;
    }
    if (s->clip_len > 0) {
        uint32_t ch[2] = { REC_CLIP, (uint32_t)s->clip_len };
        fwrite(ch, 4, 2, f);
        fwrite(s->clip, 4, (size_t)s->clip_len, f);
        more += 8 + 4L * s->clip_len;
    }
    if (s->fill && s->grad) {
        uint32_t gh[3] = { REC_GRAD, (uint32_t)s->grad, s->color2 & 0xffffff };
        float gv[5] = { s->opacity2, s->gx0, s->gy0, s->gx1, s->gy1 };
        fwrite(gh, 4, 3, f);
        fwrite(gv, 4, 5, f);
        more += 32;
    }
    fwrite(head, 4, 2, f);
    fwrite(&size, 4, 1, f);
    fwrite(&s->color, 4, 1, f);
    fwrite(&s->opacity, 4, 1, f);
    fwrite(&layer_no, 4, 1, f);
    fwrite(&s->tone_pitch, 4, 1, f);
    fwrite(&s->tone_density, 4, 1, f);
    if (brush) fwrite(&brush, 4, 1, f);
    fwrite(&n, 4, 1, f);
    fwrite(s->pts, sizeof(Pt), n, f);
    return more + (brush ? 40 : 36) + (long)n * (long)sizeof(Pt);
}

/* write one object's record; returns its length in bytes */
static long obj_write(FILE *f, int id)
{
    uint32_t len = (uint32_t)sizeof(Obj);
    uint32_t h[4] = { REC_OBJ, (uint32_t)id, (uint32_t)lay_type[id], len };
    fwrite(h, 4, 4, f);
    fwrite(&lay_obj[id], 1, len, f);
    return 16 + (long)len;
}

/* write the layer record; returns its length in bytes */
static long layers_write(FILE *f)
{
    uint32_t head[2] = { REC_LAYERS, (uint32_t)lay_n }, act = (uint32_t)lay_active;
    fwrite(head, 4, 2, f);
    for (int z = 0; z < lay_n; z++) {
        uint32_t v[2] = { (uint32_t)lay_order[z], (uint32_t)lay_vis[lay_order[z]] };
        fwrite(v, 4, 2, f);
    }
    fwrite(&act, 4, 1, f);
    long len = 12 + 8L * lay_n;
    for (int z = 0; z < lay_n; z++) { /* the names of the layers that have one */
        int id = lay_order[z];
        uint32_t nh[2] = { REC_LNAME, (uint32_t)id };
        char nm[LAYER_NAME_MAX] = {0};
        if (!lay_name[id][0]) continue;
        snprintf(nm, sizeof(nm), "%s", lay_name[id]);
        fwrite(nh, 4, 2, f);
        fwrite(nm, 1, sizeof(nm), f);
        len += 8 + (long)sizeof(nm);
    }
    for (int z = 0; z < lay_n; z++) { /* how opaque the layers are that are not fully so */
        uint32_t oh[3] = { REC_LOP, (uint32_t)lay_order[z], (uint32_t)lay_op[lay_order[z]] };
        if (oh[2] == 100) continue;
        fwrite(oh, 4, 3, f);
        len += 12;
    }
    if (page_paper.fmt >= 0) { /* the page's own paper */
        uint32_t ph[3] = { REC_PAPER, (uint32_t)page_paper.fmt, (uint32_t)page_paper.land };
        fwrite(ph, 4, 3, f);
        len += 12;
    }
    if (page_color != 0xffffff || page_nopaper) { /* the paper's colour, and 1 if it is hidden */
        uint32_t ph[3] = { REC_PAPER, PAPER_COLOR_REC | page_color, (uint32_t)page_nopaper };
        fwrite(ph, 4, 3, f);
        len += 12;
    }
    for (int z = 0; z < lay_n; z++) /* and the objects */
        if (lay_type[lay_order[z]]) len += obj_write(f, lay_order[z]);
    return len;
}

static int layers_are_default(void)
{
    return lay_n == 1 && lay_order[0] == 0 && lay_type[0] == OT_INK && lay_vis[0] && lay_op[0] == 100 && lay_active == 0 && !lay_name[0][0] && page_paper.fmt < 0 && page_color == 0xffffff && !page_nopaper;
}

/* the layers changed: remember that in the page file */
static void layers_save(void)
{
    if (!page_fp) return;
    page_len += layers_write(page_fp);
    fflush(page_fp);
    fsync(fileno(page_fp));
}

static void page_append(Stroke *s)
{
    if (!page_fp || s->n <= 0) return;
    s->file_off = page_len;
    page_len += stroke_write(page_fp, s);
    fflush(page_fp);
    fsync(fileno(page_fp));
}

/*
 * Write the page file afresh from the stroke list, all in today's record
 * form. The new file is written next to the old one and only then takes its
 * place, so the page is never half written. The page must not be open.
 */
static void page_rewrite(int book, int page)
{
    char path[640], tmp[660];
    page_path(path, sizeof(path), book, page);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { printf("cannot write %s: %s\n", tmp, strerror(errno)); return; }
    long len = 4;
    fwrite("MDP1", 1, 4, f);
    for (int i = 0; i < nstrokes; i++) {
        if (strokes[i].n <= 0) continue;
        strokes[i].file_off = len;
        len += stroke_write(f, &strokes[i]);
    }
    if (!layers_are_default()) len += layers_write(f);
    int ok = !ferror(f) && fflush(f) == 0 && fsync(fileno(f)) == 0;
    fclose(f);
    if (ok && rename(tmp, path) == 0) { page_len = len; page_legacy = 0; return; }
    printf("rewrite %s: %s\n", path, strerror(errno));
    unlink(tmp);
    for (int i = 0; i < nstrokes; i++) strokes[i].file_off = -1; /* the old file stays; undo cannot cut it */
}

/* undo: cut the last stroke's record off the end of the file */
static void page_cut(long off)
{
    if (!page_fp || off < 4) return;
    fflush(page_fp);
    if (ftruncate(fileno(page_fp), off) != 0) { printf("undo: %s\n", strerror(errno)); return; }
    fsync(fileno(page_fp));
    page_len = off;
    if (!layers_are_default()) layers_save(); /* a layer record may have been cut off with it */
}

static void page_close(void)
{
    if (page_fp) fclose(page_fp);
    page_fp = NULL;
}

static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* list the numbers of all "<prefix>NNNN<suffix>" entries in a folder, sorted */
static int scan_ids(const char *dir, const char *prefix, const char *suffix, int **out)
{
    int n = 0, cap = 0;
    int *ids = NULL;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        size_t pl = strlen(prefix), sl = strlen(suffix);
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l <= pl + sl || strncmp(e->d_name, prefix, pl) != 0) continue;
            if (strcmp(e->d_name + l - sl, suffix) != 0) continue;
            char *end;
            long id = strtol(e->d_name + pl, &end, 10);
            if (end == e->d_name + pl || end != e->d_name + l - sl || id <= 0) continue;
            if (n == cap) { cap = cap ? cap * 2 : 32; ids = realloc(ids, (size_t)cap * sizeof(int)); }
            ids[n++] = (int)id;
        }
        closedir(d);
    }
    if (n) qsort(ids, (size_t)n, sizeof(int), cmp_int);
    free(*out);
    *out = ids;
    return n;
}

/* A book's title is a small text file in its folder; without one it is shown as "Book N". */
#define TITLE_MAX 48

static void title_open(void);

static void title_load(int book, char *out)
{
    char path[640];
    snprintf(path, sizeof(path), "%s/book_%04d/title.txt", data_dir, book);
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    size_t k = fread(out, 1, TITLE_MAX - 1, f);
    fclose(f);
    out[k] = 0;
    for (size_t i = 0; i < k; i++)
        if ((unsigned char)out[i] < 32 || (unsigned char)out[i] > 126) { out[i] = 0; break; }
}

static void title_save(int book, const char *t)
{
    char path[640];
    snprintf(path, sizeof(path), "%s/book_%04d/title.txt", data_dir, book);
    if (!t[0]) { unlink(path); return; }
    FILE *f = fopen(path, "wb");
    if (!f) { printf("cannot write %s: %s\n", path, strerror(errno)); return; }
    fwrite(t, 1, strlen(t), f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

/*
 * Page numbers are a setting of the book, kept in a small text file in its
 * folder: on or off, where on the page, the number of the first page, and
 * how large. A page's number follows from its place in the book, so it
 * stays right when pages are added, deleted or moved.
 */
typedef struct { int on, pos, start, size; } PageNo;
#define PN_POS 8
static const char *pn_pos_name[PN_POS] = { "BOTTOM CENTRE", "BOTTOM LEFT", "BOTTOM RIGHT", "BOTTOM OUTER",
                                           "TOP CENTRE", "TOP LEFT", "TOP RIGHT", "TOP OUTER" };
static const int pn_sizes[] = { 3, 4, 5, 6, 8, 10 }; /* height of the type, mm */
#define PN_SIZES ((int)(sizeof(pn_sizes) / sizeof(pn_sizes[0])))
#define PN_EDGE 10.0f   /* from the edge of the paper to the number, mm */
#define PN_START_MAX 9999
static PageNo book_pn;  /* of the open book */
static int pn_open, pn_row; /* its settings are shown over the list of pages; the row chosen there */
static Paper pn_page;       /* the paper of the page selected in the list, while those settings are shown */
static PageNo pn_as;    /* how the number of the page being rendered is set */
static int pn_no = -1;  /* and that number; -1: none */

static void pn_load(int book, PageNo *c)
{
    char path[640];
    *c = (PageNo){ 0, 0, 1, 2 };
    snprintf(path, sizeof(path), "%s/book_%04d/pagenum.txt", data_dir, book);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    int v[4];
    if (fscanf(f, "%d %d %d %d", &v[0], &v[1], &v[2], &v[3]) == 4 && v[1] >= 0 && v[1] < PN_POS &&
        v[2] >= 0 && v[2] <= PN_START_MAX && v[3] >= 0 && v[3] < PN_SIZES)
        *c = (PageNo){ v[0] != 0, v[1], v[2], v[3] };
    fclose(f);
}

static void pn_save(int book, const PageNo *c)
{
    char path[640];
    snprintf(path, sizeof(path), "%s/book_%04d/pagenum.txt", data_dir, book);
    FILE *f = fopen(path, "wb");
    if (!f) { printf("cannot write %s: %s\n", path, strerror(errno)); return; }
    fprintf(f, "%d %d %d %d\n", c->on, c->pos, c->start, c->size);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

/* the page rendered next is the index-th of a book with these settings (index from 0) */
static void pn_show(const PageNo *c, int index)
{
    pn_as = *c;
    pn_no = c->on ? c->start + index : -1;
}

static void thumb_forget(int book, int page);
static void book_delete(int book)
{
    char dir[600], path[900];
    thumb_forget(book, -1);
    book_path(dir, sizeof(dir), book);
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            unlink(path);
        }
        closedir(d);
    }
    if (rmdir(dir) != 0) printf("rmdir %s: %s\n", dir, strerror(errno));
}

/* ---------- view ---------- */

static int W = 1024, H = 768; /* screen */
/* A tablet has a finer screen than the Brick and no buttons. There, everything on the screen is laid out as on the Brick
   and shown PS times as large, while the picture itself is made at the screen's full sharpness; and the Brick's buttons
   stand in a black bar at one side, bar_w wide (0: there is none), beside the W x H that the rest of the program knows. */
static int PS = 1;
static int bar_w, bar_left;
/* A tablet's screen is also much larger than the Brick's: there the colour and the layers panel are shown smaller,
   in the middle of the screen (menu_k of their size), and the handles of what is being worked on are smaller too (hk). */
static float menu_k = 1, hk = 1, hud_k = 1; /* hud_k: the icons at the top of the drawing, and undo and redo */
static Uint32 input_tick; /* when the pen last touched or a button was last pressed: the small pictures of the lists wait while the user is at work */
static int hud_top = 10; /* how far down the row of icons stands. A tablet keeps the strip at the very top of its screen
                            (where its status bar hides) for itself: a pen put down there never reaches the program, so the row stands below it */
/*
 * The canvas is larger than the screen by a margin on every side. When the
 * view moves, the picture just beyond the screen edge is already there, so
 * no blank strips flash at the borders while a new picture is being made.
 */
#define CANVAS_MARGIN 160
static int CW = 1024, CH = 768; /* canvas = screen + margin on each side */
static int margin;
static uint32_t *canvas;    /* CW*CH, ARGB */
static float zoom;          /* screen pixels per mm */
static float view_cx, view_cy; /* page position (mm) shown at the screen centre */
static float zoom_fit;

/*
 * The canvas is a rendering of the page for one particular view. While the
 * sticks move, the current view (zoom, view_cx, view_cy) runs ahead of it:
 * the graphics chip stretches and shifts the existing picture, and a sharp
 * picture for the new view is rendered in the background.
 */
typedef struct { float zoom, cx, cy, rot, co, si; } View; /* rot: how far the page is turned on the screen (radians, clockwise),
                                                             co and si its cosine and sine; with rot 0 they need not be set */
static View shown; /* the view the canvas was rendered for */
static View rv;    /* the view the rendering functions below work in */
static float min_radius_px; /* thumbnails use this so that fine lines stay visible */

static int dirty_x0, dirty_y0, dirty_x1, dirty_y1; /* canvas area changed since last upload */

static void dirty_reset(void) { dirty_x0 = CW; dirty_y0 = CH; dirty_x1 = 0; dirty_y1 = 0; }
static void dirty_all(void) { dirty_x0 = 0; dirty_y0 = 0; dirty_x1 = CW; dirty_y1 = CH; }
static void dirty_add(int x0, int y0, int x1, int y1)
{
    if (x0 < dirty_x0) dirty_x0 = x0;
    if (y0 < dirty_y0) dirty_y0 = y0;
    if (x1 > dirty_x1) dirty_x1 = x1;
    if (y1 > dirty_y1) dirty_y1 = y1;
}

/* the page can be turned on the screen, about the middle of the view */
static float view_rot, view_co = 1, view_si; /* how far (radians, clockwise), and its cosine and sine */
static void view_turn(float a)
{
    while (a > 3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    view_rot = a;
    view_co = a != 0 ? cosf(a) : 1;
    view_si = a != 0 ? sinf(a) : 0;
}
static View view_now(float z) { return (View){ z, view_cx, view_cy, view_rot, view_co, view_si }; }
/* a place of the page on the screen, and a place of the screen on the page */
static float ps_x(float x, float y) { x -= view_cx; y -= view_cy; return (view_rot != 0 ? x * view_co - y * view_si : x) * zoom + W * 0.5f; }
static float ps_y(float x, float y) { x -= view_cx; y -= view_cy; return (view_rot != 0 ? x * view_si + y * view_co : y) * zoom + H * 0.5f; }
static float sp_x(float sx, float sy) { sx -= W * 0.5f; sy -= H * 0.5f; return (view_rot != 0 ? sx * view_co + sy * view_si : sx) / zoom + view_cx; }
static float sp_y(float sx, float sy) { sx -= W * 0.5f; sy -= H * 0.5f; return (view_rot != 0 ? -sx * view_si + sy * view_co : sy) / zoom + view_cy; }
/* a place of the page in the picture that is being rendered */
static float rv_px(float x, float y) { x -= rv.cx; y -= rv.cy; return (rv.rot != 0 ? x * rv.co - y * rv.si : x) * rv.zoom + CW * 0.5f; }
static float rv_py(float x, float y) { x -= rv.cx; y -= rv.cy; return (rv.rot != 0 ? x * rv.si + y * rv.co : y) * rv.zoom + CH * 0.5f; }

/* the page rectangle in the render view, clipped to the screen */
static void page_clip(int *x0, int *y0, int *x1, int *y1)
{
    if (rv.rot != 0) { *x0 = 0; *y0 = 0; *x1 = CW; *y1 = CH; return; } /* a turned page is cut out pixel by pixel, see page_cov */
    int a = (int)floorf(rv_px(0, 0)), b = (int)floorf(rv_py(0, 0));
    int c = (int)ceilf(rv_px(PAGE_W_MM, PAGE_H_MM)), d = (int)ceilf(rv_py(PAGE_W_MM, PAGE_H_MM));
    *x0 = a < 0 ? 0 : a;
    *y0 = b < 0 ? 0 : b;
    *x1 = c > CW ? CW : c;
    *y1 = d > CH ? CH : d;
}

/*
 * The ink is kept apart from the paper. The "layer" is a picture of just the
 * ink for the shown view: colour with transparency (premultiplied ARGB),
 * clear where nothing is drawn. The canvas is the layer laid over the desk
 * and the paper.
 *
 * A stroke is put down as a whole: first how much of each pixel it covers
 * (the largest value of all its segments, so a stroke never shows seams or
 * gets darker where it crosses itself), then that coverage is laid over the
 * layer with the stroke's colour and opacity. Separate strokes do build up.
 * An eraser stroke makes the layer clear again instead. Because of all this,
 * strokes must be drawn in the order they were made.
 */
static int shown_nz, shown_z_id[MAX_BUFS]; /* the pictures the canvas was put together from, bottom to top */
static int shown_z_op[MAX_BUFS];           /* and how opaque each is laid down, 0..255 */
static uint32_t *layers[MAX_BUFS]; /* by layer number (object layers: by shared picture, from MAX_LAYERS on): CW*CH, the ink of that layer in the shown view */
static uint32_t *layer_base; /* one layer without the stroke that is being drawn right now */
static int base_valid, base_layer; /* whether layer_base is up to date, and which layer it is of */
static uint8_t *cur_cov;     /* CW*CH, how much of each pixel the stroke being drawn covers */
static int cc_x0, cc_y0, cc_x1, cc_y1; /* the area that stroke has touched so far */

/*
 * A picture brought in (PNG or JPEG), as an image layer shows it. It is kept in the book's folder as the file it
 * came as; read, it is held in a few sizes, each half the one before, so that a small view of it is read from a
 * small copy and does not flicker. Colours as 0xAARRGGBB, not multiplied by their opacity.
 */
#define PIC_LEVELS 6
#define PIC_SIDE 2400 /* longer than this it is halved until it is not: memory is short on the Brick */
#define PIC_MAX 8     /* pictures held at a time */
typedef struct Pic {
    char path[640]; uint32_t *px[PIC_LEVELS]; int w[PIC_LEVELS], h[PIC_LEVELS], n; unsigned used;
    /* what was rubbed out of it: for every point of the largest copy how much of it is left (255 all, 0 nothing), kept
       beside the picture as <name>.mask; and how opaque the points were before, so that they can come back */
    unsigned char *mask, *a0;
} Pic;
/*
 * How a picture lies in what is being painted. Its four corners may stand anywhere (it can be turned, stretched and
 * pulled out of shape), so a pixel's place in it is found as on a plane seen at a slant: with x, y counted from
 * (ox, oy), u = (m0 x + m1 y + m2) / w and v = (m3 x + m4 y + m5) / w, where w = m6 x + m7 y + m8; both 0..1.
 */
typedef struct PicMap { const Pic *p; float m[9], ox, oy; int lv; /* which of its sizes is read */ } PicMap;

typedef struct {
    float ax, ay, ra, bx, by, rb;
    int x0, y0, x1, y1; /* pixel bounding box, not yet clipped */
    int erase;
    int mod;            /* 1 a softening line, 2 a dragging one: no ink, see brush_mod */
    int mstr;           /* and how strong it is, 0..256 */
    const struct Patch *patch; /* in a picture made afresh: what such a line does, worked out before (see Patch) */
    int pencil;         /* a line of the pencil: how hard it was pressed at a and at b */
    float pa, pb;
    int grad;           /* a filled shape with a blend (1 along a line, 2 from a centre outwards): it starts at
                           gax, gay with color and alpha, and ends gdx, gdy further with color2 and alpha2 */
    float gax, gay, gdx, gdy, ginv;
    uint32_t color2;
    int alpha2;
    int grp;            /* the group of its stroke (layers merged into one), 0 = none */
    int sid;            /* number of the stroke it belongs to */
    uint32_t color;     /* 0xRRGGBB */
    int alpha;          /* opacity, 0..256 */
    float tone_pitch, tone_density, tone_r; /* halftone: dot spacing (0 = solid), density, dot radius in mm */
    int tone_kind;      /* which pattern the tone is (0 = even dots) */
    float gy0, gy1;     /* a tone that changes from top to bottom: the top and bottom of its shape, page mm */
    const float *poly;  /* a filled shape instead of a line: its outline as x, y pairs in pixels ... */
    int poly_n;         /* ... and how many points (0 = a line segment) */
    size_t poly_off;
    size_t clip_off;    /* the cut-outs of its stroke, in pixels, in the same store as the outlines ... */
    int clip_len;       /* ... and how many numbers (0 = none) */
    const uint8_t *img; /* a small picture (text) instead: how much of each pixel of its box it covers ... */
    int img_w;          /* ... and how wide that picture is */
    const struct PicMap *pic; /* a filled shape that shows a picture brought in, instead of one colour: which, and how it lies */
} Seg;

/*
 * A tone is stored as two numbers. The first is the spacing of its pattern
 * in mm (0 = solid ink), with ten times the number of the kind of pattern
 * added; the second is how dense it is.
 */
#define TONE_KINDS 9 /* 0 dots, 1 2 dots fading down / up, 3 crossed lines, 4 patches of lines, 5 rope, 6 sparkles, 7 bubbles, 8 splatter */
static void seg_tone(Seg *g, float pitch, float density, float y0, float y1)
{
    int kind = (int)(pitch / 10.0f);
    if (kind < 0 || kind >= TONE_KINDS) kind = 0;
    if (kind) {
        pitch -= kind * 10.0f;
        if (pitch < 0.05f) { pitch = 0; kind = 0; }
    }
    g->tone_kind = kind;
    g->tone_pitch = pitch;
    g->tone_density = density;
    g->tone_r = pitch * sqrtf(density / 3.14159265f);
    g->gy0 = y0;
    g->gy1 = y1;
}

static void seg_make(Seg *g, Pt a, Pt b, const Stroke *st)
{
    g->clip_off = 0; g->clip_len = 0;
    g->grp = 0;
    g->pic = NULL; /* (it lies in memory that was used before: left as it is, a line would be taken for a picture) */
    g->ax = rv_px(a.x, a.y); g->ay = rv_py(a.x, a.y);
    g->bx = rv_px(b.x, b.y); g->by = rv_py(b.x, b.y);
    g->erase = st->erase_r > 0;
    g->color = st->color & 0xffffff;
    g->alpha = (int)lroundf(st->opacity * 256.0f);
    if (g->alpha < 0) g->alpha = 0;
    if (g->alpha > 256) g->alpha = 256;
    g->mod = stroke_mod(st);
    g->patch = NULL;
    g->mstr = g->alpha;
    if (g->mod) { g->color = 0x3d8bff; g->alpha = 60; } /* while it is drawn it shows as a blue veil */
    g->pencil = !g->erase && !st->fill && (st->brush == BR_PENCIL || (brush_own(st->brush) && ob_get(st->brush, OB_OPAC)));
    /* a light touch leaves very little: the opacity grows slowly at first and reaches full only when pressed hard */
    g->pa = g->pencil ? 0.02f + 0.98f * powf(a.p < 0 ? 0 : a.p > 1 ? 1 : a.p, 2.0f) : 1;
    g->pb = g->pencil ? 0.02f + 0.98f * powf(b.p < 0 ? 0 : b.p > 1 ? 1 : b.p, 2.0f) : 1;
    g->grad = (st->fill && !g->erase) ? st->grad : 0;
    if (g->grad) {
        g->gax = rv_px(st->gx0, st->gy0); g->gay = rv_py(st->gx0, st->gy0);
        g->gdx = rv_px(st->gx1, st->gy1) - g->gax; g->gdy = rv_py(st->gx1, st->gy1) - g->gay;
        float l2 = g->gdx * g->gdx + g->gdy * g->gdy;
        if (l2 < 1e-6f) l2 = 1e-6f;
        g->ginv = g->grad == 1 ? 1.0f / l2 : 1.0f / sqrtf(l2);
        g->color2 = st->color2 & 0xffffff;
        g->alpha2 = (int)lroundf(st->opacity2 * 256.0f);
        if (g->alpha2 < 0) g->alpha2 = 0;
        if (g->alpha2 > 256) g->alpha2 = 256;
    }
    g->sid = 0;
    g->poly = NULL;
    g->poly_n = 0;
    g->img = NULL;
    g->img_w = 0;
    seg_tone(g, (g->erase || g->mod) ? 0 : st->tone_pitch, st->tone_density, st->miny, st->maxy);
    g->ra = stroke_radius_mm(st, a.p) * rv.zoom;
    g->rb = stroke_radius_mm(st, b.p) * rv.zoom;
    if (!g->erase) {
        if (g->ra < min_radius_px) g->ra = min_radius_px;
        if (g->rb < min_radius_px) g->rb = min_radius_px;
    }
    float rmax = (g->ra > g->rb ? g->ra : g->rb) + 1.0f;
    g->x0 = (int)floorf((g->ax < g->bx ? g->ax : g->bx) - rmax);
    g->y0 = (int)floorf((g->ay < g->by ? g->ay : g->by) - rmax);
    g->x1 = (int)ceilf((g->ax > g->bx ? g->ax : g->bx) + rmax) + 1;
    g->y1 = (int)ceilf((g->ay > g->by ? g->ay : g->by) + rmax) + 1;
}

/*
 * How much of each pixel one segment (an anti-aliased "capsule" whose radius
 * changes from a to b) covers, 0..255, into a buffer whose first row is
 * canvas row oy. A pixel keeps the largest value it has received.
 */
static __thread int cov_w_tl; /* a render thread working on a picture wider than the canvas says so here */
#define COVW (cov_w_tl ? cov_w_tl : CW)
static void seg_cov(uint8_t *cov, int oy, const Seg *g, int cx0, int cy0, int cx1, int cy1)
{
    int x0 = g->x0 > cx0 ? g->x0 : cx0, y0 = g->y0 > cy0 ? g->y0 : cy0;
    int x1 = g->x1 < cx1 ? g->x1 : cx1, y1 = g->y1 < cy1 ? g->y1 : cy1;
    if (x0 >= x1 || y0 >= y1) return;

    float ax = g->ax, ay = g->ay, ra = g->ra, dr = g->rb - g->ra;
    float dx = g->bx - ax, dy = g->by - ay;
    float len2 = dx * dx + dy * dy;
    float inv = len2 > 1e-6f ? 1.0f / len2 : 0.0f;
    int thin_rule = !g->erase;
    const int cw = COVW;

    for (int y = y0; y < y1; y++) {
        uint8_t *row = cov + (size_t)(y - oy) * cw;
        float py = y + 0.5f - ay;
        for (int x = x0; x < x1; x++) {
            float px = x + 0.5f - ax;
            float t = (px * dx + py * dy) * inv;
            if (t < 0) t = 0; else if (t > 1) t = 1;
            float ex = px - t * dx, ey = py - t * dy;
            float r = ra + t * dr;
            float d2 = ex * ex + ey * ey;
            float ro = r + 0.5f;
            if (d2 >= ro * ro) continue;
            if (g->mod) { /* strongest along its middle, fading to nothing at its edge */
                float c = 1.0f - sqrtf(d2) / ro;
                c = c * c * (3.0f - 2.0f * c);
                unsigned v = (unsigned)(c * 255.0f + 0.5f);
                if (v > row[x]) row[x] = (uint8_t)v;
                continue;
            }
            if (g->pencil) { /* a pencil: the harder it was pressed here, the more opaque */
                float c = ro - sqrtf(d2);
                if (c > 1) c = 1;
                unsigned v = (unsigned)(c * (g->pa + t * (g->pb - g->pa)) * 255.0f + 0.5f);
                if (v > row[x]) row[x] = (uint8_t)v;
                continue;
            }
            float ri = r - 0.5f;
            if (ri > 0 && d2 <= ri * ri) { row[x] = 255; continue; } /* fully inside: no square root needed */
            float c = ro - sqrtf(d2);
            if (c > 1) c = 1;
            float thin = 2.0f * r; /* lines thinner than a pixel get lighter, not jagged */
            if (thin_rule && thin < 1 && c > thin) c = thin;
            unsigned v = (unsigned)(c * 255.0f + 0.5f);
            if (v > row[x]) row[x] = (uint8_t)v;
        }
    }
}

/*
 * How much of each pixel a filled shape covers, into the same kind of buffer
 * as seg_cov. The outline (n points as x, y pairs, closed automatically) is
 * cut by four evenly spaced lines per pixel row; between the crossings the
 * shape is inside. Where an outline crosses itself, everything it encloses
 * counts as inside.
 */
typedef struct { float x; int dir; } Cross;
static int cross_cmp(const void *a, const void *b)
{
    float d = ((const Cross *)a)->x - ((const Cross *)b)->x;
    return d < 0 ? -1 : d > 0 ? 1 : 0;
}

static __thread int poly_part_tl; /* if not 0: the shape covers only so much of what it lies on, 1..256 (a piece of a line that is not pressed fully opaque) */
static void poly_cov(uint8_t *cov, int oy, const float *xy, int n, int cx0, int cy0, int cx1, int cy1)
{
    if (n < 3 || cx0 >= cx1 || cy0 >= cy1) return;
    /* only the edges that pass through these rows matter */
    typedef struct { float x0, y0, x1, y1; } Edge;
    Edge *ed = malloc((size_t)n * sizeof(Edge));
    Cross *cr = malloc((size_t)n * sizeof(Cross));
    int *acc = calloc((size_t)(cx1 - cx0), sizeof(int));
    int ne = 0;
    if (!ed || !cr || !acc) { free(ed); free(cr); free(acc); return; }
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        Edge e = { xy[2 * i], xy[2 * i + 1], xy[2 * j], xy[2 * j + 1] };
        float lo = e.y0 < e.y1 ? e.y0 : e.y1, hi = e.y0 < e.y1 ? e.y1 : e.y0;
        if (hi <= (float)cy0 || lo >= (float)cy1 || e.y0 == e.y1) continue;
        ed[ne++] = e;
    }
    for (int y = cy0; y < cy1 && ne > 0; y++) {
        int used0 = cx1, used1 = cx0;
        for (int sub = 0; sub < 4; sub++) {
            float sy = y + (sub + 0.5f) * 0.25f;
            int nc = 0;
            for (int i = 0; i < ne; i++) {
                const Edge *e = &ed[i];
                int dir;
                if (e->y0 <= sy && e->y1 > sy) dir = 1;
                else if (e->y1 <= sy && e->y0 > sy) dir = -1;
                else continue;
                cr[nc].x = e->x0 + (sy - e->y0) * (e->x1 - e->x0) / (e->y1 - e->y0);
                cr[nc++].dir = dir;
            }
            if (nc < 2) continue;
            qsort(cr, (size_t)nc, sizeof(Cross), cross_cmp);
            int wind = 0;
            for (int i = 0; i < nc - 1; i++) {
                wind += cr[i].dir;
                if (wind == 0) continue;
                float xa = cr[i].x, xb = cr[i + 1].x; /* inside from xa to xb */
                if (xa < (float)cx0) xa = (float)cx0;
                if (xb > (float)cx1) xb = (float)cx1;
                if (xb <= xa) continue;
                int ia = (int)floorf(xa), ib = (int)floorf(xb);
                if (ib >= cx1) ib = cx1 - 1;
                if (ia == ib) {
                    acc[ia - cx0] += (int)((xb - xa) * 64.0f);
                } else {
                    acc[ia - cx0] += (int)(((float)(ia + 1) - xa) * 64.0f);
                    for (int x = ia + 1; x < ib; x++) acc[x - cx0] += 64;
                    acc[ib - cx0] += (int)((xb - (float)ib) * 64.0f);
                }
                if (ia < used0) used0 = ia;
                if (ib + 1 > used1) used1 = ib + 1;
            }
        }
        uint8_t *row = cov + (size_t)(y - oy) * COVW;
        for (int x = used0; x < used1; x++) {
            int v = acc[x - cx0];
            acc[x - cx0] = 0;
            if (v > 255) v = 255;
            if (poly_part_tl) v = (v * poly_part_tl) >> 8;
            if (v > row[x]) row[x] = (uint8_t)v;
        }
    }
    free(ed);
    free(cr);
    free(acc);
}

/* the outline of a filled shape in pixels of the render view, with needless points left out; returns the
   number of points written (xy must have room for 2 * s->n floats) and the pixel bounding box */
static int poly_points(const Stroke *s, float *xy, int *bx0, int *by0, int *bx1, int *by1)
{
    int n = 0;
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    for (int k = 0; k < s->n; k++) {
        float x = rv_px(s->pts[k].x, s->pts[k].y), y = rv_py(s->pts[k].x, s->pts[k].y);
        if (n > 0 && k != s->n - 1) {
            float dx = x - xy[2 * n - 2], dy = y - xy[2 * n - 1];
            if (dx * dx + dy * dy < 0.5f) continue; /* closer than 0.7 pixels to the last one kept */
        }
        xy[2 * n] = x;
        xy[2 * n + 1] = y;
        n++;
        if (x < minx) minx = x;
        if (y < miny) miny = y;
        if (x > maxx) maxx = x;
        if (y > maxy) maxy = y;
    }
    *bx0 = (int)floorf(minx); *by0 = (int)floorf(miny);
    *bx1 = (int)ceilf(maxx) + 1; *by1 = (int)ceilf(maxy) + 1;
    return n;
}

static inline uint32_t div255(uint32_t x) { return (x + 1 + (x >> 8)) >> 8; }

/* a layer pixel after ink of the given colour and opacity covers c/255 of it */
static inline uint32_t px_ink(uint32_t d, uint32_t color, int alpha, int c)
{
    uint32_t a = ((uint32_t)c * (uint32_t)alpha) >> 8;
    if (a == 0) return d;
    if (a >= 255) return 0xff000000u | color;
    uint32_t ia = 255 - a;
    uint32_t A = a + div255((d >> 24) * ia);
    uint32_t R = div255(((color >> 16) & 0xff) * a + ((d >> 16) & 0xff) * ia);
    uint32_t G = div255(((color >> 8) & 0xff) * a + ((d >> 8) & 0xff) * ia);
    uint32_t B = div255((color & 0xff) * a + (d & 0xff) * ia);
    return (A << 24) | (R << 16) | (G << 8) | B;
}

/*
 * Ink of a halftone on a layer pixel. The dots of a tone stand at fixed places on the page, so two strokes of the
 * same tone that overlap print the same dots: the place gets no darker. Seen from far the dots are too fine to show
 * and are drawn as an even grey, and laid one over the other that grey would add up, each stroke showing darker
 * where it crosses another. So where the pixel already holds ink of this colour, the stronger of the two stays.
 */
static inline uint32_t px_tone(uint32_t d, uint32_t color, int c)
{
    uint32_t da = d >> 24;
    if (c <= 0) return d;
    if (da) {
        int r = (int)((d >> 16) & 0xff) - (int)div255(((color >> 16) & 0xff) * da);
        int g = (int)((d >> 8) & 0xff) - (int)div255(((color >> 8) & 0xff) * da);
        int b = (int)(d & 0xff) - (int)div255((color & 0xff) * da);
        if (r >= -2 && r <= 2 && g >= -2 && g <= 2 && b >= -2 && b <= 2) /* the same ink */
            return da >= (uint32_t)c ? d : px_ink(0, color, 256, c);
    }
    return px_ink(d, color, 256, c);
}

/* ink of a blend on a layer pixel: its colour and opacity are those of the place between the blend's two ends.
   The steps between two neighbouring shades are broken up by a fine pattern, so a wide blend shows no bands. */
static inline uint32_t px_grad(uint32_t d, const Seg *g, int x, int y, int c)
{
    static const uint8_t pat[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
    float px = x + 0.5f - g->gax, py = y + 0.5f - g->gay;
    float t = g->grad == 1 ? (px * g->gdx + py * g->gdy) * g->ginv : sqrtf(px * px + py * py) * g->ginv;
    if (t < 0) t = 0; else if (t > 1) t = 1;
    float dth = (pat[(y & 3) * 4 + (x & 3)] + 0.5f) / 16.0f;
    int al = (int)(g->alpha + (g->alpha2 - g->alpha) * t + dth);
    uint32_t col = g->color;
    if (g->color2 != col) {
        int r0 = (col >> 16) & 0xff, g0 = (col >> 8) & 0xff, b0 = col & 0xff;
        int r1 = (g->color2 >> 16) & 0xff, g1 = (g->color2 >> 8) & 0xff, b1 = g->color2 & 0xff;
        int r = (int)(r0 + (r1 - r0) * t + dth), gg = (int)(g0 + (g1 - g0) * t + dth), b = (int)(b0 + (b1 - b0) * t + dth);
        col = ((uint32_t)(r > 255 ? 255 : r) << 16) | ((uint32_t)(gg > 255 ? 255 : gg) << 8) | (uint32_t)(b > 255 ? 255 : b);
    }
    return px_ink(d, col, al > 256 ? 256 : al, c);
}

/* a picture's colour on a layer pixel: read from the copy chosen, between its four nearest points */
static inline uint32_t px_pic(uint32_t d, const Seg *g, int x, int y, int c)
{
    const PicMap *pm = g->pic;
    const Pic *p = pm->p;
    float fx = x + 0.5f - pm->ox, fy = y + 0.5f - pm->oy;
    float wq = pm->m[6] * fx + pm->m[7] * fy + pm->m[8];
    if (fabsf(wq) < 1e-12f) return d;
    float u = (pm->m[0] * fx + pm->m[1] * fy + pm->m[2]) / wq, v = (pm->m[3] * fx + pm->m[4] * fy + pm->m[5]) / wq;
    int L = pm->lv, w = p->w[L], h = p->h[L];
    if (u < 0) u = 0; else if (u > 1) u = 1;
    if (v < 0) v = 0; else if (v > 1) v = 1;
    float sx = u * w - 0.5f, sy = v * h - 0.5f;
    int x0 = (int)floorf(sx), y0 = (int)floorf(sy);
    int ax = (int)((sx - x0) * 256), ay = (int)((sy - y0) * 256), x1 = x0 + 1, y1 = y0 + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y1 > h - 1) y1 = h - 1;
    if (x0 > x1) x0 = x1;
    if (y0 > y1) y0 = y1;
    const uint32_t *px = p->px[L];
    uint32_t q[4] = { px[(size_t)y0 * w + x0], px[(size_t)y0 * w + x1], px[(size_t)y1 * w + x0], px[(size_t)y1 * w + x1] };
    int wt[4] = { (256 - ax) * (256 - ay), ax * (256 - ay), (256 - ax) * ay, ax * ay }; /* together 65536 */
    uint32_t a = 0, r = 0, gg = 0, b = 0;
    for (int i = 0; i < 4; i++) { /* weighed by how opaque each is, so that nothing clear lends its colour */
        uint32_t qa = q[i] >> 24, k = (uint32_t)wt[i] >> 4; /* together 4096 */
        a += qa * k;
        r += ((q[i] >> 16) & 0xff) * qa * k >> 8;
        gg += ((q[i] >> 8) & 0xff) * qa * k >> 8;
        b += (q[i] & 0xff) * qa * k >> 8;
    }
    if (a < 4096) return d;
    uint32_t an = a >> 8; /* a / 256: the colours were kept as colour * opacity / 256 */
    r /= an; gg /= an; b /= an;
    uint32_t col = ((r > 255 ? 255 : r) << 16) | ((gg > 255 ? 255 : gg) << 8) | (b > 255 ? 255 : b);
    return px_ink(d, col, (int)((a >> 12) * 256 / 255), c);
}

/* a layer pixel after the eraser has covered c/255 of it */
static inline uint32_t px_erase(uint32_t d, int c)
{
    if (d == 0 || c >= 255) return 0;
    uint32_t k = 255 - (uint32_t)c;
    return (div255((d >> 24) * k) << 24) | (div255(((d >> 16) & 0xff) * k) << 16) |
           (div255(((d >> 8) & 0xff) * k) << 8) | div255((d & 0xff) * k);
}

/* a layer pixel made more see-through: op is 0..255 */
static inline uint32_t px_fade(uint32_t l, int op)
{
    uint32_t k = (uint32_t)op;
    return (div255((l >> 24) * k) << 24) | (div255(((l >> 16) & 0xff) * k) << 16) |
           (div255(((l >> 8) & 0xff) * k) << 8) | div255((l & 0xff) * k);
}

/* a layer pixel laid over a solid background pixel */
static inline uint32_t px_over(uint32_t l, uint32_t bg)
{
    uint32_t a = l >> 24;
    if (a == 0) return bg;
    if (a == 255) return l;
    uint32_t ia = 255 - a;
    uint32_t R = ((l >> 16) & 0xff) + div255(((bg >> 16) & 0xff) * ia);
    uint32_t G = ((l >> 8) & 0xff) + div255(((bg >> 8) & 0xff) * ia);
    uint32_t B = (l & 0xff) + div255((bg & 0xff) * ia);
    if (R > 255) R = 255;
    if (G > 255) G = 255;
    if (B > 255) B = 255;
    return 0xff000000u | (R << 16) | (G << 8) | B;
}

/*
 * Halftone: ink that is a pattern of round dots instead of solid. The dots
 * sit on a grid turned by 45 degrees and are worked out from the position
 * on the page, so they are sharp at any zoom and need no storage. Given how
 * much of a pixel the stroke covers (c, 0..255) this returns how much of it
 * is actually inked. When the dots get too small to show on screen, the
 * tone fades into an even grey of the same density instead of flickering.
 */
/* the scattered tones repeat after so many of their cells, so that a PDF can hold them as a repeating pattern */
static inline int tone_wrap(int i, int w) { i %= w; return i < 0 ? i + w : i; }

static inline uint32_t tone_hash(int x, int y)
{
    uint32_t h = (uint32_t)x * 0x9E3779B1u ^ (uint32_t)y * 0x85EBCA77u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h;
}

/* how much of a pixel a line w mm wide covers, d mm from its middle */
static inline float tone_line(float d, float w, float zoom)
{
    float ww = w * zoom, t = ww * 0.5f - d * zoom + 0.5f;
    if (ww > 1) ww = 1;
    return t < 0 ? 0 : t > ww ? ww : t;
}

/* the same for a round spot of radius r mm, d mm from its middle */
static inline float tone_spot(float d, float r, float zoom)
{
    float t = (r - d) * zoom + 0.5f, top = 2 * r * zoom;
    if (top > 1) top = 1;
    return t < 0 ? 0 : t > top ? top : t;
}

/* the patterns other than even dots; mx, my is the place on the page in mm; returns the share inked, 0..1 */
static float tone_pattern(float mx, float my, const Seg *g, float zoom)
{
    float p = g->tone_pitch, t = 0, dens = g->tone_density, feat = p;
    switch (g->tone_kind) {
    case 1: case 2: { /* dots that shrink from the top of the shape to its bottom, or the other way */
        float u = g->gy1 > g->gy0 ? (my - g->gy0) / (g->gy1 - g->gy0) : 0;
        u = u < 0 ? 0 : u > 1 ? 1 : u;
        dens *= g->tone_kind == 1 ? 1 - u : u;
        if (dens < 0.004f) return 0;
        float inv = 0.70710678f / p, a = (mx + my) * inv, b = (mx - my) * inv;
        float fa = a - floorf(a + 0.5f), fb = b - floorf(b + 0.5f);
        t = tone_spot(sqrtf(fa * fa + fb * fb) * p, p * sqrtf(dens / 3.14159265f), zoom);
        break;
    }
    case 3: { /* lines crossing each other */
        float w = p * dens * 0.5f, a = (mx + my) * 0.70710678f / p, b = (mx - my) * 0.70710678f / p;
        float t1 = tone_line(fabsf(a - floorf(a + 0.5f)) * p, w, zoom), t2 = tone_line(fabsf(b - floorf(b + 0.5f)) * p, w, zoom);
        t = t1 > t2 ? t1 : t2;
        break;
    }
    case 4: { /* patches of short lines, each patch running its own way (the grid of patches is turned a little) */
        float rx = mx * 0.93969f + my * 0.34202f, ry = -mx * 0.34202f + my * 0.93969f;
        int ci = (int)floorf(rx / p), cj = (int)floorf(ry / p);
        int wi = tone_wrap(ci, 16), wj = tone_wrap(cj, 16);
        int k = (wi + 2 * wj + (int)(tone_hash(wi, wj) & 1)) & 3;
        float sp = p / 6.0f, dg = p / 4.0f; /* level and upright lines six to a patch; slanted ones so that they meet its edges */
        if (k == 0 || k == 2) {
            float a = (k == 0 ? rx : ry) / sp;
            t = tone_line(fabsf(a - floorf(a + 0.5f)) * sp, sp * dens, zoom);
        } else {
            float a = (k == 1 ? rx + ry : rx - ry) / dg;
            t = tone_line(fabsf(a - floorf(a + 0.5f)) * dg * 0.70710678f, sp * dens, zoom);
        }
        feat = sp;
        break;
    }
    case 5: { /* rope: rows of slanted lines, leaning the other way in every second row */
        int j = (int)floorf(my / p);
        float sp = p * 0.32f, lean = (j & 1) ? 0.6f : -0.6f;
        float a = (mx + lean * (my - j * p)) / sp;
        t = tone_line(fabsf(a - floorf(a + 0.5f)) * sp * 0.857f, sp * dens, zoom);
        feat = sp;
        break;
    }
    case 6: { /* sparkles: stars with four points, here and there, and small dots between them */
        int ci = (int)floorf(mx / p), cj = (int)floorf(my / p), wi = tone_wrap(ci, 16), wj = tone_wrap(cj, 16);
        uint32_t h = tone_hash(wi, wj);
        float r1 = (h & 0xff) / 255.0f, r2 = ((h >> 8) & 0xff) / 255.0f, r3 = ((h >> 16) & 0xff) / 255.0f;
        if ((h >> 24) & 3) {
            float R = p * (0.14f + 0.30f * r1), room = p * 0.5f - R;
            float dx = fabsf(mx - (ci + 0.5f) * p - (r2 * 2 - 1) * room), dy = fabsf(my - (cj + 0.5f) * p - (r3 * 2 - 1) * room);
            float q = sqrtf(dx) + sqrtf(dy), f = (R - q * q) * zoom * 0.7f + 0.5f;
            t = f < 0 ? 0 : f > 1 ? 1 : f;
        }
        h = tone_hash(wi + 7919, wj - 104729);
        if (h & 1) {
            float r = p * 0.035f, room = p * 0.5f - r;
            float dx = mx - (ci + 0.5f) * p - (((h >> 8) & 0xff) / 127.5f - 1) * room, dy = my - (cj + 0.5f) * p - (((h >> 16) & 0xff) / 127.5f - 1) * room;
            float f = tone_spot(sqrtf(dx * dx + dy * dy), r, zoom);
            if (f > t) t = f;
        }
        return t;
    }
    case 7: { /* bubbles: rings of many sizes, some small ones filled */
        int ci = (int)floorf(mx / p), cj = (int)floorf(my / p);
        uint32_t h = tone_hash(tone_wrap(ci, 16), tone_wrap(cj, 16));
        float r1 = (h & 0xff) / 255.0f, r2 = ((h >> 8) & 0xff) / 255.0f, r3 = ((h >> 16) & 0xff) / 255.0f;
        float R = p * (0.10f + 0.34f * r1 * r1), room = p * 0.5f - R - 0.1f;
        float dx = mx - (ci + 0.5f) * p - (r2 * 2 - 1) * room, dy = my - (cj + 0.5f) * p - (r3 * 2 - 1) * room;
        float d = sqrtf(dx * dx + dy * dy);
        if (((h >> 24) & 7) == 0) return tone_spot(d, R * 0.5f, zoom);
        return tone_line(fabsf(d - R), 0.18f, zoom);
    }
    default: { /* splatter: specks of ink, most of them small, a few large */
        for (int lvl = 0; lvl < 2; lvl++) {
            float s = lvl ? p * 6.0f : p;
            int ci = (int)floorf(mx / s), cj = (int)floorf(my / s);
            uint32_t h = tone_hash(tone_wrap(ci, lvl ? 16 : 96) + lvl * 31337, tone_wrap(cj, lvl ? 16 : 96));
            if (((h >> 24) & 0xff) > (lvl ? 110u : 120u)) continue;
            float r1 = (h & 0xff) / 255.0f, r2 = ((h >> 8) & 0xff) / 255.0f, r3 = ((h >> 16) & 0xff) / 255.0f;
            float r = s * (lvl ? 0.07f + 0.17f * r1 * r1 : 0.05f + 0.33f * r1 * r1 * r1), room = s * 0.5f - r;
            float dx = mx - (ci + 0.5f) * s - (r2 * 2 - 1) * room, dy = my - (cj + 0.5f) * s - (r3 * 2 - 1) * room;
            float f = tone_spot(sqrtf(dx * dx + dy * dy), r, zoom);
            if (f > t) t = f;
        }
        return t;
    }
    }
    float px = feat * zoom; /* too fine to show: an even grey of the same density */
    if (px < 3.0f) {
        float k = (px - 1.5f) / 1.5f;
        if (k < 0) k = 0;
        t = dens + (t - dens) * k;
    }
    return t;
}

static inline int tone_cov(int c, int x, int y, const Seg *g, View v)
{
    float mx = v.cx + (x + 0.5f - CW * 0.5f) / v.zoom, my = v.cy + (y + 0.5f - CH * 0.5f) / v.zoom;
    if (v.rot != 0) { /* the page is turned: the pattern turns with it */
        float dx = x + 0.5f - CW * 0.5f, dy = y + 0.5f - CH * 0.5f;
        mx = v.cx + (dx * v.co + dy * v.si) / v.zoom;
        my = v.cy + (-dx * v.si + dy * v.co) / v.zoom;
    }
    if (g->tone_kind) return (int)((float)c * tone_pattern(mx, my, g, v.zoom) + 0.5f);
    float inv = 0.70710678f / g->tone_pitch;
    float a = (mx + my) * inv, b = (mx - my) * inv;
    float fa = a - floorf(a + 0.5f), fb = b - floorf(b + 0.5f);
    float dist = sqrtf(fa * fa + fb * fb) * g->tone_pitch; /* mm to the nearest dot centre */
    float t = (g->tone_r - dist) * v.zoom + 0.5f;
    if (t < 0) t = 0; else if (t > 1) t = 1;
    float px = g->tone_pitch * v.zoom; /* screen pixels from dot to dot */
    if (px < 3.0f) {
        float k = (px - 1.5f) / 1.5f;
        if (k < 0) k = 0;
        t = g->tone_density + (t - g->tone_density) * k;
    }
    return (int)((float)c * t + 0.5f);
}

#define PAPER (0xff000000u | (paper_force ? 0u : PAPER_RGB))
#define DESK 0xff4a4a4au

/* how much of a pixel of the picture lies on the page, 0..255, in a view that is turned */
static inline int page_cov(int x, int y, View v)
{
    float dx = x + 0.5f - CW * 0.5f, dy = y + 0.5f - CH * 0.5f;
    float u = (dx * v.co + dy * v.si) / v.zoom + v.cx, w = (-dx * v.si + dy * v.co) / v.zoom + v.cy;
    float d = u < PAGE_W_MM - u ? u : PAGE_W_MM - u, e = w < PAGE_H_MM - w ? w : PAGE_H_MM - w;
    d = (e < d ? e : d) * v.zoom + 0.5f;
    return d <= 0 ? 0 : d >= 1 ? 255 : (int)(d * 255.0f);
}

/* a pixel of the page, c, as far as it lies on the page: the rest of it is desk */
static inline uint32_t desk_mix(uint32_t c, int m)
{
    if (m >= 255) return c;
    if (m <= 0) return DESK;
    uint32_t k = 255 - (uint32_t)m;
    return 0xff000000u | (div255(((c >> 16) & 0xff) * m + 0x4a * k) << 16) | (div255(((c >> 8) & 0xff) * m + 0x4a * k) << 8) |
           div255((c & 0xff) * m + 0x4a * k);
}

/* what a pixel of the page looks like: all shown layers over the paper */
static inline uint32_t compose_px(size_t o)
{
    uint32_t c = PAPER;
    for (int z = 0; z < shown_nz; z++) {
        const uint32_t *l = layers[shown_z_id[z]];
        if (l && l[o]) c = px_over(shown_z_op[z] == 255 ? l[o] : px_fade(l[o], shown_z_op[z]), c);
    }
    return c;
}

/* the same for the pixel at x, y of the shown picture, where the page may be turned and end within the pixel */
static inline uint32_t page_px(size_t o, int x, int y)
{
    if (shown.rot == 0) return compose_px(o);
    int m = page_cov(x, y, shown);
    return m ? desk_mix(compose_px(o), m) : DESK;
}

static void live_mod_reset(void);
/* forget what is known about the stroke being drawn (the view was rendered afresh) */
static void live_reset(void)
{
    for (int y = cc_y0; y < cc_y1; y++) memset(cur_cov + (size_t)y * CW + cc_x0, 0, (size_t)(cc_x1 - cc_x0));
    cc_x0 = CW; cc_y0 = CH; cc_x1 = 0; cc_y1 = 0;
    base_valid = 0;
    live_mod_reset();
}

/* the stroke that was being drawn is complete: it becomes part of the base */
static void live_commit(void)
{
    for (int y = cc_y0; y < cc_y1; y++) {
        size_t o = (size_t)y * CW + cc_x0, n = (size_t)(cc_x1 - cc_x0);
        if (base_valid) memcpy(layer_base + o, layers[base_layer] + o, n * 4);
        memset(cur_cov + o, 0, n);
    }
    cc_x0 = CW; cc_y0 = CH; cc_x1 = 0; cc_y1 = 0;
    live_mod_reset();
}

/*
 * What a brush leaves between two points of a line, for the view rv, in
 * pixels: round lines (from a to b, a radius at each end) and four-cornered
 * filled shapes. k is the number of the line's point that b is; the dots of
 * the dot brush are made from it, so they fall the same way every time.
 */
typedef struct { int quad; float ax, ay, ra, bx, by, rb, q[8]; } Piece;
#define PIECES_MAX 24

static uint32_t br_hash(uint32_t x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return x; }
static float br_rnd(uint32_t *s) { *s = br_hash(*s + 0x9e3779b9U); return (float)(*s >> 8) * (1.0f / 16777216.0f); }

static void piece_line(Piece *p, float ax, float ay, float ra, float bx, float by, float rb)
{
    p->quad = 0;
    p->ax = ax; p->ay = ay; p->ra = ra; p->bx = bx; p->by = by; p->rb = rb;
}

/*
 * A brush of one's own may let its line swell at the start and thin out at the end. For that, how far along the
 * line each of its points lies is counted up, for one line at a time (they are asked for point after point).
 * A line still being drawn has no end yet: it thins out once the pen is lifted.
 */
static Stroke *cur;
static const Pt *tp_pts;
static Pt tp_first, tp_last;
static int tp_n, tp_cap;
static float *tp_len;
static void taper_at(const Stroke *st, Pt a, int k, float *fa, float *fb)
{
    static const float mul[4] = { 0, 3, 8, 20 }; /* so many widths of the line */
    *fa = *fb = 1;
    if (k < 0 || k >= st->n) return;
    if (st->pts != tp_pts || st->n < tp_n || tp_n < 1 || memcmp(&st->pts[0], &tp_first, sizeof(Pt)) || memcmp(&st->pts[tp_n - 1], &tp_last, sizeof(Pt))) tp_n = 0;
    if (st->n > tp_cap) {
        float *nl = realloc(tp_len, (size_t)(st->n + 256) * sizeof(float));
        if (!nl) return;
        tp_len = nl;
        tp_cap = st->n + 256;
    }
    for (int i = tp_n; i < st->n; i++) {
        float dx = i ? st->pts[i].x - st->pts[i - 1].x : 0, dy = i ? st->pts[i].y - st->pts[i - 1].y : 0;
        tp_len[i] = i ? tp_len[i - 1] + sqrtf(dx * dx + dy * dy) : 0;
    }
    tp_pts = st->pts; tp_n = st->n; tp_first = st->pts[0]; tp_last = st->pts[st->n - 1];
    float total = tp_len[st->n - 1], in = st->width * mul[ob_get(st->brush, OB_TIN)], out = st == cur ? 0 : st->width * mul[ob_get(st->brush, OB_TOUT)];
    if (st != cur && in + out > total) { float c = total / (in + out); in *= c; out *= c; } /* a short line: both shorter */
    float db = tp_len[k], da = db - sqrtf((st->pts[k].x - a.x) * (st->pts[k].x - a.x) + (st->pts[k].y - a.y) * (st->pts[k].y - a.y));
    for (int e = 0; e < 2; e++) {
        float d = e ? db : da, f = 1, t;
        if (in > 0 && d < in) { t = d < 0 ? 0 : d / in; f = t * (2 - t); }
        if (out > 0 && total - d < out) { t = (total - d) / out; t = t < 0 ? 0 : t * (2 - t); if (t < f) f = t; }
        if (e) *fb = f; else *fa = f;
    }
}

/* what a brush of one's own leaves between two points (see brush_pieces, which this is part of) */
static int own_pieces(const Stroke *st, Pt a, Pt b, int k, Piece *out, float ax, float ay, float ra, float bx, float by, float rb, float mn)
{
    const int c = st->brush, tip = ob_get(c, OB_TIP), npt = ob_get(c, OB_POINTS) + 1, scat = ob_get(c, OB_SCAT);
    int n = 0;
    if (ob_get(c, OB_TIN) || ob_get(c, OB_TOUT)) {
        float fa, fb;
        taper_at(st, a, k, &fa, &fb);
        ra *= fa; rb *= fb;
    }
    if (scat) { /* dots scattered over the width of the line, as the dot brush leaves them */
        static const float dens[4] = { 0, 1.5f, 3.0f, 6.0f }, far[3] = { 0.35f, 0.60f, 0.85f };
        uint32_t sd = br_hash((uint32_t)k * 2654435761U + 12345U);
        float R = (ra + rb) * 0.5f, Rmm = R / rv.zoom, len = sqrtf((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
        float e = len * dens[scat] / (Rmm > 0.5f ? Rmm : 0.5f), least = mn > 0.35f ? mn : 0.35f, reach = far[ob_get(c, OB_STRAY)];
        if (k == 0) e = 2;
        int cnt = (int)e;
        if (br_rnd(&sd) < e - (float)cnt) cnt++;
        if (cnt > PIECES_MAX) cnt = PIECES_MAX;
        for (int i = 0; i < cnt; i++) {
            float t = br_rnd(&sd), ang = br_rnd(&sd) * 6.2831853f + rv.rot, d = sqrtf(br_rnd(&sd)) * R * reach;
            float r = R * (0.10f + 0.22f * br_rnd(&sd));
            float x = ax + (bx - ax) * t + d * cosf(ang), y = ay + (by - ay) * t + d * sinf(ang);
            piece_line(&out[n++], x, y, r < least ? least : r, x, y, r < least ? least : r);
        }
        return n;
    }
    if (npt == 1 && tip == 0) { /* the round pen */
        piece_line(&out[0], ax, ay, ra < mn ? mn : ra, bx, by, rb < mn ? mn : rb);
        return 1;
    }
    /* how the tip is held: across the screen it runs from -n to n */
    float th = ob_get(c, OB_ANGLE) * (3.14159265f / 12.0f), nx = cosf(th), ny = -sinf(th);
    if (rv.rot != 0) { /* held to the page, not to the screen */
        float tx = nx * rv.co - ny * rv.si, ty = nx * rv.si + ny * rv.co;
        nx = tx; ny = ty;
    }
    if (npt > 1) { /* several points side by side */
        static const float thick[4] = { 0.10f, 0.18f, 0.30f, 0.30f };
        float pr = thick[ob_get(c, OB_PSIZE)], least = mn > 0.4f ? mn : 0.4f, ta = ra * pr, tb = rb * pr;
        for (int i = 0; i < npt; i++) {
            float o = (-1.0f + 2.0f * i / (npt - 1)) * (1.0f - pr);
            piece_line(&out[n++], ax + nx * ra * o, ay + ny * ra * o, ta < least ? least : ta,
                       bx + nx * rb * o, by + ny * rb * o, tb < least ? least : tb);
        }
        return n;
    }
    /* a flat tip with round ends: what its middle line sweeps over between the two points, and around that the
       tip itself at b (at a it was laid down as the piece before) and the ways its two ends went */
    static const float round_[5] = { 1, 0.60f, 0.35f, 0.15f, 0.04f };
    float fr = round_[tip], least = mn > 0.5f ? mn : 0.5f, ta = ra * fr, tb = rb * fr;
    if (ta < least) ta = least;
    if (tb < least) tb = least;
    float ha = ra > ta ? ra - ta : 0, hb = rb > tb ? rb - tb : 0;
    float dx = bx - ax, dy = by - ay, len = sqrtf(dx * dx + dy * dy), across = 0;
    if (len > 1e-4f) {
        float e = (ra > rb ? ra : rb) * 0.15f;
        if (e > 0.1f * rv.zoom) e = 0.1f * rv.zoom;
        if (e < 0.5f) e = 0.5f;
        dx /= len; dy /= len;
        across = fabsf(dx * ny - dy * nx);
        float sg = (dx * -ny + dy * nx) < 0 ? -1.0f : 1.0f, mx = -ny * sg * e, my = nx * sg * e;
        Piece *p = &out[n++];
        p->quad = 1;
        p->q[0] = ax - mx - nx * ha; p->q[1] = ay - my - ny * ha;
        p->q[2] = ax - mx + nx * ha; p->q[3] = ay - my + ny * ha;
        p->q[4] = bx + mx + nx * hb; p->q[5] = by + my + ny * hb;
        p->q[6] = bx + mx - nx * hb; p->q[7] = by + my - ny * hb;
    }
    if (tip < 4 || across * (ra > rb ? ra : rb) < 2 * (ta > tb ? ta : tb)) {
        if (k <= 1) piece_line(&out[n++], ax - nx * ha, ay - ny * ha, ta, ax + nx * ha, ay + ny * ha, ta);
        piece_line(&out[n++], bx - nx * hb, by - ny * hb, tb, bx + nx * hb, by + ny * hb, tb);
    }
    if (tip < 4 && len > 1e-4f) {
        piece_line(&out[n++], ax - nx * ha, ay - ny * ha, ta, bx - nx * hb, by - ny * hb, tb);
        piece_line(&out[n++], ax + nx * ha, ay + ny * ha, ta, bx + nx * hb, by + ny * hb, tb);
    }
    return n;
}

static int brush_pieces(const Stroke *st, Pt a, Pt b, int k, Piece *out)
{
    int brush = (st->erase_r > 0 || st->fill || st->brush < 0 || (st->brush >= BRUSHES && !brush_own(st->brush))) ? BR_ROUND : st->brush, n = 0;
    float ax = rv_px(a.x, a.y), ay = rv_py(a.x, a.y), bx = rv_px(b.x, b.y), by = rv_py(b.x, b.y);
    float ra = stroke_radius_mm(st, a.p) * rv.zoom, rb = stroke_radius_mm(st, b.p) * rv.zoom;
    float mn = st->erase_r > 0 ? 0 : min_radius_px;
    if (brush_own(brush)) return own_pieces(st, a, b, k, out, ax, ay, ra, bx, by, rb, mn);
    if (brush_mod(brush)) { /* as wide as it is set, whatever the pressure */
        ra = rb = stroke_radius_mm(st, 1.0f) * rv.zoom;
        brush = BR_ROUND;
    }
    if (brush == BR_PENCIL) { /* its width hardly follows the pressure: that makes it darker instead */
        float full = stroke_radius_mm(st, 1.0f) * rv.zoom;
        ra = full * (0.8f + 0.2f * a.p); rb = full * (0.8f + 0.2f * b.p);
        brush = BR_ROUND;
    }
    if (brush == BR_ROUND) {
        piece_line(&out[0], ax, ay, ra < mn ? mn : ra, bx, by, rb < mn ? mn : rb);
        return 1;
    }
    if (brush == BR_DOTS) {
        /* dots scattered over the width of the line: about as many per mm as cover a third of it */
        uint32_t sd = br_hash((uint32_t)k * 2654435761U + 12345U);
        float R = (ra + rb) * 0.5f, Rmm = R / rv.zoom, len = sqrtf((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
        float e = len * 3.0f / (Rmm > 0.5f ? Rmm : 0.5f), least = mn > 0.35f ? mn : 0.35f;
        if (k == 0) e = 2;
        int cnt = (int)e;
        if (br_rnd(&sd) < e - (float)cnt) cnt++;
        if (cnt > PIECES_MAX) cnt = PIECES_MAX;
        for (int i = 0; i < cnt; i++) {
            float t = br_rnd(&sd), ang = br_rnd(&sd) * 6.2831853f + rv.rot, d = sqrtf(br_rnd(&sd)) * R * 0.85f;
            float r = R * (0.10f + 0.22f * br_rnd(&sd));
            float x = ax + (bx - ax) * t + d * cosf(ang), y = ay + (by - ay) * t + d * sinf(ang);
            piece_line(&out[n++], x, y, r < least ? least : r, x, y, r < least ? least : r);
        }
        return n;
    }
    /* how the nib is held: across the screen it runs from -n to n */
    int level = brush == BR_LEVEL || brush == BR_RAKE_LEVEL, upright = brush == BR_UPRIGHT || brush == BR_RAKE_UPRIGHT;
    float nx = level ? 1.0f : upright ? 0.0f : 0.70710678f;
    float ny = level ? 0.0f : upright ? 1.0f : -0.70710678f;
    if (rv.rot != 0) { /* the nib is held to the page, not to the screen */
        float tx = nx * rv.co - ny * rv.si, ty = nx * rv.si + ny * rv.co;
        nx = tx; ny = ty;
    }
    if (brush == BR_RAKE || brush == BR_RAKE_LEVEL || brush == BR_RAKE_UPRIGHT) { /* five fine points side by side */
        float least = mn > 0.4f ? mn : 0.4f, ta = ra * 0.10f, tb = rb * 0.10f;
        for (int i = -2; i <= 2; i++) {
            float o = i * 0.44f;
            piece_line(&out[n++], ax + nx * ra * o, ay + ny * ra * o, ta < least ? least : ta,
                       bx + nx * rb * o, by + ny * rb * o, tb < least ? least : tb);
        }
        return n;
    }
    /* a flat nib: what it sweeps over between the two points, made a touch longer at both ends so that no seam shows
       between one piece and the next. Where the line runs along the nib there is next to nothing to sweep over: there
       the nib itself is laid down, as a fine line. */
    float t = (ra > rb ? ra : rb) * 0.04f, least = mn > 0.5f ? mn : 0.5f;
    if (t < least) t = least;
    float sa = ra > t ? ra - t : 0, sb = rb > t ? rb - t : 0; /* the nib's round ends stay within its length */
    float dx = bx - ax, dy = by - ay, len = sqrtf(dx * dx + dy * dy), across = 0;
    if (len > 1e-4f) {
        float e = (ra > rb ? ra : rb) * 0.15f; /* by a tenth of a mm, less for a fine nib, and half a pixel at least */
        if (e > 0.1f * rv.zoom) e = 0.1f * rv.zoom;
        if (e < 0.5f) e = 0.5f;
        dx /= len; dy /= len;
        across = fabsf(dx * ny - dy * nx); /* 1 = straight across the nib, 0 = along it */
        /* the two ends are moved apart, square to the nib, so that this piece and the next lie over each other */
        float sg = (dx * -ny + dy * nx) < 0 ? -1.0f : 1.0f, mx = -ny * sg * e, my = nx * sg * e;
        Piece *p = &out[n++];
        p->quad = 1;
        p->q[0] = ax - mx - nx * ra; p->q[1] = ay - my - ny * ra;
        p->q[2] = ax - mx + nx * ra; p->q[3] = ay - my + ny * ra;
        p->q[4] = bx + mx + nx * rb; p->q[5] = by + my + ny * rb;
        p->q[6] = bx + mx - nx * rb; p->q[7] = by + my - ny * rb;
    }
    if (across * (ra > rb ? ra : rb) < 2 * t) {
        if (k <= 1) piece_line(&out[n++], ax - nx * sa, ay - ny * sa, t, ax + nx * sa, ay + ny * sa, t);
        piece_line(&out[n++], bx - nx * sb, by - ny * sb, t, bx + nx * sb, by + ny * sb, t);
    }
    return n;
}

/* a piece into the entry g of the render list (which seg_make has given the line's colour, opacity and tone) */
static void piece_seg(Seg *g, const Piece *p)
{
    if (p->quad) {
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (int i = 0; i < 4; i++) {
            if (p->q[2 * i] < x0) x0 = p->q[2 * i];
            if (p->q[2 * i] > x1) x1 = p->q[2 * i];
            if (p->q[2 * i + 1] < y0) y0 = p->q[2 * i + 1];
            if (p->q[2 * i + 1] > y1) y1 = p->q[2 * i + 1];
        }
        g->x0 = (int)floorf(x0) - 1; g->y0 = (int)floorf(y0) - 1;
        g->x1 = (int)ceilf(x1) + 2;  g->y1 = (int)ceilf(y1) + 2;
        return;
    }
    g->ax = p->ax; g->ay = p->ay; g->ra = p->ra;
    g->bx = p->bx; g->by = p->by; g->rb = p->rb;
    float rmax = (g->ra > g->rb ? g->ra : g->rb) + 1.0f;
    g->x0 = (int)floorf((g->ax < g->bx ? g->ax : g->bx) - rmax);
    g->y0 = (int)floorf((g->ay < g->by ? g->ay : g->by) - rmax);
    g->x1 = (int)ceilf((g->ax > g->bx ? g->ax : g->bx) + rmax) + 1;
    g->y1 = (int)ceilf((g->ay > g->by ? g->ay : g->by) + rmax) + 1;
}

/* set while a whole line is laid down again piece by piece: the pieces are only noted, and live_flush() paints them all at once */
static int live_defer;

static void live_mod(Pt a, Pt b, const Stroke *st);
static void live_mod_flush(const Stroke *st);
static void live_mod_reset(void);
/* draw one new piece of the stroke being drawn, straight into the shown picture; b is the line's point number k */
static void draw_piece(Pt a, Pt b, const Stroke *st, int k)
{
    Seg g;
    Piece pc[PIECES_MAX];
    int cx0, cy0, cx1, cy1;
    if (stroke_mod(st)) { live_mod(a, b, st); return; } /* no ink: it changes what is there */
    rv = shown; /* the canvas still shows this view, even if the sticks have moved on */
    seg_make(&g, a, b, st);
    page_clip(&cx0, &cy0, &cx1, &cy1);
    uint32_t *layer = layers[st->layer];
    if (!layer || !lay_vis[st->layer]) return;
    int np = brush_pieces(st, a, b, k, pc);
    for (int i = 0; i < np; i++) {
        piece_seg(&g, &pc[i]);
        int x0 = g.x0 > cx0 ? g.x0 : cx0, y0 = g.y0 > cy0 ? g.y0 : cy0;
        int x1 = g.x1 < cx1 ? g.x1 : cx1, y1 = g.y1 < cy1 ? g.y1 : cy1;
        if (x0 >= x1 || y0 >= y1) continue;
        if (!base_valid || base_layer != st->layer) {
            memcpy(layer_base, layer, (size_t)CW * CH * 4);
            base_valid = 1;
            base_layer = st->layer;
        }
        if (pc[i].quad) {
            if (g.pencil) poly_part_tl = (int)((g.pa + g.pb) * 128.0f + 0.5f);
            poly_cov(cur_cov, 0, pc[i].q, 4, x0, y0, x1, y1);
            poly_part_tl = 0;
        } else seg_cov(cur_cov, 0, &g, cx0, cy0, cx1, cy1);
        for (int y = y0; y < y1 && !live_defer; y++) {
            size_t o = (size_t)y * CW;
            for (int x = x0; x < x1; x++) {
                int c = cur_cov[o + x];
                if (!c) continue;
                if (g.tone_pitch > 0) c = tone_cov(c, x, y, &g, shown);
                /* always worked out from the base, so doing a pixel again changes nothing */
                uint32_t l = g.erase ? px_erase(layer_base[o + x], c) : (g.tone_pitch > 0 && g.alpha >= 256) ? px_tone(layer_base[o + x], g.color, c) : px_ink(layer_base[o + x], g.color, g.alpha, c);
                layer[o + x] = l;
                canvas[o + x] = page_px(o + x, x, y); /* ink only exists on the page, and the page is paper */
            }
        }
        if (x0 < cc_x0) cc_x0 = x0;
        if (y0 < cc_y0) cc_y0 = y0;
        if (x1 > cc_x1) cc_x1 = x1;
        if (y1 > cc_y1) cc_y1 = y1;
        if (!live_defer) dirty_add(x0, y0, x1, y1);
    }
}

/* paint what was noted of the stroke being drawn: every pixel once, however many pieces lie on it */
static void live_flush(const Stroke *st)
{
    Seg g;
    uint32_t *layer = layers[st->layer];
    if (!layer || !lay_vis[st->layer] || !base_valid || st->n < 1 || cc_x1 <= cc_x0 || cc_y1 <= cc_y0) return;
    if (stroke_mod(st)) { live_mod_flush(st); return; }
    rv = shown;
    seg_make(&g, st->pts[0], st->pts[st->n - 1], st);
    for (int y = cc_y0; y < cc_y1; y++) {
        size_t o = (size_t)y * CW;
        for (int x = cc_x0; x < cc_x1; x++) {
            int c = cur_cov[o + x];
            if (!c) continue;
            if (g.tone_pitch > 0) c = tone_cov(c, x, y, &g, shown);
            layer[o + x] = g.erase ? px_erase(layer_base[o + x], c) : (g.tone_pitch > 0 && g.alpha >= 256) ? px_tone(layer_base[o + x], g.color, c) : px_ink(layer_base[o + x], g.color, g.alpha, c);
            canvas[o + x] = page_px(o + x, x, y);
        }
    }
    dirty_add(cc_x0, cc_y0, cc_x1, cc_y1);
}

/* the same for the piece that ends in the line's last point */
static void draw_segment(Pt a, Pt b, const Stroke *st) { draw_piece(a, b, st, st->n - 1); }

/* fill a rectangle, limited to the rows ry0..ry1 */
static void fill_rect(uint32_t *buf, int x0, int y0, int x1, int y1, uint32_t c, int ry0, int ry1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < ry0) y0 = ry0;
    if (x1 > CW) x1 = CW;
    if (y1 > ry1) y1 = ry1;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = buf + (size_t)y * CW;
        for (int x = x0; x < x1; x++) row[x] = c;
    }
}

/*
 * Full redraw. Two things keep it fast when the page holds many lines:
 *  - level of detail: points that would land closer than 3/4 of a pixel to
 *    the previous one are skipped for this view (the stored drawing is not
 *    changed, zooming in brings them back);
 *  - the screen is cut into horizontal bands that all CPU cores render at
 *    the same time.
 */
static int opt_lod = 1;      /* switches used by the benchmark */
static int opt_threads = 0;  /* 0 = one per CPU core */

static float *polybuf;      /* the outlines of the filled shapes of a render, in pixels */
static size_t npoly, cappoly;
static Seg *segs;
static int nsegs, capsegs;

static void seg_push(Pt a, Pt b, const Stroke *st, int sid, int k)
{
    Piece pc[PIECES_MAX];
    int np = brush_pieces(st, a, b, k, pc);
    for (int i = 0; i < np; i++) {
        if (nsegs == capsegs) {
            capsegs = capsegs ? capsegs * 2 : 4096;
            segs = realloc(segs, (size_t)capsegs * sizeof(Seg));
            if (!segs) { fprintf(stderr, "out of memory\n"); exit(1); }
        }
        Seg *g = &segs[nsegs];
        seg_make(g, a, b, st);
        g->sid = sid;
        piece_seg(g, &pc[i]);
        if (g->x1 <= 0 || g->y1 <= 0 || g->x0 >= CW || g->y0 >= CH) continue; /* off screen */
        if (pc[i].quad) { /* its outline goes with the outlines of the filled shapes */
            if (npoly + 8 > cappoly) {
                cappoly = (npoly + 8) * 2;
                polybuf = realloc(polybuf, cappoly * sizeof(float));
                if (!polybuf) { fprintf(stderr, "out of memory\n"); exit(1); }
            }
            memcpy(polybuf + npoly, pc[i].q, 8 * sizeof(float));
            g->poly_n = 4;
            g->poly_off = npoly;
            npoly += 8;
        }
        nsegs++;
    }
}

/* ---------- objects: panels, bubbles, text, effects ---------- */

/*
 * An object layer holds one object, stored as its settings. For a render it
 * is turned into the same pieces the ink is made of (lines, filled outlines,
 * and small pictures of text), so the renderer treats it like ink. Object
 * layers that follow each other in the stack share one picture.
 */
static char font_path[256];
/* the lettering of bubbles and texts: four fonts, each regular, bold and italic. A choice is font * 3 + style */
static char letter_font[LETTER_FILES][256];
/* the files they come from. Where a font has no file for a style, the style is made from the regular one */
static const char *letter_file[LETTER_FILES] = { "BubbleSans.otf", "BubbleSans.otf", "BubbleSans.otf",
                                                 "Bangers.ttf", "Bangers.ttf", "Bangers.ttf",
                                                 "LiberationSans-Regular.ttf", "LiberationSans-Bold.ttf", "LiberationSans-Italic.ttf",
                                                 "CourierPrime-Regular.ttf", "CourierPrime-Bold.ttf", "CourierPrime-Italic.ttf" };
/* is the style of this choice still to be made from the regular letters (1), or does its file have it (0)? */
static int letter_made(int style)
{
    return style >= 0 && style < LETTER_FONTS && style % 3 && !strcmp(letter_file[style], letter_file[style / 3 * 3]);
}
static int letter_lean(int style) { return style % 3 == 2 && letter_made(style); }
/* how much the letters are fattened to make them bold, for a text of this height */
static float letter_fat(int style, float size)
{
    return style % 3 == 1 && letter_made(style) ? size * (style >= 3 ? 0.015f : 0.035f) : 0; /* the second font is heavy as it is */
}
static int osid;           /* numbers the pieces that are laid down as one */

static Seg *oseg_new(uint32_t color)
{
    if (nsegs == capsegs) {
        capsegs = capsegs ? capsegs * 2 : 4096;
        segs = realloc(segs, (size_t)capsegs * sizeof(Seg));
        if (!segs) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    Seg *g = &segs[nsegs];
    memset(g, 0, sizeof(*g));
    g->color = color & 0xffffff;
    g->alpha = 256;
    return g;
}

static int oseg_keep(const Seg *g)
{
    if (g->x1 <= 0 || g->y1 <= 0 || g->x0 >= CW || g->y0 >= CH) return 0; /* off screen */
    nsegs++;
    return 1;
}

/* set to a layer's number + 1 while an object is turned into ink: its pieces then become strokes of that layer */
static int oseg_ink;
static Stroke *stroke_begin(void);

/* a line from a to b (page mm) whose half width goes from ra to rb (mm) */
static void oseg_line(float ax, float ay, float ra, float bx, float by, float rb, uint32_t color, int sid)
{
    if (oseg_ink) { /* as a stroke: as wide as its thicker end, pressed less where it is thinner */
        Stroke *st = stroke_begin();
        float full = ra > rb ? ra : rb, pa, pb;
        if (full < 0.01f) full = 0.01f;
        pa = (ra / full - PRESSURE_MIN) / (1.0f - PRESSURE_MIN);
        pb = (rb / full - PRESSURE_MIN) / (1.0f - PRESSURE_MIN);
        st->layer = oseg_ink - 1;
        st->color = color & 0xffffff;
        st->width = 2 * full;
        stroke_add(st, (Pt){ ax, ay, pa < 0 ? 0 : pa });
        stroke_add(st, (Pt){ bx, by, pb < 0 ? 0 : pb });
        return;
    }
    Seg *g = oseg_new(color);
    float mn = min_radius_px > 0.3f ? min_radius_px : 0.3f;
    g->sid = sid;
    g->ax = rv_px(ax, ay); g->ay = rv_py(ax, ay);
    g->bx = rv_px(bx, by); g->by = rv_py(bx, by);
    g->ra = ra * rv.zoom; g->rb = rb * rv.zoom;
    if (g->ra < mn) g->ra = mn;
    if (g->rb < mn) g->rb = mn;
    float rmax = (g->ra > g->rb ? g->ra : g->rb) + 1.0f;
    g->x0 = (int)floorf((g->ax < g->bx ? g->ax : g->bx) - rmax);
    g->y0 = (int)floorf((g->ay < g->by ? g->ay : g->by) - rmax);
    g->x1 = (int)ceilf((g->ax > g->bx ? g->ax : g->bx) + rmax) + 1;
    g->y1 = (int)ceilf((g->ay > g->by ? g->ay : g->by) + rmax) + 1;
    oseg_keep(g);
}

/* a filled outline of n points (page mm, x y pairs) */
static void oseg_poly(const float *p, int n, uint32_t color, int sid)
{
    if (n < 3) return;
    if (oseg_ink) { /* as a filled shape of ink */
        Stroke *st = stroke_begin();
        st->fill = 1;
        st->layer = oseg_ink - 1;
        st->color = color & 0xffffff;
        st->width = 0.01f;
        for (int i = 0; i < n; i++) stroke_add(st, (Pt){ p[2 * i], p[2 * i + 1], 1 });
        return;
    }
    if (npoly + (size_t)n * 2 > cappoly) {
        cappoly = (npoly + (size_t)n * 2) * 2;
        polybuf = realloc(polybuf, cappoly * sizeof(float));
        if (!polybuf) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    Seg *g = oseg_new(color);
    float *xy = polybuf + npoly, minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    for (int i = 0; i < n; i++) {
        float x = rv_px(p[2 * i], p[2 * i + 1]), y = rv_py(p[2 * i], p[2 * i + 1]);
        xy[2 * i] = x; xy[2 * i + 1] = y;
        if (x < minx) minx = x;
        if (y < miny) miny = y;
        if (x > maxx) maxx = x;
        if (y > maxy) maxy = y;
    }
    g->sid = sid;
    g->x0 = (int)floorf(minx) - 1; g->y0 = (int)floorf(miny) - 1;
    g->x1 = (int)ceilf(maxx) + 2;  g->y1 = (int)ceilf(maxy) + 2;
    g->poly_n = n;
    g->poly_off = npoly;
    if (oseg_keep(g)) npoly += (size_t)n * 2;
}

/* the closed outline of n points as a line w mm wide */
static void oseg_outline(const float *p, int n, float w, uint32_t color, int sid)
{
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        oseg_line(p[2 * i], p[2 * i + 1], w * 0.5f, p[2 * j], p[2 * j + 1], w * 0.5f, color, sid);
    }
}

/* the same outline as dashes */
static void oseg_dashed(const float *p, int n, float w, uint32_t color, int sid)
{
    float total = 0, dash = w * 4 < 1.5f ? 1.5f : w * 4 > 6 ? 6 : w * 4, gap = w * 3 < 1.0f ? 1.0f : w * 3 > 4 ? 4 : w * 3;
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        total += sqrtf((p[2 * j] - p[2 * i]) * (p[2 * j] - p[2 * i]) + (p[2 * j + 1] - p[2 * i + 1]) * (p[2 * j + 1] - p[2 * i + 1]));
    }
    int cnt = (int)lroundf(total / (dash + gap));
    if (cnt < 3) cnt = 3;
    float per = total / cnt, on = per * dash / (dash + gap), pos = 0; /* the dashes come out even all the way round */
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        float ax = p[2 * i], ay = p[2 * i + 1], dx = p[2 * j] - ax, dy = p[2 * j + 1] - ay, len = sqrtf(dx * dx + dy * dy);
        if (len < 1e-5f) continue;
        for (int m = (int)floorf(pos / per); m * per < pos + len; m++) {
            float a = m * per - pos, b = a + on;
            if (a < 0) a = 0;
            if (b > len) b = len;
            if (b <= a) continue;
            oseg_line(ax + dx * a / len, ay + dy * a / len, w * 0.5f, ax + dx * b / len, ay + dy * b / len, w * 0.5f, color, sid);
        }
        pos += len;
    }
}

/* the lettering font at a height in pixels, for the text editor's preview; a few sizes are kept open */
static TTF_Font *font_at(int style, int px)
{
    static struct { int px; TTF_Font *f; unsigned used; } c[8];
    static unsigned tick;
    int k = 0;
    if (style < 0 || style >= LETTER_FILES || !letter_font[style][0]) style = 0;
    const char *path = letter_font[style][0] ? letter_font[style] : font_path;
    if (!path[0]) return NULL;
    px = px * 8 + style; /* what is kept open is told apart by size and style together */
    for (int i = 0; i < 8; i++) {
        if (c[i].f && c[i].px == px) { c[i].used = ++tick; return c[i].f; }
        if (!c[i].f) k = i;
        else if (c[k].f && c[i].used < c[k].used) k = i;
    }
    if (c[k].f) TTF_CloseFont(c[k].f);
    c[k].f = TTF_OpenFont(path, px / 8 * PS);
    if (c[k].f) TTF_SetFontStyle(c[k].f, style % 3 == 1 && letter_made(style) ? TTF_STYLE_BOLD : letter_lean(style) ? TTF_STYLE_ITALIC : TTF_STYLE_NORMAL);
    c[k].px = px;
    c[k].used = ++tick;
    return c[k].f;
}

/*
 * Text on the page is not a picture of letters but their shapes: the
 * outline of every letter is read from the font file and laid down as a
 * filled shape, like a bubble. So text is sharp at any zoom, costs the same
 * to draw whether the page is moved, zoomed or turned, and a line drawn
 * along the same outlines gives the letters their outline.
 */
#define VG_KEEP 512
typedef struct {
    stbtt_fontinfo info;
    unsigned char *data;
    int tried, ok;
    float em;              /* font units to the height of the text */
    float asc, desc, skip; /* above and below the line the letters stand on, and from line to line, in heights of the text */
    struct { int cp, have, glyph, adv, nv; stbtt_vertex *v; } g[VG_KEEP];
} VFont;
static VFont vfont[LETTER_FILES];

static VFont *vfont_get(int style)
{
    if (style < 0 || style >= LETTER_FILES || !letter_font[style][0]) style = 0;
    const char *path = letter_font[style][0] ? letter_font[style] : font_path;
    VFont *f = &vfont[style];
    if (!f->tried) {
        f->tried = 1;
        FILE *fp = path[0] ? fopen(path, "rb") : NULL;
        long len = 0;
        if (fp && fseek(fp, 0, SEEK_END) == 0) len = ftell(fp);
        if (fp && len > 0 && len < (64L << 20) && (f->data = malloc((size_t)len)) != NULL) {
            rewind(fp);
            int off = fread(f->data, 1, (size_t)len, fp) == (size_t)len ? stbtt_GetFontOffsetForIndex(f->data, 0) : -1;
            if (off >= 0 && stbtt_InitFont(&f->info, f->data, off)) {
                int a, d, g;
                stbtt_GetFontVMetrics(&f->info, &a, &d, &g);
                f->em = stbtt_ScaleForMappingEmToPixels(&f->info, 1.0f);
                f->asc = a * f->em;
                f->desc = d * f->em;
                f->skip = (a - d + g) * f->em;
                f->ok = 1;
            }
        }
        if (fp) fclose(fp);
        if (!f->ok) { free(f->data); f->data = NULL; printf("lettering: cannot read %s\n", path); }
    }
    return f->ok ? f : NULL;
}

/* the next character of a text (UTF-8); 0 at its end */
static int u8next(const char **p)
{
    const unsigned char *s = (const unsigned char *)*p;
    int c = *s, n = 0;
    if (!c) return 0;
    if (c >= 0xf0) { c &= 7; n = 3; } else if (c >= 0xe0) { c &= 15; n = 2; } else if (c >= 0xc0) { c &= 31; n = 1; }
    s++;
    while (n-- > 0 && (*s & 0xc0) == 0x80) c = (c << 6) | (*s++ & 0x3f);
    *p = (const char *)s;
    return c;
}

/* a letter of the font: its number there, how far the next letter stands, and its shape; shapes are kept */
static int vglyph(VFont *f, int cp, int *adv, const stbtt_vertex **v, int *nv)
{
    int k = cp & (VG_KEEP - 1);
    if (!f->g[k].have || f->g[k].cp != cp) {
        int lsb;
        if (f->g[k].have) stbtt_FreeShape(&f->info, f->g[k].v);
        f->g[k].cp = cp;
        f->g[k].have = 1;
        f->g[k].glyph = stbtt_FindGlyphIndex(&f->info, cp);
        stbtt_GetGlyphHMetrics(&f->info, f->g[k].glyph, &f->g[k].adv, &lsb);
        f->g[k].v = NULL;
        f->g[k].nv = stbtt_GetGlyphShape(&f->info, f->g[k].glyph, &f->g[k].v);
    }
    *adv = f->g[k].adv;
    if (v) { *v = f->g[k].v; *nv = f->g[k].nv; }
    return f->g[k].glyph;
}

/* how wide a line of text is, in heights of the text */
static float vtext_width(VFont *f, const char *t)
{
    int w = 0, prev = 0, cp, adv;
    while ((cp = u8next(&t)) != 0) {
        int g = vglyph(f, cp, &adv, NULL, NULL);
        if (prev) w += stbtt_GetGlyphKernAdvance(&f->info, prev, g);
        w += adv;
        prev = g;
    }
    return w * f->em;
}

#define TEXT_LINES 12

/* break a text into lines no wider than maxw mm at a height of size mm; returns how many, and each one's width in mm */
static int tl_wrap[TEXT_LINES]; /* of the lines last laid out: 1 = the line ended because the box was full */
static int text_layout(const char *t, float size, float maxw, char lines[TEXT_LINES][OBJ_TEXT_MAX], float *lw, int style)
{
    VFont *f = vfont_get(style);
    if (!f) return 0;
    int nl = 0;
    char cur[OBJ_TEXT_MAX] = "";
    const char *p = t;
    while (*p) {
        char word[OBJ_TEXT_MAX], cand[OBJ_TEXT_MAX * 2 + 2];
        int wn = 0;
        while (*p == ' ') p++;
        if (*p == '\n') { /* a line break that was typed; an empty line stays empty */
            if (nl < TEXT_LINES) { tl_wrap[nl] = 0; snprintf(lines[nl++], OBJ_TEXT_MAX, "%s", cur[0] ? cur : " "); }
            cur[0] = 0;
            p++;
            continue;
        }
        if (!*p) break;
        while (*p && *p != ' ' && *p != '\n' && wn < OBJ_TEXT_MAX - 1) word[wn++] = *p++;
        word[wn] = 0;
        snprintf(cand, sizeof(cand), cur[0] ? "%s %s" : "%s%s", cur, word);
        if (cur[0] && vtext_width(f, cand) * size > maxw) {
            if (nl < TEXT_LINES) { tl_wrap[nl] = 1; snprintf(lines[nl++], OBJ_TEXT_MAX, "%s", cur); }
            snprintf(cur, sizeof(cur), "%s", word);
        } else {
            snprintf(cur, sizeof(cur), "%.*s", OBJ_TEXT_MAX - 1, cand);
        }
    }
    if (cur[0] && nl < TEXT_LINES) { tl_wrap[nl] = 0; snprintf(lines[nl++], OBJ_TEXT_MAX, "%s", cur); }
    for (int i = 0; i < nl; i++) lw[i] = vtext_width(f, lines[i]) * size;
    return nl;
}

/* the outline of the letter being laid down: its points (page mm), and where each closed part of it begins */
#define VT_PARTS 64
static float *vt_xy, *vt_join;
static int vt_n, vt_cap, vt_joincap, vt_start[VT_PARTS + 1], vt_parts;
static float vt_m[6]; /* from the font's units to the page: x = m0 u + m1 v + m2, y = m3 u + m4 v + m5 */

static void vt_point(float u, float v)
{
    if (vt_n == vt_cap) {
        vt_cap = vt_cap ? vt_cap * 2 : 1024;
        vt_xy = realloc(vt_xy, (size_t)vt_cap * 2 * sizeof(float));
        if (!vt_xy) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    vt_xy[2 * vt_n] = vt_m[0] * u + vt_m[1] * v + vt_m[2];
    vt_xy[2 * vt_n + 1] = vt_m[3] * u + vt_m[4] * v + vt_m[5];
    vt_n++;
}

/* the shape of a letter as straight pieces; curves get as many as their size on screen (upx pixels per unit) needs */
static void vt_shape(const stbtt_vertex *v, int nv, float upx)
{
    float lx = 0, ly = 0;
    vt_n = 0;
    vt_parts = 0;
    for (int i = 0; i < nv; i++) {
        float x = v[i].x, y = v[i].y;
        if (v[i].type == STBTT_vmove) {
            if (vt_parts >= VT_PARTS) break;
            vt_start[vt_parts++] = vt_n;
            vt_point(x, y);
        } else if (!vt_parts) {
            continue;
        } else if (v[i].type == STBTT_vline) {
            vt_point(x, y);
        } else {
            int cubic = v[i].type == STBTT_vcubic;
            float ax = v[i].cx, ay = v[i].cy, bx = cubic ? v[i].cx1 : ax, by = cubic ? v[i].cy1 : ay;
            float len = (fabsf(ax - lx) + fabsf(ay - ly) + fabsf(bx - ax) + fabsf(by - ay) + fabsf(x - bx) + fabsf(y - by)) * upx;
            int n = (int)ceilf(sqrtf(len) * 0.6f);
            n = n < 1 ? 1 : n > 24 ? 24 : n;
            for (int k = 1; k <= n; k++) {
                float t = (float)k / n, m = 1 - t;
                if (cubic) vt_point(m * m * m * lx + 3 * m * m * t * ax + 3 * m * t * t * bx + t * t * t * x,
                                    m * m * m * ly + 3 * m * m * t * ay + 3 * m * t * t * by + t * t * t * y);
                else vt_point(m * m * lx + 2 * m * t * ax + t * t * x, m * m * ly + 2 * m * t * ay + t * t * y);
            }
        }
        lx = x; ly = y;
    }
    vt_start[vt_parts] = vt_n;
}

/* that shape filled. Its closed parts are joined into one outline by going from each back to the start of the
   first: such a way there and back encloses nothing, and a part that runs the other way round stays a hole. */
static void vt_fill(uint32_t color, int sid)
{
    int need = vt_n + 2 * vt_parts + 2, n = 0;
    if (need > vt_joincap) {
        vt_joincap = need * 2;
        vt_join = realloc(vt_join, (size_t)vt_joincap * 2 * sizeof(float));
        if (!vt_join) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    for (int c = 0; c < vt_parts; c++) {
        int a = vt_start[c], b = vt_start[c + 1];
        if (b - a < 3) continue;
        memcpy(vt_join + 2 * n, vt_xy + 2 * a, (size_t)(b - a) * 2 * sizeof(float));
        n += b - a;
        vt_join[2 * n] = vt_xy[2 * a]; vt_join[2 * n + 1] = vt_xy[2 * a + 1]; n++;       /* closed */
        vt_join[2 * n] = vt_join[0]; vt_join[2 * n + 1] = vt_join[1]; n++;               /* and back to the start */
    }
    oseg_poly(vt_join, n, color, sid);
}

/* a line along that shape, r mm to either side of it */
static void vt_stroke(float r, uint32_t color, int sid)
{
    float skip = 0.5f / rv.zoom; /* pieces shorter than half a pixel are passed over */
    for (int c = 0; c < vt_parts; c++) {
        int a = vt_start[c], b = vt_start[c + 1], last = a;
        if (b - a < 2) continue;
        for (int i = a + 1; i <= b; i++) {
            int j = i < b ? i : a;
            float dx = vt_xy[2 * j] - vt_xy[2 * last], dy = vt_xy[2 * j + 1] - vt_xy[2 * last + 1];
            if (i < b && dx * dx + dy * dy < skip * skip) continue;
            oseg_line(vt_xy[2 * last], vt_xy[2 * last + 1], r, vt_xy[2 * j], vt_xy[2 * j + 1], r, color, sid);
            last = j;
        }
    }
}

/*
 * A text, its lines centred on cx, cy (page mm) and turned by rot. With ow,
 * the letters get an outline that many mm wide in ocolor; with tone, they
 * are filled with that tone (on white) instead of solid colour, and with
 * otone so is the outline.
 */
static int oseg_align;    /* how the lines of the next text stand in their width: 0 centred, 1 left, 2 right, 3 block */
static float oseg_text_w; /* the widest line of the text last laid out, in mm (a word longer than the box sticks out of it) */
static float oseg_text(const char *t, float cx, float cy, float maxw, float size, uint32_t color, float rot, int style,
                       float ow, uint32_t ocolor, float tone, float tdens, float otone, float otdens)
{
    char lines[TEXT_LINES][OBJ_TEXT_MAX];
    float lw[TEXT_LINES];
    oseg_text_w = 0;
    if (!t[0]) return 0;
    VFont *f = vfont_get(style);
    int nl = f ? text_layout(t, size, maxw, lines, lw, style) : 0;
    if (!nl) return 0;
    for (int i = 0; i < nl; i++)
        if (lw[i] > oseg_text_w) oseg_text_w = lw[i];
    float skip = f->skip * size, k = f->em * size; /* mm from line to line, and per unit of the font */
    if (size * rv.zoom < 4) return nl * skip; /* too small to read: left out */
    int turned = fabsf(rot) > 0.001f;
    float co = turned ? cosf(rot) : 1.0f, si = turned ? sinf(rot) : 0.0f;
    if (ow > 0 && ow * rv.zoom < 1) ow = 1 / rv.zoom; /* an outline is at least a pixel */
    int lean = letter_lean(style);
    float bw = letter_fat(style, size); /* where the font has one weight, bold is made by fattening it */
    /* laid down one over the other: the outline, white under a tone, then the letters themselves */
    struct { int line; uint32_t color; int toned; } pass[4];
    int npass = 0;
    if (ow > 0 && otone > 0) { pass[npass].line = 1; pass[npass].color = 0xffffff; pass[npass++].toned = 0; }
    if (ow > 0) { pass[npass].line = 1; pass[npass].color = ocolor; pass[npass++].toned = otone > 0 ? 2 : 0; }
    if (tone > 0 || (ow > 0 && otone > 0)) { /* white under a tone, and over the inner half of a toned outline */
        pass[npass].line = 0; pass[npass].color = 0xffffff; pass[npass++].toned = 0;
    }
    pass[npass].line = 0; pass[npass].color = color; pass[npass++].toned = tone > 0;
    for (int ps = 0; ps < npass; ps++) {
        int sid = ++osid, first = nsegs, first_st = nstrokes;
        for (int i = 0; i < nl; i++) {
            float off = (i + 0.5f) * skip - nl * skip * 0.5f; /* this line's middle, down from the middle of the text */
            float mx = rv_px(cx - off * si, cy + off * co), my = rv_py(cx - off * si, cy + off * co);
            float reach = ((oseg_align && maxw > lw[i] ? maxw : lw[i]) * 0.6f + skip + ow) * rv.zoom;
            if (my + reach < 0 || my - reach > CH || mx + reach < 0 || mx - reach > CW) continue; /* not in the picture */
            /* the line the letters stand on, so that the letters' full height is centred on the line's middle */
            float base = off + (f->asc + f->desc) * 0.5f * size, pen = -lw[i] * 0.5f, wide = 0;
            const char *p = lines[i];
            int cp, prev = 0;
            if (oseg_align == 1 || oseg_align == 3) pen = -maxw * 0.5f;
            if (oseg_align == 2) pen = maxw * 0.5f - lw[i];
            if (oseg_align == 3 && tl_wrap[i] && lw[i] < maxw) { /* block: a full line's gaps are widened to reach the right edge */
                int gaps = 0;
                for (const char *q = lines[i]; *q; q++) gaps += *q == ' ';
                if (gaps) wide = (maxw - lw[i]) / gaps;
            }
            while ((cp = u8next(&p)) != 0) {
                if (cp == ' ') pen += wide;
                const stbtt_vertex *v;
                int nv, adv, g = vglyph(f, cp, &adv, &v, &nv);
                if (prev) pen += stbtt_GetGlyphKernAdvance(&f->info, prev, g) * k;
                prev = g;
                if (nv > 0) { /* font units (v upwards) to the page: scaled, set on the line, turned about the middle */
                    vt_m[0] = k * co; vt_m[1] = k * si;  vt_m[2] = cx + pen * co - base * si;
                    vt_m[3] = k * si; vt_m[4] = -k * co; vt_m[5] = cy + pen * si + base * co;
                    if (lean) { vt_m[1] += vt_m[0] * 0.21f; vt_m[4] += vt_m[3] * 0.21f; } /* italic: the letters lean */
                    vt_shape(v, nv, k * rv.zoom);
                    if (pass[ps].line) vt_stroke(ow + bw, pass[ps].color, sid);
                    else {
                        vt_fill(pass[ps].color, sid);
                        if (bw > 0) vt_stroke(bw, pass[ps].color, sid); /* bold: the letters are fattened all round */
                    }
                }
                pen += adv * k;
            }
        }
        for (int i = first; i < nsegs && pass[ps].toned; i++) {
            if (pass[ps].toned == 1) seg_tone(&segs[i], tone, tdens, cy - nl * skip * 0.5f, cy + nl * skip * 0.5f);
            else seg_tone(&segs[i], otone, otdens, cy - nl * skip * 0.5f, cy + nl * skip * 0.5f);
        }
        for (int i = first_st; oseg_ink && i < nstrokes && pass[ps].toned; i++) { /* turned into ink: the strokes carry the tone */
            strokes[i].tone_pitch = pass[ps].toned == 1 ? tone : otone;
            strokes[i].tone_density = pass[ps].toned == 1 ? tdens : otdens;
        }
    }
    return nl * skip;
}

/*
 * A sound word. It is a text that is not broken into lines by its box (only
 * where a line break was typed), and each of its letters has a size, a place
 * and a turn of its own. They are kept by the letter's place in the text, in
 * the numbers of fr[] taken as one row of MAX_FRAMES * 16: first the sizes (a
 * factor on the size of the text; 0 = not set = 1), then how far the letter
 * is moved to the right and down from where it would stand (in sizes of the
 * text, along the word), then how far it is turned (radians). The first
 * SOUND_LETTERS letters can be set; a letter grows, shrinks and turns about
 * its own middle.
 */
#define SOUND_MIN 0.3f
#define SOUND_MAX 4.0f
#define SOUND_LETTERS (MAX_FRAMES * 16 / 4)
typedef struct { int idx, cp; float x, mid, s, adv, ox, oy, rot; } SLetter; /* x: its left edge from the middle of the text,
                                                mid: the middle of its line, down from the middle of the text, ox, oy: moved, mm */
/* which: 0 size, 1 moved right, 2 moved down, 3 turned */
static float sound_get(const Obj *o, int idx, int which)
{
    if (idx < 0 || idx >= SOUND_LETTERS) return which ? 0 : 1;
    int i = which * SOUND_LETTERS + idx;
    float v = o->fr[i / 16].xy[i % 16];
    if (!isfinite(v)) v = 0;
    if (which == 0) return !(v > 0) ? 1 : v < SOUND_MIN ? SOUND_MIN : v > SOUND_MAX ? SOUND_MAX : v;
    if (which == 3) return v < -3.1416f ? -3.1416f : v > 3.1416f ? 3.1416f : v;
    return v < -40 ? -40 : v > 40 ? 40 : v;
}

static void sound_set(Obj *o, int idx, int which, float v)
{
    if (idx < 0 || idx >= SOUND_LETTERS) return;
    int i = which * SOUND_LETTERS + idx;
    o->fr[i / 16].xy[i % 16] = v;
}

static float sound_scale(const Obj *o, int idx) { return sound_get(o, idx, 0); }

/* where the letters stand; returns how many, w and h get the size of the whole */
static int sound_layout(const Obj *o, SLetter *L, float *w, float *h)
{
    VFont *f = vfont_get(o->font);
    *w = *h = 0;
    if (!f || !o->text[0]) return 0;
    float k = f->em * o->size, skip = f->skip * o->size, pen = 0, top = 0, big = 0, prevs = 1;
    int n = 0, idx = 0, line0 = 0, prev = 0;
    const char *p = o->text;
    for (;;) {
        int cp = u8next(&p);
        if (cp == 0 || cp == '\n') { /* the line is done: centred, and as high as its biggest letter */
            float lh = skip * (big > 0 ? big : 1);
            for (int i = line0; i < n; i++) { L[i].x -= pen * 0.5f; L[i].mid = top + lh * 0.5f; }
            if (pen > *w) *w = pen;
            top += lh;
            line0 = n; pen = 0; prev = 0; big = 0;
            if (!cp) break;
            idx++;
            continue;
        }
        float sc = sound_scale(o, idx);
        int adv, g = vglyph(f, cp, &adv, NULL, NULL);
        if (prev) pen += stbtt_GetGlyphKernAdvance(&f->info, prev, g) * k * (sc < prevs ? sc : prevs);
        if (n < OBJ_TEXT_MAX) {
            L[n].idx = idx; L[n].cp = cp; L[n].x = pen; L[n].mid = 0; L[n].s = sc; L[n].adv = adv * k * sc;
            L[n].ox = sound_get(o, idx, 1) * o->size; L[n].oy = sound_get(o, idx, 2) * o->size; L[n].rot = sound_get(o, idx, 3);
            n++;
        }
        if (sc > big) big = sc;
        pen += adv * k * sc;
        prev = g; prevs = sc;
        idx++;
    }
    for (int i = 0; i < n; i++) L[i].mid -= top * 0.5f;
    *h = top;
    return n;
}

/* the sound word of a layer, about cx, cy; returns its height. Colours, outline and tones as for a text. */
static float oseg_sound(const Obj *o, float cx, float cy)
{
    SLetter L[OBJ_TEXT_MAX];
    float w, h, size = o->size, ow = o->oline;
    int n = sound_layout(o, L, &w, &h);
    oseg_text_w = w;
    if (!n) return 0;
    VFont *f = vfont_get(o->font);
    if (size * rv.zoom < 2) return h; /* too small to read: left out */
    {
        float far = 0;
        for (int i = 0; i < n; i++) {
            if (fabsf(L[i].ox) > far) far = fabsf(L[i].ox);
            if (fabsf(L[i].oy) > far) far = fabsf(L[i].oy);
        }
        float mx = rv_px(cx, cy), my = rv_py(cx, cy), reach = (w * 0.6f + h + ow + far * 1.5f) * rv.zoom;
        if (my + reach < 0 || my - reach > CH || mx + reach < 0 || mx - reach > CW) return h; /* not in the picture */
    }
    int lean = letter_lean(o->font);
    float wco = cosf(o->rot), wsi = sinf(o->rot);
    if (ow > 0 && ow * rv.zoom < 1) ow = 1 / rv.zoom;
    float bw0 = letter_fat(o->font, size);
    struct { int line; uint32_t color; int toned; } pass[4];
    int npass = 0;
    if (ow > 0 && o->otone > 0) { pass[npass].line = 1; pass[npass].color = 0xffffff; pass[npass++].toned = 0; }
    if (ow > 0) { pass[npass].line = 1; pass[npass].color = o->ocolor; pass[npass++].toned = o->otone > 0 ? 2 : 0; }
    if (o->tone > 0 || (ow > 0 && o->otone > 0)) { pass[npass].line = 0; pass[npass].color = 0xffffff; pass[npass++].toned = 0; }
    pass[npass].line = 0; pass[npass].color = o->color; pass[npass++].toned = o->tone > 0;
    for (int ps = 0; ps < npass; ps++) {
        int sid = ++osid, first = nsegs, first_st = nstrokes;
        for (int i = 0; i < n; i++) {
            const stbtt_vertex *v;
            int nv, adv;
            vglyph(f, L[i].cp, &adv, &v, &nv);
            if (nv <= 0) continue;
            float k = f->em * size * L[i].s, bw = bw0 * L[i].s;
            /* the letter's middle on the page; from there it is laid out turned by the word's turn and its own */
            float lx = L[i].x + L[i].adv * 0.5f + L[i].ox, ly = L[i].mid + L[i].oy;
            float mx = cx + lx * wco - ly * wsi, my = cy + lx * wsi + ly * wco;
            float co = cosf(o->rot + L[i].rot), si = sinf(o->rot + L[i].rot);
            float base = (f->asc + f->desc) * 0.5f * size * L[i].s, pen = -L[i].adv * 0.5f;
            vt_m[0] = k * co; vt_m[1] = k * si;  vt_m[2] = mx + pen * co - base * si;
            vt_m[3] = k * si; vt_m[4] = -k * co; vt_m[5] = my + pen * si + base * co;
            if (lean) { vt_m[1] += vt_m[0] * 0.21f; vt_m[4] += vt_m[3] * 0.21f; }
            vt_shape(v, nv, k * rv.zoom);
            if (pass[ps].line) vt_stroke(ow + bw, pass[ps].color, sid);
            else {
                vt_fill(pass[ps].color, sid);
                if (bw > 0) vt_stroke(bw, pass[ps].color, sid);
            }
        }
        for (int i = first; i < nsegs && pass[ps].toned; i++) {
            if (pass[ps].toned == 1) seg_tone(&segs[i], o->tone, o->tdens, cy - h * 0.5f, cy + h * 0.5f);
            else seg_tone(&segs[i], o->otone, o->otdens, cy - h * 0.5f, cy + h * 0.5f);
        }
        for (int i = first_st; oseg_ink && i < nstrokes && pass[ps].toned; i++) {
            strokes[i].tone_pitch = pass[ps].toned == 1 ? o->tone : o->otone;
            strokes[i].tone_density = pass[ps].toned == 1 ? o->tdens : o->otdens;
        }
    }
    return h;
}

/* the page number: black typewriter figures near an edge of the paper */
static void pn_segs(void)
{
    char t[16];
    VFont *f = vfont_get(PN_FONT);
    if (pn_no < 0 || !f) return;
    snprintf(t, sizeof(t), "%d", pn_no);
    float size = (float)pn_sizes[pn_as.size], w = vtext_width(f, t) * size;
    int side = pn_as.pos % 4; /* centre, left, right, outer */
    if (side == 3) side = (pn_no & 1) ? 2 : 1; /* outer edge: odd pages are right-hand pages */
    float cx = side == 0 ? PAGE_W_MM * 0.5f : side == 1 ? PN_EDGE + w * 0.5f : PAGE_W_MM - PN_EDGE - w * 0.5f;
    float cy = pn_as.pos < 4 ? PAGE_H_MM - PN_EDGE : PN_EDGE;
    oseg_text(t, cx, cy, PAGE_W_MM, size, 0x000000, 0, PN_FONT, 0, 0, 0, 0, 0, 0);
}

static uint32_t orng;
static float ornd(void)
{
    orng = orng * 1664525u + 1013904223u;
    return (float)(orng >> 8) * (1.0f / 16777216.0f);
}

static void obj_box(const Obj *o, float *cx, float *cy, float *a, float *b)
{
    *cx = (o->x0 + o->x1) * 0.5f;
    *cy = (o->y0 + o->y1) * 0.5f;
    *a = fabsf(o->x1 - o->x0) * 0.5f;
    *b = fabsf(o->y1 - o->y0) * 0.5f;
    if (*a < 0.5f) *a = 0.5f;
    if (*b < 0.5f) *b = 0.5f;
}

#define BUBBLE_PTS 200
/* the outline of a speech bubble with its tail, as x y pairs in page mm; returns how many points */
static int bubble_outline(const Obj *o, float *p)
{
    float cx, cy, a, b;
    obj_box(o, &cx, &cy, &a, &b);
    float tx = (o->tx - cx) / a, ty = (o->ty - cy) / b;
    int tail = tx * tx + ty * ty > 1.2f * 1.2f && !o->tailkind; /* a tail that ends inside the bubble is no tail */
    float ta = atan2f(ty, tx), half = o->tail > 0 ? o->tail : 0.17f;
    int N = o->style == 2 ? 40 : o->style == 3 ? 180 : 96, n = 0;
    float from = tail ? ta + half : 0, span = 6.2831853f - (tail ? 2 * half : 0);
    int last = tail ? N : N - 1;
    orng = o->seed | 1;
    /* a cloud: bumps of different widths round it, the wide ones standing out farther; each bubble has its own */
    enum { BUMPS = 9 };
    float bump_end[BUMPS], bump_amp[BUMPS], bump0 = 0;
    if (o->style == 3) {
        float sum = 0;
        for (int k = 0; k < BUMPS; k++) { bump_end[k] = 0.55f + 0.9f * ornd(); sum += bump_end[k]; }
        for (int k = 0; k < BUMPS; k++) {
            float w = bump_end[k] / sum * BUMPS; /* 1 = as wide as they are on average */
            bump_amp[k] = (0.10f + 0.05f * ornd()) * (0.55f + 0.45f * w);
            bump_end[k] = (k ? bump_end[k - 1] : 0) + w * 6.2831853f / BUMPS;
        }
        bump0 = ornd() * 6.2831853f;
    }
    for (int i = 0; i <= last; i++) {
        float th = from + span * i / N, c = cosf(th), s = sinf(th), f = 1.0f;
        if (o->style == 1) { /* a box with round corners */
            c = (c < 0 ? -1 : 1) * powf(fabsf(c), 0.4f);
            s = (s < 0 ? -1 : 1) * powf(fabsf(s), 0.4f);
        } else if (o->style == 2) { /* a shout: spikes */
            f = (i & 1) ? 0.70f : 1.0f - 0.12f * ornd();
            if (tail && (i == 0 || i == last)) f = 0.72f;
        } else if (o->style == 3) { /* a thought: a cloud */
            float u = fmodf(th - bump0, 6.2831853f);
            if (u < 0) u += 6.2831853f;
            int k = 0;
            while (k < BUMPS - 1 && u >= bump_end[k]) k++;
            float lo = k ? bump_end[k - 1] : 0;
            u = (u - lo) / (bump_end[k] - lo);
            f = 0.81f + bump_amp[k] * sqrtf(fabsf(sinf(u * 3.14159265f)));
        }
        p[2 * n] = cx + a * c * f;
        p[2 * n + 1] = cy + b * s * f;
        n++;
    }
    if (tail) { p[2 * n] = o->tx; p[2 * n + 1] = o->ty; n++; }
    return n;
}

/* the four corners of a strip of tape (from x, y, to x, y, width), made larger all round by grow mm */
static void tape_rect(const float *t, float grow, float *p)
{
    float dx = t[2] - t[0], dy = t[3] - t[1], len = sqrtf(dx * dx + dy * dy);
    if (len < 1e-4f) { dx = 1; dy = 0; } else { dx /= len; dy /= len; }
    float h = t[4] * 0.5f + grow;
    float ax = t[0] - dx * grow, ay = t[1] - dy * grow, bx = t[2] + dx * grow, by = t[3] + dy * grow;
    p[0] = ax - dy * h; p[1] = ay + dx * h;
    p[2] = bx - dy * h; p[3] = by + dx * h;
    p[4] = bx + dy * h; p[5] = by - dx * h;
    p[6] = ax + dy * h; p[7] = ay - dx * h;
}

/*
 * A frame of tape: the closed line that lies off mm outside the middle of
 * its tape (inside, if off is negative), as RING_PTS points. Returns 0 if
 * nothing is left of it (the hole of a frame that is all tape).
 */
#define RING_PTS 64
static int ring_loop(int kind, const float *t, float off, float *p)
{
    float cx = t[0], cy = t[1], a = fabsf(t[2]) + off, b = fabsf(t[3]) + off;
    if (a < 0.05f || b < 0.05f) return 0;
    if (kind == TAPE_ROUND) {
        for (int i = 0; i < RING_PTS; i++) {
            float th = i * 6.2831853f / RING_PTS;
            p[2 * i] = cx + a * cosf(th); p[2 * i + 1] = cy + a * 0 + b * sinf(th);
        }
        return RING_PTS;
    }
    float r = t[5], lim = fabsf(t[2]) < fabsf(t[3]) ? fabsf(t[2]) : fabsf(t[3]);
    r = (r < 0 ? 0 : r > lim ? lim : r) + off; /* the corners keep their middle: outside they are rounder, inside sharper */
    if (r < 0) r = 0;
    if (r > a) r = a;
    if (r > b) r = b;
    int per = RING_PTS / 4, n = 0;
    for (int c = 0; c < 4; c++) { /* the corners, from the lower right one round with the clock (y runs down) */
        float mx = cx + ((c == 0 || c == 3) ? a - r : -(a - r)), my = cy + (c < 2 ? b - r : -(b - r));
        for (int i = 0; i < per; i++) {
            float th = (c + (float)i / (per - 1)) * 1.5707963f;
            p[2 * n] = mx + r * cosf(th); p[2 * n + 1] = my + r * sinf(th); n++;
        }
    }
    return n;
}

/* the tape of a frame, made larger by grow mm on both of its edges, as one outline: round the outside, across to the
   hole, back round the hole the other way and across again, which leaves the hole open */
static int ring_poly(int kind, const float *t, float grow, float *q)
{
    float in[RING_PTS * 2], h = t[4] * 0.5f + grow;
    int n = ring_loop(kind, t, h, q), m;
    if (!n) return 0;
    m = ring_loop(kind, t, -h, in);
    if (!m) return n; /* no hole left */
    q[2 * n] = q[0]; q[2 * n + 1] = q[1]; n++;
    q[2 * n] = in[0]; q[2 * n + 1] = in[1]; n++;
    for (int i = m - 1; i >= 0; i--) { q[2 * n] = in[2 * i]; q[2 * n + 1] = in[2 * i + 1]; n++; }
    return n;
}

/* how far a point is from the middle of a frame's tape, mm */
static float ring_dist(int kind, const float *t, float x, float y)
{
    float p[RING_PTS * 2], best = 1e18f;
    int n = ring_loop(kind, t, 0, p);
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        float dx = p[2 * j] - p[2 * i], dy = p[2 * j + 1] - p[2 * i + 1], l2 = dx * dx + dy * dy;
        float u = l2 > 1e-9f ? ((x - p[2 * i]) * dx + (y - p[2 * i + 1]) * dy) / l2 : 0;
        u = u < 0 ? 0 : u > 1 ? 1 : u;
        float ex = x - (p[2 * i] + u * dx), ey = y - (p[2 * i + 1] + u * dy);
        if (ex * ex + ey * ey < best) best = ex * ex + ey * ey;
    }
    return sqrtf(best);
}

/* the handles of a frame: 3 its width (at the right), 5 its height (below), 6 how round its corners are (on its top
   edge, where the right corner begins). Returns 0 if the frame has no such handle. */
static int ring_handle(int kind, const float *t, int v, float *x, float *y)
{
    float a = fabsf(t[2]), b = fabsf(t[3]), lim = a < b ? a : b, r = t[5] < 0 ? 0 : t[5] > lim ? lim : t[5];
    if (v == 3) { *x = t[0] + a; *y = t[1]; return 1; }
    if (v == 5) { *x = t[0]; *y = t[1] + b; return 1; }
    if (v == 6 && kind == TAPE_ROUNDED) { *x = t[0] + a - r; *y = t[1] - b; return 1; }
    return 0;
}

static void job_drain(void);
/* the smaller copies of a picture are made again from the largest, in the part x0..x1, y0..y1 of it */
static void pic_mips(Pic *p, int x0, int y0, int x1, int y1)
{
    for (int L = 1; L < p->n; L++) {
        int w = p->w[L - 1], hw = p->w[L], hh = p->h[L];
        x0 /= 2; y0 /= 2; x1 = (x1 + 1) / 2; y1 = (y1 + 1) / 2;
        if (x1 > hw) x1 = hw;
        if (y1 > hh) y1 = hh;
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                const uint32_t *a = p->px[L - 1] + (size_t)(2 * y) * w + 2 * x, *b = a + w;
                uint32_t q[4] = { a[0], a[1], b[0], b[1] }, sa = 0, sr = 0, sg = 0, sb = 0;
                for (int k = 0; k < 4; k++) {
                    uint32_t qa = q[k] >> 24;
                    sa += qa; sr += ((q[k] >> 16) & 0xff) * qa; sg += ((q[k] >> 8) & 0xff) * qa; sb += (q[k] & 0xff) * qa;
                }
                p->px[L][(size_t)y * hw + x] = sa ? ((sa / 4) << 24) | ((sr / sa) << 16) | ((sg / sa) << 8) | (sb / sa) : 0;
            }
    }
}
/* what is left of the points in a part of the picture is shown: each as opaque as it was, times what is left of it */
static void pic_mask_show(Pic *p, int x0, int y0, int x1, int y1)
{
    int w = p->w[0], h = p->h[0];
    if (!p->mask || !p->a0) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            size_t i = (size_t)y * w + x;
            p->px[0][i] = (p->px[0][i] & 0xffffff) | ((uint32_t)div255((uint32_t)p->a0[i] * p->mask[i]) << 24);
        }
    pic_mips(p, x0, y0, x1, y1);
}
/* a picture gets its mask: nothing rubbed out yet */
static int pic_mask_need(Pic *p)
{
    size_t n = (size_t)p->w[0] * p->h[0];
    if (p->mask && p->a0) return 1;
    free(p->mask); free(p->a0);
    p->mask = malloc(n); p->a0 = malloc(n);
    if (!p->mask || !p->a0) { free(p->mask); free(p->a0); p->mask = p->a0 = NULL; return 0; }
    memset(p->mask, 255, n);
    for (size_t i = 0; i < n; i++) p->a0[i] = (unsigned char)(p->px[0][i] >> 24);
    return 1;
}
/* the mask's file: "MKM1", how wide, how high, then runs of points that are alike: what is left of them, how many */
static void pic_mask_save(const Pic *p)
{
    char path[700], tmp[710];
    size_t n = (size_t)p->w[0] * p->h[0], i = 0;
    int all = 1;
    snprintf(path, sizeof(path), "%s.mask", p->path);
    if (!p->mask) return;
    for (size_t k = 0; k < n && all; k++) all = p->mask[k] == 255;
    if (all) { remove(path); return; } /* nothing rubbed out: no file */
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    uint32_t hd[2] = { (uint32_t)p->w[0], (uint32_t)p->h[0] };
    int ok = fwrite("MKM1", 1, 4, f) == 4 && fwrite(hd, 4, 2, f) == 2;
    while (ok && i < n) {
        size_t j = i;
        while (j < n && p->mask[j] == p->mask[i] && j - i < 0xffffff) j++;
        uint32_t run = ((uint32_t)p->mask[i] << 24) | (uint32_t)(j - i);
        ok = fwrite(&run, 4, 1, f) == 1;
        i = j;
    }
    fflush(f);
    fsync(fileno(f));
    if (fclose(f) != 0) ok = 0;
    if (ok) rename(tmp, path); else remove(tmp);
}
static void pic_mask_load(Pic *p)
{
    char path[700], id[4];
    uint32_t hd[2], run;
    size_t n = (size_t)p->w[0] * p->h[0], i = 0;
    snprintf(path, sizeof(path), "%s.mask", p->path);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fread(id, 1, 4, f) == 4 && !memcmp(id, "MKM1", 4) && fread(hd, 4, 2, f) == 2 && (int)hd[0] == p->w[0] && (int)hd[1] == p->h[0] && pic_mask_need(p)) {
        while (i < n && fread(&run, 4, 1, f) == 1) {
            size_t len = run & 0xffffff;
            if (len == 0 || len > n - i) break;
            memset(p->mask + i, (int)(run >> 24), len);
            i += len;
        }
        pic_mask_show(p, 0, 0, p->w[0], p->h[0]);
    }
    fclose(f);
}
static Pic pics[PIC_MAX];
static unsigned pic_clock;
/* the picture of that name in the folder of the book whose page is loaded; NULL if it cannot be read */
static const Pic *pic_get(const char *name)
{
    char path[640], dir[600];
    if (!name[0] || strchr(name, '/')) return NULL;
    book_path(dir, sizeof(dir), pic_book);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int old = 0;
    for (int i = 0; i < PIC_MAX; i++) {
        if (pics[i].n && !strcmp(pics[i].path, path)) { pics[i].used = ++pic_clock; return &pics[i]; }
        if (pics[i].used < pics[old].used) old = i;
    }
    int w, h, comp;
    unsigned char *raw = stbi_load(path, &w, &h, &comp, 4);
    if (!raw) return NULL;
    Pic *p = &pics[old];
    if (p->n) { /* the one not asked for the longest makes room; no picture is drawn from it meanwhile */
        job_drain();
        for (int i = 0; i < p->n; i++) free(p->px[i]);
        free(p->mask); free(p->a0);
        memset(p, 0, sizeof(*p));
    }
    uint32_t *px = (uint32_t *)(void *)raw; /* in the same memory: a large photo is heavy enough once */
    for (size_t i = 0; i < (size_t)w * h; i++) {
        const unsigned char *b = raw + 4 * i;
        uint32_t v = ((uint32_t)b[3] << 24) | ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | b[2];
        px[i] = v;
    }
    while (px && p->n < PIC_LEVELS) { /* each size half the one before; those too large are not kept */
        int keep = w <= PIC_SIDE && h <= PIC_SIDE;
        if (keep) { p->px[p->n] = px; p->w[p->n] = w; p->h[p->n] = h; p->n++; }
        if (w < 2 || h < 2 || (keep && w <= 48 && h <= 48)) { if (!keep) free(px); break; }
        int hw = w / 2, hh = h / 2;
        uint32_t *half = malloc((size_t)hw * hh * 4);
        for (int y = 0; half && y < hh; y++)
            for (int x = 0; x < hw; x++) {
                const uint32_t *a = px + (size_t)(2 * y) * w + 2 * x, *b = a + w;
                uint32_t q[4] = { a[0], a[1], b[0], b[1] }, sa = 0, sr = 0, sg = 0, sb = 0;
                for (int k = 0; k < 4; k++) {
                    uint32_t qa = q[k] >> 24;
                    sa += qa; sr += ((q[k] >> 16) & 0xff) * qa; sg += ((q[k] >> 8) & 0xff) * qa; sb += (q[k] & 0xff) * qa;
                }
                half[(size_t)y * hw + x] = sa ? ((sa / 4) << 24) | ((sr / sa) << 16) | ((sg / sa) << 8) | (sb / sa) : 0;
            }
        if (!keep) free(px);
        px = half; w = hw; h = hh;
    }
    if (!p->n) return NULL;
    snprintf(p->path, sizeof(p->path), "%s", path);
    p->used = ++pic_clock;
    pic_mask_load(p);
    return p;
}
/* where the picture of an image layer lies: as large as fits its box, in the middle of it, its shape kept */
static int image_rect(const Obj *o, float *x0, float *y0, float *x1, float *y1)
{
    const Pic *p = pic_get(o->text);
    float bx0 = o->x0 < o->x1 ? o->x0 : o->x1, bx1 = o->x0 < o->x1 ? o->x1 : o->x0;
    float by0 = o->y0 < o->y1 ? o->y0 : o->y1, by1 = o->y0 < o->y1 ? o->y1 : o->y0;
    *x0 = bx0; *y0 = by0; *x1 = bx1; *y1 = by1;
    if (!p || bx1 - bx0 < 0.01f || by1 - by0 < 0.01f) return 0;
    float ar = (float)p->w[0] / p->h[0], w = bx1 - bx0, h = by1 - by0;
    if (w / h > ar) w = h * ar; else h = w / ar;
    *x0 = (bx0 + bx1 - w) * 0.5f; *x1 = *x0 + w;
    *y0 = (by0 + by1 - h) * 0.5f; *y1 = *y0 + h;
    return 1;
}
/*
 * The picture's four corners on the page: top left, top right, bottom right, bottom left of the picture, wherever
 * they now stand. They are kept where panels keep their tape (style 1 says so); the layer's box is what holds them.
 */
static int image_quad(const Obj *o, float q[8])
{
    if (o->style == 1) { memcpy(q, o->fr[0].xy, 8 * sizeof(float)); return pic_get(o->text) != NULL; }
    float x0, y0, x1, y1;
    int have = image_rect(o, &x0, &y0, &x1, &y1);
    const float r[8] = { x0, y0, x1, y0, x1, y1, x0, y1 };
    memcpy(q, r, sizeof(r));
    return have;
}
/* corners that can be shown: none folded in, none on another, and not nearly flat */
static int image_quad_ok(const float q[8])
{
    int pos = 0, neg = 0;
    float area = 0;
    for (int i = 0; i < 4; i++) {
        const float *a = q + 2 * i, *b = q + 2 * ((i + 1) & 3), *c = q + 2 * ((i + 2) & 3);
        float cr = (b[0] - a[0]) * (c[1] - b[1]) - (b[1] - a[1]) * (c[0] - b[0]);
        if (!isfinite(cr) || hypotf(b[0] - a[0], b[1] - a[1]) < 1.5f) return 0;
        if (cr > 0.5f) pos++; else if (cr < -0.5f) neg++; else return 0;
        area += a[0] * b[1] - a[1] * b[0];
    }
    return (pos == 4 || neg == 4) && fabsf(area) * 0.5f >= 9.0f;
}
static void image_set(Obj *o, const float q[8])
{
    o->style = 1;
    o->nfr = 0;
    memcpy(o->fr[0].xy, q, 8 * sizeof(float));
    o->x0 = o->x1 = q[0]; o->y0 = o->y1 = q[1];
    for (int i = 1; i < 4; i++) {
        if (q[2 * i] < o->x0) o->x0 = q[2 * i];
        if (q[2 * i] > o->x1) o->x1 = q[2 * i];
        if (q[2 * i + 1] < o->y0) o->y0 = q[2 * i + 1];
        if (q[2 * i + 1] > o->y1) o->y1 = q[2 * i + 1];
    }
}
static int image_inside(const float q[8], float x, float y)
{
    int in = 0;
    for (int i = 0, j = 3; i < 4; j = i++) {
        float xi = q[2 * i], yi = q[2 * i + 1], xj = q[2 * j], yj = q[2 * j + 1];
        if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
    }
    return in;
}
/*
 * Four corners X, Y (counted from their middle) and the picture's square, 0..1 both ways: fwd takes a place in the
 * picture to where it lies, inv the other way round (both as x = (m0 u + m1 v + m2) / (m6 u + m7 v + m8) and so on).
 */
static int quad_maps(const double *X, const double *Y, double fwd[9], double inv[9])
{
    double dx1 = X[1] - X[2], dx2 = X[3] - X[2], sx = X[0] - X[1] + X[2] - X[3];
    double dy1 = Y[1] - Y[2], dy2 = Y[3] - Y[2], sy = Y[0] - Y[1] + Y[2] - Y[3];
    double den = dx1 * dy2 - dy1 * dx2;
    if (fabs(den) < 1e-9) return 0;
    double G = (sx * dy2 - dx2 * sy) / den, Hh = (dx1 * sy - sx * dy1) / den;
    double A = X[1] - X[0] + G * X[1], B = X[3] - X[0] + Hh * X[3], C = X[0];
    double D = Y[1] - Y[0] + G * Y[1], E = Y[3] - Y[0] + Hh * Y[3], F = Y[0];
    const double f[9] = { A, B, C, D, E, F, G, Hh, 1 };
    const double v[9] = { E - F * Hh, C * Hh - B, B * F - C * E, F * G - D, A - C * G, C * D - A * F, D * Hh - E * G, B * G - A * Hh, A * E - B * D };
    double big = 0;
    for (int i = 0; i < 9; i++) if (fabs(v[i]) > big) big = fabs(v[i]);
    if (big < 1e-12 || fabs(v[8]) < big * 1e-9) return 0;
    for (int i = 0; i < 9; i++) { fwd[i] = f[i]; inv[i] = v[i] / big; }
    return 1;
}
#define PIC_MAPS MAX_LAYERS
static PicMap pmaps[PIC_MAPS];
static int npmap; /* begun again with the pieces */
static void image_segs(const Obj *o)
{
    float q[8];
    int have = image_quad(o, q);
    if (!have) { /* the file is gone: its place, so that the layer can be seen and taken away */
        if (!oseg_ink) { int sid = ++osid; oseg_outline(q, 4, 0.4f, 0x909090, sid); oseg_line(q[0], q[1], 0.2f, q[4], q[5], 0.2f, 0x909090, sid); }
        return;
    }
    if (oseg_ink || npmap >= PIC_MAPS) return; /* a picture is no ink */
    const Pic *p = pic_get(o->text);
    double X[4], Y[4], cx = 0, cy = 0;
    for (int i = 0; i < 4; i++) { X[i] = rv_px(q[2 * i], q[2 * i + 1]); Y[i] = rv_py(q[2 * i], q[2 * i + 1]); cx += X[i] * 0.25; cy += Y[i] * 0.25; }
    for (int i = 0; i < 4; i++) { X[i] -= cx; Y[i] -= cy; }
    double fwd[9], inv[9];
    if (!quad_maps(X, Y, fwd, inv)) return;
    int first = nsegs;
    oseg_poly(q, 4, 0xffffff, ++osid);
    if (nsegs == first) return;
    PicMap *m = &pmaps[npmap++];
    m->p = p;
    for (int i = 0; i < 9; i++) m->m[i] = (float)inv[i];
    m->ox = (float)cx; m->oy = (float)cy;
    /* the smallest copy that is not coarser than the screen, along the side that shows it largest */
    double ac = fmax(hypot(X[1] - X[0], Y[1] - Y[0]), hypot(X[2] - X[3], Y[2] - Y[3]));
    double dn = fmax(hypot(X[3] - X[0], Y[3] - Y[0]), hypot(X[2] - X[1], Y[2] - Y[1]));
    m->lv = 0;
    while (m->lv + 1 < p->n && p->w[m->lv + 1] >= ac && p->h[m->lv + 1] >= dn) m->lv++;
    segs[first].pic = m;
}
/* the knob that turns a picture: out from the middle of its top side */
static void image_knob(const float q[8], float zm, float *mx, float *my, float *kx, float *ky)
{
    float cx = (q[0] + q[2] + q[4] + q[6]) * 0.25f, cy = (q[1] + q[3] + q[5] + q[7]) * 0.25f;
    *mx = (q[0] + q[2]) * 0.5f; *my = (q[1] + q[3]) * 0.5f;
    float dx = *mx - cx, dy = *my - cy, l = hypotf(dx, dy);
    if (l < 1e-4f) { dx = 0; dy = -1; l = 1; }
    *kx = *mx + dx / l * 48.0f / zm; *ky = *my + dy / l * 48.0f / zm;
}
/*
 * The pen drags a picture: all of it (9), a corner (0..3), the middle of a side (20..23), or the knob (24).
 * As it is: a corner sizes it, the opposite corner staying; a side stretches it, the opposite side staying; the
 * knob turns it about its middle, and near level or upright it snaps. With "distort" on, a corner goes where the
 * pen goes and a side goes as the pen goes, the rest staying: the picture is pulled out of shape.
 */
static void image_drag(Obj *o, const Obj *o0, int h, float px, float py, float dx, float dy, float gx, float gy)
{
    float q0[8], q[8];
    image_quad(o0, q0);
    memcpy(q, q0, sizeof(q));
    float cx = (q0[0] + q0[2] + q0[4] + q0[6]) * 0.25f, cy = (q0[1] + q0[3] + q0[5] + q0[7]) * 0.25f;
    if (h == 9) {
        for (int i = 0; i < 4; i++) { q[2 * i] += dx; q[2 * i + 1] += dy; }
    } else if (h >= 0 && h < 4) {
        if (o->dash) { q[2 * h] = px; q[2 * h + 1] = py; }
        else {
            const float *a = q0 + 2 * ((h + 2) & 3);
            float vx = q0[2 * h] - a[0], vy = q0[2 * h + 1] - a[1], vv = vx * vx + vy * vy;
            float k = vv > 1e-6f ? ((px - a[0]) * vx + (py - a[1]) * vy) / vv : 1;
            if (k < 0.02f) k = 0.02f;
            for (int i = 0; i < 4; i++) { q[2 * i] = a[0] + (q0[2 * i] - a[0]) * k; q[2 * i + 1] = a[1] + (q0[2 * i + 1] - a[1]) * k; }
        }
    } else if (h >= 20 && h < 24) {
        int k = h - 20, k1 = (k + 1) & 3, k2 = (k + 2) & 3, k3 = (k + 3) & 3;
        if (o->dash) { q[2 * k] += dx; q[2 * k + 1] += dy; q[2 * k1] += dx; q[2 * k1 + 1] += dy; }
        else {
            float mx = (q0[2 * k] + q0[2 * k1]) * 0.5f, my = (q0[2 * k + 1] + q0[2 * k1 + 1]) * 0.5f;
            float ax = (q0[2 * k2] + q0[2 * k3]) * 0.5f, ay = (q0[2 * k2 + 1] + q0[2 * k3 + 1]) * 0.5f;
            float ux = mx - ax, uy = my - ay, l = hypotf(ux, uy);
            if (l > 1e-4f) {
                ux /= l; uy /= l;
                float sc = ((px - ax) * ux + (py - ay) * uy) / l;
                if (sc < 0.02f) sc = 0.02f;
                for (int i = 0; i < 4; i++) {
                    float t = (q0[2 * i] - ax) * ux + (q0[2 * i + 1] - ay) * uy;
                    q[2 * i] = q0[2 * i] + (sc - 1) * t * ux; q[2 * i + 1] = q0[2 * i + 1] + (sc - 1) * t * uy;
                }
            }
        }
    } else if (h == 24) {
        float an = atan2f(py - cy, px - cx) - atan2f(gy - cy, gx - cx);
        float top = atan2f(q0[3] - q0[1], q0[2] - q0[0]) + an, near = roundf(top / 1.5707963f) * 1.5707963f;
        if (fabsf(top - near) < 0.045f) an += near - top;
        float co = cosf(an), si = sinf(an);
        for (int i = 0; i < 4; i++) {
            float ux = q0[2 * i] - cx, uy = q0[2 * i + 1] - cy;
            q[2 * i] = cx + ux * co - uy * si; q[2 * i + 1] = cy + ux * si + uy * co;
        }
    }
    if (image_quad_ok(q)) image_set(o, q);
}

/*
 * Rubbing parts of a picture out. What is rubbed out is kept with the picture, point for point (its mask), so it goes
 * along when the picture is moved, turned or pulled out of shape. The eraser rubs along the pen's way; the lasso
 * takes all that the pen went round. Each time the pen is lifted, what the part was like before is put aside, so
 * that undo can bring it back.
 */
static int img_tool; /* what the pen does on an image layer: 0 moves it by its handles, 1 rubs out, 2 goes round what is taken out */
static float ie_lx, ie_ly; /* where the pen was last */
static int ie_down;
static Pic *ie_pic;
static void image_tool(int t);
static int img_size_i = 6; /* how wide the eraser of pictures is: its own place in the pen's list of widths, so the pen keeps its own */
static unsigned char *ie_before; /* the mask as it was when the pen was put down */
static int ie_x0, ie_y0, ie_x1, ie_y1; /* the part changed since */
#define IE_UNDO 12
static struct { char path[640]; uint32_t ver; int x0, y0, x1, y1; unsigned char *old; } ie_hist[IE_UNDO];
static int ie_nhist;
static int ie_maps(const Obj *o, double fwd[9], double inv[9], double *cx, double *cy)
{
    float q[8];
    double X[4], Y[4];
    if (!image_quad(o, q)) return 0;
    *cx = *cy = 0;
    for (int i = 0; i < 4; i++) { X[i] = q[2 * i]; Y[i] = q[2 * i + 1]; *cx += X[i] * 0.25; *cy += Y[i] * 0.25; }
    for (int i = 0; i < 4; i++) { X[i] -= *cx; Y[i] -= *cy; }
    return quad_maps(X, Y, fwd, inv);
}
static void ie_touch(int x0, int y0, int x1, int y1)
{
    if (x0 < ie_x0) ie_x0 = x0;
    if (y0 < ie_y0) ie_y0 = y0;
    if (x1 > ie_x1) ie_x1 = x1;
    if (y1 > ie_y1) ie_y1 = y1;
}
/* the pen is put down on the picture */
static Pic *ie_begin(const Obj *o)
{
    Pic *p = (Pic *)pic_get(o->text);
    if (!p || !pic_mask_need(p)) return NULL;
    size_t n = (size_t)p->w[0] * p->h[0];
    free(ie_before);
    ie_before = malloc(n);
    if (!ie_before) return NULL;
    memcpy(ie_before, p->mask, n);
    ie_x0 = p->w[0]; ie_y0 = p->h[0]; ie_x1 = ie_y1 = 0;
    return p;
}
/* it is lifted: 1 if something was rubbed out; then the picture's count of changes (ver) is one more */
static int ie_end(Pic *p, uint32_t ver)
{
    int changed = p && ie_before && ie_x1 > ie_x0 && ie_y1 > ie_y0;
    if (changed) {
        int w = ie_x1 - ie_x0, h = ie_y1 - ie_y0;
        unsigned char *old = malloc((size_t)w * h);
        if (ie_nhist == IE_UNDO) { free(ie_hist[0].old); memmove(ie_hist, ie_hist + 1, (IE_UNDO - 1) * sizeof(ie_hist[0])); ie_nhist--; }
        if (old) {
            for (int y = 0; y < h; y++) memcpy(old + (size_t)y * w, ie_before + (size_t)(ie_y0 + y) * p->w[0] + ie_x0, (size_t)w);
            snprintf(ie_hist[ie_nhist].path, sizeof(ie_hist[0].path), "%s", p->path);
            ie_hist[ie_nhist].ver = ver;
            ie_hist[ie_nhist].x0 = ie_x0; ie_hist[ie_nhist].y0 = ie_y0; ie_hist[ie_nhist].x1 = ie_x1; ie_hist[ie_nhist].y1 = ie_y1;
            ie_hist[ie_nhist++].old = old;
        }
        pic_mask_save(p);
    }
    free(ie_before);
    ie_before = NULL;
    return changed;
}
/* undo: the picture as it was when its count of changes was ver; 0 if that is not kept any more */
static int ie_undo(const Obj *o, uint32_t ver)
{
    Pic *p = (Pic *)pic_get(o->text);
    if (!p || !p->mask || ie_nhist < 1) return 0;
    int k = ie_nhist - 1;
    if (strcmp(ie_hist[k].path, p->path) || ie_hist[k].ver != ver || ie_hist[k].x1 > p->w[0] || ie_hist[k].y1 > p->h[0]) return 0;
    int w = ie_hist[k].x1 - ie_hist[k].x0, h = ie_hist[k].y1 - ie_hist[k].y0;
    for (int y = 0; y < h; y++) memcpy(p->mask + (size_t)(ie_hist[k].y0 + y) * p->w[0] + ie_hist[k].x0, ie_hist[k].old + (size_t)y * w, (size_t)w);
    pic_mask_show(p, ie_hist[k].x0, ie_hist[k].y0, ie_hist[k].x1, ie_hist[k].y1);
    pic_mask_save(p);
    free(ie_hist[k].old);
    ie_nhist--;
    return 1;
}
/* the eraser went from a to b on the page, r mm wide to each side */
static void ie_rub(const Obj *o, Pic *p, float ax, float ay, float bx, float by, float r)
{
    double fwd[9], inv[9], cx, cy;
    int w = p->w[0], h = p->h[0], x0 = w, y0 = h, x1 = 0, y1 = 0, whole = 0;
    if (!ie_maps(o, fwd, inv, &cx, &cy)) return;
    for (int k = 0; k < 4; k++) { /* the part of the picture it can have reached */
        double x = ((k & 1) ? fmax(ax, bx) + r : fmin(ax, bx) - r) - cx, y = ((k & 2) ? fmax(ay, by) + r : fmin(ay, by) - r) - cy;
        double wq = inv[6] * x + inv[7] * y + inv[8];
        if (wq * inv[8] <= 1e-9 * inv[8] * inv[8]) { whole = 1; break; }
        double u = (inv[0] * x + inv[1] * y + inv[2]) / wq * w, v = (inv[3] * x + inv[4] * y + inv[5]) / wq * h;
        if (u < x0) x0 = (int)floor(u);
        if (v < y0) y0 = (int)floor(v);
        if (u > x1) x1 = (int)ceil(u);
        if (v > y1) y1 = (int)ceil(v);
    }
    if (whole) { x0 = y0 = 0; x1 = w; y1 = h; }
    x0 -= 1; y0 -= 1; x1 += 2; y1 += 2;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) return;
    float dx = bx - ax, dy = by - ay, dd = dx * dx + dy * dy;
    int hit = 0;
    for (int y = y0; y < y1; y++) {
        double v = (y + 0.5) / h;
        for (int x = x0; x < x1; x++) {
            double u = (x + 0.5) / w, wq = fwd[6] * u + fwd[7] * v + 1;
            if (wq < 1e-6) continue;
            float px = (float)((fwd[0] * u + fwd[1] * v + fwd[2]) / wq + cx), py = (float)((fwd[3] * u + fwd[4] * v + fwd[5]) / wq + cy);
            float t = dd > 1e-9f ? ((px - ax) * dx + (py - ay) * dy) / dd : 0;
            t = t < 0 ? 0 : t > 1 ? 1 : t;
            float ex = px - (ax + dx * t), ey = py - (ay + dy * t), d = sqrtf(ex * ex + ey * ey);
            if (d >= r) continue;
            /* soft over the last tenth of its width, at least so that its edge is smooth */
            float c = (r - d) / (r * 0.12f + 1e-6f);
            int left = c >= 1 ? 0 : 255 - (int)(c * 255);
            size_t i = (size_t)y * w + x;
            if (left < p->mask[i]) { p->mask[i] = (unsigned char)left; hit = 1; }
        }
    }
    if (!hit) return;
    pic_mask_show(p, x0, y0, x1, y1);
    ie_touch(x0, y0, x1, y1);
}
/* all that lies within the outline pts (n points on the page) is taken out */
static void ie_cut(const Obj *o, Pic *p, const float *pts, int n)
{
    double fwd[9], inv[9], cx, cy;
    int w = p->w[0], h = p->h[0];
    if (n < 3 || !ie_maps(o, fwd, inv, &cx, &cy)) return;
    float *qx = malloc((size_t)n * sizeof(float)), *qy = malloc((size_t)n * sizeof(float)), *cov = malloc((size_t)(w + 1) * sizeof(float));
    float *xs = malloc((size_t)n * sizeof(float));
    float miny = 1e9f, maxy = -1e9f;
    int ok = qx && qy && cov && xs;
    for (int i = 0; ok && i < n; i++) { /* a straight line on the page is one in the picture: the outline as it lies there */
        double x = pts[2 * i] - cx, y = pts[2 * i + 1] - cy, wq = inv[6] * x + inv[7] * y + inv[8];
        if (wq * inv[8] <= 1e-9 * inv[8] * inv[8]) { ok = 0; break; }
        qx[i] = (float)((inv[0] * x + inv[1] * y + inv[2]) / wq * w);
        qy[i] = (float)((inv[3] * x + inv[4] * y + inv[5]) / wq * h);
        if (qy[i] < miny) miny = qy[i];
        if (qy[i] > maxy) maxy = qy[i];
    }
    if (ok) {
        int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy), tx0 = w, tx1 = 0, ty0 = h, ty1 = 0;
        if (y0 < 0) y0 = 0;
        if (y1 > h) y1 = h;
        for (int y = y0; y < y1; y++) {
            int rx0 = w, rx1 = 0;
            memset(cov, 0, (size_t)(w + 1) * sizeof(float));
            for (int sub = 0; sub < 4; sub++) { /* four lines through every row of points, for a smooth edge */
                float sy = y + (sub + 0.5f) * 0.25f;
                int nx = 0;
                for (int i = 0, j = n - 1; i < n; j = i++)
                    if ((qy[i] > sy) != (qy[j] > sy)) xs[nx++] = qx[i] + (sy - qy[i]) * (qx[j] - qx[i]) / (qy[j] - qy[i]);
                for (int a = 1; a < nx; a++) { float t = xs[a]; int b = a - 1; while (b >= 0 && xs[b] > t) { xs[b + 1] = xs[b]; b--; } xs[b + 1] = t; }
                for (int a = 0; a + 1 < nx; a += 2) {
                    float fa = xs[a] < 0 ? 0 : xs[a], fb = xs[a + 1] > w ? w : xs[a + 1];
                    if (fb <= fa) continue;
                    int ia = (int)fa, ib = (int)fb;
                    if (ia == ib) cov[ia] += (fb - fa) * 0.25f;
                    else {
                        cov[ia] += (ia + 1 - fa) * 0.25f;
                        for (int x = ia + 1; x < ib; x++) cov[x] += 0.25f;
                        if (ib < w) cov[ib] += (fb - ib) * 0.25f;
                    }
                    if (ia < rx0) rx0 = ia;
                    if (ib + 1 > rx1) rx1 = ib + 1;
                }
            }
            if (rx1 > w) rx1 = w;
            for (int x = rx0; x < rx1; x++) {
                int left = 255 - (int)(cov[x] * 255 + 0.5f);
                size_t i = (size_t)y * w + x;
                if (left < 0) left = 0;
                if (left < p->mask[i]) {
                    p->mask[i] = (unsigned char)left;
                    if (x < tx0) tx0 = x;
                    if (x + 1 > tx1) tx1 = x + 1;
                    if (y < ty0) ty0 = y;
                    ty1 = y + 1;
                }
            }
        }
        if (tx1 > tx0 && ty1 > ty0) { pic_mask_show(p, tx0, ty0, tx1, ty1); ie_touch(tx0, ty0, tx1, ty1); }
    }
    free(qx); free(qy); free(cov); free(xs);
}
/* all that was rubbed out comes back */
static int ie_restore(const Obj *o, uint32_t ver)
{
    Pic *p = (Pic *)pic_get(o->text);
    if (!p || !p->mask || !ie_begin(o)) return 0;
    size_t n = (size_t)p->w[0] * p->h[0];
    int any = 0;
    for (size_t i = 0; i < n && !any; i++) any = p->mask[i] != 255;
    if (any) {
        memset(p->mask, 255, n);
        pic_mask_show(p, 0, 0, p->w[0], p->h[0]);
        ie_touch(0, 0, p->w[0], p->h[0]);
    }
    return ie_end(p, ver);
}

/* the outline of a panel that floats, made larger all round by grow mm; how many points */
static int float_poly(int kind, const float *t, float grow, float *q)
{
    if (FLOAT_ROUND(kind)) return ring_loop(TAPE_ROUND, t, grow, q);
    const float *c = t + 8;
    float area = 0;
    for (int i = 0; i < 4; i++) { int j = (i + 1) % 4; area += c[2 * i] * c[2 * j + 1] - c[2 * j] * c[2 * i + 1]; }
    float sg = area < 0 ? -1.0f : 1.0f;
    for (int i = 0; i < 4; i++) { /* each corner goes outwards along the middle between its two sides */
        int a = (i + 3) % 4, b = (i + 1) % 4;
        float e1x = c[2 * i] - c[2 * a], e1y = c[2 * i + 1] - c[2 * a + 1], e2x = c[2 * b] - c[2 * i], e2y = c[2 * b + 1] - c[2 * i + 1];
        float l1 = sqrtf(e1x * e1x + e1y * e1y), l2 = sqrtf(e2x * e2x + e2y * e2y);
        if (l1 < 1e-4f) { e1x = 1; e1y = 0; } else { e1x /= l1; e1y /= l1; }
        if (l2 < 1e-4f) { e2x = 1; e2y = 0; } else { e2x /= l2; e2y /= l2; }
        float n1x = sg * e1y, n1y = -sg * e1x, n2x = sg * e2y, n2y = -sg * e2x, d = 1 + n1x * n2x + n1y * n2y;
        if (d < 0.3f) d = 0.3f; /* a very sharp corner does not shoot out */
        q[2 * i] = c[2 * i] + (n1x + n2x) * grow / d;
        q[2 * i + 1] = c[2 * i + 1] + (n1y + n2y) * grow / d;
    }
    return 4;
}
/* is the point inside the panel that floats? */
static int float_inside(int kind, const float *t, float x, float y)
{
    float q[RING_PTS * 2];
    int n = float_poly(kind, t, 0, q), in = 0;
    for (int i = 0, j = n - 1; i < n; j = i++)
        if ((q[2 * i + 1] > y) != (q[2 * j + 1] > y) && x < (q[2 * j] - q[2 * i]) * (y - q[2 * i + 1]) / (q[2 * j + 1] - q[2 * i + 1]) + q[2 * i]) in = !in;
    return in;
}
/* the corners of the box are handles 0, 1, 3, 5 (4 is not free: it would read as the cut of a new strip) */
static const int float_hv[4] = { 0, 1, 3, 5 };

/* The pieces laid down since first (as ink: the strokes since first_st) show only where the cut-outs allow. c: one
   after the other, each as 1 (it shows outside the shape), the number of its corners, their x and y in page mm. */
static void oseg_cut(int first, int first_st, const float *c, int len)
{
    if (len <= 0) return;
    if (oseg_ink) {
        for (int i = first_st; i < nstrokes; i++) {
            float *m = malloc((size_t)len * sizeof(float));
            if (!m) return;
            memcpy(m, c, (size_t)len * sizeof(float));
            free(strokes[i].clip);
            strokes[i].clip = m;
            strokes[i].clip_len = len;
        }
        return;
    }
    if (first >= nsegs) return;
    if (npoly + (size_t)len > cappoly) {
        cappoly = (npoly + (size_t)len) * 2;
        polybuf = realloc(polybuf, cappoly * sizeof(float));
        if (!polybuf) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    float *d = polybuf + npoly;
    for (int k = 0; k + 2 <= len;) {
        int n = (int)c[k + 1];
        d[k] = c[k]; d[k + 1] = c[k + 1];
        for (int v = 0; v < n; v++) {
            d[k + 2 + 2 * v] = rv_px(c[k + 2 + 2 * v], c[k + 3 + 2 * v]);
            d[k + 3 + 2 * v] = rv_py(c[k + 2 + 2 * v], c[k + 3 + 2 * v]);
        }
        k += 2 + 2 * n;
    }
    for (int k = first; k < nsegs; k++) { segs[k].clip_off = npoly; segs[k].clip_len = len; }
    npoly += (size_t)len;
}

/*
 * Panels are what masking tape leaves open. Every strip of tape covers what
 * lies below it with paper white; all strips together are one shape, and
 * that shape has an outline. The outline is made by laying the same shape
 * down larger in black first: what sticks out from under the white is the
 * line (twice for a double line).
 */
static void panels_segs(const Obj *o)
{
    float w = o->line, grow[4] = { 0, 0, 0, 0 };
    int passes = 1;
    if (o->style == 0) { passes = 2; grow[0] = w; }
    if (o->style == 1) { passes = 4; grow[0] = 3 * w; grow[1] = 2 * w; grow[2] = w; }
    for (int k = 0; k < passes; k++) {
        int sid = ++osid;
        uint32_t color = ((passes - 1 - k) & 1) ? 0x000000 : PAPER_RGB; /* the last one is the tape itself, of the paper's colour */
        for (int f = 0; f < o->nfr; f++) {
            float p[8];
            if (o->fr[f].n == TAPE_ROUND || o->fr[f].n == TAPE_ROUNDED) {
                float q[(2 * RING_PTS + 4) * 2];
                oseg_poly(q, ring_poly(o->fr[f].n, o->fr[f].xy, grow[k], q), color, sid);
                continue;
            }
            if (o->fr[f].n == FREE_BOX) { float_poly(FREE_BOX, o->fr[f].xy, grow[k], p); oseg_poly(p, 4, color, sid); continue; } /* tape of a free shape */
            if (o->fr[f].n != 2) continue;
            tape_rect(o->fr[f].xy, grow[k], p);
            oseg_poly(p, 4, color, sid);
        }
    }
    /* the panels that float lie on top of all that, each with its own outline, the later ones over the earlier */
    for (int f = 0; f < o->nfr; f++) {
        int clear = FLOAT_CLEAR(o->fr[f].n);
        if (!IS_FLOAT(o->fr[f].n) || o->fr[f].n == FREE_BOX) continue;
        for (int k = 0; k < passes - clear; k++) { /* one with nothing in it: no white at the end, and all of it cut open */
            float q[RING_PTS * 2], c[2 + RING_PTS * 2];
            uint32_t color = ((passes - 1 - k) & 1) ? 0x000000 : PAPER_RGB;
            int first = nsegs, first_st = nstrokes;
            oseg_poly(q, float_poly(o->fr[f].n, o->fr[f].xy, grow[k], q), color, ++osid);
            if (clear) {
                c[0] = 1;
                c[1] = (float)float_poly(o->fr[f].n, o->fr[f].xy, 0, c + 2);
                oseg_cut(first, first_st, c, 2 + 2 * (int)c[1]);
            }
        }
    }
}

/* the part of the line p + t d that lies in the box: narrows t0..t1, returns 0 if nothing is left */
static int box_clip(float px, float py, float dx, float dy, const Obj *o, float *t0, float *t1)
{
    float lo[2] = { o->x0 < o->x1 ? o->x0 : o->x1, o->y0 < o->y1 ? o->y0 : o->y1 };
    float hi[2] = { o->x0 < o->x1 ? o->x1 : o->x0, o->y0 < o->y1 ? o->y1 : o->y0 };
    float p[2] = { px, py }, d[2] = { dx, dy };
    for (int k = 0; k < 2; k++) {
        if (fabsf(d[k]) < 1e-6f) {
            if (p[k] < lo[k] || p[k] > hi[k]) return 0;
            continue;
        }
        float a = (lo[k] - p[k]) / d[k], b = (hi[k] - p[k]) / d[k];
        if (a > b) { float t = a; a = b; b = t; }
        if (a > *t0) *t0 = a;
        if (b < *t1) *t1 = b;
    }
    return *t0 < *t1;
}

static void effect_segs(const Obj *o)
{
    float cx, cy, a, b;
    obj_box(o, &cx, &cy, &a, &b);
    int N = o->count < 4 ? 4 : o->count > 400 ? 400 : o->count;
    float rmin = (a < b ? a : b), hw = o->line * 0.5f;
    orng = o->seed | 1;
    if (o->style == 1) { /* speed lines: parallel, towards the knob */
        float dx = o->tx - cx, dy = o->ty - cy, len = sqrtf(dx * dx + dy * dy);
        if (len < 0.5f) { dx = 1; dy = 0; } else { dx /= len; dy /= len; }
        float R = sqrtf(a * a + b * b);
        int sid = ++osid;
        for (int i = 0; i < N; i++) {
            float s = (ornd() * 2 - 1) * R, t0 = -R, t1 = R, w = hw * (0.4f + 0.6f * ornd()), cut = ornd();
            float px = cx - dy * s, py = cy + dx * s;
            if (!box_clip(px, py, dx, dy, o, &t0, &t1)) continue;
            float te = t0 + (t1 - t0) * (1.0f - o->gap * cut);
            oseg_line(px + dx * t0, py + dy * t0, w, px + dx * te, py + dy * te, 0.02f, o->color, sid);
        }
        return;
    }
    if (o->style == 2) { /* a burst: a spiky shape around the knob */
        float p[2 * 122];
        int K = N / 4 < 8 ? 8 : N / 4 > 60 ? 60 : N / 4, n = 0;
        for (int i = 0; i < 2 * K; i++) {
            float th = (i + 0.3f * (ornd() - 0.5f)) * 6.2831853f / (2 * K), dx = cosf(th), dy = sinf(th);
            float t0 = 0, t1 = 1e6f, r = ornd();
            if (!box_clip(o->tx, o->ty, dx, dy, o, &t0, &t1)) continue;
            float t = (i & 1) ? o->gap * rmin * (0.9f + 0.5f * r) : t1 * (0.75f + 0.25f * r);
            if (t > t1) t = t1;
            p[2 * n] = o->tx + dx * t; p[2 * n + 1] = o->ty + dy * t;
            n++;
        }
        oseg_poly(p, n, o->color, ++osid);
        if (o->color != 0 && n >= 3) oseg_outline(p, n, o->line, 0x000000, ++osid);
        return;
    }
    /* focus lines: from the edge of the box towards the knob, leaving the middle open */
    int sid = ++osid;
    for (int i = 0; i < N; i++) {
        float th = (i + ornd()) * 6.2831853f / N, dx = cosf(th), dy = sinf(th);
        float t0 = 0, t1 = 1e6f, w = hw * (0.4f + 0.6f * ornd()), rin = o->gap * rmin * (0.85f + 0.5f * ornd());
        if (!box_clip(o->tx, o->ty, dx, dy, o, &t0, &t1)) continue;
        if (rin > t0) t0 = rin;
        if (t0 >= t1) continue;
        oseg_line(o->tx + dx * t1, o->ty + dy * t1, w, o->tx + dx * t0, o->ty + dy * t0, 0.02f, o->color, sid);
    }
}

/*
 * Perspective helpers: lines to draw along. Like every object they are part
 * of the picture (and of an export) for as long as their layer is shown.
 *   style 0  one point: lines to a vanishing point, and the horizon through it
 *   style 1  two point: two vanishing points; the horizon runs through both
 *   style 2  three point: a third one above or below
 *   style 3  spheric: the curved lines of a fisheye view, in the oval the box holds
 *   style 4  grid: squares of a set size
 *   style 5  isometric: upright lines and lines 30 degrees up to either side, edges of a set length
 * The first vanishing point is the knob (tx, ty); the second and third are
 * kept in fr[0].xy. All lines end at the box.
 */
static int guide_vps(const Obj *o) { return o->style == 0 ? 1 : o->style == 1 ? 2 : o->style == 2 ? 3 : 0; }

static void guide_vp(const Obj *o, int i, float *x, float *y)
{
    if (i == 0) { *x = o->tx; *y = o->ty; }
    else { *x = o->fr[0].xy[2 * (i - 1)]; *y = o->fr[0].xy[2 * (i - 1) + 1]; }
}

/* where the vanishing points stand when a kind is chosen */
static void guide_place(Obj *o)
{
    float cx = (o->x0 + o->x1) * 0.5f, cy = (o->y0 + o->y1) * 0.5f, b = fabsf(o->y1 - o->y0) * 0.5f;
    float xl = o->x0 < o->x1 ? o->x0 : o->x1, xr = o->x0 < o->x1 ? o->x1 : o->x0;
    if (o->style == 0) { o->tx = cx; o->ty = cy; return; }
    o->tx = xl; o->ty = cy - (o->style == 2 ? b * 0.4f : 0);
    o->fr[0].xy[0] = xr; o->fr[0].xy[1] = o->ty;
    o->fr[0].xy[2] = cx; o->fr[0].xy[3] = cy + b * 1.6f;
}

/* n lines from a vanishing point, spread evenly over the box (all round, if the point lies in it) */
static void guide_rays(const Obj *o, float vx, float vy, int n, float hw, uint32_t color)
{
    float xl = o->x0 < o->x1 ? o->x0 : o->x1, xr = o->x0 < o->x1 ? o->x1 : o->x0;
    float yt = o->y0 < o->y1 ? o->y0 : o->y1, yb = o->y0 < o->y1 ? o->y1 : o->y0;
    int inside = vx > xl && vx < xr && vy > yt && vy < yb, sid = ++osid;
    float from = 0, to = 6.2831853f;
    if (!inside) { /* the angles between which the box is seen from the point */
        float mid = atan2f((yt + yb) * 0.5f - vy, (xl + xr) * 0.5f - vx), lo = 0, hi = 0;
        for (int c = 0; c < 4; c++) {
            float d = atan2f(((c & 2) ? yb : yt) - vy, ((c & 1) ? xr : xl) - vx) - mid;
            while (d > 3.14159265f) d -= 6.2831853f;
            while (d < -3.14159265f) d += 6.2831853f;
            if (d < lo) lo = d;
            if (d > hi) hi = d;
        }
        from = mid + lo; to = mid + hi;
    }
    for (int i = 0; i < n; i++) {
        float th = inside ? from + (to - from) * i / n : from + (to - from) * (i + 0.5f) / n;
        float dx = cosf(th), dy = sinf(th), t0 = 0, t1 = 1e6f;
        if (!box_clip(vx, vy, dx, dy, o, &t0, &t1)) continue;
        oseg_line(vx + dx * t0, vy + dy * t0, hw, vx + dx * t1, vy + dy * t1, hw, color, sid);
    }
}

static void guide_segs(const Obj *o)
{
    static const uint32_t cols[3][4] = { { 0x2f7fff, 0xe0403a, 0x2fa84f, 0x808080 },   /* each point its own colour */
                                         { 0x2f7fff, 0x2f7fff, 0x2f7fff, 0x2f7fff },
                                         { 0x000000, 0x000000, 0x000000, 0x000000 } };
    const uint32_t *col = cols[o->look >= 0 && o->look < 3 ? o->look : 0];
    float cx, cy, a, b, hw = o->line * 0.5f;
    obj_box(o, &cx, &cy, &a, &b);
    int N = o->count < 4 ? 4 : o->count > 128 ? 128 : o->count, nv = guide_vps(o);
    if (nv > 0) {
        /* the horizon: level through the one point, or through the first two */
        float hx = 1, hy = 0, t0 = -1e6f, t1 = 1e6f;
        if (nv >= 2) {
            hx = o->fr[0].xy[0] - o->tx; hy = o->fr[0].xy[1] - o->ty;
            float l = sqrtf(hx * hx + hy * hy);
            if (l < 0.01f) { hx = 1; hy = 0; } else { hx /= l; hy /= l; }
        }
        if (box_clip(o->tx, o->ty, hx, hy, o, &t0, &t1))
            oseg_line(o->tx + hx * t0, o->ty + hy * t0, hw * 1.8f, o->tx + hx * t1, o->ty + hy * t1, hw * 1.8f, col[3], ++osid);
        for (int i = 0; i < nv; i++) {
            float vx, vy;
            guide_vp(o, i, &vx, &vy);
            guide_rays(o, vx, vy, N, hw, col[i]);
        }
        return;
    }
    if (o->style == 4) { /* a grid, counted from the box's top left corner; the box itself closes it */
        float sp = o->size < 1 ? 1 : o->size;
        int sid = ++osid;
        for (float x = cx - a; x <= cx + a + 0.01f; x += sp) oseg_line(x, cy - b, hw, x, cy + b, hw, col[0], sid);
        for (float y = cy - b; y <= cy + b + 0.01f; y += sp) oseg_line(cx - a, y, hw, cx + a, y, hw, col[0], sid);
        oseg_line(cx + a, cy - b, hw, cx + a, cy + b, hw, col[0], sid);
        oseg_line(cx - a, cy + b, hw, cx + a, cy + b, hw, col[0], sid);
        return;
    }
    if (o->style == 5) { /* isometric: three sets of lines through the middle of the box, 60 degrees apart */
        static const float dir[3][2] = { { 0, 1 }, { 0.8660254f, -0.5f }, { 0.8660254f, 0.5f } };
        float d = (o->size < 1 ? 1 : o->size) * 0.8660254f; /* between two lines, for edges of the set length */
        int K = (int)((a + b) / d) + 1;
        for (int f = 0; f < 3; f++) {
            float dx = dir[f][0], dy = dir[f][1];
            int sid = ++osid;
            for (int i = -K; i <= K; i++) {
                float px = cx - dy * d * i, py = cy + dx * d * i, t0 = -1e6f, t1 = 1e6f;
                if (!box_clip(px, py, dx, dy, o, &t0, &t1) || t1 - t0 < 0.01f) continue;
                oseg_line(px + dx * t0, py + dy * t0, hw, px + dx * t1, py + dy * t1, hw, col[f], sid);
            }
        }
        return;
    }
    /* spheric: curves from top to bottom and from side to side, as on a globe seen head on, and lines to the middle */
    enum { STEPS = 32 };
    int n = N / 4 < 3 ? 3 : N / 4, sid1 = ++osid, sid2 = ++osid, sid3 = ++osid, sid4 = ++osid;
    for (int fam = 0; fam < 2; fam++)
        for (int i = -n; i <= n; i++) {
            float sg = (float)i / (n + 1), c = fabsf(sg) > 1e-4f ? (sg * sg - 1) / (2 * sg) : 0, R = fabsf(sg - c);
            float px = 0, py = 0;
            for (int k = 0; k <= STEPS; k++) {
                float v = -1.0f + 2.0f * k / STEPS, u = 0;
                if (fabsf(sg) > 1e-4f) { float q = R * R - v * v; u = c + (sg > 0 ? 1 : -1) * sqrtf(q > 0 ? q : 0); }
                float x = cx + a * (fam ? v : u), y = cy + b * (fam ? u : v);
                if (k) oseg_line(px, py, hw, x, y, hw, col[fam], fam ? sid2 : sid1);
                px = x; py = y;
            }
        }
    for (int i = 0; i < 2 * n + 2; i++) { /* to the middle */
        float th = (i + 0.5f) * 6.2831853f / (2 * n + 2);
        oseg_line(cx, cy, hw, cx + a * cosf(th), cy + b * sinf(th), hw, col[2], sid3);
    }
    for (int k = 0; k < 96; k++) { /* the oval round it */
        float t0 = k * 6.2831853f / 96, t1 = (k + 1) * 6.2831853f / 96;
        oseg_line(cx + a * cosf(t0), cy + b * sinf(t0), hw * 1.8f, cx + a * cosf(t1), cy + b * sinf(t1), hw * 1.8f, col[3], sid4);
    }
}


/*
 * 3D helpers: a small scene of simple bodies, seen through a camera and drawn
 * as lines to draw along. The scene is measured in mm, y upwards; the camera
 * looks at its middle from a distance (tdx), turned round it (rot) and raised
 * above it (tail).
 *   style 0  perspective   1  isometric (no vanishing points)   2  spheric (a fisheye)
 *   font     the lens: 0 wide, 1 normal, 2 long
 * The bodies are kept in fr[]: n is the kind, xy = where the middle of its
 * base is (x, y, z), its width, height and depth, how far it is turned about
 * its upright axis (as the first build kept it), and then how it is turned in
 * space, as a quaternion (w, x, y, z; all 0 = only the turn before counts).
 * A wheel is a cylinder with a hole through it: round (width = depth = twice its
 * outer radius), its height how thick it is, and xy[12] the radius of the hole.
 * The last place of fr[] holds more of the camera: the point it looks at
 * (x, y, z), how far it is tilted to the side, and the view shown: 0 the
 * camera's, or one without perspective to build the scene in: 1 from the
 * top, 2 from the front, 3 from the left; and then whether bodies hide what
 * lies behind them (1) or all lines show (0).
 * All lines end at the box.
 */
#define H3_X(o) ((o)->fr[MAX_FRAMES - 1].xy)
static int h3_viewof(const Obj *o) { int v = (int)H3_X(o)[4]; return v >= 1 && v <= 3 ? v : 0; }
typedef struct { int kind; float cx, cy, f, D, C[3], R[3], U[3], F[3]; } H3Cam;

static void h3_cam(const Obj *o, H3Cam *c)
{
    static const float lens[3] = { 0.7f, 1.2f, 2.4f };
    float sy = sinf(o->rot), cy = cosf(o->rot), sp = sinf(o->tail), cp = cosf(o->tail);
    c->kind = o->style;
    c->cx = (o->x0 + o->x1) * 0.5f;
    c->cy = (o->y0 + o->y1) * 0.5f;
    c->f = fabsf(o->x1 - o->x0) * 0.5f * lens[o->font >= 0 && o->font < 3 ? o->font : 1];
    c->D = o->tdx < 40 ? 40 : o->tdx;
    c->F[0] = -cp * sy; c->F[1] = -sp; c->F[2] = -cp * cy;
    c->R[0] = cy; c->R[1] = 0; c->R[2] = -sy;
    c->U[0] = -sy * sp; c->U[1] = cp; c->U[2] = -cy * sp;
    int view = h3_viewof(o);
    if (view) { /* straight from the top, the front or the left, and flat */
        static const float ax[3][9] = { { 0, -1, 0,  1, 0, 0,  0, 0, -1 }, { 0, 0, -1,  1, 0, 0,  0, 1, 0 }, { 1, 0, 0,  0, 0, 1,  0, 1, 0 } };
        for (int k = 0; k < 3; k++) { c->F[k] = ax[view - 1][k]; c->R[k] = ax[view - 1][3 + k]; c->U[k] = ax[view - 1][6 + k]; }
        c->kind = 1;
    } else if (H3_X(o)[3] != 0) { /* tilted to the side */
        float cr = cosf(H3_X(o)[3]), sr = sinf(H3_X(o)[3]);
        for (int k = 0; k < 3; k++) {
            float r = c->R[k], u = c->U[k];
            c->R[k] = r * cr + u * sr;
            c->U[k] = -r * sr + u * cr;
        }
    }
    for (int k = 0; k < 3; k++) c->C[k] = H3_X(o)[k] - c->D * c->F[k];
}

/* a point of the scene as the camera has it: to the right, upwards, ahead */
static void h3_view(const H3Cam *c, const float *p, float *v)
{
    float d[3] = { p[0] - c->C[0], p[1] - c->C[1], p[2] - c->C[2] };
    v[0] = d[0] * c->R[0] + d[1] * c->R[1] + d[2] * c->R[2];
    v[1] = d[0] * c->U[0] + d[1] * c->U[1] + d[2] * c->U[2];
    v[2] = d[0] * c->F[0] + d[1] * c->F[1] + d[2] * c->F[2];
}

/* where on the page the camera sees it; 0 if it does not */
static int h3_proj(const H3Cam *c, const float *v, float *x, float *y)
{
    if (c->kind == 1) {
        float s = c->f / c->D;
        *x = c->cx + v[0] * s; *y = c->cy - v[1] * s;
        return 1;
    }
    if (c->kind == 2) { /* as far from the middle as the angle to the point is wide */
        float r = sqrtf(v[0] * v[0] + v[1] * v[1]), th = atan2f(r, v[2]);
        if (th > 2.7f) return 0;
        float k = r > 1e-6f ? c->f * th / r : 0;
        *x = c->cx + v[0] * k; *y = c->cy - v[1] * k;
        return 1;
    }
    if (v[2] < 1.0f) return 0;
    *x = c->cx + c->f * v[0] / v[2]; *y = c->cy - c->f * v[1] / v[2];
    return 1;
}

static int h3_page(const H3Cam *c, const float *p, float *x, float *y)
{
    float v[3];
    h3_view(c, p, v);
    return h3_proj(c, v, x, y);
}

/* the line of sight through a place on the page: where it starts and where it goes */
static void h3_ray(const H3Cam *c, float px, float py, float *O, float *d)
{
    float u = px - c->cx, w = -(py - c->cy), a = 0, b = 0, e = 1;
    for (int k = 0; k < 3; k++) O[k] = c->C[k];
    if (c->kind == 1) {
        float s = c->D / c->f;
        for (int k = 0; k < 3; k++) O[k] += c->R[k] * u * s + c->U[k] * w * s;
    } else if (c->kind == 2) {
        float r = sqrtf(u * u + w * w), th = r / c->f;
        if (th > 2.7f) th = 2.7f;
        if (r > 1e-6f) { a = sinf(th) * u / r; b = sinf(th) * w / r; }
        e = cosf(th);
    } else { a = u / c->f; b = w / c->f; }
    for (int k = 0; k < 3; k++) d[k] = c->R[k] * a + c->U[k] * b + c->F[k] * e;
}

/* how a body is turned, as a quaternion */
static void h3_quat(const float *t, float *q)
{
    float n = t[7] * t[7] + t[8] * t[8] + t[9] * t[9] + t[10] * t[10];
    if (n < 0.25f) { q[0] = cosf(t[6] * 0.5f); q[1] = 0; q[2] = sinf(t[6] * 0.5f); q[3] = 0; return; }
    n = 1.0f / sqrtf(n);
    for (int k = 0; k < 4; k++) q[k] = t[7 + k] * n;
}

/* the same as three rows of three: m times a place of the body gives its direction in the scene */
static void h3_mat(const float *t, float *m)
{
    float q[4];
    h3_quat(t, q);
    float w = q[0], x = q[1], y = q[2], z = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - w * z);     m[2] = 2 * (x * z + w * y);
    m[3] = 2 * (x * y + w * z);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - w * x);
    m[6] = 2 * (x * z - w * y);     m[7] = 2 * (y * z + w * x);     m[8] = 1 - 2 * (x * x + y * y);
}

/* a place of a body, given from the middle of its base, in the scene */
static void h3_world(const float *t, float lx, float ly, float lz, float *p)
{
    float m[9];
    h3_mat(t, m);
    for (int k = 0; k < 3; k++) p[k] = t[k] + m[3 * k] * lx + m[3 * k + 1] * ly + m[3 * k + 2] * lz;
}

/* a body's handles: 0 the middle of its base, 1 its top, 2 and 3 its width and depth.
   A wheel (it alone has a hole, t[12]): 2 its outer edge and 3 the edge of its hole, both on its top */
static void h3_handle(const float *t, int v, float *p)
{
    if (t[12] > 0 && (v == 2 || v == 3)) { h3_world(t, v == 2 ? t[3] * 0.5f : t[12], t[4], 0, p); return; }
    h3_world(t, v == 2 ? t[3] * 0.5f : 0, v == 1 ? t[4] : 0, v == 3 ? t[5] * 0.5f : 0, p);
}

/* the middle of a body: what it is turned about */
static void h3_pivot(const float *t, float *p) { h3_world(t, 0, t[4] * 0.5f, 0, p); }

/* where the grip of the handle that turns a body lies on the page: at the end of an arm from the body's middle,
   to the right while it rests, towards the pen while it is held */
#define H3_ARM_PX 78.0f
static int h3_turn_grip(const H3Cam *c, const float *t, int held, float penx, float peny, float z, float *mx, float *my, float *x, float *y)
{
    float p[3], dx = 1, dy = 0;
    h3_pivot(t, p);
    if (!h3_page(c, p, mx, my)) return 0;
    if (held) {
        float l = sqrtf((penx - *mx) * (penx - *mx) + (peny - *my) * (peny - *my));
        if (l > 1e-4f) { dx = (penx - *mx) / l; dy = (peny - *my) / l; }
    }
    *x = *mx + dx * H3_ARM_PX / z;
    *y = *my + dy * H3_ARM_PX / z;
    return 1;
}

/*
 * Hiding what lies behind: the bodies as things that block the view. A box,
 * a cylinder or a ball (each may be squashed), with its middle, how it is
 * turned, and half its sizes.
 */
typedef struct { int kind; float c[3], m[9], s[3], r, hole; } H3Occ; /* hole: of a cylinder, in parts of its radius */
#define H3_OCC_MAX (MAX_FRAMES * 8)
static H3Occ h3_occ[H3_OCC_MAX];
static int h3_nocc, h3_hide, h3_fresh;

/* is the place p of the scene hidden from the camera by one of them? */
static int h3_hidden(const H3Cam *c, const float *p)
{
    float O[3], d[3];
    for (int k = 0; k < 3; k++) {
        O[k] = c->kind == 1 ? p[k] - c->F[k] * 6000.0f : c->C[k];
        d[k] = p[k] - O[k];
    }
    float dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    if (dd < 1e-6f) return 0;
    for (int i = 0; i < h3_nocc; i++) {
        const H3Occ *q = &h3_occ[i];
        float w[3] = { O[0] - q->c[0], O[1] - q->c[1], O[2] - q->c[2] };
        /* far from the line of sight: not this one */
        float wd = w[0] * d[0] + w[1] * d[1] + w[2] * d[2], ww = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
        if (ww - wd * wd / dd > q->r * q->r) continue;
        float o[3], e[3], t0 = 0, t1 = 0.996f;
        for (int k = 0; k < 3; k++) { /* the line of sight as the body has it, the body made one unit big */
            o[k] = (q->m[k] * w[0] + q->m[3 + k] * w[1] + q->m[6 + k] * w[2]) / q->s[k];
            e[k] = (q->m[k] * d[0] + q->m[3 + k] * d[1] + q->m[6 + k] * d[2]) / q->s[k];
        }
        int miss = 0;
        for (int k = 0; k < 3 && !miss; k++) { /* between two sides: all three ways for a box, upright only for a cylinder */
            if (q->kind == 2 || (q->kind == 1 && k != 1)) continue;
            if (fabsf(e[k]) < 1e-9f) { miss = fabsf(o[k]) > 1; continue; }
            float a = (-1 - o[k]) / e[k], b = (1 - o[k]) / e[k];
            if (a > b) { float t = a; a = b; b = t; }
            if (a > t0) t0 = a;
            if (b < t1) t1 = b;
        }
        if (miss) continue;
        if (q->kind) { /* within the round of a cylinder, or of a ball */
            float A = e[0] * e[0] + e[2] * e[2], B = o[0] * e[0] + o[2] * e[2], Cq = o[0] * o[0] + o[2] * o[2] - 1;
            if (q->kind == 2) { A += e[1] * e[1]; B += o[1] * e[1]; Cq += o[1] * o[1]; }
            if (A < 1e-12f) { if (Cq > 0) continue; }
            else {
                float disc = B * B - A * Cq;
                if (disc <= 0) continue;
                disc = sqrtf(disc);
                float a = (-B - disc) / A, b = (-B + disc) / A;
                if (a > t0) t0 = a;
                if (b < t1) t1 = b;
            }
            if (q->kind == 1 && q->hole > 0) { /* a wheel: what passes through its hole is not blocked there */
                float Ch = o[0] * o[0] + o[2] * o[2] - q->hole * q->hole;
                if (A < 1e-12f) { if (Ch < 0) continue; }
                else {
                    float dh = B * B - A * Ch;
                    if (dh > 0) {
                        dh = sqrtf(dh);
                        float ha = (-B - dh) / A, hb = (-B + dh) / A; /* in the hole from ha to hb */
                        float e0 = ha < t1 ? ha : t1, s1 = hb > t0 ? hb : t0;
                        if (e0 - t0 > 0.002f || t1 - s1 > 0.002f) return 1;
                        continue;
                    }
                }
            }
        }
        if (t1 - t0 > 0.002f) return 1;
    }
    return 0;
}

static void h3_occ_add(int kind, const float *t, float hole)
{
    if (h3_nocc >= H3_OCC_MAX) return;
    H3Occ *q = &h3_occ[h3_nocc++];
    q->kind = kind;
    q->hole = hole;
    h3_mat(t, q->m);
    q->s[0] = t[3] * 0.5f; q->s[1] = t[4] * 0.5f; q->s[2] = t[5] * 0.5f;
    for (int k = 0; k < 3; k++) {
        if (q->s[k] < 0.02f) q->s[k] = 0.02f; /* a floor has no height */
        q->c[k] = t[k] + q->m[3 * k + 1] * t[4] * 0.5f;
    }
    q->r = sqrtf(q->s[0] * q->s[0] + q->s[1] * q->s[1] + q->s[2] * q->s[2]);
}

/* a short straight piece of the scene, laid on the page */
static void h3_emit(const Obj *o, const H3Cam *c, const float *a, const float *b, float hw, uint32_t color, int sid)
{
    float va[3], vb[3], x0, y0, x1, y1;
    h3_view(c, a, va);
    h3_view(c, b, vb);
    if (c->kind == 0) { /* what lies behind the camera is cut off */
        if (va[2] < 1.0f && vb[2] < 1.0f) return;
        if (va[2] < 1.0f || vb[2] < 1.0f) {
            float *in = va[2] < 1.0f ? vb : va, *out = va[2] < 1.0f ? va : vb, u = (in[2] - 1.0f) / (in[2] - out[2]);
            for (int k = 0; k < 3; k++) out[k] = in[k] + (out[k] - in[k]) * u;
        }
    }
    if (!h3_proj(c, va, &x0, &y0) || !h3_proj(c, vb, &x1, &y1)) return;
    float dx = x1 - x0, dy = y1 - y0, l = sqrtf(dx * dx + dy * dy), t0 = 0, t1 = l;
    if (l < 1e-4f || l > 1e5f) return;
    dx /= l; dy /= l;
    if (!box_clip(x0, y0, dx, dy, o, &t0, &t1)) return;
    oseg_line(x0 + dx * t0, y0 + dy * t0, hw, x0 + dx * t1, y0 + dy * t1, hw, color, sid);
}

/* a straight edge of the scene, laid on the page in n pieces (a fisheye bends it). Where bodies hide what lies
   behind them, only the parts of it that are seen: looked at in `look` places, the ends of a part found by halving */
static void h3_line(const Obj *o, const H3Cam *c, const float *A, const float *B, int n, float hw, uint32_t color, int sid)
{
    if (h3_hide && h3_nocc > 0) {
        int look = n >= 4 ? n : n * 12, was = 0;
        if (n == 0) { look = 1; n = 1; } /* a piece of a curve: short already */
        float from[3] = { 0, 0, 0 }, prev[3] = { 0, 0, 0 };
        for (int i = 0; i <= look; i++) {
            float p[3];
            for (int k = 0; k < 3; k++) p[k] = A[k] + (B[k] - A[k]) * i / look;
            /* pieces of a curve follow each other: where one ends, the next begins, and need not be looked at again */
            static float seen[3];
            static int seen_vis = -1;
            if (h3_fresh) { seen_vis = -1; h3_fresh = 0; }
            int vis = (seen_vis >= 0 && !memcmp(seen, p, sizeof(seen))) ? seen_vis : !h3_hidden(c, p);
            memcpy(seen, p, sizeof(seen));
            seen_vis = vis;
            if (i && vis != was) { /* between the last place and this one it changes: where? */
                float lo[3], hi[3], mid[3];
                memcpy(lo, was ? prev : p, sizeof(lo)); /* lo is seen, hi is not */
                memcpy(hi, was ? p : prev, sizeof(hi));
                for (int it = 0; it < 5; it++) {
                    for (int k = 0; k < 3; k++) mid[k] = (lo[k] + hi[k]) * 0.5f;
                    if (h3_hidden(c, mid)) memcpy(hi, mid, sizeof(hi)); else memcpy(lo, mid, sizeof(lo));
                }
                if (was) h3_emit(o, c, from, lo, hw, color, sid);
                else memcpy(from, lo, sizeof(from));
            } else if (vis && !i) memcpy(from, p, sizeof(from));
            if (vis && i && was && (c->kind == 2 || i == look)) { /* a fisheye bends it: laid piece by piece */
                h3_emit(o, c, from, p, hw, color, sid);
                memcpy(from, p, sizeof(from));
            }
            was = vis;
            memcpy(prev, p, sizeof(prev));
        }
        return;
    }
    if (n == 0) n = 1;
    for (int i = 0; i < n; i++) {
        float a[3], b[3];
        for (int k = 0; k < 3; k++) {
            a[k] = A[k] + (B[k] - A[k]) * i / n;
            b[k] = A[k] + (B[k] - A[k]) * (i + 1) / n;
        }
        h3_emit(o, c, a, b, hw, color, sid);
    }
}

/* an oval of a body: its middle and its two half axes, given from the middle of the base */
static void h3_oval(const Obj *o, const H3Cam *c, const float *t, const float *m, const float *u, const float *v, float hw, uint32_t color, int sid)
{
    enum { N = 48 };
    float prev[3] = { 0, 0, 0 };
    for (int i = 0; i <= N; i++) {
        float co = cosf(i * 6.2831853f / N), si = sinf(i * 6.2831853f / N), p[3];
        h3_world(t, m[0] + u[0] * co + v[0] * si, m[1] + u[1] * co + v[1] * si, m[2] + u[2] * co + v[2] * si, p);
        if (i) h3_line(o, c, prev, p, 0, hw, color, sid);
        memcpy(prev, p, sizeof(p));
    }
}

/* where the camera is, as a body has it: from the middle of the body, the body made one unit big. Without
   perspective, the direction it lies in. */
static void h3_eye(const H3Cam *c, const float *t, float *e)
{
    float m[9], w[3], s[3] = { t[3] * 0.5f, t[4] * 0.5f, t[5] * 0.5f };
    h3_mat(t, m);
    for (int k = 0; k < 3; k++) w[k] = c->kind == 1 ? -c->F[k] : c->C[k] - (t[k] + m[3 * k + 1] * s[1]);
    for (int k = 0; k < 3; k++) e[k] = (m[k] * w[0] + m[3 + k] * w[1] + m[6 + k] * w[2]) / (s[k] > 0.01f ? s[k] : 0.01f);
}

/* the parts of a figure: a ball or a box each; where its middle is across, from where to where it reaches upwards,
   half its width and half its depth, in parts of the figure's width, height and depth */
static const float h3_fig[7][6] = {
    { 1,  0.00f, 0.870f, 1.000f, 0.17f, 0.42f },   /* head */
    { 0,  0.00f, 0.600f, 0.845f, 0.42f, 0.40f },   /* chest */
    { 0,  0.00f, 0.470f, 0.590f, 0.36f, 0.38f },   /* hips */
    { 0, -0.19f, 0.000f, 0.470f, 0.15f, 0.30f },   /* legs */
    { 0,  0.19f, 0.000f, 0.470f, 0.15f, 0.30f },
    { 0, -0.56f, 0.450f, 0.830f, 0.10f, 0.22f },   /* arms */
    { 0,  0.56f, 0.450f, 0.830f, 0.10f, 0.22f } };
enum { H3_FLOOR = 1, H3_CUBE, H3_CYL, H3_BALL, H3_FIGURE, H3_TEXT, H3_WHEEL };

/* part i of a figure, as a body of its own */
static void h3_fig_part(const float *t, int i, float *out)
{
    const float *f = h3_fig[i];
    memcpy(out, t, 16 * sizeof(float));
    h3_world(t, f[1] * t[3], f[2] * t[4], 0, out);
    out[3] = 2 * f[4] * t[3];
    out[4] = (f[3] - f[2]) * t[4];
    out[5] = 2 * f[5] * t[5];
}

/* the lines of one body. plain: a box without the circles in its sides */
static void h3_body(const Obj *o, const H3Cam *c, int kind, const float *t, int plain, float hw, const uint32_t *col)
{
    float a = t[3] * 0.5f, h = t[4], b = t[5] * 0.5f, p[3], q[3];
    int n = c->kind == 2 ? 16 : 1, sid = ++osid;
    if (kind == H3_FLOOR) { /* a square with eight fields each way */
        for (int i = 0; i <= 8; i++) {
            float u = -1.0f + i * 0.25f, w = i == 0 || i == 8 ? hw * 1.8f : hw;
            h3_world(t, a * u, 0, -b, p); h3_world(t, a * u, 0, b, q);
            h3_line(o, c, p, q, n * 4, w, col[0], sid);
            h3_world(t, -a, 0, b * u, p); h3_world(t, a, 0, b * u, q);
            h3_line(o, c, p, q, n * 4, w, col[0], sid);
        }
    } else if (kind == H3_CUBE) {
        for (int e = 0; e < 12; e++) { /* four edges along each direction */
            int d = e / 4, i = e & 1, j = (e >> 1) & 1;
            float l0[3], l1[3], s[3] = { a, h * 0.5f, b };
            l0[d] = -s[d]; l1[d] = s[d];
            l0[(d + 1) % 3] = l1[(d + 1) % 3] = i ? s[(d + 1) % 3] : -s[(d + 1) % 3];
            l0[(d + 2) % 3] = l1[(d + 2) % 3] = j ? s[(d + 2) % 3] : -s[(d + 2) % 3];
            h3_world(t, l0[0], l0[1] + h * 0.5f, l0[2], p); h3_world(t, l1[0], l1[1] + h * 0.5f, l1[2], q);
            h3_line(o, c, p, q, n, hw * 1.8f, col[plain ? 5 : 1], sid);
        }
        if (plain) return;
        sid = ++osid;
        for (int d = 0; d < 3; d++) /* a circle in each of its six sides */
            for (int k = -1; k <= 1; k += 2) {
                float s[3] = { a, h * 0.5f, b }, m[3] = { 0, h * 0.5f, 0 }, u[3] = { 0, 0, 0 }, v[3] = { 0, 0, 0 };
                m[d] += k * s[d];
                u[(d + 1) % 3] = s[(d + 1) % 3];
                v[(d + 2) % 3] = s[(d + 2) % 3];
                h3_oval(o, c, t, m, u, v, hw, col[2], sid);
            }
    } else if (kind == H3_CYL || kind == H3_WHEEL) {
        float e[3], hole = kind == H3_WHEEL && a > 0.05f ? t[12] / a : 0; /* the hole, in parts of the radius */
        h3_eye(c, t, e);
        float d = sqrtf(e[0] * e[0] + e[2] * e[2]);
        for (int ring = 0; ring < (hole > 0 ? 2 : 1); ring++) { /* the outside, then the wall of the hole */
            float k0 = ring ? hole : 1, off = 1.5707963f;
            float u[3] = { a * k0, 0, 0 }, v[3] = { 0, 0, b * k0 }, m0[3] = { 0, 0, 0 }, m1[3] = { 0, h, 0 };
            h3_oval(o, c, t, m0, u, v, hw * 1.8f, col[3], sid);
            h3_oval(o, c, t, m1, u, v, hw * 1.8f, col[3], sid);
            /* its two sides, where the camera's sight just touches it */
            if (c->kind != 1) off = d > k0 * 1.001f ? acosf(k0 / d) : -1;
            if (off > 0 && d > 1e-5f)
                for (int k = -1; k <= 1; k += 2) {
                    float th = atan2f(e[2], e[0]) + k * off;
                    h3_world(t, a * k0 * cosf(th), 0, b * k0 * sinf(th), p); h3_world(t, a * k0 * cosf(th), h, b * k0 * sinf(th), q);
                    h3_line(o, c, p, q, n, hw * 1.8f, col[3], sid);
                }
        }
        h3_world(t, 0, 0, 0, p); h3_world(t, 0, h, 0, q); /* and its axis */
        h3_line(o, c, p, q, n, hw, col[0], ++osid);
    } else if (kind == H3_BALL) {
        uint32_t cc = col[plain ? 5 : 4];
        float s[3] = { a, h * 0.5f, b }, mid[3] = { 0, h * 0.5f, 0 }, e[3];
        for (int d = 0; d < 3; d++) { /* three rings round it */
            float u[3] = { 0, 0, 0 }, v[3] = { 0, 0, 0 };
            u[(d + 1) % 3] = s[(d + 1) % 3];
            v[(d + 2) % 3] = s[(d + 2) % 3];
            h3_oval(o, c, t, mid, u, v, hw, cc, sid);
        }
        /* and its edge as the camera sees it: the ring where the lines of sight just touch it */
        h3_eye(c, t, e);
        float d = sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), k = 0, r = 1;
        if (d < 1e-5f || (c->kind != 1 && d <= 1.001f)) return;
        if (c->kind != 1) { k = 1.0f / (d * d); r = sqrtf(1.0f - 1.0f / (d * d)); }
        float nrm[3] = { e[0] / d, e[1] / d, e[2] / d }, ux[3], vx[3], m[3], u[3], v[3];
        int least = fabsf(nrm[0]) < fabsf(nrm[1]) ? (fabsf(nrm[0]) < fabsf(nrm[2]) ? 0 : 2) : (fabsf(nrm[1]) < fabsf(nrm[2]) ? 1 : 2);
        float ref[3] = { 0, 0, 0 };
        ref[least] = 1;
        ux[0] = nrm[1] * ref[2] - nrm[2] * ref[1]; ux[1] = nrm[2] * ref[0] - nrm[0] * ref[2]; ux[2] = nrm[0] * ref[1] - nrm[1] * ref[0];
        float ul = sqrtf(ux[0] * ux[0] + ux[1] * ux[1] + ux[2] * ux[2]);
        for (int i = 0; i < 3; i++) ux[i] /= ul;
        vx[0] = nrm[1] * ux[2] - nrm[2] * ux[1]; vx[1] = nrm[2] * ux[0] - nrm[0] * ux[2]; vx[2] = nrm[0] * ux[1] - nrm[1] * ux[0];
        for (int i = 0; i < 3; i++) { m[i] = mid[i] + e[i] * k * s[i]; u[i] = ux[i] * r * s[i]; v[i] = vx[i] * r * s[i]; }
        h3_oval(o, c, t, m, u, v, hw * 1.8f, cc, ++osid);
    } else if (kind == H3_FIGURE) {
        for (int i = 0; i < 7; i++) {
            float part[16];
            h3_fig_part(t, i, part);
            h3_body(o, c, h3_fig[i][0] ? H3_BALL : H3_CUBE, part, 1, hw, col);
        }
    }
}

/*
 * Letters as bodies: a line of text standing upright on its base, as wide
 * as the body, its capitals as high, and as deep. The words are the layer's
 * text: the first body of this kind shows its first line, the second its
 * second line, and so on; the last one shows all the lines that are left, one
 * above the other.
 */
#define H3_TEXT_FONT 3
/* the font of a text body: kept with it as its number + 1, so that one without a choice has the comic font */
static int h3_font(const Obj *o, int f)
{
    int v = f >= 0 && f < o->nfr ? (int)o->fr[f].xy[11] : 0;
    return v >= 1 && v <= LETTER_FONTS ? v - 1 : H3_TEXT_FONT;
}
static void h3_text_of(const Obj *o, int f, char *out)
{
    int line = 0;
    for (int i = 0; i < f && i < o->nfr; i++) line += o->fr[i].n == H3_TEXT;
    const char *p = o->text;
    while (line > 0 && *p) { if (*p == '\n') line--; p++; }
    int n = 0, last = 1;
    for (int i = f + 1; i < o->nfr; i++) last &= o->fr[i].n != H3_TEXT;
    while (line == 0 && p[n] && (last || p[n] != '\n') && n < OBJ_TEXT_MAX - 1) { out[n] = p[n]; n++; }
    while (n > 0 && out[n - 1] == '\n') n--; /* empty lines at the end are none */
    out[n] = 0;
    for (int i = 0; out[i]; i++) if (out[i] != ' ' && out[i] != '\n') return;
    snprintf(out, OBJ_TEXT_MAX, "TEXT"); /* nothing written for it yet */
}
/* line k of what a text body shows (0 if there is none), and how many lines there are */
static int h3_text_line(const char *all, int k, char *out)
{
    int n = 1, at = 0, m = 0;
    for (const char *p = all; *p; p++) {
        if (*p == '\n') { n++; at++; continue; }
        if (at == k && m < OBJ_TEXT_MAX - 1) out[m++] = *p;
    }
    out[m] = 0;
    return n;
}

/* how high the font's capitals are, in heights of the text */
static float h3_text_cap(VFont *vf)
{
    const stbtt_vertex *v;
    int nv, adv, top = 0;
    vglyph(vf, 'H', &adv, &v, &nv);
    for (int i = 0; i < nv; i++) if (v[i].y > top) top = v[i].y;
    return top > 0 ? top * vf->em : 0.7f;
}

/* a text body as wide as its words are at the height it has */
static void h3_text_fit(Obj *o, int f)
{
    VFont *vf = vfont_get(h3_font(o, f));
    char line[OBJ_TEXT_MAX];
    if (!vf || f < 0 || f >= o->nfr || o->fr[f].n != H3_TEXT) return;
    char all[OBJ_TEXT_MAX];
    float w = 0;
    h3_text_of(o, f, all);
    for (int k = 0, n = h3_text_line(all, 0, line); k < n; k++) { /* as wide as its longest line */
        h3_text_line(all, k, line);
        float lw = vtext_width(vf, line) / h3_text_cap(vf) * o->fr[f].xy[4];
        if (lw > w) w = lw;
    }
    o->fr[f].xy[3] = w < 2 ? 2 : w > 2000 ? 2000 : w;
}

/* one outline of a letter: front and back, and an edge through the letter at every corner */
static void h3_text_loop(const Obj *o, const H3Cam *c, const float *t, float (*pt)[2], const unsigned char *mark, int n, float hw, uint32_t color, int sid)
{
    float b = t[5] * 0.5f, p[3], q[3];
    int bend = c->kind == 2 ? 6 : 1;
    while (n > 1 && pt[n - 1][0] == pt[0][0] && pt[n - 1][1] == pt[0][1]) n--; /* it ends where it began */
    if (n < 2) return;
    for (int i = 0; i < n; i++) {
        const float *a = pt[i], *e = pt[(i + 1) % n], *w = pt[(i + n - 1) % n];
        float dx = e[0] - a[0], dy = e[1] - a[1], l = sqrtf(dx * dx + dy * dy);
        if (l < 1e-5f) continue;
        for (int k = -1; k <= 1; k += 2) {
            h3_world(t, a[0], a[1], k * b, p); h3_world(t, e[0], e[1], k * b, q);
            h3_line(o, c, p, q, l > t[4] * 0.3f ? bend : 0, hw * (k > 0 ? 1.8f : 1.0f), color, sid);
        }
        if (!mark[i]) continue;
        float ux = a[0] - w[0], uy = a[1] - w[1], ul = sqrtf(ux * ux + uy * uy);
        if (ul < 1e-5f || (ux * dx + uy * dy) / (ul * l) > 0.9f) continue; /* no corner here */
        h3_world(t, a[0], a[1], -b, p); h3_world(t, a[0], a[1], b, q);
        h3_line(o, c, p, q, bend, hw, color, sid);
    }
}

static void h3_text_body(const Obj *o, const H3Cam *c, int f, const float *t, float hw, uint32_t color)
{
    enum { MAXP = 400 };
    static float pt[MAXP][2];
    static unsigned char mark[MAXP];
    VFont *vf = vfont_get(h3_font(o, f));
    float lean = letter_lean(h3_font(o, f)) ? 0.21f : 0; /* italic, where the font has no file for it */
    char line[OBJ_TEXT_MAX];
    if (!vf) return;
    char all[OBJ_TEXT_MAX];
    h3_text_of(o, f, all);
    int lines = h3_text_line(all, 0, line), sid = ++osid;
    float wmax = 0, top = h3_text_cap(vf) / vf->em; /* in the font's own units */
    for (int k = 0; k < lines; k++) {
        h3_text_line(all, k, line);
        float lw = vtext_width(vf, line) / vf->em;
        if (lw > wmax) wmax = lw;
    }
    if (wmax < 1) return;
    for (int ln = 0; ln < lines; ln++) { /* the lines one above the other, each in the middle, the first at the top */
    h3_text_line(all, ln, line);
    float wn = vtext_width(vf, line) / vf->em, up = (lines - 1 - ln) * 1.35f * top;
    if (wn < 1) continue;
    float sx = t[3] / wmax, sy = t[4] / top, x = -wn * 0.5f;
    const char *p = line;
    int prev = 0, cp, adv;
    while ((cp = u8next(&p)) != 0) {
        const stbtt_vertex *v;
        int nv, g = vglyph(vf, cp, &adv, &v, &nv), n = 0;
        float lx = 0, ly = 0;
        if (prev) x += stbtt_GetGlyphKernAdvance(&vf->info, prev, g);
        for (int i = 0; i <= nv; i++) {
            if (i == nv || v[i].type == STBTT_vmove) { /* an outline is complete */
                if (n > 1) h3_text_loop(o, c, t, pt, mark, n, hw, color, sid);
                n = 0;
                if (i == nv) break;
            }
            float vx = v[i].x, vy = v[i].y;
            int steps = 1, cubic = v[i].type == STBTT_vcubic;
            if (v[i].type == STBTT_vcurve || cubic) steps = 5;
            for (int k = 1; k <= steps && n < MAXP; k++) {
                float u = (float)k / steps, m = 1 - u, px = vx, py = vy;
                if (steps > 1 && cubic) {
                    px = m * m * m * lx + 3 * m * m * u * v[i].cx + 3 * m * u * u * v[i].cx1 + u * u * u * vx;
                    py = m * m * m * ly + 3 * m * m * u * v[i].cy + 3 * m * u * u * v[i].cy1 + u * u * u * vy;
                } else if (steps > 1) {
                    px = m * m * lx + 2 * m * u * v[i].cx + u * u * vx;
                    py = m * m * ly + 2 * m * u * v[i].cy + u * u * vy;
                }
                pt[n][0] = (x + px + lean * py) * sx;
                pt[n][1] = (py + up) * sy;
                mark[n] = k == steps;
                n++;
            }
            lx = vx; ly = vy;
        }
        x += adv;
        prev = g;
    }
    }
}

static void h3_segs(const Obj *o)
{
    /* floor, a cube's edges, its circles, cylinder, ball, figure, horizon */
    static const uint32_t cols[3][8] = { { 0x808080, 0x2f7fff, 0x2fa84f, 0xe0403a, 0xe08a00, 0x9040c0, 0x404040, 0x0c8c94 },
                                         { 0x2f7fff, 0x2f7fff, 0x2f7fff, 0x2f7fff, 0x2f7fff, 0x2f7fff, 0x2f7fff, 0x2f7fff },
                                         { 0x000000, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000 } };
    const uint32_t *col = cols[o->look >= 0 && o->look < 3 ? o->look : 0];
    H3Cam c;
    float hw = o->line * 0.5f;
    h3_cam(o, &c);
    h3_nocc = 0;
    h3_hide = H3_X(o)[5] != 0;
    h3_fresh = 1;
    if (c.kind != 1) { /* the horizon: where level lines that run away from the camera end */
        enum { N = 180 };
        float prev[3] = { 0, 0, 0 };
        int sid = ++osid;
        for (int i = 0; i <= N; i++) {
            float th = i * 6.2831853f / N, p[3] = { c.C[0] + cosf(th) * 1e5f, c.C[1], c.C[2] + sinf(th) * 1e5f };
            if (i) h3_line(o, &c, prev, p, 0, hw * 1.8f, col[6], sid);
            memcpy(prev, p, sizeof(p));
        }
    }
    if (h3_hide)
        for (int f = 0; f < o->nfr; f++) {
            const float *t = o->fr[f].xy;
            int kind = o->fr[f].n;
            if (kind == H3_FIGURE)
                for (int i = 0; i < 7; i++) {
                    float part[16];
                    h3_fig_part(t, i, part);
                    h3_occ_add(h3_fig[i][0] ? 2 : 0, part, 0);
                }
            else if (kind >= H3_FLOOR && kind <= H3_BALL) h3_occ_add(kind == H3_CYL ? 1 : kind == H3_BALL ? 2 : 0, t, 0);
            else if (kind == H3_WHEEL) h3_occ_add(1, t, t[3] > 0.1f ? t[12] / (t[3] * 0.5f) : 0);
        }
    for (int f = 0; f < o->nfr; f++) {
        if (o->fr[f].n == H3_TEXT) h3_text_body(o, &c, f, o->fr[f].xy, hw, col[7]);
        else h3_body(o, &c, o->fr[f].n, o->fr[f].xy, 0, hw, col);
    }
    {   /* the box the view ends at, in black: so the view has an edge when the layer is not the one worked on */
        const float q[8] = { o->x0, o->y0, o->x1, o->y0, o->x1, o->y1, o->x0, o->y1 };
        oseg_outline(q, 4, o->line * 2 < 0.5f ? 0.5f : o->line * 2, 0x000000, ++osid);
    }
    h3_nocc = 0;
    h3_hide = 0;
}

/* a new body in the middle of the scene; returns its place in the list, or -1 */
static int h3_add(Obj *o, int kind)
{
    if (o->nfr >= MAX_FRAMES - 1) return -1;
    float *t = o->fr[o->nfr].xy;
    memset(&o->fr[o->nfr], 0, sizeof(o->fr[0]));
    o->fr[o->nfr].n = kind;
    t[3] = t[5] = kind == H3_FLOOR ? 300 : 60;
    t[4] = kind == H3_FLOOR ? 0 : 60;
    if (kind == H3_FIGURE) { t[3] = 45; t[4] = 170; t[5] = 25; } /* a grown person, in cm if the cube is a 60 cm box */
    if (kind == H3_TEXT) { t[3] = 120; t[4] = 50; t[5] = 16; }
    if (kind == H3_WHEEL) { /* it stands as a wheel does: its hole looks to the front */
        t[3] = t[5] = 60; t[4] = 20; t[12] = 15;
        t[7] = t[8] = 0.70710678f;
        t[1] = 30; t[2] = -10;
    }
    return o->nfr++;
}

/* where the line of sight through a place on the page meets the level y; 0 if it does not */
static int h3_on_level(const H3Cam *c, float px, float py, float y, float *hit)
{
    float O[3], d[3];
    h3_ray(c, px, py, O, d);
    if (fabsf(d[1]) < 1e-4f) return 0;
    float u = (y - O[1]) / d[1];
    if (u <= 0 && c->kind != 1) return 0;
    if (fabsf(u) > 20000) return 0;
    for (int k = 0; k < 3; k++) hit[k] = O[k] + d[k] * u;
    return 1;
}

/* the pen drags something of a 3D helper: the view (9), or handle v of body f (600 + f * 8 + v) */
static void h3_drag(Obj *o, const Obj *o0, int g, float px, float py, float dx, float dy, float px0, float py0, float z)
{
    H3Cam c;
    h3_cam(o0, &c);
    int view = h3_viewof(o0);
    if (g == 9) { /* the camera goes round the scene, and over it */
        if (view) return;
        o->rot = o0->rot - dx * z * 0.008f;
        o->tail = o0->tail + dy * z * 0.008f;
        o->tail = o->tail < -1.5f ? -1.5f : o->tail > 1.5f ? 1.5f : o->tail;
        return;
    }
    if (g < 600) return;
    int f = (g - 600) / 8, v = (g - 600) % 8;
    if (f >= o->nfr) return;
    float *t = o->fr[f].xy, a[3], b[3];
    const float *t0 = o0->fr[f].xy;
    if (v == 4) { /* turned about the line of sight through its middle, as far as the pen goes round it */
        float piv[3], mx, my, ax[3], l = 0;
        h3_pivot(t0, piv);
        if (!h3_page(&c, piv, &mx, &my)) return;
        if ((px - mx) * (px - mx) + (py - my) * (py - my) < 1e-4f) return;
        float ang = atan2f(py - my, px - mx) - atan2f(py0 - my, px0 - mx), q = roundf(ang / 0.7853982f) * 0.7853982f;
        if (fabsf(ang - q) < 0.04f) ang = q; /* near an eighth of a turn it snaps */
        for (int k = 0; k < 3; k++) { ax[k] = c.kind == 1 ? c.F[k] : piv[k] - c.C[k]; l += ax[k] * ax[k]; }
        if (l < 1e-8f) return;
        l = sinf(ang * 0.5f) / sqrtf(l);
        float d[4] = { cosf(ang * 0.5f), ax[0] * l, ax[1] * l, ax[2] * l }, q0[4], m[9], tmp[16];
        h3_quat(t0, q0);
        t[7]  = d[0] * q0[0] - d[1] * q0[1] - d[2] * q0[2] - d[3] * q0[3];
        t[8]  = d[0] * q0[1] + d[1] * q0[0] + d[2] * q0[3] - d[3] * q0[2];
        t[9]  = d[0] * q0[2] - d[1] * q0[3] + d[2] * q0[0] + d[3] * q0[1];
        t[10] = d[0] * q0[3] + d[1] * q0[2] - d[2] * q0[1] + d[3] * q0[0];
        t[6] = 0;
        /* its middle stays where it is: the base goes round it */
        memset(tmp, 0, sizeof(tmp));
        memcpy(tmp + 7, t + 7, 4 * sizeof(float));
        h3_mat(tmp, m);
        for (int k = 0; k < 3; k++) t[k] = piv[k] - m[3 * k + 1] * t0[4] * 0.5f;
        return;
    }
    if (v == 0 && view >= 2) { /* seen from the side, it moves over the upright plane of the picture */
        float s = c.D / c.f;
        for (int k = 0; k < 3; k++) t[k] = t0[k] + (c.R[k] * dx - c.U[k] * dy) * s;
        return;
    }
    if (v == 0) { /* it slides over the level it stands on */
        if (!h3_on_level(&c, px0, py0, t0[1], a) || !h3_on_level(&c, px, py, t0[1], b)) return;
        t[0] = t0[0] + b[0] - a[0];
        t[2] = t0[2] + b[2] - a[2];
        return;
    }
    /* its height, width or depth: how far along that edge of the body the pen is, where the line of sight passes it nearest */
    float m[9], O[3], d[3], e[3], w[3], B = 0, Cc = 0, D = 0, E = 0;
    int wheel = o0->fr[f].n == H3_WHEEL && v >= 2; /* its outer edge and the edge of its hole: both lie on its top, to the right */
    int col = v == 1 ? 1 : v == 2 || wheel ? 0 : 2;
    h3_mat(t0, m);
    h3_ray(&c, px, py, O, d);
    for (int k = 0; k < 3; k++) {
        e[k] = m[3 * k + col];
        w[k] = t0[k] + (wheel ? m[3 * k + 1] * t0[4] : 0) - O[k];
        B += e[k] * d[k]; Cc += d[k] * d[k]; D += e[k] * w[k]; E += d[k] * w[k];
    }
    float den = Cc - B * B;
    if (den < 1e-3f * Cc) return; /* seen end on: nothing to pull */
    float len = (B * E - Cc * D) / den;
    if (v == 1) t[4] = len < 1 ? 1 : len > 2000 ? 2000 : len;
    else if (wheel && v == 2) { /* it stays round, and wider than its hole */
        len = fabsf(len);
        len = len < t0[12] + 1 ? t0[12] + 1 : len > 1000 ? 1000 : len;
        t[3] = t[5] = 2 * len;
    } else if (wheel) {
        len = fabsf(len);
        t[12] = len < 1 ? 1 : len > t0[3] * 0.5f - 1 ? t0[3] * 0.5f - 1 : len;
    } else { len = 2 * fabsf(len); t[v == 2 ? 3 : 5] = len < 2 ? 2 : len > 2000 ? 2000 : len; }
}

/* the camera's buttons, in a row along the bottom of the screen while a 3D helper is worked on */
#define H3_BUTTONS 8
static const char *h3_blabel[H3_BUTTONS] = { "LEFT", "RIGHT", "UP", "DOWN", "FORWARD", "BACK", "TILT L", "TILT R" };
static SDL_Rect h3_brect(int k)
{
    SDL_Rect q = { W / 2 - (H3_BUTTONS * 124 - 6) / 2 + k * 124, H - 62, 118, 48 };
    return q;
}
static int h3_button_at(float x, float y)
{
    for (int k = 0; k < H3_BUTTONS; k++) {
        SDL_Rect q = h3_brect(k);
        if (x >= q.x - 4 && x < q.x + q.w + 4 && y >= q.y - 6 && y < q.y + q.h + 6) return k;
    }
    return -1;
}
/* one step of the camera: sideways, up or down (what it looks at goes along), nearer or farther, or tilted */
static void h3_button(Obj *o, int k)
{
    H3Cam c;
    float *x = H3_X(o);
    h3_cam(o, &c);
    float step = c.D * 0.06f;
    if (k < 4) {
        const float *ax = k < 2 ? c.R : c.U;
        float sg = (k == 1 || k == 2) ? 1.0f : -1.0f;
        for (int i = 0; i < 3; i++) { x[i] += ax[i] * sg * step; x[i] = x[i] < -3000 ? -3000 : x[i] > 3000 ? 3000 : x[i]; }
    } else if (k < 6) {
        float d = o->tdx * (k == 4 ? 1.0f / 1.15f : 1.15f);
        o->tdx = d < 40 ? 40 : d > 3000 ? 3000 : d;
    } else if (!h3_viewof(o)) {
        x[3] += k == 6 ? 0.0872665f : -0.0872665f; /* five degrees */
        if (fabsf(x[3]) < 0.01f) x[3] = 0;
        if (x[3] > 3.1415927f) x[3] -= 6.2831853f;
        if (x[3] < -3.1415927f) x[3] += 6.2831853f;
    }
}

/* the pieces of one object layer */
static void obj_segs(int id)
{
    const Obj *o = &lay_obj[id];
    float cx, cy, a, b;
    obj_box(o, &cx, &cy, &a, &b);
    switch (lay_type[id]) {
    case OT_PANELS: panels_segs(o); break;
    case OT_BUBBLE: {
        float p[BUBBLE_PTS * 2];
        int n = bubble_outline(o, p);
        uint32_t fc = o->look ? 0x000000 : 0xffffff, lc = o->look == 1 ? 0xffffff : 0x000000;
        float tx = (o->tx - cx) / a, ty = (o->ty - cy) / b;
        if (o->tailkind && tx * tx + ty * ty > 1.2f * 1.2f) {
            /* a thought: small bubbles lead from the bubble to where the tail would end, ever smaller */
            static const float at[3] = { 0.30f, 0.64f, 0.93f }, sz[3] = { 1.0f, 0.68f, 0.42f };
            float ta = atan2f(ty, tx), ex = cx + a * cosf(ta), ey = cy + b * sinf(ta);
            float r0 = (a < b ? a : b) * (o->tail > 0 ? o->tail : 0.17f) * 1.2f;
            float far = sqrtf((o->tx - ex) * (o->tx - ex) + (o->ty - ey) * (o->ty - ey)) * 0.19f; /* they must not touch */
            r0 = r0 > far ? far : r0;
            r0 = r0 < 0.4f ? 0.4f : r0 > 9 ? 9 : r0;
            for (int k = 0; k < 3; k++) {
                float q[2 * 24], mx = ex + (o->tx - ex) * at[k], my = ey + (o->ty - ey) * at[k], r = r0 * sz[k];
                for (int i = 0; i < 24; i++) {
                    q[2 * i] = mx + r * cosf(i * 6.2831853f / 24);
                    q[2 * i + 1] = my + r * sinf(i * 6.2831853f / 24);
                }
                oseg_poly(q, 24, fc, ++osid);
                oseg_outline(q, 24, o->line, lc, ++osid); /* too small for dashes */
            }
        }
        oseg_poly(p, n, fc, ++osid);
        if (o->dash) oseg_dashed(p, n, o->line, lc, ++osid);
        else oseg_outline(p, n, o->line, lc, ++osid);
        oseg_text(o->text, cx + o->tdx, cy + o->tdy, 2 * a * (o->style == 1 ? 0.86f : 0.70f), o->size,
                  o->look ? 0xffffff : 0x000000, o->rot, o->font, 0, 0, 0, 0, 0, 0);
        break;
    }
    case OT_TEXT: /* how high the text came out is kept: its frame is drawn that high */
        oseg_align = o->align;
        lay_text_h[id] = oseg_text(o->text, cx, cy, 2 * a, o->size, o->color, o->rot, o->font, o->oline, o->ocolor, o->tone, o->tdens, o->otone, o->otdens);
        oseg_align = 0;
        lay_text_w[id] = oseg_text_w;
        break;
    case OT_SOUND:
        lay_text_h[id] = oseg_sound(o, cx, cy);
        lay_text_w[id] = oseg_text_w;
        break;
    case OT_EFFECT: effect_segs(o); break;
    case OT_GUIDE: guide_segs(o); break;
    case OT_3D: h3_segs(o); break;
    case OT_IMAGE: image_segs(o); break;
    default: break;
    }
}

/* what a render works on: the shown layers from the bottom up, and each one's run of segments */
static int job_nz, job_z_id[MAX_BUFS], job_z0[MAX_BUFS], job_z1[MAX_BUFS];
static int seg_pdf; /* the pieces are made for a PDF */
static int job_z_op[MAX_BUFS]; /* how opaque each is laid over what lies below, 0..255 */
static int job_z_grp[MAX_BUFS]; /* whether any of its strokes is of a group */
#define GRP_DEPTH 6 /* groups inside groups: so many pictures at most are kept apart at a time */

#define BAND_H 32

/*
 * What a softening or a dragging line does is worked out once and kept, as a patch: a coarse picture, fixed on the
 * page, of what the layer becomes under the line, and of how much (cells of a tenth of the line's half width,
 * in squares of 16 by 16 that exist only where the line went). A picture made afresh, at any size, only lays the
 * patches over the ink in their turn; none of those lines is done again. A patch is found by a number made from
 * the line itself and from everything of its layer that lies under it: when any of that changes, the number does,
 * and the patch is made anew (see patches_update).
 */
#define PT_N 16
#define PATCH_MIN_CELL 0.04f /* mm: no finer than this, however thin the line */
typedef struct Patch {
    uint64_t key;
    float s;              /* the size of a cell, mm: cell X covers X * s .. (X + 1) * s of the page */
    int gx0, gy0, tw, th; /* its first cell, and how many squares it is wide and high */
    int nt;               /* how many of the squares exist */
    int *dir;             /* for every square: where its cells are in the lists, or -1 */
    uint32_t *P;          /* a cell: what the layer becomes there, times ... */
    uint8_t *W;           /* ... how much of the layer becomes that, 0..255 */
    size_t bytes;
    unsigned used;        /* the round it was last wanted in */
} Patch;
static Patch **ppatch;    /* for every stroke of the round last prepared: its patch, or NULL */
static uint64_t *pkey;
static int pside_n, pside_cap;
static View job_rv;

static inline int patch_cell(const Patch *p, int X, int Y)
{
    if (X < 0 || Y < 0 || X >= p->tw * PT_N || Y >= p->th * PT_N) return -1;
    int t = p->dir[(Y >> 4) * p->tw + (X >> 4)];
    return t < 0 ? -1 : t + ((Y & 15) << 4 | (X & 15));
}
/* a patch laid onto the pixels x0 y0 x1 y1 of a layer's picture in the view being rendered */
static void patch_blend(const Patch *p, uint32_t *lay, int sw, int x0, int y0, int x1, int y1)
{
    const View v = job_rv;
    const double co = v.rot != 0 ? v.co : 1, si = v.rot != 0 ? v.si : 0;
    const double k = 1.0 / ((double)v.zoom * p->s); /* cells to a pixel */
    const int64_t du = (int64_t)llround(co * k * 1048576.0), dv = (int64_t)llround(-si * k * 1048576.0);
    const int gw = p->tw * PT_N, gh = p->th * PT_N;
    for (int y = y0; y < y1; y++) {
        double dx = x0 + 0.5 - CW * 0.5, dy = y + 0.5 - CH * 0.5;
        double mx = v.cx + (dx * co + dy * si) / v.zoom, my = v.cy + (-dx * si + dy * co) / v.zoom; /* the middle of the pixel, on the page */
        int64_t u = (int64_t)floor((mx / p->s - 0.5 - p->gx0) * 1048576.0), w = (int64_t)floor((my / p->s - 0.5 - p->gy0) * 1048576.0);
        uint32_t *row = lay + (ptrdiff_t)y * sw;
        for (int x = x0; x < x1; x++, u += du, w += dv) {
            int X = (int)(u >> 20), Y = (int)(w >> 20), i0, i1, i2, i3;
            if (X < -1 || Y < -1 || X >= gw || Y >= gh) continue;
            if (X >= 0 && Y >= 0 && (X & 15) != 15 && (Y & 15) != 15) { /* all four in one square */
                int t = p->dir[(Y >> 4) * p->tw + (X >> 4)];
                if (t < 0) continue;
                i0 = t + ((Y & 15) << 4 | (X & 15)); i1 = i0 + 1; i2 = i0 + PT_N; i3 = i2 + 1;
            } else {
                i0 = patch_cell(p, X, Y); i1 = patch_cell(p, X + 1, Y); i2 = patch_cell(p, X, Y + 1); i3 = patch_cell(p, X + 1, Y + 1);
            }
            unsigned fx = (unsigned)(u >> 12) & 255, fy = (unsigned)(w >> 12) & 255;
            unsigned ws = 0, sa = 0, sr = 0, sg = 0, sb = 0, b;
#define PB(i, wt) if (i >= 0 && p->W[i]) { uint32_t c = p->P[i]; b = (wt); ws += b * p->W[i]; sa += b * (c >> 24); sr += b * ((c >> 16) & 0xff); sg += b * ((c >> 8) & 0xff); sb += b * (c & 0xff); }
            PB(i0, (256 - fx) * (256 - fy))
            PB(i1, fx * (256 - fy))
            PB(i2, (256 - fx) * fy)
            PB(i3, fx * fy)
#undef PB
            if (!ws) continue;
            uint32_t was = row[x];
            unsigned iw = 255 - ((ws + 32768) >> 16);
            unsigned na = div255((was >> 24) * iw) + ((sa + 32768) >> 16), nr = div255(((was >> 16) & 0xff) * iw) + ((sr + 32768) >> 16);
            unsigned ng = div255(((was >> 8) & 0xff) * iw) + ((sg + 32768) >> 16), nb = div255((was & 0xff) * iw) + ((sb + 32768) >> 16);
            if (na > 255) na = 255;
            if (nr > na) nr = na;
            if (ng > na) ng = na;
            if (nb > na) nb = na;
            row[x] = na << 24 | nr << 16 | ng << 8 | nb;
        }
    }
}

/* the segments of the first `count` strokes: layer by layer, in drawing order within a layer */
static void build_segs(int count)
{
    int run_open = 0, nrun = 0;
    nsegs = 0;
    npmap = 0;
    npoly = 0;
    job_nz = 0;
    osid = 1 << 24; /* above every stroke's number */
    float vx0 = rv.cx - CW * 0.5f / rv.zoom, vy0 = rv.cy - CH * 0.5f / rv.zoom;
    float vx1 = rv.cx + CW * 0.5f / rv.zoom, vy1 = rv.cy + CH * 0.5f / rv.zoom;
    if (rv.rot != 0) { /* turned: whatever lies within reach of the picture's corners */
        float r = 0.5f * sqrtf((float)CW * CW + (float)CH * CH) / rv.zoom;
        vx0 = rv.cx - r; vx1 = rv.cx + r; vy0 = rv.cy - r; vy1 = rv.cy + r;
    }
    float tol = 0.75f / rv.zoom; /* mm */
    float tol2 = opt_lod ? tol * tol : -1.0f;
    for (int z = 0; z < lay_n; z++) {
      int id = lay_order[z];
      if (!lay_vis[id]) continue;
      int op = (lay_op[id] * 255 + 50) / 100;
      if (lay_type[id] == OT_IMAGE && seg_pdf) { /* for a PDF a picture brought in stands alone: it goes in as a picture, not as shapes */
          if (run_open) { job_nz++; run_open = 0; }
          if (job_nz >= MAX_BUFS - 1) continue;
          job_z_id[job_nz] = id;
          job_z_op[job_nz] = op;
          job_z_grp[job_nz] = 0;
          job_z0[job_nz] = job_z1[job_nz] = nsegs;
          job_nz++;
          continue;
      }
      if (lay_type[id]) { /* an object: its pieces join those of the object layers right below it that are as opaque */
          if (run_open && job_z_op[job_nz] != op) { job_nz++; run_open = 0; }
          if (!run_open) {
              if (nrun >= MAX_RUNS) continue;
              job_z_id[job_nz] = MAX_LAYERS + nrun++;
              job_z0[job_nz] = nsegs;
              job_z_op[job_nz] = op;
              job_z_grp[job_nz] = 0;
              run_open = 1;
          }
          obj_segs(id);
          job_z1[job_nz] = nsegs;
          continue;
      }
      if (run_open) { job_nz++; run_open = 0; }
      job_z_id[job_nz] = id;
      job_z_op[job_nz] = op;
      job_z0[job_nz] = nsegs;
      for (int i = 0; i < count; i++) {
        Stroke *s = &strokes[i];
        if (s->layer != id) continue;
        if (s->maxx < vx0 || s->minx > vx1 || s->maxy < vy0 || s->miny > vy1) continue;
        Pt last = s->pts[0];
        if (stroke_mod(s)) { /* a softening or dragging line is one entry: where its patch goes down */
            const Patch *pt = i < pside_n ? ppatch[i] : NULL;
            if (!pt || !pt->nt) continue;
            if (nsegs == capsegs) {
                capsegs = capsegs ? capsegs * 2 : 4096;
                segs = realloc(segs, (size_t)capsegs * sizeof(Seg));
                if (!segs) { fprintf(stderr, "out of memory\n"); exit(1); }
            }
            Seg *g = &segs[nsegs];
            seg_make(g, last, last, s);
            g->sid = i;
            g->patch = pt;
            float ax = 1e9f, ay = 1e9f, bx = -1e9f, by = -1e9f;
            for (int c = 0; c < 4; c++) { /* the box of the line, as it lies in this view */
                float mx = c & 1 ? s->maxx : s->minx, my = c & 2 ? s->maxy : s->miny, px = rv_px(mx, my), py = rv_py(mx, my);
                if (px < ax) ax = px;
                if (py < ay) ay = py;
                if (px > bx) bx = px;
                if (py > by) by = py;
            }
            g->x0 = (int)floorf(ax) - 1; g->y0 = (int)floorf(ay) - 1; g->x1 = (int)ceilf(bx) + 2; g->y1 = (int)ceilf(by) + 2;
            if (g->x1 <= 0 || g->y1 <= 0 || g->x0 >= CW || g->y0 >= CH) continue; /* off screen */
            nsegs++;
            continue;
        }
        if (s->fill) { /* a filled shape is one entry: its outline is copied, so the list can change meanwhile */
            if (s->n < 3) continue;
            if (npoly + (size_t)s->n * 2 > cappoly) {
                cappoly = (npoly + (size_t)s->n * 2) * 2;
                polybuf = realloc(polybuf, cappoly * sizeof(float));
                if (!polybuf) { fprintf(stderr, "out of memory\n"); exit(1); }
            }
            if (nsegs == capsegs) {
                capsegs = capsegs ? capsegs * 2 : 4096;
                segs = realloc(segs, (size_t)capsegs * sizeof(Seg));
                if (!segs) { fprintf(stderr, "out of memory\n"); exit(1); }
            }
            Seg *g = &segs[nsegs];
            seg_make(g, last, last, s); /* for the colour, opacity and tone */
            g->sid = i;
            g->poly_n = poly_points(s, polybuf + npoly, &g->x0, &g->y0, &g->x1, &g->y1);
            g->poly_off = npoly; /* polybuf may still move: the pointer is set at the end */
            if (g->x1 <= 0 || g->y1 <= 0 || g->x0 >= CW || g->y0 >= CH) continue; /* off screen */
            npoly += (size_t)g->poly_n * 2;
            nsegs++;
            continue;
        }
        if (s->n == 1) { seg_push(last, last, s, i, 0); continue; }
        int every = s->brush == BR_DOTS; /* the dots are counted out piece by piece: none is passed over */
        for (int k = 1; k < s->n; k++) {
            Pt q = s->pts[k];
            float dx = q.x - last.x, dy = q.y - last.y;
            if (!every && dx * dx + dy * dy < tol2 && k != s->n - 1) continue;
            seg_push(last, q, s, i, k);
            last = q;
        }
      }
      job_z_grp[job_nz] = 0;
      for (int k = job_z0[job_nz]; k < nsegs; k++) /* the groups of merged layers */
          if ((segs[k].grp = strokes[segs[k].sid].grp) != 0) job_z_grp[job_nz] = 1;
      job_z1[job_nz++] = nsegs;
    }
    if (pn_no >= 0) { /* the page number lies over everything, like a fully opaque object layer on top */
        if (run_open && job_z_op[job_nz] != 255) { job_nz++; run_open = 0; }
        if (!run_open && nrun < MAX_RUNS) {
            job_z_id[job_nz] = MAX_LAYERS + nrun++;
            job_z0[job_nz] = job_z1[job_nz] = nsegs;
            job_z_op[job_nz] = 255;
            job_z_grp[job_nz] = 0;
            run_open = 1;
        }
        if (run_open) { pn_segs(); job_z1[job_nz] = nsegs; }
    }
    if (run_open) job_nz++;
    for (int i = 0; i < nsegs;) { /* the cut-outs of the strokes that have any, copied in pixels of this view */
        int sid = segs[i].sid, j = i;
        while (j < nsegs && segs[j].sid == sid) j++;
        if (sid >= 0 && sid < count && sid < (1 << 24) && strokes[sid].clip_len > 0 && !segs[i].img) {
            const Stroke *st = &strokes[sid];
            size_t need = npoly + (size_t)st->clip_len;
            if (need > cappoly) {
                cappoly = need * 2;
                polybuf = realloc(polybuf, cappoly * sizeof(float));
                if (!polybuf) { fprintf(stderr, "out of memory\n"); exit(1); }
            }
            float *d = polybuf + npoly;
            for (int k = 0; k + 2 <= st->clip_len;) {
                int n = (int)st->clip[k + 1];
                d[k] = st->clip[k]; d[k + 1] = st->clip[k + 1];
                for (int v = 0; v < n; v++) {
                    d[k + 2 + 2 * v] = rv_px(st->clip[k + 2 + 2 * v], st->clip[k + 3 + 2 * v]);
                    d[k + 3 + 2 * v] = rv_py(st->clip[k + 2 + 2 * v], st->clip[k + 3 + 2 * v]);
                }
                k += 2 + 2 * n;
            }
            for (int k = i; k < j; k++) { segs[k].clip_off = npoly; segs[k].clip_len = st->clip_len; }
            npoly = need;
        }
        i = j;
    }
    for (int i = 0; i < nsegs; i++)
        if (segs[i].poly_n) segs[i].poly = polybuf + segs[i].poly_off;
}

#define MAX_WORKERS 7

static int pg_x0, pg_y0, pg_x1, pg_y1; /* page rectangle on screen, unclipped */
static SDL_sem *sem_start, *sem_done;
static int nworkers = -1;
static uint32_t *job_buf;   /* the canvas the bands are rendered into */
static uint32_t **job_layers; /* and its ink layers, by layer number */
/* (job_rv: the view being rendered; rv itself may be changed meanwhile by the pen) */
#define MAX_CW 4096 /* a tablet's picture is wider than the Brick's */

/* a stroke's coverage in a band, kept only where its cut-outs allow: c holds them in pixels, the box is what the stroke touches */
static void clip_cover(uint8_t *cov, int oy, const float *c, int len, int x0, int y0, int x1, int y1)
{
    if (x0 >= x1 || y0 >= y1) return;
    const int cw = COVW;
    uint8_t *mem = malloc((size_t)(y1 - y0) * cw), *mask = mem - x0; /* x0 may lie left of the canvas */
    if (!mem) return;
    for (int i = 0; i + 2 <= len;) {
        int n = (int)c[i + 1], inv = c[i] != 0;
        for (int y = y0; y < y1; y++) memset(mask + (size_t)(y - y0) * cw + x0, 0, (size_t)(x1 - x0));
        poly_cov(mask, y0, c + i + 2, n, x0, y0, x1, y1);
        for (int y = y0; y < y1; y++) {
            uint8_t *crow = cov + (size_t)(y - oy) * cw, *mrow = mask + (size_t)(y - y0) * cw;
            for (int x = x0; x < x1; x++) {
                if (!crow[x]) continue;
                int m = inv ? 255 - mrow[x] : mrow[x];
                crow[x] = (uint8_t)((crow[x] * m + 127) / 255);
            }
        }
        i += 2 + 2 * n;
    }
    free(mem);
}

/* one see-through picture over another that may be see-through too */
static inline uint32_t px_join(uint32_t l, uint32_t d)
{
    uint32_t a = l >> 24;
    if (a == 255 || d == 0) return l;
    uint32_t ia = 255 - a;
    uint32_t A = a + div255((d >> 24) * ia);
    uint32_t R = ((l >> 16) & 0xff) + div255(((d >> 16) & 0xff) * ia);
    uint32_t G = ((l >> 8) & 0xff) + div255(((d >> 8) & 0xff) * ia);
    uint32_t B = (l & 0xff) + div255((d & 0xff) * ia);
    if (A > 255) A = 255;
    if (R > A) R = A;
    if (G > A) G = A;
    if (B > A) B = A;
    return (A << 24) | (R << 16) | (G << 8) | B;
}

/* a group's picture of a band is done: it goes onto what it lies on (rows counted from doff), and is cleared */
static void grp_down(uint32_t *src, int y0, uint32_t *dst, int doff, int sw, int cx0, int cy0, int cx1, int cy1)
{
    for (int y = cy0; y < cy1; y++) {
        uint32_t *s = src + (ptrdiff_t)(y - y0) * sw, *d = dst + (ptrdiff_t)(y - doff) * sw;
        for (int x = cx0; x < cx1; x++)
            if (s[x]) { d[x] = px_join(s[x], d[x]); s[x] = 0; }
    }
}

/*
 * The ink of the segments i0..i1 (whole strokes), laid onto a layer's picture within cx0 cy0 cx1 cy1, which lies
 * within the rows y0 .. y0 + BAND_H. The picture's rows are sw long, and lay points to where the canvas pixel 0, 0
 * is in it; cov is as many cleared rows, the first being row y0, and points to x = 0 likewise. The picture may be
 * wider than the canvas: xs is how far it reaches to the left of it.
 */
static void ink_run(uint32_t *lay, int sw, int xs, uint8_t *cov, int y0, int cx0, int cy0, int cx1, int cy1, int i0, int i1, int grouped)
{
    uint32_t *gmem[GRP_DEPTH] = { 0 }, *gbuf[GRP_DEPTH] = { 0 }; /* the pictures of groups that are still being drawn, one upon the other */
    int ggrp[GRP_DEPTH] = { 0 }, gtop = 0, glast[256];
    if (grouped) { /* where each group's last piece is: after it, its picture can go down */
        memset(glast, -1, sizeof(glast));
        for (int i = i0; i < i1; i++) glast[segs[i].grp & 255] = i;
    }
    /* the ink, one stroke at a time: its coverage first, then laid over the layer */
    for (int i = i0; i < i1;) {
        int sid = segs[i].sid, j = i, any = 0;
        if (segs[i].mod) { /* no ink: what the layer holds by now is changed, as its patch says */
            const Seg *g = &segs[i];
            while (i < i1 && segs[i].sid == sid) i++;
            if (!g->patch || g->y1 <= cy0 || g->y0 >= cy1) continue;
            for (; gtop > 0; gtop--) /* (all of it: the groups still open go down first) */
                grp_down(gbuf[gtop], y0, gtop > 1 ? gbuf[gtop - 1] : lay, gtop > 1 ? y0 : 0, sw, cx0, cy0, cx1, cy1);
            patch_blend(g->patch, lay, sw, g->x0 > cx0 ? g->x0 : cx0, g->y0 > cy0 ? g->y0 : cy0, g->x1 < cx1 ? g->x1 : cx1, g->y1 < cy1 ? g->y1 : cy1);
            continue;
        }
        uint32_t *tgt = lay; /* what this stroke is laid on: the layer, or the picture of its group */
        int toff = 0;
        if (grouped) {
            int g = segs[i].grp & 255;
            while (gtop > 0 && (ggrp[gtop] > g || glast[ggrp[gtop]] < i)) {
                grp_down(gbuf[gtop], y0, gtop > 1 ? gbuf[gtop - 1] : lay, gtop > 1 ? y0 : 0, sw, cx0, cy0, cx1, cy1);
                gtop--;
            }
            if (g > ggrp[gtop] && gtop < GRP_DEPTH - 1) {
                if (!gmem[gtop + 1]) {
                    gmem[gtop + 1] = calloc((size_t)BAND_H * sw, 4);
                    gbuf[gtop + 1] = gmem[gtop + 1] ? gmem[gtop + 1] + xs : NULL;
                }
                if (gbuf[gtop + 1]) ggrp[++gtop] = g;
            }
            if (gtop) { tgt = gbuf[gtop]; toff = y0; }
        }
        for (; j < i1 && segs[j].sid == sid; j++)
            if (segs[j].y1 > cy0 && segs[j].y0 < cy1) {
                const Seg *g = &segs[j];
                if (g->img) { /* a picture of text */
                    int ix0 = g->x0 > cx0 ? g->x0 : cx0, ix1 = g->x1 < cx1 ? g->x1 : cx1;
                    int iy0 = g->y0 > cy0 ? g->y0 : cy0, iy1 = g->y1 < cy1 ? g->y1 : cy1;
                    for (int y = iy0; y < iy1; y++) {
                        const uint8_t *src = g->img + (size_t)(y - g->y0) * g->img_w;
                        uint8_t *crow = cov + (ptrdiff_t)(y - y0) * sw;
                        for (int x = ix0; x < ix1; x++)
                            if (src[x - g->x0] > crow[x]) crow[x] = src[x - g->x0];
                    }
                } else if (g->poly_n) { /* a filled shape */
                    if (g->pencil) poly_part_tl = (int)((g->pa + g->pb) * 128.0f + 0.5f);
                    poly_cov(cov, y0, g->poly, g->poly_n, g->x0 > cx0 ? g->x0 : cx0, g->y0 > cy0 ? g->y0 : cy0,
                             g->x1 < cx1 ? g->x1 : cx1, g->y1 < cy1 ? g->y1 : cy1);
                    poly_part_tl = 0;
                } else seg_cov(cov, y0, g, cx0, cy0, cx1, cy1);
                any = 1;
            }
        if (any && segs[i].clip_len) { /* a stroke that was cut: only what is left of it */
            int ux0 = cx1, uy0 = cy1, ux1 = cx0, uy1 = cy0;
            for (int k = i; k < j; k++) {
                const Seg *g = &segs[k];
                if (g->x0 < ux0) ux0 = g->x0;
                if (g->y0 < uy0) uy0 = g->y0;
                if (g->x1 > ux1) ux1 = g->x1;
                if (g->y1 > uy1) uy1 = g->y1;
            }
            clip_cover(cov, y0, polybuf + segs[i].clip_off, segs[i].clip_len, ux0 > cx0 ? ux0 : cx0, uy0 > cy0 ? uy0 : cy0,
                       ux1 < cx1 ? ux1 : cx1, uy1 < cy1 ? uy1 : cy1);
        }
        for (int k = i; any && k < j; k++) {
            const Seg *g = &segs[k];
            int bx0 = g->x0 > cx0 ? g->x0 : cx0, by0 = g->y0 > cy0 ? g->y0 : cy0;
            int bx1 = g->x1 < cx1 ? g->x1 : cx1, by1 = g->y1 < cy1 ? g->y1 : cy1;
            for (int y = by0; y < by1; y++) {
                uint8_t *crow = cov + (ptrdiff_t)(y - y0) * sw;
                uint32_t *lrow = tgt + (ptrdiff_t)(y - toff) * sw;
                for (int x = bx0; x < bx1; x++) {
                    int c = crow[x];
                    if (!c) continue;
                    crow[x] = 0; /* each pixel of the stroke is laid down once */
                    if (g->tone_pitch > 0) c = tone_cov(c, x, y, g, job_rv);
                    lrow[x] = g->pic ? px_pic(lrow[x], g, x, y, c) : g->erase ? px_erase(lrow[x], c) : g->grad ? px_grad(lrow[x], g, x, y, c) : (g->tone_pitch > 0 && g->alpha >= 256) ? px_tone(lrow[x], g->color, c) : px_ink(lrow[x], g->color, g->alpha, c);
                }
            }
        }
        i = j;
    }
    for (; gtop > 0; gtop--)
        grp_down(gbuf[gtop], y0, gtop > 1 ? gbuf[gtop - 1] : lay, gtop > 1 ? y0 : 0, sw, cx0, cy0, cx1, cy1);
    for (int i = 1; i < GRP_DEPTH; i++) free(gmem[i]);
}

/* n pixels, sd apart, each averaged with its r neighbours to either side; beyond the ends the end pixel counts */
static void box_line(const uint32_t *src, ptrdiff_t sd, uint32_t *dst, int n, int r)
{
    const uint64_t w = (uint64_t)(2 * r + 1), inv = (((uint64_t)1 << 24) + w - 1) / w;
    uint64_t sa = 0, sr = 0, sg = 0, sb = 0;
    for (int k = -r; k <= r; k++) {
        uint32_t p = src[(ptrdiff_t)(k < 0 ? 0 : k >= n ? n - 1 : k) * sd];
        sa += p >> 24; sr += (p >> 16) & 0xff; sg += (p >> 8) & 0xff; sb += p & 0xff;
    }
    for (int i = 0; i < n; i++) {
        dst[i] = (uint32_t)((sa * inv + (1 << 23)) >> 24) << 24 | (uint32_t)((sr * inv + (1 << 23)) >> 24) << 16 |
                 (uint32_t)((sg * inv + (1 << 23)) >> 24) << 8 | (uint32_t)((sb * inv + (1 << 23)) >> 24);
        int o = i - r, in = i + r + 1;
        uint32_t po = src[(ptrdiff_t)(o < 0 ? 0 : o) * sd], pi = src[(ptrdiff_t)(in >= n ? n - 1 : in) * sd];
        sa += (pi >> 24); sa -= (po >> 24);
        sr += ((pi >> 16) & 0xff); sr -= ((po >> 16) & 0xff);
        sg += ((pi >> 8) & 0xff); sg -= ((po >> 8) & 0xff);
        sb += (pi & 0xff); sb -= (po & 0xff);
    }
}

/* three times over, which comes close to the bell shape of a true blur; the result is in t1 */
static void box3(const uint32_t *src, ptrdiff_t sd, uint32_t *t1, uint32_t *t2, int n, int r)
{
    box_line(src, sd, t1, n, r);
    box_line(t1, 1, t2, n, r);
    box_line(t2, 1, t1, n, r);
}

/*
 * Softening and dragging are worked out on a coarser picture of the layer: cells of s by s pixels, s growing with
 * the width of the line on the screen. What they make is smooth at that scale anyway, and so the work stays the
 * same however far the view is zoomed in, instead of growing with every pixel. This is how such a line is shown
 * while it is drawn, from the picture on the screen; what it does for good is then worked out the same way on
 * cells that are fixed on the page (see patch_make).
 */
static inline int fdiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
typedef struct {
    int s, gx0, gy0, gw, gh;        /* the cells it holds: gw by gh, from cell gx0, gy0 */
    int bx0, by0, bx1, by1;         /* the cells that lie on what may be worked on */
    const uint32_t *src;            /* the layer as it was, reached as [y * sw + x] within cx0 cy0 cx1 cy1 */
    int sw, cx0, cy0, cx1, cy1;
    uint32_t *O, *B;                /* a cell of the layer as it was; and softened */
    uint8_t *has, *hasB;
    float *S, *W;                   /* dragging: what the cell has become, and how much of it is new (0..1) */
    size_t cap;
    int capk;
    const int *dir;                 /* if set: the cells are those of a patch being made, in squares, all filled in already */
    int tw;
} Low;
static int low_init(Low *L, int s, int x0, int y0, int x1, int y1, const uint32_t *src, int sw, int cx0, int cy0, int cx1, int cy1, int smear)
{
    L->s = s;
    L->gx0 = fdiv(x0, s) - 1; L->gy0 = fdiv(y0, s) - 1;
    L->gw = fdiv(x1 - 1, s) + 2 - L->gx0; L->gh = fdiv(y1 - 1, s) + 2 - L->gy0;
    L->bx0 = fdiv(cx0, s); L->by0 = fdiv(cy0, s); L->bx1 = fdiv(cx1 - 1, s) + 1; L->by1 = fdiv(cy1 - 1, s) + 1;
    L->src = src; L->sw = sw; L->cx0 = cx0; L->cy0 = cy0; L->cx1 = cx1; L->cy1 = cy1;
    if (L->gw < 1 || L->gh < 1) return 0;
    size_t n = (size_t)L->gw * L->gh;
    if (n > L->cap || L->capk != smear + 1) {
        free(L->O); free(L->B); free(L->has); free(L->hasB); free(L->S); free(L->W);
        L->O = malloc(n * 4); L->has = malloc(n);
        L->B = smear ? NULL : malloc(n * 4); L->hasB = smear ? NULL : malloc(n);
        L->S = smear ? malloc(n * 4 * sizeof(float)) : NULL; L->W = smear ? malloc(n * sizeof(float)) : NULL;
        L->cap = n; L->capk = smear + 1;
        if (!L->O || !L->has || (smear ? (!L->S || !L->W) : (!L->B || !L->hasB))) {
            free(L->O); free(L->B); free(L->has); free(L->hasB); free(L->S); free(L->W);
            L->O = L->B = NULL; L->has = L->hasB = NULL; L->S = L->W = NULL; L->cap = 0;
            return 0;
        }
    }
    memset(L->has, 0, n);
    if (smear) memset(L->W, 0, n * sizeof(float)); else memset(L->hasB, 0, n);
    return 1;
}
/* the place of cell X, Y in the lists, or -1; what the layer held there is worked out when first asked for */
static inline int low_cell(Low *L, int X, int Y)
{
    int gx = X - L->gx0, gy = Y - L->gy0;
    if (gx < 0 || gy < 0 || gx >= L->gw || gy >= L->gh) return -1;
    if (L->dir) {
        int t = L->dir[(gy >> 4) * L->tw + (gx >> 4)];
        return t < 0 ? -1 : t + ((gy & 15) << 4 | (gx & 15));
    }
    int i = gy * L->gw + gx;
    if (L->has[i]) return i;
    int x0 = X * L->s, y0 = Y * L->s, x1 = x0 + L->s, y1 = y0 + L->s;
    if (x0 < L->cx0) x0 = L->cx0;
    if (y0 < L->cy0) y0 = L->cy0;
    if (x1 > L->cx1) x1 = L->cx1;
    if (y1 > L->cy1) y1 = L->cy1;
    uint32_t a = 0, r = 0, g = 0, b = 0, n = 0;
    for (int y = y0; y < y1; y++) {
        const uint32_t *row = L->src + (ptrdiff_t)y * L->sw;
        for (int x = x0; x < x1; x++) { uint32_t p = row[x]; a += p >> 24; r += (p >> 16) & 0xff; g += (p >> 8) & 0xff; b += p & 0xff; }
    }
    if (x1 > x0 && y1 > y0) n = (uint32_t)((x1 - x0) * (y1 - y0));
    L->O[i] = n ? ((a + n / 2) / n) << 24 | ((r + n / 2) / n) << 16 | ((g + n / 2) / n) << 8 | ((b + n / 2) / n) : 0;
    L->has[i] = n ? 1 : 2; /* 2: not on the page at all */
    if (L->S) {
        uint32_t p = L->O[i];
        float *sp = L->S + (size_t)i * 4;
        sp[0] = (float)(p >> 24); sp[1] = (float)((p >> 16) & 0xff); sp[2] = (float)((p >> 8) & 0xff); sp[3] = (float)(p & 0xff);
    }
    return i;
}

/*
 * A dragging line: what lies under the pen is picked up and laid down again a little further on, all along its
 * way. What it picks up is the layer as it was before the line, not what the line itself has just laid down: so
 * what it carries fades out over a set length, and a piece of the page can be made without the whole line.
 * It is done piece by piece of the line, in order, on the cells; then the pixels are mixed from the layer as it
 * was and the cells, as far as the cells are new.
 */
typedef struct {
    float R, step, keep, left, lx, ly; /* in cells. left: how far it is to the next dab; lx ly: where the last piece ended (pixels) */
    int rc, d, have;
    float *acc; /* what is carried */
} Smear;
static int smear_s(float R) { int s = (int)(R / 10.0f); return s < 1 ? 1 : s; }
static int smear_begin(Smear *m, float R, float strength)
{
    memset(m, 0, sizeof(*m));
    m->R = R / smear_s(R);
    m->rc = (int)ceilf(m->R) + 1;
    m->d = 2 * m->rc + 1;
    m->acc = malloc((size_t)m->d * m->d * 4 * sizeof(float));
    if (!m->acc) return 0;
    m->step = m->R * 0.05f < 0.25f ? 0.25f : m->R * 0.05f;
    m->keep = expf(-m->step / smear_len(m->R, strength));
    return 1;
}
static void smear_end(Smear *m) { free(m->acc); m->acc = NULL; }
static void smear_seg(Smear *m, Low *L, float ax, float ay, float bx, float by)
{
    const int rc = m->rc, d = m->d;
    const float keep = m->keep, is = 1.0f / L->s, ro = m->R + 0.5f;
    if (m->have && (fabsf(ax - m->lx) > 1.5f || fabsf(ay - m->ly) > 1.5f)) m->have = 0; /* a part of the line lies out of reach: begin anew */
    m->lx = bx; m->ly = by;
    ax = ax * is - 0.5f; ay = ay * is - 0.5f; bx = bx * is - 0.5f; by = by * is - 0.5f; /* in cells, counted from the middle of the first */
    float dx = bx - ax, dy = by - ay, len = sqrtf(dx * dx + dy * dy);
    float t = m->have ? m->left : 0;
    for (; t <= len; t += m->step) {
        float u = ax + (len > 0 ? dx * t / len : 0), v = ay + (len > 0 ? dy * t / len : 0);
        int ix = (int)lroundf(u), iy = (int)lroundf(v);
        for (int y = -rc; y <= rc; y++) {
            float *ar = m->acc + (size_t)((y + rc) * d) * 4, ey = (float)(iy + y) - v;
            for (int x = -rc; x <= rc; x++, ar += 4) {
                float ex = (float)(ix + x) - u, d2 = ex * ex + ey * ey;
                if (m->have && d2 >= ro * ro) continue;
                int i = low_cell(L, ix + x, iy + y), on = i >= 0 && L->has[i] == 1;
                uint32_t p = on ? L->O[i] : 0;
                float ca = (float)(p >> 24), cr = (float)((p >> 16) & 0xff), cg = (float)((p >> 8) & 0xff), cb = (float)(p & 0xff);
                if (!m->have) { ar[0] = ca; ar[1] = cr; ar[2] = cg; ar[3] = cb; continue; } /* the first touch only picks up: every place of the tip */
                float f = 1.0f - sqrtf(d2) / ro; /* strongest in the middle of the tip, nothing at its edge */
                f = f * f * (3.0f - 2.0f * f);
                ar[0] = ca + (ar[0] - ca) * keep; ar[1] = cr + (ar[1] - cr) * keep;
                ar[2] = cg + (ar[2] - cg) * keep; ar[3] = cb + (ar[3] - cb) * keep;
                if (!on) continue;
                float *sp = L->S + (size_t)i * 4;
                sp[0] += (ar[0] - sp[0]) * f; sp[1] += (ar[1] - sp[1]) * f; sp[2] += (ar[2] - sp[2]) * f; sp[3] += (ar[3] - sp[3]) * f;
                L->W[i] += (1.0f - L->W[i]) * f;
            }
        }
        m->have = 1;
    }
    m->left = t - len;
}
/* the pixels x0 y0 x1 y1 of the layer: what they were (was0), turned into what the cells hold as far as those are new.
   mark, if given, is a canvas-sized map that notes every pixel changed. */
static void smear_mix(const Low *L, const uint32_t *was0, uint32_t *now0, int sw, int x0, int y0, int x1, int y1, uint8_t *mark)
{
    const float is = 1.0f / L->s;
    for (int y = y0; y < y1; y++) {
        float v = (y + 0.5f) * is - 0.5f;
        int Y = (int)floorf(v) - L->gy0;
        float fy = v - floorf(v);
        if (Y < 0 || Y + 1 >= L->gh) continue;
        const uint32_t *was = was0 + (ptrdiff_t)y * sw;
        uint32_t *now = now0 + (ptrdiff_t)y * sw;
        for (int x = x0; x < x1; x++) {
            float u = (x + 0.5f) * is - 0.5f;
            int X = (int)floorf(u) - L->gx0;
            if (X < 0 || X + 1 >= L->gw) continue;
            int i = Y * L->gw + X;
            const float *W = L->W;
            if (W[i] <= 0 && W[i + 1] <= 0 && W[i + L->gw] <= 0 && W[i + L->gw + 1] <= 0) continue; /* nothing new near it */
            float fx = u - floorf(u);
            float w0 = (1 - fx) * (1 - fy) * W[i], w1 = fx * (1 - fy) * W[i + 1], w2 = (1 - fx) * fy * W[i + L->gw], w3 = fx * fy * W[i + L->gw + 1];
            float ws = w0 + w1 + w2 + w3;
            if (ws < 0.002f) continue;
            const float *s0 = L->S + (size_t)i * 4, *s1 = s0 + 4, *s2 = s0 + (size_t)L->gw * 4, *s3 = s2 + 4;
            uint32_t p = was[x];
            float iw = 1.0f - ws;
            float ca = (float)(p >> 24) * iw, cr = (float)((p >> 16) & 0xff) * iw, cg = (float)((p >> 8) & 0xff) * iw, cb = (float)(p & 0xff) * iw;
            /* (a cell that is not new holds nothing that may be counted) */
            if (w0 > 0) { ca += s0[0] * w0; cr += s0[1] * w0; cg += s0[2] * w0; cb += s0[3] * w0; }
            if (w1 > 0) { ca += s1[0] * w1; cr += s1[1] * w1; cg += s1[2] * w1; cb += s1[3] * w1; }
            if (w2 > 0) { ca += s2[0] * w2; cr += s2[1] * w2; cg += s2[2] * w2; cb += s2[3] * w2; }
            if (w3 > 0) { ca += s3[0] * w3; cr += s3[1] * w3; cg += s3[2] * w3; cb += s3[3] * w3; }
            unsigned na = (unsigned)(ca + 0.5f), nr = (unsigned)(cr + 0.5f), ng = (unsigned)(cg + 0.5f), nb = (unsigned)(cb + 0.5f);
            if (na > 255) na = 255;
            if (nr > na) nr = na;
            if (ng > na) ng = na;
            if (nb > na) nb = na;
            now[x] = na << 24 | nr << 16 | ng << 8 | nb;
            if (mark) mark[(size_t)y * CW + x] = 255;
        }
    }
}

/* a softening line of radius R on the screen: the size of its cells, and over how many cells it averages */
static void blur_par(float R, int *s, int *rl)
{
    int r = blur_r(R);
    *s = r / 5 < 1 ? 1 : r / 5;
    *rl = (r + *s / 2) / *s;
    if (*rl < 1) *rl = 1;
}
/* the cells X0 Y0 X1 Y1 softened, from the cells as they were: along the rows, then down the columns */
static void low_blur(Low *L, int X0, int Y0, int X1, int Y1, int rl)
{
    if (X0 < L->bx0) X0 = L->bx0;
    if (Y0 < L->by0) Y0 = L->by0;
    if (X1 > L->bx1) X1 = L->bx1;
    if (Y1 > L->by1) Y1 = L->by1;
    if (X0 < L->gx0) X0 = L->gx0;
    if (Y0 < L->gy0) Y0 = L->gy0;
    if (X1 > L->gx0 + L->gw) X1 = L->gx0 + L->gw;
    if (Y1 > L->gy0 + L->gh) Y1 = L->gy0 + L->gh;
    if (X0 >= X1 || Y0 >= Y1) return;
    int sx0 = X0 - 3 * rl, sx1 = X1 + 3 * rl, hy0 = Y0 - 3 * rl, hy1 = Y1 + 3 * rl;
    if (sx0 < L->bx0) sx0 = L->bx0;
    if (sx1 > L->bx1) sx1 = L->bx1;
    if (hy0 < L->by0) hy0 = L->by0;
    if (hy1 > L->by1) hy1 = L->by1;
    if (sx0 < L->gx0) sx0 = L->gx0;
    if (hy0 < L->gy0) hy0 = L->gy0;
    if (sx1 > L->gx0 + L->gw) sx1 = L->gx0 + L->gw;
    if (hy1 > L->gy0 + L->gh) hy1 = L->gy0 + L->gh;
    int n = sx1 - sx0, nv = hy1 - hy0, qw = X1 - X0, big = n > nv ? n : nv;
    uint32_t *t1 = malloc((size_t)big * 8 + (size_t)qw * nv * 4), *t2 = t1 ? t1 + big : NULL, *hb = t1 ? t1 + 2 * big : NULL;
    if (!t1) return;
    for (int Y = hy0; Y < hy1; Y++) {
        for (int X = sx0; X < sx1; X++) low_cell(L, X, Y);
        box3(L->O + (size_t)(Y - L->gy0) * L->gw + (sx0 - L->gx0), 1, t1, t2, n, rl);
        memcpy(hb + (size_t)(Y - hy0) * qw, t1 + (X0 - sx0), (size_t)qw * 4);
    }
    for (int X = X0; X < X1; X++) {
        box3(hb + (X - X0), qw, t1, t2, nv, rl);
        for (int Y = Y0; Y < Y1; Y++) {
            size_t i = (size_t)(Y - L->gy0) * L->gw + (X - L->gx0);
            L->B[i] = t1[Y - hy0];
            L->hasB[i] = 1;
        }
    }
    free(t1);
}
/* the softened layer at pixel x, y, from the four cells around it */
static inline uint32_t low_soft(const Low *L, int x, int y, uint32_t fallback)
{
    int s = L->s, tx = 2 * x + 1 - s, ty = 2 * y + 1 - s; /* twice the place among the cell centres, in pixels */
    int X = fdiv(tx, 2 * s), Y = fdiv(ty, 2 * s);
    unsigned fx = (unsigned)(tx - X * 2 * s) * 256 / (unsigned)(2 * s), fy = (unsigned)(ty - Y * 2 * s) * 256 / (unsigned)(2 * s);
    int X1 = X + 1, Y1 = Y + 1;
    if (X < L->bx0) X = L->bx0;
    if (Y < L->by0) Y = L->by0;
    if (X1 >= L->bx1) X1 = L->bx1 - 1;
    if (Y1 >= L->by1) Y1 = L->by1 - 1;
    if (X > X1) X = X1;
    if (Y > Y1) Y = Y1;
    int gx = X - L->gx0, gy = Y - L->gy0, gx1 = X1 - L->gx0, gy1 = Y1 - L->gy0;
    if (gx < 0 || gy < 0 || gx1 >= L->gw || gy1 >= L->gh) return fallback;
    size_t i0 = (size_t)gy * L->gw, i1 = (size_t)gy1 * L->gw;
    if (!L->hasB[i0 + gx] || !L->hasB[i0 + gx1] || !L->hasB[i1 + gx] || !L->hasB[i1 + gx1]) return fallback;
    uint32_t p0 = L->B[i0 + gx], p1 = L->B[i0 + gx1], p2 = L->B[i1 + gx], p3 = L->B[i1 + gx1];
    unsigned w0 = (256 - fx) * (256 - fy), w1 = fx * (256 - fy), w2 = (256 - fx) * fy, w3 = fx * fy; /* together 65536 */
#define LS(sh) ((((p0 >> sh) & 0xff) * w0 + ((p1 >> sh) & 0xff) * w1 + ((p2 >> sh) & 0xff) * w2 + ((p3 >> sh) & 0xff) * w3 + 32768) >> 16)
    return LS(24) << 24 | LS(16) << 16 | LS(8) << 8 | LS(0);
#undef LS
}

/* a pixel of the layer, l, that becomes the softened one, t, as far as w says (0..255) */
static inline uint32_t px_soft(uint32_t l, uint32_t t, unsigned w)
{
    unsigned iw = 255 - w;
    return div255((l >> 24) * iw + (t >> 24) * w) << 24 | div255(((l >> 16) & 0xff) * iw + ((t >> 16) & 0xff) * w) << 16 |
           div255(((l >> 8) & 0xff) * iw + ((t >> 8) & 0xff) * w) << 8 | div255((l & 0xff) * iw + (t & 0xff) * w);
}

/*
 * The same two while such a line is being drawn, straight into the shown picture, so the pen shows at once what
 * it does. It is the same work as for the line's patch, but on the picture of the screen (so it may differ a
 * very little from what a picture made afresh shows).
 */
static int lm_kind;         /* 0: nothing prepared for the line being drawn; else the kind it is prepared for */
static Low lm_low;
static Smear lm_smear;
static int lm_rl, lm_tw;             /* softening: over how many cells; how many squares of cells there are in a row */
#define LM_TS 16                     /* the cells are softened in squares this big, each when the line first comes to it */
static uint8_t lm_done[32768];
static void live_mod_reset(void) { lm_kind = 0; }
static void live_mod(Pt a, Pt b, const Stroke *st)
{
    int cx0, cy0, cx1, cy1, mod = stroke_mod(st);
    uint32_t *layer = layers[st->layer];
    if (!layer || !lay_vis[st->layer]) return;
    rv = shown;
    page_clip(&cx0, &cy0, &cx1, &cy1);
    float R = stroke_radius_mm(st, 1.0f) * rv.zoom;
    if (R < 0.75f || cx0 >= cx1 || cy0 >= cy1) return;
    if (!base_valid || base_layer != st->layer) {
        memcpy(layer_base, layer, (size_t)CW * CH * 4);
        base_valid = 1;
        base_layer = st->layer;
        lm_kind = 0;
    }
    float ax = rv_px(a.x, a.y), ay = rv_py(a.x, a.y), bx = rv_px(b.x, b.y), by = rv_py(b.x, b.y);
    int pad = (int)R + 2 + 2 * (mod == 2 ? smear_s(R) : 0);
    int x0 = (int)floorf(ax < bx ? ax : bx) - pad, y0 = (int)floorf(ay < by ? ay : by) - pad;
    int x1 = (int)ceilf(ax > bx ? ax : bx) + pad + 1, y1 = (int)ceilf(ay > by ? ay : by) + pad + 1;
    if (x0 < cx0) x0 = cx0;
    if (y0 < cy0) y0 = cy0;
    if (x1 > cx1) x1 = cx1;
    if (y1 > cy1) y1 = cy1;
    if (mod == 2) {
        if (lm_kind != 2) {
            smear_end(&lm_smear);
            if (!low_init(&lm_low, smear_s(R), 0, 0, CW, CH, layer_base, CW, cx0, cy0, cx1, cy1, 1)) return;
            if (!smear_begin(&lm_smear, R, st->opacity)) return;
            lm_kind = 2;
        }
        smear_seg(&lm_smear, &lm_low, ax, ay, bx, by);
        if (x0 >= x1 || y0 >= y1) return;
        if (!live_defer) smear_mix(&lm_low, layer_base, layer, CW, x0, y0, x1, y1, cur_cov);
    } else {
        if (lm_kind != 1) {
            int s;
            blur_par(R, &s, &lm_rl);
            if (!low_init(&lm_low, s, 0, 0, CW, CH, layer_base, CW, cx0, cy0, cx1, cy1, 0)) return;
            lm_tw = lm_low.gw / LM_TS + 1;
            memset(lm_done, 0, sizeof(lm_done));
            lm_kind = 1;
        }
        if (x0 >= x1 || y0 >= y1) return;
        int s = lm_low.s, X0 = fdiv(x0, s) - 1, Y0 = fdiv(y0, s) - 1, X1 = fdiv(x1 - 1, s) + 2, Y1 = fdiv(y1 - 1, s) + 2;
        for (int ty = (Y0 - lm_low.gy0) / LM_TS; ty <= (Y1 - 1 - lm_low.gy0) / LM_TS; ty++)
            for (int tx = (X0 - lm_low.gx0) / LM_TS; tx <= (X1 - 1 - lm_low.gx0) / LM_TS; tx++) {
                int ti = ty * lm_tw + tx;
                if (tx < 0 || ty < 0 || ti >= (int)sizeof(lm_done) || lm_done[ti]) continue;
                lm_done[ti] = 1;
                low_blur(&lm_low, lm_low.gx0 + tx * LM_TS, lm_low.gy0 + ty * LM_TS, lm_low.gx0 + (tx + 1) * LM_TS, lm_low.gy0 + (ty + 1) * LM_TS, lm_rl);
            }
        Seg g;
        seg_make(&g, a, b, st);
        g.ra = g.rb = R;
        g.x0 = x0; g.y0 = y0; g.x1 = x1; g.y1 = y1;
        seg_cov(cur_cov, 0, &g, cx0, cy0, cx1, cy1);
        for (int y = y0; y < y1 && !live_defer; y++) {
            size_t o = (size_t)y * CW;
            for (int x = x0; x < x1; x++) {
                int c = cur_cov[o + x];
                if (c) layer[o + x] = px_soft(layer_base[o + x], low_soft(&lm_low, x, y, layer_base[o + x]), (unsigned)(c * g.mstr + 128) >> 8); /* always from the layer as it was */
            }
        }
    }
    for (int y = y0; y < y1 && !live_defer; y++) {
        size_t o = (size_t)y * CW;
        for (int x = x0; x < x1; x++)
            if (cur_cov[o + x]) canvas[o + x] = page_px(o + x, x, y);
    }
    if (x0 < cc_x0) cc_x0 = x0;
    if (y0 < cc_y0) cc_y0 = y0;
    if (x1 > cc_x1) cc_x1 = x1;
    if (y1 > cc_y1) cc_y1 = y1;
    if (!live_defer) dirty_add(x0, y0, x1, y1);
}
/* a whole line laid down again in one go (see live_defer): its pieces were only noted */
static void live_mod_flush(const Stroke *st)
{
    uint32_t *layer = layers[st->layer];
    if (!layer || cc_x1 <= cc_x0 || cc_y1 <= cc_y0) return;
    int str = (int)lroundf(st->opacity * 256.0f);
    if (lm_kind == 2) smear_mix(&lm_low, layer_base, layer, CW, cc_x0, cc_y0, cc_x1, cc_y1, cur_cov);
    for (int y = cc_y0; y < cc_y1; y++) {
        size_t o = (size_t)y * CW;
        for (int x = cc_x0; x < cc_x1; x++) {
            int c = cur_cov[o + x];
            if (!c) continue;
            if (lm_kind == 1) layer[o + x] = px_soft(layer_base[o + x], low_soft(&lm_low, x, y, layer_base[o + x]), (unsigned)(c * str + 128) >> 8);
            canvas[o + x] = page_px(o + x, x, y);
        }
    }
    dirty_add(cc_x0, cc_y0, cc_x1, cc_y1);
}

static SDL_atomic_t band_next;

static void render_band(int b)
{
    int y0 = b * BAND_H, y1 = y0 + BAND_H;
    if (y1 > CH) y1 = CH;
    fill_rect(job_buf, 0, y0, CW, y1, 0xff4a4a4a, y0, y1);                                  /* desk */
    fill_rect(job_buf, pg_x0 + 4, pg_y0 + 4, pg_x1 + 4, pg_y1 + 4, 0xff3a3a3a, y0, y1);    /* shadow */
    fill_rect(job_buf, pg_x0 - 1, pg_y0 - 1, pg_x1 + 1, pg_y1 + 1, 0xff202020, y0, y1);    /* edge */
    fill_rect(job_buf, pg_x0, pg_y0, pg_x1, pg_y1, PAPER, y0, y1);                         /* paper */

    int cx0 = pg_x0 < 0 ? 0 : pg_x0, cx1 = pg_x1 > CW ? CW : pg_x1;
    int cy0 = pg_y0 > y0 ? pg_y0 : y0, cy1 = pg_y1 < y1 ? pg_y1 : y1;
    int turned = job_rv.rot != 0;
    if (turned) { /* the page is turned: all of the band is paper for now, and is cut to the page at the end */
        fill_rect(job_buf, 0, y0, CW, y1, PAPER, y0, y1);
        cx0 = 0; cx1 = CW; cy0 = y0; cy1 = y1;
    }
    uint8_t cov[BAND_H * MAX_CW];
    memset(cov, 0, (size_t)(y1 - y0) * CW);

    for (int z = 0; z < job_nz; z++) { /* layer by layer, from the bottom */
        uint32_t *lay = job_layers[job_z_id[z]];
        if (!lay) continue;
        memset(lay + (size_t)y0 * CW, 0, (size_t)(y1 - y0) * CW * 4);
        if (cx0 >= cx1 || cy0 >= cy1) continue;
        ink_run(lay, CW, 0, cov, y0, cx0, cy0, cx1, cy1, job_z0[z], job_z1[z], job_z_grp[z]);
        /* this layer over the paper and the layers below it */
        for (int y = cy0; y < cy1; y++) {
            uint32_t *lrow = lay + (size_t)y * CW, *brow = job_buf + (size_t)y * CW;
            int op = job_z_op[z];
            if (op == 255) {
                for (int x = cx0; x < cx1; x++)
                    if (lrow[x]) brow[x] = px_over(lrow[x], brow[x]);
            } else if (op > 0) {
                for (int x = cx0; x < cx1; x++)
                    if (lrow[x]) brow[x] = px_over(px_fade(lrow[x], op), brow[x]);
            }
        }
    }
    for (int y = y0; turned && y < y1; y++) {
        uint32_t *brow = job_buf + (size_t)y * CW;
        for (int x = 0; x < CW; x++) {
            int m = page_cov(x, y, job_rv);
            if (m < 255) brow[x] = m ? desk_mix(brow[x], m) : DESK;
        }
    }
}

static void render_bands(void)
{
    const int nb = (CH + BAND_H - 1) / BAND_H;
    for (;;) {
        int b = SDL_AtomicAdd(&band_next, 1);
        if (b >= nb) break;
        render_band(b);
    }
}

static int worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        SDL_SemWait(sem_start);
        render_bands();
        SDL_SemPost(sem_done);
    }
    return 0;
}

static void workers_init(void)
{
    nworkers = SDL_GetCPUCount() - 1; /* the main thread renders too */
    if (nworkers < 0) nworkers = 0;
    if (nworkers > MAX_WORKERS) nworkers = MAX_WORKERS;
    sem_start = SDL_CreateSemaphore(0);
    sem_done = SDL_CreateSemaphore(0);
    int made = 0;
    for (int i = 0; i < nworkers; i++) {
        SDL_Thread *t = SDL_CreateThread(worker_main, "render", NULL);
        if (t) { SDL_DetachThread(t); made++; }
    }
    nworkers = made;
}

/* prepare a full render of the first `count` strokes in view v into canvas buf and ink layer lay */
static int layer_buffers(int id);
static uint32_t *back, *back_layers[MAX_BUFS];

static int patches_update(int count, int max_new);
static void render_setup(uint32_t *buf, uint32_t **lay, View v, int count)
{
    if (nworkers < 0) workers_init();
    patches_update(count, -1); /* what the softening and dragging lines do: made now if it is not at hand */
    rv = v;
    job_rv = v;
    pg_x0 = (int)floorf(rv_px(0, 0)); pg_y0 = (int)floorf(rv_py(0, 0));
    pg_x1 = (int)ceilf(rv_px(PAGE_W_MM, PAGE_H_MM)); pg_y1 = (int)ceilf(rv_py(PAGE_W_MM, PAGE_H_MM));
    build_segs(count);
    SDL_AtomicSet(&band_next, 0);
    if (lay == layers || lay == back_layers) /* the pictures shared by object layers are made when first needed */
        for (int z = 0; z < job_nz; z++)
            if (job_z_id[z] >= MAX_LAYERS && !layer_buffers(job_z_id[z])) printf("no memory for the objects\n");
    job_buf = buf;
    job_layers = lay;
}

/* render the first `count` strokes in view v into buf and lay, and wait until it is done */
static void render_sync(uint32_t *buf, uint32_t **lay, View v, int count)
{
    render_setup(buf, lay, v, count);
    int use = nworkers;
    if (opt_threads > 0 && opt_threads - 1 < use) use = opt_threads - 1;
    for (int i = 0; i < use; i++) SDL_SemPost(sem_start);
    render_bands();
    for (int i = 0; i < use; i++) SDL_SemWait(sem_done);
}

/* ---- the patches of the softening and dragging lines: made, kept and thrown away ---- */
static Patch **pcache;
static int npcache, cappcache;
static size_t pcache_bytes;
static unsigned pround;
static int patch_busy; /* a patch is being made: the pictures rendered for it must not start making others */

static void patch_free(Patch *p) { if (p) { free(p->dir); free(p->P); free(p->W); free(p); } }
static Patch *pcache_find(uint64_t key)
{
    for (int i = 0; i < npcache; i++)
        if (pcache[i]->key == key) return pcache[i];
    return NULL;
}
static inline uint64_t hmix(uint64_t h, uint64_t v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; h ^= h >> 29; return h; }
static uint64_t hwords(uint64_t h, const void *d, size_t bytes)
{
    const unsigned char *c = d;
    for (size_t i = 0; i + 4 <= bytes; i += 4) { uint32_t w; memcpy(&w, c + i, 4); h = hmix(h, w); }
    return h;
}
/* everything a stroke looks like, as one number */
static uint64_t stroke_hash(const Stroke *st)
{
    uint64_t h = hmix(0x6d616e67616b61ull, (uint64_t)st->n);
    h = hwords(h, st->pts, (size_t)st->n * sizeof(Pt));
    float f[10] = { st->erase_r, st->width, st->opacity, st->tone_pitch, st->tone_density, st->gx0, st->gy0, st->gx1, st->gy1, st->opacity2 };
    int v[7] = { (int)st->color, st->fill, st->grad, (int)st->color2, st->brush, st->clip_len, st->grp };
    h = hwords(h, f, sizeof(f));
    h = hwords(h, v, sizeof(v));
    if (st->clip_len > 0) h = hwords(h, st->clip, (size_t)st->clip_len * sizeof(float));
    return h;
}
/* whether the place x, y lies in the shape xy (n corners): all it encloses counts, as in poly_cov */
static int poly_holds(const float *xy, int n, float x, float y)
{
    int wn = 0;
    for (int i = 0; i < n; i++) {
        float ax = xy[2 * i], ay = xy[2 * i + 1], bx = xy[2 * ((i + 1) % n)], by = xy[2 * ((i + 1) % n) + 1];
        if ((ay <= y) != (by <= y)) {
            float cx = ax + (y - ay) * (bx - ax) / (by - ay);
            if (cx > x) wn += by > ay ? 1 : -1;
        }
    }
    return wn != 0;
}

/*
 * The patch of stroke k, a softening or dragging line. The layer as it is before that line is rendered at the
 * size of the patch's cells, a piece at a time, into the squares the line passes over (for softening: one square
 * more all around, as far as the averaging reaches); then the line is done on those cells.
 */
static Patch *patch_make(int k, uint64_t key)
{
    const Stroke *st = &strokes[k];
    const int mod = stroke_mod(st), lid = st->layer;
    Patch *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    float R = 0.5f * st->width, s = R / 10.0f;
    if (s < PATCH_MIN_CELL) s = PATCH_MIN_CELL;
    const float Rc = R / s; /* half the line's width, in cells */
    p->key = key;
    p->s = s;
    p->bytes = sizeof(*p);
    const int PX1 = (int)ceilf(PAGE_W_MM / s), PY1 = (int)ceilf(PAGE_H_MM / s), room = mod == 1 ? PT_N + 2 : 2;
    int X0 = (int)floorf(st->minx / s) - room, Y0 = (int)floorf(st->miny / s) - room;
    int X1 = (int)floorf(st->maxx / s) + room + 1, Y1 = (int)floorf(st->maxy / s) + room + 1;
    if (X0 < 0) X0 = 0;
    if (Y0 < 0) Y0 = 0;
    if (X1 > PX1) X1 = PX1;
    if (Y1 > PY1) Y1 = PY1;
    if (X0 >= X1 || Y0 >= Y1 || st->n < 1) return p; /* none of it is on the page: a patch that holds nothing */
    p->gx0 = X0 / PT_N * PT_N; p->gy0 = Y0 / PT_N * PT_N;
    p->tw = (X1 - p->gx0 + PT_N - 1) / PT_N; p->th = (Y1 - p->gy0 + PT_N - 1) / PT_N;
    const int tw = p->tw, th = p->th;
    const size_t ntile = (size_t)tw * th;
    uint8_t *mark = calloc(ntile, 1); /* 1: the line passes over it; 2: only looked at */
    p->dir = malloc(ntile * sizeof(int));
    uint32_t *O = NULL, *buf = NULL, *lay = NULL, *B = NULL;
    float *S = NULL, *Wf = NULL;
    uint8_t *has = NULL;
    int ok = mark && p->dir, nres = 0, nall = 0;
    if (ok) {
        const float pad = Rc + 2.5f;
        for (int i = 0; i < st->n; i++) {
            Pt a = st->pts[i ? i - 1 : 0], b = st->pts[i];
            float ax = a.x / s - p->gx0, ay = a.y / s - p->gy0, bx = b.x / s - p->gx0, by = b.y / s - p->gy0;
            int tx0 = (int)floorf(((ax < bx ? ax : bx) - pad) / PT_N), tx1 = (int)floorf(((ax > bx ? ax : bx) + pad) / PT_N);
            int ty0 = (int)floorf(((ay < by ? ay : by) - pad) / PT_N), ty1 = (int)floorf(((ay > by ? ay : by) + pad) / PT_N);
            if (tx0 < 0) tx0 = 0;
            if (ty0 < 0) ty0 = 0;
            if (tx1 >= tw) tx1 = tw - 1;
            if (ty1 >= th) ty1 = th - 1;
            for (int ty = ty0; ty <= ty1; ty++)
                for (int tx = tx0; tx <= tx1; tx++) mark[(size_t)ty * tw + tx] = 1;
        }
        for (int ty = 0; mod == 1 && ty < th; ty++)
            for (int tx = 0; tx < tw; tx++) {
                if (mark[(size_t)ty * tw + tx] != 1) continue;
                for (int j = -1; j <= 1; j++)
                    for (int i = -1; i <= 1; i++) {
                        int ux = tx + i, uy = ty + j;
                        if (ux >= 0 && uy >= 0 && ux < tw && uy < th && !mark[(size_t)uy * tw + ux]) mark[(size_t)uy * tw + ux] = 2;
                    }
            }
        for (size_t i = 0; i < ntile; i++) p->dir[i] = mark[i] == 1 ? nres++ * 256 : -1;
        nall = nres;
        for (size_t i = 0; i < ntile; i++)
            if (mark[i] == 2) p->dir[i] = nall++ * 256;
    }
    if (ok && !nres) { for (size_t i = 0; i < ntile; i++) p->dir[i] = -1; free(mark); p->bytes += ntile * sizeof(int); return p; }
    const int BW = 32, BH = 32; /* squares to a piece: 512 by 512 cells */
    if (ok) {
        O = malloc((size_t)nall * 256 * 4);
        buf = malloc((size_t)BW * PT_N * BH * PT_N * 4);
        lay = malloc((size_t)BW * PT_N * BH * PT_N * 4);
        ok = O && buf && lay;
    }
    if (ok) { /* the layer under the line, as it is before it */
        int ocw = CW, och = CH, opn = pn_no, vis[MAX_LAYERS];
        float omin = min_radius_px;
        uint32_t *all[MAX_BUFS];
        for (int i = 0; i < MAX_BUFS; i++) all[i] = lay;
        memcpy(vis, lay_vis, sizeof(vis));
        for (int i = 0; i < MAX_LAYERS; i++) lay_vis[i] = i == lid;
        pn_no = -1;
        min_radius_px = 0;
        for (int by = 0; by < th; by += BH)
            for (int bx = 0; bx < tw; bx += BW) {
                int tx0 = tw, ty0 = th, tx1 = -1, ty1 = -1;
                for (int ty = by; ty < by + BH && ty < th; ty++)
                    for (int tx = bx; tx < bx + BW && tx < tw; tx++) {
                        if (!mark[(size_t)ty * tw + tx]) continue;
                        if (tx < tx0) tx0 = tx;
                        if (ty < ty0) ty0 = ty;
                        if (tx > tx1) tx1 = tx;
                        if (ty > ty1) ty1 = ty;
                    }
                if (tx1 < 0) continue;
                int w = (tx1 - tx0 + 1) * PT_N, h = (ty1 - ty0 + 1) * PT_N, c0 = p->gx0 + tx0 * PT_N, r0 = p->gy0 + ty0 * PT_N;
                CW = w;
                CH = h;
                render_sync(buf, all, (View){ 1.0f / s, (c0 + w * 0.5f) * s, (r0 + h * 0.5f) * s, 0, 1, 0 }, k);
                for (int ty = ty0; ty <= ty1; ty++)
                    for (int tx = tx0; tx <= tx1; tx++) {
                        int t = p->dir[(size_t)ty * tw + tx];
                        if (t < 0) continue;
                        for (int r = 0; r < PT_N; r++)
                            memcpy(O + t + r * PT_N, lay + (size_t)((ty - ty0) * PT_N + r) * w + (tx - tx0) * PT_N, PT_N * 4);
                    }
            }
        CW = ocw;
        CH = och;
        pn_no = opn;
        min_radius_px = omin;
        memcpy(lay_vis, vis, sizeof(vis));
    }
    free(buf); free(lay);
    if (ok) {
        Wf = calloc((size_t)nall * 256, sizeof(float));
        p->P = malloc((size_t)nres * 256 * 4);
        p->W = malloc((size_t)nres * 256);
        ok = Wf && p->P && p->W;
    }
    float str = st->opacity < 0 ? 0 : st->opacity > 1 ? 1 : st->opacity;
    if (ok && mod == 2) { /* dragging: along the line, on the cells */
        S = malloc((size_t)nall * 256 * 4 * sizeof(float));
        has = malloc((size_t)nall * 256);
        Smear m;
        if (S && has && smear_begin(&m, Rc, str)) {
            for (int ty = 0; ty < th; ty++)
                for (int tx = 0; tx < tw; tx++) {
                    int t = p->dir[(size_t)ty * tw + tx];
                    if (t < 0) continue;
                    for (int c = 0; c < 256; c++) {
                        int X = p->gx0 + tx * PT_N + (c & 15), Y = p->gy0 + ty * PT_N + (c >> 4);
                        uint32_t o = O[t + c];
                        float *sp = S + (size_t)(t + c) * 4;
                        has[t + c] = (X < PX1 && Y < PY1) ? 1 : 2;
                        sp[0] = (float)(o >> 24); sp[1] = (float)((o >> 16) & 0xff); sp[2] = (float)((o >> 8) & 0xff); sp[3] = (float)(o & 0xff);
                    }
                }
            Low L;
            memset(&L, 0, sizeof(L));
            L.s = 1; L.gx0 = p->gx0; L.gy0 = p->gy0; L.gw = tw * PT_N; L.gh = th * PT_N;
            L.O = O; L.S = S; L.W = Wf; L.has = has; L.dir = p->dir; L.tw = tw;
            for (int i = 0; i < st->n; i++) {
                Pt a = st->pts[i ? i - 1 : 0], b = st->pts[i];
                smear_seg(&m, &L, a.x / s, a.y / s, b.x / s, b.y / s);
            }
            smear_end(&m);
            for (size_t i = 0; i < (size_t)nres * 256; i++) {
                float w = Wf[i];
                const float *sp = S + i * 4;
                unsigned a = (unsigned)(sp[0] * w + 0.5f), r = (unsigned)(sp[1] * w + 0.5f), g = (unsigned)(sp[2] * w + 0.5f), b = (unsigned)(sp[3] * w + 0.5f);
                p->W[i] = (uint8_t)(w * 255.0f + 0.5f);
                p->P[i] = (a > 255 ? 255 : a) << 24 | (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
            }
            /* every cell is evened out a little with its neighbours: what was carried went from cell to cell in whole
               steps, and that would show as a fine weave in a very large picture */
            uint32_t *P2 = malloc((size_t)nres * 256 * 4);
            uint8_t *W2 = malloc((size_t)nres * 256);
            for (int ty = 0; P2 && W2 && ty < th; ty++)
                for (int tx = 0; tx < tw; tx++) {
                    int t = p->dir[(size_t)ty * tw + tx];
                    if (t < 0) continue;
                    for (int c = 0; c < 256; c++) {
                        unsigned sw = 0, sa = 0, sr = 0, sg = 0, sb = 0;
                        for (int j = -1; j <= 1; j++)
                            for (int i = -1; i <= 1; i++) {
                                int q = patch_cell(p, tx * PT_N + (c & 15) + i, ty * PT_N + (c >> 4) + j);
                                if (q < 0) continue;
                                unsigned wt = (unsigned)((2 - abs(i)) * (2 - abs(j)));
                                uint32_t v = p->P[q];
                                sw += wt * p->W[q]; sa += wt * (v >> 24); sr += wt * ((v >> 16) & 0xff); sg += wt * ((v >> 8) & 0xff); sb += wt * (v & 0xff);
                            }
                        W2[t + c] = (uint8_t)((sw + 8) >> 4);
                        P2[t + c] = ((sa + 8) >> 4) << 24 | ((sr + 8) >> 4) << 16 | ((sg + 8) >> 4) << 8 | ((sb + 8) >> 4);
                    }
                }
            if (P2 && W2) { free(p->P); free(p->W); p->P = P2; p->W = W2; }
            else { free(P2); free(W2); }
        } else ok = 0;
    }
    if (ok && mod == 1) { /* softening: every square of the line from its cells and those around it; and how much, from how near the line is */
        int cs, rl;
        blur_par(Rc, &cs, &rl);
        const int ap = 3 * rl, side = PT_N + 2 * ap;
        uint32_t *blk = malloc((size_t)side * side * 4), *hb = malloc((size_t)side * PT_N * 4), *t1 = malloc((size_t)side * 8), *t2 = t1 ? t1 + side : NULL;
        B = malloc((size_t)nres * 256 * 4);
        ok = blk && hb && t1 && B;
        for (int ty = 0; ok && ty < th; ty++)
            for (int tx = 0; tx < tw; tx++) {
                int t = p->dir[(size_t)ty * tw + tx];
                if (t < 0 || t >= nres * 256) continue;
                for (int j = 0; j < side; j++) {
                    int Y = p->gy0 + ty * PT_N + j - ap;
                    Y = Y < 0 ? 0 : Y >= PY1 ? PY1 - 1 : Y; /* beyond the paper: as at its edge */
                    for (int i = 0; i < side; i++) {
                        int X = p->gx0 + tx * PT_N + i - ap;
                        X = X < 0 ? 0 : X >= PX1 ? PX1 - 1 : X;
                        int c = patch_cell(p, X - p->gx0, Y - p->gy0);
                        blk[(size_t)j * side + i] = c >= 0 ? O[c] : 0;
                    }
                }
                for (int j = 0; j < side; j++) {
                    box3(blk + (size_t)j * side, 1, t1, t2, side, rl);
                    memcpy(hb + (size_t)j * PT_N, t1 + ap, PT_N * 4);
                }
                for (int i = 0; i < PT_N; i++) {
                    box3(hb + i, PT_N, t1, t2, side, rl);
                    for (int j = 0; j < PT_N; j++) B[t + j * PT_N + i] = t1[ap + j];
                }
            }
        const float ro = Rc + 0.5f;
        for (int i = 0; ok && i < st->n; i++) {
            Pt a = st->pts[i ? i - 1 : 0], b = st->pts[i];
            float ax = a.x / s - 0.5f - p->gx0, ay = a.y / s - 0.5f - p->gy0, bx = b.x / s - 0.5f - p->gx0, by = b.y / s - 0.5f - p->gy0; /* counted from the middle of the first cell */
            float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy, inv = len2 > 1e-6f ? 1.0f / len2 : 0.0f;
            int x0 = (int)floorf((ax < bx ? ax : bx) - ro), x1 = (int)ceilf((ax > bx ? ax : bx) + ro);
            int y0 = (int)floorf((ay < by ? ay : by) - ro), y1 = (int)ceilf((ay > by ? ay : by) + ro);
            for (int y = y0; y <= y1; y++)
                for (int x = x0; x <= x1; x++) {
                    int c = patch_cell(p, x, y);
                    if (c < 0 || c >= nres * 256) continue;
                    float px = x - ax, py = y - ay, t = (px * dx + py * dy) * inv;
                    if (t < 0) t = 0; else if (t > 1) t = 1;
                    float ex = px - t * dx, ey = py - t * dy, d2 = ex * ex + ey * ey;
                    if (d2 >= ro * ro) continue;
                    float f = 1.0f - sqrtf(d2) / ro; /* strongest along its middle, fading to nothing at its edge */
                    f = f * f * (3.0f - 2.0f * f);
                    if (f > Wf[c]) Wf[c] = f;
                }
        }
        for (size_t i = 0; ok && i < (size_t)nres * 256; i++) {
            float w = Wf[i] * str;
            uint32_t c = B[i];
            p->W[i] = (uint8_t)(w * 255.0f + 0.5f);
            p->P[i] = (uint32_t)((float)(c >> 24) * w + 0.5f) << 24 | (uint32_t)((float)((c >> 16) & 0xff) * w + 0.5f) << 16 |
                      (uint32_t)((float)((c >> 8) & 0xff) * w + 0.5f) << 8 | (uint32_t)((float)(c & 0xff) * w + 0.5f);
        }
        free(blk); free(hb); free(t1);
    }
    for (int ty = 0; ok && st->clip_len > 0 && ty < th; ty++) /* a line that was cut: only where what is left of it lies */
        for (int tx = 0; tx < tw; tx++) {
            int t = p->dir[(size_t)ty * tw + tx];
            if (t < 0 || t >= nres * 256) continue;
            for (int c = 0; c < 256; c++) {
                if (!p->W[t + c]) continue;
                float x = (p->gx0 + tx * PT_N + (c & 15) + 0.5f) * s, y = (p->gy0 + ty * PT_N + (c >> 4) + 0.5f) * s;
                for (int i = 0; i + 2 <= st->clip_len;) {
                    int n = (int)st->clip[i + 1], inv = st->clip[i] != 0;
                    if (poly_holds(st->clip + i + 2, n, x, y) == inv) { p->W[t + c] = 0; p->P[t + c] = 0; break; }
                    i += 2 + 2 * n;
                }
            }
        }
    free(O); free(S); free(Wf); free(has); free(B); free(mark);
    if (!ok) { patch_free(p); return NULL; }
    for (size_t i = 0; i < ntile; i++)
        if (p->dir[i] >= nres * 256) p->dir[i] = -1; /* the squares that were only looked at */
    p->nt = nres;
    p->bytes += ntile * sizeof(int) + (size_t)nres * 256 * 5;
    return p;
}

/*
 * Before a picture of the first `count` strokes is made: the patch of every softening and dragging line among
 * them, on the layers that are shown. A patch at hand is used; one that is not is made now, at most max_new of
 * them (less than 0: all there are), in the order of the lines, since a later one is made from a picture that
 * holds the earlier ones. Returns how many are still missing.
 */
static int patches_update(int count, int max_new)
{
    if (patch_busy) return 0;
    int any = 0, missing = 0;
    for (int i = 0; i < count && !any; i++) any = stroke_mod(&strokes[i]) != 0;
    pside_n = 0;
    if (!any) return 0;
    if (count > pside_cap) {
        free(ppatch); free(pkey);
        pside_cap = count + 256;
        ppatch = malloc((size_t)pside_cap * sizeof(Patch *));
        pkey = malloc((size_t)pside_cap * sizeof(uint64_t));
        if (!ppatch || !pkey) { free(ppatch); free(pkey); ppatch = NULL; pkey = NULL; pside_cap = 0; return 0; }
    }
    uint64_t *sh = calloc((size_t)count, sizeof(uint64_t));
    uint8_t *shok = calloc((size_t)count, 1);
    if (!sh || !shok) { free(sh); free(shok); return 0; }
    pround++;
    for (int k = 0; k < count; k++) {
        const Stroke *st = &strokes[k];
        int mod = stroke_mod(st);
        pkey[k] = 0;
        ppatch[k] = NULL;
        if (!mod || st->n < 1 || !lay_vis[st->layer]) continue;
        float R = 0.5f * st->width, cell = R / 10.0f < PATCH_MIN_CELL ? PATCH_MIN_CELL : R / 10.0f;
        float reach = (mod == 1 ? PT_N + 4 : 4) * cell; /* as far around the line as its patch is made from */
        float f[2] = { PAGE_W_MM, PAGE_H_MM };
        if (!shok[k]) { sh[k] = stroke_hash(st); shok[k] = 1; }
        uint64_t key = hwords(hmix(0x7061746368303031ull, sh[k]), f, sizeof(f));
        for (int i = 0; i < k; i++) { /* and all that lies under it on its layer */
            const Stroke *o = &strokes[i];
            if (o->layer != st->layer) continue;
            if (o->maxx < st->minx - reach || o->minx > st->maxx + reach || o->maxy < st->miny - reach || o->miny > st->maxy + reach) continue;
            if (!shok[i]) { sh[i] = stroke_hash(o); shok[i] = 1; }
            key = hmix(key, sh[i]);
            if (pkey[i]) key = hmix(key, pkey[i]);
        }
        if (!key) key = 1;
        Patch *p = pcache_find(key);
        if (!p && max_new != 0) {
            if (npcache == cappcache) {
                int nc = cappcache ? cappcache * 2 : 64;
                Patch **np = realloc(pcache, (size_t)nc * sizeof(Patch *));
                if (np) { pcache = np; cappcache = nc; }
            }
            if (npcache < cappcache) {
                pside_n = k; /* the pictures it is made from hold the strokes before it */
                patch_busy = 1;
                p = patch_make(k, key);
                patch_busy = 0;
            }
            if (p) {
                pcache[npcache++] = p;
                pcache_bytes += p->bytes;
                if (max_new > 0) max_new--;
            } else max_new = 0; /* no room: the later ones would be made from a wrong picture */
        }
        if (p) p->used = pround; else missing++;
        pkey[k] = key;
        ppatch[k] = p;
    }
    pside_n = count;
    free(sh); free(shok);
    const size_t budget = (size_t)(bar_w ? 192 : 64) << 20; /* those not wanted now are kept while there is room: undo and redo find them again */
    while (pcache_bytes > budget) {
        int old = -1;
        for (int i = 0; i < npcache; i++)
            if (pcache[i]->used != pround && (old < 0 || pcache[i]->used < pcache[old]->used)) old = i;
        if (old < 0) break;
        pcache_bytes -= pcache[old]->bytes;
        patch_free(pcache[old]);
        pcache[old] = pcache[--npcache];
    }
    return missing;
}
static int patch_idle, patch_idle_left; /* a softening or dragging line was drawn: its patch is made when the pen rests */
static Uint32 patch_idle_t;

static Stroke *cur; /* stroke being drawn, or NULL; it is always the last one in the list */

/* put a filled shape straight into the shown picture, the way draw_segment does for a piece of a line */
static void fill_draw_live(const Stroke *st)
{
    Seg g;
    int cx0, cy0, cx1, cy1, bx0, by0, bx1, by1;
    uint32_t *layer = layers[st->layer];
    if (st->n < 3 || !layer || !lay_vis[st->layer]) return;
    float *xy = malloc((size_t)st->n * 2 * sizeof(float));
    if (!xy) return;
    rv = shown;
    seg_make(&g, st->pts[0], st->pts[0], st); /* for the colour, opacity and tone */
    int n = poly_points(st, xy, &bx0, &by0, &bx1, &by1);
    page_clip(&cx0, &cy0, &cx1, &cy1);
    int x0 = bx0 > cx0 ? bx0 : cx0, y0 = by0 > cy0 ? by0 : cy0;
    int x1 = bx1 < cx1 ? bx1 : cx1, y1 = by1 < cy1 ? by1 : cy1;
    if (x0 >= x1 || y0 >= y1) { free(xy); return; }
    if (!base_valid || base_layer != st->layer) {
        memcpy(layer_base, layer, (size_t)CW * CH * 4);
        base_valid = 1;
        base_layer = st->layer;
    }
    poly_cov(cur_cov, 0, xy, n, x0, y0, x1, y1);
    free(xy);
    for (int y = y0; y < y1; y++) {
        size_t o = (size_t)y * CW;
        for (int x = x0; x < x1; x++) {
            int c = cur_cov[o + x];
            if (!c) continue;
            if (g.tone_pitch > 0) c = tone_cov(c, x, y, &g, shown);
            uint32_t l = g.erase ? px_erase(layer_base[o + x], c) : g.grad ? px_grad(layer_base[o + x], &g, x, y, c) : (g.tone_pitch > 0 && g.alpha >= 256) ? px_tone(layer_base[o + x], g.color, c) : px_ink(layer_base[o + x], g.color, g.alpha, c);
            layer[o + x] = l;
            canvas[o + x] = page_px(o + x, x, y);
        }
    }
    if (x0 < cc_x0) cc_x0 = x0;
    if (y0 < cc_y0) cc_y0 = y0;
    if (x1 > cc_x1) cc_x1 = x1;
    if (y1 > cc_y1) cc_y1 = y1;
    dirty_add(x0, y0, x1, y1);
}

/* put all of a stroke into the shown picture */
static int rerender_pending;
static void stroke_draw_live(const Stroke *s)
{
    if (s->clip_len) { rerender_pending = 1; return; } /* a cut stroke, or one that changes what lies under it, is only right in a picture made afresh */
    if (s->fill) { fill_draw_live(s); return; }
    for (int k = 0; k < s->n; k++) draw_piece(s->pts[k ? k - 1 : 0], s->pts[k], s, k);
}

/* after a fresh render that held the first `from` strokes: add the newer ones */
static void live_replay(int from)
{
    live_reset();
    for (int i = from; i < nstrokes; i++) {
        Stroke *s = &strokes[i];
        stroke_draw_live(s);
        if (s != cur) live_commit();
    }
}

/* re-render the canvas for the current view, and wait until it is done */
static void redraw_all(void)
{
    int count = nstrokes - (cur ? 1 : 0); /* the stroke being drawn is added by live_replay */
    render_sync(canvas, layers, view_now(zoom * PS), count);
    shown = rv;
    shown_nz = job_nz;
    memcpy(shown_z_id, job_z_id, sizeof(shown_z_id));
    memcpy(shown_z_op, job_z_op, sizeof(shown_z_op));
    live_replay(count);
    dirty_all();
}

/*
 * Background re-render: the worker threads draw the current view into a
 * second buffer while the main thread keeps the screen moving. When they
 * finish, the two buffers swap places.
 */
static int rerender_pending; /* the picture must be made afresh although the view has not moved */
static int job_active, job_use, job_done;
static View job_view;
static int job_strokes; /* how many strokes the job renders; newer ones are added when it is done */


static void job_start(void)
{
    job_strokes = nstrokes - (cur ? 1 : 0);
    rerender_pending = 0;
    render_setup(back, back_layers, view_now(zoom * PS), job_strokes);
    job_view = rv;
    job_use = nworkers;
    job_done = 0;
    job_active = 1;
    for (int i = 0; i < job_use; i++) SDL_SemPost(sem_start);
}

/* returns 1 when the background render has finished and is now the canvas */
static int job_poll(void)
{
    while (job_done < job_use && SDL_SemTryWait(sem_done) == 0) job_done++;
    if (job_done < job_use) return 0;
    uint32_t *t = canvas; canvas = back; back = t;
    for (int z = 0; z < job_nz; z++) { /* the layers the job has made */
        int id = job_z_id[z];
        t = layers[id]; layers[id] = back_layers[id]; back_layers[id] = t;
    }
    shown = job_view;
    shown_nz = job_nz;
    memcpy(shown_z_id, job_z_id, sizeof(shown_z_id));
    memcpy(shown_z_op, job_z_op, sizeof(shown_z_op));
    job_active = 0;
    live_replay(job_strokes); /* whatever the pen drew while the job was running */
    dirty_all();
    return 1;
}

/* wait for a running background render and throw its result away */
static void job_drain(void)
{
    if (!job_active) return;
    while (job_done < job_use) { SDL_SemWait(sem_done); job_done++; }
    job_active = 0;
}

static void view_reset(void)
{
    float zx = W / PAGE_W_MM, zy = H / PAGE_H_MM;
    zoom_fit = (zx < zy ? zx : zy) * 0.95f;
    zoom = zoom_fit;
    view_cx = PAGE_W_MM * 0.5f;
    view_cy = PAGE_H_MM * 0.5f;
    view_turn(0);
}

/* the view is shifted so that the place a of the page lies at the place s of the screen */
static void view_pin(float ax, float ay, float sx, float sy)
{
    sx -= W * 0.5f; sy -= H * 0.5f;
    view_cx = ax - (sx * view_co + sy * view_si) / zoom;
    view_cy = ay - (-sx * view_si + sy * view_co) / zoom;
}

static void view_clamp(void)
{
    if (zoom < zoom_fit * 0.5f) zoom = zoom_fit * 0.5f;
    if (zoom > 120.0f) zoom = 120.0f; /* here the 0.1 mm pen is 12 screen pixels wide */
    if (view_cx < 0) view_cx = 0;
    if (view_cy < 0) view_cy = 0;
    if (view_cx > PAGE_W_MM) view_cx = PAGE_W_MM;
    if (view_cy > PAGE_H_MM) view_cy = PAGE_H_MM;
}

/* ---------- pen ---------- */

typedef struct {
    float sx, sy;  /* screen position */
    float p;       /* pressure 0..1 */
    int in_range;  /* pen is near the tablet */
    int touching;  /* pen tip is on the tablet */
} Pen;

static Pen pen;
static float last_sx, last_sy;
static int pen_block; /* ignore the pen until it is lifted (after picking a position in the overview) */

/*
 * Undo and redo. A page is nothing but its list of strokes (ink and eraser
 * alike), so undo takes the last stroke off the list and redo puts it back.
 * Undo goes back as far as the empty page, also for strokes from earlier
 * sessions; what can be redone is forgotten as soon as something new is drawn
 * or the page is closed.
 */
static Stroke *redo_stack;
static int nredo, capredo;

static void xf_undo_clear(void);

static void redo_clear(void)
{
    xf_undo_clear(); /* whatever changes the list of strokes also ends the chance to undo a transform */
    for (int i = 0; i < nredo; i++) { free(redo_stack[i].pts); free(redo_stack[i].clip); }
    nredo = 0;
}

static void whole_end(void);

/* the stroke in progress is complete: save it */
static int line_mode;
static void line_follow(void);
static int pen_smooth;   /* 1 = corrected: a line is cleaned of its jitter when the pen is lifted */
#define SMOOTH_PX 10.0f  /* how far along the line the cleaning looks, in pixels of the screen */

/*
 * The corrected line: every point becomes the weighted middle of the line
 * around it (a bell curve along its length), and so does its pressure. Near
 * an end the bell narrows, so the line still starts and ends where the pen
 * did. What a hand cannot hold still is gone; the shape that was meant stays.
 */
static void stroke_smooth(Stroke *s)
{
    int n = s->n;
    if (n < 4 || s->erase_r > 0 || s->fill) return;
    float *len = malloc((size_t)n * sizeof(float));
    Pt *out = malloc((size_t)n * sizeof(Pt));
    if (!len || !out) { free(len); free(out); return; }
    len[0] = 0;
    for (int i = 1; i < n; i++) len[i] = len[i - 1] + hypotf(s->pts[i].x - s->pts[i - 1].x, s->pts[i].y - s->pts[i - 1].y);
    float full = SMOOTH_PX / zoom;
    for (int i = 0; i < n; i++) {
        float ends = len[i] < len[n - 1] - len[i] ? len[i] : len[n - 1] - len[i];
        float sg = ends * 0.5f < full ? ends * 0.5f : full;
        if (sg < 1e-4f) { out[i] = s->pts[i]; continue; }
        float sx = 0, sy = 0, sp = 0, sw = 0, reach = 3 * sg;
        int a = i, b = i;
        while (a > 0 && len[i] - len[a] < reach) a--;
        while (b < n - 1 && len[b] - len[i] < reach) b++;
        for (int j = a; j <= b; j++) { /* each point stands for the piece of line around it */
            float piece = (len[j < n - 1 ? j + 1 : j] - len[j > 0 ? j - 1 : j]) * 0.5f, d = (len[j] - len[i]) / sg;
            float w = expf(-0.5f * d * d) * (piece + 1e-6f);
            sx += s->pts[j].x * w; sy += s->pts[j].y * w; sp += s->pts[j].p * w; sw += w;
        }
        out[i].x = sx / sw; out[i].y = sy / sw; out[i].p = sp / sw;
    }
    memcpy(s->pts, out, (size_t)n * sizeof(Pt));
    free(len);
    free(out);
}

static void stroke_finish(void)
{
    whole_end(); /* lines taken away with the eraser are now gone from the file too */
    line_follow(); /* where the pen last was */
    int was_line = line_mode; /* a straight line or a curve is clean as it is */
    line_mode = 0;
    if (cur) {
        if (pen_smooth && !was_line && cur->erase_r <= 0 && !cur->fill && cur->n >= 4 && !stroke_mod(cur)) { /* (a softening or dragging line stays as the hand went: that is what was seen) */
            stroke_smooth(cur);
            rerender_pending = 1; /* what was drawn while the pen moved is not the line any more */
        }
        page_append(cur);
        live_commit();
        redo_clear();
        /* a tone that fades over the height of the line was drawn before that height was known */
        if (cur->tone_pitch >= 10 && cur->tone_pitch < 30) rerender_pending = 1;
        /* (a softening or dragging line was done as it was drawn: nothing to make afresh. What it does is worked out for good in a moment) */
        if (stroke_mod(cur)) { patch_idle = 1; patch_idle_left = 1 << 30; patch_idle_t = SDL_GetTicks(); }
        /* a line that thins out at its end, or is too short for all of its swelling: only now is it known where */
        if (cur->erase_r <= 0 && !cur->fill && brush_own(cur->brush) && (ob_get(cur->brush, OB_TIN) || ob_get(cur->brush, OB_TOUT))) rerender_pending = 1;
    }
    cur = NULL;
}

static int xf_undo_do(void);
static int grad_undo_do(void);
static void grad_color(uint32_t c);
static int whole_undo(void);
static int obj_undo(void);
static void obj_pen(void);
static void obj_reset(void);
static void obj_text_done(int id, const char *t, float size, int font);

static void undo(void)
{
    stroke_finish();
    if (pen.touching) pen_block = 1;
    if (lay_type[lay_active]) { obj_undo(); return; } /* on an object layer, undo takes back the last change to an object */
    if (grad_undo_do()) return; /* the last thing done was a change to a blend */
    if (xf_undo_do()) return; /* the last thing done was a transform */
    if (whole_undo()) return; /* the last thing done was taking lines away with the eraser */
    if (nstrokes == 0 || strokes[nstrokes - 1].file_off < 4) return;
    if (nredo == capredo) {
        capredo = capredo ? capredo * 2 : 64;
        redo_stack = realloc(redo_stack, (size_t)capredo * sizeof(Stroke));
        if (!redo_stack) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    redo_stack[nredo++] = strokes[--nstrokes]; /* the points move to the redo list */
    page_cut(redo_stack[nredo - 1].file_off);
    rerender_pending = 1; /* taking ink away needs the picture made afresh */
}

static void redo(void)
{
    stroke_finish();
    if (lay_type[lay_active]) return;
    xf_undo_clear();
    if (pen.touching) pen_block = 1;
    if (nredo == 0) return;
    Stroke *s = stroke_begin();
    *s = redo_stack[--nredo];
    page_append(s);
    stroke_draw_live(s); /* put back like a drawn line */
    live_commit();
}

/*
 * Overview: pressing the left stick shows the whole page. Pressing the pen
 * anywhere on it jumps there, back at the zoom that was in use, with the
 * pressed spot in the middle of the screen. Pressing the stick again returns
 * to where the view was.
 */
static int overview;
static View ov_prev; /* the view before the overview was opened */

static void overview_enter(void)
{
    ov_prev = view_now(zoom);
    view_reset();
    overview = 1;
    stroke_finish();
    if (pen.touching) pen_block = 1;
}

static void overview_cancel(void)
{
    zoom = ov_prev.zoom;
    view_cx = ov_prev.cx;
    view_cy = ov_prev.cy;
    view_turn(ov_prev.rot);
    overview = 0;
    if (pen.touching) pen_block = 1;
}

/*
 * Eraser. It works like the pen: an eraser line is a stroke of its own that
 * takes away the ink under it, so erasing looks and feels like painting with
 * paper. It is a circle of a fixed size on the screen (zoom in for a finer
 * eraser); the size it had on the page is stored with the line.
 */
#define ERASER_R_PX 8.0f
static int tool_erase;   /* 0 = pen, 1 = eraser */
static int erase_whole;  /* how the eraser works: 0 = it rubs, 1 = it takes whole strokes, 2 = a lasso, and what it goes round is rubbed out */
#define ERASE_LASSO (tool_erase && erase_whole == 2)

/* pen sizes: the width of a line at full pressure, in mm on the A4 page */
static const float pen_sizes[] = { 0.1f, 0.3f, 0.5f, 0.7f, 1.0f, 2.0f, 5.0f, 10.0f, 20.0f };
#define PEN_SIZES ((int)(sizeof(pen_sizes) / sizeof(pen_sizes[0])))
static int pen_size_i = 4;
static int erase_size_i = 6; /* how wide the eraser is: its own place in the list of widths, so the pen keeps its own */
#define ERASE_R_MM (0.5f * pen_sizes[erase_size_i]) /* its radius on the paper at full pressure */
/* opacity steps: 1 = solid; lower lets what is underneath show through, and separate lines build up */
static const float pen_opacities[] = { 0.10f, 0.25f, 0.50f, 0.75f, 1.00f };
#define PEN_OPACITIES ((int)(sizeof(pen_opacities) / sizeof(pen_opacities[0])))
static int pen_opacity_i = PEN_OPACITIES - 1;
static int pen_fine;     /* 1 = fineliner: the pen ignores pressure and always draws its full width */

/*
 * Colours. The pen colour is picked from a panel that the first of the two
 * lit top buttons opens over the drawing: tap a colour with the pen, or move with the
 * arrows and press A.
 */
/* halftones the pen can draw with: dot spacing in mm and density; the first is solid ink */
#define TONES 16
static const float tones[TONES][2] = {
    { 0, 0 },
    { 0.40f, 0.10f }, { 0.40f, 0.25f }, { 0.40f, 0.40f }, { 0.40f, 0.55f }, /* fine */
    { 0.80f, 0.15f }, { 0.80f, 0.30f }, { 0.80f, 0.50f },                   /* coarse */
    /* the patterns (see seg_tone): ten times the kind, plus the spacing */
    { 10.50f, 0.60f }, { 20.50f, 0.60f },  /* dots fading towards the bottom / towards the top of the shape */
    { 30.70f, 0.30f },                     /* crossed lines */
    { 43.20f, 0.25f },                     /* patches of lines */
    { 51.60f, 0.28f },                     /* rope */
    { 65.00f, 0.05f },                     /* sparkles */
    { 76.00f, 0.08f },                     /* bubbles */
    { 81.00f, 0.10f },                     /* splatter */
};
static int pen_tone;
static int pen_brush; /* which of the brushes the pen is */
/* The panel offers four: the round pen, the flat nib, the dots and the rake. How the flat nib is held (level, slanted
   or upright) is one of its variants, stepped through with L2 like pressure and fineliner. */
#define PANEL_BRUSHES 7
static int pen_flat = BR_SLANT; /* how the flat nib is held when it is picked */
static int pen_rake = BR_RAKE;  /* and the rake */
static int brush_flat(int b) { return b == BR_UPRIGHT || b == BR_LEVEL || b == BR_SLANT; }
static int brush_rake(int b) { return b == BR_RAKE || b == BR_RAKE_LEVEL || b == BR_RAKE_UPRIGHT; }
/* how a flat nib or a rake is held: 0 level, 1 slanted, 2 upright; -1 for the other brushes */
static int brush_hold(int b)
{
    return b == BR_LEVEL || b == BR_RAKE_LEVEL ? 0 : b == BR_SLANT || b == BR_RAKE ? 1 : b == BR_UPRIGHT || b == BR_RAKE_UPRIGHT ? 2 : -1;
}
static int panel_brush_id(int j) { return j == 0 ? BR_ROUND : j == 1 ? pen_flat : j == 2 ? BR_DOTS : j == 3 ? pen_rake : j == 4 ? BR_PENCIL : j == 5 ? BR_BLUR : BR_SMEAR; }

#define PAL_COLS 8
#define PAL_ROWS 4
#define PANEL_ROWS (PAL_ROWS + 2) /* the colours, and below them two rows of tones */
#define PAL_N (PAL_ROWS * PAL_COLS)
static const uint32_t palette[PAL_ROWS * PAL_COLS] = {
    /* black to white */
    0x000000, 0x242424, 0x494949, 0x6d6d6d, 0x929292, 0xb6b6b6, 0xdbdbdb, 0xffffff,
    /* strong:  red, orange, yellow, green, turquoise, blue, violet, pink */
    0xe02020, 0xf08010, 0xf5d000, 0x30a838, 0x10a8b0, 0x2060e0, 0x8040d0, 0xe040a0,
    /* light */
    0xf4a0a0, 0xf8c890, 0xfaec90, 0xa8dcac, 0x98dce0, 0xa0bcf4, 0xc8acec, 0xf4acd8,
    /* dark */
    0x801010, 0x8a4808, 0x8a7400, 0x1a6020, 0x086068, 0x103880, 0x482478, 0x80205c,
};
static uint32_t pen_color = 0x000000;
/* The second colour: what a blend ends in (it starts in the pen's colour). None means it fades to nothing. It has a
   panel of its own, with colours only. */
static uint32_t sec_color = 0xffffff;
static int sec_none = 1;
static int panel_sec;            /* the panel is open for the second colour (1), or for the colour of the paper (2) */
static SDL_Rect sec_hud;         /* where its icon was drawn at the top of the drawing; no width: not there */
/* the icons at the top of the drawing, where they were drawn: tool, brush, pen size, opacity, colour, layer; no width: not there.
   The pen taps them: each goes on to the next of its kind, round and round; the colour waits for a colour to be picked */
enum { HUD_TOOL, HUD_BRUSH, HUD_SIZE, HUD_OPACITY, HUD_COLOR, HUD_LAYER, HUD_ICONS };
static SDL_Rect hud_rect[HUD_ICONS];
static int pick_armed;           /* a colour icon was tapped: the next touch on the page takes its colour. 1 for the pen, 2 for the second colour */
static int need_present;
static void sec_set(uint32_t c, int none);
static int panel_open, panel_sel;
static int lpanel_open; /* the layers panel (second lit top button) */
static int lp_drag = -1; /* the layer whose opacity slider the pen holds, or -1 */
static void lpanel_drag(float x);
static void lpanel_drag_end(void);
static void lpanel_opacity_step(void);
static void lpanel_tap(float x, float y);
#define SW 64          /* a colour square */
#define SW_STEP 74
#define PANEL_PAD 22

#define PANEL_BRUSH (PAL_N + TONES) /* the entries of the panel after the colours and tones: the brushes */

/*
 * Colours of one's own: a row of swatches between the colours and the tones,
 * filled from the mixer. The mixer is a small pad at the side of the panel:
 * paint on it with the colours, smear them into each other, take a colour up
 * from it, and add that to the swatches. Paint mixes there as pigments do
 * (yellow and blue give green): the pad keeps, for each dot, the logarithm of
 * how much red, green and blue it gives back, and mixing is done on those.
 * Swatches and pad are kept in the file mixer.bin with the books.
 */
#define CUSTOM_N PAL_COLS
#define MIX_N 300
static uint32_t custom_col[CUSTOM_N];
static int custom_n, custom_next;   /* how many are filled; which is filled next once all are */
static int mixer_on;                /* the pad is shown: tapping a colour takes it up and leaves the panel open */
static int mix_tool;                /* 0 paint, 1 smear, 2 take a colour up */
static float *mix_log;              /* MIX_N * MIX_N * 3 */
static uint32_t *mix_px;            /* the same as a picture */
static int mix_loaded, mix_changed, mix_fresh, mix_down;
static float mix_brush[3], mix_at[2];
static int panel_obj;

static void mix_show(int x0, int y0, int x1, int y1)
{
    x0 = x0 < 0 ? 0 : x0; y0 = y0 < 0 ? 0 : y0; x1 = x1 > MIX_N ? MIX_N : x1; y1 = y1 > MIX_N ? MIX_N : y1;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            const float *l = &mix_log[(y * MIX_N + x) * 3];
            int c[3];
            for (int k = 0; k < 3; k++) { c[k] = (int)lroundf(expf(l[k]) * 255.0f); c[k] = c[k] < 0 ? 0 : c[k] > 255 ? 255 : c[k]; }
            mix_px[y * MIX_N + x] = 0xff000000u | ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | (uint32_t)c[2];
        }
    mix_fresh = 1;
}

static float mix_ln(int v) { return logf(v < 5 ? 5.0f / 255.0f : v / 255.0f); } /* black still gives a little back, as paint does */

static void mix_path(char *out, size_t n) { snprintf(out, n, "%s/mixer.bin", data_dir); }

static void mix_load(void)
{
    if (mix_loaded) return;
    mix_loaded = 1;
    mix_log = calloc((size_t)MIX_N * MIX_N * 3, sizeof(float)); /* log 1 = 0: white */
    mix_px = malloc((size_t)MIX_N * MIX_N * sizeof(uint32_t));
    if (!mix_log || !mix_px) { fprintf(stderr, "out of memory\n"); exit(1); }
    char path[600];
    mix_path(path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (f) {
        uint32_t h[3 + CUSTOM_N];
        unsigned char *b = malloc((size_t)MIX_N * MIX_N * 3);
        if (b && fread(h, 4, 3 + CUSTOM_N, f) == 3 + CUSTOM_N && h[0] == 0x3152584du && h[1] <= CUSTOM_N) {
            custom_n = (int)h[1];
            custom_next = (int)(h[2] % CUSTOM_N);
            for (int k = 0; k < CUSTOM_N; k++) custom_col[k] = h[3 + k] & 0xffffff;
            if (fread(b, 3, (size_t)MIX_N * MIX_N, f) == (size_t)MIX_N * MIX_N)
                for (int k = 0; k < MIX_N * MIX_N * 3; k++) mix_log[k] = mix_ln(b[k]);
        }
        free(b);
        fclose(f);
    }
    mix_show(0, 0, MIX_N, MIX_N);
}

static void mix_save(void)
{
    if (!mix_loaded || !mix_changed) return;
    char path[600];
    mix_path(path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t h[3 + CUSTOM_N] = { 0x3152584du, (uint32_t)custom_n, (uint32_t)custom_next };
    for (int k = 0; k < CUSTOM_N; k++) h[3 + k] = custom_col[k];
    fwrite(h, 4, 3 + CUSTOM_N, f);
    for (int k = 0; k < MIX_N * MIX_N; k++) {
        unsigned char b[3] = { (unsigned char)(mix_px[k] >> 16), (unsigned char)(mix_px[k] >> 8), (unsigned char)mix_px[k] };
        fwrite(b, 1, 3, f);
    }
    fclose(f);
    mix_changed = 0;
}

/* the colour of the pad round a place, as its three logarithms */
static void mix_under(float x, float y, int r, float *out)
{
    int n = 0;
    out[0] = out[1] = out[2] = 0;
    for (int yy = (int)y - r; yy <= (int)y + r; yy++)
        for (int xx = (int)x - r; xx <= (int)x + r; xx++) {
            if (xx < 0 || yy < 0 || xx >= MIX_N || yy >= MIX_N) continue;
            for (int k = 0; k < 3; k++) out[k] += mix_log[(yy * MIX_N + xx) * 3 + k];
            n++;
        }
    if (n) for (int k = 0; k < 3; k++) out[k] /= n;
}

static uint32_t pen_color_get(void);
static void pen_color_set(uint32_t c);

/* the brush touches the pad at a place: paint is laid down, or what lies there is pushed along; the brush takes some
   of what it passes over with it */
static void mix_dab(float x, float y, float p)
{
    float under[3], R = mix_tool == 0 ? 7.0f + 11.0f * p : 15.0f;
    if (mix_tool == 2) { /* taken up: this is the pen's colour now */
        mix_under(x, y, 1, under);
        uint32_t c = 0;
        for (int k = 0; k < 3; k++) { int v = (int)lroundf(expf(under[k]) * 255.0f); c = (c << 8) | (uint32_t)(v < 6 ? 0 : v > 255 ? 255 : v); }
        pen_color_set(c);
        return;
    }
    mix_under(x, y, (int)(R * 0.5f), under);
    for (int k = 0; k < 3; k++) mix_brush[k] += (under[k] - mix_brush[k]) * (mix_tool == 0 ? 0.06f : 0.30f);
    float flow = mix_tool == 0 ? 0.20f + 0.35f * p : 0.55f;
    int x0 = (int)(x - R) - 1, y0 = (int)(y - R) - 1, x1 = (int)(x + R) + 2, y1 = (int)(y + R) + 2;
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) {
            if (xx < 0 || yy < 0 || xx >= MIX_N || yy >= MIX_N) continue;
            float d = sqrtf((xx + 0.5f - x) * (xx + 0.5f - x) + (yy + 0.5f - y) * (yy + 0.5f - y)) / R;
            if (d >= 1) continue;
            float a = flow * (1 - d * d) * (1 - d * d), *l = &mix_log[(yy * MIX_N + xx) * 3];
            for (int k = 0; k < 3; k++) l[k] += (mix_brush[k] - l[k]) * a;
        }
    mix_show(x0, y0, x1, y1);
    mix_changed = 1;
}

/* the pen is put down on the pad at a place (in dots of the pad), or drawn on to one */
static void mix_pen(float x, float y, float p, int first)
{
    if (first) {
        uint32_t c = pen_color_get();
        if (mix_tool == 1) mix_under(x, y, 4, mix_brush); /* a clean finger: it starts with what lies there */
        else for (int k = 0; k < 3; k++) mix_brush[k] = mix_ln((int)(c >> (16 - 8 * k)) & 0xff);
        mix_dab(x, y, p);
    } else {
        float dx = x - mix_at[0], dy = y - mix_at[1], l = sqrtf(dx * dx + dy * dy);
        int n = (int)(l / 3.0f);
        if (n < 1) return; /* not far enough yet */
        for (int i = 1; i <= n; i++) mix_dab(mix_at[0] + dx * i / n, mix_at[1] + dy * i / n, p);
    }
    mix_at[0] = x; mix_at[1] = y;
}

/* the pen's colour goes into the next swatch; once all are filled, the oldest gives way */
static void custom_add(uint32_t c)
{
    for (int k = 0; k < custom_n; k++)
        if (custom_col[k] == c) return; /* it is there already */
    int at = custom_n < CUSTOM_N ? custom_n++ : custom_next;
    custom_col[at] = c;
    custom_next = (at + 1) % CUSTOM_N;
    mix_changed = 1;
    mix_save();
}

static int bd_on; /* the designer of one's own brushes is shown beside the panel, see below */
static int panel_left(void)
{
    int pw = PAL_COLS * SW_STEP - (SW_STEP - SW);
    return (((mixer_on || bd_on) && !panel_obj && !panel_sec) || panel_sec == 2) ? (W - (pw + 34 + MIX_N)) / 2 : (W - pw) / 2;
}
#define PANEL_H ((PANEL_ROWS + 3) * SW_STEP - (SW_STEP - SW) + 36)

/* The brushes of one's own making: a second row under the brushes, OWN_N places and a button that shows the
   designer beside the panel (where the mixer is shown; only one of the two at a time). */
#define OWN_N 7
#define PANEL_OWN (PANEL_BRUSH + PANEL_BRUSHES)
#define BD_ROWS OB_FIELDS
static int own_brush[OWN_N]; /* 0: the place is empty */
static int own_loaded;
static int bd_on, bd_slot, bd_del; /* the designer is shown; the place it works on; its "throw away" was tapped once */
static void own_path(char *out, size_t n) { snprintf(out, n, "%s/brushes.bin", data_dir); }
static void own_load(void)
{
    if (own_loaded) return;
    own_loaded = 1;
    char path[600];
    uint32_t h[1 + OWN_N];
    own_path(path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fread(h, 4, 1 + OWN_N, f) == 1 + OWN_N && h[0] == 0x3152424fu)
        for (int k = 0; k < OWN_N; k++) own_brush[k] = ob_valid(h[1 + k]) ? (int)h[1 + k] : 0;
    fclose(f);
}
static void own_save(void)
{
    char path[600];
    uint32_t h[1 + OWN_N] = { 0x3152424fu };
    for (int k = 0; k < OWN_N; k++) h[1 + k] = (uint32_t)own_brush[k];
    own_path(path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(h, 4, 1 + OWN_N, f);
    fclose(f);
}
static int side_on(void) { return ((mixer_on || bd_on) && !panel_obj && !panel_sec) || panel_sec == 2; } /* something is shown beside the panel */

static SDL_Rect swatch_rect(int i)
{
    /* from the top: a row of brushes, a row of one's own brushes, the colours, a row of one's own colours, and the
       tones; each stands a little apart */
    int row = i >= PANEL_OWN ? 1 : i >= PANEL_BRUSH ? 0 : i >= PAL_N ? 3 + i / PAL_COLS : 2 + i / PAL_COLS;
    int col = i >= PANEL_OWN ? i - PANEL_OWN : i >= PANEL_BRUSH ? i - PANEL_BRUSH : i % PAL_COLS;
    int gap = i >= PANEL_BRUSH ? 0 : i >= PAL_N ? 36 : 14;
    if (panel_sec == 2 && i < PAL_N) { row -= 2; gap = 0; } /* for the paper there are only colours: they stand at the top */
    SDL_Rect q = { panel_left() + col * SW_STEP, (H - PANEL_H) / 2 + row * SW_STEP + gap, SW, SW };
    return q;
}

static SDL_Rect custom_rect(int j)
{
    SDL_Rect q = { panel_left() + j * SW_STEP, (H - PANEL_H) / 2 + (2 + PAL_ROWS) * SW_STEP + 25, SW, SW };
    if (panel_sec == 2) q.y -= 2 * SW_STEP + 14;
    return q;
}

/* the mixer: 0 the button that shows it (in the row of brushes), 1 the pad, 2..4 paint, smear, take up, 5 the pen's
   colour, 6 add it to the swatches, 7 wipe the pad */
static SDL_Rect mixer_rect(int k)
{
    int x = panel_left() + PAL_COLS * SW_STEP - (SW_STEP - SW) + 34, y = (H - PANEL_H) / 2;
    if (k == 0) { SDL_Rect q = { panel_left() + 7 * SW_STEP, y, SW, SW }; return q; } /* the last place of the row of brushes */
    if (k == 1) { SDL_Rect q = { x, y, MIX_N, MIX_N }; return q; }
    if (k <= 4) { SDL_Rect q = { x + (k - 2) * 102, y + MIX_N + 14, 96, 46 }; return q; }
    if (k == 5) { SDL_Rect q = { x, y + MIX_N + 74, 96, 58 }; return q; }
    if (k == 6) { SDL_Rect q = { x + 102, y + MIX_N + 74, 198, 58 }; return q; }
    if (k == 7) { SDL_Rect q = { x, y + MIX_N + 146, 146, 46 }; return q; }
    if (k == 9) { SDL_Rect q = { x + 154, y + MIX_N + 146, 146, 46 }; return q; } /* the pad <-> the colour wheel */
    SDL_Rect q = { x, y + MIX_N + 206, MIX_N, PANEL_H - MIX_N - 206 }; /* 8: the pen's colour once more, as a large surface */
    return q;
}
static int in_rect(SDL_Rect q, float x, float y) { return x >= q.x && x < q.x + q.w && y >= q.y && y < q.y + q.h; }
/* the designer: -1 the button that shows it (the last place of the row of one's own brushes), 0 the line it draws,
   1..BD_ROWS its settings, BD_ROWS + 1 throw the brush away */
static SDL_Rect bd_rect(int k)
{
    int x = panel_left() + PAL_COLS * SW_STEP - (SW_STEP - SW) + 34, y = (H - PANEL_H) / 2;
    if (k < 0) { SDL_Rect q = { panel_left() + 7 * SW_STEP, y + SW_STEP, SW, SW }; return q; }
    if (k == 0) { SDL_Rect q = { x, y, MIX_N, 84 }; return q; }
    if (k <= BD_ROWS) { SDL_Rect q = { x, y + 98 + (k - 1) * 50, MIX_N, 44 }; return q; }
    SDL_Rect q = { x, y + 98 + BD_ROWS * 50 + 12, MIX_N, 46 };
    return q;
}
/* whether a setting counts for the brush as it is (the others are shown faint) */
static int bd_live(int b, int f)
{
    int scat = ob_get(b, OB_SCAT) != 0, many = ob_get(b, OB_POINTS) > 0;
    switch (f) {
    case OB_TIP: return !scat && !many;
    case OB_ANGLE: return !scat && (many || ob_get(b, OB_TIP) != 0);
    case OB_POINTS: return !scat;
    case OB_PSIZE: return !scat && many;
    case OB_STRAY: return scat;
    default: return 1;
    }
}
static void bd_value(int b, int f, char *out, size_t n)
{
    static const char *tip[5] = { "round", "oval", "flatter", "flat", "edge" }, *psz[3] = { "fine", "medium", "bold" };
    static const char *scat[4] = { "none", "light", "medium", "dense" }, *stray[3] = { "near", "medium", "far" };
    static const char *tap[4] = { "none", "short", "medium", "long" };
    int v = ob_get(b, f);
    switch (f) {
    case OB_TIP: snprintf(out, n, "%s", tip[v]); break;
    case OB_ANGLE: snprintf(out, n, "%d\xc2\xb0", v * 15); break;
    case OB_POINTS: snprintf(out, n, "%d", v + 1); break;
    case OB_PSIZE: snprintf(out, n, "%s", psz[v]); break;
    case OB_SCAT: snprintf(out, n, "%s", scat[v]); break;
    case OB_STRAY: snprintf(out, n, "%s", stray[v]); break;
    case OB_PMIN: snprintf(out, n, "%d %%", (int)(ob_pmin(b) * 100.0f + 0.5f)); break;
    case OB_OPAC: snprintf(out, n, "%s", v ? "on" : "off"); break;
    default: snprintf(out, n, "%s", tap[v]); break;
    }
}
/* the brush the designer works on: -1 if the pen has none of one's own */
static int bd_cur(void) { return bd_on && bd_slot >= 0 && bd_slot < OWN_N && own_brush[bd_slot] && own_brush[bd_slot] == pen_brush ? bd_slot : -1; }

/*
 * The panel usually sets the pen. Opened from a text's FILL or OUTLINE
 * button in the layers panel it sets that instead: panel_obj is then the
 * layer's number plus one and panel_part 1 for the fill, 2 for the outline.
 * It stays open so that a colour and a tone can both be picked, and closing
 * it leads back to the layers panel.
 */
static int panel_obj, panel_part;
static void obj_save(int id);
static void ohist_push(int id);

static uint32_t panel_color(void)
{
    if (panel_sec == 2) return page_color;
    if (panel_sec) return sec_none ? 0xff000000u : sec_color; /* none: no swatch is marked */
    if (!panel_obj) return pen_color;
    return panel_part == 1 ? lay_obj[panel_obj - 1].color : lay_obj[panel_obj - 1].ocolor;
}

static int panel_tone(void)
{
    if (!panel_obj) return pen_tone;
    const Obj *o = &lay_obj[panel_obj - 1];
    float tp = panel_part == 1 ? o->tone : o->otone, td = panel_part == 1 ? o->tdens : o->otdens;
    for (int t = 1; t < TONES; t++)
        if (tones[t][0] == tp && tones[t][1] == td) return t;
    return 0;
}

static uint32_t pen_color_get(void) { return pen_color; }
static void pen_color_set(uint32_t c) { pen_color = c; grad_color(c); }

/*
 * The colour wheel: a disc of all hues (round it) and how strong they are (from the middle outwards), and under it
 * a slider from black to the full colour. The pen picks on both. It is shown where the mixer's pad is, for the pen's
 * colour; and it is what sets the colour of the paper (the panel opened from the PAPER row of the layers panel).
 */
static int wheel_on;   /* the mixer shows the wheel in the place of its pad */
static int wheel_down; /* the pen holds: 1 the disc, 2 the slider */
static float wheel_h, wheel_s, wheel_v = 1;
static int paper_changed; /* the paper's colour is not in the page file yet */
static int rerender_pending;
static uint32_t hsv_rgb(float h, float s, float v)
{
    float f = (h - floorf(h)) * 6.0f, c[3];
    int i = (int)f;
    float t = f - i, p = v * (1 - s), q = v * (1 - s * t), u = v * (1 - s * (1 - t));
    switch (i % 6) {
    case 0: c[0] = v; c[1] = u; c[2] = p; break;
    case 1: c[0] = q; c[1] = v; c[2] = p; break;
    case 2: c[0] = p; c[1] = v; c[2] = u; break;
    case 3: c[0] = p; c[1] = q; c[2] = v; break;
    case 4: c[0] = u; c[1] = p; c[2] = v; break;
    default: c[0] = v; c[1] = p; c[2] = q; break;
    }
    return ((uint32_t)lroundf(c[0] * 255) << 16) | ((uint32_t)lroundf(c[1] * 255) << 8) | (uint32_t)lroundf(c[2] * 255);
}
static void rgb_hsv(uint32_t c, float *h, float *s, float *v)
{
    float r = ((c >> 16) & 0xff) / 255.0f, g = ((c >> 8) & 0xff) / 255.0f, b = (c & 0xff) / 255.0f;
    float mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b), d = mx - mn;
    *v = mx;
    *s = mx > 0 ? d / mx : 0;
    if (d <= 0) return; /* a grey: the hue stays where it was */
    float hh = mx == r ? (g - b) / d : mx == g ? 2 + (b - r) / d : 4 + (r - g) / d;
    hh /= 6;
    *h = hh < 0 ? hh + 1 : hh;
}
static int wheel_shown(void) { return panel_open && (panel_sec == 2 || (!panel_obj && !panel_sec && mixer_on && wheel_on)); }
static uint32_t wheel_get(void) { return panel_sec == 2 ? page_color : pen_color; }
static void paper_set(uint32_t c)
{
    c &= 0xffffff;
    if (c == page_color) return;
    page_color = c;
    paper_changed = 1;
    rerender_pending = 1;
    need_present = 1;
}
/* the paper's colour goes into the page file */
static void paper_commit(void)
{
    if (!paper_changed) return;
    paper_changed = 0;
    layers_save();
    printf("paper: colour %06x\n", page_color);
}
/* the paper is shown or hidden */
static void paper_vis_toggle(void)
{
    page_nopaper = !page_nopaper;
    paper_changed = 1;
    rerender_pending = 1;
    need_present = 1;
    paper_commit();
}
static void wheel_set(uint32_t c) { if (panel_sec == 2) paper_set(c); else pen_color_set(c); }
/* the wheel shows the colour it is for, also when that was chosen elsewhere */
static void wheel_sync(void) { if (hsv_rgb(wheel_h, wheel_s, wheel_v) != wheel_get()) rgb_hsv(wheel_get(), &wheel_h, &wheel_s, &wheel_v); }
static SDL_Rect wheel_rect(int k) /* 0 the disc, 1 the slider */
{
    SDL_Rect q = mixer_rect(1);
    if (k) { q.y += MIX_N + 14; q.h = 46; }
    return q;
}
#define WHEEL_R (MIX_N * 0.5f - 6)
static void wheel_pen(float x, float y)
{
    SDL_Rect d = wheel_rect(0), sl = wheel_rect(1);
    wheel_sync();
    if (wheel_down == 1) {
        float dx = x - (d.x + d.w * 0.5f), dy = y - (d.y + d.h * 0.5f), r = sqrtf(dx * dx + dy * dy);
        if (r > 4) { wheel_h = atan2f(dy, dx) / 6.2831853f; if (wheel_h < 0) wheel_h += 1; }
        wheel_s = r >= WHEEL_R ? 1 : r < 4 ? 0 : r / WHEEL_R;
        if (wheel_v < 0.05f) wheel_v = 1; /* from black, the disc would give black again: it lights up */
    } else {
        float v = (x - sl.x - 8) / (sl.w - 16);
        wheel_v = v < 0 ? 0 : v > 1 ? 1 : v;
    }
    wheel_set(hsv_rgb(wheel_h, wheel_s, wheel_v));
    need_present = 1;
}

static void panel_toggle(void)
{
    int paper = panel_sec == 2;
    stroke_finish();
    panel_open = !panel_open;
    mix_down = 0;
    wheel_down = 0;
    panel_sec = 0;
    if (paper) { /* the paper's colour is set: back to the layers panel it was opened from */
        paper_commit();
        panel_open = 0;
        lpanel_open = 1;
        if (pen.touching) pen_block = 1;
        return;
    }
    if (panel_open) {
        mix_load();
        own_load();
        bd_on = bd_del = 0;
        panel_obj = 0;
        panel_sel = 0;
        for (int i = 0; i < PAL_ROWS * PAL_COLS; i++)
            if (palette[i] == pen_color) panel_sel = i;
    } else if (panel_obj) { /* back to the layers panel it was opened from */
        panel_obj = 0;
        lpanel_open = 1;
    }
    if (pen.touching) pen_block = 1;
}

/* the panel for the second colour: the colours and one's own colours, and a place for "none" */
static void panel_open_sec(void)
{
    stroke_finish();
    panel_open = 1;
    lpanel_open = 0;
    panel_obj = 0;
    panel_sec = 1;
    mix_down = 0;
    panel_sel = 0;
    for (int i = 0; i < PAL_ROWS * PAL_COLS; i++)
        if (!sec_none && palette[i] == sec_color) panel_sel = i;
    if (pen.touching) pen_block = 1;
    need_present = 1;
}

/* the panel for the colour of the paper: the colours, one's own colours, and the colour wheel beside them */
static void panel_open_paper(void)
{
    stroke_finish();
    panel_open = 1;
    lpanel_open = 0;
    panel_obj = 0;
    panel_sec = 2;
    mix_down = 0;
    wheel_down = 0;
    mix_load();
    panel_sel = 0;
    for (int i = 0; i < PAL_ROWS * PAL_COLS; i++)
        if (palette[i] == page_color) panel_sel = i;
    if (pen.touching) pen_block = 1;
    need_present = 1;
}

/* where the panel ends: its last swatch */
static SDL_Rect panel_last(void)
{
    if (panel_sec == 2) { /* the paper: down to the foot of the wheel's column */
        SDL_Rect q = custom_rect(CUSTOM_N - 1);
        q.h = (H - PANEL_H) / 2 + MIX_N + 132 - q.y;
        return q;
    }
    return panel_sec == 1 ? custom_rect(CUSTOM_N - 1) : swatch_rect(PAL_N + TONES - 1);
}
/* and where it begins: with the brushes; for a text with the colours; for the second colour with the place for "none" */
static SDL_Rect panel_first(void) { return swatch_rect(panel_obj || panel_sec == 2 ? 0 : panel_sec == 1 ? PANEL_OWN : PANEL_BRUSH); }

/* the panel, for the fill (part 1) or the outline (part 2) of the text on a layer */
static void panel_open_obj(int id, int part)
{
    ohist_push(id);
    panel_open = 1;
    lpanel_open = 0;
    panel_obj = id + 1;
    panel_part = part;
    mix_load();
    mix_down = 0;
    panel_sel = 0;
    for (int i = 0; i < PAL_ROWS * PAL_COLS; i++)
        if (palette[i] == panel_color()) panel_sel = i;
    if (pen.touching) pen_block = 1;
}

static void panel_pick(int i)
{
    if (panel_sec == 2) { /* the paper: the panel stays, for the wheel */
        if (i < PAL_N) { paper_set(palette[i]); paper_commit(); }
        pen_block = pen.touching;
        return;
    }
    if (panel_sec) {
        if (i < PAL_N) sec_set(palette[i], 0);
        if (!bar_w) { panel_open = 0; panel_sec = 0; }
        pen_block = pen.touching;
        return;
    }
    if (panel_obj) {
        Obj *o = &lay_obj[panel_obj - 1];
        if (i >= PAL_N) {
            if (panel_part == 1) { o->tone = tones[i - PAL_N][0]; o->tdens = tones[i - PAL_N][1]; }
            else { o->otone = tones[i - PAL_N][0]; o->otdens = tones[i - PAL_N][1]; }
        } else if (panel_part == 1) o->color = palette[i];
        else o->ocolor = palette[i];
        if (panel_part == 2 && o->oline <= 0) o->oline = 0.7f; /* an outline that is given a colour should show */
        obj_save(panel_obj - 1);
        pen_block = pen.touching;
        return;
    }
    if (i >= PANEL_OWN) { /* a brush of one's own; an empty place gets a new one, and the designer with it */
        int j = i - PANEL_OWN;
        if (!own_brush[j]) { own_brush[j] = OB_NEW; own_save(); bd_on = 1; mixer_on = 0; }
        pen_brush = own_brush[j];
        bd_slot = j;
        bd_del = 0;
        if (bd_on) { pen_block = pen.touching; return; } /* being worked on: the panel stays */
    } else if (i >= PANEL_BRUSH) pen_brush = panel_brush_id(i - PANEL_BRUSH);
    else if (i >= PAL_N) pen_tone = i - PAL_N;
    else {
        pen_color = palette[i];
        grad_color(pen_color);
        if (mixer_on) { pen_block = pen.touching; return; } /* taken up for the pad: the panel stays */
    }
    if (!bar_w) panel_open = 0; /* on a tablet it stays, to choose more: a tap beside it closes it */
    pen_block = pen.touching; /* the tap that picked the colour must not draw */
}

/* the pen touched the screen while the panel is open */
static void panel_tap(float x, float y)
{
    if (bar_w) { /* a tablet: the panel stays until the pen taps beside it */
        SDL_Rect f = panel_first(), l = panel_last();
        int x1 = l.x + l.w + PANEL_PAD + (side_on() ? 34 + MIX_N : 0);
        if (x < f.x - PANEL_PAD || x >= x1 || y < f.y - PANEL_PAD || y >= l.y + l.h + PANEL_PAD) {
            panel_toggle();
            pen_block = pen.touching;
            return;
        }
    }
    if (wheel_shown()) { /* the colour wheel: the pen picks on it until it is lifted */
        if (in_rect(wheel_rect(0), x, y)) { wheel_down = 1; wheel_pen(x, y); return; }
        if (in_rect(wheel_rect(1), x, y)) { wheel_down = 2; wheel_pen(x, y); return; }
    }
    if (panel_sec == 2 && in_rect(mixer_rect(6), x, y)) { custom_add(page_color); pen_block = pen.touching; return; }
    for (int j = 0; j < custom_n; j++) { /* a colour of one's own */
        SDL_Rect q = custom_rect(j);
        if (!(x >= q.x - 5 && x < q.x + q.w + 5 && y >= q.y - 5 && y < q.y + q.h + 5)) continue;
        if (panel_sec == 2) { paper_set(custom_col[j]); paper_commit(); }
        else if (panel_sec) {
            sec_set(custom_col[j], 0);
            if (!bar_w) { panel_open = 0; panel_sec = 0; }
        } else if (panel_obj) {
            Obj *o = &lay_obj[panel_obj - 1];
            if (panel_part == 1) o->color = custom_col[j]; else o->ocolor = custom_col[j];
            if (panel_part == 2 && o->oline <= 0) o->oline = 0.7f;
            obj_save(panel_obj - 1);
        } else {
            pen_color = custom_col[j];
            grad_color(pen_color);
            if (!mixer_on && !bar_w) panel_open = 0;
        }
        pen_block = pen.touching;
        return;
    }
    if (panel_sec) { /* colours only, and "none" above them */
        if (panel_sec == 1 && in_rect(swatch_rect(PANEL_OWN), x, y)) {
            sec_set(sec_color, 1);
            if (!bar_w) { panel_open = 0; panel_sec = 0; }
            pen_block = pen.touching;
            return;
        }
        for (int i = 0; i < PAL_N; i++) {
            SDL_Rect q = swatch_rect(i);
            if (x >= q.x - 5 && x < q.x + q.w + 5 && y >= q.y - 5 && y < q.y + q.h + 5) { panel_pick(i); return; }
        }
        return;
    }
    if (!panel_obj) {
        if (in_rect(mixer_rect(0), x, y)) { mixer_on = !mixer_on; bd_on = 0; pen_block = pen.touching; return; }
        if (in_rect(bd_rect(-1), x, y)) { /* the designer, for the brush of one's own the pen has */
            bd_on = !bd_on;
            mixer_on = 0;
            bd_del = 0;
            for (int j = 0; bd_on && j < OWN_N; j++)
                if (own_brush[j] && own_brush[j] == pen_brush && !(bd_slot < OWN_N && own_brush[bd_slot] == pen_brush)) bd_slot = j;
            pen_block = pen.touching;
            return;
        }
        if (bd_on) {
            int j = bd_cur();
            for (int k = 1; j >= 0 && k <= BD_ROWS; k++) { /* a setting: the left half steps back, the right half on */
                SDL_Rect q = bd_rect(k);
                int f = k - 1, v = ob_get(own_brush[j], f);
                if (!in_rect(q, x, y)) continue;
                v = (v + (x < q.x + q.w / 2 ? ob_count[f] - 1 : 1)) % ob_count[f];
                own_brush[j] = pen_brush = ob_set(own_brush[j], f, v);
                own_save();
                bd_del = 0;
                pen_block = pen.touching;
                return;
            }
            if (j >= 0 && in_rect(bd_rect(BD_ROWS + 1), x, y)) { /* thrown away at the second tap */
                if (bd_del) { own_brush[j] = 0; own_save(); pen_brush = BR_ROUND; bd_del = 0; }
                else bd_del = 1;
                pen_block = pen.touching;
                return;
            }
        }
        if (mixer_on) {
            SDL_Rect pad = mixer_rect(1);
            if (!wheel_on && in_rect(pad, x, y)) { /* the pen is on the pad: it paints until it is lifted */
                mix_down = 1;
                mix_pen(x - pad.x, y - pad.y, pen.p > 0 ? pen.p : 0.5f, 1);
                return;
            }
            for (int k = 2; k <= 4 && !wheel_on; k++)
                if (in_rect(mixer_rect(k), x, y)) { mix_tool = k - 2; pen_block = pen.touching; return; }
            if (in_rect(mixer_rect(9), x, y)) { wheel_on = !wheel_on; pen_block = pen.touching; return; }
            if (in_rect(mixer_rect(6), x, y)) { custom_add(pen_color); pen_block = pen.touching; return; }
            if (!wheel_on && in_rect(mixer_rect(7), x, y)) {
                memset(mix_log, 0, (size_t)MIX_N * MIX_N * 3 * sizeof(float));
                mix_show(0, 0, MIX_N, MIX_N);
                mix_changed = 1;
                pen_block = pen.touching;
                return;
            }
        }
    }
    for (int i = 0; i < PANEL_BRUSH + (panel_obj ? 0 : PANEL_BRUSHES + OWN_N); i++) { /* a text has no brush */
        SDL_Rect q = swatch_rect(i);
        if (x >= q.x - 5 && x < q.x + q.w + 5 && y >= q.y - 5 && y < q.y + q.h + 5) { panel_pick(i); return; }
    }
}

static void panel_button(int b)
{
    if (panel_sec) { /* only the colours */
        if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT && panel_sel % PAL_COLS > 0) panel_sel--;
        else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT && panel_sel % PAL_COLS < PAL_COLS - 1) panel_sel++;
        else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP && panel_sel >= PAL_COLS) panel_sel -= PAL_COLS;
        else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN && panel_sel < PAL_N - PAL_COLS) panel_sel += PAL_COLS;
        else if (b == SDL_CONTROLLER_BUTTON_A) panel_pick(panel_sel);
        else if (b == SDL_CONTROLLER_BUTTON_B) panel_toggle();
        return;
    }
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
        if (panel_sel >= PANEL_OWN) { if (panel_sel > PANEL_OWN) panel_sel--; }
        else if (panel_sel >= PANEL_BRUSH) { if (panel_sel > PANEL_BRUSH) panel_sel--; }
        else if (panel_sel % PAL_COLS > 0) panel_sel--;
        break;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
        if (panel_sel >= PANEL_OWN) { if (panel_sel < PANEL_OWN + OWN_N - 1) panel_sel++; }
        else if (panel_sel >= PANEL_BRUSH) { if (panel_sel < PANEL_BRUSH + PANEL_BRUSHES - 1) panel_sel++; }
        else if (panel_sel % PAL_COLS < PAL_COLS - 1) panel_sel++;
        break;
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
        if (panel_sel >= PANEL_OWN) { panel_sel = PANEL_BRUSH + (panel_sel - PANEL_OWN); break; } /* from one's own brushes up to the brushes */
        if (panel_sel >= PANEL_BRUSH) break;
        if (panel_sel >= PAL_COLS) panel_sel -= PAL_COLS;
        else if (!panel_obj) panel_sel = PANEL_OWN + (panel_sel < OWN_N ? panel_sel : OWN_N - 1); /* up to one's own brushes */
        break;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        if (panel_sel >= PANEL_OWN) panel_sel -= PANEL_OWN;
        else if (panel_sel >= PANEL_BRUSH) panel_sel = PANEL_OWN + (panel_sel - PANEL_BRUSH);
        else if (panel_sel < (PANEL_ROWS - 1) * PAL_COLS) panel_sel += PAL_COLS;
        break;
    case SDL_CONTROLLER_BUTTON_A: panel_pick(panel_sel); break;
    case SDL_CONTROLLER_BUTTON_B: panel_toggle(); break;
    default: break;
    }
}

/*
 * Lasso fill (the X button switches it on and off). The pen builds an
 * outline that stays open until it is brought back to where it began:
 * dragging the pen adds a freehand piece, and lifting it and putting it down
 * somewhere else adds a straight line to that spot. So an outline can be
 * straight-edged, freehand, or both. When the pen touches the starting point
 * again, the shape is closed and filled with the pen's colour, opacity and
 * tone. A filled shape is stored like a stroke: its points are the outline.
 */
#define LASSO_SNAP_PX 14.0f /* how close to the starting point counts as reaching it */
#define LASSO_RUNS 256
static int tool_lasso;
static Pt *lasso_pts;
static int lasso_n, lasso_cap;
static int lasso_down;     /* the pen is on the page, adding to the outline */
static int lasso_left;     /* the outline has moved away from its starting point */
static int lasso_run[LASSO_RUNS], lasso_nrun; /* where each pen-down began, so the last piece can be taken back */
static int need_present;

static void lasso_cancel(void)
{
    lasso_n = 0;
    lasso_down = lasso_left = 0;
    lasso_nrun = 0;
    need_present = 1;
}

/* take back the piece added since the pen was last put down */
static void lasso_back(void)
{
    if (lasso_nrun > 0) lasso_n = lasso_run[--lasso_nrun];
    else lasso_n = 0;
    if (lasso_n <= 0) lasso_cancel();
    lasso_down = 0;
    need_present = 1;
}

static void lasso_add(Pt pt)
{
    if (lasso_n == lasso_cap) {
        lasso_cap = lasso_cap ? lasso_cap * 2 : 256;
        lasso_pts = realloc(lasso_pts, (size_t)lasso_cap * sizeof(Pt));
        if (!lasso_pts) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    lasso_pts[lasso_n++] = pt;
}

/*
 * Blends. The lasso fills with one colour, or with a blend: along a line, or from a centre outwards (the same
 * button that steps through the pen's variants steps through these three). A blend runs from one colour and
 * opacity to another; an opacity of 0 lets it fade to nothing. Where it starts and where it ends are two handles
 * on the page, a round one and a square one. They show for the shape just filled, and again for any blend the pen
 * is held still on. One of them is marked: a colour chosen in the panel and the opacity go to that end. The shape
 * stays what it is, an outline with two colours and two places, so all of this can be changed at any later time.
 */
static int fill_kind;            /* what the lasso fills with: 0 one colour, 1 a blend along a line, 2 one from a centre */
static int grad_ed = -1;         /* the filled shape whose handles show, or -1 */
static const Pt *grad_pts;       /* its points, to know it again */
static int grad_sel = 1;         /* the end the colour and the opacity go to: 0 where it starts, 1 where it ends */
static int grad_grab = -1;       /* the handle the pen holds */
static int grad_moved;
static struct { int ok, kind; float g[4]; uint32_t c[2]; float o[2]; } grad_was; /* before the last change, for undo */
static int grad_hold_on;         /* the pen was put down and has not moved yet: it may be asking for a blend's handles */
static Uint32 grad_hold_t;
static float grad_hold_x, grad_hold_y;
#define GRAD_OPS 6
static const float grad_ops[GRAD_OPS] = { 0, 0.10f, 0.25f, 0.50f, 0.75f, 1.00f };
#define GRAD_HIT_PX 24.0f
#define GRAD_HOLD_MS 500
static void page_resave(void);
static int rerender_pending;
static int whole_hit(const Stroke *s, float x, float y, float r);

static void grad_end(void)
{
    if (grad_ed >= 0) need_present = 1;
    grad_ed = -1;
    grad_grab = -1;
    grad_was.ok = 0;
}

/* the shape whose handles show, if it is still there and still worked on */
static Stroke *grad_stroke(void)
{
    if (grad_ed < 0) return NULL;
    if (grad_ed < nstrokes && tool_lasso && !lay_type[lay_active]) {
        Stroke *s = &strokes[grad_ed];
        if (s->pts == grad_pts && s->fill && s->grad && s->layer == lay_active) return s;
    }
    grad_end();
    return NULL;
}

static void grad_begin(int idx)
{
    grad_ed = idx;
    grad_pts = strokes[idx].pts;
    grad_sel = 1;
    grad_grab = -1;
    grad_was.ok = 0;
    need_present = 1;
}

static void grad_keep(const Stroke *s)
{
    grad_was.ok = 1;
    grad_was.kind = s->grad;
    grad_was.g[0] = s->gx0; grad_was.g[1] = s->gy0; grad_was.g[2] = s->gx1; grad_was.g[3] = s->gy1;
    grad_was.c[0] = s->color; grad_was.c[1] = s->color2;
    grad_was.o[0] = s->opacity; grad_was.o[1] = s->opacity2;
}

static void grad_saved(void)
{
    page_resave();
    rerender_pending = 1;
    need_present = 1;
}

/* undo of the last change to the blend whose handles show; returns 1 if there was one */
static int grad_undo_do(void)
{
    Stroke *s = grad_stroke();
    if (!s || !grad_was.ok) return 0;
    s->grad = fill_kind = grad_was.kind;
    s->gx0 = grad_was.g[0]; s->gy0 = grad_was.g[1]; s->gx1 = grad_was.g[2]; s->gy1 = grad_was.g[3];
    s->color = grad_was.c[0]; s->color2 = grad_was.c[1];
    s->opacity = grad_was.o[0]; s->opacity2 = grad_was.o[1];
    grad_was.ok = 0;
    grad_saved();
    return 1;
}

/* the pen's colour was chosen: the blend whose handles show starts in it. An end that fades to nothing fades in
   the same colour, so nothing of another colour shows on the way */
static void grad_color(uint32_t c)
{
    Stroke *s = grad_stroke();
    if (!s) return;
    grad_keep(s);
    s->color = c & 0xffffff;
    if (s->opacity <= 0) s->opacity = s->opacity2 > 0 ? s->opacity2 : 1;
    if (s->opacity2 <= 0) s->color2 = s->color;
    grad_saved();
}

/* the second colour was chosen (or none): new blends end in it, and so does the one whose handles show */
static void sec_set(uint32_t c, int none)
{
    sec_color = c & 0xffffff;
    sec_none = none;
    need_present = 1;
    Stroke *s = grad_stroke();
    if (!s) return;
    grad_keep(s);
    if (none) { s->color2 = s->color; s->opacity2 = 0; }
    else {
        s->color2 = sec_color;
        if (s->opacity2 <= 0) s->opacity2 = s->opacity > 0 ? s->opacity : 1;
    }
    grad_saved();
}

/* the opacity of the marked end, one step on (d = 1) or back (-1); returns 0 if no blend shows its handles */
static int grad_opacity_step(int d, int round)
{
    Stroke *s = grad_stroke();
    if (!s) return 0;
    float *o = grad_sel ? &s->opacity2 : &s->opacity;
    int i = 0;
    for (int k = 1; k < GRAD_OPS; k++)
        if (fabsf(grad_ops[k] - *o) < fabsf(grad_ops[i] - *o)) i = k;
    i += d;
    if (round) i = (i + GRAD_OPS) % GRAD_OPS;
    else i = i < 0 ? 0 : i > GRAD_OPS - 1 ? GRAD_OPS - 1 : i;
    if (grad_ops[i] != *o) {
        grad_keep(s);
        *o = grad_ops[i];
        grad_saved();
    }
    return 1;
}

/* the opacity to show, in percent: that of the marked end of a blend, otherwise the pen's */
static int opacity_shown(void)
{
    const Stroke *s = grad_stroke();
    return (int)lroundf((s ? (grad_sel ? s->opacity2 : s->opacity) : pen_opacities[pen_opacity_i]) * 100);
}

static uint32_t color_shown(void) { return pen_color; }

/* the next kind of fill. A blend that shows its handles changes between the two kinds of blend */
static void fill_kind_next(void)
{
    Stroke *s = grad_stroke();
    if (s) {
        grad_keep(s);
        s->grad = fill_kind = s->grad == 1 ? 2 : 1;
        grad_saved();
    } else fill_kind = (fill_kind + 1) % 3;
    printf("fill: %s\n", fill_kind == 0 ? "one colour" : fill_kind == 1 ? "a blend along a line" : "a blend from a centre");
    fflush(stdout);
    need_present = 1;
}

/* the handles of the topmost blend of this layer that lies at this place; returns 0 if there is none */
static int grad_pick(float x, float y)
{
    for (int i = nstrokes - 1; i >= 0; i--) {
        const Stroke *s = &strokes[i];
        if (s->layer != lay_active || !s->fill || !s->grad || s->n < 3 || !whole_hit(s, x, y, 0)) continue;
        lasso_cancel();
        grad_begin(i);
        pen_color = s->color; /* the two colours on show are those of this blend now */
        sec_none = s->opacity2 <= 0;
        if (!sec_none) sec_color = s->color2;
        fill_kind = s->grad;
        if (pen.touching) pen_block = 1; /* the pen must be lifted before it does anything else */
        return 1;
    }
    return 0;
}

/* a pen that rests sends nothing: whether it has been held still long enough is watched from the frame */
static void grad_hold_check(void)
{
    if (!grad_hold_on) return;
    float dx = pen.sx - grad_hold_x, dy = pen.sy - grad_hold_y;
    if (!tool_lasso || !pen.touching || !lasso_down || lasso_nrun != 1 || dx * dx + dy * dy > 8.0f * 8.0f) { grad_hold_on = 0; return; }
    if (SDL_GetTicks() - grad_hold_t < GRAD_HOLD_MS) return;
    grad_hold_on = 0;
    grad_pick(sp_x(grad_hold_x, grad_hold_y), sp_y(grad_hold_x, grad_hold_y));
}

/* the pen and the two handles; returns 1 if they took the pen */
static int grad_pen(void)
{
    Stroke *s = grad_stroke();
    if (!s) return 0;
    if (grad_grab >= 0) {
        if (!pen.touching) { /* let go */
            grad_grab = -1;
            if (grad_moved) grad_saved();
            need_present = 1;
            return 1;
        }
        float x = sp_x(pen.sx, pen.sy), y = sp_y(pen.sx, pen.sy);
        float *gx = grad_grab ? &s->gx1 : &s->gx0, *gy = grad_grab ? &s->gy1 : &s->gy0;
        float mx = ps_x(*gx, *gy) - pen.sx, my = ps_y(*gx, *gy) - pen.sy;
        if (!grad_moved && mx * mx + my * my < 3.0f * 3.0f) return 1; /* a tap only marks the handle */
        if (!grad_moved) { grad_keep(s); grad_moved = 1; }
        *gx = x; *gy = y;
        rerender_pending = 1;
        need_present = 1;
        return 1;
    }
    if (!pen.touching || lasso_n > 0 || lasso_down) return 0;
    for (int k = 1; k >= 0; k--) {
        float hx = ps_x(k ? s->gx1 : s->gx0, k ? s->gy1 : s->gy0) - pen.sx, hy = ps_y(k ? s->gx1 : s->gx0, k ? s->gy1 : s->gy0) - pen.sy;
        if (hx * hx + hy * hy >= GRAD_HIT_PX * GRAD_HIT_PX) continue;
        grad_grab = grad_sel = k;
        grad_moved = 0;
        need_present = 1;
        return 1;
    }
    return 0;
}

/* the pen was lifted: the outline becomes a filled shape */
static void lasso_finish(void)
{
    if (lasso_n >= 3) {
        Stroke *s = stroke_begin();
        int rub = ERASE_LASSO; /* the eraser's lasso: what it goes round is rubbed out */
        s->fill = 1;
        s->layer = lay_active;
        s->color = rub ? 0 : pen_color;
        s->opacity = rub ? 0 : pen_opacities[pen_opacity_i];
        s->tone_pitch = rub ? 0 : tones[pen_tone][0];
        s->tone_density = rub ? 0 : tones[pen_tone][1];
        s->width = 0.01f; /* the outline itself has no width */
        if (rub) s->erase_r = 0.01f;
        for (int i = 0; i < lasso_n; i++) stroke_add(s, lasso_pts[i]);
        if (fill_kind && !rub) {
            /* a blend: from the pen's colour to nothing, down the shape or from its middle to its rim. It is of
               solid colour: the tones have fades of their own */
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (int i = 0; i < lasso_n; i++) {
                if (lasso_pts[i].x < x0) x0 = lasso_pts[i].x;
                if (lasso_pts[i].y < y0) y0 = lasso_pts[i].y;
                if (lasso_pts[i].x > x1) x1 = lasso_pts[i].x;
                if (lasso_pts[i].y > y1) y1 = lasso_pts[i].y;
            }
            float cx = 0.5f * (x0 + x1), cy = 0.5f * (y0 + y1), hw = 0.5f * (x1 - x0), hh = 0.5f * (y1 - y0);
            s->grad = fill_kind;
            s->tone_pitch = s->tone_density = 0;
            s->color2 = sec_none ? pen_color : sec_color;
            s->opacity2 = sec_none ? 0 : s->opacity;
            s->gx0 = cx; s->gy0 = fill_kind == 1 ? y0 : cy;
            s->gx1 = fill_kind == 1 ? cx : cx + (hw > hh ? hw : hh); s->gy1 = fill_kind == 1 ? y1 : cy;
        }
        page_append(s);
        stroke_draw_live(s);
        live_commit();
        redo_clear();
        if (fill_kind && !ERASE_LASSO) grad_begin(nstrokes - 1);
    }
    lasso_cancel();
}

/*
 * Select and transform (the Y button). An outline is drawn exactly as for the
 * lasso fill; when it closes, the strokes of the current layer that lie
 * mostly inside it are selected and get a box with handles around them:
 *   - drag inside the box to move,
 *   - drag a corner or an edge handle to scale,
 *   - drag the round knob above the box to rotate,
 *   - in distort mode (L2) each corner moves on its own.
 * A applies the change, B puts everything back. The strokes stay vector:
 * their points are moved, and their widths follow the change in size.
 */
typedef struct { int idx; Pt *pts; int n; float width, erase_r; float *clip; int clip_len, made; float g[4]; } Snap; /* a stroke as it was;
   made: it is the piece inside the lasso of the stroke right before it, which was cut in two for this selection */
static int tool_select;
static int sel_active;
static Snap *sel_snap;            /* the selected strokes as they were before the transform */
static int nsel;
static Snap *xf_undo;             /* the last applied transform, so it can be undone once */
static int nxf_undo;
static float sel_q[4];            /* the box as it was: x0, y0, x1, y1 in mm */
static float sel_p[4][2];         /* its corners now: top left, top right, bottom right, bottom left */
static float sel_p0[4][2], sel_pen0[2]; /* corners and pen at the start of a drag */
static int sel_distort;            /* how the box is worked on: 0 moved, scaled and turned, 1 its corners pulled, 2 its mesh pulled */
/* the mesh: four by four dots over the box, kept in the box's own measure (0..1 across and down). Left alone they
   stand evenly; one that is pulled takes the picture around it along, and the box can still be moved, scaled,
   turned and distorted as a whole. Dot number = column + 4 * row. */
static float sel_mesh[16][2], sel_mesh0[16][2];
static int sel_meshed;             /* a dot has been pulled */
static void sel_mesh_reset(void)
{
    for (int i = 0; i < 16; i++) { sel_mesh[i][0] = (i % 4) / 3.0f; sel_mesh[i][1] = (i / 4) / 3.0f; }
    sel_meshed = 0;
}
static int sel_grab = -1;         /* -1 nothing, -2 missed, 0..3 corner, 4..7 edge (top, right, bottom, left), 8 knob, 9 move */
static int sel_dirty, sel_changed;
static int cur_book, cur_page;
#define SEL_HIT_PX 20.0f
#define SEL_KNOB_PX 38.0f

static void snaps_free(Snap *a, int n)
{
    for (int i = 0; i < n; i++) { free(a[i].pts); free(a[i].clip); }
    free(a);
}

static void xf_undo_clear(void)
{
    if (xf_undo) snaps_free(xf_undo, nxf_undo);
    xf_undo = NULL;
    nxf_undo = 0;
}

static void stroke_rebbox(Stroke *s)
{
    s->minx = s->miny = 1e9f;
    s->maxx = s->maxy = -1e9f;
    for (int k = 0; k < s->n; k++) stroke_grow_bbox(s, s->pts[k]);
}

/* put strokes back as they were */
static void snaps_restore(Snap *a, int n)
{
    for (int i = 0; i < n; i++) {
        Stroke *s = &strokes[a[i].idx];
        memcpy(s->pts, a[i].pts, (size_t)a[i].n * sizeof(Pt));
        if (a[i].clip_len && s->clip_len == a[i].clip_len) memcpy(s->clip, a[i].clip, (size_t)a[i].clip_len * 4);
        s->width = a[i].width;
        s->erase_r = a[i].erase_r;
        s->gx0 = a[i].g[0]; s->gy0 = a[i].g[1]; s->gx1 = a[i].g[2]; s->gy1 = a[i].g[3];
        stroke_rebbox(s);
    }
}

/* the page file after strokes were changed in place */
static void page_resave(void)
{
    page_close();
    page_rewrite(cur_book, cur_page);
    page_open_append(cur_book, cur_page);
}

/* where a point of the original box (u, v from 0 to 1 across it) lies in the box as it is now */
static float sel_m[8];
static void sel_map_setup(void)
{
    float x0 = sel_p[0][0], y0 = sel_p[0][1], x1 = sel_p[1][0], y1 = sel_p[1][1];
    float x2 = sel_p[2][0], y2 = sel_p[2][1], x3 = sel_p[3][0], y3 = sel_p[3][1];
    float sx = x0 - x1 + x2 - x3, sy = y0 - y1 + y2 - y3;
    float dx1 = x1 - x2, dx2 = x3 - x2, dy1 = y1 - y2, dy2 = y3 - y2;
    float det = dx1 * dy2 - dy1 * dx2, g = 0, h = 0;
    if ((fabsf(sx) > 1e-5f || fabsf(sy) > 1e-5f) && fabsf(det) > 1e-9f) { /* not a parallelogram: perspective */
        g = (sx * dy2 - sy * dx2) / det;
        h = (dx1 * sy - dy1 * sx) / det;
    }
    sel_m[0] = x1 - x0 + g * x1; sel_m[1] = x3 - x0 + h * x3; sel_m[2] = x0;
    sel_m[3] = y1 - y0 + g * y1; sel_m[4] = y3 - y0 + h * y3; sel_m[5] = y0;
    sel_m[6] = g; sel_m[7] = h;
}

/* the four weights with which the dots of a row (or a column) of the mesh count at t: the surface passes through every dot */
static void mesh_w(float t, float w[4])
{
    t *= 3;
    w[0] = -(t - 1) * (t - 2) * (t - 3) / 6;
    w[1] = t * (t - 2) * (t - 3) / 2;
    w[2] = -t * (t - 1) * (t - 3) / 2;
    w[3] = t * (t - 1) * (t - 2) / 6;
}

/* where the mesh puts a place of the box, still in the box's own measure */
static void sel_meshmap(float *u, float *v)
{
    float a[4], b[4], x = 0, y = 0;
    mesh_w(*u, a);
    mesh_w(*v, b);
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            x += a[i] * b[j] * sel_mesh[j * 4 + i][0];
            y += a[i] * b[j] * sel_mesh[j * 4 + i][1];
        }
    *u = x; *v = y;
}

/* the other way round for the box alone: where in the box (u, v) a place of the page lies */
static void sel_unquad(float x, float y, float *u, float *v)
{
    const float *m = sel_m;
    float A = m[4] - m[5] * m[7], B = m[2] * m[7] - m[1], C = m[1] * m[5] - m[2] * m[4];
    float D = m[5] * m[6] - m[3], E = m[0] - m[2] * m[6], F = m[2] * m[3] - m[0] * m[5];
    float G = m[3] * m[7] - m[4] * m[6], H = m[1] * m[6] - m[0] * m[7], I = m[0] * m[4] - m[1] * m[3];
    float w = G * x + H * y + I;
    if (fabsf(w) < 1e-9f) w = w < 0 ? -1e-9f : 1e-9f;
    *u = (A * x + B * y + C) / w;
    *v = (D * x + E * y + F) / w;
}

static void sel_map(float u, float v, float *X, float *Y)
{
    if (sel_meshed) sel_meshmap(&u, &v);
    float w = sel_m[6] * u + sel_m[7] * v + 1.0f;
    if (fabsf(w) < 1e-6f) w = 1e-6f;
    *X = (sel_m[0] * u + sel_m[1] * v + sel_m[2]) / w;
    *Y = (sel_m[3] * u + sel_m[4] * v + sel_m[5]) / w;
}

/* move the selected strokes to where the box is now (always worked out from how they were) */
static void sel_apply_points(void)
{
    float qw = sel_q[2] - sel_q[0], qh = sel_q[3] - sel_q[1];
    sel_map_setup();
    /* line widths follow the change in size, measured in the middle of the box */
    float ax, ay, bx, by, cx, cy;
    sel_map(0.5f, 0.5f, &ax, &ay);
    sel_map(0.51f, 0.5f, &bx, &by);
    sel_map(0.5f, 0.51f, &cx, &cy);
    float area = fabsf((bx - ax) * (cy - ay) - (by - ay) * (cx - ax)) / (0.01f * 0.01f);
    float k = sqrtf(area / (qw * qh));
    if (!(k > 0.01f)) k = 0.01f;
    if (k > 100.0f) k = 100.0f;
    for (int i = 0; i < nsel; i++) {
        Stroke *s = &strokes[sel_snap[i].idx];
        for (int j = 0; j < s->n; j++) {
            Pt o = sel_snap[i].pts[j];
            sel_map((o.x - sel_q[0]) / qw, (o.y - sel_q[1]) / qh, &s->pts[j].x, &s->pts[j].y);
        }
        for (int c = 0; c + 2 <= s->clip_len && s->clip_len == sel_snap[i].clip_len;) { /* its cut-outs go along */
            int n = (int)s->clip[c + 1];
            const float *o = sel_snap[i].clip + c + 2;
            for (int v = 0; v < n; v++)
                sel_map((o[2 * v] - sel_q[0]) / qw, (o[2 * v + 1] - sel_q[1]) / qh, &s->clip[c + 2 + 2 * v], &s->clip[c + 3 + 2 * v]);
            c += 2 + 2 * n;
        }
        if (s->fill && s->grad) { /* the two ends of its blend go along */
            const float *o = sel_snap[i].g;
            sel_map((o[0] - sel_q[0]) / qw, (o[1] - sel_q[1]) / qh, &s->gx0, &s->gy0);
            sel_map((o[2] - sel_q[0]) / qw, (o[3] - sel_q[1]) / qh, &s->gx1, &s->gy1);
        }
        s->width = sel_snap[i].width * k;
        s->erase_r = sel_snap[i].erase_r * k;
        stroke_rebbox(s);
    }
    sel_changed = 1;
}

static void gone_clear(void);
static int whole_hit(const Stroke *s, float x, float y, float r);
/* the lasso as it cuts: its points with the needless ones left out (x, y pairs in mm) */
static float *cut_xy;
static int cut_n;

static void cut_keep(const Pt *p, int a, int b, float eps, char *keep)
{
    float far = 0;
    int at = -1;
    float dx = p[b].x - p[a].x, dy = p[b].y - p[a].y, len = sqrtf(dx * dx + dy * dy);
    for (int i = a + 1; i < b; i++) {
        float d = len > 1e-9f ? fabsf((p[i].x - p[a].x) * dy - (p[i].y - p[a].y) * dx) / len
                              : hypotf(p[i].x - p[a].x, p[i].y - p[a].y);
        if (d > far) { far = d; at = i; }
    }
    if (at < 0 || far <= eps) return;
    keep[at] = 1;
    cut_keep(p, a, at, eps, keep);
    cut_keep(p, at, b, eps, keep);
}

static int cut_shape(void)
{
    char *keep = calloc((size_t)lasso_n, 1);
    free(cut_xy);
    cut_xy = malloc((size_t)lasso_n * 2 * sizeof(float));
    cut_n = 0;
    if (!keep || !cut_xy) { free(keep); return 0; }
    keep[0] = keep[lasso_n - 1] = 1;
    cut_keep(lasso_pts, 0, lasso_n - 1, 0.35f / zoom, keep); /* a third of a pixel as it is seen now */
    for (int i = 0; i < lasso_n; i++)
        if (keep[i]) { cut_xy[2 * cut_n] = lasso_pts[i].x; cut_xy[2 * cut_n + 1] = lasso_pts[i].y; cut_n++; }
    free(keep);
    return cut_n >= 3;
}

static int cut_inside(float x, float y)
{
    int in = 0;
    for (int a = 0, b = cut_n - 1; a < cut_n; b = a++)
        if ((cut_xy[2 * a + 1] > y) != (cut_xy[2 * b + 1] > y) &&
            x < (cut_xy[2 * b] - cut_xy[2 * a]) * (y - cut_xy[2 * a + 1]) / (cut_xy[2 * b + 1] - cut_xy[2 * a + 1]) + cut_xy[2 * a]) in = !in;
    return in;
}

/* how far two straight pieces are from each other at their nearest */
static float seg_seg(float ax, float ay, float bx, float by, float cx, float cy, float dx, float dy)
{
    float d1 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax), d2 = (bx - ax) * (dy - ay) - (by - ay) * (dx - ax);
    float d3 = (dx - cx) * (ay - cy) - (dy - cy) * (ax - cx), d4 = (dx - cx) * (by - cy) - (dy - cy) * (bx - cx);
    if (((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0))) return 0; /* they cross */
    float best = 1e18f;
    const float e[4][6] = { { ax, ay, cx, cy, dx, dy }, { bx, by, cx, cy, dx, dy }, { cx, cy, ax, ay, bx, by }, { dx, dy, ax, ay, bx, by } };
    for (int i = 0; i < 4; i++) { /* each end against the other piece */
        float px = e[i][0], py = e[i][1], ux = e[i][4] - e[i][2], uy = e[i][5] - e[i][3];
        float l2 = ux * ux + uy * uy, t = l2 > 0 ? ((px - e[i][2]) * ux + (py - e[i][3]) * uy) / l2 : 0;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        float qx = e[i][2] + t * ux - px, qy = e[i][3] + t * uy - py, d = qx * qx + qy * qy;
        if (d < best) best = d;
    }
    return sqrtf(best);
}

/* where a stroke lies to the lasso: 0 outside, 1 inside, 2 it is cut by it */
static int cut_class(const Stroke *s, float lx0, float ly0, float lx1, float ly1)
{
    float R = s->fill ? 0 : stroke_radius_mm(s, 1.0f);
    int in = 0, out = 0;
    for (int k = 0; k < s->n; k++) {
        if (cut_inside(s->pts[k].x, s->pts[k].y)) in = 1; else out = 1;
        if (in && out) return 2;
    }
    int last = s->fill ? s->n : s->n - 1; /* a filled shape is closed */
    if (s->n == 1) last = 1;
    for (int k = 0; k < last; k++) {
        Pt a = s->pts[k], b = s->pts[(k + 1) % s->n];
        if ((a.x < b.x ? a.x : b.x) - R > lx1 || (a.x > b.x ? a.x : b.x) + R < lx0 ||
            (a.y < b.y ? a.y : b.y) - R > ly1 || (a.y > b.y ? a.y : b.y) + R < ly0) continue;
        for (int i = 0, j = cut_n - 1; i < cut_n; j = i++)
            if (seg_seg(a.x, a.y, b.x, b.y, cut_xy[2 * i], cut_xy[2 * i + 1], cut_xy[2 * j], cut_xy[2 * j + 1]) <= R) return 2;
    }
    if (in) return 1;
    if (s->fill && s->n >= 3) { /* the lasso may lie wholly within the shape */
        Stroke probe = *s;
        probe.clip_len = 0;
        if (whole_hit(&probe, cut_xy[0], cut_xy[1], 0)) return 2;
    }
    return 0;
}

/* one more cut-out for a stroke: the lasso, showing inside it or outside it; returns 0 if memory ran out */
static int cut_add(Stroke *s, int outside)
{
    int add = 2 + 2 * cut_n;
    float *c = realloc(s->clip, (size_t)(s->clip_len + add) * sizeof(float));
    if (!c) return 0;
    s->clip = c;
    c += s->clip_len;
    c[0] = (float)outside;
    c[1] = (float)cut_n;
    memcpy(c + 2, cut_xy, (size_t)cut_n * 2 * sizeof(float));
    s->clip_len += add;
    return 1;
}

/* take the cuts of a selection back: the pieces inside the lasso go, the strokes they were cut from are whole again */
static void cut_revert(Snap *a, int n)
{
    for (int i = n - 1; i >= 0; i--) { /* from the back, so that the places before stay right */
        if (!a[i].made || a[i].idx < 1 || a[i].idx >= nstrokes) continue;
        Stroke *piece = &strokes[a[i].idx], *from = piece - 1;
        int add = 0; /* the cut-out added last is the lasso's: how long is it */
        for (int c = 0; c + 2 <= from->clip_len;) { int m = 2 + 2 * (int)from->clip[c + 1]; if (c + m == from->clip_len) add = m; c += m; }
        from->clip_len -= add;
        if (from->clip_len <= 0) { free(from->clip); from->clip = NULL; from->clip_len = 0; }
        free(piece->pts);
        free(piece->clip);
        memmove(piece, piece + 1, (size_t)(nstrokes - 1 - a[i].idx) * sizeof(Stroke));
        nstrokes--;
    }
}

/* the outline is closed: what lies inside it is selected, and strokes that the outline crosses are cut along it */
static void select_finish(void)
{
    float lx0 = 1e9f, ly0 = 1e9f, lx1 = -1e9f, ly1 = -1e9f;
    for (int i = 0; i < lasso_n; i++) {
        if (lasso_pts[i].x < lx0) lx0 = lasso_pts[i].x;
        if (lasso_pts[i].y < ly0) ly0 = lasso_pts[i].y;
        if (lasso_pts[i].x > lx1) lx1 = lasso_pts[i].x;
        if (lasso_pts[i].y > ly1) ly1 = lasso_pts[i].y;
    }
    if (lasso_n < 3 || !cut_shape()) { lasso_cancel(); return; }
    job_drain(); /* the list of strokes is about to change */
    Snap *sn = NULL;
    int count = 0, cap = 0, cuts = 0;
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (int i = 0; i < nstrokes; i++) {
        Stroke *s = &strokes[i];
        if (s->layer != lay_active || s->n < 1) continue;
        if (s->maxx < lx0 || s->minx > lx1 || s->maxy < ly0 || s->miny > ly1) continue;
        int cls = cut_class(s, lx0, ly0, lx1, ly1);
        if (cls == 0) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            Snap *m = realloc(sn, (size_t)cap * sizeof(Snap));
            if (!m) break;
            sn = m;
        }
        int made = 0;
        if (cls == 2) { /* in two: the stroke keeps what is outside, a copy right after it gets what is inside */
            Stroke piece = *s;
            piece.pts = malloc((size_t)s->n * sizeof(Pt));
            piece.clip = s->clip_len ? malloc((size_t)s->clip_len * sizeof(float)) : NULL;
            if (!piece.pts || (s->clip_len && !piece.clip)) { free(piece.pts); free(piece.clip); break; }
            memcpy(piece.pts, s->pts, (size_t)s->n * sizeof(Pt));
            if (s->clip_len) memcpy(piece.clip, s->clip, (size_t)s->clip_len * sizeof(float));
            piece.cap = s->n;
            piece.file_off = -1;
            if (!cut_add(&piece, 0)) { free(piece.pts); free(piece.clip); break; }
            if (!cut_add(s, 1)) { free(piece.pts); free(piece.clip); break; }
            stroke_begin(); /* room for one more; the list may have moved */
            memmove(&strokes[i + 2], &strokes[i + 1], (size_t)(nstrokes - 2 - i) * sizeof(Stroke));
            strokes[i + 1] = piece;
            i++;
            s = &strokes[i];
            made = 1;
            cuts++;
        }
        Snap *q = &sn[count];
        memset(q, 0, sizeof(*q));
        q->pts = malloc((size_t)s->n * sizeof(Pt));
        q->clip = s->clip_len ? malloc((size_t)s->clip_len * sizeof(float)) : NULL;
        if (!q->pts || (s->clip_len && !q->clip)) { free(q->pts); free(q->clip); break; } /* out of memory: left as it is */
        memcpy(q->pts, s->pts, (size_t)s->n * sizeof(Pt));
        if (s->clip_len) memcpy(q->clip, s->clip, (size_t)s->clip_len * sizeof(float));
        q->idx = i; q->n = s->n; q->width = s->width; q->erase_r = s->erase_r; q->clip_len = s->clip_len; q->made = made;
        q->g[0] = s->gx0; q->g[1] = s->gy0; q->g[2] = s->gx1; q->g[3] = s->gy1;
        count++;
        /* the box: all of a stroke that lies inside, and of a cut one only what the lasso can hold */
        float x0 = s->minx, y0 = s->miny, x1 = s->maxx, y1 = s->maxy;
        if (made) {
            if (x0 < lx0) x0 = lx0;
            if (y0 < ly0) y0 = ly0;
            if (x1 > lx1) x1 = lx1;
            if (y1 > ly1) y1 = ly1;
        }
        if (x0 < bx0) bx0 = x0;
        if (y0 < by0) by0 = y0;
        if (x1 > bx1) bx1 = x1;
        if (y1 > by1) by1 = y1;
    }
    lasso_cancel();
    if (cuts) { redo_clear(); gone_clear(); rerender_pending = 1; } /* the places kept for undo and redo are no longer right */
    if (count == 0) { free(sn); return; }
    if (bx1 - bx0 < 1.0f) { bx0 -= 0.5f; bx1 += 0.5f; } /* a box needs some size to be grabbed and scaled */
    if (by1 - by0 < 1.0f) { by0 -= 0.5f; by1 += 0.5f; }
    sel_snap = sn;
    nsel = count;
    sel_q[0] = bx0; sel_q[1] = by0; sel_q[2] = bx1; sel_q[3] = by1;
    sel_p[0][0] = bx0; sel_p[0][1] = by0; sel_p[1][0] = bx1; sel_p[1][1] = by0;
    sel_p[2][0] = bx1; sel_p[2][1] = by1; sel_p[3][0] = bx0; sel_p[3][1] = by1;
    sel_active = 1;
    sel_distort = 0;
    sel_mesh_reset();
    sel_grab = -1;
    sel_dirty = sel_changed = 0;
    printf("selected %d strokes, %d of them cut\n", count, cuts);
    fflush(stdout);
}

/* A: keep the transform */
static void sel_commit(void)
{
    if (!sel_active) return;
    if (sel_dirty) { sel_apply_points(); sel_dirty = 0; }
    sel_active = 0;
    xf_undo_clear();
    if (sel_changed) {
        page_resave();
        xf_undo = sel_snap; /* kept so that undo can put it back once */
        nxf_undo = nsel;
        rerender_pending = 1;
    } else {
        cut_revert(sel_snap, nsel); /* nothing was moved: no need to leave the strokes in pieces */
        snaps_free(sel_snap, nsel);
        rerender_pending = 1;
    }
    sel_snap = NULL;
    nsel = 0;
    need_present = 1;
}

/* B: put everything back */
static void sel_cancel(void)
{
    if (!sel_active) return;
    snaps_restore(sel_snap, nsel);
    cut_revert(sel_snap, nsel);
    snaps_free(sel_snap, nsel);
    sel_snap = NULL;
    nsel = 0;
    sel_active = 0;
    sel_dirty = 0;
    rerender_pending = 1;
    need_present = 1;
}

/* undo of the last applied transform; returns 1 if there was one */
static int xf_undo_do(void)
{
    if (!xf_undo) return 0;
    snaps_restore(xf_undo, nxf_undo);
    cut_revert(xf_undo, nxf_undo); /* and what was cut for it is whole again */
    xf_undo_clear();
    page_resave();
    rerender_pending = 1;
    return 1;
}

/* where the handles are on screen */
static void sel_screen(float c[4][2], float knob[2])
{
    float mx = 0, my = 0;
    for (int i = 0; i < 4; i++) {
        c[i][0] = ps_x(sel_p[i][0], sel_p[i][1]);
        c[i][1] = ps_y(sel_p[i][0], sel_p[i][1]);
        mx += c[i][0] * 0.25f;
        my += c[i][1] * 0.25f;
    }
    float tx = (c[0][0] + c[1][0]) * 0.5f, ty = (c[0][1] + c[1][1]) * 0.5f; /* middle of the top edge */
    float dx = tx - mx, dy = ty - my, len = sqrtf(dx * dx + dy * dy);
    if (len < 1e-3f) { dx = 0; dy = -1; len = 1; }
    knob[0] = tx + dx / len * SEL_KNOB_PX;
    knob[1] = ty + dy / len * SEL_KNOB_PX;
}

/* the box mirrored in itself: left and right change places, or top and bottom */
static void sel_flip(int vertical)
{
    for (int k = 0; k < 2; k++) {
        int a = vertical ? k : k * 3, b = vertical ? 3 - k : (k ? 2 : 1);
        for (int e = 0; e < 2; e++) { float t = sel_p[a][e]; sel_p[a][e] = sel_p[b][e]; sel_p[b][e] = t; }
    }
    sel_grab = -1;
    sel_dirty = 1;
    need_present = 1;
}

/* the next way of working on the box */
static void sel_mode_next(void)
{
    sel_distort = (sel_distort + 1) % 3;
    sel_grab = -1;
    need_present = 1;
}

/* buttons along the bottom of the picture while a selection is worked on, for the pen: 0 the way of working, 1 and 2
   the flips, 3 apply, 4 cancel. Where the screen is too narrow for them they are drawn smaller (see hint_in) */
#define SEL_BUTTONS 5
static SDL_Rect sel_brect(int k)
{
    float f = W >= 770 ? 1.0f : W / 770.0f;
    SDL_Rect q = { (int)((W / f * 0.5f - 330 + k * 133) * f), (int)((H / f - 58) * f), (int)(128 * f), (int)(44 * f) };
    return q;
}

static int sel_hit(float x, float y)
{
    float c[4][2], knob[2];
    sel_screen(c, knob);
    float r2 = SEL_HIT_PX * SEL_HIT_PX;
    if (sel_distort == 2) { /* the mesh: its dots */
        sel_map_setup();
        for (int i = 0; i < 16; i++) {
            float px, py, sx, sy;
            sel_map((i % 4) / 3.0f, (i / 4) / 3.0f, &px, &py);
            sx = ps_x(px, py); sy = ps_y(px, py);
            if ((sx - x) * (sx - x) + (sy - y) * (sy - y) < r2) return 100 + i;
        }
    }
    for (int i = 0; i < 4 && sel_distort != 2; i++)
        if ((c[i][0] - x) * (c[i][0] - x) + (c[i][1] - y) * (c[i][1] - y) < r2) return i;
    if (!sel_distort) {
        if ((knob[0] - x) * (knob[0] - x) + (knob[1] - y) * (knob[1] - y) < r2) return 8;
        for (int i = 0; i < 4; i++) {
            float ex = (c[i][0] + c[(i + 1) % 4][0]) * 0.5f, ey = (c[i][1] + c[(i + 1) % 4][1]) * 0.5f;
            if ((ex - x) * (ex - x) + (ey - y) * (ey - y) < r2) return 4 + i;
        }
    }
    int in = 0; /* inside the box: move */
    for (int i = 0, j = 3; i < 4; j = i++)
        if ((c[i][1] > y) != (c[j][1] > y) && x < (c[j][0] - c[i][0]) * (y - c[i][1]) / (c[j][1] - c[i][1]) + c[i][0]) in = !in;
    return in ? 9 : -2;
}

/* split w into parts along u and v */
static void sel_split(const float u[2], const float v[2], float wx, float wy, float *a, float *b)
{
    float det = u[0] * v[1] - u[1] * v[0];
    if (fabsf(det) < 1e-9f) { *a = 0; *b = 0; return; }
    *a = (wx * v[1] - wy * v[0]) / det;
    *b = (u[0] * wy - u[1] * wx) / det;
}

static float sel_ratio(float now, float then)
{
    if (fabsf(then) < 1e-4f) return 1.0f;
    float r = now / then;
    if (fabsf(r) < 0.02f) r = r < 0 ? -0.02f : 0.02f; /* never squashed to nothing */
    return r;
}

/* the pen while a selection is active */
static void sel_pen(void)
{
    float px = sp_x(pen.sx, pen.sy), py = sp_y(pen.sx, pen.sy);
    if (!pen.touching) { sel_grab = -1; return; }
    if (sel_grab == -1) { /* the pen was just put down: what did it take hold of? */
        for (int k = 0; k < SEL_BUTTONS; k++) { /* one of the buttons along the bottom */
            SDL_Rect q = sel_brect(k);
            if (pen.sx < q.x || pen.sx >= q.x + q.w || pen.sy < q.y - 4 || pen.sy >= q.y + q.h + 4) continue;
            if (k == 0) sel_mode_next();
            else if (k < 3) sel_flip(k == 2);
            else { /* the selection is over: this tap must not draw */
                if (k == 3) sel_commit(); else sel_cancel();
                pen_block = 1;
                need_present = 1;
                return;
            }
            sel_grab = -2; /* nothing more until the pen is lifted */
            return;
        }
        sel_grab = sel_hit(pen.sx, pen.sy);
        memcpy(sel_p0, sel_p, sizeof(sel_p));
        memcpy(sel_mesh0, sel_mesh, sizeof(sel_mesh));
        sel_pen0[0] = px;
        sel_pen0[1] = py;
        return;
    }
    if (sel_grab == -2) return;
    float dx = px - sel_pen0[0], dy = py - sel_pen0[1];
    if (sel_grab >= 100) { /* a dot of the mesh goes with the pen, counted in the box's own measure */
        float u0, v0, u1, v1;
        int i = sel_grab - 100;
        sel_map_setup();
        sel_unquad(sel_pen0[0], sel_pen0[1], &u0, &v0);
        sel_unquad(px, py, &u1, &v1);
        sel_mesh[i][0] = sel_mesh0[i][0] + u1 - u0;
        sel_mesh[i][1] = sel_mesh0[i][1] + v1 - v0;
        sel_meshed = 1;
    } else if (sel_grab == 9) {
        for (int i = 0; i < 4; i++) { sel_p[i][0] = sel_p0[i][0] + dx; sel_p[i][1] = sel_p0[i][1] + dy; }
    } else if (sel_grab == 8) {
        float cx = 0, cy = 0;
        for (int i = 0; i < 4; i++) { cx += sel_p0[i][0] * 0.25f; cy += sel_p0[i][1] * 0.25f; }
        float ang = atan2f(py - cy, px - cx) - atan2f(sel_pen0[1] - cy, sel_pen0[0] - cx);
        float co = cosf(ang), si = sinf(ang);
        for (int i = 0; i < 4; i++) {
            float rx = sel_p0[i][0] - cx, ry = sel_p0[i][1] - cy;
            sel_p[i][0] = cx + rx * co - ry * si;
            sel_p[i][1] = cy + rx * si + ry * co;
        }
    } else if (sel_grab < 4 && sel_distort) {
        sel_p[sel_grab][0] = sel_p0[sel_grab][0] + dx;
        sel_p[sel_grab][1] = sel_p0[sel_grab][1] + dy;
    } else {
        /* scale: along the box's own two directions, away from the opposite corner or edge */
        float u[2] = { sel_p0[1][0] - sel_p0[0][0], sel_p0[1][1] - sel_p0[0][1] };
        float v[2] = { sel_p0[3][0] - sel_p0[0][0], sel_p0[3][1] - sel_p0[0][1] };
        float ax, ay, gx, gy, su = 1, sv = 1, a0, b0, a1, b1;
        if (sel_grab < 4) {
            int o = (sel_grab + 2) % 4;
            ax = sel_p0[o][0]; ay = sel_p0[o][1];
            gx = sel_p0[sel_grab][0]; gy = sel_p0[sel_grab][1];
        } else {
            int e = sel_grab - 4, o = (e + 2) % 4;
            ax = (sel_p0[o][0] + sel_p0[(o + 1) % 4][0]) * 0.5f; ay = (sel_p0[o][1] + sel_p0[(o + 1) % 4][1]) * 0.5f;
            gx = (sel_p0[e][0] + sel_p0[(e + 1) % 4][0]) * 0.5f; gy = (sel_p0[e][1] + sel_p0[(e + 1) % 4][1]) * 0.5f;
        }
        sel_split(u, v, gx - ax, gy - ay, &a0, &b0);
        sel_split(u, v, gx + dx - ax, gy + dy - ay, &a1, &b1);
        if (sel_grab < 4) { su = sel_ratio(a1, a0); sv = sel_ratio(b1, b0); }
        else if ((sel_grab - 4) % 2 == 0) sv = sel_ratio(b1, b0); /* top or bottom edge: height only */
        else su = sel_ratio(a1, a0);                              /* left or right edge: width only */
        for (int i = 0; i < 4; i++) {
            float a, b;
            sel_split(u, v, sel_p0[i][0] - ax, sel_p0[i][1] - ay, &a, &b);
            sel_p[i][0] = ax + su * a * u[0] + sv * b * v[0];
            sel_p[i][1] = ay + su * a * u[1] + sv * b * v[1];
        }
    }
    sel_dirty = 1;
    need_present = 1;
}

/*
 * The eraser's second way of working: instead of rubbing, it takes away
 * every line or filled shape it touches, whole. They leave the list of
 * strokes, so nothing of them stays under later ink. Only the ink of the
 * layer being drawn on is taken, not eraser lines.
 *
 * What one press of the pen took away is kept as one step, with the place
 * each stroke had in the list, so that undo can put it all back. A step
 * remembers how many strokes there were after it: undo knows by that number
 * whether the step was the last thing done.
 */
typedef struct { int idx; Stroke s; } Gone;
typedef struct { Gone *g; int n, cap, after; } GoneStep;
#define GONE_STEPS 64
static GoneStep gone[GONE_STEPS];
static int ngone, gone_open;

static void gone_free(GoneStep *st)
{
    for (int i = 0; i < st->n; i++) { free(st->g[i].s.pts); free(st->g[i].s.clip); }
    free(st->g);
    memset(st, 0, sizeof(*st));
}

static void gone_clear(void)
{
    for (int i = 0; i < ngone; i++) gone_free(&gone[i]);
    ngone = 0;
    gone_open = 0;
}

/* does a circle (mm) touch this stroke's ink? */
static int whole_hit(const Stroke *s, float x, float y, float r)
{
    if (x + r < s->minx || x - r > s->maxx || y + r < s->miny || y - r > s->maxy) return 0;
    if (s->clip_len && !clip_has(s, x, y)) return 0; /* cut away here */
    if (s->fill) { /* a filled shape: inside its outline (any number of times round), or on its edge */
        int wind = 0;
        for (int i = 0, j = s->n - 1; i < s->n; j = i++) {
            const Pt *a = &s->pts[j], *b = &s->pts[i];
            float cross = (b->x - a->x) * (y - a->y) - (x - a->x) * (b->y - a->y);
            if (a->y <= y) { if (b->y > y && cross > 0) wind++; }
            else if (b->y <= y && cross < 0) wind--;
        }
        if (wind) return 1;
    }
    for (int i = 0; i < s->n; i++) {
        const Pt *a = &s->pts[i ? i - 1 : (s->fill ? s->n - 1 : 0)], *b = &s->pts[i];
        float dx = b->x - a->x, dy = b->y - a->y, l2 = dx * dx + dy * dy;
        float u = l2 > 1e-9f ? ((x - a->x) * dx + (y - a->y) * dy) / l2 : 0;
        u = u < 0 ? 0 : u > 1 ? 1 : u;
        float ex = x - (a->x + u * dx), ey = y - (a->y + u * dy);
        float reach = r + (s->fill ? 0 : stroke_radius_mm(s, a->p + u * (b->p - a->p)));
        if (ex * ex + ey * ey < reach * reach) return 1;
    }
    return 0;
}

/* the eraser is at this place of the page: whatever ink of the layer it touches goes */
static void whole_at(float x, float y)
{
    float r = ERASE_R_MM;
    for (int i = nstrokes - 1; i >= 0; i--) {
        Stroke *s = &strokes[i];
        if (s->layer != lay_active || s->erase_r > 0 || s->n <= 0 || !whole_hit(s, x, y, r)) continue;
        job_drain(); /* the picture being made in the background reads the list: it must be done first */
        s = &strokes[i];
        if (!gone_open) {
            redo_clear();
            if (ngone == GONE_STEPS) { /* the oldest step can no longer be undone */
                gone_free(&gone[0]);
                memmove(gone, gone + 1, (GONE_STEPS - 1) * sizeof(GoneStep));
                ngone--;
            }
            memset(&gone[ngone++], 0, sizeof(GoneStep));
            gone_open = 1;
        }
        GoneStep *st = &gone[ngone - 1];
        if (st->n == st->cap) {
            st->cap = st->cap ? st->cap * 2 : 16;
            st->g = realloc(st->g, (size_t)st->cap * sizeof(Gone));
            if (!st->g) { fprintf(stderr, "out of memory\n"); exit(1); }
        }
        st->g[st->n].idx = i;
        st->g[st->n++].s = *s; /* its points go along */
        memmove(s, s + 1, (size_t)(nstrokes - 1 - i) * sizeof(Stroke)); /* the others keep their order */
        nstrokes--;
        rerender_pending = 1;
        need_present = 1;
    }
}

/* the pen was lifted (or something else begins): the page file is written without what was taken */
static void whole_end(void)
{
    if (!gone_open) return;
    gone_open = 0;
    gone[ngone - 1].after = nstrokes;
    printf("eraser: %d strokes taken away\n", gone[ngone - 1].n);
    job_drain();
    page_resave();
}

/* all the ink of a layer goes, as one step that undo brings back */
static void layer_clear(int id)
{
    stroke_finish();
    sel_commit();
    lasso_cancel();
    whole_end();
    for (int i = nstrokes - 1; i >= 0; i--) {
        Stroke *s = &strokes[i];
        if (s->layer != id) continue; /* what the eraser rubbed out of it goes along */
        job_drain();
        s = &strokes[i];
        if (!gone_open) {
            redo_clear();
            if (ngone == GONE_STEPS) {
                gone_free(&gone[0]);
                memmove(gone, gone + 1, (GONE_STEPS - 1) * sizeof(GoneStep));
                ngone--;
            }
            memset(&gone[ngone++], 0, sizeof(GoneStep));
            gone_open = 1;
        }
        GoneStep *st = &gone[ngone - 1];
        if (st->n == st->cap) {
            st->cap = st->cap ? st->cap * 2 : 16;
            st->g = realloc(st->g, (size_t)st->cap * sizeof(Gone));
            if (!st->g) { fprintf(stderr, "out of memory\n"); exit(1); }
        }
        st->g[st->n].idx = i;
        st->g[st->n++].s = *s;
        memmove(s, s + 1, (size_t)(nstrokes - 1 - i) * sizeof(Stroke));
        nstrokes--;
        rerender_pending = 1;
        need_present = 1;
    }
    whole_end();
}

/* undo: if taking lines away was the last thing done, they come back where they were. Returns 0 if it was not */
static int whole_undo(void)
{
    if (!ngone || gone[ngone - 1].after != nstrokes) return 0;
    GoneStep *st = &gone[ngone - 1];
    job_drain();
    for (int k = st->n - 1; k >= 0; k--) { /* the last one taken goes back first, so every place is right again */
        int idx = st->g[k].idx;
        stroke_begin(); /* room for one more at the end */
        memmove(&strokes[idx + 1], &strokes[idx], (size_t)(nstrokes - 1 - idx) * sizeof(Stroke));
        strokes[idx] = st->g[k].s;
    }
    st->n = 0; /* the points belong to the list again */
    gone_free(st);
    ngone--;
    page_resave();
    rerender_pending = 1;
    need_present = 1;
    return 1;
}

/* choose what the pen does: 0 pen, 1 eraser, 2 lasso fill, 3 select */
static void tool_set(int t)
{
    stroke_finish();
    sel_commit();
    lasso_cancel();
    tool_erase = (t == 1);
    tool_lasso = (t == 2);
    tool_select = (t == 3);
    if (pen.touching) pen_block = 1; /* a pen that is down must be lifted before it does the other thing */
}

static void lasso_toggle(void) { tool_set(tool_lasso ? 0 : 2); }
static void select_toggle(void) { tool_set(tool_select ? 0 : 3); }
static void tool_toggle(void) { tool_set(tool_erase ? 0 : 1); }

enum { MODE_LIBRARY, MODE_BOOK, MODE_DRAW, MODE_TITLE, MODE_LINK, MODE_READ };
static int mode = MODE_LIBRARY;

static void kb_tap(float x, float y);
static void list_tap(float x, float y);
static int help_open; /* the window that explains what is in use (see help_draw) */
static int gp_open;   /* the window that lists the pictures on Google Drive (see gp_draw) */
static void gp_pen(void);
static void gp_button(int b);
static void read_pen(void);
static int help_pen(void);
static int help_stick(float dt);
static void help_close(void);
static float ui_k = 1;
static void ui_units(int on);
static int ui_dirty = 1;

/*
 * A wide brush does not start as a hairline: the wider the pen, the larger
 * the share of its full width it has at the lightest touch. Pens up to 1 mm
 * go from 15 % to 100 % as before; 2 mm starts at 25 %, 5 mm at 35 %, 10 mm
 * at 45 %, 20 mm at 50 %. The pressure kept with each point is raised to
 * that floor, so lines drawn earlier stay as they are.
 */
static float pen_floor(float width, float p)
{
    float share = width <= 1.0f ? PRESSURE_MIN : width <= 2.0f ? 0.25f : width <= 5.0f ? 0.35f : width <= 10.0f ? 0.45f : 0.50f;
    float m = (share - PRESSURE_MIN) / (1.0f - PRESSURE_MIN);
    return m + (1.0f - m) * p;
}

/*
 * The straight line: a pen that is held still at the end of a stroke turns
 * what was drawn into a straight line from where the stroke began to where
 * the pen is. As long as the pen stays down, the end follows it.
 */
#define LINE_HOLD_MS 600   /* how long the pen must rest */
#define LINE_HOLD_PX 6.0f  /* how far it may wander while it rests */
static int line_mode;      /* the stroke being drawn has become a straight line (1), or a curve whose middle the pen moves (2) */
static float line_pm;      /* how heavy the stroke was in its middle */
static Pt line_a, line_b;  /* the curve: where it begins and ends ... */
static float line_gx, line_gy, line_mx, line_my; /* ... where the pen took its middle (page), and where the middle is */
static float line_ax, line_ay; /* where the pen came to rest (screen) */
static Uint32 line_t;      /* since when it rests there */

/* the stroke being drawn is taken out of the picture again */
static void live_erase(void)
{
    if (!cur) return;
    uint32_t *layer = layers[cur->layer];
    live_mod_reset();
    if (!layer || !base_valid || base_layer != cur->layer) { live_reset(); rerender_pending = 1; return; }
    for (int y = cc_y0; y < cc_y1; y++) {
        size_t o = (size_t)y * CW;
        for (int x = cc_x0; x < cc_x1; x++) {
            if (!cur_cov[o + x]) continue;
            cur_cov[o + x] = 0;
            layer[o + x] = layer_base[o + x];
            canvas[o + x] = page_px(o + x, x, y);
        }
    }
    if (cc_x1 > cc_x0 && cc_y1 > cc_y0) dirty_add(cc_x0, cc_y0, cc_x1, cc_y1);
    cc_x0 = CW; cc_y0 = CH; cc_x1 = 0; cc_y1 = 0;
}

/* the straight line ends at this place of the page */
static void line_to(float x, float y)
{
    if (!cur || cur->n < 2) return;
    live_erase();
    cur->n = 2;
    cur->pts[1].x = x;
    cur->pts[1].y = y;
    cur->minx = cur->miny = 1e9f;
    cur->maxx = cur->maxy = -1e9f;
    stroke_grow_bbox(cur, cur->pts[0]);
    stroke_grow_bbox(cur, cur->pts[1]);
    draw_segment(cur->pts[0], cur->pts[1], cur);
    need_present = 1;
}

/* the stroke being drawn becomes a straight line: as heavy all along as the stroke was on average */
static void line_begin(float x, float y)
{
    if (!cur || cur->n < 2 || line_mode) return;
    /* it starts as heavy as the stroke began and ends as heavy as it ended: each the average of a tenth of its length */
    float len = 0, at = 0, p0 = 0, w0 = 0, p1 = 0, w1 = 0;
    int n = cur->n;
    for (int i = 1; i < n; i++) len += hypotf(cur->pts[i].x - cur->pts[i - 1].x, cur->pts[i].y - cur->pts[i - 1].y);
    float pm = 0, wm = 0;
    for (int i = 0; i < n; i++) {
        float step = i ? hypotf(cur->pts[i].x - cur->pts[i - 1].x, cur->pts[i].y - cur->pts[i - 1].y) : 0;
        at += step;
        if (at >= len * 0.45f && at <= len * 0.55f) { pm += cur->pts[i].p * (step + 1e-4f); wm += step + 1e-4f; }
        if (at <= len * 0.1f) { p0 += cur->pts[i].p * (step + 1e-4f); w0 += step + 1e-4f; }
        if (at >= len * 0.9f) { p1 += cur->pts[i].p * (step + 1e-4f); w1 += step + 1e-4f; }
    }
    line_mode = 1;
    cur->pts[0].p = w0 > 0 ? p0 / w0 : cur->pts[0].p;
    cur->pts[1].p = w1 > 0 ? p1 / w1 : cur->pts[n - 1].p;
    line_pm = wm > 0 ? pm / wm : cur->pts[n / 2].p;
    line_to(x, y);
    line_ax = pen.sx; line_ay = pen.sy; line_t = SDL_GetTicks(); /* the wait for the curve begins */
}

/* the straight line's end is where it is now: from here on the pen moves the middle, and the line bends */
static void curve_begin(float x, float y)
{
    if (!cur || cur->n != 2 || line_mode != 1) return;
    line_mode = 2;
    line_a = cur->pts[0];
    line_b = cur->pts[1];
    line_gx = x; line_gy = y;
    line_mx = (line_a.x + line_b.x) * 0.5f;
    line_my = (line_a.y + line_b.y) * 0.5f;
    need_present = 1;
}

/* the pen is at this place of the page: the middle has gone as far as the pen has since it took it */
static void curve_to(float x, float y)
{
    if (!cur || line_mode != 2) return;
    line_mx = (line_a.x + line_b.x) * 0.5f + x - line_gx;
    line_my = (line_a.y + line_b.y) * 0.5f + y - line_gy;
    /* the curve through the three: its pull point lies twice as far out as the middle */
    float cx = 2 * line_mx - (line_a.x + line_b.x) * 0.5f, cy = 2 * line_my - (line_a.y + line_b.y) * 0.5f;
    float lpx = (hypotf(line_mx - line_a.x, line_my - line_a.y) + hypotf(line_b.x - line_mx, line_b.y - line_my)) * zoom;
    int n = (int)(lpx / 5);
    n = n < 16 ? 16 : n > 160 ? 160 : n;
    live_erase();
    cur->n = 0;
    cur->minx = cur->miny = 1e9f;
    cur->maxx = cur->maxy = -1e9f;
    live_defer = 1; /* the pieces of a wide line lie many deep: they are painted in one go */
    for (int i = 0; i <= n; i++) {
        float t = (float)i / n, m = 1 - t;
        Pt pt = { m * m * line_a.x + 2 * m * t * cx + t * t * line_b.x, m * m * line_a.y + 2 * m * t * cy + t * t * line_b.y,
                  t < 0.5f ? line_a.p + (line_pm - line_a.p) * t * 2 : line_pm + (line_b.p - line_pm) * (t * 2 - 1) };
        stroke_add(cur, pt);
        draw_segment(cur->pts[i ? i - 1 : 0], pt, cur);
    }
    live_defer = 0;
    live_flush(cur);
    need_present = 1;
}

/*
 * Shapes: a stroke that comes back to where it began and is then held still becomes the clean shape it was meant to
 * be: an oval (a circle if it is nearly one) or a figure of straight sides (a rectangle if it has four corners that
 * are nearly square). As long as the pen stays down the shape grows and shrinks about its middle as the pen goes
 * away from it or towards it. line_mode is 3 then.
 */
#define SHAPE_PTS 96   /* the stroke is looked at as so many points, evenly along it */
#define SHAPE_CORNERS 12
static int shape_kind;                /* 1 an oval, 2 straight sides */
static float shape_cx, shape_cy;      /* its middle on the page */
static float shape_a, shape_b, shape_co, shape_si; /* the oval: its two half widths and how it is turned */
static float shape_px[SHAPE_CORNERS], shape_py[SHAPE_CORNERS]; /* the corners, from the middle */
static int shape_n;
static float shape_g0, shape_p;       /* how far from the middle the pen took it; how heavy its line is */

/* the straight line that lies best through the points ia+2 .. ib-2 of a closed row (a side without its two ends):
   a point on it and its way; 0 if there are too few points */
static int shape_side(const float *x, const float *y, int ia, int ib, float *px, float *py, float *dx, float *dy)
{
    int n = SHAPE_PTS, steps = (ib - ia + n) % n, cnt = 0, skip = steps >= 8 ? 2 : 1;
    float mx = 0, my = 0, sxx = 0, syy = 0, sxy = 0;
    for (int k = skip; k <= steps - skip; k++) { int i = (ia + k) % n; mx += x[i]; my += y[i]; cnt++; }
    if (cnt < 2) return 0;
    mx /= cnt; my /= cnt;
    for (int k = skip; k <= steps - skip; k++) { int i = (ia + k) % n; float u = x[i] - mx, v = y[i] - my; sxx += u * u; syy += v * v; sxy += u * v; }
    float th = 0.5f * atan2f(2 * sxy, sxx - syy);
    *px = mx; *py = my; *dx = cosf(th); *dy = sinf(th);
    return 1;
}

/* is the stroke being drawn a closed shape? If so, what it is is noted in shape_... */
static int shape_fit(void)
{
    if (!cur || cur->n < 12) return 0;
    const Pt *p = cur->pts;
    int n = cur->n;
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f, len = 0, pw = 0;
    for (int i = 0; i < n; i++) {
        if (p[i].x < minx) minx = p[i].x;
        if (p[i].y < miny) miny = p[i].y;
        if (p[i].x > maxx) maxx = p[i].x;
        if (p[i].y > maxy) maxy = p[i].y;
        if (i) { float st = hypotf(p[i].x - p[i - 1].x, p[i].y - p[i - 1].y); len += st; pw += st * (p[i].p + p[i - 1].p) * 0.5f; }
    }
    float D = hypotf(maxx - minx, maxy - miny);
    if (D * zoom < 30 || len < 2.0f * D) return 0; /* too small to tell, or it did not go round */
    /* it is closed if its end lies near its beginning: or, having gone past it, near the first part of the way */
    float gap = hypotf(p[n - 1].x - p[0].x, p[n - 1].y - p[0].y), at = 0;
    for (int i = 1; i < n && at < len * 0.2f; i++) {
        float g = hypotf(p[n - 1].x - p[i].x, p[n - 1].y - p[i].y);
        at += hypotf(p[i].x - p[i - 1].x, p[i].y - p[i - 1].y);
        if (g < gap) gap = g;
    }
    if (gap > 0.22f * D) return 0;
    /* evenly along it */
    float x[SHAPE_PTS], y[SHAPE_PTS], cx = 0, cy = 0, run = 0;
    int j = 1;
    for (int k = 0; k < SHAPE_PTS; k++) {
        float want = len * k / SHAPE_PTS, st = 0;
        while (j < n - 1 && run + (st = hypotf(p[j].x - p[j - 1].x, p[j].y - p[j - 1].y)) < want) { run += st; j++; }
        st = hypotf(p[j].x - p[j - 1].x, p[j].y - p[j - 1].y);
        float t = st > 1e-6f ? (want - run) / st : 0;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        x[k] = p[j - 1].x + (p[j].x - p[j - 1].x) * t;
        y[k] = p[j - 1].y + (p[j].y - p[j - 1].y) * t;
        cx += x[k]; cy += y[k];
    }
    cx /= SHAPE_PTS; cy /= SHAPE_PTS;
    /* as an oval: the two ways it is widest and narrowest, and how far its points lie from that oval */
    float sxx = 0, syy = 0, sxy = 0;
    for (int k = 0; k < SHAPE_PTS; k++) { float u = x[k] - cx, v = y[k] - cy; sxx += u * u; syy += v * v; sxy += u * v; }
    sxx /= SHAPE_PTS; syy /= SHAPE_PTS; sxy /= SHAPE_PTS;
    float th = 0.5f * atan2f(2 * sxy, sxx - syy), co = cosf(th), si = sinf(th);
    float l1 = sxx * co * co + 2 * sxy * co * si + syy * si * si, l2 = sxx * si * si - 2 * sxy * co * si + syy * co * co;
    float a = sqrtf(2 * (l1 > 0 ? l1 : 0)), b = sqrtf(2 * (l2 > 0 ? l2 : 0)), eo = 0;
    if (a < 1e-3f || b < 1e-3f) return 0;
    for (int k = 0; k < SHAPE_PTS; k++) {
        float u = ((x[k] - cx) * co + (y[k] - cy) * si) / a, v = (-(x[k] - cx) * si + (y[k] - cy) * co) / b, r = sqrtf(u * u + v * v) - 1;
        eo += r * r;
    }
    eo = sqrtf(eo / SHAPE_PTS);
    /* as straight sides. A corner is where the way turns sharply in a short stretch: more than it turns anywhere
       near, and much more than it turns on average (round a circle it turns evenly, everywhere a little) */
    enum { W = 3 };
    float turn[SHAPE_PTS], total = 0, ep = 0;
    int nc = 0, ci[SHAPE_PTS];
    for (int k = 0; k < SHAPE_PTS; k++) {
        int ia = (k - W + SHAPE_PTS) % SHAPE_PTS, ib = (k + W) % SHAPE_PTS;
        float ux = x[k] - x[ia], uy = y[k] - y[ia], vx = x[ib] - x[k], vy = y[ib] - y[k];
        turn[k] = fabsf(atan2f(ux * vy - uy * vx, ux * vx + uy * vy));
        total += turn[k];
    }
    float mean = total / SHAPE_PTS, least = mean * 1.7f > 0.33f ? mean * 1.7f : 0.33f; /* at least 19 degrees */
    for (int k = 0; k < SHAPE_PTS; k++) {
        int peak = turn[k] >= least;
        for (int d = 1; d <= W && peak; d++)
            if (turn[(k + d) % SHAPE_PTS] > turn[k] || turn[(k - d + SHAPE_PTS) % SHAPE_PTS] >= turn[k]) peak = 0;
        if (peak) ci[nc++] = k;
    }
    float qx[SHAPE_CORNERS], qy[SHAPE_CORNERS];
    for (int again = 1; again && nc >= 3 && nc <= SHAPE_CORNERS;) {
        again = 0;
        ep = 0;
        /* the sides as straight lines laid through their points, and the corners where two of them meet: so a corner
           that the hand rounded off is sharp, and stands where it was meant */
        float lx[SHAPE_CORNERS], ly[SHAPE_CORNERS], ldx[SHAPE_CORNERS], ldy[SHAPE_CORNERS];
        int ok[SHAPE_CORNERS];
        for (int c = 0; c < nc; c++) ok[c] = shape_side(x, y, ci[c], ci[(c + 1) % nc], &lx[c], &ly[c], &ldx[c], &ldy[c]);
        for (int c = 0; c < nc; c++) { /* corner c lies between the side before it and the side after it */
            int b4 = (c - 1 + nc) % nc;
            qx[c] = x[ci[c]]; qy[c] = y[ci[c]];
            if (!ok[b4] || !ok[c]) continue;
            float det = ldx[b4] * ldy[c] - ldy[b4] * ldx[c];
            if (fabsf(det) < 0.2f) continue; /* nearly the same way: no clear meeting */
            float t = ((lx[c] - lx[b4]) * ldy[c] - (ly[c] - ly[b4]) * ldx[c]) / det;
            float mx2 = lx[b4] + ldx[b4] * t, my2 = ly[b4] + ldy[b4] * t;
            if (hypotf(mx2 - qx[c], my2 - qy[c]) < 0.12f * D) { qx[c] = mx2; qy[c] = my2; }
        }
        if (nc > 3) { /* a corner at which the way goes on nearly straight is none (a kink of the hand, or where the stroke closed) */
            int flat = -1;
            float most = 0.93f; /* less than 22 degrees off straight */
            for (int c = 0; c < nc; c++) {
                int b4 = (c - 1 + nc) % nc, c1 = (c + 1) % nc;
                float ux = qx[c] - qx[b4], uy = qy[c] - qy[b4], vx = qx[c1] - qx[c], vy = qy[c1] - qy[c];
                float cs = (ux * vx + uy * vy) / (hypotf(ux, uy) * hypotf(vx, vy) + 1e-9f);
                if (cs > most) { most = cs; flat = c; }
            }
            if (flat >= 0) {
                for (int c = flat; c < nc - 1; c++) ci[c] = ci[c + 1];
                nc--;
                again = 1;
                continue;
            }
        }
        for (int c = 0; c < nc; c++) { /* how far the points lie from these sides */
            int ia = ci[c], ib = ci[(c + 1) % nc], steps = (ib - ia + SHAPE_PTS) % SHAPE_PTS, c1 = (c + 1) % nc;
            float dx = qx[c1] - qx[c], dy = qy[c1] - qy[c], l = hypotf(dx, dy);
            for (int k = 0; k < steps; k++) {
                int i = (ia + k) % SHAPE_PTS;
                float d = l > 1e-6f ? ((x[i] - qx[c]) * dy - (y[i] - qy[c]) * dx) / l : 0;
                ep += d * d;
            }
        }
        ep = sqrtf(ep / SHAPE_PTS) / (0.5f * (a + b));
    }
    shape_cx = cx; shape_cy = cy;
    shape_p = len > 0 ? pw / len : p[0].p;
    if (nc >= 3 && nc <= SHAPE_CORNERS && ep < 0.07f && ep < 0.75f * eo) { /* straight sides, and they fit better than an oval does */
        shape_kind = 2;
        shape_n = nc;
        for (int c = 0; c < nc; c++) { shape_px[c] = qx[c] - cx; shape_py[c] = qy[c] - cy; }
        if (nc == 4) { /* four corners, each nearly square: a rectangle, and upright if it nearly stands upright */
            int square = 1;
            float vx = 0, vy = 0;
            for (int c = 0; c < 4; c++) {
                float ex = shape_px[(c + 1) % 4] - shape_px[c], ey = shape_py[(c + 1) % 4] - shape_py[c];
                float fx = shape_px[(c + 2) % 4] - shape_px[(c + 1) % 4], fy = shape_py[(c + 2) % 4] - shape_py[(c + 1) % 4];
                float cosang = (ex * fx + ey * fy) / (hypotf(ex, ey) * hypotf(fx, fy) + 1e-9f), e4 = 4 * atan2f(ey, ex), w = hypotf(ex, ey);
                if (fabsf(cosang) > 0.42f) square = 0; /* more than 25 degrees off */
                vx += w * cosf(e4); vy += w * sinf(e4); /* the way of the sides, all four taken as one */
            }
            if (square) {
                float rt = atan2f(vy, vx) * 0.25f;
                if (fabsf(rt) < 0.12f) rt = 0; /* within 7 degrees of upright */
                float rc = cosf(rt), rs = sinf(rt), u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f, us[4], vs[4];
                for (int c = 0; c < 4; c++) { us[c] = shape_px[c] * rc + shape_py[c] * rs; vs[c] = -shape_px[c] * rs + shape_py[c] * rc; }
                /* each side lies where its two corners lie on average */
                float um = (us[0] + us[1] + us[2] + us[3]) * 0.25f, vm = (vs[0] + vs[1] + vs[2] + vs[3]) * 0.25f, lo = 0, hi = 0, lv = 0, hv = 0;
                for (int c = 0; c < 4; c++) { if (us[c] < um) lo += us[c] * 0.5f; else hi += us[c] * 0.5f; if (vs[c] < vm) lv += vs[c] * 0.5f; else hv += vs[c] * 0.5f; }
                u0 = lo; u1 = hi; v0 = lv; v1 = hv;
                if (fabsf((u1 - u0) - (v1 - v0)) < 0.08f * ((u1 - u0) + (v1 - v0)) * 0.5f) { /* nearly as wide as high: a square */
                    float h = ((u1 - u0) + (v1 - v0)) * 0.25f, mu = (u0 + u1) * 0.5f, mv = (v0 + v1) * 0.5f;
                    u0 = mu - h; u1 = mu + h; v0 = mv - h; v1 = mv + h;
                }
                float qu[4] = { u0, u1, u1, u0 }, qv[4] = { v0, v0, v1, v1 };
                for (int c = 0; c < 4; c++) { shape_px[c] = qu[c] * rc - qv[c] * rs; shape_py[c] = qu[c] * rs + qv[c] * rc; }
            }
        }
        return 1;
    }
    if (eo > 0.22f) return 0; /* neither: it stays as it was drawn */
    shape_kind = 1;
    if (fabsf(a - b) < 0.10f * (a + b) * 0.5f) { a = b = (a + b) * 0.5f; co = 1; si = 0; } /* nearly round: a circle */
    else if (fabsf(si) < 0.12f) { co = 1; si = 0; }                                       /* nearly level or upright: so it stands */
    else if (fabsf(co) < 0.12f) { co = 0; si = 1; }
    shape_a = a; shape_b = b; shape_co = co; shape_si = si;
    return 1;
}

/* the shape, as large as the pen at this place of the page asks for */
static void shape_to(float x, float y)
{
    if (!cur || line_mode != 3) return;
    float k = shape_g0 > 0.5f ? hypotf(x - shape_cx, y - shape_cy) / shape_g0 : 1;
    k = k < 0.03f ? 0.03f : k;
    live_erase();
    cur->n = 0;
    cur->minx = cur->miny = 1e9f;
    cur->maxx = cur->maxy = -1e9f;
    live_defer = 1;
    if (shape_kind == 1) {
        float a = shape_a * k, b = shape_b * k;
        int n = (int)(3.1416f * (a + b) * zoom / 5);
        n = n < 24 ? 24 : n > 240 ? 240 : n;
        for (int i = 0; i <= n; i++) {
            float t = (i % n) * 6.2831853f / n, u = a * cosf(t), v = b * sinf(t);
            Pt pt = { shape_cx + u * shape_co - v * shape_si, shape_cy + u * shape_si + v * shape_co, shape_p };
            stroke_add(cur, pt);
            draw_segment(cur->pts[i ? i - 1 : 0], pt, cur);
        }
    } else {
        for (int i = 0; i <= shape_n; i++) {
            Pt pt = { shape_cx + shape_px[i % shape_n] * k, shape_cy + shape_py[i % shape_n] * k, shape_p };
            stroke_add(cur, pt);
            draw_segment(cur->pts[i ? i - 1 : 0], pt, cur);
        }
    }
    live_defer = 0;
    live_flush(cur);
    need_present = 1;
}

/* the stroke being drawn becomes the shape it was meant to be; 0 if it is none */
static int shape_begin(float x, float y)
{
    if (!cur || line_mode || !shape_fit()) return 0;
    line_mode = 3;
    shape_g0 = hypotf(x - shape_cx, y - shape_cy);
    shape_to(x, y);
    return 1;
}

/* the pen has moved a straight line's end or a curve's middle: the line is made again once per picture, not per pen report */
static int line_due;
static float line_dx, line_dy;
static void line_follow(void)
{
    if (!line_due) return;
    line_due = 0;
    if (line_mode == 1) line_to(line_dx, line_dy);
    else if (line_mode == 2) curve_to(line_dx, line_dy);
    else if (line_mode == 3) shape_to(line_dx, line_dy);
}

/* has the pen rested long enough at the end of a stroke? Looked at with every pen report and every frame */
static void line_hold_check(void)
{
    if (!cur || line_mode >= 2 || tool_erase || cur->erase_r > 0 || cur->fill || !pen.touching || mode != MODE_DRAW) return;
    if (stroke_mod(cur)) return; /* softening and dragging is rubbing to and fro, with rests: no straight lines there */
    if (SDL_GetTicks() - line_t < LINE_HOLD_MS) return;
    if (line_mode == 1) { line_follow(); curve_begin(sp_x(pen.sx, pen.sy), sp_y(pen.sx, pen.sy)); return; } /* rested a second time */
    if (shape_begin(sp_x(pen.sx, pen.sy), sp_y(pen.sx, pen.sy))) return; /* it came back to where it began: a shape */
    float dx = pen.sx - ps_x(cur->pts[0].x, cur->pts[0].y), dy = pen.sy - ps_y(cur->pts[0].x, cur->pts[0].y);
    if (dx * dx + dy * dy < 20.0f * 20.0f) return; /* a dot that is held stays a dot */
    line_begin(sp_x(pen.sx, pen.sy), sp_y(pen.sx, pen.sy));
}

/* undo and redo are two icons in the lower corners of the picture, tapped with the pen: 0 = undo (left), 1 = redo (right) */
#define ICON_N 52
static SDL_Rect undo_rect(int k)
{
    int up = lay_type[lay_active] == OT_3D ? 60 : 0; /* a 3D helper has the camera's buttons along the bottom */
    int n = (int)(ICON_N * hud_k);
    if (bar_w) return (SDL_Rect){ -1000, -1000, 0, 0 }; /* a tablet has them on its bar */
    SDL_Rect q = { k ? W - 10 - n : 10, H - 10 - n - up, n, n };
    return q;
}
static void undo_tap(int k)
{
    if (mode != MODE_DRAW || panel_open || lpanel_open || overview) return;
    if (k == 0) {
        if (lasso_n > 0) lasso_back(); /* an outline in progress loses its last piece first */
        else undo();
    } else if (!sel_active) redo();
    need_present = 1;
}

static SDL_Renderer *ren;
static void app_view(void);
/* what is drawn from here on is a panel: on a tablet smaller, about the middle of the screen */
static int menu_vw, menu_vh; /* a tablet held upright: the panels are laid out for a screen this large (0: the real one) */
static int menu_w0, menu_h0;
static float menu_ox(void) { return (W - (menu_vw ? menu_vw : W) * menu_k) * 0.5f; }
static float menu_oy(void) { return (H - (menu_vh ? menu_vh : H) * menu_k) * 0.5f; }
static void menu_units(int on)
{
    if (!menu_vw) return;
    if (on) { menu_w0 = W; menu_h0 = H; W = menu_vw; H = menu_vh; }
    else { W = menu_w0; H = menu_h0; }
}
static void menu_in(void)
{
    if (menu_k == 1) return;
    /* the place is given in the smaller measure too */
    SDL_Rect v = { (int)(((bar_left ? bar_w : 0) + menu_ox()) / menu_k), (int)(menu_oy() / menu_k), menu_vw ? menu_vw : W, menu_vh ? menu_vh : H };
    SDL_RenderSetScale(ren, PS * menu_k, PS * menu_k);
    SDL_RenderSetViewport(ren, &v);
    menu_units(1);
}
static void menu_out(void) { if (menu_k != 1) { menu_units(0); app_view(); } }
/* handles are drawn in between these two; their places are then divided by hk */
/* draw k times the usual size, in the program's part of the screen (which is given in the measure drawn in) */
static void view_scale(float k)
{
    SDL_Rect v = { (int)lroundf((bar_left ? bar_w : 0) / k), 0, (int)(W / k) + 1, (int)(H / k) + 1 };
    SDL_RenderSetScale(ren, PS * k, PS * k);
    SDL_RenderSetViewport(ren, &v);
}
/* the line of words at the foot is drawn smaller where the screen is too narrow for it and the two icons beside it */
static int hint_w0, hint_h0;
static void hint_in(int wide)
{
    hint_w0 = 0;
    if (W >= wide + 110) return;
    float k = W / (wide + 110.0f);
    view_scale(k);
    hint_w0 = W; hint_h0 = H;
    W = (int)(W / k); H = (int)(H / k);
}
static void hint_out(void)
{
    if (!hint_w0) return;
    W = hint_w0; H = hint_h0;
    app_view();
}
static void hs_in(void) { if (hk != 1) view_scale(hk); }
static void hs_out(void) { if (hk != 1) app_view(); }

/* the pen on the colour or the layers panel; where it is, is counted in the panel's own measure */
static void pen_panels(void)
{
    static int was_down;
    if (pen.touching && !was_down) {
        if (panel_open) panel_tap(pen.sx, pen.sy);
        else lpanel_tap(pen.sx, pen.sy);
        if (pen_block) { was_down = 0; return; } /* a button was tapped: nothing more until the pen is lifted */
    } else if (panel_open && mix_down) { /* painting on the mixer's pad */
        SDL_Rect pad = mixer_rect(1);
        if (pen.touching) { mix_pen(pen.sx - pad.x, pen.sy - pad.y, pen.p > 0 ? pen.p : 0.5f, 0); need_present = 1; }
        else mix_down = 0;
    } else if (panel_open && wheel_down) { /* picking on the colour wheel */
        if (pen.touching) wheel_pen(pen.sx, pen.sy);
        else { wheel_down = 0; paper_commit(); }
    } else if (lpanel_open && lp_drag >= 0) { /* an opacity slider follows the pen until it is lifted */
        if (pen.touching) lpanel_drag(pen.sx);
        else lpanel_drag_end();
    }
    was_down = pen.touching;
}

static void fineliner_toggle(void);
static void l2_press(void);
static void layer_select(int id);

/* the next brush: those of the colour menu, then one's own, and round again */
static void brush_next(void)
{
    int ids[PANEL_BRUSHES + OWN_N], slot[PANEL_BRUSHES + OWN_N], n = 0, at = -1;
    for (int j = 0; j < PANEL_BRUSHES; j++) { ids[n] = panel_brush_id(j); slot[n++] = -1; }
    for (int j = 0; j < OWN_N; j++)
        if (own_brush[j]) { ids[n] = own_brush[j]; slot[n++] = j; }
    for (int k = 0; k < n && at < 0; k++)
        if (ids[k] == pen_brush) at = k;
    at = (at + 1) % n;
    stroke_finish();
    pen_brush = ids[at];
    if (slot[at] >= 0) { bd_slot = slot[at]; bd_del = 0; }
}

/* the pen tapped an icon at the top of the drawing: what the Brick's buttons do, one step on, round and round */
static void hud_tap(int k)
{
    if (k == HUD_LAYER) { /* the next layer up; from the top one back to the lowest */
        int z = 0;
        while (z < lay_n && lay_order[z] != lay_active) z++;
        pick_armed = 0;
        if (lay_n > 1) layer_select(lay_order[(z + 1) % lay_n]);
        return;
    }
    if (lay_type[lay_active]) return; /* an object layer: the drawing tools rest */
    if (k == HUD_TOOL) fineliner_toggle();                                 /* the tool's other way, as L2 */
    else if (k == HUD_BRUSH) brush_next();
    else if (k == HUD_SIZE) { if (tool_erase) erase_size_i = (erase_size_i + 1) % PEN_SIZES; else pen_size_i = (pen_size_i + 1) % PEN_SIZES; }
    else if (k == HUD_OPACITY) { if (!grad_opacity_step(1, 1)) pen_opacity_i = (pen_opacity_i + 1) % PEN_OPACITIES; }
    else if (k == HUD_COLOR) pick_armed = pick_armed == 1 ? 0 : 1;                   /* a second tap puts the picking away */
}

/* the colour the picture shows at a spot of the screen, into c; 0 if the spot is not on the page */
static int pick_color(float sx, float sy, uint32_t *c)
{
    float mx = sp_x(sx, sy), my = sp_y(sx, sy);
    if (mx < 0 || my < 0 || mx >= PAGE_W_MM || my >= PAGE_H_MM || !canvas) return 0;
    float dx = mx - shown.cx, dy = my - shown.cy; /* the canvas holds the picture for the view "shown" */
    int x = (int)((shown.rot != 0 ? dx * shown.co - dy * shown.si : dx) * shown.zoom + CW * 0.5f);
    int y = (int)((shown.rot != 0 ? dx * shown.si + dy * shown.co : dy) * shown.zoom + CH * 0.5f);
    if (x < 0 || y < 0 || x >= CW || y >= CH) return 0;
    *c = canvas[(size_t)y * CW + x] & 0xffffff;
    return 1;
}

/* called once per pen report */
static void pen_sample(void)
{
    static int pen_was;
    if (pen.touching) input_tick = SDL_GetTicks();
    if (gp_open) { gp_pen(); pen_was = 0; return; } /* the list of pictures takes every tap */
    if (help_pen()) { pen_was = 0; return; } /* the help window, or the question mark that opens it */
    int fresh = pen.touching && !pen_was; /* the pen was just put down */
    pen_was = pen.touching;
    if (mode == MODE_READ) { read_pen(); return; }
    if (mode != MODE_DRAW) {
        /* outside the drawing the pen taps the keys of the title keyboard, and chooses a book or a page in the lists */
        static int was_down;
        pick_armed = 0;
        int tap = pen.touching && !was_down;
        was_down = pen.touching;
        if (tap) {
            ui_units(1);
            if (mode == MODE_TITLE) kb_tap(pen.sx / ui_k, pen.sy / ui_k);
            else if (mode == MODE_LIBRARY || mode == MODE_BOOK) list_tap(pen.sx / ui_k, pen.sy / ui_k);
            ui_units(0);
        }
        return;
    }
    if (pen_block) {
        if (!pen.touching) pen_block = 0;
        stroke_finish();
        lasso_down = 0; /* an outline in progress is kept */
        return;
    }
    if (fresh && !cur && !panel_open && !lpanel_open && !overview && !sel_active && sec_hud.w &&
        pen.sx >= sec_hud.x * hud_k - 4 && pen.sx < (sec_hud.x + sec_hud.w) * hud_k + 4 &&
        pen.sy >= sec_hud.y * hud_k - 4 && pen.sy < (sec_hud.y + sec_hud.h) * hud_k + 4) { /* the icon of the second colour */
        /* a tap makes it wait for a colour picked from the page, as the colour above it does; a second tap opens its menu instead */
        if (pick_armed == 2) { pick_armed = 0; panel_open_sec(); }
        else pick_armed = 2;
        need_present = 1;
        pen_block = 1;
        return;
    }
    if (fresh && !cur && !panel_open && !lpanel_open && !overview)
        for (int k = 0; k < 2; k++) {
            SDL_Rect q = undo_rect(k);
            if (pen.sx < q.x - 4 || pen.sx >= q.x + q.w + 4 || pen.sy < q.y - 4 || pen.sy >= q.y + q.h + 4) continue;
            undo_tap(k);
            pen_block = 1; /* this tap must not draw as well */
            return;
        }
    if (fresh && !cur && !panel_open && !lpanel_open && !overview && !sel_active)
        for (int k = 0; k < HUD_ICONS; k++) { /* an icon at the top of the drawing */
            SDL_Rect q = hud_rect[k];
            if (!q.w || pen.sx < q.x * hud_k - 4 || pen.sx >= (q.x + q.w) * hud_k + 4 ||
                pen.sy < q.y * hud_k - 4 || pen.sy >= (q.y + q.h) * hud_k + 4) continue;
            hud_tap(k);
            pen_block = 1;
            need_present = 1;
            return;
        }
    if (pick_armed && (panel_open || lpanel_open || overview || sel_active || lay_type[lay_active])) pick_armed = 0; /* something else took over */
    {   /* picking a colour: while the pen is down and moves about, the icon shows the colour under it; lifting it keeps that one.
           A touch that never met the page picks nothing, and the icon keeps waiting */
        static int pick_down, pick_got;
        if (!pick_armed) pick_down = 0;
        else if (fresh && !cur) { pick_down = 1; pick_got = 0; }
        if (pick_down) {
            if (pen.touching) {
                uint32_t c;
                if (pick_color(pen.sx, pen.sy, &c)) {
                    pick_got = 1;
                    if (pick_armed == 2) { sec_color = c; sec_none = 0; }
                    else pen_color = c;
                }
            } else { /* lifted: a blend whose handles show is given the colour now, not on the way */
                pick_down = 0;
                if (pick_got) {
                    if (pick_armed == 2) sec_set(sec_color, 0);
                    else grad_color(pen_color);
                    pick_armed = 0;
                }
            }
            need_present = 1;
            return; /* it must not draw as well */
        }
    }
    if (panel_open || lpanel_open) {
        float keep_x = pen.sx, keep_y = pen.sy;
        pen.sx = (pen.sx - menu_ox()) / menu_k;
        pen.sy = (pen.sy - menu_oy()) / menu_k;
        menu_units(1);
        pen_panels();
        menu_units(0);
        pen.sx = keep_x;
        pen.sy = keep_y;
        return;
    }
    if (!lay_vis[lay_active]) { stroke_finish(); lasso_cancel(); return; } /* nothing can be drawn on a hidden layer */
    if (lay_type[lay_active]) { obj_pen(); return; } /* an object layer: the pen moves handles */
    if (sel_active) { sel_pen(); return; }
    if (tool_lasso && grad_pen()) return; /* a handle of a blend */
    if (tool_lasso || tool_select || ERASE_LASSO) {
        if (!pen.touching) { lasso_down = 0; return; } /* lifting the pen leaves the outline open */
        Pt pt = { sp_x(pen.sx, pen.sy), sp_y(pen.sx, pen.sy), 1 };
        if (lasso_n > 0) {
            /* back at the starting point: close and fill */
            float sx = ps_x(lasso_pts[0].x, lasso_pts[0].y) - pen.sx, sy = ps_y(lasso_pts[0].x, lasso_pts[0].y) - pen.sy;
            int at_start = sx * sx + sy * sy < LASSO_SNAP_PX * LASSO_SNAP_PX;
            if (!at_start) lasso_left = 1;
            else if (lasso_left && lasso_n >= 3) {
                if (tool_select) select_finish();
                else lasso_finish();
                pen_block = 1; /* the pen must be lifted before the next outline starts */
                return;
            }
        }
        if (!lasso_down) { /* the pen was just put down: a straight line from the last point to here */
            if (tool_lasso && lasso_n == 0) { /* a new outline: the handles go; held still on a blend, it shows its own */
                grad_end();
                grad_hold_on = 1;
                grad_hold_t = SDL_GetTicks();
                grad_hold_x = pen.sx; grad_hold_y = pen.sy;
            }
            lasso_down = 1;
            if (lasso_nrun < LASSO_RUNS) lasso_run[lasso_nrun++] = lasso_n;
            lasso_add(pt);
            need_present = 1;
        } else {           /* dragging: freehand, a new point for every pixel the pen moves */
            float dx = ps_x(lasso_pts[lasso_n - 1].x, lasso_pts[lasso_n - 1].y) - pen.sx, dy = ps_y(lasso_pts[lasso_n - 1].x, lasso_pts[lasso_n - 1].y) - pen.sy;
            if (dx * dx + dy * dy >= 1.0f) { lasso_add(pt); need_present = 1; }
        }
        return;
    }
    if (overview) {
        if (pen.touching) {
            float x = sp_x(pen.sx, pen.sy), y = sp_y(pen.sx, pen.sy);
            zoom = ov_prev.zoom;
            view_cx = x;
            view_cy = y;
            view_turn(ov_prev.rot);
            view_clamp();
            overview = 0;
            pen_block = 1; /* this press picked the position; it must not also draw */
        }
        return;
    }
    if (tool_erase && erase_whole == 1) { /* the eraser that takes whole strokes, all along the way the pen goes */
        static int down;
        static float lx, ly;
        if (pen.touching && pen.p > 0) {
            if (!down) { lx = pen.sx; ly = pen.sy; }
            float dx = pen.sx - lx, dy = pen.sy - ly;
            float rpx = ERASE_R_MM * zoom;
            int steps = (int)(sqrtf(dx * dx + dy * dy) / (rpx > 1 ? rpx : 1)) + 1;
            for (int i = 1; i <= steps; i++) whole_at(sp_x(lx + dx * i / steps, ly + dy * i / steps), sp_y(lx + dx * i / steps, ly + dy * i / steps));
            lx = pen.sx; ly = pen.sy;
            down = 1;
        } else {
            down = 0;
            whole_end();
        }
        return;
    }
    if (pen.touching && pen.p > 0) {
        Pt pt = { sp_x(pen.sx, pen.sy), sp_y(pen.sx, pen.sy), (pen_fine && !tool_erase) ? 1.0f : pen.p };
        if (!tool_erase && !pen_fine && pen_brush != BR_PENCIL && !brush_mod(pen_brush) && !brush_own(pen_brush)) pt.p = pen_floor(pen_sizes[pen_size_i], pt.p); /* (a brush of one's own says itself how thin it gets) */
        if (!cur) {
            cur = stroke_begin();
            cur->layer = lay_active;
            if (tool_erase) cur->erase_r = ERASE_R_MM;
            else {
                cur->width = pen_sizes[pen_size_i];
                cur->opacity = pen_opacities[pen_opacity_i];
                cur->color = pen_color;
                cur->tone_pitch = tones[pen_tone][0];
                cur->tone_density = tones[pen_tone][1];
                cur->brush = pen_brush;
            }
            stroke_add(cur, pt);
            draw_segment(pt, pt, cur);
            line_mode = 0;
            line_ax = pen.sx; line_ay = pen.sy; line_t = SDL_GetTicks();
        } else {
            float dx = pen.sx - last_sx, dy = pen.sy - last_sy;
            if (line_mode >= 2) { /* a curve: its middle goes as the pen goes; a shape: it grows and shrinks */
                if (dx * dx + dy * dy >= 0.25f) { line_dx = pt.x; line_dy = pt.y; line_due = 1; last_sx = pen.sx; last_sy = pen.sy; }
                return;
            }
            if (line_mode && (pen.sx - line_ax) * (pen.sx - line_ax) + (pen.sy - line_ay) * (pen.sy - line_ay) > LINE_HOLD_PX * LINE_HOLD_PX) {
                line_ax = pen.sx; line_ay = pen.sy; line_t = SDL_GetTicks();
            }
            if (line_mode) { /* a straight line: its end goes where the pen goes, until the pen rests again */
                line_hold_check();
                if (line_mode == 1 && dx * dx + dy * dy >= 0.25f) { line_dx = pt.x; line_dy = pt.y; line_due = 1; last_sx = pen.sx; last_sy = pen.sy; }
                return;
            }
            if ((pen.sx - line_ax) * (pen.sx - line_ax) + (pen.sy - line_ay) * (pen.sy - line_ay) > LINE_HOLD_PX * LINE_HOLD_PX) {
                line_ax = pen.sx; line_ay = pen.sy; line_t = SDL_GetTicks(); /* it moves on: the wait begins again */
            }
            line_hold_check();
            if (line_mode) { last_sx = pen.sx; last_sy = pen.sy; return; }
            if (dx * dx + dy * dy < 0.25f) { /* moved less than half a pixel: keep the heaviest pressure */
                Pt *lp = &cur->pts[cur->n - 1];
                if (pt.p > lp->p) {
                    lp->p = pt.p;
                    stroke_grow_bbox(cur, *lp);
                    draw_segment(*lp, *lp, cur);
                }
                return;
            }
            Pt prev = cur->pts[cur->n - 1];
            stroke_add(cur, pt);
            draw_segment(prev, pt, cur);
        }
        last_sx = pen.sx;
        last_sy = pen.sy;
    } else {
        stroke_finish();
    }
}

#if defined(__linux__) && !defined(__ANDROID__)
static int pen_fd = -1;
static int pen_xmax = 1, pen_ymax = 1, pen_pmax = 1;
static int raw_x, raw_y, raw_p, raw_touch, raw_range;

#define TESTBIT(arr, bit) ((arr[(bit) / 8] >> ((bit) % 8)) & 1)

/* find any input device that reports pressure and a pen tool */
static void pen_open(void)
{
    for (int i = 0; i < 32 && pen_fd < 0; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        unsigned char absb[(ABS_MAX + 8) / 8] = {0}, keyb[(KEY_MAX + 8) / 8] = {0};
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absb)), absb);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keyb)), keyb);
        if (TESTBIT(absb, ABS_PRESSURE) && TESTBIT(absb, ABS_X) && TESTBIT(keyb, BTN_TOOL_PEN)) {
            struct input_absinfo ai;
            char name[128] = "?";
            ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            if (ioctl(fd, EVIOCGABS(ABS_X), &ai) == 0 && ai.maximum > 0) pen_xmax = ai.maximum;
            if (ioctl(fd, EVIOCGABS(ABS_Y), &ai) == 0 && ai.maximum > 0) pen_ymax = ai.maximum;
            if (ioctl(fd, EVIOCGABS(ABS_PRESSURE), &ai) == 0 && ai.maximum > 0) pen_pmax = ai.maximum;
            printf("pen: %s (%s) x 0..%d, y 0..%d, pressure 0..%d\n", name, path, pen_xmax, pen_ymax, pen_pmax);
            fflush(stdout);
            pen_fd = fd;
            raw_touch = raw_range = raw_p = 0;
        } else {
            close(fd);
        }
    }
}

/*
 * Map the tablet to the screen. The tablet is wider than the screen (16:10
 * against 4:3), so only a centred 4:3 part of it is used: a circle drawn on
 * the tablet stays a circle on the page.
 */
static void pen_map(void)
{
    float tw = (float)pen_xmax, th = (float)pen_ymax;
    float use_w = th * (float)W / (float)H, use_h = th;
    if (use_w > tw) { use_w = tw; use_h = tw * (float)H / (float)W; }
    float nx = (raw_x - (tw - use_w) * 0.5f) / use_w;
    float ny = (raw_y - (th - use_h) * 0.5f) / use_h;
    if (nx < 0) nx = 0; else if (nx > 1) nx = 1;
    if (ny < 0) ny = 0; else if (ny > 1) ny = 1;
    pen.sx = nx * (W - 1);
    pen.sy = ny * (H - 1);
    pen.p = (float)raw_p / (float)pen_pmax;
    if (pen.p > 1) pen.p = 1;
    pen.in_range = raw_range || raw_touch;
    pen.touching = raw_touch;
}

static void pen_poll(void)
{
    static Uint32 next_scan;
    if (pen_fd < 0) {
        Uint32 now = SDL_GetTicks();
        if (SDL_TICKS_PASSED(now, next_scan)) { pen_open(); next_scan = now + 1000; }
        if (pen_fd < 0) return;
    }
    struct input_event ev[64];
    for (;;) {
        ssize_t n = read(pen_fd, ev, sizeof(ev));
        if (n < 0) {
            if (errno == EAGAIN) break;
            /* tablet unplugged */
            printf("pen: disconnected\n");
            fflush(stdout);
            close(pen_fd);
            pen_fd = -1;
            pen.in_range = pen.touching = 0;
            stroke_finish();
            break;
        }
        if (n == 0) break;
        int cnt = (int)(n / (ssize_t)sizeof(ev[0]));
        for (int i = 0; i < cnt; i++) {
            switch (ev[i].type) {
            case EV_ABS:
                if (ev[i].code == ABS_X) raw_x = ev[i].value;
                else if (ev[i].code == ABS_Y) raw_y = ev[i].value;
                else if (ev[i].code == ABS_PRESSURE) raw_p = ev[i].value;
                break;
            case EV_KEY:
                if (ev[i].code == BTN_TOUCH) raw_touch = ev[i].value;
                else if (ev[i].code == BTN_TOOL_PEN) raw_range = ev[i].value;
                break;
            case EV_SYN:
                if (ev[i].code == SYN_REPORT) { pen_map(); pen_sample(); }
                break;
            }
        }
    }
}

/*
 * The two lit buttons at the top of the device are not controller buttons:
 * the device's controller reports them as the keyboard keys F1 and F2. They
 * are read here directly, the same way as the pen.
 */
static void top_button(int which);
static int fk_fd = -1;

static void fkeys_poll(void)
{
    static Uint32 next_scan;
    if (fk_fd < 0) {
        Uint32 now = SDL_GetTicks();
        if (!SDL_TICKS_PASSED(now, next_scan)) return;
        next_scan = now + 1000;
        for (int i = 0; i < 32 && fk_fd < 0; i++) {
            char path[64];
            snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = open(path, O_RDONLY | O_NONBLOCK);
            if (fd < 0) continue;
            unsigned char keyb[(KEY_MAX + 8) / 8] = {0};
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keyb)), keyb);
            if (TESTBIT(keyb, KEY_F1) && TESTBIT(keyb, KEY_F2) && TESTBIT(keyb, BTN_SOUTH)) {
                char name[128] = "?";
                ioctl(fd, EVIOCGNAME(sizeof(name)), name);
                printf("top buttons: %s (%s)\n", name, path);
                fflush(stdout);
                fk_fd = fd;
            } else {
                close(fd);
            }
        }
        if (fk_fd < 0) return;
    }
    struct input_event ev[32];
    for (;;) {
        ssize_t n = read(fk_fd, ev, sizeof(ev));
        if (n < 0) {
            if (errno != EAGAIN) { close(fk_fd); fk_fd = -1; }
            break;
        }
        if (n == 0) break;
        int cnt = (int)(n / (ssize_t)sizeof(ev[0]));
        for (int i = 0; i < cnt; i++)
            if (ev[i].type == EV_KEY && ev[i].value == 1) {
                if (ev[i].code == KEY_F1) top_button(0);
                else if (ev[i].code == KEY_F2) top_button(1);
            }
    }
}
#else
static void pen_poll(void) {}
static void fkeys_poll(void) {}
#endif

/* ---------- sticks ---------- */

static SDL_GameController *pad;
static SDL_Joystick *joy;

static void pad_open(void)
{
    SDL_GameControllerAddMappingsFromFile("/usr/trimui/gamecontrollerdb.txt");
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i)) {
            pad = SDL_GameControllerOpen(i);
            if (pad) { printf("pad: %s\n", SDL_GameControllerName(pad)); break; }
        }
    }
    if (!pad && SDL_NumJoysticks() > 0 && !bar_w) { /* not on a tablet: what it calls a joystick is some sensor of its own */
        joy = SDL_JoystickOpen(0);
        if (joy) printf("joystick (unmapped): %s\n", SDL_JoystickName(joy));
    }
    if (!pad && !joy) printf("no controller found\n");
    fflush(stdout);
}

static float axis(SDL_GameControllerAxis a, int raw_index)
{
    int v = 0;
    if (pad) v = SDL_GameControllerGetAxis(pad, a);
    else if (joy) v = SDL_JoystickGetAxis(joy, raw_index);
    float f = v / 32767.0f;
    const float dead = 0.18f;
    if (f > -dead && f < dead) return 0;
    f = (f > 0 ? f - dead : f + dead) / (1.0f - dead);
    if (f > 1) f = 1;
    if (f < -1) f = -1;
    return f;
}

/* returns 1 if the view changed */
static int sticks_update(float dt)
{
    float lx = axis(SDL_CONTROLLER_AXIS_LEFTX, 0), ly = axis(SDL_CONTROLLER_AXIS_LEFTY, 1);
    float ry = axis(SDL_CONTROLLER_AXIS_RIGHTY, 4), rx = axis(SDL_CONTROLLER_AXIS_RIGHTX, 3);
    if (help_open) return help_stick(dt); /* the help window is read */
    if (overview) return 0; /* the overview always shows the whole page */
    if (fabsf(rx) < fabsf(ry)) rx = 0; else ry = 0; /* the right stick zooms or turns, whichever way it is pushed more */
    if (lx == 0 && ly == 0 && ry == 0 && rx == 0) return 0;

    /* pan: the further the stick is pushed, the faster (up to 700 screen px per second) */
    float speed = 700.0f * dt / zoom, px = lx * fabsf(lx) * speed, py = ly * fabsf(ly) * speed;
    view_cx += px * view_co + py * view_si; /* across the screen, however the page is turned */
    view_cy += -px * view_si + py * view_co;
    if (rx != 0) { /* turn: stick to the right turns the page clockwise, a quarter turn in about a second at full deflection */
        float ax = sp_x(pen.sx, pen.sy), ay = sp_y(pen.sx, pen.sy);
        view_turn(view_rot + rx * fabsf(rx) * 1.6f * dt);
        if (pen.in_range) view_pin(ax, ay, pen.sx, pen.sy); /* about the cursor, if it is there */
    }
    /* zoom: stick up zooms in, full deflection doubles the size in about 0.6 s */
    if (ry != 0 && pen.in_range) {
        /* the cursor is visible: zoom around it, so the spot under the pen stays under the pen */
        float ax = sp_x(pen.sx, pen.sy), ay = sp_y(pen.sx, pen.sy);
        zoom *= powf(2.0f, -ry * dt / 0.6f);
        view_clamp(); /* limits the zoom */
        view_pin(ax, ay, pen.sx, pen.sy);
    } else {
        zoom *= powf(2.0f, -ry * dt / 0.6f);
    }
    view_clamp();
    return 1;
}

/* ---------- main ---------- */

/* make sure a layer has its two pictures (shown and being made); returns 0 if memory ran out */
static size_t canvas_px; /* a tablet: room for the picture whichever way the screen is held (0: just CW x CH) */
static int layer_buffers(int id)
{
    size_t n = canvas_px ? canvas_px : (size_t)CW * CH;
    if (!layers[id]) layers[id] = calloc(n, 4);
    if (!back_layers[id]) back_layers[id] = calloc(n, 4);
    return layers[id] && back_layers[id];
}

/* give back the pictures of layers that are no ink layers of this page */
static void buffers_trim(void)
{
    for (int id = 0; id < MAX_LAYERS; id++) {
        if (layer_exists(id) && lay_type[id] == OT_INK) continue;
        free(layers[id]);
        free(back_layers[id]);
        layers[id] = back_layers[id] = NULL;
        if (base_layer == id) base_valid = 0;
    }
}

/* the pictures the renderer works in, for a canvas of CW x CH */
static int buffers_alloc(void)
{
    size_t n = canvas_px ? canvas_px : (size_t)CW * CH;
    canvas = malloc(n * 4);
    back = malloc(n * 4);
    layer_base = calloc(n, 4);
    cur_cov = calloc(n, 1);
    cc_x0 = CW; cc_y0 = CH; cc_x1 = 0; cc_y1 = 0;
    layers_default();
    return canvas && back && layer_buffers(0) && layer_base && cur_cov;
}

static volatile sig_atomic_t quit_flag;
static void on_signal(int s) { (void)s; quit_flag = 1; }

static int self_test(const char *out)
{
    /* render a few synthetic strokes and save the picture, for checking on a PC */
    CW = W; CH = H;
    buffers_alloc();
    view_reset();
    for (int k = 0; k < 5; k++) {
        Stroke *s = stroke_begin();
        for (int i = 0; i <= 200; i++) {
            float t = i / 200.0f;
            Pt pt = { 30 + 150 * t, 40 + k * 45 + 18 * sinf(t * 9 + k), 0.02f + 0.98f * powf(sinf(t * 3.14159f), 2) };
            stroke_add(s, pt);
        }
    }
    Stroke *dot = stroke_begin();
    stroke_add(dot, (Pt){ 105, 280, 1.0f });
    redraw_all();
    SDL_Surface *a = SDL_CreateRGBSurfaceWithFormatFrom(canvas, W, H, 32, W * 4, SDL_PIXELFORMAT_ARGB8888);
    char name[512];
    snprintf(name, sizeof(name), "%s_fit.bmp", out);
    SDL_SaveBMP(a, name);
    zoom = 14;
    view_cx = 60;
    view_cy = 50;
    redraw_all();
    snprintf(name, sizeof(name), "%s_zoom.bmp", out);
    SDL_SaveBMP(a, name);
    return 0;
}

/* time full redraws with synthetic drawings; runs without a screen */
static int bench(void)
{
    buffers_alloc();
    view_reset();
    srand(1);
    int totals[] = { 300, 1000, 3000 };
    for (int ti = 0; ti < 3; ti++) {
        while (nstrokes < totals[ti]) {
            Stroke *s = stroke_begin();
            float x = 10 + (rand() % 1900) / 10.0f, y = 10 + (rand() % 2770) / 10.0f;
            float dir = (rand() % 628) / 100.0f, turn = ((rand() % 200) - 100) / 4000.0f;
            int n = 80 + rand() % 220; /* about 0.3 to 1.2 s of pen movement at 250 reports/s */
            for (int i = 0; i < n; i++) {
                float t = i / (float)(n - 1);
                stroke_add(s, (Pt){ x, y, 0.05f + 0.95f * sinf(t * 3.14159f) });
                dir += turn;
                x += cosf(dir) * 0.25f;
                y += sinf(dir) * 0.25f;
                if (x < 0 || y < 0 || x > PAGE_W_MM || y > PAGE_H_MM) break;
            }
        }
        int pts = 0;
        for (int i = 0; i < nstrokes; i++) pts += strokes[i].n;
        printf("%d strokes, %d points\n", nstrokes, pts);
        float zooms[] = { 1, 3, 10 };
        for (int zi = 0; zi < 3; zi++) {
            zoom = zoom_fit * zooms[zi];
            view_cx = PAGE_W_MM * 0.5f;
            view_cy = PAGE_H_MM * 0.5f;
            int cfg[3][2] = { {0, 1}, {1, 1}, {1, 0} };
            const char *names[3] = { "no skipping, 1 core ", "skipping, 1 core    ", "skipping, all cores " };
            for (int c = 0; c < 3; c++) {
                opt_lod = cfg[c][0];
                opt_threads = cfg[c][1];
                redraw_all();
                Uint64 t0 = SDL_GetPerformanceCounter();
                for (int r = 0; r < 5; r++) redraw_all();
                double ms = (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency() / 5.0;
                printf("  zoom x%-3g %s %7.1f ms  (%d segments)\n", zooms[zi], names[c], ms, nsegs);
            }
        }
    }
    return 0;
}

/* ---------- library (books and pages) ---------- */


static int *book_ids, nbooks;
static int *book_pages;          /* number of pages in each book */
static char (*book_titles)[TITLE_MAX]; /* "" = no title yet */
static int *page_ids, npages;    /* pages of the open book */
static SDL_Texture **thumbs;     /* small pictures of those pages */
static char *thumb_done, *thumb_miss; /* miss: no kept picture of it was found */
static int cur_book, cur_page;   /* ids of the open book / page */
static int sel_book, sel_page;   /* selected tile; one past the last item is the "+ new" tile */
static int del_armed;            /* X was pressed once on the selected tile */
static int moving;               /* the selected page is picked up and follows the arrows */

static SDL_Renderer *ren;
static SDL_Texture *tex;         /* the canvas on the graphics chip */
static TTF_Font *font_big, *font_small;

#define THUMB_W 140   /* the box a small picture of a page fits in */
#define THUMB_H 198
#define GRID_COLS 6    /* an even number: the pages lie in pairs, as in the open book */
#define PAIR_GAP 4      /* between the two pages of a pair */
#define GRID_ROWS 2
#define CELL_W 184
#define CELL_H 290
#define GRID_X 52
#define GRID_Y 100

/* the library shows each book as a full-width row with its first pages */
#define LIB_THUMBS 8   /* pages that fit in a row */
#define LT_W 78
#define LT_H 110
#define ROW_H 130
#define ROW_GAP 12
#define ROW_X 40
#define ROW_Y 24
#define LIB_ROWS 4     /* rows on screen */
typedef struct {
    int ids[LIB_THUMBS], n;        /* the first pages of the book */
    SDL_Texture *tex[LIB_THUMBS];
    char done[LIB_THUMBS];
    char miss[LIB_THUMBS]; /* no kept picture of it was found */
} BookRow;
static BookRow *rows;
static int nrows;
static int lib_top;    /* first row on screen */
static int grid_top;   /* the same for the pages of a book: the first row of places on screen */
/*
 * The pages of a book are shown in one of two ways. As a book: page 1 alone on the right, then pairs that face each
 * other, each pair in a frame. Or page by page: every page in a frame of its own, with its number, one close beside
 * the other. L2 (on a tablet a key of the bar) changes between them; which it was is kept.
 */
static int page_view; /* 0 as a book, 1 page by page */
static int grid_off(void) { return page_view ? 0 : 1; } /* as a book the first place stays empty: page 1 is a right-hand page */
#define FRAME_PAD 10
static void grid_box(int slot, int top, int *bx, int *by)
{
    int col = slot % GRID_COLS;
    if (page_view) {
        const int pitch = THUMB_W + 2 * FRAME_PAD + 6;
        *bx = (W - (GRID_COLS * pitch - 6)) / 2 + FRAME_PAD + col * pitch;
    } else {
        const int pair_w = 2 * THUMB_W + PAIR_GAP, pairs = GRID_COLS / 2, pair_room = (W - pairs * pair_w) / (pairs + 1);
        *bx = pair_room + (col / 2) * (pair_w + pair_room) + (col % 2) * (THUMB_W + PAIR_GAP);
    }
    *by = GRID_Y + (slot / GRID_COLS - top) * CELL_H + 12;
}
static void page_view_load(void)
{
    char p[600];
    snprintf(p, sizeof(p), "%s/pageview.txt", data_dir);
    FILE *f = fopen(p, "r");
    if (f) { if (fscanf(f, "%d", &page_view) != 1) page_view = 0; page_view = page_view != 0; fclose(f); }
}
static void page_view_toggle(void)
{
    char p[600];
    page_view = !page_view;
    snprintf(p, sizeof(p), "%s/pageview.txt", data_dir);
    FILE *f = fopen(p, "w");
    if (f) { fprintf(f, "%d\n", page_view); fclose(f); }
}

static void library_scan(void)
{
    for (int i = 0; i < nrows; i++)
        for (int k = 0; k < LIB_THUMBS; k++)
            if (rows[i].tex[k]) SDL_DestroyTexture(rows[i].tex[k]);
    free(rows);
    nbooks = scan_ids(data_dir, "book_", "", &book_ids);
    free(book_pages);
    book_pages = calloc((size_t)(nbooks ? nbooks : 1), sizeof(int));
    free(book_titles);
    book_titles = calloc((size_t)(nbooks ? nbooks : 1), TITLE_MAX);
    for (int i = 0; i < nbooks; i++) title_load(book_ids[i], book_titles[i]);
    rows = calloc((size_t)(nbooks ? nbooks : 1), sizeof(BookRow));
    nrows = nbooks;
    for (int i = 0; i < nbooks; i++) {
        char dir[600];
        int *tmp = NULL;
        book_path(dir, sizeof(dir), book_ids[i]);
        book_pages[i] = scan_ids(dir, "page_", ".mdp", &tmp);
        rows[i].n = book_pages[i] < LIB_THUMBS ? book_pages[i] : LIB_THUMBS;
        for (int k = 0; k < rows[i].n; k++) rows[i].ids[k] = tmp[k];
        free(tmp);
    }
}

/* the size of the current paper's small picture in a box of w x h */
static void wait_screen(const char *msg);
static void wait_note(const char *msg);
static void thumb_fit(int w, int h, int *tw, int *th)
{
    float z = w / PAGE_W_MM < h / PAGE_H_MM ? w / PAGE_W_MM : h / PAGE_H_MM;
    *tw = (int)lroundf(PAGE_W_MM * z);
    *th = (int)lroundf(PAGE_H_MM * z);
    if (*tw < 1) *tw = 1;
    if (*th < 1) *th = 1;
}

/*
 * The small pictures are kept as files, in the folder "thumbs" beside the books, so that the lists show them at once.
 * A picture is made again only when its page has changed: at the moment the page is closed, behind a screen that
 * asks to wait. Each file says which state of the page it shows (the page file's time and length, the book's paper);
 * a file that does not match (a page that came from Google Drive, a book whose paper was changed) is made again
 * when its list is shown.
 * The file: 10 numbers of 4 bytes (a mark, width, height, the page file's time (2) and length (2), the paper's format,
 * which way it lies, the screen's scale), then the pixels as pairs of a count and a colour.
 */
#define TH_MARK 0x3148544du
static void thumb_file(char *out, size_t n, int book, int page, int big)
{
    snprintf(out, n, "%s/thumbs/b%04d_p%04d_%c.th", data_dir, book, page, big == 2 ? 'r' : big ? 'p' : 'l'); /* (r: as the reader shows it) */
}

static int thumb_key(int book, int page, uint32_t key[7])
{
    char path[640];
    struct stat st;
    int v[2], fmt = 2, land = 0;
    page_path(path, sizeof(path), book, page);
    if (stat(path, &st) != 0) return 0;
    snprintf(path, sizeof(path), "%s/book_%04d/format.txt", data_dir, book);
    FILE *f = fopen(path, "rb");
    if (f) {
        if (fscanf(f, "%d %d", &v[0], &v[1]) == 2 && v[0] >= 0 && v[0] < PAPER_FMTS) { fmt = v[0]; land = v[1] != 0; }
        fclose(f);
    }
    uint64_t t = (uint64_t)st.st_mtime, len = (uint64_t)st.st_size;
    key[0] = (uint32_t)t; key[1] = (uint32_t)(t >> 32);
    key[2] = (uint32_t)len; key[3] = (uint32_t)(len >> 32);
    key[4] = (uint32_t)fmt; key[5] = (uint32_t)land; key[6] = (uint32_t)PS;
    return 1;
}

/* the kept picture of a page, if there is one and it shows the page as it is now */
static SDL_Texture *thumb_kept(int book, int page, int big)
{
    char path[700];
    uint32_t key[7], head[10];
    if (!thumb_key(book, page, key)) return NULL;
    thumb_file(path, sizeof(path), book, page, big);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    SDL_Texture *t = NULL;
    uint32_t *px = NULL;
    if (fread(head, 4, 10, f) == 10 && head[0] == TH_MARK && memcmp(head + 3, key, sizeof(uint32_t) * 7) == 0 &&
        head[1] >= 1 && head[1] <= (uint32_t)(THUMB_W * PS) && head[2] >= 1 && head[2] <= (uint32_t)(THUMB_H * PS)) {
        size_t n = (size_t)head[1] * head[2], at = 0;
        uint32_t run[2];
        px = malloc(n * 4);
        while (px && at < n && fread(run, 4, 2, f) == 2 && run[0] >= 1 && run[0] <= n - at)
            for (uint32_t k = 0; k < run[0]; k++) px[at++] = run[1];
        if (px && at == n) {
            t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, (int)head[1], (int)head[2]);
            if (t) SDL_UpdateTexture(t, NULL, px, (int)head[1] * 4);
        }
    }
    free(px);
    fclose(f);
    return t;
}

static void thumb_keep(int book, int page, int big, const uint32_t *px, int w, int h)
{
    char path[700], tmp[720];
    uint32_t key[7], head[10] = { TH_MARK, (uint32_t)w, (uint32_t)h };
    if (!thumb_key(book, page, key)) return;
    memcpy(head + 3, key, sizeof(key));
    snprintf(path, sizeof(path), "%s/thumbs", data_dir);
    mkdir(path, 0755);
    thumb_file(path, sizeof(path), book, page, big);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    int ok = fwrite(head, 4, 10, f) == 10;
    size_t n = (size_t)w * h;
    for (size_t at = 0; ok && at < n;) {
        uint32_t run[2] = { 1, px[at] };
        while (at + run[0] < n && px[at + run[0]] == run[1]) run[0]++;
        ok = fwrite(run, 4, 2, f) == 2;
        at += run[0];
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) unlink(tmp);
}

/* the kept pictures of two pages change places, as the pages do */
static void thumb_swap(int book, int pa, int pb)
{
    for (int big = 0; big < 3; big++) {
        char a[700], b[700], t[720];
        thumb_file(a, sizeof(a), book, pa, big);
        thumb_file(b, sizeof(b), book, pb, big);
        snprintf(t, sizeof(t), "%s.swap", a);
        rename(a, t);
        rename(b, a);
        rename(t, b);
    }
}

static void thumb_forget(int book, int page) /* page < 0: every page of the book */
{
    char path[700];
    if (page >= 0) {
        for (int big = 0; big < 3; big++) { thumb_file(path, sizeof(path), book, page, big); unlink(path); }
        return;
    }
    char dir[600], pre[16];
    snprintf(dir, sizeof(dir), "%s/thumbs", data_dir);
    snprintf(pre, sizeof(pre), "b%04d_", book);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, pre, strlen(pre)) != 0) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        unlink(path);
    }
    closedir(d);
}

/* make a small picture of a page, and keep it */
static SDL_Texture *thumb_render(int book, int page, int w, int h)
{
    static uint32_t *buf, *lay; /* large enough for both thumbnail sizes, in the screen's own pixels */
    int big = (w == THUMB_W);
    if (!buf) buf = malloc((size_t)THUMB_W * THUMB_H * PS * PS * 4);
    if (!lay) lay = malloc((size_t)THUMB_W * THUMB_H * PS * PS * 4);
    if (!buf || !lay) return NULL;
    paper_use(book);
    page_load(book, page);
    int ocw = CW, och = CH;
    thumb_fit(w, h, &w, &h);
    w *= PS;
    h *= PS;
    CW = w;
    CH = h;
    min_radius_px = 0.45f;
    uint32_t *all[MAX_BUFS]; /* a small picture needs no layers kept: they take turns in one buffer */
    for (int i = 0; i < MAX_BUFS; i++) all[i] = lay;
    render_sync(buf, all, (View){ w / PAGE_W_MM, PAGE_W_MM * 0.5f, PAGE_H_MM * 0.5f, 0, 1, 0 }, nstrokes);
    min_radius_px = 0;
    CW = ocw;
    CH = och;
    strokes_clear();
    page_paper.fmt = -1;
    paper_apply(&page_paper);
    thumb_keep(book, page, big, buf, w, h);
    SDL_Texture *t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (t) SDL_UpdateTexture(t, NULL, buf, w * 4);
    return t;
}

/*
 * The page is being closed: its small pictures are the picture of the drawing itself (the canvas), made smaller.
 * That works as it stands when the canvas shows the whole page, upright and without a page number. Otherwise the
 * canvas holds only a part of the page, and the whole page is put on it once first, behind a screen that asks to wait.
 * Nothing is done for a page that was not changed.
 */
static void thumbs_from_canvas(int stale)
{
    int have = 1;
    for (int big = 0; big < 2; big++) {
        SDL_Texture *t = thumb_kept(cur_book, cur_page, big);
        if (t) SDL_DestroyTexture(t);
        else have = 0;
    }
    if (have || !canvas) return;
    float px = CW * 0.5f - shown.cx * shown.zoom, py = CH * 0.5f - shown.cy * shown.zoom;
    float pw = PAGE_W_MM * shown.zoom, ph = PAGE_H_MM * shown.zoom;
    int whole = !stale && pn_no < 0 && shown.rot == 0 && shown.zoom > 0 &&
                px >= -0.5f && py >= -0.5f && px + pw <= CW + 0.5f && py + ph <= CH + 0.5f;
    if (!whole) {
        wait_screen("Updating the page ...");
        int opn = pn_no;
        float z = CW / PAGE_W_MM < CH / PAGE_H_MM ? CW / PAGE_W_MM : CH / PAGE_H_MM;
        pn_no = -1;
        render_sync(canvas, layers, (View){ z, PAGE_W_MM * 0.5f, PAGE_H_MM * 0.5f, 0, 1, 0 }, nstrokes);
        pn_no = opn;
        shown = rv;
        px = CW * 0.5f - shown.cx * shown.zoom;
        py = CH * 0.5f - shown.cy * shown.zoom;
        pw = PAGE_W_MM * shown.zoom;
        ph = PAGE_H_MM * shown.zoom;
    }
    for (int big = 0; big < 2; big++) {
        int w, h;
        thumb_fit(big ? THUMB_W : LT_W, big ? THUMB_H : LT_H, &w, &h);
        w *= PS;
        h *= PS;
        uint32_t *out = malloc((size_t)w * h * 4);
        if (!out) return;
        for (int y = 0; y < h; y++) {
            int ya = (int)floorf(py + y * ph / h), yb = (int)ceilf(py + (y + 1) * ph / h);
            if (ya < 0) ya = 0;
            if (yb > CH) yb = CH;
            if (yb <= ya) { if (ya >= CH) ya = CH - 1; yb = ya + 1; }
            for (int x = 0; x < w; x++) {
                int xa = (int)floorf(px + x * pw / w), xb = (int)ceilf(px + (x + 1) * pw / w);
                if (xa < 0) xa = 0;
                if (xb > CW) xb = CW;
                if (xb <= xa) { if (xa >= CW) xa = CW - 1; xb = xa + 1; }
                uint32_t a = 0, r = 0, g = 0, b = 0, n = (uint32_t)((xb - xa) * (yb - ya));
                for (int v = ya; v < yb; v++) {
                    const uint32_t *row = canvas + (size_t)v * CW;
                    for (int u = xa; u < xb; u++) { uint32_t c = row[u]; a += c >> 24; r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; }
                }
                out[(size_t)y * w + x] = ((a / n) << 24) | ((r / n) << 16) | ((g / n) << 8) | (b / n);
            }
        }
        thumb_keep(cur_book, cur_page, big, out, w, h);
        free(out);
    }
}

/* library: make one missing page picture, rows on screen first; returns 1 if one was made */
static int lib_thumb_make_next(int make)
{
    int got = 0;
    Uint32 t0 = SDL_GetTicks();
    for (int j = 0; j < nrows; j++) { /* the kept ones first: they take no time to speak of */
        int i = (lib_top + j) % nrows;
        for (int k = 0; k < rows[i].n; k++) {
            if (rows[i].done[k] || rows[i].miss[k]) continue;
            if (SDL_GetTicks() - t0 > 12) return 1;
            rows[i].tex[k] = thumb_kept(book_ids[i], rows[i].ids[k], 0);
            if (rows[i].tex[k]) { rows[i].done[k] = 1; got = 1; }
            else rows[i].miss[k] = 1;
        }
    }
    if (got || !make) return got;
    for (int j = 0; j < nrows; j++) {
        int i = (lib_top + j) % nrows;
        for (int k = 0; k < rows[i].n; k++) {
            if (rows[i].done[k]) continue;
            rows[i].tex[k] = thumb_render(book_ids[i], rows[i].ids[k], LT_W, LT_H);
            rows[i].done[k] = 1;
            return 1;
        }
    }
    return 0;
}

static void thumbs_free(void)
{
    for (int i = 0; i < npages; i++)
        if (thumbs && thumbs[i]) SDL_DestroyTexture(thumbs[i]);
    free(thumbs);
    free(thumb_done);
    free(thumb_miss);
    thumbs = NULL;
    thumb_done = NULL;
    thumb_miss = NULL;
}

static void book_scan(void)
{
    char dir[600];
    thumbs_free();
    book_path(dir, sizeof(dir), cur_book);
    npages = scan_ids(dir, "page_", ".mdp", &page_ids);
    thumbs = calloc((size_t)(npages ? npages : 1), sizeof(SDL_Texture *));
    thumb_done = calloc((size_t)(npages ? npages : 1), 1);
    thumb_miss = calloc((size_t)(npages ? npages : 1), 1);
}

/* make the small picture of one page; returns 1 if one was made */
static int thumb_make_next(int make)
{
    int got = 0;
    Uint32 t0 = SDL_GetTicks();
    for (int i = 0; i < npages; i++) { /* the kept ones first: they take no time to speak of */
        if (thumb_done[i] || thumb_miss[i]) continue;
        if (SDL_GetTicks() - t0 > 12) return 1;
        thumbs[i] = thumb_kept(cur_book, page_ids[i], 1);
        if (thumbs[i]) { thumb_done[i] = 1; got = 1; }
        else thumb_miss[i] = 1;
    }
    if (got || !make) return got;
    for (int i = 0; i < npages; i++) {
        if (thumb_done[i]) continue;
        thumbs[i] = thumb_render(cur_book, page_ids[i], THUMB_W, THUMB_H);
        thumb_done[i] = 1;
        return 1;
    }
    return 0;
}

static void page_open(int page)
{
    wait_note("Opening ..."); /* a page with much on it takes a while to be put on the screen */
    cur_page = page;
    pn_no = -1;
    for (int i = 0; i < npages; i++)
        if (page_ids[i] == page) pn_show(&book_pn, i);
    page_load(cur_book, cur_page);
    if (page_legacy) page_rewrite(cur_book, cur_page);
    for (int z = 0; z < lay_n; z++)
        if (lay_type[lay_order[z]] == OT_INK && !layer_buffers(lay_order[z])) printf("no memory for layer %d\n", lay_order[z] + 1);
    buffers_trim();
    obj_reset();
    lpanel_open = 0;
    redo_clear();
    rerender_pending = 0;
    page_open_append(cur_book, cur_page);
    printf("open book %d page %d: %d strokes\n", cur_book, cur_page, nstrokes);
    fflush(stdout);
    overview = 0;
    cur = NULL;
    tool_erase = 0; /* a page always opens with the pen */
    img_tool = 0;
    ie_down = 0;
    tool_lasso = tool_select = 0;
    sel_active = 0;
    lasso_cancel();
    panel_open = 0;
    pen_block = pen.touching;
    view_reset();
    redraw_all();
    mode = MODE_DRAW;
}

/* leave the drawing; everything is already saved except a stroke in progress */
static void page_leave(void)
{
    stroke_finish();
    sel_commit();
    redo_clear();
    gone_clear();
    int stale = rerender_pending || job_active; /* the picture on the canvas is behind what was drawn */
    job_drain();
    page_close();
    thumbs_from_canvas(stale);
    pn_no = -1; /* the small pictures of pages carry no number */
    page_paper.fmt = -1; /* and the list of pages is laid out for the book's paper */
    paper_apply(&page_paper);
    printf("close book %d page %d: %d strokes\n", cur_book, cur_page, nstrokes);
    fflush(stdout);
    strokes_clear();
    book_scan();
    for (int i = 0; i < npages; i++)
        if (page_ids[i] == cur_page) sel_page = i;
    mode = MODE_BOOK;
    del_armed = 0;
    pn_open = 0;
    ui_dirty = 1;
}

static void book_open(int book)
{
    cur_book = book;
    paper_use(book);
    pn_load(book, &book_pn);
    book_scan();
    sel_page = 0;
    mode = MODE_BOOK;
}

/*
 * Move the page at position `from` to position `to`; the pages in between
 * shift by one. A page's place in the book is its file number, so this
 * swaps file names, one neighbour at a time. The spare name used during a
 * swap is a new page number, so if power is lost half way the page is
 * still there, at the end of the book.
 */
static void page_move(int from, int to)
{
    while (from != to) {
        int next = from + (to > from ? 1 : -1);
        char a[640], b[640], spare[640];
        page_path(a, sizeof(a), cur_book, page_ids[from]);
        page_path(b, sizeof(b), cur_book, page_ids[next]);
        page_path(spare, sizeof(spare), cur_book, page_ids[npages - 1] + 1);
        if (rename(a, spare) != 0) { printf("move %s: %s\n", a, strerror(errno)); return; }
        if (rename(b, a) != 0) { printf("move %s: %s\n", b, strerror(errno)); rename(spare, a); return; }
        if (rename(spare, b) != 0) { printf("move %s: %s\n", spare, strerror(errno)); return; }
        SDL_Texture *t = thumbs[from]; thumbs[from] = thumbs[next]; thumbs[next] = t;
        char d = thumb_done[from]; thumb_done[from] = thumb_done[next]; thumb_done[next] = d;
        d = thumb_miss[from]; thumb_miss[from] = thumb_miss[next]; thumb_miss[next] = d;
        thumb_swap(cur_book, page_ids[from], page_ids[next]);
        from = next;
    }
    sel_page = to;
}

/* a button while a page is picked up */
static void move_button(int b)
{
    int to = sel_page;
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  to = sel_page - 1; break;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: to = sel_page + 1; break;
    case SDL_CONTROLLER_BUTTON_DPAD_UP:    if (sel_page >= GRID_COLS) to = sel_page - GRID_COLS; break;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        if ((sel_page + grid_off()) / GRID_COLS < (npages - 1 + grid_off()) / GRID_COLS) to = sel_page + GRID_COLS;
        break;
    case SDL_CONTROLLER_BUTTON_A:
    case SDL_CONTROLLER_BUTTON_B:
    case SDL_CONTROLLER_BUTTON_Y:
        moving = 0; /* put it down; it is already saved where it is */
        printf("book %d: page put down at place %d\n", cur_book, sel_page + 1);
        break;
    default: break;
    }
    if (to < 0) to = 0;
    if (to > npages - 1) to = npages - 1;
    if (to != sel_page) page_move(sel_page, to);
    fflush(stdout);
}

/* ---------- book title editor ---------- */

#define TITLE_LINE_W 166 /* width of the title column in a library row */

static const char *book_name(int i, char *tmp, size_t n)
{
    if (book_titles[i][0]) return book_titles[i];
    snprintf(tmp, n, "Book %d", i + 1);
    return tmp;
}

static int text_w(TTF_Font *f, const char *t)
{
    int w = 0, h = 0;
    if (!f || !t[0]) return 0;
    TTF_SizeUTF8(f, t, &w, &h);
    return w / PS;
}

/* split a title into the two lines of a library row; returns 0 if it does not fit */
static int title_wrap(const char *t, char l1[TITLE_MAX], char l2[TITLE_MAX])
{
    int len = (int)strlen(t), fit = len;
    strcpy(l1, t);
    l2[0] = 0;
    while (fit > 0 && text_w(font_small, l1) > TITLE_LINE_W) l1[--fit] = 0;
    if (fit == len) return 1;
    int brk = fit; /* break at the last space that still fits, else in the middle of the word */
    for (int i = fit; i > 0; i--)
        if (t[i] == ' ') { brk = i; break; }
    l1[brk] = 0;
    strcpy(l2, t + brk + (t[brk] == ' '));
    int ok = 1;
    for (int n = (int)strlen(l2); n > 0 && text_w(font_small, l2) > TITLE_LINE_W; ok = 0) l2[--n] = 0;
    return ok;
}

/* the on-screen keyboard: four rows of ten keys and a row of four wide ones */
static const char *kb_rows[4] = { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm,.!" };
static const char *kb_wide[4] = { "Shift", "Space", "Delete", "Done" };
static const char *kb_wide_obj[5] = { "Shift", "Space", "New line", "Delete", "Done" };
static int kb_r = 1, kb_c, kb_shift;
static char title_buf[OBJ_TEXT_MAX];
static int title_layer = -1; /* -1: editing the title of a book; otherwise the name of this layer */
static int title_obj;        /* ... or, with this set, the text of that layer's bubble or text object */
/* for the text of an object the keyboard has two more columns, with the marks dialogue needs */
static const char *kb_rows_obj[4] = { "1234567890?!", "qwertyuiop'\"", "asdfghjkl-:;", "zxcvbnm,.()/" };
static int kb_cols(void) { return title_obj ? 12 : 10; }
static int kb_nwide(void) { return title_obj ? 5 : 4; } /* keys in the bottom row */
/* the text of an object also has its size and its style chosen here, in a row of buttons above the keys */
static float ed_size;
static int ed_font;
static const float ed_sizes[] = { 2, 2.5f, 3, 3.5f, 4, 5, 6, 8, 10, 12, 16, 20, 24, 28 };
#define ED_SIZES ((int)(sizeof(ed_sizes) / sizeof(ed_sizes[0])))
static const char *ed_font_name[3] = { "REGULAR", "BOLD", "ITALIC" };
static const char *letter_font_name[LETTER_FONTS] = { "BUBBLE SANS", "BUBBLE SANS BOLD", "BUBBLE SANS ITALIC",
                                                      "BANGERS", "BANGERS BOLD", "BANGERS ITALIC",
                                                      "LIBERATION", "LIBERATION BOLD", "LIBERATION ITALIC",
                                                      "COURIER", "COURIER BOLD", "COURIER ITALIC" };
static const char *ed_family_name[LETTER_FAMILIES] = { "BUBBLE SANS", "BANGERS", "LIBERATION", "COURIER" };

static SDL_Rect ed_rect(int i) /* 0 smaller, 1 the size, 2 larger, 3..5 the styles, 6..9 the fonts */
{
    if (i >= 6) { SDL_Rect f = { 212 + (i - 6) * 190, 34, 184, 46 }; return f; }
    SDL_Rect q = { 52 + i * 153 + (i >= 3 ? 8 : 0), 242, i >= 3 ? 146 : 147, 46 };
    return q;
}

static void ed_size_step(int dir)
{
    int b = 0;
    for (int i = 1; i < ED_SIZES; i++)
        if (fabsf(ed_sizes[i] - ed_size) < fabsf(ed_sizes[b] - ed_size)) b = i;
    b += dir;
    ed_size = ed_sizes[b < 0 ? 0 : b > ED_SIZES - 1 ? ED_SIZES - 1 : b];
}
static char kb_char(int r, int c) { return (title_obj ? kb_rows_obj : kb_rows)[r][c]; }
#define LAYER_NAME_W 230     /* room for a name in a row of the layers panel */
static int need_present, startup_frames;
#define KB_X 52
#define KB_Y 300
#define KB_STEP_X 92
#define KB_STEP_Y 72

static SDL_Rect kb_rect(int r, int c)
{
    int step = KB_STEP_X * 10 / kb_cols();
    SDL_Rect q = { KB_X + c * step, KB_Y + r * KB_STEP_Y, step - 6, KB_STEP_Y - 6 };
    if (r == 4) { q.x = KB_X + c * (920 / kb_nwide()); q.w = 920 / kb_nwide() - 6; }
    return q;
}

static void title_open(void)
{
    snprintf(title_buf, sizeof(title_buf), "%s", book_titles[sel_book]);
    kb_r = 1;
    kb_c = 0;
    kb_shift = !title_buf[0]; /* a new title starts with a capital */
    title_layer = -1;
    title_obj = 0;
    mode = MODE_TITLE;
}

/* the same keyboard, for the name of a layer of the open page */
static void title_open_layer(int id)
{
    snprintf(title_buf, sizeof(title_buf), "%s", lay_name[id]);
    kb_r = 1;
    kb_c = 0;
    kb_shift = 0;
    title_layer = id;
    title_obj = 0;
    mode = MODE_TITLE;
}

/* the same keyboard, for the text of a bubble or a text object; here Shift stays on until it is pressed again */
static int pan_sel;
static void title_open_obj(int id)
{
    snprintf(title_buf, sizeof(title_buf), "%s", lay_obj[id].text);
    kb_r = 1;
    kb_c = 0;
    kb_shift = 1; /* lettering is mostly capitals */
    ed_size = lay_obj[id].size;
    ed_font = lay_obj[id].font;
    if (lay_type[id] == OT_3D) { /* the font of the chosen text body, or else of the first one */
        const Obj *o = &lay_obj[id];
        int f = pan_sel >= 0 && pan_sel < o->nfr && o->fr[pan_sel].n == H3_TEXT ? pan_sel : 0;
        while (f < o->nfr && o->fr[f].n != H3_TEXT) f++;
        ed_font = h3_font(o, f);
    }
    title_layer = id;
    title_obj = 1;
    mode = MODE_TITLE;
}

static void title_done(void)
{
    int n = (int)strlen(title_buf);
    while (n > 0 && (title_buf[n - 1] == ' ' || title_buf[n - 1] == '\n')) title_buf[--n] = 0;
    if (title_layer >= 0) { /* back to the drawing, with the layers panel still open */
        if (title_obj) obj_text_done(title_layer, title_buf, ed_size, ed_font);
        else {
            snprintf(lay_name[title_layer], LAYER_NAME_MAX, "%s", title_buf);
            layers_save();
        }
        title_obj = 0;
        mode = MODE_DRAW;
        dirty_all();
        startup_frames = 3;
        need_present = 1;
        return;
    }
    title_save(book_ids[sel_book], title_buf);
    printf("book %d title: \"%s\"\n", book_ids[sel_book], title_buf);
    fflush(stdout);
    library_scan();
    mode = MODE_LIBRARY;
}

static void title_type(char ch)
{
    char l1[TITLE_MAX], l2[TITLE_MAX];
    int n = (int)strlen(title_buf);
    if (n >= (title_obj ? OBJ_TEXT_MAX : TITLE_MAX) - 1) return;
    if (ch == ' ' && (n == 0 || title_buf[n - 1] == ' ' || title_buf[n - 1] == '\n')) return;
    if (ch == '\n' && n == 0) return;
    title_buf[n] = ch;
    title_buf[n + 1] = 0;
    if (title_obj) return; /* an object's text is broken into lines by the object */
    if (title_layer >= 0) { /* a layer name is one line */
        if (n + 1 >= LAYER_NAME_MAX || text_w(font_small, title_buf) > LAYER_NAME_W) title_buf[n] = 0;
        return;
    }
    if (!title_wrap(title_buf, l1, l2)) title_buf[n] = 0; /* no room left on the two lines */
}

static void kb_press(int r, int c)
{
    int n = (int)strlen(title_buf);
    if (r < 4) {
        char ch = kb_char(r, c);
        if (kb_shift || (title_layer >= 0 && !title_obj)) ch = (char)toupper((unsigned char)ch); /* layer names are capitals only */
        title_type(ch);
        if (!title_obj) kb_shift = 0; /* Shift is for one letter */
    } else {
        if (title_obj) { /* one more key in this row: the line break */
            if (c == 2) { title_type('\n'); return; }
            if (c > 2) c--;
        }
        if (c == 0) { if (title_layer < 0 || title_obj) kb_shift = !kb_shift; }
        else if (c == 1) title_type(' ');
        else if (c == 2) { if (n > 0) title_buf[n - 1] = 0; }
        else title_done();
    }
}

/* the pen touched the screen at x, y */
static void kb_tap(float x, float y)
{
    for (int i = 0; title_obj && i < 6 + LETTER_FAMILIES; i++) {
        SDL_Rect q = ed_rect(i);
        if (x < q.x || x >= q.x + q.w || y < q.y || y >= q.y + q.h) continue;
        if (i == 0) ed_size_step(-1);
        else if (i == 2) ed_size_step(1);
        else if (i >= 6) ed_font = (i - 6) * 3 + ed_font % 3; /* the font, in the style that is set */
        else if (i >= 3) ed_font = ed_font / 3 * 3 + (i - 3); /* the style, in the font it is in */
        ui_dirty = 1;
        return;
    }
    for (int r = 0; r < 5; r++)
        for (int c = 0; c < (r < 4 ? kb_cols() : kb_nwide()); c++) {
            SDL_Rect q = kb_rect(r, c);
            if (x >= q.x && x < q.x + q.w && y >= q.y && y < q.y + q.h) {
                kb_r = r;
                kb_c = c;
                kb_press(r, c);
                ui_dirty = 1;
                return;
            }
        }
}

static void title_button(int b)
{
    int n = (int)strlen(title_buf);
    int cols = kb_r < 4 ? kb_cols() : kb_nwide();
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  if (kb_c > 0) kb_c--; break;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if (kb_c < cols - 1) kb_c++; break;
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
        if (kb_r == 4) { kb_r = 3; kb_c = kb_c * kb_cols() / kb_nwide() + 1; }
        else if (kb_r > 0) kb_r--;
        break;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        if (kb_r == 3) { kb_r = 4; kb_c = kb_c * kb_nwide() / kb_cols(); }
        else if (kb_r < 3) kb_r++;
        break;
    case SDL_CONTROLLER_BUTTON_A: kb_press(kb_r, kb_c); break;
    case SDL_CONTROLLER_BUTTON_B: if (n > 0) title_buf[n - 1] = 0; break;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: if (title_obj) ed_size_step(-1); break;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: if (title_obj) ed_size_step(1); break;
    case SDL_CONTROLLER_BUTTON_X: if (title_obj) ed_font = (ed_font + 1) % LETTER_FONTS; break; /* through all fonts and their styles */
    case SDL_CONTROLLER_BUTTON_Y:
    case SDL_CONTROLLER_BUTTON_START: title_done(); break;
    default: break;
    }
}

/* a controller button in the library or in a book */
/* ---------- export: a page or a whole book as a PDF ---------- */

/*
 * The PDF holds the page as it is stored: lines, filled outlines, letters
 * and tones are shapes there too, so it stays sharp at any size. The page
 * is first turned into the pieces the screen renderer uses (at a very fine
 * scale), and those pieces are written out as PDF drawing commands:
 *  - a layer is a group of its own, so the eraser only acts on its layer;
 *  - an eraser line becomes a mask over everything drawn before it;
 *  - a tone is a pattern that repeats, or (the fading ones) its dots;
 *  - ink that lets the paper show through is a group painted in one go.
 */
#define EXP_Z 50.0f        /* pieces are made at this many units per mm */
#define EXP_N 32768        /* and on a canvas this large, so nothing is left out as "off screen" */
#define PT (72.0f / 25.4f) /* PDF units per mm */
#define PDF_W (PAGE_W_MM * PT)
#define PDF_H (PAGE_H_MM * PT)

typedef struct { char *d; size_t n, cap; } Buf;

static void buf_put(Buf *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2 + 4096;
        b->d = realloc(b->d, b->cap);
        if (!b->d) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    memcpy(b->d + b->n, s, n);
    b->n += n;
    b->d[b->n] = 0;
}
static void buf_s(Buf *b, const char *s) { buf_put(b, s, strlen(s)); }
static void buf_f(Buf *b, const char *fmt, ...)
{
    char t[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    if (n > 0) buf_put(b, t, (size_t)(n < (int)sizeof(t) ? n : (int)sizeof(t) - 1));
}
/* a number with two decimals at most, and a space */
static void buf_n(Buf *b, float v)
{
    char t[24];
    long k = lroundf(v * 100.0f);
    int n = 0;
    if (k < 0) { t[n++] = '-'; k = -k; }
    n += snprintf(t + n, sizeof(t) - (size_t)n, "%ld", k / 100);
    if (k % 100) {
        t[n++] = '.';
        t[n++] = (char)('0' + (k % 100) / 10);
        if (k % 10) t[n++] = (char)('0' + k % 10);
    }
    t[n++] = ' ';
    buf_put(b, t, (size_t)n);
}

static FILE *pdf_fp;
static long *pdf_off;
static int pdf_nobj, pdf_cap;
static int pdf_pat_dict;                 /* the list of tone patterns, shared by all pages */
static struct { float pitch, dens; int id; } pdf_pat[64];
static int pdf_npat;
static Buf pdf_xo, pdf_gs;               /* this page's groups and graphics states, by name */
static Buf pdf_sh;                       /* and its blends */
static int pdf_res, pdf_alpha[257], pdf_ngs;

static int pdf_new(void)
{
    if (pdf_nobj + 1 >= pdf_cap) {
        pdf_cap = pdf_cap ? pdf_cap * 2 : 1024;
        pdf_off = realloc(pdf_off, (size_t)pdf_cap * sizeof(long));
        if (!pdf_off) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    pdf_off[++pdf_nobj] = 0;
    return pdf_nobj;
}
static void pdf_obj(int id, const char *body)
{
    pdf_off[id] = ftell(pdf_fp);
    fprintf(pdf_fp, "%d 0 obj\n%s\nendobj\n", id, body);
}
/* an object with a stream of drawing commands, packed */
static void pdf_stream(int id, const char *dict, const Buf *c)
{
    int zn = 0;
    unsigned char *z = c->n ? stbi_zlib_compress((unsigned char *)c->d, (int)c->n, &zn, 8) : NULL;
    pdf_off[id] = ftell(pdf_fp);
    if (z) {
        fprintf(pdf_fp, "%d 0 obj\n<< %s /Filter /FlateDecode /Length %d >>\nstream\n", id, dict, zn);
        fwrite(z, 1, (size_t)zn, pdf_fp);
        free(z);
    } else {
        fprintf(pdf_fp, "%d 0 obj\n<< %s /Length %d >>\nstream\n", id, dict, (int)c->n);
        if (c->n) fwrite(c->d, 1, c->n, pdf_fp);
    }
    fprintf(pdf_fp, "\nendstream\nendobj\n");
}
/* drawing commands as a group of their own (a "form"); returns its number and empties the commands */
static int pdf_form(Buf *c, int gray)
{
    char dict[256];
    int id = pdf_new();
    snprintf(dict, sizeof(dict), "/Type /XObject /Subtype /Form /BBox [0 0 %.2f %.2f] /Group << /S /Transparency /I true /CS %s >> /Resources %d 0 R",
             PDF_W, PDF_H, gray ? "/DeviceGray" : "/DeviceRGB", pdf_res);
    pdf_stream(id, dict, c);
    buf_f(&pdf_xo, "/F%d %d 0 R ", id, id);
    c->n = 0;
    return id;
}

static inline float ex_x(float sx) { return ((sx - EXP_N * 0.5f) / EXP_Z + PAGE_W_MM * 0.5f) * PT; }
static inline float ex_y(float sy) { return PDF_H - ((sy - EXP_N * 0.5f) / EXP_Z + PAGE_H_MM * 0.5f) * PT; }
static inline float ex_r(float r) { return r / EXP_Z * PT; }

static void pdf_circle(Buf *b, float x, float y, float r)
{
    float k = r * 0.5522848f;
    buf_n(b, x + r); buf_n(b, y); buf_s(b, "m ");
    buf_n(b, x + r); buf_n(b, y + k); buf_n(b, x + k); buf_n(b, y + r); buf_n(b, x); buf_n(b, y + r); buf_s(b, "c ");
    buf_n(b, x - k); buf_n(b, y + r); buf_n(b, x - r); buf_n(b, y + k); buf_n(b, x - r); buf_n(b, y); buf_s(b, "c ");
    buf_n(b, x - r); buf_n(b, y - k); buf_n(b, x - k); buf_n(b, y - r); buf_n(b, x); buf_n(b, y - r); buf_s(b, "c ");
    buf_n(b, x + r); buf_n(b, y - k); buf_n(b, x + k); buf_n(b, y - r); buf_n(b, x + r); buf_n(b, y); buf_s(b, "c h\n");
}

/* a piece of line whose width changes along it, as an outline: its two round ends and the part between,
   all running the same way round so that together they fill as one shape */
static void pdf_capsule(Buf *b, const Seg *g, int first)
{
    float ax = ex_x(g->ax), ay = ex_y(g->ay), bx = ex_x(g->bx), by = ex_y(g->by), ra = ex_r(g->ra), rb = ex_r(g->rb);
    float dx = bx - ax, dy = by - ay, len = sqrtf(dx * dx + dy * dy);
    if (first) pdf_circle(b, ax, ay, ra);
    if (len < 0.005f) return;
    pdf_circle(b, bx, by, rb);
    float nx = -dy / len, ny = dx / len;
    float q[8] = { ax + nx * ra, ay + ny * ra, ax - nx * ra, ay - ny * ra, bx - nx * rb, by - ny * rb, bx + nx * rb, by + ny * rb };
    float area = 0;
    for (int i = 0; i < 4; i++) { int j = (i + 1) & 3; area += q[2 * i] * q[2 * j + 1] - q[2 * j] * q[2 * i + 1]; }
    for (int i = 0; i < 4; i++) {
        int k = area >= 0 ? i : 3 - i; /* the circles run anticlockwise */
        buf_n(b, q[2 * k]); buf_n(b, q[2 * k + 1]); buf_s(b, i ? "l " : "m ");
    }
    buf_s(b, "h\n");
}

static void pdf_poly(Buf *b, const Seg *g)
{
    for (int i = 0; i < g->poly_n; i++) {
        buf_n(b, ex_x(g->poly[2 * i])); buf_n(b, ex_y(g->poly[2 * i + 1])); buf_s(b, i ? "l " : "m ");
        if ((i & 7) == 7) buf_s(b, "\n");
    }
    buf_s(b, "h\n");
}

static inline int tone_wrap(int i, int w);

/* a tone as a pattern that repeats; returns its number */
static int pdf_pattern(float pitch_code, float dens)
{
    for (int i = 0; i < pdf_npat; i++)
        if (pdf_pat[i].pitch == pitch_code && pdf_pat[i].dens == dens) return pdf_pat[i].id;
    Seg g;
    memset(&g, 0, sizeof(g));
    seg_tone(&g, pitch_code, dens, 0, 0);
    float p = g.tone_pitch, w = p, h = p, rc = 1, rs = 0;
    Buf c = { 0 };
    switch (g.tone_kind) {
    case 0: { /* dots on a grid turned by 45 degrees */
        float s = p * 1.41421356f;
        w = h = s;
        pdf_circle(&c, 0, 0, g.tone_r); pdf_circle(&c, s, 0, g.tone_r); pdf_circle(&c, 0, s, g.tone_r);
        pdf_circle(&c, s, s, g.tone_r); pdf_circle(&c, s * 0.5f, s * 0.5f, g.tone_r);
        buf_s(&c, "f\n");
        break;
    }
    case 3: { /* crossed lines */
        float s = p * 1.41421356f;
        w = h = s;
        buf_n(&c, p * dens * 0.5f); buf_s(&c, "w\n");
        for (int k = 0; k < 3; k++) {
            buf_n(&c, -s); buf_n(&c, k * s + s); buf_s(&c, "m "); buf_n(&c, k * s + s); buf_n(&c, -s); buf_s(&c, "l ");
            buf_n(&c, -s); buf_n(&c, -k * s); buf_s(&c, "m "); buf_n(&c, 2 * s); buf_n(&c, 3 * s - k * s); buf_s(&c, "l\n");
        }
        buf_s(&c, "S\n");
        break;
    }
    case 4: { /* patches of lines; the grid of patches is turned */
        float sp = p / 6.0f, dg = p / 4.0f;
        w = h = 16 * p;
        rc = 0.93969f; rs = 0.34202f;
        buf_n(&c, sp * dens); buf_s(&c, "w\n");
        for (int cj = 0; cj < 16; cj++)
            for (int ci = 0; ci < 16; ci++) {
                int k = (ci + 2 * cj + (int)(tone_hash(ci, cj) & 1)) & 3;
                float x = ci * p, y = cj * p;
                buf_s(&c, "q "); buf_n(&c, x); buf_n(&c, y); buf_n(&c, p); buf_n(&c, p); buf_s(&c, "re W n\n");
                for (int m = -4; m <= 8; m++) {
                    if (k == 0) { if (m < 0 || m > 6) continue; buf_n(&c, x + m * sp); buf_n(&c, y); buf_s(&c, "m "); buf_n(&c, x + m * sp); buf_n(&c, y + p); }
                    else if (k == 2) { if (m < 0 || m > 6) continue; buf_n(&c, x); buf_n(&c, y + m * sp); buf_s(&c, "m "); buf_n(&c, x + p); buf_n(&c, y + m * sp); }
                    else if (k == 1) { buf_n(&c, x + m * dg); buf_n(&c, y); buf_s(&c, "m "); buf_n(&c, x + m * dg - p); buf_n(&c, y + p); }
                    else { buf_n(&c, x + m * dg); buf_n(&c, y); buf_s(&c, "m "); buf_n(&c, x + m * dg + p); buf_n(&c, y + p); }
                    buf_s(&c, "l\n");
                }
                buf_s(&c, "S Q\n");
            }
        break;
    }
    case 5: { /* rope */
        float sp = p * 0.32f;
        w = sp; h = 2 * p;
        buf_n(&c, sp * dens); buf_s(&c, "w\n");
        for (int j = 0; j < 2; j++) {
            float lean = j ? 0.6f : -0.6f;
            buf_s(&c, "q 0 "); buf_n(&c, j * p); buf_n(&c, sp); buf_n(&c, p); buf_s(&c, "re W n\n");
            for (int m = -3; m <= 4; m++) { /* x = m sp - lean (y - j p) */
                buf_n(&c, m * sp); buf_n(&c, j * p); buf_s(&c, "m "); buf_n(&c, m * sp - lean * p); buf_n(&c, j * p + p); buf_s(&c, "l\n");
            }
            buf_s(&c, "S Q\n");
        }
        break;
    }
    case 6: { /* sparkles */
        w = h = 16 * p;
        Buf dots = { 0 };
        for (int cj = 0; cj < 16; cj++)
            for (int ci = 0; ci < 16; ci++) {
                uint32_t hh = tone_hash(ci, cj);
                float r1 = (hh & 0xff) / 255.0f, r2 = ((hh >> 8) & 0xff) / 255.0f, r3 = ((hh >> 16) & 0xff) / 255.0f;
                if ((hh >> 24) & 3) {
                    float R = p * (0.14f + 0.30f * r1), room = p * 0.5f - R;
                    float mx = (ci + 0.5f) * p + (r2 * 2 - 1) * room, my = (cj + 0.5f) * p + (r3 * 2 - 1) * room;
                    for (int i = 0; i < 32; i++) { /* the points of the star are where one of the two is 0 */
                        float th = i * 6.2831853f / 32, co = cosf(th), si = sinf(th);
                        buf_n(&c, mx + (co < 0 ? -1 : 1) * R * co * co * co * co);
                        buf_n(&c, my + (si < 0 ? -1 : 1) * R * si * si * si * si);
                        buf_s(&c, i ? "l " : "m ");
                    }
                    buf_s(&c, "h\n");
                }
                hh = tone_hash(ci + 7919, cj - 104729);
                if (hh & 1) {
                    float r = p * 0.035f, room = p * 0.5f - r;
                    pdf_circle(&dots, (ci + 0.5f) * p + (((hh >> 8) & 0xff) / 127.5f - 1) * room,
                               (cj + 0.5f) * p + (((hh >> 16) & 0xff) / 127.5f - 1) * room, r);
                }
            }
        buf_s(&c, "f\n");
        if (dots.n) { buf_put(&c, dots.d, dots.n); buf_s(&c, "f\n"); }
        free(dots.d);
        break;
    }
    case 7: { /* bubbles: rings, and some small ones filled */
        w = h = 16 * p;
        Buf full = { 0 };
        buf_s(&c, "0.18 w\n");
        for (int cj = 0; cj < 16; cj++)
            for (int ci = 0; ci < 16; ci++) {
                uint32_t hh = tone_hash(ci, cj);
                float r1 = (hh & 0xff) / 255.0f, r2 = ((hh >> 8) & 0xff) / 255.0f, r3 = ((hh >> 16) & 0xff) / 255.0f;
                float R = p * (0.10f + 0.34f * r1 * r1), room = p * 0.5f - R - 0.1f;
                float mx = (ci + 0.5f) * p + (r2 * 2 - 1) * room, my = (cj + 0.5f) * p + (r3 * 2 - 1) * room;
                if (((hh >> 24) & 7) == 0) pdf_circle(&full, mx, my, R * 0.5f);
                else pdf_circle(&c, mx, my, R);
            }
        buf_s(&c, "S\n");
        if (full.n) { buf_put(&c, full.d, full.n); buf_s(&c, "f\n"); }
        free(full.d);
        break;
    }
    default: { /* splatter */
        w = h = 96 * p;
        for (int lvl = 0; lvl < 2; lvl++) {
            float s = lvl ? p * 6.0f : p;
            int n = lvl ? 16 : 96;
            for (int cj = 0; cj < n; cj++)
                for (int ci = 0; ci < n; ci++) {
                    uint32_t hh = tone_hash(ci + lvl * 31337, cj);
                    if (((hh >> 24) & 0xff) > (lvl ? 110u : 120u)) continue;
                    float r1 = (hh & 0xff) / 255.0f, r2 = ((hh >> 8) & 0xff) / 255.0f, r3 = ((hh >> 16) & 0xff) / 255.0f;
                    float r = s * (lvl ? 0.07f + 0.17f * r1 * r1 : 0.05f + 0.33f * r1 * r1 * r1), room = s * 0.5f - r;
                    pdf_circle(&c, (ci + 0.5f) * s + (r2 * 2 - 1) * room, (cj + 0.5f) * s + (r3 * 2 - 1) * room, r);
                }
        }
        buf_s(&c, "f\n");
        break;
    }
    }
    /* the pattern is given in mm with y downwards, as on the page; its grid may be turned (rc, rs) */
    char dict[320];
    int id = pdf_new();
    snprintf(dict, sizeof(dict), "/Type /Pattern /PatternType 1 /PaintType 2 /TilingType 1 /BBox [0 0 %.4f %.4f] /XStep %.4f /YStep %.4f "
             "/Resources << >> /Matrix [%.5f %.5f %.5f %.5f 0 %.3f]", w, h, w, h, PT * rc, -PT * rs, -PT * rs, -PT * rc, PDF_H);
    pdf_stream(id, dict, &c);
    free(c.d);
    if (pdf_npat < 64) { pdf_pat[pdf_npat].pitch = pitch_code; pdf_pat[pdf_npat].dens = dens; pdf_pat[pdf_npat++].id = id; }
    return id;
}

/* the cut-outs of a stroke as a window: what is drawn after this shows only where they allow it */
static void pdf_clip(Buf *b, const Seg *g)
{
    const float *c = polybuf + g->clip_off;
    for (int i = 0; i + 2 <= g->clip_len;) {
        int n = (int)c[i + 1];
        if (c[i] != 0) buf_f(b, "0 0 %.2f %.2f re\n", PDF_W, PDF_H); /* all of the page but the shape */
        for (int k = 0; k < n; k++) {
            buf_n(b, ex_x(c[i + 2 + 2 * k])); buf_n(b, ex_y(c[i + 3 + 2 * k])); buf_s(b, k ? "l " : "m ");
            if ((k & 7) == 7) buf_s(b, "\n");
        }
        buf_s(b, "h W* n\n");
        i += 2 + 2 * n;
    }
}

/* a filled shape with a blend: the shape as a window, and behind it the blend as the PDF knows it (a "shading"),
   which stays smooth at any size. Where the opacity changes along it, a second one in grey serves as its mask. */
static void pdf_grad(Buf *out, const Seg *g)
{
    float x0 = ex_x(g->gax), y0 = ex_y(g->gay), x1 = ex_x(g->gax + g->gdx), y1 = ex_y(g->gay + g->gdy);
    float rr = sqrtf((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
    char co[160], body[512];
    if (g->grad == 1) snprintf(co, sizeof(co), "/ShadingType 2 /Coords [%.3f %.3f %.3f %.3f]", x0, y0, x1, y1);
    else snprintf(co, sizeof(co), "/ShadingType 3 /Coords [%.3f %.3f 0 %.3f %.3f %.3f]", x0, y0, x0, y0, rr < 0.01f ? 0.01f : rr);
    int sc = pdf_new();
    snprintf(body, sizeof(body), "<< %s /ColorSpace /DeviceRGB /Extend [true true] /Function << /FunctionType 2 /Domain [0 1] /N 1 "
             "/C0 [%.4f %.4f %.4f] /C1 [%.4f %.4f %.4f] >> >>", co,
             ((g->color >> 16) & 0xff) / 255.0f, ((g->color >> 8) & 0xff) / 255.0f, (g->color & 0xff) / 255.0f,
             ((g->color2 >> 16) & 0xff) / 255.0f, ((g->color2 >> 8) & 0xff) / 255.0f, (g->color2 & 0xff) / 255.0f);
    pdf_obj(sc, body);
    buf_f(&pdf_sh, "/Sh%d %d 0 R ", sc, sc);
    buf_s(out, "q\n");
    if (g->clip_len) pdf_clip(out, g);
    if (g->alpha == g->alpha2) {
        if (g->alpha < 256) { buf_f(out, "/GA%d gs\n", g->alpha); pdf_alpha[g->alpha] = 1; }
    } else {
        Buf m = { 0 };
        int sa = pdf_new();
        snprintf(body, sizeof(body), "<< %s /ColorSpace /DeviceGray /Extend [true true] /Function << /FunctionType 2 /Domain [0 1] /N 1 "
                 "/C0 [%.4f] /C1 [%.4f] >> >>", co, g->alpha / 256.0f, g->alpha2 / 256.0f);
        pdf_obj(sa, body);
        buf_f(&pdf_sh, "/Sh%d %d 0 R ", sa, sa);
        buf_f(&m, "/Sh%d sh\n", sa);
        int mf = pdf_form(&m, 1);
        free(m.d);
        buf_f(&pdf_gs, "/GM%d << /SMask << /S /Luminosity /G %d 0 R >> >> ", ++pdf_ngs, mf);
        buf_f(out, "/GM%d gs\n", pdf_ngs);
    }
    pdf_poly(out, g);
    buf_f(out, "W n\n/Sh%d sh\nQ\n", sc);
}

/*
 * A line of the pencil. Its darkness changes along it, which a line of a PDF cannot do, so it is given as a mask:
 * the line drawn piece by piece in grey, the darker the harder the pencil was pressed, and the colour laid over the
 * place of the line through that mask.
 */
static void pdf_pencil(Buf *out, int i, int j, float pitch_code)
{
    const Seg *g0 = &segs[i];
    float r = ((g0->color >> 16) & 0xff) / 255.0f, gr = ((g0->color >> 8) & 0xff) / 255.0f, bl = (g0->color & 0xff) / 255.0f;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, lw = -1, lg = -1;
    Buf m = { 0 };
    buf_f(&m, "0 g 0 0 %.2f %.2f re f 1 J 1 j\n", PDF_W, PDF_H);
    for (int k = i; k < j; k++) {
        const Seg *g = &segs[k];
        float gray = 0.5f * (g->pa + g->pb);
        if (g->poly_n) { /* a four-cornered piece of a flat tip: filled in that grey */
            buf_f(&m, "%.3f g ", gray);
            for (int v = 0; v < g->poly_n; v++) {
                float px = ex_x(g->poly[2 * v]), py = ex_y(g->poly[2 * v + 1]);
                if (px - 1 < x0) x0 = px - 1;
                if (py - 1 < y0) y0 = py - 1;
                if (px + 1 > x1) x1 = px + 1;
                if (py + 1 > y1) y1 = py + 1;
                buf_n(&m, px); buf_n(&m, py); buf_s(&m, v ? "l " : "m ");
            }
            buf_s(&m, "h f\n");
            continue;
        }
        float ax = ex_x(g->ax), ay = ex_y(g->ay), bx = ex_x(g->bx), by = ex_y(g->by), wd = ex_r(g->ra + g->rb), rr = wd * 0.5f + 1;
        if ((ax < bx ? ax : bx) - rr < x0) x0 = (ax < bx ? ax : bx) - rr;
        if ((ay < by ? ay : by) - rr < y0) y0 = (ay < by ? ay : by) - rr;
        if ((ax > bx ? ax : bx) + rr > x1) x1 = (ax > bx ? ax : bx) + rr;
        if ((ay > by ? ay : by) + rr > y1) y1 = (ay > by ? ay : by) + rr;
        if (fabsf(gray - lg) >= 0.002f) { buf_f(&m, "%.3f G ", gray); lg = gray; }
        if (fabsf(wd - lw) >= 0.002f) { buf_f(&m, "%.3f w ", wd); lw = wd; }
        if (g->ax == g->bx && g->ay == g->by) bx += 0.01f; /* a dot */
        buf_n(&m, ax); buf_n(&m, ay); buf_s(&m, "m "); buf_n(&m, bx); buf_n(&m, by); buf_s(&m, "l S\n");
    }
    int mf = pdf_form(&m, 1);
    free(m.d);
    buf_f(&pdf_gs, "/GM%d << /SMask << /S /Luminosity /G %d 0 R >> >> ", ++pdf_ngs, mf);
    buf_s(out, "q\n");
    if (g0->clip_len) pdf_clip(out, g0);
    buf_f(out, "/GM%d gs\n", pdf_ngs);
    if (g0->alpha < 256) { buf_f(out, "/GA%d gs\n", g0->alpha); pdf_alpha[g0->alpha] = 1; }
    if (g0->tone_pitch > 0 && g0->tone_kind != 1 && g0->tone_kind != 2) { /* (a tone: as a picture of its own, see pdf_plain) */
        Buf tb = { 0 };
        buf_f(&tb, "/CsP cs %.3f %.3f %.3f /P%d scn %.2f %.2f %.2f %.2f re f\n", r, gr, bl, pdf_pattern(pitch_code, g0->tone_density), x0, y0, x1 - x0, y1 - y0);
        int tf = pdf_form(&tb, 0);
        free(tb.d);
        buf_f(out, "/F%d Do\nQ\n", tf);
        return;
    }
    buf_f(out, "%.3f %.3f %.3f rg\n", r, gr, bl);
    buf_f(out, "%.2f %.2f %.2f %.2f re f\nQ\n", x0, y0, x1 - x0, y1 - y0);
}

/*
 * Lines of a tone that lie over each other (or one that crosses itself) print the same dots, and the place gets no
 * darker: so it is in the program. In a PDF each piece would be painted by itself, and a viewer that shows the dots
 * as grey from far lays grey on grey. So such lines are drawn in plain white into a mask (pdf_plain), where one over
 * the other changes nothing, and the tone is laid through that mask once.
 */
static int pdf_plain;
static int seg_tone_plain(const Seg *g) /* a piece of a line of a tone that repeats, fully opaque */
{
    return g->tone_pitch > 0 && g->tone_kind != 1 && g->tone_kind != 2 && g->alpha >= 256 && !g->pencil && !g->img && !g->grad && !g->erase && !g->mod;
}

/* one stroke, fill or part of an object: the pieces i..j-1, which are laid down as one */
static void pdf_group(Buf *out, int i, int j, float pitch_code)
{
    const Seg *g0 = &segs[i];
    if (pdf_plain) { /* into a mask: its shape alone, white */
        Buf *b = out;
        buf_s(b, "q 1 J 1 j 1 g 1 G\n");
        if (g0->clip_len) pdf_clip(b, g0);
        float lw = -1;
        for (int k = i; k < j; k++) {
            const Seg *g = &segs[k];
            if (g->poly_n) { pdf_poly(b, g); buf_s(b, "f\n"); continue; }
            float wd = ex_r(g->ra + g->rb), bx = ex_x(g->bx), by = ex_y(g->by);
            float big = g->ra > g->rb ? g->ra : g->rb, small = g->ra > g->rb ? g->rb : g->ra;
            if (big - small > 0.10f * big) { pdf_capsule(b, g, 1); buf_s(b, "f\n"); continue; } /* it tapers: as an outline */
            if (fabsf(wd - lw) >= 0.002f) { buf_f(b, "%.3f w ", wd); lw = wd; }
            if (g->ax == g->bx && g->ay == g->by) bx += 0.01f; /* a dot */
            buf_n(b, ex_x(g->ax)); buf_n(b, ex_y(g->ay)); buf_s(b, "m "); buf_n(b, bx); buf_n(b, by); buf_s(b, "l S\n");
        }
        buf_s(b, "Q\n");
        return;
    }
    if (g0->pencil && !g0->img) { pdf_pencil(out, i, j, pitch_code); return; }
    if (g0->grad && g0->poly_n && j == i + 1) { pdf_grad(out, g0); return; }
    float r = ((g0->color >> 16) & 0xff) / 255.0f, gr = ((g0->color >> 8) & 0xff) / 255.0f, bl = (g0->color & 0xff) / 255.0f;
    int fading = g0->tone_pitch > 0 && (g0->tone_kind == 1 || g0->tone_kind == 2);
    int pattern = g0->tone_pitch > 0 && !fading;
    int both = 0; /* a fading shape made of filled shapes and of lines too: it is laid down in two goes, which overlap */
    for (int k = i, np = 0, nl = 0; fading && k < j; k++) { if (segs[k].poly_n) np = 1; else nl = 1; both = np && nl; }
    int grouped = g0->alpha < 256 && j - i > 1 && (!fading || both); /* overlapping pieces must not show through each other */
    Buf t = { 0 }, *b = grouped ? &t : out;
    buf_s(b, "q 1 J 1 j\n");
    if (g0->clip_len) pdf_clip(b, g0);
    if (g0->alpha < 256 && !grouped) buf_f(b, "/GA%d gs\n", g0->alpha);
    if (g0->alpha < 256) pdf_alpha[g0->alpha] = 1;
    if (pattern) {
        int pid = pdf_pattern(pitch_code, g0->tone_density);
        buf_f(b, "/CsP cs %.3f %.3f %.3f /P%d scn /CsP CS %.3f %.3f %.3f /P%d SCN\n", r, gr, bl, pid, r, gr, bl, pid);
    } else buf_f(b, "%.3f %.3f %.3f rg %.3f %.3f %.3f RG\n", r, gr, bl, r, gr, bl);
    if (fading) {
        /* the shape as a window, and behind it rows of dots that grow smaller down (or up) the shape */
        /* (the filled shapes are one window and the lines another: in one, where a line runs the other way round
           than the shape it lies on, the two would cancel each other and leave a gap) */
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        Buf wp = { 0 }, wl = { 0 }, dots = { 0 }, *bb = b;
        for (int k = i; k < j; k++) {
            const Seg *g = &segs[k];
            if (g->poly_n) pdf_poly(&wp, g);
            else pdf_capsule(&wl, g, k == i || segs[k - 1].poly_n || segs[k - 1].bx != g->ax || segs[k - 1].by != g->ay);
            float m0 = (g->x0 - EXP_N * 0.5f) / EXP_Z + PAGE_W_MM * 0.5f, m1 = (g->x1 - EXP_N * 0.5f) / EXP_Z + PAGE_W_MM * 0.5f;
            float n0 = (g->y0 - EXP_N * 0.5f) / EXP_Z + PAGE_H_MM * 0.5f, n1 = (g->y1 - EXP_N * 0.5f) / EXP_Z + PAGE_H_MM * 0.5f;
            if (m0 < x0) x0 = m0;
            if (n0 < y0) y0 = n0;
            if (m1 > x1) x1 = m1;
            if (n1 > y1) y1 = n1;
        }
        b = &dots;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > PAGE_W_MM) x1 = PAGE_W_MM;
        if (y1 > PAGE_H_MM) y1 = PAGE_H_MM;
        float p = g0->tone_pitch, s = p * 1.41421356f, hs = s * 0.5f;
        for (int row = (int)floorf(y0 / hs) - 1; row * hs <= y1 + hs; row++) {
            float my = row * hs, u = g0->gy1 > g0->gy0 ? (my - g0->gy0) / (g0->gy1 - g0->gy0) : 0;
            u = u < 0 ? 0 : u > 1 ? 1 : u;
            float dens = g0->tone_density * (g0->tone_kind == 1 ? 1 - u : u);
            if (dens < 0.004f) continue;
            float rad = p * sqrtf(dens / 3.14159265f), off = (row & 1) ? hs : 0, Y = PDF_H - my * PT;
            buf_n(b, 2 * rad * PT); buf_s(b, "w\n");
            int n = 0;
            for (int col = (int)floorf((x0 - off) / s) - 1; col * s + off <= x1 + s; col++) {
                float X = (col * s + off) * PT;
                buf_n(b, X); buf_n(b, Y); buf_s(b, "m "); buf_n(b, X + 0.01f); buf_n(b, Y); buf_s(b, "l ");
                if ((++n & 7) == 0) buf_s(b, "\n");
            }
            buf_s(b, "S\n");
        }
        b = bb;
        for (int go = 0; go < 2; go++) {
            Buf *w = go ? &wl : &wp;
            if (!w->n || !dots.n) continue;
            buf_s(b, "q\n");
            buf_put(b, w->d, w->n);
            buf_s(b, "W n\n");
            buf_put(b, dots.d, dots.n);
            buf_s(b, "Q\n");
        }
        free(wp.d); free(wl.d); free(dots.d);
    } else {
        Buf fill = { 0 };
        float lw = -1;
        int open = 0; /* a line of even width that is being continued */
        for (int k = i; k < j; k++) {
            const Seg *g = &segs[k];
            if (g->poly_n) { /* (a line still open is drawn first: it must not become part of the shape) */
                if (open) { buf_s(b, "S\n"); open = 0; }
                pdf_poly(b, g); buf_s(b, "f\n");
                continue;
            }
            float big = g->ra > g->rb ? g->ra : g->rb, small = g->ra > g->rb ? g->rb : g->ra;
            if (big - small > 0.10f * big) { /* it tapers: as an outline */
                pdf_capsule(&fill, g, 1);
                if (open) { buf_s(b, "S\n"); open = 0; }
                continue;
            }
            float wd = ex_r(g->ra + g->rb); /* its width: twice the mean of the two ends */
            int joins = open && fabsf(wd - lw) < 0.002f && segs[k - 1].bx == g->ax && segs[k - 1].by == g->ay;
            if (!joins) {
                if (open) buf_s(b, "S\n");
                if (fabsf(wd - lw) >= 0.002f) { buf_f(b, "%.3f w ", wd); lw = wd; }
                buf_n(b, ex_x(g->ax)); buf_n(b, ex_y(g->ay)); buf_s(b, "m ");
            }
            float bx = ex_x(g->bx), by = ex_y(g->by);
            if (g->ax == g->bx && g->ay == g->by) bx += 0.01f; /* a dot */
            buf_n(b, bx); buf_n(b, by); buf_s(b, "l ");
            open = 1;
        }
        if (open) buf_s(b, "S\n");
        if (fill.n) { buf_put(b, fill.d, fill.n); buf_s(b, "f\n"); }
        free(fill.d);
    }
    buf_s(b, "Q\n");
    if (grouped) {
        int f = pdf_form(&t, 0);
        buf_f(out, "q /GA%d gs /F%d Do Q\n", g0->alpha, f);
        free(t.d);
    }
}

/*
 * A layer with softening or dragging lines cannot go into a PDF as lines and shapes: it goes in as a picture,
 * clear where the layer holds nothing. The other layers of the page stay what they are.
 */
static float pdf_img_dpi = 300; /* how fine: set by the export */
static int pdf_layer_image(int id); /* returns the number of the picture's object, or 0 */

/* the page that is loaded, as a page of the PDF; returns the number of the page object.
   Without a parent (0) it becomes a picture ("form") of its own size instead, to be placed on a sheet. */
static int pdf_page(int parent)
{
    int limg[MAX_LAYERS] = { 0 };
    for (int z = 0; z < lay_n; z++) { /* first the layers that go in as pictures: making them takes the renderer */
        int id = lay_order[z], any = 0;
        if (!lay_vis[id] || (lay_type[id] && lay_type[id] != OT_IMAGE)) continue;
        any = lay_type[id] == OT_IMAGE; /* a picture brought in goes in as a picture */
        for (int i = 0; i < nstrokes && !any; i++) any = strokes[i].layer == id && stroke_mod(&strokes[i]);
        if (any) limg[id] = pdf_layer_image(id);
    }
    int ocw = CW, och = CH;
    CW = CH = EXP_N;
    rv = (View){ EXP_Z, PAGE_W_MM * 0.5f, PAGE_H_MM * 0.5f, 0, 1, 0 };
    min_radius_px = 0;
    seg_pdf = 1;
    build_segs(nstrokes);
    seg_pdf = 0;
    CW = ocw;
    CH = och;

    pdf_res = pdf_new();
    pdf_xo.n = pdf_gs.n = pdf_sh.n = 0;
    pdf_ngs = 0;
    memset(pdf_alpha, 0, sizeof(pdf_alpha));
    for (int i = 0; i < MAX_LAYERS; i++)
        if (limg[i]) buf_f(&pdf_xo, "/Im%d %d 0 R ", limg[i], limg[i]);
    Buf page = { 0 }, mask = { 0 };
    Buf gb[GRP_DEPTH];                /* what is drawn: the layer first, then the groups still open, one in the other */
    int gg[GRP_DEPTH] = { 0 }, gany[GRP_DEPTH] = { 0 }, gt = 0, glast[256];
    memset(gb, 0, sizeof(gb));
/* a group is done: it is placed, as one picture, in what it lies on */
#define PDF_GRP_DOWN() do { \
        if (gany[gt]) { int f_ = pdf_form(&gb[gt], 0); buf_f(&gb[gt - 1], "/F%d Do\n", f_); gany[gt - 1] = 1; } \
        gb[gt].n = 0; gany[gt] = 0; gt--; } while (0)
    buf_f(&page, "q 0 0 %.2f %.2f re W n %.3f %.3f %.3f rg 0 0 %.2f %.2f re f\n", PDF_W, PDF_H, ((PAPER_RGB >> 16) & 0xff) / 255.0f,
          ((PAPER_RGB >> 8) & 0xff) / 255.0f, (PAPER_RGB & 0xff) / 255.0f, PDF_W, PDF_H); /* the paper (hidden: white) */
    for (int z = 0; z < job_nz; z++) { /* layer by layer, from the bottom */
        if (job_z_id[z] < MAX_LAYERS && limg[job_z_id[z]]) { /* this one is a picture, laid over the whole page */
            buf_s(&page, "q ");
            if (job_z_op[z] < 255) {
                buf_f(&pdf_gs, "/GL%d << /ca %.4f /CA %.4f >> ", ++pdf_ngs, job_z_op[z] / 255.0f, job_z_op[z] / 255.0f);
                buf_f(&page, "/GL%d gs ", pdf_ngs);
            }
            buf_f(&page, "%.2f 0 0 %.2f 0 0 cm /Im%d Do Q\n", PDF_W, PDF_H, limg[job_z_id[z]]);
            continue;
        }
        gb[0].n = 0;
        gany[0] = 0;
        memset(glast, -1, sizeof(glast));
        for (int i = job_z0[z]; i < job_z1[z]; i++) glast[job_z_grp[z] ? segs[i].grp & 255 : 0] = i;
        for (int i = job_z0[z]; i < job_z1[z];) {
            int j = i, grp = job_z_grp[z] ? segs[i].grp & 255 : 0;
            while (gt > 0 && (gg[gt] > grp || glast[gg[gt]] < i)) PDF_GRP_DOWN();
            if (grp > gg[gt] && gt < GRP_DEPTH - 1) { gg[++gt] = grp; gb[gt].n = 0; gany[gt] = 0; }
            Buf *c = &gb[gt]; /* an eraser line reaches no further than this */
            while (j < job_z1[z] && segs[j].sid == segs[i].sid) j++;
            if (segs[i].mod) { i = j; continue; } /* (its picture could not be made: then it is left out) */
            if (!segs[i].erase) {
                /* the tone as it is stored: with the kind of its pattern in it */
                float code = segs[i].tone_pitch > 0 ? segs[i].tone_kind * 10.0f + segs[i].tone_pitch : 0;
                if (seg_tone_plain(&segs[i])) { /* and the lines of the same tone that follow it: together, through a mask */
                    int e = j;
                    while (e < job_z1[z] && seg_tone_plain(&segs[e]) && segs[e].color == segs[i].color && segs[e].tone_pitch == segs[i].tone_pitch &&
                           segs[e].tone_kind == segs[i].tone_kind && segs[e].tone_density == segs[i].tone_density &&
                           (!job_z_grp[z] || (segs[e].grp & 255) == grp)) e++;
                    if (e - i > 1) {
                        mask.n = 0;
                        buf_f(&mask, "0 g 0 0 %.2f %.2f re f\n", PDF_W, PDF_H);
                        pdf_plain = 1;
                        for (int a = i, b2; a < e; a = b2) {
                            for (b2 = a; b2 < e && segs[b2].sid == segs[a].sid; b2++) ;
                            pdf_group(&mask, a, b2, code);
                        }
                        pdf_plain = 0;
                        int m = pdf_form(&mask, 1);
                        uint32_t col = segs[i].color;
                        /* the tone over the whole page as a picture of its own, and that through the mask (a viewer
                           or two will not lay a pattern through a mask directly) */
                        buf_f(&mask, "/CsP cs %.3f %.3f %.3f /P%d scn 0 0 %.2f %.2f re f\n", ((col >> 16) & 0xff) / 255.0f,
                              ((col >> 8) & 0xff) / 255.0f, (col & 0xff) / 255.0f, pdf_pattern(code, segs[i].tone_density), PDF_W, PDF_H);
                        int tf = pdf_form(&mask, 0);
                        buf_f(&pdf_gs, "/GM%d << /SMask << /S /Luminosity /G %d 0 R >> >> ", ++pdf_ngs, m);
                        buf_f(c, "q /GM%d gs /F%d Do Q\n", pdf_ngs, tf);
                        gany[gt] = 1;
                        i = e;
                        continue;
                    }
                }
                pdf_group(c, i, j, code);
                gany[gt] = 1;
                i = j;
                continue;
            }
            /* eraser lines, as many as follow each other: a mask (white = stays) over all that is there so far */
            while (j < job_z1[z] && segs[j].erase && (!job_z_grp[z] || segs[j].grp == segs[i].grp)) j++;
            if (gany[gt]) {
                mask.n = 0;
                buf_f(&mask, "1 g 0 0 %.2f %.2f re f 0 g 0 G 1 J 1 j\n", PDF_W, PDF_H);
                int inq = 0;
                for (int k = i; k < j; k++) {
                    const Seg *g = &segs[k];
                    float bx = ex_x(g->bx), by = ex_y(g->by);
                    if (k == i || g->sid != segs[k - 1].sid) { /* an eraser line that was cut rubs only where it is left */
                        if (inq) buf_s(&mask, "Q\n");
                        inq = g->clip_len > 0;
                        if (inq) { buf_s(&mask, "q\n"); pdf_clip(&mask, g); }
                    }
                    if (g->poly_n) { pdf_poly(&mask, g); buf_s(&mask, "f\n"); continue; } /* the eraser's lasso */
                    if (g->ax == g->bx && g->ay == g->by) bx += 0.01f;
                    buf_f(&mask, "%.3f w ", ex_r(g->ra + g->rb));
                    buf_n(&mask, ex_x(g->ax)); buf_n(&mask, ex_y(g->ay)); buf_s(&mask, "m "); buf_n(&mask, bx); buf_n(&mask, by); buf_s(&mask, "l S\n");
                }
                if (inq) buf_s(&mask, "Q\n");
                int before = pdf_form(c, 0), m = pdf_form(&mask, 1);
                buf_f(&pdf_gs, "/GM%d << /SMask << /S /Luminosity /G %d 0 R >> >> ", ++pdf_ngs, m);
                buf_f(c, "q /GM%d gs /F%d Do Q\n", pdf_ngs, before);
            }
            i = j;
        }
        while (gt > 0) PDF_GRP_DOWN();
        if (!gany[0]) continue;
        int f = pdf_form(&gb[0], 0);
        if (job_z_op[z] < 255) { /* the layer as a whole, see-through */
            buf_f(&pdf_gs, "/GL%d << /ca %.4f /CA %.4f >> ", ++pdf_ngs, job_z_op[z] / 255.0f, job_z_op[z] / 255.0f);
            buf_f(&page, "q /GL%d gs /F%d Do Q\n", pdf_ngs, f);
        } else buf_f(&page, "/F%d Do\n", f);
    }
    buf_s(&page, "Q\n");
    int content = pdf_new(), id = parent ? pdf_new() : content;
    if (parent) pdf_stream(content, "", &page);
    else {
        char dict[256];
        snprintf(dict, sizeof(dict), "/Type /XObject /Subtype /Form /BBox [0 0 %.2f %.2f] /Group << /S /Transparency /I true /CS /DeviceRGB >> /Resources %d 0 R",
                 PDF_W, PDF_H, pdf_res);
        pdf_stream(content, dict, &page);
    }
    Buf res = { 0 };
    buf_s(&res, "<< /XObject << ");
    if (pdf_xo.n) buf_put(&res, pdf_xo.d, pdf_xo.n);
    buf_s(&res, ">> /ExtGState << ");
    if (pdf_gs.n) buf_put(&res, pdf_gs.d, pdf_gs.n);
    for (int a = 0; a < 256; a++)
        if (pdf_alpha[a]) buf_f(&res, "/GA%d << /ca %.4f /CA %.4f >> ", a, a / 256.0f, a / 256.0f);
    buf_s(&res, ">> /Shading << ");
    if (pdf_sh.n) buf_put(&res, pdf_sh.d, pdf_sh.n);
    buf_f(&res, ">> /Pattern %d 0 R /ColorSpace << /CsP [/Pattern /DeviceRGB] >> >>", pdf_pat_dict);
    pdf_obj(pdf_res, res.d);
    if (parent) {
        char body[320];
        snprintf(body, sizeof(body), "<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %.2f %.2f] /Contents %d 0 R /Resources %d 0 R "
                 "/Group << /S /Transparency /CS /DeviceRGB >> >>", parent, PDF_W, PDF_H, content, pdf_res);
        pdf_obj(id, body);
    }
    free(page.d); free(mask.d);
    for (int i = 0; i < GRP_DEPTH; i++) free(gb[i].d);
    free(res.d);
    return id;
}

static char export_msg[900]; /* what the last export did, shown at the bottom of the library */
/* What is said is a window over the list. While work is going on it shows how
   far that is: busy_msg says what is being done, busy_done of busy_all pages are through. */
static char busy_msg[200];
static int busy_done, busy_all;
static float busy_frac; /* of the page in hand */
static int busy_slide;  /* the bar runs, for there is no end to show */
static Uint32 busy_last;
static void busy_begin(void);
static void busy_step(int done, int all);
static void busy_end(void);
static void busy_part(float f); /* so much of the page in hand is through */
static void busy_spin(void);       /* no end is known (the net, a pile of files): the bar runs */
static void msg_draw(void);
static int shot_pending;

/* ---------- a QR code, for an address to be opened on a phone ---------- */

/*
 * The smallest kind that holds a web address of up to 42 letters: version 3
 * (29 x 29 squares), error correction level M. qr[y][x] is 1 where a square
 * is dark. Returns 0 if the text is too long.
 */
#define QR_N 29
static uint8_t qr[QR_N][QR_N], qr_fn[QR_N][QR_N]; /* qr_fn: squares that are not data (corners, timing lines ...) */

static int qr_mul(int x, int y)
{
    int z = 0;
    for (int i = 7; i >= 0; i--) {
        z = (z << 1) ^ ((z >> 7) * 0x11D);
        z ^= ((y >> i) & 1) * x;
    }
    return z & 0xff;
}

static void qr_set(int x, int y, int dark) { qr[y][x] = (uint8_t)(dark != 0); qr_fn[y][x] = 1; }

static void qr_format(int mask)
{
    int data = mask, rem = data; /* level M is 0 in the two bits above the mask */
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = ((data << 10) | rem) ^ 0x5412;
    for (int i = 0; i <= 5; i++) qr_set(8, i, (bits >> i) & 1);
    qr_set(8, 7, (bits >> 6) & 1);
    qr_set(8, 8, (bits >> 7) & 1);
    qr_set(7, 8, (bits >> 8) & 1);
    for (int i = 9; i < 15; i++) qr_set(14 - i, 8, (bits >> i) & 1);
    for (int i = 0; i < 8; i++) qr_set(QR_N - 1 - i, 8, (bits >> i) & 1);
    for (int i = 8; i < 15; i++) qr_set(8, QR_N - 15 + i, (bits >> i) & 1);
    qr_set(8, QR_N - 8, 1);
}

static int qr_masked(int mask, int x, int y)
{
    switch (mask) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}

static int qr_make(const char *text)
{
    enum { DATA = 44, ECC = 26 };
    uint8_t cw[DATA + ECC], div[ECC], base[QR_N][QR_N];
    int len = (int)strlen(text), n = 0;
    if (len > DATA - 2) return 0;
    /* the data: "bytes follow", how many, the bytes, an end mark, then filler */
    memset(cw, 0, sizeof(cw));
    cw[n++] = (uint8_t)(0x40 | (len >> 4));
    cw[n] = (uint8_t)(len << 4);
    for (int i = 0; i < len; i++) {
        cw[n++] |= (uint8_t)((unsigned char)text[i] >> 4);
        cw[n] = (uint8_t)((unsigned char)text[i] << 4);
    }
    n++;
    for (int k = 0; n < DATA; k++) cw[n++] = (k & 1) ? 0x11 : 0xEC;
    /* the check bytes (Reed-Solomon) */
    memset(div, 0, sizeof(div));
    div[ECC - 1] = 1;
    for (int i = 0, root = 1; i < ECC; i++) {
        for (int j = 0; j < ECC; j++) {
            div[j] = (uint8_t)qr_mul(div[j], root);
            if (j + 1 < ECC) div[j] ^= div[j + 1];
        }
        root = qr_mul(root, 2);
    }
    uint8_t *ec = cw + DATA;
    for (int i = 0; i < DATA; i++) {
        int f = cw[i] ^ ec[0];
        memmove(ec, ec + 1, ECC - 1);
        ec[ECC - 1] = 0;
        for (int j = 0; j < ECC; j++) ec[j] ^= (uint8_t)qr_mul(div[j], f);
    }
    /* the fixed parts: timing lines, the three corner squares, the small square, room for the format */
    memset(qr, 0, sizeof(qr));
    memset(qr_fn, 0, sizeof(qr_fn));
    for (int i = 0; i < QR_N; i++) { qr_set(6, i, i % 2 == 0); qr_set(i, 6, i % 2 == 0); }
    const int cx[3] = { 3, QR_N - 4, 3 }, cy[3] = { 3, 3, QR_N - 4 };
    for (int c = 0; c < 3; c++)
        for (int dy = -4; dy <= 4; dy++)
            for (int dx = -4; dx <= 4; dx++) {
                int d = abs(dx) > abs(dy) ? abs(dx) : abs(dy), x = cx[c] + dx, y = cy[c] + dy;
                if (x >= 0 && x < QR_N && y >= 0 && y < QR_N) qr_set(x, y, d != 2 && d != 4);
            }
    for (int dy = -2; dy <= 2; dy++)
        for (int dx = -2; dx <= 2; dx++) qr_set(22 + dx, 22 + dy, (abs(dx) > abs(dy) ? abs(dx) : abs(dy)) != 1);
    qr_format(0);
    /* the data, in a zigzag from the bottom right */
    int bit = 0;
    for (int right = QR_N - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < QR_N; vert++)
            for (int j = 0; j < 2; j++) {
                int x = right - j, up = ((right + 1) & 2) == 0, y = up ? QR_N - 1 - vert : vert;
                if (qr_fn[y][x] || bit >= (DATA + ECC) * 8) continue;
                qr[y][x] = (cw[bit >> 3] >> (7 - (bit & 7))) & 1;
                bit++;
            }
    }
    /* of the eight ways to flip squares, the one with the fewest long runs and the most even mix */
    memcpy(base, qr, sizeof(qr));
    int best = 0, best_score = 1 << 30;
    for (int m = 0; m < 9; m++) {
        int mask = m < 8 ? m : best, score = 0, dark = 0;
        memcpy(qr, base, sizeof(qr));
        for (int y = 0; y < QR_N; y++)
            for (int x = 0; x < QR_N; x++)
                if (!qr_fn[y][x] && qr_masked(mask, x, y)) qr[y][x] ^= 1;
        qr_format(mask);
        if (m == 8) break;
        for (int y = 0; y < QR_N; y++) {
            int run = 1, runv = 1;
            for (int x = 1; x < QR_N; x++) {
                run = qr[y][x] == qr[y][x - 1] ? run + 1 : 1;
                runv = qr[x][y] == qr[x - 1][y] ? runv + 1 : 1;
                if (run == 5) score += 3; else if (run > 5) score++;
                if (runv == 5) score += 3; else if (runv > 5) score++;
            }
            for (int x = 0; x < QR_N; x++) dark += qr[y][x];
        }
        score += abs(dark * 100 / (QR_N * QR_N) - 50) * 2;
        if (score < best_score) { best_score = score; best = mask; }
    }
    return 1;
}

/* ---------- Google Drive: exports are sent there ---------- */

/*
 * The device has no browser, so the Google account is connected the way a
 * television does it: the program asks Google for a short code and shows it;
 * the user opens google.com/device on a phone (the QR code leads there),
 * types the code and agrees. Meanwhile the program keeps asking Google
 * whether that has happened, and then receives a token it can keep.
 * The token only reaches files this program has uploaded itself.
 *
 * Two files next to the program:
 *   gdrive_client.txt  the program's identity at Google: client id, client secret (two lines)
 *   gdrive_token.txt   written here once connected: the token, the Drive folder
 * Without the first, nothing of this is offered. The talking to Google is
 * done by the curl program that comes with the device.
 */
static char gd_dir[200], gd_id[200], gd_secret[120];
static char gd_refresh[700], gd_folder[160], gd_access[2600];
static Uint32 gd_access_until;
static int gd_loaded;

/* may this go between quotes in a file of settings for curl? */
static int gd_safe(const char *s)
{
    if (!s[0]) return 0;
    for (; *s; s++)
        if ((unsigned char)*s < 0x21 || (unsigned char)*s > 0x7e || *s == '"' || *s == '\\' || *s == '\'') return 0;
    return 1;
}

static void gd_line(FILE *f, char *out, size_t n)
{
    out[0] = 0;
    if (!f || !fgets(out, (int)n, f)) { out[0] = 0; return; }
    out[strcspn(out, "\r\n")] = 0;
    if (!gd_safe(out)) out[0] = 0;
}

/* is sending to Google Drive possible at all (is the program's identity there)? */
static int gd_setup(void)
{
    const char *where[] = { ".", "/mnt/SDCARD/Apps/Mangaka", "app" };
    if (gd_loaded) return gd_id[0] != 0;
    gd_loaded = 1;
    for (int i = 0; i < 3 && !gd_id[0]; i++) {
        char p[300];
        snprintf(p, sizeof(p), "%s/gdrive_client.txt", where[i]);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        gd_line(f, gd_id, sizeof(gd_id));
        gd_line(f, gd_secret, sizeof(gd_secret));
        fclose(f);
        if (!gd_secret[0]) gd_id[0] = 0;
        if (gd_id[0]) snprintf(gd_dir, sizeof(gd_dir), "%s", where[i]);
    }
    if (!gd_id[0]) return 0;
    char p[300];
    snprintf(p, sizeof(p), "%s/gdrive_token.txt", gd_dir);
    FILE *f = fopen(p, "r");
    if (f) {
        gd_line(f, gd_refresh, sizeof(gd_refresh));
        gd_line(f, gd_folder, sizeof(gd_folder));
        fclose(f);
    }
    return 1;
}

static void gd_save(void)
{
    char p[300];
    snprintf(p, sizeof(p), "%s/gdrive_token.txt", gd_dir);
    if (!gd_refresh[0]) { unlink(p); return; }
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "%s\n%s\n", gd_refresh, gd_folder);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

/*
 * One request to Google. What to ask is given as settings for curl (one per
 * line), which are put in a file so that nothing passes through a shell.
 * The answer comes back in out, and the number of the HTTP status is returned
 * (0: no connection).
 */
#define GD_CFG "/tmp/mangadraw_net.cfg"
#define GD_HDR "/tmp/mangadraw_hdr.txt"
static int gd_call(const char *settings, int seconds, char *out, size_t n)
{
    char ca[300];
    out[0] = 0;
    int fd = open(GD_CFG, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); return 0; }
    snprintf(ca, sizeof(ca), "%s/cacert.pem", gd_dir);
    fprintf(f, "silent\nmax-time = %d\nconnect-timeout = 12\nwrite-out = \"\\nHTTP=%%{http_code}\"\n", seconds);
    if (access(ca, R_OK) == 0) fprintf(f, "cacert = \"%s\"\n", ca);
    fputs(settings, f);
    fclose(f);
    FILE *p = popen("curl -K " GD_CFG " 2>/dev/null", "r");
    size_t k = 0;
    if (p) { /* while it is under way the window stays alive: its bar runs */
        int pfd = fileno(p);
        char part[4096];
        for (;;) {
            fd_set rd;
            struct timeval tv = { 0, 100000 };
            FD_ZERO(&rd);
            FD_SET(pfd, &rd);
            int got = select(pfd + 1, &rd, NULL, NULL, &tv);
            if (got == 0) { busy_spin(); continue; }
            if (got < 0) { if (errno == EINTR) continue; break; }
            ssize_t r = read(pfd, part, sizeof(part));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            for (ssize_t i = 0; i < r && k + 1 < n; i++) out[k++] = part[i]; /* what does not fit is let go */
        }
        pclose(p);
    }
    out[k] = 0;
    unlink(GD_CFG);
    char *h = NULL;
    for (char *q = out; (q = strstr(q, "\nHTTP=")) != NULL; q++) h = q; /* the last one is curl's */
    if (!h) return 0;
    int code = atoi(h + 6);
    *h = 0;
    return code;
}

/* the text that belongs to a name in an answer in JSON; 0 if it is not there */
static int gd_json(const char *js, const char *key, char *out, size_t n)
{
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(js, pat);
    out[0] = 0;
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    size_t k = 0;
    if (*p == '"') {
        for (p++; *p && *p != '"' && k + 1 < n; p++) {
            if (*p == '\\' && p[1]) p++;
            out[k++] = *p;
        }
    } else {
        while (*p && *p != ',' && *p != '}' && *p != '\n' && *p != ' ' && k + 1 < n) out[k++] = *p++;
    }
    out[k] = 0;
    return k > 0;
}

/* ----- connecting: the screen with the code ----- */

enum { LINK_OFF, LINK_WAIT, LINK_DONE, LINK_FAILED };
static int link_state, link_back, link_declined, link_interval;
static char link_code[40], link_url[80], link_device[400], link_note[160];
static Uint32 link_next, link_until;

static void link_open(void)
{
    static char ans[6000];
    char set[900], v[40];
    link_back = mode;
    mode = MODE_LINK;
    link_state = LINK_FAILED;
    link_code[0] = 0;
    snprintf(set, sizeof(set), "url = \"https://oauth2.googleapis.com/device/code\"\n"
             "data = \"client_id=%s&scope=https%%3A%%2F%%2Fwww.googleapis.com%%2Fauth%%2Fdrive.file\"\n", gd_id);
    int code = gd_call(set, 25, ans, sizeof(ans));
    if (code != 200 || !gd_json(ans, "device_code", link_device, sizeof(link_device)) || !gd_safe(link_device) ||
        !gd_json(ans, "user_code", link_code, sizeof(link_code))) {
        printf("google: no code (%d) %.200s\n", code, ans);
        fflush(stdout);
        snprintf(link_note, sizeof(link_note), code ? "Google did not answer as expected (%d)." : "No connection. Is the Wi-Fi on?", code);
        return;
    }
    if (!gd_json(ans, "verification_url", link_url, sizeof(link_url))) snprintf(link_url, sizeof(link_url), "https://www.google.com/device");
    link_interval = gd_json(ans, "interval", v, sizeof(v)) ? atoi(v) : 5;
    if (link_interval < 2) link_interval = 5;
    int life = gd_json(ans, "expires_in", v, sizeof(v)) ? atoi(v) : 1800;
    link_until = SDL_GetTicks() + (Uint32)life * 1000u;
    link_next = SDL_GetTicks() + (Uint32)link_interval * 1000u;
    link_state = LINK_WAIT;
    link_note[0] = 0;
    if (!qr_make(link_url)) memset(qr, 0, sizeof(qr));
}

/* called again and again while the screen shows: has the user agreed yet? Returns 1 if the screen changed */
static int link_tick(void)
{
    static char ans[8000];
    char set[1600], err[60];
    if (link_state != LINK_WAIT || (Sint32)(SDL_GetTicks() - link_next) < 0) return 0;
    if ((Sint32)(SDL_GetTicks() - link_until) > 0) {
        link_state = LINK_FAILED;
        snprintf(link_note, sizeof(link_note), bar_w ? "The code is no longer valid." : "The code is no longer valid. Press A for a new one.");
        return 1;
    }
    snprintf(set, sizeof(set), "url = \"https://oauth2.googleapis.com/token\"\n"
             "data = \"client_id=%s&client_secret=%s&device_code=%s&grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code\"\n",
             gd_id, gd_secret, link_device);
    int code = gd_call(set, 20, ans, sizeof(ans));
    link_next = SDL_GetTicks() + (Uint32)link_interval * 1000u;
    if (code == 200 && gd_json(ans, "refresh_token", gd_refresh, sizeof(gd_refresh)) && gd_safe(gd_refresh)) {
        char v[40];
        if (gd_json(ans, "access_token", gd_access, sizeof(gd_access)) && gd_safe(gd_access))
            gd_access_until = SDL_GetTicks() + (Uint32)((gd_json(ans, "expires_in", v, sizeof(v)) ? atoi(v) : 3000) - 120) * 1000u;
        else gd_access[0] = 0;
        gd_folder[0] = 0;
        gd_save();
        link_state = LINK_DONE;
        snprintf(link_note, sizeof(link_note), "Connected. Exports now go to the folder MangaDraw in your Google Drive.");
        return 1;
    }
    gd_refresh[0] = 0;
    gd_json(ans, "error", err, sizeof(err));
    if (code == 0 || strcmp(err, "authorization_pending") == 0) return 0; /* not yet (or the net was away for a moment) */
    if (strcmp(err, "slow_down") == 0) { link_interval += 5; return 0; }
    printf("google: connecting failed (%d) %.200s\n", code, ans);
    fflush(stdout);
    link_state = LINK_FAILED;
    snprintf(link_note, sizeof(link_note), "%s%s", strcmp(err, "access_denied") == 0 ? "Access was not given." : "That did not work.",
             bar_w ? "" : " Press A to try again.");
    return 1;
}

static void link_button(int b)
{
    ui_dirty = 1;
    if (b == SDL_CONTROLLER_BUTTON_A && link_state == LINK_FAILED) { link_open(); return; }
    if (b == SDL_CONTROLLER_BUTTON_B || (b == SDL_CONTROLLER_BUTTON_A && link_state == LINK_DONE)) {
        if (link_state != LINK_DONE) link_declined = 1; /* not asked again until the program is started anew */
        link_state = LINK_OFF;
        mode = link_back;
    }
}

/* ----- sending a file ----- */

/* a token to act with, fresh enough; 0 if there is none to be had */
static int gd_token(void)
{
    static char ans[8000];
    char set[1400], v[40];
    if (!gd_refresh[0]) return 0;
    if (gd_access[0] && (Sint32)(gd_access_until - SDL_GetTicks()) > 0) return 1;
    snprintf(set, sizeof(set), "url = \"https://oauth2.googleapis.com/token\"\n"
             "data = \"client_id=%s&client_secret=%s&refresh_token=%s&grant_type=refresh_token\"\n", gd_id, gd_secret, gd_refresh);
    int code = gd_call(set, 25, ans, sizeof(ans));
    if (code == 200 && gd_json(ans, "access_token", gd_access, sizeof(gd_access)) && gd_safe(gd_access)) {
        gd_access_until = SDL_GetTicks() + (Uint32)((gd_json(ans, "expires_in", v, sizeof(v)) ? atoi(v) : 3000) - 120) * 1000u;
        return 1;
    }
    gd_access[0] = 0;
    if (code == 400 || code == 401) { /* the connection was taken back at Google: it has to be made again */
        printf("google: the token is no longer accepted (%d) %.200s\n", code, ans);
        gd_refresh[0] = 0;
        gd_save();
    }
    return 0;
}

/* the first "id" in a list of files that Google answered with */
static int gd_first_id(const char *ans, char *out, size_t n)
{
    const char *p = strstr(ans, "\"files\"");
    return p && gd_json(p, "id", out, n) && gd_safe(out);
}

/* sends a file to the folder MangaDraw (made if it is not there), in place of one of the same name. 1 sent, -1 not */
static int gd_upload(const char *path, const char *name)
{
    static char ans[12000];
    char set[5000], id[160], loc[1200];
    Uint32 t0 = SDL_GetTicks();
    size_t nl = strlen(name);
    const char *mime = nl > 4 && strcmp(name + nl - 4, ".png") == 0 ? "image/png" : nl > 4 && strcmp(name + nl - 4, ".zip") == 0 ? "application/zip" : "application/pdf";
    if (!gd_safe(path) || !gd_safe(name)) return -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!gd_token()) return -1;
        if (!gd_folder[0]) { /* the folder: the one this program made before, or a new one */
            snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files?q=name%%3D%%27MangaDraw%%27%%20and%%20mimeType%%3D%%27application%%2Fvnd.google-apps.folder%%27"
                     "%%20and%%20trashed%%3Dfalse&fields=files(id)\"\nheader = \"Authorization: Bearer %s\"\n", gd_access);
            if (gd_call(set, 30, ans, sizeof(ans)) != 200) return -1;
            if (!gd_first_id(ans, gd_folder, sizeof(gd_folder))) {
                snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files?fields=id\"\nheader = \"Authorization: Bearer %s\"\n"
                         "header = \"Content-Type: application/json\"\n"
                         "data = \"{\\\"name\\\":\\\"MangaDraw\\\",\\\"mimeType\\\":\\\"application/vnd.google-apps.folder\\\"}\"\n", gd_access);
                if (gd_call(set, 30, ans, sizeof(ans)) != 200 || !gd_json(ans, "id", gd_folder, sizeof(gd_folder)) || !gd_safe(gd_folder)) {
                    gd_folder[0] = 0;
                    return -1;
                }
            }
            gd_save();
        }
        /* is a file of this name there already? Then it is replaced */
        snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files?q=name%%3D%%27%s%%27%%20and%%20%%27%s%%27%%20in%%20parents%%20and%%20trashed%%3Dfalse&fields=files(id)\"\n"
                 "header = \"Authorization: Bearer %s\"\n", name, gd_folder, gd_access);
        int code = gd_call(set, 30, ans, sizeof(ans));
        if (code != 200) return -1;
        int have = gd_first_id(ans, id, sizeof(id));
        /* tell Google a file is coming; it answers with the address to send it to */
        if (have) snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/upload/drive/v3/files/%s?uploadType=resumable\"\nrequest = \"PATCH\"\n"
                           "header = \"Authorization: Bearer %s\"\nheader = \"Content-Type: application/json; charset=UTF-8\"\n"
                           "header = \"X-Upload-Content-Type: %s\"\ndata = \"{}\"\ndump-header = \"" GD_HDR "\"\n", id, gd_access, mime);
        else snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/upload/drive/v3/files?uploadType=resumable\"\n"
                      "header = \"Authorization: Bearer %s\"\nheader = \"Content-Type: application/json; charset=UTF-8\"\n"
                      "header = \"X-Upload-Content-Type: %s\"\n"
                      "data = \"{\\\"name\\\":\\\"%s\\\",\\\"parents\\\":[\\\"%s\\\"]}\"\ndump-header = \"" GD_HDR "\"\n", gd_access, mime, name, gd_folder);
        unlink(GD_HDR);
        code = gd_call(set, 30, ans, sizeof(ans));
        loc[0] = 0;
        FILE *h = fopen(GD_HDR, "r");
        if (h) {
            char line[1400];
            while (fgets(line, sizeof(line), h))
                if (strncasecmp(line, "location:", 9) == 0) {
                    char *v = line + 9;
                    while (*v == ' ') v++;
                    v[strcspn(v, "\r\n")] = 0;
                    snprintf(loc, sizeof(loc), "%s", v);
                }
            fclose(h);
            unlink(GD_HDR);
        }
        if (code == 404 && attempt == 0) { gd_folder[0] = 0; continue; } /* the folder was removed at Google: make it anew */
        if (code != 200 || !gd_safe(loc)) { printf("google: upload not begun (%d) %.200s\n", code, ans); return -1; }
        snprintf(set, sizeof(set), "url = \"%s\"\nupload-file = \"%s\"\nheader = \"Content-Type: %s\"\n", loc, path, mime);
        code = gd_call(set, 900, ans, sizeof(ans));
        printf("upload: %s -> %d, %u ms\n", name, code, (unsigned)(SDL_GetTicks() - t0));
        fflush(stdout);
        return code == 200 || code == 201 ? 1 : -1;
    }
    return -1;
}

/*
 * The mini manga: the first eight pages of a book on one A4 sheet on its side, placed so that the sheet, cut along the
 * line in its middle and folded along the others, becomes a booklet of eight pages. Seen with the sheet lying flat:
 *
 *      7   6   5   4      (these four stand on their heads)
 *      8   1   2   3
 *
 * form[i], w[i] and h[i] are the pictures of the pages and their sizes in points; returns the number of the page object.
 */
#define MINI_PAGES 8
static int pdf_mini(int parent, const int *form, const float *w, const float *h, int n)
{
    static const signed char at[MINI_PAGES][3] = { /* column, row from the bottom, upside down */
        { 1, 0, 0 }, { 2, 0, 0 }, { 3, 0, 0 }, { 3, 1, 1 }, { 2, 1, 1 }, { 1, 1, 1 }, { 0, 1, 1 }, { 0, 0, 0 } };
    const float sheet_w = 297.0f * PT, sheet_h = 210.0f * PT, cw = sheet_w / 4, ch = sheet_h / 2;
    Buf c = { 0 }, xo = { 0 };
    buf_f(&c, "1 g 0 0 %.2f %.2f re f\n", sheet_w, sheet_h);
    for (int i = 0; i < n && i < MINI_PAGES; i++) {
        float s = cw / w[i] < ch / h[i] ? cw / w[i] : ch / h[i]; /* as large as its place allows, in the middle of it */
        float x0 = at[i][0] * cw + (cw - s * w[i]) * 0.5f, y0 = at[i][1] * ch + (ch - s * h[i]) * 0.5f;
        if (at[i][2]) buf_f(&c, "q %.5f 0 0 %.5f %.3f %.3f cm /M%d Do Q\n", -s, -s, x0 + s * w[i], y0 + s * h[i], i);
        else buf_f(&c, "q %.5f 0 0 %.5f %.3f %.3f cm /M%d Do Q\n", s, s, x0, y0, i);
        buf_f(&xo, "/M%d %d 0 R ", i, form[i]);
    }
    /* hairlines: the cut in the middle as a full line, the folds as dashes */
    buf_f(&c, "0.45 G 0.28 w [] 0 d %.2f %.2f m %.2f %.2f l S\n", cw, ch, 3 * cw, ch);
    buf_f(&c, "[4 3] 0 d 0 %.2f m %.2f %.2f l S %.2f %.2f m %.2f %.2f l S\n", ch, cw, ch, 3 * cw, ch, sheet_w, ch);
    for (int k = 1; k < 4; k++) buf_f(&c, "%.2f 0 m %.2f %.2f l S\n", k * cw, k * cw, sheet_h);
    int content = pdf_new(), id = pdf_new();
    pdf_stream(content, "", &c);
    Buf body = { 0 };
    buf_f(&body, "<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %.2f %.2f] /Contents %d 0 R /Resources << /XObject << %s>> >> "
          "/Group << /S /Transparency /CS /DeviceRGB >> >>", parent, sheet_w, sheet_h, content, xo.d ? xo.d : "");
    pdf_obj(id, body.d);
    free(c.d); free(xo.d); free(body.d);
    return id;
}

/* pages of a book (their numbers, n of them) into one PDF; the name of the file comes from the book's title.
   mini: as a mini manga instead, the first eight of them on one sheet to cut and fold */
/*
 * On an Android tablet an export leaves through Android's own "share" window: there the user picks Google Drive (with
 * the account the tablet has anyway), mail, or whatever else is installed. The files wait in the export folder until
 * the next export, when they are cleared away.
 */
#ifdef __ANDROID__
#include <jni.h>
static char share_list[8192];
static void share_clean(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    share_list[0] = 0;
    if (!d) return;
    while ((e = readdir(d)) != NULL) {
        char p[900];
        if (e->d_name[0] == '.') continue;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        unlink(p);
    }
    closedir(d);
}
static void share_add(const char *path)
{
    size_t l = strlen(share_list);
    if (l + strlen(path) + 2 < sizeof(share_list)) snprintf(share_list + l, sizeof(share_list) - l, "%s\n", path);
}
static int share_send(const char *mime) /* 1: handed to Android */
{
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    jobject act = (jobject)SDL_AndroidGetActivity();
    if (!env || !act || !share_list[0]) return 0;
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetStaticMethodID(env, c, "mangakaShare", "(Ljava/lang/String;Ljava/lang/String;)V");
    int ok = 0;
    if (m) {
        jstring a = (*env)->NewStringUTF(env, share_list), b = (*env)->NewStringUTF(env, mime);
        (*env)->CallStaticVoidMethod(env, c, m, a, b);
        (*env)->DeleteLocalRef(env, a);
        (*env)->DeleteLocalRef(env, b);
        ok = 1;
    }
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ok = 0; }
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, act);
    share_list[0] = 0;
    return ok;
}
#else
static void share_clean(const char *dir) { (void)dir; }
static void share_add(const char *path) { (void)path; }
static int share_send(const char *mime) { (void)mime; return 0; }
#endif

/* dpi: how fine the layers that go in as pictures are; on a sheet of small pages, counted on the sheet */
static void export_pdf(int book, const int *pages, int n, int first_no, int mini, int dpi)
{
    pdf_img_dpi = mini ? dpi * 0.36f : (float)dpi;
    int mform[MINI_PAGES];
    float mw[MINI_PAGES], mh[MINI_PAGES];
    int all = n;
    if (mini && n > MINI_PAGES) n = MINI_PAGES;
    char dir[600], title[TITLE_MAX], name[TITLE_MAX + 8], path[700], tmp[720];
    int k = 0;
    title_load(book, title);
    for (const char *p = title; *p && k < TITLE_MAX - 1; p++)
        name[k++] = isalnum((unsigned char)*p) ? *p : '_';
    name[k] = 0;
    if (!k) snprintf(name, sizeof(name), "book_%04d", book);
    snprintf(dir, sizeof(dir), "%s/export", work());
    mkdir(work(), 0755);
    mkdir(dir, 0755);
    share_clean(dir);
    if (mini) snprintf(path, sizeof(path), "%s/%s_mini.pdf", dir, name);
    else if (first_no > 0) snprintf(path, sizeof(path), "%s/%s_p%02d.pdf", dir, name, first_no);
    else snprintf(path, sizeof(path), "%s/%s.pdf", dir, name);
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    pdf_fp = fopen(tmp, "wb");
    if (!pdf_fp) { snprintf(export_msg, sizeof(export_msg), "Could not write %s", path); return; }
    Uint32 t0 = SDL_GetTicks();
    pdf_nobj = 0;
    pdf_npat = 0;
    fprintf(pdf_fp, "%%PDF-1.4\n%%\xe2\xe3\xcf\xd3\n");
    int catalog = pdf_new(), tree = pdf_new();
    pdf_pat_dict = pdf_new();
    Buf kids = { 0 };
    PageNo pn;
    paper_use(book);
    pn_load(book, &pn);
    for (int i = 0; i < n; i++) {
        busy_step(i, n);
        page_load(book, pages[i]);
        pn_show(&pn, (first_no > 0 ? first_no - 1 : 0) + i); /* a single page keeps the number of its place in the book */
        if (mini) { mform[i] = pdf_page(0); mw[i] = PDF_W; mh[i] = PDF_H; }
        else buf_f(&kids, "%d 0 R ", pdf_page(tree));
        strokes_clear();
    }
    if (mini) buf_f(&kids, "%d 0 R ", pdf_mini(tree, mform, mw, mh, n));
    pn_no = -1;
    page_paper.fmt = -1;
    paper_apply(&page_paper);
    Buf b = { 0 };
    buf_s(&b, "<< ");
    for (int i = 0; i < pdf_npat; i++) buf_f(&b, "/P%d %d 0 R ", pdf_pat[i].id, pdf_pat[i].id);
    buf_s(&b, ">>");
    pdf_obj(pdf_pat_dict, b.d);
    b.n = 0;
    buf_f(&b, "<< /Type /Pages /Count %d /Kids [ %s] >>", mini ? 1 : n, kids.d ? kids.d : "");
    pdf_obj(tree, b.d);
    b.n = 0;
    buf_f(&b, "<< /Type /Catalog /Pages %d 0 R >>", tree);
    pdf_obj(catalog, b.d);
    long xref = ftell(pdf_fp);
    fprintf(pdf_fp, "xref\n0 %d\n0000000000 65535 f \n", pdf_nobj + 1);
    for (int i = 1; i <= pdf_nobj; i++) fprintf(pdf_fp, "%010ld 00000 n \n", pdf_off[i]);
    fprintf(pdf_fp, "trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%ld\n%%%%EOF\n", pdf_nobj + 1, catalog, xref);
    int bad = ferror(pdf_fp);
    fflush(pdf_fp);
    fsync(fileno(pdf_fp));
    long size = ftell(pdf_fp);
    if (fclose(pdf_fp) != 0) bad = 1;
    pdf_fp = NULL;
    free(kids.d); free(b.d);
    if (bad || rename(tmp, path) != 0) { unlink(tmp); snprintf(export_msg, sizeof(export_msg), "Could not write %s", path); return; }
    printf("export: %s, %d pages, %ld bytes, %u ms\n", path, n, size, (unsigned)(SDL_GetTicks() - t0));
    fflush(stdout);
    const char *file = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    int sent = gd_setup() && gd_refresh[0] ? gd_upload(path, file) : 0;
    if (sent > 0) { /* the copy on Google Drive is the export; the one here has done its work */
        unlink(path);
        rmdir(dir); /* goes only if nothing else is in it */
        snprintf(export_msg, sizeof(export_msg), "Sent %s (%ld KB) to Google Drive, folder MangaDraw", file, (size + 1023) / 1024);
    } else if (sent < 0) snprintf(export_msg, sizeof(export_msg), "Not sent, is the Wi-Fi on? Kept as export/%s (%ld KB)", file, (size + 1023) / 1024);
    else if (share_add(path), share_send("application/pdf"))
        snprintf(export_msg, sizeof(export_msg), "Made %s  (%d page%s, %ld KB): choose where it goes", file, n, n == 1 ? "" : "s", (size + 1023) / 1024);
    else snprintf(export_msg, sizeof(export_msg), "Saved %s  (%d page%s, %ld KB)", path, n, n == 1 ? "" : "s", (size + 1023) / 1024);
    if (mini && all > n) { /* a mini manga has eight pages and no more */
        size_t l = strlen(export_msg);
        snprintf(export_msg + l, sizeof(export_msg) - l, "  (pages 1 to %d of %d)", n, all);
    }
}

static void ui_draw(void);
static void present(void);

/* the page numbers of the open book: a small panel over the list of pages */

static void pn_button(int b)
{
    int d = 0;
    ui_dirty = 1;
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP:    if (pn_row > 0) pn_row--; return;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  if (pn_row < (sel_page < npages ? 7 : 5)) pn_row++; return;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  d = -1; break;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
    case SDL_CONTROLLER_BUTTON_A:          d = 1; break;
    case SDL_CONTROLLER_BUTTON_B:
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: pn_open = 0; return;
    default: return;
    }
    if (pn_row < 2) { /* the paper: the small pictures of the pages are made again on it */
        if (pn_row == 0) book_paper.fmt = (book_paper.fmt + d + PAPER_FMTS) % PAPER_FMTS;
        else book_paper.land = !book_paper.land;
        paper_save(cur_book, &book_paper);
        paper_apply(&book_paper);
        book_scan();
        return;
    }
    if (pn_row >= 6) { /* the selected page's own paper: written into its file */
        if (sel_page >= npages) return;
        if (pn_row == 6) pn_page.fmt = (pn_page.fmt + 1 + d + PAPER_FMTS + 1) % (PAPER_FMTS + 1) - 1; /* -1: the book's */
        else if (pn_page.fmt < 0) pn_page = (Paper){ book_paper.fmt, !book_paper.land }; /* the book's, the other way up */
        else pn_page.land = !pn_page.land;
        if (pn_page.fmt < 0) pn_page.land = 0;
        page_load(cur_book, page_ids[sel_page]);
        page_paper = pn_page;
        page_rewrite(cur_book, page_ids[sel_page]);
        strokes_clear();
        page_paper.fmt = -1;
        paper_apply(&page_paper);
        if (thumbs[sel_page]) SDL_DestroyTexture(thumbs[sel_page]);
        thumbs[sel_page] = NULL;
        thumb_done[sel_page] = 0; /* its small picture is made again */
        thumb_miss[sel_page] = 0;
        return;
    }
    PageNo *c = &book_pn;
    if (pn_row == 2) c->on = !c->on;
    if (pn_row == 3) c->pos = (c->pos + d + PN_POS) % PN_POS;
    if (pn_row == 4) c->start = c->start + d < 0 ? 0 : c->start + d > PN_START_MAX ? PN_START_MAX : c->start + d;
    if (pn_row == 5) c->size = (c->size + d + PN_SIZES) % PN_SIZES;
    pn_save(cur_book, c);
}

/*
 * The loaded page as a picture of so many dots per inch. It is made piece by piece, the size of a screen or so,
 * and handed on in strips from the top down, so that the whole picture never has to be held in memory: at 1200
 * dots per inch a page is some 140 million pixels.
 */
typedef int (*StripFn)(void *ctx, const uint32_t *pix, int w, int rows);
/* only: -1 = the page as it is seen, paper and all; else the number of a layer: that layer alone, clear where it holds nothing */
static int strip_alpha; /* 1: the strips are made without ground: every pixel with how opaque it is, its colours as they are */
static int page_strips(float dpi, int only, StripFn fn, void *ctx)
{
    const float zoom = dpi / 25.4f;
    const int w = (int)(PAGE_W_MM * zoom + 0.5f), h = (int)(PAGE_H_MM * zoom + 0.5f), tw = 2048, th = 512;
    uint32_t *strip = malloc((size_t)w * th * 4), *buf = malloc((size_t)tw * th * 4), *lay = malloc((size_t)tw * th * 4);
    uint32_t *dark = strip_alpha && only < 0 ? malloc((size_t)tw * th * 4) : NULL;
    int ok = strip && buf && lay && (dark || !(strip_alpha && only < 0));
    if (ok) {
        int ocw = CW, och = CH, opn = pn_no, vis[MAX_LAYERS];
        uint32_t *all[MAX_BUFS]; /* the layers take turns in one buffer */
        if (only >= 0) pn_no = -1; /* a layer alone: without the page number, which would take its place in the buffer */
        for (int i = 0; i < MAX_BUFS; i++) all[i] = lay;
        memcpy(vis, lay_vis, sizeof(vis));
        for (int i = 0; only >= 0 && i < MAX_LAYERS; i++)
            if (i != only) lay_vis[i] = 0;
        CW = tw;
        CH = th;
        min_radius_px = 0;
        for (int y0 = 0; ok && y0 < h; y0 += th) {
            busy_part((float)y0 / h);
            int rows = h - y0 < th ? h - y0 : th;
            for (int x0 = 0; x0 < w; x0 += tw) {
                int cols = w - x0 < tw ? w - x0 : tw;
                render_sync(buf, all, (View){ zoom, (x0 + tw * 0.5f) / zoom, (y0 + th * 0.5f) / zoom, 0, 1, 0 }, nstrokes);
                if (dark) {
                    /* without ground: the same once more on black. What the two differ by is how much of the ground
                       shows through; what is there on black is the colour, times how opaque it is */
                    paper_force = 1;
                    render_sync(dark, all, (View){ zoom, (x0 + tw * 0.5f) / zoom, (y0 + th * 0.5f) / zoom, 0, 1, 0 }, nstrokes);
                    paper_force = 0;
                    for (size_t i = 0; i < (size_t)tw * rows; i++) {
                        uint32_t l = buf[i], d = dark[i];
                        int dr = (int)((l >> 16) & 0xff) - (int)((d >> 16) & 0xff), dg = (int)((l >> 8) & 0xff) - (int)((d >> 8) & 0xff), db = (int)(l & 0xff) - (int)(d & 0xff);
                        int t = dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db), a = 255 - (t < 0 ? 0 : t);
                        if (a <= 0) { buf[i] = 0; continue; }
                        uint32_t r = ((d >> 16) & 0xff) * 255 / (uint32_t)a, g = ((d >> 8) & 0xff) * 255 / (uint32_t)a, b = (d & 0xff) * 255 / (uint32_t)a;
                        buf[i] = ((uint32_t)a << 24) | ((r > 255 ? 255 : r) << 16) | ((g > 255 ? 255 : g) << 8) | (b > 255 ? 255 : b);
                    }
                }
                const uint32_t *from = only >= 0 ? lay : buf;
                for (int y = 0; y < rows; y++) memcpy(strip + (size_t)y * w + x0, from + (size_t)y * tw, (size_t)cols * 4);
            }
            ok = fn(ctx, strip, w, rows);
        }
        CW = ocw;
        CH = och;
        pn_no = opn;
        memcpy(lay_vis, vis, sizeof(vis));
    }
    free(strip); free(buf); free(lay); free(dark);
    return ok;
}

/*
 * A PNG file written strip by strip. The packing is done here (the library at hand wants the whole picture at
 * once): every strip becomes one block of the packed stream, with the fixed code table, and one IDAT piece of
 * the file.
 */
typedef struct {
    FILE *f;
    int w;
    int alpha;          /* a PNG with four bytes a pixel: without ground */
    uint32_t bits;
    int nbits;          /* bits that are not a whole byte yet */
    Buf out;            /* the piece being made: its name, then its packed bytes */
    uint32_t a1, a2;    /* the check sum over all that goes in */
    unsigned char *prev, *raw; /* the row before; and a strip as it goes in, each row with its filter byte */
    int *head, *link;   /* where three bytes like these were seen before */
} PngOut;
#define PZ_HASH 65536
#define PZ_WIN 32768

static void pz_bits(PngOut *o, uint32_t v, int n)
{
    o->bits |= v << o->nbits;
    o->nbits += n;
    while (o->nbits >= 8) {
        char c = (char)(o->bits & 0xff);
        buf_put(&o->out, &c, 1);
        o->bits >>= 8;
        o->nbits -= 8;
    }
}
static void pz_code(PngOut *o, uint32_t c, int n) /* a code of the table goes highest bit first */
{
    uint32_t r = 0;
    for (int i = 0; i < n; i++) { r = r << 1 | (c & 1); c >>= 1; }
    pz_bits(o, r, n);
}
static void pz_sym(PngOut *o, int v)
{
    if (v < 144) pz_code(o, 0x30 + (uint32_t)v, 8);
    else if (v < 256) pz_code(o, 0x190 + (uint32_t)(v - 144), 9);
    else if (v < 280) pz_code(o, (uint32_t)(v - 256), 7);
    else pz_code(o, 0xc0 + (uint32_t)(v - 280), 8);
}
static void pz_block(PngOut *o, const unsigned char *d, int n)
{
    static const unsigned short lb[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static const unsigned char le[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const unsigned short db[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const unsigned char de[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    for (int i = 0; i < n;) { /* the check sum */
        int m = n - i < 5552 ? n - i : 5552;
        for (int k = 0; k < m; k++) { o->a1 += d[i + k]; o->a2 += o->a1; }
        o->a1 %= 65521; o->a2 %= 65521;
        i += m;
    }
    pz_bits(o, 0, 1); /* not the last block */
    pz_bits(o, 1, 2); /* with the fixed table */
    for (int i = 0; i < PZ_HASH; i++) o->head[i] = -1;
    for (int i = 0; i < n;) {
        int best = 0, dist = 0;
        if (i + 3 <= n) {
            uint32_t h = ((uint32_t)d[i] * 2654435761u ^ (uint32_t)d[i + 1] * 40503u * 65537u ^ (uint32_t)d[i + 2] * 2246822519u) >> 16;
            int c = o->head[h], max = n - i < 258 ? n - i : 258;
            for (int tries = 0; c >= 0 && i - c <= PZ_WIN && tries < 8; tries++) {
                if (d[c + best] == d[i + best] || best == 0) {
                    int l = 0;
                    while (l < max && d[c + l] == d[i + l]) l++;
                    if (l > best) { best = l; dist = i - c; if (l == max) break; }
                }
                int nx = o->link[c & (PZ_WIN - 1)];
                if (nx >= c) break; /* that place has been written over */
                c = nx;
            }
            o->link[i & (PZ_WIN - 1)] = o->head[h];
            o->head[h] = i;
        }
        if (best < 3) { pz_sym(o, d[i]); i++; continue; }
        int k = 28;
        while (lb[k] > best) k--;
        pz_sym(o, 257 + k);
        if (le[k]) pz_bits(o, (uint32_t)(best - lb[k]), le[k]);
        k = 29;
        while (db[k] > dist) k--;
        pz_code(o, (uint32_t)k, 5);
        if (de[k]) pz_bits(o, (uint32_t)(dist - db[k]), de[k]);
        i += best;
    }
    pz_sym(o, 256);
}
static void png_piece(PngOut *o) /* what is in out goes into the file as one piece, and out is emptied but for the name */
{
    unsigned n = (unsigned)o->out.n - 4, crc = stbiw__crc32((unsigned char *)o->out.d, (int)o->out.n);
    unsigned char b[4] = { (unsigned char)(n >> 24), (unsigned char)(n >> 16), (unsigned char)(n >> 8), (unsigned char)n };
    unsigned char c[4] = { (unsigned char)(crc >> 24), (unsigned char)(crc >> 16), (unsigned char)(crc >> 8), (unsigned char)crc };
    fwrite(b, 1, 4, o->f);
    fwrite(o->out.d, 1, o->out.n, o->f);
    fwrite(c, 1, 4, o->f);
    o->out.n = 4;
}
static int pz_init(PngOut *o, int w)
{
    memset(o, 0, sizeof(*o));
    o->w = w;
    o->a1 = 1;
    o->prev = calloc((size_t)w, 4);
    o->raw = malloc((size_t)(w * 4 + 1) * 512);
    o->head = malloc(PZ_HASH * sizeof(int));
    o->link = malloc(PZ_WIN * sizeof(int));
    if (!o->prev || !o->raw || !o->head || !o->link) return 0;
    for (int i = 0; i < PZ_WIN; i++) o->link[i] = -1;
    return 1;
}
/* a strip of rows goes in, every row as what it differs from the row above it (that packs well). what: 0 the
   colours as they are, 1 the colours of a layer's picture (which holds each colour times how opaque it is: that
   is undone), 2 how opaque it is, 3 the colours and how opaque together */
static void pz_feed(PngOut *o, const uint32_t *pix, int w, int rows, int what)
{
    unsigned char *r = o->raw;
    for (int y = 0; y < rows; y++) {
        const uint32_t *src = pix + (size_t)y * w;
        unsigned char *pv = o->prev;
        *r++ = 2;
        if (what == 2) {
            for (int x = 0; x < w; x++) { unsigned char a = (unsigned char)(src[x] >> 24); *r++ = (unsigned char)(a - pv[x]); pv[x] = a; }
            continue;
        }
        if (what == 3) { /* colours and how opaque, four bytes a pixel */
            for (int x = 0; x < w; x++, pv += 4, r += 4) {
                uint32_t p = src[x];
                unsigned char c[4] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p, (unsigned char)(p >> 24) };
                for (int k = 0; k < 4; k++) { r[k] = (unsigned char)(c[k] - pv[k]); pv[k] = c[k]; }
            }
            continue;
        }
        for (int x = 0; x < w; x++, pv += 3, r += 3) {
            uint32_t p = src[x], cr = (p >> 16) & 0xff, cg = (p >> 8) & 0xff, cb = p & 0xff;
            if (what == 1) {
                uint32_t a = p >> 24;
                if (!a) cr = cg = cb = 255;
                else {
                    cr = (cr * 255 + a / 2) / a; cg = (cg * 255 + a / 2) / a; cb = (cb * 255 + a / 2) / a;
                    if (cr > 255) cr = 255;
                    if (cg > 255) cg = 255;
                    if (cb > 255) cb = 255;
                }
            }
            r[0] = (unsigned char)(cr - pv[0]); r[1] = (unsigned char)(cg - pv[1]); r[2] = (unsigned char)(cb - pv[2]);
            pv[0] = (unsigned char)cr; pv[1] = (unsigned char)cg; pv[2] = (unsigned char)cb;
        }
    }
    pz_block(o, o->raw, (int)(r - o->raw));
}
static void pz_finish(PngOut *o) /* the end of the packed stream goes into out */
{
    pz_bits(o, 1, 1); /* the last block: empty */
    pz_bits(o, 1, 2);
    pz_sym(o, 256);
    if (o->nbits) pz_bits(o, 0, 8 - o->nbits);
    char ad[4] = { (char)(o->a2 >> 8), (char)o->a2, (char)(o->a1 >> 8), (char)o->a1 };
    buf_put(&o->out, ad, 4);
}
static void pz_free(PngOut *o) { free(o->prev); free(o->raw); free(o->head); free(o->link); free(o->out.d); }

static int png_open(PngOut *o, const char *path, int w, int h, float dpi, int alpha)
{
    o->f = pz_init(o, w) ? fopen(path, "wb") : NULL;
    if (!o->f) return 0;
    o->alpha = alpha;
    static const unsigned char sig[8] = { 137, 'P', 'N', 'G', 13, 10, 26, 10 };
    fwrite(sig, 1, 8, o->f);
    unsigned per_m = (unsigned)(dpi / 0.0254 + 0.5); /* dots per metre, so that programs show and print it at its true size */
    char hd[17] = { 'I', 'H', 'D', 'R', (char)(w >> 24), (char)(w >> 16), (char)(w >> 8), (char)w, (char)(h >> 24), (char)(h >> 16), (char)(h >> 8), (char)h, 8, (char)(alpha ? 6 : 2), 0, 0, 0 };
    char ph[13] = { 'p', 'H', 'Y', 's', (char)(per_m >> 24), (char)(per_m >> 16), (char)(per_m >> 8), (char)per_m,
                    (char)(per_m >> 24), (char)(per_m >> 16), (char)(per_m >> 8), (char)per_m, 1 };
    o->out.n = 0; buf_put(&o->out, hd, 17); png_piece(o);
    o->out.n = 0; buf_put(&o->out, ph, 13); png_piece(o);
    o->out.n = 0; buf_put(&o->out, "IDAT\x78\x01", 6); /* the head of the packed stream goes with the first strip */
    return 1;
}
static int png_strip(void *ctx, const uint32_t *pix, int w, int rows)
{
    PngOut *o = ctx;
    pz_feed(o, pix, w, rows, o->alpha ? 3 : 0);
    png_piece(o);
    return !ferror(o->f);
}
static int png_close(PngOut *o, int ok)
{
    if (o->f) {
        pz_finish(o);
        png_piece(o);
        o->out.n = 0; buf_put(&o->out, "IEND", 4); png_piece(o);
        fflush(o->f);
        fsync(fileno(o->f));
        if (ferror(o->f)) ok = 0;
        if (fclose(o->f) != 0) ok = 0;
    } else ok = 0;
    pz_free(o);
    return ok;
}

/* a layer as a picture in the PDF being written: the colours go straight into the file, strip by strip; how
   opaque it is is packed in memory meanwhile (that is little) and follows as a second picture, its mask */
typedef struct { PngOut c, a; long len; } LayerOut;
static int lo_strip(void *ctx, const uint32_t *pix, int w, int rows)
{
    LayerOut *lo = ctx;
    pz_feed(&lo->c, pix, w, rows, 1);
    fwrite(lo->c.out.d, 1, lo->c.out.n, pdf_fp);
    lo->len += (long)lo->c.out.n;
    lo->c.out.n = 0;
    pz_feed(&lo->a, pix, w, rows, 2);
    return !ferror(pdf_fp);
}
static int pdf_layer_image(int id)
{
    const float zoom = pdf_img_dpi / 25.4f;
    const int w = (int)(PAGE_W_MM * zoom + 0.5f), h = (int)(PAGE_H_MM * zoom + 0.5f);
    LayerOut lo;
    int ok = pz_init(&lo.c, w), ok2 = pz_init(&lo.a, w), img = 0;
    lo.len = 0;
    if (ok && ok2) {
        int mask = pdf_new(), len = pdf_new();
        char num[32];
        img = pdf_new();
        pdf_off[img] = ftell(pdf_fp);
        fprintf(pdf_fp, "%d 0 obj\n<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB /BitsPerComponent 8 /SMask %d 0 R "
                "/Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors 3 /BitsPerComponent 8 /Columns %d >> /Length %d 0 R >>\nstream\n", img, w, h, mask, w, len);
        buf_put(&lo.c.out, "\x78\x01", 2);
        buf_put(&lo.a.out, "\x78\x01", 2);
        page_strips(pdf_img_dpi, id, lo_strip, &lo);
        pz_finish(&lo.c);
        fwrite(lo.c.out.d, 1, lo.c.out.n, pdf_fp);
        lo.len += (long)lo.c.out.n;
        fprintf(pdf_fp, "\nendstream\nendobj\n");
        snprintf(num, sizeof(num), "%ld", lo.len);
        pdf_obj(len, num);
        pz_finish(&lo.a);
        pdf_off[mask] = ftell(pdf_fp);
        fprintf(pdf_fp, "%d 0 obj\n<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceGray /BitsPerComponent 8 "
                "/Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors 1 /BitsPerComponent 8 /Columns %d >> /Length %d >>\nstream\n", mask, w, h, w, (int)lo.a.out.n);
        fwrite(lo.a.out.d, 1, lo.a.out.n, pdf_fp);
        fprintf(pdf_fp, "\nendstream\nendobj\n");
    }
    pz_free(&lo.c);
    pz_free(&lo.a);
    return img;
}

/* the page that is loaded, as a PNG file; returns 1 if it was written */
static int png_page(const char *path, int dpi)
{
    PngOut o;
    const float zoom = dpi / 25.4f;
    int ok = png_open(&o, path, (int)(PAGE_W_MM * zoom + 0.5f), (int)(PAGE_H_MM * zoom + 0.5f), (float)dpi, page_nopaper);
    strip_alpha = page_nopaper; /* the paper is hidden: a picture without ground */
    if (ok) ok = page_strips((float)dpi, -1, png_strip, &o);
    strip_alpha = 0;
    ok = png_close(&o, ok);
    if (!ok) unlink(path);
    return ok;
}

/* pages of a book as PNG pictures, one file each; they go the way of the PDF */
static void export_png(int book, const int *pages, int n, int first_no, int dpi)
{
    char dir[600], title[TITLE_MAX], name[TITLE_MAX + 8], path[700], last[TITLE_MAX + 24] = "";
    int k = 0, made = 0, sent = 0, failed = 0;
    long kb = 0;
    title_load(book, title);
    for (const char *p = title; *p && k < TITLE_MAX - 1; p++)
        name[k++] = isalnum((unsigned char)*p) ? *p : '_';
    name[k] = 0;
    if (!k) snprintf(name, sizeof(name), "book_%04d", book);
    snprintf(dir, sizeof(dir), "%s/export", work());
    mkdir(work(), 0755);
    mkdir(dir, 0755);
    share_clean(dir);
    Uint32 t0 = SDL_GetTicks();
    int online = gd_setup() && gd_refresh[0];
    PageNo pn;
    paper_use(book);
    pn_load(book, &pn);
    for (int i = 0; i < n; i++) {
        int no = (first_no > 0 ? first_no : 1) + i;
        busy_step(i, n);
        snprintf(last, sizeof(last), "%s_p%02d.png", name, no);
        snprintf(path, sizeof(path), "%s/%s", dir, last);
        page_load(book, pages[i]);
        pn_show(&pn, no - 1);
        int ok = png_page(path, dpi);
        strokes_clear();
        if (!ok) { failed++; continue; }
        struct stat st;
        if (stat(path, &st) == 0) kb += ((long)st.st_size + 1023) / 1024;
        made++;
        if (online && gd_upload(path, last) > 0) { sent++; unlink(path); } /* the copy on Google Drive is the export */
        else if (!online) share_add(path);
    }
    pn_no = -1;
    page_paper.fmt = -1;
    paper_apply(&page_paper);
    rmdir(dir); /* goes only if nothing is left in it */
    printf("export: %d png, %ld KB, %d sent, %u ms\n", made, kb, sent, (unsigned)(SDL_GetTicks() - t0));
    fflush(stdout);
    if (!made) snprintf(export_msg, sizeof(export_msg), "Could not write the PNG to %s", dir);
    else if (online && sent == made && made == 1) snprintf(export_msg, sizeof(export_msg), "Sent %s (%ld KB) to Google Drive, folder MangaDraw", last, kb);
    else if (online && sent == made) snprintf(export_msg, sizeof(export_msg), "Sent %d PNG pictures (%ld KB) to Google Drive, folder MangaDraw", made, kb);
    else if (online) snprintf(export_msg, sizeof(export_msg), "Sent %d of %d, is the Wi-Fi on? The rest is kept in export/", sent, made);
    else if (share_send("image/png")) snprintf(export_msg, sizeof(export_msg), "Made %d PNG picture%s (%ld KB): choose where %s", made, made == 1 ? "" : "s", kb, made == 1 ? "it goes" : "they go");
    else if (made == 1) snprintf(export_msg, sizeof(export_msg), "Saved %s  (%ld KB)", path, kb);
    else snprintf(export_msg, sizeof(export_msg), "Saved %d PNG pictures in %s  (%ld KB)", made, dir, kb);
    if (failed) { size_t l = strlen(export_msg); snprintf(export_msg + l, sizeof(export_msg) - l, "  (%d not written)", failed); }
}

/*
 * The about window, opened with B in the library: which version this is, and how much room the books take. The
 * version is the one of the release this source goes out with: raise it with every release.
 */
#define APP_VERSION "0.4.19"
static void text(TTF_Font *f, const char *str, int x, int y, int align, SDL_Color c);
static void guide(const char *s, int cx, int y, int room, SDL_Color c);
static void guide_black(const char *s, int y, int h, SDL_Color c);
static void rbox(int x, int y, int w, int h, int rad, int r, int g, int b);
static int ab_open;
static int ab_up; /* the row that looks for a newer version: 0 not asked, 1 looking, 2 this is the latest, 3 no answer */
static int up_can(void);
static int ab_books, ab_pages;
static double ab_used, ab_free; /* bytes; ab_free below 0: not known */

static void about_open(void)
{
    ab_up = 0;
    ab_books = ab_pages = 0;
    ab_used = 0;
    ab_free = -1;
    DIR *d = opendir(data_dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            char dir[768];
            if (strncmp(e->d_name, "book_", 5) != 0) continue;
            snprintf(dir, sizeof(dir), "%s/%s", data_dir, e->d_name);
            DIR *b = opendir(dir);
            if (!b) continue;
            ab_books++;
            struct dirent *f;
            while ((f = readdir(b))) { /* everything the book keeps: its pages, its title, its settings */
                char path[1100];
                struct stat st;
                size_t l = strlen(f->d_name);
                if (f->d_name[0] == '.') continue;
                snprintf(path, sizeof(path), "%s/%s", dir, f->d_name);
                if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                ab_used += (double)st.st_size;
                if (strncmp(f->d_name, "page_", 5) == 0 && l > 4 && strcmp(f->d_name + l - 4, ".mdp") == 0) ab_pages++;
            }
            closedir(b);
        }
        closedir(d);
    }
    struct statvfs v;
    if (statvfs(data_dir, &v) == 0) ab_free = (double)v.f_bavail * (double)v.f_frsize;
    ab_open = 1;
}

/* a size as people say it */
static void size_words(char *out, size_t n, double bytes)
{
    if (bytes < 1024.0) snprintf(out, n, "%d bytes", (int)bytes);
    else if (bytes < 1024.0 * 1024.0) snprintf(out, n, "%.0f KB", bytes / 1024.0);
    else if (bytes < 1024.0 * 1024.0 * 1024.0) snprintf(out, n, "%.1f MB", bytes / (1024.0 * 1024.0));
    else snprintf(out, n, "%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
}

static void ab_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 };
    const int pw = 620, step = 44, ph = 84 + 9 * step + 20 + (up_can() ? 64 : 0), px = (W - pw) / 2, py = (H - 50 - ph) / 2;
    char v[96], sz[32];
    int y = py + 84;
    rbox(px - 3, py - 3, pw + 6, ph + 6, 21, 90, 90, 90);
    rbox(px, py, pw, ph, 18, 0, 0, 0);
    text(font_big, "Mangaka", px + 30, py + 20, 0, white);
#ifdef __ANDROID__
    const char *made_for = "Android";
#else
    const char *made_for = "Trimui Brick Pro";
#endif
    text(font_small, "VERSION", px + 30, y, 0, grey);
    snprintf(v, sizeof(v), "%s   %s", APP_VERSION, made_for);
    text(font_small, v, px + 250, y, 0, white); y += step;
    text(font_small, "BOOKS", px + 30, y, 0, grey);
    snprintf(v, sizeof(v), "%d", ab_books);
    text(font_small, v, px + 250, y, 0, white); y += step;
    text(font_small, "PAGES", px + 30, y, 0, grey);
    snprintf(v, sizeof(v), "%d", ab_pages);
    text(font_small, v, px + 250, y, 0, white); y += step;
    text(font_small, "SPACE USED", px + 30, y, 0, grey);
    size_words(sz, sizeof(sz), ab_used);
    text(font_small, sz, px + 250, y, 0, white); y += step;
    text(font_small, "SPACE FREE", px + 30, y, 0, grey);
    if (ab_free >= 0) size_words(sz, sizeof(sz), ab_free); else snprintf(sz, sizeof(sz), "not known");
    text(font_small, sz, px + 250, y, 0, white); y += step;
    {   /* where the books and their pages lie: the folder, on a tablet as its file manager names it; too long, its end */
        const char *dir = data_dir, *in = "/storage/emulated/0/";
        char line[560];
        if (!strncmp(dir, in, strlen(in))) dir += strlen(in);
        snprintf(line, sizeof(line), "%s", dir);
        for (const char *d = dir; text_w(font_small, line) > pw - 60 && *d; d++) snprintf(line, sizeof(line), "...%s", d + 1);
        text(font_small, "BOOKS AND PAGES ARE STORED IN", px + 30, y, 0, grey); y += step - 8;
        text(font_small, line, px + 30, y, 0, white); y += step + 8 + 14;
    }
    text(font_small, "brainlessboy.github.io/BrickMangaka", px + 30, y, 0, white); y += step;
    text(font_small, "Free software under the MIT licence", px + 30, y, 0, grey);
    if (up_can()) { /* a tablet: a row to tap, which looks for a newer version */
        const SDL_Color dark = { 20, 20, 20, 255 };
        int ry = py + ph - 68;
        rbox(px + 21, ry - 3, pw - 42, 54, 13, 255, 170, 0);
        rbox(px + 24, ry, pw - 48, 48, 10, 235, 235, 235);
        text(font_small, ab_up == 1 ? "LOOKING ..." : ab_up == 2 ? "THIS IS THE LATEST VERSION" : ab_up == 3 ? "NO ANSWER. IS THE WI-FI ON?" : "CHECK FOR UPDATES", px + 44, ry + 9, 0, dark);
    }
    if (!bar_w) guide(up_can() ? "*A* check for updates    Any other button closes" : "Any button closes", W / 2, H - 46, W - 40, grey);
}

/* the export window, opened with R1: as what the page or the book is to leave */
enum { EX_PDF, EX_MINI, EX_PNG, EX_PNG600, EX_PNG1200, EX_MAX };
/* how many of them there are to choose from: the finest picture is too much for the Brick */
static int ex_kinds(void) { return (bar_w ? EX_MAX : EX_MAX - 1) + 2 * (mode == MODE_LIBRARY); } /* in the list of books two rows more: backup, and back from one */
static int ex_backup_row(void) { return mode == MODE_LIBRARY ? ex_kinds() - 2 : -1; }
static int ex_restore_row(void) { return mode == MODE_LIBRARY ? ex_kinds() - 1 : -1; }

/*
 * The backup: every book, with all its pages, and the brushes of one's own, as one zip file. It goes the way an
 * export goes: to Google Drive from the Brick, to Android's share window on a tablet. Unpacked, it is the folder
 * MangaDraw as it lies on the device: put back in its place, everything is there again.
 */
static unsigned zip_crc(const unsigned char *d, size_t n)
{
    static unsigned tab[256];
    unsigned c = 0xffffffffu;
    if (!tab[1]) for (unsigned i = 0; i < 256; i++) { unsigned v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1; tab[i] = v; }
    for (size_t i = 0; i < n; i++) c = tab[(c ^ d[i]) & 255] ^ (c >> 8);
    return ~c;
}
static void zip_le(unsigned char *p, unsigned v, int n) { for (int i = 0; i < n; i++) p[i] = (unsigned char)(v >> (8 * i)); }
typedef struct { FILE *f; unsigned char *dir; size_t dn, dcap; int count, bad; unsigned date, tm; } Zip;
/* one file into the zip, under the name given */
static void zip_file(Zip *z, const char *path, const char *name)
{
    busy_spin();
    FILE *in = fopen(path, "rb");
    struct stat st;
    if (!in) { z->bad++; return; }
    if (fstat(fileno(in), &st) != 0 || st.st_size > 0x3fffffff || z->count >= 65000) { fclose(in); z->bad++; return; }
    size_t n = (size_t)st.st_size, nl = strlen(name);
    unsigned char *d = malloc(n ? n : 1), *zd = NULL, head[30], rec[46];
    if (!d || fread(d, 1, n, in) != n) { free(d); fclose(in); z->bad++; return; }
    fclose(in);
    int zn = 0, method = 0;
    const unsigned char *body = d;
    size_t bn = n;
    if (n > 64) zd = stbi_zlib_compress(d, (int)n, &zn, 8); /* what comes back is wrapped: two bytes before, four after */
    if (zd && zn > 6 && (size_t)(zn - 6) < n) { method = 8; body = zd + 2; bn = (size_t)zn - 6; }
    long at = ftell(z->f);
    unsigned crc = zip_crc(d, n);
    memset(head, 0, sizeof(head));
    zip_le(head, 0x04034b50, 4); zip_le(head + 4, 20, 2); zip_le(head + 8, (unsigned)method, 2);
    zip_le(head + 10, z->tm, 2); zip_le(head + 12, z->date, 2); zip_le(head + 14, crc, 4);
    zip_le(head + 18, (unsigned)bn, 4); zip_le(head + 22, (unsigned)n, 4); zip_le(head + 26, (unsigned)nl, 2);
    if (fwrite(head, 1, 30, z->f) != 30 || fwrite(name, 1, nl, z->f) != nl || fwrite(body, 1, bn, z->f) != bn) z->bad++;
    memset(rec, 0, sizeof(rec));
    zip_le(rec, 0x02014b50, 4); zip_le(rec + 4, 20, 2); zip_le(rec + 6, 20, 2); zip_le(rec + 10, (unsigned)method, 2);
    zip_le(rec + 12, z->tm, 2); zip_le(rec + 14, z->date, 2); zip_le(rec + 16, crc, 4);
    zip_le(rec + 20, (unsigned)bn, 4); zip_le(rec + 24, (unsigned)n, 4); zip_le(rec + 28, (unsigned)nl, 2); zip_le(rec + 42, (unsigned)at, 4);
    if (z->dn + 46 + nl > z->dcap) {
        size_t cap = (z->dn + 46 + nl) * 2 + 4096;
        unsigned char *nd = realloc(z->dir, cap);
        if (!nd) { z->bad++; free(d); free(zd); return; }
        z->dir = nd; z->dcap = cap;
    }
    memcpy(z->dir + z->dn, rec, 46); memcpy(z->dir + z->dn + 46, name, nl);
    z->dn += 46 + nl;
    z->count++;
    free(d);
    free(zd);
}
/* a folder and what lies in it; what is only made for an export or an update, and half-written files, stay out */
static void zip_tree(Zip *z, const char *path, const char *name, int depth)
{
    DIR *d = opendir(path);
    char p[800], nm[400];
    struct stat st;
    if (!d) return;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        size_t l = strlen(e->d_name);
        if (e->d_name[0] == '.') continue;
        if (depth == 0 && (!strcmp(e->d_name, "export") || !strcmp(e->d_name, "update") || !strcmp(e->d_name, "import"))) continue;
        if ((l > 5 && !strcmp(e->d_name + l - 5, ".part")) || (l > 4 && !strcmp(e->d_name + l - 4, ".tmp"))) continue;
        if (snprintf(p, sizeof(p), "%s/%s", path, e->d_name) >= (int)sizeof(p) || snprintf(nm, sizeof(nm), "%s/%s", name, e->d_name) >= (int)sizeof(nm)) continue;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (depth < 4) zip_tree(z, p, nm, depth + 1); }
        else if (S_ISREG(st.st_mode)) zip_file(z, p, nm);
    }
    closedir(d);
}
/* the device this is, for the name of the backup: one sees at once where a backup came from */
static void device_name(char *out, size_t n)
{
    char raw[64] = "Brick";
#ifdef __ANDROID__
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    snprintf(raw, sizeof(raw), "Tablet");
    if (env) { /* the maker and the model, as Android names them */
        jclass c = (*env)->FindClass(env, "android/os/Build");
        char part[2][28] = { "", "" };
        for (int i = 0; c && i < 2; i++) {
            jfieldID f = (*env)->GetStaticFieldID(env, c, i ? "MODEL" : "MANUFACTURER", "Ljava/lang/String;");
            jstring m = f ? (jstring)(*env)->GetStaticObjectField(env, c, f) : NULL;
            const char *t = m ? (*env)->GetStringUTFChars(env, m, NULL) : NULL;
            if (t) snprintf(part[i], sizeof(part[i]), "%s", t);
            if (t) (*env)->ReleaseStringUTFChars(env, m, t);
            if (m) (*env)->DeleteLocalRef(env, m);
        }
        if (c) (*env)->DeleteLocalRef(env, c);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (part[1][0] && (!part[0][0] || !strncasecmp(part[1], part[0], strlen(part[0])))) snprintf(raw, sizeof(raw), "%s", part[1]);
        else if (part[1][0]) snprintf(raw, sizeof(raw), "%s %s", part[0], part[1]);
    }
#endif
    size_t k = 0;
    for (const char *p = raw; *p && k + 1 < n && k < 30; p++) { /* only what may stand in a name of a file */
        if (isalnum((unsigned char)*p)) out[k++] = *p;
        else if (k && out[k - 1] != '-') out[k++] = '-';
    }
    while (k && out[k - 1] == '-') k--;
    out[k] = 0;
    if (!k) snprintf(out, n, "Device");
}

static void export_backup(void)
{
    char dev[32];
    device_name(dev, sizeof(dev));
    char dir[600], name[96], path[700], tmp[720];
    unsigned char end[22];
    Zip z;
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    Uint32 t0 = SDL_GetTicks();
    memset(&z, 0, sizeof(z));
    snprintf(dir, sizeof(dir), "%s/export", work());
    mkdir(work(), 0755);
    mkdir(dir, 0755);
    share_clean(dir);
    if (t) {
        snprintf(name, sizeof(name), "Mangaka_backup_%s_%04d-%02d-%02d.zip", dev, t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
        z.date = (unsigned)(((t->tm_year - 80) << 9) | ((t->tm_mon + 1) << 5) | t->tm_mday);
        z.tm = (unsigned)((t->tm_hour << 11) | (t->tm_min << 5) | (t->tm_sec / 2));
    } else snprintf(name, sizeof(name), "Mangaka_backup_%s.zip", dev);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    z.f = fopen(tmp, "wb");
    if (!z.f) { snprintf(export_msg, sizeof(export_msg), "Could not write the backup to %s", dir); return; }
    zip_tree(&z, data_dir, "MangaDraw", 0);
    long at = ftell(z.f);
    if (z.dn && fwrite(z.dir, 1, z.dn, z.f) != z.dn) z.bad++;
    memset(end, 0, sizeof(end));
    zip_le(end, 0x06054b50, 4); zip_le(end + 8, (unsigned)z.count, 2); zip_le(end + 10, (unsigned)z.count, 2);
    zip_le(end + 12, (unsigned)z.dn, 4); zip_le(end + 16, (unsigned)at, 4);
    if (fwrite(end, 1, 22, z.f) != 22) z.bad++;
    if (at < 0 || at > 0x7fffffffL) z.bad++; /* too large for a plain zip */
    if (fflush(z.f) != 0) z.bad++;
    fsync(fileno(z.f));
    if (fclose(z.f) != 0) z.bad++;
    free(z.dir);
    if (z.bad || !z.count || rename(tmp, path) != 0) {
        unlink(tmp);
        rmdir(dir);
        snprintf(export_msg, sizeof(export_msg), z.count || z.bad ? "The backup could not be written. Is there room left?" : "There is nothing to back up yet.");
        return;
    }
    struct stat st;
    long kb = stat(path, &st) == 0 ? ((long)st.st_size + 1023) / 1024 : 0;
    int online = gd_setup() && gd_refresh[0], sent = 0;
    if (online && gd_upload(path, name) > 0) { sent = 1; unlink(path); } /* the copy on Google Drive is the backup */
    else if (!online) share_add(path);
    rmdir(dir);
    printf("backup: %d files, %ld KB, %d sent, %u ms\n", z.count, kb, sent, (unsigned)(SDL_GetTicks() - t0));
    fflush(stdout);
    if (online && !sent) snprintf(export_msg, sizeof(export_msg), "Not sent, is the Wi-Fi on?\nThe backup is kept in export/");
    else {
        if (!online) share_send("application/zip");
        snprintf(export_msg, sizeof(export_msg), "Done\n%s", name);
    }
}
static int ex_dpi(int row) { return row == EX_PNG600 ? 600 : row == EX_PNG1200 ? 1200 : 300; }
/*
 * A newer version, on an Android tablet. When the list of books comes up for the first time, the program asks the
 * project's page of releases which version is the latest (nothing about the tablet or its user goes along). If that
 * one is newer, a window offers it: the package is fetched, and handed to Android, which asks once more and puts it
 * in place of this one. The books stay where they are. Asked once each time the program is started.
 */
static int up_open;     /* 0 no window; 1 a newer version is offered; 2 it is being fetched; 3 it did not arrive */
static int up_row;      /* of the two answers to the offer: 0 update, 1 later */
static int up_over;     /* nothing more to ask or to wait for */
static int up_pct;      /* how much of it has arrived */
static char up_new[24]; /* the newer version, as the page names it */
#ifdef __ANDROID__
/* the Java side: begin something, or (with out) ask how far it is */
static void up_java(const char *method, const char *arg, char *out, int n)
{
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    jobject act = (jobject)SDL_AndroidGetActivity();
    if (out) out[0] = 0;
    if (!env || !act) return;
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetStaticMethodID(env, c, method, out ? "()Ljava/lang/String;" : arg ? "(Ljava/lang/String;)V" : "()V");
    if (m && out) {
        jstring r = (jstring)(*env)->CallStaticObjectMethod(env, c, m);
        if (r && !(*env)->ExceptionCheck(env)) {
            const char *t = (*env)->GetStringUTFChars(env, r, NULL);
            if (t) { snprintf(out, (size_t)n, "%s", t); (*env)->ReleaseStringUTFChars(env, r, t); }
        }
        if (r) (*env)->DeleteLocalRef(env, r);
    } else if (m && arg) {
        jstring a = (*env)->NewStringUTF(env, arg);
        (*env)->CallStaticVoidMethod(env, c, m, a);
        (*env)->DeleteLocalRef(env, a);
    } else if (m) (*env)->CallStaticVoidMethod(env, c, m);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, act);
}
static int up_can(void) { return 1; }
#else
/*
 * On the Brick the same is done with the programs the device has: curl asks and fetches, tar unpacks. What is fetched
 * is Mangaka.tar.gz of the release (the device cannot unpack a zip): the folder of the program, as in the zip. It is
 * unpacked beside the real one, looked at, and only then its files take the places of the old ones, the program
 * itself last; then the program starts itself again. The books and the sign-in for Google Drive are no part of it.
 * Each step is a program of its own that runs beside this one, so the window stays alive meanwhile.
 * (To try it out elsewhere: MANGADRAW_UPDATE names the folder to renew, MANGADRAW_UPDATE_FROM where the archive is.)
 */
#include <sys/wait.h>
#define UP_RELEASES "https://github.com/brainlessboy/BrickMangaka/releases/"
#define UP_TMP "/tmp/mangaka_up"
static pid_t up_pid;       /* the program that is running for us; 0: none */
static int up_step;        /* 0 nothing; 1 asking; 2 fetching */
static char up_said[64];   /* what was last found out */
static int up_restart;     /* the new program is in place: this one ends and starts it */
static const char *up_dir(void)
{
    const char *e = getenv("MANGADRAW_UPDATE");
    return e && e[0] ? e : ".";
}
static int up_can(void)
{
#ifdef __linux__
    return 1;
#else
    return getenv("MANGADRAW_UPDATE") != NULL;
#endif
}
static int up_tag_ok(const char *t) /* v1.2.3 and nothing else: it becomes part of an address */
{
    int dots = 0, n = 0;
    if (*t == 'v') t++;
    for (; *t; t++, n++) { if (*t == '.') dots++; else if (!isdigit((unsigned char)*t)) return 0; }
    return n >= 3 && n < 16 && dots >= 1 && dots <= 2;
}
/* start curl with these words; what it says goes into the file named */
static void up_run(const char *said, char *const argv[])
{
    up_pid = fork();
    if (up_pid == 0) {
        int fd = open(said, O_WRONLY | O_CREAT | O_TRUNC, 0600), nul = open("/dev/null", O_RDWR);
        if (fd >= 0) dup2(fd, 1);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (up_pid < 0) up_pid = 0;
}
/* one file of the new folder takes the place of the old one: written beside it first, so that half a file never
   stands where a whole one stood */
static int up_put(const char *from, const char *to)
{
    char part[700], buf[65536];
    size_t r;
    int ok = 1;
    snprintf(part, sizeof(part), "%s.new", to);
    FILE *in = fopen(from, "rb"), *out = in ? fopen(part, "wb") : NULL;
    if (!out) { if (in) fclose(in); return 0; }
    while ((r = fread(buf, 1, sizeof(buf), in)) > 0) if (fwrite(buf, 1, r, out) != r) { ok = 0; break; }
    if (ferror(in)) ok = 0;
    fclose(in);
    if (fflush(out) != 0) ok = 0;
    fsync(fileno(out));
    if (fclose(out) != 0) ok = 0;
    if (ok) { chmod(part, 0755); ok = rename(part, to) == 0; }
    if (!ok) unlink(part);
    return ok;
}
/* the archive has arrived: unpack it, look at it, put it in place. 1: done */
static int up_install(void)
{
    char from[700], to[700], prog[700];
    struct stat st;
    unsigned char head[4] = { 0 };
    pid_t pid = fork();
    int status = 0, ok = 1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        execlp("tar", "tar", "-xzf", UP_TMP "/Mangaka.tar.gz", "-C", UP_TMP, (char *)NULL);
        _exit(127);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return 0;
    /* is it the program? a file of the right kind and of a likely size */
    snprintf(prog, sizeof(prog), UP_TMP "/Mangaka/mangadraw");
    FILE *f = fopen(prog, "rb");
    if (!f) return 0;
    if (fread(head, 1, 4, f) != 4) head[0] = 0;
    fclose(f);
    if (stat(prog, &st) != 0 || st.st_size < 300000) return 0;
#ifdef __linux__
    if (memcmp(head, "\177ELF", 4) != 0) return 0;
#endif
    DIR *d = opendir(UP_TMP "/Mangaka");
    if (!d) return 0;
    for (struct dirent *e; ok && (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "mangadraw") || !strncmp(e->d_name, "gdrive", 6)) continue;
        snprintf(from, sizeof(from), UP_TMP "/Mangaka/%s", e->d_name);
        snprintf(to, sizeof(to), "%s/%s", up_dir(), e->d_name);
        if (stat(from, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        ok = up_put(from, to);
    }
    closedir(d);
    snprintf(to, sizeof(to), "%s/mangadraw", up_dir());
    if (ok) ok = up_put(prog, to); /* the program itself last: until here the old one still fits what is there */
    sync();
    return ok;
}
static void up_clear(void)
{
    DIR *d = opendir(UP_TMP "/Mangaka");
    char p[700];
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) { snprintf(p, sizeof(p), UP_TMP "/Mangaka/%s", e->d_name); unlink(p); }
    if (d) closedir(d);
    rmdir(UP_TMP "/Mangaka");
    unlink(UP_TMP "/Mangaka.tar.gz");
    unlink(UP_TMP "/said");
    unlink(UP_TMP "/head");
    rmdir(UP_TMP);
}
/* the same names as on the tablet, where Java does it */
static void up_java(const char *method, const char *arg, char *out, int n)
{
    static char ca[300], url[300];
    int status = 0;
    if (!strcmp(method, "mangakaUpdateStop")) {
        if (up_pid > 0) { kill(up_pid, SIGTERM); waitpid(up_pid, &status, 0); }
        up_pid = 0; up_step = 0;
        up_clear();
        return;
    }
    if (!strcmp(method, "mangakaUpdateCheck") || !strcmp(method, "mangakaUpdateGet")) {
        int get = method[13] == 'G';
        if (up_pid > 0) { kill(up_pid, SIGTERM); waitpid(up_pid, &status, 0); up_pid = 0; }
        up_clear();
        mkdir(UP_TMP, 0700);
        snprintf(ca, sizeof(ca), "%s/cacert.pem", up_dir());
        up_said[0] = 0;
        if (get) {
            const char *from = getenv("MANGADRAW_UPDATE_FROM");
            if (!arg || !up_tag_ok(arg)) { snprintf(up_said, sizeof(up_said), "fail"); return; }
            if (from) snprintf(url, sizeof(url), "%s", from);
            else snprintf(url, sizeof(url), UP_RELEASES "download/%s/Mangaka.tar.gz", arg);
            char *const argv[] = { "curl", "-s", "-L", "-f", "--connect-timeout", "12", "--max-time", "600", "-A", "Mangaka", "-D", UP_TMP "/head",
                                   "-o", UP_TMP "/Mangaka.tar.gz", access(ca, R_OK) == 0 ? "--cacert" : "-s", access(ca, R_OK) == 0 ? ca : "-s", url, NULL };
            snprintf(up_said, sizeof(up_said), "load 0");
            up_run(UP_TMP "/said", argv);
        } else { /* the page answers with the place of the latest release: its end is the version */
            char *const argv[] = { "curl", "-s", "-I", "--connect-timeout", "8", "--max-time", "12", "-A", "Mangaka", "-o", "/dev/null", "-w", "%{redirect_url}",
                                   access(ca, R_OK) == 0 ? "--cacert" : "-s", access(ca, R_OK) == 0 ? ca : "-s", UP_RELEASES "latest", NULL };
            up_run(UP_TMP "/said", argv);
        }
        up_step = up_pid ? (get ? 2 : 1) : 0;
        if (!up_pid) snprintf(up_said, sizeof(up_said), get ? "fail" : "none");
        return;
    }
    if (!out) return;
    if (up_step && up_pid > 0 && waitpid(up_pid, &status, WNOHANG) == up_pid) { /* it has ended */
        int good = WIFEXITED(status) && WEXITSTATUS(status) == 0, step = up_step;
        up_pid = 0; up_step = 0;
        if (step == 1) {
            char to[300] = "";
            FILE *f = fopen(UP_TMP "/said", "r");
            if (f) { if (!fgets(to, sizeof(to), f)) to[0] = 0; fclose(f); }
            to[strcspn(to, "\r\n")] = 0;
            char *tag = strstr(to, "/tag/");
            if (good && tag && up_tag_ok(tag + 5)) snprintf(up_said, sizeof(up_said), "tag %s", tag + 5);
            else snprintf(up_said, sizeof(up_said), "none");
            up_clear();
        } else {
            if (good && up_install()) { snprintf(up_said, sizeof(up_said), "ready"); up_restart = 1; }
            else snprintf(up_said, sizeof(up_said), "fail");
            up_clear();
        }
    } else if (up_step == 2) { /* how much of it is here: the size it has against the size the answer named */
        struct stat st;
        char line[300];
        long all = 0;
        FILE *f = fopen(UP_TMP "/head", "r");
        while (f && fgets(line, sizeof(line), f)) {
            for (char *q = line; *q && *q != ':'; q++) *q = (char)tolower((unsigned char)*q);
            if (!strncmp(line, "content-length:", 15)) all = atol(line + 15);
        }
        if (f) fclose(f);
        if (all > 100000 && stat(UP_TMP "/Mangaka.tar.gz", &st) == 0) snprintf(up_said, sizeof(up_said), "load %d", (int)(st.st_size * 99 / all));
    }
    snprintf(out, (size_t)n, "%s", up_said);
}
#endif

/* is the version named so newer than this one? */
static int up_newer(const char *v)
{
    int a[3] = { 0, 0, 0 }, b[3] = { 0, 0, 0 };
    if (*v == 'v') v++;
    if (sscanf(v, "%d.%d.%d", &a[0], &a[1], &a[2]) < 2) return 0;
    sscanf(getenv("MANGADRAW_VERSION") ? getenv("MANGADRAW_VERSION") : APP_VERSION, "%d.%d.%d", &b[0], &b[1], &b[2]); /* (the other name: to try it out) */
    for (int i = 0; i < 3; i++) if (a[i] != b[i]) return a[i] > b[i];
    return 0;
}

static int ex_open, ex_row;

/* called again and again while the list of books is shown; 1: the picture has to be made again */
static int up_begun;
static Uint32 up_next;
static int up_tick(void)
{
#define begun up_begun
#define next up_next
    char st[64];
    Uint32 now = SDL_GetTicks();
    if (up_over) return 0;
    if (!begun) {
        begun = 1;
        if (!up_can()) { up_over = 1; return 0; }
        up_java("mangakaUpdateCheck", NULL, NULL, 0);
        next = now + 300;
        return 0;
    }
    if (!SDL_TICKS_PASSED(now, next)) return 0;
    next = now + 300;
    up_java("mangakaUpdateState", NULL, st, sizeof(st));
    if (up_open == 0) {
        if (!strcmp(st, "none")) { /* no answer: the Wi-Fi is off, perhaps */
            up_over = 1;
            if (ab_up == 1) { ab_up = 3; return 1; }
        } else if (!strncmp(st, "tag ", 4)) {
            if (!up_newer(st + 4)) {
                up_over = 1;
                if (ab_up == 1) { ab_up = 2; return 1; }
                return 0;
            }
            if (ab_up == 1) ab_open = 0; /* asked for in the about window: the offer takes its place */
            if (ex_open || ab_open || moving) return 0; /* another window is open: after it */
            snprintf(up_new, sizeof(up_new), "%s", st + 4);
            up_open = 1;
            up_row = 0;
            return 1;
        }
    } else if (up_open == 2) {
        if (!strncmp(st, "load ", 5)) {
            int pct = atoi(st + 5);
            if (pct != up_pct) { up_pct = pct; return 1; }
        } else if (!strcmp(st, "ready")) { /* Android has it now; on the Brick it is in place, and the program starts again */
            up_open = 0;
            up_over = 1;
#ifndef __ANDROID__
            quit_flag = 1;
#endif
            return 1;
        }
        else if (!strcmp(st, "fail")) { up_open = 3; return 1; }
    }
    return 0;
#undef begun
#undef next
}

/* the row of the about window: look again, now */
static void up_ask(void)
{
    if (ab_up == 1) return;
    ab_up = 1;
    up_begun = 1;
    up_over = 0;
    up_next = SDL_GetTicks() + 300;
    up_java("mangakaUpdateCheck", NULL, NULL, 0);
    ui_dirty = 1;
}

#define UP_W 620
#define UP_STEP 56
/*
 * Where the books are kept on a tablet. Android gives a program a folder of its own, and takes that folder away with
 * the program: who removes Mangaka (as one must when a package does not fit the one installed) would lose the books.
 * So they are kept in Documents/Mangaka instead, which stays. Android lets a program in there only if the user allows
 * it, in the settings: the program asks once each time it is started until that is done, and works in its own folder
 * meanwhile. When it is allowed, what is in the own folder moves over: books whose number is taken there already
 * get the next free one, the brushes, the mixing pad and the settings only where there are none yet.
 * (To try it out elsewhere: MANGADRAW_STORE names the folder; it counts as allowed once it is there.)
 */
static int st_state; /* 0 not asked yet; 1 asked, waiting; 2 the books are there; 3 not on this device */
static void store_now(char *out, int n)
{
    out[0] = 0;
#ifdef __ANDROID__
    up_java("mangakaStore", NULL, out, n);
#else
    const char *t = getenv("MANGADRAW_STORE");
    struct stat sb;
    if (!t) snprintf(out, (size_t)n, "old");
    else if (stat(t, &sb) == 0) snprintf(out, (size_t)n, "%s", t);
#endif
}
static void store_ask(void)
{
#ifdef __ANDROID__
    up_java("mangakaStoreAsk", NULL, NULL, 0);
#else
    if (getenv("MANGADRAW_STORE")) mkdir(getenv("MANGADRAW_STORE"), 0755);
#endif
}
static int tree_copy(const char *from, const char *to)
{
    struct stat sb;
    if (stat(from, &sb) != 0) return 0;
    if (S_ISDIR(sb.st_mode)) {
        DIR *d = opendir(from);
        struct dirent *e;
        int ok = 1;
        if (!d) return 0;
        mkdir(to, 0755);
        while (ok && (e = readdir(d))) {
            char a[900], b[900];
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(a, sizeof(a), "%s/%s", from, e->d_name);
            snprintf(b, sizeof(b), "%s/%s", to, e->d_name);
            ok = tree_copy(a, b);
        }
        closedir(d);
        return ok;
    }
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    static char buf[65536];
    size_t n;
    int ok = out != NULL;
    while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in) fclose(in);
    if (out && fclose(out) != 0) ok = 0;
    return ok;
}
static void tree_remove(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char a[900];
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(a, sizeof(a), "%s/%s", path, e->d_name);
        tree_remove(a);
    }
    if (d) closedir(d);
    remove(path);
}
/* from goes to to, which is not there yet; 0 if it could not (then from is as it was, and to is not there) */
static int tree_move(const char *from, const char *to)
{
    if (rename(from, to) == 0) return 1;
    if (!tree_copy(from, to)) { tree_remove(to); return 0; }
    tree_remove(from);
    struct stat sb;
    if (stat(from, &sb) == 0) { /* it could not be taken away: under another name it is not read as a book again */
        char aside[900];
        const char *sl = strrchr(from, '/');
        snprintf(aside, sizeof(aside), "%.*s/moved_%s", sl ? (int)(sl - from) : 0, from, sl ? sl + 1 : from);
        rename(from, aside);
    }
    return 1;
}
/* the books are kept in dir from now on; what the own folder holds moves there */
static void store_take(const char *dir)
{
    static const char *one[] = { "brushes.bin", "mixer.bin", "pageview.txt", "tablet.txt" };
    char own[512], a[900], b[900];
    int *ids = NULL, *have = NULL, n, nh, next = 1, moved = 0;
    struct stat sb;
    snprintf(own, sizeof(own), "%s", data_dir);
    if (!strcmp(own, dir)) { st_state = 2; return; }
    mkdir(dir, 0755);
    n = scan_ids(own, "book_", "", &ids);
    nh = scan_ids(dir, "book_", "", &have);
    for (int i = 0; i < nh; i++) if (have[i] >= next) next = have[i] + 1;
    for (int i = 0; i < n; i++) {
        int id = ids[i];
        snprintf(a, sizeof(a), "%s/book_%04d", own, ids[i]);
        snprintf(b, sizeof(b), "%s/book_%04d", dir, id);
        if (stat(b, &sb) == 0) { id = next; snprintf(b, sizeof(b), "%s/book_%04d", dir, id); }
        if (id >= next) next = id + 1;
        moved += tree_move(a, b);
    }
    for (int i = 0; i < 4; i++) {
        snprintf(a, sizeof(a), "%s/%s", own, one[i]);
        snprintf(b, sizeof(b), "%s/%s", dir, one[i]);
        if (stat(a, &sb) == 0 && stat(b, &sb) != 0) tree_move(a, b);
    }
    free(ids);
    free(have);
    snprintf(data_dir, sizeof(data_dir), "%s", dir);
    st_state = 2;
    printf("books: now in %s, %d of %d moved there\n", dir, moved, n);
}
/* at the start: are the books in the folder that stays already? */
static void store_begin(void)
{
    char dir[512];
    snprintf(work_dir, sizeof(work_dir), "%s", data_dir);
    store_now(dir, sizeof(dir));
    if (!strcmp(dir, "old")) { st_state = 3; work_dir[0] = 0; }
    else if (dir[0]) store_take(dir);
}
/*
 * Not a tablet. Versions 0.4.8 to 0.4.14 asked there too, by mistake, and who said yes had the books moved into a
 * folder "old" beside the program (the word that should have said "nothing to do here" was taken for a folder's name).
 * They are brought back to where they belong: beside books made since, under the next free numbers.
 */
static void store_mend(void)
{
    char home[512];
    int *ids = NULL;
    st_state = 3;
    work_dir[0] = 0;
    if (scan_ids("old", "book_", "", &ids) > 0) {
        snprintf(home, sizeof(home), "%s", data_dir);
        mkdir(home, 0755);
        snprintf(data_dir, sizeof(data_dir), "old");
        store_take(home); /* (it leaves data_dir at home again) */
        st_state = 3;
    }
    free(ids);
}
static void library_scan(void);
/* in the list of books: ask once; after that, look whether it was allowed */
static int store_tick(void)
{
    static Uint32 next;
    Uint32 now = SDL_GetTicks();
    char dir[512];
    if (st_state >= 2 || up_open || !SDL_TICKS_PASSED(now, next)) return 0;
    next = now + 1000;
    if (st_state == 0) {
        if (now < 1500 || ex_open || ab_open || moving || busy_msg[0] || export_msg[0]) return 0;
        up_open = 4;
        up_row = 0;
        return 1;
    }
    store_now(dir, sizeof(dir));
    if (!dir[0] || !strcmp(dir, "old") || ex_open || moving) return 0;
    store_take(dir);
    library_scan();
    page_view_load();
    own_loaded = 0;
    snprintf(export_msg, sizeof(export_msg), "Done\nYour books are in Documents/Mangaka now");
    return 1;
}

static int up_rows(void) { return up_open == 1 || up_open == 4 ? 2 : 1; }
static int up_h(void) { return 84 + 48 + up_rows() * UP_STEP + 14; }

static void up_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 }, dark = { 20, 20, 20, 255 };
    const int pw = UP_W, ph = up_h(), px = (W - pw) / 2, py = (H - 50 - ph) / 2;
    char line[96];
    const char *row[2] = { "UPDATE NOW", "LATER" };
    rbox(px - 3, py - 3, pw + 6, ph + 6, 21, 90, 90, 90);
    rbox(px, py, pw, ph, 18, 0, 0, 0);
    if (up_open == 1) {
        snprintf(line, sizeof(line), "Version %s is out", up_new[0] == 'v' ? up_new + 1 : up_new);
        text(font_big, line, px + 30, py + 20, 0, white);
        text(font_small, "This one is " APP_VERSION ". Your books stay as they are.", px + 30, py + 82, 0, grey);
    } else if (up_open == 4) {
        text(font_big, "Keep your books safe", px + 30, py + 20, 0, white);
        text(font_small, "In Documents/Mangaka they stay if the app is removed.", px + 30, py + 82, 0, grey);
        row[0] = "ALLOW IT IN THE SETTINGS";
        row[1] = "NOT NOW";
    } else if (up_open == 2) {
        text(font_big, "Fetching it", px + 30, py + 20, 0, white);
        rbox(px + 30, py + 92, pw - 60, 14, 7, 0x2b, 0x2b, 0x2b);
        if (up_pct > 0) rbox(px + 30, py + 92, 14 + (pw - 74) * (up_pct > 100 ? 100 : up_pct) / 100, 14, 7, 255, 170, 0);
        row[0] = "STOP";
    } else {
        text(font_big, "It did not arrive", px + 30, py + 20, 0, white);
        text(font_small, "Is the Wi-Fi on? Nothing was changed.", px + 30, py + 82, 0, grey);
        row[0] = "CLOSE";
    }
    for (int i = 0; i < up_rows(); i++) {
        int ry = py + 78 + 48 + i * UP_STEP, on = (i == up_row || up_rows() == 1);
        if (on) rbox(px + 21, ry - 3, pw - 42, UP_STEP - 2, 13, 255, 170, 0);
        if (on) rbox(px + 24, ry, pw - 48, UP_STEP - 8, 10, 235, 235, 235);
        else rbox(px + 24, ry, pw - 48, UP_STEP - 8, 10, 0x2b, 0x2b, 0x2b);
        text(font_small, row[i], px + 44, ry + 9, 0, on ? dark : white);
    }
    if (!bar_w) guide(up_rows() == 2 ? "*Up / down* choose    *A* does it    *B* later" : up_open == 2 ? "*A* stops" : "*A* closes", W / 2, H - 46, W - 40, grey);
}

/* the answer of the row chosen */
static void up_do(void)
{
    ui_dirty = 1;
    if (up_open == 4) { /* where the books are kept: to the settings, or asked again the next time */
        st_state = up_row == 0 ? 1 : 2;
        if (up_row == 0) store_ask();
        up_open = 0;
        return;
    }
    if (up_open == 1 && up_row == 0) { /* fetch it */
        up_open = 2;
        up_pct = 0;
        up_java("mangakaUpdateGet", up_new, NULL, 0);
        return;
    }
    if (up_open == 2) up_java("mangakaUpdateStop", NULL, NULL, 0);
    up_open = 0; /* later, stop, close */
    up_over = 1;
}

static void up_button(int b)
{
    ui_dirty = 1;
    if (b == SDL_CONTROLLER_BUTTON_A) up_do();
    else if (b == SDL_CONTROLLER_BUTTON_B) { up_row = 1; up_do(); }
    else if (up_rows() == 2 && (b == SDL_CONTROLLER_BUTTON_DPAD_UP || b == SDL_CONTROLLER_BUTTON_DPAD_DOWN)) up_row = !up_row;
}

/* a tap on a row is its answer */
static void up_tap(float x, float y)
{
    const int pw = UP_W, ph = up_h(), px = (W - pw) / 2, py = (H - 50 - ph) / 2;
    for (int i = 0; i < up_rows(); i++) {
        int ry = py + 78 + 48 + i * UP_STEP;
        if (x < px + 24 || x >= px + pw - 24 || y < ry - 4 || y >= ry + UP_STEP - 4) continue;
        up_row = i;
        up_do();
        return;
    }
}

/*
 * Back from a backup. The books of the zip come in as further books, after the ones that are there: nothing that
 * is there is written over. (So a backup read twice gives its books twice.) The brushes of one's own and the mixing
 * pad come along only where there are none yet. On the Brick the zip is the latest backup in the folder on Google
 * Drive; on a tablet Android lets the user pick the file.
 */
typedef struct { const unsigned char *in; size_t inlen, inpos; unsigned bitbuf; int bitcnt; unsigned char *out; size_t outlen, outpos; int err; } Inf;
typedef struct { short count[16], symbol[288]; } Huf;
static int inf_bits(Inf *s, int need)
{
    unsigned v = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->inpos >= s->inlen) { s->err = 1; return 0; }
        v |= (unsigned)s->in[s->inpos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = v >> need;
    s->bitcnt -= need;
    return (int)(v & ((1u << need) - 1));
}
static int inf_decode(Inf *s, const Huf *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= inf_bits(s, 1);
        if (s->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count; first += count;
        first <<= 1; code <<= 1;
    }
    s->err = 1;
    return -1;
}
static int inf_build(Huf *h, const short *length, int n)
{
    short offs[16];
    int left = 1;
    for (int len = 0; len <= 15; len++) h->count[len] = 0;
    for (int sym = 0; sym < n; sym++) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;
    for (int len = 1; len <= 15; len++) { left <<= 1; left -= h->count[len]; if (left < 0) return left; }
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (int sym = 0; sym < n; sym++) if (length[sym]) h->symbol[offs[length[sym]]++] = (short)sym;
    return left;
}
static int inf_codes(Inf *s, const Huf *lencode, const Huf *distcode)
{
    static const short lens[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static const short lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const short dists[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const short dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    for (;;) {
        int sym = inf_decode(s, lencode);
        if (sym < 0) return -1;
        if (sym == 256) return 0;
        if (sym < 256) { if (s->outpos >= s->outlen) return -1; s->out[s->outpos++] = (unsigned char)sym; continue; }
        sym -= 257;
        if (sym >= 29) return -1;
        size_t len = (size_t)(lens[sym] + inf_bits(s, lext[sym]));
        sym = inf_decode(s, distcode);
        if (sym < 0 || sym >= 30) return -1;
        size_t dist = (size_t)(dists[sym] + inf_bits(s, dext[sym]));
        if (s->err || dist > s->outpos || s->outpos + len > s->outlen) return -1;
        while (len--) { s->out[s->outpos] = s->out[s->outpos - dist]; s->outpos++; }
    }
}
/* unpacks what a zip holds packed; 1 if it came out whole, of exactly the size named */
static int inflate_raw(const unsigned char *in, size_t inlen, unsigned char *out, size_t outlen)
{
    Inf s = { in, inlen, 0, 0, 0, out, outlen, 0, 0 };
    static Huf fixl, fixd;
    static int fixed;
    Huf lencode, distcode;
    short lengths[320];
    if (!fixed) {
        int i = 0;
        for (; i < 144; i++) lengths[i] = 8;
        for (; i < 256; i++) lengths[i] = 9;
        for (; i < 280; i++) lengths[i] = 7;
        for (; i < 288; i++) lengths[i] = 8;
        inf_build(&fixl, lengths, 288);
        for (i = 0; i < 30; i++) lengths[i] = 5;
        inf_build(&fixd, lengths, 30);
        fixed = 1;
    }
    for (int last = 0; !last;) {
        last = inf_bits(&s, 1);
        int type = inf_bits(&s, 2);
        if (s.err) return 0;
        if (type == 0) {
            s.bitbuf = 0; s.bitcnt = 0;
            if (s.inpos + 4 > s.inlen) return 0;
            size_t len = s.in[s.inpos] | ((size_t)s.in[s.inpos + 1] << 8);
            if ((len ^ 0xffff) != (size_t)(s.in[s.inpos + 2] | (s.in[s.inpos + 3] << 8))) return 0;
            s.inpos += 4;
            if (s.inpos + len > s.inlen || s.outpos + len > s.outlen) return 0;
            memcpy(s.out + s.outpos, s.in + s.inpos, len);
            s.inpos += len; s.outpos += len;
        } else if (type == 1) {
            if (inf_codes(&s, &fixl, &fixd) != 0) return 0;
        } else if (type == 2) {
            static const short order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
            int nlen = inf_bits(&s, 5) + 257, ndist = inf_bits(&s, 5) + 1, ncode = inf_bits(&s, 4) + 4, index = 0, e;
            if (s.err || nlen > 286 || ndist > 30) return 0;
            for (; index < ncode; index++) lengths[order[index]] = (short)inf_bits(&s, 3);
            for (; index < 19; index++) lengths[order[index]] = 0;
            if (s.err || inf_build(&lencode, lengths, 19) != 0) return 0;
            for (index = 0; index < nlen + ndist;) {
                int sym = inf_decode(&s, &lencode), len = 0, repeat;
                if (sym < 0) return 0;
                if (sym < 16) { lengths[index++] = (short)sym; continue; }
                if (sym == 16) { if (index == 0) return 0; len = lengths[index - 1]; repeat = 3 + inf_bits(&s, 2); }
                else if (sym == 17) repeat = 3 + inf_bits(&s, 3);
                else repeat = 11 + inf_bits(&s, 7);
                if (s.err || index + repeat > nlen + ndist) return 0;
                while (repeat--) lengths[index++] = (short)len;
            }
            if (lengths[256] == 0) return 0;
            e = inf_build(&lencode, lengths, nlen);
            if (e < 0 || (e > 0 && nlen - lencode.count[0] != 1)) return 0;
            e = inf_build(&distcode, lengths + nlen, ndist);
            if (e < 0 || (e > 0 && ndist - distcode.count[0] != 1)) return 0;
            if (inf_codes(&s, &lencode, &distcode) != 0) return 0;
        } else return 0;
    }
    return s.outpos == s.outlen;
}
static unsigned zip_rd(const unsigned char *p, int n) { unsigned v = 0; for (int i = 0; i < n; i++) v |= (unsigned)p[i] << (8 * i); return v; }
/* a name of a file as this program gives them: letters, digits, dot, line; nothing that leads elsewhere */
static int zip_plain(const char *s, size_t n)
{
    if (!n || n > 60 || s[0] == '.') return 0;
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '.' && s[i] != '_' && s[i] != '-') return 0;
    return 1;
}
#define RESTORE_BOOKS 400
/* the books of this zip become further books; how many came in is returned in books. 1: read; 0: it is no backup */
static int restore_zip(const char *path, int *books, int *bad)
{
    FILE *f = fopen(path, "rb");
    struct stat st;
    int old_id[RESTORE_BOOKS], new_id[RESTORE_BOOKS], nb = 0, next = 1, *have = NULL, ok = 0;
    *books = *bad = 0;
    if (!f) return 0;
    if (fstat(fileno(f), &st) != 0 || st.st_size < 22 || st.st_size > 0x7fffffffL) { fclose(f); return 0; }
    size_t zn = (size_t)st.st_size;
    unsigned char *z = malloc(zn);
    if (!z || fread(z, 1, zn, f) != zn) { free(z); fclose(f); return 0; }
    fclose(f);
    int nh = scan_ids(data_dir, "book_", "", &have);
    for (int i = 0; i < nh; i++) if (have[i] >= next) next = have[i] + 1;
    free(have);
    size_t end = zn - 22;
    while (end > 0 && zip_rd(z + end, 4) != 0x06054b50 && zn - end < 66000) end--;
    if (zip_rd(z + end, 4) == 0x06054b50) {
        size_t count = zip_rd(z + end + 10, 2), at = zip_rd(z + end + 16, 4);
        ok = 1;
        mkdir(data_dir, 0755);
        for (size_t e = 0; e < count; e++) {
            if (at + 46 > zn || zip_rd(z + at, 4) != 0x02014b50) { ok = 0; break; }
            busy_spin();
            unsigned method = zip_rd(z + at + 10, 2), crc = zip_rd(z + at + 16, 4);
            size_t cn = zip_rd(z + at + 20, 4), un = zip_rd(z + at + 24, 4), nl = zip_rd(z + at + 28, 2), loc = zip_rd(z + at + 42, 4);
            const char *name = (const char *)z + at + 46;
            if (at + 46 + nl > zn) { ok = 0; break; }
            at += 46 + nl + zip_rd(z + at + 30, 2) + zip_rd(z + at + 32, 2);
            if (nl > 10 && !memcmp(name, "MangaDraw/", 10)) { name += 10; nl -= 10; }
            /* where it goes: a file of a book, or one of the two that lie beside the books */
            char to[700] = "";
            const char *slash = memchr(name, '/', nl);
            if (!slash) {
                if ((nl == 11 && !memcmp(name, "brushes.bin", 11)) || (nl == 9 && !memcmp(name, "mixer.bin", 9))) {
                    snprintf(to, sizeof(to), "%s/%.*s", data_dir, (int)nl, name);
                    if (access(to, F_OK) == 0) to[0] = 0; /* there is one already: it stays */
                }
            } else if (slash - name == 9 && !memcmp(name, "book_", 5) && zip_plain(slash + 1, nl - 10)) {
                int id = 0, k;
                for (k = 5; k < 9 && isdigit((unsigned char)name[k]); k++) id = id * 10 + (name[k] - '0');
                if (k == 9) {
                    for (k = 0; k < nb && old_id[k] != id; k++) {}
                    if (k == nb && nb < RESTORE_BOOKS && next + nb <= 9999) {
                        char dir[600];
                        old_id[nb] = id; new_id[nb] = next + nb; nb++;
                        book_path(dir, sizeof(dir), new_id[k]);
                        mkdir(dir, 0755);
                    }
                    if (k < nb) snprintf(to, sizeof(to), "%s/book_%04d/%.*s", data_dir, new_id[k], (int)(nl - 10), slash + 1);
                }
            }
            if (!to[0]) continue;
            if (loc + 30 > zn || zip_rd(z + loc, 4) != 0x04034b50) { (*bad)++; continue; }
            size_t data = loc + 30 + zip_rd(z + loc + 26, 2) + zip_rd(z + loc + 28, 2);
            if (data + cn > zn || un > 0x3fffffff || (method != 0 && method != 8) || (method == 0 && cn != un)) { (*bad)++; continue; }
            unsigned char *d = malloc(un ? un : 1);
            int good = d && (method == 0 ? (memcpy(d, z + data, un), 1) : inflate_raw(z + data, cn, d, un)) && zip_crc(d, un) == crc;
            if (good) {
                FILE *o = fopen(to, "wb");
                good = o && fwrite(d, 1, un, o) == un;
                if (o && fclose(o) != 0) good = 0;
                if (!good) unlink(to);
            }
            if (!good) (*bad)++;
            free(d);
        }
    }
    free(z);
    sync();
    *books = nb;
    return ok;
}

#if !defined(__ANDROID__)
/* the latest backup in the folder on Google Drive, fetched to path. 1 fetched, 0 there is none, -1 no way */
static int gd_fetch_backup(const char *path, char *name, size_t nn)
{
    static char ans[12000];
    char set[5000], id[160];
    if (!gd_safe(path) || !gd_token()) return -1;
    if (!gd_folder[0]) {
        snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files?q=name%%3D%%27MangaDraw%%27%%20and%%20mimeType%%3D%%27application%%2Fvnd.google-apps.folder%%27"
                 "%%20and%%20trashed%%3Dfalse&fields=files(id)\"\nheader = \"Authorization: Bearer %s\"\n", gd_access);
        if (gd_call(set, 30, ans, sizeof(ans)) != 200) return -1;
        if (!gd_first_id(ans, gd_folder, sizeof(gd_folder))) { gd_folder[0] = 0; return 0; }
    }
    snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files?q=%%27%s%%27%%20in%%20parents%%20and%%20name%%20contains%%20%%27Mangaka_backup_%%27%%20and%%20trashed%%3Dfalse"
             "&orderBy=modifiedTime%%20desc&pageSize=1&fields=files(id%%2Cname)\"\nheader = \"Authorization: Bearer %s\"\n", gd_folder, gd_access);
    if (gd_call(set, 30, ans, sizeof(ans)) != 200) return -1;
    if (!gd_first_id(ans, id, sizeof(id))) return 0;
    if (!gd_json(strstr(ans, "\"files\""), "name", name, nn)) snprintf(name, nn, "the backup");
    snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files/%s?alt=media\"\nheader = \"Authorization: Bearer %s\"\noutput = \"%s\"\n", id, gd_access, path);
    return gd_call(set, 900, ans, sizeof(ans)) == 200 ? 1 : -1;
}
#endif

static void library_scan(void);
#ifdef __ANDROID__
static int rs_wait; /* on a tablet: Android is letting the user pick the zip */
#endif
/* the zip is here: read it, say what came of it */
static void restore_from(const char *path, const char *name)
{
    int books = 0, bad = 0;
    if (!restore_zip(path, &books, &bad)) snprintf(export_msg, sizeof(export_msg), "That is no backup of Mangaka. Nothing was changed.");
    else if (!books) snprintf(export_msg, sizeof(export_msg), "There are no books in %s.", name);
    else if (bad) snprintf(export_msg, sizeof(export_msg), "%d book%s came back from %s, but %d file%s could not be read.", books, books == 1 ? "" : "s", name, bad, bad == 1 ? "" : "s");
    else snprintf(export_msg, sizeof(export_msg), "%d book%s came back from %s, after the ones that were here.", books, books == 1 ? "" : "s", name);
    printf("restore: %d books, %d bad\n", books, bad);
    fflush(stdout);
    unlink(path);
    library_scan();
    ui_dirty = 1;
}
static void restore_begin(void)
{
    char dir[600], path[700];
    const char *test = getenv("MANGADRAW_RESTORE"); /* (to try it out: the zip to read) */
    snprintf(dir, sizeof(dir), "%s/import", work());
    snprintf(path, sizeof(path), "%s/restore.zip", dir);
    mkdir(work(), 0755);
    mkdir(dir, 0755);
    if (test) {
        FILE *a = fopen(test, "rb"), *b = a ? fopen(path, "wb") : NULL;
        char buf[65536];
        size_t r;
        while (b && (r = fread(buf, 1, sizeof(buf), a)) > 0) fwrite(buf, 1, r, b);
        if (a) fclose(a);
        if (b) fclose(b);
        restore_from(path, "the backup");
        rmdir(dir);
        return;
    }
#ifdef __ANDROID__
    unlink(path);
    up_java("mangakaPick", NULL, NULL, 0);
    rs_wait = 1;
    snprintf(export_msg, sizeof(export_msg), "Choose the backup, a zip file ...");
#else
    char name[200] = "";
    if (!(gd_setup() && gd_refresh[0])) { snprintf(export_msg, sizeof(export_msg), "Not signed in to Google Drive: export something first, then the backup can be fetched."); rmdir(dir); return; }
    snprintf(export_msg, sizeof(export_msg), "Fetching the latest backup from Google Drive ...");
    busy_begin();
    int got = gd_fetch_backup(path, name, sizeof(name));
    busy_end();
    if (got > 0) restore_from(path, name);
    else { unlink(path); snprintf(export_msg, sizeof(export_msg), got == 0 ? "There is no backup in the folder MangaDraw on Google Drive." : "The backup could not be fetched. Is the Wi-Fi on?"); }
    rmdir(dir);
#endif
}
/* called again and again while the list of books is shown; 1: the picture has to be made again */
static int rs_tick(void)
{
#ifdef __ANDROID__
    static Uint32 next;
    char st[32], path[700];
    Uint32 now = SDL_GetTicks();
    if (!rs_wait || !SDL_TICKS_PASSED(now, next)) return 0;
    next = now + 300;
    up_java("mangakaPickState", NULL, st, sizeof(st));
    if (!strcmp(st, "ready")) {
        rs_wait = 0;
        snprintf(path, sizeof(path), "%s/import/restore.zip", work());
        restore_from(path, "the backup");
        return 1;
    }
    if (!strcmp(st, "none")) { rs_wait = 0; export_msg[0] = 0; return 1; }
#endif
    return 0;
}

/* A PDF needs no fineness, unless a layer of it holds softening or dragging lines: then the window asks, in a
   second step. ex_res: that step is shown, for the kind ex_kind; its rows are 300, 600 and, on a tablet, 1200. */
static int ex_res, ex_kind;
static int ex_res_dpi(int row) { return row == 1 ? 600 : row == 2 ? 1200 : 300; }
static int ex_rows(void) { return ex_res ? (bar_w ? 3 : 2) : ex_kinds(); }
#define EX_KINDS ex_rows()

/* whether any of these pages has such lines on a layer that is shown */
static int pages_have_mods(int book, const int *pages, int n)
{
    int any = 0;
    for (int i = 0; i < n && !any; i++) {
        page_load(book, pages[i]);
        for (int k = 0; k < nstrokes && !any; k++) any = stroke_mod(&strokes[k]) && lay_vis[strokes[k].layer];
        strokes_clear();
    }
    page_paper.fmt = -1;
    paper_apply(&page_paper);
    return any;
}

static void ex_button(int b)
{
    int in_book = (mode == MODE_BOOK);
    ui_dirty = 1;
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP:   if (ex_row > 0) ex_row--; return;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: if (ex_row < EX_KINDS - 1) ex_row++; return;
    case SDL_CONTROLLER_BUTTON_B:
        if (ex_res) { ex_res = 0; ex_row = ex_kind; return; } /* back to the kinds */
        ex_open = 0;
        return;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: ex_open = 0; ex_res = 0; return;
    case SDL_CONTROLLER_BUTTON_A: break;
    default: return;
    }
    if (!ex_res && ex_row == ex_restore_row()) { /* books back from a backup */
        ex_open = 0;
        restore_begin();
        return;
    }
    if (!ex_res && ex_row == ex_backup_row()) { /* all the books, as they are */
        ex_open = 0;
        snprintf(export_msg, sizeof(export_msg), "Backup in progress");
        busy_begin();
        export_backup();
        busy_end();
        return;
    }
    /* in a book, PDF and PNG are the selected page; the mini manga, and everything in the library, is the whole book */
    int kind = ex_res ? ex_kind : ex_row, dpi = ex_res ? ex_res_dpi(ex_row) : ex_dpi(ex_row);
    int one = in_book && sel_page < npages && kind != EX_MINI;
    int book = in_book ? cur_book : book_ids[sel_book], *ids = NULL, n = 1;
    if (!one) {
        char dir[600];
        book_path(dir, sizeof(dir), book);
        n = scan_ids(dir, "page_", ".mdp", &ids);
    }
    const int *pages = one ? &page_ids[sel_page] : ids;
    if (!ex_res && kind < EX_PNG && n > 0 && pages_have_mods(book, pages, kind == EX_MINI && n > MINI_PAGES ? MINI_PAGES : n)) {
        ex_res = 1; /* first: how fine */
        ex_kind = kind;
        ex_row = 0;
        free(ids);
        return;
    }
    ex_open = 0;
    ex_res = 0;
    {   /* it can take a while: say so first */
        const char *what = kind == EX_PDF ? "PDF" : kind == EX_MINI ? "mini manga" : dpi <= 300 ? "PNG" : "PNG, this takes a while";
        if (kind < EX_PNG && dpi > 300) what = kind == EX_PDF ? "PDF, this takes a while" : "mini manga, this takes a while";
        snprintf(export_msg, sizeof(export_msg), gd_setup() && gd_refresh[0] ? "Making the %s and sending it to Google Drive ..." : "Making the %s ...", what);
        busy_begin();
    }
    if (n < 1) snprintf(export_msg, sizeof(export_msg), "This book has no pages to export.");
    else if (kind >= EX_PNG) export_png(book, pages, n, one ? sel_page + 1 : 0, dpi);
    else export_pdf(book, pages, n, one ? sel_page + 1 : 0, kind == EX_MINI, dpi);
    busy_end();
    free(ids);
}

/*
 * The reader: a book as it reads. The first page alone, then the pages two by two as they face each other (on an
 * upright screen one by one). A swipe to the left turns on, one to the right turns back; two taps on a spot make
 * everything three times as large about that spot, two more bring it back. Each page is painted
 * afresh as large as it is needed; until that is done, its small picture stands in.
 */
#define RD_KEEP 6
#define RD_ZOOM 3.0f /* how much larger two taps make everything */
#define RD_MAX 24.0f /* how far two fingers may spread it */
#define RD_GAP 10 /* between the two pages of a pair */
static struct { int idx; SDL_Texture *t; int full; float asp; } rd_tex[RD_KEEP]; /* idx: which page of the book, -1 none; full: 0 its small picture, 1 painted as large as it is shown, 2 as large as it is shown enlarged; asp: how wide it is for its height */
static int rd_at;                 /* the first of the pages shown, counted from 0 */
static float rd_z = 1, rd_ox, rd_oy; /* how much larger everything is shown, and where the screen's corner has gone to */
static float rd_to, rd_fx, rd_fy; /* it grows or shrinks to that size (0: it rests), about that spot */
static int rd_note;               /* "Opening ..." is shown: a page that is on the screen is painted next */
static int rd_pinch;              /* two fingers are on it */
static Uint32 rd_moved;           /* when a stick last moved it */
/* spread far, a page's picture is too coarse: the part of it that is on the screen is painted afresh, as fine as the
   screen, and laid over it for as long as nothing moves */
static struct { SDL_Texture *t; int idx; float z, ox, oy; SDL_FRect at; } rd_sharp[2];
static void read_blunt(void)
{
    for (int j = 0; j < 2; j++) { if (rd_sharp[j].t) SDL_DestroyTexture(rd_sharp[j].t); rd_sharp[j].t = NULL; }
}
static int rd_large(void) { return rd_z > 1.01f; }
/* everything as large as z, the spot x, y of the screen staying where it is; and nothing but pages on the screen */
static void read_zoom(float z, float x, float y)
{
    z = z < 1 ? 1 : z > RD_MAX ? RD_MAX : z;
    rd_ox = x + (rd_ox - x) * z / rd_z;
    rd_oy = y + (rd_oy - y) * z / rd_z;
    rd_z = z;
    rd_ox = rd_ox > 0 ? 0 : rd_ox < W - W * z ? W - W * z : rd_ox;
    rd_oy = rd_oy > 0 ? 0 : rd_oy < H - H * z ? H - H * z : rd_oy;
}
static int rd_single(void) { return W < H; }
static int rd_first(int at) { return rd_single() || at <= 0 ? (at < 0 ? 0 : at) : ((at + 1) / 2) * 2 - 1; } /* the left page of the pair that page is in */
static int rd_count(int at) { return rd_single() || at == 0 ? 1 : (at + 1 < npages ? 2 : 1); }
static void read_free(void)
{
    read_blunt();
    for (int i = 0; i < RD_KEEP; i++) {
        if (rd_tex[i].t) SDL_DestroyTexture(rd_tex[i].t);
        rd_tex[i].t = NULL;
        rd_tex[i].idx = -1;
        rd_tex[i].full = 0;
    }
}
static void read_open(int row)
{
    if (row < 0 || row >= nbooks || book_pages[row] < 1) return;
    cur_book = book_ids[row];
    paper_use(cur_book);
    pn_load(cur_book, &book_pn);
    book_scan();
    if (npages < 1) { thumbs_free(); npages = 0; return; }
    read_free();
    rd_at = 0;
    rd_z = 1;
    rd_ox = rd_oy = rd_to = 0;
    rd_note = 0;
    read_blunt();
    mode = MODE_READ;
    ui_dirty = 1;
}
static void read_close(void)
{
    read_free();
    thumbs_free();
    npages = 0;
    library_scan();
    for (int i = 0; i < nbooks; i++)
        if (book_ids[i] == cur_book) sel_book = i;
    mode = MODE_LIBRARY;
    ui_dirty = 1;
}
static void read_turn(int d)
{
    int at = rd_first(rd_at);
    if (d > 0) { int next = at + rd_count(at); if (next < npages) rd_at = next; }
    else if (at > 0) rd_at = rd_first(at - 1);
    rd_z = 1;
    rd_ox = rd_oy = rd_to = 0;
    rd_note = 0;
    read_blunt();
    ui_dirty = 1;
}
/* where a page is kept, or will be: -1 if there is no room that may be taken */
static int read_slot(int idx, int make)
{
    int at = rd_first(rd_at), spare = -1, far = -1;
    for (int i = 0; i < RD_KEEP; i++) {
        if (rd_tex[i].idx == idx && rd_tex[i].t) return i;
        if (!rd_tex[i].t) spare = i;
        else if (far < 0 || abs(rd_tex[i].idx - at) > abs(rd_tex[far].idx - at)) far = i;
    }
    if (!make) return -1;
    if (spare < 0 && far >= 0 && abs(rd_tex[far].idx - at) > 3) { SDL_DestroyTexture(rd_tex[far].t); rd_tex[far].t = NULL; spare = far; }
    return spare;
}
typedef struct { uint32_t *px; int w, h, y; } ReadBuf;
static int read_strip(void *ctx, const uint32_t *pix, int w, int rows)
{
    ReadBuf *b = ctx;
    if (w != b->w || b->y + rows > b->h) return 0;
    memcpy(b->px + (size_t)b->y * w, pix, (size_t)rows * w * 4);
    b->y += rows;
    return 1;
}
/* the room a page has on the screen, in the book's own paper: its width and height */
static void read_room(float *pw, float *ph)
{
    float n = rd_single() ? 1 : 2, room = W - (n > 1 ? RD_GAP : 0); /* two pages stand a little apart, so that they are seen as two */
    float k = room / (n * PAGE_W_MM) < H / PAGE_H_MM ? room / (n * PAGE_W_MM) : H / PAGE_H_MM;
    *pw = PAGE_W_MM * k;
    *ph = PAGE_H_MM * k;
}
/* a page that took long to paint is kept as the reader shows it, so that it is there at once the next time: the same
   file as a small picture, under a name of its own. It counts only if it shows the page as it is now, at this size */
static int read_kept(int page, uint32_t *px, int w, int h)
{
    char path[700];
    uint32_t key[7], head[10], run[2];
    size_t n = (size_t)w * h, at = 0;
    if (!thumb_key(cur_book, page, key)) return 0;
    thumb_file(path, sizeof(path), cur_book, page, 2);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fread(head, 4, 10, f) == 10 && head[0] == TH_MARK && memcmp(head + 3, key, sizeof(key)) == 0 && head[1] == (uint32_t)w && head[2] == (uint32_t)h)
        while (at < n && fread(run, 4, 2, f) == 2 && run[0] >= 1 && run[0] <= n - at)
            for (uint32_t k = 0; k < run[0]; k++) px[at++] = run[1];
    fclose(f);
    return at == n;
}
/* page idx is painted for place i, as large as it is shown (level 1) or as it is shown enlarged (2); 1 if it was */
static int read_paint(int idx, int i, int level)
{
    float pw, ph;
    read_room(&pw, &ph);
    page_load(cur_book, page_ids[idx]); /* (a page may have a paper of its own: from here on the sizes are its own) */
    float k = pw / PAGE_W_MM < ph / PAGE_H_MM ? pw / PAGE_W_MM : ph / PAGE_H_MM;
    float fine = k * PS * ui_k * (level > 1 ? RD_ZOOM : 1);
    if (fine * PAGE_H_MM > 3200) fine = 3200 / PAGE_H_MM; /* no larger than the screen's maker draws */
    if (fine * PAGE_W_MM > 3200) fine = 3200 / PAGE_W_MM;
    ReadBuf b = { NULL, (int)(PAGE_W_MM * fine + 0.5f), (int)(PAGE_H_MM * fine + 0.5f), 0 };
    float asp = PAGE_W_MM / PAGE_H_MM;
    SDL_Texture *t = NULL;
    b.px = malloc((size_t)b.w * b.h * 4);
    if (b.px) {
        Uint32 t0 = SDL_GetTicks();
        int had = nstrokes;
        int ok = level == 1 && read_kept(page_ids[idx], b.px, b.w, b.h), kept = ok;
        if (!ok) {
            pn_show(&book_pn, idx);
            ok = page_strips(fine * 25.4f, -1, read_strip, &b);
            pn_no = -1;
            if (ok && level == 1 && SDL_GetTicks() - t0 > 150) thumb_keep(cur_book, page_ids[idx], 2, b.px, b.w, b.h); /* it took long: kept */
        }
        printf("reader: page %d, %d strokes, %dx%d, %s, %u ms\n", idx + 1, had, b.w, b.h, kept ? "kept" : ok ? "painted" : "not painted", (unsigned)(SDL_GetTicks() - t0));
        if (ok) t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, b.w, b.h);
    }
    strokes_clear();
    page_paper.fmt = -1; /* the book's paper again */
    paper_apply(&page_paper);
    if (t) {
        SDL_UpdateTexture(t, NULL, b.px, b.w * 4);
        SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear);
        if (rd_tex[i].t) SDL_DestroyTexture(rd_tex[i].t);
        rd_tex[i].t = t;
        rd_tex[i].idx = idx;
        rd_tex[i].full = level;
        rd_tex[i].asp = asp;
    }
    free(b.px);
    return t != NULL;
}
/* one page that is not painted yet is painted: first the pages shown, then, if they are shown enlarged, those as fine
   as that needs, then the pages a turn would bring. One at a time, so that a button is never kept waiting long. 1 if one was */
static int read_next(int *idx, int *slot, int *level, int *shown)
{
    int at = rd_first(rd_at), n = rd_count(at), one = rd_single();
    int want[8] = { at, n > 1 ? at + 1 : -1, at, n > 1 ? at + 1 : -1, at + n, one ? -1 : at + n + 1, at - 1, one ? -1 : at - 2 };
    for (int k = 0; k < 8; k++) {
        int i;
        *idx = want[k];
        *level = k == 2 || k == 3 ? 2 : 1;
        *shown = k < 4;
        if (*idx < 0 || *idx >= npages || (*level == 2 && !rd_large())) continue;
        i = read_slot(*idx, 0);
        if (i >= 0 && rd_tex[i].full >= *level) continue;
        if (i < 0) i = read_slot(*idx, 1);
        if (i < 0) continue;
        *slot = i;
        return 1;
    }
    return 0;
}
static int read_make(void)
{
    int idx, i, level, shown;
    return read_next(&idx, &i, &level, &shown) && read_paint(idx, i, level);
}
/* where page j of those shown stands on the screen, and the place its picture is kept at (-1: none) */
static int read_rect(int j, SDL_FRect *q, int *slot)
{
    int at = rd_first(rd_at), idx = at + j, i = read_slot(idx, 0), alone = rd_single() || at == 0;
    float pw, ph;
    read_room(&pw, &ph);
    float y0 = (H - ph) * 0.5f;
    /* the first page and a page shown alone stand in the middle; of a pair the lower number is on the left */
    float x0 = alone ? (W - pw) * 0.5f : j ? W * 0.5f + RD_GAP * 0.5f : W * 0.5f - RD_GAP * 0.5f - pw;
    if (idx >= npages) return 0;
    if (i < 0 && (i = read_slot(idx, 1)) >= 0) { /* until it is painted: its small picture */
        int tw = 0, th = 0;
        rd_tex[i].t = thumb_kept(cur_book, page_ids[idx], 1);
        rd_tex[i].idx = idx;
        rd_tex[i].full = 0;
        rd_tex[i].asp = pw / ph;
        if (rd_tex[i].t) {
            SDL_SetTextureScaleMode(rd_tex[i].t, SDL_ScaleModeLinear);
            if (!SDL_QueryTexture(rd_tex[i].t, NULL, NULL, &tw, &th) && th > 0) rd_tex[i].asp = (float)tw / th;
        }
    }
    /* a page with a paper of its own keeps its shape, inside the room a page of the book has, at the fold */
    float w = pw, h = ph, asp = i >= 0 && rd_tex[i].asp > 0 ? rd_tex[i].asp : pw / ph;
    if (asp < pw / ph) w = ph * asp; else h = pw / asp;
    float x = alone ? x0 + (pw - w) * 0.5f : j ? x0 : x0 + pw - w, y = y0 + (ph - h) * 0.5f;
    *q = (SDL_FRect){ rd_ox + x * rd_z, rd_oy + y * rd_z, w * rd_z, h * rd_z };
    *slot = i;
    return 1;
}
/* is the picture kept of page j too coarse for how large it is shown, and no finer one laid over it? */
static int read_coarse(int j)
{
    SDL_FRect q;
    int i, tw = 0, th = 0;
    if (!read_rect(j, &q, &i) || i < 0 || rd_tex[i].full < 2 || !rd_tex[i].t) return 0;
    if (q.x >= W || q.y >= H || q.x + q.w <= 0 || q.y + q.h <= 0) return 0; /* not on the screen */
    if (SDL_QueryTexture(rd_tex[i].t, NULL, NULL, &tw, &th) || q.w * ui_k * PS <= tw * 1.15f) return 0;
    return !(rd_sharp[j].t && rd_sharp[j].idx == rd_tex[i].idx && rd_sharp[j].z == rd_z && rd_sharp[j].ox == rd_ox && rd_sharp[j].oy == rd_oy);
}
/* the part of page j that is on the screen, painted as fine as the screen */
static void read_sharpen(int j)
{
    SDL_FRect q;
    int i;
    const int tw = 2048, th = 512;
    if (!read_rect(j, &q, &i) || i < 0) return;
    int idx = rd_tex[i].idx;
    float k = ui_k * PS; /* the screen's own points for one of the reader's */
    float vx0 = q.x < 0 ? 0 : q.x, vy0 = q.y < 0 ? 0 : q.y, vx1 = q.x + q.w > W ? W : q.x + q.w, vy1 = q.y + q.h > H ? H : q.y + q.h;
    int w = (int)((vx1 - vx0) * k + 0.5f), h = (int)((vy1 - vy0) * k + 0.5f);
    if (w < 1 || h < 1) return;
    uint32_t *out = malloc((size_t)w * h * 4), *buf = malloc((size_t)tw * th * 4), *lay = malloc((size_t)tw * th * 4);
    if (rd_sharp[j].t) { SDL_DestroyTexture(rd_sharp[j].t); rd_sharp[j].t = NULL; }
    if (out && buf && lay) {
        page_load(cur_book, page_ids[idx]);
        pn_show(&book_pn, idx);
        float zoom = q.w * k / PAGE_W_MM, offx = (vx0 - q.x) * k, offy = (vy0 - q.y) * k; /* points for a millimetre; where the part begins in the page */
        int ocw = CW, och = CH;
        uint32_t *all[MAX_BUFS];
        for (int b = 0; b < MAX_BUFS; b++) all[b] = lay;
        CW = tw;
        CH = th;
        min_radius_px = 0;
        for (int y0 = 0; y0 < h; y0 += th)
            for (int x0 = 0; x0 < w; x0 += tw) {
                int rows = h - y0 < th ? h - y0 : th, cols = w - x0 < tw ? w - x0 : tw;
                render_sync(buf, all, (View){ zoom, (offx + x0 + tw * 0.5f) / zoom, (offy + y0 + th * 0.5f) / zoom, 0, 1, 0 }, nstrokes);
                for (int y = 0; y < rows; y++) memcpy(out + (size_t)(y0 + y) * w + x0, buf + (size_t)y * tw, (size_t)cols * 4);
            }
        CW = ocw;
        CH = och;
        pn_no = -1;
        strokes_clear();
        page_paper.fmt = -1; /* the book's paper again */
        paper_apply(&page_paper);
        rd_sharp[j].t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
        if (rd_sharp[j].t) {
            SDL_UpdateTexture(rd_sharp[j].t, NULL, out, w * 4);
            rd_sharp[j].idx = idx;
            rd_sharp[j].z = rd_z; rd_sharp[j].ox = rd_ox; rd_sharp[j].oy = rd_oy;
            rd_sharp[j].at = (SDL_FRect){ vx0, vy0, w / k, h / k };
        }
    }
    free(out); free(buf); free(lay);
}
static void read_draw(void)
{
    int at = rd_first(rd_at), n = rd_count(at);
    SDL_SetRenderDrawColor(ren, 0x1c, 0x1c, 0x1c, 255);
    SDL_RenderClear(ren);
    for (int j = 0; j < n; j++) {
        SDL_FRect q;
        int i;
        if (!read_rect(j, &q, &i)) continue;
        SDL_SetRenderDrawColor(ren, 255, 255, 255, 255);
        SDL_RenderFillRectF(ren, &q);
        if (i >= 0 && rd_tex[i].t) SDL_RenderCopyF(ren, rd_tex[i].t, NULL, &q);
        if (i >= 0 && rd_sharp[j].t && rd_sharp[j].idx == rd_tex[i].idx && rd_sharp[j].z == rd_z && rd_sharp[j].ox == rd_ox && rd_sharp[j].oy == rd_oy)
            SDL_RenderCopyF(ren, rd_sharp[j].t, NULL, &rd_sharp[j].at);
    }
    if (rd_note) { /* a page here is about to be painted, and that may take a while */
        rbox(W / 2 - 110, H / 2 - 30, 220, 60, 14, 0, 0, 0);
        text(font_big, "Opening ...", W / 2, H / 2 - 22, 1, (SDL_Color){ 235, 235, 235, 255 });
    } else if (!bar_w && rd_z <= 1.001f) { /* the Brick: what the buttons do, and where in the book this is */
        char buf[120];
        if (n > 1) snprintf(buf, sizeof(buf), "%d - %d / %d    *B* back", at + 1, at + 2, npages);
        else snprintf(buf, sizeof(buf), "%d / %d    *B* back", at + 1, npages);
        guide_black(buf, H - 44, 36, (SDL_Color){ 200, 200, 200, 255 });
    }
}
static void read_button(int b)
{
    if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT || b == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER || b == SDL_CONTROLLER_BUTTON_A || b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) read_turn(1);
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT || b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER || b == SDL_CONTROLLER_BUTTON_DPAD_UP) read_turn(-1);
    else if (b == SDL_CONTROLLER_BUTTON_B) read_close();
}
/* the pen: a swipe turns the page; two taps right after each other make everything three times as large about that
   spot, two more bring it back; while it is large, the pen drags the picture about */
static void read_pen(void)
{
    static int was, far;
    static float x0, y0, lx, ly, tx, ty;
    static Uint32 t0, tap;
    float x = pen.sx / ui_k, y = pen.sy / ui_k;
    Uint32 now = SDL_GetTicks();
    if (rd_pinch) { was = 0; tap = 0; return; } /* two fingers: the first of them was no tap and no swipe */
    if (pen.touching) {
        if (!was) { was = 1; far = 0; x0 = lx = x; y0 = ly = y; t0 = now; }
        if (fabsf(x - x0) > 28 || fabsf(y - y0) > 28) far = 1;
        if (far && rd_large() && !rd_to) { /* dragged about */
            rd_ox += x - lx;
            rd_oy += y - ly;
            read_zoom(rd_z, 0, 0);
            ui_dirty = 1;
        }
        lx = x; ly = y;
        return;
    }
    if (!was) return;
    was = 0;
    if (!far && now - t0 < 400) { /* a tap */
        if (tap && now - tap < 450 && fabsf(x - tx) < 60 && fabsf(y - ty) < 60) { /* the second of two */
            tap = 0;
            rd_to = rd_large() ? 1 : RD_ZOOM;
            rd_fx = x;
            rd_fy = y;
            ui_dirty = 1;
        } else { tap = now ? now : 1; tx = x; ty = y; }
        return;
    }
    tap = 0;
    if (!rd_large() && fabsf(x - x0) > 50 && fabsf(x - x0) > fabsf(y - y0) * 1.2f) read_turn(x < x0 ? 1 : -1);
}
/* called again and again. The sticks, as in the drawing: the left one moves the picture about, the right one, up and
   down, makes it larger and smaller. After two taps it grows or shrinks smoothly. And when nothing else goes on, a
   page is painted; before one that is on the screen, "Opening ..." is shown first. 1 if the picture changed */
static int read_tick(float dt)
{
    float lx = axis(SDL_CONTROLLER_AXIS_LEFTX, 0), ly = axis(SDL_CONTROLLER_AXIS_LEFTY, 1), ry = axis(SDL_CONTROLLER_AXIS_RIGHTY, 4);
    if (dt > 0.1f) dt = 0.1f; /* (after a page was painted) */
    if (getenv("MANGADRAW_STICK") && sscanf(getenv("MANGADRAW_STICK"), "%f %f %f", &lx, &ly, &ry) == 3) dt = 0.03f; /* (to try the sticks) */
    if (lx != 0 || ly != 0 || ry != 0) {
        rd_to = 0;
        if (ry != 0) read_zoom(rd_z * powf(2.0f, -ry * dt / 0.6f), W * 0.5f, H * 0.5f); /* up: larger, full deflection doubles it in about 0.6 s */
        rd_ox -= lx * fabsf(lx) * 700.0f * dt; /* the further the stick is pushed, the faster */
        rd_oy -= ly * fabsf(ly) * 700.0f * dt;
        read_zoom(rd_z, 0, 0);
        rd_note = 0;
        rd_moved = SDL_GetTicks();
        return 1;
    }
    if (rd_to) {
        float z = rd_z + (rd_to - rd_z) * 0.35f;
        if (fabsf(z - rd_to) <= 0.004f) { z = rd_to; rd_to = 0; }
        read_zoom(z, rd_fx, rd_fy);
        return 1;
    }
    if (!pen.touching && !rd_pinch && !ui_dirty) {
        int idx, i, level, shown;
        if (!read_next(&idx, &i, &level, &shown)) {
            for (int j = 0; j < rd_count(rd_first(rd_at)); j++) /* spread far: what is on the screen, as fine as the screen */
                if (SDL_TICKS_PASSED(SDL_GetTicks(), rd_moved + 350) && read_coarse(j)) { read_sharpen(j); return 1; } /* (not between two pushes of a stick) */
            return 0;
        }
        if (shown && !rd_note) { /* first the note, on the screen; then the work */
            char path[700];
            struct stat sb;
            thumb_file(path, sizeof(path), cur_book, page_ids[idx], 2);
            if (level > 1 || stat(path, &sb) != 0) { rd_note = 1; return 1; } /* (one that is kept is there at once) */
        }
        rd_note = 0;
        read_paint(idx, i, level);
        return 1;
    }
    return 0;
}

static void ui_button(int b)
{
    if (up_open) { up_button(b); return; }
    if (export_msg[0] && !ex_open && !ab_open) { export_msg[0] = 0; ui_dirty = 1; return; } /* the window that says something: gone */
    if (ab_open && up_can() && b == SDL_CONTROLLER_BUTTON_A) { up_ask(); return; } /* its row: look for a newer version */
    if (ab_open) { ab_open = 0; ui_dirty = 1; return; } /* any other button closes the about window */
    if (ex_open) { ex_button(b); return; }
    if (moving) { ui_dirty = 1; move_button(b); return; }
    if (mode == MODE_BOOK && pn_open) { pn_button(b); return; }

    int in_book = (mode == MODE_BOOK);
    int count = in_book ? npages : nbooks;
    int *sel = in_book ? &sel_page : &sel_book;
    int was_armed = del_armed;
    del_armed = 0; /* anything but a second X cancels a delete */
    ui_dirty = 1;
    export_msg[0] = 0;

    if (!in_book) { /* the library is a list: one book per row */
        if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) { if (sel_book > 0) sel_book--; return; }
        if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) { if (sel_book < nbooks) sel_book++; return; }
        if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT || b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) return;
        if (b == SDL_CONTROLLER_BUTTON_Y) { if (sel_book < nbooks) title_open(); return; }
        if (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) { read_open(sel_book); return; } /* the book as it reads */
    }
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  if (*sel > 0) (*sel)--; break;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if (*sel < count) (*sel)++; break;
    case SDL_CONTROLLER_BUTTON_DPAD_UP:    if (*sel >= GRID_COLS) *sel -= GRID_COLS; break;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: /* the first place of the list stays empty: page 1 is a right-hand page */
        if (*sel + GRID_COLS <= count) *sel += GRID_COLS;
        else if ((*sel + grid_off()) / GRID_COLS < (count + grid_off()) / GRID_COLS) *sel = count;
        break;
    case SDL_CONTROLLER_BUTTON_A:
        if (!in_book) {
            if (sel_book == nbooks) { /* new, empty book: it appears in the list, selected */
                char dir[600];
                int id = nbooks ? book_ids[nbooks - 1] + 1 : 1;
                mkdir(data_dir, 0755);
                book_path(dir, sizeof(dir), id);
                if (mkdir(dir, 0755) != 0) { printf("mkdir %s: %s\n", dir, strerror(errno)); break; }
                library_scan();
                for (int i = 0; i < nbooks; i++)
                    if (book_ids[i] == id) sel_book = i;
            } else {
                book_open(book_ids[sel_book]);
            }
        } else {
            if (sel_page == npages) { /* new, empty page: it appears in the list, selected */
                int id = npages ? page_ids[npages - 1] + 1 : 1;
                if (page_create(cur_book, id)) {
                    book_scan();
                    for (int i = 0; i < npages; i++)
                        if (page_ids[i] == id) sel_page = i;
                }
            } else {
                page_open(page_ids[sel_page]);
            }
        }
        break;
    case SDL_CONTROLLER_BUTTON_B:
        if (in_book) {
            thumbs_free();
            npages = 0;
            library_scan();
            for (int i = 0; i < nbooks; i++)
                if (book_ids[i] == cur_book) sel_book = i;
            mode = MODE_LIBRARY;
        } else about_open(); /* in the library there is nowhere to go back to: B shows what this program is */
        break;
    case SDL_CONTROLLER_BUTTON_X:
        if (*sel >= count) break; /* the "+ new" tile cannot be deleted */
        if (!was_armed) { del_armed = 1; break; }
        if (in_book) {
            char path[640];
            page_path(path, sizeof(path), cur_book, page_ids[sel_page]);
            if (unlink(path) != 0) printf("delete %s: %s\n", path, strerror(errno));
            thumb_forget(cur_book, page_ids[sel_page]);
            book_scan();
            if (sel_page > npages) sel_page = npages;
        } else {
            book_delete(book_ids[sel_book]);
            library_scan();
            if (sel_book > nbooks) sel_book = nbooks;
        }
        break;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: /* export: a small window asks as what */
        if (in_book ? npages < 1 : sel_book >= nbooks) break;
        if (gd_setup() && !gd_refresh[0] && !link_declined) {
            link_open(); /* Google Drive is not connected yet: that comes first; then R1 again */
            return;
        }
        ex_open = 1;
        ex_res = 0;
        ex_row = 0;
        return;
    case SDL_CONTROLLER_BUTTON_Y: /* pick up the selected page to move it */
        if (in_book && sel_page < npages && npages > 1) moving = 1;
        break;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: /* the settings of this book: paper, page numbers; and the selected page's paper */
        if (in_book) {
            pn_open = 1;
            pn_row = 0;
            pn_page = (Paper){ -1, 0 };
            if (sel_page < npages) { /* what paper that page has is in its file */
                page_load(cur_book, page_ids[sel_page]);
                pn_page = page_paper;
                strokes_clear();
                page_paper.fmt = -1;
                paper_apply(&page_paper);
            }
        }
        break;
    default: break;
    }
    fflush(stdout);
}

static void text(TTF_Font *f, const char *str, int x, int y, int align, SDL_Color c)
{
    if (!f || !str[0]) return;
    SDL_Surface *sf = TTF_RenderUTF8_Blended(f, str, c);
    if (!sf) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren, sf);
    SDL_Rect r = { x, y, sf->w / PS, sf->h / PS }; /* the fonts are opened PS times as large, so that the letters are sharp */
    if (align == 1) r.x = x - r.w / 2;
    if (align == 2) r.x = x - r.w;
    SDL_FreeSurface(sf);
    if (!t) return;
    SDL_RenderCopy(ren, t, NULL, &r);
    SDL_DestroyTexture(t);
}

static void box(int x, int y, int w, int h, int r, int g, int b)
{
    SDL_Rect q = { x, y, w, h };
    SDL_SetRenderDrawColor(ren, (Uint8)r, (Uint8)g, (Uint8)b, 255);
    SDL_RenderFillRect(ren, &q);
}

/* a filled box with rounded corners */
static void rbox(int x, int y, int w, int h, int rad, int r, int g, int b)
{
    SDL_SetRenderDrawColor(ren, (Uint8)r, (Uint8)g, (Uint8)b, 255);
    float kx = 1, ky = 1;
    SDL_RenderGetScale(ren, &kx, &ky);
    if (ky != 1) { /* a finer screen: the corners are rounded in its own pixels */
        float R = rad * ky;
        int y0 = (int)lroundf(y * ky), n = (int)lroundf((y + h) * ky) - y0;
        for (int i = 0; i < n; i++) {
            float dy = i < R ? R - i - 0.5f : (i >= n - R ? i - (n - R) + 0.5f : 0);
            float in = dy > 0 ? roundf(R - sqrtf(R * R - dy * dy)) / kx : 0;
            SDL_FRect q = { x + in, (y0 + i + 0.05f) / ky, w - 2 * in, 1.0f / ky }; /* (each on a row of the screen: none left out, none twice) */
            SDL_RenderFillRectF(ren, &q);
        }
        return;
    }
    for (int i = 0; i < h; i++) {
        int dy = i < rad ? rad - i : (i >= h - rad ? i - (h - rad - 1) : 0);
        int in = dy > 0 ? rad - (int)lroundf(sqrtf((float)(rad * rad - dy * dy))) : 0;
        SDL_RenderDrawLine(ren, x + in, y + i, x + w - 1 - in, y + i);
    }
}

/* the library: one black row per book with its title, page count and first pages */
/* the export window, over the library or over the pages of a book */
static void ex_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 }, dark = { 20, 20, 20, 255 };
    int in_book = (mode == MODE_BOOK);
    const int pw = 620, step = 56, ph = 84 + EX_KINDS * step + 14, px = (W - pw) / 2, py = (H - 50 - ph) / 2;
    int page = in_book && sel_page < npages;
    char row[EX_MAX + 2][64];
    rbox(px - 3, py - 3, pw + 6, ph + 6, 21, 90, 90, 90);
    rbox(px, py, pw, ph, 18, 0, 0, 0);
    text(font_big, ex_res ? "Blur and smear: how fine?" : "Export", px + 30, py + 20, 0, white);
    if (page) snprintf(row[EX_PDF], sizeof(row[0]), "PDF   PAGE %d", sel_page + 1);
    else snprintf(row[EX_PDF], sizeof(row[0]), "PDF   THE WHOLE BOOK");
    snprintf(row[EX_MINI], sizeof(row[0]), "MINI MANGA   8 PAGES ON ONE SHEET");
    for (int i = EX_PNG; i < EX_MAX; i++) {
        if (page) snprintf(row[i], sizeof(row[0]), "PNG %d DPI   PAGE %d", ex_dpi(i), sel_page + 1);
        else snprintf(row[i], sizeof(row[0]), "PNG %d DPI   EVERY PAGE", ex_dpi(i));
    }
    if (!ex_res && ex_backup_row() >= 0) snprintf(row[ex_backup_row()], sizeof(row[0]), "BACKUP   ALL BOOKS AS ONE ZIP");
    if (!ex_res && ex_restore_row() >= 0) snprintf(row[ex_restore_row()], sizeof(row[0]), bar_w ? "RESTORE   BOOKS FROM A BACKUP" : "RESTORE   THE LATEST BACKUP ON DRIVE");
    for (int i = 0; ex_res && i < 3; i++) snprintf(row[i], sizeof(row[0]), "%d DPI%s", ex_res_dpi(i), i == 0 ? "" : i == 1 ? "   FINER, TAKES LONGER" : "   FINEST, TAKES A WHILE");
    for (int i = 0; i < EX_KINDS; i++) {
        int ry = py + 78 + i * step;
        if (i == ex_row) rbox(px + 21, ry - 3, pw - 42, step - 2, 13, 255, 170, 0);
        if (i == ex_row) rbox(px + 24, ry, pw - 48, step - 8, 10, 235, 235, 235);
        else rbox(px + 24, ry, pw - 48, step - 8, 10, 0x2b, 0x2b, 0x2b);
        text(font_small, row[i], px + 44, ry + 9, 0, i == ex_row ? dark : white);
    }
    if (!bar_w) guide("*Up / down* choose    *A* export    *B* back", W / 2, H - 46, W - 40, grey); /* a tablet has no line of words at the foot */
}

static void lib_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 };
    char buf[96];

    SDL_SetRenderDrawColor(ren, 0x2b, 0x2b, 0x2b, 255);
    SDL_RenderClear(ren);

    if (sel_book < lib_top) lib_top = sel_book;
    if (sel_book >= lib_top + LIB_ROWS) lib_top = sel_book - LIB_ROWS + 1;

    for (int i = lib_top; i <= nbooks && i < lib_top + LIB_ROWS; i++) {
        int x = ROW_X, y = ROW_Y + (i - lib_top) * (ROW_H + ROW_GAP), w = W - 2 * ROW_X;
        int armed = (i == sel_book && del_armed);
        if (i == sel_book) {
            if (armed) rbox(x - 5, y - 5, w + 10, ROW_H + 10, 19, 230, 40, 40);
            else rbox(x - 5, y - 5, w + 10, ROW_H + 10, 19, 255, 170, 0);
        }
        rbox(x, y, w, ROW_H, 14, 0, 0, 0);
        if (i == nbooks) { /* the "+ new" row */
            box(x + 30, y + ROW_H / 2 - 3, 40, 6, 170, 170, 170);
            box(x + 47, y + ROW_H / 2 - 20, 6, 40, 170, 170, 170);
            text(font_small, "New book", x + 92, y + ROW_H / 2 - 14, 0, grey);
            continue;
        }
        /* title (room for two lines) and page count */
        char l1[TITLE_MAX], l2[TITLE_MAX];
        title_wrap(book_name(i, buf, sizeof(buf)), l1, l2);
        text(font_small, l1, x + 24, y + 14, 0, white);
        text(font_small, l2, x + 24, y + 42, 0, white);
        snprintf(buf, sizeof(buf), "%d page%s", book_pages[i], book_pages[i] == 1 ? "" : "s");
        text(font_small, buf, x + 24, y + ROW_H - 42, 0, grey);
        /* the pages, from page 1, as many as fit */
        for (int k = 0; k < rows[i].n; k++) {
            int tx = x + 200 + k * (LT_W + 12), ty = y + (ROW_H - LT_H) / 2;
            int qw, qh;
            if (rows[i].tex[k] && SDL_QueryTexture(rows[i].tex[k], NULL, NULL, &qw, &qh) == 0) { /* its paper, in the middle of its place */
                qw /= PS; qh /= PS;
                SDL_Rect q = { tx + (LT_W - qw) / 2, ty + (LT_H - qh) / 2, qw, qh };
                SDL_RenderCopy(ren, rows[i].tex[k], NULL, &q);
            }
        }
        if (armed) {
            rbox(x + 8, y + 8, 184, ROW_H - 16, 8, 230, 40, 40); /* covers the title and page count */
            text(font_small, "Delete?", x + 98, y + ROW_H / 2 - 32, 1, white);
            if (!bar_w) text(font_small, "X again", x + 98, y + ROW_H / 2 + 2, 1, white); /* a tablet: no words about what to press, anywhere; the question mark explains */
        }
    }
    if (nbooks == 0)
        text(font_small, bar_w ? "No books yet." : "No books yet. Press A to make one.", ROW_X + 24, ROW_Y + ROW_H + 30, 0, grey);

    if (up_open) { up_draw(); return; }
    if (ex_open) { ex_draw(); return; }
    if (ab_open) { ab_draw(); return; }
    if (busy_msg[0] || export_msg[0]) { msg_draw(); return; }
    const char *hint = "*Up / down* move    *A* open / add    *L1* read    *Y* title    *X* delete    *R1* export    *B* about    *MENU* quit";
    if (bar_w) hint = ""; /* a tablet: no words about buttons, only what has to be said */
    if (del_armed) hint = bar_w ? "" : "Press *X* again to delete. Any other button cancels.";
    if (export_msg[0]) hint = export_msg;
    guide(hint, W / 2, H - 46, W - 40, del_armed ? (SDL_Color){ 255, 120, 120, 255 }
                                           : export_msg[0] ? (SDL_Color){ 130, 220, 150, 255 } : grey);
}

static void title_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 };
    char label[16];

    SDL_SetRenderDrawColor(ren, 0x2b, 0x2b, 0x2b, 255);
    SDL_RenderClear(ren);
    text(font_big, title_obj ? "Text" : title_layer >= 0 ? "Layer name" : "Book title", KB_X, 34, 0, white);

    /* the title so far, with a cursor bar after it */
    rbox(KB_X, 120, 914, 110, 14, 0, 0, 0);
    if (title_obj) { /* a text of several lines: the last three, smaller */
        const char *st[64];
        char one[OBJ_TEXT_MAX];
        int ns = 0;
        st[ns++] = title_buf;
        for (const char *c = title_buf; *c; c++)
            if (*c == '\n' && ns < 64) st[ns++] = c + 1;
        int first = ns > 3 ? ns - 3 : 0;
        for (int k = first; k < ns; k++) {
            snprintf(one, sizeof(one), "%s", st[k]);
            one[strcspn(one, "\n")] = 0;
            TTF_Font *pf = font_at(ed_font, 26); /* shown in the lettering font and the chosen style */
            if (!pf) pf = font_small;
            char *tl = one; /* of a long line, the end that fits */
            while (*tl && text_w(pf, tl) > 850) tl++;
            int y = 130 + (k - first) * 31;
            if (tl[0]) text(pf, tl, KB_X + 28, y, 0, white);
            if (k == ns - 1) box(KB_X + 28 + (tl[0] ? text_w(pf, tl) : 0) + 3, y, 3, 28, 255, 170, 0);
        }
        for (int i = 0; i < 6 + LETTER_FAMILIES; i++) {
            SDL_Rect q = ed_rect(i);
            int on = i >= 6 ? ed_font / 3 == i - 6 : (i >= 3 && ed_font % 3 == i - 3);
            char lb[24];
            if (i >= 6) snprintf(lb, sizeof(lb), "%s", ed_family_name[i - 6]);
            else if (i == 0) snprintf(lb, sizeof(lb), "SMALLER");
            else if (i == 1) snprintf(lb, sizeof(lb), "%g mm", ed_size);
            else if (i == 2) snprintf(lb, sizeof(lb), "LARGER");
            else snprintf(lb, sizeof(lb), "%s", ed_font_name[i - 3]);
            if (i == 1) rbox(q.x, q.y, q.w, q.h, 9, 0x2b, 0x2b, 0x2b);
            else rbox(q.x, q.y, q.w, q.h, 9, on ? 235 : 0, on ? 235 : 0, on ? 235 : 0);
            text(font_small, lb, q.x + q.w / 2, q.y + q.h / 2 - 14, 1, on ? (SDL_Color){ 0, 0, 0, 255 } : white);
        }
    } else {
    const char *tail = title_buf; /* of a long text, the end that fits */
    while (*tail && text_w(font_big, tail) > 850) tail++;
    text(font_big, tail, KB_X + 28, 154, 0, white);
    box(KB_X + 28 + text_w(font_big, tail) + 3, 152, 3, 44, 255, 170, 0);
    }

    for (int r = 0; r < 5; r++)
        for (int c = 0; c < (r < 4 ? kb_cols() : kb_nwide()); c++) {
            SDL_Rect q = kb_rect(r, c);
            int on = (r == 4 && c == 0 && kb_shift);
            if (r == kb_r && c == kb_c) rbox(q.x - 4, q.y - 4, q.w + 8, q.h + 8, 12, 255, 170, 0);
            if (on) rbox(q.x, q.y, q.w, q.h, 9, 235, 235, 235);
            else rbox(q.x, q.y, q.w, q.h, 9, 0, 0, 0);
            if (r < 4) {
                label[0] = (kb_shift || (title_layer >= 0 && !title_obj)) ? (char)toupper((unsigned char)kb_char(r, c)) : kb_char(r, c);
                label[1] = 0;
            } else {
                snprintf(label, sizeof(label), "%s", title_obj ? kb_wide_obj[c] : kb_wide[c]);
            }
            text(font_small, label, q.x + q.w / 2, q.y + q.h / 2 - 14, 1, on ? (SDL_Color){ 0, 0, 0, 255 } : white);
        }

    if (pen.in_range) { /* show where the pen is, for tapping the keys */
        int ix = (int)lroundf(pen.sx), iy = (int)lroundf(pen.sy);
        SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
        SDL_RenderDrawLine(ren, ix - 14, iy, ix + 14, iy);
        SDL_RenderDrawLine(ren, ix, iy - 14, ix, iy + 14);
    }
    if (!bar_w)
        guide(title_obj ? "*Arrows + A* or pen: type     *B* delete     *L1 / R1* size     *X* style     *Y* done"
                        : "*Arrows + A* type, or tap keys with the pen      *B* delete      *Y* done", W / 2, H - 46, W - 40, grey);
}

/* the screen on which Google Drive is connected: where to go on the phone, and the code to type there */
static void link_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 }, gold = { 255, 190, 60, 255 };
    SDL_SetRenderDrawColor(ren, 20, 20, 20, 255);
    SDL_RenderClear(ren);
    text(font_big, "Connect Google Drive", W / 2, 40, 1, white);
    if (link_state == LINK_WAIT) {
        int m = 9, n = (QR_N + 8) * m, x0 = 90, y0 = 150; /* a white rim four squares wide belongs to the code */
        box(x0, y0, n, n, 255, 255, 255);
        for (int y = 0; y < QR_N; y++)
            for (int x = 0; x < QR_N; x++)
                if (qr[y][x]) box(x0 + (x + 4) * m, y0 + (y + 4) * m, m, m, 0, 0, 0);
        int tx = x0 + n + 60;
        text(font_small, "1.  Scan the code with your phone, or open", tx, 170, 0, white);
        text(font_small, link_url, tx + 44, 206, 0, gold);
        text(font_small, "2.  Type this code there:", tx, 270, 0, white);
        rbox(tx + 40, 312, 380, 84, 14, 0, 0, 0);
        text(font_big, link_code, tx + 230, 334, 1, gold);
        text(font_small, "3.  Choose your Google account and allow.", tx, 430, 0, white);
        text(font_small, "Mangaka can then only reach the files", tx, 490, 0, grey);
        text(font_small, "it has sent itself, nothing else in your Drive.", tx, 522, 0, grey);
        guide(bar_w ? "Waiting for you to finish on the phone ..." : "Waiting for you to finish on the phone ...          *B* not now", W / 2, H - 46, W - 40, grey);
    } else {
        text(font_small, link_note, W / 2, H / 2 - 30, 1, link_state == LINK_DONE ? (SDL_Color){ 130, 220, 150, 255 } : white);
        if (!bar_w)
            guide(link_state == LINK_DONE ? "*A* or *B* back. Then *R1* again to export." : "*A* try again          *B* not now (exports stay on the SD card)",
                  W / 2, H - 46, W - 40, grey);
    }
}

/* A tablet held upright is too narrow for the lists and the keyboard: they are drawn smaller then. While they are
   drawn, and while the pen is looked up in them, the screen counts as wider and higher by as much. */
static int ui_w0, ui_h0, ui_on;
static void ui_units(int on)
{
    /* it may be asked for while it is on already (a tap in a list that starts work which draws the list): only the
       outermost one changes the measures, or the screen would stay too wide for good */
    if (on) {
        if (ui_on++ || ui_k == 1) return;
        ui_w0 = W; ui_h0 = H; W = (int)(W / ui_k); H = (int)(H / ui_k);
    } else {
        if (ui_on > 0 && --ui_on) return;
        if (ui_w0) { W = ui_w0; H = ui_h0; ui_w0 = 0; }
    }
}

static void ui_draw_body(void);
static void ui_draw(void)
{
    if (ui_k == 1) { ui_draw_body(); return; }
    view_scale(ui_k);
    ui_units(1);
    ui_draw_body();
    ui_units(0);
    app_view();
}

/*
 * The line that says what the Brick's buttons do. The names of the buttons, written between two stars, stand in bold.
 * What is said about one button stays together; two or more blanks part one from the next. If there is much of it
 * (five or more, or more than fits the room), it stands in two lines, about equally long. cx: the middle; y: where
 * one line would stand.
 */
static int guide_part(const char *s, int n, int x, int y, int draw, SDL_Color c)
{
    int w = 0, bold = 0;
    for (int i = 0; i < n;) {
        char seg[160];
        int k = 0;
        if (s[i] == '*') { bold = !bold; i++; continue; }
        while (i < n && s[i] != '*' && k < (int)sizeof(seg) - 1) seg[k++] = s[i++];
        seg[k] = 0;
        TTF_SetFontStyle(font_small, bold ? TTF_STYLE_BOLD : TTF_STYLE_NORMAL);
        /* a blank at the end of a piece is not counted by the font: its width is that of a letter less */
        int sw = text_w(font_small, seg), lead = 0, trail = 0;
        while (seg[lead] == ' ') lead++;
        while (k - trail > lead && seg[k - 1 - trail] == ' ') trail++;
        int blank = text_w(font_small, "a a") - text_w(font_small, "aa");
        seg[k - trail] = 0;
        sw = text_w(font_small, seg + lead) + (lead + trail) * blank;
        if (draw && seg[lead]) text(font_small, seg + lead, x + w + lead * blank, y, 0, c);
        w += sw;
    }
    TTF_SetFontStyle(font_small, TTF_STYLE_NORMAL);
    return w;
}
static int guide_one;  /* 1: all of it in one line, however much it is; 2: nothing is drawn, only measured */
static int guide_wide; /* how wide it was, in one line */
static void guide(const char *s, int cx, int y, int room, SDL_Color c)
{
    enum { MAXI = 16, GAP = 26 };
    const char *at[MAXI];
    int len[MAXI], wid[MAXI], n = 0, total = 0;
    for (const char *p = s; *p && n < MAXI;) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && !(e[0] == ' ' && e[1] == ' ')) e++;
        at[n] = p; len[n] = (int)(e - p);
        wid[n] = guide_part(p, len[n], 0, 0, 0, c);
        total += wid[n] + (n ? GAP : 0);
        n++;
        p = e;
    }
    guide_wide = total;
    if (!n || guide_one == 2) return;
    int first = n; /* how many stand in the first line */
    if (!guide_one && (n >= 5 || (n > 1 && total > room))) {
        int best = 1 << 30, run = 0;
        for (int k = 1; k < n; k++) {
            run += wid[k - 1] + (k > 1 ? GAP : 0);
            int rest = total - run - GAP, longer = run > rest ? run : rest;
            if (longer < best) { best = longer; first = k; }
        }
    }
    for (int line = 0, i = 0; line < 2 && i < n; line++) {
        int to = line ? n : first, w = 0, x;
        for (int k = i; k < to; k++) w += wid[k] + (k > i ? GAP : 0);
        x = cx - w / 2;
        for (; i < to; i++) { guide_part(at[i], len[i], x, first < n ? y - 20 + line * 28 : y, 1, c); x += wid[i] + GAP; }
    }
}
/* such a line in a black box of its own in the middle of the screen: the box is as wide as the words, which stay in one line */
static void guide_black(const char *s, int y, int h, SDL_Color c)
{
    guide_one = 2;
    guide(s, 0, 0, 0, c);
    int bw = guide_wide + 48;
    rbox(W / 2 - bw / 2, y, bw, h, 12, 0, 0, 0);
    guide_one = 1;
    guide(s, W / 2, y + h / 2 - 14, bw, c);
    guide_one = 0;
}

/* what is being done, and how far it is */
static void busy_begin(void)
{
    busy_done = busy_all = 0;
    busy_frac = 0;
    busy_slide = 1;
    snprintf(busy_msg, sizeof(busy_msg), "%s", export_msg);
    ui_draw();
    present();
    export_msg[0] = 0;
}
static void busy_show(int now)
{
    Uint32 t = SDL_GetTicks();
    if (!now && t - busy_last < 70) return;
    busy_last = t;
    ui_draw();
    present();
}
static void busy_step(int done, int all)
{
    if (!busy_msg[0]) return;
    busy_done = done;
    busy_all = all;
    busy_frac = 0;
    busy_slide = 0;
    if (getenv("MANGADRAW_BUSYSHOT") && done == atoi(getenv("MANGADRAW_BUSYSHOT"))) shot_pending = 1; /* (to see it: a picture of this step) */
    busy_show(1);
}
static void busy_part(float f)
{
    if (!busy_msg[0] || busy_all <= 0) return;
    busy_frac = f < 0 ? 0 : f > 1 ? 1 : f;
    busy_slide = 0;
    busy_show(0);
}
static void busy_spin(void)
{
    if (!busy_msg[0]) return;
    busy_slide = 1;
    busy_show(0);
}
static void busy_end(void)
{
    busy_msg[0] = 0;
    ui_dirty = 1;
}

/* what is to be said, as a window over the list. While work goes on, with a bar that fills; after it,
   with a row to tap (a tap anywhere will do) */
static void msg_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, dark = { 20, 20, 20, 255 };
    const char *m = busy_msg[0] ? busy_msg : export_msg;
    const int pw = 620, room = pw - 60, busy = busy_msg[0] != 0;
    char line[6][160];
    int nl = 0;
    line[0][0] = 0;
    for (const char *p = m; *p && nl < 6;) { /* word by word into lines that fit */
        char word[120], trial[300];
        int k = 0;
        while (*p == ' ') p++;
        if (*p == '\n') { p++; if (++nl < 6) line[nl][0] = 0; continue; } /* a new line was asked for */
        while (*p && *p != ' ' && *p != '\n' && k < (int)sizeof(word) - 1) word[k++] = *p++;
        word[k] = 0;
        if (!k) break;
        while (k > 4 && text_w(font_small, word) > room) { word[--k] = 0; word[k - 1] = word[k - 2] = word[k - 3] = '.'; } /* a word longer than the window: cut */
        snprintf(trial, sizeof(trial), "%s%s%s", line[nl], line[nl][0] ? " " : "", word);
        if (line[nl][0] && (text_w(font_small, trial) > room || strlen(trial) >= sizeof(line[0]))) {
            if (++nl >= 6) break;
            snprintf(line[nl], sizeof(line[0]), "%s", word);
        } else snprintf(line[nl], sizeof(line[0]), "%.*s", (int)sizeof(line[0]) - 1, trial);
    }
    if (nl < 6) nl++;
    const int ph = 28 + nl * 34 + (busy ? 44 : 76), px = (W - pw) / 2, py = (H - 50 - ph) / 2;
    rbox(px - 3, py - 3, pw + 6, ph + 6, 21, 90, 90, 90);
    rbox(px, py, pw, ph, 18, 0, 0, 0);
    for (int i = 0; i < nl; i++) text(font_small, line[i], px + 30, py + 22 + i * 34, 0, white);
    int y = py + 28 + nl * 34;
    if (busy) {
        rbox(px + 30, y + 6, pw - 60, 14, 7, 0x2b, 0x2b, 0x2b);
        if (busy_slide || busy_all <= 0) { /* no end known: a piece of the bar runs along it */
            int seg = 120, way = pw - 60 - seg, at = (int)(SDL_GetTicks() / 5 % (unsigned)(2 * way));
            rbox(px + 30 + (at < way ? at : 2 * way - at), y + 6, seg, 14, 7, 255, 170, 0);
        } else {
            float part = (busy_done + busy_frac) / busy_all;
            rbox(px + 30, y + 6, 14 + (int)((pw - 74) * (part > 1 ? 1 : part)), 14, 7, 255, 170, 0);
        }
    } else {
        rbox(px + 21, y + 3, pw - 42, 54, 13, 255, 170, 0);
        rbox(px + 24, y + 6, pw - 48, 48, 10, 235, 235, 235);
        text(font_small, "OK", px + 44, y + 15, 0, dark);
        if (!bar_w) guide("Any button closes", W / 2, H - 46, W - 40, (SDL_Color){ 150, 150, 150, 255 });
    }
}

/* a screen that says to wait, shown before work during which nothing else happens */
static void wait_screen(const char *msg)
{
    const SDL_Color white = { 235, 235, 235, 255 };
    if (ui_k != 1) { view_scale(ui_k); ui_units(1); }
    SDL_SetRenderDrawColor(ren, 40, 40, 40, 255);
    SDL_RenderClear(ren);
    text(font_small, msg, W / 2, H / 2 - 14, 1, white);
    if (ui_k != 1) { ui_units(0); app_view(); }
    present();
}

/* the same, as a note laid over the list that is on the screen */
static void wait_note(const char *msg)
{
    const SDL_Color black = { 0, 0, 0, 255 };
    if (mode != MODE_LIBRARY && mode != MODE_BOOK) return;
    ui_draw();
    if (ui_k != 1) { view_scale(ui_k); ui_units(1); }
    rbox(W / 2 - 174, H / 2 - 44, 348, 88, 16, 0, 0, 0);
    rbox(W / 2 - 170, H / 2 - 40, 340, 80, 12, 255, 255, 255);
    text(font_small, msg, W / 2, H / 2 - 14, 1, black);
    if (ui_k != 1) { ui_units(0); app_view(); }
    present();
}

static void ui_draw_body(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 }, dark = { 40, 40, 40, 255 };
    if (mode == MODE_LIBRARY) { lib_draw(); return; }
    if (mode == MODE_READ) { read_draw(); return; }
    if (mode == MODE_TITLE) { title_draw(); return; }
    if (mode == MODE_LINK) { link_draw(); return; }
    int in_book = (mode == MODE_BOOK);
    int count = in_book ? npages : nbooks;
    int sel = in_book ? sel_page : sel_book;
    char buf[96];

    SDL_SetRenderDrawColor(ren, 0x2b, 0x2b, 0x2b, 255);
    SDL_RenderClear(ren);

    if (in_book) {
        int pos = 1;
        for (int i = 0; i < nbooks; i++)
            if (book_ids[i] == cur_book) pos = i + 1;
        char tmp[32];
        snprintf(buf, sizeof(buf), "%s", book_name(pos - 1, tmp, sizeof(tmp)));
    } else {
        snprintf(buf, sizeof(buf), "Library");
    }
    text(font_big, buf, GRID_X + 17, 34, 0, white);
    snprintf(buf, sizeof(buf), in_book ? "%d page%s" : "%d book%s", count, count == 1 ? "" : "s");
    text(font_small, buf, W - GRID_X - 17 - 40, 44, 2, grey);

    /*
     * The pages lie as in the open book: page 1 alone on the right, then
     * pairs that face each other, close together, with room between pairs.
     */
    int *top = &grid_top;
    const int off = grid_off();
    int row = (sel + off) / GRID_COLS;
    if (row < *top) *top = row;
    if (row >= *top + GRID_ROWS) *top = row - GRID_ROWS + 1;
    int fw, fh;
    thumb_fit(THUMB_W, THUMB_H, &fw, &fh);

    /* the frames first: one round each pair, or one round each page, the number inside */
    for (int slot = *top * GRID_COLS; slot < (*top + GRID_ROWS) * GRID_COLS; slot += page_view ? 1 : 2) {
        int i = slot - off, bx, by, fwid = page_view ? THUMB_W : 2 * THUMB_W + PAIR_GAP;
        if (page_view ? (i < 0 || i > count) : (i > count || i + 1 < 0)) continue;
        grid_box(slot, *top, &bx, &by);
        rbox(bx - FRAME_PAD - 2, by - FRAME_PAD - 2, fwid + 2 * FRAME_PAD + 4, THUMB_H + 46 + 2 * FRAME_PAD + 4, 12, 0x55, 0x55, 0x55);
        rbox(bx - FRAME_PAD, by - FRAME_PAD, fwid + 2 * FRAME_PAD, THUMB_H + 46 + 2 * FRAME_PAD, 10, 0x1f, 0x1f, 0x1f);
    }
    for (int slot = *top * GRID_COLS; slot < (*top + GRID_ROWS) * GRID_COLS; slot++) {
        int i = slot - off, col = slot % GRID_COLS, bx, by;
        if (i < 0 || i > count) continue;
        grid_box(slot, *top, &bx, &by); /* the place's box */
        int tw = fw, th = fh;
        if (i == count) thumb_fit(THUMB_W * 3 / 4, THUMB_H * 3 / 4, &tw, &th);
        else if (thumbs[i]) { SDL_QueryTexture(thumbs[i], NULL, NULL, &tw, &th); tw /= PS; th /= PS; } /* a page may have a paper of its own */
        /* as a book at the fold, page by page in the middle of its frame; in the middle of the height */
        int tx = page_view ? bx + (THUMB_W - tw) / 2 : col % 2 ? bx : bx + THUMB_W - tw, ty = by + (THUMB_H - th) / 2;
        int armed = (i == sel && del_armed);

        if (i == sel) { /* selection frame; red while a delete waits for confirmation */
            if (armed) box(tx - 6, ty - 6, tw + 12, th + 12, 230, 40, 40);
            else if (moving) box(tx - 10, ty - 10, tw + 20, th + 20, 60, 150, 255);
            else box(tx - 6, ty - 6, tw + 12, th + 12, 255, 170, 0);
        }
        if (i == count) { /* the "+ new" tile */
            box(tx, ty, tw, th, 0x3c, 0x3c, 0x3c);
            box(tx + tw / 2 - 20, ty + th / 2 - 3, 40, 6, 170, 170, 170);
            box(tx + tw / 2 - 3, ty + th / 2 - 20, 6, 40, 170, 170, 170);
            text(font_small, "New page", tx + tw / 2, by + THUMB_H + 12, 1, grey);
        } else {
            box(tx, ty, tw, th, 255, 255, 255);
            if (thumbs[i]) {
                SDL_Rect q = { tx, ty, tw, th };
                SDL_RenderCopy(ren, thumbs[i], NULL, &q);
            }
            snprintf(buf, sizeof(buf), "%d", i + 1);
            text(font_small, buf, tx + tw / 2, by + THUMB_H + 12, 1, white);
        }
        if (i == sel && moving) {
            box(tx, ty + th / 2 - 18, tw, 36, 60, 150, 255);
            text(font_small, "Moving", tx + tw / 2, ty + th / 2 - 14, 1, white);
        }
        if (armed) {
            box(tx, ty + th / 2 - 34, tw, 68, 230, 40, 40);
            text(font_small, "Delete?", tx + tw / 2, ty + th / 2 - 30, 1, white);
            if (!bar_w) text(font_small, "X again", tx + tw / 2, ty + th / 2 + 2, 1, white);
        }
    }

    if (count == 0)
        text(font_small, in_book ? (bar_w ? "This book has no pages yet." : "This book has no pages yet. Press A to add one.")
                                 : (bar_w ? "No books yet." : "No books yet. Press A to make one."), GRID_X + CELL_W + 17, GRID_Y + 100, 0, grey);

    if (ex_open) { ex_draw(); return; }
    if (in_book && pn_open) { /* the settings of the book, over the pages */
        const int pw = 620, step = 56, has = sel_page < npages, nrow = has ? 8 : 6;
        const int ph = 84 + nrow * step + (has ? 34 : 14), px = (W - pw) / 2, py = (H - 50 - ph) / 2;
        char row[8][64];
        const Paper *pp = pn_page.fmt < 0 ? &book_paper : &pn_page;
        rbox(px - 3, py - 3, pw + 6, ph + 6, 21, 90, 90, 90);
        rbox(px, py, pw, ph, 18, 0, 0, 0);
        text(font_big, "Book settings", px + 30, py + 20, 0, white);
        snprintf(row[0], sizeof(row[0]), "PAPER   %s   %.0f x %.0f mm", paper_name[book_paper.fmt], PAGE_W_MM, PAGE_H_MM);
        snprintf(row[1], sizeof(row[1]), "ORIENTATION   %s", book_paper.fmt == 5 ? "-" : book_paper.land ? "LANDSCAPE" : "PORTRAIT");
        snprintf(row[2], sizeof(row[2]), "PAGE NUMBERS   %s", book_pn.on ? "ON" : "OFF");
        snprintf(row[3], sizeof(row[3]), "NUMBER AT   %s", pn_pos_name[book_pn.pos]);
        snprintf(row[4], sizeof(row[4]), "FIRST PAGE IS   %d", book_pn.start);
        snprintf(row[5], sizeof(row[5]), "NUMBER SIZE   %d mm", pn_sizes[book_pn.size]);
        if (pn_page.fmt < 0) snprintf(row[6], sizeof(row[6]), "PAGE %d PAPER   AS THE BOOK", sel_page + 1);
        else snprintf(row[6], sizeof(row[6]), "PAGE %d PAPER   %s   %.0f x %.0f mm", sel_page + 1, paper_name[pn_page.fmt],
                      paper_mm[pn_page.fmt][pn_page.land ? 1 : 0], paper_mm[pn_page.fmt][pn_page.land ? 0 : 1]);
        snprintf(row[7], sizeof(row[7]), "PAGE %d ORIENTATION   %s", sel_page + 1, pp->fmt == 5 ? "-" : pp->land ? "LANDSCAPE" : "PORTRAIT");
        for (int i = 0; i < nrow; i++) {
            int ry = py + 78 + i * step + (i >= 6 ? 20 : 0); /* the page's own rows stand a little apart */
            if (i == pn_row) rbox(px + 21, ry - 3, pw - 42, step - 2, 13, 255, 170, 0);
            if (i == pn_row) rbox(px + 24, ry, pw - 48, step - 8, 10, 235, 235, 235);
            else rbox(px + 24, ry, pw - 48, step - 8, 10, 0x2b, 0x2b, 0x2b);
            int live = i < 3 || (i < 6 ? book_pn.on : i == 6 || pn_page.fmt >= 0);
            text(font_small, row[i], px + 44, ry + 9, 0, i == pn_row ? dark : live ? white : grey);
        }
        if (!bar_w) guide("*Up / down* choose    *Left / right* change    *B* done", W / 2, H - 46, W - 40, grey);
        return;
    }
    if (busy_msg[0] || export_msg[0]) { msg_draw(); return; }
    const char *hint = in_book ? "*Arrows* move  *A* open / add  *B* back  *X* delete  *Y* move  *L1* settings  *L2* view  *R1* export  *MENU* quit"
                               : "*Arrows* move      *A* open / add      *X* delete      *R1* export      *MENU* quit";
    if (bar_w) hint = "";
    if (del_armed) hint = bar_w ? "" : "Press *X* again to delete. Any other button cancels.";
    if (moving && !bar_w) hint = "*Arrows* move the page. *A* or *Y* puts it down.";
    if (export_msg[0]) hint = export_msg;
    guide(hint, W / 2, H - 46, W - 40, del_armed ? (SDL_Color){ 255, 120, 120, 255 }
                                           : export_msg[0] ? (SDL_Color){ 130, 220, 150, 255 }
                                           : moving ? (SDL_Color){ 130, 190, 255, 255 } : grey);
}

/* the pen (or, on a tablet, a finger) taps a book in the library or a page in a book: that one is chosen */
static void button(int b);
static void list_open(int i)
{
    static int last = -1, last_mode = -1;
    static Uint32 when;
    Uint32 now = SDL_GetTicks();
    int twice = last == i && last_mode == mode && now - when < 500;
    last = i; last_mode = mode; when = now;
    if (!twice) return;
    last = -1;
    pen_block = 1; /* the pen is still down: it must not draw on the page that opens */
    button(SDL_CONTROLLER_BUTTON_A);
}

/* a second tap on the same one right after opens it, as A does */
static void list_tap(float x, float y)
{
    if (up_open) { up_tap(x, y); return; }
    if (export_msg[0] && !ex_open && !ab_open) { export_msg[0] = 0; ui_dirty = 1; return; } /* the window that says something: gone */
    if (ab_open && up_can()) { /* its row that looks for a newer version */
        const int pw = 620, ph = 84 + 9 * 44 + 20 + 64, px = (W - pw) / 2, py = (H - 50 - ph) / 2, ry = py + ph - 68;
        if (x >= px + 24 && x < px + pw - 24 && y >= ry - 4 && y < ry + 52) { up_ask(); return; }
    }
    if (ab_open) { ab_open = 0; ui_dirty = 1; return; } /* a tap anywhere closes the about window */
    if (pn_open && mode == MODE_BOOK && !ex_open) { /* the book's settings: a tap chooses a row, a tap on the chosen row changes it */
        const int pw = 620, step = 56, has = sel_page < npages, nrow = has ? 8 : 6;
        const int ph = 84 + nrow * step + (has ? 34 : 14), px = (W - pw) / 2, py = (H - 50 - ph) / 2;
        for (int i = 0; i < nrow; i++) {
            int ry = py + 78 + i * step + (i >= 6 ? 20 : 0);
            if (x < px + 24 || x >= px + pw - 24 || y < ry - 4 || y >= ry + step - 4) continue;
            if (i == pn_row) pn_button(SDL_CONTROLLER_BUTTON_A);
            else pn_row = i;
            ui_dirty = 1;
            return;
        }
        return;
    }
    if (ex_open) { /* the export window: a tap on a row exports that, a tap beside the window closes it */
        const int pw = 620, step = 56, ph = 84 + EX_KINDS * step + 14, px = (W - pw) / 2, py = (H - 50 - ph) / 2;
        ui_dirty = 1;
        if (x < px || x >= px + pw || y < py || y >= py + ph) { ex_open = 0; ex_res = 0; return; }
        for (int i = 0; i < EX_KINDS; i++) {
            int ry = py + 78 + i * step;
            if (x < px + 24 || x >= px + pw - 24 || y < ry - 4 || y >= ry + step - 4) continue;
            ex_row = i;
            ex_button(SDL_CONTROLLER_BUTTON_A);
            return;
        }
        return;
    }
    if (ex_open || moving || pn_open) return; /* a window lies over the list */
    if (mode == MODE_LIBRARY) {
        for (int i = lib_top; i <= nbooks && i < lib_top + LIB_ROWS; i++) {
            int y0 = ROW_Y + (i - lib_top) * (ROW_H + ROW_GAP);
            if (x < ROW_X || x >= W - ROW_X || y < y0 || y >= y0 + ROW_H) continue;
            sel_book = i;
            del_armed = 0;
            export_msg[0] = 0;
            ui_dirty = 1;
            list_open(i);
            return;
        }
    } else if (mode == MODE_BOOK) {
        for (int slot = grid_top * GRID_COLS; slot < (grid_top + GRID_ROWS) * GRID_COLS; slot++) {
            int i = slot - grid_off(), bx, by;
            if (i < 0 || i > npages) continue;
            grid_box(slot, grid_top, &bx, &by);
            if (x < bx || x >= bx + THUMB_W || y < by || y >= by + THUMB_H) continue;
            sel_page = i;
            del_armed = 0;
            export_msg[0] = 0;
            ui_dirty = 1;
            list_open(i);
            return;
        }
    }
}

/* in the lists the Brick's pen is somewhere on its tablet, not on the screen: a small cross shows where */
static void list_pointer(void)
{
    if (bar_w || !pen.in_range || (mode != MODE_LIBRARY && mode != MODE_BOOK)) return;
    int ix = (int)lroundf(pen.sx), iy = (int)lroundf(pen.sy);
    SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
    SDL_RenderDrawLine(ren, ix - 14, iy, ix + 14, iy);
    SDL_RenderDrawLine(ren, ix, iy - 14, ix, iy + 14);
}

/* ---------- test script (development only) ---------- */

/*
 * MANGADRAW_KEYS is a string of commands run one per frame:
 *   U D L R A B X Y  buttons     E  pen/eraser     Z  rub the eraser down the page     S  draw a synthetic stroke     .  wait
 * MANGADRAW_SHOT is a file prefix; a screenshot is saved after each command.
 */
static const char *script, *shot_prefix;
static int script_pos, shot_no, shot_pending;

static void bar_draw(void);
static void app_view(void);

/*
 * Help. A question mark in the top right corner opens a window that explains
 * what is in use right now: the tool and its variants, the open menu, the kind
 * of layer, the list on the screen. The text is put together from the pieces
 * below when the window opens, and is scrolled with the pen, a finger, the
 * D-pad or the left stick.
 *
 * In the pieces a line is a paragraph; "#" begins a heading, "-" a point of a
 * list. A line that begins with "B:" is only for the Brick, one with "T:" only
 * for a tablet.
 */
static const char HELP_VIEW[] =
    "#Moving the paper\n"
    "B:-Left stick: move. Press it for the whole page, then tap where you want to go.\n"
    "B:-Right stick up / down: zoom, about the cursor.\n"
    "B:-Right stick left / right: turn the paper. Press it: the whole page again, upright.\n"
    "T:-Two fingers: move, zoom and turn the paper, all at once.\n"
    "T:-Nearly upright snaps to upright when you lift the fingers.\n"
    "#Undo and redo\n"
    "B:-The two arrows in the lower corners, tapped with the pen: undo left, redo right.\n"
    "T:-The U and R keys on the bar.\n"
    "-There is no save button: everything is kept as you draw it.\n";

static const char HELP_PEN[] =
    "#Brushes\n"
    "The top row of the colour menu holds the tips. Tap one and the pen draws with it.\n"
    "-Round: the same width in every direction.\n"
    "-Flat nib: wide across and thin along its edge, like a calligraphy pen.\n"
    "-Rake: five fine lines side by side.\n"
    "-Dots: scatters dots along the way of the pen.\n"
    "-Pencil: keeps its width. Pressing harder makes the line more opaque, pressing lightly leaves it faint. Lines drawn over each other add up. As a fineliner it is evenly opaque.\n"
    "#Brushes of your own\n"
    "The second row of the colour menu holds brushes you make yourself. Tap an empty place for a new one; EDIT shows its settings beside the menu, with a line drawn by the brush as it is.\n"
    "-Tap the right half of a setting to step on, the left half to step back.\n"
    "-Tip: round, or flatter and flatter down to a fine edge. Angle is how a flat tip is held.\n"
    "-Points: several fine points side by side instead of one tip, and how thick each is.\n"
    "-Scatter: dots instead of a line, and how far they stray from the way of the pen.\n"
    "-Thinnest: how wide the lightest touch is, in percent of the full width. 100 never changes.\n"
    "-Opacity by pressure: pressing harder makes the line more opaque.\n"
    "-Swell and thin out: the line starts fine and ends fine. The end is shaped when the pen is lifted.\n"
    "-A line keeps the brush it was drawn with: changing or throwing away a brush leaves what is drawn as it is.\n"
    "#Blur and smear\n"
    "The last two tips have no ink. They change what the layer already holds under them.\n"
    "-Blur: softens what lies under the line. The wider the tip, the softer. Opacity is how much.\n"
    "-Smear: drags what lies under the pen along the way of the line. Opacity is how far it is dragged, up to about two widths of the tip.\n"
    "-You see what they do while you draw.\n"
    "-They are lines like any other: undo takes them back, the eraser for whole lines removes them, a selection moves them.\n"
    "-They work on their own layer only. Wide tips are the useful ones: 5 mm and up.\n"
    "#Size and opacity\n"
    "The two numbers at the top are the width in mm on the paper, and the opacity in percent.\n"
    "B:-D-pad up / down: size, 0.1 to 20 mm.\n"
    "B:-D-pad left / right: opacity, 10 to 100 %.\n"
    "T:-The two number keys on the bar: each tap goes to the next size, the next opacity.\n"
    "-See-through ink builds up where strokes cross.\n"
    "#Variants\n"
    "B:L2 goes to the next way of drawing. The icon at the top shows which one is on.\n"
    "T:The V key goes to the next way of drawing. The icon at the top shows which one is on.\n"
    "-Pressure: press harder, the line gets wider.\n"
    "-Fineliner: one even width.\n"
    "-Then both again, corrected: the jitter of the hand is smoothed out.\n"
    "-Flat nib and rake first step through three angles: level, slanted, upright.\n"
    "#Straight line and curve\n"
    "-Draw a stroke and keep the pen down.\n"
    "-Hold it still for half a second: the stroke becomes a straight line. Move the pen to aim it.\n"
    "-Hold still once more: the line becomes a curve, and the pen pulls its middle.\n"
    "-Lift the pen: done.\n"
    "With pressure on, the line keeps how hard you pressed at the start, in the middle and at the end. A dot that is held stays a dot.\n"
    "#Circles, ovals, rectangles\n"
    "-Draw a round shape or one with corners, back to where you began, and keep the pen down.\n"
    "-Hold it still for half a second: it becomes a clean oval, or a figure of straight sides with up to twelve corners.\n"
    "-Corners the hand rounded off come out sharp.\n"
    "-Nearly round becomes a circle, four nearly square corners a rectangle, nearly upright stands upright.\n"
    "-Still holding, move the pen away from the middle or towards it: the shape grows and shrinks.\n"
    "-Lift the pen: done.\n"
    "#The other tools\n"
    "B:-L1: eraser. X: lasso fill. Y: select and transform.\n"
    "T:-Brush key: eraser. The two keys below V: lasso fill, select and transform.\n"
    "-Each has its own help: switch to it and open this window again.\n";

static const char HELP_PAPER[] =
    "#The colour of the paper\n"
    "The paper is the lowest layer of the page: it cannot be deleted or moved, and it has nothing but a colour.\n"
    "-Hidden (the square in its row of the layers), the page is shown on white; a PNG of it is see-through where nothing is drawn, a PDF white.\n"
    "-Tap a colour, or one of your own colours.\n"
    "-The wheel: round it are the hues, from the middle outwards they get stronger. The slider under it goes from black to the full colour.\n"
    "-+ TO SWATCHES keeps the colour with your own colours.\n"
    "-Every page has its own paper colour. It shows in the lists, in the reader, and in PDF and PNG.\n"
    "-What the eraser takes away shows the paper. Panels are cut out in the paper's colour.\n"
    "B:-B: back to the layers.\n"
    "T:-Tap beside the menu: back to the layers.\n";
static const char HELP_ERASER[] =
    "#Three erasers\n"
    "B:L2 switches between them.\n"
    "T:The V key switches between them.\n"
    "-Rub: takes away exactly what it touches and cuts lines where it crosses them. Press lightly for a fine eraser, hard for a wide one.\n"
    "-Whole strokes: every stroke the pen touches is removed completely.\n"
    "-Lasso: draw round an area and bring the pen back to where it started. All that lies inside is rubbed out.\n"
    "#Good to know\n"
    "-The eraser has a width of its own, in mm on the paper: the pen keeps the width it had.\n"
    "B:-UP and DOWN set how wide it is.\n"
    "T:-The width key on the bar sets how wide it is.\n"
    "-It only works on the layer you are on. Ink on other layers is safe.\n"
    "-Every rub is one step for undo.\n"
    "B:-L1 goes back to the pen.\n"
    "T:-The brush key goes back to the pen.\n";

static const char HELP_LASSO[] =
    "#Lasso fill\n"
    "Draw an outline, and it is filled with the colour, opacity and tone the pen has.\n"
    "-Drag the pen for a freehand piece.\n"
    "-Lift it and put it down somewhere else for a straight edge to that spot.\n"
    "-Mix both as you like. The outline stays open until the pen comes back to where it began. Then it closes and fills.\n"
    "-Undo takes back the last piece of an open outline.\n"
    "B:-X switches the lasso off again.\n"
    "T:-The fill key switches the lasso off again.\n"
    "#Blends\n"
    "A fill can also be a blend from one colour to another, or to nothing.\n"
    "B:-L2 steps through what the lasso fills with: one colour, a blend along a line, a blend from a centre outwards. A small mark on the lasso icon shows which.\n"
    "T:-The V key steps through what the lasso fills with: one colour, a blend along a line, a blend from a centre outwards. A small mark on the lasso icon shows which.\n"
    "-A new blend shows two handles: the round one is where it starts, the square one where it ends. Drag them to place the blend.\n"
    "-It runs from the pen's colour to the second colour. The second colour has an icon of its own, half as high as the others: its menu has colours only. None there lets the blend fade to nothing.\n"
    "B:-The icon of the second colour is under the colour at the top of the screen. Tap it with the pen to pick its colour from the page; tap it once more for its menu.\n"
    "T:-The key of the second colour is under the colour key on the bar.\n"
    "-While the handles show, both menus change that blend at once.\n"
    "-The orange handle is the one the opacity goes to. Tap the other handle to switch. Opacity 0 lets that end fade to nothing.\n"
    "-With the handles showing, the same key that steps through the fills turns a line blend into a round one and back.\n"
    "-To get the handles of an older blend back, hold the pen still on it for a moment.\n"
    "-Undo takes back the last change to the blend.\n"
    "B:-B puts the handles away.\n"
    "T:-The back key puts the handles away.\n"
    "-A blend is always of solid colour. For a fade made of dots use the fading tones.\n";

static const char HELP_SECOND[] =
    "#Second colour\n"
    "A blend runs from the pen's colour to the second colour. This menu sets the second colour; it has colours only.\n"
    "-Tap a colour, or one of your own colours in the row below.\n"
    "-The white square with the red line means none: the blend fades to nothing.\n"
    "-While a blend shows its handles, the choice changes that blend at once.\n";

static const char HELP_SELECT[] =
    "#Select\n"
    "Draw an outline round what you want, as with the lasso fill: drag for freehand, lift and tap for straight edges, come back to the start to close it.\n"
    "-The ink is cut at the outline. What is inside gets a frame.\n"
    "-Only the layer you are on is cut.\n"
    "B:-Y switches the tool off again.\n"
    "T:-The select key switches the tool off again.\n";

static const char HELP_TRANSFORM[] =
    "#The frame\n"
    "-Drag inside it: move.\n"
    "-Drag a corner or an edge: scale.\n"
    "-Drag the round knob above it: turn.\n"
    "#The buttons under the picture\n"
    "-The first one names the way of working and steps to the next: SCALE, DISTORT, MESH.\n"
    "-Distort: every corner moves on its own.\n"
    "-Mesh: sixteen dots. Drag one and the drawing bends with it. The bend stays when you go back to scale.\n"
    "-FLIP H and FLIP V mirror the selection.\n"
    "-APPLY keeps it, CANCEL puts everything back as it was.\n"
    "B:-On the buttons: A apply, B cancel, L2 the next way of working.\n"
    "#Good to know\n"
    "-A straight line made of two points stays straight in a mesh; only its ends move.\n";

static const char HELP_COLOURS[] =
    "#The colour menu\n"
    "From top to bottom: brushes, colours, colours of your own, tones.\n"
    "-Tap a brush, a colour or a tone, and the pen uses it.\n"
    "-A tone replaces solid ink: dots in several densities, dots that fade, hatching, and patterns.\n"
    "-Colour and tone go together: a tone is drawn in the chosen colour.\n"
    "B:-The menu stays open until you press its button again, or B.\n"
    "T:-Tap beside the menu to close it.\n"
    "#Mixing a colour\n"
    "The mixer button in the row of brushes opens a small pad.\n"
    "-Paint: dab the chosen colour on the pad.\n"
    "-Smear: push the paint into each other. It mixes like real paint: yellow and blue give green.\n"
    "-Take up: pick a colour from the pad. The field below shows it large.\n"
    "-Add it to the swatches and it stays in the menu, in the row of your own colours.\n"
    "-Wipe cleans the pad.\n"
    "#The colour wheel\n"
    "-WHEEL, under the pad, shows a colour wheel in the pad's place. Tap it again for the pad.\n"
    "-Round the wheel are the hues; from the middle outwards they get stronger. The slider under it goes from black to the full colour.\n"
    "-The pen picks on both, and the pen's colour follows.\n";

static const char HELP_COLOURS_OBJ[] =
    "#Fill and outline\n"
    "This is the chooser for the letters of a text or a sound word.\n"
    "-Tap a colour or a tone for the part you opened it for: the fill or the outline.\n"
    "-The outline's width is a row of its own in the layer's settings.\n";

static const char HELP_LAYERS[] =
    "#The stack\n"
    "The page is a stack of layers over the paper.\n"
    "-Tap a layer: it becomes the active one. The pen works on that layer only.\n"
    "-The square at the right end of a row shows or hides the layer.\n"
    "-The slider in a row fades the whole layer.\n"
    "-PAPER, the last row, is the lowest layer. It cannot be deleted or moved. Tap it to choose the colour of the page's paper.\n"
    "-Its square hides the paper: the page is then shown on white, a PNG of it has no ground (it is see-through where nothing is drawn), a PDF a white one.\n"
    "#The keys in the menu\n"
    "-Name, delete (tap twice), up, down, and merge.\n"
    "-Merge puts an ink layer into the ink layer below it (tap twice). This cannot be undone.\n"
    "-The row of buttons adds a layer: ink, panels, bubble, text, sound, effect, helper, 3D helper.\n"
    "-With an ink layer active there is a button to clear it (tap twice): the ink goes, the layer stays.\n"
    "#Ink and special layers\n"
    "-Ink layers are drawn on. There can be six.\n"
    "-A special layer holds one object, such as a bubble. Its settings appear below the list: tap a row to step to its next value.\n"
    "-The last row of the settings turns the object into ink (tap twice). After that it can be erased and transformed like a drawing, but no longer edited.\n"
    "-All layers together: up to 48.\n"
    "B:-Buttons work too: A work on it, Y name, X delete, L1 show / hide, L2 opacity, R1 / R2 up / down, B close.\n"
    "T:-Tap beside the menu to close it.\n";

static const char HELP_PANELS[] =
    "#Masking tape\n"
    "Panels are made the way they are on paper: with tape. The tape covers the drawing below it, and what stays open are your panels, with a border.\n"
    "-Drag the pen across the page: a new strip of tape. Nearly level or upright ones are made exactly so.\n"
    "-Tap a strip to choose it. Drag its ends to move them.\n"
    "-The layer starts with tape along the four edges: the page margins.\n"
    "B:-D-pad up / down: the tape wider or narrower. The number at the top is its width in mm.\n"
    "T:-The two keys on the bar: the tape wider or narrower. The number at the top is its width in mm.\n"
    "#In the layers menu\n"
    "-Outline width and line style of the border.\n"
    "-Width of the chosen tape, or of the next ones.\n"
    "-Remove the chosen tape.\n"
    "-Add an oval frame or a frame with round corners, and size it with its handles.\n"
    "-Add a floating panel or a floating oval: a shape of its own with the same border, filled, lying on top of the tape and covering what is below.\n"
    "-A floating panel has a handle at each corner: put each where you want it. Drag inside it to move it.\n"
    "-Choose a floating one and switch it between filled and transparent: transparent is the border alone, the drawing shows through.\n"
    "-Add a free panel: tape of a free shape, with four corners to put where you want. Like the strips it covers the drawing, and where it touches tape or another free panel they become one shape with one border.\n"
    "-Start again: only the tape along the four edges is left.\n"
    "#Good to know\n"
    "-Put the panels layer above the ink it should cover, and below bubbles that may stick out of a panel.\n";

static const char HELP_BUBBLE[] =
    "#The handles\n"
    "-Blue squares: move the bubble, and size it at the corners.\n"
    "-Blue dots at the tail: where it points, and how wide it is.\n"
    "-Orange: where the text sits inside, and its angle.\n"
    "#The words\n"
    "B:-A opens the keyboard. Text can have several lines.\n"
    "T:-The pencil key opens the keyboard. Text can have several lines.\n"
    "#In the layers menu\n"
    "-Shape: round, boxed, spiky or cloud.\n"
    "-Colours: three looks, in white and black.\n"
    "-Line width, solid or dashed (a whisper).\n"
    "-Tail: pointed, or small bubbles (a thought).\n"
    "-Text size and font.\n";

static const char HELP_TEXT[] =
    "#The handles\n"
    "-Drag the text to move it.\n"
    "-The corners set how wide the lines run before they break.\n"
    "-The orange knob turns it.\n"
    "#The words\n"
    "B:-A opens the keyboard.\n"
    "T:-The pencil key opens the keyboard.\n"
    "#In the layers menu\n"
    "-Text size and font.\n"
    "-Fill and outline: each opens the chooser of colours and tones.\n"
    "-Outline width, or none.\n"
    "-Align: centre, left, right or block, for longer text.\n";

static const char HELP_SOUND[] =
    "#Every letter on its own\n"
    "A sound word is not a line of type.\n"
    "-Drag a letter: it moves alone.\n"
    "-Each letter has a knob: drag it for the letter's size and angle.\n"
    "-The orange knob turns the whole word.\n"
    "#The words\n"
    "B:-A opens the keyboard.\n"
    "T:-The pencil key opens the keyboard.\n"
    "#In the layers menu\n"
    "-Text size and font.\n"
    "-Fill and outline in any colour or tone, and the outline's width.\n"
    "-Letters back in line: every letter returns to its place.\n";

static const char HELP_EFFECT[] =
    "#The handles\n"
    "-Drag the box to move the effect, its corners to size it.\n"
    "-The knob is the centre the lines point to. With speed lines it sets their direction.\n"
    "#In the layers menu\n"
    "-Kind: focus lines, speed lines or a burst.\n"
    "-How many lines, how wide.\n"
    "-Open middle: how much room is left free in the centre.\n"
    "-Black or white lines.\n"
    "#Good to know\n"
    "-To rub out part of an effect, turn it into ink first: the last row of its settings.\n";

static const char HELP_GUIDE[] =
    "#Lines to draw along\n"
    "A helper is not part of the drawing. Draw on an ink layer while it shows.\n"
    "-Drag the vanishing points. They may lie off the page.\n"
    "#In the layers menu\n"
    "-Kind: one, two or three point perspective, spheric, a grid in mm, isometric.\n"
    "-Number of lines, or the size of the squares.\n"
    "-Line width and colour.\n"
    "#Good to know\n"
    "-A helper that is shown is exported too. Hide it in the layers menu before you export.\n";

static const char HELP_IMAGE[] =
    "#A picture on the page\n"
    "An image layer shows a picture that was brought in, a PNG or a JPEG: a sketch to draw over, a photo, a scan.\n"
    "-Drag it to move it. Drag a corner to make it larger or smaller; it keeps its shape.\n"
    "-Drag the middle of a side to stretch it that way.\n"
    "-The orange knob turns it. Near level and upright it snaps.\n"
    "-It lies in the stack like every layer: put it below the ink to draw over it, and make it fainter with the layer's opacity.\n"
    "#In the layers menu\n"
    "-Fit the page: as large as fits on the page. Cover the page: so large that nothing of the page is left open.\n"
    "-Distort: when it is on, every corner goes where you drag it and every side moves on its own, so the picture can be pulled out of shape, slanted, or laid down as if seen from the side.\n"
    "-Turn 90\xc2\xb0 and Mirror do what they say. Reset shape makes it upright and undistorted again.\n"
    "-Bring back erased: all that was rubbed out of the picture is there again.\n"
    "#Taking parts of it away\n"
    "T:-The eraser on the bar: the pen rubs the picture away where it goes, down to the clear page. Tap it again for the handles.\n"
    "T:-The lasso on the bar works like the lasso fill: go round a part with the pen, back to where you began, and all inside is taken out. Lift the pen and put it down elsewhere for a straight piece; undo takes back the last piece.\n"
    "B:-L1 is the eraser: the pen rubs the picture away where it goes. L1 again for the handles.\n"
    "T:-With the eraser on, the width button under it sets how wide it rubs.\n"
    "B:-With the eraser on, UP and DOWN set how wide it rubs.\n"
    "-The eraser's width is its own: the pen keeps the width it had.\n"
    "B:-X is the lasso, and works like the lasso fill: go round a part with the pen, back to where you began, and all inside is taken out. Lift the pen and put it down elsewhere for a straight piece; undo takes back the last piece.\n"
    "-What is taken away stays away when the picture is moved, turned or pulled out of shape. Undo brings it back, step by step.\n"
    "T:-+ IMAGE brings in another picture: Android lets you pick it, from the tablet or from Google Drive.\n"
    "B:-+ IMAGE lists the pictures in the folder MangaDraw on Google Drive that Mangaka put there itself: the pages exported as PNG. Google shows Mangaka no other files, so a picture you put into the folder yourself does not appear.\n"
    "B:-Any other picture is brought in on a tablet: a book with pictures comes to the Brick with a backup and shows them here.\n"
    "#Good to know\n"
    "-The picture is kept in the book and goes along in backups. In a PDF and a PNG it is exported with the page.\n"
    "-A picture cannot be turned into ink.\n";
static const char HELP_3D[] =
    "#A rough scene to trace\n"
    "Build a room from simple bodies, pick the shot, then draw over it on an ink layer.\n"
    "-Every body has a dot. Tap it to choose that body.\n"
    "-The chosen one gets handles for its size, and a black grip that turns it, always as seen from the camera.\n"
    "-Drag the dot to move the body.\n"
    "#The camera\n"
    "-The buttons under the picture move it: left, right, up, down, forward, back, tilt.\n"
    "B:-D-pad: the views to build in, from the top, the front and the left, without perspective. One more press: back to the camera.\n"
    "T:-The four view keys on the bar: from the top, the front, the left, and back to the camera.\n"
    "#In the layers menu\n"
    "-Camera: perspective, isometric or spheric, and its focus.\n"
    "-Add a floor, cube, cylinder, ball, figure, 3D text or a wheel.\n"
    "-A wheel is a cylinder with a hole: its handles set its outer edge, its hole and how thick it is.\n"
    "-Duplicate or remove the chosen body.\n"
    "-Solid or all lines, and the colour.\n"
    "#Good to know\n"
    "-A helper that is shown is exported too. Hide it before you export.\n";

static const char HELP_HIDDEN[] =
    "#This layer is hidden\n"
    "Nothing can be drawn on a hidden layer. Open the layers menu and tap the square at the right end of its row to show it again.\n";

static const char HELP_BOOKS[] =
    "#Books\n"
    "Every row is a book, with its first pages.\n"
    "-Tap a book to open it.\n"
    "-The last row makes a new book.\n"
    "B:-A open or add. Y the title. X delete: press it twice.\n"
    "B:-R1 export. MENU quits.\n"
    "T:-The keys on the bar: read, delete (tap twice), title, export.\n"
    "#Reading a book\n"
    "A book can be shown as it reads: the first page alone, then the pages two by two. With the screen upright, one by one.\n"
    "-Swipe to the left to turn on, to the right to turn back.\n"
    "-Tap a spot twice: everything is shown three times as large about that spot. Drag to move about. Tap twice again to see the whole pages.\n"
    "B:-L1 opens the reader for the chosen book. In it: LEFT and RIGHT turn the pages, B goes back.\n"
    "B:-The sticks work as in the drawing: the left one moves the picture about, the right one, up and down, makes it larger and smaller.\n"
    "T:-Two fingers make it larger and smaller, and move it about.\n"
    "T:-The open book on the bar does it, for the book that is chosen. In the reader the keys on the bar turn the pages and go back.\n"
    "#Backup\n"
    "The last row of the export window here packs all books into one zip file.\n"
    "B:-It goes to Google Drive, folder MangaDraw, like an export.\n"
    "T:-Android asks where it goes: Drive, mail, files.\n"
    "T:-Do it before you uninstall Mangaka: Android removes the books along with the program.\n"
    "-Unpacked, it is the folder MangaDraw as it lies on the device.\n"
    "#Back from a backup\n"
    "The row below it brings the books of a backup back.\n"
    "B:-It fetches the latest backup from the folder MangaDraw on Google Drive.\n"
    "T:-Android lets you pick the zip file: from Drive, from the files.\n"
    "-They come in as further books, after the ones that are here. Nothing is written over.\n"
    "-Read the same backup twice, and its books are here twice.\n"
    "-Nothing needs saving. Quit whenever you like.\n"
    "B:#A newer version\n"
    "B:When Mangaka starts and the Wi-Fi is on, it looks whether a newer version is out, and offers it.\n"
    "B:-UPDATE NOW fetches it, puts it in place and starts Mangaka again. Your books stay as they are.\n"
    "B:-LATER asks again the next time Mangaka starts. To look yourself: B here, then A.\n"
    "T:#A newer version\n"
    "T:When Mangaka starts and the Wi-Fi is on, it looks whether a newer version is out, and offers it.\n"
    "T:-UPDATE NOW fetches it. Android then asks once more, and puts it in place of this one.\n"
    "T:-The first time Android wants to be allowed to: switch on \"allow from this source\", then go back.\n"
    "T:-Your books stay as they are. LATER asks again the next time Mangaka starts.\n"
    "T:-To look yourself: the about window (the back key here) has a row CHECK FOR UPDATES.\n";

static const char HELP_PAGES[] =
    "#Pages\n"
    "The pages lie in pairs, as in an open book, each pair in a frame. Or page by page, each in a frame of its own.\n"
    "B:-L2 changes between the two views.\n"
    "T:-The key with the pages on the bar changes between the two views.\n"
    "-Tap a page to open it.\n"
    "-The last place adds a page.\n"
    "B:-A open or add. X delete: press it twice. B back to the books.\n"
    "B:-Y picks a page up: move it with the arrows, put it down with A or Y.\n"
    "B:-L1 the book's settings. R1 export.\n"
    "T:-The keys on the bar: delete (tap twice), move a page, settings, export.\n"
    "#Export\n"
    "-With a page chosen, that page is exported. With the place for a new page chosen, the whole book.\n";

static const char HELP_SETTINGS[] =
    "#Paper\n"
    "-The paper of the book: A5, B5, A4, B4, A3 or square, portrait or landscape. Every page gets it.\n"
    "-The last two rows give the chosen page a paper of its own.\n"
    "-Changing the paper keeps the drawing. It stays where it is, measured from the top left corner.\n"
    "-There is no resolution to choose: the drawing is made of lines, not pixels.\n"
    "#Page numbers\n"
    "-On or off, where on the page, the number of the first page, and the size.\n"
    "-They are put on every page of the book, and exported with it.\n"
    "#Changing a row\n"
    "B:-Up / down choose, left / right change, B done.\n"
    "-With the pen: tap a row to choose it, tap it again to change it.\n";

static const char HELP_EXPORT[] =
    "#Three kinds\n"
    "-PDF: lines stay lines. It prints sharp at any size.\n"
    "-Mini manga: eight pages on one sheet, with hairlines for the cut and the folds. Print, cut, fold: a booklet.\n"
    "-PNG: one picture per page, for posting or for another program. At 300 dots per inch, or finer at 600.\n"
    "T:-1200 dots per inch is there too. It takes a while and makes a large file.\n"
    "-A layer with blur or smear goes into a PDF as a picture; all other layers stay lines. The window then asks how fine that picture is to be.\n"
    "#Where it goes\n"
    "B:-To the folder MangaDraw in your Google Drive. The first time, a QR code connects the Brick through your phone.\n"
    "B:-Nothing stays on the Brick.\n"
    "T:-Android asks where to: save it, send it, or open it with another app.\n"
    "#Good to know\n"
    "-Hidden layers are not exported, shown helpers are.\n"
    "-Tap a row, or tap beside the window to leave.\n";

static float help_scroll, help_max;
static const char *help_title = "";
static char help_txt[9000];
#define HELP_LINES 320
static struct { char s[160]; char kind; } help_ln[HELP_LINES]; /* kind: 0 text, 1 heading, 2 the first line of a point, 3 its other lines */
static int help_n, help_w_made, help_h_all;

static void help_dirty(void) { need_present = 1; ui_dirty = 1; }

/* is there something to explain? */
static int help_can(void) { return mode == MODE_LIBRARY || mode == MODE_BOOK || mode == MODE_DRAW; }

static SDL_Rect help_icon_rect(void)
{
    int n = (int)(ICON_N * hud_k);
    SDL_Rect q = { W - 10 - n, mode == MODE_LIBRARY ? H - 10 - n : 10, n, n }; /* the list of books has it at the foot */
    if (bar_w) return (SDL_Rect){ -1000, -1000, 0, 0 }; /* a tablet has it on its bar */
    return q;
}
static SDL_Rect help_rect(void)
{
    int w = W - 40 > 860 ? 860 : W - 40, h = H - 40;
    SDL_Rect q = { (W - w) / 2, 20, w, h };
    return q;
}
static SDL_Rect help_close_rect(void)
{
    SDL_Rect w = help_rect(), q = { w.x + w.w - 58, w.y + 14, 44, 44 };
    return q;
}

/* a piece of text is added, without the lines that are for the other device */
static void help_add(const char *s)
{
    size_t n = strlen(help_txt);
    while (*s) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        int skip = (s[0] == 'B' && s[1] == ':' && bar_w) || (s[0] == 'T' && s[1] == ':' && !bar_w);
        if ((s[0] == 'B' || s[0] == 'T') && s[1] == ':') { s += 2; len -= 2; }
        if (!skip && n + len + 2 < sizeof(help_txt)) { memcpy(help_txt + n, s, len); n += len; help_txt[n++] = '\n'; help_txt[n] = 0; }
        s += len;
        if (*s == '\n') s++;
    }
}

/* what is in use right now, and the text for it */
static void help_make(void)
{
    help_txt[0] = 0;
    help_w_made = 0;
    if (mode == MODE_LIBRARY) {
        if (ex_open) { help_title = "Export"; help_add(HELP_EXPORT); }
        else { help_title = "Your books"; help_add(HELP_BOOKS); }
        return;
    }
    if (mode == MODE_BOOK) {
        if (ex_open) { help_title = "Export"; help_add(HELP_EXPORT); }
        else if (pn_open) { help_title = "Book settings"; help_add(HELP_SETTINGS); }
        else { help_title = "The pages of a book"; help_add(HELP_PAGES); }
        return;
    }
    int t = lay_type[lay_active];
    if (panel_open) {
        if (panel_sec == 2) { help_title = "Paper"; help_add(HELP_PAPER); return; }
        if (panel_sec) { help_title = "Second colour"; help_add(HELP_SECOND); return; }
        help_title = "Colours and tones";
        if (panel_obj) help_add(HELP_COLOURS_OBJ);
        help_add(HELP_COLOURS);
        return;
    }
    if (lpanel_open) { help_title = "Layers"; help_add(HELP_LAYERS); return; }
    if (sel_active) { help_title = "Transform"; help_add(HELP_TRANSFORM); help_add(HELP_VIEW); return; }
    if (!lay_vis[lay_active]) { help_title = "Hidden layer"; help_add(HELP_HIDDEN); return; }
    switch (t) {
    case OT_PANELS: help_title = "Panels"; help_add(HELP_PANELS); break;
    case OT_BUBBLE: help_title = "Speech bubble"; help_add(HELP_BUBBLE); break;
    case OT_TEXT:   help_title = "Text"; help_add(HELP_TEXT); break;
    case OT_SOUND:  help_title = "Sound word"; help_add(HELP_SOUND); break;
    case OT_EFFECT: help_title = "Effect"; help_add(HELP_EFFECT); break;
    case OT_GUIDE:  help_title = "Perspective helper"; help_add(HELP_GUIDE); break;
    case OT_3D:     help_title = "3D helper"; help_add(HELP_3D); break;
    case OT_IMAGE:  help_title = "Image"; help_add(HELP_IMAGE); break;
    default:
        if (tool_select) { help_title = "Select"; help_add(HELP_SELECT); }
        else if (tool_lasso) { help_title = "Lasso fill"; help_add(HELP_LASSO); }
        else if (tool_erase) { help_title = "Eraser"; help_add(HELP_ERASER); }
        else { help_title = "The pen"; help_add(HELP_PEN); }
    }
    if (t) help_add("#Every special layer\n-Like any layer it can be named, moved, faded, hidden and deleted in the layers menu.\n"
                    "-The pen does not draw here. Choose an ink layer to draw.\n");
    help_add(HELP_VIEW);
}

#define HELP_LH 30  /* a line of text */
#define HELP_HH 52  /* a heading, with the room above it */

/* the text is broken into lines that fit a window this wide */
static void help_wrap(int ww)
{
    const char *s = help_txt;
    help_n = 0;
    help_h_all = 0;
    while (*s && help_n < HELP_LINES) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        int kind = 0, room = ww;
        if (*s == '#') { kind = 1; s++; len--; }
        else if (*s == '-') { kind = 2; s++; len--; room = ww - 26; }
        size_t at = 0;
        while (at < len && help_n < HELP_LINES) {
            char line[160];
            size_t take = 0, last = 0;
            /* as many words as fit */
            while (at + take < len && take < sizeof(line) - 1) {
                size_t w = take;
                while (at + w < len && s[at + w] != ' ' && w < sizeof(line) - 1) w++;
                memcpy(line, s + at, w);
                line[w] = 0;
                if (text_w(font_small, line) > room && last > 0) break;
                last = w;
                take = w;
                while (at + take < len && s[at + take] == ' ') take++;
                if (at + w >= len) break;
            }
            if (last == 0) last = take = len - at;
            memcpy(help_ln[help_n].s, s + at, last);
            help_ln[help_n].s[last] = 0;
            help_ln[help_n].kind = (char)kind;
            help_h_all += kind == 1 ? HELP_HH : HELP_LH;
            help_n++;
            if (kind == 2) kind = 3;
            at += take > last ? take : last;
        }
        s += len;
        if (*s == '\n') s++;
    }
    help_w_made = ww;
}

static void help_clamp(void)
{
    SDL_Rect w = help_rect();
    help_max = help_h_all - (w.h - 76 - 44);
    if (help_max < 0) help_max = 0;
    if (help_scroll > help_max) help_scroll = help_max;
    if (help_scroll < 0) help_scroll = 0;
}

static void help_show(void)
{
    stroke_finish();
    help_make();
    help_scroll = 0;
    help_open = 1;
    help_dirty();
}
static void help_close(void) { help_open = 0; help_dirty(); if (mode == MODE_DRAW) startup_frames = 3; }

/* the question mark, and the window when it is open; drawn over everything else */
static void help_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 }, orange = { 255, 140, 0, 255 }, dark = { 20, 20, 20, 255 };
    if (!help_can()) { help_open = 0; return; }
    SDL_Rect q = help_icon_rect();
    int rad = (int)(11 * hud_k);
    TTF_Font *f = hud_k < 1 ? font_small : font_big;
    int was = f ? TTF_GetFontStyle(f) : 0;
    if (help_open) {
        SDL_Rect w = help_rect(), c = help_close_rect();
        int tx = w.x + 34, ww = w.w - 34 - 46, top = w.y + 76, bot = w.y + w.h - 44;
        if (help_w_made != ww) help_wrap(ww);
        help_clamp();
        rbox(w.x - 3, w.y - 3, w.w + 6, w.h + 6, 21, 90, 90, 90);
        rbox(w.x, w.y, w.w, w.h, 18, 0, 0, 0);
        text(font_big, help_title, tx, w.y + 18, 0, white);
        rbox(c.x, c.y, c.w, c.h, 10, 235, 235, 235);
        for (int i = -9; i <= 9; i++) { /* the cross that closes it */
            box(c.x + c.w / 2 + i - 1, c.y + c.h / 2 + i - 1, 3, 3, 0, 0, 0);
            box(c.x + c.w / 2 + i - 1, c.y + c.h / 2 - i - 1, 3, 3, 0, 0, 0);
        }
        box(w.x + 20, top - 8, w.w - 40, 2, 70, 70, 70);
        SDL_Rect clip = { w.x, top, w.w, bot - top };
        SDL_RenderSetClipRect(ren, &clip);
        int y = top - (int)help_scroll;
        for (int i = 0; i < help_n; i++) {
            int kind = help_ln[i].kind, h = kind == 1 ? HELP_HH : HELP_LH;
            if (y + h > top - 4 && y < bot + 4) {
                if (kind == 1) {
                    if (f) TTF_SetFontStyle(font_small, TTF_STYLE_BOLD);
                    text(font_small, help_ln[i].s, tx, y + HELP_HH - HELP_LH, 0, orange);
                    if (f) TTF_SetFontStyle(font_small, TTF_STYLE_NORMAL);
                } else {
                    if (kind == 2) rbox(tx + 4, y + 11, 8, 8, 2, 255, 140, 0);
                    text(font_small, help_ln[i].s, tx + (kind >= 2 ? 26 : 0), y, 0, white);
                }
            }
            y += h;
        }
        SDL_RenderSetClipRect(ren, NULL);
        box(w.x + 20, bot + 4, w.w - 40, 2, 70, 70, 70);
        if (help_max > 0) { /* where in the text the window is */
            int th = bot - top, bh = th * th / (help_h_all > th ? help_h_all : th);
            if (bh < 30) bh = 30;
            box(w.x + w.w - 22, top + (int)((th - bh) * help_scroll / help_max), 6, bh, 255, 140, 0);
        }
        guide(help_max <= 0 ? (bar_w ? "Tap beside the window to close" : "*B* close")
                            : bar_w ? "Drag to read on      tap beside the window to close" : "Drag, *D-pad* or *left stick* to read on      *B* close",
              w.x + w.w / 2, bot + 9, 4000, grey);
    }
    /* the question mark: lit while the window is open */
    rbox(q.x, q.y, q.w, q.h, rad, 0, 0, 0);
    if (help_open) rbox(q.x + 2, q.y + 2, q.w - 4, q.h - 4, rad - 2, 255, 140, 0);
    else rbox(q.x + 2, q.y + 2, q.w - 4, q.h - 4, rad - 2, 255, 255, 255);
    if (f) {
        TTF_SetFontStyle(f, TTF_STYLE_BOLD);
        text(f, "?", q.x + q.w / 2, q.y + q.h / 2 - (hud_k < 1 ? 15 : 22), 1, dark);
        TTF_SetFontStyle(f, was);
    }
}

/* the pen (or a finger, as the pen): opens the window, scrolls it, closes it. Returns 1 if the pen was used up here */
static int help_pen(void)
{
    static int was, eat, drag;
    static float ly;
    int fresh = pen.touching && !was;
    was = pen.touching;
    if (eat) { if (!pen.touching) eat = 0; return 1; } /* the tap that opened or closed it does nothing else */
    if (!help_can()) return 0;
    SDL_Rect q = help_icon_rect();
    int on_icon = pen.sx >= q.x - 8 && pen.sx < q.x + q.w + 8 && pen.sy >= q.y - 8 && pen.sy < q.y + q.h + 8;
    if (!help_open) {
        if (!fresh || !on_icon || cur) return 0;
        help_show();
        eat = 1;
        return 1;
    }
    if (fresh) {
        SDL_Rect w = help_rect(), c = help_close_rect();
        int out = pen.sx < w.x || pen.sx >= w.x + w.w || pen.sy < w.y || pen.sy >= w.y + w.h;
        int on_c = pen.sx >= c.x - 8 && pen.sx < c.x + c.w + 8 && pen.sy >= c.y - 8 && pen.sy < c.y + c.h + 8;
        if (out || on_c || on_icon) { help_close(); eat = 1; drag = 0; return 1; }
        drag = 1;
        ly = pen.sy;
    } else if (pen.touching && drag) {
        if (pen.sy != ly) { help_scroll -= pen.sy - ly; ly = pen.sy; help_clamp(); help_dirty(); }
    } else drag = 0;
    return 1;
}

/* a button while the window is open */
static void help_button(int b)
{
    if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) help_scroll -= 3 * HELP_LH;
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) help_scroll += 3 * HELP_LH;
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT || b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) return;
    else { help_close(); return; }
    help_clamp();
    help_dirty();
}

/* the left stick scrolls the window; returns 1 if it moved */
static int help_stick(float dt)
{
    float ly = axis(SDL_CONTROLLER_AXIS_LEFTY, 1), before = help_scroll;
    if (ly == 0) return 0;
    help_scroll += ly * fabsf(ly) * 900.0f * dt;
    help_clamp();
    if (help_scroll != before) help_dirty();
    return help_scroll != before;
}

/*
 * Pictures from Google Drive, on the Brick: "+ IMAGE" lists the PNG and JPEG files in the folder MangaDraw that the
 * program may see, the newest first, and the one picked is fetched and laid on the page. Google lets a program that
 * signs in as this one does see only the files it put there itself: so these are the pages that were exported as
 * PNG, from this Brick or another device signed in the same way.
 */
#define GP_MAX 40
#define GP_ROWS 8
static char gp_name[GP_MAX][96], gp_id[GP_MAX][160], gp_msg[200];
static int gp_n, gp_sel, gp_top, gp_job, gp_shown; /* gp_job: 1 the list is to be fetched, 2 the picture picked; once the window has been shown */
static void image_take(const char *file);
/* words, in lines that fit a width */
static void text_wrap(TTF_Font *f, const char *m, int x, int y, int room, SDL_Color c)
{
    char line[200] = "", trial[400], word[120];
    for (const char *p = m; *p;) {
        while (*p == ' ') p++;
        size_t l = strcspn(p, " ");
        if (!l) break;
        snprintf(word, sizeof(word), "%.*s", (int)(l < sizeof(word) - 1 ? l : sizeof(word) - 1), p);
        p += l;
        snprintf(trial, sizeof(trial), "%s%s%s", line, line[0] ? " " : "", word);
        if (line[0] && (text_w(f, trial) > room || strlen(trial) >= sizeof(line))) { text(f, line, x, y, 0, c); y += 34; snprintf(line, sizeof(line), "%s", word); }
        else snprintf(line, sizeof(line), "%.*s", (int)sizeof(line) - 1, trial);
    }
    if (line[0]) text(f, line, x, y, 0, c);
}
static SDL_Rect gp_rect(void) { SDL_Rect q = { W / 2 - 330, H / 2 - 250, 660, 500 }; return q; }
static SDL_Rect gp_row(int i) { SDL_Rect w = gp_rect(), q = { w.x + 20, w.y + 70 + i * 46, w.w - 40, 40 }; return q; }
static void gp_begin(void)
{
    gp_open = 1;
    gp_n = gp_sel = gp_top = 0;
    gp_job = 1;
    gp_shown = 0;
    snprintf(gp_msg, sizeof(gp_msg), "Looking in Google Drive ...");
    need_present = 1;
}
static void gp_close(void) { gp_open = 0; gp_job = 0; need_present = 1; rerender_pending = 1; }
static void gp_list(void)
{
    const char *test = getenv("MANGADRAW_GDLIST"); /* (to try it out: names, with | between them) */
    gp_msg[0] = 0;
    if (test) {
        while (*test && gp_n < GP_MAX) {
            size_t l = strcspn(test, "|");
            snprintf(gp_name[gp_n], sizeof(gp_name[0]), "%.*s", (int)l, test);
            snprintf(gp_id[gp_n++], sizeof(gp_id[0]), "test");
            test += l + (test[l] == '|');
        }
    } else {
#if !defined(__ANDROID__)
        static char ans[24000];
        char set[5000];
        if (!(gd_setup() && gd_refresh[0])) { snprintf(gp_msg, sizeof(gp_msg), "Not signed in to Google Drive: export a page to it first, then sign in."); return; }
        if (!gd_token()) { snprintf(gp_msg, sizeof(gp_msg), "Google Drive could not be reached. Is the Wi-Fi on?"); return; }
        if (!gd_folder[0]) {
            snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files?q=name%%3D%%27MangaDraw%%27%%20and%%20mimeType%%3D%%27application%%2Fvnd.google-apps.folder%%27"
                     "%%20and%%20trashed%%3Dfalse&fields=files(id)\"\nheader = \"Authorization: Bearer %s\"\n", gd_access);
            if (gd_call(set, 30, ans, sizeof(ans)) != 200) { snprintf(gp_msg, sizeof(gp_msg), "Google Drive could not be reached. Is the Wi-Fi on?"); return; }
            if (!gd_first_id(ans, gd_folder, sizeof(gd_folder))) gd_folder[0] = 0;
        }
        if (gd_folder[0]) {
            snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files?q=%%27%s%%27%%20in%%20parents%%20and%%20%%28mimeType%%3D%%27image%%2Fpng%%27%%20or%%20mimeType%%3D%%27image%%2Fjpeg%%27%%29"
                     "%%20and%%20trashed%%3Dfalse&orderBy=modifiedTime%%20desc&pageSize=%d&fields=files(id%%2Cname)\"\nheader = \"Authorization: Bearer %s\"\n", gd_folder, GP_MAX, gd_access);
            if (gd_call(set, 30, ans, sizeof(ans)) != 200) { snprintf(gp_msg, sizeof(gp_msg), "Google Drive could not be reached. Is the Wi-Fi on?"); return; }
            const char *at = strstr(ans, "\"files\"");
            while (at && gp_n < GP_MAX && (at = strstr(at, "\"id\"")) != NULL) {
                const char *next = strstr(at + 4, "\"id\"");
                if (gd_json(at, "id", gp_id[gp_n], sizeof(gp_id[0])) && gd_safe(gp_id[gp_n])) {
                    const char *nm = strstr(at, "\"name\"");
                    if (!nm || (next && nm > next) || !gd_json(nm, "name", gp_name[gp_n], sizeof(gp_name[0]))) snprintf(gp_name[gp_n], sizeof(gp_name[0]), "picture %d", gp_n + 1);
                    gp_n++;
                }
                at = next;
            }
        }
#endif
    }
    printf("google: %d pictures listed\n", gp_n);
    if (!gp_n) snprintf(gp_msg, sizeof(gp_msg), "No pictures in the folder MangaDraw that Mangaka put there. Pages exported as PNG appear here.");
}
static void gp_fetch(void)
{
    char dir[600], path[700];
    int ok = 0;
    snprintf(dir, sizeof(dir), "%s/import", work());
    snprintf(path, sizeof(path), "%s/picture", dir);
    mkdir(work(), 0755);
    mkdir(dir, 0755);
    if (getenv("MANGADRAW_GDLIST")) {
        const char *from = getenv("MANGADRAW_IMAGE");
        FILE *a = from ? fopen(from, "rb") : NULL, *b = a ? fopen(path, "wb") : NULL;
        char buf[65536];
        size_t r;
        while (b && (r = fread(buf, 1, sizeof(buf), a)) > 0) fwrite(buf, 1, r, b);
        ok = b != NULL;
        if (a) fclose(a);
        if (b) fclose(b);
    } else {
#if !defined(__ANDROID__)
        static char ans[2000];
        char set[5000];
        if (gd_safe(path) && gd_token()) {
            snprintf(set, sizeof(set), "url = \"https://www.googleapis.com/drive/v3/files/%s?alt=media\"\nheader = \"Authorization: Bearer %s\"\noutput = \"%s\"\n", gp_id[gp_sel], gd_access, path);
            ok = gd_call(set, 600, ans, sizeof(ans)) == 200;
        }
#endif
    }
    if (!ok) { unlink(path); rmdir(dir); snprintf(gp_msg, sizeof(gp_msg), "The picture could not be fetched. Is the Wi-Fi on?"); return; }
    int before = lay_n;
    image_take(path);
    unlink(path);
    rmdir(dir);
    if (lay_n == before) { snprintf(gp_msg, sizeof(gp_msg), "That picture could not be read."); return; }
    gp_close();
}
/* what waits is done once the window that says so has been shown */
static void gp_tick(void)
{
    if (!gp_open || !gp_job || !gp_shown) return;
    int job = gp_job;
    gp_job = 0;
    if (job == 1) gp_list(); else gp_fetch();
    need_present = 1;
}
static void gp_pick(void)
{
    if (gp_job || gp_n < 1) return;
    gp_job = 2;
    gp_shown = 0;
    snprintf(gp_msg, sizeof(gp_msg), "Fetching %.120s ...", gp_name[gp_sel]);
    need_present = 1;
}
static void gp_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 }, black = { 0, 0, 0, 255 };
    SDL_Rect w = gp_rect();
    if (!gp_open) return;
    rbox(w.x - 3, w.y - 3, w.w + 6, w.h + 6, 21, 90, 90, 90);
    rbox(w.x, w.y, w.w, w.h, 18, 0, 0, 0);
    text(font_big, "Pictures on Google Drive", w.x + 28, w.y + 18, 0, white);
    if (gp_job || !gp_n) text_wrap(font_small, gp_msg, w.x + 28, w.y + 90, w.w - 56, white);
    else {
        if (gp_sel < gp_top) gp_top = gp_sel;
        if (gp_sel >= gp_top + GP_ROWS) gp_top = gp_sel - GP_ROWS + 1;
        for (int i = 0; i < GP_ROWS && gp_top + i < gp_n; i++) {
            SDL_Rect q = gp_row(i);
            int on = gp_top + i == gp_sel;
            if (on) rbox(q.x, q.y, q.w, q.h, 10, 235, 235, 235); else rbox(q.x, q.y, q.w, q.h, 10, 40, 40, 40);
            text(font_small, gp_name[gp_top + i], q.x + 16, q.y + 8, 0, on ? black : white);
        }
        if (gp_msg[0]) text_wrap(font_small, gp_msg, w.x + 28, w.y + 70 + GP_ROWS * 46, w.w - 56, white);
    }
    guide(gp_n && !gp_job ? "*A* take it   *B* close" : "*B* close", w.x + w.w / 2, w.y + w.h - 34, w.w - 40, grey);
    gp_shown = 1;
}
static void gp_button(int b)
{
    if (gp_job) return;
    if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) { if (gp_sel > 0) gp_sel--; }
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) { if (gp_sel < gp_n - 1) gp_sel++; }
    else if (b == SDL_CONTROLLER_BUTTON_A) gp_pick();
    else if (b == SDL_CONTROLLER_BUTTON_B) gp_close();
    need_present = 1;
}
static void gp_pen(void)
{
    static int was;
    int fresh = pen.touching && !was;
    was = pen.touching;
    if (!fresh || gp_job) return;
    SDL_Rect w = gp_rect();
    if (pen.sx < w.x || pen.sx >= w.x + w.w || pen.sy < w.y || pen.sy >= w.y + w.h) { gp_close(); pen_block = 1; return; }
    for (int i = 0; i < GP_ROWS && gp_top + i < gp_n; i++) {
        SDL_Rect q = gp_row(i);
        if (pen.sy >= q.y && pen.sy < q.y + q.h && pen.sx >= q.x && pen.sx < q.x + q.w) { gp_sel = gp_top + i; gp_pick(); break; }
    }
    pen_block = 1;
    need_present = 1;
}

static void present(void)
{
    help_draw();
    gp_draw();
    if (bar_w) bar_draw(); /* a tablet: the bar of buttons, beside everything else */
    if (shot_pending && shot_prefix) {
        char name[600];
        if (bar_w) { SDL_RenderSetViewport(ren, NULL); SDL_RenderSetScale(ren, 1, 1); } /* the whole screen, in its own pixels */
        SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormat(0, (W + bar_w) * PS, H * PS, 24, SDL_PIXELFORMAT_BGR24);
        if (sf && SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_BGR24, sf->pixels, sf->pitch) == 0) {
            snprintf(name, sizeof(name), "%s_%02d_%c.bmp", shot_prefix, shot_no, script[script_pos - 1]);
            SDL_SaveBMP(sf, name);
        }
        SDL_FreeSurface(sf);
        if (bar_w) app_view();
        shot_no++;
        shot_pending = 0;
    }
    SDL_RenderPresent(ren);
}

/* ---------- drawing screen ---------- */

static float shown_sx = -1, shown_sy = -1;
static int shown_range;

/*
 * The tool icon at the top of the screen: a rounded square, white with a
 * black pen line while painting, black with a white eraser while erasing.
 */
#define ICON_N 52
static SDL_Texture *icon_tex[8]; /* pen, eraser, a blank one for the pen size, fineliner, lasso fill, select, eraser taking whole strokes, the eraser's lasso */

static float cov(float d) { float c = 0.5f - d * PS; return c < 0 ? 0 : c > 1 ? 1 : c; } /* d: distance in screen units */

static void icons_make(void)
{
    int N = ICON_N * PS; /* made in the screen's own pixels */
    uint32_t *px = malloc((size_t)N * N * 4);
    if (!px) return;
    for (int t = 0; t < 8; t++) {
        for (int y = 0; y < N; y++)
            for (int x = 0; x < N; x++) {
                float fx = (x + 0.5f) / PS - ICON_N * 0.5f, fy = (y + 0.5f) / PS - ICON_N * 0.5f;
                /* distance to the edge of the rounded square (negative inside) */
                float h = ICON_N * 0.5f - 1, rr = 11;
                float qx = fabsf(fx) - (h - rr), qy = fabsf(fy) - (h - rr);
                float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
                float d = sqrtf(ox * ox + oy * oy) + (qx > qy ? (qx < 0 ? qx : 0) : (qy < 0 ? qy : 0)) - rr;
                float alpha = cov(d);
                float ink; /* how much of the "other" colour this pixel has */
                if (t == 2) {
                    ink = 0;
                } else if (t == 5) {
                    /* select: a dashed frame with a handle at each corner */
                    float bx = fabsf(fx) - 12.0f, by = fabsf(fy) - 10.0f;
                    float bd = (bx > by ? bx : by);
                    float dash = fmodf(fabsf(fx) + fabsf(fy) + 1.5f, 6.0f) < 3.6f ? 1.0f : 0.0f;
                    float hx = fabsf(fabsf(fx) - 12.0f) - 3.0f, hy = fabsf(fabsf(fy) - 10.0f) - 3.0f;
                    float handle = cov(hx > hy ? hx : hy);
                    ink = cov(fabsf(bd) - 0.9f) * dash;
                    if (handle > ink) ink = handle;
                } else if (t == 4) {
                    /* lasso fill: a dashed loop, half of it filled */
                    float ex = fx / 15.0f, ey = (fy + 1.0f) / 11.0f;
                    float rr2 = sqrtf(ex * ex + ey * ey);
                    float ring = fabsf(rr2 - 1.0f) * 12.0f - 1.1f; /* about pixels from the loop */
                    float ang = atan2f(ey, ex) * (8.0f / 6.2831853f);
                    float dash = fabsf(ang - floorf(ang) - 0.5f) < 0.3f ? 1.0f : 0.0f;
                    float inside = cov((rr2 - 0.72f) * 12.0f) * cov(fx + fy * 0.6f);
                    ink = cov(ring) * dash;
                    if (inside > ink) ink = inside;
                } else if (t == 7) {
                    /* the eraser's lasso: a dashed loop with a cross in it */
                    float ex = fx / 15.0f, ey = (fy + 1.0f) / 11.0f;
                    float rr2 = sqrtf(ex * ex + ey * ey);
                    float ring = fabsf(rr2 - 1.0f) * 12.0f - 1.1f;
                    float ang = atan2f(ey, ex) * (8.0f / 6.2831853f);
                    float dash = fabsf(ang - floorf(ang) - 0.5f) < 0.3f ? 1.0f : 0.0f;
                    float a = fabsf(fx - (fy + 1.0f)) * 0.70710678f, b = fabsf(fx + (fy + 1.0f)) * 0.70710678f;
                    float cross = (a < b ? a : b) - 1.6f, far = (a > b ? a : b) - 6.0f;
                    ink = cov(ring) * dash;
                    if (cov(cross > far ? cross : far) > ink) ink = cov(cross > far ? cross : far);
                } else if (t == 6) {
                    /* the eraser that takes whole strokes: a drawn line, crossed out */
                    float wave = fabsf(fy - 6.0f * sinf(fx / 4.5f)) * 0.75f - 1.2f;
                    float a = fabsf(fx - fy) * 0.70710678f, b = fabsf(fx + fy) * 0.70710678f;
                    float cross = (a < b ? a : b) - 2.3f, far = (a > b ? a : b) - 13.0f;
                    ink = fabsf(fx) < 16.0f ? cov(wave) : 0;
                    if (cov(cross > far ? cross : far) > ink) ink = cov(cross > far ? cross : far);
                } else if (t == 0 || t == 3) {
                    /* fineliner: an even, straight line. pen: a line from thick to thin, bottom left to top right */
                    float ax = -11, ay = 11, bx = 12, by = -12, ra = t == 3 ? 2.0f : 4.2f, rb = t == 3 ? 2.0f : 0.9f;
                    float dx = bx - ax, dy = by - ay;
                    float u = ((fx - ax) * dx + (fy - ay) * dy) / (dx * dx + dy * dy);
                    if (u < 0) u = 0; else if (u > 1) u = 1;
                    float ex = fx - ax - u * dx, ey = fy - ay - u * dy;
                    ink = cov(sqrtf(ex * ex + ey * ey) - (ra + u * (rb - ra)));
                } else {
                    /* eraser: a slanted block, one half solid, one half outlined */
                    float lx = (fx - fy) * 0.70710678f, ly = (fx + fy) * 0.70710678f;
                    float bx = fabsf(lx) - 11, by = fabsf(ly) - 5;
                    float mx = bx > 0 ? bx : 0, my = by > 0 ? by : 0;
                    float bd = sqrtf(mx * mx + my * my) + (bx > by ? (bx < 0 ? bx : 0) : (by < 0 ? by : 0)) - 2.5f;
                    float outline = cov(fabsf(bd + 1.0f) - 1.0f);
                    float solid = cov(bd) * cov(lx + 2.0f);
                    ink = outline > solid ? outline : solid;
                }
                float border = cov(-(d + 2.2f)); /* a rim in the other colour so the icon shows on any background */
                if (border > ink) ink = border;
                float base = (t != 1 && t != 6 && t != 7) ? 255.0f : 0.0f, other = 255.0f - base;
                uint32_t v = (uint32_t)(base + (other - base) * ink + 0.5f);
                px[y * N + x] = ((uint32_t)(alpha * 255.0f + 0.5f) << 24) | (v << 16) | (v << 8) | v;
            }
        icon_tex[t] = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, N, N);
        if (!icon_tex[t]) break;
        SDL_UpdateTexture(icon_tex[t], NULL, px, N * 4);
        SDL_SetTextureBlendMode(icon_tex[t], SDL_BLENDMODE_BLEND);
    }
    free(px);
}

/* ---------- layers panel ---------- */

static int need_present = 1;
static int lpanel_sel; /* row under the cursor: "new layer" first (while there is room), then the layers from the top one down */
static int lpanel_del; /* X was pressed once on this row */
static int lpanel_mrg; /* "merge down" was tapped once on this row */
static int lp_clear, lp_clear_was; /* "clear this layer" was chosen once: the second time does it */
#define LP_X 52
#define LP_Y 46
#define LP_W 920
#define LP_H 684
#define LP_LIST_W 470
#define LP_ROW 62
#define LP_STEP 70
#define LP_VIS 7          /* rows of the list on screen */
#define LP_RX (LP_X + 22 + LP_LIST_W + 26) /* the column of buttons at the right */
#define LP_RW 372
/* "add" buttons: one per kind of layer. A picture is picked with Android's own window on a tablet, from Google Drive on the Brick. */
static int lp_add_n(void) { return 9; }
#define LP_ADD lp_add_n()
static int lp_focus;      /* 0: the list of layers, 1: the buttons at the right */
static int lp_paper;      /* the cursor is on the PAPER row under the list */
static int lp_item;       /* which button: first the "add" ones, then the settings of the layer under the cursor */
static int lp_scroll;
static const char *obj_type_name[] = { "INK", "PANELS", "BUBBLE", "TEXT", "EFFECT", "HELPER", "SOUND", "3D HELPER", "IMAGE" };
static const char *obj_add_name[] = { "INK", "PANELS", "BUBBLE", "TEXT", "EFFECT", "HELPER", "SOUND", "3D", "IMAGE" }; /* short: three stand in a row */

static int lp_row_z(int row) { return lay_n - 1 - row; }
static int lp_z_row(int z) { return lay_n - 1 - z; }

static void lp_see(void)
{
    if (lpanel_sel < 0) lpanel_sel = 0;
    if (lpanel_sel > lay_n - 1) lpanel_sel = lay_n - 1;
    int see = lp_paper ? lay_n : lpanel_sel; /* the paper is the row after the last layer */
    if (see < lp_scroll) lp_scroll = see;
    if (see >= lp_scroll + LP_VIS) lp_scroll = see - LP_VIS + 1;
    if (lp_scroll > lay_n + 1 - LP_VIS) lp_scroll = lay_n + 1 - LP_VIS;
    if (lp_scroll < 0) lp_scroll = 0;
}

static SDL_Rect lp_rect(int row)
{
    SDL_Rect q = { LP_X + 22, LP_Y + 24 + (row - lp_scroll) * LP_STEP, LP_LIST_W, LP_ROW };
    return q;
}

/* the paper: the last row of the list, under the lowest layer (off the screen while the list is scrolled away from it) */
static SDL_Rect lp_prect(void)
{
    SDL_Rect q = lp_rect(lay_n);
    if (lay_n < lp_scroll || lay_n >= lp_scroll + LP_VIS) q.x = -10000;
    return q;
}

static void tone_swatch(int t, int x, int y, int n, uint32_t color);
static int obj_nset(int type) { return type == OT_IMAGE ? 7 : type == OT_PANELS ? 12 : type == OT_BUBBLE ? 9 : type == OT_TEXT ? 8 : type == OT_SOUND ? 8 : type == OT_EFFECT ? 6 : type == OT_GUIDE ? 5 : type == OT_3D ? 14 : type == OT_INK ? 1 : 0; }

/* small pictures for keys, drawn with the graphics chip: on the tablet's bar and in the layers panel */
enum { GL_UP, GL_DOWN, GL_LEFT, GL_RIGHT, GL_TICK, GL_CROSS, GL_PENCIL, GL_ORDER, GL_EXPORT, GL_SLIDERS, GL_EYE, GL_OPACITY, GL_RAISE, GL_LOWER, GL_MERGE, GL_WIDER, GL_NARROWER, GL_VTOP, GL_VFRONT, GL_VLEFT, GL_CAMERA, GL_SCALE, GL_DISTORT, GL_BRUSH, GL_MESH, GL_FLIPH, GL_FLIPV, GL_ASBOOK, GL_BYPAGE, GL_READ };
static SDL_Color glyph_ink;
static float gl_x, gl_y, gl_s;
static void g_line(float ax, float ay, float bx, float by, float w)
{
    ax = gl_x + ax * gl_s; ay = gl_y + ay * gl_s; bx = gl_x + bx * gl_s; by = gl_y + by * gl_s; w *= gl_s;
    float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
    if (l < 1e-4f) return;
    float nx = -dy / l * w * 0.5f, ny = dx / l * w * 0.5f;
    SDL_Vertex v[4] = { { { ax + nx, ay + ny }, glyph_ink, { 0, 0 } }, { { bx + nx, by + ny }, glyph_ink, { 0, 0 } },
                        { { bx - nx, by - ny }, glyph_ink, { 0, 0 } }, { { ax - nx, ay - ny }, glyph_ink, { 0, 0 } } };
    static const int tri[6] = { 0, 1, 2, 0, 2, 3 };
    SDL_RenderGeometry(ren, NULL, v, 4, tri, 6);
}
static void g_tri(float ax, float ay, float bx, float by, float cx, float cy)
{
    SDL_Vertex v[3] = { { { gl_x + ax * gl_s, gl_y + ay * gl_s }, glyph_ink, { 0, 0 } }, { { gl_x + bx * gl_s, gl_y + by * gl_s }, glyph_ink, { 0, 0 } },
                        { { gl_x + cx * gl_s, gl_y + cy * gl_s }, glyph_ink, { 0, 0 } } };
    SDL_RenderGeometry(ren, NULL, v, 3, NULL, 0);
}
/* part of a filled oval, from angle a0 to a1 */
static void g_disc(float cx, float cy, float rx, float ry, float a0, float a1)
{
    for (int i = 0; i < 20; i++) {
        float t0 = a0 + (a1 - a0) * i / 20, t1 = a0 + (a1 - a0) * (i + 1) / 20;
        g_tri(cx, cy, cx + rx * cosf(t0), cy + ry * sinf(t0), cx + rx * cosf(t1), cy + ry * sinf(t1));
    }
}
static void g_ring(float cx, float cy, float rx, float ry, float w)
{
    for (int i = 0; i < 28; i++) {
        float t0 = 6.2831853f * (i - 0.15f) / 28, t1 = 6.2831853f * (i + 1.15f) / 28;
        g_line(cx + rx * cosf(t0), cy + ry * sinf(t0), cx + rx * cosf(t1), cy + ry * sinf(t1), w);
    }
}

/* the picture `kind` around mx, my, s times the size it has on a key of the bar */
static void glyph(int kind, float mx, float my, float s, SDL_Color ink)
{
    glyph_ink = ink;
    gl_x = mx; gl_y = my; gl_s = s;
    switch (kind) {
    case GL_UP:    g_tri(0, -11, -13, 8, 13, 8); break;
    case GL_DOWN:  g_tri(0, 11, -13, -8, 13, -8); break;
    case GL_LEFT:  g_tri(-11, 0, 8, -13, 8, 13); break;
    case GL_RIGHT: g_tri(11, 0, -8, -13, -8, 13); break;
    case GL_TICK:
        g_line(-13, 1, -4, 10, 5.5f);
        g_line(-6, 10, 13, -10, 5.5f);
        break;
    case GL_CROSS:
        g_line(-11, -11, 11, 11, 5.5f);
        g_line(-11, 11, 11, -11, 5.5f);
        break;
    case GL_PENCIL:
        g_line(-5, 5, 7, -7, 8);
        g_line(9, -9, 12, -12, 8);
        g_tri(-14, 14, -9.4f, 3.8f, -3.8f, 9.4f);
        break;
    case GL_READ: /* an open book: the book as it reads */
        for (int k = -1; k <= 1; k += 2) {
            g_tri(k * 1.8f, -8, k * 15.0f, -12, k * 15.0f, 7); g_tri(k * 1.8f, -8, k * 15.0f, 7, k * 1.8f, 11); /* a page, falling away from the fold */
            g_line(k * 1.8f, 14.5f, k * 15.0f, 10.5f, 2.6f);                                                 /* the cover under it */
        }
        break;
    case GL_ASBOOK: /* two pages that face each other */
        for (int k = -1; k <= 1; k += 2) {
            g_line(k * 2.0f, -12, k * 14.0f, -12, 3.5f); g_line(k * 2.0f, 12, k * 14.0f, 12, 3.5f);
            g_line(k * 2.0f, -12, k * 2.0f, 12, 3.5f);   g_line(k * 14.0f, -12, k * 14.0f, 12, 3.5f);
        }
        break;
    case GL_BYPAGE: /* one page */
        g_line(-9, -13, 9, -13, 3.5f); g_line(-9, 13, 9, 13, 3.5f);
        g_line(-9, -13, -9, 13, 3.5f); g_line(9, -13, 9, 13, 3.5f);
        break;
    case GL_ORDER: /* up and down */
        g_tri(0, -16, -10, -4, 10, -4);
        g_tri(0, 16, -10, 4, 10, 4);
        break;
    case GL_EXPORT: /* out of the tray, upwards */
        g_line(0, 5, 0, -8, 4.5f);
        g_tri(0, -16, -9, -6, 9, -6);
        g_line(-13, 3, -13, 14, 3.5f);
        g_line(13, 3, 13, 14, 3.5f);
        g_line(-14.75f, 12.5f, 14.75f, 12.5f, 3.5f);
        break;
    case GL_SLIDERS: {
        static const float knob[3] = { -6, 7, -1 };
        for (int i = 0; i < 3; i++) {
            float y = (i - 1) * 10;
            g_line(-14, y, 14, y, 2.5f);
            g_line(knob[i] - 3.5f, y, knob[i] + 3.5f, y, 8);
        }
        break;
    }
    case GL_EYE: /* show / hide */
        g_ring(0, 0, 15, 9, 3);
        g_disc(0, 0, 5, 5, 0, 6.2831853f);
        break;
    case GL_OPACITY: /* a disc, half of it filled */
        g_ring(0, 0, 12, 12, 3);
        g_disc(0, 0, 12, 12, 1.5707963f, 4.7123890f);
        break;
    case GL_RAISE: /* one step up in the stack */
        g_line(-12, -14, 12, -14, 3.5f);
        g_tri(0, -9, -10, 3, 10, 3);
        g_line(0, 2, 0, 14, 4.5f);
        break;
    case GL_MERGE: /* two layers become one: the upper one sinks into the lower */
        g_line(-12, -15, 12, -15, 3.5f);
        g_line(0, -13, 0, -4, 4.5f);
        g_tri(0, 5, -9, -5, 9, -5);
        g_line(-12, 9, 12, 9, 3.5f);
        g_line(-12, 15, 12, 15, 3.5f);
        break;
    case GL_SCALE: case GL_DISTORT: { /* the box of a selection, upright or pulled out of shape, with its corners */
        static const float c[2][4][2] = { { { -11, -11 }, { 11, -11 }, { 11, 11 }, { -11, 11 } }, { { -6, -11 }, { 12, -6 }, { 8, 11 }, { -12, 6 } } };
        const float (*q)[2] = c[kind == GL_DISTORT];
        for (int i = 0; i < 4; i++) {
            g_line(q[i][0], q[i][1], q[(i + 1) % 4][0], q[(i + 1) % 4][1], 2.5f);
            g_line(q[i][0] - 3.5f, q[i][1], q[i][0] + 3.5f, q[i][1], 7);
        }
        break;
    }
    case GL_MESH: /* a net of lines that bend */
        for (int l = 0; l < 8; l++)
            for (int t = 0; t < 6; t++) {
                float a = -12 + (l % 4) * 8, b0 = -12 + t * 4, b1 = b0 + 4;
                float w0 = 2.5f * sinf((b0 + a) * 0.26f), w1 = 2.5f * sinf((b1 + a) * 0.26f);
                if (l < 4) g_line(b0, a + w0, b1, a + w1, 2.2f); else g_line(a + w0, b0, a + w1, b1, 2.2f);
            }
        break;
    case GL_FLIPH: case GL_FLIPV: { /* a shape and its mirror image, either side of a dashed line */
        static const float e[3][2] = { { 4, -11 }, { 4, 11 }, { 15, 11 } };
        int v = kind == GL_FLIPV;
        for (int d = -12; d <= 8; d += 8) { if (v) g_line(d, 0, d + 4, 0, 2.5f); else g_line(0, d, 0, d + 4, 2.5f); }
        if (v) g_tri(-e[0][1], -e[0][0], -e[1][1], -e[1][0], -e[2][1], -e[2][0]);
        else g_tri(-e[0][0], e[0][1], -e[1][0], e[1][1], -e[2][0], e[2][1]);
        for (int i = 0; i < 3; i++) {
            int j = (i + 1) % 3;
            if (v) g_line(-e[i][1], e[i][0], -e[j][1], e[j][0], 2.5f); else g_line(e[i][0], e[i][1], e[j][0], e[j][1], 2.5f);
        }
        break;
    }
    case GL_BRUSH: /* a brush held slanted: its handle, and the tip full of ink */
        g_line(15, -15, 3, -3, 5);
        g_line(4, -4, -1, 1, 8.5f);
        g_disc(-5, 5, 6.5f, 6.5f, 0, 6.2831853f);
        g_tri(-15, 15, -11, 2, -2, 11);
        break;
    case GL_WIDER: /* a strip of tape, and more of it */
        g_line(-13, 8, 13, 8, 10);
        g_line(-6, -8, 6, -8, 3.5f);
        g_line(0, -14, 0, -2, 3.5f);
        break;
    case GL_NARROWER:
        g_line(-13, 9, 13, 9, 4.5f);
        g_line(-6, -7, 6, -7, 3.5f);
        break;
    case GL_VTOP: case GL_VFRONT: case GL_VLEFT: { /* a box, the side filled that the view looks at */
        static const float e[9][4] = { { 0, -14, 12, -7 }, { 12, -7, 0, 0 }, { 0, 0, -12, -7 }, { -12, -7, 0, -14 }, { -12, -7, -12, 7 },
                                       { -12, 7, 0, 14 }, { 0, 14, 0, 0 }, { 0, 14, 12, 7 }, { 12, 7, 12, -7 } };
        for (int i = 0; i < 9; i++) g_line(e[i][0], e[i][1], e[i][2], e[i][3], 2.5f);
        if (kind == GL_VTOP) { g_tri(0, -14, 12, -7, 0, 0); g_tri(0, -14, 0, 0, -12, -7); }
        else if (kind == GL_VFRONT) { g_tri(0, 0, 12, -7, 12, 7); g_tri(0, 0, 12, 7, 0, 14); }
        else { g_tri(-12, -7, 0, 0, 0, 14); g_tri(-12, -7, 0, 14, -12, 7); }
        break;
    }
    case GL_CAMERA: /* the view through the camera */
        g_line(-14, 2, 5, 2, 16);
        g_tri(5, 2, 14, -6, 14, 10);
        g_line(-10, -9, -2, -9, 4);
        break;
    case GL_LOWER:
        g_line(-12, 14, 12, 14, 3.5f);
        g_tri(0, 9, -10, -3, 10, -3);
        g_line(0, -2, 0, -14, 4.5f);
        break;
    default: break;
    }
}

/* the keys of the layers panel that the pen can tap: name, delete, up, down, merge down; they stand under the kinds of layer */
#define LP_ACTS 5
static SDL_Rect lp_arect(int i)
{
    SDL_Rect q = { LP_RX + i * 76, LP_Y + 190, 68, 34 };
    return q;
}

/* button k of the right column */
static SDL_Rect lp_brect(int k)
{
    if (k < LP_ADD) {
        SDL_Rect q = { LP_RX + (k % 3) * 126, LP_Y + 54 + (k / 3) * 44, 120, 38 }; /* three rows of three */
        return q;
    }
    int nset = obj_nset(lay_type[lay_order[lp_row_z(lpanel_sel)]]); /* many settings stand closer together */
    if (lay_type[lay_order[lp_row_z(lpanel_sel)]] == OT_3D && k >= LP_ADD + 2) { /* a 3D helper has so many that they stand two in a row */
        int i = k - LP_ADD - 2;
        int last = k == LP_ADD + nset - 1; /* the last one, alone in a row of its own, is wide */
        SDL_Rect q = { LP_RX + (last ? 0 : i % 2) * 190, LP_Y + 230 + (2 + (last ? i + 1 : i) / 2) * 42, last ? LP_RW : 182, 36 };
        return q;
    }
    if (lay_type[lay_order[lp_row_z(lpanel_sel)]] == OT_PANELS) { /* the panels as well, all of them: two columns, the last one wide below */
        int i = k - LP_ADD, last = i == nset - 1;
        SDL_Rect q = { LP_RX + (last ? 0 : i % 2) * 190, LP_Y + 230 + (last ? (nset / 2) : i / 2) * 44, last ? LP_RW : 182, 38 };
        return q;
    }
    int step = nset <= 5 ? 58 : nset <= 6 ? 54 : nset <= 8 ? 42 : 38;
    SDL_Rect q = { LP_RX, LP_Y + 230 + (k - LP_ADD) * step, LP_RW, step - (nset <= 6 ? 8 : 6) };
    return q;
}

/* what a layer is called on screen: its name; without one, what it is */
static const char *layer_label(int id, char *buf, size_t n)
{
    const Obj *o = &lay_obj[id];
    if (lay_name[id][0]) snprintf(buf, n, "%s", lay_name[id]);
    else if (lay_type[id] == OT_INK) snprintf(buf, n, "LAYER %d", id + 1);
    else if ((lay_type[id] == OT_BUBBLE || IS_TEXT(lay_type[id])) && o->text[0]) {
        snprintf(buf, n, "%.14s%s", o->text, strlen(o->text) > 14 ? ".." : ""); /* its own words say best which one it is */
        for (char *c = buf; *c; c++) *c = *c == '\n' ? ' ' : (char)toupper((unsigned char)*c);
    } else snprintf(buf, n, "%s %d", obj_type_name[lay_type[id]], id + 1);
    return buf;
}

static void layer_changed(void)
{
    layers_save();
    rerender_pending = 1;
    need_present = 1;
}

/* an object changed: remember it in the page file and have the picture made afresh */
static void obj_save(int id)
{
    if (page_fp) {
        page_len += obj_write(page_fp, id);
        fflush(page_fp);
        fsync(fileno(page_fp));
    }
    rerender_pending = 1;
    need_present = 1;
}

/* objects as they were before the last changes, for undo */
typedef struct { int id; Obj o; } OSnap;
#define OHIST 16
static OSnap ohist[OHIST];
static int nohist;

static void ohist_push(int id)
{
    if (nohist == OHIST) { memmove(ohist, ohist + 1, (OHIST - 1) * sizeof(OSnap)); nohist--; }
    ohist[nohist].id = id;
    ohist[nohist++].o = lay_obj[id];
}

static int obj_undo(void)
{
    while (nohist > 0) {
        OSnap *s = &ohist[--nohist];
        if (!layer_exists(s->id) || !lay_type[s->id]) continue;
        /* a picture: what was rubbed out since comes back; if that is not kept any more, the picture stays as it is */
        if (lay_type[s->id] == OT_IMAGE && lay_obj[s->id].seed != s->o.seed && !ie_undo(&lay_obj[s->id], s->o.seed)) s->o.seed = lay_obj[s->id].seed;
        lay_obj[s->id] = s->o;
        obj_save(s->id);
        return 1;
    }
    return 0;
}

static int og = -1; /* what the pen holds of the object: -1 nothing, -2 it missed, 0..3 a corner, 8 the knob, 9 all of
                       it, 100 + frame * 8 + corner in a panels layer, 200 a cut being drawn */
static int og_moved;
static Obj og_o0;
static float og_pen0[2];

static int pan_sel = -1; /* the strip of tape last touched: the settings act on it */

static void layer_select(int id)
{
    stroke_finish();
    if (lay_type[id]) tool_set(0); /* an object is moved by its handles: no drawing tool stays half used */
    image_tool(0);
    og = -1;
    pan_sel = -1;
    lay_active = id;
    layers_save();
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* a new object, in the middle of what the screen shows */
static void obj_default(int id, int type)
{
    Obj *o = &lay_obj[id];
    float vw = W / zoom, vh = H / zoom;
    float cx = clampf(view_cx, 25, PAGE_W_MM - 25), cy = clampf(view_cy, 25, PAGE_H_MM - 25), w, h;
    memset(o, 0, sizeof(*o));
    o->seed = (uint32_t)(id * 7919 + (int)SDL_GetTicks());
    o->line = 0.5f;
    o->size = 3.5f;
    o->count = 80;
    o->gap = 0.30f;
    switch (type) {
    case OT_PANELS:
        o->line = 0.8f;
        o->size = 4.0f; /* the width of new tape */
        panels_default(o);
        return;
    case OT_BUBBLE:
        w = clampf(vw * 0.28f, 16, 70); h = w * 0.7f;
        o->tx = cx - w * 0.30f; o->ty = cy + h * 0.95f;
        break;
    case OT_TEXT:
        w = clampf(vw * 0.30f, 16, 90); h = 12;
        o->size = 4.0f;
        snprintf(o->text, sizeof(o->text), "TEXT");
        break;
    case OT_SOUND:
        w = clampf(vw * 0.40f, 20, 120); h = 16;
        o->size = 12.0f;
        snprintf(o->text, sizeof(o->text), "BOOM");
        break;
    default:
        w = clampf(vw * 0.5f, 30, 180); h = clampf(vh * 0.5f, 30, 250);
        o->tx = cx; o->ty = cy;
        o->line = 0.6f;
        if (type == OT_GUIDE) { o->line = 0.2f; o->count = 32; o->size = 10; }
        if (type == OT_3D) { /* a floor, seen from the front and a little from above */
            o->line = 0.2f; o->tx = o->ty = 0;
            o->rot = 0.6f; o->tail = 0.45f; o->tdx = 300; o->font = 1;
            h3_add(o, H3_FLOOR);
        }
        break;
    }
    o->x0 = cx - w * 0.5f; o->x1 = cx + w * 0.5f;
    o->y0 = cy - h * 0.5f; o->y1 = cy + h * 0.5f;
}

/* a new layer of a kind, on top and selected; returns 1 if it was made */
static int layer_new(int type)
{
    if (lay_n >= MAX_LAYERS) return 0;
    if (type == OT_INK && ink_count() >= MAX_INK) return 0;
    int id = 0;
    while (layer_exists(id)) id++;
    if (type == OT_INK && !layer_buffers(id)) { printf("no memory for another layer\n"); return 0; }
    tool_set(tool_erase ? 1 : tool_lasso ? 2 : tool_select ? 3 : 0); /* finishes whatever the pen was doing */
    if (type != OT_INK) tool_set(0);
    /* bubbles, texts and panels go on top. Ink and effects go under the bubbles and texts lying on top, and under
       the top panels layer, if there is one, so that the panels cut them off at their borders. */
    int at = lay_n;
    if (type == OT_INK || type == OT_EFFECT) {
        while (at > 0 && (lay_type[lay_order[at - 1]] == OT_BUBBLE || IS_TEXT(lay_type[lay_order[at - 1]]))) at--;
        for (int z = at - 1; z >= 0; z--)
            if (lay_type[lay_order[z]] == OT_PANELS) { at = z; break; }
    }
    for (int z = lay_n; z > at; z--) lay_order[z] = lay_order[z - 1];
    lay_order[at] = id;
    lay_n++;
    lay_vis[id] = 1;
    lay_op[id] = 100;
    lay_name[id][0] = 0;
    lay_type[id] = type;
    if (type != OT_INK) obj_default(id, type);
    og = -1;
    lay_active = id;
    layer_changed();
    return 1;
}

static void layer_toggle(int id)
{
    stroke_finish();
    lay_vis[id] = !lay_vis[id];
    layer_changed();
}

static void layer_move(int z, int dir)
{
    if (z + dir < 0 || z + dir >= lay_n) return;
    stroke_finish();
    int t = lay_order[z]; lay_order[z] = lay_order[z + dir]; lay_order[z + dir] = t;
    layer_changed();
}

/* delete a layer and everything on it; this cannot be undone */
/* an object becomes ink: its lines and shapes are strokes from here on, on an ink layer in the same place of the stack,
   to be rubbed out, cut and transformed like anything drawn. There is no way back. Returns 0 if it cannot be done */
static int obj_to_ink(int id)
{
    if (lay_type[id] == OT_INK || lay_type[id] == OT_IMAGE) return 0;
    if (ink_count() >= MAX_INK) { printf("to ink: no room for another ink layer\n"); return 0; }
    stroke_finish();
    sel_commit();
    redo_clear();
    gone_clear();
    job_drain();
    if (!layer_buffers(id)) { printf("to ink: no memory for another layer\n"); return 0; }
    nohist = 0;
    og = -1;
    {   /* its pieces as they are made for a fine print, so that nothing is left out as too small or off the screen */
        int ocw = CW, och = CH;
        View orv = rv;
        float omin = min_radius_px;
        CW = CH = EXP_N;
        rv = (View){ EXP_Z, PAGE_W_MM * 0.5f, PAGE_H_MM * 0.5f, 0, 1, 0 };
        min_radius_px = 0;
        oseg_ink = id + 1;
        obj_segs(id);
        oseg_ink = 0;
        CW = ocw; CH = och;
        rv = orv;
        min_radius_px = omin;
    }
    lay_type[id] = OT_INK;
    lay_active = id;
    tool_set(0);
    page_close();
    page_rewrite(cur_book, cur_page);
    page_open_append(cur_book, cur_page);
    rerender_pending = 1;
    need_present = 1;
    return 1;
}

static void layer_delete(int z)
{
    if (lay_n <= 1) return;
    int id = lay_order[z], k = 0;
    stroke_finish();
    sel_commit();
    redo_clear();
    gone_clear(); /* the places kept for undo would no longer be right */
    job_drain();
    nohist = 0;
    og = -1;
    for (int i = 0; i < nstrokes; i++) {
        if (strokes[i].layer == id) { free(strokes[i].pts); free(strokes[i].clip); }
        else strokes[k++] = strokes[i];
    }
    nstrokes = k;
    for (int i = z; i < lay_n - 1; i++) lay_order[i] = lay_order[i + 1];
    lay_n--;
    lay_vis[id] = 1;
    lay_name[id][0] = 0;
    lay_type[id] = OT_INK;
    if (lay_active == id) lay_active = lay_order[z < lay_n ? z : lay_n - 1];
    buffers_trim();
    page_close();
    page_rewrite(cur_book, cur_page);
    page_open_append(cur_book, cur_page);
    rerender_pending = 1;
    need_present = 1;
}

/* the layer at place z of the stack becomes part of the one right below it: its strokes lie on top of what was
   there, the layer itself is gone. Both must be layers to draw on. What its eraser rubbed out stays rubbed out, and
   rubs nothing of the layer below: for that its strokes are kept as a group. This cannot be undone. Returns 0 if
   it cannot be done */
static int layer_can_merge(int z)
{
    return z > 0 && z < lay_n && lay_type[lay_order[z]] == OT_INK && lay_type[lay_order[z - 1]] == OT_INK;
}

static int layer_merge(int z)
{
    if (!layer_can_merge(z)) return 0;
    int id = lay_order[z], to = lay_order[z - 1], top = 0, rubs = 0, n = 0, k = 0;
    stroke_finish();
    sel_commit();
    lasso_cancel();
    whole_end();
    for (int i = 0; i < nstrokes; i++) {
        const Stroke *s = &strokes[i];
        if (s->layer == to && s->grp > top) top = s->grp;
        if (s->layer == id) { n++; if (s->erase_r > 0 && s->grp == 0) rubs = 1; }
    }
    int add = top + rubs; /* the groups it has already get numbers above those of the layer below */
    for (int i = 0; i < nstrokes; i++)
        if (strokes[i].layer == id && strokes[i].grp > 0 && strokes[i].grp + add > 255) { printf("merge: too many groups\n"); return 0; }
    Stroke *up = n ? malloc((size_t)n * sizeof(Stroke)) : NULL;
    if (n && !up) return 0;
    redo_clear();
    gone_clear(); /* the places kept for undo would no longer be right */
    job_drain();
    nohist = 0;
    og = -1;
    n = 0;
    for (int i = 0; i < nstrokes; i++) {
        if (strokes[i].layer != id) { strokes[k++] = strokes[i]; continue; }
        Stroke *s = &up[n++];
        *s = strokes[i];
        s->layer = to;
        s->grp = s->grp > 0 ? s->grp + add : rubs ? top + 1 : 0; /* without an eraser line of its own it needs no group */
    }
    for (int i = 0; i < n; i++) strokes[k++] = up[i]; /* on top of all that the layer below has */
    free(up);
    for (int i = z; i < lay_n - 1; i++) lay_order[i] = lay_order[i + 1];
    lay_n--;
    lay_vis[id] = 1;
    lay_op[id] = 100;
    lay_name[id][0] = 0;
    lay_type[id] = OT_INK;
    lay_active = to;
    buffers_trim();
    page_close();
    page_rewrite(cur_book, cur_page);
    page_open_append(cur_book, cur_page);
    rerender_pending = 1;
    need_present = 1;
    printf("merge: layer %d into %d, %d strokes%s\n", id, to, n, rubs ? ", as a group" : "");
    return 1;
}

/* ----- an object's handles ----- */

#define OBJ_HIT_PX 22.0f

static int obj_has_knob(int type) { return type == OT_BUBBLE || type == OT_EFFECT; }
/* has this object a knob at (tx, ty)? A helper has one while it has a vanishing point */
static int obj_knob(const Obj *o, int type) { return obj_has_knob(type) || (type == OT_GUIDE && guide_vps(o) > 0); }

/* the middle of a sound word's letter on the page */
#define SOUND_KNOB_PX 14.0f
static void sound_mid(const Obj *o, const SLetter *l, float *x, float *y)
{
    float lx = l->x + l->adv * 0.5f + l->ox, ly = l->mid + l->oy, co = cosf(o->rot), si = sinf(o->rot);
    *x = (o->x0 + o->x1) * 0.5f + lx * co - ly * si;
    *y = (o->y0 + o->y1) * 0.5f + lx * si + ly * co;
}

/* half the height of a letter, mm */
static float sound_half(const Obj *o, const SLetter *l)
{
    VFont *f = vfont_get(o->font);
    return (f ? f->skip : 1) * o->size * l->s * 0.5f;
}

/* its knob: above the letter, as the letter is turned. How far it is from the middle sets the letter's size, and
   where it is around the middle how the letter is turned. */
static void sound_knob(const Obj *o, const SLetter *l, float *x, float *y)
{
    float mx, my, d = sound_half(o, l) + SOUND_KNOB_PX / zoom, a = o->rot + l->rot;
    sound_mid(o, l, &mx, &my);
    *x = mx + d * sinf(a);
    *y = my - d * cosf(a);
}

static int near_px(float mx, float my, float sx, float sy)
{
    float dx = ps_x(mx, my) - sx, dy = ps_y(mx, my) - sy;
    return dx * dx + dy * dy < OBJ_HIT_PX * OBJ_HIT_PX;
}

/*
 * A text layer's frame lies around the text as it stands on the page: as
 * wide as its box (the width the lines are broken at), as high as the text
 * itself, and turned with it about the middle of the box. Returns 0 for
 * anything that is not a text layer; hb is half the frame's height.
 */
static int obj_text_frame(const Obj *o, float *cx, float *cy, float *ha, float *hb, float *co, float *si)
{
    long id = o - lay_obj;
    if (id < 0 || id >= MAX_LAYERS || !IS_TEXT(lay_type[id])) return 0;
    float h = lay_text_h[id];
    if (h < o->size) h = o->size; /* nothing written yet, or not drawn yet: a line's worth */
    *cx = (o->x0 + o->x1) * 0.5f;
    *cy = (o->y0 + o->y1) * 0.5f;
    *hb = h * 0.5f + o->oline + 1.0f;
    *ha = fabsf(o->x1 - o->x0) * 0.5f;
    if (*ha < lay_text_w[id] * 0.5f + o->oline + 1.0f) *ha = lay_text_w[id] * 0.5f + o->oline + 1.0f; /* a word longer than the box */
    if (*hb < 20.0f / zoom) *hb = 20.0f / zoom; /* the corners above and below never lie on each other */
    *co = cosf(o->rot);
    *si = sinf(o->rot);
    return 1;
}

static void obj_corner(const Obj *o, int i, float *x, float *y)
{
    float cx, cy, ha, hb, co, si;
    if (obj_text_frame(o, &cx, &cy, &ha, &hb, &co, &si)) {
        float lx = ((i == 0 || i == 3) == (o->x0 <= o->x1)) ? -ha : ha, ly = i < 2 ? -hb : hb;
        *x = cx + lx * co - ly * si;
        *y = cy + lx * si + ly * co;
        return;
    }
    if (o >= lay_obj && o < lay_obj + MAX_LAYERS && lay_type[o - lay_obj] == OT_IMAGE) { /* a picture's own corners */
        float q[8];
        image_quad(o, q);
        *x = q[2 * i]; *y = q[2 * i + 1];
        return;
    }
    *x = (i == 0 || i == 3) ? o->x0 : o->x1;
    *y = (i < 2) ? o->y0 : o->y1;
}

/* the extra handles: where the text sits, the knob that turns it, and the one for the width of a bubble's tail */
static void obj_text_mid(const Obj *o, float *x, float *y)
{
    *x = (o->x0 + o->x1) * 0.5f + o->tdx;
    *y = (o->y0 + o->y1) * 0.5f + o->tdy;
}

static void obj_turn_knob(const Obj *o, float *x, float *y)
{
    float mx, my, r = fabsf(o->x1 - o->x0) * 0.25f;
    obj_text_mid(o, &mx, &my);
    if (r < 26.0f / zoom) r = 26.0f / zoom; /* never on top of the handle in the middle */
    *x = mx + r * cosf(o->rot);
    *y = my + r * sinf(o->rot);
}

/* returns 0 if the bubble has no tail */
static int obj_tail_knob(const Obj *o, float *x, float *y)
{
    float cx = (o->x0 + o->x1) * 0.5f, cy = (o->y0 + o->y1) * 0.5f;
    float a = fabsf(o->x1 - o->x0) * 0.5f, b = fabsf(o->y1 - o->y0) * 0.5f;
    if (a < 0.5f || b < 0.5f) return 0;
    float tx = (o->tx - cx) / a, ty = (o->ty - cy) / b;
    if (tx * tx + ty * ty <= 1.2f * 1.2f) return 0;
    float th = atan2f(ty, tx) + (o->tail > 0 ? o->tail : 0.17f);
    *x = cx + a * cosf(th);
    *y = cy + b * sinf(th);
    return 1;
}

static int obj_in_box(const Obj *o, float mx, float my)
{
    float cx, cy, ha, hb, co, si;
    if (obj_text_frame(o, &cx, &cy, &ha, &hb, &co, &si)) { /* a text: within its turned frame? */
        float lx = (mx - cx) * co + (my - cy) * si, ly = -(mx - cx) * si + (my - cy) * co;
        return fabsf(lx) <= ha && fabsf(ly) <= hb;
    }
    if (o >= lay_obj && o < lay_obj + MAX_LAYERS && lay_type[o - lay_obj] == OT_IMAGE) {
        float q[8];
        image_quad(o, q);
        return image_inside(q, mx, my);
    }
    float x0 = o->x0 < o->x1 ? o->x0 : o->x1, x1 = o->x0 < o->x1 ? o->x1 : o->x0;
    float y0 = o->y0 < o->y1 ? o->y0 : o->y1, y1 = o->y0 < o->y1 ? o->y1 : o->y0;
    return mx >= x0 && mx <= x1 && my >= y0 && my <= y1;
}

/* what of the object being edited lies under the pen */
static int obj_hit(float sx, float sy)
{
    const Obj *o = &lay_obj[lay_active];
    int type = lay_type[lay_active];
    float mx = sp_x(sx, sy), my = sp_y(sx, sy);
    if (type == OT_PANELS) {
        /* the ends of a strip first (the chosen strip before the others), then the strips themselves, top one first */
        for (int pass = 0; pass < 2; pass++)
            for (int f = o->nfr - 1; f >= 0; f--) {
                if ((pass == 0) != (f == pan_sel)) continue;
                if (IS_FLOAT(o->fr[f].n) && !FLOAT_ROUND(o->fr[f].n)) { /* its four corners */
                    for (int i = 0; i < 4; i++)
                        if (near_px(o->fr[f].xy[8 + 2 * i], o->fr[f].xy[9 + 2 * i], sx, sy)) return 100 + f * 8 + float_hv[i];
                    continue;
                }
                if (o->fr[f].n != 2) { /* a frame: its handles */
                    static const int hv[3] = { 6, 3, 5 };
                    for (int i = 0; i < 3; i++) {
                        float x, y;
                        if (ring_handle(o->fr[f].n, o->fr[f].xy, hv[i], &x, &y) && near_px(x, y, sx, sy)) return 100 + f * 8 + hv[i];
                    }
                    continue;
                }
                for (int v = 0; v < 2; v++)
                    if (near_px(o->fr[f].xy[2 * v], o->fr[f].xy[2 * v + 1], sx, sy)) return 100 + f * 8 + v;
            }
        for (int f = o->nfr - 1; f >= 0; f--) /* the panels that float lie on top: they are asked first */
            if (IS_FLOAT(o->fr[f].n) && float_inside(o->fr[f].n, o->fr[f].xy, mx, my)) return 100 + f * 8 + 2;
        for (int f = o->nfr - 1; f >= 0; f--) {
            const float *t = o->fr[f].xy;
            if (IS_FLOAT(o->fr[f].n)) { /* a panel that floats is taken hold of anywhere inside it */
                if (float_inside(o->fr[f].n, t, mx, my)) return 100 + f * 8 + 2;
                continue;
            }
            if (o->fr[f].n != 2) { /* a frame is taken hold of by its tape */
                float reach = t[4] * 0.5f;
                if (reach < 8.0f / zoom) reach = 8.0f / zoom;
                if (ring_dist(o->fr[f].n, t, mx, my) < reach) return 100 + f * 8 + 2;
                continue;
            }
            float dx = t[2] - t[0], dy = t[3] - t[1], l2 = dx * dx + dy * dy;
            float u = l2 > 1e-6f ? ((mx - t[0]) * dx + (my - t[1]) * dy) / l2 : 0;
            u = u < 0 ? 0 : u > 1 ? 1 : u;
            float ex = mx - (t[0] + u * dx), ey = my - (t[1] + u * dy), reach = t[4] * 0.5f;
            if (reach < 8.0f / zoom) reach = 8.0f / zoom; /* thin tape can still be grabbed */
            if (ex * ex + ey * ey < reach * reach) return 100 + f * 8 + 2;
        }
        return (mx >= 0 && mx <= PAGE_W_MM && my >= 0 && my <= PAGE_H_MM) ? 200 : -2;
    }
    if (obj_knob(o, type) && near_px(o->tx, o->ty, sx, sy)) return 8;
    if (type == OT_GUIDE)
        for (int i = 1; i < guide_vps(o); i++) {
            float x, y;
            guide_vp(o, i, &x, &y);
            if (near_px(x, y, sx, sy)) return 9 + i; /* 10, 11: the second and third vanishing point */
        }
    if (type == OT_SOUND) { /* the nearest letter's knob: 300 + the letter's place in the text */
        SLetter L[OBJ_TEXT_MAX];
        float w, h, best = 18.0f * 18.0f;
        int n = sound_layout(o, L, &w, &h), hit = -1;
        for (int i = 0; i < n; i++) {
            float x, y;
            if (L[i].cp == ' ' || L[i].idx >= SOUND_LETTERS) continue;
            sound_knob(o, &L[i], &x, &y);
            float dx = ps_x(x, y) - sx, dy = ps_y(x, y) - sy;
            if (dx * dx + dy * dy < best) { best = dx * dx + dy * dy; hit = L[i].idx; }
        }
        if (hit >= 0) return 300 + hit;
    }
    if (type == OT_BUBBLE || IS_TEXT(type)) {
        float x, y;
        obj_turn_knob(o, &x, &y);
        if (near_px(x, y, sx, sy)) return 5;
        obj_text_mid(o, &x, &y);
        if (type == OT_BUBBLE && near_px(x, y, sx, sy)) return 6;
        if (type == OT_BUBBLE && obj_tail_knob(o, &x, &y) && near_px(x, y, sx, sy)) return 7;
    }
    if (type == OT_3D) { /* a body's handles: those of the chosen one first, then the middle of every base */
        H3Cam c;
        float p[3], x, y;
        h3_cam(o, &c);
        if (pan_sel >= 0 && pan_sel < o->nfr) { /* of handles that lie close together, the nearest */
            float best = OBJ_HIT_PX * OBJ_HIT_PX;
            int hit = -1;
            for (int v = 0; v <= 4; v++) {
                float mx, my;
                if (v == 1 && o->fr[pan_sel].n == H3_FLOOR) continue;
                if (v == 4) { if (!h3_turn_grip(&c, o->fr[pan_sel].xy, 0, 0, 0, zoom, &mx, &my, &x, &y)) continue; }
                else {
                    h3_handle(o->fr[pan_sel].xy, v, p);
                    if (!h3_page(&c, p, &x, &y)) continue;
                }
                float ex = ps_x(x, y) - sx, ey = ps_y(x, y) - sy;
                if (ex * ex + ey * ey < best) { best = ex * ex + ey * ey; hit = v; }
            }
            if (hit >= 0) return 600 + pan_sel * 8 + hit;
        }
        for (int pass = 0; pass < 2; pass++)
            for (int f = o->nfr - 1; f >= 0; f--) {
                if ((pass == 0) != (f == pan_sel)) continue;
                h3_handle(o->fr[f].xy, 0, p);
                if (h3_page(&c, p, &x, &y) && obj_in_box(o, x, y) && near_px(x, y, sx, sy)) return 600 + f * 8;
            }
        if (near_px((o->x0 + o->x1) * 0.5f, o->y0 < o->y1 ? o->y0 : o->y1, sx, sy)) return 12; /* the handle that moves the box */
    }
    if (type == OT_IMAGE) { /* the knob that turns it; of corners and sides that lie close together, the nearest */
        float q[8], ax, ay, kx, ky, best = OBJ_HIT_PX * OBJ_HIT_PX;
        int hit = -1;
        image_quad(o, q);
        image_knob(q, zoom, &ax, &ay, &kx, &ky);
        if (near_px(kx, ky, sx, sy)) return 24;
        for (int i = 0; i < 8; i++) {
            float x = i < 4 ? q[2 * i] : (q[2 * (i - 4)] + q[2 * ((i - 3) & 3)]) * 0.5f;
            float y = i < 4 ? q[2 * i + 1] : (q[2 * (i - 4) + 1] + q[2 * ((i - 3) & 3) + 1]) * 0.5f;
            float ex = ps_x(x, y) - sx, ey = ps_y(x, y) - sy;
            if (ex * ex + ey * ey < best) { best = ex * ex + ey * ey; hit = i < 4 ? i : 16 + i; }
        }
        if (hit >= 0) return hit;
        return image_inside(q, mx, my) ? 9 : -2;
    }
    for (int i = 0; i < 4; i++) {
        float x, y;
        obj_corner(o, i, &x, &y);
        if (near_px(x, y, sx, sy)) return i;
    }
    if (type == OT_SOUND) { /* a letter itself: 500 + its place in the text; the last in the text lies on top */
        SLetter L[OBJ_TEXT_MAX];
        float w, h;
        int n = sound_layout(o, L, &w, &h);
        for (int i = n - 1; i >= 0; i--) {
            float x, y, a = o->rot + L[i].rot;
            if (L[i].cp == ' ' || L[i].idx >= SOUND_LETTERS) continue;
            sound_mid(o, &L[i], &x, &y);
            float u = (mx - x) * cosf(a) + (my - y) * sinf(a), v = -(mx - x) * sinf(a) + (my - y) * cosf(a);
            float hu = L[i].adv * 0.5f, hv = sound_half(o, &L[i]) * 0.8f;
            if (hu < 8.0f / zoom) hu = 8.0f / zoom;
            if (fabsf(u) < hu && fabsf(v) < hv) return 500 + L[i].idx;
        }
    }
    return obj_in_box(o, mx, my) ? 9 : -2;
}

/* lay a new strip of tape from a to b; nearly level or upright ones are made exactly so */
static int panels_add(Obj *o, float ax, float ay, float bx, float by)
{
    float dx = bx - ax, dy = by - ay;
    if (fabsf(dy) < fabsf(dx) * 0.14f) by = ay;
    else if (fabsf(dx) < fabsf(dy) * 0.14f) bx = ax;
    if ((bx - ax) * (bx - ax) + (by - ay) * (by - ay) < 16.0f || o->nfr >= MAX_FRAMES) return 0;
    float *t = o->fr[o->nfr].xy;
    memset(&o->fr[o->nfr], 0, sizeof(o->fr[0]));
    o->fr[o->nfr].n = 2;
    t[0] = ax; t[1] = ay; t[2] = bx; t[3] = by; t[4] = o->size;
    pan_sel = o->nfr++;
    return 1;
}

/* lay a frame of tape, an oval or a box with round corners, in the middle of what the screen shows */
static int panels_add_ring(Obj *o, int kind)
{
    if (o->nfr >= MAX_FRAMES) return 0;
    float vw = W / zoom, vh = H / zoom, m = (vw < vh ? vw : vh) * 0.28f;
    float *t = o->fr[o->nfr].xy;
    m = clampf(m, 8, 70);
    memset(&o->fr[o->nfr], 0, sizeof(o->fr[0]));
    o->fr[o->nfr].n = kind;
    t[0] = clampf(view_cx, 0, PAGE_W_MM); t[1] = clampf(view_cy, 0, PAGE_H_MM);
    t[2] = kind == TAPE_ROUNDED ? m * 1.3f : m; t[3] = m;
    t[4] = o->size;
    t[5] = kind == TAPE_ROUNDED ? m * 0.3f : 0;
    pan_sel = o->nfr++;
    return 1;
}

/* lay a panel that floats, a box or an oval, in the middle of what the screen shows */
static int panels_add_float(Obj *o, int kind)
{
    if (o->nfr >= MAX_FRAMES) return 0;
    float vw = W / zoom, vh = H / zoom, m = clampf((vw < vh ? vw : vh) * 0.22f, 8, 60);
    float cx = clampf(view_cx, 0, PAGE_W_MM), cy = clampf(view_cy, 0, PAGE_H_MM);
    float *t = o->fr[o->nfr].xy;
    memset(&o->fr[o->nfr], 0, sizeof(o->fr[0]));
    o->fr[o->nfr].n = kind;
    t[4] = 1;
    if (FLOAT_ROUND(kind)) { t[0] = cx; t[1] = cy; t[2] = m * 1.2f; t[3] = m * 0.9f; }
    else {
        const float c[8] = { cx - m * 1.3f, cy - m, cx + m * 1.3f, cy - m, cx + m * 1.3f, cy + m, cx - m * 1.3f, cy + m };
        memcpy(t + 8, c, sizeof(c));
    }
    pan_sel = o->nfr++;
    return 1;
}

static void panels_remove(Obj *o, int f)
{
    if (f < 0 || f >= o->nfr) return;
    for (int i = f; i < o->nfr - 1; i++) o->fr[i] = o->fr[i + 1];
    o->nfr--;
    pan_sel = -1;
}

/* the pen rubs parts of a picture out, or goes round what is to be taken out */
static void image_erase_pen(int id, Obj *o, float px, float py, int touching)
{
    float r = 0.5f * pen_sizes[img_size_i];
    if (img_tool == 2) {
        /* the lasso, as on an ink layer: freehand while the pen is down; lifted and put down again, a straight line
           to there; back at where it began, the outline closes, and what it holds is taken out of the picture */
        if (!touching) { lasso_down = 0; return; }
        if (!lay_vis[id]) return;
        Pt pt = { px, py, 1 };
        if (lasso_n > 0) {
            float sx = ps_x(lasso_pts[0].x, lasso_pts[0].y) - pen.sx, sy = ps_y(lasso_pts[0].x, lasso_pts[0].y) - pen.sy;
            if (sx * sx + sy * sy >= LASSO_SNAP_PX * LASSO_SNAP_PX) lasso_left = 1;
            else if (lasso_left && lasso_n >= 3) {
                Pic *p = ie_begin(o);
                float *pts = malloc((size_t)lasso_n * 2 * sizeof(float));
                if (p && pts) {
                    for (int i = 0; i < lasso_n; i++) { pts[2 * i] = lasso_pts[i].x; pts[2 * i + 1] = lasso_pts[i].y; }
                    ie_cut(o, p, pts, lasso_n);
                    ohist_push(id);
                    if (ie_end(p, o->seed)) { o->seed++; obj_save(id); }
                    else nohist--;
                }
                free(pts);
                lasso_cancel();
                pen_block = 1; /* the pen must be lifted before the next outline starts */
                return;
            }
        }
        if (!lasso_down) {
            lasso_down = 1;
            if (lasso_nrun < LASSO_RUNS) lasso_run[lasso_nrun++] = lasso_n;
            lasso_add(pt);
            need_present = 1;
        } else {
            float dx = ps_x(lasso_pts[lasso_n - 1].x, lasso_pts[lasso_n - 1].y) - pen.sx, dy = ps_y(lasso_pts[lasso_n - 1].x, lasso_pts[lasso_n - 1].y) - pen.sy;
            if (dx * dx + dy * dy >= 1.0f) { lasso_add(pt); need_present = 1; }
        }
        return;
    }
    if (touching) {
        if (!ie_down) {
            ie_down = 1;
            ie_pic = lay_vis[id] ? ie_begin(o) : NULL;
            ie_lx = px; ie_ly = py;
            if (ie_pic) { ie_rub(o, ie_pic, px, py, px, py, r); rerender_pending = 1; }
        }
        if (!ie_pic) return;
        if (hypotf(px - ie_lx, py - ie_ly) * zoom >= 0.5f) { ie_rub(o, ie_pic, ie_lx, ie_ly, px, py, r); ie_lx = px; ie_ly = py; rerender_pending = 1; }
        need_present = 1;
        return;
    }
    if (!ie_down) return;
    ie_down = 0;
    if (ie_pic) {
        ohist_push(id);
        if (ie_end(ie_pic, o->seed)) { o->seed++; obj_save(id); }
        else nohist--;
    }
    ie_pic = NULL;
    need_present = 1;
}
/* what the pen does on an image layer: 0 its handles, 1 the eraser, 2 the lasso that takes out */
static void image_tool(int t)
{
    if (ie_down && img_tool == 1 && lay_type[lay_active] == OT_IMAGE) image_erase_pen(lay_active, &lay_obj[lay_active], ie_lx, ie_ly, 0);
    ie_down = 0;
    lasso_cancel();
    img_tool = t;
    og = -1;
    if (pen.touching) pen_block = 1;
    need_present = 1;
}

/* the pen, while the layer being edited is an object */
static void obj_pen(void)
{
    int id = lay_active, type = lay_type[id];
    Obj *o = &lay_obj[id];
    float px = sp_x(pen.sx, pen.sy), py = sp_y(pen.sx, pen.sy);
    if (type == OT_IMAGE && img_tool) { image_erase_pen(id, o, px, py, pen.touching); return; }
    if (!pen.touching) {
        if (og >= 0) {
            if (og == 200 && og_moved) { /* the cut is made when the pen is lifted */
                if (panels_add(o, og_pen0[0], og_pen0[1], px, py)) obj_save(id);
                else nohist--;
            } else if (og_moved) {
                if (type == OT_IMAGE) { /* its box is what holds its corners: kept so with every move */
                } else if (type != OT_PANELS) { /* a box turned inside out is put right; none gets too small to grab */
                    float t;
                    if (o->x0 > o->x1) { t = o->x0; o->x0 = o->x1; o->x1 = t; }
                    if (o->y0 > o->y1) { t = o->y0; o->y0 = o->y1; o->y1 = t; }
                    if (o->x1 - o->x0 < 4) o->x1 = o->x0 + 4;
                    if (o->y1 - o->y0 < 4) o->y1 = o->y0 + 4;
                } else if (og >= 100 && og < 300 && o->fr[(og - 100) / 8].n == 2) { /* a strip shrunk to nothing is taken off */
                    const float *t = o->fr[(og - 100) / 8].xy;
                    if ((t[2] - t[0]) * (t[2] - t[0]) + (t[3] - t[1]) * (t[3] - t[1]) < 9.0f) panels_remove(o, (og - 100) / 8);
                }
                obj_save(id);
            } else if (nohist > 0) nohist--; /* a tap changed nothing */
            need_present = 1;
        }
        og = -1;
        return;
    }
    if (og == -1) { /* the pen was just put down: what did it take hold of? */
        if (type == OT_3D && lay_vis[id]) { /* one of the camera's buttons */
            int k = h3_button_at(pen.sx, pen.sy);
            if (k >= 0) {
                ohist_push(id);
                h3_button(o, k);
                obj_save(id);
                og = -2;
                return;
            }
        }
        og = obj_hit(pen.sx, pen.sy);
        if (og == -2 && type != OT_PANELS) {
            /* not this object: another one under the pen is picked instead, the top one first */
            for (int z = lay_n - 1; z >= 0; z--) {
                int other = lay_order[z];
                if (other == id || !lay_vis[other] || !lay_type[other] || lay_type[other] == OT_PANELS) continue;
                if (!obj_in_box(&lay_obj[other], px, py)) continue;
                layer_select(other);
                id = other;
                o = &lay_obj[id];
                og = 9;
                break;
            }
        }
        if (og >= 100 && og < 300 && og != 200) pan_sel = (og - 100) / 8;
        if (og >= 600) pan_sel = (og - 600) / 8;
        if (og >= 0) {
            ohist_push(id);
            og_o0 = *o;
            og_pen0[0] = px;
            og_pen0[1] = py;
            og_moved = 0;
        }
        need_present = 1;
        return;
    }
    if (og < 0) return;
    float dx = px - og_pen0[0], dy = py - og_pen0[1];
    if (!og_moved && (dx * dx + dy * dy) * zoom * zoom < 9.0f) return; /* not yet a drag */
    og_moved = 1;
    need_present = 1;
    if (og == 200) return; /* a cut: only its line is shown until the pen is lifted */
    if (lay_type[o - lay_obj] == OT_IMAGE) {
        image_drag(o, &og_o0, og, px, py, dx, dy, og_pen0[0], og_pen0[1]);
    } else if (lay_type[o - lay_obj] == OT_3D && (og == 9 || og >= 600)) {
        h3_drag(o, &og_o0, og, px, py, dx, dy, og_pen0[0], og_pen0[1], zoom);
    } else if (og == 12) { /* a 3D helper's box, by the handle on its top edge */
        o->x0 = og_o0.x0 + dx; o->x1 = og_o0.x1 + dx;
        o->y0 = og_o0.y0 + dy; o->y1 = og_o0.y1 + dy;
    } else if (og >= 300) { /* a letter of a sound word, by its knob (300 +) or by itself (500 +) */
        SLetter L[OBJ_TEXT_MAX];
        float w, h;
        int idx = og >= 500 ? og - 500 : og - 300, n = sound_layout(&og_o0, L, &w, &h);
        for (int i = 0; i < n; i++) {
            if (L[i].idx != idx) continue;
            if (og >= 500) { /* moved with the pen; kept along the word, in sizes of the text */
                float co = cosf(o->rot), si = sinf(o->rot), sz = o->size > 0.1f ? o->size : 0.1f;
                sound_set(o, idx, 1, sound_get(&og_o0, idx, 1) + (dx * co + dy * si) / sz);
                sound_set(o, idx, 2, sound_get(&og_o0, idx, 2) + (-dx * si + dy * co) / sz);
            } else { /* the knob follows the pen: how far from the letter's middle is its size, where around it its turn */
                float mx, my;
                sound_mid(&og_o0, &L[i], &mx, &my);
                float vx = px - mx, vy = py - my, d = sqrtf(vx * vx + vy * vy);
                float sc = (d - SOUND_KNOB_PX / zoom) / (sound_half(&og_o0, &L[i]) / L[i].s);
                float r = atan2f(vx, -vy) - o->rot;
                while (r > 3.14159265f) r -= 6.2831853f;
                while (r < -3.14159265f) r += 6.2831853f;
                if (fabsf(sc - 1.0f) < 0.06f) sc = 1.0f; /* near the size of the text, and near upright, it snaps */
                if (fabsf(r) < 0.09f) r = 0;
                sound_set(o, idx, 0, clampf(sc, SOUND_MIN, SOUND_MAX));
                sound_set(o, idx, 3, r);
            }
            break;
        }
    } else if (og >= 100) {
        int f = (og - 100) / 8, v = (og - 100) % 8;
        float *t = o->fr[f].xy;
        const float *t0 = og_o0.fr[f].xy;
        if (IS_FLOAT(o->fr[f].n) && !FLOAT_ROUND(o->fr[f].n)) { /* all of it, or one corner to where the pen is */
            for (int i = 0; i < 4; i++) {
                if (v == 2) { t[8 + 2 * i] = t0[8 + 2 * i] + dx; t[9 + 2 * i] = t0[9 + 2 * i] + dy; }
                else if (v == float_hv[i]) { t[8 + 2 * i] = px; t[9 + 2 * i] = py; }
            }
        } else if (o->fr[f].n != 2) { /* a frame: all of it, or one of its handles */
            if (v == 2) { t[0] = t0[0] + dx; t[1] = t0[1] + dy; }
            if (v == 3) t[2] = clampf(fabsf(px - t[0]), 2, 600);
            if (v == 5) t[3] = clampf(fabsf(py - t[1]), 2, 600);
            if (v == 6) t[5] = clampf(t[0] + fabsf(t[2]) - px, 0, fabsf(t[2]) < fabsf(t[3]) ? fabsf(t[2]) : fabsf(t[3]));
        } else if (v == 2) { /* the whole strip */
            t[0] = t0[0] + dx; t[1] = t0[1] + dy; t[2] = t0[2] + dx; t[3] = t0[3] + dy;
        } else {      /* one end; nearly level or upright snaps exactly so */
            float x = clampf(px, 0, PAGE_W_MM), y = clampf(py, 0, PAGE_H_MM);
            float ox = t[2 - 2 * v], oy = t[3 - 2 * v];
            if (fabsf(y - oy) < fabsf(x - ox) * 0.05f) y = oy;
            else if (fabsf(x - ox) < fabsf(y - oy) * 0.05f) x = ox;
            t[2 * v] = x; t[2 * v + 1] = y;
        }
    } else if (og == 9) {
        o->x0 = og_o0.x0 + dx; o->x1 = og_o0.x1 + dx; o->tx = og_o0.tx + dx;
        o->y0 = og_o0.y0 + dy; o->y1 = og_o0.y1 + dy; o->ty = og_o0.ty + dy;
        if (lay_type[o - lay_obj] == OT_GUIDE) /* its other vanishing points come along */
            for (int k = 0; k < 4; k++) o->fr[0].xy[k] = og_o0.fr[0].xy[k] + ((k & 1) ? dy : dx);
    } else if (og == 10 || og == 11) { /* a helper's second or third vanishing point */
        o->fr[0].xy[2 * (og - 10)] = og_o0.fr[0].xy[2 * (og - 10)] + dx;
        o->fr[0].xy[2 * (og - 10) + 1] = og_o0.fr[0].xy[2 * (og - 10) + 1] + dy;
    } else if (og == 8) {
        o->tx = og_o0.tx + dx; o->ty = og_o0.ty + dy;
    } else if (og == 6) { /* the text, within its bubble */
        o->tdx = og_o0.tdx + dx; o->tdy = og_o0.tdy + dy;
    } else if (og == 5) { /* the text is turned towards the pen; near level it snaps level */
        float mx, my;
        obj_text_mid(o, &mx, &my);
        o->rot = atan2f(py - my, px - mx);
        if (fabsf(o->rot) < 0.05f) o->rot = 0;
    } else if (og == 7) { /* how wide the tail is where it leaves the bubble */
        float cx = (o->x0 + o->x1) * 0.5f, cy = (o->y0 + o->y1) * 0.5f;
        float a = fabsf(o->x1 - o->x0) * 0.5f, b = fabsf(o->y1 - o->y0) * 0.5f;
        if (a > 0.5f && b > 0.5f) {
            float d = atan2f((py - cy) / b, (px - cx) / a) - atan2f((o->ty - cy) / b, (o->tx - cx) / a);
            while (d > 3.14159265f) d -= 6.2831853f;
            while (d < -3.14159265f) d += 6.2831853f;
            o->tail = clampf(fabsf(d), 0.04f, 1.2f);
        }
    } else if (IS_TEXT(lay_type[o - lay_obj])) {
        /* a corner of a text: the side it is on moves along the text's own direction, the other side stays */
        float co = cosf(o->rot), si = sinf(o->rot), du = dx * co + dy * si;
        float cx0 = (og_o0.x0 + og_o0.x1) * 0.5f, cy0 = (og_o0.y0 + og_o0.y1) * 0.5f;
        float l0 = og_o0.x0 - cx0, l1 = og_o0.x1 - cx0, hy = (og_o0.y1 - og_o0.y0) * 0.5f;
        if (og == 0 || og == 3) l0 += du; else l1 += du;
        float mid = (l0 + l1) * 0.5f, hw = (l1 - l0) * 0.5f, cx = cx0 + mid * co, cy = cy0 + mid * si;
        o->x0 = cx - hw; o->x1 = cx + hw;
        o->y0 = cy - hy; o->y1 = cy + hy;
    } else {
        if (og == 0 || og == 3) o->x0 = og_o0.x0 + dx; else o->x1 = og_o0.x1 + dx;
        if (og < 2) o->y0 = og_o0.y0 + dy; else o->y1 = og_o0.y1 + dy;
    }
    rerender_pending = 1;
}

/* round: 0 a square, 1 a round knob, 2 a round knob in orange (the handles of the text) */
static void handle_draw(float mx, float my, int round)
{
    int x = (int)lroundf(ps_x(mx, my) / hk), y = (int)lroundf(ps_y(mx, my) / hk);
    hs_in();
    if (hk != 1) { /* a tablet: all handles are small */
        rbox(x - 10, y - 10, 21, 21, round ? 10 : 3, 255, 255, 255);
        if (round == 2) rbox(x - 6, y - 6, 13, 13, 6, 255, 140, 0);
        else rbox(x - 6, y - 6, 13, 13, round ? 6 : 2, 40, 120, 255);
    } else {
        rbox(x - 16, y - 16, 33, 33, round ? 16 : 4, 255, 255, 255);
        if (round == 2) rbox(x - 10, y - 10, 21, 21, 10, 255, 140, 0);
        else rbox(x - 10, y - 10, 21, 21, round ? 10 : 2, 40, 120, 255);
    }
    hs_out();
}

/* a handle that has a size of its own on the Brick (out and in: how wide its white edge and its middle are); on a
   tablet all handles are of one small size, that of handle_draw there */
static void handle_at(int x, int y, int out, int in, int round, int r, int g, int b)
{
    if (hk == 1) {
        if (round) { rbox(x - out / 2, y - out / 2, out, out, out / 2, 255, 255, 255); rbox(x - in / 2, y - in / 2, in, in, in / 2, r, g, b); }
        else { box(x - out / 2, y - out / 2, out, out, 255, 255, 255); box(x - in / 2, y - in / 2, in, in, r, g, b); }
        return;
    }
    x = (int)lroundf(x / hk); y = (int)lroundf(y / hk);
    hs_in();
    rbox(x - 10, y - 10, 21, 21, round ? 10 : 3, 255, 255, 255);
    rbox(x - 6, y - 6, 13, 13, round ? 6 : 2, r, g, b);
    hs_out();
}

/* a helper line of the overlay, two pixels wide, in the colour set */
static void oline(int x0, int y0, int x1, int y1)
{
    SDL_RenderDrawLine(ren, x0, y0, x1, y1);
    if (abs(x1 - x0) > abs(y1 - y0)) SDL_RenderDrawLine(ren, x0, y0 + 1, x1, y1 + 1);
    else SDL_RenderDrawLine(ren, x0 + 1, y0, x1 + 1, y1);
}

/* the handles of the object being edited, drawn over the picture */
static void obj_overlay(void)
{
    int type = lay_type[lay_active];
    const Obj *o = &lay_obj[lay_active];
    const char *hint = "";
    if (!type || !lay_vis[lay_active]) return;
    SDL_SetRenderDrawColor(ren, 40, 120, 255, 255);
    if (type == OT_PANELS) {
        for (int f = 0; f < o->nfr; f++) { /* every strip: a line down its middle and a handle at each end */
            const float *t = o->fr[f].xy;
            if (IS_FLOAT(o->fr[f].n)) { /* a panel that floats: its edge (the chosen one in orange) and its handles */
                float q[RING_PTS * 2], hx, hy;
                int n = float_poly(o->fr[f].n, t, 0, q);
                if (f == pan_sel) SDL_SetRenderDrawColor(ren, 255, 140, 0, 255);
                else SDL_SetRenderDrawColor(ren, 40, 120, 255, 255);
                for (int i = 0; i < n; i++) {
                    int j = (i + 1) % n;
                    oline((int)lroundf(ps_x(q[2 * i], q[2 * i + 1])), (int)lroundf(ps_y(q[2 * i], q[2 * i + 1])),
                          (int)lroundf(ps_x(q[2 * j], q[2 * j + 1])), (int)lroundf(ps_y(q[2 * j], q[2 * j + 1])));
                }
                for (int i = 0; i < 4; i++) {
                    if (!FLOAT_ROUND(o->fr[f].n)) { hx = t[8 + 2 * i]; hy = t[9 + 2 * i]; }
                    else if (i > 1 || !ring_handle(TAPE_ROUND, t, i ? 5 : 3, &hx, &hy)) continue;
                    int x = (int)lroundf(ps_x(hx, hy)), y = (int)lroundf(ps_y(hx, hy));
                    if (f == pan_sel) handle_at(x, y, 23, 15, 0, 255, 140, 0);
                    else handle_at(x, y, 23, 15, 0, 40, 120, 255);
                }
                continue;
            }
            if (o->fr[f].n != 2) { /* a frame: the middle of its tape (the chosen one: both its edges, in orange) and its handles */
                static const int hv[3] = { 3, 5, 6 };
                float q[RING_PTS * 2];
                for (int e = (f == pan_sel ? -1 : 0); e <= (f == pan_sel ? 1 : 0); e++) {
                    int n = ring_loop(o->fr[f].n, t, e * t[4] * 0.5f, q);
                    if (f == pan_sel && e) SDL_SetRenderDrawColor(ren, 255, 140, 0, 255);
                    else SDL_SetRenderDrawColor(ren, 40, 120, 255, 255);
                    for (int i = 0; i < n; i++) {
                        int j = (i + 1) % n;
                        oline((int)lroundf(ps_x(q[2 * i], q[2 * i + 1])), (int)lroundf(ps_y(q[2 * i], q[2 * i + 1])),
                              (int)lroundf(ps_x(q[2 * j], q[2 * j + 1])), (int)lroundf(ps_y(q[2 * j], q[2 * j + 1])));
                    }
                }
                for (int i = 0; i < 3; i++) {
                    float hx, hy;
                    if (!ring_handle(o->fr[f].n, t, hv[i], &hx, &hy)) continue;
                    int x = (int)lroundf(ps_x(hx, hy)), y = (int)lroundf(ps_y(hx, hy));
                    if (f == pan_sel) handle_at(x, y, 23, 15, 0, 255, 140, 0);
                    else handle_at(x, y, 23, 15, 0, 40, 120, 255);
                }
                continue;
            }
            int x0 = (int)lroundf(ps_x(t[0], t[1])), y0 = (int)lroundf(ps_y(t[0], t[1]));
            int x1 = (int)lroundf(ps_x(t[2], t[3])), y1 = (int)lroundf(ps_y(t[2], t[3]));
            if (f == pan_sel) { /* the chosen one: its whole shape, in orange */
                float p[8];
                SDL_Point q[5];
                tape_rect(t, 0, p);
                for (int i = 0; i < 5; i++) {
                    q[i].x = (int)lroundf(ps_x(p[2 * (i % 4)], p[2 * (i % 4) + 1]));
                    q[i].y = (int)lroundf(ps_y(p[2 * (i % 4)], p[2 * (i % 4) + 1]));
                }
                SDL_SetRenderDrawColor(ren, 255, 140, 0, 255);
                for (int i = 0; i < 4; i++) oline(q[i].x, q[i].y, q[i + 1].x, q[i + 1].y);
            } else SDL_SetRenderDrawColor(ren, 40, 120, 255, 255);
            oline(x0, y0, x1, y1);
            for (int v = 0; v < 2; v++) {
                int x = v ? x1 : x0, y = v ? y1 : y0;
                if (f == pan_sel) handle_at(x, y, 23, 15, 0, 255, 140, 0);
                else handle_at(x, y, 23, 15, 0, 40, 120, 255);
            }
        }
        if (og == 200 && og_moved) { /* the cut being drawn */
            float ax = ps_x(og_pen0[0], og_pen0[1]), ay = ps_y(og_pen0[0], og_pen0[1]), bx = pen.sx, by = pen.sy;
            if (fabsf(by - ay) < fabsf(bx - ax) * 0.14f) by = ay;
            else if (fabsf(bx - ax) < fabsf(by - ay) * 0.14f) bx = ax;
            SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
            for (int k = -1; k <= 1; k++) SDL_RenderDrawLine(ren, (int)ax + k, (int)ay, (int)bx + k, (int)by);
            for (int k = -1; k <= 1; k++) SDL_RenderDrawLine(ren, (int)ax, (int)ay + k, (int)bx, (int)by + k);
        }
    } else {
        for (int i = 0; i < 4; i++) { /* the frame, from corner to corner (a text's is turned with it) */
            float ax, ay, bx, by;
            obj_corner(o, i, &ax, &ay);
            obj_corner(o, (i + 1) & 3, &bx, &by);
            oline((int)lroundf(ps_x(ax, ay)), (int)lroundf(ps_y(ax, ay)), (int)lroundf(ps_x(bx, by)), (int)lroundf(ps_y(bx, by)));
        }
        for (int i = 0; i < 4 && !(type == OT_IMAGE && img_tool); i++) { /* (a picture that is being rubbed out shows no handles) */
            float x, y;
            obj_corner(o, i, &x, &y);
            handle_draw(x, y, 0);
        }
        if (type == OT_IMAGE && !img_tool) { /* the middle of every side, and the knob that turns it */
            float q[8], ax, ay, kx, ky;
            image_quad(o, q);
            for (int i = 0; i < 4; i++) handle_draw((q[2 * i] + q[2 * ((i + 1) & 3)]) * 0.5f, (q[2 * i + 1] + q[2 * ((i + 1) & 3) + 1]) * 0.5f, 1);
            image_knob(q, zoom, &ax, &ay, &kx, &ky);
            SDL_SetRenderDrawColor(ren, 255, 140, 0, 255);
            oline((int)ps_x(ax, ay), (int)ps_y(ax, ay), (int)ps_x(kx, ky), (int)ps_y(kx, ky));
            handle_draw(kx, ky, 2);
        }
        if (obj_knob(o, type)) handle_draw(o->tx, o->ty, 1);
        if (type == OT_GUIDE)
            for (int i = 1; i < guide_vps(o); i++) {
                float x, y;
                guide_vp(o, i, &x, &y);
                handle_draw(x, y, 1);
            }
        if (type == OT_3D) { /* the handle of the box, the middle of every base, and the chosen body's size handles */
            H3Cam c;
            float p[3], x, y;
            h3_cam(o, &c);
            handle_draw((o->x0 + o->x1) * 0.5f, o->y0 < o->y1 ? o->y0 : o->y1, 1);
            for (int f = 0; f < o->nfr; f++) {
                if (f == pan_sel) { /* the handle that turns it: a black arm from its middle, with a black grip */
                    float mx, my;
                    int held = og == 600 + f * 8 + 4;
                    if (h3_turn_grip(&c, o->fr[f].xy, held, sp_x(pen.sx, pen.sy), sp_y(pen.sx, pen.sy), zoom, &mx, &my, &x, &y)) {
                        int ax = (int)lroundf(ps_x(mx, my)), ay = (int)lroundf(ps_y(mx, my));
                        int ix = (int)lroundf(ps_x(x, y)), iy = (int)lroundf(ps_y(x, y));
                        SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
                        oline(ax, ay, ix, iy);
                        oline(ax + 1, ay + 1, ix + 1, iy + 1);
                        rbox(ax - 5, ay - 5, 11, 11, 5, 0, 0, 0);
                        handle_at(ix, iy, 29, 23, 1, 0, 0, 0);
                    }
                }
                for (int v = (f == pan_sel ? 3 : 0); v >= 0; v--) {
                    if (v == 1 && o->fr[f].n == H3_FLOOR) continue;
                    h3_handle(o->fr[f].xy, v, p);
                    if (!h3_page(&c, p, &x, &y) || !obj_in_box(o, x, y)) continue;
                    if (v == 0) handle_draw(x, y, f == pan_sel ? 2 : 1);
                    else {
                        int ix = (int)lroundf(ps_x(x, y)), iy = (int)lroundf(ps_y(x, y));
                        handle_at(ix, iy, 23, 15, 0, 255, 140, 0);
                    }
                }
            }
        }
        if (type == OT_3D) { /* the camera's buttons; the view shown stands over them */
            static const char *vn[4] = { "", "TOP VIEW", "FRONT VIEW", "LEFT VIEW" };
            int view = h3_viewof(o);
            for (int k = 0; k < H3_BUTTONS; k++) {
                SDL_Rect q = h3_brect(k);
                int off = view && k >= 6;
                rbox(q.x, q.y, q.w, q.h, 10, 0, 0, 0);
                text(font_small, h3_blabel[k], q.x + q.w / 2, q.y + q.h / 2 - 14, 1, off ? (SDL_Color){ 110, 110, 110, 255 } : (SDL_Color){ 235, 235, 235, 255 });
            }
            if (view) {
                rbox(W / 2 - 90, H - 108, 180, 38, 10, 255, 140, 0);
                text(font_small, vn[view], W / 2, H - 103, 1, (SDL_Color){ 0, 0, 0, 255 });
            }
        }
        if (type == OT_SOUND) { /* a small knob over every letter; the one held is orange */
            SLetter L[OBJ_TEXT_MAX];
            float w, h;
            int n = sound_layout(o, L, &w, &h);
            for (int i = 0; i < n; i++) {
                float mx, my;
                if (L[i].cp == ' ' || L[i].idx >= SOUND_LETTERS) continue;
                sound_knob(o, &L[i], &mx, &my);
                int x = (int)lroundf(ps_x(mx, my)), y = (int)lroundf(ps_y(mx, my));
                if (og == 300 + L[i].idx || og == 500 + L[i].idx) handle_at(x, y, 19, 13, 1, 255, 140, 0);
                else handle_at(x, y, 19, 13, 1, 40, 120, 255);
            }
        }
        if (type == OT_BUBBLE || IS_TEXT(type)) {
            float mx, my, kx, ky;
            obj_text_mid(o, &mx, &my);
            obj_turn_knob(o, &kx, &ky);
            SDL_SetRenderDrawColor(ren, 255, 140, 0, 255);
            oline((int)ps_x(mx, my), (int)ps_y(mx, my), (int)ps_x(kx, ky), (int)ps_y(kx, ky));
            handle_draw(kx, ky, 2);
            if (type != OT_SOUND) handle_draw(mx, my, 2); /* the middle of the text (a sound word's letters stay free) */
            if (type == OT_BUBBLE && obj_tail_knob(o, &kx, &ky)) handle_draw(kx, ky, 1);
        }
        /* only the buttons, each with one word: what the handles do shows itself, and the question mark explains */
        hint = type == OT_BUBBLE || IS_TEXT(type) ? "*A* text"
             : type == OT_IMAGE  ? (img_tool == 1 ? "*UP / DOWN* width   *L1* handles   *X* lasso"
                                  : img_tool == 2 ? "*L1* eraser   *X* handles"
                                  : "*L1* eraser   *X* lasso")
             : "";
    }
    if (bar_w) hint = ""; /* a tablet: no words under the picture; the question mark explains */
    if (!hint[0]) return; /* the panels need no words */
    hint_in(880);
    {   /* a black box as wide as the words, between the two icons in the corners */
        guide_black(hint, H - 58, 44, (SDL_Color){ 235, 235, 235, 255 });
    }
    hint_out();
}

/* ----- an object's settings: the buttons at the right of the layers panel ----- */


static float cyc(float v, const float *l, int n)
{
    int b = 0;
    for (int i = 1; i < n; i++)
        if (fabsf(l[i] - v) < fabsf(l[b] - v)) b = i;
    return l[(b + 1) % n];
}

static void obj_text_edit(int id)
{
    if (lay_type[id] == OT_3D) { /* a 3D helper: only if it holds letters */
        int any = 0;
        for (int f = 0; f < lay_obj[id].nfr; f++) any |= lay_obj[id].fr[f].n == H3_TEXT;
        if (!any) return;
    } else if (lay_type[id] != OT_BUBBLE && !IS_TEXT(lay_type[id])) return;
    stroke_finish();
    title_open_obj(id);
}

/* the keyboard is done: the text goes into the object */
static void obj_text_done(int id, const char *t, float size, int font)
{
    if (!lay_type[id]) return;
    ohist_push(id);
    snprintf(lay_obj[id].text, OBJ_TEXT_MAX, "%s", t);
    if (lay_type[id] == OT_3D) { /* its letters as bodies: each as wide as its line now is (the layer's size and font are the camera's) */
        Obj *o = &lay_obj[id];
        int one = pan_sel >= 0 && pan_sel < o->nfr && o->fr[pan_sel].n == H3_TEXT ? pan_sel : -1;
        for (int f = 0; f < o->nfr; f++) { /* the font goes to the chosen text body, or to all if none is chosen */
            if (o->fr[f].n == H3_TEXT && font >= 0 && font < LETTER_FONTS && (one < 0 || f == one)) o->fr[f].xy[11] = font + 1;
            h3_text_fit(o, f);
        }
        obj_save(id);
        return;
    }
    lay_obj[id].size = size;
    lay_obj[id].font = font;
    obj_save(id);
}

/* what setting k of a layer says, into buf; with act, it is changed to its next value first */
static void obj_setting(int id, int k, int act, char *buf, size_t n)
{
    static const float lines_b[] = { 0.3f, 0.5f, 0.8f, 1.2f }, lines_p[] = { 0.3f, 0.5f, 0.8f, 1.2f, 2.0f };
    static const char *pstyle[] = { "SOLID", "DOUBLE", "NO LINE" };
    static const float gut[] = { 1, 2, 3, 4, 6, 8, 12, 16, 24 };
    static const float cnt[] = { 40, 80, 140, 220 }, lw[] = { 0.3f, 0.6f, 1.0f, 1.6f }, gap[] = { 0.15f, 0.30f, 0.45f, 0.60f };
    static const char *shape[] = { "ROUND", "BOX", "SHOUT", "CLOUD" }, *kind[] = { "FOCUS LINES", "SPEED LINES", "BURST" };
    Obj *o = &lay_obj[id];
    static const char *look[] = { "WHITE, BLACK LINE", "BLACK, WHITE LINE", "BLACK, BLACK LINE" };
    static const float oln[] = { 0, 0.2f, 0.4f, 0.7f, 1.0f, 1.5f, 2.0f, 3.0f };
    int type = lay_type[id], text_key = (type == OT_BUBBLE && k == 6) || (IS_TEXT(type) && k == 4);
    buf[0] = 0;
    if (type == OT_INK) { /* an ink layer has one button: all its ink away, asked for twice */
        if (k == 0 && act) {
            if (lp_clear_was) layer_clear(id); else lp_clear = 1;
        }
        if (k == 0) snprintf(buf, n, lp_clear ? "TAP AGAIN TO CLEAR" : "CLEAR THIS LAYER");
        return;
    }
    if (type != OT_IMAGE && k == obj_nset(type) - 1) { /* the last button of every object (but a picture): it becomes ink. Asked for twice, as it cannot be taken back */
        if (act) {
            if (!lp_clear_was) lp_clear = k + 1;
            else if (obj_to_ink(id)) { buf[0] = 0; return; } /* it is an ink layer now */
        }
        snprintf(buf, n, lp_clear ? "TAP AGAIN: IT STAYS INK" : ink_count() >= MAX_INK ? "(NO ROOM FOR MORE INK)" : "TURN INTO INK");
        return;
    }
    if (act && text_key) { obj_text_edit(id); return; }
    if (act && IS_TEXT(type) && (k == 1 || k == 2)) { panel_open_obj(id, k); return; } /* the chooser of colours and tones */
    if (act) ohist_push(id);
    switch (type) {
    case OT_PANELS:
        if (pan_sel >= o->nfr) pan_sel = -1;
        if (k == 0) { if (act) o->line = cyc(o->line, lines_p, 5); snprintf(buf, n, "LINE %g mm", o->line); }
        if (k == 1) { if (act) o->style = (o->style + 1) % 3; snprintf(buf, n, "STYLE %s", pstyle[o->style % 3]); }
        if (k == 2) { /* the width of the chosen strip, and of the strips laid from now on */
            int fl = pan_sel >= 0 && IS_FLOAT(o->fr[pan_sel].n); /* a panel that floats has no width: the button is for new tape */
            float *w = pan_sel >= 0 && !fl ? &o->fr[pan_sel].xy[4] : &o->size;
            if (act) { *w = cyc(*w, gut, 9); o->size = *w; }
            snprintf(buf, n, "%s %g mm", "TAPE", (double)*w);
        }
        if (k == 3) {
            if (act) panels_remove(o, pan_sel);
            snprintf(buf, n, pan_sel < 0 ? "(REMOVE)" : "REMOVE");
        }
        if (k == 4) {
            if (act) { panels_default(o); pan_sel = -1; }
            snprintf(buf, n, "START AGAIN");
        }
        if (k == 5) { if (act) panels_add_ring(o, TAPE_ROUND); snprintf(buf, n, "+ OVAL FRAME"); }
        if (k == 6) { if (act) panels_add_ring(o, TAPE_ROUNDED); snprintf(buf, n, "+ ROUNDED"); }
        if (k == 7) { if (act) panels_add_float(o, FLOAT_BOX); snprintf(buf, n, "+ FLOAT BOX"); }
        if (k == 8) { if (act) panels_add_float(o, FLOAT_OVAL); snprintf(buf, n, "+ FLOAT OVAL"); }
        if (k == 9) { /* the chosen floating one: filled, or only its outline */
            int *kn = pan_sel >= 0 && IS_FLOAT(o->fr[pan_sel].n) && o->fr[pan_sel].n != FREE_BOX ? &o->fr[pan_sel].n : NULL;
            if (act && kn) *kn = *kn == FLOAT_BOX ? FLOAT_BOX_CLEAR : *kn == FLOAT_BOX_CLEAR ? FLOAT_BOX : *kn == FLOAT_OVAL ? FLOAT_OVAL_CLEAR : FLOAT_OVAL;
            if (kn) snprintf(buf, n, "%s", FLOAT_CLEAR(*kn) ? "TRANSPARENT" : "FILLED");
            else snprintf(buf, n, "(FILLED)");
        }
        if (k == 10) { if (act) panels_add_float(o, FREE_BOX); snprintf(buf, n, "+ FREE PANEL"); }
        break;
    case OT_BUBBLE:
        if (k == 0) { if (act) o->style = (o->style + 1) % 4; snprintf(buf, n, "SHAPE   %s", shape[o->style & 3]); }
        if (k == 1) { if (act) o->look = (o->look + 1) % 3; snprintf(buf, n, "COLOURS   %s", look[o->look % 3]); }
        if (k == 2) { if (act) o->line = cyc(o->line, lines_b, 4); snprintf(buf, n, "LINE   %g mm", o->line); }
        if (k == 3) { if (act) o->dash = !o->dash; snprintf(buf, n, "LINE STYLE   %s", o->dash ? "DASHED" : "SOLID"); }
        if (k == 4) { if (act) o->tailkind = !o->tailkind; snprintf(buf, n, "TAIL   %s", o->tailkind ? "SMALL BUBBLES" : "POINTED"); }
        if (k == 5) { if (act) o->size = cyc(o->size, ed_sizes, ED_SIZES); snprintf(buf, n, "TEXT SIZE   %g mm", o->size); }
        if (k == 6) snprintf(buf, n, "EDIT TEXT");
        if (k == 7) { if (act) o->font = (o->font + 1) % LETTER_FONTS; snprintf(buf, n, "FONT   %s", letter_font_name[o->font % LETTER_FONTS]); }
        break;
    case OT_TEXT: case OT_SOUND:
        if (k == 6 && type == OT_SOUND) {
            if (act) memset(o->fr, 0, sizeof(o->fr));
            snprintf(buf, n, "LETTERS BACK IN LINE");
        }
        if (k == 6 && type == OT_TEXT) { /* how the lines stand in the box */
            static const char *al[4] = { "CENTRE", "LEFT", "RIGHT", "BLOCK" };
            if (act) o->align = (o->align + 1) & 3;
            snprintf(buf, n, "ALIGN   %s", al[o->align & 3]);
        }
        if (k == 0) { if (act) o->size = cyc(o->size, ed_sizes, ED_SIZES); snprintf(buf, n, "TEXT SIZE   %g mm", o->size); }
        if (k == 1) snprintf(buf, n, "FILL");       /* these two open the chooser of colours and tones */
        if (k == 2) snprintf(buf, n, "OUTLINE");
        if (k == 3) {
            if (act) o->oline = cyc(o->oline, oln, 8);
            if (o->oline > 0) snprintf(buf, n, "OUTLINE WIDTH   %g mm", o->oline); else snprintf(buf, n, "OUTLINE WIDTH   NONE");
        }
        if (k == 4) snprintf(buf, n, "EDIT TEXT");
        if (k == 5) { if (act) o->font = (o->font + 1) % LETTER_FONTS; snprintf(buf, n, "FONT   %s", letter_font_name[o->font % LETTER_FONTS]); }
        break;
    case OT_EFFECT:
        if (k == 0) { if (act) o->style = (o->style + 1) % 3; snprintf(buf, n, "KIND   %s", kind[o->style % 3]); }
        if (k == 1) { if (act) o->count = (int)cyc((float)o->count, cnt, 4); snprintf(buf, n, "LINES   %d", o->count); }
        if (k == 2) { if (act) o->line = cyc(o->line, lw, 4); snprintf(buf, n, "WIDTH   %g mm", o->line); }
        if (k == 3) { if (act) o->gap = cyc(o->gap, gap, 4); snprintf(buf, n, "OPEN MIDDLE   %d %%", (int)lroundf(o->gap * 100)); }
        if (k == 4) { if (act) o->color = o->color ? 0 : 0xffffff; snprintf(buf, n, "COLOUR   %s", o->color ? "WHITE" : "BLACK"); }
        break;
    case OT_GUIDE: {
        static const char *gk[6] = { "ONE POINT", "TWO POINT", "THREE POINT", "SPHERIC", "GRID", "ISOMETRIC" };
        static const char *gc[3] = { "COLOURED", "BLUE", "BLACK" };
        static const float gn[4] = { 8, 16, 32, 64 }, gs[5] = { 2, 5, 10, 20, 40 }, gw[4] = { 0.1f, 0.2f, 0.3f, 0.5f };
        if (k == 0) { if (act) { o->style = (o->style + 1) % 6; guide_place(o); } snprintf(buf, n, "KIND   %s", gk[o->style % 6]); }
        if (k == 1) {
            if (o->style >= 4) { if (act) o->size = cyc(o->size, gs, 5); snprintf(buf, n, "%s   %g mm", o->style == 4 ? "SQUARES" : "EDGES", o->size); }
            else { if (act) o->count = (int)cyc((float)o->count, gn, 4); snprintf(buf, n, "LINES   %d", o->count); }
        }
        if (k == 2) { if (act) o->line = cyc(o->line, gw, 4); snprintf(buf, n, "WIDTH   %g mm", o->line); }
        if (k == 3) { if (act) o->look = (o->look + 1) % 3; snprintf(buf, n, "COLOUR   %s", gc[o->look % 3]); }
        break;
    }
    case OT_3D: {
        static const char *ck[3] = { "PERSPECTIVE", "ISOMETRIC", "SPHERIC" }, *lens[3] = { "WIDE", "NORMAL", "LONG" };
        static const char *gc[3] = { "COLOURED", "BLUE", "BLACK" };
        int sel = pan_sel >= 0 && pan_sel < o->nfr ? pan_sel : -1;
        if (k == 0) {
            if (act) {
                o->style = (o->style + 1) % 3;
                if (o->style == 1) { o->rot = 0.7853982f; o->tail = 0.6154797f; } /* the true isometric view to start from */
            }
            snprintf(buf, n, "CAMERA   %s", ck[o->style % 3]);
        }
        if (k == 1) { if (act) o->font = (o->font + 1) % 3; snprintf(buf, n, "FOCUS   %s", lens[o->font >= 0 && o->font < 3 ? o->font : 1]); }
        if (k >= 2 && k <= 8) {
            static const char *add[7] = { "+ FLOOR", "+ CUBE", "+ CYLINDER", "+ BALL", "+ FIGURE", "+ TEXT", "+ WHEEL" };
            if (act) { int at = h3_add(o, H3_FLOOR + k - 2); if (at >= 0) { pan_sel = at; h3_text_fit(o, at); } }
            snprintf(buf, n, "%s", add[k - 2]);
        }
        if (k == 9) { /* one more of the chosen body, a little to the side */
            if (act && sel >= 0 && o->nfr < MAX_FRAMES - 1) {
                o->fr[o->nfr] = o->fr[sel];
                o->fr[o->nfr].xy[0] += o->fr[sel].xy[3] * 0.6f;
                o->fr[o->nfr].xy[2] += o->fr[sel].xy[5] * 0.6f;
                pan_sel = o->nfr++;
                h3_text_fit(o, pan_sel);
            }
            snprintf(buf, n, sel >= 0 ? "DUPLICATE" : "(tap a dot)");
        }
        if (k == 10) {
            if (act && sel >= 0) {
                for (int i = sel; i < o->nfr - 1; i++) o->fr[i] = o->fr[i + 1];
                o->nfr--;
                pan_sel = -1;
            }
            snprintf(buf, n, sel >= 0 ? "REMOVE" : "(tap a dot)");
        }
        if (k == 11) { if (act) H3_X(o)[5] = H3_X(o)[5] != 0 ? 0 : 1; snprintf(buf, n, "%s", H3_X(o)[5] != 0 ? "SOLID" : "ALL LINES"); }
        if (k == 12) { if (act) o->look = (o->look + 1) % 3; snprintf(buf, n, "%s", gc[o->look % 3]); }
        break;
    }
    case OT_IMAGE: {
        static const char *nm[6] = { "FIT THE PAGE", "COVER THE PAGE", "", "TURN 90\xc2\xb0", "MIRROR", "RESET SHAPE" };
        const Pic *p = pic_get(o->text);
        float q[8], r[8];
        int have = image_quad(o, q);
        if (k > 6) break;
        if (k == 6) { /* all that was rubbed out of it */
            snprintf(buf, n, "BRING BACK ERASED");
            if (act) {
                ohist_push(id);
                if (ie_restore(o, o->seed)) o->seed++; else nohist--;
            }
            break;
        }
        if (k == 2) { /* corners and sides go freely, or the picture keeps its shape */
            if (act) o->dash = !o->dash;
            snprintf(buf, n, "DISTORT  %s", o->dash ? "ON" : "OFF");
            break;
        }
        snprintf(buf, n, "%s", nm[k]);
        if (!act || !have || !p) break;
        float cx = (q[0] + q[2] + q[4] + q[6]) * 0.25f, cy = (q[1] + q[3] + q[5] + q[7]) * 0.25f;
        float ar = (float)p->w[0] / p->h[0], w = 0, h = 0;
        memcpy(r, q, sizeof(r));
        if (k < 2) { /* upright: as large as fits the page, or so large that it covers the page */
            w = PAGE_W_MM; h = PAGE_H_MM;
            if ((w / h > ar) == (k == 0)) w = h * ar; else h = w / ar;
            cx = PAGE_W_MM * 0.5f; cy = PAGE_H_MM * 0.5f;
        } else if (k == 5) { /* upright and in its own shape again, about as large as it is, where it is */
            float area = 0;
            for (int i = 0; i < 4; i++) area += q[2 * i] * q[2 * ((i + 1) & 3) + 1] - q[2 * i + 1] * q[2 * ((i + 1) & 3)];
            area = fabsf(area) * 0.5f;
            h = sqrtf(area / ar); w = h * ar;
        }
        if (k < 2 || k == 5) {
            const float t[8] = { cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f, cx - w * 0.5f, cy + h * 0.5f };
            memcpy(r, t, sizeof(r));
        } else if (k == 3) {
            for (int i = 0; i < 4; i++) { r[2 * i] = cx - (q[2 * i + 1] - cy); r[2 * i + 1] = cy + (q[2 * i] - cx); }
        } else if (k == 4) { /* left and right change places: the corners stay where they are */
            const float t[8] = { q[2], q[3], q[0], q[1], q[6], q[7], q[4], q[5] };
            memcpy(r, t, sizeof(r));
        }
        if (image_quad_ok(r)) image_set(o, r);
        break;
    }
    default: break;
    }
    if (act) obj_save(id);
}

/* ----- the layers panel ----- */

static void lpanel_toggle(void)
{
    stroke_finish();
    if (lp_drag >= 0) lpanel_drag_end(); /* a slider still held is let go */
    lpanel_open = !lpanel_open;
    panel_open = 0;
    panel_obj = 0;
    lpanel_del = 0; lpanel_mrg = 0;
    lp_clear = 0;
    lp_focus = 0;
    lp_paper = 0;
    og = -1;
    if (lpanel_open) {
        for (int z = 0; z < lay_n; z++)
            if (lay_order[z] == lay_active) lpanel_sel = lp_z_row(z);
        lp_see();
    }
    if (pen.touching) pen_block = 1;
}

/* A, or a pen tap, on a row: that layer is the one worked on */
static void lpanel_activate(int row)
{
    layer_select(lay_order[lp_row_z(row)]);
    if (!bar_w) lpanel_open = 0; /* on a tablet the panel stays: a tap beside it closes it */
    pen_block = pen.touching; /* the tap that chose the layer must not draw */
}

/*
 * A picture is brought in: on a tablet Android lets the user pick one (from the tablet or from Google Drive and
 * the like), and hands a copy over. The file goes into the book's folder as it is, under a name of its own, and an
 * image layer shows it, as large as fits four fifths of the page. (To try it out: MANGADRAW_IMAGE names a file.)
 */
static int pi_wait;
static void image_take(const char *file)
{
    char dir[600], to[700], name[32];
    int w, h, comp, num = 1;
    struct stat sb;
    if (mode != MODE_DRAW || lay_n >= MAX_LAYERS || !stbi_info(file, &w, &h, &comp) || w < 1 || h < 1) {
        printf("image: not taken (%s; mode %d, %d layers)\n", stbi_failure_reason() ? stbi_failure_reason() : "-", mode, lay_n);
        return;
    }
    book_path(dir, sizeof(dir), cur_book);
    do { snprintf(name, sizeof(name), "img_%04d", num++); snprintf(to, sizeof(to), "%s/%s", dir, name); } while (stat(to, &sb) == 0 && num < 10000);
    if (!tree_copy(file, to)) { remove(to); printf("image: not copied\n"); return; }
    pic_book = cur_book;
    if (!layer_new(OT_IMAGE)) { remove(to); return; }
    Obj *o = &lay_obj[lay_active];
    float ar = (float)w / h, pw = PAGE_W_MM * 0.8f, ph = PAGE_H_MM * 0.8f;
    if (pw / ph > ar) pw = ph * ar; else ph = pw / ar;
    snprintf(o->text, sizeof(o->text), "%s", name);
    {
        float x0 = (PAGE_W_MM - pw) * 0.5f, y0 = (PAGE_H_MM - ph) * 0.5f;
        const float t[8] = { x0, y0, x0 + pw, y0, x0 + pw, y0 + ph, x0, y0 + ph };
        image_set(o, t);
    }
    obj_save(lay_active);
    lpanel_open = 0;
    rerender_pending = 1;
    need_present = 1;
    printf("image: %s, %dx%d\n", name, w, h);
}
static void image_pick(void)
{
    if (lay_n >= MAX_LAYERS) return;
#ifdef __ANDROID__
    up_java("mangakaPickImage", NULL, NULL, 0);
    pi_wait = 1;
#else
    if (getenv("MANGADRAW_IMAGE") && !getenv("MANGADRAW_GDLIST")) image_take(getenv("MANGADRAW_IMAGE"));
    else { lpanel_open = 0; gp_begin(); }
#endif
}
/* has Android handed the picture over? */
static int image_tick(void)
{
#ifdef __ANDROID__
    static Uint32 next;
    Uint32 now = SDL_GetTicks();
    char st[32], path[700];
    if (!pi_wait || !SDL_TICKS_PASSED(now, next)) return 0;
    next = now + 300;
    up_java("mangakaPickState", NULL, st, sizeof(st));
    if (!st[0]) return 0;
    pi_wait = 0;
    printf("image: picked, %s\n", st);
    if (strcmp(st, "ready") != 0) return 0;
    snprintf(path, sizeof(path), "%s/picture", SDL_AndroidGetInternalStoragePath());
    image_take(path);
    remove(path);
    return 1;
#else
    (void)pi_wait;
    return 0;
#endif
}
/* A, or a pen tap, on a button at the right */
static void lpanel_press(int k)
{
    char buf[64];
    int id = lay_order[lp_row_z(lpanel_sel)];
    if (k == OT_IMAGE && k < LP_ADD) { image_pick(); return; } /* a picture is picked first; its layer follows */
    if (k < LP_ADD) {
        if (!layer_new(k)) return;
        for (int z = 0; z < lay_n; z++)
            if (lay_order[z] == lay_active) lpanel_sel = lp_z_row(z);
        lp_see();
        if (k != OT_INK && !bar_w) { lpanel_open = 0; pen_block = pen.touching; } /* straight to its handles */
        return;
    }
    if (k - LP_ADD < obj_nset(lay_type[id])) obj_setting(id, k - LP_ADD, 1, buf, sizeof(buf));
}

static void lpanel_move(int dir)
{
    int z = lp_row_z(lpanel_sel);
    if (z + dir < 0 || z + dir >= lay_n) return;
    layer_move(z, dir);
    lpanel_sel = lp_z_row(z + dir);
    lp_see();
}

/* the opacity slider of a row: where its line begins and ends */
static void lp_slider(SDL_Rect q, int *x0, int *x1) { *x0 = q.x + 24; *x1 = q.x + q.w - 172; }

/* the pen on a slider: the layer is as opaque as the pen is far along it */
static void lpanel_drag(float x)
{
    int x0, x1, row = -1;
    for (int z = 0; z < lay_n; z++)
        if (lay_order[z] == lp_drag) row = lp_z_row(z);
    if (row < 0) { lp_drag = -1; return; }
    lp_slider(lp_rect(row), &x0, &x1);
    int op = (int)lroundf((x - x0) * 100.0f / (x1 - x0));
    op = op < 0 ? 0 : op > 100 ? 100 : op;
    if (op == lay_op[lp_drag]) return;
    lay_op[lp_drag] = op;
    rerender_pending = 1;
    need_present = 1;
}

/* the pen is lifted off a slider: what it was set to is kept in the page file */
static void lpanel_drag_end(void)
{
    lp_drag = -1;
    layer_changed();
}

/* L2 in the panel: the chosen layer ten percent more see-through; from the faintest back to solid */
static void lpanel_opacity_step(void)
{
    int id = lay_order[lp_row_z(lpanel_sel)];
    stroke_finish();
    lay_op[id] = lay_op[id] <= 10 ? 100 : (lay_op[id] - 1) / 10 * 10;
    layer_changed();
}

static void lpanel_button(int b);
static void lpanel_move(int dir);
static void lpanel_tap(float x, float y)
{
    if (bar_w && (x < LP_X || x >= LP_X + LP_W || y < LP_Y || y >= LP_Y + LP_H)) { /* a tablet: a tap beside the panel closes it */
        lpanel_toggle();
        pen_block = pen.touching;
        need_present = 1;
        return;
    }
    lp_paper = 0;
    if (in_rect(lp_prect(), x, y)) { /* the paper: its colour */
        lp_paper = 1;
        lp_focus = 0;
        lpanel_del = 0; lpanel_mrg = 0; lp_clear = 0;
        if (x >= lp_prect().x + lp_prect().w - 72) { stroke_finish(); paper_vis_toggle(); } /* the square at the right: show / hide */
        else panel_open_paper();
        pen_block = pen.touching;
        need_present = 1;
        return;
    }
    for (int i = 0; i < LP_ACTS; i++) { /* name, delete (a second tap confirms), up, down, merge down (a second tap confirms) */
        SDL_Rect q = lp_arect(i);
        if (x < q.x - 3 || x >= q.x + q.w + 3 || y < q.y - 2 || y >= q.y + q.h + 2) continue;
        if (i == 0) lpanel_button(SDL_CONTROLLER_BUTTON_Y);
        else if (i == 1) lpanel_button(SDL_CONTROLLER_BUTTON_X);
        else if (i == 4) { /* merge down: a second tap does it */
            int z = lp_row_z(lpanel_sel), was = lpanel_mrg;
            lpanel_del = 0; lpanel_mrg = 0; lp_clear_was = lp_clear; lp_clear = 0;
            if (layer_can_merge(z)) {
                if (!was) lpanel_mrg = 1;
                else if (layer_merge(z)) { lpanel_sel = lp_z_row(z - 1); lp_see(); }
            }
        }
        else { lpanel_del = 0; lpanel_mrg = 0; lp_clear_was = lp_clear; lp_clear = 0; lpanel_move(i == 2 ? 1 : -1); lp_see(); }
        pen_block = pen.touching;
        need_present = 1;
        return;
    }
    lpanel_del = 0; lpanel_mrg = 0;
    lp_clear_was = lp_clear; /* anything but choosing it again takes the question back */
    lp_clear = 0;
    for (int row = lp_scroll; row < lay_n && row < lp_scroll + LP_VIS; row++) {
        SDL_Rect q = lp_rect(row);
        int x0, x1;
        if (x < q.x || x >= q.x + q.w || y < q.y - 4 || y >= q.y + q.h + 4) continue;
        lpanel_sel = row;
        lp_focus = 0;
        lp_slider(q, &x0, &x1);
        if (y >= q.y + q.h - 28 && x >= x0 - 14 && x <= x1 + 14) { /* its slider: how opaque the layer is */
            stroke_finish();
            lp_drag = lay_order[lp_row_z(row)];
            lpanel_drag(x);
            need_present = 1;
            return;
        }
        if (x >= q.x + q.w - 72) layer_toggle(lay_order[lp_row_z(row)]); /* the square at the right: show / hide */
        else lpanel_activate(row);
        need_present = 1;
        return;
    }
    int nset = obj_nset(lay_type[lay_order[lp_row_z(lpanel_sel)]]);
    for (int k = 0; k < LP_ADD + nset; k++) {
        SDL_Rect q = lp_brect(k);
        if (x < q.x || x >= q.x + q.w || y < q.y || y >= q.y + q.h) continue;
        lp_focus = 1;
        lp_item = k;
        lpanel_press(k);
        need_present = 1;
        return;
    }
}

static void lpanel_button(int b)
{
    int was = lpanel_del, z = lp_row_z(lpanel_sel), id = lay_order[z];
    int nitem = LP_ADD + obj_nset(lay_type[id]);
    if (lp_paper) { /* on the paper's row: A sets its colour, up leads back to the layers */
        lpanel_del = 0; lpanel_mrg = 0; lp_clear = 0;
        if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) lp_paper = 0;
        else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) { lp_paper = 0; lp_focus = 1; lp_item = 0; }
        else if (b == SDL_CONTROLLER_BUTTON_A) panel_open_paper();
        else if (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) { stroke_finish(); paper_vis_toggle(); }
        else if (b == SDL_CONTROLLER_BUTTON_B) lpanel_toggle();
        return;
    }
    lpanel_del = 0; lpanel_mrg = 0;
    lp_clear_was = lp_clear;
    lp_clear = 0;
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
        if (lp_focus && lay_type[id] == OT_PANELS && lp_item >= LP_ADD) { /* the panels' two columns */
            int i = lp_item - LP_ADD;
            lp_item = lp_item == nitem - 1 ? nitem - 2 : i >= 2 ? lp_item - 2 : LP_ADD - 2 + i;
        } else if (lp_focus) { if (lp_item > 0) lp_item -= lp_item >= LP_ADD ? 1 : lp_item >= 3 ? 3 : 0; }
        else if (lpanel_sel > 0) lpanel_sel--;
        break;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        if (lp_focus && lay_type[id] == OT_PANELS && lp_item >= LP_ADD) {
            if (lp_item < nitem - 1) lp_item = lp_item + 2 < nitem - 1 ? lp_item + 2 : nitem - 1;
        } else if (lp_focus) {
            int next = lp_item < LP_ADD ? lp_item + 3 : lp_item + 1; /* the "add" buttons stand three in a row */
            if (lp_item < LP_ADD && next > LP_ADD) next = LP_ADD;
            if (next < nitem) lp_item = next;
        } else if (lpanel_sel < lay_n - 1) lpanel_sel++;
        else lp_paper = 1; /* under the last layer lies the paper */
        break;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
        if (!lp_focus) { lp_focus = 1; lp_item = nitem > LP_ADD ? LP_ADD : 0; }
        else if (lay_type[id] == OT_PANELS && lp_item >= LP_ADD) { if ((lp_item - LP_ADD) % 2 == 0 && lp_item + 1 < nitem - 1) lp_item++; }
        else if (lp_item < LP_ADD - 1 && lp_item % 3 != 2) lp_item++;
        break;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
        if (lp_focus && lay_type[id] == OT_PANELS && lp_item >= LP_ADD && lp_item < nitem - 1 && (lp_item - LP_ADD) % 2 == 1) lp_item--;
        else if (lp_focus && lp_item < LP_ADD && lp_item % 3 != 0) lp_item--;
        else lp_focus = 0;
        break;
    case SDL_CONTROLLER_BUTTON_A:
        if (lp_focus) lpanel_press(lp_item); else lpanel_activate(lpanel_sel);
        break;
    case SDL_CONTROLLER_BUTTON_Y: stroke_finish(); title_open_layer(id); break; /* name, as for books */
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: layer_toggle(id); break;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: lpanel_move(1); break; /* one step up in the stack; R2 moves it down */
    case SDL_CONTROLLER_BUTTON_X:
        if (lay_n <= 1) break;
        if (!was) { lpanel_del = 1; break; }
        layer_delete(z);
        break;
    case SDL_CONTROLLER_BUTTON_B: lpanel_toggle(); break;
    default: break;
    }
    lp_see();
    nitem = LP_ADD + obj_nset(lay_type[lay_order[lp_row_z(lpanel_sel)]]);
    if (lp_item > nitem - 1) lp_item = nitem - 1;
}

static void lpanel_draw(void)
{
    const SDL_Color white = { 235, 235, 235, 255 }, grey = { 130, 130, 130, 255 }, black = { 0, 0, 0, 255 };
    char buf[64];
    lp_see();
    int sel_id = lay_order[lp_row_z(lpanel_sel)], nset = obj_nset(lay_type[sel_id]);
    rbox(LP_X, LP_Y, LP_W, LP_H, 18, 0, 0, 0);
    for (int row = lp_scroll; row < lay_n && row < lp_scroll + LP_VIS; row++) {
        SDL_Rect q = lp_rect(row);
        int id = lay_order[lp_row_z(row)], active = (id == lay_active), bg = active ? 235 : 44;
        if (row == lpanel_sel && !lp_paper) {
            if (lp_focus) rbox(q.x - 3, q.y - 3, q.w + 6, q.h + 6, 12, 150, 100, 0);
            else rbox(q.x - 5, q.y - 5, q.w + 10, q.h + 10, 14, 255, 170, 0);
        }
        rbox(q.x, q.y, q.w, q.h, 10, bg, bg, bg); /* the layer being worked on is the white row */
        layer_label(id, buf, sizeof(buf));
        text(font_small, buf, q.x + 24, q.y + 3, 0, active ? black : lay_vis[id] ? white : grey);
        if (lay_type[id]) text(font_small, obj_type_name[lay_type[id]], q.x + q.w - 72, q.y + 3, 2, grey);
        {   /* its slider: how opaque the layer is, with the figure after it */
            int x0, x1, sy = q.y + q.h - 15, tr = active ? 190 : 85, on = active ? 40 : 225;
            lp_slider(q, &x0, &x1);
            int kx = x0 + (x1 - x0) * lay_op[id] / 100;
            rbox(x0, sy - 3, x1 - x0, 6, 3, tr, tr, tr);
            if (kx > x0 + 3) rbox(x0, sy - 3, kx - x0, 6, 3, on, on, on);
            rbox(kx - 8, sy - 8, 16, 16, 8, on, on, on);
            snprintf(buf, sizeof(buf), "%d %%", lay_op[id]);
            text(font_small, buf, q.x + q.w - 72, q.y + q.h - 30, 2, active ? black : grey);
        }
        /* the square at the right: filled = shown, empty = hidden */
        int fg = active ? 0 : 235;
        rbox(q.x + q.w - 52, q.y + (q.h - 30) / 2, 30, 30, 7, fg, fg, fg);
        if (!lay_vis[id]) rbox(q.x + q.w - 49, q.y + (q.h - 30) / 2 + 3, 24, 24, 5, bg, bg, bg);
        if (lpanel_del && row == lpanel_sel) {
            rbox(q.x, q.y, q.w, q.h, 10, 230, 40, 40);
            text(font_small, bar_w ? "Delete this layer?" : "Delete this layer?  X or delete again", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, white);
        }
        if (lpanel_mrg && row == lpanel_sel) {
            rbox(q.x, q.y, q.w, q.h, 10, 230, 40, 40);
            text(font_small, bar_w ? "Merge into the layer below?" : "Merge into the layer below?  Tap merge again", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, white);
        }
    }
    {   /* the paper under them all: its colour */
        SDL_Rect q = lp_prect();
        if (q.x >= 0) { /* (not while it is scrolled out of sight) */
            if (lp_paper) rbox(q.x - 5, q.y - 5, q.w + 10, q.h + 10, 14, 255, 170, 0);
            rbox(q.x, q.y, q.w, q.h, 10, 44, 44, 44);
            text(font_small, "PAPER", q.x + 24, q.y + q.h / 2 - 14, 0, page_nopaper ? grey : white);
            rbox(q.x + q.w - 122, q.y + (q.h - 34) / 2, 34, 34, 8, 120, 120, 120); /* its colour */
            rbox(q.x + q.w - 120, q.y + (q.h - 30) / 2, 30, 30, 7, (int)(page_color >> 16) & 0xff, (int)(page_color >> 8) & 0xff, (int)page_color & 0xff);
            rbox(q.x + q.w - 52, q.y + (q.h - 30) / 2, 30, 30, 7, 235, 235, 235); /* the square at the right: filled = shown, empty = hidden */
            if (page_nopaper) rbox(q.x + q.w - 49, q.y + (q.h - 30) / 2 + 3, 24, 24, 5, 44, 44, 44);
        }
    }
    if (lay_n + 1 > LP_VIS) { /* how far the list is scrolled */
        int th = LP_VIS * LP_STEP - 8, bh = th * LP_VIS / (lay_n + 1), by = (th - bh) * lp_scroll / (lay_n + 1 - LP_VIS);
        box(LP_X + 22 + LP_LIST_W + 9, LP_Y + 24 + by, 5, bh, 110, 110, 110);
    }
    text(font_small, "ADD A LAYER", LP_RX, LP_Y + 22, 0, grey);
    for (int k = 0; k < LP_ADD + nset; k++) {
        SDL_Rect q = lp_brect(k);
        int can = k >= LP_ADD || (lay_n < MAX_LAYERS && (k != OT_INK || ink_count() < MAX_INK));
        if (lp_focus && k == lp_item) rbox(q.x - 4, q.y - 4, q.w + 8, q.h + 8, 12, 255, 170, 0);
        rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
        if (k < LP_ADD) snprintf(buf, sizeof(buf), "+ %s", obj_add_name[k]);
        else obj_setting(sel_id, k - LP_ADD, 0, buf, sizeof(buf));
        text(font_small, buf, q.x + (k < LP_ADD ? 9 : q.w < 200 ? 10 : 16), q.y + q.h / 2 - 14, 0, lp_clear && k == LP_ADD + (lp_clear > 1 ? lp_clear - 1 : 0) ? (SDL_Color){ 255, 120, 120, 255 } : can ? white : grey);
        if (IS_TEXT(lay_type[sel_id]) && (k == LP_ADD + 1 || k == LP_ADD + 2)) { /* what the fill / the outline is now */
            const Obj *o = &lay_obj[sel_id];
            uint32_t c = k == LP_ADD + 1 ? o->color : o->ocolor;
            int sw = q.h - 12, sx = q.x + q.w - sw - 8, sy = q.y + 6, ti = 0;
            float tp = k == LP_ADD + 1 ? o->tone : o->otone, td = k == LP_ADD + 1 ? o->tdens : o->otdens;
            for (int t = 1; t < TONES; t++)
                if (tones[t][0] == tp && tones[t][1] == td) ti = t;
            rbox(sx - 2, sy - 2, sw + 4, sw + 4, 6, 120, 120, 120);
            if (ti) {
                rbox(sx, sy, sw, sw, 4, 255, 255, 255);
                tone_swatch(ti, sx, sy, sw, c);
            } else rbox(sx, sy, sw, sw, 4, (int)(c >> 16) & 0xff, (int)(c >> 8) & 0xff, (int)c & 0xff);
        }
    }
    for (int i = 0; i < LP_ACTS; i++) { /* what else can be done with the chosen layer: name, delete, up, down, merge down */
        static const int pic[LP_ACTS] = { GL_PENCIL, GL_CROSS, GL_RAISE, GL_LOWER, GL_MERGE };
        SDL_Rect q = lp_arect(i);
        int z = lp_row_z(lpanel_sel), can = i == 0 || (i == 1 ? lay_n > 1 : i == 2 ? z < lay_n - 1 : i == 3 ? z > 0 : layer_can_merge(z));
        SDL_Color ink = !can ? (SDL_Color){ 95, 95, 95, 255 } : ((i == 1 && lpanel_del) || (i == 4 && lpanel_mrg)) ? (SDL_Color){ 255, 90, 90, 255 } : white;
        rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
        glyph(pic[i], q.x + q.w * 0.5f, q.y + q.h * 0.5f, 0.72f, ink);
    }
    if (!bar_w) /* the Brick's buttons do the same */
        guide("*A* work on it   *Y* name   *X* delete   *L1* show / hide   *L2* opacity   *R1 / R2* up / down   *B* close",
              LP_X + LP_W / 2, LP_Y + LP_H - 42, LP_W - 30, grey);
}

/* the width in mm of the chosen strip of tape, or of the strips laid next */
static float tape_width(void)
{
    const Obj *o = &lay_obj[lay_active];
    return (pan_sel >= 0 && pan_sel < o->nfr && !IS_FLOAT(o->fr[pan_sel].n)) ? o->fr[pan_sel].xy[4] : o->size;
}

/* arrow up / down on a panels layer: that width, one mm at a time */
static void tape_width_step(int dir)
{
    Obj *o = &lay_obj[lay_active];
    float w = clampf(floorf(tape_width() + 0.5f) + dir, 1, 60);
    if (w == tape_width()) return;
    ohist_push(lay_active);
    if (pan_sel >= 0 && pan_sel < o->nfr && !IS_FLOAT(o->fr[pan_sel].n)) o->fr[pan_sel].xy[4] = w;
    o->size = w;
    obj_save(lay_active);
}

static void obj_reset(void)
{
    pan_sel = -1;
    nohist = 0;
    og = -1;
}

/*
 * A sample of a halftone, n x n pixels at x, y, in the pen colour. The
 * samples are small pictures made once: white with the dots as transparency,
 * so they can be tinted with any colour.
 */
#define TONE_SW 56
static void tone_swatch(int t, int x, int y, int n, uint32_t color)
{
    static SDL_Texture *tx[TONES];
    if (!tx[t]) {
        static uint32_t px[TONE_SW * TONE_SW];
        static const float sz[TONE_KINDS] = { 14, 14, 14, 14, 9, 12, 6.5f, 6.5f, 9 };
        Seg g;
        memset(&g, 0, sizeof(g));
        seg_tone(&g, tones[t][0], tones[t][1], 0, 0);
        View v = { sz[g.tone_kind], 0, 0, 0, 1, 0 }; /* 14 pixels per mm: the dots are clearly visible; less for the large patterns */
        g.gy0 = -TONE_SW * 0.5f / v.zoom;
        g.gy1 = TONE_SW * 0.5f / v.zoom;
        int ocw = CW, och = CH;
        CW = CH = TONE_SW;
        for (int yy = 0; yy < TONE_SW; yy++)
            for (int xx = 0; xx < TONE_SW; xx++) {
                int a = t == 0 ? 255 : tone_cov(255, xx, yy, &g, v);
                px[yy * TONE_SW + xx] = ((uint32_t)a << 24) | 0xffffff;
            }
        CW = ocw;
        CH = och;
        tx[t] = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, TONE_SW, TONE_SW);
        if (!tx[t]) return;
        SDL_UpdateTexture(tx[t], NULL, px, TONE_SW * 4);
        SDL_SetTextureBlendMode(tx[t], SDL_BLENDMODE_BLEND);
    }
    SDL_Rect src = { 0, 0, n < TONE_SW ? n : TONE_SW, n < TONE_SW ? n : TONE_SW }, dst = { x, y, n, n };
    SDL_SetTextureColorMod(tx[t], (Uint8)(color >> 16), (Uint8)(color >> 8), (Uint8)color);
    SDL_RenderCopy(ren, tx[t], &src, &dst);
}

/* a blank icon with a number on it; the rendered number is kept until it changes */
static int num_y = 10; /* how far down they stand */
static void num_icon(int slot, int x, const char *label, int w)
{
    static SDL_Texture *num[5];
    static char shown_label[5][48];
    static int num_w[5], num_h[5];
    SDL_Rect q = { x, num_y, w, ICON_N };
    if (w == ICON_N) {
        SDL_RenderCopy(ren, icon_tex[2], NULL, &q);
    } else { /* a wide one: the two ends of the blank icon with its middle stretched between them */
        int e = ICON_N / 2 - 4;
        SDL_Rect sl = { 0, 0, e * PS, ICON_N * PS }, sm = { e * PS, 0, (ICON_N - 2 * e) * PS, ICON_N * PS }, sr = { (ICON_N - e) * PS, 0, e * PS, ICON_N * PS };
        SDL_Rect dl = { x, num_y, e, ICON_N }, dm = { x + e, num_y, w - 2 * e, ICON_N }, dr = { x + w - e, num_y, e, ICON_N };
        if (hud_k != 1) { dm.x -= 1; dm.w += 2; } /* drawn smaller, the three would not meet exactly: the middle reaches under the ends */
        SDL_RenderCopy(ren, icon_tex[2], &sm, &dm);
        SDL_RenderCopy(ren, icon_tex[2], &sl, &dl);
        SDL_RenderCopy(ren, icon_tex[2], &sr, &dr);
    }
    if (strcmp(shown_label[slot], label) != 0 && font_small) {
        SDL_Surface *sf = TTF_RenderUTF8_Blended(font_small, label, (SDL_Color){ 0, 0, 0, 255 });
        if (num[slot]) SDL_DestroyTexture(num[slot]);
        num[slot] = sf ? SDL_CreateTextureFromSurface(ren, sf) : NULL;
        if (sf) { num_w[slot] = sf->w / PS; num_h[slot] = sf->h / PS; SDL_FreeSurface(sf); }
        snprintf(shown_label[slot], sizeof(shown_label[slot]), "%s", label);
    }
    if (num[slot]) {
        SDL_Rect r = { q.x + (w - num_w[slot]) / 2, q.y + (ICON_N - num_h[slot]) / 2, num_w[slot], num_h[slot] };
        SDL_RenderCopy(ren, num[slot], NULL, &r);
    }
}

/* the battery: how full it is in percent (-1 = not known) and whether it is being charged; asked every few seconds */
static int batt_level = -1, batt_charging;
static void batt_poll(void)
{
    static Uint32 next;
    Uint32 now = SDL_GetTicks();
    if (next && !SDL_TICKS_PASSED(now, next)) return;
    next = now + 5000;
    int level = -1, charging = 0;
    const char *fake = getenv("MANGADRAW_BATT"); /* for trying it out on a computer: "level charging" */
    if (fake) sscanf(fake, "%d %d", &level, &charging);
    else {
#ifdef __ANDROID__
        SDL_PowerState ps = SDL_GetPowerInfo(NULL, &level);
        charging = ps == SDL_POWERSTATE_CHARGING || ps == SDL_POWERSTATE_CHARGED;
#else
        char st[32] = "";
        FILE *f = fopen("/sys/class/power_supply/axp2202-battery/capacity", "r");
        if (f) { if (fscanf(f, "%d", &level) != 1) level = -1; fclose(f); }
        f = fopen("/sys/class/power_supply/axp2202-battery/status", "r");
        if (f) { if (fscanf(f, "%31s", st) != 1) st[0] = 0; fclose(f); }
        charging = !strcmp(st, "Charging") || !strcmp(st, "Full");
#endif
    }
    if (level > 100) level = 100;
    if (level != batt_level || charging != batt_charging) need_present = 1;
    batt_level = level;
    batt_charging = charging;
}

/* which of the icons tells the tool in use */
static int hud_icon(void)
{
    return lay_type[lay_active] == OT_IMAGE && img_tool ? (img_tool == 1 ? 1 : 4) : (tool_select || lay_type[lay_active]) ? 5 : tool_lasso ? 4 : tool_erase ? (erase_whole == 2 ? 7 : erase_whole ? 6 : 1) : pen_fine ? 3 : 0;
}

/* the icon of the tool in use and its variant, with its top left corner at x0, y0 */
static void hud_tool(int x0, int y0)
{
    int icon = hud_icon();
    if ((icon == 0 || icon == 3) && brush_hold(pen_brush) >= 0 && icon_tex[2]) {
        /* the flat nib: a bar the way the nib is held, even for the fineliner, swelling for the pen with pressure.
           The rake: its five points, in the same way. */
        SDL_Rect q = { x0, y0, ICON_N, ICON_N };
        int cx = x0 + ICON_N / 2, cy = y0 + ICON_N / 2;
        int ux = brush_hold(pen_brush) == 2 ? 0 : 1, uy = brush_hold(pen_brush) == 0 ? 0 : -1;
        SDL_RenderCopy(ren, icon_tex[2], NULL, &q);
        if (brush_rake(pen_brush))
            for (int i = -2; i <= 2; i++) {
                int h = icon == 3 ? 2 : 1 + (i + 2) / 2;
                rbox(cx + ux * i * 7 - h, cy + uy * i * 7 - h, 2 * h + 1, 2 * h + 1, h, 0, 0, 0);
            }
        else
            for (int i = -13; i <= 13; i++) {
                int h = icon == 3 ? 3 : 1 + (i + 13) / 6; /* half its thickness */
                box(cx + ux * i - h, cy + uy * i - h, 2 * h + 1, 2 * h + 1, 0, 0, 0);
            }
    } else if (icon_tex[icon]) {
        SDL_Rect q = { x0, y0, ICON_N, ICON_N };
        SDL_RenderCopy(ren, icon_tex[icon], NULL, &q);
    }
    if (icon == 4 && fill_kind) { /* the lasso fills with a blend: a small strip that fades, or a dot that does */
        int bx = x0 + ICON_N - 22, by = y0 + ICON_N - 15;
        if (fill_kind == 1)
            for (int i = 0; i < 16; i++) box(bx + i, by, 1, 9, i * 15, i * 15, i * 15);
        else
            for (int k = 0; k < 5; k++) rbox(bx + 3 + k, by - 3 + k, 13 - 2 * k, 13 - 2 * k, 6 - k, 208 - k * 52, 208 - k * 52, 208 - k * 52);
    }
    if ((icon == 0 || icon == 3) && pen_smooth) { /* a corrected line: marked with a small wave made smooth */
        int bx = x0 + ICON_N - 21, by = y0 + ICON_N - 13;
        for (int i = 0; i < 14; i++) {
            int y = by + (int)lroundf(2.5f * sinf(i * 6.2831853f / 13.0f));
            box(bx + i, y, 2, 2, 0, 0, 0);
        }
    }
}

/* the pen's colour or tone as an icon */
static void hud_color(int x0, int y0)
{
    /* the pen colour: the blank icon with the colour inside */
    SDL_Rect q = { x0, y0, ICON_N, ICON_N };
    uint32_t col = color_shown(); /* of the marked end of a blend, while its handles show */
    SDL_RenderCopy(ren, icon_tex[2], NULL, &q);
    rbox(q.x + 8, q.y + 8, ICON_N - 16, ICON_N - 16, 6, 0, 0, 0);
    if (pen_tone == 0) {
        rbox(q.x + 10, q.y + 10, ICON_N - 20, ICON_N - 20, 5, (int)(col >> 16), (int)((col >> 8) & 0xff), (int)(col & 0xff));
    } else { /* a halftone: its dots in the pen colour */
        rbox(q.x + 10, q.y + 10, ICON_N - 20, ICON_N - 20, 5, 255, 255, 255);
        tone_swatch(pen_tone, q.x + 10, q.y + 10, ICON_N - 20, col);
    }
}

/* around a swatch of the panel: orange if it is what is chosen; and, on the Brick, a white line if the D-pad's cursor is on it */
/* the colour wheel: its disc with a mark at the colour, and the slider from black to the full colour */
static void wheel_draw(void)
{
    static SDL_Texture *wt;
    static float made_v = -1;
    SDL_Rect d = wheel_rect(0), sl = wheel_rect(1);
    wheel_sync();
    if (!wt) {
        wt = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, MIX_N, MIX_N);
        if (wt) SDL_SetTextureBlendMode(wt, SDL_BLENDMODE_BLEND);
        made_v = -1;
    }
    if (wt && made_v != wheel_v) { /* the disc as bright as the slider says */
        uint32_t *px = malloc((size_t)MIX_N * MIX_N * 4);
        if (px) {
            for (int y = 0; y < MIX_N; y++)
                for (int x = 0; x < MIX_N; x++) {
                    float dx = x + 0.5f - MIX_N * 0.5f, dy = y + 0.5f - MIX_N * 0.5f, r = sqrtf(dx * dx + dy * dy), a = WHEEL_R + 0.5f - r;
                    float h = atan2f(dy, dx) / 6.2831853f;
                    if (a <= 0) { px[y * MIX_N + x] = 0; continue; }
                    px[y * MIX_N + x] = ((uint32_t)((a > 1 ? 1 : a) * 255.0f) << 24) | hsv_rgb(h < 0 ? h + 1 : h, r >= WHEEL_R ? 1 : r / WHEEL_R, wheel_v);
                }
            SDL_UpdateTexture(wt, NULL, px, MIX_N * 4);
            free(px);
            made_v = wheel_v;
        }
    }
    uint32_t c = hsv_rgb(wheel_h, wheel_s, wheel_v);
    rbox(d.x - 2, d.y - 2, d.w + 4, d.h + 4, 8, 36, 36, 36);
    if (wt) SDL_RenderCopy(ren, wt, NULL, &d);
    {
        int mx = d.x + d.w / 2 + (int)lroundf(cosf(wheel_h * 6.2831853f) * wheel_s * WHEEL_R);
        int my = d.y + d.h / 2 + (int)lroundf(sinf(wheel_h * 6.2831853f) * wheel_s * WHEEL_R);
        rbox(mx - 11, my - 11, 22, 22, 11, 0, 0, 0);
        rbox(mx - 9, my - 9, 18, 18, 9, 255, 255, 255);
        rbox(mx - 6, my - 6, 12, 12, 6, (int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff));
    }
    rbox(sl.x - 2, sl.y + 6, sl.w + 4, sl.h - 12, 6, 70, 70, 70);
    for (int i = 0; i < 60; i++) {
        uint32_t g = hsv_rgb(wheel_h, wheel_s, (i + 0.5f) / 60.0f);
        box(sl.x + i * 5, sl.y + 8, 5, sl.h - 16, (int)(g >> 16), (int)((g >> 8) & 0xff), (int)(g & 0xff));
    }
    {
        int kx = sl.x + 8 + (int)lroundf(wheel_v * (sl.w - 16));
        rbox(kx - 9, sl.y - 1, 18, sl.h + 2, 7, 0, 0, 0);
        rbox(kx - 7, sl.y + 1, 14, sl.h - 2, 6, 255, 255, 255);
        rbox(kx - 4, sl.y + 4, 8, sl.h - 8, 4, (int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff));
    }
}

static void panel_ring(SDL_Rect q, int cursor, int chosen)
{
    if (cursor && !bar_w) {
        rbox(q.x - 7, q.y - 7, q.w + 14, q.h + 14, 15, 255, 255, 255);
        rbox(q.x - 5, q.y - 5, q.w + 10, q.h + 10, 13, 0, 0, 0);
    }
    if (chosen) rbox(q.x - 4, q.y - 4, q.w + 8, q.h + 8, 12, 255, 170, 0);
}

/*
 * A line drawn with a brush of one's own, as a picture: small (48 by 48) for the panel and the row of icons, or
 * wide (300 by 84) for the designer. The line is laid down the way the renderer does it, light at both ends and
 * pressed hard in the middle. A few pictures are kept; the one not asked for longest gives way.
 */
static SDL_Texture *own_tex(int b, int wide)
{
    static struct { int b, wide, ps; SDL_Texture *t; unsigned used; } c[12];
    static unsigned tick;
    int at = 0;
    tick++;
    for (int i = 0; i < 12; i++) {
        if (c[i].t && c[i].b == b && c[i].wide == wide && c[i].ps == PS) { c[i].used = tick; return c[i].t; }
        if (c[i].used < c[at].used) at = i;
    }
    const int w = (wide ? 300 : 48) * PS, h = (wide ? 84 : 48) * PS, n = wide ? 72 : 28;
    const float z = (wide ? 5.0f : 2.4f) * PS; /* pixels to a mm */
    if (c[at].t) SDL_DestroyTexture(c[at].t);
    c[at].t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
    uint8_t *cov = calloc((size_t)w * h, 1);
    uint32_t *pix = malloc((size_t)w * h * 4);
    Pt *pts = malloc((size_t)n * sizeof(Pt));
    if (!c[at].t || !cov || !pix || !pts) { free(cov); free(pix); free(pts); if (c[at].t) SDL_DestroyTexture(c[at].t); c[at].t = NULL; return NULL; }
    SDL_SetTextureBlendMode(c[at].t, SDL_BLENDMODE_BLEND);
    c[at].b = b; c[at].wide = wide; c[at].ps = PS; c[at].used = tick;
    Stroke st;
    stroke_init(&st);
    st.brush = b;
    st.width = wide ? 5.0f : 6.0f;
    st.pts = pts;
    st.n = n;
    for (int i = 0; i < n; i++) {
        float t = (float)i / (n - 1);
        pts[i].x = wide ? 6 + 48 * t : 4.5f + 11 * t;
        pts[i].y = wide ? 8.4f - 3.6f * sinf(t * 6.2831853f) : 10 + 4.5f * sinf(t * 6.2831853f) * (1 - 0.3f * t) - 3 * (t - 0.5f);
        pts[i].p = 0.06f + 0.94f * powf(sinf(t * 3.14159265f), 1.3f);
    }
    View orv = rv;
    float omin = min_radius_px;
    rv = (View){ z, CW * 0.5f / z, CH * 0.5f / z, 0, 1, 0 }; /* so that the place 0, 0 of the line is the picture's corner */
    min_radius_px = 0;
    cov_w_tl = w;
    for (int k = 0; k < n; k++) {
        Pt a = pts[k ? k - 1 : 0];
        Piece pc[PIECES_MAX];
        Seg g;
        seg_make(&g, a, pts[k], &st);
        int np = brush_pieces(&st, a, pts[k], k, pc);
        for (int i = 0; i < np; i++) {
            piece_seg(&g, &pc[i]);
            int x0 = g.x0 > 0 ? g.x0 : 0, y0 = g.y0 > 0 ? g.y0 : 0, x1 = g.x1 < w ? g.x1 : w, y1 = g.y1 < h ? g.y1 : h;
            if (x0 >= x1 || y0 >= y1) continue;
            if (pc[i].quad) {
                if (g.pencil) poly_part_tl = (int)((g.pa + g.pb) * 128.0f + 0.5f);
                poly_cov(cov, 0, pc[i].q, 4, x0, y0, x1, y1);
                poly_part_tl = 0;
            } else seg_cov(cov, 0, &g, 0, 0, w, h);
        }
    }
    cov_w_tl = 0;
    rv = orv;
    min_radius_px = omin;
    tp_n = 0; /* (the line's points are given back) */
    tp_pts = NULL;
    for (size_t i = 0; i < (size_t)w * h; i++) pix[i] = (uint32_t)cov[i] << 24; /* black, as much as is covered */
    SDL_UpdateTexture(c[at].t, NULL, pix, w * 4);
    free(cov); free(pix); free(pts);
    return c[at].t;
}

/* what a brush leaves, black on paper, around cx, cy: in the panel and in the row of icons */
static void brush_picture(int b, int cx, int cy)
{
    if (brush_own(b)) {
        SDL_Texture *t = own_tex(b, 0);
        SDL_Rect q = { cx - 24, cy - 24, 48, 48 };
        if (t) SDL_RenderCopy(ren, t, NULL, &q);
        return;
    }
    if (b == BR_ROUND) rbox(cx - 16, cy - 16, 33, 33, 16, 0, 0, 0);
    if (b == BR_PENCIL) /* a line that grows darker along its way */
        for (int i = -17; i <= 17; i++) { int c = 215 - (i + 17) * 6; box(cx + i - 3, cy - i - 3, 7, 7, c, c, c); }
    if (b == BR_BLUR) /* a soft spot */
        for (int i = 0; i < 8; i++) { int r = 21 - i * 2, c = 225 - i * 24; rbox(cx - r, cy - r, 2 * r + 1, 2 * r + 1, r, c, c, c); }
    if (b == BR_SMEAR) { /* a spot dragged out into a tail */
        for (int i = 0; i <= 26; i++) { int r = 3 + i * 8 / 26, c = 200 - i * 200 / 26; rbox(cx - 17 + i - r, cy + 15 - i - r, 2 * r + 1, 2 * r + 1, r, c, c, c); }
    }
    if (b == BR_UPRIGHT) box(cx - 3, cy - 21, 7, 43, 0, 0, 0);
    if (b == BR_LEVEL) box(cx - 21, cy - 3, 43, 7, 0, 0, 0);
    if (b == BR_SLANT)
        for (int i = -15; i <= 15; i++) box(cx + i - 3, cy - i - 3, 7, 7, 0, 0, 0);
    if (b == BR_DOTS) {
        static const signed char d[9][3] = { { -14, -10, 5 }, { 2, -16, 3 }, { 14, -6, 4 }, { -4, -2, 6 }, { 10, 8, 5 },
                                             { -16, 8, 3 }, { -6, 14, 4 }, { 18, 18, 3 }, { 4, 18, 2 } };
        for (int i = 0; i < 9; i++) rbox(cx + d[i][0] - d[i][2], cy + d[i][1] - d[i][2], 2 * d[i][2] + 1, 2 * d[i][2] + 1, d[i][2], 0, 0, 0);
    }
    if (brush_rake(b)) {
        int ux = brush_hold(b) == 2 ? 0 : 1, uy = brush_hold(b) == 0 ? 0 : -1;
        for (int i = -2; i <= 2; i++) rbox(cx + ux * i * 8 - 3, cy + uy * i * 8 - 3, 7, 7, 3, 0, 0, 0);
    }
}

/* the second colour as an icon, half as high as the others; none: paper with a red line across */
static void sec_icon(int x, int y, int w, int h)
{
    rbox(x, y, w, h, 9, 0, 0, 0);
    rbox(x + 2, y + 2, w - 4, h - 4, 7, 255, 255, 255);
    rbox(x + 5, y + 5, w - 10, h - 10, 4, 0, 0, 0);
    if (sec_none) {
        rbox(x + 7, y + 7, w - 14, h - 14, 3, 255, 255, 255);
        SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
        for (int o = 0; o < 2; o++) SDL_RenderDrawLine(ren, x + 8, y + h - 9 + o, x + w - 9, y + 7 + o);
    } else rbox(x + 7, y + 7, w - 14, h - 14, 3, (int)(sec_color >> 16), (int)((sec_color >> 8) & 0xff), (int)(sec_color & 0xff));
}

/* the row of icons at the top of the drawing: tool, pen size, opacity, colour and layer */
static void hud_draw(void)
{
    char lname[48]; /* the layer being drawn on, by name; its icon is as wide as the name needs */
    layer_label(lay_active, lname, sizeof(lname));
    int lw = text_w(font_small, lname) + 28;
    if (lw < ICON_N) lw = ICON_N;
    int ix0 = (int)(W / hud_k) / 2 - (5 * ICON_N + lw + 40) / 2;
    memset(hud_rect, 0, sizeof(hud_rect));
    hud_rect[HUD_TOOL] = (SDL_Rect){ ix0, hud_top, ICON_N, ICON_N };
    hud_tool(ix0, hud_top);
    if (icon_tex[2]) { /* the brush the pen has, as the colour menu shows it */
        SDL_Rect q = { ix0 + ICON_N + 8, hud_top, ICON_N, ICON_N };
        hud_rect[HUD_BRUSH] = q;
        SDL_RenderCopy(ren, icon_tex[2], NULL, &q);
        brush_picture(pen_brush, q.x + ICON_N / 2, q.y + ICON_N / 2);
    }
    ix0 += ICON_N + 8;
    if (icon_tex[2]) { /* the pen size in mm and the opacity in percent, as numbers */
        char label[16];
        if (lay_type[lay_active] == OT_PANELS) snprintf(label, sizeof(label), "%g", tape_width()); /* the tape, in mm */
        else snprintf(label, sizeof(label), "%g", pen_sizes[lay_type[lay_active] == OT_IMAGE && img_tool == 1 ? img_size_i : (tool_erase && !lay_type[lay_active]) ? erase_size_i : pen_size_i]);
        num_icon(0, ix0 + ICON_N + 8, label, ICON_N);
        snprintf(label, sizeof(label), "%d", opacity_shown());
        num_icon(1, ix0 + 2 * (ICON_N + 8), label, ICON_N);
        hud_rect[HUD_SIZE] = (SDL_Rect){ ix0 + ICON_N + 8, hud_top, ICON_N, ICON_N };
        hud_rect[HUD_OPACITY] = (SDL_Rect){ ix0 + 2 * (ICON_N + 8), hud_top, ICON_N, ICON_N };
        hud_rect[HUD_COLOR] = (SDL_Rect){ ix0 + 3 * (ICON_N + 8), hud_top, ICON_N, ICON_N };
        hud_rect[HUD_LAYER] = (SDL_Rect){ ix0 + 4 * (ICON_N + 8), hud_top, lw, ICON_N };
        if (pick_armed == 1) rbox(hud_rect[HUD_COLOR].x - 4, hud_top - 4, ICON_N + 8, ICON_N + 8, 12, 255, 170, 0); /* waiting for a colour: ringed in orange */
        hud_color(ix0 + 3 * (ICON_N + 8), hud_top);
        sec_hud = (SDL_Rect){ ix0 + 3 * (ICON_N + 8), hud_top + ICON_N + 4, lay_type[lay_active] ? 0 : ICON_N, ICON_N / 2 };
        if (sec_hud.w && pick_armed == 2) rbox(sec_hud.x - 4, sec_hud.y - 4, sec_hud.w + 8, sec_hud.h + 8, 12, 255, 170, 0);
        if (sec_hud.w) sec_icon(sec_hud.x, sec_hud.y, sec_hud.w, sec_hud.h); /* under the colour: the second colour */
        /* the layer being drawn on; struck through in red while it is hidden */
        num_icon(2, ix0 + 4 * (ICON_N + 8), lname, lw);
        if (!lay_vis[lay_active]) {
            int lx = ix0 + 4 * (ICON_N + 8);
            SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
            for (int k = -1; k <= 1; k++) SDL_RenderDrawLine(ren, lx + 10, hud_top + ICON_N - 12 + k, lx + lw - 10, hud_top + 12 + k);
        }
    }
}

static void draw_frame(float dt)
{
    batt_poll();
    if (sticks_update(dt)) need_present = 1;
    pen_poll();
    line_follow();
    line_hold_check(); /* a pen that rests sends nothing: the wait is watched here */
    grad_hold_check();
    if (sel_dirty) { /* the box moved: move the ink with it (once per frame) and have the picture made afresh */
        sel_apply_points();
        sel_dirty = 0;
        rerender_pending = 1;
    }

    /* keep a sharp picture coming whenever the view is ahead of the canvas */
    if (job_active && job_poll()) need_present = 1;
    if (!job_active && (rerender_pending || zoom * PS != shown.zoom || view_cx != shown.cx || view_cy != shown.cy || view_rot != shown.rot)) {
        if (nworkers > 0) job_start();
        else { redraw_all(); rerender_pending = 0; }
    }
    if (zoom * PS != shown.zoom || view_cx != shown.cx || view_cy != shown.cy || view_rot != shown.rot) need_present = 1;
    /* the pen rests after a softening or dragging line: what that line does is worked out now, one line a frame, so the next picture need not wait for it */
    if (patch_idle && !job_active && !cur && mode == MODE_DRAW && SDL_GetTicks() - patch_idle_t > 250) {
        int left = patches_update(nstrokes, 1);
        if (!left || left >= patch_idle_left) patch_idle = 0; /* all done (or one cannot be made: then it is not tried over and over) */
        patch_idle_left = left;
    }

    if (dirty_x1 > dirty_x0 && dirty_y1 > dirty_y0) {
        SDL_Rect r = { dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0 };
        SDL_UpdateTexture(tex, &r, canvas + (size_t)r.y * CW + r.x, CW * 4);
        need_present = 1;
    }
    dirty_reset(); /* only after the upload, so a full redraw is never skipped */
    if (pen.in_range != shown_range || pen.sx != shown_sx || pen.sy != shown_sy) need_present = 1;

    if (startup_frames > 0) { startup_frames--; need_present = 1; }

    if (!need_present) { SDL_Delay(4); return; }

    if (zoom * PS == shown.zoom && view_cx == shown.cx && view_cy == shown.cy && view_rot == shown.rot) {
        SDL_Rect src = { margin * PS, margin * PS, W * PS, H * PS }; /* the middle of the canvas is the screen */
        SDL_RenderCopy(ren, tex, &src, NULL);
    } else {
        /* the view has moved on: show the existing picture shifted and
           scaled to where it belongs now, over a blank desk and page */
        SDL_SetRenderDrawColor(ren, 0x4a, 0x4a, 0x4a, 255);
        SDL_RenderClear(ren);
        if (view_rot != 0) { /* the page, turned */
            static const float pc[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
            static const int tri[6] = { 0, 1, 2, 0, 2, 3 };
            SDL_Vertex pv[4];
            for (int i = 0; i < 4; i++) {
                float x = pc[i][0] * PAGE_W_MM, y = pc[i][1] * PAGE_H_MM;
                pv[i] = (SDL_Vertex){ { ps_x(x, y), ps_y(x, y) }, { 255, 255, 255, 255 }, { 0, 0 } };
            }
            SDL_RenderGeometry(ren, NULL, pv, 4, tri, 6);
        } else {
            SDL_FRect pr = { ps_x(0, 0), ps_y(0, 0), PAGE_W_MM * zoom, PAGE_H_MM * zoom };
            SDL_SetRenderDrawColor(ren, 255, 255, 255, 255);
            SDL_RenderFillRectF(ren, &pr);
        }
        float k = zoom / shown.zoom; /* the canvas is in the screen's own pixels, the screen is counted in units */
        SDL_FRect dst = {
            (shown.cx - CW * 0.5f / shown.zoom - view_cx) * zoom + W * 0.5f,
            (shown.cy - CH * 0.5f / shown.zoom - view_cy) * zoom + H * 0.5f,
            CW * k, CH * k
        };
        if (view_rot != 0 || shown.rot != 0) { /* turned since: the picture is laid down turned about the place it was made for */
            dst.x = ps_x(shown.cx, shown.cy) - CW * k * 0.5f;
            dst.y = ps_y(shown.cx, shown.cy) - CH * k * 0.5f;
            SDL_RenderCopyExF(ren, tex, NULL, &dst, (view_rot - shown.rot) * 57.29578f, NULL, SDL_FLIP_NONE);
        } else SDL_RenderCopyF(ren, tex, NULL, &dst);
    }
    static int panel_was;
    if (panel_open != panel_was) { panel_was = panel_open; need_present = 1; if (!panel_open) mix_save(); }
    if (panel_open) menu_in();
    if (panel_open) {
        SDL_Rect f = panel_first(), l = panel_last();
        rbox(f.x - PANEL_PAD, f.y - PANEL_PAD, l.x + l.w - f.x + 2 * PANEL_PAD + (side_on() ? 34 + MIX_N : 0), l.y + l.h - f.y + 2 * PANEL_PAD, 18, 0, 0, 0);
        for (int j = 0; j < CUSTOM_N; j++) { /* the colours of one's own; a place not filled yet is an empty frame */
            SDL_Rect q = custom_rect(j);
            uint32_t c = custom_col[j];
            panel_ring(q, 0, j < custom_n && c == panel_color());
            rbox(q.x - 1, q.y - 1, q.w + 2, q.h + 2, 10, 70, 70, 70);
            if (j < custom_n) rbox(q.x, q.y, q.w, q.h, 9, (int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff));
            else rbox(q.x + 2, q.y + 2, q.w - 4, q.h - 4, 8, 0, 0, 0);
        }
        if (panel_sec == 1) { /* the second colour: "none" above the colours, and what the panel is for */
            SDL_Rect q = swatch_rect(PANEL_OWN);
            panel_ring(q, 0, sec_none);
            rbox(q.x, q.y, q.w, q.h, 9, 255, 255, 255);
            SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
            for (int o = 0; o < 3; o++) SDL_RenderDrawLine(ren, q.x + 6, q.y + q.h - 8 + o, q.x + q.w - 8, q.y + 5 + o);
            text(font_small, "SECOND COLOUR", q.x + q.w + 18, q.y + q.h / 2 - 14, 0, (SDL_Color){ 235, 235, 235, 255 });
        }
        if (!panel_obj && !panel_sec) { /* the button that shows the mixer, and the mixer */
            const SDL_Color white = { 235, 235, 235, 255 }, black = { 0, 0, 0, 255 };
            static const char *tl[3] = { "PAINT", "SMEAR", "PICK" };
            SDL_Rect q = mixer_rect(0);
            if (mixer_on) rbox(q.x, q.y, q.w, q.h, 9, 255, 140, 0); else rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
            text(font_small, "MIX", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, mixer_on ? black : white);
            if (mixer_on) {
                static SDL_Texture *mt;
                uint32_t c = pen_color;
                if (!mt) { mt = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, MIX_N, MIX_N); mix_fresh = 1; }
                if (mt && mix_fresh) { SDL_UpdateTexture(mt, NULL, mix_px, MIX_N * 4); mix_fresh = 0; }
                q = mixer_rect(1);
                if (wheel_on) wheel_draw();
                else {
                    rbox(q.x - 2, q.y - 2, q.w + 4, q.h + 4, 4, 70, 70, 70);
                    if (mt) SDL_RenderCopy(ren, mt, NULL, &q);
                }
                for (int k = 2; k <= 4 && !wheel_on; k++) {
                    q = mixer_rect(k);
                    if (mix_tool == k - 2) rbox(q.x, q.y, q.w, q.h, 9, 255, 140, 0); else rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
                    text(font_small, tl[k - 2], q.x + q.w / 2, q.y + q.h / 2 - 14, 1, mix_tool == k - 2 ? black : white);
                }
                q = mixer_rect(5); /* the pen's colour as it is now */
                rbox(q.x - 1, q.y - 1, q.w + 2, q.h + 2, 10, 70, 70, 70);
                rbox(q.x, q.y, q.w, q.h, 9, (int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff));
                q = mixer_rect(6);
                rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
                text(font_small, "+ TO SWATCHES", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, white);
                q = mixer_rect(7);
                rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
                text(font_small, "WIPE", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, wheel_on ? (SDL_Color){ 95, 95, 95, 255 } : white); /* (the pad is not shown: nothing to wipe) */
                q = mixer_rect(9);
                if (wheel_on) rbox(q.x, q.y, q.w, q.h, 9, 255, 140, 0); else rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
                text(font_small, "WHEEL", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, wheel_on ? black : white);
                q = mixer_rect(8);
                rbox(q.x - 1, q.y - 1, q.w + 2, q.h + 2, 10, 70, 70, 70);
                rbox(q.x, q.y, q.w, q.h, 9, (int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff));
            }
        }
        if (panel_sec == 2) { /* the paper: what the panel is for, and the wheel beside the colours */
            const SDL_Color white = { 235, 235, 235, 255 }, grey = { 150, 150, 150, 255 };
            uint32_t c = page_color;
            SDL_Rect q, t = custom_rect(0);
            if (!bar_w) guide("*B* done", t.x + 50, t.y + t.h + 12, 4000, grey);
            wheel_draw();
            q = mixer_rect(5);
            rbox(q.x - 1, q.y - 1, q.w + 2, q.h + 2, 10, 70, 70, 70);
            rbox(q.x, q.y, q.w, q.h, 9, (int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff));
            q = mixer_rect(6);
            rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
            text(font_small, "+ TO SWATCHES", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, white);
        }
        if (panel_obj) { /* what is being set, and how to get back */
            int pw = l.x + l.w - f.x + 2 * PANEL_PAD;
            rbox(f.x - PANEL_PAD, f.y - PANEL_PAD - 58, pw, 48, 14, 0, 0, 0);
            guide(bar_w ? (panel_part == 1 ? "FILL OF THE LETTERS: colour and tone" : "OUTLINE OF THE LETTERS: colour and tone")
                                   : panel_part == 1 ? "FILL OF THE LETTERS: colour and tone      *B* done" : "OUTLINE OF THE LETTERS: colour and tone      *B* done",
                 f.x - PANEL_PAD + pw / 2, f.y - PANEL_PAD - 48, 4000, (SDL_Color){ 235, 235, 235, 255 });
        }
        for (int j = 0; j < PANEL_BRUSHES && !panel_obj && !panel_sec; j++) { /* the brushes: what each leaves, black on paper */
            SDL_Rect q = swatch_rect(PANEL_BRUSH + j);
            int cx = q.x + q.w / 2, cy = q.y + q.h / 2, b = panel_brush_id(j);
            panel_ring(q, PANEL_BRUSH + j == panel_sel, b == pen_brush);
            rbox(q.x, q.y, q.w, q.h, 9, 255, 255, 255);
            brush_picture(b, cx, cy);
        }
        if (!panel_obj && !panel_sec) { /* the brushes of one's own (an empty place: a frame with a plus), the button that shows the designer, and the designer */
            const SDL_Color white = { 235, 235, 235, 255 }, black = { 0, 0, 0, 255 }, faint = { 110, 110, 110, 255 };
            for (int j = 0; j < OWN_N; j++) {
                SDL_Rect q = swatch_rect(PANEL_OWN + j);
                int b = own_brush[j];
                panel_ring(q, PANEL_OWN + j == panel_sel, b && b == pen_brush && (!bd_on || j == bd_slot));
                if (b) {
                    rbox(q.x, q.y, q.w, q.h, 9, 255, 255, 255);
                    brush_picture(b, q.x + q.w / 2, q.y + q.h / 2);
                } else {
                    rbox(q.x - 1, q.y - 1, q.w + 2, q.h + 2, 10, 70, 70, 70);
                    rbox(q.x + 2, q.y + 2, q.w - 4, q.h - 4, 8, 0, 0, 0);
                    box(q.x + q.w / 2 - 9, q.y + q.h / 2 - 1, 19, 3, 110, 110, 110);
                    box(q.x + q.w / 2 - 1, q.y + q.h / 2 - 9, 3, 19, 110, 110, 110);
                }
            }
            SDL_Rect q = bd_rect(-1);
            if (bd_on) rbox(q.x, q.y, q.w, q.h, 9, 255, 140, 0); else rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
            text(font_small, "EDIT", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, bd_on ? black : white);
            if (bd_on) {
                static const char *name[BD_ROWS] = { "Tip", "Angle", "Points", "Point size", "Scatter", "Stray", "Thinnest", "Opacity by pressure", "Swell at start", "Thin out at end" };
                int j = bd_cur();
                q = bd_rect(0);
                rbox(q.x - 1, q.y - 1, q.w + 2, q.h + 2, 10, 70, 70, 70);
                if (j >= 0) {
                    SDL_Texture *t = own_tex(own_brush[j], 1);
                    rbox(q.x, q.y, q.w, q.h, 9, 255, 255, 255);
                    if (t) SDL_RenderCopy(ren, t, NULL, &q);
                } else {
                    rbox(q.x, q.y, q.w, q.h, 9, 0, 0, 0);
                    if (!bar_w) {
                        text(font_small, "Tap one of your brushes,", q.x + q.w / 2, q.y + 12, 1, white);
                        text(font_small, "or an empty place", q.x + q.w / 2, q.y + 42, 1, white);
                    }
                }
                for (int k = 1; k <= BD_ROWS && j >= 0; k++) {
                    char v[24];
                    int live = bd_live(own_brush[j], k - 1);
                    q = bd_rect(k);
                    rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
                    bd_value(own_brush[j], k - 1, v, sizeof(v));
                    text(font_small, name[k - 1], q.x + 12, q.y + q.h / 2 - 14, 0, live ? white : faint);
                    text(font_small, v, q.x + q.w - 12, q.y + q.h / 2 - 14, 2, live ? (SDL_Color){ 255, 170, 0, 255 } : faint);
                }
                if (j >= 0) {
                    q = bd_rect(BD_ROWS + 1);
                    if (bd_del) rbox(q.x, q.y, q.w, q.h, 9, 200, 40, 40); else rbox(q.x, q.y, q.w, q.h, 9, 44, 44, 44);
                    text(font_small, bd_del ? "TAP AGAIN TO THROW AWAY" : "THROW THIS BRUSH AWAY", q.x + q.w / 2, q.y + q.h / 2 - 14, 1, white);
                }
            }
        }
        for (int t = 0; t < TONES && !panel_sec; t++) { /* the tones, shown in the pen colour on paper */
            SDL_Rect q = swatch_rect(PAL_N + t);
            panel_ring(q, PAL_N + t == panel_sel, t == panel_tone());
            rbox(q.x, q.y, q.w, q.h, 9, 255, 255, 255);
            tone_swatch(t, q.x + 4, q.y + 4, q.w - 8, panel_color());
        }
        for (int i = 0; i < PAL_ROWS * PAL_COLS; i++) {
            SDL_Rect q = swatch_rect(i);
            uint32_t c = palette[i];
            panel_ring(q, i == panel_sel, c == panel_color());
            rbox(q.x - 1, q.y - 1, q.w + 2, q.h + 2, 10, 70, 70, 70); /* a rim so that black shows on black */
            rbox(q.x, q.y, q.w, q.h, 9, (int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff));
        }
    }
    if (panel_open) menu_out();
    if (!panel_open && !lpanel_open && !overview) { /* a blend: the line between its two ends, and their handles */
        const Stroke *gs = grad_stroke();
        if (gs) {
            int ax = (int)lroundf(ps_x(gs->gx0, gs->gy0)), ay = (int)lroundf(ps_y(gs->gx0, gs->gy0));
            int bx = (int)lroundf(ps_x(gs->gx1, gs->gy1)), by = (int)lroundf(ps_y(gs->gx1, gs->gy1));
            SDL_SetRenderDrawColor(ren, 40, 120, 255, 255);
            for (int o = 0; o < 2; o++) SDL_RenderDrawLine(ren, ax + o, ay + o, bx + o, by + o);
            if (gs->grad == 2) { /* from a centre: the ring it reaches */
                float rr = sqrtf((float)((bx - ax) * (bx - ax) + (by - ay) * (by - ay)));
                SDL_Point ring[65];
                for (int o = 0; o < 2; o++) {
                    for (int i = 0; i <= 64; i++) {
                        float a = i * (6.2831853f / 64);
                        ring[i].x = ax + (int)lroundf(cosf(a) * (rr + o));
                        ring[i].y = ay + (int)lroundf(sinf(a) * (rr + o));
                    }
                    SDL_RenderDrawLines(ren, ring, 65);
                }
            }
            /* round where it starts, square where it ends; the marked one in orange */
            handle_at(ax, ay, 33, 21, 1, grad_sel == 0 ? 255 : 40, grad_sel == 0 ? 140 : 120, grad_sel == 0 ? 0 : 255);
            handle_at(bx, by, 33, 21, 0, grad_sel == 1 ? 255 : 40, grad_sel == 1 ? 140 : 120, grad_sel == 1 ? 0 : 255);
        }
    }
    if (lasso_n > 0) {
        /* the outline so far, a ring around its starting point (bring the pen back there to fill), and,
           while the pen hovers, the straight line that putting it down would add */
        static SDL_Point *lp;
        static int lpcap;
        if (lasso_n + 1 > lpcap) { lpcap = (lasso_n + 1) * 2; lp = realloc(lp, (size_t)lpcap * sizeof(SDL_Point)); }
        if (lp) {
            int np = lasso_n;
            for (int i = 0; i < lasso_n; i++) {
                lp[i].x = (int)lroundf(ps_x(lasso_pts[i].x, lasso_pts[i].y));
                lp[i].y = (int)lroundf(ps_y(lasso_pts[i].x, lasso_pts[i].y));
            }
            if (pen.in_range && !lasso_down) { lp[np].x = (int)lroundf(pen.sx); lp[np].y = (int)lroundf(pen.sy); np++; }
            SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
            if (np > 1) SDL_RenderDrawLines(ren, lp, np);
            SDL_Point ring[33];
            for (int i = 0; i <= 32; i++) {
                float a = i * (6.2831853f / 32);
                ring[i].x = lp[0].x + (int)lroundf(cosf(a) * LASSO_SNAP_PX);
                ring[i].y = lp[0].y + (int)lroundf(sinf(a) * LASSO_SNAP_PX);
            }
            SDL_RenderDrawLines(ren, ring, 33);
            SDL_Rect dot = { lp[0].x - 3, lp[0].y - 3, 7, 7 };
            SDL_RenderFillRect(ren, &dot);
        }
    }
    if (!panel_open && !lpanel_open) obj_overlay();
    if (sel_active) { /* the box, its handles, and what the buttons do */
        float c[4][2], knob[2];
        sel_screen(c, knob);
        SDL_SetRenderDrawColor(ren, 40, 120, 255, 255);
        for (int i = 0; i < 4; i++) {
            int j = (i + 1) % 4;
            for (int o = 0; o < 2; o++)
                SDL_RenderDrawLine(ren, (int)c[i][0] + o, (int)c[i][1] + o, (int)c[j][0] + o, (int)c[j][1] + o);
        }
        if (sel_distort == 2) { /* the mesh: its lines as they bend, and a dot where they cross */
            sel_map_setup();
            for (int l = 0; l < 8; l++) {
                SDL_Point ln[13];
                for (int t = 0; t <= 12; t++) {
                    float px, py, a = (l % 4) / 3.0f, b = t / 12.0f;
                    sel_map(l < 4 ? b : a, l < 4 ? a : b, &px, &py);
                    ln[t].x = (int)lroundf(ps_x(px, py)); ln[t].y = (int)lroundf(ps_y(px, py));
                }
                SDL_RenderDrawLines(ren, ln, 13);
            }
            hs_in();
            for (int i = 0; i < 16; i++) {
                float px, py;
                sel_map((i % 4) / 3.0f, (i / 4) / 3.0f, &px, &py);
                int x = (int)(ps_x(px, py) / hk), y = (int)(ps_y(px, py) / hk);
                rbox(x - 8, y - 8, 17, 17, 8, 255, 255, 255);
                rbox(x - 5, y - 5, 11, 11, 5, 40, 120, 255);
            }
            hs_out();
        }
        hs_in();
        for (int i = 0; i < 4 && sel_distort != 2; i++) {
            SDL_Rect q = { (int)(c[i][0] / hk) - 7, (int)(c[i][1] / hk) - 7, 15, 15 };
            box(q.x, q.y, q.w, q.h, 255, 255, 255);
            box(q.x + 2, q.y + 2, q.w - 4, q.h - 4, 40, 120, 255);
        }
        hs_out();
        if (!sel_distort) {
            hs_in();
            for (int i = 0; i < 4; i++) {
                int ex = (int)((c[i][0] + c[(i + 1) % 4][0]) * 0.5f / hk), ey = (int)((c[i][1] + c[(i + 1) % 4][1]) * 0.5f / hk);
                box(ex - 5, ey - 5, 11, 11, 255, 255, 255);
                box(ex - 3, ey - 3, 7, 7, 40, 120, 255);
            }
            hs_out();
            SDL_SetRenderDrawColor(ren, 40, 120, 255, 255);
            SDL_RenderDrawLine(ren, (int)((c[0][0] + c[1][0]) * 0.5f), (int)((c[0][1] + c[1][1]) * 0.5f), (int)knob[0], (int)knob[1]);
            hs_in();
            rbox((int)(knob[0] / hk) - 9, (int)(knob[1] / hk) - 9, 19, 19, 9, 255, 255, 255);
            rbox((int)(knob[0] / hk) - 6, (int)(knob[1] / hk) - 6, 13, 13, 6, 40, 120, 255);
            hs_out();
        }
        {   /* the buttons along the bottom, for the pen */
            static const char *way[3] = { "SCALE", "DISTORT", "MESH" }, *lab[SEL_BUTTONS] = { "", "FLIP H", "FLIP V", "APPLY", "CANCEL" };
            hint_in(660);
            for (int k = 0; k < SEL_BUTTONS; k++) {
                SDL_Rect q = { W / 2 - 330 + k * 133, H - 58, 128, 44 };
                rbox(q.x, q.y, q.w, q.h, 10, 0, 0, 0);
                text(font_small, k ? lab[k] : way[sel_distort], q.x + q.w / 2, q.y + q.h / 2 - 14, 1, (SDL_Color){ 235, 235, 235, 255 });
            }
            hint_out();
        }
    }
    static int lpanel_was;
    if (lpanel_open != lpanel_was) { lpanel_was = lpanel_open; need_present = 1; }
    if (lpanel_open) { menu_in(); lpanel_draw(); menu_out(); }
    if (line_mode >= 2 && cur) { /* the curve being bent: a dot at its middle, which the pen moves; a shape: at the middle it grows from */
        float qx = line_mode == 3 ? shape_cx : line_mx, qy = line_mode == 3 ? shape_cy : line_my;
        int mx = (int)(ps_x(qx, qy) / hk), my = (int)(ps_y(qx, qy) / hk);
        hs_in();
        rbox(mx - 8, my - 8, 17, 17, 8, 255, 255, 255);
        rbox(mx - 6, my - 6, 13, 13, 6, 255, 140, 0);
        hs_out();
    }
    if (pen.in_range) {
        /* cursor: a circle the size of the brush at full pressure, plus
           four cross lines from the circle's edge to the screen borders,
           so the spot being drawn on stays uncovered */
        float cx = pen.sx * PS, cy = pen.sy * PS; /* in the screen's own pixels, so that the lines are one of them wide */
        float r = (lay_type[lay_active] == OT_IMAGE && img_tool == 1 ? 0.5f * pen_sizes[img_size_i] * zoom : (tool_lasso || tool_select || ERASE_LASSO || lay_type[lay_active]) ? 4.0f : tool_erase ? ERASE_R_MM * zoom : 0.5f * pen_sizes[pen_size_i] * zoom) * PS;
        int sw = W * PS, sh = H * PS;
        if (PS > 1) view_scale(1.0f / PS);
        SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
        int seg = (int)(r * 0.8f) + 12;
        if (seg > 96) seg = 96;
        SDL_Point ring[97];
        for (int i = 0; i <= seg; i++) {
            float a = i * (6.2831853f / seg);
            ring[i].x = (int)lroundf(cx + cosf(a) * r);
            ring[i].y = (int)lroundf(cy + sinf(a) * r);
        }
        SDL_RenderDrawLines(ren, ring, seg + 1);
        int ix = (int)lroundf(cx), iy = (int)lroundf(cy);
        int in = (int)lroundf(r) + 2;
        /* the lines run from the circle's edge all the way to the screen borders */
        if (ix - in > 0) SDL_RenderDrawLine(ren, 0, iy, ix - in, iy);
        if (ix + in < sw - 1) SDL_RenderDrawLine(ren, ix + in, iy, sw - 1, iy);
        if (iy - in > 0) SDL_RenderDrawLine(ren, ix, 0, ix, iy - in);
        if (iy + in < sh - 1) SDL_RenderDrawLine(ren, ix, iy + in, ix, sh - 1);
        if (PS > 1) app_view();
    }
    if (!icon_tex[0]) icons_make();
    if (batt_level >= 0) { /* the battery, top left: one colour, black, or red when it is nearly empty; a flash beside it while it charges */
        int x = 12, y = 14, w = 40, h = 22, low = batt_level <= 15;
        int r = low ? 220 : 0, g = low ? 30 : 0, bl = low ? 30 : 0;
        int fill = (w - 8) * batt_level / 100;
        rbox(x, y, w, h, 5, r, g, bl);
        rbox(x + w, y + 6, 4, h - 12, 2, r, g, bl);         /* its cap */
        rbox(x + 2, y + 2, w - 4, h - 4, 3, 255, 255, 255);
        if (fill < 2) fill = 2;
        box(x + 4, y + 4, fill, h - 8, r, g, bl);
        if (batt_charging) {
            int fx = x + w + 14;
            for (int i = 0; i <= 9; i++) { /* two slanted strokes that meet in the middle */
                box(fx + 3 - i * 6 / 9, y + 1 + i, 4, 2, r, g, bl);
                box(fx - 3 - i * 6 / 9 + 6, y + 10 + i, 4, 2, r, g, bl);
            }
            box(fx - 3, y + 9, 13, 3, r, g, bl);
        }
    }
    for (int k = 0; k < 2 && icon_tex[2] && !panel_open && !lpanel_open && !overview && !bar_w; k++) { /* undo and redo: an arrow to the left, one to the right */
        SDL_Rect q = undo_rect(k);
        if (hud_k != 1) { q = (SDL_Rect){ (int)lroundf(q.x / hud_k), (int)lroundf(q.y / hud_k), ICON_N, ICON_N }; view_scale(hud_k); }
        int cx = q.x + q.w / 2, cy = q.y + q.h / 2, d = k ? 1 : -1;
        SDL_RenderCopy(ren, icon_tex[2], NULL, &q);
        box(cx - 11, cy - 2, 23, 5, 0, 0, 0);                      /* the shaft */
        for (int i = 0; i <= 11; i++) box(cx + d * (13 - i), cy - i, 1, 2 * i + 1, 0, 0, 0); /* the head */
        if (hud_k != 1) app_view();
    }
    if (hud_k != 1) view_scale(hud_k);
    if (!(panel_open && !panel_obj && panel_sec != 1 && !bar_w)) hud_draw(); /* (on the Brick the colour menu, with all its rows, reaches up under the icons: they wait) */
    if (hud_k != 1) app_view();
    present();
    shown_sx = pen.sx;
    shown_sy = pen.sy;
    shown_range = pen.in_range;
    need_present = 0;
}

/*
 * The device's buttons are laid out the Nintendo way (A on the right, X on
 * top), but it reports them the Xbox way, where those positions are called B
 * and Y. Swap them so that "A" in this program is the button labelled A.
 */
static void button(int b);

/* in the lists of books and of pages the left stick moves the choice like the arrows: once when it is pushed, and again
   and again after a moment while it is held. Returns 1 if it did something */
static int stick_nav(void)
{
    static int held = -1;
    static Uint32 next;
    static const int dirs[4] = { SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
                                 SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_DOWN };
    if (help_open) return help_stick(0.016f);
    float lx = axis(SDL_CONTROLLER_AXIS_LEFTX, 0), ly = axis(SDL_CONTROLLER_AXIS_LEFTY, 1);
    int dir = -1;
    /* pushed more than half way, and let go below a third, so that it does not flutter at the edge */
    float need = held >= 0 ? 0.3f : 0.5f;
    if (fabsf(lx) >= fabsf(ly)) { if (fabsf(lx) > need) dir = lx < 0 ? 0 : 1; }
    else if (fabsf(ly) > need) dir = ly < 0 ? 2 : 3;
    Uint32 now = SDL_GetTicks();
    if (dir < 0) { held = -1; return 0; }
    if (dir == held && !SDL_TICKS_PASSED(now, next)) return 0;
    next = now + (dir == held ? 130 : 380);
    held = dir;
    button(dirs[dir]);
    return 1;
}

static int physical_button(int b)
{
    switch (b) {
    case SDL_CONTROLLER_BUTTON_A: return SDL_CONTROLLER_BUTTON_B;
    case SDL_CONTROLLER_BUTTON_B: return SDL_CONTROLLER_BUTTON_A;
    case SDL_CONTROLLER_BUTTON_X: return SDL_CONTROLLER_BUTTON_Y;
    case SDL_CONTROLLER_BUTTON_Y: return SDL_CONTROLLER_BUTTON_X;
    default: return b;
    }
}

/* a controller button (named as labelled on the device), whatever screen is showing */
static void button(int b)
{
    input_tick = SDL_GetTicks();
    if (b == SDL_CONTROLLER_BUTTON_GUIDE) { quit_flag = 1; return; } /* MENU leaves the program */
    if (gp_open) { gp_button(b); return; }
    if (help_open) { help_button(b); return; }
    if (mode == MODE_DRAW && sel_active) { /* a selection is being transformed */
        if (b == SDL_CONTROLLER_BUTTON_A) sel_commit();
        else if (b == SDL_CONTROLLER_BUTTON_B) sel_cancel();
        else if (b == SDL_CONTROLLER_BUTTON_Y) tool_set(0);
        else if (b == SDL_CONTROLLER_BUTTON_X) tool_set(2);
        else if (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) tool_set(1);
        need_present = 1;
        return;
    }
    if (mode == MODE_DRAW && b == SDL_CONTROLLER_BUTTON_RIGHTSTICK) { /* the right stick pressed: the whole page again, upright */
        if (!panel_open && !lpanel_open && !overview) { view_reset(); need_present = 1; }
        return;
    }
    if (mode == MODE_DRAW && panel_open) { panel_button(b); need_present = 1; return; }
    if (mode == MODE_DRAW && lpanel_open) { lpanel_button(b); need_present = 1; return; }
    if (mode == MODE_DRAW && lay_type[lay_active] && b != SDL_CONTROLLER_BUTTON_LEFTSTICK &&
        b != SDL_CONTROLLER_BUTTON_B) {
        /* an object layer: the drawing tools rest; A opens the keyboard for a bubble's or a text's words */
        if (b == SDL_CONTROLLER_BUTTON_A) obj_text_edit(lay_active);
        else if (lay_type[lay_active] == OT_IMAGE && b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) image_tool(img_tool == 1 ? 0 : 1); /* a picture: its handles <-> the eraser */
        else if (lay_type[lay_active] == OT_IMAGE && b == SDL_CONTROLLER_BUTTON_X) image_tool(img_tool == 2 ? 0 : 2);            /* ... <-> the lasso that takes out */
        else if (lay_type[lay_active] == OT_IMAGE && img_tool == 1 && (b == SDL_CONTROLLER_BUTTON_DPAD_UP || b == SDL_CONTROLLER_BUTTON_DPAD_DOWN)) { /* its width */
            img_size_i += b == SDL_CONTROLLER_BUTTON_DPAD_UP ? 1 : -1;
            img_size_i = img_size_i < 0 ? 0 : img_size_i > PEN_SIZES - 1 ? PEN_SIZES - 1 : img_size_i;
        }
        else if (lay_type[lay_active] == OT_PANELS && b == SDL_CONTROLLER_BUTTON_DPAD_UP) tape_width_step(1);
        else if (lay_type[lay_active] == OT_PANELS && b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) tape_width_step(-1);
        else if (lay_type[lay_active] == OT_3D && (b == SDL_CONTROLLER_BUTTON_DPAD_UP || b == SDL_CONTROLLER_BUTTON_DPAD_DOWN ||
                                                  b == SDL_CONTROLLER_BUTTON_DPAD_LEFT || b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) {
            /* a 3D helper: the flat views to build in: from the top, the front, the left; right is the camera again */
            Obj *o = &lay_obj[lay_active];
            float v = b == SDL_CONTROLLER_BUTTON_DPAD_UP ? 1 : b == SDL_CONTROLLER_BUTTON_DPAD_DOWN ? 2 : b == SDL_CONTROLLER_BUTTON_DPAD_LEFT ? 3 : 0;
            if (v != H3_X(o)[4]) { ohist_push(lay_active); H3_X(o)[4] = v; obj_save(lay_active); }
        }
        need_present = 1;
        return;
    }
    if (mode == MODE_DRAW) {
        if (b == SDL_CONTROLLER_BUTTON_LEFTSTICK) { /* page overview */
            if (overview) overview_cancel(); else overview_enter();
            need_present = 1;
        } else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP || b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) { /* pen size */
            int *si = tool_erase ? &erase_size_i : &pen_size_i; /* the eraser has a width of its own */
            *si += (b == SDL_CONTROLLER_BUTTON_DPAD_UP) ? 1 : -1;
            if (*si < 0) *si = 0;
            if (*si > PEN_SIZES - 1) *si = PEN_SIZES - 1;
            need_present = 1; /* the stroke being drawn keeps its size; the next one gets the new size */
        } else if ((b == SDL_CONTROLLER_BUTTON_DPAD_LEFT || b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) &&
                   grad_opacity_step(b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT ? 1 : -1, 0)) { /* the marked end of a blend */
            need_present = 1;
        } else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT || b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) { /* pen opacity */
            pen_opacity_i += (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) ? 1 : -1;
            if (pen_opacity_i < 0) pen_opacity_i = 0;
            if (pen_opacity_i > PEN_OPACITIES - 1) pen_opacity_i = PEN_OPACITIES - 1;
            need_present = 1; /* like the size, it applies from the next stroke on */
        } else if (b == SDL_CONTROLLER_BUTTON_Y) { /* select and transform on / off */
            select_toggle();
            need_present = 1;
        } else if (b == SDL_CONTROLLER_BUTTON_X) { /* lasso fill on / off */
            lasso_toggle();
            need_present = 1;
        } else if (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) { /* pen <-> eraser */
            tool_toggle();
            need_present = 1;
        } else if (b == SDL_CONTROLLER_BUTTON_B && grad_stroke()) { /* the handles of a blend are put away */
            grad_end();
        } else if (b == SDL_CONTROLLER_BUTTON_B) {  /* back to the book */
            page_leave();
        }
        return;
    }
    if (mode == MODE_TITLE) { title_button(b); ui_dirty = 1; return; }
    if (mode == MODE_LINK) { link_button(b); return; }
    if (mode == MODE_READ) { read_button(b); return; }
    ui_button(b);
    if (mode == MODE_DRAW) { /* a page was just opened */
        dirty_all();
        startup_frames = 3;
        need_present = 1;
    }
}

/* one of the two lit buttons at the top: 0 = the first (F1), 1 = the second (F2) */
static void top_button(int which)
{
    printf("top button %d\n", which + 1);
    fflush(stdout);
    if (mode != MODE_DRAW) return;
    sel_commit();
    if (overview) overview_cancel();
    if (which == 0) { /* colour panel */
        lpanel_open = 0;
        panel_toggle();
    } else {          /* layers panel */
        lpanel_toggle();
    }
    need_present = 1;
}

static void redo_button(void)
{
    if (mode != MODE_DRAW) return;
    if (lpanel_open) { lpanel_move(-1); need_present = 1; } /* in the layers panel: the layer one step down. It does nothing else */
}

/* the four ways the pen draws: with pressure, as a fineliner, and each of them again with its line corrected */
static void pen_variant_next(void)
{
    int v = ((pen_fine ? 1 : 0) + (pen_smooth ? 2 : 0) + 1) % 4;
    pen_fine = v & 1;
    pen_smooth = v >> 1;
}

/* the next way the pen draws; the line being drawn is finished first */
/* L2: among the pages of a book, the other way to show them; on a page, the tool's other way */
static void l2_press(void)
{
    if (mode == MODE_BOOK) {
        if (ex_open || pn_open || moving || export_msg[0]) return;
        page_view_toggle();
        grid_top = 0;
        del_armed = 0;
        ui_dirty = 1;
        return;
    }
    fineliner_toggle();
}

static void fineliner_toggle(void)
{
    if (mode != MODE_DRAW) return;
    if (lpanel_open) { lpanel_opacity_step(); return; } /* in the layers panel the same button makes a layer more see-through */
    if (lay_type[lay_active] && !sel_active) return;
    if (sel_active) { sel_mode_next(); return; } /* with a selection, the same button goes on to the next way of working on it */
    stroke_finish();
    if (tool_erase) { /* with the eraser, the same button switches between rubbing and taking whole strokes */
        lasso_cancel();
        erase_whole = (erase_whole + 1) % 3;
        printf("eraser: %s\n", erase_whole == 2 ? "lasso" : erase_whole ? "takes whole strokes" : "rubs");
        fflush(stdout);
        if (pen.touching) pen_block = 1;
        need_present = 1;
        return;
    }
    if (tool_lasso) { /* with the lasso, it steps through what it fills with */
        lasso_cancel();
        fill_kind_next();
        if (pen.touching) pen_block = 1;
        return;
    }
    if (brush_hold(pen_brush) >= 0) {
        /* the flat nib and the rake have six variants: level, slanted and upright, each with pressure and then as a fineliner */
        static const int flat[3] = { BR_LEVEL, BR_SLANT, BR_UPRIGHT }, rake[3] = { BR_RAKE_LEVEL, BR_RAKE, BR_RAKE_UPRIGHT };
        int h = (brush_hold(pen_brush) + 1) % 3;
        if (h == 0) pen_variant_next();
        if (brush_flat(pen_brush)) pen_brush = pen_flat = flat[h];
        else pen_brush = pen_rake = rake[h];
    } else pen_variant_next();
    printf("pen: %s%s\n", pen_fine ? "fineliner" : "pressure sensitive", pen_smooth ? ", corrected" : "");
    fflush(stdout);
    need_present = 1;
}

/* ---------- a tablet: the side bar, fingers, and the pen of its screen ---------- */

/*
 * A tablet has none of the Brick's buttons, so they stand in a black bar at one side of the screen, each large enough
 * for a finger and always in the same place. While an ink layer is drawn on, each shows what it does there: the tool,
 * its variant, the pen's size and opacity (a tap goes on to the next), fill, select; everywhere else the keys carry the
 * names of the Brick's buttons, which the hints on the screen use too. The strip at the foot of the bar moves it to the
 * other side of the screen.
 */
enum { BK_NONE, BK_COLOR, BK_LAYERS, BK_TOOL, BK_VARIANT, BK_FILL, BK_SELECT, BK_WIDTH, BK_OPACITY, BK_PAGE, BK_UNDO, BK_REDO, BK_FLIPH, BK_FLIPV,
       BK_UP, BK_DOWN, BK_LEFT, BK_RIGHT, BK_A, BK_B, BK_X, BK_Y, BK_L1, BK_L2, BK_R1, BK_R2,
       BK_COLOR2,   /* the second colour: a key half as high, under the colour key */
       BK_HELP };   /* the question mark: what is in use, explained */
#define BAR_W 96
#define BAR_SLOTS 14
#define BAR_GRIP 34

static int bar_down = -1; /* the place being pressed */
static Uint32 bar_next;   /* when a held arrow acts again */

static int bar_x(void) { return bar_left ? 0 : W; }
static int app_x(void) { return bar_left ? bar_w : 0; }
/* the keys are as high as they are with the screen lying on its long side, whichever way it is held: turning a tablet
   leaves them their size. Held upright, they stand close together at the top, with back above the strip at the foot */
static int bar_step(void) { int sh = H < W + bar_w ? H : W + bar_w; return (sh - BAR_GRIP) / BAR_SLOTS; }
static int bar_foot(void) { return H - BAR_GRIP - (H - BAR_GRIP) % BAR_SLOTS; } /* where that strip begins */
/* in the drawing the second place is half as high (the second colour), and the ones below it stand that much higher */
static int bar_half(void);
static int bar_slot_y(int s) { return s == BAR_SLOTS - 1 ? bar_foot() - bar_step() : s * bar_step() - (bar_half() && s >= 2 ? bar_step() / 2 : 0); }
static int bar_slot_h(int s) { return bar_half() && s == 1 ? bar_step() / 2 : bar_step(); }

/* the rest of the program draws into its own part of the screen, beside the bar */
static void app_view(void)
{
    SDL_Rect v = { app_x(), 0, W, H };
    SDL_RenderSetScale(ren, (float)PS, (float)PS);
    SDL_RenderSetViewport(ren, bar_w ? &v : NULL);
}

static void bar_side_save(void)
{
    char p[600];
    snprintf(p, sizeof(p), "%s/tablet.txt", data_dir);
    FILE *f = fopen(p, "w");
    if (f) { fprintf(f, "%d\n", bar_left); fclose(f); }
}

static void bar_side_load(void)
{
    char p[600];
    snprintf(p, sizeof(p), "%s/tablet.txt", data_dir);
    FILE *f = fopen(p, "r");
    if (f) { if (fscanf(f, "%d", &bar_left) != 1) bar_left = 0; bar_left = bar_left != 0; fclose(f); }
}

/* what the key at a place is, as things stand */
static int bar_key0(int slot)
{
    static const int named[BAR_SLOTS] = { BK_NONE, BK_NONE, BK_L1, BK_L2, BK_X, BK_Y, BK_UP, BK_DOWN, BK_LEFT, BK_RIGHT, BK_R1, BK_R2, BK_A, BK_B };
    static const int inked[BAR_SLOTS] = { BK_COLOR, BK_LAYERS, BK_TOOL, BK_VARIANT, BK_FILL, BK_SELECT, BK_WIDTH, BK_OPACITY,
                                          BK_UNDO, BK_REDO, BK_NONE, BK_NONE, BK_NONE, BK_B };
    int draw = mode == MODE_DRAW;
    int plain = draw && !panel_open && !lpanel_open && !sel_active;
    if (slot < 0 || slot >= BAR_SLOTS) return BK_NONE;
    if (mode == MODE_READ) return slot == 0 ? BK_LEFT : slot == 1 ? BK_RIGHT : slot == BAR_SLOTS - 1 ? BK_B : BK_NONE; /* the reader: back, on, and out */
    if (mode == MODE_LIBRARY || mode == MODE_BOOK) { /* the lists: a tap chooses and opens, so only the keys with a job of their own,
                                                        one below the other from the top; back stays at the foot */
        int at = 0;
        if (slot == BAR_SLOTS - 1) return BK_B;
        for (int i = 0; i < BAR_SLOTS - 1; i++) {
            int k = named[i], arrow = k == BK_UP || k == BK_DOWN || k == BK_LEFT || k == BK_RIGHT, keep;
            if (ex_open) keep = k == BK_UP || k == BK_DOWN || k == BK_A || k == BK_R1;     /* the export window */
            else if (pn_open) keep = arrow || k == BK_A || k == BK_L1;                     /* the page numbers */
            else if (moving) keep = arrow || k == BK_A || k == BK_Y;                       /* a page is being moved */
            else keep = k == BK_X || k == BK_Y || k == BK_R1 || k == BK_L1 || (k == BK_L2 && mode == MODE_BOOK); /* (L1: the book's settings; in the list of books the eye, the book as it reads) */
            if (keep && at++ == slot) return k;
        }
        return BK_NONE;
    }
    if (slot < 2) return draw ? (slot ? BK_LAYERS : BK_COLOR) : BK_NONE;
    if (draw && (lpanel_open || panel_open)) return slot == BAR_SLOTS - 1 ? BK_B : BK_NONE; /* the panels have a key of their own for everything */
    if (draw && sel_active) /* a selection has its buttons along the bottom of the picture; back cancels it */
        return slot == 2 ? BK_UNDO : slot == BAR_SLOTS - 1 ? BK_B : BK_NONE;
    if (plain && lay_type[lay_active] == OT_INK) return inked[slot];
    if (plain) { /* an object layer: its handles do the work; only the keys that do something for it, from the top */
        int t = lay_type[lay_active], at = 2, words = t == OT_BUBBLE || IS_TEXT(t);
        if (slot == BAR_SLOTS - 1) return BK_B;
        if (t == OT_3D)
            for (int f = 0; f < lay_obj[lay_active].nfr; f++) words |= lay_obj[lay_active].fr[f].n == H3_TEXT;
        if (words && at++ == slot) return BK_A;                                   /* its words */
        if (t == OT_PANELS || t == OT_3D) {                                       /* the tape's width; the views to build in */
            if (at++ == slot) return BK_UP;
            if (at++ == slot) return BK_DOWN;
        }
        if (t == OT_3D) {
            if (at++ == slot) return BK_LEFT;
            if (at++ == slot) return BK_RIGHT;
        }
        if (t == OT_IMAGE) { /* the eraser, and the lasso that takes out */
            if (at++ == slot) return BK_TOOL;
            if (at++ == slot) return BK_FILL;
            if (img_tool == 1 && at++ == slot) return BK_WIDTH; /* how wide the eraser is */
        }
        if (at++ == slot) return BK_UNDO;
        if (at++ == slot) return BK_REDO;
        return BK_NONE;
    }
    return named[slot];
}

static int bar_half(void) { return mode == MODE_DRAW; }

/* the key at a place of the bar. In the drawing the second colour has the second place, and all others but the
   colour above it and back at the foot stand one place further down */
static int bar_key(int slot)
{
    if (slot == BAR_SLOTS - 2 && help_can()) return BK_HELP; /* the question mark: right above the key at the foot */
    if (mode != MODE_DRAW || slot == 0 || slot == BAR_SLOTS - 1) return bar_key0(slot);
    if (slot == 1) return !lpanel_open && !sel_active && !lay_type[lay_active] && !(panel_open && panel_obj) ? BK_COLOR2 : BK_NONE;
    return bar_key0(slot - 1);
}

static void bar_do(int k)
{
    switch (k) {
    case BK_COLOR2: /* its panel; from the panel of the pen's colour straight over to it */
        if (panel_open && panel_sec) panel_toggle();
        else { if (panel_open) panel_toggle(); panel_open_sec(); }
        break;
    case BK_COLOR: if (panel_open && panel_sec) panel_toggle(); top_button(0); break; /* from the second colour's panel straight over */
    case BK_LAYERS: top_button(1); break;
    case BK_TOOL: case BK_L1: button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER); break;
    case BK_VARIANT: case BK_L2: l2_press(); break;
    case BK_X: if (mode == MODE_DRAW && sel_active && !panel_open && !lpanel_open) { button(SDL_CONTROLLER_BUTTON_B); break; } /* the cross of a selection: cancel */
        /* fall through */
    case BK_FILL: button(SDL_CONTROLLER_BUTTON_X); break;
    case BK_SELECT: case BK_Y: button(SDL_CONTROLLER_BUTTON_Y); break;
    case BK_WIDTH: /* round and round; a picture's eraser has a width of its own */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_IMAGE) img_size_i = (img_size_i + 1) % PEN_SIZES;
        else if (mode == MODE_DRAW && tool_erase && !lay_type[lay_active]) erase_size_i = (erase_size_i + 1) % PEN_SIZES;
        else pen_size_i = (pen_size_i + 1) % PEN_SIZES;
        break;
    case BK_OPACITY: if (!grad_opacity_step(1, 1)) pen_opacity_i = (pen_opacity_i + 1) % PEN_OPACITIES; break;
    case BK_PAGE: button(SDL_CONTROLLER_BUTTON_LEFTSTICK); break;
    case BK_FLIPH: if (mode == MODE_DRAW && sel_active) sel_flip(0); break;
    case BK_FLIPV: if (mode == MODE_DRAW && sel_active) sel_flip(1); break;
    case BK_UNDO: undo_tap(0); break;
    case BK_REDO: undo_tap(1); break;
    case BK_UP: button(SDL_CONTROLLER_BUTTON_DPAD_UP); break;
    case BK_DOWN: button(SDL_CONTROLLER_BUTTON_DPAD_DOWN); break;
    case BK_LEFT: button(SDL_CONTROLLER_BUTTON_DPAD_LEFT); break;
    case BK_RIGHT: button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT); break;
    case BK_A: button(SDL_CONTROLLER_BUTTON_A); break;
    case BK_B: button(SDL_CONTROLLER_BUTTON_B); break;
    case BK_R1: button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER); break;
    case BK_R2: redo_button(); break;
    case BK_HELP: if (help_open) help_close(); else help_show(); break;
    default: break;
    }
    ui_dirty = 1;
    need_present = 1;
}

/* which place of the bar is at a spot of the whole screen: BAR_SLOTS for the strip at its foot, -1 if it is not on the bar */
static int bar_hit(float x, float y)
{
    if (!bar_w || x < bar_x() || x >= bar_x() + bar_w) return -1;
    if (y >= bar_foot()) return BAR_SLOTS;
    if (y >= bar_foot() - bar_step()) return BAR_SLOTS - 1;
    int s = (int)y / bar_step();
    if (bar_half() && y >= bar_step()) s = y < bar_step() + bar_step() / 2 ? 1 : ((int)y + bar_step() / 2) / bar_step();
    return s >= BAR_SLOTS - 1 ? BAR_SLOTS + 1 : s < 0 ? 0 : s; /* BAR_SLOTS + 1: the empty part of the bar */
}

static void bar_press(int slot)
{
    if (help_open) { help_close(); return; } /* a key of the bar closes the help window and does nothing else */
    bar_down = slot;
    bar_next = SDL_GetTicks() + 380;
    if (slot == BAR_SLOTS) { /* to the other side */
        bar_left = !bar_left;
        bar_side_save();
        app_view();
        if (mode == MODE_DRAW) startup_frames = 3;
        ui_dirty = 1;
        need_present = 1;
        return;
    }
    bar_do(bar_key(slot));
}

static void bar_release(void)
{
    bar_down = -1;
    ui_dirty = 1;
    need_present = 1;
}

/* an arrow that is held acts again and again */
static void bar_tick(void)
{
    if (bar_down < 0 || bar_down >= BAR_SLOTS) return;
    int k = bar_key(bar_down);
    if (k < BK_UP || k > BK_RIGHT || mode == MODE_READ || !SDL_TICKS_PASSED(SDL_GetTicks(), bar_next)) return; /* (a page of the reader is turned once a tap) */
    bar_next = SDL_GetTicks() + 130;
    bar_do(k);
}

/* the picture of a key of the bar where the keys are pictures: in the lists of books and pages, and beside the layers panel */
static void list_glyph(int k, float mx, float my)
{
    const SDL_Color black = { 0, 0, 0, 255 }, red = { 220, 30, 30, 255 };
    int lp = mode == MODE_DRAW && lpanel_open;
    int sl = mode == MODE_DRAW && !lp && sel_active;                    /* a selection is being transformed */
    int ob = mode == MODE_DRAW && !lp && !sl ? lay_type[lay_active] : 0; /* an object layer is worked on */
    switch (k) {
    case BK_UP:    glyph(ob == OT_PANELS ? GL_WIDER : ob ? GL_VTOP : GL_UP, mx, my, 1, black); break;
    case BK_DOWN:  glyph(ob == OT_PANELS ? GL_NARROWER : ob ? GL_VFRONT : GL_DOWN, mx, my, 1, black); break;
    case BK_LEFT:  glyph(ob ? GL_VLEFT : GL_LEFT, mx, my, 1, black); break;
    case BK_RIGHT: glyph(ob ? GL_CAMERA : GL_RIGHT, mx, my, 1, black); break;
    case BK_A:     glyph(ob ? GL_PENCIL : GL_TICK, mx, my, 1, black); break;
    case BK_X:     glyph(GL_CROSS, mx, my, 1, !sl && (lp ? lpanel_del : del_armed) ? red : black); break; /* red: it waits for the second tap */
    case BK_Y:     glyph(mode == MODE_BOOK ? GL_ORDER : GL_PENCIL, mx, my, 1, black); break;       /* the order of the pages; a name */
    case BK_R1:    glyph(lp ? GL_RAISE : GL_EXPORT, mx, my, 1, black); break;
    case BK_R2:    glyph(GL_LOWER, mx, my, 1, black); break;
    case BK_L1:    glyph(lp ? GL_EYE : mode == MODE_LIBRARY ? GL_READ : GL_SLIDERS, mx, my, 1, black); break;                       /* show / hide; the book's settings */
    case BK_L2:    glyph(mode == MODE_BOOK ? (page_view ? GL_BYPAGE : GL_ASBOOK) : sl ? (sel_distort == 2 ? GL_MESH : sel_distort ? GL_DISTORT : GL_SCALE) : GL_OPACITY, mx, my, 1, black); break;
    case BK_FLIPH: glyph(GL_FLIPH, mx, my, 1, black); break;
    case BK_FLIPV: glyph(GL_FLIPV, mx, my, 1, black); break;
    default: break;
    }
}

/* a heavy capital letter in the middle of a key of the bar; the letters are kept once made */
static void bar_letter(char ch, int mx, int my)
{
    static SDL_Texture *tx[128];
    static int tw[128], th[128];
    int c = ch & 127;
    if (!tx[c] && font_big) {
        char t[2] = { ch, 0 };
        int was = TTF_GetFontStyle(font_big);
        TTF_SetFontStyle(font_big, TTF_STYLE_BOLD);
        SDL_Surface *sf = TTF_RenderUTF8_Blended(font_big, t, (SDL_Color){ 0, 0, 0, 255 });
        TTF_SetFontStyle(font_big, was);
        if (sf) { tx[c] = SDL_CreateTextureFromSurface(ren, sf); tw[c] = sf->w / PS; th[c] = sf->h / PS; SDL_FreeSurface(sf); }
    }
    if (!tx[c]) return;
    SDL_Rect d = { mx - tw[c] / 2, my - th[c] / 2, tw[c], th[c] };
    SDL_RenderCopy(ren, tx[c], NULL, &d);
}

static void bar_draw(void)
{
    static const char *name[] = { "", "", "", "T", "V", "", "", "", "", "", "", "", "", "", "", "", "", "", "A", "B", "X", "Y", "L1", "L2", "R1", "R2" }; /* T: the tool, V: its variant */
    const SDL_Color white = { 235, 235, 235, 255 };
    int bx = bar_x(), sh = bar_step();
    SDL_RenderSetViewport(ren, NULL);
    SDL_RenderSetScale(ren, (float)PS, (float)PS);
    box(bx, 0, bar_w, H, 0, 0, 0);
    if (!icon_tex[0]) icons_make();
    for (int s = 0; s < BAR_SLOTS && icon_tex[2]; s++) {
        int k = bar_key(s), down = s == bar_down;
        SDL_Rect q = { bx + 6, bar_slot_y(s) + 3, bar_w - 12, sh - 6 };
        int cx = q.x + q.w / 2, cy = q.y + q.h / 2;
        if (k == BK_NONE) continue;
        if (k == BK_COLOR2) { /* as wide as the icons, half as high */
            int side = q.h < q.w ? q.h : q.w, hh = bar_slot_h(s) - 4;
            if (down || (panel_open && panel_sec == 1)) rbox(cx - side / 2 - 3, q.y - 4, side + 6, hh + 6, 10, 255, 140, 0);
            sec_icon(cx - side / 2, q.y - 1, side, hh);
            continue;
        }
        int objs = mode == MODE_DRAW && !panel_open && !lpanel_open && !sel_active && lay_type[lay_active];
        int lists = mode == MODE_LIBRARY || mode == MODE_BOOK || mode == MODE_READ || (mode == MODE_DRAW && lpanel_open) || objs ||
                    (mode == MODE_DRAW && sel_active && !panel_open); /* there the keys are pictures */
        int view = objs && lay_type[lay_active] == OT_3D ? (int)H3_X(&lay_obj[lay_active])[4] : -1; /* a 3D helper's view */
        if (k >= BK_UP && k != BK_B && k != BK_HELP && !lists) { /* a key with the name of a button of the Brick */
            if (down) rbox(q.x, q.y, q.w, q.h, 10, 255, 140, 0); else rbox(q.x, q.y, q.w, q.h, 10, 58, 58, 58);
            int c = down ? 0 : 235;
            if (k == BK_UP) for (int i = 0; i < 10; i++) box(cx - i, cy - 5 + i, 2 * i + 1, 1, c, c, c);
            else if (k == BK_DOWN) for (int i = 0; i < 10; i++) box(cx - i, cy + 5 - i, 2 * i + 1, 1, c, c, c);
            else if (k == BK_LEFT) for (int i = 0; i < 10; i++) box(cx - 5 + i, cy - i, 1, 2 * i + 1, c, c, c);
            else if (k == BK_RIGHT) for (int i = 0; i < 10; i++) box(cx + 5 - i, cy - i, 1, 2 * i + 1, c, c, c);
            else text(font_small, name[k], cx, cy - 14, 1, down ? (SDL_Color){ 0, 0, 0, 255 } : white);
            continue;
        }
        /* an icon as at the top of the Brick's screen, as large as its place on the bar allows: fourteen must fit one above
           the other, and on a tall, narrow screen (a phone held upright) it may not be wider than the bar */
        int side = q.h < q.w ? q.h : q.w, top = q.y + (q.h - side) / 2;
        float sc = (float)side / ICON_N;
        int pict = mode == MODE_DRAW && lay_type[lay_active] == OT_IMAGE;
        int on = (k == BK_HELP && help_open) || (k == BK_FILL && tool_lasso) || (pict && ((k == BK_TOOL && img_tool == 1) || (k == BK_FILL && img_tool == 2))) || (k == BK_SELECT && tool_select) || (k == BK_PAGE && overview) ||
                 (k == BK_COLOR && panel_open && !panel_sec) || (k == BK_LAYERS && lpanel_open) ||
                 (view >= 0 && k == (view == 1 ? BK_UP : view == 2 ? BK_DOWN : view == 3 ? BK_LEFT : BK_RIGHT)) ||
                 (lists && mode != MODE_DRAW && ((k == BK_Y && moving) || (k == BK_R1 && ex_open) || (k == BK_L1 && pn_open)));
        int pw = (int)(ICON_N * sc);
        if (down || on) rbox(cx - pw / 2 - 3, top - 3, pw + 6, side + 6, 12, 255, 140, 0);
        SDL_RenderSetScale(ren, PS * sc, PS * sc);
        int ix = (int)lroundf((cx - ICON_N * sc * 0.5f) / sc), iy = (int)lroundf(top / sc);
        SDL_Rect iq = { ix, iy, ICON_N, ICON_N };
        char label[16];
        num_y = iy;
        switch (k) {
        case BK_TOOL: /* the tool: a brush; on a picture the eraser */
            if (pict) { SDL_RenderCopy(ren, icon_tex[1], NULL, &iq); break; }
            SDL_RenderCopy(ren, icon_tex[2], NULL, &iq);
            glyph(GL_BRUSH, ix + ICON_N * 0.5f, iy + ICON_N * 0.5f, 1, (SDL_Color){ 0, 0, 0, 255 });
            break;
        case BK_VARIANT: case BK_UNDO: case BK_REDO: case BK_HELP: /* heavy letters: V its variant, U undo, R redo; the question mark */
            SDL_RenderCopy(ren, icon_tex[2], NULL, &iq);
            bar_letter(k == BK_VARIANT ? 'V' : k == BK_UNDO ? 'U' : k == BK_HELP ? '?' : 'R', ix + ICON_N / 2, iy + ICON_N / 2);
            break;
        case BK_LAYERS: { /* sheets lying one on the other */
            int mx = ix + ICON_N / 2, my = iy + ICON_N / 2;
            static const int at[5] = { 9, 6, 2, -1, -5 }; /* a black sheet, and a white one over it that leaves its lower edge */
            SDL_RenderCopy(ren, icon_tex[2], NULL, &iq);
            for (int j = 0; j < 5; j++) {
                Uint8 c = j % 2 ? 255 : 0;
                float y = my + at[j] + 0.5f, x = mx + 0.5f;
                SDL_Vertex v[4] = { { { x - 16, y }, { c, c, c, 255 }, { 0, 0 } }, { { x, y - 8 }, { c, c, c, 255 }, { 0, 0 } },
                                    { { x + 16, y }, { c, c, c, 255 }, { 0, 0 } }, { { x, y + 8 }, { c, c, c, 255 }, { 0, 0 } } };
                static const int tri[6] = { 0, 1, 2, 0, 2, 3 };
                SDL_RenderGeometry(ren, NULL, v, 4, tri, 6);
            }
            if (!lay_vis[lay_active]) { /* struck through in red while the layer drawn on is hidden */
                SDL_SetRenderDrawColor(ren, 220, 30, 30, 255);
                for (int j = -1; j <= 1; j++) SDL_RenderDrawLine(ren, ix + 10, iy + ICON_N - 12 + j, ix + ICON_N - 10, iy + 12 + j);
            }
            break;
        }
        case BK_B: { /* back: an arrow that turns round and points to the left */
            float mx = ix + ICON_N * 0.5f, my = iy + ICON_N * 0.5f;
            const SDL_Color bk = { 0, 0, 0, 255 };
            const float r[3][4] = { { -8, -8, 14, -3 }, { 9, -8, 14, 11 }, { -9, 6, 14, 11 } }; /* shaft, turn, tail */
            static const int tri[6] = { 0, 1, 2, 0, 2, 3 };
            SDL_RenderCopy(ren, icon_tex[2], NULL, &iq);
            for (int j = 0; j < 3; j++) {
                SDL_Vertex v[4] = { { { mx + r[j][0], my + r[j][1] }, bk, { 0, 0 } }, { { mx + r[j][2], my + r[j][1] }, bk, { 0, 0 } },
                                    { { mx + r[j][2], my + r[j][3] }, bk, { 0, 0 } }, { { mx + r[j][0], my + r[j][3] }, bk, { 0, 0 } } };
                SDL_RenderGeometry(ren, NULL, v, 4, tri, 6);
            }
            SDL_Vertex h[3] = { { { mx - 18, my - 5.5f }, bk, { 0, 0 } }, { { mx - 7, my - 15 }, bk, { 0, 0 } }, { { mx - 7, my + 4 }, bk, { 0, 0 } } };
            SDL_RenderGeometry(ren, NULL, h, 3, NULL, 0);
            break;
        }
        case BK_FILL: SDL_RenderCopy(ren, icon_tex[4], NULL, &iq); break;
        case BK_SELECT: SDL_RenderCopy(ren, icon_tex[5], NULL, &iq); break;
        case BK_WIDTH:
            snprintf(label, sizeof(label), "%g", pen_sizes[pict && img_tool == 1 ? img_size_i : (tool_erase && !lay_type[lay_active]) ? erase_size_i : pen_size_i]);
            num_icon(0, ix, label, ICON_N);
            break;
        case BK_OPACITY:
            snprintf(label, sizeof(label), "%d", opacity_shown());
            num_icon(1, ix, label, ICON_N);
            break;
        case BK_COLOR: hud_color(ix, iy); break;
        case BK_PAGE: /* a sheet of paper: the whole page */
            SDL_RenderCopy(ren, icon_tex[2], NULL, &iq);
            box(ix + 15, iy + 9, 22, 34, 0, 0, 0);
            box(ix + 17, iy + 11, 18, 30, 255, 255, 255);
            break;
        default:
            SDL_RenderCopy(ren, icon_tex[2], NULL, &iq);
            list_glyph(k, ix + ICON_N * 0.5f, iy + ICON_N * 0.5f);
            break;
        }
        SDL_RenderSetScale(ren, (float)PS, (float)PS);
    }
    num_y = hud_top;
    {   /* the strip at the foot: two arrowheads, to the left and to the right */
        int y0 = bar_foot(), cy = y0 + (H - y0) / 2, cx = bx + bar_w / 2, c = bar_down == BAR_SLOTS ? 255 : 120;
        box(bx + 6, y0, bar_w - 12, 1, 70, 70, 70);
        box(cx - 14, cy - 1, 29, 3, c, c, c);
        for (int i = 0; i < 8; i++) {
            box(cx - 22 + i, cy - i, 1, 2 * i + 1, c, c, c);
            box(cx + 22 - i, cy - i, 1, 2 * i + 1, c, c, c);
        }
    }
    app_view();
}

/* the pen is somewhere new: x, y in the program's own part of the screen */
static void pen_at(float x, float y, float p, int touching, int in_range)
{
    pen.sx = x < 0 ? 0 : x > W - 1 ? W - 1 : x;
    pen.sy = y < 0 ? 0 : y > H - 1 ? H - 1 : y;
    pen.p = p;
    pen.touching = touching;
    pen.in_range = in_range;
    pen_sample();
    if (mode != MODE_DRAW) ui_dirty = 1;
}

/*
 * The pen of the tablet's screen. What happened: 0 put down, 1 lifted, 2 moved while down, 3 moved above the screen,
 * 4 gone. x and y in the screen's own pixels, p the pressure from 0 to 1.
 */
static int stylus_near; /* the pen is at the screen: fingers (the hand that rests there) are not listened to */
static void stylus(int what, float px, float py, float p)
{
    static int on_bar;
    float x = px / PS, y = py / PS;
    input_tick = SDL_GetTicks(); /* a pen near the screen is about to tap */
    if (what == 0 && bar_hit(x, y) >= 0) { on_bar = 1; bar_press(bar_hit(x, y)); return; }
    if (on_bar) { /* a tap on the bar is over when the pen is lifted */
        if (what == 1 || what == 4) { on_bar = 0; bar_release(); }
        return;
    }
    x -= app_x();
    int inside = x >= 0 && x < W;
    if (what == 0 || what == 2) pen_at(x, y, p, 1, 1);
    else if (what == 1) pen_at(x, y, 0, 0, inside);
    else pen_at(x, y, 0, 0, what == 3 && inside);
    stylus_near = what != 4;
}

/* may a finger tap here, as the pen does? It never draws: the hand lies on the screen while drawing */
static int finger_taps(float x, float y)
{
    if (stylus_near) return 0;
    if (mode != MODE_DRAW || panel_open || lpanel_open || help_open) return 1;
    {   /* the question mark */
        int n = (int)(ICON_N * hud_k);
        if (x >= W - 18 - n && y < 18 + n) return 1;
    }
    if (overview) return 0;
    if (!sel_active) { /* the icons at the top of the drawing, and the touch that picks a colour once one of them waits for it */
        if (pick_armed) return 1;
        for (int k = 0; k <= HUD_ICONS; k++) {
            SDL_Rect q = k < HUD_ICONS ? hud_rect[k] : sec_hud;
            if (q.w && x >= q.x * hud_k - 4 && x < (q.x + q.w) * hud_k + 4 && y >= q.y * hud_k - 4 && y < (q.y + q.h) * hud_k + 4) return 1;
        }
    }
    for (int k = 0; k < SEL_BUTTONS && sel_active; k++) { /* the buttons under a selection */
        SDL_Rect q = sel_brect(k);
        if (x >= q.x && x < q.x + q.w && y >= q.y - 4 && y < q.y + q.h + 4) return 1;
    }
    for (int k = 0; k < 2; k++) {
        SDL_Rect q = undo_rect(k);
        if (x >= q.x - 4 && x < q.x + q.w + 4 && y >= q.y - 4 && y < q.y + q.h + 4) return 1;
    }
    return 0;
}

/* fingers: a tap on the bar or on a panel, and two of them on the picture to move it and to make it larger or smaller */
static void finger(const SDL_Event *e)
{
    input_tick = SDL_GetTicks();
    static SDL_FingerID bar_id, id[2];
    static float fx[2], fy[2];
    static int on_bar, n, tapping, moving_view;
    SDL_FingerID f = e->tfinger.fingerId;
    /* SDL gives where a finger is within the part of the screen that is drawn into (the program's part, beside the
       bar), from 0 to 1, and puts a finger outside it on its edge: a finger on the bar comes as exactly 0 or 1 */
    float nx = e->tfinger.x, y = e->tfinger.y * H;
    float x = app_x() + nx * W;
    if (nx <= 0 && bar_left) x = bar_w * 0.5f;         /* on the bar at the left */
    else if (nx >= 1 && !bar_left) x = W + bar_w * 0.5f; /* on the bar at the right */
    if (e->type == SDL_FINGERDOWN) {
        int s = bar_hit(x, y);
        if (s >= 0) {
            if (!on_bar) { on_bar = 1; bar_id = f; bar_press(s); }
            return;
        }
        x -= app_x();
        if (n >= 2) return;
        id[n] = f; fx[n] = x; fy[n] = y;
        n++;
        if (n == 2) {
            if (mode == MODE_READ) { rd_pinch = 1; rd_to = 0; }
            if (tapping) { tapping = 0; pen_at(fx[0], fy[0], 0, 0, 0); }
            moving_view = mode == MODE_DRAW && !panel_open && !lpanel_open && !overview && !pen.touching && !cur && !help_open;
        } else if (finger_taps(x, y)) {
            tapping = 1;
            pen_at(x, y, 0.6f, 1, 1);
        }
        return;
    }
    if (on_bar && f == bar_id) {
        if (e->type == SDL_FINGERUP) { on_bar = 0; bar_release(); }
        return;
    }
    int i = n > 0 && id[0] == f ? 0 : n > 1 && id[1] == f ? 1 : -1;
    if (i < 0) return;
    x -= app_x();
    if (e->type == SDL_FINGERMOTION) {
        if (n == 2 && moving_view) {
            float ox = (fx[0] + fx[1]) * 0.5f, oy = (fy[0] + fy[1]) * 0.5f, od = hypotf(fx[0] - fx[1], fy[0] - fy[1]);
            float oa = atan2f(fy[1] - fy[0], fx[1] - fx[0]);
            fx[i] = x; fy[i] = y;
            float nx = (fx[0] + fx[1]) * 0.5f, ny = (fy[0] + fy[1]) * 0.5f, nd = hypotf(fx[0] - fx[1], fy[0] - fy[1]);
            /* the spot of the page between the two fingers stays between them */
            float ax = sp_x(ox, oy), ay = sp_y(ox, oy);
            if (od > 24 && nd > 24) {
                float da = atan2f(fy[1] - fy[0], fx[1] - fx[0]) - oa; /* and it turns as the two fingers turn */
                while (da > 3.14159265f) da -= 6.2831853f;
                while (da < -3.14159265f) da += 6.2831853f;
                zoom *= nd / od;
                view_turn(view_rot + da);
            }
            view_clamp(); /* limits the zoom */
            view_pin(ax, ay, nx, ny);
            view_clamp();
            need_present = 1;
            return;
        }
        if (n == 2 && rd_pinch && mode == MODE_READ) { /* the reader: larger and smaller, and moved about; it is not turned */
            float ox = (fx[0] + fx[1]) * 0.5f, oy = (fy[0] + fy[1]) * 0.5f, od = hypotf(fx[0] - fx[1], fy[0] - fy[1]);
            fx[i] = x; fy[i] = y;
            float mx = (fx[0] + fx[1]) * 0.5f, my = (fy[0] + fy[1]) * 0.5f, nd = hypotf(fx[0] - fx[1], fy[0] - fy[1]);
            rd_ox += (mx - ox) / ui_k;
            rd_oy += (my - oy) / ui_k;
            read_zoom(od > 24 && nd > 24 ? rd_z * nd / od : rd_z, mx / ui_k, my / ui_k);
            ui_dirty = 1;
            return;
        }
        fx[i] = x; fy[i] = y;
        if (tapping && i == 0) {
            if (mode == MODE_DRAW && !panel_open && !lpanel_open && !help_open) { tapping = 0; pen_at(x, y, 0, 0, 0); } /* the panel it tapped has closed */
            else pen_at(x, y, 0.6f, 1, 1);
        }
        return;
    }
    /* lifted */
    if (tapping && i == 0) { tapping = 0; pen_at(x, y, 0, 0, 0); }
    if (i == 0 && n == 2) { id[0] = id[1]; fx[0] = fx[1]; fy[0] = fy[1]; }
    n--;
    if (n == 0) rd_pinch = 0;
    if (moving_view && fabsf(view_rot) < 0.07f && view_rot != 0) { view_turn(0); need_present = 1; } /* nearly upright: upright */
    moving_view = 0;
}

#ifdef __ANDROID__
#include <jni.h>
/* the pen of the screen is reported by the Java side of the program, from another thread: it is passed on as an event */
static int stylus_ready;
JNIEXPORT void JNICALL Java_org_libsdl_app_SDLSurface_nativePen(JNIEnv *env, jclass cls, jint what, jfloat x, jfloat y, jfloat p)
{
    (void)env; (void)cls;
    if (!stylus_ready) return;
    SDL_Event ev;
    Uint32 xb, yb, pb;
    memcpy(&xb, &x, 4); memcpy(&yb, &y, 4); memcpy(&pb, &p, 4);
    SDL_zero(ev);
    ev.type = SDL_USEREVENT;
    ev.user.code = what;
    ev.user.data1 = (void *)(((uintptr_t)yb << 32) | xb);
    ev.user.data2 = (void *)(uintptr_t)pb;
    SDL_PushEvent(&ev);
}

/* the fonts come inside the program's package; they are put out as files, which is how the rest of the program reads them */
static char asset_dir[400];
static void assets_unpack(void)
{
    const char *in = SDL_AndroidGetInternalStoragePath();
    if (!in) return;
    snprintf(asset_dir, sizeof(asset_dir), "%s/", in);
    for (int k = 0; k < LETTER_FILES; k++) {
        int seen = 0;
        for (int j = 0; j < k; j++) seen |= !strcmp(letter_file[j], letter_file[k]);
        if (seen) continue;
        SDL_RWops *r = SDL_RWFromFile(letter_file[k], "rb");
        if (!r) { printf("asset %s: %s\n", letter_file[k], SDL_GetError()); continue; }
        Sint64 n = SDL_RWsize(r);
        char *d = n > 0 ? malloc((size_t)n) : NULL;
        if (d && SDL_RWread(r, d, 1, (size_t)n) == (size_t)n) {
            char path[600];
            snprintf(path, sizeof(path), "%s%s", asset_dir, letter_file[k]);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(d, 1, (size_t)n, f); fclose(f); }
        }
        free(d);
        SDL_RWclose(r);
    }
}
#endif

static void screen_turn(int ow, int oh);
static void script_step(void)
{
    char c = script[script_pos++];
    if (c == '\'' && getenv("MANGADRAW_READ")) { /* (to try the reader: in the list it opens the chosen book; in the reader the pen rests at "x y") */
        float x = 0, y = 0;
        if (mode == MODE_LIBRARY) read_open(sel_book);
        else if (mode == MODE_READ) {
            while (read_make()) { }
            if (sscanf(getenv("MANGADRAW_READ"), "%f %f", &x, &y) == 2) read_zoom(getenv("MANGADRAW_ZOOM") ? (float)atof(getenv("MANGADRAW_ZOOM")) : RD_ZOOM, x, y);
            while (read_make()) { }
            if (!getenv("MANGADRAW_BLUNT")) for (int j = 0; j < 2; j++) if (read_coarse(j)) read_sharpen(j);
            if (getenv("MANGADRAW_NOTE")) rd_note = 1;
            ui_dirty = 1;
        }
        return;
    }
    if (c == '\'' && getenv("MANGADRAW_DRAG")) { /* a picture: MANGADRAW_DRAG holds what the pen does, one per key, as "handle dx dy" in pixels, or "s k" for setting k */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_IMAGE) do {
            static int at;
            const char *e = getenv("MANGADRAW_DRAG");
            for (int i = 0; i < at && e; i++) { e = strchr(e, ';'); if (e) e++; }
            at++;
            int h = 0, k = 0; float dx = 0, dy = 0, q[8], x, y, ax, ay; char sb[64];
            if (!e) break;
            if (sscanf(e, " s %d", &k) == 1) { obj_setting(lay_active, k, 1, sb, sizeof(sb)); break; }
            if (sscanf(e, " t %d", &k) == 1) { bar_do(k == 1 ? BK_TOOL : BK_FILL); printf("image tool %d\n", img_tool); break; }
            if (e[0] == 'u' || e[1] == 'u') { undo_tap(0); break; }
            if (e[0] == 'w' || e[1] == 'w') { bar_do(BK_WIDTH); printf("eraser %g mm, pen %g mm\n", pen_sizes[img_size_i], pen_sizes[pen_size_i]); break; }
            if (sscanf(e, " e %f %f %f %f", &dx, &dy, &x, &y) == 4 || sscanf(e, " l %f %f %f %f", &dx, &dy, &x, &y) == 4) { /* the pen goes from dx, dy to x, y (pixels from the picture's middle); the lasso round that box */
                int lasso = strchr(e, 'l') && (!strchr(e, ';') || strchr(e, 'l') < strchr(e, ';'));
                image_quad(&lay_obj[lay_active], q);
                float mx = ps_x((q[0] + q[2] + q[4] + q[6]) * 0.25f, (q[1] + q[3] + q[5] + q[7]) * 0.25f), my = ps_y((q[0] + q[2] + q[4] + q[6]) * 0.25f, (q[1] + q[3] + q[5] + q[7]) * 0.25f);
                const float way[5][2] = { { dx, dy }, { x, dy }, { x, y }, { dx, y }, { dx, dy } };
                for (int i = 0; i < (lasso ? 4 : 1); i++)
                    for (int st = 0; st <= 10; st++) {
                        const float *a = way[lasso ? i : 0], *b = way[lasso ? (i + 1) % 5 : 2];
                        pen.sx = mx + a[0] + (b[0] - a[0]) * st / 10; pen.sy = my + a[1] + (b[1] - a[1]) * st / 10; pen.touching = 1;
                        obj_pen();
                    }
                pen.touching = 0;
                obj_pen();
                break;
            }
            if (sscanf(e, "%d %f %f", &h, &dx, &dy) != 3) break;
            image_quad(&lay_obj[lay_active], q);
            if (h < 4) { x = q[2 * h]; y = q[2 * h + 1]; }
            else if (h >= 20 && h < 24) { x = (q[2 * (h - 20)] + q[2 * ((h - 19) & 3)]) * 0.5f; y = (q[2 * (h - 20) + 1] + q[2 * ((h - 19) & 3) + 1]) * 0.5f; }
            else if (h == 24) image_knob(q, zoom, &ax, &ay, &x, &y);
            else { x = (q[0] + q[2] + q[4] + q[6]) * 0.25f; y = (q[1] + q[3] + q[5] + q[7]) * 0.25f; }
            pen.sx = ps_x(x, y); pen.sy = ps_y(x, y); pen.touching = 1;
            obj_pen();
            printf("drag: took %d (asked %d)\n", og, h);
            pen.sx += dx * 0.5f; pen.sy += dy * 0.5f; obj_pen();
            pen.sx += dx * 0.5f; pen.sy += dy * 0.5f; obj_pen();
            pen.touching = 0;
            obj_pen();
        } while (0);
        return;
    }
    switch (c) {
    case '_': /* the pen taps a key of the layers panel: name, delete, up, down, numbered by the next digit */
        if (script[script_pos] && mode == MODE_DRAW && lpanel_open) {
            SDL_Rect q = lp_arect(script[script_pos++] - '0');
            lpanel_tap(q.x + q.w / 2, q.y + q.h / 2);
        }
        break;
    case '=': /* the pen taps in a list: the row of the library, or the place among the pages, numbered by the next digit from 0 */
        if (script[script_pos] && (mode == MODE_LIBRARY || mode == MODE_BOOK)) {
            ui_units(1);
            int n = script[script_pos++] - '0';
            int gx, gy;
            grid_box(n, 0, &gx, &gy);
            pen.sx = mode == MODE_LIBRARY ? W / 2 : gx + THUMB_W / 2;
            pen.sy = mode == MODE_LIBRARY ? ROW_Y + n * (ROW_H + ROW_GAP) + ROW_H / 2 : gy + THUMB_H / 2;
            if (pn_open && mode == MODE_BOOK) { /* the row of the book's settings instead */
                int has = sel_page < npages, ph = 84 + (has ? 8 : 6) * 56 + (has ? 34 : 14);
                pen.sx = W / 2;
                pen.sy = (H - 50 - ph) / 2 + 78 + n * 56 + (n >= 6 ? 20 : 0) + 20;
            }
            if (ex_open) { /* the row of the export window instead; 9 is a place beside the window */
                int ph = 84 + EX_KINDS * 56 + 14;
                pen.sx = n == 9 ? 20 : W / 2;
                pen.sy = n == 9 ? 20 : (H - 50 - ph) / 2 + 78 + n * 56 + 20;
            }
            ui_units(0);
            pen.sx *= ui_k; pen.sy *= ui_k;
            pen.touching = pen.in_range = 1; pen_sample();
            pen.touching = 0; pen_sample();
        }
        break;
    case '~': /* a tablet's side bar: the key at the place named by the next letter, a for the top one; o is the strip at its foot */
        if (bar_w && script[script_pos]) { bar_press(script[script_pos++] - 'a'); bar_release(); }
        break;
    case '`': /* a tablet is turned */
        if (bar_w) {
            int ow = H * PS, oh = (W + bar_w) * PS;
            SDL_SetWindowSize(SDL_RenderGetWindow(ren), ow, oh);
            screen_turn(ow, oh);
        }
        break;
    case '&': /* a tablet: two fingers on the picture, moved apart and to the side */
        if (bar_w) {
            SDL_Event e;
            SDL_zero(e);
            e.type = SDL_FINGERDOWN; e.tfinger.fingerId = 1; e.tfinger.x = 0.40f; e.tfinger.y = 0.5f; finger(&e);
            e.tfinger.fingerId = 2; e.tfinger.x = 0.50f; finger(&e);
            e.type = SDL_FINGERMOTION; e.tfinger.x = 0.70f; e.tfinger.y = 0.6f; finger(&e);
            e.type = SDL_FINGERUP; finger(&e);
            e.tfinger.fingerId = 1; e.tfinger.x = 0.40f; e.tfinger.y = 0.5f; finger(&e);
        }
        break;
    case 'U': button(SDL_CONTROLLER_BUTTON_DPAD_UP); break;
    case 'D': button(SDL_CONTROLLER_BUTTON_DPAD_DOWN); break;
    case 'L': button(SDL_CONTROLLER_BUTTON_DPAD_LEFT); break;
    case 'R': button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT); break;
    case 'A': button(SDL_CONTROLLER_BUTTON_A); break;
    case 'B': button(SDL_CONTROLLER_BUTTON_B); break;
    case 'X': button(SDL_CONTROLLER_BUTTON_X); break;
    case 'Y': button(SDL_CONTROLLER_BUTTON_Y); break;
    case 'E': button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER); break;
    case 'F': l2_press(); break;
    case 'C': top_button(0); break;
    case 'G': top_button(1); break;
    case '1': case '2': case '3': case '4': if (mode == MODE_DRAW) layer_new(c - '0'); break; /* a new object layer */
    case 'g': if (mode == MODE_DRAW) layer_new(OT_GUIDE); break;
    case '+': if (mode == MODE_DRAW) layer_new(OT_INK); break; /* a new layer to draw on */
    case '?': /* the pen taps the question mark: the help window opens, or closes */
        pen.sx = W - 20; pen.sy = 20;
        pen.touching = pen.in_range = 1; pen_sample();
        pen.touching = 0; pen_sample();
        break;
    case '/': /* the D-pad reads on in the help window */
        if (help_open) for (int i = 0; i < 4; i++) button(SDL_CONTROLLER_BUTTON_DPAD_DOWN);
        break;
    case ';': /* the pen taps a button under a selection on the Brick, numbered by the next digit */
        if (script[script_pos] && mode == MODE_DRAW && sel_active) {
            SDL_Rect q = sel_brect(script[script_pos++] - '0');
            pen.sx = q.x + q.w / 2; pen.sy = q.y + q.h / 2;
            pen.touching = pen.in_range = 1; pen_sample();
            pen.touching = 0; pen_sample();
        }
        break;
    case '[': case ':': if (mode == MODE_DRAW && sel_active) sel_flip(c == ':'); break; /* the selection mirrored: left-right, top-bottom */
    case ']': /* the mesh of the selection, two of its dots pulled */
        if (mode == MODE_DRAW && sel_active) {
            sel_distort = 2;
            sel_mesh[5][0] += 0.22f; sel_mesh[5][1] -= 0.12f;
            sel_mesh[10][0] -= 0.15f; sel_mesh[10][1] += 0.2f;
            sel_meshed = 1;
            sel_dirty = 1;
        }
        break;
    case '}': if (mode == MODE_DRAW) { view_turn(view_rot + 0.4f); need_present = 1; } break; /* the page is turned a little */
    case ')': if (mode == MODE_DRAW) { static int k; zoom *= 3.0f; view_cx = k ? 95 : 62; view_cy = k++ ? 150 : 70; rerender_pending = 1; need_present = 1; } break; /* a closer look: first at 62, 70 mm, then at 95, 150 */
    case '{': button(SDL_CONTROLLER_BUTTON_RIGHTSTICK); break;
    case '>': if (mode == MODE_DRAW && lay_type[lay_active]) obj_to_ink(lay_active); break; /* the object worked on becomes ink */
    case '|': /* the pen taps while a panel is open: 0 beside the panel, 1 on the second row of the layers, 2 on the third colour */
        if (script[script_pos] && mode == MODE_DRAW && (panel_open || lpanel_open)) {
            int ch = script[script_pos++], w = ch - '0';
            SDL_Rect q = w == 1 ? lp_rect(1) : swatch_rect(2);
            float x = w ? q.x + 40 : 4, y = w ? q.y + 12 : 4;
            /* and for the brushes of one's own: 3..9 their places, E the designer's button, A..J a setting a step on, a..j a step back, X throw away */
            if (panel_open && w >= 3 && w <= 9) { q = swatch_rect(PANEL_OWN + w - 3); x = q.x + 30; y = q.y + 30; }
            if (panel_open && ch == 'E') { q = bd_rect(-1); x = q.x + 30; y = q.y + 30; }
            if (panel_open && ch >= 'A' && ch <= 'J' && ch != 'E') { q = bd_rect(ch - 'A' + 1); x = q.x + q.w - 30; y = q.y + 20; }
            if (panel_open && ch == 'K') { q = bd_rect(OB_SCAT + 1); x = q.x + q.w - 30; y = q.y + 20; } /* (E is taken: K is the scatter) */
            if (panel_open && ch >= 'a' && ch <= 'j') { q = bd_rect(ch - 'a' + 1); x = q.x + 30; y = q.y + 20; }
            if (panel_open && ch == 'X') { q = bd_rect(BD_ROWS + 1); x = q.x + 30; y = q.y + 20; }
            pen_block = 0;
            if (panel_open) panel_tap(x, y); else lpanel_tap(x, y);
            need_present = 1;
        }
        break;
    case '#': if (mode == MODE_DRAW && lay_type[lay_active] == OT_3D) obj_text_done(lay_active, lay_obj[lay_active].text, 4, 11); break; /* a 3D helper's chosen letters in the typewriter font, italic */
    case '!': /* the text of the layer in the next font, and bold or italic in turn */
        if (mode == MODE_DRAW && (IS_TEXT(lay_type[lay_active]) || lay_type[lay_active] == OT_BUBBLE)) {
            static int st;
            Obj *o = &lay_obj[lay_active];
            obj_text_done(lay_active, o->text, o->size, (o->font / 3 * 3 + 3 + (st = (st + 1) % 3)) % LETTER_FONTS);
        }
        break;
    case '@': if (mode == MODE_TITLE) { SDL_Rect q = ed_rect(9); kb_tap(q.x + 20, q.y + 20); } break; /* the pen taps the last font of the text editor */
    case 'n': if (mode == MODE_DRAW) layer_new(OT_SOUND); break;
    case 'H': if (mode == MODE_DRAW) layer_new(OT_3D); break;
    case 'o': /* the pen turns a 3D helper's view: 70 pixels to the right, 30 down */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_3D) {
            const Obj *o = &lay_obj[lay_active];
            pen.sx = ps_x(o->x0 + (o->x1 - o->x0) * 0.1f, o->y0 + (o->y1 - o->y0) * 0.9f); pen.sy = ps_y(o->x0 + (o->x1 - o->x0) * 0.1f, o->y0 + (o->y1 - o->y0) * 0.9f); pen.touching = 1;
            obj_pen();
            pen.sx += 70; pen.sy += 30;
            obj_pen();
            pen.touching = 0;
            obj_pen();
        }
        break;
    case 'I': /* the mixer: shown, three colours painted across each other, smeared, one taken up and kept */
        if (mode == MODE_DRAW && panel_open && !panel_obj) {
            static const int col[3] = { 10, 13, 8 }; /* yellow, blue, red */
            mixer_on = 1;
            for (int k = 0; k < 3; k++) {
                panel_pick(col[k]);
                for (int i = 0; i <= 40; i++) mix_pen(40 + (k == 2 ? 110 : i * 5.5f), k == 0 ? 90 : k == 1 ? 130 + (i - 20) * 2.0f : 20 + i * 6.5f, 0.8f, i == 0);
            }
            mix_tool = 1;
            for (int i = 0; i <= 60; i++) mix_pen(60 + i * 3.0f, 110 + 30 * sinf(i * 0.5f), 0.8f, i == 0);
            mix_tool = 2;
            mix_pen(100, 105, 0.8f, 1);
            custom_add(pen_color);
            mix_pen(220, 110, 0.8f, 1);
            custom_add(pen_color);
            mix_tool = 0;
            pen_block = 0;
            printf("mixer: pen colour %06x, %d swatches\n", pen_color, custom_n);
        }
        break;
    case '0': if (mode == MODE_DRAW && lay_type[lay_active] == OT_3D) obj_text_done(lay_active, "BOOM\nZAP!", 4, -1); break; /* words for a 3D helper's letters */
    case 'M': case 'Q': case 'J': /* a 3D helper: letters (J); one more of the chosen body (M); solid or see-through (Q) */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_3D) { char sb[64]; obj_setting(lay_active, c == 'M' ? 9 : c == 'Q' ? 11 : 7, 1, sb, sizeof(sb)); }
        break;
    case 'p': case 'y': /* the pen taps camera buttons of a 3D helper: tilt and right (p), up and near (y) */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_3D) {
            for (int n = 0; n < 2; n++) {
                SDL_Rect q = h3_brect(c == 'p' ? (n ? 1 : 6) : (n ? 4 : 2));
                pen.sx = q.x + q.w / 2; pen.sy = q.y + q.h / 2; pen.touching = 1;
                obj_pen();
                pen.touching = 0;
                obj_pen();
            }
        }
        break;
    case 'x': /* the pen turns the last body of a 3D helper by its handle */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_3D && lay_obj[lay_active].nfr > 0) {
            const Obj *o = &lay_obj[lay_active];
            H3Cam cam;
            float x, y, mx, my;
            h3_cam(o, &cam);
            if (h3_turn_grip(&cam, o->fr[o->nfr - 1].xy, 0, 0, 0, zoom, &mx, &my, &x, &y)) {
                pen.sx = ps_x(x, y); pen.sy = ps_y(x, y); pen.touching = 1;
                obj_pen();
                printf("3d: took %d\n", og);
                pen.sx -= 30; pen.sy += 52; /* about a sixth of a turn, clockwise */
                obj_pen();
                { const float *t = lay_obj[lay_active].fr[lay_obj[lay_active].nfr - 1].xy; printf("3d: turned to %.3f %.3f %.3f %.3f\n", t[7], t[8], t[9], t[10]); }
                pen.touching = 0;
                obj_pen();
            }
        }
        break;
    case 'a': case 'i': /* the pen takes the last body of a 3D helper by the middle of its base (a), or by its handles (i) */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_3D && lay_obj[lay_active].nfr > 0) {
            static const float mv[4][2] = { { 90, -20 }, { 0, -60 }, { 40, 0 }, { -10, 30 } };
            for (int v = (c == 'a' ? 0 : 1); v <= (c == 'a' ? 0 : 3); v++) {
                const Obj *o = &lay_obj[lay_active];
                H3Cam cam;
                float p[3], x, y;
                h3_cam(o, &cam);
                h3_handle(o->fr[o->nfr - 1].xy, v, p);
                if (!h3_page(&cam, p, &x, &y)) continue;
                pen.sx = ps_x(x, y); pen.sy = ps_y(x, y); pen.touching = 1;
                obj_pen();
                printf("3d: took %d\n", og);
                pen.sx += mv[v][0]; pen.sy += mv[v][1];
                obj_pen();
                pen.touching = 0;
                obj_pen();
            }
        }
        break;
    case 'V': /* the pen takes the knob of a sound word's second letter and pulls it 60 pixels up */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_SOUND) {
            SLetter L[OBJ_TEXT_MAX];
            float w, h, x, y;
            if (sound_layout(&lay_obj[lay_active], L, &w, &h) > 1) {
                sound_knob(&lay_obj[lay_active], &L[1], &x, &y);
                pen.sx = ps_x(x, y); pen.sy = ps_y(x, y); pen.touching = 1;
                obj_pen();
                pen.sy -= 60; pen.sx += 45;
                obj_pen();
                pen.touching = 0;
                obj_pen();
                if (sound_layout(&lay_obj[lay_active], L, &w, &h) > 3) { /* and takes the fourth letter itself, down and right */
                    sound_mid(&lay_obj[lay_active], &L[3], &x, &y);
                    pen.sx = ps_x(x, y); pen.sy = ps_y(x, y); pen.touching = 1;
                    obj_pen();
                    pen.sx += 30; pen.sy += 40;
                    obj_pen();
                    pen.touching = 0;
                    obj_pen();
                }
            }
        }
        break;
    case 'v': /* a sound word's letters, each bigger than the one before */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_SOUND) {
            ohist_push(lay_active);
            for (int i = 0; i < 8; i++) sound_set(&lay_obj[lay_active], i, 0, 0.6f + 0.35f * i);
            obj_save(lay_active);
        }
        break;
    case 'e': case 'f': /* a round frame / a frame with round corners on the panels */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_PANELS) {
            ohist_push(lay_active);
            if (getenv("MANGADRAW_FLOAT")) { /* (to try them out: the two panels that float instead, the box with one corner pulled) */
                int two = atoi(getenv("MANGADRAW_FLOAT")) == 2; /* 2: a free panel and an oval with nothing in it */
                panels_add_float(&lay_obj[lay_active], c == 'e' ? (two ? FREE_BOX : FLOAT_BOX) : two ? FLOAT_OVAL_CLEAR : FLOAT_OVAL);
                float *t = lay_obj[lay_active].fr[pan_sel].xy;
                if (c == 'e') { for (int i = 0; i < 4; i++) { t[8 + 2 * i] -= 30; t[9 + 2 * i] -= 50; } t[12] += 25; t[13] += 30; }
                else { t[0] += 35; t[1] += 60; }
                obj_save(lay_active);
                break;
            }
            panels_add_ring(&lay_obj[lay_active], c == 'e' ? TAPE_ROUND : TAPE_ROUNDED);
            if (c == 'f') { float *t = lay_obj[lay_active].fr[pan_sel].xy; t[0] += 40; t[1] += 70; t[4] = 8; }
            else { float *t = lay_obj[lay_active].fr[pan_sel].xy; t[0] -= 35; t[1] -= 60; t[2] = 45; t[3] = 30; }
            obj_save(lay_active);
        }
        break;
    case 'k': case 'K': /* cut the panels: level, or slanted */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_PANELS) {
            ohist_push(lay_active);
            if (c == 'k') panels_add(&lay_obj[lay_active], 0, 120, 210, 122);
            else panels_add(&lay_obj[lay_active], 90, 0, 125, 121);
            obj_save(lay_active);
        }
        break;
    case 'T': if (mode == MODE_DRAW) obj_text_done(lay_active, "HELLO THERE! This is a test, isn't it?", lay_obj[lay_active].size, lay_obj[lay_active].font); break;
    case 'l': /* a longer text in a box 60 mm wide */
        if (mode == MODE_DRAW && lay_type[lay_active] == OT_TEXT) {
            Obj *o = &lay_obj[lay_active];
            float m = (o->x0 + o->x1) * 0.5f;
            o->x0 = m - 30; o->x1 = m + 30;
            obj_text_done(lay_active, "The rain had not stopped for three days when she finally found the door.\nIt was open.", 4, 0);
        }
        break;
    case 'N': if (mode == MODE_DRAW) obj_text_done(lay_active, "WHAT?!\nNO WAY...\nREALLY", 5, 1); break;
    case 'w': /* a wide tail, the text moved and turned */
        if (mode == MODE_DRAW && lay_type[lay_active]) {
            Obj *o = &lay_obj[lay_active];
            ohist_push(lay_active);
            o->tail = 0.45f; o->tdx = 4; o->tdy = -3; o->rot = -0.35f;
            obj_save(lay_active);
        }
        break;
    case 'm': /* move the object */
        if (mode == MODE_DRAW && lay_type[lay_active]) {
            Obj *o = &lay_obj[lay_active];
            ohist_push(lay_active);
            o->x0 += 28; o->x1 += 28; o->tx += 28; o->y0 += 52; o->y1 += 52; o->ty += 52;
            obj_save(lay_active);
        }
        break;
    case 's': case 'q': case 'j': /* the object's first / fourth / second setting, one step on */
        if (mode == MODE_DRAW && lay_type[lay_active]) { char sb[64]; obj_setting(lay_active, c == 's' ? 0 : c == 'q' ? 3 : 1, 1, sb, sizeof(sb)); }
        break;
    case '5': case '6': case '7': case '8': case '9': /* its third to seventh setting, one step on */
        if (mode == MODE_DRAW && lay_type[lay_active]) { char sb[64]; obj_setting(lay_active, c - '3', 1, sb, sizeof(sb)); }
        break;
    case 'h': pen_tone = (pen_tone + 1) % TONES; break; /* the next tone */
    case 'c': pen_color_set(pen_color == 0 ? 0xe02020 : pen_color == 0xe02020 ? 0xffffff : 0); break; /* black, red, white */
    case '<': /* the pen drags a handle of the blend that shows them (0 where it starts, 1 where it ends) a little way */
        if (script[script_pos] && mode == MODE_DRAW) {
            int k = script[script_pos++] - '0';
            const Stroke *gs = grad_stroke();
            if (gs) {
                float hx = k ? gs->gx1 : gs->gx0, hy = k ? gs->gy1 : gs->gy0;
                pen.sx = ps_x(hx, hy); pen.sy = ps_y(hx, hy);
                pen.touching = pen.in_range = 1; pen_sample();
                pen.sx += k ? 60 : -30; pen.sy += k ? -40 : 30; pen_sample();
                pen.touching = 0; pen_sample();
            }
        }
        break;
    case '*': /* the pen taps the icon of the second colour at the top of the drawing */
        if (mode == MODE_DRAW && sec_hud.w) {
            pen.sx = (sec_hud.x + sec_hud.w / 2) * hud_k; pen.sy = (sec_hud.y + sec_hud.h / 2) * hud_k;
            pen.touching = pen.in_range = 1; pen_sample();
            pen.touching = 0; pen_sample();
        }
        break;
    case '"': /* the pen taps "none" in the panel of the second colour */
        if (mode == MODE_DRAW && panel_open && panel_sec) {
            menu_units(1);
            SDL_Rect q = swatch_rect(PANEL_OWN);
            panel_tap(q.x + q.w / 2, q.y + q.h / 2);
            menu_units(0);
            pen_block = 0;
        }
        break;
    case ',': /* the pen is put down on the blend drawn last and stays there; ' lifts it again */
        if (mode == MODE_DRAW && tool_lasso)
            for (int i = nstrokes - 1; i >= 0; i--)
                if (strokes[i].fill && strokes[i].grad) {
                    float mx = 0, my = 0;
                    for (int k = 0; k < strokes[i].n; k++) { mx += strokes[i].pts[k].x; my += strokes[i].pts[k].y; }
                    mx /= strokes[i].n; my /= strokes[i].n;
                    pen.sx = ps_x(mx, my); pen.sy = ps_y(mx, my);
                    pen.touching = pen.in_range = 1; pen_sample();
                    break;
                }
        break;
    case '\'': pen.touching = 0; pen_sample(); break;
    case '\\': /* the handles are put away, and asked for again by the place of the blend drawn last */
        if (mode == MODE_DRAW && tool_lasso)
            for (int i = nstrokes - 1; i >= 0; i--)
                if (strokes[i].fill && strokes[i].grad) {
                    float mx = 0, my = 0;
                    for (int k = 0; k < strokes[i].n; k++) { mx += strokes[i].pts[k].x; my += strokes[i].pts[k].y; }
                    grad_end();
                    printf("pick: %d\n", grad_pick(mx / strokes[i].n, my / strokes[i].n));
                    break;
                }
        break;
    case 't': /* turn, enlarge and shift the selection box */
    case 'd': /* pull one corner of it away */
        if (mode == MODE_DRAW && sel_active) {
            if (c == 'd') { sel_p[2][0] += 30; sel_p[2][1] += 45; }
            else {
                float cx = 0, cy = 0, co = cosf(0.5f) * 0.7f, si = sinf(0.5f) * 0.7f;
                for (int i = 0; i < 4; i++) { cx += sel_p[i][0] * 0.25f; cy += sel_p[i][1] * 0.25f; }
                for (int i = 0; i < 4; i++) {
                    float rx = sel_p[i][0] - cx, ry = sel_p[i][1] - cy;
                    sel_p[i][0] = cx + rx * co - ry * si + 5;
                    sel_p[i][1] = cy + rx * si + ry * co + 95;
                }
            }
            sel_dirty = 1;
        }
        break;
    case 'O': /* a lasso outline: a wobbly blob, further down each time */
        if (mode == MODE_DRAW && tool_select) { /* an outline around the upper part of the page */
            for (int i = 0; i < 60; i++) {
                float t = i / 60.0f * 6.2831853f;
                lasso_add((Pt){ 105 + 85 * cosf(t), 95 + 62 * sinf(t), 1 });
            }
            select_finish();
        } else if (mode == MODE_DRAW && (tool_lasso || ERASE_LASSO)) {
            static int ok;
            for (int i = 0; i < 120; i++) {
                float t = i / 120.0f * 6.2831853f, r = 32 + 9 * sinf(t * 5);
                lasso_add((Pt){ 80 + 30 * ok + r * cosf(t), 90 + 45 * ok + r * sinf(t), 1 });
            }
            lasso_finish();
            ok++;
        }
        break;
    case '(': /* a small lasso that cuts through what is drawn in the upper part of the page */
        if (mode == MODE_DRAW && tool_select) {
            for (int i = 0; i < 80; i++) {
                float t = i / 80.0f * 6.2831853f;
                lasso_add((Pt){ 92 + 26 * cosf(t), 96 + 22 * sinf(t), 1 });
            }
            select_finish();
        }
        break;
    case 'z': if (mode == MODE_DRAW) { zoom *= 3; view_cx = 110; view_cy = 150; view_clamp(); } break;
    case 'u': undo_tap(0); break; /* the pen taps the undo / the redo icon */
    case 'r': if (mode == MODE_LIBRARY || mode == MODE_BOOK) button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER); else undo_tap(1); break; /* (in the lists: R1, the export window) */
    case '$': { /* the next way the pen draws; with MANGADRAW_PEN ("x y", more pairs: one each time) the pen taps there instead */
        static const char *at;
        float x, y;
        int used = 0;
        if (!at) at = getenv("MANGADRAW_PEN");
        if (!at) { if (mode == MODE_DRAW) { stroke_finish(); pen_variant_next(); } break; }
        if (sscanf(at, "%f %f%n", &x, &y, &used) == 2) {
            at += used;
            pen.sx = x; pen.sy = y;
            pen.touching = pen.in_range = 1; pen.p = 0.5f; pen_sample();
            pen.touching = 0; pen_sample();
        }
        break;
    }
    case '%': /* a shaky hand: a slanted line and a quarter circle with jitter, lower each time */
        if (mode == MODE_DRAW) {
            static int sk;
            unsigned rs = 12345;
            cur = stroke_begin();
            cur->layer = lay_active;
            cur->width = pen_sizes[pen_size_i];
            cur->opacity = 1;
            cur->color = pen_color;
            cur->brush = pen_brush;
            for (int i = 0; i <= 160; i++) {
                float t = i / 160.0f, jx, jy;
                rs = rs * 1664525u + 1013904223u; jx = ((rs >> 16) & 255) / 255.0f - 0.5f;
                rs = rs * 1664525u + 1013904223u; jy = ((rs >> 16) & 255) / 255.0f - 0.5f;
                Pt pt = { 40 + 130 * t + jx * 1.6f, 60 + 70 * sk + (t < 0.5f ? 30 * t : 15 + 40 * sinf((t - 0.5f) * 3.14159f)) + jy * 1.6f,
                          pen_fine ? 1 : 0.5f + 0.4f * sinf(t * 3.14159f) + jx * 0.3f };
                stroke_add(cur, pt);
                draw_segment(cur->pts[i ? i - 1 : 0], pt, cur);
            }
            stroke_finish();
            sk++;
        }
        break;
    case '^': /* a curve that the pen then holds: it turns into a straight line, and its end is moved further */
        if (mode == MODE_DRAW) {
            static int lk;
            cur = stroke_begin();
            cur->layer = lay_active;
            cur->width = pen_sizes[pen_size_i];
            cur->opacity = 1;
            cur->color = pen_color;
            cur->brush = pen_brush;
            for (int i = 0; i <= 80; i++) {
                float t = i / 80.0f;
                Pt pt = { 40 + 100 * t, 200 + 20 * lk + 25 * sinf(t * 6.28f), 0.3f + 0.6f * t };
                stroke_add(cur, pt);
                draw_segment(cur->pts[i ? i - 1 : 0], pt, cur);
            }
            if (lk > 2) { /* from the fourth on: rough closed shapes, held: a circle, an oval, a rectangle, a triangle, a tilted rectangle; every second one is made larger */
                int kind = (lk - 3) % 7, big = ((lk - 3) / 7) & 1;
                float ox = 26 + 27 * kind, oy = 50 + 45 * ((lk - 3) / 7), ex = 0, ey = 0;
                live_erase();
                cur->n = 0;
                for (int i = 0; i <= 90; i++) {
                    float t = i / 88.0f, wob = 1 + 0.06f * sinf(t * 31), px, py;
                    if (kind == 0) { px = 14 * wob * cosf(t * 6.2832f); py = 13 * wob * sinf(t * 6.2832f); }
                    else if (kind == 1) { float u = 16 * wob * cosf(t * 6.2832f), v = 8 * wob * sinf(t * 6.2832f); px = u * 0.8f - v * 0.6f; py = u * 0.6f + v * 0.8f; }
                    else if (kind >= 5) { /* eight corners, and eleven that lie unevenly */
                        int sides = kind == 5 ? 8 : 11;
                        float f = (t > 1 ? 1 : t) * sides;
                        int e = (int)f >= sides ? sides - 1 : (int)f;
                        float g = f - e, r0 = kind == 5 ? 14 : 12 + 4 * (e & 1), r1 = kind == 5 ? 14 : 12 + 4 * ((e + 1) % sides & 1);
                        float a0 = e * 6.2832f / sides, a1 = (e + 1) * 6.2832f / sides;
                        px = r0 * cosf(a0) * (1 - g) + r1 * cosf(a1) * g + 0.4f * sinf(t * 40);
                        py = r0 * sinf(a0) * (1 - g) + r1 * sinf(a1) * g + 0.4f * cosf(t * 33);
                    } else {
                        static const float rq[3][5][2] = { { { -15, -9 }, { 14, -10 }, { 15, 10 }, { -14, 9 }, { -15, -9 } },
                                                           { { 0, -14 }, { 15, 11 }, { -14, 12 }, { 0, -14 }, { 0, -14 } },
                                                           { { -12, -2 }, { 4, -13 }, { 12, -1 }, { -4, 10 }, { -12, -2 } } };
                        int sides = kind == 3 ? 3 : 4;
                        float f = (t > 1 ? 1 : t) * sides;
                        int e = (int)f >= sides ? sides - 1 : (int)f;
                        float g = f - e;
                        px = rq[kind - 2][e][0] + (rq[kind - 2][e + 1][0] - rq[kind - 2][e][0]) * g + 0.7f * sinf(t * 40);
                        py = rq[kind - 2][e][1] + (rq[kind - 2][e + 1][1] - rq[kind - 2][e][1]) * g + 0.7f * cosf(t * 33);
                    }
                    Pt pt = { ox + px * 0.8f, oy + py * 0.8f, 0.5f };
                    stroke_add(cur, pt);
                    draw_segment(cur->pts[i ? i - 1 : 0], pt, cur);
                    ex = pt.x; ey = pt.y;
                }
                int made = getenv("MANGADRAW_SHAPE_RAW") ? 0 : shape_begin(ex, ey); /* (or left as drawn, to see what went in) */
                printf("shape %d: %s\n", kind, !made ? "none" : shape_kind == 1 ? (shape_a == shape_b ? "circle" : "oval") : "sides");
                if (made && shape_kind == 2) printf("  %d corners\n", shape_n);
                if (made && big) shape_to(shape_cx + (ex - shape_cx) * 1.3f, shape_cy + (ey - shape_cy) * 1.3f);
            } else {
            if (lk) { line_begin(140, 200 + 20 * lk); line_to(165, 235 + 20 * lk); }
            if (lk > 1) { curve_begin(165, 235 + 20 * lk); curve_to(175, 195 + 20 * lk); }
            }
            stroke_finish();
            lk++;
        }
        break;
    case 'P': /* a line that crosses itself and the other test lines */
        if (mode == MODE_DRAW) {
            static int pk;
            cur = stroke_begin();
            cur->layer = lay_active;
            cur->width = pen_sizes[pen_size_i];
            cur->opacity = pen_opacities[pen_opacity_i];
            cur->color = pen_color;
            cur->tone_pitch = tones[pen_tone][0];
            cur->tone_density = tones[pen_tone][1];
            cur->brush = pen_brush;
            for (int i = 0; i <= 200; i++) {
                float t = i / 200.0f * 6.2831853f * 1.5f;
                Pt pt = { 105 + 14 * pk + 45 * cosf(t), 110 + 30 * pk + 60 * sinf(t * 2), 1 };
                stroke_add(cur, pt);
                draw_segment(cur->pts[i ? i - 1 : 0], pt, cur);
            }
            stroke_finish();
            pk++;
        }
        break;
    case 'Z': /* rub the eraser down the page, a little further right each time */
        if (mode == MODE_DRAW) {
            static int z;
            Pt q[3] = { { 70 + 40 * z, 20, 0.05f }, { 80 + 40 * z, 150, 1 }, { 60 + 40 * z, 290, 0.3f } };
            cur = stroke_begin();
            cur->layer = lay_active;
            cur->erase_r = ERASE_R_MM;
            for (int i = 0; i < 3; i++) {
                stroke_add(cur, q[i]);
                draw_segment(q[i ? i - 1 : 0], q[i], cur);
            }
            stroke_finish();
            z++;
        }
        break;
    case 'W': /* the eraser that takes whole strokes, drawn down the page at x = 60 mm, then lifted */
        if (mode == MODE_DRAW && tool_erase && erase_whole == 1) {
            for (float y = 30; y < 130; y += 0.5f) whole_at(60, y);
            whole_end();
        }
        break;
    case 'b': { static int j; pen_brush = panel_brush_id(j = (j + 1) % PANEL_BRUSHES); } break; /* the next brush of the panel */
    case 'S':
        if (mode == MODE_DRAW) {
            static int k;
            cur = stroke_begin();
            cur->layer = lay_active;
            cur->width = pen_sizes[pen_size_i];
            cur->opacity = pen_opacities[pen_opacity_i];
            cur->color = pen_color;
            cur->tone_pitch = tones[pen_tone][0];
            cur->tone_density = tones[pen_tone][1];
            cur->brush = pen_brush;
            for (int i = 0; i <= 150; i++) {
                float t = i / 150.0f;
                Pt pt = { 30 + 150 * t, 50 + 40 * (k % 6) + 20 * sinf(t * 7 + k), 0.05f + 0.95f * sinf(t * 3.14159f) };
                stroke_add(cur, pt);
                if (i) draw_segment(cur->pts[i - 1], pt, cur);
            }
            stroke_finish();
            k++;
        }
        break;
    case '-': /* a test line down the page, across the lines of S; each one 35 mm further right */
        if (mode == MODE_DRAW) {
            static int k;
            cur = stroke_begin();
            cur->layer = lay_active;
            cur->width = pen_sizes[pen_size_i];
            cur->opacity = pen_opacities[pen_opacity_i];
            cur->color = pen_color;
            cur->brush = pen_brush;
            for (int i = 0; i <= 120; i++) {
                float t = i / 120.0f;
                Pt pt = { 55 + 35 * (k % 4) + 6 * sinf(t * 9), 25 + 170 * t, 1.0f };
                stroke_add(cur, pt);
                if (i) draw_segment(cur->pts[i - 1], pt, cur);
            }
            stroke_finish();
            k++;
        }
        break;
    default: break;
    }
    shot_pending = 1;
    ui_dirty = 1;
    need_present = 1;
}

/* a tablet: the measures of the screen, for a picture of ow x oh pixels */
static void screen_fit(int ow, int oh)
{
    W = ow / PS - bar_w;
    H = oh / PS;
    ui_k = W < 1000 ? W / 1000.0f : 1;       /* upright: the lists and the keyboard are made to fit its width */
    menu_k = 0.62f;
    menu_vw = menu_vh = 0;
    if (W < 1000) { menu_vw = 1024; menu_vh = 768; menu_k = (W - 8) / 1024.0f; if (menu_k > 0.62f) menu_k = 0.62f; }
}

/* a tablet was turned (or its window has another size): everything is laid out afresh */
static void screen_turn(int ow, int oh)
{
    if (!bar_w || ow < 200 || oh < 200) return;
    if (ow / PS - bar_w == W && oh / PS == H) return;
    int cw = (ow / PS - bar_w + 2 * margin) * PS, ch = (oh / PS + 2 * margin) * PS;
    if ((size_t)cw * ch > canvas_px || cw > MAX_CW) return; /* no room for that: it stays as it is */
    stroke_finish();
    job_drain();
    int fitted = zoom == zoom_fit;
    float rel = zoom / zoom_fit;
    screen_fit(ow, oh);
    CW = cw;
    CH = ch;
    SDL_Texture *t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, CW, CH);
    if (t) { SDL_DestroyTexture(tex); tex = t; }
    float zx = W / PAGE_W_MM, zy = H / PAGE_H_MM;
    zoom_fit = (zx < zy ? zx : zy) * 0.95f;
    zoom = fitted ? zoom_fit : zoom_fit * rel;
    view_clamp();
    base_valid = 0;
    live_reset();
    memset(cur_cov, 0, canvas_px);
    cc_x0 = CW; cc_y0 = CH; cc_x1 = 0; cc_y1 = 0;
    for (int i = 0; i < MAX_BUFS; i++) {
        if (layers[i]) memset(layers[i], 0, canvas_px * 4);
        if (back_layers[i]) memset(back_layers[i], 0, canvas_px * 4);
    }
    shown.zoom = -1; /* the picture is made afresh */
    rerender_pending = 1;
    dirty_all();
    app_view();
    ui_dirty = 1;
    need_present = 1;
    printf("screen turned: %dx%d\n", W, H);
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--test") == 0) return self_test(argv[2]);
    if (argc == 3 && strcmp(argv[1], "--qr") == 0) { /* print a QR code as text, to check it */
        if (!qr_make(argv[2])) return 1;
        for (int y = 0; y < QR_N; y++) {
            for (int x = 0; x < QR_N; x++) putchar(qr[y][x] ? '#' : '.');
            putchar('\n');
        }
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--bench") == 0) return bench();
    if (argc == 2 && strcmp(argv[1], "--bench3d") == 0) { /* how long the lines of a full 3D helper take, see-through and solid */
        static Obj o;
        o.x0 = 20; o.x1 = 190; o.y0 = 40; o.y1 = 250; o.line = 0.2f; o.rot = 0.6f; o.tail = 0.45f; o.tdx = 500; o.font = 1;
        h3_add(&o, H3_FLOOR);
        for (int i = 0; i < 12; i++) {
            int at = h3_add(&o, i < 4 ? H3_CUBE : i < 6 ? H3_CYL : i < 8 ? H3_BALL : H3_FIGURE);
            o.fr[at].xy[0] = -120 + (i % 4) * 80; o.fr[at].xy[2] = -100 + (i / 4) * 90;
        }
        for (int st = 0; st < 3; st++)
            for (int hide = 0; hide < 2; hide++) {
                o.style = st; H3_X(&o)[5] = (float)hide;
                Uint64 t0 = SDL_GetPerformanceCounter();
                for (int r = 0; r < 20; r++) { nsegs = 0; h3_segs(&o); }
                printf("camera %d %s: %.2f ms, %d pieces\n", st, hide ? "solid" : "see-through",
                       (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency() / 20, nsegs);
            }
        return 0;
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    if (getenv("MANGADRAW_DATA")) snprintf(data_dir, sizeof(data_dir), "%s", getenv("MANGADRAW_DATA"));
    script = getenv("MANGADRAW_KEYS");
    shot_prefix = getenv("MANGADRAW_SHOT");

#ifdef __ANDROID__
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight Portrait PortraitUpsideDown"); /* whichever way it is held */
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0"); /* fingers are fingers, not a mouse */
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_DisplayMode dm;
    int tablet = 0, tw = 0, th = 0, full_lng = 0, full_sht = 0;
    Uint32 wflags = SDL_WINDOW_SHOWN;
    const char *tab = getenv("MANGADRAW_TABLET"); /* for trying a tablet's screen on a computer: its size in pixels, "2200x1440" */
#ifdef __ANDROID__
    tablet = 1;
    wflags |= SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE; /* resizable: it may be held any way */
    {
        const char *ext = SDL_AndroidGetExternalStoragePath(); /* the program's own folder, which a computer can read too */
        if (ext) snprintf(data_dir, sizeof(data_dir), "%s/MangaDraw", ext);
        mkdir(data_dir, 0755);
        store_begin();
    }
#else
    if (getenv("MANGADRAW_STORE")) { mkdir(data_dir, 0755); store_begin(); }
    else store_mend(); /* not a tablet: the books stay where they are, and nothing is asked */
#endif
    if (tab && sscanf(tab, "%dx%d", &tw, &th) == 2 && tw > 0 && th > 0) { tablet = 1; W = tw; H = th; }
    else if (SDL_GetCurrentDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0 && !script) { W = dm.w; H = dm.h; }
    SDL_Window *win = SDL_CreateWindow("MangaDraw", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, W, H, wflags);
    if (!win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 1; }
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
    if (!ren) { fprintf(stderr, "renderer: %s\n", SDL_GetError()); return 1; }
    if (tablet) {
        int ow = W, oh = H;
#ifdef __ANDROID__
        SDL_PumpEvents();
        SDL_GetRendererOutputSize(ren, &ow, &oh);
#endif
        /* as many of the screen's pixels to a unit as leave about the Brick's screen beside the bar */
        int lng = ow > oh ? ow : oh, sht = ow > oh ? oh : ow; /* the same whichever way it is held */
        {   /* The picture may be smaller than the screen for a moment (opened from Android's installer after an
               update, the strips of the system still taking room): measured by that, a screen of 1440 pixels across
               came out as one pixel to a unit instead of two, and everything stood small and far apart until the
               program was started again. So it is the screen itself that is measured, with a little to spare. */
            SDL_DisplayMode full;
            if (!tab && SDL_GetDesktopDisplayMode(0, &full) == 0 && full.w > 0 && full.h > 0) {
                int fl = full.w > full.h ? full.w : full.h, fs = full.w > full.h ? full.h : full.w;
                if (fl > lng) lng = fl;
                if (fs > sht) sht = fs;
            }
            full_lng = lng; full_sht = sht;
        }
        PS = (lng + lng / 20) / 1000 < (sht + sht / 20) / 700 ? (lng + lng / 20) / 1000 : (sht + sht / 20) / 700;
        if (PS < 1) PS = 1;
        /* the bar is as wide as its keys are high (see bar_step), with a small margin at each side */
        bar_w = (sht / PS - BAR_GRIP) / BAR_SLOTS + 10;
        if (bar_w > BAR_W) bar_w = BAR_W;
        hud_k = 0.7f;
        hud_top = 49; /* 34 of the screen's units down: below the strip the tablet keeps */
        num_y = hud_top;
        hk = 0.5f;
        screen_fit(ow, oh);
        mkdir(data_dir, 0755);
        bar_side_load();
        app_view();
    }
    SDL_RendererInfo info;
    if (SDL_GetRendererInfo(ren, &info) == 0) printf("screen %dx%d (x%d), renderer %s\n", W, H, PS, info.name);
    SDL_ShowCursor(SDL_DISABLE);

    /* The display cycles through several buffers that start out holding
       leftover memory. Fill all of them right away so no garbage is shown. */
    for (int i = 0; i < 4; i++) {
        SDL_SetRenderDrawColor(ren, 0x2b, 0x2b, 0x2b, 255);
        SDL_RenderClear(ren);
        SDL_RenderPresent(ren);
    }

    const char *fonts[] = { "/usr/trimui/res/regular.ttf", "/System/Library/Fonts/Supplemental/Arial.ttf",
                            "/System/Library/Fonts/Helvetica.ttc" };
    const char *own = "/mnt/SDCARD/Apps/Mangaka/"; /* where the fonts are that come with the program */
#ifdef __ANDROID__
    static char ui_font[500];
    assets_unpack();
    own = asset_dir;
    snprintf(ui_font, sizeof(ui_font), "%sLiberationSans-Regular.ttf", asset_dir);
    fonts[0] = ui_font;
#endif
    if (TTF_Init() != 0) printf("TTF_Init: %s\n", TTF_GetError());
    for (int i = 0; i < 3 && !font_big; i++) {
        font_big = TTF_OpenFont(fonts[i], 34 * PS);
        font_small = TTF_OpenFont(fonts[i], 22 * PS);
        if (font_big) snprintf(font_path, sizeof(font_path), "%s", fonts[i]);
    }
    /* the lettering of bubbles and texts has a font of its own, which comes with the program */
    const char *ldir[] = { own, "", "app/" }, **lname = letter_file;
    for (int k = 0; k < LETTER_FILES; k++)
        for (int d = 0; d < 3 && !letter_font[k][0]; d++) {
            char path[256];
            snprintf(path, sizeof(path), "%s%s", ldir[d], lname[k]);
            TTF_Font *t = TTF_OpenFont(path, 24);
            if (!t) continue;
            TTF_CloseFont(t);
            snprintf(letter_font[k], sizeof(letter_font[k]), "%s", path);
            printf("lettering font: %s\n", path);
    }
    if (!font_big || !font_small) printf("no font found: the library will have no text\n");

    margin = tablet ? 96 : CANVAS_MARGIN; /* a tablet's picture is large as it is */
    CW = (W + 2 * margin) * PS;
    CH = (H + 2 * margin) * PS;
    if (tablet) { /* turned, the picture is about as large the other way round */
        size_t other = (size_t)((H - bar_w + 2 * margin) * PS) * (size_t)((W + bar_w + 2 * margin) * PS);
        canvas_px = (size_t)CW * CH > other ? (size_t)CW * CH : other;
        if (full_lng) { /* and room for the whole screen, should the picture have started smaller than it */
            size_t a = (size_t)((full_lng / PS - bar_w + 2 * margin) * PS) * (size_t)((full_sht / PS + 2 * margin) * PS);
            size_t b = (size_t)((full_sht / PS - bar_w + 2 * margin) * PS) * (size_t)((full_lng / PS + 2 * margin) * PS);
            if (a > canvas_px) canvas_px = a;
            if (b > canvas_px) canvas_px = b;
        }
        canvas_px += (size_t)MAX_CW * 64;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1"); /* smooth scaling while zooming */
    tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, CW, CH);
    if (!tex || !buffers_alloc()) { fprintf(stderr, "texture: %s\n", SDL_GetError()); return 1; }

    pad_open();
    view_reset();
    dirty_reset();
    mkdir(data_dir, 0755);
    library_scan();
    printf("library: %s, %d books\n", data_dir, nbooks);
    fflush(stdout);

    Uint32 last = SDL_GetTicks();
    int ui_frames = 6; /* draw the first screen into every display buffer */
#ifdef __ANDROID__
    stylus_ready = 1;
#endif

    page_view_load();
    while (!quit_flag) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) quit_flag = 1;
            if (bar_w) { /* a tablet: fingers, its pen, and the program being put aside and taken up again */
                if (e.type == SDL_FINGERDOWN || e.type == SDL_FINGERMOTION || e.type == SDL_FINGERUP) finger(&e);
                if (e.type == SDL_USEREVENT) {
                    uintptr_t xy = (uintptr_t)e.user.data1, pb = (uintptr_t)e.user.data2;
                    Uint32 xb = (Uint32)xy, yb = (Uint32)((uint64_t)xy >> 32), pp = (Uint32)pb;
                    float x, y, p;
                    memcpy(&x, &xb, 4); memcpy(&y, &yb, 4); memcpy(&p, &pp, 4);
                    stylus(e.user.code, x, y, p);
                }
                if (e.type == SDL_APP_WILLENTERBACKGROUND) { stroke_finish(); if (panel_open) mix_save(); }
                if (e.type == SDL_APP_TERMINATING) quit_flag = 1;
                if (e.type == SDL_APP_DIDENTERFOREGROUND || e.type == SDL_WINDOWEVENT || e.type == SDL_RENDER_TARGETS_RESET) {
                    int ow, oh;
                    if (SDL_GetRendererOutputSize(ren, &ow, &oh) == 0) screen_turn(ow, oh);
                    app_view(); /* everything is shown afresh */
                    if (mode == MODE_DRAW) { dirty_all(); startup_frames = 3; }
                    ui_frames = 3;
                    need_present = 1;
                }
                if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_AC_BACK) bar_do(BK_B);
            }
            if (e.type == SDL_CONTROLLERBUTTONDOWN) button(physical_button(e.cbutton.button));
            if (e.type == SDL_CONTROLLERAXISMOTION && e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) {
                /* the second left shoulder button (L2) reports as a trigger: act once per press */
                static int l2_down;
                if (!l2_down && e.caxis.value > 16000) { l2_down = 1; l2_press(); }
                else if (l2_down && e.caxis.value < 8000) l2_down = 0;
            }
            if (e.type == SDL_CONTROLLERAXISMOTION && e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
                static int r2_down; /* R2: in the layers panel, the layer one step down */
                if (!r2_down && e.caxis.value > 16000) { r2_down = 1; redo_button(); }
                else if (r2_down && e.caxis.value < 8000) r2_down = 0;
            }
            if (e.type == SDL_KEYDOWN) { /* keyboard, for running on a computer */
                switch (e.key.keysym.sym) {
                case SDLK_UP: button(SDL_CONTROLLER_BUTTON_DPAD_UP); break;
                case SDLK_DOWN: button(SDL_CONTROLLER_BUTTON_DPAD_DOWN); break;
                case SDLK_LEFT: button(SDL_CONTROLLER_BUTTON_DPAD_LEFT); break;
                case SDLK_RIGHT: button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT); break;
                case SDLK_RETURN: button(SDL_CONTROLLER_BUTTON_A); break;
                case SDLK_BACKSPACE: button(SDL_CONTROLLER_BUTTON_B); break;
                case SDLK_x: button(SDL_CONTROLLER_BUTTON_X); break;
                case SDLK_e: button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER); break;
                case SDLK_f: l2_press(); break;
                case SDLK_c: top_button(0); break;
                case SDLK_g: top_button(1); break;
                case SDLK_ESCAPE: quit_flag = 1; break;
                default: break;
                }
            }
        }
        /* fallback way out: START + SELECT together */
        if (pad && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START) &&
            SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK))
            quit_flag = 1;

        fkeys_poll();
        if (bar_w) bar_tick();
        if (script) {
            if (!script[script_pos]) break;
            script_step();
        }

        Uint32 now = SDL_GetTicks();
        float dt = (now - last) / 1000.0f;
        if (dt > 0.1f) dt = 0.1f;
        last = now;

        if (mode == MODE_DRAW) {
            image_tick(); /* a picture that was picked is taken in */
            gp_tick();
            draw_frame(dt);
            continue;
        }

        /* library or book: nothing moves, so only redraw after a change */
        if ((mode == MODE_LIBRARY || mode == MODE_BOOK) && stick_nav()) { ui_dirty = 1; input_tick = now; }
        /* a small picture takes a while to make, and nothing else happens meanwhile: none is begun while the user
           taps or presses, nor before what they did is shown */
        int at_rest = !ui_dirty && !pen.touching && SDL_TICKS_PASSED(now, input_tick + 400);
        if (mode == MODE_BOOK && thumb_make_next(at_rest)) ui_dirty = 1;
        if (mode == MODE_LIBRARY && lib_thumb_make_next(at_rest)) ui_dirty = 1;
        if (mode == MODE_LINK && link_tick()) ui_dirty = 1;
        if (mode == MODE_READ && read_tick(dt)) ui_dirty = 1;
        if (mode == MODE_LIBRARY && up_tick()) ui_dirty = 1;
        if (mode == MODE_LIBRARY && rs_tick()) ui_dirty = 1;
        if (mode == MODE_LIBRARY && store_tick()) ui_dirty = 1;
        {   /* keep reading the pen so nothing piles up; on the title screen it moves a pointer */
            static float px, py;
            static int pr;
            pen_poll();
            if ((mode == MODE_TITLE || (!bar_w && mode != MODE_LINK)) && (pen.sx != px || pen.sy != py || pen.in_range != pr)) ui_dirty = 1;
            px = pen.sx; py = pen.sy; pr = pen.in_range;
        }
        if (ui_frames > 0) { ui_frames--; ui_dirty = 1; }
        if (ui_dirty) {
            ui_draw();
            list_pointer();
            present();
            ui_dirty = 0;
        } else {
            SDL_Delay(10);
        }
    }

    if (mode == MODE_DRAW) page_leave();
    printf("exit\n");
    SDL_Quit();
#ifndef __ANDROID__
    if (up_restart) { /* a newer version has taken this one's place: on with that one */
        char prog[700];
        snprintf(prog, sizeof(prog), "%s/mangadraw", up_dir());
        fflush(stdout);
        unsetenv("MANGADRAW_VERSION"); /* (what was set to try it out is not for the new one) */
        unsetenv("MANGADRAW_UPDATE_FROM");
        if (!getenv("MANGADRAW_UPDATE")) execl(prog, prog, (char *)NULL);
    }
#endif
    return 0;
}
