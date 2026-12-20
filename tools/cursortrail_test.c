/* Headless regression of the real Wayland renderer and trail state machine.
 * Buffers have sentinel protocol handles; no Wayland requests are issued. */
#define main st_program_main
#include "../wl.c"
#undef main
#include <assert.h>

#if CURSOR_TRAIL_PATCH
#define COLS 24
#define ROWS 10
static int dirty[ROWS];
static Glyph cells[ROWS][COLS];
static Line lines[ROWS], otherlines[ROWS];
static const Glyph blank = {.u = ' ', .fg = 7, .bg = 0};
static Color red = {.color = {0xffff, 0, 0, 0xffff}, .pixel = 0xffff0000};

static struct timespec
stamp(long ms)
{
	return (struct timespec){.tv_sec = 100 + ms / 1000,
		.tv_nsec = (ms % 1000) * 1000000};
}

static void
update(int x, int y, long ms, Glyph g)
{
	struct timespec now = stamp(ms);
	trailupdate(x, y, g, red, &now);
}

static void
advance(long ms)
{
	struct timespec now = stamp(ms);
	trailadvance(&now);
}

static void
paint(long ms)
{
	struct timespec now = stamp(ms);
	trailpaint(&now);
	assert(vec_status(xw.draw) == VEC_STATUS_SUCCESS);
}

static void
fresh(void)
{
	memset(&trail, 0, sizeof trail);
	memset(dirty, 0, sizeof dirty);
	win.mode = MODE_VISIBLE | MODE_FOCUSED;
	win.cursor = 2;
	cursortrail = 40;
	cursortrailopacity = 1.0;
	cursortrailthreshold = 2;
	cursortraildecay[0] = 100;
	cursortraildecay[1] = 400;
	term.line = lines;
	#if REFLOW_PATCH || SCROLLBACK_PATCH
	term.scr = 0;
	#endif
	ime.preedit = NULL;
}

static void
jump(void)
{
	fresh();
	update(2, 2, 0, blank);
	update(14, 6, 100, blank);
	assert(trail.valid && trail.active && trail.count == 2 && trailneedsframe());
}

static void
settled(void)
{
	TrailNode head = trailnode_from_rect(trail.target);
	assert(!trail.active && !trailneedsframe());
	assert(trail.count == 1);
	assert(fabs(trail.nodes[0].x - head.x) < 0.5);
	assert(fabs(trail.nodes[0].y - head.y) < 0.5);
}

static void
timing(void)
{
	TrailNode saved;
	double len_big, len_small, startlen;

	fresh();
	update(2, 2, 0, blank);
	assert(trail.valid && trail.count == 1 && !trailneedsframe());
	update(14, 2, 20, blank); /* Insufficient dwell. */
	assert(!trail.active && trail.count == 1);
	update(15, 2, 120, blank); /* Ordinary single-cell typing. */
	assert(!trail.active && trail.count == 1);
	update(17, 2, 220, blank);
	assert(trail.active && trail.count == 2);
	startlen = trailpathlen();
	advance(320);
	assert(trail.active && trailpathlen() < startlen);
	advance(800);
	settled();

	fresh(); update(2, 2, 0, blank); update(2, 4, 100, blank);
	assert(trail.active && trail.count == 2); /* Per-axis threshold, also vertical. */
	fresh(); cursortrail = 0;
	update(2, 2, 0, blank); update(20, 8, 100, blank);
	assert(!trail.valid && trail.count == 0 && !trailneedsframe());

	/* Retargeting in flight advances the prior leg to `now` before appending. */
	jump(); advance(160);
	TrailNode expected = trail.nodes[0];
	jump(); advance(150);
	saved = trail.nodes[0];
	update(1, 8, 160, blank);
	assert(trail.active && trail.count == 3);
	assert(fabs(trail.nodes[0].x - expected.x) < 1e-9);
	assert(fabs(trail.nodes[0].y - expected.y) < 1e-9);
	assert(trail.updated.tv_sec == stamp(160).tv_sec &&
	       trail.updated.tv_nsec == stamp(160).tv_nsec);
	advance(176);
	assert(trail.nodes[0].x != expected.x || trail.nodes[0].y != expected.y);
	advance(1000); settled();

	/* Exponential arc-length retraction is independent of frame partition. */
	jump();
	advance(250);
	len_big = trailpathlen();
	jump();
	for (int i = 110; i <= 250; i += 10)
		advance(i);
	len_small = trailpathlen();
	assert(fabs(len_big - len_small) < 0.001);

	/* A long dwell does not consume an animation before its first frame. */
	fresh(); update(2, 2, 0, blank);
	saved = trail.nodes[0];
	update(14, 2, 10000, blank); advance(10000);
	assert(trail.active && trail.count == 2);
	assert(fabs(trail.nodes[0].x - saved.x) < 1e-9);
	assert(fabs(trail.nodes[0].y - saved.y) < 1e-9);
	advance(10016);
	assert(trail.nodes[0].x > saved.x);

	/* Invalid decay parameters fall back cleanly and settle. */
	fresh(); cursortraildecay[0] = NAN; cursortraildecay[1] = -10;
	update(2, 2, 0, blank); update(14, 2, 100, blank);
	advance(300); settled();
}

static void clearbuffer(void);

static void
contexts(void)
{
	/* Hiding the cursor is a per-frame decision, not a snapping context: TUIs
	 * hide it across redraws, so the recorded position and any animation in
	 * flight survive a frame that lands inside the hidden phase while asking
	 * for at most one cleanup frame to erase the previously painted trail. */
	clearbuffer(); jump(); paint(130); assert(trail.painted);
	win.mode |= MODE_HIDE; assert(trailneedsframe());
	trailprepare(); assert(trail.valid && trail.active);
	paint(150);
	assert(trail.valid && trail.active && !trail.painted && trail.count == 2);
	assert(!trailneedsframe());

	/* Short MODE_HIDE + move preserves the prior leg and appends the new one. */
	win.mode &= ~MODE_HIDE; assert(trailneedsframe());
	update(1, 8, 180, blank);
	assert(trail.active && trail.count == 3);
	clearbuffer(); paint(180); assert(trail.painted);

	/* Short MODE_HIDE without move resumes decaying. */
	jump(); win.mode |= MODE_HIDE; trailprepare(); paint(150);
	assert(!trailneedsframe());
	win.mode &= ~MODE_HIDE; assert(trailneedsframe());
	update(14, 6, 180, blank);
	assert(trail.active && trail.count == 2);
	clearbuffer(); paint(180); assert(trail.painted);

	/* Long MODE_HIDE without move expires cleanly (no zombie trail). */
	jump(); win.mode |= MODE_HIDE; trailprepare(); paint(150);
	assert(!trailneedsframe());
	win.mode &= ~MODE_HIDE;
	update(14, 6, 5000, blank);
	assert(trail.valid && !trail.active && trail.count == 1 && !trailneedsframe());
	clearbuffer(); paint(5000); assert(!trail.painted);

	/* Long MODE_HIDE + move starts a fresh trail from the resting position. */
	jump(); TrailNode rest = trailnode_from_rect(trail.target);
	win.mode |= MODE_HIDE; trailprepare(); paint(150);
	assert(!trailneedsframe());
	win.mode &= ~MODE_HIDE;
	update(1, 8, 5000, blank);
	assert(trail.active && trail.count == 2);
	assert(fabs(trail.nodes[0].x - rest.x) < 1e-9 &&
	       fabs(trail.nodes[0].y - rest.y) < 1e-9);
	assert(trail.updated.tv_sec == stamp(5000).tv_sec &&
	       trail.updated.tv_nsec == stamp(5000).tv_nsec);
	clearbuffer(); paint(5000); assert(trail.painted && trail.active);
	jump(); focusout(); assert(!trail.active && !trail.valid && !trail.count);
	jump(); ime.preedit = "preedit"; trailprepare();
	assert(!trail.active); ime.preedit = NULL;
	#if REFLOW_PATCH || SCROLLBACK_PATCH
	jump(); term.scr = 1; trailprepare(); assert(!trail.active);
	#endif
	/* A screen switch keeps the window geometry, so it is not a snapping
	 * context: the jump onto the other screen is animated. */
	jump(); term.line = otherlines; update(18, 8, 200, blank);
	assert(trail.active && trail.screen == otherlines);
	term.line = lines;
	jump(); win.cw++; update(18, 8, 200, blank);
	assert(!trail.active && trail.count == 1); win.cw--;
	jump(); xsetmode(1, MODE_HIDE); trailprepare();
	assert(trail.valid && trail.active); /* Hidden, not forgotten. */
	jump(); xsetmode(1, MODE_HIDE); xsetmode(0, MODE_HIDE);
	assert(trail.active); /* Batched hide/move/show must retain the trail. */
	/* DECSCUSR alone is not a snapping context either; restyles() covers it. */
	jump(); assert(!xsetcursor(4)); assert(trail.active && trail.valid);
	jump(); assert(!xsetcursor(2)); assert(trail.active);
	xsetmode(0, MODE_HIDE); assert(trail.active); /* Redundant TUI updates. */
	jump(); trailprepare(); /* Caller skipped xdrawcursor, e.g. scrollback. */
	paint(200); assert(!trail.active);
	#if KEYBOARDSELECT_PATCH
	/* Keyboard selection only changes the cursor's colour context, so the
	 * accompanying move is animated like any other restyle. */
	jump(); win.mode |= MODE_KBDSELECT; update(18, 8, 200, blank);
	assert(trail.active && trail.keyboard);
	#endif
	#if BLINKING_CURSOR_PATCH
	jump(); win.cursor = 1; win.mode |= MODE_BLINK;
	assert(!trailvisible()); trailprepare(); assert(!trail.active);
	win.cursor = 2; assert(trailvisible());
	#endif
	jump(); win.mode &= ~MODE_VISIBLE; assert(!trailneedsframe());
}

static void
screenentry(void)
{
	TrailNode old;

	/* Entering a full screen TUI animates from the shell cursor to the new cell. */
	fresh(); update(5, 9, 0, blank);
	old = trailnode_from_rect(trail.target);
	term.line = otherlines;
	update(6, 1, 10, blank); /* dwell 10 ms < cursortrail 40: skip guard */
	assert(trail.active && trailneedsframe() && trail.screen == otherlines);
	assert(fabs(trail.nodes[0].x - old.x) < 1e-9);
	assert(fabs(trail.nodes[0].y - old.y) < 1e-9);
	advance(800);
	assert(!trail.active && !trailneedsframe());

	/* The threshold guard is bypassed too across the screen swap. */
	fresh(); update(5, 4, 0, blank);
	old = trailnode_from_rect(trail.target);
	term.line = otherlines;
	update(6, 4, 200, blank);
	assert(trail.active);
	assert(fabs(trail.nodes[0].x - old.x) < 1e-9);
	advance(800);
	assert(!trail.active);

	/* Leaving the TUI animates back to the shell prompt just the same. */
	fresh(); update(20, 3, 0, blank);
	old = trailnode_from_rect(trail.target);
	term.line = otherlines;
	update(3, 9, 20, blank);
	assert(trail.active && trail.screen == otherlines);
	assert(fabs(trail.nodes[0].x - old.x) < 1e-9);
	advance(800);
	assert(!trail.active);

	/* Hidden frame between shell and alternate screen preserves origin. */
	fresh(); update(5, 9, 0, blank);
	old = trailnode_from_rect(trail.target);
	win.mode |= MODE_HIDE;
	term.line = otherlines;
	trailprepare();
	paint(80);
	assert(trail.valid && !trail.painted && !trail.active);
	assert(!trailneedsframe());
	win.mode &= ~MODE_HIDE;
	update(20, 3, 100, blank);
	assert(trail.active && trailneedsframe());
	assert(fabs(trail.nodes[0].x - old.x) < 1e-9);
	assert(fabs(trail.nodes[0].y - old.y) < 1e-9);
	advance(800);
	assert(!trail.active);
	term.line = lines;
}

static void
restyles(void)
{
	TrailNode bar, block;
	int ox = 14, oy = 6;

	/* Neovim emits DECSCUSR in the same write as the cursor move of the new
	 * mode. Both moves must animate, starting from the old shape node. */
	fresh(); win.cursor = 6;
	update(ox, oy, 0, blank);
	assert(trail.valid && !trail.active && trail.count == 1);
	bar = trail.nodes[0];
	assert(bar.w == cursorthickness);
	assert(!xsetcursor(2)); /* \033[2 q */
	update(ox - 1, oy, 200, blank);
	assert(trail.active && trail.count == 2 && trailneedsframe());
	assert(fabs(trail.nodes[0].x - bar.x) < 1e-9);
	assert(fabs(trail.nodes[0].y - bar.y) < 1e-9);
	assert(trail.nodes[0].w == cursorthickness);
	assert(trail.nodes[1].w == win.cw && trail.nodes[1].h == win.ch);
	advance(800);
	settled();

	/* The reverse direction: block -> bar, moving right. */
	block = trail.nodes[0];
	assert(!xsetcursor(6));
	update(ox, oy, 1000, blank);
	assert(trail.active && trail.count == 2);
	assert(fabs(trail.nodes[0].w - block.w) < 0.5);
	assert(trail.nodes[1].w == cursorthickness);
	advance(1800);
	settled();

	/* A shape-only change draws no trail, but must not stall a later move. */
	fresh(); update(ox, oy, 0, blank);
	win.cursor = 6;
	update(ox, oy, 100, blank);
	assert(!trail.active && trail.valid && trail.count == 1);
	assert(trail.nodes[0].w == cursorthickness);
	update(ox + 4, oy, 300, blank);
	assert(trail.active && trail.count == 2);

	/* In-flight style change (2 -> 1) followed by a sub-threshold move
	 * keeps the active ribbon alive and chains the prompt move onto it. */
	jump();
	win.cursor = 1;
	update(14, 6, 130, blank);
	assert(trail.active && trail.count == 2);
	clearbuffer(); paint(130); assert(trail.painted);
	update(15, 6, 160, blank);
	assert(trail.active && trail.count == 3);
	clearbuffer(); paint(160); assert(trail.painted);

	/* In-flight block-to-bar shape change (2 -> 6) updates only the head
	 * node's geometry without cancelling the active trail. */
	jump();
	win.cursor = 6;
	update(14, 6, 130, blank);
	assert(trail.active && trail.count == 2);
	assert(trail.nodes[1].w == cursorthickness && trail.nodes[0].w == win.cw);
	clearbuffer(); paint(130); assert(trail.painted);
	trailprepare();
	advance(1000); settled();
}

static void
shapes(void)
{
	Glyph wide = blank;
	wide.mode = ATTR_WIDE;
	fresh(); update(2, 2, 0, wide);
	assert(trail.target[1].x - trail.target[0].x == 2 * win.cw);
	assert(trail.target[2].y - trail.target[1].y == win.ch);
	fresh(); win.cursor = 6; update(2, 2, 0, wide);
	assert(trail.target[1].x - trail.target[0].x == cursorthickness);
	fresh(); win.cursor = 4; update(2, 2, 0, blank);
	assert(trail.target[1].x - trail.target[0].x == win.cw);
	assert(trail.target[2].y - trail.target[1].y == cursorthickness);
	fresh(); win.cursor = 7; update(2, 2, 0, blank);
	assert(!trail.valid && !trail.count); /* Special st glyph cursor is left alone. */
}

static uint32_t
pixel(int x, int y)
{
	return ((uint32_t *)((unsigned char *)pixman_image_get_data(xw.pix) +
		y * pixman_image_get_stride(xw.pix)))[x];
}

static void
clearbuffer(void)
{
	Color c = {.color = {0x1111, 0x2222, 0x3333, 0xffff}, .pixel = 0xff112233};
	wlfillrect(&c, 0, 0, win.w, win.h);
	damageclear(&buffers[0].damage);
}

static int
isdamaged(int x, int y)
{
	for (unsigned int i = 0; i < buffers[0].damage.count; i++) {
		DamageRect r = buffers[0].damage.rects[i];
		if (x >= r.x1 && x < r.x2 && y >= r.y1 && y < r.y2)
			return 1;
	}
	return 0;
}

static void
pixelsandcleanup(void)
{
	int bw = borderpx, bh = borderpx, changed = 0, first, last;
	#if ANYSIZE_PATCH
	bw = win.hborderpx; bh = win.vborderpx;
	#endif
	clearbuffer(); jump(); paint(130);
	assert(trail.painted && trailneedsframe());
	for (int y = 0; y < win.h; y++) {
		for (int x = 0; x < win.w; x++) {
			int target = x >= bw + 14 * win.cw && x < bw + 15 * win.cw &&
				y >= bh + 6 * win.ch && y < bh + 7 * win.ch;
			uint32_t p = pixel(x, y);
			if (target || x < bw || x >= bw + win.tw ||
			    y < bh || y >= bh + win.th)
				assert(p == 0xff112233);
			if (p != 0xff112233) {
				assert(isdamaged(x, y));
				changed++;
			}
		}
	}
	assert(changed > win.cw * win.ch / 2);
	first = (trail.y1 - bh) / win.ch;
	last = (trail.y2 - 1 - bh) / win.ch;
	trailreset(); assert(trailneedsframe());
	trailprepare();
	assert(!trail.painted && !trailneedsframe());
	for (int y = 0; y < ROWS; y++) assert(dirty[y] == (y >= first && y <= last));
	#if REFLOW_PATCH
	/* Rows that scrolling moves take the painted trail with them. */
	memset(dirty, 0, sizeof dirty); jump(); paint(130);
	assert(first > 1 && last < ROWS - 1);
	term.scrolls[0] = (RowScroll){first + 1, ROWS - 1, 1}; term.nscrolls = 1;
	trailprepare();
	for (int y = 0; y < ROWS; y++) assert(dirty[y] == (y >= first && y < last));
	term.scrolls[0] = (RowScroll){0, ROWS - 1, -2};
	memset(dirty, 0, sizeof dirty); jump(); paint(130); trailprepare();
	for (int y = 0; y < ROWS; y++) assert(dirty[y] == (y >= first + 2 && y <= last + 2));
	term.nscrolls = 0; memset(dirty, 0, sizeof dirty);
	#endif
	/* Settle after a painted frame: exactly one restoration, then idle. */
	jump(); paint(130); trailprepare(); update(14, 6, 800, blank); paint(800);
	assert(!trail.active && !trail.painted && !trailneedsframe());
}

static void
lturn_ribbon(void)
{
	int bw = borderpx, bh = borderpx;
	#if ANYSIZE_PATCH
	bw = win.hborderpx; bh = win.vborderpx;
	#endif
	fresh();
	update(2, 2, 0, blank);
	update(2, 8, 100, blank);
	update(20, 8, 100, blank);
	assert(trail.active && trail.count == 3);
	clearbuffer();
	paint(100);
	assert(trail.painted);
	/* Both legs of the L-turn are painted. */
	assert(pixel(bw + 2 * win.cw + win.cw / 2, bh + 5 * win.ch + win.ch / 2) != 0xff112233);
	assert(pixel(bw + 12 * win.cw + win.cw / 2, bh + 8 * win.ch + win.ch / 2) != 0xff112233);
	/* No giant convex hull cutting diagonally across unvisited cells. */
	assert(pixel(bw + 10 * win.cw + win.cw / 2, bh + 4 * win.ch + win.ch / 2) == 0xff112233);
	assert(pixel(bw + 14 * win.cw + win.cw / 2, bh + 5 * win.ch + win.ch / 2) == 0xff112233);
	/* Live cursor rectangle remains untouched. */
	assert(pixel(bw + 20 * win.cw + win.cw / 2, bh + 8 * win.ch + win.ch / 2) == 0xff112233);
	/* Every modified pixel is covered by damage rects. */
	for (int y = 0; y < win.h; y++)
		for (int x = 0; x < win.w; x++)
			if (pixel(x, y) != 0xff112233)
				assert(isdamaged(x, y));
}

static void
coalescing(void)
{
	fresh();
	update(2, 5, 0, blank);
	update(6, 5, 100, blank);
	update(10, 5, 100, blank);
	update(18, 5, 100, blank);
	assert(trail.active && trail.count == 2);

	/* Zig-zag turns past TRAIL_MAX_NODES must never overflow. */
	fresh();
	update(2, 2, 0, blank);
	for (int i = 0; i < TRAIL_MAX_NODES + 8; i++) {
		int x = (i % 2 == 0) ? 2 + (i % 16) : 18 - (i % 12);
		int y = (i % 4 < 2) ? 2 : 8;
		update(x, y, 100, blank);
		assert(trail.count >= 1 && trail.count <= TRAIL_MAX_NODES);
	}
	clearbuffer();
	paint(100);
	assert(trail.painted);
}

static void
reversal(void)
{
	int bw = borderpx, bh = borderpx;
	#if ANYSIZE_PATCH
	bw = win.hborderpx; bh = win.vborderpx;
	#endif
	fresh();
	cursortrailopacity = 0.5;
	update(2, 5, 0, blank);
	update(20, 5, 100, blank);
	update(8, 5, 100, blank);
	assert(trail.active && trail.count == 3);
	clearbuffer();
	paint(100);
	assert(trail.painted);
	/* Overlapping reversal must never exceed cursortrailopacity = 0.5. */
	for (int y = 0; y < win.h; y++) {
		for (int x = 0; x < win.w; x++) {
			uint32_t p = pixel(x, y);
			int r = (p >> 16) & 255;
			assert(r <= 137);
		}
	}
	/* Live cursor at (8, 5) stays untouched. */
	assert(pixel(bw + 8 * win.cw + win.cw / 2, bh + 5 * win.ch + win.ch / 2) == 0xff112233);
}

static int
colspan(int x, int y0, int y1)
{
	int lo = -1, hi = -1;
	for (int y = y0; y < y1; y++) {
		if (pixel(x, y) != 0xff112233) {
			if (lo < 0) lo = y;
			hi = y;
		}
	}
	return lo < 0 ? 0 : (hi - lo + 1);
}

static void
gradient_and_taper(void)
{
	int bw = borderpx, bh = borderpx;
	#if ANYSIZE_PATCH
	bw = win.hborderpx; bh = win.vborderpx;
	#endif
	int cy = bh + 5 * win.ch + win.ch / 2;

	/* Head-to-tail alpha gradient and tail tapering on a horizontal jump. */
	fresh();
	cursortrailopacity = 0.8;
	cursortraildecay[0] = 150;
	cursortraildecay[1] = 300;
	update(2, 5, 0, blank);
	update(20, 5, 100, blank);
	clearbuffer();
	paint(100);
	assert(trail.painted);
	int r_tail = (pixel(bw + 4 * win.cw + win.cw / 2, cy) >> 16) & 255;
	int r_mid  = (pixel(bw + 11 * win.cw + win.cw / 2, cy) >> 16) & 255;
	int r_head = (pixel(bw + 19 * win.cw + win.cw / 2, cy) >> 16) & 255;
	assert(r_tail > 0x11 && r_tail < r_mid && r_mid < r_head);
	int span_tail = colspan(bw + 3 * win.cw + win.cw / 2, bh, bh + win.th);
	int span_mid  = colspan(bw + 11 * win.cw + win.cw / 2, bh, bh + win.th);
	int span_head = colspan(bw + 19 * win.cw + win.cw / 2, bh, bh + win.th);
	assert(span_mid == span_head);
	assert(span_tail > 0 && span_tail < span_mid);

	/* Opacity 0 paints nothing. */
	cursortrailopacity = 0.0;
	clearbuffer();
	paint(100);
	for (int y = 0; y < win.h; y++)
		for (int x = 0; x < win.w; x++)
			assert(pixel(x, y) == 0xff112233);

	/* Full opacity right beside block, beam, and underline cursors,
	 * masking only the live cursor rectangle itself. */
	fresh();
	cursortrailopacity = 1.0;
	update(4, 5, 0, blank);
	update(10, 5, 100, blank);
	trail.color.color.alpha = 0x2000;
	clearbuffer(); paint(100);
	uint32_t headpx = pixel((int)trail.target[0].x - 1, cy);
	assert((headpx >> 24) == 255 && ((headpx >> 16) & 255) >= 245 &&
	       ((headpx >> 8) & 255) <= 2 && (headpx & 255) <= 2);
	assert(pixel((int)trail.target[0].x + 1, cy) == 0xff112233);

	/* Beam cursor: only thin bar rect is masked out. */
	fresh(); win.cursor = 6; cursortrailopacity = 1.0;
	update(4, 5, 0, blank);
	update(16, 5, 100, blank);
	update(6, 5, 100, blank);
	clearbuffer(); paint(100);
	assert(pixel(bw + 6 * win.cw + cursorthickness + 1, cy) != 0xff112233);
	assert(pixel(bw + 6 * win.cw, cy) == 0xff112233);

	/* Underline cursor: only thin bottom rect is masked out. */
	fresh(); win.cursor = 4; cursortrailopacity = 1.0;
	update(10, 2, 0, blank);
	update(10, 8, 100, blank);
	update(10, 4, 100, blank);
	clearbuffer(); paint(100);
	int cx = bw + 10 * win.cw + win.cw / 2;
	assert(pixel(cx, (int)trail.target[0].y - 2) != 0xff112233);
	assert(pixel(cx, (int)trail.target[0].y) == 0xff112233);
}

static void
diagonal_corners(void)
{
	int bw = borderpx, bh = borderpx;
	#if ANYSIZE_PATCH
	bw = win.hborderpx; bh = win.vborderpx;
	#endif
	fresh();
	cursortrailopacity = 0.85;
	update(2, 2, 0, blank);
	update(14, 6, 100, blank);
	clearbuffer();
	paint(100);
	assert(trail.painted);
	int x0 = (int)trail.target[0].x;
	int y0 = (int)trail.target[0].y;
	int w = (int)(trail.target[2].x - trail.target[0].x);
	int h = (int)(trail.target[2].y - trail.target[0].y);
	/* Pixels immediately outside incoming/silhouette corners (TL, BL, TR)
	 * must be wrapped by the ribbon on a down-right diagonal jump. */
	assert(pixel(x0 - 1, y0 - 1) != 0xff112233);
	assert(pixel(x0 - 1, y0 + h - 1) != 0xff112233);
	assert(pixel(x0 + w - 2, y0 - 1) != 0xff112233);
	/* Live cursor interior stays untouched. */
	assert(pixel(x0 + w / 2, y0 + h / 2) == 0xff112233);
	assert(bw >= 0 && bh >= 0);
}

static void
rendercursor(int x, int y, int ox, int oy)
{
	term.c.x = x; term.c.y = y;
	xdrawcursor(x, y, term.line[y][x], ox, oy, term.line[oy][ox]
		#if LIGATURES_PATCH
		, term.line[oy], COLS
		#endif
	);
}

static void
finishfake(void)
{
	lastbuf = curbuf;
	damageclear(&lastbuf->damage);
	curbuf = NULL; xw.draw = NULL;
	xw.pix = NULL;
}

static void
restoration(void)
{
	unsigned char *reference;
	size_t size = buffers[0].size;
	int ox = 14, oy = 6;

	fresh();
	for (int y = 0; y < ROWS; y++) {
		for (int x = 0; x < COLS; x++) {
			cells[y][x] = blank;
			cells[y][x].u = "->!=abcdef"[x % 10];
			cells[y][x].bg = (x / 4 + y) % 3;
		}
		dirty[y] = 1;
	}
	drawregion(0, 0, COLS, ROWS);
	rendercursor(ox, oy, ox, oy);
	reference = xmalloc(size);
	memcpy(reference, (unsigned char *)pixman_image_get_data(xw.pix), size);
	jump(); paint(130); assert(trail.painted);
	finishfake();

	/* Cycle to another buffer. startframe() copies the previous composed
	 * picture; trailprepare() then dirties its rows before drawregion(). */
	buffers[0].busy = 1;
	trailreset();
	assert(xstartdraw());
	assert(curbuf == &buffers[1]);
	drawregion(0, 0, COLS, ROWS);
	rendercursor(ox, oy, ox, oy);
	paint(600);
	assert(!memcmp(reference, (unsigned char *)pixman_image_get_data(xw.pix), size));
	assert(!trailneedsframe());
	finishfake();
	buffers[0].busy = 0;
	free(reference);

	/* A buffer shortage must not expose synthetic dirty rows to ttyread(). */
	jump();
	trail.painted = 1; trail.y1 = borderpx; trail.y2 = win.h - borderpx;
	memset(dirty, 0, sizeof dirty);
	for (int i = 0; i < NBUFFERS; i++) buffers[i].busy = 1;
	assert(!xstartdraw() && presentpending);
	for (int y = 0; y < ROWS; y++) assert(!dirty[y]);
	assert(trail.painted);
	for (int i = 0; i < NBUFFERS; i++) buffers[i].busy = 0;
	trailreset(); assert(xstartdraw());
	assert(!trail.painted && !presentpending);
	finishfake();
}

int
main(void)
{
	assert(FcInit());
	xw.scale = 1;
	xloadfonts("DejaVu Sans Mono:pixelsize=16", 0);
	xloadcols();
	term.row = ROWS; term.col = COLS; term.dirty = dirty; term.line = lines;
	borderpx = 2;
	#if ANYSIZE_PATCH
	win.hborderpx = win.vborderpx = borderpx;
	#endif
	win.tw = COLS * win.cw; win.th = ROWS * win.ch;
	win.w = win.tw + 2 * borderpx; win.h = win.th + 2 * borderpx;
	xw.configured = 1;
	xw.specbuf = xmalloc(COLS * 4 * sizeof(*xw.specbuf));
	#if LIGATURES_PATCH
	xw.specseq = xmalloc(COLS * 4 * sizeof(*xw.specseq));
	#endif
	for (int y = 0; y < ROWS; y++) {
		lines[y] = otherlines[y] = cells[y];
		for (int x = 0; x < COLS; x++) cells[y][x] = blank;
	}
	for (int i = 0; i < 2; i++) {
		ShmBuffer *b = &buffers[i];
		b->buffer = (struct wl_buffer *)(uintptr_t)1;
		b->width = win.w; b->height = win.h; b->stride = win.w * 4;
		b->size = (size_t)b->stride * b->height;
		b->data = calloc(1, b->size); assert(b->data);
		b->pix = pixman_image_create_bits_no_clear(PIXMAN_a8r8g8b8,
			b->width, b->height, b->data, b->stride);
		assert(b->pix);
		b->cr = vec_create(b->pix);
		assert(b->cr);
		damageadd(&b->damage, (DamageRect){0, 0, win.w, win.h});
	}
	/* The unused slot also has a sentinel, so shortage tests never allocate. */
	buffers[2].buffer = (struct wl_buffer *)(uintptr_t)1;
	buffers[2].width = win.w; buffers[2].height = win.h; buffers[2].busy = 1;
	fresh(); assert(xstartdraw());
	timing(); contexts(); screenentry(); restyles(); shapes();
	pixelsandcleanup(); lturn_ribbon(); coalescing(); reversal();
	gradient_and_taper(); diagonal_corners(); restoration();
	for (int i = 0; i < 2; i++) {
		vec_destroy(buffers[i].cr);
		pixman_image_unref(buffers[i].pix);
		free(buffers[i].data);
	}
	free(xw.specbuf);
	#if LIGATURES_PATCH
	free(xw.specseq); free(restoredrows);
	#endif
	xunloadfonts(); free(dc.col);
	fcft_fini();
	FcFini();
	puts("PASS: segmented ribbon, l-turn/no-hull, coalescing/cap, reversal opacity, "
	     "gradient/taper, styles/contexts, TUI screen entry, mode-switch retarget, "
	     "pixels/clipping/damage, text/ligature restoration, buffer rotation/shortage, idle");
	return 0;
}
#else
int main(void) { puts("PASS: patch disabled build"); return 0; }
#endif
