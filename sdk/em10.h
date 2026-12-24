/* E-M10 homebrew plugin interface, API version 8 (versions 1 to 7 still load).
 *
 * A plugin is a .EMP file in C:\PLUGINS\. The loader in the firmware finds
 * every one there when the card is mounted, in file name order, reads its
 * name, logo and compatible firmware (struct em_info, from plugin.toml),
 * relocates it into the plugin arena and calls em_main(api, self) once;
 * em_main fills *self and returns 0. A plugin that is switched off, made for
 * other firmware or damaged is not run.
 *
 * The three cores do not share caches. Code and .rodata are mapped through
 * the cached view (0x6xxxxxxx/0x7xxxxxxx); .data, .bss and everything
 * api->alloc returns through the uncached view (0xAxxxxxxx/0xBxxxxxxx),
 * because the menu runs on one core and the capture callbacks on another.
 * EM_CACHED gives the cached view of an uncached pointer: only use it for
 * memory that one task alone reads and writes (a per-capture lookup table).
 *
 * Build with -mno-am33: the camera's MN103S core has no AM33 registers or
 * instructions, and the emulator would run them anyway. */
#ifndef EM10_H
#define EM10_H

typedef unsigned char u8;
typedef signed char s8;
typedef unsigned short u16;
typedef signed short s16;
typedef unsigned int u32;
typedef signed int s32;

#define EM_API_VERSION 8

#ifdef __mn10300__
#define EM_CACHED(p) ((void *)((u32)(p) >> 30 == 2 ? (u32)(p) - 0x40000000u : (u32)(p)))
#define EM_UNCACHED(p) ((void *)((u32)(p) >> 30 == 1 ? (u32)(p) + 0x40000000u : (u32)(p)))
#else
#define EM_CACHED(p) ((void *)(p))
#define EM_UNCACHED(p) ((void *)(p))
#endif

typedef struct em_file em_file;

/* What a .EMP says about itself, from its plugin.toml. It is the first
 * EM_INFO_SIZE bytes of the text segment (sdk/plugin.ld keeps them free,
 * sdk/emp.py fills them in), so with the 32-byte header it is the first 7
 * sectors of the file and the loader reads it without the rest. Strings are
 * ASCII and end in a NUL. */
#define EM_INFO_SIZE 3552
#define EM_LOGO_CARD 46         /* pixels, in the list */
#define EM_LOGO_PANEL 60        /* in the plugin's panel */
struct em_info {
	u32 crc;                /* CRC-32 of the whole file with this word 0 */
	u16 version;            /* of this struct: 1 */
	u16 flags;              /* EM_INFO_OFF: not loaded until switched on */
	char id[12];            /* up to 8 characters: the SETTINGS.TXT key */
	char name[20];          /* up to 16 */
	char ver[12];
	char author[24];
	char firmware[4][16];   /* what it runs on, "E-M10 1.4" */
	char desc[160];
	u32 uses;               /* EM_USE_* */
	u32 colors[16];         /* 0xRRGGBB; 0 is transparent */
	u8 logo_card[EM_LOGO_CARD * EM_LOGO_CARD / 2 + 2];   /* 4 bits a pixel, left one low */
	u8 logo_panel[EM_LOGO_PANEL * EM_LOGO_PANEL / 2];
	u8 reserved[324];
};
#define EM_INFO_OFF 1

/* what only one plugin at a time can drive: the Homebrew page warns when
 * two that are on share one */
#define EM_USE_COLOR_KEY 1      /* yc[0x4b..0x4f] in on_hw */
#define EM_USE_CHROMA_CURVES 2  /* yc[0x29..0x4a] in on_hw */
#define EM_USE_FOCUS 4          /* focus_step */

/* API 7: one call of a firmware function, the way its firmware callers make
 * it: `call fn,[regs],imm` builds fn's frame at the call site, so `regs`
 * (d2 0x80, d3 0x40, a2 0x20, a3 0x10) and `imm` must be what they write.
 * Integers go in d0/d1, pointers in a0/a1, stack[k] is the caller's
 * (4 + 4k, sp). Returns d0; a0 comes back in ret_a0. */
struct em_fwcall {
	u32 fn;
	u8 regs, imm;
	u16 pad;
	u32 d0, d1, a0, a1;
	u32 stack[8];
	u32 ret_a0;
};

struct em_api {
	u32 version;
	/* SD card files; paths are DOS style, "C:\\PLUGINS\\X.CFG". mode "r"
	 * or "wb". Any task may call these. */
	em_file *(*fopen)(const char *path, const char *mode);
	int (*fread)(void *buf, int size, int n, em_file *f);
	int (*fwrite)(const void *buf, int size, int n, em_file *f);
	void (*fclose)(em_file *f);
	/* one line to C:\PLUGINS\PLUGINS.LOG; the loader writes the file
	 * after loading and when the Homebrew page closes */
	void (*log)(const char *msg);
	/* from the plugin arena, 32-byte aligned, uncached view; NULL when
	 * the arena is full. Never freed. */
	void *(*alloc)(u32 size);
	/* API 3: property 0x2A5 of the current Picture Mode: 0 for the
	 * firmware's own modes (1 for Monotone), 0x10 + n for the n-th entry
	 * patch.py picture-modes adds (Splash Red, Orange, Yellow, Green,
	 * Cyan, Blue, Purple, Pink). Safe on any core. */
	u32 (*picture_extra)(void);
	/* API 4: runs fn(arg, part) once for every part 0..nparts-1 and
	 * returns when all are done. The caller's core takes parts and so do
	 * the other two cores whenever they are idle, in any order and at the
	 * same time. Call it from on_raw / on_ycc only. For fn:
	 *  - parts must not share data they write (the cores do not share
	 *    caches: keep each part's output on its own 32-byte lines, e.g.
	 *    whole picture rows), and running a part twice must do no harm;
	 *  - read and write the picture and the raw frame through the pointers
	 *    on_raw / on_ycc got (the loader writes each core's cache back);
	 *    anything else fn reads must be in memory before the call (alloc()
	 *    memory written through EM_CACHED is, on entry) and anything else
	 *    it writes must go through the uncached view (.data/.bss are);
	 *  - no card access, no log, a few hundred bytes of stack at most. */
	void (*parallel)(void (*fn)(void *arg, u32 part), void *arg, u32 nparts);
	/* API 5: asks the lens to move its focus by `pulses` motor pulses from
	 * where it is (the debug shell's `lens focus 4 N`, LENS_FOCUS_MODE_PLS_OFST;
	 * which sign is nearer and how far a pulse goes depend on the lens).
	 * Returns at once: the move is queued for the lens task, moves asked
	 * for while one is under way are added up, and the lens's answer goes
	 * to PLUGINS.LOG. The body's own AF moves the lens too, so this is for
	 * MF. Call it from on_shot. */
	void (*focus_step)(int pulses);
	/* API 7 */
	u32 (*fwcall)(struct em_fwcall *c);
	/* Opens a keyboard over the Homebrew page to edit buf (size bytes with
	 * the NUL; ASCII). Call it from on_ok only, while the page is open.
	 * done(1) when the user picks Done, done(0) on MENU; both on the GUI
	 * task, so keep them short. Returns 0 if the keyboard could not open. */
	int (*edit_text)(const char *title, char *buf, u32 size, void (*done)(int ok));
	/* the 1 MHz free-running counter; it counts down and wraps at 2^30 */
	u32 (*now_us)(void);
};

/* A developed picture, before the camera makes the JPEG, its thumbnail and
 * the rec view from it. Rows of Y0 Cb Y1 Cr bytes (4:2:2, chroma centred
 * on 0x80), uncached view. */
struct em_ycc {
	u8 *data;
	u32 pitch;           /* bytes per row */
	u16 width, height;   /* pixels; width is even */
};

/* The raw frame the picture was developed from, still in RAM when the JPEG
 * is made. Bayer order unknown, so treat the four phases (x & 1, y & 1)
 * separately. The developed picture's pixel (0, 0) corresponds to raw
 * (x0, y0), and its area_w x area_h maps onto the picture's width x height
 * (1:1 for a full-size picture). Read photosites with em_raw_at, or decode
 * rows yourself:
 *   packing 0  one 16-bit word per photosite, `bits` significant bits
 *   packing 1  the camera's 12-bit format (DataFormat 0x107): each 16 bytes
 *              hold 10 photosites as five 3-byte triplets and a zero pad
 *              byte; a triplet b0 b1 b2 holds b0 | (b1 & 15) << 8 and then
 *              b1 >> 4 | b2 << 4 (found on the camera, 2026-10-07) */
struct em_raw {
	const u16 *data;        /* row 0; for packing 1 read it as bytes */
	u32 pitch;              /* bytes per row */
	u16 width, height;      /* photosites in data */
	u16 bits;               /* 10, 12, 14 or 16 */
	u16 x0, y0, area_w, area_h;
	u16 packing;            /* API 3 */
};

static inline u32 em_raw_at(const struct em_raw *r, u32 x, u32 y)
{
	const u8 *row = (const u8 *)r->data + y * r->pitch;
	if (!r->packing) return ((const u16 *)row)[x];
	const u8 *t = row + x / 10 * 16 + x % 10 / 2 * 3;
	return x & 1 ? (u32)(t[1] >> 4) | (u32)t[2] << 4 : (u32)t[0] | (u32)(t[1] & 15) << 8;
}

/* One row of the plugin's panel on Setup > Homebrew: Left/Right step its
 * value. The loader owns `value`: it restores it from
 * C:\PLUGINS\SETTINGS.TXT and saves it when the page closes. */
struct em_range {
	s16 min, max, step;         /* at most 256 steps */
	const char *unit;           /* shown after the number, or NULL */
};

struct em_setting {
	const char *label;          /* ASCII, up to 14 characters (the page cuts the rest) */
	const char *const *names;   /* option names, ASCII, up to 12 characters */
	u8 count;                   /* API 8: 0 for a number, see EM_RANGE */
	u8 value;                   /* default until the loader sets it; of a range, the step */
};

/* API 8: a number instead of names, { "Strength", EM_RANGE(&range), STEP };
 * em_number is what it stands at */
#define EM_RANGE(r) (const char *const *)(r), 0

static inline const struct em_range *em_range(const struct em_setting *s)
{
	return (const struct em_range *)s->names;
}

static inline int em_number(const struct em_setting *s)
{
	return em_range(s)->min + s->value * em_range(s)->step;
}

struct em_plugin {
	/* up to 8 characters; the SETTINGS.TXT key on loaders before API 8,
	 * which do not read em_info (newer ones use its id) */
	const char *name;
	struct em_setting *settings;
	u32 nsettings;
	/* rec task, once per picture; may take seconds */
	void (*on_ycc)(const struct em_ycc *img);
	/* API 2: rec task, once per picture, before on_ycc; NULL to skip */
	void (*on_raw)(const struct em_ycc *img, const struct em_raw *raw);
	/* API 3: whether the next picture needs this plugin. Most pictures are
	 * developed straight from the raw frame into the JPEG, with no YCbCr
	 * image in RAM; while any plugin is active the loader sends them the
	 * e-Portrait way instead (develop to RAM, then encode), which is
	 * slower. NULL means active while settings[0] is not its first option. */
	int (*active)(void);
	/* API 3, experimental: called on the image sequencer's core (cpu2)
	 * each time the firmware has built the register image of the image
	 * processor's colour (YC) stage for a job, stills and live view alike;
	 * the plugin may edit it, and the hardware then does the work in the
	 * normal one-pass picture, at no CPU cost. `yc` is that image as
	 * words: yc[0] flags (bit 1 = colour curves off), yc[0x29..0x39] and
	 * yc[0x3a..0x4a] the two chroma curves (see notes/plugins.md),
	 * yc[0x4b..0x4f] the colour-key registers. `fw_chroma` is the 34
	 * curve words the firmware's own table gives for the current picture
	 * mode: the firmware only rewrites the image when the mode changes and
	 * there are many images (live view cycles through them), so a plugin
	 * keeps no state per image: it writes what it wants every time, with
	 * fw_chroma for curves it does not replace. Keep it short: no card
	 * access, no loops over pixels. */
	void (*on_hw)(u32 *yc, const u32 *fw_chroma, u32 shots);   /* shots: pictures finished since power-on */
	/* API 5: rec task (cpu0), each time a picture is finished, long after
	 * its exposure; `shots` counts them since power-on. Any drive mode:
	 * with interval shooting it runs between the frames. Keep it short. */
	void (*on_shot)(u32 shots);
	/* API 6: how the Homebrew page shows a plugin without em_info. One
	 * with it can still set desc, to show its status in place of
	 * plugin.toml's description. Set them only when api->version >= 6: an
	 * older loader's struct ends above. NULL / 0 shows the name, no
	 * description and the puzzle-piece icon. */
	const char *title;          /* up to 16 characters, "Film looks" */
	const char *desc;           /* a sentence or two; the page wraps it to 4 lines */
	u32 icon;                   /* EM_ICON_* */
	/* API 7: OK on setting `row` of the plugin's panel (GUI task). Set it
	 * only when api->version >= 7. A row whose setting has one option
	 * works as a button. */
	void (*on_ok)(u32 row);
	/* API 8: setting `row` has a new value. Called for every row once the
	 * saved values are in (FILEFGND, after em_main), then at each change on
	 * the page (GUI task): keep it short, no card access. */
	void (*on_setting)(u32 row);
};

/* API 6 icons (Material Symbols on the page) */
enum {
	EM_ICON_PLUGIN, EM_ICON_COLOR, EM_ICON_MONO, EM_ICON_FILM, EM_ICON_FOCUS,
	EM_ICON_CONTRAST, EM_ICON_CHIP, EM_ICON_SCIENCE, EM_ICON_PICKER,
};

int em_main(const struct em_api *api, struct em_plugin *self);

#endif
