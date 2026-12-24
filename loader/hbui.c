/* ---- Setup > Homebrew ----
 * Included by loader.c. The page is the stock Firmware screen (component
 * 0x7E2873AF), but what it shows is drawn here: the GUI double-buffers the
 * upper OSD layer (two 800x600 canvases, 896-byte rows, 8-bit indices) and
 * shows the one it just drew through sub_7E226D52 (fw.S _tr_flip). While
 * the page is open, that call first paints the whole 720x480 screen over
 * the stock widgets: a list of plugins on the left, the chosen one's panel
 * on the right, key hints at the bottom.
 *
 * The layer reads 7-bit indices (notes/README.md), so every colour is the
 * nearest opaque entry below 127 of the palette the screen has loaded
 * (the driver's shadow, R G B alpha>>3), looked up while painting; glyphs,
 * icons and squircle corners are 2-bit coverage maps (hbui_assets.h, from
 * tools/hbui_assets.py) blended between two colours the same way.
 *
 * Keys come through the Setup list controller's handlers (fw.S KEY): in
 * the list Up/Down choose and OK opens a plugin's settings; there Up/Down
 * choose the setting, Left/Right step its value and MENU goes back to the
 * list. The first row, "Load at start", is the loader's own: it switches the
 * plugin on or off from the next power-on. MENU in the list leaves the page.
 * A key that changes
 * the page also changes an (invisible) stock value, so the GUI redraws and
 * flips. */

#include "ctrosk/ctrosk.h"

struct hb_font { u8 adv, h, cap_top, cap_h; const u8 *bits; };
#include "hbui_assets.h"

#define SCR_W 720
#define SCR_H 480
#define ROW 896
#define FLIP_INDEX 0x60452fb4      /* u8: the upper canvas shown last */
#define FLIP_OFF 0x60452fd0        /* u16: layers sub_7E226D52 leaves off (0x10 upper) */
#define UPPER_CANVASES 0x6077332c  /* two {address, layer, size, 0} */
#define LAYER_SHADOWS 0x7e76515c   /* per layer: R, G, B, alpha >> 3 */
#define CLIP_LIMIT_INSN 0x7de7225c /* video-29min's immediate: 0xff when patched */
#define STR(x) #x
#define XSTR(x) STR(x)

enum { BASE = 0x0d181f, SURFACE = 0x1f1d2e, OVERLAY = 0x26233a, HL_LOW = 0x21202e,
       HL_MED = 0x403d52, HL_HIGH = 0x524f67, MUTED = 0x8683a3, SUBTLE = 0x908caa,
       TEXT = 0xe0def4, LOVE = 0xeb6f92, GOLD = 0xf6c177, ROSE = 0xebbcba,
       PINE = 0x3e8fb0, FOAM = 0x9ccfd8, IRIS = 0xc4a7e7 };

static u8 *cv;                 /* the canvas being painted (uncached) */
static const u8 *pal;
static u32 pal_key[64];
static u8 pal_val[64];

/* page state */
static int hb_sel;             /* card: the plugins on the card, then Firmware */
static int hb_top;             /* first card in view */
static int hb_focus;           /* 0 the list, 1 the plugin's settings */
static int hb_row;             /* row in focus: 0 Load at start, then the settings */
static int hb_tick;
/* the keyboard (API 7 edit_text) */
static const char *kb_title;
static char *kb_buf;
static u32 kb_size;
static void (*kb_done)(int ok);
static int kb_open;
static char kb_orig[96];

static u8 pix(u32 rgb)
{
	u32 h = (rgb ^ rgb >> 9 ^ rgb >> 17) & 63;
	if (pal_key[h] == (rgb | 1u << 24)) return pal_val[h];
	int r = rgb >> 16, g = rgb >> 8 & 255, b = rgb & 255;
	u32 best = ~0u;
	u8 bi = 16;
	for (int i = 1; i < 127; i++) {
		const u8 *e = pal + 4 * i;
		if (e[3] != 31) continue;
		int dr = e[0] - r, dg = e[1] - g, db = e[2] - b;
		u32 d = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
		if (d < best) { best = d; bi = i; }
	}
	pal_key[h] = rgb | 1u << 24;
	pal_val[h] = bi;
	return bi;
}

unsigned char hb_pix(unsigned int rgb) { return pix(rgb); }

/* a + (b - a) * t / 256 per channel */
static u32 mix(u32 a, u32 b, int t)
{
	u32 out = 0;
	for (int s = 0; s < 24; s += 8) {
		int x = a >> s & 255, y = b >> s & 255;
		out |= (u32)(x + (y - x) * t / 256) << s;
	}
	return out;
}

/* colours for coverage 0..3 of fg over bg */
static void ramp(u8 *lut, u32 fg, u32 bg)
{
	lut[1] = pix(mix(bg, fg, 96));
	lut[2] = pix(mix(bg, fg, 176));
	lut[3] = pix(fg);
}

static void hline(int x, int y, int n, u8 c)
{
	if (y < 0 || y >= SCR_H) return;
	if (x < 0) { n += x; x = 0; }
	if (x + n > SCR_W) n = SCR_W - x;
	if (n <= 0) return;
	u8 *p = cv + y * ROW + x;
	while (n && ((u32)p & 3)) { *p++ = c; n--; }
	u32 w = c | c << 8 | c << 16 | (u32)c << 24, *q = (u32 *)p;
	for (; n >= 4; n -= 4) *q++ = w;
	p = (u8 *)q;
	while (n--) *p++ = c;
}

static void put(int x, int y, u8 c)
{
	if ((unsigned)x < SCR_W && (unsigned)y < SCR_H) cv[y * ROW + x] = c;
}

static int cov(const u8 *m, int w, int x, int y)
{
	return m[y * ((w + 3) / 4) + x / 4] >> 2 * (x & 3) & 3;
}

static void blit(const u8 *m, int w, int h, int x, int y, const u8 *lut)
{
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++) {
			int v = cov(m, w, i, j);
			if (v) put(x + i, y + j, lut[v]);
		}
}

/* a filled squircle over bg (r must be one of hbui_assets' RADII, or 0) */
static void rrect(int x, int y, int w, int h, int r, u32 fg, u32 bg)
{
	const u8 *m = corner_mask(r);
	u8 lut[4];
	ramp(lut, fg, bg);
	if (!m) r = 0;
	for (int j = 0; j < h; j++) {
		int cy = j < r ? j : j >= h - r ? h - 1 - j : -1;
		if (cy < 0) { hline(x, y + j, w, lut[3]); continue; }
		int i = 0;
		while (i < r && cov(m, r, i, cy) < 3) {
			int v = cov(m, r, i, cy);
			if (v) { put(x + i, y + j, lut[v]); put(x + w - 1 - i, y + j, lut[v]); }
			i++;
		}
		hline(x + i, y + j, w - 2 * i, lut[3]);
	}
}

/* an iris focus ring of t pixels round a squircle of radius r */
static void ring(int x, int y, int w, int h, int r, int t, u32 bg)
{
	rrect(x - t, y - t, w + 2 * t, h + 2 * t, r + t, IRIS, bg);
}

static int text_n(const struct hb_font *f, int x, int y, const char *s, int n, u32 fg, u32 bg)
{
	u8 lut[4];
	ramp(lut, fg, bg);
	int gb = (f->adv + 3) / 4 * f->h;
	for (int i = 0; i < n && s[i]; i++, x += f->adv) {
		int c = (u8)s[i];
		if (c == 0xb7) c = 0x7f;              /* the middle dot's cell */
		else if (c < 0x20 || c > 0x7e) c = '?';
		if (c != ' ') blit(f->bits + (c - 0x20) * gb, f->adv, f->h, x, y, lut);
	}
	return x;
}

static int text(const struct hb_font *f, int x, int y, const char *s, u32 fg, u32 bg)
{
	return text_n(f, x, y, s, 999, fg, bg);
}

/* text whose capitals are centred on the line cy */
static int text_mid(const struct hb_font *f, int x, int cy, const char *s, u32 fg, u32 bg)
{
	return text(f, x, cy - f->cap_top - f->cap_h / 2, s, fg, bg);
}

static int text_right(const struct hb_font *f, int xr, int cy, const char *s, u32 fg, u32 bg)
{
	int x = xr - strlen(s) * f->adv;
	text_mid(f, x, cy, s, fg, bg);
	return x;
}

/* greedy word wrap into lines of w pixels; the last line ends in "..."
 * when the text goes on */
static int wrap(const struct hb_font *f, int x, int y, int w, int lh, int lines, const char *s, u32 fg, u32 bg)
{
	int cpl = w / f->adv;
	while (*s && lines-- > 0) {
		while (*s == ' ') s++;
		int n = strlen(s);
		if (n > cpl) {
			n = cpl;
			while (n > 0 && s[n] != ' ') n--;
			if (!n) n = cpl;
		}
		if (!lines && s[n]) {
			int k = n < cpl - 3 ? n : cpl - 3;
			text(f, text_n(f, x, y, s, k, fg, bg), y, "...", fg, bg);
		} else {
			text_n(f, x, y, s, n, fg, bg);
		}
		s += n;
		y += lh;
	}
	return y;
}

static void icon(const u8 *const *set, int size, int id, int x, int y, u32 fg, u32 bg)
{
	u8 lut[4];
	if (!set[id]) return;
	ramp(lut, fg, bg);
	blit(set[id], size, size, x, y, lut);
}

static char *utoa(char *d, u32 v)
{
	char t[12];
	int n = 0;
	do t[n++] = '0' + v % 10; while (v /= 10);
	while (n) *d++ = t[--n];
	*d = 0;
	return d;
}

static char *cat(char *d, const char *s)
{
	while (*s) *d++ = *s++;
	*d = 0;
	return d;
}

/* ---- the cards ---- */

static int ncards(void) { return nents + 1; }

/* the plugin of card i, NULL for the Firmware card */
static struct entry *card(int i) { return i < nents ? &ents[i] : 0; }

static u32 icon_accent(int ic)
{
	switch (ic) {
	case IC_COLOR: case IC_ERROR: return LOVE;
	case IC_MONO: return TEXT;
	case IC_FILM: case IC_SCIENCE: return GOLD;
	case IC_FOCUS: return FOAM;
	case IC_CONTRAST: case IC_PICKER: return ROSE;
	case IC_CHIP: return PINE;
	default: return IRIS;
	}
}

static const char *plug_title(const struct entry *t)
{
	if (t->info) return t->info->name;
	if (t->p) return t->p->title ? t->p->title : t->p->name;
	return t->file;
}

/* the first setting's value, which is what turns most plugins on */
static int plug_active(const struct entry *t)
{
	return t->p && t->p->nsettings && t->p->settings[0].value;
}

/* another plugin that is on and drives the same hardware */
static const struct entry *plug_clash(const struct entry *t)
{
	if (!t->info || !plug_active(t)) return 0;
	for (int i = 0; i < nents; i++)
		if (&ents[i] != t && ents[i].info && ents[i].info->uses & t->info->uses && plug_active(&ents[i]))
			return &ents[i];
	return 0;
}

static const char *plug_state(const struct entry *t, u32 *c, char b[24])
{
	*c = MUTED;
	if (t->on != t->was_on) { *c = GOLD; return t->on ? "On after restart" : "Off after restart"; }
	switch (t->state) {
	case P_OFF: return "Off";
	case P_FAILED: *c = LOVE; return "Did not load";
	case P_CRASHED: *c = LOVE; return "Stopped the camera";
	}
	if (!t->p->nsettings) return "Loaded";
	if (plug_active(t)) *c = FOAM;
	if (plug_clash(t)) { *c = GOLD; return "Clash"; }
	return set_name(&t->p->settings[0], t->p->settings[0].value, 1, b);
}

/* a plugin's logo, filling the tile; its corners are the tile's */
static void logo(const struct em_info *in, int x, int y, int sz, int r, u32 bg)
{
	const u8 *px = sz == EM_LOGO_CARD ? in->logo_card : in->logo_panel, *m = corner_mask(r);
	u32 rgb[16];
	u8 lut[16];
	for (int i = 0; i < 16; i++) {
		rgb[i] = i ? in->colors[i] & 0xffffff : mix(bg, IRIS, 56);
		lut[i] = pix(rgb[i]);
	}
	for (int j = 0; j < sz; j++) {
		int cy = j < r ? j : j >= sz - r ? sz - 1 - j : r;
		for (int i = 0; i < sz; i++) {
			int k = j * sz + i, v = px[k / 2] >> 4 * (k & 1) & 15;
			int cx = i < r ? i : i >= sz - r ? sz - 1 - i : r;
			int c = cx < r && cy < r ? cov(m, r, cx, cy) : 3;
			if (c == 3) put(x + i, y + j, lut[v]);
			else if (c) put(x + i, y + j, pix(mix(bg, rgb[v], c == 1 ? 96 : 176)));
		}
	}
}

static void tile(int x, int y, int sz, int r, int ic, int big, u32 bg)
{
	u32 a = icon_accent(ic);
	rrect(x, y, sz, sz, r, mix(bg, a, 56), bg);
	int isz = big ? ICON_BIG : ICON_TILE;
	icon(big ? icons_big : icons_tile, isz, ic, x + (sz - isz) / 2, y + (sz - isz) / 2, a, mix(bg, a, 56));
}

static void card_tile(const struct entry *t, int x, int y, int big, u32 bg)
{
	int sz = big ? EM_LOGO_PANEL : EM_LOGO_CARD, r = big ? 12 : 10;
	if (t && t->info) { logo(t->info, x, y, sz, r, bg); return; }
	int ic = !t ? IC_INFO : !t->p ? IC_ERROR : t->p->icon < IC_INFO ? (int)t->p->icon : IC_PLUGIN;
	if (t && t->state == P_OFF) ic = IC_PLUGIN;
	tile(x, y, sz, r, ic, big, bg);
}

#define LIST_X 20
#define LIST_Y 66
#define LIST_W 276
#define CARD_H 66
#define CARD_GAP 8
#define LIST_N 5
#define LIST_H (LIST_N * (CARD_H + CARD_GAP) - CARD_GAP)

static void draw_card(int i, int y)
{
	const struct entry *t = card(i);
	int sel = i == hb_sel;
	u32 bg = sel ? HL_MED : SURFACE;
	if (sel && !hb_focus) ring(LIST_X, y, LIST_W, CARD_H, 12, 3, BASE);
	rrect(LIST_X, y, LIST_W, CARD_H, 12, bg, sel && !hb_focus ? IRIS : BASE);
	card_tile(t, LIST_X + 10, y + 10, 0, bg);
	int tx = LIST_X + 68;
	char b[24];
	u32 sc = MUTED;
	const char *name = t ? plug_title(t) : "Firmware";
	const char *state = t ? plug_state(t, &sc, b) : "1.4-ada \xb7 " LOADER_BUILD;
	text_n(F_NAME, tx, y + 12, name, (LIST_X + LIST_W - 12 - tx) / F_NAME->adv, TEXT, bg);
	text_n(F_SMALL, tx, y + 40, state, (LIST_X + LIST_W - 12 - tx) / F_SMALL->adv, sc, bg);
}

static void draw_list(void)
{
	int n = ncards();
	if (hb_sel < hb_top) hb_top = hb_sel;
	if (hb_sel >= hb_top + LIST_N) hb_top = hb_sel - LIST_N + 1;
	for (int i = 0; i < LIST_N && hb_top + i < n; i++)
		draw_card(hb_top + i, LIST_Y + i * (CARD_H + CARD_GAP));
	if (n > LIST_N) {
		/* a scroll bar in the gutter between the list and the panel */
		int th = LIST_H * LIST_N / n, ty = LIST_Y + (LIST_H - th) * hb_top / (n - LIST_N);
		rrect(LIST_X + LIST_W + 6, LIST_Y, 4, LIST_H, 2, HL_LOW, BASE);
		rrect(LIST_X + LIST_W + 6, ty, 4, th, 2, HL_HIGH, HL_LOW);
	}
	if (!nents) {
		int y = LIST_Y + CARD_H + 24;
		/* a card without PLUGINS keeps being retried for a while (file_idle) */
		const char *msg = !loaded && !load_tries ? "Reading the card..."
			: "No plugins: put .EMP files in the PLUGINS folder on the card and restart the camera.";
		wrap(F_SMALL, LIST_X + 8, y, LIST_W - 16, 20, 6, msg, MUTED, BASE);
	}
}

#define PANEL_X 312
#define PANEL_Y 66
#define PANEL_W 388
#define PANEL_H 362
#define SET_Y (PANEL_Y + 204)
#define SET_H 34
#define SET_GAP 6
#define SET_N 4

static void panel_head(const struct entry *t, const char *title, const char *sub, u32 subc)
{
	card_tile(t, PANEL_X + 20, PANEL_Y + 20, 1, SURFACE);
	text_n(F_TITLE, PANEL_X + 96, PANEL_Y + 22, title, (PANEL_W - 110) / F_TITLE->adv, TEXT, SURFACE);
	text_n(F_SMALL, PANEL_X + 96, PANEL_Y + 56, sub, (PANEL_W - 110) / F_SMALL->adv, subc, SURFACE);
}

static void draw_row(const char *label, const char *v, int on, int y, int focus)
{
	int x = PANEL_X + 12, w = PANEL_W - 24, cy = y + SET_H / 2;
	u32 bg = focus ? HL_MED : OVERLAY;
	if (focus) ring(x, y, w, SET_H, 8, 2, SURFACE);
	rrect(x, y, w, SET_H, 8, bg, focus ? IRIS : SURFACE);
	char lb[15];
	int n = 0;
	for (; label[n] && n < 14; n++) lb[n] = label[n];
	lb[n] = 0;
	text_mid(F_LABEL, x + 14, cy, lb, focus ? TEXT : SUBTLE, bg);
	char val[13];
	for (n = 0; v[n] && n < 12; n++) val[n] = v[n];
	val[n] = 0;
	int xr = x + w - 10;
	if (focus) {
		icon(icons_hint, ICON_HINT, IC_RIGHT, xr - ICON_HINT, cy - ICON_HINT / 2, IRIS, bg);
		xr -= ICON_HINT + 2;
	}
	int xl = text_right(F_LABEL, xr, cy, val, on ? TEXT : MUTED, bg);
	if (focus)
		icon(icons_hint, ICON_HINT, IC_LEFT, xl - ICON_HINT - 2, cy - ICON_HINT / 2, IRIS, bg);
}

static void info_row(int y, const char *label, const char *value)
{
	text_mid(F_LABEL, PANEL_X + 24, y + 15, label, SUBTLE, SURFACE);
	text_right(F_LABEL, PANEL_X + PANEL_W - 24, y + 15, value, TEXT, SURFACE);
}

static int nrows(const struct entry *t)
{
	return 1 + (t->p ? (int)t->p->nsettings : 0);
}

static void draw_plugin(const struct entry *t)
{
	const struct em_info *in = t->info;
	char buf[96], b[24], *e;
	if (in) {
		e = cat(buf, in->ver);
		e = cat(e, " \xb7 ");
		cat(e, in->author);
	} else {
		cat(buf, t->file);
	}
	panel_head(t, plug_title(t), buf, MUTED);
	int y = PANEL_Y + 100;
	const char *desc = t->p && t->p->desc ? t->p->desc : in ? in->desc : 0;
	const struct entry *cl = plug_clash(t);
	if (t->state == P_FAILED || t->state == P_CRASHED) {
		e = cat(buf, t->state == P_FAILED ? "Did not load: " : "");
		e = cat(e, t->why);
		if (buf[0] >= 'a' && buf[0] <= 'z') buf[0] -= 32;
		cat(e, ".");
		y = wrap(F_BODY, PANEL_X + 20, y, PANEL_W - 40, 23, 2, buf, LOVE, SURFACE);
		if (t->why == why_api) {
			e = cat(buf, "It needs plugin API ");
			cat(utoa(e, t->api), ", and this one has " XSTR(EM_API_VERSION) ".");
			wrap(F_BODY, PANEL_X + 20, y, PANEL_W - 40, 23, 2, buf, SUBTLE, SURFACE);
		} else if (t->why == why_firmware) {
			e = cat(buf, "Made for ");
			e = cat(e, in->firmware[0]);
			for (int i = 1; i < 4 && in->firmware[i][0]; i++) { e = cat(e, ", "); e = cat(e, in->firmware[i]); }
			cat(e, ". This is " FIRMWARE ".");
			wrap(F_BODY, PANEL_X + 20, y, PANEL_W - 40, 23, 2, buf, SUBTLE, SURFACE);
		} else if (t->state == P_CRASHED) {
			wrap(F_BODY, PANEL_X + 20, y, PANEL_W - 40, 23, 2, "Set Load at start to On to try it again.", SUBTLE, SURFACE);
		}
	} else {
		if (desc) wrap(F_BODY, PANEL_X + 20, y, PANEL_W - 40, 23, cl ? 3 : 4, desc, SUBTLE, SURFACE);
		if (cl) {
			cat(cat(buf, "Clashes with "), plug_title(cl));
			text_n(F_SMALL, PANEL_X + 20, PANEL_Y + 176, buf, (PANEL_W - 40) / F_SMALL->adv, GOLD, SURFACE);
		}
	}
	int n = nrows(t), top = hb_row >= SET_N ? hb_row - SET_N + 1 : 0;
	for (int i = top; i < n && i < top + SET_N; i++) {
		int ry = SET_Y + (i - top) * (SET_H + SET_GAP), focus = hb_focus && i == hb_row;
		if (!i) { draw_row("Load at start", t->on ? "On" : "Off", t->on, ry, focus); continue; }
		const struct em_setting *s = &t->p->settings[i - 1];
		draw_row(s->label, set_name(s, s->value, 1, b), s->value, ry, focus);
	}
	if (n > SET_N) {
		int h = SET_N * (SET_H + SET_GAP) - SET_GAP, th = h * SET_N / n, ty = SET_Y + (h - th) * top / (n - SET_N);
		rrect(PANEL_X + PANEL_W - 8, SET_Y, 4, h, 2, HL_LOW, SURFACE);
		rrect(PANEL_X + PANEL_W - 8, ty, 4, th, 2, HL_HIGH, HL_LOW);
	}
}

static char *count(char *e, int n, const char *what)
{
	if (!n) return e;
	if (e[-1] != ' ') e = cat(e, ", ");
	return cat(utoa(e, n), what);
}

static void draw_panel(void)
{
	char buf[48], *e;
	const struct entry *t = card(hb_sel);
	rrect(PANEL_X, PANEL_Y, PANEL_W, PANEL_H, 16, SURFACE, BASE);
	if (t) { draw_plugin(t); return; }
	panel_head(0, "adabit firmware", "E-M10 1.4, homebrew by ada", MUTED);
	int y = PANEL_Y + 96;
	info_row(y, "Build", LOADER_BUILD);
	y += 32;
	if (!loaded && !load_tries) {
		cat(buf, "reading card");
	} else {
		int off = 0;
		for (int i = 0; i < nents; i++) off += ents[i].state == P_OFF;
		buf[0] = ' ';
		e = count(buf + 1, nplugins, " on");
		e = count(e, off, " off");
		e = count(e, nents - nplugins - off, " failed");
		if (e == buf + 1) cat(e, "none");
	}
	info_row(y, "Plugins", buf[0] == ' ' ? buf + 1 : buf);
	y += 32;
	info_row(y, "Plugin API", "1 to " XSTR(EM_API_VERSION));
	y += 32;
	e = utoa(buf, (arena - ARENA_LO + ARENA_HI - arena_hi + 1023) / 1024);
	e = cat(e, " of ");
	e = utoa(e, (ARENA_HI - ARENA_LO) / 1024);
	cat(e, " KiB");
	info_row(y, "Plugin memory", buf);
	y += 32;
	info_row(y, "Movie clips", *(volatile u8 *)CLIP_LIMIT_INSN == 0xff ? "up to 9h06m" : "29 min");
	y += 32;
	e = utoa(buf, n_shots);
	cat(e, " since power-on");
	info_row(y, "Pictures", buf);
	y += 32;
	e = cat(buf, "D");
	e = utoa(e, n_develop);
	e = cat(e, " J");
	e = utoa(e, n_jpeg);
	e = cat(e, " R");
	utoa(e, n_ran);
	info_row(y, "Capture hooks", buf);
}

/* a key cap (icons or text) and what it does; returns the next x */
static int hint(int x, int ic1, int ic2, const char *key, const char *what)
{
	int y = 444, h = 26, w;
	if (key) w = strlen(key) * F_KEY->adv + 14;
	else w = (ic2 >= 0 ? 2 : 1) * (ICON_HINT - 4) + 10;
	rrect(x, y, w, h, 6, HL_MED, BASE);
	if (key) {
		text_mid(F_KEY, x + 7, y + h / 2, key, TEXT, HL_MED);
	} else {
		icon(icons_hint, ICON_HINT, ic1, x + 3, y + 2, TEXT, HL_MED);
		if (ic2 >= 0) icon(icons_hint, ICON_HINT, ic2, x + 3 + ICON_HINT - 4, y + 2, TEXT, HL_MED);
	}
	x += w + 8;
	x = text_mid(F_SMALL, x, y + h / 2, what, SUBTLE, BASE);
	return x + 22;
}

static void draw_footer(void)
{
	int x = 24;
	if (kb_open) {
		x = hint(x, IC_LEFT, IC_RIGHT, 0, "Move");
		x = hint(x, -1, -1, "OK", "Key");
		x = hint(x, -1, -1, "ENT", "Done");
		hint(x, -1, -1, "MENU", "Cancel");
		return;
	}
	if (!hb_focus) {
		x = hint(x, IC_UP, IC_DOWN, 0, "Choose");
		if (card(hb_sel)) x = hint(x, -1, -1, "OK", "Settings");
		hint(x, -1, -1, "MENU", "Leave");
	} else {
		const struct entry *t = card(hb_sel);
		x = hint(x, IC_UP, IC_DOWN, 0, "Setting");
		x = hint(x, IC_LEFT, IC_RIGHT, 0, "Change");
		if (hb_row && t->p->on_ok) x = hint(x, -1, -1, "OK", "Select");
		hint(x, -1, -1, "MENU", "Back");
	}
	int restart = 0;
	for (int i = 0; i < nents; i++) restart |= ents[i].on != ents[i].was_on;
	if (hb_changed || restart)
		text_right(F_SMALL, SCR_W - 24, 457, restart ? "Restart to apply" : "Saved on leaving", restart ? GOLD : MUTED, BASE);
}

/* ---- the keyboard (API 7 edit_text) ----
 * ctr-osk-rt (ctrosk/, ada's on-screen keyboard) draws over the panel,
 * through osk_gfx.c, and is driven by focus: Up/Down/Left/Right move, OK
 * presses the key, ENT finishes, ESC or MENU leaves without the change. Its
 * status bar is the title and the text being typed. */
static const CtrOskTheme osk_theme = {
	.bg = { 0x1f, 0x1d, 0x2e }, .status_bar = { 0x1f, 0x1d, 0x2e },
	.separator = { 0x21, 0x20, 0x2e }, .badge = { 0x40, 0x3d, 0x52 },
	.key = { 0x26, 0x23, 0x3a }, .key_hi = { 0x40, 0x3d, 0x52 }, .key_sh = { 0x0d, 0x18, 0x1f },
	.num = { 0x21, 0x20, 0x2e },
	.mod = { 0x21, 0x20, 0x2e }, .mod_hi = { 0x40, 0x3d, 0x52 }, .mod_sh = { 0x0d, 0x18, 0x1f },
	.shift_on = { 0x3e, 0x8f, 0xb0 }, .ctrl_on = { 0xeb, 0x6f, 0x92 }, .sym = { 0x52, 0x4f, 0x67 },
	.enter = { 0x3e, 0x8f, 0xb0 }, .del = { 0x52, 0x4f, 0x67 }, .space = { 0x26, 0x23, 0x3a },
	.text = { 0xe0, 0xde, 0xf4 }, .text_num = { 0xf6, 0xc1, 0x77 }, .text_dim = { 0x86, 0x83, 0xa3 },
	.label_tab = { 0x9c, 0xcf, 0xd8 }, .label_esc = { 0xc4, 0xa7, 0xe7 }, .label_abc = { 0xc4, 0xa7, 0xe7 },
	.label_sym = { 0xf6, 0xc1, 0x77 }, .label_enter = { 0xe0, 0xde, 0xf4 }, .label_del = { 0xeb, 0xbc, 0xba },
	.label_ctrl_on = { 0xe0, 0xde, 0xf4 },
};
static CtrOsk osk;
#define OSK_TOP 104            /* the status bar's height inside the panel */

static void osk_status(CtrOsk *o, void *user)
{
	(void)o; (void)user;
	text_n(F_NAME, PANEL_X + 20, PANEL_Y + 16, kb_title ? kb_title : "", (PANEL_W - 40) / F_NAME->adv, TEXT, SURFACE);
	int fx = PANEL_X + 12, fy = PANEL_Y + 50, fw = PANEL_W - 24;
	rrect(fx, fy, fw, 42, 8, BASE, SURFACE);
	int cpl = (fw - 28) / F_LABEL->adv, n = strlen(kb_buf);
	const char *shown = n > cpl ? kb_buf + n - cpl : kb_buf;
	int xe = text_mid(F_LABEL, fx + 12, fy + 21, shown, TEXT, BASE);
	rrect(xe + 1, fy + 9, 2, 24, 0, IRIS, BASE);
}

static int api_edit_text(const char *title, char *buf, u32 size, void (*done)(int ok))
{
	if (!hb_this || !buf || size < 2) return 0;
	kb_title = title;
	kb_buf = buf;
	kb_size = size;
	kb_done = done;
	u32 n = 0;
	for (; buf[n] && n < sizeof kb_orig - 1 && n < size - 1; n++) kb_orig[n] = buf[n];
	kb_orig[n] = 0;
	ctrOskInit(&osk);
	osk.theme = &osk_theme;
	osk.geom.x = 6;
	osk.geom.y = OSK_TOP;
	osk.geom.key_w = 36;
	osk.geom.key_h = 48;
	osk.geom.gap = 2;
	osk.draw_status = osk_status;
	osk.backspace_as_del = 0;
	ctrOskMoveFocus(&osk, 1, 0);           /* start on q */
	kb_open = 1;
	return 1;
}

static void draw_keyboard(void)
{
	CtrOskSurface dst = { cv + PANEL_Y * ROW + PANEL_X, PANEL_W, PANEL_H, 1, ROW, 0 };
	ctrOskInvalidate(&osk);
	ctrOskDraw(&osk, &dst);
	/* the focused key also gets the page's own focus ring */
	int r = osk.press_r, c = osk.press_c, span = r == CTR_OSK_ROWS - 1 && c == 3 ? 4 : 1;
	if (r < 0) return;
	int x = PANEL_X + osk.geom.x + c * (osk.geom.key_w + osk.geom.gap);
	int y = PANEL_Y + osk.geom.y + r * (osk.geom.key_h + osk.geom.gap);
	int w = osk.geom.key_w * span + osk.geom.gap * (span - 1), h = osk.geom.key_h;
	u8 iris = pix(IRIS);
	for (int k = 0; k < 2; k++) {
		hline(x - 1 - k, y - 1 - k, w + 2 + 2 * k, iris);
		hline(x - 1 - k, y + h + k, w + 2 + 2 * k, iris);
		for (int j = y - 1 - k; j <= y + h + k; j++) { put(x - 1 - k, j, iris); put(x + w + k, j, iris); }
	}
}

static void kb_finish(int ok)
{
	if (!ok) {
		u32 n = 0;
		for (; kb_orig[n] && n < kb_size - 1; n++) kb_buf[n] = kb_orig[n];
		kb_buf[n] = 0;
	}
	kb_open = 0;
	if (kb_done) kb_done(ok);
}

static void kb_press(int dir)
{
	static const signed char dr[4] = { -1, 1, 0, 0 }, dc[4] = { 0, 0, 1, -1 };
	if (dir == 6) { kb_finish(0); return; }
	if (dir < 4) { ctrOskMoveFocus(&osk, dr[dir], dc[dir]); return; }
	CtrOskEvent ev;
	if (dir != 4 || !ctrOskActivate(&osk, &ev)) return;
	u32 len = strlen(kb_buf);
	if (ev.byte == '\n') kb_finish(1);
	else if (ev.byte == 27) kb_finish(0);
	else if (ev.byte == '\b' || ev.byte == 127) { if (len) kb_buf[len - 1] = 0; }
	else if (ev.byte >= 32 && ev.byte < 127 && len < kb_size - 1) { kb_buf[len] = ev.byte; kb_buf[len + 1] = 0; }
}

static void hb_paint(u8 *canvas)
{
	cv = canvas;
	pal = *(const u8 *const *)(LAYER_SHADOWS + 8);
	memset(pal_key, 0, sizeof pal_key);
	u8 base = pix(BASE);
	for (int y = 0; y < SCR_H; y++) hline(0, y, SCR_W, base);
	int x = text(F_TITLE, 28, 16, "homebrew", TEXT, BASE);
	text(F_TITLE, x + F_TITLE->adv / 2, 16, ":3", IRIS, BASE);
	text_right(F_SMALL, SCR_W - 24, 16 + F_TITLE->cap_top + F_TITLE->cap_h / 2,
		   "1.4-ada \xb7 " LOADER_BUILD, MUTED, BASE);
	draw_list();
	if (kb_open) draw_keyboard();
	else draw_panel();
	draw_footer();
}

/* sub_7E226D52(flip d0), the GUI showing its new frame: d0 nonzero shows
 * the canvas other than the last one */
void hb_flip(u32 arg)
{
	if (!hb_this || *(u32 *)hb_this != HB_VTABLE) return;
	if (*(volatile u16 *)FLIP_OFF & 0x10) return;
	u32 i = *(volatile u8 *)FLIP_INDEX ^ ((arg & 0xffff) != 0);
	const u32 *c = *(const u32 *const *)(UPPER_CANVASES + 4 * (i & 1));
	if (!c || c[1] != 2) return;
	hb_paint((u8 *)c[0]);
}

/* ---- the stock page underneath ---- */

/* rows 2 and 3 of the stock page: labels are 8-bit literals, values UTF-16;
 * all covered by the paint, but a changed value makes the GUI redraw */
char hb_label2[12] = "";
char hb_label3[12] = "";
u16 hb_value2[24] = { ' ' };
u16 hb_value3[8] = { ' ' };

void hb_fill(void *provider)
{
	hb_provider = provider;
	if (selftest_addr && nplugins) {
		struct em_ycc img = { (u8 *)selftest_addr, 2 * selftest_w, selftest_w, selftest_h };
		struct em_raw raw;
		run_plugins_timed(&img, raw_from_desc(selftest_raw, &raw) ? &raw : 0);
		selftest_addr = 0;
		selftest_done = 1;
	}
}

void hb_on_open(void *component)
{
	hb_this = component;
	hb_focus = 0;
	kb_open = 0;
	if (hb_sel >= ncards()) hb_sel = 0;
}

/* A changed value is saved by FILEFGND; one file request (is_dir is the
 * cheapest) wakes it, and its loop head then writes SETTINGS.TXT. */
void hb_on_close(void)
{
	if (kb_open) kb_finish(0);
	hb_this = 0;
	diag_counts();
	if (hb_changed) {
		hb_changed = 0;
		hb_dirty = 1;
	}
	fw_is_dir("C:\\PLUGINS");
}

/* dir 0 Up, 1 Down, 2 Right, 3 Left, 4 OK, 6 MENU. Returns 1 when the key
 * was used here, 0 to let the stock handler have it (MENU in the list,
 * which leaves the page). */
int hb_key(void *ctrl, int dir)
{
	/* only while the page exists: the ctor sets hb_this, vtable slot 0
	 * clears it, and the object still carries the page's vtable */
	if (!hb_this || *(u32 *)hb_this != HB_VTABLE) return 0;
	int n = ncards();
	struct entry *t = card(hb_sel);
	if (kb_open) {
		kb_press(dir);
	} else if (!hb_focus) {
		if (dir == 6) return 0;
		if (dir == 0) hb_sel = (hb_sel + n - 1) % n;
		else if (dir == 1) hb_sel = (hb_sel + 1) % n;
		else if (dir == 4 && t) { hb_focus = 1; hb_row = nrows(t) > 1; }
	} else {
		struct em_setting *s = hb_row ? &t->p->settings[hb_row - 1] : 0;
		n = nrows(t);
		if (dir == 0) hb_row = (hb_row + n - 1) % n;
		else if (dir == 1) hb_row = (hb_row + 1) % n;
		else if (dir == 6) hb_focus = 0;
		else if (dir == 4) {
			if (s && t->p->on_ok) t->p->on_ok(hb_row - 1);
		} else if (dir < 4 && !s) {
			t->on = !t->on;
			hb_changed = 1;
		} else if (dir < 4 && (n = set_count(s)) > 1) {
			int v = s->value + (dir == 2 ? 1 : -1);
			if (s->count) v = (v + n) % n;                  /* names wrap, numbers stop */
			if (v >= 0 && v < n && v != s->value) {
				s->value = v;
				hb_changed = 1;
				if (t->api >= 8 && t->p->on_setting) t->p->on_setting(hb_row - 1);
			}
		}
	}
	hb_value3[0] = 'a' + (++hb_tick & 15);
	if (hb_provider) fw_data87_update(hb_provider);
	return 1;
}
