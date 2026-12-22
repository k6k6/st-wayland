/* See LICENSE for license details. */

#include <stdint.h>
#include <time.h>
#include <sys/types.h>
#include <xkbcommon/xkbcommon.h>
#include "patch/vec.h"
#include <fontconfig/fontconfig.h>
#include "patches.h"
#include <fcft/fcft.h>

/* forward declarations of wayland types used in XWindow */
struct wl_display;
struct wl_registry;
struct wl_compositor;
struct wl_shm;
struct wl_seat;
struct wl_keyboard;
struct wl_pointer;
struct wl_surface;
struct wl_callback;
struct wl_data_device_manager;
struct wl_data_device;
struct wl_data_source;
struct wl_data_offer;
struct wl_cursor_theme;
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;
struct zxdg_decoration_manager_v1;
struct zxdg_toplevel_decoration_v1;
struct zwp_primary_selection_device_manager_v1;
struct zwp_primary_selection_device_v1;
struct zwp_primary_selection_source_v1;
struct zwp_primary_selection_offer_v1;
struct wp_viewporter;
struct wp_viewport;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_cursor_shape_manager_v1;
struct wp_cursor_shape_device_v1;
struct xdg_system_bell_v1;

/*
 * Keysyms come from xkbcommon (XKB_KEY_* has the same values as X11 XK_*).
 * Modifier and button masks keep the X11 names/values so that config.h and
 * patches remain readable.
 */
typedef xkb_keysym_t KeySym;

enum modifier_mask {
	ShiftMask   = 1 << 0,
	LockMask    = 1 << 1,
	ControlMask = 1 << 2,
	Mod1Mask    = 1 << 3, /* Alt */
	Mod2Mask    = 1 << 4, /* NumLock */
	Mod3Mask    = 1 << 5,
	Mod4Mask    = 1 << 6, /* Super/Logo */
	Mod5Mask    = 1 << 7,
	Button1Mask = 1 << 8,
	Button2Mask = 1 << 9,
	Button3Mask = 1 << 10,
	Button4Mask = 1 << 11,
	Button5Mask = 1 << 12,
};

enum mouse_button {
	Button1 = 1,
	Button2 = 2,
	Button3 = 3,
	Button4 = 4,
	Button5 = 5,
};

/* macros */
#define MIN(a, b)		((a) < (b) ? (a) : (b))
#define MAX(a, b)		((a) < (b) ? (b) : (a))
#define LEN(a)			(sizeof(a) / sizeof(a)[0])
#define BETWEEN(x, a, b)	((a) <= (x) && (x) <= (b))
#define DIVCEIL(n, d)		(((n) + ((d) - 1)) / (d))
#define DEFAULT(a, b)		(a) = (a) ? (a) : (b)
#define LIMIT(x, a, b)		(x) = (x) < (a) ? (a) : (x) > (b) ? (b) : (x)
#if UNDERCURL_PATCH
#define ATTRCMP_UL(a, b)	((((a).mode | (b).mode) & ATTR_UNDERLINE) && (a).ul != (b).ul)
#else
#define ATTRCMP_UL(a, b)	0
#endif // UNDERCURL_PATCH
#if LIGATURES_PATCH
#define ATTRCMP(a, b)		(((a).mode & (~ATTR_WRAP) & (~ATTR_LIGA)) != ((b).mode & (~ATTR_WRAP) & (~ATTR_LIGA)) || \
				(a).fg != (b).fg || \
				(a).bg != (b).bg || \
				ATTRCMP_UL(a, b))
#else
#define ATTRCMP(a, b)		((a).mode != (b).mode || (a).fg != (b).fg || \
				(a).bg != (b).bg || ATTRCMP_UL(a, b))
#endif // LIGATURES_PATCH
#define TIMEDIFF(t1, t2)	((t1.tv_sec-t2.tv_sec)*1000 + \
				(t1.tv_nsec-t2.tv_nsec)/1E6)
#define MODBIT(x, set, bit)	((set) ? ((x) |= (bit)) : ((x) &= ~(bit)))

#define TRUECOLOR(r,g,b)	(1 << 24 | (r) << 16 | (g) << 8 | (b))
#define IS_TRUECOL(x)		(1 << 24 & (x))
#if SCROLLBACK_PATCH || REFLOW_PATCH
#define HISTSIZE      2000
#endif // SCROLLBACK_PATCH | REFLOW_PATCH

#if DRAG_AND_DROP_PATCH
#define HEX_TO_INT(c)		((c) >= '0' && (c) <= '9' ? (c) - '0' : \
				(c) >= 'a' && (c) <= 'f' ? (c) - 'a' + 10 : \
				(c) >= 'A' && (c) <= 'F' ? (c) - 'A' + 10 : -1)
#endif // DRAG_AND_DROP_PATCH

enum glyph_attribute {
	ATTR_NULL           = 0,
	ATTR_SET            = 1 << 0,
	ATTR_BOLD           = 1 << 1,
	ATTR_FAINT          = 1 << 2,
	ATTR_ITALIC         = 1 << 3,
	ATTR_UNDERLINE      = 1 << 4,
	ATTR_BLINK          = 1 << 5,
	ATTR_REVERSE        = 1 << 6,
	ATTR_INVISIBLE      = 1 << 7,
	ATTR_STRUCK         = 1 << 8,
	ATTR_WRAP           = 1 << 9,
	ATTR_WIDE           = 1 << 10,
	ATTR_WDUMMY         = 1 << 11,
	#if SELECTION_COLORS_PATCH
	ATTR_SELECTED       = 1 << 12,
	#endif // SELECTION_COLORS_PATCH | REFLOW_PATCH
	#if BOXDRAW_PATCH
	ATTR_BOXDRAW        = 1 << 13,
	#endif // BOXDRAW_PATCH
	#if UNDERCURL_PATCH
	ATTR_DIRTYUNDERLINE = 1 << 14,
	#endif // UNDERCURL_PATCH
	#if LIGATURES_PATCH
	ATTR_LIGA           = 1 << 15,
	#endif // LIGATURES_PATCH
	#if KITTY_GRAPHICS_PATCH
	ATTR_KITTY_PLACEHOLDER = 1 << 16,
	#endif // KITTY_GRAPHICS_PATCH
	#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
	ATTR_HIGHLIGHT      = 1 << 17,
	#endif // KEYBOARDSELECT_PATCH
	ATTR_BOLD_FAINT = ATTR_BOLD | ATTR_FAINT,
	#if OSC133_PATCH
	ATTR_FTCS_PROMPT    = 1 << 18,  /* OSC 133 ; A ST */
	#endif // OSC133_PATCH
};

#if KITTY_GRAPHICS_PATCH
#define KGR_PLACEHOLDER_CHAR 0x10EEEEu
/* Pack up to 3 Kitty row/col/id-MSB diacritics into the 32-bit Glyph.u field:
 * 9b row (0=unset, 1..297), 9b col (0=unset, 1..297),
 * 9b id_msb (0=unset, 1..256), 2b ndiac (0..3) = 29 bits. Keeps Glyph at 20B. */
#define KPH_PACK(row, col, msb, ndiac) \
	(((uint32_t)(row) & 0x1ffu) | (((uint32_t)(col) & 0x1ffu) << 9) | \
	 (((uint32_t)(msb) & 0x1ffu) << 18) | (((uint32_t)(ndiac) & 0x3u) << 27))
#define KPH_ROW(u)   ((u) & 0x1ffu)
#define KPH_COL(u)   (((u) >> 9) & 0x1ffu)
#define KPH_MSB(u)   (((u) >> 18) & 0x1ffu)
#define KPH_NDIAC(u) (((u) >> 27) & 0x3u)

typedef struct KittyGraphics KittyGraphics;
#endif // KITTY_GRAPHICS_PATCH

#if WIDE_GLYPHS_PATCH
enum drawing_mode {
	DRAW_NONE = 0,
	DRAW_BG   = 1 << 0,
	DRAW_FG   = 1 << 1,
};
#endif // WIDE_GLYPHS_PATCH

/* Used to control which screen(s) keybindings and mouse shortcuts apply to. */
enum screen {
	S_PRI = -1, /* primary screen */
	S_ALL = 0,  /* both primary and alt screen */
	S_ALT = 1   /* alternate screen */
};

enum selection_mode {
	SEL_IDLE = 0,
	SEL_EMPTY = 1,
	SEL_READY = 2
};

enum selection_type {
	SEL_REGULAR = 1,
	SEL_RECTANGULAR = 2
};

enum selection_snap {
	SNAP_WORD = 1,
	SNAP_LINE = 2
};

typedef unsigned char uchar;
typedef unsigned int uint;
typedef unsigned long ulong;
typedef unsigned short ushort;

typedef uint_least32_t Rune;

/* colour with 16 bit channels (mirrors XRenderColor/XftColor layout) */
typedef struct {
	unsigned short red;
	unsigned short green;
	unsigned short blue;
	unsigned short alpha;
} RenderColor;

typedef struct {
	RenderColor color;
	unsigned long pixel; /* 0xAARRGGBB */
} Color;

typedef struct {
	const struct fcft_glyph *imageglyph;
	unsigned int glyph;
	float x;
	float y;
} GlyphFontSpec;

#define Glyph Glyph_
typedef struct {
	Rune u;           /* character code */
	uint32_t mode;    /* attribute flags */
	uint32_t fg;      /* foreground  */
	uint32_t bg;      /* background  */
	#if UNDERCURL_PATCH
	/*
	 * Underline style and colour packed in one word (keeps Glyph at 20
	 * bytes instead of 32 - this struct is what the scrollback is made of):
	 *   bits 28-31  colour type: UC_NONE / UC_INDEX / UC_RGB
	 *   bits 24-27  style + 1   (0 = unset, i.e. style -1)
	 *   bits  0-23  r<<16|g<<8|b, or the palette index for UC_INDEX
	 */
	uint32_t ul;
	#endif // UNDERCURL_PATCH
} Glyph;

#if UNDERCURL_PATCH
enum { UC_NONE = 0, UC_INDEX = 1, UC_RGB = 2 };
#define UL_STYLE(ul)     ((int)(((ul) >> 24) & 0xf) - 1)
#define UL_CTYPE(ul)     (((ul) >> 28) & 0xf)
#define UL_RGB(ul)       ((ul) & 0xffffff)
#define UL_SET_STYLE(ul, s) ((ul) = ((ul) & ~0x0f000000u) | ((uint32_t)(((s) + 1) & 0xf) << 24))
#define UL_SET_COLOR(ul, type, v) ((ul) = ((ul) & 0x0f000000u) | ((uint32_t)(type) << 28) | ((uint32_t)(v) & 0xffffff))
#endif // UNDERCURL_PATCH

typedef Glyph *Line;

#if LIGATURES_PATCH
typedef struct {
	int ox;
	int charlen;
	int numspecs;
	Glyph base;
} GlyphFontSeq;
#endif // LIGATURES_PATCH

typedef struct {
	Glyph attr; /* current char attributes */
	int x;
	int y;
	char state;
} TCursor;

/* Rows top..bot of the view moved up by n (down if negative) since the last frame */
typedef struct {
	int top, bot, n;
} RowScroll;

enum { DIRTY_NONE, DIRTY_FULL, DIRTY_PARTIAL };
typedef struct {
	int left, right; /* half-open source-column range */
} DirtyRange;

/* Internal representation of the screen */
typedef struct {
	int row;      /* nb row */
	int col;      /* nb col */
	#if COLUMNS_PATCH
	int maxcol;
	#endif // COLUMNS_PATCH
	Line *line;   /* screen */
	Line *alt;    /* alternate screen */
	#if REFLOW_PATCH
	Line hist[HISTSIZE]; /* repeated trailing cells are stored once */
	int histlen[HISTSIZE]; /* stored cells; negative means expanded for access */
	int histcols[HISTSIZE]; /* logical width, also during reflow/alt-screen resize */
	int histi;           /* history index */
	int histf;           /* nb history available */
	int scr;             /* scroll back */
	int wrapcwidth[2];   /* used in updating WRAPNEXT when resizing */
	RowScroll scrolls[4]; /* painted rows to move instead of redrawing */
	int nscrolls;
	#elif SCROLLBACK_PATCH
	Line hist[HISTSIZE]; /* history buffer */
	int histi;    /* history index */
	int histn;    /* number of history entries */
	int scr;      /* scroll back */
	#endif // SCROLLBACK_PATCH | REFLOW_PATCH
	int *dirty;   /* 0 clean, 1 full/unknown, 2 has a reliable column range */
	DirtyRange *dirtycols; /* indexed by visible row, like dirty */
	TCursor c;    /* cursor */
	int ocx;      /* old cursor col */
	int ocy;      /* old cursor row */
	int top;      /* top    scroll limit */
	int bot;      /* bottom scroll limit */
	int mode;     /* terminal mode flags */
	int esc;      /* escape state flags */
	char trantbl[4]; /* charset table translation */
	int charset;  /* current charset */
	int icharset; /* selected charset for sequence */
	int *tabs;
	#if KITTY_GRAPHICS_PATCH
	KittyGraphics *kgr;     /* kitty graphics state for active screen */
	KittyGraphics *kgr_alt; /* kitty graphics state for alternate screen */
	#endif // KITTY_GRAPHICS_PATCH
	Rune lastc;   /* last printed char outside of sequence, 0 if control */
	#if OSC7_PATCH
	char* cwd;    /* current working directory */
	#endif // OSC7_PATCH
} Term;

typedef union {
	int i;
	uint ui;
	float f;
	const void *v;
	const char *s;
} Arg;

/* Purely graphic info */
typedef struct {
	int tw, th; /* tty width and height */
	int w, h; /* window width and height */
	#if BACKGROUND_IMAGE_PATCH
	int x, y; /* window location */
	#endif // BACKGROUND_IMAGE_PATCH
	#if ANYSIZE_PATCH
	int hborderpx, vborderpx;
	#endif // ANYSIZE_PATCH
	int ch; /* char height */
	int cw; /* char width  */
	#if VERTCENTER_PATCH
	int cyo; /* char y offset */
	#endif // VERTCENTER_PATCH
	int mode; /* window state/mode flags */
	int cursor; /* cursor style */
} TermWindow;

/* pointer (mouse cursor) shapes */
enum pointer_shape {
	POINTER_DEFAULT,
	POINTER_TEXT,
	POINTER_LINK,
	POINTER_HIDDEN,
	POINTER_APP_BASE = 100,
};

/* OSC 22 CSS pointer shapes, in the order defined by kitty */
enum pointer_css_shape {
	POINTER_CSS_ALIAS = 0,
	POINTER_CSS_CELL,
	POINTER_CSS_COPY,
	POINTER_CSS_CROSSHAIR,
	POINTER_CSS_DEFAULT,
	POINTER_CSS_E_RESIZE,
	POINTER_CSS_EW_RESIZE,
	POINTER_CSS_GRAB,
	POINTER_CSS_GRABBING,
	POINTER_CSS_HELP,
	POINTER_CSS_MOVE,
	POINTER_CSS_N_RESIZE,
	POINTER_CSS_NE_RESIZE,
	POINTER_CSS_NESW_RESIZE,
	POINTER_CSS_NO_DROP,
	POINTER_CSS_NOT_ALLOWED,
	POINTER_CSS_NS_RESIZE,
	POINTER_CSS_NW_RESIZE,
	POINTER_CSS_NWSE_RESIZE,
	POINTER_CSS_POINTER,
	POINTER_CSS_PROGRESS,
	POINTER_CSS_S_RESIZE,
	POINTER_CSS_SE_RESIZE,
	POINTER_CSS_SW_RESIZE,
	POINTER_CSS_TEXT,
	POINTER_CSS_VERTICAL_TEXT,
	POINTER_CSS_W_RESIZE,
	POINTER_CSS_WAIT,
	POINTER_CSS_ZOOM_IN,
	POINTER_CSS_ZOOM_OUT,
	POINTER_CSS_COUNT,
};

typedef struct {
	/* wayland globals */
	struct wl_display *dpy;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct wl_keyboard *keyboard;
	struct wl_pointer *pointer;
	struct wl_data_device_manager *datadevmgr;
	struct wl_data_device *datadev;
	struct zwp_primary_selection_device_manager_v1 *primselmgr;
	struct zwp_primary_selection_device_v1 *primseldev;
	struct xdg_wm_base *wmbase;
	struct zxdg_decoration_manager_v1 *decomgr;
	struct wp_viewporter *viewporter;
	struct wp_fractional_scale_manager_v1 *fracmgr;
	struct wp_cursor_shape_manager_v1 *cshapemgr;
	struct xdg_system_bell_v1 *bell;
	struct zwp_text_input_manager_v3 *timgr;
	struct zwp_text_input_v3 *textinput;
	/* window objects */
	struct wl_surface *win;
	struct xdg_surface *xdgsurface;
	struct xdg_toplevel *toplevel;
	struct zxdg_toplevel_decoration_v1 *deco;
	struct wp_viewport *viewport;
	struct wp_fractional_scale_v1 *fracscale;
	struct wl_callback *frame;
	/* pointer */
	struct wp_cursor_shape_device_v1 *cshape;
	struct wl_cursor_theme *cursortheme;
	struct wl_surface *cursorsurface;
	int pointershape;
	int pointerisvisible;
	uint32_t pointerserial;
	int ptrx, ptry;   /* last pointer position in buffer pixels */
	/* keyboard */
	struct xkb_context *xkbctx;
	struct xkb_keymap *keymap;
	struct xkb_state *xkbstate;
	uint32_t serial;  /* last input serial */
	/* rendering */
	VecContext *draw;
	pixman_image_t *pix; /* non-owning view of the current wl_shm buffer */
	GlyphFontSpec *specbuf; /* font spec buffer used for rendering */
	#if LIGATURES_PATCH
	GlyphFontSeq *specseq;
	#endif // LIGATURES_PATCH
	double scale;     /* output scale factor (buffer px per logical px) */
	int lw, lh;       /* logical (surface) size */
	int configured;   /* first xdg configure received */
	int isfixed;      /* is fixed geometry? */
	int l, t;         /* left and top offset (unused on wayland) */
	int gm;           /* geometry mask */
} XWindow;

typedef struct SelectionSnapshot SelectionSnapshot;

typedef struct {
	/* Borrowed, read-only views for selection consumers in patches. */
	char *primary, *clipboard;
	SelectionSnapshot *primary_snapshot, *clipboard_snapshot;
	struct timespec tclick1;
	struct timespec tclick2;
	struct wl_data_source *clipsource;
	struct zwp_primary_selection_source_v1 *primsource;
	struct wl_data_offer *clipoffer;
	struct zwp_primary_selection_offer_v1 *primoffer;
	int clipoffer_ok, primoffer_ok; /* offer has a text mime type */
} XSelection;

/* types used in config.h */
typedef struct {
	uint mod;
	KeySym keysym;
	void (*func)(const Arg *);
	const Arg arg;
	int screen;
} Shortcut;

typedef struct {
	uint mod;
	uint button;
	void (*func)(const Arg *);
	const Arg arg;
	uint release;
	int screen;
} MouseShortcut;

typedef struct {
	KeySym k;
	uint mask;
	char *s;
	/* three-valued logic variables: 0 indifferent, 1 on, -1 off */
	signed char appkey;    /* application keypad */
	signed char appcursor; /* application cursor */
} Key;

/* Font structure */
#define Font Font_
typedef struct {
	int height;
	int width;
	int ascent;
	int descent;
	int badslant;
	int badweight;
	short lbearing;
	short rbearing;
	struct fcft_font *match;
	char **names;
	size_t nfonts;
	FcPattern *pattern;
} Font;

/* Drawing Context */
typedef struct {
	Color *col;
	size_t collen;
	Font font, bfont, ifont, ibfont;
} DC;

void die(const char *, ...);
void redraw(void);
void draw(void);
void drawregion(int, int, int, int);
void tfulldirt(void);
#if REFLOW_PATCH
Line thistline(int);
void thistcompact(void);
#endif

void printscreen(const Arg *);
void printsel(const Arg *);
void sendbreak(const Arg *);
void toggleprinter(const Arg *);

int tattrset(int);
int tisaltscr(void);
int tpointerappshape(void);
void tpointerresetstacks(void);
int tpointercssfromname(const char *, int);
const char *tpointercssname(int);
#if KITTY_KEYBOARD_PATCH
int tkittykbdflags(void);
#endif // KITTY_KEYBOARD_PATCH
#if KITTY_MULTI_CURSOR_PATCH
enum mc_shape {
	MC_NONE      = 0,
	MC_BLOCK     = 1,
	MC_BEAM      = 2,
	MC_UNDERLINE = 3,
	MC_FOLLOW    = 29,
};
enum mc_color_space {
	MC_COLOR_UNSET   = 0,
	MC_COLOR_SPECIAL = 1,
	MC_COLOR_RGB     = 2,
	MC_COLOR_INDEX   = 5,
};
typedef struct {
	uint8_t space;
	uint8_t r, g, b;
	uint8_t idx;
} MultiCursorColor;
int tmc_has_cursors(void);
uint32_t tmc_generation(void);
void tmc_dirty_rows(void);
int tmc_row_has_cursors(int y);
uint8_t tmc_cell_shape(int x, int y);
MultiCursorColor tmc_text_color(void);
MultiCursorColor tmc_cursor_color(void);
#endif // KITTY_MULTI_CURSOR_PATCH
void tnew(int, int);
void tresize(int, int);
void tsetdirtattr(int);
void tsetdirtcols(int, int, int);
void ttyhangup(void);
int ttynew(const char *, char *, const char *, char **);
size_t ttyread(void);
void ttyresize(int, int);
void ttyreply(const char *, size_t);
void ttywrite(const char *, size_t, int);

void resettitle(void);

void selclear(void);
void selinit(void);
void selremove(void);
void selstart(int, int, int);
void selextend(int, int, int, int);
int selected(int, int);
char *getsel(void);

size_t utf8encode(Rune, char *);

void *xmalloc(size_t);
void *xrealloc(void *, size_t);
char *xstrdup(const char *);

int xgetcolor(int x, unsigned char *r, unsigned char *g, unsigned char *b);

#if BOXDRAW_PATCH
int isboxdraw(Rune);
ushort boxdrawindex(const Glyph *);
void boxdraw_xinit(VecContext *);
void drawboxes(int, int, int, int, Color *, Color *, const GlyphFontSpec *, int);
#endif // BOXDRAW_PATCH

/* config.h globals */
extern char *utmp;
extern char *scroll;
extern char *stty_args;
extern char *vtiden;
extern wchar_t *worddelimiters;
#if KEYBOARDSELECT_PATCH && REFLOW_PATCH
extern wchar_t *kbds_sdelim;
extern wchar_t *kbds_ldelim;
#endif // KEYBOARDSELECT_PATCH
extern int allowaltscreen;
extern int allowwindowops;
extern char *termname;
extern unsigned int tabspaces;
extern unsigned int defaultfg;
extern unsigned int defaultbg;
extern unsigned int defaultcs;
#if EXTERNALPIPE_PATCH
extern int extpipeactive;
#endif // EXTERNALPIPE_PATCH

#if BOXDRAW_PATCH
extern const int boxdraw, boxdraw_bold, boxdraw_braille;
extern const int boxdraw_branch;
#endif // BOXDRAW_PATCH
#if ALPHA_PATCH
extern float alpha;
#if ALPHA_FOCUS_HIGHLIGHT_PATCH
extern float alphaUnfocused;
#endif // ALPHA_FOCUS_HIGHLIGHT_PATCH
#endif // ALPHA_PATCH

#if KITTY_GRAPHICS_PATCH
extern size_t kitty_graphics_max_bytes;
#endif // KITTY_GRAPHICS_PATCH
extern DC dc;
extern XWindow xw;
extern XSelection xsel;
extern TermWindow win;
extern Term term;
