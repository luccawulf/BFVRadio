// The Direct3D 9 half of gfx.h -- what Battlefield Vietnam runs on.
//
// Deliberately a line-for-line mirror of gfx_d3d8.cpp so the two can be diffed
// against each other. Only four things actually differ, and each is marked
// D3D9 DELTA below:
//
//   1. Filtering and addressing are sampler states here, not texture stage
//      states, so they save and restore through a separate pair of calls.
//   2. The fixed-function vertex format is SetFVF, not SetVertexShader(DWORD) --
//      in D3D9 SetVertexShader takes a real shader interface.
//   3. SetStreamSource carries an OffsetInBytes, and SetIndices no longer
//      carries a BaseVertexIndex.
//   4. CreateTexture takes a trailing pSharedHandle, and GetBackBuffer a
//      leading swap-chain index.
//
// Everything else -- the state list, the blend setup, the vertex layout, the
// half-pixel offset, the SELECTARG2 trick for untextured fills -- is identical,
// because the fixed-function pipeline itself did not change between 8 and 9.

#include "common.h"
#include "gfx.h"
#include "d3d9mini.h"
#include <string.h>

struct Vtx { float x, y, z, rhw; DWORD color; float u, v; };
static const DWORD kFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

const char* Gfx_BackendName() { return "d3d9"; }

static inline IDirect3DDevice9* Dev(GfxDevice* d) { return (IDirect3DDevice9*)d; }

// ---------------------------------------------------------------- state

struct SavedState {
    IDirect3DVertexShader9* vs;
    IDirect3DPixelShader9*  ps;
    DWORD fvf;
    IDirect3DVertexBuffer9* stream; UINT streamOffset, streamStride;
    IDirect3DIndexBuffer9*  indices;
    IDirect3DBaseTexture9*  tex0;
    D3DVIEWPORT9 vp;
    DWORD rs[18];
    DWORD ts0[8];
    DWORD samp0[5];
    DWORD ts1colorop, ts1alphaop;
};

static const D3DRENDERSTATETYPE kSavedRS[18] = {
    D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHATESTENABLE, D3DRS_SRCBLEND,
    D3DRS_DESTBLEND, D3DRS_CULLMODE, D3DRS_ALPHABLENDENABLE, D3DRS_FOGENABLE,
    D3DRS_SPECULARENABLE, D3DRS_STENCILENABLE, D3DRS_CLIPPING, D3DRS_LIGHTING,
    D3DRS_COLORVERTEX, D3DRS_VERTEXBLEND, D3DRS_CLIPPLANEENABLE,
    D3DRS_COLORWRITEENABLE, D3DRS_BLENDOP, D3DRS_SHADEMODE
};

// D3D9 DELTA 1: the stage keeps only the colour/alpha pipeline...
static const D3DTEXTURESTAGESTATETYPE kSavedTS[8] = {
    D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_COLORARG2,
    D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2,
    D3DTSS_TEXCOORDINDEX, D3DTSS_TEXTURETRANSFORMFLAGS
};

// ...and filtering/addressing live here instead.
static const D3DSAMPLERSTATETYPE kSavedSamp[5] = {
    D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV,
    D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER
};

static SavedState g_saved;
static bool       g_inFrame = false;

bool Gfx_Begin(GfxDevice* gd, unsigned* outW, unsigned* outH)
{
    IDirect3DDevice9* d = Dev(gd);
    if (!d || g_inFrame) return false;

    // The back buffer is the only reliable source for the real resolution --
    // the viewport may be anything the game left behind.
    // D3D9 DELTA 4: leading swap-chain index.
    IDirect3DSurface9* bb = NULL;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return false;
    D3DSURFACE_DESC desc;
    const HRESULT hr = bb->GetDesc(&desc);
    bb->Release();
    if (FAILED(hr)) return false;
    if (outW) *outW = desc.Width;
    if (outH) *outH = desc.Height;

    SavedState& s = g_saved;
    s.vs = NULL; d->GetVertexShader(&s.vs);
    s.ps = NULL; d->GetPixelShader(&s.ps);
    d->GetFVF(&s.fvf);
    s.stream = NULL;  d->GetStreamSource(0, &s.stream, &s.streamOffset, &s.streamStride);
    s.indices = NULL; d->GetIndices(&s.indices);
    s.tex0 = NULL;    d->GetTexture(0, &s.tex0);
    d->GetViewport(&s.vp);
    for (int i = 0; i < 18; i++) d->GetRenderState(kSavedRS[i], &s.rs[i]);
    for (int i = 0; i < 8;  i++) d->GetTextureStageState(0, kSavedTS[i], &s.ts0[i]);
    for (int i = 0; i < 5;  i++) d->GetSamplerState(0, kSavedSamp[i], &s.samp0[i]);
    d->GetTextureStageState(1, D3DTSS_COLOROP, &s.ts1colorop);
    d->GetTextureStageState(1, D3DTSS_ALPHAOP, &s.ts1alphaop);

    D3DVIEWPORT9 vp = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
    d->SetViewport(&vp);

    // D3D9 DELTA 2: clear the real shaders, then declare the fixed-function
    // vertex format. Leaving a shader bound would ignore the FVF entirely.
    d->SetVertexShader(NULL);
    d->SetPixelShader(NULL);
    d->SetFVF(kFVF);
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
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_COLOROP,   D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP,   D3DTOP_DISABLE);

    // D3D9 DELTA 1 again, on the setup side.
    d->SetSamplerState(0, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);

    g_inFrame = true;
    return true;
}

void Gfx_End(GfxDevice* gd)
{
    IDirect3DDevice9* d = Dev(gd);
    if (!d || !g_inFrame) return;
    SavedState& s = g_saved;

    for (int i = 0; i < 18; i++) d->SetRenderState(kSavedRS[i], s.rs[i]);
    for (int i = 0; i < 8;  i++) d->SetTextureStageState(0, kSavedTS[i], s.ts0[i]);
    for (int i = 0; i < 5;  i++) d->SetSamplerState(0, kSavedSamp[i], s.samp0[i]);
    d->SetTextureStageState(1, D3DTSS_COLOROP, s.ts1colorop);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, s.ts1alphaop);
    d->SetViewport(&s.vp);
    d->SetTexture(0, s.tex0);
    if (s.tex0) s.tex0->Release();

    // D3D9 DELTA 3: no base vertex on SetIndices, offset on SetStreamSource.
    d->SetIndices(s.indices);
    if (s.indices) s.indices->Release();
    d->SetStreamSource(0, s.stream, s.streamOffset, s.streamStride);
    if (s.stream) s.stream->Release();

    // Every Get* on a shader interface adds a reference, so each needs a
    // matching Release after it goes back -- unlike D3D8, where these were
    // plain handles and nothing was reference counted.
    d->SetPixelShader(s.ps);
    if (s.ps) s.ps->Release();
    d->SetVertexShader(s.vs);
    if (s.vs) s.vs->Release();
    d->SetFVF(s.fvf);

    g_inFrame = false;
}

// ---------------------------------------------------------------- drawing

void Gfx_FillRect(GfxDevice* gd, float x, float y, float w, float h, DWORD c)
{
    IDirect3DDevice9* d = Dev(gd);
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
    IDirect3DDevice9* d = Dev(gd);
    if (!d || !tex) return;

    d->SetTexture(0, (IDirect3DBaseTexture9*)tex);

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
    IDirect3DDevice9* d = Dev(gd);
    if (!d || !argb || w <= 0 || h <= 0) return NULL;

    // MANAGED so a device Reset does not take it with it. The glyph cache is
    // dropped on Reset anyway, but only because the scale changes, not because
    // the texture died.
    // D3D9 DELTA 4: trailing pSharedHandle, which must be NULL for MANAGED.
    IDirect3DTexture9* tex = NULL;
    const HRESULT hr = d->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8,
                                        D3DPOOL_MANAGED, &tex, NULL);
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
    if (tex) ((IDirect3DTexture9*)tex)->Release();
}
