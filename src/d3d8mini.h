// Minimal Direct3D 8 interface declarations.
//
// The modern Windows SDK dropped d3d8.h, so we declare only what we need.
// The vtable slot order below is copied verbatim from the original DirectX 8
// SDK header -- every method must stay in place, including the ones we never
// call, because MSVC assigns vtable indices by declaration order. Methods we
// don't use are declared as zero-argument placeholders; they only need to
// occupy a slot.
//
// Sanity anchors (0-based): IDirect3D8::CreateDevice = 15,
// IDirect3DDevice8::Reset = 14, Present = 15, EndScene = 35.

#pragma once
#include <windows.h>
#include <unknwn.h>

#ifndef D3D8MINI_H
#define D3D8MINI_H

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

// --- render states (subset; values identical to D3D9) ---
typedef enum _D3DRENDERSTATETYPE {
    D3DRS_FILLMODE           = 8,
    D3DRS_SHADEMODE          = 9,
    D3DRS_ZWRITEENABLE       = 14,
    D3DRS_ALPHATESTENABLE    = 15,
    D3DRS_SRCBLEND           = 19,
    D3DRS_DESTBLEND          = 20,
    D3DRS_CULLMODE           = 22,
    D3DRS_ZENABLE            = 7,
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

// --- texture stage states (D3D8 keeps filtering here, not in sampler states) ---
typedef enum _D3DTEXTURESTAGESTATETYPE {
    D3DTSS_COLOROP        = 1,
    D3DTSS_COLORARG1      = 2,
    D3DTSS_COLORARG2      = 3,
    D3DTSS_ALPHAOP        = 4,
    D3DTSS_ALPHAARG1      = 5,
    D3DTSS_ALPHAARG2      = 6,
    D3DTSS_TEXCOORDINDEX  = 11,
    D3DTSS_ADDRESSU       = 13,
    D3DTSS_ADDRESSV       = 14,
    D3DTSS_MAGFILTER      = 16,
    D3DTSS_MINFILTER      = 17,
    D3DTSS_MIPFILTER      = 18,
    D3DTSS_TEXTURETRANSFORMFLAGS = 24,
    D3DTSS_FORCE_DWORD    = 0x7fffffff
} D3DTEXTURESTAGESTATETYPE;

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

#define D3DCOLOR_ARGB_LOCAL(a,r,g,b) \
    ((DWORD)((((a)&0xff)<<24)|(((r)&0xff)<<16)|(((g)&0xff)<<8)|((b)&0xff)))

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

typedef struct _D3DVIEWPORT8 {
    DWORD X, Y, Width, Height;
    float MinZ, MaxZ;
} D3DVIEWPORT8;

typedef struct _D3DLOCKED_RECT {
    INT   Pitch;
    void* pBits;
} D3DLOCKED_RECT;

typedef struct _D3DSURFACE_DESC {
    D3DFORMAT           Format;
    D3DRESOURCETYPE     Type;
    DWORD               Usage;
    D3DPOOL             Pool;
    UINT                Size;
    D3DMULTISAMPLE_TYPE MultiSampleType;
    UINT                Width;
    UINT                Height;
} D3DSURFACE_DESC;

typedef struct _D3DPRESENT_PARAMETERS_ {
    UINT                BackBufferWidth;
    UINT                BackBufferHeight;
    D3DFORMAT           BackBufferFormat;
    UINT                BackBufferCount;
    D3DMULTISAMPLE_TYPE MultiSampleType;
    DWORD               SwapEffect;
    HWND                hDeviceWindow;
    BOOL                Windowed;
    BOOL                EnableAutoDepthStencil;
    D3DFORMAT           AutoDepthStencilFormat;
    DWORD               Flags;
    UINT                FullScreen_RefreshRateInHz;
    UINT                FullScreen_PresentationInterval;
} D3DPRESENT_PARAMETERS;

struct IDirect3DDevice8;
struct IDirect3DTexture8;
struct IDirect3DSurface8;
struct IDirect3DBaseTexture8;

// We only ever save/restore/Release these, so IUnknown is all we need.
struct IDirect3DVertexBuffer8 : public IUnknown {};
struct IDirect3DIndexBuffer8  : public IUnknown {};

// ---------------------------------------------------------------- IDirect3D8
struct IDirect3D8 : public IUnknown {
    virtual void    STDMETHODCALLTYPE _pad_RegisterSoftwareDevice() = 0;   // 3
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterCount() = 0;          // 4
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterIdentifier() = 0;     // 5
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterModeCount() = 0;      // 6
    virtual void    STDMETHODCALLTYPE _pad_EnumAdapterModes() = 0;         // 7
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterDisplayMode() = 0;    // 8
    virtual void    STDMETHODCALLTYPE _pad_CheckDeviceType() = 0;          // 9
    virtual void    STDMETHODCALLTYPE _pad_CheckDeviceFormat() = 0;        // 10
    virtual void    STDMETHODCALLTYPE _pad_CheckDeviceMultiSampleType() = 0; // 11
    virtual void    STDMETHODCALLTYPE _pad_CheckDepthStencilMatch() = 0;   // 12
    virtual void    STDMETHODCALLTYPE _pad_GetDeviceCaps() = 0;            // 13
    virtual void    STDMETHODCALLTYPE _pad_GetAdapterMonitor() = 0;        // 14
    virtual HRESULT STDMETHODCALLTYPE CreateDevice(                        // 15
        UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
        DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
        IDirect3DDevice8** ppReturnedDeviceInterface) = 0;
};
#define D3D8_CREATEDEVICE_INDEX 15

// ---------------------------------------------------------- IDirect3DDevice8
struct IDirect3DDevice8 : public IUnknown {
    virtual void    STDMETHODCALLTYPE _pad_TestCooperativeLevel() = 0;      // 3
    virtual void    STDMETHODCALLTYPE _pad_GetAvailableTextureMem() = 0;    // 4
    virtual void    STDMETHODCALLTYPE _pad_ResourceManagerDiscardBytes() = 0; // 5
    virtual void    STDMETHODCALLTYPE _pad_GetDirect3D() = 0;               // 6
    virtual void    STDMETHODCALLTYPE _pad_GetDeviceCaps() = 0;             // 7
    virtual void    STDMETHODCALLTYPE _pad_GetDisplayMode() = 0;            // 8
    virtual void    STDMETHODCALLTYPE _pad_GetCreationParameters() = 0;     // 9
    virtual void    STDMETHODCALLTYPE _pad_SetCursorProperties() = 0;       // 10
    virtual void    STDMETHODCALLTYPE _pad_SetCursorPosition() = 0;         // 11
    virtual void    STDMETHODCALLTYPE _pad_ShowCursor() = 0;                // 12
    virtual void    STDMETHODCALLTYPE _pad_CreateAdditionalSwapChain() = 0; // 13
    virtual HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS*) = 0;    // 14
    virtual void    STDMETHODCALLTYPE _pad_Present() = 0;                   // 15
    virtual HRESULT STDMETHODCALLTYPE GetBackBuffer(                        // 16
        UINT BackBuffer, D3DBACKBUFFER_TYPE Type, IDirect3DSurface8** ppBackBuffer) = 0;
    virtual void    STDMETHODCALLTYPE _pad_GetRasterStatus() = 0;           // 17
    virtual void    STDMETHODCALLTYPE _pad_SetGammaRamp() = 0;              // 18
    virtual void    STDMETHODCALLTYPE _pad_GetGammaRamp() = 0;              // 19
    virtual HRESULT STDMETHODCALLTYPE CreateTexture(                        // 20
        UINT Width, UINT Height, UINT Levels, DWORD Usage,
        D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture8** ppTexture) = 0;
    virtual void    STDMETHODCALLTYPE _pad_CreateVolumeTexture() = 0;       // 21
    virtual void    STDMETHODCALLTYPE _pad_CreateCubeTexture() = 0;         // 22
    virtual void    STDMETHODCALLTYPE _pad_CreateVertexBuffer() = 0;        // 23
    virtual void    STDMETHODCALLTYPE _pad_CreateIndexBuffer() = 0;         // 24
    virtual void    STDMETHODCALLTYPE _pad_CreateRenderTarget() = 0;        // 25
    virtual void    STDMETHODCALLTYPE _pad_CreateDepthStencilSurface() = 0; // 26
    virtual void    STDMETHODCALLTYPE _pad_CreateImageSurface() = 0;        // 27
    virtual void    STDMETHODCALLTYPE _pad_CopyRects() = 0;                 // 28
    virtual void    STDMETHODCALLTYPE _pad_UpdateTexture() = 0;             // 29
    virtual void    STDMETHODCALLTYPE _pad_GetFrontBuffer() = 0;            // 30
    virtual void    STDMETHODCALLTYPE _pad_SetRenderTarget() = 0;           // 31
    virtual HRESULT STDMETHODCALLTYPE GetRenderTarget(IDirect3DSurface8** ppRenderTarget) = 0; // 32
    virtual void    STDMETHODCALLTYPE _pad_GetDepthStencilSurface() = 0;    // 33
    virtual void    STDMETHODCALLTYPE _pad_BeginScene() = 0;                // 34
    virtual HRESULT STDMETHODCALLTYPE EndScene() = 0;                       // 35
    virtual void    STDMETHODCALLTYPE _pad_Clear() = 0;                     // 36
    virtual HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX*) = 0; // 37
    virtual HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE, D3DMATRIX*) = 0;       // 38
    virtual void    STDMETHODCALLTYPE _pad_MultiplyTransform() = 0;         // 39
    virtual HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT8*) = 0; // 40
    virtual HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT8*) = 0;       // 41
    virtual void    STDMETHODCALLTYPE _pad_SetMaterial() = 0;               // 42
    virtual void    STDMETHODCALLTYPE _pad_GetMaterial() = 0;               // 43
    virtual void    STDMETHODCALLTYPE _pad_SetLight() = 0;                  // 44
    virtual void    STDMETHODCALLTYPE _pad_GetLight() = 0;                  // 45
    virtual void    STDMETHODCALLTYPE _pad_LightEnable() = 0;               // 46
    virtual void    STDMETHODCALLTYPE _pad_GetLightEnable() = 0;            // 47
    virtual void    STDMETHODCALLTYPE _pad_SetClipPlane() = 0;              // 48
    virtual void    STDMETHODCALLTYPE _pad_GetClipPlane() = 0;              // 49
    virtual HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE, DWORD) = 0; // 50
    virtual HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE, DWORD*) = 0; // 51
    virtual void    STDMETHODCALLTYPE _pad_BeginStateBlock() = 0;           // 52
    virtual void    STDMETHODCALLTYPE _pad_EndStateBlock() = 0;             // 53
    virtual void    STDMETHODCALLTYPE _pad_ApplyStateBlock() = 0;           // 54
    virtual void    STDMETHODCALLTYPE _pad_CaptureStateBlock() = 0;         // 55
    virtual void    STDMETHODCALLTYPE _pad_DeleteStateBlock() = 0;          // 56
    virtual void    STDMETHODCALLTYPE _pad_CreateStateBlock() = 0;          // 57
    virtual void    STDMETHODCALLTYPE _pad_SetClipStatus() = 0;             // 58
    virtual void    STDMETHODCALLTYPE _pad_GetClipStatus() = 0;             // 59
    virtual HRESULT STDMETHODCALLTYPE GetTexture(DWORD Stage, IDirect3DBaseTexture8** ppTexture) = 0; // 60
    virtual HRESULT STDMETHODCALLTYPE SetTexture(DWORD Stage, IDirect3DBaseTexture8* pTexture) = 0;   // 61
    virtual HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, DWORD*) = 0; // 62
    virtual HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, DWORD) = 0;  // 63
    virtual void    STDMETHODCALLTYPE _pad_ValidateDevice() = 0;            // 64
    virtual void    STDMETHODCALLTYPE _pad_GetInfo() = 0;                   // 65
    virtual void    STDMETHODCALLTYPE _pad_SetPaletteEntries() = 0;         // 66
    virtual void    STDMETHODCALLTYPE _pad_GetPaletteEntries() = 0;         // 67
    virtual void    STDMETHODCALLTYPE _pad_SetCurrentTexturePalette() = 0;  // 68
    virtual void    STDMETHODCALLTYPE _pad_GetCurrentTexturePalette() = 0;  // 69
    virtual void    STDMETHODCALLTYPE _pad_DrawPrimitive() = 0;             // 70
    virtual void    STDMETHODCALLTYPE _pad_DrawIndexedPrimitive() = 0;      // 71
    virtual HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(                      // 72
        D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount,
        const void* pVertexStreamZeroData, UINT VertexStreamZeroStride) = 0;
    virtual void    STDMETHODCALLTYPE _pad_DrawIndexedPrimitiveUP() = 0;    // 73
    virtual void    STDMETHODCALLTYPE _pad_ProcessVertices() = 0;           // 74
    virtual void    STDMETHODCALLTYPE _pad_CreateVertexShader() = 0;        // 75
    virtual HRESULT STDMETHODCALLTYPE SetVertexShader(DWORD Handle) = 0;    // 76
    virtual HRESULT STDMETHODCALLTYPE GetVertexShader(DWORD* pHandle) = 0;  // 77
    virtual void    STDMETHODCALLTYPE _pad_DeleteVertexShader() = 0;        // 78
    virtual void    STDMETHODCALLTYPE _pad_SetVertexShaderConstant() = 0;   // 79
    virtual void    STDMETHODCALLTYPE _pad_GetVertexShaderConstant() = 0;   // 80
    virtual void    STDMETHODCALLTYPE _pad_GetVertexShaderDeclaration() = 0;// 81
    virtual void    STDMETHODCALLTYPE _pad_GetVertexShaderFunction() = 0;   // 82
    virtual HRESULT STDMETHODCALLTYPE SetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer8* pStreamData, UINT Stride) = 0; // 83
    virtual HRESULT STDMETHODCALLTYPE GetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer8** ppStreamData, UINT* pStride) = 0; // 84
    virtual HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer8* pIndexData, UINT BaseVertexIndex) = 0; // 85
    virtual HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer8** ppIndexData, UINT* pBaseVertexIndex) = 0; // 86
    virtual void    STDMETHODCALLTYPE _pad_CreatePixelShader() = 0;         // 87
    virtual HRESULT STDMETHODCALLTYPE SetPixelShader(DWORD Handle) = 0;     // 88
    virtual HRESULT STDMETHODCALLTYPE GetPixelShader(DWORD* pHandle) = 0;   // 89
    virtual void    STDMETHODCALLTYPE _pad_DeletePixelShader() = 0;         // 90
    virtual void    STDMETHODCALLTYPE _pad_SetPixelShaderConstant() = 0;    // 91
    virtual void    STDMETHODCALLTYPE _pad_GetPixelShaderConstant() = 0;    // 92
    virtual void    STDMETHODCALLTYPE _pad_GetPixelShaderFunction() = 0;    // 93
    virtual void    STDMETHODCALLTYPE _pad_DrawRectPatch() = 0;             // 94
    virtual void    STDMETHODCALLTYPE _pad_DrawTriPatch() = 0;              // 95
    virtual void    STDMETHODCALLTYPE _pad_DeletePatch() = 0;               // 96
};
#define D3D8_RESET_INDEX        14
#define D3D8_ENDSCENE_INDEX     35
#define D3D8_SETTRANSFORM_INDEX 37

// --------------------------------------------------------- IDirect3DTexture8
struct IDirect3DBaseTexture8 : public IUnknown {};   // opaque; only passed to SetTexture

struct IDirect3DTexture8 : public IUnknown {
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
    virtual void    STDMETHODCALLTYPE _pad_GetLevelDesc() = 0;      // 14
    virtual void    STDMETHODCALLTYPE _pad_GetSurfaceLevel() = 0;   // 15
    virtual HRESULT STDMETHODCALLTYPE LockRect(UINT Level, D3DLOCKED_RECT* pLockedRect,
                                               const RECT* pRect, DWORD Flags) = 0; // 16
    virtual HRESULT STDMETHODCALLTYPE UnlockRect(UINT Level) = 0;   // 17
    virtual void    STDMETHODCALLTYPE _pad_AddDirtyRect() = 0;      // 18
};

// --------------------------------------------------------- IDirect3DSurface8
struct IDirect3DSurface8 : public IUnknown {
    virtual void    STDMETHODCALLTYPE _pad_GetDevice() = 0;         // 3
    virtual void    STDMETHODCALLTYPE _pad_SetPrivateData() = 0;    // 4
    virtual void    STDMETHODCALLTYPE _pad_GetPrivateData() = 0;    // 5
    virtual void    STDMETHODCALLTYPE _pad_FreePrivateData() = 0;   // 6
    virtual void    STDMETHODCALLTYPE _pad_GetContainer() = 0;      // 7
    virtual HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC* pDesc) = 0; // 8
    virtual void    STDMETHODCALLTYPE _pad_LockRect() = 0;          // 9
    virtual void    STDMETHODCALLTYPE _pad_UnlockRect() = 0;        // 10
};

typedef IDirect3D8* (WINAPI *Direct3DCreate8_t)(UINT SDKVersion);

#endif // D3D8MINI_H
