#ifndef NL_UPLOAD_H
#define NL_UPLOAD_H

/* HTTP/1.1 buffered uploads. Shared by the independently built HTTP and
 * legacy libraries. Offsets survive realloc; incomplete input stays intact. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    size_t te, te_len, header, pos, decoded;
} nl_upload_t;

static inline int nl_upload_eq(const char *s, size_t n, const char *lower) {
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!lower[i] || c != lower[i]) return 0;
    }
    return lower[n] == 0;
}

/* 0: no TE, 1: single chunked, -1: ambiguous/unsupported framing.
 * h includes the final CRLF CRLF. Never merge trailers into request headers. */
static inline int nl_upload_headers(nl_upload_t *u, const char *b, size_t h) {
    const char *end = b + h, *line = memchr(b, '\n', h);
    if (!line || memchr(b, 0, h)) return -1;
    int http11 = line - b >= 10 && !memcmp(line - 10, " HTTP/1.1\r", 10);
    int cl = 0, trailer = 0;
    const char *p = line + 1;
    while (p < end) {
        line = memchr(p, '\n', (size_t)(end - p));
        if (!line || line == p || line[-1] != '\r') return -1;
        const char *last = line - 1;
        if (last == p) break;
        const char *colon = memchr(p, ':', (size_t)(last - p));
        if (!colon || colon == p || memchr(p, '\r', (size_t)(last - p))) return -1;
        for (const char *q = p; q < colon; ++q)
            if ((unsigned char)*q <= 32 || (unsigned char)*q >= 127) return -1;
        size_t n = (size_t)(colon - p);
        if (n == 14 && nl_upload_eq(p, n, "content-length")) cl = 1;
        if (n == 7 && nl_upload_eq(p, n, "trailer")) trailer = 1;
        if (n == 17 && nl_upload_eq(p, n, "transfer-encoding")) {
            const char *v = colon + 1, *ve = last;
            while (v < ve && (*v == ' ' || *v == '\t')) ++v;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) --ve;
            if (u->te || !nl_upload_eq(v, (size_t)(ve - v), "chunked")) return -1;
            u->te = (size_t)(p - b);
            u->te_len = (size_t)(last - p);
        }
        p = line + 1;
    }
    if (!u->te) return 0;
    if (cl || trailer || !http11) return -1;
    u->header = u->pos = h;
    return 1;
}

/* 1 complete, 0 incomplete, -1 malformed, -2 exceeds wire budget. Only
 * re-read the current size line on short reads (at most 16 hex digits). */
static inline int nl_upload_scan(nl_upload_t *u, const char *b, size_t len, size_t limit) {
    for (;;) {
        size_t start = u->pos, p = start, size = 0;
        while (p < len && b[p] != '\r') {
            unsigned char c = (unsigned char)b[p++];
            unsigned d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return -1; /* no extensions, signs or whitespace */
            if (p - start > 16 || size > (SIZE_MAX - d) / 16) return -1;
            size = size * 16 + d;
        }
        if (p == len) return len >= limit ? -2 : 0;
        if (p == start) return -1;
        if (p >= limit || limit - p < 4 || size > limit - p - 4) return -2;
        if (len - p < 2) return 0;
        if (b[p + 1] != '\n') return -1;
        p += 2 + size;
        if (len <= p) return 0;
        if (b[p] != '\r') return -1;
        if (len - p < 2) return 0;
        if (b[p + 1] != '\n') return -1;
        u->pos = p + 2;
        u->decoded += size;
        if (!size) return u->pos == len ? 1 : -1; /* no pipelined tail */
    }
}

/* Commit only after the terminal empty line. Replace TE with exactly one
 * CL before dispatch so downstream handlers never see two framing modes. */
static inline int nl_upload_commit(const nl_upload_t *u, char *b, size_t *len) {
    char cl[48];
    int n = snprintf(cl, sizeof(cl), "Content-Length: %zu", u->decoded);
    if (n < 0 || (size_t)n > u->te_len) return -1;
    memcpy(b + u->te, cl, (size_t)n);
    size_t after = u->te + u->te_len;
    memmove(b + u->te + n, b + after, u->header - after);
    size_t src = u->header, dst = src - (u->te_len - (size_t)n);
    while (src < u->pos) {
        size_t size = 0;
        while (b[src] != '\r') {
            unsigned char c = (unsigned char)b[src++];
            size = size * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
        }
        src += 2;
        if (!size) break;
        memmove(b + dst, b + src, size);
        dst += size;
        src += size + 2;
    }
    *len = dst;
    b[dst] = 0;
    return 0;
}
#endif
