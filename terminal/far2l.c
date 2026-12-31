/*
 * far2l.c: the platform-independent half of the far2l terminal
 * extensions, which let the far2l file manager receive full keyboard
 * events and share the local clipboard.
 *
 * Requests arrive from the server as APC sequences:
 *
 *     ESC _ far2l1 ST            enable the extensions
 *     ESC _ far2l0 ST            disable them
 *     ESC _ far2l: BASE64 ST     request, while enabled
 *
 * The base64 payload is a stack of little-endian values, serialised
 * bottom first, so that it is parsed backwards from its end. The top
 * item is a request id, and the next one a command. If the id is
 * nonzero then the client is blocked waiting for a reply carrying the
 * same id, so we must always send one, even if we don't understand
 * the request or don't like it.
 *
 * The protocol is documented in WinPort/FarTTY.h in the far2l source:
 * https://github.com/elfmz/far2l/blob/master/WinPort/FarTTY.h
 *
 * Everything in here is parsing data controlled by the server (or by
 * whoever wrote the file the user just ran 'cat' on), so all access to
 * the payload goes through the bounds-checked pop functions below.
 *
 * Based on the original implementation by Ivan Sorokin (unxed) in
 * https://github.com/unxed/putty4far2l
 */

#include <assert.h>
#include <limits.h>
#include <string.h>

#include "putty.h"
#include "terminal.h"

/* Longest clipboard format name we'll register for a client. */
#define FORMAT_NAME_MAX 255

/* Registered clipboard formats are a finite resource shared by the
 * whole desktop session and are never freed, so don't let one
 * terminal use an unlimited number. far2l itself needs very few. */
#define FORMAT_REGISTER_MAX 64

typedef struct Stack {
    const unsigned char *data;
    size_t len;
    bool err;
} Stack;

static ptrlen pop_data(Stack *st, size_t len)
{
    if (st->err || len > st->len) {
        st->err = true;
        return make_ptrlen("", 0);
    }
    st->len -= len;
    return make_ptrlen(st->data + st->len, len);
}

static unsigned char pop_byte(Stack *st)
{
    ptrlen pl = pop_data(st, 1);
    return st->err ? 0 : *(const unsigned char *)pl.ptr;
}

static uint32_t pop_uint32(Stack *st)
{
    ptrlen pl = pop_data(st, 4);
    return st->err ? 0 : GET_32BIT_LSB_FIRST(pl.ptr);
}

static void push_uint32(strbuf *sb, uint32_t value)
{
    unsigned char buf[4];
    PUT_32BIT_LSB_FIRST(buf, value);
    put_data(sb, buf, 4);
}

static void push_zeroes(strbuf *sb, size_t len)
{
    while (len-- > 0)
        put_byte(sb, 0);
}

static void far2l_send(Terminal *term, const char *prefix, ptrlen payload)
{
    if (!term->ldisc)
        return;

    strbuf *out = strbuf_new_nm();
    put_datapl(out, ptrlen_from_asciz(prefix));
    base64_encode_bs(BinarySink_UPCAST(out), payload, 0);
    put_byte(out, '\007');
    ldisc_send(term->ldisc, out->s, out->len, false);
    strbuf_free(out);
}

/*
 * Send an input event (e.g. a keypress) to the client.
 */
void far2l_send_event(Terminal *term, ptrlen event)
{
    far2l_send(term, "\033_f2l", event);
}

static void set_cursor(Terminal *term, Far2lCursor cursor)
{
    if (term->far2l_cursor != cursor) {
        term->far2l_cursor = cursor;
        term_invalidate_cursor(term);
    }
}

/*
 * Forget everything about the current far2l session, on terminal
 * reset or reconfiguration.
 */
void far2l_reset(Terminal *term)
{
    term->far2l_enabled = false;
    set_cursor(term, FAR2L_CURSOR_DEFAULT);
    far2l_reset_clipboard(term);
}

void far2l_reset_clipboard(Terminal *term)
{
    term->far2l_clip_access = conf_get_int(term->conf, CONF_shared_clipboard);
    term->far2l_clip_emptied = false;
}

static const Far2lWinVtable *clip_vt(Terminal *term)
{
    return term->win->vt->far2l;
}

static bool clip_allowed(Terminal *term)
{
    return (clip_vt(term) &&
            term->far2l_clip_access == SHARED_CLIPBOARD_ENABLED);
}

/*
 * Weaker condition for the two operations which reveal and change
 * nothing of interest. far2l can do these before opening the
 * clipboard, i.e. before we've had a chance to ask the user.
 */
static bool clip_not_refused(Terminal *term)
{
    return (clip_vt(term) &&
            term->far2l_clip_access != SHARED_CLIPBOARD_DISABLED);
}

static void do_clipboard(Terminal *term, Stack *st, strbuf *reply)
{
    const Far2lWinVtable *vt = clip_vt(term);

    switch (pop_byte(st)) {
      case 'o': {                      /* open */
        /* The argument is a string identifying the client, which we
         * could use to remember the user's choice, but we don't. */
        if (vt && term->far2l_clip_access == SHARED_CLIPBOARD_ASK) {
            /*
             * The answer lasts until far2l next starts up, in the
             * case of 'yes'; but 'no' is remembered until the
             * terminal is reset or reconfigured, so that a server
             * can't just keep on asking.
             */
            term->far2l_clip_access =
                vt->clip_ask(term->win) ? SHARED_CLIPBOARD_ENABLED :
                SHARED_CLIPBOARD_DISABLED;
        }
        term->far2l_clip_emptied = false;
        put_byte(reply, clip_allowed(term) ? 1 : 0xFF);
        break;
      }

      case 'c':                        /* close */
        put_byte(reply, 1);
        break;

      case 'e': {                      /* empty */
        bool ok = clip_allowed(term) && vt->clip_empty(term->win);
        if (ok)
            term->far2l_clip_emptied = true;
        put_byte(reply, ok);
        break;
      }

      case 'a': {                      /* is a format available? */
        uint32_t format = pop_uint32(st);
        put_byte(reply, (!st->err && clip_not_refused(term) &&
                         vt->clip_available(term->win, format)));
        break;
      }

      case 'r': {                      /* register a format by name */
        uint32_t format = 0;
        ptrlen name = pop_data(st, pop_uint32(st));
        if (!st->err && name.len > 0 && name.len <= FORMAT_NAME_MAX &&
            clip_not_refused(term) &&
            term->far2l_formats_registered < FORMAT_REGISTER_MAX) {
            char *namez = mkstr(name);
            format = vt->clip_register_format(term->win, namez);
            sfree(namez);
            term->far2l_formats_registered++;
        }
        push_uint32(reply, format);
        break;
      }

      case 's': {                      /* set data */
        bool ok = false;
        uint32_t format = pop_uint32(st);
        ptrlen data = pop_data(st, pop_uint32(st));
        if (!st->err && clip_allowed(term)) {
            /*
             * Some clients don't empty the clipboard before writing
             * to it, so do that for them. But only once each time the
             * clipboard is opened, because clients can also store the
             * same data in more than one format. (In particular, far2l
             * marks a vertical block by adding a second format.)
             */
            if (!term->far2l_clip_emptied)
                term->far2l_clip_emptied = vt->clip_empty(term->win);
            ok = vt->clip_set(term->win, format, data);
        }
        put_byte(reply, ok);
        break;
      }

      case 'g': {                      /* get data */
        uint32_t format = pop_uint32(st);
        strbuf *data = strbuf_new_nm();
        if (!st->err && clip_allowed(term) &&
            vt->clip_get(term->win, format, data) && data->len <= INT_MAX) {
            put_datapl(reply, ptrlen_from_strbuf(data));
            push_uint32(reply, data->len);
        } else {
            push_uint32(reply, 0);
        }
        strbuf_free(data);
        break;
      }

      default:                         /* unsupported */
        push_zeroes(reply, 16);
        break;
    }
}

static void do_request(Terminal *term, ptrlen payload)
{
    if (!base64_valid(payload))
        return;

    strbuf *request = base64_decode_sb(payload);
    strbuf *reply = strbuf_new_nm();
    Stack st[1];
    st->data = request->u;
    st->len = request->len;
    st->err = false;

    unsigned char id = pop_byte(st);
    unsigned char command = pop_byte(st);

    if (!st->err) {
        switch (command) {
          case 'c':
            do_clipboard(term, st, reply);
            break;

          case 'p':                    /* get colour depth */
            put_byte(reply, 0);        /* reserved */
            put_byte(reply, 24);
            break;

          case 'h': {                  /* set cursor height */
            /*
             * The height is a percentage. far2l uses this to show
             * whether its editor is in insert or overtype mode. This
             * is the same threshold it uses itself when translating
             * to other terminals' cursor control sequences.
             */
            unsigned char height = pop_byte(st);
            if (!st->err)
                set_cursor(term, height < 30 ? FAR2L_CURSOR_SMALL :
                           FAR2L_CURSOR_BIG);
            break;
          }

          case 'n': {                  /* desktop notification */
            ptrlen title = pop_data(st, pop_uint32(st));
            ptrlen text = pop_data(st, pop_uint32(st));
            if (!st->err)
                term->win->vt->far2l->notify(term->win, title, text);
            break;
          }

          default:
            /*
             * Everything else is unsupported. Many of these commands
             * expect no reply data. The rest expect various sizes of
             * integer in which zero means failure, so send enough
             * zeroes to satisfy any of them. The client ignores any
             * it didn't want.
             */
            push_zeroes(reply, 16);
            break;
        }
    }

    if (id) {
        put_byte(reply, id);
        far2l_send(term, "\033_far2l", ptrlen_from_strbuf(reply));
    }

    strbuf_free(reply);
    strbuf_free(request);
}

/*
 * Handle a complete APC sequence, if it's one of ours.
 */
void far2l_apc(Terminal *term, ptrlen apc)
{
    if (!ptrlen_startswith(apc, PTRLEN_LITERAL(FAR2L_APC_PREFIX), &apc))
        return;

    /* If this front end has no support for the extensions, don't tell
     * the client we have them */
    if (!term->win->vt->far2l)
        return;

    if (ptrlen_startswith(apc, PTRLEN_LITERAL("1"), NULL)) {
        static const char ack[] = "\033_far2lok\007";
        term->far2l_enabled = true;
        set_cursor(term, FAR2L_CURSOR_DEFAULT);
        if (term->far2l_clip_access != SHARED_CLIPBOARD_DISABLED)
            far2l_reset_clipboard(term);
        if (term->ldisc)
            ldisc_send(term->ldisc, ack, sizeof(ack) - 1, false);
    } else if (ptrlen_startswith(apc, PTRLEN_LITERAL("0"), NULL)) {
        term->far2l_enabled = false;
        set_cursor(term, FAR2L_CURSOR_DEFAULT);
        if (term->far2l_clip_access != SHARED_CLIPBOARD_DISABLED)
            far2l_reset_clipboard(term);
    } else if (ptrlen_startswith(apc, PTRLEN_LITERAL(":"), &apc)) {
        if (term->far2l_enabled)
            do_request(term, apc);
    }
}
