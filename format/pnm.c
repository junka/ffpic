#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <assert.h>

#include "colorspace.h"
#include "mfile.h"
#include "utils.h"
#include "file.h"
#include "pnm.h"
#include "vlog.h"

VLOG_REGISTER(pnm, DEBUG)

static int 
PNM_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    struct file_header sig;
    size_t len = fread(&sig, sizeof(struct file_header), 1, f);
    if (len < 1) {
        return -EBADF;
    }
    if(sig.magic != 'P') {
        return -EINVAL;
    }
    for (uint8_t i = 1; i <= 7; i++) {
        if (sig.version == i + '0') {
            return 0;
        }
    }
    return -EINVAL;
}

 
static uint8_t 
read_skip_delimeter(FILE *f)
{
    int c = fgetc(f);
    /* stop at EOF too: feof() stays set, so testing it here never ended */
    while (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
        c = fgetc(f);
    }
    return c == EOF ? 0 : (uint8_t)c;
}

/* every number a PNM header or ASCII raster holds is far below this; a
 * longer run of digits is a damaged file, not a value to overflow on */
#define PNM_MAX_INT (1 << 24)

static int 
read_int_till_delimeter(FILE *f) {
    int r = 0;
    uint8_t c = read_skip_delimeter(f);
    while(!feof(f) && c != ' ' && c != '\n' && c != '\t' && c != '\r') {
        if (c < '0' || c > '9') {
            return -1;
        }
        if (r <= PNM_MAX_INT) {
            r = r * 10 + (c - '0');
        }
        c = fgetc(f);
    }
    return r;
}

static uint8_t
read_ascii_one(FILE *f) {
    uint8_t c = read_skip_delimeter(f);
    return c - '0';
}

static void 
read_ppm_bin_data(PNM* m, FILE *f)
{
    int off = ftell(f);
    fseek(f, 0, SEEK_END);
    int last = ftell(f);
    fseek(f, off, SEEK_SET);

    int count = (last - off) / 3;
    if (count > m->width * m->height) {
        count = m->width * m->height;
    }

    //RGB color need do reorder for display
    for(int i = 0; i < count; i++) {
        FFREAD_IGNORE(m->data + 4*i + 2, 1, 1, f);
        FFREAD_IGNORE(m->data + 4*i + 1, 1, 1, f);
        FFREAD_IGNORE(m->data + 4*i, 1, 1, f);
    }
}

static void 
read_pgm_bin_data(PNM* m, FILE *f)
{
    int off = ftell(f);
    fseek(f, 0, SEEK_END);
    int last = ftell(f);
    fseek(f, off, SEEK_SET);
    if (last - off < m->width * m->height) {
        printf("corrupt file size \n");
        return;
    }
    int i =0 , j =0;
    int pitch = ((m->width * 32 + 31) >> 5) << 2;
    while(!feof(f)) {
        uint8_t c = fgetc(f);
        m->data[j * pitch + 4 * i + 2] = c;
        m->data[j * pitch + 4 * i + 1] = c;
        m->data[j * pitch + 4 * i] = c;
        i ++;
        if(i == m->width) {
            i = 0;
            j ++;
            if (j == m->height) {
                return;
            }
        }
    }
}

static void
read_pbm_bin_data(PNM* m, FILE *f)
{
    int off = ftell(f);
    fseek(f, 0, SEEK_END);
    int last = ftell(f);
    fseek(f, off, SEEK_SET);
    int pitch = ((m->width * 32 + 31) >> 5) << 2;
    int bytesperrow = (m->width + 7) / 8;
    if (last - off < bytesperrow * m->height) {
        printf("corrupt file size \n");
        return;
    }
    for (int row = 0; row < m->height; row++) {
        for (int byte = 0; byte < bytesperrow; byte++) {
            uint8_t c = fgetc(f);
            for (int bit = 7; bit >= 0; bit --) {
                int col = byte * 8 + 7 - bit;
                if (col >= m->width) {
                    // the tail bits of a row are padding
                    break;
                }
                // a set bit is black in a pbm
                uint8_t v = ((c >> bit) & 0x01) ? 0 : 0xFF;
                m->data[row * pitch + col * 4 + 2] = v;
                m->data[row * pitch + col * 4 + 1] = v;
                m->data[row * pitch + col * 4] = v;
            }
        }
    }
}

uint8_t 
read_skip_comments_line(FILE *f)
{
    int c = read_skip_delimeter(f);
    bool comment = false;
    if (c == '#') {
        comment = true;
    }
    while (comment && !feof(f)) {
        c = fgetc(f);
        if (c == '\n') {
            comment = false;
            c = read_skip_comments_line(f);
        }
    }
    return c;
}

static void
read_pbm_ascii_data(PNM *m, FILE *f)
{
    int i = 0, j = 0;
    int pitch = ((m->width * 32 + 31) >> 5) << 2;
    while(!feof(f)) {
        int c = read_ascii_one(f);
        if (c == 0) {
                m->data[j * pitch + i * 4 + 2] = 0xFF;
                m->data[j * pitch + i * 4 + 1] = 0xFF;
                m->data[j * pitch + i * 4] = 0xFF;
        }
        i ++;
        if(i == m->width) {
            i = 0;
            j ++;
            if (j == m->height)
                return;
        }
    }
}


static void
read_pgm_ascii_data(PNM *m, FILE *f)
{
    int i = 0, j = 0;
    int pitch = ((m->width * 32 + 31) >> 5) << 2;
    while(!feof(f)) {
        int grey = read_int_till_delimeter(f);
        m->data[j * pitch + i * 4 + 2] = grey;
        m->data[j * pitch + i * 4 + 1] = grey;
        m->data[j * pitch + i * 4] = grey;
        i ++;
        if(i == m->width) {
            i = 0;
            j ++;
            if (j == m->height) {
                return;
            }
        }
    }
}

static void
read_ppm_ascii_data(PNM *m, FILE *f)
{
    int i = 0, j = 0;
    int pitch = ((m->width * 32 + 31) >> 5) << 2;
    while (!feof(f)) {
        read_skip_comments_line(f);
        fseek(f, -1, SEEK_CUR);
        m->data[j * pitch + i * 4 + 2] = read_int_till_delimeter(f);
        m->data[j * pitch + i * 4 + 1] = read_int_till_delimeter(f);
        m->data[j * pitch + i * 4] = read_int_till_delimeter(f);
        i ++;
        if(i == m->width) {
            i = 0;
            j ++;
            if (j == m->height) {
                return;
            }
        }
    }
}

/* read one whitespace separated token into str (cap bytes with the
 * terminator); a longer token is cut short, the rest skipped.  Returns the
 * delimiter that ended it. */
static int 
read_string_till_delimeter(FILE *f, char *str, size_t cap) {
    size_t n = 0;
    uint8_t c = read_skip_delimeter(f);
    while(!feof(f) && c != ' ' && c != '\n' && c != '\t' && c != '\r') {
        if (n + 1 < cap) {
            str[n++] = (char)c;
        }
        c = fgetc(f);
    }
    str[n] = '\0';
    return c;
}
static void
read_pam_attribe(PNM *m , FILE *f)
{
    char str[32];
    int delim = read_string_till_delimeter(f, str, sizeof(str));
    /* a header without ENDHDR ends at the end of the file */
    while (strcmp(str, "ENDHDR") && !feof(f)) {
        if (str[0] == '#') {
            int c = delim;
            while (c != '\n' && (c = fgetc(f)) != EOF) {
            }
        } else if (!strcmp(str, "WIDTH")) {
            m->width = read_int_till_delimeter(f);
        } else if (!strcmp(str, "HEIGHT")) {
            m->height = read_int_till_delimeter(f);
        } else if (!strcmp(str, "DEPTH")) {
            m->depth = read_int_till_delimeter(f);
        } else if (!strcmp(str, "MAXVAL")) {
            m->color_size = read_int_till_delimeter(f);
        } else if (!strcmp(str, "TUPLTYPE")) {
            read_string_till_delimeter(f, str, sizeof(str));
            if (!strcmp(str, "BLACKANDWHITE")) {
                m->tupe_type = BLACKANDWHITE;
            } else if (!strcmp(str, "GRAYSCALE")) {
                m->tupe_type = GRAYSCALE;
            } else if (!strcmp(str, "RGB")) {
                m->tupe_type = RGB;
            } else if (!strcmp(str, "BLACKANDWHITE_ALPHA")) {
                m->tupe_type = BLACKANDWHITE_ALPHA;
            } else if (!strcmp(str, "GRAYSCALE_ALPHA")) {
                m->tupe_type = GRAYSCALE_ALPHA;
            } else if (!strcmp(str, "RGB_ALPHA")) {
                m->tupe_type = RGB_ALPHA;
            }
        }
        delim = read_string_till_delimeter(f, str, sizeof(str));
    }
}

/* the samples a PAM tuple type holds, and whether the last one is alpha */
static int
pam_tuple_depth(int type, int *alpha)
{
    *alpha = type == BLACKANDWHITE_ALPHA || type == GRAYSCALE_ALPHA ||
             type == RGB_ALPHA;
    switch (type) {
    case BLACKANDWHITE:
    case GRAYSCALE:
        return 1;
    case BLACKANDWHITE_ALPHA:
    case GRAYSCALE_ALPHA:
        return 2;
    case RGB:
        return 3;
    case RGB_ALPHA:
        return 4;
    default:
        return 0;
    }
}

/* A PAM raster: DEPTH samples per pixel, one byte each up to MAXVAL 255,
 * two big endian bytes above, scaled to 8 bits.  Unlike P4, a
 * BLACKANDWHITE tuple is a whole byte per pixel, 0 black and 1 white. */
static void
read_pam_data(PNM *m, FILE *f)
{
    int alpha;
    int depth = pam_tuple_depth(m->tupe_type, &alpha);
    unsigned maxval = (unsigned)m->color_size;
    if (depth == 0 || m->depth != depth || maxval < 1 || maxval > 65535) {
        VERR(pnm, "PAM tuple type %d, depth %d, maxval %u not supported",
             m->tupe_type, m->depth, maxval);
        return;
    }
    int bps = maxval > 255 ? 2 : 1;
    size_t row_len = (size_t)m->width * depth * bps;
    int pitch = m->width * 4;
    uint8_t *row = malloc(row_len);
    for (int y = 0; row && y < m->height; y++) {
        if (fread(row, row_len, 1, f) != 1) {
            break;
        }
        const uint8_t *s = row;
        uint8_t *d = m->data + (size_t)y * pitch;
        for (int x = 0; x < m->width; x++, d += 4) {
            uint8_t v[4];
            for (int c = 0; c < depth; c++, s += bps) {
                unsigned u = bps == 2 ? (unsigned)(s[0] << 8 | s[1]) : s[0];
                if (u > maxval) {
                    u = maxval;
                }
                v[c] = (uint8_t)((u * 255 + maxval / 2) / maxval);
            }
            int colour = alpha ? depth - 1 : depth;
            if (colour == 3) {
                d[0] = v[2];
                d[1] = v[1];
                d[2] = v[0];
            } else {
                d[0] = d[1] = d[2] = v[0];
            }
            d[3] = alpha ? v[depth - 1] : 0xFF;
        }
    }
    free(row);
}

static struct pic* 
PNM_load(const char *filename, int skip_flag UNUSED)
{
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        return NULL;
    }
    struct pic * p = pic_alloc(sizeof(PNM));
    PNM *m = p->pic;
    FFREAD_IGNORE(&m->pn, sizeof(struct file_header), 1, f);
    fgetc(f);
    uint8_t v = m->pn.version - '0';

    if (v == 7) {
        read_pam_attribe(m, f);
    } else {
        // ascii format may get comments
        if(v == 1 || v == 2 || v ==3 ) {
            read_skip_comments_line(f);
            fseek(f, -1, SEEK_CUR);
        }
        m->width = read_int_till_delimeter(f);
        if (v == 1 || v == 2 || v ==3 ) {
            read_skip_comments_line(f);
            fseek(f, -1, SEEK_CUR);
        }
        m->height = read_int_till_delimeter(f);
        if (v == 1 || v == 2 || v ==3 ) {
            read_skip_comments_line(f);
            fseek(f, -1, SEEK_CUR);
        }
        if (v == 2 || v == 5 || v == 3 || v == 6) {
            m->color_size = read_int_till_delimeter(f);
        }
    }
    /* 32 bit output pixels: keep the buffer, and every pitch * row product
     * the readers compute in int, comfortably in range */
    if (m->width <= 0 || m->height <= 0 || m->width > PNM_MAX_INT ||
        m->height > PNM_MAX_INT ||
        (int64_t)m->width * m->height > (1 << 28)) {
        VERR(pnm, "bad dimensions %dx%d", m->width, m->height);
        fclose(f);
        pic_free(p);
        return NULL;
    }
    p->width = m->width;
    p->height = m->height;
    p->depth = 32;
    p->pitch = ((p->width * p->depth + p->depth - 1) >> 5) << 2;
    // the readers below fill only the 3 color bytes of each pixel
    m->data = calloc(1, (size_t)p->pitch * p->height);
    if (!m->data) {
        fclose(f);
        pic_free(p);
        return NULL;
    }
    p->format = CS_PIXELFORMAT_RGB888;

    switch (v) {
        case 7:
            read_pam_data(m, f);
            {
                int alpha;
                pam_tuple_depth(m->tupe_type, &alpha);
                if (alpha) {
                    p->format = CS_PIXELFORMAT_ARGB8888;
                }
            }
            break;
        case 6:
            read_ppm_bin_data(m, f);
            break;
        case 5:
            read_pgm_bin_data(m, f);
            break;
        case 4:
            read_pbm_bin_data(m, f);
            break;
        case 3:
            read_ppm_ascii_data(m, f);
            break;
        case 2:
            read_pgm_ascii_data(m, f);
            break;
        case 1:
            read_pbm_ascii_data(m, f);
            break;
        default:
            break;
    }
    fclose(f);
    p->pixels = m->data;
    return p;
}


static void 
PNM_free(struct pic *p)
{
    PNM *m = (PNM *)p->pic;
    free(m->data);
    pic_free(p);
}


static void 
PNM_info(FILE *f, struct pic* p)
{
    PNM *m = (PNM *)p->pic;
    fprintf(f, "PNM file formart:\n");
    fprintf(f, "P%c:\n", m->pn.version);
    fprintf(f, "-------------------------\n");
    fprintf(f, "\twidth %d: height %d\n", m->width, m->height);
    fprintf(f, "\tcolor max value %d\n", m->color_size);
}


/* Write a binary PPM (P6, maxval 255) for an opaque picture, or a PAM
 * (P7, TUPLTYPE RGB_ALPHA) when some pixel is translucent, since PPM has
 * no alpha channel. */
static void
PNM_encode(struct pic *p, const char *fname)
{
    uint8_t *bgra = cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                 p->format);
    if (!bgra) {
        VERR(pnm, "cannot encode pixel format 0x%x", (unsigned)p->format);
        return;
    }
    int depth = 3;
    for (size_t i = 0; i < (size_t)p->width * p->height; i++) {
        if (bgra[4 * i + 3] != 0xFF) {
            depth = 4;
            break;
        }
    }
    size_t row_len = (size_t)p->width * depth;
    uint8_t *row = malloc(row_len);
    FILE *f = row ? fopen(fname, "wb") : NULL;
    if (!f) {
        VERR(pnm, "cannot write %s", fname);
        free(row);
        free(bgra);
        return;
    }
    if (depth == 3) {
        fprintf(f, "P6\n%d %d\n255\n", p->width, p->height);
    } else {
        fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\n"
                   "TUPLTYPE RGB_ALPHA\nENDHDR\n", p->width, p->height);
    }
    for (int y = 0; y < p->height; y++) {
        const uint8_t *s = bgra + (size_t)y * p->width * 4;
        uint8_t *d = row;
        for (int x = 0; x < p->width; x++, s += 4, d += depth) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            if (depth == 4) {
                d[3] = s[3];
            }
        }
        if (fwrite(row, row_len, 1, f) != 1) {
            break;
        }
    }
    int ok = !ferror(f);
    if (!file_encode_finish(f, fname, ok)) {
        VERR(pnm, "short write to %s", fname);
    }
    free(row);
    free(bgra);
}

static struct file_ops pnm_ops = {
    .name = "PNM",
    .alias = "PPM",
    .probe = PNM_probe,
    .load = PNM_load,
    .free = PNM_free,
    .info = PNM_info,
    .encode = PNM_encode,
};

void 
PNM_init(void)
{
    file_ops_register(&pnm_ops);
}
