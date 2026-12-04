/* cdjot - djot to HTML converter
 * No dependencies beyond libc.
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cdjot.h"

#define LEN(x) (sizeof(x)/sizeof(x[0]))

/* A growable byte buffer. Zero-initialize, append, then free b.s. The
 * block parsers collect their content into one of these and hand it to
 * process(); buf_end() NUL-terminates without counting the terminator,
 * so b.s and b.len stay a usable range. */
struct buf { char *s; int len, cap; };

/* Grow a typed array to hold n+1 elements */
#define GROWA(arr,n,cap) do { if ((n) >= (cap)) { \
	(cap) = (cap) ? (cap) * 2 : 16; \
	(arr) = realloc((arr), (cap) * sizeof(*(arr))); \
	if (!(arr)) die("malloc"); } } while(0)

static int dotable(const char *b, const char *e, int n);
static int dodeflist(const char *b, const char *e, int n);
static int dodiv(const char *b, const char *e, int n);
static int doattr(const char *b, const char *e, int n);
static int dorefdef(const char *b, const char *e, int n);
static int doheading(const char *b, const char *e, int n);
static int doblockquote(const char *b, const char *e, int n);
static int docodefence(const char *b, const char *e, int n);
static int dothematicbreak(const char *b, const char *e, int n);
static int dolist(const char *b, const char *e, int n);
static int opens_block(const char *p, const char *e);
/* lazy_line's state. start: where the line last fed opens a block past
 * its container openers, or NULL when it opens none; fn: the footnote
 * definition among those openers, if any. */
struct lazy {
	int st, level, nq, col; char fch; int flen; long done;
	const char *start, *fn;
};
static void lazy_line(struct lazy *z, const char *p, const char *le);
static int doparagraph(const char *b, const char *e, int n);
static int doinlineattr(const char *b, const char *e);
static int dolinebreak(const char *b, const char *e, int n);
static int dosurround(const char *b, const char *e, int n);
static int docode(const char *b, const char *e, int n);
static int dolink(const char *b, const char *e, int n);
static int doautolink(const char *b, const char *e, int n);
static int doquote(const char *b, const char *e, int n);
static int doreplace(const char *b, const char *e, int n);
static void process(const char *b, const char *e, int newblock);
static void hprint(const char *b, const char *e);
static void clear_pending(void);
static int has_pending(void);
static void attr_emit(const char *a);
static void emit_pending(void);

/* Converter state — global for simplicity (smu-style). Not thread-safe;
 * reset at the start of each cdjot_convert() call. */
static struct {
	char *norm; int normlen;
	const char *url; int urllen;
	char *attrs;
} *refs;
static int nrefs, cap_refs;

/* Footnote labels are owned (malloc'd) because they can be added during
 * inline processing from temporary recursion buffers (e.g. a list item's
 * collection buffer that gets freed when the parent dolist returns). The
 * conversion may still reference the same label later, so we copy. */
static struct {
	char *label; int labellen;
	char *content; int contentlen;
	int used;
	int num; /* sequential number assigned on first reference */
} *footnotes;
static int nfootnotes, cap_fn;
static int footnote_counter;

static int sections[6], nsections;
static int in_container;
static int tight;

/* Scan state belonging to one process() call: the base pointer the inline
 * parsers measure from, plus three caches that keep pathological inputs
 * from going quadratic. process() recurses, so each call saves the
 * enclosing struct, starts from zero, and restores on the way out.
 *
 * nc_*      doreplace's `{X` scan: in [nc_b, nc_eol) no `}` occurs before
 *           the next `\n` or e, so `{{{{{...` does not rescan per `{`.
 * q_nc_*    doquote's closer scan, indexed 0 for `"` and 1 for `'`: in
 *           [q_nc_b, q_nc_e) no delimiter of that kind can close, so an
 *           opener there is unmatched without scanning. Keeps
 *           `'a 'a 'a ...` from walking to e per opener.
 * s_nc_*    the same for dosurround's single-delimiter scan, indexed by
 *           the delimiter's position in DELIMS.
 * bm_*      bracket-match table: bm_match[i] is the offset of the `]`
 *           matching the `[` at bm_base+i under depth-0 escape-aware
 *           matching, or -1. Replaces dolink's per-`[` depth walk, which
 *           makes `[[[[...[](` quadratic. The array is owned by the call. */
static struct scan {
	const char *base;
	const char *nc_e, *nc_b, *nc_eol;
	const char *q_nc_e[2], *q_nc_b[2];
	const char *s_nc_e[7], *s_nc_b[7];
	const char *bm_base, *bm_end;
	long *bm_match, bm_cap;
	int txt_at;	/* obuf offset where the current text run began */
} sc;
static long *bm_stack;
static long bm_stack_cap;

/* Single growable output buffer. All emit goes here, then a single fwrite at
 * the end of cdjot_convert. Avoids stdio per-call overhead and chunked write
 * syscalls. */
static char *obuf;
static int olen, ocap;

static char *pending_attrs;
static int cap_pattr;

/* where the inline content of the paragraph being processed begins */
static const char *para_start;

/* Rendering only for inline_text: each inline emits what djot.js counts
 * as its text, and nothing leaves a trace in the converter's state. */
static int textmode;

/* count: whether the id is taken; next: the suffix to try first when it
 * is the base of an automatic one, as every one below is taken */
struct id_entry { char *key; int count, next; };
static struct id_entry *id_ht; /* heading ID hash table */
static int id_ht_sz, id_ht_cnt;

static void
die(const char *msg)
{
	fprintf(stderr, "cdjot: %s\n", msg);
	exit(1);
}

/* Out-of-line slow path, like obuf_grow's. The first allocation is a
 * whole BUFSIZ because these buffers collect a block's text: the macros
 * this replaced grew in BUFSIZ chunks, so one malloc held almost any
 * block, and doubling up from nothing reallocated a dozen times instead. */
static void
buf_grow(struct buf *b, int need)
{
	int nc = b->cap ? b->cap : BUFSIZ;

	while (nc < b->len + need) nc *= 2;
	b->cap = nc;
	b->s = realloc(b->s, b->cap);
	if (!b->s) die("malloc");
}

static inline void
buf_add(struct buf *b, const char *s, int n)
{
	if (n <= 0) return;
	if (b->len + n > b->cap) buf_grow(b, n);
	memcpy(b->s + b->len, s, n);
	b->len += n;
}

static inline void
buf_addc(struct buf *b, char c)
{
	if (b->len + 1 > b->cap) buf_grow(b, 1);
	b->s[b->len++] = c;
}

/* NUL-terminate; the terminator is not counted in len */
static void
buf_end(struct buf *b)
{
	if (b->len + 1 > b->cap) buf_grow(b, 1);
	b->s[b->len] = '\0';
}

static void
obuf_grow(int need)
{
	int nc = ocap ? ocap : 4096;
	while (nc < olen + need) nc *= 2;
	obuf = realloc(obuf, nc);
	if (!obuf) die("malloc");
	ocap = nc;
}

static inline void
oputc(char c)
{
	if (olen + 1 > ocap) obuf_grow(1);
	obuf[olen++] = c;
}

static inline void
owrite(const char *s, int len)
{
	if (olen + len > ocap) obuf_grow(len);
	memcpy(obuf + olen, s, len);
	olen += len;
}

static inline void
oputs(const char *s)
{
	owrite(s, strlen(s));
}

static void
oprintf(const char *fmt, ...)
{
	va_list ap;
	int n, avail;
	va_start(ap, fmt);
	avail = ocap - olen;
	n = vsnprintf(obuf + olen, avail > 0 ? avail : 0, fmt, ap);
	va_end(ap);
	if (n < 0) die("vsnprintf");
	if (n >= avail) {
		obuf_grow(n + 1);
		va_start(ap, fmt);
		vsnprintf(obuf + olen, ocap - olen, fmt, ap);
		va_end(ap);
	}
	olen += n;
}

/* ensure *buf has room for at least `need` bytes.
 * *buf may be NULL (realloc handles it); caller must NUL-terminate after use. */
static void
pensure(char **buf, int *cap, int need)
{
	if (need > *cap) {
		*cap = need * 2;
		*buf = realloc(*buf, *cap);
		if (!*buf) die("malloc");
	}
}

static void
build_bracket_match(const char *b, const char *e)
{
	long n, i, top;
	if (sc.bm_base == b && sc.bm_end == e) return;
	n = e - b;
	if (n + 1 > sc.bm_cap) {
		sc.bm_cap = n + 64;
		sc.bm_match = realloc(sc.bm_match, sc.bm_cap * sizeof(*sc.bm_match));
		if (!sc.bm_match) die("malloc");
	}
	if (n + 1 > bm_stack_cap) {
		bm_stack_cap = n + 64;
		bm_stack = realloc(bm_stack, bm_stack_cap * sizeof(*bm_stack));
		if (!bm_stack) die("malloc");
	}
	top = 0;
	for (i = 0; i < n; i++) sc.bm_match[i] = -1;
	for (i = 0; i < n; i++) {
		if (b[i] == '\\' && i + 1 < n) { i++; continue; }
		if (b[i] == '[') {
			bm_stack[top++] = i;
		} else if (b[i] == ']' && top > 0) {
			long j = bm_stack[--top];
			sc.bm_match[j] = i;
		}
	}
	sc.bm_base = b;
	sc.bm_end = e;
}

/* HTML-escape [b, e). Inside a quoted attribute `"` has to go as well,
 * or it closes the attribute early; body text leaves it alone, as
 * djot.js does. hprint is the body-text form, aprint the attribute one. */
static void
escape(const char *b, const char *e, int inattr)
{
	for (; b < e; b++) {
		if (*b == '&')                oputs("&amp;");
		else if (*b == '<')           oputs("&lt;");
		else if (*b == '>')           oputs("&gt;");
		else if (*b == '"' && inattr) oputs("&quot;");
		else                          oputc(*b);
	}
}

static void
hprint(const char *b, const char *e)
{
	escape(b, e, 0);
}

static void
aprint(const char *b, const char *e)
{
	escape(b, e, 1);
}

static const char *
eol(const char *p, const char *e)
{
	const char *nl = memchr(p, '\n', e - p);
	return nl ? nl + 1 : e;
}

static int
isblankline(const char *p, const char *e)
{
	for (; p < e; p++)
		if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
			return 0;
	return 1;
}

static int
leadc(const char *p, const char *e, char ch)
{
	int n = 0;
	while (p + n < e && p[n] == ch) n++;
	return n;
}

static int
spaces(const char *p, const char *e)
{
	return leadc(p, e, ' ');
}

/* p points at the opening backtick run of a verbatim span. Return the
 * position just past the matching closing run, or NULL if unclosed. A
 * run of a different length does not close the span, so whole runs are
 * skipped: in `` `a``b|c` `` the span reaches the final backtick, which
 * is what keeps the `|` out of a table's cell scan. */
static const char *
skip_code_span(const char *p, const char *e)
{
	int cnt = leadc(p, e, '`'), run;

	for (p += cnt; p < e; p += run) {
		if (*p != '`') { run = 1; continue; }
		run = leadc(p, e, '`');
		if (run == cnt) return p + run;
	}
	return NULL;
}

static int
isasciipunct(int c)
{
	return (c >= 0x21 && c <= 0x2f) || (c >= 0x3a && c <= 0x40)
	    || (c >= 0x5b && c <= 0x60) || (c >= 0x7b && c <= 0x7e);
}

static int
isws(int c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0;
}

static const char *
trim_end(const char *b, const char *e)
{
	while (e > b && isws(e[-1])) e--;
	return e;
}

static const char *
skip_blanks(const char *p, const char *e)
{
	while (p < e && isblankline(p, eol(p, e)))
		p = eol(p, e);
	return p;
}

/* Normalize a label for comparison: collapse whitespace runs to a single
 * space and trim leading/trailing whitespace.
 * Output buffer must hold at least `len` bytes; the result is never
 * longer than the input. Returns the number of bytes written. */
static int
normalize_label(const char *s, int len, char *out)
{
	int i, o = 0, last_was_ws = 1;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (isws(c)) {
			if (!last_was_ws) {
				out[o++] = ' ';
				last_was_ws = 1;
			}
		} else {
			out[o++] = c;
			last_was_ws = 0;
		}
	}
	if (o > 0 && out[o-1] == ' ') o--;
	return o;
}

/* Look a label up in refs[lo, hi). Returns its 1-based index, or 0 when
 * there is no definition; url/urllen, when given, take the destination.
 * Heading auto-refs are registered last, so a lookup over the whole array
 * finds an explicit definition first; prescan passes a range to ask
 * whether one exists at all. */
static int
findref(const char *label, int len, int lo, int hi,
    const char **url, int *urllen)
{
	char stack[1024], *buf = stack, *heap = NULL;
	int nlen, i, found = 0;

	if (len > (int)sizeof(stack)) {
		heap = malloc(len);
		if (!heap) return 0;
		buf = heap;
	}
	nlen = normalize_label(label, len, buf);
	for (i = lo; i < hi; i++)
		if (refs[i].normlen == nlen
		    && !memcmp(refs[i].norm, buf, nlen)) {
			if (url) {
				*url = refs[i].url;
				*urllen = refs[i].urllen;
			}
			found = i + 1;
			break;
		}
	free(heap);
	return found;
}


/* A heading's identifier as djot.js builds one: runs of whitespace and
 * of the punctuation below become one `-`, trimmed from both ends;
 * everything else, non-ASCII included, stays. */
static int
make_slug(const char *b, int len, char *out, int outsz)
{
	const char *s, *se = b + len;
	int hi = 0, gap = 0;

	for (s = b; s < se && hi < outsz - 1; s++) {
		if (isws(*s) || (*s && strchr("][~!@#$%^&*(){}`,.<>\\|=+/?", *s))) {
			gap = hi > 0;
			continue;
		}
		if (gap && hi < outsz - 2)
			out[hi++] = '-';
		gap = 0;
		out[hi++] = *s;
	}
	out[hi] = '\0';
	return hi;
}

static void
close_sections(int level)
{
	while (nsections > 0 && sections[nsections-1] >= level) {
		oputs("</section>\n");
		nsections--;
	}
}

/* Identifier/class/key/unquoted-value chars per djot.js: ASCII alnum
 * plus _ : - (matches the spec's rule for unquoted key=value values). */
#define IS_NAME_CHAR(c) (isalnum((unsigned char)(c)) \
    || (c) == '_' || (c) == ':' || (c) == '-')

/* Attribute lists are a flat run of NUL-terminated name/value pairs in
 * declaration order, closed by an empty name: "id\0x\0class\0y\0\0".
 * djot.js emits attributes in the order they were written, interleaving
 * classes with key=value pairs, so the order has to live in the structure
 * rather than in a fixed emit sequence. Values are stored unescaped and
 * escaped on output. */
enum { ATTR_SET, ATTR_APPEND, ATTR_PREPEND };

/* size of a in bytes, including the closing empty name */
static int
attrs_size(const char *a)
{
	const char *p = a;
	while (*p) {
		p += strlen(p) + 1;
		p += strlen(p) + 1;
	}
	return p - a + 1;
}

/* value of name, or NULL if absent */
static char *
attr_find(const char *a, const char *name)
{
	const char *p = a;
	while (p && *p) {
		const char *v = p + strlen(p) + 1;
		if (!strcmp(p, name)) return (char *)v;
		p = v + strlen(v) + 1;
	}
	return NULL;
}

/* Store name=val. An existing name keeps its position: ATTR_SET replaces
 * the value, ATTR_APPEND/ATTR_PREPEND join to it with a space (class
 * lists accumulate). A new name goes on the end. */
static void
attr_put(char **a, int *cap, const char *name, const char *val, int mode)
{
	int nlen = strlen(name), vlen = strlen(val);
	int size = attrs_size(*a);
	char *old = attr_find(*a, name);

	if (!old) {
		char *p;
		pensure(a, cap, size + nlen + 1 + vlen + 1);
		p = *a + size - 1;	/* the closing empty name */
		memcpy(p, name, nlen + 1);
		p += nlen + 1;
		memcpy(p, val, vlen + 1);
		p[vlen + 1] = '\0';
		return;
	}
	{
		int off = old - *a;
		int olen = strlen(old);
		int newlen = (mode == ATTR_SET) ? vlen : olen + 1 + vlen;
		int tail = size - (off + olen + 1);
		pensure(a, cap, size + newlen - olen);
		old = *a + off;
		memmove(old + newlen + 1, old + olen + 1, tail);
		if (mode == ATTR_APPEND) {
			old[olen] = ' ';
			memcpy(old + olen + 1, val, vlen);
		} else if (mode == ATTR_PREPEND) {
			memmove(old + vlen + 1, old, olen);
			memcpy(old, val, vlen);
			old[vlen] = ' ';
		} else {
			memcpy(old, val, vlen);
		}
		old[newlen] = '\0';
	}
}

/* fold src into a, following the same last-value-wins / classes-accumulate
 * rules that apply within a single {...} spec */
static void
attr_merge(char **a, int *cap, const char *src)
{
	const char *p = src;
	while (p && *p) {
		const char *v = p + strlen(p) + 1;
		attr_put(a, cap, p, v,
		    strcmp(p, "class") ? ATTR_SET : ATTR_APPEND);
		p = v + strlen(v) + 1;
	}
}

/* Parse the content between { and }. On success *outp is an attribute
 * list (possibly empty, e.g. for a lone comment) that the caller frees;
 * on a syntax error *outp is NULL. Returns whether any attrs were found. */
static int
parse_attrs(const char *b, const char *e, char **outp)
{
	const char *p = b;
	int len = e - b;
	int cap = 16;
	char *out = malloc(cap);
	char *name = malloc(len + 1);
	char *val = malloc(len + 1);

	if (!out || !name || !val) die("malloc");
	out[0] = '\0';

	while (p < e) {
		int n = 0;
		while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
		if (p >= e) break;
		if (*p == '#' || *p == '.') {
			int isid = (*p == '#');
			p++;
			while (p < e && *p != ' ' && *p != '\t' && *p != '\n'
			    && *p != '}') {
				if (!IS_NAME_CHAR(*p)) goto fail;
				val[n++] = *p;
				p++;
			}
			val[n] = '\0';
			if (n > 0)
				attr_put(&out, &cap, isid ? "id" : "class",
				    val, isid ? ATTR_SET : ATTR_APPEND);
		} else if (*p == '%') {
			/* comment: skip to next % or end */
			p++;
			while (p < e && *p != '%') p++;
			if (p < e) p++; /* skip closing % */
		} else if (isalpha((unsigned char)*p)) {
			/* key=val */
			int kn = 0;
			while (p < e && *p != '=' && *p != ' ' && *p != '}') {
				if (!IS_NAME_CHAR(*p)) goto fail;
				name[kn++] = *p;
				p++;
			}
			name[kn] = '\0';
			if (p >= e || *p != '=') goto fail; /* bare key */
			p++;
			if (p < e && *p == '"') {
				p++;
				/* a run of spaces and newlines becomes one
				 * space; a line's indentation goes too */
				while (p < e && *p != '"') {
					if (*p == ' ' || *p == '\n' || *p == '\r') {
						if (!n || val[n-1] != ' ')
							val[n++] = ' ';
						if (*p++ == '\n')
							while (p < e && (*p == ' ' || *p == '\t'))
								p++;
						continue;
					}
					if (*p == '\\' && p + 1 < e && isasciipunct(p[1])) p++;
					if (*p) val[n++] = *p;
					p++;
				}
				if (p < e) p++;
			} else {
				/* unquoted values are restricted; quoted ones aren't */
				while (p < e && *p != ' ' && *p != '}') {
					if (!IS_NAME_CHAR(*p)) goto fail;
					val[n++] = *p;
					p++;
				}
				if (n == 0) goto fail; /* key= with no value */
			}
			val[n] = '\0';
			attr_put(&out, &cap, name, val, ATTR_SET);
		} else {
			goto fail;
		}
	}
	free(name); free(val);
	*outp = out;
	return out[0] != '\0';
fail:
	free(out); free(name); free(val);
	*outp = NULL;
	return 0;
}

static void
oputs_attr(const char *s)
{
	escape(s, s + strlen(s), 1);
}

/* Emit every attribute but skip, which may be NULL. Headings emit their
 * id separately: it goes on the enclosing <section>, or is prepended to
 * the tag when it was auto-generated. */
static void id_take(const char *id);

static void
attr_emit_except(const char *a, const char *skip)
{
	const char *p = a;
	while (p && *p) {
		const char *v = p + strlen(p) + 1;
		/* an explicit id is never renamed, but an automatic one
		 * made later steers clear of it */
		if (!textmode && !strcmp(p, "id"))
			id_take(v);
		if (!skip || strcmp(p, skip)) {
			oputc(' ');
			oputs(p);
			oputs("=\"");
			oputs_attr(v);
			oputc('"');
		}
		p = v + strlen(v) + 1;
	}
}

static void
attr_emit(const char *a)
{
	attr_emit_except(a, NULL);
}

/* p at '{': the end of the attribute block opening there, just past
 * its '}', or NULL if none does. This is djot.js's attributes.ts state
 * machine, which fails at the first character that cannot continue the
 * block -- so trying every '{' costs no rescan to some distant '}'. A
 * comment runs to '%' or ends the block at '}'; a quoted value runs to
 * '"', newlines and all. *fail says whether a character ruled the
 * block out, as opposed to e coming before its '}'. */
static const char *
attrs_run(const char *p, const char *e, int *fail)
{
	enum { SCAN, ID, CLASS, KEY, VALUE, BARE, QUOTED, COMMENT } st = SCAN;

	for (p++; p < e; p++) {
		int c = (unsigned char)*p;
		int space = c == ' ' || c == '\t' || c == '\n' || c == '\r';

		switch (st) {
		case SCAN:
			if (c == '}') return p + 1;
			if (space) break;
			if (c == '#') st = ID;
			else if (c == '.') st = CLASS;
			else if (c == '%') st = COMMENT;
			else if (IS_NAME_CHAR(c)) st = KEY;
			else { *fail = 1; return NULL; }
			break;
		case ID:
		case CLASS:
		case BARE:
			if (c == '}') return p + 1;
			if (space) st = SCAN;
			else if (!IS_NAME_CHAR(c)) { *fail = 1; return NULL; }
			break;
		case KEY:
			if (c == '=') st = VALUE;
			else if (!IS_NAME_CHAR(c)) { *fail = 1; return NULL; }
			break;
		case VALUE:
			if (c == '"') st = QUOTED;
			else if (IS_NAME_CHAR(c)) st = BARE;
			else { *fail = 1; return NULL; }
			break;
		case QUOTED:
			if (c == '\\' && p + 1 < e) p++;
			else if (c == '"') st = SCAN;
			break;
		case COMMENT:
			if (c == '}') return p + 1;
			if (c == '%') st = SCAN;
			break;
		}
	}
	*fail = 0;
	return NULL;
}

static const char *
attrs_end(const char *p, const char *e)
{
	int fail;

	return attrs_run(p, e, &fail);
}

/* Scan for trailing inline attrs {…} starting at p. Returns pointer
 * past the last '}' if found, or p if not; *sa is then the attribute
 * list, which is empty for {} or a lone comment. Blocks written back to
 * back merge, as in _a_{.c}{.d}. */
static const char *
scan_inline_attrs(const char *p, const char *e, char **sa)
{
	const char *ae;
	char *more;
	int cap = 0;

	*sa = NULL;
	while (p < e && *p == '{' && (ae = attrs_end(p, e))) {
		parse_attrs(p + 1, ae - 1, &more);
		if (!more) break;	/* invalid syntax: leave it literal */
		if (!*sa) {
			*sa = more;
			cap = attrs_size(more);
		} else {
			attr_merge(sa, &cap, more);
			free(more);
		}
		p = ae;
	}
	return p;
}

static void
emit_fence_lines(const char *b, const char *e, int indent)
{
	const char *q;
	for (q = b; q < e; ) {
		const char *le = eol(q, e);
		int strip = spaces(q, le);
		if (strip > indent) strip = indent;
		hprint(q + strip, le);
		q = le;
	}
}

static void
emit_code_open(const char *info, const char *infoend)
{
	oputs("<pre");
	emit_pending();
	if (info < infoend) {
		oputs("><code class=\"language-");
		hprint(info, infoend);
		oputs("\">");
	} else {
		oputs("><code>");
	}
}

/* check previous line for {attrs} block */
static void
prev_line_attrs(const char *line, const char *start, char **sa)
{
	const char *prev, *pp, *pe;
	if (line <= start) return;
	prev = line - 1;
	while (prev > start && prev[-1] != '\n') prev--;
	pp = prev;
	while (pp < line && (*pp == ' ' || *pp == '\t')) pp++;
	if (pp >= line || *pp != '{') return;
	pe = pp + 1;
	while (pe < line && *pe != '}') pe++;
	if (pe < line && *pe == '}')
		parse_attrs(pp + 1, pe, sa);
}

/* Find or insert key in id_ht; returns pointer to entry */
static int
id_intern(const char *s)
{
	unsigned h;
	int i;
	/* grow at 50% load */
	if (id_ht_cnt * 2 >= id_ht_sz) {
		int oldsz = id_ht_sz, j;
		struct id_entry *old = id_ht;
		id_ht_sz = oldsz ? oldsz * 2 : 64;
		id_ht = calloc(id_ht_sz, sizeof(*id_ht));
		if (!id_ht) die("malloc");
		for (j = 0; j < oldsz; j++) {
			if (!old[j].key) continue;
			for (h = 0, i = 0; old[j].key[i]; i++)
				h = (h * 16777619u) ^ (unsigned char)old[j].key[i];
			i = h & (id_ht_sz - 1);
			while (id_ht[i].key) i = (i + 1) & (id_ht_sz - 1);
			id_ht[i] = old[j];
		}
		free(old);
	}
	for (h = 0, i = 0; s[i]; i++)
		h = (h * 16777619u) ^ (unsigned char)s[i];
	i = h & (id_ht_sz - 1);
	while (id_ht[i].key) {
		if (strcmp(id_ht[i].key, s) == 0) return i;
		i = (i + 1) & (id_ht_sz - 1);
	}
	{
		char *k = malloc(strlen(s) + 1);
		if (!k) die("malloc");
		id_ht[i].key = strcpy(k, s);
	}
	id_ht[i].count = 0;
	id_ht[i].next = 1;
	id_ht_cnt++;
	return i;
}

/* id_intern may move id_ht, so it runs before id_ht is read */
static int
id_taken(const char *id)
{
	int i = id_intern(id);
	return id_ht[i].count;
}

static void
id_take(const char *id)
{
	int i = id_intern(id);
	id_ht[i].count = 1;
}

/* An automatic identifier, as djot.js's getUniqueIdentifier makes one:
 * id itself, or else the first of id-1, id-2, ... not yet taken; an
 * empty one counts from s-1. */
static void
unique_id(char *id, int sz)
{
	char base[244];	/* with "-N", fits the 256 of an id */
	size_t n;
	int i, b;

	if (id[0] && !id_taken(id)) {
		id_take(id);
		return;
	}
	n = id[0] ? strlen(id) : 1;
	if (n > sizeof base - 1) n = sizeof base - 1;
	memcpy(base, id[0] ? id : "s", n);
	base[n] = '\0';
	b = id_intern(base);
	for (i = id_ht[b].next; ; i++) {
		snprintf(id, sz, "%s-%d", base, i);
		if (!id_taken(id))
			break;
	}
	b = id_intern(base);	/* id_taken may have moved id_ht */
	id_ht[b].next = i + 1;
	id_take(id);
}

static void
clear_pending(void)
{
	pending_attrs[0] = '\0';
}

static int
has_pending(void)
{
	return pending_attrs[0] != '\0';
}

static void
emit_pending(void)
{
	if (has_pending()) {
		attr_emit(pending_attrs);
		clear_pending();
	}
}

/* find next unescaped | that's not inside a backtick span */
static const char *
next_pipe(const char *p, const char *e)
{
	while (p < e) {
		if (*p == '\\' && p + 1 < e) { p += 2; continue; }
		if (*p == '`') {
			p = skip_code_span(p, e);
			if (!p) return NULL;
			continue;
		}
		if (*p == '|') return p;
		if (*p == '\n') return NULL;
		p++;
	}
	return NULL;
}

/* a table row starts with | and ends with a | that delimits a cell:
 * no code span or escape hides it */
static int
is_row(const char *p, const char *le)
{
	const char *q, *last = NULL;

	while (p < le && *p == ' ') p++;
	if (p >= le || *p != '|') return 0;
	for (q = p + 1; (q = next_pipe(q, le)); q++) last = q;
	if (!last) return 0;
	for (q = last + 1; q < le && isws(*q); q++)
		;
	return q >= le;
}

/* check if a line is a separator row (e.g. |:--|---:|) */
static int
is_sep_row(const char *b, const char *e, int **aligns, int *cap_al, int *ncols)
{
	const char *p = b;
	int n = 0;
	if (p >= e || *p != '|') return 0;
	p++;
	/* no leading space allowed after the opening | (djot.js rule) */
	while (p < e && *p != '\n') {
		int left = 0, right = 0;
		if (p < e && *p == ':') { left = 1; p++; }
		if (p >= e || *p != '-') return 0;
		while (p < e && *p == '-') p++;
		if (p < e && *p == ':') { right = 1; p++; }
		while (p < e && *p == ' ') p++;
		GROWA(*aligns, n, *cap_al);
		(*aligns)[n] = left && right ? 3 : left ? 1 : right ? 2 : 0;
		n++;
		if (p >= e || *p != '|') return 0;
		p++;
		/* optional space after | for next cell */
		while (p < e && *p == ' ') p++;
		if (p < e && isws(*p)) break; /* end of line */
	}
	*ncols = n;
	return n > 0;
}

static void
emit_cell(const char *b, const char *ce, int is_header, int align)
{
	const char *tag = is_header ? "th" : "td";
	const char *astyle[] = { "", " style=\"text-align: left;\"",
	    " style=\"text-align: right;\"", " style=\"text-align: center;\"" };
	oprintf("<%s%s>", tag, astyle[align & 3]);
	/* Trim whitespace, but not a space a backslash escapes, which
	 * is a non-breaking space. A backslash left last has no line
	 * end to break, and stays text. */
	while (b < ce && (*b == ' ' || *b == '\t')) b++;
	while (ce > b && (ce[-1] == ' ' || ce[-1] == '\t')) ce--;
	{
		const char *q = ce;
		while (q > b && q[-1] == '\\') q--;
		if ((ce - q) % 2 && *ce == ' ') {
			ce++;
		} else if ((ce - q) % 2) {
			process(b, ce - 1, 0);
			oputc('\\');
			b = ce;
		}
	}
	process(b, ce, 0);
	oprintf("</%s>\n", tag);
}

static int
dotable(const char *b, const char *e, int n)
{
	const char *p, *line, *cap, *rows_end;
	int *aligns = NULL, naligns = 0, cap_al = 0;
	int is_header = 0;

	if (!n || !is_row(b, eol(b, e))) return 0;

	oputs("<table>\n");

	/* scan ahead for a caption: `^` and a space or tab, after the rows
	 * or after blank lines following them. An empty one is dropped. */
	{
		const char *tl = b, *cl;
		while (tl < e && is_row(tl, eol(tl, e)))
			tl = eol(tl, e);
		cap = rows_end = tl;
		for (cl = tl; cl < e && isblankline(cl, eol(cl, e)); cl = eol(cl, e))
			;
		while (cl < e && *cl == ' ') cl++;
		if (cl + 1 < e && *cl == '^' && (cl[1] == ' ' || cl[1] == '\t')) {
			const char *capstart = cl + 1, *capend, *ce;
			while (capstart < e && (*capstart == ' ' || *capstart == '\t'))
				capstart++;
			capend = eol(capstart, e);
			while (capend < e && !isblankline(capend, eol(capend, e)))
				capend = eol(capend, e);
			ce = trim_end(capstart, capend);
			if (ce > capstart) {
				oputs("<caption>");
				process(capstart, ce, 0);
				oputs("</caption>\n");
			}
			cap = capend;
		}
	}

	line = b;
	while (line < rows_end) {
		p = line;
		while (*p == ' ') p++;

		/* check if this line is a separator row */
		{
			int sep_ncols;
			if (is_sep_row(p, eol(p, e), &aligns, &cap_al, &sep_ncols)) {
				naligns = sep_ncols;
				is_header = 0;
				line = eol(line, e);
				continue;
			}
		}

		/* check if NEXT line is a separator row → this row is a header,
		 * and pre-load alignment from that separator */
		{
			const char *nextl = eol(line, e);
			if (nextl < e) {
				const char *np = nextl;
				while (np < e && *np == ' ') np++;
				int sn;
				if (nextl < rows_end && is_sep_row(np, eol(np, e), &aligns, &cap_al, &sn)) {
					is_header = 1;
					naligns = sn;
				}
			}
		}

		/* parse cells */
		oputs("<tr>\n");
		p++; /* skip leading | */
		{
			int col = 0;
			while (p < eol(line, e)) {
				const char *cellstart = p;
				const char *np = next_pipe(p, eol(line, e));
				if (!np) break;
				/* check if this is the trailing | (nothing after it but whitespace/newline) */
				{
					const char *after = np + 1;
					while (after < eol(line, e) && (*after == ' ' || *after == '\t')) after++;
					if (after >= eol(line, e) || *after == '\n') {
						/* trailing pipe — don't emit this as a cell if empty */
						break;
					}
				}
				{
					int al = (col < naligns) ? aligns[col] : 0;
					emit_cell(cellstart, np, is_header, al);
				}
				p = np + 1;
				col++;
			}
			/* last cell: from current position to end-of-line (before trailing |) */
			{
				const char *le = eol(line, e);
				const char *cellend = le;
				if (cellend > p && cellend[-1] == '\n') cellend--;
				while (cellend > p && cellend[-1] == ' ') cellend--;
				if (cellend > p && cellend[-1] == '|') cellend--;
				if (cellend > p || p < le) {
					int al = (col < naligns) ? aligns[col] : 0;
					emit_cell(p, cellend, is_header, al);
				}
			}
		}
		oputs("</tr>\n");
		is_header = 0;
		line = eol(line, e);
	}

	/* advance past caption if we emitted one */
	if (cap > line) line = cap;

	oputs("</table>\n");
	free(aligns);
	return -(line - b);
}

static int
dodeflist(const char *b, const char *e, int n)
{
	const char *p, *line;
	struct buf bf;

	if (!n) return 0;
	p = b;
	if (p >= e || *p != ':') return 0;
	if (p + 1 >= e || (p[1] != ' ' && p[1] != '\n')) return 0;

	oputs("<dl");
	emit_pending();
	oputs(">\n");

	line = b;
	while (line < e) {
		p = line;
		if (*p != ':' || (p + 1 < e && p[1] != ' ' && p[1] != '\n'))
			break;
		p++;
		if (p < e && *p == ' ') p++;

		/* collect term: first para, continuation lines indented by 1+ space
		 * If the term line starts a code fence, treat term as empty
		 * and include the fence in the definition */
		memset(&bf, 0, sizeof bf);
		int term_is_fence = 0;
		{
			const char *tp = p;
			char fc = (tp < e) ? *tp : '\0';
			if ((fc == '`' || fc == '~') && leadc(tp, eol(line, e), fc) >= 3)
				term_is_fence = 1;
			if (!term_is_fence) {
				const char *le = trim_end(p, eol(line, e));
				buf_add(&bf, p, le - p);
			}
		}
		line = eol(line, e);
		while (!term_is_fence && line < e && !isblankline(line, eol(line, e))) {
			p = line;
			int sp = spaces(p, e);
			if (sp < 1) break;
			if (*p == ':' && p + 1 < e && (p[1] == ' ' || p[1] == '\n'))
				break;
			p += (sp > 1) ? 1 : sp;
			if (bf.len > 0) buf_addc(&bf, '\n');
			const char *le = trim_end(p, eol(line, e));
			buf_add(&bf, p, le - p);
			line = eol(line, e);
		}
		buf_end(&bf);
		oputs("<dt>");
		process(bf.s, bf.s + bf.len, 0);
		oputs("</dt>\n");
		free(bf.s);

		/* skip blank lines */
		if (!term_is_fence)
			while (line < e && isblankline(line, eol(line, e)))
				line = eol(line, e);

		/* collect definition: indented content (2+ spaces) */
		memset(&bf, 0, sizeof bf);
		/* if term was a fence, include the fence line in definition */
		if (term_is_fence) {
			const char *fle = eol(p, e);
			buf_add(&bf, p, fle - p);
		}
		while (line < e) {
			if (isblankline(line, eol(line, e))) {
				buf_addc(&bf, '\n');
				line = eol(line, e);
				continue;
			}
			int sp = spaces(line, e);
			if (sp < 2) break;
			{
				const char *le = eol(line, e);
				int strip = (sp > 2) ? 2 : sp;
				buf_add(&bf, line + strip, le - (line + strip));
			}
			line = eol(line, e);
		}
		while (bf.len > 0 && bf.s[bf.len-1] == '\n') bf.len--;
		buf_end(&bf);

		{
			int save = in_container;
			in_container = 1;
			oputs("<dd>\n");
			if (bf.len > 0)
				process(bf.s, bf.s + bf.len, 1);
			oputs("</dd>\n");
			in_container = save;
		}
		free(bf.s);

		/* skip blank lines between items */
		while (line < e && isblankline(line, eol(line, e)))
			line = eol(line, e);
	}

	oputs("</dl>\n");
	return -(line - b);
}

static int
dodiv(const char *b, const char *e, int n)
{
	const char *p, *q, *line, *cls, *clsend;
	int sp, flen;
	struct buf bf;

	if (!n) return 0;
	p = b;
	sp = spaces(p, e);
	p += sp;
	if (p >= e || *p != ':') return 0;
	flen = leadc(p, e, ':');
	if (flen < 3) return 0;
	p += flen;
	while (p < e && (*p == ' ' || *p == '\t')) p++;
	cls = p;
	while (p < e && *p != '\n' && *p != ' ') p++;
	clsend = p;
	while (p < e && *p != '\n') p++;
	if (p < e) p++; /* skip \n */

	/* collect content until closing fence, skipping code fences */
	memset(&bf, 0, sizeof bf);
	line = p;
	{
	int in_code = 0;
	int code_flen = 0;
	char code_fch = 0;
	while (line < e) {
		q = line;
		int s = spaces(q, e);
		q += s;
		/* track code fence state */
		if (q < e && (*q == '`' || *q == '~') && leadc(q, e, *q) >= 3) {
			char cfch = *q;
			int cflen = leadc(q, e, cfch);
			if (!in_code) {
				in_code = 1; code_flen = cflen; code_fch = cfch;
			} else if (cfch == code_fch && cflen >= code_flen) {
				in_code = 0;
			}
		}
		if (!in_code) {
			int cl = leadc(q, e, ':');
			if (cl >= flen && isblankline(q + cl, eol(line, e))) {
				line = eol(line, e);
				goto done;
			}
		}
		{
			const char *le = eol(line, e);
			buf_add(&bf, line, le - line);
		}
		line = eol(line, e);
	}
	}
done:
	buf_end(&bf);
	{
		int save = in_container, save_tight = tight;
		in_container = 1;
		tight = 0;	/* its paragraphs are not the list's */
		/* merge div class name into pending_class */
		if (cls < clsend) {
			char *cbuf = malloc(clsend - cls + 1);
			if (!cbuf) die("malloc");
			memcpy(cbuf, cls, clsend - cls);
			cbuf[clsend - cls] = '\0';
			attr_put(&pending_attrs, &cap_pattr, "class", cbuf,
			    ATTR_APPEND);
			free(cbuf);
		}
		oputs("<div");
		attr_emit(pending_attrs);
		oputs(">\n");
		clear_pending();
		process(bf.s, bf.s + bf.len, 1);
		oputs("</div>\n");
		in_container = save;
		tight = save_tight;
	}
	free(bf.s);
	return -(line - b);
}

static int
doattr(const char *b, const char *e, int n)
{
	const char *p, *q;

	if (!n) return 0;
	p = b;
	while (p < e && (*p == ' ' || *p == '\t')) p++;
	if (p >= e || *p != '{') return 0;
	/* find matching } — may span multiple lines, but continuation
	 * lines must be indented beyond the opening { (djot.js rule). */
	{
		int open_col = p - b; /* indentation of opening { */
		q = p + 1;
		while (q < e && *q != '}') {
			if (*q == '\n') {
				const char *nl = q + 1;
				int nsp = 0;
				while (nl < e && *nl == ' ') { nl++; nsp++; }
				if (nsp <= open_col || nl >= e || *nl == '\n')
					return 0;
				q = nl;
				continue;
			}
			q++;
		}
	}
	if (q >= e || *q != '}') return 0;
	{
		const char *r = q + 1;
		while (r < e && (*r == ' ' || *r == '\t')) r++;
		if (r < e && *r != '\n') return 0;
	}
	/* first non-space must be #, ., %, or alpha (key=val) */
	{
		const char *fc = p + 1;
		while (fc < q && (*fc == ' ' || *fc == '\t')) fc++;
		if (fc >= q) {
			/* empty attrs {} — consume silently */
			return -(eol(b, e) - b);
		}
		if (*fc != '#' && *fc != '.' && *fc != '%'
		    && !isalpha((unsigned char)*fc))
			return 0;
	}
	{
		char *ta;
		/* a block of comments only parses, to nothing */
		parse_attrs(p + 1, q, &ta);
		if (!ta)
			return 0;
		attr_merge(&pending_attrs, &cap_pattr, ta);
		free(ta);
	}
	/* consume up to and including the line containing } */
	return -(eol(q, e) - b);
}

/* Whether the line at p continues the URL of a reference definition
 * indented by def_sp: it is indented further and is one chunk. */
static int
refdef_cont(const char *p, const char *e, int def_sp)
{
	const char *le, *q;
	int sp;

	if (p >= e) return 0;
	le = eol(p, e);
	sp = spaces(p, le);
	if (sp <= def_sp || isblankline(p, le)) return 0;
	for (q = p + sp; q < le && !isws(*q); q++);
	return isblankline(q, le);
}

static int
dorefdef(const char *b, const char *e, int n)
{
	const char *p, *line;
	int is_footnote;

	if (!n) return 0;
	p = b;
	while (p < e && *p == ' ') p++;
	if (p >= e || *p != '[') return 0;
	p++;
	is_footnote = (p < e && *p == '^');
	while (p < e && *p != ']' && *p != '\n') p++;
	if (p >= e || *p != ']') return 0;
	p++;
	if (p >= e || *p != ':') return 0;
	p++;
	/* reject if URL chunk on this line has internal whitespace
	 * (spec: "None of the chunks of the URL may contain internal
	 * whitespace") */
	if (!is_footnote) {
		const char *up = p;
		while (up < e && (*up == ' ' || *up == '\t')) up++;
		while (up < e && *up != ' ' && *up != '\t' && *up != '\n') up++;
		while (up < e && (*up == ' ' || *up == '\t')) up++;
		if (up < e && *up != '\n') return 0;
	}
	clear_pending();
	line = eol(b, e);
	if (is_footnote) {
		/* footnote def: continuation is blank or indented by 2+ */
		while (line < e) {
			if (isblankline(line, eol(line, e))) {
				line = eol(line, e);
				continue;
			}
			int sp = spaces(line, e);
			if (sp < 2) break;
			line = eol(line, e);
		}
	} else {
		while (refdef_cont(line, e, spaces(b, e)))
			line = eol(line, e);
	}
	return -(line - b);
}

/* what may follow a block marker: whitespace, or the end of input */
static int
marker_end(const char *p, const char *e)
{
	return p >= e || *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r';
}

/* past the one space or tab after a marker that belongs to it */
static const char *
marker_skip(const char *p, const char *e)
{
	return p < e && (*p == ' ' || *p == '\t') ? p + 1 : p;
}

/* Whether inline content holds nothing an inline parser would take, so
 * that its text is its source. */
static int
text_is_source(const char *b, const char *e)
{
	const char *p;

	for (p = b; p < e; p++) {
		switch (*p) {
		case '-': case '.': case '!':
			if (p + 1 < e && p[1] == (*p == '!' ? '[' : *p))
				return 0;
			break;
		case '\\': case '`': case '$': case '_': case '*': case '~':
		case '^': case '{': case '[': case '\'': case '"': case ':':
			return 0;
		}
	}
	return 1;
}

/* The text of inline content as djot.js's getStringContent gathers it:
 * a text-mode render with the tags dropped and entities decoded. */
static void
inline_text(const char *b, const char *e, struct buf *out)
{
	static const char *const ent[] = { "&amp;", "&lt;", "&gt;", "&quot;" };
	const char *p, *pe;
	int o = olen, save = textmode, i, n;

	if (text_is_source(b, e)) {
		buf_add(out, b, e - b);
		buf_end(out);
		return;
	}
	textmode = 1;
	process(b, e, 0);
	textmode = save;
	for (p = obuf + o, pe = obuf + olen; p < pe; p++) {
		if (*p == '<') {	/* escaped text holds no `>` */
			while (p < pe && *p != '>') p++;
			continue;
		}
		for (i = 0; *p == '&' && i < 4; i++) {
			n = strlen(ent[i]);
			if (pe - p >= n && !memcmp(p, ent[i], n))
				break;
		}
		if (*p == '&' && i < 4) {
			buf_addc(out, "&<>\""[i]);
			p += n - 1;
		} else {
			buf_addc(out, *p);
		}
	}
	olen = o;
	buf_end(out);
}

/* The heading at b: its level, and its content with each line's `#`
 * prefix and indentation stripped, into bf. Returns the heading's end,
 * or NULL when b opens none. */
static const char *
heading_scan(const char *b, const char *e, int *levelp, struct buf *bf)
{
	const char *p, *q, *content, *cend, *line;
	int level, hl;

	p = b + spaces(b, e);
	level = leadc(p, e, '#');
	if (level < 1 || level > 6) return NULL;
	p += level;
	if (!marker_end(p, e)) return NULL;
	content = p;
	cend = trim_end(content, eol(p, e));

	memset(bf, 0, sizeof *bf);
	while (content < cend && (*content == ' ' || *content == '\t'
	    || *content == '\n' || *content == '\r'))
		content++;
	buf_add(bf, content, cend - content);
	line = eol(b, e);
	while (line < e && !isblankline(line, eol(line, e))) {
		const char *lp = line + spaces(line, e);
		hl = leadc(lp, e, '#');
		if (hl >= 1 && hl <= 6 && hl != level && lp + hl < e
		    && marker_end(lp + hl, e))
			break; /* different heading level */
		if (hl == level && lp + hl < e && marker_end(lp + hl, e)) {
			/* same level: strip prefix */
			lp += hl;
		} else if (opens_block(line, e)) {
			break;	/* laziness only takes plain text */
		}
		/* djot.js strips a line's indentation, verbatim or not */
		while (lp < e && (*lp == ' ' || *lp == '\t')) lp++;
		q = trim_end(lp, eol(line, e));
		if (q > lp) {
			if (bf->len > 0) buf_addc(bf, '\n');
			buf_add(bf, lp, q - lp);
		}
		line = eol(line, e);
	}
	while (bf->len > 0 && isws(bf->s[bf->len-1]))
		bf->len--;
	buf_end(bf);
	*levelp = level;
	return line;
}

static int
doheading(const char *b, const char *e, int n)
{
	const char *line;
	int level;
	struct buf bf;

	if (!n) return 0;
	if (!(line = heading_scan(b, e, &level, &bf))) return 0;

	{
		char hid[256];
		const char *pid = attr_find(pending_attrs, "id");
		if (pid && pid[0]) {
			snprintf(hid, sizeof(hid) - 12, "%s", pid);
			id_take(hid);
		} else {
			struct buf t;
			memset(&t, 0, sizeof t);
			inline_text(bf.s, bf.s + bf.len, &t);
			make_slug(t.s, t.len, hid, sizeof(hid) - 12);
			free(t.s);
			unique_id(hid, sizeof(hid));
		}

		if (!in_container) {
			close_sections(level);
			oputs("<section id=\"");
			aprint(hid, hid + strlen(hid));
			oputs("\">\n");
			if (nsections < 6) sections[nsections++] = level;
		}
		oprintf("<h%d", level);
		if (in_container && pid && pid[0]) {
			/* an explicit id keeps its declaration position */
			attr_put(&pending_attrs, &cap_pattr, "id", hid,
			    ATTR_SET);
			attr_emit(pending_attrs);
		} else {
			if (in_container) {
				oputs(" id=\"");
				aprint(hid, hid + strlen(hid));
				oputc('"');
			}
			attr_emit_except(pending_attrs, "id");
		}
		oputc('>');
		clear_pending();
	}
	process(bf.s, bf.s + bf.len, 0);
	oprintf("</h%d>\n", level);
	free(bf.s);
	return -(line - b);
}

static int
doblockquote(const char *b, const char *e, int n)
{
	const char *p, *q, *line;
	struct buf bf;
	int sp;

	if (!n) return 0;
	p = b;
	sp = spaces(p, e);
	p += sp;
	if (p >= e || *p != '>' || !marker_end(p + 1, e)) return 0;

	memset(&bf, 0, sizeof bf);
	line = b;
	{
		struct lazy lz;

		memset(&lz, 0, sizeof lz);
		while (line < e) {
			p = line;
			sp = spaces(p, e);
			p += sp;
			if (p < e && *p == '>' && marker_end(p + 1, e)) {
				p = marker_skip(p + 1, e);
				q = eol(line, e);
				buf_add(&bf, p, q - p);
				lazy_line(&lz, p, q);
			} else if (isblankline(line, eol(line, e))) {
				break;
			} else if (lz.st && !opens_block(line, e)) {
				/* lazy continuation */
				q = eol(line, e);
				buf_add(&bf, line, q - line);
			} else {
				break;
			}
			line = eol(line, e);
		}
	}
	buf_end(&bf);
	{
		int save = in_container, save_tight = tight;
		in_container = 1;
		tight = 0;	/* its paragraphs are not the list's */
		oputs("<blockquote");
		emit_pending();
		oputs(">\n");
		process(bf.s, bf.s + bf.len, 1);
		oputs("</blockquote>\n");
		in_container = save;
		tight = save_tight;
	}
	free(bf.s);
	return -(line - b);
}

static int
docodefence(const char *b, const char *e, int n)
{
	const char *p, *q, *info, *infoend, *line;
	int sp, flen, indent;
	char fch;

	if (!n) return 0;
	p = b;
	sp = spaces(p, e);
	indent = sp;
	p += sp;
	fch = *p;
	if (fch != '`' && fch != '~') return 0;
	flen = leadc(p, e, fch);
	if (flen < 3) return 0;
	p += flen;
	while (p < e && (*p == ' ' || *p == '\t')) p++;
	info = p;
	while (p < e && *p != '\n') p++;
	infoend = trim_end(info, p);
	if (fch == '`') {
		for (q = info; q < infoend; q++)
			if (*q == '`') return 0;
		/* backtick fences: spaces in info string only allowed for raw (=fmt) */
		if (!(info < infoend && *info == '=')) {
			for (q = info; q < infoend; q++)
				if (*q == ' ') return 0;
		}
	}
	if (p < e) p++; /* skip \n */

	{
		int is_raw = (info < infoend && *info == '=');
		const char *rawfmt = info + 1;
		int rawfmtlen = infoend - rawfmt;
		/* strip spaces from raw format */
		while (rawfmtlen > 0 && rawfmt[rawfmtlen-1] == ' ') rawfmtlen--;

		/* find the closing fence; unclosed means the body runs to e */
		const char *body_end = e, *next = e;
		for (line = p; line < e; line = eol(line, e)) {
			int cl;
			q = line + spaces(line, e);
			cl = leadc(q, e, fch);
			if (cl >= flen && isblankline(q + cl, eol(line, e))) {
				body_end = line;
				next = eol(line, e);
				break;
			}
		}
		if (!is_raw) {
			emit_code_open(info, infoend);
			emit_fence_lines(p, body_end, indent);
			oputs("</code></pre>\n");
		} else if (rawfmtlen == 4 && !memcmp(rawfmt, "html", 4)) {
			owrite(p, body_end - p);
		}
		/* other raw formats: silently drop */
		return -(next - b);
	}
}

static int
dothematicbreak(const char *b, const char *e, int n)
{
	const char *p;
	int sp, count;

	if (!n) return 0;
	p = b;
	sp = spaces(p, e);
	p += sp;
	if (p >= e || (*p != '*' && *p != '-')) return 0;
	count = 0;
	for (; p < e && *p != '\n'; p++) {
		if (*p == '*' || *p == '-') count++;
		else if (*p != ' ' && *p != '\t') return 0;
	}
	if (count < 3) return 0;
	oputs("<hr");
	emit_pending();
	oputs(">\n");
	return -(eol(b, e) - b);
}

/* A list marker: how wide it is including the trailing space (0 when
 * there is no marker here), its kind, the number it stands for, the
 * punctuation that delimits it, and -- for bullets -- the character
 * itself. Two markers start the same list when the latter four agree.
 * scan_marker returns one by value, so the width travels with what it
 * describes and a caller asking only whether a marker is there can say
 * scan_marker(p, e).width. */
struct marker { int width, styles, start; char delim, mch; };

/* A marker's candidate styles, as bits of a mask indexed like typattr
 * in dolist. A lone roman digit is ambiguous -- `i.` reads as roman one
 * or alpha nine -- and carries both bits, as djot.js's getListStyles
 * gives it both styles. start is the value under the preferred style,
 * roman when both are possible. */
enum { LS_BULLET = 1, LS_DECIMAL = 2, LS_LALPHA = 4, LS_UALPHA = 8,
    LS_LROMAN = 16, LS_UROMAN = 32 };

/* Value of one roman digit, in the case `upper` selects, or 0. */
static int
roman_digit(char c, int upper)
{
	static const int val[] = { 1, 5, 10, 50, 100, 500, 1000 };
	const char *digits = upper ? "IVXLCDM" : "ivxlcdm";
	const char *p = c ? strchr(digits, c) : NULL;

	return p ? val[p - digits] : 0;
}

/* Value of the roman numeral in [b, e), or -1 if it is not one. Read
 * right to left, a digit smaller than the one after it subtracts, which
 * is what makes `ix` nine. Non-canonical spellings count: djot.js takes
 * any run of roman letters as a marker, so `il.` opens a list at 49. */
static int
roman_val(const char *b, const char *e, int upper)
{
	int total = 0, prev = 0;

	if (b >= e) return -1;
	while (e > b) {
		int n = roman_digit(*--e, upper);
		if (!n) return -1;
		total += n < prev ? -n : n;
		prev = n;
	}
	return total > 0 ? total : -1;
}

/* Set m's styles and start for the letters [p, q) of an alpha or roman
 * marker. Returns the styles, 0 when the letters are neither: a single
 * letter, or a run of roman digits all in the case of the first. */
static int
letter_styles(struct marker *m, const char *p, const char *q)
{
	int up = isupper((unsigned char)*p), r = roman_val(p, q, up);

	m->styles = 0;
	if (q == p + 1 && isalpha((unsigned char)*p)) {
		m->styles = up ? LS_UALPHA : LS_LALPHA;
		m->start = tolower((unsigned char)*p) - 'a' + 1;
	}
	if (r > 0) {
		m->styles |= up ? LS_UROMAN : LS_LROMAN;
		m->start = r;
	}
	return m->styles;
}

static struct marker
scan_marker(const char *p, const char *e)
{
	struct marker m = { 0, 0, 0, 0, 0 };
	const char *q, *s = p;
	int num;

	if (p >= e) return m;

	/* bullet */
	if (*p == '-' || *p == '*' || *p == '+') {
		if (!marker_end(p + 1, e))
			return m;
		m.styles = LS_BULLET; m.mch = *p; m.delim = *p;
		m.width = marker_skip(p + 1, e) - s;
		return m;
	}

	/* (X) style */
	if (*p == '(') {
		p++;
		q = p;
		while (q < e && *q != ')' && *q != '\n') q++;
		if (q >= e || *q != ')' || !marker_end(q + 1, e)) return m;
		/* try decimal */
		if (isdigit((unsigned char)*p)) {
			num = 0;
			const char *r = p;
			while (r < q && isdigit((unsigned char)*r)) {
				if (num > 99999999) return m;
				num = num * 10 + (*r++ - '0');
			}
			if (r == q) {
				m.styles = LS_DECIMAL; m.start = num; m.delim = '(';
				m.width = marker_skip(q + 1, e) - s;
				return m;
			}
		}
		/* letters */
		if (!letter_styles(&m, p, q)) return m;
		m.delim = '(';
		m.width = marker_skip(q + 1, e) - s;
		return m;
	}

	/* decimal: N. or N) */
	if (isdigit((unsigned char)*p)) {
		num = 0;
		while (p < e && isdigit((unsigned char)*p)) {
			if (num > 99999999) return m;
			num = num * 10 + (*p++ - '0');
		}
		if (p >= e || (*p != '.' && *p != ')')) return m;
		m.delim = *p++;
		if (!marker_end(p, e)) return m;
		m.styles = LS_DECIMAL; m.start = num;
		m.width = marker_skip(p, e) - s;
		return m;
	}

	/* alpha or roman: X. or X) */
	if (isalpha((unsigned char)*p)) {
		q = p;
		while (q < e && isalpha((unsigned char)*q)) q++;
		if (q >= e || (*q != '.' && *q != ')')) return m;
		if (!marker_end(q + 1, e)) return m;
		if (!letter_styles(&m, p, q)) return m;
		m.delim = *q++;
		m.width = marker_skip(q, e) - s;
		return m;
	}
	return m;
}

/* Whether the line at p opens a block, as djot.js decides it: a line
 * that does is never lazy paragraph text in a container it is not
 * indented into, even though at top level a paragraph would take it. */
static int
opens_block(const char *p, const char *e)
{
	const char *le = eol(p, e), *q;
	int n, fail;

	p += spaces(p, le);
	while (p < le && *p == '\t') p++;
	if (p >= le || *p == '\n') return 0;
	switch (*p) {
	case '>':
		return p + 1 < e && isws(p[1]);
	case '#':
		q = p + leadc(p, le, '#');
		return q < e && isws(*q);
	case '^':
		return p + 1 < e && (p[1] == ' ' || p[1] == '\t');
	case '[':	/* footnote or reference definition */
		q = memchr(p, ']', le - p);
		if (!q || q + 1 >= le || q[1] != ':')
			return 0;
		if (p[1] == '^') return q > p + 2 && q + 2 < e && isws(q[2]);
		for (q += 2; q < le && (*q == ' ' || *q == '\t'); q++);
		while (q < le && !isws(*q)) q++;
		return isblankline(q, le);
	case '|':
		return is_row(p, le);
	case '{':
		q = attrs_run(p, le, &fail);
		if (!q) return !fail;
		return isblankline(q, le);
	case ':':
		if ((n = leadc(p, le, ':')) >= 3) {
			for (q = p + n; q < le && (*q == ' ' || *q == '\t'); q++);
			while (q < le && (isalnum((unsigned char)*q) || *q == '_'
			    || *q == '-'))
				q++;
			return isblankline(q, le);
		}
		return p + 1 < e && isws(p[1]);	/* a definition */
	case '`':
	case '~':
		if ((n = leadc(p, le, *p)) >= 3) {
			for (q = p + n; q < le && (*q == ' ' || *q == '\t'); q++);
			while (q < le && !isws(*q) && *q != '`') q++;
			return isblankline(q, le);
		}
		break;
	case '-':
	case '*':
		for (n = 0, q = p; q < le && *q != '\n'; q++)
			if (*q == '-' || *q == '*') n++;
			else if (*q != ' ' && *q != '\t') break;
		if (n >= 3 && (q >= le || *q == '\n')) return 1;
		break;
	default:	/* most lines: text, unless an enumerator */
		if (!isalnum((unsigned char)*p))
			return (*p == '+' || *p == '(') && scan_marker(p, e).width;
		for (q = p; q < le && isalnum((unsigned char)*q); q++);
		if (q >= le || (*q != '.' && *q != ')'))
			return 0;
	}
	return scan_marker(p, e).width != 0;
}

/* Whether item content has a blank line between two blocks, which
 * makes the list loose. Blank lines before the first block (after an
 * empty marker line) do not count, nor do ones on either side of a
 * sub-list: djot.js gives those to the sub-list's items. */
static int
item_has_inner_blank(const char *buf, int len)
{
	const char *be = buf + len, *p, *block;

	p = block = skip_blanks(buf, be);
	while (p < be) {
		const char *le = eol(p, be);
		if (!isblankline(p, le)) {
			p = le;
			continue;
		}
		p = skip_blanks(le, be);
		if (p < be && !scan_marker(p + spaces(p, be), be).width
		    && !scan_marker(block + spaces(block, be), be).width)
			return 1;
		block = p;
	}
	return 0;
}

/* Whether a line continues the open paragraph or heading: it reaches
 * the paragraph's quote depth and indentation, or it opens no block. A
 * heading also ends at a block opener other than its own `#`s. */
static int
lazy_cont(const struct lazy *z, const char *p, const char *le)
{
	const char *q;
	int k, n;

	for (k = 0; k < z->nq; k++) {
		for (q = p; q < le && (*q == ' ' || *q == '\t'); q++);
		if (q >= le || *q != '>' || (q + 1 < le && !isws(q[1])))
			break;
		p = q + 1;
		if (p < le && *p == ' ') p++;
	}
	if (z->st == 2) {
		q = p + spaces(p, le);
		n = leadc(q, le, '#');
		if (n == z->level && (q + n >= le || isws(q[n])))
			return 1;
	} else if (k == z->nq && spaces(p, le) >= z->col) {
		return 1;
	}
	return !opens_block(p, le);
}

/* Whether a list marker could start at p: scan_marker's cheap
 * precondition, as most lines start with a word that ends in neither
 * `.` nor `)`. */
static int
may_mark(const char *p, const char *le)
{
	const char *q;

	switch (*p) {
	case '-': case '*': case '+': case '(': case ':':
		return 1;
	}
	for (q = p; q < le && isalnum((unsigned char)*q); q++);
	return q > p && q < le && (*q == '.' || *q == ')');
}

/* Whether container content so far ends in open inline content -- a
 * paragraph (st 1) or heading (st 2) -- which a lazy line may continue.
 * Fed one line at a time. A code block, table, thematic break, block
 * attribute or reference definition is not inline, nor is an empty
 * item. nq and col say where the open one sits: inside how many block
 * quotes, at what indent past the last. */
static void
lazy_line(struct lazy *z, const char *p, const char *le)
{
	const char *q, *base = p, *cend = p;
	int n, nq = 0;

	z->start = z->fn = NULL;
	if (z->flen) {		/* inside a code block */
		q = p + spaces(p, le);
		n = leadc(q, le, z->fch);
		if (n >= z->flen && isblankline(q + n, le))
			z->flen = 0;
		z->st = 0;
		return;
	}
	if (isblankline(p, le)) {
		z->st = 0;
		return;
	}
	if (z->st == 1 && !z->nq && !z->col)
		return;		/* a paragraph outside containers takes any line */
	if (z->st && lazy_cont(z, p, le))
		return;
	for (;;) {		/* look through container openers */
		while (p < le && (*p == ' ' || *p == '\t')) p++;
		if (p + 1 < le && *p == '>' && isws(p[1])) {
			p++;
			if (*p == ' ') p++;
			base = p;
			nq++;
		} else if (p + 1 < le && *p == ':' && isws(p[1]))
			p++;
		else if (may_mark(p, le) && (n = scan_marker(p, le).width))
			p += n;
		else if (*p == '[' && p + 1 < le && p[1] == '^'
		    && (q = memchr(p, ']', le - p)) && q > p + 2
		    && q + 2 < le && q[1] == ':' && isws(q[2])) {
			if (!z->fn) z->fn = p;
			p = q + 2;
		} else
			break;
		cend = p;
	}
	z->start = p;
	if (isblankline(p, le)) {
		z->st = 0;
		return;
	}
	if ((*p == '`' || *p == '~') && (n = leadc(p, le, *p)) >= 3
	    && opens_block(p, le)) {
		z->fch = *p;
		z->flen = n;
		z->st = 0;
		return;
	}
	z->nq = nq;
	z->col = cend > base ? cend - base : 0;
	if (*p == '#' && opens_block(p, le)) {
		z->st = 2;
		z->level = leadc(p, le, '#');
	} else {
		/* a word opens a block only as a list marker, and the
		 * loop above found none */
		z->st = isalnum((unsigned char)*p) || *p == '^'
		    || !opens_block(p, le);
	}
}

/* lazy_line over whatever of [s, s+len) is new since the last call */
static int
open_para(struct lazy *z, const char *s, long len)
{
	const char *p = s + z->done, *e = s + len, *le;

	for (; p < e; p = le) {
		le = eol(p, e);
		lazy_line(z, p, le);
	}
	z->done = len;
	return z->st;
}

static int
dolist(const char *b, const char *e, int n)
{
	static const char *typattr[] = { "", "", " type=\"a\"", " type=\"A\"",
	    " type=\"i\"", " type=\"I\"" };
	const char *p, *q, *line;
	struct buf bf;
	int sp, indent, loose, had_blank, open_at = 0;
	struct marker lm;	/* the marker this list is built from */
	struct lazy lz;		/* whether an item can take a lazy line */
	int styles;		/* lm's styles every item so far shares */
	const char *mk;		/* where lm is */

	if (!n) return 0;
	p = b;
	sp = spaces(p, e);
	p += sp;

	mk = p;
	lm = scan_marker(p, e);
	indent = lm.width;
	if (!indent) return 0;
	indent += sp;
	styles = lm.styles;

	/* detect task list: first item starts with [ ] or [x] */
	int is_task = 0;
	if (lm.mch) {
		const char *tc = p + indent - sp;
		if (tc + 2 < e && tc[0] == '[' && (tc[1] == ' ' || tc[1] == 'x')
		    && tc[2] == ']' && (tc + 3 >= e || tc[3] == ' ' || tc[3] == '\n'))
			is_task = 1;
	}

	if (lm.mch) {
		if (is_task)
			attr_put(&pending_attrs, &cap_pattr, "class",
			    "task-list", ATTR_PREPEND);
		oputs("<ul");
		if (has_pending()) {
			attr_emit(pending_attrs);
			clear_pending();
		}
		oputs(">\n");
	} else {
		/* start and type wait for the items to settle the style */
		oputs("<ol");
		open_at = olen;
		emit_pending();
		oputs(">\n");
	}

	/* pre-scan: check if list is loose (has blank lines between
	 * same-level items). Must be done before emitting any items
	 * so ALL items get <p> wrapping when loose.
	 * Note: item_has_inner_blank() in the main loop also sets loose
	 * for blanks within an item, which doesn't need pre-scanning
	 * since it affects the item itself and all following items. */
	loose = 0;
	{
		const char *scan = b;
		int pstyles = styles;
		int prev_blank = 0;	/* the line before was blank */
		int bare = 0;		/* it was an item's bare marker */
		int in_sub = 0;		/* in a sub-list since the last item */
		while (scan < e && !loose) {
			const char *le = eol(scan, e);
			int lsp = spaces(scan, e);
			struct marker it;

			if (isblankline(scan, le)) {
				prev_blank = 1;
				bare = 0;
				scan = le;
				continue;
			}
			it = scan_marker(scan + lsp, e);
			if (lsp <= sp) {
				if (!it.width) {
					/* lazy text, or the end */
					if (prev_blank || opens_block(scan, e))
						break;
				} else {
					if (it.delim != lm.delim
					    || !(it.styles & pstyles))
						break;
					pstyles &= it.styles;
					/* a blank between items, unless
					 * a sub-list ended there */
					if (prev_blank && !in_sub)
						loose = 1;
					in_sub = 0;
					bare = isblankline(scan + lsp
					    + it.width, le);
					prev_blank = 0;
					scan = le;
					continue;
				}
			} else if (it.width && (prev_blank || bare)) {
				in_sub = 1;	/* a sub-list starts */
			} else if (prev_blank && !in_sub) {
				loose = 1;	/* a blank inside an item */
			}
			prev_blank = bare = 0;
			scan = le;
		}
	}
	had_blank = 0;
	line = b;
	{
	int marker_col = sp;
	while (line < e) {
		int item_sp, item_mw;

		/* verify this line starts with the same marker type */
		item_sp = spaces(line, e);
		p = line + item_sp;
		{
			struct marker it = scan_marker(p, e);
			item_mw = it.width;
			/* an item joins if it shares a style with every
			 * item before it, and narrows the list to those */
			if (!item_mw || it.delim != lm.delim
			    || !(it.styles & styles))
				break;
			styles &= it.styles;
		}
		indent = item_sp + item_mw; /* content column */

		memset(&bf, 0, sizeof bf);
		memset(&lz, 0, sizeof lz);
		p = line + indent;
		q = eol(line, e);
		while (p < q && (*p == ' ' || *p == '\t')) p++;
		buf_add(&bf, p, q - p);
		line = q;
		/* With nothing after the marker there is no content
		 * column: any deeper line belongs to the item, and
		 * stripping one column more than the marker keeps those
		 * lines' indents relative to each other. */
		if (isblankline(p, q))
			indent = item_sp + 1;

		while (line < e) {
			if (isblankline(line, eol(line, e))) {
				had_blank = 1;
				buf_addc(&bf, '\n');
				line = eol(line, e);
				continue;
			}
			sp = spaces(line, e);
			if (sp > marker_col) {
				int strip;
				if (sp >= indent && !had_blank)
					strip = indent;
				else
					strip = marker_col + 1;
				q = eol(line, e);
				buf_add(&bf, line + strip, q - (line + strip));
				line = q;
				continue;
			}
			/* At or before the marker column a marker ends the
			 * item, blank line or not: the outer loop takes a
			 * sibling as the next item, anything else ends the
			 * list. Other lines continue the item lazily, but
			 * laziness only continues an open paragraph, and a
			 * line that opens a block ends the item instead. */
			if (opens_block(line, e))
				break;
			if (!open_para(&lz, bf.s, bf.len))
				break;
			q = eol(line, e);
			{
				int strip = sp;
				if (strip > indent) strip = indent;
				else if (strip > marker_col + 1) strip = marker_col + 1;
				buf_add(&bf, line + strip, q - (line + strip));
			}
			line = q;
		}

		/* blank between items (not after sub-list) → loose */
		{
			int saw_blank = (bf.len >= 2 && bf.s[bf.len-1] == '\n'
			    && bf.s[bf.len-2] == '\n');
			if (saw_blank) {
				/* check line before trailing blank: if it's a sub-list marker,
				 * the blank is within sub-content, not between items */
				const char *lb = bf.s + bf.len - 2;
				while (lb > bf.s && lb[-1] != '\n') lb--;
				{
					const char *np = lb + spaces(lb, bf.s + bf.len);
					if (scan_marker(np, bf.s + bf.len).width)
						saw_blank = 0;
				}
			}
			if (saw_blank || (line < e && isblankline(line, eol(line, e)))) {
				const char *lp = skip_blanks(line, e);
				if (lp < e) {
					struct marker it = scan_marker(
					    lp + spaces(lp, e), e);
					/* only a sibling: another marker
					 * starts another list */
					if (spaces(lp, e) <= marker_col
					    && it.width && it.delim == lm.delim
					    && (it.styles & styles))
						loose = 1;
				}
				line = lp;
			}
		}

		while (bf.len > 0 && bf.s[bf.len-1] == '\n') bf.len--;
		buf_end(&bf);

		{
			int save_tight = tight;
			int save_cont = in_container;
			in_container = 1;
			oputs("<li>\n");
			/* task list checkbox */
			if (is_task && bf.len >= 3 && bf.s[0] == '['
			    && (bf.s[1] == ' ' || bf.s[1] == 'x')
			    && bf.s[2] == ']') {
				int checked = (bf.s[1] == 'x');
				oprintf("<input disabled=\"\" type=\"checkbox\"%s/>\n",
				    checked ? " checked=\"\"" : "");
				/* skip [ ] or [x] and trailing space */
				{
					int skip = 3;
					if (skip < bf.len && bf.s[skip] == ' ') skip++;
					memmove(bf.s, bf.s + skip, bf.len - skip + 1);
					bf.len -= skip;
				}
			}
			/* check if item has blank between text blocks → loose */
			if (!loose && item_has_inner_blank(bf.s, bf.len))
				loose = 1;
			if (!loose) tight = 1;
			/* find first blank line to split inline vs block content */
			{
				const char *bp = bf.s, *be = bf.s + bf.len;
				const char *split = NULL;
				const char *sp2;
				for (sp2 = bp; sp2 < be; ) {
					const char *le = eol(sp2, be);
					if (isblankline(sp2, le)) {
						split = sp2;
						break;
					}
					sp2 = le;
				}
				if (split && !loose) {
					const char *pe = trim_end(bp, split);
					while (bp < pe && (*bp == ' ' || *bp == '\t'))
						bp++;
					if (bp < pe) {
						para_start = bp;
						process(bp, pe, 0);
						para_start = NULL;
						oputc('\n');
					}
					/* post-blank: block */
					process(split, be, 1);
				} else {
					process(bf.s, bf.s + bf.len, 1);
				}
			}
			tight = save_tight;
			in_container = save_cont;
		}
		oputs("</li>\n");
		free(bf.s);
		had_blank = 0;
	}
	}

	if (lm.mch) {
		oputs("</ul>\n");
	} else {
		/* Roman wins where both readings survive, as djot.js
		 * takes the first of getListStyles' candidates. */
		char attrs[48];
		int style = 0, start = lm.start, len;

		if (styles & (LS_LROMAN | LS_UROMAN))
			styles &= LS_LROMAN | LS_UROMAN;
		else if (lm.styles & (LS_LROMAN | LS_UROMAN))
			start = tolower((unsigned char)mk[*mk == '(']) - 'a' + 1;
		while (!(styles & 1 << style)) style++;
		len = 0;
		if (start != 1)
			len = snprintf(attrs, sizeof attrs, " start=\"%d\"", start);
		len += snprintf(attrs + len, sizeof attrs - len, "%s",
		    typattr[style]);
		/* grow the output by len, then open the gap at open_at */
		owrite(attrs, len);
		memmove(obuf + open_at + len, obuf + open_at,
		    olen - len - open_at);
		memcpy(obuf + open_at, attrs, len);
		oputs("</ol>\n");
	}
	return -(line - b);
}

static int
doparagraph(const char *b, const char *e, int n)
{
	const char *p, *q, *end, *start;
	struct buf bf;

	if (!n) return 0;
	start = b;
	end = b;
	while (end < e) {
		p = eol(end, e);
		if (isblankline(end, p))
			break;
		end = p;
	}
	while (b < end && (*b == ' ' || *b == '\t')) b++;
	p = trim_end(b, end);

	if (!tight) {
		oputs("<p");
		if (has_pending()) {
			attr_emit(pending_attrs);
		}
		clear_pending();
		oputc('>');
	}
	/* djot.js strips each line's indentation before the inline
	 * pass, so a verbatim span across lines loses it too */
	for (q = b; (q = memchr(q, '\n', p - q)) && q + 1 < p
	    && q[1] != ' ' && q[1] != '\t'; q++);
	if (q && q + 1 < p) {
		memset(&bf, 0, sizeof bf);
		for (q = b; q < p; ) {
			const char *le = eol(q, p);
			buf_add(&bf, q, le - q);
			for (q = le; q < p && (*q == ' ' || *q == '\t'); q++);
		}
		buf_end(&bf);
		para_start = bf.s;
		process(bf.s, bf.s + bf.len, 0);
		free(bf.s);
	} else {
		para_start = b;
		process(b, p, 0);
	}
	para_start = NULL;
	if (!tight) oputs("</p>");
	oputc('\n');
	return -(end - start);
}

static int
dolinebreak(const char *b, const char *e, int n)
{
	const char *p;

	if (n) return 0;
	if (*b == '\\') {
		p = b + 1;
		while (p < e && (*p == ' ' || *p == '\t')) p++;
		if (p < e && (*p == '\n' || *p == '\r')) {
			if (*p == '\r' && p + 1 < e && p[1] == '\n') p++;
			oputs("<br>\n");
			return p + 1 - b;
		}
		/* trailing backslash at end of paragraph content; one
		 * before a space and the end of an inner range, as in
		 * [a\ ](u), is a non-breaking space */
		if (b + 1 == e) {
			oputs("<br>\n");
			return p - b;
		}
		if (b + 1 < e && b[1] == ' ') {
			if (!textmode) oputs("&nbsp;");
			sc.txt_at = olen;
			return 2;
		}
		if (b + 1 < e && isasciipunct(b[1])) {
			/* the escaped character starts a run of text */
			sc.txt_at = olen;
			hprint(b + 1, b + 2);
			return 2;
		}
		return 0;
	}
	if (*b == '\n') {
		const char *q = b + 1;
		while (q < e && (*q == ' ' || *q == '\t')) q++;
		oputc('\n');
		return q - b;
	}
	return 0;
}

static void
omath(int math, const char *code, int codelen)
{
	if (textmode) {
		hprint(code, code + codelen);
		return;
	}
	oprintf("<span class=\"math %s\">%s",
	    math == 1 ? "inline" : "display",
	    math == 1 ? "\\(" : "\\[");
	hprint(code, code + codelen);
	oputs(math == 1 ? "\\)" : "\\]");
	oputs("</span>");
}

static int
docode(const char *b, const char *e, int n)
{
	const char *p, *code, *after, *start;
	int count, codelen;
	int math = 0; /* 0=none, 1=inline, 2=display */

	if (n) return 0;

	start = b;
	/* check for math prefix: $$ or $ before backtick */
	if (*b == '$') {
		if (b + 1 < e && b[1] == '$') {
			if (b + 2 < e && b[2] == '`') { math = 2; b += 2; }
			else return 0;
		} else if (b + 1 < e && b[1] == '`') {
			math = 1; b += 1;
		} else {
			return 0;
		}
	}

	if (*b != '`') return 0;
	count = leadc(b, e, '`');
	code = b + count;
	after = skip_code_span(b, e);

	if (!after) {
		/* unclosed: implicit close at end */
		codelen = e - code;
		while (codelen > 0 && isws(code[codelen-1])) codelen--;
		if (codelen >= 2 && code[0] == ' ' && code[codelen-1] == ' ') {
			code++; codelen -= 2;
		}
		if (math) {
			omath(math, code, codelen);
			return e - start;
		}
		oputs("<code>");
		hprint(code, code + codelen);
		oputs("</code>");
		return e - start;
	}

	p = after - count;	/* start of the closing run */
	codelen = p - code;
	/* trim single space from each end if content
	 * starts or ends with a backtick */
	if (codelen >= 2
	    && code[0] == ' ' && code[codelen-1] == ' '
	    && (code[1] == '`' || code[codelen-2] == '`')) {
		code++;
		codelen -= 2;
	}
	/* check for raw suffix {=format} — format must have no spaces */
	if (!math && after < e && *after == '{' && after + 1 < e
	    && after[1] == '=') {
		const char *fe = after + 2;
		while (fe < e && *fe != '}' && *fe != '\n' && *fe != ' ') fe++;
		if (fe < e && *fe == '}') {
			const char *fmt = after + 2;
			int fmtlen = fe - fmt;
			if (textmode)	/* raw content is text, any format */
				hprint(code, code + codelen);
			else if (fmtlen == 4 && !memcmp(fmt, "html", 4)) {
				/* raw html: output unescaped */
				owrite(code, codelen);
			}
			/* other formats: silently drop */
			return fe + 1 - start;
		}
	}
	if (math) {
		omath(math, code, codelen);
		return after - start;
	}
	{
		char *sa = NULL;
		const char *aend = after;
		/* parse inline attrs unless {=format} attempt */
		if (!(after < e && *after == '{' && after + 1 < e
		    && after[1] == '='))
			aend = scan_inline_attrs(after, e, &sa);
		oputs("<code");
		attr_emit(sa);
		oputc('>');
		hprint(code, code + codelen);
		oputs("</code>");
		free(sa);
		return aend - start;
	}
}

static const struct { char ch; const char *tag; } surround_tags[] = {
	{'_', "em"}, {'*', "strong"}, {'~', "sub"}, {'^', "sup"},
	{'+', "ins"}, {'-', "del"}, {'=', "mark"},
};

static const char *
surround_tag(char ch)
{
	unsigned int i;
	for (i = 0; i < LEN(surround_tags); i++)
		if (surround_tags[i].ch == ch)
			return surround_tags[i].tag;
	return "em";	/* unreachable: dosurround rejects other chars */
}

/* <tag attrs> and </tag>; attrs may be NULL, which emits none */
static void
open_tag(const char *tag, const char *attrs)
{
	oputc('<');
	oputs(tag);
	attr_emit(attrs);
	oputc('>');
}

static void
close_tag(const char *tag)
{
	oputs("</");
	oputs(tag);
	oputc('>');
}

#define DELIMS "_*^~+-="

static int
dosurround(const char *b, const char *e, int n)
{
	const char *p, *start, *stop;
	char ch, after;
	int explicit_open = 0; /* {_ or {* */
	int consumed_open = 0; /* extra chars consumed for { */
	int k;

	if (n) return 0;

	/* check for explicit opener {_ {* {~ {^ {+ {- {= */
	if (*b == '{' && b + 1 < e && (b[1] == '_' || b[1] == '*'
	    || b[1] == '~' || b[1] == '^'
	    || b[1] == '+' || b[1] == '-' || b[1] == '=')) {
		ch = b[1];
		explicit_open = 1;
		consumed_open = 1;
		after = (b + 2 < e) ? b[2] : 0;
	} else {
		ch = *b;
		if (ch != '_' && ch != '*' && ch != '~' && ch != '^') return 0;
		/* _} is an explicit closer without opener — skip, will be literal */
		if (b + 1 < e && b[1] == '}') return 0;
		after = (b + 1 < e) ? b[1] : 0;
	}

	/* djot opener rule: character after marker is not whitespace
	 * (explicit openers bypass this rule) */
	if (!explicit_open && isws(after)) return 0;

	/* handle runs: N identical delimiters matched by N closers */
	int run = 0;
	if (!explicit_open) {
		run = leadc(b, e, ch);
		if (run > 1) {
			const char *rp = b + run;
			while (rp + run <= e) {
				if (*rp != ch) { rp++; continue; }
				int crun = leadc(rp, e, ch);
				if (crun >= run) {
					char bb = (rp > b + run) ? rp[-1] : 0;
					if (!isws(bb) && rp > b + run) {
						const char *tag = surround_tag(ch);
						char *sa;
						const char *end;
						int j;
						end = scan_inline_attrs(rp + run, e, &sa);
						/* attributes go on the outermost tag */
						for (j = 0; j < run; j++)
							open_tag(tag, j ? NULL : sa);
						process(b + run, rp, 0);
						for (j = 0; j < run; j++)
							close_tag(tag);
						free(sa);
						return end - b;
					}
				}
				rp += crun;
			}
		}
		/* No `ch` after the run: no closer possible. Emit run as
		 * literal and skip past it; otherwise process() would call
		 * dosurround on each char in the run, scanning to e each
		 * time — O(N^2) for long delim runs. */
		if (b + run >= e || !memchr(b + run, ch, (size_t)(e - b - run))) {
			int j;
			for (j = 0; j < run; j++) oputc(ch);
			return run;
		}
	}

	/* find matching close (single delimiter)
	 * Track inner openers so the closest opener wins when
	 * multiple openers compete for the same closer.
	 *
	 * Known divergence, shared with doquote: this counts openers of
	 * `ch` only, so an inner opener that a pair of a *different* kind
	 * has already cleared still claims our closer. syntax.md's
	 * precedence rule says it should not -- in `*a _b *c_ d*` the `_`
	 * pair closes first, which clears the inner `*`, and djot.js
	 * pairs the outer `*`s. Skipping nested pairs is not a fix: in
	 * `_a *b_ c*` the `*` pair must NOT be skipped, and telling the
	 * two apart needs to know which pair closes first, which is
	 * global left-to-right information this per-delimiter scan does
	 * not have. Getting it right means one pass over all delimiter
	 * kinds recording matches, then emitting -- djot.js's shape, not
	 * this one. No corpus file is affected. */
	start = b + 1 + consumed_open;
	k = (int)(strchr(DELIMS, ch) - DELIMS);
	if (explicit_open || sc.s_nc_e[k] != e || b < sc.s_nc_b[k]) {
	int inner_openers = 0;
	int seen_nondelim = 0;
	/* Cache the scan as failed for every later opener when it reached
	 * e, saw no closer at all, and skipped no `ch` inside a code span,
	 * autolink or URL: a later scan inspects a subset of the same
	 * positions. (doinlineattr consumes an attribute block whole, so
	 * no later opener starts inside one.) */
	int cacheable = !explicit_open;
	for (p = start; p < e; p++) {
		if (*p != ch) seen_nondelim = 1;
		if (*p == '\\' && p + 1 < e) { p++; continue; }
		/* skip explicit openers {_ and closers _} that aren't ours */
		if (*p == '{' && p + 1 < e && p[1] == ch) {
			p++; /* skip the { and the delimiter will be skipped by loop */
			continue;
		}
		/* an attribute block is no text: its quotes and braces
		 * are not delimiters */
		if (*p == '{') {
			const char *q = attrs_end(p, e);
			if (q) {
				p = q - 1;
				continue;
			}
		}
		if (*p == '`') { /* skip code spans */
			const char *q = skip_code_span(p, e);
			if (!q) break;
			if (memchr(p, ch, q - p)) cacheable = 0;
			p = q - 1;
			continue;
		}
		/* stop at ]( — emphasis shouldn't span across link syntax */
		if (*p == ']' && p + 1 < e && p[1] == '(')
			break;
		if (*p == '<') { /* skip autolinks */
			const char *q = p + 1;
			while (q < e && *q != '>' && *q != '<' && *q != '\n') q++;
			if (q < e && *q == '>' &&
			    (memchr(p+1, ':', q-p-1) || memchr(p+1, '@', q-p-1))) {
				if (memchr(p, ch, q - p)) cacheable = 0;
				p = q;
				continue;
			}
		}
		/* skip [text](url) only if url contains our delimiter */
		if (*p == '[') {
			/* No matching `]` at all → cannot form a link, skip the
			 * scans below. Without this, `*[[[[...` (no `]`) is
			 * O(N^2) inside dosurround. */
			{
				ptrdiff_t idx;
				build_bracket_match(sc.base, e);
				idx = p - sc.base;
				if (idx >= 0 && idx < sc.bm_end - sc.bm_base
				    && sc.bm_match[idx] < 0)
					continue;
			}
			/* Quick check: any `](` ahead? If not, this `[` cannot
			 * start a link form — skip the depth walk below. */
			int has_paren_close = 0;
			{
				const char *r = p + 1;
				while ((r = memchr(r, ']', e - r))) {
					if (r + 1 < e && r[1] == '(') {
						has_paren_close = 1; break;
					}
					r++;
				}
			}
			if (!has_paren_close) continue;
			/* find ] and check for (url) */
			int depth = 1;
			const char *q = p + 1;
			int has_delim = 0;
			while (q < e && depth > 0) {
				if (*q == '\\' && q + 1 < e) { q += 2; continue; }
				if (*q == '[') depth++;
				if (*q == ']') depth--;
				if (*q == ch) has_delim = 1;
				q++;
			}
			if (q < e && *q == '(' && has_delim) {
				/* check if link completes — if not, stop scanning */
				int d2 = 1;
				const char *q2 = q + 1;
				while (q2 < e && d2 > 0) {
					if (*q2 == '(') d2++;
					if (*q2 == ')') d2--;
					q2++;
				}
				if (d2 != 0) break; /* incomplete link: stop emphasis scan */
				/* complete link with delim in text: don't skip */
			} else if (q < e && *q == '(' && !has_delim) {
				/* skip the url part only */
				const char *u = q;
				depth = 1; q++;
				while (q < e && depth > 0) {
					if (*q == '(') depth++;
					if (*q == ')') depth--;
					q++;
				}
				if (memchr(u, ch, q - u)) cacheable = 0;
				p = q - 1;
				continue;
			}
		}
		if (*p == ch) {
			int is_closer = 0, is_opener = 0;
			int explicit_close = (p + 1 < e && p[1] == '}');

			/* explicit openers only match explicit closers */
			if (explicit_open && !explicit_close) continue;
			if (!explicit_open && explicit_close) continue;

			/* check closer validity */
			if (explicit_close) {
				if (p > start) is_closer = 1;
			} else {
				char bb = (p > start) ? p[-1] : 0;
				if (p > start && !isws(bb))
					is_closer = 1;
			}

			/* check opener validity (char after not whitespace) */
			if (!explicit_open) {
				char aa = (p + 1 < e) ? p[1] : 0;
				if (p + 1 < e && !isws(aa))
					is_opener = 1;
			}

			if (p == start) { is_closer = 0; is_opener = 1; }
			if (is_closer) cacheable = 0;

			if (is_closer && inner_openers > 0) {
				/* a closer opener claims this closer */
				inner_openers--;
				continue;
			}
			if (is_closer) {
				/* reject if content is all delimiter chars */
				if (!explicit_open && !seen_nondelim) continue;
				stop = p;
				{
					const char *tag = surround_tag(ch);
					char *sa;
					const char *aend = scan_inline_attrs(
					    stop + 1 + (explicit_close ? 1 : 0),
					    e, &sa);
					open_tag(tag, sa);
					process(start, stop, 0);
					close_tag(tag);
					free(sa);
					return aend - b;
				}
			}
			if (is_opener)
				inner_openers++;
		}
	}
	if (cacheable && p >= e) { sc.s_nc_e[k] = e; sc.s_nc_b[k] = b; }
	}
	/* Single-delim scan failed. For run >= 3 the inner_openers logic
	 * is the same regardless of where in the run we start, so no inner
	 * position can succeed either. Emit run as literal to avoid
	 * O(N^2) repeated scans by process(). (For run<=2 inner positions
	 * may still succeed, so we leave those to the next dosurround.) */
	if (run >= 3) {
		int j;
		for (j = 0; j < run; j++) oputc(ch);
		return run;
	}
	return 0;
}

static void
emit_url(const char *b, const char *e)
{
	for (; b < e; b++) {
		/* collapse whitespace runs containing a newline */
		if (*b == ' ' || *b == '\t' || *b == '\n' || *b == '\r') {
			const char *s = b;
			int nl = 0;
			while (b < e && (*b == ' ' || *b == '\t'
			    || *b == '\n' || *b == '\r')) {
				if (*b == '\n' || *b == '\r') nl = 1;
				b++;
			}
			if (!nl) owrite(s, b - s);
			b--;
			continue;
		}
		if (*b == '\\' && b + 1 < e && isasciipunct(b[1]))
			b++;	/* the escape drops, the character stays */
		aprint(b, b + 1);
	}
}

/* An image's opening, up to its alt attribute's value: the text of its
 * description. In text mode that text goes out instead, as the tag will
 * be dropped. */
static void
img_alt(const char *t, const char *te)
{
	struct buf alt;

	if (textmode) {
		process(t, te, 0);
		oputs("<img alt=\"");
		return;
	}
	oputs("<img alt=\"");
	if (text_is_source(t, te)) {
		aprint(t, te);
		return;
	}
	memset(&alt, 0, sizeof alt);
	inline_text(t, te, &alt);
	aprint(alt.s, alt.s + alt.len);
	free(alt.s);
}

static int
dolink(const char *b, const char *e, int n)
{
	const char *p, *q, *text, *textend, *dest, *destend;
	int img, depth;
	const char *url;
	int urllen;

	if (n) return 0;
	img = 0;
	p = b;
	if (*p == '!' && p + 1 < e && p[1] == '[') { img = 1; p++; }
	if (*p != '[') return 0;

	/* Find matching `]` via the precomputed bracket-match table. Without
	 * this, inputs with many unmatched `[` (e.g. `[[[[...[](`) cause an
	 * O(N) depth walk per `[`, total O(N^2). */
	build_bracket_match(sc.base, e);
	{
		ptrdiff_t idx = p - sc.base;
		long mi;
		if (idx < 0 || idx >= sc.bm_end - sc.bm_base) return 0;
		mi = sc.bm_match[idx];
		if (mi < 0) return 0;
		q = sc.base + mi;
	}

	/* footnote reference [^label]. The label may span lines and is
	 * whitespace-normalized, like a reference label; the definition
	 * side normalizes too, so the two meet in the middle. */
	if (img && p + 1 < e && p[1] == '^')
		return 0;	/* a footnote reference after a literal `!` */
	if (p + 1 < e && p[1] == '^') {
		const char *fl = p + 2;
		int ll = q - fl, fi, found = -1, first, num;
		char *lcpy;
		if (textmode)	/* no text, and no number taken */
			return q + 1 - b;
		lcpy = malloc(ll + 1);
		if (!lcpy) die("malloc");
		ll = normalize_label(fl, ll, lcpy);
		for (fi = 0; fi < nfootnotes; fi++) {
			if (footnotes[fi].labellen == ll
			    && !memcmp(footnotes[fi].label, lcpy, ll)) {
				found = fi;
				break;
			}
		}
		/* if not found, create an empty footnote entry */
		if (found < 0) {
			GROWA(footnotes, nfootnotes, cap_fn);
			found = nfootnotes;
			footnotes[found].label = lcpy;
			footnotes[found].labellen = ll;
			footnotes[found].content = NULL;
			footnotes[found].contentlen = 0;
			footnotes[found].used = 0;
			footnotes[found].num = 0;
			nfootnotes++;
		} else {
			free(lcpy);
		}
		first = !footnotes[found].num;
		footnotes[found].used = 1;
		if (first)
			footnotes[found].num = ++footnote_counter;
		num = footnotes[found].num;
		if (first)
			oprintf("<a id=\"fnref%d\" href=\"#fn%d\" role=\"doc-noteref\"><sup>%d</sup></a>",
			    num, num, num);
		else
			oprintf("<a href=\"#fn%d\" role=\"doc-noteref\"><sup>%d</sup></a>",
			    num, num);
		return q + 1 - b;
	}

	text = p + 1;
	textend = q;
	q++; /* past ] */

	if (q < e && *q == '(') {
		dest = q + 1;
		depth = 1;
		for (q = dest; q < e; q++) {
			if (*q == '\\' && q + 1 < e) { q++; continue; }
			if (*q == '(') depth++;
			if (*q == ')' && --depth == 0) break;
		}
		if (q >= e) return 0;
		destend = q;
		while (dest < destend && isws(*dest)) dest++;
		while (destend > dest && isws(destend[-1])) destend--;
		{
			char *sa;
			const char *aend = scan_inline_attrs(q + 1, e, &sa);
			if (img) {
				img_alt(text, textend);
				oputs("\" src=\"");
				emit_url(dest, destend);
				oputc('"');
				attr_emit(sa);
				oputs(">");
			} else {
				oputs("<a href=\"");
				emit_url(dest, destend);
				oputc('"');
				attr_emit(sa);
				oputs(">");
				process(text, textend, 0);
				oputs("</a>");
			}
			free(sa);
			return aend - b;
		}
	}
	if (q < e && *q == '[') {
		/* reference link [text][ref] */
		const char *ref = q + 1;
		for (q = ref; q < e && *q != ']'; q++)
			if (*q == '\\' && q + 1 < e) q++;
		if (q >= e) return 0;
		const char *refend = q;
		const char *label = ref;
		int labellen = refend - ref;
		struct buf lt;	/* an empty label is the text's text */
		int blank;	/* the label normalizes away */
		memset(&lt, 0, sizeof lt);
		if (labellen == 0) {
			label = text;
			labellen = textend - text;
			if (!text_is_source(text, textend)) {
				inline_text(text, textend, &lt);
				label = lt.s;
				labellen = lt.len;
			}
		}
		{
			int ri = findref(label, labellen, 0, nrefs, &url, &urllen);
			blank = isblankline(label, label + labellen);
			free(lt.s);
			if (ri) {
				/* inline {attrs} after ] override the definition's */
				char *inline_attr, *rattr;
				const char *k;
				int rcap = 0;
				const char *aend = scan_inline_attrs(q + 1, e,
				    &inline_attr);
				if (aend > q + 1) q = aend - 1;
				/* djot.js takes each of the definition's
				 * attributes the link does not set, then the
				 * link's own */
				rattr = NULL;
				pensure(&rattr, &rcap, 1);
				rattr[0] = '\0';
				for (k = refs[ri-1].attrs; k && *k; ) {
					const char *v = k + strlen(k) + 1;
					if (!attr_find(inline_attr, k))
						attr_put(&rattr, &rcap, k, v, ATTR_SET);
					k = v + strlen(v) + 1;
				}
				attr_merge(&rattr, &rcap, inline_attr);
				if (img) {
					img_alt(text, textend);
					oputs("\" src=\"");
					emit_url(url, url + urllen);
					oputc('"');
					attr_emit(rattr);
					oputs(">");
				} else {
					oputs("<a href=\"");
					emit_url(url, url + urllen);
					oputc('"');
					attr_emit(rattr);
					oputs(">");
					process(text, textend, 0);
					oputs("</a>");
				}
				free(inline_attr);
				free(rattr);
				return q + 1 - b;
			}
		}
		/* No matching ref: a link without href, and an image
		 * without src -- or alt, which djot.js leaves out for a
		 * label it looked up in vain. In text mode an image's
		 * text counts either way. */
		{
			char *sa;
			const char *aend = scan_inline_attrs(q + 1, e, &sa);
			if (aend > q + 1) q = aend - 1;
			if (img && blank) {
				img_alt(text, textend);
				oputc('"');
			} else if (img) {
				if (textmode)
					process(text, textend, 0);
				oputs("<img");
			} else {
				oputs("<a");
			}
			attr_emit(sa);
			oputc('>');
			if (!img) {
				process(text, textend, 0);
				oputs("</a>");
			}
			free(sa);
		}
		return q + 1 - b;
	}
	/* span syntax [text]{.class #id ...} — may span lines */
	if (q < e && *q == '{') {
		char *sa;
		const char *aend = scan_inline_attrs(q, e, &sa);
		/* a span is only a span when a valid attribute follows;
		 * otherwise the brackets stay literal, as syntax.md says.
		 * djot.js differs: `[t]{bad syntax}` gives an empty <span>
		 * around t and leaves the braces as text. */
		if (!sa) return 0;
		oputs("<span");
		attr_emit(sa);
		oputc('>');
		process(text, textend, 0);
		oputs("</span>");
		free(sa);
		return aend - b;
	}
	return 0;
}

static int
doautolink(const char *b, const char *e, int n)
{
	const char *p;

	if (n || *b != '<') return 0;
	for (p = b + 1; p < e && *p != '>' && *p != '<' && *p != '\n'; p++);
	if (p >= e || *p != '>') return 0;
	if (!memchr(b + 1, ':', p - b - 1) && !memchr(b + 1, '@', p - b - 1))
		return 0;
	{
		char *sa;
		const char *aend = scan_inline_attrs(p + 1, e, &sa);
		if (memchr(b + 1, '@', p - b - 1) && !memchr(b + 1, ':', p - b - 1)) {
			oputs("<a href=\"mailto:");
			hprint(b + 1, p);
			oputs("\"");
		} else {
			oputs("<a href=\"");
			emit_url(b + 1, p);
			oputs("\"");
		}
		attr_emit(sa);
		oputs(">");
		hprint(b + 1, p);
		oputs("</a>");
		free(sa);
		return aend - b;
	}
}

/* Smart quotes are inline containers (syntax.md, "Precedence"), not
 * glyph substitutions, so a matched pair makes any delimiter inside it
 * literal. Matching therefore mirrors dosurround: find the closer the
 * nearest opener claims, then recurse on the interior. That recursion
 * is what keeps the `_`s in `"_"_` from pairing across the closing
 * quote. An unmatched quote falls back to its default glyph, left for
 * `"` and right for `'`. Shares dosurround's cross-kind limitation;
 * see the note on its scan. */
static int
doquote(const char *b, const char *e, int n)
{
	const char *p, *start, *d, *lq, *rq, *dflt;
	char ch, before, after;
	int explicit_open = 0, consumed_open = 0;
	int can_open, inner_openers = 0, sawclose = 0, ci;
	const char *last_push = NULL;

	if (n) return 0;

	if (*b == '{' && b + 1 < e && (b[1] == '"' || b[1] == '\'')) {
		explicit_open = 1;
		consumed_open = 1;
	}
	d = b + consumed_open;
	ch = *d;
	if (ch != '"' && ch != '\'') return 0;
	ci = (ch == '\'');
	lq = ci ? "\xe2\x80\x98" : "\xe2\x80\x9c";
	rq = ci ? "\xe2\x80\x99" : "\xe2\x80\x9d";
	dflt = ci ? rq : lq;
	if (textmode)	/* a pair has no text, a lone quote its own */
		lq = rq = dflt = ci ? "'" : "\"";

	before = (d > sc.base) ? d[-1] : 0;
	after = (d + 1 < e) ? d[1] : 0;

	/* `"}` can only close, and unmatched it takes the right glyph.
	 * Marked both ways, the open marker wins for matching and the `}`
	 * stays literal, but the glyph still flips once -- away from the
	 * kind's default, so `{"}` is right and `{'}` is left. Either way
	 * two bytes go. */
	if (after == '}') {
		oputs(explicit_open ? (ci ? lq : rq) : rq);
		return 2;
	}

	if (explicit_open)
		can_open = 1;
	else if (!ci)
		can_open = !isws(after);
	else
		can_open = !isws(after) && (d == sc.base
		    || before == ' ' || before == '\t' || before == '\r'
		    || before == '\n' || before == '"' || before == '\''
		    || before == '-' || before == '(' || before == '[');
	if (!can_open) { oputs(dflt); return 1; }
	if (sc.q_nc_e[ci] == e && d >= sc.q_nc_b[ci]) {
		oputs(explicit_open ? lq : dflt);
		return 1 + consumed_open;
	}

	start = d + 1;
	for (p = start; p < e; p++) {
		int explicit_close, is_closer, is_opener;
		char pb, pa;
		if (*p == '\\' && p + 1 < e) { p++; continue; }
		if (*p == '`') { /* skip code spans */
			const char *q = skip_code_span(p, e);
			if (!q) break;
			p = q - 1;
			continue;
		}
		/* an explicitly marked opener is not ours to match */
		if (*p == '{' && p + 1 < e && p[1] == ch) { p++; continue; }
		if (*p == '{') {	/* nor is anything in attributes */
			const char *q = attrs_end(p, e);
			if (q) p = q - 1;
			continue;
		}
		if (*p != ch) continue;
		explicit_close = (p + 1 < e && p[1] == '}');
		if (!explicit_open != !explicit_close) continue;
		pb = (p > sc.base) ? p[-1] : 0;
		pa = (p + 1 < e) ? p[1] : 0;
		is_closer = explicit_close || !isws(pb);
		is_opener = !isws(pa) && (!ci || pb == ' ' || pb == '\t'
		    || pb == '\r' || pb == '\n' || pb == '"' || pb == '\''
		    || pb == '-' || pb == '(' || pb == '[');
		/* Adjacent to the opener it would claim encloses nothing.
		 * djot.js refuses those, and the refused closer then opens
		 * instead -- it does not fall through to an opener further
		 * out, which is what makes `""""` four left quotes. */
		if (p - 1 == (inner_openers > 0 ? last_push : d))
			is_closer = 0;
		if (is_closer) sawclose = 1;
		if (is_closer && inner_openers > 0) { inner_openers--; continue; }
		if (is_closer) {
			if (!textmode) oputs(lq);
			process(start, p, 0);
			if (!textmode) oputs(rq);
			return (p + 1 + (explicit_close ? 1 : 0)) - b;
		}
		if (is_opener) { inner_openers++; last_push = p; }
	}
	/* No closer ahead at all means no later opener needs to look
	 * either, which keeps `'a 'a 'a ...` from being O(N^2). */
	if (!sawclose) { sc.q_nc_e[ci] = e; sc.q_nc_b[ci] = d; }
	oputs(explicit_open ? lq : dflt);
	return 1 + consumed_open;
}

/* {attrs} that no element before them claimed. djot.js attaches them
 * to the preceding inline; for a run of text that means its last word,
 * which is already in the output: wrap it in a span. Attributes with
 * no word to take them -- after a space, or after an element whose parser left them --
 * are dropped, as djot.js drops what it cannot render. */
static int
doinlineattr(const char *b, const char *e)
{
	const char *q;
	char *a;
	int w;

	q = scan_inline_attrs(b, e, &a);
	if (!a) return 0;
	/* Opening a paragraph, a block spanning lines is one that failed
	 * as block attributes, and djot.js leaves it as text
	 * (attributes.test). */
	if (b == para_start && memchr(b, '\n', attrs_end(b, e) - b)) {
		free(a);
		return 0;
	}
	for (w = olen; w > sc.txt_at && !isws(obuf[w - 1]); w--)
		;
	if (w < olen && a[0]) {
		int o = olen, tlen;
		char *tag;

		oputs("<span");
		attr_emit(a);
		oputc('>');
		/* rotate the tag from the end to the word's start */
		tlen = olen - o;
		if (!(tag = malloc(tlen))) die("malloc");
		memcpy(tag, obuf + o, tlen);
		memmove(obuf + w + tlen, obuf + w, o - w);
		memcpy(obuf + w, tag, tlen);
		free(tag);
		oputs("</span>");
		sc.txt_at = olen;
	}
	free(a);
	return q - b;
}

static int
doreplace(const char *b, const char *e, int n)
{
	int run, em, en;
	if (n) return 0;

	/* inline comment: {% ... %} — consume without output. Single
	 * line only; multi-line {% %} is handled at block level by doattr. */
	if (*b == '{' && b + 1 < e && b[1] == '%') {
		const char *q = b + 2;
		while (q < e && *q != '\n') {
			if (*q == '%' && q + 1 < e && q[1] == '}')
				return q + 2 - b;
			q++;
		}
		return 0;
	}

	/* {X...} where X is not a known opener: output literally to prevent
	 * smart replacement of contents (e.g. {1--} should not become {1–}) */
	if (*b == '{' && b + 1 < e
	    && b[1] != '_' && b[1] != '*' && b[1] != '~' && b[1] != '^'
	    && b[1] != '+' && b[1] != '-' && b[1] != '='
	    && b[1] != '\'' && b[1] != '"'
	    && b[1] != '#' && b[1] != '.' && b[1] != '%'
	    && !isalpha((unsigned char)b[1])) {
		if (!(sc.nc_e == e && b >= sc.nc_b && b < sc.nc_eol)) {
			const char *q = b + 1;
			/* not past another `{`, which may open attributes */
			while (q < e && *q != '}' && *q != '\n' && *q != '{')
				q++;
			if (q < e && *q == '}') {
				hprint(b, q + 1);
				return q + 1 - b;
			}
			/* scan stopped at `\n` or e without finding `}`: cache
			 * the run so later `{`s on this line short-circuit. */
			if (q >= e || *q == '\n') {
				sc.nc_e = e;
				sc.nc_b = b;
				sc.nc_eol = q;
			}
		}
	}

	if (*b == '-' && b + 1 < e && b[1] == '-') {
		run = leadc(b, e, '-');
		em = 0; en = 0;
		if (run % 3 == 0)      { em = run / 3; }
		else if (run % 3 == 1) { en = 2; em = (run - 4) / 3; }
		else if (run % 2 == 0) { en = run / 2; }
		else                   { en = 1; em = (run - 2) / 3; }
		if (textmode) {
			owrite(b, run);
			return run;
		}
		while (em-- > 0) oputs("\xe2\x80\x94");
		while (en-- > 0) oputs("\xe2\x80\x93");
		return run;
	}

	if (e - b >= 3 && !strncmp(b, "...", 3)) {
		oputs(textmode ? "..." : "\xe2\x80\xa6");
		return 3;
	}

	/* a symbol, :name:, renders as written but has no text */
	if (textmode && *b == ':') {
		const char *q = b + 1;
		while (q < e && (isalnum((unsigned char)*q) || *q == '_'
		    || *q == '+' || *q == '-'))
			q++;
		if (q > b + 1 && q < e && *q == ':')
			return q + 1 - b;
	}


	/* spaces before hard break: consume "ws \ ws newline" as <br>.
	 * Mid-run spaces skip the forward scan: the previous iteration
	 * (one space earlier in the same run) already concluded — without
	 * this, a long run of spaces is O(N^2). */
	if ((*b == ' ' || *b == '\t') && !n
	    && !(b > sc.base && (b[-1] == ' ' || b[-1] == '\t'))) {
		const char *q = b;
		while (q < e && (*q == ' ' || *q == '\t')) q++;
		if (q < e && *q == '\\') {
			const char *r = q + 1;
			if (r == e) {	/* a break ending the content */
				oputs("<br>\n");
				return r - b;
			}
			while (r < e && (*r == ' ' || *r == '\t')) r++;
			if (r < e && (*r == '\n' || *r == '\r')) {
				if (*r == '\r' && r + 1 < e && r[1] == '\n') r++;
				oputs("<br>\n");
				return r + 1 - b;
			}
		}
	}

	if (*b == '&') { oputs("&amp;"); return 1; }
	if (*b == '<') { oputs("&lt;"); return 1; }
	if (*b == '>') { oputs("&gt;"); return 1; }

	return 0;
}

static void
process(const char *b, const char *e, int newblock)
{
	const char *p;
	struct scan save = sc;
	int affected, o0;
	int allow_block = newblock;

	memset(&sc, 0, sizeof sc);
	sc.base = b;
	sc.txt_at = olen;
	for (p = b; p < e; ) {
		if (newblock) {
			int had_blank = 0;
			while (p < e) {
				const char *le = eol(p, e);
				if (!isblankline(p, le)) break;
				had_blank = 1;
				p = le;
			}
			if (p >= e) break;	/* trailing blank lines only */
			if (had_blank && has_pending())
				clear_pending();
		}

		affected = 0;
		o0 = olen;
		if (newblock) {
			/* dispatch block parsers by first non-space byte */
			const char *q = p;
			while (q < e && (*q == ' ' || *q == '\t')) q++;
			if (q < e) {
				switch ((unsigned char)*q) {
				case '{': affected = doattr(p, e, 1); break;
				case '[': affected = dorefdef(p, e, 1); break;
				case '#': affected = doheading(p, e, 1); break;
				case '>': affected = doblockquote(p, e, 1); break;
				case '`':
				case '~': affected = docodefence(p, e, 1); break;
				case ':':
					if (!(affected = dodiv(p, e, 1)))
						affected = dodeflist(p, e, 1);
					break;
				case '*':
				case '-':
					if (!(affected = dothematicbreak(p, e, 1)))
						affected = dolist(p, e, 1);
					break;
				case '+':
				case '(':
				case '0': case '1': case '2': case '3': case '4':
				case '5': case '6': case '7': case '8': case '9':
					affected = dolist(p, e, 1);
					break;
				case '|': affected = dotable(p, e, 1); break;
				default:
					if ((*q >= 'a' && *q <= 'z')
					    || (*q >= 'A' && *q <= 'Z'))
						affected = dolist(p, e, 1);
					break;
				}
			}
			if (!affected)
				affected = doparagraph(p, e, 1);
		} else {
			/* dispatch inline parsers by first byte */
			switch ((unsigned char)*p) {
			case '\\':
			case '\n':
				affected = dolinebreak(p, e, 0);
				break;
			case '`':
			case '$':
				affected = docode(p, e, 0);
				break;
			case '_':
			case '*':
			case '~':
			case '^':
				affected = dosurround(p, e, 0);
				break;
			case '{':
				if (!(affected = dosurround(p, e, 0))
				    && !(affected = doquote(p, e, 0))
				    && !(affected = doinlineattr(p, e)))
					affected = doreplace(p, e, 0);
				break;
			case '[':
			case '!':
				affected = dolink(p, e, 0);
				break;
			case '<':
				if (!(affected = doautolink(p, e, 0)))
					affected = doreplace(p, e, 0);
				break;
			case '\'':
			case '"':
				affected = doquote(p, e, 0);
				break;
			case ':':	/* a symbol, which has no text */
				if (textmode)
					affected = doreplace(p, e, 0);
				break;
			case '-':
			case '.':
			case ' ':
			case '\t':
			case '&':
			case '>':
				affected = doreplace(p, e, 0);
				break;
			}
		}

		if (affected) {
			/* An element or a substituted glyph ends the run of
			 * text that inline attributes attach to; escaping a
			 * character into an entity does not. */
			if (!newblock && olen > o0 && (obuf[o0] == '<'
			    || (unsigned char)obuf[o0] >= 0x80))
				sc.txt_at = olen;
			p += abs(affected);
		} else {
			oputc(*p++);
		}

		if (allow_block && p < e && p[0] == '\n' && p + 1 < e && p[1] == '\n')
			newblock = 1;
		else
			newblock = affected < 0;
	}
	free(sc.bm_match);
	sc = save;
}

static struct buf urlbuf;

static void
urlbuf_add(const char *b, const char *e)
{
	for (; b < e; b++)
		if (*b != '\n' && *b != '\r' && *b != ' ' && *b != '\t')
			buf_addc(&urlbuf, *b);
}

/* pre-scan: collect reference defs, footnote defs, and heading auto-refs */
static void
prescan(const char *b, const char *e)
{
	const char *p, *line, *label;
	int labellen, sp;
	/* deferred heading refs: added only if no explicit ref exists */
	struct hdef { struct buf raw; const char *line; };
	struct hdef *hdefs = NULL;
	int nhdefs = 0, cap_hdefs = 0;
	struct lazy z;		/* where each line opens a block, if it does */
	const char *fed = b, *le, *q;

	memset(&z, 0, sizeof z);
	line = b;
	while (line < e) {
		/* the lines a definition or heading took, then this one */
		for (q = fed; q < line; q = le) {
			le = eol(q, line);
			lazy_line(&z, q, le);
		}
		le = eol(line, e);
		fed = le;
		if (z.st == 1 && !z.nq && !z.col && !z.flen
		    && !isblankline(line, le)) {
			line = le;	/* lazy_line's commonest case, inline */
			continue;
		}
		lazy_line(&z, line, le);
		/* a footnote's content is gathered only outside containers */
		p = z.fn && z.fn == line + spaces(line, le) ? z.fn : z.start;
		if (!p || isblankline(p, le)) {
			line = le;
			continue;
		}
		sp = p - line;

		/* footnote definition: [^label]: content (may span multiple indented lines) */
		if (p + 2 < e && p[0] == '[' && p[1] == '^') {
			const char *fl = p + 2;
			const char *fp = fl;
			while (fp < e && *fp != ']' && *fp != '\n') fp++;
			if (fp < e && *fp == ']' && fp + 1 < e && fp[1] == ':') {
				int ll = fp - fl;
				fp += 2;
				while (fp < e && (*fp == ' ' || *fp == '\t')) fp++;
				/* collect first line content */
				struct buf fn;
				memset(&fn, 0, sizeof fn);
				{
					const char *cend = trim_end(fp, eol(line, e));
					buf_add(&fn, fp, cend - fp);
				}
				line = eol(line, e);
				/* collect continuation lines (blank or indented by 2+) */
				while (line < e) {
					if (isblankline(line, eol(line, e))) {
						buf_addc(&fn, '\n');
						line = eol(line, e);
						continue;
					}
					int csp = spaces(line, e);
					if (csp < 2) break;
					if (fn.len > 0)
						buf_addc(&fn, '\n');
					const char *le = eol(line, e);
					const char *lp = line + 2;
					const char *lend = trim_end(lp, le);
					buf_add(&fn, lp, lend - lp);
					line = eol(line, e);
				}
				while (fn.len > 0 && fn.s[fn.len-1] == '\n') fn.len--;
				buf_end(&fn);
				if (ll > 0) {
					char *lcpy = malloc(ll);
					if (!lcpy) die("malloc");
					ll = normalize_label(fl, ll, lcpy);
					GROWA(footnotes, nfootnotes, cap_fn);
					footnotes[nfootnotes].label = lcpy;
					footnotes[nfootnotes].labellen = ll;
					footnotes[nfootnotes].content = fn.s;
					footnotes[nfootnotes].contentlen = fn.len;
					footnotes[nfootnotes].used = 0;
					footnotes[nfootnotes].num = 0;
					nfootnotes++;
				} else {
					free(fn.s);
				}
				continue;
			}
		}

		/* reference definition: [label]: url */
		if (p < e && *p == '[') {
			p++;
			label = p;
			while (p < e && *p != ']' && *p != '\n') p++;
			if (p < e && *p == ']') {
				labellen = p - label;
				p++;
				if (p < e && *p == ':') {
					p++;
					while (p < e && (*p == ' ' || *p == '\t')) p++;
					urlbuf.len = 0;
					if (p < e && *p != '\n') {
						const char *us = p;
						const char *ue = us;
						while (ue < e && *ue != ' ' && *ue != '\t'
						    && *ue != '\n') ue++;
						/* reject ref def if URL chunk has trailing
						 * non-whitespace content (spec: no internal
						 * whitespace in URL chunks) */
						{
							const char *tr = ue;
							while (tr < e && (*tr == ' ' || *tr == '\t'))
								tr++;
							if (tr < e && *tr != '\n') {
								line = eol(line, e);
								continue;
							}
						}
						urlbuf_add(us, ue);
					}
					const char *nextline = eol(line, e);
					while (refdef_cont(nextline, e, sp)) {
						int ns = spaces(nextline, e);
						const char *le = eol(nextline, e);
						urlbuf_add(nextline + ns, le);
						nextline = le;
					}
					if (labellen > 0) {
						GROWA(refs, nrefs, cap_refs);
						char *u = malloc(urlbuf.len + 1);
						if (u) {
							if (urlbuf.len > 0)
								memcpy(u, urlbuf.s, urlbuf.len);
							u[urlbuf.len] = '\0';
						}
						char *nbuf = malloc(labellen);
						if (!nbuf) die("malloc");
						refs[nrefs].normlen =
						    normalize_label(label, labellen, nbuf);
						refs[nrefs].norm = nbuf;
						refs[nrefs].url = u;
						refs[nrefs].urllen = urlbuf.len;
						refs[nrefs].attrs = NULL;
						prev_line_attrs(line, b, &refs[nrefs].attrs);
						if (!refs[nrefs].attrs) {
							refs[nrefs].attrs = malloc(1);
							if (refs[nrefs].attrs)
								refs[nrefs].attrs[0] = '\0';
						}
						nrefs++;
					}
					/* its lines hold no inline content */
					line = fed = nextline;
					z.st = 0;
					continue;
				}
			}
		}

		/* heading: defer auto-reference until after all explicit refs */
		{
			struct buf hb;
			int lvl;
			const char *hend = *p == '#'
			    ? heading_scan(p, e, &lvl, &hb) : NULL;
			if (hend) {
				if (hb.len > 0) {
					GROWA(hdefs, nhdefs, cap_hdefs);
					hdefs[nhdefs].raw = hb;
					hdefs[nhdefs].line = line;
					nhdefs++;
				} else {
					free(hb.s);
				}
				line = hend;
				continue;
			}
		}

		line = eol(line, e);
	}

	/* register heading auto-refs; explicit refs shadow these at lookup */
	{
		int hi;
		int href_start = nrefs;
		for (hi = 0; hi < nhdefs; hi++) {
			/* djot.js labels the reference, and slugs the id,
			 * with the heading's text, not its source */
			struct buf t;
			memset(&t, 0, sizeof t);
			inline_text(hdefs[hi].raw.s,
			    hdefs[hi].raw.s + hdefs[hi].raw.len, &t);
			free(hdefs[hi].raw.s);
			if (findref(t.s, t.len, href_start, nrefs, NULL, NULL)) {
				free(t.s);
				continue;
			}
			char *hattrs = NULL;
			const char *custom_id;
			prev_line_attrs(hdefs[hi].line, b, &hattrs);
			custom_id = hattrs ? attr_find(hattrs, "id") : NULL;
			char idbuf[256];
			int idn;
			if (custom_id && custom_id[0]) {
				idn = strlen(custom_id);
				if (idn > (int)sizeof(idbuf) - 2) idn = sizeof(idbuf) - 2;
				memcpy(idbuf, custom_id, idn);
				idbuf[idn] = '\0';
			} else {
				idn = make_slug(t.s, t.len, idbuf, sizeof(idbuf));
			}
			if (idn) {
				int ulen = idn + 1;
				char *u = malloc(ulen + 1);
				if (u) {
					u[0] = '#';
					memcpy(u + 1, idbuf, idn);
					u[ulen] = '\0';
					GROWA(refs, nrefs, cap_refs);
					char *nbuf = malloc(t.len + 1);
					if (!nbuf) die("malloc");
					refs[nrefs].normlen = normalize_label(
					    t.s, t.len, nbuf);
					refs[nrefs].norm = nbuf;
					refs[nrefs].url = u;
					refs[nrefs].urllen = ulen;
					refs[nrefs].attrs = malloc(1);
					if (refs[nrefs].attrs)
						refs[nrefs].attrs[0] = '\0';
					nrefs++;
				}
			}
			free(hattrs);
			free(t.s);
		}
	}
	free(hdefs);
}

static void
emit_endnotes(void)
{
	int i, any = 0;

	for (i = 0; i < nfootnotes; i++)
		if (footnotes[i].used) { any = 1; break; }
	if (!any) return;

	/* sort by sequential number to emit in reference order */
	oputs("<section role=\"doc-endnotes\">\n<hr>\n<ol>\n");
	{
		int num;
		for (num = 1; num <= footnote_counter; num++) {
			for (i = 0; i < nfootnotes; i++)
				if (footnotes[i].used && footnotes[i].num == num)
					break;
			if (i >= nfootnotes) continue;

			oprintf("<li id=\"fn%d\">\n", num);
			if (footnotes[i].contentlen > 0) {
				const char *fc = footnotes[i].content;
				int fcl = footnotes[i].contentlen;
				/* single scan: detect blocks and find last paragraph */
				int has_blocks = 0;
				const char *lastpara = fc;
				{
					const char *sp;
					for (sp = fc; sp < fc + fcl; ) {
						const char *le = eol(sp, fc + fcl);
						if (isblankline(sp, le)) {
							has_blocks = 1;
							const char *after = skip_blanks(le, fc + fcl);
							if (after < fc + fcl)
								lastpara = after;
							sp = after;
						} else {
							const char *tp = sp;
							while (tp < le && *tp == ' ') tp++;
							if (tp < le && (*tp == '`' || *tp == '~')
							    && leadc(tp, le, *tp) >= 3)
								has_blocks = 1;
							sp = le;
						}
					}
				}
				if (has_blocks) {
					int save_cont = in_container;
					in_container = 1;
					{
						/* emit everything before last paragraph */
						if (lastpara > fc)
							process(fc, lastpara, 1);
						/* check if last paragraph is a block element (code fence etc.) */
						const char *lp = lastpara;
						while (lp < fc + fcl && *lp == ' ') lp++;
						int last_is_block = 0;
						if (lp < fc + fcl && (*lp == '`' || *lp == '~')
						    && leadc(lp, fc + fcl, *lp) >= 3)
							last_is_block = 1;
						if (last_is_block) {
							process(lastpara, fc + fcl, 1);
							oprintf("<p><a href=\"#fnref%d\" role=\"doc-backlink\">\xe2\x86\xa9\xef\xb8\x8e</a></p>\n", num);
						} else {
							/* last paragraph: emit inline with backlink */
							const char *pe = trim_end(lastpara, fc + fcl);
							while (lastpara < pe && (*lastpara == ' ' || *lastpara == '\t'))
								lastpara++;
							oputs("<p>");
							process(lastpara, pe, 0);
							oprintf("<a href=\"#fnref%d\" role=\"doc-backlink\">\xe2\x86\xa9\xef\xb8\x8e</a>", num);
							oputs("</p>\n");
						}
						in_container = save_cont;
					}
				} else {
					/* content is indented relative to the
					 * definition; the leading run is layout,
					 * not text */
					while (fcl > 0 && (*fc == ' ' || *fc == '\t')) {
						fc++;
						fcl--;
					}
					oputs("<p>");
					process(fc, fc + fcl, 0);
					oprintf("<a href=\"#fnref%d\" role=\"doc-backlink\">\xe2\x86\xa9\xef\xb8\x8e</a>", num);
					oputs("</p>\n");
				}
			} else {
				oprintf("<p><a href=\"#fnref%d\" role=\"doc-backlink\">\xe2\x86\xa9\xef\xb8\x8e</a></p>\n", num);
			}
			oputs("</li>\n");
		}
	}
	oputs("</ol>\n</section>\n");
}

int
cdjot_convert(FILE *out, const char *buf, size_t len)
{
	int i;

	/* init state — pre-size output buffer to ~2x input (HTML output is
	 * typically 1.5-3x source size); avoids most reallocs on big inputs. */
	olen = 0;
	ocap = (int)(len * 2);
	if (ocap < 4096) ocap = 4096;
	obuf = malloc(ocap);
	if (!obuf) die("malloc");
	refs = NULL; nrefs = 0; cap_refs = 0;
	footnotes = NULL; nfootnotes = 0; cap_fn = 0;
	footnote_counter = 0;
	nsections = 0;
	in_container = 0;
	tight = 0;
	id_ht = NULL; id_ht_sz = 0; id_ht_cnt = 0;
	memset(&urlbuf, 0, sizeof urlbuf);
	memset(&sc, 0, sizeof sc);	/* process() re-zeroes it per call */
	bm_stack = NULL;
	bm_stack_cap = 0;

	cap_pattr = 16;
	pending_attrs = malloc(cap_pattr);
	if (!pending_attrs) die("malloc");
	pending_attrs[0] = '\0';

	prescan(buf, buf + len);
	process(buf, buf + len, 1);

	close_sections(0);
	emit_endnotes();

	if (olen > 0) fwrite(obuf, 1, olen, out);
	free(obuf);
	obuf = NULL; olen = 0; ocap = 0;

	for (i = 0; i < nrefs; i++) {
		free(refs[i].norm);
		free((char *)refs[i].url);
		free(refs[i].attrs);
	}
	free(refs);
	for (i = 0; i < nfootnotes; i++) {
		free(footnotes[i].label);
		free(footnotes[i].content);
	}
	free(footnotes);
	for (i = 0; i < id_ht_sz; i++)
		free(id_ht[i].key);
	free(id_ht);
	free(urlbuf.s);
	free(pending_attrs);
	free(bm_stack);

	refs = NULL; footnotes = NULL; id_ht = NULL;
	pending_attrs = NULL;
	bm_stack = NULL; bm_stack_cap = 0;

	return 0;
}

#ifndef CDJOT_NO_MAIN
static char *
readall(FILE *f, int *outlen)
{
	char *buf = NULL;
	int len = 0, cap = 0, n;
	struct stat st;

	/* If the fd backs a regular file, fstat tells us the size and we can
	 * allocate exactly once. Otherwise (pipe, terminal) fall through to
	 * doubling growth. */
	if (fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
		cap = st.st_size + 1;
		buf = malloc(cap);
		if (!buf) die("malloc");
		while ((n = fread(buf + len, 1, cap - len, f)) > 0)
			len += n;
		if (!ferror(f)) {
			*outlen = len;
			return buf;
		}
		free(buf);
		*outlen = 0;
		return NULL;
	}

	do {
		cap = cap ? cap * 2 : BUFSIZ;
		buf = realloc(buf, cap);
		if (!buf) die("malloc");
		n = fread(buf + len, 1, cap - len, f);
		len += n;
	} while (n > 0);
	if (ferror(f)) {
		free(buf);
		*outlen = 0;
		return NULL;
	}
	*outlen = len;
	return buf;
}

int
main(int argc, char *argv[])
{
	int i, ret = 0;

	signal(SIGPIPE, SIG_DFL);

	for (i = 1; i < argc; i++) {
		if (!strcmp("-v", argv[i]) || !strcmp("--version", argv[i])) {
			fprintf(stderr, "cdjot 0.1\n");
			return 0;
		} else if (!strcmp("-h", argv[i]) || !strcmp("--help", argv[i])) {
			fprintf(stderr,
				"cdjot - convert djot to HTML\n"
				"\n"
				"Usage: %s [-hv] [file ...]\n"
				"\n"
				"Example:\n"
				"  printf '# hi\\n' | %s\n"
				"\n"
				"Options:\n"
				"  -h, --help     show this help\n"
				"  -v, --version  show version\n",
				argv[0], argv[0]);
			return 0;
		} else if (!strcmp("--", argv[i])) {
			i++;
			break;
		} else if (argv[i][0] == '-' && argv[i][1] != '\0') {
			fprintf(stderr, "Usage: %s [-hv] [file ...]\n", argv[0]);
			return 2;
		} else {
			break;
		}
	}

	if (i >= argc) {
		/* no file arguments: read stdin */
		int len;
		char *buf = readall(stdin, &len);
		if (!buf) {
			fprintf(stderr, "cdjot: read error\n");
			return 1;
		}
		cdjot_convert(stdout, buf, len);
		free(buf);
	} else {
		for (; i < argc; i++) {
			FILE *source;
			int len;
			char *buf;

			if (!strcmp("-", argv[i])) {
				source = stdin;
			} else {
				source = fopen(argv[i], "r");
				if (!source) {
					fprintf(stderr, "cdjot: cannot open '%s'\n", argv[i]);
					ret = 1;
					continue;
				}
			}
			buf = readall(source, &len);
			if (source != stdin)
				fclose(source);
			if (!buf) {
				fprintf(stderr, "cdjot: read error: '%s'\n", argv[i]);
				ret = 1;
				continue;
			}
			cdjot_convert(stdout, buf, len);
			free(buf);
		}
	}
	return ret;
}
#endif /* CDJOT_NO_MAIN */
