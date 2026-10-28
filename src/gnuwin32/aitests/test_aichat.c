/* Harness for the non-GUI half of aichat.c.
 *
 * aichat.c is included verbatim so that its static functions are
 * reachable.  Everything GraphApp or R provides is stubbed out; the
 * stubs are enough because the code under test never draws anything.
 */

#define WIN32_LEAN_AND_MEAN 1
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "graphapp/ga.h"
#include "graphapp/graphapp.h"

#include <stdio.h>
#define GA_EXTERN
#include "graphapp/internal.h"
#include "stubs.h"

#include "aichat.c"

/* Stubs that need types from rui.h / console.h, which aichat.c includes
   and which have no include guards: hence after it. */
window RConsole = NULL;
int RguiMDI = 0;
/* Declared by the stand-in graphapp/stdimg.h next to this file. */
image open_image, copy_image, paste_image, stop_image, console_image;
control GA_newtoolbar(int h) { (void)h; return STUB; }
button  GA_newtoolbutton(image i, rect r, actionfn f) { (void)i; (void)r; (void)f; return STUB; }
int     GA_addtooltip(control c, const char *t) { (void)c; (void)t; return 1; }
void menueditornew(control m) { (void)m; }
void menueditoropen(control m) { (void)m; }
void menuconfig(control m) { (void)m; }
int  RguiPackageMenu(PkgMenuItems p) { (void)p; return 0; }
void pkgmenuact(PkgMenuItems p) { (void)p; }
int  RguiCommonHelp(menu m, HelpMenuItems h) { (void)m; (void)h; return 0; }
void helpmenuact(HelpMenuItems h) { (void)h; }
char *consoletailtext(console c, int n) { (void)c; (void)n; return NULL; }
char *editor_top_text(char *t, size_t n) { (void)t; (void)n; return NULL; }
int   editor_insert_top(const char *x, char *t, size_t n) { (void)x; (void)t; (void)n; return 0; }
textbox GA_newrichtextarea(const char *t, rect r) { (void)t; (void)r; return STUB; }
int pointsize = 10;
unsigned char *aiplot_pixels(HWND h, int n, int *w, int *hh, int *s)
{ (void)h; (void)n; (void)w; (void)hh; (void)s; return NULL; }

/* ---- assertions -------------------------------------------------- */
static int failures = 0;

static void t_ok(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) failures++;
}

static void t_str(const char *what, const char *got, const char *want)
{
    int ok = got && want && !strcmp(got, want);
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) {
        failures++;
        printf("     want [%s]\n     got  [%s]\n", want ? want : "(null)",
               got ? got : "(null)");
    }
}

/* ---- unit tests -------------------------------------------------- */

static void test_json(void)
{
    char *v;

    v = json_find_string("{\"a\":\"one\",\"b\":\"two\"}", "b");
    t_str("json_find_string: plain key", v, "two"); free(v);

    /* the key name also appears as a value; must not be matched there */
    v = json_find_string("{\"x\":\"content\",\"content\":\"real\"}", "content");
    t_str("json_find_string: key name inside a value", v, "real"); free(v);

    v = json_find_string("{\"content\":\"a\\nb\\t\\\"q\\\"\\\\z\"}", "content");
    t_str("json_find_string: escapes", v, "a\nb\t\"q\"\\z"); free(v);

    /* é and a surrogate pair for U+1F600 */
    v = json_find_string("{\"content\":\"\\u00e9\\ud83d\\ude00\"}", "content");
    t_str("json_find_string: \\u and surrogate pair",
              v, "\xc3\xa9\xf0\x9f\x98\x80"); free(v);

    /* content: null is not a string, so nothing is produced */
    v = json_find_string("{\"delta\":{\"role\":\"assistant\",\"content\":null}}",
                         "content");
    t_ok("json_find_string: null value yields nothing", v == NULL); free(v);

    dynbuf b; db_init(&b);
    json_escape(&b, "a\"b\\c\nd\te");
    t_str("json_escape", b.s, "a\\\"b\\\\c\\nd\\te");
    db_free(&b);
}

static void test_think_filter(void)
{
    dynbuf raw; db_init(&raw);
    size_t emitted = 0;
    int in_think = 0;

    /* Feed it one character at a time: the worst case for tag splitting. */
    const char *src = "A<think>hidden</think>B<think>more</think>C";
    for (const char *p = src; *p; p++) {
        db_addn(&raw, p, 1);
        w_emit_filtered(&raw, &emitted, &in_think);
    }
    if (!in_think && emitted < raw.n)
        w_emit(raw.s + emitted, raw.n - emitted);

    ai_lock();
    char *got = g_pending.n ? db_release(&g_pending) : NULL;
    ai_unlock();
    t_str("think filter: tags split across every boundary", got, "ABC");
    free(got);
    db_free(&raw);
}

static void test_extract_code(void)
{
    char *c = ai_extract_code("blah\n```r\nx <- 1\n```\ntext\n```\ny <- 2\n```\n");
    t_str("ai_extract_code: two fenced blocks", c, "x <- 1\n\ny <- 2");
    free(c);

    c = ai_extract_code("no fences here");
    t_ok("ai_extract_code: no fenced block gives nothing", c == NULL);
    free(c);

    c = ai_extract_code("```r\nunterminated <- TRUE\n");
    t_str("ai_extract_code: unterminated fence", c, "unterminated <- TRUE");
    free(c);
}

/* ---- the transcript, on a real RichEdit control ------------------- */

/* Face name (UTF-8) and effects of the character at pos. */
static const char *face_at(HWND h, LONG pos, DWORD *effects)
{
    static char u8[LF_FACESIZE * 3];
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof cf);
    cf.cbSize = sizeof cf;
    re_select(h, pos, pos + 1);
    SendMessage(h, EM_GETCHARFORMAT, SCF_SELECTION, (LPARAM) &cf);
    WideCharToMultiByte(CP_UTF8, 0, cf.szFaceName, -1, u8, sizeof u8, NULL, NULL);
    if (effects) *effects = cf.dwEffects;
    return u8;
}

/* Position of the first occurrence of u8 in the control's text. */
static LONG pos_of(HWND h, const char *u8)
{
    wchar_t *w = u8_to_wcs(u8);
    LONG n = re_length(h);
    wchar_t *all = (wchar_t *) calloc((size_t) n + 2, sizeof(wchar_t));
    GETTEXTEX gt;
    memset(&gt, 0, sizeof gt);
    gt.cb = (DWORD) (((size_t) n + 1) * sizeof(wchar_t));
    gt.flags = GT_DEFAULT;             /* paragraphs as \r, one position each */
    gt.codepage = AI_CP_UTF16;
    SendMessage(h, EM_GETTEXTEX, (WPARAM) &gt, (LPARAM) all);
    wchar_t *at = w ? wcsstr(all, w) : NULL;
    LONG r = at ? (LONG) (at - all) : -1;
    free(all);
    free(w);
    return r;
}

static void test_transcript(void)
{
    LoadLibraryW(L"msftedit.dll");
    HWND h = CreateWindowExW(0, AI_TRANSCRIPT_CLASS, L"", WS_POPUP | ES_MULTILINE,
                             0, 0, 400, 300, NULL, NULL, GetModuleHandle(NULL), NULL);
    t_ok("transcript: RichEdit control created", h != NULL);
    if (!h) return;
    re_setup(h);
    SendMessage(h, EM_SETREADONLY, TRUE, 0);

    const char *emoji = "\xf0\x9f\x98\x80";            /* U+1F600 */
    const char *question = "\xc3\x81rv\xc3\xadzt\xc5\xb1r\xc5\x91 \xe2\x89\xa4 "
                           "\xe4\xb8\xad\xe6\x96\x87 \xe2\x80\x93 \xf0\x9f\x98\x80";

    /* What ai_do_send and the stream do, in order. */
    tr_block(h, "Welcome.\n\n", TF_NOTE);
    tr_begin(h);
    tr_add(h, "You\n", TF_YOU);
    tr_add(h, question, TF_TEXT);
    tr_add(h, "\n\n", TF_TEXT);
    tr_add(h, "R assistant\n", TF_BOT);
    tr_end(h);
    md_begin(h);
    const char *answer[] = {
        "Use **t.te", "st()** with `var.equal", " = TRUE`:\n\n```r\nt.test(len ~ supp",
        ", data = ToothGrowth)\n```\n\n- first\n- sec", "ond *point*\n\nAnd 2 * 3 is 6, ",
        "and ", emoji, " done.", NULL };
    for (int i = 0; answer[i]; i++) md_feed(h, answer[i], 0);
    md_feed(h, "", 1);

    char *text = re_get_u8(h);
    dynbuf want;
    db_init(&want);
    db_add(&want, "Welcome.\n\nYou\n");
    db_add(&want, question);
    db_add(&want, "\n\nR assistant\nUse t.test() with var.equal = TRUE:\n\n"
                  "t.test(len ~ supp, data = ToothGrowth)\n\n"
                  "\xe2\x80\xa2 first\n\xe2\x80\xa2 second point\n\n"
                  "And 2 * 3 is 6, and ");
    db_add(&want, emoji);
    db_add(&want, " done.\n");
    t_str("transcript: Markdown shown without its markup", text, want.s);
    db_free(&want);
    free(text);

    DWORD fx = 0;
    LONG p = pos_of(h, "t.test()");
    t_str("transcript: **bold** is bold", face_at(h, p, &fx), "Segoe UI");
    t_ok("transcript: **bold** is bold (effect)", (fx & CFE_BOLD) != 0);
    p = pos_of(h, "var.equal");
    t_str("transcript: `inline code` in Consolas", face_at(h, p, NULL), "Consolas");
    p = pos_of(h, "t.test(len");
    t_str("transcript: code block in Consolas", face_at(h, p, NULL), "Consolas");
    p = pos_of(h, "point");
    face_at(h, p, &fx);
    t_ok("transcript: *italic* is italic", (fx & CFE_ITALIC) != 0);
    p = pos_of(h, "2 * 3");
    face_at(h, p, &fx);
    t_ok("transcript: 2 * 3 is not italic", (fx & CFE_ITALIC) == 0);

    p = pos_of(h, question);
    wchar_t *wq = u8_to_wcs(question);
    LONG qe = p + (LONG) wcslen(wq) - 2;               /* the emoji's first half */
    free(wq);
    t_str("transcript: question text in Segoe UI", face_at(h, p, NULL), "Segoe UI");
    t_str("transcript: emoji in the question has an emoji font",
          face_at(h, qe, NULL), "Segoe UI Emoji");
    /* RichEdit's font binding would put these in SimSun after Chinese. */
    t_str("transcript: text after Chinese stays in Segoe UI",
          face_at(h, qe - 1, NULL), "Segoe UI");
    t_str("transcript: emoji in the answer has an emoji font",
          face_at(h, pos_of(h, " done.") - 2, NULL), "Segoe UI Emoji");
    t_str("transcript: text after it is back in Segoe UI",
          face_at(h, pos_of(h, " done.") + 1, NULL), "Segoe UI");

    /* Consolas has no Chinese and no check mark: code borrows Segoe UI. */
    tr_add(h, "y <- 2 # \xe4\xb8\xad\xe6\x96\x87 \xe2\x9c\x93\n", TF_CODE);
    t_str("transcript: code stays in Consolas",
          face_at(h, pos_of(h, "y <- 2"), NULL), "Consolas");
    t_str("transcript: Chinese in code falls back to Segoe UI",
          face_at(h, pos_of(h, "\xe6\x96\x87"), NULL), "Segoe UI");
    t_str("transcript: a check mark in code falls back too",
          face_at(h, pos_of(h, "\xe2\x9c\x93"), NULL), "Segoe UI");
    t_str("transcript: the space between them stays Consolas",
          face_at(h, pos_of(h, "\xe2\x9c\x93") - 1, NULL), "Consolas");

    DestroyWindow(h);
}

/* The question box, with the panel's window procedure on it. */
static void test_question_box(void)
{
    LoadLibraryA("riched20.dll");        /* GraphApp loads it in Rgui */
    HWND h = CreateWindowExW(0, L"RichEdit20W", L"", WS_POPUP | ES_MULTILINE,
                             0, 0, 400, 100, NULL, NULL, GetModuleHandle(NULL), NULL);
    t_ok("question box: RichEdit control created", h != NULL);
    if (!h) return;
    in_setup(h);
    g_hinput = h;
    g_re_proc = (WNDPROC) GetClassLongPtrW(h, GCLP_WNDPROC);
    g_prev_input = g_re_proc;
    SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR) ai_box_proc);

    /* set from outside, as Windows would pass it: UTF-16 */
    SendMessageW(h, WM_SETTEXT, 0, (LPARAM) L"ab \xD83D\xDE00 \x4E2D");
    char *t = re_get_u8(h);
    t_str("question box: set text arrives whole", t,
          "ab \xf0\x9f\x98\x80 \xe4\xb8\xad");
    free(t);
    t_str("question box: set text in Segoe UI", face_at(h, 0, NULL), "Segoe UI");
    t_str("question box: set emoji in the emoji font", face_at(h, 3, NULL), "Segoe UI Emoji");
    t_str("question box: text after it back in Segoe UI", face_at(h, 6, NULL), "Segoe UI");

    /* typed: a key, then the characters it produced, as TranslateMessage
       leaves them in the queue */
    LONG n = re_length(h);
    re_select(h, n, n);
    const wchar_t typed[] = L" x\xD83D\xDE00y\x0151";
    PostMessageW(h, WM_KEYDOWN, VK_F24, 1);
    for (const wchar_t *q = typed; *q; q++) PostMessageW(h, WM_CHAR, *q, 1);
    MSG m;
    while (PeekMessageW(&m, h, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    t = re_get_u8(h);
    t_str("question box: typed characters arrive whole", t,
          "ab \xf0\x9f\x98\x80 \xe4\xb8\xad x\xf0\x9f\x98\x80y\xc5\x91");
    free(t);
    t_str("question box: typed letter in Segoe UI", face_at(h, n + 1, NULL), "Segoe UI");
    t_str("question box: typed emoji in the emoji font", face_at(h, n + 2, NULL), "Segoe UI Emoji");
    t_str("question box: letter typed after it in Segoe UI", face_at(h, n + 4, NULL), "Segoe UI");
    t_ok("question box: typing can be undone", SendMessage(h, EM_CANUNDO, 0, 0) != 0);

    g_hinput = NULL;
    DestroyWindow(h);
}


/* ---- pictures ------------------------------------------------------ */

/* w x h BGRX pixels: white, a red block, and -- if noisy -- speckle, so
   that PNG cannot compress it (a stand-in for a photo). */
static unsigned char *make_pixels(int w, int h, int noisy)
{
    unsigned char *px = (unsigned char *) malloc((size_t) w * h * 4);
    unsigned seed = 12345;
    for (int y = 0; px && y < h; y++)
        for (int x = 0; x < w; x++) {
            unsigned char *q = px + ((size_t) y * w + x) * 4;
            int block = x > w / 4 && x < w / 2 && y > h / 4 && y < h / 2;
            q[0] = block ? 0 : 255; q[1] = block ? 0 : 255; q[2] = 255; q[3] = 0;
            if (noisy) {
                seed = seed * 1103515245u + 12345u;
                q[0] = (unsigned char) (seed >> 16); q[1] = (unsigned char) (seed >> 8);
            }
        }
    return px;
}

static int b64v(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

/* The bytes of a data URL (malloc'd). */
static unsigned char *url_bytes(const char *url, size_t *n)
{
    *n = 0;
    const char *b = url ? strchr(url, ',') : NULL;
    if (!b) return NULL;
    unsigned char *out = (unsigned char *) malloc(strlen(b));
    int acc = 0, bits = 0;
    for (b++; out && *b && *b != '='; b++) {
        int v = b64v(*b);
        if (v < 0) continue;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out[(*n)++] = (unsigned char) ((acc >> bits) & 0xFF); }
    }
    return out;
}

/* Width and height from a PNG's IHDR; 0 when it is not a PNG. */
static void png_dims(const unsigned char *p, size_t n, int *w, int *h)
{
    *w = *h = 0;
    if (n < 24 || memcmp(p, "\x89PNG\r\n\x1a\n", 8)) return;
    *w = (p[16] << 24) | (p[17] << 16) | (p[18] << 8) | p[19];
    *h = (p[20] << 24) | (p[21] << 16) | (p[22] << 8) | p[23];
}

static int count_of(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *q = hay; (q = strstr(q, needle)); q += strlen(needle)) n++;
    return n;
}

static void test_pictures(void)
{
    int w = 0, h = 0, pw = 0, ph = 0;
    size_t n = 0;
    unsigned char *px = make_pixels(300, 200, 0);
    char *url = aiimg_from_pixels(px, 300, 200, 300 * 4, 1600, &w, &h);
    unsigned char *bytes = url_bytes(url, &n);
    png_dims(bytes, n, &pw, &ph);
    t_ok("pictures: a plot-like picture becomes a PNG data URL",
         url && !strncmp(url, "data:image/png;base64,", 22));
    t_ok("pictures: small ones keep their size", w == 300 && h == 200 && pw == 300 && ph == 200);

    /* the same PNG through a file */
    char tmp[MAX_PATH], path[MAX_PATH + 32];
    GetTempPathA(MAX_PATH, tmp);
    snprintf(path, sizeof path, "%srgui-ai-test.png", tmp);
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(bytes, 1, n, f); fclose(f); }
    wchar_t *wpath = u8_to_wcs(path);
    char *url2 = aiimg_from_file(wpath, 1600, &w, &h);
    t_ok("pictures: a PNG file is read", url2 && w == 300 && h == 200);
    free(url2); free(url); free(bytes); free(px);

    px = make_pixels(4000, 1000, 0);
    url = aiimg_from_pixels(px, 4000, 1000, 4000 * 4, 1600, &w, &h);
    bytes = url_bytes(url, &n);
    png_dims(bytes, n, &pw, &ph);
    t_ok("pictures: wide ones are scaled to 1600 across", w == 1600 && h == 400 && pw == 1600 && ph == 400);
    free(url); free(bytes); free(px);

    px = make_pixels(500, 3000, 0);
    url = aiimg_from_pixels(px, 500, 3000, 500 * 4, 1600, &w, &h);
    t_ok("pictures: tall ones are scaled to 1600 high", w == 267 && h == 1600);
    free(url); free(px);

    px = make_pixels(1500, 1100, 1);
    url = aiimg_from_pixels(px, 1500, 1100, 1500 * 4, 1600, &w, &h);
    t_ok("pictures: a photo-like picture goes as JPEG",
         url && !strncmp(url, "data:image/jpeg;base64,", 23));
    t_ok("pictures: and stays small", url && strlen(url) < 2 * 1024 * 1024);
    free(url); free(px);

    f = fopen(path, "wb");
    if (f) { fputs("not a picture", f); fclose(f); }
    url = aiimg_from_file(wpath, 1600, &w, &h);
    t_ok("pictures: a file that is not a picture gives nothing", url == NULL);
    free(url);
    DeleteFileA(path);
    free(wpath);

    /* The request: pictures first, then the words, in the OpenAI format. */
    aiconf saved = CFG;
    CFG.vision = 1;
    GetModuleFileNameA(NULL, CFG.vision_model, MAX_PATH);    /* a file that exists */
    conv_clear();
    g_pimg[0] = xstrdup("data:image/png;base64,QUJD");
    snprintf(g_pimg_label[0], sizeof g_pimg_label[0], "plot");
    g_npimg = 1;
    char *req = ai_build_request("what is this?");
    t_ok("pictures: the question carries its picture, then its text",
         req && strstr(req, "\"content\":[{\"type\":\"image_url\",\"image_url\":"
                            "{\"url\":\"data:image/png;base64,QUJD\"}},"
                            "{\"type\":\"text\",\"text\":\"what is this?\"}]"));
    free(req);

    /* Earlier pictures stay for follow-ups while they fit (4 per request). */
    char **three = (char **) malloc(3 * sizeof(char *));
    for (int i = 0; i < 3; i++) three[i] = xstrdup("data:image/png;base64,T0xE");
    conv_add_imgs("user", "three pictures", three, 3);
    conv_add("assistant", "seen them");
    req = ai_build_request("and now?");          /* 1 new + 3 old = 4 */
    t_ok("pictures: earlier pictures are resent for a follow-up",
         req && count_of(req, "\"type\":\"image_url\"") == 4);
    free(req);
    g_pimg[1] = xstrdup("data:image/png;base64,QUJD");
    g_npimg = 2;                                  /* 2 new + 3 old = 5: too many */
    req = ai_build_request("and these?");
    t_ok("pictures: at most 4 go in one request",
         req && count_of(req, "\"type\":\"image_url\"") == 2);
    t_ok("pictures: one that no longer fits leaves a note",
         req && strstr(req, "three pictures\\n[A picture was attached here"));
    free(req);
    CFG.vision = 0;                               /* no picture reader */
    g_npimg = 0;
    req = ai_build_request("text only");
    t_ok("pictures: without the reader no picture is sent",
         req && count_of(req, "image_url") == 0);
    free(req);
    free(g_pimg[0]); free(g_pimg[1]);
    g_pimg[0] = g_pimg[1] = NULL;
    conv_clear();
    CFG = saved;
}


/* A picture sent shows in the transcript as a thumbnail, and a click on
   it opens it in a window of its own. */
static int count_viewers(void)
{
    int n = 0;
    HWND w = NULL;
    while ((w = FindWindowExW(NULL, w, L"RGuiAIPicture", NULL)) != NULL)
        if (IsWindow(w)) n++;
    return n;
}

static int test_button_state = 0;
static int test_button(void) { return test_button_state; }

/* Streaming must not drag the view to the end while the user reads
   higher up, nor disturb a selection, nor write while they drag one. */
static void test_transcript_scroll(void)
{
    LoadLibraryW(L"msftedit.dll");
    HWND h = CreateWindowExW(0, L"RICHEDIT50W", L"",
                             WS_POPUP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL,
                             -3000, -3000, 400, 200, NULL, NULL, GetModuleHandle(NULL), NULL);
    t_ok("scroll: transcript created", h != NULL);
    if (!h) return;
    ShowWindow(h, SW_SHOWNOACTIVATE);
    re_setup(h);
    SendMessage(h, EM_SETREADONLY, TRUE, 0);
    dynbuf b;
    db_init(&b);
    for (int i = 0; i < 120; i++) db_add(&b, "an earlier line of the conversation\n");
    tr_block(h, b.s, TF_TEXT);
    db_free(&b);
    t_ok("scroll: a long transcript ends at the bottom", tr_at_bottom(h));

    /* scrolled up to read: the view stays */
    POINT top = { 0, 0 }, now;
    SendMessage(h, EM_SETSCROLLPOS, 0, (LPARAM) &top);
    md_begin(h);
    for (int i = 0; i < 20; i++) md_feed(h, "a streamed **line** of the answer\n", 0);
    SendMessage(h, EM_GETSCROLLPOS, 0, (LPARAM) &now);
    t_ok("scroll: scrolled up, the view stays while the answer streams", now.y == 0);

    /* a selection stays as it was */
    re_select(h, 3, 12);
    md_feed(h, "more text\n", 0);
    CHARRANGE cr;
    SendMessage(h, EM_EXGETSEL, 0, (LPARAM) &cr);
    t_ok("scroll: a selection is kept", cr.cpMin == 3 && cr.cpMax == 12);
    SendMessage(h, EM_GETSCROLLPOS, 0, (LPARAM) &now);
    t_ok("scroll: and the view with it", now.y == 0);

    /* back at the bottom: it follows again */
    re_select(h, 0, 0);
    SendMessage(h, WM_VSCROLL, SB_BOTTOM, 0);
    for (int i = 0; i < 20; i++) md_feed(h, "a line at the end\n", 0);
    t_ok("scroll: at the bottom, the view follows the answer", tr_at_bottom(h));

    /* a new question always goes to the bottom */
    SendMessage(h, EM_SETSCROLLPOS, 0, (LPARAM) &top);
    tr_force_follow = 1;
    tr_block(h, "You\nanother question\n", TF_TEXT);
    t_ok("scroll: a new question scrolls to the end", tr_at_bottom(h));

    /* mouse down in the transcript: text waits until it is released */
    HWND saved = g_hhist;
    g_hhist = h;
    g_reply_open = 1;
    md_begin(h);
    LONG before = re_length(h);
    ai_button_down = test_button;
    test_button_state = 1;
    SetCapture(h);
    ai_lock(); db_add(&g_pending, "held text\n"); ai_unlock();
    ai_drain_pending();
    t_ok("scroll: while selecting, the answer is not written in", re_length(h) == before);
    ai_finish_turn(1);
    t_ok("scroll: nor is the turn finished", g_reply_open == 1);
    ReleaseCapture();
    test_button_state = 0;
    ai_hold_check();
    char *t = re_get_u8(h);
    t_ok("scroll: released, the held text goes in", t && strstr(t, "held text"));
    t_ok("scroll: and the turn finishes", g_reply_open == 0);
    free(t);

    /* a capture left over with the button up holds nothing back */
    g_reply_open = 1;
    md_begin(h);
    SetCapture(h);
    ai_lock(); db_add(&g_pending, "not held\n"); ai_unlock();
    ai_drain_pending();
    t = re_get_u8(h);
    t_ok("scroll: with the button up, a stray capture holds nothing", t && strstr(t, "not held"));
    free(t);
    ReleaseCapture();
    ai_finish_turn(1);
    ai_button_down = ai_left_button_down;
    conv_clear();
    g_hhist = saved;
    DestroyWindow(h);
}

static void test_transcript_pictures(void)
{
    LoadLibraryW(L"msftedit.dll");
    HWND h = CreateWindowExW(0, AI_TRANSCRIPT_CLASS, L"", WS_OVERLAPPEDWINDOW | ES_MULTILINE,
                             0, 0, 500, 400, NULL, NULL, GetModuleHandle(NULL), NULL);
    if (!h) { t_ok("transcript pictures: control created", 0); return; }
    re_setup(h);
    HWND saved_hist = g_hhist;
    g_hhist = h;
    g_prev_hist = (WNDPROC) SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR) ai_box_proc);
    ShowWindow(h, SW_SHOWNOACTIVATE);

    unsigned char *px = make_pixels(600, 400, 0);
    int w = 0, hh = 0;
    char *url = aiimg_from_pixels(px, 600, 400, 600 * 4, 1600, &w, &hh);
    free(px);
    char **imgs = (char **) malloc(sizeof(char *));
    imgs[0] = url;
    conv_clear();
    g_ntrpics = 0;

    tr_begin(h);
    tr_add(h, "You\n", TF_YOU);
    int tw = 0, th = 0;
    LONG before = re_length(h);
    LONG cp = tr_add_picture(h, url, &tw, &th);
    t_ok("transcript pictures: a thumbnail goes in as one character",
         cp == before && re_length(h) == before + 1);
    t_ok("transcript pictures: it is fitted to 260 x 170", tw == 255 && th == 170);
    ai_note_picture(cp, tw, th, g_nconv, 0, "test picture");
    conv_add_imgs("user", "what is this?", imgs, 1);
    tr_add(h, "\nwhat is this?\n", TF_TEXT);
    tr_end(h);
    UpdateWindow(h);

    POINTL pt = { 0, 0 };
    SendMessage(h, EM_POSFROMCHAR, (WPARAM) &pt, cp);
    t_ok("transcript pictures: a point on it finds it",
         ai_picture_at(pt.x + tw / 2, pt.y + th / 2) == 0);
    t_ok("transcript pictures: a point on the text does not",
         ai_picture_at(pt.x + tw / 2, pt.y + th + 60) < 0);
    int before_v = count_viewers();
    SendMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(pt.x + tw / 2, pt.y + th / 2));
    t_ok("transcript pictures: a click on it opens it", count_viewers() == before_v + 1);
    HWND v = FindWindowExW(NULL, NULL, L"RGuiAIPicture", NULL);
    wchar_t title[200] = L"";
    if (v) GetWindowTextW(v, title, 200);
    t_ok("transcript pictures: the window is titled with its name",
         !wcscmp(title, L"Picture: test picture"));
    if (v) SendMessageW(v, WM_KEYDOWN, VK_ESCAPE, 0);
    t_ok("transcript pictures: Esc closes it", count_viewers() == before_v);

    conv_clear();
    g_ntrpics = 0;
    g_hhist = saved_hist;
    DestroyWindow(h);
}

/* The strip of attached pictures: a click opens, the x removes. */
static void test_strip(void)
{
    HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 600, 200,
                                  NULL, NULL, GetModuleHandle(NULL), NULL);
    g_strip = aiimg_strip_new(parent, ai_strip_click);
    t_ok("strip: created", g_strip != NULL);
    if (!g_strip) { DestroyWindow(parent); return; }
    for (int i = 0; i < 3; i++) {
        unsigned char *px = make_pixels(200 + 100 * i, 150, 0);
        int w, h;
        g_pimg[i] = aiimg_from_pixels(px, 200 + 100 * i, 150, (200 + 100 * i) * 4, 1600, &w, &h);
        snprintf(g_pimg_label[i], sizeof g_pimg_label[0], "pic%d", i + 1);
        free(px);
    }
    g_npimg = 3;
    ai_images_changed();
    wchar_t t[300] = L"";
    GetWindowTextW(g_strip, t, 300);
    t_ok("strip: says what is attached", !wcscmp(t, L"Attached pictures: pic1, pic2, pic3"));
    t_ok("strip: shown while there are pictures", IsWindowVisible(g_strip) || !IsWindowVisible(parent));

    /* the x of the second item: items are 104 wide, 6 apart, from 6 */
    int x = 6 + 1 * (104 + 6) + 104 - 2 - 9, y = 6 + 2 + 9;
    SendMessageW(g_strip, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    t_ok("strip: the x removes that picture",
         g_npimg == 2 && !strcmp(g_pimg_label[0], "pic1") && !strcmp(g_pimg_label[1], "pic3"));
    int before = count_viewers();
    SendMessageW(g_strip, WM_LBUTTONUP, 0, MAKELPARAM(6 + 30, 6 + 30));
    t_ok("strip: a click on a picture opens it", count_viewers() == before + 1);
    HWND v = FindWindowExW(NULL, NULL, L"RGuiAIPicture", NULL);
    if (v) DestroyWindow(v);
    ai_drop_pictures();
    GetWindowTextW(g_strip, t, 300);
    t_ok("strip: empty and hidden once they are gone", t[0] == 0 && !IsWindowVisible(g_strip));
    DestroyWindow(parent);                /* takes the strip with it */
    g_strip = NULL;
}

static void test_find_error(void)
{
    const char *con =
        "> x <- 1\n"
        "> y <- log(-1)\n"
        "Warning message:\n"
        "In log(-1) : NaNs produced\n"
        "> lm(y ~ z, data = d)\n"
        "Error in eval(predvars, data, env) : object 'z' not found\n"
        "> summary(x)\n"
        "   Min. \n"
        "> ";
    char *e = ai_find_last_error(con);
    t_str("attach: last error with its command", e,
          "> lm(y ~ z, data = d)\n"
          "Error in eval(predvars, data, env) : object 'z' not found\n");
    free(e);

    e = ai_find_last_error("> f(\n+ 1)\nError in f(1) : boom\nCalls: f -> g\n> ");
    t_str("attach: multi-line command and Calls line", e,
          "> f(\n+ 1)\nError in f(1) : boom\nCalls: f -> g\n");
    free(e);

    e = ai_find_last_error("> 1 + 1\n[1] 2\n> ");
    t_ok("attach: no error in the console gives nothing", e == NULL);
    free(e);
}

static void test_relevance(void)
{
    const char *doc = "This chapter covers the two-sample t-test and variance.";
    t_ok("ai_relevance: matching words score",
          ai_relevance(doc, "how do I run a t-test on variance?") >= 2);
    t_ok("ai_relevance: unrelated question scores 0",
          ai_relevance(doc, "plot a histogram") == 0);
}

static void test_request_shape(void)
{
    conv_clear();
    conv_add("user", "earlier question");
    conv_add("assistant", "earlier answer");
    char *r = ai_build_request("what now?");
    t_ok("ai_build_request: has stream", strstr(r, "\"stream\":true") != NULL);
    t_ok("ai_build_request: system role first",
          strstr(r, "{\"role\":\"system\"") == strstr(r, "{\"role\""));
    t_ok("ai_build_request: keeps history",
          strstr(r, "earlier answer") != NULL);
    t_ok("ai_build_request: question last",
          strstr(r, "what now?") != NULL);
    t_ok("ai_build_request: thinking disabled by default",
          strstr(r, "\"enable_thinking\":false") != NULL);
    free(r);
    conv_clear();
}

/* ---- end-to-end against the fake server -------------------------- */

static void test_stream(int port, const char *expected)
{
    CFG.port = port;
    strcpy(CFG.host, "127.0.0.1");
    CFG.request_timeout = 15;
    CFG.startup_timeout = 15;

    t_ok("health check sees the server", ai_server_health() == 200);

    char *req = ai_build_request("please answer");
    ai_worker(req);          /* runs inline here, not on a thread */

    ai_lock();
    char *got = g_pending.n ? db_release(&g_pending) : NULL;
    ai_unlock();
    t_str("streamed answer, think block removed", got, expected);
    free(got);
}


/* A question containing every character json_escape has to deal with.
   The fake server does json.loads() on the body, so if the escaping is
   wrong the request is rejected and the answer never arrives. */
static void test_awkward_question(int port)
{
    CFG.port = port;
    conv_clear();
    char *req = ai_build_request(
        "line one\nline two\twith a tab\n"
        "a \"quoted\" word and a backslash \\ and a brace }\n"
        "accents: \xc3\xa9\xc3\xa1 emoji: \xf0\x9f\x98\x80");
    ai_worker(req);
    ai_lock();
    char *got = g_pending.n ? db_release(&g_pending) : NULL;
    ai_unlock();
    t_ok("awkward question survives escaping", got != NULL && *got);
    free(got);
    conv_clear();
}

/* Nothing listening: the worker must fail cleanly, not hang or crash. */
static void test_no_server(void)
{
    int saved = CFG.port;
    CFG.port = 45999;                 /* nothing is bound here */
    CFG.startup_timeout = 2;
    strcpy(CFG.server_exe, "Z:\\does\\not\\exist\\llama-server.exe");
    char *req = ai_build_request("hello");
    DWORD t0 = GetTickCount();
    ai_worker(req);
    DWORD dt = GetTickCount() - t0;
    t_ok("no server: fails instead of hanging", dt < 20000);
    ai_lock();
    char *got = g_pending.n ? db_release(&g_pending) : NULL;
    ai_unlock();
    t_ok("no server: produced no text", got == NULL);
    free(got);
    CFG.port = saved;
}

/* Stop pressed while the answer is streaming. */
static unsigned __stdcall cancel_after(void *ms)
{
    Sleep((DWORD) (uintptr_t) ms);
    ai_stop_generation();
    return 0;
}

static void test_cancel(int port)
{
    CFG.port = port;
    CFG.startup_timeout = 15;
    conv_clear();
    InterlockedExchange(&g_cancel, 0);
    unsigned tid;
    HANDLE th = (HANDLE) _beginthreadex(NULL, 0, cancel_after,
                                        (void *) (uintptr_t) 30, 0, &tid);
    char *req = ai_build_request("please answer");
    DWORD t0 = GetTickCount();
    ai_worker(req);
    DWORD dt = GetTickCount() - t0;
    if (th) { WaitForSingleObject(th, 2000); CloseHandle(th); }
    t_ok("stop: worker returns promptly", dt < 10000);
    t_ok("stop: cancel flag was observed", g_cancel != 0);
    ai_lock();
    char *got = g_pending.n ? db_release(&g_pending) : NULL;
    ai_unlock();
    free(got);
    InterlockedExchange(&g_cancel, 0);
    conv_clear();
}


/* ---- first-run model download against the fake server ------------- */

static char *read_small(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char b[256];
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = '\0';
    return xstrdup(b);
}

static void write_small(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
}

static long long file_len(const char *path)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) return -1;
    return ((long long) a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

static void test_download(int port)
{
    char cwd[MAX_PATH], dest[MAX_PATH + 32], part[MAX_PATH + 40];
    char url[128], slow[128], missing[128], err[512];
    GetCurrentDirectoryA(MAX_PATH, cwd);
    snprintf(dest, sizeof dest, "%s\\dl-test.gguf", cwd);
    snprintf(part, sizeof part, "%s.part", dest);
    snprintf(url, sizeof url, "http://127.0.0.1:%d/file/model.gguf", port);
    snprintf(slow, sizeof slow, "http://127.0.0.1:%d/file/model.gguf?slow", port);
    snprintf(missing, sizeof missing, "http://127.0.0.1:%d/nothing-here", port);

    char *sha = read_small("download.sha256");
    char *sz = read_small("download.size");
    long long size = sz ? atoll(sz) : 0;
    t_ok("download: fixture from the fake server", sha && size > 0);
    if (!sha || size <= 0) { free(sha); free(sz); return; }

    DeleteFileA(dest); DeleteFileA(part);
    InterlockedExchange(&g_cancel, 0);
    int ok = ai_download_file(url, dest, sha, size, err, sizeof err);
    char *rng = read_small("last_range.txt");
    t_ok("download: fresh file arrives complete", ok && file_len(dest) == size);
    t_ok("download: .part renamed to the final name", file_len(part) < 0);
    t_str("download: fresh request sends no Range", rng, "none");
    free(rng);

    /* Half a file left from an earlier attempt. */
    {
        FILE *in = fopen(dest, "rb"), *o = fopen(part, "wb");
        char *b = (char *) malloc((size_t) (size / 2));
        if (in && o && b) {
            fread(b, 1, (size_t) (size / 2), in);
            fwrite(b, 1, (size_t) (size / 2), o);
        }
        if (in) fclose(in);
        if (o) fclose(o);
        free(b);
    }
    DeleteFileA(dest);
    ok = ai_download_file(url, dest, sha, size, err, sizeof err);
    char want[64];
    snprintf(want, sizeof want, "bytes=%lld-", size / 2);
    rng = read_small("last_range.txt");
    t_str("download: resume asks only for the rest", rng, want);
    t_ok("download: resumed file complete and verified", ok && file_len(dest) == size);
    free(rng);

    DeleteFileA(dest);
    ok = ai_download_file(url, dest,
        "0000000000000000000000000000000000000000000000000000000000000000",
        size, err, sizeof err);
    t_ok("download: checksum mismatch refused", !ok && file_len(dest) < 0);
    t_ok("download: damaged file deleted", file_len(part) < 0);
    t_ok("download: mismatch explained", strstr(err, "checksum") != NULL);

    ok = ai_download_file(missing, dest, sha, size, err, sizeof err);
    t_ok("download: HTTP error reported", !ok && strstr(err, "404"));

    ok = ai_download_file("http://127.0.0.1:45999/file/x", dest, sha, size,
                          err, sizeof err);
    t_ok("download: unreachable server reported", !ok && strstr(err, "reach"));

    /* Stop pauses; the next attempt carries on from the part file. */
    unsigned tid;
    HANDLE th = (HANDLE) _beginthreadex(NULL, 0, cancel_after,
                                        (void *) (uintptr_t) 600, 0, &tid);
    ok = ai_download_file(slow, dest, sha, size, err, sizeof err);
    if (th) { WaitForSingleObject(th, 3000); CloseHandle(th); }
    long long partial = file_len(part);
    t_ok("download: Stop pauses it", !ok && strstr(err, "paused"));
    t_ok("download: a paused download keeps its part",
         partial > 0 && partial < size);
    InterlockedExchange(&g_cancel, 0);
    ok = ai_download_file(url, dest, sha, size, err, sizeof err);
    t_ok("download: a paused download continues", ok && file_len(dest) == size);

    /* All bytes arrived but the rename never happened (power cut). */
    MoveFileExA(dest, part, MOVEFILE_REPLACE_EXISTING);
    write_small("last_range.txt", "untouched");
    ok = ai_download_file(url, dest, sha, size, err, sizeof err);
    rng = read_small("last_range.txt");
    t_ok("download: complete part is checked, not fetched again",
         ok && rng && !strcmp(rng, "untouched") && file_len(dest) == size);
    free(rng);

    DeleteFileA(dest);
    DeleteFileA(part);
    free(sha);
    free(sz);
}


/* The worker fetches the model and the picture reader in one go, or the
   reader alone when the model is already there. */
static void test_download_both(int port)
{
    char cwd[MAX_PATH], url[128], vurl[128];
    GetCurrentDirectoryA(MAX_PATH, cwd);
    char *sha = read_small("download.sha256");
    char *sz = read_small("download.size");
    long long size = sz ? atoll(sz) : 0;
    if (!sha || size <= 0) { free(sha); free(sz); return; }
    aiconf saved = CFG;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/file/model.gguf", port);
    snprintf(vurl, sizeof vurl, "http://127.0.0.1:%d/file/vision.gguf", port);
    snprintf(CFG.model, sizeof CFG.model, "%s\\dl-model.gguf", cwd);
    snprintf(CFG.vision_model, sizeof CFG.vision_model, "%s\\dl-vision.gguf", cwd);
    snprintf(CFG.model_url, sizeof CFG.model_url, "%s", url);
    snprintf(CFG.vision_url, sizeof CFG.vision_url, "%s", vurl);
    snprintf(CFG.model_sha256, sizeof CFG.model_sha256, "%s", sha);
    snprintf(CFG.vision_sha256, sizeof CFG.vision_sha256, "%s", sha);
    CFG.model_bytes = CFG.vision_bytes = size;
    CFG.vision = 1;
    DeleteFileA(CFG.model); DeleteFileA(CFG.vision_model);
    InterlockedExchange(&g_cancel, 0);

    ai_download_worker(NULL);
    t_ok("download: model and picture reader in one go",
         file_len(CFG.model) == size && file_len(CFG.vision_model) == size);

    DeleteFileA(CFG.vision_model);
    write_small("last_range.txt", "untouched");
    ai_download_worker(NULL);
    char *rng = read_small("last_range.txt");
    t_ok("download: an existing model gets the picture reader alone",
         file_len(CFG.vision_model) == size && rng && !strcmp(rng, "none"));
    free(rng);

    /* The worker reports to the panel; there is none here. */
    MSG m;
    while (PeekMessage(&m, g_msgwin, WM_AI_STATUS, WM_AI_DLDONE, PM_REMOVE))
        if (m.message == WM_AI_STATUS) free((void *) m.lParam);
    DeleteFileA(CFG.model); DeleteFileA(CFG.vision_model);
    CFG = saved;
    free(sha);
    free(sz);
}

/* ---- a model copied in as pieces ---------------------------------- */

/* Cut data into ILA_1.jpg, ILA_2.jpg, ... of size bytes beside
   CFG.model, as 'rgui split' does.  Returns how many. */
static int make_pieces(const unsigned char *data, size_t n, size_t size)
{
    int count = 0;
    for (size_t at = 0; at < n; at += size) {
        char name[MAX_PATH + 32];
        ai_piece_name(++count, name, sizeof name);
        FILE *f = fopen(name, "wb");
        if (!f) return 0;
        fwrite(data + at, 1, n - at < size ? n - at : size, f);
        fclose(f);
    }
    return count;
}

static int pieces_left(int count)
{
    int left = 0;
    for (int i = 1; i <= count; i++) {
        char name[MAX_PATH + 32];
        if (ai_piece_name(i, name, sizeof name)) left++;
    }
    return left;
}

static void drop_pieces(int count)
{
    for (int i = 1; i <= count; i++) {
        char name[MAX_PATH + 32];
        if (ai_piece_name(i, name, sizeof name)) DeleteFileA(name);
    }
}

static int sha_of(const char *path, char out[65])
{
    wchar_t *w = u8_to_wcs(path);
    int ok = w && ai_sha256_file(w, out);
    free(w);
    return ok;
}

/* Pieces copied into the models folder by hand are joined into the
   model and the picture reader, checked against their pinned SHA-256
   and removed; a missing or damaged piece, or Stop, leaves them all
   where they were and puts nothing in place. */
static void test_join_pieces(void)
{
    char cwd[MAX_PATH], mjoin[MAX_PATH + 40], vjoin[MAX_PATH + 40];
    char err[512], msha[65], vsha[65], check[65], last[MAX_PATH + 32];
    GetCurrentDirectoryA(MAX_PATH, cwd);
    aiconf saved = CFG;
    snprintf(CFG.model, sizeof CFG.model, "%s\\join-model.gguf", cwd);
    snprintf(CFG.vision_model, sizeof CFG.vision_model, "%s\\join-vision.gguf", cwd);
    snprintf(mjoin, sizeof mjoin, "%s.join", CFG.model);
    snprintf(vjoin, sizeof vjoin, "%s.join", CFG.vision_model);
    CFG.model_url[0] = CFG.vision_url[0] = '\0';      /* offline: pieces only */
    CFG.vision = 1;

    /* The model, then the picture reader, in one series: the third
       piece holds the end of the one and the start of the other, and
       every piece is more than one read. */
    const size_t nm = 2500000, nv = 1200000, n = nm + nv, size = 1000000;
    unsigned char *data = (unsigned char *) malloc(n);
    if (!data) { t_ok("pieces: test data", 0); CFG = saved; return; }
    unsigned v = 12345;
    for (size_t i = 0; i < n; i++) { v = v * 1103515245u + 12345u; data[i] = (unsigned char) (v >> 16); }
    FILE *f = fopen(CFG.model, "wb");
    if (f) { fwrite(data, 1, nm, f); fclose(f); }
    f = fopen(CFG.vision_model, "wb");
    if (f) { fwrite(data + nm, 1, nv, f); fclose(f); }
    t_ok("pieces: reference checksums", sha_of(CFG.model, msha) && sha_of(CFG.vision_model, vsha));
    DeleteFileA(CFG.model); DeleteFileA(CFG.vision_model);
    snprintf(CFG.model_sha256, sizeof CFG.model_sha256, "%s", msha);
    snprintf(CFG.vision_sha256, sizeof CFG.vision_sha256, "%s", vsha);
    CFG.model_bytes = (long long) nm;
    CFG.vision_bytes = (long long) nv;
    InterlockedExchange(&g_cancel, 0);
#define NOTHING_IN_PLACE (file_len(CFG.model) < 0 && file_len(CFG.vision_model) < 0 && \
                          file_len(mjoin) < 0 && file_len(vjoin) < 0)

    int count = make_pieces(data, n, size);
    t_ok("pieces: ILA_1.jpg ... found beside the model", count == 4 && ai_has_pieces());
    t_ok("pieces: count as a source without a download", ai_model_missing() && ai_vision_missing());
    int ok = ai_join_pieces(1, err, sizeof err);
    t_ok("pieces: joined into the model and the picture reader",
         ok && file_len(CFG.model) == (long long) nm && file_len(CFG.vision_model) == (long long) nv);
    t_ok("pieces: both have their pinned checksums",
         ok && sha_of(CFG.model, check) && !strcmp(check, msha) &&
         sha_of(CFG.vision_model, check) && !strcmp(check, vsha));
    t_ok("pieces: deleted once joined", pieces_left(count) == 0 && !ai_has_pieces());
    t_ok("pieces: no .join file left behind", file_len(mjoin) < 0 && file_len(vjoin) < 0);

    /* With the model already there, only the picture reader is written. */
    DeleteFileA(CFG.vision_model);
    write_small(CFG.model, "x");
    count = make_pieces(data, n, size);
    ok = ai_join_pieces(1, err, sizeof err);
    t_ok("pieces: a model already there is left alone",
         ok && file_len(CFG.model) == 1 && sha_of(CFG.vision_model, check) && !strcmp(check, vsha));
    t_ok("pieces: ... and the pieces are deleted", pieces_left(count) == 0);
    DeleteFileA(CFG.model); DeleteFileA(CFG.vision_model);

    /* The last piece never arrived. */
    count = make_pieces(data, n, size);
    ai_piece_name(count, last, sizeof last);
    DeleteFileA(last);
    ok = ai_join_pieces(1, err, sizeof err);
    t_ok("pieces: a missing piece is reported", !ok && strstr(err, "missing"));
    t_ok("pieces: ... nothing is put in place", NOTHING_IN_PLACE);
    t_ok("pieces: ... the others are kept", pieces_left(count) == count - 1);
    drop_pieces(count);

    /* One byte of the picture reader changed on the way: the model,
       although right, is not put in place either. */
    data[3200000] ^= 0xFF;
    count = make_pieces(data, n, size);
    data[3200000] ^= 0xFF;
    ok = ai_join_pieces(1, err, sizeof err);
    t_ok("pieces: a damaged piece fails the checksum", !ok && strstr(err, "checksum"));
    t_ok("pieces: ... nothing is put in place", NOTHING_IN_PLACE);
    t_ok("pieces: ... the pieces are kept", pieces_left(count) == count);
    drop_pieces(count);

    /* Stop: the pieces wait for the next attempt. */
    count = make_pieces(data, n, size);
    InterlockedExchange(&g_cancel, 1);
    ok = ai_join_pieces(1, err, sizeof err);
    InterlockedExchange(&g_cancel, 0);
    t_ok("pieces: Stop cancels joining", !ok && strstr(err, "stopped"));
    t_ok("pieces: ... keeps the pieces, puts nothing in place",
         pieces_left(count) == count && NOTHING_IN_PLACE);

    /* The worker, as the panel starts it, offline. */
    ai_download_worker(NULL);
    t_ok("pieces: the worker joins them with no download address",
         file_len(CFG.model) == (long long) nm && file_len(CFG.vision_model) == (long long) nv &&
         pieces_left(count) == 0);
    t_ok("pieces: nothing left to get afterwards", !ai_model_missing() && !ai_vision_missing());
#undef NOTHING_IN_PLACE

    /* The worker reports to the panel; there is none here. */
    MSG m;
    while (PeekMessage(&m, g_msgwin, WM_AI_STATUS, WM_AI_DLDONE, PM_REMOVE))
        if (m.message == WM_AI_STATUS) free((void *) m.lParam);
    DeleteFileA(CFG.model); DeleteFileA(CFG.vision_model);
    drop_pieces(count);
    CFG = saved;
    free(data);
}

/* ---- against the real model -------------------------------------- */

/* Drives the production path end to end: ai_worker() finds no server,
   starts llama-server itself with the same command line Rgui uses,
   waits for the model to load, streams an answer and stops the server.
   Usage: test_aichat --real <llama-server.exe> <model.gguf> <port> */
static int test_real(const char *exe, const char *model, int port,
                     const char *extra)
{
    snprintf(CFG.server_exe, sizeof CFG.server_exe, "%s", exe);
    snprintf(CFG.model, sizeof CFG.model, "%s", model);
    CFG.port = port;
    CFG.startup_timeout = 600;
    CFG.request_timeout = 600;
    CFG.n_predict = 256;
    snprintf(CFG.extra_args, sizeof CFG.extra_args, "%s", extra);  /* default: empty */
    /* The picture reader, as Rgui finds it: beside the model. */
    snprintf(CFG.vision_model, sizeof CFG.vision_model, "%s", model);
    {
        char *sl = strrchr(CFG.vision_model, '\\');
        if (sl) snprintf(sl + 1, sizeof CFG.vision_model - (size_t) (sl + 1 - CFG.vision_model),
                         "Qwen3.5-4B-mmproj-F16.gguf");
    }

    char ai[MAX_PATH];
    snprintf(ai, sizeof ai, "%s", exe);
    for (int up = 0; up < 2; up++) {
        char *sl = strrchr(ai, '\\');
        if (sl) *sl = '\0';
    }
    snprintf(CFG.system_prompt_file, sizeof CFG.system_prompt_file,
             "%s\\system_prompt.txt", ai);
    snprintf(CFG.context_dir, sizeof CFG.context_dir, "%s\\context", ai);
    printf("prompt  %s\ncontext %s\n", CFG.system_prompt_file, CFG.context_dir);

    {
        char tmp[MAX_PATH], dest[MAX_PATH + 32], err[512];
        GetTempPathA(MAX_PATH, tmp);
        snprintf(dest, sizeof dest, "%srgui-https-test.zip", tmp);
        DeleteFileA(dest);
        int ok = ai_download_file(
            "https://github.com/ggml-org/llama.cpp/releases/download/b11153/"
            "llama-b11153-bin-win-cpu-x64.zip", dest,
            "569d19826f3fb00a3fc2df7bd68ab9ad33e5c0d6d69ce022b24372700cee7931",
            18559858LL, err, sizeof err);
        t_ok("real: HTTPS download, redirect, checksum", ok);
        if (!ok) printf("      %s\n", err);
        DeleteFileA(dest);
    }

    conv_clear();
    DWORD t0 = GetTickCount();
    char *req = ai_build_request(
        "Write one line of R code that computes the mean of c(2, 4, 9). "
        "Answer with only a fenced r code block.");
    ai_worker(req);
    double secs = (GetTickCount() - t0) / 1000.0;

    ai_lock();
    char *got = g_pending.n ? db_release(&g_pending) : NULL;
    ai_unlock();

    /* Show what the status line would have said.  Only now, after the
       answer has been taken out of g_pending: pumping also delivers
       WM_AI_DATA, which would move the text somewhere else. */
    g_status = (control) STUB;
    MSG m;
    while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&m);

    printf("---- model answer (%.1f s including model load) ----\n%s\n"
           "-----------------------------------------------------\n",
           secs, got ? got : "(nothing)");

    char *code = got ? ai_extract_code(got) : NULL;
    t_ok("real model: server started by aichat.c", g_srv_proc != NULL);
    t_ok("real model: produced an answer", got != NULL && *got);
    t_ok("real model: answer mentions mean()", got && strstr(got, "mean"));
    t_ok("real model: code is in a fenced block", got && strstr(got, "```"));
    t_ok("real model: no <think> text leaked", got && !strstr(got, "<think>"));
    t_ok("real model: Copy code finds code", code && *code);
    free(code);
    free(got);

    /* A picture: the number 42, drawn large.  Only when the picture
       reader sits next to the model. */
    if (ai_vision_ready()) {
        t_ok("real model: started with the picture reader", g_srv_vision != 0);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = 400;
        bi.bmiHeader.biHeight = -200;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void *bits = NULL;
        HDC dc = CreateCompatibleDC(NULL);
        HBITMAP hb = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        HGDIOBJ old = SelectObject(dc, hb);
        RECT rc = { 0, 0, 400, 200 };
        FillRect(dc, &rc, (HBRUSH) GetStockObject(WHITE_BRUSH));
        HFONT fnt = CreateFontW(-150, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                0, 0, 0, 0, L"Arial");
        HGDIOBJ oldf = SelectObject(dc, fnt);
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, L"42", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        GdiFlush();
        int w = 0, h = 0;
        g_pimg[0] = aiimg_from_pixels((unsigned char *) bits, 400, 200, 400 * 4, 1600, &w, &h);
        g_npimg = g_pimg[0] ? 1 : 0;
        SelectObject(dc, oldf); DeleteObject(fnt);
        SelectObject(dc, old); DeleteObject(hb); DeleteDC(dc);

        conv_clear();
        t0 = GetTickCount();
        req = ai_build_request("What number is written in the picture? "
                               "Answer with the number only.");
        InterlockedExchange(&g_req_images, g_npimg);
        ai_worker(req);
        secs = (GetTickCount() - t0) / 1000.0;
        ai_lock();
        got = g_pending.n ? db_release(&g_pending) : NULL;
        ai_unlock();
        while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&m);
        printf("---- picture answer (%.1f s) ----\n%s\n--------------------------------\n",
               secs, got ? got : "(nothing)");
        t_ok("real model: reads the number in a picture", got && strstr(got, "42"));
        free(got);
        free(g_pimg[0]);
        g_pimg[0] = NULL;
        g_npimg = 0;
    } else
        printf("(no picture reader next to the model: picture test skipped)\n");

    ai_server_stop();
    t_ok("real model: server stopped", g_srv_proc == NULL);

    printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "PASSED",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    ai_defaults();
    CFG.loaded = 1;
    CFG.context_dir[0] = '\0';        /* no course material in the test */
    CFG.system_prompt_file[0] = '\0';
    InitializeCriticalSection(&g_cs);   g_cs_up = 1;
    InitializeCriticalSection(&g_srv_cs); g_srv_cs_up = 1;
    db_init(&g_pending);
    ai_make_msgwin();

    if ((argc == 5 || argc == 6) && !strcmp(argv[1], "--real"))
        return test_real(argv[2], argv[3], atoi(argv[4]), argc == 6 ? argv[5] : "");

    test_json();
    test_think_filter();
    test_extract_code();
    test_find_error();
    test_relevance();
    test_request_shape();
    test_transcript();
    test_transcript_scroll();
    test_question_box();
    test_pictures();
    test_transcript_pictures();
    test_strip();
    test_join_pieces();

    if (argc > 2) {
        /* argv[1] = port, argv[2] = file holding the expected answer */
        FILE *f = fopen(argv[2], "rb");
        char exp[4096];
        size_t n = f ? fread(exp, 1, sizeof exp - 1, f) : 0;
        exp[n] = '\0';
        if (f) fclose(f);
        int port = atoi(argv[1]);
        test_stream(port, exp);
        test_awkward_question(port);
        test_cancel(port);
        test_no_server();
        test_download(port);
        test_download_both(port);
    }

    printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "PASSED",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
