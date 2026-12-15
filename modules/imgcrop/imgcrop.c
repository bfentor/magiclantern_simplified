/*
 * Photo crop: shoot stills in other aspect ratios.
 *
 * - draws a frame in LiveView (the drawing code is in src/cropmarks.c)
 * - replaces each new JPEG with a cropped version, without recompression
 *   (if Canon's own aspect ratio setting already cropped it, it's left alone)
 * - for each new CR2, saves the crop in an XMP sidecar file
 *
 * Replacing photos must be done with care:
 * - The crop is first written to ML/CROP/PHOTO.JPG, and read back.  Then we
 *   write ML/CROP/COMMIT, overwrite the photo, check it, and remove both files.
 *   If the power is lost in between, this is repeated at the next start.
 * - The photo is overwritten in place, and the rest of the file is filled with
 *   zeros: its size and its place on the card stay the same.  Canon's playback
 *   remembers these for the photos taken since startup, and can't show a photo
 *   if they change.
 * - Photos that still need to be cropped are listed in ML/CROP/QUEUE, so that
 *   they are not forgotten when the camera is turned off.
 * - These files are on the same card as the photos, so they can't be applied
 *   to another card.
 * - A photo is only touched if its EXIF date matches the time when we noticed
 *   it.  This protects old photos if a file number is not what we think.
 */

#include <module.h>
#include <dryos.h>
#include <property.h>
#include <bmp.h>
#include <menu.h>
#include <config.h>
#include <lens.h>
#include <fio-ml.h>
#include <string.h>
#include <cropmarks.h>
#include <zebra.h>

#include "jpeg_crop.h"

static CONFIG_INT("imgcrop.enabled", imgcrop_enabled, 0);
static CONFIG_INT("imgcrop.shape", imgcrop_shape, 0);
static CONFIG_INT("imgcrop.outside", imgcrop_outside, PHOTO_CROPMARKS_DIMMED);
static CONFIG_INT("imgcrop.jpeg", imgcrop_jpeg, 1);
static CONFIG_INT("imgcrop.raw", imgcrop_raw, 1);

#define SHAPE_NAMES "1:1", "5:4", "4:3", "16:9", "1.85:1", "2:1", "2.39:1", \
                    "65:24", "4:5", "9:16"

static const struct { short w, h; } shapes[] = {
    {1, 1}, {5, 4}, {4, 3}, {16, 9}, {185, 100}, {2, 1}, {239, 100},
    {65, 24}, {4, 5}, {9, 16},
};

#define LOG_FILE    "ML/LOGS/IMGCROP.LOG"
#define BUF_SIZE    0x20000

/* a jump larger than this is not a burst: the card or the folder was changed */
#define MAX_BACKLOG 500

#define NUM_CARDS   2

/* how far the EXIF date may be from the time when we noticed the photo */
#define MAX_AGE     (15 * 60)
#define MAX_AHEAD   (2 * 60)

/* some photos that were taken one after the other, with the same settings */
struct range
{
    uint16_t folder, first, count, shape;
    uint32_t t_first, t_last;
};

#define MAX_RANGES  32

struct queue
{
    uint32_t magic;
    uint32_t count;
    struct range ranges[MAX_RANGES];
    uint32_t checksum;
};

struct commit
{
    uint32_t magic;
    uint32_t size, sum;     /* of PHOTO.JPG */
    uint32_t full_size;     /* of the photo, which stays the same */
    char path[52];          /* the photo to overwrite */
    uint32_t checksum;
};

#define QUEUE_MAGIC     0x31514349  /* ICQ1 */
#define COMMIT_MAGIC    0x32434349  /* ICC2 */

static struct
{
    int folder;             /* folder_number when we last looked, 0 = unknown */
    int file;               /* last photo that was added to the queue */
    int loaded;             /* queue from last time was read */
    int blocked;            /* a photo could not be replaced, don't start others */
    int changed;            /* queue on the card is out of date */
    int saved;              /* there is a queue on the card */
    struct queue queue;
} cards[NUM_CARDS];

static struct semaphore *queue_sem = 0;     /* protects cards[] */
static volatile int task_running = 0;
static volatile int task_busy = 0;      /* working on a photo */
static char last_result[40] = "";

/* ------------------------------------------------------------------ utils */

static void log_result(const char *name, const char *result, int ms)
{
    snprintf(last_result, sizeof(last_result), "%s: %s", name, result);

    FILE *f = FIO_CreateFileOrAppend(LOG_FILE);
    if (!f) return;
    my_fprintf(f, "%s: %s (%d ms)\n", name, result, ms);
    FIO_CloseFile(f);
}

/* Don't compete with the camera for the card or the CPU. */
static void wait_until_idle(void)
{
    while (RECORDING)
        msleep(500);

    /* the limit is only there in case this state can't be trusted */
    for (int i = 0; i < 300 && (lens_info.job_state || get_halfshutter_pressed()); i++)
        msleep(100);
}

static uint32_t file_size(const char *path)
{
    uint32_t size = 0;
    return FIO_GetFileSize(path, &size) ? 0 : size;
}

static uint32_t to_seconds(int year, int month, int day, int hour, int min, int sec)
{
    /* days since 1 March 2000 */
    int y = year - 2000 - (month < 3);
    int m = (month + 9) % 12;
    int days = y * 365 + y / 4 - y / 100 + y / 400 + (m * 153 + 2) / 5 + day - 1;
    return ((days * 24 + hour) * 60 + min) * 60 + sec;
}

static uint32_t now(void)
{
    struct tm tm;
    LoadCalendarFromRTC(&tm);
    return to_seconds(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

/* position dependent, but zeros don't count: they are filled in later */
static uint32_t add_to_sum(uint32_t sum, const uint8_t *buf, int pos, int size)
{
    int k = pos % 251;
    for (int i = 0; i < size; i++)
    {
        sum += buf[i] * ++k;
        if (k == 251) k = 0;
    }
    return sum;
}

static uint32_t struct_sum(const void *p, int size)
{
    return add_to_sum(size, p, 0, size);
}

static int write_struct(const char *path, void *p, int size)
{
    uint32_t *checksum = p + size - 4;
    *checksum = struct_sum(p, size - 4);
    void *dma = fio_malloc(size);
    if (!dma) return 0;
    memcpy(dma, p, size);
    int ok = 0;
    FILE *f = FIO_CreateFile(path);
    if (f)
    {
        ok = FIO_WriteFile(f, dma, size) == size;
        FIO_CloseFile(f);
    }
    fio_free(dma);
    return ok;
}

static int read_struct(const char *path, void *p, int size, uint32_t magic)
{
    if (file_size(path) != (uint32_t) size) return 0;
    void *dma = fio_malloc(size);
    if (!dma) return 0;
    int ok = 0;
    FILE *f = FIO_OpenFile(path, O_RDONLY | O_SYNC);
    if (f)
    {
        ok = FIO_ReadFile(f, dma, size) == size;
        FIO_CloseFile(f);
    }
    memcpy(p, dma, size);
    fio_free(dma);
    return ok && *(uint32_t *) p == magic
        && *(uint32_t *) (p + size - 4) == struct_sum(p, size - 4);
}

static void crop_path(char *path, int size, int card, const char *name)
{
    snprintf(path, size, "%s:/ML/CROP/%s", get_card(card)->drive_letter, name);
}

/* Find the name of a photo without extension, e.g. IMG_1234.
 * The first 4 characters depend on the color space, and on the menu. */
static int find_photo(const char *dir, int number, char *name, int name_size, int scan)
{
    static const char *prefixes[] = { "IMG_", "_MG_" };
    static const char *exts[] = { "JPG", "CR2" };
    char path[FIO_MAX_PATH_LENGTH];

    for (int i = 0; i < COUNT(prefixes); i++)
    {
        for (int j = 0; j < COUNT(exts); j++)
        {
            snprintf(path, sizeof(path), "%s/%s%04d.%s", dir, prefixes[i], number, exts[j]);
            if (file_size(path))
            {
                snprintf(name, name_size, "%s%04d", prefixes[i], number);
                return 1;
            }
        }
    }

    if (!scan) return 0;

    /* not a default name, look at the entire folder */
    int found = 0;
    char digits[8];
    snprintf(digits, sizeof(digits), "%04d", number);

    struct fio_file *file = alloc_fio_file();
    if (!file) return 0;
    struct fio_dirent *dirent = FIO_FindFirstEx(dir, file);
    if (!IS_ERROR(dirent))
    {
        do
        {
            struct file_info info = convert_fio_file_info(file);
            if (info.mode & ATTR_DIRECTORY) continue;
            if (strlen(info.name) != 12 || strncmp(info.name + 4, digits, 4)) continue;
            if (!streq(info.name + 8, ".JPG") && !streq(info.name + 8, ".CR2")) continue;
            info.name[8] = 0;
            snprintf(name, name_size, "%s", info.name);
            found = 1;
        }
        while (!found && FIO_FindNextEx(dirent, file) == 0);
        FIO_FindClose(dirent);
    }
    free(file);
    return found;
}

/* ------------------------------------------------------------------- JPEG */

struct job
{
    FILE *in, *out;
    uint8_t *dma;       /* buffer for file operations */
    int size;           /* what was written */
    uint32_t sum;
    uint32_t t_from, t_to;
};

static int job_read(void *ctx, uint8_t *buf, int size)
{
    struct job *job = ctx;
    wait_until_idle();
    int n = FIO_ReadFile(job->in, job->dma, MIN(size, BUF_SIZE));
    if (n > 0) memcpy(buf, job->dma, n);
    return n;
}

static int job_write(void *ctx, const uint8_t *buf, int size)
{
    struct job *job = ctx;
    memcpy(job->dma, buf, size);
    job->sum = add_to_sum(job->sum, buf, job->size, size);
    job->size += size;
    return FIO_WriteFile(job->out, job->dma, size) != size;
}

static int job_patch(void *ctx, int pos, const uint8_t *buf, int size)
{
    struct job *job = ctx;
    memcpy(job->dma, buf, size);
    job->sum = add_to_sum(job->sum, buf, pos, size);
    FIO_SeekSkipFile(job->out, pos, SEEK_SET);
    return FIO_WriteFile(job->out, job->dma, size) != size;
}

static int job_accept(void *ctx, const char *date)
{
    struct job *job = ctx;
    int v[6] = {0};
    if (!date) return 0;
    for (int i = 0, n = 0; n < 19; n++)
    {
        if (date[n] >= '0' && date[n] <= '9') v[i] = v[i] * 10 + date[n] - '0';
        else i++;
        if (i > 5) return 0;
    }
    uint32_t t = to_seconds(v[0], v[1], v[2], v[3], v[4], v[5]);
    return t >= job->t_from && t <= job->t_to;
}

static const char *jpeg_error(int err)
{
    switch (err)
    {
        case JPEG_CROP_OK:          return "cropped";
        case JPEG_CROP_NOT_NEEDED:  return "already this shape";
        case JPEG_CROP_NOT_3X2:     return "cropped by Canon";
        case JPEG_CROP_ERR_READ:    return "read error";
        case JPEG_CROP_ERR_WRITE:   return "write error, card full?";
        case JPEG_CROP_ERR_UNSUP:   return "unsupported JPEG";
        case JPEG_CROP_ERR_REFUSED: return "not a new photo";
        default:                    return "damaged JPEG";
    }
}

/* Read PHOTO.JPG and compare it with what we wanted to write */
static int check_temp(const char *temp, const struct commit *info)
{
    uint32_t pos = 0, sum = 0;
    uint8_t *dma = fio_malloc(BUF_SIZE);
    uint8_t *buf = malloc(BUF_SIZE);
    FILE *in = 0;
    if (!dma || !buf || file_size(temp) != info->size) goto end;
    if (!(in = FIO_OpenFile(temp, O_RDONLY | O_SYNC))) goto end;
    while (pos < info->size)
    {
        int n = FIO_ReadFile(in, dma, MIN(BUF_SIZE, info->size - pos));
        if (n <= 0) break;
        memcpy(buf, dma, n);    /* the other one isn't cached */
        sum = add_to_sum(sum, buf, pos, n);
        pos += n;
    }
end:
    if (in) FIO_CloseFile(in);
    if (buf) free(buf);
    if (dma) fio_free(dma);
    return pos == info->size && sum == info->sum;
}

/* Overwrite the photo with PHOTO.JPG, fill the rest with zeros, and read it back. */
static int overwrite(const char *temp, const struct commit *info)
{
    uint32_t pos = 0, sum = 0;
    int ok = 0;
    uint8_t *dma = fio_malloc(BUF_SIZE);
    uint8_t *buf = malloc(BUF_SIZE);
    FILE *in = 0, *out = 0;
    if (!dma || !buf) goto end;
    if (file_size(info->path) != info->full_size) goto end;
    if (!(in = FIO_OpenFile(temp, O_RDONLY | O_SYNC))) goto end;
    if (!(out = FIO_OpenFile(info->path, O_RDWR | O_SYNC))) goto end;
    FIO_SeekSkipFile(out, 0, SEEK_SET);
    while (pos < info->full_size)
    {
        int n = MIN(BUF_SIZE, info->full_size - pos);
        if (pos < info->size)
        {
            n = FIO_ReadFile(in, dma, MIN(n, info->size - pos));
            if (n <= 0) goto end;
        }
        else if (pos - info->size < BUF_SIZE)
        {
            memset(dma, 0, BUF_SIZE);
        }
        if (FIO_WriteFile(out, dma, n) != n) goto end;
        pos += n;
    }
    FIO_CloseFile(out);
    out = 0;

    /* read it back */
    if (file_size(info->path) != info->full_size) goto end;
    if (!(out = FIO_OpenFile(info->path, O_RDONLY | O_SYNC))) goto end;
    ok = 1;
    for (pos = 0; pos < info->full_size && ok; )
    {
        int n = FIO_ReadFile(out, dma, MIN(BUF_SIZE, info->full_size - pos));
        if (n <= 0) { ok = 0; break; }
        memcpy(buf, dma, n);
        for (int i = 0; i < n; i++)
        {
            if (pos + i < info->size) continue;
            if (buf[i]) { ok = 0; break; }
        }
        int part = MIN((uint32_t) n, pos < info->size ? info->size - pos : 0);
        sum = add_to_sum(sum, buf, pos, part);
        pos += n;
    }
    ok = ok && sum == info->sum;

end:
    if (out) FIO_CloseFile(out);
    if (in) FIO_CloseFile(in);
    if (buf) free(buf);
    if (dma) fio_free(dma);
    return ok;
}

/* Overwrite a photo with ML/CROP/PHOTO.JPG, as described in ML/CROP/COMMIT */
static const char *finish_commit(int card, const struct commit *info)
{
    char temp[32], commit[32];
    crop_path(temp, sizeof(temp), card, "PHOTO.JPG");
    crop_path(commit, sizeof(commit), card, "COMMIT");

    for (int i = 0; i < 3; i++)
    {
        /* Not during playback: Canon's code may still be reading it.  This is
         * only a fraction of a second. */
        for (int j = 0; j < 20 && is_play_or_qr_mode(); j++)
            msleep(50);

        if (overwrite(temp, info))
        {
            FIO_RemoveFile(commit);
            FIO_RemoveFile(temp);
            return jpeg_error(JPEG_CROP_OK);
        }
        msleep(500);
    }

    /* both files stay on the card, so we'll try again later */
    cards[card].blocked = 1;
    return "can't replace, will retry";
}

/* was something interrupted? */
static void recover(int card)
{
    struct commit info;
    char path[32];
    crop_path(path, sizeof(path), card, "PHOTO.JPG");
    if (!is_file(path)) return;

    char commit[32];
    crop_path(commit, sizeof(commit), card, "COMMIT");
    if (read_struct(commit, &info, sizeof(info), COMMIT_MAGIC) && check_temp(path, &info))
    {
        info.path[sizeof(info.path) - 1] = 0;
        int t0 = get_ms_clock();
        const char *result = finish_commit(card, &info);
        int len = strlen(info.path);
        log_result(len > 12 ? info.path + len - 12 : info.path, result, get_ms_clock() - t0);
    }
    else
    {
        /* the photo was not touched yet */
        FIO_RemoveFile(commit);
        FIO_RemoveFile(path);
    }
}

static const char *crop_jpeg(int card, const char *path, const struct range *r, int *err_out)
{
    const char *result = "not enough memory";
    char temp[32], commit[32];
    crop_path(temp, sizeof(temp), card, "PHOTO.JPG");
    crop_path(commit, sizeof(commit), card, "COMMIT");

    struct job job = {0};
    struct commit info = { .magic = COMMIT_MAGIC, .full_size = file_size(path) };
    struct jpeg_crop *c = malloc(sizeof(*c));
    uint8_t *in = malloc(BUF_SIZE);
    uint8_t *out = malloc(BUF_SIZE);
    struct jpeg_crop_sums *sums = malloc(sizeof(*sums));
    job.dma = fio_malloc(BUF_SIZE);
    job.t_from = r->t_first - MAX_AGE;
    job.t_to = r->t_last + MAX_AHEAD;
    int err = -1;

    if (c && in && out && job.dma)
    {
        memset(c, 0, sizeof(*c));
        c->ratio_w = shapes[r->shape].w;
        c->ratio_h = shapes[r->shape].h;
        c->only_3x2 = 1;
        c->in = in;
        c->out = out;
        c->buf_size = BUF_SIZE;
        c->ctx = &job;
        c->read = job_read;
        c->write = job_write;
        c->patch = job_patch;
        c->accept = job_accept;
        c->sums = sums;

        job.in = FIO_OpenFile(path, O_RDONLY | O_SYNC);
        if (!job.in)
        {
            result = "can't open photo";
        }
        else
        {
            FIO_RemoveFile(commit);
            job.out = FIO_CreateFile(temp);
            if (!job.out)
            {
                result = "can't create file";
            }
            else
            {
                err = jpeg_crop_run(c);
                FIO_CloseFile(job.out);
                result = jpeg_error(err);
            }
            FIO_CloseFile(job.in);
        }
    }

    if (job.dma) fio_free(job.dma);
    if (sums) free(sums);
    if (out) free(out);
    if (in) free(in);
    if (c) free(c);
    *err_out = err;

    if (!err)
    {
        info.size = job.size;
        info.sum = job.sum;
        snprintf(info.path, sizeof(info.path), "%s", path);
        if (info.size > info.full_size || !check_temp(temp, &info) ||
            !write_struct(commit, &info, sizeof(info)))
        {
            result = "write error, not cropped";
            FIO_RemoveFile(commit);
            *err_out = err = -1;
        }
    }
    if (err)
    {
        if (job.out) FIO_RemoveFile(temp);
        return result;
    }
    return finish_commit(card, &info);
}

/* Canon writes the end of the JPEG last */
static int jpeg_complete(const char *path, uint32_t size)
{
    if (size < 4) return 0;
    uint8_t *dma = fio_malloc(512);
    if (!dma) return 0;
    int ok = 0;
    FILE *f = FIO_OpenFile(path, O_RDONLY | O_SYNC);
    if (f)
    {
        FIO_SeekSkipFile(f, size - 2, SEEK_SET);
        ok = FIO_ReadFile(f, dma, 2) == 2 && dma[0] == 0xFF && dma[1] == 0xD9;
        FIO_CloseFile(f);
    }
    fio_free(dma);
    return ok;
}

/* -------------------------------------------------------------------- RAW */

static const char xmp_template[] =
"<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"Magic Lantern\">\n"
" <rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
"  <rdf:Description rdf:about=\"\"\n"
"    xmlns:crs=\"http://ns.adobe.com/camera-raw-settings/1.0/\"\n"
"   crs:ProcessVersion=\"11.0\"\n"
"   crs:CropTop=\"%d.%05d\"\n"
"   crs:CropLeft=\"%d.%05d\"\n"
"   crs:CropBottom=\"%d.%05d\"\n"
"   crs:CropRight=\"%d.%05d\"\n"
"   crs:CropAngle=\"0\"\n"
"   crs:HasCrop=\"True\"/>\n"
" </rdf:RDF>\n"
"</x:xmpmeta>\n";

static const char *save_sidecar(const char *path, int shape)
{
    /* The crop is stored as fractions, from 0 to 1.  Any size will do, as
     * long as it's 3:2, like the sensor. */
    const int ONE = 100000;
    int x, y, w, h;
    jpeg_crop_calc(6000, 4000, shapes[shape].w, shapes[shape].h, 1, 1, &x, &y, &w, &h);

    int top    = y * (ONE / 4000);
    int bottom = (y + h) * (ONE / 4000);
    int left   = (x * (ONE / 2000) + 1) / 3;
    int right  = ((x + w) * (ONE / 2000) + 1) / 3;

    /* my_fprintf is limited to 511 characters */
    const int size = 1024;
    char *text = fio_malloc(size);
    if (!text) return "not enough memory";
    int len = snprintf(text, size, xmp_template,
        top / ONE, top % ONE, left / ONE, left % ONE,
        bottom / ONE, bottom % ONE, right / ONE, right % ONE);

    const char *result = "can't create XMP";
    FILE *f = FIO_CreateFile(path);
    if (f)
    {
        int written = FIO_WriteFile(f, text, len);
        FIO_CloseFile(f);
        result = "crop saved in XMP";
        if (written != len)
        {
            FIO_RemoveFile(path);
            result = "can't write XMP, card full?";
        }
    }
    fio_free(text);
    return result;
}

/* ------------------------------------------------------------------ tasks */

static void process_photo(int card, const struct range *r)
{
    char dir[32], name[12], src[52], dst[52];
    const char *drive = get_card(card)->drive_letter;
    int number = r->first;

    /* The number changes when the photo is taken; the file comes a bit later.
     * Looking at the whole folder is slow, so that is done less often. */
    int found = 0;
    for (int i = 0; i < 150 && !found; i++)
    {
        wait_until_idle();
        /* after 9999, the folder may have changed before we noticed the photo */
        for (int j = 0; j < 2 && !found; j++)
        {
            snprintf(dir, sizeof(dir), "%s:/DCIM/%03d%s", drive, r->folder - j, get_dcim_dir_suffix());
            found = find_photo(dir, number, name, sizeof(name), i % 10 == 9);
        }
        if (!found) msleep(100);
    }
    if (!found)
    {
        /* deleted already, or a movie */
        snprintf(name, sizeof(name), "%04d", number);
        log_result(name, "no photo", 0);
        return;
    }

    int jpeg_err = JPEG_CROP_ERR_READ;
    snprintf(src, sizeof(src), "%s/%s.JPG", dir, name);

    /* with RAW+JPEG, the CR2 comes first */
    snprintf(dst, sizeof(dst), "%s/%s.CR2", dir, name);
    for (int i = 0; i < 50 && imgcrop_jpeg && !file_size(src) && file_size(dst); i++)
    {
        wait_until_idle();
        msleep(100);
    }
    if (imgcrop_jpeg && file_size(src))
    {
        /* with RAW+JPEG, the JPEG may be saved last */
        int t0 = get_ms_clock();
        uint32_t size = 0;
        for (int i = 0; i < 100; i++)
        {
            wait_until_idle();
            size = file_size(src);
            if (jpeg_complete(src, size) && file_size(src) == size) break;
            msleep(100);
        }

        const char *result = crop_jpeg(card, src, r, &jpeg_err);
        if (jpeg_err == JPEG_CROP_ERR_READ)
        {
            /* still being saved? */
            msleep(2000);
            result = crop_jpeg(card, src, r, &jpeg_err);
        }
        log_result(name, result, get_ms_clock() - t0);
        NotifyBox(2000, "%s", last_result);
    }

    if (imgcrop_raw && jpeg_err != JPEG_CROP_NOT_3X2)
    {
        snprintf(src, sizeof(src), "%s/%s.CR2", dir, name);
        snprintf(dst, sizeof(dst), "%s/%s.XMP", dir, name);
        if (file_size(src) && !is_file(dst))
            log_result(name, save_sidecar(dst, r->shape), 0);
    }
}

static int photos_left(void)
{
    int n = 0;
    for (int i = 0; i < NUM_CARDS; i++)
        for (uint32_t j = 0; j < cards[i].queue.count; j++)
            n += cards[i].queue.ranges[j].count;
    return n;
}

/* Add new photos to the queue.  Must also be called before the shape changes. */
static void look_for_photos(void)
{
    uint32_t t = now();
    take_semaphore(queue_sem, 0);
    for (int i = 0; i < NUM_CARDS; i++)
    {
        int folder = get_card(i)->folder_number;
        int file = get_card(i)->file_number;
        if (!folder) continue;

        /* Skip what was there before we started, or on another card.  After
         * 9999, Canon uses the next folder, and that is not another card. */
        int known = cards[i].folder &&
            (folder == cards[i].folder || folder == cards[i].folder + 1);
        int n = file - cards[i].file;
        if (n < 0) n += 9999; /* 9999 is followed by 1 */

        if (imgcrop_enabled && known && n && n <= MAX_BACKLOG)
        {
            struct queue *q = &cards[i].queue;
            struct range *r = q->count ? &q->ranges[q->count - 1] : 0;
            int first = cards[i].file % 9999 + 1;
            if (r && r->shape == imgcrop_shape && r->folder == folder && r->first + r->count == first)
            {
                r->count += n;
                r->t_last = t;
            }
            else if (q->count < MAX_RANGES)
            {
                r = &q->ranges[q->count++];
                r->folder = folder;
                r->first = first;
                r->count = n;
                r->shape = imgcrop_shape;
                r->t_first = r->t_last = t;
            }
            cards[i].changed = 1;
        }
        if (cards[i].folder && !known)
        {
            /* what we know is about the other card */
            cards[i].queue.count = 0;
            cards[i].changed = cards[i].saved = cards[i].blocked = cards[i].loaded = 0;
        }
        cards[i].folder = folder;
        cards[i].file = file;
    }
    give_semaphore(queue_sem);
}

/* photos that were not done yet when the camera was turned off */
static void load_queue(int card)
{
    char path[32];
    crop_path(path, sizeof(path), card, "QUEUE");
    recover(card);

    struct queue *old = malloc(sizeof(*old));
    if (!old) return;
    if (read_struct(path, old, sizeof(*old), QUEUE_MAGIC) && old->count <= MAX_RANGES)
    {
        take_semaphore(queue_sem, 0);
        struct queue *q = &cards[card].queue;
        for (uint32_t i = 0; i < q->count && old->count < MAX_RANGES; i++)
            old->ranges[old->count++] = q->ranges[i];
        q->count = 0;
        for (uint32_t i = 0; i < old->count; i++)
            if (old->ranges[i].shape < COUNT(shapes) && old->ranges[i].count <= MAX_BACKLOG)
                q->ranges[q->count++] = old->ranges[i];
        cards[card].changed = cards[card].saved = 1;
        give_semaphore(queue_sem);
    }
    free(old);
}

static void save_queue(int card)
{
    char path[32];
    crop_path(path, sizeof(path), card, "QUEUE");

    struct queue *copy = malloc(sizeof(*copy));
    if (!copy) return;
    take_semaphore(queue_sem, 0);
    memcpy(copy, &cards[card].queue, sizeof(*copy));
    cards[card].changed = 0;
    give_semaphore(queue_sem);

    if (copy->count)
    {
        copy->magic = QUEUE_MAGIC;
        cards[card].saved = write_struct(path, copy, sizeof(*copy));
    }
    else if (cards[card].saved)
    {
        FIO_RemoveFile(path);
        cards[card].saved = 0;
    }
    free(copy);
}

/* get the next photo from the queue, as a range of 1; it stays there */
static int peek_photo(int card, struct range *r)
{
    take_semaphore(queue_sem, 0);
    int found = cards[card].queue.count > 0;
    if (found) *r = cards[card].queue.ranges[0];
    give_semaphore(queue_sem);
    r->count = 1;
    if (r->first > 9999) r->first -= 9999;
    return found;
}

static void remove_photo(int card)
{
    take_semaphore(queue_sem, 0);
    struct queue *q = &cards[card].queue;
    q->ranges[0].first++;
    if (--q->ranges[0].count == 0)
    {
        q->count--;
        for (uint32_t i = 0; i < q->count; i++) q->ranges[i] = q->ranges[i + 1];
        /* Only save when a range is done: doing a photo twice is harmless. */
        cards[card].changed = 1;
    }
    give_semaphore(queue_sem);
}

static int has_work(int card)
{
    if (!cards[card].folder) return 0;
    return !cards[card].loaded || cards[card].changed ||
        (cards[card].queue.count && !cards[card].blocked);
}

/* Runs all the time while the feature is on, so that new photos are noticed
 * at once.  Looking for them is cheap. */
static void imgcrop_task(void *unused)
{
    while (1)
    {
        look_for_photos();

        int worked = 0;
        for (int i = 0; i < NUM_CARDS; i++)
        {
            if (!has_work(i)) continue;
            worked = 1;
            task_busy = 1;
            wait_until_idle();
            if (!cards[i].loaded)
            {
                cards[i].loaded = 1;
                load_queue(i);
            }
            if (cards[i].changed) save_queue(i);

            struct range photo;
            if (!cards[i].blocked && peek_photo(i, &photo))
            {
                process_photo(i, &photo);
                remove_photo(i);
            }
            task_busy = 0;
        }

        if (!worked)
        {
            if (!imgcrop_enabled) break;
            msleep(100);
        }
    }
    task_running = 0;
}

static void start_task(void)
{
    if (task_running) return;
    task_running = 1;
    task_create("imgcrop_task", 0x1c, 0x2000, imgcrop_task, 0);
}

static unsigned int imgcrop_seconds_cbr(unsigned int ctx)
{
    look_for_photos();
    if (imgcrop_enabled || has_work(0) || has_work(1))
        start_task();
    return 0;
}

/* ------------------------------------------------------------------- menu */

static void update_frame(void)
{
    int shape = COERCE(imgcrop_shape, 0, COUNT(shapes) - 1);
    if (imgcrop_enabled)
        set_photo_cropmarks(shapes[shape].w, shapes[shape].h, imgcrop_outside);
    else
        set_photo_cropmarks(0, 0, 0);
}

static MENU_SELECT_FUNC(enabled_toggle)
{
    look_for_photos();
    imgcrop_enabled = !imgcrop_enabled;
    update_frame();
    if (imgcrop_enabled) start_task();
}

static MENU_SELECT_FUNC(shape_toggle)
{
    look_for_photos();
    imgcrop_shape = MOD(imgcrop_shape + delta, COUNT(shapes));
    update_frame();
}

static MENU_SELECT_FUNC(outside_toggle)
{
    imgcrop_outside = MOD(imgcrop_outside + delta, 3);
    update_frame();
}

static const char *shape_names[] = { SHAPE_NAMES };

static MENU_UPDATE_FUNC(imgcrop_update)
{
    if (!imgcrop_enabled) return;

    MENU_SET_VALUE("%s", shape_names[COERCE(imgcrop_shape, 0, COUNT(shapes) - 1)]);

    int left = photos_left();
    if (left || task_busy)
        MENU_SET_RINFO("%d to do", MAX(left, 1));

    if (is_movie_mode())
        MENU_SET_WARNING(MENU_WARN_INFO, "Only for photos, does nothing in movie mode.");
    else if (!get_global_draw_setting())
        MENU_SET_WARNING(MENU_WARN_ADVICE, "To see the frame, enable Global Draw.");
}

static int canon_has_it(void)
{
    int w = shapes[COERCE(imgcrop_shape, 0, COUNT(shapes) - 1)].w;
    int h = shapes[COERCE(imgcrop_shape, 0, COUNT(shapes) - 1)].h;
    return (w == 1 && h == 1) || (w == 4 && h == 3) || (w == 16 && h == 9);
}

static MENU_UPDATE_FUNC(shape_update)
{
    if (canon_has_it())
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Instant in LiveView: Canon menu, Aspect ratio. Can't do the others.");
}

static MENU_UPDATE_FUNC(last_result_update)
{
    MENU_SET_VALUE("%s", last_result[0] ? last_result : "none yet");
}

static struct menu_entry imgcrop_menu[] =
{
    {
        .name = "Photo crop",
        .priv = &imgcrop_enabled,
        .max = 1,
        .select = enabled_toggle,
        .update = imgcrop_update,
        .help  = "Shoot stills in other shapes. JPEGs are replaced by the crop.",
        .help2 = "1:1, 4:3, 16:9: Canon's own Aspect ratio (LiveView) is instant.",
        .submenu_width = 710,
        .children = (struct menu_entry[]) {
            {
                .name = "Shape",
                .priv = &imgcrop_shape,
                .max = COUNT(shapes) - 1,
                .select = shape_toggle,
                .update = shape_update,
                .choices = CHOICES(SHAPE_NAMES),
                .icon_type = IT_DICE,
                .help  = "Width:height, with the camera held level.",
                .help2 = "65:24 is the XPan panorama format.",
            },
            {
                .name = "Outside the frame",
                .priv = &imgcrop_outside,
                .max = 2,
                .select = outside_toggle,
                .choices = CHOICES("Dimmed", "Black", "Visible"),
                .icon_type = IT_DICE,
                .help = "How LiveView shows the area that will be cut off.",
            },
            {
                .name = "Crop JPEG",
                .priv = &imgcrop_jpeg,
                .max = 1,
                .help  = "Crop the photo itself: what is outside the frame is lost.",
                .help2 = "A few seconds, in the background. No quality loss.",
            },
            {
                .name = "Crop RAW",
                .priv = &imgcrop_raw,
                .max = 1,
                .help  = "Save the crop in an XMP file next to the CR2 (Lightroom).",
                .help2 = "You can still adjust or remove the crop later.",
            },
            {
                .name = "Last",
                .update = last_result_update,
                .icon_type = IT_ALWAYS_ON,
                .help = "Result for the last photo. History: ML/LOGS/IMGCROP.LOG",
            },
            MENU_EOL,
        },
    },
};

static unsigned int imgcrop_init()
{
    imgcrop_shape = COERCE(imgcrop_shape, 0, COUNT(shapes) - 1);
    queue_sem = create_named_semaphore("imgcrop_sem", 1);
    if (imgcrop_enabled) start_task();
    menu_add("Shoot", imgcrop_menu, COUNT(imgcrop_menu));
    update_frame();
    return 0;
}

static unsigned int imgcrop_deinit()
{
    set_photo_cropmarks(0, 0, 0);
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(imgcrop_init)
    MODULE_DEINIT(imgcrop_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, imgcrop_seconds_cbr, 0)
MODULE_CBRS_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(imgcrop_enabled)
    MODULE_CONFIG(imgcrop_shape)
    MODULE_CONFIG(imgcrop_outside)
    MODULE_CONFIG(imgcrop_jpeg)
    MODULE_CONFIG(imgcrop_raw)
MODULE_CONFIGS_END()
