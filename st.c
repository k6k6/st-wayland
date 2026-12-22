/* See LICENSE for license details. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#include "st.h"
#include "win.h"

#if KITTY_GRAPHICS_PATCH
#include "kitty_graphics.h"
#endif // KITTY_GRAPHICS_PATCH

#if   defined(__linux)
 #include <pty.h>
#elif defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
 #include <util.h>
#elif defined(__FreeBSD__) || defined(__DragonFly__)
 #include <libutil.h>
#endif

/* Arbitrary sizes */
#define UTF_INVALID   0xFFFD
#define UTF_SIZ       4
#define ESC_BUF_SIZ   2048
#define ESC_ARG_SIZ   32
#define CAR_PER_ARG   6
#define STR_BUF_SIZ   (128*UTF_SIZ)
#define STR_ARG_SIZ   ESC_ARG_SIZ
#define STR_TERM_ST   "\033\\"
#define STR_TERM_BEL  "\007"

/* macros */
#define IS_SET(flag)    ((term.mode & (flag)) != 0)
#define WIN_IS_SET(flag) ((win.mode & (flag)) != 0)
#define ISCONTROLC0(c)  (BETWEEN(c, 0, 0x1f) || (c) == 0x7f)
#define ISCONTROLC1(c)  (BETWEEN(c, 0x80, 0x9f))
#define ISCONTROL(c)    (ISCONTROLC0(c) || ISCONTROLC1(c))
#define ISDELIM(u)      (u && wcschr(worddelimiters, u))

enum term_mode {
	MODE_WRAP         = 1 << 0,
	MODE_INSERT       = 1 << 1,
	MODE_ALTSCREEN    = 1 << 2,
	MODE_CRLF         = 1 << 3,
	MODE_ECHO         = 1 << 4,
	MODE_PRINT        = 1 << 5,
	MODE_UTF8         = 1 << 6,
};

#if REFLOW_PATCH
enum scroll_mode {
	SCROLL_RESIZE = -1,
	SCROLL_NOSAVEHIST = 0,
	SCROLL_SAVEHIST = 1
};
#endif // REFLOW_PATCH

enum cursor_movement {
	CURSOR_SAVE,
	CURSOR_LOAD
};

enum cursor_state {
	CURSOR_DEFAULT  = 0,
	CURSOR_WRAPNEXT = 1,
	CURSOR_ORIGIN   = 2
};

enum charset {
	CS_GRAPHIC0,
	CS_GRAPHIC1,
	CS_UK,
	CS_USA,
	CS_MULTI,
	CS_GER,
	CS_FIN
};

enum escape_state {
	ESC_START      = 1,
	ESC_CSI        = 2,
	ESC_STR        = 4,  /* DCS, OSC, PM, APC */
	ESC_ALTCHARSET = 8,
	ESC_STR_END    = 16, /* a final string was encountered */
	ESC_TEST       = 32, /* Enter in test mode */
	ESC_UTF8       = 64,
};

typedef struct {
	int mode;
	int type;
	int snap;
	/*
	 * Selection variables:
	 * nb – normalized coordinates of the beginning of the selection
	 * ne – normalized coordinates of the end of the selection
	 * ob – original coordinates of the beginning of the selection
	 * oe – original coordinates of the end of the selection
	 */
	struct {
		int x, y;
	} nb, ne, ob, oe;

	int alt;
} Selection;

/* CSI Escape sequence structs */
/* ESC '[' [[ [<priv>] <arg> [;]] <mode> [<mode>]] */
typedef struct {
	char buf[ESC_BUF_SIZ]; /* raw string */
	size_t len;            /* raw string length */
	char priv;
	int arg[ESC_ARG_SIZ];
	int narg;              /* nb of args */
	char mode[2];
	int carg[ESC_ARG_SIZ][CAR_PER_ARG]; /* colon args */
	int ncarg[ESC_ARG_SIZ];             /* number of colon args */
} CSIEscape;

/* STR Escape sequence structs */
/* ESC type [[ [<priv>] <arg> [;]] <mode>] ESC '\' */
typedef struct {
	char type;             /* ESC type ... */
	char *buf;             /* allocated raw string */
	size_t siz;            /* allocation size */
	size_t len;            /* raw string length */
	char *args[STR_ARG_SIZ];
	int narg;              /* nb of args */
    char *term;            /* terminator: ST or BEL */
} STREscape;

static void execsh(char *, char **);
static void stty(char **);
static void sigchld(int);
static void ttywriteraw(const char *, size_t);

static void csidump(void);
static void csihandle(void);
static void readcolonargs(char **, int, int[][CAR_PER_ARG], int *);
static void csiparse(void);
static void csireset(void);
static void osc_color_response(int, int, int);
static int eschandle(uchar);
static void strdump(void);
static void strhandle(void);
static void strparse(void);
static void strreset(void);

static void tprinter(char *, size_t);
static void tdumpsel(void);
static void tdumpline(int);
static void tdump(void);
#if !REFLOW_PATCH
static void tclearregion(int, int, int, int);
#endif // REFLOW_PATCH
static void tcursor(int);
static void tresetcursor(void);
#if !REFLOW_PATCH
static void tdeletechar(int);
#endif // REFLOW_PATCH
static void tdeleteline(int);
static void tinsertblank(int);
static void tinsertblankline(int);
#if !REFLOW_PATCH
static int tlinelen(int);
#endif // REFLOW_PATCH
static void tmoveto(int, int);
static void tmoveato(int, int);
static void tnewline(int);
static void tputtab(int);
static void tputc(Rune);
static void treset(void);
#if !REFLOW_PATCH
#if SCROLLBACK_PATCH
static void tscrollup(int, int, int);
#else
static void tscrollup(int, int);
#endif // SCROLLBACK_PATCH
#endif // REFLOW_PATCH
static void tscrolldown(int, int);
static void tsetattr(const int *, int);
static void tsetchar(Rune, const Glyph *, int, int);
static void tsetdirt(int, int);
static void tsetscroll(int, int);
static void tswapscreen(void);
static void tsetmode(int, int, const int *, int);
static int twrite(const char *, int, int);
static void tcontrolcode(uchar );
static void tdectest(char );
static void tdefutf8(char);
static int32_t tdefcolor(const int *, int *, int);
static int32_t tdefcolor_colon(const int *, int);
static void tdeftran(char);
static void tstrsequence(uchar);
static void selnormalize(void);
#if !REFLOW_PATCH
static void selscroll(int, int);
#endif // REFLOW_PATCH
static void selsnap(int *, int *, int);

static size_t utf8decode(const char *, Rune *, size_t);
static inline Rune utf8decodebyte(char, size_t *);
static inline char utf8encodebyte(Rune, size_t);
static inline size_t utf8validate(Rune *, size_t);

static char *base64dec(const char *);
static char base64dec_getc(const char **);

static ssize_t xwrite(int, const char *, size_t);

/* Globals */
static Selection sel;
static CSIEscape csiescseq;
#if KITTY_KEYBOARD_PATCH
/* kitty keyboard protocol: current flags and stack, per screen */
#define KITTYKBD_STACK 16
#define KITTYKBD_FLAGS 27 /* 1 disambiguate, 2 event types, 8 all keys, 16 associated text */
static struct KittyKbd {
	uchar flags, depth, stack[KITTYKBD_STACK];
} kittykbd[2];
#endif // KITTY_KEYBOARD_PATCH
/* OSC 22 pointer shape stacks, per screen */
#define POINTER_STACK_SIZE 16
static struct {
	int count;
	int stack[POINTER_STACK_SIZE]; /* CSS enum, or -1 for unspecified */
} pointerstacks[2];
static STREscape strescseq;
static int iofd = 1;
static int cmdfd;
#if EXTERNALPIPEIN_PATCH && EXTERNALPIPE_PATCH
static int csdfd;
#endif // EXTERNALPIPEIN_PATCH
static pid_t pid;

static const uchar utfbyte[UTF_SIZ + 1] = {0x80,    0, 0xC0, 0xE0, 0xF0};
static const uchar utfmask[UTF_SIZ + 1] = {0xC0, 0x80, 0xE0, 0xF0, 0xF8};
static const Rune utfmin[UTF_SIZ + 1] = {       0,    0,  0x80,  0x800,  0x10000};
static const Rune utfmax[UTF_SIZ + 1] = {0x10FFFF, 0x7F, 0x7FF, 0xFFFF, 0x10FFFF};

#include "patch/st_include.h"

#if REFLOW_PATCH
static LineView tlineview(int);
static const Glyph *tviewcell(LineView, int);
static int tviewlen(LineView);
static int tiswrapped(Line line);
static size_t tgetline(char *, const Glyph *);
static inline int regionselected(int, int, int, int);
static void tloaddefscreen(int, int);
static void tloadaltscreen(int, int);
static void selmove(int);
static inline void tclearglyph(Glyph *, int);
static void treflow(int, int);
static void rscrolldown(int);
static void tresizedef(int, int);
static void tresizealt(int, int);
static void tscrolldirt(int, int, int);
static void tscrollup(int, int, int, int);
static void tclearregion(int, int, int, int, int);
static void tdeletechar(int);
static int tlinelen(Line len);
static char * tgetglyphs(char *buf, const Glyph *gp, const Glyph *lgp);
static void selscroll(int, int, int);
#endif // REFLOW_PATCH
#if SYNC_PATCH
static int su = 0;
static int twrite_aborted = 0;

static void tsync_begin();
static void tsync_end();
#endif // SYNC_PATCH
#if KITTY_MULTI_CURSOR_PATCH
#include "patch/multicursor.h"
#endif // KITTY_MULTI_CURSOR_PATCH

ssize_t
xwrite(int fd, const char *s, size_t len)
{
	size_t aux = len;
	ssize_t r;

	while (len > 0) {
		r = write(fd, s, len);
		if (r < 0)
			return r;
		len -= r;
		s += r;
	}

	return aux;
}

void *
xmalloc(size_t len)
{
	void *p;

	if (!(p = malloc(len)))
		die("malloc: %s\n", strerror(errno));

	return p;
}

void *
xrealloc(void *p, size_t len)
{
	if ((p = realloc(p, len)) == NULL)
		die("realloc: %s\n", strerror(errno));

	return p;
}

char *
xstrdup(const char *s)
{
	char *p;
	if ((p = strdup(s)) == NULL)
		die("strdup: %s\n", strerror(errno));

	return p;
}

size_t
utf8decode(const char *c, Rune *u, size_t clen)
{
	size_t i, len;
	Rune udecoded;

	*u = UTF_INVALID;
	if (!clen)
		return 0;
	udecoded = utf8decodebyte(c[0], &len);
	if (!BETWEEN(len, 2, UTF_SIZ)) {
		*u = (len == 1) ? udecoded : UTF_INVALID;
		return 1;
	}
	clen = MIN(clen, len);
	for (i = 1; i < clen; ++i) {
		if ((c[i] & 0xC0) != 0x80)
			return i;
		udecoded = (udecoded << 6) | (c[i] & 0x3F);
	}
	if (i < len)
		return 0;
	*u = (!BETWEEN(udecoded, utfmin[len], utfmax[len]) || BETWEEN(udecoded, 0xD800, 0xDFFF))
	        ? UTF_INVALID : udecoded;

	return len;
}

Rune
utf8decodebyte(char c, size_t *i)
{
	for (*i = 0; *i < LEN(utfmask); ++(*i))
		if (((uchar)c & utfmask[*i]) == utfbyte[*i])
			return (uchar)c & ~utfmask[*i];

	return 0;
}

size_t
utf8encode(Rune u, char *c)
{
	size_t len, i;

	len = utf8validate(&u, 0);
	if (len > UTF_SIZ)
		return 0;

	for (i = len - 1; i != 0; --i) {
		c[i] = utf8encodebyte(u, 0);
		u >>= 6;
	}
	c[0] = utf8encodebyte(u, len);

	return len;
}

char
utf8encodebyte(Rune u, size_t i)
{
	return utfbyte[i] | (u & ~utfmask[i]);
}

size_t
utf8validate(Rune *u, size_t i)
{
	if (!BETWEEN(*u, utfmin[i], utfmax[i]) || BETWEEN(*u, 0xD800, 0xDFFF))
		*u = UTF_INVALID;
	for (i = 1; *u > utfmax[i]; ++i)
		;

	return i;
}

char
base64dec_getc(const char **src)
{
	while (**src && !isprint((unsigned char)**src))
		(*src)++;
	return **src ? *((*src)++) : '=';  /* emulate padding if string ends */
}

char *
base64dec(const char *src)
{
	size_t in_len = strlen(src);
	char *result, *dst;
	static const char base64_digits[256] = {
		[43] = 62, 0, 0, 0, 63, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61,
		0, 0, 0, -1, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
		13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 0, 0, 0, 0,
		0, 0, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39,
		40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51
	};

	if (in_len % 4)
		in_len += 4 - (in_len % 4);
	result = dst = xmalloc(in_len / 4 * 3 + 1);
	while (*src) {
		int a = base64_digits[(unsigned char) base64dec_getc(&src)];
		int b = base64_digits[(unsigned char) base64dec_getc(&src)];
		int c = base64_digits[(unsigned char) base64dec_getc(&src)];
		int d = base64_digits[(unsigned char) base64dec_getc(&src)];

		/* invalid input. 'a' can be -1, e.g. if src is "\n" (c-str) */
		if (a == -1 || b == -1)
			break;

		*dst++ = (a << 2) | ((b & 0x30) >> 4);
		if (c == -1)
			break;
		*dst++ = ((b & 0x0f) << 4) | ((c & 0x3c) >> 2);
		if (d == -1)
			break;
		*dst++ = ((c & 0x03) << 6) | d;
	}
	*dst = '\0';
	return result;
}

void
selinit(void)
{
	sel.mode = SEL_IDLE;
	sel.snap = 0;
	sel.ob.x = -1;
}

#if !REFLOW_PATCH
int
tlinelen(int y)
{
	int i = term.col;

	#if SCROLLBACK_PATCH
	if (TLINE(y)[i - 1].mode & ATTR_WRAP)
		return i;

	while (i > 0 && TLINE(y)[i - 1].u == ' ')
 		--i;
	#else
	if (term.line[y][i - 1].mode & ATTR_WRAP)
		return i;

	while (i > 0 && term.line[y][i - 1].u == ' ')
		--i;
	#endif // SCROLLBACK_PATCH

	return i;
}
#endif // REFLOW_PATCH

void
selstart(int col, int row, int snap)
{
	selclear();
	sel.mode = SEL_EMPTY;
	sel.type = SEL_REGULAR;
	sel.alt = IS_SET(MODE_ALTSCREEN);
	sel.snap = snap;
	sel.oe.x = sel.ob.x = col;
	sel.oe.y = sel.ob.y = row;
	selnormalize();

	if (sel.snap != 0)
		sel.mode = SEL_READY;
	tsetdirt(sel.nb.y, sel.ne.y);
}

void
selextend(int col, int row, int type, int done)
{
	int oldey, oldex, oldsby, oldsey, oldtype;

	if (sel.mode == SEL_IDLE)
		return;
	if (done && sel.mode == SEL_EMPTY) {
		selclear();
		return;
	}

	oldey = sel.oe.y;
	oldex = sel.oe.x;
	oldsby = sel.nb.y;
	oldsey = sel.ne.y;
	oldtype = sel.type;

	sel.oe.x = col;
	sel.oe.y = row;
	sel.type = type;
	selnormalize();

	if (oldey != sel.oe.y || oldex != sel.oe.x || oldtype != sel.type || sel.mode == SEL_EMPTY)
		tsetdirt(MIN(sel.nb.y, oldsby), MAX(sel.ne.y, oldsey));

	sel.mode = done ? SEL_IDLE : SEL_READY;
}

void
selnormalize(void)
{
	int i;

	if (sel.type == SEL_REGULAR && sel.ob.y != sel.oe.y) {
		sel.nb.x = sel.ob.y < sel.oe.y ? sel.ob.x : sel.oe.x;
		sel.ne.x = sel.ob.y < sel.oe.y ? sel.oe.x : sel.ob.x;
	} else {
		sel.nb.x = MIN(sel.ob.x, sel.oe.x);
		sel.ne.x = MAX(sel.ob.x, sel.oe.x);
	}
	sel.nb.y = MIN(sel.ob.y, sel.oe.y);
	sel.ne.y = MAX(sel.ob.y, sel.oe.y);

	selsnap(&sel.nb.x, &sel.nb.y, -1);
	selsnap(&sel.ne.x, &sel.ne.y, +1);

	/* expand selection over line breaks */
	if (sel.type == SEL_RECTANGULAR)
		return;

	#if REFLOW_PATCH
	i = tlinelen(TLINE(sel.nb.y));
	if (sel.nb.x > i)
		sel.nb.x = i;
	if (sel.ne.x >= tlinelen(TLINE(sel.ne.y)))
		sel.ne.x = term.col - 1;
	#else
	i = tlinelen(sel.nb.y);
	if (i < sel.nb.x)
		sel.nb.x = i;
	if (tlinelen(sel.ne.y) <= sel.ne.x)
		sel.ne.x = term.col - 1;
	#endif // REFLOW_PATCH
}

#if !REFLOW_PATCH
int
selected(int x, int y)
{
	if (sel.mode == SEL_EMPTY || sel.ob.x == -1 ||
			sel.alt != IS_SET(MODE_ALTSCREEN))
		return 0;

	if (sel.type == SEL_RECTANGULAR)
		return BETWEEN(y, sel.nb.y, sel.ne.y)
		    && BETWEEN(x, sel.nb.x, sel.ne.x);

	return BETWEEN(y, sel.nb.y, sel.ne.y)
	    && (y != sel.nb.y || x >= sel.nb.x)
	    && (y != sel.ne.y || x <= sel.ne.x);
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
void
selsnap(int *x, int *y, int direction)
{
	int newx, newy, xt, yt;
	int delim, prevdelim;
	const Glyph *gp, *prevgp;

	switch (sel.snap) {
	case SNAP_WORD:
		/*
		 * Snap around if the word wraps around at the end or
		 * beginning of a line.
		 */
		#if SCROLLBACK_PATCH
		prevgp = &TLINE(*y)[*x];
		#else
		prevgp = &term.line[*y][*x];
		#endif // SCROLLBACK_PATCH
		prevdelim = ISDELIM(prevgp->u);
		for (;;) {
			newx = *x + direction;
			newy = *y;
			if (!BETWEEN(newx, 0, term.col - 1)) {
				newy += direction;
				newx = (newx + term.col) % term.col;
				if (!BETWEEN(newy, 0, term.row - 1))
					break;

				if (direction > 0)
					yt = *y, xt = *x;
				else
					yt = newy, xt = newx;
				#if SCROLLBACK_PATCH
				if (!(TLINE(yt)[xt].mode & ATTR_WRAP))
				#else
				if (!(term.line[yt][xt].mode & ATTR_WRAP))
				#endif // SCROLLBACK_PATCH
					break;
			}

			if (newx >= tlinelen(newy))
				break;

			#if SCROLLBACK_PATCH
			gp = &TLINE(newy)[newx];
			#else
			gp = &term.line[newy][newx];
			#endif // SCROLLBACK_PATCH
			delim = ISDELIM(gp->u);
			if (!(gp->mode & ATTR_WDUMMY) && (delim != prevdelim
					|| (delim && gp->u != prevgp->u)))
				break;

			*x = newx;
			*y = newy;
			prevgp = gp;
			prevdelim = delim;
		}
		break;
	case SNAP_LINE:
		/*
		 * Snap around if the the previous line or the current one
		 * has set ATTR_WRAP at its end. Then the whole next or
		 * previous line will be selected.
		 */
		*x = (direction < 0) ? 0 : term.col - 1;
		if (direction < 0) {
			for (; *y > 0; *y += direction) {
				#if SCROLLBACK_PATCH
				if (!(TLINE(*y-1)[term.col-1].mode & ATTR_WRAP))
				#else
				if (!(term.line[*y-1][term.col-1].mode & ATTR_WRAP))
				#endif // SCROLLBACK_PATCH
				{
					break;
				}
			}
		} else if (direction > 0) {
			for (; *y < term.row-1; *y += direction) {
				#if SCROLLBACK_PATCH
				if (!(TLINE(*y)[term.col-1].mode & ATTR_WRAP))
				#else
				if (!(term.line[*y][term.col-1].mode & ATTR_WRAP))
				#endif // SCROLLBACK_PATCH
				{
					break;
				}
			}
		}
		break;
	}
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
char *
getsel(void)
{
	char *str, *ptr;
	int y, bufsize, lastx, linelen;
	const Glyph *gp, *last;

	if (sel.ob.x == -1)
		return NULL;

	bufsize = (term.col+1) * (sel.ne.y-sel.nb.y+1) * UTF_SIZ;
	ptr = str = xmalloc(bufsize);

	/* append every set & selected glyph to the selection */
	for (y = sel.nb.y; y <= sel.ne.y; y++)
	{
		if ((linelen = tlinelen(y)) == 0) {
			*ptr++ = '\n';
			continue;
		}

		if (sel.type == SEL_RECTANGULAR) {
			#if SCROLLBACK_PATCH
			gp = &TLINE(y)[sel.nb.x];
			#else
			gp = &term.line[y][sel.nb.x];
			#endif // SCROLLBACK_PATCH
			lastx = sel.ne.x;
		} else {
			#if SCROLLBACK_PATCH
			gp = &TLINE(y)[sel.nb.y == y ? sel.nb.x : 0];
			#else
			gp = &term.line[y][sel.nb.y == y ? sel.nb.x : 0];
			#endif // SCROLLBACK_PATCH
			lastx = (sel.ne.y == y) ? sel.ne.x : term.col-1;
		}
		const Glyph *first = gp;

		#if SCROLLBACK_PATCH
		last = &TLINE(y)[MIN(lastx, linelen-1)];
		#else
		last = &term.line[y][MIN(lastx, linelen-1)];
		#endif // SCROLLBACK_PATCH
		while (last >= gp && last->u == ' ')
			--last;

		for ( ; gp <= last; ++gp) {
			if (gp->mode & ATTR_WDUMMY)
				continue;

			#if KITTY_GRAPHICS_PATCH
			ptr += utf8encode((gp->mode & ATTR_KITTY_PLACEHOLDER) ? KGR_PLACEHOLDER_CHAR : gp->u, ptr);
			#else
			ptr += utf8encode(gp->u, ptr);
			#endif
		}

		/*
		 * Copy and pasting of line endings is inconsistent
		 * in the inconsistent terminal and GUI world.
		 * The best solution seems like to produce '\n' when
		 * something is copied from st and convert '\n' to
		 * '\r', when something to be pasted is received by
		 * st.
		 * FIXME: Fix the computer world.
		 */
		if ((y < sel.ne.y || lastx >= linelen)
		    && (last < first || !(last->mode & ATTR_WRAP) || sel.type == SEL_RECTANGULAR))
			*ptr++ = '\n';
	}
	*ptr = 0;
	return str;
}
#endif // REFLOW_PATCH

void
selclear(void)
{
	if (sel.ob.x == -1)
		return;
	selremove();
	tsetdirt(sel.nb.y, sel.ne.y);
}

void
selremove(void)
{
	sel.mode = SEL_IDLE;
	sel.ob.x = -1;
}

void
die(const char *errstr, ...)
{
	va_list ap;

	va_start(ap, errstr);
	vfprintf(stderr, errstr, ap);
	va_end(ap);
	exit(1);
}

void
execsh(char *cmd, char **args)
{
	char *sh, *prog, *arg;
	const struct passwd *pw;

	errno = 0;
	if ((pw = getpwuid(getuid())) == NULL) {
		if (errno)
			die("getpwuid: %s\n", strerror(errno));
		else
			die("who are you?\n");
	}

	if ((sh = getenv("SHELL")) == NULL)
		sh = (pw->pw_shell[0]) ? pw->pw_shell : cmd;

	if (args) {
		prog = args[0];
		arg = NULL;
	} else if (scroll) {
		prog = scroll;
		arg = utmp ? utmp : sh;
	} else if (utmp) {
		prog = utmp;
		arg = NULL;
	} else {
		prog = sh;
		arg = NULL;
	}
	DEFAULT(args, ((char *[]) {prog, arg, NULL}));

	unsetenv("COLUMNS");
	unsetenv("LINES");
	unsetenv("TERMCAP");
	setenv("LOGNAME", pw->pw_name, 1);
	setenv("USER", pw->pw_name, 1);
	setenv("SHELL", sh, 1);
	setenv("HOME", pw->pw_dir, 1);
	setenv("TERM", termname, 1);
	setenv("COLORTERM", "truecolor", 1);
	setenv("TERM_PROGRAM", "st-wayland", 1);
	setenv("TERM_PROGRAM_VERSION", VERSION, 1);

	signal(SIGCHLD, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGQUIT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGALRM, SIG_DFL);

	execvp(prog, args);
	_exit(1);
}

void
sigchld(int a)
{
	int stat, olderrno;
	pid_t p;

	olderrno = errno;

	while ((p = waitpid(-1, &stat, WNOHANG)) > 0 || (p < 0 && errno == EINTR)) {
		if (p == pid) {
			#if EXTERNALPIPEIN_PATCH && EXTERNALPIPE_PATCH
			close(csdfd);
			#endif // EXTERNALPIPEIN_PATCH

			if ((WIFEXITED(stat) && WEXITSTATUS(stat)) || WIFSIGNALED(stat))
				_exit(1);
			_exit(0);
		}
	}

	errno = olderrno;
}

void
stty(char **args)
{
	char cmd[_POSIX_ARG_MAX], **p, *q, *s;
	size_t n, siz;

	if ((n = strlen(stty_args)) > sizeof(cmd)-1)
		die("incorrect stty parameters\n");
	memcpy(cmd, stty_args, n);
	q = cmd + n;
	siz = sizeof(cmd) - n;
	for (p = args; p && (s = *p); ++p) {
		if ((n = strlen(s)) > siz-1)
			die("stty parameter length too long\n");
		*q++ = ' ';
		memcpy(q, s, n);
		q += n;
		siz -= n + 1;
	}
	*q = '\0';
	if (system(cmd) != 0)
		perror("Couldn't call stty");
}

int
ttynew(const char *line, char *cmd, const char *out, char **args)
{
	int m, s;
	struct sigaction sa;

	if (out) {
		term.mode |= MODE_PRINT;
		iofd = (!strcmp(out, "-")) ?
			  1 : open(out, O_WRONLY | O_CREAT, 0666);
		if (iofd < 0) {
			fprintf(stderr, "Error opening %s:%s\n",
				out, strerror(errno));
		}
	}

	if (line) {
		if ((cmdfd = open(line, O_RDWR)) < 0)
			die("open line '%s' failed: %s\n",
			    line, strerror(errno));
		dup2(cmdfd, 0);
		stty(args);
		return cmdfd;
	}

	/* seems to work fine on linux, openbsd and freebsd */
	if (openpty(&m, &s, NULL, NULL, NULL) < 0)
		die("openpty failed: %s\n", strerror(errno));

	switch (pid = fork()) {
	case -1:
		die("fork failed: %s\n", strerror(errno));
		break;
	case 0:
		close(iofd);
		close(m);
		setsid(); /* create a new process group */
		dup2(s, 0);
		dup2(s, 1);
		dup2(s, 2);
		if (ioctl(s, TIOCSCTTY, NULL) < 0)
			die("ioctl TIOCSCTTY failed: %s\n", strerror(errno));
		if (s > 2)
				close(s);
#ifdef __OpenBSD__
		if (pledge("stdio getpw proc exec", NULL) == -1)
			die("pledge\n");
#endif
		execsh(cmd, args);
		break;
	default:
#ifdef __OpenBSD__
		#if RIGHTCLICKTOPLUMB_PATCH || OPENCOPIED_PATCH
		if (pledge("stdio rpath tty proc ps exec", NULL) == -1)
		#elif EXTERNALPIPE_PATCH
		if (pledge("stdio rpath tty proc exec", NULL) == -1)
		#else
		if (pledge("stdio rpath tty proc", NULL) == -1)
		#endif // RIGHTCLICKTOPLUMB_PATCH
			die("pledge\n");
#endif
		#if EXTERNALPIPEIN_PATCH && EXTERNALPIPE_PATCH
		csdfd = s;
		cmdfd = m;
		fcntl(csdfd, F_SETFD, FD_CLOEXEC);
		#else
		close(s);
		cmdfd = m;
		#endif // EXTERNALPIPEIN_PATCH
		fcntl(cmdfd, F_SETFD, FD_CLOEXEC);
		memset(&sa, 0, sizeof(sa));
		sigemptyset(&sa.sa_mask);
		sa.sa_handler = sigchld;
		sigaction(SIGCHLD, &sa, NULL);
		break;
	}
	return cmdfd;
}

static struct {
	char *buf;
	size_t len, cap;
} ttyq;
static int in_ttyread, in_ttyflush;

size_t
ttyread(void)
{
	static char buf[65536];
	static int buflen = 0;
	int ret, written;

	/* append read bytes to unprocessed bytes */
	#if SYNC_PATCH
	ret = twrite_aborted ? 1 : read(cmdfd, buf+buflen, LEN(buf)-buflen);
	#else
	ret = read(cmdfd, buf+buflen, LEN(buf)-buflen);
	#endif // SYNC_PATCH

	switch (ret) {
	case 0:
		exit(0);
	case -1:
		die("couldn't read from shell: %s\n", strerror(errno));
	default:
		#if SYNC_PATCH
		buflen += twrite_aborted ? 0 : ret;
		#else
		buflen += ret;
		#endif // SYNC_PATCH
		in_ttyread = 1;
		written = twrite(buf, buflen, 0);
		buflen -= written;
		/* keep any incomplete UTF-8 byte sequence for the next call */
		if (buflen > 0)
			memmove(buf, buf + written, buflen);
		in_ttyread = 0;
		if (!in_ttyflush && ttyq.len > 0) {
			in_ttyflush = 1;
			while (ttyq.len > 0) {
				char *tmp = ttyq.buf;
				size_t tlen = ttyq.len;
				ttyq.buf = NULL;
				ttyq.len = ttyq.cap = 0;
				ttywriteraw(tmp, tlen);
				free(tmp);
			}
			in_ttyflush = 0;
		}
		return ret;
	}
}

void
ttyreply(const char *s, size_t n)
{
	ttywriteraw(s, n);
}

void
ttywrite(const char *s, size_t n, int may_echo)
{
	const char *next;
	#if REFLOW_PATCH || SCROLLBACK_PATCH
	kscrolldown(&((Arg){ .i = term.scr }));
	#endif // SCROLLBACK_PATCH

	if (may_echo && IS_SET(MODE_ECHO))
		twrite(s, n, 1);

	if (!IS_SET(MODE_CRLF)) {
		ttywriteraw(s, n);
		return;
	}

	/* This is similar to how the kernel handles ONLCR for ttys */
	while (n > 0) {
		if (*s == '\r') {
			next = s + 1;
			ttywriteraw("\r\n", 2);
		} else {
			next = memchr(s, '\r', n);
			DEFAULT(next, s + n);
			ttywriteraw(s, next - s);
		}
		n -= next - s;
		s = next;
	}
}

void
ttywriteraw(const char *s, size_t n)
{
	fd_set wfd, rfd;
	ssize_t r;
	size_t lim = 256;

	if (in_ttyread) {
		if (n > 0 && n <= 1024 * 1024 && ttyq.len <= 1024 * 1024 - n) {
			if (ttyq.len + n > ttyq.cap) {
				size_t ncap = ttyq.cap ? ttyq.cap * 2 : 1024;
				while (ncap < ttyq.len + n)
					ncap *= 2;
				ttyq.buf = xrealloc(ttyq.buf, ncap);
				ttyq.cap = ncap;
			}
			memcpy(ttyq.buf + ttyq.len, s, n);
			ttyq.len += n;
		}
		return;
	}

	/*
	 * Remember that we are using a pty, which might be a modem line.
	 * Writing too much will clog the line. That's why we are doing this
	 * dance.
	 * FIXME: Migrate the world to Plan 9.
	 */
	while (n > 0) {
		FD_ZERO(&wfd);
		FD_ZERO(&rfd);
		FD_SET(cmdfd, &wfd);
		FD_SET(cmdfd, &rfd);

		/* Check if we can write. */
		if (pselect(cmdfd+1, &rfd, &wfd, NULL, NULL, NULL) < 0) {
			if (errno == EINTR)
				continue;
			die("select failed: %s\n", strerror(errno));
		}
		if (FD_ISSET(cmdfd, &wfd)) {
			/*
			 * Only write the bytes written by ttywrite() or the
			 * default of 256. This seems to be a reasonable value
			 * for a serial line. Bigger values might clog the I/O.
			 */
			if ((r = write(cmdfd, s, (n < lim)? n : lim)) < 0)
				goto write_error;
			if (r < n) {
				/*
				 * We weren't able to write out everything.
				 * This means the buffer is getting full
				 * again. Empty it.
				 */
				if (n < lim)
					lim = ttyread();
				n -= r;
				s += r;
			} else {
				/* All bytes have been written. */
				break;
			}
		}
		if (FD_ISSET(cmdfd, &rfd))
			lim = ttyread();
	}
	return;

write_error:
	die("write error on tty: %s\n", strerror(errno));
}

void
ttyresize(int tw, int th)
{
	struct winsize w;

	w.ws_row = term.row;
	w.ws_col = term.col;
	w.ws_xpixel = tw;
	w.ws_ypixel = th;
	if (ioctl(cmdfd, TIOCSWINSZ, &w) < 0)
		fprintf(stderr, "Couldn't set window size: %s\n", strerror(errno));
}

void
ttyhangup(void)
{
	/* Send SIGHUP to shell */
	kill(pid, SIGHUP);
}

int
tattrset(int attr)
{
	int i, j;

	for (i = 0; i < term.row; i++) {
		#if SCROLLBACK_PATCH || REFLOW_PATCH
		const Glyph *line = TLINE(i);
		#else
		const Glyph *line = term.line[i];
		#endif
		for (j = 0; j < term.col; j++) {
			if (line[j].mode & attr)
				return 1;
		}
	}

	return 0;
}

int
tisaltscr(void)
{
	return IS_SET(MODE_ALTSCREEN);
}

void
tsetdirt(int top, int bot)
{
	int i;

	if (term.row <= 0)
		return;

	LIMIT(top, 0, term.row-1);
	LIMIT(bot, 0, term.row-1);

	for (i = top; i <= bot; i++)
		term.dirty[i] = 1;
}

/* A direct dirty=1 from an overlay or an untracked mutation must win over
 * narrower hints. Existing patch paths can therefore remain conservative. */
void
tsetdirtcols(int row, int left, int right)
{
	if (!BETWEEN(row, 0, term.row - 1) || left >= right)
		return;
	/* Fully dirty rows cannot gain a narrower hint. This is the common
	 * case while parsing continuous output before the next frame. */
	if (term.dirty[row] == DIRTY_FULL)
		return;
	if (!term.dirtycols) { /* standalone renderer users may supply only dirty */
		term.dirty[row] = DIRTY_FULL;
		return;
	}
	left = MAX(0, left);
	right = MIN(term.col, right);
	if (left >= right)
		return;
	if (term.dirty[row] == DIRTY_PARTIAL) {
		left = MIN(term.dirtycols[row].left, left);
		right = MAX(term.dirtycols[row].right, right);
	}
	/* A complete interval is equivalent to full invalidation. Subsequent
	 * writes can skip both range merging and the dirtycols memory access. */
	if (left == 0 && right == term.col) {
		term.dirty[row] = DIRTY_FULL;
	} else {
		term.dirtycols[row] = (DirtyRange){left, right};
		term.dirty[row] = DIRTY_PARTIAL;
	}
}

static inline void
tdirtcols(int row, int left, int right)
{
	#if REFLOW_PATCH
	row += term.scr;
	#endif
	if (BETWEEN(row, 0, term.row - 1) && term.dirty[row] != DIRTY_FULL)
		tsetdirtcols(row, left, right);
}

void
tsetdirtattr(int attr)
{
	int i, j;
	Line line;

	for (i = 0; i < term.row; i++) {
		#if REFLOW_PATCH
		line = TLINE(i); /* term.dirty is indexed by rows of the view */
		#else
		line = term.line[i];
		#endif // REFLOW_PATCH
		for (j = 0; j < term.col; j++) {
			if (line[j].mode & attr) {
				#if REFLOW_PATCH
				term.dirty[i] = 1;
				#else
				tsetdirt(i, i);
				#endif // REFLOW_PATCH
				break;
			}
		}
	}
}

void
tfulldirt(void)
{
	#if SYNC_PATCH
	tsync_end();
	#endif // SYNC_PATCH
	#if REFLOW_PATCH
	for (int i = 0; i < term.row; i++)
		term.dirty[i] = 1;
	term.nscrolls = 0; /* nothing painted is kept */
	#else
	tsetdirt(0, term.row-1);
	#endif // REFLOW_PATCH
}

void
tcursor(int mode)
{
	static TCursor c[2];
	int alt = IS_SET(MODE_ALTSCREEN);

	if (mode == CURSOR_SAVE) {
		c[alt] = term.c;
	} else if (mode == CURSOR_LOAD) {
		term.c = c[alt];
		tmoveto(c[alt].x, c[alt].y);
	}
}

void
tresetcursor(void)
{
	term.c = (TCursor){ { .mode = ATTR_NULL, .fg = defaultfg, .bg = defaultbg },
	                    .x = 0, .y = 0, .state = CURSOR_DEFAULT };
}

#if KITTY_KEYBOARD_PATCH
int
tkittykbdflags(void)
{
	return kittykbd[IS_SET(MODE_ALTSCREEN) != 0].flags;
}

/* CSI > flags u (push), CSI < count u (pop), CSI = flags ; mode u (set) */
static int
tkittykbdctl(void)
{
	char *end, op = csiescseq.buf[0];
	long a, b = 1;
	int i;
	struct KittyKbd *k = &kittykbd[IS_SET(MODE_ALTSCREEN) != 0];

	if (!strchr("<=>", op) || csiescseq.buf[csiescseq.len-1] != 'u')
		return 0;
	a = strtol(csiescseq.buf + 1, &end, 10);
	if (*end == ';')
		b = strtol(end + 1, &end, 10);
	if (*end != 'u')
		return 0;
	if (op == '>') {
		if (k->depth == KITTYKBD_STACK)
			memmove(k->stack, k->stack + 1, --k->depth);
		k->stack[k->depth++] = k->flags;
		k->flags = a & KITTYKBD_FLAGS;
	} else if (op == '<') {
		for (i = MAX(a, 1); i > 0 && k->depth > 0; i--)
			k->flags = k->stack[--k->depth];
		if (i > 0)
			k->flags = 0;
	} else if (b == 2) {
		k->flags |= a & KITTYKBD_FLAGS;
	} else if (b == 3) {
		k->flags &= ~a;
	} else {
		k->flags = a & KITTYKBD_FLAGS;
	}
	return 1;
}
#endif // KITTY_KEYBOARD_PATCH

static const char *const pointer_css_names[POINTER_CSS_COUNT] = {
	"alias", "cell", "copy", "crosshair", "default", "e-resize",
	"ew-resize", "grab", "grabbing", "help", "move", "n-resize",
	"ne-resize", "nesw-resize", "no-drop", "not-allowed", "ns-resize",
	"nw-resize", "nwse-resize", "pointer", "progress", "s-resize",
	"se-resize", "sw-resize", "text", "vertical-text", "w-resize",
	"wait", "zoom-in", "zoom-out"
};

const char *
tpointercssname(int idx)
{
	return idx >= 0 && idx < POINTER_CSS_COUNT ? pointer_css_names[idx] : NULL;
}

int
tpointercssfromname(const char *name, int aliases)
{
	int i;

	if (!name || !*name)
		return -1;
	for (i = 0; i < POINTER_CSS_COUNT; i++)
		if (!strcmp(name, pointer_css_names[i]))
			return i;
	if (!aliases)
		return -1;
	if (!strcmp(name, "left_ptr") || !strcmp(name, "arrow"))
		return POINTER_CSS_DEFAULT;
	if (!strcmp(name, "xterm") || !strcmp(name, "ibeam") || !strcmp(name, "beam"))
		return POINTER_CSS_TEXT;
	if (!strcmp(name, "pointing_hand") || !strcmp(name, "hand2") || !strcmp(name, "hand"))
		return POINTER_CSS_POINTER;
	if (!strcmp(name, "question_arrow") || !strcmp(name, "whats_this"))
		return POINTER_CSS_HELP;
	if (!strcmp(name, "clock") || !strcmp(name, "watch"))
		return POINTER_CSS_WAIT;
	if (!strcmp(name, "half-busy") || !strcmp(name, "left_ptr_watch"))
		return POINTER_CSS_PROGRESS;
	if (!strcmp(name, "tcross"))
		return POINTER_CSS_CROSSHAIR;
	if (!strcmp(name, "plus") || !strcmp(name, "cross"))
		return POINTER_CSS_CELL;
	if (!strcmp(name, "fleur") || !strcmp(name, "pointer-move"))
		return POINTER_CSS_MOVE;
	if (!strcmp(name, "right_side"))
		return POINTER_CSS_E_RESIZE;
	if (!strcmp(name, "top_right_corner"))
		return POINTER_CSS_NE_RESIZE;
	if (!strcmp(name, "top_left_corner"))
		return POINTER_CSS_NW_RESIZE;
	if (!strcmp(name, "top_side"))
		return POINTER_CSS_N_RESIZE;
	if (!strcmp(name, "bottom_right_corner"))
		return POINTER_CSS_SE_RESIZE;
	if (!strcmp(name, "bottom_left_corner"))
		return POINTER_CSS_SW_RESIZE;
	if (!strcmp(name, "bottom_side"))
		return POINTER_CSS_S_RESIZE;
	if (!strcmp(name, "left_side"))
		return POINTER_CSS_W_RESIZE;
	if (!strcmp(name, "sb_h_double_arrow") || !strcmp(name, "split_h"))
		return POINTER_CSS_EW_RESIZE;
	if (!strcmp(name, "sb_v_double_arrow") || !strcmp(name, "split_v"))
		return POINTER_CSS_NS_RESIZE;
	if (!strcmp(name, "size_bdiag") || !strcmp(name, "size-bdiag"))
		return POINTER_CSS_NESW_RESIZE;
	if (!strcmp(name, "size_fdiag") || !strcmp(name, "size-fdiag"))
		return POINTER_CSS_NWSE_RESIZE;
	if (!strcmp(name, "zoom_in"))
		return POINTER_CSS_ZOOM_IN;
	if (!strcmp(name, "zoom_out"))
		return POINTER_CSS_ZOOM_OUT;
	if (!strcmp(name, "dnd-link"))
		return POINTER_CSS_ALIAS;
	if (!strcmp(name, "dnd-copy"))
		return POINTER_CSS_COPY;
	if (!strcmp(name, "forbidden") || !strcmp(name, "crossed_circle"))
		return POINTER_CSS_NOT_ALLOWED;
	if (!strcmp(name, "dnd-no-drop"))
		return POINTER_CSS_NO_DROP;
	if (!strcmp(name, "openhand") || !strcmp(name, "hand1"))
		return POINTER_CSS_GRAB;
	if (!strcmp(name, "closedhand") || !strcmp(name, "dnd-none"))
		return POINTER_CSS_GRABBING;
	return -1;
}

int
tpointerappshape(void)
{
	int screen = IS_SET(MODE_ALTSCREEN) ? 1 : 0;

	if (pointerstacks[screen].count)
		return pointerstacks[screen].stack[pointerstacks[screen].count - 1];
	return -1;
}

void
tpointerresetstacks(void)
{
	memset(pointerstacks, 0, sizeof(pointerstacks));
}

static int
pointerchangeshape(int screen, char op, const char *name)
{
	int s, unknown = 0;

	if (!*name)
		s = -1;
	else if ((s = tpointercssfromname(name, 1)) < 0)
		unknown = 1;
	if (unknown)
		return 0;
	if (op == '=') {
		if (!pointerstacks[screen].count)
			pointerstacks[screen].count = 1;
		pointerstacks[screen].stack[pointerstacks[screen].count - 1] = s;
	} else if (op == '>') {
		if (pointerstacks[screen].count >= POINTER_STACK_SIZE) {
			memmove(pointerstacks[screen].stack,
			        pointerstacks[screen].stack + 1,
			        (POINTER_STACK_SIZE - 1) * sizeof(int));
			pointerstacks[screen].count--;
		}
		pointerstacks[screen].stack[pointerstacks[screen].count++] = s;
	}
	return 1;
}

static void
pointerosc(const char *value)
{
	char op = '=';
	const char *p = value;
	char *ans = NULL;
	size_t n = 0, cap = 0;
	int screen = IS_SET(MODE_ALTSCREEN) ? 1 : 0;
	int changed = 0;

	if (*p && strchr("><=?", *p))
		op = *p++;
	if (op == '?' ) {
		const char *q = p;
		while (1) {
			const char *e = strchr(q, ',');
			size_t len = e ? (size_t)(e - q) : strlen(q);
			char item[128];
			const char *out = "0";
			if (len < sizeof item) {
				memcpy(item, q, len);
				item[len] = '\0';
				if (tpointercssfromname(item, 0) >= 0) {
					out = "1";
				} else if (!strcmp(item, "__default__")) {
					out = tpointercssname(xpointerfallback(0));
				} else if (!strcmp(item, "__grabbed__")) {
					out = tpointercssname(xpointerfallback(1));
				} else if (!strcmp(item, "__current__")) {
					out = tpointercssname(tpointerappshape());
				}
			}
			if (!out)
				out = "0";
			size_t olen = strlen(out);
			if (n + olen + 2 > cap) {
				cap = cap ? cap : 64;
				while (cap < n + olen + 2)
					cap *= 2;
				ans = xrealloc(ans, cap);
			}
			if (n)
				ans[n++] = ',';
			memcpy(ans + n, out, olen);
			n += olen;
			if (!e)
				break;
			q = e + 1;
		}
		ans[n] = '\0';
		ttyreply("\033]22;", 5);
		ttyreply(ans, n);
		ttyreply("\033\\", 2);
		free(ans);
		return;
	}
	if (op == '<') {
		if (pointerstacks[screen].count)
			pointerstacks[screen].count--;
		changed = 1;
	} else {
		const char *q = p;
		while (1) {
			const char *e = strchr(q, ',');
			size_t len = e ? (size_t)(e - q) : strlen(q);
			char item[128];
			if (len < sizeof item) {
				memcpy(item, q, len);
				item[len] = '\0';
				if (op == '=' || *item) {
					if (pointerchangeshape(screen, op, item))
						changed = 1;
				}
			}
			if (!e)
				break;
			q = e + 1;
		}
	}
	if (changed)
		xpointerrefresh();
}

void
treset(void)
{
	uint i;
	#if REFLOW_PATCH
	int x, y;
	#endif // REFLOW_PATCH

	tresetcursor();
	tpointerresetstacks();
	#if KITTY_KEYBOARD_PATCH
	memset(kittykbd, 0, sizeof(kittykbd));
	#endif // KITTY_KEYBOARD_PATCH
	#if KITTY_MULTI_CURSOR_PATCH
	tmc_reset();
	#endif // KITTY_MULTI_CURSOR_PATCH

	memset(term.tabs, 0, term.col * sizeof(*term.tabs));
	for (i = tabspaces; i < term.col; i += tabspaces)
		term.tabs[i] = 1;
	term.top = 0;
	term.bot = term.row - 1;
	term.mode = MODE_WRAP|MODE_UTF8;
	memset(term.trantbl, CS_USA, sizeof(term.trantbl));
	term.charset = 0;
	#if REFLOW_PATCH
	tfreehist();
	term.histf = 0;
	term.histi = 0;
	term.scr = 0;
	selremove();
	#endif // REFLOW_PATCH

	for (i = 0; i < 2; i++) {
		#if REFLOW_PATCH
		tcursor(CURSOR_SAVE); /* reset saved cursor */
		for (y = 0; y < term.row; y++)
			for (x = 0; x < term.col; x++)
				tclearglyph(&term.line[y][x], 0);
		#else
		tmoveto(0, 0);
		tcursor(CURSOR_SAVE);
		#if COLUMNS_PATCH
		tclearregion(0, 0, term.maxcol-1, term.row-1);
		#else
		tclearregion(0, 0, term.col-1, term.row-1);
		#endif // COLUMNS_PATCH
		#endif // REFLOW_PATCH
		#if KITTY_GRAPHICS_PATCH
		kgr_clear(term.kgr);
		#endif // KITTY_GRAPHICS_PATCH
		tswapscreen();
	}
	#if REFLOW_PATCH
	tfulldirt();
	#endif // REFLOW_PATCH
	xpointerreset();
}

#if !REFLOW_PATCH
void
tnew(int col, int row)
{
	term = (Term){ .c = { .attr = { .fg = defaultfg, .bg = defaultbg } } };
	#if KITTY_GRAPHICS_PATCH
	term.kgr = kgr_create();
	term.kgr_alt = kgr_create();
	#endif // KITTY_GRAPHICS_PATCH
	tresize(col, row);
	treset();
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
void
tswapscreen(void)
{
	Line *tmp = term.line;
	#if KITTY_GRAPHICS_PATCH
	KittyGraphics *kg = term.kgr;
	#endif // KITTY_GRAPHICS_PATCH

	term.line = term.alt;
	term.alt = tmp;
	#if KITTY_GRAPHICS_PATCH
	term.kgr = term.kgr_alt;
	term.kgr_alt = kg;
	#endif // KITTY_GRAPHICS_PATCH
	term.mode ^= MODE_ALTSCREEN;
	tfulldirt();
	xpointerrefresh();
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
void
tscrolldown(int orig, int n)
{
	#if OPENURLONCLICK_PATCH
	restoremousecursor();
	#endif //OPENURLONCLICK_PATCH

	int i;
	Line temp;

	LIMIT(n, 0, term.bot-orig+1);

	tsetdirt(orig, term.bot-n);
	#if COLUMNS_PATCH
	tclearregion(0, term.bot-n+1, term.maxcol-1, term.bot);
	#else
	tclearregion(0, term.bot-n+1, term.col-1, term.bot);
	#endif // COLUMNS_PATCH

	for (i = term.bot; i >= orig+n; i--) {
		temp = term.line[i];
		term.line[i] = term.line[i-n];
		term.line[i-n] = temp;
	}

	#if KITTY_GRAPHICS_PATCH
	#if SCROLLBACK_PATCH
	kgr_scroll_region(orig, term.bot, -n, 0, IS_SET(MODE_ALTSCREEN) ? 0 : term.scr, 1);
	#else
	kgr_scroll_region(orig, term.bot, -n, 0, 0, 1);
	#endif // SCROLLBACK_PATCH
	#endif // KITTY_GRAPHICS_PATCH

	#if SCROLLBACK_PATCH
	if (term.scr == 0)
		selscroll(orig, n);
	#else
	selscroll(orig, n);
	#endif // SCROLLBACK_PATCH
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
void
#if SCROLLBACK_PATCH
tscrollup(int orig, int n, int copyhist)
#else
tscrollup(int orig, int n)
#endif // SCROLLBACK_PATCH
{
	#if OPENURLONCLICK_PATCH
	restoremousecursor();
	#endif //OPENURLONCLICK_PATCH

	int i;
	Line temp;
	#if KITTY_GRAPHICS_PATCH
	#if SCROLLBACK_PATCH
	int kgr_scr = IS_SET(MODE_ALTSCREEN) ? 0 : term.scr;
	#else
	int kgr_scr = 0;
	#endif // SCROLLBACK_PATCH
	#endif // KITTY_GRAPHICS_PATCH

	LIMIT(n, 0, term.bot-orig+1);

	#if SCROLLBACK_PATCH
	if (copyhist && !IS_SET(MODE_ALTSCREEN)) {
		for (i = 0; i < n; i++) {
			term.histi = (term.histi + 1) % HISTSIZE;
			temp = term.hist[term.histi];
			term.hist[term.histi] = term.line[orig+i];
			term.line[orig+i] = temp;
		}
		term.histn = MIN(term.histn + n, HISTSIZE);

		if (term.scr > 0 && term.scr < HISTSIZE)
			term.scr = MIN(term.scr + n, HISTSIZE-1);
	}
	#endif // SCROLLBACK_PATCH

	#if COLUMNS_PATCH
	tclearregion(0, orig, term.maxcol-1, orig+n-1);
	#else
	tclearregion(0, orig, term.col-1, orig+n-1);
	#endif // COLUMNS_PATCH
	tsetdirt(orig+n, term.bot);

	for (i = orig; i <= term.bot-n; i++) {
		temp = term.line[i];
		term.line[i] = term.line[i+n];
		term.line[i+n] = temp;
	}

	#if KITTY_GRAPHICS_PATCH
	#if SCROLLBACK_PATCH
	kgr_scroll_region(orig, term.bot, n, copyhist && orig == 0, kgr_scr, 1);
	#else
	kgr_scroll_region(orig, term.bot, n, 0, kgr_scr, 1);
	#endif // SCROLLBACK_PATCH
	#endif // KITTY_GRAPHICS_PATCH

	#if SCROLLBACK_PATCH
	if (term.scr == 0)
		selscroll(orig, -n);
	#else
	selscroll(orig, -n);
	#endif // SCROLLBACK_PATCH
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
void
selscroll(int orig, int n)
{
	if (sel.ob.x == -1 || sel.alt != IS_SET(MODE_ALTSCREEN))
		return;

	if (BETWEEN(sel.nb.y, orig, term.bot) != BETWEEN(sel.ne.y, orig, term.bot)) {
		selclear();
	} else if (BETWEEN(sel.nb.y, orig, term.bot)) {
		sel.ob.y += n;
		sel.oe.y += n;
		if (sel.ob.y < term.top || sel.ob.y > term.bot ||
		    sel.oe.y < term.top || sel.oe.y > term.bot) {
			selclear();
		} else {
			selnormalize();
		}
	}
}
#endif // REFLOW_PATCH

void
tnewline(int first_col)
{
	int y = term.c.y;

	if (y == term.bot) {
		#if REFLOW_PATCH
		tscrollup(term.top, term.bot, 1, SCROLL_SAVEHIST);
		#elif SCROLLBACK_PATCH
		tscrollup(term.top, 1, 1);
		#else
		tscrollup(term.top, 1);
		#endif // SCROLLBACK_PATCH
	} else {
		y++;
	}
	tmoveto(first_col ? 0 : term.c.x, y);
}

/* Most CSI parameters are small unsigned decimal values. Keep strtol's exact
 * handling of signed, whitespace-prefixed and large inputs on the slow path. */
static long
csiarg(char *p, char **end)
{
	char *start = p;
	unsigned int value = 0;
	int digits = 0;

	if (!BETWEEN((unsigned char)*p, '0', '9'))
		return strtol(p, end, 10);
	do {
		value = value * 10 + (*p++ - '0');
		digits++;
	} while (digits < 9 && BETWEEN((unsigned char)*p, '0', '9'));
	if (BETWEEN((unsigned char)*p, '0', '9'))
		return strtol(start, end, 10);
	*end = p;
	return value;
}

static void
readcolonargs(char **p, int cursor, int params[][CAR_PER_ARG], int *nparams)
{
	int i, count = 0;
	char *np;
	long int v;

	if (**p != ':') {
		nparams[cursor] = 0;
		return;
	}

	for (i = 0; i < CAR_PER_ARG; i++)
		params[cursor][i] = -1;

	while (**p == ':') {
		(*p)++;
		np = NULL;
		v = csiarg(*p, &np);
		if (np == *p)
			v = -1;
		else if (v < 0 || v == LONG_MAX || v > INT_MAX)
			v = -2;
		if (count < CAR_PER_ARG)
			params[cursor][count] = (int)v;
		count++;
		*p = np;
	}
	nparams[cursor] = count;
}

void
csiparse(void)
{
	char *p = csiescseq.buf, *np;
	long int v;

	csiescseq.narg = 0;
	if (*p == '?') {
		csiescseq.priv = 1;
		p++;
	}

	csiescseq.buf[csiescseq.len] = '\0';
	while (p < csiescseq.buf+csiescseq.len) {
		np = NULL;
		v = csiarg(p, &np);
		if (np == p)
			v = 0;
		if (v > INT_MAX || v < INT_MIN)
			v = -1;
		csiescseq.arg[csiescseq.narg++] = v;
		p = np;
		readcolonargs(&p, csiescseq.narg-1, csiescseq.carg, csiescseq.ncarg);
		if (*p != ';' || csiescseq.narg == ESC_ARG_SIZ)
			break;
		p++;
	}
	if (csiescseq.narg == ESC_ARG_SIZ && *p == ';') {
		while (p < csiescseq.buf + csiescseq.len &&
		       BETWEEN((unsigned char)*p, 0x30, 0x3f))
			p++;
	}
	csiescseq.mode[0] = *p++;
	csiescseq.mode[1] = (p < csiescseq.buf+csiescseq.len) ? *p : '\0';
}

/* for absolute user moves, when decom is set */
void
tmoveato(int x, int y)
{
	tmoveto(x, y + ((term.c.state & CURSOR_ORIGIN) ? term.top: 0));
}

void
tmoveto(int x, int y)
{
	int miny, maxy;

	if (term.c.state & CURSOR_ORIGIN) {
		miny = term.top;
		maxy = term.bot;
	} else {
		miny = 0;
		maxy = term.row - 1;
	}
	term.c.state &= ~CURSOR_WRAPNEXT;
	term.c.x = LIMIT(x, 0, term.col-1);
	term.c.y = LIMIT(y, miny, maxy);
}

void
tsetchar(Rune u, const Glyph *attr, int x, int y)
{
	int left = x, right = x + 1;
	static const char *vt100_0[62] = { /* 0x41 - 0x7e */
		"↑", "↓", "→", "←", "█", "▚", "☃", /* A - G */
		0, 0, 0, 0, 0, 0, 0, 0, /* H - O */
		0, 0, 0, 0, 0, 0, 0, 0, /* P - W */
		0, 0, 0, 0, 0, 0, 0, " ", /* X - _ */
		"◆", "▒", "␉", "␌", "␍", "␊", "°", "±", /* ` - g */
		"␤", "␋", "┘", "┐", "┌", "└", "┼", "⎺", /* h - o */
		"⎻", "─", "⎼", "⎽", "├", "┤", "┴", "┬", /* p - w */
		"│", "≤", "≥", "π", "≠", "£", "·", /* x - ~ */
	};

	/*
	 * The table is proudly stolen from rxvt.
	 */
	if (term.trantbl[term.charset] == CS_GRAPHIC0 &&
	   BETWEEN(u, 0x41, 0x7e) && vt100_0[u - 0x41])
		utf8decode(vt100_0[u - 0x41], &u, UTF_SIZ);

	if (term.line[y][x].mode & ATTR_WIDE) {
		if (x+1 < term.col) {
			right++;
			term.line[y][x+1].u = ' ';
			term.line[y][x+1].mode &= ~ATTR_WDUMMY;
		}
	} else if (term.line[y][x].mode & ATTR_WDUMMY) {
		if (x > 0) {
			left--;
			term.line[y][x-1].u = ' ';
			term.line[y][x-1].mode &= ~ATTR_WIDE;
		}
	}

	tdirtcols(y, left, right);
	term.line[y][x] = *attr;
	term.line[y][x].u = u;
	#if REFLOW_PATCH
	term.line[y][x].mode |= ATTR_SET;
	#endif // REFLOW_PATCH

	#if BOXDRAW_PATCH
	if (isboxdraw(u))
		term.line[y][x].mode |= ATTR_BOXDRAW;
	#endif // BOXDRAW_PATCH
}

#if !REFLOW_PATCH
void
tclearregion(int x1, int y1, int x2, int y2)
{
	int x, y, temp;
	Glyph *gp;

	if (x1 > x2)
		temp = x1, x1 = x2, x2 = temp;
	if (y1 > y2)
		temp = y1, y1 = y2, y2 = temp;

	#if COLUMNS_PATCH
	LIMIT(x1, 0, term.maxcol-1);
	LIMIT(x2, 0, term.maxcol-1);
	#else
	LIMIT(x1, 0, term.col-1);
	LIMIT(x2, 0, term.col-1);
	#endif // COLUMNS_PATCH
	LIMIT(y1, 0, term.row-1);
	LIMIT(y2, 0, term.row-1);

	for (y = y1; y <= y2; y++) {
		tdirtcols(y, x1, x2 + 1);
		for (x = x1; x <= x2; x++) {
			gp = &term.line[y][x];
			if (selected(x, y))
				selclear();
			gp->fg = term.c.attr.fg;
			gp->bg = term.c.attr.bg;
			gp->mode = 0;
			gp->u = ' ';
		}
	}
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
void
tdeletechar(int n)
{
	int dst, src, size;
	Glyph *line;

	LIMIT(n, 0, term.col - term.c.x);

	dst = term.c.x;
	src = term.c.x + n;
	size = term.col - src;
	line = term.line[term.c.y];

	memmove(&line[dst], &line[src], size * sizeof(Glyph));
	tdirtcols(term.c.y, dst, term.col);
	tclearregion(term.col-n, term.c.y, term.col-1, term.c.y);
}
#endif // REFLOW_PATCH

#if !REFLOW_PATCH
void
tinsertblank(int n)
{
	int dst, src, size;
	Glyph *line;

	LIMIT(n, 0, term.col - term.c.x);

	dst = term.c.x + n;
	src = term.c.x;
	size = term.col - dst;
	line = term.line[term.c.y];

	memmove(&line[dst], &line[src], size * sizeof(Glyph));
	tdirtcols(term.c.y, src, term.col);
	tclearregion(src, term.c.y, dst - 1, term.c.y);
}
#endif // REFLOW_PATCH

void
tinsertblankline(int n)
{
	if (BETWEEN(term.c.y, term.top, term.bot))
		tscrolldown(term.c.y, n);
}

#if KITTY_GRAPHICS_PATCH
void
tkgr_advance_cursor(int cols, int rows)
{
	int i;
	for (i = 1; i < rows; i++)
		tnewline(0);
	if (cols > 0) {
		term.c.state &= ~CURSOR_WRAPNEXT;
		tmoveto(MIN(term.c.x + cols, term.col - 1), term.c.y);
	}
}
#endif // KITTY_GRAPHICS_PATCH

void
tdeleteline(int n)
{
	if (BETWEEN(term.c.y, term.top, term.bot)) {
		#if REFLOW_PATCH
		tscrollup(term.c.y, term.bot, n, SCROLL_NOSAVEHIST);
		#elif SCROLLBACK_PATCH
		tscrollup(term.c.y, n, 0);
		#else
		tscrollup(term.c.y, n);
		#endif // SCROLLBACK_PATCH
	}
}

int32_t
tdefcolor(const int *attr, int *npar, int l)
{
	int32_t idx = -1;
	uint r, g, b;

	if (*npar + 1 >= l)
		return -1;

	switch (attr[*npar + 1]) {
	case 2: /* direct color in RGB space */
		if (*npar + 4 >= l) {
			fprintf(stderr,
				"erresc(38): Incorrect number of parameters (%d)\n",
				*npar);
			break;
		}
		r = attr[*npar + 2];
		g = attr[*npar + 3];
		b = attr[*npar + 4];
		*npar += 4;
		if (!BETWEEN(r, 0, 255) || !BETWEEN(g, 0, 255) || !BETWEEN(b, 0, 255))
			fprintf(stderr, "erresc: bad rgb color (%u,%u,%u)\n",
				r, g, b);
		else
			idx = TRUECOLOR(r, g, b);
		break;
	case 5: /* indexed color */
		if (*npar + 2 >= l) {
			fprintf(stderr,
				"erresc(38): Incorrect number of parameters (%d)\n",
				*npar);
			break;
		}
		*npar += 2;
		if (!BETWEEN(attr[*npar], 0, 255))
			fprintf(stderr, "erresc: bad fgcolor %d\n", attr[*npar]);
		else
			idx = attr[*npar];
		break;
	case 0: /* implemented defined (only foreground) */
	case 1: /* transparent */
	case 3: /* direct color in CMY space */
	case 4: /* direct color in CMYK space */
	default:
		fprintf(stderr,
		        "erresc(38): gfx attr %d unknown\n", attr[*npar]);
		break;
	}

	return idx;
}

static int32_t
tdefcolor_colon(const int *carg, int ncarg)
{
	int r, g, b;

	if (ncarg < 2)
		return -1;

	switch (carg[0]) {
	case 5: /* indexed color */
		if (BETWEEN(carg[1], 0, 255))
			return carg[1];
		return -1;
	case 2: /* direct color in RGB space */
		if (ncarg >= 5) {
			/* ISO 8613-6: 2:cs:r:g:b[:tol:tol_cs] */
			r = carg[2];
			g = carg[3];
			b = carg[4];
		} else if (ncarg == 4) {
			/* 4-subparameter shorthand: 2:r:g:b */
			r = carg[1];
			g = carg[2];
			b = carg[3];
		} else {
			return -1;
		}
		if (r == -1) r = 0;
		if (g == -1) g = 0;
		if (b == -1) b = 0;
		if (BETWEEN(r, 0, 255) && BETWEEN(g, 0, 255) && BETWEEN(b, 0, 255))
			return TRUECOLOR(r, g, b);
		return -1;
	default:
		return -1;
	}
}

void
tsetattr(const int *attr, int l)
{
	int i;
	int32_t idx;

	for (i = 0; i < l; i++) {
		switch (attr[i]) {
		case 0:
			term.c.attr.mode &= ~(
				ATTR_BOLD       |
				ATTR_FAINT      |
				ATTR_ITALIC     |
				ATTR_UNDERLINE  |
				ATTR_BLINK      |
				ATTR_REVERSE    |
				ATTR_INVISIBLE  |
				ATTR_STRUCK     );
			term.c.attr.fg = defaultfg;
			term.c.attr.bg = defaultbg;
			#if UNDERCURL_PATCH
			term.c.attr.ul = 0; /* style -1, no colour */
			#endif // UNDERCURL_PATCH
			break;
		case 1:
			term.c.attr.mode |= ATTR_BOLD;
			break;
		case 2:
			term.c.attr.mode |= ATTR_FAINT;
			break;
		case 3:
			term.c.attr.mode |= ATTR_ITALIC;
			break;
		case 4:
			{
				int style = csiescseq.ncarg[i] > 0 ? csiescseq.carg[i][0] : -1;
				#if UNDERCURL_PATCH
				if (style == 0) {
					UL_SET_STYLE(term.c.attr.ul, 0);
					term.c.attr.mode &= ~ATTR_UNDERLINE;
				} else if (style == -1 || BETWEEN(style, 1, 5)) {
					UL_SET_STYLE(term.c.attr.ul, style);
					term.c.attr.mode |= ATTR_UNDERLINE;
				}
				#else
				if (style == 0)
					term.c.attr.mode &= ~ATTR_UNDERLINE;
				else if (style == -1 || BETWEEN(style, 1, 5))
					term.c.attr.mode |= ATTR_UNDERLINE;
				#endif // UNDERCURL_PATCH
			}
			break;
		case 5: /* slow blink */
			/* FALLTHROUGH */
		case 6: /* rapid blink */
			term.c.attr.mode |= ATTR_BLINK;
			break;
		case 7:
			term.c.attr.mode |= ATTR_REVERSE;
			break;
		case 8:
			term.c.attr.mode |= ATTR_INVISIBLE;
			break;
		case 9:
			term.c.attr.mode |= ATTR_STRUCK;
			break;
		case 22:
			term.c.attr.mode &= ~(ATTR_BOLD | ATTR_FAINT);
			break;
		case 23:
			term.c.attr.mode &= ~ATTR_ITALIC;
			break;
		case 24:
			term.c.attr.mode &= ~ATTR_UNDERLINE;
			break;
		case 25:
			term.c.attr.mode &= ~ATTR_BLINK;
			break;
		case 27:
			term.c.attr.mode &= ~ATTR_REVERSE;
			break;
		case 28:
			term.c.attr.mode &= ~ATTR_INVISIBLE;
			break;
		case 29:
			term.c.attr.mode &= ~ATTR_STRUCK;
			break;
		case 38:
			idx = csiescseq.ncarg[i] > 0
				? tdefcolor_colon(csiescseq.carg[i], csiescseq.ncarg[i])
				: tdefcolor(attr, &i, l);
			if (idx >= 0)
				#if MONOCHROME_PATCH
				term.c.attr.fg = defaultfg;
				#else
				term.c.attr.fg = idx;
				#endif // MONOCHROME_PATCH
			break;
		case 39: /* set foreground color to default */
			term.c.attr.fg = defaultfg;
			break;
		case 48:
			idx = csiescseq.ncarg[i] > 0
				? tdefcolor_colon(csiescseq.carg[i], csiescseq.ncarg[i])
				: tdefcolor(attr, &i, l);
			if (idx >= 0)
				#if MONOCHROME_PATCH
				term.c.attr.bg = 0;
				#else
				term.c.attr.bg = idx;
				#endif // MONOCHROME_PATCH
			break;
		case 49: /* set background color to default */
			term.c.attr.bg = defaultbg;
			break;
		#if UNDERCURL_PATCH
		case 58:
			idx = csiescseq.ncarg[i] > 0
				? tdefcolor_colon(csiescseq.carg[i], csiescseq.ncarg[i])
				: tdefcolor(attr, &i, l);
			if (idx >= 0) {
				if (IS_TRUECOL(idx))
					UL_SET_COLOR(term.c.attr.ul, UC_RGB, idx & 0xffffff);
				else
					UL_SET_COLOR(term.c.attr.ul, UC_INDEX, idx & 0xff);
			}
			break;
		case 59:
			UL_SET_COLOR(term.c.attr.ul, UC_NONE, 0);
			break;
		#else
		case 58:
			/* This starts a sequence to change the color of
			 * "underline" pixels. We don't support that and
			 * instead eat up a following "5;n" or "2;r;g;b". */
			if (csiescseq.ncarg[i] == 0)
				tdefcolor(attr, &i, l);
			break;
		#endif // UNDERCURL_PATCH
		default:
			if (BETWEEN(attr[i], 30, 37)) {
				#if MONOCHROME_PATCH
				term.c.attr.fg = defaultfg;
				#else
				term.c.attr.fg = attr[i] - 30;
				#endif // MONOCHROME_PATCH
			} else if (BETWEEN(attr[i], 40, 47)) {
				#if MONOCHROME_PATCH
				term.c.attr.bg = 0;
				#else
				term.c.attr.bg = attr[i] - 40;
				#endif // MONOCHROME_PATCH
			} else if (BETWEEN(attr[i], 90, 97)) {
				#if MONOCHROME_PATCH
				term.c.attr.fg = defaultfg;
				#else
				term.c.attr.fg = attr[i] - 90 + 8;
				#endif // MONOCHROME_PATCH
			} else if (BETWEEN(attr[i], 100, 107)) {
				#if MONOCHROME_PATCH
				term.c.attr.bg = 0;
				#else
				term.c.attr.bg = attr[i] - 100 + 8;
				#endif // MONOCHROME_PATCH
			} else {
				fprintf(stderr,
					"erresc(default): gfx attr %d unknown\n",
					attr[i]);
				csidump();
			}
			break;
		}
	}
}

void
tsetscroll(int t, int b)
{
	int temp;

	LIMIT(t, 0, term.row-1);
	LIMIT(b, 0, term.row-1);
	if (t > b) {
		temp = t;
		t = b;
		b = temp;
	}
	term.top = t;
	term.bot = b;
}

void
tsetmode(int priv, int set, const int *args, int narg)
{
	#if !REFLOW_PATCH
	int alt;
	#endif // !REFLOW_PATCH
	const int *lim;

	for (lim = args + narg; args < lim; ++args) {
		if (priv) {
			switch (*args) {
			case 1: /* DECCKM -- Cursor key */
				xsetmode(set, MODE_APPCURSOR);
				break;
			case 5: /* DECSCNM -- Reverse video */
				xsetmode(set, MODE_REVERSE);
				break;
			case 6: /* DECOM -- Origin */
				MODBIT(term.c.state, set, CURSOR_ORIGIN);
				tmoveato(0, 0);
				break;
			case 7: /* DECAWM -- Auto wrap */
				MODBIT(term.mode, set, MODE_WRAP);
				break;
			case 0:  /* Error (IGNORED) */
			case 2:  /* DECANM -- ANSI/VT52 (IGNORED) */
			case 3:  /* DECCOLM -- Column  (IGNORED) */
			case 4:  /* DECSCLM -- Scroll (IGNORED) */
			case 8:  /* DECARM -- Auto repeat (IGNORED) */
			case 18: /* DECPFF -- Printer feed (IGNORED) */
			case 19: /* DECPEX -- Printer extent (IGNORED) */
			case 42: /* DECNRCM -- National characters (IGNORED) */
			case 12: /* att610 -- Start blinking cursor (IGNORED) */
				break;
			case 25: /* DECTCEM -- Text Cursor Enable Mode */
				xsetmode(!set, MODE_HIDE);
				break;
			case 9:    /* X10 mouse compatibility mode */
				xsetpointermotion(0);
				xsetmode(0, MODE_MOUSE);
				xsetmode(set, MODE_MOUSEX10);
				break;
			case 1000: /* 1000: report button press */
				xsetpointermotion(0);
				xsetmode(0, MODE_MOUSE);
				xsetmode(set, MODE_MOUSEBTN);
				break;
			case 1002: /* 1002: report motion on button press */
				xsetpointermotion(0);
				xsetmode(0, MODE_MOUSE);
				xsetmode(set, MODE_MOUSEMOTION);
				break;
			case 1003: /* 1003: enable all mouse motions */
				xsetpointermotion(set);
				xsetmode(0, MODE_MOUSE);
				xsetmode(set, MODE_MOUSEMANY);
				break;
			case 1004: /* 1004: send focus events to tty */
				xsetmode(set, MODE_FOCUS);
				break;
			case 1006: /* 1006: extended reporting mode */
				xsetmode(set, MODE_MOUSESGR);
				break;
			case 1034: /* 1034: enable 8-bit mode for keyboard input */
				xsetmode(set, MODE_8BIT);
				break;
			case 1049: /* swap screen & set/restore cursor as xterm */
				if (!allowaltscreen)
					break;
				#if !REFLOW_PATCH
				tcursor((set) ? CURSOR_SAVE : CURSOR_LOAD);
				#endif // !REFLOW_PATCH
				/* FALLTHROUGH */
			case 47: /* swap screen buffer */
			case 1047: /* swap screen buffer */
				if (!allowaltscreen)
					break;
				#if KITTY_MULTI_CURSOR_PATCH
				if ((set ? 1 : 0) != (IS_SET(MODE_ALTSCREEN) ? 1 : 0))
					tmc_clear();
				#endif // KITTY_MULTI_CURSOR_PATCH
				#if REFLOW_PATCH
				if (set)
					tloadaltscreen(*args != 47, *args == 1049);
				else
					tloaddefscreen(*args != 47, *args == 1049);
				break;
				#else
				alt = IS_SET(MODE_ALTSCREEN);
				if (alt) {
					#if COLUMNS_PATCH
					tclearregion(0, 0, term.maxcol-1, term.row-1);
					#else
					tclearregion(0, 0, term.col-1, term.row-1);
					#endif // COLUMNS_PATCH
				}
				if (set ^ alt) /* set is always 1 or 0 */
					tswapscreen();
				if (*args != 1049)
					break;
				/* FALLTHROUGH */
				#endif // REFLOW_PATCH
			case 1048: /* save/restore cursor (like DECSC/DECRC) */
				#if REFLOW_PATCH
				if (!allowaltscreen)
					break;
				#endif // REFLOW_PATCH
				tcursor((set) ? CURSOR_SAVE : CURSOR_LOAD);
				break;
			case 2004: /* 2004: bracketed paste mode */
				xsetmode(set, MODE_BRCKTPASTE);
				break;
			/* Not implemented mouse modes. See comments there. */
			case 1001: /* mouse highlight mode; can hang the
				      terminal by design when implemented. */
			case 1005: /* UTF-8 mouse mode; will confuse
				      applications not supporting UTF-8
				      and luit. */
			case 1015: /* urxvt mangled mouse mode; incompatible
				      and can be mistaken for other control
				      codes. */
				break;
			#if SYNC_PATCH
			case 2026:
				if (set) {
					tsync_begin();
				} else {
					tsync_end();
				}
				break;
			#endif // SYNC_PATCH
			default:
				fprintf(stderr,
					"erresc: unknown private set/reset mode %d\n",
					*args);
				break;
			}
		} else {
			switch (*args) {
			case 0:  /* Error (IGNORED) */
				break;
			case 2:
				xsetmode(set, MODE_KBDLOCK);
				break;
			case 4:  /* IRM -- Insertion-replacement */
				MODBIT(term.mode, set, MODE_INSERT);
				break;
			case 12: /* SRM -- Send/Receive */
				MODBIT(term.mode, !set, MODE_ECHO);
				break;
			case 20: /* LNM -- Linefeed/new line */
				MODBIT(term.mode, set, MODE_CRLF);
				break;
			default:
				fprintf(stderr,
					"erresc: unknown set/reset mode %d\n",
					*args);
				break;
			}
		}
	}
}

void
csihandle(void)
{
	char buffer[40];
	int n = 0, len;
	#if REFLOW_PATCH
	int x;
	#endif // REFLOW_PATCH
	#if !REFLOW_PATCH
	#if COLUMNS_PATCH
	int maxcol = term.maxcol;
	#else
	int maxcol = term.col;
	#endif // COLUMNS_PATCH
	#endif // !REFLOW_PATCH

	#if KITTY_KEYBOARD_PATCH
	if (tkittykbdctl())
		return;
	#endif // KITTY_KEYBOARD_PATCH
	#if KITTY_MULTI_CURSOR_PATCH
	if (tmc_handle())
		return;
	#endif // KITTY_MULTI_CURSOR_PATCH

	switch (csiescseq.mode[0]) {
	default:
	unknown:
		fprintf(stderr, "erresc: unknown csi ");
		csidump();
		/* die(""); */
		break;
	case '@': /* ICH -- Insert <n> blank char */
		DEFAULT(csiescseq.arg[0], 1);
		tinsertblank(csiescseq.arg[0]);
		break;
	case 'A': /* CUU -- Cursor <n> Up */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveto(term.c.x, term.c.y-csiescseq.arg[0]);
		break;
	case 'B': /* CUD -- Cursor <n> Down */
	case 'e': /* VPR --Cursor <n> Down */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveto(term.c.x, term.c.y+csiescseq.arg[0]);
		break;
	case 'i': /* MC -- Media Copy */
		switch (csiescseq.arg[0]) {
		case 0:
			tdump();
			break;
		case 1:
			tdumpline(term.c.y);
			break;
		case 2:
			tdumpsel();
			break;
		case 4:
			term.mode &= ~MODE_PRINT;
			break;
		case 5:
			term.mode |= MODE_PRINT;
			break;
		}
		break;
	case 'c': /* DA -- Device Attributes */
		if (csiescseq.arg[0] == 0)
			ttyreply(vtiden, strlen(vtiden));
		break;
	case 'b': /* REP -- if last char is printable print it <n> more times */
		LIMIT(csiescseq.arg[0], 1, 65535);
		if (term.lastc)
			while (csiescseq.arg[0]-- > 0)
				tputc(term.lastc);
		break;
	case 'C': /* CUF -- Cursor <n> Forward */
	case 'a': /* HPR -- Cursor <n> Forward */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveto(term.c.x+csiescseq.arg[0], term.c.y);
		break;
	case 'D': /* CUB -- Cursor <n> Backward */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveto(term.c.x-csiescseq.arg[0], term.c.y);
		break;
	case 'E': /* CNL -- Cursor <n> Down and first col */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveto(0, term.c.y+csiescseq.arg[0]);
		break;
	case 'F': /* CPL -- Cursor <n> Up and first col */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveto(0, term.c.y-csiescseq.arg[0]);
		break;
	case 'g': /* TBC -- Tabulation clear */
		switch (csiescseq.arg[0]) {
		case 0: /* clear current tab stop */
			term.tabs[term.c.x] = 0;
			break;
		case 3: /* clear all the tabs */
			memset(term.tabs, 0, term.col * sizeof(*term.tabs));
			break;
		default:
			goto unknown;
		}
		break;
	case 'G': /* CHA -- Move to <col> */
	case '`': /* HPA */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveto(csiescseq.arg[0]-1, term.c.y);
		break;
	case 'H': /* CUP -- Move to <row> <col> */
	case 'f': /* HVP */
		DEFAULT(csiescseq.arg[0], 1);
		DEFAULT(csiescseq.arg[1], 1);
		tmoveato(csiescseq.arg[1]-1, csiescseq.arg[0]-1);
		break;
	case 'I': /* CHT -- Cursor Forward Tabulation <n> tab stops */
		DEFAULT(csiescseq.arg[0], 1);
		tputtab(csiescseq.arg[0]);
		break;
	case 'J': /* ED -- Clear screen */
		switch (csiescseq.arg[0]) {
		case 0: /* below */
			#if REFLOW_PATCH
			tclearregion(term.c.x, term.c.y, term.col-1, term.c.y, 1);
			if (term.c.y < term.row-1)
				tclearregion(0, term.c.y+1, term.col-1, term.row-1, 1);
			#else
			tclearregion(term.c.x, term.c.y, maxcol-1, term.c.y);
			if (term.c.y < term.row-1)
				tclearregion(0, term.c.y+1, maxcol-1, term.row-1);
			#endif // REFLOW_PATCH
			break;
		case 1: /* above */
			#if REFLOW_PATCH
			if (term.c.y > 0)
				tclearregion(0, 0, term.col-1, term.c.y-1, 1);
			tclearregion(0, term.c.y, term.c.x, term.c.y, 1);
			#else
			if (term.c.y > 0)
				tclearregion(0, 0, maxcol-1, term.c.y-1);
			tclearregion(0, term.c.y, term.c.x, term.c.y);
			#endif // REFLOW_PATCH
			break;
		case 2: /* screen */
			#if KITTY_MULTI_CURSOR_PATCH
			tmc_clear();
			#endif // KITTY_MULTI_CURSOR_PATCH
			#if REFLOW_PATCH
			if (IS_SET(MODE_ALTSCREEN)) {
				tclearregion(0, 0, term.col-1, term.row-1, 1);
				#if KITTY_GRAPHICS_PATCH
				kgr_clear_visible(term.kgr);
				#endif // KITTY_GRAPHICS_PATCH
				break;
			}
			/* vte does this:
			tscrollup(0, term.row-1, term.row, SCROLL_SAVEHIST); */
			/* alacritty does this: */
			for (n = term.row-1; n >= 0 && tlinelen(term.line[n]) == 0; n--)
				;
			#if KITTY_GRAPHICS_PATCH
			n = MAX(kgr_max_visible_row(), n);
			#endif // KITTY_GRAPHICS_PATCH
			if (n >= 0)
				tscrollup(0, term.row-1, n+1, SCROLL_SAVEHIST);
			tscrollup(0, term.row-1, term.row-n-1, SCROLL_NOSAVEHIST);
			break;
			#else // !REFLOW_PATCH
			#if SCROLLBACK_PATCH
			if (!IS_SET(MODE_ALTSCREEN)) {
				#if SCROLLBACK_PATCH
				kscrolldown(&((Arg){ .i = term.scr }));
				#endif
				int n, m, bot = term.bot;
				term.bot = term.row-1;
				for (n = term.row-1; n >= 0; n--) {
					for (m = 0; m < maxcol && term.line[n][m].u == ' ' && !term.line[n][m].mode; m++);
					if (m < maxcol) {
						#if SCROLLBACK_PATCH
						tscrollup(0, n+1, 1);
						#else
						tscrollup(0, n+1);
						#endif
						break;
					}
				}
				if (n < term.row-1)
					tclearregion(0, 0, maxcol-1, term.row-n-2);
				term.bot = bot;
				break;
			}
			#endif // SCROLLBACK_PATCH

			tclearregion(0, 0, maxcol-1, term.row-1);
			#if KITTY_GRAPHICS_PATCH
			kgr_clear_visible(term.kgr);
			#endif // KITTY_GRAPHICS_PATCH
			#endif // REFLOW_PTCH
			break;
		case 3: /* scrollback */
			#if KITTY_MULTI_CURSOR_PATCH
			tmc_clear();
			#endif // KITTY_MULTI_CURSOR_PATCH
			#if REFLOW_PATCH
			if (IS_SET(MODE_ALTSCREEN))
				break;
			kscrolldown(&((Arg){ .i = term.scr }));
			tfreehist();
			term.scr = 0;
			term.histi = 0;
			term.histf = 0;
			#if KITTY_GRAPHICS_PATCH
			kgr_clear_scrollback(term.kgr);
			#endif // KITTY_GRAPHICS_PATCH
			break;
			#else // !REFLOW_PATCH
			#if SCROLLBACK_PATCH
			if (!IS_SET(MODE_ALTSCREEN)) {
				term.scr = 0;
				term.histi = 0;
				term.histn = 0;
				Glyph g=(Glyph){.bg=term.c.attr.bg, .fg=term.c.attr.fg, .u=' ', .mode=0};
				for (int i = 0; i < HISTSIZE; i++) {
					for (int j = 0; j < maxcol; j++)
						term.hist[i][j] = g;
				}
			}
			#endif // SCROLLBACK_PATCH
			#if KITTY_GRAPHICS_PATCH
			kgr_clear_scrollback(term.kgr);
			#endif // KITTY_GRAPHICS_PATCH
			break;
			#endif // REFLOW_PATCH
		#if KITTY_MULTI_CURSOR_PATCH
		case 22: /* kitty multi-cursor spec: clear extra cursors */
			tmc_clear();
			break;
		#endif // KITTY_MULTI_CURSOR_PATCH
		default:
			goto unknown;
		}
		break;
	case 'K': /* EL -- Clear line */
		switch (csiescseq.arg[0]) {
		#if REFLOW_PATCH
		case 0: /* right */
			tclearregion(term.c.x, term.c.y, term.col-1, term.c.y, 1);
			break;
		case 1: /* left */
			tclearregion(0, term.c.y, term.c.x, term.c.y, 1);
			break;
		case 2: /* all */
			tclearregion(0, term.c.y, term.col-1, term.c.y, 1);
			break;
		}
		#else
		case 0: /* right */
			tclearregion(term.c.x, term.c.y, maxcol-1, term.c.y);
			break;
		case 1: /* left */
			tclearregion(0, term.c.y, term.c.x, term.c.y);
			break;
		case 2: /* all */
			tclearregion(0, term.c.y, maxcol-1, term.c.y);
			break;
		}
		#endif // REFLOW_PATCH
		break;
	case 'S': /* SU -- Scroll <n> line up */
		if (csiescseq.priv)
			goto unknown;
		DEFAULT(csiescseq.arg[0], 1);
		#if REFLOW_PATCH
		/* xterm, urxvt, alacritty save this in history */
		tscrollup(term.top, term.bot, csiescseq.arg[0], SCROLL_SAVEHIST);
		#elif SCROLLBACK_PATCH
		tscrollup(term.top, csiescseq.arg[0], 0);
		#else
		tscrollup(term.top, csiescseq.arg[0]);
		#endif // SCROLLBACK_PATCH
		break;
	case 'T': /* SD -- Scroll <n> line down */
		DEFAULT(csiescseq.arg[0], 1);
		tscrolldown(term.top, csiescseq.arg[0]);
		break;
	case 'L': /* IL -- Insert <n> blank lines */
		DEFAULT(csiescseq.arg[0], 1);
		tinsertblankline(csiescseq.arg[0]);
		break;
	case 'l': /* RM -- Reset Mode */
		tsetmode(csiescseq.priv, 0, csiescseq.arg, csiescseq.narg);
		break;
	case 'M': /* DL -- Delete <n> lines */
		DEFAULT(csiescseq.arg[0], 1);
		tdeleteline(csiescseq.arg[0]);
		break;
	case 'X': /* ECH -- Erase <n> char */
		#if REFLOW_PATCH
		if (csiescseq.arg[0] < 0)
			return;
		DEFAULT(csiescseq.arg[0], 1);
		x = (csiescseq.arg[0] >= term.col - term.c.x)
			? term.col - 1 : term.c.x + csiescseq.arg[0] - 1;
		tclearregion(term.c.x, term.c.y, x, term.c.y, 1);
		#else
		if (csiescseq.arg[0] < 0)
			return;
		DEFAULT(csiescseq.arg[0], 1);
		tclearregion(term.c.x, term.c.y,
				(csiescseq.arg[0] >= term.col - term.c.x)
				? term.col - 1 : term.c.x + csiescseq.arg[0] - 1,
				term.c.y);
		#endif // REFLOW_PATCH
		break;
	case 'P': /* DCH -- Delete <n> char */
		DEFAULT(csiescseq.arg[0], 1);
		tdeletechar(csiescseq.arg[0]);
		break;
	case 'Z': /* CBT -- Cursor Backward Tabulation <n> tab stops */
		DEFAULT(csiescseq.arg[0], 1);
		tputtab(-csiescseq.arg[0]);
		break;
	case 'd': /* VPA -- Move to <row> */
		DEFAULT(csiescseq.arg[0], 1);
		tmoveato(term.c.x, csiescseq.arg[0]-1);
		break;
	case 'h': /* SM -- Set terminal mode */
		tsetmode(csiescseq.priv, 1, csiescseq.arg, csiescseq.narg);
		break;
	case 'm': /* SGR -- Terminal attribute (color) */
		tsetattr(csiescseq.arg, csiescseq.narg);
		break;
	case 'n': /* DSR -- Device Status Report */
		switch (csiescseq.arg[0]) {
		case 5: /* Status Report "OK" `0n` */
			ttyreply("\033[0n", sizeof("\033[0n") - 1);
			break;
		case 6: /* Report Cursor Position (CPR) "<row>;<column>R" */
			len = snprintf(buffer, sizeof(buffer), "\033[%i;%iR",
			               term.c.y+1, term.c.x+1);
			ttyreply(buffer, len);
			break;
		default:
			goto unknown;
		}
		break;
	case '$': /* DECRQM -- Request Mode (ANSI / DEC private) */
		if (csiescseq.mode[1] == 'p' && csiescseq.narg <= 1) {
			int pm = 0;
			int mode = csiescseq.arg[0];
			if (csiescseq.priv) {
				switch (mode) {
				case 1:    pm = WIN_IS_SET(MODE_APPCURSOR) ? 1 : 2; break;
				case 5:    pm = WIN_IS_SET(MODE_REVERSE) ? 1 : 2; break;
				case 6:    pm = (term.c.state & CURSOR_ORIGIN) ? 1 : 2; break;
				case 7:    pm = IS_SET(MODE_WRAP) ? 1 : 2; break;
				case 9:    pm = WIN_IS_SET(MODE_MOUSEX10) ? 1 : 2; break;
				case 25:   pm = WIN_IS_SET(MODE_HIDE) ? 2 : 1; break;
				case 47:
				case 1047:
				case 1049: pm = allowaltscreen ? (IS_SET(MODE_ALTSCREEN) ? 1 : 2) : 4; break;
				case 1000: pm = WIN_IS_SET(MODE_MOUSEBTN) ? 1 : 2; break;
				case 1002: pm = WIN_IS_SET(MODE_MOUSEMOTION) ? 1 : 2; break;
				case 1003: pm = WIN_IS_SET(MODE_MOUSEMANY) ? 1 : 2; break;
				case 1004: pm = WIN_IS_SET(MODE_FOCUS) ? 1 : 2; break;
				case 1006: pm = WIN_IS_SET(MODE_MOUSESGR) ? 1 : 2; break;
				case 1034: pm = WIN_IS_SET(MODE_8BIT) ? 1 : 2; break;
				case 2004: pm = WIN_IS_SET(MODE_BRCKTPASTE) ? 1 : 2; break;
				#if SYNC_PATCH
				case 2026: pm = su ? 1 : 2; break;
				#endif // SYNC_PATCH
				default:   pm = 0; break;
				}
				len = snprintf(buffer, sizeof(buffer), "\033[?%d;%d$y", mode, pm);
			} else {
				switch (mode) {
				case 2:  pm = WIN_IS_SET(MODE_KBDLOCK) ? 1 : 2; break;
				case 4:  pm = IS_SET(MODE_INSERT) ? 1 : 2; break;
				case 12: pm = IS_SET(MODE_ECHO) ? 2 : 1; break;
				case 20: pm = IS_SET(MODE_CRLF) ? 1 : 2; break;
				default: pm = 0; break;
				}
				len = snprintf(buffer, sizeof(buffer), "\033[%d;%d$y", mode, pm);
			}
			ttyreply(buffer, len);
			break;
		}
		goto unknown;
	case 'r': /* DECSTBM -- Set Scrolling Region */
		if (csiescseq.priv) {
			goto unknown;
		} else {
			DEFAULT(csiescseq.arg[0], 1);
			DEFAULT(csiescseq.arg[1], term.row);
			tsetscroll(csiescseq.arg[0]-1, csiescseq.arg[1]-1);
			tmoveato(0, 0);
		}
		break;
	case 's': /* DECSC -- Save cursor position (ANSI.SYS) */
		tcursor(CURSOR_SAVE);
		break;
	case 't': /* title stack operations ; XTWINOPS */
		switch (csiescseq.arg[0]) {
		case 14: /* text area size in pixels */
			if (csiescseq.narg > 1)
				goto unknown;
			n = snprintf(buffer, sizeof buffer, "\033[4;%d;%dt",
			             term.row * win.ch, term.col * win.cw);
			ttyreply(buffer, n);
			break;
		case 16: /* character cell size in pixels */
			n = snprintf(buffer, sizeof buffer, "\033[6;%d;%dt", win.ch, win.cw);
			ttyreply(buffer, n);
			break;
		case 18: /* size of the text area in characters */
			n = snprintf(buffer, sizeof buffer, "\033[8;%d;%dt", term.row, term.col);
			ttyreply(buffer, n);
			break;
		#if CSI_22_23_PATCH
		case 22: /* pust current title on stack */
			switch (csiescseq.arg[1]) {
			case 0:
			case 1:
			case 2:
				xpushtitle();
				break;
			default:
				goto unknown;
			}
			break;
		case 23: /* pop last title from stack */
			switch (csiescseq.arg[1]) {
			case 0:
			case 1:
			case 2:
				xsettitle(NULL, 1);
				break;
			default:
				goto unknown;
			}
			break;
		#endif // CSI_22_23_PATCH
		default:
			goto unknown;
		}
		break;
	case 'u': /* DECRC -- Restore cursor position (ANSI.SYS) */
		if (csiescseq.priv) {
			#if KITTY_KEYBOARD_PATCH
			/* query the kitty keyboard protocol flags */
			if (csiescseq.len != 2)
				goto unknown;
			n = snprintf(buffer, sizeof buffer, "\033[?%du",
					tkittykbdflags());
			ttyreply(buffer, n);
			#else
			goto unknown;
			#endif // KITTY_KEYBOARD_PATCH
		} else {
			tcursor(CURSOR_LOAD);
		}
		break;
	case '>':
		if (csiescseq.priv)
			goto unknown;
		if ((csiescseq.len == 2 && csiescseq.buf[1] == 'c') ||
		    (csiescseq.len == 3 && csiescseq.buf[1] == '0' && csiescseq.buf[2] == 'c')) {
			/* DA2 -- Secondary Device Attributes */
			ttyreply("\033[>0;0;0c", 9);
		} else if ((csiescseq.len == 2 && csiescseq.buf[1] == 'q') ||
		           (csiescseq.len == 3 && csiescseq.buf[1] == '0' && csiescseq.buf[2] == 'q')) {
			/* XTVERSION -- Report terminal name and version */
			n = snprintf(buffer, sizeof buffer, "\033P>|st-wayland(" VERSION ")\033\\");
			ttyreply(buffer, n);
		} else {
			goto unknown;
		}
		break;
	case ' ':
		switch (csiescseq.mode[1]) {
		case 'q': /* DECSCUSR -- Set Cursor Style */
			if (xsetcursor(csiescseq.arg[0]))
				goto unknown;
			break;
		default:
			goto unknown;
		}
		break;
	}
}

void
csidump(void)
{
	size_t i;
	uint c;

	fprintf(stderr, "ESC[");
	for (i = 0; i < csiescseq.len; i++) {
		c = csiescseq.buf[i] & 0xff;
		if (isprint(c)) {
			putc(c, stderr);
		} else if (c == '\n') {
			fprintf(stderr, "(\\n)");
		} else if (c == '\r') {
			fprintf(stderr, "(\\r)");
		} else if (c == 0x1b) {
			fprintf(stderr, "(\\e)");
		} else {
			fprintf(stderr, "(%02x)", c);
		}
	}
	putc('\n', stderr);
}

void
csireset(void)
{
	memset(&csiescseq, 0, sizeof(csiescseq));
}

void
osc_color_response(int num, int index, int is_osc4)
{
	int n;
	char buf[32];
	unsigned char r, g, b;

	if (xgetcolor(is_osc4 ? num : index, &r, &g, &b)) {
		fprintf(stderr, "erresc: failed to fetch %s color %d\n",
		        is_osc4 ? "osc4" : "osc",
		        is_osc4 ? num : index);
		return;
	}

	n = snprintf(buf, sizeof buf, "\033]%s%d;rgb:%02x%02x/%02x%02x/%02x%02x%s",
	             is_osc4 ? "4;" : "", num, r, r, g, g, b, b, strescseq.term);
	if (n < 0 || n >= sizeof(buf)) {
		fprintf(stderr, "error: %s while printing %s response\n",
		        n < 0 ? "snprintf failed" : "truncation occurred",
		        is_osc4 ? "osc4" : "osc");
	} else {
		ttyreply(buf, n);
	}
}

void
strhandle(void)
{
	char *p = NULL, *dec;
	int j, narg, par;
	const struct { int idx; char *str; } osc_table[] = {
		{ defaultfg, "foreground" },
		{ defaultbg, "background" },
		{ defaultcs, "cursor" }
	};

	term.esc &= ~(ESC_STR_END|ESC_STR);
	#if KITTY_GRAPHICS_PATCH
	if (strescseq.type == '_') {
		strescseq.buf[strescseq.len] = '\0';
		if (strescseq.len >= 1 && strescseq.buf[0] == 'G')
			kgr_handle_apc(strescseq.buf + 1, strescseq.len - 1);
		return;
	}
	#endif // KITTY_GRAPHICS_PATCH
	strparse();
	par = (narg = strescseq.narg) ? atoi(strescseq.args[0]) : 0;

	switch (strescseq.type) {
	case ']': /* OSC -- Operating System Command */
		switch (par) {
		case 0:
			if (narg > 1) {
				#if CSI_22_23_PATCH
				xsettitle(strescseq.args[1], 0);
				#else
				xsettitle(strescseq.args[1]);
				#endif // CSI_22_23_PATCH
				xseticontitle(strescseq.args[1]);
			}
			return;
		case 1:
			if (narg > 1)
				xseticontitle(strescseq.args[1]);
			return;
		case 2:
			if (narg > 1)
				#if CSI_22_23_PATCH
				xsettitle(strescseq.args[1], 0);
				#else
				xsettitle(strescseq.args[1]);
				#endif // CSI_22_23_PATCH
			return;
		case 22: /* pointer shape */
			if (narg >= 2)
				pointerosc(strescseq.args[1]);
			return;
		case 52: /* manipulate selection data */
			if (narg > 2 && allowwindowops && strcmp(strescseq.args[2], "?") != 0) {
				dec = base64dec(strescseq.args[2]);
				if (dec) {
					xsetsel(dec);
					xclipcopy();
				} else {
					fprintf(stderr, "erresc: invalid base64\n");
				}
			}
			return;
		#if OSC7_PATCH
		case 7:
			osc7parsecwd((const char *)strescseq.args[1]);
			return;
		#endif // OSC7_PATCH
		case 8: /* Clear Hyperlinks */
			return;
		case 10: /* set dynamic VT100 text foreground color */
		case 11: /* set dynamic VT100 text background color */
		case 12: /* set dynamic text cursor color */
			if (narg < 2)
				break;
			p = strescseq.args[1];
			if ((j = par - 10) < 0 || j >= LEN(osc_table))
				break; /* shouldn't be possible */

			if (!strcmp(p, "?")) {
				osc_color_response(par, osc_table[j].idx, 0);
			} else if (xsetcolorname(osc_table[j].idx, p)) {
				fprintf(stderr, "erresc: invalid %s color: %s\n",
				        osc_table[j].str, p);
			} else {
				tfulldirt();
			}
			return;
		case 4: /* color set */
			if (narg < 3)
				break;
			p = strescseq.args[2];
			/* FALLTHROUGH */
		case 104: /* color reset */
			j = (narg > 1) ? atoi(strescseq.args[1]) : -1;

			if (p && !strcmp(p, "?")) {
				osc_color_response(j, 0, 1);
			} else if (xsetcolorname(j, p)) {
				if (par == 104 && narg <= 1) {
					xloadcols();
					tfulldirt();
					return; /* color reset without parameter */
				}
				fprintf(stderr, "erresc: invalid color j=%d, p=%s\n",
				        j, p ? p : "(null)");
			} else {
				/*
				 * TODO if defaultbg color is changed, borders
				 * are dirty
				 */
				tfulldirt();
			}
			return;
		case 110: /* reset dynamic VT100 text foreground color */
		case 111: /* reset dynamic VT100 text background color */
		case 112: /* reset dynamic text cursor color */
			if (narg != 1)
				break;
			if ((j = par - 110) < 0 || j >= LEN(osc_table))
				break; /* shouldn't be possible */
			if (xsetcolorname(osc_table[j].idx, NULL)) {
				fprintf(stderr, "erresc: %s color not found\n", osc_table[j].str);
			} else {
				tfulldirt();
			}
			return;
		#if OSC133_PATCH
		case 133:
			if (narg < 2)
				break;
			switch (*strescseq.args[1]) {
			case 'A':
				term.c.attr.mode |= ATTR_FTCS_PROMPT;
				break;
			/* We don't handle these arguments yet */
			case 'B':
			case 'C':
			case 'D':
				break;
			default:
				fprintf(stderr, "erresc: unknown OSC 133 argument: %c\n", *strescseq.args[1]);
				break;
			}
			return;
		#endif // OSC133_PATCH
		}
		break;
	case 'k': /* old title set compatibility */
		#if CSI_22_23_PATCH
		xsettitle(strescseq.args[0], 0);
		#else
		xsettitle(strescseq.args[0]);
		#endif // CSI_22_23_PATCH
		return;
	case 'P': /* DCS -- Device Control String */
		#if SYNC_PATCH
		/* https://gitlab.com/gnachman/iterm2/-/wikis/synchronized-updates-spec */
		if (strstr(strescseq.buf, "=1s") == strescseq.buf)
			tsync_begin();  /* BSU */
		else if (strstr(strescseq.buf, "=2s") == strescseq.buf)
			tsync_end();  /* ESU */
		return;
		#endif // SYNC_PATCH
	case '_': /* APC -- Application Program Command */
	case '^': /* PM -- Privacy Message */
		return;
	}

	fprintf(stderr, "erresc: unknown str ");
	strdump();
}

void
strparse(void)
{
	int c;
	char *p = strescseq.buf;

	strescseq.narg = 0;
	strescseq.buf[strescseq.len] = '\0';

	if (*p == '\0')
		return;

	/* OSC 22 names/queries must not be partially accepted at a semicolon. */
	if (strescseq.type == ']' && p[0] == '2' && p[1] == '2' && p[2] == ';') {
		strescseq.args[strescseq.narg++] = p;
		strescseq.args[strescseq.narg++] = p + 3;
		p[2] = '\0';
		return;
	}

	/* preserve semicolons in window titles, icon names and OSC 7 sequences */
	if (strescseq.type == ']' && (
		p[0] <= '2'
	#if OSC7_PATCH
		|| p[0] == '7'
	#endif // OSC7_PATCH
	) && p[1] == ';') {
		strescseq.args[strescseq.narg++] = p;
		strescseq.args[strescseq.narg++] = p + 2;
		p[1] = '\0';
		return;
	}

	while (strescseq.narg < STR_ARG_SIZ) {
		strescseq.args[strescseq.narg++] = p;
		while ((c = *p) != ';' && c != '\0')
			++p;
		if (c == '\0')
			return;
		*p++ = '\0';
	}
}

void
strdump(void)
{
	size_t i;
	uint c;

	fprintf(stderr, "ESC%c", strescseq.type);
	for (i = 0; i < strescseq.len; i++) {
		c = strescseq.buf[i] & 0xff;
		if (c == '\0') {
			putc('\n', stderr);
			return;
		} else if (isprint(c)) {
			putc(c, stderr);
		} else if (c == '\n') {
			fprintf(stderr, "(\\n)");
		} else if (c == '\r') {
			fprintf(stderr, "(\\r)");
		} else if (c == 0x1b) {
			fprintf(stderr, "(\\e)");
		} else {
			fprintf(stderr, "(%02x)", c);
		}
	}
	fprintf(stderr, (strescseq.term[0] == 0x1b) ? "ESC\\\n" : "BEL\n");
}

void
strreset(void)
{
	strescseq = (STREscape){
		.buf = xrealloc(strescseq.buf, STR_BUF_SIZ),
		.siz = STR_BUF_SIZ,
	};
}

void
sendbreak(const Arg *arg)
{
	if (tcsendbreak(cmdfd, 0))
		perror("Error sending break");
}

void
tprinter(char *s, size_t len)
{
	if (iofd != -1 && xwrite(iofd, s, len) < 0) {
		perror("Error writing to output file");
		close(iofd);
		iofd = -1;
	}
}

void
toggleprinter(const Arg *arg)
{
	term.mode ^= MODE_PRINT;
}

void
printscreen(const Arg *arg)
{
	tdump();
}

void
printsel(const Arg *arg)
{
	tdumpsel();
}

void
tdumpsel(void)
{
	char *ptr;

	if ((ptr = getsel())) {
		tprinter(ptr, strlen(ptr));
		free(ptr);
	}
}

#if !REFLOW_PATCH
void
tdumpline(int n)
{
	char buf[UTF_SIZ];
	const Glyph *bp, *end;

	bp = &term.line[n][0];
	end = &bp[MIN(tlinelen(n), term.col) - 1];
	if (bp != end || bp->u != ' ') {
		for ( ; bp <= end; ++bp) {
			#if KITTY_GRAPHICS_PATCH
			tprinter(buf, utf8encode((bp->mode & ATTR_KITTY_PLACEHOLDER) ? KGR_PLACEHOLDER_CHAR : bp->u, buf));
			#else
			tprinter(buf, utf8encode(bp->u, buf));
			#endif
		}
	}
	tprinter("\n", 1);
}
#endif // REFLOW_PATCH

void
tdump(void)
{
	int i;

	for (i = 0; i < term.row; ++i)
		tdumpline(i);
}

void
tputtab(int n)
{
	uint x = term.c.x;

	if (n > 0) {
		while (x < term.col && n--)
			for (++x; x < term.col && !term.tabs[x]; ++x)
				/* nothing */ ;
	} else if (n < 0) {
		while (x > 0 && n++)
			for (--x; x > 0 && !term.tabs[x]; --x)
				/* nothing */ ;
	}
	term.c.x = LIMIT(x, 0, term.col-1);
}

void
tdefutf8(char ascii)
{
	if (ascii == 'G')
		term.mode |= MODE_UTF8;
	else if (ascii == '@')
		term.mode &= ~MODE_UTF8;
}

void
tdeftran(char ascii)
{
	static char cs[] = "0B";
	static int vcs[] = {CS_GRAPHIC0, CS_USA};
	char *p;

	if ((p = strchr(cs, ascii)) == NULL) {
		fprintf(stderr, "esc unhandled charset: ESC ( %c\n", ascii);
	} else {
		term.trantbl[term.icharset] = vcs[p - cs];
	}
}

void
tdectest(char c)
{
	int x, y;

	if (c == '8') { /* DEC screen alignment test. */
		for (x = 0; x < term.col; ++x) {
			for (y = 0; y < term.row; ++y)
				tsetchar('E', &term.c.attr, x, y);
		}
	}
}

void
tstrsequence(uchar c)
{
	switch (c) {
	case 0x90:   /* DCS -- Device Control String */
		c = 'P';
		break;
	case 0x9f:   /* APC -- Application Program Command */
		c = '_';
		break;
	case 0x9e:   /* PM -- Privacy Message */
		c = '^';
		break;
	case 0x9d:   /* OSC -- Operating System Command */
		c = ']';
		break;
	}
	strreset();
	strescseq.type = c;
	term.esc |= ESC_STR;
}

void
tcontrolcode(uchar ascii)
{
	switch (ascii) {
	case '\t':   /* HT */
		tputtab(1);
		return;
	case '\b':   /* BS */
		tmoveto(term.c.x-1, term.c.y);
		return;
	case '\r':   /* CR */
		tmoveto(0, term.c.y);
		return;
	case '\f':   /* LF */
	case '\v':   /* VT */
	case '\n':   /* LF */
		/* go to first col if the mode is set */
		tnewline(IS_SET(MODE_CRLF));
		return;
	case '\a':   /* BEL */
		if (term.esc & ESC_STR_END) {
			/* backwards compatibility to xterm */
			strescseq.term = STR_TERM_BEL;
			strhandle();
		} else {
			xbell();
		}
		break;
	case '\033': /* ESC */
		csireset();
		term.esc &= ~(ESC_CSI|ESC_ALTCHARSET|ESC_TEST);
		term.esc |= ESC_START;
		return;
	case '\016': /* SO (LS1 -- Locking shift 1) */
	case '\017': /* SI (LS0 -- Locking shift 0) */
		term.charset = 1 - (ascii - '\016');
		return;
	case '\032': /* SUB */
		tsetchar('?', &term.c.attr, term.c.x, term.c.y);
		/* FALLTHROUGH */
	case '\030': /* CAN */
		csireset();
		break;
	case '\005': /* ENQ (IGNORED) */
	case '\000': /* NUL (IGNORED) */
	case '\021': /* XON (IGNORED) */
	case '\023': /* XOFF (IGNORED) */
	case 0177:   /* DEL (IGNORED) */
		return;
	case 0x80:   /* TODO: PAD */
	case 0x81:   /* TODO: HOP */
	case 0x82:   /* TODO: BPH */
	case 0x83:   /* TODO: NBH */
	case 0x84:   /* TODO: IND */
		break;
	case 0x85:   /* NEL -- Next line */
		tnewline(1); /* always go to first col */
		break;
	case 0x86:   /* TODO: SSA */
	case 0x87:   /* TODO: ESA */
		break;
	case 0x88:   /* HTS -- Horizontal tab stop */
		term.tabs[term.c.x] = 1;
		break;
	case 0x89:   /* TODO: HTJ */
	case 0x8a:   /* TODO: VTS */
	case 0x8b:   /* TODO: PLD */
	case 0x8c:   /* TODO: PLU */
	case 0x8d:   /* TODO: RI */
	case 0x8e:   /* TODO: SS2 */
	case 0x8f:   /* TODO: SS3 */
	case 0x91:   /* TODO: PU1 */
	case 0x92:   /* TODO: PU2 */
	case 0x93:   /* TODO: STS */
	case 0x94:   /* TODO: CCH */
	case 0x95:   /* TODO: MW */
	case 0x96:   /* TODO: SPA */
	case 0x97:   /* TODO: EPA */
	case 0x98:   /* TODO: SOS */
	case 0x99:   /* TODO: SGCI */
		break;
	case 0x9a:   /* DECID -- Identify Terminal */
		ttyreply(vtiden, strlen(vtiden));
		break;
	case 0x9b:   /* TODO: CSI */
	case 0x9c:   /* TODO: ST */
		break;
	case 0x90:   /* DCS -- Device Control String */
	case 0x9d:   /* OSC -- Operating System Command */
	case 0x9e:   /* PM -- Privacy Message */
	case 0x9f:   /* APC -- Application Program Command */
		tstrsequence(ascii);
		return;
	}
	/* only CAN, SUB, \a and C1 chars interrupt a sequence */
	term.esc &= ~(ESC_STR_END|ESC_STR);
}

/*
 * returns 1 when the sequence is finished and it hasn't to read
 * more characters for this sequence, otherwise 0
 */
int
eschandle(uchar ascii)
{
	switch (ascii) {
	case '[':
		term.esc |= ESC_CSI;
		return 0;
	case '#':
		term.esc |= ESC_TEST;
		return 0;
	case '%':
		term.esc |= ESC_UTF8;
		return 0;
	case 'P': /* DCS -- Device Control String */
	case '_': /* APC -- Application Program Command */
	case '^': /* PM -- Privacy Message */
	case ']': /* OSC -- Operating System Command */
	case 'k': /* old title set compatibility */
		tstrsequence(ascii);
		return 0;
	case 'n': /* LS2 -- Locking shift 2 */
	case 'o': /* LS3 -- Locking shift 3 */
		term.charset = 2 + (ascii - 'n');
		break;
	case '(': /* GZD4 -- set primary charset G0 */
	case ')': /* G1D4 -- set secondary charset G1 */
	case '*': /* G2D4 -- set tertiary charset G2 */
	case '+': /* G3D4 -- set quaternary charset G3 */
		term.icharset = ascii - '(';
		term.esc |= ESC_ALTCHARSET;
		return 0;
	case 'D': /* IND -- Linefeed */
		if (term.c.y == term.bot) {
			#if REFLOW_PATCH
			tscrollup(term.top, term.bot, 1, SCROLL_SAVEHIST);
			#elif SCROLLBACK_PATCH
			tscrollup(term.top, 1, 1);
			#else
			tscrollup(term.top, 1);
			#endif // SCROLLBACK_PATCH
		} else {
			tmoveto(term.c.x, term.c.y+1);
		}
		break;
	case 'E': /* NEL -- Next line */
		tnewline(1); /* always go to first col */
		break;
	case 'H': /* HTS -- Horizontal tab stop */
		term.tabs[term.c.x] = 1;
		break;
	case 'M': /* RI -- Reverse index */
		if (term.c.y == term.top) {
			tscrolldown(term.top, 1);
		} else {
			tmoveto(term.c.x, term.c.y-1);
		}
		break;
	case 'Z': /* DECID -- Identify Terminal */
		ttyreply(vtiden, strlen(vtiden));
		break;
	case 'c': /* RIS -- Reset to initial state */
		treset();
		#if CSI_22_23_PATCH
		xfreetitlestack();
		#endif // CSI_22_23_PATCH
		resettitle();
		xloadcols();
		xsetmode(0, MODE_HIDE);
		xsetmode(0, MODE_BRCKTPASTE);
		#if SCROLLBACK_PATCH && !REFLOW_PATCH
		if (!IS_SET(MODE_ALTSCREEN)) {
			term.scr = 0;
			term.histi = 0;
			term.histn = 0;
		}
		#endif // SCROLLBACK_PATCH
		break;
	case '=': /* DECPAM -- Application keypad */
		xsetmode(1, MODE_APPKEYPAD);
		break;
	case '>': /* DECPNM -- Normal keypad */
		xsetmode(0, MODE_APPKEYPAD);
		break;
	case '7': /* DECSC -- Save Cursor */
		tcursor(CURSOR_SAVE);
		break;
	case '8': /* DECRC -- Restore Cursor */
		tcursor(CURSOR_LOAD);
		break;
	case '\\': /* ST -- String Terminator */
		if (term.esc & ESC_STR_END) {
			strescseq.term = STR_TERM_ST;
			strhandle();
		}
		break;
	default:
		fprintf(stderr, "erresc: unknown sequence ESC 0x%02X '%c'\n",
			(uchar) ascii, isprint(ascii)? ascii:'.');
		break;
	}
	return 1;
}

/* Shared printable-character path. Parser ASCII fast dispatch and the full
 * control/UTF-8 path must keep exactly the same cursor and cell semantics. */
static void
tputglyph(Rune u, int width)
{
	Glyph *gp;

	#if REFLOW_PATCH
	/* selected() takes relative coordinates */
	if (selected(term.c.x, term.c.y + term.scr))
		selclear();
	#else
	if (selected(term.c.x, term.c.y))
		selclear();
	#endif // REFLOW_PATCH

	gp = &term.line[term.c.y][term.c.x];
	if (IS_SET(MODE_WRAP) && (term.c.state & CURSOR_WRAPNEXT)) {
		gp->mode |= ATTR_WRAP;
		tdirtcols(term.c.y, term.c.x, term.c.x + 1);
		tnewline(1);
		gp = &term.line[term.c.y][term.c.x];
	}

	if (IS_SET(MODE_INSERT) && term.c.x+width < term.col) {
		memmove(gp+width, gp, (term.col - term.c.x - width) * sizeof(Glyph));
		gp->mode &= ~ATTR_WIDE;
		tdirtcols(term.c.y, term.c.x, term.col);
	}

	if (term.c.x+width > term.col) {
		if (IS_SET(MODE_WRAP))
			tnewline(1);
		else
			tmoveto(term.col - width, term.c.y);
		gp = &term.line[term.c.y][term.c.x];
	}

	#if KITTY_GRAPHICS_PATCH
	if (u == KGR_PLACEHOLDER_CHAR) {
		tsetchar(KPH_PACK(0, 0, 0, 0), &term.c.attr, term.c.x, term.c.y);
		gp->mode |= ATTR_KITTY_PLACEHOLDER;
	} else {
		tsetchar(u, &term.c.attr, term.c.x, term.c.y);
	}
	#else
	tsetchar(u, &term.c.attr, term.c.x, term.c.y);
	#endif // KITTY_GRAPHICS_PATCH
	#if OSC133_PATCH
	term.c.attr.mode &= ~ATTR_FTCS_PROMPT;
	#endif // OSC133_PATCH
	term.lastc = u;

	if (width == 2) {
		tdirtcols(term.c.y, term.c.x, term.c.x + 3);
		gp->mode |= ATTR_WIDE;
		if (term.c.x+1 < term.col) {
			if ((gp[1].mode & ATTR_WIDE) && term.c.x+2 < term.col) {
				gp[2].u = ' ';
				gp[2].mode &= ~ATTR_WDUMMY;
			}
			gp[1].u = '\0';
			gp[1].mode = ATTR_WDUMMY;
		}
	}
	if (term.c.x+width < term.col) {
		tmoveto(term.c.x+width, term.c.y);
	} else {
		#if REFLOW_PATCH
		term.wrapcwidth[IS_SET(MODE_ALTSCREEN)] = width;
		#endif // REFLOW_PATCH
		term.c.state |= CURSOR_WRAPNEXT;
	}
}

/* Write a run that cannot wrap, translate characters, touch a selection or
 * repair wide cells. Stop before any of those cases and let tputglyph handle
 * it. This avoids repeating cursor/attribute/dirty bookkeeping per byte. */
static int
tputascii(const char *buf, int len)
{
	Glyph attr = term.c.attr;
	Glyph *dst;
	int n, limit;

	if (sel.ob.x != -1 || IS_SET(MODE_INSERT) || term.c.state ||
	    term.trantbl[term.charset] == CS_GRAPHIC0
	    #if OSC133_PATCH
	    || (attr.mode & ATTR_FTCS_PROMPT)
	    #endif
	   )
		return 0;
	limit = MIN(len, term.col - term.c.x - 1);
	if (limit <= 0)
		return 0;
	dst = &term.line[term.c.y][term.c.x];
	#if REFLOW_PATCH
	attr.mode |= ATTR_SET;
	#endif
	for (n = 0; n < limit && BETWEEN((uchar)buf[n], 0x20, 0x7e) &&
	     !(dst[n].mode & (ATTR_WIDE | ATTR_WDUMMY)); n++) {
		dst[n] = attr;
		dst[n].u = (uchar)buf[n];
	}
	if (n) {
		tdirtcols(term.c.y, term.c.x, term.c.x + n);
		term.c.x += n;
		term.lastc = (uchar)buf[n - 1];
	}
	return n;
}

void
tputc(Rune u)
{
	char c[UTF_SIZ];
	int control;
	int width, len;

	control = ISCONTROL(u);
	if (u < 127 || !IS_SET(MODE_UTF8))
	{
		c[0] = u;
		width = len = 1;
	} else {
		len = utf8encode(u, c);
		if (!control && (width = wcwidth(u)) == -1)
			width = 1;
	}

	if (IS_SET(MODE_PRINT))
		tprinter(c, len);

	/*
	 * STR sequence must be checked before anything else
	 * because it uses all following characters until it
	 * receives a ESC, a SUB, a ST or any other C1 control
	 * character.
	 */
	if (term.esc & ESC_STR) {
		if ((u == '\a' && strescseq.type != '_') || u == 030 || u == 032 || u == 033 ||
		   (!IS_SET(MODE_UTF8) && ISCONTROLC1(u))) {
			term.esc &= ~(ESC_START|ESC_STR);
			term.esc |= ESC_STR_END;
			goto check_control_code;
		}

		if (strescseq.len+len >= strescseq.siz) {
			#if KITTY_GRAPHICS_PATCH
			size_t max_str = (strescseq.type == '_')
				? (128u * 1024u * 1024u) : (4u * 1024u * 1024u);
			#else
			size_t max_str = 4u * 1024u * 1024u;
			#endif
			if (strescseq.len + len >= max_str)
				return;
			if (strescseq.siz > max_str / 2)
				strescseq.siz = max_str;
			else
				strescseq.siz *= 2;
			strescseq.buf = xrealloc(strescseq.buf, strescseq.siz);
		}

		memmove(&strescseq.buf[strescseq.len], c, len);
		strescseq.len += len;
		return;
	}

check_control_code:
	/*
	 * Actions of control codes must be performed as soon they arrive
	 * because they can be embedded inside a control sequence, and
	 * they must not cause conflicts with sequences.
	 */
	if (control) {
		/* in UTF-8 mode ignore handling C1 control characters */
		if (IS_SET(MODE_UTF8) && ISCONTROLC1(u))
			return;
		tcontrolcode(u);
		/*
		 * control codes are not shown ever
		 */
		if (!term.esc)
			term.lastc = 0;
		return;
	} else if (term.esc & ESC_START) {
		if (term.esc & ESC_CSI) {
			csiescseq.buf[csiescseq.len++] = u;
			if (BETWEEN(u, 0x40, 0x7E)
					|| csiescseq.len >= \
					sizeof(csiescseq.buf)-1) {
				term.esc = 0;
				csiparse();
				csihandle();
			}
			return;
		} else if (term.esc & ESC_UTF8) {
			tdefutf8(u);
		} else if (term.esc & ESC_ALTCHARSET) {
			tdeftran(u);
		} else if (term.esc & ESC_TEST) {
			tdectest(u);
		} else {
			if (!eschandle(u))
				return;
			/* sequence already finished */
		}
		term.esc = 0;
		/*
		 * All characters which form part of a sequence are not
		 * printed
		 */
		return;
	}

	#if KITTY_GRAPHICS_PATCH
	if (!control && width == 0) {
		int d = kgr_diacritic_to_num(u);
		if (d > 0) {
			int px = (term.c.state & CURSOR_WRAPNEXT) ? term.c.x : term.c.x - 1;
			if (px >= 0 && px < term.col &&
			    (term.line[term.c.y][px].mode & ATTR_KITTY_PLACEHOLDER)) {
				Glyph *pg = &term.line[term.c.y][px];
				uint32_t pr = KPH_ROW(pg->u);
				uint32_t pc = KPH_COL(pg->u);
				uint32_t pm = KPH_MSB(pg->u);
				uint32_t nd = KPH_NDIAC(pg->u);
				if (nd == 0) {
					pg->u = KPH_PACK(d, pc, pm, 1);
					tdirtcols(term.c.y, px, px + 1);
				} else if (nd == 1) {
					pg->u = KPH_PACK(pr, d, pm, 2);
					tdirtcols(term.c.y, px, px + 1);
				} else if (nd == 2) {
					pg->u = KPH_PACK(pr, pc, d, 3);
					tdirtcols(term.c.y, px, px + 1);
				}
				return;
			}
		}
	}
	#endif // KITTY_GRAPHICS_PATCH
	tputglyph(u, width);
}

int
twrite(const char *buf, int buflen, int show_ctrl)
{
	int charsize;
	Rune u;
	int n;

	#if SYNC_PATCH
	int su0 = su;
	twrite_aborted = 0;
	#endif // SYNC_PATCH

	for (n = 0; n < buflen; n += charsize) {
		#if KITTY_GRAPHICS_PATCH
		if ((term.esc & ESC_STR) && strescseq.type == '_' && !show_ctrl && !IS_SET(MODE_PRINT)) {
			size_t max_apc = MAX(kitty_graphics_max_bytes, 64u * 1024u * 1024u) * 2u;
			int k = n;
			while (k < buflen && BETWEEN((uchar)buf[k], 0x20, 0x7e))
				k++;
			if (k > n) {
				size_t chunk = (size_t)(k - n);
				if (strescseq.len < max_apc) {
					size_t copy = MIN(chunk, max_apc - strescseq.len);
					while (strescseq.len + copy >= strescseq.siz) {
						if (strescseq.siz > (SIZE_MAX - UTF_SIZ) / 2)
							break;
						strescseq.siz *= 2;
						strescseq.buf = xrealloc(strescseq.buf, strescseq.siz);
					}
					if (strescseq.len + copy < strescseq.siz) {
						memcpy(&strescseq.buf[strescseq.len], buf + n, copy);
						strescseq.len += copy;
					}
				}
				charsize = (int)chunk;
				continue;
			}
		}
		#endif // KITTY_GRAPHICS_PATCH
		u = (uchar)buf[n];
		charsize = 1;
		/* ASCII is already decoded in both UTF-8 and single-byte modes. */
		if (u >= 0x80 && IS_SET(MODE_UTF8)) {
			charsize = utf8decode(buf + n, &u, buflen - n);
			if (charsize == 0)
				break;
		}
		#if SYNC_PATCH
		if (su0 && !su) {
			twrite_aborted = 1;
			break;  // ESU - allow rendering before a new BSU
		}
		#endif // SYNC_PATCH
		/* Ordinary ASCII can share bookkeeping over a whole run. Any special
		 * cell or mode falls back to the full printable-character semantics. */
		if (BETWEEN(u, 0x20, 0x7e) && !term.esc && !IS_SET(MODE_PRINT)) {
			charsize = tputascii(buf + n, buflen - n);
			if (!charsize) {
				tputglyph(u, 1);
				charsize = 1;
			}
			continue;
		}
		if (show_ctrl && ISCONTROL(u)) {
			if (u & 0x80) {
				u &= 0x7f;
				tputc('^');
				tputc('[');
			} else if (u != '\n' && u != '\r' && u != '\t') {
				u ^= 0x40;
				tputc('^');
			}
		}
		tputc(u);
	}
	return n;
}

#if !REFLOW_PATCH
void
tresize(int col, int row)
{
	int i, j;
	#if COLUMNS_PATCH
	int tmp = col;
	int minrow, mincol;

	if (!term.maxcol)
		term.maxcol = term.col;
	col = MAX(col, term.maxcol);
	minrow = MIN(row, term.row);
	mincol = MIN(col, term.maxcol);
	#else
	int minrow = MIN(row, term.row);
	int mincol = MIN(col, term.col);
	#endif // COLUMNS_PATCH
	int *bp;

	#if KEYBOARDSELECT_PATCH
	if ( row < term.row  || col < term.col )
		toggle_winmode(trt_kbdselect(XKB_KEY_Escape, NULL, 0));
	#endif // KEYBOARDSELECT_PATCH

	if (col < 1 || row < 1) {
		fprintf(stderr,
		        "tresize: error resizing to %dx%d\n", col, row);
		return;
	}

	/* scroll both screens independently */
	if (row < term.row) {
		tcursor(CURSOR_SAVE);
		tsetscroll(0, term.row - 1);
		for (i = 0; i < 2; i++) {
			if (term.c.y >= row) {
				#if SCROLLBACK_PATCH
				tscrollup(0, term.c.y - row + 1, !IS_SET(MODE_ALTSCREEN));
				#else
				tscrollup(0, term.c.y - row + 1);
				#endif // SCROLLBACK_PATCH
			}
			for (j = row; j < term.row; j++)
				free(term.line[j]);
			tswapscreen();
			tcursor(CURSOR_LOAD);
		}
	}

	/* resize to new height */
	term.line = xrealloc(term.line, row * sizeof(Line));
	term.alt  = xrealloc(term.alt,  row * sizeof(Line));
	term.dirty = xrealloc(term.dirty, row * sizeof(*term.dirty));
	term.dirtycols = xrealloc(term.dirtycols, row * sizeof(*term.dirtycols));
	for (i = 0; i < row; i++)
		term.dirty[i] = DIRTY_FULL;
	term.tabs = xrealloc(term.tabs, col * sizeof(*term.tabs));

	#if SCROLLBACK_PATCH
	Glyph gc=(Glyph){.bg=term.c.attr.bg, .fg=term.c.attr.fg, .u=' ', .mode=0};
	for (i = 0; i < HISTSIZE; i++) {
		term.hist[i] = xrealloc(term.hist[i], col * sizeof(Glyph));
		for (j = mincol; j < col; j++)
			term.hist[i][j] = gc;
	}
	#endif // SCROLLBACK_PATCH

	/* resize each row to new width, zero-pad if needed */
	for (i = 0; i < minrow; i++) {
		term.line[i] = xrealloc(term.line[i], col * sizeof(Glyph));
		term.alt[i]  = xrealloc(term.alt[i],  col * sizeof(Glyph));
	}

	/* allocate any new rows */
	for (/* i = minrow */; i < row; i++) {
		term.line[i] = xmalloc(col * sizeof(Glyph));
		term.alt[i] = xmalloc(col * sizeof(Glyph));
	}
	#if COLUMNS_PATCH
	if (col > term.maxcol)
	#else
	if (col > term.col)
	#endif // COLUMNS_PATCH
	{
		#if COLUMNS_PATCH
		bp = term.tabs + term.maxcol;
		memset(bp, 0, sizeof(*term.tabs) * (col - term.maxcol));
		#else
		bp = term.tabs + term.col;
		memset(bp, 0, sizeof(*term.tabs) * (col - term.col));
		#endif // COLUMNS_PATCH

		while (--bp > term.tabs && !*bp)
			/* nothing */ ;
		for (bp += tabspaces; bp < term.tabs + col; bp += tabspaces)
			*bp = 1;
	}

	/* update terminal size */
	#if COLUMNS_PATCH
	term.col = tmp;
	term.maxcol = col;
	#else
	term.col = col;
	#endif // COLUMNS_PATCH
	term.row = row;

	/* reset scrolling region */
	tsetscroll(0, row-1);
	/* Clearing both screens (it makes dirty all lines) */
	for (i = 0; i < 2; i++) {
		tmoveto(term.c.x, term.c.y);  /* make use of the LIMIT in tmoveto */
		tcursor(CURSOR_SAVE);
		if (mincol < col && 0 < minrow) {
			tclearregion(mincol, 0, col - 1, minrow - 1);
		}
		if (0 < col && minrow < row) {
			tclearregion(0, minrow, col - 1, row - 1);
		}
		tswapscreen();
		tcursor(CURSOR_LOAD);
	}

	#if KITTY_GRAPHICS_PATCH
	for (i = 0; i < 2; i++) {
		kgr_resize_alt(col, row);
		tswapscreen();
	}
	#endif // KITTY_GRAPHICS_PATCH
	#if KITTY_MULTI_CURSOR_PATCH
	tmc_resize(col, row);
	#endif // KITTY_MULTI_CURSOR_PATCH
}
#endif // REFLOW_PATCH

void
resettitle(void)
{
	#if CSI_22_23_PATCH
	xsettitle(NULL, 0);
	#else
	xsettitle(NULL);
	#endif // CSI_22_23_PATCH
}

void
drawregion(int x1, int y1, int x2, int y2)
{
	int y;

	for (y = y1; y < y2; y++) {
		if (!term.dirty[y])
			continue;

		#if SCROLLBACK_PATCH || REFLOW_PATCH
		xdrawline(TLINE(y), x1, y, x2);
		#else
		xdrawline(term.line[y], x1, y, x2);
		#endif // SCROLLBACK_PATCH
		term.dirty[y] = 0;
	}
}

#include "patch/st_include.c"

void
draw(void)
{
	int cx = term.c.x, ocx = term.ocx, ocy = term.ocy;

	if (!xstartdraw())
		return;

	#if KITTY_GRAPHICS_PATCH
	kgr_mark_translucent_dirty();
	#endif // KITTY_GRAPHICS_PATCH

	/* adjust cursor position */
	LIMIT(term.ocx, 0, term.col-1);
	LIMIT(term.ocy, 0, term.row-1);
	if (term.ocx > 0 && (term.line[term.ocy][term.ocx].mode & ATTR_WDUMMY))
		term.ocx--;
	if (cx > 0 && (term.line[term.c.y][cx].mode & ATTR_WDUMMY))
		cx--;

	#if KITTY_GRAPHICS_PATCH
	{
		int layers = kgr_layer_mask();
		if (layers & (KGR_LAYER_BELOW_BG | KGR_LAYER_BELOW_TEXT)) {
			kgr_mark_layer_dirty(KGR_LAYER_BELOW_BG | KGR_LAYER_BELOW_TEXT);
			for (int y = 0; y < term.row; y++) {
				if (!term.dirty[y])
					continue;
				#if SCROLLBACK_PATCH || REFLOW_PATCH
				xdrawline_pass(TLINE(y), 0, y, term.col, PASS_BG_DEFAULT);
				#else
				xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_DEFAULT);
				#endif
			}
			if (layers & KGR_LAYER_BELOW_BG)
				xdrawkittyimages(KGR_LAYER_BELOW_BG);
			for (int y = 0; y < term.row; y++) {
				if (!term.dirty[y])
					continue;
				#if SCROLLBACK_PATCH || REFLOW_PATCH
				xdrawline_pass(TLINE(y), 0, y, term.col, PASS_BG_NONDEFAULT);
				#else
				xdrawline_pass(term.line[y], 0, y, term.col, PASS_BG_NONDEFAULT);
				#endif
			}
			if (layers & KGR_LAYER_BELOW_TEXT)
				xdrawkittyimages(KGR_LAYER_BELOW_TEXT);
			for (int y = 0; y < term.row; y++) {
				if (!term.dirty[y])
					continue;
				#if SCROLLBACK_PATCH || REFLOW_PATCH
				xdrawline_pass(TLINE(y), 0, y, term.col, PASS_FG);
				#else
				xdrawline_pass(term.line[y], 0, y, term.col, PASS_FG);
				#endif
				term.dirty[y] = 0;
			}
		} else {
			drawregion(0, 0, term.col, term.row);
		}
	}
	#else
	drawregion(0, 0, term.col, term.row);
	#endif // KITTY_GRAPHICS_PATCH

	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	if (!kbds_drawcursor())
	#elif REFLOW_PATCH || SCROLLBACK_PATCH
	if (term.scr == 0)
	#endif // SCROLLBACK_PATCH | REFLOW_PATCH | KEYBOARDSELECT_PATCH
	#if LIGATURES_PATCH
	xdrawcursor(cx, term.c.y, term.line[term.c.y][cx],
			term.ocx, term.ocy, term.line[term.ocy][term.ocx],
			term.line[term.ocy], term.col);
	#else
	xdrawcursor(cx, term.c.y, term.line[term.c.y][cx],
			term.ocx, term.ocy, term.line[term.ocy][term.ocx]);
	#endif // LIGATURES_PATCH
	#if KITTY_MULTI_CURSOR_PATCH
	xdrawmulticursors(cx, term.c.y);
	#endif // KITTY_MULTI_CURSOR_PATCH
	term.ocx = cx;
	term.ocy = term.c.y;
	xfinishdraw();
	if (ocx != term.ocx || ocy != term.ocy)
		xximspot(term.ocx, term.ocy);
}

void
redraw(void)
{
	tfulldirt();
	draw();
}
