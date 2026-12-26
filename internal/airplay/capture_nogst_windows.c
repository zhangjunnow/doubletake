//go:build cgo && no_gstreamer

#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <oleauto.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// GUID literals from codecapi.h: the STATIC_CODECAPI_* macros expand to a
// flat comma list, so the outer braces trigger -Wmissing-braces by design.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-braces"
static const GUID dt_AVEncCommonMeanBitRate = {STATIC_CODECAPI_AVEncCommonMeanBitRate};
static const GUID dt_AVEncVideoForceKeyFrame = {STATIC_CODECAPI_AVEncVideoForceKeyFrame};
#pragma GCC diagnostic pop

typedef struct DTWinDDA DTWinDDA;
DTWinDDA *dt_win_dda_open(int width, int height, int show_cursor);
int dt_win_dda_frame(DTWinDDA *dda, BYTE *nv12);
void dt_win_dda_close(DTWinDDA *dda);

typedef struct DTWinVideo DTWinVideo;
HRESULT dt_win_select_encoder(int width, int height, int fps, int bitrate, int gop,
        IMFTransform **encoder, ICodecAPI **controls, char *label, size_t label_len);
static HRESULT dt_win_gdi_open(DTWinVideo *video, int width, int height);
static void dt_win_gdi_release(DTWinVideo *video);
int32_t dt_win_video_output(DTWinVideo *video, const void **data, uint32_t *size, int64_t *pts,
        const void **config, uint32_t *config_size);

struct DTWinVideo {
    DTWinDDA *dda;
    int dda_retry_frames;
    IMFMediaEventGenerator *evgen;
    char encoder_name[256];
    IMFTransform *encoder;
    ICodecAPI *controls;
    BOOL mf_started;
    BOOL test;
    BOOL cursor;
    int width, height, fps;
    HDC screen, target;
    HBITMAP bitmap;
    HGDIOBJ previous;
    BYTE *rgb;
    BYTE *encoded;
    BYTE *last_nv12;
    size_t capacity;
    BYTE *configuration;
    UINT32 configuration_size;
    // Async MFT events observed out of order must be remembered, not dropped:
    // consuming NeedInput while waiting for HaveOutput deadlocks the pair.
    BOOL pending_input;
    BOOL pending_output;
};

static HRESULT dt_win_set(DTWinVideo *video, const GUID *key, UINT32 value) {
    if (!video->controls) return E_NOINTERFACE;
    VARIANT setting = {0};
    V_VT(&setting) = VT_UI4;
    V_UI4(&setting) = value;
    return ICodecAPI_SetValue(video->controls, key, &setting);
}

int dt_lowlatency_enabled = 0;
void dt_win_set_lowlatency(int v) { dt_lowlatency_enabled = v ? 1 : 0; }

// Power awareness for battery-driven quality presets: 1 = on battery,
// 0 = AC power, -1 = unknown (desktop or API unavailable).
int dt_win_on_battery(void) {
    SYSTEM_POWER_STATUS ps;
    if (!GetSystemPowerStatus(&ps)) return -1;
    if (ps.ACLineStatus == 1) return 0;
    if (ps.ACLineStatus == 0) return 1;
    return -1;
}

int32_t dt_win_bitrate(DTWinVideo *video, int bits) {
    // Mid-stream AVEncCommonMeanBitRate updates are safe for both stream
    // flavors (bitrate is not part of SPS/PPS, so no decoder-visible header
    // change). DOUBLETAKE_LOCK_BITRATE freezes the configuration entirely
    // for receiver-compatibility debugging.
    static int locked = -1;
    if (locked == -1) locked = getenv("DOUBLETAKE_LOCK_BITRATE") != NULL;
    if (locked) return 0;
    return dt_win_set(video, &dt_AVEncCommonMeanBitRate, (UINT32)bits);
}

int32_t dt_win_keyframe(DTWinVideo *video) {
    return dt_win_set(video, &dt_AVEncVideoForceKeyFrame, 1);
}

int dt_win_using_dda(DTWinVideo *video) {
    return video && video->dda ? 1 : 0;
}

// Poll an async MFT's event queue inline. The BeginGetEvent callback pump is
// not used at runtime: an AMD Boot Camp hardware MFT crashed on shutdown with
// the pump attached, while inline polling has been stable end to end.
// Events for the other direction are cached in video->pending_* instead of
// being dropped, otherwise the encoder waits for input while we wait for
// output and both sides stall.
static int dt_win_poll_event(DTWinVideo *video, MediaEventType want) {
    // Output polls must return quickly (drain calls them every frame when no
    // picture is ready yet); input polls can afford to wait for the driver.
    int budget = (want == METransformHaveOutput) ? 30 : 500;
    for (int waited = 0; waited <= budget; waited++) {
        if (want == METransformNeedInput && video->pending_input) {
            video->pending_input = FALSE;
            return 0;
        }
        if (want == METransformHaveOutput && video->pending_output) {
            video->pending_output = FALSE;
            return 0;
        }
        IMFMediaEvent *ev = NULL;
        HRESULT hr = IMFMediaEventGenerator_GetEvent(video->evgen, MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) { Sleep(1); continue; }
        if (FAILED(hr)) return -1;
        MediaEventType type = 0;
        IMFMediaEvent_GetType(ev, &type);
        IMFMediaEvent_Release(ev);
        if (type == METransformNeedInput) {
            if (want == METransformNeedInput) return 0;
            video->pending_input = TRUE;
            continue;
        }
        if (type == METransformHaveOutput) {
            if (want == METransformHaveOutput) return 0;
            video->pending_output = TRUE;
            continue;
        }
        if (type == MEError) return -2;
    }
    return -3;
}

const char *dt_win_encoder_name(DTWinVideo *video) {
    return video && video->encoder_name[0] ? video->encoder_name : "Media Foundation H.264";
}

void dt_win_video_close(DTWinVideo *video) {
    if (!video) return;
    int dbg = getenv("DOUBLETAKE_ENCODER_DEBUG") != NULL;
    if (dbg) fprintf(stderr, "[CLOSE] enter dda=%p enc=%p\n", (void*)video->dda, (void*)video->encoder);
    // Hand the sleep timers back to Windows before anything can fail below.
    SetThreadExecutionState(ES_CONTINUOUS);
    dt_win_dda_close(video->dda);
    if (dbg) fprintf(stderr, "[CLOSE] dda done\n");
    dt_win_gdi_release(video);
    if (video->controls) ICodecAPI_Release(video->controls);
    if (dbg) fprintf(stderr, "[CLOSE] codecapi done\n");
    if (video->encoder) {
        IMFTransform_ProcessMessage(video->encoder, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        if (dbg) fprintf(stderr, "[CLOSE] eos sent\n");
        // An async MFT that still owes us output frames crashed on Release
        // (0xc0000005): its worker thread was mid-callback when the object
        // went away. Retrieve everything it queued before letting go.
        for (int drained = 0; drained < 64; drained++) {
            const void *drain_data = NULL, *drain_config = NULL;
            uint32_t drain_size = 0, drain_config_size = 0;
            int64_t drain_pts = 0;
            int32_t drain_status = dt_win_video_output(video, &drain_data, &drain_size,
                &drain_pts, &drain_config, &drain_config_size);
            if (drain_status != 0 && drain_status != 2) break; // no more output
        }
        if (dbg) fprintf(stderr, "[CLOSE] drained\n");
        // Give async MFTs a beat to finish their drain before Release; a hard
        // Release while the driver is still streaming crashed (0xc0000005).
        Sleep(20);
        IMFTransform_ProcessMessage(video->encoder, MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        if (dbg) fprintf(stderr, "[CLOSE] end-streaming sent\n");
        IMFTransform_Release(video->encoder);
        if (dbg) fprintf(stderr, "[CLOSE] encoder released\n");
    }
    if (video->evgen) IMFMediaEventGenerator_Release(video->evgen);
    if (dbg) fprintf(stderr, "[CLOSE] evgen released\n");
    if (video->mf_started) MFShutdown();
    if (dbg) fprintf(stderr, "[CLOSE] MFShutdown done\n");
    CoUninitialize();
    if (dbg) fprintf(stderr, "[CLOSE] CoUninitialize done\n");
    free(video->encoded);
    free(video->last_nv12);
    video->last_nv12 = NULL;
    if (video->configuration) CoTaskMemFree(video->configuration);
    free(video);
}

DTWinVideo *dt_win_video_open(int width, int height, int fps, int bitrate,
        int test, int cursor, int gop, int32_t *status) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        *status = hr;
        return NULL;
    }
    DTWinVideo *video = calloc(1, sizeof(*video));
    if (!video) {
        CoUninitialize();
        *status = E_OUTOFMEMORY;
        return NULL;
    }
    video->width = width;
    video->height = height;
    video->fps = fps;
    video->test = test;
    video->cursor = cursor;
    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) goto fail;
    video->mf_started = TRUE;
    hr = dt_win_select_encoder(width, height, fps, bitrate, gop,
        &video->encoder, &video->controls,
        video->encoder_name, sizeof(video->encoder_name));
    if (FAILED(hr)) goto fail;
    // Async hardware MFTs drive input/output through their event queue.
    IMFTransform_QueryInterface(video->encoder, &IID_IMFMediaEventGenerator, (void **)&video->evgen);

    if (!test) {
        // Receiver-compat bisect: DOUBLETAKE_NO_DDA=1 forces the GDI capture
        // path (rawpatch3 era) even when Desktop Duplication is available.
        if (getenv("DOUBLETAKE_NO_DDA")) {
            video->dda = NULL;
        } else {
            video->dda = dt_win_dda_open(width, height, video->cursor);
        }
        if (!video->dda) {
            hr = dt_win_gdi_open(video, width, height);
            if (FAILED(hr)) goto fail;
        }
        // Freeze-frame fallback buffer: the last good NV12 frame, reused when
        // every live capture path fails for a frame (see dt_win_video_input).
        video->last_nv12 = malloc((size_t)width * height * 3 / 2);
    }
    // Mirroring needs the desktop alive: keep the display on and the system
    // awake for the whole session. An idle display-off would kill Desktop
    // Duplication mid-meeting; system sleep would tear down the session.
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    return video;

fail:
    *status = hr;
    dt_win_video_close(video);
    return NULL;
}

static void dt_win_gdi_release(DTWinVideo *video) {
    if (video->previous) SelectObject(video->target, video->previous);
    if (video->bitmap) DeleteObject(video->bitmap);
    if (video->target) DeleteDC(video->target);
    if (video->screen) ReleaseDC(NULL, video->screen);
    video->previous = NULL;
    video->bitmap = NULL;
    video->target = NULL;
    video->screen = NULL;
}

static HRESULT dt_win_gdi_open(DTWinVideo *video, int width, int height) {
    // DDA-loss retries can reach here repeatedly; release any handles from a
    // previous GDI stint so they don't accumulate until session close.
    dt_win_gdi_release(video);
    SetProcessDPIAware();
    video->screen = GetDC(NULL);
    if (!video->screen) return E_FAIL;
    video->target = CreateCompatibleDC(video->screen);
    BITMAPINFO info = {0};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    video->bitmap = CreateDIBSection(video->screen, &info, DIB_RGB_COLORS, (void **)&video->rgb, NULL, 0);
    if (!video->target || !video->bitmap) return E_OUTOFMEMORY;
    video->previous = SelectObject(video->target, video->bitmap);
    // COLORONCOLOR is far cheaper than HALFTONE for desktop scaling and
    // keeps small text crisper (HALFTONE blurs glyph edges on downscale).
    SetStretchBltMode(video->target, COLORONCOLOR);
    return S_OK;
}

static BOOL dt_win_screen(DTWinVideo *video) {
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw <= 0 || sh <= 0) return FALSE;
    int w = video->width, h = video->height;
    if (w * sh > h * sw) w = h * sw / sh;
    else h = w * sh / sw;
    int x = (video->width - w) / 2, y = (video->height - h) / 2;
    if (x || y) PatBlt(video->target, 0, 0, video->width, video->height, BLACKNESS);
    // CAPTUREBLT can disturb the local pointer on virtual display drivers.
    // Copy the desktop normally and draw the cursor only into our own bitmap.
    if (!StretchBlt(video->target, x, y, w, h, video->screen, 0, 0, sw, sh, SRCCOPY)) return FALSE;
    CURSORINFO cursor = { .cbSize = sizeof(cursor) };
    if (video->cursor && GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING) &&
        cursor.ptScreenPos.x >= 0 && cursor.ptScreenPos.x < sw && cursor.ptScreenPos.y >= 0 && cursor.ptScreenPos.y < sh) {
        ICONINFO icon;
        if (GetIconInfo(cursor.hCursor, &icon)) {
            DrawIconEx(video->target, x + cursor.ptScreenPos.x * w / sw - (int)icon.xHotspot,
                y + cursor.ptScreenPos.y * h / sh - (int)icon.yHotspot, cursor.hCursor,
                0, 0, 0, NULL, DI_NORMAL);
            if (icon.hbmMask) DeleteObject(icon.hbmMask);
            if (icon.hbmColor) DeleteObject(icon.hbmColor);
        }
    }
    GdiFlush();
    return TRUE;
}

// Convert the desktop DIB to studio-range BT.601 NV12.
static void dt_win_nv12(DTWinVideo *video, BYTE *nv12) {
    int w = video->width, h = video->height;
    BYTE *uv = nv12 + w * h;
    for (int y = 0; y < h; y += 2) {
        for (int x = 0; x < w; x += 2) {
            int r = 0, g = 0, b = 0;
            for (int row = 0; row < 2; row++) {
                for (int col = 0; col < 2; col++) {
                    int pixel = (y + row) * w + x + col;
                    const BYTE *bgra = video->rgb + 4 * pixel;
                    nv12[pixel] = 16 + ((66 * bgra[2] + 129 * bgra[1] + 25 * bgra[0] + 128) >> 8);
                    r += bgra[2]; g += bgra[1]; b += bgra[0];
                }
            }
            uv[x + y / 2 * w] = 128 + ((-38 * r - 74 * g + 112 * b + 512) >> 10);
            uv[x + y / 2 * w + 1] = 128 + ((112 * r - 94 * g - 18 * b + 512) >> 10);
        }
    }
}

int32_t dt_win_video_input(DTWinVideo *video, int64_t pts, int64_t duration, int number) {
    int encdbg = getenv("DOUBLETAKE_ENCODER_DEBUG") != NULL;
    int pr = 0;
    if (video->evgen) {
        pr = dt_win_poll_event(video, METransformNeedInput);
        if (pr != 0 && encdbg) fprintf(stderr, "[ENCDBG] input frame %d: poll NeedInput r=%d\n", number, pr);
        if (pr != 0) return E_FAIL;
    }
    int pixels = video->width * video->height;
    DWORD bytes = pixels * 3 / 2;
    IMFSample *sample = NULL;
    IMFMediaBuffer *buffer = NULL;
    BYTE *data = NULL;
    HRESULT hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(bytes, &buffer);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buffer, &data, NULL, NULL);
    if (SUCCEEDED(hr)) {
        if (video->test) {
            for (int y = 0; y < video->height; y++) {
                for (int x = 0; x < video->width; x++)
                    data[y * video->width + x] = ((x / 32 + y / 32 + number / 2) & 1) ? 188 : 54;
            }
            memset(data + pixels, 128, pixels / 2);
        } else if (video->dda || video->dda_retry_frames-- <= 0) {
            // A healthy DDA session captures this frame. A lost one (lock
            // screen, UAC secure desktop, display mode change) is transient:
            // retry Desktop Duplication about once per second instead of
            // dropping to GDI for the rest of the session.
            if (!video->dda) {
                video->dda = dt_win_dda_open(video->width, video->height, video->cursor);
                video->dda_retry_frames = video->fps > 0 ? video->fps : 60;
            }
            if (video->dda && dt_win_dda_frame(video->dda, data) == 0) {
                video->dda_retry_frames = 0;
                // DDA recovered after a GDI stint: hand back the idle GDI
                // handles right away instead of parking them until close.
                if (video->screen) dt_win_gdi_release(video);
            } else {
                if (video->dda) {
                    dt_win_dda_close(video->dda);
                    video->dda = NULL;
                }
                hr = dt_win_gdi_open(video, video->width, video->height);
                if (SUCCEEDED(hr)) {
                    if (dt_win_screen(video)) dt_win_nv12(video, data);
                    else hr = E_FAIL;
                }
            }
        } else if (dt_win_screen(video)) {
            dt_win_nv12(video, data);
        } else {
            hr = E_FAIL;
        }
        // Frame-freeze fallback: if every live capture path failed this frame
        // (DDA lost and GDI hiccupped together, e.g. during a graphics driver
        // event), hold the last good frame instead of killing the session.
        // A frozen picture for a beat is far better than a torn-down stream.
        if (SUCCEEDED(hr)) {
            if (video->last_nv12) memcpy(video->last_nv12, data, bytes);
        } else if (video->last_nv12) {
            memcpy(data, video->last_nv12, bytes);
            hr = S_OK;
        }
        IMFMediaBuffer_Unlock(buffer);
    }
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_SetCurrentLength(buffer, bytes);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(sample, buffer);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(sample, pts);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(sample, duration);
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessInput(video->encoder, 0, sample, 0);
    if (encdbg) fprintf(stderr, "[ENCDBG] input frame %d: ProcessInput hr=0x%08x pts=%lld\n", number, (unsigned)hr, (long long)pts);
    if (buffer) IMFMediaBuffer_Release(buffer);
    if (sample) IMFSample_Release(sample);
    return hr;
}

int32_t dt_win_video_output(DTWinVideo *video, const void **data, uint32_t *size, int64_t *pts,
        const void **config, uint32_t *config_size) {
    if (video->evgen && dt_win_poll_event(video, METransformHaveOutput) != 0) {
        if (getenv("DOUBLETAKE_ENCODER_DEBUG")) fprintf(stderr, "[ENCDBG] output: poll HaveOutput failed\n");
        return S_FALSE;
    }
    MFT_OUTPUT_STREAM_INFO info;
    HRESULT hr = IMFTransform_GetOutputStreamInfo(video->encoder, 0, &info);
    if (FAILED(hr)) return hr;
    DWORD status = 0, bytes = 0;
    IMFMediaBuffer *buffer = NULL;
    IMFSample *original = NULL;
    MFT_OUTPUT_DATA_BUFFER output = {0};
    if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
        hr = MFCreateSample(&original);
        if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(info.cbSize ? info.cbSize : (DWORD)(video->width * video->height * 2), &buffer);
        if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(original, buffer);
        if (buffer) IMFMediaBuffer_Release(buffer);
        buffer = NULL;
        output.pSample = original;
    }
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessOutput(video->encoder, 0, 1, &output, &status);
    if (getenv("DOUBLETAKE_ENCODER_DEBUG")) fprintf(stderr, "[ENCDBG] output: ProcessOutput hr=0x%08x\n", (unsigned)hr);
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) hr = S_FALSE;
    if (hr == S_OK && output.pSample) {
        hr = IMFSample_GetSampleTime(output.pSample, pts);
        if (SUCCEEDED(hr)) hr = IMFSample_ConvertToContiguousBuffer(output.pSample, &buffer);
        BYTE *sample = NULL;
        if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buffer, &sample, NULL, &bytes);
        if (SUCCEEDED(hr)) {
            if (bytes > video->capacity) {
                BYTE *replacement = realloc(video->encoded, bytes);
                if (!replacement) hr = E_OUTOFMEMORY;
                else {
                    video->encoded = replacement;
                    video->capacity = bytes;
                }
            }
            if (SUCCEEDED(hr) && bytes) {
                memcpy(video->encoded, sample, bytes);
                *data = video->encoded;
                *size = bytes;
            }
            IMFMediaBuffer_Unlock(buffer);
        }
    }
    if (output.pEvents) IMFCollection_Release(output.pEvents);
    if (buffer) IMFMediaBuffer_Release(buffer);
    if (output.pSample && output.pSample != original) IMFSample_Release(output.pSample);
    if (original) IMFSample_Release(original);
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        IMFMediaType *type = NULL;
        hr = IMFTransform_GetOutputAvailableType(video->encoder, 0, 0, &type);
        if (SUCCEEDED(hr)) hr = IMFTransform_SetOutputType(video->encoder, 0, type, 0);
        if (type) IMFMediaType_Release(type);
        if (SUCCEEDED(hr)) return 2; // retry output using the newly negotiated type
    }
    if (*size && !video->configuration) {
        IMFMediaType *type = NULL;
        if (SUCCEEDED(IMFTransform_GetOutputCurrentType(video->encoder, 0, &type))) {
            IMFMediaType_GetAllocatedBlob(type, &MF_MT_MPEG_SEQUENCE_HEADER, &video->configuration, &video->configuration_size);
            IMFMediaType_Release(type);
        }
    }
    *config = video->configuration;
    *config_size = video->configuration_size;
    return hr;
}

void dt_win_dimensions(int *width, int *height) {
    SetProcessDPIAware();
    *width = GetSystemMetrics(SM_CXSCREEN);
    *height = GetSystemMetrics(SM_CYSCREEN);
}
