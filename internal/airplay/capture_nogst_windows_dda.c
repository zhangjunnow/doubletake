//go:build cgo && no_gstreamer

// D3D11 Desktop Duplication capture with GPU aspect-preserving downscale,
// BGRA->NV12 conversion and cursor overlay. Falls back to the original GDI
// path when Desktop Duplication is unavailable.
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct DTWinDDA DTWinDDA;
DTWinDDA *dt_win_dda_open(int width, int height, int show_cursor);
int dt_win_dda_frame(DTWinDDA *dda, BYTE *nv12);
void dt_win_dda_close(DTWinDDA *dda);

#define DT_CURSOR_SIZE 64

#define DT_DDA_SHADER \
"cbuffer DDCB : register(b0) {\n" \
"  float2 desktopSize;\n" \
"  float2 targetSize;\n" \
"  float2 drawOffset;\n" \
"  float2 drawSize;\n" \
"  float2 cursorPos;\n" \
"  float2 cursorSize;\n" \
"  float cursorVisible;\n" \
"  float3 pad;\n" \
"};\n" \
"struct VS_IN { uint id : SV_VertexID; };\n" \
"struct VS_OUT { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n" \
"VS_OUT VS(VS_IN i) {\n" \
"  VS_OUT o;\n" \
"  float2 p = float2((i.id << 1) & 2, i.id & 2);\n" \
"  o.pos = float4(p * 2.0 - 1.0, 0, 1);\n" \
"  o.uv = float2(p.x, 1.0 - p.y);\n" \
"  return o;\n" \
"}\n" \
"Texture2D tex : register(t0);\n" \
"Texture2D cursorTex : register(t1);\n" \
"SamplerState samp : register(s0);\n" \
"SamplerState pointSamp : register(s1);\n" \
"float3 sampleDesktop(float2 uv) {\n" \
"  float2 outPx = uv * targetSize;\n" \
"  float2 d = (outPx - drawOffset) / drawSize;\n" \
"  if (d.x < 0 || d.x > 1 || d.y < 0 || d.y > 1) return float3(0.0625, 0, 0);\n" \
"  float3 c = tex.Sample(samp, d).rgb;\n" \
"  if (cursorVisible > 0.5) {\n" \
"    float2 r = (outPx - cursorPos) / cursorSize;\n" \
"    if (r.x >= 0 && r.x <= 1 && r.y >= 0 && r.y <= 1) {\n" \
"      float4 cur = cursorTex.Sample(pointSamp, r);\n" \
"      c = lerp(c, cur.rgb, cur.a);\n" \
"    }\n" \
"  }\n" \
"  return c;\n" \
"}\n" \
"float4 PS_Y(VS_OUT i) : SV_Target {\n" \
"  float3 c = sampleDesktop(i.uv);\n" \
"  float y = 0.257 * c.r + 0.504 * c.g + 0.098 * c.b + 0.0625;\n" \
"  return float4(y, 0, 0, 1);\n" \
"}\n" \
"float4 PS_UV(VS_OUT i) : SV_Target {\n" \
"  float3 c = sampleDesktop(i.uv);\n" \
"  float u = -0.148 * c.r - 0.291 * c.g + 0.439 * c.b + 0.5;\n" \
"  float v =  0.439 * c.r - 0.368 * c.g - 0.071 * c.b + 0.5;\n" \
"  return float4(u, v, 0, 1);\n" \
"}\n"

typedef struct DTCB {
    float desktopSize[2];
    float targetSize[2];
    float drawOffset[2];
    float drawSize[2];
    float cursorPos[2];
    float cursorSize[2];
    float cursorVisible;
    float pad[3];
} DTCB;

struct DTWinDDA {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dup;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *psy, *psuv;
    ID3D11SamplerState *samp, *point_samp;
    ID3D11RasterizerState *rs;
    ID3D11Buffer *cbuf;
    ID3D11RenderTargetView *rtv_y, *rtv_uv;
    ID3D11Texture2D *tex_y, *tex_uv, *stage_y, *stage_uv;
    ID3D11Texture2D *cursor_tex;
    ID3D11ShaderResourceView *cursor_srv;
    HDC cursor_dc;
    HBITMAP cursor_bmp;
    HGDIOBJ cursor_prev;
    BYTE *cursor_rgb;
    BYTE *last;
    size_t nv12_size;
    int width, height;
    int show_cursor;
    int lost;
    int frame_held; // AcquireNextFrame succeeded without a matching ReleaseFrame
};

static HRESULT dt_dda_compile(ID3D11Device *dev, const char *target,
        const char *name, ID3D11PixelShader **out) {
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(DT_DDA_SHADER, strlen(DT_DDA_SHADER), "dt_dda.hlsl",
        NULL, NULL, name, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        if (err) ID3D10Blob_Release(err);
        return hr;
    }
    hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(code),
        ID3D10Blob_GetBufferSize(code), NULL, out);
    if (code) ID3D10Blob_Release(code);
    return hr;
}

void dt_win_dda_close(DTWinDDA *d) {
    if (!d) return;
    int dbg = getenv("DOUBLETAKE_ENCODER_DEBUG") != NULL;
    // Unbind everything from the GPU pipeline before releasing objects:
    // releasing bound views leaves deferred destructions that this old AMD
    // Boot Camp driver dereferences after the memory is gone (0xc0000005).
    if (d->ctx) {
        ID3D11DeviceContext_ClearState(d->ctx);
        ID3D11DeviceContext_Flush(d->ctx);
    }
    if (dbg) fprintf(stderr, "[CLOSE] dda: state cleared\n");
    // ReleaseFrame with no acquired frame crashes the AMD Boot Camp DDX
    // driver (0xc0000005); only release a frame we actually hold.
    if (d->dup && d->frame_held) {
        IDXGIOutputDuplication_ReleaseFrame(d->dup);
        d->frame_held = 0;
    }
    if (d->dup) IDXGIOutputDuplication_Release(d->dup);
    if (dbg) fprintf(stderr, "[CLOSE] dda: dup released\n");
    if (d->rtv_y) ID3D11RenderTargetView_Release(d->rtv_y);
    if (d->rtv_uv) ID3D11RenderTargetView_Release(d->rtv_uv);
    if (d->tex_y) ID3D11Texture2D_Release(d->tex_y);
    if (d->tex_uv) ID3D11Texture2D_Release(d->tex_uv);
    if (d->stage_y) ID3D11Texture2D_Release(d->stage_y);
    if (d->stage_uv) ID3D11Texture2D_Release(d->stage_uv);
    if (d->cursor_srv) ID3D11ShaderResourceView_Release(d->cursor_srv);
    if (d->cursor_tex) ID3D11Texture2D_Release(d->cursor_tex);
    if (dbg) fprintf(stderr, "[CLOSE] dda: views+textures released\n");
    if (d->cbuf) ID3D11Buffer_Release(d->cbuf);
    if (d->psy) ID3D11PixelShader_Release(d->psy);
    if (d->psuv) ID3D11PixelShader_Release(d->psuv);
    if (d->vs) ID3D11VertexShader_Release(d->vs);
    if (d->point_samp) ID3D11SamplerState_Release(d->point_samp);
    if (d->samp) ID3D11SamplerState_Release(d->samp);
    if (d->rs) ID3D11RasterizerState_Release(d->rs);
    if (dbg) fprintf(stderr, "[CLOSE] dda: shaders+states released\n");
    if (d->cursor_prev && d->cursor_dc) SelectObject(d->cursor_dc, d->cursor_prev);
    if (d->cursor_bmp) DeleteObject(d->cursor_bmp);
    if (d->cursor_dc) DeleteDC(d->cursor_dc);
    if (dbg) fprintf(stderr, "[CLOSE] dda: cursor gdi released\n");
    if (d->ctx) ID3D11DeviceContext_Release(d->ctx);
    if (dbg) fprintf(stderr, "[CLOSE] dda: ctx released\n");
    if (d->dev) ID3D11Device_Release(d->dev);
    if (dbg) fprintf(stderr, "[CLOSE] dda: dev released\n");
    // cursor_rgb belongs to the DIB section (freed by DeleteObject above);
    // free()ing it again corrupts the heap and crashes in free/dtor.
    free(d->last);
    free(d);
    if (dbg) fprintf(stderr, "[CLOSE] dda: struct freed\n");
}

DTWinDDA *dt_win_dda_open(int width, int height, int show_cursor) {
    DTWinDDA *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->width = width;
    d->height = height;
    d->show_cursor = show_cursor;
    d->nv12_size = (size_t)width * height * 3 / 2;
    d->last = calloc(1, d->nv12_size);
    if (!d->last) goto fail;

    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
            &level, 1, D3D11_SDK_VERSION, &d->dev, NULL, &d->ctx))) goto fail;

    IDXGIDevice *dxdev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIOutput *output = NULL;
    IDXGIOutput1 *output1 = NULL;
    HRESULT hr = E_FAIL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(d->dev, &IID_IDXGIDevice, (void **)&dxdev))) {
        if (SUCCEEDED(IDXGIDevice_GetAdapter(dxdev, &adapter))) {
            if (SUCCEEDED(IDXGIAdapter_EnumOutputs(adapter, 0, &output))) {
                if (SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void **)&output1))) {
                    hr = IDXGIOutput1_DuplicateOutput(output1, (IUnknown *)d->dev, &d->dup);
                }
            }
        }
    }
    if (output1) IDXGIOutput1_Release(output1);
    if (output) IDXGIOutput_Release(output);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxdev) IDXGIDevice_Release(dxdev);
    if (FAILED(hr) || !d->dup) goto fail;

    ID3DBlob *vsblob = NULL;
    hr = D3DCompile(DT_DDA_SHADER, strlen(DT_DDA_SHADER), "dt_dda.hlsl",
        NULL, NULL, "VS", "vs_4_0", 0, 0, &vsblob, NULL);
    if (FAILED(hr)) goto fail;
    hr = ID3D11Device_CreateVertexShader(d->dev, ID3D10Blob_GetBufferPointer(vsblob),
        ID3D10Blob_GetBufferSize(vsblob), NULL, &d->vs);
    ID3D10Blob_Release(vsblob);
    if (FAILED(hr)) goto fail;
    if (FAILED(dt_dda_compile(d->dev, "ps_4_0", "PS_Y", &d->psy))) goto fail;
    if (FAILED(dt_dda_compile(d->dev, "ps_4_0", "PS_UV", &d->psuv))) goto fail;

    D3D11_SAMPLER_DESC sd = {0};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(ID3D11Device_CreateSamplerState(d->dev, &sd, &d->samp))) goto fail;
    sd.Filter = D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR;
    if (FAILED(ID3D11Device_CreateSamplerState(d->dev, &sd, &d->point_samp))) goto fail;

    D3D11_RASTERIZER_DESC rsd = {0};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    if (FAILED(ID3D11Device_CreateRasterizerState(d->dev, &rsd, &d->rs))) goto fail;

    D3D11_BUFFER_DESC bd = {0};
    bd.ByteWidth = sizeof(DTCB);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(ID3D11Device_CreateBuffer(d->dev, &bd, NULL, &d->cbuf))) goto fail;

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &d->tex_y))) goto fail;
    if (FAILED(ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)d->tex_y, NULL, &d->rtv_y))) goto fail;

    td.Width = width / 2; td.Height = height / 2; td.Format = DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &d->tex_uv))) goto fail;
    if (FAILED(ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)d->tex_uv, NULL, &d->rtv_uv))) goto fail;

    D3D11_TEXTURE2D_DESC st = td;
    st.Usage = D3D11_USAGE_STAGING; st.BindFlags = 0; st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &st, NULL, &d->stage_uv))) goto fail;
    st.Width = width; st.Height = height; st.Format = DXGI_FORMAT_R8_UNORM;
    if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &st, NULL, &d->stage_y))) goto fail;

    if (d->show_cursor) {
        d->cursor_dc = CreateCompatibleDC(NULL);
        BITMAPINFO ci = {0};
        ci.bmiHeader.biSize = sizeof(ci.bmiHeader);
        ci.bmiHeader.biWidth = DT_CURSOR_SIZE;
        ci.bmiHeader.biHeight = -DT_CURSOR_SIZE;
        ci.bmiHeader.biPlanes = 1;
        ci.bmiHeader.biBitCount = 32;
        ci.bmiHeader.biCompression = BI_RGB;
        d->cursor_bmp = CreateDIBSection(d->cursor_dc, &ci, DIB_RGB_COLORS, (void **)&d->cursor_rgb, NULL, 0);
        if (!d->cursor_dc || !d->cursor_bmp || !d->cursor_rgb) goto fail;
        d->cursor_prev = SelectObject(d->cursor_dc, d->cursor_bmp);

        D3D11_TEXTURE2D_DESC ctd = {0};
        ctd.Width = DT_CURSOR_SIZE; ctd.Height = DT_CURSOR_SIZE;
        ctd.MipLevels = 1; ctd.ArraySize = 1;
        ctd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        ctd.SampleDesc.Count = 1;
        ctd.Usage = D3D11_USAGE_DEFAULT;
        ctd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &ctd, NULL, &d->cursor_tex))) goto fail;
        if (FAILED(ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)d->cursor_tex, NULL, &d->cursor_srv))) goto fail;
    }
    return d;

fail:
    dt_win_dda_close(d);
    return NULL;
}

// Returns 0 on success (always writes a valid NV12 frame into nv12), -1 on
// unrecoverable Desktop Duplication loss (caller should fall back to GDI).
int dt_win_dda_frame(DTWinDDA *d, BYTE *nv12) {
    if (!d || d->lost) return -1;
    DXGI_OUTDUPL_FRAME_INFO fi;
    IDXGIResource *res = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(d->dup, 60, &fi, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        memcpy(nv12, d->last, d->nv12_size);
        return 0;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        d->lost = 1;
        return -1;
    }
    if (FAILED(hr) || !res) return -1;
    d->frame_held = 1;

    ID3D11Texture2D *desktop = NULL;
    hr = IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&desktop);
    if (SUCCEEDED(hr) && desktop) {
        D3D11_TEXTURE2D_DESC desc;
        ID3D11Texture2D_GetDesc(desktop, &desc);
        ID3D11ShaderResourceView *srv = NULL;
        hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)desktop, NULL, &srv);
        if (SUCCEEDED(hr)) {
            float dw = (float)desc.Width, dh = (float)desc.Height;
            float tw = (float)d->width, th = (float)d->height;
            float scale = tw / dw < th / dh ? tw / dw : th / dh;
            float draw_w = dw * scale, draw_h = dh * scale;
            float off_x = (tw - draw_w) / 2.0f, off_y = (th - draw_h) / 2.0f;
            DTCB cb = {0};
            cb.desktopSize[0] = dw; cb.desktopSize[1] = dh;
            cb.targetSize[0] = tw; cb.targetSize[1] = th;
            cb.drawOffset[0] = off_x; cb.drawOffset[1] = off_y;
            cb.drawSize[0] = draw_w; cb.drawSize[1] = draw_h;
            cb.cursorSize[0] = DT_CURSOR_SIZE; cb.cursorSize[1] = DT_CURSOR_SIZE;

            if (d->show_cursor) {
                CURSORINFO cursor = { .cbSize = sizeof(cursor) };
                if (GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING)) {
                    ICONINFO icon;
                    if (GetIconInfo(cursor.hCursor, &icon)) {
                        memset(d->cursor_rgb, 0, DT_CURSOR_SIZE * DT_CURSOR_SIZE * 4);
                        DrawIconEx(d->cursor_dc, 0, 0, cursor.hCursor,
                            DT_CURSOR_SIZE, DT_CURSOR_SIZE, 0, NULL, DI_NORMAL);
                        ID3D11DeviceContext_UpdateSubresource(d->ctx,
                            (ID3D11Resource *)d->cursor_tex, 0, NULL, d->cursor_rgb,
                            DT_CURSOR_SIZE * 4, 0);
                        cb.cursorPos[0] = off_x + (float)(cursor.ptScreenPos.x - (int)icon.xHotspot) * scale;
                        cb.cursorPos[1] = off_y + (float)(cursor.ptScreenPos.y - (int)icon.yHotspot) * scale;
                        cb.cursorVisible = 1.0f;
                        if (icon.hbmMask) DeleteObject(icon.hbmMask);
                        if (icon.hbmColor) DeleteObject(icon.hbmColor);
                    }
                }
            }
            ID3D11DeviceContext_UpdateSubresource(d->ctx, (ID3D11Resource *)d->cbuf, 0, NULL, &cb, 0, 0);

            ID3D11ShaderResourceView *nullsrv = NULL;
            ID3D11SamplerState *samps[2] = { d->samp, d->point_samp };
            ID3D11ShaderResourceView *srvs[2] = { srv, d->cursor_srv };
            D3D11_VIEWPORT vp = {0, 0, (FLOAT)d->width, (FLOAT)d->height, 0, 1};

            ID3D11DeviceContext_IASetPrimitiveTopology(d->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11DeviceContext_RSSetState(d->ctx, d->rs);
            ID3D11DeviceContext_PSSetSamplers(d->ctx, 0, 2, samps);
            ID3D11DeviceContext_PSSetShaderResources(d->ctx, 0, 2, srvs);
            ID3D11DeviceContext_PSSetConstantBuffers(d->ctx, 0, 1, &d->cbuf);
            ID3D11DeviceContext_VSSetShader(d->ctx, d->vs, NULL, 0);

            ID3D11DeviceContext_PSSetShader(d->ctx, d->psy, NULL, 0);
            ID3D11DeviceContext_OMSetRenderTargets(d->ctx, 1, &d->rtv_y, NULL);
            ID3D11DeviceContext_RSSetViewports(d->ctx, 1, &vp);
            ID3D11DeviceContext_Draw(d->ctx, 3, 0);

            vp.Width = (FLOAT)(d->width / 2); vp.Height = (FLOAT)(d->height / 2);
            ID3D11DeviceContext_PSSetShader(d->ctx, d->psuv, NULL, 0);
            ID3D11DeviceContext_OMSetRenderTargets(d->ctx, 1, &d->rtv_uv, NULL);
            ID3D11DeviceContext_RSSetViewports(d->ctx, 1, &vp);
            ID3D11DeviceContext_Draw(d->ctx, 3, 0);

            ID3D11DeviceContext_CopyResource(d->ctx, (ID3D11Resource *)d->stage_y, (ID3D11Resource *)d->tex_y);
            ID3D11DeviceContext_CopyResource(d->ctx, (ID3D11Resource *)d->stage_uv, (ID3D11Resource *)d->tex_uv);
            D3D11_MAPPED_SUBRESOURCE my, mu;
            if (SUCCEEDED(ID3D11DeviceContext_Map(d->ctx, (ID3D11Resource *)d->stage_y, 0, D3D11_MAP_READ, 0, &my)) &&
                SUCCEEDED(ID3D11DeviceContext_Map(d->ctx, (ID3D11Resource *)d->stage_uv, 0, D3D11_MAP_READ, 0, &mu))) {
                for (int y = 0; y < d->height; y++)
                    memcpy(nv12 + y * d->width, (BYTE *)my.pData + y * my.RowPitch, d->width);
                for (int y = 0; y < d->height / 2; y++)
                    memcpy(nv12 + d->width * d->height + y * d->width,
                           (BYTE *)mu.pData + y * mu.RowPitch, d->width);
                ID3D11DeviceContext_Unmap(d->ctx, (ID3D11Resource *)d->stage_y, 0);
                ID3D11DeviceContext_Unmap(d->ctx, (ID3D11Resource *)d->stage_uv, 0);
                memcpy(d->last, nv12, d->nv12_size);
            } else {
                memcpy(nv12, d->last, d->nv12_size);
            }
            ID3D11ShaderResourceView *nullsrvs[2] = { nullsrv, nullsrv };
            ID3D11DeviceContext_PSSetShaderResources(d->ctx, 0, 2, nullsrvs);
            ID3D11ShaderResourceView_Release(srv);
        } else {
            memcpy(nv12, d->last, d->nv12_size);
        }
        ID3D11Texture2D_Release(desktop);
    } else {
        memcpy(nv12, d->last, d->nv12_size);
    }
    IDXGIResource_Release(res);
    IDXGIOutputDuplication_ReleaseFrame(d->dup);
    d->frame_held = 0;
    return 0;
}
