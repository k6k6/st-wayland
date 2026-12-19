/* Headless protocol and pixel-rendering tests for Kitty's Multiple Cursors
 * Protocol (KITTY_MULTI_CURSOR_PATCH). Includes the real st.c and links wl.c
 * compiled with -Dmain=st_program_main; no Wayland display or pty needed. */
#define _GNU_SOURCE
#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef TEST_ST
#include "../st.c"

#define COLS 24
#define ROWS 10

void
test_feed(const char *s)
{
	twrite(s, (int)strlen(s), 0);
}

size_t
test_feed_reply(const char *s, char *out, size_t cap)
{
	int pfd[2], saved_cmdfd = cmdfd;
	ssize_t n;

	assert(pipe(pfd) == 0);
	cmdfd = pfd[1];
	test_feed(s);
	cmdfd = saved_cmdfd;
	close(pfd[1]);
	n = read(pfd[0], out, cap - 1);
	close(pfd[0]);
	assert(n >= 0);
	out[n] = '\0';
	return (size_t)n;
}

void
test_init_cmdfd(void)
{
	cmdfd = open("/dev/null", O_WRONLY);
	assert(cmdfd >= 0);
}

void
test_close_cmdfd(void)
{
	close(cmdfd);
}

#define feed test_feed
#define feed_reply test_feed_reply
#else /* TEST_WL */
#define main st_program_main
#include "../wl.c"
#undef main
#define COLS 24
#define ROWS 10
extern void test_feed(const char *s);
extern size_t test_feed_reply(const char *s, char *out, size_t cap);
extern void test_init_cmdfd(void);
extern void test_close_cmdfd(void);
#define feed test_feed
#define feed_reply test_feed_reply
#endif

#if KITTY_MULTI_CURSOR_PATCH
#ifdef TEST_ST
static void
expect_reply(const char *in, const char *want)
{
	char out[4096];
	feed_reply(in, out, sizeof out);
	if (strcmp(out, want) != 0) {
		fprintf(stderr, "reply mismatch for input:\n  got:  ");
		for (const char *p = out; *p; p++)
			fprintf(stderr, *p == '\033' ? "\\e" : "%c", *p);
		fprintf(stderr, "\n  want: ");
		for (const char *p = want; *p; p++)
			fprintf(stderr, *p == '\033' ? "\\e" : "%c", *p);
		fprintf(stderr, "\n");
		abort();
	}
}

static void
snapshot_grid(uint8_t out[ROWS][COLS])
{
	memset(out, 0, ROWS * COLS);
	for (int y = 0; y < MIN(term.row, ROWS); y++)
		for (int x = 0; x < MIN(term.col, COLS); x++)
			out[y][x] = tmc_cell_shape(x, y);
}

void
protocol_tests(void)
{
	char reply[4096];
	uint8_t g1[ROWS][COLS], g2[ROWS][COLS];

	feed("\033c");
	tresize(COLS, ROWS);
	assert(!tmc_has_cursors());

	/* Support query does not interfere with XTVERSION or DA2. */
	expect_reply("\033[> q", "\033[>1;2;3;29;30;40;100;101 q");
	expect_reply("\033[>q", "\033P>|st-wayland(" VERSION ")\033\\");
	expect_reply("\033[>c", "\033[>0;0;0c");

	/* Empty cursor query & default color query. */
	expect_reply("\033[>100 q", "\033[>100 q");
	expect_reply("\033[>101 q", "\033[>101;30:0;40:0 q");

	/* Point coordinates (2:y:x), main cursor (0), and trailing odd coord ignored. */
	feed("\033[4;5H"); /* 0-based (4, 3) */
	feed("\033[>29;0;2:2:3:9:2:7:11:99 q");
	assert(tmc_cell_shape(4, 3) == MC_FOLLOW);
	assert(tmc_cell_shape(2, 1) == MC_FOLLOW);
	assert(tmc_cell_shape(8, 1) == MC_NONE); /* y=9, x=2 -> wait: 2:2:3 (ok), 9:2 (ok), 7:11 (ok), 99 (ignored) */
	assert(tmc_cell_shape(1, 8) == MC_FOLLOW);
	assert(tmc_cell_shape(10, 6) == MC_FOLLOW);

	/* Clear specific cell and clear all. */
	feed("\033[>0;2:2:3 q");
	assert(tmc_cell_shape(2, 1) == MC_NONE);
	assert(tmc_cell_shape(4, 3) == MC_FOLLOW);
	feed("\033[>0;4 q");
	assert(!tmc_has_cursors());

	/* Shorthand clear CSI > 0 q and CSI > 0 q with no params. */
	feed("\033[>1;2:3:4 q");
	assert(tmc_cell_shape(3, 2) == MC_BLOCK);
	feed("\033[>0 q");
	assert(!tmc_has_cursors());

	/* Rectangles (4:t:l:b:r), clipping, inverted rect ignored, partial tail ignored. */
	feed("\033[>2;4:2:3:3:6:5:1:2 q"); /* trailing 5:1:2 ignored */
	for (int y = 1; y <= 2; y++)
		for (int x = 2; x <= 5; x++)
			assert(tmc_cell_shape(x, y) == MC_BEAM);
	assert(tmc_cell_shape(1, 1) == MC_NONE);
	assert(tmc_cell_shape(0, 4) == MC_NONE);
	/* Inverted rect ignored. */
	feed("\033[>1;4:5:5:2:2 q");
	assert(tmc_cell_shape(3, 3) == MC_NONE);
	/* Out-of-bounds point ignored; partially outside rect clipped. */
	feed("\033[>3;2:99:99;4:9:22:15:30 q");
	assert(tmc_cell_shape(21, 8) == MC_UNDERLINE);
	assert(tmc_cell_shape(23, 9) == MC_UNDERLINE);
	assert(tmc_cell_shape(20, 8) == MC_NONE);

	/* Full-screen rect (4 with no numbers) and clear rect. */
	feed("\033[>1;4 q");
	assert(tmc_cell_shape(0, 0) == MC_BLOCK);
	assert(tmc_cell_shape(COLS - 1, ROWS - 1) == MC_BLOCK);
	feed("\033[>0;4:2:2:9:23 q");
	assert(tmc_cell_shape(0, 0) == MC_BLOCK);
	assert(tmc_cell_shape(5, 5) == MC_NONE);
	feed("\033[>0;4 q");
	assert(!tmc_has_cursors());

	/* Single CSI with >16 semicolon groups and >6 colon subparameters. */
	{
		char big[1024];
		size_t off = 0;
		off += snprintf(big + off, sizeof big - off, "\033[>1;2");
		for (int x = 1; x <= 8; x++)
			off += snprintf(big + off, sizeof big - off, ":1:%d", x);
		for (int y = 2; y <= 10; y++)
			off += snprintf(big + off, sizeof big - off, ";2:%d:1", y);
		for (int y = 2; y <= 10; y++)
			off += snprintf(big + off, sizeof big - off, ";2:%d:2", y);
		off += snprintf(big + off, sizeof big - off, " q");
		feed(big);
		for (int x = 0; x < 8; x++)
			assert(tmc_cell_shape(x, 0) == MC_BLOCK);
		for (int y = 1; y < 10; y++) {
			assert(tmc_cell_shape(0, y) == MC_BLOCK);
			assert(tmc_cell_shape(1, y) == MC_BLOCK);
		}
		feed("\033[>0;4 q");
	}

	/* Round-trip query 100 with points and horizontal runs. */
	feed("\033[>0;4 q");
	feed("\033[>1;2:2:2;4:4:3:4:7 q\033[>2;2:5:1;2:5:2 q\033[>3;2:6:8 q\033[>29;4:8:1:8:4 q");
	snapshot_grid(g1);
	feed_reply("\033[>100 q", reply, sizeof reply);
	assert(strncmp(reply, "\033[>100;", 7) == 0);
	assert(strcmp(reply + strlen(reply) - 2, " q") == 0);
	/* Re-apply each ';SH:...' block after clearing and confirm identical grid. */
	feed("\033[>0;4 q");
	assert(!tmc_has_cursors());
	{
		size_t rlen = strlen(reply);
		char *p = reply + 7; /* after "\033[>100;" */
		reply[rlen - 2] = '\0'; /* strip " q" */
		while (*p) {
			char *next = strchr(p, ';');
			char cmd[2048];
			char *colon = strchr(p, ':');
			assert(colon);
			if (next) *next = '\0';
			*colon = ';';
			snprintf(cmd, sizeof cmd, "\033[>%s q", p);
			feed(cmd);
			if (!next) break;
			p = next + 1;
		}
	}
	snapshot_grid(g2);
	assert(memcmp(g1, g2, sizeof g1) == 0);

	/* Colors 30, 40 and query 101. */
	feed("\033[>30;2:10:20:30 q\033[>40;5:196 q");
	expect_reply("\033[>101 q", "\033[>101;30:2:10:20:30;40:5:196 q");
	feed("\033[>30;1 q\033[>40;1 q");
	expect_reply("\033[>101 q", "\033[>101;30:1;40:1 q");
	feed("\033[>30;0 q\033[>40;0 q");
	expect_reply("\033[>101 q", "\033[>101;30:0;40:0 q");
	feed("\033[>30;2:1:2:3 q\033[>40;2:255:0:0 q");

	/* ED 2, ED 3, ED 22 clear extra cursors but preserve colors. */
	feed("\033[>1;2:3:3 q");
	assert(tmc_has_cursors());
	feed("\033[2J");
	assert(!tmc_has_cursors());
	expect_reply("\033[>101 q", "\033[>101;30:2:1:2:3;40:2:255:0:0 q");

	feed("\033[>1;2:3:3 q");
	feed("\033[3J");
	assert(!tmc_has_cursors());

	feed("\033[>1;2:3:3 q");
	feed("\033[22J");
	assert(!tmc_has_cursors());

	/* Alt-screen enter/exit clears extra cursors. */
	feed("\033[>1;2:3:3 q");
	feed("\033[?1049h");
	assert(!tmc_has_cursors());
	feed("\033[>2;2:4:4 q");
	feed("\033[?1049l");
	assert(!tmc_has_cursors());

	/* Scrolling (IND, RI, LF at bottom, SU, SD) does NOT move or clear extra cursors. */
	feed("\033[>1;2:3:5 q");
	feed("\033[10;1H\n\n\033D\033M\033[2S\033[1T");
	assert(tmc_cell_shape(4, 2) == MC_BLOCK);

	/* Resize preserves in-bounds cursors and drops out-of-bounds cursors. */
	feed("\033[>2;2:9:20 q");
	tresize(10, 6);
	assert(tmc_cell_shape(4, 2) == MC_BLOCK);
	assert(tmc_cell_shape(19, 8) == MC_NONE);
	tresize(COLS, ROWS);
	assert(tmc_cell_shape(4, 2) == MC_BLOCK);

	/* RIS clears cursors AND resets colors. */
	feed("\033c");
	assert(!tmc_has_cursors());
	expect_reply("\033[>101 q", "\033[>101;30:0;40:0 q");
}
#else /* TEST_WL */
extern void protocol_tests(void);

static uint32_t
pix_at(int px, int py)
{
	uint32_t *data = pixman_image_get_data(xw.pix);
	int stride_px = pixman_image_get_stride(xw.pix) / 4;
	return data[py * stride_px + px];
}

static int
count_color_in_cell(int cx, int cy, uint32_t want_rgb)
{
	#if ANYSIZE_PATCH
	int bx = win.hborderpx + cx * win.cw;
	int by = win.vborderpx + cy * win.ch;
	#else
	int bx = borderpx + cx * win.cw;
	int by = borderpx + cy * win.ch;
	#endif
	int count = 0;
	for (int dy = 0; dy < win.ch; dy++)
		for (int dx = 0; dx < win.cw; dx++)
			if ((pix_at(bx + dx, by + dy) & 0x00ffffffu) == want_rgb)
				count++;
	return count;
}

static void
render_scene(void)
{
	for (int y = 0; y < term.row; y++)
		xdrawline(term.line[y], 0, y, term.col);
	xdrawmulticursors(term.c.x, term.c.y);
}

static void
pixel_tests(void)
{
	uint32_t bg_rgb, fg_rgb, cs_rgb;
	int bx, by;

	assert(FcInit());
	xw.scale = 1.0;
	#if ALPHA_PATCH
	alpha = 1.0f;
	opt_alpha = NULL;
	#endif
	xloadfonts("DejaVu Sans Mono:pixelsize=16", 0);
	xloadcols();
	borderpx = 2;
	#if ANYSIZE_PATCH
	win.hborderpx = win.vborderpx = borderpx;
	#endif
	feed("\033c");
	tresize(COLS, ROWS);
	win.tw = COLS * win.cw;
	win.th = ROWS * win.ch;
	win.w = win.tw + 2 * borderpx;
	win.h = win.th + 2 * borderpx;
	win.mode = MODE_VISIBLE | MODE_FOCUSED;
	win.cursor = 2; /* steady block */
	xw.specbuf = xmalloc(COLS * 4 * sizeof(*xw.specbuf));
	#if LIGATURES_PATCH
	xw.specseq = xmalloc(COLS * 4 * sizeof(*xw.specseq));
	#endif
	xw.pix = pixman_image_create_bits(PIXMAN_a8r8g8b8, win.w, win.h, NULL, 0);
	assert(xw.pix);
	xw.draw = vec_create(xw.pix);
	assert(xw.draw);

	bg_rgb = (uint32_t)(dc.col[defaultbg].pixel & 0x00ffffffu);
	fg_rgb = (uint32_t)(dc.col[defaultfg].pixel & 0x00ffffffu);
	cs_rgb = (uint32_t)(dc.col[defaultcs].pixel & 0x00ffffffu);

	/* Put visible text on row 1, col 1..6. */
	feed("\033[2;2HABCDEF\033[1;1H");
	/* 1. Shapes: block (1), beam (2), underline (3), follow-main (29). */
	feed("\033[>1;2:2:2 q\033[>2;2:2:3 q\033[>3;2:2:4 q\033[>29;2:2:5 q");
	render_scene();
	assert(count_color_in_cell(1, 1, cs_rgb) > win.cw * win.ch / 2); /* block fills cell */
	/* Beam is left strip only. */
	#if ANYSIZE_PATCH
	bx = win.hborderpx + 2 * win.cw;
	by = win.vborderpx + 1 * win.ch;
	#else
	bx = borderpx + 2 * win.cw;
	by = borderpx + 1 * win.ch;
	#endif
	assert((pix_at(bx, by + win.ch / 2) & 0x00ffffffu) == cs_rgb);
	assert((pix_at(bx + win.cw - 1, by + win.ch / 2) & 0x00ffffffu) == bg_rgb);
	/* Underline is bottom strip only. */
	#if ANYSIZE_PATCH
	bx = win.hborderpx + 3 * win.cw;
	#else
	bx = borderpx + 3 * win.cw;
	#endif
	assert((pix_at(bx + win.cw / 2, by + win.ch - 1) & 0x00ffffffu) == cs_rgb);
	assert((pix_at(bx + win.cw / 2, by) & 0x00ffffffu) == bg_rgb);
	/* Follow-main (29) follows win.cursor=2 (block), then 4 (underline), then 6 (beam). */
	assert(count_color_in_cell(4, 1, cs_rgb) > win.cw * win.ch / 2);
	win.cursor = 4;
	render_scene();
	#if ANYSIZE_PATCH
	bx = win.hborderpx + 4 * win.cw;
	#else
	bx = borderpx + 4 * win.cw;
	#endif
	assert((pix_at(bx + win.cw / 2, by + win.ch - 1) & 0x00ffffffu) == cs_rgb);
	assert((pix_at(bx + win.cw / 2, by) & 0x00ffffffu) == bg_rgb);
	win.cursor = 6;
	render_scene();
	assert((pix_at(bx, by + win.ch / 2) & 0x00ffffffu) == cs_rgb);
	assert((pix_at(bx + win.cw - 1, by + win.ch / 2) & 0x00ffffffu) == bg_rgb);
	win.cursor = 2;

	/* 2. Extra cursors stay visible even when main cursor is hidden (MODE_HIDE). */
	win.mode |= MODE_HIDE;
	feed("\033[1;1H\033[>1;2:1:1 q");
	render_scene();
	assert(count_color_in_cell(0, 0, cs_rgb) > win.cw * win.ch / 2);
	win.mode &= ~MODE_HIDE;

	/* 3. Custom RGB cursor color (40;2:255:0:0). */
	feed("\033[>0;4 q\033[>40;2:255:0:0 q\033[>1;2:2:2 q");
	render_scene();
	assert(count_color_in_cell(1, 1, 0xff0000u) > win.cw * win.ch / 2);

	/* 4. Special reverse video (40;1) ignores 30 color and uses cell fg as cursor bg. */
	feed("\033[>0;4 q\033[38;2;0;200;100;48;2;10;20;30m\033[3;2HX\033[0m");
	feed("\033[>30;2:255;255;0 q\033[>40;1 q\033[>1;2:3:2 q");
	render_scene();
	assert(count_color_in_cell(1, 2, 0x00c864u) > win.cw * win.ch / 2);
	assert(count_color_in_cell(1, 2, 0xffff00u) == 0);

	/* 5. Partial reverse (30;1) with custom cursor bg (40;2:200:0:200). */
	feed("\033[>0;4 q\033[>40;2:200;0;200 q\033[>30;1 q\033[>1;2:3:2 q");
	render_scene();
	assert(count_color_in_cell(1, 2, 0xc800c8u) == 0); /* semicolon in 40 token ignored! */
	feed("\033[>0;4 q\033[>40;2:200:0:200 q\033[>30;1 q\033[>1;2:3:2 q");
	render_scene();
	assert(count_color_in_cell(1, 2, 0xc800c8u) > win.cw * win.ch / 2);
	assert(count_color_in_cell(1, 2, 0x0a141eu) > 0);

	/* 6. Unfocused hollow outline, and clean restoration after clearing. */
	feed("\033[>0;4 q\033[>40;2:255:0:0 q\033[>1;2:2:2 q");
	win.mode &= ~MODE_FOCUSED;
	render_scene();
	#if ANYSIZE_PATCH
	bx = win.hborderpx + 1 * win.cw;
	by = win.vborderpx + 1 * win.ch;
	#else
	bx = borderpx + 1 * win.cw;
	by = borderpx + 1 * win.ch;
	#endif
	assert((pix_at(bx, by) & 0x00ffffffu) == 0xff0000u);
	assert((pix_at(bx + win.cw / 2, by + win.ch / 2) & 0x00ffffffu) != 0xff0000u);
	win.mode |= MODE_FOCUSED;

	feed("\033[>0;4 q");
	render_scene();
	assert(count_color_in_cell(1, 1, 0xff0000u) == 0);

	/* 7. Blink lock under BLINKING_CURSOR_PATCH. */
	#if BLINKING_CURSOR_PATCH
	feed("\033[>40;2:255:0:0 q\033[>1;2:2:2 q");
	win.cursor = 1; /* blinking block */
	win.mode |= MODE_BLINK;
	render_scene();
	assert(count_color_in_cell(1, 1, 0xff0000u) == 0);
	win.mode &= ~MODE_BLINK;
	render_scene();
	assert(count_color_in_cell(1, 1, 0xff0000u) > win.cw * win.ch / 2);
	#endif

	(void)fg_rgb;
	vec_destroy(xw.draw);
	pixman_image_unref(xw.pix);
	xw.pix = NULL;
	free(xw.specbuf);
	#if LIGATURES_PATCH
	free(xw.specseq);
	#endif
}
#endif /* TEST_WL */
#endif /* KITTY_MULTI_CURSOR_PATCH */

#ifndef TEST_ST
int
main(void)
{
	setlocale(LC_CTYPE, "");
	win.cw = 10;
	win.ch = 20;
	selinit();
	tnew(COLS, ROWS);
	test_init_cmdfd();
	#if KITTY_MULTI_CURSOR_PATCH
	protocol_tests();
	pixel_tests();
	puts("PASS: Kitty multiple cursors protocol, queries, lifecycle, resize, shapes, colors, focus, blink");
	#else
	/* When disabled, XTVERSION/DA2 still work. */
	{
		char out[256];
		feed_reply("\033[>q", out, sizeof out);
		assert(strcmp(out, "\033P>|st-wayland(" VERSION ")\033\\") == 0);
	}
	puts("PASS: Kitty multiple cursors disabled build");
	#endif
	test_close_cmdfd();
	return 0;
}
#endif
