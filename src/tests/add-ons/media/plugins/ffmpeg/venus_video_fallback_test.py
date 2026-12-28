#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host ASan/UBSan test: VenusVideoLoader + AVCodecDecoder fallback, interlaced, EOF loop, and token release."""
import os, pathlib, re, subprocess, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[6]
INC = ROOT / 'src/add-ons/media/plugins/ffmpeg'
OVERLAY_INC = ROOT / 'headers/private/graphics/venus'
DECODER_H = (INC / 'AVCodecDecoder.h').read_text()
DECODER_CPP = (INC / 'AVCodecDecoder.cpp').read_text()

# Extract Venus-specific AVCodecDecoder methods cleanly from production source
start = DECODER_CPP.index('void\nAVCodecDecoder::_ClearVenusGopHistory()')
end = DECODER_CPP.index('/*!\\t\\brief Applies all essential video' if '/*!\t\\brief Applies' in DECODER_CPP
                        else '/*!\t\\brief Applies all essential video', start) if False else DECODER_CPP.index('void\nAVCodecDecoder::_ApplyEssentialVideoContainerPropertiesToContext()')
decode_video_start = DECODER_CPP.index('status_t\nAVCodecDecoder::_DecodeVideo(')
decode_video_end = DECODER_CPP.index('\n/*!\t\\brief Decodes next audio frame.', decode_video_start)
decode_video_src = DECODER_CPP[decode_video_start:decode_video_end]
venus_block_src = DECODER_CPP[start:DECODER_CPP.index('\n/*!\t\\brief Applies all essential video', start)]

STUB_C = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef int32_t status_t;
typedef uint32_t uint32;
#define LIBAVUTIL_VERSION_MAJOR 59
struct AVFrame { int format, width, height, flags; int64_t pts, best_effort_timestamp; uint8_t* data[4]; int linesize[4]; };
static int g_calls = 0, g_resets = 0, g_released[16], g_rel_cnt = 0;
uint32_t renku_venus_video_abi_version(void) { return getenv("STUB_BAD_ABI") ? 0xdeadU : ((59U << 16) | (uint32_t)(sizeof(struct AVFrame) & 0xFFFFU)); }
void* renku_venus_video_create(int id, int w, int h, const uint8_t* ex, int exs) { (void)id;(void)w;(void)h;(void)ex;(void)exs; g_calls = 0; return calloc(1, 8); }
void renku_venus_video_destroy(void* h) { free(h); }
void renku_venus_video_release_scanout(void* h, uint32 tok) { (void)h; if (g_rel_cnt < 16) g_released[g_rel_cnt++] = (int)tok; }
int renku_test_get_resets(void) { return g_resets; }
int renku_test_get_rel_count(void) { return g_rel_cnt; }
int renku_test_get_rel(int i) { return g_released[i]; }
void renku_venus_video_reset(void* h) { (void)h; g_resets++; g_calls = 0; }
status_t renku_venus_video_decode(void* h, const uint8_t* d, size_t sz, int64_t pts, bool bgra, bool exp, bool skip,
    struct AVFrame* f, bool* ready, uint32* tok, bool* skipped) {
    (void)h; (void)d; (void)sz;
    const char* mode = getenv("STUB_MODE");
    if (mode && strcmp(mode, "interlaced") == 0) {
        static uint8_t dummy_buf[64];
        f->width = 64; f->height = 64; f->pts = pts; f->best_effort_timestamp = pts;
        f->flags = 1; /* AV_FRAME_FLAG_INTERLACED */
        f->format = bgra ? 28 /* BGRA */ : 23 /* NV12 */;
        f->data[0] = (bgra && skip) ? NULL : dummy_buf;
        f->linesize[0] = bgra ? 256 : 64;
        *ready = true; *tok = exp ? 5U : 0U; *skipped = (bgra && skip);
        return 0;
    }
    if (mode && strcmp(mode, "fail3") == 0 && ++g_calls >= 3) return -1;
    f->width = 64; f->height = 64; f->pts = pts; f->best_effort_timestamp = pts; f->flags = 0;
    f->format = 28; *ready = true; *tok = exp ? 7U : 0U; *skipped = skip;
    return 0;
}
status_t renku_venus_video_flush(void* h, bool b, bool e, bool s, struct AVFrame* f, bool* r, uint32* t, bool* sk) {
    (void)h;(void)b;(void)e;(void)s;(void)f;(void)t;(void)sk; *r = false; return (status_t)(-2147483647 - 1 + 10); /* B_LAST_BUFFER_ERROR stub match */
}
'''

HOST_CPP = r'''
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

typedef int32_t status_t;
typedef int64_t int64;
typedef int32_t int32;
typedef uint32_t uint32;
typedef uintptr_t addr_t;
typedef int64_t bigtime_t;
enum { B_OK = 0, B_ERROR = -1, B_NO_INIT = -2, B_NO_MEMORY = -3, B_BAD_DATA = -4, B_LAST_BUFFER_ERROR = -5 };
#define B_PRId32 "d"
#define B_PRId64 "lld"
#define TRACE(...)
#define DO_PROFILING 0
#define USE_SWS_FOR_COLOR_SPACE_CONVERSION 1
enum color_space { B_NO_COLOR_SPACE = 0, B_RGB32 = 1 };
enum AVCodecID { AV_CODEC_ID_H264 = 27 };
enum AVPixelFormat { AV_PIX_FMT_NONE = -1, AV_PIX_FMT_YUV420P = 0, AV_PIX_FMT_NV12 = 23, AV_PIX_FMT_BGRA = 28 };
enum AVFieldOrder { AV_FIELD_UNKNOWN = 0, AV_FIELD_PROGRESSIVE = 1 };
#define AV_FRAME_FLAG_INTERLACED 1
#define AV_PKT_FLAG_KEY 1
#define AV_NOPTS_VALUE ((int64_t)INT64_MIN)
#define AVERROR(e) (-(e))
#define AVERROR_EOF (-541478725)
#define EAGAIN 11
#define AV_TS_MAX_STRING_SIZE 32
struct AVRational { int num, den; };
struct AVCodec {};
struct AVCodecContext { enum AVPixelFormat pix_fmt; enum AVFieldOrder field_order; AVRational time_base; int width, height; };
struct AVPacket { uint8_t* data; int size; int64_t pts, dts, duration, pos; int stream_index, flags; };
struct AVFrame { int format, width, height, flags; int64_t pts, best_effort_timestamp; uint8_t* data[4]; int linesize[4]; };
struct SwsContext { int dummy; };
struct SwrContext {};
struct AVFilterContext {};
struct AVFilterGraph {};
typedef void (*gfx_convert_func)(void);
struct media_raw_video_display { int line_width, line_count, bytes_per_row; };
struct media_header { int64_t start_time; size_t size_used; struct { struct { int32 bytes_per_row; } raw_video; } u; };
struct media_format {};
struct media_codec_info {};
struct media_decode_info { void* codec_data; size_t codec_data_size; };
class Decoder {};
class Reader {};

static int sSwQueued = 0, sSwTotalFed = 0, sChunkIdx = 0, sHandleCalls = 0, sLastPixFmt = -1, sLastFlags = 0, sEofAt = 99;
static void av_ts_make_time_string(char* b, int64_t, AVRational*) { b[0] = 0; }
static AVPacket* av_packet_clone(const AVPacket* src) {
    AVPacket* p = (AVPacket*)calloc(1, sizeof(*p)); *p = *src;
    p->data = (uint8_t*)malloc(src->size); memcpy(p->data, src->data, src->size); return p;
}
static void av_packet_free(AVPacket** p) { if (p && *p) { free((*p)->data); free(*p); *p = NULL; } }
static void av_frame_unref(AVFrame* f) { memset(f, 0, sizeof(*f)); }
static void avcodec_flush_buffers(AVCodecContext*) { sSwQueued = 0; }
static int avcodec_send_packet(AVCodecContext*, const AVPacket* pkt) { if (pkt) { sSwQueued++; sSwTotalFed++; } return 0; }
static int avcodec_receive_frame(AVCodecContext*, AVFrame* f) {
    if (sSwQueued <= 0) return sChunkIdx >= sEofAt ? AVERROR_EOF : AVERROR(EAGAIN);
    sSwQueued--; f->width = 64; f->height = 64; f->format = AV_PIX_FMT_YUV420P;
    f->pts = f->best_effort_timestamp = sSwTotalFed * 100; f->flags = 0; return 0;
}
static void sws_freeContext(SwsContext*) {}
static void av_freep(void* p) { void** pp = (void**)p; if (*pp) { free(*pp); *pp = NULL; } }
static int av_image_alloc(uint8_t* d[4], int ls[4], int w, int h, AVPixelFormat, int) { d[0] = (uint8_t*)calloc(w * h, 4); ls[0] = w; return 0; }

#define LIBAVUTIL_VERSION_MAJOR 59
#include "venus_video_overlay.h"
#include "VenusVideoLoader.h"
'''

AVCODEC_CLASS = r'''
class AVCodecDecoder {
public:
    media_header fHeader; int64 fFrame; bool fIsAudio; const AVCodec* fCodec; AVCodecContext* fCodecContext;
    uint8_t* fDecodedData; size_t fDecodedDataSizeInBytes; uint8_t* fConvertTarget; bool fConvertedToTarget;
    AVFrame* fPostProcessedDecodedPicture; AVFrame* fRawDecodedPicture; AVPixelFormat fDecodedPixelFormat;
    color_space fOutputColorSpace; int32 fOutputWidth, fOutputHeight;
    uint8_t* fChunkBuffer; size_t fChunkBufferSize; AVPacket* fTempPacket; SwsContext* fSwsContext;
    VenusVideoBridge* fVenusVideo; renku_video_overlay_io* fVenusOverlayIo; uint32 fVenusScanoutToken;
    bool fVenusSkippedCpuCopy, fVenusInterlacedSeen, fVenusFormatChangePending, fTempPacketRecorded;
    AVPacket** fVenusGopPackets; size_t fVenusGopCount, fVenusGopBytes; int64 fVenusGopDecodedCount, fVenusSoftwareSkipCount; bool fVenusGopOverflow;
    uint8_t fDummyPkt[4];
    AVCodecDecoder() { memset(this, 0, sizeof(*this)); fRawDecodedPicture = new AVFrame(); fTempPacket = new AVPacket(); fCodecContext = new AVCodecContext(); fOutputColorSpace = B_RGB32; fDecodedPixelFormat = AV_PIX_FMT_NONE; }
    ~AVCodecDecoder() { _ClearVenusGopHistory(); free(fVenusGopPackets); delete fVenusVideo; delete fRawDecodedPicture; delete fTempPacket; delete fCodecContext; }
    void _ResetTempPacket() { fTempPacket->size = 0; fTempPacket->data = NULL; fTempPacketRecorded = false; }
    status_t _LoadNextChunkIfNeededAndAssignStartTime() {
        if (fTempPacket->size > 0) return B_OK;
        if (sChunkIdx >= sEofAt) return B_LAST_BUFFER_ERROR;
        fDummyPkt[0] = (uint8_t)sChunkIdx; fTempPacket->data = fDummyPkt; fTempPacket->size = 4;
        fTempPacket->flags = (sChunkIdx == 0) ? AV_PKT_FLAG_KEY : 0;
        fTempPacket->pts = fTempPacket->dts = (sChunkIdx + 1) * 100; sChunkIdx++; return B_OK;
    }
    status_t _HandleNewVideoFrameAndUpdateSystemState() {
        if (fOutputWidth == 0) { fOutputWidth = fRawDecodedPicture->width; fOutputHeight = fRawDecodedPicture->height; fDecodedPixelFormat = (AVPixelFormat)fRawDecodedPicture->format; }
        else if (fRawDecodedPicture->format != fDecodedPixelFormat) {
            if (!fVenusFormatChangePending) return B_LAST_BUFFER_ERROR;
            fVenusFormatChangePending = false; fDecodedPixelFormat = (AVPixelFormat)fRawDecodedPicture->format;
        } else fVenusFormatChangePending = false;
        sHandleCalls++; sLastPixFmt = fRawDecodedPicture->format; sLastFlags = fRawDecodedPicture->flags;
        fHeader.size_used = 64 * 64 * 4; fDecodedData = fDummyPkt; fConvertedToTarget = true; fFrame++; return B_OK;
    }
    void _ClearVenusGopHistory();
    void _RecordVenusGopPacket(const AVPacket* packet);
    void _VenusDecodeOptions(bool* wantBgra, bool* exportScanout, bool* skipCpuCopy) const;
    bool _ReplayVenusGop(bool stayOnVenus, bool* gotFrame);
    status_t _FinishVenusFrame(bool exportScanout, bool skipCpuCopy, uint32 scanoutToken, bool skippedCpu, bool canReplayGop);
    status_t _DecodeNextVideoFrame();
    status_t _FlushOneVideoFrameFromDecoderBuffer() {
        bool w=0,e=0,s=0,r=0,sk=0; uint32 tok=0; _VenusDecodeOptions(&w,&e,&s);
        status_t rc = fVenusVideo->FlushDrain(w, e, s, fRawDecodedPicture, &r, &tok, &sk);
        if (rc != B_OK || !r) { fVenusVideo->Reset(); _ClearVenusGopHistory(); return B_LAST_BUFFER_ERROR; }
        return B_OK;
    }
    status_t _DecodeVideo(void* outBuffer, int64* outFrameCount, media_header* mediaHeader, media_decode_info* info);
};
'''

TESTS_MAIN = r'''
int main(int argc, char** argv) {
    if (argc > 1 && argv[1][0] == 'b') { assert(!VenusVideoBridge::Create(AV_CODEC_ID_H264, 1920, 1080, NULL, 0)); return 0; }
    // 1. Mid-stream fail at frame 3 on a short 1-keyframe clip (no later keyframe!): GOP replay delivers frame 3+ without ending
    setenv("STUB_MODE", "fail3", 1); sChunkIdx = 0; sEofAt = 4; sSwQueued = 0; sSwTotalFed = 0; sHandleCalls = 0;
    {
        AVCodecDecoder dec; dec.fVenusVideo = VenusVideoBridge::Create(AV_CODEC_ID_H264, 64, 64, NULL, 0); assert(dec.fVenusVideo != NULL);
        uint8_t out[64 * 64 * 4] = {}; int64 cnt = 0; media_header hdr = {}; renku_video_overlay_io io = {RENKU_VIDEO_OVERLAY_MAGIC, RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT | RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY, 0,0,0,0, 1, {42,0,0,0}};
        media_decode_info info = { &io, sizeof(io) };
        for (int f = 0; f < 4; f++) {
            assert(dec._DecodeVideo(out, &cnt, &hdr, &info) == B_OK && cnt == 1);
            assert(io.in_release_count == 0);
        }
        assert(dec.fVenusVideo == NULL && sHandleCalls == 4); // seamlessly decoded all 4 frames across fallback!
        assert(dec._DecodeVideo(out, &cnt, &hdr, &info) == B_LAST_BUFFER_ERROR);
    }
    // 2. Interlaced video (frame 1 arrives BGRA+interlaced with skipCpuCopy): re-decodes in NV12, clears skippedCpu, frame 2 continues cleanly!
    setenv("STUB_MODE", "interlaced", 1); sChunkIdx = 0; sEofAt = 3; sHandleCalls = 0;
    {
        AVCodecDecoder dec; dec.fVenusVideo = VenusVideoBridge::Create(AV_CODEC_ID_H264, 64, 64, NULL, 0);
        uint8_t out[64 * 64 * 4] = {}; int64 cnt = 0; media_header hdr = {}; renku_video_overlay_io io = {RENKU_VIDEO_OVERLAY_MAGIC, RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT | RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY, 0,0,0,0, 0, {}};
        media_decode_info info = { &io, sizeof(io) };
        assert(dec._DecodeVideo(out, &cnt, &hdr, &info) == B_OK && dec.fVenusInterlacedSeen && !dec.fVenusSkippedCpuCopy && dec.fVenusScanoutToken == 0 && sLastPixFmt == AV_PIX_FMT_NV12);
        assert(dec._DecodeVideo(out, &cnt, &hdr, &info) == B_OK && sLastPixFmt == AV_PIX_FMT_NV12);
    }
    // 3. Clean EOF preserves fVenusVideo across seek/loop back!
    setenv("STUB_MODE", "ok", 1); sChunkIdx = 0; sEofAt = 1; sHandleCalls = 0;
    {
        AVCodecDecoder dec; dec.fVenusVideo = VenusVideoBridge::Create(AV_CODEC_ID_H264, 64, 64, NULL, 0);
        uint8_t out[64 * 64 * 4] = {}; int64 cnt = 0; media_header hdr = {};
        assert(dec._DecodeVideo(out, &cnt, &hdr, NULL) == B_OK);
        assert(dec._DecodeVideo(out, &cnt, &hdr, NULL) == B_LAST_BUFFER_ERROR && dec.fVenusVideo != NULL);
        sChunkIdx = 0; dec.fVenusVideo->Reset();
        assert(dec._DecodeVideo(out, &cnt, &hdr, NULL) == B_OK && sHandleCalls == 2);
    }
    puts("venus_video_fallback_test: PASS"); return 0;
}
'''

# Strip unused tail of _DecodeNextVideoFrame? Keep exact extracted block
prog = '\n'.join([HOST_CPP, AVCODEC_CLASS, venus_block_src, decode_video_src, TESTS_MAIN])
with tempfile.TemporaryDirectory() as d:
    (pathlib.Path(d) / 'avcodec.h').write_text('/* mock */\n')
    (pathlib.Path(d) / 'SupportDefs.h').write_text('typedef uint32_t uint32;\n')
    (pathlib.Path(d) / 'stub.c').write_text(STUB_C)
    (pathlib.Path(d) / 'host.cpp').write_text(prog)
    so, exe = f'{d}/libvenus_stub.so', f'{d}/host'
    subprocess.run(['cc', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror', f'{d}/stub.c', '-o', so], check=True)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-fsanitize=address,undefined', f'-DVENUS_VIDEO_BRIDGE_PATH="{so}"',
        '-I', d, '-I', str(INC), '-I', str(OVERLAY_INC), f'{d}/host.cpp', '-ldl', '-lpthread', '-o', exe], check=True)
    subprocess.run([exe, 'bad'], env=dict(os.environ, STUB_BAD_ABI='1'), check=True)
    subprocess.run([exe], check=True)
