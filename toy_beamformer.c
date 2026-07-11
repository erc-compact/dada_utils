// SPDX-License-Identifier: GPL-2.0-only
/*
 * toy_beamformer: DADA voltage files (TAFTP order) -> total-intensity
 * SIGPROC filterbank (TF order, 32-bit float).
 *
 * The boresight beam needs no delays, so the tool simply sums the
 * intensity of every polarisation of every antenna per (time, channel)
 * cell (an incoherent/zero-delay sum). With -C the antenna voltages
 * are summed coherently per polarisation before squaring instead.
 *
 * All geometry and observation metadata come from the DADA headers
 * (ORDER TAFTP, NANT, NCHAN, NPOL, INNER_T, FREQ, BW, TSAMP,
 * MJD_START, SAMPLE_CLOCK, SAMPLE_CLOCK_START, SOURCE, RA, DEC).
 * Input files are sorted by SAMPLE_CLOCK_START and must be contiguous.
 * Channels are written in descending frequency order (fch1 = highest,
 * negative foff), the common SIGPROC convention.
 *
 * Output is 32-bit float, or 8-bit unsigned with -b 8: a first pass
 * samples every 16th block to estimate per-channel mean/std, then
 * values are encoded as (I - mean)/std * 8 + 64, clamped to 0..255
 * (SIGPROC has no scale fields, so the scaling is baked in; 1 sigma =
 * 8 levels, ~8 sigma of headroom below the mean and ~24 above).
 *
 *   toy_beamformer -o out.fil [-b 8] [-C] <file.dada ...>
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DADA_HDR_SIZE 4096
#define SIGPROC_MEERKAT_ID 64
// 8-bit encoding: value = (I - mean) / std * QSCALE + QOFFSET
#define QSCALE 8.0f
#define QOFFSET 64.0f
// every QSTRIDE-th block is used for the mean/std estimation pass
#define QSTRIDE 16

typedef struct
{
    char path[4096];
    char source[64];
    char ra[32];
    char dec[32];
    long nant, nchan, npol, inner_t, nbit, ndim;
    double freq, bw, tsamp_us, mjd_start, sample_clock;
    long long sample_clock_start; /**< observation start (constant over files) */
    long long obs_offset;         /**< payload bytes before this file */
    long long file_size;          /**< payload bytes (FILE_SIZE minus the header) */
} dada_hdr;

static int hdr_str(const char *hdr, const char *key, char *out, size_t n)
{
    const char *p = hdr;
    size_t klen = strlen(key);
    while ((p = strstr(p, key)) != NULL)
    {
        // key must start a line and be followed by whitespace
        if ((p == hdr || p[-1] == '\n') && (p[klen] == ' ' || p[klen] == '\t'))
        {
            p += klen;
            while (*p == ' ' || *p == '\t')
                p++;
            size_t i = 0;
            while (i + 1 < n && p[i] && p[i] != '\n' && p[i] != ' ' && p[i] != '\t')
            {
                out[i] = p[i];
                i++;
            }
            out[i] = '\0';
            return 0;
        }
        p += klen;
    }
    return -1;
}

static double hdr_dbl(const char *hdr, const char *key)
{
    char buf[64];
    if (hdr_str(hdr, key, buf, sizeof buf))
    {
        fprintf(stderr, "missing DADA header key %s\n", key);
        exit(EXIT_FAILURE);
    }
    return atof(buf);
}

static int read_dada_hdr(const char *path, dada_hdr *h)
{
    char hdr[DADA_HDR_SIZE + 1] = {0};
    FILE *f = fopen(path, "rb");
    if (f == NULL || fread(hdr, 1, DADA_HDR_SIZE, f) != DADA_HDR_SIZE)
    {
        fprintf(stderr, "cannot read DADA header of %s\n", path);
        return -1;
    }
    fclose(f);
    char order[16] = {0};
    if (hdr_str(hdr, "ORDER", order, sizeof order) || strcmp(order, "TAFTP"))
    {
        fprintf(stderr, "%s: ORDER '%s' is not TAFTP\n", path, order);
        return -1;
    }
    snprintf(h->path, sizeof h->path, "%s", path);
    hdr_str(hdr, "SOURCE", h->source, sizeof h->source);
    hdr_str(hdr, "RA", h->ra, sizeof h->ra);
    hdr_str(hdr, "DEC", h->dec, sizeof h->dec);
    h->nant = (long)hdr_dbl(hdr, "NANT");
    h->nchan = (long)hdr_dbl(hdr, "NCHAN");
    h->npol = (long)hdr_dbl(hdr, "NPOL");
    h->inner_t = (long)hdr_dbl(hdr, "INNER_T");
    h->nbit = (long)hdr_dbl(hdr, "NBIT");
    h->ndim = (long)hdr_dbl(hdr, "NDIM");
    h->freq = hdr_dbl(hdr, "FREQ");
    h->bw = hdr_dbl(hdr, "BW");
    h->tsamp_us = hdr_dbl(hdr, "TSAMP");
    h->mjd_start = hdr_dbl(hdr, "MJD_START");
    h->sample_clock = hdr_dbl(hdr, "SAMPLE_CLOCK");
    h->sample_clock_start = (long long)hdr_dbl(hdr, "SAMPLE_CLOCK_START");
    h->obs_offset = (long long)hdr_dbl(hdr, "OBS_OFFSET");
    h->file_size = (long long)hdr_dbl(hdr, "FILE_SIZE") - DADA_HDR_SIZE;
    if (h->nbit != 8 || h->ndim != 2)
    {
        fprintf(stderr, "%s: expected NBIT 8 / NDIM 2 (complex8)\n", path);
        return -1;
    }
    return 0;
}

static int cmp_hdr_start(const void *a, const void *b)
{
    const dada_hdr *ha = a, *hb = b;
    return (ha->obs_offset > hb->obs_offset) - (ha->obs_offset < hb->obs_offset);
}

/* SIGPROC header primitives */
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

/* "19:09:47.43" -> 190947.43, "-37:44:14.5" -> -374414.5 */
static double sigproc_coord(const char *s)
{
    int sign = 1;
    if (*s == '-')
    {
        sign = -1;
        s++;
    }
    else if (*s == '+')
        s++;
    double d = 0, m = 0, sec = 0;
    sscanf(s, "%lf:%lf:%lf", &d, &m, &sec);
    return sign * (d * 10000.0 + m * 100.0 + sec);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: toy_beamformer -o <out.fil> [-b 8|32] [-C] <file.dada ...>\n"
            "  -o <file>  output SIGPROC filterbank (mandatory)\n"
            "  -b <bits>  output bits: 32 (float, default) or 8 (unsigned,\n"
            "             per-channel rescaled to mean %g, 1 sigma = %g levels)\n"
            "  -C         coherent boresight sum (sum voltages over antennas\n"
            "             per polarisation, then square) instead of the\n"
            "             default incoherent intensity sum\n",
            (double)QOFFSET, (double)QSCALE);
    exit(EXIT_FAILURE);
}

/* geometry and scratch shared by the passes */
static long g_nant, g_nchan, g_npol, g_inner_t;
static bool g_coherent;
static float g_sq[256];
static float *g_acc;

/*! total intensity of one outer-timestamp block -> tf[inner_t][nchan]
 * (channels ascending) */
static void block_intensity(const signed char *block, float *tf)
{
    const long nant = g_nant, nchan = g_nchan, npol = g_npol, inner_t = g_inner_t;
    memset(tf, 0, (size_t)inner_t * (size_t)nchan * sizeof *tf);
    for (long f = 0; f < nchan; f++)
    {
        if (g_coherent)
            memset(g_acc, 0, (size_t)inner_t * (size_t)npol * 2 * sizeof *g_acc);
        for (long a = 0; a < nant; a++)
        {
            // payload: inner_t x npol x (re, im) int8
            const signed char *p = block + (a * nchan + f) * inner_t * npol * 2;
            if (g_coherent)
            {
                for (long t = 0; t < inner_t * npol; t++)
                {
                    g_acc[2 * t] += p[2 * t];
                    g_acc[2 * t + 1] += p[2 * t + 1];
                }
            }
            else
            {
                float *o = &tf[f]; /* stride nchan over t */
                for (long t = 0; t < inner_t; t++)
                {
                    const unsigned char *u = (const unsigned char *)p + t * npol * 2;
                    float s = g_sq[u[0]] + g_sq[u[1]];
                    for (long pl = 1; pl < npol; pl++)
                        s += g_sq[u[2 * pl]] + g_sq[u[2 * pl + 1]];
                    o[t * nchan] += s;
                }
            }
        }
        if (g_coherent)
            for (long t = 0; t < inner_t; t++)
            {
                float s = 0;
                for (long pl = 0; pl < npol; pl++)
                {
                    float re = g_acc[2 * (t * npol + pl)];
                    float im = g_acc[2 * (t * npol + pl) + 1];
                    s += re * re + im * im;
                }
                tf[t * nchan + f] = s;
            }
    }
}

int main(int argc, char *argv[])
{
    const char *out_path = NULL;
    bool coherent = false;
    int nbits = 32;
    int argi = 1;
    for (; argi < argc && argv[argi][0] == '-'; argi++)
    {
        if (!strcmp(argv[argi], "-o") && argi + 1 < argc)
            out_path = argv[++argi];
        else if (!strcmp(argv[argi], "-b") && argi + 1 < argc)
            nbits = atoi(argv[++argi]);
        else if (!strcmp(argv[argi], "-C"))
            coherent = true;
        else
            usage();
    }
    int n_files = argc - argi;
    if (out_path == NULL || n_files < 1 || (nbits != 8 && nbits != 32))
        usage();

    dada_hdr *hdrs = calloc((size_t)n_files, sizeof *hdrs);
    for (int i = 0; i < n_files; i++)
        if (read_dada_hdr(argv[argi + i], &hdrs[i]))
            return EXIT_FAILURE;
    qsort(hdrs, (size_t)n_files, sizeof *hdrs, cmp_hdr_start);

    const dada_hdr *h0 = &hdrs[0];
    const long nant = h0->nant, nchan = h0->nchan, npol = h0->npol, inner_t = h0->inner_t;
    const long long bytes_per_sample = nant * nchan * npol * 2;
    const long long block_bytes = bytes_per_sample * inner_t; /* one outer timestamp */
    const double tsamp = h0->tsamp_us * 1e-6;

    // contiguity check: OBS_OFFSET counts payload bytes since the
    // observation start, which is the same for every file
    for (int i = 1; i < n_files; i++)
    {
        long long expect = hdrs[i - 1].obs_offset + hdrs[i - 1].file_size;
        if (hdrs[i].obs_offset != expect ||
            hdrs[i].sample_clock_start != h0->sample_clock_start)
        {
            fprintf(stderr, "%s does not follow %s contiguously (offset %lld != %lld)\n",
                    hdrs[i].path, hdrs[i - 1].path, hdrs[i].obs_offset, expect);
            return EXIT_FAILURE;
        }
    }

    g_nant = nant;
    g_nchan = nchan;
    g_npol = npol;
    g_inner_t = inner_t;
    g_coherent = coherent;
    g_acc = malloc((size_t)inner_t * (size_t)npol * 2 * sizeof *g_acc);
    for (int v = 0; v < 256; v++)
    {
        signed char c = (signed char)v;
        g_sq[v] = (float)((int)c * (int)c);
    }
    signed char *block = malloc((size_t)block_bytes);
    float *tf = malloc((size_t)inner_t * (size_t)nchan * sizeof *tf);

    // 8-bit: estimate per-channel mean/std from every QSTRIDE-th block
    float *mu = calloc((size_t)nchan, sizeof *mu);
    float *inv_sig = calloc((size_t)nchan, sizeof *inv_sig);
    if (nbits == 8)
    {
        double *s1 = calloc((size_t)nchan, sizeof *s1);
        double *s2 = calloc((size_t)nchan, sizeof *s2);
        long long n = 0;
        for (int i = 0; i < n_files; i++)
        {
            FILE *in = fopen(hdrs[i].path, "rb");
            if (in == NULL)
            {
                fprintf(stderr, "cannot open %s\n", hdrs[i].path);
                return EXIT_FAILURE;
            }
            long long n_blocks = hdrs[i].file_size / block_bytes;
            for (long long b = 0; b < n_blocks; b += QSTRIDE)
            {
                if (fseeko(in, DADA_HDR_SIZE + b * block_bytes, SEEK_SET) ||
                    fread(block, 1, (size_t)block_bytes, in) != (size_t)block_bytes)
                {
                    fprintf(stderr, "short read in %s (block %lld)\n", hdrs[i].path, b);
                    return EXIT_FAILURE;
                }
                block_intensity(block, tf);
                for (long t = 0; t < inner_t; t++)
                    for (long f = 0; f < nchan; f++)
                    {
                        double v = tf[t * nchan + f];
                        s1[f] += v;
                        s2[f] += v * v;
                    }
                n += inner_t;
            }
            fclose(in);
        }
        for (long f = 0; f < nchan; f++)
        {
            double m = s1[f] / (double)n;
            double var = s2[f] / (double)n - m * m;
            double sig = (var > 0) ? sqrt(var) : 1.0;
            mu[f] = (float)m;
            inv_sig[f] = (float)(1.0 / sig);
        }
        fprintf(stderr, "8-bit scaling from %lld sampled spectra per channel\n", n);
        free(s1);
        free(s2);
    }

    FILE *out = fopen(out_path, "wb");
    if (out == NULL)
    {
        fprintf(stderr, "cannot open %s\n", out_path);
        return EXIT_FAILURE;
    }
    const double chan_bw = h0->bw / (double)nchan;
    put_str(out, "HEADER_START");
    put_str(out, "source_name");
    put_str(out, h0->source);
    put_int(out, "telescope_id", SIGPROC_MEERKAT_ID);
    put_int(out, "machine_id", 0);
    put_int(out, "data_type", 1);
    put_dbl(out, "fch1", (h0->freq + h0->bw / 2 - chan_bw / 2) / 1e6);
    put_dbl(out, "foff", -chan_bw / 1e6);
    put_int(out, "nchans", (int32_t)nchan);
    put_int(out, "nbits", nbits);
    // MJD_START is the observation start; advance it if the first given
    // file does not start at offset 0
    put_dbl(out, "tstart",
            h0->mjd_start +
                (double)(h0->obs_offset / bytes_per_sample) * tsamp / 86400.0);
    put_dbl(out, "tsamp", tsamp);
    put_int(out, "nifs", 1);
    put_dbl(out, "src_raj", sigproc_coord(h0->ra));
    put_dbl(out, "src_dej", sigproc_coord(h0->dec));
    put_str(out, "HEADER_END");

    float *row = malloc((size_t)nchan * sizeof *row);
    unsigned char *row8 = malloc((size_t)nchan);

    long long total_samples = 0;
    for (int i = 0; i < n_files; i++)
    {
        FILE *in = fopen(hdrs[i].path, "rb");
        if (in == NULL || fseek(in, DADA_HDR_SIZE, SEEK_SET))
        {
            fprintf(stderr, "cannot open %s\n", hdrs[i].path);
            return EXIT_FAILURE;
        }
        long long n_blocks = hdrs[i].file_size / block_bytes;
        for (long long b = 0; b < n_blocks; b++)
        {
            if (fread(block, 1, (size_t)block_bytes, in) != (size_t)block_bytes)
            {
                fprintf(stderr, "short read in %s (block %lld)\n", hdrs[i].path, b);
                return EXIT_FAILURE;
            }
            block_intensity(block, tf);
            // emit TF rows, channels in descending frequency
            for (long t = 0; t < inner_t; t++)
            {
                if (nbits == 8)
                {
                    for (long f = 0; f < nchan; f++)
                    {
                        long c = nchan - 1 - f;
                        float v =
                            (tf[t * nchan + c] - mu[c]) * inv_sig[c] * QSCALE + QOFFSET;
                        row8[f] = (v <= 0.0f) ? 0 : (v >= 255.0f) ? 255 : (unsigned char)(v + 0.5f);
                    }
                    fwrite(row8, 1, (size_t)nchan, out);
                }
                else
                {
                    for (long f = 0; f < nchan; f++)
                        row[f] = tf[t * nchan + (nchan - 1 - f)];
                    fwrite(row, sizeof *row, (size_t)nchan, out);
                }
            }
            total_samples += inner_t;
        }
        fclose(in);
        fprintf(stderr, "%s done (%lld samples so far)\n", hdrs[i].path, total_samples);
    }
    fclose(out);
    fprintf(stderr, "%s: %lld samples x %ld channels, %d bit, tsamp %.10g s, %s sum\n",
            out_path, total_samples, nchan, nbits, tsamp,
            coherent ? "coherent" : "incoherent");
    free(block);
    free(g_acc);
    free(tf);
    free(row);
    free(row8);
    free(mu);
    free(inv_sig);
    free(hdrs);
    return 0;
}
