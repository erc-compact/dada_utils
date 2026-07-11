// SPDX-License-Identifier: GPL-2.0-only
/*
 * merge_filterbanks: combine per-bridge SIGPROC filterbanks into one
 * wide-band filterbank, zero-filling channels of absent bridges.
 *
 * Every input must share nbits, foff, tsamp, tstart and sample count;
 * each is slotted into the output channel grid by its fch1. The output
 * top frequency defaults to the highest input fch1, i.e. the highest
 * present bridge must be the top of the band (override with -F if it
 * is not); -n sets the total output channels (default 4096).
 *
 *   merge_filterbanks -o out.fil [-n 4096] [-F fch1_mhz] <in.fil ...>
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_IN 256
#define CHUNK_ROWS 16384

typedef struct
{
    char path[4096];
    char source[128];
    int32_t nchans, nbits, telescope_id, machine_id;
    double fch1, foff, tsamp, tstart, src_raj, src_dej;
    long hdr_bytes;
    long long n_rows;
    long slot; /**< first output channel index */
    FILE *f;
} fil_hdr;

static int rd_str(FILE *f, char *out, size_t cap)
{
    int32_t n;
    if (fread(&n, sizeof n, 1, f) != 1 || n <= 0 || (size_t)n >= cap)
        return -1;
    if (fread(out, 1, (size_t)n, f) != (size_t)n)
        return -1;
    out[n] = '\0';
    return 0;
}

static int read_fil_hdr(const char *path, fil_hdr *h)
{
    memset(h, 0, sizeof *h);
    snprintf(h->path, sizeof h->path, "%s", path);
    FILE *f = fopen(path, "rb");
    if (f == NULL)
    {
        fprintf(stderr, "cannot open %s\n", path);
        return -1;
    }
    char key[128];
    if (rd_str(f, key, sizeof key) || strcmp(key, "HEADER_START"))
    {
        fprintf(stderr, "%s: not a SIGPROC filterbank\n", path);
        fclose(f);
        return -1;
    }
    while (rd_str(f, key, sizeof key) == 0 && strcmp(key, "HEADER_END"))
    {
        if (!strcmp(key, "source_name"))
        {
            if (rd_str(f, h->source, sizeof h->source))
                break;
        }
        else if (!strcmp(key, "telescope_id") || !strcmp(key, "machine_id") ||
                 !strcmp(key, "data_type") || !strcmp(key, "nchans") ||
                 !strcmp(key, "nbits") || !strcmp(key, "nifs") ||
                 !strcmp(key, "barycentric") || !strcmp(key, "pulsarcentric"))
        {
            int32_t v;
            if (fread(&v, sizeof v, 1, f) != 1)
                break;
            if (!strcmp(key, "nchans"))
                h->nchans = v;
            else if (!strcmp(key, "nbits"))
                h->nbits = v;
            else if (!strcmp(key, "telescope_id"))
                h->telescope_id = v;
            else if (!strcmp(key, "machine_id"))
                h->machine_id = v;
        }
        else
        {
            double v;
            if (fread(&v, sizeof v, 1, f) != 1)
                break;
            if (!strcmp(key, "fch1"))
                h->fch1 = v;
            else if (!strcmp(key, "foff"))
                h->foff = v;
            else if (!strcmp(key, "tsamp"))
                h->tsamp = v;
            else if (!strcmp(key, "tstart"))
                h->tstart = v;
            else if (!strcmp(key, "src_raj"))
                h->src_raj = v;
            else if (!strcmp(key, "src_dej"))
                h->src_dej = v;
        }
    }
    if (strcmp(key, "HEADER_END") || h->nchans <= 0 || h->nbits <= 0 || h->foff == 0)
    {
        fprintf(stderr, "%s: bad/incomplete header\n", path);
        fclose(f);
        return -1;
    }
    h->hdr_bytes = ftell(f);
    fseeko(f, 0, SEEK_END);
    long long row_bytes = (long long)h->nchans * h->nbits / 8;
    long long data = ftello(f) - h->hdr_bytes;
    h->n_rows = data / row_bytes;
    if (h->n_rows * row_bytes != data)
        fprintf(stderr, "warning: %s has %lld trailing bytes\n", path, data - h->n_rows * row_bytes);
    fseeko(f, h->hdr_bytes, SEEK_SET);
    h->f = f;
    return 0;
}

static void put_str(FILE *f, const char *s)
{
    int32_t n = (int32_t)strlen(s);
    fwrite(&n, sizeof n, 1, f);
    fwrite(s, 1, (size_t)n, f);
}
static void put_int(FILE *f, const char *key, int32_t v)
{
    put_str(f, key);
    fwrite(&v, sizeof v, 1, f);
}
static void put_dbl(FILE *f, const char *key, double v)
{
    put_str(f, key);
    fwrite(&v, sizeof v, 1, f);
}

static void usage(void)
{
    fprintf(stderr, "usage: merge_filterbanks -o <out.fil> [-n <chans>] [-F <fch1 MHz>] "
                    "<in.fil ...>\n");
    exit(EXIT_FAILURE);
}

int main(int argc, char *argv[])
{
    const char *out_path = NULL;
    long n_out = 4096;
    double fch1_out = NAN;
    int argi = 1;
    for (; argi < argc && argv[argi][0] == '-'; argi++)
    {
        if (!strcmp(argv[argi], "-o") && argi + 1 < argc)
            out_path = argv[++argi];
        else if (!strcmp(argv[argi], "-n") && argi + 1 < argc)
            n_out = atol(argv[++argi]);
        else if (!strcmp(argv[argi], "-F") && argi + 1 < argc)
            fch1_out = atof(argv[++argi]);
        else
            usage();
    }
    int n_in = argc - argi;
    if (out_path == NULL || n_in < 1 || n_in > MAX_IN || n_out < 1)
        usage();

    fil_hdr *in = calloc((size_t)n_in, sizeof *in);
    for (int i = 0; i < n_in; i++)
        if (read_fil_hdr(argv[argi + i], &in[i]))
            return EXIT_FAILURE;

    const fil_hdr *h0 = &in[0];
    if (isnan(fch1_out))
    {
        fch1_out = h0->fch1;
        for (int i = 1; i < n_in; i++)
            if (in[i].fch1 > fch1_out)
                fch1_out = in[i].fch1;
    }
    long long n_rows = h0->n_rows;
    for (int i = 0; i < n_in; i++)
    {
        const fil_hdr *h = &in[i];
        if (h->nbits != h0->nbits || fabs(h->foff - h0->foff) > 1e-9 ||
            fabs(h->tsamp - h0->tsamp) > 1e-15 || fabs(h->tstart - h0->tstart) > 1e-9)
        {
            fprintf(stderr, "%s: nbits/foff/tsamp/tstart differ from %s\n", h->path, h0->path);
            return EXIT_FAILURE;
        }
        if (h->n_rows != n_rows)
        {
            fprintf(stderr, "%s: %lld samples, %s has %lld\n", h->path, h->n_rows, h0->path,
                    n_rows);
            return EXIT_FAILURE;
        }
        double slot = (fch1_out - h->fch1) / -h->foff; /* foff < 0 */
        long s = lround(slot);
        if (fabs(slot - s) > 1e-3 || s < 0 || s + h->nchans > n_out)
        {
            fprintf(stderr, "%s: fch1 %.6f does not fit the output grid (slot %.3f)\n",
                    h->path, h->fch1, slot);
            return EXIT_FAILURE;
        }
        in[i].slot = s;
    }
    // overlap check
    char *used = calloc((size_t)n_out, 1);
    for (int i = 0; i < n_in; i++)
        for (long c = in[i].slot; c < in[i].slot + in[i].nchans; c++)
        {
            if (used[c])
            {
                fprintf(stderr, "%s: output channel %ld already covered\n", in[i].path, c);
                return EXIT_FAILURE;
            }
            used[c] = 1;
        }
    long covered = 0;
    for (long c = 0; c < n_out; c++)
        covered += used[c];
    free(used);

    FILE *out = fopen(out_path, "wb");
    if (out == NULL)
    {
        fprintf(stderr, "cannot open %s\n", out_path);
        return EXIT_FAILURE;
    }
    put_str(out, "HEADER_START");
    put_str(out, "source_name");
    put_str(out, h0->source);
    put_int(out, "telescope_id", h0->telescope_id);
    put_int(out, "machine_id", h0->machine_id);
    put_int(out, "data_type", 1);
    put_dbl(out, "fch1", fch1_out);
    put_dbl(out, "foff", h0->foff);
    put_int(out, "nchans", (int32_t)n_out);
    put_int(out, "nbits", h0->nbits);
    put_dbl(out, "tstart", h0->tstart);
    put_dbl(out, "tsamp", h0->tsamp);
    put_int(out, "nifs", 1);
    put_dbl(out, "src_raj", h0->src_raj);
    put_dbl(out, "src_dej", h0->src_dej);
    put_str(out, "HEADER_END");

    const size_t bpc = (size_t)h0->nbits / 8; /* bytes per channel sample */
    const size_t out_row = (size_t)n_out * bpc;
    unsigned char *obuf = calloc(CHUNK_ROWS, out_row); /* zeros = absent bridges */
    unsigned char **ibuf = malloc((size_t)n_in * sizeof *ibuf);
    for (int i = 0; i < n_in; i++)
        ibuf[i] = malloc(CHUNK_ROWS * (size_t)in[i].nchans * bpc);

    for (long long r = 0; r < n_rows; r += CHUNK_ROWS)
    {
        size_t rows = (size_t)((n_rows - r < CHUNK_ROWS) ? (n_rows - r) : CHUNK_ROWS);
        for (int i = 0; i < n_in; i++)
        {
            size_t in_row = (size_t)in[i].nchans * bpc;
            if (fread(ibuf[i], in_row, rows, in[i].f) != rows)
            {
                fprintf(stderr, "short read in %s\n", in[i].path);
                return EXIT_FAILURE;
            }
            for (size_t t = 0; t < rows; t++)
                memcpy(obuf + t * out_row + (size_t)in[i].slot * bpc, ibuf[i] + t * in_row,
                       in_row);
        }
        if (fwrite(obuf, out_row, rows, out) != rows)
        {
            fprintf(stderr, "short write to %s\n", out_path);
            return EXIT_FAILURE;
        }
    }
    fclose(out);
    for (int i = 0; i < n_in; i++)
    {
        fclose(in[i].f);
        free(ibuf[i]);
    }
    fprintf(stderr, "%s: %lld samples x %ld channels (%ld covered by %d inputs, %ld zero), "
                    "fch1 %.6f MHz\n",
            out_path, n_rows, n_out, covered, n_in, n_out - covered, fch1_out);
    free(obuf);
    free(ibuf);
    free(in);
    return 0;
}
