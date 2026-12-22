/* Headless regression of the kitty keyboard protocol encoder: real kpress()
 * and release path with a real xkb "us" keymap; tty output is captured. */
#define main st_program_main
#define ttywrite capture_ttywrite
#define tkittykbdflags test_kittykbdflags
#include "../wl.c"
#undef main
#include <assert.h>

static char out[16384];
static int outlen;

void
capture_ttywrite(const char *s, size_t n, int may_echo)
{
	assert(outlen + n < sizeof out);
	memcpy(out + outlen, s, n);
	outlen += n;
	out[outlen] = '\0';
}

#if KITTY_KEYBOARD_PATCH
static int flags, fails;


int
test_kittykbdflags(void)
{
	return flags;
}

static void
setmods(const char *names)
{
	static const char *all[] = { "Shift", "Control", "Mod1", "Mod4" };
	xkb_mod_mask_t dep = 0, lock = 0;
	int i;

	for (i = 0; i < LEN(all); i++)
		if (strstr(names, all[i]))
			dep |= 1u << xkb_keymap_mod_get_index(xw.keymap, all[i]);
	if (strstr(names, "Num"))
		lock |= 1u << xkb_keymap_mod_get_index(xw.keymap, "Mod2");
	if (strstr(names, "Caps"))
		lock |= 1u << xkb_keymap_mod_get_index(xw.keymap, "Lock");
	xkb_state_update_mask(xw.xkbstate, dep, 0, lock, 0, 0, 0);
}

static void
show(const char *s)
{
	for (; *s; s++)
		if (*s == '\033')
			fputs("\\e", stderr);
		else if ((uchar)*s < 32 || *s == 127)
			fprintf(stderr, "\\x%02x", *s);
		else
			fputc(*s, stderr);
}

enum { ESC = 1, K1 = 2, BS = 14, TAB = 15, ENTER = 28, LCTRL = 29, A = 30,
       LSHIFT = 42, C = 46, LALT = 56, SPACE = 57, F1 = 59, F3 = 61, F5 = 63,
       KP1 = 79, KPENTER = 96, UP = 103, LEFT = 105, DEL = 111, LBRACKET = 26 };
#define E "\033["

static void
chkdirentext(const char *text, int len, const char *want)
{
	flags = 27;
	setmods("");
	kittyreset();
	outlen = 0;
	out[0] = '\0';
	kittykey(A + 8, XKB_KEY_a, 0, text, len, KK_PRESS);
	if (strcmp(out, want)) {
		fprintf(stderr, "direct text press: got '");
		show(out);
		fputs("' want '", stderr);
		show(want);
		fputs("'\n", stderr);
		fails++;
	}
	outlen = 0;
	out[0] = '\0';
	kittyrelease(A + 8);
	if (strcmp(out, E"97;1:3u")) {
		fprintf(stderr, "direct text release: got '");
		show(out);
		fputs("' want '", stderr);
		show(E"97;1:3u");
		fputs("'\n", stderr);
		fails++;
	}
	kittyreset();
}

static void
chkime(int f, const char *text)
{
	flags = f;
	setmods("");
	outlen = 0;
	out[0] = '\0';
	textinput_commit(NULL, NULL, text);
	textinput_done(NULL, NULL, 1);
	if (strcmp(out, text) || ime.pcommit != NULL) {
		fprintf(stderr, "IME commit flags %d: got '", f);
		show(out);
		fputs("' want '", stderr);
		show(text);
		fputs("'\n", stderr);
		fails++;
	}
}

/* press, repeat and release evdev key `code` and compare what the tty got */
static void
chk(int f, const char *mods, int code, const char *press, const char *repeat,
		const char *release)
{
	const char *want[] = { press, repeat, release };
	int i;

	flags = f;
	setmods(mods);
	for (i = 0; i < 3; i++) {
		outlen = 0;
		out[0] = '\0';
		if (i == 0) {
			kpress(code + 8);
		} else if (i == 1) {
			kittyevent = KK_REPEAT;
			kpress(code + 8);
			kittyevent = KK_PRESS;
		} else {
			kittyrelease(code + 8);
		}
		if (strcmp(out, want[i])) {
			fprintf(stderr, "flags %d mods '%s' key %d event %d: got '",
					f, mods, code, i + 1);
			show(out);
			fputs("' want '", stderr);
			show(want[i]);
			fputs("'\n", stderr);
			fails++;
		}
	}
	assert(kittynheld == 0);
}


int
main(void)
{
	struct xkb_rule_names names = { .layout = "us" };

	xw.xkbctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	xw.keymap = xkb_keymap_new_from_names(xw.xkbctx, &names, 0);
	assert(xw.keymap);
	xw.xkbstate = xkb_state_new(xw.keymap);

	/* flag 1: text stays text, ambiguous keys become CSI u */
	chk(1, "", A, "a", "a", "");
	chk(1, "Shift", A, "A", "A", "");
	chk(1, "Caps", A, "A", "A", "");
	chk(1, "Control", A, E"97;5u", E"97;5u", "");
	chk(1, "Control", C, E"99;5u", E"99;5u", "");
	chk(1, "Mod1", A, E"97;3u", E"97;3u", "");
	chk(1, "Shift Control Mod1", A, E"97;8u", E"97;8u", "");
	chk(1, "Mod4", A, E"97;9u", E"97;9u", "");
	chk(1, "Control", SPACE, E"32;5u", E"32;5u", "");
	chk(1, "Control", LBRACKET, E"91;5u", E"91;5u", "");
	chk(1, "Shift Control", K1, E"49;6u", E"49;6u", "");
	chk(1, "Control Num", A, E"97;133u", E"97;133u", "");
	chk(1, "", ESC, E"27u", E"27u", "");
	chk(1, "", ENTER, "\r", "\r", "");
	chk(1, "", TAB, "\t", "\t", "");
	chk(1, "", BS, "\177", "\177", "");
	chk(1, "Num", ENTER, "\r", "\r", "");
	chk(1, "Shift", ENTER, E"13;2u", E"13;2u", "");
	chk(1, "Shift", TAB, E"9;2u", E"9;2u", "");
	chk(1, "Control", BS, E"127;5u", E"127;5u", "");
	chk(1, "", UP, E"A", E"A", "");
	chk(1, "Control", LEFT, E"1;5D", E"1;5D", "");
	chk(1, "", F1, E"P", E"P", "");
	chk(1, "", F3, E"13~", E"13~", "");
	chk(1, "Shift", F5, E"15;2~", E"15;2~", "");
	chk(1, "", DEL, E"3~", E"3~", "");
	chk(1, "", KP1, E"57424u", E"57424u", "");
	chk(1, "Num", KP1, "1", "1", "");
	chk(1, "", KPENTER, E"57414u", E"57414u", "");
	chk(1, "", LSHIFT, "", "", "");

	/* flags 1|2: repeat and release events */
	chk(3, "", A, "a", "a", E"97;1:3u");
	chk(3, "Shift", A, "A", "A", E"97;2:3u");
	chk(3, "Control", A, E"97;5u", E"97;5:2u", E"97;5:3u");
	chk(3, "", ESC, E"27u", E"27;1:2u", E"27;1:3u");
	chk(3, "", ENTER, "\r", "\r", "");
	chk(3, "Shift", ENTER, E"13;2u", E"13;2:2u", E"13;2:3u");
	chk(3, "", UP, E"A", E"1;1:2A", E"1;1:3A");
	chk(3, "Control", UP, E"1;5A", E"1;5:2A", E"1;5:3A");
	chk(3, "", F5, E"15~", E"15;1:2~", E"15;1:3~");
	chk(3, "", LCTRL, "", "", "");

	/* flag 2 alone keeps the legacy encodings of the press */
	chk(2, "Control", A, "\001", E"97;5:2u", E"97;5:3u");
	chk(2, "Mod1", A, "\033a", E"97;3:2u", E"97;3:3u");
	chk(2, "Control Mod1", C, "\033\003", E"99;7:2u", E"99;7:3u");
	chk(2, "Control", SPACE, "", E"32;5:2u", E"32;5:3u");
	chk(2, "", ESC, "\033", "\033", "");
	chk(2, "", KP1, E"F", E"1;1:2F", E"1;1:3F");

	/* flag 8: every key is an escape code, modifiers included */
	chk(8, "", A, E"97u", E"97u", "");
	chk(8, "Shift", A, E"97;2u", E"97;2u", "");
	chk(8, "Caps", A, E"97;65u", E"97;65u", "");
	chk(8, "", ENTER, E"13u", E"13u", "");
	chk(8, "", TAB, E"9u", E"9u", "");
	chk(8, "", BS, E"127u", E"127u", "");
	chk(8, "Num", KP1, E"57400;129u", E"57400;129u", "");
	chk(8, "", LSHIFT, E"57441;2u", E"57441;2u", "");
	chk(8, "", LALT, E"57443;3u", E"57443;3u", "");

	/* flags 1|2|8 */
	chk(11, "", A, E"97u", E"97;1:2u", E"97;1:3u");
	chk(11, "", ENTER, E"13u", E"13;1:2u", E"13;1:3u");
	chk(11, "", LCTRL, E"57442;5u", E"57442;5:2u", E"57442;1:3u");
	chk(11, "Shift", LCTRL, E"57442;6u", E"57442;6:2u", E"57442;2:3u");

	/* flags 1|2|8|16: associated text in the third field */
	chk(27, "", A, E"97;;97u", E"97;1:2;97u", E"97;1:3u");
	chk(27, "Shift", A, E"97;2;65u", E"97;2:2;65u", E"97;2:3u");
	chk(27, "Caps", A, E"97;65;65u", E"97;65:2;65u", E"97;65:3u");
	chk(27, "Control", A, E"97;5u", E"97;5:2u", E"97;5:3u");
	chk(27, "Mod1", A, E"97;3u", E"97;3:2u", E"97;3:3u");
	chk(27, "Mod4", A, E"97;9u", E"97;9:2u", E"97;9:3u");
	chk(27, "Shift Control", A, E"97;6u", E"97;6:2u", E"97;6:3u");
	chk(27, "", SPACE, E"32;;32u", E"32;1:2;32u", E"32;1:3u");
	chk(27, "", ENTER, E"13u", E"13;1:2u", E"13;1:3u");
	chk(27, "", TAB, E"9u", E"9;1:2u", E"9;1:3u");
	chk(27, "", BS, E"127u", E"127;1:2u", E"127;1:3u");
	chk(27, "Control", BS, E"127;5u", E"127;5:2u", E"127;5:3u");
	chk(27, "Num", KP1, E"57400;129;49u", E"57400;129:2;49u", E"57400;129:3u");
	chk(27, "", LSHIFT, E"57441;2u", E"57441;2:2u", E"57441;1:3u");

	/* flag 16 without flag 8 keeps standalone text, and controls stay bare */
	chk(16, "", A, "a", "a", "");
	chk(17, "Control", A, E"97;5u", E"97;5u", "");
	chk(24, "", A, E"97;;97u", E"97;;97u", "");
	chk(24, "Shift", A, E"97;2;65u", E"97;2;65u", "");

	/* protocol off: legacy tables, and no release for a key pressed so */
	chk(0, "", A, "a", "a", "");
	chk(0, "", UP, E"A", E"A", "");

	/* multi-code-point and non-ASCII associated text uses code points */
	chkdirentext("\303\251a", 3, E"97;;233:97u");
	chkdirentext("\344\270\255\346\226\207", 6, E"97;;20013:25991u");
	chkdirentext("\360\237\230\200", 4, E"97;;128512u");
	chkdirentext("\364\217\277\277", 4, E"97;;1114111u");

	/* long associated text must not truncate or risk snprintf overflow */
	{
		char longtext[301], longwant[4096];
		int i, p = snprintf(longwant, sizeof longwant, E"97;;");

		memset(longtext, 'a', 300);
		longtext[300] = '\0';
		for (i = 0; i < 300; i++)
			p += snprintf(longwant + p, sizeof longwant - p, i ? ":97" : "97");
		snprintf(longwant + p, sizeof longwant - p, "u");
		chkdirentext(longtext, 300, longwant);
	}

	/* malformed UTF-8 is rejected: overlong, surrogate, >10FFFF, truncated,
	 * bad continuation and stray continuation bytes yield no text field */
	{
		static const struct {
			const char *text;
			int len;
		} bad[] = {
			{ "\300\257", 2 },
			{ "\340\200\200", 3 },
			{ "\355\240\200", 3 },
			{ "\364\220\200\200", 4 },
			{ "\360\237\230", 3 },
			{ "\303\050", 2 },
			{ "\200", 1 },
		};
		size_t i;

		for (i = 0; i < LEN(bad); i++)
			chkdirentext(bad[i].text, bad[i].len, E"97u");
		/* invalid bytes inside otherwise valid text are skipped */
		chkdirentext("a\300\257" "b", 4, E"97;;97:98u");
	}

	/* IME commit text is raw and unchanged under flags 27 and 0 */
	{
		static const char *texts[] = {
			"Hello, world!",
			"\344\270\255\346\226\207\350\276\223\345\205\245",
			"\360\237\230\200\360\237\232\200",
			"Hello \344\270\255\346\226\207 \360\237\230\200",
		};
		static const int fs[] = { 0, 27 };
		size_t i, j;

		for (i = 0; i < LEN(fs); i++)
			for (j = 0; j < LEN(texts); j++)
				chkime(fs[i], texts[j]);
	}

	/* a press seen under the protocol is released under it, once */
	flags = 3;
	setmods("");
	kpress(A + 8);
	kpress(C + 8);
	assert(kittynheld == 2);
	outlen = 0;
	kittyrelease(A + 8);
	kittyrelease(A + 8);
	assert(!strcmp(out, E"97;1:3u"));
	kittyreset(); /* focus loss drops the rest */
	outlen = 0, out[0] = '\0';
	kittyrelease(C + 8);
	assert(outlen == 0);

	if (fails)
		return 1;
	puts("ok");
	return 0;
}
#else
int
main(void)
{
	puts("ok (disabled)");
	return 0;
}
#endif // KITTY_KEYBOARD_PATCH
