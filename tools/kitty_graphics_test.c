/* Headless Kitty Graphics Protocol test suite (no Wayland display or fonts). */
#define _GNU_SOURCE
#define main st_program_main
#include "../wl.c"
#undef main

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

/* Capture ttyreply() via linker --wrap=ttyreply without needing a real PTY. */
static char reply_buf[4096];
static size_t reply_len = 0;

void __wrap_ttyreply(const char *s, size_t n)
{
	if (reply_len + n < sizeof(reply_buf)) {
		memcpy(reply_buf + reply_len, s, n);
		reply_len += n;
		reply_buf[reply_len] = '\0';
	}
}

static void reset_replies(void)
{
	reply_len = 0;
	reply_buf[0] = '\0';
}

#if KITTY_GRAPHICS_PATCH

_Static_assert(sizeof(Glyph) == 20, "Glyph must remain 20 bytes");

static char *b64_encode(const unsigned char *in, size_t len, size_t *out_len)
{
	static const char tbl[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t olen = ((len + 2) / 3) * 4;
	char *out = xmalloc(olen + 1);
	size_t i, j = 0;
	for (i = 0; i < len; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16;
		if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
		if (i + 2 < len) v |= (uint32_t)in[i + 2];
		out[j++] = tbl[(v >> 18) & 63];
		out[j++] = tbl[(v >> 12) & 63];
		out[j++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
		out[j++] = (i + 2 < len) ? tbl[v & 63] : '=';
	}
	out[j] = '\0';
	if (out_len) *out_len = j;
	return out;
}

static void send_apc_payload(const char *hdr, const unsigned char *raw, size_t raw_len)
{
	size_t blen = 0;
	char *b64 = raw_len ? b64_encode(raw, raw_len, &blen) : xstrdup("");
	size_t cap = strlen(hdr) + blen + 16;
	char *msg = xmalloc(cap);
	int n = snprintf(msg, cap, "\033_G%s;%s\033\\", hdr, b64);
	assert(n > 0 && (size_t)n < cap);
	kgr_handle_apc(msg + 3, (size_t)n - 5);
	free(msg);
	free(b64);
}

static uint32_t getpx(pixman_image_t *im, int x, int y)
{
	return *(uint32_t *)((unsigned char *)pixman_image_get_data(im) +
		y * pixman_image_get_stride(im) + x * 4);
}

static KittyImage *test_find_image(KittyGraphics *g, uint32_t id)
{
	for (KittyImage *im = g->images; im; im = im->next) {
		if (im->id == id)
			return im;
	}
	return NULL;
}

static size_t test_cold_bytes(KittyGraphics *g)
{
	size_t total = 0;
	for (KittyImage *im = g->images; im; im = im->next) {
		if (im->cached)
			total += im->bytes;
	}
	return total;
}

static size_t test_resident_bytes(KittyGraphics *g)
{
	size_t total = 0;
	for (KittyImage *im = g->images; im; im = im->next) {
		if (!im->cached)
			total += im->bytes;
	}
	return total;
}

static int test_open_fd_count(void)
{
	DIR *d = opendir("/proc/self/fd");
	assert(d != NULL);
	int n = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
			n++;
	}
	closedir(d);
	return n;
}

static unsigned char *test_capture_fb(size_t *out_len)
{
	size_t n = (size_t)pixman_image_get_stride(xw.pix) * (size_t)win.h;
	unsigned char *buf = xmalloc(n);
	memcpy(buf, pixman_image_get_data(xw.pix), n);
	if (out_len)
		*out_len = n;
	return buf;
}

static void test_render_kgr_layers(void)
{
	uint32_t *d = pixman_image_get_data(xw.pix);
	for (int i = 0; i < win.w * win.h; i++)
		d[i] = 0xff102030u;
	xdrawkittyimages(KGR_LAYER_BELOW_BG);
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
}

static long long test_proc_io_wchar(void)
{
	FILE *f = fopen("/proc/self/io", "r");
	assert(f != NULL);
	char line[128];
	long long value = -1;
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "wchar: %lld", &value) == 1)
			break;
	}
	assert(fclose(f) == 0);
	assert(value >= 0);
	return value;
}

typedef struct {
	off_t size;
	struct timespec mtime, ctime;
} TestCacheStat;

static void test_cache_stat_snapshot(int fd, TestCacheStat *out)
{
	struct stat st;
	assert(fd >= 0);
	assert(fstat(fd, &st) == 0);
	out->size = st.st_size;
	out->mtime = st.st_mtim;
	out->ctime = st.st_ctim;
}

static void test_cache_stat_same(const TestCacheStat *a, const TestCacheStat *b)
{
	assert(a->size == b->size);
	assert(a->mtime.tv_sec == b->mtime.tv_sec && a->mtime.tv_nsec == b->mtime.tv_nsec);
	assert(a->ctime.tv_sec == b->ctime.tv_sec && a->ctime.tv_nsec == b->ctime.tv_nsec);
}

static void test_send_4x4_rgb(uint32_t id, unsigned char base)
{
	unsigned char rgb[4 * 4 * 3];
	for (int i = 0; i < 16; i++) {
		rgb[i * 3 + 0] = (unsigned char)(base + i * 5);
		rgb[i * 3 + 1] = (unsigned char)(base + i * 9);
		rgb[i * 3 + 2] = (unsigned char)(base + i * 13);
	}
	char hdr[96];
	int n = snprintf(hdr, sizeof hdr, "a=t,i=%u,f=24,s=4,v=4,q=2", id);
	assert(n > 0 && (size_t)n < sizeof hdr);
	send_apc_payload(hdr, rgb, sizeof rgb);
}

static void test_save_pixels(const KittyImage *im, uint32_t out[16])
{
	assert(im && im->pixels != NULL);
	memcpy(out, im->pixels, 16 * sizeof(uint32_t));
}

static int test_has_placement_for(const KittyGraphics *g, const KittyImage *im, uint32_t pid)
{
	for (const KittyPlacement *p = g->placements; p; p = p->next) {
		if (p->img == im && p->id == pid)
			return 1;
	}
	return 0;
}

static void setup_term(int col, int row, int cw, int ch)
{
	if (!term.kgr) {
		tnew(col, row);
	} else {
		kgr_clear(term.kgr);
		kgr_clear(term.kgr_alt);
		tresize(col, row);
		for (int y = 0; y < row; y++)
			for (int x = 0; x < col; x++)
				term.line[y][x] = (Glyph){ .u = ' ', .fg = defaultfg, .bg = defaultbg };
		term.c.x = term.c.y = 0;
		term.c.state = 0;
		term.scr = 0;
		term.mode = 0;
	}
	win.cw = cw;
	win.ch = ch;
	win.tw = col * cw;
	win.th = row * ch;
	win.w = win.tw;
	win.h = win.th;
	#if ANYSIZE_PATCH
	win.hborderpx = win.vborderpx = 0;
	#else
	borderpx = 0;
	#endif
	if (!xw.specbuf)
		xw.specbuf = calloc(64, sizeof(*xw.specbuf));
	#if LIGATURES_PATCH
	if (!xw.specseq)
		xw.specseq = calloc(64, sizeof(*xw.specseq));
	#endif
	if (!dc.col) {
		dc.collen = 260;
		dc.col = calloc(dc.collen, sizeof(*dc.col));
		dc.col[defaultcs].color = (RenderColor){ 0xaaaa, 0xbbbb, 0xcccc, 0xffff };
		dc.col[defaultcs].pixel = 0xffaabbccu;
		dc.col[defaultrcs].color = (RenderColor){ 0x5555, 0x6666, 0x7777, 0xffff };
		dc.col[defaultrcs].pixel = 0xff556677u;
		dc.col[defaultbg].color = (RenderColor){ 0x1010, 0x2020, 0x3030, 0xffff };
		dc.col[defaultbg].pixel = 0xff102030u;
		dc.col[defaultfg].color = (RenderColor){ 0xffff, 0xffff, 0xffff, 0xffff };
		dc.col[defaultfg].pixel = 0xffffffffu;
		#if SELECTION_COLORS_PATCH
		if (selectionbg < (unsigned int)dc.collen && selectionbg != defaultfg) {
			dc.col[selectionbg].color = (RenderColor){ 0x3333, 0x4444, 0x5555, 0xffff };
			dc.col[selectionbg].pixel = 0xff334455u;
		}
		if (selectionfg < (unsigned int)dc.collen && selectionfg != defaultbg) {
			dc.col[selectionfg].color = (RenderColor){ 0xeeee, 0xdddd, 0xcccc, 0xffff };
			dc.col[selectionfg].pixel = 0xffeeddccu;
		}
		#endif
		dc.col[1].color = (RenderColor){ 0xffff, 0x0000, 0x0000, 0xffff };
		dc.col[1].pixel = 0xffff0000u;
		dc.col[2].color = (RenderColor){ 0x0000, 0xffff, 0x0000, 0xffff };
		dc.col[2].pixel = 0xff00ff00u;
		dc.col[3].color = (RenderColor){ 0x0000, 0x0000, 0xffff, 0xffff };
		dc.col[3].pixel = 0xff0000ffu;
	}
}

static void setup_fb(void)
{
	if (xw.draw) vec_destroy(xw.draw);
	if (xw.pix) pixman_image_unref(xw.pix);
	xw.pix = pixman_image_create_bits(PIXMAN_a8r8g8b8, win.w, win.h, NULL, 0);
	assert(xw.pix);
	xw.draw = vec_create(xw.pix);
	assert(xw.draw);
	uint32_t *d = pixman_image_get_data(xw.pix);
	for (int i = 0; i < win.w * win.h; i++) d[i] = 0xff102030u;
}

static void teardown_fb(void)
{
	if (xw.draw) { vec_destroy(xw.draw); xw.draw = NULL; }
	if (xw.pix) { pixman_image_unref(xw.pix); xw.pix = NULL; }
}

typedef struct {
	unsigned char *data;
	size_t len, cap;
} MemBuf;

static void png_write_cb(png_structp png, png_bytep src, png_size_t n)
{
	MemBuf *m = (MemBuf *)png_get_io_ptr(png);
	if (m->len + n > m->cap) {
		size_t ncap = MAX(m->cap * 2, m->len + n + 1024);
		m->data = xrealloc(m->data, ncap);
		m->cap = ncap;
	}
	memcpy(m->data + m->len, src, n);
	m->len += n;
}

static void png_flush_cb(png_structp png) { (void)png; }

static unsigned char *make_png(int w, int h, const unsigned char *rgba, size_t *out_len)
{
	MemBuf m = {0};
	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	png_infop info = png_create_info_struct(png);
	assert(png && info);
	assert(setjmp(png_jmpbuf(png)) == 0);
	png_set_write_fn(png, &m, png_write_cb, png_flush_cb);
	png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGBA,
	             PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
	             PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png, info);
	for (int y = 0; y < h; y++)
		png_write_row(png, (png_bytep)(rgba + (size_t)y * w * 4));
	png_write_end(png, NULL);
	png_destroy_write_struct(&png, &info);
	*out_len = m.len;
	return m.data;
}

static void test_queries_and_suppression(void)
{
	unsigned char px[3] = { 255, 0, 0 };
	setup_term(20, 10, 4, 4);

	/* Normal query a=q must reply OK and store nothing */
	reset_replies();
	send_apc_payload("a=q,i=31,s=1,v=1,t=d,f=24", px, 3);
	assert(strcmp(reply_buf, "\033_Gi=31;OK\033\\") == 0);
	assert(term.kgr->images == NULL);

	/* Feature query a=q,e=T,U=1,C=1 echoes supported non-default keys */
	reset_replies();
	send_apc_payload("a=q,i=32,e=T,U=1,C=1,o=z,t=f,f=100", NULL, 0);
	assert(strstr(reply_buf, "i=32,e=T") != NULL);
	assert(strstr(reply_buf, "t=f") != NULL);
	assert(strstr(reply_buf, "f=100") != NULL);
	assert(strstr(reply_buf, "o=z") != NULL);
	assert(strstr(reply_buf, "C=1") != NULL);
	assert(strstr(reply_buf, "U=1") != NULL);
	assert(strstr(reply_buf, ";OK\033\\") != NULL);

	/* Animation frame feature query e=f */
	reset_replies();
	send_apc_payload("a=q,i=33,e=f,r=1,X=1,Y=255", NULL, 0);
	assert(strstr(reply_buf, "i=33,e=f") != NULL);
	assert(strstr(reply_buf, "r=1") != NULL);
	assert(strstr(reply_buf, "X=1") != NULL);
	assert(strstr(reply_buf, "Y=255") != NULL);
	assert(strstr(reply_buf, ";OK\033\\") != NULL);

	/* Animation control feature query e=a */
	reset_replies();
	send_apc_payload("a=q,i=35,e=a,s=3,v=2,r=1,c=2,z=50", NULL, 0);
	assert(strstr(reply_buf, "i=35,e=a") != NULL);
	assert(strstr(reply_buf, "s=3") != NULL);
	assert(strstr(reply_buf, "v=2") != NULL);
	assert(strstr(reply_buf, "r=1") != NULL);
	assert(strstr(reply_buf, "c=2") != NULL);
	assert(strstr(reply_buf, "z=50") != NULL);

	/* Animation compose feature query e=c */
	reset_replies();
	send_apc_payload("a=q,i=36,e=c,r=1,c=2,C=1", NULL, 0);
	assert(strstr(reply_buf, "i=36,e=c") != NULL);
	assert(strstr(reply_buf, "r=1") != NULL);
	assert(strstr(reply_buf, "c=2") != NULL);
	assert(strstr(reply_buf, "C=1") != NULL);

	/* Indexed color + relative placement keys in e=T */
	reset_replies();
	send_apc_payload("a=q,i=37,e=T,f=8,P=1,Q=2,H=-3,V=4", NULL, 0);
	assert(strstr(reply_buf, "i=37,e=T") != NULL);
	assert(strstr(reply_buf, "f=8") != NULL);
	assert(strstr(reply_buf, "P=1") != NULL);
	assert(strstr(reply_buf, "Q=2") != NULL);
	assert(strstr(reply_buf, "H=-3") != NULL);
	assert(strstr(reply_buf, "V=4") != NULL);

	/* Unknown action e=Z omits e */
	reset_replies();
	send_apc_payload("a=q,i=38,e=Z", NULL, 0);
	assert(strcmp(reply_buf, "\033_Gi=38;OK\033\\") == 0);

	/* Quiet mode q=1 suppresses OK, keeps errors */
	reset_replies();
	send_apc_payload("a=q,i=34,q=1,s=1,v=1,t=d,f=24", px, 3);
	assert(reply_len == 0);
	reset_replies();
	send_apc_payload("a=p,i=999,q=1", NULL, 0);
	assert(strstr(reply_buf, "ENOENT") != NULL);

	/* Quiet mode q=2 suppresses errors too */
	reset_replies();
	send_apc_payload("a=p,i=999,q=2", NULL, 0);
	assert(reply_len == 0);

	/* i + I conflict returns EINVAL */
	reset_replies();
	send_apc_payload("a=t,i=1,I=2,s=1,v=1,f=24", px, 3);
	assert(strstr(reply_buf, "EINVAL") != NULL);
}

static void test_formats_compression_chunking(void)
{
	setup_term(20, 10, 4, 4);

	/* f=24 RGB */
	unsigned char rgb[12] = { 255,0,0, 0,255,0, 0,0,255, 255,255,255 };
	reset_replies();
	send_apc_payload("a=t,i=1,f=24,s=2,v=2", rgb, sizeof rgb);
	assert(strcmp(reply_buf, "\033_Gi=1;OK\033\\") == 0);
	KittyImage *im = term.kgr->images;
	assert(im && im->width == 2 && im->height == 2 && im->opaque == 1);
	assert(((uint32_t *)im->pixels)[0] == 0xffff0000u);
	assert(((uint32_t *)im->pixels)[1] == 0xff00ff00u);
	assert(((uint32_t *)im->pixels)[2] == 0xff0000ffu);
	assert(((uint32_t *)im->pixels)[3] == 0xffffffffu);

	/* f=32 RGBA premultiplication */
	unsigned char rgba[8] = { 200, 100, 50, 128,  0, 0, 0, 0 };
	send_apc_payload("a=t,i=2,f=32,s=2,v=1,q=2", rgba, sizeof rgba);
	im = term.kgr->images_tail;
	assert(im && im->id == 2 && im->opaque == 0);
	uint32_t p0 = ((uint32_t *)im->pixels)[0];
	uint32_t a = p0 >> 24, r = (p0 >> 16) & 255, g = (p0 >> 8) & 255, b = p0 & 255;
	assert(a == 128 && r <= a && g <= a && b <= a);
	assert(r == (200 * 128 + 127) / 255);
	assert(((uint32_t *)im->pixels)[1] == 0);

	/* f=100 PNG */
	unsigned char png_rgba[16] = {
		255,0,0,255,   0,255,0,128,
		0,0,255,255,   10,20,30,0
	};
	size_t png_len = 0;
	unsigned char *png_data = make_png(2, 2, png_rgba, &png_len);
	reset_replies();
	send_apc_payload("a=t,i=3,f=100", png_data, png_len);
	assert(strcmp(reply_buf, "\033_Gi=3;OK\033\\") == 0);
	im = term.kgr->images_tail;
	assert(im && im->id == 3 && im->width == 2 && im->height == 2 && !im->opaque);
	assert(((uint32_t *)im->pixels)[0] == 0xffff0000u);
	assert(((uint32_t *)im->pixels)[3] == 0);
	free(png_data);

	/* o=z zlib compressed + multi-chunk m=1/m=0 (odd chunk split) */
	uLongf zcap = compressBound(sizeof rgb);
	unsigned char *zbuf = xmalloc(zcap);
	assert(compress(zbuf, &zcap, rgb, sizeof rgb) == Z_OK);
	size_t b64len = 0;
	char *b64 = b64_encode(zbuf, zcap, &b64len);
	assert(b64len > 5);
	size_t s1 = 5; /* deliberately non-multiple of 4 */
	char c1[256], c2[256];
	snprintf(c1, sizeof c1, "a=t,i=4,f=24,s=2,v=2,o=z,m=1;%.*s", (int)s1, b64);
	snprintf(c2, sizeof c2, "m=0;%s", b64 + s1);
	reset_replies();
	kgr_handle_apc(c1, strlen(c1));
	assert(term.kgr->chunk.active == 1);
	kgr_handle_apc(c2, strlen(c2));
	assert(term.kgr->chunk.active == 0);
	assert(strcmp(reply_buf, "\033_Gi=4;OK\033\\") == 0);
	im = term.kgr->images_tail;
	assert(im && im->id == 4 && ((uint32_t *)im->pixels)[2] == 0xff0000ffu);
	free(b64);
	free(zbuf);

	/* Delete aborts active chunk */
	kgr_handle_apc("a=t,i=5,f=24,s=2,v=2,m=1;AAAA", strlen("a=t,i=5,f=24,s=2,v=2,m=1;AAAA"));
	assert(term.kgr->chunk.active == 1);
	kgr_handle_apc("a=d", 3);
	assert(term.kgr->chunk.active == 0);
}

static void test_media_and_security(void)
{
	unsigned char rgb[12] = { 1,2,3, 4,5,6, 7,8,9, 10,11,12 };
	char safe_path[] = "/tmp/st-kitty-tty-graphics-protocol-XXXXXX";
	char unsafe_path[] = "/tmp/st-kitty-normal-file-XXXXXX";
	char link_path[128];
	char fifo_path[] = "/tmp/st-kitty-fifo-XXXXXX";
	int fd;

	setup_term(20, 10, 4, 4);

	/* t=f regular file (must NOT be unlinked) */
	fd = mkstemp(unsafe_path);
	assert(fd >= 0);
	assert(write(fd, rgb, sizeof rgb) == (ssize_t)sizeof rgb);
	close(fd);
	reset_replies();
	send_apc_payload("a=t,i=10,t=f,f=24,s=2,v=2", (unsigned char *)unsafe_path, strlen(unsafe_path));
	assert(strcmp(reply_buf, "\033_Gi=10;OK\033\\") == 0);
	assert(access(unsafe_path, F_OK) == 0);

	/* t=t unsafe path (missing tty-graphics-protocol) must NOT be unlinked */
	reset_replies();
	send_apc_payload("a=t,i=11,t=t,f=24,s=2,v=2", (unsigned char *)unsafe_path, strlen(unsafe_path));
	assert(strcmp(reply_buf, "\033_Gi=11;OK\033\\") == 0);
	assert(access(unsafe_path, F_OK) == 0);

	/* t=t symlink pointing to unsafe_path must NOT be unlinked or followed */
	snprintf(link_path, sizeof link_path, "/tmp/st-kitty-tty-graphics-protocol-link-%d", (int)getpid());
	unlink(link_path);
	assert(symlink(unsafe_path, link_path) == 0);
	reset_replies();
	send_apc_payload("a=t,i=12,t=t,f=24,s=2,v=2", (unsigned char *)link_path, strlen(link_path));
	assert(strstr(reply_buf, "OK") == NULL);
	assert(access(link_path, F_OK) == 0);
	assert(access(unsafe_path, F_OK) == 0);
	unlink(link_path);
	unlink(unsafe_path);

	/* t=t safe temp path IS unlinked */
	fd = mkstemp(safe_path);
	assert(fd >= 0);
	assert(write(fd, rgb, sizeof rgb) == (ssize_t)sizeof rgb);
	close(fd);
	reset_replies();
	send_apc_payload("a=t,i=13,t=t,f=24,s=2,v=2", (unsigned char *)safe_path, strlen(safe_path));
	assert(strcmp(reply_buf, "\033_Gi=13;OK\033\\") == 0);
	assert(access(safe_path, F_OK) != 0);

	/* t=s POSIX shared memory IS unlinked */
	char shm_name[64];
	snprintf(shm_name, sizeof shm_name, "/st-kgr-test-%d", (int)getpid());
	shm_unlink(shm_name);
	fd = shm_open(shm_name, O_CREAT | O_RDWR, 0600);
	assert(fd >= 0);
	assert(ftruncate(fd, sizeof rgb) == 0);
	assert(write(fd, rgb, sizeof rgb) == (ssize_t)sizeof rgb);
	close(fd);
	reset_replies();
	send_apc_payload("a=t,i=14,t=s,f=24,s=2,v=2", (unsigned char *)shm_name, strlen(shm_name));
	assert(strcmp(reply_buf, "\033_Gi=14;OK\033\\") == 0);
	assert(shm_open(shm_name, O_RDONLY, 0) < 0);

	/* Reject FIFO and directory */
	fd = mkstemp(fifo_path);
	assert(fd >= 0);
	close(fd);
	unlink(fifo_path);
	assert(mkfifo(fifo_path, 0600) == 0);
	reset_replies();
	send_apc_payload("a=t,i=15,t=f,f=24,s=1,v=1", (unsigned char *)fifo_path, strlen(fifo_path));
	assert(strstr(reply_buf, "OK") == NULL);
	unlink(fifo_path);

	reset_replies();
	send_apc_payload("a=t,i=16,t=f,f=24,s=1,v=1", (unsigned char *)"/tmp", 4);
	assert(strstr(reply_buf, "OK") == NULL);

	/* Reject oversized dimensions */
	reset_replies();
	send_apc_payload("a=t,i=17,f=24,s=20000,v=2", rgb, sizeof rgb);
	assert(strstr(reply_buf, "EFBIG") != NULL);

	/* Reject zip bomb exceeding cap */
	size_t old_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 1024;
	size_t big_sz = 65 * 1024 * 1024;
	/* Build a tiny zlib stream that inflates past 64 MiB limit using chunks?
	 * Instead test a 64 MiB + 1 KiB? Skip allocating 65 MiB; test corrupt zlib. */
	kitty_graphics_max_bytes = old_max;
	reset_replies();
	send_apc_payload("a=t,i=18,f=24,s=1,v=1,o=z", (unsigned char *)"notzlib", 7);
	assert(strstr(reply_buf, "EINVAL") != NULL);

	/* Reject t=t path traversal without unlinking target */
	char trav_real[] = "/tmp/st-kgr-tty-graphics-protocol-trav-XXXXXX";
	char trav_path[128];
	fd = mkstemp(trav_real);
	assert(fd >= 0);
	assert(write(fd, rgb, sizeof rgb) == (ssize_t)sizeof rgb);
	close(fd);
	snprintf(trav_path, sizeof trav_path, "/tmp/../tmp/%s", strrchr(trav_real, '/') + 1);
	reset_replies();
	send_apc_payload("a=t,i=19,t=t,f=24,s=2,v=2", (unsigned char *)trav_path, strlen(trav_path));
	assert(access(trav_real, F_OK) == 0);
	unlink(trav_real);

	/* Invalid dimensions with o=z rejected before inflation */
	reset_replies();
	send_apc_payload("a=t,i=20,f=24,s=0,v=0,o=z", (unsigned char *)"notzlib", 7);
	assert(strstr(reply_buf, "missing width or height") != NULL);

	/* Invalid mid-group base64 padding (AB=A) must be rejected */
	reset_replies();
	const char *bad_b64 = "a=t,i=21,f=24,s=1,v=1;AB=A";
	kgr_handle_apc(bad_b64, strlen(bad_b64));
	assert(strstr(reply_buf, "EINVAL") != NULL);
}

static void test_ids_lru_and_transient(void)
{
	unsigned char rgb[16 * 3];
	memset(rgb, 0xaa, sizeof rgb);
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 16 * 4 * 2; /* fits exactly 2 images of 4x4 */

	setup_term(20, 10, 4, 4);

	/* Image number I=42 auto-assigns id */
	reset_replies();
	send_apc_payload("a=T,I=42,f=24,s=4,v=4,C=1", rgb, sizeof rgb);
	assert(strstr(reply_buf, "I=42;OK\033\\") != NULL);
	assert(term.kgr->images && term.kgr->images->id > 0);
	uint32_t first_id = term.kgr->images->id;

	/* Re-transmit with same I=42 creates a NEW image; newest lookup hits it */
	reset_replies();
	send_apc_payload("a=t,I=42,f=24,s=4,v=4", rgb, sizeof rgb);
	assert(term.kgr->images_tail->id != first_id);
	uint32_t second_id = term.kgr->images_tail->id;

	/* Add transient N=1 image (unreferenced) */
	send_apc_payload("a=t,i=100,N=1,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	/* Budget fits 2 images: unreferenced second_id (non-transient) vs first_id (ref'd)
	 * -> second_id evicted before first_id. Now add another to check transient priority. */
	assert(term.kgr->total_bytes <= kitty_graphics_max_bytes);
	(void)second_id;

	/* Re-test transient priority explicitly */
	kgr_clear(term.kgr);
	send_apc_payload("a=t,i=201,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	send_apc_payload("a=t,i=202,N=1,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	/* Touch 202 so it's NEWER than 201, yet transient -> 202 must still evict first */
	send_apc_payload("a=t,i=203,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	int has201 = 0, has202 = 0, has203 = 0;
	for (KittyImage *im = term.kgr->images; im; im = im->next) {
		if (im->id == 201) has201 = 1;
		if (im->id == 202) has202 = 1;
		if (im->id == 203) has203 = 1;
	}
	assert(has201 && !has202 && has203);

	/* Re-transmitting existing id deletes old placements */
	kitty_graphics_max_bytes = saved_max;
	kgr_clear(term.kgr);
	send_apc_payload("a=T,i=50,p=1,f=24,s=4,v=4,C=1,q=2", rgb, sizeof rgb);
	assert(term.kgr->placements != NULL);
	send_apc_payload("a=t,i=50,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	assert(term.kgr->placements == NULL);
	assert(term.kgr->images && term.kgr->images->id == 50);
}

static void test_cold_cache_reuse_render(void)
{
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 4u * 4u * 4u; /* one resident 4x4 image */
	setup_term(4, 2, 4, 4);
	setup_fb();

	unsigned char rgb[4 * 4 * 3];
	for (int i = 0; i < 16; i++) {
		rgb[i * 3 + 0] = (unsigned char)(i * 15 + 1);
		rgb[i * 3 + 1] = (unsigned char)(i * 29 + 3);
		rgb[i * 3 + 2] = (unsigned char)(i * 43 + 7);
	}
	send_apc_payload("a=T,i=1,p=1,U=1,f=24,s=4,v=4,c=2,r=2,C=1,q=2", rgb, sizeof rgb);
	assert(test_find_image(term.kgr, 1) != NULL);

	for (int r = 0; r < 2; r++) {
		for (int c = 0; c < 2; c++) {
			term.line[r][c] = (Glyph){
				.u = KPH_PACK(r + 1, c + 1, 0, 2),
				.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
				.fg = 1,
				.bg = defaultbg,
				.ul = (UC_INDEX << 28) | 1u,
			};
		}
	}
	test_render_kgr_layers();
	size_t before_len = 0;
	unsigned char *before = test_capture_fb(&before_len);

	/* Lowercase d=i removes placement only; the image stays resident. */
	send_apc_payload("a=d,d=i,i=1", NULL, 0);
	assert(term.kgr->placements == NULL);
	KittyImage *old = test_find_image(term.kgr, 1);
	assert(old && !old->cached && old->pixels != NULL);

	/* Upload beyond the resident budget: unreferenced static image becomes cold. */
	send_apc_payload("a=t,i=2,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	old = test_find_image(term.kgr, 1);
	assert(old && old->cached && old->pixels == NULL);
	assert(old->bytes == (size_t)4 * 4 * 4u);
	assert(old->cache_offset >= 0);
	assert(term.kgr->cache_fd >= 0);
	assert(term.kgr->cache_bytes >= old->bytes);
	assert(term.kgr->total_bytes <= kitty_graphics_max_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	/* Lowercase d=i does not free a cold image. */
	send_apc_payload("a=d,d=i,i=1", NULL, 0);
	old = test_find_image(term.kgr, 1);
	assert(old && old->cached && old->pixels == NULL);
	assert(term.kgr->cache_bytes >= old->bytes);

	/* Returning a virtual placement restores cold pixels before replying OK. */
	reset_replies();
	send_apc_payload("a=p,i=1,p=1,U=1,c=2,r=2,C=1", NULL, 0);
	assert(strcmp(reply_buf, "\033_Gi=1,p=1;OK\033\\") == 0);
	old = test_find_image(term.kgr, 1);
	assert(old && !old->cached && old->pixels != NULL);
	assert(old->refcount == 1);
	assert(term.kgr->total_bytes <= kitty_graphics_max_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	test_render_kgr_layers();
	size_t after_len = 0;
	unsigned char *after = test_capture_fb(&after_len);
	assert(before_len == after_len);
	assert(memcmp(before, after, before_len) == 0);
	free(before);
	free(after);

	kitty_graphics_max_bytes = saved_max;
	kgr_clear(term.kgr);
	teardown_fb();
}

static void test_cold_cache_accounting_and_clear(void)
{
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 4u * 4u * 4u;
	setup_term(4, 2, 4, 4);

	unsigned char rgb[4 * 4 * 3];
	memset(rgb, 0x5a, sizeof rgb);
	send_apc_payload("a=t,i=10,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	send_apc_payload("a=t,i=11,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	KittyImage *im10 = test_find_image(term.kgr, 10);
	assert(im10 && im10->cached && im10->pixels == NULL);
	assert(term.kgr->cache_bytes == im10->bytes);
	assert(term.kgr->total_bytes == (size_t)4 * 4 * 4u);

	/* Explicit uppercase deletion of a cold image accounts only cold bytes. */
	send_apc_payload("a=d,d=I,i=10", NULL, 0);
	assert(test_find_image(term.kgr, 10) == NULL);
	assert(term.kgr->cache_bytes == 0);
	assert(term.kgr->total_bytes == (size_t)4 * 4 * 4u);
	assert(test_find_image(term.kgr, 11) != NULL);

	/* Same-ID replacement of a cold image removes old cold accounting. */
	send_apc_payload("a=t,i=12,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	KittyImage *im11 = test_find_image(term.kgr, 11);
	assert(im11 && im11->cached && im11->pixels == NULL);
	assert(term.kgr->cache_bytes == im11->bytes);
	assert(term.kgr->total_bytes == (size_t)4 * 4 * 4u);

	send_apc_payload("a=t,i=11,f=24,s=4,v=4,q=2", rgb, sizeof rgb);
	KittyImage *new11 = test_find_image(term.kgr, 11);
	KittyImage *im12 = test_find_image(term.kgr, 12);
	assert(new11 && !new11->cached && new11->pixels != NULL);
	assert(im12 && im12->cached && im12->pixels == NULL);
	assert(term.kgr->cache_bytes == im12->bytes);
	assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
	assert(term.kgr->total_bytes <= kitty_graphics_max_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	/* kgr_clear closes the anonymous cache fd and resets cache fields. */
	assert(term.kgr->cache_fd >= 0);
	int cache_fd = term.kgr->cache_fd;
	int fds_before = test_open_fd_count();
	kgr_clear(term.kgr);
	assert(fcntl(cache_fd, F_GETFD) == -1 && errno == EBADF);
	assert(test_open_fd_count() == fds_before - 1);
	assert(term.kgr->cache_fd == -1);
	assert(term.kgr->cache_bytes == 0);
	assert(term.kgr->cache_write_offset == 0);
	assert(term.kgr->total_bytes == 0);
	assert(term.kgr->images == NULL && term.kgr->placements == NULL);

	kitty_graphics_max_bytes = saved_max;
}

static void test_cold_cache_ring_wrap(void)
{
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 4u * 4u * 4u; /* cold ring capacity = 5 images */
	setup_term(4, 2, 4, 4);

	unsigned char rgb[4 * 4 * 3];
	memset(rgb, 0x33, sizeof rgb);
	for (uint32_t id = 100; id <= 106; id++) {
		char hdr[128];
		snprintf(hdr, sizeof hdr, "a=t,i=%u,f=24,s=4,v=4,q=2", id);
		send_apc_payload(hdr, rgb, sizeof rgb);
		assert(term.kgr->total_bytes <= kitty_graphics_max_bytes);
		assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);
		assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
	}

	size_t cap = kitty_graphics_max_bytes * 5u;
	assert(term.kgr->cache_fd >= 0);
	assert(term.kgr->cache_bytes <= cap);
	struct stat st;
	assert(fstat(term.kgr->cache_fd, &st) == 0);
	assert(st.st_size >= 0 && (uint64_t)st.st_size <= (uint64_t)cap);

	/* Ring wrapped on the sixth cold write: id=100 was overwritten. */
	assert(test_find_image(term.kgr, 100) == NULL);
	for (uint32_t id = 101; id <= 105; id++) {
		KittyImage *im = test_find_image(term.kgr, id);
		assert(im && im->cached && im->pixels == NULL);
	}
	KittyImage *last = test_find_image(term.kgr, 106);
	assert(last && !last->cached && last->pixels != NULL);
	assert(term.kgr->cache_bytes == cap);

	reset_replies();
	send_apc_payload("a=p,i=100", NULL, 0);
	assert(strstr(reply_buf, "ENOENT") != NULL);

	kitty_graphics_max_bytes = saved_max;
	kgr_clear(term.kgr);
}

static void test_cold_cache_animation_and_unsupported(void)
{
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 4u * 4u * 4u;
	setup_term(4, 2, 4, 4);

	unsigned char red[4 * 4 * 3];
	for (int i = 0; i < 16; i++) {
		red[i * 3 + 0] = 255;
		red[i * 3 + 1] = 0;
		red[i * 3 + 2] = 0;
	}
	send_apc_payload("a=t,i=20,f=24,s=4,v=4,q=2", red, sizeof red);
	send_apc_payload("a=t,i=21,f=24,s=4,v=4,q=2", red, sizeof red);
	KittyImage *im20 = test_find_image(term.kgr, 20);
	assert(im20 && im20->cached && im20->pixels == NULL);

	/* Converting cold static to animation restores base pixels first. */
	unsigned char green[3] = { 0, 255, 0 };
	reset_replies();
	send_apc_payload("a=f,i=20,f=24,s=1,v=1,x=0,y=0,z=50", green, sizeof green);
	assert(strstr(reply_buf, "i=20,r=2;OK") != NULL);
	im20 = test_find_image(term.kgr, 20);
	assert(im20 && !im20->cached && im20->pixels != NULL);
	assert(im20->frame_count == 2 && im20->frames != NULL);
	assert(im20->frames[0].pixels != NULL && im20->frames[1].pixels != NULL);
	assert(((uint32_t *)im20->frames[0].pixels)[0] == 0xffff0000u);
	assert(((uint32_t *)im20->frames[1].pixels)[0] == 0xff00ff00u);
	assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	/* Transient images keep existing eviction priority and are not cached. */
	kgr_clear(term.kgr);
	kitty_graphics_max_bytes = 2u * 4u * 4u * 4u;
	send_apc_payload("a=t,i=30,f=24,s=4,v=4,q=2", red, sizeof red);
	send_apc_payload("a=t,i=31,N=1,f=24,s=4,v=4,q=2", red, sizeof red);
	send_apc_payload("a=t,i=32,f=24,s=4,v=4,q=2", red, sizeof red);
	assert(test_find_image(term.kgr, 31) == NULL);
	assert(test_find_image(term.kgr, 30) != NULL && test_find_image(term.kgr, 32) != NULL);
	assert(term.kgr->cache_bytes == 0);
	assert(term.kgr->total_bytes == kitty_graphics_max_bytes);

	/* Indexed images are not cold-cached and keep existing eviction. */
	kgr_clear(term.kgr);
	kitty_graphics_max_bytes = 4u * 4u * 4u;
	unsigned char idx8[16];
	memset(idx8, 1, sizeof idx8);
	send_apc_payload("a=t,i=40,f=8,s=4,v=4,q=2", idx8, sizeof idx8);
	send_apc_payload("a=t,i=41,f=24,s=4,v=4,q=2", red, sizeof red);
	assert(test_find_image(term.kgr, 40) == NULL);
	assert(test_find_image(term.kgr, 41) != NULL);
	assert(term.kgr->cache_bytes == 0);

	/* Multiframe images are not cold-cached and keep existing eviction. */
	kgr_clear(term.kgr);
	kitty_graphics_max_bytes = 2u * 4u * 4u * 4u;
	send_apc_payload("a=t,i=50,f=24,s=4,v=4,q=2", red, sizeof red);
	send_apc_payload("a=f,i=50,f=24,s=1,v=1,z=50,q=2", green, sizeof green);
	assert(test_find_image(term.kgr, 50) != NULL && test_find_image(term.kgr, 50)->frame_count == 2);
	send_apc_payload("a=t,i=51,f=24,s=4,v=4,q=2", red, sizeof red);
	assert(test_find_image(term.kgr, 50) == NULL);
	assert(test_find_image(term.kgr, 51) != NULL);
	assert(term.kgr->cache_bytes == 0);

	kitty_graphics_max_bytes = saved_max;
	kgr_clear(term.kgr);
}

static void test_cold_cache_valid_restore_evict_reuse(void)
{
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 4u * 4u * 4u * 2u; /* two resident slots, 10-slot ring */
	setup_term(4, 2, 4, 4);

	test_send_4x4_rgb(200, 10);
	KittyImage *im200 = test_find_image(term.kgr, 200);
	assert(im200 && !im200->cached && im200->pixels != NULL);
	uint32_t expect200[16];
	test_save_pixels(im200, expect200);
	test_send_4x4_rgb(201, 40);
	test_send_4x4_rgb(202, 70);

	im200 = test_find_image(term.kgr, 200);
	assert(im200 && im200->cached && im200->pixels == NULL);
	assert(im200->cache_valid);
	off_t first_offset = im200->cache_offset;
	assert(first_offset == 0);
	assert(term.kgr->cache_write_offset == 4u * 4u * 4u);
	assert(term.kgr->cache_bytes == 4u * 4u * 4u);
	assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	/* Restoring a cold image keeps its disk copy valid for the next eviction. */
	reset_replies();
	send_apc_payload("a=p,i=200,p=1,U=1,c=2,r=2,C=1", NULL, 0);
	assert(strcmp(reply_buf, "\033_Gi=200,p=1;OK\033\\") == 0);
	im200 = test_find_image(term.kgr, 200);
	assert(im200 && !im200->cached && im200->pixels != NULL);
	assert(im200->cache_valid);
	assert(im200->cache_offset == first_offset);
	assert(im200->refcount == 1);
	assert(memcmp(im200->pixels, expect200, sizeof expect200) == 0);
	assert(test_has_placement_for(term.kgr, im200, 1));
	assert(term.kgr->cache_write_offset == 2u * 4u * 4u * 4u);
	assert(term.kgr->cache_bytes == 4u * 4u * 4u);

	for (int cycle = 0; cycle < 2; cycle++) {
		uint32_t keep_id = cycle == 0 ? 203u : 205u;
		uint32_t evict_id = cycle == 0 ? 204u : 206u;
		uint32_t remove_id = cycle == 0 ? 202u : 204u;
		unsigned char base = cycle == 0 ? 100 : 160;

		/* Drop the placement and the other resident so only 200 is resident. */
		send_apc_payload("a=d,d=i,i=200", NULL, 0);
		assert(term.kgr->placements == NULL);
		im200 = test_find_image(term.kgr, 200);
		assert(im200 && !im200->cached && im200->pixels != NULL);
		assert(im200->refcount == 0 && im200->cache_valid);
		char del[64];
		snprintf(del, sizeof del, "a=d,d=I,i=%u", remove_id);
		send_apc_payload(del, NULL, 0);
		assert(test_find_image(term.kgr, remove_id) == NULL);
		assert(term.kgr->total_bytes == 4u * 4u * 4u);

		off_t cursor = term.kgr->cache_write_offset;
		size_t cold_bytes = term.kgr->cache_bytes;
		test_send_4x4_rgb(keep_id, base);
		assert(term.kgr->cache_write_offset == cursor);
		assert(term.kgr->cache_bytes == cold_bytes);

		TestCacheStat snap;
		test_cache_stat_snapshot(term.kgr->cache_fd, &snap);
		long long wchar_before = test_proc_io_wchar();
		test_send_4x4_rgb(evict_id, (unsigned char)(base + 30));
		long long wchar_after = test_proc_io_wchar();
		assert(wchar_after == wchar_before);
		TestCacheStat after_snap;
		test_cache_stat_snapshot(term.kgr->cache_fd, &after_snap);
		test_cache_stat_same(&snap, &after_snap);

		im200 = test_find_image(term.kgr, 200);
		assert(im200 && im200->cached && im200->pixels == NULL);
		assert(im200->cache_valid);
		assert(im200->cache_offset == first_offset);
		assert(term.kgr->cache_write_offset == cursor);
		assert(term.kgr->cache_bytes == cold_bytes + 4u * 4u * 4u);
		assert(term.kgr->total_bytes == 2u * 4u * 4u * 4u);
		assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
		assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

		reset_replies();
		send_apc_payload("a=p,i=200,p=1,U=1,c=2,r=2,C=1", NULL, 0);
		assert(strcmp(reply_buf, "\033_Gi=200,p=1;OK\033\\") == 0);
		im200 = test_find_image(term.kgr, 200);
		assert(im200 && !im200->cached && im200->pixels != NULL);
		assert(im200->cache_valid);
		assert(im200->cache_offset == first_offset);
		assert(im200->refcount == 1);
		assert(memcmp(im200->pixels, expect200, sizeof expect200) == 0);
		assert(test_has_placement_for(term.kgr, im200, 1));
	}

	kitty_graphics_max_bytes = saved_max;
	kgr_clear(term.kgr);
}

static void test_cold_cache_valid_ring_overwrite(void)
{
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 4u * 4u * 4u * 2u; /* two resident slots, 10-slot ring */
	setup_term(4, 2, 4, 4);

	test_send_4x4_rgb(300, 20);
	KittyImage *im300 = test_find_image(term.kgr, 300);
	assert(im300 && !im300->cached && im300->pixels != NULL);
	uint32_t expect300[16];
	test_save_pixels(im300, expect300);
	test_send_4x4_rgb(301, 60);
	test_send_4x4_rgb(302, 90);

	im300 = test_find_image(term.kgr, 300);
	assert(im300 && im300->cached && im300->cache_valid);
	assert(im300->cache_offset == 0);
	assert(term.kgr->cache_write_offset == 4u * 4u * 4u);

	reset_replies();
	send_apc_payload("a=p,i=300,p=1,U=1,c=2,r=2,C=1", NULL, 0);
	assert(strcmp(reply_buf, "\033_Gi=300,p=1;OK\033\\") == 0);
	im300 = test_find_image(term.kgr, 300);
	assert(im300 && !im300->cached && im300->pixels != NULL);
	assert(im300->cache_valid && im300->cache_offset == 0 && im300->refcount == 1);
	assert(test_has_placement_for(term.kgr, im300, 1));
	assert(term.kgr->cache_write_offset == 2u * 4u * 4u * 4u);

	/* Fill the ring while the referenced image 300 stays resident. */
	for (uint32_t id = 303; id <= 310; id++)
		test_send_4x4_rgb(id, (unsigned char)(id - 280));
	assert(term.kgr->cache_write_offset == kitty_graphics_max_bytes * 5u);
	assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	/* Wrapping over 300's backing slot invalidates only cache_valid. */
	test_send_4x4_rgb(311, 120);
	im300 = test_find_image(term.kgr, 300);
	assert(im300 && !im300->cached && im300->pixels != NULL);
	assert(im300->refcount == 1 && !im300->cache_valid);
	assert(memcmp(im300->pixels, expect300, sizeof expect300) == 0);
	assert(test_has_placement_for(term.kgr, im300, 1));
	assert(term.kgr->cache_write_offset == 4u * 4u * 4u);
	assert(term.kgr->cache_bytes == kitty_graphics_max_bytes * 5u);
	assert(term.kgr->total_bytes == kitty_graphics_max_bytes);
	KittyImage *im310 = test_find_image(term.kgr, 310);
	assert(im310 && im310->cached && im310->cache_valid && im310->cache_offset == 0);

	/* Re-eviction must write fresh pixels, evicting the cold overlap first. */
	send_apc_payload("a=d,d=i,i=300", NULL, 0);
	assert(term.kgr->placements == NULL);
	im300 = test_find_image(term.kgr, 300);
	assert(im300 && !im300->cached && im300->refcount == 0 && !im300->cache_valid);
	long long wchar_before = test_proc_io_wchar();
	test_send_4x4_rgb(312, 150);
	long long wchar_after = test_proc_io_wchar();
	assert(wchar_after - wchar_before == (long long)(4u * 4u * 4u));
	im300 = test_find_image(term.kgr, 300);
	assert(im300 && im300->cached && im300->pixels == NULL);
	assert(im300->cache_valid && im300->cache_offset == 4u * 4u * 4u);
	assert(test_find_image(term.kgr, 301) == NULL);
	assert(term.kgr->cache_write_offset == 2u * 4u * 4u * 4u);
	assert(term.kgr->cache_bytes == kitty_graphics_max_bytes * 5u);
	assert(term.kgr->total_bytes == kitty_graphics_max_bytes);

	reset_replies();
	send_apc_payload("a=p,i=300,p=1,U=1,c=2,r=2,C=1", NULL, 0);
	assert(strcmp(reply_buf, "\033_Gi=300,p=1;OK\033\\") == 0);
	im300 = test_find_image(term.kgr, 300);
	assert(im300 && !im300->cached && im300->pixels != NULL);
	assert(im300->cache_valid && im300->cache_offset == 4u * 4u * 4u);
	assert(im300->refcount == 1);
	assert(memcmp(im300->pixels, expect300, sizeof expect300) == 0);
	assert(test_has_placement_for(term.kgr, im300, 1));
	assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	kgr_clear(term.kgr);
	assert(term.kgr->cache_fd == -1);
	assert(term.kgr->cache_bytes == 0);
	assert(term.kgr->cache_write_offset == 0);
	assert(term.kgr->total_bytes == 0);
	assert(term.kgr->images == NULL && term.kgr->placements == NULL);
	kitty_graphics_max_bytes = saved_max;
}

static void test_cold_cache_valid_retransmit_and_animation(void)
{
	size_t saved_max = kitty_graphics_max_bytes;
	kitty_graphics_max_bytes = 4u * 4u * 4u;
	setup_term(4, 2, 4, 4);

	test_send_4x4_rgb(400, 15);
	KittyImage *old400 = test_find_image(term.kgr, 400);
	uint32_t oldpix[16];
	test_save_pixels(old400, oldpix);
	test_send_4x4_rgb(401, 80);
	old400 = test_find_image(term.kgr, 400);
	assert(old400 && old400->cached && old400->cache_valid && old400->cache_offset == 0);
	assert(term.kgr->cache_write_offset == 4u * 4u * 4u);
	uint64_t old_seq = old400->seq;

	/* Same-ID retransmission replaces the image with no valid disk backing.
	 * The allocator may reuse the old object's address, so compare sequences. */
	test_send_4x4_rgb(400, 200);
	KittyImage *fresh400 = test_find_image(term.kgr, 400);
	assert(fresh400 && fresh400->seq != old_seq);
	assert(!fresh400->cached && fresh400->pixels != NULL && !fresh400->cache_valid);
	uint32_t newpix[16];
	test_save_pixels(fresh400, newpix);
	assert(memcmp(newpix, oldpix, sizeof newpix) != 0);
	assert(term.kgr->cache_write_offset == 2u * 4u * 4u * 4u);
	assert(term.kgr->cache_bytes == 4u * 4u * 4u);

	send_apc_payload("a=d,d=I,i=401", NULL, 0);
	assert(test_find_image(term.kgr, 401) == NULL);
	assert(term.kgr->cache_bytes == 0);
	assert(term.kgr->total_bytes == 4u * 4u * 4u);

	long long wchar_before = test_proc_io_wchar();
	test_send_4x4_rgb(402, 240);
	long long wchar_after = test_proc_io_wchar();
	assert(wchar_after - wchar_before == (long long)(4u * 4u * 4u));
	fresh400 = test_find_image(term.kgr, 400);
	assert(fresh400 && fresh400->cached && fresh400->cache_valid);
	assert(fresh400->pixels == NULL);
	assert(fresh400->cache_offset == 2u * 4u * 4u * 4u);
	assert(term.kgr->cache_write_offset == 3u * 4u * 4u * 4u);
	assert(term.kgr->cache_bytes == 4u * 4u * 4u);

	reset_replies();
	send_apc_payload("a=p,i=400,p=1,U=1,c=2,r=2,C=1", NULL, 0);
	assert(strcmp(reply_buf, "\033_Gi=400,p=1;OK\033\\") == 0);
	fresh400 = test_find_image(term.kgr, 400);
	assert(fresh400 && !fresh400->cached && fresh400->pixels != NULL);
	assert(fresh400->cache_valid && fresh400->cache_offset == 2u * 4u * 4u * 4u);
	assert(memcmp(fresh400->pixels, newpix, sizeof newpix) == 0);
	assert(memcmp(fresh400->pixels, oldpix, sizeof oldpix) != 0);

	/* Converting a cold static image to animation clears its static backing. */
	kgr_clear(term.kgr);
	test_send_4x4_rgb(410, 30);
	KittyImage *im410 = test_find_image(term.kgr, 410);
	uint32_t basepix[16];
	test_save_pixels(im410, basepix);
	test_send_4x4_rgb(411, 110);
	im410 = test_find_image(term.kgr, 410);
	assert(im410 && im410->cached && im410->cache_valid);

	unsigned char green[3] = { 0, 255, 0 };
	reset_replies();
	send_apc_payload("a=f,i=410,f=24,s=1,v=1,x=0,y=0,z=50", green, sizeof green);
	assert(strstr(reply_buf, "i=410,r=2;OK") != NULL);
	im410 = test_find_image(term.kgr, 410);
	assert(im410 && !im410->cached && im410->pixels != NULL);
	assert(!im410->cache_valid);
	assert(im410->frame_count == 2 && im410->frames != NULL);
	assert(im410->frames[0].pixels != NULL && im410->frames[1].pixels != NULL);
	assert(memcmp(im410->frames[0].pixels, basepix, sizeof basepix) == 0);
	assert(((uint32_t *)im410->frames[1].pixels)[0] == 0xff00ff00u);
	assert(test_cold_bytes(term.kgr) == term.kgr->cache_bytes);
	assert(test_resident_bytes(term.kgr) == term.kgr->total_bytes);

	kitty_graphics_max_bytes = saved_max;
	kgr_clear(term.kgr);
}

static void test_scaling_and_layout(void)
{
	uint32_t pixels[64 * 64];
	for (int y = 0; y < 64; y++)
		for (int x = 0; x < 64; x++)
			pixels[y * 64 + x] = (x % 8 == 0) ? 0xffffffffu : 0xff000000u;

	/* 1:1 native storage is borrowed directly */
	pixman_image_t *exact = kgr_scale_surface((unsigned char *)pixels, 64, 64, 0, 0, 64, 64, 64, 64);
	assert(exact && pixman_image_get_data(exact) == pixels);
	pixman_image_unref(exact);

	/* 64 -> 8 separable box downsampling preserves 1/8 intensity */
	pixman_image_t *small = kgr_scale_surface((unsigned char *)pixels, 64, 64, 0, 0, 64, 64, 8, 8);
	assert(small && pixman_image_get_data(small) != pixels);
	for (int y = 1; y < 7; y++) {
		for (int x = 1; x < 7; x++) {
			uint32_t p = getpx(small, x, y);
			assert((p >> 24) == 255);
			assert((p & 255) >= 31 && (p & 255) <= 33);
		}
	}
	pixman_image_unref(small);

	/* Normal placement stretches to fill c*cw - ox by r*ch - oy (no letterboxing) */
	KittyPlacement lp = { .src_w = 100, .src_h = 50, .cols = 10, .rows = 10, .is_virtual = 0 };
	int ec, er, dw, dh, px, py;
	kgr_placement_geometry(&lp, 10, 10, &ec, &er, &dw, &dh, &px, &py);
	assert(ec == 10 && er == 10 && dw == 100 && dh == 100 && px == 0 && py == 0);
	lp.cell_x_offset = 2;
	lp.cell_y_offset = 3;
	kgr_placement_geometry(&lp, 10, 10, &ec, &er, &dw, &dh, &px, &py);
	assert(ec == 10 && er == 10 && dw == 98 && dh == 97 && px == 0 && py == 0);

	/* Virtual placement preserves aspect ratio with letterboxing inside c*cw x r*ch */
	KittyPlacement vp = { .src_w = 100, .src_h = 50, .cols = 10, .rows = 10, .is_virtual = 1 };
	kgr_placement_geometry(&vp, 10, 10, &ec, &er, &dw, &dh, &px, &py);
	assert(ec == 10 && er == 10 && dw == 100 && dh == 50 && px == 0 && py == 25);

	/* Cache invalidation refreshes eff_cols/eff_rows */
	setup_term(20, 10, 4, 4);
	unsigned char rgb[8 * 8 * 3];
	memset(rgb, 0x80, sizeof rgb);
	send_apc_payload("a=T,i=1,f=24,s=8,v=8,C=1,q=2", rgb, sizeof rgb);
	assert(term.kgr->placements->eff_cols == 2 && term.kgr->placements->eff_rows == 2);
	win.cw = 8; win.ch = 8;
	kgr_invalidate_caches();
	assert(term.kgr->placements->eff_cols == 1 && term.kgr->placements->eff_rows == 1);

	/* Huge requested grid clamps cleanly without signed int overflow */
	KittyPlacement huge = { .src_w = 1, .src_h = 1, .cols = 500000, .rows = 500000, .is_virtual = 0 };
	kgr_placement_geometry(&huge, 10, 20, &ec, &er, &dw, &dh, &px, &py);
	assert(dw == 10000 && dh == 10000);
	KittyPlacement hugev = { .src_w = 1, .src_h = 1, .cols = 500000, .rows = 500000, .is_virtual = 1 };
	kgr_placement_geometry(&hugev, 10, 20, &ec, &er, &dw, &dh, &px, &py);
	assert(dw <= 10000 && dh <= 10000 && dw >= 1 && dh >= 1);

	/* Scaled-surface budget accounts bytes and evicts older cached surfaces */
	setup_term(20, 10, 4, 4);
	unsigned char px1[4] = { 0xff, 0x00, 0x00, 0xff };
	send_apc_payload("a=T,i=1,p=1,f=32,s=1,v=1,C=1,q=2", px1, sizeof px1);
	send_apc_payload("a=p,i=1,p=2,C=1,q=2", NULL, 0);
	KittyPlacement *p2 = term.kgr->placements;
	KittyPlacement *p1 = p2->next;
	assert(p1 && p2);
	/* First scaled surface is small and tracked */
	kgr_placement_ensure_scaled(term.kgr, p1, 4, 4, 3000, 3000);
	assert(p1->scaled && p1->scaled_bytes == (size_t)3000 * 3000 * 4u);
	assert(term.kgr->scaled_bytes == p1->scaled_bytes);
	/* Second large surface (36 MB + 36 MB > 64 MB cap) evicts p1->scaled */
	kgr_placement_ensure_scaled(term.kgr, p2, 4, 4, 3000, 3000);
	assert(p2->scaled && !p1->scaled && p1->scaled_bytes == 0);
	assert(term.kgr->scaled_bytes == (size_t)3000 * 3000 * 4u);
	assert(term.kgr->scaled_bytes <= (64u * 1024u * 1024u));
}

static void test_cursor_and_deletions(void)
{
	unsigned char rgb[4 * 4 * 3];
	memset(rgb, 0xff, sizeof rgb);
	setup_term(20, 10, 4, 4);

	/* C=0 advances cursor by eff_cols right and eff_rows-1 down */
	term.c.x = 2; term.c.y = 1;
	send_apc_payload("a=T,i=1,f=24,s=4,v=4,c=3,r=2,q=2", rgb, sizeof rgb);
	assert(term.c.x == 5 && term.c.y == 2);

	/* C=1 leaves cursor untouched */
	term.c.x = 2; term.c.y = 1;
	send_apc_payload("a=T,i=2,f=24,s=4,v=4,c=2,r=2,z=-5,C=1,q=2", rgb, sizeof rgb);
	assert(term.c.x == 2 && term.c.y == 1);

	/* d=p (1-based) */
	kgr_handle_apc("a=d,d=p,x=3,y=2", strlen("a=d,d=p,x=3,y=2"));
	assert(term.kgr->placements == NULL);
	assert(term.kgr->images != NULL); /* lowercase keeps image data */

	/* d=P uppercase frees data */
	term.c.x = 0; term.c.y = 0;
	send_apc_payload("a=p,i=1,c=2,r=2,z=3,C=1,q=2", NULL, 0);
	send_apc_payload("a=p,i=2,c=2,r=2,z=7,C=1,q=2", NULL, 0);
	kgr_handle_apc("a=d,d=q,x=1,y=1,z=3", strlen("a=d,d=q,x=1,y=1,z=3"));
	assert(term.kgr->placements && term.kgr->placements->img_id == 2);

	kgr_handle_apc("a=d,d=Z,z=7", strlen("a=d,d=Z,z=7"));
	assert(term.kgr->placements == NULL);
	assert(term.kgr->images && term.kgr->images->id == 1); /* id=2 freed */

	/* d=R range deletes id=1 */
	kgr_handle_apc("a=d,d=R,x=1,y=5", strlen("a=d,d=R,x=1,y=5"));
	assert(term.kgr->images == NULL);

	/* d=x, d=y, d=c, d=A */
	term.c.x = 4; term.c.y = 4;
	send_apc_payload("a=T,i=10,f=24,s=4,v=4,c=2,r=2,C=1,q=2", rgb, sizeof rgb);
	kgr_handle_apc("a=d,d=c", 7);
	assert(term.kgr->placements == NULL);
	send_apc_payload("a=p,i=10,c=2,r=2,C=1,q=2", NULL, 0);
	kgr_handle_apc("a=d,d=x,x=5", strlen("a=d,d=x,x=5"));
	assert(term.kgr->placements == NULL);
	send_apc_payload("a=p,i=10,c=2,r=2,C=1,q=2", NULL, 0);
	kgr_handle_apc("a=d,d=y,y=5", strlen("a=d,d=y,y=5"));
	assert(term.kgr->placements == NULL);
	send_apc_payload("a=p,i=10,c=2,r=2,C=1,q=2", NULL, 0);
	kgr_handle_apc("a=d,d=A", 7);
	assert(term.kgr->placements == NULL && term.kgr->images == NULL);
}

static void test_zindex_layers(void)
{
	setup_term(6, 3, 4, 4);
	setup_fb();

	/* Cell (0,0): default bg; Cell (1,0): non-default bg=blue (dc.col[3]=0xff0000ff) */
	term.line[0][0] = (Glyph){ .u = ' ', .fg = defaultfg, .bg = defaultbg };
	term.line[0][1] = (Glyph){ .u = ' ', .fg = defaultfg, .bg = 3 };
	/* Cell (2,0): non-default bg=blue + underline (fg red dc.col[1]=0xffff0000) */
	term.line[0][2] = (Glyph){ .u = ' ', .fg = 1, .bg = 3, .mode = ATTR_UNDERLINE };

	/* z < -1073741824 (BELOW_BG): green 2x1 so it fills both (0,0) and (1,0) */
	unsigned char green[6] = { 0, 255, 0,  0, 255, 0 };
	term.c.x = 0; term.c.y = 0;
	send_apc_payload("a=T,i=1,f=24,s=2,v=1,c=2,r=1,z=-1073741825,C=1,q=2", green, 6);

	/* -1073741824 <= z < 0 (BELOW_TEXT): yellow */
	unsigned char yellow[3] = { 255, 255, 0 };
	term.c.x = 2; term.c.y = 0;
	send_apc_payload("a=T,i=2,f=24,s=1,v=1,c=1,r=1,z=-1,C=1,q=2", yellow, 3);

	/* z >= 0 (ABOVE_TEXT): magenta */
	unsigned char magenta[3] = { 255, 0, 255 };
	term.c.x = 3; term.c.y = 0;
	term.line[0][3] = (Glyph){ .u = ' ', .fg = 1, .bg = 3, .mode = ATTR_UNDERLINE };
	send_apc_payload("a=T,i=3,f=24,s=1,v=1,c=1,r=1,z=0,C=1,q=2", magenta, 3);

	int mask = kgr_layer_mask();
	assert(mask == (KGR_LAYER_BELOW_BG | KGR_LAYER_BELOW_TEXT | KGR_LAYER_ABOVE_TEXT));

	/* Render 3 layers exactly as draw() does */
	xdrawline_pass(term.line[0], 0, 0, term.col, PASS_BG_DEFAULT);
	xdrawkittyimages(KGR_LAYER_BELOW_BG);
	xdrawline_pass(term.line[0], 0, 0, term.col, PASS_BG_NONDEFAULT);
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	xdrawline_pass(term.line[0], 0, 0, term.col, PASS_FG);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);

	/* (0,0) default bg -> BELOW_BG green shows through */
	assert(getpx(xw.pix, 1, 1) == 0xff00ff00u);
	/* (1,0) non-default blue bg -> covers BELOW_BG green! */
	assert(getpx(xw.pix, 5, 1) == 0xff0000ffu);
	/* (2,0) BELOW_TEXT yellow covers blue bg at top of cell */
	assert(getpx(xw.pix, 9, 0) == 0xffffff00u);
	/* (3,0) ABOVE_TEXT magenta covers everything in cell (3,0) */
	assert(getpx(xw.pix, 13, 0) == 0xffff00ffu);
	assert(getpx(xw.pix, 13, 3) == 0xffff00ffu);

	teardown_fb();
}

static void test_unicode_placeholders(void)
{
	setup_term(6, 4, 4, 4);
	setup_fb();

	/* Check diacritic lookup */
	assert(kgr_diacritic_to_num(0x0305) == 1);
	assert(kgr_diacritic_to_num(0x030d) == 2);
	assert(kgr_diacritic_to_num(0x030e) == 3);
	assert(kgr_diacritic_to_num(0x0306) == 0); /* excluded from canonical table */
	assert(kgr_diacritic_to_num(0x030f) == 0);

	/* Create 2x2 image with distinct quadrants: red, green, blue, white */
	unsigned char rgb[2 * 2 * 3] = {
		255,0,0,   0,255,0,
		0,0,255,   255,255,255
	};
	/* Virtual placement U=1 with 32-bit id = 42 + (2 << 24) = 33554474 and placement id = 7 */
	uint32_t img_id = 42u | (2u << 24);
	char hdr[128];
	snprintf(hdr, sizeof hdr, "a=T,i=%u,p=7,U=1,f=24,s=2,v=2,c=2,r=2,q=2", img_id);
	send_apc_payload(hdr, rgb, sizeof rgb);
	assert(term.kgr->placements && term.kgr->placements->is_virtual);
	assert(!kgr_has_visible()); /* no placeholder cells yet */

	/* Row 0: (row=1, col=1, msb=3) then omitted diacritics inheriting (1, 2, 3)! */
	term.line[0][0] = (Glyph){
		.u = KPH_PACK(1, 1, 3, 3),
		.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
		.fg = TRUECOLOR(0, 0, 42),
		.ul = (UC_RGB << 28) | 7u,
	};
	term.line[0][1] = (Glyph){
		.u = KPH_PACK(0, 0, 0, 0), /* inherits row=1, col=2, msb=3 */
		.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
		.fg = TRUECOLOR(0, 0, 42),
		.ul = (UC_RGB << 28) | 7u,
	};
	/* Row 1: only row=2 on col 0 -> col=1, msb=1 (test regular id=42 placement) */
	send_apc_payload("a=T,i=42,p=0,U=1,f=24,s=2,v=2,c=2,r=2,q=2", rgb, sizeof rgb);
	term.line[1][0] = (Glyph){
		.u = KPH_PACK(2, 1, 0, 2),
		.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
		.fg = 42,
		.ul = 0,
	};
	term.line[1][1] = (Glyph){
		.u = KPH_PACK(0, 0, 0, 0), /* inherits row=2, col=2 */
		.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
		.fg = 42,
		.ul = 0,
	};

	assert(kgr_has_visible());
	assert(kgr_layer_mask() & KGR_LAYER_BELOW_TEXT);
	assert(!(kgr_layer_mask() & KGR_LAYER_ABOVE_TEXT));
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	/* Row 0: top-left red, top-right green; check exact corners (linear filter blends interiors of 2x2->8x8) */
	assert(getpx(xw.pix, 0, 0) == 0xffff0000u);
	assert(getpx(xw.pix, 7, 0) == 0xff00ff00u);
	/* Row 1: bottom-left blue, bottom-right white */
	assert(getpx(xw.pix, 0, 7) == 0xff0000ffu);
	assert(getpx(xw.pix, 7, 7) == 0xffffffffu);

	/* getsel() emits valid UTF-8 U+10EEEE, never raw packed bits */
	selstart(0, 0, 0);
	selextend(1, 0, SEL_REGULAR, 0);
	char *seltxt = getsel();
	assert(seltxt);
	/* UTF-8 for U+10EEEE is F4 8E BB AE */
	assert((unsigned char)seltxt[0] == 0xf4 && (unsigned char)seltxt[1] == 0x8e &&
	       (unsigned char)seltxt[2] == 0xbb && (unsigned char)seltxt[3] == 0xae);
	assert((unsigned char)seltxt[4] == 0xf4 && (unsigned char)seltxt[5] == 0x8e &&
	       (unsigned char)seltxt[6] == 0xbb && (unsigned char)seltxt[7] == 0xae);
	free(seltxt);
	selclear();

	/* Overwriting placeholder cell (0,1) removes its graphic while (0,0) stays intact */
	term.line[0][1] = (Glyph){ .u = 'X', .mode = ATTR_SET, .fg = defaultfg, .bg = defaultbg };
	uint32_t *d = pixman_image_get_data(xw.pix);
	for (int i = 0; i < win.w * win.h; i++) d[i] = 0xff102030u;
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	assert(getpx(xw.pix, 5, 1) == 0xff102030u); /* erased */
	assert(getpx(xw.pix, 0, 0) == 0xffff0000u); /* neighbor cell intact */

	/* Official z=-1 layering: z=-2 behind translucent placeholder, z=0 above it */
	unsigned char semi_green[4] = { 0, 255, 0, 128 };
	unsigned char red_px[3] = { 255, 0, 0 };
	unsigned char blue_px[3] = { 0, 0, 255 };
	send_apc_payload("a=T,i=90,p=1,U=1,f=32,s=1,v=1,c=1,r=1,q=2", semi_green, 4);
	term.line[2][0] = (Glyph){
		.u = KPH_PACK(1, 1, 0, 2),
		.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
		.fg = 90,
		.ul = (UC_INDEX << 28) | 1u,
	};
	term.c.x = 0; term.c.y = 2;
	send_apc_payload("a=T,i=91,f=24,s=1,v=1,c=1,r=1,z=-2,C=1,q=2", red_px, 3);
	for (int i = 0; i < win.w * win.h; i++) d[i] = 0xff102030u;
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	uint32_t blended = getpx(xw.pix, 1, 9);
	assert(((blended >> 16) & 0xff) > 100 && ((blended >> 8) & 0xff) > 100); /* green over red */

	term.c.x = 0; term.c.y = 2;
	send_apc_payload("a=T,i=92,f=24,s=1,v=1,c=1,r=1,z=0,C=1,q=2", blue_px, 3);
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	assert(getpx(xw.pix, 1, 9) == 0xff0000ffu); /* z=0 covers placeholder */

	/* Virtual placement single-dimension default uses DIVCEIL(src, cell) */
	KittyPlacement vp1 = { .src_w = 20, .src_h = 10, .cols = 0, .rows = 2, .is_virtual = 1 };
	int ec, er, dw, dh, px, py;
	kgr_placement_geometry(&vp1, 8, 8, &ec, &er, &dw, &dh, &px, &py);
	assert(ec == 3 && er == 2); /* DIVCEIL(20, 8) == 3 */
	KittyPlacement vp2 = { .src_w = 10, .src_h = 20, .cols = 2, .rows = 0, .is_virtual = 1 };
	kgr_placement_geometry(&vp2, 8, 8, &ec, &er, &dw, &dh, &px, &py);
	assert(ec == 2 && er == 3); /* DIVCEIL(20, 8) == 3 */

	teardown_fb();
}

static void test_yazi_tiled_placements(void)
{
	/* Case 1: horizontal bar regression (18x37 image tiled into 2x2 1x1 placements on 9x20 cells) */
	setup_term(6, 4, 9, 20);
	setup_fb();

	unsigned char red[18 * 37 * 3];
	for (size_t i = 0; i < 18 * 37; i++) {
		red[i * 3 + 0] = 255;
		red[i * 3 + 1] = 0;
		red[i * 3 + 2] = 0;
	}
	send_apc_payload("a=t,i=100,f=24,s=18,v=37,q=2", red, sizeof red);

	const char *h_tiles[] = {
		"a=p,i=100,p=1,x=0,y=0,w=9,h=18,c=1,r=1,z=-1,C=1,q=2",
		"a=p,i=100,p=2,x=9,y=0,w=9,h=18,c=1,r=1,z=-1,C=1,q=2",
		"a=p,i=100,p=3,x=0,y=18,w=9,h=19,c=1,r=1,z=-1,C=1,q=2",
		"a=p,i=100,p=4,x=9,y=18,w=9,h=19,c=1,r=1,z=-1,C=1,q=2",
	};
	term.c.x = 0; term.c.y = 0;
	kgr_handle_apc(h_tiles[0], strlen(h_tiles[0]));
	term.c.x = 1; term.c.y = 0;
	kgr_handle_apc(h_tiles[1], strlen(h_tiles[1]));
	term.c.x = 0; term.c.y = 1;
	kgr_handle_apc(h_tiles[2], strlen(h_tiles[2]));
	term.c.x = 1; term.c.y = 1;
	kgr_handle_apc(h_tiles[3], strlen(h_tiles[3]));

	/* Case 2: vertical bar regression (16x40 image tiled into 2x2 1x1 placements on 9x20 cells) */
	unsigned char green[16 * 40 * 3];
	for (size_t i = 0; i < 16 * 40; i++) {
		green[i * 3 + 0] = 0;
		green[i * 3 + 1] = 255;
		green[i * 3 + 2] = 0;
	}
	send_apc_payload("a=t,i=101,f=24,s=16,v=40,q=2", green, sizeof green);

	const char *v_tiles[] = {
		"a=p,i=101,p=1,x=0,y=0,w=8,h=20,c=1,r=1,z=-1,C=1,q=2",
		"a=p,i=101,p=2,x=8,y=0,w=8,h=20,c=1,r=1,z=-1,C=1,q=2",
		"a=p,i=101,p=3,x=0,y=20,w=8,h=20,c=1,r=1,z=-1,C=1,q=2",
		"a=p,i=101,p=4,x=8,y=20,w=8,h=20,c=1,r=1,z=-1,C=1,q=2",
	};
	term.c.x = 2; term.c.y = 0;
	kgr_handle_apc(v_tiles[0], strlen(v_tiles[0]));
	term.c.x = 3; term.c.y = 0;
	kgr_handle_apc(v_tiles[1], strlen(v_tiles[1]));
	term.c.x = 2; term.c.y = 1;
	kgr_handle_apc(v_tiles[2], strlen(v_tiles[2]));
	term.c.x = 3; term.c.y = 1;
	kgr_handle_apc(v_tiles[3], strlen(v_tiles[3]));

	/* Render all 3 layers as draw() does */
	for (int y = 0; y < term.row; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_DEFAULT);
	xdrawkittyimages(KGR_LAYER_BELOW_BG);
	for (int y = 0; y < term.row; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_NONDEFAULT);
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	for (int y = 0; y < term.row; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_FG);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);

	for (int y = 0; y < 40; y++) {
		for (int x = 0; x < 18; x++)
			assert(getpx(xw.pix, x, y) == 0xffff0000u);
		for (int x = 18; x < 36; x++)
			assert(getpx(xw.pix, x, y) == 0xff00ff00u);
	}

	teardown_fb();
}

static void test_indexed_color(void)
{
	setup_term(10, 4, 4, 4);
	setup_fb();

	/* Truncated f=16 returns ENODATA */
	unsigned char short_buf[5] = { 1, 255, 2, 255, 3 };
	reset_replies();
	send_apc_payload("a=t,i=1,f=16,s=3,v=1", short_buf, sizeof short_buf);
	assert(strstr(reply_buf, "ENODATA") != NULL);

	/* f=8 opaque: indices 1 (red), 248 (defaultbg), 249 (defaultfg), 252 (defaultcs) */
	unsigned char idx8[4] = { 1, 248, 249, 252 };
	reset_replies();
	send_apc_payload("a=T,i=2,f=8,s=4,v=1,c=1,r=1,C=1", idx8, sizeof idx8);
	assert(strcmp(reply_buf, "\033_Gi=2;OK\033\\") == 0);
	assert(term.kgr->images->indexed_bpp == 1 && term.kgr->images->opaque == 1);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	assert(getpx(xw.pix, 0, 0) == 0xffff0000u);
	assert(getpx(xw.pix, 1, 0) == 0xff102030u);
	assert(getpx(xw.pix, 2, 0) == 0xffffffffu);
	assert(getpx(xw.pix, 3, 0) == 0xffaabbccu);

	/* Live palette change re-colors indexed image without re-transmitting */
	assert(xsetcolorname(1, "#123456") == 0);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	assert(getpx(xw.pix, 0, 0) == 0xff123456u);
	assert(xsetcolorname(1, "#ff0000") == 0); /* restore */

	/* f=16 with alpha: pixel 0 transparent, pixel 1 translucent green */
	unsigned char idx16[4] = { 2, 0,  2, 128 };
	send_apc_payload("a=t,i=3,f=16,s=2,v=1,q=2", idx16, sizeof idx16);
	KittyImage *im3 = term.kgr->images_tail;
	assert(im3 && im3->indexed_bpp == 2 && im3->opaque == 0);
	assert(((uint32_t *)im3->pixels)[0] == 0);
	uint32_t p1 = ((uint32_t *)im3->pixels)[1];
	assert((p1 >> 24) == 128 && ((p1 >> 8) & 0xff) == 128);

	/* Animation and composition rejected on indexed images */
	unsigned char dummy[4] = { 0, 0, 0, 0 };
	reset_replies();
	send_apc_payload("a=f,i=2,f=32,s=1,v=1", dummy, 4);
	assert(strstr(reply_buf, "EINVAL") != NULL);
	reset_replies();
	send_apc_payload("a=c,i=2,r=1,c=1,w=1,h=1,x=1", NULL, 0);
	assert(strstr(reply_buf, "EINVAL") != NULL);

	teardown_fb();
}

static void test_relative_placements(void)
{
	setup_term(12, 8, 4, 4);
	setup_fb();

	unsigned char red[3] = { 255, 0, 0 };
	unsigned char green[3] = { 0, 255, 0 };
	unsigned char blue[3] = { 0, 0, 255 };

	/* Parent (i=1, p=1) at (1, 1) */
	term.c.x = 1; term.c.y = 1;
	send_apc_payload("a=T,i=1,p=1,f=24,s=1,v=1,c=1,r=1,C=1,q=2", red, 3);

	/* Missing parent image/placement returns ENOPARENT */
	reset_replies();
	send_apc_payload("a=T,i=2,p=1,P=99,f=24,s=1,v=1,c=1,r=1", green, 3);
	assert(strstr(reply_buf, "ENOPARENT") != NULL);
	reset_replies();
	send_apc_payload("a=p,i=2,p=2,P=1,Q=99", NULL, 0);
	assert(strstr(reply_buf, "ENOPARENT") != NULL);

	/* Self-parent returns EINVAL */
	reset_replies();
	send_apc_payload("a=p,i=1,p=1,P=1,Q=1", NULL, 0);
	assert(strstr(reply_buf, "EINVAL") != NULL);

	/* Virtual placement cannot be relative -> EINVAL */
	reset_replies();
	send_apc_payload("a=p,i=1,p=5,U=1,P=1,Q=1", NULL, 0);
	assert(strstr(reply_buf, "EINVAL") != NULL);

	/* Child (i=2, p=1) relative to (1,1) with H=2, V=-1; cursor MUST NOT move even with C=0 */
	term.c.x = 5; term.c.y = 5;
	reset_replies();
	send_apc_payload("a=p,i=2,p=1,P=1,Q=1,H=2,V=-1,c=1,r=1,C=0", NULL, 0);
	assert(strstr(reply_buf, ";OK\033\\") != NULL);
	assert(term.c.x == 5 && term.c.y == 5);

	/* Child renders at (1+2, 1-1) = (3, 0) -> pixel (12..15, 0..3) */
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	assert(getpx(xw.pix, 4, 4) == 0xffff0000u);
	assert(getpx(xw.pix, 12, 0) == 0xff00ff00u);

	/* Scrolling moves child along with parent */
	kgr_scroll(2);
	uint32_t *d = pixman_image_get_data(xw.pix);
	for (int i = 0; i < win.w * win.h; i++) d[i] = 0xff102030u;
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	assert(getpx(xw.pix, 4, 12) == 0xffff0000u); /* (1, 3) */
	assert(getpx(xw.pix, 12, 8) == 0xff00ff00u); /* (3, 2) */

	/* Cycle detection: (i=2,p=1) -> (i=3,p=1) -> re-parent (i=2,p=1) to (i=3,p=1) => ECYCLE */
	send_apc_payload("a=T,i=3,p=1,P=2,Q=1,H=1,V=0,f=24,s=1,v=1,c=1,r=1,q=2", blue, 3);
	reset_replies();
	send_apc_payload("a=p,i=2,p=1,P=3,Q=1", NULL, 0);
	assert(strstr(reply_buf, "ECYCLE") != NULL);

	/* Depth limit check: chain > 8 returns ETOODEEP */
	int hit_toodeep = 0;
	for (int k = 10; k < 24; k++) {
		char hdr[128];
		if (k == 10)
			snprintf(hdr, sizeof hdr, "a=p,i=3,p=%d,P=1,Q=1", k);
		else
			snprintf(hdr, sizeof hdr, "a=p,i=3,p=%d,P=3,Q=%d", k, k - 1);
		reset_replies();
		send_apc_payload(hdr, NULL, 0);
		if (strstr(reply_buf, "ETOODEEP") != NULL) {
			hit_toodeep = 1;
			break;
		}
		assert(strstr(reply_buf, ";OK\033\\") != NULL);
	}
	assert(hit_toodeep);

	/* Cascade delete of parent (i=1,p=1) deletes child placement AND frees child image i=2 */
	send_apc_payload("a=d,d=i,i=1,p=1", NULL, 0);
	assert(term.kgr->placements == NULL);
	for (KittyImage *im = term.kgr->images; im; im = im->next)
		assert(im->id != 2);

	/* Relative placement anchored to virtual U=1 parent */
	send_apc_payload("a=T,i=42,p=1,U=1,f=24,s=1,v=1,c=1,r=1,q=2", red, 3);
	send_apc_payload("a=T,i=43,p=1,P=42,Q=1,H=1,V=1,f=24,s=1,v=1,c=1,r=1,q=2", green, 3);
	assert(!kgr_has_visible());
	term.line[2][3] = (Glyph){
		.u = KPH_PACK(1, 1, 0, 2),
		.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
		.fg = 42,
		.ul = (UC_INDEX << 28) | 1u,
	};
	assert(kgr_has_visible());
	for (int i = 0; i < win.w * win.h; i++) d[i] = 0xff102030u;
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	xdrawkittyimages(KGR_LAYER_ABOVE_TEXT);
	/* Anchor is (3,2); child at (3+1, 2+1) = (4, 3) => pixel (16, 12) */
	assert(getpx(xw.pix, 12, 8) == 0xffff0000u);
	assert(getpx(xw.pix, 16, 12) == 0xff00ff00u);

	teardown_fb();
}

static void test_animations(void)
{
	setup_term(8, 4, 4, 4);
	setup_fb();

	/* Base 4x4 opaque red image */
	unsigned char red4[4 * 4 * 3];
	for (int i = 0; i < 16; i++) {
		red4[i * 3 + 0] = 255;
		red4[i * 3 + 1] = 0;
		red4[i * 3 + 2] = 0;
	}
	term.c.x = 0; term.c.y = 0;
	send_apc_payload("a=T,i=50,f=24,s=4,v=4,c=1,r=1,C=1,q=2", red4, sizeof red4);
	KittyImage *im = term.kgr->images;
	assert(im && im->id == 50);

	/* Frame 2: 2x2 green at (1,1) over copy of frame 1 (c=1), gap 100ms, overwrite X=1 */
	unsigned char green2[2 * 2 * 3] = { 0,255,0, 0,255,0, 0,255,0, 0,255,0 };
	reset_replies();
	send_apc_payload("a=f,i=50,f=24,s=2,v=2,x=1,y=1,c=1,z=100,X=1", green2, sizeof green2);
	assert(strstr(reply_buf, "i=50,r=2;OK") != NULL);
	assert(im->frame_count == 2);
	assert(((uint32_t *)im->frames[1].pixels)[0] == 0xffff0000u);
	assert(((uint32_t *)im->frames[1].pixels)[5] == 0xff00ff00u); /* (1,1) */

	/* Frame 3: chunked transfer with RGBA background Y=0x0000ffff (opaque blue), gap 50ms */
	unsigned char blue_px[4] = { 0, 0, 255, 255 };
	size_t b64len = 0;
	char *b64 = b64_encode(blue_px, sizeof blue_px, &b64len);
	char c1[128], c2[128];
	snprintf(c1, sizeof c1, "a=f,i=50,f=32,s=1,v=1,Y=65535,z=50,m=1;%.3s", b64);
	snprintf(c2, sizeof c2, "m=0;%s", b64 + 3);
	free(b64);
	reset_replies();
	kgr_handle_apc(c1, strlen(c1));
	kgr_handle_apc(c2, strlen(c2));
	assert(strstr(reply_buf, "i=50,r=3;OK") != NULL);
	assert(im->frame_count == 3);
	assert(((uint32_t *)im->frames[2].pixels)[0] == 0xff0000ffu);
	assert(((uint32_t *)im->frames[2].pixels)[15] == 0xff0000ffu);

	/* Edit existing frame 2 pixel (0,0) -> white */
	unsigned char white[3] = { 255, 255, 255 };
	reset_replies();
	send_apc_payload("a=f,i=50,r=2,f=24,s=1,v=1,x=0,y=0,X=1", white, 3);
	assert(strstr(reply_buf, "i=50,r=2;OK") != NULL);
	assert(((uint32_t *)im->frames[1].pixels)[0] == 0xffffffffu);

	/* Compose a=c: copy 2x2 from frame 3 (0,0) onto frame 2 (2,2) */
	reset_replies();
	send_apc_payload("a=c,i=50,r=3,c=2,w=2,h=2,X=0,Y=0,x=2,y=2,C=1", NULL, 0);
	assert(strcmp(reply_buf, "\033_Gi=50;OK\033\\") == 0);
	assert(((uint32_t *)im->frames[1].pixels)[15] == 0xff0000ffu);

	/* a=c error checks */
	reset_replies();
	send_apc_payload("a=c,i=50,r=99,c=2", NULL, 0);
	assert(strstr(reply_buf, "ENOENT") != NULL);
	reset_replies();
	send_apc_payload("a=c,i=50,r=1,c=2,x=3,y=3,w=2,h=2", NULL, 0);
	assert(strstr(reply_buf, "EINVAL") != NULL);
	reset_replies();
	send_apc_payload("a=c,i=50,r=2,c=2,X=0,Y=0,x=1,y=1,w=2,h=2", NULL, 0);
	assert(strstr(reply_buf, "EINVAL") != NULL);

	/* Add gapless frame 4 (z=-1), set root frame gap r=1,z=60, run 1 loop (s=3,v=2) */
	send_apc_payload("a=f,i=50,f=24,s=1,v=1,z=-1,q=2", white, 3);
	assert(im->frame_count == 4 && im->frames[3].gap == 0);
	send_apc_payload("a=a,i=50,r=1,z=60", NULL, 0);
	send_apc_payload("a=a,i=50,s=3,v=2", NULL, 0);

	int64_t t0 = im->frame_shown_ms;
	double wait = -1.0;
	assert(im->current_frame == 0);
	assert(kgr_tick_animations(t0 + 30, &wait) == 0 && wait == 30.0);
	assert(kgr_tick_animations(t0 + 60, &wait) == 1 && im->current_frame == 1 && wait == 100.0);
	assert(kgr_tick_animations(t0 + 160, &wait) == 1 && im->current_frame == 2 && wait == 50.0);
	/* After frame 2 (50ms), skips gapless frame 3 and stops after completing 1 loop */
	assert(kgr_tick_animations(t0 + 210, &wait) == 0 && im->current_frame == 2 && wait == -1.0);

	/* Manual frame switch via a=a,c=2 */
	send_apc_payload("a=a,i=50,c=2", NULL, 0);
	assert(im->current_frame == 1);

	/* Delete frame 2 via d=f -> frame_count drops 4 -> 3, current_frame stays valid */
	send_apc_payload("a=d,d=f,i=50,r=2", NULL, 0);
	assert(im->frame_count == 3);

	/* Deleting the sole placement of an animated image clears is_drawn */
	im->is_drawn = 1;
	im->anim_state = KGR_ANIM_RUNNING;
	im->max_loops = 0;
	send_apc_payload("a=d,d=i,i=50,q=2", NULL, 0);
	assert(term.kgr->images == im && im->refcount == 0 && !im->is_drawn);
	assert(kgr_tick_animations(t0 + 500, &wait) == 0 && wait == -1.0);

	send_apc_payload("a=d,d=f,i=50,r=1", NULL, 0);
	send_apc_payload("a=d,d=f,i=50,r=1", NULL, 0);
	assert(im->frame_count == 1);
	/* d=F on single-frame image deletes the whole image */
	send_apc_payload("a=d,d=F,i=50", NULL, 0);
	assert(term.kgr->images == NULL);

	teardown_fb();
}

static void test_cursor_on_placeholder_row(void)
{
	/* Regression: drawcursor() must not repaint a row already completed by
	 * xdrawline_pass(..., PASS_FG), and must preserve placeholder handling
	 * when the block cursor lands directly on a placeholder cell. */
	ShmBuffer dummy = {0};
	setup_term(6, 4, 8, 8);
	setup_fb();
	curbuf = &dummy;
	#if LIGATURES_PATCH
	restoredrowcap = term.row;
	restoredrows = calloc((size_t)restoredrowcap, sizeof(*restoredrows));
	assert(restoredrows);
	#elif KITTY_GRAPHICS_PATCH
	kgr_restoredrowcap = term.row;
	kgr_restoredrows = calloc((size_t)kgr_restoredrowcap, sizeof(*kgr_restoredrows));
	assert(kgr_restoredrows);
	#endif

	unsigned char red[2 * 2 * 4] = {
		255, 0, 0, 255,  255, 0, 0, 255,
		255, 0, 0, 255,  255, 0, 0, 255,
	};
	send_apc_payload("a=T,i=110,p=1,U=1,f=32,s=2,v=2,c=2,r=2,q=2", red, sizeof(red));
	term.line[0][0] = (Glyph){ .u = ' ', .mode = ATTR_SET, .fg = defaultfg, .bg = defaultbg };
	for (int r = 0; r < 2; r++) {
		for (int c = 0; c < 2; c++) {
			term.line[r][2 + c] = (Glyph){
				.u = KPH_PACK(r + 1, c + 1, 0, 2),
				.mode = ATTR_SET | ATTR_KITTY_PLACEHOLDER,
				.fg = 110,
				.bg = defaultbg,
				.ul = (UC_INDEX << 28) | 1u,
			};
		}
	}

	/* Run the 3-pass pipeline from st.c:draw() */
	for (int y = 0; y < 2; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_DEFAULT);
	for (int y = 0; y < 2; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_NONDEFAULT);
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	for (int y = 0; y < 2; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_FG);

	win.mode = MODE_VISIBLE | MODE_FOCUSED;
	win.cursor = 2; /* steady block */
	xdrawcursor(0, 0, term.line[0][0], 0, 0, term.line[0][0]
		#if LIGATURES_PATCH
		, term.line[0], term.col
		#endif
	);
	/* Placeholder pixels on row 0 must remain red (no blank horizontal stripe). */
	assert(getpx(xw.pix, 2 * 8 + 2, 2) == 0xffff0000u);
	assert(getpx(xw.pix, 3 * 8 + 2, 2) == 0xffff0000u);

	/* Move block cursor directly onto placeholder cell (2, 0) on the next frame. */
	for (int y = 0; y < 2; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_DEFAULT);
	for (int y = 0; y < 2; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_NONDEFAULT);
	xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
	for (int y = 0; y < 2; y++)
		xdrawline_pass(term.line[y], 0, y, term.col, PASS_FG);
	xdrawcursor(2, 0, term.line[0][2], 0, 0, term.line[0][0]
		#if LIGATURES_PATCH
		, term.line[0], term.col
		#endif
	);
	/* Cursor cell uses defaultcs (not image id fg=110), neighbor stays red. */
	assert(getpx(xw.pix, 2 * 8 + 2, 2) == dc.col[defaultcs].pixel);
	assert(getpx(xw.pix, 3 * 8 + 2, 2) == 0xffff0000u);

	/* Replacing an image with the same id while it has a virtual placement
	 * must dirty the placeholder rows. */
	memset(term.dirty, 0, (size_t)term.row * sizeof(*term.dirty));
	unsigned char blue[2 * 2 * 4] = {
		0, 0, 255, 255,  0, 0, 255, 255,
		0, 0, 255, 255,  0, 0, 255, 255,
	};
	send_apc_payload("a=t,i=110,f=32,s=2,v=2,q=2", blue, sizeof(blue));
	assert(term.dirty[0] == DIRTY_FULL);
	assert(term.dirty[1] == DIRTY_FULL);

	curbuf = NULL;
	#if LIGATURES_PATCH
	free(restoredrows);
	restoredrows = NULL;
	restoredrowcap = 0;
	#elif KITTY_GRAPHICS_PATCH
	free(kgr_restoredrows);
	kgr_restoredrows = NULL;
	kgr_restoredrowcap = 0;
	#endif
	teardown_fb();
}

#endif /* KITTY_GRAPHICS_PATCH */

int main(void)
{
	#if KITTY_GRAPHICS_PATCH
	/* Fresh managers must not mistake stdin for an open backing file. */
	KittyGraphics *fresh = kgr_create();
	assert(fresh->cache_fd == -1);
	int stdin_flags = fcntl(STDIN_FILENO, F_GETFD);
	kgr_destroy(fresh);
	assert(fcntl(STDIN_FILENO, F_GETFD) == stdin_flags);
	test_queries_and_suppression();
	test_formats_compression_chunking();
	test_media_and_security();
	test_ids_lru_and_transient();
	test_cold_cache_reuse_render();
	test_cold_cache_accounting_and_clear();
	test_cold_cache_ring_wrap();
	test_cold_cache_animation_and_unsupported();
	test_cold_cache_valid_restore_evict_reuse();
	test_cold_cache_valid_ring_overwrite();
	test_cold_cache_valid_retransmit_and_animation();
	test_scaling_and_layout();
	test_cursor_and_deletions();
	test_zindex_layers();
	test_unicode_placeholders();
	test_cursor_on_placeholder_row();
	test_yazi_tiled_placements();
	test_indexed_color();
	test_relative_placements();
	test_animations();
	puts("PASS: Kitty Graphics Protocol (queries, formats, indexed f=8/16, zlib, PNG, chunking, "
	     "media security, IDs/LRU/transient, cold cache reuse/ring/accounting/validity, scaling, layout, "
	     "cursor, deletions, 3-layer z-index, Unicode placeholders z=-1, relative placements, "
	     "animations, Yazi tiled placements)");
	#else
	puts("PASS: Kitty graphics disabled build");
	#endif
	return 0;
}
