// The seam between the radio's UI and whichever Direct3D the host game speaks.
//
// BF1942 is D3D8, Battlefield Vietnam is D3D9. Everything else in this project
// -- the playlist, the wire protocol, voice, transfer, the settings menu -- is
// identical between the two, so the graphics API is the only thing worth
// abstracting. Two DLLs are built from one source tree, each compiling exactly
// one backend; there is no runtime detection and no dead code in either binary.
//
// The interface is deliberately tiny and stated in terms of what the overlay
// actually does -- fill a rectangle, draw a cached glyph run, bracket a frame --
// rather than in terms of Direct3D. That is what keeps the ~800 lines of panel
// code in overlay.cpp completely free of either API: the D3D8/D3D9 differences
// (SetVertexShader vs SetFVF, texture stage states vs sampler states, and the
// shifted vtable slots) all die inside the backend and are never visible here.

#pragma once
#ifndef BFR_GFX_H
#define BFR_GFX_H

#include <windows.h>

// Opaque on purpose. In the D3D8 build these are really IDirect3DDevice8 and
// IDirect3DTexture8; in the D3D9 build, the 9 equivalents. Nothing outside a
// backend may look inside one.
struct GfxDevice;
struct GfxTexture;

#define GFX_ARGB(a,r,g,b) \
    ((DWORD)((((a)&0xff)<<24)|(((r)&0xff)<<16)|(((g)&0xff)<<8)|((b)&0xff)))

// "d3d8" or "d3d9" -- for the log line, so a support question answers itself.
const char* Gfx_BackendName();

// Bracket everything drawn in one frame.
//
// Begin reads back every piece of device state we are about to touch and then
// installs our own 2D state; End puts the lot back. The game is handed its
// device exactly as we found it, which is what stops the HUD, the sky or the
// terrain picking up our blend mode three frames later. Returns false if the
// state could not be captured, in which case nothing should be drawn and End
// must not be called.
bool Gfx_Begin(GfxDevice* d, unsigned* outW, unsigned* outH);
void Gfx_End(GfxDevice* d);

// Solid rectangle in a flat colour, no texture sampled.
void Gfx_FillRect(GfxDevice* d, float x, float y, float w, float h, DWORD argb);

// Four fills making a hollow rectangle of thickness t.
void Gfx_FrameRect(GfxDevice* d, float x, float y, float w, float h,
                   float t, DWORD argb);

// One textured quad, modulated by argb. u/v are the fraction of the texture
// actually covered by the glyph run -- the texture itself is padded out to a
// power of two, which D3D8 hardware of this era wants and D3D9 tolerates.
void Gfx_DrawQuad(GfxDevice* d, GfxTexture* tex, float x, float y,
                  float w, float h, DWORD argb, float u, float v);

// Upload a 32-bit ARGB image. The caller owns the pixels and may free them on
// return. Returns NULL on failure; the caller must cope rather than assume.
GfxTexture* Gfx_CreateTexture(GfxDevice* d, const void* argb, int w, int h);
void        Gfx_ReleaseTexture(GfxTexture* tex);

#endif // BFR_GFX_H
