/* The save state buffer (state.h): blocks of an 8-byte tag, a 32-bit length and the data. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "state.h"

#define TAG_LEN 8

void hw_state_init_save(HwState *s)
{
    memset(s, 0, sizeof *s);
}

void hw_state_init_load(HwState *s, const u8 *data, size_t size)
{
    memset(s, 0, sizeof *s);
    s->loading = TRUE;
    s->buf = (u8 *)malloc(size ? size : 1);
    if (!s->buf) {
        hw_state_fail(s, "out of memory");
        return;
    }
    memcpy(s->buf, data, size);
    s->size = s->cap = size;
}

void hw_state_init_load_file(HwState *s, void *file, size_t size)
{
    memset(s, 0, sizeof *s);
    s->loading = TRUE;
    s->file = file;
    s->size = s->cap = size;
}

void hw_state_free(HwState *s)
{
    free(s->buf);
    s->buf = NULL;
    s->size = s->cap = s->pos = 0;
}

void hw_state_fail(HwState *s, const char *msg)
{
    if (s->error) return;
    s->error = TRUE;
    snprintf(s->message, sizeof s->message, "%s", msg);
}

static void put(HwState *s, const void *p, size_t n)
{
    if (s->error) return;
    if (s->size + n > s->cap) {
        size_t cap = s->cap ? s->cap : (8u << 20);
        u8 *nb;
        while (cap < s->size + n) cap *= 2;
        nb = (u8 *)realloc(s->buf, cap);
        if (!nb) {
            hw_state_fail(s, "out of memory");
            return;
        }
        s->buf = nb;
        s->cap = cap;
    }
    memcpy(s->buf + s->size, p, n);
    s->size += n;
}

static BOOL get(HwState *s, void *p, size_t n, size_t limit)
{
    if (s->error || s->pos + n > limit) {
        hw_state_fail(s, "snapshot ends early");
        memset(p, 0, n);
        return FALSE;
    }
    if (s->file) {
        if (fread(p, 1, n, (FILE *)s->file) != n) {
            hw_state_fail(s, "cannot read the snapshot");
            memset(p, 0, n);
            return FALSE;
        }
    } else {
        memcpy(p, s->buf + s->pos, n);
    }
    s->pos += n;
    return TRUE;
}

void hw_state_end(HwState *s)
{
    if (!s->inSection) return;
    s->inSection = FALSE;
    if (!s->loading) {
        u32 len;
        if (s->error) return;
        len = (u32)(s->size - s->sectionStart - 4);
        memcpy(s->buf + s->sectionStart, &len, 4);
    } else if (!s->error && s->pos != s->sectionEnd) {
        char msg[96];
        snprintf(msg, sizeof msg, "block '%.8s' has a different size in this build", s->tag);
        hw_state_fail(s, msg);
    }
}

void hw_state_section(HwState *s, const char *tag)
{
    char t[TAG_LEN];
    hw_state_end(s);
    memset(t, 0, sizeof t);
    strncpy(t, tag, TAG_LEN);
    memcpy(s->tag, t, TAG_LEN);
    s->inSection = TRUE;
    if (!s->loading) {
        u32 zero = 0;
        put(s, t, TAG_LEN);
        s->sectionStart = s->size;
        put(s, &zero, 4);
    } else {
        char have[TAG_LEN];
        u32 len;
        size_t at = s->pos;
        if (!get(s, have, TAG_LEN, s->size) || !get(s, &len, 4, s->size)) return;
        if (memcmp(have, t, TAG_LEN) != 0) {
            char msg[96];
            snprintf(msg, sizeof msg, "expected block '%.8s', found '%.8s'", t, have);
            hw_state_fail(s, msg);
            return;
        }
        s->sectionStart = at;
        s->sectionEnd = s->pos + len;
        if (s->sectionEnd > s->size) hw_state_fail(s, "snapshot ends early");
    }
}

void hw_state_bytes(HwState *s, void *p, size_t n)
{
    if (!s->loading) put(s, p, n);
    else get(s, p, n, s->inSection ? s->sectionEnd : s->size);
}

void hw_state_pad(HwState *s, size_t n)
{
    static const u8 zero[256];
    if (!s->loading) {
        while (n) {
            size_t k = n < sizeof zero ? n : sizeof zero;
            put(s, zero, k);
            n -= k;
        }
    } else if (!s->error) {
        size_t limit = s->inSection ? s->sectionEnd : s->size;
        if (s->pos + n > limit) hw_state_fail(s, "snapshot ends early");
        else if (s->file && fseek((FILE *)s->file, (long)n, SEEK_CUR) != 0) hw_state_fail(s, "cannot read the snapshot");
        else s->pos += n;
    }
}
