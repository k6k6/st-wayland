/* See LICENSE for license details. */
/*
 * Wayland backend for st. Software rendering into wl_shm buffers uses
 * fcft for text, FreeType for vector outlines and pixman for composition.
 * Keyboard input is translated with xkbcommon.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <malloc.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <libgen.h>
#include <linux/input-event-codes.h>

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>
#include <fontconfig/fontconfig.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "cursor-shape-v1-client-protocol.h"
#include "xdg-system-bell-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"

char *argv0;
#include "arg.h"
#include "st.h"
#include "win.h"

#if KITTY_GRAPHICS_PATCH
#include "kitty_graphics.h"
#endif // KITTY_GRAPHICS_PATCH

#if UNDERCURL_PATCH
/* Undercurl slope types */
enum undercurl_slope_type {
	UNDERCURL_SLOPE_ASCENDING = 0,
	UNDERCURL_SLOPE_TOP_CAP = 1,
	UNDERCURL_SLOPE_DESCENDING = 2,
	UNDERCURL_SLOPE_BOTTOM_CAP = 3
};
#endif // UNDERCURL_PATCH

#if ANYGEOMETRY_PATCH
typedef enum {
	PixelGeometry,
	CellGeometry
} Geometry;
#endif // ANYGEOMETRY_PATCH

/* modifiers */
#define XK_ANY_MOD    UINT_MAX
#define XK_NO_MOD     0
#define XK_SWITCH_MOD (1<<13|1<<14)

/* function definitions used in config.h */
static void clipcopy(const Arg *);
static void clippaste(const Arg *);
static void numlock(const Arg *);
static void selpaste(const Arg *);
static void ttysend(const Arg *);
static void zoom(const Arg *);
static void zoomabs(const Arg *);
static void zoomreset(const Arg *);

/* wayland helpers used by patches */
static struct wl_buffer *wlcreateshmbuffer(int, int, void **, size_t *);

#include "patch/st_include.h"
#include "patch/x_include.h"

/* config.h for applying patches and the configuration. */
#include "config.h"

#if CSI_22_23_PATCH
/* size of title stack */
#define TITLESTACKSIZE 8
#endif // CSI_22_23_PATCH

/* macros */
#define IS_SET(flag)		((win.mode & (flag)) != 0)
#define TRUERED(x)		(((x) & 0xff0000) >> 8)
#define TRUEGREEN(x)		(((x) & 0xff00))
#define TRUEBLUE(x)		(((x) & 0xff) << 8)

/* mouse event passed around by the pointer handlers */
enum { MousePress, MouseRelease, MouseMotion };
typedef struct {
	int type;
	int button;
	uint state;
	int x, y;     /* buffer pixel coordinates */
	uint32_t time;
} MouseEvent;

/* Keep sparse updates separate without allocating in the drawing path. */
#define DAMAGE_MAX_RECTS 32
typedef struct {
	int x1, y1, x2, y2;
} DamageRect;

typedef struct {
	DamageRect rects[DAMAGE_MAX_RECTS];
	unsigned int count;
	int coarse;		/* too many regions: retain a conservative bounding box */
} DamageRegion;

/*
 * wl_shm backed buffer.  Frames are rendered straight into the buffer that
 * will be committed (no intermediate off-screen surface); see xstartdraw().
 */
typedef struct {
	struct wl_buffer *buffer;
	void *data;
	size_t size;
	int width, height, stride;
	int busy;		/* held by the compositor */
	struct timespec used;	/* when it was last committed */
	DamageRegion damage;	/* changes since the compositor last saw this buffer */
	VecContext *cr;
	pixman_image_t *pix; /* wraps data; owns no pixels */
} ShmBuffer;

static inline ushort sixd_to_16bit(int);
static int xmakeglyphfontspecs(GlyphFontSpec *, const Glyph *, int, int, int);
#if LIGATURES_PATCH && WIDE_GLYPHS_PATCH
static void xdrawglyphfontspecs(const GlyphFontSpec *, Glyph, int, int, int, int, int);
#elif LIGATURES_PATCH || WIDE_GLYPHS_PATCH
static void xdrawglyphfontspecs(const GlyphFontSpec *, Glyph, int, int, int, int);
#else
static void xdrawglyphfontspecs(const GlyphFontSpec *, Glyph, int, int, int);
#endif // WIDE_GLYPHS_PATCH | LIGATURES_PATCH
void xdrawglyph(Glyph, int, int);
static void xclear(int, int, int, int);
static void xinit(int, int);
static void cresize(int, int);
static void xresize(int, int);
static void xhints(void);
static int xloadcolor(int, const char *, Color *);
static int xloadfont(Font *, FcPattern *);
static void xloadfonts(const char *, double);
static void xunloadfont(Font *);
static void xunloadfonts(void);
static void fcftcache_endframe(void);
static void fcftdraw(Color *, const GlyphFontSpec *, int, int, int, int, int);
static void xsetenv(void);
static int evcol(MouseEvent *);
static int evrow(MouseEvent *);

static void kpress(xkb_keycode_t);
#if KITTY_KEYBOARD_PATCH
static void kittyrelease(xkb_keycode_t);
static void kittyreset(void);
#endif // KITTY_KEYBOARD_PATCH
static uint buttonmask(uint);
static void brelease(MouseEvent *);
static void bpress(MouseEvent *);
static void bmotion(MouseEvent *);
static void setsel(char *, uint32_t);
static int mouseaction(MouseEvent *, uint);
static void mousesel(MouseEvent *, int);
static void mousereport(MouseEvent *);
static char *kmap(KeySym, uint);
static int match(uint, uint);

static void drawrect(Color *, int, int, int, int);
static void drawglyphs(Color *, const GlyphFontSpec *, int, int, int, int, int);
static void resetclip(void);
void wlfillrect(const Color *, int, int, int, int);
static void adddamage(int, int, int, int);
static inline uint32_t premulpixel(const Color *);
static void present(void);
static void updatesize(void);
#if CURSOR_TRAIL_PATCH
static void trailreset(void);
#endif
static void pastestart(int);
static void pasteread(void);
static void sendqueue_flush(int);
static uint modstate(void);

static void run(void);
static void usage(void);

/* Globals */
Term term;
DC dc;
XWindow xw;
/* local st pointer request (text/url/hidden), before app OSC 22 layer */
static int pointerlocal = POINTER_TEXT;
XSelection xsel;
TermWindow win;

#if CSI_22_23_PATCH
static int tstki; /* title stack index */
static char *titlestack[TITLESTACKSIZE]; /* title stack */
#endif // CSI_22_23_PATCH

static char *usedfont = NULL;
static double usedfontsize = 0;
static double defaultfontsize = 0;

#if ALPHA_PATCH
static char *opt_alpha = NULL;
#endif // ALPHA_PATCH
static char *opt_class = NULL;
static char **opt_cmd  = NULL;
static char *opt_embed = NULL;
static char *opt_font  = NULL;
static char *opt_io    = NULL;
static char *opt_line  = NULL;
static char *opt_name  = NULL;
static char *opt_title = NULL;
#if WORKINGDIR_PATCH
static char *opt_dir   = NULL;
#endif // WORKINGDIR_PATCH

#if ALPHA_PATCH && ALPHA_FOCUS_HIGHLIGHT_PATCH
static int focused = 0;
#endif // ALPHA_FOCUS_HIGHLIGHT_PATCH

static uint buttons; /* bit field of pressed buttons */
#if BLINKING_CURSOR_PATCH
static int cursorblinks = 0;
#endif // BLINKING_CURSOR_PATCH
#if VISUALBELL_1_PATCH
static int bellon = 0;    /* visual bell status */
#endif // VISUALBELL_1_PATCH
#if RELATIVEBORDER_PATCH
int borderpx;
#endif // RELATIVEBORDER_PATCH

/* wayland state */
/*
 * Each buffer is win.w*win.h*4 bytes.  One suffices while the compositor
 * releases it right after the commit (wlroots with a GPU renderer does),
 * two when it holds the displayed one; the third is only touched if both
 * others are still held.  Buffers the compositor has released are given
 * back once nothing was drawn for BUFFER_IDLE ms, see trimbuffers().
 */
#define NBUFFERS 3
#define BUFFER_IDLE 5000.0
static ShmBuffer buffers[NBUFFERS];
static ShmBuffer *curbuf;	/* buffer being drawn this frame (xstartdraw..present) */
static ShmBuffer *lastbuf;	/* most recently committed buffer: holds the full picture */
/* Text underlying the last frame, before cursor/IME overlays. Only ordinary
 * text rows participate; decorations keep their original whole-line path. */
static struct {
	Glyph *cells;
	unsigned char *valid;
	int cols, rows, mode, enabled, blocked;
	Line *screen;
} painted;
static struct { int active, left, right; } paintclip;
static void paintprepare(void);
#if LIGATURES_PATCH
/* A full line drawn in this frame has already restored the previous cursor. */
static Line *restoredrows;
static int restoredrowcap;
#elif KITTY_GRAPHICS_PATCH
/* Rows completed by xdrawline_pass(..., PASS_FG) already restored the cursor
 * and composited below-text images; drawcursor() must not repaint them. */
static Line *kgr_restoredrows;
static int kgr_restoredrowcap;
#endif
static int wlevents;          /* incremented whenever an event of interest arrived */
static int ttystarted;        /* the pty exists; cresize may call ttyresize */
static int pendingw, pendingh; /* logical size from the last xdg_toplevel configure */
#if ALPHA_PATCH
static int pendingfullscreen, isfullscreen;
#endif // ALPHA_PATCH
static int pendingsuspended, issuspended;
static int opaqueregion_set = -1, opaquew, opaqueh;
static uint32_t seatversion;
static uint32_t compositorversion;
static uint32_t datadevmgrversion;
static int outputscale = 1;   /* integer scale when fractional scaling is unavailable */
static uint32_t fracscale120;  /* fractional scale in 1/120 units, 0 = none */

/* keyboard repeat */
static struct {
	int32_t rate;   /* repeats per second */
	int32_t delay;  /* ms */
	xkb_keycode_t key;
	int active;
	struct timespec next;
} kbrepeat = { .rate = 25, .delay = 600 };

/* mouse wheel accumulation */
static double axisacc[2];
static int axisacc120[2];
static struct {
	int has_axis;
	int has_discrete;
	int has_value120;
	int stopped;
	double axis;
	int32_t discrete;
	int32_t value120;
	uint32_t time;
} axispending[2];

/* input method (zwp_text_input_v3) */
static struct {
	int active;              /* text input has entered our surface */
	char *preedit;           /* current (applied) preedit string, NULL if none */
	int pre_begin, pre_end;  /* cursor range in preedit, byte offsets, -1 = hidden */
	int row, col, ncells;    /* where the applied preedit was last drawn */
	/* pending state, applied on done */
	char *ppreedit;
	int ppre_begin, ppre_end;
	char *pcommit;
	int spotx, spoty;        /* last cursor cell reported via xximspot */
} ime = { .pre_begin = -1, .pre_end = -1, .ppre_begin = -1, .ppre_end = -1, .row = -1 };

static void textinput_setup(void);
static void textinput_setrect(int, int);
static void drawpreedit(int, int);

/* pending paste */
static struct {
	int fd;
	int first;
	int append;
} paste = { .fd = -1 };

/* Immutable bytes, owned by the selection slots and pending transfers. */
struct SelectionSnapshot {
	char *bytes;
	size_t len, refs;
};

/* queued selection transfers to other clients */
typedef struct {
	int fd;
	SelectionSnapshot *snapshot;
	const char *data;
	size_t len, off;
} SendJob;
#define NSENDJOBS 8
static SendJob sendjobs[NSENDJOBS];

/* per offer data: the mime types we will request */
typedef struct {
	char *mime;
	int rank;
	char *dndmime;
	int dndrank;
	uint32_t actions;
} OfferData;

static const char *textmimes[] = {
	"text/plain;charset=utf-8",
	"UTF8_STRING",
	"text/plain",
	"TEXT",
	"STRING",
};

static const char *dndmimes[] = {
	"text/uri-list",
	"text/plain;charset=utf-8",
	"UTF8_STRING",
	"text/plain",
};

/* active drag-and-drop state */
static struct {
	struct wl_data_offer *offer;
	int accepted;
	int isuri;
	uint32_t serial;
} dnd;

#define DND_MAX_BYTES (1024 * 1024)
static struct {
	int fd;
	struct wl_data_offer *offer;
	int isuri;
	char *buf;
	size_t len, cap;
	int truncated;
} dndrx = { .fd = -1 };

#include "patch/x_include.c"

/*
 * Shared memory buffers
 */
static int
createshmfile(size_t size)
{
	int fd;

#ifdef __linux__
	fd = memfd_create("st-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd >= 0) {
		fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_SEAL);
	}
#else
	fd = -1;
#endif
	if (fd < 0) {
		char name[64];
		int retries = 100;
		do {
			snprintf(name, sizeof name, "/st-shm-%d-%ld", getpid(), random());
			fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			if (fd >= 0) {
				shm_unlink(name);
				break;
			}
		} while (--retries > 0 && errno == EEXIST);
		if (fd < 0)
			return -1;
	}
	if (ftruncate(fd, size) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

struct wl_buffer *
wlcreateshmbuffer(int width, int height, void **datap, size_t *sizep)
{
	struct wl_shm_pool *pool;
	struct wl_buffer *buffer;
	int fd, stride = width * 4;
	size_t size = (size_t)stride * height;
	void *data;

	if ((fd = createshmfile(size)) < 0)
		return NULL;
	data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return NULL;
	}
#ifdef MADV_HUGEPAGE
	/*
	 * The whole buffer is rewritten on every full-screen update; huge
	 * pages make those stores noticeably cheaper (fewer TLB misses).
	 * Purely advisory - ignored where shmem THP is disabled.
	 */
	madvise(data, size, MADV_HUGEPAGE);
#endif
	pool = wl_shm_create_pool(xw.shm, fd, size);
	buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
			WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	if (datap)
		*datap = data;
	if (sizep)
		*sizep = size;
	return buffer;
}

static unsigned int frameevents;

static void
bufferrelease(void *data, struct wl_buffer *buffer)
{
	ShmBuffer *b = data;
	b->busy = 0;
	frameevents++;
}

static const struct wl_buffer_listener bufferlistener = { bufferrelease };

/*
 * Keep one frame callback outstanding and accumulate terminal changes while
 * waiting. Hidden surfaces may receive no callbacks: progressively space out
 * fallback commits, retaining the callback so previews/restoration can wake
 * us immediately. The bounded fallback also handles broken compositors.
 */
#define FRAME_TIMEOUT 100.0
#define FRAME_TIMEOUT_MAX 2000.0
static struct wl_callback *framecb;
static struct timespec framereq; /* last successful commit, including fallbacks */
static double frameinterval = FRAME_TIMEOUT;
static int frameurgent;
static int presentpending;	/* drawing deferred for a callback or free buffer */
static int forcedraw;		/* commit the next frame even if it changes nothing */

/* Input should escape a long fallback wait, while still respecting normal
 * compositor pacing. PTY output (including OSC colors) must not call this. */
static void
frameresume(void)
{
	if (frameinterval > FRAME_TIMEOUT)
		frameurgent = 1;
	frameinterval = FRAME_TIMEOUT;
}

static void
frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	if (cb == framecb) {
		framecb = NULL;
		frameinterval = FRAME_TIMEOUT;
		frameevents++;
	}
	wl_callback_destroy(cb);
}

static const struct wl_callback_listener framelistener = { frame_done };

/* milliseconds we may still wait for the pending frame callback, or -1 */
static double
framewait(const struct timespec *nowp)
{
	struct timespec now = *nowp;
	double left;

	if (!framecb || frameurgent)
		return -1;
	left = frameinterval - TIMEDIFF(now, framereq);
	return left > 0 ? left : -1;
}

static void
damageclear(DamageRegion *damage)
{
	damage->count = 0;
	damage->coarse = 0;
}

static DamageRect
damagebounds(DamageRect a, DamageRect b)
{
	return (DamageRect){MIN(a.x1, b.x1), MIN(a.y1, b.y1),
	                    MAX(a.x2, b.x2), MAX(a.y2, b.y2)};
}

/* Merge containment and adjacent intervals with the same other span.
 * The region belongs to one buffer, so it survives frames drawn elsewhere. */
static void
damageadd(DamageRegion *damage, DamageRect rect)
{
	unsigned int i;

	if (rect.x1 >= rect.x2 || rect.y1 >= rect.y2)
		return;
	if (damage->coarse) {
		damage->rects[0] = damagebounds(damage->rects[0], rect);
		return;
	}
	for (i = 0; i < damage->count;) {
		DamageRect r = damage->rects[i];
		if (r.x1 <= rect.x1 && r.y1 <= rect.y1 &&
		    r.x2 >= rect.x2 && r.y2 >= rect.y2)
			return;
		if ((rect.x1 <= r.x1 && rect.y1 <= r.y1 &&
		     rect.x2 >= r.x2 && rect.y2 >= r.y2) ||
		    (r.y1 == rect.y1 && r.y2 == rect.y2 &&
		     r.x1 <= rect.x2 && rect.x1 <= r.x2) ||
		    (r.x1 == rect.x1 && r.x2 == rect.x2 &&
		     r.y1 <= rect.y2 && rect.y1 <= r.y2)) {
			rect = damagebounds(rect, r);
			damage->rects[i] = damage->rects[--damage->count];
			i = 0; /* the enlarged interval may join an earlier one */
		} else {
			i++;
		}
	}
	if (damage->count == DAMAGE_MAX_RECTS) {
		for (i = 0; i < damage->count; i++)
			rect = damagebounds(rect, damage->rects[i]);
		damage->count = 0;
		damage->coarse = 1;
	}
	damage->rects[damage->count++] = rect;
}

static void
destroybuffer(ShmBuffer *b)
{
	if (b->pix)
		pixman_image_unref(b->pix);
	if (b->cr)
		vec_destroy(b->cr);
	if (b->buffer)
		wl_buffer_destroy(b->buffer);
	if (b->data)
		munmap(b->data, b->size);
	if (lastbuf == b)
		lastbuf = NULL;
	if (curbuf == b)
		curbuf = NULL;
	memset(b, 0, sizeof(*b));
}

/*
 * A released wl_buffer may be destroyed without changing what the surface
 * shows (wl_surface.attach), and a terminal sits idle most of the time, so
 * buffers that were not committed for BUFFER_IDLE ms are returned to the
 * system.  Without a buffer holding the previous picture the next frame
 * starts from scratch: startframe() then repaints every line.
 * Returns the milliseconds until the next buffer is due, or -1.
 */
static double
trimbuffers(const struct timespec *nowp)
{
	struct timespec now = *nowp;
	double left, next = -1;
	int i;

	for (i = 0; i < NBUFFERS; i++) {
		ShmBuffer *b = &buffers[i];
		if (!b->buffer || b->busy || b == curbuf)
			continue;
		left = BUFFER_IDLE - TIMEDIFF(now, b->used);
		if (left <= 0)
			destroybuffer(b);
		else if (next < 0 || left < next)
			next = left;
	}
	return next;
}

/*
 * Find a buffer of the given size that the compositor is not holding.
 * The best choice is lastbuf itself (compositors that copy on commit
 * release it at once): it already holds the complete picture, so nothing
 * needs to be copied.  Otherwise any other free buffer will do; the parts
 * of it that went stale are refreshed from lastbuf in startframe().
 */
static ShmBuffer *
getbuffer(int width, int height)
{
	ShmBuffer *b, *cand = NULL;
	uint32_t *p, pix;
	size_t n;
	int i;

	for (i = 0; i < NBUFFERS; i++) {
		b = &buffers[i];
		/* buffers of a stale size are useless: free them right away */
		if (!b->busy && b->buffer &&
		    (b->width != width || b->height != height))
			destroybuffer(b);
	}
	if (lastbuf && !lastbuf->busy) {
		cand = lastbuf;
	} else {
		for (i = 0; i < NBUFFERS; i++) {
			b = &buffers[i];
			if (b->busy)
				continue;
			cand = b;
			if (b->buffer)
				break; /* allocated and free: prefer it */
		}
	}
	if (!cand)
		return NULL;
	b = cand;
	if (!b->buffer) {
		b->buffer = wlcreateshmbuffer(width, height, &b->data, &b->size);
		if (!b->buffer)
			return NULL;
		b->width = width;
		b->height = height;
		b->stride = width * 4;
		damageclear(&b->damage);
		damageadd(&b->damage, (DamageRect){0, 0, width, height});
		wl_buffer_add_listener(b->buffer, &bufferlistener, b);
		b->pix = pixman_image_create_bits_no_clear(PIXMAN_a8r8g8b8,
				width, height, b->data, b->stride);
		if (!b->pix) {
			destroybuffer(b);
			die("could not create pixman shm image\n");
		}
		b->cr = vec_create(b->pix);
		if (vec_status(b->cr) != VEC_STATUS_SUCCESS) {
			destroybuffer(b);
			die("could not create vector context\n");
		}
		vec_set_antialias(b->cr, VEC_ANTIALIAS_NONE);
		vec_set_operator(b->cr, VEC_OPERATOR_OVER);
		/*
		 * Start from the default background so that nothing can show
		 * through if some area is neither copied nor drawn.
		 */
		pix = premulpixel(&dc.col[defaultbg]);
		p = b->data;
		for (n = (size_t)width * height; n > 0; n--)
			*p++ = pix;
	}
	return b;
}

/* record that a region of the window changed */
void
adddamage(int x, int y, int w, int h)
{
	DamageRect rect;
	int i;

	if (w <= 0 || h <= 0)
		return;
	if (paintclip.active) {
		int right = MIN((int64_t)x + w, paintclip.right);
		x = MAX(x, paintclip.left);
		w = right - x;
		if (w <= 0)
			return;
	}
	rect = (DamageRect){MAX(x, 0), MAX(y, 0),
		MIN((int64_t)x + w, win.w), MIN((int64_t)y + h, win.h)};
	for (i = 0; i < NBUFFERS; i++) {
		ShmBuffer *b = &buffers[i];
		if (!b->buffer)
			continue;
		/* A pending resize must never extend damage beyond an old buffer. */
		DamageRect clipped = {rect.x1, rect.y1,
			MIN(rect.x2, b->width), MIN(rect.y2, b->height)};
		damageadd(&b->damage, clipped);
	}
}

/*
 * Can this pixel row skip restoration from the previous buffer? Dirty lines
 * normally repaint the whole width (borders included); a valid saved text row
 * may instead repaint only changed pixels, so preserve its untouched pixels.
 */
static int
pixelrowdirty(int py)
{
	#if ANYSIZE_PATCH
	int top = win.vborderpx;
	#else
	int top = borderpx;
	#endif // ANYSIZE_PATCH
	int row;

	if (!term.dirty || term.row <= 0 || win.ch <= 0)
		return 0;
	if (py < top)
		row = 0;
	else if (py >= top + term.row * win.ch)
		row = term.row - 1;
	else
		row = (py - top) / win.ch;
	/* Partial text repaint needs the rest of its row from the last buffer. */
	return term.dirty[row] && !(painted.enabled && painted.valid[row]);
}

#if REFLOW_PATCH
/* Where scrolling has taken row y of the last frame; -1 if it is gone. */
static int
scrolledrow(int y)
{
	const RowScroll *s;
	int i;

	for (i = 0; i < term.nscrolls && y >= 0; i++) {
		s = &term.scrolls[i];
		if (!BETWEEN(y, s->top, s->bot))
			continue;
		y -= s->n;
		if (!BETWEEN(y, s->top, s->bot))
			y = -1;
	}
	return y < term.row ? y : -1;
}
#else
#define scrolledrow(y) (y)
#endif // REFLOW_PATCH

/*
 * Bring only stale regions up to date; rows about to be repainted need no
 * copy, unless scrollpixels() is going to move what they hold.
 */
static void
copybufferdamage(ShmBuffer *dst, const ShmBuffer *src)
{
	int all = 0;
	const unsigned char *srcdata;
	unsigned char *dstdata;

	#if REFLOW_PATCH
	all = term.nscrolls > 0;
	#endif // REFLOW_PATCH
	if (dst == src || !dst->damage.count)
		return;
	srcdata = (const unsigned char *)pixman_image_get_data(src->pix);
	dstdata = (unsigned char *)pixman_image_get_data(dst->pix);
	for (unsigned int i = 0; i < dst->damage.count; i++) {
		DamageRect r = dst->damage.rects[i];
		int x2 = MIN(r.x2, MIN(dst->width, src->width));
		int y2 = MIN(r.y2, MIN(dst->height, src->height));
		int rowbytes = (x2 - r.x1) * 4;
		if (rowbytes <= 0 || y2 <= r.y1)
			continue;
		for (int py = r.y1; py < y2; py++) {
			if (!all && pixelrowdirty(py))
				continue;
			memcpy(dstdata + (size_t)py * dst->stride + r.x1 * 4,
			       srcdata + (size_t)py * src->stride + r.x1 * 4,
			       rowbytes);
		}
	}
}

/*
 * Begin a frame: pick a free buffer and bring the parts of it that changed
 * since it was last drawn up to date from the previous frame - except for
 * the pixel rows that are going to be redrawn anyway.  A full-screen
 * refresh therefore copies nothing; typing copies a few cells.
 */
static int
startframe(void)
{
	ShmBuffer *b;

	if (curbuf)
		return 1; /* frame already in progress */
	if (!xw.configured)
		return 0; /* no buffer may be committed before the first configure */

	b = getbuffer(win.w, win.h);
	if (!b) {
		presentpending = 1; /* retried once a buffer is released */
		return 0;
	}
	presentpending = 0;
	paintprepare();

	if (lastbuf) {
		copybufferdamage(b, lastbuf);
	} else {
		/* nothing holds the previous picture (first frame, or the
		 * buffers were trimmed while idle): repaint everything */
		for (int y = 0; term.dirty && y < term.row; y++)
			term.dirty[y] = 1;
	}
	/*
	 * b->damage is kept: it is what the compositor has not seen in this
	 * buffer yet, and this frame's drawing accumulates on top of it.
	 */
	#if LIGATURES_PATCH
	if (restoredrowcap < term.row) {
		restoredrowcap = term.row;
		restoredrows = xrealloc(restoredrows, restoredrowcap * sizeof(*restoredrows));
	}
	if (restoredrowcap)
		memset(restoredrows, 0, restoredrowcap * sizeof(*restoredrows));
	#elif KITTY_GRAPHICS_PATCH
	if (kgr_restoredrowcap < term.row) {
		kgr_restoredrowcap = term.row;
		kgr_restoredrows = xrealloc(kgr_restoredrows, kgr_restoredrowcap * sizeof(*kgr_restoredrows));
	}
	if (kgr_restoredrowcap)
		memset(kgr_restoredrows, 0, kgr_restoredrowcap * sizeof(*kgr_restoredrows));
	#endif

	curbuf = b;
	xw.draw = b->cr;
	xw.pix = b->pix;
	vec_reset_clip(xw.draw);
	#if BOXDRAW_PATCH
	boxdraw_xinit(xw.draw);
	#endif // BOXDRAW_PATCH
	return 1;
}

#if ALPHA_PATCH && !ALPHA_GRADIENT_PATCH
static float effectivealpha(void);
#endif

static int
surfaceisopaque(void)
{
#if ALPHA_PATCH
	if (isfullscreen)
		return 1;
#if ALPHA_GRADIENT_PATCH
	return 0;
#else
	return effectivealpha() >= 1.0f;
#endif // ALPHA_GRADIENT_PATCH
#else
	return 1;
#endif // ALPHA_PATCH
}

static void
updateopaqueregion(void)
{
	int opaque;
	struct wl_region *region;

	if (!xw.win || !xw.compositor || xw.lw <= 0 || xw.lh <= 0)
		return;
	opaque = surfaceisopaque();
	if (opaque) {
		if (opaqueregion_set == 1 && opaquew == xw.lw && opaqueh == xw.lh)
			return;
		region = wl_compositor_create_region(xw.compositor);
		wl_region_add(region, 0, 0, xw.lw, xw.lh);
		wl_surface_set_opaque_region(xw.win, region);
		wl_region_destroy(region);
		opaqueregion_set = 1;
		opaquew = xw.lw;
		opaqueh = xw.lh;
	} else {
		if (opaqueregion_set == 0)
			return;
		wl_surface_set_opaque_region(xw.win, NULL);
		opaqueregion_set = 0;
		opaquew = 0;
		opaqueh = 0;
	}
}

/* commit the buffer drawn this frame */
void
present(void)
{
	ShmBuffer *b = curbuf;
	struct timespec now;

	if (!b)
		return;
	if (vec_status(b->cr) != VEC_STATUS_SUCCESS)
		die("vector rendering failed\n");
	fcftcache_endframe();
	curbuf = NULL;
	xw.draw = NULL;
	xw.pix = NULL;

	wl_surface_attach(xw.win, b->buffer, 0, 0);
	for (unsigned int i = 0; i < b->damage.count; i++) {
		DamageRect r = b->damage.rects[i];
		if (compositorversion >= 4) {
			wl_surface_damage_buffer(xw.win, r.x1, r.y1,
					r.x2 - r.x1, r.y2 - r.y1);
		} else {
			double sc = xw.scale > 0.0 ? xw.scale : 1.0;
			int lx1 = (int)floor(r.x1 / sc);
			int ly1 = (int)floor(r.y1 / sc);
			int lx2 = (int)ceil(r.x2 / sc);
			int ly2 = (int)ceil(r.y2 / sc);
			wl_surface_damage(xw.win, lx1, ly1,
					MAX(1, lx2 - lx1), MAX(1, ly2 - ly1));
		}
	}
	damageclear(&b->damage);
	b->busy = 1;
	lastbuf = b;
	forcedraw = 0;
	if (xw.viewport) {
		wp_viewport_set_destination(xw.viewport, xw.lw, xw.lh);
	} else if (compositorversion >= 3) {
		wl_surface_set_buffer_scale(xw.win, outputscale);
	}
	if (!issuspended) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (!framecb) {
			framecb = wl_surface_frame(xw.win);
			wl_callback_add_listener(framecb, &framelistener, NULL);
			frameinterval = FRAME_TIMEOUT;
		} else if (!frameurgent && TIMEDIFF(now, framereq) >= frameinterval) {
			frameinterval = MIN(2 * frameinterval, FRAME_TIMEOUT_MAX);
		}
		frameurgent = 0;
		framereq = now;
		b->used = framereq;
	} else {
		frameurgent = 0;
		clock_gettime(CLOCK_MONOTONIC, &b->used);
	}
	updateopaqueregion();
	wl_surface_commit(xw.win);
	if (issuspended)
		win.mode &= ~MODE_VISIBLE;
	wl_display_flush(xw.dpy);
}

/* Vector state is private to saved scopes; text and rectangles clip directly. */
static inline void
setsourceraw(const Color *c)
{
	vec_set_source_rgba(xw.draw,
		c->color.red / 65535.0, c->color.green / 65535.0,
		c->color.blue / 65535.0, c->color.alpha / 65535.0);
}

static void
resetclip(void)
{
	vec_reset_clip(xw.draw);
}

/* Premultiplied ARGB32, rounded consistently with pixman. */
static inline uint32_t
premulpixel(const Color *c)
{
	uint32_t a = c->color.alpha;
	uint32_t r, g, b;

	if (a == 0xffff)
		return 0xff000000u | (c->color.red >> 8) << 16 |
		       (c->color.green >> 8) << 8 | (c->color.blue >> 8);
	r = (c->color.red * a + 32767) / 65535;
	g = (c->color.green * a + 32767) / 65535;
	b = (c->color.blue * a + 32767) / 65535;
	return (a >> 8) << 24 | (r >> 8) << 16 | (g >> 8) << 8 | (b >> 8);
}

/*
 * Fill a rectangle with a solid colour, replacing what was there (like
 * XftDrawRect). Writes directly into the current pixman image.
 */
void
wlfillrect(const Color *c, int x, int y, int w, int h)
{
	unsigned char *data;
	uint32_t *row, pix;
	int stride, sw, sh, x2 = x + w, y2 = y + h, i;

	if (!xw.pix)
		return;
	sw = pixman_image_get_width(xw.pix);
	sh = pixman_image_get_height(xw.pix);
	x = MAX(x, 0);
	y = MAX(y, 0);
	x2 = MIN(x2, sw);
	y2 = MIN(y2, sh);
	if (paintclip.active) {
		x = MAX(x, paintclip.left);
		x2 = MIN(x2, paintclip.right);
	}
	if (x2 <= x || y2 <= y)
		return;

	data = (unsigned char *)pixman_image_get_data(xw.pix);
	stride = pixman_image_get_stride(xw.pix);
	pix = premulpixel(c);
	w = x2 - x;
	h = y2 - y;
	for (i = y; i < y2; i++) {
		int j;
		row = (uint32_t *)(data + (size_t)i * stride) + x;
		for (j = 0; j < w; j++)
			row[j] = pix;
	}
}

void
drawrect(Color *c, int x, int y, int w, int h)
{
	if (w <= 0 || h <= 0)
		return;
	wlfillrect(c, x, y, w, h);
	adddamage(x, y, w, h);
}


/* draw glyph runs, clipped to the given rectangle */
void
drawglyphs(Color *fg, const GlyphFontSpec *specs, int len,
           int cx, int cy, int cw, int ch)
{
	if (paintclip.active) {
		int right = MIN(cx + cw, paintclip.right);
		cx = MAX(cx, paintclip.left);
		cw = right - cx;
	}
	fcftdraw(fg, specs, len, cx, cy, cw, ch);
}


/*
 * Selections / clipboard
 */
static SelectionSnapshot *
selsnapshot_ref(SelectionSnapshot *snapshot)
{
	if (snapshot)
		snapshot->refs++;
	return snapshot;
}

static void
selsnapshot_unref(SelectionSnapshot *snapshot)
{
	if (snapshot && --snapshot->refs == 0) {
		free(snapshot->bytes);
		free(snapshot);
	}
}

/* Take ownership of text. Only the two live selection slots are candidates
 * for sharing; pending transfers never become a historical string cache. */
static SelectionSnapshot *
selsnapshot_take(char *text)
{
	SelectionSnapshot *candidates[] = {
		xsel.primary_snapshot, xsel.clipboard_snapshot
	};
	SelectionSnapshot *snapshot;
	size_t len;

	if (!text)
		return NULL;
	len = strlen(text);
	for (int i = 0; i < LEN(candidates); i++) {
		snapshot = candidates[i];
		if (snapshot && snapshot->len == len &&
		    memcmp(snapshot->bytes, text, len) == 0) {
			free(text);
			return selsnapshot_ref(snapshot);
		}
	}
	snapshot = xmalloc(sizeof(*snapshot));
	snapshot->bytes = text;
	snapshot->len = len;
	snapshot->refs = 1;
	return snapshot;
}

/* Consume one reference and keep the compatible char * view in sync. */
static void
selection_replace(SelectionSnapshot **slot, char **view, SelectionSnapshot *snapshot)
{
	SelectionSnapshot *old = *slot;

	*slot = snapshot;
	*view = snapshot ? snapshot->bytes : NULL;
	selsnapshot_unref(old);
}

static void
sendjob_add(int fd, SelectionSnapshot *snapshot)
{
	int i;

	if (!snapshot) {
		close(fd);
		return;
	}
	for (i = 0; i < NSENDJOBS; i++) {
		if (sendjobs[i].fd < 0 || sendjobs[i].data == NULL) {
			sendjobs[i].fd = fd;
			sendjobs[i].snapshot = selsnapshot_ref(snapshot);
			sendjobs[i].data = snapshot->bytes;
			sendjobs[i].len = snapshot->len;
			sendjobs[i].off = 0;
			fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
			/* try to write straight away */
			sendqueue_flush(fd);
			return;
		}
	}
	/* too many pending transfers */
	close(fd);
}

static void
sendjob_done(SendJob *j)
{
	close(j->fd);
	selsnapshot_unref(j->snapshot);
	j->snapshot = NULL;
	j->fd = -1;
	j->data = NULL;
	j->len = j->off = 0;
}

/*
 * write() to a pipe whose read end was already closed raises SIGPIPE, and the
 * default action for that signal is to kill the process.  Selection data is
 * written to a pipe that the requesting client owns: it may stop reading
 * after the first byte, or close the fd before we have written anything at
 * all (clipboard managers and pickers do exactly that), so a write there must
 * never be able to take the terminal down.
 *
 * SIGPIPE is blocked for the duration of the write and the instance our write
 * raised is reaped again, so the caller just sees EPIPE and can drop the
 * transfer.  When SIGPIPE was already blocked by the caller, its pending
 * signal is left untouched.
 */
static ssize_t
writenopipe(int fd, const void *buf, size_t len)
{
	struct timespec zero = {0, 0};
	sigset_t block, old;
	ssize_t n;
	int err, wasblocked;

	sigemptyset(&block);
	sigaddset(&block, SIGPIPE);
	if (sigprocmask(SIG_BLOCK, &block, &old) < 0)
		return write(fd, buf, len);
	wasblocked = sigismember(&old, SIGPIPE);

	n = write(fd, buf, len);
	err = errno;
	if (n < 0 && err == EPIPE && !wasblocked) {
		/* SIGPIPE raised by write() is thread directed: reap ours */
		while (sigtimedwait(&block, NULL, &zero) < 0 && errno == EINTR)
			;
	}
	sigprocmask(SIG_SETMASK, &old, NULL);
	errno = err;
	return n;
}

/* write as much as possible for the job with the given fd (or all if fd < 0) */
void
sendqueue_flush(int fd)
{
	int i;
	ssize_t n;

	for (i = 0; i < NSENDJOBS; i++) {
		SendJob *j = &sendjobs[i];
		if (j->data == NULL || (fd >= 0 && j->fd != fd))
			continue;
		while (j->off < j->len) {
			n = writenopipe(j->fd, j->data + j->off, j->len - j->off);
			if (n < 0) {
				if (errno == EAGAIN || errno == EINTR)
					break;
				sendjob_done(j);
				break;
			}
			j->off += n;
		}
		if (j->data && j->off >= j->len)
			sendjob_done(j);
	}
}

static void
datasource_target(void *data, struct wl_data_source *source, const char *mime)
{
}

static void
datasource_send(void *data, struct wl_data_source *source, const char *mime, int32_t fd)
{
	sendjob_add(fd, xsel.clipboard_snapshot);
}

static void
datasource_cancelled(void *data, struct wl_data_source *source)
{
	if (xsel.clipsource == source)
		xsel.clipsource = NULL;
	wl_data_source_destroy(source);
}

static void
datasource_dnd_drop_performed(void *data, struct wl_data_source *source)
{
}

static void
datasource_dnd_finished(void *data, struct wl_data_source *source)
{
}

static void
datasource_action(void *data, struct wl_data_source *source, uint32_t action)
{
}

static const struct wl_data_source_listener datasourcelistener = {
	datasource_target,
	datasource_send,
	datasource_cancelled,
	datasource_dnd_drop_performed,
	datasource_dnd_finished,
	datasource_action,
};

static void
primsource_send(void *data, struct zwp_primary_selection_source_v1 *source,
		const char *mime, int32_t fd)
{
	sendjob_add(fd, xsel.primary_snapshot);
}

static void
primsource_cancelled(void *data, struct zwp_primary_selection_source_v1 *source)
{
	if (xsel.primsource == source)
		xsel.primsource = NULL;
	zwp_primary_selection_source_v1_destroy(source);
}

static const struct zwp_primary_selection_source_v1_listener primsourcelistener = {
	primsource_send,
	primsource_cancelled,
};

static void
offerdata_addmime(OfferData *od, const char *mime)
{
	int i;

	for (i = 0; i < LEN(textmimes); i++) {
		if (strcmp(mime, textmimes[i]) == 0) {
			if (!od->mime || i < od->rank) {
				free(od->mime);
				od->mime = xstrdup(mime);
				od->rank = i;
			}
			break;
		}
	}
	for (i = 0; i < LEN(dndmimes); i++) {
		if (strcmp(mime, dndmimes[i]) == 0) {
			if (!od->dndmime || i < od->dndrank) {
				free(od->dndmime);
				od->dndmime = xstrdup(mime);
				od->dndrank = i;
			}
			break;
		}
	}
}

static void
offerdata_free(OfferData *od)
{
	if (!od)
		return;
	free(od->mime);
	free(od->dndmime);
	free(od);
}

static OfferData *
offerdata_new(void)
{
	OfferData *od = xmalloc(sizeof(OfferData));
	od->mime = NULL;
	od->rank = INT_MAX;
	od->dndmime = NULL;
	od->dndrank = INT_MAX;
	od->actions = 0;
	return od;
}

static void
dndoffer_destroy(struct wl_data_offer **offerp)
{
	if (!*offerp)
		return;
	offerdata_free(wl_data_offer_get_user_data(*offerp));
	wl_data_offer_destroy(*offerp);
	*offerp = NULL;
}

static void
dndcancel(void)
{
	if (dndrx.fd >= 0) {
		close(dndrx.fd);
		dndrx.fd = -1;
	}
	dndoffer_destroy(&dndrx.offer);
	free(dndrx.buf);
	dndrx.buf = NULL;
	dndrx.len = 0;
	dndrx.cap = 0;
	dndrx.isuri = 0;
	dndrx.truncated = 0;
}

static int
dndhex(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static void
dndbuf_push(char **out, size_t *len, size_t *cap, char c)
{
	if (*len + 1 >= *cap) {
		size_t ncap = *cap ? *cap * 2 : 256;
		*out = xrealloc(*out, ncap);
		*cap = ncap;
	}
	(*out)[(*len)++] = c;
}

static void
dndbuf_append(char **out, size_t *len, size_t *cap, const char *s, size_t n)
{
	if (*len + n + 1 > *cap) {
		size_t ncap = *cap ? *cap : 256;
		while (ncap < *len + n + 1)
			ncap *= 2;
		*out = xrealloc(*out, ncap);
		*cap = ncap;
	}
	if (n) {
		memcpy(*out + *len, s, n);
		*len += n;
	}
}

static int
dnd_is_safe_unquoted(const char *s, size_t len)
{
	size_t i;
	if (!len)
		return 0;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!((c >= 'A' && c <= 'Z') ||
		      (c >= 'a' && c <= 'z') ||
		      (c >= '0' && c <= '9') ||
		      strchr("._/@+:,=-", c) != NULL))
			return 0;
	}
	return 1;
}

static void
dnd_emit_quoted(char **out, size_t *len, size_t *cap, const char *s, size_t n)
{
	size_t i;
	if (dnd_is_safe_unquoted(s, n)) {
		dndbuf_append(out, len, cap, s, n);
		return;
	}
	dndbuf_push(out, len, cap, '\'');
	for (i = 0; i < n; i++) {
		if (s[i] == '\'')
			dndbuf_append(out, len, cap, "'\\''", 4);
		else
			dndbuf_push(out, len, cap, s[i]);
	}
	dndbuf_push(out, len, cap, '\'');
}

static char *
dnd_format_uri_list(const char *data, size_t dlen, size_t *outlen)
{
	char *out = NULL, *item = NULL;
	size_t len = 0, cap = 0, icap = 0;
	size_t pos = 0;
	int first = 1;
	char thishost[_POSIX_HOST_NAME_MAX];

	if (gethostname(thishost, sizeof(thishost)) < 0)
		thishost[0] = '\0';
	thishost[sizeof(thishost) - 1] = '\0';

	while (pos < dlen) {
		size_t start, end, ilen = 0;
		const char *line;
		size_t llen;

		while (pos < dlen && (data[pos] == '\r' || data[pos] == '\n'))
			pos++;
		if (pos >= dlen)
			break;
		start = pos;
		while (pos < dlen && data[pos] != '\r' && data[pos] != '\n')
			pos++;
		end = pos;
		line = data + start;
		llen = end - start;
		if (!llen || line[0] == '#')
			continue;

		if (llen >= 7 && strncmp(line, "file://", 7) == 0) {
			const char *host = line + 7;
			const char *slash = memchr(host, '/', llen - 7);
			if (slash) {
				size_t hostlen = (size_t)(slash - host);
				int local = (hostlen == 0) ||
					(hostlen == 9 && strncasecmp(host, "localhost", 9) == 0) ||
					(thishost[0] != '\0' && hostlen == strlen(thishost) &&
					 strncasecmp(host, thishost, hostlen) == 0);
				if (local) {
					size_t p = (size_t)(slash - line);
					while (p < llen) {
						int h1, h2;
						if (line[p] == '%' && p + 2 < llen &&
						    (h1 = dndhex(line[p + 1])) >= 0 &&
						    (h2 = dndhex(line[p + 2])) >= 0) {
							char ch = (char)((h1 << 4) | h2);
							if (ch != '\0')
								dndbuf_push(&item, &ilen, &icap, ch);
							p += 3;
						} else {
							if (line[p] != '\0')
								dndbuf_push(&item, &ilen, &icap, line[p]);
							p++;
						}
					}
				} else {
					dndbuf_append(&item, &ilen, &icap, line, llen);
				}
			} else {
				dndbuf_append(&item, &ilen, &icap, line, llen);
			}
		} else {
			dndbuf_append(&item, &ilen, &icap, line, llen);
		}

		if (ilen > 0) {
			if (!first)
				dndbuf_push(&out, &len, &cap, ' ');
			dnd_emit_quoted(&out, &len, &cap, item, ilen);
			first = 0;
		}
	}

	free(item);
	if (out)
		out[len] = '\0';
	*outlen = len;
	return out;
}

static void
dnd_commit_payload(char *out, size_t outlen)
{
	if (!out || !outlen)
		return;
#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (IS_SET(MODE_KBDSELECT) && kbds_issearchmode()) {
		kbds_pasteintosearch(out, outlen, 0);
		return;
	}
#endif // KEYBOARDSELECT_PATCH
	if (IS_SET(MODE_BRCKTPASTE))
		ttywrite("\033[200~", 6, 0);
	ttywrite(out, outlen, 1);
	if (IS_SET(MODE_BRCKTPASTE))
		ttywrite("\033[201~", 6, 0);
}

static void
dndfinish(void)
{
	struct wl_data_offer *offer = dndrx.offer;
	char *buf = dndrx.buf;
	size_t len = dndrx.len;
	int isuri = dndrx.isuri;
	int truncated = dndrx.truncated;

	close(dndrx.fd);
	dndrx.fd = -1;
	dndrx.offer = NULL;
	dndrx.buf = NULL;
	dndrx.len = 0;
	dndrx.cap = 0;
	dndrx.isuri = 0;
	dndrx.truncated = 0;

	if (offer) {
		if (datadevmgrversion >= 3)
			wl_data_offer_finish(offer);
		dndoffer_destroy(&offer);
	}

	if (!truncated && buf && len > 0) {
		if (isuri) {
			size_t outlen = 0;
			char *out = dnd_format_uri_list(buf, len, &outlen);
			dnd_commit_payload(out, outlen);
			free(out);
		} else {
			char *repl = buf;
			char *last = buf + len;
			while ((repl = memchr(repl, '\n', last - repl)))
				*repl++ = '\r';
			dnd_commit_payload(buf, len);
		}
	}
	free(buf);
}

static void
dndread(void)
{
	char tmp[BUFSIZ];
	ssize_t n;

	if (dndrx.fd < 0)
		return;
	n = read(dndrx.fd, tmp, sizeof(tmp));
	if (n < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return;
		dndcancel();
		return;
	}
	if (n == 0) {
		dndfinish();
		return;
	}
	if (dndrx.truncated)
		return;
	if ((size_t)n > DND_MAX_BYTES - dndrx.len) {
		dndrx.truncated = 1;
		return;
	}
	if (dndrx.len + (size_t)n + 1 > dndrx.cap) {
		size_t ncap = dndrx.cap ? dndrx.cap : 4096;
		while (ncap < dndrx.len + (size_t)n + 1)
			ncap *= 2;
		if (ncap > DND_MAX_BYTES + 1)
			ncap = DND_MAX_BYTES + 1;
		dndrx.buf = xrealloc(dndrx.buf, ncap);
		dndrx.cap = ncap;
	}
	memcpy(dndrx.buf + dndrx.len, tmp, (size_t)n);
	dndrx.len += (size_t)n;
	dndrx.buf[dndrx.len] = '\0';
}

static void
dataoffer_offer(void *data, struct wl_data_offer *offer, const char *mime)
{
	offerdata_addmime(data, mime);
}

static void
dataoffer_source_actions(void *data, struct wl_data_offer *offer, uint32_t actions)
{
	OfferData *od = data;
	if (od)
		od->actions = actions;
}

static void
dataoffer_action(void *data, struct wl_data_offer *offer, uint32_t action)
{
}

static const struct wl_data_offer_listener dataofferlistener = {
	dataoffer_offer,
	dataoffer_source_actions,
	dataoffer_action,
};

static void
datadevice_data_offer(void *data, struct wl_data_device *dev, struct wl_data_offer *offer)
{
	wl_data_offer_add_listener(offer, &dataofferlistener, offerdata_new());
}

static void
datadevice_enter(void *data, struct wl_data_device *dev, uint32_t serial,
		struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
		struct wl_data_offer *offer)
{
	OfferData *od;

	dndoffer_destroy(&dnd.offer);
	dnd.accepted = 0;
	dnd.isuri = 0;
	dnd.serial = 0;
	if (!offer)
		return;
	od = wl_data_offer_get_user_data(offer);
	if (od && od->dndmime) {
		if (datadevmgrversion >= 3)
			wl_data_offer_set_actions(offer,
				WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
				WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
		wl_data_offer_accept(offer, serial, od->dndmime);
		dnd.offer = offer;
		dnd.accepted = 1;
		dnd.isuri = (strcmp(od->dndmime, "text/uri-list") == 0);
		dnd.serial = serial;
	} else {
		wl_data_offer_accept(offer, serial, NULL);
		dnd.offer = offer;
		dnd.accepted = 0;
	}
}

static void
datadevice_leave(void *data, struct wl_data_device *dev)
{
	dndoffer_destroy(&dnd.offer);
	dnd.accepted = 0;
	dnd.isuri = 0;
	dnd.serial = 0;
}

static void
datadevice_motion(void *data, struct wl_data_device *dev, uint32_t time,
		wl_fixed_t x, wl_fixed_t y)
{
}

static void
datadevice_drop(void *data, struct wl_data_device *dev)
{
	struct wl_data_offer *offer = dnd.offer;
	int accepted = dnd.accepted;
	int isuri = dnd.isuri;
	OfferData *od;
	int fds[2];

	dnd.offer = NULL;
	dnd.accepted = 0;
	dnd.isuri = 0;
	dnd.serial = 0;

	if (!offer || !accepted) {
		dndoffer_destroy(&offer);
		return;
	}
	od = wl_data_offer_get_user_data(offer);
	if (!od || !od->dndmime) {
		dndoffer_destroy(&offer);
		return;
	}
	dndcancel();
	if (pipe2(fds, O_CLOEXEC) < 0) {
		dndoffer_destroy(&offer);
		return;
	}
	wl_data_offer_receive(offer, od->dndmime, fds[1]);
	close(fds[1]);
	if (xw.dpy)
		wl_display_flush(xw.dpy);
	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
	dndrx.fd = fds[0];
	dndrx.offer = offer;
	dndrx.isuri = isuri;
}

static void
datadevice_selection(void *data, struct wl_data_device *dev, struct wl_data_offer *offer)
{
	if (xsel.clipoffer) {
		offerdata_free(wl_data_offer_get_user_data(xsel.clipoffer));
		wl_data_offer_destroy(xsel.clipoffer);
	}
	xsel.clipoffer = offer;
}

static const struct wl_data_device_listener datadevicelistener = {
	datadevice_data_offer,
	datadevice_enter,
	datadevice_leave,
	datadevice_motion,
	datadevice_drop,
	datadevice_selection,
};

static void
primoffer_offer(void *data, struct zwp_primary_selection_offer_v1 *offer, const char *mime)
{
	offerdata_addmime(data, mime);
}

static const struct zwp_primary_selection_offer_v1_listener primofferlistener = {
	primoffer_offer,
};

static void
primdevice_data_offer(void *data, struct zwp_primary_selection_device_v1 *dev,
		struct zwp_primary_selection_offer_v1 *offer)
{
	zwp_primary_selection_offer_v1_add_listener(offer, &primofferlistener, offerdata_new());
}

static void
primdevice_selection(void *data, struct zwp_primary_selection_device_v1 *dev,
		struct zwp_primary_selection_offer_v1 *offer)
{
	if (xsel.primoffer) {
		offerdata_free(zwp_primary_selection_offer_v1_get_user_data(xsel.primoffer));
		zwp_primary_selection_offer_v1_destroy(xsel.primoffer);
	}
	xsel.primoffer = offer;
}

static const struct zwp_primary_selection_device_v1_listener primdevicelistener = {
	primdevice_data_offer,
	primdevice_selection,
};

/* start receiving the clipboard (which == 0) or primary (which == 1) selection */
void
pastestart(int which)
{
	int fds[2];
	OfferData *od;

	if (paste.fd >= 0)
		return; /* a paste is already in progress */

	if (which == 0) {
		if (!xw.datadev || !xsel.clipoffer)
			return;
		od = wl_data_offer_get_user_data(xsel.clipoffer);
	} else {
		if (!xw.primseldev || !xsel.primoffer)
			return;
		od = zwp_primary_selection_offer_v1_get_user_data(xsel.primoffer);
	}
	if (!od || !od->mime)
		return;

	if (pipe2(fds, O_CLOEXEC) < 0)
		return;

	if (which == 0)
		wl_data_offer_receive(xsel.clipoffer, od->mime, fds[1]);
	else
		zwp_primary_selection_offer_v1_receive(xsel.primoffer, od->mime, fds[1]);
	close(fds[1]);
	wl_display_flush(xw.dpy);

	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
	paste.fd = fds[0];
	paste.first = 1;
	paste.append = 0;
}

/* called from the main loop when the paste pipe is readable */
void
pasteread(void)
{
	static char buf[BUFSIZ];
	char *repl, *last;
	ssize_t n;

	n = read(paste.fd, buf, sizeof(buf));
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n <= 0) {
		/* end of transfer */
		#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
		if (!(IS_SET(MODE_KBDSELECT) && kbds_issearchmode()))
		#endif // KEYBOARDSELECT_PATCH
		if (IS_SET(MODE_BRCKTPASTE) && !paste.first)
			ttywrite("\033[201~", 6, 0);
		close(paste.fd);
		paste.fd = -1;
		return;
	}

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (IS_SET(MODE_KBDSELECT) && kbds_issearchmode()) {
		kbds_pasteintosearch(buf, n, paste.append++);
		paste.first = 0;
		return;
	}
	#endif // KEYBOARDSELECT_PATCH

	/*
	 * As seen in getsel:
	 * Line endings are inconsistent in the terminal and GUI world
	 * copy and pasting. When receiving some selection data,
	 * replace all '\n' with '\r'.
	 * FIXME: Fix the computer world.
	 */
	repl = buf;
	last = buf + n;
	while ((repl = memchr(repl, '\n', last - repl))) {
		*repl++ = '\r';
	}

	if (IS_SET(MODE_BRCKTPASTE) && paste.first)
		ttywrite("\033[200~", 6, 0);
	ttywrite(buf, n, 1);
	paste.first = 0;
}

void
clipcopy(const Arg *dummy)
{
	selection_replace(&xsel.clipboard_snapshot, &xsel.clipboard,
	                  selsnapshot_ref(xsel.primary_snapshot));

	if (xsel.clipboard != NULL) {
		if (!xw.datadevmgr || !xw.datadev)
			return;
		if (xsel.clipsource)
			wl_data_source_destroy(xsel.clipsource);
		xsel.clipsource = wl_data_device_manager_create_data_source(xw.datadevmgr);
		wl_data_source_add_listener(xsel.clipsource, &datasourcelistener, NULL);
		for (int i = 0; i < LEN(textmimes); i++)
			wl_data_source_offer(xsel.clipsource, textmimes[i]);
		wl_data_device_set_selection(xw.datadev, xsel.clipsource, xw.serial);
	}
}

void
clippaste(const Arg *dummy)
{
	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (IS_SET(MODE_KBDSELECT) && !kbds_issearchmode())
		return;
	#endif // KEYBOARDSELECT_PATCH

	pastestart(0);
}

void
numlock(const Arg *dummy)
{
	win.mode ^= MODE_NUMLOCK;
}

void
selpaste(const Arg *dummy)
{
	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (IS_SET(MODE_KBDSELECT) && !kbds_issearchmode())
		return;
	#endif // KEYBOARDSELECT_PATCH

	pastestart(1);
}

void
ttysend(const Arg *arg)
{
	ttywrite(arg->s, strlen(arg->s), 1);
}

void
zoom(const Arg *arg)
{
	Arg larg;

	larg.f = usedfontsize + arg->f;
	#if KITTY_GRAPHICS_PATCH
	if (larg.f >= 1.0)
		zoomabs(&larg);
	#else
	zoomabs(&larg);
	#endif // KITTY_GRAPHICS_PATCH
}

void
zoomabs(const Arg *arg)
{
	xunloadfonts();
	xloadfonts(usedfont, arg->f);

	#if KITTY_GRAPHICS_PATCH
	kgr_invalidate_caches();
	#endif // KITTY_GRAPHICS_PATCH

	cresize(0, 0);
	redraw();
	xhints();
}

void
zoomreset(const Arg *arg)
{
	Arg larg;

	if (defaultfontsize > 0) {
		larg.f = defaultfontsize;
		zoomabs(&larg);
	}
}

int
evcol(MouseEvent *e)
{
	#if ANYSIZE_PATCH
	int x = e->x - win.hborderpx;
	#else
	int x = e->x - borderpx;
	#endif // ANYSIZE_PATCH
	LIMIT(x, 0, win.tw - 1);
	return x / win.cw;
}

int
evrow(MouseEvent *e)
{
	#if ANYSIZE_PATCH
	int y = e->y - win.vborderpx;
	#else
	int y = e->y - borderpx;
	#endif // ANYSIZE_PATCH
	LIMIT(y, 0, win.th - 1);
	return y / win.ch;
}

uint
buttonmask(uint button)
{
	return button == Button1 ? Button1Mask
		: button == Button2 ? Button2Mask
		: button == Button3 ? Button3Mask
		: button == Button4 ? Button4Mask
		: button == Button5 ? Button5Mask
		: 0;
}

int
mouseaction(MouseEvent *e, uint release)
{
	MouseShortcut *ms;
	int screen = tisaltscr() ? S_ALT : S_PRI;

	/* ignore Button<N>mask for Button<N> - it's set on release */
	uint state = e->state & ~buttonmask(e->button);

	for (ms = mshortcuts; ms < mshortcuts + LEN(mshortcuts); ms++) {
		if (ms->release == release &&
				ms->button == e->button &&
				(!ms->screen || (ms->screen == screen)) &&
				(match(ms->mod, state) ||  /* exact or forced */
				 match(ms->mod, state & ~forcemousemod))) {
			ms->func(&(ms->arg));
			return 1;
		}
	}

	return 0;
}

void
mousesel(MouseEvent *e, int done)
{
	int type, seltype = SEL_REGULAR;
	uint state = e->state & ~(Button1Mask | forcemousemod);

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (kbds_isselectmode())
		return;
	#endif // KEYBOARDSELECT_PATCH

	for (type = 1; type < LEN(selmasks); ++type) {
		if (match(selmasks[type], state)) {
			seltype = type;
			break;
		}
	}
	selextend(evcol(e), evrow(e), seltype, done);
	if (done)
		setsel(getsel(), e->time);
}

void
mousereport(MouseEvent *e)
{
	int len, btn, code;
	int x = evcol(e), y = evrow(e);
	int state = e->state;
	char buf[40];
	static int ox, oy;

	if (e->type == MouseMotion) {
		if (x == ox && y == oy)
			return;
		if (!IS_SET(MODE_MOUSEMOTION) && !IS_SET(MODE_MOUSEMANY))
			return;
		/* MODE_MOUSEMOTION: no reporting if no button is pressed */
		if (IS_SET(MODE_MOUSEMOTION) && buttons == 0)
			return;

		/* Set btn to lowest-numbered pressed button, or 12 if no
		 * buttons are pressed. */
		for (btn = 1; btn <= 11 && !(buttons & (1<<(btn-1))); btn++)
			;
		code = 32;
	} else {
		btn = e->button;
		/* Only buttons 1 through 11 can be encoded */
		if (btn < 1 || btn > 11)
			return;
		if (e->type == MouseRelease) {
			/* MODE_MOUSEX10: no button release reporting */
			if (IS_SET(MODE_MOUSEX10))
				return;
			/* Don't send release events for the scroll wheel */
			if (btn >= 4 && btn <= 7)
				return;
		}
		code = 0;
	}

	ox = x;
	oy = y;

	/* Encode btn into code. If no button is pressed for a motion event in
	 * MODE_MOUSEMANY, then encode it as a release. */
	if ((!IS_SET(MODE_MOUSESGR) && e->type == MouseRelease) || btn == 12)
		code += 3;
	else if (btn >= 8)
		code += 128 + btn - 8;
	else if (btn >= 4)
		code += 64 + btn - 4;
	else
		code += btn - 1;

	if (!IS_SET(MODE_MOUSEX10)) {
		code += ((state & ShiftMask  ) ?  4 : 0)
		      + ((state & Mod1Mask   ) ?  8 : 0) /* meta key: alt */
		      + ((state & ControlMask) ? 16 : 0);
	}

	if (IS_SET(MODE_MOUSESGR)) {
		len = snprintf(buf, sizeof(buf), "\033[<%d;%d;%d%c",
				code, x+1, y+1,
				e->type == MouseRelease ? 'm' : 'M');
	} else if (x < 223 && y < 223) {
		len = snprintf(buf, sizeof(buf), "\033[M%c%c%c",
				32+code, 32+x+1, 32+y+1);
	} else {
		return;
	}

	ttywrite(buf, len, 0);
}

void
bpress(MouseEvent *e)
{
	int btn = e->button;
	struct timespec now;
	int snap;

	if (1 <= btn && btn <= 11)
		buttons |= 1 << (btn-1);

	if (IS_SET(MODE_MOUSE) && !(e->state & forcemousemod)) {
		mousereport(e);
		return;
	}

	if (mouseaction(e, 0))
		return;

	if (btn == Button1) {
		/*
		 * If the user clicks below predefined timeouts specific
		 * snapping behaviour is exposed.
		 */
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (TIMEDIFF(now, xsel.tclick2) <= tripleclicktimeout) {
			snap = SNAP_LINE;
		} else if (TIMEDIFF(now, xsel.tclick1) <= doubleclicktimeout) {
			snap = SNAP_WORD;
		} else {
			snap = 0;
		}
		xsel.tclick2 = xsel.tclick1;
		xsel.tclick1 = now;

		#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
		if (kbds_isselectmode())
			return;
		#endif // KEYBOARDSELECT_PATCH

		selstart(evcol(e), evrow(e), snap);

		#if OPENURLONCLICK_PATCH
		clearurl();
		url_click = 1;
		#endif // OPENURLONCLICK_PATCH
	}
}

void
xclipcopy(void)
{
	clipcopy(NULL);
}

void
setsel(char *str, uint32_t t)
{
	if (!str)
		return;

	selection_replace(&xsel.primary_snapshot, &xsel.primary,
	                  selsnapshot_take(str));

	if (xw.primselmgr && xw.primseldev) {
		if (xsel.primsource)
			zwp_primary_selection_source_v1_destroy(xsel.primsource);
		xsel.primsource = zwp_primary_selection_device_manager_v1_create_source(xw.primselmgr);
		zwp_primary_selection_source_v1_add_listener(xsel.primsource, &primsourcelistener, NULL);
		for (int i = 0; i < LEN(textmimes); i++)
			zwp_primary_selection_source_v1_offer(xsel.primsource, textmimes[i]);
		zwp_primary_selection_device_v1_set_selection(xw.primseldev, xsel.primsource, xw.serial);
	}

	#if CLIPBOARD_PATCH
	clipcopy(NULL);
	#endif // CLIPBOARD_PATCH
}

void
xsetsel(char *str)
{
	setsel(str, xw.serial);
}

void
brelease(MouseEvent *e)
{
	int btn = e->button;

	if (1 <= btn && btn <= 11)
		buttons &= ~(1 << (btn-1));

	if (IS_SET(MODE_MOUSE) && !(e->state & forcemousemod)) {
		mousereport(e);
		return;
	}

	if (mouseaction(e, 1))
		return;

	if (btn == Button1) {
		mousesel(e, 1);
		#if OPENURLONCLICK_PATCH
		if (url_click && e->state & url_opener_modkey)
			openUrlOnClick(evcol(e), evrow(e), url_opener);
		#endif // OPENURLONCLICK_PATCH
	}

	#if RIGHTCLICKTOPLUMB_PATCH
	else if (btn == Button3)
		plumb(xsel.primary);
	#endif // RIGHTCLICKTOPLUMB_PATCH
}

void
bmotion(MouseEvent *e)
{
	#if HIDECURSOR_PATCH
	if (!xw.pointerisvisible) {
		wlsetpointer(POINTER_TEXT);
		xw.pointerisvisible = 1;
		if (!IS_SET(MODE_MOUSEMANY))
			xsetpointermotion(0);
	}
	#endif // HIDECURSOR_PATCH
	#if OPENURLONCLICK_PATCH
	if (!IS_SET(MODE_MOUSE)) {
		if (!(e->state & Button1Mask) && detecturl(evcol(e), evrow(e), 1))
			wlsetpointer(POINTER_LINK);
		else
			wlsetpointer(POINTER_TEXT);
	}
	url_click = 0;
	#endif // OPENURLONCLICK_PATCH

	if (IS_SET(MODE_MOUSE) && !(e->state & forcemousemod)) {
		mousereport(e);
		return;
	}

	mousesel(e, 0);
}

/* Return allocator holes after a resize burst, instead of walking the heap
 * for every configure. Keep a bound during a long continuous drag as well. */
#define RESIZE_TRIM_IDLE 500.0
#define RESIZE_TRIM_MAX 2000.0
static struct {
	struct timespec first, last;
	int pending;
} resizetrim;

static double
trimresize(const struct timespec *now)
{
	double left;

	if (!resizetrim.pending || curbuf)
		return -1;
	left = MIN(RESIZE_TRIM_IDLE - TIMEDIFF((*now), resizetrim.last),
	           RESIZE_TRIM_MAX - TIMEDIFF((*now), resizetrim.first));
	if (left > 0)
		return left;
	resizetrim.pending = 0;
	/* Reflow's temporary rows and replaced grids are no longer referenced. */
	malloc_trim(0);
	return -1;
}

void
cresize(int width, int height)
{
	int col, row, changed;

	if (width != 0)
		win.w = width;
	if (height != 0)
		win.h = height;

	col = (win.w - 2 * borderpx) / win.cw;
	row = (win.h - 2 * borderpx) / win.ch;
	col = MAX(2, col);
	row = MAX(1, row);

	#if ANYSIZE_PATCH
	win.hborderpx = (win.w - col * win.cw) / 2;
	win.vborderpx = (win.h - row * win.ch) / 2;
	#endif // ANYSIZE_PATCH

	changed = col != term.col || row != term.row;
	tresize(col, row);
	xresize(col, row);
	if (ttystarted)
		ttyresize(win.tw, win.th);
	if (changed) {
		clock_gettime(CLOCK_MONOTONIC, &resizetrim.last);
		if (!resizetrim.pending)
			resizetrim.first = resizetrim.last;
		resizetrim.pending = 1;
	}
}

void
xresize(int col, int row)
{
	if (painted.valid)
		memset(painted.valid, 0, (size_t)painted.rows);
	win.tw = col * win.cw;
	win.th = row * win.ch;
	#if CURSOR_TRAIL_PATCH
	trailreset();
	#endif

	/*
	 * Buffers of the old size are recreated (fully damaged, filled with
	 * the background) by getbuffer() on the next frame; every line is
	 * redrawn because tresize() marked the whole terminal dirty.
	 */
	tfulldirt();

	/* resize to new width */
	#if LIGATURES_PATCH
	xw.specbuf = xrealloc(xw.specbuf, col * sizeof(GlyphFontSpec) * 4);
	xw.specseq = xrealloc(xw.specseq, col * sizeof(GlyphFontSeq));
	#else
	xw.specbuf = xrealloc(xw.specbuf, col * sizeof(GlyphFontSpec));
	#endif // LIGATURES_PATCH
}

ushort
sixd_to_16bit(int x)
{
	return x == 0 ? 0 : 0x3737 + 0x2828 * x;
}

/*
 * Colour name parsing (subset of XParseColor / X11 rgb.txt)
 */
static const struct {
	const char *name;
	unsigned char r, g, b;
} colornames[] = {
	{ "black",       0,   0,   0 },
	{ "white",     255, 255, 255 },
	{ "red",       255,   0,   0 },
	{ "red1",      255,   0,   0 },
	{ "red2",      238,   0,   0 },
	{ "red3",      205,   0,   0 },
	{ "red4",      139,   0,   0 },
	{ "green",       0, 255,   0 },
	{ "green1",      0, 255,   0 },
	{ "green2",      0, 238,   0 },
	{ "green3",      0, 205,   0 },
	{ "green4",      0, 139,   0 },
	{ "blue",        0,   0, 255 },
	{ "blue1",       0,   0, 255 },
	{ "blue2",       0,   0, 238 },
	{ "blue3",       0,   0, 205 },
	{ "blue4",       0,   0, 139 },
	{ "yellow",    255, 255,   0 },
	{ "yellow1",   255, 255,   0 },
	{ "yellow2",   238, 238,   0 },
	{ "yellow3",   205, 205,   0 },
	{ "yellow4",   139, 139,   0 },
	{ "magenta",   255,   0, 255 },
	{ "magenta1",  255,   0, 255 },
	{ "magenta2",  238,   0, 238 },
	{ "magenta3",  205,   0, 205 },
	{ "magenta4",  139,   0, 139 },
	{ "cyan",        0, 255, 255 },
	{ "cyan1",       0, 255, 255 },
	{ "cyan2",       0, 238, 238 },
	{ "cyan3",       0, 205, 205 },
	{ "cyan4",       0, 139, 139 },
	{ "gray",      190, 190, 190 },
	{ "grey",      190, 190, 190 },
	{ "orange",    255, 165,   0 },
	{ "purple",    160,  32, 240 },
	{ "brown",     165,  42,  42 },
	{ "pink",      255, 192, 203 },
	{ "navy",        0,   0, 128 },
	{ "maroon",    176,  48,  96 },
	{ "olive",     128, 128,   0 },
	{ "teal",        0, 128, 128 },
	{ "silver",    192, 192, 192 },
	{ "gold",      255, 215,   0 },
	{ "lightgray", 211, 211, 211 },
	{ "lightgrey", 211, 211, 211 },
	{ "darkgray",  169, 169, 169 },
	{ "darkgrey",  169, 169, 169 },
	{ "lightblue", 173, 216, 230 },
	{ "darkblue",    0,   0, 139 },
	{ "darkgreen",   0, 100,   0 },
	{ "darkred",   139,   0,   0 },
};

static int
hexval(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* parse n hex digits into a 16 bit channel (left aligned like X11) */
static int
hexchannel(const char *s, int n, unsigned short *out)
{
	unsigned int v = 0;
	int i, d;

	if (n < 1 || n > 4)
		return 0;
	for (i = 0; i < n; i++) {
		if ((d = hexval(s[i])) < 0)
			return 0;
		v = v << 4 | d;
	}
	*out = v << (16 - 4 * n);
	return 1;
}

static int
parsecolor(const char *name, RenderColor *c)
{
	char buf[64], *p, *q;
	size_t len, i, n;
	int pct;

	c->alpha = 0xffff;

	/* strip spaces, lower case */
	for (p = buf, q = (char *)name; *q && p < buf + sizeof(buf) - 1; q++) {
		if (*q == ' ' || *q == '\t')
			continue;
		*p++ = (*q >= 'A' && *q <= 'Z') ? *q + 32 : *q;
	}
	*p = '\0';
	len = strlen(buf);

	if (buf[0] == '#') {
		n = (len - 1) / 3;
		if (n < 1 || n > 4 || (len - 1) % 3 != 0)
			return 0;
		return hexchannel(buf + 1, n, &c->red) &&
		       hexchannel(buf + 1 + n, n, &c->green) &&
		       hexchannel(buf + 1 + 2 * n, n, &c->blue);
	}
	if (strncmp(buf, "rgb:", 4) == 0) {
		unsigned short *ch[3] = { &c->red, &c->green, &c->blue };
		p = buf + 4;
		for (i = 0; i < 3; i++) {
			q = strchr(p, '/');
			n = q ? (size_t)(q - p) : strlen(p);
			if ((i < 2 && !q) || (i == 2 && q))
				return 0;
			if (!hexchannel(p, n, ch[i]))
				return 0;
			p = q + 1;
		}
		return 1;
	}
	if ((strncmp(buf, "gray", 4) == 0 || strncmp(buf, "grey", 4) == 0) &&
	    buf[4] >= '0' && buf[4] <= '9') {
		pct = atoi(buf + 4);
		if (pct < 0 || pct > 100)
			return 0;
		c->red = c->green = c->blue = (int)(pct * 255 / 100.0 + 0.5) * 0x101;
		return 1;
	}
	for (i = 0; i < LEN(colornames); i++) {
		if (strcmp(buf, colornames[i].name) == 0) {
			c->red = colornames[i].r * 0x101;
			c->green = colornames[i].g * 0x101;
			c->blue = colornames[i].b * 0x101;
			return 1;
		}
	}
	return 0;
}

static void
setpixel(Color *c)
{
	c->pixel = (unsigned long)(c->color.alpha >> 8) << 24 |
	           (c->color.red >> 8) << 16 |
	           (c->color.green >> 8) << 8 |
	           (c->color.blue >> 8);
}

int
xloadcolor(int i, const char *name, Color *ncolor)
{
	RenderColor color = { .alpha = 0xffff };

	if (!name) {
		if (BETWEEN(i, 16, 255)) { /* 256 color */
			if (i < 6*6*6+16) { /* same colors as xterm */
				color.red   = sixd_to_16bit( ((i-16)/36)%6 );
				color.green = sixd_to_16bit( ((i-16)/6) %6 );
				color.blue  = sixd_to_16bit( ((i-16)/1) %6 );
			} else { /* greyscale */
				color.red = 0x0808 + 0x0a0a * (i - (6*6*6+16));
				color.green = color.blue = color.red;
			}
			ncolor->color = color;
			setpixel(ncolor);
			return 1;
		} else
			name = colorname[i];
	}

	if (!name || !parsecolor(name, &color))
		return 0;
	ncolor->color = color;
	setpixel(ncolor);
	return 1;
}

#if ALPHA_PATCH
static void
applyalpha(Color *c, float a)
{
	if (!isfinite(a) || a < 0.0f)
		a = 0.0f;
	else if (a > 1.0f)
		a = 1.0f;
	c->color.alpha = (unsigned short)(0xffff * a);
	setpixel(c);
}

static float
effectivealpha(void)
{
	if (opt_alpha)
		alpha = strtof(opt_alpha, NULL);
	/* Fullscreen overrides rendering, never the user's configured opacity. */
	if (isfullscreen)
		return 1.0f;
	#if ALPHA_FOCUS_HIGHLIGHT_PATCH
	return focused ? alpha : alphaUnfocused;
	#else
	return alpha;
	#endif // ALPHA_FOCUS_HIGHLIGHT_PATCH
}

void
xloadalpha(void)
{
	float a = effectivealpha();

	forcedraw = 1; /* the cursor is painted with these colours */
	applyalpha(&dc.col[defaultbg], a);
	#if SELECTION_COLORS_PATCH && SELECTIONBG_ALPHA_PATCH
	applyalpha(&dc.col[selectionbg], a);
	#endif // SELECTION_COLORS_PATCH && SELECTIONBG_ALPHA_PATCH
}
#endif // ALPHA_PATCH

#if ALPHA_PATCH && ALPHA_FOCUS_HIGHLIGHT_PATCH
void
xloadcols(void)
{
	static int loaded;

	if (!loaded) {
		dc.collen = 1 + (defaultbg = MAX(LEN(colorname), 256));
		dc.col = xmalloc((dc.collen) * sizeof(Color));
	}

	for (int i = 0; i+1 < dc.collen; ++i)
		if (!xloadcolor(i, NULL, &dc.col[i])) {
			if (colorname[i])
				die("could not allocate color '%s'\n", colorname[i]);
			else
				die("could not allocate color %d\n", i);
		}
	if (dc.collen) // cannot die, as the color is already loaded.
		xloadcolor(focused ? bg : bgUnfocused, NULL, &dc.col[defaultbg]);

	xloadalpha();
	forcedraw = 1;
	loaded = 1;
	#if KITTY_GRAPHICS_PATCH
	kgr_palette_changed();
	#endif // KITTY_GRAPHICS_PATCH
}
#else
void
xloadcols(void)
{
	int i;
	static int loaded;

	if (!loaded) {
		dc.collen = MAX(LEN(colorname), 256);
		dc.col = xmalloc(dc.collen * sizeof(Color));
	}

	for (i = 0; i < dc.collen; i++)
		if (!xloadcolor(i, NULL, &dc.col[i])) {
			if (colorname[i])
				die("could not allocate color '%s'\n", colorname[i]);
			else
				die("could not allocate color %d\n", i);
		}
	#if ALPHA_PATCH
	xloadalpha();
	#endif // ALPHA_PATCH
	forcedraw = 1;
	loaded = 1;
	#if KITTY_GRAPHICS_PATCH
	kgr_palette_changed();
	#endif // KITTY_GRAPHICS_PATCH
}
#endif // ALPHA_FOCUS_HIGHLIGHT_PATCH

int
xgetcolor(int x, unsigned char *r, unsigned char *g, unsigned char *b)
{
	if (!BETWEEN(x, 0, dc.collen - 1))
		return 1;

	*r = dc.col[x].color.red >> 8;
	*g = dc.col[x].color.green >> 8;
	*b = dc.col[x].color.blue >> 8;

	return 0;
}

#if KITTY_GRAPHICS_PATCH
void
xkgr_palette_color(uint8_t idx, unsigned char *r, unsigned char *g, unsigned char *b)
{
	int rc;
	if (idx <= 247) {
		rc = xgetcolor(idx, r, g, b);
	} else {
		switch (idx) {
		case 248:
			rc = xgetcolor((int)defaultbg, r, g, b);
			break;
		case 249:
			rc = xgetcolor((int)defaultfg, r, g, b);
			break;
		case 250:
			#if SELECTION_COLORS_PATCH
			rc = xgetcolor((int)selectionbg, r, g, b);
			#else
			rc = xgetcolor((int)defaultfg, r, g, b);
			#endif
			break;
		case 251:
			#if SELECTION_COLORS_PATCH
			rc = xgetcolor((int)selectionfg, r, g, b);
			#else
			rc = xgetcolor((int)defaultbg, r, g, b);
			#endif
			break;
		case 252:
			rc = xgetcolor((int)defaultcs, r, g, b);
			break;
		case 253:
			rc = xgetcolor((int)defaultrcs, r, g, b);
			break;
		case 254:
		case 255:
		default:
			rc = xgetcolor((int)defaultfg, r, g, b);
			break;
		}
	}
	if (rc)
		*r = *g = *b = 0;
}
#endif // KITTY_GRAPHICS_PATCH

int
xsetcolorname(int x, const char *name)
{
	Color ncolor;

	if (!BETWEEN(x, 0, dc.collen - 1))
		return 1;

	if (!xloadcolor(x, name, &ncolor))
		return 1;

	dc.col[x] = ncolor;
	forcedraw = 1;

	#if ALPHA_PATCH
	if (x == defaultbg
	    #if SELECTION_COLORS_PATCH && SELECTIONBG_ALPHA_PATCH
	    || x == selectionbg
	    #endif // SELECTION_COLORS_PATCH && SELECTIONBG_ALPHA_PATCH
	)
		xloadalpha();
	#endif // ALPHA_PATCH

	#if KITTY_GRAPHICS_PATCH
	kgr_palette_changed();
	#endif // KITTY_GRAPHICS_PATCH
	return 0;
}

/*
 * Absolute coordinates.
 */
void
xclear(int x1, int y1, int x2, int y2)
{
	#if INVERT_PATCH
	Color c;
	c = dc.col[IS_SET(MODE_REVERSE)? defaultfg : defaultbg];
	if (invertcolors) {
		c = invertedcolor(&c);
	}
	drawrect(&c, x1, y1, x2-x1, y2-y1);
	#else
	drawrect(&dc.col[IS_SET(MODE_REVERSE)? defaultfg : defaultbg],
			x1, y1, x2-x1, y2-y1);
	#endif // INVERT_PATCH
}

void
xclearwin(void)
{
	xclear(0, 0, win.w, win.h);
}

void
xhints(void)
{
	int minw, minh;

	if (!xw.toplevel)
		return;

	/* minimum size in logical pixels */
	minw = ceil((win.cw + 2 * borderpx) / xw.scale);
	minh = ceil((win.ch + 2 * borderpx) / xw.scale);
	if (xw.isfixed) {
		xdg_toplevel_set_min_size(xw.toplevel, xw.lw, xw.lh);
		xdg_toplevel_set_max_size(xw.toplevel, xw.lw, xw.lh);
	} else {
		xdg_toplevel_set_min_size(xw.toplevel, minw, minh);
		xdg_toplevel_set_max_size(xw.toplevel, 0, 0);
	}
}

/*
 * Fonts
 */

/* defaults Xft would have applied to the pattern */
static void
xdefaultsubstitute(FcPattern *pattern)
{
	double d;
	FcBool b;
	int i;

	if (FcPatternGetDouble(pattern, FC_DPI, 0, &d) != FcResultMatch)
		FcPatternAddDouble(pattern, FC_DPI, 96.0);
	if (FcPatternGetBool(pattern, FC_ANTIALIAS, 0, &b) != FcResultMatch)
		FcPatternAddBool(pattern, FC_ANTIALIAS, FcTrue);
	if (FcPatternGetBool(pattern, FC_HINTING, 0, &b) != FcResultMatch)
		FcPatternAddBool(pattern, FC_HINTING, FcTrue);
	if (FcPatternGetInteger(pattern, FC_HINT_STYLE, 0, &i) != FcResultMatch)
		FcPatternAddInteger(pattern, FC_HINT_STYLE, FC_HINT_SLIGHT);
	if (FcPatternGetInteger(pattern, FC_RGBA, 0, &i) != FcResultMatch)
		FcPatternAddInteger(pattern, FC_RGBA, FC_RGBA_UNKNOWN);
}


/* pixel size a pattern asks for, scaled for the output */
static double
patternpixelsize(FcPattern *pattern)
{
	double size;

	if (FcPatternGetDouble(pattern, FC_PIXEL_SIZE, 0, &size) != FcResultMatch)
		size = 12;
	return size;
}

#include "patch/fcft.c"

int
xloadfont(Font *f, FcPattern *pattern)
{
	return fcftloadfont(f, pattern);
}

void
xloadfonts(const char *fontstr, double fontsize)
{
	FcPattern *pattern;
	double fontval, dpi;

	pattern = FcNameParse((const FcChar8 *)fontstr);

	if (!pattern)
		die("can't open font %s\n", fontstr);

	if (fontsize > 1) {
		FcPatternDel(pattern, FC_PIXEL_SIZE);
		FcPatternDel(pattern, FC_SIZE);
		FcPatternAddDouble(pattern, FC_PIXEL_SIZE, (double)fontsize);
		usedfontsize = fontsize;
	} else {
		if (FcPatternGetDouble(pattern, FC_PIXEL_SIZE, 0, &fontval) ==
				FcResultMatch) {
			usedfontsize = fontval;
		} else if (FcPatternGetDouble(pattern, FC_SIZE, 0, &fontval) ==
				FcResultMatch) {
			/* convert points to pixels the way fontconfig would */
			if (FcPatternGetDouble(pattern, FC_DPI, 0, &dpi) != FcResultMatch)
				dpi = 96.0;
			usedfontsize = fontval * dpi / 72.0;
			FcPatternDel(pattern, FC_SIZE);
			FcPatternAddDouble(pattern, FC_PIXEL_SIZE, usedfontsize);
		} else {
			/*
			 * Default font size is 12, if none given. This is to
			 * have a known usedfontsize value.
			 */
			FcPatternAddDouble(pattern, FC_PIXEL_SIZE, 12);
			usedfontsize = 12;
		}
		defaultfontsize = usedfontsize;
	}

	if (xloadfont(&dc.font, pattern))
		die("can't open font %s\n", fontstr);

	/* Setting character width and height. */
	win.cw = ceilf(dc.font.width * cwscale);
	win.ch = ceilf(dc.font.height * chscale);
	#if VERTCENTER_PATCH
	win.cyo = ceilf(dc.font.height * (chscale - 1) / 2);
	#endif // VERTCENTER_PATCH

	#if RELATIVEBORDER_PATCH
	borderpx = (int) ceilf(((float)borderperc / 100) * win.cw);
	#endif // RELATIVEBORDER_PATCH
	FcPatternDel(pattern, FC_SLANT);
	#if !DISABLE_ITALIC_FONTS_PATCH
	FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ITALIC);
	#endif // DISABLE_ITALIC_FONTS_PATCH
	fcftdeferfont(&dc.ifont, pattern);

	FcPatternDel(pattern, FC_WEIGHT);
	#if !DISABLE_BOLD_FONTS_PATCH
	FcPatternAddInteger(pattern, FC_WEIGHT, FC_WEIGHT_BOLD);
	#endif // DISABLE_BOLD_FONTS_PATCH
	fcftdeferfont(&dc.ibfont, pattern);

	FcPatternDel(pattern, FC_SLANT);
	#if !DISABLE_ROMAN_FONTS_PATCH
	FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ROMAN);
	#endif // DISABLE_ROMAN_FONTS_PATCH
	fcftdeferfont(&dc.bfont, pattern);

	FcPatternDestroy(pattern);

}

void
xunloadfont(Font *f)
{
	fcft_destroy(f->match);
	for (size_t i = 0; i < f->nfonts; i++)
		FcStrFree((FcChar8 *)f->names[i]);
	free(f->names);
	f->names = NULL;
	f->nfonts = 0;
	FcPatternDestroy(f->pattern);
	f->match = NULL;
	f->pattern = NULL;
}

void
xunloadfonts(void)
{
	if (painted.valid)
		memset(painted.valid, 0, (size_t)painted.rows);
	#if LIGATURES_PATCH
	textrun_clear();
	free(fcftrunes); free(fcftcolumns);
	fcftrunes = NULL; fcftcolumns = NULL; fcftspecsize = 0;
	#endif
	fcftcache_clear();
	fcftsolid_clear();
	xunloadfont(&dc.font);
	xunloadfont(&dc.bfont);
	xunloadfont(&dc.ifont);
	xunloadfont(&dc.ibfont);
}

/*
 * Wayland listeners
 */
/* xdg_wm_base */
static void
wmbase_ping(void *data, struct xdg_wm_base *wmbase, uint32_t serial)
{
	xdg_wm_base_pong(wmbase, serial);
}

static const struct xdg_wm_base_listener wmbaselistener = { wmbase_ping };

/* xdg_surface */
static void
xdgsurface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
	int wasconfigured, wassuspended;

	xdg_surface_ack_configure(surface, serial);

	#if ALPHA_PATCH
	if (isfullscreen != pendingfullscreen) {
		isfullscreen = pendingfullscreen;
		/* Preserve OSC colors and repaint even for a state-only configure. */
		xloadalpha();
		tfulldirt();
	}
	#endif // ALPHA_PATCH

	if (pendingw > 0 && pendingh > 0 &&
	    (pendingw != xw.lw || pendingh != xw.lh)) {
		xw.lw = pendingw;
		xw.lh = pendingh;
	}

	wasconfigured = xw.configured;
	wassuspended = issuspended;
	issuspended = pendingsuspended;

	if (!wasconfigured) {
		/* Must commit initial buffer to map the window even if born suspended. */
		xw.configured = 1;
		win.mode |= MODE_VISIBLE;
		updatesize();
		forcedraw = 1;
		frameresume();
		frameurgent = 1;
		wlevents++;
	} else if (issuspended) {
		win.mode &= ~MODE_VISIBLE;
		updatesize();
		if (framecb) {
			wl_callback_destroy(framecb);
			framecb = NULL;
		}
		frameinterval = FRAME_TIMEOUT;
		presentpending = 0;
		forcedraw = 0;
		#if CURSOR_TRAIL_PATCH
		trailreset();
		#endif
		if (xw.win)
			wl_surface_commit(xw.win);
	} else {
		win.mode |= MODE_VISIBLE;
		if (wassuspended)
			tfulldirt();
		updatesize();
		forcedraw = 1; /* a configure is always answered with a commit */
		frameresume();
		frameurgent = 1;
		wlevents++;
	}
}

static const struct xdg_surface_listener xdgsurfacelistener = { xdgsurface_configure };

/* xdg_toplevel */
static void
toplevel_configure(void *data, struct xdg_toplevel *toplevel, int32_t w, int32_t h,
		struct wl_array *states)
{
	uint32_t *state;

	pendingw = w;
	pendingh = h;
	pendingsuspended = 0;
	#if ALPHA_PATCH
	pendingfullscreen = 0;
	#endif // ALPHA_PATCH
	wl_array_for_each(state, states) {
		if (*state == XDG_TOPLEVEL_STATE_SUSPENDED)
			pendingsuspended = 1;
		#if ALPHA_PATCH
		if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN)
			pendingfullscreen = 1;
		#endif // ALPHA_PATCH
	}
}

static void
toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	ttyhangup();
	exit(0);
}

static void
toplevel_configure_bounds(void *data, struct xdg_toplevel *toplevel, int32_t w, int32_t h)
{
}

static void
toplevel_wm_capabilities(void *data, struct xdg_toplevel *toplevel, struct wl_array *caps)
{
}

static const struct xdg_toplevel_listener toplevellistener = {
	toplevel_configure,
	toplevel_close,
	toplevel_configure_bounds,
	toplevel_wm_capabilities,
};

/* xdg_toplevel_decoration */
static void
decoration_configure(void *data, struct zxdg_toplevel_decoration_v1 *deco, uint32_t mode)
{
}

static const struct zxdg_toplevel_decoration_v1_listener decorationlistener = {
	decoration_configure
};

/* wl_surface */
static void
surface_enter(void *data, struct wl_surface *surface, struct wl_output *output)
{
}

static void
surface_leave(void *data, struct wl_surface *surface, struct wl_output *output)
{
}

static void
setscale(double scale)
{
	if (scale <= 0 || fabs(scale - xw.scale) < 1e-6)
		return;
	xw.scale = scale;

	/* reload fonts at the new pixel size */
	if (dc.font.match) {
		xunloadfonts();
		xloadfonts(usedfont, usedfontsize);
		#if KITTY_GRAPHICS_PATCH
		kgr_invalidate_caches();
		#endif // KITTY_GRAPHICS_PATCH
		xhints();
	}
	if (xw.configured)
		updatesize();
	frameresume();
	frameurgent = 1;
	wlevents++;
}

static void
surface_preferred_buffer_scale(void *data, struct wl_surface *surface, int32_t factor)
{
	outputscale = MAX(factor, 1);
	if (!xw.fracscale)
		setscale(outputscale);
}

static void
surface_preferred_buffer_transform(void *data, struct wl_surface *surface, uint32_t transform)
{
}

static const struct wl_surface_listener surfacelistener = {
	surface_enter,
	surface_leave,
	surface_preferred_buffer_scale,
	surface_preferred_buffer_transform,
};

/* wp_fractional_scale_v1 */
static void
fracscale_preferred(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale)
{
	fracscale120 = scale;
	setscale(scale / 120.0);
}

static const struct wp_fractional_scale_v1_listener fracscalelistener = {
	fracscale_preferred
};

/* recompute the buffer size from the logical size and scale */
void
updatesize(void)
{
	int pw, ph;

	if (xw.lw <= 0 || xw.lh <= 0)
		return;
	pw = lround(xw.lw * xw.scale);
	ph = lround(xw.lh * xw.scale);
	if (pw == win.w && ph == win.h)
		return;
	if (ttystarted) {
		cresize(pw, ph);
	} else {
		win.w = pw;
		win.h = ph;
	}
	if (xw.viewport)
		wp_viewport_set_destination(xw.viewport, xw.lw, xw.lh);
}

#if CURSOR_TRAIL_PATCH
#include "patch/cursortrail.c"
#endif

/*
 * Keyboard
 */
static void
keyboard_keymap(void *data, struct wl_keyboard *kbd, uint32_t format, int32_t fd, uint32_t size)
{
	struct xkb_keymap *keymap;
	struct xkb_state *state;
	char *map;

	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return;
	keymap = xkb_keymap_new_from_string(xw.xkbctx, map,
			XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!keymap)
		return;
	state = xkb_state_new(keymap);
	if (!state) {
		xkb_keymap_unref(keymap);
		return;
	}
	if (xw.xkbstate)
		xkb_state_unref(xw.xkbstate);
	if (xw.keymap)
		xkb_keymap_unref(xw.keymap);
	xw.keymap = keymap;
	xw.xkbstate = state;
}

static void
focusin(void)
{
	frameresume();
	win.mode |= MODE_FOCUSED;
	if (IS_SET(MODE_FOCUS))
		ttywrite("\033[I", 3, 0);
	#if ALPHA_PATCH && ALPHA_FOCUS_HIGHLIGHT_PATCH
	if (!focused) {
		focused = 1;
		xloadcols();
		tfulldirt();
	}
	#endif // ALPHA_FOCUS_HIGHLIGHT_PATCH
	wlevents++;
}

static void
focusout(void)
{
	win.mode &= ~MODE_FOCUSED;
	#if CURSOR_TRAIL_PATCH
	trailreset();
	#endif
	if (IS_SET(MODE_FOCUS))
		ttywrite("\033[O", 3, 0);
	#if ALPHA_PATCH && ALPHA_FOCUS_HIGHLIGHT_PATCH
	if (focused) {
		focused = 0;
		xloadcols();
		tfulldirt();
	}
	#endif // ALPHA_FOCUS_HIGHLIGHT_PATCH
	kbrepeat.active = 0;
	#if KITTY_KEYBOARD_PATCH
	kittyreset();
	#endif // KITTY_KEYBOARD_PATCH
	wlevents++;
}

static void
keyboard_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
		struct wl_surface *surface, struct wl_array *keys)
{
	xw.serial = serial;
	focusin();
}

static void
keyboard_leave(void *data, struct wl_keyboard *kbd, uint32_t serial, struct wl_surface *surface)
{
	xw.serial = serial;
	focusout();
}

static void
keyboard_key(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t time,
		uint32_t key, uint32_t state)
{
	xkb_keycode_t keycode = key + 8;

	frameresume();
	xw.serial = serial;
	wlevents++;

	if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		kpress(keycode);
		if (xw.keymap && kbrepeat.rate > 0 &&
		    xkb_keymap_key_repeats(xw.keymap, keycode)) {
			kbrepeat.active = 1;
			kbrepeat.key = keycode;
			clock_gettime(CLOCK_MONOTONIC, &kbrepeat.next);
			kbrepeat.next.tv_nsec += (long)kbrepeat.delay * 1000000L;
			while (kbrepeat.next.tv_nsec >= 1000000000L) {
				kbrepeat.next.tv_nsec -= 1000000000L;
				kbrepeat.next.tv_sec++;
			}
		}
	} else {
		if (kbrepeat.active && kbrepeat.key == keycode)
			kbrepeat.active = 0;
		#if KITTY_KEYBOARD_PATCH
		kittyrelease(keycode);
		#endif // KITTY_KEYBOARD_PATCH
	}
}

static void
keyboard_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
		uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
	if (!xw.xkbstate)
		return;
	xkb_state_update_mask(xw.xkbstate, depressed, latched, locked, 0, 0, group);
}

static void
keyboard_repeat_info(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay)
{
	kbrepeat.rate = rate;
	kbrepeat.delay = delay;
}

static const struct wl_keyboard_listener keyboardlistener = {
	keyboard_keymap,
	keyboard_enter,
	keyboard_leave,
	keyboard_key,
	keyboard_modifiers,
	keyboard_repeat_info,
};

/* current modifier state as X11 style mask */
uint
modstate(void)
{
	uint state = 0;

	if (!xw.xkbstate)
		return 0;
	#define MOD(name, mask) \
		if (xkb_state_mod_name_is_active(xw.xkbstate, name, XKB_STATE_MODS_EFFECTIVE) > 0) \
			state |= mask;
	MOD(XKB_MOD_NAME_SHIFT, ShiftMask);
	MOD(XKB_MOD_NAME_CAPS, LockMask);
	MOD(XKB_MOD_NAME_CTRL, ControlMask);
	MOD(XKB_MOD_NAME_ALT, Mod1Mask);
	MOD(XKB_MOD_NAME_NUM, Mod2Mask);
	MOD("Mod3", Mod3Mask);
	MOD(XKB_MOD_NAME_LOGO, Mod4Mask);
	MOD("Mod5", Mod5Mask);
	#undef MOD
	return state;
}

/*
 * Pointer
 */
static void
pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
		struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
	xw.pointerserial = serial;
	xw.serial = serial;
	xw.ptrx = wl_fixed_to_double(sx) * xw.scale;
	xw.ptry = wl_fixed_to_double(sy) * xw.scale;
	/* the cursor image must be set on every enter */
	if (pointerlocal == POINTER_LINK)
		pointerlocal = POINTER_TEXT;
	xw.pointershape = -1;
	wlsetpointer(pointerlocal);
}

static void
pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface)
{
	xw.serial = serial;
	memset(axispending, 0, sizeof axispending);
	axisacc[0] = axisacc[1] = 0;
	axisacc120[0] = axisacc120[1] = 0;
}

static void
pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
	MouseEvent e;

	frameresume();
	xw.ptrx = wl_fixed_to_double(sx) * xw.scale;
	xw.ptry = wl_fixed_to_double(sy) * xw.scale;

	e.type = MouseMotion;
	e.button = 0;
	e.state = modstate() | buttons << 8;
	e.x = xw.ptrx;
	e.y = xw.ptry;
	e.time = time;
	bmotion(&e);
	wlevents++;
}

static int
linuxbutton(uint32_t button)
{
	switch (button) {
	case BTN_LEFT:    return Button1;
	case BTN_MIDDLE:  return Button2;
	case BTN_RIGHT:   return Button3;
	case BTN_SIDE:    return 8;
	case BTN_EXTRA:   return 9;
	case BTN_FORWARD: return 10;
	case BTN_BACK:    return 11;
	}
	return 0;
}

static void
buttonevent(int type, int button, uint32_t time)
{
	MouseEvent e;

	frameresume();
	e.type = type;
	e.button = button;
	e.state = modstate() | buttons << 8;
	e.x = xw.ptrx;
	e.y = xw.ptry;
	e.time = time;
	if (type == MousePress)
		bpress(&e);
	else
		brelease(&e);
	wlevents++;
}

static void
pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state)
{
	int btn = linuxbutton(button);

	xw.serial = serial;
	xw.pointerserial = serial;
	if (!btn)
		return;
	buttonevent(state == WL_POINTER_BUTTON_STATE_PRESSED ? MousePress : MouseRelease,
			btn, time);
}

/* emit wheel "clicks": axis 0 = vertical, 1 = horizontal */
static void
wheelclicks(int axis, int n, uint32_t time)
{
	int btn, i;

	if (n == 0)
		return;
	if (axis == 0)
		btn = n < 0 ? Button4 : Button5;
	else
		btn = n < 0 ? 6 : 7;
	for (i = 0; i < abs(n); i++) {
		buttonevent(MousePress, btn, time);
		buttonevent(MouseRelease, btn, time);
	}
}

static void
pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis, wl_fixed_t value)
{
	int a = axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? 0 : 1;
	double v = wl_fixed_to_double(value);

	if (seatversion < 5) {
		int n;
		axisacc[a] += v;
		n = (int)(axisacc[a] / 10.0);
		if (n != 0) {
			axisacc[a] -= n * 10.0;
			wheelclicks(a, n, time);
		}
		return;
	}
	axispending[a].has_axis = 1;
	axispending[a].axis += v;
	axispending[a].time = time;
}

static void
pointer_frame(void *data, struct wl_pointer *pointer)
{
	int a, n;

	for (a = 0; a < 2; a++) {
		if (axispending[a].has_value120) {
			axisacc120[a] += axispending[a].value120;
			n = axisacc120[a] / 120;
			if (n != 0) {
				axisacc120[a] -= n * 120;
				wheelclicks(a, n, axispending[a].time);
			}
			axisacc[a] = 0;
		} else if (axispending[a].has_discrete) {
			wheelclicks(a, axispending[a].discrete, axispending[a].time);
			axisacc[a] = 0;
			axisacc120[a] = 0;
		} else if (axispending[a].has_axis) {
			axisacc[a] += axispending[a].axis;
			n = (int)(axisacc[a] / 10.0);
			if (n != 0) {
				axisacc[a] -= n * 10.0;
				wheelclicks(a, n, axispending[a].time);
			}
		}
		if (axispending[a].stopped) {
			axisacc[a] = 0;
			axisacc120[a] = 0;
		}
		memset(&axispending[a], 0, sizeof axispending[a]);
	}
}

static void
pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t source)
{
}

static void
pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis)
{
	int a = axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? 0 : 1;

	if (seatversion < 5) {
		axisacc[a] = 0;
		axisacc120[a] = 0;
		return;
	}
	axispending[a].stopped = 1;
}

static void
pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t discrete)
{
	int a = axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? 0 : 1;

	axispending[a].has_discrete = 1;
	axispending[a].discrete += discrete;
}

static void
pointer_axis_value120(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t value120)
{
	int a = axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? 0 : 1;

	axispending[a].has_value120 = 1;
	axispending[a].value120 += value120;
}

static void
pointer_axis_relative_direction(void *data, struct wl_pointer *pointer, uint32_t axis, uint32_t dir)
{
}

static const struct wl_pointer_listener pointerlistener = {
	.enter = pointer_enter,
	.leave = pointer_leave,
	.motion = pointer_motion,
	.button = pointer_button,
	.axis = pointer_axis,
	.frame = pointer_frame,
	.axis_source = pointer_axis_source,
	.axis_stop = pointer_axis_stop,
	.axis_discrete = pointer_axis_discrete,
	.axis_value120 = pointer_axis_value120,
	.axis_relative_direction = pointer_axis_relative_direction,
};

static const char *const pointer_theme_aliases[POINTER_CSS_COUNT][5] = {
	[POINTER_CSS_ALIAS] = { "alias", "dnd-link", NULL },
	[POINTER_CSS_CELL] = { "cell", "plus", "cross", NULL },
	[POINTER_CSS_COPY] = { "copy", "dnd-copy", NULL },
	[POINTER_CSS_CROSSHAIR] = { "crosshair", "tcross", NULL },
	[POINTER_CSS_DEFAULT] = { "default", "left_ptr", "arrow", NULL },
	[POINTER_CSS_E_RESIZE] = { "e-resize", "right_side", NULL },
	[POINTER_CSS_EW_RESIZE] = { "ew-resize", "sb_h_double_arrow", "split_h", NULL },
	[POINTER_CSS_GRAB] = { "grab", "openhand", "hand1", NULL },
	[POINTER_CSS_GRABBING] = { "grabbing", "closedhand", "dnd-none", NULL },
	[POINTER_CSS_HELP] = { "help", "question_arrow", "whats_this", NULL },
	[POINTER_CSS_MOVE] = { "move", "fleur", "pointer-move", NULL },
	[POINTER_CSS_N_RESIZE] = { "n-resize", "top_side", NULL },
	[POINTER_CSS_NE_RESIZE] = { "ne-resize", "top_right_corner", NULL },
	[POINTER_CSS_NESW_RESIZE] = { "nesw-resize", "size_bdiag", "size-bdiag", NULL },
	[POINTER_CSS_NO_DROP] = { "no-drop", "dnd-no-drop", NULL },
	[POINTER_CSS_NOT_ALLOWED] = { "not-allowed", "forbidden", "crossed_circle", NULL },
	[POINTER_CSS_NS_RESIZE] = { "ns-resize", "sb_v_double_arrow", "split_v", NULL },
	[POINTER_CSS_NW_RESIZE] = { "nw-resize", "top_left_corner", NULL },
	[POINTER_CSS_NWSE_RESIZE] = { "nwse-resize", "size_fdiag", "size-fdiag", NULL },
	[POINTER_CSS_POINTER] = { "pointer", "hand2", "hand", "pointing_hand", NULL },
	[POINTER_CSS_PROGRESS] = { "progress", "left_ptr_watch", "half-busy", NULL },
	[POINTER_CSS_S_RESIZE] = { "s-resize", "bottom_side", NULL },
	[POINTER_CSS_SE_RESIZE] = { "se-resize", "bottom_right_corner", NULL },
	[POINTER_CSS_SW_RESIZE] = { "sw-resize", "bottom_left_corner", NULL },
	[POINTER_CSS_TEXT] = { "text", "xterm", "ibeam", NULL },
	[POINTER_CSS_VERTICAL_TEXT] = { "vertical-text", NULL },
	[POINTER_CSS_W_RESIZE] = { "w-resize", "left_side", NULL },
	[POINTER_CSS_WAIT] = { "wait", "watch", "clock", NULL },
	[POINTER_CSS_ZOOM_IN] = { "zoom-in", "zoom_in", NULL },
	[POINTER_CSS_ZOOM_OUT] = { "zoom-out", "zoom_out", NULL },
};

static uint32_t
pointercsscshape(int idx)
{
	switch (idx) {
	case POINTER_CSS_ALIAS: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS;
	case POINTER_CSS_CELL: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL;
	case POINTER_CSS_COPY: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY;
	case POINTER_CSS_CROSSHAIR: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
	case POINTER_CSS_DEFAULT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
	case POINTER_CSS_E_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE;
	case POINTER_CSS_EW_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;
	case POINTER_CSS_GRAB: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB;
	case POINTER_CSS_GRABBING: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING;
	case POINTER_CSS_HELP: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP;
	case POINTER_CSS_MOVE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE;
	case POINTER_CSS_N_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;
	case POINTER_CSS_NE_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE;
	case POINTER_CSS_NESW_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;
	case POINTER_CSS_NO_DROP: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP;
	case POINTER_CSS_NOT_ALLOWED: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED;
	case POINTER_CSS_NS_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;
	case POINTER_CSS_NW_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE;
	case POINTER_CSS_NWSE_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;
	case POINTER_CSS_POINTER: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
	case POINTER_CSS_PROGRESS: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS;
	case POINTER_CSS_S_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE;
	case POINTER_CSS_SE_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE;
	case POINTER_CSS_SW_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE;
	case POINTER_CSS_TEXT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
	case POINTER_CSS_VERTICAL_TEXT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT;
	case POINTER_CSS_W_RESIZE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE;
	case POINTER_CSS_WAIT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT;
	case POINTER_CSS_ZOOM_IN: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN;
	case POINTER_CSS_ZOOM_OUT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT;
	default: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
	}
}

/* Preserve st's pre-OSC22 native mapping for the local configured cursor.
 * Application CSS shapes are mapped independently below. */
static int
pointerlocalcss(void)
{
	if (mouseshape) {
		if (!strcmp(mouseshape, "text") || !strcmp(mouseshape, "xterm"))
			return POINTER_CSS_TEXT;
		if (!strcmp(mouseshape, "crosshair"))
			return POINTER_CSS_CROSSHAIR;
		if (!strcmp(mouseshape, "pointer") || !strcmp(mouseshape, "hand2"))
			return POINTER_CSS_POINTER;
	}
	return POINTER_CSS_DEFAULT;
}

uint32_t
wlpointercshapemap(int shape)
{
	if (shape == POINTER_LINK)
		return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
	if (shape == POINTER_TEXT)
		return pointercsscshape(pointerlocalcss());
	if (shape >= POINTER_APP_BASE && shape < POINTER_APP_BASE + POINTER_CSS_COUNT)
		return pointercsscshape(shape - POINTER_APP_BASE);
	return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
}

int
wlpointerthemecandidates(int shape, const char **names, int max)
{
	int n = 0, idx = -1, i;

	if (max <= 0)
		return 0;
	if (shape == POINTER_TEXT) {
		if (mouseshape && *mouseshape)
			names[n++] = mouseshape;
		if (n < max) names[n++] = "text";
		if (n < max) names[n++] = "xterm";
		if (n < max) names[n++] = "default";
		if (n < max) names[n++] = "left_ptr";
	} else if (shape == POINTER_LINK) {
		names[n++] = "pointer";
		if (n < max) names[n++] = "hand2";
		if (n < max) names[n++] = "hand1";
		if (n < max) names[n++] = "default";
		if (n < max) names[n++] = "left_ptr";
	} else {
		if (shape >= POINTER_APP_BASE &&
		    shape < POINTER_APP_BASE + POINTER_CSS_COUNT)
			idx = shape - POINTER_APP_BASE;
		else if (shape == POINTER_DEFAULT)
			idx = POINTER_CSS_DEFAULT;
		if (idx >= 0) {
			for (i = 0; i < LEN(pointer_theme_aliases[idx]) &&
			     pointer_theme_aliases[idx][i] && n < max; i++)
				names[n++] = pointer_theme_aliases[idx][i];
		}
		if (n < max) names[n++] = "default";
		if (n < max) names[n++] = "left_ptr";
	}
	return n;
}

int
xpointerfallback(int grabbed)
{
	int idx;
	(void)grabbed;
	if (xw.cshape)
		return pointerlocalcss();
	idx = tpointercssfromname(mouseshape, 1);
	return idx >= 0 ? idx : POINTER_CSS_TEXT;
}

static int
pointereffective(int local)
{
	int app;

	if (local == POINTER_HIDDEN || local == POINTER_LINK)
		return local;
	if (local == POINTER_TEXT) {
		app = tpointerappshape();
		if (app >= 0)
			return POINTER_APP_BASE + app;
	}
	return local;
}

void
wlsetpointer(int shape)
{
	struct wl_cursor *cursor = NULL;
	struct wl_cursor_image *image;
	struct wl_buffer *buffer;
	const char *names[8] = { NULL };
	int i, n, size, effective;

	pointerlocal = shape;
	effective = pointereffective(shape);
	if (!xw.pointer) {
		xw.pointershape = effective;
		return;
	}
	if (effective == xw.pointershape)
		return;
	xw.pointershape = effective;

	if (effective == POINTER_HIDDEN) {
		wl_pointer_set_cursor(xw.pointer, xw.pointerserial, NULL, 0, 0);
		return;
	}

	if (xw.cshape) {
		wp_cursor_shape_device_v1_set_shape(xw.cshape, xw.pointerserial,
		                                   wlpointercshapemap(effective));
		return;
	}

	/* fall back to a cursor theme */
	size = 24 * outputscale;
	if (!xw.cursortheme) {
		const char *theme = getenv("XCURSOR_THEME");
		const char *sz = getenv("XCURSOR_SIZE");
		if (sz && atoi(sz) > 0)
			size = atoi(sz) * outputscale;
		xw.cursortheme = wl_cursor_theme_load(theme, size, xw.shm);
		if (!xw.cursortheme)
			return;
	}
	if (!xw.cursorsurface)
		xw.cursorsurface = wl_compositor_create_surface(xw.compositor);

	n = wlpointerthemecandidates(effective, names, LEN(names));
	for (i = 0; i < n && names[i] && !cursor; i++)
		cursor = wl_cursor_theme_get_cursor(xw.cursortheme, names[i]);
	if (!cursor || cursor->image_count < 1)
		return;
	image = cursor->images[0];
	buffer = wl_cursor_image_get_buffer(image);
	if (!buffer)
		return;
	if (compositorversion >= 3)
		wl_surface_set_buffer_scale(xw.cursorsurface, outputscale);
	wl_surface_attach(xw.cursorsurface, buffer, 0, 0);
	if (compositorversion >= 4) {
		wl_surface_damage_buffer(xw.cursorsurface, 0, 0, image->width, image->height);
	} else {
		int s = outputscale > 0 ? outputscale : 1;
		wl_surface_damage(xw.cursorsurface, 0, 0,
				MAX(1, DIVCEIL((int)image->width, s)),
				MAX(1, DIVCEIL((int)image->height, s)));
	}
	wl_surface_commit(xw.cursorsurface);
	wl_pointer_set_cursor(xw.pointer, xw.pointerserial, xw.cursorsurface,
			image->hotspot_x / outputscale, image->hotspot_y / outputscale);
}

void
xpointerrefresh(void)
{
	wlsetpointer(pointerlocal);
}

void
xpointerreset(void)
{
	wlsetpointer(pointerlocal);
}

/*
 * Input method: zwp_text_input_v3 (fcitx5, ibus, ...)
 */
static void
ime_dirtyrow(int row)
{
	if (BETWEEN(row, 0, term.row - 1))
		term.dirty[row] = 1;
}

static void
ime_clearpreedit(void)
{
	if (ime.preedit) {
		free(ime.preedit);
		ime.preedit = NULL;
		#if REFLOW_PATCH
		ime_dirtyrow(scrolledrow(ime.row));
		#else
		ime_dirtyrow(ime.row);
		#endif
	}
	ime.pre_begin = ime.pre_end = -1;
	ime.row = -1;
}

static void
textinput_enter(void *data, struct zwp_text_input_v3 *ti, struct wl_surface *surface)
{
	ime.active = 1;
	zwp_text_input_v3_enable(ti);
	zwp_text_input_v3_set_content_type(ti,
			ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
			ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL);
	textinput_setrect(ime.spotx, ime.spoty);
	zwp_text_input_v3_commit(ti);
}

static void
textinput_leave(void *data, struct zwp_text_input_v3 *ti, struct wl_surface *surface)
{
	ime.active = 0;
	zwp_text_input_v3_disable(ti);
	zwp_text_input_v3_commit(ti);
	free(ime.ppreedit); ime.ppreedit = NULL;
	free(ime.pcommit); ime.pcommit = NULL;
	ime_clearpreedit();
	forcedraw = 1;
	wlevents++;
}

static void
textinput_preedit(void *data, struct zwp_text_input_v3 *ti, const char *text,
		int32_t cursor_begin, int32_t cursor_end)
{
	free(ime.ppreedit);
	ime.ppreedit = (text && *text) ? xstrdup((char *)text) : NULL;
	ime.ppre_begin = cursor_begin;
	ime.ppre_end = cursor_end;
}

static void
textinput_commit(void *data, struct zwp_text_input_v3 *ti, const char *text)
{
	free(ime.pcommit);
	ime.pcommit = (text && *text) ? xstrdup((char *)text) : NULL;
}

static void
textinput_delete(void *data, struct zwp_text_input_v3 *ti, uint32_t before, uint32_t after)
{
	/* a terminal has no surrounding text; nothing to delete */
}

static void
textinput_done(void *data, struct zwp_text_input_v3 *ti, uint32_t serial)
{
	frameresume();
	/* apply pending state atomically (order mandated by the protocol) */
	if (ime.pcommit) {
		size_t len = strlen(ime.pcommit);
		#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
		if (IS_SET(MODE_KBDSELECT) && kbds_issearchmode())
			kbds_pasteintosearch(ime.pcommit, len, 0);
		else
		#endif // KEYBOARDSELECT_PATCH
		if (!IS_SET(MODE_KBDLOCK))
			ttywrite(ime.pcommit, len, 1);
		free(ime.pcommit);
		ime.pcommit = NULL;
	}

	/* preedit: pending value replaces the current one (empty clears it) */
	ime_clearpreedit();
	if (ime.ppreedit) {
		ime.preedit = ime.ppreedit;
		ime.pre_begin = ime.ppre_begin;
		ime.pre_end = ime.ppre_end;
		ime.ppreedit = NULL;
	}
	ime.ppre_begin = ime.ppre_end = -1;
	forcedraw = 1; /* the preedit is painted over the text, not part of it */
	wlevents++;
}

static const struct zwp_text_input_v3_listener textinputlistener = {
	textinput_enter,
	textinput_leave,
	textinput_preedit,
	textinput_commit,
	textinput_delete,
	textinput_done,
};

static void
textinput_setup(void)
{
	if (xw.textinput || !xw.timgr || !xw.seat)
		return;
	xw.textinput = zwp_text_input_manager_v3_get_text_input(xw.timgr, xw.seat);
	zwp_text_input_v3_add_listener(xw.textinput, &textinputlistener, NULL);
}

/* tell the input method where the cursor cell is (surface-local logical px) */
static void
textinput_setrect(int x, int y)
{
	int px, py, pw, ph;

	if (!xw.textinput)
		return;
	#if ANYSIZE_PATCH
	px = win.hborderpx + x * win.cw;
	py = win.vborderpx + y * win.ch;
	#else
	px = borderpx + x * win.cw;
	py = borderpx + y * win.ch;
	#endif // ANYSIZE_PATCH
	pw = win.cw;
	ph = win.ch;
	zwp_text_input_v3_set_cursor_rectangle(xw.textinput,
			(int)(px / xw.scale), (int)(py / xw.scale),
			MAX(1, (int)(pw / xw.scale)), MAX(1, (int)(ph / xw.scale)));
}

typedef struct {
	Rune u;
	int w;
	int col;
	int rev;
} PreeditCell;

typedef struct {
	int first, last;
	int has_left, has_right;
	int start_x;
} PreeditLayout;

static PreeditLayout
preedit_layout(const PreeditCell *items, int nitems, int total_w,
		int cursor_idx, int cx, int cols)
{
	PreeditLayout lay = { 0, nitems, 0, 0, cx };

	if (cols <= 0 || nitems <= 0) {
		lay.last = 0;
		lay.start_x = 0;
		return lay;
	}
	LIMIT(cx, 0, cols - 1);

	if (total_w <= cols) {
		lay.start_x = (cx + total_w <= cols) ? cx : (cols - total_w);
		return lay;
	}

	/* Preedit is wider than the terminal: horizontal sliding window. */
	{
		int ind = (cols >= 4) ? 1 : 0;
		int avail = cols - ind;
		int mid_avail = cols - 2 * ind;
		int r_first = nitems, r_used = 0;
		int l_last = 0, l_used = 0;
		int used = 0;

		while (r_first > 0 && r_used + items[r_first - 1].w <= avail) {
			r_first--;
			r_used += items[r_first].w;
		}
		while (l_last < nitems && l_used + items[l_last].w <= avail) {
			l_used += items[l_last].w;
			l_last++;
		}

		if (cursor_idx < 0 ||
		    (cursor_idx >= r_first &&
		     items[cursor_idx].col >= total_w - cols / 2)) {
			lay.first = r_first;
			lay.last = nitems;
			used = r_used;
		} else if (cursor_idx < l_last &&
		           items[cursor_idx].col + items[cursor_idx].w <= cols / 2) {
			lay.first = 0;
			lay.last = l_last;
			used = l_used;
		} else if (items[cursor_idx].w <= mid_avail) {
			int left_w = 0, right_w = 0;

			lay.first = cursor_idx;
			lay.last = cursor_idx + 1;
			used = items[cursor_idx].w;
			for (;;) {
				int can_left = (lay.first > 0 && used + items[lay.first - 1].w <= mid_avail);
				int can_right = (lay.last < nitems && used + items[lay.last].w <= mid_avail);
				if (!can_left && !can_right)
					break;
				if (can_left && (!can_right || left_w <= right_w)) {
					lay.first--;
					used += items[lay.first].w;
					left_w += items[lay.first].w;
				} else {
					used += items[lay.last].w;
					right_w += items[lay.last].w;
					lay.last++;
				}
			}
			/* Reclaim indicator column if expansion reached an edge. */
			if (lay.first == 0) {
				while (lay.last < nitems && used + items[lay.last].w <= avail) {
					used += items[lay.last].w;
					lay.last++;
				}
			} else if (lay.last == nitems) {
				while (lay.first > 0 && used + items[lay.first - 1].w <= avail) {
					lay.first--;
					used += items[lay.first].w;
				}
			}
		} else {
			lay.first = lay.last = 0;
			used = 0;
		}

		lay.has_left = (ind && lay.first > 0);
		lay.has_right = (ind && lay.last < nitems);
		if (lay.first == 0 && lay.last < nitems)
			lay.start_x = 0;
		else if (lay.first > 0 && lay.last == nitems)
			lay.start_x = cols - (used + lay.has_left);
		else
			lay.start_x = (cols - (used + lay.has_left + lay.has_right)) / 2;
		if (lay.start_x < 0)
			lay.start_x = 0;
	}
	return lay;
}

/*
 * Draw the preedit string over the cursor row.
 * Normally starts at the cursor cell; if it would overflow the right edge,
 * shifts left to stay flush with the right edge, and if wider than the
 * terminal itself, shows a horizontal sliding window around the IM cursor.
 * Characters are underlined; the cell holding the IM cursor is reversed.
 */
static void
drawpreedit(int cx, int cy)
{
	PreeditCell stackbuf[256], *items = stackbuf;
	PreeditLayout lay;
	Glyph g;
	mbstate_t mbs;
	wchar_t wc;
	size_t n, len, off;
	int nitems = 0, total_w = 0, cursor_idx = -1;
	int x, i, w, byteoff;

	if (!ime.preedit || !BETWEEN(cy, 0, term.row - 1) || term.col <= 0)
		return;
	LIMIT(cx, 0, term.col - 1);

	len = strlen(ime.preedit);
	if (len + 1 > LEN(stackbuf))
		items = xmalloc((len + 1) * sizeof(*items));

	memset(&mbs, 0, sizeof mbs);
	for (off = 0; off < len; off += n) {
		n = mbrtowc(&wc, ime.preedit + off, len - off, &mbs);
		if (n == (size_t)-1 || n == (size_t)-2) {
			memset(&mbs, 0, sizeof mbs);
			wc = 0xFFFD;
			n = 1;
		} else if (n == 0) {
			break;
		}
		w = wcwidth(wc);
		if (w < 0)
			w = 1;
		if (w == 0)
			continue; /* combining marks: skip */
		byteoff = (int)off;
		items[nitems].u = (Rune)wc;
		items[nitems].w = w;
		items[nitems].col = total_w;
		items[nitems].rev = 0;
		if (ime.pre_begin >= 0 && byteoff >= ime.pre_begin &&
		    (byteoff < ime.pre_end || ime.pre_begin == ime.pre_end) &&
		    cursor_idx < 0) {
			items[nitems].rev = 1;
			cursor_idx = nitems;
		}
		total_w += w;
		nitems++;
	}
	/* IM cursor at the end of the preedit: show an empty reversed cell */
	if (cursor_idx < 0 && ime.pre_begin >= 0) {
		items[nitems].u = ' ';
		items[nitems].w = 1;
		items[nitems].col = total_w;
		items[nitems].rev = 1;
		cursor_idx = nitems;
		total_w += 1;
		nitems++;
	}

	lay = preedit_layout(items, nitems, total_w, cursor_idx, cx, term.col);

	memset(&g, 0, sizeof g);
	g.fg = defaultfg;
	g.bg = defaultbg;

	x = lay.start_x;
	if (lay.has_left && x < term.col) {
		g.u = '<';
		g.mode = ATTR_UNDERLINE | ATTR_FAINT;
		xdrawglyph(g, x, cy);
		x++;
	}
	for (i = lay.first; i < lay.last; i++) {
		if (x + items[i].w > term.col)
			break;
		g.u = items[i].u;
		g.mode = ATTR_UNDERLINE | (items[i].w == 2 ? ATTR_WIDE : 0);
		if (items[i].rev)
			g.mode |= ATTR_REVERSE;
		xdrawglyph(g, x, cy);
		x += items[i].w;
	}
	if (lay.has_right && x < term.col) {
		g.u = '>';
		g.mode = ATTR_UNDERLINE | ATTR_FAINT;
		xdrawglyph(g, x, cy);
		x++;
	}

	ime.row = cy;
	ime.col = lay.start_x;
	ime.ncells = x - lay.start_x;

	if (items != stackbuf)
		free(items);
}

/*
 * Seat
 */
static void
seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !xw.keyboard) {
		xw.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(xw.keyboard, &keyboardlistener, NULL);
		textinput_setup();
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && xw.keyboard) {
		wl_keyboard_release(xw.keyboard);
		xw.keyboard = NULL;
	}

	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !xw.pointer) {
		xw.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(xw.pointer, &pointerlistener, NULL);
		if (xw.cshapemgr)
			xw.cshape = wp_cursor_shape_manager_v1_get_pointer(xw.cshapemgr, xw.pointer);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && xw.pointer) {
		if (xw.cshape) {
			wp_cursor_shape_device_v1_destroy(xw.cshape);
			xw.cshape = NULL;
		}
		wl_pointer_release(xw.pointer);
		xw.pointer = NULL;
	}
}

static void
seat_name(void *data, struct wl_seat *seat, const char *name)
{
}

static const struct wl_seat_listener seatlistener = { seat_capabilities, seat_name };

/*
 * Registry
 */
static void
registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version)
{
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		compositorversion = MIN(version, 6);
		xw.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, compositorversion);
	} else if (strcmp(interface, wl_shm_interface.name) == 0) {
		xw.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	} else if (strcmp(interface, wl_seat_interface.name) == 0 && !xw.seat) {
		seatversion = MIN(version, 9);
		xw.seat = wl_registry_bind(registry, name, &wl_seat_interface, seatversion);
		wl_seat_add_listener(xw.seat, &seatlistener, NULL);
	} else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
		xw.wmbase = wl_registry_bind(registry, name, &xdg_wm_base_interface, MIN(version, 6));
		xdg_wm_base_add_listener(xw.wmbase, &wmbaselistener, NULL);
	} else if (strcmp(interface, wl_data_device_manager_interface.name) == 0) {
		datadevmgrversion = MIN(version, 3);
		xw.datadevmgr = wl_registry_bind(registry, name, &wl_data_device_manager_interface, datadevmgrversion);
	} else if (strcmp(interface, zwp_primary_selection_device_manager_v1_interface.name) == 0) {
		xw.primselmgr = wl_registry_bind(registry, name, &zwp_primary_selection_device_manager_v1_interface, 1);
	} else if (strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
		xw.decomgr = wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1);
	} else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
		xw.viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
	} else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
		xw.fracmgr = wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1);
	} else if (strcmp(interface, wp_cursor_shape_manager_v1_interface.name) == 0) {
		xw.cshapemgr = wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1);
	} else if (strcmp(interface, xdg_system_bell_v1_interface.name) == 0) {
		xw.bell = wl_registry_bind(registry, name, &xdg_system_bell_v1_interface, 1);
	} else if (strcmp(interface, zwp_text_input_manager_v3_interface.name) == 0) {
		xw.timgr = wl_registry_bind(registry, name, &zwp_text_input_manager_v3_interface, 1);
		textinput_setup();
	}
}

static void
registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registrylistener = {
	registry_global,
	registry_global_remove,
};

void
xinit(int cols, int rows)
{
	const char *appid;

	if (!(xw.dpy = wl_display_connect(NULL)))
		die("can't open display\n");

	xw.scale = 1.0;
	xw.pointershape = -1;
	xw.pointerisvisible = 1;
	pointerlocal = POINTER_TEXT;
	for (int i = 0; i < NSENDJOBS; i++)
		sendjobs[i].fd = -1;

	xw.registry = wl_display_get_registry(xw.dpy);
	wl_registry_add_listener(xw.registry, &registrylistener, NULL);
	wl_display_roundtrip(xw.dpy);
	if (!xw.compositor || !xw.shm || !xw.wmbase)
		die("compositor lacks wl_compositor, wl_shm or xdg_wm_base\n");
	/* second roundtrip: seat capabilities, shm formats */
	wl_display_roundtrip(xw.dpy);

	xw.xkbctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!xw.xkbctx)
		die("can't create xkb context\n");

	/* font */
	if (!FcInit())
		die("could not init fontconfig.\n");

	usedfont = (opt_font == NULL)? font : opt_font;
	xloadfonts(usedfont, 0);

	/* colors */
	xloadcols();

	/* adjust fixed window geometry */
	#if ANYGEOMETRY_PATCH
	switch (geometry) {
	case CellGeometry:
		win.w = 2 * borderpx + cols * win.cw;
		win.h = 2 * borderpx + rows * win.ch;
		break;
	case PixelGeometry:
		win.w = cols;
		win.h = rows;
		cols = (win.w - 2 * borderpx) / win.cw;
		rows = (win.h - 2 * borderpx) / win.ch;
		break;
	}
	#else
	win.w = 2 * borderpx + cols * win.cw;
	win.h = 2 * borderpx + rows * win.ch;
	#endif // ANYGEOMETRY_PATCH
	xw.lw = win.w;
	xw.lh = win.h;

	/* selection devices */
	if (xw.datadevmgr && xw.seat) {
		xw.datadev = wl_data_device_manager_get_data_device(xw.datadevmgr, xw.seat);
		wl_data_device_add_listener(xw.datadev, &datadevicelistener, NULL);
	}
	if (xw.primselmgr && xw.seat) {
		xw.primseldev = zwp_primary_selection_device_manager_v1_get_device(xw.primselmgr, xw.seat);
		zwp_primary_selection_device_v1_add_listener(xw.primseldev, &primdevicelistener, NULL);
	}

	/* window */
	xw.win = wl_compositor_create_surface(xw.compositor);
	wl_surface_add_listener(xw.win, &surfacelistener, NULL);
	xw.xdgsurface = xdg_wm_base_get_xdg_surface(xw.wmbase, xw.win);
	xdg_surface_add_listener(xw.xdgsurface, &xdgsurfacelistener, NULL);
	xw.toplevel = xdg_surface_get_toplevel(xw.xdgsurface);
	xdg_toplevel_add_listener(xw.toplevel, &toplevellistener, NULL);

	appid = opt_name ? opt_name : opt_class ? opt_class : "st";
	xdg_toplevel_set_app_id(xw.toplevel, appid);

	if (xw.decomgr) {
		xw.deco = zxdg_decoration_manager_v1_get_toplevel_decoration(xw.decomgr, xw.toplevel);
		zxdg_toplevel_decoration_v1_add_listener(xw.deco, &decorationlistener, NULL);
		zxdg_toplevel_decoration_v1_set_mode(xw.deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	if (xw.viewporter && xw.fracmgr) {
		xw.viewport = wp_viewporter_get_viewport(xw.viewporter, xw.win);
		xw.fracscale = wp_fractional_scale_manager_v1_get_fractional_scale(xw.fracmgr, xw.win);
		wp_fractional_scale_v1_add_listener(xw.fracscale, &fracscalelistener, NULL);
	}

	/* font spec buffer */
	#if LIGATURES_PATCH
	xw.specbuf = xmalloc(cols * sizeof(GlyphFontSpec) * 4);
	xw.specseq = xmalloc(cols * sizeof(GlyphFontSeq));
	#else
	xw.specbuf = xmalloc(cols * sizeof(GlyphFontSpec));
	#endif // LIGATURES_PATCH

	win.mode = MODE_NUMLOCK;
	resettitle();
	xhints();

	/* map the window: initial commit without a buffer, then wait for configure */
	wl_surface_commit(xw.win);
	wl_display_flush(xw.dpy);

	clock_gettime(CLOCK_MONOTONIC, &xsel.tclick1);
	clock_gettime(CLOCK_MONOTONIC, &xsel.tclick2);
	xsel.primary = NULL;
	xsel.clipboard = NULL;
	xsel.primary_snapshot = NULL;
	xsel.clipboard_snapshot = NULL;
}


#if KITTY_GRAPHICS_PATCH
static int kgr_draw_pass = -1;
#endif // KITTY_GRAPHICS_PATCH

int
xmakeglyphfontspecs(GlyphFontSpec *specs, const Glyph *glyphs, int len, int x, int y)
{
	#if KITTY_GRAPHICS_PATCH
	if (len > 0 && (glyphs[0].mode & ATTR_KITTY_PLACEHOLDER))
		return 0;
	#endif // KITTY_GRAPHICS_PATCH
	return fcftspecs(specs, glyphs, len, x, y);
}

#if UNDERCURL_PATCH
#if UNDERCURL_STYLE == UNDERCURL_SPIKY
static int isSlopeRising (int x, int iPoint, int waveWidth)
{
	//    .     .     .     .
	//   / \   / \   / \   / \
	//  /   \ /   \ /   \ /   \
	// .     .     .     .     .

	// Find absolute `x` of point
	x += iPoint * (waveWidth/2);

	// Find index of absolute wave
	int absSlope = x / ((float)waveWidth/2);

	return (absSlope % 2);
}

#endif // UNDERCURL_STYLE == UNDERCURL_SPIKY
#if UNDERCURL_STYLE == UNDERCURL_CAPPED
static int getSlope (int x, int iPoint, int waveWidth)
{
	// Sizes: Caps are half width of slopes
	//    1_2       1_2       1_2      1_2
	//   /   \     /   \     /   \    /   \
	//  /     \   /     \   /     \  /     \
	// 0       3_0       3_0      3_0       3_
	// <2->    <1>         <---6---->

	// Find type of first point
	int firstType;
	x -= (x / waveWidth) * waveWidth;
	if (x < (waveWidth * (2.f/6.f)))
		firstType = UNDERCURL_SLOPE_ASCENDING;
	else if (x < (waveWidth * (3.f/6.f)))
		firstType = UNDERCURL_SLOPE_TOP_CAP;
	else if (x < (waveWidth * (5.f/6.f)))
		firstType = UNDERCURL_SLOPE_DESCENDING;
	else
		firstType = UNDERCURL_SLOPE_BOTTOM_CAP;

	// Find type of given point
	int pointType = (iPoint % 4);
	pointType += firstType;
	pointType %= 4;

	return pointType;
}

#endif // UNDERCURL_STYLE == UNDERCURL_CAPPED

typedef struct { float x, y; } UPoint;

/* Stroke a polyline; when relative is set every point but the
 * first is an offset from the previous one (XDrawLines CoordModePrevious) */
static void
drawlines(Color *c, int lw, UPoint *points, int npoints, int relative)
{
	float px, py;
	int i;

	if (npoints < 2)
		return;
	vec_save(xw.draw);
	vec_set_operator(xw.draw, VEC_OPERATOR_OVER);
	setsourceraw(c);
	vec_set_line_width(xw.draw, lw);
	vec_set_line_cap(xw.draw, VEC_LINE_CAP_BUTT);
	vec_set_line_join(xw.draw, VEC_LINE_JOIN_MITER);
	vec_set_antialias(xw.draw, VEC_ANTIALIAS_DEFAULT);
	px = points[0].x + 0.5f;
	py = points[0].y + 0.5f;
	vec_move_to(xw.draw, px, py);
	for (i = 1; i < npoints; i++) {
		if (relative) {
			px += points[i].x;
			py += points[i].y;
		} else {
			px = points[i].x + 0.5f;
			py = points[i].y + 0.5f;
		}
		vec_line_to(xw.draw, px, py);
	}
	vec_stroke(xw.draw);
	vec_restore(xw.draw);
}
#endif // UNDERCURL_PATCH

void
xdrawglyphfontspecs(const GlyphFontSpec *specs, Glyph base, int len, int x, int y
	#if WIDE_GLYPHS_PATCH
	,int dmode
	#endif // WIDE_GLYPHS_PATCH
	#if LIGATURES_PATCH
	, int charlen
	#endif // LIGATURES_PATCH
) {
	#if LIGATURES_PATCH
	int width = charlen * win.cw;
	#else
	int charlen = len * ((base.mode & ATTR_WIDE) ? 2 : 1);
	int width = charlen * win.cw;
	#endif // WIDE_GLYPHS_PATCH
	#if ANYSIZE_PATCH
	int winx = win.hborderpx + x * win.cw, winy = win.vborderpx + y * win.ch;
	#else
	int winx = borderpx + x * win.cw, winy = borderpx + y * win.ch;
	#endif // ANYSIZE_PATCH
	Color *fg, *bg, *temp, revfg, revbg, truefg, truebg, opaquefg;
	#if ALPHA_PATCH && ALPHA_GRADIENT_PATCH
	Color gradientbg;
	#endif // ALPHA_PATCH && ALPHA_GRADIENT_PATCH

	/* Fallback on color display for attributes not supported by the font */
	if (base.mode & ATTR_ITALIC && base.mode & ATTR_BOLD) {
		if (dc.ibfont.badslant || dc.ibfont.badweight)
			base.fg = defaultattr;
	} else if ((base.mode & ATTR_ITALIC && dc.ifont.badslant) ||
	    (base.mode & ATTR_BOLD && dc.bfont.badweight)) {
		base.fg = defaultattr;
	}

	if (IS_TRUECOL(base.fg)) {
		truefg.color.alpha = 0xffff;
		truefg.color.red = TRUERED(base.fg);
		truefg.color.green = TRUEGREEN(base.fg);
		truefg.color.blue = TRUEBLUE(base.fg);
		setpixel(&truefg);
		fg = &truefg;
	} else {
		fg = &dc.col[base.fg];
	}

	if (IS_TRUECOL(base.bg)) {
		truebg.color.alpha = 0xffff;
		truebg.color.green = TRUEGREEN(base.bg);
		truebg.color.red = TRUERED(base.bg);
		truebg.color.blue = TRUEBLUE(base.bg);
		setpixel(&truebg);
		bg = &truebg;
	} else {
		bg = &dc.col[base.bg];
	}

	#if !BOLD_IS_NOT_BRIGHT_PATCH
	/* Change basic system colors [0-7] to bright system colors [8-15] */
	if ((base.mode & ATTR_BOLD_FAINT) == ATTR_BOLD && BETWEEN(base.fg, 0, 7))
		fg = &dc.col[base.fg + 8];
	#endif // BOLD_IS_NOT_BRIGHT_PATCH

	if (IS_SET(MODE_REVERSE)) {
		if (fg == &dc.col[defaultfg]) {
			fg = &dc.col[defaultbg];
		} else {
			revfg.color.red = ~fg->color.red;
			revfg.color.green = ~fg->color.green;
			revfg.color.blue = ~fg->color.blue;
			revfg.color.alpha = fg->color.alpha;
			setpixel(&revfg);
			fg = &revfg;
		}

		if (bg == &dc.col[defaultbg]) {
			bg = &dc.col[defaultfg];
		} else {
			revbg.color.red = ~bg->color.red;
			revbg.color.green = ~bg->color.green;
			revbg.color.blue = ~bg->color.blue;
			revbg.color.alpha = bg->color.alpha;
			setpixel(&revbg);
			bg = &revbg;
		}
	}

	if ((base.mode & ATTR_BOLD_FAINT) == ATTR_FAINT) {
		revfg.color.red = fg->color.red / 2;
		revfg.color.green = fg->color.green / 2;
		revfg.color.blue = fg->color.blue / 2;
		revfg.color.alpha = fg->color.alpha;
		setpixel(&revfg);
		fg = &revfg;
	}

	if (base.mode & ATTR_REVERSE) {
		#if SPOILER_PATCH
		if (bg == fg) {
			bg = &dc.col[defaultfg];
			fg = &dc.col[defaultbg];
		} else {
			temp = fg;
			fg = bg;
			bg = temp;
		}
		#else
		temp = fg;
		fg = bg;
		bg = temp;
		#endif // SPOILER_PATCH
	}

	#if SELECTION_COLORS_PATCH
	if (base.mode & ATTR_SELECTED) {
		bg = &dc.col[selectionbg];
		if (!ignoreselfg)
			fg = &dc.col[selectionfg];
	}
	#endif // SELECTION_COLORS_PATCH

	if (base.mode & ATTR_BLINK && win.mode & MODE_BLINK)
		fg = bg;

	if (base.mode & ATTR_INVISIBLE)
		fg = bg;

	#if KITTY_GRAPHICS_PATCH
	int is_default_bg = (bg == &dc.col[defaultbg]);
	#endif // KITTY_GRAPHICS_PATCH

	#if INVERT_PATCH
	if (invertcolors) {
		revfg = invertedcolor(fg);
		revbg = invertedcolor(bg);
		fg = &revfg;
		bg = &revbg;
	}
	#endif // INVERT_PATCH

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (base.mode & ATTR_HIGHLIGHT) {
		fg = &dc.col[(base.mode & ATTR_REVERSE) ? highlightbg : highlightfg];
		bg = &dc.col[(base.mode & ATTR_REVERSE) ? highlightfg : highlightbg];
		#if KITTY_GRAPHICS_PATCH
		is_default_bg = 0;
		#endif // KITTY_GRAPHICS_PATCH
	}
	#endif // KEYBOARDSELECT_PATCH

	#if ALPHA_PATCH && ALPHA_GRADIENT_PATCH
	/* Keep per-row alpha out of the palette; fullscreen is always opaque. */
	gradientbg = *bg;
	applyalpha(&gradientbg, isfullscreen ? 1.0f :
	           grad_alpha * (win.h - y * win.ch) / win.h + stat_alpha);
	bg = &gradientbg;
	#endif // ALPHA_PATCH && ALPHA_GRADIENT_PATCH

	#if WIDE_GLYPHS_PATCH
	if (dmode & DRAW_BG) {
	#endif // WIDE_GLYPHS_PATCH
	#if KITTY_GRAPHICS_PATCH
	if (kgr_draw_pass == PASS_FG) {
		/* Backgrounds were already drawn in PASS_BG_DEFAULT / PASS_BG_NONDEFAULT. */
	} else if (kgr_draw_pass == PASS_BG_NONDEFAULT) {
		if (!is_default_bg)
			drawrect(bg, winx, winy, width, win.ch);
	} else {
	#endif // KITTY_GRAPHICS_PATCH
	/* Intelligent cleaning up of the borders. */
	#if ANYSIZE_PATCH
	if (x == 0) {
		xclear(0, (y == 0)? 0 : winy, win.hborderpx,
			winy + win.ch +
			((winy + win.ch >= win.vborderpx + win.th)? win.h : 0));
	}
	if (winx + width >= win.hborderpx + win.tw) {
		xclear(winx + width, (y == 0)? 0 : winy, win.w,
			((winy + win.ch >= win.vborderpx + win.th)? win.h : (winy + win.ch)));
	}
	if (y == 0)
		xclear(winx, 0, winx + width, win.vborderpx);
	if (winy + win.ch >= win.vborderpx + win.th)
		xclear(winx, winy + win.ch, winx + width, win.h);
	#else
	if (x == 0) {
		xclear(0, (y == 0)? 0 : winy, borderpx,
			winy + win.ch +
			((winy + win.ch >= borderpx + win.th)? win.h : 0));
	}
	if (winx + width >= borderpx + win.tw) {
		xclear(winx + width, (y == 0)? 0 : winy, win.w,
			((winy + win.ch >= borderpx + win.th)? win.h : (winy + win.ch)));
	}
	if (y == 0)
		xclear(winx, 0, winx + width, borderpx);
	if (winy + win.ch >= borderpx + win.th)
		xclear(winx, winy + win.ch, winx + width, win.h);
	#endif // ANYSIZE_PATCH

	/* Fill the background */
	#if KITTY_GRAPHICS_PATCH
	drawrect(kgr_draw_pass == PASS_BG_DEFAULT ? &dc.col[defaultbg] : bg,
	         winx, winy, width, win.ch);
	}
	#else
	drawrect(bg, winx, winy, width, win.ch);
	#endif // KITTY_GRAPHICS_PATCH
	#if WIDE_GLYPHS_PATCH
	}
	#endif // WIDE_GLYPHS_PATCH

	#if KITTY_GRAPHICS_PATCH
	if (kgr_draw_pass == PASS_BG_DEFAULT || kgr_draw_pass == PASS_BG_NONDEFAULT)
		return;
	if (base.mode & ATTR_KITTY_PLACEHOLDER)
		return;
	#endif // KITTY_GRAPHICS_PATCH

	/* Color glyphs carry their own RGB values, so changing fg to bg cannot
	 * hide them. Leave the freshly painted background intact, including its
	 * alpha, and suppress decorations along with the hidden text. */
	if ((base.mode & ATTR_INVISIBLE) ||
	    ((base.mode & ATTR_BLINK) && (win.mode & MODE_BLINK)))
		return;

	#if WIDE_GLYPHS_PATCH
	if (dmode & DRAW_FG) {
	#endif // WIDE_GLYPHS_PATCH
	/*
	 * Foreground (glyphs / box drawing / underlines) is always opaque, even
	 * when fg was swapped with the translucent default background
	 * (reverse video, selection, cursor).  Only the background may be
	 * see-through.
	 */
	if (fg->color.alpha != 0xffff) {
		opaquefg = *fg;
		opaquefg.color.alpha = 0xffff;
		setpixel(&opaquefg);
		fg = &opaquefg;
	}
	#if BOXDRAW_PATCH
	if (base.mode & ATTR_BOXDRAW) {
		drawboxes(winx, winy, width / len, win.ch, fg, bg, specs, len);
		adddamage(winx, winy, width, win.ch);
	} else {
	#endif // BOXDRAW_PATCH
	/* Render the glyphs, clipped so that they stay within their line. */
	#if WIDE_GLYPHS_PATCH
	drawglyphs(fg, specs, len, 0, winy, win.w, win.ch);
	adddamage(0, winy, win.w, win.ch);
	#else
	drawglyphs(fg, specs, len, winx, winy, width, win.ch);
	#endif // WIDE_GLYPHS_PATCH

	#if BOXDRAW_PATCH
	}
	#endif // BOXDRAW_PATCH

	/* Render underline and strikethrough. */
	if (base.mode & ATTR_UNDERLINE) {
		#if UNDERCURL_PATCH
		// Underline Color
		const int widthThreshold  = 28; // +1 width every widthThreshold px of font
		int wlw = (win.ch / widthThreshold) + 1; // Wave Line Width
		Color linecolor;
		if (UL_CTYPE(base.ul) != UC_NONE &&
			!(base.mode & ATTR_BLINK && win.mode & MODE_BLINK) &&
			!(base.mode & ATTR_INVISIBLE)
		) {
			// Special color for underline
			if (UL_CTYPE(base.ul) == UC_INDEX) {
				linecolor = dc.col[UL_RGB(base.ul) & 0xff];
			} else {
				linecolor.color.red = ((UL_RGB(base.ul) >> 16) & 0xff) * 257;
				linecolor.color.green = ((UL_RGB(base.ul) >> 8) & 0xff) * 257;
				linecolor.color.blue = (UL_RGB(base.ul) & 0xff) * 257;
			}
		} else {
			// Foreground color for underline
			linecolor = *fg;
		}
		linecolor.color.alpha = 0xffff;
		setpixel(&linecolor);

		// Underline Style
		if (UL_STYLE(base.ul) != 3) {
			drawrect(&linecolor, winx,
				winy + dc.font.ascent * chscale + 1, width, wlw);
		} else {
			int ww = win.cw;//width;
			int wh = dc.font.descent - wlw/2 - 1;//r.height/7;
			int wx = winx;
			int wy = winy + win.ch - dc.font.descent;
			#if VERTCENTER_PATCH
			wy -= win.cyo;
			#endif // VERTCENTER_PATCH

#if UNDERCURL_STYLE == UNDERCURL_CURLY
			// Draw waves
			int i = 0;
			resetclip();
			vec_save(xw.draw);
			vec_set_operator(xw.draw, VEC_OPERATOR_OVER);
			setsourceraw(&linecolor);
			vec_set_line_width(xw.draw, wlw);
			vec_set_antialias(xw.draw, VEC_ANTIALIAS_DEFAULT);
			vec_new_path(xw.draw);
			for (i = 0; i < charlen-1; i++) {
				/* arc(x, y, w, h, a1, a2): X arcs measured counter clockwise from 3 o'clock */
				vec_save(xw.draw);
				vec_translate(xw.draw, wx + win.cw * i + ww / 4 + win.cw / 4.0, wy + wh / 2.0);
				vec_scale(xw.draw, win.cw / 4.0, MAX(wh, 1) / 2.0);
				vec_new_sub_path(xw.draw);
				vec_arc_negative(xw.draw, 0, 0, 1, 0, -M_PI);
				vec_restore(xw.draw);
				vec_save(xw.draw);
				vec_translate(xw.draw, wx + win.cw * i + ww * 0.75 + win.cw / 4.0, wy + wh / 2.0);
				vec_scale(xw.draw, win.cw / 4.0, MAX(wh, 1) / 2.0);
				vec_new_sub_path(xw.draw);
				vec_arc_negative(xw.draw, 0, 0, 1, -M_PI, -2 * M_PI);
				vec_restore(xw.draw);
			}
			// Last wave
			vec_save(xw.draw);
			vec_translate(xw.draw, wx + ww * i + ww / 4 + ww / 4.0, wy + wh / 2.0);
			vec_scale(xw.draw, ww / 4.0, MAX(wh, 1) / 2.0);
			vec_new_sub_path(xw.draw);
			vec_arc_negative(xw.draw, 0, 0, 1, 0, -M_PI);
			vec_restore(xw.draw);
			// Last wave tail
			vec_save(xw.draw);
			vec_translate(xw.draw, wx + ww * i + ww * 0.75 + ceil(ww / 2.) / 2.0, wy + wh / 2.0);
			vec_scale(xw.draw, ceil(ww / 2.) / 2.0, MAX(wh, 1) / 2.0);
			vec_new_sub_path(xw.draw);
			vec_arc_negative(xw.draw, 0, 0, 1, -M_PI, -1.5 * M_PI);
			vec_restore(xw.draw);
			// First wave tail
			vec_save(xw.draw);
			vec_translate(xw.draw, wx - ww/4 - 1 + ceil(ww / 2.) / 2.0, wy + wh / 2.0);
			vec_scale(xw.draw, ceil(ww / 2.) / 2.0, MAX(wh, 1) / 2.0);
			vec_new_sub_path(xw.draw);
			vec_arc_negative(xw.draw, 0, 0, 1, -1.5 * M_PI, -2 * M_PI);
			vec_restore(xw.draw);
			vec_stroke(xw.draw);
			vec_restore(xw.draw);
			adddamage(MAX(0, winx - 1), wy - wlw, width + 1, wh + 2 * wlw);
#elif UNDERCURL_STYLE == UNDERCURL_SPIKY
			// Make the underline corridor larger
			/*
			wy -= wh;
			*/
			wh = MAX(wh, 1);
			wh *= 2;

			// Set the angle of the slope to 45°
			ww = wh;

			// Position of wave is independent of word, it's absolute
			wx = (wx / (ww/2)) * (ww/2);

			int marginStart = winx - wx;

			// Calculate number of points with floating precision
			float n = width;					// Width of word in pixels
			n = (n / ww) * 2;					// Number of slopes (/ or \)
			n += 2;								// Add two last points
			int npoints = n;					// Convert to int

			// Total length of underline
			float waveLength = 0;

			if (npoints >= 3) {
				// We add an aditional slot in case we use a bonus point
				UPoint *points = xmalloc(sizeof(UPoint) * (npoints + 1));

				// First point (Starts with the word bounds)
				points[0] = (UPoint) {
					.x = wx + marginStart,
					.y = (isSlopeRising(wx, 0, ww))
						? (wy - marginStart + ww/2.f)
						: (wy + marginStart)
				};

				// Second point (Goes back to the absolute point coordinates)
				points[1] = (UPoint) {
					.x = (ww/2.f) - marginStart,
					.y = (isSlopeRising(wx, 1, ww))
						? (ww/2.f - marginStart)
						: (-ww/2.f + marginStart)
				};
				waveLength += (ww/2.f) - marginStart;

				// The rest of the points
				for (int i = 2; i < npoints-1; i++) {
					points[i] = (UPoint) {
						.x = ww/2,
						.y = (isSlopeRising(wx, i, ww))
							? wh/2
							: -wh/2
					};
					waveLength += ww/2;
				}

				// Last point
				points[npoints-1] = (UPoint) {
					.x = ww/2,
					.y = (isSlopeRising(wx, npoints-1, ww))
						? wh/2
						: -wh/2
				};
				waveLength += ww/2;

				// End
				if (waveLength < width) { // Add a bonus point?
					int marginEnd = width - waveLength;
					points[npoints] = (UPoint) {
						.x = marginEnd,
						.y = (isSlopeRising(wx, npoints, ww))
							? (marginEnd)
							: (-marginEnd)
					};

					npoints++;
				} else if (waveLength > width) { // Is last point too far?
					int marginEnd = waveLength - width;
					points[npoints-1].x -= marginEnd;
					if (isSlopeRising(wx, npoints-1, ww))
						points[npoints-1].y -= (marginEnd);
					else
						points[npoints-1].y += (marginEnd);
				}

				// Draw the lines
				resetclip();
				vec_save(xw.draw);
				vec_rectangle(xw.draw, winx, winy, width, win.ch);
				vec_clip(xw.draw);
				drawlines(&linecolor, wlw, points, npoints, 1);

				// Draw a second underline with an offset of 1 pixel
				if ( ((win.ch / (widthThreshold/2)) % 2)) {
					points[0].x++;

					drawlines(&linecolor, wlw, points, npoints, 1);
				}
				vec_restore(xw.draw);
				adddamage(winx, winy, width, win.ch);

				// Free resources
				free(points);
			}
#else // UNDERCURL_CAPPED
			// Cap is half of wave width
			float capRatio = 0.5f;

			// Make the underline corridor larger
			wh = MAX(wh, 1);
			wh *= 2;

			// Set the angle of the slope to 45°
			ww = wh;
			ww *= 1 + capRatio; // Add a bit of width for the cap

			// Position of wave is independent of word, it's absolute
			wx = (wx / ww) * ww;

			float marginStart;
			switch(getSlope(winx, 0, ww)) {
				case UNDERCURL_SLOPE_ASCENDING:
					marginStart = winx - wx;
					break;
				case UNDERCURL_SLOPE_TOP_CAP:
					marginStart = winx - (wx + (ww * (2.f/6.f)));
					break;
				case UNDERCURL_SLOPE_DESCENDING:
					marginStart = winx - (wx + (ww * (3.f/6.f)));
					break;
				case UNDERCURL_SLOPE_BOTTOM_CAP:
					marginStart = winx - (wx + (ww * (5.f/6.f)));
					break;
			}

			// Calculate number of points with floating precision
			float n = width;					// Width of word in pixels
												//					   ._.
			n = (n / ww) * 4;					// Number of points (./   \.)
			n += 2;								// Add two last points
			int npoints = n;					// Convert to int

			// Position of the pen to draw the lines
			float penX = 0;
			float penY = 0;

			if (npoints >= 3) {
				UPoint *points = xmalloc(sizeof(UPoint) * (npoints + 1));

				// First point (Starts with the word bounds)
				penX = winx;
				switch (getSlope(winx, 0, ww)) {
					case UNDERCURL_SLOPE_ASCENDING:
						penY = wy + wh/2.f - marginStart;
						break;
					case UNDERCURL_SLOPE_TOP_CAP:
						penY = wy;
						break;
					case UNDERCURL_SLOPE_DESCENDING:
						penY = wy + marginStart;
						break;
					case UNDERCURL_SLOPE_BOTTOM_CAP:
						penY = wy + wh/2.f;
						break;
				}
				points[0].x = penX;
				points[0].y = penY;

				// Second point (Goes back to the absolute point coordinates)
				switch (getSlope(winx, 1, ww)) {
					case UNDERCURL_SLOPE_ASCENDING:
						penX += ww * (1.f/6.f) - marginStart;
						penY += 0;
						break;
					case UNDERCURL_SLOPE_TOP_CAP:
						penX += ww * (2.f/6.f) - marginStart;
						penY += -wh/2.f + marginStart;
						break;
					case UNDERCURL_SLOPE_DESCENDING:
						penX += ww * (1.f/6.f) - marginStart;
						penY += 0;
						break;
					case UNDERCURL_SLOPE_BOTTOM_CAP:
						penX += ww * (2.f/6.f) - marginStart;
						penY += -marginStart + wh/2.f;
						break;
				}
				points[1].x = penX;
				points[1].y = penY;

				// The rest of the points
				for (int i = 2; i < npoints; i++) {
					switch (getSlope(winx, i, ww)) {
						case UNDERCURL_SLOPE_ASCENDING:
						case UNDERCURL_SLOPE_DESCENDING:
							penX += ww * (1.f/6.f);
							penY += 0;
							break;
						case UNDERCURL_SLOPE_TOP_CAP:
							penX += ww * (2.f/6.f);
							penY += -wh / 2.f;
							break;
						case UNDERCURL_SLOPE_BOTTOM_CAP:
							penX += ww * (2.f/6.f);
							penY += wh / 2.f;
							break;
					}
					points[i].x = penX;
					points[i].y = penY;
				}

				// End
				float waveLength = penX - winx;
				if (waveLength < width) { // Add a bonus point?
					int marginEnd = width - waveLength;
					penX += marginEnd;
					switch(getSlope(winx, npoints, ww)) {
						case UNDERCURL_SLOPE_ASCENDING:
						case UNDERCURL_SLOPE_DESCENDING:
							//penY += 0;
							break;
						case UNDERCURL_SLOPE_TOP_CAP:
							penY += -marginEnd;
							break;
						case UNDERCURL_SLOPE_BOTTOM_CAP:
							penY += marginEnd;
							break;
					}

					points[npoints].x = penX;
					points[npoints].y = penY;

					npoints++;
				} else if (waveLength > width) { // Is last point too far?
					int marginEnd = waveLength - width;
					points[npoints-1].x -= marginEnd;
					switch(getSlope(winx, npoints-1, ww)) {
						case UNDERCURL_SLOPE_TOP_CAP:
							points[npoints-1].y += marginEnd;
							break;
						case UNDERCURL_SLOPE_BOTTOM_CAP:
							points[npoints-1].y -= marginEnd;
							break;
						default:
							break;
					}
				}

				// Draw the lines
				resetclip();
				vec_save(xw.draw);
				vec_rectangle(xw.draw, winx, winy, width, win.ch);
				vec_clip(xw.draw);
				drawlines(&linecolor, wlw, points, npoints, 0);

				// Draw a second underline with an offset of 1 pixel
				if ( ((win.ch / (widthThreshold/2)) % 2)) {
					for (int i = 0; i < npoints; i++)
						points[i].x++;

					drawlines(&linecolor, wlw, points, npoints, 0);
				}
				vec_restore(xw.draw);
				adddamage(winx, winy, width, win.ch);

				// Free resources
				free(points);
			}
#endif
		}
		#elif VERTCENTER_PATCH
		drawrect(fg, winx, winy + win.cyo + dc.font.ascent * chscale + 1,
				width, 1);
		#else
		drawrect(fg, winx, winy + dc.font.ascent * chscale + 1,
				width, 1);
		#endif // UNDERCURL_PATCH | VERTCENTER_PATCH
	}

	if (base.mode & ATTR_STRUCK) {
		#if VERTCENTER_PATCH
		drawrect(fg, winx, winy + win.cyo + 2 * dc.font.ascent * chscale / 3,
				width, 1);
		#else
		drawrect(fg, winx, winy + 2 * dc.font.ascent * chscale / 3,
				width, 1);
		#endif // VERTCENTER_PATCH
	}
	#if WIDE_GLYPHS_PATCH
	}
	#endif // WIDE_GLYPHS_PATCH

	#if OPENURLONCLICK_PATCH
	/* underline url (openurlonclick patch) */
	if (url_draw && y >= url_y1 && y <= url_y2) {
		int x1 = (y == url_y1) ? url_x1 : 0;
		int x2 = (y == url_y2) ? MIN(url_x2, term.col-1) : url_maxcol;
		if (x + charlen > x1 && x <= x2) {
			int xu = MAX(x, x1);
			int wu = (x2 - xu + 1) * win.cw;
			#if ANYSIZE_PATCH
			xu = win.hborderpx + xu * win.cw;
			#else
			xu = borderpx + xu * win.cw;
			#endif // ANYSIZE_PATCH
			#if VERTCENTER_PATCH
			drawrect(fg, xu, winy + win.cyo + dc.font.ascent * chscale + 2, wu, 1);
			#else
			drawrect(fg, xu, winy + dc.font.ascent * chscale + 2, wu, 1);
			#endif // VERTCENTER_PATCH
			url_draw = (y != url_y2 || x + charlen <= x2);
		}
	}
	#endif // OPENURLONCLICK_PATCH
}

void
xdrawglyph(Glyph g, int x, int y)
{
	int numspecs;
	GlyphFontSpec *specs = xw.specbuf;

	#if LIGATURES_PATCH
	if (curbuf && restoredrows && BETWEEN(y, 0, restoredrowcap - 1))
		restoredrows[y] = NULL;
	#elif KITTY_GRAPHICS_PATCH
	if (curbuf && kgr_restoredrows && BETWEEN(y, 0, kgr_restoredrowcap - 1))
		kgr_restoredrows[y] = NULL;
	#endif
	numspecs = xmakeglyphfontspecs(specs, &g, 1, x, y);
	xdrawglyphfontspecs(specs, g, numspecs, x, y
		#if WIDE_GLYPHS_PATCH
		,DRAW_BG | DRAW_FG
		#endif // WIDE_GLYPHS_PATCH
		#if LIGATURES_PATCH
		,(g.mode & ATTR_WIDE) ? 2 : 1
		#endif // LIGATURES_PATCH
	);
}

static void
#if LIGATURES_PATCH
drawcursor(int cx, int cy, Glyph g, int ox, int oy, Glyph og, Line line, int len)
#else
drawcursor(int cx, int cy, Glyph g, int ox, int oy, Glyph og)
#endif // LIGATURES_PATCH
{
	Color drawcol;

	#if LIGATURES_PATCH
	/* Restore ligatures only when this frame has not already drawn this line.
	 * Compare the source too: keyboard selection may draw a history line. */
	if (!curbuf || !restoredrows || !BETWEEN(oy, 0, restoredrowcap - 1) ||
	    restoredrows[oy] != line || len != term.col)
		xdrawline(line, 0, oy, len);
	#else
	/* A glyph may extend into its neighbour even without shaping. Restoring
	 * just the cursor cell can erase that neighbour or blend it twice. */
	#if REFLOW_PATCH || SCROLLBACK_PATCH
	Line oline = TLINE(oy);
	#else
	Line oline = term.line[oy];
	#endif
	#if KITTY_GRAPHICS_PATCH
	if (!curbuf || !kgr_restoredrows || !BETWEEN(oy, 0, kgr_restoredrowcap - 1) ||
	    kgr_restoredrows[oy] != oline)
	#endif
		xdrawline(oline, 0, oy, term.col);
	#endif // LIGATURES_PATCH

	#if HIDE_TERMINAL_CURSOR_PATCH
	if (IS_SET(MODE_HIDE) || !IS_SET(MODE_FOCUSED))
		return;
	#else
	if (IS_SET(MODE_HIDE))
		return;
	#endif // HIDE_TERMINAL_CURSOR_PATCH

	#if LIGATURES_PATCH
	if (curbuf && restoredrows && BETWEEN(cy, 0, restoredrowcap - 1))
		restoredrows[cy] = NULL;
	#elif KITTY_GRAPHICS_PATCH
	if (curbuf && kgr_restoredrows && BETWEEN(cy, 0, kgr_restoredrowcap - 1))
		kgr_restoredrows[cy] = NULL;
	#endif

	/*
	 * Select the right color for the right mode.
	 */
	g.mode &= ATTR_BOLD|ATTR_ITALIC|ATTR_UNDERLINE|ATTR_STRUCK|ATTR_WIDE
	#if BOXDRAW_PATCH
	|ATTR_BOXDRAW
	#endif // BOXDRAW_PATCH
	#if DYNAMIC_CURSOR_COLOR_PATCH
	|ATTR_REVERSE
	#endif // DYNAMIC_CURSOR_COLOR_PATCH
	#if KITTY_GRAPHICS_PATCH
	|ATTR_KITTY_PLACEHOLDER
	#endif // KITTY_GRAPHICS_PATCH
	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	|ATTR_HIGHLIGHT
	#endif // KEYBOARDSELECT_PATCH
	;

	if (IS_SET(MODE_REVERSE)) {
		g.mode |= ATTR_REVERSE;
		g.bg = defaultfg;
		#if SELECTION_COLORS_PATCH
		g.fg = defaultcs;
		drawcol = dc.col[defaultrcs];
		#else
		if (selected(cx, cy)) {
			drawcol = dc.col[defaultcs];
			g.fg = defaultrcs;
		} else {
			drawcol = dc.col[defaultrcs];
			g.fg = defaultcs;
		}
		#endif // SELECTION_COLORS_PATCH
	} else {
		#if SELECTION_COLORS_PATCH && !DYNAMIC_CURSOR_COLOR_PATCH
		g.fg = defaultbg;
		g.bg = defaultcs;
		drawcol = dc.col[defaultcs];
		#else
		if (selected(cx, cy)) {
			#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
			g.mode &= ~(ATTR_REVERSE | ATTR_HIGHLIGHT);
			#elif DYNAMIC_CURSOR_COLOR_PATCH
			g.mode &= ~ATTR_REVERSE;
			#endif // DYNAMIC_CURSOR_COLOR_PATCH
			g.fg = defaultfg;
			g.bg = defaultrcs;
		} else {
			#if DYNAMIC_CURSOR_COLOR_PATCH
			#if KITTY_GRAPHICS_PATCH
			if (g.mode & ATTR_KITTY_PLACEHOLDER) {
				g.fg = defaultbg;
				g.bg = defaultcs;
			} else
			#endif // KITTY_GRAPHICS_PATCH
			{
				unsigned int tmpcol = g.bg;
				g.bg = g.fg;
				g.fg = tmpcol;
			}
			#else
			g.fg = defaultbg;
			g.bg = defaultcs;
			#endif // DYNAMIC_CURSOR_COLOR_PATCH
		}

		#if DYNAMIC_CURSOR_COLOR_PATCH
		if (IS_TRUECOL(g.bg)) {
			drawcol.color.alpha = 0xffff;
			drawcol.color.red = TRUERED(g.bg);
			drawcol.color.green = TRUEGREEN(g.bg);
			drawcol.color.blue = TRUEBLUE(g.bg);
			setpixel(&drawcol);
		} else
			drawcol = dc.col[g.bg];
		#else
		drawcol = dc.col[g.bg];
		#endif // DYNAMIC_CURSOR_COLOR_PATCH
		#endif // SELECTION_COLORS_PATCH
	}

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (g.mode & ATTR_HIGHLIGHT)
		g.mode ^= ATTR_REVERSE;
	#endif // KEYBOARDSELECT_PATCH

	#if CURSOR_TRAIL_PATCH
	struct timespec trailnow;
	clock_gettime(CLOCK_MONOTONIC, &trailnow);
	trailupdate(cx, cy, g, drawcol, &trailnow);
	#endif

	/* draw the new one */
	if (IS_SET(MODE_FOCUSED)) {
		switch (win.cursor) {
		#if !BLINKING_CURSOR_PATCH
		case 7: /* st extension */
			g.u = 0x2603; /* snowman (U+2603) */
			/* FALLTHROUGH */
		#endif // BLINKING_CURSOR_PATCH
		case 0: /* Blinking block */
		case 1: /* Blinking block (default) */
			#if BLINKING_CURSOR_PATCH
			if (IS_SET(MODE_BLINK))
				break;
			/* FALLTHROUGH */
			#endif // BLINKING_CURSOR_PATCH
		case 2: /* Steady block */
			xdrawglyph(g, cx, cy);
			break;
		case 3: /* Blinking underline */
			#if BLINKING_CURSOR_PATCH
			if (IS_SET(MODE_BLINK))
				break;
			/* FALLTHROUGH */
			#endif // BLINKING_CURSOR_PATCH
		case 4: /* Steady underline */
			#if ANYSIZE_PATCH
			drawrect(&drawcol,
					win.hborderpx + cx * win.cw,
					win.vborderpx + (cy + 1) * win.ch - \
						cursorthickness,
					win.cw, cursorthickness);
			#else
			drawrect(&drawcol,
					borderpx + cx * win.cw,
					borderpx + (cy + 1) * win.ch - \
						cursorthickness,
					win.cw, cursorthickness);
			#endif // ANYSIZE_PATCH
			break;
		case 5: /* Blinking bar */
			#if BLINKING_CURSOR_PATCH
			if (IS_SET(MODE_BLINK))
				break;
			/* FALLTHROUGH */
			#endif // BLINKING_CURSOR_PATCH
		case 6: /* Steady bar */
			drawrect(&drawcol,
					#if ANYSIZE_PATCH
					win.hborderpx + cx * win.cw,
					win.vborderpx + cy * win.ch,
					#else
					borderpx + cx * win.cw,
					borderpx + cy * win.ch,
					#endif // ANYSIZE_PATCH
					cursorthickness, win.ch);
			break;
		#if BLINKING_CURSOR_PATCH
		case 7: /* Blinking st cursor */
			if (IS_SET(MODE_BLINK))
				break;
			/* FALLTHROUGH */
		case 8: /* Steady st cursor */
			g.u = stcursor;
			xdrawglyph(g, cx, cy);
			break;
		#endif // BLINKING_CURSOR_PATCH
		}
	} else {
		#if ANYSIZE_PATCH
		int bx = win.hborderpx + cx * win.cw, by = win.vborderpx + cy * win.ch;
		#else
		int bx = borderpx + cx * win.cw, by = borderpx + cy * win.ch;
		#endif // ANYSIZE_PATCH
		drawrect(&drawcol, bx, by, win.cw - 1, 1);
		drawrect(&drawcol, bx, by, 1, win.ch - 1);
		drawrect(&drawcol, bx + win.cw - 1, by, 1, win.ch - 1);
		drawrect(&drawcol, bx, by + win.ch - 1, win.cw, 1);
	}
}

void
#if LIGATURES_PATCH
xdrawcursor(int cx, int cy, Glyph g, int ox, int oy, Glyph og, Line line, int len)
#else
xdrawcursor(int cx, int cy, Glyph g, int ox, int oy, Glyph og)
#endif // LIGATURES_PATCH
{
	#if LIGATURES_PATCH
	drawcursor(cx, cy, g, ox, oy, og, line, len);
	#else
	drawcursor(cx, cy, g, ox, oy, og);
	#endif // LIGATURES_PATCH
	/* input method preedit text overlays the cursor cell */
	drawpreedit(cx, cy);
}

#if KITTY_MULTI_CURSOR_PATCH
static void
mc_resolve_color(uint32_t idx, Color *out)
{
	if (IS_TRUECOL(idx)) {
		out->color.red   = (unsigned short)(((idx >> 16) & 0xff) * 257);
		out->color.green = (unsigned short)(((idx >> 8) & 0xff) * 257);
		out->color.blue  = (unsigned short)((idx & 0xff) * 257);
	} else if (idx < dc.collen) {
		*out = dc.col[idx];
	} else {
		*out = dc.col[defaultcs];
	}
	out->color.alpha = 0xffff;
	setpixel(out);
}

static uint8_t
mc_effective_shape(uint8_t sh)
{
	if (sh != MC_FOLLOW)
		return sh;
	switch (win.cursor) {
	case 3:
	case 4:
		return MC_UNDERLINE;
	case 5:
	case 6:
		return MC_BEAM;
	default:
		return MC_BLOCK;
	}
}

void
xdrawmulticursors(int cx, int cy)
{
	MultiCursorColor tc, cc;
	uint32_t main_cs, main_text;
	int y, x;

	if (!tmc_has_cursors())
		return;
	#if BLINKING_CURSOR_PATCH
	if ((win.cursor == 0 || win.cursor == 1 || win.cursor == 3 ||
	     win.cursor == 5 || win.cursor == 7) && IS_SET(MODE_BLINK))
		return;
	#endif // BLINKING_CURSOR_PATCH

	tc = tmc_text_color();
	cc = tmc_cursor_color();

	if (IS_SET(MODE_REVERSE)) {
		main_cs = defaultrcs;
		main_text = defaultcs;
	} else {
		#if DYNAMIC_CURSOR_COLOR_PATCH
		if (BETWEEN(cx, 0, term.col - 1) && BETWEEN(cy, 0, term.row - 1)) {
			main_cs = term.line[cy][cx].fg;
			main_text = term.line[cy][cx].bg;
		} else {
			main_cs = defaultcs;
			main_text = defaultbg;
		}
		#else
		main_cs = defaultcs;
		main_text = defaultbg;
		#endif // DYNAMIC_CURSOR_COLOR_PATCH
	}

	for (y = 0; y < term.row; y++) {
		if (!tmc_row_has_cursors(y))
			continue;
		for (x = 0; x < term.col; x++) {
			uint8_t sh = tmc_cell_shape(x, y);
			int gx = x;
			Glyph orig, g;
			uint32_t cell_fg, cell_bg, cs_col, tx_col;
			Color drawcol;
			int bx, by, cw, rev;

			if (!sh)
				continue;
			orig = term.line[y][x];
			if ((orig.mode & ATTR_WDUMMY) && x > 0) {
				if (tmc_cell_shape(x - 1, y) != MC_NONE)
					continue;
				gx = x - 1;
				orig = term.line[y][gx];
			}
			/* Skip only when the main cursor itself is visible at this cell. */
			if (!IS_SET(MODE_HIDE) && gx == cx && y == cy)
				continue;

			cell_fg = orig.fg;
			cell_bg = orig.bg;
			#if !BOLD_IS_NOT_BRIGHT_PATCH
			if ((orig.mode & ATTR_BOLD_FAINT) == ATTR_BOLD && BETWEEN(cell_fg, 0, 7))
				cell_fg += 8;
			#endif // BOLD_IS_NOT_BRIGHT_PATCH
			rev = (orig.mode & ATTR_REVERSE) != 0;
			if (IS_SET(MODE_REVERSE))
				rev = !rev;
			if (selected(gx, y)) {
				#if SELECTION_COLORS_PATCH
				cell_fg = selectionfg;
				cell_bg = selectionbg;
				#else
				rev = !rev;
				#endif // SELECTION_COLORS_PATCH
			}
			if (rev) {
				uint32_t tmp = cell_fg;
				cell_fg = cell_bg;
				cell_bg = tmp;
			}

			if (cc.space == MC_COLOR_SPECIAL) {
				cs_col = cell_fg;
				tx_col = cell_bg;
			} else {
				switch (cc.space) {
				case MC_COLOR_RGB:
					cs_col = TRUECOLOR(cc.r, cc.g, cc.b);
					break;
				case MC_COLOR_INDEX:
					cs_col = cc.idx;
					break;
				default:
					cs_col = main_cs;
					break;
				}
				switch (tc.space) {
				case MC_COLOR_SPECIAL:
					tx_col = cell_bg;
					break;
				case MC_COLOR_RGB:
					tx_col = TRUECOLOR(tc.r, tc.g, tc.b);
					break;
				case MC_COLOR_INDEX:
					tx_col = tc.idx;
					break;
				default:
					tx_col = main_text;
					break;
				}
			}

			/* Keep block cursor background opaque even when ALPHA_PATCH is enabled. */
			if (cs_col == defaultbg) {
				Color bgc = dc.col[defaultbg];
				cs_col = TRUECOLOR((bgc.color.red >> 8) & 0xff,
				                   (bgc.color.green >> 8) & 0xff,
				                   (bgc.color.blue >> 8) & 0xff);
			}
			mc_resolve_color(cs_col, &drawcol);

			g = orig;
			g.mode &= ATTR_BOLD|ATTR_ITALIC|ATTR_UNDERLINE|ATTR_STRUCK|ATTR_WIDE
			#if BOXDRAW_PATCH
				|ATTR_BOXDRAW
			#endif // BOXDRAW_PATCH
				;
			if (g.u == 0
			#if KITTY_GRAPHICS_PATCH
			    || (orig.mode & ATTR_KITTY_PLACEHOLDER)
			#endif // KITTY_GRAPHICS_PATCH
			)
				g.u = ' ';
			g.bg = cs_col;
			g.fg = tx_col;

			#if ANYSIZE_PATCH
			bx = win.hborderpx + gx * win.cw;
			by = win.vborderpx + y * win.ch;
			#else
			bx = borderpx + gx * win.cw;
			by = borderpx + y * win.ch;
			#endif // ANYSIZE_PATCH
			cw = (g.mode & ATTR_WIDE) ? 2 * win.cw : win.cw;

			#if LIGATURES_PATCH
			if (curbuf && restoredrows && BETWEEN(y, 0, restoredrowcap - 1))
				restoredrows[y] = NULL;
			#elif KITTY_GRAPHICS_PATCH
			if (curbuf && kgr_restoredrows && BETWEEN(y, 0, kgr_restoredrowcap - 1))
				kgr_restoredrows[y] = NULL;
			#endif // LIGATURES_PATCH

			if (IS_SET(MODE_FOCUSED)) {
				switch (mc_effective_shape(sh)) {
				case MC_BLOCK:
					xdrawglyph(g, gx, y);
					break;
				case MC_BEAM:
					drawrect(&drawcol, bx, by, cursorthickness, win.ch);
					break;
				case MC_UNDERLINE:
					drawrect(&drawcol, bx, by + win.ch - cursorthickness,
					         cw, cursorthickness);
					break;
				}
			} else {
				drawrect(&drawcol, bx, by, cw - 1, 1);
				drawrect(&drawcol, bx, by, 1, win.ch - 1);
				drawrect(&drawcol, bx + cw - 1, by, 1, win.ch - 1);
				drawrect(&drawcol, bx, by + win.ch - 1, cw, 1);
			}
		}
	}
}
#endif // KITTY_MULTI_CURSOR_PATCH

void
xsetenv(void)
{
	/* there is no window id on wayland */
	unsetenv("WINDOWID");
}

void
xseticontitle(char *p)
{
	/* wayland has no separate icon title */
}

#if CSI_22_23_PATCH
void
xsettitle(char *p, int pop)
{
	free(titlestack[tstki]);
	if (pop) {
		titlestack[tstki] = NULL;
		tstki = (tstki - 1 + TITLESTACKSIZE) % TITLESTACKSIZE;
		p = titlestack[tstki] ? titlestack[tstki] : opt_title;
	} else if (p && p[0] != '\0') {
		titlestack[tstki] = xstrdup(p);
	} else {
		titlestack[tstki] = NULL;
		p = opt_title;
	}

	if (xw.toplevel)
		xdg_toplevel_set_title(xw.toplevel, p);
}

void
xpushtitle(void)
{
	int tstkin = (tstki + 1) % TITLESTACKSIZE;

	free(titlestack[tstkin]);
	titlestack[tstkin] = titlestack[tstki] ? xstrdup(titlestack[tstki]) : NULL;
	tstki = tstkin;
}

void
xfreetitlestack(void)
{
	for (int i = 0; i < LEN(titlestack); i++) {
		free(titlestack[i]);
		titlestack[i] = NULL;
	}
}
#else
void
xsettitle(char *p)
{
	DEFAULT(p, opt_title);

	if (p[0] == '\0')
		p = opt_title;

	if (xw.toplevel)
		xdg_toplevel_set_title(xw.toplevel, p);
}
#endif // CSI_22_23_PATCH

/*
 * Everything the cursor painted over the text depends on, as it was in the
 * last committed frame.  Most wakeups change nothing on screen - pointer
 * motion, key releases, modifier keys, tty input without a visible effect -
 * and a frame that would paint the same picture again is neither drawn nor
 * committed.
 */
static struct {
	int valid;
	int x, y, scr, mode, cursor, selected;
	#if KITTY_MULTI_CURSOR_PATCH
	uint32_t mc_gen;
	#endif // KITTY_MULTI_CURSOR_PATCH
	Glyph g;
} drawn;

static int
framechanged(void)
{
	int same, y;

	same = drawn.valid && !forcedraw && !presentpending && lastbuf &&
		lastbuf->width == win.w && lastbuf->height == win.h;
	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	same = same && !IS_SET(MODE_KBDSELECT); /* it has a cursor of its own */
	#endif // KEYBOARDSELECT_PATCH
	#if CURSOR_TRAIL_PATCH
	same = same && !trailneedsframe();
	#endif
	#if KITTY_MULTI_CURSOR_PATCH
	same = same && drawn.mc_gen == tmc_generation();
	#endif // KITTY_MULTI_CURSOR_PATCH
	for (y = 0; same && y < term.row; y++)
		same = !term.dirty[y];

	drawn.valid = 0;
	if (!BETWEEN(term.c.x, 0, term.col - 1) || !BETWEEN(term.c.y, 0, term.row - 1))
		return 1;
	y = 0;
	#if SCROLLBACK_PATCH || REFLOW_PATCH
	y = term.scr;
	#endif // SCROLLBACK_PATCH | REFLOW_PATCH
	same = same && drawn.x == term.c.x && drawn.y == term.c.y && drawn.scr == y &&
		drawn.mode == win.mode && drawn.cursor == win.cursor &&
		drawn.selected == selected(term.c.x, term.c.y) &&
		!memcmp(&drawn.g, &term.line[term.c.y][term.c.x], sizeof(Glyph));
	drawn.x = term.c.x;
	drawn.y = term.c.y;
	drawn.scr = y;
	drawn.mode = win.mode;
	drawn.cursor = win.cursor;
	drawn.selected = selected(term.c.x, term.c.y);
	#if KITTY_MULTI_CURSOR_PATCH
	drawn.mc_gen = tmc_generation();
	#endif // KITTY_MULTI_CURSOR_PATCH
	drawn.g = term.line[term.c.y][term.c.x];
	drawn.valid = 1;
	return !same;
}

#if REFLOW_PATCH
/* Does the frame start from the picture the scrolls were recorded against? */
static int
scrollable(void)
{
	#if ANYSIZE_PATCH
	int top = win.vborderpx;
	#else
	int top = borderpx;
	#endif // ANYSIZE_PATCH

	#if KEYBOARDSELECT_PATCH
	if (IS_SET(MODE_KBDSELECT)) /* paints a cursor and bars of its own */
		return 0;
	#endif // KEYBOARDSELECT_PATCH
	#if KITTY_GRAPHICS_PATCH
	if (kgr_has_visible())
		return 0;
	#endif // KITTY_GRAPHICS_PATCH
	#if KITTY_MULTI_CURSOR_PATCH
	if (tmc_has_cursors())
		return 0;
	#endif // KITTY_MULTI_CURSOR_PATCH
	return lastbuf && lastbuf->width == win.w && lastbuf->height == win.h &&
		win.ch > 0 && top >= 0 && top + term.row * win.ch <= win.h;
}

/*
 * Scrolling leaves most lines of a region as they were painted, only on
 * other rows (tscrolldirt() in reflow.c).  Their pixels are moved within
 * the buffer and the lines that are new are drawn, instead of drawing the
 * whole region again: a full row costs about three times as much to draw
 * as to move.
 */
static void
scrollpixels(void)
{
	ShmBuffer *b = curbuf;
	const RowScroll *s, *t;
	unsigned char *base;
	size_t rowbytes = (size_t)win.ch * b->stride;
	int i, j, y, e, a, n, m, lo, hi, step, exact;
	#if ANYSIZE_PATCH
	int top = win.vborderpx;
	#else
	int top = borderpx;
	#endif // ANYSIZE_PATCH

	if (!term.nscrolls)
		return;
	if (!scrollable()) {
		/* draw the scrolled rows instead */
		for (i = 0; i < term.nscrolls; i++)
			for (y = term.scrolls[i].top; y <= term.scrolls[i].bot && y < term.row; y++)
				term.dirty[y] = 1;
		term.nscrolls = 0;
		return;
	}
	/* The cursor is painted over a line, it is not part of it: draw the
	 * line again where it is now. */
	if ((y = scrolledrow(term.ocy)) >= 0)
		term.dirty[y] = 1;

	base = (unsigned char *)pixman_image_get_data(b->pix);
	base += (size_t)top * b->stride;
	for (i = 0; i < term.nscrolls; i++) {
		s = &term.scrolls[i];
		m = abs(s->n);
		if (!m || m >= s->bot - s->top + 1)
			continue;
		/* term.dirty tells which rows are drawn anyway and need no pixels,
		 * unless a later scroll moves them on to a row that does */
		for (exact = 1, j = i + 1; j < term.nscrolls; j++) {
			t = &term.scrolls[j];
			if (t->top <= s->bot && s->top <= t->bot)
				exact = 0;
		}
		/* runs of rows y..e to fill, in the order that keeps their sources */
		lo = s->n > 0 ? s->top : s->top + m;
		hi = s->n > 0 ? s->bot - m : s->bot;
		step = s->n > 0 ? 1 : -1;
		for (y = step > 0 ? lo : hi; y >= lo && y <= hi; y = e + step) {
			e = y;
			if (exact && term.dirty[y])
				continue;
			while (e + step >= lo && e + step <= hi &&
			       !(exact && term.dirty[e + step]))
				e += step;
			a = MIN(y, e);
			n = abs(e - y) + 1;
			memmove(base + a * rowbytes, base + (a + s->n) * rowbytes, n * rowbytes);
			adddamage(0, top + a * win.ch, win.w, n * win.ch);
		}
	}
	term.nscrolls = 0;
}
#endif // REFLOW_PATCH

int
xstartdraw(void)
{
	struct timespec now;
	#if KITTY_MULTI_CURSOR_PATCH
	int prev_valid = drawn.valid, prev_mode = drawn.mode, prev_cursor = drawn.cursor;
	#endif // KITTY_MULTI_CURSOR_PATCH

	if (!IS_SET(MODE_VISIBLE))
		return 0;
	if (!framechanged())
		return 0;
	/* redraw() can also be called from the parser, outside run(). */
	if (framecb) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (framewait(&now) >= 0) {
			drawn.valid = 0;
			presentpending = 1;
			return 0;
		}
	}
	if (!startframe()) {
		drawn.valid = 0; /* not painted after all */
		return 0;
	}
	#if CURSOR_TRAIL_PATCH
	trailprepare();
	#endif
	#if KITTY_MULTI_CURSOR_PATCH
	if (tmc_has_cursors() && (!prev_valid || prev_mode != win.mode || prev_cursor != win.cursor))
		tmc_dirty_rows();
	#endif // KITTY_MULTI_CURSOR_PATCH
	/* The preedit is painted over a line as well, and only the cell of the
	 * old cursor is restored unless ligatures have the whole line drawn. */
	if (ime.row >= 0)
		ime_dirtyrow(scrolledrow(ime.row));
	#if REFLOW_PATCH
	scrollpixels();
	#endif // REFLOW_PATCH
	return 1;
}

#if LIGATURES_PATCH && WIDE_GLYPHS_PATCH
static void
drawline(Line line, int x1, int y1, int x2)
{
	int i, j, x, ox, numspecs;
	Glyph new;
	GlyphFontSeq *seq = xw.specseq;
	GlyphFontSpec *specs = xw.specbuf;

	/* Draw line in 2 passes: background and foreground. This way wide glyphs
	   won't get truncated (#223) */

	/* background */
	i = j = ox = 0;
	for (x = x1; x < x2; x++) {
		new = line[x];
		if (new.mode & ATTR_WDUMMY)
			continue;
		if (selected(x, y1))
			#if SELECTION_COLORS_PATCH
			new.mode |= ATTR_SELECTED;
			#else
			new.mode ^= ATTR_REVERSE;
			#endif // SELECTION_COLORS_PATCH
		if ((i > 0) && ATTRCMP(seq[j].base, new)) {
			numspecs = xmakeglyphfontspecs(specs, &line[ox], x - ox, ox, y1);
			xdrawglyphfontspecs(specs, seq[j].base, numspecs, ox, y1, DRAW_BG, x - ox);
			seq[j].charlen = x - ox;
			seq[j++].numspecs = numspecs;
			specs += numspecs;
			i = 0;
		}
		if (i == 0) {
			ox = x;
			seq[j].ox= ox;
			seq[j].base = new;
		}
		i++;
	}
	if (i > 0) {
		numspecs = xmakeglyphfontspecs(specs, &line[ox], x2 - ox, ox, y1);
		xdrawglyphfontspecs(specs, seq[j].base, numspecs, ox, y1, DRAW_BG, x2 - ox);
		seq[j].charlen = x2 - ox;
		seq[j++].numspecs = numspecs;
	}

	/* foreground */
	specs = xw.specbuf;
	for (i = 0; i < j; i++) {
		xdrawglyphfontspecs(specs, seq[i].base, seq[i].numspecs, seq[i].ox, y1, DRAW_FG, seq[i].charlen);
		specs += seq[i].numspecs;
	}

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	kbds_drawstatusbar(y1);
	#endif // KEYBOARDSELECT_PATCH
}
#elif LIGATURES_PATCH
static void
drawline(Line line, int x1, int y1, int x2)
{
	int i, x, ox, numspecs;
	Glyph base, new;

	GlyphFontSpec *specs = xw.specbuf;

	i = ox = 0;
	for (x = x1; x < x2; x++) {
		new = line[x];
		if (new.mode & ATTR_WDUMMY)
			continue;
		if (selected(x, y1))
			#if SELECTION_COLORS_PATCH
			new.mode |= ATTR_SELECTED;
			#else
			new.mode ^= ATTR_REVERSE;
			#endif // SELECTION_COLORS_PATCH
		if ((i > 0) && ATTRCMP(base, new)) {
			numspecs = xmakeglyphfontspecs(specs, &line[ox], x - ox, ox, y1);
			xdrawglyphfontspecs(specs, base, numspecs, ox, y1, x - ox);
			i = 0;
		}
		if (i == 0) {
			ox = x;
			base = new;
		}
		i++;
	}
	if (i > 0) {
		numspecs = xmakeglyphfontspecs(specs, &line[ox], x2 - ox, ox, y1);
		xdrawglyphfontspecs(specs, base, numspecs, ox, y1, x2 - ox);
	}

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	kbds_drawstatusbar(y1);
	#endif // KEYBOARDSELECT_PATCH
}
#elif WIDE_GLYPHS_PATCH
static void
drawline(Line line, int x1, int y1, int x2)
{
	int i, x, ox, numspecs, numspecs_cached;
	Glyph base, new;
	GlyphFontSpec *specs;

	numspecs_cached = xmakeglyphfontspecs(xw.specbuf, &line[x1], x2 - x1, x1, y1);

	/* Draw line in 2 passes: background and foreground. This way wide glyphs
	   won't get truncated (#223) */
	for (int dmode = DRAW_BG; dmode <= DRAW_FG; dmode <<= 1) {
		specs = xw.specbuf;
		numspecs = numspecs_cached;
		i = ox = 0;
		for (x = x1; x < x2 && i < numspecs; x++) {
			new = line[x];
			if (new.mode & ATTR_WDUMMY)
				continue;
			if (selected(x, y1))
				#if SELECTION_COLORS_PATCH
				new.mode |= ATTR_SELECTED;
				#else
				new.mode ^= ATTR_REVERSE;
				#endif // SELECTION_COLORS_PATCH
			if (i > 0 && ATTRCMP(base, new)) {
				xdrawglyphfontspecs(specs, base, i, ox, y1, dmode);
				specs += i;
				numspecs -= i;
				i = 0;
			}
			if (i == 0) {
				ox = x;
				base = new;
			}
			i++;
		}
		if (i > 0)
			xdrawglyphfontspecs(specs, base, i, ox, y1, dmode);
	}

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	kbds_drawstatusbar(y1);
	#endif // KEYBOARDSELECT_PATCH
}
#else // !WIDE_GLYPHS_PATCH and !LIGATURES_PATCH
static void
drawline(Line line, int x1, int y1, int x2)
{
	int i, x, ox, numspecs;
	Glyph base, new;

	GlyphFontSpec *specs = xw.specbuf;

	numspecs = xmakeglyphfontspecs(specs, &line[x1], x2 - x1, x1, y1);
	i = ox = 0;
	for (x = x1; x < x2 && i < numspecs; x++) {
		new = line[x];
		if (new.mode & ATTR_WDUMMY)
			continue;
		if (selected(x, y1))
			#if SELECTION_COLORS_PATCH
			new.mode |= ATTR_SELECTED;
			#else
			new.mode ^= ATTR_REVERSE;
			#endif // SELECTION_COLORS_PATCH
		if (i > 0 && ATTRCMP(base, new)) {
			xdrawglyphfontspecs(specs, base, i, ox, y1);
			specs += i;
			numspecs -= i;
			i = 0;
		}
		if (i == 0) {
			ox = x;
			base = new;
		}
		i++;
	}
	if (i > 0)
		xdrawglyphfontspecs(specs, base, i, ox, y1);

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	kbds_drawstatusbar(y1);
	#endif // KEYBOARDSELECT_PATCH
}
#endif // WIDE_GLYPHS_PATCH | LIGATURES_PATCH

/* Global state and overlays are not represented by the saved Glyphs. A frame
 * involving any of these starts fresh, including the frame removing an overlay.
 * Called after obtaining a buffer, before deciding which old pixels to copy. */
static void
paintprepare(void)
{
	int blocked = ime.preedit || ime.row >= 0;
	int enabled = !forcedraw && lastbuf && lastbuf->width == win.w &&
		lastbuf->height == win.h && painted.mode == win.mode &&
		painted.screen == term.line;
	#if REFLOW_PATCH
	blocked |= term.nscrolls != 0;
	#endif
	#if SCROLLBACK_PATCH || REFLOW_PATCH
	blocked |= term.scr != 0;
	#endif
	#if KEYBOARDSELECT_PATCH
	blocked |= IS_SET(MODE_KBDSELECT);
	#endif
	#if KITTY_GRAPHICS_PATCH
	blocked |= kgr_has_visible();
	#endif // KITTY_GRAPHICS_PATCH
	#if OPENURLONCLICK_PATCH
	blocked |= url_y2 >= 0;
	#endif
	#if CURSOR_TRAIL_PATCH
	blocked |= trailneedsframe();
	#endif
	#if KITTY_MULTI_CURSOR_PATCH
	blocked |= tmc_has_cursors();
	#endif // KITTY_MULTI_CURSOR_PATCH
	enabled = enabled && !blocked && !painted.blocked;
	if (painted.cols != term.col || painted.rows != term.row) {
		free(painted.cells);
		free(painted.valid);
		painted.cells = xmalloc((size_t)term.col * term.row * sizeof(*painted.cells));
		painted.valid = xmalloc((size_t)term.row);
		painted.cols = term.col;
		painted.rows = term.row;
		enabled = 0;
	}
	if (!enabled && painted.valid)
		memset(painted.valid, 0, (size_t)painted.rows);
	#if LIGATURES_PATCH && WIDE_GLYPHS_PATCH
	if (!enabled)
		fcftspillleft = fcftspillright = 0;
	#endif
	painted.enabled = enabled;
	painted.blocked = blocked;
	painted.mode = win.mode;
	painted.screen = term.line;
}

/* Decorations may depend on the original attribute-run endpoints. Cell-local
 * geometry can share the two-pass renderer's bounded text updates. */
static int
paintplain(Line line, int row, int left, int right)
{
	const uint32_t allowed = ATTR_SET | ATTR_BOLD | ATTR_FAINT | ATTR_ITALIC |
		ATTR_REVERSE | ATTR_INVISIBLE | ATTR_WRAP | ATTR_WIDE | ATTR_WDUMMY
		#if BOXDRAW_PATCH && LIGATURES_PATCH && WIDE_GLYPHS_PATCH
		| ATTR_BOXDRAW
		#endif
		;
	/* Traditional double rules occupy at least three pixels. Their tiny-cell
	 * overflow is kept on the original full-row path. */
	#if BOXDRAW_PATCH && LIGATURES_PATCH && WIDE_GLYPHS_PATCH
	if (win.cw < 3 || win.ch < 3)
		return 0;
	#endif
	for (int x = left; x < right; x++)
		if ((line[x].mode & ~allowed) || selected(x, row))
			return 0;
	return 1;
}

/* Vector geometry resets its own cell clip; its destination needs the same
 * outer pixel limit as text and the directly written box rectangles. */
static int
paintboxes(Line line, int left, int right)
{
	#if BOXDRAW_PATCH
	for (int x = left; x < right; x++)
		if (line[x].mode & ATTR_BOXDRAW)
			return 1;
	#endif
	return 0;
}

/* fcft shapes non-space words, stopping at geometry. A dummy cell always
 * belongs to its preceding wide character, including during half-cell edits. */
static int
paintjoin(Line line, int boundary)
{
	const Glyph *a = &line[boundary - 1], *b = &line[boundary];
	if (b->mode & ATTR_WDUMMY)
		return 1;
	#if BOXDRAW_PATCH
	if ((a->mode | b->mode) & ATTR_BOXDRAW)
		return 0;
	#endif
	return a->u != ' ' && b->u != ' ';
}

/* Find actual ink bounds using the same complete words and attribute groups as
 * the full renderer. Old ink must be erased even when a new glyph is narrower.
 * Unchanged neighbours extending into the clip must be restored too. */
static void
paintink(Line line, int left, int right, int row, int *px1, int *px2)
{
	int start, x, count;
	for (start = left; start < right; start = x) {
		for (x = start + 1; x < right; x++)
			if (!(line[x].mode & ATTR_WDUMMY) && ATTRCMP(line[start], line[x]))
				break;
		count = xmakeglyphfontspecs(xw.specbuf, &line[start], x - start, start, row);
		for (int i = 0; i < count; i++) {
			const GlyphFontSpec *s = &xw.specbuf[i];
			const struct fcft_glyph *g = s->imageglyph;
			if (g && g->pix && g->width > 0) {
				int px = (int)roundf(s->x) + g->x;
				*px1 = MIN(*px1, px);
				*px2 = MAX(*px2, px + g->width);
			}
		}
	}
}

static void
paintbounds(Line line, int row, int left, int right)
{
	Line old = &painted.cells[(size_t)row * term.col];
	#if ANYSIZE_PATCH
	int border = win.hborderpx;
	#else
	int border = borderpx;
	#endif

	while (left < right && !memcmp(&old[left], &line[left], sizeof(Glyph)))
		left++;
	while (right > left && !memcmp(&old[right - 1], &line[right - 1], sizeof(Glyph)))
		right--;
	if (left == right) {
		paintclip.active = 1;
		paintclip.left = paintclip.right = 0;
		return;
	}
	/* Expand to word boundaries in BOTH versions. A changed space can split
	 * or join a ligature, and a wide glyph includes its dummy cell. */
	while (left > 0 && (paintjoin(old, left) || paintjoin(line, left)))
		left--;
	while (right < term.col && (paintjoin(old, right) || paintjoin(line, right)))
		right++;
	/* Preparing two extra text runs is worthwhile only for a small update. */
	if (right - left > term.col / 2)
		return;
	int px1 = left == 0 ? 0 : border + left * win.cw;
	int px2 = right == term.col ? win.w : border + right * win.cw;
	paintink(old, left, right, row, &px1, &px2);
	paintink(line, left, right, row, &px1, &px2);
	paintclip.active = 1;
	paintclip.left = MAX(0, px1);
	paintclip.right = MIN(win.w, px2);
}

#if LIGATURES_PATCH && WIDE_GLYPHS_PATCH
static void
paintcolumns(Line line, int *left, int *right)
{
	#if ANYSIZE_PATCH
	int border = win.hborderpx;
	#else
	int border = borderpx;
	#endif
	/* The old frame has already supplied bounds for all unchanged glyphs;
	 * paintink() also supplies them for the new words before we get here.
	 * Account for ink from distant cells, not just one adjacent character. */
	int64_t x1 = (int64_t)paintclip.left - border - fcftspillright;
	int64_t x2 = (int64_t)paintclip.right - border + fcftspillleft;
	*left = MAX(0, MIN(term.col, x1 / win.cw));
	*right = MAX(0, MIN(term.col, (x2 + win.cw - 1) / win.cw));
	/* Shaping starts at complete words, just as in the full renderer. The
	 * two-pass path preserves backgrounds before every foreground, even
	 * when an attribute group is shortened at a space. */
	while (*left > 0 && *left < term.col && paintjoin(line, *left))
		--*left;
	while (*right > 0 && *right < term.col && paintjoin(line, *right))
		++*right;
}
#endif

void
xdrawline(Line line, int x1, int y1, int x2)
{
	int saved = curbuf && painted.cells && painted.cols == term.col &&
		painted.rows == term.row && BETWEEN(y1, 0, term.row - 1) &&
		x1 == 0 && x2 == term.col;
	int left = 0, right = term.col;
	/* Only the parser's explicitly bounded writes may narrow comparison,
	 * eligibility checks and shadow copying. A plain dirty flag from any
	 * other producer remains a whole-line invalidation. */
	if (saved && painted.enabled && painted.valid[y1] && term.dirtycols &&
	    term.dirty[y1] == DIRTY_PARTIAL) {
		left = term.dirtycols[y1].left;
		right = term.dirtycols[y1].right;
	}
	int plain = saved && !painted.blocked && paintplain(line, y1, left, right);
	if (plain && painted.enabled && painted.valid[y1] && y1 != term.ocy &&
	    y1 != term.c.y)
		paintbounds(line, y1, left, right);
	if (!paintclip.active || paintclip.left < paintclip.right) {
		int left = x1, right = x2;
		int clipped = 0;
		#if LIGATURES_PATCH && WIDE_GLYPHS_PATCH
		if (paintclip.active) {
			paintcolumns(line, &left, &right);
			if (paintboxes(line, left, right)) {
				/* Keep the limit on the final destination: geometry may
				 * reset its path clip or render through an alpha group. */
				pixman_region32_t clip;
				pixman_region32_init_rect(&clip, paintclip.left, 0,
					paintclip.right - paintclip.left, win.h);
				clipped = pixman_image_set_clip_region32(xw.pix, &clip);
				pixman_region32_fini(&clip);
				if (!clipped) {
					pixman_image_set_clip_region32(xw.pix, NULL);
					paintclip.active = 0;
					left = x1;
					right = x2;
				}
			}
		}
		#endif
		drawline(line, left, y1, right);
		if (clipped)
			pixman_image_set_clip_region32(xw.pix, NULL);
	}
	paintclip.active = 0;
	if (saved) {
		if (plain)
			memcpy(&painted.cells[(size_t)y1 * term.col + left], &line[left],
			       (right - left) * sizeof(Glyph));
		painted.valid[y1] = plain;
	}
	#if LIGATURES_PATCH
	if (curbuf && restoredrows && x1 == 0 && x2 == term.col &&
	    BETWEEN(y1, 0, restoredrowcap - 1))
		restoredrows[y1] = line;
	#endif
}

#if KITTY_GRAPHICS_PATCH
static int
kgr_placement_cmp(const KittyPlacement *a, const KittyPlacement *b)
{
	if (a->z != b->z)
		return a->z < b->z ? -1 : 1;
	if (a->img_id != b->img_id)
		return a->img_id < b->img_id ? -1 : 1;
	if (a->id != b->id)
		return a->id < b->id ? -1 : 1;
	return 0;
}

static void
kgr_ensure_scaled(KittyPlacement *p, int dst_w, int dst_h)
{
	kgr_placement_ensure_scaled(term.kgr, p, win.cw, win.ch, dst_w, dst_h);
}

static void
kgr_composite_clipped(const KittyPlacement *p, int sx, int sy, int dx, int dy,
                      int w, int h, int clip_x1, int clip_y1, int clip_x2, int clip_y2)
{
	int cx1 = MAX(dx, clip_x1);
	int cy1 = MAX(dy, clip_y1);
	int cx2 = MIN(dx + w, clip_x2);
	int cy2 = MIN(dy + h, clip_y2);
	if (!p->scaled || cx2 <= cx1 || cy2 <= cy1)
		return;
	pixman_image_composite32(p->img->opaque ? PIXMAN_OP_SRC : PIXMAN_OP_OVER,
		p->scaled, NULL, xw.pix,
		sx + (cx1 - dx), sy + (cy1 - dy),
		0, 0,
		cx1, cy1, cx2 - cx1, cy2 - cy1);
	adddamage(cx1, cy1, cx2 - cx1, cy2 - cy1);
}

static void
kgr_draw_placeholder_run(int screen_y, int screen_x, int run_len,
                         uint32_t img_id, uint32_t placement_id,
                         int img_col, int img_row,
                         int bw, int bh, int clip_x2, int clip_y2)
{
	KittyPlacement *vp = kgr_find_virtual(img_id, placement_id);
	int vcols, vrows, dst_w, dst_h, pad_x, pad_y;
	int run_bx1, run_bx2, run_by1, run_by2;
	int ix1, ix2, iy1, iy2;

	if (!vp || !vp->img)
		return;
	kgr_placement_geometry(vp, win.cw, win.ch, &vcols, &vrows,
	                       &dst_w, &dst_h, &pad_x, &pad_y);
	if (dst_w <= 0 || dst_h <= 0)
		return;
	kgr_ensure_scaled(vp, dst_w, dst_h);
	if (!vp->scaled)
		return;
	vp->img->is_drawn = 1;

	run_bx1 = img_col * win.cw;
	run_bx2 = (img_col + run_len) * win.cw;
	run_by1 = img_row * win.ch;
	run_by2 = (img_row + 1) * win.ch;

	ix1 = MAX(run_bx1, pad_x);
	ix2 = MIN(run_bx2, pad_x + dst_w);
	iy1 = MAX(run_by1, pad_y);
	iy2 = MIN(run_by2, pad_y + dst_h);
	if (ix2 <= ix1 || iy2 <= iy1)
		return;

	kgr_composite_clipped(vp, ix1 - pad_x, iy1 - pad_y,
	                      bw + screen_x * win.cw + (ix1 - run_bx1),
	                      bh + screen_y * win.ch + (iy1 - run_by1),
	                      ix2 - ix1, iy2 - iy1,
	                      bw, bh, clip_x2, clip_y2);
}

void
xdrawline_pass(Line line, int x1, int y1, int x2, int pass)
{
	int saved = kgr_draw_pass;
	kgr_draw_pass = pass;
	drawline(line, x1, y1, x2);
	kgr_draw_pass = saved;
	if (pass == PASS_FG && curbuf && x1 == 0 && x2 == term.col) {
		#if LIGATURES_PATCH
		if (restoredrows && BETWEEN(y1, 0, restoredrowcap - 1))
			restoredrows[y1] = line;
		#elif KITTY_GRAPHICS_PATCH
		if (kgr_restoredrows && BETWEEN(y1, 0, kgr_restoredrowcap - 1))
			kgr_restoredrows[y1] = line;
		#endif
	}
}

void
xdrawkittyimages(int layer)
{
	KittyGraphics *g = term.kgr;
	KittyPlacement *stack_list[64];
	KittyPlacement **list = stack_list;
	size_t count = 0, cap = LEN(stack_list);
	KittyPlacement *p;
	#if ANYSIZE_PATCH
	int bw = win.hborderpx, bh = win.vborderpx;
	#else
	int bw = borderpx, bh = borderpx;
	#endif
	int clip_x2 = bw + term.col * win.cw;
	int clip_y2 = bh + term.row * win.ch;

	if (!g || !xw.pix)
		return;

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (IS_SET(MODE_KBDSELECT) && kbds_issearchmode())
		clip_y2 = bh + MAX(0, term.row - 1) * win.ch;
	#endif

	resetclip();

	for (p = g->placements; p; p = p->next) {
		int pmask, px, py;
		int ec, er;
		if (p->is_virtual || !p->img)
			continue;
		if (!kgr_resolve_placement_pos(g, p, &px, &py, NULL))
			continue;
		ec = p->eff_cols > 0 ? p->eff_cols : 1;
		er = p->eff_rows > 0 ? p->eff_rows : 1;
		if (py + er <= 0 || py >= term.row || px + ec <= 0 || px >= term.col)
			continue;
		if (p->z < KGR_Z_BELOW_BG_LIMIT)
			pmask = KGR_LAYER_BELOW_BG;
		else if (p->z < 0)
			pmask = KGR_LAYER_BELOW_TEXT;
		else
			pmask = KGR_LAYER_ABOVE_TEXT;
		if (!(pmask & layer))
			continue;
		if (count == cap) {
			size_t ncap = cap * 2;
			KittyPlacement **nlist = (list == stack_list)
				? xmalloc(ncap * sizeof(*nlist))
				: xrealloc(list, ncap * sizeof(*nlist));
			if (list == stack_list)
				memcpy(nlist, stack_list, count * sizeof(*nlist));
			list = nlist;
			cap = ncap;
		}
		list[count++] = p;
	}

	/* Stable insertion sort by (z, img_id, placement_id). */
	for (size_t i = 1; i < count; i++) {
		KittyPlacement *key = list[i];
		size_t j = i;
		while (j > 0 && kgr_placement_cmp(list[j - 1], key) > 0) {
			list[j] = list[j - 1];
			j--;
		}
		list[j] = key;
	}

	size_t idx = 0;
	if (layer & KGR_LAYER_BELOW_TEXT) {
		/* Draw z < -1 placements before Unicode placeholders (z = -1). */
		for (; idx < count && list[idx]->z < -1; idx++) {
			int eff_cols, eff_rows, dst_w, dst_h, pad_x, pad_y, px, py;
			p = list[idx];
			if (!kgr_resolve_placement_pos(g, p, &px, &py, NULL))
				continue;
			kgr_placement_geometry(p, win.cw, win.ch, &eff_cols, &eff_rows,
			                       &dst_w, &dst_h, &pad_x, &pad_y);
			if (dst_w <= 0 || dst_h <= 0)
				continue;
			kgr_ensure_scaled(p, dst_w, dst_h);
			if (!p->scaled)
				continue;
			p->img->is_drawn = 1;
			kgr_composite_clipped(p, 0, 0,
			                      bw + px * win.cw + p->cell_x_offset + pad_x,
			                      bh + py * win.ch + p->cell_y_offset + pad_y,
			                      dst_w, dst_h, bw, bh, clip_x2, clip_y2);
		}

		/* Render Unicode placeholders at z = -1 (below text & cursor). */
		int max_row = term.row;
		#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
		if (IS_SET(MODE_KBDSELECT) && kbds_issearchmode())
			max_row = MAX(0, term.row - 1);
		#endif
		for (int y = 0; y < max_row; y++) {
			#if SCROLLBACK_PATCH || REFLOW_PATCH
			Line line = TLINE(y);
			#else
			Line line = term.line[y];
			#endif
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
				}
				if (run_len > 0 && is_ph &&
				    cur_low24 == prev_low24 && cur_pid == prev_pid &&
				    (!cur_row || cur_row == prev_row) &&
				    (!cur_col || cur_col == prev_col + 1) &&
				    (!cur_msb || cur_msb == prev_msb)) {
					run_len++;
					cur_row = MAX(prev_row, 1u);
					cur_col = prev_col + 1;
					cur_msb = MAX(prev_msb, 1u);
				} else {
					if (run_len > 0) {
						uint32_t img_id = prev_low24 | ((prev_msb - 1u) << 24);
						kgr_draw_placeholder_run(y, x - (int)run_len, (int)run_len,
						                         img_id, prev_pid,
						                         (int)(prev_col - run_len), (int)(prev_row - 1),
						                         bw, bh, clip_x2, clip_y2);
					}
					if (is_ph) {
						run_len = 1;
						if (!cur_col) cur_col = 1;
						if (!cur_row) cur_row = 1;
						if (!cur_msb) cur_msb = 1;
					} else {
						run_len = 0;
					}
				}
				prev_low24 = cur_low24;
				prev_pid = cur_pid;
				prev_msb = cur_msb;
				prev_row = cur_row;
				prev_col = cur_col;
			}
			if (run_len > 0) {
				uint32_t img_id = prev_low24 | ((prev_msb - 1u) << 24);
				kgr_draw_placeholder_run(y, term.col - (int)run_len, (int)run_len,
				                         img_id, prev_pid,
				                         (int)(prev_col - run_len), (int)(prev_row - 1),
				                         bw, bh, clip_x2, clip_y2);
			}
		}
	}

	for (; idx < count; idx++) {
		int eff_cols, eff_rows, dst_w, dst_h, pad_x, pad_y, px, py;
		p = list[idx];
		if (!kgr_resolve_placement_pos(g, p, &px, &py, NULL))
			continue;
		kgr_placement_geometry(p, win.cw, win.ch, &eff_cols, &eff_rows,
		                       &dst_w, &dst_h, &pad_x, &pad_y);
		if (dst_w <= 0 || dst_h <= 0)
			continue;
		kgr_ensure_scaled(p, dst_w, dst_h);
		if (!p->scaled)
			continue;
		p->img->is_drawn = 1;
		kgr_composite_clipped(p, 0, 0,
		                      bw + px * win.cw + p->cell_x_offset + pad_x,
		                      bh + py * win.ch + p->cell_y_offset + pad_y,
		                      dst_w, dst_h, bw, bh, clip_x2, clip_y2);
	}

	if (list != stack_list)
		free(list);
}
#endif // KITTY_GRAPHICS_PATCH

void
xfinishdraw(void)
{
	#if KITTY_GRAPHICS_PATCH
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	#endif // KITTY_GRAPHICS_PATCH

	#if CURSOR_TRAIL_PATCH
	struct timespec trailnow;
	clock_gettime(CLOCK_MONOTONIC, &trailnow);
	trailpaint(&trailnow);
	#endif
	present();
}

void
xximspot(int x, int y)
{
	ime.spotx = x;
	ime.spoty = y;
	if (xw.textinput && ime.active) {
		textinput_setrect(x, y);
		zwp_text_input_v3_commit(xw.textinput);
	}
}

void
xsetpointermotion(int set)
{
	/* motion events are always delivered on wayland */
}

void
xsetmode(int set, unsigned int flags)
{
	int mode = win.mode;
	MODBIT(win.mode, set, flags);
	#if CURSOR_TRAIL_PATCH
	/* Visibility is checked at draw time: TUIs often hide/show the cursor
	 * within one update, which must not interrupt a visible trail. */
	if ((win.mode ^ mode) & MODE_REVERSE)
		trailreset();
	#endif
	#if OPENURLONCLICK_PATCH
	if (win.mode & MODE_MOUSE && xw.pointerisvisible)
		wlsetpointer(POINTER_TEXT);
	#endif // OPENURLONCLICK_PATCH
	if ((win.mode & MODE_REVERSE) != (mode & MODE_REVERSE))
		redraw();
}

int
xsetcursor(int cursor)
{
	#if BLINKING_CURSOR_PATCH
	if (!BETWEEN(cursor, 0, 8)) /* 7-8: st extensions */
	#else
	if (!BETWEEN(cursor, 0, 7)) /* 7: st extension */
	#endif // BLINKING_CURSOR_PATCH
		return 1;
	#if DEFAULT_CURSOR_PATCH
	#if BLINKING_CURSOR_PATCH
	win.cursor = (cursor ? cursor : cursorstyle);
	#else
	win.cursor = (cursor ? cursor : cursorshape);
	#endif // BLINKING_CURSOR_PATCH
	#else
	win.cursor = cursor;
	#endif // DEFAULT_CURSOR_PATCH
	/* CURSOR_TRAIL_PATCH: the trail is left alone on purpose. TUIs send
	 * DECSCUSR to signal a mode change and move the cursor in the same
	 * write; trailupdate() snaps a shape-only change but still animates the
	 * accompanying move, so resolving the new shape here would lose it. */
	#if BLINKING_CURSOR_PATCH
	cursorblinks = win.cursor == 0 || win.cursor == 1 ||
	               win.cursor == 3 || win.cursor == 5 ||
	               win.cursor == 7;
	#endif // BLINKING_CURSOR_PATCH
	return 0;
}

void
xbell(void)
{
	if (bellvolume && xw.bell)
		xdg_system_bell_v1_ring(xw.bell, xw.win);
	#if VISUALBELL_1_PATCH
	if (!bellon) /* turn visual bell on */
		bellon = 1;
	#endif // VISUALBELL_1_PATCH
}

#if KITTY_KEYBOARD_PATCH
#include "patch/kittykbd.c"
#endif // KITTY_KEYBOARD_PATCH

int
match(uint mask, uint state)
{
	return mask == XK_ANY_MOD || mask == (state & ~ignoremod);
}

char*
kmap(KeySym k, uint state)
{
	Key *kp;
	int i;

	/* Check for mapped keys out of X11 function keys. */
	for (i = 0; i < LEN(mappedkeys); i++) {
		if (mappedkeys[i] == k)
			break;
	}
	if (i == LEN(mappedkeys)) {
		if ((k & 0xFFFF) < 0xFD00)
			return NULL;
	}

	for (kp = key; kp < key + LEN(key); kp++) {
		if (kp->k != k)
			continue;

		if (!match(kp->mask, state))
			continue;

		if (IS_SET(MODE_APPKEYPAD) ? kp->appkey < 0 : kp->appkey > 0)
			continue;
		if (IS_SET(MODE_NUMLOCK) && kp->appkey == 2)
			continue;

		if (IS_SET(MODE_APPCURSOR) ? kp->appcursor < 0 : kp->appcursor > 0)
			continue;

		return kp->s;
	}

	return NULL;
}

void
kpress(xkb_keycode_t keycode)
{
	KeySym ksym = XKB_KEY_NoSymbol;
	char buf[64], *customkey;
	int len, screen;
	uint state;
	Rune c;
	Shortcut *bp;

	if (!xw.xkbstate)
		return;

	#if HIDECURSOR_PATCH
	if (xw.pointerisvisible && hidecursor) {
		#if OPENURLONCLICK_PATCH
		#if ANYSIZE_PATCH
		int x = xw.ptrx - win.hborderpx;
		int y = xw.ptry - win.vborderpx;
		#else
		int x = xw.ptrx - borderpx;
		int y = xw.ptry - borderpx;
		#endif // ANYSIZE_PATCH
		LIMIT(x, 0, win.tw - 1);
		LIMIT(y, 0, win.th - 1);
		if (!detecturl(x / win.cw, y / win.ch, 0)) {
			wlsetpointer(POINTER_HIDDEN);
			xw.pointerisvisible = 0;
		}
		#else
		wlsetpointer(POINTER_HIDDEN);
		xw.pointerisvisible = 0;
		#endif // OPENURLONCLICK_PATCH
	}
	#endif // HIDECURSOR_PATCH

	if (IS_SET(MODE_KBDLOCK))
		return;

	ksym = xkb_state_key_get_one_sym(xw.xkbstate, keycode);
	len = xkb_state_key_get_utf8(xw.xkbstate, keycode, buf, sizeof buf);
	if (len >= sizeof buf)
		return;
	state = modstate();

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (IS_SET(MODE_KBDSELECT) ) {
		if (kbds_issearchmode()) {
			screen = tisaltscr() ? S_ALT : S_PRI;
			for (bp = shortcuts; bp < shortcuts + LEN(shortcuts); bp++) {
				if (ksym == bp->keysym && match(bp->mod, state) &&
						(!bp->screen || bp->screen == screen) &&
						(bp->func == clippaste || bp->func == selpaste)) {
					bp->func(&(bp->arg));
					return;
				}
			}
		}
		if (match(XK_NO_MOD, state) || match(ShiftMask, state))
			win.mode ^= kbds_keyboardhandler(ksym, buf, len, 0);
		return;
	}
	#elif KEYBOARDSELECT_PATCH
	if ( IS_SET(MODE_KBDSELECT) ) {
		if ( match(XK_NO_MOD, state) || match(ShiftMask, state) )
			win.mode ^= trt_kbdselect(ksym, buf, len);
		return;
	}
	#endif // KEYBOARDSELECT_PATCH

	screen = tisaltscr() ? S_ALT : S_PRI;

	/* 1. shortcuts */
	for (bp = shortcuts; bp < shortcuts + LEN(shortcuts); bp++) {
		if (ksym == bp->keysym && match(bp->mod, state) &&
				(!bp->screen || bp->screen == screen)) {
			bp->func(&(bp->arg));
			return;
		}
	}

	#if KITTY_KEYBOARD_PATCH
	/* an application that negotiated the kitty protocol gets all the rest */
	if (kittykey(keycode, ksym, state, buf, len, kittyevent))
		return;
	#endif // KITTY_KEYBOARD_PATCH

	/* 2. custom keys from config.h */
	if ((customkey = kmap(ksym, state))) {
		ttywrite(customkey, strlen(customkey), 1);
		return;
	}

	/* 3. composed string from input method */
	if (len == 0)
		return;
	if (len == 1 && state & Mod1Mask) {
		if (IS_SET(MODE_8BIT)) {
			if (*buf < 0177) {
				c = *buf | 0x80;
				len = utf8encode(c, buf);
			}
		} else {
			buf[1] = buf[0];
			buf[0] = '\033';
			len = 2;
		}
	}
	ttywrite(buf, len, 1);
}

/* milliseconds until the next key repeat, or -1 */
static double
repeattimeout(struct timespec *now)
{
	double t;

	if (!kbrepeat.active || kbrepeat.rate <= 0)
		return -1;
	t = TIMEDIFF(kbrepeat.next, (*now));
	return t < 0 ? 0 : t;
}

static void
repeatkey(struct timespec *now)
{
	long interval;

	if (!kbrepeat.active || kbrepeat.rate <= 0)
		return;
	if (TIMEDIFF((*now), kbrepeat.next) < 0)
		return;
	frameresume();
	#if KITTY_KEYBOARD_PATCH
	kittyevent = KK_REPEAT;
	kpress(kbrepeat.key);
	kittyevent = KK_PRESS;
	#else
	kpress(kbrepeat.key);
	#endif // KITTY_KEYBOARD_PATCH
	wlevents++;
	interval = 1000000000L / kbrepeat.rate;
	kbrepeat.next.tv_nsec += interval;
	while (kbrepeat.next.tv_nsec >= 1000000000L) {
		kbrepeat.next.tv_nsec -= 1000000000L;
		kbrepeat.next.tv_sec++;
	}
	/* do not let repeats pile up if we were busy */
	if (TIMEDIFF((*now), kbrepeat.next) > 0)
		kbrepeat.next = *now;
}

#if LIGATURES_PATCH
#define TEXTRUN_IDLE 30000.0
#define TEXTRUN_IDLE_BYTES (1024u * 1024u)
static struct {
	struct timespec since;
	int pending;
} textrunidle;

/* One deadline after actual text-cache use, then no periodic wakeups. Font
 * glyphs remain intact; only independently owned run metadata/bitmaps shrink. */
static double
trimtextruns(const struct timespec *now)
{
	double left;

	if (curbuf)
		return -1; /* specs may still reference retired bitmaps */
	if (textrun_bytes + textrun_imagebytes <= TEXTRUN_IDLE_BYTES) {
		textrunidle.pending = 0;
		textrun_activity = 0;
		return -1;
	}
	if (textrun_activity) {
		textrunidle.since = *now;
		textrunidle.pending = 1;
		textrun_activity = 0;
	}
	if (!textrunidle.pending)
		return -1;
	left = TEXTRUN_IDLE - TIMEDIFF((*now), textrunidle.since);
	if (left > 0)
		return left;
	textrunidle.pending = 0;
	/* Avoid allocator-wide work for small evictions; this only runs once
	 * after a long idle period and a substantial batch was actually freed. */
	if (textrun_trim(TEXTRUN_IDLE_BYTES) >= 1024u * 1024u)
		malloc_trim(0);
	return -1;
}
#endif

void
run(void)
{
	fd_set rfd, wfd;
	int wlfd = wl_display_get_fd(xw.dpy), ttyfd, xev, drawing, nfds, i;
	int prevevents, needdraw = 1, blinkattr = 0;
	unsigned int prevframes;
	struct timespec seltv, *tv, now, lastblink, trigger;
	double timeout, rt, bt;

	/* Waiting for the first configure event (the window is mapped) */
	while (!xw.configured) {
		if (wl_display_dispatch(xw.dpy) < 0)
			die("wayland display error: %s\n", strerror(errno));
	}

	ttyfd = ttynew(opt_line, shell, opt_io, opt_cmd);
	ttystarted = 1;
	cresize(win.w, win.h);

	/*
	 * On wayland the window only appears once a buffer has been
	 * committed, so present the (empty) initial frame right away instead
	 * of waiting for the first tty output or input event.
	 */
	draw();
	wl_display_flush(xw.dpy);
	needdraw = 0;

	for (timeout = -1, drawing = 0, lastblink = (struct timespec){0};;) {
		/* dispatch what is already queued and flush requests */
		prevevents = wlevents;
		prevframes = frameevents;
		while (wl_display_prepare_read(xw.dpy) != 0) {
			if (wl_display_dispatch_pending(xw.dpy) < 0)
				die("wayland display error: %s\n", strerror(errno));
		}
		wl_display_flush(xw.dpy);
		/* A queued configure, callback or buffer release can invalidate a
		 * long fallback wait. Only newly dispatched events shorten it: a
		 * pending draw with all buffers busy must still sleep for release. */
		if (wlevents != prevevents || frameevents != prevframes)
			timeout = 0;
		if (wlevents != prevevents)
			needdraw = 1; /* survives an EINTR before the second dispatch */

		FD_ZERO(&rfd);
		FD_ZERO(&wfd);
		FD_SET(ttyfd, &rfd);
		FD_SET(wlfd, &rfd);
		nfds = MAX(wlfd, ttyfd);
		if (paste.fd >= 0) {
			FD_SET(paste.fd, &rfd);
			nfds = MAX(nfds, paste.fd);
		}
		if (dndrx.fd >= 0) {
			FD_SET(dndrx.fd, &rfd);
			nfds = MAX(nfds, dndrx.fd);
		}
		for (i = 0; i < NSENDJOBS; i++) {
			if (sendjobs[i].data) {
				FD_SET(sendjobs[i].fd, &wfd);
				nfds = MAX(nfds, sendjobs[i].fd);
			}
		}

		#if SYNC_PATCH
		if (ttyread_pending())
			timeout = 0;
		#endif // SYNC_PATCH

		clock_gettime(CLOCK_MONOTONIC, &now);
		rt = repeattimeout(&now);
		if (rt >= 0 && (timeout < 0 || rt < timeout))
			timeout = rt;
		/* Also service this deadline while synchronized updates suspend
		 * drawing, or output is still being coalesced. */
		bt = trimresize(&now);
		if (bt >= 0 && (timeout < 0 || bt < timeout))
			timeout = bt;

		seltv.tv_sec = timeout / 1E3;
		seltv.tv_nsec = 1E6 * (timeout - 1E3 * seltv.tv_sec);
		tv = timeout >= 0 ? &seltv : NULL;

		if (pselect(nfds+1, &rfd, &wfd, NULL, tv, NULL) < 0) {
			wl_display_cancel_read(xw.dpy);
			if (errno == EINTR)
				continue;
			die("select failed: %s\n", strerror(errno));
		}
		clock_gettime(CLOCK_MONOTONIC, &now);

		if (FD_ISSET(wlfd, &rfd))
			wl_display_read_events(xw.dpy);
		else
			wl_display_cancel_read(xw.dpy);

		#if SYNC_PATCH
		int ttyin = FD_ISSET(ttyfd, &rfd) || ttyread_pending();
		if (ttyin)
			ttyread();
		#else
		if (FD_ISSET(ttyfd, &rfd))
			ttyread();
		#endif // SYNC_PATCH

		if (wl_display_dispatch_pending(xw.dpy) < 0)
			die("wayland display error: %s\n", strerror(errno));
		repeatkey(&now);
		if (paste.fd >= 0 && FD_ISSET(paste.fd, &rfd)) {
			frameresume();
			pasteread();
			wlevents++;
		}
		if (dndrx.fd >= 0 && FD_ISSET(dndrx.fd, &rfd)) {
			frameresume();
			dndread();
			wlevents++;
		}
		for (i = 0; i < NSENDJOBS; i++) {
			if (sendjobs[i].data && FD_ISSET(sendjobs[i].fd, &wfd))
				sendqueue_flush(sendjobs[i].fd);
		}
		xev = wlevents != prevevents;

		/*
		 * To reduce flicker and tearing, when new content or event
		 * triggers drawing, we first wait a bit to ensure we got
		 * everything, and if nothing new arrives - we draw.
		 * We start with trying to wait minlatency ms. If more content
		 * arrives sooner, we retry with shorter and shorter periods,
		 * and eventually draw even without idle after maxlatency ms.
		 * Typically this results in low latency while interacting,
		 * maximum latency intervals during `cat huge.txt`, and perfect
		 * sync with periodic updates from animations/key-repeats/etc.
		 */
		#if SYNC_PATCH
		if (ttyin || xev)
		#else
		if (FD_ISSET(ttyfd, &rfd) || xev)
		#endif // SYNC_PATCH
		{
			if (!drawing) {
				trigger = now;
				#if BLINKING_CURSOR_PATCH
				win.mode &= ~MODE_BLINK;
				lastblink = now;
				#endif // BLINKING_CURSOR_PATCH
				drawing = 1;
			}
			needdraw = 1;
			timeout = (maxlatency - TIMEDIFF(now, trigger)) \
			          / maxlatency * minlatency;
			if (timeout > 0)
				continue;  /* we have time, try to find idle */
		}

		#if SYNC_PATCH
		if (tinsync(su_timeout)) {
			/*
			 * on synchronized-update draw-suspension: don't reset
			 * drawing so that we draw ASAP once we can (just after
			 * ESU). it won't be too soon because we already can
			 * draw now but we skip. we set timeout > 0 to draw on
			 * SU-timeout even without new content.
			 */
			timeout = minlatency;
			continue;
		}
		#endif // SYNC_PATCH

		if (!IS_SET(MODE_VISIBLE)) {
			drawing = 0;
			needdraw = 0;
			timeout = -1;
			goto maintenance;
		}

		/* idle detected or maxlatency exhausted -> draw */
		timeout = -1;
		#if BLINKING_CURSOR_PATCH
		if (blinktimeout && (cursorblinks || blinkattr))
		#else
		if (blinktimeout && blinkattr)
		#endif // BLINKING_CURSOR_PATCH
		{
			timeout = blinktimeout - TIMEDIFF(now, lastblink);
			if (timeout <= 0) {
				if (-timeout > blinktimeout) /* start visible */
					win.mode |= MODE_BLINK;
				win.mode ^= MODE_BLINK;
				tsetdirtattr(ATTR_BLINK);
				lastblink = now;
				timeout = blinktimeout;
				needdraw = 1;
			}
		}

		#if CURSOR_TRAIL_PATCH
		/* Animation frames use the same compositor pacing as terminal updates.
		 * Once settled there is no timer, wakeup or extra idle redraw. */
		if (trailneedsframe())
			needdraw = 1;
		#endif

		#if KITTY_GRAPHICS_PATCH
		{
			double anim_wait = -1.0;
			int64_t now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
			if (kgr_tick_animations(now_ms, &anim_wait))
				needdraw = 1;
			if (anim_wait >= 0 && (timeout < 0 || anim_wait < timeout))
				timeout = anim_wait;
		}
		#endif

		/*
		 * Unlike X11, the compositor answers every commit with a
		 * wl_buffer.release event, which wakes this loop up.  Only
		 * draw when terminal content, input or the blink timer asked
		 * for it, otherwise draw() -> present() -> release -> draw()
		 * would spin at 100% CPU.
		 *
		 * Also never draw faster than the compositor displays frames:
		 * while the previous frame's callback is outstanding, keep
		 * accumulating changes and wait for it (with a safety timeout).
		 */
		if (needdraw || presentpending) {
			double fw = framewait(&now);
			if (fw >= 0) {
				if (timeout < 0 || fw < timeout)
					timeout = fw;
				goto maintenance;
			}
		}

		#if VISUALBELL_1_PATCH
		if (bellon) {
			bellon++;
			bellon %= 3;
			MODBIT(win.mode, !IS_SET(MODE_REVERSE), MODE_REVERSE);
			redraw();
		}
		else if (needdraw || presentpending)
			draw();
		#else
		if (needdraw || presentpending)
			draw();
		#endif // VISUALBELL_1_PATCH
		/*
		 * Scanning the whole screen for blinking attributes on every
		 * loop iteration is surprisingly expensive under heavy output;
		 * it only needs to reflect what is currently on screen.
		 */
		if (needdraw)
			blinkattr = tattrset(ATTR_BLINK);
		#if REFLOW_PATCH
		thistcompact();
		#endif
		#if CURSOR_TRAIL_PATCH
		/* Handle a missing callback/free buffer without spinning. */
		if (trailneedsframe()) {
			double fw = framewait(&now);
			if (fw < 0)
				fw = FRAME_TIMEOUT;
			timeout = timeout < 0 ? fw : MIN(timeout, fw);
		}
		#endif
		drawing = 0;
		needdraw = 0;
	maintenance:
		wl_display_flush(xw.dpy);
		clock_gettime(CLOCK_MONOTONIC, &now);
		/* one more wakeup after the last frame, then none at all */
		bt = trimbuffers(&now);
		if (bt >= 0 && (timeout < 0 || bt < timeout))
			timeout = bt;
		#if LIGATURES_PATCH
		bt = trimtextruns(&now);
		if (bt >= 0 && (timeout < 0 || bt < timeout))
			timeout = bt;
		#endif
		#if KITTY_GRAPHICS_PATCH
		if (IS_SET(MODE_VISIBLE)) {
			double anim_wait = -1.0;
			int64_t now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
			kgr_next_anim_timeout(now_ms, &anim_wait);
			if (anim_wait >= 0 && (timeout < 0 || anim_wait < timeout))
				timeout = anim_wait;
		}
		#endif
	}
}

void
usage(void)
{
	die("usage: %s [-aiv] [-c class]"
		#if WORKINGDIR_PATCH
		" [-d path]"
		#endif // WORKINGDIR_PATCH
		" [-f font] [-g geometry]"
		" [-n name] [-o file]\n"
		"          [-T title] [-t title] [-w windowid]"
		" [[-e] command [args ...]]\n"
		"       %s [-aiv] [-c class]"
		#if WORKINGDIR_PATCH
		" [-d path]"
		#endif // WORKINGDIR_PATCH
		" [-f font] [-g geometry]"
		" [-n name] [-o file]\n"
		"          [-T title] [-t title] [-w windowid] -l line"
		" [stty_args ...]\n", argv0, argv0);
}

/* minimal XParseGeometry: [=][<width>x<height>][{+-}<x>{+-}<y>] */
static int
parsegeometry(const char *s, int *x, int *y, unsigned int *w, unsigned int *h)
{
	int mask = 0;
	char *end;
	unsigned long v;

	if (*s == '=')
		s++;
	if (*s != '+' && *s != '-') {
		v = strtoul(s, &end, 10);
		if (end != s) {
			*w = v;
			mask |= 4; /* WidthValue */
			s = end;
			if (*s == 'x' || *s == 'X') {
				s++;
				v = strtoul(s, &end, 10);
				if (end != s) {
					*h = v;
					mask |= 8; /* HeightValue */
					s = end;
				}
			}
		}
	}
	if (*s == '+' || *s == '-') {
		int neg = *s == '-';
		v = strtoul(s + 1, &end, 10);
		if (end != s + 1) {
			*x = neg ? -(int)v : (int)v;
			mask |= 1 | (neg ? 16 : 0);
			s = end;
			if (*s == '+' || *s == '-') {
				neg = *s == '-';
				v = strtoul(s + 1, &end, 10);
				if (end != s + 1) {
					*y = neg ? -(int)v : (int)v;
					mask |= 2 | (neg ? 32 : 0);
				}
			}
		}
	}
	return mask;
}

int
main(int argc, char *argv[])
{
	xw.l = xw.t = 0;
	xw.isfixed = 0;
	#if BLINKING_CURSOR_PATCH
	xsetcursor(cursorstyle);
	#else
	xsetcursor(cursorshape);
	#endif // BLINKING_CURSOR_PATCH

	ARGBEGIN {
	case 'a':
		allowaltscreen = 0;
		break;
	#if ALPHA_PATCH
	case 'A':
		opt_alpha = EARGF(usage());
		break;
	#endif // ALPHA_PATCH
	case 'c':
		opt_class = EARGF(usage());
		break;
	#if WORKINGDIR_PATCH
	case 'd':
		opt_dir = EARGF(usage());
		break;
	#endif // WORKINGDIR_PATCH
	case 'e':
		if (argc > 0)
			--argc, ++argv;
		goto run;
	case 'f':
		opt_font = EARGF(usage());
		break;
	case 'g':
		xw.gm = parsegeometry(EARGF(usage()),
				&xw.l, &xw.t, &cols, &rows);
		#if ANYGEOMETRY_PATCH
		geometry = CellGeometry;
		#endif // ANYGEOMETRY_PATCH
		break;
	#if ANYGEOMETRY_PATCH
	case 'G':
		xw.gm = parsegeometry(EARGF(usage()),
		        &xw.l, &xw.t, &width, &height);
		geometry = PixelGeometry;
		break;
	#endif // ANYGEOMETRY_PATCH
	case 'i':
		xw.isfixed = 1;
		break;
	case 'o':
		opt_io = EARGF(usage());
		break;
	case 'l':
		opt_line = EARGF(usage());
		break;
	case 'n':
		opt_name = EARGF(usage());
		break;
	case 't':
	case 'T':
		opt_title = EARGF(usage());
		break;
	case 'w':
		opt_embed = EARGF(usage());
		break;
	case 'v':
		die("%s " VERSION "\n", argv0);
		break;
	default:
		usage();
	} ARGEND;

run:
	if (argc > 0) /* eat all remaining arguments */
		opt_cmd = argv;

	if (!opt_title)
		opt_title = (opt_line || !opt_cmd) ? "st" : opt_cmd[0];

	setlocale(LC_CTYPE, "");

	#if ANYGEOMETRY_PATCH
	switch (geometry) {
	case CellGeometry:
		xinit(cols, rows);
		break;
	case PixelGeometry:
		xinit(width, height);
		cols = (win.w - 2 * borderpx) / win.cw;
		rows = (win.h - 2 * borderpx) / win.ch;
		break;
	}
	#endif // ANYGEOMETRY_PATCH

	cols = MAX(cols, 1);
	rows = MAX(rows, 1);
	#if ALPHA_PATCH && ALPHA_FOCUS_HIGHLIGHT_PATCH
	defaultbg = MAX(LEN(colorname), 256);
	#endif // ALPHA_FOCUS_HIGHLIGHT_PATCH
	tnew(cols, rows);
	#if !ANYGEOMETRY_PATCH
	xinit(cols, rows);
	#endif // ANYGEOMETRY_PATCH
	xsetenv();
	selinit();
	#if WORKINGDIR_PATCH
	if (opt_dir && chdir(opt_dir))
		die("Can't change to working directory %s\n", opt_dir);
	#endif // WORKINGDIR_PATCH
	run();

	return 0;
}
