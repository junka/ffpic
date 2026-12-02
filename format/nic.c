/*
 * NIC (neural image codec) loader for ffpic.
 *
 * A .nic stream carries only a model id, not the weights: the decoder needs
 * the matching .bin (written by python/nic/export.py).  This loader finds it
 * from NIC_MODEL in the environment, or next to the stream with the same stem
 * and a .bin extension (foo.nic -> foo.bin).
 *
 * coding/nic.c returns packed RGB; ffpic pictures are packed BGRA, so the
 * loader widens each pixel and sets alpha opaque.
 *
 * Only the decode direction is wired in: encoding a .nic needs the trained
 * model and a rate point, which the generic file_encode() path does not carry.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "colorspace.h"
#include "file.h"
#include "mfile.h"
#include "nic.h"
#include "utils.h"
#include "vlog.h"

VLOG_REGISTER(nic, INFO)

static uint8_t *
read_whole(const char *path, size_t *len)
{
    struct mfile_buf fb = {0};
    size_t size;
    uint8_t *copy;

    if (mfile_map_file(path, &fb) != 0)
        return NULL;
    size = fb.size;
    copy = malloc(size);
    if (copy)
        memcpy(copy, fb.data, size);
    mfile_unmap(&fb);
    if (copy)
        *len = size;
    return copy;
}

/* where the model that pairs with this stream lives */
static int
nic_model_path(const char *stream, char *out, size_t n)
{
    const char *env = getenv("NIC_MODEL");

    if (env && *env) {
        snprintf(out, n, "%s", env);
        return 0;
    }
    /* replace the extension with .bin */
    size_t len = strlen(stream);
    const char *dot = strrchr(stream, '.');
    size_t stem = (dot && dot > stream) ? (size_t)(dot - stream) : len;
    if (stem + 5 >= n)
        return -1;
    memcpy(out, stream, stem);
    memcpy(out + stem, ".bin", 5);
    return 0;
}

/* per-picture stream info kept for NIC_info() */
struct nic_meta {
    uint32_t z_len;
    uint8_t version, rate_idx, model_id[NIC_ID_LEN];
};

static int
NIC_probe(FILE *f)
{
    uint8_t magic[4];

    if (fseek(f, 0, SEEK_SET) != 0)
        return -1;
    if (fread(magic, 1, 4, f) != 4)
        return -1;
    return memcmp(magic, "NIC0", 4) == 0 ? 0 : -1;
}

static struct pic *
NIC_load(const char *filename, int skip_flag UNUSED)
{
    char binpath[1024];
    size_t bin_len = 0, nic_len = 0;
    uint8_t *bin, *nic;
    struct nic_model *m = NULL;
    struct nic_info info;
    uint8_t *rgb = NULL;
    struct pic *p = NULL;
    int w, h, ret;

    if (nic_model_path(filename, binpath, sizeof(binpath)) != 0) {
        VERR(nic, "cannot derive the model path from %s", filename);
        return NULL;
    }
    bin = read_whole(binpath, &bin_len);
    if (!bin) {
        VERR(nic, "open model %s failed (set NIC_MODEL or put a .bin beside "
                  "the stream): %s", binpath, strerror(errno));
        return NULL;
    }
    nic = read_whole(filename, &nic_len);
    if (!nic) {
        VERR(nic, "open %s failed: %s", filename, strerror(errno));
        free(bin);
        return NULL;
    }

    if ((ret = nic_model_load(bin, bin_len, &m)) != 0) {
        VERR(nic, "model %s rejected: %d", binpath, ret);
        goto done;
    }
    if ((ret = nic_decode(m, nic, nic_len, &info, &rgb)) != 0) {
        VERR(nic, "decode %s failed: %d", filename, ret);
        goto done;
    }
    w = (int)info.width;
    h = (int)info.height;

    p = pic_alloc(sizeof(struct nic_meta));
    if (!p)
        goto done;
    p->width = w;
    p->height = h;
    p->depth = 32;
    p->format = CS_PIXELFORMAT_BGRA_BYTES;
    p->left = p->top = 0;
    p->pixels = pic_alloc_pixels(p, 1);
    if (!p->pixels) {
        pic_free(p);
        p = NULL;
        goto done;
    }
    {
        struct nic_meta *meta = (struct nic_meta *)p->pic;
        meta->z_len = info.z_len;
        meta->version = info.version;
        meta->rate_idx = info.rate_idx;
        memcpy(meta->model_id, info.model_id, NIC_ID_LEN);
    }
    /* RGB from nic_decode -> packed BGRA */
    for (int y = 0; y < h; y++) {
        const uint8_t *s = rgb + (size_t)y * w * 3;
        uint8_t *d = (uint8_t *)p->pixels + (size_t)y * p->pitch;
        for (int x = 0; x < w; x++, s += 3, d += 4) {
            d[0] = s[2];   /* B */
            d[1] = s[1];   /* G */
            d[2] = s[0];   /* R */
            d[3] = 0xff;
        }
    }
    VDBG(nic, "loaded NIC %dx%d (%u bytes)", w, h, info.z_len);
done:
    free(rgb);
    nic_model_free(m);
    free(bin);
    free(nic);
    return p;
}

static void
NIC_free(struct pic *p)
{
    free(p->pixels);
    free(p->pic);
    free(p);
}

static void
NIC_info(FILE *f, struct pic *p)
{
    struct nic_meta *meta = (struct nic_meta *)p->pic;

    fprintf(f, "NIC file format:\n");
    fprintf(f, "width %d, height %d, rate_idx %u, z_len %u\n",
            p->width, p->height, meta ? meta->rate_idx : 0,
            meta ? meta->z_len : 0);
    if (meta) {
        fprintf(f, "model id ");
        for (int i = 0; i < NIC_ID_LEN; i++)
            fprintf(f, "%02x", meta->model_id[i]);
        fprintf(f, "\n");
    }
}

static struct file_ops nic_ops = {
    .name = "NIC",
    .probe = NIC_probe,
    .load = NIC_load,
    .free = NIC_free,
    .info = NIC_info,
};

void
NIC_init(void)
{
    file_ops_register(&nic_ops);
}
