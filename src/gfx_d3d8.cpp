// The Direct3D 8 half of gfx.h -- what BF1942 runs on.
//
// This is BF42Gauges' proven save/restore, moved here out of overlay.cpp when
// the project grew a second game. The logic is unchanged: read back everything
// we are about to touch, install our own 2D state, draw, put it all back.
//
// The D3D9 backend is the same shape and the differences are documented there.

#include "common.h"
#include "gfx.h"
#include "d3d8mini.h"
#include <string.h>

struct Vtx { float x, y, z, rhw; DWORD color; float u, v; };
static const DWORD kFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

const char* Gfx_BackendName() { return "d3d8"; }

static inline IDirect3DDevice8* Dev(GfxDevice* d) { return (IDirect3DDevice8*)d; }

// ---------------------------------------------------------------- state

struct SavedState {
    DWORD vs, ps;
    IDirect3DVertexBuffer8* stream; UINT streamStride;
    IDirect3DIndexBuffer8*  indices; UINT baseVertex;
    IDirect3DBaseTexture8*  tex0;
    D3DVIEWPORT8 vp;
    DWORD rs[18];
    DWORD ts0[13];
    DWORD ts1colorop, ts1alphaop;
};

static const D3DRENDERSTATETYPE kSavedRS[18] = {
    D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHATESTENABLE, D3DRS_SRCBLEND,
    D3DRS_DESTBLEND, D3DRS_CULLMODE, D3DRS_ALPHABLENDENABLE, D3DRS_FOGENABLE,
    D3DRS_SPECULARENABLE, D3DRS_STENCILENABLE, D3DRS_CLIPPING, D3DRS_LIGHTING,
    D3DRS_COLORVERTEX, D3DRS_VERTEXBLEND, D3DRS_CLIPPLANEENABLE,
    D3DRS_COLORWRITEENABLE, D3DRS_BLENDOP, D3DRS_SHADEMODE
};

// D3D8 keeps filtering and addressing in the texture stage; D3D9 moved them to
// sampler states, which is the single biggest difference between the backends.
static const D3DTEXTURESTAGESTATETYPE kSavedTS[13] = {
    D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_COLORARG2,
    D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2,
    D3DTSS_TEXCOORDINDEX, D3DTSS_ADDRESSU, D3DTSS_ADDRESSV,
    D3DTSS_MAGFILTER, D3DTSS_MINFILTER, D3DTSS_MIPFILTER,
    D3DTSS_TEXTURETRANSFORMFLAGS
};

static SavedState g_saved;
static bool       g_inFrame = false;

bool Gfx_Begin(GfxDevice* gd, unsigned* outW, unsigned* outH)
{
    IDirect3DDevice8* d = Dev(gd);
    if (!d || g_inFrame) return false;

    // The back buffer is the only reliable source for the real resolution --
    // the viewport may be anything the game left behind.
    IDirect3DSurface8* bb = NULL;
    if (FAILED(d->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return false;
    D3DSURFACE_DESC desc;
    const HRESULT hr = bb->GetDesc(&desc);
    bb->Release();
    if (FAILED(hr)) return false;
    if (outW) *outW = desc.Width;
    if (outH) *outH = desc.Height;

    SavedState& s = g_saved;
    d->GetVertexShader(&s.vs);
    d->GetPixelShader(&s.ps);
    s.stream = NULL;  d->GetStreamSource(0, &s.stream, &s.streamStride);
    s.indices = NULL; d->GetIndices(&s.indices, &s.baseVertex);
    s.tex0 = NULL;    d->GetTexture(0, &s.tex0);
    d->GetViewport(&s.vp);
    for (int i = 0; i < 18; i++) d->GetRenderState(kSavedRS[i], &s.rs[i]);
    for (int i = 0; i < 13; i++) d->GetTextureStageState(0, kSavedTS[i], &s.ts0[i]);
    d->GetTextureStageState(1, D3DTSS_COLOROP, &s.ts1colorop);
    d->GetTextureStageState(1, D3DTSS_ALPHAOP, &s.ts1alphaop);

    D3DVIEWPORT8 vp = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
    d->SetViewport(&vp);

    d->SetPixelShader(0);
    d->SetVertexShader(kFVF);          // D3D9 calls this SetFVF
    d->SetTexture(1, NULL);

    d->SetRenderState(D3DRS_ZENABLE,            FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE,       FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE,    FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE,   TRUE);
    d->SetRenderState(D3DRS_BLENDOP,            D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SRCBLEND,           D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND,          D3DBLEND_INVSRCALPHA);
    d->SetRenderState(D3DRS_CULLMODE,           D3DCULL_NONE);
    d->SetRenderState(D3DRS_FOGENABLE,          FALSE);
    d->SetRenderState(D3DRS_SPECULARENABLE,     FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE,      FALSE);
    d->SetRenderState(D3DRS_CLIPPING,           TRUE);
    d->SetRenderState(D3DRS_LIGHTING,           FALSE);
    d->SetRenderState(D3DRS_COLORVERTEX,        TRUE);
    d->SetRenderState(D3DRS_VERTEXBLEND,        0);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE,    0);
    d->SetRenderState(D3DRS_COLORWRITEENABLE,   D3DCOLORWRITEENABLE_ALL);
    d->SetRenderState(D3DRS_SHADEMODE,          D3DSHADE_GOURAUD);

    d->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(0, D3DTSS_ADDRESSU,  D3DTADDRESS_CLAMP);
    d->SetTextureStageState(0, D3DTSS_ADDRESSV,  D3DTADDRESS_CLAMP);
    d->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
    d->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
    d->SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_COLOROP,   D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP,   D3DTOP_DISABLE);

    g_inFrame = true;
    return true;
}

void Gfx_End(GfxDevice* gd)
{
    IDirect3DDevice8* d = Dev(gd);
    if (!d || !g_inFrame) return;
    SavedState& s = g_saved;

    for (int i = 0; i < 18; i++) d->SetRenderState(kSavedRS[i], s.rs[i]);
    for (int i = 0; i < 13; i++) d->SetTextureStageState(0, kSavedTS[i], s.ts0[i]);
    d->SetTextureStageState(1, D3DTSS_COLOROP, s.ts1colorop);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, s.ts1alphaop);
    d->SetViewport(&s.vp);
    d->SetTexture(0, s.tex0);
    if (s.tex0) s.tex0->Release();
    d->SetIndices(s.indices, s.baseVertex);
    if (s.indices) s.indices->Release();
    d->SetStreamSource(0, s.stream, s.streamStride);
    if (s.stream) s.stream->Release();
    d->SetPixelShader(s.ps);
    d->SetVertexShader(s.vs);

    g_inFrame = false;
}

// ---------------------------------------------------------------- drawing

void Gfx_FillRect(GfxDevice* gd, float x, float y, float w, float h, DWORD c)
{
    IDirect3DDevice8* d = Dev(gd);
    if (!d || w <= 0.0f || h <= 0.0f) return;

    // Stage 0 to SELECTARG2 so the vertex colour alone decides the pixel and
    // no texture is sampled; put it back to MODULATE for the text that follows.
    d->SetTexture(0, NULL);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);

    const Vtx q[4] = {
        { x - 0.5f,     y - 0.5f,     0.0f, 1.0f, c, 0.0f, 0.0f },
        { x + w - 0.5f, y - 0.5f,     0.0f, 1.0f, c, 1.0f, 0.0f },
        { x + w - 0.5f, y + h - 0.5f, 0.0f, 1.0f, c, 1.0f, 1.0f },
        { x - 0.5f,     y + h - 0.5f, 0.0f, 1.0f, c, 0.0f, 1.0f },
    };
    d->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, q, sizeof(Vtx));

    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
}

void Gfx_FrameRect(GfxDevice* d, float x, float y, float w, float h, float t, DWORD c)
{
    Gfx_FillRect(d, x,         y,         w, t,       c);
    Gfx_FillRect(d, x,         y + h - t, w, t,       c);
    Gfx_FillRect(d, x,         y + t,     t, h - 2*t, c);
    Gfx_FillRect(d, x + w - t, y + t,     t, h - 2*t, c);
}

void Gfx_DrawQuad(GfxDevice* gd, GfxTexture* tex, float x, float y,
                  float w, float h, DWORD c, float u, float v)
{
    IDirect3DDevice8* d = Dev(gd);
    if (!d || !tex) return;

    d->SetTexture(0, (IDirect3DBaseTexture8*)tex);

    const Vtx q[4] = {
        { x - 0.5f,     y - 0.5f,     0.0f, 1.0f, c, 0.0f, 0.0f },
        { x + w - 0.5f, y - 0.5f,     0.0f, 1.0f, c, u,    0.0f },
        { x + w - 0.5f, y + h - 0.5f, 0.0f, 1.0f, c, u,    v    },
        { x - 0.5f,     y + h - 0.5f, 0.0f, 1.0f, c, 0.0f, v    },
    };
    d->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, q, sizeof(Vtx));
}

// ---------------------------------------------------------------- textures

GfxTexture* Gfx_CreateTexture(GfxDevice* gd, const void* argb, int w, int h)
{
    IDirect3DDevice8* d = Dev(gd);
    if (!d || !argb || w <= 0 || h <= 0) return NULL;

    // MANAGED so a device Reset does not take it with it. The glyph cache is
    // dropped on Reset anyway, but only because the scale changes, not because
    // the texture died.
    IDirect3DTexture8* tex = NULL;
    const HRESULT hr = d->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8,
                                        D3DPOOL_MANAGED, &tex);
    if (FAILED(hr) || !tex) {
        Log("gfx: CreateTexture(%dx%d) failed hr=0x%08X", w, h, hr);
        return NULL;
    }

    D3DLOCKED_RECT lr;
    if (FAILED(tex->LockRect(0, &lr, NULL, 0))) {
        tex->Release();
        return NULL;
    }
    // Row by row: the lock pitch is whatever the driver felt like and is very
    // rarely w*4.
    for (int y = 0; y < h; y++) {
        memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch,
               (const BYTE*)argb + (size_t)y * w * 4, (size_t)w * 4);
    }
    tex->UnlockRect(0);

    return (GfxTexture*)tex;
}

void Gfx_ReleaseTexture(GfxTexture* tex)
{
    if (tex) ((IDirect3DTexture8*)tex)->Release();
}
