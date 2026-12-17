/* Writes PNG files (png_write.h): 8 bits a channel, no interlace, the filter with the smallest
 * sum for each row, LZ77 with hash chains and fixed Huffman codes. */
#include "png_write.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- output ---- */

typedef struct {
    u8 *p;
    size_t n, cap;
    u32 bits;
    int nbits;
    BOOL bad;
} Out;

static void Byte(Out *o, u8 b) {
    if (o->n == o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 1 << 16;
        u8 *p = (u8 *)realloc(o->p, cap);
        if (p == NULL) {
            o->bad = TRUE;
            return;
        }
        o->p = p;
        o->cap = cap;
    }
    o->p[o->n++] = b;
}

/* Writes n bits of v, lowest first, which is deflate's order for everything but Huffman codes. */
static void Bits(Out *o, u32 v, int n) {
    o->bits |= v << o->nbits;
    o->nbits += n;
    while (o->nbits >= 8) {
        Byte(o, (u8)o->bits);
        o->bits >>= 8;
        o->nbits -= 8;
    }
}

/* Writes a Huffman code of n bits, highest bit first. */
static void Code(Out *o, u32 code, int n) {
    u32 r = 0;
    int i;
    for (i = 0; i < n; i++) r |= ((code >> i) & 1) << (n - 1 - i);
    Bits(o, r, n);
}

/* Writes a literal or length symbol in the fixed code. */
static void Sym(Out *o, int s) {
    if (s < 144) Code(o, 0x30u + (u32)s, 8);
    else if (s < 256) Code(o, 0x190u + (u32)(s - 144), 9);
    else if (s < 280) Code(o, (u32)(s - 256), 7);
    else Code(o, 0xC0u + (u32)(s - 280), 8);
}

static const u16 kLenBase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const u8 kLenExtra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const u16 kDistBase[30] = { 1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                   193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const u8 kDistExtra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static void Match(Out *o, int len, int dist) {
    int i;
    for (i = 28; kLenBase[i] > len; i--) {}
    Sym(o, 257 + i);
    if (kLenExtra[i]) Bits(o, (u32)(len - kLenBase[i]), kLenExtra[i]);
    for (i = 29; kDistBase[i] > dist; i--) {}
    Code(o, (u32)i, 5);
    if (kDistExtra[i]) Bits(o, (u32)(dist - kDistBase[i]), kDistExtra[i]);
}

/* ---- deflate ---- */

#define HASH_BITS 15
#define WINDOW 32768
#define CHAIN 16

static u32 Hash(const u8 *p) {
    return ((u32)p[0] * 0x9E3779B1u ^ (u32)p[1] * 0x85EBCA6Bu ^ (u32)p[2] * 0xC2B2AE35u) >> (32 - HASH_BITS);
}

/* Writes `in` as a zlib stream. */
static void Deflate(Out *o, const u8 *in, size_t n) {
    int *head = (int *)malloc(sizeof(int) << HASH_BITS), *prev = (int *)malloc(sizeof(int) * WINDOW);
    size_t i = 0, k;
    u32 a = 1, b = 0;
    if (head == NULL || prev == NULL) {
        free(head);
        free(prev);
        o->bad = TRUE;
        return;
    }
    for (k = 0; k < ((size_t)1 << HASH_BITS); k++) head[k] = -1;
    Byte(o, 0x78);
    Byte(o, 0x5E);
    Bits(o, 1, 1); /* the last block */
    Bits(o, 1, 2); /* fixed codes */
    while (i < n) {
        int best = 0, bestD = 0;
        if (i + 3 <= n) {
            u32 h = Hash(in + i);
            int at = head[h], tries = CHAIN;
            size_t max = n - i < 258 ? n - i : 258;
            while (at >= 0 && i - (size_t)at <= WINDOW - 1 && tries-- > 0) {
                const u8 *x = in + at, *y = in + i;
                size_t l = 0;
                while (l < max && x[l] == y[l]) l++;
                if ((int)l > best) {
                    best = (int)l;
                    bestD = (int)(i - (size_t)at);
                    if (l == max) break;
                }
                if (prev[at & (WINDOW - 1)] >= at) break;
                at = prev[at & (WINDOW - 1)];
            }
        }
        if (best >= 3) {
            Match(o, best, bestD);
            for (k = 0; k < (size_t)best; k++, i++) {
                if (i + 3 <= n) {
                    u32 h = Hash(in + i);
                    prev[i & (WINDOW - 1)] = head[h];
                    head[h] = (int)i;
                }
            }
        } else {
            if (i + 3 <= n) {
                u32 h = Hash(in + i);
                prev[i & (WINDOW - 1)] = head[h];
                head[h] = (int)i;
            }
            Sym(o, in[i++]);
        }
    }
    Sym(o, 256);
    if (o->nbits) Bits(o, 0, 8 - o->nbits);
    for (k = 0; k < n; k++) { /* Adler-32 */
        a += in[k];
        b += a;
        if ((k & 4095) == 4095) {
            a %= 65521;
            b %= 65521;
        }
    }
    a %= 65521;
    b %= 65521;
    Byte(o, (u8)(b >> 8));
    Byte(o, (u8)b);
    Byte(o, (u8)(a >> 8));
    Byte(o, (u8)a);
    free(head);
    free(prev);
}

/* ---- the file ---- */

static u32 sCrc[256];

static u32 Crc(u32 c, const u8 *p, size_t n) {
    size_t i;
    if (sCrc[1] == 0) {
        u32 k, j;
        for (k = 0; k < 256; k++) {
            u32 v = k;
            for (j = 0; j < 8; j++) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            sCrc[k] = v;
        }
    }
    for (i = 0; i < n; i++) c = sCrc[(c ^ p[i]) & 255] ^ (c >> 8);
    return c;
}

static BOOL Chunk(FILE *f, const char *type, const u8 *data, size_t n) {
    u8 h[8], t[4];
    u32 c;
    h[0] = (u8)(n >> 24);
    h[1] = (u8)(n >> 16);
    h[2] = (u8)(n >> 8);
    h[3] = (u8)n;
    memcpy(h + 4, type, 4);
    c = Crc(0xFFFFFFFFu, h + 4, 4);
    if (n) c = Crc(c, data, n);
    c = ~c;
    t[0] = (u8)(c >> 24);
    t[1] = (u8)(c >> 16);
    t[2] = (u8)(c >> 8);
    t[3] = (u8)c;
    return fwrite(h, 1, 8, f) == 8 && (n == 0 || fwrite(data, 1, n, f) == n) && fwrite(t, 1, 4, f) == 4;
}

static int Paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

/* Applies filter t to row `cur` (`up` is the row above, or NULL) into out. Returns the sum of the
 * output bytes' absolute values as signed numbers. The smallest sum tends to compress best. */
static u32 Filter(int t, const u8 *cur, const u8 *up, size_t n, u8 *out) {
    size_t i;
    u32 sum = 0;
    for (i = 0; i < n; i++) {
        int a = i >= 3 ? cur[i - 3] : 0, b = up ? up[i] : 0, c = up && i >= 3 ? up[i - 3] : 0, v;
        switch (t) {
        case 1: v = cur[i] - a; break;
        case 2: v = cur[i] - b; break;
        case 3: v = cur[i] - ((a + b) >> 1); break;
        case 4: v = cur[i] - Paeth(a, b, c); break;
        default: v = cur[i]; break;
        }
        out[i] = (u8)v;
        sum += (u32)abs((int)(signed char)(u8)v);
    }
    return sum;
}

/* ---- reading ---- */

typedef struct {
    const u8 *p;
    size_t n, pos;
    u32 bits;
    int nbits;
    BOOL bad;
} In;

static u32 Get(In *in, int n) {
    u32 v;
    while (in->nbits < n) {
        if (in->pos >= in->n) {
            in->bad = TRUE;
            return 0;
        }
        in->bits |= (u32)in->p[in->pos++] << in->nbits;
        in->nbits += 8;
    }
    v = in->bits & ((1u << n) - 1);
    in->bits >>= n;
    in->nbits -= n;
    return v;
}

/* A canonical Huffman code: the number of codes of each length, and the symbols in code order. */
typedef struct {
    u16 count[16], sym[288];
} Huff;

static void HuffMake(Huff *h, const u8 *len, int n) {
    u16 off[16];
    int i;
    memset(h->count, 0, sizeof h->count);
    for (i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    off[1] = 0;
    for (i = 1; i < 15; i++) off[i + 1] = (u16)(off[i] + h->count[i]);
    for (i = 0; i < n; i++)
        if (len[i]) h->sym[off[len[i]]++] = (u16)i;
}

static int HuffGet(In *in, const Huff *h) {
    int code = 0, first = 0, index = 0, len;
    for (len = 1; len < 16; len++) {
        int count = h->count[len];
        code |= (int)Get(in, 1);
        if (in->bad) return -1;
        if (code - count < first) return h->sym[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    in->bad = TRUE;
    return -1;
}

/* Decompresses the zlib stream at p into out (cap bytes). Returns the number of bytes written. */
static size_t Inflate(const u8 *p, size_t n, u8 *out, size_t cap) {
    static const u8 kOrder[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    In in;
    size_t o = 0;
    int last;
    memset(&in, 0, sizeof in);
    if (n < 2) return 0;
    in.p = p + 2;
    in.n = n - 2;
    do {
        int type;
        last = (int)Get(&in, 1);
        type = (int)Get(&in, 2);
        if (type == 0) {
            u32 len;
            in.bits = 0;
            in.nbits = 0;
            if (in.pos + 4 > in.n) return o;
            len = in.p[in.pos] | ((u32)in.p[in.pos + 1] << 8);
            in.pos += 4;
            if (in.pos + len > in.n || o + len > cap) return o;
            memcpy(out + o, in.p + in.pos, len);
            in.pos += len;
            o += len;
        } else if (type == 1 || type == 2) {
            Huff lit, dist;
            u8 len[320];
            int i;
            if (type == 1) {
                for (i = 0; i < 144; i++) len[i] = 8;
                for (; i < 256; i++) len[i] = 9;
                for (; i < 280; i++) len[i] = 7;
                for (; i < 288; i++) len[i] = 8;
                HuffMake(&lit, len, 288);
                for (i = 0; i < 30; i++) len[i] = 5;
                HuffMake(&dist, len, 30);
            } else {
                int nl = (int)Get(&in, 5) + 257, nd = (int)Get(&in, 5) + 1, nc = (int)Get(&in, 4) + 4;
                Huff cl;
                u8 cll[19];
                if (nl > 286 || nd > 30) return o;
                memset(cll, 0, sizeof cll);
                for (i = 0; i < nc; i++) cll[kOrder[i]] = (u8)Get(&in, 3);
                HuffMake(&cl, cll, 19);
                for (i = 0; i < nl + nd;) {
                    int s = HuffGet(&in, &cl), rep = 0, v = 0;
                    if (s < 0) return o;
                    if (s < 16) {
                        len[i++] = (u8)s;
                        continue;
                    }
                    if (s == 16) {
                        if (i == 0) return o;
                        v = len[i - 1];
                        rep = 3 + (int)Get(&in, 2);
                    } else if (s == 17) {
                        rep = 3 + (int)Get(&in, 3);
                    } else {
                        rep = 11 + (int)Get(&in, 7);
                    }
                    if (i + rep > nl + nd) return o;
                    while (rep--) len[i++] = (u8)v;
                }
                HuffMake(&lit, len, nl);
                HuffMake(&dist, len + nl, nd);
            }
            for (;;) {
                int s = HuffGet(&in, &lit);
                if (s < 0) return o;
                if (s < 256) {
                    if (o >= cap) return o;
                    out[o++] = (u8)s;
                } else if (s == 256) {
                    break;
                } else {
                    int l, d, ds;
                    s -= 257;
                    if (s >= 29) return o;
                    l = kLenBase[s] + (int)Get(&in, kLenExtra[s]);
                    ds = HuffGet(&in, &dist);
                    if (ds < 0 || ds >= 30) return o;
                    d = kDistBase[ds] + (int)Get(&in, kDistExtra[ds]);
                    if ((size_t)d > o || o + (size_t)l > cap) return o;
                    while (l--) {
                        out[o] = out[o - (size_t)d];
                        o++;
                    }
                }
            }
        } else {
            return o;
        }
        if (in.bad) return o;
    } while (!last);
    return o;
}

u8 *Png_Read(const char *path, int *w, int *h) {
    static const u8 kSig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    FILE *f = fopen(path, "rb");
    u8 *file = NULL, *z = NULL, *raw = NULL, *out = NULL;
    size_t n = 0, zn = 0, pos, row, need;
    long size;
    int W = 0, H = 0, bpp = 0, y;
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 8 && size < (64L << 20) && fseek(f, 0, SEEK_SET) == 0) {
        file = (u8 *)malloc((size_t)size);
        if (file != NULL && fread(file, 1, (size_t)size, f) == (size_t)size) n = (size_t)size;
    }
    fclose(f);
    if (n < 8 || memcmp(file, kSig, 8) != 0) goto done;
    z = (u8 *)malloc(n);
    if (z == NULL) goto done;
    for (pos = 8; pos + 12 <= n;) {
        size_t len = ((size_t)file[pos] << 24) | ((size_t)file[pos + 1] << 16) | ((size_t)file[pos + 2] << 8) | file[pos + 3];
        const u8 *type = file + pos + 4, *data = file + pos + 8;
        if (len > n - pos - 12) goto done;
        if (memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            W = (int)(((u32)data[0] << 24) | ((u32)data[1] << 16) | ((u32)data[2] << 8) | data[3]);
            H = (int)(((u32)data[4] << 24) | ((u32)data[5] << 16) | ((u32)data[6] << 8) | data[7]);
            /* 8 bits a channel, RGB or RGBA, not interlaced */
            if (data[8] != 8 || (data[9] != 2 && data[9] != 6) || data[12] != 0) goto done;
            bpp = data[9] == 2 ? 3 : 4;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            memcpy(z + zn, data, len);
            zn += len;
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += len + 12;
    }
    if (bpp == 0 || W <= 0 || H <= 0 || W > 16384 || H > 16384) goto done;
    row = (size_t)W * (size_t)bpp;
    need = (row + 1) * (size_t)H;
    raw = (u8 *)malloc(need);
    out = (u8 *)malloc((size_t)W * (size_t)H * 4);
    if (raw == NULL || out == NULL || Inflate(z, zn, raw, need) != need) {
        free(out);
        out = NULL;
        goto done;
    }
    for (y = 0; y < H; y++) {
        u8 *cur = raw + (size_t)y * (row + 1) + 1, *up = y ? cur - (row + 1) : NULL, *d = out + (size_t)y * (size_t)W * 4;
        int t = cur[-1];
        size_t i;
        for (i = 0; i < row; i++) {
            int a = i >= (size_t)bpp ? cur[i - (size_t)bpp] : 0, b = up ? up[i] : 0, c = up && i >= (size_t)bpp ? up[i - (size_t)bpp] : 0;
            switch (t) {
            case 1: cur[i] = (u8)(cur[i] + a); break;
            case 2: cur[i] = (u8)(cur[i] + b); break;
            case 3: cur[i] = (u8)(cur[i] + ((a + b) >> 1)); break;
            case 4: cur[i] = (u8)(cur[i] + Paeth(a, b, c)); break;
            default: break;
            }
        }
        for (i = 0; i < (size_t)W; i++) {
            d[i * 4 + 0] = cur[i * (size_t)bpp + 0];
            d[i * 4 + 1] = cur[i * (size_t)bpp + 1];
            d[i * 4 + 2] = cur[i * (size_t)bpp + 2];
            d[i * 4 + 3] = bpp == 4 ? cur[i * 4 + 3] : 255;
        }
    }
    *w = W;
    *h = H;
done:
    free(file);
    free(z);
    free(raw);
    return out;
}

void Png_Free(u8 *rgba) {
    free(rgba);
}

BOOL Png_Write(const char *path, const u8 *px, int pitch, int w, int h, BOOL bgr) {
    static const u8 kSig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    size_t row = (size_t)w * 3, y, x;
    u8 *raw, *line, *prevLine, *tmp, ihdr[13];
    Out o;
    FILE *f;
    BOOL ok = FALSE;
    int t;
    if (w <= 0 || h <= 0) return FALSE;
    raw = (u8 *)malloc((row + 1) * (size_t)h);
    line = (u8 *)malloc(row * 3);
    if (raw == NULL || line == NULL) {
        free(raw);
        free(line);
        return FALSE;
    }
    prevLine = line + row;
    tmp = line + row * 2;
    for (y = 0; y < (size_t)h; y++) {
        const u8 *s = px + y * (size_t)pitch;
        u8 *d = raw + y * (row + 1);
        u32 best = 0xFFFFFFFFu;
        if (bgr) {
            for (x = 0; x < (size_t)w; x++) {
                line[x * 3 + 0] = s[x * 3 + 2];
                line[x * 3 + 1] = s[x * 3 + 1];
                line[x * 3 + 2] = s[x * 3 + 0];
            }
        } else {
            memcpy(line, s, row);
        }
        for (t = 0; t < 5; t++) {
            u32 sum = Filter(t, line, y ? prevLine : NULL, row, tmp);
            if (sum < best) {
                best = sum;
                d[0] = (u8)t;
                memcpy(d + 1, tmp, row);
            }
        }
        memcpy(prevLine, line, row);
    }
    memset(&o, 0, sizeof o);
    Deflate(&o, raw, (row + 1) * (size_t)h);
    free(raw);
    free(line);
    if (o.bad) {
        free(o.p);
        return FALSE;
    }
    f = fopen(path, "wb");
    if (f != NULL) {
        memset(ihdr, 0, sizeof ihdr);
        ihdr[0] = (u8)(w >> 24);
        ihdr[1] = (u8)(w >> 16);
        ihdr[2] = (u8)(w >> 8);
        ihdr[3] = (u8)w;
        ihdr[4] = (u8)(h >> 24);
        ihdr[5] = (u8)(h >> 16);
        ihdr[6] = (u8)(h >> 8);
        ihdr[7] = (u8)h;
        ihdr[8] = 8; /* bits a channel */
        ihdr[9] = 2; /* RGB */
        ok = fwrite(kSig, 1, 8, f) == 8 && Chunk(f, "IHDR", ihdr, 13) && Chunk(f, "IDAT", o.p, o.n) && Chunk(f, "IEND", NULL, 0);
        if (fclose(f) != 0) ok = FALSE;
        if (!ok) remove(path);
    }
    free(o.p);
    return ok;
}
