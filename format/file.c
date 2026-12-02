#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "accl.h"
#include "colorspace.h"
#include "file.h"
#include "vlog.h"
#include "mfile.h"
#include "bmp.h"
#include "gif.h"
#include "png.h"
#include "queue.h"
#include "tiff.h"
#include "pnm.h"
#include "jpg.h"
#include "tga.h"
#include "webp.h"
#include "heif.h"
#include "ico.h"
#include "jp2.h"
#include "exr.h"
#include "psd.h"
#include "svg.h"
#include "avif.h"
#include "bpg.h"
#include "nic_loader.h"

TAILQ_HEAD(file_ops_list, file_ops);

static struct file_ops_list ops_list = TAILQ_HEAD_INITIALIZER(ops_list);

static struct ring_queue *rq = NULL;

VLOG_REGISTER(file, INFO)

struct file_ops* 
file_probe(const char *filename)
{
    struct file_ops* ops;
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        return NULL;
    }
    TAILQ_FOREACH(ops, &ops_list, next) {
        fseek(f, 0, SEEK_SET);
        if(ops->probe(f) == 0) {
            fclose(f);
            return ops;
        }
    }
    fclose(f);
    return NULL;
}

struct pic * file_load(struct file_ops *ops, const char *filename, int skip_flag) {
    // the loaders that produce several frames enqueue into this, so it has to
    // outlive one load but must not be reallocated on top of the previous one
    if (rq == NULL) {
        rq = ring_alloc(64);
        if (rq == NULL) {
            return NULL;
        }
    }
    return ops->load(filename, skip_flag);
}

void
file_ops_deinit(void)
{
    ring_free(rq);
    rq = NULL;
}

struct pic *
file_dequeue_pic(void)
{
    struct pic *p = (struct pic *)ring_dequeue(rq);
    return p;
}

bool file_enqueue_pic(struct pic *p) {
    return ring_enqueue(rq, (void *)p);
}

void 
file_free(struct file_ops* ops, struct pic *f)
{
    if(ops->free)
        ops->free(f);
}

void 
file_info(struct file_ops* ops, struct pic *p)
{
    if (ops->info)
        ops->info(stderr, p);
}

void 
file_ops_register(struct file_ops* ops)
{
    TAILQ_INSERT_TAIL(&ops_list, ops, next);
}

struct file_ops *
file_find_codec(const char *name)
{
    struct file_ops *ops;
    TAILQ_FOREACH(ops, &ops_list, next) {
        if (strcasecmp(ops->name, name) == 0 || (ops->alias && strcasecmp(ops->alias, name) == 0)) {
            return ops;
        }
    }
    return NULL;
}

/* Copy the finished stream to fname; a short write deletes the partial
 * file. */
static int
file_copy_out(FILE *src, const char *fname)
{
    uint8_t buf[65536];
    size_t n;
    FILE *dst = fopen(fname, "wb");
    int ok = dst != NULL;

    if (!ok || fseek(src, 0, SEEK_SET) != 0) {
        ok = 0;
    }
    while (ok && (n = fread(buf, 1, sizeof(buf), src)) > 0) {
        ok = fwrite(buf, 1, n, dst) == n;
    }
    ok = ok && !ferror(src);
    if (dst && fclose(dst) != 0) {
        ok = 0;
    }
    if (!ok && dst) {
        remove(fname);
    }
    return ok ? 0 : -EIO;
}

int
file_encode(struct file_ops *ops, struct pic *p, const char *fname)
{
    if (!ops || !ops->encode || !p || !fname) {
        return -EINVAL;
    }
    if (p->width <= 0 || p->height <= 0 || !p->pixels) {
        VERR(file, "%s: nothing to encode (%dx%d)", ops->name, p->width,
             p->height);
        return -EINVAL;
    }
    if (ops->check) {
        int rc = ops->check(p->width, p->height);
        if (rc < 0) {
            return rc;
        }
    }
    uint8_t *bgra = cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                 p->format);
    if (!bgra) {
        VERR(file, "%s: cannot encode pixel format 0x%x", ops->name,
             (unsigned)p->format);
        return -ENOTSUP;
    }
    struct enc_image im = {
        .bgra = bgra,
        .width = p->width,
        .height = p->height,
    };
    FILE *tmp = tmpfile();
    int rc = tmp ? ops->encode(&im, tmp) : -errno;

    if (rc == 0 && (fflush(tmp) != 0 || ferror(tmp))) {
        rc = -EIO;
    }
    if (rc == 0) {
        rc = file_copy_out(tmp, fname);
    }
    if (rc < 0) {
        VERR(file, "%s: cannot encode %s: %s", ops->name, fname,
             strerror(-rc));
    }
    if (tmp) {
        fclose(tmp);
    }
    free(bgra);
    return rc;
}

void
file_ops_init(void)
{
    /* the decoders pick their transforms out of this registry, so it has to
     * be populated before anything is loaded.  CPU backends only: the GPU
     * setup is expensive and its drivers keep taking CPU time. */
    accl_ops_init_cpu();
    BMP_init();
    GIF_init();
    PNG_init();
    TIFF_init();
    PNM_init();
    JPG_init();
    HEIF_init();
    WEBP_init();
    BPG_init();
    NIC_init();
    TGA_init();
    ICO_init();
    JP2_init();
    EXR_init();
    PSD_init();
    SVG_init();
    AVIF_init();
}

struct pic *pic_alloc(size_t size)
{
    struct pic *p = calloc(1, sizeof(struct pic));
    p->pic = calloc(1, size);
    p->refcnt = 0;
    return p;
}

int
pic_pitch(int width, int depth, int align_px)
{
    if (width <= 0 || depth <= 0 || align_px <= 0) {
        return -EINVAL;
    }
    uint64_t w = ((uint64_t)width + align_px - 1) / align_px * align_px;
    uint64_t pitch = (w * depth + 31) / 32 * 4;
    return pitch > INT_MAX ? -EOVERFLOW : (int)pitch;
}

void *
pic_alloc_pixels(struct pic *p, int align_px)
{
    int pitch = pic_pitch(p->width, p->depth, align_px);

    if (pitch < 0 || p->height <= 0 ||
        (uint64_t)pitch * (uint64_t)p->height > SIZE_MAX) {
        return NULL;
    }
    p->pitch = pitch;
    return calloc((size_t)p->height, (size_t)pitch);
}

struct pic *pic_ref(struct pic * p)
{
    p->refcnt++;
    return p;
}

void pic_free(struct pic *p)
{
    if (p->refcnt == 0) {
        free(p->pic);
        free(p);
    } else {
        p->refcnt--;
    }
}
