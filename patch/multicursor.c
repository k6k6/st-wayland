/* Kitty multiple cursors protocol implementation.
 * https://sw.kovidgoyal.net/kitty/multiple-cursors-protocol/
 *
 * Uses a lazily allocated per-cell shape grid (0 bytes while no extra cursors
 * are active) so Glyph stays 20 bytes and scrolling/idle terminals pay no cost.
 */
#include <stdarg.h>

static struct {
	uint8_t *cells;       /* cols * rows, NULL when count == 0 */
	uint16_t *rowcount;   /* per-row active cursor counts, NULL when count == 0 */
	int cols, rows;
	int count;
	uint32_t gen;
	MultiCursorColor text_col;
	MultiCursorColor cursor_col;
} mc;

int
tmc_has_cursors(void)
{
	return mc.count > 0;
}

uint32_t
tmc_generation(void)
{
	return mc.gen;
}

int
tmc_row_has_cursors(int y)
{
	if (!mc.rowcount || y < 0 || y >= mc.rows)
		return 0;
	return mc.rowcount[y] > 0;
}

uint8_t
tmc_cell_shape(int x, int y)
{
	if (!mc.cells || x < 0 || x >= mc.cols || y < 0 || y >= mc.rows)
		return MC_NONE;
	return mc.cells[(size_t)y * (size_t)mc.cols + (size_t)x];
}

MultiCursorColor
tmc_text_color(void)
{
	return mc.text_col;
}

MultiCursorColor
tmc_cursor_color(void)
{
	return mc.cursor_col;
}

void
tmc_dirty_rows(void)
{
	int y, lim;

	if (!mc.rowcount || !term.dirty)
		return;
	lim = MIN(mc.rows, term.row);
	for (y = 0; y < lim; y++) {
		if (mc.rowcount[y] > 0)
			tsetdirt(y, y);
	}
}

static void
mc_free_grid(void)
{
	free(mc.cells);
	free(mc.rowcount);
	mc.cells = NULL;
	mc.rowcount = NULL;
	mc.count = 0;
}

static void
mc_ensure_grid(void)
{
	if (mc.cells && mc.cols == term.col && mc.rows == term.row)
		return;
	tmc_resize(term.col, term.row);
	if (!mc.cells && term.col > 0 && term.row > 0) {
		size_t ncells = (size_t)term.col * (size_t)term.row;
		mc.cols = term.col;
		mc.rows = term.row;
		mc.cells = xmalloc(ncells);
		memset(mc.cells, 0, ncells);
		mc.rowcount = xmalloc((size_t)term.row * sizeof(*mc.rowcount));
		memset(mc.rowcount, 0, (size_t)term.row * sizeof(*mc.rowcount));
	}
}

static void
mc_set_cell(int x, int y, uint8_t shape)
{
	size_t idx;
	uint8_t old;

	if (!BETWEEN(x, 0, term.col - 1) || !BETWEEN(y, 0, term.row - 1))
		return;
	if (shape == MC_NONE && !mc.cells)
		return;
	if (shape != MC_NONE)
		mc_ensure_grid();
	else if (mc.cols != term.col || mc.rows != term.row)
		tmc_resize(term.col, term.row);
	if (!mc.cells || x >= mc.cols || y >= mc.rows)
		return;

	idx = (size_t)y * (size_t)mc.cols + (size_t)x;
	old = mc.cells[idx];
	if (old == shape)
		return;

	mc.cells[idx] = shape;
	if (old == MC_NONE) {
		mc.rowcount[y]++;
		mc.count++;
	} else if (shape == MC_NONE) {
		if (mc.rowcount[y] > 0)
			mc.rowcount[y]--;
		if (mc.count > 0)
			mc.count--;
	}
	mc.gen++;
	tsetdirt(y, y);
	if (mc.count == 0)
		mc_free_grid();
}

static void
tmc_clear(void)
{
	if (mc.count > 0) {
		tmc_dirty_rows();
		mc_free_grid();
		mc.gen++;
	} else if (mc.cells || mc.rowcount) {
		mc_free_grid();
	}
}

static void
tmc_reset(void)
{
	tmc_clear();
	memset(&mc.text_col, 0, sizeof(mc.text_col));
	memset(&mc.cursor_col, 0, sizeof(mc.cursor_col));
	mc.gen++;
}

static void
tmc_resize(int col, int row)
{
	if (col <= 0 || row <= 0) {
		mc_free_grid();
		mc.cols = MAX(col, 0);
		mc.rows = MAX(row, 0);
		return;
	}
	if (mc.count == 0 || !mc.cells) {
		mc_free_grid();
		mc.cols = col;
		mc.rows = row;
		return;
	}
	if (mc.cols == col && mc.rows == row)
		return;

	int minc = MIN(mc.cols, col);
	int minr = MIN(mc.rows, row);
	size_t sz = (size_t)col * (size_t)row;
	uint8_t *ncells = xmalloc(sz);
	uint16_t *nrc = xmalloc((size_t)row * sizeof(*nrc));
	int total = 0;

	memset(ncells, 0, sz);
	memset(nrc, 0, (size_t)row * sizeof(*nrc));
	for (int y = 0; y < minr; y++) {
		const uint8_t *src = mc.cells + (size_t)y * (size_t)mc.cols;
		uint8_t *dst = ncells + (size_t)y * (size_t)col;
		for (int x = 0; x < minc; x++) {
			if (src[x] != MC_NONE) {
				dst[x] = src[x];
				nrc[y]++;
				total++;
			}
		}
	}
	free(mc.cells);
	free(mc.rowcount);
	if (total == 0) {
		free(ncells);
		free(nrc);
		mc.cells = NULL;
		mc.rowcount = NULL;
		mc.count = 0;
	} else {
		mc.cells = ncells;
		mc.rowcount = nrc;
		mc.count = total;
	}
	mc.cols = col;
	mc.rows = row;
	mc.gen++;
}

static void
mc_appendf(char **buf, size_t *len, size_t *cap, const char *fmt, ...)
{
	va_list ap, ap2;
	int need;

	va_start(ap, fmt);
	va_copy(ap2, ap);
	need = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (need < 0) {
		va_end(ap2);
		return;
	}
	if (*len + (size_t)need + 1 > *cap) {
		size_t ncap = *cap ? *cap : 128;
		while (ncap < *len + (size_t)need + 1)
			ncap *= 2;
		*buf = xrealloc(*buf, ncap);
		*cap = ncap;
	}
	vsnprintf(*buf + *len, (size_t)need + 1, fmt, ap2);
	va_end(ap2);
	*len += (size_t)need;
}

static int
mc_parse_uint(const char *s, const char *end, long *out)
{
	long v = 0;

	if (s >= end)
		return 0; /* empty */
	for (; s < end; s++) {
		if (*s < '0' || *s > '9')
			return -1;
		if (v < 100000000L)
			v = v * 10 + (*s - '0');
	}
	*out = v;
	return 1;
}

static void
mc_reply_color(char **buf, size_t *len, size_t *cap, int which, MultiCursorColor c)
{
	switch (c.space) {
	case MC_COLOR_SPECIAL:
		mc_appendf(buf, len, cap, ";%d:1", which);
		break;
	case MC_COLOR_RGB:
		mc_appendf(buf, len, cap, ";%d:2:%u:%u:%u", which, c.r, c.g, c.b);
		break;
	case MC_COLOR_INDEX:
		mc_appendf(buf, len, cap, ";%d:5:%u", which, c.idx);
		break;
	default:
		mc_appendf(buf, len, cap, ";%d:0", which);
		break;
	}
}

static void
mc_reply_query_cursors(void)
{
	static const uint8_t shapes[] = { MC_BLOCK, MC_BEAM, MC_UNDERLINE, MC_FOLLOW };
	char *buf = NULL;
	size_t len = 0, cap = 0;

	if (mc.count == 0 || !mc.cells) {
		static const char empty[] = "\033[>100 q";
		ttyreply(empty, sizeof(empty) - 1);
		return;
	}

	mc_appendf(&buf, &len, &cap, "\033[>100");
	for (size_t si = 0; si < LEN(shapes); si++) {
		uint8_t sh = shapes[si];
		int has_pts = 0, has_rects = 0;
		/* First emit points (run length 1..2) in a single :2: group if any. */
		for (int y = 0; y < mc.rows; y++) {
			if (!mc.rowcount[y])
				continue;
			const uint8_t *row = mc.cells + (size_t)y * (size_t)mc.cols;
			for (int x = 0; x < mc.cols; ) {
				if (row[x] != sh) {
					x++;
					continue;
				}
				int x0 = x;
				while (x < mc.cols && row[x] == sh)
					x++;
				if (x - x0 < 3) {
					if (!has_pts) {
						mc_appendf(&buf, &len, &cap, ";%u:2", sh);
						has_pts = 1;
					}
					for (int k = x0; k < x; k++)
						mc_appendf(&buf, &len, &cap, ":%d:%d", y + 1, k + 1);
				} else {
					has_rects = 1;
				}
			}
		}
		/* Then emit horizontal runs (length >= 3) in a single :4: group. */
		if (has_rects) {
			mc_appendf(&buf, &len, &cap, ";%u:4", sh);
			for (int y = 0; y < mc.rows; y++) {
				if (!mc.rowcount[y])
					continue;
				const uint8_t *row = mc.cells + (size_t)y * (size_t)mc.cols;
				for (int x = 0; x < mc.cols; ) {
					if (row[x] != sh) {
						x++;
						continue;
					}
					int x0 = x;
					while (x < mc.cols && row[x] == sh)
						x++;
					if (x - x0 >= 3)
						mc_appendf(&buf, &len, &cap, ":%d:%d:%d:%d",
							y + 1, x0 + 1, y + 1, x);
				}
			}
		}
	}
	mc_appendf(&buf, &len, &cap, " q");
	ttyreply(buf, len);
	free(buf);
}

static void
mc_reply_query_colors(void)
{
	char *buf = NULL;
	size_t len = 0, cap = 0;

	mc_appendf(&buf, &len, &cap, "\033[>101");
	mc_reply_color(&buf, &len, &cap, 30, mc.text_col);
	mc_reply_color(&buf, &len, &cap, 40, mc.cursor_col);
	mc_appendf(&buf, &len, &cap, " q");
	ttyreply(buf, len);
	free(buf);
}

static int
mc_parse_color_token(const char *s, const char *end, MultiCursorColor *out)
{
	long vals[5];
	int nvals = 0;
	const char *p = s;

	while (nvals < 5) {
		const char *colon = memchr(p, ':', (size_t)(end - p));
		const char *tokend = colon ? colon : end;
		long v = 0;
		int r = mc_parse_uint(p, tokend, &v);
		if (r < 0)
			return 0;
		vals[nvals++] = (r == 0) ? -1 : v;
		if (!colon)
			break;
		p = colon + 1;
	}
	if (nvals < 1 || vals[0] < 0)
		return 0;

	memset(out, 0, sizeof(*out));
	switch (vals[0]) {
	case MC_COLOR_UNSET:
		out->space = MC_COLOR_UNSET;
		return 1;
	case MC_COLOR_SPECIAL:
		out->space = MC_COLOR_SPECIAL;
		return 1;
	case MC_COLOR_RGB:
		if (nvals == 4 && BETWEEN(vals[1], 0, 255) &&
		    BETWEEN(vals[2], 0, 255) && BETWEEN(vals[3], 0, 255)) {
			out->space = MC_COLOR_RGB;
			out->r = (uint8_t)vals[1];
			out->g = (uint8_t)vals[2];
			out->b = (uint8_t)vals[3];
			return 1;
		}
		if (nvals == 5 && BETWEEN(vals[2], 0, 255) &&
		    BETWEEN(vals[3], 0, 255) && BETWEEN(vals[4], 0, 255)) {
			out->space = MC_COLOR_RGB;
			out->r = (uint8_t)vals[2];
			out->g = (uint8_t)vals[3];
			out->b = (uint8_t)vals[4];
			return 1;
		}
		return 0;
	case MC_COLOR_INDEX:
		if (nvals >= 2 && BETWEEN(vals[1], 0, 255)) {
			out->space = MC_COLOR_INDEX;
			out->idx = (uint8_t)vals[1];
			return 1;
		}
		return 0;
	default:
		return 0;
	}
}

static void
mc_apply_rect(uint8_t shape, long top, long left, long bot, long right)
{
	long r0, c0, r1, c1;

	if (top > bot || left > right)
		return;
	r0 = MAX(top, 1) - 1;
	c0 = MAX(left, 1) - 1;
	r1 = MIN(bot, (long)term.row) - 1;
	c1 = MIN(right, (long)term.col) - 1;
	if (r0 > r1 || c0 > c1)
		return;
	for (int y = (int)r0; y <= (int)r1; y++)
		for (int x = (int)c0; x <= (int)c1; x++)
			mc_set_cell(x, y, shape);
}

static void
mc_apply_coord_group(uint8_t shape, const char *s, const char *end)
{
	const char *colon = memchr(s, ':', (size_t)(end - s));
	const char *tokend = colon ? colon : end;
	long ctype = 0;

	if (mc_parse_uint(s, tokend, &ctype) != 1)
		return;

	if (ctype == 0) {
		mc_set_cell(term.c.x, term.c.y, shape);
		return;
	}

	if (ctype == 2) {
		long pair[2];
		int n = 0;
		const char *p;
		if (!colon)
			return;
		p = colon + 1;
		for (;;) {
			const char *next = memchr(p, ':', (size_t)(end - p));
			const char *te = next ? next : end;
			long v = 0;
			if (mc_parse_uint(p, te, &v) == 1) {
				pair[n++] = v;
				if (n == 2) {
					if (pair[0] >= 1 && pair[1] >= 1 &&
					    pair[0] <= term.row && pair[1] <= term.col)
						mc_set_cell((int)pair[1] - 1, (int)pair[0] - 1, shape);
					n = 0;
				}
			} else {
				/* Ignore incomplete/malformed pair tail. */
				break;
			}
			if (!next)
				break;
			p = next + 1;
		}
		return;
	}

	if (ctype == 4) {
		long rect[4];
		int n = 0, any = 0;
		const char *p;
		if (!colon || colon + 1 >= end) {
			if (shape == MC_NONE)
				tmc_clear();
			else
				mc_apply_rect(shape, 1, 1, term.row, term.col);
			return;
		}
		p = colon + 1;
		for (;;) {
			const char *next = memchr(p, ':', (size_t)(end - p));
			const char *te = next ? next : end;
			long v = 0;
			if (mc_parse_uint(p, te, &v) == 1) {
				any = 1;
				rect[n++] = v;
				if (n == 4) {
					mc_apply_rect(shape, rect[0], rect[1], rect[2], rect[3]);
					n = 0;
				}
			} else {
				break;
			}
			if (!next)
				break;
			p = next + 1;
		}
		if (!any) {
			if (shape == MC_NONE)
				tmc_clear();
			else
				mc_apply_rect(shape, 1, 1, term.row, term.col);
		}
	}
}

static int
tmc_handle(void)
{
	const char *body, *end, *semi, *p;
	size_t bodylen;
	long shape = 0;
	int r;

	if (csiescseq.len < 3 || csiescseq.buf[0] != '>' ||
	    csiescseq.buf[csiescseq.len - 2] != ' ' ||
	    csiescseq.buf[csiescseq.len - 1] != 'q')
		return 0;

	body = csiescseq.buf + 1;
	bodylen = csiescseq.len - 3;
	end = body + bodylen;

	for (size_t i = 0; i < bodylen; i++) {
		char ch = body[i];
		if (!((ch >= '0' && ch <= '9') || ch == ';' || ch == ':'))
			return 0;
	}

	/* Support query: CSI > SP q */
	if (bodylen == 0) {
		static const char caps[] = "\033[>1;2;3;29;30;40;100;101 q";
		ttyreply(caps, sizeof(caps) - 1);
		return 1;
	}

	semi = memchr(body, ';', bodylen);
	r = mc_parse_uint(body, semi ? semi : end, &shape);
	if (r < 0)
		return 1;
	if (r == 0)
		shape = 0;

	if (shape == 100) {
		mc_reply_query_cursors();
		return 1;
	}
	if (shape == 101) {
		mc_reply_query_colors();
		return 1;
	}
	if (shape == 30 || shape == 40) {
		if (!semi) {
			MultiCursorColor unset = {0};
			if (shape == 30) mc.text_col = unset;
			else mc.cursor_col = unset;
			tmc_dirty_rows();
			mc.gen++;
		} else {
			const char *tok = semi + 1;
			const char *next = memchr(tok, ';', (size_t)(end - tok));
			MultiCursorColor col;
			if (mc_parse_color_token(tok, next ? next : end, &col)) {
				if (shape == 30) mc.text_col = col;
				else mc.cursor_col = col;
				tmc_dirty_rows();
				mc.gen++;
			}
		}
		return 1;
	}
	if (shape == MC_NONE || shape == MC_BLOCK || shape == MC_BEAM ||
	    shape == MC_UNDERLINE || shape == MC_FOLLOW) {
		if (!semi) {
			if (shape == MC_NONE)
				tmc_clear();
			return 1;
		}
		p = semi + 1;
		for (;;) {
			const char *next = memchr(p, ';', (size_t)(end - p));
			const char *ge = next ? next : end;
			if (p < ge)
				mc_apply_coord_group((uint8_t)shape, p, ge);
			if (!next)
				break;
			p = next + 1;
		}
		return 1;
	}
	return 1;
}
