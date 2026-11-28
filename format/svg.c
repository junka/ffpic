#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "file.h"
#include "mfile.h"
#include "utils.h"
#include "svg.h"
#include "vlog.h"

VLOG_REGISTER(svg, INFO)

/* An SVG is read as XML into an element tree for the info dump; nothing is
 * rasterized.  The whole file is parsed from memory with every scan bounded
 * by the end of the buffer, so damaged input ends the parse instead of
 * running past it. */

#define SVG_MAX_FILE (16 << 20)
#define SVG_MAX_DEPTH 256

static void
xml_node_free(struct xml_node *n)
{
    if (!n) {
        return;
    }
    for (int i = 0; i < n->child_num; i++) {
        xml_node_free(n->child[i]);
    }
    for (int i = 0; i < n->attr_num; i++) {
        free(n->attr[i].tag);
        free(n->attr[i].value);
    }
    free(n->child);
    free(n->attr);
    free(n->tag);
    free(n);
}

static int
xml_name_char(char c)
{
    return c && !strchr(" \t\r\n/>=\"'<", c);
}

static int
xml_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static char *
xml_dup(const char *b, const char *e)
{
    char *s = malloc((size_t)(e - b) + 1);
    if (s) {
        memcpy(s, b, (size_t)(e - b));
        s[e - b] = '\0';
    }
    return s;
}

/* skip from c (just past the "<x" that opened a construct) to just past
 * the terminator, or NULL when the buffer ends first */
static const char *
xml_skip(const char *c, const char *end, const char *term)
{
    size_t tl = strlen(term);
    for (; c + tl <= end; c++) {
        if (!memcmp(c, term, tl)) {
            return c + tl;
        }
    }
    return NULL;
}

/* Parse a start tag at c (pointing past '<'): name and attributes into a
 * new node.  Returns the position after the tag, NULL on damage; *empty
 * is set for a self closing tag. */
static const char *
xml_start_tag(const char *c, const char *end, struct xml_node *n, int *empty)
{
    const char *b = c;
    while (c < end && xml_name_char(*c)) {
        c++;
    }
    if (c == b || !(n->tag = xml_dup(b, c))) {
        return NULL;
    }
    for (;;) {
        while (c < end && xml_space(*c)) {
            c++;
        }
        if (c >= end) {
            return NULL;
        }
        if (*c == '>') {
            *empty = 0;
            return c + 1;
        }
        if (*c == '/' && c + 1 < end && c[1] == '>') {
            *empty = 1;
            return c + 2;
        }
        b = c;
        while (c < end && xml_name_char(*c)) {
            c++;
        }
        if (c == b) {
            return NULL;
        }
        const char *ke = c;
        while (c < end && xml_space(*c)) {
            c++;
        }
        if (c >= end || *c != '=') {
            return NULL;
        }
        c++;
        while (c < end && xml_space(*c)) {
            c++;
        }
        if (c >= end || (*c != '"' && *c != '\'')) {
            return NULL;
        }
        char q = *c++;
        const char *vb = c;
        while (c < end && *c != q) {
            c++;
        }
        if (c >= end) {
            return NULL;
        }
        struct xml_attr *a = realloc(n->attr, sizeof(*a) * (n->attr_num + 1));
        if (!a) {
            return NULL;
        }
        n->attr = a;
        a += n->attr_num++;
        a->tag = xml_dup(b, ke);
        a->value = xml_dup(vb, c);
        if (!a->tag || !a->value) {
            return NULL;
        }
        c++;
    }
}

static int
xml_add_child(struct xml_node *parent, struct xml_node *n)
{
    struct xml_node **ch = realloc(parent->child,
                                   sizeof(*ch) * (parent->child_num + 1));
    if (!ch) {
        return -1;
    }
    parent->child = ch;
    ch[parent->child_num++] = n;
    n->parent = parent;
    return 0;
}

/* Build the element tree of buf; returns its root or NULL */
static struct xml_node *
xml_parse(const char *buf, size_t len, int *count)
{
    const char *c = buf, *end = buf + len;
    struct xml_node *root = NULL, *cur = NULL;
    int depth = 0;

    while (c < end) {
        if (*c != '<') {
            c++;                    /* character data is not kept */
            continue;
        }
        c++;
        if (end - c >= 3 && !memcmp(c, "!--", 3)) {
            c = xml_skip(c + 3, end, "-->");
        } else if (end - c >= 8 && !memcmp(c, "![CDATA[", 8)) {
            c = xml_skip(c + 8, end, "]]>");
        } else if (c < end && (*c == '?' || *c == '!')) {
            c = xml_skip(c, end, ">");      /* XML declaration, DOCTYPE */
        } else if (c < end && *c == '/') {
            c = xml_skip(c, end, ">");
            if (cur) {                      /* close the open element */
                cur = cur->parent;
                depth--;
            }
        } else {
            struct xml_node *n = calloc(1, sizeof(*n));
            int empty = 0;
            if (!n) {
                break;
            }
            c = xml_start_tag(c, end, n, &empty);
            if (!c || depth >= SVG_MAX_DEPTH ||
                (cur ? xml_add_child(cur, n) : (root ? -1 : 0)) < 0) {
                xml_node_free(n);
                break;
            }
            if (!root) {
                root = n;
            }
            (*count)++;
            if (!empty) {
                cur = n;
                depth++;
            }
        }
        if (!c) {
            break;                  /* the buffer ended inside a construct */
        }
    }
    return root;
}

static int
SVG_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    /* the root element decides; what may come before it is a byte order
     * mark, an XML declaration, comments, a DOCTYPE and white space */
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    const char *c = buf;
    if (n >= 3 && !memcmp(c, "\xEF\xBB\xBF", 3)) {
        c += 3;
    }
    for (;;) {
        while (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n') {
            c++;
        }
        if (!strncmp(c, "<?", 2)) {
            c = strstr(c, "?>");
            c = c ? c + 2 : NULL;
        } else if (!strncmp(c, "<!--", 4)) {
            c = strstr(c, "-->");
            c = c ? c + 3 : NULL;
        } else if (!strncmp(c, "<!", 2)) {
            c = strchr(c, '>');
            c = c ? c + 1 : NULL;
        } else {
            break;
        }
        if (!c) {
            return -EINVAL;
        }
    }
    if (!strncmp(c, "<svg", 4) &&
        (c[4] == ' ' || c[4] == '>' || c[4] == '/' || c[4] == '\t' ||
         c[4] == '\r' || c[4] == '\n')) {
        return 0;
    }
    return -EINVAL;
}


static const char *
xml_attr_value(const struct xml_node *n, const char *tag)
{
    for (int i = 0; i < n->attr_num; i++) {
        if (!strcmp(n->attr[i].tag, tag)) {
            return n->attr[i].value;
        }
    }
    return NULL;
}

static struct pic* 
SVG_load(const char *filename, int skip_flag UNUSED)
{
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (size > 0 && size <= SVG_MAX_FILE) ? malloc((size_t)size + 1) : NULL;
    if (!buf || fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[size] = '\0';

    struct pic * p = pic_alloc(sizeof(SVG));
    SVG * s = p->pic;
    s->r = xml_parse(buf, (size_t)size, &s->path_num);
    free(buf);
    if (!s->r || strcmp(s->r->tag, "svg")) {
        VERR(svg, "no svg root element");
        xml_node_free(s->r);
        pic_free(p);
        return NULL;
    }
    /* the nominal size, when given in plain numbers or px */
    const char *w = xml_attr_value(s->r, "width");
    const char *h = xml_attr_value(s->r, "height");
    s->width = w ? atoi(w) : 0;
    s->height = h ? atoi(h) : 0;
    p->width = s->width > 0 && s->width <= 65536 ? s->width : 0;
    p->height = s->height > 0 && s->height <= 65536 ? s->height : 0;
    return p;
}

static void 
SVG_free(struct pic *p)
{
    SVG * s = (SVG *)p->pic;
    xml_node_free(s->r);
    pic_free(p);
}

static void
svg_dump(FILE *f, const struct xml_node *n, int depth)
{
    if (depth > 16) {
        return;
    }
    fprintf(f, "\t%*s<%s", depth * 2, "", n->tag);
    for (int i = 0; i < n->attr_num && i < 8; i++) {
        fprintf(f, " %s=\"%.40s\"", n->attr[i].tag, n->attr[i].value);
    }
    fprintf(f, "%s>\n", n->attr_num > 8 ? " ..." : "");
    for (int i = 0; i < n->child_num; i++) {
        svg_dump(f, n->child[i], depth + 1);
    }
}

static void
SVG_info(FILE *f, struct pic* p)
{
    SVG *s = (SVG *)p->pic;
    fprintf(f, "SVG file format (not rasterized)\n");
    fprintf(f, "\twidth %d, height %d, %d elements\n", s->width, s->height,
            s->path_num);
    svg_dump(f, s->r, 0);
}


static struct file_ops svg_ops = {
    .name = "SVG",
    .probe = SVG_probe,
    .load = SVG_load,
    .free = SVG_free,
    .info = SVG_info,
};

void 
SVG_init(void)
{
    file_ops_register(&svg_ops);
}
