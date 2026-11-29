
#ifndef _FILE_H_
#define _FILE_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdio.h>
#include <sys/queue.h>

#include "queue.h"

#define READ_OK(dst, size, nitem, f) (fread(dst, size, nitem, f) == nitem)
#define READ_FAIL(dst, size, nitem, f) (fread(dst, size, nitem, f) != nitem)

/* The picture an encoder writes: tightly packed 8 bit B,G,R,A rows. */
struct enc_image {
    const uint8_t *bgra;
    int width;
    int height;
};

struct file_ops {
    const char *name;
    const char *alias;
    int (*probe)(FILE *f);
    struct pic* (*load)(const char *filename, int skip_flag);
    void (*free)(struct pic *p);
    void (*info)(FILE *f, struct pic* p);
    /* Write im to f; 0 on success or a negative errno.  file_encode() does
     * the pixel conversion and owns the output file. */
    int (*encode)(const struct enc_image *im, FILE *f);
    /* Optional: refuse a size the format cannot hold, before file_encode()
     * spends a BGRA copy of the picture on it.  0 or a negative errno. */
    int (*check)(int width, int height);
    TAILQ_ENTRY(file_ops) next;
};

struct pic {
    void *pixels;
    int left;
    int top;
    int width;
    int height;
    int depth;
    int pitch;  //bytes per line
    int format;
    int refcnt;
    void *pic;
    uint32_t duration_ms;
};

static inline void pic_set_duration(struct pic *p, uint32_t ms) {
    if (p) p->duration_ms = ms;
}

struct pic *pic_alloc(size_t size);
void pic_free(struct pic *p);

struct pic *pic_ref(struct pic *p);

/* Bytes per row of width pixels at depth bits: the width rounded up to a
 * multiple of align_px pixels, the row to whole 32 bit words.  A negative
 * errno when the row does not fit an int. */
int pic_pitch(int width, int depth, int align_px);

/* Set p->pitch for p->width x p->height at p->depth with pic_pitch() and
 * return a zeroed buffer of p->height rows, or NULL.  The caller decides
 * who owns it; p->pixels is not touched. */
void *pic_alloc_pixels(struct pic *p, int align_px);

void file_ops_register(struct file_ops *ops);

struct file_ops* file_probe(const char *filename);

/**
 * The function "file_load" loads a picture file using the specified file
 * operations and returns a pointer to the loaded picture.
 *
 * @param ops The `ops` parameter is a pointer to a struct `file_ops`. This
 * struct likely contains function pointers to various file operations, such as
 * `load`, `save`, etc.
 * @param filename A string representing the name of the file to be loaded.
 *
 * @return a pointer to a struct pic.
 *         return NULL if we have multiple pics and put all pics in a queue
 */
struct pic *file_load(struct file_ops *ops, const char *filename, int skip_flag);
void file_free(struct file_ops* ops, struct pic *p);
void file_info(struct file_ops *ops, struct pic *p);
struct file_ops *file_find_codec(const char *name);

/* Encode p into fname with ops.  The picture is converted to BGRA first and
 * the encoder writes to a scratch stream, so a refused or failed encode
 * leaves fname untouched.  Returns 0 or a negative errno. */
int file_encode(struct file_ops *ops, struct pic *p, const char *fname);

//
struct pic *file_dequeue_pic(void);
bool file_enqueue_pic(struct pic *p);

void file_ops_init(void);
void file_ops_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /*_FILE_H_*/
