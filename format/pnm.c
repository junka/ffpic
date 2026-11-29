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

static int 
read_string_till_delimeter(FILE *f, char *str) {
    uint8_t c = read_skip_delimeter(f);
    while(!feof(f) && c != ' ' && c != '\n' && c != '\t' && c != '\r') {
        *str++ = c;
        c = fgetc(f);
    }
    *str = '\0';
    return 0;
}
static void
read_pam_attribe(PNM *m , FILE *f)
{
    char str[32];
    read_string_till_delimeter(f, str);
    while (strcmp(str, "ENDHDR")) {
        if (!strcmp(str, "WIDTH")) {
            m->width = read_int_till_delimeter(f);
        } else if (!strcmp(str, "HEIGHT")) {
            m->height = read_int_till_delimeter(f);
        } else if (!strcmp(str, "DEPTH")) {
            m->depth = read_int_till_delimeter(f);
        } else if (!strcmp(str, "MAXVAL")) {
            m->color_size = read_int_till_delimeter(f);
        } else if (!strcmp(str, "TUPLTYPE")) {
            read_string_till_delimeter(f, str);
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
        read_string_till_delimeter(f, str);
    }
}

static void
read_pam_data(PNM *m, FILE *f)
{
    if(m->tupe_type == BLACKANDWHITE && m->depth == 1) {
        read_pbm_bin_data(m, f);
    } else if (m->tupe_type == RGB && m->depth == 3) {
        read_ppm_bin_data(m, f);
    } else if (m->tupe_type == RGB_ALPHA && m->depth == 4)
    {

    }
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


/* Write a binary PPM (P6, maxval 255).  PPM has no alpha channel, so a
 * translucent source loses it; the decoder above reads P6 back exactly. */
static void
PNM_encode(struct pic *p, const char *fname)
{
    uint8_t *bgra = cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                 p->format);
    if (!bgra) {
        VERR(pnm, "cannot encode pixel format 0x%x", (unsigned)p->format);
        return;
    }
    size_t row_len = (size_t)p->width * 3;
    uint8_t *row = malloc(row_len);
    FILE *f = row ? fopen(fname, "wb") : NULL;
    if (!f) {
        VERR(pnm, "cannot write %s", fname);
        free(row);
        free(bgra);
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", p->width, p->height);
    for (int y = 0; y < p->height; y++) {
        const uint8_t *s = bgra + (size_t)y * p->width * 4;
        for (int x = 0; x < p->width; x++, s += 4) {
            row[3 * x] = s[2];
            row[3 * x + 1] = s[1];
            row[3 * x + 2] = s[0];
        }
        if (fwrite(row, row_len, 1, f) != 1) {
            VERR(pnm, "short write to %s", fname);
            break;
        }
    }
    fclose(f);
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
