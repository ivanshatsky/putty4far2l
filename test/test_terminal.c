#include "putty.h"
#include "terminal.h"

void modalfatalbox(const char *p, ...)
{
    va_list ap;
    fprintf(stderr, "FATAL ERROR: ");
    va_start(ap, p);
    vfprintf(stderr, p, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

const char *const appname = "test_terminal";

char *platform_default_s(const char *name)
{ return NULL; }
bool platform_default_b(const char *name, bool def)
{ return def; }
int platform_default_i(const char *name, int def)
{ return def; }
FontSpec *platform_default_fontspec(const char *name)
{ return fontspec_new_default(); }
Filename *platform_default_filename(const char *name)
{ return filename_from_str(""); }

const struct BackendVtable *const backends[] = { NULL };

typedef struct Mock {
    Terminal *term;
    Conf *conf;
    struct unicode_data ucsdata[1];
    strbuf *title;

    strbuf *context;

    bool any_test_failed;

    /* For testing the far2l extensions */
    strbuf *sent;                      /* data sent to the server */
    strbuf *clip_log;                  /* clipboard operations performed */
    bool clip_answer;                  /* what the user says when asked */
    Ldisc *ldisc;
    Seat seat;
    Backend backend;

    TermWin tw;
} Mock;

static bool mock_setup_draw_ctx(TermWin *win) { return false; }
static void mock_draw_text(TermWin *win, int x, int y, wchar_t *text, int len,
                           unsigned long attrs, int lattrs, truecolour tc) {}
static void mock_draw_cursor(TermWin *win, int x, int y, wchar_t *text,
                             int len, unsigned long attrs, int lattrs,
                             truecolour tc) {}
static void mock_set_raw_mouse_mode(TermWin *win, bool enable) {}
static void mock_set_raw_mouse_mode_pointer(TermWin *win, bool enable) {}
static void mock_palette_set(TermWin *win, unsigned start, unsigned ncolours,
                             const rgb *colours) {}
static void mock_palette_get_overrides(TermWin *tw, Terminal *term) {}
static void mock_set_title(TermWin *win, const char *title, int codepage);
static void mock_set_icon_title(TermWin *win, const char *title, int cp) {}

static bool mock_clip_ask(TermWin *win);
static uint32_t mock_clip_register_format(TermWin *win, const char *name);
static bool mock_clip_available(TermWin *win, uint32_t format);
static bool mock_clip_empty(TermWin *win);
static bool mock_clip_set(TermWin *win, uint32_t format, ptrlen data);
static bool mock_clip_get(TermWin *win, uint32_t format, strbuf *out);
static void mock_notify(TermWin *win, ptrlen title, ptrlen text);

static const Far2lWinVtable mock_far2l_vt = {
    .clip_ask = mock_clip_ask,
    .clip_register_format = mock_clip_register_format,
    .clip_available = mock_clip_available,
    .clip_empty = mock_clip_empty,
    .clip_set = mock_clip_set,
    .clip_get = mock_clip_get,
    .notify = mock_notify,
};

static const TermWinVtable mock_termwin_vt = {
    .setup_draw_ctx = mock_setup_draw_ctx,
    .draw_text = mock_draw_text,
    .draw_cursor = mock_draw_cursor,
    .set_title = mock_set_title,
    .set_icon_title = mock_set_icon_title,
    .set_raw_mouse_mode = mock_set_raw_mouse_mode,
    .set_raw_mouse_mode_pointer = mock_set_raw_mouse_mode_pointer,
    .palette_set = mock_palette_set,
    .palette_get_overrides = mock_palette_get_overrides,
    .far2l = &mock_far2l_vt,
};

static void mock_backend_send(Backend *be, const char *buf, size_t len)
{
    Mock *mk = container_of(be, Mock, backend);
    put_data(mk->sent, buf, len);
}
static size_t mock_backend_sendbuffer(Backend *be) { return 0; }
static bool mock_backend_sendok(Backend *be) { return true; }
static bool mock_backend_ldisc_option_state(Backend *be, int option)
{ return false; }
static void mock_backend_provide_ldisc(Backend *be, Ldisc *ldisc) {}

static const BackendVtable mock_backend_vt = {
    .send = mock_backend_send,
    .sendbuffer = mock_backend_sendbuffer,
    .sendok = mock_backend_sendok,
    .ldisc_option_state = mock_backend_ldisc_option_state,
    .provide_ldisc = mock_backend_provide_ldisc,
};

/* Only the methods that ldisc.c might call */
static const SeatVtable mock_seat_vt = {
    .output = nullseat_output,
    .echoedit_update = nullseat_echoedit_update,
};

static Mock *mock_new(void)
{
    Mock *mk = snew(Mock);
    memset(mk, 0, sizeof(*mk));

    mk->conf = conf_new();
    do_defaults(NULL, mk->conf);

    init_ucs_generic(mk->conf, mk->ucsdata);
    mk->ucsdata->line_codepage = CP_ISO8859_1;

    mk->context = strbuf_new();
    mk->title = strbuf_new();
    mk->sent = strbuf_new();
    mk->clip_log = strbuf_new();

    mk->tw.vt = &mock_termwin_vt;
    mk->seat.vt = &mock_seat_vt;
    mk->backend.vt = &mock_backend_vt;

    return mk;
}

static void mock_free(Mock *mk)
{
    strbuf_free(mk->context);
    ldisc_free(mk->ldisc);
    conf_free(mk->conf);
    term_free(mk->term);
    strbuf_free(mk->title);
    strbuf_free(mk->sent);
    strbuf_free(mk->clip_log);
    sfree(mk);
}

static void mock_set_title(TermWin *win, const char *title, int codepage)
{
    Mock *mk = container_of(win, Mock, tw);
    strbuf_clear(mk->title);
    put_dataz(mk->title, title);
}

static bool mock_clip_ask(TermWin *win)
{
    Mock *mk = container_of(win, Mock, tw);
    put_dataz(mk->clip_log, "ask;");
    return mk->clip_answer;
}

static uint32_t mock_clip_register_format(TermWin *win, const char *name)
{
    Mock *mk = container_of(win, Mock, tw);
    put_fmt(mk->clip_log, "register(%s);", name);
    return 0xC123;
}

static bool mock_clip_available(TermWin *win, uint32_t format)
{
    return format == 1;
}

static bool mock_clip_empty(TermWin *win)
{
    Mock *mk = container_of(win, Mock, tw);
    put_dataz(mk->clip_log, "empty;");
    return true;
}

static bool mock_clip_set(TermWin *win, uint32_t format, ptrlen data)
{
    Mock *mk = container_of(win, Mock, tw);
    if (data.len > 100)
        put_fmt(mk->clip_log, "set(%x,len=%d);", (unsigned)format,
                (int)data.len);
    else
        put_fmt(mk->clip_log, "set(%x,%.*s);", (unsigned)format,
                PTRLEN_PRINTF(data));
    return true;
}

static bool mock_clip_get(TermWin *win, uint32_t format, strbuf *out)
{
    Mock *mk = container_of(win, Mock, tw);
    put_fmt(mk->clip_log, "get(%x);", (unsigned)format);
    put_dataz(out, "secret");
    return true;
}

static void mock_notify(TermWin *win, ptrlen title, ptrlen text)
{
    Mock *mk = container_of(win, Mock, tw);
    put_fmt(mk->clip_log, "notify(%.*s,%.*s);", PTRLEN_PRINTF(title),
            PTRLEN_PRINTF(text));
}

static void reset(Mock *mk)
{
    term_pwron(mk->term, true);
    term_size(mk->term, 24, 80, 0);
    term_set_trust_status(mk->term, false);
    strbuf_clear(mk->context);
    strbuf_clear(mk->title);
}

#if 0

static void test_context(Mock *mk, const char *fmt, ...)
{
    strbuf_clear(mk->context);
    va_list ap;
    va_start(ap, fmt);
    put_fmtv(mk->context, fmt, ap);
    va_end(ap);
}

#endif

static void report_fail(Mock *mk, const char *file, int line,
                        const char *fmt, ...)
{
    printf("%s:%d", file, line);
    if (mk->context->len)
        printf(" (%s)", mk->context->s);
    printf(": ");
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    mk->any_test_failed = true;
}

static inline void check_iequal(Mock *mk, const char *file, int line,
                                long long lhs, long long rhs)
{
    if (lhs != rhs)
        report_fail(mk, file, line, "%lld != %lld / %#llx != %#llx",
                    lhs, rhs, lhs, rhs);
}

static inline void check_sequal(Mock *mk, const char *file, int line,
                                const char *lhs, const char *rhs)
{
    if (strcmp(lhs, rhs) != 0)
        report_fail(mk, file, line, "'%s' != '%s'", lhs, rhs);
}

#define IEQUAL(lhs, rhs) check_iequal(mk, __FILE__, __LINE__, lhs, rhs)
#define SEQUAL(lhs, rhs) check_sequal(mk, __FILE__, __LINE__, lhs, rhs)

static inline void term_datapl(Terminal *term, ptrlen pl)
{
    term_data(term, pl.ptr, pl.len);
}

static struct termchar get_termchar(Terminal *term, int x, int y)
{
    termline *tl = term_get_line(term, y);
    termchar tc;
    if (0 <= x && x < tl->cols)
        tc = tl->chars[x];
    else
        tc = term->erase_char;
    term_release_line(tl);
    return tc;
}

static unsigned short get_lineattr(Terminal *term, int y)
{
    termline *tl = term_get_line(term, y);
    unsigned short lattr = tl->lattr;
    term_release_line(tl);
    return lattr;
}

static void test_hello_world(Mock *mk)
{
    /* A trivial test just to kick off this test framework */
    mk->ucsdata->line_codepage = CP_ISO8859_1;

    reset(mk);
    term_datapl(mk->term, PTRLEN_LITERAL("hello, world"));
    IEQUAL(mk->term->curs.x, 12);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(get_termchar(mk->term, 0, 0).chr, CSET_ASCII | 'h');
    IEQUAL(get_termchar(mk->term, 1, 0).chr, CSET_ASCII | 'e');
    IEQUAL(get_termchar(mk->term, 2, 0).chr, CSET_ASCII | 'l');
    IEQUAL(get_termchar(mk->term, 3, 0).chr, CSET_ASCII | 'l');
    IEQUAL(get_termchar(mk->term, 4, 0).chr, CSET_ASCII | 'o');
    IEQUAL(get_termchar(mk->term, 5, 0).chr, CSET_ASCII | ',');
    IEQUAL(get_termchar(mk->term, 6, 0).chr, CSET_ASCII | ' ');
    IEQUAL(get_termchar(mk->term, 7, 0).chr, CSET_ASCII | 'w');
    IEQUAL(get_termchar(mk->term, 8, 0).chr, CSET_ASCII | 'o');
    IEQUAL(get_termchar(mk->term, 9, 0).chr, CSET_ASCII | 'r');
    IEQUAL(get_termchar(mk->term, 10, 0).chr, CSET_ASCII | 'l');
    IEQUAL(get_termchar(mk->term, 11, 0).chr, CSET_ASCII | 'd');
}

static void test_wrap(Mock *mk)
{
    /* Test behaviour when printing characters wrap to the next line */
    mk->ucsdata->line_codepage = CP_UTF8;

    /* Print 'abc' without enough space for the c, in wrapping mode */
    reset(mk);
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = true;
    /* The 'a' prints without anything unusual happening */
    term_datapl(mk->term, PTRLEN_LITERAL("a"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    /* The 'b' prints, leaving the cursor where it is with wrapnext set */
    term_datapl(mk->term, PTRLEN_LITERAL("b"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 1);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 79, 0).chr, CSET_ASCII | 'b');
    /* And now the 'c' causes a deferred wrap and goes to the next line */
    term_datapl(mk->term, PTRLEN_LITERAL("c"));
    IEQUAL(mk->term->curs.x, 1);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), LATTR_WRAPPED);
    IEQUAL(get_termchar(mk->term, 79, 0).chr, CSET_ASCII | 'b');
    IEQUAL(get_termchar(mk->term, 0, 1).chr, CSET_ASCII | 'c');
    /* If we backspace once, the cursor moves back on to the c */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    /* Now backspace again, and the cursor returns to the b */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);

    /* Now try it with a double-width character in place of ab */
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = true;
    /* The DW character goes directly to the wrapnext state */
    term_datapl(mk->term, PTRLEN_LITERAL("\xEA\xB0\x80"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 1);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, 0xAC00);
    IEQUAL(get_termchar(mk->term, 79, 0).chr, UCSWIDE);
    /* And the 'c' causes a deferred wrap as before */
    term_datapl(mk->term, PTRLEN_LITERAL("c"));
    IEQUAL(mk->term->curs.x, 1);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), LATTR_WRAPPED);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, 0xAC00);
    IEQUAL(get_termchar(mk->term, 79, 0).chr, UCSWIDE);
    IEQUAL(get_termchar(mk->term, 0, 1).chr, CSET_ASCII | 'c');
    /* If we backspace once, the cursor moves back on to the c */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    /* Now backspace again, and the cursor goes to the RHS of the DW char */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);

    /* Now put the DW character in place of bc */
    reset(mk);
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = true;
    /* The 'a' prints as before */
    term_datapl(mk->term, PTRLEN_LITERAL("a"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    /* The DW character wraps, setting LATTR_WRAPPED2 */
    term_datapl(mk->term, PTRLEN_LITERAL("\xEA\xB0\x80"));
    IEQUAL(mk->term->curs.x, 2);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), LATTR_WRAPPED | LATTR_WRAPPED2);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    IEQUAL(get_termchar(mk->term, 79, 0).chr, CSET_ASCII | ' ');
    IEQUAL(get_termchar(mk->term, 0, 1).chr, 0xAC00);
    IEQUAL(get_termchar(mk->term, 1, 1).chr, UCSWIDE);
    /* If we backspace once, cursor moves to the RHS of the DW char */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 1);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    /* Backspace again, and cursor moves from RHS to LHS of that char */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    /* Now backspace again, and the cursor skips the empty column so
     * that it can return to the previous logical character, to wit, the a */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 78);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);

    /* Print 'ab' up to the rightmost column, and then backspace */
    reset(mk);
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = true;
    /* As before, the 'ab' put us in the rightmost column with wrapnext set */
    term_datapl(mk->term, PTRLEN_LITERAL("ab"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 1);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    IEQUAL(get_termchar(mk->term, 79, 0).chr, CSET_ASCII | 'b');
    /* Backspacing just clears the wrapnext flag, so we're logically
     * back on the b again */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);

    /* For completeness, the easy case: just print 'a' then backspace */
    reset(mk);
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = true;
    /* 'a' printed in column n-1 takes us to column n */
    term_datapl(mk->term, PTRLEN_LITERAL("a"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    /* Backspacing moves us back a space on to the a */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 78);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);

    /*
     * Now test the special cases that arise when the terminal is only
     * one column wide!
     */

    reset(mk);
    term_size(mk->term, 24, 1, 0);
    mk->term->curs.x = 0;
    mk->term->curs.y = 0;
    mk->term->wrap = true;
    /* Printing a single-width character takes us into wrapnext immediately */
    term_datapl(mk->term, PTRLEN_LITERAL("a"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 1);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 0, 0).chr, CSET_ASCII | 'a');
    /* Printing a second one wraps, and takes us _back_ to wrapnext */
    term_datapl(mk->term, PTRLEN_LITERAL("b"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 1);
    IEQUAL(get_lineattr(mk->term, 0), LATTR_WRAPPED);
    IEQUAL(get_termchar(mk->term, 0, 0).chr, CSET_ASCII | 'a');
    IEQUAL(get_termchar(mk->term, 0, 1).chr, CSET_ASCII | 'b');
    /* Backspacing once clears the wrapnext flag, putting us on the b */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 1);
    IEQUAL(mk->term->wrapnext, 0);
    /* Backspacing again returns to the previous line, putting us on the a */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);

    /* And now try with a double-width character */
    reset(mk);
    term_size(mk->term, 24, 1, 0);
    mk->term->curs.x = 0;
    mk->term->curs.y = 0;
    mk->term->wrap = true;
    /* DW character won't fit at all, so it transforms into U+FFFD
     * REPLACEMENT CHARACTER and then behaves like a SW char */
    term_datapl(mk->term, PTRLEN_LITERAL("\xEA\xB0\x80"));
    IEQUAL(mk->term->curs.x, 0);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 1);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 0, 0).chr, 0xFFFD);
}

static void test_nonwrap(Mock *mk)
{
    /* Test behaviour when printing characters hit end of line without wrap.
     * The wrapnext flag is never set in this mode. */
    mk->ucsdata->line_codepage = CP_UTF8;

    /* Print 'abc' without enough space for the c */
    reset(mk);
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = false;
    /* The 'a' prints without anything unusual happening */
    term_datapl(mk->term, PTRLEN_LITERAL("a"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    /* The 'b' prints, leaving the cursor where it is */
    term_datapl(mk->term, PTRLEN_LITERAL("b"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 79, 0).chr, CSET_ASCII | 'b');
    /* The 'c' overwrites the b */
    term_datapl(mk->term, PTRLEN_LITERAL("c"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    IEQUAL(get_termchar(mk->term, 79, 0).chr, CSET_ASCII | 'c');
    /* Since wrapnext was never set, backspacing returns us to the a */
    term_datapl(mk->term, PTRLEN_LITERAL("\b"));
    IEQUAL(mk->term->curs.x, 78);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);

    /* Now try it with a double-width character in place of ab */
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = false;
    /* The DW character occupies the rightmost two columns */
    term_datapl(mk->term, PTRLEN_LITERAL("\xEA\xB0\x80"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, 0xAC00);
    IEQUAL(get_termchar(mk->term, 79, 0).chr, UCSWIDE);
    /* The 'c' must overprint the RHS of the DW char, clearing the LHS */
    term_datapl(mk->term, PTRLEN_LITERAL("c"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | ' ');
    IEQUAL(get_termchar(mk->term, 79, 0).chr, CSET_ASCII | 'c');

    /* Now put the DW char in place of the bc */
    reset(mk);
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = false;
    /* The 'a' prints as before */
    term_datapl(mk->term, PTRLEN_LITERAL("a"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    /* The DW char won't fit, so turns into U+FFFD REPLACEMENT CHARACTER */
    term_datapl(mk->term, PTRLEN_LITERAL("\xEA\xB0\x80"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | 'a');
    IEQUAL(get_termchar(mk->term, 79, 0).chr, 0xFFFD);

    /* Just for completeness, try both of those together */
    reset(mk);
    mk->term->curs.x = 78;
    mk->term->curs.y = 0;
    mk->term->wrap = false;
    /* First DW character occupies the rightmost columns */
    term_datapl(mk->term, PTRLEN_LITERAL("\xEA\xB0\x80"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, 0xAC00);
    IEQUAL(get_termchar(mk->term, 79, 0).chr, UCSWIDE);
    /* Second DW char becomes U+FFFD, overwriting RHS of the first one */
    term_datapl(mk->term, PTRLEN_LITERAL("\xEA\xB0\x81"));
    IEQUAL(mk->term->curs.x, 79);
    IEQUAL(mk->term->curs.y, 0);
    IEQUAL(mk->term->wrapnext, 0);
    IEQUAL(get_lineattr(mk->term, 0), 0);
    IEQUAL(get_termchar(mk->term, 78, 0).chr, CSET_ASCII | ' ');
    IEQUAL(get_termchar(mk->term, 79, 0).chr, 0xFFFD);
}

static void test_wintitle(Mock *mk)
{
    reset(mk);
    term_datapl(mk->term, PTRLEN_LITERAL("\033]0;foo\033\\"));
    term_update(mk->term);
    SEQUAL(mk->title->s, "foo");
    term_datapl(mk->term, PTRLEN_LITERAL("\033]0;bar\007"));
    term_update(mk->term);
    SEQUAL(mk->title->s, "bar");

    /* Regression test for a bug in which a DCS string was
     * accidentally treated as a title-setting OSC 0. We expect that
     * this is not a window-title setting sequence, and leaves the
     * title unchanged. */
    term_datapl(mk->term, PTRLEN_LITERAL("\033Pzz\033\\"));
    term_update(mk->term);
    SEQUAL(mk->title->s, "bar");
}

/*
 * Send a far2l request, whose payload is given as a string literal so
 * that it can contain NULs, and check the reply. Payloads read
 * backwards: the last byte is the request id, and the one before it is
 * the command.
 */
static void far2l_request_pl(Mock *mk, ptrlen payload)
{
    strbuf_clear(mk->sent);
    strbuf_clear(mk->clip_log);
    strbuf *req = strbuf_new();
    put_dataz(req, "\033_far2l:");
    base64_encode_bs(BinarySink_UPCAST(req), payload, 0);
    put_byte(req, '\007');
    term_datapl(mk->term, ptrlen_from_strbuf(req));
    strbuf_free(req);
}

static void check_far2l_reply(Mock *mk, const char *file, int line,
                              ptrlen expected)
{
    strbuf *sb = strbuf_new();
    put_dataz(sb, "\033_far2l");
    base64_encode_bs(BinarySink_UPCAST(sb), expected, 0);
    put_byte(sb, '\007');
    check_sequal(mk, file, line, mk->sent->s, sb->s);
    strbuf_free(sb);
}

#define FAR2L_REQUEST(lit) far2l_request_pl(mk, PTRLEN_LITERAL(lit))
#define FAR2L_REPLY(lit) \
    check_far2l_reply(mk, __FILE__, __LINE__, PTRLEN_LITERAL(lit))
#define ZERO16 "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"

static void far2l_start(Mock *mk, int clip_access)
{
    conf_set_int(mk->conf, CONF_shared_clipboard, clip_access);
    term_reconfig(mk->term, mk->conf);
    reset(mk);
    strbuf_clear(mk->sent);
    strbuf_clear(mk->clip_log);
    term_datapl(mk->term, PTRLEN_LITERAL("\033_far2l1\033\\"));
}

static void test_far2l(Mock *mk)
{
    mk->ucsdata->line_codepage = CP_UTF8;

    /* Ignore requests before the extensions are enabled, and other
     * people's APC sequences */
    reset(mk);
    IEQUAL(mk->term->far2l_enabled, false);
    FAR2L_REQUEST("p\x07");
    SEQUAL(mk->sent->s, "");
    term_datapl(mk->term, PTRLEN_LITERAL("\033_Gunrelated\033\\"));
    SEQUAL(mk->sent->s, "");

    /* Enable, disable, and reset. None of it should be displayed. */
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    SEQUAL(mk->sent->s, "\033_far2lok\007");
    IEQUAL(mk->term->far2l_enabled, true);
    IEQUAL(mk->term->curs.x, 0);
    term_datapl(mk->term, PTRLEN_LITERAL("\033_far2l0\007"));
    IEQUAL(mk->term->far2l_enabled, false);
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    term_pwron(mk->term, true);
    IEQUAL(mk->term->far2l_enabled, false);

    /* Simple requests, known and unknown, and with no reply wanted */
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    FAR2L_REQUEST("p\x07");
    FAR2L_REPLY("\0\x18\x07");
    FAR2L_REQUEST("?\x08");
    FAR2L_REPLY(ZERO16 "\x08");
    FAR2L_REQUEST("p\0");
    SEQUAL(mk->sent->s, "");

    /* Clipboard operations. Data in two formats stored in the same
     * session should only empty the clipboard once. */
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    FAR2L_REPLY("\x01\x01");
    SEQUAL(mk->clip_log->s, "");
    FAR2L_REQUEST("hello\x05\0\0\0\x01\0\0\0sc\x02");
    FAR2L_REPLY("\x01\x02");
    SEQUAL(mk->clip_log->s, "empty;set(1,hello);");
    FAR2L_REQUEST("V\x01\0\0\0\x23\xC1\0\0sc\x03");
    FAR2L_REPLY("\x01\x03");
    SEQUAL(mk->clip_log->s, "set(c123,V);");
    FAR2L_REQUEST("cc\x04");
    FAR2L_REPLY("\x01\x04");
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    FAR2L_REQUEST("ec\x05");
    FAR2L_REPLY("\x01\x05");
    SEQUAL(mk->clip_log->s, "empty;");
    FAR2L_REQUEST("x\x01\0\0\0\x01\0\0\0sc\x06");
    SEQUAL(mk->clip_log->s, "set(1,x);");
    FAR2L_REQUEST("\x01\0\0\0gc\x07");
    FAR2L_REPLY("secret\x06\0\0\0\x07");
    FAR2L_REQUEST("\x01\0\0\0ac\x08");
    FAR2L_REPLY("\x01\x08");
    FAR2L_REQUEST("Fmt\x03\0\0\0rc\x09");
    FAR2L_REPLY("\x23\xC1\0\0\x09");
    SEQUAL(mk->clip_log->s, "register(Fmt);");

    /* Malformed requests: bad lengths, truncated at every point, and
     * invalid base64. All but the last must still get a reply, and
     * none may touch the clipboard. */
    FAR2L_REQUEST("Fmt\xFF\xFF\xFF\x7Frc\x0A");
    FAR2L_REPLY("\0\0\0\0\x0A");
    SEQUAL(mk->clip_log->s, "");
    FAR2L_REQUEST("Fmt\xFF\xFF\xFF\xFFrc\x0A");
    FAR2L_REPLY("\0\0\0\0\x0A");
    FAR2L_REQUEST("hello\x06\0\0\0\x01\0\0\0sc\x0B");
    FAR2L_REPLY("\0\x0B");
    SEQUAL(mk->clip_log->s, "");
    FAR2L_REQUEST("\0\0sc\x0C");
    FAR2L_REPLY("\0\x0C");
    FAR2L_REQUEST("gc\x0D");
    FAR2L_REPLY("\0\0\0\0\x0D");
    FAR2L_REQUEST("c\x0E");
    FAR2L_REPLY(ZERO16 "\x0E");
    FAR2L_REQUEST("\x0F");
    FAR2L_REPLY("\x0F");
    FAR2L_REQUEST("");
    SEQUAL(mk->sent->s, "");
    term_datapl(mk->term, PTRLEN_LITERAL("\033_far2l:!!!!\007"));
    SEQUAL(mk->sent->s, "");

    /* Limit on registering clipboard formats */
    for (int i = 0; i < 100; i++)
        FAR2L_REQUEST("Fmt\x03\0\0\0rc\x09");
    FAR2L_REPLY("\0\0\0\0\x09");
    SEQUAL(mk->clip_log->s, "");

    /* No access to the clipboard if it's disabled */
    far2l_start(mk, SHARED_CLIPBOARD_DISABLED);
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    FAR2L_REPLY("\xFF\x01");
    FAR2L_REQUEST("\x01\0\0\0gc\x02");
    FAR2L_REPLY("\0\0\0\0\x02");
    FAR2L_REQUEST("\x01\0\0\0ac\x02");
    FAR2L_REPLY("\0\x02");
    SEQUAL(mk->clip_log->s, "");

    /* Asking the user, who agrees: no access until they're asked, only
     * ask once, and ask again next time far2l starts. */
    mk->clip_answer = true;
    far2l_start(mk, SHARED_CLIPBOARD_ASK);
    FAR2L_REQUEST("\x01\0\0\0gc\x02");
    FAR2L_REPLY("\0\0\0\0\x02");
    FAR2L_REQUEST("ec\x02");
    FAR2L_REPLY("\0\x02");
    SEQUAL(mk->clip_log->s, "");
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    FAR2L_REPLY("\x01\x01");
    SEQUAL(mk->clip_log->s, "ask;");
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    SEQUAL(mk->clip_log->s, "");
    FAR2L_REQUEST("\x01\0\0\0gc\x02");
    FAR2L_REPLY("secret\x06\0\0\0\x02");
    term_datapl(mk->term, PTRLEN_LITERAL("\033_far2l1\007"));
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    SEQUAL(mk->clip_log->s, "ask;");

    /* If the user refuses, that sticks until the terminal is reset */
    mk->clip_answer = false;
    far2l_start(mk, SHARED_CLIPBOARD_ASK);
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    FAR2L_REPLY("\xFF\x01");
    SEQUAL(mk->clip_log->s, "ask;");
    term_datapl(mk->term, PTRLEN_LITERAL("\033_far2l0\007\033_far2l1\007"));
    FAR2L_REQUEST("id\x02\0\0\0oc\x01");
    FAR2L_REPLY("\xFF\x01");
    SEQUAL(mk->clip_log->s, "");

    /* Data much bigger than the normal OSC limit, after which we should
     * release the memory */
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    size_t len = 3000000;
    strbuf *big = strbuf_new();
    memset(strbuf_append(big, len), 'x', len);
    for (int i = 0; i < 4; i++)
        put_byte(big, (len >> (8*i)) & 0xFF);
    put_datapl(big, PTRLEN_LITERAL("\x01\0\0\0sc\x03"));
    far2l_request_pl(mk, ptrlen_from_strbuf(big));
    FAR2L_REPLY("\x01\x03");
    SEQUAL(mk->clip_log->s, "empty;set(1,len=3000000);");
    IEQUAL(mk->term->osc_size, OSC_STR_MAX);

    /* But other OSC-like sequences are still limited in size, and
     * aborting a big one doesn't break anything */
    strbuf_clear(mk->title);
    term_datapl(mk->term, PTRLEN_LITERAL("\033]0;"));
    term_datapl(mk->term, ptrlen_from_strbuf(big));
    IEQUAL(mk->term->osc_size, OSC_STR_MAX);
    term_datapl(mk->term, PTRLEN_LITERAL("\r\033_far2l:"));
    for (int i = 0; i < 100; i++)
        term_datapl(mk->term, PTRLEN_LITERAL("0123456789012345678901234567"
                                             "8901234567890123456789"));
    term_datapl(mk->term, PTRLEN_LITERAL("\r"));
    strbuf_free(big);
    FAR2L_REQUEST("p\x07");
    FAR2L_REPLY("\0\x18\x07");

    /* Cursor shapes, which revert when far2l exits or the terminal is
     * reset. Only the cell containing the cursor should be redrawn. */
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    IEQUAL(mk->term->far2l_cursor, FAR2L_CURSOR_DEFAULT);
    for (int i = 0; i < mk->term->rows; i++)
        for (int j = 0; j < mk->term->cols; j++)
            mk->term->disptext[i]->chars[j].attr = ATTR_DEFAULT;
    mk->term->disptext[2]->chars[3].attr = ATTR_DEFAULT | ATTR_ACTCURS;
    FAR2L_REQUEST("\x0Fh\0");
    SEQUAL(mk->sent->s, "");
    IEQUAL(mk->term->far2l_cursor, FAR2L_CURSOR_SMALL);
    IEQUAL(mk->term->disptext[2]->chars[3].attr & ATTR_INVALID, ATTR_INVALID);
    IEQUAL(mk->term->disptext[2]->chars[4].attr, ATTR_DEFAULT);
    FAR2L_REQUEST("\x63h\x01");
    FAR2L_REPLY("\x01");
    IEQUAL(mk->term->far2l_cursor, FAR2L_CURSOR_BIG);
    FAR2L_REQUEST("h\0");               /* height missing */
    IEQUAL(mk->term->far2l_cursor, FAR2L_CURSOR_BIG);
    term_datapl(mk->term, PTRLEN_LITERAL("\033_far2l0\007"));
    IEQUAL(mk->term->far2l_cursor, FAR2L_CURSOR_DEFAULT);
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    FAR2L_REQUEST("\x63h\0");
    term_pwron(mk->term, true);
    IEQUAL(mk->term->far2l_cursor, FAR2L_CURSOR_DEFAULT);

    /* Notifications, which don't need permission to use the clipboard */
    far2l_start(mk, SHARED_CLIPBOARD_DISABLED);
    FAR2L_REQUEST("text\x04\0\0\0title\x05\0\0\0n\0");
    SEQUAL(mk->sent->s, "");
    SEQUAL(mk->clip_log->s, "notify(title,text);");
    FAR2L_REQUEST("text\x05\0\0\0title\x05\0\0\0n\x01");
    FAR2L_REPLY("\x01");
    SEQUAL(mk->clip_log->s, "");
    FAR2L_REQUEST("text\x04\0\0\0title\xFF\xFF\xFF\xFFn\x01");
    FAR2L_REPLY("\x01");
    SEQUAL(mk->clip_log->s, "");

    /* A front end without support shouldn't claim to have it */
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    reset(mk);
    strbuf_clear(mk->sent);
    TermWinVtable unsupported_vt = mock_termwin_vt;
    unsupported_vt.far2l = NULL;
    mk->tw.vt = &unsupported_vt;
    term_datapl(mk->term, PTRLEN_LITERAL("\033_far2l1\007"));
    SEQUAL(mk->sent->s, "");
    IEQUAL(mk->term->far2l_enabled, false);
    mk->tw.vt = &mock_termwin_vt;

    /* Sending an input event */
    far2l_start(mk, SHARED_CLIPBOARD_ENABLED);
    strbuf_clear(mk->sent);
    far2l_send_event(mk->term, PTRLEN_LITERAL("abc"));
    SEQUAL(mk->sent->s, "\033_f2lYWJj\007");
}

int main(void)
{
    Mock *mk = mock_new();
    mk->term = term_init(mk->conf, mk->ucsdata, &mk->tw);
    mk->ldisc = ldisc_create(mk->conf, mk->term, &mk->backend, &mk->seat);

    test_hello_world(mk);
    test_wrap(mk);
    test_nonwrap(mk);
    test_wintitle(mk);
    test_far2l(mk);

    bool failed = mk->any_test_failed;
    mock_free(mk);

    if (failed) {
        printf("Test suite FAILED!\n");
        return 1;
    } else {
        printf("Test suite passed\n");
        return 0;
    }
}
