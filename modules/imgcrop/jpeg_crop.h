/*
 * Lossless cropping of baseline JPEG files, for cameras.
 *
 * The picture is never decoded to pixels.  We walk through the Huffman coded
 * data, copy the blocks that are inside the crop, and drop the others.  Only
 * the DC value of each block must be coded again, because it is stored as a
 * difference from the previous block.
 *
 * The DC values are also a small version of the picture.  We use that to make
 * a new EXIF thumbnail, in the same format as the old one.
 *
 * The file is streamed through two small buffers, so the size of the picture
 * doesn't matter.  There are no dependencies on ML: this also compiles on a PC.
 */
#ifndef _jpeg_crop_h_
#define _jpeg_crop_h_

#include <stdint.h>

#define JPEG_CROP_OK             0
#define JPEG_CROP_NOT_NEEDED     1  /* the picture already has this shape */
#define JPEG_CROP_NOT_3X2        2  /* only_3x2 was set, and it isn't */
#define JPEG_CROP_ERR_READ      -1  /* read callback failed, or file too short */
#define JPEG_CROP_ERR_WRITE     -2
#define JPEG_CROP_ERR_FORMAT    -3  /* not a JPEG, or damaged */
#define JPEG_CROP_ERR_UNSUP     -4  /* valid, but not a type that we handle */
#define JPEG_CROP_ERR_REFUSED   -5  /* the accept callback said no */

/* a header segment must fit in the input buffer */
#define JPEG_CROP_MIN_BUF       0x10000

#define JPEG_CROP_LOOKUP_BITS   9

struct jpeg_crop_huff
{
    uint16_t lookup[1 << JPEG_CROP_LOOKUP_BITS]; /* (length << 8) | symbol, 0 = longer code */
    int32_t maxcode[18];        /* largest code of each length, -1 if none */
    int32_t valoffset[17];      /* symbol index = code + valoffset */
    uint8_t symbols[256];
    uint16_t code[256];         /* for encoding: symbol -> code */
    uint8_t size[256];          /* and its length, 0 = symbol not in table */
    int valid;
};

#define JPEG_CROP_THUMB_W       160
#define JPEG_CROP_THUMB_H       120
#define JPEG_CROP_MAX_CELLS     1024    /* picture size / 8 */

/* sums of the DC values, for the thumbnail */
struct jpeg_crop_sums
{
    uint16_t y[JPEG_CROP_THUMB_H][JPEG_CROP_THUMB_W];
    uint16_t c[2][JPEG_CROP_THUMB_H][JPEG_CROP_THUMB_W / 2];
};

struct jpeg_crop
{
    /* filled in by caller */
    int ratio_w, ratio_h;       /* desired shape, e.g. 16 and 9 */
    int only_3x2;               /* leave other pictures alone */
    uint8_t *in, *out;          /* buffers, both buf_size bytes */
    int buf_size;               /* at least JPEG_CROP_MIN_BUF */
    void *ctx;
    /* returns the number of bytes read; 0 at the end of file; negative on error */
    int (*read)(void *ctx, uint8_t *buf, int size);
    /* returns 0 if everything was written */
    int (*write)(void *ctx, const uint8_t *buf, int size);
    /* optional: gets the date of the photo, "2026:12:31 23:59:59", or NULL if
     * there is none; return 0 to leave this photo alone */
    int (*accept)(void *ctx, const char *date);
    /* optional, both are needed for a new thumbnail; without them, the old one
     * is removed.  patch() is called after the last write(), to replace some
     * earlier bytes (these were written as zeros); returns 0 if OK. */
    struct jpeg_crop_sums *sums;
    int (*patch)(void *ctx, int pos, const uint8_t *buf, int size);

    /* results */
    int src_w, src_h;
    int x, y, w, h;
    int has_thumb;

    /* private */
    int in_pos, in_len, out_len;
    int error;
    uint32_t rbits, wbits;
    int rcount, wcount;
    int marker;                 /* marker found in the coded data, 0 = none */
    int padding;                /* bits that we made up after that marker */
    int num_comp;
    struct
    {
        int id, h, v, quant, dc_table, ac_table;
        int dc_in, dc_out;
    } comp[4];
    struct jpeg_crop_huff dc[4], ac[4];
    int quant_dc[4];            /* first value of each quantization table */

    struct
    {
        int pos, size;          /* where the coded data goes, in the file */
        int header;             /* size of the headers before that */
        int len_pos, len_le;    /* where its length is stored in EXIF */
        int row_y, row;         /* last row of blocks -> row of the thumbnail */
        int x, y, w, h;         /* where the picture is, inside the thumbnail */
        uint8_t quant[2][64];
        struct jpeg_crop_huff dc[2], ac[2];
        uint8_t col[JPEG_CROP_MAX_CELLS];
        uint8_t ccol[JPEG_CROP_MAX_CELLS / 2];
    } thumb;
};

/* Compute the largest centered crop with a given shape.
 * Its position is rounded to a multiple of (align_x, align_y), and so is the
 * side that becomes shorter.
 * Returns 0 if the picture already has that shape. */
int jpeg_crop_calc(int src_w, int src_h, int ratio_w, int ratio_h,
                   int align_x, int align_y, int *x, int *y, int *w, int *h);

int jpeg_crop_run(struct jpeg_crop *c);

#endif
