/*
 * rastertolj1010 - CUPS filter for the HP LaserJet 1010 / 1012.
 *
 * These printers are "host-based": the formatter only understands HP's
 * FastRaster stream, i.e. a PCL XL session whose page content is a sequence
 * of VendorUnique operators, each carrying a 128-row band of 1-bit pixels
 * compressed with DeltaPlus. The stream follows HPLIP's hpcups LJFastRaster
 * encapsulator, with three changes:
 *   - the last band of every page is sent (HPLIP keeps it buffered and
 *     prepends it to the next page, shifting A4 pages);
 *   - rows have their real width instead of HPLIP's 8x (see print_page);
 *   - a clustered-dot screen replaces error diffusion by default, which
 *     roughly halves the data on gray pages.
 * Both of the last two keep dense pages from overrunning the printer.
 *
 * Input:  CUPS raster, 600x600 dpi, 8-bit K (0 = white) or 1-bit K.
 * Output: PJL + PCL XL FastRaster on stdout.
 *
 * Usage:  rastertolj1010 job user title copies options [file]
 */

#include <cups/cups.h>
#include <cups/ppd.h>
#include <cups/raster.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "deltaplus.h"

#define FR_RES          600
#define FR_HEADER_SIZE  25
#define MEDIA_CUSTOM    96

enum { HT_SCREEN, HT_DIFFUSION, HT_THRESHOLD };

/* Clustered-dot screen thresholds (see build_screen), compared against k * 128. */
#define SCREEN_SIZE 8
static int screen[SCREEN_SIZE][SCREEN_SIZE];

/* PCL XL byte sequences, from HPLIP prnt/hpcups/PrinterCommands.h. */
static const uint8_t FRBeginSession[] = {
    0xC0, 0x00, 0xF8, 0x86,                     /* Measure eInch */
    0xC0, 0x03, 0xF8, 0x8F,                     /* ErrorReport eBackChAndErrPage */
    0xD1, 0x58, 0x02, 0x58, 0x02, 0xF8, 0x89,   /* UnitsPerMeasure 600 600 */
    0x41                                        /* BeginSession */
};
/* VUExtension 0x68702011 + VendorUnique: without it the 1010 reports
   "Unsupported Personality" (the "magic 8 bytes" of foomatic's pxl1010). */
static const uint8_t FRVUExtn3[]         = { 0xC2, 0x11, 0x20, 0x70, 0x68, 0xF8, 0x91, 0x46 };
static const uint8_t FROpenDataSource[]  = { 0xC0, 0x00, 0xF8, 0x88, 0xC0, 0x01, 0xF8, 0x82, 0x48 };
static const uint8_t FRFeedOrientation[] = { 0xC0, 0x00, 0xF8, 0x28 };
static const uint8_t FRCustomMediaSize[] = { 0xC0, 0x00, 0xF8, 0x30 };
static const uint8_t FRBeginPage[] = {
    0x43,                                       /* BeginPage */
    0xD3, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x2A, 0x75,   /* SetPageOrigin 0,0 */
    0xC0, 0x07, 0xF8, 0x03, 0x6A,               /* SetColorSpace */
    0xC0, 0xCC, 0xF8, 0x2C, 0x7B,               /* SetROP 0xCC */
    0xD3, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x4C, 0x6B    /* SetCursor 0,0 */
};
/* VUExtension 0x68702006 = FastRaster band; uint32 VUDataLength follows. */
static const uint8_t FREnterFRMode[]     = { 0xC2, 0x06, 0x20, 0x70, 0x68, 0xF8, 0x91, 0xC2 };
static const uint8_t FREndPage[]         = { 0x44 };
static const uint8_t FRCloseDataSource[] = { 0x49 };
static const uint8_t FREndSession[]      = { 0x42 };

/* PCL XL MediaSize enumerations, as HPLIP's hpcups.drv assigns them. */
static const struct { int w, h, id; } media_ids[] = {
    { 612,  792, 0 },   /* Letter */
    { 612, 1008, 1 },   /* Legal */
    { 595,  842, 2 },   /* A4 */
    { 522,  756, 3 },   /* Executive */
    { 297,  684, 6 },   /* #10 envelope */
    { 279,  540, 7 },   /* Monarch envelope */
    { 459,  649, 8 },   /* C5 envelope */
    { 312,  624, 9 },   /* DL envelope */
    { 516,  729, 11 },  /* JIS B5 */
    { 499,  709, 12 },  /* ISO B5 envelope */
    { 284,  420, 14 },  /* Hagaki */
    { 420,  567, 15 },  /* Oufuku-Hagaki */
    { 420,  595, 16 },  /* A5 */
    { 297,  420, 17 },  /* A6 */
};

static volatile sig_atomic_t canceled = 0;

static char job_name[32];
static int density = 3;
static int econo_mode = 0;
static int halftone = HT_SCREEN;

static uint8_t *line_buf;   /* one raster line as read from CUPS */
static uint8_t *band;       /* FR_BAND_HEIGHT rows of `slot` bytes */
static uint8_t *comp_buf;
static int *err_cur, *err_next;

static void cancel_job(int sig)
{
    (void) sig;
    canceled = 1;
}

static void put(const void *p, size_t n)
{
    fwrite(p, 1, n, stdout);
}

static int choice_int(ppd_file_t *ppd, const char *option, int def)
{
    ppd_choice_t *c = ppd ? ppdFindMarkedChoice(ppd, option) : NULL;
    return c ? atoi(c->choice) : def;
}

static void read_options(const char *argv5)
{
    cups_option_t *options = NULL;
    int num_options = cupsParseOptions(argv5, 0, &options);
    const char *path = getenv("PPD");
    ppd_file_t *ppd = path ? ppdOpenFile(path) : NULL;
    ppd_choice_t *c;

    if (ppd) {
        ppdMarkDefaults(ppd);
        cupsMarkOptions(ppd, num_options, options);
    }

    density = choice_int(ppd, "Density", density);
    if (density < 1 || density > 5)
        density = 3;
    if (ppd && (c = ppdFindMarkedChoice(ppd, "EconoMode")) != NULL)
        econo_mode = !strcmp(c->choice, "True");
    if (ppd && (c = ppdFindMarkedChoice(ppd, "Halftone")) != NULL)
        halftone = !strcmp(c->choice, "Diffusion") ? HT_DIFFUSION :
                   !strcmp(c->choice, "Threshold") ? HT_THRESHOLD : HT_SCREEN;

    if (ppd)
        ppdClose(ppd);
    cupsFreeOptions(num_options, options);
}

static void start_job(void)
{
    /* PJL requires JOB and EOJ in pairs; HPLIP sends only EOJ. Without the job
       boundary, Cancel on the 1010 drops its buffer and resumes parsing in the
       middle of a band ("PCL XL error ... IllegalTag"). JOB resets the PJL
       environment, so the SETs follow it. */
    printf("\033E\033%%-12345X@PJL JOB NAME=\"%s\"\n", job_name);
    printf("@PJL SET RESOLUTION=600\n@PJL SET BITSPERPIXEL=1\n@PJL SET TIMEOUT=900\n");
    printf("@PJL SET PAGEPROTECT=AUTO\n@PJL SET DENSITY=%d\n", density);
    /* No jam recovery reprint: the printer would replay a buffered page
       outside this job's FastRaster session. */
    printf("@PJL SET REPRINT=OFF\n");
    if (econo_mode)
        printf("@PJL SET RET=OFF\n@PJL SET ECONOMODE=ON\n");
    printf("@PJL ENTER LANGUAGE=PCLXL\n) HP-PCL XL;2;0;Comment\n");
    put(FRBeginSession, sizeof(FRBeginSession));
    put(FRVUExtn3, sizeof(FRVUExtn3));
    put(FROpenDataSource, sizeof(FROpenDataSource));
}

static void end_job(void)
{
    put(FRCloseDataSource, sizeof(FRCloseDataSource));
    put(FREndSession, sizeof(FREndSession));
    printf("\033%%-12345X@PJL EOJ NAME=\"%s\"\n\033%%-12345X", job_name);
    fflush(stdout);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
    p[2] = (v >> 16) & 0xFF;
    p[3] = (v >> 24) & 0xFF;
}

static void put_media(const cups_page_header2_t *h)
{
    int w = (int) h->PageSize[0], len = (int) h->PageSize[1];

    for (size_t i = 0; i < sizeof(media_ids) / sizeof(media_ids[0]); i++) {
        if (abs(media_ids[i].w - w) <= 2 && abs(media_ids[i].h - len) <= 2) {
            uint8_t seq[] = { 0xC0, (uint8_t) media_ids[i].id, 0xF8, 0x25 };
            put(seq, sizeof(seq));
            return;
        }
    }

    /* CustomMediaSize real32_xy in inches, then CustomMediaSizeUnits eInch */
    float fw = w / 72.0f, fh = len / 72.0f;
    uint32_t uw, uh;
    uint8_t seq[11];
    memcpy(&uw, &fw, 4);
    memcpy(&uh, &fh, 4);
    seq[0] = 0xD5;
    put_le32(seq + 1, uw);
    put_le32(seq + 5, uh);
    seq[9] = 0xF8;
    seq[10] = 0x2F;
    put(seq, sizeof(seq));
    put(FRCustomMediaSize, sizeof(FRCustomMediaSize));
}

/* Send one band. `slot` is the band row stride and declared row size. */
static void send_band(uint32_t rows, uint32_t slot, uint32_t y_offset)
{
    uint32_t size = 2 * FR_BAND_HEIGHT * slot;
    uint16_t comp = FR_COMP_DELTAPLUS;
    const uint8_t *data = comp_buf;
    uint8_t hdr[FR_HEADER_SIZE] = { 0 };
    uint8_t len[7];

    if (!dp_compress(comp_buf, &size, band, slot, rows, FR_HT_DIST)) {
        comp = FR_COMP_RAW;
        data = band;
        size = rows * slot;
    }

    /* big-endian band header (LJFastRaster::Encapsulate) */
    hdr[1] = 1;                                 /* page number */
    hdr[2] = FR_RES >> 8;
    hdr[3] = FR_RES & 0xFF;
    hdr[4] = comp >> 8;
    hdr[5] = comp & 0xFF;
    hdr[6] = 3;                                 /* colour plane: K */
    hdr[12] = (size >> 24) & 0xFF;
    hdr[13] = (size >> 16) & 0xFF;
    hdr[14] = (size >> 8) & 0xFF;
    hdr[15] = size & 0xFF;
    hdr[16] = ((slot * 8) >> 8) & 0xFF;         /* width in pixels */
    hdr[17] = (slot * 8) & 0xFF;
    hdr[18] = (rows >> 8) & 0xFF;
    hdr[19] = rows & 0xFF;
    hdr[22] = (y_offset >> 8) & 0xFF;
    hdr[23] = y_offset & 0xFF;
    hdr[24] = 1;                                /* bits per pixel */

    put(FREnterFRMode, sizeof(FREnterFRMode));
    put_le32(len, size + FR_HEADER_SIZE);
    len[4] = 0xF8;                              /* VUDataLength */
    len[5] = 0x92;
    len[6] = 0x46;                              /* VendorUnique */
    put(len, sizeof(len));
    put(hdr, sizeof(hdr));
    put(data, size);
}

/*
 * 45-degree clustered-dot screen: two dots per 8x8 tile, centred at (1.5,1.5)
 * and (5.5,5.5), ~106 lpi at 600 dpi. Pixels darken in order of distance to
 * the nearest dot centre, so dots grow round and stay clustered (stable on a
 * laser engine). The pattern repeats every byte, which DeltaPlus encodes as
 * runs: a page of gray 1 mm grid compresses to 0.95 MB instead of 2.1 MB with
 * error diffusion, which overran the 1010 (PJL status 30017).
 */
static void build_screen(void)
{
    double dist[64], angle[64];
    int order[64];

    for (int i = 0; i < 64; i++) {
        double x = i % 8, y = i / 8, best = 1e9;
        for (int ty = -1; ty <= 1; ty++)
            for (int tx = -1; tx <= 1; tx++)
                for (int c = 0; c < 2; c++) {
                    double dx = x - (1.5 + 4 * c + 8 * tx), dy = y - (1.5 + 4 * c + 8 * ty);
                    if (dx * dx + dy * dy < best - 1e-9) {
                        best = dx * dx + dy * dy;
                        angle[i] = atan2(dy, dx);
                    }
                }
        dist[i] = best;
        order[i] = i;
    }
    for (int i = 1; i < 64; i++)                /* insertion sort by (distance, angle) */
        for (int j = i; j > 0; j--) {
            int a = order[j - 1], b = order[j];
            if (dist[a] < dist[b] || (dist[a] == dist[b] && angle[a] <= angle[b]))
                break;
            order[j - 1] = b;
            order[j] = a;
        }
    /* black when k > (rank + 0.5) * 255 / 64, i.e. k * 128 > (2 rank + 1) * 255 */
    for (int r = 0; r < 64; r++)
        screen[order[r] / 8][order[r] % 8] = (2 * r + 1) * 255;
}

/* 8-bit K (0 = white) -> 1-bit packed, MSB first, 1 = black. */
static void halftone_row(const uint8_t *k, uint8_t *out, int w, int y)
{
    if (halftone == HT_SCREEN) {
        const int *thr = screen[y % SCREEN_SIZE];
        for (int x = 0; x < w; x++)
            if (k[x] * 128 > thr[x % SCREEN_SIZE])
                out[x >> 3] |= 0x80 >> (x & 7);
        return;
    }
    if (halftone == HT_THRESHOLD) {
        for (int x = 0; x < w; x++)
            if (k[x] >= 128)
                out[x >> 3] |= 0x80 >> (x & 7);
        return;
    }

    /* Floyd-Steinberg, serpentine, errors scaled by 16. Solid white and
       solid black swallow their error so text edges don't spray dots. */
    int *cur = err_cur + 1, *nxt = err_next + 1;
    int dir = (y & 1) ? -1 : 1;
    int x = dir > 0 ? 0 : w - 1;

    memset(err_next, 0, (size_t) (w + 2) * sizeof(int));
    for (int i = 0; i < w; i++, x += dir) {
        int v = k[x], e;
        if (v == 0 || v == 255) {
            if (v)
                out[x >> 3] |= 0x80 >> (x & 7);
            continue;
        }
        v = v * 16 + cur[x];
        if (v >= 128 * 16) {
            out[x >> 3] |= 0x80 >> (x & 7);
            e = v - 255 * 16;
        } else
            e = v;
        cur[x + dir] += e * 7 / 16;
        nxt[x - dir] += e * 3 / 16;
        nxt[x]       += e * 5 / 16;
        nxt[x + dir] += e / 16;
    }

    int *t = err_cur;
    err_cur = err_next;
    err_next = t;
}

static int print_page(cups_raster_t *ras, const cups_page_header2_t *h, int page)
{
    uint32_t w = h->cupsWidth, height = h->cupsHeight;
    /* Row size in bytes, padded to a multiple of 8. HPLIP passes the pixel
       width here, so its rows are 8x too wide (zeros past w/8): the printer
       copes, but decoding and buffering the empty tail starves it on dense
       pages ("Print Overrun", after which a 1010 can stay stuck until a cold
       reset). Real-width rows print the same and cost the printer 8x less. */
    uint32_t slot = (((w + 7) / 8 + 7) / 8) * 8;
    int invert = h->cupsColorSpace == CUPS_CSPACE_W || h->cupsColorSpace == CUPS_CSPACE_SW;
    uint32_t y, band_row = 0;

    if (h->HWResolution[0] != FR_RES || h->HWResolution[1] != FR_RES) {
        fprintf(stderr, "ERROR: Unsupported resolution %ux%u (need 600x600)\n",
                h->HWResolution[0], h->HWResolution[1]);
        return 0;
    }
    if (h->cupsBitsPerPixel != 8 && h->cupsBitsPerPixel != 1) {
        fprintf(stderr, "ERROR: Unsupported raster: %u bits per pixel\n", h->cupsBitsPerPixel);
        return 0;
    }

    line_buf = realloc(line_buf, h->cupsBytesPerLine);
    band     = realloc(band, (size_t) FR_BAND_HEIGHT * slot);
    comp_buf = realloc(comp_buf, (size_t) 2 * FR_BAND_HEIGHT * slot);
    err_cur  = realloc(err_cur, (w + 2) * sizeof(int));
    err_next = realloc(err_next, (w + 2) * sizeof(int));
    if (!line_buf || !band || !comp_buf || !err_cur || !err_next) {
        fputs("ERROR: Out of memory\n", stderr);
        return 0;
    }
    memset(band, 0, (size_t) FR_BAND_HEIGHT * slot);
    memset(err_cur, 0, (w + 2) * sizeof(int));

    fprintf(stderr, "INFO: Printing page %d\n", page);
    fprintf(stderr, "DEBUG: page %d: %ux%u px, %u bpp, cspace %u, media %ux%u pt, slot %u\n",
            page, w, height, h->cupsBitsPerPixel, h->cupsColorSpace,
            h->PageSize[0], h->PageSize[1], slot);

    put(FRFeedOrientation, sizeof(FRFeedOrientation));
    put_media(h);
    put(FRBeginPage, sizeof(FRBeginPage));

    for (y = 0; y < height && !canceled; y++) {
        uint8_t *row = band + (size_t) band_row * slot;

        if (cupsRasterReadPixels(ras, line_buf, h->cupsBytesPerLine) < h->cupsBytesPerLine)
            break;
        if (invert)
            for (uint32_t i = 0; i < h->cupsBytesPerLine; i++)
                line_buf[i] = ~line_buf[i];

        if (h->cupsBitsPerPixel == 8) {
            halftone_row(line_buf, row, (int) w, (int) y);
        } else {
            memcpy(row, line_buf, (w + 7) / 8);
            if (w & 7)
                row[w >> 3] &= (uint8_t) (0xFFu << (8 - (w & 7)));
        }

        if (++band_row == FR_BAND_HEIGHT) {
            send_band(FR_BAND_HEIGHT, slot, y + 1 - FR_BAND_HEIGHT);
            memset(band, 0, (size_t) FR_BAND_HEIGHT * slot);
            band_row = 0;
        }
    }

    /* Pad the last band with white: the printer only ever sees full
       128-row bands from HPLIP, so stay on that well-trodden path. */
    if (band_row > 0)
        send_band(FR_BAND_HEIGHT, slot, y - band_row);

    put(FREndPage, sizeof(FREndPage));
    fflush(stdout);
    fprintf(stderr, "PAGE: %d %u\n", page, h->NumCopies ? h->NumCopies : 1);
    return 1;
}

int main(int argc, char *argv[])
{
    cups_raster_t *ras;
    cups_page_header2_t header;
    int fd = 0, page = 0, ok = 1;

    if (argc < 6 || argc > 7) {
        fprintf(stderr, "Usage: %s job user title copies options [file]\n", argv[0]);
        return 1;
    }
    if (argc == 7 && (fd = open(argv[6], O_RDONLY)) < 0) {
        perror("ERROR: Unable to open raster file");
        return 1;
    }

    signal(SIGTERM, cancel_job);
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    read_options(argv[5]);
    build_screen();
    snprintf(job_name, sizeof(job_name), "cups-%d", atoi(argv[1]));

    ras = cupsRasterOpen(fd, CUPS_RASTER_READ);
    while (!canceled && cupsRasterReadHeader2(ras, &header)) {
        if (page == 0)
            start_job();
        if (!print_page(ras, &header, ++page)) {
            ok = 0;
            break;
        }
    }
    if (page > 0)
        end_job();
    cupsRasterClose(ras);
    if (fd)
        close(fd);

    if (!ok)
        return 1;
    if (page == 0) {
        fputs("ERROR: No pages found\n", stderr);
        return 1;
    }
    fputs("INFO: Ready to print.\n", stderr);
    return 0;
}
