/*
 * bink_extra.c - binkw32 functions pun.exe uses that win32hle (bink.c) lacks, with no effect: custom
 * memory and audio track choice (the first one is used). With HLE_WITH_FFMPEG volume and copy into a
 * rectangle are in bink.c; without a decoder they are stubs too.
 */
#include "recomp_types.h"
#include "win32hle.h"
#include "shims.h"

#ifndef HLE_WITH_FFMPEG
static void b_SetVolume(void)         { RET(0, 3); }    /* (bink, trackid, volume) */
static void b_CopyToBufferRect(void)  { RET(0, 11); }   /* (bink, dest, pitch, h, x, y, srcx, srcy, srcw, srch, flags) */
#endif
static void b_SetMemory(void)         { RET(0, 2); }    /* (alloc, free) */
static void b_SetSoundTrack(void)     { RET(0, 2); }    /* (count, trackids) */

const win32hle_shim punisher_bink_extra[] = {
#ifndef HLE_WITH_FFMPEG
    { "_BinkSetVolume@12", b_SetVolume }, { "_BinkCopyToBufferRect@44", b_CopyToBufferRect },
#endif
    { "_BinkSetMemory@8", b_SetMemory }, { "_BinkSetSoundTrack@8", b_SetSoundTrack },
    { NULL, NULL }
};
