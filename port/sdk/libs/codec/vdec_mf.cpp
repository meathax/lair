/*
 * ps3recomp - cellVdec's decoder back end on Windows: the system's own H.264
 * decoder (the Media Foundation transform CLSID_CMSH264DecoderMFT), so a port
 * needs no FFmpeg DLLs. Same interface as vdec_ffmpeg.c, which stays the
 * back end when PS3RECOMP_FFMPEG_RUNTIME is built in.
 */
#if defined(_WIN32) && !defined(PS3RECOMP_FFMPEG_RUNTIME)

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps3emu/ps3types.h"   /* has templates: outside extern "C" */
extern "C" {
#include "vdec_ffmpeg.h"
}

static const CLSID kH264Decoder = { 0x62CE7E72, 0x4C71, 0x4D20, { 0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D } };
enum { CODEC_AVC = 1 };        /* CELL_VDEC_CODEC_TYPE_AVC */

template <class T> static void drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

struct SliceNote { u32 token; int type; int key; };

struct VdecFf {
    IMFTransform* mft = nullptr;
    IMFMediaBuffer* inbuf = nullptr;
    u32 inbuf_cap = 0;
    u32 w = 0, h = 0, crop_x = 0, crop_y = 0, stride = 0, coded_h = 0, ticks = 0;
    DWORD out_size = 0;
    bool out_provides = false, streaming = false;
    SliceNote notes[64] = {};
};

static bool mf_ready(void)
{
    /* Per thread: the decoder is opened on one and used on another. S_FALSE and
     * RPC_E_CHANGED_MODE are both fine. */
    static thread_local const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)com;
    static const bool ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    return ok;
}

/* Exp-Golomb read over at most a few bytes of a slice header. */
static u32 golomb(const u8* p, u32 n, u32* bit)
{
    u32 zeros = 0;
    while (*bit < n * 8 && !((p[*bit >> 3] >> (7 - (*bit & 7))) & 1)) { zeros++; (*bit)++; }
    (*bit)++;
    u32 v = 0;
    for (u32 i = 0; i < zeros && *bit < n * 8; i++, (*bit)++) v = v * 2 + ((p[*bit >> 3] >> (7 - (*bit & 7))) & 1);
    return (zeros < 31 ? (1u << zeros) - 1 : 0) + v;
}

/* Copy an Annex B access unit without the NAL units a decoder must ignore: the
 * forbidden_zero_bit set, or a type baseline/main/high do not use. Lair's movies
 * carry private data that way. The Windows transform does not look at the bit, so
 * private data that happens to look like type 5 came out as an extra picture. */
static u32 copy_valid_nals(u8* dst, const u8* au, u32 size)
{
    u32 out = 0, i = 0;
    int keep = -1;
    while (i < size) {
        u32 next = size;
        const u8* p = au + i + (keep >= 0 ? 3 : 0);
        while (p + 3 < au + size) {
            const u8* z = (const u8*)memchr(p, 1, (size_t)(au + size - 1 - p));
            if (!z) break;
            if (z - 2 >= au + i + (keep >= 0 ? 3 : 0) && !z[-1] && !z[-2]) { next = (u32)(z - 2 - au); break; }
            p = z + 1;
        }
        if (keep > 0) { memcpy(dst + out, au + i, next - i); out += next - i; }
        if (next >= size) break;
        const u8 h = au[next + 3];
        const u32 t = h & 31;
        keep = !(h & 0x80) && ((t >= 1 && t <= 12) || t == 19);
        i = next;
    }
    return out;
}

/* The AU's picture type (1 I, 2 P, 3 B) and whether it is an IDR. */
static SliceNote note_au(const u8* au, u32 size, u32 token)
{
    SliceNote n = { token, 0, 0 };
    for (u32 i = 0; i + 8 < size; i++) {
        if (au[i] || au[i + 1] || au[i + 2] != 1) continue;
        const u32 nal = au[i + 3] & 31;
        if (nal != 1 && nal != 5) { i += 3; continue; }
        u32 bit = 0;
        golomb(au + i + 4, size - i - 4 < 12 ? size - i - 4 : 12, &bit);          /* first_mb_in_slice */
        static const int kType[5] = { 2, 3, 1, 2, 1 };                              /* P B I SP SI */
        n.type = kType[golomb(au + i + 4, size - i - 4 < 12 ? size - i - 4 : 12, &bit) % 5];
        n.key = nal == 5;
        break;
    }
    return n;
}

static bool set_output_type(VdecFf* d)
{
    for (DWORD i = 0;; i++) {
        IMFMediaType* t = nullptr;
        if (FAILED(d->mft->GetOutputAvailableType(0, i, &t))) return false;
        GUID sub = {};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12) { t->Release(); continue; }
        UINT32 w = 0, h = 0, num = 0, den = 0;
        MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &num, &den);
        UINT32 stride_u = 0;
        if (FAILED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_u)) || (INT32)stride_u <= 0) stride_u = w;
        const u32 stride = stride_u < w ? w : stride_u;
        d->w = w; d->h = h; d->coded_h = h; d->stride = stride; d->crop_x = d->crop_y = 0;
        d->ticks = num && den ? (u32)((90000ull * den + num / 2) / num) : 0;
        MFVideoArea a = {}; UINT32 got = 0;
        if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&a, sizeof a, &got)) &&
            got >= sizeof a && a.OffsetX.value >= 0 && a.OffsetY.value >= 0 &&
            a.Area.cx > 0 && a.Area.cy > 0 &&
            (u32)a.OffsetX.value + (u32)a.Area.cx <= stride &&
            (u32)a.OffsetY.value + (u32)a.Area.cy <= h) {
            d->crop_x = (u32)a.OffsetX.value; d->crop_y = (u32)a.OffsetY.value;
            d->w = (u32)a.Area.cx; d->h = (u32)a.Area.cy;
        }
        const HRESULT hr = d->mft->SetOutputType(0, t, 0);
        t->Release();
        if (FAILED(hr)) return false;
        MFT_OUTPUT_STREAM_INFO si = {};
        d->mft->GetOutputStreamInfo(0, &si);
        d->out_size = si.cbSize ? si.cbSize : stride * h * 3 / 2;
        d->out_provides = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        return true;
    }
}

static void begin_stream(VdecFf* d)
{
    if (d->streaming) return;
    d->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    d->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    d->streaming = true;
}

extern "C" VdecFf* vdec_ff_open(u32 codec_type)
{
    if (codec_type != CODEC_AVC || !mf_ready()) return NULL;
    VdecFf* d = new VdecFf;
    HRESULT hr = CoCreateInstance(kH264Decoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d->mft));
    if (SUCCEEDED(hr)) {
        IMFAttributes* at = nullptr;
        if (SUCCEEDED(d->mft->GetAttributes(&at)) && at) {
            at->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);    /* pictures as soon as display order allows */
            at->Release();
        }
        IMFMediaType* t = nullptr;
        hr = MFCreateMediaType(&t);
        if (SUCCEEDED(hr) && t) {
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            hr = d->mft->SetInputType(0, t, 0);
            t->Release();
        }
        if (SUCCEEDED(hr) && !set_output_type(d)) hr = E_FAIL;
    }
    if (FAILED(hr)) {
        printf("[cellVdec] the Windows H.264 decoder is not available (0x%08lX)\n", (unsigned long)hr);
        vdec_ff_close(d);
        return NULL;
    }
    printf("[cellVdec] decoding with Media Foundation\n");
    return d;
}

extern "C" void vdec_ff_close(VdecFf* d)
{
    if (!d) return;
    drop(d->inbuf); drop(d->mft);
    delete d;
}

/* Hand over every picture the transform has ready. */
static void receive(VdecFf* d, vdec_ff_emit_fn emit, void* cb)
{
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER o = {};
        if (!d->out_provides) {
            IMFMediaBuffer* b = nullptr;
            if (FAILED(MFCreateSample(&o.pSample)) || FAILED(MFCreateMemoryBuffer(d->out_size, &b))) { drop(o.pSample); return; }
            o.pSample->AddBuffer(b);
            b->Release();
        }
        DWORD status = 0;
        const HRESULT hr = d->mft->ProcessOutput(0, 1, &o, &status);
        drop(o.pEvents);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            drop(o.pSample);
            if (!set_output_type(d)) return;
            continue;
        }
        if (FAILED(hr) || !o.pSample) { drop(o.pSample); return; }
        IMFMediaBuffer* b = nullptr;
        BYTE* src = nullptr; DWORD len = 0;
        if (SUCCEEDED(o.pSample->ConvertToContiguousBuffer(&b)) && SUCCEEDED(b->Lock(&src, nullptr, &len)) &&
            len >= d->stride * d->coded_h * 3 / 2) {
            VdecFfPicture pic; memset(&pic, 0, sizeof pic);
            const u32 w = d->w, h = d->h, cw = (w + 1) / 2, ch = (h + 1) / 2;
            pic.yuv = (u8*)malloc((size_t)w * h + 2 * (size_t)cw * ch);
            if (pic.yuv) {
                for (u32 y = 0; y < h; y++)
                    memcpy(pic.yuv + (size_t)y * w, src + (size_t)(y + d->crop_y) * d->stride + d->crop_x, w);
                u8 *u = pic.yuv + (size_t)w * h, *v = u + (size_t)cw * ch;
                const u8* uv = src + (size_t)d->coded_h * d->stride;
                for (u32 y = 0; y < ch; y++) {
                    const u8* r = uv + (size_t)(y + d->crop_y / 2) * d->stride + (d->crop_x & ~1u);
                    for (u32 x = 0; x < cw; x++) { *u++ = r[2 * x]; *v++ = r[2 * x + 1]; }
                }
                LONGLONG t = 0;
                o.pSample->GetSampleTime(&t);
                pic.token = (u32)(t / 1000);
                pic.width = w; pic.height = h; pic.frame_ticks = d->ticks;
                const SliceNote& n = d->notes[pic.token & 63];
                if (n.token == pic.token) { pic.pict_type = n.type; pic.key = n.key; }
                emit(cb, &pic);
            }
        }
        if (src) b->Unlock();
        drop(b); drop(o.pSample);
    }
}

extern "C" int vdec_ff_decode(VdecFf* d, const u8* au, u32 size, u32 token, vdec_ff_emit_fn emit, void* cb)
{
    if (!size) return 0;
    mf_ready();
    begin_stream(d);
    IMFSample* s = nullptr; IMFMediaBuffer* b = nullptr; BYTE* p = nullptr;
    if (FAILED(MFCreateSample(&s)) || FAILED(MFCreateMemoryBuffer(size, &b))) { drop(s); return -1; }
    if (FAILED(b->Lock(&p, nullptr, nullptr)) || !p) { drop(b); drop(s); return -1; }
    const u32 used = copy_valid_nals(p, au, size); b->Unlock(); b->SetCurrentLength(used);
    if (!used) { b->Release(); s->Release(); return -1; }
    s->AddBuffer(b);
    s->SetSampleTime((LONGLONG)token * 1000); s->SetSampleDuration(1000);
    d->notes[token & 63] = note_au(au, size, token);
    HRESULT hr = d->mft->ProcessInput(0, s, 0);
    if (hr == MF_E_NOTACCEPTING) { receive(d, emit, cb); hr = d->mft->ProcessInput(0, s, 0); }
    drop(b); drop(s);
    if (FAILED(hr)) printf("[cellVdec] AU %u did not decode (0x%08lX)\n", token, (unsigned long)hr);
    receive(d, emit, cb);
    return FAILED(hr) ? -1 : 0;
}

extern "C" void vdec_ff_drain(VdecFf* d, vdec_ff_emit_fn emit, void* cb)
{
    if (!d->streaming) return;
    mf_ready();
    d->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    d->mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    receive(d, emit, cb);
    vdec_ff_reset(d);
}

extern "C" void vdec_ff_reset(VdecFf* d)
{
    d->mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    d->streaming = false;
}

#endif
