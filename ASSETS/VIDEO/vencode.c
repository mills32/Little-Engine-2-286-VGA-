// VENCODE.C - animated GIF (320x200, max 16 colors) -> planar delta video (.PLV)
// Linux build: gcc -O2 -o vencode vencode.c
// Usage: ./vencode [p] input.gif output.plv
//   p  performance mode: even scanlines (0,2,4..) are dropped, output is
//      320x100 (plane size 4000 bytes), same stream format otherwise
//
// GIF palettes with up to 17 entries are accepted when a transparent color is
// set (16 real colors + transparent): the transparent entry is removed from the
// palette and the remaining indexes are shifted down, giving 16 colors (0..15).
//
// File format (little endian):
//   0    4 bytes  magic "PLV2"
//   4    2 bytes  width  (320)
//   6    2 bytes  height (200)
//   8    2 bytes  frame count
//   10   frames
//
// Each frame:
//   2 bytes   length of the plane data (the 51-byte frame header not counted)
//   1 byte    display time in vertical retraces (70 Hz in mode 0Dh)
//   48 bytes  palette of this frame, 16 x (R,G,B), 6-bit VGA DAC values (0..63)
//   4 plane streams (plane 0..3), each 8000 bytes when decoded
//
// Plane stream commands (top bits = type):
//   00nnnnnn  LITERAL: n+1 bytes follow, copied to the plane
//   01nnnnnn  RUN    : 1 byte follows, repeated n+1 times
//   10nnnnnn  SKIP   : leave n+1 bytes unchanged (1..64)
//   11nnnnnn  n = 0  : end of plane
//             n > 0  : long skip, leave n*64 bytes unchanged (64..4032)
// The first frame is a delta against a blank (all zero) screen.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>

#define W          320
#define H          200
#define BPL        (W / 8)
#define PLANE_SIZE (BPL * H)   // maximum plane size (static buffers)

#define CMD_LIT   0x00
#define CMD_RUN   0x40
#define CMD_SKIP  0x80
#define CMD_LSKIP 0xC0
#define CMD_END   0xC0

static uint8_t canvas[W * H];
static uint8_t saved[W * H];
static uint8_t cur[4][PLANE_SIZE];
static uint8_t prev[4][PLANE_SIZE];
static uint8_t fbuf[40000];
static uint8_t global_tab[768];     // raw global color table (8-bit RGB)
static int global_n = 0;            // entries in the global color table
static uint8_t remap[256];          // gif color index -> 0..15
static unsigned plane_size = PLANE_SIZE;
static unsigned out_h = H;
static int perf = 0;
static uint8_t frame_pal[48];       // palette of the frame being encoded
static uint8_t prev_pal[48];        // palette of the previous frame
static int have_prev = 0;

static const uint8_t *data;
static size_t size, pos;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "error: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

static unsigned rd16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

// make sure k more bytes are available in the gif
static void need(size_t k)
{
    if (pos + k > size)
        die("unexpected end of GIF file");
}

// convert a GIF color table (n entries, 8-bit RGB) to 16 entries of 6-bit RGB.
// Entry "remove" (the transparent color, or -1) is dropped and later entries
// move down by one; entries past the 16th are ignored.
static void convert_palette(uint8_t *dst, const uint8_t *t, int n, int remove)
{
    int i, j = 0;

    memset(dst, 0, 48);                         // unused entries stay black
    for (i = 0; i < n; i++) {
        if (i == remove)
            continue;
        if (j < 16) {
            dst[j * 3]     = t[i * 3]     >> 2; // 8-bit -> 6-bit DAC
            dst[j * 3 + 1] = t[i * 3 + 1] >> 2;
            dst[j * 3 + 2] = t[i * 3 + 2] >> 2;
        }
        j++;
    }
}

// ---------------------------------------------------------------- LZW

static uint16_t lz_prefix[4096];
static uint8_t  lz_suffix[4096];
static uint8_t  lz_stack[4097];

// returns number of pixels written to out
static size_t lzw_decode(const uint8_t *in, size_t len, int min_code,
                         uint8_t *out, size_t out_n)
{
    int clear = 1 << min_code, eoi = clear + 1;
    int next = eoi + 1, bits = min_code + 1;
    int prev_code = -1, first = 0, code, cur_code, sp;
    uint32_t bitbuf = 0;
    int nbits = 0;
    size_t ip = 0, n = 0;

    for (;;) {
        while (nbits < bits) {
            if (ip >= len) return n;
            bitbuf |= (uint32_t)in[ip++] << nbits;
            nbits += 8;
        }
        code = bitbuf & ((1 << bits) - 1);
        bitbuf >>= bits;
        nbits -= bits;

        if (code == clear) {
            next = eoi + 1;
            bits = min_code + 1;
            prev_code = -1;
            continue;
        }
        if (code == eoi)
            return n;

        if (prev_code < 0) {
            if (code >= clear) die("bad LZW data");
            if (n >= out_n) return n;
            out[n++] = code;
            prev_code = code;
            first = code;
            continue;
        }

        cur_code = code;
        sp = 0;
        if (code > next) die("bad LZW code");
        if (code == next) {                     // KwKwK case
            lz_stack[sp++] = first;
            code = prev_code;
        }
        while (code >= clear) {
            lz_stack[sp++] = lz_suffix[code];
            code = lz_prefix[code];
        }
        lz_stack[sp++] = code;
        first = code;

        while (sp) {
            if (n >= out_n) return n;
            out[n++] = lz_stack[--sp];
        }

        if (next < 4096) {
            lz_prefix[next] = prev_code;
            lz_suffix[next] = first;
            next++;
            if (next == (1 << bits) && bits < 12)
                bits++;
        }
        prev_code = cur_code;
    }
}

// map the k-th stored row of an interlaced image to its real row
static int deint_row(int k, int h)
{
    static const int start[4] = { 0, 4, 2, 1 };
    static const int step[4]  = { 8, 8, 4, 2 };
    int pass, rows;

    for (pass = 0; pass < 4; pass++) {
        rows = (h > start[pass]) ? (h - start[pass] + step[pass] - 1) / step[pass] : 0;
        if (k < rows)
            return start[pass] + k * step[pass];
        k -= rows;
    }
    return 0;
}

// ------------------------------------------------------------ encoder

// length of run of identical bytes in d starting at i (max 64)
static unsigned same_run(const uint8_t *d, unsigned i)
{
    unsigned k = 1;
    while (i + k < plane_size && k < 64 && d[i + k] == d[i])
        k++;
    return k;
}

static void emit_skip(uint8_t **o, unsigned n)
{
    unsigned k;

    while (n >= 64) {
        k = n >> 6;
        if (k > 63) k = 63;
        *(*o)++ = CMD_LSKIP | k;
        n -= k << 6;
    }
    if (n)
        *(*o)++ = CMD_SKIP | (n - 1);
}

static void encode_plane(const uint8_t *c, const uint8_t *p, uint8_t **o)
{
    unsigned i = 0, j, r, u;

    while (i < plane_size) {
        if (c[i] == p[i]) {
            // unchanged bytes
            u = 1;
            while (i + u < plane_size && c[i + u] == p[i + u])
                u++;
            i += u;
            if (i >= plane_size)
                break;                          // trailing unchanged data costs nothing
                emit_skip(o, u);
            continue;
        }
        r = same_run(c, i);
        if (r >= 3) {
            *(*o)++ = CMD_RUN | (r - 1);
            *(*o)++ = c[i];
            i += r;
            continue;
        }
        // literal, stop when a skip or run becomes cheaper
        j = i + 1;
        while (j < plane_size && (j - i) < 64) {
            if (c[j] == p[j]) {
                u = 1;
                while (u < 3 && j + u < plane_size && c[j + u] == p[j + u])
                    u++;
                if (u >= 3) break;
            } else if (same_run(c, j) >= 3) {
                break;
            }
            j++;
        }
        *(*o)++ = CMD_LIT | (j - i - 1);
        memcpy(*o, c + i, j - i);
        *o += j - i;
        i = j;
    }
    *(*o)++ = CMD_END;
}

static int frames = 0;
static long total_bytes = 0;

static void emit_frame(FILE *f, unsigned delay_cs, const uint8_t *fpal)
{
    int x, y, p;
    unsigned retr, len;
    uint8_t *o = fbuf;

    // canvas (chunky) -> 4 bitplanes
    memset(cur, 0, sizeof cur);
    for (y = 0; y < (int)out_h; y++)
        for (x = 0; x < W; x++) {
            uint8_t c = canvas[(perf ? y * 2 + 1 : y) * W + x];
            unsigned off = y * BPL + (x >> 3);
            uint8_t mask = 0x80 >> (x & 7);
            for (p = 0; p < 4; p++)
                if (c & (1 << p))
                    cur[p][off] |= mask;
        }

        for (p = 0; p < 4; p++)
            encode_plane(cur[p], prev[p], &o);
    len = o - fbuf;

    if (delay_cs == 0) delay_cs = 10;           // common GIF convention
    retr = (delay_cs * 70 + 50) / 100;
    if (retr < 1) retr = 1;
    if (retr > 255) retr = 255;

    fputc(len & 0xFF, f);
    fputc(len >> 8, f);
    fputc(retr, f);
    fwrite(fpal, 1, 48, f);                     // palette of this frame
    fwrite(fbuf, 1, len, f);

    memcpy(prev, cur, sizeof prev);
    frames++;
    total_bytes += len + 51;
}

// --------------------------------------------------------------- main

int main(int argc, char **argv)
{
    FILE *in, *out;
    uint8_t *buf;
    uint8_t *lzw, *pixels;
    int n, b, label;
    unsigned gce_flags = 0, gce_delay = 0, gce_trans = 0;
    const char *inname = NULL, *outname = NULL;
    int a;

    for (a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "p") || !strcmp(argv[a], "-p"))
            perf = 1;
        else if (!inname)
            inname = argv[a];
        else if (!outname)
            outname = argv[a];
    }
    if (!inname || !outname) {
        fprintf(stderr, "Usage: %s [p] input.gif output.plv\n", argv[0]);
        return 1;
    }
    if (perf) {
        out_h = H / 2;
        plane_size = BPL * out_h;
    }

    in = fopen(inname, "rb");
    if (!in) die("cannot open %s", inname);
    fseek(in, 0, SEEK_END);
    size = ftell(in);
    fseek(in, 0, SEEK_SET);
    buf = malloc(size + 1);
    if (!buf || fread(buf, 1, size, in) != size) die("cannot read %s", inname);
    fclose(in);
    data = buf;

    // header and logical screen descriptor
    if (size < 13 || memcmp(data, "GIF8", 4) != 0 ||
        (data[4] != '7' && data[4] != '9') || data[5] != 'a')
        die("not a GIF file");
    if (rd16(data + 6) != W || rd16(data + 8) != H)
        die("GIF must be %dx%d, this one is %ux%u", W, H, rd16(data + 6), rd16(data + 8));

    pos = 13;
    if (data[10] & 0x80) {
        n = 2 << (data[10] & 7);
        need(3 * n);
        memcpy(global_tab, data + pos, 3 * n);
        global_n = n;
        pos += 3 * n;
    }

    out = fopen(outname, "wb");
    if (!out) die("cannot create %s", outname);

    // header, the frame count is patched at the end
    fwrite("PLV2", 1, 4, out);
    fputc(W & 0xFF, out); fputc(W >> 8, out);
    fputc(out_h & 0xFF, out); fputc(out_h >> 8, out);
    fputc(0, out); fputc(0, out);

    memset(canvas, 0, sizeof canvas);
    memset(prev, 0, sizeof prev);

    while (pos < size) {
        b = data[pos++];
        if (b == 0x3B)                          // trailer
            break;

        if (b == 0x21) {                        // extension
            need(1);
            label = data[pos++];
            if (label == 0xF9) {                // graphic control extension
                need(5);
                gce_flags = data[pos + 1];
                gce_delay = rd16(data + pos + 2);
                gce_trans = data[pos + 4];
            }
            for (;;) {                          // skip sub-blocks
                need(1);
                n = data[pos++];
                if (!n) break;
                need(n);
                pos += n;
            }
            continue;
        }

        if (b != 0x2C)
            die("unknown GIF block 0x%02X", b);

        // image descriptor
        {
            unsigned ix, iy, iw, ih, iflags, disposal;
            int transp, interlaced, min_code, x, k, row;
            size_t lzn = 0, got, npix;

            need(9);
            ix = rd16(data + pos);     iy = rd16(data + pos + 2);
            iw = rd16(data + pos + 4); ih = rd16(data + pos + 6);
            iflags = data[pos + 8];
            pos += 9;
            if (ix + iw > W || iy + ih > H)
                die("frame %d lies outside the 320x200 screen", frames);

            // the frame uses its local palette if it has one, else the global one
            {
                const uint8_t *tab;
                int tn, remove = -1, v;

                transp = gce_flags & 1;
                if (iflags & 0x80) {
                    tn = 2 << (iflags & 7);
                    need(3 * tn);
                    tab = data + pos;
                    pos += 3 * tn;
                } else if (global_n) {
                    tn = global_n;
                    tab = global_tab;
                } else {
                    die("frame %d has no palette", frames);
                    return 1;
                }

                // more than 16 entries: the transparent color is not a real color, drop it
                if (tn > 16 && transp && (int)gce_trans < tn)
                    remove = gce_trans;
                for (v = 0; v < 256; v++)
                    remap[v] = (remove >= 0 && v > remove) ? v - 1 : v;
                convert_palette(frame_pal, tab, tn, remove);
            }

            need(1);
            min_code = data[pos++];
            if (min_code < 2 || min_code > 8)
                die("bad LZW minimum code size %d", min_code);

            lzw = malloc(size - pos + 1);
            if (!lzw) die("out of memory");
            for (;;) {
                need(1);
                n = data[pos++];
                if (!n) break;
                need(n);
                memcpy(lzw + lzn, data + pos, n);
                lzn += n;
                pos += n;
            }

            npix = (size_t)iw * ih;
            pixels = malloc(npix + 1);
            if (!pixels) die("out of memory");
            got = lzw_decode(lzw, lzn, min_code, pixels, npix);
            if (got < npix)
                die("frame %d: image data is truncated", frames);
            free(lzw);

            disposal = (gce_flags >> 2) & 7;
            interlaced = (iflags & 0x40) != 0;

            if (disposal == 3)
                memcpy(saved, canvas, sizeof canvas);

            for (k = 0; k < (int)ih; k++) {
                row = interlaced ? deint_row(k, ih) : k;
                for (x = 0; x < (int)iw; x++) {
                    uint8_t v = pixels[k * iw + x];
                    if (transp && v == gce_trans)
                        continue;               // transparent: keep previous pixel
                        v = remap[v];
                    if (v >= 16)
                        die("frame %d uses more than 16 colors (index %d)", frames, v);
                    canvas[(iy + row) * W + ix + x] = v;
                }
            }
            free(pixels);

            if (frames >= 65535)
                die("too many frames");

            // pixels kept from earlier frames are indexes, so a new palette recolors them
            if (have_prev && memcmp(prev_pal, frame_pal, 48) != 0 &&
                (transp || iw != W || ih != H))
                fprintf(stderr, "warning: frame %d changes the palette but keeps pixels "
                "of earlier frames, they will change color\n", frames);

            emit_frame(out, gce_delay, frame_pal);
            memcpy(prev_pal, frame_pal, 48);
            have_prev = 1;

            // disposal applies after the frame has been shown
            if (disposal == 2) {
                for (k = 0; k < (int)ih; k++)
                    memset(canvas + (iy + k) * W + ix, 0, iw);
            } else if (disposal == 3) {
                memcpy(canvas, saved, sizeof canvas);
            }

            gce_flags = gce_delay = gce_trans = 0;
        }
    }

    if (frames == 0)
        die("no frames found in GIF");

    // patch frame count
    fseek(out, 8, SEEK_SET);
    fputc(frames & 0xFF, out);
    fputc(frames >> 8, out);
    fclose(out);
    free(buf);

    printf("%d frames, %ld bytes of frame data (%.1f bytes/frame avg)\n",
           frames, total_bytes, (double)total_bytes / frames);
    return 0;
}
