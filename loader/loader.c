/* Homebrew plugin loader: finds the .EMP files in C:\PLUGINS, loads the ones
 * that are switched on into the plugin arena, runs the plugins' capture
 * callbacks and shows their settings on Setup > Homebrew. Entry points are
 * the hooks in fw.S.
 *
 * Every card access happens in FILEFGND, the task that executes all file
 * calls (other tasks' fopen/fread are messages to it, and the caller blocks
 * until it answers): the GUI and capture hooks only set flags and FILEFGND
 * acts on them between its messages. */
#include "../sdk/em10.h"

em_file *fw_fopen(const char *path, const char *mode);
int fw_fread(void *buf, int size, int n, em_file *f);
int fw_fwrite(const void *buf, int size, int n, em_file *f);
void fw_fclose(em_file *f);
int fw_is_dir(const char *path);
void fw_src_yc(void *ctx, void *desc);
void fw_src_bayer(void *ctx, void *desc);
void fw_data87_update(void *provider);
void fw_dcache_flush(void);
u32 fw_prop_get(u32 id);
const u8 *fw_chroma_table(void *input);
void fw_lens_focus_post(void *req);
void tr_focus_cb(void);
static void shot_done(void);
static void focus_idle(void), selftest_idle(void);
static u32 now_us(void);
static void diag_log(void);
static void raw_dump_write(void);
static void reg_dump_write(void);
static void sweep_idle(void), sweep_read(void);
static void log_int(s32 v);
void chroma_hook(void *job);
static void reg_full_job(const u32 *ctx, int pre);

/* The arena is 0xFF padding in block 00 (0x7E5FA803-0x7E6A0000), unused by
 * the firmware; it is filled through the uncached view only, so no core
 * holds stale lines of it and code can then run from the cached view. */
#define ARENA_LO 0xbe600000u
#define ARENA_HI 0xbe6a0000u
#define MAXPLUG 16             /* loaded at once */
#define MAXENT 32              /* files in C:\PLUGINS */
#ifndef LOADER_BUILD
#define LOADER_BUILD "?"
#endif
/* the one firmware loader.ld's addresses are right for; a plugin names it
 * in its plugin.toml */
#define FIRMWARE "E-M10 1.4"
#define HB_VTABLE 0x7e4d899c   /* the Homebrew page component's class */

struct emp_header {
	char magic[4];      /* "EMP1" */
	u32 api, text_size, data_size, bss_size, nreloc, entry;
	u32 info_size;      /* EM_INFO_SIZE, or 0: a plugin made before API 8 */
};
#define HEAD_SIZE (sizeof(struct emp_header) + EM_INFO_SIZE)
_Static_assert(sizeof(struct em_info) == EM_INFO_SIZE && HEAD_SIZE % 512 == 0, "em_info");

/* a .EMP file on the card, and its card on the Homebrew page */
enum { P_LOADED, P_OFF, P_FAILED, P_CRASHED };
struct entry {
	char file[32];
	char key[12];                   /* in SETTINGS.TXT: the id, or the file's name */
	const struct em_info *info;     /* NULL for a plugin made before API 8 */
	const char *why;                /* P_FAILED */
	struct em_plugin *p;            /* P_LOADED */
	u8 state;
	u8 on, was_on, dflt;            /* wanted, at power-on, unless SETTINGS.TXT says */
	u8 api;
};

static struct em_plugin plugins[MAXPLUG];
static int nplugins;
static struct entry ents[MAXENT];
static int nents;
static u32 arena = ARENA_LO;
static u32 arena_hi = ARENA_HI;    /* em_info of plugins that did not load is kept above */
static int arena_full;             /* an alloc failed */
static volatile int loaded;    /* FILEFGND gave up or finished loading */
static int load_tries;
#define LOAD_TRIES 200        /* FILEFGND messages to wait for a mounted card */
static volatile int develop_pending;

/* Setup > Homebrew (hbui.c) */
static void *volatile hb_this, *volatile hb_provider;
static volatile int hb_dirty, log_dirty;
static int hb_changed;       /* a value changed while the page is open */

/* emulator self-test: em10emu pokes a picture (and optionally a raw frame
 * in IMGPRO_CTRL_SRC form) here (plugins/test/selftest.py) */
volatile u32 selftest_addr, selftest_w, selftest_h, selftest_done;
u32 selftest_raw[16];
/* and one of: 1 a picture is finished (the plugins' on_shot), 2
 * focus_step(selftest_arg), 3 the HTTP server's unknown-CGI hook on the
 * request text at selftest_arg, 4 the colour stage hook (the plugins' on_hw)
 * on the job at selftest_arg; FILEFGND runs it and counts it off */
volatile u32 selftest_cmd, selftest_arg, selftest_cmds;

static char logbuf[8192];
static int loglen, log_old;     /* log_old: PLUGINS.LOG's size at power-on */

void *memcpy(void *d, const void *s, u32 n)
{
	u8 *o = d;
	const u8 *i = s;
	while (n--) *o++ = *i++;
	return d;
}

void *memset(void *d, int c, u32 n)
{
	u8 *p = d;
	while (n--) *p++ = c;
	return d;
}

void *memmove(void *d, const void *s, u32 n)
{
	u8 *o = d;
	const u8 *i = s;
	if (o < i) return memcpy(d, s, n);
	while (n--) o[n] = i[n];
	return d;
}

int strlen(const char *s)
{
	int n = 0;
	while (s[n]) n++;
	return n;
}

static int streq_n(const char *a, const char *b, int n)
{
	while (n--) {
		char x = *a++, y = *b++;
		if (x >= 'a' && x <= 'z') x -= 32;
		if (y >= 'a' && y <= 'z') y -= 32;
		if (x != y) return 0;
		if (!x) return 1;
	}
	return 1;
}

/* little-endian word at any byte address (the CPU needs words on 4) */
static u32 rd32(const u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24;
}

static void wr32(u8 *p, u32 v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

static void log_str(const char *s)
{
	while (*s && loglen < (int)sizeof logbuf - 2) logbuf[loglen++] = *s++;
}

static void log_num(u32 v)
{
	char b[12];
	int i = 11;
	b[i] = 0;
	do b[--i] = '0' + v % 10; while ((v /= 10) && i);
	log_str(b + i);
}

static void api_log(const char *msg)
{
	log_str(msg);
	log_str("\r\n");
	log_dirty = 1;
}

/* The firmware's fopen "wb" does not shorten a file, so what the last
 * session left behind the new end is covered with blank lines. */
static void log_flush(void)
{
	if (!loglen) return;
	em_file *f = fw_fopen("C:\\PLUGINS\\PLUGINS.LOG", "wb");
	if (!f) return;
	int n = loglen > log_old ? loglen : log_old;
	memset(logbuf + loglen, '\n', n - loglen);
	fw_fwrite(logbuf, 1, n, f);
	fw_fclose(f);
}

static void *api_alloc(u32 size)
{
	u32 p = (arena + 31) & ~31u;
	if (p > arena_hi || size > arena_hi - p) {
		arena_full = 1;
		return 0;
	}
	arena = p + size;
	return (void *)p;
}

/* property 0x2A5 of the current Picture Mode, read on cpu0 (the settings
 * store is cpu0's) and kept in this uncached word for every core */
static volatile u32 picture_extra;

static u32 api_picture_extra(void)
{
	return picture_extra;
}

/* the adjustments the camera develops with (properties 8, 7, 0x3B and 0x69,
 * the tone the gradation setting stores: -1 Low Key, 0 Normal or Auto, 1
 * High Key), logged when the Picture Mode's 0x2A5 changes: the Flat entry
 * forces them (fw.S _tr_pmadj) and nothing on the camera's screens shows
 * the result */
static volatile u32 mode_seen = ~0u, mode_adj[4], mode_new;

void mode_changed(void)
{
	u32 e = fw_prop_get(0x2a5);
	picture_extra = e;
	if (e == mode_seen) return;
	mode_seen = e;
	mode_adj[0] = fw_prop_get(8);
	mode_adj[1] = fw_prop_get(7);
	mode_adj[2] = fw_prop_get(0x3b);
	mode_adj[3] = fw_prop_get(0x69);
	mode_new = 1;
}

/* fw.S _tr_pmadj: the Picture Mode value whose adjustments are being set */
u32 pm_value;

static void api_parallel(void (*fn)(void *arg, u32 part), void *arg, u32 nparts);
static void api_focus_step(int pulses);
u32 fw_call(struct em_fwcall *c);
static int api_edit_text(const char *title, char *buf, u32 size, void (*done)(int ok));

static const struct em_api api = {
	EM_API_VERSION, fw_fopen, fw_fread, fw_fwrite, fw_fclose, api_log, api_alloc,
	api_picture_extra, api_parallel, api_focus_step, fw_call, api_edit_text, now_us,
};

/* ---- SETTINGS.TXT ----
 * One "KEY Label=Option" per line for each setting, and "KEY=On", "KEY=Off"
 * or "KEY=Crashed" for a plugin that is not at its default. Lines of plugins
 * that are not loaded are kept, so a plugin that is switched off or off the
 * card gets its settings back later. */
#define SETMAX 4096
static char *set_text, *set_next;       /* SETMAX + 1 bytes each, in the arena */
static int set_size;                    /* the file's length, blank tail included */

static int is_eol(char c) { return c == '\r' || c == '\n' || !c; }

/* the line's end; *key, *eq: how long its key is and where its = is (or the end) */
static const char *line_split(const char *l, int *key, const char **eq)
{
	const char *e = l;
	*key = -1;
	*eq = 0;
	for (; !is_eol(*e); e++) {
		if (*key < 0 && (*e == ' ' || *e == '=')) *key = e - l;
		if (!*eq && *e == '=') *eq = e;
	}
	if (*key < 0) *key = e - l;
	if (!*eq) *eq = e;
	return e;
}

static const char *next_line(const char *e)
{
	while (*e == '\r' || *e == '\n') e++;
	return e;
}

static int key_is(const char *l, int n, const char *key)
{
	return strlen(key) == n && streq_n(l, key, n);
}

/* how many values a setting has, and value v as text */
static int set_count(const struct em_setting *s)
{
	if (s->count) return s->count;
	const struct em_range *r = em_range(s);
	int n = r && r->step > 0 ? (r->max - r->min) / r->step + 1 : 1;
	return n < 1 ? 1 : n > 256 ? 256 : n;
}

static const char *set_name(const struct em_setting *s, int v, int unit, char b[24])
{
	if (v >= set_count(s)) return "?";
	if (s->count) return s->names[v];
	const struct em_range *r = em_range(s);
	if (!r) return "?";
	int x = r->min + v * r->step, i = 7, n = 0;
	char t[8];
	u32 m = x < 0 ? -x : x;
	t[i] = 0;
	do t[--i] = '0' + m % 10; while ((m /= 10) && i > 1);
	if (x < 0) t[--i] = '-';
	while (t[i]) b[n++] = t[i++];
	for (const char *u = unit ? r->unit : 0; u && *u && n < 23; ) b[n++] = *u++;
	b[n] = 0;
	return b;
}

static void settings_load(void)
{
	if (!set_text) {
		set_text = api_alloc(SETMAX + 1);
		set_next = api_alloc(SETMAX + 1);
	}
	set_text[0] = 0;
	em_file *f = fw_fopen("C:\\PLUGINS\\SETTINGS.TXT", "r");
	if (!f) return;
	int n = fw_fread(set_text, 1, SETMAX, f);
	fw_fclose(f);
	if (n < 0) n = 0;
	set_size = n;
	set_text[n] = 0;
}

/* a plugin's saved values, after its em_main */
static void settings_apply(struct em_plugin *p)
{
	const char *eq;
	char b[24];
	int nk;
	for (const char *l = set_text, *e; *l; l = next_line(e)) {
		e = line_split(l, &nk, &eq);
		if (l + nk == eq || !key_is(l, nk, p->name)) continue;
		for (u32 k = 0; k < p->nsettings; k++) {
			struct em_setting *s = &p->settings[k];
			if (!key_is(l + nk + 1, eq - l - nk - 1, s->label)) continue;
			for (int v = 0, n = set_count(s); v < n; v++)
				if (key_is(eq + 1, e - eq - 1, set_name(s, v, 0, b))) s->value = v;
		}
	}
}

/* 0 off, 1 on, 2 crashed, -1 when the file does not say */
static int settings_on(const char *key)
{
	const char *eq;
	int nk, r = -1;
	for (const char *l = set_text, *e; *l; l = next_line(e)) {
		e = line_split(l, &nk, &eq);
		if (l + nk != eq || !key_is(l, nk, key)) continue;
		int n = e - eq - 1;
		if (key_is(eq + 1, n, "On")) r = 1;
		else if (key_is(eq + 1, n, "Off")) r = 0;
		else if (key_is(eq + 1, n, "Crashed")) r = 2;
	}
	return r;
}

static int set_put(int n, const char *s, int len)
{
	for (int i = 0; i < len && n < SETMAX; i++) set_next[n++] = s[i];
	return n;
}

static void settings_write(void)
{
	int n = 0, nk;
	const char *eq;
	char b[24];
	for (int i = 0; i < nents; i++) {
		struct entry *t = &ents[i];
		const char *v = t->state == P_CRASHED && !t->on ? "=Crashed\r\n" : t->on ? "=On\r\n" : "=Off\r\n";
		if (t->state != P_CRASHED && t->on == t->dflt) continue;
		n = set_put(n, t->key, strlen(t->key));
		n = set_put(n, v, strlen(v));
	}
	for (int i = 0; i < nplugins; i++) {
		struct em_plugin *p = &plugins[i];
		for (u32 k = 0; k < p->nsettings; k++) {
			const char *parts[] = { p->name, " ", p->settings[k].label, "=",
						set_name(&p->settings[k], p->settings[k].value, 0, b), "\r\n" };
			for (int j = 0; j < 6; j++) n = set_put(n, parts[j], strlen(parts[j]));
		}
	}
	for (const char *l = set_text, *e; *l; l = next_line(e)) {
		int ours = 0;
		e = line_split(l, &nk, &eq);
		if (!is_eol(*eq)) {
			if (l + nk == eq)
				for (int i = 0; i < nents; i++) ours |= key_is(l, nk, ents[i].key);
			else
				for (int i = 0; i < nplugins; i++) ours |= key_is(l, nk, plugins[i].name);
		} else if (*l != '#') {
			ours = 1;                       /* not a line of this file */
		}
		if (ours || n + (e - l) + 2 > SETMAX) continue;
		n = set_put(n, l, e - l);
		n = set_put(n, "\r\n", 2);
	}
	set_next[n] = 0;
	em_file *f = fw_fopen("C:\\PLUGINS\\SETTINGS.TXT", "wb");
	if (!f) return;
	if (set_size < n) set_size = n;
	memset(set_next + n, '\n', set_size - n);       /* see log_flush */
	fw_fwrite(set_next, 1, set_size, f);
	fw_fclose(f);
	set_next[n] = 0;
	char *t = set_text;
	set_text = set_next;
	set_next = t;
}

/* ---- the plugins on the card ---- */

/* findfirst and friends (notes/network.md): run here, in FILEFGND, they go
 * straight to the FAT layer */
struct find {
	u32 attr;               /* FAT attributes */
	u32 time[3];
	u32 size, pad;
	char name[256];
};
_Static_assert(sizeof(struct find) == 280, "find block");
#define ATTR_SKIP 0x1a          /* hidden, volume label, directory */

static int find_call(u32 fn, u32 regs, u32 imm, u32 d0, const void *a0, void *a1)
{
	struct em_fwcall c;
	memset(&c, 0, sizeof c);
	c.fn = fn;
	c.regs = regs;
	c.imm = imm;
	c.d0 = d0;
	c.a0 = (u32)a0;
	c.a1 = (u32)a1;
	return (int)fw_call(&c);
}
#define find_first(pattern, f) find_call(0x7de9e823, 0xb0, 0x20, 0, pattern, f)
#define find_next(h, f) find_call(0x7de9e8be, 0xb0, 0x10, h, f, 0)
#define find_close(h) find_call(0x7de9e921, 0xa0, 0x0c, h, 0, 0)

static int name_cmp(const char *a, const char *b)
{
	for (;; a++, b++) {
		int x = *a, y = *b;
		if (x >= 'a' && x <= 'z') x -= 32;
		if (y >= 'a' && y <= 'z') y -= 32;
		if (x != y || !x) return x - y;
	}
}

/* fills ents[] in name order; -1 when there is no card or no folder yet */
static int scan(void)
{
	static struct find f;
	memset(&f, 0, sizeof f);
	int h = find_first("C:\\PLUGINS\\*", &f), extra = 0;
	if (h == -1) return -1;
	do {
		int n = strlen(f.name);
		if (f.attr & ATTR_SKIP || f.name[0] == '.') continue;
		if (!name_cmp(f.name, "PLUGINS.LOG"))
			log_old = f.size < sizeof logbuf ? (int)f.size : (int)sizeof logbuf;
		if (n < 5 || name_cmp(f.name + n - 4, ".EMP")) continue;
		if (nents == MAXENT || n >= (int)sizeof ents[0].file) { extra++; continue; }
		int i = nents++;
		for (; i && name_cmp(f.name, ents[i - 1].file) < 0; i--) ents[i] = ents[i - 1];
		memset(&ents[i], 0, sizeof ents[i]);
		memcpy(ents[i].file, f.name, n + 1);
	} while (!find_next(h, &f));
	find_close(h);
	log_str("E-M10 plugin loader " LOADER_BUILD ", API ");
	log_num(EM_API_VERSION);
	log_str(", " FIRMWARE ", ");
	log_num(nents);
	api_log(" plugins on the card");
	if (extra) {
		log_num(extra);
		api_log(" more left out: over 32 files, or a name over 31 characters");
	}
	return 0;
}

/* STARTING.TXT names the plugin whose em_main is running. A name still in it
 * at power-on is a plugin the camera did not survive starting. Always the
 * same length, so after the first time only its one sector changes. */
#define START_LEN 64
static char start_buf[START_LEN + 1];

static void start_mark(const char *file)
{
	int n = 0;
	for (; file[n] && n < START_LEN - 2; n++) start_buf[n] = file[n];
	memset(start_buf + n, ' ', START_LEN - 2 - n);
	start_buf[START_LEN - 2] = '\r';
	start_buf[START_LEN - 1] = '\n';
	em_file *f = fw_fopen("C:\\PLUGINS\\STARTING.TXT", "wb");
	if (!f) return;
	fw_fwrite(start_buf, 1, START_LEN, f);
	fw_fclose(f);
}

static void start_read(void)
{
	start_buf[0] = 0;
	em_file *f = fw_fopen("C:\\PLUGINS\\STARTING.TXT", "r");
	if (!f) return;
	int n = fw_fread(start_buf, 1, START_LEN, f);
	fw_fclose(f);
	while (n > 0 && start_buf[n - 1] <= ' ') n--;
	start_buf[n < 0 ? 0 : n] = 0;
}

static const char why_firmware[] = "it is for other firmware", why_api[] = "it needs a newer plugin loader";

static u32 crc32(const u8 *p, u32 n)
{
	static const u32 t[16] = {
		0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
		0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c,
	};
	u32 c = ~0u;
	while (n--) {
		c ^= *p++;
		c = c >> 4 ^ t[c & 15];
		c = c >> 4 ^ t[c & 15];
	}
	return ~c;
}

static int read_all(u32 to, u32 n, em_file *f)
{
	u32 got = 0;
	while (got < n) {
		u32 want = n - got < 0x8000 ? n - got : 0x8000;
		int k = fw_fread((void *)(to + got), 1, want, f);
		if (k <= 0) break;
		got += k;
		if ((u32)k < want) break;
	}
	return got;
}

static int entry_end(struct entry *t, int state, const char *why)
{
	t->state = state;
	t->why = why;
	api_log(why);
	return state;
}

/* The file goes straight into the arena in whole sectors, as the card
 * driver reads them; text then runs where it landed and data follows it. */
static int load_file(struct entry *t, em_file *f, u32 base, int crashed)
{
	static const char *const no_room = "not enough plugin memory left";
	struct emp_header *h = (struct emp_header *)base;
	if (base > arena_hi || arena_hi - base < HEAD_SIZE) return entry_end(t, P_FAILED, no_room);
	u32 got = read_all(base, HEAD_SIZE, f);
	int magic = got >= sizeof *h && h->magic[0] == 'E' && h->magic[1] == 'M' && h->magic[2] == 'P' && h->magic[3] == '1';
	struct em_info *info = 0;
	if (magic && h->info_size == EM_INFO_SIZE && got == HEAD_SIZE) {
		info = (struct em_info *)(base + sizeof *h);
		if (info->version != 1) info = 0;
	}
	int n = strlen(t->file) - 4;
	if (info) {
		info->id[8] = info->name[16] = info->ver[11] = info->author[23] = info->desc[159] = 0;
		for (int i = 0; i < 4; i++) info->firmware[i][15] = 0;
		if (info->id[0]) n = 0;
	}
	for (int i = 0; i < n && i < 11; i++) t->key[i] = t->file[i];
	if (!n) memcpy(t->key, info->id, 9);
	t->info = info;
	t->api = magic ? h->api : 0;
	t->dflt = !(info && info->flags & EM_INFO_OFF);
	int on = settings_on(t->key);
	t->on = t->was_on = on < 0 ? t->dflt : on == 1;
	if (!magic) return entry_end(t, P_FAILED, "it is not a plugin file");

	for (struct entry *o = ents; o < t; o++)
		if (!name_cmp(o->key, t->key)) {
			t->on = t->was_on = o->on;
			return entry_end(t, P_FAILED, "another file on the card is the same plugin");
		}
	if (info) {
		int ok = 0;
		for (int i = 0; i < 4; i++) ok |= !name_cmp(info->firmware[i], FIRMWARE);
		if (!ok) return entry_end(t, P_FAILED, why_firmware);
	}
	if (h->api < 1 || h->api > EM_API_VERSION) return entry_end(t, P_FAILED, why_api);
	if (crashed || on == 2) {
		t->on = t->was_on = 0;
		if (crashed) hb_dirty = 1;
		return entry_end(t, P_CRASHED, "left off: the camera stopped while starting it");
	}
	if (!t->on) return entry_end(t, P_OFF, "switched off");
	if (nplugins == MAXPLUG) return entry_end(t, P_FAILED, "16 plugins are loaded already");

	const u32 most = ARENA_HI - ARENA_LO;
	if (h->text_size > most || h->data_size > most || h->bss_size > most || h->nreloc > most / 4
	    || h->text_size < h->info_size || h->entry >= h->text_size || (h->text_size | h->data_size) & 3)
		return entry_end(t, P_FAILED, "the file is damaged");
	u32 text = base + sizeof *h, data = text + h->text_size;
	u32 *rel = (u32 *)(data + h->data_size);
	u32 size = sizeof *h + h->text_size + h->data_size + 4 * h->nreloc;
	u32 end = data + h->data_size + h->bss_size, whole = base + ((size + 511) & ~511u);
	if ((end > whole ? end : whole) > arena_hi) return entry_end(t, P_FAILED, no_room);
	if (got == HEAD_SIZE && size > got) got += read_all(base + got, ((size + 511) & ~511u) - got, f);
	if (got != size) return entry_end(t, P_FAILED, "the file is damaged");
	if (info) {
		u32 crc = info->crc;
		info->crc = 0;
		if (crc32((const u8 *)base, size) != crc) return entry_end(t, P_FAILED, "the file is damaged");
	}
	u32 ctext = (u32)EM_CACHED(text);
	for (u32 r = 0; r < h->nreloc; r++) {
		/* most rebased words are immediates inside instructions, at any
		 * byte offset, and the CPU faults on a misaligned word access */
		u32 at = rel[r] & 0x7fffffff;
		if (at + 4 > (rel[r] >> 31 ? h->data_size : h->text_size)) return entry_end(t, P_FAILED, "the file is damaged");
		u8 *w = (u8 *)((rel[r] >> 31 ? data : text) + at);
		u32 v = rd32(w);
		wr32(w, v >= 0x10000000 ? v - 0x10000000 + data : v + ctext);
	}
	memset((void *)(data + h->data_size), 0, h->bss_size);
	u32 before = arena, sizes = h->text_size, rest = h->data_size + h->bss_size;
	arena = end;
	arena_full = 0;

	struct em_plugin *p = &plugins[nplugins];
	memset(p, 0, sizeof *p);
	start_mark(t->file);
	int (*entry)(const struct em_api *, struct em_plugin *) = (void *)(ctext + h->entry);
	int rc = entry(&api, p);
	if (rc) {
		log_str("em_main returned ");
		log_int(rc);
		log_str(", ");
		arena = before;
		return entry_end(t, P_FAILED, arena_full ? no_room : "it stopped in its own start-up (em_main)");
	}
	if (info || !p->name) p->name = t->key;
	t->p = p;
	settings_apply(p);
	/* the capture hooks and the page go by nplugins */
	nplugins++;
	t->state = P_LOADED;
	log_str("loaded ");
	log_str(p->name);
	if (info) {
		log_str(" ");
		log_str(info->ver);
	}
	log_str(", ");
	log_num(sizes);
	log_str("+");
	log_num(rest);
	api_log(" bytes");
	for (u32 k = 0; h->api >= 8 && p->on_setting && k < p->nsettings; k++) p->on_setting(k);
	return P_LOADED;
}

static void load_one(struct entry *t, int crashed)
{
	char path[48] = "C:\\PLUGINS\\";
	memcpy(path + strlen(path), t->file, strlen(t->file) + 1);
	log_str(t->file);
	log_str(": ");
	u32 base = (arena + 511) & ~511u;
	em_file *f = fw_fopen(path, "r");
	if (!f) {
		/* the firmware lists long file names but only opens 8.3 ones */
		int n = strlen(t->file) - 4, bad = n > 8;
		for (int i = 0; i < n; i++) bad |= t->file[i] == ' ' || t->file[i] == '.';
		memcpy(t->key, t->file, 11);
		t->on = t->was_on = t->dflt = 1;
		entry_end(t, P_FAILED, bad ? "rename the file: up to 8 letters, no spaces" : "the file cannot be opened");
		return;
	}
	if (load_file(t, f, base, crashed) != P_LOADED && t->info) {
		/* the next plugin lands on top of it */
		arena_hi = (arena_hi - EM_INFO_SIZE) & ~31u;
		memmove((void *)arena_hi, t->info, EM_INFO_SIZE);
		t->info = (const struct em_info *)arena_hi;
	}
	fw_fclose(f);
}

static int load_all(void)
{
	if (scan()) return -1;
	settings_load();
	start_read();
	char crashed[START_LEN + 1];
	memcpy(crashed, start_buf, sizeof crashed);
	for (int i = 0; i < nents; i++) load_one(&ents[i], crashed[0] && !name_cmp(crashed, ents[i].file));
	if (start_buf[0]) start_mark("");
	return 0;
}

/* FILEFGND, at the top of its message loop: load once a card answers,
 * then save settings and the log when the other hooks ask for it. A card
 * without a PLUGINS folder looks the same as one not mounted yet, so loading
 * gives up after LOAD_TRIES messages. */
void file_idle(void)
{
	if (!loaded) {
		mode_changed();
		if (load_all() == 0 || ++load_tries >= LOAD_TRIES) {
			sweep_read();
			loaded = 1;
			log_dirty = 1;
		}
	}
	if (loaded) selftest_idle();
	focus_idle();
	diag_log();
	raw_dump_write();
	reg_dump_write();
	sweep_idle();
	if (hb_dirty) {
		hb_dirty = 0;
		settings_write();
	}
	if (log_dirty) {
		log_dirty = 0;
		log_flush();
	}
}

/* ---- capture diagnostics ----
 * No picture can be taken in em10emu, so these record what the camera's
 * capture path really does: every distinct name passed to the rec module's
 * trace call (sub_7DE3E19C, at the top of each rec_* function) with a count
 * and the core, and what the develop and JPEG hooks saw. FILEFGND writes
 * them to PLUGINS.LOG; closing the Homebrew page adds the counts since the
 * last close and wakes FILEFGND to write the log. */
#define NTRACE 96
static const char *volatile tr_name[NTRACE];
static volatile u32 tr_count[NTRACE], tr_shown[NTRACE], tr_cpu[NTRACE];
static volatile int tr_n, tr_logged;
static volatile u32 n_develop, n_jpeg, n_ran, n_forced, develop_cpu, jpeg_cpu;
static volatile u32 n_hw, hw_seen[4][10], hw_after[4][8];   /* chroma_hook */
/* per picture: the register images hooked while it was being made */
#define NSHOTLOG 20
static volatile u32 n_shots, in_shot, shot_img[NSHOTLOG][3][3], shot_logged;
#define TRACE_JPEG_MAKE ((const char *)0x7df43c14)      /* "rec_jpeg_make_image" */
#define TRACE_FINISH ((const char *)0x7df41908)         /* "rec_make_image_finish" */
static volatile u32 jpeg_info[8];
static volatile int jpeg_info_new;

static u32 cpu_id(void)
{
	return *(volatile u32 *)0x8050;
}

void rec_trace(const char *name)
{
	if (name == TRACE_JPEG_MAKE) in_shot = 1;
	if (name == TRACE_FINISH) {
		in_shot = 0;
		n_shots++;
		shot_done();
	}
	int n = tr_n;
	for (int i = 0; i < n; i++)
		if (tr_name[i] == name) {
			tr_count[i]++;
			return;
		}
	if (n < NTRACE) {
		tr_name[n] = name;
		tr_count[n] = 1;
		tr_cpu[n] = cpu_id();
		tr_n = n + 1;
	}
}

static void log_hex(u32 v)
{
	char b[9];
	for (int i = 7; i >= 0; i--, v >>= 4) b[i] = "0123456789abcdef"[v & 15];
	b[8] = 0;
	log_str(b);
}

/* trace names are firmware strings; anything else is shown as an address */
static void log_name(const char *s)
{
	u32 a = (u32)s;
	if (a < 0x7d991020 || a >= 0x7eb91000) { log_hex(a); return; }
	for (int i = 0; s[i] && i < 48; i++) {
		char c[2] = { s[i], 0 };
		log_str(c);
	}
}

static void log_int(s32 v)
{
	if (v < 0) {
		log_str("-");
		v = -v;
	}
	log_num(v);
}

/* ---- lens focus (API 5) ----
 * The debug shell's `lens focus MODE VALUE` builds a request {callback, 0,
 * u16 mode, value} and hands it to lens_focus_post (0x7DAC0AB2), which
 * queues it for the lens task; that task fills in the lens's answer and
 * calls the callback (a0 = the request, d0 = status). The shell takes its
 * request from the lens module's pool and frees it in the callback; this
 * one is static, so one move is under way at a time. Mode 4 is
 * LENS_FOCUS_MODE_PLS_OFST: move by `value` pulses (16 bits, signed).
 *
 * The lens module's pool and queue are guarded by cpu0's interrupt lock, so
 * the request is only ever made by FILEFGND: a plugin (rec task) or the
 * exec_focus.cgi hook (an HTTP server task, whatever its core) adds to its
 * own counter and makes one file request, which brings FILEFGND through its
 * loop head. Every word has one writer. */
#define FOCUS_PLS_OFST 4
#define FOCUS_TIMEOUT 3000000         /* us without an answer before the next move may go */
#define NFOCUSLOG 8
static u32 focus_req[0x78 / 4];
static volatile s32 focus_want[2];    /* pulses asked for by the plugins, by the CGI */
static s32 focus_sent[2];             /* FILEFGND: how much of each it has passed on */
static volatile u32 focus_busy, focus_t0;
static volatile s32 focus_moving;
static volatile u32 focus_res[NFOCUSLOG][5], focus_answers;   /* lens task: move, status, result, encoders, distance */
static u32 focus_logged;

/* the request's callback, on the lens task (fw.S tr_focus_cb) */
void focus_done(const u32 *req, u32 status)
{
	volatile u32 *e = focus_res[focus_answers % NFOCUSLOG];
	e[0] = focus_moving;
	e[1] = status & 0xffff;
	e[2] = req[0x38 / 4];
	e[3] = req[0x40 / 4];               /* ZM_ENC | FC_ENC << 16 */
	e[4] = req[0x3c / 4];               /* OBJ_DST */
	focus_answers++;
	focus_busy = 0;
}

static void focus_idle(void)
{
	while (focus_logged != focus_answers) {
		if (focus_answers - focus_logged > NFOCUSLOG) focus_logged = focus_answers - NFOCUSLOG;
		volatile u32 *e = focus_res[focus_logged++ % NFOCUSLOG];
		log_str("focus ");
		log_int((s32)e[0]);
		log_str(": status ");
		log_hex(e[1]);
		log_str(" result ");
		log_hex(e[2]);
		log_str(" zoom enc ");
		log_num(e[3] & 0xffff);
		log_str(" focus enc ");
		log_num(e[3] >> 16);
		log_str(" distance ");
		log_hex(e[4]);
		api_log("");
	}
	if (focus_busy) {
		if (((focus_t0 - now_us()) & 0x3fffffff) < FOCUS_TIMEOUT) return;
		log_str("focus ");
		log_int(focus_moving);
		api_log(": no answer from the lens task");
		focus_busy = 0;
	}
	s32 n = 0;
	for (int i = 0; i < 2; i++) {
		s32 w = focus_want[i];
		n += w - focus_sent[i];
		focus_sent[i] = w;
	}
	if (!n) return;
	if (n > 32767) n = 32767;
	if (n < -32767) n = -32767;
	memset(focus_req, 0, sizeof focus_req);
	focus_req[0] = (u32)tr_focus_cb;
	focus_req[2] = FOCUS_PLS_OFST;       /* a u16 at +8 */
	focus_req[3] = (u32)n;
	focus_moving = n;
	focus_t0 = now_us();
	focus_busy = 1;
	fw_lens_focus_post(focus_req);
}

static void api_focus_step(int pulses)
{
	focus_want[0] += pulses;
	fw_is_dir("C:\\PLUGINS");
}

/* The HTTP server found no handler for a .cgi name (fw.S _tr_cgi; `req` is
 * the request from the name on). exec_focus.cgi?move=N moves the focus by N
 * pulses; a nonzero return has the server answer it as get_connectmode.cgi
 * (200 and that small XML), 0 leaves the request to the stock "not
 * supported" answer. Moves sent while the lens is still at the last one go
 * out with the next request (move=0 does that alone). */
static volatile u32 n_cgi_focus;

int cgi_unknown(const char *req)
{
	static const char name[] = "exec_focus.cgi";
	if (*req == '/') req++;
	for (int i = 0; name[i]; i++)
		if (req[i] != name[i]) return 0;
	const char *q = req + sizeof name - 1;
	s32 n = 0;
	for (int i = 0; i < 64 && q[i] && q[i] != ' ' && q[i] != '\r' && q[i] != '\n'; i++) {
		if (q[i] != 'm' || q[i + 1] != 'o' || q[i + 2] != 'v' || q[i + 3] != 'e' || q[i + 4] != '=') continue;
		const char *d = q + i + 5;
		int neg = *d == '-';
		if (neg || *d == '+') d++;
		while (*d >= '0' && *d <= '9' && n < 100000) n = n * 10 + *d++ - '0';
		if (n > 32767) n = 32767;
		if (neg) n = -n;
		break;
	}
	focus_want[1] += n;
	n_cgi_focus++;
	fw_is_dir("C:\\PLUGINS");
	return 1;
}

/* rec task: a picture is finished (rec_make_image_finish) */
static void shot_done(void)
{
	if (!loaded) return;
	for (int i = 0; i < nplugins; i++)
		if (plugins[i].on_shot) plugins[i].on_shot(n_shots);
}

static void selftest_idle(void)
{
	u32 c = selftest_cmd;
	if (!c) return;
	selftest_cmd = 0;
	int r = 0;
	if (c == 1) {
		n_shots++;
		shot_done();
	} else if (c == 2) {
		api_focus_step((int)selftest_arg);
	} else if (c == 3) {
		r = cgi_unknown((const char *)selftest_arg);
	} else if (c == 4) {
		chroma_hook((void *)selftest_arg);
	}
	selftest_cmds++;
	log_str("selftest ");
	log_num(c);
	log_str(" -> ");
	log_int(r);
	api_log("");
}

static void diag_log(void)
{
	if (mode_new) {
		mode_new = 0;
		log_str("picture mode: extra ");
		log_hex(mode_seen);
		static const char *const what[] = { " contrast ", " sharpness ", " saturation ", " tone " };
		for (int i = 0; i < 4; i++) {
			log_str(what[i]);
			log_int((s8)mode_adj[i]);
		}
		api_log("");
	}
	while (tr_logged < tr_n) {
		int i = tr_logged++;
		log_str("rec ");
		log_name(tr_name[i]);
		log_str(" cpu");
		log_num(tr_cpu[i]);
		api_log("");
	}
	while (shot_logged < n_shots && shot_logged < NSHOTLOG) {
		volatile u32 (*e)[3] = shot_img[shot_logged];
		log_str("shot ");
		log_num(shot_logged++);
		for (int k = 0; k < 3 && e[k][0]; k++) {
			log_str(k ? "; " : ": image ");
			log_hex(e[k][0]);
			log_str(" flags ");
			log_hex(e[k][1]);
			log_str(" key mode ");
			log_num(e[k][2]);
		}
		api_log("");
	}
	static u32 hw_logged;
	while (hw_logged < 4 && hw_seen[hw_logged][0]) {
		volatile u32 *h = hw_seen[hw_logged++];
		log_str("yc stage image at");
		for (int i = 0; i < 10; i++) {
			log_str(" ");
			log_hex(h[i]);
		}
		api_log("");
	}
	if (jpeg_info_new) {
		jpeg_info_new = 0;
		log_str("jpeg hook #");
		log_num(jpeg_info[0]);
		log_str(" cpu");
		log_num(jpeg_cpu);
		log_str(" pending ");
		log_num(jpeg_info[1]);
		log_str(" src ");
		log_hex(jpeg_info[2]);
		log_str(" fmt ");
		log_hex(jpeg_info[3]);
		log_str(" mem ");
		log_num(jpeg_info[4]);
		log_str(" use ");
		log_num(jpeg_info[5]);
		log_str("x");
		log_num(jpeg_info[6]);
		log_str(" ran ");
		log_num(jpeg_info[7]);
		api_log("");
	}
}

static void diag_counts(void)
{
	log_str("counts: develop ");
	log_num(n_develop);
	log_str(" (cpu");
	log_num(develop_cpu);
	log_str(") jpeg ");
	log_num(n_jpeg);
	log_str(" plugins ran ");
	log_num(n_ran);
	log_str(" forced ");
	log_num(n_forced);
	log_str(" hw ");
	log_num(n_hw);
	api_log("");
	for (int n = 0; n < 4 && hw_seen[n][0]; n++) {
		log_str("yc after ");
		log_hex(hw_seen[n][0]);
		for (int i = 0; i < 8; i++) {
			log_str(" ");
			log_hex(hw_after[n][i]);
		}
		if (n < 3 && hw_seen[n + 1][0]) api_log("");
	}
	api_log("");
	for (int i = 0; i < tr_n; i++) {
		u32 c = tr_count[i];
		if (c == tr_shown[i]) continue;
		log_str("  ");
		log_name(tr_name[i]);
		log_str(" +");
		log_num(c - tr_shown[i]);
		api_log("");
		tr_shown[i] = c;
	}
}

/* ---- image processor ----
 * sub_7DE10D0B has just filled the chroma registers of the YC stage's
 * register image (job+0x10 points to it) from the picture mode; plugins may
 * change it. Runs on cpu2. The first few images are kept for the log. */
/* The chroma curve words as sub_7DE10D0B builds them from the table
 * sub_7DE10B0C picks for the picture mode: x[16], y[16], slope[17], pad,
 * twice; word 0 is slope[0] << 16, word 1+i is x[i] | y[i] << 8 |
 * slope[i+1] << 16. No table means the neutral fill. */
static void fw_chroma(void *input, u32 *w)
{
	const u8 *t = fw_chroma_table(input);
	for (int h = 0; h < 2; h++, w += 17) {
		if (!t) {
			for (int i = 0; i < 17; i++) w[i] = 0x800000;
			continue;
		}
		const u8 *x = t + 0x32 * h, *y = x + 0x10, *sl = x + 0x20;
		w[0] = (u32)sl[0] << 16;
		for (int i = 0; i < 16; i++) w[1 + i] = x[i] | (u32)y[i] << 8 | (u32)sl[i + 1] << 16;
	}
}

void chroma_hook(void *job)
{
	u32 *yc = *(u32 **)((u8 *)job + 0x10);
	if (!yc) return;
	n_hw++;
	/* one log entry per distinct register image, as first seen */
	for (int n = 0; n < 4; n++) {
		if (hw_seen[n][0] == (u32)yc) break;
		if (hw_seen[n][0]) continue;
		hw_seen[n][1] = yc[0];
		hw_seen[n][2] = yc[0x29];
		hw_seen[n][3] = yc[0x2e];
		for (int i = 0; i < 5; i++) hw_seen[n][4 + i] = yc[0x4b + i];
		hw_seen[n][9] = cpu_id();
		hw_seen[n][0] = (u32)yc;
		break;
	}
	if (!loaded) return;
	u32 curves[34];
	int have = 0;
	for (int i = 0; i < nplugins; i++) {
		if (!plugins[i].on_hw) continue;
		if (!have) {
			fw_chroma(*(void **)((u8 *)job + 4), curves);
			have = 1;
		}
		plugins[i].on_hw(yc, curves, n_shots);
	}
	if (in_shot && n_shots < NSHOTLOG)
		for (int k = 0; k < 3; k++) {
			volatile u32 *e = shot_img[n_shots][k];
			if (e[0] && e[0] != (u32)yc) continue;
			e[0] = (u32)yc;
			e[1] = yc[0];
			e[2] = yc[0x4f];
			break;
		}
	/* the same images after the plugins, as last seen */
	for (int n = 0; n < 4; n++) {
		if (hw_seen[n][0] != (u32)yc) continue;
		hw_after[n][0] = yc[0];
		hw_after[n][1] = yc[0x2e];
		for (int i = 0; i < 5; i++) hw_after[n][2 + i] = yc[0x4b + i];
		hw_after[n][7] = have ? curves[5] : 0xdead;
	}
}

/* ---- capture ---- */

static int plugins_active(void)
{
	for (int i = 0; i < nplugins; i++) {
		struct em_plugin *p = &plugins[i];
		if (!p->on_ycc && !p->on_raw) continue;        /* hardware-only plugin */
		if (p->active ? p->active() : p->nsettings && p->settings[0].value) return 1;
	}
	return 0;
}

/* Ordinary stills (rec message 0x1001) are developed straight from the raw
 * frame into the JPEG (rec_jpeg_make_image), with no YCbCr image in RAM.
 * While a plugin is active they take the e-Portrait way instead: the route
 * test sub_7DE46534 says yes (fw.S _tr_epsel), and face detection and skin
 * smoothing are skipped for them. A picture the user shoots in e-Portrait
 * (picture mode 8) keeps its own route, faces and all; ctx+0xD3 = 1 is the
 * firmware's own "no face, encode directly" fallback. The enable-bit sweep
 * takes it too: in the direct route the full-size job feeds the JPEG engine
 * as it runs, and holding it up (test 22: a register copy before the job
 * end) or clearing a bit (test 21) loses the picture or shuts the camera
 * off; Raw Mono pictures take this route anyway. */
static volatile int sweep_on;
int eport_force(void *ctx)
{
	const u8 *c = ctx;
	if (!loaded || !nplugins || *(const u16 *)(c + 0x40) != 0x1001 || c[0xd3] == 1) return 0;
	const u8 *b = *(const u8 *const *)(c + 0xb0);
	if (b[0x46d3] == 8 && *(const u16 *)(b + 0x46bc) != 0x43) return 0;
	return plugins_active() || sweep_on;
}

/* rec_ePortrait_face_detect for a forced picture: one "face", so
 * rec_ePortrait_make_image encodes the YCbCr image */
int eport_face(void *ctx, u16 *faces)
{
	if (!eport_force(ctx)) return 0;
	*faces = 1;
	n_forced++;
	return 1;
}

void rec_on_develop(void *ctx)
{
	(void)ctx;
	n_develop++;
	develop_cpu = cpu_id();
	if (loaded) develop_pending = 1;
}

/* the free-running 1 MHz counter (timer channel 9): counts down on the
 * camera, wrapping at 2^30 */
static u32 now_us(void)
{
	return *(volatile u32 *)0x98900074;
}

/* ---- parts on all three cores (API 4) ----
 *
 * The idle loops of cpu1 and cpu2 call idle_hook on every pass, before
 * they sleep (fw.S _tr_idle1/2), so those cores work here whenever nothing
 * else on them is ready, at the lowest priority, one part per pass.
 * There is no atomic operation to share between cores, so every word has
 * one writer: api_parallel (the caller's core) queues up to PAR_QUEUE parts
 * per worker (`seq` counts them) and the worker counts them off in `done`,
 * in order. At the end the caller takes back what is still queued: it
 * writes `rev`, the worker writes `taken` before a part and reads `rev`
 * after that, and skips the part when `rev` covers it; `upto` is how far
 * the worker really ran, so the caller does the rest itself. A worker whose
 * core is busy is not waited for: it finds `rev` whenever it gets there.
 * All of it lives in .bss, which is linked uncached. */
#define PAR_QUEUE 2
#define PAR_GRACE 300000      /* us to wait for a worker that is not in a part */
struct par_worker {
	volatile u32 seq, rev;                     /* caller: parts queued, parts taken back */
	volatile u32 taken, done, upto, ran;       /* worker: begun, finished, run up to, run in all */
	void (*volatile fn[PAR_QUEUE])(void *, u32);
	void *volatile arg[PAR_QUEUE];
	volatile u32 part[PAR_QUEUE];
};
static struct par_worker par_worker[3];
static volatile u32 par_active;
static volatile u32 par_parts, par_remote, par_late;   /* last call: parts, run by workers, workers not waited for */

/* one part per call; nonzero while a call of api_parallel is under way */
int idle_hook(void)
{
	u32 c = cpu_id();
	if (c - 1 > 1) return 0;
	struct par_worker *w = &par_worker[c];
	u32 i = w->done;
	if (i == w->seq) return par_active != 0;
	w->taken = i + 1;
	if (w->rev - i - 1 > 0x7fffffffu) {                  /* rev <= i: still this core's */
		fw_dcache_flush();                           /* no stale lines of the buffers */
		w->fn[i % PAR_QUEUE](w->arg[i % PAR_QUEUE], w->part[i % PAR_QUEUE]);
		fw_dcache_flush();                           /* its output into memory */
		w->upto = i + 1;
		w->ran++;
	}
	w->done = i + 1;
	return 1;
}

static void api_parallel(void (*fn)(void *arg, u32 part), void *arg, u32 nparts)
{
	u32 next = 0, me = cpu_id(), ran0[3], seq0[3], late = 0;
	fw_dcache_flush();                             /* what the caller prepared, into memory */
	for (u32 c = 0; c < 3; c++) {
		ran0[c] = par_worker[c].ran;
		seq0[c] = par_worker[c].seq;
	}
	par_active = 1;
	while (next < nparts) {
		for (u32 c = 1; c < 3; c++) {
			struct par_worker *w = &par_worker[c];
			if (c == me) continue;
			while (next < nparts && w->seq - w->done < PAR_QUEUE) {
				u32 i = w->seq;
				w->fn[i % PAR_QUEUE] = fn;
				w->arg[i % PAR_QUEUE] = arg;
				w->part[i % PAR_QUEUE] = next++;
				w->seq = i + 1;
			}
		}
		if (next < nparts) fn(arg, next++);
	}
	for (u32 c = 1; c < 3; c++) {
		struct par_worker *w = &par_worker[c];
		if (c == me) continue;
		u32 seq = w->seq, last = w->taken, t0 = now_us();
		w->rev = seq;
		for (;;) {
			u32 t = w->taken, d = w->done;
			if (d == seq) break;
			if (t != last) {
				last = t;
				t0 = now_us();
			}
			if (t == d && ((t0 - now_us()) & 0x3fffffff) > PAR_GRACE) {
				late++;
				break;
			}
		}
		u32 r = w->upto;
		if (r - seq0[c] > seq - seq0[c]) r = seq0[c];      /* ran none of this call's */
		for (; r != seq; r++) fn(arg, w->part[r % PAR_QUEUE]);
	}
	par_active = 0;
	fw_dcache_flush();                             /* its own parts out, no stale lines of theirs */
	u32 remote = 0;
	for (u32 c = 0; c < 3; c++) remote += par_worker[c].ran - ran0[c];
	par_parts = nparts;
	par_remote = remote;
	par_late = late;
}

static void log_ms(const char *what, const char *name, u32 t0, u32 t1)
{
	log_str(what);
	log_str(name);
	log_str(" ");
	log_num(((t0 - t1) & 0x3fffffff) / 1000);     /* the counter counts down */
	log_str(" ms");
	api_log("");
}

/* the first raw frame of each boot: 16 KiB from its start and 32 KiB from
 * its middle, with the descriptor, for C:\PLUGINS\RAWDUMP.BIN */
#define DUMP_A 16384
#define DUMP_B 32768
static u8 *dump_buf;
static volatile int dump_state;      /* 0 none, 1 to write, 2 written */

static void raw_dump(const u32 *rdesc, const struct em_raw *raw)
{
	if (dump_state) return;
	if (!dump_buf) dump_buf = api_alloc(64 + DUMP_A + DUMP_B);
	if (!dump_buf) { api_log("raw dump: no room"); dump_state = 2; return; }
	const u8 *src = (const u8 *)raw->data;
	for (int i = 0; i < 64; i++) dump_buf[i] = ((const u8 *)rdesc)[i];
	for (int i = 0; i < DUMP_A; i++) dump_buf[64 + i] = src[i];
	const u8 *mid = src + (u32)raw->pitch * (raw->height / 2);
	for (int i = 0; i < DUMP_B; i++) dump_buf[64 + DUMP_A + i] = mid[i];
	dump_state = 1;
}

/* The image processor's register images (adabit37 diagnostic), for
 * C:\PLUGINS\REGDUMP.BIN: one live view job, then one entry per job code
 * while the first picture of the boot is made (hook: _tr_ipdisp). Entry: 16 header words
 * (magic 'REGD', job code, ctx, image, params, n_shots, in_shot, cpu, then
 * ctx words 0-7), the parameter input (REG_PARAM bytes), the register image
 * (REG_IMAGE bytes). */
#define REG_ENTRIES 10
#define REG_PARAM 0x440
#define REG_IMAGE 0x2000
#define REG_ENTRY (64 + REG_PARAM + REG_IMAGE)
static u8 *reg_buf;
static volatile u32 reg_n, reg_code[REG_ENTRIES], reg_lv, n_disp;
static volatile int reg_state;          /* 0 collecting, 1 to write, 2 written */

/* Enable-bit sweep (adabit39-40 diagnostic), on while C:\PLUGINS\SWEEP.TXT
 * exists: picture k of the sweep (k = the file's number, then counting up)
 * clears one set bit of the full-size Bayer to YC job's control words, to
 * find the one that skips demosaicing. The job is picked by its source width
 * (parameter input +0x20), since its code differs between shooting modes
 * (test 19: 0x0200001a in SCN; test 20: none of that code in P). k = 0 changes
 * nothing; bits the job end sets itself (sub_7DDE0D09) are left out. The
 * words +0x0..+0x3C are counted as the job has them on entry, the frame
 * block ones (filled in by the job end) as test 19's REGDUMP.BIN had them.
 * The file always holds the number after the picture in hand, so a picture
 * that hangs the camera is skipped after the battery comes out. +0x0 comes
 * last: its three lowest bits hung the camera in P (test 21). */
static const u32 sweep_words[][2] = {      /* offset, bits that may be cleared */
	{ 0x038, ~0x00000800u }, { 0x03c, ~0x00000100u },
	{ 0x004, ~0x00200000u }, { 0x000, ~0x02001000u },
	{ 0x1e04, 0x000621bd }, { 0x1e08, 0x00000601 },
	{ 0x1e0c, 0x8800005d }, { 0x1e1c, 0x00621001 },
};
#define SWEEP_LIVE 4                       /* words counted from the job itself */
#define SWEEP_CODES 4
static volatile int sweep_on;
static volatile u32 sweep_base, sweep_jobs, sweep_hits, sweep_saved = ~0u, sweep_told;
static volatile u32 sweep_k = ~0u, sweep_off, sweep_bit;
static volatile u32 sweep_code[SWEEP_CODES], sweep_width[SWEEP_CODES], sweep_ncodes;

static int sweep_full(const u32 *ctx)
{
	const u32 *params = (const u32 *)ctx[1];
	return params && (params[0x20 / 4] & 0xffff) >= 0x1000;
}

/* picture k's word offset and bit in this register image; 0 for the control
 * or past the end */
static u32 sweep_pick(u32 k, const u32 *image, u32 *off)
{
	if (!k) return 0;
	k--;
	for (u32 w = 0; w < sizeof sweep_words / sizeof sweep_words[0]; w++) {
		u32 bits = sweep_words[w][1];
		if (w < SWEEP_LIVE) bits &= image[sweep_words[w][0] / 4];
		for (u32 b = 0; b < 32; b++)
			if (bits & 1u << b && !k--) {
				*off = sweep_words[w][0];
				return 1u << b;
			}
	}
	return 0;
}

static void sweep_apply(u32 *arg, int pre)
{
	u32 *ctx = (u32 *)arg[0];
	if (!ctx) return;
	if (pre) {                              /* every job code between pictures */
		u32 code = ctx[12], i, n = sweep_ncodes;
		for (i = 0; i < n && sweep_code[i] != code; i++) ;
		if (i == n && n < SWEEP_CODES) {
			const u32 *params = (const u32 *)ctx[1];
			sweep_code[n] = code;
			sweep_width[n] = params ? params[0x20 / 4] : 0;
			sweep_ncodes = n + 1;
		}
	}
	if (!sweep_on || !sweep_full(ctx)) return;
	u32 *image = (u32 *)ctx[2], k = sweep_base + n_shots;
	if (pre) {
		sweep_jobs++;
		if (sweep_k != k) {
			u32 off = 0;
			sweep_bit = sweep_pick(k, image, &off);
			sweep_off = off;
			sweep_k = k;
		}
	}
	if (!sweep_bit) return;
	u32 *w = image + sweep_off / 4;
	if (*w & sweep_bit) sweep_hits++;
	*w &= ~sweep_bit;
	*(volatile u32 *)EM_UNCACHED(w) = *w;
}

void ipdisp_pre(u32 *arg)
{
	if (arg[0]) reg_full_job((const u32 *)arg[0], 1);
	sweep_apply(arg, 1);
}

static void sweep_read(void)
{
	em_file *f = fw_fopen("C:\\PLUGINS\\SWEEP.TXT", "r");
	if (!f) return;
	char b[12];
	int n = fw_fread(b, 1, sizeof b - 1, f);
	fw_fclose(f);
	u32 v = 0;
	for (int i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++) v = v * 10 + b[i] - '0';
	sweep_base = v;
	sweep_on = 1;
	log_str("sweep: from picture ");
	log_num(v);
	api_log("");
}

/* FILEFGND: keep SWEEP.TXT one ahead, and log each finished picture */
static void sweep_idle(void)
{
	if (!sweep_on) return;
	u32 next = sweep_base + n_shots + 1;
	if (sweep_saved != next) {
		char b[12];
		int n = 0;
		u32 v = next, d = 1;
		while (v / d >= 10) d *= 10;
		for (; d; d /= 10) b[n++] = '0' + v / d % 10;
		b[n++] = '\r'; b[n++] = '\n';
		em_file *f = fw_fopen("C:\\PLUGINS\\SWEEP.TXT", "wb");
		if (f) {
			fw_fwrite(b, 1, n, f);
			fw_fclose(f);
		}
		sweep_saved = next;
	}
	if (sweep_told == n_shots) return;
	u32 k = sweep_base + sweep_told;
	sweep_told = n_shots;
	log_str("sweep ");
	log_num(k);
	if (sweep_k != k) log_str(k ? ": no full-size job" : ": control");
	else if (sweep_bit) {
		log_str(": +");
		log_hex(sweep_off);
		log_str(" bit ");
		log_hex(sweep_bit);
	} else log_str(k ? ": past the end" : ": control");
	log_str(", full-size jobs ");
	log_num(sweep_jobs);
	log_str(" cleared ");
	log_num(sweep_hits);
	log_str(", codes");
	for (u32 i = 0; i < sweep_ncodes; i++) {
		log_str(" ");
		log_hex(sweep_code[i]);
		log_str("/");
		log_hex(sweep_width[i]);
	}
	api_log("");
	sweep_ncodes = 0;
	sweep_jobs = sweep_hits = 0;
	log_dirty = 1;
}

/* one REGDUMP.BIN entry; e[6] = in_shot | 0x100 before the job end ran
 * (_ipdisp_pre) | 0x200 a full-size job */
static void reg_record(const u32 *ctx, int pre, int full)
{
	if (reg_n >= REG_ENTRIES) { reg_state = 1; return; }
	u32 *e = EM_UNCACHED((u32 *)(reg_buf + reg_n * REG_ENTRY));
	const u32 *params = (const u32 *)ctx[1], *image = (const u32 *)ctx[2];
	e[0] = 0x44474552; e[1] = ctx[12]; e[2] = (u32)ctx; e[3] = (u32)image;
	e[4] = (u32)params; e[5] = n_shots; e[6] = in_shot | pre << 8 | full << 9; e[7] = cpu_id();
	for (int i = 0; i < 8; i++) e[8 + i] = ctx[i];
	u32 *d = e + 16;
	for (u32 i = 0; i < REG_PARAM / 4; i++) d[i] = params ? params[i] : 0;
	d += REG_PARAM / 4;
	for (u32 i = 0; i < REG_IMAGE / 4; i++) d[i] = image ? image[i] : 0;
	reg_code[reg_n] = ctx[12] | (u32)full << 31;
	reg_n++;
}

/* the first two full-size jobs of the first picture, before and after the
 * job end */
#define REG_FULL 2
static volatile u32 reg_full_pre, reg_full_post;

static void reg_full_job(const u32 *ctx, int pre)
{
	if (reg_state || !reg_buf || n_shots || !sweep_full(ctx)) return;
	volatile u32 *n = pre ? &reg_full_pre : &reg_full_post;
	if (*n >= REG_FULL) return;
	(*n)++;
	reg_record(ctx, pre, 1);
}

void ipdisp_hook(u32 *arg)
{
	n_disp++;
	sweep_apply(arg, 0);
	if (reg_state || !reg_buf) return;
	u32 *ctx = (u32 *)arg[0];
	if (!ctx) return;
	u32 code = ctx[12];
	int full = sweep_full(ctx), lv = !in_shot && !n_shots && !full;
	if (full) { reg_full_job(ctx, 0); return; }
	if (lv) {
		if (reg_lv) return;
		reg_lv = 1;
	} else {
		if (!in_shot) {
			if (n_shots && reg_n) reg_state = 1;    /* the picture is done */
			return;
		}
		for (u32 i = 0; i < reg_n; i++)
			if (reg_code[i] == code) return;
	}
	reg_record(ctx, 0, 0);
}

static void reg_dump_write(void)
{
	if (!sweep_on) return;                     /* a sweep diagnostic: off otherwise (test 22) */
	if (!reg_buf) {
		reg_buf = api_alloc(REG_ENTRIES * REG_ENTRY);
		if (!reg_buf) { reg_state = 2; api_log("reg dump: no room"); }
		return;
	}
	static u32 told = ~0u;
	if (told != n_shots && reg_state < 2) {    /* where it stands, once per picture */
		told = n_shots;
		log_str("regdump: state ");
		log_num(reg_state);
		log_str(" entries ");
		log_num(reg_n);
		log_str(" jobs seen ");
		log_num(n_disp);
		for (u32 i = 0; i < reg_n; i++) {
			log_str(" ");
			log_hex(reg_code[i]);
		}
		api_log("");
		log_dirty = 1;
	}
	if (reg_state != 1) return;
	reg_state = 2;
	em_file *f = fw_fopen("C:\\PLUGINS\\REGDUMP.BIN", "wb");
	if (!f) return;
	fw_fwrite(EM_UNCACHED(reg_buf), 1, reg_n * REG_ENTRY, f);
	fw_fclose(f);
	log_str("regdump: ");
	log_hex(reg_n);
	log_str(" entries, dispatches ");
	log_hex(n_disp);
	api_log("");
}

static void raw_dump_write(void)
{
	if (dump_state != 1) return;
	dump_state = 2;
	em_file *f = fw_fopen("C:\\PLUGINS\\RAWDUMP.BIN", "wb");
	if (!f) return;
	fw_fwrite(dump_buf, 1, 64 + DUMP_A + DUMP_B, f);
	fw_fclose(f);
}

/* One-off measurements on the camera, on the first picture of each boot,
 * over 2 MiB of the developed picture (values written back unchanged):
 * where the time goes when a plugin walks the picture. */
static volatile u32 bench_sink;
static int bench_done;

static u32 bench_pass(volatile u32 *p, u32 n, int write)
{
	u32 t = now_us(), s = 0;
	if (write)
		for (u32 i = 0; i < n; i++) p[i] = p[i];
	else
		for (u32 i = 0; i < n; i++) s += p[i];
	bench_sink = s;
	return (t - now_us()) & 0x3fffffff;          /* the counter counts down */
}

static void bench(u8 *uncached)
{
	if (bench_done) return;
	bench_done = 1;
	const u32 n = 2 << 18;                        /* 2 MiB of words */
	u32 r[8];
	fw_dcache_flush();
	r[0] = bench_pass((volatile u32 *)uncached, n, 0);
	r[1] = bench_pass((volatile u32 *)uncached, n, 1);
	fw_dcache_flush();
	r[2] = bench_pass((volatile u32 *)EM_CACHED(uncached), n, 0);
	r[3] = bench_pass((volatile u32 *)EM_CACHED(uncached), n, 0);   /* second time: 2 MiB > cache */
	fw_dcache_flush();
	r[4] = bench_pass((volatile u32 *)EM_CACHED(uncached), n, 1);
	fw_dcache_flush();
	/* 1 Mi multiply-adds in registers */
	u32 t = now_us(), a = bench_sink | 1, b = 12345;
	for (u32 i = 0; i < (1u << 20); i++) b = b * a + i;
	bench_sink = b;
	r[5] = (t - now_us()) & 0x3fffffff;
	/* 1 Mi plain loop iterations */
	t = now_us();
	for (volatile u32 i = 0; i < (1u << 20); i++) ;
	r[6] = (t - now_us()) & 0x3fffffff;
	/* 1 Mi byte reads from a 2 KiB table in the cache */
	const u8 *tab = (const u8 *)EM_CACHED(uncached);
	t = now_us();
	u32 s = 0;
	for (u32 i = 0; i < (1u << 20); i++) s += tab[(i * 7) & 2047];
	bench_sink = s;
	r[7] = (t - now_us()) & 0x3fffffff;
	static const char *const what[] = { "uncached read", "uncached r+w", "cached read", "cached read again",
		"cached r+w", "1Mi mul-add", "1Mi empty loop", "1Mi table byte" };
	for (int i = 0; i < 8; i++) {
		log_str("bench ");
		log_str(what[i]);
		log_str(" ");
		log_num(r[i]);
		api_log(" us");
	}
}

static void par_log(void)
{
	if (!par_parts) return;
	log_str("  parts ");
	log_num(par_parts);
	log_str(", other cores ran ");
	log_num(par_remote);
	if (par_late) {
		log_str(", busy cores ");
		log_num(par_late);
	}
	api_log("");
}

/* At capture time: the plugins read and write the picture through this
 * core's data cache, which is several times faster than the uncached view.
 * The cache is written back and invalidated before (no stale lines of the
 * buffers) and after (the JPEG engine reads DRAM). Each step is timed. */
static void run_plugins_timed(struct em_ycc *img, struct em_raw *raw)
{
	if (img->height * img->pitch >= (4u << 20)) bench(img->data);
	u32 t0 = now_us();
	img->data = EM_CACHED(img->data);
	if (raw) raw->data = EM_CACHED(raw->data);
	fw_dcache_flush();
	/* a raw plugin rebuilds the picture, so all of those come before the
	 * ones that change it, whatever order the files loaded in */
	for (int i = 0; raw && i < nplugins; i++) {
		if (!plugins[i].on_raw) continue;
		u32 t = now_us();
		par_parts = 0;
		plugins[i].on_raw(img, raw);
		log_ms("time raw ", plugins[i].name, t, now_us());
		par_log();
	}
	for (int i = 0; i < nplugins; i++) {
		if (!plugins[i].on_ycc) continue;
		u32 t = now_us();
		par_parts = 0;
		plugins[i].on_ycc(img);
		log_ms("time ycc ", plugins[i].name, t, now_us());
		par_log();
	}
	fw_dcache_flush();
	log_ms("time total", "", t0, now_us());
}

static int want_raw(void)
{
	for (int i = 0; i < nplugins; i++)
		if (plugins[i].on_raw) return 1;
	return 0;
}

/* IMGPRO_CTRL_SRC for the Bayer source: format 0x1xx by bit depth, MemHw is
 * the row pitch in photosites (two bytes each: the full-size raw buffer is
 * registered as 4640 x 3472 x 2 bytes), CenterH/V the picture's centre */
static int raw_from_desc(const u32 *desc, struct em_raw *raw)
{
	const u16 *h = (const u16 *)desc;
	static const u16 fmt[] = { 0x104, 10, 0x107, 12, 0x10a, 14, 0x10d, 16 };
	raw->bits = 0;
	for (int i = 0; i < 8; i += 2)
		if (h[4] == fmt[i]) raw->bits = fmt[i + 1];
	if (!desc[0] || !raw->bits) return 0;
	raw->data = (const u16 *)EM_UNCACHED(desc[0]);
	/* MemHw is the row pitch in photosites. 0x107 is packed 12-bit, 10
	 * photosites per 16 bytes (seen on the camera); the other depths are
	 * assumed to be one 16-bit word per photosite, unchecked */
	raw->packing = h[4] == 0x107;
	raw->pitch = raw->packing ? (h[5] + 9) / 10 * 16 : 2 * h[5];
	raw->width = h[6];
	raw->height = h[7];
	raw->area_w = h[8];
	raw->area_h = h[9];
	raw->x0 = h[12] - h[8] / 2;
	raw->y0 = h[13] - h[9] / 2;
	return 1;
}

/* Ycc2Jpeg runs for every JPEG made from a developed image; the plugins see
 * each developed image once, so a second JPEG of the same picture is not
 * processed twice. */
void rec_on_jpeg(void *ctx)
{
	n_jpeg++;
	jpeg_cpu = cpu_id();
	int pend = develop_pending;
	if (n_jpeg <= 8) {
		memset((void *)jpeg_info, 0, sizeof jpeg_info);
		jpeg_info[0] = n_jpeg;
		jpeg_info[1] = pend | loaded << 1 | nplugins << 2;
		jpeg_info_new = 1;
	}
	if (!pend || !loaded) return;
	develop_pending = 0;
	if (!nplugins) return;
	/* IMGPRO_CTRL_SRC: pAddress, pAddressC, u16 DataFormat, MemHw, UseHw,
	 * UseVw, AreaHw, AreaVw, OffsetH, OffsetV, ... */
	u32 desc[16];
	memset(desc, 0, sizeof desc);
	fw_src_yc(ctx, desc);
	u16 *h = (u16 *)desc;
	if (n_jpeg <= 8) {
		jpeg_info[2] = desc[0];
		jpeg_info[3] = h[4];
		jpeg_info[4] = h[5];
		jpeg_info[5] = h[6];
		jpeg_info[6] = h[7];
		jpeg_info_new = 1;
	}
	if (!desc[0] || h[4] != 0x302) {
		log_str("unexpected YCC format ");
		log_num(h[4]);
		api_log("");
		log_dirty = 1;
		return;
	}
	struct em_ycc img;
	img.pitch = 2 * h[5];
	img.data = (u8 *)EM_UNCACHED(desc[0]) + h[11] * img.pitch + 2 * h[10];
	img.width = h[6] & ~1;
	img.height = h[7];
	/* the plugins read pixel pairs as words */
	if (((u32)img.data | img.pitch) & 3) {
		log_str("YCC buffer not word aligned, pitch ");
		log_num(img.pitch);
		api_log("");
		return;
	}
	struct em_raw raw;
	u32 rdesc[16];
	int have_raw = 0;
	if (want_raw()) {
		memset(rdesc, 0, sizeof rdesc);
		fw_src_bayer(ctx, rdesc);
		have_raw = raw_from_desc(rdesc, &raw);
		log_str("raw desc");
		for (int i = 0; i < 16; i++) {
			log_str(" ");
			log_hex(rdesc[i]);
		}
		api_log("");
		if (have_raw) raw_dump(rdesc, &raw);
		if (!have_raw) {
			log_str("no raw frame, format ");
			log_num(((u16 *)rdesc)[4]);
			api_log("");
		}
	}
	run_plugins_timed(&img, have_raw ? &raw : 0);
	n_ran++;
	if (n_jpeg <= 8) {
		jpeg_info[7] = 1;
		jpeg_info_new = 1;
	}
}

#include "hbui.c"
