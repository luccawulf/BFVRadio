// Minimal Direct3D 9 interface declarations -- what Battlefield Vietnam runs on.
//
// Same approach and the same rules as d3d8mini.h: MSVC assigns vtable indices by
// declaration order, so every method must stay in place including the ones we
// never call. Unused ones are zero-argument placeholders that exist only to
// occupy a slot. The order below is copied from the DirectX 9 SDK header.
//
// Sanity anchors (0-based): IDirect3D9::CreateDevice = 16,
// IDirect3DDevice9::Reset = 16, Present = 17, EndScene = 42, SetFVF = 45.
//
// Where D3D9 differs from D3D8, and why each one matters to us:
//
//   * IDirect3D9 gained GetAdapterMonitor before CreateDevice, so CreateDevice
//     is 16 rather than 15.
//   * IDirect3DDevice9 gained GetSwapChain/GetNumberOfSwapChains and several
//     others early on, pushing Reset to 16 and EndScene to 42.
//   * SetVertexShader(DWORD) split into SetFVF(DWORD) and a real
//     SetVertexShader(IDirect3DVertexShader9*). We want SetFVF.
//   * Filtering and addressing moved out of the texture stage into sampler
//     states -- SetSamplerState, not SetTextureStageState.
//   * SetStreamSource gained an OffsetInBytes parameter.
//   * SetIndices lost its BaseVertexIndex (it moved to the draw call).
//   * CreateTexture gained a trailing HANDLE* pSharedHandle.
//   * GetBackBuffer gained a leading iSwapChain.
//   * GetRenderTarget gained a leading RenderTargetIndex.
//
// Render-state and texture-op enum VALUES are unchanged between 8 and 9, which
// is why the shared ones are simply reused from d3d8mini.h's numbering.

#pragma once
#include <windows.h>
#include <unknwn.h>

#ifndef D3D9MINI_H
#define D3D9MINI_H

typedef enum _D3DFORMAT {
    D3DFMT_UNKNOWN      = 0,
    D3DFMT_A8R8G8B8     = 21,
    D3DFMT_X8R8G8B8     = 22,
    D3DFMT_R5G6B5       = 23,
    D3DFMT_A1R5G5B5     = 25,
    D3DFMT_A4R4G4B4     = 26,
    D3DFMT_FORCE_DWORD  = 0x7fffffff
} D3DFORMAT;

typedef enum _D3DPOOL {
    D3DPOOL_DEFAULT     = 0,
    D3DPOOL_MANAGED     = 1,
    D3DPOOL_SYSTEMMEM   = 2,
    D3DPOOL_SCRATCH     = 3,
    D3DPOOL_FORCE_DWORD = 0x7fffffff
} D3DPOOL;

typedef enum _D3DRESOURCETYPE { D3DRTYPE_FORCE_DWORD = 0x7fffffff } D3DRESOURCETYPE;
typedef enum _D3DMULTISAMPLE_TYPE { D3DMULTISAMPLE_NONE = 0, D3DMS_FORCE_DWORD = 0x7fffffff } D3DMULTISAMPLE_TYPE;
typedef enum _D3DDEVTYPE { D3DDEVTYPE_HAL = 1, D3DDEVTYPE_FORCE_DWORD = 0x7fffffff } D3DDEVTYPE;

typedef enum _D3DBACKBUFFER_TYPE {
    D3DBACKBUFFER_TYPE_MONO        = 0,
    D3DBACKBUFFER_TYPE_FORCE_DWORD = 0x7fffffff
} D3DBACKBUFFER_TYPE;

typedef enum _D3DPRIMITIVETYPE {
    D3DPT_POINTLIST     = 1,
    D3DPT_LINELIST      = 2,
    D3DPT_LINESTRIP     = 3,
    D3DPT_TRIANGLELIST  = 4,
    D3DPT_TRIANGLESTRIP = 5,
    D3DPT_TRIANGLEFAN   = 6,
    D3DPT_FORCE_DWORD   = 0x7fffffff
} D3DPRIMITIVETYPE;

// --- render states (values identical to D3D8) ---
typedef enum _D3DRENDERSTATETYPE {
    D3DRS_ZENABLE            = 7,
    D3DRS_FILLMODE           = 8,
    D3DRS_SHADEMODE          = 9,
    D3DRS_ZWRITEENABLE       = 14,
    D3DRS_ALPHATESTENABLE    = 15,
    D3DRS_SRCBLEND           = 19,
    D3DRS_DESTBLEND          = 20,
    D3DRS_CULLMODE           = 22,
    D3DRS_ALPHABLENDENABLE   = 27,
    D3DRS_FOGENABLE          = 28,
    D3DRS_SPECULARENABLE     = 29,
    D3DRS_STENCILENABLE      = 52,
    D3DRS_CLIPPING           = 136,
    D3DRS_LIGHTING           = 137,
    D3DRS_COLORVERTEX        = 141,
    D3DRS_VERTEXBLEND        = 151,
    D3DRS_CLIPPLANEENABLE    = 152,
    D3DRS_COLORWRITEENABLE   = 168,
    D3DRS_BLENDOP            = 171,
    D3DRS_FORCE_DWORD        = 0x7fffffff
} D3DRENDERSTATETYPE;

// --- texture stage states: D3D9 keeps the colour/alpha pipeline here... ---
typedef enum _D3DTEXTURESTAGESTATETYPE {
    D3DTSS_COLOROP        = 1,
    D3DTSS_COLORARG1      = 2,
    D3DTSS_COLORARG2      = 3,
    D3DTSS_ALPHAOP        = 4,
    D3DTSS_ALPHAARG1      = 5,
    D3DTSS_ALPHAARG2      = 6,
    D3DTSS_TEXCOORDINDEX  = 11,
    D3DTSS_TEXTURETRANSFORMFLAGS = 24,
    D3DTSS_FORCE_DWORD    = 0x7fffffff
} D3DTEXTURESTAGESTATETYPE;

// --- ...but moved filtering and addressing out into sampler states. ---
typedef enum _D3DSAMPLERSTATETYPE {
    D3DSAMP_ADDRESSU      = 1,
    D3DSAMP_ADDRESSV      = 2,
    D3DSAMP_ADDRESSW      = 3,
    D3DSAMP_BORDERCOLOR   = 4,
    D3DSAMP_MAGFILTER     = 5,
    D3DSAMP_MINFILTER     = 6,
    D3DSAMP_MIPFILTER     = 7,
    D3DSAMP_FORCE_DWORD   = 0x7fffffff
} D3DSAMPLERSTATETYPE;

#define D3DTOP_DISABLE      1
#define D3DTOP_SELECTARG1   2
#define D3DTOP_SELECTARG2   3
#define D3DTOP_MODULATE     4

#define D3DTA_DIFFUSE       0x00000000
#define D3DTA_CURRENT       0x00000001
#define D3DTA_TEXTURE       0x00000002

#define D3DTEXF_NONE        0
#define D3DTEXF_POINT       1
#define D3DTEXF_LINEAR      2

#define D3DTADDRESS_WRAP    1
#define D3DTADDRESS_CLAMP   3

#define D3DBLEND_ZERO           1
#define D3DBLEND_ONE            2
#define D3DBLEND_SRCALPHA       5
#define D3DBLEND_INVSRCALPHA    6

#define D3DBLENDOP_ADD      1
#define D3DCULL_NONE        1
#define D3DFILL_SOLID       3
#define D3DSHADE_GOURAUD    2
#define D3DTTFF_DISABLE     0

#define D3DFVF_XYZRHW   0x004
#define D3DFVF_DIFFUSE  0x040
#define D3DFVF_TEX1     0x100

#define D3DCOLORWRITEENABLE_ALL 0x0000000F

typedef enum _D3DTRANSFORMSTATETYPE {
    D3DTS_VIEW            = 2,
    D3DTS_PROJECTION      = 3,
    D3DTS_WORLD           = 256,
    D3DTS_FORCE_DWORD     = 0x7fffffff
} D3DTRANSFORMSTATETYPE;

typedef struct _D3DMATRIX {
    union {
        struct {
            float _11, _12, _13, _14;
            float _21, _22, _23, _24;
            float _31, _32, _33, _34;
            float _41, _42, _43, _44;
        };
        float m[4][4];
    };
} D3DMATRIX;

typedef struct _D3DVIEWPORT9 {
    DWORD X, Y, Width, Height;
    float MinZ, MaxZ;
} D3DVIEWPORT9;

typedef struct _D3DLOCKED_RECT {
    INT   Pitch;
    void* pBits;
} D3DLOCKED_RECT;

typedef struct _D3DSURFACE_DESC {
    D3DFORMAT           Format;
    D3DRESOURCETYPE     Type;
    DWORD               Usage;
    D3DPOOL             Pool;
    D3DMULTISAMPLE_TYPE MultiSampleType;
    DWORD               MultiSampleQuality;   // new in D3D9
    UINT                Width;
    UINT                Height;
} D3DSURFACE_DESC;

typedef struct _D3DPRESENT_PARAMETERS_ {
    UINT                BackBufferWidth;
    UINT                BackBufferHeight;
    D3DFORMAT           BackBufferFormat;
    UINT                BackBufferCount;
    D3DMULTISAMPLE_TYPE MultiSampleType;
    DWORD               MultiSampleQuality;   // new in D3D9
    DWORD               SwapEffect;
    HWND                hDeviceWindow;
    BOOL                Windowed;
    BOOL                EnableAutoDepthStencil;
    D3DFORMAT           AutoDepthStencilFormat;
    DWORD               Flags;
    UINT                FullScreen_RefreshRateInHz;
    UINT                PresentationInterval;
} D3DPRESENT_PARAMETERS;

struct IDirect3DDevice9;
struct IDirect3DTexture9;
struct IDirect3DSurface9;
struct IDirect3DBaseTexture9;

// We only ever save/restore/Release these, so IUnknown is all we need. The two
// shader interfaces must be real types rather than forward declarations: unlike
// D3D8, where the "shader" was a bare DWORD handle, D3D9 hands back a
// reference-counted interface that we have to Release when we put it back.
struct IDirect3DVertexBuffer9 : public IUnknown {};
struct IDirect3DIndexBuffer9  : public IUnknown {};
struct IDirect3DVertexShader9 : public IUnknown {};
struct IDirect3DPixelShader9  : public IUnknown {};

// ---------------------------------------------------------------- IDirect3D9
struct IDirect3D9 : public IUnknown {
    virtual void    STDMETHODCALLTYPE _pad_RegisterSoftwareDevice() = 0;     // 3
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterCount() = 0;            // 4
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterIdentifier() = 0;       // 5
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterModeCount() = 0;        // 6
    virtual void    STDMETHODCALLTYPE _pad_EnumAdapterModes() = 0;           // 7
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterDisplayMode() = 0;      // 8
    virtual void    STDMETHODCALLTYPE _pad_CheckDeviceType() = 0;            // 9
    virtual void    STDMETHODCALLTYPE _pad_CheckDeviceFormat() = 0;          // 10
    virtual void    STDMETHODCALLTYPE _pad_CheckDeviceMultiSampleType() = 0; // 11
    virtual void    STDMETHODCALLTYPE _pad_CheckDepthStencilMatch() = 0;     // 12
    virtual void    STDMETHODCALLTYPE _pad_CheckDeviceFormatConversion() = 0;// 13  (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GetDeviceCaps() = 0;              // 14
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterMonitor() = 0;          // 15
    virtual HRESULT STDMETHODCALLTYPE CreateDevice(                          // 16
        UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
        DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
        IDirect3DDevice9** ppReturnedDeviceInterface) = 0;
};
#define D3D9_CREATEDEVICE_INDEX 16

// ---------------------------------------------------------- IDirect3DDevice9
struct IDirect3DDevice9 : public IUnknown {
    virtual void    STDMETHODCALLTYPE _pad_TestCooperativeLevel() = 0;       // 3
    virtual void    STDMETHODCALLTYPE _pad_GetAvailableTextureMem() = 0;     // 4
    virtual void    STDMETHODCALLTYPE _pad_EvictManagedResources() = 0;      // 5
    virtual void    STDMETHODCALLTYPE _pad_GetDirect3D() = 0;                // 6
    virtual void    STDMETHODCALLTYPE _pad_GetDeviceCaps() = 0;              // 7
    virtual void    STDMETHODCALLTYPE _pad_GetDisplayMode() = 0;             // 8
    virtual void    STDMETHODCALLTYPE _pad_GetCreationParameters() = 0;      // 9
    virtual void    STDMETHODCALLTYPE _pad_SetCursorProperties() = 0;        // 10
    virtual void    STDMETHODCALLTYPE _pad_SetCursorPosition() = 0;          // 11
    virtual void    STDMETHODCALLTYPE _pad_ShowCursor() = 0;                 // 12
    virtual void    STDMETHODCALLTYPE _pad_CreateAdditionalSwapChain() = 0;  // 13
    virtual void    STDMETHODCALLTYPE _pad_GetSwapChain() = 0;               // 14  (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GetNumberOfSwapChains() = 0;      // 15  (new in D3D9)
    virtual HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS*) = 0;     // 16
    virtual void    STDMETHODCALLTYPE _pad_Present() = 0;                    // 17
    virtual HRESULT STDMETHODCALLTYPE GetBackBuffer(                         // 18
        UINT iSwapChain, UINT iBackBuffer, D3DBACKBUFFER_TYPE Type,
        IDirect3DSurface9** ppBackBuffer) = 0;
    virtual void    STDMETHODCALLTYPE _pad_GetRasterStatus() = 0;            // 19
    virtual void    STDMETHODCALLTYPE _pad_SetDialogBoxMode() = 0;           // 20  (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_SetGammaRamp() = 0;               // 21
    virtual void    STDMETHODCALLTYPE _pad_GetGammaRamp() = 0;               // 22
    virtual HRESULT STDMETHODCALLTYPE CreateTexture(                         // 23
        UINT Width, UINT Height, UINT Levels, DWORD Usage,
        D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture,
        HANDLE* pSharedHandle) = 0;
    virtual void    STDMETHODCALLTYPE _pad_CreateVolumeTexture() = 0;        // 24
    virtual void    STDMETHODCALLTYPE _pad_CreateCubeTexture() = 0;          // 25
    virtual void    STDMETHODCALLTYPE _pad_CreateVertexBuffer() = 0;         // 26
    virtual void    STDMETHODCALLTYPE _pad_CreateIndexBuffer() = 0;          // 27
    virtual void    STDMETHODCALLTYPE _pad_CreateRenderTarget() = 0;         // 28
    virtual void    STDMETHODCALLTYPE _pad_CreateDepthStencilSurface() = 0;  // 29
    virtual void    STDMETHODCALLTYPE _pad_UpdateSurface() = 0;              // 30
    virtual void    STDMETHODCALLTYPE _pad_UpdateTexture() = 0;              // 31
    virtual void    STDMETHODCALLTYPE _pad_GetRenderTargetData() = 0;        // 32
    virtual void    STDMETHODCALLTYPE _pad_GetFrontBufferData() = 0;         // 33
    virtual void    STDMETHODCALLTYPE _pad_StretchRect() = 0;                // 34
    virtual void    STDMETHODCALLTYPE _pad_ColorFill() = 0;                  // 35
    virtual void    STDMETHODCALLTYPE _pad_CreateOffscreenPlainSurface() = 0;// 36
    virtual void    STDMETHODCALLTYPE _pad_SetRenderTarget() = 0;            // 37
    virtual HRESULT STDMETHODCALLTYPE GetRenderTarget(                       // 38
        DWORD RenderTargetIndex, IDirect3DSurface9** ppRenderTarget) = 0;
    virtual void    STDMETHODCALLTYPE _pad_SetDepthStencilSurface() = 0;     // 39
    virtual void    STDMETHODCALLTYPE _pad_GetDepthStencilSurface() = 0;     // 40
    virtual void    STDMETHODCALLTYPE _pad_BeginScene() = 0;                 // 41
    virtual HRESULT STDMETHODCALLTYPE EndScene() = 0;                        // 42
    virtual void    STDMETHODCALLTYPE _pad_Clear() = 0;                      // 43
    virtual HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX*) = 0; // 44
    virtual HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE, D3DMATRIX*) = 0;       // 45
    virtual void    STDMETHODCALLTYPE _pad_MultiplyTransform() = 0;          // 46
    virtual HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9*) = 0;  // 47
    virtual HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9*) = 0;        // 48
    virtual void    STDMETHODCALLTYPE _pad_SetMaterial() = 0;                // 49
    virtual void    STDMETHODCALLTYPE _pad_GetMaterial() = 0;                // 50
    virtual void    STDMETHODCALLTYPE _pad_SetLight() = 0;                   // 51
    virtual void    STDMETHODCALLTYPE _pad_GetLight() = 0;                   // 52
    virtual void    STDMETHODCALLTYPE _pad_LightEnable() = 0;                // 53
    virtual void    STDMETHODCALLTYPE _pad_GetLightEnable() = 0;             // 54
    virtual void    STDMETHODCALLTYPE _pad_SetClipPlane() = 0;               // 55
    virtual void    STDMETHODCALLTYPE _pad_GetClipPlane() = 0;               // 56
    virtual HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE, DWORD) = 0;  // 57
    virtual HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE, DWORD*) = 0; // 58
    virtual void    STDMETHODCALLTYPE _pad_CreateStateBlock() = 0;           // 59
    virtual void    STDMETHODCALLTYPE _pad_BeginStateBlock() = 0;            // 60
    virtual void    STDMETHODCALLTYPE _pad_EndStateBlock() = 0;              // 61
    virtual void    STDMETHODCALLTYPE _pad_SetClipStatus() = 0;              // 62
    virtual void    STDMETHODCALLTYPE _pad_GetClipStatus() = 0;              // 63
    virtual HRESULT STDMETHODCALLTYPE GetTexture(DWORD Stage, IDirect3DBaseTexture9** ppTexture) = 0; // 64
    virtual HRESULT STDMETHODCALLTYPE SetTexture(DWORD Stage, IDirect3DBaseTexture9* pTexture) = 0;   // 65
    virtual HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, DWORD*) = 0; // 66
    virtual HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, DWORD) = 0;  // 67
    virtual HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD, D3DSAMPLERSTATETYPE, DWORD*) = 0; // 68
    virtual HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD, D3DSAMPLERSTATETYPE, DWORD) = 0;  // 69
    virtual void    STDMETHODCALLTYPE _pad_ValidateDevice() = 0;             // 70
    virtual void    STDMETHODCALLTYPE _pad_SetPaletteEntries() = 0;          // 71
    virtual void    STDMETHODCALLTYPE _pad_GetPaletteEntries() = 0;          // 72
    virtual void    STDMETHODCALLTYPE _pad_SetCurrentTexturePalette() = 0;   // 73
    virtual void    STDMETHODCALLTYPE _pad_GetCurrentTexturePalette() = 0;   // 74
    virtual void    STDMETHODCALLTYPE _pad_SetScissorRect() = 0;             // 75
    virtual void    STDMETHODCALLTYPE _pad_GetScissorRect() = 0;             // 76
    virtual void    STDMETHODCALLTYPE _pad_SetSoftwareVertexProcessing() = 0;// 77
    virtual void    STDMETHODCALLTYPE _pad_GetSoftwareVertexProcessing() = 0;// 78
    virtual void    STDMETHODCALLTYPE _pad_SetNPatchMode() = 0;              // 79
    virtual void    STDMETHODCALLTYPE _pad_GetNPatchMode() = 0;              // 80
    virtual void    STDMETHODCALLTYPE _pad_DrawPrimitive() = 0;              // 81
    virtual void    STDMETHODCALLTYPE _pad_DrawIndexedPrimitive() = 0;       // 82
    virtual HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(                       // 83
        D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount,
        const void* pVertexStreamZeroData, UINT VertexStreamZeroStride) = 0;
    virtual void    STDMETHODCALLTYPE _pad_DrawIndexedPrimitiveUP() = 0;     // 84
    virtual void    STDMETHODCALLTYPE _pad_ProcessVertices() = 0;            // 85
    virtual void    STDMETHODCALLTYPE _pad_CreateVertexDeclaration() = 0;    // 86
    virtual void    STDMETHODCALLTYPE _pad_SetVertexDeclaration() = 0;       // 87
    virtual void    STDMETHODCALLTYPE _pad_GetVertexDeclaration() = 0;       // 88
    virtual HRESULT STDMETHODCALLTYPE SetFVF(DWORD FVF) = 0;                 // 89
    virtual HRESULT STDMETHODCALLTYPE GetFVF(DWORD* pFVF) = 0;               // 90
    virtual void    STDMETHODCALLTYPE _pad_CreateVertexShader() = 0;         // 91
    virtual HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* p) = 0;   // 92
    virtual HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** pp) = 0; // 93
    virtual void    STDMETHODCALLTYPE _pad_SetVertexShaderConstantF() = 0;   // 94
    virtual void    STDMETHODCALLTYPE _pad_GetVertexShaderConstantF() = 0;   // 95
    virtual void    STDMETHODCALLTYPE _pad_SetVertexShaderConstantI() = 0;   // 96
    virtual void    STDMETHODCALLTYPE _pad_GetVertexShaderConstantI() = 0;   // 97
    virtual void    STDMETHODCALLTYPE _pad_SetVertexShaderConstantB() = 0;   // 98
    virtual void    STDMETHODCALLTYPE _pad_GetVertexShaderConstantB() = 0;   // 99
    virtual HRESULT STDMETHODCALLTYPE SetStreamSource(                       // 100
        UINT StreamNumber, IDirect3DVertexBuffer9* pStreamData,
        UINT OffsetInBytes, UINT Stride) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStreamSource(                       // 101
        UINT StreamNumber, IDirect3DVertexBuffer9** ppStreamData,
        UINT* pOffsetInBytes, UINT* pStride) = 0;
    virtual void    STDMETHODCALLTYPE _pad_SetStreamSourceFreq() = 0;        // 102
    virtual void    STDMETHODCALLTYPE _pad_GetStreamSourceFreq() = 0;        // 103
    virtual HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* pIndexData) = 0;   // 104
    virtual HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** ppIndexData) = 0; // 105
    virtual void    STDMETHODCALLTYPE _pad_CreatePixelShader() = 0;          // 106
    virtual HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* p) = 0;    // 107
    virtual HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** pp) = 0;  // 108
    virtual void    STDMETHODCALLTYPE _pad_SetPixelShaderConstantF() = 0;    // 109
    virtual void    STDMETHODCALLTYPE _pad_GetPixelShaderConstantF() = 0;    // 110
    virtual void    STDMETHODCALLTYPE _pad_SetPixelShaderConstantI() = 0;    // 111
    virtual void    STDMETHODCALLTYPE _pad_GetPixelShaderConstantI() = 0;    // 112
    virtual void    STDMETHODCALLTYPE _pad_SetPixelShaderConstantB() = 0;    // 113
    virtual void    STDMETHODCALLTYPE _pad_GetPixelShaderConstantB() = 0;    // 114
    virtual void    STDMETHODCALLTYPE _pad_DrawRectPatch() = 0;              // 115
    virtual void    STDMETHODCALLTYPE _pad_DrawTriPatch() = 0;               // 116
    virtual void    STDMETHODCALLTYPE _pad_DeletePatch() = 0;                // 117
    virtual void    STDMETHODCALLTYPE _pad_CreateQuery() = 0;                // 118
};
#define D3D9_RESET_INDEX        16
#define D3D9_ENDSCENE_INDEX     42
#define D3D9_SETTRANSFORM_INDEX 44

// --------------------------------------------------------- IDirect3DTexture9
struct IDirect3DBaseTexture9 : public IUnknown {};   // opaque; only passed to SetTexture

struct IDirect3DTexture9 : public IUnknown {
    virtual void    STDMETHODCALLTYPE _pad_GetDevice() = 0;         // 3
    virtual void    STDMETHODCALLTYPE _pad_SetPrivateData() = 0;    // 4
    virtual void    STDMETHODCALLTYPE _pad_GetPrivateData() = 0;    // 5
    virtual void    STDMETHODCALLTYPE _pad_FreePrivateData() = 0;   // 6
    virtual void    STDMETHODCALLTYPE _pad_SetPriority() = 0;       // 7
    virtual void    STDMETHODCALLTYPE _pad_GetPriority() = 0;       // 8
    virtual void    STDMETHODCALLTYPE _pad_PreLoad() = 0;           // 9
    virtual void    STDMETHODCALLTYPE _pad_GetType() = 0;           // 10
    virtual void    STDMETHODCALLTYPE _pad_SetLOD() = 0;            // 11
    virtual void    STDMETHODCALLTYPE _pad_GetLOD() = 0;            // 12
    virtual void    STDMETHODCALLTYPE _pad_GetLevelCount() = 0;     // 13
    virtual void    STDMETHODCALLTYPE _pad_SetAutoGenFilterType() = 0; // 14 (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GetAutoGenFilterType() = 0; // 15 (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GenerateMipSubLevels() = 0; // 16 (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GetLevelDesc() = 0;      // 17
    virtual void    STDMETHODCALLTYPE _pad_GetSurfaceLevel() = 0;   // 18
    virtual HRESULT STDMETHODCALLTYPE LockRect(UINT Level, D3DLOCKED_RECT* pLockedRect,
                                               const RECT* pRect, DWORD Flags) = 0; // 19
    virtual HRESULT STDMETHODCALLTYPE UnlockRect(UINT Level) = 0;   // 20
    virtual void    STDMETHODCALLTYPE _pad_AddDirtyRect() = 0;      // 21
};

// --------------------------------------------------------- IDirect3DSurface9
struct IDirect3DSurface9 : public IUnknown {
    virtual void    STDMETHODCALLTYPE _pad_GetDevice() = 0;         // 3
    virtual void    STDMETHODCALLTYPE _pad_SetPrivateData() = 0;    // 4
    virtual void    STDMETHODCALLTYPE _pad_GetPrivateData() = 0;    // 5
    virtual void    STDMETHODCALLTYPE _pad_FreePrivateData() = 0;   // 6
    virtual void    STDMETHODCALLTYPE _pad_SetPriority() = 0;       // 7  (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GetPriority() = 0;       // 8  (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_PreLoad() = 0;           // 9  (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GetType() = 0;           // 10 (new in D3D9)
    virtual void    STDMETHODCALLTYPE _pad_GetContainer() = 0;      // 11
    virtual HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC* pDesc) = 0; // 12
    virtual void    STDMETHODCALLTYPE _pad_LockRect() = 0;          // 13
    virtual void    STDMETHODCALLTYPE _pad_UnlockRect() = 0;        // 14
    virtual void    STDMETHODCALLTYPE _pad_GetDC() = 0;             // 15
    virtual void    STDMETHODCALLTYPE _pad_ReleaseDC() = 0;         // 16
};

typedef IDirect3D9* (WINAPI *Direct3DCreate9_t)(UINT SDKVersion);

#endif // D3D9MINI_H
