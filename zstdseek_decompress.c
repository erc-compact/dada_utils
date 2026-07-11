/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under both the BSD-style license (found in the
 * LICENSE file in the root directory of this source tree) and the GPLv2 (found
 * in the COPYING file in the root directory of this source tree).
 * You may select, at your option, one of the above-listed licenses.
 */

/* *********************************************************
 *  Turn on Large Files support (>4GB) for 32-bit Linux/Unix
 ***********************************************************/
#include <assert.h>
#include <limits.h> /* UNIT_MAX */
#include <stdio.h>  /* FILE* */
#include <stdlib.h> /* malloc, free */

#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

#define ZSTD_STATIC_LINKING_ONLY
#include "include/mem.h"
#include "include/zstd_errors.h"
#include "include/zstd_seekable.h"

#undef ERROR
#define ERROR(name) ((size_t)-ZSTD_error_##name)

#define CHECK_IO(f)                                                                                \
    {                                                                                              \
        int const errcod = (f);                                                                    \
        if (errcod < 0)                                                                            \
            return ERROR(seekableIO);                                                              \
    }

#undef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))

#define ZSTD_SEEKABLE_NO_OUTPUT_PROGRESS_MAX 16

/* Special-case callbacks for FILE* and in-memory modes, so that we can treat
 * them the same way as the advanced API */
static int ZSTD_seekable_read_FILE(void *opaque, void *buffer, size_t n)
{
    size_t const result = fread(buffer, 1, n, (FILE *)opaque);
    if (result != n)
    {
        return -1;
    }
    return 0;
}

static int ZSTD_seekable_seek_FILE(void *opaque, long long offset, int origin)
{
    int const ret = fseek((FILE *)opaque, offset, origin);
    if (ret)
        return ret;
    return fflush((FILE *)opaque);
}

typedef struct
{
    const void *ptr;
    size_t size;
    size_t pos;
} buffWrapper_t;

typedef struct
{
    U64 cOffset;
    U64 dOffset;
    U32 checksum;
} seekEntry_t;

struct ZSTD_seekTable_s
{
    seekEntry_t *entries;
    size_t tableLen;

    int checksumFlag;
};

#define SEEKABLE_BUFF_SIZE 131072

struct ZSTD_seekable_s
{
    ZSTD_DStream *dstream;
    ZSTD_seekTable seekTable;
    ZSTD_seekable_customFile src;

    U64 decompressedOffset;
    U32 curFrame;

    BYTE inBuff[SEEKABLE_BUFF_SIZE];  /* need to do our own input buffering */
    BYTE outBuff[SEEKABLE_BUFF_SIZE]; /* so we can efficiently decompress the
                                         starts of chunks before we get to the
                                         desired section */
    ZSTD_inBuffer in;          /* maintain continuity across ZSTD_seekable_decompress operations */
    buffWrapper_t buffWrapper; /* for `src.opaque` in in-memory mode */

    XXH64_state_t xxhState;
};

ZSTD_seekable *ZSTD_seekable_create(void)
{
    ZSTD_seekable *const zs = (ZSTD_seekable *)malloc(sizeof(ZSTD_seekable));
    if (zs == NULL)
        return NULL;

    /* also initializes stage to zsds_init */
    memset(zs, 0, sizeof(*zs));

    zs->dstream = ZSTD_createDStream();
    if (zs->dstream == NULL)
    {
        free(zs);
        return NULL;
    }

    return zs;
}

size_t ZSTD_seekable_free(ZSTD_seekable *zs)
{
    if (zs == NULL)
        return 0; /* support free on null */
    ZSTD_freeDStream(zs->dstream);
    free(zs->seekTable.entries);
    free(zs);
    return 0;
}

/** ZSTD_seekable_offsetToFrameIndex() :
 *  Performs a binary search to find the last frame with a decompressed offset
 *  <= pos
 *  @return : the frame's index */
unsigned ZSTD_seekable_offsetToFrameIndex(const ZSTD_seekable *zs, unsigned long long pos)
{
    return ZSTD_seekTable_offsetToFrameIndex(&zs->seekTable, pos);
}

unsigned ZSTD_seekTable_offsetToFrameIndex(const ZSTD_seekTable *st, unsigned long long pos)
{
    U32 lo = 0;
    U32 hi = (U32)st->tableLen;
    assert(st->tableLen <= UINT_MAX);

    if (pos >= st->entries[st->tableLen].dOffset)
    {
        return (unsigned)st->tableLen;
    }

    while (lo + 1 < hi)
    {
        U32 const mid = lo + ((hi - lo) >> 1);
        if (st->entries[mid].dOffset <= pos)
        {
            lo = mid;
        }
        else
        {
            hi = mid;
        }
    }
    return lo;
}

/* seek-table getters restored from the upstream zstd seekable_format
 * sources (they were dropped from this trimmed copy); used to obtain
 * the exact decompressed file size. */
unsigned ZSTD_seekable_getNumFrames(const ZSTD_seekable *zs)
{
    assert(zs->seekTable.tableLen <= UINT_MAX);
    return (unsigned)zs->seekTable.tableLen;
}

unsigned long long ZSTD_seekable_getFrameDecompressedOffset(const ZSTD_seekable *zs,
                                                            unsigned frameIndex)
{
    if (frameIndex >= zs->seekTable.tableLen)
        return ULLONG_MAX;
    return zs->seekTable.entries[frameIndex].dOffset;
}

size_t ZSTD_seekable_getFrameDecompressedSize(const ZSTD_seekable *zs, unsigned frameIndex)
{
    if (frameIndex >= zs->seekTable.tableLen)
        return 0;
    return (size_t)(zs->seekTable.entries[frameIndex + 1].dOffset -
                    zs->seekTable.entries[frameIndex].dOffset);
}

static size_t ZSTD_seekable_loadSeekTable(ZSTD_seekable *zs)
{
    int checksumFlag;
    ZSTD_seekable_customFile src = zs->src;
    /* read the footer, fixed size */
    CHECK_IO(src.seek(src.opaque, -(int)ZSTD_seekTableFooterSize, SEEK_END));
    CHECK_IO(src.read(src.opaque, zs->inBuff, ZSTD_seekTableFooterSize));

    if (MEM_readLE32(zs->inBuff + 5) != ZSTD_SEEKABLE_MAGICNUMBER)
    {
        return ERROR(prefix_unknown);
    }

    {
        BYTE const sfd = zs->inBuff[4];
        checksumFlag = sfd >> 7;

        /* check reserved bits */
        if ((sfd >> 2) & 0x1f)
        {
            return ERROR(corruption_detected);
        }
    }

    {
        U32 const numFrames = MEM_readLE32(zs->inBuff);
        U32 const sizePerEntry = 8 + (checksumFlag ? 4 : 0);
        U32 const tableSize = sizePerEntry * numFrames;
        U32 const frameSize = tableSize + ZSTD_seekTableFooterSize + ZSTD_SKIPPABLEHEADERSIZE;

        U32 remaining = frameSize - ZSTD_seekTableFooterSize; /* don't need to re-read footer */
        {
            U32 const toRead = MIN(remaining, SEEKABLE_BUFF_SIZE);
            CHECK_IO(src.seek(src.opaque, -(S64)frameSize, SEEK_END));
            CHECK_IO(src.read(src.opaque, zs->inBuff, toRead));
            remaining -= toRead;
        }

        if (MEM_readLE32(zs->inBuff) != (ZSTD_MAGIC_SKIPPABLE_START | 0xE))
        {
            return ERROR(prefix_unknown);
        }
        if (MEM_readLE32(zs->inBuff + 4) + ZSTD_SKIPPABLEHEADERSIZE != frameSize)
        {
            return ERROR(prefix_unknown);
        }

        { /* Allocate an extra entry at the end so that we can do size
           * computations on the last element without special case */
            seekEntry_t *const entries =
                (seekEntry_t *)malloc(sizeof(seekEntry_t) * (numFrames + 1));

            U32 idx = 0;
            U32 pos = 8;

            U64 cOffset = 0;
            U64 dOffset = 0;

            if (entries == NULL)
                return ERROR(memory_allocation);

            /* compute cumulative positions */
            for (; idx < numFrames; idx++)
            {
                if (pos + sizePerEntry > SEEKABLE_BUFF_SIZE)
                {
                    U32 const offset = SEEKABLE_BUFF_SIZE - pos;
                    U32 const toRead = MIN(remaining, SEEKABLE_BUFF_SIZE - offset);
                    memmove(zs->inBuff, zs->inBuff + pos,
                            offset); /* move any data we haven't read yet */
                    CHECK_IO(src.read(src.opaque, zs->inBuff + offset, toRead));
                    remaining -= toRead;
                    pos = 0;
                }
                entries[idx].cOffset = cOffset;
                entries[idx].dOffset = dOffset;

                cOffset += MEM_readLE32(zs->inBuff + pos);
                pos += 4;
                dOffset += MEM_readLE32(zs->inBuff + pos);
                pos += 4;
                if (checksumFlag)
                {
                    entries[idx].checksum = MEM_readLE32(zs->inBuff + pos);
                    pos += 4;
                }
            }
            entries[numFrames].cOffset = cOffset;
            entries[numFrames].dOffset = dOffset;

            zs->seekTable.entries = entries;
            zs->seekTable.tableLen = numFrames;
            zs->seekTable.checksumFlag = checksumFlag;
            return 0;
        }
    }
}

size_t ZSTD_seekable_initFile(ZSTD_seekable *zs, FILE *src)
{
    ZSTD_seekable_customFile srcFile = {src, &ZSTD_seekable_read_FILE, &ZSTD_seekable_seek_FILE};
    return ZSTD_seekable_initAdvanced(zs, srcFile);
}

size_t ZSTD_seekable_initAdvanced(ZSTD_seekable *zs, ZSTD_seekable_customFile src)
{
    zs->src = src;

    {
        const size_t seekTableInit = ZSTD_seekable_loadSeekTable(zs);
        if (ZSTD_isError(seekTableInit))
            return seekTableInit;
    }

    zs->decompressedOffset = (U64)-1;
    zs->curFrame = (U32)-1;

    {
        const size_t dstreamInit = ZSTD_initDStream(zs->dstream);
        if (ZSTD_isError(dstreamInit))
            return dstreamInit;
    }
    return 0;
}

size_t ZSTD_seekable_decompress(ZSTD_seekable *zs, void *dst, size_t len, unsigned long long offset)
{
    unsigned long long const eos = zs->seekTable.entries[zs->seekTable.tableLen].dOffset;
    if (offset + len > eos)
    {
        len = eos - offset;
    }

    U32 targetFrame = ZSTD_seekable_offsetToFrameIndex(zs, offset);
    U32 noOutputProgressCount = 0;
    size_t srcBytesRead = 0;
    do
    {
        /* check if we can continue from a previous decompress job */
        if (targetFrame != zs->curFrame || offset < zs->decompressedOffset)
        {
            zs->decompressedOffset = zs->seekTable.entries[targetFrame].dOffset;
            zs->curFrame = targetFrame;

            assert(zs->seekTable.entries[targetFrame].cOffset < LLONG_MAX);
            CHECK_IO(zs->src.seek(zs->src.opaque,
                                  (long long)zs->seekTable.entries[targetFrame].cOffset, SEEK_SET));
            zs->in = (ZSTD_inBuffer){zs->inBuff, 0, 0};
            XXH64_reset(&zs->xxhState, 0);
            ZSTD_DCtx_reset(zs->dstream, ZSTD_reset_session_only);
            if (zs->buffWrapper.size && srcBytesRead > zs->buffWrapper.size)
            {
                return ERROR(seekableIO);
            }
        }

        while (zs->decompressedOffset < offset + len)
        {
            size_t toRead;
            ZSTD_outBuffer outTmp;
            size_t prevOutPos;
            size_t prevInPos;
            size_t forwardProgress;
            if (zs->decompressedOffset < offset)
            {
                /* dummy decompressions until we get to the target offset */
                outTmp = (ZSTD_outBuffer){
                    zs->outBuff, (size_t)(MIN(SEEKABLE_BUFF_SIZE, offset - zs->decompressedOffset)),
                    0};
            }
            else
            {
                outTmp = (ZSTD_outBuffer){dst, len, (size_t)(zs->decompressedOffset - offset)};
            }

            prevOutPos = outTmp.pos;
            prevInPos = zs->in.pos;
            toRead = ZSTD_decompressStream(zs->dstream, &outTmp, &zs->in);
            if (ZSTD_isError(toRead))
            {
                return toRead;
            }

            if (zs->seekTable.checksumFlag)
            {
                // XXH64_update(&zs->xxhState, (BYTE*)outTmp.dst + prevOutPos, outTmp.pos -
                // prevOutPos);
            }
            forwardProgress = outTmp.pos - prevOutPos;
            if (forwardProgress == 0)
            {
                if (noOutputProgressCount++ > ZSTD_SEEKABLE_NO_OUTPUT_PROGRESS_MAX)
                {
                    return ERROR(seekableIO);
                }
            }
            else
            {
                noOutputProgressCount = 0;
            }
            zs->decompressedOffset += forwardProgress;
            srcBytesRead += zs->in.pos - prevInPos;

            if (toRead == 0)
            {
                if (zs->decompressedOffset < offset + len)
                {
                    /* go back to the start and force a reset of the stream */
                    targetFrame = ZSTD_seekable_offsetToFrameIndex(zs, zs->decompressedOffset);
                    /* in this case it will fail later with corruption_detected, since last block
                     * does not have checksum */
                    assert(targetFrame != zs->seekTable.tableLen);
                }
                break;
            }

            /* read in more data if we're done with this buffer */
            if (zs->in.pos == zs->in.size)
            {
                toRead = MIN(toRead, SEEKABLE_BUFF_SIZE);
                CHECK_IO(zs->src.read(zs->src.opaque, zs->inBuff, toRead));
                zs->in.size = toRead;
                zs->in.pos = 0;
            }
        } /* while (zs->decompressedOffset < offset + len) */
    } while (zs->decompressedOffset != offset + len);

    return len;
}
