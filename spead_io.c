/*
 * spead_io.c - SPEAD capture file access: opening (plain or
 * zstd-seekable), header decoding and the binary searches over the
 * time-ordered packet streams. Copied from the original distribute.c
 * (GPL v2.0, Henning Fehrmann) with these changes:
 *   - no O_DIRECT (unaligned O_DIRECT reads fail on most filesystems;
 *     the kernel page cache is dropped explicitly by the readers)
 *   - compression is a per-file property instead of a global flag
 *   - exact compressed file size from the seek table
 */

#define _GNU_SOURCE
#include "./include/distribute.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define FRAME_OFFSET 30
#define TIME_STAMP_OFFSET 42
#define FEID_OFFSET 55
#define FREQ_OFFSET 62
#define FILE_ENDING_LENGTH 4
#define ZSTD_FILE_ENDING ".zst"
#define FILE_TS_RANGE_LIMIT 8

bool spead_file_is_compressed(const char *fname)
{
    size_t strl = strlen(fname);
    if (strl < FILE_ENDING_LENGTH)
        return false;
    return !strncmp(&fname[strl - FILE_ENDING_LENGTH], ZSTD_FILE_ENDING, FILE_ENDING_LENGTH);
}

spead_header_data get_spead_header(distribution_parameter *dp, const unsigned char *buffer)
{
    spead_header_data sph = {0};
    // for all modes only the first 4 bytes of the 48-bit value are
    // relevant (the timestamp is a multiple of delta_t >= 2^16)
    sph.ts = htobe32(*(const uint32_t *)&buffer[TIME_STAMP_OFFSET]);
    sph.ts /= (int64_t)(dp->mk_obs.delta_t >> 16);
    sph.frame_offset = buffer[FRAME_OFFSET] >> 2;
    sph.freq = ((buffer[FREQ_OFFSET] << 4) + (buffer[FREQ_OFFSET + 1] >> 4)) % 4;
    sph.feid = buffer[FEID_OFFSET];
    return sph;
}

unsigned spead_frequency_channel(const unsigned char *buffer)
{
    return (unsigned)buffer[FREQ_OFFSET] * 256 + buffer[FREQ_OFFSET + 1];
}

int spead_file_read(distribution_parameter *dp,
                    spead_file_descriptor *sfd,
                    size_t offset,
                    size_t size,
                    unsigned char *buff)
{
    if (sfd->compressed)
    {
        return (int)zstd_seek_read(dp, sfd->seekable, offset, size, buff);
    }
    ssize_t res_read = pread(sfd->fd, buff, size, (off_t)offset);
    if (res_read == -1)
    {
        logMessage(dp, error, "read() failed in file %s! %s (line %d)\n", sfd->name,
                   strerror(errno), __LINE__);
        exit(EXIT_FAILURE);
    }
    return 1;
}

spead_file_descriptor spead_open(distribution_parameter *dp, char *fname)
{
    spead_file_descriptor sfd = {0};
    sfd.name = strdup(fname);
    sfd.compressed = spead_file_is_compressed(fname);

    sfd.fd = open(fname, O_RDONLY);
    if (sfd.fd < 0)
    {
        logMessage(dp, error, "Couldn't open file %s\nerror message: %s (line %d)\n", fname,
                   strerror(errno), __LINE__);
        exit(EXIT_FAILURE);
    }
    if (sfd.compressed)
    {
        sfd.f = fdopen(sfd.fd, "r");
        if (sfd.f == NULL)
        {
            logMessage(dp, error, "Couldn't create stream for %s: %s (line %d)\n", fname,
                       strerror(errno), __LINE__);
            exit(EXIT_FAILURE);
        }
        sfd.seekable = ZSTD_seekable_create();
        if (sfd.seekable == NULL)
        {
            logMessage(dp, error, "ZSTD_seekable_create() error\n");
            exit(10);
        }
        size_t const initResult = ZSTD_seekable_initFile(sfd.seekable, sfd.f);
        if (ZSTD_isError(initResult))
        {
            logMessage(dp, error, "ZSTD_seekable_init() error : %s\n",
                       ZSTD_getErrorName(initResult));
            exit(EXIT_FAILURE);
        }
        sfd.size = zstd_seekable_exact_size(sfd.seekable);
    }
    else
    {
        off_t size = lseek(sfd.fd, 0, SEEK_END);
        if (size < 0)
        {
            logMessage(dp, error, "Couldn't get the file size of %s\n", fname);
            exit(EXIT_FAILURE);
        }
        sfd.size = (size_t)size;
    }
    return sfd;
}

void spead_close(distribution_parameter *dp, spead_file_descriptor *sfd)
{
    if (sfd->compressed)
    {
        int ret = ZSTD_seekable_free(sfd->seekable);
        if (ret < 0)
        {
            logMessage(dp, error, "Couldn't close ZSTD file %s\n", sfd->name);
            exit(EXIT_FAILURE);
        }
        fclose(sfd->f); // also closes fd
    }
    else
    {
        close(sfd->fd);
    }
    free(sfd->name);
    sfd->name = NULL;
}

static intmax_t find_latest_valid_time_id(distribution_parameter *dp, spead_file_descriptor *sfd)
{
    intmax_t pos_min = 1;
    intmax_t pos_max = sfd->size / dp->sizes.spead_pkt_size;
    intmax_t pos = (pos_max + pos_min) / 2;
    intmax_t max_id = 0;
    unsigned char *aux_buff = NULL;
    __MALLOC(aux_buff, dp->sizes.spead_hdr_size);

    while (pos_max > pos_min + 1)
    {
        intmax_t res = spead_file_read(dp, sfd, sfd->size - pos * dp->sizes.spead_pkt_size,
                                       dp->sizes.spead_hdr_size, aux_buff);
        spead_header_data sph = get_spead_header(dp, aux_buff);
        if (res < 0)
        {
            pos_min = (pos_max + pos_min) / 2;
        }
        else
        {
            pos_max = (pos_max + pos_min) / 2;
        }
        if (max_id < sph.ts)
            max_id = sph.ts;
        pos = (pos_max + pos_min) / 2;
    }
    free(aux_buff);
    return max_id;
}

void get_files_time_stamp_range(distribution_parameter *dp,
                                spead_file_descriptor *sfd,
                                intmax_t *ts_min_id,
                                intmax_t *ts_max_id)
{
    unsigned char *aux_buff = NULL;
    __MALLOC(aux_buff, dp->sizes.spead_hdr_size);
    spead_file_read(dp, sfd, 0, dp->sizes.spead_hdr_size, aux_buff);
    spead_header_data sph = get_spead_header(dp, aux_buff);
    *ts_min_id = sph.ts;
    intmax_t res = spead_file_read(dp, sfd, sfd->size - dp->sizes.spead_pkt_size,
                                   dp->sizes.spead_hdr_size, aux_buff);
    sph = get_spead_header(dp, aux_buff);
    *ts_max_id = sph.ts;
    if (res < 0 || *ts_max_id == 0)
    {
        // deep file inspection, the last packet was not part of the measurement
        *ts_max_id = find_latest_valid_time_id(dp, sfd);
    }
    free(aux_buff);
}

intmax_t squeeze_pkt_range(distribution_parameter *dp,
                           spead_file_descriptor *sfd,
                           intmax_t my_ts,
                           int end)
{
    unsigned char *aux_buff = NULL;
    __MALLOC(aux_buff, dp->sizes.spead_hdr_size);
    intmax_t min_pkt = 0;
    intmax_t max_pkt = sfd->size / dp->sizes.spead_pkt_size;
    intmax_t c_pkt = (max_pkt - min_pkt) / 2;
    while (max_pkt - min_pkt > FILE_TS_RANGE_LIMIT / 2)
    {
        spead_file_read(dp, sfd, c_pkt * dp->sizes.spead_pkt_size, dp->sizes.spead_hdr_size,
                        aux_buff);
        spead_header_data sph = get_spead_header(dp, aux_buff);
        if (my_ts + end > sph.ts)
        {
            min_pkt = c_pkt;
        }
        else
        {
            max_pkt = c_pkt;
        }
        c_pkt = (max_pkt + min_pkt) / 2;
    }
    free(aux_buff);
    // better be conservative
    return (end == 0) ? min_pkt : max_pkt;
}

int find_ts_file_ranges(distribution_parameter *dp,
                        spead_file_descriptor *sfd,
                        intmax_t ts_min,
                        intmax_t ts_max,
                        intmax_t *start_pkt,
                        intmax_t *end_pkt)
{
    intmax_t file_ts_min_id = 0;
    intmax_t file_ts_max_id = 0;
    get_files_time_stamp_range(dp, sfd, &file_ts_min_id, &file_ts_max_id);
    if (ts_max < file_ts_min_id)
    {
        // file too young
        return -1;
    }
    if (ts_min > file_ts_max_id)
    {
        // file too old
        return -2;
    }
    *start_pkt = (ts_min <= file_ts_min_id) ? 0 : squeeze_pkt_range(dp, sfd, ts_min, 0);
    *end_pkt = (ts_max > file_ts_max_id) ? (intmax_t)(sfd->size / dp->sizes.spead_pkt_size)
                                         : squeeze_pkt_range(dp, sfd, ts_max, 1);
    return 1;
}
