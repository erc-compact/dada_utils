/*
 * seekable_decompression.c - zstd seekable-format reading.
 * Derived from the original (GPL v2.0); the 560 MiB block-probing file
 * size heuristic is replaced by the exact size from the seek table.
 */

#include <stdio.h>
#include <stdlib.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <zstd_errors.h>

#include "./include/distribute.h"
#include "./include/zstd_seekable.h"

size_t zstd_seekable_exact_size(ZSTD_seekable *const seekable)
{
    unsigned n_frames = ZSTD_seekable_getNumFrames(seekable);
    if (n_frames == 0)
        return 0;
    return (size_t)ZSTD_seekable_getFrameDecompressedOffset(seekable, n_frames - 1) +
           ZSTD_seekable_getFrameDecompressedSize(seekable, n_frames - 1);
}

size_t zstd_seek_read(distribution_parameter *dp,
                      ZSTD_seekable *const seekable,
                      size_t Offset,
                      size_t size,
                      unsigned char *buffOut)
{
    size_t const result = ZSTD_seekable_decompress(seekable, buffOut, size, Offset);
    if (!result)
        return 0;

    if (ZSTD_isError(result))
    {
        logMessage(dp, error, "ZSTD_seekable_decompress() error : %s\n",
                   ZSTD_getErrorName(result));
        exit(12);
    }
    return result;
}
