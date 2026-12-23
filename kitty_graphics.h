#ifndef KITTY_GRAPHICS_H
#define KITTY_GRAPHICS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <pixman.h>

/* Layer bitmask for Kitty Graphics z-index compositing.
 * Spec: z < INT32_MIN/2 (-1073741824) draws beneath non-default cell bg;
 *       -1073741824 <= z < 0 (and Unicode placeholders at z=-1) draw above
 *       cell bg and beneath text fg; z >= 0 draw above text fg. */
#define KGR_Z_BELOW_BG_LIMIT   (-1073741824)
#define KGR_PARENT_DEPTH_LIMIT 8
#define KGR_DEFAULT_FRAME_GAP  40

enum kgr_layer {
	KGR_LAYER_BELOW_BG   = 1 << 0,
	KGR_LAYER_BELOW_TEXT = 1 << 1,
	KGR_LAYER_ABOVE_TEXT = 1 << 2,
};

enum kgr_anim_state {
	KGR_ANIM_STOPPED = 0,
	KGR_ANIM_LOADING = 1,
	KGR_ANIM_RUNNING = 2,
};

typedef struct KittyFrame {
	unsigned char *pixels; /* width * height * 4 premultiplied PIXMAN_a8r8g8b8 */
	int opaque;
	int gap;               /* ms: 0 = gapless, >0 = display duration */
} KittyFrame;

typedef struct KittyImage {
	struct KittyImage *prev, *next;
	uint32_t id;
	uint32_t image_number;
	uint64_t seq;
	uint64_t last_used;
	int width, height;
	unsigned char *pixels; /* premultiplied PIXMAN_a8r8g8b8 (aliases frames[current_frame].pixels when frame_count > 0) */
	size_t bytes;
	int cached;           /* static pixels are nonresident, backed by the file */
	int cache_valid;      /* disk copy stays valid even while pixels are resident */
	off_t cache_offset;
	int opaque;
	int transient;
	int refcount;
	/* Indexed color support (f=8, f=16) */
	int indexed_bpp;
	unsigned char *indexed_data;
	uint64_t palette_gen;
	uint64_t pixel_gen;
	/* Pure-CPU animation frames */
	KittyFrame *frames;
	uint32_t frame_count, frame_cap;
	uint32_t current_frame;
	int anim_state;
	uint32_t max_loops, cur_loop;
	int64_t frame_shown_ms;
	int64_t anim_duration;
	int is_drawn;
} KittyImage;

typedef struct KittyPlacement {
	struct KittyPlacement *prev, *next;
	KittyImage *img;
	uint32_t img_id;
	uint32_t id;
	uint64_t internal_id;
	uint64_t parent_img_seq;
	uint64_t parent_placement_internal_id;
	int32_t rel_x, rel_y;
	int x, y;         /* cell anchor; viewport-relative y (<0 = history) */
	int reflow_y;
	int cell_x_offset, cell_y_offset;
	int src_x, src_y, src_w, src_h;
	int cols, rows;   /* requested c, r (0 = auto) */
	int eff_cols, eff_rows;
	int32_t z;
	int is_virtual;
	pixman_image_t *scaled;
	int scaled_w, scaled_h;
	int scaled_cw, scaled_ch;
	uint64_t scaled_gen;
	size_t scaled_bytes;
} KittyPlacement;

struct KittyGraphics {
	KittyImage *images;
	KittyImage *images_tail;
	KittyPlacement *placements;
	KittyPlacement *placements_tail;
	size_t total_bytes;  /* resident decoded pixels only */
	int cache_fd;        /* one anonymous, disk-backed file per manager */
	size_t cache_bytes;  /* nonresident decoded pixels only */
	size_t cache_write_offset;
	size_t scaled_bytes;
	uint32_t next_id;
	uint64_t next_seq;
	uint64_t next_placement_id;
	int relative_count;
	uint64_t clock;
	struct {
		int active;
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
		uint32_t present_mask;
		unsigned char *buf;
		size_t len, cap;
		/* incremental base64 decoder state */
		unsigned char b64_pend[4];
		int b64_npend;
	} chunk;
};

/* Lifecycle */
KittyGraphics *kgr_create(void);
void kgr_destroy(KittyGraphics *g);
void kgr_clear(KittyGraphics *g);
void kgr_clear_visible(KittyGraphics *g);
void kgr_clear_scrollback(KittyGraphics *g);

/* Protocol entry point (data points past "ESC_G", without ST) */
void kgr_handle_apc(const char *data, size_t len);

/* Scrollback, reflow & palette integration */
void kgr_scroll(int n);
void kgr_scroll_region(int top, int bot, int n, int savehist, int scr, int mark_dirty);
void kgr_reflow_begin(void);
void kgr_reflow_move(int oldy, int newy);
void kgr_reflow_end(int row, int ny1);
void kgr_resize_alt(int col, int row);
int kgr_max_visible_row(void);
void kgr_invalidate_caches(void);
void kgr_palette_changed(void);
void kgr_ensure_image_pixels(KittyImage *im);

/* Relative placement & animation scheduler */
int kgr_resolve_placement_pos(KittyGraphics *g, const KittyPlacement *p,
                              int *out_x, int *out_y, int *has_virtual_ancestor);
int kgr_tick_animations(int64_t now_ms, double *next_timeout_ms);
void kgr_next_anim_timeout(int64_t now_ms, double *next_timeout_ms);

/* Unicode placeholder diacritic mapping (1..297, or 0 if invalid) */
int kgr_diacritic_to_num(Rune code);

/* Renderer queries & helpers */
int kgr_has_visible(void);
int kgr_layer_mask(void);
KittyPlacement *kgr_find_virtual(uint32_t img_id, uint32_t placement_id);
void kgr_mark_layer_dirty(int layer_mask);
void kgr_mark_translucent_dirty(void);
void kgr_placement_geometry(const KittyPlacement *p, int cw, int ch,
                            int *eff_cols, int *eff_rows,
                            int *dst_w, int *dst_h,
                            int *pad_x, int *pad_y);
pixman_image_t *kgr_scale_surface(const unsigned char *pixels,
                                  int img_w, int img_h,
                                  int sx, int sy, int sw, int sh,
                                  int dst_w, int dst_h);
void kgr_placement_ensure_scaled(KittyGraphics *g, KittyPlacement *p,
                                 int cw, int ch, int dst_w, int dst_h);

/* Called by kitty_graphics.c */
void tkgr_advance_cursor(int cols, int rows);
void xkgr_palette_color(uint8_t idx, unsigned char *r, unsigned char *g, unsigned char *b);

#endif /* KITTY_GRAPHICS_H */
