#include <stdint.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <assert.h>
#include <sys/cdefs.h>

#include "basemedia.h"
#include "mfile.h"
#include "colorspace.h"
#include "crc.h"
#include "deflate.h"
#include "file.h"
#include "png.h"
#include "queue.h"
#include "utils.h"
#include "vlog.h"

VLOG_REGISTER(png, DEBUG)


static int
PNG_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    struct png_file_header sig;
    FFREAD(&sig, sizeof(struct png_file_header), 1, f);

    const uint8_t png_signature[] = {0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a};
    if (!memcmp(&sig, png_signature, sizeof(png_signature))){
        return 0;
    }

    return -EINVAL;
}
static uint32_t chunk_crc(uint32_t type, const uint8_t *data, uint32_t len){
    uint32_t crc=init_crc32((uint8_t*)&type,sizeof(type));
    if(len>0)crc=update_crc(crc,(uint8_t*)data,(int)len);
    return finish_crc32(crc);
}
static void write_u32_be(FILE *f, uint32_t v){
    uint8_t b[4]={(uint8_t)(v>>24),(uint8_t)(v>>16),(uint8_t)(v>>8),(uint8_t)v};
    fwrite(b,1,4,f);
}
/* write p as a whole PNG stream at f's position; 0 on success */
int PNG_encode_stream(struct pic *p, FILE *f){
    if(!p||!f)return -1;
    /* whatever layout the decoder produced, start from tight B,G,R,A and
     * write PNG's R,G,B(,A); alpha only when some pixel actually uses it */
    uint8_t *bgra=cs_to_bgra32(p->pixels,p->width,p->height,p->pitch,p->format);
    if(!bgra){VERR(png,"cannot encode pixel format 0x%x",(unsigned)p->format);return -1;}
    size_t npx=(size_t)p->width*p->height;
    int has_alpha=0;
    for(size_t i=0;i<npx&&!has_alpha;i++)has_alpha=bgra[i*4+3]!=0xFF;
    int channels=has_alpha?4:3;
    int color_type=has_alpha?TRUECOLOR_ALPHA:TRUECOLOR;
    /* deflate_encode_zlib works on int lengths: the filtered rows plus the
     * worst case growth of stored blocks must fit */
    int64_t raw64=((int64_t)p->width*channels+1)*p->height;
    if(p->width<=0||p->height<=0||raw64>INT_MAX-(raw64/65535+1)*6-64){
        VERR(png,"%dx%d is too large to encode",p->width,p->height);
        free(bgra);return -1;
    }
    int bpr=p->width*channels; int raw_len=(int)raw64;
    uint8_t *raw=malloc((size_t)raw_len); if(!raw){free(bgra);return -1;}
    for(int y=0;y<p->height;y++){
        uint8_t *dst=raw+(int64_t)(bpr+1)*y+1;
        const uint8_t *sp=bgra+(size_t)y*p->width*4;
        for(int x=0;x<p->width;x++,sp+=4,dst+=channels){
            dst[0]=sp[2]; dst[1]=sp[1]; dst[2]=sp[0];
            if(channels==4) dst[3]=sp[3];
        }
    }
    free(bgra);
    /* Apply PNG row filters with adaptive heuristic.
     * For each row, generate filters 0..4, pick the one with smallest
     * absolute-sum-of-bytes (over signed interpretation).
     * CRITICAL: up/left predictors must use ORIGINAL (unfiltered) values
     * because the decoder's precon is the RECONSTRUCTED previous row,
     * which equals the original (since we roundtrip). */
    {
        /* GCC ≥13 -O3 false-positive: it can't prove malloc(bpr) covers sr_p[i]
         * accesses when bpr depends on runtime p->width. Silence the spurious
         * stringop-overflow warning; bounds are correct by construction. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
        int stride=channels;
        uint8_t *bufs[4]={NULL,NULL,NULL,NULL};  /* bufs[0..3] = scratch for filters 1-4 */
        uint8_t *cur_orig=malloc((size_t)bpr);   /* original current row */
        uint8_t *prev_orig=malloc((size_t)bpr);  /* original previous row */
        uint8_t *sr_a=malloc((size_t)bpr);       /* simulated recon for Average */
        uint8_t *sr_p=malloc((size_t)bpr);       /* simulated recon for Paeth */
        int *sums=malloc(sizeof(int)*5);
        int ok=cur_orig&&prev_orig&&sr_a&&sr_p&&sums;
        for(int b=0;b<4&&ok;b++){bufs[b]=malloc((size_t)bpr);if(!bufs[b])ok=0;}
        if(ok){
            memset(prev_orig,0,(size_t)bpr);  /* no previous row for y=0 */
            for(int y=0;y<p->height;y++){
                uint8_t *cur=raw+(int64_t)(bpr+1)*y+1;
                memcpy(cur_orig,cur,(size_t)bpr);
                memset(sr_a,0,(size_t)bpr);
                memset(sr_p,0,(size_t)bpr);
                sums[0]=0;
                for(int i=0;i<bpr;i++){int8_t v=(int8_t)cur_orig[i];sums[0]+=v<0?-v:v;}
                for(int i=0;i<bpr;i++){
                    uint8_t a=(i>=stride)?cur_orig[i-stride]:0;
                    bufs[0][i]=(uint8_t)(cur_orig[i]-a);
                }
                sums[1]=0;
                for(int i=0;i<bpr;i++){int8_t v=(int8_t)bufs[0][i];sums[1]+=v<0?-v:v;}
                for(int i=0;i<bpr;i++){
                    bufs[1][i]=(uint8_t)(cur_orig[i]-prev_orig[i]);
                }
                sums[2]=0;
                for(int i=0;i<bpr;i++){int8_t v=(int8_t)bufs[1][i];sums[2]+=v<0?-v:v;}
                for(int i=0;i<bpr;i++){
                    uint8_t left=(i>=stride)?sr_a[i-stride]:0;
                    bufs[2][i]=(uint8_t)(cur_orig[i]-((left+prev_orig[i])/2));
                    sr_a[i]=bufs[2][i]+((left+prev_orig[i])/2);
                }
                sums[3]=0;
                for(int i=0;i<bpr;i++){int8_t v=(int8_t)bufs[2][i];sums[3]+=v<0?-v:v;}
                for(int i=0;i<bpr;i++){
                    uint8_t a=(i>=stride)?sr_p[i-stride]:0;
                    uint8_t b=prev_orig[i];
                    uint8_t c=(i>=stride)?prev_orig[i-stride]:0;
                    int p=(int)a+(int)b-(int)c;
                    int pa=(p-a)<0?(a-p):(p-a);
                    int pb=(p-b)<0?(b-p):(p-b);
                    int pc=(p-c)<0?(c-p):(p-c);
                    int pr;
                    if(pa<=pb&&pa<=pc)pr=(int)a;
                    else if(pb<=pc)pr=(int)b;
                    else pr=(int)c;
                    bufs[3][i]=(uint8_t)(cur_orig[i]-(uint8_t)pr);
                    sr_p[i]=bufs[3][i]+(uint8_t)pr;
                }
                sums[4]=0;
                for(int i=0;i<bpr;i++){int8_t v=(int8_t)bufs[3][i];sums[4]+=v<0?-v:v;}
                int best=0;
                for(int i=1;i<5;i++)if(sums[i]<sums[best])best=i;
                raw[(int64_t)(bpr+1)*y]=(uint8_t)best;
                if(best==0){
                    /* None: write original */
                    memcpy(cur,cur_orig,(size_t)bpr);
                } else {
                    /* Write best filter output */
                    memcpy(cur,bufs[best-1],(size_t)bpr);
                }
                /* Save for next iteration: cur_orig becomes prev_orig */
                memcpy(prev_orig,cur_orig,(size_t)bpr);
            }
        }
        for(int b=0;b<4;b++)free(bufs[b]);
        free(cur_orig); free(prev_orig); free(sr_a); free(sr_p); free(sums);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }
    /* every block is fixed Huffman only when that is smaller than storing
     * it, so the stream never exceeds the input plus 6 bytes per 65535 byte
     * block, the 2 byte zlib header and the 4 byte Adler-32 */
    int cap=raw_len+(raw_len/65535+1)*6+64;
    uint8_t *zb=malloc((size_t)cap); if(!zb){free(raw);return -1;}
    int zl=deflate_encode_zlib(raw,raw_len,zb,cap); free(raw);
    if(zl<=0){VERR(png,"deflate encode failed");free(zb);return -1;}
    const uint8_t sig[8]={0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a};
    fwrite(sig,1,8,f);
    uint32_t t=CHUNK_TYPE_IHDR;
    uint8_t ib[13];
    ib[0]=(uint8_t)(p->width>>24);ib[1]=(uint8_t)(p->width>>16);
    ib[2]=(uint8_t)(p->width>>8);ib[3]=(uint8_t)p->width;
    ib[4]=(uint8_t)(p->height>>24);ib[5]=(uint8_t)(p->height>>16);
    ib[6]=(uint8_t)(p->height>>8);ib[7]=(uint8_t)p->height;
    ib[8]=8;ib[9]=(uint8_t)color_type;ib[10]=0;ib[11]=0;ib[12]=0;
    write_u32_be(f,13);fwrite(&t,4,1,f);fwrite(ib,1,13,f);
    write_u32_be(f,chunk_crc(t,ib,13));
    /* Multiple IDAT chunks: split zlib stream into <= 8192 byte pieces */
    t=CHUNK_TYPE_IDAT;
    const int IDAT_MAX=8192;
    int written=0;
    while(written<zl){
        int piece=zl-written;
        if(piece>IDAT_MAX)piece=IDAT_MAX;
        write_u32_be(f,(uint32_t)piece);fwrite(&t,4,1,f);
        fwrite(zb+written,1,(size_t)piece,f);
        write_u32_be(f,chunk_crc(t,zb+written,(uint32_t)piece));
        written+=piece;
    }
    free(zb);
    t=CHUNK_TYPE_IEND;
    write_u32_be(f,0);fwrite(&t,4,1,f);
    write_u32_be(f,chunk_crc(t,NULL,0));
    return ferror(f)?-1:0;
}

void PNG_encode(struct pic *p, const char *filename){
    if(!p||!filename)return;
    FILE *f=fopen(filename,"wb");
    if(!f){VERR(png,"cannot open %s",filename);return;}
    int ok=PNG_encode_stream(p,f)==0;
    if(!file_encode_finish(f,filename,ok))VERR(png,"cannot encode %s",filename);
}


int 
read_char_till_null(FILE *f, uint8_t *buff, int len)
{
    int n = 0;

    if (buff == NULL || len <= 0) {
        return -1;
    }

    for (;;) {
        int c = fgetc(f);
        if (c == EOF) {
            return -1;
        }
        if (c == '\0') {
            break;
        }
        if (n >= len - 1) {
            /* the field is longer than the caller can store: drain it up to
             * the separator and report an error instead of overflowing
             */
            while ((c = fgetc(f)) != EOF && c != '\0') {
            }
            return -1;
        }
        buff[n ++] = (uint8_t)c;
    }
    buff[n] = '\0';
    return n + 1;
}

static int 
calc_png_bits_per_pixel(PNG *p)
{
    int channels;

    switch (p->ihdr.color_type) {
    case GREYSCALE:
    case INDEXEDCOLOR:
        channels = 1;
        break;
    case TRUECOLOR:
        channels = 3;
        break;
    case GREYSCALE_ALPHA:
        channels = 2;
        break;
    case TRUECOLOR_ALPHA:
        channels = 4;
        break;
    default:
        return 0;
    }
    return p->ihdr.bit_depth * channels;
}

/* Adam7 (8.2): pass starting column/row and steps */
static const uint8_t adam7_x0[7] = {0, 4, 0, 2, 0, 1, 0};
static const uint8_t adam7_y0[7] = {0, 0, 4, 0, 2, 0, 1};
static const uint8_t adam7_dx[7] = {8, 8, 4, 4, 2, 2, 1};
static const uint8_t adam7_dy[7] = {8, 8, 8, 4, 4, 2, 2};

/* the size of one pass (or of the whole image when not interlaced) */
static void
png_pass_size(const PNG *p, int pass, uint32_t *w, uint32_t *h)
{
    if (!p->ihdr.interlace) {
        *w = p->ihdr.width;
        *h = p->ihdr.height;
        return;
    }
    *w = p->ihdr.width > adam7_x0[pass] ?
         (p->ihdr.width - adam7_x0[pass] + adam7_dx[pass] - 1) / adam7_dx[pass] : 0;
    *h = p->ihdr.height > adam7_y0[pass] ?
         (p->ihdr.height - adam7_y0[pass] + adam7_dy[pass] - 1) / adam7_dy[pass] : 0;
}

static int 
calc_image_raw_size(PNG *p)
{
    int depth = calc_png_bits_per_pixel(p);
    uint64_t size = 0;

    if (depth <= 0) {
        return -1;
    }
    for (int pass = 0; pass < (p->ihdr.interlace ? 7 : 1); pass++) {
        uint32_t w, h;
        png_pass_size(p, pass, &w, &h);
        if (w && h) {
            /* each row: a filter type byte, then the packed samples */
            size += (((uint64_t)w * depth + 7) / 8 + 1) * h;
        }
    }
    if (size > INT_MAX) {
        return -1;
    }
    return (int)size;
}

/*Paeth predicter, used by PNG filter type 4*/
static int 
paeth_predictor(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;

    if (pa <= pb && pa <= pc)
        return a;
    else if (pb <= pc)
        return b;
    else
        return c;
}

static void 
unfilter_scanline(uint8_t *recon, const uint8_t *scanline, 
        const uint8_t *precon, unsigned long bytewidth, 
        uint8_t filterType, unsigned long length)
{
    /*
       For PNG filter method 0
       unfilter a PNG image scanline by scanline. 
       when the pixels are smaller than 1 byte, the filter works byte per byte (bytewidth = 1)
       precon is the previous unfiltered scanline, recon the result, scanline the current one
       the incoming scanlines do NOT include the filtertype byte, that one is given in the parameter filterType instead
       recon and scanline MAY be the same memory address! precon must be disjoint.
     */

    unsigned long i;
    switch (filterType) {
    case FILTER_NONE:
        for (i = 0; i < length; i++)
            recon[i] = scanline[i];
        break;
    case FILTER_SUB:
        for (i = 0; i < bytewidth; i++)
            recon[i] = scanline[i];
        for (i = bytewidth; i < length; i++)
            recon[i] = scanline[i] + recon[i - bytewidth];
        break;
    case FILTER_UP:
        if (precon)
            for (i = 0; i < length; i++)
                recon[i] = scanline[i] + precon[i];
        else
            for (i = 0; i < length; i++)
                recon[i] = scanline[i];
        break;
    case FILTER_AVERAGE:
        if (precon) {
            for (i = 0; i < bytewidth; i++)
                recon[i] = scanline[i] + precon[i] / 2;
            for (i = bytewidth; i < length; i++)
                recon[i] = scanline[i] + ((recon[i - bytewidth] + precon[i]) / 2);
        } else {
            for (i = 0; i < bytewidth; i++)
                recon[i] = scanline[i];
            for (i = bytewidth; i < length; i++)
                recon[i] = scanline[i] + recon[i - bytewidth] / 2;
        }
        break;
    case FILTER_PAETH:
        if (precon) {
            for (i = 0; i < bytewidth; i++)
                recon[i] = (uint8_t)(scanline[i] + paeth_predictor(0, precon[i], 0));
            for (i = bytewidth; i < length; i++)
                recon[i] = (uint8_t)(scanline[i] + paeth_predictor(recon[i - bytewidth], precon[i], precon[i - bytewidth]));
        } else {
            for (i = 0; i < bytewidth; i++)
                recon[i] = scanline[i];
            for (i = bytewidth; i < length; i++)
                recon[i] = (uint8_t)(scanline[i] + paeth_predictor(recon[i - bytewidth], 0, 0));
        }
        break;
    default:
        break;
    }
}

/* Sample k (counting all channels across the row) of an unfiltered row */
static uint16_t
png_sample(const uint8_t *row, int bit_depth, size_t k)
{
    if (bit_depth == 16) {
        return (uint16_t)(row[2 * k] << 8 | row[2 * k + 1]);
    }
    if (bit_depth == 8) {
        return row[k];
    }
    size_t bit = k * bit_depth;     /* packed most significant bits first */
    return (row[bit >> 3] >> (8 - bit_depth - (bit & 7))) & ((1 << bit_depth) - 1);
}

static uint8_t
png_to_8(uint16_t v, int bit_depth)
{
    if (bit_depth == 16) {
        return (uint8_t)(v >> 8);
    }
    return (uint8_t)(v * 255 / ((1 << bit_depth) - 1));
}

/* Pixel x of an unfiltered row as B, G, R, A, whatever the colour type */
static void
png_pixel_bgra(const PNG *p, const uint8_t *row, uint32_t x, uint8_t out[4])
{
    int d = p->ihdr.bit_depth;
    uint16_t s0, s1, s2;

    out[3] = 0xFF;
    switch (p->ihdr.color_type) {
    case GREYSCALE:
        s0 = png_sample(row, d, x);
        out[0] = out[1] = out[2] = png_to_8(s0, d);
        if (p->has_trns_key && s0 == p->trns_key[0]) {
            out[3] = 0;
        }
        break;
    case GREYSCALE_ALPHA:
        out[0] = out[1] = out[2] = png_to_8(png_sample(row, d, 2 * (size_t)x), d);
        out[3] = png_to_8(png_sample(row, d, 2 * (size_t)x + 1), d);
        break;
    case TRUECOLOR:
        s0 = png_sample(row, d, 3 * (size_t)x);
        s1 = png_sample(row, d, 3 * (size_t)x + 1);
        s2 = png_sample(row, d, 3 * (size_t)x + 2);
        out[2] = png_to_8(s0, d);
        out[1] = png_to_8(s1, d);
        out[0] = png_to_8(s2, d);
        if (p->has_trns_key && s0 == p->trns_key[0] && s1 == p->trns_key[1] &&
            s2 == p->trns_key[2]) {
            out[3] = 0;
        }
        break;
    case TRUECOLOR_ALPHA:
        for (int c = 0; c < 3; c++) {
            out[2 - c] = png_to_8(png_sample(row, d, 4 * (size_t)x + c), d);
        }
        out[3] = png_to_8(png_sample(row, d, 4 * (size_t)x + 3), d);
        break;
    case INDEXEDCOLOR:
        s0 = png_sample(row, d, x);
        /* an index past the palette is an error libpng reports; draw it
         * black rather than read past the table */
        if (s0 < p->npalette) {
            out[2] = p->palette[s0].red;
            out[1] = p->palette[s0].green;
            out[0] = p->palette[s0].blue;
        } else {
            out[0] = out[1] = out[2] = 0;
        }
        if (s0 < p->ntrns) {
            out[3] = p->trns_alpha[s0];
        }
        break;
    default:
        break;
    }
}

/* Unfilter every pass (one when not interlaced) of the inflated data and
 * write each pixel, as B,G,R,A, to where Adam7 puts it in p->data, whose
 * rows are width * 4 bytes. */
static int
PNG_decode_pixels(PNG *p, const uint8_t *buf, int buflen)
{
    int depth = calc_png_bits_per_pixel(p);
    int bytewidth = (depth + 7) / 8;
    size_t pitch = (size_t)p->ihdr.width * 4;
    size_t pos = 0;

    if (depth <= 0) {
        return -1;
    }
    if (p->ihdr.color_type == INDEXEDCOLOR && !p->palette) {
        VERR(png, "indexed image without PLTE");
        return -1;
    }
    for (int pass = 0; pass < (p->ihdr.interlace ? 7 : 1); pass++) {
        uint32_t w, h;
        png_pass_size(p, pass, &w, &h);
        if (!w || !h) {
            continue;
        }
        size_t raw_pitch = ((size_t)w * depth + 7) / 8;
        uint8_t *prev = calloc(1, raw_pitch);
        uint8_t *cur = malloc(raw_pitch);
        if (!prev || !cur) {
            free(prev);
            free(cur);
            return -1;
        }
        int x0 = p->ihdr.interlace ? adam7_x0[pass] : 0;
        int y0 = p->ihdr.interlace ? adam7_y0[pass] : 0;
        int dx = p->ihdr.interlace ? adam7_dx[pass] : 1;
        int dy = p->ihdr.interlace ? adam7_dy[pass] : 1;
        for (uint32_t y = 0; y < h; y++) {
            if (pos + raw_pitch + 1 > (size_t)buflen || buf[pos] > FILTER_PAETH) {
                free(prev);
                free(cur);
                return -1;
            }
            /* the row above within the same pass predicts this one */
            unfilter_scanline(cur, &buf[pos + 1], prev, bytewidth, buf[pos],
                              (unsigned long)raw_pitch);
            pos += raw_pitch + 1;
            uint8_t *dst = p->data + (size_t)(y0 + y * dy) * pitch;
            for (uint32_t x = 0; x < w; x++) {
                png_pixel_bgra(p, cur, x, dst + (size_t)(x0 + x * dx) * 4);
            }
            uint8_t *tmp = prev;
            prev = cur;
            cur = tmp;
        }
        free(prev);
        free(cur);
    }
    return 0;
}

static uint32_t
read_ihdr(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    int valid_depth = 0;
    uint8_t bit_depth, color_type, compression, filter, interlace;

    if (length != sizeof(struct png_ihdr) ||
        b->ihdr.width != 0 || b->ihdr.height != 0) {
        VERR(png, "invalid IHDR chunk");
        b->malformed = 1;
        return crc32;
    }

    if (READ_FAIL(&b->ihdr, sizeof(struct png_ihdr), 1, f)) {
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, (uint8_t *)&b->ihdr, sizeof(struct png_ihdr));
    b->ihdr.width = SWAP(b->ihdr.width);
    b->ihdr.height = SWAP(b->ihdr.height);

    bit_depth = b->ihdr.bit_depth;
    color_type = b->ihdr.color_type;
    compression = b->ihdr.compression;
    filter = b->ihdr.filter;
    interlace = b->ihdr.interlace;

    switch (color_type) {
    case GREYSCALE:
        valid_depth = bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
                      bit_depth == 8 || bit_depth == 16;
        break;
    case TRUECOLOR:
    case GREYSCALE_ALPHA:
    case TRUECOLOR_ALPHA:
        valid_depth = bit_depth == 8 || bit_depth == 16;
        break;
    case INDEXEDCOLOR:
        valid_depth = bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
                      bit_depth == 8;
        break;
    default:
        break;
    }

    if (b->ihdr.width == 0 || b->ihdr.height == 0 ||
        b->ihdr.width > INT_MAX || b->ihdr.height > INT_MAX ||
        !valid_depth || compression != 0 || filter != 0 || interlace > 1) {
        VERR(png, "unsupported IHDR %ux%u depth %d color %d",
             b->ihdr.width, b->ihdr.height, bit_depth, color_type);
        b->malformed = 1;
    }
    return crc32;
}

static uint32_t
read_plte(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    /* 3 bytes per entry, at most 256 entries */
    if (length == 0 || length % sizeof(struct color) != 0 || length > 3 * 256) {
        VERR(png, "invalid PLTE length %u", length);
        b->malformed = 1;
        return crc32;
    }
    free(b->palette);
    b->palette = malloc(length);
    if (b->palette == NULL ||
        fread(b->palette, 1, length, f) != length) {
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, (uint8_t *)b->palette, (int)length);
    b->npalette = (int)(length / sizeof(struct color));
    return crc32;
}

/* tRNS (11.3.2.1): an alpha per palette entry, or the one grey or RGB
 * sample value that is fully transparent.  It is ancillary, so a tRNS that
 * does not fit the colour type is dropped rather than failing the image. */
static uint32_t
read_trns(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    uint8_t buf[256];
    if (length > sizeof(buf) || fread(buf, 1, length, f) != length) {
        b->malformed = length > sizeof(buf) ? 0 : 1;
        if (length > sizeof(buf)) {
            /* skip what we will not use, keeping the CRC honest */
            for (uint32_t i = 0; i < length; i++) {
                uint8_t c = (uint8_t)fgetc(f);
                crc32 = update_crc(crc32, &c, 1);
            }
        }
        return crc32;
    }
    crc32 = update_crc(crc32, buf, (int)length);
    switch (b->ihdr.color_type) {
    case INDEXEDCOLOR:
        memcpy(b->trns_alpha, buf, length);
        b->ntrns = (int)length;
        break;
    case GREYSCALE:
        if (length == 2) {
            b->trns_key[0] = (uint16_t)(buf[0] << 8 | buf[1]);
            b->has_trns_key = 1;
        }
        break;
    case TRUECOLOR:
        if (length == 6) {
            for (int c = 0; c < 3; c++) {
                b->trns_key[c] = (uint16_t)(buf[2 * c] << 8 | buf[2 * c + 1]);
            }
            b->has_trns_key = 1;
        }
        break;
    default:
        break;
    }
    return crc32;
}

static uint32_t
read_gama(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    if (length != sizeof(uint32_t)) {
        VERR(png, "invalid gAMA length %u", length);
        b->malformed = 1;
        return crc32;
    }
    FFREAD(&b->gamma, sizeof(uint32_t), 1, f);
    crc32 = update_crc(crc32, (uint8_t *)&b->gamma, (int)length);
    b->gamma = SWAP(b->gamma);
    return crc32;
}

static struct textual_data *
png_add_text(PNG *b)
{
    struct textual_data *t;

    t = realloc(b->textual, (b->n_text + 1) * sizeof(*t));
    if (t == NULL) {
        return NULL;
    }
    b->textual = t;
    t = &b->textual[b->n_text];
    memset(t, 0, sizeof(*t));
    b->n_text++;
    return t;
}

static struct compressed_textual_data *
png_add_ctext(PNG *b)
{
    struct compressed_textual_data *t;

    t = realloc(b->ctextual, (b->n_ctext + 1) * sizeof(*t));
    if (t == NULL) {
        return NULL;
    }
    b->ctextual = t;
    t = &b->ctextual[b->n_ctext];
    memset(t, 0, sizeof(*t));
    b->n_ctext++;
    return t;
}

static struct international_textual_data *
png_add_itext(PNG *b)
{
    struct international_textual_data *t;

    t = realloc(b->itextual, (b->n_itext + 1) * sizeof(*t));
    if (t == NULL) {
        return NULL;
    }
    b->itextual = t;
    t = &b->itextual[b->n_itext];
    memset(t, 0, sizeof(*t));
    b->n_itext++;
    return t;
}

static uint32_t
read_iccp(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    uint8_t keybuff[80];
    uint8_t method;
    uint8_t *profile = NULL;
    uint32_t profile_len;
    int i;

    i = read_char_till_null(f, keybuff, 80);
    if (i <= 0 || (uint32_t)i > length) {
        VERR(png, "invalid iCCP profile name");
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, keybuff, i);

    if ((uint32_t)i == length) {
        VERR(png, "iCCP chunk has no compression method");
        b->malformed = 1;
        return crc32;
    }
    method = (uint8_t)fgetc(f);
    if (method != 0) {
        VERR(png, "unsupported iCCP compression method %d", method);
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, &method, 1);

    profile_len = length - (uint32_t)i - 1;
    if (profile_len == 0) {
        VERR(png, "empty iCCP profile");
        b->malformed = 1;
        return crc32;
    }
    profile = malloc(profile_len);
    if (profile == NULL ||
        fread(profile, 1, profile_len, f) != profile_len) {
        free(profile);
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, profile, (int)profile_len);

    free(b->icc.name);
    b->icc.name = NULL;
    free(b->icc.compression_profile);
    b->icc.compression_profile = NULL;
    b->icc.name = malloc((size_t)i);
    if (b->icc.name == NULL) {
        free(profile);
        b->malformed = 1;
        return crc32;
    }
    memcpy(b->icc.name, keybuff, (size_t)i);
    b->icc.compression_method = method;
    b->icc.compression_profile = profile;
    return crc32;
}

static uint32_t
read_chrm(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    if (length != sizeof(struct chromaticities_white_point)) {
        VERR(png, "invalid cHRM length %u", length);
        b->malformed = 1;
        return crc32;
    }
    FFREAD(&b->cwp, sizeof(struct chromaticities_white_point), 1, f);
    crc32 = update_crc(crc32, (uint8_t *)&b->cwp, (int)length);
    b->cwp.white_x = SWAP(b->cwp.white_x);
    b->cwp.white_y = SWAP(b->cwp.white_y);
    b->cwp.red_x = SWAP(b->cwp.red_x);
    b->cwp.red_y = SWAP(b->cwp.red_y);
    b->cwp.green_x = SWAP(b->cwp.green_x);
    b->cwp.green_y = SWAP(b->cwp.green_y);
    b->cwp.blue_x = SWAP(b->cwp.blue_x);
    b->cwp.blue_y = SWAP(b->cwp.blue_y);
    return crc32;
}

static uint32_t
read_text(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    uint8_t keybuff[80];
    struct textual_data *t;
    uint32_t text_len;
    int i;

    i = read_char_till_null(f, keybuff, sizeof(keybuff));
    if (i <= 1 || (uint32_t)i > length) {
        VERR(png, "invalid tEXt keyword");
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, keybuff, i);

    t = png_add_text(b);
    if (t == NULL) {
        b->malformed = 1;
        return crc32;
    }
    t->keyword = malloc((size_t)i);
    if (t->keyword == NULL) {
        b->malformed = 1;
        return crc32;
    }
    memcpy(t->keyword, keybuff, (size_t)i);

    text_len = length - (uint32_t)i;
    t->text = malloc((size_t)text_len + 1);
    if (t->text == NULL ||
        fread(t->text, 1, text_len, f) != text_len) {
        b->malformed = 1;
        return crc32;
    }
    t->text[text_len] = '\0';
    crc32 = update_crc(crc32, (uint8_t *)t->text, (int)text_len);
    return crc32;
}

static uint32_t
read_itxt(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    uint8_t keybuff[80], langbuff[80], transbuff[80];
    struct international_textual_data *t;
    uint8_t compression_flag, compression_method;
    uint32_t text_len, used;
    int i, j, k;

    i = read_char_till_null(f, keybuff, sizeof(keybuff));
    if (i <= 1 || (uint32_t)i + 2 > length) {
        VERR(png, "invalid iTXt keyword");
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, keybuff, i);

    compression_flag = (uint8_t)fgetc(f);
    compression_method = (uint8_t)fgetc(f);
    crc32 = update_crc(crc32, &compression_flag, 1);
    crc32 = update_crc(crc32, &compression_method, 1);
    if (compression_flag > 1 ||
        (compression_flag == 1 && compression_method != 0)) {
        VERR(png, "unsupported iTXt compression %d:%d", compression_flag,
             compression_method);
        b->malformed = 1;
        return crc32;
    }

    j = read_char_till_null(f, langbuff, sizeof(langbuff));
    if (j < 1 || (uint32_t)i + 2 + (uint32_t)j > length) {
        VERR(png, "invalid iTXt language tag");
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, langbuff, j);

    k = read_char_till_null(f, transbuff, sizeof(transbuff));
    used = (uint32_t)i + 2 + (uint32_t)j + (uint32_t)k;
    if (k < 1 || used > length) {
        VERR(png, "invalid iTXt translated keyword");
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, transbuff, k);

    t = png_add_itext(b);
    if (t == NULL) {
        b->malformed = 1;
        return crc32;
    }
    t->keyword = malloc((size_t)i);
    t->language_tag = malloc((size_t)j);
    t->translated_keyword = malloc((size_t)k);
    text_len = length - used;
    t->text = malloc((size_t)text_len + 1);
    if (t->keyword == NULL || t->language_tag == NULL ||
        t->translated_keyword == NULL || t->text == NULL) {
        b->malformed = 1;
        return crc32;
    }
    memcpy(t->keyword, keybuff, (size_t)i);
    memcpy(t->language_tag, langbuff, (size_t)j);
    memcpy(t->translated_keyword, transbuff, (size_t)k);
    t->compression_flag = compression_flag;
    t->compression_method = compression_method;

    if (fread(t->text, 1, text_len, f) != text_len) {
        b->malformed = 1;
        return crc32;
    }
    t->text[text_len] = '\0';
    crc32 = update_crc(crc32, (uint8_t *)t->text, (int)text_len);
    return crc32;
}

static uint32_t
read_ztxt(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    uint8_t keybuff[80];
    struct compressed_textual_data *t;
    uint8_t method;
    uint32_t comp_len;
    int i;

    i = read_char_till_null(f, keybuff, sizeof(keybuff));
    if (i <= 1 || (uint32_t)i + 1 > length) {
        VERR(png, "invalid zTXt keyword");
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, keybuff, i);

    method = (uint8_t)fgetc(f);
    if (method != 0) {
        VERR(png, "unsupported zTXt compression method %d", method);
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, &method, 1);

    t = png_add_ctext(b);
    if (t == NULL) {
        b->malformed = 1;
        return crc32;
    }
    t->keyword = malloc((size_t)i);
    if (t->keyword == NULL) {
        b->malformed = 1;
        return crc32;
    }
    memcpy(t->keyword, keybuff, (size_t)i);
    t->compression_method = method;

    comp_len = length - (uint32_t)i - 1;
    t->compressed_text = malloc((size_t)comp_len + 1);
    if (t->compressed_text == NULL ||
        fread(t->compressed_text, 1, comp_len, f) != comp_len) {
        b->malformed = 1;
        return crc32;
    }
    t->compressed_text[comp_len] = '\0';
    crc32 = update_crc(crc32, (uint8_t *)t->compressed_text, (int)comp_len);
    return crc32;
}

static uint32_t
read_hist(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    if (length == 0 || length % 2 != 0 || length > 2 * 256) {
        VERR(png, "invalid hIST length %u", length);
        b->malformed = 1;
        return crc32;
    }
    free(b->freqs);
    b->freqs = malloc(length);
    if (b->freqs == NULL ||
        fread(b->freqs, 1, length, f) != length) {
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, (uint8_t *)b->freqs, (int)length);
    return crc32;
}

static uint32_t
read_bkgd(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    VDBG(png, "color %d, length %d", b->ihdr.color_type, length);
    if (b->ihdr.color_type == GREYSCALE ||
        b->ihdr.color_type == GREYSCALE_ALPHA) {
        if (length != 2) {
            goto malformed;
        }
        FFREAD(&b->bcolor.greyscale, 2, 1, f);
        crc32 = update_crc(crc32, (uint8_t *)&b->bcolor.greyscale, 2);
        b->bcolor.greyscale = SWAP(b->bcolor.greyscale);
    } else if (b->ihdr.color_type == TRUECOLOR ||
               b->ihdr.color_type == TRUECOLOR_ALPHA) {
        if (length != 6) {
            goto malformed;
        }
        FFREAD(&b->bcolor.red, 2, 1, f);
        FFREAD(&b->bcolor.green, 2, 1, f);
        FFREAD(&b->bcolor.blue, 2, 1, f);
        crc32 = update_crc(crc32, (uint8_t *)&b->bcolor.red, 2);
        crc32 = update_crc(crc32, (uint8_t *)&b->bcolor.green, 2);
        crc32 = update_crc(crc32, (uint8_t *)&b->bcolor.blue, 2);
        b->bcolor.red = SWAP(b->bcolor.red);
        b->bcolor.green = SWAP(b->bcolor.green);
        b->bcolor.blue = SWAP(b->bcolor.blue);
    } else if (b->ihdr.color_type == INDEXEDCOLOR) {
        if (length != 1) {
            goto malformed;
        }
        FFREAD(&b->bcolor.palette, 1, 1, f);
        crc32 = update_crc(crc32, (uint8_t *)&b->bcolor.palette, 1);
    }
    return crc32;

malformed:
    VERR(png, "invalid bKGD length %u", length);
    b->malformed = 1;
    return crc32;
}

static uint32_t
read_time(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    if (length != sizeof(struct last_modification)) {
        VERR(png, "invalid tIME length %u", length);
        b->malformed = 1;
        return crc32;
    }
    FFREAD(&b->last_mod, sizeof(struct last_modification), 1, f);
    crc32 = update_crc(crc32, (uint8_t *)&(b->last_mod), (int)length);
    return crc32;
}

static uint32_t
read_idat(PNG *b, FILE *f, uint32_t crc32, uint32_t length)
{
    uint8_t *buff;

    if (length == 0) {
        return crc32;
    }
    if (length > INT_MAX || b->compressed_size > INT_MAX - (int)length) {
        VERR(png, "IDAT stream too large");
        b->malformed = 1;
        return crc32;
    }
    buff = realloc(b->compressed, (size_t)b->compressed_size + length);
    if (buff == NULL) {
        b->malformed = 1;
        return crc32;
    }
    b->compressed = buff;
    if (fread(b->compressed + b->compressed_size, 1, length, f) != length) {
        b->malformed = 1;
        return crc32;
    }
    crc32 = update_crc(crc32, b->compressed + b->compressed_size, (int)length);
    b->compressed_size += (int)length;
    return crc32;
}

static int
read_iend(FILE *f)
{
    uint32_t crc32, crc;
    uint32_t chunk_type = (uint32_t)CHARS2UINT("IEND");
    crc32 = init_crc32((uint8_t *)&chunk_type, sizeof(uint32_t));
    FFREAD(&crc, sizeof(uint32_t), 1, f);
    crc32 = finish_crc32(crc32);
    /* IEND is critical: a bad CRC there fails the load like any other */
    if (crc32 != SWAP(crc)) {
        VERR(png, "CRC mismatch in IEND");
        return -EINVAL;
    }
    return 0;
}

static void PNG_free(struct pic *p);

/* Decode a PNG from an open stream positioned at its signature; the stream
 * is closed whatever happens.  ICO uses it for PNG compressed entries. */
struct pic *
PNG_load_stream(FILE *f, int skip_flag)
{
    struct pic *p = pic_alloc(sizeof(struct PNG));
    PNG * b = p->pic;
    uint32_t chunk_type = 0;
    uint32_t length = 0;
    uint8_t *data = NULL;
    uint8_t *udata = NULL;
    uint32_t crc32, crc;
    uint64_t out_pitch, out_size;
    int depth, decomp_len;

    if (f == NULL) {
        goto fail;
    }

    if (READ_FAIL(&b->sig, sizeof(struct png_file_header), 1, f)) {
        VERR(png, "fail to read png file header");
        goto fail;
    }

    length = read_u32(f);
    if (READ_FAIL(&chunk_type, sizeof(uint32_t), 1, f)) {
        goto fail;
    }

    while (chunk_type != (uint32_t)CHARS2UINT("IEND")) {
        if (length > INT_MAX) {
            VERR(png, "chunk length %u is too large", length);
            b->malformed = 1;
            goto fail;
        }
        crc32 = init_crc32((uint8_t*)&chunk_type, sizeof(uint32_t));
        VDBG(png, "get chunk type %s", type2name(chunk_type));
        switch (chunk_type) {
            case CHUNK_TYPE_IHDR:
                crc32 = read_ihdr(b, f, crc32, length);
                break;
            case CHUNK_TYPE_PLTE:
                crc32 = read_plte(b, f, crc32, length);
                break;
            case CHUNK_TYPE_IDAT:
                crc32 = read_idat(b, f, crc32, length);
                break;
            case CHUNK_TYPE_GAMA:
                crc32 = read_gama(b, f, crc32, length);
                break;
            case CHUNK_TYPE_ICCP:
                crc32 = read_iccp(b, f, crc32, length);
                break;
            case CHUNK_TYPE_CHRM:
                crc32 = read_chrm(b, f, crc32, length);
                break;
            case CHUNK_TYPE_TEXT:
                crc32 = read_text(b, f, crc32, length);
                break;
            case CHUNK_TYPE_ITXT:
                crc32 = read_itxt(b, f, crc32, length);
                break;
            case CHUNK_TYPE_ZTXT:
                crc32 = read_ztxt(b, f, crc32, length);
                break;
            case CHUNK_TYPE_HIST:
                crc32 = read_hist(b, f, crc32, length);
                break;
            case CHUNK_TYPE_BKGD:
                crc32 = read_bkgd(b, f, crc32, length);
                break;
            case CHUNK_TYPE_TIME:
                crc32 = read_time(b, f, crc32, length);
                break;
            case CHUNK_TYPE_TRNS:
                crc32 = read_trns(b, f, crc32, length);
                break;
            default:
                if (length) {
                    VDBG(png, "length %d", length);
                    data = calloc(1, length);
                    if (data == NULL || fread(data, length, 1, f) != 1) {
                        b->malformed = 1;
                        goto fail;
                    }
                    crc32 = update_crc(crc32, (uint8_t*)data, (int)length);
                    free(data);
                    data = NULL;
                }
                break;
        }

        /* a chunk parser that could not store its data fails the whole load */
        if (b->malformed) {
            goto fail;
        }
        if (READ_FAIL(&crc, sizeof(uint32_t), 1, f)) {
            goto fail;
        }
        crc32 = finish_crc32(crc32);
        crc = SWAP(crc);
        /* like libpng: a damaged critical chunk (upper case first letter)
         * fails the load, a damaged ancillary one is only reported */
        if (crc32 != crc) {
            if (!(chunk_type & 0x20)) {
                VERR(png, "CRC mismatch in critical chunk %.4s", (char *)&chunk_type);
                goto fail;
            }
            VERR(png, "CRC mismatch in ancillary chunk %.4s", (char *)&chunk_type);
        }
        length = read_u32(f);
        if (READ_FAIL(&chunk_type, sizeof(uint32_t), 1, f)) {
            goto fail;
        }
    }
    /* check iEND chunk */
    if (read_iend(f) != 0) {
        goto fail;
    }
    fclose(f);
    f = NULL;

    depth = calc_png_bits_per_pixel(b);
    b->size = calc_image_raw_size(b);
    /* every colour type and bit depth comes out as B,G,R,A bytes */
    out_pitch = (uint64_t)b->ihdr.width * 4;
    out_size = out_pitch * b->ihdr.height;
    VDBG(png, "compressed size %d, pre allocate %d", b->compressed_size, b->size);
    if (depth <= 0 || b->size <= 0 || b->ihdr.width == 0 ||
        b->ihdr.height == 0 || out_pitch > INT_MAX || out_size > INT_MAX) {
        VERR(png, "invalid image size");
        goto fail;
    }

    if (!skip_flag) {
        /* zlib header plus adler32 trailer */
        if (b->compressed == NULL || b->compressed_size < 6) {
            VERR(png, "missing or too short IDAT stream");
            goto fail;
        }
        decomp_len = b->size;
        udata = malloc((size_t)b->size);
        if (udata == NULL) {
            goto fail;
        }
        deflate_decode(b->compressed, b->compressed_size, udata, &decomp_len);
        if (decomp_len != b->size) {
            VERR(png, "decompressed %d bytes out of %d expected", decomp_len,
                 b->size);
            goto fail;
        }
        free(b->compressed);
        b->compressed = NULL;
        b->compressed_size = 0;

        b->data = malloc((size_t)out_size);
        if (b->data == NULL) {
            goto fail;
        }
        if (PNG_decode_pixels(b, udata, decomp_len) != 0) {
            goto fail;
        }
        free(udata);
        udata = NULL;
    }
    p->width = b->ihdr.width;
    p->height = b->ihdr.height;
    p->depth = 32;
    p->pixels = b->data;
    p->format = CS_PIXELFORMAT_BGRA_BYTES;
    VDBG(png, "depth %d, format %s", p->depth, CS_GetPixelFormatName(p->format));
    p->pitch = (int)out_pitch;
    return p;

fail:
    if (f) {
        fclose(f);
    }
    free(data);
    free(udata);
    PNG_free(p);
    return NULL;
}

static struct pic *
PNG_load(const char *filename, int skip_flag)
{
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        VERR(png, "cannot open %s", filename);
        return NULL;
    }
    return PNG_load_stream(f, skip_flag);
}

void
PNG_free_pic(struct pic *p)
{
    PNG_free(p);
}

void
PNG_free(struct pic* p)
{
    PNG *b = (PNG *)(p->pic);
    if (b->palette)
        free(b->palette);
    if (b->itextual) {
        for (int i = 0; i < b->n_itext; i ++) {
            if (b->itextual[i].keyword) {
                free(b->itextual[i].keyword);
            }
            if (b->itextual[i].language_tag) {
                free(b->itextual[i].language_tag);
            }
            if (b->itextual[i].translated_keyword) {
                free(b->itextual[i].translated_keyword);
            }
            if (b->itextual[i].text) {
                free(b->itextual[i].text);
            }
        }
        free(b->itextual);
    }
    if (b->textual) {
        for (int i = 0; i < b->n_text; i++) {
            if (b->textual[i].keyword) {
                free(b->textual[i].keyword);
            }
            if (b->textual[i].text) {
                free(b->textual[i].text);
            }
        }
        free(b->textual);
    }
    if (b->ctextual) {
        for (int i = 0; i < b->n_ctext; i++) {
            if (b->ctextual[i].keyword) {
                free(b->ctextual[i].keyword);
            }
            if (b->ctextual[i].compressed_text) {
                free(b->ctextual[i].compressed_text);
            }
        }
        free(b->ctextual);
    }
    if (b->icc.name) {
        free(b->icc.name);
    }
    if (b->icc.compression_profile) {
        free(b->icc.compression_profile);
    }
    if (b->freqs)
        free(b->freqs);
    if (b->data)
        free(b->data);
    /* the IDAT stream, still held when the load failed before inflating */
    free(b->compressed);
    pic_free(p);
}

static void 
PNG_info(FILE* f, struct pic* p)
{
    PNG *b = (PNG *)(p->pic);
    fprintf(f, "PNG file format:\n");
    fprintf(f, "\twidth %d, height %d\n", b->ihdr.width, b->ihdr.height);
    fprintf(f, "\tdepth %d, color_type %d\n", b->ihdr.bit_depth, b->ihdr.color_type);
    fprintf(f, "\tcompression %d, filter %d\n", b->ihdr.compression, b->ihdr.filter);
    fprintf(f, "\tinterlace %d\n", b->ihdr.interlace);
    fprintf(f, "----------------------------------\n");
    if (b->n_text) {
        fprintf(f, "\tTextual data:\n");
    }
    for (int i = 0; i < b->n_text; i ++) {
        struct textual_data *t = (b->textual + i);
        fprintf(f, "\t%s:%s\n", t->keyword, t->text);
    }
    if (b->n_ctext) {
        fprintf(f, "\tCompressed Textual data:\n");
    }
    for (int i = 0; i < b->n_ctext; i ++) {
        struct compressed_textual_data *t = (b->ctextual + i);
        fprintf(f, "\t%s:%d:%s\n", t->keyword, t->compression_method, t->compressed_text);
    }
    if (b->n_itext) {
        fprintf(f, "\tInternatianal Textual data:\n");
    }
    for (int i = 0; i < b->n_itext; i ++) {
        struct international_textual_data *t = (b->itextual + i);
        if (t->compression_flag)
            fprintf(f, "\tcompression %d\n", t->compression_method);
        fprintf(f, "\t%s:%s:%s:%s\n", t->keyword, t->language_tag, t->translated_keyword, t->text);
    }
    if (b->ihdr.color_type == GREYSCALE || b->ihdr.color_type == GREYSCALE_ALPHA) {
        fprintf(f, "\tBackgroud color: GRESCALE %d\n", b->bcolor.greyscale);
    } else if (b->ihdr.color_type == TRUECOLOR ||
               b->ihdr.color_type == TRUECOLOR_ALPHA) {
        fprintf(f, "\tBackgroud color: RGB %04x, %04x, %04x\n",
                b->bcolor.red, b->bcolor.green, b->bcolor.blue);
    } else if (b->ihdr.color_type == INDEXEDCOLOR) {
        fprintf(f, "\tBackgroud color: Index %d\n", b->bcolor.palette);
    }

    fprintf(f, "\tHRM data:\n");
    fprintf(f, "\twhite x: %f, y: %f\n", (float)b->cwp.white_x / 100000,
            (float)b->cwp.white_y / 100000);
    fprintf(f, "\tred x: %f, y: %f\n", (float)b->cwp.red_x / 100000,
            (float)b->cwp.red_y / 100000);
    fprintf(f, "\tgreen x: %f, y: %f\n", (float)b->cwp.green_x / 100000,
            (float)b->cwp.green_y / 100000);
    fprintf(f, "\tblue x: %f, y: %f\n", (float)b->cwp.blue_x / 100000,
            (float)b->cwp.blue_y / 100000);

    fprintf(f, "\tGAMA : %f\n", (float)b->gamma / 100000);

    if (b->icc.name) {
        fprintf(f, "\tICC data:\n");
        fprintf(f, "\t%s:%d\n", b->icc.name, b->icc.compression_method);
    }
    if (b->last_mod.year) {
        fprintf(f, "\tLast modification time:\n");
        fprintf(f, "\t%d-%d-%d %d:%d:%d\n", b->last_mod.year, b->last_mod.mon,
            b->last_mod.day, b->last_mod.hour, b->last_mod.min, b->last_mod.sec);
    }
}

static struct file_ops png_ops = {
    .name = "PNG",
    .probe = PNG_probe,
    .load = PNG_load,
    .free = PNG_free,
    .info = PNG_info,
    .encode = PNG_encode,
};

void 
PNG_init(void)
{
    file_ops_register(&png_ops);
}
