/* Lossless cropping of baseline JPEG files, see jpeg_crop.h */

#include "jpeg_crop.h"

#ifdef MODULE
#include "dryos.h"
#include "string.h"
#else
#include <string.h>
#endif

#define HOT __attribute__((optimize("O2")))
#define INLINE static inline __attribute__((always_inline))

int jpeg_crop_calc(int src_w, int src_h, int ratio_w, int ratio_h,
                   int align_x, int align_y, int *x, int *y, int *w, int *h)
{
    int cw = src_w;
    int ch = src_h;

    /* Round down to entire blocks, like Canon does (16:9 is 5472x3072). */
    int rx = align_x > 1 ? align_x : 2;
    int ry = align_y > 1 ? align_y : 2;

    if (src_w * ratio_h > src_h * ratio_w)
    {
        cw = src_h * ratio_w / ratio_h / rx * rx;
        if (cw < rx) cw = rx < src_w ? rx : src_w;
    }
    else
    {
        ch = src_w * ratio_h / ratio_w / ry * ry;
        if (ch < ry) ch = ry < src_h ? ry : src_h;
    }

    /* nearest allowed position to the center; rounding can't push the crop
     * outside, as long as we step back in that case */
    int cx = ((src_w - cw) / 2 + align_x / 2) / align_x * align_x;
    int cy = ((src_h - ch) / 2 + align_y / 2) / align_y * align_y;
    if (cx + cw > src_w) cx -= align_x;
    if (cy + ch > src_h) cy -= align_y;
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;

    *x = cx; *y = cy; *w = cw; *h = ch;

    /* ignore small differences, e.g. from rounding in an earlier crop */
    return src_w - cw >= 32 || src_h - ch >= 32;
}

/* ---------------------------------------------------------------- input */

static int refill(struct jpeg_crop *c)
{
    if (c->error) return 0;
    int n = c->read(c->ctx, c->in, c->buf_size);
    c->in_pos = 0;
    c->in_len = n > 0 ? n : 0;
    if (n <= 0) c->error = JPEG_CROP_ERR_READ;
    return n > 0;
}

INLINE int next_byte(struct jpeg_crop *c)
{
    if (c->in_pos >= c->in_len && !refill(c)) return -1;
    return c->in[c->in_pos++];
}

/* get n consecutive bytes in the input buffer */
static uint8_t *next_bytes(struct jpeg_crop *c, int n)
{
    if (n > c->buf_size) return 0;
    if (c->in_len - c->in_pos < n)
    {
        int left = c->in_len - c->in_pos;
        memmove(c->in, c->in + c->in_pos, left);
        c->in_pos = 0;
        c->in_len = left;
        while (c->in_len < n)
        {
            int r = c->read(c->ctx, c->in + c->in_len, c->buf_size - c->in_len);
            if (r <= 0)
            {
                c->error = JPEG_CROP_ERR_READ;
                return 0;
            }
            c->in_len += r;
        }
    }
    uint8_t *p = c->in + c->in_pos;
    c->in_pos += n;
    return p;
}

/* While coding a block, the state of the bit reader is kept in local variables,
 * as this is much faster. */
struct bits { uint32_t r; int n; };

static void __attribute__((noinline)) fill_bits_slow(struct jpeg_crop *c, struct bits *s)
{
    while (s->n <= 24)
    {
        int b = 0;
        if (!c->marker)
        {
            b = next_byte(c);
            if (b == 0xFF)
            {
                int m;
                do m = next_byte(c); while (m == 0xFF);
                if (m) c->marker = m;
            }
            if (b < 0 || c->marker)
            {
                if (!c->marker) c->marker = -1;
                b = 0;
            }
        }
        if (c->marker) c->padding += 8;
        s->r = (s->r << 8) | b;
        s->n += 8;
    }
}

/* make sure there are at least 25 bits in the bit buffer */
INLINE void fill_bits(struct jpeg_crop *c, struct bits *s)
{
    if (s->n > 24) return;
    if (__builtin_expect(!c->marker && c->in_len - c->in_pos >= 4, 1))
    {
        const uint8_t *p = c->in + c->in_pos;
        uint32_t r = s->r;
        int n = s->n;
        do
        {
            uint32_t b = *p;
            if (__builtin_expect(b == 0xFF, 0)) break;
            p++;
            r = (r << 8) | b;
            n += 8;
        }
        while (n <= 24);
        s->r = r;
        s->n = n;
        c->in_pos = p - c->in;
        if (n > 24) return;
    }
    uint32_t r = s->r;
    struct bits t = { r, s->n };
    fill_bits_slow(c, &t);
    *s = t;
}

INLINE uint32_t get_bits(struct bits *s, int n)
{
    s->n -= n;
    return (s->r >> s->n) & ((1u << n) - 1);
}

/* ---------------------------------------------------------------- output */

static void flush_out(struct jpeg_crop *c)
{
    if (c->out_len && !c->error && c->write(c->ctx, c->out, c->out_len))
        c->error = JPEG_CROP_ERR_WRITE;
    c->out_len = 0;
}

INLINE void put_byte(struct jpeg_crop *c, int b)
{
    if (c->out_len >= c->buf_size) flush_out(c);
    c->out[c->out_len++] = b;
}

static void put_bytes(struct jpeg_crop *c, const uint8_t *p, int n)
{
    while (n--) put_byte(c, *p++);
}

/* n <= 24; v must not have other bits set */
INLINE void put_bits(struct jpeg_crop *c, uint32_t v, int n)
{
    c->wbits = (c->wbits << n) | v;
    c->wcount += n;
    while (c->wcount >= 8)
    {
        c->wcount -= 8;
        int b = (c->wbits >> c->wcount) & 0xFF;
        put_byte(c, b);
        if (b == 0xFF) put_byte(c, 0);
    }
}

/* ---------------------------------------------------------------- headers */

static int get16(const uint8_t *p) { return (p[0] << 8) | p[1]; }
static void set16(uint8_t *p, int v) { p[0] = v >> 8; p[1] = v; }

static uint32_t exif_get(const uint8_t *p, int n, int le)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++)
        v = (v << 8) | p[le ? n - 1 - i : i];
    return v;
}

static void exif_set(uint8_t *p, int n, int le, uint32_t v)
{
    for (int i = 0; i < n; i++, v >>= 8)
        p[le ? i : n - 1 - i] = v;
}

struct ifd { uint8_t *t; int len, le; };

/* Find an entry of an IFD.  Returns a pointer to its value, with at least
 * "size" bytes, or NULL if it's not there or not valid. */
static uint8_t *ifd_find(struct ifd *d, uint32_t ifd, int tag, int size, int *type)
{
    static const uint8_t sizes[] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8 };

    if (ifd < 8 || ifd > (uint32_t) d->len - 2) return 0;
    int count = exif_get(d->t + ifd, 2, d->le);
    if (ifd + 2 + count * 12 + 4 > (uint32_t) d->len) return 0;

    for (int i = 0; i < count; i++)
    {
        uint8_t *e = d->t + ifd + 2 + i * 12;
        if ((int) exif_get(e, 2, d->le) != tag) continue;
        uint32_t ty = exif_get(e + 2, 2, d->le);
        uint32_t n = exif_get(e + 4, 4, d->le);
        if (ty >= sizeof(sizes) || n > 0xFFFF) return 0;
        n *= sizes[ty];
        if (n < (uint32_t) size) return 0;
        if (type) *type = ty;
        if (n <= 4) return e + 8;
        uint32_t pos = exif_get(e + 8, 4, d->le);
        if (pos > (uint32_t) d->len || n > d->len - pos) return 0;
        return d->t + pos;
    }
    return 0;
}

/* for a single number, SHORT or LONG */
static uint32_t ifd_number(struct ifd *d, uint32_t ifd, int tag)
{
    int type;
    uint8_t *p = ifd_find(d, ifd, tag, 2, &type);
    return !p ? 0 : type == 3 ? exif_get(p, 2, d->le) : type == 4 ? exif_get(p, 4, d->le) : 0;
}

static void ifd_set_number(struct ifd *d, uint32_t ifd, int tag, uint32_t v)
{
    int type;
    uint8_t *p = ifd_find(d, ifd, tag, 2, &type);
    if (p && type == 3) exif_set(p, 2, d->le, v);
    if (p && type == 4) exif_set(p, 4, d->le, v);
}

static int exif_open(struct ifd *d, uint8_t *t, int len)
{
    if (len < 6 + 8 || memcmp(t, "Exif\0\0", 6)) return 0;
    d->t = t + 6;
    d->len = len - 6;
    d->le = d->t[0] == 'I';
    return 1;
}

/* the date when the photo was taken, or NULL */
static const char *exif_date(uint8_t *t, int len, char *date)
{
    struct ifd d;
    if (!exif_open(&d, t, len)) return 0;
    uint32_t sub = ifd_number(&d, exif_get(d.t + 4, 4, d.le), 0x8769);
    uint8_t *p = ifd_find(&d, sub, 0x9003, 19, 0);
    if (!p) return 0;
    memcpy(date, p, 19);
    date[19] = 0;
    return date;
}

static int parse_huffman(struct jpeg_crop_huff *dc, struct jpeg_crop_huff *ac, int max,
                         const uint8_t *p, int len)
{
    while (len >= 17)
    {
        int class = p[0] >> 4;
        int id = p[0] & 15;
        if (class > 1 || id >= max) return JPEG_CROP_ERR_FORMAT;
        struct jpeg_crop_huff *t = class ? &ac[id] : &dc[id];
        memset(t, 0, sizeof(*t));

        int total = 0;
        for (int i = 1; i <= 16; i++) total += p[i];
        if (total > 256 || total + 17 > len) return JPEG_CROP_ERR_FORMAT;
        memcpy(t->symbols, p + 17, total);

        int code = 0;
        int k = 0;
        for (int n = 1; n <= 16; n++)
        {
            int count = p[n];
            if (code + count > (1 << n)) return JPEG_CROP_ERR_FORMAT;
            t->valoffset[n] = k - code;
            t->maxcode[n] = count ? code + count - 1 : -1;
            for (int i = 0; i < count; i++, k++, code++)
            {
                int s = t->symbols[k];
                t->code[s] = code;
                t->size[s] = n;
                if (n <= JPEG_CROP_LOOKUP_BITS)
                {
                    int shift = JPEG_CROP_LOOKUP_BITS - n;
                    for (int j = 0; j < (1 << shift); j++)
                        t->lookup[(code << shift) + j] = (n << 8) | s;
                }
            }
            code <<= 1;
        }
        t->valid = 1;
        p += 17 + total;
        len -= 17 + total;
    }
    return len ? JPEG_CROP_ERR_FORMAT : 0;
}

/* ------------------------------------------------------------- thumbnail */

/* We only replace thumbnails of the type that the cameras make: 160x120, 4:2:2.
 * Its headers are kept, we only write new coded data. */
static int parse_thumb(struct jpeg_crop *c, uint8_t *p, int len)
{
    int pos = 2;
    int have = 0;
    if (len < 4 || p[0] != 0xFF || p[1] != 0xD8) return 0;
    for (int i = 0; i < 2; i++) c->thumb.dc[i].valid = c->thumb.ac[i].valid = 0;

    while (1)
    {
        if (pos + 4 > len || p[pos] != 0xFF) return 0;
        int m = p[pos + 1];
        int n = get16(p + pos + 2) - 2;
        uint8_t *q = p + pos + 4;
        pos += 4 + n;
        if (n < 0 || pos > len) return 0;

        if (m == 0xDB)
        {
            for (; n >= 65; n -= 65, q += 65)
            {
                if (q[0] > 1) return 0;
                memcpy(c->thumb.quant[q[0]], q + 1, 64);
                for (int i = 1; i < 65; i++) if (!q[i]) return 0;
                have |= 1 << q[0];
            }
        }
        else if (m == 0xC4)
        {
            if (parse_huffman(c->thumb.dc, c->thumb.ac, 2, q, n)) return 0;
        }
        else if (m == 0xC0)
        {
            static const uint8_t expected[] = { 8, 0, 120, 0, 160, 3, 1, 0x21, 0, 2, 0x11, 1, 3, 0x11, 1 };
            if (n != 15 || memcmp(q, expected, 15)) return 0;
            have |= 4;
        }
        else if (m == 0xDA)
        {
            static const uint8_t expected[] = { 3, 1, 0, 2, 0x11, 3, 0x11, 0, 63, 0 };
            if (n != 10 || memcmp(q, expected, 10)) return 0;
            break;
        }
        else if (m < 0xE0)
        {
            return 0;
        }
    }
    if (have != 7) return 0;
    for (int i = 0; i < 2; i++)
        if (!c->thumb.dc[i].valid || !c->thumb.ac[i].valid) return 0;
    c->thumb.header = pos;
    return len - pos >= 4096;
}

/* prepare for collecting the DC values */
static int init_thumb(struct jpeg_crop *c)
{
    if (!c->sums || !c->patch) return 0;
    if (c->num_comp != 3 || c->comp[0].h != 2 || c->comp[0].v != 1) return 0;
    if (c->comp[1].h != 1 || c->comp[1].v != 1 || c->comp[2].h != 1 || c->comp[2].v != 1) return 0;
    int cells_w = c->w / 8, cells_h = c->h / 8;
    if (cells_w < 2 || cells_h < 1 || (cells_w & 1) || c->w % 8 || c->h % 8) return 0;
    if (cells_w > JPEG_CROP_MAX_CELLS || cells_h > JPEG_CROP_MAX_CELLS) return 0;

    const int W = JPEG_CROP_THUMB_W, H = JPEG_CROP_THUMB_H;
    int w = W, h = H;
    if (c->w * H > c->h * W) h = (c->h * W + c->w / 2) / c->w;
    else w = (c->w * H + c->h / 2) / c->h;
    if (w < 8) w = 8;
    if (h < 8) h = 8;
    c->thumb.w = w;
    c->thumb.h = h;
    c->thumb.x = (W - w) / 2;
    c->thumb.y = (H - h) / 2;

    /* the sums are 16-bit */
    if ((cells_w / w + 1) * (cells_h / h + 1) > 255) return 0;

    for (int i = 0; i < cells_w; i++)
        c->thumb.col[i] = c->thumb.x + (2 * i + 1) * w / (2 * cells_w);
    for (int i = 0; i < cells_w / 2; i++)
        c->thumb.ccol[i] = (c->thumb.x + (2 * i + 1) * w / cells_w) / 2;
    memset(c->sums, 0, sizeof(*c->sums));
    return 1;
}

INLINE void add_to_thumb(struct jpeg_crop *c, int comp, int x, int y)
{
    int v = ((c->comp[comp].dc_in * c->quant_dc[c->comp[comp].quant]) >> 3) + 128;
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    int row = c->thumb.row;
    if (y != c->thumb.row_y)
    {
        row = c->thumb.y + (2 * y + 1) * c->thumb.h / (2 * (c->h / 8));
        c->thumb.row_y = y;
        c->thumb.row = row;
    }
    if (comp == 0) c->sums->y[row][c->thumb.col[x]] += v;
    else c->sums->c[comp - 1][row][c->thumb.ccol[x]] += v;
}

/* Turn sums into averages.  In small pictures there is less than one value per
 * pixel, so take the nearest one. */
static void average(uint16_t *sums, int stride, int x0, int x1, int y0, int y1,
                    const uint8_t *cols, const uint8_t *rows)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            if (cols[x] && rows[y])
                sums[y * stride + x] /= cols[x] * rows[y];
    for (int y = y0; y < y1; y++)
    {
        for (int x = x0; x < x1; x++)
        {
            int sx = x, sy = y;
            while (sx > x0 && !cols[sx]) sx--;
            while (sx < x1 - 1 && !cols[sx]) sx++;
            while (sy > y0 && !rows[sy]) sy--;
            while (sy < y1 - 1 && !rows[sy]) sy++;
            if (sx != x || sy != y) sums[y * stride + x] = sums[sy * stride + sx];
        }
    }
}

static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* orthonormal DCT, 13 fractional bits */
static const int16_t dct[8][8] = {
    {  2896,  2896,  2896,  2896,  2896,  2896,  2896,  2896 },
    {  4017,  3406,  2276,   799,  -799, -2276, -3406, -4017 },
    {  3784,  1567, -1567, -3784, -3784, -1567,  1567,  3784 },
    {  3406,  -799, -4017, -2276,  2276,  4017,   799, -3406 },
    {  2896, -2896, -2896,  2896,  2896, -2896, -2896,  2896 },
    {  2276, -4017,   799,  3406, -3406,  -799,  4017, -2276 },
    {  1567, -3784,  3784, -1567, -1567,  3784, -3784,  1567 },
    {   799, -2276,  3406, -4017,  4017, -3406,  2276,  -799 },
};

static int bit_length(int v)
{
    if (v < 0) v = -v;
    return v ? 32 - __builtin_clz(v) : 0;
}

/* Encode one block of the thumbnail, with at most "last" coefficients.
 * Returns 0 if a value can't be encoded with the existing tables. */
static int encode_block(struct jpeg_crop *c, const uint16_t *src, int stride, int table,
                        int last, int *dc_prev)
{
    int tmp[64];
    int coef[64];
    for (int y = 0; y < 8; y++)
        for (int u = 0; u < 8; u++)
        {
            int s = 0;
            for (int x = 0; x < 8; x++) s += dct[u][x] * ((int) src[y * stride + x] - 128);
            tmp[y * 8 + u] = s >> 8;
        }
    for (int u = 0; u < 8; u++)
        for (int v = 0; v < 8; v++)
        {
            int s = 0;
            for (int y = 0; y < 8; y++) s += dct[v][y] * tmp[y * 8 + u];
            coef[v * 8 + u] = s;        /* 18 fractional bits */
        }

    const struct jpeg_crop_huff *dc = &c->thumb.dc[table];
    const struct jpeg_crop_huff *ac = &c->thumb.ac[table];
    int run = 0;
    for (int k = 0; k < 64; k++)
    {
        int q = c->thumb.quant[table][k];
        int s = (coef[zigzag[k]] + (1 << 13)) >> 14;    /* 4 fractional bits */
        int v = s < 0 ? -((-s + 8 * q) / (16 * q)) : (s + 8 * q) / (16 * q);

        if (k == 0)
        {
            int diff = v - *dc_prev;
            *dc_prev = v;
            int n = bit_length(diff);
            if (n > 11 || !dc->size[n]) return 0;
            put_bits(c, dc->code[n], dc->size[n]);
            if (n) put_bits(c, (diff < 0 ? diff - 1 : diff) & ((1 << n) - 1), n);
            continue;
        }
        if (!v || k >= last) { run++; continue; }
        for (; run > 15; run -= 16)
        {
            if (!ac->size[0xF0]) return 0;
            put_bits(c, ac->code[0xF0], ac->size[0xF0]);
        }
        int n = bit_length(v);
        int rs = (run << 4) | n;
        if (n > 10 || !ac->size[rs]) return 0;
        put_bits(c, ac->code[rs], ac->size[rs]);
        put_bits(c, (v < 0 ? v - 1 : v) & ((1 << n) - 1), n);
        run = 0;
    }
    if (run)
    {
        if (!ac->size[0]) return 0;
        put_bits(c, ac->code[0], ac->size[0]);
    }
    return 1;
}

/* The picture was written, now fill in the thumbnail.  On failure it stays
 * empty; that's not a reason to give up on the photo, but write errors are. */
static void write_thumb(struct jpeg_crop *c)
{
    const int W = JPEG_CROP_THUMB_W, H = JPEG_CROP_THUMB_H;
    int x0 = c->thumb.x, x1 = x0 + c->thumb.w;
    int y0 = c->thumb.y, y1 = y0 + c->thumb.h;
    int cx0 = x0 / 2, cx1 = (x1 + 1) / 2;

    uint8_t cols[JPEG_CROP_THUMB_W] = {0};
    uint8_t ccols[JPEG_CROP_THUMB_W / 2] = {0};
    uint8_t rows[JPEG_CROP_THUMB_H] = {0};
    for (int i = 0; i < c->w / 8; i++) cols[c->thumb.col[i]]++;
    for (int i = 0; i < c->w / 16; i++) ccols[c->thumb.ccol[i]]++;
    for (int i = 0; i < c->h / 8; i++) rows[y0 + (2 * i + 1) * c->thumb.h / (2 * (c->h / 8))]++;

    average(&c->sums->y[0][0], W, x0, x1, y0, y1, cols, rows);
    for (int i = 0; i < 2; i++)
        average(&c->sums->c[i][0][0], W / 2, cx0, cx1, y0, y1, ccols, rows);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W / 2; x++)
            if (y < y0 || y >= y1 || x < cx0 || x >= cx1)
                c->sums->c[0][y][x] = c->sums->c[1][y][x] = 128;

    /* it must fit in the space of the old one: drop fine detail if needed */
    static const uint8_t limits[] = { 64, 36, 21, 10, 3 };
    int max = c->thumb.size;
    int len = 0;
    for (int i = 0; i < (int) sizeof(limits); i++)
    {
        int dc[3] = { 0, 0, 0 };
        int ok = 1;
        c->out_len = 0;
        c->wbits = c->wcount = 0;
        for (int y = 0; y < H && ok; y += 8)
        {
            for (int x = 0; x < W && ok; x += 16)
            {
                int n = limits[i];
                ok = encode_block(c, &c->sums->y[y][x], W, 0, n, &dc[0])
                  && encode_block(c, &c->sums->y[y][x + 8], W, 0, n, &dc[0])
                  && encode_block(c, &c->sums->c[0][y][x / 2], W / 2, 1, n, &dc[1])
                  && encode_block(c, &c->sums->c[1][y][x / 2], W / 2, 1, n, &dc[2])
                  && c->out_len < max - 16;
            }
        }
        if (!ok) continue;
        if (c->wcount) put_bits(c, (1 << (8 - c->wcount)) - 1, 8 - c->wcount);
        put_byte(c, 0xFF);
        put_byte(c, 0xD9);
        len = c->out_len;
        break;
    }
    c->out_len = 0;
    c->wcount = 0;
    if (!len)
    {
        c->has_thumb = 0;
        return;
    }

    uint8_t total[4];
    exif_set(total, 4, c->thumb.len_le, c->thumb.header + len);
    if (c->patch(c->ctx, c->thumb.pos, c->out, len) ||
        c->patch(c->ctx, c->thumb.len_pos, total, 4))
        c->error = JPEG_CROP_ERR_WRITE;
}

/* Update the headers for the new size.  Never changes their length, and leaves
 * data alone if it's not what we expect.  pos = position of t in the file */
static void patch_exif(struct jpeg_crop *c, uint8_t *t, int len, int pos)
{
    struct ifd d;
    if (!exif_open(&d, t, len)) return;
    uint32_t ifd0 = exif_get(d.t + 4, 4, d.le);
    if (ifd0 < 8 || ifd0 > (uint32_t) d.len - 2) return;
    int count = exif_get(d.t + ifd0, 2, d.le);
    if (ifd0 + 2 + count * 12 + 4 > (uint32_t) d.len) return;
    uint8_t *link = d.t + ifd0 + 2 + count * 12;

    uint32_t sub = ifd_number(&d, ifd0, 0x8769);
    ifd_set_number(&d, sub, 0xA002, c->w);
    ifd_set_number(&d, sub, 0xA003, c->h);

    uint32_t ifd1 = exif_get(link, 4, d.le);
    uint32_t start = ifd_number(&d, ifd1, 0x201);
    uint32_t size = ifd_number(&d, ifd1, 0x202);
    int type = 0;
    uint8_t *len_field = ifd_find(&d, ifd1, 0x202, 4, &type);
    if (len_field && type == 4 && start && start < (uint32_t) d.len && size <= d.len - start
        && init_thumb(c) && parse_thumb(c, d.t + start, size))
    {
        c->has_thumb = 1;
        c->thumb.pos = pos + 6 + start + c->thumb.header;
        c->thumb.size = size - c->thumb.header;
        c->thumb.len_pos = pos + (len_field - t);
        c->thumb.len_le = d.le;
        c->thumb.row_y = -1;
        memset(d.t + start + c->thumb.header, 0, c->thumb.size);
        memset(len_field, 0, 4);
    }
    else
    {
        /* it would still show the full picture */
        exif_set(link, 4, d.le, 0);
    }

    /* Canon's notes */
    uint8_t *make = ifd_find(&d, ifd0, 0x10F, 6, 0);
    uint8_t *notes = ifd_find(&d, sub, 0x927C, 64, 0);
    if (make && notes && !memcmp(make, "Canon", 6))
    {
        uint32_t canon = notes - d.t;
        uint8_t *area = ifd_find(&d, canon, 0x13, 8, &type);
        if (area && type == 3 && c->has_thumb)
        {
            /* which part of the thumbnail isn't black */
            exif_set(area,     2, d.le, c->thumb.x);
            exif_set(area + 2, 2, d.le, c->thumb.x + c->thumb.w - 1);
            exif_set(area + 4, 2, d.le, c->thumb.y);
            exif_set(area + 6, 2, d.le, c->thumb.y + c->thumb.h - 1);
        }
        uint8_t *aspect = ifd_find(&d, canon, 0x9A, 20, &type);
        if (aspect && type == 4)
        {
            /* size and position of the picture inside the file: all of it */
            exif_set(aspect + 4,  4, d.le, c->w);
            exif_set(aspect + 8,  4, d.le, c->h);
            exif_set(aspect + 12, 4, d.le, 0);
            exif_set(aspect + 16, 4, d.le, 0);
        }
    }
}

/* ---------------------------------------------------------------- picture */

/* decode a Huffman symbol; its code and length are also returned */
INLINE int get_symbol(struct jpeg_crop *c, struct bits *b, const struct jpeg_crop_huff *t,
                      uint32_t *code, int *size)
{
    if (b->n < 16) fill_bits(c, b);
    int l = t->lookup[(b->r >> (b->n - JPEG_CROP_LOOKUP_BITS))
                      & ((1 << JPEG_CROP_LOOKUP_BITS) - 1)];
    if (__builtin_expect(l != 0, 1))
    {
        *size = l >> 8;
        *code = get_bits(b, l >> 8);
        return l & 0xFF;
    }

    for (int n = JPEG_CROP_LOOKUP_BITS + 1; n <= 16; n++)
    {
        int32_t v = (b->r >> (b->n - n)) & ((1 << n) - 1);
        if (t->maxcode[n] >= 0 && v <= t->maxcode[n])
        {
            b->n -= n;
            *size = n;
            *code = v;
            return t->symbols[(v + t->valoffset[n]) & 0xFF];
        }
    }
    c->error = JPEG_CROP_ERR_FORMAT;
    *size = 0;
    *code = 0;
    return 0;
}

INLINE void code_block(struct jpeg_crop *c, int comp, int keep)
{
    const struct jpeg_crop_huff *dc = &c->dc[c->comp[comp].dc_table];
    const struct jpeg_crop_huff *ac = &c->ac[c->comp[comp].ac_table];
    struct bits b = { c->rbits, c->rcount };
    uint32_t code;
    int size;

    int s = get_symbol(c, &b, dc, &code, &size);
    if (s)
    {
        if (s > 11) { c->error = JPEG_CROP_ERR_FORMAT; return; }
        if (b.n < s) fill_bits(c, &b);
        int v = get_bits(&b, s);
        if (v < (1 << (s - 1))) v -= (1 << s) - 1;
        c->comp[comp].dc_in += v;
    }

    if (keep)
    {
        int diff = c->comp[comp].dc_in - c->comp[comp].dc_out;
        c->comp[comp].dc_out = c->comp[comp].dc_in;
        int a = diff < 0 ? -diff : diff;
        s = a ? 32 - __builtin_clz(a) : 0;
        if (s > 11 || !dc->size[s])
        {
            /* this difference can't be written with this table */
            c->error = JPEG_CROP_ERR_UNSUP;
            return;
        }
        put_bits(c, dc->code[s], dc->size[s]);
        if (s) put_bits(c, (diff < 0 ? diff - 1 : diff) & ((1 << s) - 1), s);
    }

    for (int k = 1; k < 64; )
    {
        int rs = get_symbol(c, &b, ac, &code, &size);
        s = rs & 15;
        if (s)
        {
            k += (rs >> 4) + 1;
            if (b.n < s) fill_bits(c, &b);
            uint32_t v = get_bits(&b, s);
            if (keep)
            {
                if (size + s <= 24) put_bits(c, (code << s) | v, size + s);
                else { put_bits(c, code, size); put_bits(c, v, s); }
            }
        }
        else
        {
            if (keep) put_bits(c, code, size);
            if (rs != 0xF0) break;
            k += 16;
        }
        if (k > 64) { c->error = JPEG_CROP_ERR_FORMAT; break; }
    }
    c->rbits = b.r;
    c->rcount = b.n;
}

static void HOT copy_block(struct jpeg_crop *c, int comp) { code_block(c, comp, 1); }
static void HOT skip_block(struct jpeg_crop *c, int comp) { code_block(c, comp, 0); }

static int restart(struct jpeg_crop *c)
{
    /* the marker may not have been reached by the bit reader yet */
    while (!c->marker)
    {
        int b = next_byte(c);
        if (b < 0) return JPEG_CROP_ERR_READ;
        if (b == 0xFF)
        {
            int m;
            do m = next_byte(c); while (m == 0xFF);
            if (m > 0) c->marker = m;
            else return JPEG_CROP_ERR_FORMAT;
        }
        else return JPEG_CROP_ERR_FORMAT;
    }
    if (c->marker < 0xD0 || c->marker > 0xD7) return JPEG_CROP_ERR_FORMAT;
    c->marker = 0;
    c->padding = 0;
    c->rcount = 0;
    for (int i = 0; i < c->num_comp; i++) c->comp[i].dc_in = 0;
    return 0;
}

static int HOT copy_picture(struct jpeg_crop *c, int mcu_w, int mcu_h, int interval)
{
    int cols = (c->src_w + mcu_w - 1) / mcu_w;
    int x0 = c->x / mcu_w;
    int y0 = c->y / mcu_h;
    int x1 = (c->x + c->w + mcu_w - 1) / mcu_w;
    int y1 = (c->y + c->h + mcu_h - 1) / mcu_h;
    int todo = interval;

    for (int my = 0; my < y1; my++)
    {
        for (int mx = 0; mx < cols; mx++)
        {
            if (interval && todo-- == 0)
            {
                int err = restart(c);
                if (err) return err;
                todo = interval - 1;
            }
            int keep = my >= y0 && mx >= x0 && mx < x1;
            for (int i = 0; i < c->num_comp; i++)
            {
                int blocks = c->comp[i].h * c->comp[i].v;
                for (int b = 0; b < blocks; b++)
                {
                    if (!keep) { skip_block(c, i); continue; }
                    copy_block(c, i);
                    if (c->has_thumb) add_to_thumb(c, i, (mx - x0) * blocks + b, my - y0);
                }
            }
        }
        /* did we use bits that don't exist? */
        if (c->marker && c->rcount < c->padding)
            return c->error ? c->error : JPEG_CROP_ERR_FORMAT;
        /* reading ahead may reach the end of the file, that's not an error */
        if (c->error && !(c->error == JPEG_CROP_ERR_READ && c->marker))
            return c->error;
    }
    if (c->error == JPEG_CROP_ERR_READ) c->error = 0;

    if (c->wcount) put_bits(c, (1 << (8 - c->wcount)) - 1, 8 - c->wcount);
    put_byte(c, 0xFF);
    put_byte(c, 0xD9);
    flush_out(c);
    if (c->has_thumb && !c->error) write_thumb(c);
    return c->error;
}

int jpeg_crop_run(struct jpeg_crop *c)
{
    int mcu_w = 0, mcu_h = 0, interval = 0;
    uint8_t *p;

    c->in_pos = c->in_len = c->out_len = 0;
    c->error = 0;
    c->rbits = c->wbits = 0;
    c->rcount = c->wcount = 0;
    c->marker = c->padding = 0;
    c->num_comp = 0;
    c->has_thumb = 0;
    for (int i = 0; i < 4; i++) c->dc[i].valid = c->ac[i].valid = 0;

    if (c->buf_size < JPEG_CROP_MIN_BUF) return JPEG_CROP_ERR_UNSUP;

    if (!(p = next_bytes(c, 2))) return c->error;
    if (p[0] != 0xFF || p[1] != 0xD8) return JPEG_CROP_ERR_FORMAT;

    /* EXIF comes before the size of the picture, and we must change both, so
     * keep all headers in the output buffer until we know the size */
    put_bytes(c, p, 2);
    int exif_pos = -1, exif_len = 0;

    while (1)
    {
        if (!(p = next_bytes(c, 4))) return c->error;
        int m = p[1];
        int len = get16(p + 2) - 2;
        if (p[0] != 0xFF || m < 0xC0 || len < 0) return JPEG_CROP_ERR_FORMAT;
        if (!(p = next_bytes(c, len)))
            return c->error ? c->error : JPEG_CROP_ERR_FORMAT;

        int err = 0;
        int skip = 0;

        if (m == 0xC4)
        {
            err = parse_huffman(c->dc, c->ac, 4, p, len);
        }
        else if (m == 0xDB)
        {
            for (int i = 0; i + 65 <= len; i += (p[i] >> 4) ? 129 : 65)
                c->quant_dc[p[i] & 3] = (p[i] >> 4) ? get16(p + i + 1) : p[i + 1];
        }
        else if (m == 0xDD)
        {
            /* we don't need restart markers in the output */
            if (len < 2) return JPEG_CROP_ERR_FORMAT;
            interval = get16(p);
            skip = 1;
        }
        else if (m == 0xE2 && len >= 4 && !memcmp(p, "MPF\0", 4))
        {
            /* this refers to other pictures after the main one */
            skip = 1;
        }
        else if (m == 0xE1 && exif_pos < 0 && len >= 6 && !memcmp(p, "Exif\0\0", 6))
        {
            exif_pos = c->out_len + 4;
            exif_len = len;
        }
        else if (m == 0xC0)
        {
            if (len < 6 || c->num_comp) return JPEG_CROP_ERR_FORMAT;
            int n = p[5];
            c->src_h = get16(p + 1);
            c->src_w = get16(p + 3);
            if (len < 6 + 3 * n) return JPEG_CROP_ERR_FORMAT;
            if (p[0] != 8 || (n != 1 && n != 3) || !c->src_h || !c->src_w)
                return JPEG_CROP_ERR_UNSUP;

            int hmax = 1, vmax = 1;
            for (int i = 0; i < n; i++)
            {
                c->comp[i].id = p[6 + 3 * i];
                c->comp[i].h = p[7 + 3 * i] >> 4;
                c->comp[i].v = p[7 + 3 * i] & 15;
                c->comp[i].quant = p[8 + 3 * i] & 3;
                if (c->comp[i].h < 1 || c->comp[i].h > 4 ||
                    c->comp[i].v < 1 || c->comp[i].v > 4)
                    return JPEG_CROP_ERR_FORMAT;
                if (n == 1) c->comp[i].h = c->comp[i].v = 1;
                if (c->comp[i].h > hmax) hmax = c->comp[i].h;
                if (c->comp[i].v > vmax) vmax = c->comp[i].v;
            }
            c->num_comp = n;
            mcu_w = hmax * 8;
            mcu_h = vmax * 8;

            char date[20];
            if (c->accept && !c->accept(c->ctx, exif_pos < 0 ? 0 :
                                        exif_date(c->out + exif_pos, exif_len, date)))
                return JPEG_CROP_ERR_REFUSED;

            /* e.g. cropped by the camera: 4:3 is 4864x3648, 3:2 is 5472x3648 */
            if (c->only_3x2 && (c->src_w * 2 > c->src_h * 3 + 32 || c->src_w * 2 < c->src_h * 3 - 32)
                && (c->src_h * 2 > c->src_w * 3 + 32 || c->src_h * 2 < c->src_w * 3 - 32))
                return JPEG_CROP_NOT_3X2;

            if (!jpeg_crop_calc(c->src_w, c->src_h, c->ratio_w, c->ratio_h,
                                mcu_w, mcu_h, &c->x, &c->y, &c->w, &c->h))
                return JPEG_CROP_NOT_NEEDED;

            set16(p + 1, c->h);
            set16(p + 3, c->w);
            if (exif_pos >= 0)
                patch_exif(c, c->out + exif_pos, exif_len, exif_pos);
        }
        else if (m >= 0xC1 && m <= 0xCF)
        {
            /* progressive, arithmetic coding and so on */
            return JPEG_CROP_ERR_UNSUP;
        }
        else if (m == 0xDA)
        {
            if (!c->num_comp || len < 1) return JPEG_CROP_ERR_FORMAT;
            int n = p[0];
            if (n != c->num_comp) return JPEG_CROP_ERR_UNSUP;
            if (len < 4 + 2 * n) return JPEG_CROP_ERR_FORMAT;
            for (int i = 0; i < n; i++)
            {
                int t = p[2 + 2 * i];
                if (p[1 + 2 * i] != c->comp[i].id) return JPEG_CROP_ERR_FORMAT;
                if ((t >> 4) > 3 || (t & 15) > 3) return JPEG_CROP_ERR_FORMAT;
                c->comp[i].dc_table = t >> 4;
                c->comp[i].ac_table = t & 15;
                if (!c->dc[t >> 4].valid || !c->ac[t & 15].valid)
                    return JPEG_CROP_ERR_FORMAT;
                c->comp[i].dc_in = c->comp[i].dc_out = 0;
            }
        }
        if (err) return err;

        if (!skip)
        {
            /* until the size is known, nothing may leave the output buffer */
            if (!c->num_comp && c->out_len + 4 + len > c->buf_size)
                return JPEG_CROP_ERR_UNSUP;
            uint8_t head[4] = { 0xFF, m, (len + 2) >> 8, len + 2 };
            put_bytes(c, head, 4);
            put_bytes(c, p, len);
        }
        if (m == 0xDA) break;
        if (c->error) return c->error;
    }

    return copy_picture(c, mcu_w, mcu_h, interval);
}
