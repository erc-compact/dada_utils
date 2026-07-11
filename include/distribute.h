//        Copyright:  GPL v2.0 Copyright (c) 2024, Henning Fehrmann
//        Reader-parallel MPI rewrite (c) 2026, COMPACT project.
//
//        Derived from the original meerkat-data-distribution code.
//        Differences from the original:
//          - no ncurses UI (plain-text progress bar on rank 0)
//          - no gain calibration
//          - sparse filling happens in a shared in-memory window of
//            DADA file buffers; files are written to disk with large
//            sequential writes only (no sparse files, no random writes)
//          - MPI ranks on one node: rank 0 flushes completed files,
//            all other ranks read SPEAD streams exactly once

#ifndef _DISTRIBUTE_NEW_H
#define _DISTRIBUTE_NEW_H

#include "./zstd_seekable.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

typedef enum
{
    error = 1,
    warn = 2,
    info = 3,
    debug = 4
} LOGLEVEL;

#define MAX_READERS 255

/*! @brief all dynamical array sizes, in counts or bytes (buffers). */
typedef struct
{
    size_t n_chan;             /**< number of channels per bridge, usually 64 */
    size_t n_frames_per_feng;  /**< frames (heaps) per fengine and time stamp */
    size_t n_feng;             /**< number of active fengines */
    size_t feng_size;          /**< bytes for one fengine and time stamp */
    size_t ts_size;            /**< bytes for one time stamp */
    size_t frames_per_ts;      /**< frames per time stamp */
    size_t payloads_per_frame; /**< SPEAD payloads per frame */
    size_t frame_size;         /**< bytes of a frame */
    size_t spead_payload_size; /**< bytes of a SPEAD payload */
    // reading
    size_t read_buffer_size; /**< bytes per read chunk */
    size_t n_pkts_per_read;  /**< packets per read chunk */
    // spead
    size_t spead_hdr_size; /**< SPEAD header size */
    size_t spead_pkt_size; /**< SPEAD packet size */
    // DADA files
    size_t dada_file_size;   /**< size of a (full) DADA file */
    size_t dada_hdr_size;    /**< size of a DADA file header */
    size_t ts_per_dada_file; /**< time stamps per (full) DADA file */
    // window
    size_t window_files;    /**< DADA file buffers resident in RAM */
    size_t pool_max_bytes;  /**< per-reader overflow pool cap */
    size_t write_chunk;     /**< bytes per sequential write */
    size_t zstd_buffer_size;
} size_collection;

/*! @brief an open SPEAD capture file */
typedef struct
{
    char *name;              /**< file name */
    size_t size;             /**< uncompressed file size */
    int fd;                  /**< file descriptor */
    FILE *f;                 /**< FILE stream (zstd seekable reads) */
    ZSTD_seekable *seekable; /**< seekable handle for compressed files */
    bool compressed;         /**< true if zstd-seekable compressed */
} spead_file_descriptor;

/*! @brief decoded SPEAD header fields */
typedef struct
{
    int64_t ts;       /**< time stamp in units of delta_t */
    int frame_offset; /**< payload offset within frame [0-15] */
    int feid;         /**< fengine id */
    int freq;         /**< frame (heap) id within bridge [0-3] */
} spead_header_data;

/*! @brief observation metadata for the DADA header */
typedef struct
{
    char *source;
    char *ra;
    char *dec;
    char *obs_id;
    char *receiver;
    double utc_start;
    double utc_end;
    double synctime;
    double cfreq;
    double bandwidth;
    int channel_mode;
    uint64_t delta_t;
    double sample_clock_rate;
} meerkat_obs;

/*! @brief where to find the source data and how to read it */
typedef struct
{
    bool compressed;
    char *source_dir;
    char *file_list_path; /**< newline-separated capture file paths (overrides source_dir) */
    char *tag;
    char *filename; /**< single file (inspection mode) */
    int bridge;
    int min_cnt;
    int max_cnt;
    uintmax_t start_timestamp;
    uintmax_t first_start_timestamp;
    uintmax_t ts_to_count;
    uintmax_t end_timestamp;
    intmax_t start_time_id;
    intmax_t end_time_id;
    unsigned frequency_channel;
} source_data;

/*! @brief destination description */
/*! @brief how missing payloads are filled before a DADA file is written.
 * All policies are deterministic. Zero filling is deliberately not
 * offered (it would bias the power levels); zeros are used only as a
 * last resort when an entire stream is absent from a file. */
typedef enum
{
    GAP_RANDOM = 0,   /**< donor at a hash-randomized distance (statistics of the
                         original code's randomized search, but reproducible) */
    GAP_NEAREST = 1,  /**< donor from the nearest time stamp */
    GAP_PSEUDO_NOISE = 2 /**< nearest donor with its time samples permuted:
                            exact local power/amplitude distribution, but no
                            repeated blocks (no periodicity artefacts) */
} gap_fill_policy;

typedef struct
{
    char *tag;
    char *date;
    char *dest_dir;
    bool dryrun;
    bool write_mask; /**< write a .mask bitmap of real (non-gap-filled) payloads */
    gap_fill_policy gap_policy;
    char *checkpoint_file;
} dest_data;

/*! @brief output control */
typedef struct
{
    int analysis_level;
    int verbosity;
    bool progress; /**< show the progress bar on rank 0 */
} output;

/*! @brief everything needed to run the distribution */
typedef struct
{
    size_collection sizes;
    source_data src_d;
    dest_data dst_d;
    meerkat_obs mk_obs;
    output out;
    size_t obs_offset; /**< accumulated OBS_OFFSET for DADA headers */
    int mpi_rank;
    int mpi_size;
} distribution_parameter;

/*! @brief header of the MPI shared-memory window.
 *
 * The remainder of the window holds, in order: per-slot file indices,
 * per-slot complete-timestamp counters, per-(slot,ts) payload
 * counters, per-(slot,ts,frame) tracking bitmaps and the slot data
 * buffers themselves. See shared_window_attach().
 */
typedef struct
{
    _Atomic int64_t window_start;  /**< first resident round */
    _Atomic int64_t rounds_flushed;
    _Atomic int64_t readers_done;
    _Atomic int64_t abort_flag;
    _Atomic size_t read_bytes;
    _Atomic size_t written_bytes;
    _Atomic size_t accepted_payloads;
    _Atomic size_t dup_payloads;
    _Atomic size_t late_payloads;
    _Atomic size_t pooled_payloads;
    _Atomic size_t filled_payloads; /**< gap-filled payloads */
    _Atomic size_t zero_payloads;   /**< zero-filled payloads (no donor found) */
    _Atomic int64_t watermark[MAX_READERS]; /**< per-reader time watermarks */
} shared_header;

/*! @brief pointers into the shared window */
typedef struct
{
    shared_header *hdr;
    _Atomic int64_t *slot_round;      /**< [N] round held by each slot, -1 = none */
    _Atomic uint64_t *slot_complete;  /**< [N] complete time stamps in slot */
    _Atomic uint32_t *ts_cnt;         /**< [N * ts_per] payloads per time stamp */
    _Atomic uint16_t *tracking;       /**< [N * ts_per * frames_per_ts] bitmaps */
    unsigned char *data;              /**< [N * ts_per * ts_size] */
} shared_window;

// config.c
int read_metadata_config(char *confname, distribution_parameter *dp);
int read_arguments(int argc, char *argv[], distribution_parameter *dp);
void logMessage(distribution_parameter *dp, const LOGLEVEL logLevel, const char *msg, ...);

// seekable_decompression.c
size_t zstd_seek_read(distribution_parameter *dp,
                      ZSTD_seekable *const seekable,
                      size_t Offset,
                      size_t size,
                      unsigned char *buffOut);
size_t zstd_seekable_exact_size(ZSTD_seekable *const seekable);

// spead_io.c
spead_header_data get_spead_header(distribution_parameter *dp, const unsigned char *buffer);
spead_file_descriptor spead_open(distribution_parameter *dp, char *fname);
void spead_close(distribution_parameter *dp, spead_file_descriptor *sfd);
int spead_file_read(distribution_parameter *dp,
                    spead_file_descriptor *sfd,
                    size_t offset,
                    size_t size,
                    unsigned char *buff);
void get_files_time_stamp_range(distribution_parameter *dp,
                                spead_file_descriptor *sfd,
                                intmax_t *ts_min_id,
                                intmax_t *ts_max_id);
intmax_t squeeze_pkt_range(distribution_parameter *dp,
                           spead_file_descriptor *sfd,
                           intmax_t my_ts,
                           int end);
int find_ts_file_ranges(distribution_parameter *dp,
                        spead_file_descriptor *sfd,
                        intmax_t ts_min,
                        intmax_t ts_max,
                        intmax_t *start_pkt,
                        intmax_t *end_pkt);

#define __MALLOC(P, size)                                                                          \
    if (P != NULL)                                                                                 \
    {                                                                                              \
        fprintf(stderr, "Variable already allocated at line %d in %s\n", __LINE__, __FILE__);      \
        exit(EXIT_FAILURE);                                                                        \
    }                                                                                              \
    P = calloc(size, sizeof(*P));                                                                  \
    if (NULL == P)                                                                                 \
    {                                                                                              \
        fprintf(stderr, "Allocation of %zu GiBytes failed at line %d in %s\n",                     \
                sizeof(*P) * (size_t)size / 1024 / 1024 / 1024, __LINE__, __FILE__);               \
        exit(EXIT_FAILURE);                                                                        \
    }

#endif
