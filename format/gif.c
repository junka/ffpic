#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

#include "colorspace.h"
#include "mfile.h"
#include "gif.h"
#include "file.h"
#include "lzw.h"
#include "utils.h"
#include "vlog.h"

VLOG_REGISTER(gif, INFO)

void GIF_free(struct pic *p);

#define GRAPHIC_PLAINTEXT      0x01
#define GRAPHIC_IMAGE          0x2C
#define GRAPHIC_CONTROL        0xF9

#define EXTENSION_COMMENT      0xFE
#define EXTENSION_APPLICATION  0xFF

#define EXTENSION_INTRODUCER   0x21
#define TRAILER                0x3B

/* the gif spec puts the lzw minimum code size in 2..8 */
#define GIF_MIN_CODE_SIZE      2
#define GIF_MAX_CODE_SIZE      8

/* upper bound for a decoded image, keep it in sync with the callers of
 * image_data_length_of()
 */
#define GIF_MAX_IMAGE_BYTES    (512 * 1024 * 1024)

/* the gif spec stores the color table size as a 3 bit field, the table holds
 * 2 << n entries, n == 7 is the only valid value for 256 entries
 */
#define GIF_MAX_COLOR_TABLE    256

static uint32_t color_table_size(uint8_t table_size)
{
    if (table_size >= 7)
        return GIF_MAX_COLOR_TABLE;
    return 2u << table_size;
}

/* the number of bytes the lzw decoder has to produce for an image, the
 * decoder writes one byte per pixel hooking up to image_data_length(). zero
 * means the descriptor is not usable
 */
static uint64_t image_data_length_of(const struct image_descriptor* dsc)
{
    if (dsc->width == 0 || dsc->height == 0)
        return 0;

    uint64_t length = (uint64_t)dsc->width * dsc->height;
    if (length == 0 || length * 4 > GIF_MAX_IMAGE_BYTES)
        return 0;

    return length;
}

int read_blocks(uint8_t** data, FILE* file) 
{
    *data = NULL;
    int total_length = 0;
    for (;;) {
        int c = fgetc(file);
        if (c == EOF)
            break;
        uint8_t block_length = (uint8_t)c;
        if (block_length == 0)
            break;
        /* fgetc told us a sub block is coming but the file may end inside */
        if (total_length > INT_MAX - block_length - 1)
            break;
        uint8_t* block = (uint8_t*)realloc(*data, (size_t)total_length + block_length + 1);
        if (block == NULL) {
            free(*data);
            *data = NULL;
            return 0;
        }
        *data = block;
        size_t got = fread(*data + total_length, 1, block_length, file);
        total_length += (int)got;
        /* a comment or plaintext block is printed with %s by the info
         * callbacks, the block itself has no terminator
         */
        (*data)[total_length] = '\0';
        if (got < block_length)
            break;
    }
    return total_length;
}


Graphic* gif_increment_graphics(GIF* gif) {
    if (gif->graphic_count++ == 0) {
        gif->graphics = (Graphic*)malloc(sizeof(Graphic));
    } else {
        gif->graphics = (Graphic*)realloc(gif->graphics, gif->graphic_count * sizeof(Graphic));
    }
    Graphic* newest = gif->graphics + gif->graphic_count - 1;
    newest->has_control = false;
    newest->control = NULL;
    newest->type = 0;
    newest->image = NULL;
    newest->plaintext = NULL;
    return newest;
}

Graphic* gif_next_dataless_graphic(GIF* gif) {
    if (gif->graphic_count != 0) {
        Graphic* graphic = gif->graphics + gif->graphic_count - 1;
        if (graphic->type == 0) {
            return graphic;
        }
    }
    return gif_increment_graphics(gif);
}

/* 4-pass interlace reorder per GIF89a Image Descriptor interlace_flag:
 *   pass 0: start 0, step 8
 *   pass 1: start 4, step 8
 *   pass 2: start 2, step 4
 *   pass 3: start 1, step 2
 * LZW writes contiguous scanlines in pass order; we reorder to normal
 * top-to-bottom row order in-place. */
static void gif_deinterlace(uint8_t *data, int width, int height)
{
    static const int ps[4] = {0, 4, 2, 1};
    static const int pd[4] = {8, 8, 4, 2};
    uint8_t *tmp = (uint8_t*)malloc((size_t)width * height);
    if (!tmp) return;
    int src = 0;
    for (int pass = 0; pass < 4; pass++) {
        for (int dst_row = ps[pass]; dst_row < height; dst_row += pd[pass]) {
            if (src >= height) break;
            memcpy(tmp + (size_t)dst_row * width, data + (size_t)src * width, width);
            src++;
        }
    }
    memcpy(data, tmp, (size_t)width * height);
    free(tmp);
}

void read_image(GIF* gif, FILE* f) {
    Image* image = (Image*)calloc(1, sizeof(Image));
    if (image == NULL)
        return;
    if (fread(&image->image_dsc, sizeof(struct image_descriptor), 1, f) != 1)
        image->image_dsc.width = image->image_dsc.height = 0;

    uint32_t ct_size = 0;
    if (image->image_dsc.local_color_table_flag) {
        ct_size = color_table_size(image->image_dsc.local_color_table_size);
        size_t entries = ct_size;
        image->local_ct = (Color*)calloc(entries, sizeof(Color));
        if (image->local_ct == NULL)
            ct_size = 0;
        else
            FFREAD_IGNORE(image->local_ct, sizeof(Color), entries, f);
    } else {
        image->local_ct = NULL;
    }

    uint64_t image_data_length = image_data_length_of(&image->image_dsc);
    uint8_t* compressed = NULL;
    int compressed_length = 0;
    image->indices = NULL;
    image->data = NULL;

    if (image_data_length == 0) {
        VERR(gif, "invalid image size %dx%d",
             image->image_dsc.width, image->image_dsc.height);
        goto out;
    }

    image->indices = (uint8_t*)calloc((size_t)image_data_length, 1);
    image->data = (uint8_t*)calloc((size_t)image_data_length, 4);
    if (!image->indices || !image->data)
        goto out;

    /* LZW → indices buffer (1 byte per pixel) */
    {
        int lzw_code_size = fgetc(f);
        if (lzw_code_size < GIF_MIN_CODE_SIZE || lzw_code_size > GIF_MAX_CODE_SIZE) {
            VERR(gif, "invalid lzw minimum code size [%d]", lzw_code_size);
            goto out;
        }
        compressed_length = read_blocks(&compressed, f);
        if (compressed == NULL || compressed_length <= 0)
            goto out;

        if (lzw_decode_gif(1, lzw_code_size, compressed, compressed_length,
                           image->indices, (int)image_data_length) != (int)image_data_length) {
            VERR(gif, "lzw stream does not match the image size");
            goto out;
        }
    }

    /* de-interlace if the flag is set */
    if (image->image_dsc.interlace_flag)
        gif_deinterlace(image->indices, image->image_dsc.width, image->image_dsc.height);

    /* resolve color table; no table = can't render → bail */
    Color* ct = image->local_ct ? image->local_ct : gif->global_ct;
    uint32_t resolved_ct_size =
        image->local_ct ? ct_size : color_table_size(gif->ls_dsc.global_color_table_size);
    if (!gif->ls_dsc.global_color_table_flag && image->local_ct == NULL)
        resolved_ct_size = 0;
    if (ct == NULL || resolved_ct_size == 0) {
        VERR(gif, "no color table available for the image");
        goto out;
    }

    /* now we have indices + ct; find the previous Graphic (attached GCE) to
     * honour transparent_color_flag / transparent_color_index */
    Graphic* graphic = gif_next_dataless_graphic(gif);
    graphic->type = GRAPHIC_IMAGE;
    graphic->image = image;

    bool have_transp = false;
    uint8_t transp_idx = 0;
    if (graphic->has_control && graphic->control && graphic->control->transparent_color_flag) {
        have_transp = true;
        transp_idx = graphic->control->transparent_color_index;
    }

    /* look up colours from indices → BGRA; skip transparent pixels */
    {
        uint8_t* p = image->indices;
        uint8_t* q = image->data;
        int w = image->image_dsc.width, h = image->image_dsc.height;
        for (int j = 0; j < h; j++) {
            for (int i = 0; i < w; i++) {
                uint8_t cindex = p[j * w + i];
                if (have_transp && cindex == transp_idx) {
                    *q++ = 0; *q++ = 0; *q++ = 0; *q++ = 0;
                    continue;
                }
                if (cindex >= resolved_ct_size) {
                    *q++ = 0; *q++ = 0; *q++ = 0; *q++ = 0xFF;
                    continue;
                }
                Color c = ct[cindex];
                *q++ = c.b; *q++ = c.g; *q++ = c.r; *q++ = 0xFF;
            }
        }
    }

    free(compressed);
    return;

out:
    free(compressed);
    image_free(image);
}

void 
read_plaintext_ext(GIF* gif, FILE* f) 
{
    // no one ever uses this, but hey. if you want it, it's here.
    PlainText* plaintext = (PlainText*)malloc(sizeof(PlainText));
    FFREAD_IGNORE(&plaintext->text_ext, sizeof(struct plaintext_extension), 1, f);
    plaintext->text_length = read_blocks((uint8_t**)(&plaintext->text), f);
    fgetc(f);

    Graphic* graphic = gif_next_dataless_graphic(gif);
    graphic->type = GRAPHIC_PLAINTEXT;
    graphic->plaintext = plaintext;
}

void 
read_graphic_control_ext(GIF* gif, FILE* file) 
{
    struct graphic_control_extension *ctrl = malloc(sizeof(struct graphic_control_extension));
    FFREAD_IGNORE(ctrl, sizeof(struct graphic_control_extension), 1, file);

    Graphic* graphic = gif_increment_graphics(gif);
    graphic->has_control = true;
    graphic->control = ctrl;
    graphic->type = 0;
}

Extension* gif_increment_extensions(GIF* gif) {
    if (gif->extension_count++ == 0) {
        gif->extensions = (Extension*)malloc(sizeof(Extension));
    } else {
        gif->extensions = (Extension*)realloc(gif->extensions, gif->extension_count * sizeof(Extension));
    }
    return gif->extensions + gif->extension_count - 1;
}

void read_comment_ext(GIF* gif, FILE* file) {
    Comment* comment = (Comment*)malloc(sizeof(Comment));
    comment->text_length = read_blocks((uint8_t**)&comment->text, file);

    Extension* extension = gif_increment_extensions(gif);
    extension->type = EXTENSION_COMMENT;
    extension->comment = comment;
}

void read_application_ext(GIF* gif, FILE* f) {
    Application* application = (Application*)malloc(sizeof(Application));
    
    FFREAD_IGNORE(&application->app_ext, sizeof(struct application_extension), 1, f);
    application->data_length = read_blocks(&application->data, f);

    /* Netscape 2.0 application extension: 3-byte sub-block
     *   [sub_id = 1][loop_count uint16 LE]
     * loop_count == 0 means infinite. */
    if (application->data_length == 3 && application->data) {
        if (!memcmp(application->app_ext.identifier, "NETSCAPE2.0", 11) &&
            application->data[0] == 1) {
            gif->loop_count = (int)application->data[1] |
                              ((int)application->data[2] << 8);
        }
    }

    Extension* extension = gif_increment_extensions(gif);
    extension->type = EXTENSION_APPLICATION;
    extension->application = application;
}

void read_extension(GIF* gif, FILE* file) {
    uint8_t extension_code = (uint8_t)fgetc(file);
    switch (extension_code) {
    case GRAPHIC_PLAINTEXT:
        read_plaintext_ext(gif, file);
        break;

    case EXTENSION_APPLICATION:
        read_application_ext(gif, file);
        break;

    case EXTENSION_COMMENT:
        read_comment_ext(gif, file);
        break;

    case GRAPHIC_CONTROL:
        read_graphic_control_ext(gif, file);
        break;
    }
}

void read_contents(GIF* gif, FILE* file) {
    while (!feof(file)) {
        uint8_t block_code = (uint8_t)fgetc(file);
        switch (block_code) {
        case GRAPHIC_IMAGE:
            read_image(gif, file);
            break;

        case EXTENSION_INTRODUCER:
            read_extension(gif, file);
            break;

        case 0:
            break;

        case TRAILER:
            return;

        default:
            VERR(gif, "invalid block code [%x]", block_code);
            return;
        }
    }
}

void read_gif(FILE* f, GIF *gif) {

    gif->graphic_count = 0;
    gif->extension_count = 0;
    gif->graphics = NULL;
    gif->extensions = NULL;
    gif->loop_count = -1;
    FFREAD_IGNORE(&gif->file_h, 1, GIF_FILE_HEADER_LEN, f);
    if (fread(&gif->ls_dsc, 1, sizeof(struct logical_screen_descriptor), f) !=
        sizeof(struct logical_screen_descriptor)) {
        gif->ls_dsc.global_color_table_flag = 0;
        gif->ls_dsc.global_color_table_size = 0;
    }

    if (gif->ls_dsc.global_color_table_flag) {
        gif->global_ct = (Color*)calloc(GIF_MAX_COLOR_TABLE, sizeof(Color));
        if (gif->global_ct)
            FFREAD_IGNORE(gif->global_ct, sizeof(Color),
                  color_table_size(gif->ls_dsc.global_color_table_size), f);
        else
            gif->ls_dsc.global_color_table_flag = 0;
    } else {
        gif->global_ct = NULL;
    }
    read_contents(gif, f);

}

static bool
graphic_is_image(const Graphic* g)
{
    return g->type == GRAPHIC_IMAGE && g->image && g->image->indices;
}

/* ---- canvas helpers (used by the animation-aware GIF_load) ---- */

static void
gif_copy_canvas(uint8_t *dst, int dst_pitch,
                const uint8_t *src, int src_pitch,
                const GIF *g)
{
    int w = g->ls_dsc.screen_witdh;
    int h = g->ls_dsc.screen_height;
    for (int y = 0; y < h; y++)
        memcpy(dst + (size_t)y * dst_pitch,
               src + (size_t)y * src_pitch,
               (size_t)w * 4);
}

/* What an empty canvas, or a frame disposed to the background, is filled
 * with.  As ffmpeg does: transparent (white with zero alpha) when the frame
 * in question has a transparent index or there is no global palette,
 * otherwise the opaque background colour.  Browsers ignore the background
 * colour altogether; ffmpeg is what the reference frames come from. */
static void
gif_background_pixel(const GIF *g, const Graphic *gr, uint8_t px[4])
{
    bool transp = gr && gr->has_control && gr->control &&
                  gr->control->transparent_color_flag;
    if (transp || !g->ls_dsc.global_color_table_flag || !g->global_ct) {
        px[0] = px[1] = px[2] = 0xFF;
        px[3] = 0;
        return;
    }
    Color bg = g->global_ct[g->ls_dsc.background_color_index];
    px[0] = bg.b;
    px[1] = bg.g;
    px[2] = bg.r;
    px[3] = 0xFF;
}

/* the canvas before the first frame, which decides how it is filled */
static void
gif_fill_background(uint8_t *canvas, int pitch, const GIF *g,
                    const Graphic *first)
{
    int w = g->ls_dsc.screen_witdh, h = g->ls_dsc.screen_height;
    uint8_t px[4];
    gif_background_pixel(g, first, px);
    for (int y = 0; y < h; y++) {
        uint8_t *row = canvas + (size_t)y * pitch;
        for (int x = 0; x < w; x++) {
            memcpy(row + x * 4, px, 4);
        }
    }
}

/* Compose one decoded image tile onto the canvas. Pixels whose index equals
 * transparent_color_index (when enabled by the GCE) are skipped so the
 * canvas keeps whatever was underneath. */
static void
gif_compose_frame(uint8_t *canvas, int pitch,
                  const Graphic *gr, const GIF *g)
{
    const Image *img = gr->image;
    int L = img->image_dsc.left, T = img->image_dsc.top;
    int W = img->image_dsc.width, H = img->image_dsc.height;
    int cw = g->ls_dsc.screen_witdh, ch = g->ls_dsc.screen_height;

    bool have_transp = false;
    uint8_t transp_idx = 0;
    if (gr->has_control && gr->control && gr->control->transparent_color_flag) {
        have_transp = true;
        transp_idx = gr->control->transparent_color_index;
    }

    Color *ct = img->local_ct ? img->local_ct : g->global_ct;
    uint32_t ct_size = img->local_ct
        ? color_table_size(img->image_dsc.local_color_table_size)
        : (g->ls_dsc.global_color_table_flag
           ? color_table_size(g->ls_dsc.global_color_table_size) : 0);

    for (int y = 0; y < H; y++) {
        int cy = T + y;
        if (cy < 0 || cy >= ch) continue;
        const uint8_t *sr = img->indices + (size_t)y * W;
        uint8_t *dr = canvas + (size_t)cy * pitch;
        for (int x = 0; x < W; x++) {
            int cx = L + x;
            if (cx < 0 || cx >= cw) continue;
            uint8_t idx = sr[x];
            if (have_transp && idx == transp_idx) continue;
            Color c;
            if (!ct || ct_size == 0 || idx >= ct_size) {
                dr[cx*4+0] = dr[cx*4+1] = dr[cx*4+2] = 0;
                dr[cx*4+3] = 0xFF;
                continue;
            }
            c = ct[idx];
            dr[cx*4+0] = c.b; dr[cx*4+1] = c.g;
            dr[cx*4+2] = c.r; dr[cx*4+3] = 0xFF;
        }
    }
}

/* dispose=2: clear the *previous* frame's own rectangle to the background
 * colour (GIF89a spec — NOT the whole canvas). */
static void
gif_dispose_clear_prev(uint8_t *canvas, int pitch,
                       const Graphic *prev, const GIF *g)
{
    if (!prev || !prev->image) return;
    const Image *img = prev->image;
    int L = img->image_dsc.left, T = img->image_dsc.top;
    int W = img->image_dsc.width, H = img->image_dsc.height;
    int cw = g->ls_dsc.screen_witdh, ch = g->ls_dsc.screen_height;
    uint8_t px[4];
    gif_background_pixel(g, prev, px);
    for (int y = 0; y < H; y++) {
        int cy = T + y;
        if (cy < 0 || cy >= ch) continue;
        uint8_t *row = canvas + (size_t)cy * pitch;
        for (int x = 0; x < W; x++) {
            int cx = L + x;
            if (cx < 0 || cx >= cw) continue;
            memcpy(row + cx * 4, px, 4);
        }
    }
}

static struct pic *
pic_new_fullcanvas(int w, int h)
{
    struct pic *p = pic_alloc(sizeof(void*));
    free(p->pic); p->pic = NULL;
    p->width = w; p->height = h; p->depth = 32;
    p->pitch = ((w * 32 + 31) >> 5) << 2;   /* 32-byte aligned */
    p->pixels = calloc((size_t)p->pitch * h, 1);
    /* the canvas holds B,G,R,A bytes; BGRA8888 names a packed word from
     * its high bits down, which is those bytes reversed on little endian */
    p->format = CS_PIXELFORMAT_BGRA_BYTES;
    p->left = 0; p->top = 0;
    return p;
}

static struct pic *
GIF_load(const char *filename, int skip_flag UNUSED)
{
    struct pic *holder = pic_alloc(sizeof(GIF));
    GIF* g = (GIF *)holder->pic;
    FILE* f = mfile_open(filename);
    if (f == NULL) { pic_free(holder); return NULL; }
    read_gif(f, g);
    fclose(f);

    int cw = g->ls_dsc.screen_witdh, ch = g->ls_dsc.screen_height;
    if (cw <= 0 || ch <= 0) {
        VERR(gif, "invalid canvas size");
        GIF_free(holder);
        return NULL;
    }

    /* the logical screen is two 16 bit fields, so a damaged header can ask
     * for a 16 GiB canvas; keep it to something a 32 bit int can index */
    if ((int64_t)cw * ch > (1 << 28)) {
        VERR(gif, "canvas %dx%d is too large", cw, ch);
        GIF_free(holder);
        return NULL;
    }
    int pitch = cw * 4, bytes = pitch * ch;

    /* Single-frame shortcut: graphic_count == 1 AND it's an image is returned
     * directly as file_load's return value (legacy contract). Multi-frame
     * animations (graphic_count > 1) always go to the queue — this also
     * covers files where a plaintext / app block precedes the single image. */
    if (g->graphic_count == 1 && graphic_is_image(&g->graphics[0])) {
        Graphic *gr = &g->graphics[0];

        uint8_t *canvas = (uint8_t*)calloc((size_t)bytes, 1);
        if (!canvas) {
            GIF_free(holder);
            return NULL;
        }
        gif_fill_background(canvas, pitch, g, gr);
        gif_compose_frame(canvas, pitch, gr, g);

        struct pic *p = pic_new_fullcanvas(cw, ch);
        gif_copy_canvas((uint8_t*)p->pixels, p->pitch, canvas, pitch, g);
        if (gr->has_control && gr->control)
            pic_set_duration(p, (uint32_t)gr->control->delay_time * 10u);
        else
            pic_set_duration(p, 100u);

        free(canvas);
        /* single frame owns the GIF container — file_free → GIF_free releases it */
        p->pic = holder->pic;
        holder->pic = NULL;
        pic_free(holder);
        return p;
    }

    uint8_t *canvas = (uint8_t*)calloc((size_t)bytes, 1);
    uint8_t *prev_before = (uint8_t*)calloc((size_t)bytes, 1);
    if (!canvas || !prev_before) {
        free(canvas); free(prev_before);
        GIF_free(holder);
        return NULL;
    }

    /* prev_before 存"canvas 在 [dispose 应用后、compose 本帧前] 的状态"。
     * 下一帧若 prev_dispose==3 就恢复到这里。只需要一张：
     * 单帧路径（dispose=0/1/2） prev_before 始终被覆盖但未被使用；
     * dispose=3 只看这一张，因为它要恢复的是上一帧 compose 之前。 */
    {
        const Graphic *first = NULL;
        for (int i = 0; i < g->graphic_count && !first; i++) {
            if (graphic_is_image(&g->graphics[i])) {
                first = &g->graphics[i];
            }
        }
        gif_fill_background(canvas, pitch, g, first);
    }
    gif_copy_canvas(prev_before, pitch, canvas, pitch, g);

    int prev_dispose = 1;   /* previous frame's disposal, default: do nothing */
    Graphic *prev_img = NULL;
    struct pic *last = NULL;

    for (int i = 0; i < g->graphic_count; i++) {
        Graphic *gr = &g->graphics[i];
        if (!graphic_is_image(gr)) continue;

        /* 1. apply previous frame's disposal
         *    dispose=3 恢复到"prev_before"（即上一帧 compose 前的状态） */
        if (prev_dispose == 3)
            gif_copy_canvas(canvas, pitch, prev_before, pitch, g);
        else if (prev_dispose == 2 && prev_img)
            gif_dispose_clear_prev(canvas, pitch, prev_img, g);
        /* dispose 0/1 = leave alone (default) */

        /* 2. snapshot canvas *after* dispose applied but *before* compose
         *    — this is what next frame's dispose=3 must restore to */
        gif_copy_canvas(prev_before, pitch, canvas, pitch, g);

        /* 3. compose this frame tile onto the persistent canvas */
        gif_compose_frame(canvas, pitch, gr, g);

        /* 4. snapshot the full canvas into a newly-malloc'd pic; its pitch
         *    may be wider than the canvas, so copy line-by-line */
        struct pic *sn = pic_new_fullcanvas(cw, ch);
        gif_copy_canvas((uint8_t*)sn->pixels, sn->pitch, canvas, pitch, g);
        if (gr->has_control && gr->control)
            pic_set_duration(sn, (uint32_t)gr->control->delay_time * 10u);
        else
            pic_set_duration(sn, 100u);

        /* 5. enqueue; ring_queue has a bounded buffer so file_enqueue_pic
         *    returns false when full — drop and bail out cleanly */
        if (!file_enqueue_pic(sn)) {
            /* fprintf instead of VERR: VLOG is #ifndef NDEBUG guarded,
             * so Release builds would silently bail out with zero
             * observability when the bounded queue fills up. */
            fprintf(stderr, "GIF(gif_load): ring queue full (cap=64), dropping frame at line %d\n",
                    __LINE__);
            free(sn->pixels); pic_free(sn); break;
        }

        /* 6. remember this frame's metadata for the next iteration */
        prev_dispose = (gr->has_control && gr->control)
                        ? gr->control->disposal_method : 1;
        prev_img = gr;
        last = sn;
    }

    free(canvas); free(prev_before);

    if (last == NULL) {
        /* no valid frame produced — free GIF container ourselves */
        GIF_free(holder);
        return NULL;
    }

    /* Contract: the *last* queued frame owns the GIF container so that
     * callers (picinfo.c, GIF_info) can reach the original GIF struct.
     * All other queued frames carry p->pic == NULL and only own pixels. */
    last->pic = holder->pic;
    holder->pic = NULL;
    pic_free(holder);
    return NULL;
}

static int 
GIF_probe(FILE *f)
{
    struct gif_file_header head;
    if (f == NULL) {
        return -ENOENT;
    }
    int len = fread(&head, 1, GIF_FILE_HEADER_LEN, f);
    if (len < 6) {
        return -EBADF;
    }
    if (!memcmp(&head, "GIF89a", GIF_FILE_HEADER_LEN) || 
        !memcmp(&head, "GIF87a", GIF_FILE_HEADER_LEN)) {
        return 0;
    }
    return -EINVAL;
}

static Graphic*
gif_graphic_at(GIF* g, int index)
{
    if (index < 0 || index >= g->graphic_count)
        return NULL;
    return &g->graphics[index];
}

static void 
GIF_info(FILE* f, struct pic* p)
{
    GIF *g = (GIF*)(p->pic);
    Graphic* first = gif_graphic_at(g, 0);
    fprintf(f, "GIF file format:\n");
    fprintf(f, "version %c%c%c\n", g->file_h.version[0], g->file_h.version[1], g->file_h.version[2]);
    fprintf(f, "\timage width %d height %d:\n", g->ls_dsc.screen_witdh, g->ls_dsc.screen_height);
    fprintf(f, "\tbackground_color_index: %d\n", g->ls_dsc.background_color_index);
    fprintf(f, "\taspect_ratio: %.2f\n", g->ls_dsc.pixel_aspect_ratio?((g->ls_dsc.pixel_aspect_ratio + 15)/64.0) : 0);
    if (g->ls_dsc.global_color_table_flag) {
        fprintf(f, "\tglobal_ct_resolution: %d\n", g->ls_dsc.global_color_resolution+1);
        fprintf(f, "\tglobal_ct_size: %d\n", 2 << g->ls_dsc.global_color_table_size);
        fprintf(f, "\tglobal_ct_sorted: %d\n", g->ls_dsc.global_color_sort_flag);
    }
    fprintf(f, "------------------------------\n");
    fprintf(f, "\tgraphic_count: %d\n", g->graphic_count);
    fprintf(f, "\textension_count: %d\n", g->extension_count);
    if (first == NULL) {
        fprintf(f, "\tno graphic block\n");
        return;
    }
    if (first->has_control) {
        fprintf(f, "\tfirst image: disposal_method %d\n", first->control->disposal_method);
        fprintf(f, "\tfirst image: delay_time %d\n", first->control->delay_time);
    }
    if (first->image == NULL) {
        fprintf(f, "\tfirst graphic: image type %d\n", first->type);
        return;
    }
    fprintf(f, "\tfirst image: width %d height %d\n", first->image->image_dsc.width,
                first->image->image_dsc.height);
    fprintf(f, "\tfirst image: left %d top %d\n", first->image->image_dsc.left,
                first->image->image_dsc.top);
    fprintf(f, "\tfirst image: interlace %d\n", first->image->image_dsc.interlace_flag);
    fprintf(f, "\tfirst image: local_color_flag %d\n", first->image->image_dsc.local_color_table_flag);

    if (g->graphic_count > 1) {
        Graphic* second = &g->graphics[1];
        if (second->has_control) {
            fprintf(f, "\tsecond image: disposal_method %d\n", second->control->disposal_method);
            fprintf(f, "\tsecond image: delay_time %d\n", second->control->delay_time);
        }
        fprintf(f, "\tsecond image: image type %d\n", second->type);
        if (second->image) {
            fprintf(f, "\tsecond image: width %d height %d\n", second->image->image_dsc.width,
                        second->image->image_dsc.height);
            fprintf(f, "\tsecond image: left %d top %d\n", second->image->image_dsc.left,
                        second->image->image_dsc.top);
            fprintf(f, "\tsecond image: interlace %d\n", second->image->image_dsc.interlace_flag);
            fprintf(f, "\tsecond image: local_color_flag %d\n", second->image->image_dsc.local_color_table_flag);
        }
        fprintf(f, "------------------------------\n");
        if (g->extension_count) {
            for(int i = 0; i < g->extension_count; i ++) {
                switch(g->extensions[i].type) {
                    case EXTENSION_COMMENT:
                        fprintf(f, "\tcomment extension:\n");
                        fprintf(f, "\t%s\n", g->extensions[i].comment->text ?
                                g->extensions[i].comment->text : "");
                        break;
                    case EXTENSION_APPLICATION:
                        fprintf(f, "\tapp extension:\n");
                        fprintf(f, "\tid %c%c%c%c%c%c%c%c\n", g->extensions[i].application->app_ext.identifier[0],
                        g->extensions[i].application->app_ext.identifier[1],g->extensions[i].application->app_ext.identifier[2],
                        g->extensions[i].application->app_ext.identifier[3],g->extensions[i].application->app_ext.identifier[4],
                        g->extensions[i].application->app_ext.identifier[5],g->extensions[i].application->app_ext.identifier[6],
                        g->extensions[i].application->app_ext.identifier[7]);
                        break;
                    default:
                        fprintf(f, "\tunknown extension\n");
                        break;
                }
            }
        }
    }
}

void image_free(Image* image) {
    if (image->image_dsc.local_color_table_flag)
        free(image->local_ct);

    free(image->indices);
    free(image->data);
    free(image);
}

void plaintext_free(PlainText* plaintext) {
    free(plaintext->text);
    free(plaintext);
}

void graphic_free(Graphic* graphic) {
    if (graphic->has_control)
        free(graphic->control);

    switch (graphic->type) {
    case GRAPHIC_IMAGE:
        image_free(graphic->image);
        break;
    case GRAPHIC_PLAINTEXT:
        plaintext_free(graphic->plaintext);
        break;
    }
}

void comment_free(Comment* comment) {
    free(comment->text);
    free(comment);
}

void application_free(Application* application) {
    free(application->data);
    free(application);
}

void extension_free(Extension* extension) {
    switch (extension->type) {
    case EXTENSION_COMMENT:
        comment_free(extension->comment);
        break;
    case EXTENSION_APPLICATION:
        application_free(extension->application);
        break;
    }
}

void GIF_free(struct pic *p) {
    GIF* gif = (GIF*)(p->pic);
    if (gif) {
        if (gif->graphic_count) {
            while (gif->graphic_count)
                graphic_free(gif->graphics + --gif->graphic_count);
            free(gif->graphics);
        }

        if (gif->extension_count) {
            while (gif->extension_count)
                extension_free(gif->extensions + --gif->extension_count);
            free(gif->extensions);
        }

        if (gif->ls_dsc.global_color_table_flag)
            free(gif->global_ct);
    }
    /* pic_new_fullcanvas owns its pixel buffer directly */
    free(p->pixels);
    p->pixels = NULL;
    pic_free(p);
}
/* ------------------------------------------------------------ encoder */

/* a pixel with less alpha than this becomes the transparent index; GIF
 * transparency is all or nothing */
#define GIF_ALPHA_CUT 128

/* Exact palette: the distinct colours of the opaque pixels, if there are
 * at most max of them.  Returns the count, or -1 when there are more. */
static int
gif_exact_palette(const uint8_t *bgra, size_t npx, int max, uint32_t *pal)
{
    enum { SLOTS = 1024 };    /* open addressing, under a quarter full */
    uint32_t keys[SLOTS];
    memset(keys, 0xFF, sizeof(keys));
    int n = 0;
    for (size_t i = 0; i < npx; i++) {
        const uint8_t *s = bgra + 4 * i;
        if (s[3] < GIF_ALPHA_CUT) {
            continue;
        }
        uint32_t c = (uint32_t)s[2] << 16 | (uint32_t)s[1] << 8 | s[0];
        unsigned h = (c * 2654435761u) >> 22;
        while (keys[h] != 0xFFFFFFFFu && keys[h] != c) {
            h = (h + 1) & (SLOTS - 1);
        }
        if (keys[h] == c) {
            continue;
        }
        if (n == max) {
            return -1;
        }
        keys[h] = c;
        pal[n++] = c;
    }
    return n;
}

/* Median cut over a 5:5:5 histogram: start from one box holding every
 * cell, repeatedly split the box with the most pixels (that can still be
 * split) at the pixel median of its longest axis, then give each box the
 * pixel weighted mean colour of its cells. */
struct gif_cell {
    uint32_t count;
    uint64_t sum[3];    /* r, g, b sums over the pixels in the cell */
};

struct gif_box {
    int lo[3], hi[3];   /* inclusive 5 bit bounds */
    uint64_t count;
};

static uint64_t
gif_box_count(const struct gif_cell *hist, struct gif_box *b)
{
    /* shrink to the occupied cells while counting */
    int lo[3] = {31, 31, 31}, hi[3] = {0, 0, 0};
    uint64_t n = 0;
    for (int r = b->lo[0]; r <= b->hi[0]; r++)
        for (int g = b->lo[1]; g <= b->hi[1]; g++)
            for (int c = b->lo[2]; c <= b->hi[2]; c++) {
                uint32_t k = hist[r << 10 | g << 5 | c].count;
                if (!k) {
                    continue;
                }
                n += k;
                int v[3] = {r, g, c};
                for (int a = 0; a < 3; a++) {
                    lo[a] = v[a] < lo[a] ? v[a] : lo[a];
                    hi[a] = v[a] > hi[a] ? v[a] : hi[a];
                }
            }
    if (n) {
        memcpy(b->lo, lo, sizeof(lo));
        memcpy(b->hi, hi, sizeof(hi));
    }
    b->count = n;
    return n;
}

static int
gif_median_cut(const uint8_t *bgra, size_t npx, int max, uint32_t *pal)
{
    struct gif_cell *hist = calloc(32768, sizeof(*hist));
    struct gif_box *box = malloc(sizeof(*box) * (size_t)max);
    if (!hist || !box) {
        free(hist);
        free(box);
        return -1;
    }
    for (size_t i = 0; i < npx; i++) {
        const uint8_t *s = bgra + 4 * i;
        if (s[3] < GIF_ALPHA_CUT) {
            continue;
        }
        struct gif_cell *c = &hist[(s[2] >> 3) << 10 | (s[1] >> 3) << 5 | s[0] >> 3];
        c->count++;
        c->sum[0] += s[2];
        c->sum[1] += s[1];
        c->sum[2] += s[0];
    }
    int n = 1;
    box[0] = (struct gif_box){{0, 0, 0}, {31, 31, 31}, 0};
    if (!gif_box_count(hist, &box[0])) {
        n = 0;
    }
    while (n > 0 && n < max) {
        int pick = -1;
        for (int i = 0; i < n; i++) {
            int splittable = box[i].lo[0] < box[i].hi[0] ||
                             box[i].lo[1] < box[i].hi[1] ||
                             box[i].lo[2] < box[i].hi[2];
            if (splittable && (pick < 0 || box[i].count > box[pick].count)) {
                pick = i;
            }
        }
        if (pick < 0) {
            break;      /* every box is down to one cell */
        }
        struct gif_box *b = &box[pick];
        int axis = 0;
        for (int a = 1; a < 3; a++) {
            if (b->hi[a] - b->lo[a] > b->hi[axis] - b->lo[axis]) {
                axis = a;
            }
        }
        /* pixels per slice along the axis, then the median slice */
        uint64_t slice[32] = {0};
        for (int r = b->lo[0]; r <= b->hi[0]; r++)
            for (int g = b->lo[1]; g <= b->hi[1]; g++)
                for (int c = b->lo[2]; c <= b->hi[2]; c++) {
                    int v[3] = {r, g, c};
                    slice[v[axis]] += hist[r << 10 | g << 5 | c].count;
                }
        uint64_t acc = 0;
        int cut = b->lo[axis];
        for (int v = b->lo[axis]; v < b->hi[axis]; v++) {
            acc += slice[v];
            cut = v;
            if (acc * 2 >= b->count) {
                break;
            }
        }
        struct gif_box nb = *b;
        b->hi[axis] = cut;
        nb.lo[axis] = cut + 1;
        gif_box_count(hist, b);
        gif_box_count(hist, &nb);
        box[n++] = nb;
    }
    for (int i = 0; i < n; i++) {
        uint64_t sum[3] = {0, 0, 0}, k = 0;
        for (int r = box[i].lo[0]; r <= box[i].hi[0]; r++)
            for (int g = box[i].lo[1]; g <= box[i].hi[1]; g++)
                for (int c = box[i].lo[2]; c <= box[i].hi[2]; c++) {
                    const struct gif_cell *cell = &hist[r << 10 | g << 5 | c];
                    k += cell->count;
                    for (int a = 0; a < 3; a++) {
                        sum[a] += cell->sum[a];
                    }
                }
        uint32_t rgb[3];
        for (int a = 0; a < 3; a++) {
            rgb[a] = k ? (uint32_t)((sum[a] + k / 2) / k) : 0;
        }
        pal[i] = rgb[0] << 16 | rgb[1] << 8 | rgb[2];
    }
    free(hist);
    free(box);
    return n;
}

static int
gif_nearest(const uint32_t *pal, int n, int r, int g, int b)
{
    int best = 0;
    int bestd = INT_MAX;
    for (int i = 0; i < n; i++) {
        int dr = (int)(pal[i] >> 16) - r;
        int dg = (int)(pal[i] >> 8 & 0xFF) - g;
        int db = (int)(pal[i] & 0xFF) - b;
        int d = dr * dr + dg * dg + db * db;
        if (d < bestd) {
            bestd = d;
            best = i;
        }
    }
    return best;
}

static int
gif_clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* Write a single image GIF89a.  A picture of at most 256 colours (255
 * when some pixel is transparent) keeps them exactly; anything else is
 * reduced by median cut and Floyd-Steinberg dithered.  Pixels with alpha
 * below GIF_ALPHA_CUT become the transparent index, which a Graphic
 * Control Extension declares. */
static void
GIF_encode(struct pic *p, const char *fname)
{
    if (p->width <= 0 || p->height <= 0 || p->width > 0xFFFF || p->height > 0xFFFF) {
        VERR(gif, "%dx%d does not fit a GIF", p->width, p->height);
        return;
    }
    /* lzw_encode_gif takes int lengths, and its output buffer is sized
     * for the worst case of 1.5 bytes per pixel */
    if ((size_t)p->width * p->height > ((size_t)INT_MAX - 16) / 3 * 2) {
        VERR(gif, "%dx%d is too large to encode", p->width, p->height);
        return;
    }
    uint8_t *bgra = cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                 p->format);
    if (!bgra) {
        VERR(gif, "cannot encode pixel format 0x%x", (unsigned)p->format);
        return;
    }
    const int w = p->width, h = p->height;
    const size_t npx = (size_t)w * h;
    int transparent = 0;
    for (size_t i = 0; i < npx && !transparent; i++) {
        transparent = bgra[4 * i + 3] < GIF_ALPHA_CUT;
    }
    const int max = transparent ? 255 : 256;
    uint32_t pal[256];
    int exact = 1;
    int n = gif_exact_palette(bgra, npx, max, pal);
    if (n < 0) {
        exact = 0;
        n = gif_median_cut(bgra, npx, max, pal);
    }
    uint8_t *idx = malloc(npx);
    size_t zcap = npx * 3 / 2 + 16;
    uint8_t *z = malloc(zcap);
    int *err = calloc((size_t)(w + 2) * 2 * 3, sizeof(int));
    int16_t *cache = malloc(sizeof(int16_t) * 32768);
    FILE *f = NULL;
    if (n < 0 || !idx || !z || !err || !cache) {
        VERR(gif, "out of memory for %dx%d", w, h);
        goto out;
    }
    if (n == 0) {
        pal[n++] = 0;    /* every pixel transparent: one dummy colour */
    }
    const int tindex = n;           /* the slot after the colours */
    const int entries = n + transparent;
    int bits = 1;
    while ((1 << bits) < entries) {
        bits++;
    }
    const int codesize = bits < 2 ? 2 : bits;

    /* the nearest palette entry of each 5:5:5 cell, found when first used;
     * the exact path looks colours up at full precision instead */
    for (int i = 0; i < 32768; i++) {
        cache[i] = -1;
    }
    for (int y = 0; y < h; y++) {
        /* two error rows of (w + 2) * 3, the current and the next */
        int *cur = err + (size_t)(y & 1) * (w + 2) * 3;
        int *nxt = err + (size_t)((y + 1) & 1) * (w + 2) * 3;
        memset(nxt, 0, sizeof(int) * (size_t)(w + 2) * 3);
        for (int x = 0; x < w; x++) {
            const uint8_t *s = bgra + 4 * ((size_t)y * w + x);
            uint8_t *d = idx + (size_t)y * w + x;
            if (s[3] < GIF_ALPHA_CUT) {
                *d = (uint8_t)tindex;
                continue;
            }
            if (exact) {
                uint32_t c = (uint32_t)s[2] << 16 | (uint32_t)s[1] << 8 | s[0];
                int k = 0;
                while (pal[k] != c) {
                    k++;
                }
                *d = (uint8_t)k;
                continue;
            }
            int *e = cur + (x + 1) * 3;
            int r = gif_clamp8(s[2] + e[0] / 16);
            int g = gif_clamp8(s[1] + e[1] / 16);
            int b = gif_clamp8(s[0] + e[2] / 16);
            int cell = (r >> 3) << 10 | (g >> 3) << 5 | b >> 3;
            if (cache[cell] < 0) {
                cache[cell] = (int16_t)gif_nearest(pal, n, (r & ~7) | 4,
                                                   (g & ~7) | 4, (b & ~7) | 4);
            }
            int k = cache[cell];
            *d = (uint8_t)k;
            /* spread the error: 7/16 right, 3/16, 5/16, 1/16 below */
            int q[3] = {r - (int)(pal[k] >> 16), g - (int)(pal[k] >> 8 & 0xFF),
                        b - (int)(pal[k] & 0xFF)};
            for (int a = 0; a < 3; a++) {
                cur[(x + 2) * 3 + a] += q[a] * 7;
                nxt[x * 3 + a] += q[a] * 3;
                nxt[(x + 1) * 3 + a] += q[a] * 5;
                nxt[(x + 2) * 3 + a] += q[a];
            }
        }
    }
    int zl = lzw_encode_gif(codesize, idx, (int)npx, z, (int)zcap);
    if (zl < 0) {
        VERR(gif, "lzw encode failed");
        goto out;
    }

    f = fopen(fname, "wb");
    if (!f) {
        VERR(gif, "cannot write %s", fname);
        goto out;
    }
    uint8_t hdr[13] = {'G', 'I', 'F', '8', '9', 'a'};
    hdr[6] = (uint8_t)w;
    hdr[7] = (uint8_t)(w >> 8);
    hdr[8] = (uint8_t)h;
    hdr[9] = (uint8_t)(h >> 8);
    /* global colour table of 2^bits entries, 8 bit colour resolution */
    hdr[10] = (uint8_t)(0x80 | 0x70 | (bits - 1));
    int ok = fwrite(hdr, sizeof(hdr), 1, f) == 1;
    for (int i = 0; ok && i < (1 << bits); i++) {
        uint32_t c = i < n ? pal[i] : 0;
        uint8_t rgb[3] = {(uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
        ok = fwrite(rgb, 3, 1, f) == 1;
    }
    if (ok && transparent) {
        uint8_t gce[8] = {0x21, 0xF9, 4, 0x01, 0, 0, (uint8_t)tindex, 0};
        ok = fwrite(gce, sizeof(gce), 1, f) == 1;
    }
    uint8_t desc[11] = {0x2C, 0, 0, 0, 0, (uint8_t)w, (uint8_t)(w >> 8),
                        (uint8_t)h, (uint8_t)(h >> 8), 0, (uint8_t)codesize};
    ok = ok && fwrite(desc, sizeof(desc), 1, f) == 1;
    /* the LZW data in sub-blocks of at most 255 bytes, then a terminator */
    for (int o = 0; ok && o < zl; o += 255) {
        uint8_t len = (uint8_t)(zl - o < 255 ? zl - o : 255);
        ok = fwrite(&len, 1, 1, f) == 1 && fwrite(z + o, len, 1, f) == 1;
    }
    uint8_t tail[2] = {0, 0x3B};
    ok = ok && fwrite(tail, sizeof(tail), 1, f) == 1;
    if (!file_encode_finish(f, fname, ok)) {
        VERR(gif, "short write to %s", fname);
    }
out:
    free(idx);
    free(z);
    free(err);
    free(cache);
    free(bgra);
}

static struct file_ops gif_ops = {
    .name = "GIF",
    .probe = GIF_probe,
    .load = GIF_load,
    .free = GIF_free,
    .info = GIF_info,
    .encode = GIF_encode,
};

void GIF_init(void)
{
    file_ops_register(&gif_ops);
}
