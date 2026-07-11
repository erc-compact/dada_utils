/*
 * =====================================================================================
 *
 *       Filename:  distribute_mpi.c
 *
 *    Description:  reorder MeerKAT SPEAD captures into DADA files.
 *
 *    Reader-parallel MPI rewrite of distribute.c (Henning Fehrmann,
 *    AEI Hannover, GPL v2.0). All ranks must run on one node.
 *
 *    Rank 0 is the writer/coordinator; ranks 1..N-1 are readers (with
 *    a single rank, rank 0 does both). Readers stream their assigned
 *    SPEAD capture files exactly once, in time order, and scatter each
 *    payload into a shared in-memory window of `window_files` DADA
 *    file buffers. Every payload has a unique preallocated position,
 *    so the data path is race free; only the per-timestamp counters
 *    and the duplicate-tracking bitmaps are updated atomically.
 *    Payloads beyond the window go to a per-reader overflow pool and
 *    are drained when their file becomes resident. A full (or
 *    reader-watermark-passed) DADA buffer is gap-filled and written to
 *    disk with large sequential writes only - no sparse files, no
 *    random writes, no disk fragmentation.
 *
 *        Copyright:  GPL v2.0
 *
 * =====================================================================================
 */

#define _GNU_SOURCE
#include "./include/distribute.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <mpi.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define FILEMODE (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)
#define NR_RX_BUF 12
#define CNT_POS 4
#define RX_POS 7
#define FILE_ENDING_LENGTH 4
#define CNT_STR_LEN 4
#define SECONDS_PER_DAY 86400
#define UNIX_EPOCH_MJD 40587.L
// safety margin (in time stamps) subtracted from reader watermarks to
// tolerate locally unsorted packets, cf. FILE_TS_RANGE_LIMIT
#define TS_SORT_SLOP 8

// kept identical to the original code (which uses this literal instead
// of delta_t) so that file names match for the 4k channel mode
#define DADA_FILE_TS_UNIT (32UL * 256UL * 256UL)
#define DADA_FILE_FORMAT "%s/%s_%s_%02d_%lu.dada"

extern bool spead_file_is_compressed(const char *fname);
extern unsigned spead_frequency_channel(const unsigned char *buffer);

typedef enum
{
    SCATTER_OK = 0,
    SCATTER_DUP,
    SCATTER_LATE,
    SCATTER_AHEAD
} scatter_result;

typedef struct
{
    char *path;
    int cnt;
    int rx;
    intmax_t first_ts;  /**< first time stamp covered (for watermarks) */
    intmax_t start_pkt; /**< first packet index inside the time range */
    intmax_t end_pkt;   /**< one past the last packet index */
} spead_file_ref;

/*! one capture file being merge-read; several files of the same rx
 * stream overlap in time (the capture stripes packets over two disks),
 * so a reader always advances the file with the smallest current time
 * stamp instead of reading its files one after the other */
typedef struct
{
    spead_file_descriptor sfd;
    intmax_t next_pkt;
    intmax_t end_pkt;
    int64_t cur_ts; /**< time stamp of the last processed packet */
} open_stream;

/*! maximum simultaneously open capture files per reader; the data needs
 * two per rx stream (inner+outer disk stripe) */
#define MAX_OPEN_FILES 32

typedef struct
{
    size_t n;
    size_t cap;
    unsigned char *buf; /**< packed {pool_pkt, payload} entries */
    int64_t min_ts;
} pool_round;

typedef struct
{
    int64_t ts;
    int32_t feid;
    int32_t freq;
    int32_t frame_offset;
    int32_t pad;
} pool_pkt;

static distribution_parameter dp = {0};
static shared_window sw = {0};
static MPI_Win shm_win;

// global geometry
static int64_t g_start_id = 0;    /**< first time stamp id of the observation */
static int64_t g_end_id = 0;      /**< first time stamp id NOT covered */
static int64_t g_nor = 0;         /**< number of rounds (DADA files) */
static int64_t g_start_round = 0; /**< resume round */
static size_t g_expected_per_ts = 0;
static size_t g_pkt_data_offset = 0;

static char ***file_list = NULL;
static int file_list_hc = 0;
static regex_t tag_regex;

// overflow pool (reader-local)
static pool_round *pool = NULL;
static size_t pool_bytes = 0;
static size_t pool_entry_size = 0;

// upper bound on this reader's watermark from its OTHER pending files
// (merge-read); packets still to come from those files may be older
// than the packet currently being scattered
static int64_t g_wm_clamp = INT64_MAX;

static inline int64_t round_of_ts(int64_t ts) { return (ts - g_start_id) / (int64_t)dp.sizes.ts_per_dada_file; }
static inline int64_t round_start_ts(int64_t r) { return g_start_id + r * (int64_t)dp.sizes.ts_per_dada_file; }
static inline int64_t round_n_ts(int64_t r)
{
    int64_t n = g_end_id - round_start_ts(r);
    return (n > (int64_t)dp.sizes.ts_per_dada_file) ? (int64_t)dp.sizes.ts_per_dada_file : n;
}
static inline int64_t round_end_ts(int64_t r) { return round_start_ts(r) + round_n_ts(r); }

/* ------------------------------------------------------------------ */
/* file list                                                          */
/* ------------------------------------------------------------------ */

static int get_counter(const char fn[])
{
    long int strl = strlen(fn);
    bool compressed = spead_file_is_compressed(fn);
    int jump = CNT_POS + (compressed ? FILE_ENDING_LENGTH : 0);
    char cnt_str[CNT_STR_LEN + 2];
    snprintf(cnt_str, CNT_STR_LEN + 1, "%s", &fn[strl - jump]);
    return atoi(cnt_str);
}

static int get_rxbuffer(const char fn[])
{
    long int strl = strlen(fn);
    bool compressed = spead_file_is_compressed(fn);
    int rx_pos = compressed ? (FILE_ENDING_LENGTH + RX_POS) : RX_POS;
    return atoi(&fn[strl - rx_pos]);
}

static void file_list_alloc(int hc)
{
    if (dp.src_d.max_cnt > hc)
        dp.src_d.max_cnt = hc;
    file_list_hc = hc + 1;
    __MALLOC(file_list, file_list_hc);
    for (int i = 0; i < file_list_hc; i++)
    {
        __MALLOC(file_list[i], NR_RX_BUF);
    }
}

/*! insert one capture file path (already matched against the tag regex) */
static void file_list_insert(const char *path)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    int cnt = get_counter(base);
    int rx_id = get_rxbuffer(base);
    if (rx_id < 0 || rx_id >= NR_RX_BUF)
    {
        logMessage(&dp, warn, "Ignoring %s: rx buffer %d out of range\n", base, rx_id);
        return;
    }
    if (file_list[cnt][rx_id] != NULL)
    {
        logMessage(&dp, error, "Already have a file with rx id %d and cnt %d:\n%s\nvs\n%s\n",
                   rx_id, cnt, file_list[cnt][rx_id], path);
        exit(EXIT_FAILURE);
    }
    file_list[cnt][rx_id] = strdup(path);
    logMessage(&dp, debug, "added file %s to file list\n", path);
}

/*! read one line per capture file from dp.src_d.file_list_path; lines
 * not matching the tag/bridge (or empty/#-comment lines) are ignored,
 * so the raw per-host inventory files can be passed directly */
static void build_file_list_from_list(void)
{
    FILE *f = fopen(dp.src_d.file_list_path, "r");
    if (f == NULL)
    {
        logMessage(&dp, error, "Couldn't open file list %s\n", dp.src_d.file_list_path);
        exit(EXIT_FAILURE);
    }
    char **paths = NULL;
    size_t n_paths = 0, cap = 0;
    char *line = NULL;
    size_t len = 0;
    ssize_t r;
    int hc = 0;
    while ((r = getline(&line, &len, f)) >= 0)
    {
        while (r > 0 && (line[r - 1] == '\n' || line[r - 1] == '\r' || line[r - 1] == ' '))
            line[--r] = '\0';
        if (r == 0 || line[0] == '#')
            continue;
        const char *base = strrchr(line, '/');
        base = base ? base + 1 : line;
        if (regexec(&tag_regex, base, 0, NULL, 0))
            continue;
        if (n_paths == cap)
        {
            cap = cap ? cap * 2 : 64;
            paths = realloc(paths, cap * sizeof(*paths));
        }
        paths[n_paths++] = strdup(line);
        int cnt = get_counter(base);
        if (hc < cnt)
            hc = cnt;
    }
    free(line);
    fclose(f);
    if (n_paths == 0)
    {
        logMessage(&dp, error, "File list %s contains no file matching %s_%02d\n",
                   dp.src_d.file_list_path, dp.src_d.tag, dp.src_d.bridge);
        exit(EXIT_FAILURE);
    }
    file_list_alloc(hc);
    for (size_t i = 0; i < n_paths; i++)
    {
        file_list_insert(paths[i]);
        free(paths[i]);
    }
    free(paths);
    logMessage(&dp, info, "%zu capture files from %s\n", n_paths, dp.src_d.file_list_path);
}

static void build_file_list(void)
{
    char *regex_string = NULL;
    const int reg_string_len = snprintf(NULL, 0, "%s_%02d", dp.src_d.tag, dp.src_d.bridge) + 1;
    __MALLOC(regex_string, reg_string_len);
    snprintf(regex_string, reg_string_len, "%s_%02d", dp.src_d.tag, dp.src_d.bridge);
    if (regcomp(&tag_regex, regex_string, 0))
    {
        logMessage(&dp, error, "Could not compile regex\n");
        exit(EXIT_FAILURE);
    }
    free(regex_string);

    if (dp.src_d.file_list_path != NULL)
    {
        build_file_list_from_list();
        return;
    }

    DIR *dir_p = opendir(dp.src_d.source_dir);
    if (dir_p == NULL)
    {
        logMessage(&dp, error, "Couldn't open directory %s\n", dp.src_d.source_dir);
        exit(EXIT_FAILURE);
    }
    struct dirent *ep;
    int hc = 0;
    while ((ep = readdir(dir_p)) != NULL)
    {
        if (regexec(&tag_regex, ep->d_name, 0, NULL, 0))
            continue;
        int cnt = get_counter(ep->d_name);
        if (hc < cnt)
            hc = cnt;
    }
    file_list_alloc(hc);
    rewinddir(dir_p);
    while ((ep = readdir(dir_p)) != NULL)
    {
        if (regexec(&tag_regex, ep->d_name, 0, NULL, 0))
            continue;
        const int len = snprintf(NULL, 0, "%s/%s", dp.src_d.source_dir, ep->d_name) + 1;
        char *path = NULL;
        __MALLOC(path, len);
        snprintf(path, len, "%s/%s", dp.src_d.source_dir, ep->d_name);
        file_list_insert(path);
        free(path);
    }
    closedir(dir_p);
}

static unsigned get_frequency_channel(void)
{
    unsigned char *aux_buffer = NULL;
    __MALLOC(aux_buffer, dp.sizes.spead_pkt_size);
    const char *first_file = NULL;
    for (int cnt = dp.src_d.min_cnt; cnt < file_list_hc && first_file == NULL; cnt++)
        for (int rx = 0; rx < NR_RX_BUF && first_file == NULL; rx++)
            if (file_list[cnt][rx] != NULL)
                first_file = file_list[cnt][rx];
    if (first_file == NULL)
    {
        logMessage(&dp, error, "No capture file found for any cnt/rx buffer\n");
        exit(EXIT_FAILURE);
    }
    spead_file_descriptor sfd = spead_open(&dp, first_file);
    if (sfd.size == 0)
    {
        spead_close(&dp, &sfd);
        free(aux_buffer);
        return UINT_MAX;
    }
    spead_file_read(&dp, &sfd, 0, dp.sizes.spead_hdr_size, aux_buffer);
    spead_close(&dp, &sfd);
    unsigned frequency_channel = spead_frequency_channel(aux_buffer);
    free(aux_buffer);
    // first frequency channel of this bridge: 64 bridges, channels come
    // in steps of 64
    frequency_channel /= 64;
    frequency_channel *= 64;
    return frequency_channel;
}

static intmax_t get_start_time_id(void)
{
    intmax_t max_first_time_id = -1;
    unsigned char *aux_buffer = NULL;
    __MALLOC(aux_buffer, dp.sizes.spead_pkt_size);
    for (int rx = 0; rx < NR_RX_BUF; rx++)
    {
        if (file_list[0][rx] == NULL)
        {
            logMessage(&dp, warn, "rx buffer %d has no file with counter 0\n", rx);
            continue;
        }
        spead_file_descriptor sfd = spead_open(&dp, file_list[0][rx]);
        if (sfd.size == 0)
        {
            spead_close(&dp, &sfd);
            continue;
        }
        spead_file_read(&dp, &sfd, 0, dp.sizes.spead_hdr_size, aux_buffer);
        spead_close(&dp, &sfd);
        spead_header_data sph = get_spead_header(&dp, aux_buffer);
        if (max_first_time_id < sph.ts)
            max_first_time_id = sph.ts;
    }
    free(aux_buffer);
    return max_first_time_id;
}

static intmax_t get_end_time_id(void)
{
    intmax_t min_last_time_id = INTMAX_MAX;
    for (int rx = 0; rx < NR_RX_BUF; rx++)
    {
        int cnt;
        for (cnt = dp.src_d.max_cnt; cnt > 0; cnt--)
        {
            if (file_list[cnt][rx] != NULL)
                break;
        }
        if (file_list[cnt][rx] == NULL)
            continue;
        spead_file_descriptor sfd = spead_open(&dp, file_list[cnt][rx]);
        if (sfd.size == 0)
        {
            spead_close(&dp, &sfd);
            continue;
        }
        intmax_t ts_min_id = 0;
        intmax_t ts_max_id = 0;
        get_files_time_stamp_range(&dp, &sfd, &ts_min_id, &ts_max_id);
        spead_close(&dp, &sfd);
        if (min_last_time_id > ts_max_id)
            min_last_time_id = ts_max_id;
    }
    return min_last_time_id;
}

/* ------------------------------------------------------------------ */
/* shared window                                                      */
/* ------------------------------------------------------------------ */

static void shared_window_attach(void)
{
    const size_t N = dp.sizes.window_files;
    const size_t ts_per = dp.sizes.ts_per_dada_file;
    const size_t align = 4096;

    size_t off = 0;
    size_t off_hdr = off;
    off += (sizeof(shared_header) + 63) & ~63UL;
    size_t off_round = off;
    off += N * sizeof(_Atomic int64_t);
    size_t off_complete = off;
    off += N * sizeof(_Atomic uint64_t);
    size_t off_ts_cnt = off;
    off += N * ts_per * sizeof(_Atomic uint32_t);
    size_t off_tracking = off;
    off += N * ts_per * dp.sizes.frames_per_ts * sizeof(_Atomic uint16_t);
    off = (off + align - 1) & ~(align - 1);
    size_t off_data = off;
    off += N * ts_per * dp.sizes.ts_size;
    size_t total = off;

    if (dp.mpi_rank == 0)
        logMessage(&dp, info, "shared window: %zu buffers x %zu MB (total %zu MB)\n", N,
                   ts_per * dp.sizes.ts_size / 1024 / 1024, total / 1024 / 1024);

    char *base = NULL;
    MPI_Aint winsize = (dp.mpi_rank == 0) ? (MPI_Aint)total : 0;
    if (MPI_Win_allocate_shared(winsize, 1, MPI_INFO_NULL, MPI_COMM_WORLD, &base, &shm_win) !=
        MPI_SUCCESS)
    {
        logMessage(&dp, error, "MPI_Win_allocate_shared of %zu MB failed\n", total / 1024 / 1024);
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    if (dp.mpi_rank != 0)
    {
        MPI_Aint sz;
        int disp;
        MPI_Win_shared_query(shm_win, 0, &sz, &disp, &base);
    }
    sw.hdr = (shared_header *)(base + off_hdr);
    sw.slot_round = (_Atomic int64_t *)(base + off_round);
    sw.slot_complete = (_Atomic uint64_t *)(base + off_complete);
    sw.ts_cnt = (_Atomic uint32_t *)(base + off_ts_cnt);
    sw.tracking = (_Atomic uint16_t *)(base + off_tracking);
    sw.data = (unsigned char *)(base + off_data);

    if (dp.mpi_rank == 0)
    {
        memset(base, 0, off_data); // metadata only; slot data needs no zeroing
        atomic_store(&sw.hdr->window_start, g_start_round);
        for (size_t s = 0; s < N; s++)
            atomic_store(&sw.slot_round[s], -1);
        for (int64_t r = g_start_round; r < g_nor && r < g_start_round + (int64_t)N; r++)
            atomic_store(&sw.slot_round[r % (int64_t)N], r);
        for (int i = 0; i < MAX_READERS; i++)
            atomic_store(&sw.hdr->watermark[i], INT64_MIN);
    }
    MPI_Barrier(MPI_COMM_WORLD);
}

/* ------------------------------------------------------------------ */
/* scatter                                                            */
/* ------------------------------------------------------------------ */

static scatter_result scatter_payload(const spead_header_data *sph, const unsigned char *payload)
{
    const size_t N = dp.sizes.window_files;
    const size_t ts_per = dp.sizes.ts_per_dada_file;
    int64_t round = round_of_ts(sph->ts);
    int64_t ws = atomic_load_explicit(&sw.hdr->window_start, memory_order_acquire);
    if (round < ws)
        return SCATTER_LATE;
    if (round >= ws + (int64_t)N)
        return SCATTER_AHEAD;
    size_t slot = (size_t)(round % (int64_t)N);
    if (atomic_load_explicit(&sw.slot_round[slot], memory_order_acquire) != round)
        return SCATTER_AHEAD; // writer is still recycling this slot

    size_t ts_idx = (size_t)((sph->ts - g_start_id) % (int64_t)ts_per);
    size_t fr = (size_t)sph->feid * dp.sizes.n_frames_per_feng + (size_t)sph->freq;
    uint16_t bit = (uint16_t)(1u << sph->frame_offset);
    _Atomic uint16_t *track = &sw.tracking[(slot * ts_per + ts_idx) * dp.sizes.frames_per_ts + fr];
    uint16_t old = atomic_fetch_or_explicit(track, bit, memory_order_acq_rel);
    if (old & bit)
        return SCATTER_DUP;

    memcpy(&sw.data[(slot * ts_per + ts_idx) * dp.sizes.ts_size +
                    (size_t)sph->feid * dp.sizes.feng_size + (size_t)sph->freq * dp.sizes.frame_size +
                    (size_t)sph->frame_offset * dp.sizes.spead_payload_size],
           payload, dp.sizes.spead_payload_size);
    uint32_t c = atomic_fetch_add_explicit(&sw.ts_cnt[slot * ts_per + ts_idx], 1,
                                           memory_order_acq_rel) +
                 1;
    if (c == g_expected_per_ts)
        atomic_fetch_add_explicit(&sw.slot_complete[slot], 1, memory_order_acq_rel);
    return SCATTER_OK;
}

/* ------------------------------------------------------------------ */
/* overflow pool                                                      */
/* ------------------------------------------------------------------ */

static void pool_init(void)
{
    __MALLOC(pool, g_nor);
    for (int64_t r = 0; r < g_nor; r++)
        pool[r].min_ts = INT64_MAX;
    pool_entry_size = sizeof(pool_pkt) + dp.sizes.spead_payload_size;
}

static int64_t pool_min_ts(void)
{
    int64_t m = INT64_MAX;
    for (int64_t r = 0; r < g_nor; r++)
        if (pool[r].n > 0 && pool[r].min_ts < m)
            m = pool[r].min_ts;
    return m;
}

static void pool_add(const spead_header_data *sph, const unsigned char *payload)
{
    int64_t r = round_of_ts(sph->ts);
    pool_round *p = &pool[r];
    if (p->n * pool_entry_size == p->cap)
    {
        p->cap = p->cap ? p->cap * 2 : 64 * pool_entry_size;
        p->buf = realloc(p->buf, p->cap);
        if (p->buf == NULL)
        {
            logMessage(&dp, error, "overflow pool allocation failed\n");
            MPI_Abort(MPI_COMM_WORLD, 1);
        }
    }
    pool_pkt *pkt = (pool_pkt *)(p->buf + p->n * pool_entry_size);
    pkt->ts = sph->ts;
    pkt->feid = sph->feid;
    pkt->freq = sph->freq;
    pkt->frame_offset = sph->frame_offset;
    memcpy((unsigned char *)pkt + sizeof(pool_pkt), payload, dp.sizes.spead_payload_size);
    p->n++;
    if (sph->ts < p->min_ts)
        p->min_ts = sph->ts;
    pool_bytes += pool_entry_size;
    atomic_fetch_add_explicit(&sw.hdr->pooled_payloads, 1, memory_order_relaxed);
}

/*! drain pool entries whose round is now resident; returns entries drained */
static size_t pool_drain(void)
{
    if (pool_bytes == 0)
        return 0;
    const size_t N = dp.sizes.window_files;
    int64_t ws = atomic_load_explicit(&sw.hdr->window_start, memory_order_acquire);
    size_t drained = 0;
    for (int64_t r = ws; r < ws + (int64_t)N && r < g_nor; r++)
    {
        pool_round *p = &pool[r];
        if (p->n == 0)
            continue;
        if (atomic_load_explicit(&sw.slot_round[r % (int64_t)N], memory_order_acquire) != r)
            continue;
        for (size_t i = 0; i < p->n; i++)
        {
            pool_pkt *pkt = (pool_pkt *)(p->buf + i * pool_entry_size);
            spead_header_data sph = {pkt->ts, pkt->frame_offset, pkt->feid, pkt->freq};
            scatter_result res = scatter_payload(&sph, (unsigned char *)pkt + sizeof(pool_pkt));
            if (res == SCATTER_OK)
                atomic_fetch_add_explicit(&sw.hdr->accepted_payloads, 1, memory_order_relaxed);
            else if (res == SCATTER_DUP)
                atomic_fetch_add_explicit(&sw.hdr->dup_payloads, 1, memory_order_relaxed);
            else if (res == SCATTER_LATE)
                atomic_fetch_add_explicit(&sw.hdr->late_payloads, 1, memory_order_relaxed);
            // SCATTER_AHEAD cannot happen: the slot check above passed
        }
        pool_bytes -= p->n * pool_entry_size;
        drained += p->n;
        p->n = 0;
        p->min_ts = INT64_MAX;
        free(p->buf);
        p->buf = NULL;
        p->cap = 0;
    }
    return drained;
}

/* ------------------------------------------------------------------ */
/* writer: DADA header, gap fill, flush                               */
/* ------------------------------------------------------------------ */

static void create_dada_header(char *hdr, int64_t r, int64_t n_ts)
{
    // Field values and formatting are kept identical to the original
    // create_dada_header() (for i = 0, n_dada_files = 1) so that the
    // output is byte-compatible - except FILE_NUMBER, which the
    // original left at 0 for every file and now counts the files.
    memset(hdr, 0, dp.sizes.dada_hdr_size);
    const double sample_clock = (double)dp.mk_obs.bandwidth * 2;
    const long double ts_in_s =
        ((long double)dp.src_d.first_start_timestamp / (long double)sample_clock);
    const long double utc_start = (long double)dp.mk_obs.synctime + ts_in_s;
    const long double mjd_start = (utc_start / SECONDS_PER_DAY + UNIX_EPOCH_MJD);
    const double f0 = dp.mk_obs.cfreq - dp.mk_obs.bandwidth / 2.0;
    const double channel_width = dp.mk_obs.bandwidth / dp.mk_obs.channel_mode;
    const double file_freq = f0 + (dp.src_d.frequency_channel + dp.sizes.n_chan / 2) * channel_width;
    const size_t file_size = dp.sizes.dada_hdr_size + (size_t)n_ts * dp.sizes.ts_size;
    // OBS_OFFSET accumulates full rounds (only the last round can be short)
    const size_t obs_offset = (size_t)(r - 0) * dp.sizes.ts_per_dada_file * dp.sizes.ts_size;

    FILE *dh = fmemopen(hdr, dp.sizes.dada_hdr_size, "w");
    fprintf(dh, "HEADER       DADA\n");
    fprintf(dh, "HDR_VERSION  1.0\n");
    fprintf(dh, "HDR_SIZE     4096\n");
    fprintf(dh, "DADA_VERSION 1.0\n\n");
    fprintf(dh, "# DADA parameters\n");
    fprintf(dh, "OBS_ID       %s\n\n", dp.mk_obs.obs_id);
    fprintf(dh, "FILE_SIZE    %zu\n", file_size);
    fprintf(dh, "FILE_NUMBER  %lu\n\n", (unsigned long)r);
    fprintf(dh, "# time of the rising edge of the first time sample\n");
    fprintf(dh, "UTC_START    %.9Lf\n", utc_start);
    fprintf(dh, "MJD_START    %.14Lf\n\n", mjd_start);
    fprintf(dh, "OBS_OFFSET   %zu\n", obs_offset);
    fprintf(dh, "OBS_OVERLAP  0\n\n");
    fprintf(dh, "SOURCE       %s\n", dp.mk_obs.source);
    fprintf(dh, "RA           %s\n", dp.mk_obs.ra);
    fprintf(dh, "DEC          %s\n", dp.mk_obs.dec);
    fprintf(dh, "TELESCOPE    MeerKAT\n");
    fprintf(dh, "INSTRUMENT   CBF-Feng\n");
    fprintf(dh, "RECEIVER     %s\n", dp.mk_obs.receiver);
    fprintf(dh, "FREQ         %lf\n", file_freq);
    fprintf(dh, "BW           %lf\n", channel_width * dp.sizes.n_chan);
    fprintf(dh, "TSAMP        %4.10f\n\n",
            1e6 * (double)dp.mk_obs.channel_mode / (double)dp.mk_obs.bandwidth);
    fprintf(dh, "BYTES_PER_SECOND %lf\n\n", 4 * dp.mk_obs.bandwidth);
    fprintf(dh, "NBIT         8\n");
    fprintf(dh, "NDIM         2\n");
    fprintf(dh, "NPOL         2\n");
    fprintf(dh, "NCHAN        %zu\n", dp.sizes.n_chan);
    fprintf(dh, "NANT         %zu\n", dp.sizes.n_feng);
    fprintf(dh, "ORDER        TAFTP\n");
    fprintf(dh, "INNER_T      256\n\n");
    fprintf(dh, "#MeerKAT specifics\n");
    fprintf(dh, "SYNC_TIME    %lf\n", dp.mk_obs.synctime);
    fprintf(dh, "SAMPLE_CLOCK %lf\n", 2 * dp.mk_obs.bandwidth);
    fprintf(dh, "SAMPLE_CLOCK_START %ju\n", dp.src_d.first_start_timestamp);
    fprintf(dh, "CHAN0_IDX    %d\n", dp.src_d.frequency_channel);
    fprintf(dh, "OBS_FREQ     %lf\n", dp.mk_obs.cfreq);
    fprintf(dh, "OBS_BW       %lf\n", dp.mk_obs.bandwidth);
    fprintf(dh, "OBS_NCHAN    %d\n", dp.mk_obs.channel_mode);
    fclose(dh);
}

/* splitmix64: small deterministic PRNG for the gap fill policies */
static inline uint64_t splitmix64(uint64_t *state)
{
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static inline bool payload_present(size_t slot, int64_t t, size_t fr, size_t ho)
{
    return (atomic_load_explicit(
                &sw.tracking[(slot * dp.sizes.ts_per_dada_file + (size_t)t) * dp.sizes.frames_per_ts +
                             fr],
                memory_order_acquire) >>
            ho) &
           1;
}

/*! nearest time stamp in the buffer holding (fr, ho); -1 if none */
static int64_t nearest_donor(size_t slot, int64_t t, size_t fr, size_t ho, int64_t n_ts)
{
    for (int64_t d = 1; d < n_ts; d++)
    {
        if (t - d >= 0 && payload_present(slot, t - d, fr, ho))
            return t - d;
        if (t + d < n_ts && payload_present(slot, t + d, fr, ho))
            return t + d;
    }
    return -1;
}

/*! donor at a randomized, exponentially expanding distance - the same
 *  search the original code used, but driven by a PRNG seeded from the
 *  payload position, so runs are reproducible. Falls back to the
 *  nearest donor if the randomized search finds nothing. */
static int64_t random_donor(
    size_t slot, int64_t t, size_t fr, size_t ho, int64_t n_ts, uint64_t *rng)
{
    for (int de = 1; de < 16; de++)
    {
        int64_t dist = (int64_t)1 << de;
        for (int attempt = 0; attempt < de; attempt++)
        {
            int64_t pos = dist + (int64_t)(splitmix64(rng) % (uint64_t)dist);
            if (t - pos >= 0 && payload_present(slot, t - pos, fr, ho))
                return t - pos;
            if (t + pos < n_ts && payload_present(slot, t + pos, fr, ho))
                return t + pos;
        }
    }
    return nearest_donor(slot, t, fr, ho, n_ts);
}

/* payload layout: 256 time samples x (2 pol x complex8) = 256 x 4 bytes */
#define SAMPLES_PER_PAYLOAD 256
#define BYTES_PER_SAMPLE 4

/*! copy a donor payload with its time samples permuted (Fisher-Yates,
 *  seeded): preserves the amplitude distribution and power exactly but
 *  repeats no block, so heavy gap filling adds no periodic signal. */
static void copy_payload_permuted(unsigned char *dst, const unsigned char *src, uint64_t *rng)
{
    uint16_t perm[SAMPLES_PER_PAYLOAD];
    for (int i = 0; i < SAMPLES_PER_PAYLOAD; i++)
        perm[i] = (uint16_t)i;
    for (int i = SAMPLES_PER_PAYLOAD - 1; i > 0; i--)
    {
        int j = (int)(splitmix64(rng) % (uint64_t)(i + 1));
        uint16_t tmp = perm[i];
        perm[i] = perm[j];
        perm[j] = tmp;
    }
    for (int i = 0; i < SAMPLES_PER_PAYLOAD; i++)
        memcpy(dst + i * BYTES_PER_SAMPLE, src + perm[i] * BYTES_PER_SAMPLE, BYTES_PER_SAMPLE);
}

/*! deterministic gap fill of missing payloads according to
 *  dp.dst_d.gap_policy (see gap_fill_policy). */
static void gap_fill(size_t slot, int64_t r, int64_t n_ts)
{
    const size_t ts_per = dp.sizes.ts_per_dada_file;
    size_t filled = 0;
    size_t zeroed = 0;
    for (int64_t t = 0; t < n_ts; t++)
    {
        if (atomic_load_explicit(&sw.ts_cnt[slot * ts_per + t], memory_order_acquire) ==
            g_expected_per_ts)
            continue;
        for (size_t fr = 0; fr < dp.sizes.frames_per_ts; fr++)
        {
            uint16_t have =
                atomic_load_explicit(&sw.tracking[(slot * ts_per + t) * dp.sizes.frames_per_ts + fr],
                                     memory_order_acquire);
            uint16_t full = (uint16_t)((dp.sizes.payloads_per_frame >= 16)
                                           ? 0xFFFF
                                           : ((1u << dp.sizes.payloads_per_frame) - 1));
            if (have == full)
                continue;
            for (size_t ho = 0; ho < dp.sizes.payloads_per_frame; ho++)
            {
                if (have & (1u << ho))
                    continue;
                // PRNG seeded by the global payload position: identical
                // fills for identical inputs, on any rank layout
                uint64_t rng = (uint64_t)(round_start_ts(r) + t) * 0x100000000ULL +
                               (uint64_t)(fr * 16 + ho);
                int64_t donor;
                if (dp.dst_d.gap_policy == GAP_RANDOM)
                    donor = random_donor(slot, t, fr, ho, n_ts, &rng);
                else
                    donor = nearest_donor(slot, t, fr, ho, n_ts);

                size_t offset = fr * dp.sizes.frame_size + ho * dp.sizes.spead_payload_size;
                unsigned char *dst = &sw.data[(slot * ts_per + (size_t)t) * dp.sizes.ts_size + offset];
                if (donor >= 0)
                {
                    const unsigned char *src =
                        &sw.data[(slot * ts_per + (size_t)donor) * dp.sizes.ts_size + offset];
                    if (dp.dst_d.gap_policy == GAP_PSEUDO_NOISE)
                        copy_payload_permuted(dst, src, &rng);
                    else
                        memcpy(dst, src, dp.sizes.spead_payload_size);
                    filled++;
                }
                else
                {
                    // no donor in the whole file (dead stream): zero fill
                    // as a last resort instead of aborting like the
                    // original code
                    memset(dst, 0, dp.sizes.spead_payload_size);
                    zeroed++;
                }
            }
        }
    }
    atomic_fetch_add_explicit(&sw.hdr->filled_payloads, filled, memory_order_relaxed);
    atomic_fetch_add_explicit(&sw.hdr->zero_payloads, zeroed, memory_order_relaxed);
    if (filled || zeroed)
        logMessage(&dp, info, "gap fill: %zu payloads copied from neighbours, %zu zero-filled\n",
                   filled, zeroed);
}

static void update_checkpoint_file(int64_t round)
{
    if (dp.dst_d.checkpoint_file == NULL || dp.dst_d.dryrun)
        return;
    FILE *f = fopen(dp.dst_d.checkpoint_file, "w");
    if (f == NULL)
    {
        logMessage(&dp, warn, "Couldn't open the checkpoint file %s for updating\n",
                   dp.dst_d.checkpoint_file);
        return;
    }
    fprintf(f, "%ld\n", (long)round);
    fclose(f);
}

static int64_t get_start_round(void)
{
    if (dp.dst_d.dryrun || dp.dst_d.checkpoint_file == NULL)
        return 0;
    FILE *f = fopen(dp.dst_d.checkpoint_file, "r");
    if (f == NULL)
    {
        update_checkpoint_file(0);
        return 0;
    }
    long round = 0;
    if (fscanf(f, "%ld", &round) < 1)
    {
        logMessage(&dp, warn, "Couldn't read checkpoint from %s: %s\n", dp.dst_d.checkpoint_file,
                   strerror(errno));
        fclose(f);
        return 0;
    }
    fclose(f);
    if (round > 0)
        logMessage(&dp, info, "Found checkpoint, start in round %ld\n", round);
    return round;
}

static char *dada_file_name(int64_t r)
{
    char *dada_file = NULL;
    const unsigned long file_ts = (unsigned long)(round_start_ts(r) * (intmax_t)DADA_FILE_TS_UNIT);
    const int len = snprintf(NULL, 0, DADA_FILE_FORMAT, dp.dst_d.dest_dir, dp.dst_d.tag,
                             dp.dst_d.date, dp.src_d.bridge, file_ts) +
                    1;
    __MALLOC(dada_file, len);
    snprintf(dada_file, len, DADA_FILE_FORMAT, dp.dst_d.dest_dir, dp.dst_d.tag, dp.dst_d.date,
             dp.src_d.bridge, file_ts);
    return dada_file;
}

/*! dump the tracking bitmaps (before gap fill) as <dada>.mask:
 *  n_ts x frames_per_ts little-endian uint16 words; bit h of word
 *  (feid * n_frames_per_feng + freq) marks a payload that was really
 *  received. Lets validation distinguish data from invented filler. */
static void write_mask(size_t slot, int64_t r, int64_t n_ts)
{
    if (!dp.dst_d.write_mask || dp.dst_d.dryrun)
        return;
    char *dada_file = dada_file_name(r);
    char *mask_file = NULL;
    const int len = snprintf(NULL, 0, "%s.mask", dada_file) + 1;
    __MALLOC(mask_file, len);
    snprintf(mask_file, len, "%s.mask", dada_file);
    FILE *f = fopen(mask_file, "w");
    if (f == NULL)
    {
        logMessage(&dp, warn, "Couldn't write mask file %s\n", mask_file);
    }
    else
    {
        const size_t ts_per = dp.sizes.ts_per_dada_file;
        fwrite((const void *)&sw.tracking[slot * ts_per * dp.sizes.frames_per_ts],
               sizeof(uint16_t), (size_t)n_ts * dp.sizes.frames_per_ts, f);
        fclose(f);
    }
    free(mask_file);
    free(dada_file);
}

static void flush_round(size_t slot, int64_t r, int64_t n_ts)
{
    char *dada_file = dada_file_name(r);

    if (dp.dst_d.dryrun)
    {
        logMessage(&dp, info, "Dry run. Would write %s (%ld time stamps)\n", dada_file, n_ts);
        free(dada_file);
        return;
    }

    char *tmp_file = NULL;
    const int tmp_len = snprintf(NULL, 0, "%s.part", dada_file) + 1;
    __MALLOC(tmp_file, tmp_len);
    snprintf(tmp_file, tmp_len, "%s.part", dada_file);

    char *hdr = NULL;
    __MALLOC(hdr, dp.sizes.dada_hdr_size);
    create_dada_header(hdr, r, n_ts);

    int fd = open(tmp_file, O_WRONLY | O_CREAT | O_TRUNC, FILEMODE);
    if (fd < 0)
    {
        logMessage(&dp, error, "Couldn't create %s: %s\n", tmp_file, strerror(errno));
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    size_t data_size = (size_t)n_ts * dp.sizes.ts_size;
    // reserve the extent upfront: together with the purely sequential
    // writes below this keeps the file unfragmented
    (void)posix_fallocate(fd, 0, (off_t)(dp.sizes.dada_hdr_size + data_size));

    ssize_t res = write(fd, hdr, dp.sizes.dada_hdr_size);
    if (res != (ssize_t)dp.sizes.dada_hdr_size)
    {
        logMessage(&dp, error, "Couldn't write DADA header to %s: %s\n", tmp_file, strerror(errno));
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    unsigned char *src = &sw.data[slot * dp.sizes.ts_per_dada_file * dp.sizes.ts_size];
    for (size_t pos = 0; pos < data_size; pos += dp.sizes.write_chunk)
    {
        size_t n = (data_size - pos > dp.sizes.write_chunk) ? dp.sizes.write_chunk
                                                            : (data_size - pos);
        size_t done = 0;
        while (done < n)
        {
            ssize_t w = write(fd, src + pos + done, n - done);
            if (w < 0)
            {
                logMessage(&dp, error, "write() to %s failed: %s\n", tmp_file, strerror(errno));
                MPI_Abort(MPI_COMM_WORLD, 1);
            }
            done += (size_t)w;
        }
        atomic_fetch_add_explicit(&sw.hdr->written_bytes, n, memory_order_relaxed);
    }
    free(hdr);
    close(fd);
    if (rename(tmp_file, dada_file) != 0)
    {
        logMessage(&dp, error, "rename %s -> %s failed: %s\n", tmp_file, dada_file,
                   strerror(errno));
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    logMessage(&dp, info, "wrote %s (%ld time stamps)\n", dada_file, n_ts);
    free(tmp_file);
    free(dada_file);
}

static int64_t global_watermark(void)
{
    int n_readers = (dp.mpi_size > 1) ? dp.mpi_size - 1 : 1;
    int64_t gw = INT64_MAX;
    for (int i = 0; i < n_readers; i++)
    {
        int64_t w = atomic_load_explicit(&sw.hdr->watermark[i], memory_order_acquire);
        if (w < gw)
            gw = w;
    }
    return gw;
}

static void progress_update(bool final);

/*! flush the oldest resident round if it is ready; returns true if it flushed */
static bool writer_try_flush(void)
{
    int64_t ws = atomic_load_explicit(&sw.hdr->window_start, memory_order_acquire);
    if (ws >= g_nor)
        return false;
    size_t slot = (size_t)(ws % (int64_t)dp.sizes.window_files);
    int64_t n_ts = round_n_ts(ws);
    bool complete =
        (int64_t)atomic_load_explicit(&sw.slot_complete[slot], memory_order_acquire) == n_ts;
    if (!complete && global_watermark() < round_end_ts(ws) + TS_SORT_SLOP)
        return false;

    write_mask(slot, ws, n_ts);
    if (!complete)
        gap_fill(slot, ws, n_ts);
    flush_round(slot, ws, n_ts);

    // recycle the slot for round ws + N before making it visible
    int64_t next = ws + (int64_t)dp.sizes.window_files;
    atomic_store_explicit(&sw.slot_round[slot], -1, memory_order_release);
    const size_t ts_per = dp.sizes.ts_per_dada_file;
    for (size_t t = 0; t < ts_per; t++)
        atomic_store_explicit(&sw.ts_cnt[slot * ts_per + t], 0, memory_order_relaxed);
    memset((void *)&sw.tracking[slot * ts_per * dp.sizes.frames_per_ts], 0,
           ts_per * dp.sizes.frames_per_ts * sizeof(uint16_t));
    atomic_store_explicit(&sw.slot_complete[slot], 0, memory_order_release);
    if (next < g_nor)
        atomic_store_explicit(&sw.slot_round[slot], next, memory_order_release);

    atomic_store_explicit(&sw.hdr->window_start, ws + 1, memory_order_release);
    atomic_fetch_add_explicit(&sw.hdr->rounds_flushed, 1, memory_order_release);
    update_checkpoint_file(ws + 1);
    progress_update(false);
    return true;
}

/* ------------------------------------------------------------------ */
/* progress display                                                   */
/* ------------------------------------------------------------------ */

static struct timespec prog_last = {0};
static size_t prog_read_old = 0;
static size_t prog_written_old = 0;

static void progress_update(bool final)
{
    if (!dp.out.progress || dp.mpi_rank != 0)
        return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double dt = (now.tv_sec - prog_last.tv_sec) + (now.tv_nsec - prog_last.tv_nsec) * 1e-9;
    bool tty = isatty(fileno(stderr));
    double interval = tty ? 0.5 : 10.0;
    if (!final && dt < interval)
        return;

    size_t rb = atomic_load(&sw.hdr->read_bytes);
    size_t wb = atomic_load(&sw.hdr->written_bytes);
    int64_t done = atomic_load(&sw.hdr->rounds_flushed);
    int64_t todo = g_nor - g_start_round;
    double rrate = (dt > 0) ? (double)(rb - prog_read_old) / dt / 1e6 : 0;
    double wrate = (dt > 0) ? (double)(wb - prog_written_old) / dt / 1e6 : 0;
    prog_read_old = rb;
    prog_written_old = wb;
    prog_last = now;

    int barlen = 30;
    int fill = (todo > 0) ? (int)(barlen * done / todo) : barlen;
    char bar[64];
    for (int i = 0; i < barlen; i++)
        bar[i] = (i < fill) ? '=' : ((i == fill) ? '>' : ' ');
    bar[barlen] = '\0';

    size_t accepted = atomic_load(&sw.hdr->accepted_payloads);
    size_t filled = atomic_load(&sw.hdr->filled_payloads) + atomic_load(&sw.hdr->zero_payloads);
    double missing = (accepted + filled) ? (double)filled / (double)(accepted + filled) : 0.0;

    fprintf(stderr, "%s[%s] %ld/%ld files | read %8.1f MB/s | write %8.1f MB/s | missing %.8f%s",
            tty ? "\r" : "", bar, (long)done, (long)todo, rrate, wrate, missing,
            tty ? "" : "\n");
    if (final && tty)
        fprintf(stderr, "\n");
    fflush(stderr);
}

/* ------------------------------------------------------------------ */
/* reader                                                             */
/* ------------------------------------------------------------------ */

static int reader_index(void) { return (dp.mpi_size > 1) ? dp.mpi_rank - 1 : 0; }

static void set_watermark(int64_t wm)
{
    atomic_store_explicit(&sw.hdr->watermark[reader_index()], wm, memory_order_release);
}

/*! process one packet chunk buffer; returns packets accepted */
static void process_packets(unsigned char *buf, size_t n_pkts, int64_t resume_start_ts)
{
    for (size_t i = 0; i < n_pkts; i++)
    {
        unsigned char *pkt = &buf[i * dp.sizes.spead_pkt_size];
        spead_header_data sph = get_spead_header(&dp, pkt);
        if (sph.ts < resume_start_ts || sph.ts >= g_end_id)
            continue;
        if (sph.feid >= (int)dp.sizes.n_feng)
            continue;
        unsigned char *payload = pkt + dp.sizes.spead_hdr_size;

        scatter_result res = scatter_payload(&sph, payload);
        while (res == SCATTER_AHEAD)
        {
            if (pool_bytes + pool_entry_size <= dp.sizes.pool_max_bytes)
            {
                pool_add(&sph, payload);
                break;
            }
            // pool full: publish our position (bounded by our other
            // pending files and pooled packets) so the writer can
            // advance, then wait for the window to move
            int64_t wm = (g_wm_clamp < sph.ts) ? g_wm_clamp : sph.ts;
            wm -= TS_SORT_SLOP;
            int64_t pmin = pool_min_ts();
            if (pmin < wm)
                wm = pmin;
            set_watermark(wm);
            if (dp.mpi_size == 1)
                writer_try_flush();
            else
                usleep(2000);
            pool_drain();
            res = scatter_payload(&sph, payload);
        }
        if (res == SCATTER_OK)
            atomic_fetch_add_explicit(&sw.hdr->accepted_payloads, 1, memory_order_relaxed);
        else if (res == SCATTER_DUP)
            atomic_fetch_add_explicit(&sw.hdr->dup_payloads, 1, memory_order_relaxed);
        else if (res == SCATTER_LATE)
            atomic_fetch_add_explicit(&sw.hdr->late_payloads, 1, memory_order_relaxed);
    }
}

static int cmp_file_first_ts(const void *a, const void *b)
{
    const spead_file_ref *fa = a;
    const spead_file_ref *fb = b;
    if (fa->first_ts != fb->first_ts)
        return (fa->first_ts < fb->first_ts) ? -1 : 1;
    return (fa->cnt < fb->cnt) ? -1 : (fa->cnt > fb->cnt);
}

static void reader_run(void)
{
    // collect this reader's files: all (cnt, rx) pairs, sorted by
    // counter (i.e. by time), striped over the readers
    int n_readers = (dp.mpi_size > 1) ? dp.mpi_size - 1 : 1;
    int me = reader_index();
    spead_file_ref *files = NULL;
    size_t n_files = 0;
    size_t cap = 0;
    size_t idx = 0;
    for (int cnt = dp.src_d.min_cnt; cnt <= dp.src_d.max_cnt && cnt < file_list_hc; cnt++)
    {
        for (int rx = 0; rx < NR_RX_BUF; rx++)
        {
            if (file_list[cnt][rx] == NULL)
                continue;
            if ((int)(idx++ % (size_t)n_readers) != me)
                continue;
            if (n_files == cap)
            {
                cap = cap ? cap * 2 : 16;
                files = realloc(files, cap * sizeof(*files));
            }
            files[n_files++] = (spead_file_ref){file_list[cnt][rx], cnt, rx, INT64_MAX, 0, 0};
        }
    }

    const int64_t resume_start_ts = round_start_ts(g_start_round);
    pool_init();

    // pre-pass: packet ranges and first time stamps (for the watermark);
    // files without packets in the time range are dropped
    size_t n_use = 0;
    for (size_t i = 0; i < n_files; i++)
    {
        spead_file_descriptor sfd = spead_open(&dp, files[i].path);
        if (sfd.size == 0)
        {
            spead_close(&dp, &sfd);
            continue;
        }
        intmax_t s = 0, e = 0;
        int ret = find_ts_file_ranges(&dp, &sfd, resume_start_ts, g_end_id, &s, &e);
        if (ret < 0 || s >= e)
        {
            spead_close(&dp, &sfd);
            continue;
        }
        intmax_t fmin = 0, fmax = 0;
        get_files_time_stamp_range(&dp, &sfd, &fmin, &fmax);
        spead_close(&dp, &sfd);
        files[n_use] = files[i];
        files[n_use].first_ts = (fmin > resume_start_ts) ? fmin : resume_start_ts;
        files[n_use].start_pkt = s;
        files[n_use].end_pkt = e;
        n_use++;
    }
    n_files = n_use;
    // capture files of one rx stream overlap in time (striped over two
    // disks), so merge-read them in first-time-stamp order instead of
    // one after the other
    qsort(files, n_files, sizeof(*files), cmp_file_first_ts);

    unsigned char *chunk = NULL;
    __MALLOC(chunk, dp.sizes.read_buffer_size);

    open_stream open_s[MAX_OPEN_FILES];
    int n_open = 0;
    size_t next_f = 0;
    while (n_open > 0 || next_f < n_files)
    {
        while (next_f < n_files && n_open < MAX_OPEN_FILES)
        {
            open_stream *os = &open_s[n_open];
            os->sfd = spead_open(&dp, files[next_f].path);
            os->next_pkt = files[next_f].start_pkt;
            os->end_pkt = files[next_f].end_pkt;
            os->cur_ts = files[next_f].first_ts;
            logMessage(&dp, debug, "reading %s: packets %jd..%jd\n", os->sfd.name, os->next_pkt,
                       os->end_pkt);
            n_open++;
            next_f++;
        }
        // advance the open file with the smallest current time stamp
        int k = 0;
        for (int j = 1; j < n_open; j++)
            if (open_s[j].cur_ts < open_s[k].cur_ts)
                k = j;
        // everything this reader still has to deliver from OTHER files
        // bounds its watermark while processing file k
        int64_t clamp = (next_f < n_files) ? files[next_f].first_ts : INT64_MAX;
        for (int j = 0; j < n_open; j++)
            if (j != k && open_s[j].cur_ts < clamp)
                clamp = open_s[j].cur_ts;
        g_wm_clamp = clamp;

        open_stream *os = &open_s[k];
        size_t n = dp.sizes.n_pkts_per_read;
        if (os->next_pkt + (intmax_t)n > os->end_pkt)
            n = (size_t)(os->end_pkt - os->next_pkt);
        size_t pos = (size_t)os->next_pkt * dp.sizes.spead_pkt_size;
        size_t len = n * dp.sizes.spead_pkt_size;
        if (pos + len > os->sfd.size)
        {
            if (pos >= os->sfd.size)
            {
                os->next_pkt = os->end_pkt;
                n = 0;
            }
            else
            {
                len = os->sfd.size - pos;
                n = len / dp.sizes.spead_pkt_size;
            }
        }
        if (n > 0)
        {
            int res = spead_file_read(&dp, &os->sfd, pos, len, chunk);
            if (res <= 0)
            {
                logMessage(&dp, warn, "Couldn't read chunk at %zu in %s\n", pos, os->sfd.name);
                os->next_pkt = os->end_pkt;
            }
            else
            {
                atomic_fetch_add_explicit(&sw.hdr->read_bytes, len, memory_order_relaxed);
                process_packets(chunk, n, resume_start_ts);
                if (!os->sfd.compressed)
                    posix_fadvise(os->sfd.fd, (off_t)pos, (off_t)len, POSIX_FADV_DONTNEED);
                spead_header_data last =
                    get_spead_header(&dp, &chunk[(n - 1) * dp.sizes.spead_pkt_size]);
                os->cur_ts = last.ts;
                os->next_pkt += (intmax_t)n;
            }
        }
        int64_t wm = (clamp < os->cur_ts) ? clamp : os->cur_ts;
        wm -= TS_SORT_SLOP;
        int64_t pmin = pool_min_ts();
        if (pmin < wm)
            wm = pmin;
        set_watermark(wm);
        pool_drain();
        if (dp.mpi_size == 1)
            writer_try_flush();

        if (os->next_pkt >= os->end_pkt)
        {
            spead_close(&dp, &os->sfd);
            open_s[k] = open_s[--n_open];
        }
    }
    g_wm_clamp = INT64_MAX;
    free(chunk);

    // done reading: drain the remaining pool as the window advances
    while (pool_bytes > 0)
    {
        set_watermark(pool_min_ts());
        if (pool_drain() == 0)
        {
            if (dp.mpi_size == 1)
                writer_try_flush();
            else
                usleep(2000);
        }
    }
    set_watermark(INT64_MAX);
    atomic_fetch_add_explicit(&sw.hdr->readers_done, 1, memory_order_release);
    free(files);
}

/* ------------------------------------------------------------------ */
/* inspection mode (-r), ported from the original                      */
/* ------------------------------------------------------------------ */

static intmax_t count_time_stamp(spead_file_descriptor *sfd)
{
    intmax_t file_ts_min_id = 0;
    intmax_t file_ts_max_id = 0;
    intmax_t ts = dp.src_d.ts_to_count;
    get_files_time_stamp_range(&dp, sfd, &file_ts_min_id, &file_ts_max_id);
    if (ts > file_ts_max_id || ts < file_ts_min_id)
        return 0;
    intmax_t start_pkt = (ts <= file_ts_min_id) ? 0 : squeeze_pkt_range(&dp, sfd, ts, 0);
    intmax_t end_pkt = (ts > file_ts_max_id) ? (intmax_t)(sfd->size / dp.sizes.spead_pkt_size)
                                             : squeeze_pkt_range(&dp, sfd, ts, 1);
    return end_pkt - start_pkt;
}

static void analyze_file(void)
{
    spead_file_descriptor sfd = spead_open(&dp, dp.src_d.filename);
    intmax_t ts_min_id = 0;
    intmax_t ts_max_id = 0;
    const intmax_t nr_of_pkts = sfd.size / dp.sizes.spead_pkt_size;

    get_files_time_stamp_range(&dp, &sfd, &ts_min_id, &ts_max_id);
    if (dp.src_d.ts_to_count > 0 && dp.src_d.ts_to_count < UINTMAX_MAX)
    {
        intmax_t ts_cnt = count_time_stamp(&sfd);
        printf("ts count (%ju):   %jd\n", dp.src_d.ts_to_count, ts_cnt);
    }
    printf("file name              %s\n", dp.src_d.filename);
    printf("compressed             %s\n", sfd.compressed ? "yes" : "no");
    printf("time stamp min         %jd\n", ts_min_id);
    printf("time stamp max         %jd\n", ts_max_id);
    printf("time min               %jd\n", ts_min_id * (intmax_t)dp.mk_obs.delta_t);
    printf("time max               %jd\n", ts_max_id * (intmax_t)dp.mk_obs.delta_t);
    if (sfd.compressed)
        printf("uncompressed file size ");
    else
        printf("file size              ");
    printf("%zu\n", sfd.size);
    printf("number of packets      %jd\n", nr_of_pkts);
    if (dp.out.analysis_level > 1)
    {
        printf("find changes in nr of pkts per time stamp:\n");
        unsigned char *aux_buff = NULL;
        __MALLOC(aux_buff, dp.sizes.spead_hdr_size);
        intmax_t old_ts = 0;
        int ts_cnt = 0;
        int old_ts_cnt = 0;
        intmax_t ts_cnt_gap = 0;
        for (intmax_t p = 0; p < nr_of_pkts; p++)
        {
            spead_file_read(&dp, &sfd, p * dp.sizes.spead_pkt_size, dp.sizes.spead_hdr_size,
                            aux_buff);
            spead_header_data sph = get_spead_header(&dp, aux_buff);
            if (old_ts != sph.ts && p > 0)
            {
                if (old_ts_cnt != ts_cnt)
                {
                    printf(" at %2.1f%% time id: %jd repeated %jd times %d - new: %d\n",
                           (float)p / (float)nr_of_pkts * 100.f, old_ts, ts_cnt_gap + 1, old_ts_cnt,
                           ts_cnt);
                    ts_cnt_gap = 0;
                }
                else
                {
                    ts_cnt_gap++;
                }
                old_ts_cnt = ts_cnt;
                ts_cnt = 0;
            }
            old_ts = sph.ts;
            ts_cnt++;
        }
        free(aux_buff);
    }
    spead_close(&dp, &sfd);
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    int provided = 0;
    MPI_Init_thread(&argc, &argv, MPI_THREAD_FUNNELED, &provided);
    MPI_Comm_rank(MPI_COMM_WORLD, &dp.mpi_rank);
    MPI_Comm_size(MPI_COMM_WORLD, &dp.mpi_size);

    int ret = read_arguments(argc, argv, &dp);
    if (ret)
    {
        MPI_Finalize();
        return ret;
    }

    if (dp.src_d.filename != NULL)
    {
        if (dp.mpi_rank == 0)
            analyze_file();
        MPI_Finalize();
        return 0;
    }

    // all ranks must share one node (the window is shared memory)
    {
        MPI_Comm node;
        MPI_Comm_split_type(MPI_COMM_WORLD, MPI_COMM_TYPE_SHARED, 0, MPI_INFO_NULL, &node);
        int nsize = 0;
        MPI_Comm_size(node, &nsize);
        MPI_Comm_free(&node);
        if (nsize != dp.mpi_size)
        {
            if (dp.mpi_rank == 0)
                logMessage(&dp, error, "All ranks must run on a single node "
                                       "(shared-memory window). Use one job per bridge.\n");
            MPI_Abort(MPI_COMM_WORLD, 1);
        }
    }
    if (dp.mpi_size - 1 > MAX_READERS)
    {
        if (dp.mpi_rank == 0)
            logMessage(&dp, error, "At most %d reader ranks are supported\n", MAX_READERS);
        MPI_Abort(MPI_COMM_WORLD, 1);
    }

    build_file_list();

    dp.src_d.frequency_channel = get_frequency_channel();
    if (dp.src_d.frequency_channel == UINT_MAX)
    {
        logMessage(&dp, warn, "File sizes are zero for this bridge.\n");
        MPI_Abort(MPI_COMM_WORLD, 1);
    }

    // time range: config values or the maximum range covered by all streams
    intmax_t spead_start_time_id = get_start_time_id() + 1;
    if (dp.src_d.start_time_id < 0)
    {
        dp.src_d.start_time_id = spead_start_time_id;
        dp.src_d.start_timestamp = (uintmax_t)dp.src_d.start_time_id * dp.mk_obs.delta_t;
        dp.src_d.first_start_timestamp = dp.src_d.start_timestamp;
    }
    else if (dp.src_d.start_time_id < spead_start_time_id)
    {
        logMessage(&dp, error,
                   "Configured start time:\t\t\t%jd\nis smaller than the start time in spead "
                   "header:\t%jd\n",
                   (intmax_t)dp.src_d.start_timestamp,
                   spead_start_time_id * (intmax_t)dp.mk_obs.delta_t);
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    if (dp.src_d.end_time_id < 0)
        dp.src_d.end_time_id = get_end_time_id() - 1;

    g_start_id = dp.src_d.start_time_id;
    g_end_id = dp.src_d.end_time_id;
    g_expected_per_ts = dp.sizes.frames_per_ts * dp.sizes.payloads_per_frame;

    if (g_end_id <= g_start_id)
    {
        if (dp.mpi_rank == 0)
            logMessage(&dp, error, "Empty time range %jd..%jd\n", (intmax_t)g_start_id,
                       (intmax_t)g_end_id);
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    logMessage(&dp, info, "Consider time range from %jd to %jd.\n",
               g_start_id * (intmax_t)dp.mk_obs.delta_t, g_end_id * (intmax_t)dp.mk_obs.delta_t);

    int64_t total_ts = g_end_id - g_start_id;
    g_nor = total_ts / (int64_t)dp.sizes.ts_per_dada_file;
    if (g_nor * (int64_t)dp.sizes.ts_per_dada_file < total_ts)
        g_nor++;
    if ((int64_t)dp.sizes.window_files > g_nor)
        dp.sizes.window_files = (size_t)g_nor;

    g_start_round = 0;
    if (dp.mpi_rank == 0)
        g_start_round = get_start_round();
    MPI_Bcast(&g_start_round, 1, MPI_LONG_LONG, 0, MPI_COMM_WORLD);
    if (g_start_round >= g_nor)
    {
        if (dp.mpi_rank == 0)
            logMessage(&dp, info, "Checkpoint says all %ld rounds are done.\n", (long)g_nor);
        MPI_Finalize();
        return 0;
    }

    if (dp.mpi_rank == 0)
        logMessage(&dp, info, "%ld DADA files of %zu time stamps, %d reader(s), window %zu\n",
                   (long)(g_nor - g_start_round), dp.sizes.ts_per_dada_file,
                   (dp.mpi_size > 1) ? dp.mpi_size - 1 : 1, dp.sizes.window_files);

    shared_window_attach();
    clock_gettime(CLOCK_MONOTONIC, &prog_last);

    if (dp.mpi_size == 1)
    {
        reader_run();
        while (atomic_load(&sw.hdr->rounds_flushed) < g_nor - g_start_round)
        {
            if (!writer_try_flush())
                usleep(1000);
        }
    }
    else if (dp.mpi_rank == 0)
    {
        while (atomic_load(&sw.hdr->rounds_flushed) < g_nor - g_start_round)
        {
            if (!writer_try_flush())
            {
                progress_update(false);
                usleep(2000);
            }
        }
    }
    else
    {
        reader_run();
    }

    MPI_Barrier(MPI_COMM_WORLD);
    if (dp.mpi_rank == 0)
    {
        progress_update(true);
        size_t accepted = atomic_load(&sw.hdr->accepted_payloads);
        size_t filled = atomic_load(&sw.hdr->filled_payloads);
        size_t zeroed = atomic_load(&sw.hdr->zero_payloads);
        // final summary always prints, independent of the verbosity
        fprintf(stderr,
                "done: %zu payloads written, %zu duplicates, %zu late, %zu pooled, "
                "%zu gap-filled, %zu zero-filled\n",
                accepted, atomic_load(&sw.hdr->dup_payloads),
                atomic_load(&sw.hdr->late_payloads), atomic_load(&sw.hdr->pooled_payloads),
                filled, zeroed);
        double denom = (double)(accepted + filled + zeroed);
        if (denom > 0)
            fprintf(stderr, "total missing payload fraction: %0.8f\n",
                    (double)(filled + zeroed) / denom);
    }
    MPI_Win_free(&shm_win);
    MPI_Finalize();
    return 0;
}
