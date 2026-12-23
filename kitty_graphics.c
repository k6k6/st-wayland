/* Kitty Graphics Protocol implementation for st-wayland (fcft + pixman).
 * Supports Phase 1 (direct/file/temp/shm, RGB/RGBA/PNG/zlib, chunking,
 * placements, layout, cursor policy, deletion, IDs/image numbers, LRU budget,
 * feature queries) and Phase 2 (negative z-index layering and Unicode
 * placeholders). */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <png.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "st.h"
#include "win.h"
#include "kitty_graphics.h"

#if KITTY_GRAPHICS_PATCH

#define KGR_MAX_DIM       10000
#define KGR_MIN_RAW_CAP   (64u * 1024u * 1024u)

/* Bitmask of keys explicitly present in a command header (for feature query). */
enum {
	KP_t = 1u << 0,
	KP_f = 1u << 1,
	KP_o = 1u << 2,
	KP_U = 1u << 3,
	KP_C = 1u << 4,
	KP_N = 1u << 5,
	KP_c = 1u << 6,
	KP_r = 1u << 7,
	KP_x = 1u << 8,
	KP_y = 1u << 9,
	KP_w = 1u << 10,
	KP_h = 1u << 11,
	KP_X = 1u << 12,
	KP_Y = 1u << 13,
	KP_z = 1u << 14,
	KP_S = 1u << 15,
	KP_O = 1u << 16,
	KP_d = 1u << 17,
	KP_p = 1u << 18,
	KP_s = 1u << 19,
	KP_v = 1u << 20,
	KP_i = 1u << 21,
	KP_I = 1u << 22,
	KP_m = 1u << 23,
	KP_q = 1u << 24,
	KP_a = 1u << 25,
	KP_e = 1u << 26,
	KP_P = 1u << 27,
	KP_Q = 1u << 28,
	KP_H = 1u << 29,
	KP_V = 1u << 30,
};

typedef struct {
	int action;
	int quiet;
	uint32_t id;
	uint32_t image_number;
	uint32_t placement_id;
	int format;
	int medium;
	uint32_t width;
	uint32_t height;
	int compression;
	uint32_t size;
	uint32_t offset;
	uint32_t src_x, src_y, src_w, src_h;
	uint32_t cell_x_offset, cell_y_offset;
	uint32_t cols, rows;
	int32_t z;
	int cursor_policy;
	int is_virtual;
	int usage_hint;
	int del_kind;
	int feat_action;
	uint32_t parent_id, parent_placement_id;
	int32_t rel_x, rel_y;
	int more;
	uint32_t present;
} KgrCmd;

static uint64_t kgr_palette_gen = 1;

/* Exact 297-entry diacritic mapping from kitty's gen/rowcolumn-diacritics.txt */
static const struct {
	uint32_t lo, hi;
	uint16_t base;
} kgr_diacritics[] = {
	{ 0x00305, 0x00305,   1 }, { 0x0030d, 0x0030e,   2 }, { 0x00310, 0x00310,   4 },
	{ 0x00312, 0x00312,   5 }, { 0x0033d, 0x0033f,   6 }, { 0x00346, 0x00346,   9 },
	{ 0x0034a, 0x0034c,  10 }, { 0x00350, 0x00352,  13 }, { 0x00357, 0x00357,  16 },
	{ 0x0035b, 0x0035b,  17 }, { 0x00363, 0x0036f,  18 }, { 0x00483, 0x00487,  31 },
	{ 0x00592, 0x00595,  36 }, { 0x00597, 0x00599,  40 }, { 0x0059c, 0x005a1,  43 },
	{ 0x005a8, 0x005a9,  49 }, { 0x005ab, 0x005ac,  51 }, { 0x005af, 0x005af,  53 },
	{ 0x005c4, 0x005c4,  54 }, { 0x00610, 0x00617,  55 }, { 0x00657, 0x0065b,  63 },
	{ 0x0065d, 0x0065e,  68 }, { 0x006d6, 0x006dc,  70 }, { 0x006df, 0x006e2,  77 },
	{ 0x006e4, 0x006e4,  81 }, { 0x006e7, 0x006e8,  82 }, { 0x006eb, 0x006ec,  84 },
	{ 0x00730, 0x00730,  86 }, { 0x00732, 0x00733,  87 }, { 0x00735, 0x00736,  89 },
	{ 0x0073a, 0x0073a,  91 }, { 0x0073d, 0x0073d,  92 }, { 0x0073f, 0x00741,  93 },
	{ 0x00743, 0x00743,  96 }, { 0x00745, 0x00745,  97 }, { 0x00747, 0x00747,  98 },
	{ 0x00749, 0x0074a,  99 }, { 0x007eb, 0x007f1, 101 }, { 0x007f3, 0x007f3, 108 },
	{ 0x00816, 0x00819, 109 }, { 0x0081b, 0x00823, 113 }, { 0x00825, 0x00827, 122 },
	{ 0x00829, 0x0082d, 125 }, { 0x00951, 0x00951, 130 }, { 0x00953, 0x00954, 131 },
	{ 0x00f82, 0x00f83, 133 }, { 0x00f86, 0x00f87, 135 }, { 0x0135d, 0x0135f, 137 },
	{ 0x017dd, 0x017dd, 140 }, { 0x0193a, 0x0193a, 141 }, { 0x01a17, 0x01a17, 142 },
	{ 0x01a75, 0x01a7c, 143 }, { 0x01b6b, 0x01b6b, 151 }, { 0x01b6d, 0x01b73, 152 },
	{ 0x01cd0, 0x01cd2, 159 }, { 0x01cda, 0x01cdb, 162 }, { 0x01ce0, 0x01ce0, 164 },
	{ 0x01dc0, 0x01dc1, 165 }, { 0x01dc3, 0x01dc9, 167 }, { 0x01dcb, 0x01dcc, 174 },
	{ 0x01dd1, 0x01de6, 176 }, { 0x01dfe, 0x01dfe, 198 }, { 0x020d0, 0x020d1, 199 },
	{ 0x020d4, 0x020d7, 201 }, { 0x020db, 0x020dc, 205 }, { 0x020e1, 0x020e1, 207 },
	{ 0x020e7, 0x020e7, 208 }, { 0x020e9, 0x020e9, 209 }, { 0x020f0, 0x020f0, 210 },
	{ 0x02cef, 0x02cf1, 211 }, { 0x02de0, 0x02dff, 214 }, { 0x0a66f, 0x0a66f, 246 },
	{ 0x0a67c, 0x0a67d, 247 }, { 0x0a6f0, 0x0a6f1, 249 }, { 0x0a8e0, 0x0a8f1, 251 },
	{ 0x0aab0, 0x0aab0, 269 }, { 0x0aab2, 0x0aab3, 270 }, { 0x0aab7, 0x0aab8, 272 },
	{ 0x0aabe, 0x0aabf, 274 }, { 0x0aac1, 0x0aac1, 276 }, { 0x0fe20, 0x0fe26, 277 },
	{ 0x10a0f, 0x10a0f, 284 }, { 0x10a38, 0x10a38, 285 }, { 0x1d185, 0x1d189, 286 },
	{ 0x1d1aa, 0x1d1ad, 291 }, { 0x1d242, 0x1d244, 295 },
};

int
kgr_diacritic_to_num(Rune code)
{
	int lo = 0, hi = (int)LEN(kgr_diacritics) - 1;
	while (lo <= hi) {
		int mid = lo + (hi - lo) / 2;
		if (code < kgr_diacritics[mid].lo)
			hi = mid - 1;
		else if (code > kgr_diacritics[mid].hi)
			lo = mid + 1;
		else
			return (int)kgr_diacritics[mid].base + (int)(code - kgr_diacritics[mid].lo);
	}
	return 0;
}

static size_t
kgr_raw_cap(void)
{
	return MAX(kitty_graphics_max_bytes, KGR_MIN_RAW_CAP);
}

static size_t
kgr_anim_cap(void)
{
	size_t base = kgr_raw_cap();
	return base > SIZE_MAX / 5u ? SIZE_MAX : base * 5u;
}

static int64_t
kgr_monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
kgr_reply(int quiet, uint32_t id, uint32_t imgnum, uint32_t pid,
          uint32_t frame_num, int has_ok, const char *msg)
{
	char buf[512];
	int n = 0;

	if (quiet >= 2)
		return;
	if (has_ok && quiet >= 1)
		return;

	n += snprintf(buf + n, sizeof(buf) - n, "\033_G");
	if (id)
		n += snprintf(buf + n, sizeof(buf) - n, "i=%u", id);
	if (imgnum)
		n += snprintf(buf + n, sizeof(buf) - n, "%sI=%u", id ? "," : "", imgnum);
	if (pid)
		n += snprintf(buf + n, sizeof(buf) - n, "%sp=%u", (id || imgnum) ? "," : "", pid);
	if (frame_num)
		n += snprintf(buf + n, sizeof(buf) - n, "%sr=%u", (id || imgnum || pid) ? "," : "", frame_num);
	n += snprintf(buf + n, sizeof(buf) - n, ";%s\033\\", msg);
	if (n > 0) {
		if ((size_t)n >= sizeof(buf))
			n = (int)sizeof(buf) - 1;
		ttyreply(buf, (size_t)n);
	}
}

static void
kgr_reply_cmd_frame(const KgrCmd *cmd, uint32_t actual_id, uint32_t frame_num, const char *msg)
{
	int is_ok = (strcmp(msg, "OK") == 0);
	int want = (cmd->action == 'q') ||
		((cmd->action == 't' || cmd->action == 'T' || cmd->action == 'p' ||
		  cmd->action == 'f' || cmd->action == 'c') &&
		 (cmd->id > 0 || cmd->image_number > 0));
	if (!want)
		return;
	kgr_reply(cmd->quiet, actual_id, cmd->image_number, cmd->placement_id,
	          cmd->action == 'f' ? frame_num : 0, is_ok, msg);
}

static void
kgr_reply_cmd(const KgrCmd *cmd, uint32_t actual_id, const char *msg)
{
	kgr_reply_cmd_frame(cmd, actual_id, 0, msg);
}

static void
kgr_chunk_reset(KittyGraphics *g)
{
	free(g->chunk.buf);
	memset(&g->chunk, 0, sizeof(g->chunk));
}

static void
kgr_free_placement_scaled(KittyGraphics *g, KittyPlacement *p)
{
	if (p->scaled) {
		pixman_image_unref(p->scaled);
		p->scaled = NULL;
	}
	if (g && p->scaled_bytes > 0) {
		if (g->scaled_bytes >= p->scaled_bytes)
			g->scaled_bytes -= p->scaled_bytes;
		else
			g->scaled_bytes = 0;
	}
	p->scaled_bytes = 0;
	p->scaled_w = p->scaled_h = p->scaled_cw = p->scaled_ch = 0;
	p->scaled_gen = 0;
}

static void kgr_unlink_image(KittyGraphics *g, KittyImage *im);
static KittyImage *kgr_find_image_by_seq(KittyGraphics *g, uint64_t seq);
static int kgr_row_has_placeholder(int y);
static int kgr_in_reflow = 0;

static void
kgr_dirty_placement_rows(KittyGraphics *g, const KittyPlacement *p)
{
	int px, py;
	if (kgr_in_reflow || g != term.kgr || !term.dirty)
		return;
	if (p->is_virtual) {
		for (int y = 0; y < term.row; y++) {
			if (kgr_row_has_placeholder(y))
				term.dirty[y] = DIRTY_FULL;
		}
		return;
	}
	if (!kgr_resolve_placement_pos(g, p, &px, &py, NULL))
		return;
	{
		int er = p->eff_rows > 0 ? p->eff_rows : 1;
		int ec = p->eff_cols > 0 ? p->eff_cols : 1;
		if (py + er <= 0 || py >= term.row || px + ec <= 0 || px >= term.col)
			return;
		int y1 = MAX(0, py);
		int y2 = MIN(term.row - 1, py + er - 1);
		for (int y = y1; y <= y2; y++)
			term.dirty[y] = DIRTY_FULL;
	}
}

static void
kgr_unlink_placement(KittyGraphics *g, KittyPlacement *p)
{
	uint64_t dead_seq = p->img ? p->img->seq : 0;
	uint64_t dead_iid = p->internal_id;
	int was_relative = (p->parent_img_seq != 0);

	kgr_dirty_placement_rows(g, p);
	if (p->prev)
		p->prev->next = p->next;
	else
		g->placements = p->next;
	if (p->next)
		p->next->prev = p->prev;
	else
		g->placements_tail = p->prev;
	if (was_relative && g->relative_count > 0)
		g->relative_count--;
	if (p->img && p->img->refcount > 0) {
		p->img->refcount--;
		if (p->img->refcount == 0)
			p->img->is_drawn = 0;
	}
	kgr_free_placement_scaled(g, p);
	free(p);

	/* Cascade-delete relative children and orphan-free their images if refcount hits 0. */
	if (g->relative_count > 0 && dead_seq != 0) {
		int found;
		do {
			KittyPlacement *c;
			found = 0;
			for (c = g->placements; c; c = c->next) {
				if (c->parent_img_seq == dead_seq &&
				    c->parent_placement_internal_id == dead_iid) {
					uint64_t cimg_seq = c->img ? c->img->seq : 0;
					kgr_unlink_placement(g, c);
					if (cimg_seq) {
						KittyImage *still = kgr_find_image_by_seq(g, cimg_seq);
						if (still && still->refcount == 0)
							kgr_unlink_image(g, still);
					}
					found = 1;
					break;
				}
			}
		} while (found && g->relative_count > 0);
	}
}

static void
kgr_unlink_image(KittyGraphics *g, KittyImage *im)
{
	KittyPlacement *p;
	int found;

	do {
		found = 0;
		for (p = g->placements; p; p = p->next) {
			if (p->img == im) {
				kgr_unlink_placement(g, p);
				found = 1;
				break;
			}
		}
	} while (found);

	if (im->prev)
		im->prev->next = im->next;
	else
		g->images = im->next;
	if (im->next)
		im->next->prev = im->prev;
	else
		g->images_tail = im->prev;
	if (im->cached)
		g->cache_bytes -= im->bytes;
	else if (g->total_bytes >= im->bytes)
		g->total_bytes -= im->bytes;
	else
		g->total_bytes = 0;
	free(im->indexed_data);
	if (im->frame_count > 0 && im->frames) {
		for (uint32_t i = 0; i < im->frame_count; i++)
			free(im->frames[i].pixels);
		free(im->frames);
	} else {
		free(im->pixels);
	}
	free(im);
}

static KittyImage *
kgr_find_image_by_seq(KittyGraphics *g, uint64_t seq)
{
	KittyImage *im;
	if (!g || !seq)
		return NULL;
	for (im = g->images; im; im = im->next) {
		if (im->seq == seq)
			return im;
	}
	return NULL;
}

static KittyPlacement *
kgr_find_placement_by_internal(KittyGraphics *g, uint64_t img_seq, uint64_t internal_id)
{
	KittyPlacement *p;
	if (!g || !img_seq || !internal_id)
		return NULL;
	for (p = g->placements; p; p = p->next) {
		if (p->img && p->img->seq == img_seq && p->internal_id == internal_id)
			return p;
	}
	return NULL;
}

static KittyImage *
kgr_find_image_by_id(KittyGraphics *g, uint32_t id)
{
	KittyImage *im;
	if (!g || !id)
		return NULL;
	for (im = g->images; im; im = im->next) {
		if (im->id == id)
			return im;
	}
	return NULL;
}

static KittyImage *
kgr_find_image_by_number(KittyGraphics *g, uint32_t num)
{
	KittyImage *im, *best = NULL;
	if (!g || !num)
		return NULL;
	for (im = g->images; im; im = im->next) {
		if (im->image_number == num && (!best || im->seq > best->seq))
			best = im;
	}
	return best;
}

static uint32_t
kgr_alloc_id(KittyGraphics *g)
{
	if (!g->next_id)
		g->next_id = 1;
	for (;;) {
		uint32_t cand = g->next_id++;
		if (!cand)
			continue;
		if (!kgr_find_image_by_id(g, cand))
			return cand;
	}
}

/* Keep reusable static images when only their resident pixels exceed the
 * budget. Apps such as Snacks retain "sent" image IDs and issue a=p without
 * retransmitting. A bounded disk ring preserves those IDs without increasing
 * the RAM budget. Transient, referenced, indexed and animated images keep the
 * existing eviction policy. */
static size_t
kgr_cache_limit(void)
{
	size_t limit = kitty_graphics_max_bytes;
	return limit > (size_t)LLONG_MAX / 5 ? (size_t)LLONG_MAX : limit * 5;
}

static int
kgr_open_cache(KittyGraphics *g)
{
	char path[PATH_MAX];
	const char *cache = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	int n;
	if (g->cache_fd >= 0)
		return 0;
	if (cache && *cache)
		n = snprintf(path, sizeof(path), "%s/st-graphics-XXXXXX", cache);
	else if (home && *home)
		n = snprintf(path, sizeof(path), "%s/.cache/st-graphics-XXXXXX", home);
	else
		return -1;
	if (n < 0 || (size_t)n >= sizeof(path))
		return -1;
	g->cache_fd = mkstemp(path);
	if (g->cache_fd < 0)
		return -1;
	/* No pathname survives, including on a crash; never inherit the fd. */
	if (unlink(path) < 0 || fcntl(g->cache_fd, F_SETFD, FD_CLOEXEC) < 0) {
		close(g->cache_fd);
		g->cache_fd = -1;
		return -1;
	}
	return 0;
}

static int
kgr_cache_io(KittyGraphics *g, KittyImage *im, unsigned char *pixels, int writing)
{
	size_t done = 0;
	while (done < im->bytes) {
		ssize_t n = writing
			? pwrite(g->cache_fd, pixels + done, im->bytes - done, im->cache_offset + done)
			: pread(g->cache_fd, pixels + done, im->bytes - done, im->cache_offset + done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int
kgr_cache_image(KittyGraphics *g, KittyImage *im)
{
	size_t limit = kgr_cache_limit(), offset;
	if (im->transient || im->refcount || im->indexed_bpp || im->frame_count ||
	    !im->pixels || im->bytes > limit || kgr_open_cache(g) < 0)
		return -1;
	if (!im->cache_valid) {
		if (g->cache_write_offset > limit - im->bytes)
			g->cache_write_offset = 0;
		offset = g->cache_write_offset;
		/* Invalidate overlapping copies before writing, including on failure.
		 * Resident images keep their pixels, IDs and placements; only cold
		 * images whose sole copy is overwritten must be removed. */
		for (KittyImage *old = g->images, *next; old; old = next) {
			next = old->next;
			if (old->cache_valid && (size_t)old->cache_offset < offset + im->bytes &&
			    offset < (size_t)old->cache_offset + old->bytes) {
				if (old->cached)
					kgr_unlink_image(g, old);
				else
					old->cache_valid = 0;
			}
		}
		im->cache_offset = (off_t)offset;
		if (kgr_cache_io(g, im, im->pixels, 1) < 0)
			return -1;
		g->cache_write_offset = offset + im->bytes;
		im->cache_valid = 1;
	}
	/* An unchanged restored image already has a disk copy: release only
	 * the resident pixels, without another write or ring allocation. */
	g->cache_bytes += im->bytes;
	g->total_bytes -= im->bytes;
	im->cached = 1;
	free(im->pixels);
	im->pixels = NULL;
	return 0;
}

static void
kgr_enforce_budget(KittyGraphics *g, KittyImage *protect, size_t limit)
{
	while (g->total_bytes > limit) {
		KittyImage *victim = NULL, *im;
		/* Priority 1: unreferenced transient image (oldest last_used) */
		for (im = g->images; im; im = im->next) {
			if (im == protect || im->cached || im->refcount > 0 || !im->transient)
				continue;
			if (!victim || im->last_used < victim->last_used)
				victim = im;
		}
		/* Priority 2: any unreferenced image */
		if (!victim) {
			for (im = g->images; im; im = im->next) {
				if (im == protect || im->cached || im->refcount > 0)
					continue;
				if (!victim || im->last_used < victim->last_used)
					victim = im;
			}
		}
		/* Priority 3: oldest image overall */
		if (!victim) {
			for (im = g->images; im; im = im->next) {
				if (im == protect || im->cached)
					continue;
				if (!victim || im->last_used < victim->last_used)
					victim = im;
			}
		}
		if (!victim)
			break;
		if (kgr_cache_image(g, victim) < 0)
			kgr_unlink_image(g, victim);
	}
}

static const char *
kgr_restore_image(KittyGraphics *g, KittyImage *im)
{
	unsigned char *pixels;
	if (!im->cached)
		return NULL;
	pixels = malloc(im->bytes);
	if (!pixels)
		return "ENOMEM:could not restore cached image";
	if (kgr_cache_io(g, im, pixels, 0) < 0) {
		free(pixels);
		return "EIO:could not read cached image";
	}
	im->pixels = pixels;
	im->cached = 0;
	/* Keep the disk copy valid for the next resident eviction. */
	g->cache_bytes -= im->bytes;
	g->total_bytes += im->bytes;
	kgr_enforce_budget(g, im, kitty_graphics_max_bytes);
	return NULL;
}

KittyGraphics *
kgr_create(void)
{
	KittyGraphics *g = calloc(1, sizeof(*g));
	if (!g)
		die("out of memory\n");
	g->cache_fd = -1;
	g->next_id = 1;
	g->next_seq = 1;
	g->clock = 1;
	return g;
}

void
kgr_clear(KittyGraphics *g)
{
	if (!g)
		return;
	kgr_chunk_reset(g);
	while (g->placements)
		kgr_unlink_placement(g, g->placements);
	while (g->images)
		kgr_unlink_image(g, g->images);
	g->total_bytes = 0;
	g->scaled_bytes = 0;
	if (g->cache_fd >= 0)
		close(g->cache_fd);
	g->cache_fd = -1;
	g->cache_bytes = 0;
	g->cache_write_offset = 0;
}

void
kgr_destroy(KittyGraphics *g)
{
	if (!g)
		return;
	kgr_clear(g);
	free(g);
}

static int
kgr_is_placement_visible_g(KittyGraphics *g, const KittyPlacement *p)
{
	int px, py;
	int eff_cols = p->eff_cols > 0 ? p->eff_cols : 1;
	int eff_rows = p->eff_rows > 0 ? p->eff_rows : 1;
	if (p->is_virtual)
		return 0;
	if (!kgr_resolve_placement_pos(g, p, &px, &py, NULL))
		return 0;
	return py + eff_rows > 0 && py < term.row &&
	       px + eff_cols > 0 && px < term.col;
}

void
kgr_clear_visible(KittyGraphics *g)
{
	KittyPlacement *p;
	int found;
	if (!g)
		return;
	do {
		found = 0;
		for (p = g->placements; p; p = p->next) {
			if (!p->is_virtual && kgr_is_placement_visible_g(g, p)) {
				kgr_unlink_placement(g, p);
				found = 1;
				break;
			}
		}
	} while (found);
}

void
kgr_clear_scrollback(KittyGraphics *g)
{
	KittyPlacement *p;
	int found;
	if (!g)
		return;
	do {
		found = 0;
		for (p = g->placements; p; p = p->next) {
			if (!p->is_virtual && p->parent_img_seq == 0 && p->y < 0) {
				kgr_unlink_placement(g, p);
				found = 1;
				break;
			}
		}
	} while (found);
}

static void
kgr_invalidate_one(KittyGraphics *g)
{
	KittyPlacement *p;
	if (!g)
		return;
	for (p = g->placements; p; p = p->next) {
		int ec, er, dw, dh, px, py;
		kgr_free_placement_scaled(g, p);
		kgr_placement_geometry(p, win.cw, win.ch, &ec, &er, &dw, &dh, &px, &py);
		p->eff_cols = ec;
		p->eff_rows = er;
	}
}

void
kgr_invalidate_caches(void)
{
	kgr_invalidate_one(term.kgr);
	kgr_invalidate_one(term.kgr_alt);
}

static int
kgr_b64_val(unsigned char c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	if (c == '=') return -2;
	if (c == ' ' || c == '\t' || c == '\r' || c == '\n') return -3;
	return -1;
}

static int
kgr_buf_reserve(unsigned char **buf, size_t *cap, size_t need, size_t max_cap)
{
	size_t ncap;
	unsigned char *nb;
	if (need <= *cap)
		return 0;
	if (need > max_cap)
		return -1;
	ncap = *cap ? *cap : 4096;
	while (ncap < need) {
		if (ncap > max_cap / 2) {
			ncap = max_cap;
			break;
		}
		ncap *= 2;
	}
	nb = realloc(*buf, ncap);
	if (!nb)
		return -1;
	*buf = nb;
	*cap = ncap;
	return 0;
}

static int
kgr_b64_decode_append(unsigned char **dst, size_t *len, size_t *cap,
                      unsigned char pend[4], int *npend,
                      const char *src, size_t src_len, size_t max_out)
{
	size_t i;
	/* Upper bound reserve */
	size_t est = *len + (src_len + (size_t)*npend + 3) / 4 * 3;
	if (est > *len && kgr_buf_reserve(dst, cap, MIN(est, max_out), max_out) < 0)
		return -1;

	for (i = 0; i < src_len; i++) {
		int v = kgr_b64_val((unsigned char)src[i]);
		if (v == -3)
			continue;
		if (v == -1)
			return -1;
		pend[(*npend)++] = (unsigned char)src[i];
		if (*npend == 4) {
			int a = kgr_b64_val(pend[0]);
			int b = kgr_b64_val(pend[1]);
			int c = kgr_b64_val(pend[2]);
			int d = kgr_b64_val(pend[3]);
			*npend = 0;
			if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2))
				return -1;
			if (*len + 1 > max_out)
				return -1;
			if (*len + 3 > *cap && kgr_buf_reserve(dst, cap, *len + 3, max_out) < 0)
				return -1;
			(*dst)[(*len)++] = (unsigned char)((a << 2) | (b >> 4));
			if (c >= 0) {
				if (*len + 1 > max_out)
					return -1;
				(*dst)[(*len)++] = (unsigned char)(((b & 0xf) << 4) | (c >> 2));
				if (d >= 0) {
					if (*len + 1 > max_out)
						return -1;
					(*dst)[(*len)++] = (unsigned char)(((c & 0x3) << 6) | d);
				}
			}
		}
	}
	return 0;
}

static int
kgr_b64_decode_finish(unsigned char **dst, size_t *len, size_t *cap,
                      unsigned char pend[4], int *npend, size_t max_out)
{
	if (*npend == 0)
		return 0;
	if (*npend == 1)
		return -1;
	while (*npend < 4)
		pend[(*npend)++] = '=';
	*npend = 0;
	{
		int a = kgr_b64_val(pend[0]);
		int b = kgr_b64_val(pend[1]);
		int c = kgr_b64_val(pend[2]);
		int d = kgr_b64_val(pend[3]);
		if (a < 0 || b < 0 || c == -1 || d == -1)
			return -1;
		if (*len + 3 > *cap && kgr_buf_reserve(dst, cap, MIN(*len + 3, max_out), max_out) < 0)
			return -1;
		if (*len + 1 > max_out)
			return -1;
		(*dst)[(*len)++] = (unsigned char)((a << 2) | (b >> 4));
		if (c >= 0) {
			if (*len + 1 > max_out)
				return -1;
			(*dst)[(*len)++] = (unsigned char)(((b & 0xf) << 4) | (c >> 2));
			if (d >= 0) {
				if (*len + 1 > max_out)
					return -1;
				(*dst)[(*len)++] = (unsigned char)(((c & 0x3) << 6) | d);
			}
		}
	}
	return 0;
}

static int
kgr_parse_u32(const char *s, size_t len, uint32_t *out)
{
	uint64_t val = 0;
	size_t i;
	if (!len)
		return -1;
	for (i = 0; i < len; i++) {
		unsigned char ch = (unsigned char)s[i];
		if (ch < '0' || ch > '9')
			return -1;
		val = val * 10 + (ch - '0');
		if (val > UINT32_MAX)
			return -1;
	}
	*out = (uint32_t)val;
	return 0;
}

static int
kgr_parse_i32(const char *s, size_t len, int32_t *out)
{
	int neg = 0;
	size_t i = 0;
	uint64_t val = 0, limit = INT32_MAX;
	if (!len)
		return -1;
	if (s[0] == '-') {
		neg = 1;
		limit = (uint64_t)INT32_MAX + 1;
		i = 1;
	} else if (s[0] == '+') {
		i = 1;
	}
	if (i >= len)
		return -1;
	for (; i < len; i++) {
		unsigned char ch = (unsigned char)s[i];
		if (ch < '0' || ch > '9')
			return -1;
		val = val * 10 + (ch - '0');
		if (val > limit)
			return -1;
	}
	*out = neg ? (int32_t)(-(int64_t)val) : (int32_t)val;
	return 0;
}

static int
kgr_parse_cmd(const char *hdr, size_t hdr_len, KgrCmd *cmd)
{
	size_t pos = 0;

	memset(cmd, 0, sizeof(*cmd));
	cmd->action = 't';
	cmd->format = 32;
	cmd->medium = 'd';
	cmd->del_kind = 'a';

	while (pos < hdr_len) {
		size_t end, eq, vlen;
		char key;
		const char *val;
		uint32_t u32;
		int32_t i32;

		end = pos;
		while (end < hdr_len && hdr[end] != ',')
			end++;
		if (end == pos) {
			pos = end + 1;
			continue;
		}
		eq = pos;
		while (eq < end && hdr[eq] != '=')
			eq++;
		if (eq != pos + 1 || eq + 1 > end)
			return -1;
		key = hdr[pos];
		val = hdr + eq + 1;
		vlen = end - (eq + 1);
		pos = end + 1;

		switch (key) {
		case 'a':
			if (vlen != 1) return -1;
			cmd->action = val[0];
			cmd->present |= KP_a;
			break;
		case 'e':
			if (vlen != 1) return -1;
			cmd->feat_action = val[0];
			cmd->present |= KP_e;
			break;
		case 't':
			if (vlen != 1) return -1;
			cmd->medium = val[0];
			cmd->present |= KP_t;
			break;
		case 'o':
			if (vlen != 1) return -1;
			cmd->compression = val[0];
			cmd->present |= KP_o;
			break;
		case 'd':
			if (vlen != 1) return -1;
			cmd->del_kind = val[0];
			cmd->present |= KP_d;
			break;
		case 'q':
			if (kgr_parse_u32(val, vlen, &u32) < 0) return -1;
			cmd->quiet = (int)MIN(u32, 2u);
			cmd->present |= KP_q;
			break;
		case 'i':
			if (kgr_parse_u32(val, vlen, &cmd->id) < 0) return -1;
			cmd->present |= KP_i;
			break;
		case 'I':
			if (kgr_parse_u32(val, vlen, &cmd->image_number) < 0) return -1;
			cmd->present |= KP_I;
			break;
		case 'p':
			if (kgr_parse_u32(val, vlen, &cmd->placement_id) < 0) return -1;
			cmd->present |= KP_p;
			break;
		case 'f':
			if (kgr_parse_u32(val, vlen, &u32) < 0) return -1;
			cmd->format = (int)u32;
			cmd->present |= KP_f;
			break;
		case 's':
			if (kgr_parse_u32(val, vlen, &cmd->width) < 0) return -1;
			cmd->present |= KP_s;
			break;
		case 'v':
			if (kgr_parse_u32(val, vlen, &cmd->height) < 0) return -1;
			cmd->present |= KP_v;
			break;
		case 'm':
			if (kgr_parse_u32(val, vlen, &u32) < 0) return -1;
			cmd->more = (u32 != 0);
			cmd->present |= KP_m;
			break;
		case 'S':
			if (kgr_parse_u32(val, vlen, &cmd->size) < 0) return -1;
			cmd->present |= KP_S;
			break;
		case 'O':
			if (kgr_parse_u32(val, vlen, &cmd->offset) < 0) return -1;
			cmd->present |= KP_O;
			break;
		case 'x':
			if (kgr_parse_u32(val, vlen, &cmd->src_x) < 0) return -1;
			cmd->present |= KP_x;
			break;
		case 'y':
			if (kgr_parse_u32(val, vlen, &cmd->src_y) < 0) return -1;
			cmd->present |= KP_y;
			break;
		case 'w':
			if (kgr_parse_u32(val, vlen, &cmd->src_w) < 0) return -1;
			cmd->present |= KP_w;
			break;
		case 'h':
			if (kgr_parse_u32(val, vlen, &cmd->src_h) < 0) return -1;
			cmd->present |= KP_h;
			break;
		case 'X':
			if (kgr_parse_u32(val, vlen, &cmd->cell_x_offset) < 0) return -1;
			cmd->present |= KP_X;
			break;
		case 'Y':
			if (kgr_parse_u32(val, vlen, &cmd->cell_y_offset) < 0) return -1;
			cmd->present |= KP_Y;
			break;
		case 'c':
			if (kgr_parse_u32(val, vlen, &cmd->cols) < 0) return -1;
			cmd->present |= KP_c;
			break;
		case 'r':
			if (kgr_parse_u32(val, vlen, &cmd->rows) < 0) return -1;
			cmd->present |= KP_r;
			break;
		case 'z':
			if (kgr_parse_i32(val, vlen, &i32) < 0) return -1;
			cmd->z = i32;
			cmd->present |= KP_z;
			break;
		case 'C':
			if (kgr_parse_u32(val, vlen, &u32) < 0) return -1;
			cmd->cursor_policy = (u32 != 0);
			cmd->present |= KP_C;
			break;
		case 'U':
			if (kgr_parse_u32(val, vlen, &u32) < 0) return -1;
			cmd->is_virtual = (u32 != 0);
			cmd->present |= KP_U;
			break;
		case 'N':
			if (kgr_parse_u32(val, vlen, &u32) < 0) return -1;
			cmd->usage_hint = (int)u32;
			cmd->present |= KP_N;
			break;
		case 'P':
			if (kgr_parse_u32(val, vlen, &cmd->parent_id) < 0) return -1;
			cmd->present |= KP_P;
			break;
		case 'Q':
			if (kgr_parse_u32(val, vlen, &cmd->parent_placement_id) < 0) return -1;
			cmd->present |= KP_Q;
			break;
		case 'H':
			if (kgr_parse_i32(val, vlen, &cmd->rel_x) < 0) return -1;
			cmd->present |= KP_H;
			break;
		case 'V':
			if (kgr_parse_i32(val, vlen, &cmd->rel_y) < 0) return -1;
			cmd->present |= KP_V;
			break;
		default:
			/* Ignore unknown keys for forward compatibility */
			break;
		}
	}
	return 0;
}

static void
kgr_handle_feature_query(const KgrCmd *cmd)
{
	char buf[512];
	int n = 0;
	int e = cmd->feat_action;

	if (cmd->quiet >= 1)
		return;
	if (!cmd->id) {
		kgr_reply(cmd->quiet, 0, 0, 0, 0, 0, "EINVAL:feature query requires i");
		return;
	}

	n += snprintf(buf + n, sizeof(buf) - n, "\033_Gi=%u", cmd->id);
	if (e == 't' || e == 'T' || e == 'p' || e == 'd' || e == 'q' ||
	    e == 'f' || e == 'a' || e == 'c') {
		n += snprintf(buf + n, sizeof(buf) - n, ",e=%c", e);
		if (e == 't' || e == 'T' || e == 'q' || e == 'f') {
			if ((cmd->present & KP_t) && cmd->medium != 'd' &&
			    (cmd->medium == 'f' || cmd->medium == 't' || cmd->medium == 's'))
				n += snprintf(buf + n, sizeof(buf) - n, ",t=%c", cmd->medium);
			if ((cmd->present & KP_o) && cmd->compression == 'z')
				n += snprintf(buf + n, sizeof(buf) - n, ",o=z");
			if ((cmd->present & KP_f) && cmd->format != 32 &&
			    (cmd->format == 24 || cmd->format == 100 ||
			     (e != 'f' && (cmd->format == 8 || cmd->format == 16))))
				n += snprintf(buf + n, sizeof(buf) - n, ",f=%d", cmd->format);
			if ((cmd->present & KP_s) && cmd->width > 0 && cmd->width <= KGR_MAX_DIM)
				n += snprintf(buf + n, sizeof(buf) - n, ",s=%u", cmd->width);
			if ((cmd->present & KP_v) && cmd->height > 0 && cmd->height <= KGR_MAX_DIM)
				n += snprintf(buf + n, sizeof(buf) - n, ",v=%u", cmd->height);
			if ((cmd->present & KP_S) && cmd->size)
				n += snprintf(buf + n, sizeof(buf) - n, ",S=%u", cmd->size);
			if ((cmd->present & KP_O) && cmd->offset)
				n += snprintf(buf + n, sizeof(buf) - n, ",O=%u", cmd->offset);
			if ((cmd->present & KP_N) && cmd->usage_hint == 1)
				n += snprintf(buf + n, sizeof(buf) - n, ",N=1");
			if (e == 'f') {
				if ((cmd->present & KP_x) && cmd->src_x)
					n += snprintf(buf + n, sizeof(buf) - n, ",x=%u", cmd->src_x);
				if ((cmd->present & KP_y) && cmd->src_y)
					n += snprintf(buf + n, sizeof(buf) - n, ",y=%u", cmd->src_y);
				if ((cmd->present & KP_c) && cmd->cols)
					n += snprintf(buf + n, sizeof(buf) - n, ",c=%u", cmd->cols);
				if ((cmd->present & KP_r) && cmd->rows)
					n += snprintf(buf + n, sizeof(buf) - n, ",r=%u", cmd->rows);
				if ((cmd->present & KP_z) && cmd->z)
					n += snprintf(buf + n, sizeof(buf) - n, ",z=%d", cmd->z);
				if ((cmd->present & KP_X) && cmd->cell_x_offset == 1)
					n += snprintf(buf + n, sizeof(buf) - n, ",X=1");
				if ((cmd->present & KP_Y) && cmd->cell_y_offset)
					n += snprintf(buf + n, sizeof(buf) - n, ",Y=%u", cmd->cell_y_offset);
			}
		}
		if (e == 'T' || e == 'p') {
			if ((cmd->present & KP_p) && cmd->placement_id)
				n += snprintf(buf + n, sizeof(buf) - n, ",p=%u", cmd->placement_id);
			if ((cmd->present & KP_C) && cmd->cursor_policy == 1)
				n += snprintf(buf + n, sizeof(buf) - n, ",C=1");
			if ((cmd->present & KP_U) && cmd->is_virtual == 1)
				n += snprintf(buf + n, sizeof(buf) - n, ",U=1");
			if ((cmd->present & KP_c) && cmd->cols)
				n += snprintf(buf + n, sizeof(buf) - n, ",c=%u", cmd->cols);
			if ((cmd->present & KP_r) && cmd->rows)
				n += snprintf(buf + n, sizeof(buf) - n, ",r=%u", cmd->rows);
			if ((cmd->present & KP_x) && cmd->src_x)
				n += snprintf(buf + n, sizeof(buf) - n, ",x=%u", cmd->src_x);
			if ((cmd->present & KP_y) && cmd->src_y)
				n += snprintf(buf + n, sizeof(buf) - n, ",y=%u", cmd->src_y);
			if ((cmd->present & KP_w) && cmd->src_w)
				n += snprintf(buf + n, sizeof(buf) - n, ",w=%u", cmd->src_w);
			if ((cmd->present & KP_h) && cmd->src_h)
				n += snprintf(buf + n, sizeof(buf) - n, ",h=%u", cmd->src_h);
			if ((cmd->present & KP_X) && cmd->cell_x_offset)
				n += snprintf(buf + n, sizeof(buf) - n, ",X=%u", cmd->cell_x_offset);
			if ((cmd->present & KP_Y) && cmd->cell_y_offset)
				n += snprintf(buf + n, sizeof(buf) - n, ",Y=%u", cmd->cell_y_offset);
			if ((cmd->present & KP_z) && cmd->z)
				n += snprintf(buf + n, sizeof(buf) - n, ",z=%d", cmd->z);
			if ((cmd->present & KP_P) && cmd->parent_id)
				n += snprintf(buf + n, sizeof(buf) - n, ",P=%u", cmd->parent_id);
			if ((cmd->present & KP_Q) && cmd->parent_placement_id)
				n += snprintf(buf + n, sizeof(buf) - n, ",Q=%u", cmd->parent_placement_id);
			if ((cmd->present & KP_H) && cmd->rel_x)
				n += snprintf(buf + n, sizeof(buf) - n, ",H=%d", cmd->rel_x);
			if ((cmd->present & KP_V) && cmd->rel_y)
				n += snprintf(buf + n, sizeof(buf) - n, ",V=%d", cmd->rel_y);
		}
		if (e == 'd') {
			if ((cmd->present & KP_d) && cmd->del_kind != 'a') {
				switch (cmd->del_kind) {
				case 'A': case 'i': case 'I': case 'n': case 'N':
				case 'c': case 'C': case 'f': case 'F':
				case 'p': case 'P': case 'q': case 'Q':
				case 'r': case 'R': case 'x': case 'X':
				case 'y': case 'Y': case 'z': case 'Z':
					n += snprintf(buf + n, sizeof(buf) - n, ",d=%c", cmd->del_kind);
					break;
				}
			}
			if ((cmd->present & KP_p) && cmd->placement_id)
				n += snprintf(buf + n, sizeof(buf) - n, ",p=%u", cmd->placement_id);
			if ((cmd->present & KP_x) && cmd->src_x)
				n += snprintf(buf + n, sizeof(buf) - n, ",x=%u", cmd->src_x);
			if ((cmd->present & KP_y) && cmd->src_y)
				n += snprintf(buf + n, sizeof(buf) - n, ",y=%u", cmd->src_y);
			if ((cmd->present & KP_z) && cmd->z)
				n += snprintf(buf + n, sizeof(buf) - n, ",z=%d", cmd->z);
		}
		if (e == 'a') {
			if ((cmd->present & KP_s) && cmd->width >= 1 && cmd->width <= 3)
				n += snprintf(buf + n, sizeof(buf) - n, ",s=%u", cmd->width);
			if ((cmd->present & KP_v) && cmd->height)
				n += snprintf(buf + n, sizeof(buf) - n, ",v=%u", cmd->height);
			if ((cmd->present & KP_r) && cmd->rows)
				n += snprintf(buf + n, sizeof(buf) - n, ",r=%u", cmd->rows);
			if ((cmd->present & KP_c) && cmd->cols)
				n += snprintf(buf + n, sizeof(buf) - n, ",c=%u", cmd->cols);
			if ((cmd->present & KP_z) && cmd->z)
				n += snprintf(buf + n, sizeof(buf) - n, ",z=%d", cmd->z);
		}
		if (e == 'c') {
			if ((cmd->present & KP_r) && cmd->rows)
				n += snprintf(buf + n, sizeof(buf) - n, ",r=%u", cmd->rows);
			if ((cmd->present & KP_c) && cmd->cols)
				n += snprintf(buf + n, sizeof(buf) - n, ",c=%u", cmd->cols);
			if ((cmd->present & KP_x) && cmd->src_x)
				n += snprintf(buf + n, sizeof(buf) - n, ",x=%u", cmd->src_x);
			if ((cmd->present & KP_y) && cmd->src_y)
				n += snprintf(buf + n, sizeof(buf) - n, ",y=%u", cmd->src_y);
			if ((cmd->present & KP_w) && cmd->src_w)
				n += snprintf(buf + n, sizeof(buf) - n, ",w=%u", cmd->src_w);
			if ((cmd->present & KP_h) && cmd->src_h)
				n += snprintf(buf + n, sizeof(buf) - n, ",h=%u", cmd->src_h);
			if ((cmd->present & KP_X) && cmd->cell_x_offset)
				n += snprintf(buf + n, sizeof(buf) - n, ",X=%u", cmd->cell_x_offset);
			if ((cmd->present & KP_Y) && cmd->cell_y_offset)
				n += snprintf(buf + n, sizeof(buf) - n, ",Y=%u", cmd->cell_y_offset);
			if ((cmd->present & KP_C) && cmd->cursor_policy == 1)
				n += snprintf(buf + n, sizeof(buf) - n, ",C=1");
		}
	}
	n += snprintf(buf + n, sizeof(buf) - n, ";OK\033\\");
	if (n > 0) {
		if ((size_t)n >= sizeof(buf))
			n = (int)sizeof(buf) - 1;
		ttyreply(buf, (size_t)n);
	}
}

static int
kgr_has_dotdot(const char *path)
{
	const char *p = path;

	while (*p) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		const char *end = p;
		while (*end && *end != '/')
			end++;
		if (end - p == 2 && p[0] == '.' && p[1] == '.')
			return 1;
		p = end;
	}
	return 0;
}

static int
kgr_in_canonical_dir(const char *resolved, const char *dir)
{
	char cdir[PATH_MAX];
	size_t dlen;

	if (!dir || !dir[0] || !realpath(dir, cdir))
		return 0;
	dlen = strlen(cdir);
	if (dlen <= 1)
		return 0;
	return strncmp(resolved, cdir, dlen) == 0 && resolved[dlen] == '/';
}

static int
kgr_is_safe_temp_path(const char *path, struct stat *lst_out)
{
	struct stat lst;
	char resolved[PATH_MAX];
	const char *tmpdir = getenv("TMPDIR");
	int in_tmp = 0;

	if (!path || path[0] != '/')
		return 0;
	if (!strstr(path, "tty-graphics-protocol"))
		return 0;
	if (kgr_has_dotdot(path))
		return 0;
	if (lstat(path, &lst) < 0)
		return 0;
	if (!S_ISREG(lst.st_mode))
		return 0;
	if (lst.st_uid != getuid())
		return 0;
	if (!realpath(path, resolved))
		return 0;
	if (!strstr(resolved, "tty-graphics-protocol"))
		return 0;
	if (kgr_in_canonical_dir(resolved, "/tmp") ||
	    kgr_in_canonical_dir(resolved, "/var/tmp") ||
	    kgr_in_canonical_dir(resolved, "/dev/shm")) {
		in_tmp = 1;
	} else if (tmpdir && tmpdir[0] == '/') {
		in_tmp = kgr_in_canonical_dir(resolved, tmpdir);
	}
	if (!in_tmp)
		return 0;
	if (lst_out)
		*lst_out = lst;
	return 1;
}

static int
kgr_read_fd_slice(int fd, uint32_t offset, uint32_t size,
                  unsigned char **out, size_t *out_len, size_t max_bytes)
{
	struct stat st;
	size_t file_size, start, want, got = 0;
	unsigned char *buf;

	if (fstat(fd, &st) < 0)
		return -1;
	if (!S_ISREG(st.st_mode)) {
		errno = EINVAL;
		return -1;
	}
	if (st.st_size < 0) {
		errno = EINVAL;
		return -1;
	}
	file_size = (size_t)st.st_size;
	start = offset;
	if (start > file_size) {
		errno = EINVAL;
		return -1;
	}
	want = file_size - start;
	if (size > 0 && size < want)
		want = size;
	if (want > max_bytes) {
		errno = EFBIG;
		return -1;
	}
	if (start > 0 && lseek(fd, (off_t)start, SEEK_SET) < 0)
		return -1;
	buf = malloc(want ? want : 1);
	if (!buf)
		return -1;
	while (got < want) {
		ssize_t r = read(fd, buf + got, want - got);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			return -1;
		}
		if (r == 0)
			break;
		got += (size_t)r;
	}
	*out = buf;
	*out_len = got;
	return 0;
}

static const char *
kgr_load_medium(const KgrCmd *cmd, const unsigned char *payload, size_t plen,
                unsigned char **out, size_t *out_len, int *out_owned)
{
	size_t max_bytes = kgr_raw_cap();

	*out = NULL;
	*out_len = 0;
	*out_owned = 0;

	if (cmd->medium == 'd') {
		*out = (unsigned char *)payload;
		*out_len = plen;
		return NULL;
	}
	if (cmd->medium == 'f' || cmd->medium == 't') {
		char *path;
		struct stat lst, fst;
		int safe_temp = 0;
		int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
		int fd, rc, fstat_ok = 0;

		if (!plen || memchr(payload, '\0', plen))
			return "EINVAL:invalid file path";
		path = malloc(plen + 1);
		if (!path)
			return "ENOMEM:out of memory";
		memcpy(path, payload, plen);
		path[plen] = '\0';

		memset(&lst, 0, sizeof(lst));
		if (cmd->medium == 't') {
			safe_temp = kgr_is_safe_temp_path(path, &lst);
			flags |= O_NOFOLLOW;
		}
		fd = open(path, flags);
		if (fd < 0) {
			free(path);
			return "ENOENT:could not open file";
		}
		if (cmd->medium == 't' && safe_temp)
			fstat_ok = (fstat(fd, &fst) == 0);
		rc = kgr_read_fd_slice(fd, cmd->offset, cmd->size, out, out_len, max_bytes);
		close(fd);
		if (cmd->medium == 't' && safe_temp && fstat_ok &&
		    fst.st_dev == lst.st_dev && fst.st_ino == lst.st_ino &&
		    S_ISREG(fst.st_mode) && fst.st_uid == getuid())
			unlink(path);
		free(path);
		if (rc < 0)
			return "EINVAL:could not read regular file";
		*out_owned = 1;
		return NULL;
	}
	if (cmd->medium == 's') {
		char *name;
		struct stat st;
		int fd, rc;

		if (!plen || memchr(payload, '\0', plen))
			return "EINVAL:invalid shm name";
		name = malloc(plen + 1);
		if (!name)
			return "ENOMEM:out of memory";
		memcpy(name, payload, plen);
		name[plen] = '\0';

		fd = shm_open(name, O_RDONLY, 0);
		if (fd < 0) {
			free(name);
			return "ENOENT:could not open shm object";
		}
		if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
		    st.st_uid != getuid() || st.st_size < 0) {
			close(fd);
			free(name);
			return "EINVAL:invalid shm object";
		}
		shm_unlink(name);
		free(name);

		rc = kgr_read_fd_slice(fd, cmd->offset, cmd->size, out, out_len, max_bytes);
		close(fd);
		if (rc < 0) {
			if (errno == EFBIG)
				return "EFBIG:shm payload too large";
			return "EINVAL:could not read shm object";
		}
		*out_owned = 1;
		return NULL;
	}
	return "EINVAL:unsupported transmission medium";
}

static const char *
kgr_inflate(const unsigned char *src, size_t src_len,
            unsigned char **out, size_t *out_len, size_t max_bytes)
{
	z_stream zs;
	unsigned char *buf = NULL;
	size_t cap = 0, used = 0;
	int ret;

	memset(&zs, 0, sizeof(zs));
	if (inflateInit(&zs) != Z_OK)
		return "EINVAL:zlib init failed";

	zs.next_in = (Bytef *)src;
	zs.avail_in = (uInt)MIN(src_len, (size_t)UINT_MAX);
	if (src_len > UINT_MAX) {
		inflateEnd(&zs);
		return "EFBIG:compressed stream too large";
	}

	cap = MAX(4096u, MIN(src_len * 4, max_bytes));
	if (cap > max_bytes)
		cap = max_bytes;
	buf = malloc(cap ? cap : 1);
	if (!buf) {
		inflateEnd(&zs);
		return "ENOMEM:out of memory";
	}

	do {
		size_t avail;
		if (used == cap) {
			size_t ncap;
			unsigned char *nb;
			if (cap >= max_bytes) {
				free(buf);
				inflateEnd(&zs);
				return "EFBIG:decompressed image too large";
			}
			ncap = cap > max_bytes / 2 ? max_bytes : cap * 2;
			nb = realloc(buf, ncap);
			if (!nb) {
				free(buf);
				inflateEnd(&zs);
				return "ENOMEM:out of memory";
			}
			buf = nb;
			cap = ncap;
		}
		avail = cap - used;
		zs.next_out = buf + used;
		zs.avail_out = (uInt)MIN(avail, (size_t)UINT_MAX);
		ret = inflate(&zs, Z_NO_FLUSH);
		used = cap - (avail - (MIN(avail, (size_t)UINT_MAX) - zs.avail_out));
		if (ret != Z_OK && ret != Z_STREAM_END) {
			free(buf);
			inflateEnd(&zs);
			return "EINVAL:zlib decompression failed";
		}
	} while (ret != Z_STREAM_END);

	inflateEnd(&zs);
	*out = buf;
	*out_len = used;
	return NULL;
}

typedef struct {
	const unsigned char *data;
	size_t len;
	size_t pos;
} KgrPngReader;

static void
kgr_png_read_fn(png_structp png, png_bytep dst, png_size_t n)
{
	KgrPngReader *r = (KgrPngReader *)png_get_io_ptr(png);
	if (n > r->len - r->pos)
		png_error(png, "truncated PNG data");
	memcpy(dst, r->data + r->pos, n);
	r->pos += n;
}

static unsigned char *
kgr_rgba_to_premul_argb(const unsigned char *src, int w, int h, int bpp, int *opaque_out)
{
	size_t npx = (size_t)w * (size_t)h;
	uint32_t *dst = malloc(npx * 4);
	int opaque = 1;
	size_t i;

	if (!dst)
		return NULL;
	if (bpp == 3) {
		for (i = 0; i < npx; i++) {
			uint32_t r = src[i * 3 + 0];
			uint32_t g = src[i * 3 + 1];
			uint32_t b = src[i * 3 + 2];
			dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
		}
	} else {
		for (i = 0; i < npx; i++) {
			uint32_t r = src[i * 4 + 0];
			uint32_t g = src[i * 4 + 1];
			uint32_t b = src[i * 4 + 2];
			uint32_t a = src[i * 4 + 3];
			if (a == 255) {
				dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
			} else if (a == 0) {
				dst[i] = 0;
				opaque = 0;
			} else {
				uint32_t pr = (r * a + 127u) / 255u;
				uint32_t pg = (g * a + 127u) / 255u;
				uint32_t pb = (b * a + 127u) / 255u;
				dst[i] = (a << 24) | (pr << 16) | (pg << 8) | pb;
				opaque = 0;
			}
		}
	}
	*opaque_out = opaque;
	return (unsigned char *)dst;
}

static void
kgr_png_error_fn(png_structp png_ptr, png_const_charp msg)
{
	(void)msg;
	longjmp(png_jmpbuf(png_ptr), 1);
}

static void
kgr_png_warn_fn(png_structp png_ptr, png_const_charp msg)
{
	(void)png_ptr;
	(void)msg;
}

static const char *
kgr_decode_png(const unsigned char *data, size_t len,
               unsigned char **pixels_out, int *w_out, int *h_out,
               int *opaque_out, size_t max_bytes)
{
	png_structp png = NULL;
	png_infop info = NULL;
	KgrPngReader reader = { data, len, 0 };
	unsigned char *rgba = NULL;
	png_bytep *rows = NULL;
	png_uint_32 pw, ph;
	int bit_depth, color_type, y;

	if (len < 8 || png_sig_cmp(data, 0, 8) != 0)
		return "EINVAL:invalid PNG signature";
	png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL,
	                             kgr_png_error_fn, kgr_png_warn_fn);
	if (!png)
		return "ENOMEM:libpng init failed";
	info = png_create_info_struct(png);
	if (!info) {
		png_destroy_read_struct(&png, NULL, NULL);
		return "ENOMEM:libpng info failed";
	}
	if (setjmp(png_jmpbuf(png))) {
		free(rows);
		free(rgba);
		png_destroy_read_struct(&png, &info, NULL);
		return "EINVAL:corrupt PNG image";
	}

	png_set_user_limits(png, KGR_MAX_DIM, KGR_MAX_DIM);
	png_set_chunk_cache_max(png, 1000);
	png_set_chunk_malloc_max(png, 1024 * 1024);
	png_set_read_fn(png, &reader, kgr_png_read_fn);
	png_read_info(png, info);

	pw = png_get_image_width(png, info);
	ph = png_get_image_height(png, info);
	bit_depth = png_get_bit_depth(png, info);
	color_type = png_get_color_type(png, info);

	if (pw == 0 || ph == 0 || pw > KGR_MAX_DIM || ph > KGR_MAX_DIM ||
	    (uint64_t)pw * (uint64_t)ph * 4u > max_bytes) {
		png_destroy_read_struct(&png, &info, NULL);
		return "EFBIG:PNG dimensions exceed limit";
	}

	if (bit_depth == 16)
		png_set_strip_16(png);
	if (color_type == PNG_COLOR_TYPE_PALETTE)
		png_set_palette_to_rgb(png);
	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
		png_set_expand_gray_1_2_4_to_8(png);
	if (png_get_valid(png, info, PNG_INFO_tRNS))
		png_set_tRNS_to_alpha(png);
	if (color_type == PNG_COLOR_TYPE_RGB ||
	    color_type == PNG_COLOR_TYPE_GRAY ||
	    color_type == PNG_COLOR_TYPE_PALETTE)
		png_set_filler(png, 0xff, PNG_FILLER_AFTER);
	if (color_type == PNG_COLOR_TYPE_GRAY ||
	    color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
		png_set_gray_to_rgb(png);
	png_read_update_info(png, info);

	rgba = malloc((size_t)pw * (size_t)ph * 4u);
	rows = malloc((size_t)ph * sizeof(*rows));
	if (!rgba || !rows) {
		free(rows);
		free(rgba);
		png_destroy_read_struct(&png, &info, NULL);
		return "ENOMEM:out of memory";
	}
	for (y = 0; y < (int)ph; y++)
		rows[y] = rgba + (size_t)y * pw * 4u;
	png_read_image(png, rows);
	png_read_end(png, NULL);
	free(rows);
	rows = NULL;
	png_destroy_read_struct(&png, &info, NULL);

	*pixels_out = kgr_rgba_to_premul_argb(rgba, (int)pw, (int)ph, 4, opaque_out);
	free(rgba);
	if (!*pixels_out)
		return "ENOMEM:out of memory";
	*w_out = (int)pw;
	*h_out = (int)ph;
	return NULL;
}

static int
kgr_pixels_opaque(const unsigned char *pixels, int w, int h)
{
	const uint32_t *p = (const uint32_t *)pixels;
	size_t n = (size_t)w * (size_t)h;
	for (size_t i = 0; i < n; i++) {
		if ((p[i] >> 24) != 0xffu)
			return 0;
	}
	return 1;
}

static int
kgr_materialize_indexed(KittyImage *im)
{
	uint32_t pal[256];
	size_t npx = (size_t)im->width * (size_t)im->height;
	uint32_t *dst;
	int opaque = 1;

	if (!im->indexed_data || im->indexed_bpp <= 0)
		return 0;
	if (!im->pixels) {
		im->pixels = malloc(npx * 4u);
		if (!im->pixels)
			return -1;
	}
	for (int i = 0; i < 256; i++) {
		unsigned char r = 0, g = 0, b = 0;
		xkgr_palette_color((uint8_t)i, &r, &g, &b);
		pal[i] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
	}
	dst = (uint32_t *)im->pixels;
	if (im->indexed_bpp == 1) {
		for (size_t i = 0; i < npx; i++)
			dst[i] = 0xff000000u | pal[im->indexed_data[i]];
	} else {
		for (size_t i = 0; i < npx; i++) {
			uint32_t rgb = pal[im->indexed_data[i * 2 + 0]];
			uint32_t a = im->indexed_data[i * 2 + 1];
			if (a == 255) {
				dst[i] = 0xff000000u | rgb;
			} else if (a == 0) {
				dst[i] = 0;
				opaque = 0;
			} else {
				uint32_t r = ((rgb >> 16) & 0xffu) * a;
				uint32_t g = ((rgb >> 8) & 0xffu) * a;
				uint32_t b = (rgb & 0xffu) * a;
				dst[i] = (a << 24) |
					(((r + 127u) / 255u) << 16) |
					(((g + 127u) / 255u) << 8) |
					((b + 127u) / 255u);
				opaque = 0;
			}
		}
	}
	im->opaque = opaque;
	im->palette_gen = kgr_palette_gen;
	im->pixel_gen++;
	return 0;
}

void
kgr_ensure_image_pixels(KittyImage *im)
{
	if (im && im->indexed_bpp > 0 &&
	    (!im->pixels || im->palette_gen != kgr_palette_gen))
		kgr_materialize_indexed(im);
}

static int
kgr_has_indexed_image(KittyGraphics *g)
{
	KittyImage *im;
	if (!g)
		return 0;
	for (im = g->images; im; im = im->next) {
		if (im->indexed_bpp > 0)
			return 1;
	}
	return 0;
}

void
kgr_palette_changed(void)
{
	kgr_palette_gen++;
	if (term.dirty && kgr_has_indexed_image(term.kgr))
		tfulldirt();
}

static const char *
kgr_decode_image(const KgrCmd *cmd, const unsigned char *data, size_t len,
                 unsigned char **pixels_out, int *w_out, int *h_out,
                 int *opaque_out, int *indexed_bpp_out,
                 unsigned char **indexed_data_out)
{
	const unsigned char *work = data;
	size_t work_len = len;
	unsigned char *inflated = NULL;
	size_t max_bytes = kgr_raw_cap();
	size_t inflate_cap = max_bytes;
	uint64_t need = 0;
	int bpp = 0;
	const char *err = NULL;

	if (indexed_bpp_out) *indexed_bpp_out = 0;
	if (indexed_data_out) *indexed_data_out = NULL;

	if (cmd->compression && cmd->compression != 'z')
		return "EINVAL:unsupported compression";

	if (cmd->format == 100) {
		inflate_cap = max_bytes;
	} else if (cmd->format == 8 || cmd->format == 16) {
		bpp = cmd->format / 8;
		if (!indexed_bpp_out || !indexed_data_out)
			return "EINVAL:indexed color format not supported here";
		if (cmd->width == 0 || cmd->height == 0)
			return "EINVAL:missing width or height";
		if (cmd->width > KGR_MAX_DIM || cmd->height > KGR_MAX_DIM)
			return "EFBIG:image dimensions exceed limit";
		need = (uint64_t)cmd->width * (uint64_t)cmd->height * (uint64_t)bpp;
		if ((uint64_t)cmd->width * (uint64_t)cmd->height * 4u > max_bytes)
			return "EFBIG:image exceeds memory limit";
		inflate_cap = (need <= max_bytes - MIN(max_bytes, 4096u))
			? (size_t)need + 4096u : max_bytes;
	} else if (cmd->format == 24 || cmd->format == 32) {
		bpp = (cmd->format == 24) ? 3 : 4;
		if (cmd->width == 0 || cmd->height == 0)
			return "EINVAL:missing width or height";
		if (cmd->width > KGR_MAX_DIM || cmd->height > KGR_MAX_DIM)
			return "EFBIG:image dimensions exceed limit";
		need = (uint64_t)cmd->width * (uint64_t)cmd->height * (uint64_t)bpp;
		if ((uint64_t)cmd->width * (uint64_t)cmd->height * 4u > max_bytes)
			return "EFBIG:image exceeds memory limit";
		inflate_cap = (need <= max_bytes - MIN(max_bytes, 4096u))
			? (size_t)need + 4096u : max_bytes;
	} else {
		return "EINVAL:unsupported image format";
	}

	if (cmd->compression == 'z') {
		err = kgr_inflate(data, len, &inflated, &work_len, inflate_cap);
		if (err)
			return err;
		work = inflated;
	}

	if (cmd->format == 100) {
		err = kgr_decode_png(work, work_len, pixels_out, w_out, h_out,
		                     opaque_out, max_bytes);
	} else if (cmd->format == 8 || cmd->format == 16) {
		if (work_len < need) {
			err = "ENODATA:insufficient pixel data";
		} else {
			unsigned char *rawcopy = malloc((size_t)need);
			if (!rawcopy) {
				err = "ENOMEM:out of memory";
			} else {
				memcpy(rawcopy, work, (size_t)need);
				*indexed_data_out = rawcopy;
				*indexed_bpp_out = bpp;
				*w_out = (int)cmd->width;
				*h_out = (int)cmd->height;
				*opaque_out = (bpp == 1) ? 1 : 0;
			}
		}
	} else {
		if (work_len < need) {
			err = "EINVAL:insufficient pixel data";
		} else {
			*pixels_out = kgr_rgba_to_premul_argb(work, (int)cmd->width,
			                                      (int)cmd->height, bpp,
			                                      opaque_out);
			if (!*pixels_out)
				err = "ENOMEM:out of memory";
			else {
				*w_out = (int)cmd->width;
				*h_out = (int)cmd->height;
			}
		}
	}

	free(inflated);
	return err;
}

static int
kgr_clamp_dim(int64_t v)
{
	if (v < 1)
		return 1;
	if (v > KGR_MAX_DIM)
		return KGR_MAX_DIM;
	return (int)v;
}

static int
kgr_clamp_cells(int64_t v)
{
	if (v < 1)
		return 1;
	if (v > INT_MAX)
		return INT_MAX;
	return (int)v;
}

void
kgr_placement_geometry(const KittyPlacement *p, int cw, int ch,
                       int *eff_cols, int *eff_rows,
                       int *dst_w, int *dst_h,
                       int *pad_x, int *pad_y)
{
	int64_t sw = p->src_w, sh = p->src_h;
	int64_t c = p->cols, r = p->rows;
	int64_t ox = p->is_virtual ? 0 : p->cell_x_offset;
	int64_t oy = p->is_virtual ? 0 : p->cell_y_offset;
	int64_t ccw = cw > 0 ? cw : 1;
	int64_t cch = ch > 0 ? ch : 1;

	if (sw <= 0 || sh <= 0) {
		*eff_cols = *eff_rows = *dst_w = *dst_h = *pad_x = *pad_y = 0;
		return;
	}
	if (p->is_virtual) {
		/* Kitty virtual placement: default missing c/r from natural image size,
		 * then fit inside vc*cw x vr*ch while preserving aspect ratio. */
		int64_t vc = c > 0 ? c : MAX(1, (sw + ccw - 1) / ccw);
		int64_t vr = r > 0 ? r : MAX(1, (sh + cch - 1) / cch);
		int64_t bw = vc * ccw;
		int64_t bh = vr * cch;
		int dw, dh;
		if (bw > KGR_MAX_DIM)
			bw = KGR_MAX_DIM;
		if (bh > KGR_MAX_DIM)
			bh = KGR_MAX_DIM;
		if (sw * bh > sh * bw) {
			dw = kgr_clamp_dim(bw);
			dh = kgr_clamp_dim((int64_t)lround((double)dw * sh / sw));
			*pad_x = 0;
			*pad_y = (int)((bh - dh) / 2);
		} else {
			dh = kgr_clamp_dim(bh);
			dw = kgr_clamp_dim((int64_t)lround((double)dh * sw / sh));
			*pad_x = (int)((bw - dw) / 2);
			*pad_y = 0;
		}
		*dst_w = dw;
		*dst_h = dh;
		*eff_cols = kgr_clamp_cells(vc);
		*eff_rows = kgr_clamp_cells(vr);
		return;
	}
	if (c <= 0 && r <= 0) {
		int dw = kgr_clamp_dim(sw);
		int dh = kgr_clamp_dim(sh);
		*dst_w = dw;
		*dst_h = dh;
		*eff_cols = kgr_clamp_cells((dw + ox + ccw - 1) / ccw);
		*eff_rows = kgr_clamp_cells((dh + oy + cch - 1) / cch);
		*pad_x = 0;
		*pad_y = 0;
	} else if (c > 0 && r <= 0) {
		int dw = kgr_clamp_dim(c * ccw - ox);
		int dh = kgr_clamp_dim((int64_t)lround((double)dw * sh / sw));
		*eff_cols = kgr_clamp_cells(c);
		*dst_w = dw;
		*dst_h = dh;
		*eff_rows = kgr_clamp_cells((dh + oy + cch - 1) / cch);
		*pad_x = 0;
		*pad_y = 0;
	} else if (c <= 0 && r > 0) {
		int dh = kgr_clamp_dim(r * cch - oy);
		int dw = kgr_clamp_dim((int64_t)lround((double)dh * sw / sh));
		*eff_rows = kgr_clamp_cells(r);
		*dst_h = dh;
		*dst_w = dw;
		*eff_cols = kgr_clamp_cells((dw + ox + ccw - 1) / ccw);
		*pad_x = 0;
		*pad_y = 0;
	} else {
		/* Normal placements stretch to fill (c*cw - ox) x (r*ch - oy). */
		*eff_cols = kgr_clamp_cells(c);
		*eff_rows = kgr_clamp_cells(r);
		*dst_w = kgr_clamp_dim(c * ccw - ox);
		*dst_h = kgr_clamp_dim(r * cch - oy);
		*pad_x = 0;
		*pad_y = 0;
	}
}

pixman_image_t *
kgr_scale_surface(const unsigned char *pixels, int img_w, int img_h,
                  int sx, int sy, int sw, int sh, int dst_w, int dst_h)
{
	pixman_image_t *src, *scaled = NULL;
	pixman_transform_t transform;
	pixman_fixed_t *filter;
	int nfilter;
	const uint32_t *sub;

	if (!pixels || dst_w <= 0 || dst_h <= 0 || img_w <= 0 || img_h <= 0 ||
	    sw <= 0 || sh <= 0 || sx < 0 || sy < 0 ||
	    sx > img_w - sw || sy > img_h - sh || img_w > INT_MAX / 4 ||
	    dst_w > KGR_MAX_DIM || dst_h > KGR_MAX_DIM ||
	    (uint64_t)dst_w * (uint64_t)dst_h * 4u > kgr_raw_cap())
		return NULL;

	sub = (const uint32_t *)pixels + (size_t)sy * (size_t)img_w + (size_t)sx;
	src = pixman_image_create_bits_no_clear(PIXMAN_a8r8g8b8, sw, sh,
	                                        (uint32_t *)sub, img_w * 4);
	if (!src || (dst_w == sw && dst_h == sh))
		return src;

	scaled = pixman_image_create_bits_no_clear(PIXMAN_a8r8g8b8, dst_w, dst_h, NULL, 0);
	if (!scaled)
		goto fail;
	pixman_transform_init_scale(&transform,
		pixman_double_to_fixed((double)sw / dst_w),
		pixman_double_to_fixed((double)sh / dst_h));
	if (!pixman_image_set_transform(src, &transform))
		goto fail;
	filter = pixman_filter_create_separable_convolution(&nfilter,
		transform.matrix[0][0], transform.matrix[1][1],
		dst_w < sw ? PIXMAN_KERNEL_BOX : PIXMAN_KERNEL_LINEAR,
		dst_h < sh ? PIXMAN_KERNEL_BOX : PIXMAN_KERNEL_LINEAR,
		dst_w < sw ? PIXMAN_KERNEL_BOX : PIXMAN_KERNEL_IMPULSE,
		dst_h < sh ? PIXMAN_KERNEL_BOX : PIXMAN_KERNEL_IMPULSE, 8, 8);
	if (!filter)
		goto fail;
	{
		int ok = pixman_image_set_filter(src, PIXMAN_FILTER_SEPARABLE_CONVOLUTION,
		                                 filter, nfilter);
		free(filter);
		if (!ok)
			goto fail;
	}
	pixman_image_set_repeat(src, PIXMAN_REPEAT_PAD);
	pixman_image_composite32(PIXMAN_OP_SRC, src, NULL, scaled,
	                         0, 0, 0, 0, 0, 0, dst_w, dst_h);
	pixman_image_unref(src);
	return scaled;
fail:
	if (scaled)
		pixman_image_unref(scaled);
	pixman_image_unref(src);
	return NULL;
}

void
kgr_placement_ensure_scaled(KittyGraphics *g, KittyPlacement *p,
                            int cw, int ch, int dst_w, int dst_h)
{
	size_t cap, need = 0;

	if (!p || !p->img)
		return;
	kgr_ensure_image_pixels(p->img);
	if (p->scaled && p->scaled_cw == cw && p->scaled_ch == ch &&
	    p->scaled_w == dst_w && p->scaled_h == dst_h &&
	    p->scaled_gen == p->img->pixel_gen)
		return;
	kgr_free_placement_scaled(g, p);
	if (dst_w <= 0 || dst_h <= 0 || dst_w > KGR_MAX_DIM || dst_h > KGR_MAX_DIM)
		return;
	cap = kgr_raw_cap();
	if (dst_w != p->src_w || dst_h != p->src_h) {
		uint64_t bytes = (uint64_t)dst_w * (uint64_t)dst_h * 4u;
		if (bytes > cap)
			return;
		need = (size_t)bytes;
		if (g) {
			KittyPlacement *other;
			for (other = g->placements; other && g->scaled_bytes + need > cap;
			     other = other->next) {
				if (other != p && other->scaled_bytes > 0)
					kgr_free_placement_scaled(g, other);
			}
			if (g->scaled_bytes + need > cap)
				return;
		}
	}
	p->scaled = kgr_scale_surface(p->img->pixels, p->img->width, p->img->height,
	                              p->src_x, p->src_y, p->src_w, p->src_h,
	                              dst_w, dst_h);
	if (p->scaled) {
		p->scaled_w = dst_w;
		p->scaled_h = dst_h;
		p->scaled_cw = cw;
		p->scaled_ch = ch;
		p->scaled_gen = p->img->pixel_gen;
		p->scaled_bytes = need;
		if (g)
			g->scaled_bytes += need;
	}
}

static int
kgr_has_good_ancestry(KittyGraphics *g, const KittyPlacement *ref, const char **err_out)
{
	const KittyPlacement *cur = ref;
	unsigned depth = 0;

	while (cur->parent_img_seq != 0) {
		if (cur == ref && depth > 0) {
			if (err_out) *err_out = "ECYCLE:parent reference creates a cycle";
			return 0;
		}
		if (depth++ >= KGR_PARENT_DEPTH_LIMIT) {
			if (err_out) *err_out = "ETOODEEP:too many levels of parent references";
			return 0;
		}
		KittyPlacement *parent = kgr_find_placement_by_internal(
			g, cur->parent_img_seq, cur->parent_placement_internal_id);
		if (!parent) {
			if (err_out) *err_out = "ENOENT:ancestor placement not found";
			return 0;
		}
		cur = parent;
	}
	return 1;
}

static Line
kgr_get_line(int y)
{
	#if REFLOW_PATCH
	return (y < term.scr)
		? thistline((term.histi + y - term.scr + 1 + HISTSIZE) % HISTSIZE)
		: term.line[y - term.scr];
	#elif SCROLLBACK_PATCH
	return (y < term.scr)
		? term.hist[(y + term.histi - term.scr + 1 + HISTSIZE) % HISTSIZE]
		: term.line[y - term.scr];
	#else
	return term.line[y];
	#endif
}

static int
kgr_resolve_virtual_anchor(KittyGraphics *g, const KittyPlacement *vp, int *out_x, int *out_y)
{
	int found = 0, min_x = INT_MAX, min_y = INT_MAX;

	if (!g || !vp || g != term.kgr || !term.line)
		return 0;

	for (int y = 0; y < term.row; y++) {
		Line line = kgr_get_line(y);
		uint32_t run_len = 0;
		uint32_t prev_low24 = 0, prev_pid = 0;
		uint32_t prev_msb = 0, prev_row = 0, prev_col = 0;

		for (int x = 0; x < term.col; x++) {
			int is_ph = (line[x].mode & ATTR_KITTY_PLACEHOLDER) != 0;
			uint32_t cur_low24 = 0, cur_pid = 0;
			uint32_t cur_msb = 0, cur_row = 0, cur_col = 0;
			if (is_ph) {
				cur_low24 = IS_TRUECOL(line[x].fg)
					? (line[x].fg & 0xffffffu)
					: (line[x].fg & 0xffu);
				#if UNDERCURL_PATCH
				if (UL_CTYPE(line[x].ul) == UC_RGB)
					cur_pid = UL_RGB(line[x].ul);
				else if (UL_CTYPE(line[x].ul) == UC_INDEX)
					cur_pid = UL_RGB(line[x].ul) & 0xffu;
				#endif
				cur_row = KPH_ROW(line[x].u);
				cur_col = KPH_COL(line[x].u);
				cur_msb = KPH_MSB(line[x].u);
				if (run_len > 0 &&
				    cur_low24 == prev_low24 && cur_pid == prev_pid &&
				    (!cur_row || cur_row == prev_row) &&
				    (!cur_col || cur_col == prev_col + 1) &&
				    (!cur_msb || cur_msb == prev_msb)) {
					run_len++;
					cur_row = MAX(prev_row, 1u);
					cur_col = prev_col + 1;
					cur_msb = MAX(prev_msb, 1u);
				} else {
					run_len = 1;
					if (!cur_col) cur_col = 1;
					if (!cur_row) cur_row = 1;
					if (!cur_msb) cur_msb = 1;
				}
				uint32_t img_id = cur_low24 | ((cur_msb - 1u) << 24);
				if (kgr_find_virtual(img_id, cur_pid) == vp) {
					if (!found || x < min_x) min_x = x;
					if (!found || y < min_y) min_y = y;
					found = 1;
				}
			} else {
				run_len = 0;
			}
			prev_low24 = cur_low24;
			prev_pid = cur_pid;
			prev_msb = cur_msb;
			prev_row = cur_row;
			prev_col = cur_col;
		}
	}
	if (found) {
		*out_x = min_x;
		*out_y = min_y;
	}
	return found;
}

int
kgr_resolve_placement_pos(KittyGraphics *g, const KittyPlacement *p,
                          int *out_x, int *out_y, int *has_virtual_ancestor)
{
	const KittyPlacement *cur = p;
	int64_t dx = 0, dy = 0;
	unsigned depth = 0;

	if (has_virtual_ancestor)
		*has_virtual_ancestor = 0;
	if (!p || p->is_virtual)
		return 0;
	if (p->parent_img_seq == 0) {
		*out_x = p->x;
		*out_y = p->y;
		return 1;
	}
	while (cur->parent_img_seq != 0) {
		if (depth++ >= KGR_PARENT_DEPTH_LIMIT)
			return 0;
		KittyPlacement *parent = kgr_find_placement_by_internal(
			g, cur->parent_img_seq, cur->parent_placement_internal_id);
		if (!parent)
			return 0;
		dx += cur->rel_x;
		dy += cur->rel_y;
		if (parent->is_virtual) {
			int ax = 0, ay = 0;
			if (has_virtual_ancestor)
				*has_virtual_ancestor = 1;
			if (!kgr_resolve_virtual_anchor(g, parent, &ax, &ay))
				return 0;
			*out_x = (int)((int64_t)ax + dx);
			*out_y = (int)((int64_t)ay + dy);
			return 1;
		}
		cur = parent;
	}
	*out_x = (int)((int64_t)cur->x + dx);
	*out_y = (int)((int64_t)cur->y + dy);
	return 1;
}

static uint32_t
kgr_rgba_u32_to_premul(uint32_t rgba)
{
	uint32_t r = (rgba >> 24) & 0xffu;
	uint32_t g = (rgba >> 16) & 0xffu;
	uint32_t b = (rgba >> 8) & 0xffu;
	uint32_t a = rgba & 0xffu;
	if (a == 255)
		return 0xff000000u | (r << 16) | (g << 8) | b;
	if (a == 0)
		return 0;
	return (a << 24) |
		(((r * a + 127u) / 255u) << 16) |
		(((g * a + 127u) / 255u) << 8) |
		((b * a + 127u) / 255u);
}

static int
kgr_ensure_frames(KittyGraphics *g, KittyImage *im)
{
	if (kgr_restore_image(g, im))
		return -1;
	if (im->frame_count > 0 && im->frames)
		return 0;
	im->frames = calloc(1, sizeof(*im->frames));
	if (!im->frames)
		return -1;
	/* Animation may mutate pixels; the static backing copy is no longer reusable. */
	im->cache_valid = 0;
	im->frames[0].pixels = im->pixels;
	im->frames[0].opaque = im->opaque;
	im->frames[0].gap = 0; /* root frame defaults to zero gap */
	im->frame_count = 1;
	im->frame_cap = 1;
	im->current_frame = 0;
	im->anim_duration = 0;
	return 0;
}

static void
kgr_dirty_image_placements(KittyGraphics *g, KittyImage *im)
{
	KittyPlacement *p;
	if (!g || g != term.kgr || !term.dirty || !im)
		return;
	for (p = g->placements; p; p = p->next) {
		if (p->img != im)
			continue;
		if (p->is_virtual) {
			tfulldirt();
			return;
		}
		kgr_dirty_placement_rows(g, p);
	}
}

static void
kgr_composite_pixels(unsigned char *dst_buf, int dst_w, int dst_h, int dx, int dy,
                     const unsigned char *src_buf, int src_w, int src_h, int sx, int sy,
                     int cw, int ch, int overwrite)
{
	int x1 = MAX(0, dx), y1 = MAX(0, dy);
	int clip_dx = x1 - dx, clip_dy = y1 - dy;
	int w = MIN(cw - clip_dx, dst_w - x1);
	int h = MIN(ch - clip_dy, dst_h - y1);
	pixman_image_t *src, *dst;

	if (w <= 0 || h <= 0 || sx + clip_dx >= src_w || sy + clip_dy >= src_h)
		return;
	if (sx + clip_dx + w > src_w)
		w = src_w - (sx + clip_dx);
	if (sy + clip_dy + h > src_h)
		h = src_h - (sy + clip_dy);
	if (w <= 0 || h <= 0)
		return;

	src = pixman_image_create_bits_no_clear(PIXMAN_a8r8g8b8, src_w, src_h,
	                                        (uint32_t *)src_buf, src_w * 4);
	dst = pixman_image_create_bits_no_clear(PIXMAN_a8r8g8b8, dst_w, dst_h,
	                                        (uint32_t *)dst_buf, dst_w * 4);
	if (src && dst) {
		pixman_image_composite32(overwrite ? PIXMAN_OP_SRC : PIXMAN_OP_OVER,
		                         src, NULL, dst,
		                         sx + clip_dx, sy + clip_dy, 0, 0,
		                         x1, y1, w, h);
	}
	if (src) pixman_image_unref(src);
	if (dst) pixman_image_unref(dst);
}

static const char *
kgr_create_placement(KittyGraphics *g, KittyImage *im, const KgrCmd *cmd)
{
	KittyPlacement *p = NULL, *existing = NULL;
	KittyImage *parent_img = NULL;
	KittyPlacement *parent_p = NULL;
	uint64_t parent_seq = 0, parent_iid = 0;
	int sx, sy, sw, sh;
	int eff_cols, eff_rows, dst_w, dst_h, pad_x, pad_y;
	int scr = tisaltscr() ? 0 : term.scr;

	const char *restore_error = kgr_restore_image(g, im);
	if (restore_error)
		return restore_error;

	if (cmd->is_virtual && cmd->parent_id > 0)
		return "EINVAL:virtual placement cannot be relative";

	/* Clamp source rectangle */
	sx = (cmd->src_x < (uint32_t)im->width) ? (int)cmd->src_x : im->width;
	sy = (cmd->src_y < (uint32_t)im->height) ? (int)cmd->src_y : im->height;
	if (cmd->src_w == 0 || cmd->src_w > (uint32_t)(im->width - sx))
		sw = im->width - sx;
	else
		sw = (int)cmd->src_w;
	if (cmd->src_h == 0 || cmd->src_h > (uint32_t)(im->height - sy))
		sh = im->height - sy;
	else
		sh = (int)cmd->src_h;
	if (sw <= 0 || sh <= 0)
		return "EINVAL:empty source rectangle";

	/* Resolve parent placement if relative */
	if (cmd->parent_id > 0) {
		parent_img = kgr_find_image_by_id(g, cmd->parent_id);
		if (!parent_img)
			return "ENOPARENT:parent image not found";
		for (KittyPlacement *cand = g->placements; cand; cand = cand->next) {
			if (cand->img != parent_img)
				continue;
			if (!cmd->parent_placement_id) {
				parent_p = cand;
				break;
			}
			if (cand->id == cmd->parent_placement_id) {
				parent_p = cand;
				break;
			}
		}
		if (!parent_p)
			return "ENOPARENT:parent placement not found";
		parent_seq = parent_img->seq;
		parent_iid = parent_p->internal_id;
	}

	/* Reuse existing placement in-place when (img_id, placement_id) matches,
	 * preserving its internal_id so relative children stay attached. */
	if (im->id > 0 && cmd->placement_id > 0) {
		for (KittyPlacement *cand = g->placements; cand; cand = cand->next) {
			if (cand->img_id == im->id && cand->id == cmd->placement_id) {
				existing = cand;
				break;
			}
		}
	}

	if (existing) {
		if (parent_p == existing)
			return "EINVAL:placement cannot be its own parent";
		if (parent_seq) {
			uint64_t old_seq = existing->parent_img_seq;
			uint64_t old_iid = existing->parent_placement_internal_id;
			const char *aerr = NULL;
			existing->parent_img_seq = parent_seq;
			existing->parent_placement_internal_id = parent_iid;
			int ok = kgr_has_good_ancestry(g, existing, &aerr);
			existing->parent_img_seq = old_seq;
			existing->parent_placement_internal_id = old_iid;
			if (!ok)
				return aerr;
		}
		kgr_dirty_placement_rows(g, existing);
		kgr_free_placement_scaled(g, existing);
		if (existing->parent_img_seq && !parent_seq && g->relative_count > 0)
			g->relative_count--;
		else if (!existing->parent_img_seq && parent_seq)
			g->relative_count++;
		p = existing;
		p->parent_img_seq = parent_seq;
		p->parent_placement_internal_id = parent_iid;
		p->rel_x = cmd->rel_x;
		p->rel_y = cmd->rel_y;
		tfulldirt();
	} else {
		p = calloc(1, sizeof(*p));
		if (!p)
			return "ENOMEM:out of memory";
		p->internal_id = ++g->next_placement_id;
		p->img = im;
		p->img_id = im->id;
		p->id = im->id ? cmd->placement_id : 0;
		p->parent_img_seq = parent_seq;
		p->parent_placement_internal_id = parent_iid;
		p->rel_x = cmd->rel_x;
		p->rel_y = cmd->rel_y;
		p->prev = g->placements_tail;
		if (g->placements_tail)
			g->placements_tail->next = p;
		else
			g->placements = p;
		g->placements_tail = p;
		im->refcount++;
		if (parent_seq) {
			const char *aerr = NULL;
			g->relative_count++;
			if (!kgr_has_good_ancestry(g, p, &aerr)) {
				kgr_unlink_placement(g, p);
				return aerr;
			}
		}
	}

	p->src_x = sx;
	p->src_y = sy;
	p->src_w = sw;
	p->src_h = sh;
	p->cols = (int)MIN(cmd->cols, (uint32_t)INT_MAX);
	p->rows = (int)MIN(cmd->rows, (uint32_t)INT_MAX);
	p->cell_x_offset = (win.cw > 0) ? (int)(cmd->cell_x_offset % (uint32_t)win.cw) : 0;
	p->cell_y_offset = (win.ch > 0) ? (int)(cmd->cell_y_offset % (uint32_t)win.ch) : 0;
	p->z = cmd->z;
	p->is_virtual = cmd->is_virtual ? 1 : 0;

	kgr_placement_geometry(p, win.cw, win.ch, &eff_cols, &eff_rows,
	                       &dst_w, &dst_h, &pad_x, &pad_y);
	p->eff_cols = eff_cols;
	p->eff_rows = eff_rows;

	if (!p->is_virtual && p->parent_img_seq == 0) {
		p->x = term.c.x;
		p->y = term.c.y + scr;
	}

	im->last_used = ++g->clock;

	if (p->is_virtual) {
		tfulldirt();
	} else {
		kgr_dirty_placement_rows(g, p);
		/* Spec: relative placements never move the cursor. */
		if (p->parent_img_seq == 0 && !cmd->cursor_policy)
			tkgr_advance_cursor(p->eff_cols, p->eff_rows);
	}
	return NULL;
}

static void
kgr_handle_anim_frame(KittyGraphics *g, const KgrCmd *cmd,
                      const unsigned char *payload, size_t plen)
{
	KittyImage *im = NULL;
	const char *err = NULL;
	unsigned char *raw = NULL, *fpixels = NULL;
	size_t raw_len = 0;
	int raw_owned = 0, fw = 0, fh = 0, fopaque = 1;
	uint32_t fnum = cmd->rows;

	if (cmd->id > 0)
		im = kgr_find_image_by_id(g, cmd->id);
	else if (cmd->image_number > 0)
		im = kgr_find_image_by_number(g, cmd->image_number);
	if (!im) {
		kgr_reply_cmd(cmd, cmd->id, "ENOENT:image not found");
		return;
	}
	if (im->indexed_bpp > 0 || cmd->format == 8 || cmd->format == 16) {
		kgr_reply_cmd(cmd, im->id, "EINVAL:animation not supported for indexed color images");
		return;
	}

	err = kgr_load_medium(cmd, payload, plen, &raw, &raw_len, &raw_owned);
	if (!err)
		err = kgr_decode_image(cmd, raw, raw_len, &fpixels, &fw, &fh, &fopaque, NULL, NULL);
	if (raw_owned)
		free(raw);
	if (err) {
		free(fpixels);
		kgr_reply_cmd(cmd, im->id, err);
		return;
	}
	if (fw > im->width || fh > im->height) {
		free(fpixels);
		kgr_reply_cmd(cmd, im->id, "EINVAL:frame dimensions exceed image");
		return;
	}
	if (kgr_ensure_frames(g, im) < 0) {
		free(fpixels);
		kgr_reply_cmd(cmd, im->id, "ENOMEM:out of memory");
		return;
	}

	if (fnum == 0 || fnum > im->frame_count) {
		/* New frame */
		int gap = (cmd->z > 0) ? cmd->z : (cmd->z < 0 ? 0 : KGR_DEFAULT_FRAME_GAP);
		size_t frame_bytes = (size_t)im->width * (size_t)im->height * 4u;
		unsigned char *canvas;

		fnum = im->frame_count + 1;
		if (cmd->cols > 0 && cmd->cols > im->frame_count) {
			free(fpixels);
			kgr_reply_cmd(cmd, im->id, "EINVAL:base frame not found");
			return;
		}
		if (g->total_bytes + frame_bytes > kgr_anim_cap()) {
			size_t acap = kgr_anim_cap();
			kgr_enforce_budget(g, im, acap > frame_bytes ? acap - frame_bytes : 0);
			if (g->total_bytes + frame_bytes > acap) {
				free(fpixels);
				kgr_reply_cmd(cmd, im->id, "ENOSPC:frame storage limit exceeded");
				return;
			}
		}
		if (im->frame_count == im->frame_cap) {
			uint32_t ncap = im->frame_cap ? im->frame_cap * 2 : 4;
			KittyFrame *nf = realloc(im->frames, (size_t)ncap * sizeof(*nf));
			if (!nf) {
				free(fpixels);
				kgr_reply_cmd(cmd, im->id, "ENOMEM:out of memory");
				return;
			}
			im->frames = nf;
			im->frame_cap = ncap;
		}
		canvas = malloc(frame_bytes);
		if (!canvas) {
			free(fpixels);
			kgr_reply_cmd(cmd, im->id, "ENOMEM:out of memory");
			return;
		}
		if (cmd->cols > 0) {
			memcpy(canvas, im->frames[cmd->cols - 1].pixels, frame_bytes);
		} else {
			uint32_t bgpx = kgr_rgba_u32_to_premul(cmd->cell_y_offset);
			uint32_t *cp = (uint32_t *)canvas;
			size_t npx = (size_t)im->width * (size_t)im->height;
			for (size_t i = 0; i < npx; i++)
				cp[i] = bgpx;
		}
		kgr_composite_pixels(canvas, im->width, im->height,
		                     (int)cmd->src_x, (int)cmd->src_y,
		                     fpixels, fw, fh, 0, 0, fw, fh,
		                     cmd->cell_x_offset == 1);
		free(fpixels);

		im->frames[im->frame_count].pixels = canvas;
		im->frames[im->frame_count].opaque = kgr_pixels_opaque(canvas, im->width, im->height);
		im->frames[im->frame_count].gap = gap;
		im->frame_count++;
		im->pixels = im->frames[im->current_frame].pixels;
		im->anim_duration += gap;
		im->bytes += frame_bytes;
		g->total_bytes += frame_bytes;
	} else {
		/* Edit existing frame */
		KittyFrame *f = &im->frames[fnum - 1];
		if (cmd->z != 0) {
			int new_gap = cmd->z > 0 ? cmd->z : 0;
			im->anim_duration = im->anim_duration - f->gap + new_gap;
			if (im->anim_duration < 0)
				im->anim_duration = 0;
			f->gap = new_gap;
		}
		kgr_composite_pixels(f->pixels, im->width, im->height,
		                     (int)cmd->src_x, (int)cmd->src_y,
		                     fpixels, fw, fh, 0, 0, fw, fh,
		                     cmd->cell_x_offset == 1);
		free(fpixels);
		f->opaque = kgr_pixels_opaque(f->pixels, im->width, im->height);
		if (fnum - 1 == im->current_frame) {
			im->pixels = f->pixels;
			im->opaque = f->opaque;
			im->pixel_gen++;
			kgr_dirty_image_placements(g, im);
		}
	}

	kgr_reply_cmd_frame(cmd, im->id, fnum, "OK");
}

static void
kgr_handle_anim_control(KittyGraphics *g, const KgrCmd *cmd)
{
	KittyImage *im = NULL;

	if (cmd->id > 0)
		im = kgr_find_image_by_id(g, cmd->id);
	else if (cmd->image_number > 0)
		im = kgr_find_image_by_number(g, cmd->image_number);
	if (!im) {
		kgr_reply_cmd(cmd, cmd->id, "ENOENT:image not found");
		return;
	}
	if (kgr_ensure_frames(g, im) < 0)
		return;

	if (cmd->rows >= 1 && cmd->rows <= im->frame_count && cmd->z != 0) {
		KittyFrame *f = &im->frames[cmd->rows - 1];
		int new_gap = cmd->z > 0 ? cmd->z : 0;
		im->anim_duration = im->anim_duration - f->gap + new_gap;
		if (im->anim_duration < 0)
			im->anim_duration = 0;
		f->gap = new_gap;
	}
	if (cmd->cols >= 1 && cmd->cols <= im->frame_count &&
	    cmd->cols - 1 != im->current_frame) {
		im->current_frame = cmd->cols - 1;
		im->pixels = im->frames[im->current_frame].pixels;
		im->opaque = im->frames[im->current_frame].opaque;
		im->pixel_gen++;
		kgr_dirty_image_placements(g, im);
	}
	if (cmd->width >= 1 && cmd->width <= 3) {
		int old_state = im->anim_state;
		switch (cmd->width) {
		case 1: im->anim_state = KGR_ANIM_STOPPED; break;
		case 2: im->anim_state = KGR_ANIM_LOADING; break;
		case 3: im->anim_state = KGR_ANIM_RUNNING; break;
		}
		if (old_state == KGR_ANIM_STOPPED && im->anim_state != KGR_ANIM_STOPPED) {
			im->frame_shown_ms = kgr_monotonic_ms();
			im->is_drawn = 1;
		}
		im->cur_loop = 0;
	}
	if (cmd->height > 0)
		im->max_loops = cmd->height - 1;
}

static void
kgr_handle_anim_compose(KittyGraphics *g, const KgrCmd *cmd)
{
	KittyImage *im = NULL;
	KittyFrame *src, *dst;
	uint64_t w, h, dx, dy, sx, sy;

	if (cmd->id > 0)
		im = kgr_find_image_by_id(g, cmd->id);
	else if (cmd->image_number > 0)
		im = kgr_find_image_by_number(g, cmd->image_number);
	if (!im) {
		kgr_reply_cmd(cmd, cmd->id, "ENOENT:image not found");
		return;
	}
	if (im->indexed_bpp > 0) {
		kgr_reply_cmd(cmd, im->id, "EINVAL:composition not supported for indexed color images");
		return;
	}
	if (kgr_ensure_frames(g, im) < 0) {
		kgr_reply_cmd(cmd, im->id, "ENOMEM:out of memory");
		return;
	}
	if (cmd->rows < 1 || cmd->rows > im->frame_count) {
		kgr_reply_cmd(cmd, im->id, "ENOENT:source frame not found");
		return;
	}
	if (cmd->cols < 1 || cmd->cols > im->frame_count) {
		kgr_reply_cmd(cmd, im->id, "ENOENT:destination frame not found");
		return;
	}
	w = cmd->src_w ? cmd->src_w : (uint64_t)im->width;
	h = cmd->src_h ? cmd->src_h : (uint64_t)im->height;
	dx = cmd->src_x;
	dy = cmd->src_y;
	sx = cmd->cell_x_offset;
	sy = cmd->cell_y_offset;
	if (dx + w > (uint64_t)im->width || dy + h > (uint64_t)im->height ||
	    sx + w > (uint64_t)im->width || sy + h > (uint64_t)im->height) {
		kgr_reply_cmd(cmd, im->id, "EINVAL:rectangle out of bounds");
		return;
	}
	if (cmd->rows == cmd->cols) {
		int x_over = MAX(sx, dx) < MIN(sx, dx) + w;
		int y_over = MAX(sy, dy) < MIN(sy, dy) + h;
		if (x_over && y_over) {
			kgr_reply_cmd(cmd, im->id, "EINVAL:overlapping rectangles on same frame");
			return;
		}
	}
	src = &im->frames[cmd->rows - 1];
	dst = &im->frames[cmd->cols - 1];
	kgr_composite_pixels(dst->pixels, im->width, im->height, (int)dx, (int)dy,
	                     src->pixels, im->width, im->height, (int)sx, (int)sy,
	                     (int)w, (int)h, cmd->cursor_policy == 1);
	dst->opaque = kgr_pixels_opaque(dst->pixels, im->width, im->height);
	if (cmd->cols - 1 == im->current_frame) {
		im->pixels = dst->pixels;
		im->opaque = dst->opaque;
		im->pixel_gen++;
		kgr_dirty_image_placements(g, im);
	}
	kgr_reply_cmd(cmd, im->id, "OK");
}

static int
kgr_image_is_animatable(const KittyImage *im)
{
	return im->anim_state != KGR_ANIM_STOPPED &&
	       im->frame_count > 1 &&
	       im->is_drawn &&
	       im->anim_duration > 0 &&
	       (!im->max_loops || im->cur_loop < im->max_loops);
}

int
kgr_tick_animations(int64_t now_ms, double *next_timeout_ms)
{
	KittyGraphics *g = term.kgr;
	int dirtied = 0;
	int64_t min_wait = -1;

	if (next_timeout_ms)
		*next_timeout_ms = -1.0;
	if (!g)
		return 0;

	for (KittyImage *im = g->images; im; im = im->next) {
		KittyFrame *f;
		int64_t next_at;
		if (!kgr_image_is_animatable(im))
			continue;
		f = &im->frames[im->current_frame];
		next_at = im->frame_shown_ms + f->gap;
		if (now_ms >= next_at) {
			int stopped = 0;
			uint32_t cand = im->current_frame, steps = 0;
			do {
				uint32_t nxt = (cand + 1) % im->frame_count;
				if (nxt == 0) {
					if (im->anim_state == KGR_ANIM_LOADING) {
						stopped = 1;
						break;
					}
					if (im->max_loops && ++im->cur_loop >= im->max_loops) {
						stopped = 1;
						break;
					}
				}
				cand = nxt;
				if (++steps >= im->frame_count) {
					stopped = 1;
					break;
				}
			} while (im->frames[cand].gap <= 0);
			if (stopped)
				continue;
			im->current_frame = cand;
			im->pixels = im->frames[im->current_frame].pixels;
			im->opaque = im->frames[im->current_frame].opaque;
			im->pixel_gen++;
			im->frame_shown_ms = now_ms;
			kgr_dirty_image_placements(g, im);
			dirtied = 1;
			next_at = im->frame_shown_ms + im->frames[im->current_frame].gap;
		}
		if (next_at > now_ms) {
			int64_t wait = next_at - now_ms;
			if (min_wait < 0 || wait < min_wait)
				min_wait = wait;
		}
	}

	if (next_timeout_ms && min_wait >= 0)
		*next_timeout_ms = (double)min_wait;
	return dirtied;
}

void
kgr_next_anim_timeout(int64_t now_ms, double *next_timeout_ms)
{
	KittyGraphics *g = term.kgr;
	int64_t min_wait = -1;

	if (next_timeout_ms)
		*next_timeout_ms = -1.0;
	if (!g)
		return;

	for (KittyImage *im = g->images; im; im = im->next) {
		int64_t next_at;
		if (!kgr_image_is_animatable(im))
			continue;
		next_at = im->frame_shown_ms + im->frames[im->current_frame].gap;
		int64_t wait = next_at > now_ms ? next_at - now_ms : 0;
		if (min_wait < 0 || wait < min_wait)
			min_wait = wait;
	}

	if (next_timeout_ms && min_wait >= 0)
		*next_timeout_ms = (double)min_wait;
}

static void
kgr_handle_delete(KittyGraphics *g, const KgrCmd *cmd)
{
	int d = cmd->del_kind;
	int free_data = isupper((unsigned char)d);
	int lower = tolower((unsigned char)d);
	int scr = tisaltscr() ? 0 : term.scr;
	KittyPlacement *p;
	KittyImage *im;
	int found;

	/* Spec: any delete aborts an in-progress chunked upload. */
	kgr_chunk_reset(g);

	if (lower == 'f') {
		KittyImage *target = cmd->id
			? kgr_find_image_by_id(g, cmd->id)
			: (cmd->image_number ? kgr_find_image_by_number(g, cmd->image_number) : NULL);
		if (!target)
			return;
		if (target->frame_count <= 1) {
			if (free_data) {
				kgr_unlink_image(g, target);
				tfulldirt();
			}
			return;
		}
		{
			uint32_t fnum = cmd->rows ? MIN(cmd->rows, target->frame_count) : 1;
			uint32_t idx = fnum - 1;
			int rem_gap = target->frames[idx].gap;
			size_t frame_bytes = (size_t)target->width * (size_t)target->height * 4u;
			free(target->frames[idx].pixels);
			if (idx < target->frame_count - 1) {
				memmove(&target->frames[idx], &target->frames[idx + 1],
				        (target->frame_count - 1 - idx) * sizeof(*target->frames));
			}
			target->frame_count--;
			if (rem_gap < target->anim_duration)
				target->anim_duration -= rem_gap;
			else
				target->anim_duration = 0;
			if (target->bytes >= frame_bytes)
				target->bytes -= frame_bytes;
			if (g->total_bytes >= frame_bytes)
				g->total_bytes -= frame_bytes;
			else
				g->total_bytes = 0;
			if (target->current_frame >= target->frame_count) {
				target->current_frame = target->frame_count - 1;
				target->pixels = target->frames[target->current_frame].pixels;
				target->opaque = target->frames[target->current_frame].opaque;
				target->pixel_gen++;
			} else if (target->current_frame > idx) {
				target->current_frame--;
			} else if (target->current_frame == idx) {
				target->pixels = target->frames[target->current_frame].pixels;
				target->opaque = target->frames[target->current_frame].opaque;
				target->pixel_gen++;
			}
		}
		tfulldirt();
		return;
	}

	if (lower == 'i' || lower == 'n') {
		KittyImage *target = (lower == 'i')
			? kgr_find_image_by_id(g, cmd->id)
			: kgr_find_image_by_number(g, cmd->image_number);
		uint64_t target_seq;
		if (!target)
			return;
		target_seq = target->seq;
		do {
			KittyImage *cur = kgr_find_image_by_seq(g, target_seq);
			found = 0;
			if (!cur)
				break;
			for (p = g->placements; p; p = p->next) {
				if (p->img == cur && (!cmd->placement_id || p->id == cmd->placement_id)) {
					kgr_unlink_placement(g, p);
					found = 1;
					break;
				}
			}
		} while (found);
		if (free_data) {
			KittyImage *still = kgr_find_image_by_seq(g, target_seq);
			if (still && still->refcount == 0)
				kgr_unlink_image(g, still);
		}
		tfulldirt();
		return;
	}

	if (lower == 'r') {
		uint32_t lo = cmd->src_x, hi = cmd->src_y;
		uint64_t seq_stack[32];
		uint64_t *seqs = seq_stack;
		size_t nseq = 0, seq_cap = LEN(seq_stack);
		for (im = g->images; im; im = im->next) {
			if (im->id >= lo && im->id <= hi) {
				if (nseq == seq_cap) {
					size_t ncap = seq_cap * 2;
					uint64_t *ns = (seqs == seq_stack)
						? xmalloc(ncap * sizeof(*ns))
						: xrealloc(seqs, ncap * sizeof(*ns));
					if (seqs == seq_stack)
						memcpy(ns, seq_stack, nseq * sizeof(*ns));
					seqs = ns;
					seq_cap = ncap;
				}
				seqs[nseq++] = im->seq;
			}
		}
		for (size_t i = 0; i < nseq; i++) {
			do {
				KittyImage *cur = kgr_find_image_by_seq(g, seqs[i]);
				found = 0;
				if (!cur)
					break;
				for (p = g->placements; p; p = p->next) {
					if (p->img == cur) {
						kgr_unlink_placement(g, p);
						found = 1;
						break;
					}
				}
			} while (found);
			if (free_data) {
				KittyImage *still = kgr_find_image_by_seq(g, seqs[i]);
				if (still && still->refcount == 0)
					kgr_unlink_image(g, still);
			}
		}
		if (seqs != seq_stack)
			free(seqs);
		tfulldirt();
		return;
	}

	/* All remaining modes apply only to non-virtual placements. */
	do {
		found = 0;
		for (p = g->placements; p; p = p->next) {
			int match = 0;
			int ec, er, rx, ry, py;
			if (p->is_virtual)
				continue;
			if (!kgr_resolve_placement_pos(g, p, &rx, &ry, NULL))
				continue;
			ec = p->eff_cols > 0 ? p->eff_cols : 1;
			er = p->eff_rows > 0 ? p->eff_rows : 1;
			py = ry - scr; /* viewport row */

			switch (lower) {
			case 'a':
				match = (py + er > 0 && py < term.row &&
				         rx + ec > 0 && rx < term.col);
				break;
			case 'c':
				match = (term.c.x >= rx && term.c.x < rx + ec &&
				         term.c.y >= py && term.c.y < py + er);
				break;
			case 'p':
				if (cmd->src_x > 0 && cmd->src_y > 0) {
					int cx = (int)cmd->src_x - 1;
					int cy = (int)cmd->src_y - 1;
					match = (cx >= rx && cx < rx + ec &&
					         cy >= py && cy < py + er);
				}
				break;
			case 'q':
				if (cmd->src_x > 0 && cmd->src_y > 0) {
					int cx = (int)cmd->src_x - 1;
					int cy = (int)cmd->src_y - 1;
					match = (p->z == cmd->z &&
					         cx >= rx && cx < rx + ec &&
					         cy >= py && cy < py + er);
				}
				break;
			case 'x':
				if (cmd->src_x > 0) {
					int cx = (int)cmd->src_x - 1;
					match = (cx >= rx && cx < rx + ec);
				}
				break;
			case 'y':
				if (cmd->src_y > 0) {
					int cy = (int)cmd->src_y - 1;
					match = (cy >= py && cy < py + er);
				}
				break;
			case 'z':
				match = (p->z == cmd->z);
				break;
			}
			if (match) {
				uint64_t owner_seq = p->img ? p->img->seq : 0;
				kgr_unlink_placement(g, p);
				if (free_data && owner_seq) {
					KittyImage *still = kgr_find_image_by_seq(g, owner_seq);
					if (still && still->refcount == 0)
						kgr_unlink_image(g, still);
				}
				found = 1;
				break;
			}
		}
	} while (found);
	tfulldirt();
}

static void
kgr_exec_cmd(KittyGraphics *g, const KgrCmd *cmd,
             const unsigned char *payload, size_t plen)
{
	const char *err = NULL;
	unsigned char *raw = NULL;
	size_t raw_len = 0;
	int raw_owned = 0;
	unsigned char *pixels = NULL;
	unsigned char *indexed_data = NULL;
	int indexed_bpp = 0;
	int w = 0, h = 0, opaque = 1;
	KittyImage *im = NULL;
	uint32_t actual_id = cmd->id;

	if (cmd->id > 0 && cmd->image_number > 0) {
		kgr_reply_cmd(cmd, cmd->id, "EINVAL:cannot specify both i and I");
		return;
	}

	if (cmd->action == 'd') {
		kgr_handle_delete(g, cmd);
		return;
	}

	if (cmd->action == 'f') {
		kgr_handle_anim_frame(g, cmd, payload, plen);
		return;
	}
	if (cmd->action == 'a') {
		kgr_handle_anim_control(g, cmd);
		return;
	}
	if (cmd->action == 'c') {
		kgr_handle_anim_compose(g, cmd);
		return;
	}

	if (cmd->action == 'p') {
		if (cmd->id > 0)
			im = kgr_find_image_by_id(g, cmd->id);
		else if (cmd->image_number > 0)
			im = kgr_find_image_by_number(g, cmd->image_number);
		if (!im) {
			kgr_reply_cmd(cmd, cmd->id, "ENOENT:image not found");
			return;
		}
		actual_id = im->id;
		err = kgr_create_placement(g, im, cmd);
		kgr_reply_cmd(cmd, actual_id, err ? err : "OK");
		return;
	}

	if (cmd->action != 't' && cmd->action != 'T' && cmd->action != 'q') {
		kgr_reply_cmd(cmd, cmd->id, "EINVAL:unsupported action");
		return;
	}

	err = kgr_load_medium(cmd, payload, plen, &raw, &raw_len, &raw_owned);
	if (!err)
		err = kgr_decode_image(cmd, raw, raw_len, &pixels, &w, &h, &opaque,
		                       &indexed_bpp, &indexed_data);
	if (raw_owned)
		free(raw);
	if (err) {
		free(pixels);
		free(indexed_data);
		kgr_reply_cmd(cmd, cmd->id, err);
		return;
	}

	/* Query action: validate only, do not store or replace any image. */
	if (cmd->action == 'q') {
		free(pixels);
		free(indexed_data);
		kgr_reply_cmd(cmd, cmd->id, "OK");
		return;
	}

	/* Spec: re-transmitting with an existing id deletes old image and placements. */
	if (cmd->id > 0) {
		KittyImage *old = kgr_find_image_by_id(g, cmd->id);
		if (old)
			kgr_unlink_image(g, old);
		actual_id = cmd->id;
	} else {
		actual_id = kgr_alloc_id(g);
	}

	im = calloc(1, sizeof(*im));
	if (!im) {
		free(pixels);
		free(indexed_data);
		kgr_reply_cmd(cmd, actual_id, "ENOMEM:out of memory");
		return;
	}
	im->id = actual_id;
	im->image_number = cmd->image_number;
	im->seq = ++g->next_seq;
	im->last_used = ++g->clock;
	im->width = w;
	im->height = h;
	im->pixels = pixels;
	im->indexed_bpp = indexed_bpp;
	im->indexed_data = indexed_data;
	im->pixel_gen = 1;
	im->bytes = (size_t)w * (size_t)h * 4u;
	im->opaque = opaque;
	im->transient = (cmd->usage_hint & 1) ? 1 : 0;

	if (im->indexed_bpp > 0 && kgr_materialize_indexed(im) < 0) {
		free(im->indexed_data);
		free(im->pixels);
		free(im);
		kgr_reply_cmd(cmd, actual_id, "ENOMEM:out of memory");
		return;
	}

	im->prev = g->images_tail;
	if (g->images_tail)
		g->images_tail->next = im;
	else
		g->images = im;
	g->images_tail = im;
	g->total_bytes += im->bytes;

	kgr_enforce_budget(g, im, kitty_graphics_max_bytes);

	if (cmd->action == 'T')
		err = kgr_create_placement(g, im, cmd);

	kgr_reply_cmd(cmd, actual_id, err ? err : "OK");
}

void
kgr_handle_apc(const char *data, size_t len)
{
	KittyGraphics *g = term.kgr;
	const char *semi, *hdr, *payload;
	size_t hdr_len, payload_len;
	KgrCmd cmd;

	if (!g)
		return;

	semi = memchr(data, ';', len);
	if (semi) {
		hdr = data;
		hdr_len = (size_t)(semi - data);
		payload = semi + 1;
		payload_len = len - hdr_len - 1;
	} else {
		hdr = data;
		hdr_len = len;
		payload = "";
		payload_len = 0;
	}

	if (kgr_parse_cmd(hdr, hdr_len, &cmd) < 0) {
		kgr_chunk_reset(g);
		kgr_reply(0, 0, 0, 0, 0, 0, "EINVAL:malformed control data");
		return;
	}

	/* Feature queries never disturb chunked transfers or stored images. */
	if (cmd.action == 'q' && cmd.feat_action != 0) {
		kgr_handle_feature_query(&cmd);
		return;
	}

	/* Any delete command aborts an active chunked transfer. */
	if (cmd.action == 'd') {
		kgr_handle_delete(g, &cmd);
		return;
	}

	if (g->chunk.active) {
		if (cmd.present & KP_q)
			g->chunk.quiet = cmd.quiet;
		if (kgr_b64_decode_append(&g->chunk.buf, &g->chunk.len, &g->chunk.cap,
		                          g->chunk.b64_pend, &g->chunk.b64_npend,
		                          payload, payload_len, kgr_raw_cap()) < 0) {
			KgrCmd saved = {
				.action = g->chunk.action,
				.quiet = g->chunk.quiet,
				.id = g->chunk.id,
				.image_number = g->chunk.image_number,
				.placement_id = g->chunk.placement_id,
			};
			kgr_chunk_reset(g);
			kgr_reply_cmd(&saved, saved.id, "EINVAL:invalid chunked payload");
			return;
		}
		if (cmd.more)
			return;
		if (kgr_b64_decode_finish(&g->chunk.buf, &g->chunk.len, &g->chunk.cap,
		                          g->chunk.b64_pend, &g->chunk.b64_npend,
		                          kgr_raw_cap()) < 0) {
			KgrCmd saved = {
				.action = g->chunk.action,
				.quiet = g->chunk.quiet,
				.id = g->chunk.id,
				.image_number = g->chunk.image_number,
				.placement_id = g->chunk.placement_id,
			};
			kgr_chunk_reset(g);
			kgr_reply_cmd(&saved, saved.id, "EINVAL:invalid base64 padding");
			return;
		}
		{
			KgrCmd full = {
				.action = g->chunk.action,
				.quiet = g->chunk.quiet,
				.id = g->chunk.id,
				.image_number = g->chunk.image_number,
				.placement_id = g->chunk.placement_id,
				.format = g->chunk.format,
				.medium = g->chunk.medium,
				.width = g->chunk.width,
				.height = g->chunk.height,
				.compression = g->chunk.compression,
				.size = g->chunk.size,
				.offset = g->chunk.offset,
				.src_x = g->chunk.src_x,
				.src_y = g->chunk.src_y,
				.src_w = g->chunk.src_w,
				.src_h = g->chunk.src_h,
				.cell_x_offset = g->chunk.cell_x_offset,
				.cell_y_offset = g->chunk.cell_y_offset,
				.cols = g->chunk.cols,
				.rows = g->chunk.rows,
				.z = g->chunk.z,
				.cursor_policy = g->chunk.cursor_policy,
				.is_virtual = g->chunk.is_virtual,
				.usage_hint = g->chunk.usage_hint,
				.del_kind = g->chunk.del_kind,
				.feat_action = g->chunk.feat_action,
				.parent_id = g->chunk.parent_id,
				.parent_placement_id = g->chunk.parent_placement_id,
				.rel_x = g->chunk.rel_x,
				.rel_y = g->chunk.rel_y,
				.present = g->chunk.present_mask,
			};
			unsigned char *buf = g->chunk.buf;
			size_t blen = g->chunk.len;
			g->chunk.buf = NULL;
			kgr_chunk_reset(g);
			kgr_exec_cmd(g, &full, buf, blen);
			free(buf);
		}
		return;
	}

	if (cmd.more) {
		g->chunk.active = 1;
		g->chunk.action = cmd.action;
		g->chunk.quiet = cmd.quiet;
		g->chunk.id = cmd.id;
		g->chunk.image_number = cmd.image_number;
		g->chunk.placement_id = cmd.placement_id;
		g->chunk.format = cmd.format;
		g->chunk.medium = cmd.medium;
		g->chunk.width = cmd.width;
		g->chunk.height = cmd.height;
		g->chunk.compression = cmd.compression;
		g->chunk.size = cmd.size;
		g->chunk.offset = cmd.offset;
		g->chunk.src_x = cmd.src_x;
		g->chunk.src_y = cmd.src_y;
		g->chunk.src_w = cmd.src_w;
		g->chunk.src_h = cmd.src_h;
		g->chunk.cell_x_offset = cmd.cell_x_offset;
		g->chunk.cell_y_offset = cmd.cell_y_offset;
		g->chunk.cols = cmd.cols;
		g->chunk.rows = cmd.rows;
		g->chunk.z = cmd.z;
		g->chunk.cursor_policy = cmd.cursor_policy;
		g->chunk.is_virtual = cmd.is_virtual;
		g->chunk.usage_hint = cmd.usage_hint;
		g->chunk.del_kind = cmd.del_kind;
		g->chunk.feat_action = cmd.feat_action;
		g->chunk.parent_id = cmd.parent_id;
		g->chunk.parent_placement_id = cmd.parent_placement_id;
		g->chunk.rel_x = cmd.rel_x;
		g->chunk.rel_y = cmd.rel_y;
		g->chunk.present_mask = cmd.present;
		if (kgr_b64_decode_append(&g->chunk.buf, &g->chunk.len, &g->chunk.cap,
		                          g->chunk.b64_pend, &g->chunk.b64_npend,
		                          payload, payload_len, kgr_raw_cap()) < 0) {
			kgr_chunk_reset(g);
			kgr_reply_cmd(&cmd, cmd.id, "EINVAL:invalid base64 payload");
		}
		return;
	}

	/* Single-shot command */
	if (payload_len > 0 && cmd.action != 'p' && cmd.action != 'a' && cmd.action != 'c') {
		unsigned char *buf = NULL;
		size_t blen = 0, bcap = 0;
		unsigned char pend[4];
		int npend = 0;
		if (kgr_b64_decode_append(&buf, &blen, &bcap, pend, &npend,
		                          payload, payload_len, kgr_raw_cap()) < 0 ||
		    kgr_b64_decode_finish(&buf, &blen, &bcap, pend, &npend,
		                          kgr_raw_cap()) < 0) {
			free(buf);
			kgr_reply_cmd(&cmd, cmd.id, "EINVAL:invalid base64 payload");
			return;
		}
		kgr_exec_cmd(g, &cmd, buf, blen);
		free(buf);
	} else {
		kgr_exec_cmd(g, &cmd, (const unsigned char *)"", 0);
	}
}

/* Scrollback & reflow integration */
void
kgr_scroll(int n)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *p;
	KittyPlacement *del_stack[32];
	KittyPlacement **to_del = del_stack;
	size_t ndel = 0, del_cap = LEN(del_stack);
	#if SCROLLBACK_PATCH || REFLOW_PATCH
	int top = tisaltscr() ? 0 : term.scr - HISTSIZE;
	#else
	int top = 0;
	#endif

	if (!g)
		return;
	for (p = g->placements; p; p = p->next) {
		int er;
		if (p->is_virtual || p->parent_img_seq != 0)
			continue;
		p->y += n;
		er = p->eff_rows > 0 ? p->eff_rows : 1;
		if (p->y + er - 1 < top) {
			if (ndel == del_cap) {
				size_t ncap = del_cap * 2;
				KittyPlacement **nd = (to_del == del_stack)
					? xmalloc(ncap * sizeof(*nd))
					: xrealloc(to_del, ncap * sizeof(*nd));
				if (to_del == del_stack)
					memcpy(nd, del_stack, ndel * sizeof(*nd));
				to_del = nd;
				del_cap = ncap;
			}
			to_del[ndel++] = p;
		}
	}
	for (size_t i = 0; i < ndel; i++) {
		KittyPlacement *chk;
		for (chk = g->placements; chk; chk = chk->next) {
			if (chk == to_del[i]) {
				kgr_unlink_placement(g, chk);
				break;
			}
		}
	}
	if (to_del != del_stack)
		free(to_del);
}

void
kgr_scroll_region(int top, int bot, int n, int savehist, int scr, int mark_dirty)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *p;
	int itop = top + scr, ibot = bot + scr;
	int moved = 0;
	int saved_reflow = kgr_in_reflow;
	KittyPlacement *del_stack[32];
	KittyPlacement **to_del = del_stack;
	size_t ndel = 0, del_cap = LEN(del_stack);

	if (!g || n == 0)
		return;
	if (!mark_dirty)
		kgr_in_reflow = 1;
	if (n > 0) {
		/* scroll up */
		for (p = g->placements; p; p = p->next) {
			int er, old_y, kill = 0;
			if (p->is_virtual || p->parent_img_seq != 0)
				continue;
			old_y = p->y;
			er = p->eff_rows > 0 ? p->eff_rows : 1;
			#if SCROLLBACK_PATCH || REFLOW_PATCH
			if (savehist && !tisaltscr() && top == 0) {
				int py = p->y - scr;
				if (py < 0) {
					py -= n;
				} else if (py <= bot) {
					py -= n;
				}
				if (py + er - 1 < -HISTSIZE) {
					kill = 1;
					moved = 1;
				} else {
					p->y = py + term.scr;
					if (p->y != old_y)
						moved = 1;
				}
			} else
			#else
			(void)savehist;
			#endif
			if (p->y >= itop && p->y <= ibot) {
				p->y -= n;
				moved = 1;
				if (p->y + er - 1 < itop)
					kill = 1;
			}
			if (kill) {
				if (ndel == del_cap) {
					size_t ncap = del_cap * 2;
					KittyPlacement **nd = (to_del == del_stack)
						? xmalloc(ncap * sizeof(*nd))
						: xrealloc(to_del, ncap * sizeof(*nd));
					if (to_del == del_stack)
						memcpy(nd, del_stack, ndel * sizeof(*nd));
					to_del = nd;
					del_cap = ncap;
				}
				to_del[ndel++] = p;
			}
		}
	} else {
		/* scroll down (n < 0, move down by -n) */
		int d = -n;
		for (p = g->placements; p; p = p->next) {
			if (p->is_virtual || p->parent_img_seq != 0)
				continue;
			if (p->y >= itop && p->y <= ibot) {
				p->y += d;
				moved = 1;
				if (p->y > ibot) {
					if (ndel == del_cap) {
						size_t ncap = del_cap * 2;
						KittyPlacement **nd = (to_del == del_stack)
							? xmalloc(ncap * sizeof(*nd))
							: xrealloc(to_del, ncap * sizeof(*nd));
						if (to_del == del_stack)
							memcpy(nd, del_stack, ndel * sizeof(*nd));
						to_del = nd;
						del_cap = ncap;
					}
					to_del[ndel++] = p;
				}
			}
		}
	}
	for (size_t i = 0; i < ndel; i++) {
		/* Guard against earlier cascade delete freeing to_del[i]. */
		KittyPlacement *chk;
		for (chk = g->placements; chk; chk = chk->next) {
			if (chk == to_del[i]) {
				kgr_unlink_placement(g, chk);
				break;
			}
		}
	}
	if (to_del != del_stack)
		free(to_del);
	kgr_in_reflow = saved_reflow;
	if (moved && mark_dirty && term.dirty)
		tfulldirt();
}

void
kgr_reflow_begin(void)
{
	#if REFLOW_PATCH
	KittyPlacement *p;
	if (!term.kgr)
		return;
	for (p = term.kgr->placements; p; p = p->next) {
		if (!p->is_virtual && p->parent_img_seq == 0)
			p->reflow_y = INT_MIN;
	}
	#endif
}

void
kgr_reflow_move(int oldy, int newy)
{
	#if REFLOW_PATCH
	KittyPlacement *p;
	if (!term.kgr)
		return;
	for (p = term.kgr->placements; p; p = p->next) {
		if (!p->is_virtual && p->parent_img_seq == 0 && p->y == oldy)
			p->reflow_y = newy;
	}
	#else
	(void)oldy; (void)newy;
	#endif
}

void
kgr_reflow_end(int row, int ny1)
{
	#if REFLOW_PATCH
	KittyPlacement *p;
	int found;
	if (!term.kgr)
		return;
	kgr_in_reflow = 1;
	for (p = term.kgr->placements; p; p = p->next) {
		if (p->is_virtual || p->parent_img_seq != 0)
			continue;
		if (p->reflow_y != INT_MIN)
			p->y = p->reflow_y - term.histf + term.scr - ny1;
	}
	do {
		found = 0;
		for (p = term.kgr->placements; p; p = p->next) {
			int er;
			if (p->is_virtual || p->parent_img_seq != 0)
				continue;
			er = p->eff_rows > 0 ? p->eff_rows : 1;
			if (p->reflow_y == INT_MIN ||
			    p->y + er - 1 - term.scr < -HISTSIZE ||
			    p->y - term.scr >= row) {
				kgr_unlink_placement(term.kgr, p);
				found = 1;
				break;
			}
		}
	} while (found);
	kgr_in_reflow = 0;
	#else
	(void)row; (void)ny1;
	#endif
}

void
kgr_resize_alt(int col, int row)
{
	KittyPlacement *p;
	int found;
	if (!term.kgr)
		return;
	do {
		found = 0;
		for (p = term.kgr->placements; p; p = p->next) {
			int er;
			if (p->is_virtual || p->parent_img_seq != 0)
				continue;
			er = p->eff_rows > 0 ? p->eff_rows : 1;
			if (p->x >= col || p->y >= row || p->y + er - 1 < 0) {
				kgr_unlink_placement(term.kgr, p);
				found = 1;
				break;
			}
		}
	} while (found);
}

int
kgr_max_visible_row(void)
{
	KittyPlacement *p;
	int n = -1;
	if (!term.kgr)
		return -1;
	for (p = term.kgr->placements; p; p = p->next) {
		int rx, ry, er, bot;
		if (p->is_virtual)
			continue;
		if (!kgr_resolve_placement_pos(term.kgr, p, &rx, &ry, NULL))
			continue;
		er = p->eff_rows > 0 ? p->eff_rows : 1;
		bot = ry - term.scr + er - 1;
		if (bot > n)
			n = MIN(bot, term.row - 1);
	}
	return n;
}

static int
kgr_row_has_placeholder(int y)
{
	Line line = kgr_get_line(y);
	for (int x = 0; x < term.col; x++) {
		if (line[x].mode & ATTR_KITTY_PLACEHOLDER)
			return 1;
	}
	return 0;
}

int
kgr_has_visible(void)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *p;
	int y;

	if (!g)
		return 0;
	for (p = g->placements; p; p = p->next) {
		if (kgr_is_placement_visible_g(g, p))
			return 1;
	}
	for (p = g->placements; p; p = p->next) {
		if (p->is_virtual) {
			for (y = 0; y < term.row; y++) {
				if (kgr_row_has_placeholder(y))
					return 1;
			}
			break;
		}
	}
	return 0;
}

int
kgr_layer_mask(void)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *p;
	int mask = 0;
	int has_virt = 0;

	if (!g)
		return 0;
	for (p = g->placements; p; p = p->next) {
		if (p->is_virtual) {
			has_virt = 1;
			continue;
		}
		if (!kgr_is_placement_visible_g(g, p))
			continue;
		if (p->z < KGR_Z_BELOW_BG_LIMIT)
			mask |= KGR_LAYER_BELOW_BG;
		else if (p->z < 0)
			mask |= KGR_LAYER_BELOW_TEXT;
		else
			mask |= KGR_LAYER_ABOVE_TEXT;
	}
	/* Official Kitty semantics: Unicode placeholders render at z = -1 (below text & cursor). */
	if (has_virt && !(mask & KGR_LAYER_BELOW_TEXT)) {
		for (int y = 0; y < term.row; y++) {
			if (kgr_row_has_placeholder(y)) {
				mask |= KGR_LAYER_BELOW_TEXT;
				break;
			}
		}
	}
	return mask;
}

void
kgr_mark_layer_dirty(int layer_mask)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *p;
	int has_virt = 0;

	if (!g || !term.dirty)
		return;
	for (p = g->placements; p; p = p->next) {
		int pmask, rx, ry;
		int y1, y2, er;
		if (p->is_virtual) {
			has_virt = 1;
			continue;
		}
		if (!kgr_is_placement_visible_g(g, p))
			continue;
		if (!kgr_resolve_placement_pos(g, p, &rx, &ry, NULL))
			continue;
		if (p->z < KGR_Z_BELOW_BG_LIMIT)
			pmask = KGR_LAYER_BELOW_BG;
		else if (p->z < 0)
			pmask = KGR_LAYER_BELOW_TEXT;
		else
			pmask = KGR_LAYER_ABOVE_TEXT;
		if (!(pmask & layer_mask))
			continue;
		er = p->eff_rows > 0 ? p->eff_rows : 1;
		y1 = MAX(0, ry);
		y2 = MIN(term.row - 1, ry + er - 1);
		for (int y = y1; y <= y2; y++)
			term.dirty[y] = DIRTY_FULL;
	}
	if (has_virt && (layer_mask & KGR_LAYER_BELOW_TEXT)) {
		for (int y = 0; y < term.row; y++) {
			if (kgr_row_has_placeholder(y))
				term.dirty[y] = DIRTY_FULL;
		}
	}
}

void
kgr_mark_translucent_dirty(void)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *p;
	int has_virt = 0;

	if (!g || !term.dirty)
		return;
	for (p = g->placements; p; p = p->next) {
		int rx, ry;
		if (p->is_virtual) {
			has_virt = 1;
			continue;
		}
		if (!p->img || p->img->opaque || !kgr_is_placement_visible_g(g, p))
			continue;
		if (!kgr_resolve_placement_pos(g, p, &rx, &ry, NULL))
			continue;
		{
			int er = p->eff_rows > 0 ? p->eff_rows : 1;
			int y1 = MAX(0, ry);
			int y2 = MIN(term.row - 1, ry + er - 1);
			for (int y = y1; y <= y2; y++)
				term.dirty[y] = DIRTY_FULL;
		}
	}
	if (has_virt) {
		for (int y = 0; y < term.row; y++) {
			if (kgr_row_has_placeholder(y))
				term.dirty[y] = DIRTY_FULL;
		}
	}
}

KittyPlacement *
kgr_find_virtual(uint32_t img_id, uint32_t placement_id)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *p;

	if (!g || !img_id)
		return NULL;
	for (p = g->placements; p; p = p->next) {
		if (!p->is_virtual || p->img_id != img_id)
			continue;
		if (placement_id == 0 || p->id == placement_id)
			return p;
	}
	return NULL;
}

#endif /* KITTY_GRAPHICS_PATCH */
