/*
 *  R : A Computer Language for Statistical Data Analysis
 *  file aichat.c -- local AI assistant panel for RGui
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, a copy is available at
 *  https://www.R-project.org/Licenses/
 */

/*
 *  DESIGN NOTES
 *
 *  The assistant is a GraphApp window (an MDI child when RGui runs in MDI
 *  mode) holding a read-only transcript, an input box and a row of buttons.
 *  It talks HTTP to a llama.cpp "llama-server" process that RGui starts on
 *  demand as a child process, on the loopback interface only.
 *
 *  Running the model out of process is deliberate:
 *
 *    - a crash, a hang or a missing model file cannot take RGui with it;
 *    - no C++ runtime, BLAS or model library has to be linked into R.dll;
 *    - the helper can be upgraded by replacing one .exe on the pendrive.
 *
 *  Threading.  All UI work happens on the R main thread, which is also the
 *  GUI thread.  One worker thread at a time performs the blocking network
 *  I/O.  The worker never touches the R API, GraphApp, or any window: it
 *  appends UTF-8 text to a buffer under a critical section and posts a
 *  message to a message-only window, exactly as the console reader thread
 *  in system.c does.  The main thread drains that buffer from its message
 *  handler, which runs inside doevent() and therefore inside
 *  R_ProcessEvents().  That is what lets R keep working while the model
 *  generates.
 *
 *  Consequently nothing in this file below the "worker thread" marker may
 *  call error(), Rprintf(), R_alloc() or allocate SEXPs.  Plain malloc and
 *  free only.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif
#include "win-nls.h"

#ifdef Win32
#define USE_MDI 1
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <wchar.h>

#define WIN32_LEAN_AND_MEAN 1
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h>
#include <winhttp.h>
#include <richedit.h>
#include <bcrypt.h>
#include <commdlg.h>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

#include "graphapp/ga.h"
#include "graphapp/graphapp.h"
#include "console.h"
#include "rui.h"
#include "aichat.h"
#include "editor.h"
#include "aiimage.h"
#include "graphapp/stdimg.h"

#define gettext GA_gettext

RECT *RgetMDIsize(void);        /* rui.c */

/* ------------------------------------------------------------------ */
/* small growable byte buffer                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *s;
    size_t n;     /* bytes used, not counting the NUL */
    size_t cap;
} dynbuf;

static void db_init(dynbuf *b)
{
    b->s = NULL; b->n = 0; b->cap = 0;
}

static int db_reserve(dynbuf *b, size_t extra)
{
    const size_t half = ((size_t) -1) / 4;   /* sums below cannot wrap */
    if (extra > half || b->n > half) return 0;
    size_t need = b->n + extra + 1;
    if (need <= b->cap) return 1;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
	if (cap > (size_t)1 << 28) { cap = need; break; }
	cap *= 2;
    }
    char *p = (char *) realloc(b->s, cap);
    if (!p) return 0;
    b->s = p; b->cap = cap;
    return 1;
}

static int db_addn(dynbuf *b, const char *s, size_t n)
{
    if (!n) return 1;
    if (!db_reserve(b, n)) return 0;
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = '\0';
    return 1;
}

static int db_add(dynbuf *b, const char *s)
{
    return s ? db_addn(b, s, strlen(s)) : 1;
}

static int db_addc(dynbuf *b, char c)
{
    return db_addn(b, &c, 1);
}

static void db_free(dynbuf *b)
{
    free(b->s);
    db_init(b);
}

/* Detach the buffer's storage; caller owns it and must free() it.
   Never returns NULL for an empty buffer -- returns an empty string. */
static char *db_release(dynbuf *b)
{
    char *p = b->s;
    if (!p) { p = (char *) malloc(1); if (p) p[0] = '\0'; }
    db_init(b);
    return p;
}

static char *xstrdup(const char *s)
{
    char *p = (char *) malloc(strlen(s) + 1);
    if (p) strcpy(p, s);
    return p;
}

/* ------------------------------------------------------------------ */
/* UTF-8 <-> UTF-16                                                    */
/* ------------------------------------------------------------------ */

/* Returns a malloc'd wide string, or NULL. */
static wchar_t *u8_to_wcs(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = (wchar_t *) malloc(n * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) { free(w); return NULL; }
    return w;
}

/* Returns a malloc'd UTF-8 string, or NULL. */
static char *wcs_to_u8(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = (char *) malloc(n);
    if (!s) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) {
	free(s); return NULL;
    }
    return s;
}

/* Append one Unicode code point to a buffer as UTF-8. */
static void db_add_codepoint(dynbuf *b, unsigned int cp)
{
    if (cp < 0x80) {
	db_addc(b, (char) cp);
    } else if (cp < 0x800) {
	db_addc(b, (char) (0xC0 | (cp >> 6)));
	db_addc(b, (char) (0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
	db_addc(b, (char) (0xE0 | (cp >> 12)));
	db_addc(b, (char) (0x80 | ((cp >> 6) & 0x3F)));
	db_addc(b, (char) (0x80 | (cp & 0x3F)));
    } else {
	db_addc(b, (char) (0xF0 | (cp >> 18)));
	db_addc(b, (char) (0x80 | ((cp >> 12) & 0x3F)));
	db_addc(b, (char) (0x80 | ((cp >> 6) & 0x3F)));
	db_addc(b, (char) (0x80 | (cp & 0x3F)));
    }
}

/* ------------------------------------------------------------------ */
/* configuration (R_HOME/etc/Rai.conf)                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    int  loaded;
    int  enabled;
    int  autostart;
    int  thinking;          /* ask the model to emit reasoning */
    int  strip_think;       /* hide <think>...</think> from the transcript */
    int  port;
    int  ctx_size;
    int  n_predict;
    int  threads;           /* 0 = let the server decide */
    int  gpu_layers;
    int  keep_history;      /* how many past turns to resend */
    int  context_max_chars;
    int  startup_timeout;   /* seconds to wait for the model to load */
    int  request_timeout;   /* seconds of silence before giving up */
    int  font_points;
    int  hotkey;            /* shortcut letter, 0 for none */
    double temperature;
    double top_p;
    char host[64];
    char server_exe[MAX_PATH];
    char model[MAX_PATH];
    char system_prompt_file[MAX_PATH];
    char context_dir[MAX_PATH];
    char extra_args[512];
    char model_url[1024];   /* where to fetch the model on first use */
    char model_sha256[72];  /* its published SHA-256, lower-case hex */
    long long model_bytes;  /* its size, for the disk check and progress */
    int  vision;            /* load the picture reader with the model */
    int  image_max_tokens;  /* tokens per picture; fewer read faster */
    char vision_model[MAX_PATH];   /* the picture reader (mmproj) */
    char vision_url[1024];
    char vision_sha256[72];
    long long vision_bytes;
} aiconf;

static aiconf CFG;

static const char *ai_rhome(void)
{
    static char rhome[MAX_PATH] = "";
    if (!rhome[0]) {
	const char *p = getenv("R_HOME");
	if (p && *p) {
	    strncpy(rhome, p, MAX_PATH - 1);
	    rhome[MAX_PATH - 1] = '\0';
	} else {
	    /* Last resort: the directory two levels above R.dll. */
	    strcpy(rhome, ".");
	}
	/* R_HOME uses forward slashes; Win32 accepts both. */
    }
    return rhome;
}

/* Turn a possibly relative configured path into an absolute one under
   R_HOME.  Backslashes and forward slashes are both accepted. */
static void ai_resolve(const char *in, char *out, size_t outlen)
{
    out[0] = '\0';
    if (!in || !*in) return;
    int absolute = (in[1] == ':') || (in[0] == '/' && in[1] == '/')
	         || (in[0] == '\\' && in[1] == '\\');
    if (absolute)
	snprintf(out, outlen, "%s", in);
    else
	snprintf(out, outlen, "%s/%s", ai_rhome(), in);
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
}

static void ai_trim(char *s)
{
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && (s[n-1] == ' ' || s[n-1] == '\t' ||
		 s[n-1] == '\r' || s[n-1] == '\n')) s[--n] = '\0';
}

static int ai_yes(const char *v)
{
    return !strcasecmp(v, "yes") || !strcasecmp(v, "true") ||
	   !strcasecmp(v, "on")  || !strcmp(v, "1");
}

static void ai_defaults(void)
{
    memset(&CFG, 0, sizeof CFG);
    CFG.enabled           = 1;
    CFG.autostart         = 1;
    CFG.thinking          = 0;
    CFG.strip_think       = 1;
    CFG.port              = 8713;
    CFG.ctx_size          = 8192;
    CFG.n_predict         = 1024;
    CFG.threads           = 0;
    CFG.gpu_layers        = 0;
    CFG.keep_history      = 12;
    CFG.context_max_chars = 12000;
    CFG.startup_timeout   = 240;
    CFG.request_timeout   = 120;
    CFG.font_points       = 0;      /* 0 = follow the console font */
    CFG.hotkey            = 'T';
    CFG.temperature       = 0.3;
    CFG.top_p             = 0.9;
    strcpy(CFG.host, "127.0.0.1");
    ai_resolve("ai/llama/llama-server.exe", CFG.server_exe, MAX_PATH);
    ai_resolve("ai/models/Qwen3.5-4B-Q4_K_M.gguf", CFG.model, MAX_PATH);
    snprintf(CFG.model_url, sizeof CFG.model_url, "%s",
	     "https://huggingface.co/unsloth/Qwen3.5-4B-GGUF/resolve/e87f176479d0855a907a41277aca2f8ee7a09523/"
	     "Qwen3.5-4B-Q4_K_M.gguf");
    snprintf(CFG.model_sha256, sizeof CFG.model_sha256, "%s",
	     "00fe7986ff5f6b463e62455821146049db6f9313603938a70800d1fb69ef11a4");
    CFG.model_bytes = 2740937888LL;
    /* Qwen3.5 reads pictures through this separate projector file. */
    CFG.vision = 1;
    CFG.image_max_tokens = 256;
    ai_resolve("ai/models/Qwen3.5-4B-mmproj-F16.gguf", CFG.vision_model, MAX_PATH);
    snprintf(CFG.vision_url, sizeof CFG.vision_url, "%s",
	     "https://huggingface.co/unsloth/Qwen3.5-4B-GGUF/resolve/e87f176479d0855a907a41277aca2f8ee7a09523/"
	     "mmproj-F16.gguf");
    snprintf(CFG.vision_sha256, sizeof CFG.vision_sha256, "%s",
	     "cd88edcf8d031894960bb0c9c5b9b7e1fea6ebee02b9f7ce925a00d12891f864");
    CFG.vision_bytes = 672423616LL;
    ai_resolve("ai/system_prompt.txt", CFG.system_prompt_file, MAX_PATH);
    ai_resolve("ai/context",           CFG.context_dir,        MAX_PATH);
}

static void ai_load_config(void)
{
    if (CFG.loaded) return;
    ai_defaults();
    CFG.loaded = 1;

    char path[MAX_PATH];
    snprintf(path, MAX_PATH, "%s/etc/Rai.conf", ai_rhome());
    FILE *f = fopen(path, "r");
    if (!f) return;   /* defaults are fine; the panel will report what is missing */

    char line[1024];
    while (fgets(line, sizeof line, f)) {
	char *hash = strchr(line, '#');
	if (hash) *hash = '\0';
	char *eq = strchr(line, '=');
	if (!eq) continue;
	*eq = '\0';
	char *k = line, *v = eq + 1;
	ai_trim(k); ai_trim(v);
	if (!*k) continue;

	if      (!strcasecmp(k, "enabled"))        CFG.enabled = ai_yes(v);
	else if (!strcasecmp(k, "autostart"))      CFG.autostart = ai_yes(v);
	else if (!strcasecmp(k, "thinking"))       CFG.thinking = ai_yes(v);
	else if (!strcasecmp(k, "strip_think"))    CFG.strip_think = ai_yes(v);
	else if (!strcasecmp(k, "port"))           CFG.port = atoi(v);
	else if (!strcasecmp(k, "ctx_size"))       CFG.ctx_size = atoi(v);
	else if (!strcasecmp(k, "n_predict"))      CFG.n_predict = atoi(v);
	else if (!strcasecmp(k, "threads"))        CFG.threads = atoi(v);
	else if (!strcasecmp(k, "gpu_layers"))     CFG.gpu_layers = atoi(v);
	else if (!strcasecmp(k, "keep_history"))   CFG.keep_history = atoi(v);
	else if (!strcasecmp(k, "context_max_chars")) CFG.context_max_chars = atoi(v);
	else if (!strcasecmp(k, "startup_timeout"))CFG.startup_timeout = atoi(v);
	else if (!strcasecmp(k, "request_timeout"))CFG.request_timeout = atoi(v);
	else if (!strcasecmp(k, "font_points"))    CFG.font_points = atoi(v);
	else if (!strcasecmp(k, "temperature"))    CFG.temperature = atof(v);
	else if (!strcasecmp(k, "top_p"))          CFG.top_p = atof(v);
	else if (!strcasecmp(k, "hotkey"))         CFG.hotkey = toupper((unsigned char)v[0]);
	else if (!strcasecmp(k, "host")) {
	    strncpy(CFG.host, v, sizeof(CFG.host) - 1);
	    CFG.host[sizeof(CFG.host) - 1] = '\0';
	}
	else if (!strcasecmp(k, "model_url"))
	    snprintf(CFG.model_url, sizeof CFG.model_url, "%s", v);
	else if (!strcasecmp(k, "model_sha256"))
	    snprintf(CFG.model_sha256, sizeof CFG.model_sha256, "%s", v);
	else if (!strcasecmp(k, "model_bytes"))
	    CFG.model_bytes = strtoll(v, NULL, 10);
	else if (!strcasecmp(k, "vision"))         CFG.vision = ai_yes(v);
	else if (!strcasecmp(k, "image_max_tokens")) CFG.image_max_tokens = atoi(v);
	else if (!strcasecmp(k, "vision_model"))   ai_resolve(v, CFG.vision_model, MAX_PATH);
	else if (!strcasecmp(k, "vision_url"))
	    snprintf(CFG.vision_url, sizeof CFG.vision_url, "%s", v);
	else if (!strcasecmp(k, "vision_sha256"))
	    snprintf(CFG.vision_sha256, sizeof CFG.vision_sha256, "%s", v);
	else if (!strcasecmp(k, "vision_bytes"))
	    CFG.vision_bytes = strtoll(v, NULL, 10);
	else if (!strcasecmp(k, "extra_args")) {
	    strncpy(CFG.extra_args, v, sizeof(CFG.extra_args) - 1);
	    CFG.extra_args[sizeof(CFG.extra_args) - 1] = '\0';
	}
	else if (!strcasecmp(k, "server_exe"))  ai_resolve(v, CFG.server_exe, MAX_PATH);
	else if (!strcasecmp(k, "model"))       ai_resolve(v, CFG.model, MAX_PATH);
	else if (!strcasecmp(k, "system_prompt_file"))
	    ai_resolve(v, CFG.system_prompt_file, MAX_PATH);
	else if (!strcasecmp(k, "context_dir")) ai_resolve(v, CFG.context_dir, MAX_PATH);
    }
    fclose(f);

    if (CFG.port <= 0 || CFG.port > 65535) CFG.port = 8713;
    if (CFG.ctx_size < 512)  CFG.ctx_size = 512;
    if (CFG.n_predict < 16)  CFG.n_predict = 16;
    if (CFG.keep_history < 0) CFG.keep_history = 0;
    if (CFG.startup_timeout < 10) CFG.startup_timeout = 10;
    if (CFG.request_timeout < 10) CFG.request_timeout = 10;
    if (CFG.context_max_chars < 0) CFG.context_max_chars = 0;
    if (CFG.image_max_tokens < 0) CFG.image_max_tokens = 0;
}

int aichat_enabled(void)
{
    ai_load_config();
    return CFG.enabled;
}

int aichat_hotkey(void)
{
    ai_load_config();
    return CFG.hotkey;
}

/* ------------------------------------------------------------------ */
/* course material                                                     */
/* ------------------------------------------------------------------ */

static const char AI_FALLBACK_PROMPT[] =
    "You are an assistant built into RGui, helping a student with a "
    "statistics course that uses R.\n"
    "How to answer:\n"
    "- Your main job is R, statistics, handling data and writing up "
    "results for this course. Put your effort there.\n"
    "- If a question is about something else, answer it briefly and "
    "plainly. Do not refuse ordinary questions and do not lecture or "
    "philosophise; where it fits, offer to get back to the course.\n"
    "- Prefer base R and the packages the course already uses. Do not "
    "introduce a new package unless there is no reasonable base R way, "
    "and say so when you do.\n"
    "- Put every piece of runnable code in a fenced block that starts "
    "with ```r on its own line and ends with ``` on its own line, so the "
    "Copy code button can find it.\n"
    "- Keep code short and commented, and explain what the output means "
    "in plain language.\n"
    "- When reference material is supplied below, follow its notation, "
    "method and conventions even where another approach would also work.\n"
    "- If you are unsure, say so rather than inventing a function name.\n"
    "- When a picture is attached (a plot, a screenshot, a photo of an "
    "exercise), first say briefly what you see in it that matters, then "
    "answer. Read its text exactly; if part is unreadable, say so rather "
    "than guess.\n";

/* Read a whole file as UTF-8 text.  Returns malloc'd text, or NULL.
   A UTF-8 BOM is dropped; CRLF is normalised to LF. */
static char *ai_read_text_file(const char *path, size_t limit)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    if (limit && (size_t) sz > limit) sz = (long) limit;
    char *buf = (char *) malloc((size_t) sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t) sz, f);
    fclose(f);
    buf[got] = '\0';

    char *start = buf;
    if (got >= 3 && (unsigned char) buf[0] == 0xEF &&
	(unsigned char) buf[1] == 0xBB && (unsigned char) buf[2] == 0xBF)
	start = buf + 3;

    char *out = (char *) malloc(strlen(start) + 1);
    if (!out) { free(buf); return NULL; }
    char *d = out;
    for (char *s = start; *s; s++) if (*s != '\r') *d++ = *s;
    *d = '\0';
    free(buf);
    return out;
}

/* Count how many of the question's words of 4+ characters occur in text.
   Deliberately crude: it only has to order a handful of course files. */
static int ai_relevance(const char *text, const char *question)
{
    if (!text || !question) return 0;
    int score = 0;
    char word[64];
    const char *q = question;
    while (*q) {
	int n = 0;
	while (*q && (isalnum((unsigned char) *q) || *q == '.' || *q == '_')) {
	    if (n < (int) sizeof(word) - 1)
		word[n++] = (char) tolower((unsigned char) *q);
	    q++;
	}
	word[n] = '\0';
	if (!n) { if (!*q) break; q++; continue; }
	if (n < 4) continue;
	for (const char *t = text; *t; t++) {
	    if (tolower((unsigned char) *t) != word[0]) continue;
	    int i = 1;
	    while (word[i] && t[i] &&
		   tolower((unsigned char) t[i]) == word[i]) i++;
	    if (!word[i]) { score++; break; }
	}
    }
    return score;
}

typedef struct {
    char  path[2 * MAX_PATH];
    char  name[MAX_PATH];
    char *text;
    int   score;
} aidoc;

/* Build the system message: the course prompt plus as much reference
   material as the budget allows, most relevant file first. */
static char *ai_build_system_prompt(const char *question)
{
    dynbuf out;
    db_init(&out);

    char *prompt = ai_read_text_file(CFG.system_prompt_file, 64 * 1024);
    db_add(&out, prompt ? prompt : AI_FALLBACK_PROMPT);
    free(prompt);
    db_add(&out, "\n");

    if (CFG.context_max_chars <= 0 || !CFG.context_dir[0])
	return db_release(&out);

    char pattern[MAX_PATH + 8];
    snprintf(pattern, sizeof pattern, "%s\\*", CFG.context_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return db_release(&out);

    aidoc *docs = NULL;
    int ndocs = 0, cdocs = 0;
    do {
	if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
	const char *ext = strrchr(fd.cFileName, '.');
	if (!ext) continue;
	if (strcasecmp(ext, ".txt") && strcasecmp(ext, ".md") &&
	    strcasecmp(ext, ".r")   && strcasecmp(ext, ".rmd") &&
	    strcasecmp(ext, ".csv")) continue;
	if (ndocs == cdocs) {
	    int nc = cdocs ? cdocs * 2 : 8;
	    aidoc *nd = (aidoc *) realloc(docs, nc * sizeof(aidoc));
	    if (!nd) break;
	    docs = nd; cdocs = nc;
	}
	aidoc *d = &docs[ndocs];
	snprintf(d->path, sizeof d->path, "%s\\%s", CFG.context_dir, fd.cFileName);
	snprintf(d->name, sizeof d->name, "%s", fd.cFileName);
	d->text = ai_read_text_file(d->path, (size_t) CFG.context_max_chars);
	if (!d->text) continue;
	d->score = ai_relevance(d->text, question);
	ndocs++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    /* Highest score first, then by name, so the choice is reproducible. */
    for (int i = 1; i < ndocs; i++) {
	aidoc tmp = docs[i];
	int j = i - 1;
	while (j >= 0 && (docs[j].score < tmp.score ||
			  (docs[j].score == tmp.score &&
			   strcmp(docs[j].name, tmp.name) > 0))) {
	    docs[j+1] = docs[j]; j--;
	}
	docs[j+1] = tmp;
    }

    if (ndocs > 0) {
	db_add(&out,
	       "\n=== COURSE REFERENCE MATERIAL ===\n"
	       "The following is supplied by the student as the authority "
	       "for this course. Follow it in preference to your own "
	       "habits.\n");
	size_t budget = (size_t) CFG.context_max_chars;
	for (int i = 0; i < ndocs; i++) {
	    if (budget == 0) break;
	    size_t len = strlen(docs[i].text);
	    db_add(&out, "\n--- file: ");
	    db_add(&out, docs[i].name);
	    db_add(&out, " ---\n");
	    if (len > budget) {
		db_addn(&out, docs[i].text, budget);
		db_add(&out, "\n[...truncated...]\n");
		budget = 0;
	    } else {
		db_add(&out, docs[i].text);
		budget -= len;
	    }
	}
	db_add(&out, "\n=== END OF COURSE REFERENCE MATERIAL ===\n");
    }

    for (int i = 0; i < ndocs; i++) free(docs[i].text);
    free(docs);
    return db_release(&out);
}

/* ------------------------------------------------------------------ */
/* JSON: just enough of it                                             */
/* ------------------------------------------------------------------ */

static void json_escape(dynbuf *b, const char *s)
{
    for (const unsigned char *p = (const unsigned char *) s; *p; p++) {
	switch (*p) {
	case '"':  db_add(b, "\\\""); break;
	case '\\': db_add(b, "\\\\"); break;
	case '\n': db_add(b, "\\n");  break;
	case '\r': db_add(b, "\\r");  break;
	case '\t': db_add(b, "\\t");  break;
	case '\b': db_add(b, "\\b");  break;
	case '\f': db_add(b, "\\f");  break;
	default:
	    if (*p < 0x20) {
		char tmp[8];
		snprintf(tmp, sizeof tmp, "\\u%04x", (unsigned) *p);
		db_add(b, tmp);
	    } else
		db_addc(b, (char) *p);
	}
    }
}

/* Decode a JSON string body starting just after the opening quote.
   Returns a pointer to the closing quote, or NULL if malformed. */
static const char *json_unescape(const char *p, dynbuf *out)
{
    while (*p) {
	if (*p == '"') return p;
	if (*p != '\\') { db_addc(out, *p++); continue; }
	p++;
	switch (*p) {
	case '"':  db_addc(out, '"');  p++; break;
	case '\\': db_addc(out, '\\'); p++; break;
	case '/':  db_addc(out, '/');  p++; break;
	case 'n':  db_addc(out, '\n'); p++; break;
	case 'r':  db_addc(out, '\r'); p++; break;
	case 't':  db_addc(out, '\t'); p++; break;
	case 'b':  db_addc(out, '\b'); p++; break;
	case 'f':  db_addc(out, '\f'); p++; break;
	case 'u': {
	    unsigned int cp = 0;
	    for (int i = 1; i <= 4; i++) {
		char c = p[i];
		if (!isxdigit((unsigned char) c)) return NULL;
		cp = cp * 16 + (unsigned)
		    (c <= '9' ? c - '0' : (tolower((unsigned char) c) - 'a' + 10));
	    }
	    p += 5;
	    if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
		unsigned int lo = 0;
		int ok = 1;
		for (int i = 2; i <= 5; i++) {
		    char c = p[i];
		    if (!isxdigit((unsigned char) c)) { ok = 0; break; }
		    lo = lo * 16 + (unsigned)
			(c <= '9' ? c - '0' : (tolower((unsigned char) c) - 'a' + 10));
		}
		if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
		    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
		    p += 6;
		}
	    }
	    db_add_codepoint(out, cp);
	    break;
	}
	default: return NULL;
	}
    }
    return NULL;
}

/* Find  "key" : "..."  and return the decoded value (malloc'd), or NULL.
   String values are skipped over properly, so a key name appearing inside
   some other value cannot fool it. */
static char *json_find_string(const char *json, const char *key)
{
    size_t klen = strlen(key);
    const char *p = json;
    while (*p) {
	if (*p != '"') { p++; continue; }
	dynbuf name; db_init(&name);
	const char *end = json_unescape(p + 1, &name);
	if (!end) { db_free(&name); return NULL; }
	int match = (name.n == klen && name.s && !memcmp(name.s, key, klen));
	db_free(&name);
	p = end + 1;
	if (!match) continue;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
	if (*p != ':') continue;      /* it was a value, not a key */
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
	if (*p != '"') return NULL;   /* null / number / object: no string */
	dynbuf val; db_init(&val);
	if (!json_unescape(p + 1, &val)) { db_free(&val); return NULL; }
	return db_release(&val);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* HTTP over Winsock, loopback only                                    */
/* ------------------------------------------------------------------ */

/* Winsock rather than WinHTTP/WinINet on purpose: those consult the
   system proxy configuration, which on a managed machine can be set to
   something that breaks even loopback requests, and they cannot be
   unblocked from another thread as cleanly as shutdown() on a socket. */

static int  g_wsa_up = 0;
static CRITICAL_SECTION g_cs;
static int  g_cs_up = 0;
static SOCKET g_active_sock = INVALID_SOCKET;   /* guarded by g_cs */
static volatile LONG g_cancel = 0;

static void ai_lock(void)   { if (g_cs_up) EnterCriticalSection(&g_cs); }
static void ai_unlock(void) { if (g_cs_up) LeaveCriticalSection(&g_cs); }

static int ai_wsa_start(void)
{
    if (g_wsa_up) return 1;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    g_wsa_up = 1;
    return 1;
}

static SOCKET ai_connect(const char *host, int port, int timeout_s)
{
    if (!ai_wsa_start()) return INVALID_SOCKET;

    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res)
	return INVALID_SOCKET;

    SOCKET s = INVALID_SOCKET;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
	s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
	if (s == INVALID_SOCKET) continue;
	if (connect(s, ai->ai_addr, (int) ai->ai_addrlen) == 0) break;
	closesocket(s);
	s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    DWORD tv = (DWORD) timeout_s * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *) &tv, sizeof tv);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *) &one, sizeof one);
    return s;
}

static int ai_send_all(SOCKET s, const char *buf, size_t len)
{
    while (len) {
	int n = send(s, buf, (int) (len > 32768 ? 32768 : len), 0);
	if (n <= 0) return 0;
	buf += n; len -= (size_t) n;
    }
    return 1;
}

/* Buffered reader that also undoes chunked transfer encoding. */
typedef struct {
    SOCKET s;
    char   buf[16384];
    int    len, pos;
    int    chunked;
    long   remaining;    /* bytes left in this chunk, or in the body */
    int    have_length;  /* Content-Length was present */
    int    done;
} httpstream;

static void hs_init(httpstream *hs, SOCKET s)
{
    memset(hs, 0, sizeof *hs);
    hs->s = s;
    hs->remaining = -1;
}

/* Refill the raw buffer.  Returns bytes read, 0 on clean EOF, -1 on error. */
static int hs_fill(httpstream *hs)
{
    if (hs->pos < hs->len) return hs->len - hs->pos;
    hs->pos = hs->len = 0;
    int n = recv(hs->s, hs->buf, (int) sizeof hs->buf, 0);
    if (n <= 0) return n == 0 ? 0 : -1;
    hs->len = n;
    return n;
}

/* Read one raw CRLF- or LF-terminated line (terminator stripped).
   Returns 1 on success, 0 on EOF, -1 on error. */
static int hs_raw_line(httpstream *hs, dynbuf *out)
{
    out->n = 0;
    if (out->s) out->s[0] = '\0';
    for (;;) {
	if (hs->pos >= hs->len) {
	    int n = hs_fill(hs);
	    if (n <= 0) return out->n ? 1 : n;
	}
	char c = hs->buf[hs->pos++];
	if (c == '\n') {
	    if (out->n && out->s[out->n - 1] == '\r') {
		out->n--; out->s[out->n] = '\0';
	    }
	    return 1;
	}
	db_addc(out, c);
    }
}

/* Read up to max decoded body bytes.  Returns count, 0 at end of body,
   -1 on error. */
static int hs_body(httpstream *hs, char *out, int max)
{
    if (hs->done) return 0;

    if (hs->chunked && hs->remaining <= 0) {
	dynbuf line; db_init(&line);
	/* after the first chunk there is a bare CRLF to swallow */
	if (hs->remaining == 0) {
	    if (hs_raw_line(hs, &line) <= 0) { db_free(&line); return -1; }
	}
	if (hs_raw_line(hs, &line) <= 0) { db_free(&line); return -1; }
	long sz = strtol(line.s ? line.s : "0", NULL, 16);
	db_free(&line);
	if (sz <= 0) { hs->done = 1; return 0; }
	hs->remaining = sz;
    } else if (!hs->chunked && hs->have_length && hs->remaining <= 0) {
	hs->done = 1;
	return 0;
    }

    if (hs->pos >= hs->len) {
	int n = hs_fill(hs);
	if (n < 0) return -1;
	if (n == 0) { hs->done = 1; return 0; }
    }
    int avail = hs->len - hs->pos;
    if (avail > max) avail = max;
    if (hs->remaining > 0 && avail > hs->remaining) avail = (int) hs->remaining;
    memcpy(out, hs->buf + hs->pos, (size_t) avail);
    hs->pos += avail;
    if (hs->remaining > 0) hs->remaining -= avail;
    return avail;
}

/* Send a request and consume the status line and headers.
   Returns the HTTP status code, or -1.  On success the stream is
   positioned at the first body byte and knows its framing. */
static int hs_request(httpstream *hs, const char *method, const char *path,
		      const char *body, size_t bodylen)
{
    dynbuf req; db_init(&req);
    db_add(&req, method); db_add(&req, " "); db_add(&req, path);
    db_add(&req, " HTTP/1.1\r\nHost: ");
    db_add(&req, CFG.host);
    char hdr[128];
    snprintf(hdr, sizeof hdr, ":%d\r\n", CFG.port);
    db_add(&req, hdr);
    db_add(&req, "User-Agent: RGui-AI\r\nAccept: text/event-stream, application/json\r\n"
		 "Connection: close\r\n");
    if (body) {
	snprintf(hdr, sizeof hdr, "Content-Length: %lu\r\n", (unsigned long) bodylen);
	db_add(&req, hdr);
	db_add(&req, "Content-Type: application/json\r\n");
    }
    db_add(&req, "\r\n");
    if (body) db_addn(&req, body, bodylen);

    int ok = ai_send_all(hs->s, req.s, req.n);
    db_free(&req);
    if (!ok) return -1;

    dynbuf line; db_init(&line);
    if (hs_raw_line(hs, &line) <= 0) { db_free(&line); return -1; }
    int status = -1;
    if (line.s && !strncmp(line.s, "HTTP/", 5)) {
	const char *sp = strchr(line.s, ' ');
	if (sp) status = atoi(sp + 1);
    }
    for (;;) {
	if (hs_raw_line(hs, &line) <= 0) { db_free(&line); return -1; }
	if (!line.n) break;                    /* blank line: headers done */
	if (!strncasecmp(line.s, "Transfer-Encoding:", 18)) {
	    if (strstr(line.s, "chunked") || strstr(line.s, "Chunked"))
		hs->chunked = 1;
	} else if (!strncasecmp(line.s, "Content-Length:", 15)) {
	    hs->have_length = 1;
	    hs->remaining = atol(line.s + 15);
	}
    }
    db_free(&line);
    if (!hs->chunked && !hs->have_length) hs->remaining = -1;  /* read to EOF */
    return status;
}

/* One-shot request; the decoded body is returned in *out (may be NULL). */
static int ai_http(const char *method, const char *path,
		   const char *body, char **out, int timeout_s)
{
    if (out) *out = NULL;
    SOCKET s = ai_connect(CFG.host, CFG.port, timeout_s);
    if (s == INVALID_SOCKET) return -1;
    httpstream hs;
    hs_init(&hs, s);
    int status = hs_request(&hs, method, path, body, body ? strlen(body) : 0);
    if (status > 0 && out) {
	dynbuf b; db_init(&b);
	char tmp[4096];
	int n;
	while ((n = hs_body(&hs, tmp, (int) sizeof tmp)) > 0)
	    db_addn(&b, tmp, (size_t) n);
	*out = db_release(&b);
    }
    closesocket(s);
    return status;
}

/* ------------------------------------------------------------------ */
/* the llama-server helper process                                     */
/* ------------------------------------------------------------------ */

static HANDLE g_job      = NULL;
static HANDLE g_srv_proc = NULL;
static DWORD  g_srv_pid  = 0;
static wchar_t g_srv_log[MAX_PATH] = L"";   /* llama-server's stdout+stderr */

/* The warm-up thread started when the panel opens and the answer thread
   started by Send can both reach ai_server_start().  Without this lock
   they race and the loser leaves a second llama-server that fails to
   bind the port.  It is a separate lock from g_cs because starting the
   server blocks for seconds and g_cs is taken by the GUI thread. */
static CRITICAL_SECTION g_srv_cs;
static int g_srv_cs_up = 0;

static void ai_srv_lock(void)   { if (g_srv_cs_up) EnterCriticalSection(&g_srv_cs); }
static void ai_srv_unlock(void) { if (g_srv_cs_up) LeaveCriticalSection(&g_srv_cs); }

/* 200 means the model is loaded and ready; 503 means still loading. */
static int ai_server_health(void)
{
    char *body = NULL;
    int st = ai_http("GET", "/health", NULL, &body, 3);
    free(body);
    return st;
}

static int ai_file_exists(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* 'rgui split' leaves the model and the picture reader as one series of
   pieces, ILA_1.jpg, ILA_2.jpg, ... (only their names are pictures'):
   the model's bytes, then the picture reader's.  Copied into the models
   folder by hand on a computer without internet, they are joined the
   first time the assistant opens. */
#define AI_PIECES     "ILA"
#define AI_MAX_PIECES 999

/* Piece i (from 1), beside the model, in out; whether it is there. */
static int ai_piece_name(int i, char *out, size_t outlen)
{
    const char *sl = strrchr(CFG.model, '\\');
    if (sl)
	snprintf(out, outlen, "%.*s\\%s_%d.jpg", (int) (sl - CFG.model), CFG.model,
		 AI_PIECES, i);
    else
	snprintf(out, outlen, "%s_%d.jpg", AI_PIECES, i);
    return ai_file_exists(out);
}

static int ai_has_pieces(void)
{
    char first[MAX_PATH + 32];
    return CFG.model[0] && ai_piece_name(1, first, sizeof first);
}

/* The picture reader is switched on and on disk. */
static int ai_vision_ready(void)
{
    return CFG.vision && CFG.vision_model[0] && ai_file_exists(CFG.vision_model);
}

/* It is switched on, not on disk, and there is somewhere to get it
   from: the pieces, or a download. */
static int ai_vision_missing(void)
{
    return CFG.vision && CFG.vision_model[0] && !ai_file_exists(CFG.vision_model) &&
	(CFG.vision_url[0] || ai_has_pieces());
}

/* Whether the running server was started with the picture reader. */
static volatile LONG g_srv_vision = 0;

/* Start llama-server as a child in a job object that kills it when RGui
   exits, so nothing is left holding the pendrive open.  Returns 1 if a
   process was started (or one was already running), 0 with a message in
   err otherwise. */
static int ai_server_start_locked(char *err, size_t errlen)
{
    if (g_srv_proc) {
	if (WaitForSingleObject(g_srv_proc, 0) == WAIT_TIMEOUT) return 1;
	CloseHandle(g_srv_proc);
	g_srv_proc = NULL;
    }
    /* Somebody else may already be serving on that port. */
    if (ai_server_health() > 0) return 1;

    if (!ai_file_exists(CFG.server_exe)) {
	snprintf(err, errlen,
		 "The model server was not found:\r\n  %s\r\n\r\n"
		 "Check server_exe in R_HOME\\etc\\Rai.conf.", CFG.server_exe);
	return 0;
    }
    if (!ai_file_exists(CFG.model)) {
	snprintf(err, errlen,
		 "The model file was not found:\r\n  %s\r\n\r\n"
		 "Check model in R_HOME\\etc\\Rai.conf.", CFG.model);
	return 0;
    }

    if (!g_job) {
	g_job = CreateJobObject(NULL, NULL);
	if (g_job) {
	    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
	    memset(&li, 0, sizeof li);
	    li.BasicLimitInformation.LimitFlags =
		JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	    SetInformationJobObject(g_job, JobObjectExtendedLimitInformation,
				    &li, sizeof li);
	}
    }

    dynbuf cmd; db_init(&cmd);
    char num[64];
    db_add(&cmd, "\""); db_add(&cmd, CFG.server_exe); db_add(&cmd, "\"");
    db_add(&cmd, " -m \""); db_add(&cmd, CFG.model); db_add(&cmd, "\"");
    db_add(&cmd, " --host "); db_add(&cmd, CFG.host);
    snprintf(num, sizeof num, " --port %d", CFG.port);          db_add(&cmd, num);
    snprintf(num, sizeof num, " -c %d", CFG.ctx_size);          db_add(&cmd, num);
    if (CFG.threads > 0) {
	snprintf(num, sizeof num, " -t %d", CFG.threads);       db_add(&cmd, num);
    }
    snprintf(num, sizeof num, " -ngl %d", CFG.gpu_layers);      db_add(&cmd, num);
    /* The picture reader, when it is there; text works without it. */
    int vision = ai_vision_ready();
    if (vision) {
	db_add(&cmd, " --mmproj \""); db_add(&cmd, CFG.vision_model); db_add(&cmd, "\"");
	if (CFG.image_max_tokens > 0) {
	    snprintf(num, sizeof num, " --image-max-tokens %d", CFG.image_max_tokens);
	    db_add(&cmd, num);
	}
    }
    if (CFG.extra_args[0]) { db_add(&cmd, " "); db_add(&cmd, CFG.extra_args); }

    /* Run it from the server's own directory so that the DLLs shipped
       beside it (ggml, llama, the OpenMP runtime) are found without
       touching PATH. */
    char workdir[MAX_PATH];
    snprintf(workdir, MAX_PATH, "%s", CFG.server_exe);
    char *slash = strrchr(workdir, '\\');
    if (slash) *slash = '\0'; else strcpy(workdir, ".");

    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    memset(&pi, 0, sizeof pi);

    /* Keep the server's own output.  When it refuses to start -- an
       option renamed in a newer llama.cpp, a missing DLL, a truncated
       model -- the reason is in there, and ai_server_log_reason() puts
       it in the status line instead of a bare "exited". */
    HANDLE logh = INVALID_HANDLE_VALUE;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    BOOL inherit = FALSE;
    {
	wchar_t tmp[MAX_PATH];
	DWORD n = GetTempPathW(MAX_PATH, tmp);
	if (n > 0 && n < MAX_PATH - 32) {
	    wcscat(tmp, L"rgui-llama-server.log");
	    wcscpy(g_srv_log, tmp);
	    SECURITY_ATTRIBUTES sa;
	    sa.nLength = sizeof sa;
	    sa.lpSecurityDescriptor = NULL;
	    sa.bInheritHandle = TRUE;
	    logh = CreateFileW(tmp, GENERIC_WRITE,
			       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			       &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	}
    }
    if (logh != INVALID_HANDLE_VALUE) {
	SIZE_T sz = 0;
	InitializeProcThreadAttributeList(NULL, 1, 0, &sz);
	attrs = (LPPROC_THREAD_ATTRIBUTE_LIST) malloc(sz);
	if (attrs && InitializeProcThreadAttributeList(attrs, 1, 0, &sz)) {
	    if (UpdateProcThreadAttribute(attrs, 0,
					  PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
					  &logh, sizeof logh, NULL, NULL)) {
		si.lpAttributeList = attrs;
		si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
		si.StartupInfo.hStdInput  = NULL;
		si.StartupInfo.hStdOutput = logh;
		si.StartupInfo.hStdError  = logh;
		inherit = TRUE;
	    } else {
		DeleteProcThreadAttributeList(attrs);
		free(attrs);
		attrs = NULL;
	    }
	} else {
	    free(attrs);
	    attrs = NULL;
	}
    }
    DWORD cflags = CREATE_NO_WINDOW | CREATE_SUSPENDED |
		   (attrs ? EXTENDED_STARTUPINFO_PRESENT : 0);
    /* cb has to match the flag: the extended size only with the flag. */
    si.StartupInfo.cb = attrs ? sizeof(STARTUPINFOEXW) : sizeof(STARTUPINFOW);

    wchar_t *wcmd = u8_to_wcs(cmd.s);
    wchar_t *wdir = u8_to_wcs(workdir);
    db_free(&cmd);
    BOOL ok = FALSE;
    if (wcmd && wdir) {
	ok = CreateProcessW(NULL, wcmd, NULL, NULL, inherit,
			    cflags | CREATE_BREAKAWAY_FROM_JOB,
			    NULL, wdir, &si.StartupInfo, &pi);
	if (!ok)
	    ok = CreateProcessW(NULL, wcmd, NULL, NULL, inherit, cflags,
				NULL, wdir, &si.StartupInfo, &pi);
    }
    DWORD lasterr = GetLastError();
    if (attrs) { DeleteProcThreadAttributeList(attrs); free(attrs); }
    if (logh != INVALID_HANDLE_VALUE) CloseHandle(logh);  /* child has its own */
    if (!wcmd || !wdir) {
	free(wcmd); free(wdir);
	snprintf(err, errlen, "Out of memory starting the model server.");
	return 0;
    }
    free(wcmd); free(wdir);
    SetLastError(lasterr);
    if (!ok) {
	snprintf(err, errlen,
		 "Could not start the model server (Windows error %lu):\r\n  %s",
		 (unsigned long) GetLastError(), CFG.server_exe);
	return 0;
    }

    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_srv_proc = pi.hProcess;
    g_srv_pid  = pi.dwProcessId;
    InterlockedExchange(&g_srv_vision, vision);
    return 1;
}

static int ai_server_start(char *err, size_t errlen)
{
    ai_srv_lock();
    int ok = ai_server_start_locked(err, errlen);
    ai_srv_unlock();
    return ok;
}

/* The last line of llama-server's output that mentions an error, trimmed
   to fit a status line.  Returns 1 if one was found. */
static int ai_server_log_reason(char *out, size_t outlen)
{
    out[0] = '\0';
    if (!g_srv_log[0]) return 0;
    HANDLE h = CreateFileW(g_srv_log, GENERIC_READ,
			   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			   NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char buf[16384];
    DWORD got = 0;
    LARGE_INTEGER size;
    if (GetFileSizeEx(h, &size) && size.QuadPart > (LONGLONG) sizeof buf - 1) {
	LARGE_INTEGER off;
	off.QuadPart = size.QuadPart - (LONGLONG) (sizeof buf - 1);
	SetFilePointerEx(h, off, NULL, FILE_BEGIN);
    }
    ReadFile(h, buf, (DWORD) sizeof buf - 1, &got, NULL);
    CloseHandle(h);
    buf[got] = '\0';

    const char *best = NULL;
    size_t bestlen = 0;
    for (char *line = buf; *line; ) {
	char *end = strchr(line, '\n');
	size_t len = end ? (size_t) (end - line) : strlen(line);
	for (size_t i = 0; i + 5 <= len; i++) {
	    if (!strncasecmp(line + i, "error", 5) ||
		(i + 6 <= len && !strncasecmp(line + i, "failed", 6))) {
		best = line; bestlen = len;
		break;
	    }
	}
	if (!end) break;
	line = end + 1;
    }
    if (!best) return 0;
    while (bestlen && (best[bestlen-1] == '\r' || best[bestlen-1] == ' '))
	bestlen--;
    if (bestlen >= outlen) bestlen = outlen - 1;
    memcpy(out, best, bestlen);
    out[bestlen] = '\0';
    return 1;
}

static void ai_server_stop(void)
{
    if (g_srv_proc) {
	TerminateProcess(g_srv_proc, 0);
	/* Gone before anyone asks the port again (a restart would find the
	   dying server still answering /health). */
	WaitForSingleObject(g_srv_proc, 5000);
	CloseHandle(g_srv_proc);
	g_srv_proc = NULL;
	g_srv_pid  = 0;
	InterlockedExchange(&g_srv_vision, 0);
    }
    if (g_job) { CloseHandle(g_job); g_job = NULL; }
}

/* ------------------------------------------------------------------ */
/* conversation store (main thread only)                               */
/* ------------------------------------------------------------------ */

/* imgs: the pictures that went with a question (data URLs). */
typedef struct { char *role; char *content; char **imgs; int nimg; } aimsg;

static aimsg *g_conv  = NULL;
static int    g_nconv = 0, g_cconv = 0;

static void conv_add(const char *role, const char *content)
{
    if (g_nconv == g_cconv) {
	int nc = g_cconv ? g_cconv * 2 : 16;
	aimsg *n = (aimsg *) realloc(g_conv, nc * sizeof(aimsg));
	if (!n) return;
	g_conv = n; g_cconv = nc;
    }
    g_conv[g_nconv].role    = xstrdup(role);
    g_conv[g_nconv].content = xstrdup(content);
    g_conv[g_nconv].imgs    = NULL;
    g_conv[g_nconv].nimg    = 0;
    if (g_conv[g_nconv].role && g_conv[g_nconv].content) g_nconv++;
}

/* As conv_add, and the message takes over imgs (an array of n malloc'd
   data URLs, itself malloc'd). */
static void conv_add_imgs(const char *role, const char *content, char **imgs, int n)
{
    int before = g_nconv;
    conv_add(role, content);
    if (g_nconv > before) {
	g_conv[before].imgs = imgs;
	g_conv[before].nimg = n;
    } else {
	for (int i = 0; i < n; i++) free(imgs[i]);
	free(imgs);
    }
}

static void conv_clear(void)
{
    for (int i = 0; i < g_nconv; i++) {
	free(g_conv[i].role);
	free(g_conv[i].content);
	for (int k = 0; k < g_conv[i].nimg; k++) free(g_conv[i].imgs[k]);
	free(g_conv[i].imgs);
    }
    g_nconv = 0;
}

/* Pictures waiting to go with the next question: data URLs, and a name
   for each to show.  At most AI_MAX_IMAGES go in one request, history
   included; each costs image_max_tokens of the context. */
#define AI_MAX_IMAGES 4
static char *g_pimg[AI_MAX_IMAGES];
static char  g_pimg_label[AI_MAX_IMAGES][200];
static int   g_npimg = 0;

/* One message's "content": a string, or -- with pictures -- the list of
   parts of the OpenAI format, pictures first.  Pictures that no longer
   fit are replaced by a note, so the model knows there was one. */
static void ai_put_content(dynbuf *b, const char *text, char *const *imgs,
			   int nimg, int show)
{
    if (nimg && show) {
	db_add(b, "\"content\":[");
	for (int i = 0; i < nimg; i++) {
	    db_add(b, "{\"type\":\"image_url\",\"image_url\":{\"url\":\"");
	    json_escape(b, imgs[i]);
	    db_add(b, "\"}},");
	}
	db_add(b, "{\"type\":\"text\",\"text\":\"");
	json_escape(b, text);
	db_add(b, "\"}]");
    } else {
	db_add(b, "\"content\":\"");
	json_escape(b, text);
	if (nimg)
	    json_escape(b, "\n[A picture was attached here; it is no longer shown.]");
	db_add(b, "\"");
    }
}

/* Build the whole /v1/chat/completions body, with the pictures waiting
   in g_pimg going with the question.  Runs on the main thread; the
   worker only ever sees the finished string. */
static char *ai_build_request(const char *question)
{
    char *sys = ai_build_system_prompt(question);
    dynbuf b; db_init(&b);
    char num[96];

    db_add(&b, "{\"messages\":[{\"role\":\"system\",\"content\":\"");
    json_escape(&b, sys ? sys : "");
    db_add(&b, "\"}");
    free(sys);

    int first = g_nconv - CFG.keep_history;
    if (first < 0) first = 0;
    /* Earlier pictures stay for follow-up questions, newest first, while
       they fit; the server reuses what it has already read of them. */
    int budget = ai_vision_ready() ? AI_MAX_IMAGES - g_npimg : 0;
    unsigned char *show = (unsigned char *) calloc((size_t) g_nconv + 1, 1);
    for (int i = g_nconv - 1; show && i >= first; i--)
	if (g_conv[i].nimg && g_conv[i].nimg <= budget) {
	    show[i] = 1;
	    budget -= g_conv[i].nimg;
	}
    for (int i = first; i < g_nconv; i++) {
	db_add(&b, ",{\"role\":\"");
	json_escape(&b, g_conv[i].role);
	db_add(&b, "\",");
	ai_put_content(&b, g_conv[i].content, g_conv[i].imgs, g_conv[i].nimg,
		       show ? show[i] : 0);
	db_add(&b, "}");
    }
    free(show);
    db_add(&b, ",{\"role\":\"user\",");
    ai_put_content(&b, question, g_pimg, g_npimg, 1);
    db_add(&b, "}]");

    snprintf(num, sizeof num, ",\"temperature\":%.3f", CFG.temperature);
    db_add(&b, num);
    snprintf(num, sizeof num, ",\"top_p\":%.3f", CFG.top_p);
    db_add(&b, num);
    snprintf(num, sizeof num, ",\"max_tokens\":%d", CFG.n_predict);
    db_add(&b, num);
    db_add(&b, ",\"stream\":true");
    /* Qwen3-style models expose reasoning through this switch; servers
       that do not know the field ignore it. */
    db_add(&b, CFG.thinking
	   ? ",\"chat_template_kwargs\":{\"enable_thinking\":true}"
	   : ",\"chat_template_kwargs\":{\"enable_thinking\":false}");
    db_add(&b, "}");
    return db_release(&b);
}

/* ================================================================== */
/* worker thread  -- no R API, no GraphApp, no window calls below here */
/* ================================================================== */

#define WM_AI_DATA    (WM_USER + 21)   /* text waiting in g_pending      */
#define WM_AI_STATUS  (WM_USER + 22)   /* lParam: malloc'd char*, we free */
#define WM_AI_DONE    (WM_USER + 23)   /* wParam: 1 ok / 0 failed        */
#define WM_AI_DLDONE  (WM_USER + 24)   /* model download ended, wParam ok */

static HWND   g_msgwin = NULL;
static dynbuf g_pending;                /* guarded by g_cs */
static volatile LONG g_post_pending = 0;
static volatile LONG g_busy = 0;
static HANDLE g_worker = NULL;
static volatile LONG g_req_images = 0;   /* pictures in the request in flight */

static void w_emit(const char *s, size_t n)
{
    if (!n) return;
    ai_lock();
    db_addn(&g_pending, s, n);
    ai_unlock();
    if (InterlockedCompareExchange(&g_post_pending, 1, 0) == 0)
	PostMessage(g_msgwin, WM_AI_DATA, 0, 0);
}

static void w_status(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    char *copy = xstrdup(buf);
    if (copy && !PostMessage(g_msgwin, WM_AI_STATUS, 0, (LPARAM) copy))
	free(copy);
}

/* Emit everything in raw[*emitted..] that lies outside <think> blocks,
   holding back any trailing fragment that might be the start of a tag. */
static void w_emit_filtered(dynbuf *raw, size_t *emitted, int *in_think)
{
    static const char OPEN[]  = "<think>";
    static const char CLOSE[] = "</think>";
    const size_t olen = sizeof OPEN - 1, clen = sizeof CLOSE - 1;

    for (;;) {
	if (*emitted >= raw->n) return;
	const char *base = raw->s + *emitted;
	size_t avail = raw->n - *emitted;
	const char *tag = *in_think ? CLOSE : OPEN;
	size_t tlen = *in_think ? clen : olen;

	const char *hit = NULL;
	for (size_t i = 0; i + tlen <= avail; i++)
	    if (base[i] == tag[0] && !memcmp(base + i, tag, tlen)) {
		hit = base + i; break;
	    }

	if (hit) {
	    if (!*in_think) w_emit(base, (size_t) (hit - base));
	    *emitted += (size_t) (hit - base) + tlen;
	    *in_think = !*in_think;
	    continue;
	}
	/* No complete tag.  Keep back tlen-1 bytes in case one is arriving. */
	size_t hold = tlen - 1;
	if (avail <= hold) return;
	size_t safe = avail - hold;
	if (!*in_think) w_emit(base, safe);
	*emitted += safe;
	return;
    }
}

/* Wait for the server to answer /health with 200, or give up.
   Returns 1 when ready, 0 on timeout or cancellation. */
static int w_wait_ready(void)
{
    int waited = 0, announced = 0;
    while (waited < CFG.startup_timeout) {
	if (g_cancel) return 0;
	int st = ai_server_health();
	if (st == 200) return 1;
	if (g_srv_proc &&
	    WaitForSingleObject(g_srv_proc, 0) == WAIT_OBJECT_0) {
	    char why[300];
	    if (ai_server_log_reason(why, sizeof why))
		w_status("The model server stopped while starting: %s", why);
	    else
		w_status("The model server exited unexpectedly. "
			 "Run it once from a command prompt to see why.");
	    return 0;
	}
	if (!announced) {
	    w_status("Loading the model, this takes a while the first time...");
	    announced = 1;
	} else if (waited % 10 == 0)
	    w_status("Loading the model... (%d s)", waited);
	Sleep(1000);
	waited++;
    }
    w_status("The model did not become ready within %d s. "
	     "Increase startup_timeout in etc\\Rai.conf if the machine is slow.",
	     CFG.startup_timeout);
    return 0;
}

static unsigned __stdcall ai_worker(void *arg)
{
    char *request = (char *) arg;
    int ok = 0;
    char err[1024];
    err[0] = '\0';

    if (ai_server_health() != 200) {
	w_status("Starting the local model...");
	if (!ai_server_start(err, sizeof err)) {
	    w_status("%s", err);
	    goto finish;
	}
	if (!w_wait_ready()) goto finish;
    }
    if (g_cancel) goto finish;

    SOCKET s = ai_connect(CFG.host, CFG.port, CFG.request_timeout);
    if (s == INVALID_SOCKET) {
	w_status("Could not connect to the model server on %s:%d.",
		 CFG.host, CFG.port);
	goto finish;
    }
    ai_lock(); g_active_sock = s; ai_unlock();

    httpstream hs;
    hs_init(&hs, s);
    /* Reading a picture is the slow part on a CPU, and nothing arrives
       until it is done: say so. */
    w_status(g_req_images ? "Reading the picture; on this computer that takes "
	     "a little while..." : "Thinking...");
    int status = hs_request(&hs, "POST", "/v1/chat/completions",
			    request, strlen(request));

    if (status != 200) {
	dynbuf body; db_init(&body);
	char tmp[2048];
	int n;
	while ((n = hs_body(&hs, tmp, (int) sizeof tmp)) > 0 && body.n < 4000)
	    db_addn(&body, tmp, (size_t) n);
	char *msg = body.s ? json_find_string(body.s, "message") : NULL;
	w_status("The model server refused the request (HTTP %d)%s%s",
		 status, msg ? ": " : ".", msg ? msg : "");
	free(msg);
	db_free(&body);
	goto closeup;
    }

    {
	dynbuf line, raw;
	db_init(&line); db_init(&raw);
	size_t emitted = 0;
	int in_think = 0, sawdata = 0, finished = 0;
	char tmp[4096];
	int n;

	while (!finished && !g_cancel &&
	       (n = hs_body(&hs, tmp, (int) sizeof tmp)) > 0) {
	    for (int i = 0; i < n; i++) {
		char c = tmp[i];
		if (c != '\n') { if (c != '\r') db_addc(&line, c); continue; }
		if (line.n > 6 && !strncmp(line.s, "data: ", 6)) {
		    const char *payload = line.s + 6;
		    if (!strcmp(payload, "[DONE]")) { finished = 1; }
		    else {
			char *piece = json_find_string(payload, "content");
			if (piece) {
			    if (*piece) {
				if (!sawdata && g_req_images) w_status("Answering...");
				sawdata = 1;
				db_add(&raw, piece);
				w_emit_filtered(&raw, &emitted, &in_think);
			    }
			    free(piece);
			} else {
			    char *e = json_find_string(payload, "message");
			    if (e) { w_status("Model error: %s", e); free(e); }
			}
		    }
		}
		line.n = 0;
		if (line.s) line.s[0] = '\0';
	    }
	}
	/* Flush whatever was held back in case it was the start of a tag. */
	if (!in_think && emitted < raw.n)
	    w_emit(raw.s + emitted, raw.n - emitted);
	ok = sawdata || finished;
	if (!ok && !g_cancel)
	    w_status("The model returned nothing. Check the server window "
		     "or try a shorter question.");
	db_free(&line);
	db_free(&raw);
    }

closeup:
    ai_lock();
    g_active_sock = INVALID_SOCKET;
    ai_unlock();
    closesocket(s);

finish:
    free(request);
    /* g_busy is cleared by the main thread in ai_finish_turn(), so that
       the whole turn is owned by one thread and Send cannot slip in
       between the last token and the end of the turn. */
    PostMessage(g_msgwin, WM_AI_DONE, (WPARAM) (ok ? 1 : 0), 0);
    return 0;
}


/* ------------------------------------------------------------------ */
/* first-run model download                                            */
/* ------------------------------------------------------------------ */

/* The model is too big for the installer (and for a GitHub release
   asset), so it is fetched the first time the assistant is used.
   WinHTTP rather than raw sockets here: this goes to the internet over
   TLS, and it honours the machine's proxy settings, which a school
   network may require.  The file grows as <model>.part, so an
   interrupted download continues where it stopped, and it only gets its
   real name once its SHA-256 matches the published one. */

static volatile LONG g_downloading = 0;

/* Progress over all the files of one download (the model and the picture
   reader), when their sizes are known.  Download worker only. */
static long long g_dl_done = 0, g_dl_all = 0;

static long long ai_file_size_w(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) return -1;
    return ((long long) a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

/* Free bytes on the drive a file goes to, or -1 if unknown. */
static long long ai_free_beside(const wchar_t *path)
{
    wchar_t dir[MAX_PATH];
    wcsncpy(dir, path, MAX_PATH - 1);
    dir[MAX_PATH - 1] = L'\0';
    wchar_t *sl = wcsrchr(dir, L'\\');
    if (sl) *sl = L'\0';
    ULARGE_INTEGER freeb;
    if (!GetDiskFreeSpaceExW(dir, &freeb, NULL, NULL)) return -1;
    return (long long) freeb.QuadPart;
}

/* SHA-256 of a file as 64 lower-case hex digits.  Honours g_cancel. */
static int ai_sha256_file(const wchar_t *path, char out[65])
{
    int ok = 0;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hh = NULL;
    unsigned char *buf = NULL;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
			   OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    buf = (unsigned char *) malloc(1 << 20);
    if (buf &&
	BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) >= 0 &&
	BCryptCreateHash(alg, &hh, NULL, 0, NULL, 0, 0) >= 0) {
	DWORD got = 0;
	ok = 1;
	for (;;) {
	    if (g_cancel) { ok = 0; break; }
	    if (!ReadFile(f, buf, 1 << 20, &got, NULL)) { ok = 0; break; }
	    if (got == 0) break;
	    if (BCryptHashData(hh, buf, got, 0) < 0) { ok = 0; break; }
	}
	unsigned char dig[32];
	if (ok && BCryptFinishHash(hh, dig, sizeof dig, 0) >= 0) {
	    for (int i = 0; i < 32; i++)
		snprintf(out + 2 * i, 3, "%02x", dig[i]);
	} else
	    ok = 0;
    }
    if (hh) BCryptDestroyHash(hh);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    free(buf);
    CloseHandle(f);
    return ok;
}

/* Fetch url into dest (UTF-8), resuming dest.part if it exists.  When
   sha_hex is non-empty the result must match it.  expect is the size in
   bytes, or 0 if unknown.  Returns 1 when dest is complete and checked;
   otherwise 0 with a sentence for the status line in err.  Runs on a
   worker thread: w_status only, no R API, no windows. */
static int ai_download_file(const char *url, const char *dest,
			    const char *sha_hex, long long expect,
			    char *err, size_t errlen)
{
    int ok = 0;
    wchar_t *wurl = u8_to_wcs(url), *wdest = u8_to_wcs(dest);
    wchar_t *wpart = NULL, *host = NULL;
    HINTERNET ses = NULL, con = NULL, req = NULL;
    HANDLE out = INVALID_HANDLE_VALUE;
    unsigned char *buf = NULL;
    long long have = 0, total = expect;
    DWORD status = 0;
    const double GB = 1e9;

    err[0] = '\0';
    if (!wurl || !wdest) { snprintf(err, errlen, "Out of memory."); goto done; }
    wpart = (wchar_t *) malloc((wcslen(wdest) + 6) * sizeof(wchar_t));
    if (!wpart) { snprintf(err, errlen, "Out of memory."); goto done; }
    wcscpy(wpart, wdest);
    wcscat(wpart, L".part");

    have = ai_file_size_w(wpart);
    if (have < 0) have = 0;
    if (expect > 0 && have > expect) { DeleteFileW(wpart); have = 0; }

    if (!(expect > 0 && have == expect)) {
	/* Room for what is still to come, plus a margin. */
	long long freeb = ai_free_beside(wdest);
	if (expect > 0 && freeb >= 0 && freeb < expect - have + (64LL << 20)) {
	    snprintf(err, errlen,
		     "Not enough free space for the AI model: it needs %.1f GB "
		     "more, the drive has %.1f GB free.",
		     (expect - have) / GB, freeb / GB);
	    goto done;
	}

	URL_COMPONENTS uc;
	memset(&uc, 0, sizeof uc);
	uc.dwStructSize = sizeof uc;
	uc.dwSchemeLength = (DWORD) -1;
	uc.dwHostNameLength = (DWORD) -1;
	uc.dwUrlPathLength = (DWORD) -1;
	uc.dwExtraInfoLength = (DWORD) -1;
	if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || !uc.dwHostNameLength) {
	    snprintf(err, errlen, "model_url in Rai.conf is not a valid URL.");
	    goto done;
	}
	host = (wchar_t *) malloc((uc.dwHostNameLength + 1) * sizeof(wchar_t));
	if (!host) { snprintf(err, errlen, "Out of memory."); goto done; }
	wcsncpy(host, uc.lpszHostName, uc.dwHostNameLength);
	host[uc.dwHostNameLength] = L'\0';

	ses = WinHttpOpen(L"RGui-AI/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
			  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!ses)
	    ses = WinHttpOpen(L"RGui-AI/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
			      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (ses) WinHttpSetTimeouts(ses, 30000, 30000, 30000, 60000);
	if (ses) con = WinHttpConnect(ses, host, uc.nPort, 0);
	/* lpszUrlPath runs on to the end of the URL, query included. */
	if (con)
	    req = WinHttpOpenRequest(con, L"GET", uc.lpszUrlPath, NULL,
				     WINHTTP_NO_REFERER,
				     WINHTTP_DEFAULT_ACCEPT_TYPES,
				     uc.nScheme == INTERNET_SCHEME_HTTPS ?
				     WINHTTP_FLAG_SECURE : 0);
	if (!req) {
	    snprintf(err, errlen, "Could not prepare the download (Windows error %lu).",
		     (unsigned long) GetLastError());
	    goto done;
	}
	if (have > 0) {
	    char range[64];
	    snprintf(range, sizeof range, "Range: bytes=%lld-", have);
	    wchar_t *wr = u8_to_wcs(range);
	    if (wr) {
		WinHttpAddRequestHeaders(req, wr, (DWORD) -1, WINHTTP_ADDREQ_FLAG_ADD);
		free(wr);
	    }
	}
	if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
				WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
	    !WinHttpReceiveResponse(req, NULL)) {
	    snprintf(err, errlen,
		     "Could not reach the download server (Windows error %lu). "
		     "Check the internet connection and open the assistant again.",
		     (unsigned long) GetLastError());
	    goto done;
	}
	DWORD sl2 = sizeof status;
	WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sl2,
			    WINHTTP_NO_HEADER_INDEX);
	if (status == 200)
	    have = 0;                    /* no resume on offer: start over */
	else if (status == 416) {
	    DeleteFileW(wpart);          /* our partial file makes no sense */
	    snprintf(err, errlen, "The download could not be resumed and was "
		     "reset. Open the assistant again to start it afresh.");
	    goto done;
	} else if (status != 206) {
	    snprintf(err, errlen, "The download server answered HTTP %lu.",
		     (unsigned long) status);
	    goto done;
	}
	wchar_t cl[32];
	DWORD cls = sizeof cl;
	if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
				WINHTTP_HEADER_NAME_BY_INDEX, cl, &cls,
				WINHTTP_NO_HEADER_INDEX)) {
	    long long n = _wcstoi64(cl, NULL, 10);
	    if (n > 0) total = have + n;
	}

	out = CreateFileW(wpart, GENERIC_WRITE, FILE_SHARE_READ, NULL,
			  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (out == INVALID_HANDLE_VALUE) {
	    snprintf(err, errlen, "Cannot write the AI model file (Windows error "
		     "%lu). Is the folder read-only?", (unsigned long) GetLastError());
	    goto done;
	}
	LARGE_INTEGER pos;
	pos.QuadPart = have;
	SetFilePointerEx(out, pos, NULL, FILE_BEGIN);
	SetEndOfFile(out);

	buf = (unsigned char *) malloc(256 * 1024);
	if (!buf) { snprintf(err, errlen, "Out of memory."); goto done; }
	DWORD last = GetTickCount() - 2000;
	for (;;) {
	    if (g_cancel) {
		snprintf(err, errlen, "Download paused at %.2f of %.2f GB. Open "
			 "the assistant again to continue.", have / GB, total / GB);
		goto done;
	    }
	    DWORD got = 0;
	    if (!WinHttpReadData(req, buf, 256 * 1024, &got)) {
		snprintf(err, errlen, "The download was interrupted (Windows error "
			 "%lu). Open the assistant again to continue it.",
			 (unsigned long) GetLastError());
		goto done;
	    }
	    if (got == 0) break;
	    DWORD wr = 0;
	    if (!WriteFile(out, buf, got, &wr, NULL) || wr != got) {
		snprintf(err, errlen, "Writing the AI model failed (Windows error "
			 "%lu). Is the drive full?", (unsigned long) GetLastError());
		goto done;
	    }
	    have += got;
	    if (GetTickCount() - last >= 1000) {
		last = GetTickCount();
		long long sh = g_dl_all > 0 ? g_dl_done + have : have;
		long long st = g_dl_all > 0 ? g_dl_all : total;
		if (st > 0)
		    w_status("Downloading the AI model: %.2f of %.2f GB (%d%%). "
			     "R stays usable; Stop pauses.", sh / GB, st / GB,
			     (int) (100.0 * (double) sh / (double) st));
		else
		    w_status("Downloading the AI model: %.2f GB. Stop pauses.",
			     sh / GB);
	    }
	}
	CloseHandle(out);
	out = INVALID_HANDLE_VALUE;
	if (expect > 0 && have != expect) {
	    snprintf(err, errlen, "The download ended early (%.2f of %.2f GB). "
		     "Open the assistant again to continue it.", have / GB, expect / GB);
	    goto done;
	}
    }

    if (sha_hex && *sha_hex) {
	w_status("Checking the downloaded model...");
	char sum[65];
	if (!ai_sha256_file(wpart, sum)) {
	    snprintf(err, errlen, g_cancel ? "The check was cancelled."
		     : "Could not read the downloaded model to check it.");
	    goto done;
	}
	if (strcasecmp(sum, sha_hex) != 0) {
	    DeleteFileW(wpart);
	    snprintf(err, errlen, "The download was damaged (checksum mismatch) "
		     "and has been deleted. Open the assistant again to retry.");
	    goto done;
	}
    }
    if (!MoveFileExW(wpart, wdest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
	snprintf(err, errlen, "Could not put the downloaded model in place "
		 "(Windows error %lu).", (unsigned long) GetLastError());
	goto done;
    }
    ok = 1;

done:
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    free(buf);
    free(host);
    free(wpart);
    free(wurl);
    free(wdest);
    return ok;
}

static volatile LONG g_joining = 0;     /* the download worker is joining pieces */

/* One of the files that come out of the pieces. */
typedef struct {
    const char *path, *sha;
    long long bytes;
    int write;                  /* it is missing: written, else passed over */
    wchar_t *wjoin;             /* <path>.join while it grows */
    HANDLE out;
    BCRYPT_HASH_HANDLE hh;
} ai_joined;

/* Join the pieces (ai_has_pieces) into whichever of the model and, with
   want_vision, the picture reader is missing.  Each grows as
   <file>.join and gets its real name only once its SHA-256 matches the
   one in Rai.conf; then the pieces are deleted.  After a failure or
   Stop the pieces stay as they were, and the next attempt starts over.
   Returns 1, or 0 with a sentence in err.  Worker thread only, like
   ai_download_file(). */
static int ai_join_pieces(int want_vision, char *err, size_t errlen)
{
    ai_joined f[2] = {
	{ CFG.model, CFG.model_sha256, CFG.model_bytes,
	  !ai_file_exists(CFG.model), NULL, INVALID_HANDLE_VALUE, NULL },
	{ CFG.vision_model, CFG.vision_sha256, CFG.vision_bytes,
	  want_vision && !ai_file_exists(CFG.vision_model), NULL, INVALID_HANDLE_VALUE, NULL }
    };
    int ok = 0, n = 0, nf = 1, cur = 0;
    long long total = 0, have = 0, need = 0, left = 0;
    char piece[MAX_PATH + 32];
    HANDLE in = INVALID_HANDLE_VALUE;
    BCRYPT_ALG_HANDLE alg = NULL;
    unsigned char *buf = (unsigned char *) malloc(1 << 20);
    const double GB = 1e9;

    err[0] = '\0';
    InterlockedExchange(&g_joining, 1);
    if (!buf) { snprintf(err, errlen, "Out of memory."); goto done; }
    for (; n < AI_MAX_PIECES; n++) {
	if (!ai_piece_name(n + 1, piece, sizeof piece)) break;
	wchar_t *w = u8_to_wcs(piece);
	long long sz = w ? ai_file_size_w(w) : -1;
	free(w);
	if (sz < 0) break;
	total += sz;
    }
    /* The sizes say where the model ends and the picture reader begins,
       and a missing or half-copied piece shows here, before anything is
       read. */
    if (CFG.model_bytes <= 0) {
	snprintf(err, errlen, "Joining the pieces needs model_bytes in etc\\Rai.conf.");
	goto done;
    }
    if (CFG.vision_bytes > 0 && total == CFG.model_bytes + CFG.vision_bytes)
	nf = 2;
    else if (total != CFG.model_bytes) {
	snprintf(err, errlen, "The %d pieces add up to %.2f GB, not %.2f GB: "
		 "one is missing or incomplete. Copy them again.", n, total / GB,
		 (CFG.model_bytes + (CFG.vision_bytes > 0 ? CFG.vision_bytes : 0)) / GB);
	goto done;
    }
    if (nf == 1) f[1].write = 0;
    for (int i = 0; i < nf; i++) if (f[i].write) need += f[i].bytes;
    wchar_t *wmodel = u8_to_wcs(CFG.model);
    long long freeb = wmodel ? ai_free_beside(wmodel) : -1;
    free(wmodel);
    if (freeb >= 0 && freeb < need + (64LL << 20)) {
	snprintf(err, errlen, "Not enough free space to join the AI model from its "
		 "pieces: it needs %.1f GB, the drive has %.1f GB free.",
		 need / GB, freeb / GB);
	goto done;
    }

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0) {
	snprintf(err, errlen, "Could not check the AI model (no SHA-256).");
	goto done;
    }
    for (int i = 0; i < nf; i++) {
	if (!f[i].write) continue;
	wchar_t *w = u8_to_wcs(f[i].path);
	f[i].wjoin = w ? (wchar_t *) malloc((wcslen(w) + 6) * sizeof(wchar_t)) : NULL;
	if (f[i].wjoin) { wcscpy(f[i].wjoin, w); wcscat(f[i].wjoin, L".join"); }
	free(w);
	if (!f[i].wjoin) { snprintf(err, errlen, "Out of memory."); goto done; }
	f[i].out = CreateFileW(f[i].wjoin, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	if (f[i].out == INVALID_HANDLE_VALUE) {
	    snprintf(err, errlen, "Cannot write the AI model file (Windows error "
		     "%lu). Is the folder read-only?", (unsigned long) GetLastError());
	    goto done;
	}
	/* Checked on the way through: a pendrive is read once, not twice. */
	if (f[i].sha[0] && BCryptCreateHash(alg, &f[i].hh, NULL, 0, NULL, 0, 0) < 0) {
	    f[i].hh = NULL;
	    snprintf(err, errlen, "Could not check the AI model (no SHA-256).");
	    goto done;
	}
    }

    DWORD last = GetTickCount() - 2000;
    left = f[0].bytes;
    for (int p = 1; p <= n; p++) {
	ai_piece_name(p, piece, sizeof piece);
	wchar_t *w = u8_to_wcs(piece);
	if (w) in = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
				FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	free(w);
	if (in == INVALID_HANDLE_VALUE) {
	    snprintf(err, errlen, "Cannot read %s_%d.jpg (Windows error %lu).",
		     AI_PIECES, p, (unsigned long) GetLastError());
	    goto done;
	}
	for (;;) {
	    DWORD got = 0;
	    if (g_cancel) {
		snprintf(err, errlen, "Joining the AI model was stopped. Open the "
			 "assistant again to start it over.");
		goto done;
	    }
	    if (!ReadFile(in, buf, 1 << 20, &got, NULL)) {
		snprintf(err, errlen, "Cannot read %s_%d.jpg (Windows error %lu).",
			 AI_PIECES, p, (unsigned long) GetLastError());
		goto done;
	    }
	    if (got == 0) break;
	    /* One read may end the model and begin the picture reader. */
	    for (DWORD at = 0; at < got; ) {
		if (left == 0) {
		    if (cur + 1 >= nf) {
			snprintf(err, errlen, "The pieces changed while they were "
				 "joined. Open the assistant again.");
			goto done;
		    }
		    left = f[++cur].bytes;
		}
		DWORD k = (DWORD) (got - at < left ? got - at : left), wr = 0;
		if (f[cur].hh && BCryptHashData(f[cur].hh, buf + at, k, 0) < 0) {
		    snprintf(err, errlen, "Could not check the AI model.");
		    goto done;
		}
		if (f[cur].write &&
		    (!WriteFile(f[cur].out, buf + at, k, &wr, NULL) || wr != k)) {
		    snprintf(err, errlen, "Writing the AI model failed (Windows error "
			     "%lu). Is the drive full?", (unsigned long) GetLastError());
		    goto done;
		}
		at += k;
		left -= k;
	    }
	    have += got;
	    if (GetTickCount() - last >= 1000) {
		last = GetTickCount();
		w_status("Joining the AI model from its pieces: %.2f of %.2f GB (%d%%). "
			 "R stays usable; Stop cancels.", have / GB, total / GB,
			 (int) (100.0 * (double) have / (double) total));
	    }
	}
	CloseHandle(in);
	in = INVALID_HANDLE_VALUE;
    }

    /* Every file is checked before any gets its real name. */
    for (int i = 0; i < nf; i++) {
	if (!f[i].write) continue;
	CloseHandle(f[i].out);
	f[i].out = INVALID_HANDLE_VALUE;
	if (!f[i].hh) continue;
	unsigned char dig[32];
	char sum[65];
	if (BCryptFinishHash(f[i].hh, dig, sizeof dig, 0) < 0) {
	    snprintf(err, errlen, "Could not check the AI model.");
	    goto done;
	}
	for (int k = 0; k < 32; k++) snprintf(sum + 2 * k, 3, "%02x", dig[k]);
	if (strcasecmp(sum, f[i].sha) != 0) {
	    snprintf(err, errlen, "The pieces do not make up the AI model "
		     "(checksum mismatch). Copy them again.");
	    goto done;
	}
    }
    for (int i = 0; i < nf; i++) {
	if (!f[i].write) continue;
	wchar_t *w = u8_to_wcs(f[i].path);
	BOOL moved = w && MoveFileExW(f[i].wjoin, w,
				      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
	free(w);
	if (!moved) {
	    snprintf(err, errlen, "Could not put the joined model in place "
		     "(Windows error %lu).", (unsigned long) GetLastError());
	    goto done;
	}
    }
    for (int p = 1; p <= n; p++) {
	if (!ai_piece_name(p, piece, sizeof piece)) continue;
	wchar_t *w = u8_to_wcs(piece);
	if (w) DeleteFileW(w);
	free(w);
    }
    ok = 1;

done:
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    for (int i = 0; i < 2; i++) {
	if (f[i].out != INVALID_HANDLE_VALUE) CloseHandle(f[i].out);
	if (!ok && f[i].wjoin) DeleteFileW(f[i].wjoin);
	if (f[i].hh) BCryptDestroyHash(f[i].hh);
	free(f[i].wjoin);
    }
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    free(buf);
    InterlockedExchange(&g_joining, 0);
    return ok;
}

/* The model, then the picture reader: whichever of them is missing,
   joined from the pieces when they are there, else downloaded. */
static unsigned __stdcall ai_download_worker(void *unused)
{
    char err[512];
    int ok = 1;
    int pieces = ai_has_pieces();       /* asked now: they are gone once joined */
    int need_model  = CFG.model[0] && !ai_file_exists(CFG.model) &&
		      (CFG.model_url[0] || pieces);
    int need_vision = ai_vision_missing();
    g_dl_done = g_dl_all = 0;
    if (pieces)
	ok = ai_join_pieces(need_vision, err, sizeof err);
    else {
	if ((!need_model || CFG.model_bytes > 0) && (!need_vision || CFG.vision_bytes > 0))
	    g_dl_all = (need_model ? CFG.model_bytes : 0) + (need_vision ? CFG.vision_bytes : 0);
	if (need_model) {
	    ok = ai_download_file(CFG.model_url, CFG.model, CFG.model_sha256,
				  CFG.model_bytes, err, sizeof err);
	    g_dl_done += CFG.model_bytes;
	}
	if (ok && need_vision)
	    ok = ai_download_file(CFG.vision_url, CFG.vision_model, CFG.vision_sha256,
				  CFG.vision_bytes, err, sizeof err);
    }
    g_dl_done = g_dl_all = 0;
    if (ok && pieces)
	w_status("The AI model is joined from its pieces.");
    else if (ok)
	w_status(need_model ? "The AI model is downloaded."
		 : "The picture reader is downloaded.");
    else
	w_status("%s", err);
    PostMessage(g_msgwin, WM_AI_DLDONE, (WPARAM) ok, 0);
    return 0;
}

/* ================================================================== */
/* user interface -- main (R) thread only                              */
/* ================================================================== */

static window  g_panel   = NULL;
static control g_input = NULL, g_status = NULL;
static control g_bsend   = NULL, g_bstop = NULL, g_bcopy = NULL;
static control g_beditor = NULL, g_bclear = NULL;
static HWND    g_hhist   = NULL, g_hinput = NULL;
static dynbuf  g_reply;                  /* assistant text of this turn */
static int     g_reply_open = 0;

static const char AI_WELCOME[] =
    "Local R assistant.\r\n"
    "Type a question below and press Send (or Ctrl+Enter). The Attach "
    "menu adds your last error, your script or recent console output, "
    "and pictures: your current plot, a picture file, or a screenshot "
    "pasted with Ctrl+V.\r\n"
    "Copy code puts the code from the last answer on the clipboard; "
    "To editor puts it into your open script, or a new one. Nothing is "
    "run for you.\r\n"
    "Nothing leaves this computer.\r\n"
    "\r\n";

/* --- RichEdit helpers: UTF-8 in and out, every character ------------ */

/* Both chat boxes are RichEdit controls, and text goes in and out as
   UTF-16 through RichEdit's own EM_SETTEXTEX / EM_GETTEXTEX (code page
   1200).  The generic edit messages would pass through GraphApp's ANSI
   subclass and a code-page conversion on the way; with the plain EDIT
   boxes this used, a question lost everything after its first few
   non-Latin characters. */

#define AI_CP_UTF16 1200

/* Number of character positions, in the units EM_EXSETSEL uses. */
static LONG re_length(HWND h)
{
    GETTEXTLENGTHEX g;
    g.flags = GTL_NUMCHARS | GTL_PRECISE;
    g.codepage = AI_CP_UTF16;
    LRESULT n = SendMessage(h, EM_GETTEXTLENGTHEX, (WPARAM) &g, 0);
    return n < 0 ? 0 : (LONG) n;
}

static void re_select(HWND h, LONG from, LONG to)
{
    CHARRANGE cr;
    cr.cpMin = from;
    cr.cpMax = to;
    SendMessage(h, EM_EXSETSEL, 0, (LPARAM) &cr);
}

/* Replace the selection with UTF-8 text; \n becomes a paragraph break. */
static void re_replace_sel(HWND h, const char *u8)
{
    dynbuf t;
    db_init(&t);
    for (const char *q = u8; *q; q++) {
	if (*q == '\r') continue;
	db_addc(&t, *q == '\n' ? '\r' : *q);
    }
    wchar_t *w = u8_to_wcs(t.s ? t.s : "");
    db_free(&t);
    if (!w) return;
    if (!wcsncmp(w, L"{\\rtf", 5) || !wcsncmp(w, L"{urtf", 5)) {
	/* EM_SETTEXTEX would read this as RTF; the plain route keeps it text. */
	SendMessageW(h, EM_REPLACESEL, FALSE, (LPARAM) w);
    } else {
	SETTEXTEX st;
	st.flags = ST_SELECTION;
	st.codepage = AI_CP_UTF16;
	SendMessage(h, EM_SETTEXTEX, (WPARAM) &st, (LPARAM) w);
    }
    free(w);
}

/* The whole text as UTF-8 with \n line ends (malloc'd), or NULL. */
static char *re_get_u8(HWND h)
{
    if (!h) return NULL;
    GETTEXTLENGTHEX gl;
    gl.flags = GTL_NUMCHARS | GTL_PRECISE | GTL_USECRLF;
    gl.codepage = AI_CP_UTF16;
    LRESULT n = SendMessage(h, EM_GETTEXTLENGTHEX, (WPARAM) &gl, 0);
    if (n < 0) n = 0;
    wchar_t *w = (wchar_t *) calloc((size_t) n + 2, sizeof(wchar_t));
    if (!w) return NULL;
    GETTEXTEX gt;
    memset(&gt, 0, sizeof gt);
    gt.cb = (DWORD) (((size_t) n + 1) * sizeof(wchar_t));
    gt.flags = GT_DEFAULT;
    gt.codepage = AI_CP_UTF16;
    SendMessage(h, EM_GETTEXTEX, (WPARAM) &gt, (LPARAM) w);
    char *u8 = wcs_to_u8(w);
    free(w);
    if (!u8) return NULL;
    char *d = u8;
    for (char *q = u8; *q; q++) {
	if (*q == '\r') { *d++ = '\n'; if (q[1] == '\n') q++; }
	else *d++ = *q;
    }
    *d = '\0';
    return u8;
}

static char *edit_get_u8(HWND h) { return re_get_u8(h); }

static void in_refont(HWND h, LONG from, LONG to);

/* Append UTF-8 text at the end of an editable box (the question box). */
static void edit_append_u8(HWND h, const char *u8)
{
    if (!h || !u8 || !*u8) return;
    LONG n = re_length(h);
    re_select(h, n, n);
    re_replace_sel(h, u8);
    in_refont(h, n, re_length(h));
    n = re_length(h);
    re_select(h, n, n);
    SendMessage(h, EM_SCROLLCARET, 0, 0);
}

static void edit_clear(HWND h)
{
    if (!h) return;
    LRESULT ro = GetWindowLong(h, GWL_STYLE) & ES_READONLY;
    if (ro) SendMessage(h, EM_SETREADONLY, FALSE, 0);
    SETTEXTEX st;
    st.flags = ST_DEFAULT;
    st.codepage = AI_CP_UTF16;
    SendMessage(h, EM_SETTEXTEX, (WPARAM) &st, (LPARAM) L"");
    if (ro) SendMessage(h, EM_SETREADONLY, TRUE, 0);
}

/* --- the transcript: Markdown, rendered as it streams --------------- */

/* The model answers in Markdown.  The transcript shows it formatted --
   prose in a proportional font that wraps, code blocks in Consolas on a
   grey background without their ``` fences, **bold**, `inline code`,
   bullets and headings -- while g_reply keeps the raw text for Copy code
   and To editor.  A line is shown as it arrives and re-rendered with its
   formatting once it is complete. */

typedef enum { TF_TEXT, TF_BOLD, TF_ITALIC, TF_CODE, TF_INLINE,
	       TF_YOU, TF_BOT, TF_NOTE } tfmt;

extern int pointsize;                /* console font size, console.c */

static int tr_points(void)
{
    if (CFG.font_points > 0) return CFG.font_points;
    return (pointsize >= 6 && pointsize <= 36) ? pointsize : 10;
}

static void tr_format(HWND h, LONG from, LONG to, tfmt f)
{
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof cf);
    cf.cbSize = sizeof cf;
    cf.dwMask = CFM_FACE | CFM_SIZE | CFM_BOLD | CFM_ITALIC | CFM_COLOR |
		CFM_BACKCOLOR | CFM_CHARSET;
    cf.bCharSet = DEFAULT_CHARSET;
    cf.yHeight = tr_points() * 20;
    const wchar_t *face = L"Segoe UI";
    COLORREF color = RGB(0x1f, 0x1f, 0x1f);
    int bold = 0, italic = 0, shaded = 0;
    switch (f) {
    case TF_TEXT: break;
    case TF_BOLD: bold = 1; break;
    case TF_ITALIC: italic = 1; break;
    case TF_CODE: face = L"Consolas"; shaded = 1; color = RGB(0x1f, 0x1f, 0x1f); break;
    case TF_INLINE: face = L"Consolas"; shaded = 1; color = RGB(0x8b, 0x1a, 0x1a); break;
    case TF_YOU: bold = 1; color = RGB(0xb0, 0x1c, 0x1c); break;  /* the console's user red */
    case TF_BOT: bold = 1; color = RGB(0x00, 0x00, 0x80); break;  /* the console's navy */
    case TF_NOTE: italic = 1; color = RGB(0x6e, 0x6e, 0x6e); break;
    }
    wcsncpy(cf.szFaceName, face, LF_FACESIZE - 1);
    cf.dwEffects = (bold ? CFE_BOLD : 0) | (italic ? CFE_ITALIC : 0) |
		   (shaded ? 0 : CFE_AUTOBACKCOLOR);
    cf.crTextColor = color;
    cf.crBackColor = RGB(0xef, 0xef, 0xef);
    re_select(h, from, to);
    SendMessage(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM) &cf);
}

/* Left indent, in twips, for the paragraphs in [from, to). */
static void tr_indent(HWND h, LONG from, LONG to, int twips)
{
    PARAFORMAT2 pf;
    memset(&pf, 0, sizeof pf);
    pf.cbSize = sizeof pf;
    pf.dwMask = PFM_STARTINDENT | PFM_OFFSET;
    pf.dxStartIndent = twips;
    pf.dxOffset = 0;
    re_select(h, from, to);
    SendMessage(h, EM_SETPARAFORMAT, 0, (LPARAM) &pf);
}

/* RichEdit, set up for reading: wrap at the window edge, no horizontal
   scroll bar, no length limit, a little margin.  The transcript is
   switched to rich text (allowed only while empty) so that it can carry
   formatting.  So is the question box, only so that an emoji in it can
   have a font that has emoji (see in_before_char); pastes into it stay
   plain text.
   RichEdit's own font binding is off in both: it re-fonts whatever
   follows Chinese or Japanese text (spaces, dashes, emoji) in SimSun and
   undoes the fonts set here.  Text in Segoe UI still shows every script,
   through the fonts Windows links to it (the CJK fonts, Segoe UI Symbol);
   re_fallback_fonts covers the rest. */
static void re_setup(HWND h)
{
    SendMessage(h, EM_SETTEXTMODE, TM_RICHTEXT | TM_MULTILEVELUNDO, 0);
    LRESULT o = SendMessage(h, EM_GETLANGOPTIONS, 0, 0);
    SendMessage(h, EM_SETLANGOPTIONS, 0, o & ~(LRESULT) IMF_AUTOFONT);
    SendMessage(h, EM_SETTARGETDEVICE, 0, 0);
    SendMessage(h, EM_SHOWSCROLLBAR, SB_HORZ, FALSE);
    SendMessage(h, EM_EXLIMITTEXT, 0, 0x7FFFFFFE);
    SendMessage(h, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELONG(6, 6));
    SendMessage(h, EM_SETBKGNDCOLOR, 0, RGB(0xff, 0xff, 0xff));
}

/* Whether Consolas has a glyph for c; the answers are kept. */
static int mono_has(wchar_t c)
{
    static unsigned char known[65536];     /* 0 not asked, 1 yes, 2 no */
    static HDC dc = NULL;
    static HFONT font = NULL;
    if (c < 0x200) return 1;               /* Latin: Consolas has it all */
    if (known[c]) return known[c] == 1;
    if (!dc) dc = CreateCompatibleDC(NULL);
    if (dc && !font) {
	font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
			   0, 0, 0, FIXED_PITCH, L"Consolas");
	if (font) SelectObject(dc, font);
    }
    WORD g = 0;
    if (!dc || !font ||
	GetGlyphIndicesW(dc, &c, 1, &g, GGI_MARK_NONEXISTING_GLYPHS) == GDI_ERROR)
	return 1;                          /* cannot tell: leave it alone */
    known[c] = (g == 0xFFFF) ? 2 : 1;
    return known[c] == 1;
}

static void re_face(HWND h, LONG from, LONG to, const wchar_t *face)
{
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof cf);
    cf.cbSize = sizeof cf;
    cf.dwMask = CFM_FACE | CFM_CHARSET;
    cf.bCharSet = DEFAULT_CHARSET;
    wcsncpy(cf.szFaceName, face, LF_FACESIZE - 1);
    re_select(h, from, to);
    SendMessage(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM) &cf);
}

/* Characters their run's font cannot draw get one that can: emoji
   (outside the 16-bit range) Segoe UI Emoji, and in Consolas runs
   anything Consolas lacks -- Chinese in a code comment, a check mark --
   Segoe UI, with the fonts Windows links to it.  Neighbours needing the
   same font are formatted together.  Positions are UTF-16 units, as
   re_replace_sel inserted the text (\r dropped, \n one paragraph mark). */
static void re_fallback_fonts(HWND h, LONG at, const char *u8, int mono)
{
    int any = 0;
    for (const unsigned char *q = (const unsigned char *) u8; *q; q++)
	if (*q >= (mono ? 0xC8 : 0xF0)) { any = 1; break; }
    if (!any) return;
    wchar_t *w = u8_to_wcs(u8);
    if (!w) return;
    enum { F_OWN, F_EMOJI, F_SEGOE };
    LONG pos = at, run = at;
    int runf = F_OWN;
    for (size_t i = 0;; i++) {
	wchar_t c = w[i];
	if (c == L'\r') continue;
	int len = 1, f = F_OWN;
	if (!c)
	    f = F_OWN;
	else if (c >= 0xD800 && c <= 0xDBFF && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
	    unsigned cp = 0x10000u + (((unsigned) c - 0xD800u) << 10) +
		((unsigned) w[i + 1] - 0xDC00u);
	    f = (cp >= 0x1F000 && cp <= 0x1FAFF) ? F_EMOJI : F_SEGOE;
	    len = 2;
	} else if ((c == 0x200D || c == 0xFE0F || c == 0x20E3) && runf == F_EMOJI)
	    f = F_EMOJI;                   /* joiners and selectors stay with it */
	else if (mono && !mono_has(c))
	    f = F_SEGOE;
	if (f != runf) {
	    if (runf != F_OWN)
		re_face(h, run, pos, runf == F_EMOJI ? L"Segoe UI Emoji" : L"Segoe UI");
	    runf = f;
	    run = pos;
	}
	if (!c) break;
	pos += len;
	i += (size_t) (len - 1);
    }
    free(w);
}

/* --- the question box: plain to the user, fonts per character -------- */

/* Its text is Segoe UI, emoji Segoe UI Emoji.  Typed characters get the
   right font before they go in, so that no formatting step lands on the
   undo list; pasted and set text is re-fonted after. */

/* The font the next typed character goes in, with nothing selected (with
   a selection this would re-font the selected text instead). */
static void in_insertion_face(HWND h, const wchar_t *face)
{
    CHARRANGE cr;
    SendMessage(h, EM_EXGETSEL, 0, (LPARAM) &cr);
    if (cr.cpMin != cr.cpMax) return;
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof cf);
    cf.cbSize = sizeof cf;
    SendMessage(h, EM_GETCHARFORMAT, SCF_SELECTION, (LPARAM) &cf);
    if ((cf.dwMask & CFM_FACE) && !wcscmp(cf.szFaceName, face)) return;
    memset(&cf, 0, sizeof cf);
    cf.cbSize = sizeof cf;
    cf.dwMask = CFM_FACE | CFM_CHARSET;
    cf.bCharSet = DEFAULT_CHARSET;
    wcsncpy(cf.szFaceName, face, LF_FACESIZE - 1);
    SendMessage(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM) &cf);
}

/* Before a typed character goes in: with nothing selected, set the font
   it will be inserted in.  The second half of an emoji, and the joiners
   and selectors that follow one, keep the emoji's. */
static void in_before_char(HWND h, wchar_t c)
{
    if ((c >= 0xDC00 && c <= 0xDFFF) || c == 0x200D || c == 0xFE0F || c == 0x20E3)
	return;
    if (c < 0x20 && c != '\t' && c != '\r') return;   /* Backspace, Ctrl+... */
    in_insertion_face(h,(c >= 0xD800 && c <= 0xDBFF) ? L"Segoe UI Emoji" : L"Segoe UI");
}

/* Segoe UI for [from, to), then emoji their font. */
static void in_refont(HWND h, LONG from, LONG to)
{
    if (!h || to <= from) return;
    wchar_t *w = (wchar_t *) calloc((size_t) (to - from) + 1, sizeof(wchar_t));
    if (!w) return;
    TEXTRANGEW tr;
    tr.chrg.cpMin = from;
    tr.chrg.cpMax = to;
    tr.lpstrText = w;
    SendMessage(h, EM_GETTEXTRANGE, 0, (LPARAM) &tr);
    for (wchar_t *q = w; *q; q++)         /* a paragraph mark is one position */
	if (*q == L'\r') *q = L'\n';
    char *u8 = wcs_to_u8(w);
    free(w);
    re_face(h, from, to, L"Segoe UI");
    if (u8) re_fallback_fonts(h, from, u8, 0);
    free(u8);
}

/* Segoe UI, as the question then shows in the transcript; Windows links
   it to fonts for the other scripts and for symbols.  No CFM_CHARSET in
   this default: with one, RichEdit ignores later font changes to the
   text, and emoji would keep a font that has none. */
static void in_setup(HWND h)
{
    re_setup(h);
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof cf);
    cf.cbSize = sizeof cf;
    cf.dwMask = CFM_FACE | CFM_SIZE | CFM_COLOR;
    cf.yHeight = tr_points() * 20;
    cf.crTextColor = RGB(0x1f, 0x1f, 0x1f);
    wcsncpy(cf.szFaceName, L"Segoe UI", LF_FACESIZE - 1);
    SendMessage(h, EM_SETCHARFORMAT, SCF_ALL | SCF_DEFAULT, (LPARAM) &cf);
}

/* Re-font all of it, keeping the selection and without flicker. */
static void in_refont_all(HWND h)
{
    CHARRANGE cr;
    SendMessage(h, EM_EXGETSEL, 0, (LPARAM) &cr);
    SendMessage(h, WM_SETREDRAW, FALSE, 0);
    in_refont(h, 0, re_length(h));
    SendMessage(h, EM_EXSETSEL, 0, (LPARAM) &cr);
    in_insertion_face(h, L"Segoe UI");
    SendMessage(h, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(h, NULL, TRUE);
}

/* Paste as plain text: a question box has no use for the fonts and
   colours of a web page or a Word document. */
static void ai_paste_picture(void);

static void in_paste(HWND h)
{
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
	/* A screenshot or a copied picture file: attach it. */
	if (aiimg_clipboard_has_picture()) ai_paste_picture();
	return;
    }
    CHARRANGE a, b;
    SendMessage(h, EM_EXGETSEL, 0, (LPARAM) &a);
    SendMessage(h, EM_PASTESPECIAL, CF_UNICODETEXT, 0);
    SendMessage(h, EM_EXGETSEL, 0, (LPARAM) &b);
    SendMessage(h, WM_SETREDRAW, FALSE, 0);
    in_refont(h, a.cpMin, b.cpMax);
    re_select(h, b.cpMax, b.cpMax);
    in_insertion_face(h, L"Segoe UI");
    SendMessage(h, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(h, NULL, TRUE);
    SendMessage(h, EM_SCROLLCARET, 0, 0);
}

/* Append text at the end of the transcript in the given format. */
static void tr_add(HWND h, const char *u8, tfmt f)
{
    if (!u8 || !*u8) return;
    LONG a = re_length(h);
    re_select(h, a, a);
    re_replace_sel(h, u8);
    tr_format(h, a, re_length(h), f);
    re_fallback_fonts(h, a, u8, f == TF_CODE || f == TF_INLINE);
}

/* Updates are batched: redraw off, the transcript writable, and the
   user's selection (they may be copying something) and view put back
   after.  The view follows new text only while it is at the bottom, so
   someone who scrolled up to read the start of an answer stays there;
   scrolling back down to the end makes it follow again. */
static CHARRANGE tr_saved;
static int tr_keep_sel = 0;
static POINT tr_scroll;
static int tr_follow = 0;
static int tr_force_follow = 0;       /* the next batch scrolls to the end */

/* Whether the transcript shows its last line. */
static int tr_at_bottom(HWND h)
{
    SCROLLINFO si;
    memset(&si, 0, sizeof si);
    si.cbSize = sizeof si;
    si.fMask = SIF_ALL;
    if (!GetScrollInfo(h, SB_VERT, &si) || si.nMax <= 0 || (int) si.nPage <= 0 ||
	si.nMax - si.nMin + 1 <= (int) si.nPage)
	return 1;                     /* no scroll bar: everything is visible */
    return si.nPos + (int) si.nPage >= si.nMax - 8;
}

static void tr_begin(HWND h)
{
    SendMessage(h, EM_EXGETSEL, 0, (LPARAM) &tr_saved);
    tr_keep_sel = tr_saved.cpMin != tr_saved.cpMax;
    tr_follow = tr_force_follow || tr_at_bottom(h);
    tr_force_follow = 0;
    SendMessage(h, EM_GETSCROLLPOS, 0, (LPARAM) &tr_scroll);
    SendMessage(h, WM_SETREDRAW, FALSE, 0);
    SendMessage(h, EM_SETREADONLY, FALSE, 0);
}

static void tr_end(HWND h)
{
    SendMessage(h, EM_SETREADONLY, TRUE, 0);
    if (tr_keep_sel)
	SendMessage(h, EM_EXSETSEL, 0, (LPARAM) &tr_saved);
    else {
	LONG n = re_length(h);
	re_select(h, n, n);
    }
    if (tr_follow) {
	SendMessage(h, EM_SCROLLCARET, 0, 0);
	SendMessage(h, WM_VSCROLL, SB_BOTTOM, 0);
    } else
	SendMessage(h, EM_SETSCROLLPOS, 0, (LPARAM) &tr_scroll);
    SendMessage(h, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(h, NULL, TRUE);
}

/* Inline Markdown: **bold**, *italic*, `code`. */
static void md_inline(HWND h, const char *q)
{
    dynbuf run;
    db_init(&run);
    int bold = 0, italic = 0;
#define MD_FLUSH() do { if (run.n) { tr_add(h, run.s, bold ? TF_BOLD : \
		       italic ? TF_ITALIC : TF_TEXT); run.n = 0; run.s[0] = '\0'; } } while (0)
    while (*q) {
	if (*q == '`') {
	    size_t len = strcspn(q + 1, "`");
	    if (len && q[1 + len] == '`') {
		MD_FLUSH();
		dynbuf code;
		db_init(&code);
		db_addn(&code, q + 1, len);
		tr_add(h, code.s, TF_INLINE);
		db_free(&code);
		q += len + 2;
		continue;
	    }
	}
	if (q[0] == '*' && q[1] == '*' && (bold || strstr(q + 2, "**"))) {
	    MD_FLUSH();
	    bold = !bold;
	    q += 2;
	    continue;
	}
	/* *italic*: only around words, so "2 * 3" stays arithmetic. */
	if (q[0] == '*' && q[1] != '*') {
	    const char *e = (q[1] && q[1] != ' ') ? strchr(q + 1, '*') : NULL;
	    if (italic || (e && e[-1] != ' ')) {
		MD_FLUSH();
		italic = !italic;
		q++;
		continue;
	    }
	}
	db_addc(&run, *q++);
    }
    MD_FLUSH();
#undef MD_FLUSH
    db_free(&run);
}

static struct {
    dynbuf line;   /* the answer's current, unfinished line (raw) */
    LONG   start;  /* where its provisional display begins, or -1 */
    int    code;   /* inside a ``` block */
} g_md = { { NULL, 0, 0 }, -1, 0 };

/* Render one complete line of Markdown at the end of the transcript. */
static void md_line(HWND h, const char *line)
{
    const char *q = line;
    int lead = 0;
    while (*q == ' ' || *q == '\t') { q++; lead++; }

    if (!strncmp(q, "```", 3)) {      /* fences are not shown */
	g_md.code = !g_md.code;
	return;
    }
    LONG a = re_length(h);
    if (g_md.code) {
	tr_add(h, *line ? line : " ", TF_CODE);
	tr_add(h, "\n", TF_TEXT);
	tr_indent(h, a, re_length(h) - 1, 240);
	return;
    }
    if (!strcmp(q, "---") || !strcmp(q, "***") || !strcmp(q, "___"))
	return;                       /* rules add nothing here */

    int hashes = 0;
    while (q[hashes] == '#') hashes++;
    int indent = 0;
    if (hashes >= 1 && hashes <= 6 && q[hashes] == ' ') {
	tr_add(h, q + hashes + 1, TF_BOLD);
    } else if ((q[0] == '-' || q[0] == '*' || q[0] == '+') && q[1] == ' ') {
	tr_add(h, "\xe2\x80\xa2 ", TF_TEXT);      /* U+2022 bullet */
	md_inline(h, q + 2);
	indent = 180 + 120 * (lead / 2);
    } else {
	md_inline(h, q);
	if (lead) indent = 120 * (lead / 2);
    }
    tr_add(h, "\n", TF_TEXT);
    /* Up to, not into, the empty paragraph the newline just opened: that
       one keeps the default until its own line sets it. */
    tr_indent(h, a, re_length(h) - 1, indent);
}

/* Start rendering a new answer at the end of the transcript. */
static void md_begin(HWND h)
{
    db_free(&g_md.line);
    g_md.start = re_length(h);
    g_md.code = 0;
}

/* Feed streamed answer text.  final: the answer is complete. */
static void md_feed(HWND h, const char *chunk, int final)
{
    if (!h) return;
    tr_begin(h);
    LONG n = re_length(h);
    if (g_md.start < 0 || g_md.start > n) g_md.start = n;
    if (n > g_md.start) {               /* drop the provisional line */
	re_select(h, g_md.start, n);
	re_replace_sel(h, "");
    }
    for (const char *q = chunk ? chunk : ""; *q; q++) {
	if (*q == '\r') continue;
	if (*q == '\n') {
	    md_line(h, g_md.line.s ? g_md.line.s : "");
	    g_md.line.n = 0;
	    if (g_md.line.s) g_md.line.s[0] = '\0';
	} else
	    db_addc(&g_md.line, *q);
    }
    if (final) {
	if (g_md.line.n) md_line(h, g_md.line.s);
	db_free(&g_md.line);
	g_md.code = 0;
	g_md.start = -1;
    } else {
	g_md.start = re_length(h);
	if (g_md.line.n)                /* shown as typed, formatted at \n */
	    tr_add(h, g_md.line.s, g_md.code ? TF_CODE : TF_TEXT);
    }
    tr_end(h);
}

/* A whole block in one format, as one batch. */
static void tr_block(HWND h, const char *u8, tfmt f)
{
    if (!h) return;
    tr_begin(h);
    tr_add(h, u8, f);
    tr_end(h);
}

static void ai_set_status(const char *s)
{
    if (g_status) settext(g_status, s);
}

/* --- clipboard and code extraction -------------------------------- */

static int ai_clipboard_put(const char *u8)
{
    wchar_t *w = u8_to_wcs(u8);
    if (!w) return 0;
    size_t bytes = (wcslen(w) + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!h) { free(w); return 0; }
    void *p = GlobalLock(h);
    if (!p) { GlobalFree(h); free(w); return 0; }
    memcpy(p, w, bytes);
    GlobalUnlock(h);
    free(w);
    /* Own the clipboard with a real window: with a NULL owner,
       EmptyClipboard leaves no owner and SetClipboardData may fail.  And
       another program (a clipboard manager, say) may hold the clipboard
       open for a moment, so try for up to half a second. */
    HWND owner = g_panel ? (HWND) getHandle(g_panel) : NULL;
    int opened = 0;
    for (int i = 0; i < 20 && !opened; i++) {
	opened = OpenClipboard(owner);
	if (!opened) Sleep(25);
    }
    if (!opened) { GlobalFree(h); return 0; }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, h)) {
	CloseClipboard(); GlobalFree(h); return 0;
    }
    CloseClipboard();
    return 1;
}

/* Concatenate every fenced code block in text.  Returns malloc'd UTF-8,
   or NULL when there is no fenced block: then there is no code to copy,
   and copying the prose instead would put English into an R script. */
static char *ai_extract_code(const char *text)
{
    if (!text) return NULL;
    dynbuf out; db_init(&out);
    const char *p = text;
    int found = 0;
    while ((p = strstr(p, "```")) != NULL) {
	p += 3;
	while (*p && *p != '\n') p++;     /* skip the language tag */
	if (*p == '\n') p++;
	const char *end = strstr(p, "```");
	if (!end) end = p + strlen(p);
	if (found) db_add(&out, "\n");
	db_addn(&out, p, (size_t) (end - p));
	found = 1;
	p = (*end) ? end + 3 : end;
    }
    if (!found) { db_free(&out); return NULL; }
    /* drop a trailing newline so pasting does not execute a blank line */
    while (out.n && (out.s[out.n-1] == '\n' || out.s[out.n-1] == ' '))
	out.s[--out.n] = '\0';
    return db_release(&out);
}

/* The most recent assistant turn, or NULL. */
static const char *ai_last_reply(void)
{
    for (int i = g_nconv - 1; i >= 0; i--)
	if (!strcmp(g_conv[i].role, "assistant")) return g_conv[i].content;
    return NULL;
}

/* --- generation control ------------------------------------------- */

static void ai_set_busy(int busy)
{
    if (g_bsend) { if (busy) disable(g_bsend); else enable(g_bsend); }
    if (g_bstop) { if (busy) enable(g_bstop);  else disable(g_bstop); }
}

static void ai_stop_generation(void)
{
    InterlockedExchange(&g_cancel, 1);
    ai_lock();
    if (g_active_sock != INVALID_SOCKET) shutdown(g_active_sock, SD_BOTH);
    ai_unlock();
}

/* While the mouse button is down in the transcript -- someone selecting
   text -- nothing is written into it: changing it mid-drag would move
   the selection under the mouse.  The text waits here and goes in when
   the button is released; a timer checks. */
#define AI_HOLD_TIMER 0x5A1
static dynbuf g_hold;                   /* answer text not shown yet */
static int g_hold_finish = 0;           /* 1 + ok of a turn that ended meanwhile */

static int g_tr_mouse = 0;              /* left button went down in the transcript */

/* Whether the (logical) left mouse button is down right now.
   GetAsyncKeyState reads the physical buttons, hence the swap check. */
static int ai_left_button_down(void)
{
    int vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}
static int (*ai_button_down)(void) = ai_left_button_down;   /* tests replace it */

/* Held only while the button is really down, so that no state of ours
   (or RichEdit's) can keep an answer out of sight once it is released. */
static int ai_transcript_held(void)
{
    if (!g_hhist || !ai_button_down()) { g_tr_mouse = 0; return 0; }
    return g_tr_mouse || GetCapture() == g_hhist;
}

static void ai_finish_turn_now(int ok);

static void ai_hold_check(void)
{
    if (ai_transcript_held()) return;
    KillTimer(g_msgwin, AI_HOLD_TIMER);
    if (g_hold.n) {
	char *t = db_release(&g_hold);
	md_feed(g_hhist, t, 0);
	free(t);
    }
    if (g_hold_finish) {
	int ok = g_hold_finish - 1;
	g_hold_finish = 0;
	ai_finish_turn_now(ok);
    }
}

static void ai_finish_turn(int ok)
{
    if (g_hold.n || ai_transcript_held()) {
	g_hold_finish = 1 + ok;
	SetTimer(g_msgwin, AI_HOLD_TIMER, 150, NULL);
	return;
    }
    ai_finish_turn_now(ok);
}

static void ai_finish_turn_now(int ok)
{
    if (g_reply_open) {
	if (g_reply.n) conv_add("assistant", g_reply.s);
	md_feed(g_hhist, "", 1);
	tr_block(g_hhist, "\n", TF_TEXT);
	db_free(&g_reply);
	g_reply_open = 0;
    }
    ai_set_busy(0);
    if (g_cancel)   ai_set_status("Stopped.");
    else if (ok)    ai_set_status("Ready.");
    /* on failure the worker has already put the reason in the status line */
    InterlockedExchange(&g_cancel, 0);
    InterlockedExchange(&g_busy, 0);
}

static void ai_drain_pending(void)
{
    InterlockedExchange(&g_post_pending, 0);
    ai_lock();
    char *text = g_pending.n ? db_release(&g_pending) : NULL;
    ai_unlock();
    if (!text) return;
    db_add(&g_reply, text);
    if (g_hold.n || ai_transcript_held()) {
	db_add(&g_hold, text);
	SetTimer(g_msgwin, AI_HOLD_TIMER, 150, NULL);
    } else
	md_feed(g_hhist, text, 0);
    free(text);
}

/* Window procedure of the message-only window.  Runs on the R main
   thread, from inside doevent(), i.e. inside R_ProcessEvents(). */
static unsigned __stdcall ai_warmup(void *unused);   /* below */

static void ai_start_warmup(void)
{
    unsigned tid;
    HANDLE th = (HANDLE) _beginthreadex(NULL, 0, ai_warmup, NULL, 0, &tid);
    if (th) CloseHandle(th);
}

static LRESULT CALLBACK ai_msgproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_AI_DATA:
	ai_drain_pending();
	return 0;
    case WM_TIMER:
	if (wp == AI_HOLD_TIMER) { ai_hold_check(); return 0; }
	break;
    case WM_AI_STATUS: {
	char *s = (char *) lp;
	if (s) { ai_set_status(s); free(s); }
	return 0;
    }
    case WM_AI_DONE:
	ai_drain_pending();
	ai_finish_turn((int) wp);
	return 0;
    case WM_AI_DLDONE:
	InterlockedExchange(&g_downloading, 0);
	InterlockedExchange(&g_cancel, 0);
	InterlockedExchange(&g_busy, 0);
	ai_set_busy(0);
	if (wp) {
	    /* A server already running without the picture reader that just
	       arrived is restarted with it. */
	    ai_srv_lock();
	    int restart = g_srv_proc && !g_srv_vision && ai_vision_ready();
	    if (restart) ai_server_stop();
	    ai_srv_unlock();
	    if (CFG.autostart || restart) ai_start_warmup();
	}
	return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

static int ai_make_msgwin(void)
{
    if (g_msgwin) return 1;
    static const char CLS[] = "RGuiAIChatMsgWindow";
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc   = ai_msgproc;
    wc.hInstance     = GetModuleHandle(NULL);
    wc.lpszClassName = CLS;
    RegisterClassA(&wc);      /* a second call just fails harmlessly */
    g_msgwin = CreateWindowA(CLS, "", 0, 0, 0, 0, 0,
			     HWND_MESSAGE, NULL, wc.hInstance, NULL);
    return g_msgwin != NULL;
}

/* --- buttons ------------------------------------------------------- */

extern font consolefn;                       /* from console.c */

/* Rgui_Edit's enc is a cetype_t; 1 is CE_UTF8.  Spelled out rather than
   including Rinternals.h, which would drag the whole R API into a file
   that deliberately does not use it. */
#define AI_CE_UTF8 1

static int ai_model_missing(void)
{
    return CFG.model[0] && !ai_file_exists(CFG.model);
}

/* Bytes still to fetch of a file: all of it, less a .part already there. */
static long long ai_left_to_fetch(const char *path, long long bytes)
{
    char part[MAX_PATH + 8];
    snprintf(part, sizeof part, "%s.part", path);
    wchar_t *w = u8_to_wcs(part);
    long long have = w ? ai_file_size_w(w) : -1;
    free(w);
    if (have < 0 || have > bytes) have = 0;
    return bytes - have;
}

static int g_vision_declined = 0;     /* asked once this session; said no */

/* The question that offers a download: of the model, with the picture
   reader too when vision is set, or of the picture reader alone. */
static const char *ai_download_question(int model, int vision)
{
    static char q[900];
    long long vleft = vision ? ai_left_to_fetch(CFG.vision_model, CFG.vision_bytes) : 0;
    if (model) {
	long long mleft = ai_left_to_fetch(CFG.model, CFG.model_bytes);
	long long all = CFG.model_bytes + (vision ? CFG.vision_bytes : 0);
	long long left = mleft + vleft;
	if (CFG.model_bytes <= 0)
	    snprintf(q, sizeof q,
		     "The AI model is not on this computer yet.\n\nDownload it now?");
	else if (left < all)
	    snprintf(q, sizeof q,
		     "Part of the AI model is already downloaded (%.1f of %.1f GB).\n\n"
		     "Continue the download now?", (all - left) / 1e9, all / 1e9);
	else
	    snprintf(q, sizeof q,
		     "The AI model is not on this computer yet.\n\n"
		     "Download it now? It is %.1f GB and is needed only once. "
		     "The download runs in the background, R stays usable, and an "
		     "interrupted download continues where it stopped.", all / 1e9);
    } else
	snprintf(q, sizeof q,
		 "The assistant can now read pictures: plots, screenshots of errors, "
		 "photos of exercises. That needs one more download of %.1f GB, "
		 "once.\n\nDownload it now? It runs in the background and R stays "
		 "usable; the assistant answers again when it is done.", vleft / 1e9);
    return q;
}

/* Offer to download what is missing: the model (the picture reader comes
   with it), or, the model being there, the picture reader alone.  The
   pieces, when they are in the models folder, are joined instead,
   without asking.  want_vision: pictures are about to be sent.  Returns
   1 when the caller must not go on -- no model, a download running or
   just started, or pictures without a reader -- and 0 when it can. */
static int ai_offer_download(int want_vision)
{
    int pieces = ai_has_pieces();
    int need_model  = ai_model_missing() && (CFG.model_url[0] || pieces);
    int need_vision = ai_vision_missing();
    if (want_vision && !need_vision && !ai_vision_ready()) {
	ai_set_status(CFG.vision
		      ? "Pictures need the picture reader (vision_model in etc\\Rai.conf), "
			"and it is not on this computer."
		      : "Reading pictures is switched off (vision = no in etc\\Rai.conf).");
	return 1;
    }
    if (!need_model && !need_vision) return 0;
    int blocks = need_model || want_vision;
    if (g_downloading) {
	ai_set_status(g_joining ? "The AI model is still being joined from its pieces."
		      : "The AI model is still downloading. Stop pauses it.");
	return 1;
    }
    if (g_busy) return blocks;
    if (!need_model && !want_vision && g_vision_declined && !pieces) return 0;

    if (!pieces && askyesno(ai_download_question(need_model, need_vision)) != YES) {
	if (need_model)
	    ai_set_status("The AI model is not downloaded. Send a question to be asked again.");
	else {
	    g_vision_declined = 1;
	    ai_set_status("Without the picture reader the assistant reads text only. "
			  "Attach a picture to be asked again.");
	}
	return blocks;
    }

    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) return 1;
    InterlockedExchange(&g_cancel, 0);
    InterlockedExchange(&g_downloading, 1);
    ai_set_busy(1);
    ai_set_status(pieces ? "Joining the AI model from its pieces..."
		  : "Starting the download...");
    unsigned tid;
    HANDLE th = (HANDLE) _beginthreadex(NULL, 0, ai_download_worker, NULL, 0, &tid);
    if (!th) {
	InterlockedExchange(&g_downloading, 0);
	InterlockedExchange(&g_busy, 0);
	ai_set_busy(0);
	ai_set_status("Could not start the download.");
	return 1;
    }
    if (g_worker) CloseHandle(g_worker);
    g_worker = th;
    return 1;
}

/* --- pictures ------------------------------------------------------- */

/* Longer side of a picture as sent.  The server shrinks it further to
   image_max_tokens; this only keeps the request small. */
#define AI_IMAGE_SIDE 1600

static const char AI_PICTURE_QUESTION[] =
    "What does this picture show? If it is a plot, R output or an error, "
    "explain it.";

/* The strip above the question box: a thumbnail of each attached
   picture, with its name and an x to remove it (aiimage.c).  Its window
   text says the same in words, for screen readers and the GUI test. */
static HWND g_strip = NULL;
static void ai_layout(window w, rect r);

static void ai_images_changed(void)
{
    if (!g_strip) return;
    const char *labels[AI_MAX_IMAGES];
    for (int i = 0; i < g_npimg; i++) labels[i] = g_pimg_label[i];
    aiimg_strip_set(g_strip, g_pimg, labels, g_npimg);
    dynbuf t;
    db_init(&t);
    if (g_npimg) {
	db_add(&t, g_npimg == 1 ? "Attached picture: " : "Attached pictures: ");
	for (int i = 0; i < g_npimg; i++) {
	    if (i) db_add(&t, ", ");
	    db_add(&t, g_pimg_label[i]);
	}
    }
    wchar_t *w = u8_to_wcs(t.s ? t.s : "");
    SetWindowTextW(g_strip, w ? w : L"");
    free(w);
    db_free(&t);
    ShowWindow(g_strip, g_npimg ? SW_SHOWNA : SW_HIDE);
    if (g_panel) ai_layout(g_panel, getrect(g_panel));
}

static HWND ai_owner(void)
{
    HWND p = g_panel ? (HWND) getHandle(g_panel) : NULL;
    return p ? GetAncestor(p, GA_ROOT) : NULL;
}

static void ai_open_picture(const char *url, const char *label)
{
    char title[260];
    snprintf(title, sizeof title, "Picture: %s", label ? label : "");
    if (!url || !aiimg_show(url, title, ai_owner()))
	ai_set_status("That picture could not be opened.");
}

/* A click on the strip: open the picture, or (on its x) remove it. */
static void ai_strip_click(int i, int remove)
{
    if (i < 0 || i >= g_npimg) return;
    if (!remove) { ai_open_picture(g_pimg[i], g_pimg_label[i]); return; }
    free(g_pimg[i]);
    for (int k = i; k + 1 < g_npimg; k++) {
	g_pimg[k] = g_pimg[k + 1];
	memcpy(g_pimg_label[k], g_pimg_label[k + 1], sizeof g_pimg_label[0]);
    }
    g_pimg[--g_npimg] = NULL;
    ai_images_changed();
    ai_set_status("Picture removed.");
}

/* --- pictures in the transcript ---------------------------------- */

/* Each picture sent shows as a thumbnail in the transcript; a click on it
   opens it.  The transcript only grows (New chat empties both), so the
   character position of a thumbnail stays where it was put. */
typedef struct { LONG cp; int w, h; int msg, k; char label[200]; } trpic;
static trpic *g_trpics = NULL;
static int    g_ntrpics = 0;

#define AI_THUMB_W 260
#define AI_THUMB_H 170

/* Append a thumbnail of url to the transcript as an RTF picture.
   Returns its character position, or -1. */
static LONG tr_add_picture(HWND h, const char *url, int *tw, int *th)
{
    size_t n = 0;
    int w = 0, hh = 0;
    unsigned char *png = aiimg_thumbnail_png(url, AI_THUMB_W, AI_THUMB_H, &n, &w, &hh);
    if (!png) return -1;
    dynbuf r;
    db_init(&r);
    char head[200];
    /* Sizes: the picture's own in pixels, the one to show in twips. */
    snprintf(head, sizeof head, "{\\rtf1{\\pict\\pngblip\\picw%d\\pich%d"
	     "\\picwgoal%d\\pichgoal%d ", w, hh, w * 15, hh * 15);
    db_add(&r, head);
    static const char HEX[] = "0123456789abcdef";
    if (db_reserve(&r, 2 * n + 4)) {
	for (size_t i = 0; i < n; i++) {
	    r.s[r.n++] = HEX[png[i] >> 4];
	    r.s[r.n++] = HEX[png[i] & 15];
	}
	r.s[r.n] = '\0';
    }
    db_add(&r, "}}");
    free(png);
    LONG a = re_length(h);
    re_select(h, a, a);
    SETTEXTEX st;
    st.flags = ST_SELECTION;
    st.codepage = CP_ACP;
    SendMessage(h, EM_SETTEXTEX, (WPARAM) &st, (LPARAM) r.s);
    db_free(&r);
    if (re_length(h) <= a) return -1;
    *tw = w;
    *th = hh;
    return a;
}

static void ai_note_picture(LONG cp, int w, int h, int msg, int k, const char *label)
{
    trpic *n = (trpic *) realloc(g_trpics, (size_t) (g_ntrpics + 1) * sizeof(trpic));
    if (!n) return;
    g_trpics = n;
    trpic *t = &g_trpics[g_ntrpics++];
    t->cp = cp; t->w = w; t->h = h; t->msg = msg; t->k = k;
    snprintf(t->label, sizeof t->label, "%s", label ? label : "");
}

/* The thumbnail under a point of the transcript, or -1. */
static int ai_picture_at(int x, int y)
{
    if (!g_hhist || !g_ntrpics) return -1;
    HDC dc = GetDC(g_hhist);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(g_hhist, dc);
    for (int i = 0; i < g_ntrpics; i++) {
	POINTL pt = { 0, 0 };
	SendMessage(g_hhist, EM_POSFROMCHAR, (WPARAM) &pt, g_trpics[i].cp);
	int w = g_trpics[i].w * dpi / 96, h = g_trpics[i].h * dpi / 96;
	/* the line the picture is on may be taller than the picture */
	if (x >= pt.x && x < pt.x + w && y >= pt.y - 4 && y < pt.y + h + 4) return i;
    }
    return -1;
}

static void ai_open_transcript_picture(int i)
{
    trpic *t = &g_trpics[i];
    if (t->msg < 0 || t->msg >= g_nconv || t->k >= g_conv[t->msg].nimg) {
	ai_set_status("That picture is no longer kept.");
	return;
    }
    ai_open_picture(g_conv[t->msg].imgs[t->k], t->label);
}

static void ai_drop_pictures(void)
{
    for (int i = 0; i < g_npimg; i++) { free(g_pimg[i]); g_pimg[i] = NULL; }
    g_npimg = 0;
    ai_images_changed();
}

/* Take a picture (url is consumed) for the next question. */
static void ai_add_picture(char *url, const char *label, int w, int h)
{
    if (!url) return;
    if (g_npimg >= AI_MAX_IMAGES) {
	free(url);
	char msg[120];
	snprintf(msg, sizeof msg, "At most %d pictures go with one question.", AI_MAX_IMAGES);
	ai_set_status(msg);
	return;
    }
    g_pimg[g_npimg] = url;
    snprintf(g_pimg_label[g_npimg], sizeof g_pimg_label[0], "%s (%d x %d)", label, w, h);
    g_npimg++;
    ai_images_changed();
    ai_set_status("Picture attached. Type your question, or just press Send.");
    if (!ai_vision_ready()) ai_offer_download(1);
}

static int ai_is_picture_name(const wchar_t *path)
{
    static const wchar_t *const EXT[] =
	{ L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff", NULL };
    const wchar_t *dot = wcsrchr(path, L'.');
    if (!dot) return 0;
    for (int i = 0; EXT[i]; i++) if (!_wcsicmp(dot, EXT[i])) return 1;
    return 0;
}

static void ai_attach_picture_file(const wchar_t *path)
{
    int w = 0, h = 0;
    const wchar_t *base = wcsrchr(path, L'\\');
    char *name = wcs_to_u8(base ? base + 1 : path);
    char *url = aiimg_from_file(path, AI_IMAGE_SIDE, &w, &h);
    if (url)
	ai_add_picture(url, name ? name : "picture", w, h);
    else {
	char msg[400];
	snprintf(msg, sizeof msg, "\"%s\" could not be read as a picture.", name ? name : "?");
	ai_set_status(msg);
    }
    free(name);
}

static void ai_do_attach_file(control m)
{
    wchar_t buf[8192];
    buf[0] = L'\0';
    OPENFILENAMEW of;
    memset(&of, 0, sizeof of);
    of.lStructSize = sizeof of;
    of.hwndOwner = g_panel ? (HWND) getHandle(g_panel) : NULL;
    of.lpstrFilter = L"Pictures (PNG, JPEG, BMP, GIF, TIFF)\0"
		     L"*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff\0All files\0*.*\0";
    of.lpstrFile = buf;
    of.nMaxFile = sizeof buf / sizeof buf[0];
    of.lpstrTitle = L"Attach a picture";
    /* NOCHANGEDIR: R's working directory is not the dialog's business. */
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER |
	       OFN_ALLOWMULTISELECT | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&of)) return;
    /* One file: its full path.  Several: the folder, then the names. */
    const wchar_t *next = buf + wcslen(buf) + 1;
    if (!*next) { ai_attach_picture_file(buf); return; }
    for (const wchar_t *f = next; *f; f += wcslen(f) + 1) {
	wchar_t path[MAX_PATH * 2];
	_snwprintf(path, sizeof path / sizeof path[0], L"%ls\\%ls", buf, f);
	path[sizeof path / sizeof path[0] - 1] = L'\0';
	ai_attach_picture_file(path);
    }
}

/* RGui's graphics windows are titled "R Graphics: Device 2 (ACTIVE)". */
typedef struct { HWND best; int active; } plotfind;

static BOOL CALLBACK ai_plot_cb(HWND h, LPARAM lp)
{
    plotfind *pf = (plotfind *) lp;
    wchar_t t[160];
    if (!IsWindowVisible(h) || !GetWindowTextW(h, t, 160)) return TRUE;
    if (wcsncmp(t, L"R Graphics", 10)) return TRUE;
    int act = wcsstr(t, L"(ACTIVE)") != NULL;
    if (!pf->best || (act && !pf->active)) { pf->best = h; pf->active = act; }
    return TRUE;
}

static BOOL CALLBACK ai_plot_top_cb(HWND h, LPARAM lp)
{
    ai_plot_cb(h, lp);
    EnumChildWindows(h, ai_plot_cb, lp);
    return TRUE;
}

static void ai_do_attach_plot(control m)
{
    plotfind pf = { NULL, 0 };
    EnumThreadWindows(GetCurrentThreadId(), ai_plot_top_cb, (LPARAM) &pf);
    if (!pf.best) {
	ai_set_status("No plot window is open. Draw a plot first, for example plot(1:10).");
	return;
    }
    if (IsIconic(pf.best)) {
	ai_set_status("The plot window is minimised: restore it and attach it again.");
	return;
    }
    int devnum = 0;
    wchar_t t[160];
    const wchar_t *d;
    if (GetWindowTextW(pf.best, t, 160) && (d = wcsstr(t, L"Device ")))
	devnum = _wtoi(d + 7);
    /* The plot as R drew it, from the device's own bitmap (aiplot.c).
       A capture of the screen is only the fallback: inside RGui's frame
       it gets whatever covers the plot window, this panel included. */
    int w = 0, h = 0, pw = 0, ph = 0, stride = 0;
    char *url = NULL;
    unsigned char *px = aiplot_pixels(pf.best, devnum, &pw, &ph, &stride);
    if (px) {
	url = aiimg_from_pixels(px, pw, ph, stride, AI_IMAGE_SIDE, &w, &h);
	free(px);
    }
    if (!url) url = aiimg_from_window(pf.best, AI_IMAGE_SIDE, &w, &h);
    if (!url) { ai_set_status("The plot window could not be captured."); return; }
    char label[64] = "plot";
    if (devnum > 0) snprintf(label, sizeof label, "plot, device %d", devnum);
    ai_add_picture(url, label, w, h);
}

/* A picture on the clipboard, or picture files copied in Explorer. */
static void ai_paste_picture(void)
{
    wchar_t *files = aiimg_clipboard_files();
    if (files) {
	int n = 0;
	for (const wchar_t *f = files; *f; f += wcslen(f) + 1)
	    if (ai_is_picture_name(f)) { ai_attach_picture_file(f); n++; }
	free(files);
	if (!n) ai_set_status("The copied files are not pictures (PNG, JPEG, BMP, GIF, TIFF).");
	return;
    }
    int w = 0, h = 0;
    char *url = aiimg_from_clipboard(AI_IMAGE_SIDE, &w, &h);
    if (!url) {
	ai_set_status("There is no picture on the clipboard. A screenshot "
		      "(Windows+Shift+S) or Copy image in a browser puts one there.");
	return;
    }
    ai_add_picture(url, "picture from the clipboard", w, h);
}

static void ai_do_attach_clip(control m) { ai_paste_picture(); }

static void ai_do_attach_remove(control m)
{
    if (!g_npimg) { ai_set_status("No picture is attached."); return; }
    ai_drop_pictures();
    ai_set_status("Pictures removed.");
}

static void ai_do_send(control c)
{
    if (!g_hinput) return;
    /* No model yet (or pictures and no picture reader): offer the
       download; the question and the pictures stay. */
    if (ai_offer_download(g_npimg > 0)) return;
    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) {
	ai_set_status("Still answering the previous question.");
	return;
    }
    char *q = edit_get_u8(g_hinput);
    if (q) { ai_trim(q); }
    if ((!q || !*q) && g_npimg) {        /* a picture and no words */
	free(q);
	q = xstrdup(AI_PICTURE_QUESTION);
    }
    if (!q || !*q) {
	free(q);
	InterlockedExchange(&g_busy, 0);
	return;
    }

    char *request = ai_build_request(q);
    if (!request) {
	free(q);
	InterlockedExchange(&g_busy, 0);
	ai_set_status("Out of memory building the request.");
	return;
    }
    if (g_hhist) {
	tr_force_follow = 1;          /* a new question is read from the bottom */
	tr_begin(g_hhist);
	tr_add(g_hhist, "You\n", TF_YOU);
	for (int i = 0; i < g_npimg; i++) {
	    /* g_nconv: the index this question gets in the conversation */
	    int tw = 0, th = 0;
	    LONG cp = tr_add_picture(g_hhist, g_pimg[i], &tw, &th);
	    if (cp >= 0) {
		ai_note_picture(cp, tw, th, g_nconv, i, g_pimg_label[i]);
		tr_add(g_hhist, "\n", TF_TEXT);
	    }
	    tr_add(g_hhist, "Picture: ", TF_NOTE);
	    tr_add(g_hhist, g_pimg_label[i], TF_NOTE);
	    tr_add(g_hhist, cp >= 0 ? ". Click it to open it.\n" : "\n", TF_NOTE);
	}
	tr_add(g_hhist, q, TF_TEXT);
	tr_add(g_hhist, "\n\n", TF_TEXT);
	tr_add(g_hhist, "R assistant\n", TF_BOT);
	tr_end(g_hhist);
	md_begin(g_hhist);
    }
    /* The pictures move into the conversation, for follow-up questions. */
    int nimg = g_npimg;
    char **imgs = nimg ? (char **) malloc((size_t) nimg * sizeof(char *)) : NULL;
    if (imgs) {
	for (int i = 0; i < nimg; i++) { imgs[i] = g_pimg[i]; g_pimg[i] = NULL; }
	g_npimg = 0;
	conv_add_imgs("user", q, imgs, nimg);
    } else {
	conv_add("user", q);
	ai_drop_pictures();
    }
    ai_images_changed();
    InterlockedExchange(&g_req_images, imgs ? nimg : 0);
    free(q);
    edit_clear(g_hinput);

    db_free(&g_reply);
    db_init(&g_reply);
    g_reply_open = 1;
    InterlockedExchange(&g_cancel, 0);
    ai_set_busy(1);
    ai_set_status("Contacting the local model...");

    unsigned tid;
    HANDLE th = (HANDLE) _beginthreadex(NULL, 0, ai_worker, request, 0, &tid);
    if (!th) {
	free(request);
	InterlockedExchange(&g_busy, 0);
	g_reply_open = 0;
	ai_set_busy(0);
	ai_set_status("Could not start the background thread.");
	return;
    }
    if (g_worker) CloseHandle(g_worker);
    g_worker = th;
}

static void ai_do_stop(control c)
{
    if (!g_busy) return;
    ai_set_status(g_downloading ? "Pausing the download..." : "Stopping...");
    ai_stop_generation();
}

static void ai_do_copy(control c)
{
    const char *src = (g_reply_open && g_reply.n) ? g_reply.s : ai_last_reply();
    if (!src) { ai_set_status("Nothing to copy yet."); return; }
    char *code = ai_extract_code(src);
    if (!code || !*code)
	ai_set_status("The last answer has no code block, so nothing was copied. "
		      "To copy other text, select it above and press Ctrl+C.");
    else if (ai_clipboard_put(code))
	ai_set_status("Code copied to the clipboard.");
    else
	ai_set_status("The clipboard is in use by another program; try again.");
    free(code);
}

/* Open the code of the last answer in an ordinary RGui script editor
   window.  Nothing is executed: the user reads it, edits it and runs it
   with Ctrl+R in the usual way. */
static void ai_do_editor(control c)
{
    static int seq = 0;
    const char *src = (g_reply_open && g_reply.n) ? g_reply.s : ai_last_reply();
    if (!src) { ai_set_status("Nothing to open yet."); return; }
    char *code = ai_extract_code(src);
    if (!code || !*code) {
	free(code);
	ai_set_status("The last answer has no code block, so nothing was put "
		      "in a script.");
	return;
    }

    /* A script is open: insert at its cursor, as one undoable step. */
    {
	char title[160], msg[320];
	dynbuf ins;
	db_init(&ins);
	db_add(&ins, code);
	db_add(&ins, "\n");
	int done = editor_insert_top(ins.s, title, sizeof title);
	db_free(&ins);
	if (done) {
	    free(code);
	    snprintf(msg, sizeof msg, "Code inserted into \"%s\" at the cursor "
		     "(Ctrl+Z undoes it). Run it with Ctrl+R.", title);
	    ai_set_status(msg);
	    return;
	}
    }

    char dir[MAX_PATH], path[MAX_PATH + 64], title[64];
    if (!GetTempPathA(MAX_PATH, dir)) strcpy(dir, ".\\");
    seq++;
    snprintf(path, sizeof path, "%sRGui-ai-%d.R", dir, seq);

    FILE *f = fopen(path, "wb");
    if (!f) {
	free(code);
	ai_set_status("Could not write the temporary script file.");
	return;
    }
    fwrite(code, 1, strlen(code), f);
    fputc('\n', f);
    fclose(f);
    free(code);

    snprintf(title, sizeof title, "AI answer %d", seq);
    if (Rgui_Edit(path, AI_CE_UTF8, title, 0) != 0)
	ai_set_status("Could not open a script editor window.");
    else
	ai_set_status("Code opened in a script editor. Run it with Ctrl+R.");
}


/* --- Attach: context from RGui itself --------------------------------- */

/* The last error in console text: from the command that caused it (its
   "> " prompt line) to the next prompt.  Returns malloc'd text, or NULL
   when no line starts with "Error". */
static char *ai_find_last_error(const char *text)
{
    if (!text) return NULL;
    int n = 0, cap = 0;
    const char **ls = NULL;
    size_t *ll = NULL;
    for (const char *p = text; ; ) {
	const char *e = strchr(p, '\n');
	size_t len = e ? (size_t) (e - p) : strlen(p);
	if (n == cap) {
	    int nc = cap ? cap * 2 : 64;
	    const char **nls = (const char **) realloc((void *) ls, nc * sizeof *ls);
	    if (!nls) break;
	    ls = nls;
	    size_t *nll = (size_t *) realloc(ll, nc * sizeof *ll);
	    if (!nll) break;
	    ll = nll;
	    cap = nc;
	}
	ls[n] = p; ll[n] = len; n++;
	if (!e) break;
	p = e + 1;
    }
    int err = -1;
    for (int i = n - 1; i >= 0 && err < 0; i--) {
	const char *q = ls[i];
	while (*q == ' ') q++;
	if (!strncmp(q, "Error", 5)) err = i;
    }
    char *res = NULL;
    if (err >= 0) {
	int start = err, end = err;
	for (int i = err - 1; i >= 0 && i >= err - 20; i--)
	    if (!strncmp(ls[i], "> ", 2)) { start = i; break; }
	for (int i = err + 1; i < n && i <= err + 30; i++) {
	    if (!strncmp(ls[i], ">", 1)) break;
	    end = i;
	}
	dynbuf b;
	db_init(&b);
	for (int i = start; i <= end; i++) {
	    db_addn(&b, ls[i], ll[i]);
	    db_add(&b, "\n");
	}
	res = db_release(&b);
    }
    free((void *) ls);
    free(ll);
    return res;
}

/* Put a block of context into the question box, where the user can see
   and edit it before sending.  body is consumed.  keep_end: when it has
   to be shortened, keep the end (console output) or the start (script). */
static void ai_attach(const char *intro, char *body, int keep_end, const char *empty)
{
    const size_t cap = 6000;
    if (!body || !*body || !g_hinput) {
	free(body);
	ai_set_status(empty);
	return;
    }
    size_t n = strlen(body);
    const char *b = body;
    size_t blen = n;
    int cut = n > cap;
    if (cut && keep_end) {
	b = body + n - cap;
	const char *nl = strchr(b, '\n');
	if (nl) b = nl + 1;
	blen = strlen(b);
    } else if (cut)
	blen = cap;

    dynbuf d;
    db_init(&d);
    char *cur = edit_get_u8(g_hinput);
    if (cur && *cur && cur[strlen(cur) - 1] != '\n') db_add(&d, "\n");
    free(cur);
    db_add(&d, intro);
    db_add(&d, cut ? (keep_end ? " (the end of it):\n" : " (the start of it):\n") : ":\n");
    db_add(&d, "```\n");
    db_addn(&d, b, blen);
    if (d.n && d.s[d.n - 1] != '\n') db_add(&d, "\n");
    db_add(&d, "```\n");
    edit_append_u8(g_hinput, d.s);
    db_free(&d);
    free(body);
    SetFocus(g_hinput);
    ai_set_status("Added to your question. Edit it if you like, then Send.");
}

static void ai_do_attach_error(control m)
{
    char *tail = RConsole ? consoletailtext(RConsole, 400) : NULL;
    char *err = ai_find_last_error(tail);
    free(tail);
    ai_attach("This is the error I got in the R console", err, 1,
	      "No error message was found in the recent console output.");
}

static void ai_do_attach_console(control m)
{
    char *tail = RConsole ? consoletailtext(RConsole, 60) : NULL;
    if (tail) {
	/* Drop the empty prompt the user is sitting at. */
	size_t n = strlen(tail);
	while (n && (tail[n - 1] == ' ' || tail[n - 1] == '\n')) tail[--n] = '\0';
	if (n && tail[n - 1] == '>') {
	    tail[--n] = '\0';
	    while (n && tail[n - 1] == '\n') tail[--n] = '\0';
	}
    }
    ai_attach("Here is my recent R console output", tail, 1, "The console is empty.");
}

static void ai_do_attach_script(control m)
{
    char title[160] = "", intro[240];
    char *text = editor_top_text(title, sizeof title);
    snprintf(intro, sizeof intro, "Here is my R script \"%s\"", title);
    ai_attach(intro, text, 0, "No script is open. Open one with File > Open "
	      "script, or start one with File > New script.");
}

/* --- the panel's own Edit commands ----------------------------------- */

/* The chat box that has the focus; fallback when neither has it. */
static HWND ai_focused_edit(HWND fallback)
{
    HWND f = GetFocus();
    return (f && (f == g_hhist || f == g_hinput)) ? f : fallback;
}

static void ai_do_edit_copy(control m)
{
    HWND f = ai_focused_edit(g_hhist);
    if (f) SendMessage(f, WM_COPY, 0, 0);
}

static void ai_do_edit_paste(control m)
{
    if (!g_hinput) return;
    SetFocus(g_hinput);
    SendMessage(g_hinput, WM_PASTE, 0, 0);
}

static void ai_do_edit_selectall(control m)
{
    HWND f = ai_focused_edit(g_hinput);
    if (f) SendMessage(f, EM_SETSEL, 0, -1);
}

static void ai_do_console(control m)
{
    if (RConsole) show(RConsole);
}

static void ai_do_clear(control c)
{
    if (g_busy) { ai_set_status("Stop the answer first."); return; }
    conv_clear();
    ai_drop_pictures();
    g_ntrpics = 0;
    db_free(&g_reply);
    g_reply_open = 0;
    edit_clear(g_hhist);
    tr_block(g_hhist, AI_WELCOME, TF_NOTE);
    ai_set_status("New conversation.");
}

/* --- layout and construction --------------------------------------- */

#define AI_PAD       8
#define AI_STATUS_H 18
#define AI_BTN_H    26
#define AI_BTN_W    96
#define AI_INPUT_H  84

static void ai_layout(window w, rect r)
{
    if (r.width < 260) r.width = 260;
    if (r.height < 240) r.height = 240;

    int x = AI_PAD, ww = r.width - 2 * AI_PAD;
    int y = AI_PAD;

    if (g_status) resize(g_status, rect(x, y, ww, AI_STATUS_H));
    y += AI_STATUS_H + 4;

    int bottom = r.height - AI_PAD - AI_BTN_H;
    int inputy = bottom - 4 - AI_INPUT_H;
    /* The "Attached picture" line, above the question box, when there is one. */
    int attach = (g_strip && g_npimg) ? aiimg_strip_height() + 2 : 0;
    int histh  = inputy - 4 - attach - y;
    if (histh < 60) histh = 60;

    /* The transcript and the strip are plain child windows: GraphApp's
       resize() is this same MoveWindow for its own controls. */
    if (g_hhist) MoveWindow(g_hhist, x, y, ww, histh, TRUE);
    if (attach)  MoveWindow(g_strip, x, inputy - attach, ww, aiimg_strip_height(), TRUE);
    if (g_input) resize(g_input, rect(x, inputy, ww, AI_INPUT_H));

    int bx = x;
    control bs[5] = { g_bsend, g_bstop, g_bcopy, g_beditor, g_bclear };
    for (int i = 0; i < 5; i++) {
	if (!bs[i]) continue;
	resize(bs[i], rect(bx, bottom, AI_BTN_W, AI_BTN_H));
	bx += AI_BTN_W + 4;
    }
}

static void ai_resize(window w, rect r)
{
    ai_layout(w, r);
}

/* The transcript is msftedit's RichEdit (RICHEDIT50W), not GraphApp's
   RichEdit20W: only the newer one shows pictures given as RTF.  GraphApp
   has no constructor for it, so it is a plain child window of the panel,
   placed by ai_layout. The application key filter handles the assistant
   shortcut before dispatch. ai_box_proc routes Ctrl+V to the question box;
   copy and select all are RichEdit's. */
#define AI_TRANSCRIPT_CLASS L"RICHEDIT50W"

static HWND ai_new_transcript(HWND parent)
{
    LoadLibraryW(L"msftedit.dll");
    return CreateWindowExW(WS_EX_CLIENTEDGE, AI_TRANSCRIPT_CLASS, L"",
			   WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP |
			   ES_MULTILINE | ES_AUTOVSCROLL | ES_NOHIDESEL,
			   0, 0, 10, 10, parent, NULL, GetModuleHandleW(NULL), NULL);
}

/* GraphApp subclasses every control with an ANSI window procedure, and
   Windows passes text through it in a buffer of two bytes per character.
   UTF-8 needs three for a character like \u2264 or \u4e2d and four for an
   emoji, so typed text and text set from outside came out cut short.
   This Unicode procedure on top sends characters and text straight to
   RichEdit's own (Unicode) window procedure; keys, focus and everything
   else still pass through GraphApp, so its menu shortcuts keep working. */
static WNDPROC g_re_proc = NULL;      /* the question box's RichEdit class procedure */
static WNDPROC g_prev_hist = NULL, g_prev_input = NULL;

static LRESULT CALLBACK ai_box_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    WNDPROC prev = (h == g_hinput) ? g_prev_input : g_prev_hist;
    /* RichEdit itself: under GraphApp's subclass for the question box; the
       transcript has no subclass but this one. */
    WNDPROC re = (h == g_hinput) ? g_re_proc : g_prev_hist;
    switch (m) {
    case WM_SETCURSOR:
	if (h == g_hhist && LOWORD(l) == HTCLIENT) {
	    POINT p;
	    GetCursorPos(&p);
	    ScreenToClient(h, &p);
	    if (ai_picture_at(p.x, p.y) >= 0) {
		SetCursor(LoadCursor(NULL, IDC_HAND));
		return TRUE;
	    }
	}
	break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
	if (h == g_hhist) g_tr_mouse = 1;   /* a selection may be starting */
	break;
    case WM_LBUTTONUP:
	if (h == g_hhist) {
	    int i = ai_picture_at((short) LOWORD(l), (short) HIWORD(l));
	    LRESULT r = CallWindowProcW(prev, h, m, w, l);
	    g_tr_mouse = 0;
	    ai_hold_check();                  /* what streamed meanwhile goes in */
	    if (i >= 0) ai_open_transcript_picture(i);
	    return r;
	}
	break;
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP: {
	/* RGui's message loop is ANSI (PeekMessageA), and the characters
	   TranslateMessage has just posted for this key would pass through
	   the code page when it takes them: a character of more than two
	   bytes of UTF-8 would arrive as '?'.  Take them off the queue now,
	   as UTF-16 (an emoji as its two halves), and deliver them here. */
	LRESULT r = 0;
	int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
	int alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
	if (h == g_hhist && m == WM_KEYDOWN && ctrl && !alt && w == 'V') {
	    ai_do_edit_paste(NULL);     /* into the question box */
	} else if (h == g_hinput && m == WM_KEYDOWN &&
	    ((w == VK_INSERT && !ctrl && (GetKeyState(VK_SHIFT) & 0x8000)) ||
	     (w == 'V' && ctrl && !(GetKeyState(VK_MENU) & 0x8000))))
	    in_paste(h);                   /* not RichEdit's rich paste */
	else
	    r = CallWindowProcW(prev, h, m, w, l);
	MSG c;
	while (PeekMessageW(&c, h, WM_CHAR, WM_CHAR, PM_REMOVE))
	    ai_box_proc(h, WM_CHAR, c.wParam, c.lParam);
	return r;
    }
    case WM_PASTE:
	if (h == g_hinput) {
	    in_paste(h);
	    return 0;
	}
	break;
    case WM_CHAR:
	/* Ctrl+Enter sends.  Plain Enter makes a new line, so multi-line
	   questions and pasted code still work. */
	if (h == g_hinput &&
	    (w == 10 || (w == 13 && (GetKeyState(VK_CONTROL) & 0x8000)))) {
	    ai_do_send(NULL);
	    return 0;
	}
	if (h == g_hinput) in_before_char(h, (wchar_t) w);
	if (re) return CallWindowProcW(re, h, m, w, l);
	break;
    case WM_SETTEXT:
    case EM_REPLACESEL:
	if (re) {
	    LRESULT r = CallWindowProcW(re, h, m, w, l);
	    if (h == g_hinput) in_refont_all(h);
	    return r;
	}
	break;
    case WM_UNICHAR:
    case WM_IME_CHAR:
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
	if (re) return CallWindowProcW(re, h, m, w, l);
	break;
    }
    return CallWindowProcW(prev, h, m, w, l);
}

static PkgMenuItems g_pmenu = NULL;
static HelpMenuItems g_hmenu = NULL;

/* Called as a menu is opened: grey out what does not apply, as the
   console and the script editor do. */
static void ai_menu_act(control m)
{
    if (g_hmenu) helpmenuact(g_hmenu);
    if (g_pmenu) pkgmenuact(g_pmenu);
}

static void ai_hide_panel(control c)
{
    if (g_panel) hide(g_panel);
}


static int ai_create(void)
{
    int w = 620, h = 560, x = 40, y = 40;

#ifdef USE_MDI
    if (ismdi()) {
	RECT *pR = RgetMDIsize();
	if (pR->right  > w + 60) x = pR->right - w - 20;
	if (pR->bottom > h + 60) y = 20;
	else if (pR->bottom > 320) h = pR->bottom - 40;
    } else
#endif
    {
	x = devicewidth(NULL) - w - 60;
	if (x < 20) x = 20;
	y = 40;
    }

    long flags = StandardWindow | Menubar;
#ifdef USE_MDI
    if (ismdi()) flags |= Document;
#endif
    g_panel = newwindow("R AI assistant", rect(x, y, w, h), flags);
    if (!g_panel) return 0;

    addto(g_panel);
    gsetcursor(g_panel, ArrowCursor);

    g_status = newlabel("Ready.", rect(0, 0, 10, AI_STATUS_H), AlignLeft);
    HWND hpanel = (HWND) getHandle(g_panel);
    g_hhist  = ai_new_transcript(hpanel);
    g_strip  = aiimg_strip_new(hpanel, ai_strip_click);
    g_input  = newrichtextarea("", rect(0, 0, 10, 10));
    g_bsend    = newbutton("Send",       rect(0, 0, AI_BTN_W, AI_BTN_H), ai_do_send);
    g_bstop    = newbutton("Stop",       rect(0, 0, AI_BTN_W, AI_BTN_H), ai_do_stop);
    g_bcopy    = newbutton("Copy code",  rect(0, 0, AI_BTN_W, AI_BTN_H), ai_do_copy);
    g_beditor  = newbutton("To editor",  rect(0, 0, AI_BTN_W, AI_BTN_H), ai_do_editor);
    g_bclear   = newbutton("New chat",   rect(0, 0, AI_BTN_W, AI_BTN_H), ai_do_clear);

    if (!g_status || !g_hhist || !g_strip || !g_input || !g_bsend || !g_bstop ||
	!g_bcopy || !g_beditor || !g_bclear) {
	if (g_hhist) DestroyWindow(g_hhist);
	if (g_strip) DestroyWindow(g_strip);
	g_hhist = g_strip = NULL;
	del(g_panel);
	g_panel = NULL;
	return 0;
    }

    g_hinput = (HWND) getHandle(g_input);

    if (g_hhist) re_setup(g_hhist);
    if (g_hinput) in_setup(g_hinput);
    if (g_hhist) SendMessage(g_hhist, EM_SETREADONLY, TRUE, 0);

    /* A sunken edge, as RGui's other boxes have: RichEdit draws none of
       its own, and white on white the question box was invisible. */
    {
	HWND h = g_hinput;              /* the transcript has its edge already */
	SetWindowLongPtrW(h, GWL_EXSTYLE,
			  GetWindowLongPtrW(h, GWL_EXSTYLE) | WS_EX_CLIENTEDGE);
	SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
		     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    g_prev_hist = (WNDPROC) SetWindowLongPtrW(g_hhist, GWLP_WNDPROC,
					       (LONG_PTR) ai_box_proc);
    if (g_hinput) {
	g_re_proc = (WNDPROC) GetClassLongPtrW(g_hinput, GCLP_WNDPROC);
	g_prev_input = (WNDPROC) SetWindowLongPtrW(g_hinput, GWLP_WNDPROC,
						    (LONG_PTR) ai_box_proc);
    }

    /* The same shape of menu bar and toolbar as the console, so RGui's
       top bar stays familiar while the panel is the active window.
       The assistant shortcut works independently of these menus. */
#ifdef USE_MDI
    if (ismdi() && (RguiMDI & RW_TOOLBAR)) {
	int btsize = 24;
	rect r = rect(2, 2, btsize, btsize);
	control tb, bt;
	addto(g_panel);
	tb = newtoolbar(btsize + 4);
	if (tb) {
	    addto(tb);
	    if ((bt = newtoolbutton(open_image, r, menueditoropen)))
		addtooltip(bt, G_("Open script"));
	    r.x += btsize + 6;
	    if ((bt = newtoolbutton(copy_image, r, ai_do_edit_copy)))
		addtooltip(bt, G_("Copy"));
	    r.x += btsize + 1;
	    if ((bt = newtoolbutton(paste_image, r, ai_do_edit_paste)))
		addtooltip(bt, G_("Paste"));
	    r.x += btsize + 6;
	    if ((bt = newtoolbutton(stop_image, r, ai_do_stop)))
		addtooltip(bt, G_("Stop the answer or the download"));
	    r.x += btsize + 6;
	    if ((bt = newtoolbutton(console_image, r, ai_do_console)))
		addtooltip(bt, G_("Return focus to Console"));
	}
    }
#endif
    addto(g_panel);
    newmenubar(ai_menu_act);
    newmenu(G_("File"));
    newmenuitem(G_("New script"), 0, menueditornew);
    newmenuitem(G_("Open script..."), 0, menueditoropen);
    newmenu(G_("Edit"));
    newmenuitem(G_("Copy"), 'C', ai_do_edit_copy);
    newmenuitem(G_("Paste"), 'V', ai_do_edit_paste);
    newmenuitem(G_("Select all"), 'A', ai_do_edit_selectall);
    newmenuitem("-", 0, NULL);
    newmenuitem(G_("Copy code"), 0, ai_do_copy);
    newmenuitem(G_("Open code in script editor"), 0, ai_do_editor);
    newmenuitem("-", 0, NULL);
    newmenuitem(G_("New chat"), 0, ai_do_clear);
    newmenuitem("-", 0, NULL);
    newmenuitem(G_("GUI preferences..."), 0, menuconfig);
    newmenu(G_("Attach"));
    newmenuitem(G_("Last error from the console"), 0, ai_do_attach_error);
    newmenuitem(G_("Current script"), 0, ai_do_attach_script);
    newmenuitem(G_("Recent console output"), 0, ai_do_attach_console);
    newmenuitem("-", 0, NULL);
    newmenuitem(G_("Current plot"), 0, ai_do_attach_plot);
    newmenuitem(G_("Picture file..."), 0, ai_do_attach_file);
    newmenuitem(G_("Picture from the clipboard"), 0, ai_do_attach_clip);
    newmenuitem(G_("Remove pictures"), 0, ai_do_attach_remove);
    newmenu(G_("Misc"));
    newmenuitem(G_("Stop the answer or the download"), 0, ai_do_stop);
    g_pmenu = (PkgMenuItems) malloc(sizeof(struct structPkgMenuItems));
    if (g_pmenu) RguiPackageMenu(g_pmenu);
#ifdef USE_MDI
    if (ismdi()) newmdimenu();
#endif
    {
	menu hm = newmenu(G_("Help"));
	g_hmenu = (HelpMenuItems) malloc(sizeof(struct structHelpMenuItems));
	if (hm && g_hmenu) RguiCommonHelp(hm, g_hmenu);
    }

    setresize(g_panel, ai_resize);
    /* Closing hides: the transcript has to survive so that reopening
       restores the conversation. */
    setclose(g_panel, ai_hide_panel);

    ai_layout(g_panel, getrect(g_panel));
    tr_block(g_hhist, AI_WELCOME, TF_NOTE);
    ai_set_busy(0);
    return 1;
}

/* Warm the model up in the background so the first question is not the
   one that pays for loading it. */
static unsigned __stdcall ai_warmup(void *unused)
{
    char err[1024];
    err[0] = '\0';
    if (ai_server_health() == 200) {
	w_status("Ready.");
	return 0;
    }
    w_status("Starting the local model...");
    if (!ai_server_start(err, sizeof err)) { w_status("%s", err); return 0; }
    if (w_wait_ready()) w_status("Ready.");
    return 0;
}

void aichat_toggle(void)
{
    ai_load_config();
    if (!CFG.enabled) {
	R_ShowMessage("The AI assistant is disabled in R_HOME\\etc\\Rai.conf.");
	return;
    }
    if (!g_cs_up) {
	InitializeCriticalSection(&g_cs);
	g_cs_up = 1;
	db_init(&g_pending);
    }
    if (!g_srv_cs_up) {
	InitializeCriticalSection(&g_srv_cs);
	g_srv_cs_up = 1;
    }
    if (!ai_make_msgwin()) {
	R_ShowMessage("Could not create the assistant's message window.");
	return;
    }

    if (!g_panel) {
	if (!ai_create()) {
	    R_ShowMessage("Could not create the assistant window.");
	    return;
	}
	show(g_panel);
	if (g_input) { addto(g_panel); show(g_input); }
	if (!ai_offer_download(0) && CFG.autostart && !g_downloading)
	    ai_start_warmup();
	return;
    }

    HWND hw = (HWND) getHandle(g_panel);
    if (hw && IsWindowVisible(hw))
	hide(g_panel);
    else {
	show(g_panel);
	ai_layout(g_panel, getrect(g_panel));
    }
}

void aichat_shutdown(void)
{
    if (g_busy) ai_stop_generation();
    if (g_worker) {
	WaitForSingleObject(g_worker, 3000);
	CloseHandle(g_worker);
	g_worker = NULL;
    }
    ai_server_stop();
    aiimg_shutdown();
    if (g_wsa_up) { WSACleanup(); g_wsa_up = 0; }
}
