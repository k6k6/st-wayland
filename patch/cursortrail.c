/* See LICENSE for license details.
 * Software cursor trail rendered as a segmented path ribbon with a head-to-tail
 * linear alpha gradient and tail tapering. Consecutive collinear forward moves
 * coalesce, interior bends use miter/bevel joins instead of a global convex
 * hull, and the live cursor rectangle is masked out.
 * Included only by wl.c, not the retained X11 backend.
 */
#define TRAIL_MAX_NODES 16
#define TRAIL_MAX_RENDER (TRAIL_MAX_NODES + 1)
#define TRAIL_TAPER_FRAC 0.30

typedef struct { double x, y; } TrailPoint;
typedef struct { double x, y, w, h; } TrailNode;

static struct {
	TrailNode nodes[TRAIL_MAX_NODES];
	TrailPoint target[4];
	struct timespec moved, updated;
	Color color;
	Line *screen;
	int count;
	int valid, active, seen, painted;
	int cx, cy, cw, ch, style, wide, keyboard;
	int x1, y1, x2, y2;
} trail;

static void
trailreset(void)
{
	/* Keep the painted bounds until a successful frame can erase them. */
	trail.valid = trail.active = trail.count = 0;
}

/* Reasons to forget the recorded cursor outright: it is not drawn at all, or
 * its cell no longer marks the same place. MODE_HIDE is deliberately absent:
 * it is a per-frame decision, not a state change. TUIs such as Neovim bracket
 * almost every redraw with "\033[?25l ... \033[?25h", so a frame that lands
 * inside such a bracket must keep the position the next visible frame has to
 * animate from - forgetting it turns the jump into a snap. */
static int
trailgone(void)
{
	if (!cursortrail || !IS_SET(MODE_VISIBLE) || !IS_SET(MODE_FOCUSED) ||
	    ime.preedit || win.cursor > 6)
		return 1;
	#if SCROLLBACK_PATCH || REFLOW_PATCH
	if (term.scr)
		return 1;
	#endif
	#if BLINKING_CURSOR_PATCH
	if (IS_SET(MODE_BLINK) && (win.cursor == 0 || win.cursor == 1 ||
	    win.cursor == 3 || win.cursor == 5))
		return 1;
	#endif
	return 0;
}

/* May the trail be painted in this frame? */
static int
trailvisible(void)
{
	return !trailgone() && !IS_SET(MODE_HIDE);
}

static int
trailneedsframe(void)
{
	return IS_SET(MODE_VISIBLE) &&
		(trail.painted || (trail.active && !IS_SET(MODE_HIDE)));
}

static void
trailprepare(void)
{
	int top, y1, y2, y, row;

	/* Called only AFTER startframe succeeds. Thus animation-only dirty bits
	 * can never leak into tty parsing (notably graphics pruning) while waiting
	 * for a free buffer. The ordinary row redraw restores ligatures too. */
	trail.seen = 0;
	if (trailgone())
		trailreset();
	if (!trail.painted || !term.dirty || term.row <= 0 || win.ch <= 0)
		return;
	#if ANYSIZE_PATCH
	top = win.vborderpx;
	#else
	top = borderpx;
	#endif
	y1 = MAX(0, (trail.y1 - top) / win.ch);
	y2 = MIN(term.row - 1, (trail.y2 - 1 - top) / win.ch);
	for (y = y1; y <= y2; y++) {
		/* scrollpixels() is about to move the rows it was painted on */
		if ((row = scrolledrow(y)) >= 0)
			term.dirty[row] = 1;
	}
	trail.painted = 0;
}

static TrailNode
trailnode_from_rect(const TrailPoint rect[4])
{
	return (TrailNode){
		.x = 0.5 * (rect[0].x + rect[2].x),
		.y = 0.5 * (rect[0].y + rect[2].y),
		.w = rect[2].x - rect[0].x,
		.h = rect[2].y - rect[0].y,
	};
}

static void
trailsnap(const TrailPoint rect[4])
{
	trail.nodes[0] = trailnode_from_rect(rect);
	trail.count = 1;
	trail.active = 0;
}

static void
trailappend(TrailNode head)
{
	TrailNode *last;
	double dx, dy, l2;

	if (trail.count == 0) {
		trail.nodes[0] = head;
		trail.count = 1;
		return;
	}
	last = &trail.nodes[trail.count - 1];
	dx = head.x - last->x;
	dy = head.y - last->y;
	l2 = hypot(dx, dy);
	if (l2 < 1e-6) {
		last->w = head.w;
		last->h = head.h;
		return;
	}
	/* Coalesce collinear forward moves so straight runs stay 2 nodes. */
	if (trail.count >= 2) {
		TrailNode *prev = &trail.nodes[trail.count - 2];
		double vx = last->x - prev->x;
		double vy = last->y - prev->y;
		double l1 = hypot(vx, vy);
		if (l1 > 1e-6 &&
		    (vx * dx + vy * dy) / (l1 * l2) > 0.999 &&
		    fabs(last->w - head.w) < 0.5 &&
		    fabs(last->h - head.h) < 0.5) {
			*last = head;
			return;
		}
	}
	if (trail.count == TRAIL_MAX_NODES) {
		memmove(trail.nodes, trail.nodes + 1,
			(TRAIL_MAX_NODES - 1) * sizeof trail.nodes[0]);
		trail.count--;
	}
	trail.nodes[trail.count++] = head;
}

static double
trailpathlen(void)
{
	double total = 0.0;

	for (int i = 0; i + 1 < trail.count; i++)
		total += hypot(trail.nodes[i + 1].x - trail.nodes[i].x,
			trail.nodes[i + 1].y - trail.nodes[i].y);
	return total;
}

static void
traildecay(double *fastp, double *slowp)
{
	double fast = (isfinite(cursortraildecay[0]) ?
		MAX(1.0, cursortraildecay[0]) : 100.0) / 1000.0;
	double slow = (isfinite(cursortraildecay[1]) ?
		MAX(fast * 1000.0, cursortraildecay[1]) : 400.0) / 1000.0;

	*fastp = fast;
	*slowp = MAX(fast, slow);
}

static void
trailadvance(const struct timespec *nowp)
{
	struct timespec now = *nowp;
	double fast, slow, dt, total, rem;

	if (!trail.active || trail.count < 2 || TIMEDIFF(now, trail.updated) <= 0)
		return;
	traildecay(&fast, &slow);
	dt = MAX(0.0, TIMEDIFF(now, trail.updated)) / 1000.0;
	total = trailpathlen();
	if (total < 0.5) {
		trail.nodes[0] = trail.nodes[trail.count - 1];
		trail.count = 1;
		trail.active = 0;
		trail.updated = now;
		return;
	}
	rem = total * (1.0 - exp2(-5.5 * dt / slow));
	while (trail.count >= 2) {
		double dx = trail.nodes[1].x - trail.nodes[0].x;
		double dy = trail.nodes[1].y - trail.nodes[0].y;
		double seg = hypot(dx, dy);

		if (rem >= seg) {
			rem -= seg;
			memmove(trail.nodes, trail.nodes + 1,
				(size_t)(trail.count - 1) * sizeof trail.nodes[0]);
			trail.count--;
		} else {
			double t = seg > 1e-9 ? rem / seg : 1.0;

			trail.nodes[0].x += dx * t;
			trail.nodes[0].y += dy * t;
			trail.nodes[0].w += (trail.nodes[1].w - trail.nodes[0].w) * t;
			trail.nodes[0].h += (trail.nodes[1].h - trail.nodes[0].h) * t;
			break;
		}
	}
	if (trail.count < 2 || trailpathlen() < 0.5) {
		trail.nodes[0] = trail.nodes[trail.count - 1];
		trail.count = 1;
		trail.active = 0;
	}
	trail.updated = now;
}

static void
trailupdate(int cx, int cy, Glyph g, Color color, const struct timespec *nowp)
{
	struct timespec now = *nowp;
	TrailPoint target[4];
	double x, y, w, h, dwell;
	int moved, context, restyle, screen,
		wide = !!(g.mode & ATTR_WIDE), keyboard = 0;

	trail.seen = 1;
	if (!trailvisible()) {
		/* drawcursor() returns before reaching us while the cursor is
		 * hidden, so this only catches the "gone" cases; a hidden frame
		 * keeps the recorded position for the frame that shows it again. */
		if (trailgone())
			trailreset();
		return;
	}
	#if KEYBOARDSELECT_PATCH
	keyboard = IS_SET(MODE_KBDSELECT);
	#endif
	#if ANYSIZE_PATCH
	x = win.hborderpx + cx * win.cw;
	y = win.vborderpx + cy * win.ch;
	#else
	x = borderpx + cx * win.cw;
	y = borderpx + cy * win.ch;
	#endif
	w = (wide ? 2 : 1) * win.cw;
	h = win.ch;
	if (win.cursor == 3 || win.cursor == 4) {
		h = MIN(win.ch, cursorthickness);
		y += win.ch - h;
		w = win.cw;
	} else if (win.cursor == 5 || win.cursor == 6) {
		w = MIN(win.cw, cursorthickness);
	}
	target[0] = (TrailPoint){x, y};
	target[1] = (TrailPoint){x + w, y};
	target[2] = (TrailPoint){x + w, y + h};
	target[3] = (TrailPoint){x, y + h};
	/* Snapping contexts: a cell metric change (resize, zoom, font reload)
	 * makes the recorded pixel coordinates meaningless. A screen switch is
	 * NOT one of them: window geometry is untouched, so the previous cursor
	 * still marks a real pixel and the jump onto the other screen (a TUI
	 * taking over or handing the screen back) is exactly the kind of
	 * deliberate move a trail should show. */
	context = !trail.valid || trail.cw != win.cw || trail.ch != win.ch;
	screen = trail.valid && trail.screen != term.line;
	/* A cursor shape change (DECSCUSR) is not a snapping context: TUIs such
	 * as Neovim emit it in the same write as the cursor move that belongs to
	 * the new mode, so the move must still animate. A shape change that comes
	 * alone rectifies the resting node when idle, or retargets the head node's
	 * geometry without cancelling an in-flight trail. The same write also
	 * bypasses the dwell/threshold skip below: a mode switch is a deliberate
	 * one-cell jump, not the machine-driven churn those guard against. */
	restyle = trail.valid && (trail.style != win.cursor ||
		trail.wide != wide || trail.keyboard != keyboard);
	moved = trail.cx != cx || trail.cy != cy;
	dwell = TIMEDIFF(now, trail.moved);
	/* Advance any in-flight path to `now` before evaluating a new move:
	 * an old path retracts over its true pre-append length, and a path
	 * preserved across a long MODE_HIDE expires cleanly before a new jump
	 * starts from the resting position. */
	if (trail.active && !context)
		trailadvance(&now);
	/* A screen switch belongs with restyle: a deliberate one-shot jump, not
	 * the machine-driven churn the dwell/threshold skip guards against. */
	if (context || (moved && !restyle && !screen && !trail.active &&
	    (dwell < cursortrail ||
	     (abs(cx - trail.cx) < cursortrailthreshold &&
	      abs(cy - trail.cy) < cursortrailthreshold)))) {
		trailsnap(target);
	} else if (moved) {
		/* Preserve the existing start timing: idle time is dwell, not time
		 * spent chasing. When trail.active is true, trailadvance() above
		 * has already brought trail.updated up to now. */
		if (!trail.active) {
			if (trail.count == 0)
				trailsnap(trail.target);
			trail.updated = now;
		}
		trailappend(trailnode_from_rect(target));
		trail.active = trail.count >= 2 && trailpathlen() >= 0.5;
	} else if (restyle) {
		if (trail.active && trail.count >= 2) {
			trail.nodes[trail.count - 1] = trailnode_from_rect(target);
			trail.active = trailpathlen() >= 0.5;
			if (!trail.active)
				trailsnap(target);
		} else {
			trailsnap(target);
		}
	}
	if (!trail.active)
		trail.updated = now;
	if (context || moved)
		trail.moved = now;
	memcpy(trail.target, target, sizeof target);
	trail.valid = 1;
	trail.screen = term.line;
	trail.cw = win.cw;
	trail.ch = win.ch;
	trail.style = win.cursor;
	trail.wide = wide;
	trail.keyboard = keyboard;
	trail.cx = cx;
	trail.cy = cy;
	trail.color = color;
}

static double
trailtaper(double u)
{
	if (u >= TRAIL_TAPER_FRAC)
		return 1.0;
	double t = MAX(0.0, u) / TRAIL_TAPER_FRAC;
	return 0.20 + 0.80 * t;
}

static double
trailalpha(double u, double gamma_a)
{
	u = MAX(0.0, MIN(1.0, u));
	return pow(u, gamma_a);
}

static double
trailhalfwidth(TrailNode p, double ux, double uy)
{
	return 0.5 * (p.w * fabs(uy) + p.h * fabs(ux));
}

static pixman_triangle_t
trailtri(TrailPoint a, TrailPoint b, TrailPoint c)
{
	return (pixman_triangle_t){
		{pixman_double_to_fixed(a.x), pixman_double_to_fixed(a.y)},
		{pixman_double_to_fixed(b.x), pixman_double_to_fixed(b.y)},
		{pixman_double_to_fixed(c.x), pixman_double_to_fixed(c.y)}};
}

static void
trailbbox(TrailPoint p, double *left, double *top, double *right, double *bottom, int *init)
{
	if (!*init) {
		*left = *right = p.x;
		*top = *bottom = p.y;
		*init = 1;
	} else {
		*left = MIN(*left, p.x);
		*right = MAX(*right, p.x);
		*top = MIN(*top, p.y);
		*bottom = MAX(*bottom, p.y);
	}
}

static pixman_color_t
trailpmcolor(uint16_t r, uint16_t g, uint16_t b, double alpha)
{
	return (pixman_color_t){
		.red = (uint16_t)(r * alpha),
		.green = (uint16_t)(g * alpha),
		.blue = (uint16_t)(b * alpha),
		.alpha = (uint16_t)(0xffff * alpha),
	};
}

static void
trailpaint(const struct timespec *nowp)
{
	TrailNode pts[TRAIL_MAX_RENDER];
	TrailPoint dir[TRAIL_MAX_RENDER], norm[TRAIL_MAX_RENDER];
	TrailPoint s_pos[TRAIL_MAX_RENDER], s_neg[TRAIL_MAX_RENDER];
	TrailPoint e_pos[TRAIL_MAX_RENDER], e_neg[TRAIL_MAX_RENDER];
	TrailPoint bev[TRAIL_MAX_RENDER][3];
	double seg_len[TRAIL_MAX_RENDER], cum[TRAIL_MAX_RENDER], u[TRAIL_MAX_RENDER];
	double bev_u[TRAIL_MAX_RENDER];
	int bev_valid[TRAIL_MAX_RENDER];
	double fast, slow, ratio, gamma_a, opacity, total = 0.0;
	double left = 0.0, top = 0.0, right = 0.0, bottom = 0.0;
	int i, j, k, npts = 0, nseg, straight, bw, bh, bbox_init = 0;

	if (trailgone() || (!trail.seen && !IS_SET(MODE_HIDE))) {
		/* Not drawn at all any more, or visible yet skipped by this frame
		 * (scrollback, keyboard selection): nothing can be trusted about
		 * where the cursor is. */
		trail.painted = 0;
		trailreset();
		return;
	}
	if (!trailvisible()) {
		/* Cursor hidden for this frame: trailprepare() already dirtied the
		 * old trail rows, so erase it here while keeping the recorded
		 * position and any in-flight path. trailneedsframe() ignores
		 * trail.active under MODE_HIDE so hidden frames do not spin; the
		 * next visible frame advances the saved path by real elapsed time. */
		trail.painted = 0;
		return;
	}
	trailadvance(nowp);
	if (!trail.active || trail.count < 2 || !xw.pix)
		return;
	opacity = isfinite(cursortrailopacity) ?
		MAX(0.0, MIN(1.0, cursortrailopacity)) : 0.65;
	if (opacity <= 0.0)
		return;

	/* Compact non-degenerate nodes. */
	for (i = 0; i < trail.count; i++) {
		if (npts > 0 &&
		    hypot(trail.nodes[i].x - pts[npts - 1].x,
		          trail.nodes[i].y - pts[npts - 1].y) < 1e-4) {
			pts[npts - 1].w = trail.nodes[i].w;
			pts[npts - 1].h = trail.nodes[i].h;
			continue;
		}
		pts[npts++] = trail.nodes[i];
	}
	if (npts < 2)
		return;
	straight = (npts == 2);
	nseg = npts - 1;
	cum[0] = 0.0;
	for (k = 0; k < nseg; k++) {
		double dx = pts[k + 1].x - pts[k].x;
		double dy = pts[k + 1].y - pts[k].y;
		seg_len[k] = hypot(dx, dy);
		dir[k] = (TrailPoint){dx / seg_len[k], dy / seg_len[k]};
		norm[k] = (TrailPoint){-dir[k].y, dir[k].x};
		total += seg_len[k];
		cum[k + 1] = total;
	}
	if (total < 0.5)
		return;
	/* Insert a split node at TRAIL_TAPER_FRAC so only the tail tapers
	 * while the front body remains at full cursor width. */
	if (npts < TRAIL_MAX_RENDER) {
		double s_split = TRAIL_TAPER_FRAC * total;
		for (k = 0; k < nseg; k++) {
			if (cum[k] < s_split - 1e-4 && cum[k + 1] > s_split + 1e-4) {
				double t = (s_split - cum[k]) / (cum[k + 1] - cum[k]);
				TrailNode mid = {
					.x = pts[k].x + (pts[k + 1].x - pts[k].x) * t,
					.y = pts[k].y + (pts[k + 1].y - pts[k].y) * t,
					.w = pts[k].w + (pts[k + 1].w - pts[k].w) * t,
					.h = pts[k].h + (pts[k + 1].h - pts[k].h) * t,
				};
				memmove(&pts[k + 2], &pts[k + 1],
					(size_t)(npts - (k + 1)) * sizeof pts[0]);
				pts[k + 1] = mid;
				npts++;
				nseg = npts - 1;
				total = 0.0;
				cum[0] = 0.0;
				for (i = 0; i < nseg; i++) {
					double dx = pts[i + 1].x - pts[i].x;
					double dy = pts[i + 1].y - pts[i].y;
					seg_len[i] = hypot(dx, dy);
					dir[i] = (TrailPoint){dx / seg_len[i], dy / seg_len[i]};
					norm[i] = (TrailPoint){-dir[i].y, dir[i].x};
					total += seg_len[i];
					cum[i + 1] = total;
				}
				break;
			}
		}
	}
	for (i = 0; i < npts; i++)
		u[i] = cum[i] / total;

	/* Build per-segment tapered quads. */
	for (k = 0; k < nseg; k++) {
		double hw0 = trailhalfwidth(pts[k], dir[k].x, dir[k].y) * trailtaper(u[k]);
		double hw1 = trailhalfwidth(pts[k + 1], dir[k].x, dir[k].y) * trailtaper(u[k + 1]);

		s_pos[k] = (TrailPoint){pts[k].x + norm[k].x * hw0, pts[k].y + norm[k].y * hw0};
		s_neg[k] = (TrailPoint){pts[k].x - norm[k].x * hw0, pts[k].y - norm[k].y * hw0};
		e_pos[k] = (TrailPoint){pts[k + 1].x + norm[k].x * hw1, pts[k + 1].y + norm[k].y * hw1};
		e_neg[k] = (TrailPoint){pts[k + 1].x - norm[k].x * hw1, pts[k + 1].y - norm[k].y * hw1};
	}

	/* Compute miter or bevel joins at interior bends. */
	memset(bev_valid, 0, sizeof bev_valid);
	for (j = 1; j < npts - 1; j++) {
		double dot = dir[j - 1].x * dir[j].x + dir[j - 1].y * dir[j].y;
		double det = norm[j - 1].x * norm[j].y - norm[j - 1].y * norm[j].x;
		double hw_in = trailhalfwidth(pts[j], dir[j - 1].x, dir[j - 1].y) * trailtaper(u[j]);
		double hw_out = trailhalfwidth(pts[j], dir[j].x, dir[j].y) * trailtaper(u[j]);
		int need_bevel = 0;

		if (dot > -0.35) {
			if (fabs(det) > 1e-4) {
				double mx = (hw_in * norm[j].y - hw_out * norm[j - 1].y) / det;
				double my = (norm[j - 1].x * hw_out - norm[j].x * hw_in) / det;

				if (hypot(mx, my) <= 1.65 * MAX(hw_in, hw_out) &&
				    fabs(mx * dir[j - 1].x + my * dir[j - 1].y) <= 0.85 * seg_len[j - 1] &&
				    fabs(mx * dir[j].x + my * dir[j].y) <= 0.85 * seg_len[j]) {
					e_pos[j - 1] = s_pos[j] = (TrailPoint){pts[j].x + mx, pts[j].y + my};
					e_neg[j - 1] = s_neg[j] = (TrailPoint){pts[j].x - mx, pts[j].y - my};
				} else {
					need_bevel = 1;
				}
			} else {
				double nx = norm[j - 1].x + norm[j].x;
				double ny = norm[j - 1].y + norm[j].y;
				double nl = hypot(nx, ny);
				double hw = 0.5 * (hw_in + hw_out);

				if (nl > 1e-6) {
					nx = (nx / nl) * hw;
					ny = (ny / nl) * hw;
					e_pos[j - 1] = s_pos[j] = (TrailPoint){pts[j].x + nx, pts[j].y + ny};
					e_neg[j - 1] = s_neg[j] = (TrailPoint){pts[j].x - nx, pts[j].y - ny};
				}
			}
		} else {
			need_bevel = 1;
		}
		if (need_bevel && dot > -0.95) {
			double cross = dir[j - 1].x * dir[j].y - dir[j - 1].y * dir[j].x;

			bev[j][0] = (TrailPoint){pts[j].x, pts[j].y};
			if (cross < 0.0) {
				bev[j][1] = e_pos[j - 1];
				bev[j][2] = s_pos[j];
			} else {
				bev[j][1] = e_neg[j - 1];
				bev[j][2] = s_neg[j];
			}
			bev_u[j] = u[j];
			bev_valid[j] = 1;
		}
	}

	/* Anchor head endpoints to the live cursor's outermost corners so the
	 * ribbon wraps flush around all corners at any movement angle. */
	{
		int last = nseg - 1;
		TrailNode head = pts[npts - 1];
		TrailPoint d = dir[last], n = norm[last];
		TrailPoint c_pos = e_pos[last], c_neg = e_neg[last];
		double best_pos_n = -INFINITY, best_pos_d = -INFINITY;
		double best_neg_n = INFINITY, best_neg_d = -INFINITY;
		double hw_head = trailhalfwidth(head, d.x, d.y);

		for (i = 0; i < 4; i++) {
			double rx = trail.target[i].x - head.x;
			double ry = trail.target[i].y - head.y;
			double pn = rx * n.x + ry * n.y;
			double pd = rx * d.x + ry * d.y;

			if (pn > best_pos_n + 1e-6 ||
			    (fabs(pn - best_pos_n) <= 1e-6 && pd > best_pos_d)) {
				best_pos_n = pn;
				best_pos_d = pd;
				c_pos = trail.target[i];
			}
			if (pn < best_neg_n - 1e-6 ||
			    (fabs(pn - best_neg_n) <= 1e-6 && pd > best_neg_d)) {
				best_neg_n = pn;
				best_neg_d = pd;
				c_neg = trail.target[i];
			}
		}

		double s_pos_d = (s_pos[last].x - pts[last].x) * d.x +
			(s_pos[last].y - pts[last].y) * d.y;
		double e_pos_d = (c_pos.x - pts[last].x) * d.x +
			(c_pos.y - pts[last].y) * d.y;
		if (e_pos_d >= s_pos_d + 0.05) {
			e_pos[last] = c_pos;
		} else {
			double d_cl = s_pos_d + 0.05;
			e_pos[last] = (TrailPoint){
				pts[last].x + d_cl * d.x + hw_head * n.x,
				pts[last].y + d_cl * d.y + hw_head * n.y,
			};
		}

		double s_neg_d = (s_neg[last].x - pts[last].x) * d.x +
			(s_neg[last].y - pts[last].y) * d.y;
		double e_neg_d = (c_neg.x - pts[last].x) * d.x +
			(c_neg.y - pts[last].y) * d.y;
		if (e_neg_d >= s_neg_d + 0.05) {
			e_neg[last] = c_neg;
		} else {
			double d_cl = s_neg_d + 0.05;
			e_neg[last] = (TrailPoint){
				pts[last].x + d_cl * d.x - hw_head * n.x,
				pts[last].y + d_cl * d.y - hw_head * n.y,
			};
		}
	}

	/* Compute tight overall bounding box clamped to the viewport. */
	for (k = 0; k < nseg; k++) {
		trailbbox(s_pos[k], &left, &top, &right, &bottom, &bbox_init);
		trailbbox(s_neg[k], &left, &top, &right, &bottom, &bbox_init);
		trailbbox(e_pos[k], &left, &top, &right, &bottom, &bbox_init);
		trailbbox(e_neg[k], &left, &top, &right, &bottom, &bbox_init);
	}
	for (j = 1; j < npts - 1; j++) {
		if (!bev_valid[j])
			continue;
		trailbbox(bev[j][0], &left, &top, &right, &bottom, &bbox_init);
		trailbbox(bev[j][1], &left, &top, &right, &bottom, &bbox_init);
		trailbbox(bev[j][2], &left, &top, &right, &bottom, &bbox_init);
	}
	if (!bbox_init)
		return;

	#if ANYSIZE_PATCH
	bw = win.hborderpx; bh = win.vborderpx;
	#else
	bw = bh = borderpx;
	#endif
	trail.x1 = MAX(bw, (int)floor(left));
	trail.y1 = MAX(bh, (int)floor(top));
	trail.x2 = MIN(MIN(win.w, bw + win.tw), (int)ceil(right));
	trail.y2 = MIN(MIN(win.h, bh + win.th), (int)ceil(bottom));
	if (trail.x1 >= trail.x2 || trail.y1 >= trail.y2)
		return;

	pixman_region32_t clip, cursor;
	pixman_region32_init_rect(&clip, trail.x1, trail.y1,
		trail.x2 - trail.x1, trail.y2 - trail.y1);
	/* The live cursor edges are integer cell coordinates. Exclude only that
	 * rectangle, including thin underline/bar styles. */
	pixman_region32_init_rect(&cursor, (int)trail.target[0].x, (int)trail.target[0].y,
		(int)(trail.target[2].x - trail.target[0].x),
		(int)(trail.target[2].y - trail.target[0].y));
	if (!pixman_region32_subtract(&clip, &clip, &cursor))
		die("could not allocate cursor trail clip\n");
	if (!pixman_region32_not_empty(&clip)) {
		pixman_region32_fini(&cursor);
		pixman_region32_fini(&clip);
		return;
	}

	traildecay(&fast, &slow);
	ratio = MAX(1.0, MIN(4.0, slow / fast));
	gamma_a = 0.45 + 0.12 * (ratio - 1.0);

	/* Pull the head gradient endpoint back to the live cursor's leading edge
	 * so full opacity is reached right beside the cursor even on short jumps. */
	k = nseg - 1;
	double d_edge = MIN(0.5 * pts[npts - 1].w / MAX(fabs(dir[k].x), 1e-6),
	                    0.5 * pts[npts - 1].h / MAX(fabs(dir[k].y), 1e-6));
	double pull = MIN(d_edge, (straight ? total : seg_len[k]) * 0.5);
	TrailPoint p_head_end = {
		pts[npts - 1].x - pull * dir[k].x,
		pts[npts - 1].y - pull * dir[k].y,
	};

	uint16_t cr = trail.color.color.red;
	uint16_t cg = trail.color.color.green;
	uint16_t cb = trail.color.color.blue;

	if (straight) {
		pixman_image_t *src;
		pixman_triangle_t tris[4];
		int ntris = 0;

		for (k = 0; k < nseg; k++) {
			tris[ntris++] = trailtri(s_pos[k], e_pos[k], e_neg[k]);
			tris[ntris++] = trailtri(s_pos[k], e_neg[k], s_neg[k]);
		}

		if (hypot(p_head_end.x - pts[0].x, p_head_end.y - pts[0].y) >= 0.05) {
			pixman_point_fixed_t p0 = {
				pixman_double_to_fixed(pts[0].x),
				pixman_double_to_fixed(pts[0].y),
			};
			pixman_point_fixed_t p1 = {
				pixman_double_to_fixed(p_head_end.x),
				pixman_double_to_fixed(p_head_end.y),
			};
			static const double stop_t[5] = {0.0, 0.12, 0.30, 0.60, 1.0};
			pixman_gradient_stop_t stops[5];
			/* Pixman gradient stops are unpremultiplied, unlike solid fills. */
			for (i = 0; i < 5; i++) {
				double t = stop_t[i];
				stops[i].x = pixman_double_to_fixed(t);
				stops[i].color = (pixman_color_t){
					.red = cr,
					.green = cg,
					.blue = cb,
					.alpha = (uint16_t)(0xffff * opacity * trailalpha(t, gamma_a)),
				};
			}
			src = pixman_image_create_linear_gradient(&p0, &p1, stops, 5);
			if (!src)
				die("could not allocate cursor trail gradient\n");
			pixman_image_set_repeat(src, PIXMAN_REPEAT_PAD);
		} else {
			pixman_color_t col = trailpmcolor(cr, cg, cb, opacity);
			src = pixman_image_create_solid_fill(&col);
			if (!src)
				die("could not allocate cursor trail color\n");
		}
		if (!pixman_image_set_clip_region32(xw.pix, &clip))
			die("could not allocate cursor trail clip\n");
		pixman_composite_triangles(PIXMAN_OP_OVER, src, xw.pix, PIXMAN_a8,
			0, 0, 0, 0, ntris, tris);
		pixman_image_set_clip_region32(xw.pix, NULL);
		pixman_image_unref(src);
		adddamage(trail.x1, trail.y1, trail.x2 - trail.x1, trail.y2 - trail.y1);
	} else {
		int mw = trail.x2 - trail.x1;
		int mh = trail.y2 - trail.y1;
		pixman_image_t *mask = pixman_image_create_bits(PIXMAN_a8, mw, mh, NULL, 0);
		if (!mask)
			die("could not allocate cursor trail mask\n");

		for (k = 0; k < nseg; k++) {
			TrailPoint ga = {pts[k].x - trail.x1, pts[k].y - trail.y1};
			TrailPoint gb = {
				((k == nseg - 1) ? p_head_end.x : pts[k + 1].x) - trail.x1,
				((k == nseg - 1) ? p_head_end.y : pts[k + 1].y) - trail.y1,
			};
			TrailPoint sp = {s_pos[k].x - trail.x1, s_pos[k].y - trail.y1};
			TrailPoint sn = {s_neg[k].x - trail.x1, s_neg[k].y - trail.y1};
			TrailPoint ep = {e_pos[k].x - trail.x1, e_pos[k].y - trail.y1};
			TrailPoint en = {e_neg[k].x - trail.x1, e_neg[k].y - trail.y1};
			pixman_triangle_t tris[2] = {
				trailtri(sp, ep, en),
				trailtri(sp, en, sn),
			};
			pixman_image_t *gsrc;

			if (hypot(gb.x - ga.x, gb.y - ga.y) >= 0.05) {
				pixman_point_fixed_t p0 = {
					pixman_double_to_fixed(ga.x),
					pixman_double_to_fixed(ga.y),
				};
				pixman_point_fixed_t p1 = {
					pixman_double_to_fixed(gb.x),
					pixman_double_to_fixed(gb.y),
				};
				double u0 = u[k], u1 = u[k + 1], um = 0.5 * (u0 + u1);
				pixman_gradient_stop_t stops[3] = {
					{pixman_double_to_fixed(0.0),
						{0, 0, 0, (uint16_t)(0xffff * trailalpha(u0, gamma_a))}},
					{pixman_double_to_fixed(0.5),
						{0, 0, 0, (uint16_t)(0xffff * trailalpha(um, gamma_a))}},
					{pixman_double_to_fixed(1.0),
						{0, 0, 0, (uint16_t)(0xffff * trailalpha(u1, gamma_a))}},
				};
				gsrc = pixman_image_create_linear_gradient(&p0, &p1, stops, 3);
				if (!gsrc)
					die("could not allocate cursor trail gradient\n");
				pixman_image_set_repeat(gsrc, PIXMAN_REPEAT_PAD);
			} else {
				pixman_color_t acol = {0, 0, 0,
					(uint16_t)(0xffff * trailalpha(u[k + 1], gamma_a))};
				gsrc = pixman_image_create_solid_fill(&acol);
				if (!gsrc)
					die("could not allocate cursor trail alpha\n");
			}
			pixman_composite_triangles(PIXMAN_OP_ADD, gsrc, mask, PIXMAN_a8,
				0, 0, 0, 0, 2, tris);
			pixman_image_unref(gsrc);

			double sl = 0.0, st = 0.0, sr = 0.0, sb = 0.0;
			int si = 0;
			trailbbox(s_pos[k], &sl, &st, &sr, &sb, &si);
			trailbbox(s_neg[k], &sl, &st, &sr, &sb, &si);
			trailbbox(e_pos[k], &sl, &st, &sr, &sb, &si);
			trailbbox(e_neg[k], &sl, &st, &sr, &sb, &si);
			int sx1 = MAX(trail.x1, (int)floor(sl));
			int sy1 = MAX(trail.y1, (int)floor(st));
			int sx2 = MIN(trail.x2, (int)ceil(sr));
			int sy2 = MIN(trail.y2, (int)ceil(sb));
			if (sx1 < sx2 && sy1 < sy2)
				adddamage(sx1, sy1, sx2 - sx1, sy2 - sy1);
		}

		for (j = 1; j < npts - 1; j++) {
			if (!bev_valid[j])
				continue;
			TrailPoint b0 = {bev[j][0].x - trail.x1, bev[j][0].y - trail.y1};
			TrailPoint b1 = {bev[j][1].x - trail.x1, bev[j][1].y - trail.y1};
			TrailPoint b2 = {bev[j][2].x - trail.x1, bev[j][2].y - trail.y1};
			pixman_triangle_t btri = trailtri(b0, b1, b2);
			pixman_color_t acol = {0, 0, 0,
				(uint16_t)(0xffff * trailalpha(bev_u[j], gamma_a))};
			pixman_image_t *asrc = pixman_image_create_solid_fill(&acol);
			if (!asrc)
				die("could not allocate cursor trail alpha\n");
			pixman_composite_triangles(PIXMAN_OP_ADD, asrc, mask, PIXMAN_a8,
				0, 0, 0, 0, 1, &btri);
			pixman_image_unref(asrc);

			double sl = 0.0, st = 0.0, sr = 0.0, sb = 0.0;
			int si = 0;
			trailbbox(bev[j][0], &sl, &st, &sr, &sb, &si);
			trailbbox(bev[j][1], &sl, &st, &sr, &sb, &si);
			trailbbox(bev[j][2], &sl, &st, &sr, &sb, &si);
			int sx1 = MAX(trail.x1, (int)floor(sl));
			int sy1 = MAX(trail.y1, (int)floor(st));
			int sx2 = MIN(trail.x2, (int)ceil(sr));
			int sy2 = MIN(trail.y2, (int)ceil(sb));
			if (sx1 < sx2 && sy1 < sy2)
				adddamage(sx1, sy1, sx2 - sx1, sy2 - sy1);
		}

		pixman_color_t col = trailpmcolor(cr, cg, cb, opacity);
		pixman_image_t *solid = pixman_image_create_solid_fill(&col);
		if (!solid)
			die("could not allocate cursor trail color\n");
		if (!pixman_image_set_clip_region32(xw.pix, &clip))
			die("could not allocate cursor trail clip\n");
		pixman_image_composite32(PIXMAN_OP_OVER, solid, mask, xw.pix,
			0, 0, 0, 0, trail.x1, trail.y1, mw, mh);
		pixman_image_set_clip_region32(xw.pix, NULL);
		pixman_image_unref(solid);
		pixman_image_unref(mask);
	}

	pixman_region32_fini(&cursor);
	pixman_region32_fini(&clip);
	trail.painted = 1;
}
