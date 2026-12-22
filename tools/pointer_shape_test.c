/* Headless OSC 22 pointer shape test: real st.c parser, real wl.c shape
 * resolution and cursor mapping with Wayland requests captured by --wrap. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include "cursor-shape-v1-client-protocol.h"
#include "../st.c"

extern void test_pointer_enter(uint32_t serial);

static char out[65536];
static size_t outlen;
static int replypipe[2];
static void reset_out(void)
{
    outlen = 0; out[0] = 0;
    for (;;) {
        ssize_t r = read(replypipe[0], out + outlen, sizeof out - 1 - outlen);
        if (r > 0) { outlen += (size_t)r; out[outlen] = 0; continue; }
        break;
    }
    outlen = 0; out[0] = 0;
}
static void collect_out(void)
{
    for (;;) {
        ssize_t r = read(replypipe[0], out + outlen, sizeof out - 1 - outlen);
        if (r > 0) { outlen += (size_t)r; out[outlen] = 0; continue; }
        break;
    }
}

/* Wrap Wayland calls used by wlsetpointer. */
static int set_shape_calls, pointer_cursor_calls, last_wp_shape;
static const char *theme_queries[32];
static int theme_query_count;
static const char *theme_found, *theme_found_extra, *theme_selected;
static struct wl_cursor fake_cursor;
static struct wl_cursor_image fake_image = { .width = 24, .height = 24, .hotspot_x = 2, .hotspot_y = 3 };
static char fake_pointer_obj[1], fake_shape_obj[1], fake_buffer_storage[1];
#define fake_buffer (*(struct wl_buffer *)fake_buffer_storage)
static struct wl_cursor_image *fake_images[1];

struct wl_cursor *__wrap_wl_cursor_theme_get_cursor(struct wl_cursor_theme *t, const char *name)
{
    (void)t;
    assert(theme_query_count < 32);
    theme_queries[theme_query_count++] = name;
    if ((theme_found && strcmp(name, theme_found) == 0) ||
        (theme_found_extra && strcmp(name, theme_found_extra) == 0)) {
        theme_selected = name;
        fake_cursor.images = fake_images; fake_cursor.image_count = 1;
        fake_images[0] = &fake_image;
        return &fake_cursor;
    }
    return NULL;
}
struct wl_cursor_theme *__wrap_wl_cursor_theme_load(const char *name, int size, struct wl_shm *shm)
{ (void)name; (void)size; (void)shm; return (struct wl_cursor_theme *)&fake_cursor; }
struct wl_compositor *__wrap_wl_compositor_proxy;
struct wl_surface *__wrap_wl_compositor_create_surface(struct wl_compositor *c)
{ (void)c; return (struct wl_surface *)&fake_cursor; }
struct wl_buffer *__wrap_wl_cursor_image_get_buffer(struct wl_cursor_image *img)
{ (void)img; return &fake_buffer; }
/* Wayland generated protocol helpers are inline and call this marshal entry. */
uintptr_t __wrap_wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
        const struct wl_interface *iface, uint32_t version, uint32_t flags, ...)
{
    (void)proxy; (void)opcode; (void)version; (void)flags;
    va_list ap;
    va_start(ap, flags);
    if ((void *)proxy == (void *)fake_shape_obj) {
        (void)va_arg(ap, uint32_t); /* serial */
        last_wp_shape = (int)va_arg(ap, uint32_t);
        set_shape_calls++;
    } else if ((void *)proxy == (void *)fake_pointer_obj) {
        (void)va_arg(ap, uint32_t); /* serial */
        (void)va_arg(ap, struct wl_surface *);
        (void)va_arg(ap, int32_t);
        (void)va_arg(ap, int32_t);
        pointer_cursor_calls++;
    } else if ((void *)proxy == (void *)&fake_cursor) {
        /* cursor surface commit/damage/attach/scale */
    }
    va_end(ap);
    return 0;
}
void __wrap_wl_surface_set_buffer_scale(struct wl_surface *s, int32_t sc) { (void)s; (void)sc; }
void __wrap_wl_surface_attach(struct wl_surface *s, struct wl_buffer *b, int32_t x, int32_t y)
{ (void)s; (void)b; (void)x; (void)y; }
void __wrap_wl_surface_damage_buffer(struct wl_surface *s, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)s; (void)x; (void)y; (void)w; (void)h; }
void __wrap_wl_surface_damage(struct wl_surface *s, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)s; (void)x; (void)y; (void)w; (void)h; }
void __wrap_wl_surface_commit(struct wl_surface *s) { (void)s; }

static void feed(const char *fmt, ...)
{
    char buf[16384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    assert(n > 0 && n < (int)sizeof buf);
    for (int off = 0; off < n;) {
        int used = twrite(buf + off, n - off, 0);
        assert(used > 0); off += used;
    }
}
/* Send literal OSC 22 payload; names may contain arbitrary bytes. */
static void osc22(const char *value)
{
    reset_out();
    feed("\033]22;%s\033\\", value);
}
static void query(const char *q, const char *want)
{
    char cmd[512], expect[1024];
    snprintf(cmd, sizeof cmd, "?%s", q);
    snprintf(expect, sizeof expect, "\033]22;%s\033\\", want);
    osc22(cmd);
    collect_out();
    if (strcmp(out, expect)) {
        fprintf(stderr, "query %s: got '", q);
        for (size_t i = 0; i < outlen; i++) out[i] == 27 ? fputs("\\e", stderr) : fputc(out[i], stderr);
        fprintf(stderr, "' want '%s'\n", want);
        abort();
    }
}
static int eff(void) { return xw.pointershape; }
static int app(int idx) { return POINTER_APP_BASE + idx; }

int main(void)
{
    static int dirty[4];
    term.row = 4; term.col = 8; term.dirty = dirty;
    tnew(8, 4);
    assert(pipe(replypipe) == 0);
    int fl = fcntl(replypipe[0], F_GETFL);
    assert(fcntl(replypipe[0], F_SETFL, fl | O_NONBLOCK) == 0);
    cmdfd = replypipe[1];
    xw.pointershape = -1;
    xw.pointer = (struct wl_pointer *)fake_pointer_obj;
    xw.pointerserial = 7;
    xw.cshape = (struct wp_cursor_shape_device_v1 *)fake_shape_obj;
    xw.scale = 1.0;
    const char *variant = getenv("POINTER_TEST_VARIANT");
    if (variant && (!strcmp(variant, "customcursor") || !strcmp(variant, "legacycursor"))) {
        /* Unsupported local native names must preserve the old arrow fallback.
         * OSC 22 app shapes still use the full CSS mapping. */
        wlsetpointer(POINTER_TEXT);
        fprintf(stderr, "local native fallback: got %d, expected %d\n",
                last_wp_shape, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        assert(last_wp_shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        query("__default__,__grabbed__", "default,default");
        osc22("wait");
        assert(last_wp_shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT);
        osc22("=");
        assert(last_wp_shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        xw.cshape = NULL;
        xw.cursortheme = (struct wl_cursor_theme *)&fake_cursor;
        xw.cursorsurface = (struct wl_surface *)&fake_cursor;
        theme_found = !strcmp(variant, "customcursor") ? "text" : "wait";
        theme_query_count = 0;
        xw.pointershape = -1;
        wlsetpointer(POINTER_TEXT);
        assert(theme_selected && !strcmp(theme_selected, theme_found));
        query("__default__,__grabbed__", !strcmp(variant, "customcursor") ? "text,text" : "wait,wait");
        puts("PASS: legacy local native fallback, app CSS mapping, themed local fallback and queries");
        return 0;
    }
    wlsetpointer(POINTER_TEXT);
    assert(eff() == POINTER_TEXT && last_wp_shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);

    /* set/reset/push/pop/query semantics through the real parser. */
    osc22("pointer");
    assert(tpointerappshape() == POINTER_CSS_POINTER && eff() == app(POINTER_CSS_POINTER));
    assert(last_wp_shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    query("__current__,pointer,hand2,no-such,__default__,__grabbed__",
          "pointer,1,0,0,text,text");
    osc22("="); /* reset top to unspecified */
    assert(tpointerappshape() == -1 && eff() == POINTER_TEXT);
    query("__current__", "0");
    query("", "0");
    query("pointer,,wait,", "1,0,1,0");
    char overlong[130];
    memset(overlong, 'a', sizeof overlong - 1); overlong[sizeof overlong - 1] = 0;
    query(overlong, "0");
    osc22(overlong); assert(tpointerappshape() == -1);
    osc22(">wait,help,pointer");
    assert(tpointerappshape() == POINTER_CSS_POINTER && eff() == app(POINTER_CSS_POINTER));
    osc22("<,ignored");
    assert(tpointerappshape() == POINTER_CSS_HELP && eff() == app(POINTER_CSS_HELP));
    osc22("<"); assert(tpointerappshape() == POINTER_CSS_WAIT);
    osc22("<"); assert(tpointerappshape() == -1);
    osc22("<"); assert(tpointerappshape() == -1);
    osc22("=crosshair"); assert(tpointerappshape() == POINTER_CSS_CROSSHAIR);
    osc22("=no-such"); assert(tpointerappshape() == POINTER_CSS_CROSSHAIR); /* ignored */
    osc22(">no-such,cell");
    assert(tpointerappshape() == POINTER_CSS_CELL);

    /* All 30 CSS names + aliases (alias accepted on set, query is CSS only). */
    const char *css[] = { "alias","cell","copy","crosshair","default","e-resize","ew-resize","grab","grabbing","help","move","n-resize","ne-resize","nesw-resize","no-drop","not-allowed","ns-resize","nw-resize","nwse-resize","pointer","progress","s-resize","se-resize","sw-resize","text","vertical-text","w-resize","wait","zoom-in","zoom-out" };
    const char *als[] = { "left_ptr","xterm","ibeam","pointing_hand","hand2","hand","question_arrow","whats_this","clock","watch","half-busy","left_ptr_watch","tcross","plus","cross","fleur","pointer-move","right_side","top_right_corner","top_left_corner","top_side","bottom_right_corner","bottom_left_corner","bottom_side","left_side","sb_h_double_arrow","split_h","sb_v_double_arrow","split_v","size_bdiag","size-bdiag","size_fdiag","size-fdiag","zoom_in","zoom_out","dnd-link","dnd-copy","forbidden","crossed_circle","dnd-no-drop","openhand","hand1","closedhand","dnd-none","arrow","beam" };
    for (int i = 0; i < 30; i++) {
        char cmd[64];
        snprintf(cmd, sizeof cmd, "=%s", css[i]);
        osc22(cmd);
        assert(tpointerappshape() == i);
        query(css[i], "1");
        assert(eff() == app(i));
    }
    for (unsigned i = 0; i < sizeof(als)/sizeof(als[0]); i++) {
        char cmd[64]; snprintf(cmd, sizeof cmd, "=%s", als[i]);
        osc22(cmd);
        assert(tpointerappshape() >= 0);
        query(als[i], "0");
    }

    /* 16 entry overflow drops bottom. */
    tpointerresetstacks();
    for (int i = 0; i < 17; i++) {
        char cmd[64]; snprintf(cmd, sizeof cmd, ">%s", css[i % 30]);
        osc22(cmd);
    }
    assert(pointerstacks[0].count == 16);
    assert(pointerstacks[0].stack[0] == POINTER_CSS_CELL);
    assert(pointerstacks[0].stack[15] == POINTER_CSS_NS_RESIZE);

    /* malformed / unknown set ignored, empty push skipped. */
    tpointerresetstacks();
    osc22("=grab");
    osc22("=");
    osc22("=copy");
    osc22("=bogus");
    assert(tpointerappshape() == POINTER_CSS_COPY);
    osc22("pointer;wait"); /* semicolons are part of an invalid name */
    assert(tpointerappshape() == POINTER_CSS_COPY);
    query("pointer;wait", "0");
    osc22(">,");
    assert(tpointerappshape() == POINTER_CSS_COPY);
    osc22(">alias,,cell");
    assert(tpointerappshape() == POINTER_CSS_CELL);

    /* Main/alternate screen separate stacks; switch refreshes immediately. */
    tpointerresetstacks();
    osc22("=pointer");
    assert(eff() == app(POINTER_CSS_POINTER));
    feed("\033[?1049h"); /* alternate screen */
    assert(tisaltscr() && tpointerappshape() == -1 && eff() == POINTER_TEXT);
    osc22("=wait");
    assert(eff() == app(POINTER_CSS_WAIT));
    feed("\033[?1049l");
    assert(!tisaltscr() && tpointerappshape() == POINTER_CSS_POINTER && eff() == app(POINTER_CSS_POINTER));
    feed("\033[?1049h");
    assert(eff() == app(POINTER_CSS_WAIT));
    feed("\033[?1049l");

    /* RIS clears both stacks and refreshes. */
    feed("\033[?1049h"); osc22("=grab"); feed("\033[?1049l");
    osc22("=help");
    assert(pointerstacks[0].count && pointerstacks[1].count);
    feed("\033c");
    assert(pointerstacks[0].count == 0 && pointerstacks[1].count == 0 && eff() == POINTER_TEXT);

    /* Local URL LINK / HIDDEN priority and release to app shape. */
    osc22("=pointer");
    wlsetpointer(POINTER_LINK);
    assert(eff() == POINTER_LINK && last_wp_shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    wlsetpointer(POINTER_TEXT);
    assert(eff() == app(POINTER_CSS_POINTER));
    wlsetpointer(POINTER_HIDDEN);
    assert(eff() == POINTER_HIDDEN);
    int before = set_shape_calls;
    osc22("=help"); /* app update while hidden must stay hidden */
    assert(eff() == POINTER_HIDDEN && set_shape_calls == before);
    query("__current__", "help");
    /* pointer enter preserves hidden but applies app state after unhide */
    test_pointer_enter(9);
    assert(eff() == POINTER_HIDDEN);
    wlsetpointer(POINTER_TEXT);
    assert(eff() == app(POINTER_CSS_HELP));
    /* pointer enter re-applies app instead of forcing text */
    wlsetpointer(POINTER_TEXT);
    test_pointer_enter(10);
    assert(eff() == app(POINTER_CSS_HELP));
    /* mode change restores app (not text) */
    win.mode &= ~MODE_MOUSE;
    xsetmode(1, MODE_MOUSE);
    assert(eff() == app(POINTER_CSS_HELP));

    /* Check every native mapping, not merely the enum's numeric range. */
    static const uint32_t native_shapes[] = {
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT,
    };
    assert(LEN(native_shapes) == POINTER_CSS_COUNT);
    for (int i = 0; i < POINTER_CSS_COUNT; i++)
        assert(wlpointercshapemap(app(i)) == native_shapes[i]);
    assert(wlpointercshapemap(app(POINTER_CSS_TEXT)) == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    assert(wlpointercshapemap(app(POINTER_CSS_GRABBING)) == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING);

    /* Theme candidates for app CSS text and grabbing. */
    const char *names[8];
    int n = wlpointerthemecandidates(app(POINTER_CSS_TEXT), names, 8);
    assert(n > 0 && strcmp(names[0], "text") == 0);
    n = wlpointerthemecandidates(POINTER_TEXT, names, 8);
    assert(strcmp(names[0], "text") == 0);
    n = wlpointerthemecandidates(app(POINTER_CSS_GRABBING), names, 8);
    assert(strcmp(names[0], "grabbing") == 0);
    int has_default = 0;
    for (int i = 0; i < n; i++) if (!strcmp(names[i], "default")) has_default = 1;
    assert(has_default);
    assert(xpointerfallback(0) == POINTER_CSS_TEXT);
    assert(xpointerfallback(1) == POINTER_CSS_TEXT);
    query("__default__,__grabbed__", "text,text");

    /* Theme path: missing requested cursor falls back to default, not stale. */
    xw.cshape = NULL;
    xw.cursortheme = (struct wl_cursor_theme *)&fake_cursor;
    xw.cursorsurface = (struct wl_surface *)&fake_cursor;
    theme_found = "default";
    theme_query_count = 0;
    xw.pointershape = -1;
    wlsetpointer(app(POINTER_CSS_WAIT));
    assert(theme_query_count >= 2 && strcmp(theme_queries[theme_query_count-1], "default") == 0);
    /* App CSS text theme query starts with text, never config name. */
    theme_query_count = 0; theme_found = "text"; xw.pointershape = -1;
    wlsetpointer(app(POINTER_CSS_TEXT));
    assert(theme_query_count == 1 && strcmp(theme_queries[0], "text") == 0);

    /* App pointing-hand aliases must not resolve to hand1 (grab/openhand). */
    theme_found = "hand"; theme_found_extra = NULL; theme_selected = NULL;
    theme_query_count = 0; xw.pointershape = -1;
    wlsetpointer(app(POINTER_CSS_POINTER));
    fprintf(stderr, "app pointer with hand-only theme: got %s, expected hand\n",
            theme_selected ? theme_selected : "(missing)");
    assert(theme_selected && strcmp(theme_selected, "hand") == 0);
    theme_found = "hand1"; theme_found_extra = "default"; theme_selected = NULL;
    theme_query_count = 0; xw.pointershape = -1;
    wlsetpointer(app(POINTER_CSS_POINTER));
    assert(theme_selected && strcmp(theme_selected, "default") == 0);
    theme_found_extra = NULL;
    /* Preserve the pre-existing local URL fallback, independently of app CSS. */
    theme_selected = NULL; theme_query_count = 0; xw.pointershape = -1;
    wlsetpointer(POINTER_LINK);
    assert(theme_selected && strcmp(theme_selected, "hand1") == 0);

    /* xpointerreset is equivalent refresh after stacks cleared. */
    xw.cshape = (struct wp_cursor_shape_device_v1 *)fake_shape_obj;
    tpointerresetstacks(); wlsetpointer(POINTER_TEXT); xpointerreset();
    assert(eff() == POINTER_TEXT);
    wlsetpointer(POINTER_HIDDEN); xw.pointerisvisible = 0;
    xpointerrefresh();
    assert(eff() == POINTER_HIDDEN && xw.pointerisvisible == 0);
    xpointerreset();
    assert(eff() == POINTER_HIDDEN && xw.pointerisvisible == 0);
    wlsetpointer(POINTER_TEXT); xw.pointerisvisible = 1;

    /* >2048 byte query reply must not truncate. */
    {
        char big[16384], want[16384];
        size_t bl = 0, wl = 0;
        for (int i = 0; i < 1100; i++) {
            memcpy(big + bl, i ? ",wait" : "wait", i ? 5 : 4);
            bl += i ? 5 : 4;
            memcpy(want + wl, i ? ",1" : "1", i ? 2 : 1);
            wl += i ? 2 : 1;
        }
        big[bl] = want[wl] = 0;
        assert(bl > 2048 && wl > 1024);
        char expect[16384];
        snprintf(expect, sizeof expect, "\033]22;%s\033\\", want);
        static char cmd[16384];
        snprintf(cmd, sizeof cmd, "?%s", big);
        osc22(cmd);
        collect_out();
        assert(strcmp(out, expect) == 0 && outlen > 2048);
    }

    puts("PASS: OSC22 parser, 30 CSS+aliases, stack/RIS/screen, local overrides, native/theme mapping");
    return 0;
}
