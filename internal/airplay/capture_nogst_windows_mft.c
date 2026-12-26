//go:build cgo && no_gstreamer

// Hardware-first, benchmark-driven H.264 Media Foundation encoder selection.
// Probes hardware MFTs (including async QSV/NVENC/AMF), measures real encode
// speed, and falls back to Microsoft's software MFT when hardware is slower or
// unavailable.
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <d3d11.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const GUID dt_CMSH264EncoderMFT = {0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}};
static const GUID MFT_FRIENDLY_NAME_HINT = {0x29474689, 0x6DCD, 0x4399, {0x8A, 0x34, 0x12, 0xAB, 0x43, 0x6C, 0x99, 0xDB}};
// GUID literals from codecapi.h: the STATIC_CODECAPI_* macros expand to a
// flat comma list, so the outer braces trigger -Wmissing-braces by design.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-braces"
static const GUID dt_AVEncCommonMeanBitRate = {STATIC_CODECAPI_AVEncCommonMeanBitRate};
static const GUID dt_AVLowLatencyMode = {STATIC_CODECAPI_AVLowLatencyMode};
static const GUID dt_AVEncCommonRateControlMode = {STATIC_CODECAPI_AVEncCommonRateControlMode};
static const GUID dt_AVEncMPVGOPSize = {STATIC_CODECAPI_AVEncMPVGOPSize};
static const GUID dt_AVEncMPVDefaultBPictureCount = {STATIC_CODECAPI_AVEncMPVDefaultBPictureCount};
#pragma GCC diagnostic pop

// --- Encoder choice cache ---------------------------------------------------
// The per-connection benchmark (hardware enumeration + a few timed encodes)
// costs ~2-3s of connect time and always lands on the same encoder for the
// same hardware. The winner is persisted under LOCALAPPDATA and reused after
// a cheap configure-only validation; any failure falls back to the full
// benchmark. DOUBLETAKE_NO_ENCODER_CACHE bypasses it entirely.
static void dt_encoder_cache_path(char *out, size_t len) {
    out[0] = 0;
    const char *la = getenv("LOCALAPPDATA");
    if (!la || !la[0] || len < 300) return;
    snprintf(out, len, "%s\\doubletake-rawpatch\\encoder-cache.txt", la);
}

static int dt_encoder_cache_load(const char *key, char *kind, size_t kind_len,
        char *label, size_t label_len, double *ms) {
    char path[512];
    dt_encoder_cache_path(path, sizeof path);
    if (!path[0]) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[640];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char k[64] = {0}, knd[16] = {0}, lbl[256] = {0};
        double v = 0;
        if (sscanf(line, "%63[^|]|%15[^|]|%255[^|]|%lf", k, knd, lbl, &v) == 4 &&
                strcmp(k, key) == 0) {
            snprintf(kind, kind_len, "%s", knd);
            snprintf(label, label_len, "%s", lbl);
            *ms = v;
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static void dt_encoder_cache_store(const char *key, const char *kind,
        const char *label, double ms) {
    char path[512];
    dt_encoder_cache_path(path, sizeof path);
    if (!path[0]) return;
    // Best effort directory creation; fopen reports any real failure.
    char slash = 0;
    for (char *p = path; *p; p++) {
        if (*p == '\\') { *p = 0; CreateDirectoryA(path, NULL); *p = slash = '\\'; }
    }
    (void)slash;
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s|%s|%s|%.1f\n", key, kind, label, ms);
    fclose(f);
}

static HRESULT dt_mft_set_u32(ICodecAPI *c, const GUID *key, UINT32 v) {
    if (!c) return E_NOINTERFACE;
    VARIANT var = {0};
    V_VT(&var) = VT_UI4;
    V_UI4(&var) = v;
    return ICodecAPI_SetValue(c, key, &var);
}

static HRESULT dt_mft_type(IMFMediaType **out, const GUID *subtype, int width, int height,
        int fps, int bitrate, int is_output) {
    HRESULT hr = MFCreateMediaType(out);
    if (FAILED(hr)) return hr;
    IMFMediaType *t = *out;
    hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, subtype);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, ((UINT64)width << 32) | (UINT32)height);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_FRAME_RATE, ((UINT64)fps << 32) | 1);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_PIXEL_ASPECT_RATIO, (1ULL << 32) | 1);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr) && is_output) {
        hr = IMFMediaType_SetUINT32(t, &MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
        if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AVG_BITRATE, (UINT32)bitrate);
    }
    return hr;
}

// Hardware MFTs (AMD/QSV/NVENC on Boot Camp drivers included) usually refuse
// to configure with E_UNEXPECTED until an MF DXGI device manager is attached
// via MFT_MESSAGE_SET_D3D_MANAGER. Harmless for the software MFT.
static HRESULT dt_mft_set_d3d_manager(IMFTransform *enc) {
    HRESULT hr;
    ID3D11Device *dev = NULL;
    UINT token = 0;
    IMFDXGIDeviceManager *mgr = NULL;
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, fls, 4, D3D11_SDK_VERSION, &dev, NULL, NULL);
    if (FAILED(hr)) return hr;
    hr = MFCreateDXGIDeviceManager(&token, &mgr);
    if (SUCCEEDED(hr)) hr = IMFDXGIDeviceManager_ResetDevice(mgr, (IUnknown *)dev, token);
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessMessage(enc, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr);
    if (mgr) IMFDXGIDeviceManager_Release(mgr);
    if (dev) ID3D11Device_Release(dev);
    return hr;
}

static HRESULT dt_mft_configure_ex(IMFTransform *enc, int width, int height, int fps,
        int bitrate, int gop, ICodecAPI **controls_out, int with_d3d) {
    IMFAttributes *attrs = NULL;
    if (SUCCEEDED(IMFTransform_GetAttributes(enc, &attrs))) {
        IMFAttributes_SetUINT32(attrs, &MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        IMFAttributes_Release(attrs);
    }
    if (with_d3d) dt_mft_set_d3d_manager(enc);
    ICodecAPI *c = NULL;
    // Codec settings must be applied BEFORE the output media type is set:
    // the software MFT locks its GOP structure (including B-picture count)
    // when the type is committed, and later ICodecAPI writes return S_OK
    // while silently being ignored (observed as B-frame PTS reordering).
    // AMD (Boot Camp) hardware MFTs accept every ICodecAPI value yet fail all
    // subsequent ProcessOutput calls with E_UNEXPECTED when any of them is
    // applied; the bitrate is already carried in MF_MT_AVG_BITRATE, so skip
    // the codec API entirely on async hardware encoders.
    int is_hw_async = 0;
    {
        IMFAttributes *chk = NULL;
        if (SUCCEEDED(IMFTransform_GetAttributes(enc, &chk))) {
            UINT32 async = 0;
            if (SUCCEEDED(IMFAttributes_GetUINT32(chk, &MF_TRANSFORM_ASYNC, &async))) is_hw_async = async ? 1 : 0;
            IMFAttributes_Release(chk);
        }
    }
    if (!is_hw_async && SUCCEEDED(IMFTransform_QueryInterface(enc, &IID_ICodecAPI, (void **)&c))) {
        // The low-latency stream flavor (AVLowLatencyMode + CBR + no B-frames)
        // cuts sender latency to ~10 ms but produced a stream some TV decoders
        // refuse to render at all (verified on a Panasonic AirTunes/150.33:
        // session healthy, screen stuck on "loading"). B-frame defaults decode
        // everywhere, so it is strictly opt-in via dt_lowlatency_enabled
        // (driven from Go; os.Setenv does not reach C getenv on Windows).
        extern int dt_lowlatency_enabled;
        int enable_all = dt_lowlatency_enabled;
        int no_lowl = getenv("DOUBLETAKE_NO_LOWLATENCY") != NULL;
        int no_bf = getenv("DOUBLETAKE_NO_BPICT") != NULL;
        HRESULT r1 = 0, r2 = 0, r3 = 0, r4 = 0, r5 = 0;
        if (enable_all) {
            VARIANT ll = {0};
            V_VT(&ll) = VT_BOOL; V_BOOL(&ll) = VARIANT_TRUE;
            if (!no_lowl) r1 = ICodecAPI_SetValue(c, &dt_AVLowLatencyMode, &ll);
            r2 = dt_mft_set_u32(c, &dt_AVEncCommonMeanBitRate, (UINT32)bitrate);
            r3 = dt_mft_set_u32(c, &dt_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
            r4 = dt_mft_set_u32(c, &dt_AVEncMPVGOPSize, (UINT32)gop);
            if (!no_bf) r5 = dt_mft_set_u32(c, &dt_AVEncMPVDefaultBPictureCount, 0);
        }
        fprintf(stderr, "[ENCDBG]   codecapi: lowlat=0x%08x bitrate=0x%08x cbr=0x%08x gop=0x%08x bpict=0x%08x\n",
            (unsigned)r1, (unsigned)r2, (unsigned)r3, (unsigned)r4, (unsigned)r5);
    }
    IMFMediaType *in = NULL, *out = NULL;
    HRESULT hr = dt_mft_type(&out, &MFVideoFormat_H264, width, height, fps, bitrate, 1);
    if (SUCCEEDED(hr)) hr = dt_mft_type(&in, &MFVideoFormat_NV12, width, height, fps, bitrate, 0);
    if (SUCCEEDED(hr)) hr = IMFTransform_SetOutputType(enc, 0, out, 0);
    if (SUCCEEDED(hr)) hr = IMFTransform_SetInputType(enc, 0, in, 0);
    if (FAILED(hr)) {
        if (in) { IMFMediaType_Release(in); in = NULL; }
        if (out) { IMFMediaType_Release(out); out = NULL; }
        hr = dt_mft_type(&in, &MFVideoFormat_NV12, width, height, fps, bitrate, 0);
        if (SUCCEEDED(hr)) hr = IMFTransform_SetInputType(enc, 0, in, 0);
        if (SUCCEEDED(hr)) hr = dt_mft_type(&out, &MFVideoFormat_H264, width, height, fps, bitrate, 1);
        if (SUCCEEDED(hr)) hr = IMFTransform_SetOutputType(enc, 0, out, 0);
    }
    if (in) IMFMediaType_Release(in);
    if (out) IMFMediaType_Release(out);
    if (FAILED(hr)) return hr;
    *controls_out = c;
    hr = IMFTransform_ProcessMessage(enc, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessMessage(enc, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return hr;
}

// Encode synthetic NV12 frames to measure steady-state per-frame cost.
// Async MFTs are polled inline; the callback pump is attached later for the
// live encode path only (a pending BeginGetEvent forbids direct GetEvent).
static HRESULT dt_mft_benchmark(IMFTransform *enc, int is_async, int width, int height,
        int fps, double *steady_ms) {
    IMFMediaEventGenerator *gen = NULL;
    if (is_async) IMFTransform_QueryInterface(enc, &IID_IMFMediaEventGenerator, (void **)&gen);
    size_t nbytes = (size_t)width * height * 3 / 2;
    BYTE *fr = calloc(1, nbytes);
    if (!fr) { if (gen) IMFMediaEventGenerator_Release(gen); return E_OUTOFMEMORY; }
    memset(fr, 0x80, nbytes);
    LARGE_INTEGER freq, t0all, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0all);
    double total = 0;
    HRESULT lasterr = S_OK;
    int outs = 0;
    for (int i = 0; i < 6; i++) {
        if (gen) {
            int waited = 0;
            int wr = -3;
            while (waited <= 500) {
                IMFMediaEvent *ev = NULL;
                HRESULT ghr = IMFMediaEventGenerator_GetEvent(gen, MF_EVENT_FLAG_NO_WAIT, &ev);
                if (ghr == MF_E_NO_EVENTS_AVAILABLE) { Sleep(1); waited += 2; continue; }
                if (FAILED(ghr)) { wr = -1; break; }
                MediaEventType t = 0;
                IMFMediaEvent_GetType(ev, &t);
                IMFMediaEvent_Release(ev);
                if (t == METransformNeedInput) { wr = 0; break; }
                if (t == MEError) { wr = -2; break; }
            }
            if (wr != 0) { lasterr = E_FAIL; goto done; }
        }
        IMFSample *s = NULL;
        IMFMediaBuffer *b = NULL;
        BYTE *d = NULL;
        MFCreateSample(&s);
        MFCreateMemoryBuffer((DWORD)nbytes, &b);
        IMFMediaBuffer_Lock(b, &d, NULL, NULL);
        memcpy(d, fr, nbytes);
        IMFMediaBuffer_Unlock(b);
        IMFMediaBuffer_SetCurrentLength(b, (DWORD)nbytes);
        IMFSample_AddBuffer(s, b);
        IMFSample_SetSampleTime(s, (LONGLONG)i * 10000000 / fps);
        IMFSample_SetSampleDuration(s, 10000000 / fps);
        QueryPerformanceCounter(&t0all);
        HRESULT phr = IMFTransform_ProcessInput(enc, 0, s, 0);
        IMFMediaBuffer_Release(b);
        IMFSample_Release(s);
        if (FAILED(phr)) { lasterr = phr; goto done; }
        int got = 0;
        for (;;) {
            if (gen) {
                int waited = 0;
                int wo = -3;
                while (waited <= 500) {
                    IMFMediaEvent *ev = NULL;
                    HRESULT ghr = IMFMediaEventGenerator_GetEvent(gen, MF_EVENT_FLAG_NO_WAIT, &ev);
                    if (ghr == MF_E_NO_EVENTS_AVAILABLE) { Sleep(1); waited += 2; continue; }
                    if (FAILED(ghr)) { wo = -1; break; }
                    MediaEventType t = 0;
                    IMFMediaEvent_GetType(ev, &t);
                    IMFMediaEvent_Release(ev);
                    if (t == METransformHaveOutput) { wo = 0; break; }
                    if (t == METransformNeedInput) { continue; }
                    if (t == MEError) { wo = -2; break; }
                }
                if (wo != 0) break; // no output pending; move to next input
            }
            MFT_OUTPUT_DATA_BUFFER ob = {0};
            IMFSample *os = NULL;
            IMFMediaBuffer *obuf = NULL;
            MFCreateSample(&os);
            MFCreateMemoryBuffer((DWORD)(width * height * 2), &obuf);
            IMFSample_AddBuffer(os, obuf);
            IMFMediaBuffer_Release(obuf);
            ob.pSample = os;
            DWORD st = 0;
            HRESULT ohr = IMFTransform_ProcessOutput(enc, 0, 1, &ob, &st);
            if (ohr == MF_E_TRANSFORM_NEED_MORE_INPUT) { IMFSample_Release(os); break; }
            if (FAILED(ohr)) { IMFSample_Release(os); lasterr = ohr; goto done; }
            if (ob.pEvents) IMFCollection_Release(ob.pEvents);
            IMFSample_Release(os);
            got++;
        }
        QueryPerformanceCounter(&t1);
        if (got > 0 && i >= 2) total += (double)(t1.QuadPart - t0all.QuadPart) * 1000.0 / (double)freq.QuadPart;
        outs += got;
    }
done:
    free(fr);
    if (gen) IMFMediaEventGenerator_Release(gen);
    if (SUCCEEDED(lasterr)) *steady_ms = (outs > 4) ? total / 4.0 : 5.0;
    return lasterr;
}

static void dt_mft_friendly_name(IMFActivate *act, char *out, size_t len) {
    WCHAR w[256] = {0};
    UINT32 written = 0;
    if (SUCCEEDED(IMFActivate_GetString(act, &MFT_FRIENDLY_NAME_HINT, w, 256, &written)) && written > 1) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)len, NULL, NULL);
    } else {
        strncpy(out, "Hardware H.264 MFT", len - 1);
        out[len - 1] = 0;
    }
}

// Selects the best usable encoder. Returns S_OK with *encoder/*controls
// (cb is NULL for synchronous MFTs) and a human-readable label in *label.
HRESULT dt_win_select_encoder(int width, int height, int fps, int bitrate, int gop,
        IMFTransform **encoder, ICodecAPI **controls, char *label, size_t label_len) {
    const char *mode = getenv("DOUBLETAKE_ENCODER");
    int force_hw = mode && _stricmp(mode, "hw") == 0;
    int force_sw = mode && _stricmp(mode, "sw") == 0;
    int enc_debug = getenv("DOUBLETAKE_ENCODER_DEBUG") != NULL;
    int use_cache = !force_hw && !force_sw && !enc_debug && getenv("DOUBLETAKE_NO_ENCODER_CACHE") == NULL;
    char cache_key[64];
    snprintf(cache_key, sizeof cache_key, "%dx%d@%d", width, height, fps);
    *encoder = NULL; *controls = NULL;
    label[0] = 0;

    if (use_cache) {
        char kind[16] = {0}, cached_label[256] = {0};
        double cached_ms = 0;
        if (dt_encoder_cache_load(cache_key, kind, sizeof kind, cached_label, sizeof cached_label, &cached_ms)) {
            if (strcmp(kind, "SW") == 0) {
                IMFTransform *enc = NULL;
                ICodecAPI *ctrl = NULL;
                if (SUCCEEDED(CoCreateInstance(&dt_CMSH264EncoderMFT, NULL, CLSCTX_INPROC_SERVER,
                        &IID_IMFTransform, (void **)&enc)) && enc &&
                        SUCCEEDED(dt_mft_configure_ex(enc, width, height, fps, bitrate, gop, &ctrl, 0))) {
                    *encoder = enc; *controls = ctrl;
                    snprintf(label, label_len, "SW Microsoft H.264 MFT (cached %.1fms/frame)", cached_ms);
                    return S_OK;
                }
                if (ctrl) ICodecAPI_Release(ctrl);
                if (enc) IMFTransform_Release(enc);
            } else if (strcmp(kind, "HW") == 0) {
                MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_NV12 };
                MFT_REGISTER_TYPE_INFO out = { MFMediaType_Video, MFVideoFormat_H264 };
                IMFActivate **acts = NULL;
                UINT32 count = 0;
                if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                        &in, &out, &acts, &count))) {
                    for (UINT32 i = 0; i < count; i++) {
                        char nm[256] = {0};
                        dt_mft_friendly_name(acts[i], nm, sizeof nm);
                        if (strcmp(nm, cached_label) != 0) continue;
                        IMFTransform *enc = NULL;
                        if (FAILED(IMFActivate_ActivateObject(acts[i], &IID_IMFTransform, (void **)&enc)) || !enc) continue;
                        ICodecAPI *ctrl = NULL;
                        if (SUCCEEDED(dt_mft_configure_ex(enc, width, height, fps, bitrate, gop, &ctrl, 1))) {
                            *encoder = enc; *controls = ctrl;
                            snprintf(label, label_len, "HW %s (cached %.1fms/frame)", cached_label, cached_ms);
                            for (UINT32 j = 0; j < count; j++) IMFActivate_Release(acts[j]);
                            CoTaskMemFree(acts);
                            return S_OK;
                        }
                        if (ctrl) ICodecAPI_Release(ctrl);
                        IMFTransform_Release(enc);
                    }
                    for (UINT32 i = 0; i < count; i++) IMFActivate_Release(acts[i]);
                    CoTaskMemFree(acts);
                }
            }
        }
    }

    double best_hw_ms = 1e9;
    IMFTransform *best_hw = NULL;
    ICodecAPI *best_hw_ctrl = NULL;
    char best_hw_name[256] = {0};

    if (!force_sw) {
        MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_NV12 };
        MFT_REGISTER_TYPE_INFO out = { MFMediaType_Video, MFVideoFormat_H264 };
        IMFActivate **acts = NULL;
        UINT32 count = 0;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                &in, &out, &acts, &count))) {
            for (UINT32 i = 0; i < count; i++) {
                IMFTransform *enc = NULL;
                if (FAILED(IMFActivate_ActivateObject(acts[i], &IID_IMFTransform, (void **)&enc)) || !enc) continue;
                ICodecAPI *ctrl = NULL;
                HRESULT ch = dt_mft_configure_ex(enc, width, height, fps, bitrate, gop, &ctrl, 1);
                if (FAILED(ch)) {
                    if (enc_debug) fprintf(stderr, "[ENCDBG] HW[%u] configure failed 0x%08x\n", i, (unsigned)ch);
                    IMFTransform_Release(enc);
                    continue;
                }
                IMFAttributes *attrs = NULL;
                UINT32 is_async = 0;
                if (SUCCEEDED(IMFTransform_GetAttributes(enc, &attrs))) {
                    IMFAttributes_GetUINT32(attrs, &MF_TRANSFORM_ASYNC, &is_async);
                    IMFAttributes_Release(attrs);
                }
                double ms = 0;
                HRESULT bh = dt_mft_benchmark(enc, is_async ? 1 : 0, width, height, fps, &ms);
                if (enc_debug) {
                    char nm[256] = {0};
                    dt_mft_friendly_name(acts[i], nm, sizeof(nm));
                    fprintf(stderr, "[ENCDBG] HW[%u] %s async=%u benchmark hr=0x%08x ms=%.1f\n",
                        i, nm, is_async, (unsigned)bh, ms);
                }
                if (SUCCEEDED(bh) && ms > 0 && ms < best_hw_ms) {
                    if (best_hw) {
                        IMFTransform_Release(best_hw);
                        if (best_hw_ctrl) ICodecAPI_Release(best_hw_ctrl);
                    }
                    best_hw = enc;
                    best_hw_ctrl = ctrl;
                    best_hw_ms = ms;
                    dt_mft_friendly_name(acts[i], best_hw_name, sizeof(best_hw_name));
                } else {
                    if (ctrl) ICodecAPI_Release(ctrl);
                    IMFTransform_Release(enc);
                }
            }
            for (UINT32 i = 0; i < count; i++) IMFActivate_Release(acts[i]);
            CoTaskMemFree(acts);
        }
    }

    double sw_ms = 1e9;
    IMFTransform *sw = NULL;
    ICodecAPI *sw_ctrl = NULL;
    if (!force_hw || !best_hw) {
        HRESULT hr = CoCreateInstance(&dt_CMSH264EncoderMFT, NULL, CLSCTX_INPROC_SERVER,
            &IID_IMFTransform, (void **)&sw);
        if (SUCCEEDED(hr) && sw) {
            if (SUCCEEDED(dt_mft_configure_ex(sw, width, height, fps, bitrate, gop, &sw_ctrl, 0))) {
                double ms = 0;
                if (SUCCEEDED(dt_mft_benchmark(sw, 0, width, height, fps, &ms))) sw_ms = ms;
                if (enc_debug) fprintf(stderr, "[ENCDBG] SW benchmark hr=0x%08x ms=%.1f\n", (unsigned)S_OK, ms);
            } else if (enc_debug) {
                fprintf(stderr, "[ENCDBG] SW configure failed\n");
            }
        }
    }

    int choose_hw = 0;
    if (best_hw) {
        if (force_hw) choose_hw = 1;
        else if (!sw) choose_hw = 1;
        else if (sw_ms >= 1e8) choose_hw = 1;
        else choose_hw = (best_hw_ms <= sw_ms * 1.25);
    }
    if (choose_hw) {
        // No runtime callback pump: the live encode path drives async MFTs via
        // inline event polling (dt_win_poll_event in capture_nogst_windows.c).
        *encoder = best_hw;
        *controls = best_hw_ctrl;
        snprintf(label, label_len, "HW %s (%.1fms/frame)", best_hw_name, best_hw_ms);
        if (use_cache) dt_encoder_cache_store(cache_key, "HW", best_hw_name, best_hw_ms);
        if (sw) { if (sw_ctrl) ICodecAPI_Release(sw_ctrl); IMFTransform_Release(sw); }
        return S_OK;
    }
    if (best_hw) {
        IMFTransform_Release(best_hw);
        if (best_hw_ctrl) ICodecAPI_Release(best_hw_ctrl);
    }
    if (sw && sw_ms < 1e8) {
        *encoder = sw;
        *controls = sw_ctrl;
        snprintf(label, label_len, "SW Microsoft H.264 MFT (%.1fms/frame)", sw_ms);
        if (use_cache) dt_encoder_cache_store(cache_key, "SW", "Microsoft H.264 MFT", sw_ms);
        return S_OK;
    }
    if (sw) { if (sw_ctrl) ICodecAPI_Release(sw_ctrl); IMFTransform_Release(sw); }
    return E_FAIL;
}
