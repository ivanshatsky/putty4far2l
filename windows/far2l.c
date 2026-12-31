/*
 * far2l.c: the Windows half of the far2l terminal extensions, i.e.
 * access to the clipboard, and encoding of keyboard events. See
 * terminal/far2l.c for the protocol.
 *
 * Based on the original implementation by Ivan Sorokin (unxed) in
 * https://github.com/unxed/putty4far2l, with clipboard fixes by
 * Aleksoid1978.
 */

#include <assert.h>
#include <limits.h>
#include <string.h>

#include "putty.h"
#include "terminal.h"
#include "win-gui-seat.h"

/* Smallest id returned by RegisterClipboardFormat */
#define CF_REGISTERED_MIN 0xC000
#define CF_REGISTERED_MAX 0xFFFF

static HWND termwin_hwnd(TermWin *tw)
{
    return container_of(tw, WinGuiSeat, termwin)->term_hwnd;
}

/*
 * In the far2l protocol, CF_TEXT means UTF-8 and CF_UNICODETEXT means
 * UTF-32. Locally we store both as Windows's UTF-16 CF_UNICODETEXT.
 * Other than that, we only permit registered formats, whose contents
 * we pass through untouched. The remaining predefined formats aren't
 * even all represented as global memory blocks.
 */
static bool map_format(uint32_t format, UINT *local)
{
    if (format == CF_TEXT || format == CF_UNICODETEXT) {
        *local = CF_UNICODETEXT;
        return true;
    }
    if (format >= CF_REGISTERED_MIN && format <= CF_REGISTERED_MAX) {
        *local = format;
        return true;
    }
    return false;
}

static bool far2l_clip_ask(TermWin *tw)
{
    char *title = dupprintf("%s Clipboard Access", appname);
    /* Default to 'No', in case the user was in the middle of typing
     * something when this popped up. */
    int button = message_box(
        termwin_hwnd(tw),
        "A program running in this session wants to share your clipboard,\n"
        "using the far2l terminal extensions.\n\n"
        "If you allow this, it will be able to read and replace the contents\n"
        "of your clipboard at any time until it exits.\n\n"
        "Allow access to the clipboard?",
        title, MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2, false, 0);
    sfree(title);
    return button == IDYES;
}

static uint32_t far2l_clip_register_format(TermWin *tw, const char *name)
{
    return RegisterClipboardFormatA(name);
}

static bool far2l_clip_available(TermWin *tw, uint32_t format)
{
    UINT local;
    return map_format(format, &local) && IsClipboardFormatAvailable(local);
}

static bool far2l_clip_empty(TermWin *tw)
{
    WinGuiSeat *wgs = container_of(tw, WinGuiSeat, termwin);
    if (!OpenClipboard(wgs->term_hwnd))
        return false;
    /* If we already own the clipboard, this sends WM_DESTROYCLIPBOARD
     * to our own window, which would call back into the terminal code
     * that's in the middle of calling us. */
    wgs->ignore_clip = true;
    bool ok = EmptyClipboard();
    wgs->ignore_clip = false;
    CloseClipboard();
    return ok;
}

static HGLOBAL global_from_data(const void *data, size_t len)
{
    /* Zero-size global memory blocks are special, so avoid them */
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, len ? len : 1);
    if (!h)
        return NULL;
    void *p = GlobalLock(h);
    if (!p) {
        GlobalFree(h);
        return NULL;
    }
    memcpy(p, data, len);
    GlobalUnlock(h);
    return h;
}

static HGLOBAL global_from_utf8(ptrlen data)
{
    const char *nul = data.len ? memchr(data.ptr, '\0', data.len) : NULL;
    if (nul)
        data.len = nul - (const char *)data.ptr;
    if (data.len > INT_MAX)
        return NULL;

    int wlen = 0;
    if (data.len) {
        wlen = MultiByteToWideChar(CP_UTF8, 0, data.ptr, (int)data.len, NULL, 0);
        if (wlen <= 0)
            return NULL;
    }
    wchar_t *wtext = snewn((size_t)wlen + 1, wchar_t);
    if (wlen)
        MultiByteToWideChar(CP_UTF8, 0, data.ptr, (int)data.len, wtext, wlen);
    wtext[wlen] = L'\0';
    HGLOBAL h = global_from_data(wtext, ((size_t)wlen + 1) * sizeof(wchar_t));
    sfree(wtext);
    return h;
}

static HGLOBAL global_from_utf32(ptrlen data)
{
    size_t nchars = data.len / 4, wlen = 0;
    const unsigned char *p = data.ptr;
    wchar_t *wtext = snewn(2 * nchars + 1, wchar_t);
    for (size_t i = 0; i < nchars; i++) {
        uint32_t c = GET_32BIT_LSB_FIRST(p + 4 * i);
        if (!c)
            break;
        if (c > 0x10FFFF)
            c = 0xFFFD;
        if (c >= 0x10000) {
            wtext[wlen++] = HIGH_SURROGATE_OF(c);
            wtext[wlen++] = LOW_SURROGATE_OF(c);
        } else {
            wtext[wlen++] = c;
        }
    }
    wtext[wlen] = L'\0';
    HGLOBAL h = global_from_data(wtext, (wlen + 1) * sizeof(wchar_t));
    sfree(wtext);
    return h;
}

static bool far2l_clip_set(TermWin *tw, uint32_t format, ptrlen data)
{
    UINT local;
    if (!map_format(format, &local))
        return false;

    HGLOBAL h = (format == CF_TEXT ? global_from_utf8(data) :
                 format == CF_UNICODETEXT ? global_from_utf32(data) :
                 global_from_data(data.ptr, data.len));
    if (!h)
        return false;

    bool ok = false;
    if (OpenClipboard(termwin_hwnd(tw))) {
        ok = SetClipboardData(local, h) != NULL;
        CloseClipboard();
    }
    if (!ok)
        GlobalFree(h);      /* on success, it belongs to the clipboard */
    return ok;
}

static void put_utf32(strbuf *out, uint32_t c)
{
    unsigned char buf[4];
    PUT_32BIT_LSB_FIRST(buf, c);
    put_data(out, buf, 4);
}

static bool far2l_clip_get(TermWin *tw, uint32_t format, strbuf *out)
{
    UINT local;
    if (!map_format(format, &local) || !OpenClipboard(termwin_hwnd(tw)))
        return false;

    bool ok = false;
    HGLOBAL h = GetClipboardData(local);
    void *p = h ? GlobalLock(h) : NULL;
    if (p) {
        size_t size = GlobalSize(h);

        if (local != CF_UNICODETEXT) {
            put_data(out, p, size);
            ok = true;
        } else {
            const wchar_t *w = (const wchar_t *)p;
            size_t wlen = wcsnlen(w, size / sizeof(wchar_t));

            if (format == CF_UNICODETEXT) {
                for (size_t i = 0; i < wlen; i++) {
                    uint32_t c = w[i];
                    if (i + 1 < wlen && IS_SURROGATE_PAIR(w[i], w[i+1])) {
                        c = FROM_SURROGATES(w[i], w[i+1]);
                        i++;
                    }
                    put_utf32(out, c);
                }
                put_utf32(out, 0);
                ok = true;
            } else if (wlen <= INT_MAX) {
                int len = wlen ? WideCharToMultiByte(
                    CP_UTF8, 0, w, (int)wlen, NULL, 0, NULL, NULL) : 0;
                if (len > 0)
                    WideCharToMultiByte(CP_UTF8, 0, w, (int)wlen,
                                        strbuf_append(out, len), len,
                                        NULL, NULL);
                put_byte(out, 0);
                ok = (len > 0 || wlen == 0);
            }
        }
        GlobalUnlock(h);
    }
    CloseClipboard();
    return ok;
}

const Far2lWinVtable windows_far2l_vt = {
    .clip_ask = far2l_clip_ask,
    .clip_register_format = far2l_clip_register_format,
    .clip_available = far2l_clip_available,
    .clip_empty = far2l_clip_empty,
    .clip_set = far2l_clip_set,
    .clip_get = far2l_clip_get,
};

/*
 * Extra modifier flags, not defined by the Windows console API, which
 * has no way to tell the two Shift keys apart. The values follow
 * https://github.com/microsoft/terminal/issues/337
 *
 * The assignment to the physical keys looks backwards, but it's what
 * all previous versions have sent.
 */
#define FAR2L_LSHIFT_PRESSED 0x0400
#define FAR2L_RSHIFT_PRESSED 0x0200

static inline bool key_down(int vk)
{
    return GetKeyState(vk) & 0x8000;
}

static inline bool key_toggled(int vk)
{
    return GetKeyState(vk) & 1;
}

/*
 * Handle a keyboard message (WM_KEYDOWN and friends) by sending it to
 * far2l, if far2l has asked us to. Returns false if it hasn't, in
 * which case the caller should process the key normally.
 */
bool far2l_key_event(WinGuiSeat *wgs, UINT message, WPARAM wParam,
                     LPARAM lParam)
{
    if (!wgs->term || !wgs->term->far2l_enabled || !wgs->ldisc)
        return false;

    unsigned repeat = LOWORD(lParam);
    unsigned vkey = LOWORD(wParam);
    unsigned scancode = HIWORD(lParam) & 0xFF;
    bool down = (message == WM_KEYDOWN || message == WM_SYSKEYDOWN);

    switch (vkey) {
      case VK_TAB: case VK_BACK: case VK_ESCAPE: case VK_DELETE:
        /* works around trouble with far2l's editor autocomplete plugin */
      case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
        /* works around strange behaviour of Alt + arrow keys */
        scancode = 0;
        break;
    }

    DWORD ctrl = 0;
    if (key_down(VK_LCONTROL))
        ctrl |= LEFT_CTRL_PRESSED;
    if (key_down(VK_RCONTROL))
        ctrl |= RIGHT_CTRL_PRESSED;
    if (key_down(VK_LMENU))
        ctrl |= LEFT_ALT_PRESSED;
    if (key_down(VK_RMENU))
        ctrl |= RIGHT_ALT_PRESSED;
    if (key_down(VK_SHIFT))
        ctrl |= SHIFT_PRESSED;
    if (key_down(VK_LSHIFT))
        ctrl |= SHIFT_PRESSED | FAR2L_LSHIFT_PRESSED;
    if (key_down(VK_RSHIFT))
        ctrl |= SHIFT_PRESSED | FAR2L_RSHIFT_PRESSED;
    if (HIWORD(lParam) & KF_EXTENDED)
        ctrl |= ENHANCED_KEY;
    if (key_toggled(VK_NUMLOCK))
        ctrl |= NUMLOCK_ON;
    if (key_toggled(VK_SCROLL))
        ctrl |= SCROLLLOCK_ON;
    if (key_toggled(VK_CAPITAL))
        ctrl |= CAPSLOCK_ON;

    BYTE keystate[256];
    WCHAR text[5] = {0};
    if (GetKeyboardState(keystate))
        ToUnicode(vkey, MapVirtualKey(vkey, MAPVK_VK_TO_VSC), keystate,
                  text, 4, 0);

    unsigned char event[15];
    PUT_16BIT_LSB_FIRST(event, repeat);
    PUT_16BIT_LSB_FIRST(event + 2, vkey);
    PUT_16BIT_LSB_FIRST(event + 4, scancode);
    PUT_32BIT_LSB_FIRST(event + 6, ctrl);
    PUT_32BIT_LSB_FIRST(event + 10, (uint32_t)text[0]);
    event[14] = down ? 'K' : 'k';
    far2l_send_event(wgs->term, make_ptrlen(event, sizeof(event)));
    return true;
}
