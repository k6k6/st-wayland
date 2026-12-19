/* Headless tests for Wayland native DnD, XDG_TOPLEVEL_STATE_SUSPENDED, and
 * wl_surface_set_opaque_region. Includes the real wl.c with Wayland protocol
 * calls stubbed locally. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

/* Fake opaque handles */
static int fake_display, fake_compositor, fake_surface, fake_region;
static int fake_framecb, fake_offer1, fake_offer2, fake_offer3;

/* Mock tracking */
static int ack_count, commit_count, frame_count, frame_destroy_count;
static int region_create_count, region_add_count, region_destroy_count;
static int region_x, region_y, region_w, region_h;
static int opaque_set_count, last_opaque_nonnull;

static int offer_accept_count, offer_set_actions_count, offer_finish_count;
static int offer_destroy_count, offer_receive_count;
static char last_accept_mime[128];
static char last_receive_mime[128];
static uint32_t last_dnd_actions, last_pref_action;
static int last_receive_fd = -1;
static void *offer_userdata_slot;

static char tty_out[8192];
static size_t tty_out_len;

static void test_ack_configure(struct xdg_surface *s, uint32_t serial) {
	(void)s; (void)serial;
	ack_count++;
}
static void test_surface_commit(struct wl_surface *s) {
	(void)s;
	commit_count++;
}
static struct wl_callback *test_surface_frame(struct wl_surface *s) {
	(void)s;
	frame_count++;
	return (struct wl_callback *)&fake_framecb;
}
static int test_callback_add_listener(struct wl_callback *cb,
		const struct wl_callback_listener *l, void *d) {
	(void)cb; (void)l; (void)d;
	return 0;
}
static void test_callback_destroy(struct wl_callback *cb) {
	(void)cb;
	frame_destroy_count++;
}
static void test_surface_attach(struct wl_surface *s, struct wl_buffer *b,
		int32_t x, int32_t y) {
	(void)s; (void)b; (void)x; (void)y;
}
static void test_surface_damage_buffer(struct wl_surface *s, int32_t x,
		int32_t y, int32_t w, int32_t h) {
	(void)s; (void)x; (void)y; (void)w; (void)h;
}
static void test_surface_set_buffer_scale(struct wl_surface *s, int32_t sc) {
	(void)s; (void)sc;
}
static void test_surface_set_opaque_region(struct wl_surface *s,
		struct wl_region *r) {
	(void)s;
	opaque_set_count++;
	last_opaque_nonnull = (r != NULL);
}
static struct wl_region *test_compositor_create_region(struct wl_compositor *c) {
	(void)c;
	region_create_count++;
	return (struct wl_region *)&fake_region;
}
static void test_region_add(struct wl_region *r, int32_t x, int32_t y,
		int32_t w, int32_t h) {
	(void)r;
	region_add_count++;
	region_x = x; region_y = y; region_w = w; region_h = h;
}
static void test_region_destroy(struct wl_region *r) {
	(void)r;
	region_destroy_count++;
}
static int test_display_flush(struct wl_display *d) {
	(void)d;
	return 0;
}
static void test_offer_accept(struct wl_data_offer *o, uint32_t serial,
		const char *mime) {
	(void)o; (void)serial;
	offer_accept_count++;
	if (mime) {
		strncpy(last_accept_mime, mime, sizeof last_accept_mime - 1);
		last_accept_mime[sizeof last_accept_mime - 1] = '\0';
	} else {
		last_accept_mime[0] = '\0';
	}
}
static void test_offer_set_actions(struct wl_data_offer *o, uint32_t dnd_actions,
		uint32_t pref_action) {
	(void)o;
	offer_set_actions_count++;
	last_dnd_actions = dnd_actions;
	last_pref_action = pref_action;
}
static void test_offer_receive(struct wl_data_offer *o, const char *mime, int32_t fd) {
	(void)o;
	offer_receive_count++;
	strncpy(last_receive_mime, mime, sizeof last_receive_mime - 1);
	last_receive_mime[sizeof last_receive_mime - 1] = '\0';
	if (last_receive_fd >= 0)
		close(last_receive_fd);
	last_receive_fd = dup(fd);
	assert(last_receive_fd >= 0);
}
static void test_offer_finish(struct wl_data_offer *o) {
	(void)o;
	offer_finish_count++;
}
static void test_offer_destroy(struct wl_data_offer *o) {
	(void)o;
	offer_destroy_count++;
}
static void *test_offer_get_user_data(struct wl_data_offer *o) {
	(void)o;
	return offer_userdata_slot;
}
static int test_offer_add_listener(struct wl_data_offer *o,
		const struct wl_data_offer_listener *l, void *d) {
	(void)o; (void)l;
	offer_userdata_slot = d;
	return 0;
}
static void test_ttywrite(const char *s, size_t n, int may_echo) {
	(void)may_echo;
	assert(tty_out_len + n < sizeof tty_out);
	memcpy(tty_out + tty_out_len, s, n);
	tty_out_len += n;
	tty_out[tty_out_len] = '\0';
}

#define xdg_surface_ack_configure test_ack_configure
#define wl_surface_commit test_surface_commit
#define wl_surface_frame test_surface_frame
#define wl_callback_add_listener test_callback_add_listener
#define wl_callback_destroy test_callback_destroy
#define wl_surface_attach test_surface_attach
#define wl_surface_damage_buffer test_surface_damage_buffer
#define wl_surface_set_buffer_scale test_surface_set_buffer_scale
#define wl_surface_set_opaque_region test_surface_set_opaque_region
#define wl_compositor_create_region test_compositor_create_region
#define wl_region_add test_region_add
#define wl_region_destroy test_region_destroy
#define wl_display_flush test_display_flush
#define wl_data_offer_accept test_offer_accept
#define wl_data_offer_set_actions test_offer_set_actions
#define wl_data_offer_receive test_offer_receive
#define wl_data_offer_finish test_offer_finish
#define wl_data_offer_destroy test_offer_destroy
#define wl_data_offer_get_user_data test_offer_get_user_data
#define wl_data_offer_add_listener test_offer_add_listener
#define ttywrite test_ttywrite
#define main st_program_main
#include "../wl.c"
#undef main
#undef ttywrite
#undef wl_data_offer_add_listener
#undef wl_data_offer_get_user_data
#undef wl_data_offer_destroy
#undef wl_data_offer_finish
#undef wl_data_offer_receive
#undef wl_data_offer_set_actions
#undef wl_data_offer_accept
#undef wl_display_flush
#undef wl_region_destroy
#undef wl_region_add
#undef wl_compositor_create_region
#undef wl_surface_set_opaque_region
#undef wl_surface_set_buffer_scale
#undef wl_surface_damage_buffer
#undef wl_surface_attach
#undef wl_callback_destroy
#undef wl_callback_add_listener
#undef wl_surface_frame
#undef wl_surface_commit
#undef xdg_surface_ack_configure

static int dirty[4];
static void reset_tty(void) { tty_out_len = 0; tty_out[0] = '\0'; }

static void
send_config(int w, int h, uint32_t *states, size_t nstates, uint32_t serial)
{
	uint32_t empty = 0;
	struct wl_array arr = { .size = nstates * sizeof(*states),
		.data = nstates ? states : &empty };
	toplevel_configure(NULL, NULL, w, h, &arr);
	xdgsurface_configure(NULL, NULL, serial);
}

static void
drain_dnd_fd(const char *data, size_t len)
{
	assert(last_receive_fd >= 0);
	assert(write(last_receive_fd, data, len) == (ssize_t)len);
	close(last_receive_fd);
	last_receive_fd = -1;
	while (dndrx.fd >= 0)
		dndread();
}

static void
test_dnd_uri_and_text(void)
{
	char uri_payload[512];
	char host[_POSIX_HOST_NAME_MAX];
	struct wl_data_offer *o;
	OfferData *od;

	datadevmgrversion = 3;
	xw.dpy = (struct wl_display *)&fake_display;
	if (gethostname(host, sizeof host) < 0)
		host[0] = '\0';

	/* 1. Offer with both text/plain and text/uri-list:
	 * clipboard picks text/plain;charset=utf-8, DnD picks text/uri-list. */
	o = (struct wl_data_offer *)&fake_offer1;
	datadevice_data_offer(NULL, NULL, o);
	od = offer_userdata_slot;
	dataoffer_offer(od, o, "text/plain;charset=utf-8");
	dataoffer_offer(od, o, "text/uri-list");
	assert(strcmp(od->mime, "text/plain;charset=utf-8") == 0);
	assert(strcmp(od->dndmime, "text/uri-list") == 0);

	datadevice_enter(NULL, NULL, 10, NULL, 0, 0, o);
	assert(offer_set_actions_count == 1);
	assert(last_dnd_actions == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
	assert(last_pref_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
	assert(strcmp(last_accept_mime, "text/uri-list") == 0);

	datadevice_drop(NULL, NULL);
	assert(offer_receive_count == 1);
	assert(strcmp(last_receive_mime, "text/uri-list") == 0);

	/* Test local file, localhost, remote host, comment, spaces, quotes, %0a, %00, https */
	snprintf(uri_payload, sizeof uri_payload,
		"# comment line\r\n"
		"\r\n"
		"file:///tmp/simple.txt\r\n"
		"file://localhost/tmp/my%%20file'1.txt\r\n"
		"file://%s/tmp/bad%%0aname%%00end\r\n"
		"file://otherhost.example/share/doc\r\n"
		"https://example.com/a?b=1&c=2\r\n",
		host[0] ? host : "localhost");

	reset_tty();
	win.mode &= ~MODE_BRCKTPASTE;
	drain_dnd_fd(uri_payload, strlen(uri_payload));
	assert(offer_finish_count == 1);
	assert(offer_destroy_count == 1);
	assert(strcmp(tty_out,
		"/tmp/simple.txt "
		"'/tmp/my file'\\''1.txt' "
		"'/tmp/bad\nnameend' "
		"file://otherhost.example/share/doc "
		"'https://example.com/a?b=1&c=2'") == 0);

	/* 2. Plain text with bracketed paste on and newline -> CR */
	o = (struct wl_data_offer *)&fake_offer2;
	datadevice_data_offer(NULL, NULL, o);
	od = offer_userdata_slot;
	dataoffer_offer(od, o, "text/plain;charset=utf-8");
	datadevice_enter(NULL, NULL, 11, NULL, 0, 0, o);
	assert(strcmp(last_accept_mime, "text/plain;charset=utf-8") == 0);
	datadevice_drop(NULL, NULL);
	reset_tty();
	win.mode |= MODE_BRCKTPASTE;
	drain_dnd_fd("hello\nworld\n", 12);
	assert(offer_finish_count == 2);
	assert(strcmp(tty_out, "\033[200~hello\rworld\r\033[201~") == 0);

	/* 3. Unsupported MIME refused and destroyed on leave */
	o = (struct wl_data_offer *)&fake_offer3;
	datadevice_data_offer(NULL, NULL, o);
	od = offer_userdata_slot;
	dataoffer_offer(od, o, "image/png");
	datadevice_enter(NULL, NULL, 12, NULL, 0, 0, o);
	assert(last_accept_mime[0] == '\0');
	int prev_destroy = offer_destroy_count;
	datadevice_leave(NULL, NULL);
	assert(offer_destroy_count == prev_destroy + 1);
	assert(dnd.offer == NULL);
}

static void
test_suspended_and_opaque_region(void)
{
	uint32_t st_susp[] = { XDG_TOPLEVEL_STATE_SUSPENDED };
	uint32_t st_fs[] = { XDG_TOPLEVEL_STATE_FULLSCREEN };
	ShmBuffer buf;

	xw.compositor = (struct wl_compositor *)&fake_compositor;
	xw.win = (struct wl_surface *)&fake_surface;
	xw.scale = 2.0;
	xw.lw = 100; xw.lh = 50;
	win.w = 200; win.h = 100;
	xw.configured = 0;
	win.mode = 0;
	issuspended = pendingsuspended = 0;
	opaqueregion_set = -1;
	framecb = NULL;
	memset(&buf, 0, sizeof buf);
	buf.pix = pixman_image_create_bits(PIXMAN_a8r8g8b8, 200, 100, NULL, 0);
	buf.cr = vec_create(buf.pix);
	assert(buf.pix && buf.cr);

	/* Born suspended: first configure marks visible for initial map commit. */
	send_config(100, 50, st_susp, 1, 1);
	assert(xw.configured == 1);
	assert(IS_SET(MODE_VISIBLE));
	assert(issuspended == 1);

	/* Initial present commits without scheduling framecb, then clears VISIBLE. */
	curbuf = &buf;
	int prev_frame = frame_count, prev_commit = commit_count;
	present();
	assert(commit_count == prev_commit + 1);
	assert(frame_count == prev_frame);
	assert(!IS_SET(MODE_VISIBLE));
	/* Translucent alpha < 1.0 => NULL opaque region. */
	assert(opaque_set_count == 1 && last_opaque_nonnull == 0);

	/* Become visible again => sets VISIBLE and tfulldirt(). */
	memset(dirty, 0, sizeof dirty);
	send_config(100, 50, NULL, 0, 2);
	assert(IS_SET(MODE_VISIBLE));
	assert(issuspended == 0);
	for (int y = 0; y < 4; y++) assert(dirty[y] == 1);

	/* Visible present schedules framecb. */
	curbuf = &buf;
	buf.busy = 0;
	present();
	assert(frame_count == prev_frame + 1);
	assert(framecb != NULL);
	/* Unchanged translucent state skips redundant opaque region call. */
	assert(opaque_set_count == 1);

	/* Go suspended: clears VISIBLE, destroys framecb, commits ack_configure. */
	prev_commit = commit_count;
	send_config(120, 60, st_susp, 1, 3);
	assert(!IS_SET(MODE_VISIBLE));
	assert(issuspended == 1);
	assert(framecb == NULL && frame_destroy_count == 1);
	assert(commit_count == prev_commit + 1);
	assert(xw.lw == 120 && xw.lh == 60);

	/* Fullscreen at scale 2.0 => opaque region in LOGICAL coords (120x60). */
	send_config(120, 60, st_fs, 1, 4);
	assert(IS_SET(MODE_VISIBLE) && issuspended == 0);
	curbuf = &buf; buf.busy = 0;
	present();
	assert(opaque_set_count == 2 && last_opaque_nonnull == 1);
	assert(region_create_count == 1 && region_add_count == 1 && region_destroy_count == 1);
	assert(region_x == 0 && region_y == 0 && region_w == 120 && region_h == 60);

	/* Same fullscreen size => cached (no new region). */
	curbuf = &buf; buf.busy = 0;
	present();
	assert(opaque_set_count == 2 && region_create_count == 1);

	/* Resize while fullscreen => updates opaque region to new logical size. */
	send_config(150, 80, st_fs, 1, 5);
	curbuf = &buf; buf.busy = 0;
	present();
	assert(opaque_set_count == 3 && region_create_count == 2);
	assert(region_w == 150 && region_h == 80);

	/* Exit fullscreen (alpha < 1.0) => clears opaque region back to NULL. */
	send_config(150, 80, NULL, 0, 6);
	curbuf = &buf; buf.busy = 0;
	present();
	assert(opaque_set_count == 4 && last_opaque_nonnull == 0);

	/* Set alpha = 1.0 without fullscreen => opaque region set. */
	alpha = 1.0f;
	opt_alpha = NULL;
	curbuf = &buf; buf.busy = 0;
	present();
	assert(opaque_set_count == 5 && last_opaque_nonnull == 1);
	assert(region_w == 150 && region_h == 80);

	if (framecb) { test_callback_destroy(framecb); framecb = NULL; }
	vec_destroy(buf.cr);
	pixman_image_unref(buf.pix);
}

int
main(void)
{
	term.row = 4; term.col = 3; term.dirty = dirty;
	win.cw = win.ch = 8;
	xw.scale = 1.0;
	alpha = 0.8f;
	opt_alpha = NULL;
	xloadcols();
	test_dnd_uri_and_text();
	test_suspended_and_opaque_region();
	free(dc.col);
	puts("PASS: Wayland DnD (uri-list/plain/quoting/v3/refuse), SUSPENDED lifecycle, opaque region caching & logical coords");
	return 0;
}
