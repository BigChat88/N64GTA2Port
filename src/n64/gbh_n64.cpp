// The GBH renderer interface (d3ddll.dll) for the N64.
//
// The game hands this layer pre-transformed vertices in a 640x480 reference
// space, 8-bit paletted textures and per-draw flags. Each draw becomes
// triangles in a per-frame vertex array, batched while texture and blend mode
// stay the same; render_n64.c draws the batches when the frame is presented.
// Textures are converted when they are drawn. No depth buffer: draw order is
// the game's.
//
// Semantics (flags, palette layout, lighting, tile UV rotation) follow the
// documented behaviour of the original driver interface.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef N64
#include "render/n64tex.h"
#include "n64_faces.h"
extern "C" void gta2_n64_tex_forget(const N64Tex* t);
extern "C" uint32_t gta2_n64_tex_capture(N64Tex* t, float a_scr, float a_tex, int additive);
#ifndef N64_HUD_SCALE
#define N64_HUD_SCALE 1.25f /* size of the HUD markers (bars, hearts, money, wanted level). 1.0 = as on PC */
#endif
#ifndef N64_PAGER_SCALE
#define N64_PAGER_SCALE 1.5f /* size of the pagers (mission clock and counter): their digits are tiny */
#endif
#ifndef N64_HUD_INSET_LEFT
#define N64_HUD_INSET_LEFT 8.0f
#endif
#ifndef N64_HUD_INSET_RIGHT
#define N64_HUD_INSET_RIGHT 16.0f
#endif
#ifndef N64_HUD_INSET_TOP
#define N64_HUD_INSET_TOP 6.0f
#endif
#ifndef N64_TILE_OVERLAP
#define N64_TILE_OVERLAP 1.0f /* in units of the 640x480 screen: half a pixel at 320x240 */
#endif
static int gHudScaleOn;
static int gTileDraw;
extern "C" void gta2_frame_set_tile(int on); // frame_n64.cpp
extern "C" void gta2_gbh_set_hud_scale(int on) { gHudScaleOn = on; }
extern "C" int gta2_n64_tex_token_empty(uint32_t token);
extern "C" int gta2_n64_world; // render_n64.c: the world is drawn straight away, see gta2_n64_world_quad
extern "C" void gta2_n64_world_begin(void);
extern "C" void gta2_n64_world_quad(uint32_t token, uint32_t blend, int tile, const void* v, int count, float inv_w, float inv_h);
extern "C" void gta2_n64_world_tile(N64Tex* tex, uint32_t blend, const void* v, const float* uv, uint32_t grey);
extern "C" void gta2_n64_world_sprite(N64Tex* tex, uint32_t blend, const void* p, int own_colour, uint32_t grey); // render_n64.c
extern "C" uint32_t gta2_n64_pal_epoch; // render_n64.c
extern "C" int gta2_frame_world_flags(void); // frame_n64.cpp: 0 = sprite, 1 = map tile, -1 = HUD or text
#include <libdragon.h>
#include <malloc.h>
#include <stdio.h>
extern "C" void gta2_frame_blit(int img, int l, int t, int r, int b, int x, int y); /* frame_n64.cpp: image blit command (menu) */
#endif

#include "gbh_graphics.hpp"
#include "platform/port_api.h"
#include "render/frame.h"
extern "C" int gta2_n64_lights_ambient(void);

namespace
{
constexpr u32 kFitToTexture = 0x10000;
constexpr u32 kAdditive = 0x200;
constexpr u32 kAlphaBlend = 0x180;
constexpr u32 kLighting = 0x8000;
constexpr u32 kUseVertexDiffuse = 0x2000;
constexpr u32 kTileUVGiven = 0x4000;

// Palettes: the game passes 256 32-bit colours stored as a column (stride 64
// DWORDs). The 16-bit copy the game can read through STexture is kept, and
// the palette id is stored just before it so textures can find the source.
struct Palette
{
    DWORD* original = nullptr;
    u16* data565 = nullptr; // points 2 u16 past the allocation (id stored there)
    u32 loaded = 0;
};
#ifdef N64
// N64: the capacity is sized at run time from the level's REAL number of physical palettes
// (gta2_n64_palettes_reserve, called by TextureCache_15D8::LoadPals). It used to be fixed at 1024: a texture whose physical
// palette went past 1024 had no palette and was drawn flat (red gang car with no details).
int kMaxPalettes = 0;
Palette* gPalettes = nullptr;
u16 (*gStub)[4] = nullptr; // [0..1] = id (read by PaletteIdOf), [2..3] = reserved
unsigned gPalRejects = 0;
void PalReject(const char* who, s32 id)
{
    (void)who;
    (void)id;
    ++gPalRejects;
}
#else
constexpr int kMaxPalettes = 16384;
Palette gPalettes[kMaxPalettes];
#endif

u16 ToRGB565(u32 rgb)
{
    const u32 r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
    return static_cast<u16>(((r * 31 / 255) << 11) | ((g * 63 / 255) << 5) | (b * 31 / 255));
}

int PaletteIdOf(const u16* data565)
{
    if (!data565)
    {
        return -1;
    }
    u32 id;
    memcpy(&id, data565 - 2, 4);
    return static_cast<int>(id);
}

struct ImageEntry
{
    BOOL loaded;
    DWORD w, h;
    STexture* tex;
    u8* pixels; // a copy of the 16-bit image, to upload it again after a quick load
};
ImageEntry* gImages = nullptr;
u32 gImageCount = 0;

// Paletted textures point into the style file's 256-pixel-wide pages, so
// every row is 256 bytes apart (the game indexes them as data[row * 256]).
constexpr int kPagePitch = 256;

STexture gSpareTexture;
N64Tex gSpareInfo;

void UploadPaletted(STexture* t)
{
#ifdef N64
    // N64: does not convert here. Only stores (pixels, palette, size) in a descriptor; the renderer converts on demand.
    {
        N64Tex* info = reinterpret_cast<N64Tex*>(t->field_1C_ptr);
        if (!info)
        {
            info = static_cast<N64Tex*>(calloc(1, sizeof(N64Tex)));
            if (!info)
            {
                info = &gSpareInfo;
            }
            info->slot = -1;
            t->field_1C_ptr = info;
        }
        const int palId = PaletteIdOf(t->field_18_pPaltData);
        info->pix = t->field_14_original_pixel_data_ptr;
        info->w = t->field_E_width;
        info->h = t->field_10_height;
        info->pal = (palId >= 0 && palId < kMaxPalettes && gPalettes[palId].loaded) ? reinterpret_cast<const uint32_t*>(gPalettes[palId].original) : nullptr;
        info->palid = static_cast<int16_t>(palId);
        info->gen++;
        return;
    }
#endif
}

STexture* NewTexture(s32 w, s32 h, BYTE* data)
{
    auto* t = static_cast<STexture*>(calloc(1, sizeof(STexture)));
    if (!t) // out of memory: better the wrong picture on a car than the end of the game. Shared, and never freed (gbh_FreeTexture)
    {
        t = &gSpareTexture;
        t->field_1C_ptr = &gSpareInfo;
    }
    static u16 sNextId = 0;
    t->field_0_id = sNextId++;
    t->field_E_width = static_cast<u16>(w);
    t->field_10_height = static_cast<u16>(h);
    t->field_14_original_pixel_data_ptr = data;
    return t;
}

// Window and lights
float gWinLeft = 0, gWinTop = 0, gWinRight = 640, gWinBottom = 480;
float gAmbient = 255.0f; // ambient * 255, as the original driver keeps it
// Lights: on at dusk, off at noon (menu TIME OF DAY option): 0 = no light (fastest), 2 = smooth per block corner (default, ~9%). Mode 1 (flat per quad) exists in the code but is not in the menu.
#ifndef N64_LIGHTS
#define N64_LIGHTS 0 /* default = noon (no lights); the menu changes it */
#endif
#if N64_DEBUG_OVERLAY
extern "C" u32 gta2_prof_now(void); // render_n64.c: where the time of a frame goes
extern "C" void gta2_prof_add(int which, u32 t0);
#endif
int gN64Lights = N64_LIGHTS;
extern "C" int gta2_n64_get_lights(void)
{
    return gN64Lights >= 2 ? 1 : 0; // menu: 0 = off, 1 = on (smooth)
}
extern "C" void gta2_n64_set_lights(int v)
{
    gN64Lights = v > 0 ? 2 : 0;
}

#ifndef N64_LIGHT_GAIN
#define N64_LIGHT_GAIN 0.6f /* strength of coloured lights (1.0 = PC). The N64 picture is smaller/more saturated: below 1 avoids blown-out red/neon */
#endif
struct Light
{
    u32 flags;
    float brightness, radius, radiusSq, invRadius, x, y, z, r, g, b;
    float invRadiusSq, pr, pg, pb; // N64: 1/radius^2 and colour*brightness (per light, computed once)
};
Light gLights[256];
u32 gLightCount = 0;
// N64: only lights passing the flags filter (0x30000 == 0x10000) enter the list; the rest never contribute.
u16 gActiveLights[256];
u32 gActiveCount = 0;

// N64: spatial grid of active lights (4x4 block cells, 32x32 wrapping cells = 128 blocks, more than the screen).
// Each light enters all cells its radius touches; a draw only looks at the cells under its box instead of testing all
// lights (before: ~N lights x ~hundreds of draws per frame). The result is the same: candidate lights go through the same exact
// distance test. Dedupe by stamp (a light appears in several cells).
constexpr int kBinDim = 32;
constexpr int kBinPool = 3072;
int16_t gBinHead[kBinDim * kBinDim];
int16_t gBinNext[kBinPool];
uint8_t gBinLight[kBinPool];
u32 gBinUsed = 0;
u32 gLightStamp[256];
u32 gDrawStamp = 0;
inline int BinCell(float v)
{
    const int c = static_cast<int>(v * 0.25f);
    return c < 0 ? 0 : c;
}
void BinInsert(u32 idx)
{
    const Light& l = gLights[idx];
    const int x0 = BinCell(l.x - l.radius), x1 = BinCell(l.x + l.radius);
    const int y0 = BinCell(l.y - l.radius), y1 = BinCell(l.y + l.radius);
    for (int cy = y0; cy <= y1; ++cy)
    {
        for (int cx = x0; cx <= x1; ++cx)
        {
            if (gBinUsed >= static_cast<u32>(kBinPool))
            {
                return; // pool full: the light only disappears from the remaining cells (should not happen)
            }
            const int cell = (cx & (kBinDim - 1)) + (cy & (kBinDim - 1)) * kBinDim;
            gBinLight[gBinUsed] = static_cast<uint8_t>(idx);
            gBinNext[gBinUsed] = gBinHead[cell];
            gBinHead[cell] = static_cast<int16_t>(gBinUsed++);
        }
    }
}

// 'ls' = lights reaching this draw (already culled by distance to the quad): the result is the same as walking all of them.
// N64: the light sum is computed ONCE per draw (at the quad center) and applied to the 4 vertices: "flat" lighting per
// quad, ~4x cheaper than per vertex. Each vertex still multiplies by its own colour (diff).
struct LightSum
{
    float r, g, b;
};
LightSum SumLights(const Vert& world, const Light* const* ls, u32 nls)
{
    LightSum o = {0, 0, 0};
    for (u32 i = 0; i < nls; ++i)
    {
        const Light& l = *ls[i];
        const float dx = world.x - l.x, dy = world.y - l.y, dz = world.z - l.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        // quadratic falloff (1 - d2/r2)^2 instead of the linear (r - d)/r: no sqrtf, similar look (slightly softer).
        const float t = 1.0f - d2 * l.invRadiusSq;
        if (t > 0.0f)
        {
            const float k = t * t;
            o.r += l.pr * k;
            o.g += l.pg * k;
            o.b += l.pb * k;
        }
    }
    return o;
}
// Per-frame cache of the light sum per world POINT: neighbouring block corners coincide (each corner is shared by up to 4 quads),
// so each corner is computed once. Since each draw's light list covers the quad's whole box, the sum at a corner
// does not depend on which draw computed it. Keeps the smooth (gouraud) lighting at the cost of ~1 computation per quad.
struct LCacheEnt
{
    int16_t qx, qy, qz;
    uint16_t epoch;
    LightSum s;
};
constexpr int kLCacheN = 256;
LCacheEnt gLCache[kLCacheN];
uint16_t gLEpoch = 1; // bumped on each ResetLights (once per frame)

// ---- the light at the corners of the blocks ----
// The lights hardly change from one frame to the next, so what they add up to at each corner is kept and only the difference is worked out: a light
// that appears, moves or flickers is taken off and put on again. The RSP reads this table for the map (rsp_gta2map.S), and the sprites are lit from it too.
// 32 x 32 corners around the camera for each level, wrapping around.
constexpr int kLightMax = 256;
constexpr float kLightUnit = 255.0f * 8.0f; // of sLAcc; the table has 1/16 of it: half of 0..255, up to twice the full light
// This memory is also the list of blocks of the older way of drawing the map (MapRenderer.cpp), which has no use for the table: never both in one frame.
extern "C" u8 gta2_n64_map_memory[0x1F800] __attribute__((aligned(16)));
u8 gta2_n64_map_memory[0x1F800];
#define sLAcc (reinterpret_cast<int16_t(*)[32][32][4]>(gta2_n64_map_memory))
#define sLTab (reinterpret_cast<u32(*)[32][32]>(gta2_n64_map_memory + 0x10000))
u32 sLRow[8][32];   // corners with some light, one bit each
u32 sLDirty[8][32]; // to be written again
struct LSig { float x, y, z; u32 flags, colour; };
LSig sLOld[kLightMax], sLNew[kLightMax];
int sLOldN, sLNewN, sLX0 = -1000, sLY0 = -1000;
bool gLTable; // the table is the one in use

// only the corners from (cx0, cy0) to (cx1, cy1)
void LightPut(const LSig& l, int sign, int cx0, int cy0, int cx1, int cy1)
{
    const float k = 1.0f / 255.0f, radius = ((l.flags >> 8) & 0xFF) * k * 8.0f;
    const float power = (l.flags & 0xFF) * k * k * N64_LIGHT_GAIN * kLightUnit;
    if (radius <= 0.0f || power <= 0.0f)
    {
        return;
    }
    const float inv = 1.0f / (radius * radius);
    const float pr = ((l.colour >> 16) & 0xFF) * power, pg = ((l.colour >> 8) & 0xFF) * power, pb = (l.colour & 0xFF) * power;
    int x0 = static_cast<int>(l.x - radius + 1.0f), x1 = static_cast<int>(l.x + radius), y0 = static_cast<int>(l.y - radius + 1.0f), y1 = static_cast<int>(l.y + radius);
    int z0 = l.z > radius ? static_cast<int>(l.z - radius + 1.0f) : 0, z1 = static_cast<int>(l.z + radius);
    x0 = x0 < cx0 ? cx0 : x0, x1 = x1 > cx1 ? cx1 : x1, y0 = y0 < cy0 ? cy0 : y0, y1 = y1 > cy1 ? cy1 : y1, z1 = z1 > 7 ? 7 : z1;
    if (x0 > x1 || y0 > y1)
    {
        return;
    }
    for (int z = z0; z <= z1; ++z)
    {
        const float dz = static_cast<float>(z) - l.z, tz = 1.0f - dz * dz * inv;
        for (int y = y0; y <= y1; ++y)
        {
            const float dy = static_cast<float>(y) - l.y, ty = tz - dy * dy * inv;
            if (ty <= 0.0f)
            {
                continue;
            }
            u32 dirty = 0;
            int16_t(*row)[4] = sLAcc[z][y & 31];
            float dx = static_cast<float>(x0) - l.x;
            for (int x = x0; x <= x1; ++x, dx += 1.0f)
            {
                const float t = ty - dx * dx * inv;
                if (t > 0.0f)
                {
                    const float s = t * t;
                    int16_t* c = row[x & 31];
                    const int r = static_cast<int>(pr * s), g = static_cast<int>(pg * s), b = static_cast<int>(pb * s);
                    if ((r | g | b) < 16)
                    {
                        continue; // less than one step of the table
                    }
                    c[0] = static_cast<int16_t>(c[0] + (sign > 0 ? r : -r));
                    c[1] = static_cast<int16_t>(c[1] + (sign > 0 ? g : -g));
                    c[2] = static_cast<int16_t>(c[2] + (sign > 0 ? b : -b));
                    dirty |= 1u << (x & 31);
                }
            }
            sLDirty[z][y & 31] |= dirty;
        }
    }
}
void LightsUpdate(int x0, int y0)
{
    const int mx = x0 - sLX0, my = y0 - sLY0; // how far the table goes
    if (mx > 24 || mx < -24 || my > 24 || my < -24)
    {
        memset(gta2_n64_map_memory, 0, 0x18000);
        data_cache_hit_writeback(sLTab, 0x8000);
        memset(sLRow, 0, sizeof(sLRow));
        memset(sLDirty, 0, sizeof(sLDirty));
        sLX0 = x0, sLY0 = y0;
        sLOldN = 0;
    }
    // what it had before and still has now
    const int kx0 = x0 > sLX0 ? x0 : sLX0, kx1 = (x0 < sLX0 ? x0 : sLX0) + 31, ky0 = y0 > sLY0 ? y0 : sLY0, ky1 = (y0 < sLY0 ? y0 : sLY0) + 31;
    // The ones that were already there are found by what they are
    static int16_t head[64], next[kLightMax];
    memset(head, 0xFF, sizeof(head));
    auto hash = [](const LSig& l) {
        const u32* w = reinterpret_cast<const u32*>(&l);
        const u32 h = w[0] ^ w[1] * 5u ^ w[3];
        return (h ^ h >> 10 ^ h >> 17) & 63u;
    };
    for (int k = 0; k < sLOldN; ++k)
    {
        const u32 h = hash(sLOld[k]);
        next[k] = head[h], head[h] = static_cast<int16_t>(k);
    }
    static u8 sLKept[kLightMax];
    memset(sLKept, 0, sizeof(sLKept));
    static int16_t fresh[kLightMax];
    int nfresh = 0;
    for (int k = 0; k < sLNewN; ++k)
    {
        int16_t* at = &head[hash(sLNew[k])];
        while (*at >= 0 && memcmp(&sLOld[*at], &sLNew[k], sizeof(LSig)) != 0)
        {
            at = &next[*at];
        }
        if (*at >= 0)
        {
            sLKept[*at] = 1;
            *at = next[*at];
        }
        else
        {
            fresh[nfresh++] = static_cast<int16_t>(k);
        }
    }
    for (int h = 0; h < 64; ++h)
    {
        for (int k = head[h]; k >= 0; k = next[k])
        {
            LightPut(sLOld[k], -1, kx0, ky0, kx1, ky1);
        }
    }
    if (x0 != sLX0 || y0 != sLY0)
    {
        // The new columns and rows take the place of the ones left behind
        const int nx0 = x0 < sLX0 ? x0 : kx1 + 1, nx1 = x0 < sLX0 ? kx0 - 1 : x0 + 31, ny0 = y0 < sLY0 ? y0 : ky1 + 1, ny1 = y0 < sLY0 ? ky0 - 1 : y0 + 31;
        u32 columns = 0;
        for (int x = nx0; x <= nx1; ++x)
        {
            columns |= 1u << (x & 31);
        }
        for (int z = 0; z < 8; ++z)
        {
            for (int y = y0; y <= y0 + 31; ++y)
            {
                const bool whole = y >= ny0 && y <= ny1;
                int16_t(*row)[4] = sLAcc[z][y & 31];
                u32 gone = whole ? 0xFFFFFFFFu : columns;
                // sLRow has the first column at the top bit
                u32 had = 0;
                for (u32 bits = gone, x = 0; bits; bits >>= 1, ++x)
                {
                    if ((bits & 1) && (sLRow[z][y & 31] & (0x80000000u >> x)))
                    {
                        had |= 1u << x;
                    }
                }
                for (u32 bits = had, x = 0; bits; bits >>= 1, ++x)
                {
                    if (bits & 1)
                    {
                        row[x][0] = row[x][1] = row[x][2] = 0;
                    }
                }
                sLDirty[z][y & 31] |= had;
            }
        }
        for (int k = 0; k < sLOldN; ++k)
        {
            if (sLKept[k])
            {
                LightPut(sLOld[k], 1, nx0, y0, nx1, y0 + 31);
                LightPut(sLOld[k], 1, kx0, ny0, kx1, ny1);
            }
        }
        sLX0 = x0, sLY0 = y0;
    }
    for (int k = 0; k < nfresh; ++k)
    {
        LightPut(sLNew[fresh[k]], 1, x0, y0, x0 + 31, y0 + 31);
    }
    memcpy(sLOld, sLNew, sizeof(LSig) * sLNewN);
    sLOldN = sLNewN;
    for (int z = 0; z < 8; ++z)
    {
        for (int y = 0; y < 32; ++y)
        {
            u32 bits = sLDirty[z][y];
            if (!bits)
            {
                continue;
            }
            sLDirty[z][y] = 0;
            u32 some = sLRow[z][y];
            u32* line = sLTab[z][y];
            for (int x = 0; bits; bits >>= 1, ++x)
            {
                if (!(bits & 1))
                {
                    continue;
                }
                const int16_t* c = sLAcc[z][y][x];
                const int r = c[0] >> 4, g = c[1] >> 4, b = c[2] >> 4;
                const u32 w = static_cast<u32>(r > 255 ? 255 : r) << 24 | static_cast<u32>(g > 255 ? 255 : g) << 16 | static_cast<u32>(b > 255 ? 255 : b) << 8;
                line[x] = w;
                some = (some & ~(0x80000000u >> x)) | (c[0] | c[1] | c[2] ? 0x80000000u >> x : 0);
            }
            sLRow[z][y] = some;
            data_cache_hit_writeback(line, 128);
        }
    }
}
// Light at any point, between the nearest corners. 1.0 = full
inline LightSum TableSum(const Vert& w)
{
    LightSum o = {0, 0, 0};
    const int x = static_cast<int>(w.x), y = static_cast<int>(w.y);
    int z = static_cast<int>(w.z + 0.5f);
    z = z < 0 ? 0 : z > 7 ? 7 : z;
    if (x < sLX0 || y < sLY0 || x > sLX0 + 30 || y > sLY0 + 30)
    {
        return o;
    }
    const float fx = w.x - x, fy = w.y - y;
    const u32 *r0 = sLTab[z][y & 31], *r1 = sLTab[z][(y + 1) & 31];
    const u32 c[4] = {r0[x & 31], r0[(x + 1) & 31], r1[x & 31], r1[(x + 1) & 31]};
    if ((c[0] | c[1] | c[2] | c[3]) == 0)
    {
        return o;
    }
    const float k = 2.0f / 255.0f, a = (1.0f - fx) * (1.0f - fy) * k, b = fx * (1.0f - fy) * k, d = (1.0f - fx) * fy * k, e = fx * fy * k;
    o.r = (c[0] >> 24) * a + (c[1] >> 24) * b + (c[2] >> 24) * d + (c[3] >> 24) * e;
    o.g = ((c[0] >> 16) & 0xFF) * a + ((c[1] >> 16) & 0xFF) * b + ((c[2] >> 16) & 0xFF) * d + ((c[3] >> 16) & 0xFF) * e;
    o.b = ((c[0] >> 8) & 0xFF) * a + ((c[1] >> 8) & 0xFF) * b + ((c[2] >> 8) & 0xFF) * d + ((c[3] >> 8) & 0xFF) * e;
    return o;
}

inline const LightSum& CachedSum(const Vert& w, const Light* const* ls, u32 nls)
{
    const int qx = static_cast<int>(w.x * 32.0f + 0.5f), qy = static_cast<int>(w.y * 32.0f + 0.5f), qz = static_cast<int>(w.z * 32.0f + 0.5f);
    const u32 h = (static_cast<u32>(qx) * 73856093u ^ static_cast<u32>(qy) * 19349663u ^ static_cast<u32>(qz) * 83492791u) >> 7;
    LCacheEnt& e = gLCache[h & (kLCacheN - 1)];
    if (e.epoch != gLEpoch || e.qx != static_cast<int16_t>(qx) || e.qy != static_cast<int16_t>(qy) || e.qz != static_cast<int16_t>(qz))
    {
        e.s = SumLights(w, ls, nls);
        e.qx = static_cast<int16_t>(qx), e.qy = static_cast<int16_t>(qy), e.qz = static_cast<int16_t>(qz);
        e.epoch = gLEpoch;
    }
    return e.s;
}
inline u32 LitApply(const LightSum& L, float m, u32 colour)
{
    const float amb = gAmbient;
    float r = m * static_cast<float>((colour >> 16) & 0xFF) * L.r + amb;
    float g = m * static_cast<float>((colour >> 8) & 0xFF) * L.g + amb;
    float b = m * static_cast<float>(colour & 0xFF) * L.b + amb;
    r = r > 255.0f ? 255.0f : r;
    g = g > 255.0f ? 255.0f : g;
    b = b > 255.0f ? 255.0f : b;
    return (colour & 0xFF000000) | (static_cast<u32>(r) << 16) | (static_cast<u32>(g) << 8) | static_cast<u32>(b);
}

void Draw(u32 flags, STexture* tex, Vert* v, int count, u32 baseColour)
{
    if (count < 3 || count > 4 || !tex || v[0].z <= 0.0f)
    {
        return;
    }
    const float tw = tex->field_E_width, th = tex->field_10_height;
    if (flags & kFitToTexture)
    {
        static const float k[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (int i = 0; i < count; ++i)
        {
            v[i].x = v[0].x + k[i][0] * tw;
            v[i].y = v[0].y + k[i][1] * th;
            v[i].z = v[0].z;
            v[i].u = k[i][0] * tw;
            v[i].v = k[i][1] * th;
        }
    }
    if (gTileDraw && !(flags & (kAdditive | kAlphaBlend)))
    {
        // N64: neighbouring tiles do not always round a shared corner the same way, which leaves a thin line between them.
        // Each one covers a little of its neighbours: they are opaque, so nothing shows through.
        float cx = 0.0f, cy = 0.0f;
        for (int i = 0; i < count; ++i)
        {
            cx += v[i].x;
            cy += v[i].y;
        }
        cx /= count;
        cy /= count;
        for (int i = 0; i < count; ++i)
        {
            v[i].x += v[i].x > cx ? N64_TILE_OVERLAP : -N64_TILE_OVERLAP;
            v[i].y += v[i].y > cy ? N64_TILE_OVERLAP : -N64_TILE_OVERLAP;
        }
    }
    if (gHudScaleOn)
    {
        // N64: each quad grows from the zone of the 640x480 screen it is in, so the marker stays in its corner.
        float cx = 0.0f, cy = 0.0f;
        for (int i = 0; i < count; ++i)
        {
            cx += v[i].x;
            cy += v[i].y;
        }
        cx /= count;
        cy /= count;
        // gHudScaleOn: 1 = markers, 2 = pagers, which always grow from the top left corner
        const bool pager = gHudScaleOn == 2;
        const float scale = pager ? N64_PAGER_SCALE : N64_HUD_SCALE;
        const float ax = pager || cx < 213.0f ? 0.0f : (cx > 427.0f ? 640.0f : 320.0f);
        const float ay = pager || cy < 240.0f ? 0.0f : 480.0f;
        // The PC layout touches the screen edges and some parts go past them: moved inside (units of the 640x480 screen).
        const float inset_x = ax == 0.0f ? N64_HUD_INSET_LEFT : (ax == 640.0f ? -N64_HUD_INSET_RIGHT : 0.0f);
        const float inset_y = ay == 0.0f ? N64_HUD_INSET_TOP : -N64_HUD_INSET_TOP;
        for (int i = 0; i < count; ++i)
        {
            v[i].x = ax + (v[i].x - ax) * scale + inset_x;
            v[i].y = ay + (v[i].y - ay) * scale + inset_y;
        }
    }
    for (int i = 0; i < count; ++i)
    {
        v[i].w = v[i].z;
    }
    if (!(flags & kUseVertexDiffuse))
    {
        const u32 g = baseColour & 0xFF;
        for (int i = 0; i < count; ++i)
        {
            v[i].diff = 0xFF000000u | (g << 16) | (g << 8) | g;
            v[i].spec = 255;
        }
    }
#if N64_DEBUG_OVERLAY
    const u32 prof_lights_t0 = gta2_prof_now();
#endif
    // Pictures placed on the screen itself (the floating scores) have depth 0.0001 and no world position: no light on them.
    if (gN64Lights && (flags & kLighting) && gAmbient != 255.0f && v[0].z > 0.00011f)
    {
        // The game appends the world-space positions after the screen vertices.
        if (gLTable)
        {
            const float m = static_cast<u8>(baseColour) * (1.0f / 255.0f);
            for (int i = 0; i < count; ++i)
            {
                v[i].diff = LitApply(TableSum(v[i + 4]), m, v[i].diff);
            }
        }
        else
        {
        // Box of the quad's world points; only the lights of the cells under the box get in, and among those only the ones whose radius reaches the box.
        static const Light* near_ls[48]; // static: no compiler fill on each draw
        u32 nnear = 0;
        if (gActiveCount)
        {
            float bx0 = v[4].x, bx1 = v[4].x, by0 = v[4].y, by1 = v[4].y, bz0 = v[4].z, bz1 = v[4].z;
            for (int i = 1; i < count; ++i)
            {
                const Vert& w = v[i + 4];
                if (w.x < bx0) bx0 = w.x;
                if (w.x > bx1) bx1 = w.x;
                if (w.y < by0) by0 = w.y;
                if (w.y > by1) by1 = w.y;
                if (w.z < bz0) bz0 = w.z;
                if (w.z > bz1) bz1 = w.z;
            }
            ++gDrawStamp;
            const int cx0 = BinCell(bx0), cx1 = BinCell(bx1), cy0 = BinCell(by0), cy1 = BinCell(by1);
            for (int cy = cy0; cy <= cy1 && nnear < 48; ++cy)
            {
                for (int cx = cx0; cx <= cx1; ++cx)
                {
                    const int cell = (cx & (kBinDim - 1)) + (cy & (kBinDim - 1)) * kBinDim;
                    for (int e = gBinHead[cell]; e >= 0 && nnear < 48; e = gBinNext[e])
                    {
                        const u32 li = gBinLight[e];
                        if (gLightStamp[li] == gDrawStamp)
                        {
                            continue;
                        }
                        gLightStamp[li] = gDrawStamp;
                        const Light& l = gLights[li];
                        const float dx = l.x < bx0 ? bx0 - l.x : (l.x > bx1 ? l.x - bx1 : 0.0f);
                        const float dy = l.y < by0 ? by0 - l.y : (l.y > by1 ? l.y - by1 : 0.0f);
                        const float dz = l.z < bz0 ? bz0 - l.z : (l.z > bz1 ? l.z - bz1 : 0.0f);
                        if (dx * dx + dy * dy + dz * dz <= l.radiusSq)
                        {
                            near_ls[nnear++] = &l;
                        }
                    }
                }
            }
        }
        if (nnear == 0)
        {
            // no light nearby: ambient only (same for the 4 vertices)
            const u32 a = static_cast<u32>(gAmbient > 255 ? 255 : gAmbient < 0 ? 0 : gAmbient);
            const u32 amb = a | (a << 8) | (a << 16);
            for (int i = 0; i < count; ++i)
            {
                v[i].diff = (v[i].diff & 0xFF000000) | amb;
            }
        }
        else
        {
            const float m = static_cast<u8>(baseColour) * (1.0f / 255.0f);
            if (gN64Lights >= 2)
            {
            // smooth (gouraud) mode: sum per world corner, with a per-frame cache
            for (int i = 0; i < count; ++i)
            {
                v[i].diff = LitApply(CachedSum(v[i + 4], near_ls, nnear), m, v[i].diff);
            }
            }
            else
            {
            // default mode: one light sum at the quad center, applied to the 4 vertices (flat per-block lighting)
            Vert ctr = v[4];
            for (int i = 1; i < count; ++i)
            {
                ctr.x += v[i + 4].x, ctr.y += v[i + 4].y, ctr.z += v[i + 4].z;
            }
            const float inv = 1.0f / static_cast<float>(count);
            ctr.x *= inv, ctr.y *= inv, ctr.z *= inv;
            const LightSum L = SumLights(ctr, near_ls, nnear);
            for (int i = 0; i < count; ++i)
            {
                v[i].diff = LitApply(L, m, v[i].diff);
            }
            }
        }
        }
    }
#if N64_DEBUG_OVERLAY
    gta2_prof_add(18, prof_lights_t0); // PROF_LIGHTS
    const u32 prof_capture_t0 = gta2_prof_now();
#endif
    const u32 blend = (flags & kAdditive) ? kBlendAdditive : (flags & kAlphaBlend) ? kBlendAlpha : kBlendOpaque;
#ifdef N64
    // N64: converts the texture now (the engine reuses shared, damage and digit textures within the same frame)
    u32 texId;
    {
        const float ax = v[1].x - v[0].x, ay = v[1].y - v[0].y, bx = v[2].x - v[0].x, by = v[2].y - v[0].y;
        const float a_scr = fabsf(ax * by - bx * ay);
        const float a_tex = fabsf((v[1].u - v[0].u) * (v[2].v - v[0].v) - (v[2].u - v[0].u) * (v[1].v - v[0].v));
        texId = gta2_n64_tex_capture(reinterpret_cast<N64Tex*>(tex->field_1C_ptr), a_scr, a_tex, blend == kBlendAdditive);
    }
#if N64_DEBUG_OVERLAY
    gta2_prof_add(17, prof_capture_t0); // PROF_CAPTURE
#endif
    if (gta2_n64_tex_token_empty(texId)) // texture with no visible pixel: would draw nothing
    {
        return;
    }
#else
    const u32 texId = static_cast<u32>(reinterpret_cast<intptr_t>(tex->field_1C_ptr));
#endif
#ifdef N64
    if (gta2_n64_world)
    {
        const int kind = gTileDraw ? 1 : gta2_frame_world_flags();
        if (kind >= 0)
        {
            gta2_n64_world_quad(texId, blend, kind, v, count, 1.0f / tw, 1.0f / th);
            return;
        }
    }
#endif
    static const int kFan[2][3] = {{0, 1, 2}, {0, 2, 3}};
    for (int t = 0; t < count - 2; ++t)
    {
        for (int c = 0; c < 3; ++c)
        {
            const Vert& s = v[kFan[t][c]];
            const u32 d = s.diff;
            FrameVertex fv = {s.x - 0.5f, s.y - 0.5f, s.w, s.u / tw, s.v / th,
                              ((d >> 16) & 0xFF) | (d & 0xFF00) | ((d & 0xFF) << 16) | (d & 0xFF000000u)};
            gta2_frame_push_vertex(texId, blend, fv);
        }
    }
}

#ifdef N64
// 1 when the map tiles have the same shade in their four corners (all the time, except at dusk with the coloured lights)
extern "C" int gta2_n64_flat_light(void)
{
    return !(gN64Lights && gAmbient != 255.0f) && gta2_frame_world_flags() >= 0;
}
#endif
// Tiles: default UVs cover the 64x64 tile; flags rotate (0x20/0x40/0x60) and
// flip (0x08 vertical, 0x10 horizontal) the mapping.
void Capture(u32 flags, STexture* t, const Vert* v, int count, u32 colour, const float* uv);
extern bool sCapOn;
void DrawTile(u32 flags, STexture* tex, Vert* p, u32 colour)
{
#ifdef N64
    if (sCapOn || gta2_n64_world && tex && p[0].z > 0.0f && !(flags & (kUseVertexDiffuse | kFitToTexture)) &&
        !(gN64Lights && (flags & kLighting) && gAmbient != 255.0f) && gta2_frame_world_flags() >= 0)
    {
        // What the rotations and flips below come to, for each combination of the four flags (0x08, 0x10, 0x20, 0x40)
        static const u8 kOrder[16][4] = {{0, 1, 2, 3}, {1, 0, 3, 2}, {3, 2, 1, 0}, {2, 3, 0, 1}, {3, 0, 1, 2}, {0, 3, 2, 1}, {2, 1, 0, 3}, {1, 2, 3, 0},
                                         {2, 3, 0, 1}, {3, 2, 1, 0}, {1, 0, 3, 2}, {0, 1, 2, 3}, {1, 2, 3, 0}, {2, 1, 0, 3}, {0, 3, 2, 1}, {3, 0, 1, 2}};
        static const float kWhole[8] = {0.5f, 0.5f, 63.4999f, 0.5f, 63.4999f, 63.4999f, 0.5f, 63.4999f};
        const u8* order = kOrder[(flags >> 3) & 15];
        float uv[8];
        for (int i = 0; i < 4; ++i)
        {
            const int k = order[i];
            p[i].w = p[i].z;
            uv[i * 2] = (flags & kTileUVGiven) ? p[k].u : kWhole[k * 2];
            uv[i * 2 + 1] = (flags & kTileUVGiven) ? p[k].v : kWhole[k * 2 + 1];
        }
        if (sCapOn)
        {
            Capture(flags, tex, p, 4, colour, uv);
            return;
        }
        const u32 blend = (flags & kAdditive) ? kBlendAdditive : (flags & kAlphaBlend) ? kBlendAlpha : kBlendOpaque;
        gta2_n64_world_tile(reinterpret_cast<N64Tex*>(tex->field_1C_ptr), blend, p, uv, colour & 0xFF);
        return;
    }
#endif
    u32 drawFlags = flags;
    if (!(flags & kTileUVGiven))
    {
        const float lo = 0.5f, hi = 63.4999f;
        p[0].u = lo, p[0].v = lo;
        p[1].u = hi, p[1].v = lo;
        p[2].u = hi, p[2].v = hi;
        p[3].u = lo, p[3].v = hi;
    }
    float u[4], w[4];
    for (int i = 0; i < 4; ++i)
    {
        u[i] = p[i].u, w[i] = p[i].v;
    }
    auto assign = [&](const int (&order)[4]) {
        for (int i = 0; i < 4; ++i)
        {
            p[i].u = u[order[i]], p[i].v = w[order[i]];
        }
        for (int i = 0; i < 4; ++i)
        {
            u[i] = p[i].u, w[i] = p[i].v;
        }
    };
    switch (flags & 0x60)
    {
        case 0x20:
            assign({3, 0, 1, 2});
            break;
        case 0x40:
            drawFlags = flags ^ 0x18; // 180 degrees: both flips
            break;
        case 0x60:
            assign({1, 2, 3, 0});
            break;
    }
    if (drawFlags & 0x08)
    {
        assign({1, 0, 3, 2});
    }
    if (drawFlags & 0x10)
    {
        assign({3, 2, 1, 0});
    }
    Draw(drawFlags, tex, p, 4, colour);
}

// ---- the blocks that are not plain: slopes, diagonals, parts of a block ----
// The engine works out each of their faces from scratch, in every frame. Here it does so once for each kind of block, seen from nine places around it, and
// the faces are kept (n64_faces.h); drawing them is then only putting their corners on the screen. See N64_Special in MapRenderer.cpp.
N64Face sCap[64];
int sCapN, sCapBad;
bool sCapOn;
float sCapO[3];
void Capture(u32 flags, STexture* t, const Vert* v, int count, u32 colour, const float* uv)
{
    if (sCapN == static_cast<int>(sizeof(sCap) / sizeof(sCap[0])) || (flags & (kAdditive | kUseVertexDiffuse | kFitToTexture)))
    {
        sCapBad = 1;
        return;
    }
    float area = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        const Vert &a = v[i], &b = v[(i + 1) % count];
        area += a.x * b.y - b.x * a.y;
    }
    if (area < 0.5f && area > -0.5f)
    {
        return; // seen from its edge
    }
    N64Face& f = sCap[sCapN++];
    memset(&f, 0, sizeof(f));
    f.texture = t;
    f.count = static_cast<u8>(count);
    f.colour = static_cast<u8>(colour);
    f.turn = area > 0.0f;
    f.wide = count == 4 && !(flags & (kAdditive | kAlphaBlend));
    f.whole = count == 4;
    for (int i = 0; i < count; ++i)
    {
        const float x = (v[i + 4].x - sCapO[0]) * 64.0f + 0.5f, y = (v[i + 4].y - sCapO[1]) * 64.0f + 0.5f, z = (v[i + 4].z - sCapO[2]) * 64.0f + 0.5f;
        if (x < 0.0f || x > 65.0f || y < 0.0f || y > 65.0f || z < 0.0f || z > 65.0f)
        {
            sCapBad = 1;
            return;
        }
        f.at[i][0] = static_cast<u8>(x), f.at[i][1] = static_cast<u8>(y), f.at[i][2] = static_cast<u8>(z);
        const float s = uv[i * 2] * 4.0f, r = uv[i * 2 + 1] * 4.0f;
        f.uv[i][0] = static_cast<u8>(s < 0.0f ? 0.0f : s > 255.0f ? 255.0f : s), f.uv[i][1] = static_cast<u8>(r < 0.0f ? 0.0f : r > 255.0f ? 255.0f : r);
    }
}

u32 gGlobals[64];
int gScreenTable[1700];
} // namespace

// ---------------------------------------------------------------------------
// Exported interface. Signatures match the game's T_* typedefs exactly
// (gbh_graphics.hpp); exports.cpp checks that at compile time.
extern "C" {

void CC ConvertColourBank(BYTE*)
{
}
s32 CC DrawLine(s32, s32 a2, s32, s32 a4, s32)
{
    return abs(a4 - a2);
}
void CC SetShadeTableA(s32, s32, s32, s32, s32)
{
}
s32* CC MakeScreenTable(s32 value, s32 step, u32 count)
{
    s32* p = gScreenTable;
    for (u32 i = 0; i < count && i < 1700; ++i)
    {
        *p++ = value;
        value += step;
    }
    return p;
}

u32 CC gbh_InitDLL(SVideo*)
{
    static const u32 kCacheDefaults[12] = {10, 62, 62, 88, 1, 0, 110, 126, 126, 40, 10, 0};
    memcpy(&gGlobals[40], kCacheDefaults, sizeof(kCacheDefaults));
    return 1;
}
s32 CC gbh_Init(s32)
{
    return 0;
}
void CC gbh_CloseDLL()
{
}
void CC gbh_CloseScreen(SVideo*)
{
}
u32* CC gbh_GetGlobals()
{
    return gGlobals;
}
s32 CC gbh_GetUsedCache(s32)
{
    return 0;
}
s32 CC gbh_SetColourDepth()
{
    return 1;
}
s32 CC gbh_SetCamera(float, float, float, float)
{
    return 0;
}
void CC gbh_SetWindow(float left, float top, float right, float bottom)
{
    gWinLeft = left, gWinTop = top, gWinRight = right, gWinBottom = bottom;
}
#ifndef N64_AMBIENT_FLOOR
#define N64_AMBIENT_FLOOR 100 /* 0..255: minimum light (the PC ambient is quite dark; on N64 the picture is small and the TV darkens it further). 0 = like PC */
#endif
void CC gbh_SetAmbient(float a)
{
    gAmbient = a * 255.0f;
#ifdef N64
    if (gAmbient < static_cast<float>(N64_AMBIENT_FLOOR))
    {
        gAmbient = static_cast<float>(N64_AMBIENT_FLOOR);
    }
#endif
}
void gta2_n64_capture_begin(float x, float y, float z)
{
    sCapOn = true;
    sCapN = sCapBad = 0;
    sCapO[0] = x, sCapO[1] = y, sCapO[2] = z;
}
// how many, or -1 if there is something in it that cannot be kept
int gta2_n64_capture_end(const N64Face** faces)
{
    sCapOn = false;
    *faces = sCap;
    return sCapBad ? -1 : sCapN;
}
extern void gta2_n64_screen_scale(float* s); // render_n64.c
extern void gta2_n64_map_fan(int tile, int count, const int32_t* x, const int32_t* y, const u32* rgba, const u8 (*uv)[2], const u32 (*w)[2]);
static struct { float k, inv_top; u32 seen[3]; float inv[65]; u32 w[65][2]; float s[4], cx, cy; int z, ambient; } sFl;
// before the ones of a layer: height of the camera above it, scale of the projection, centre of the screen
void gta2_n64_faces_layer(int z, float height, float k, float cx, float cy)
{
    gta2_n64_screen_scale(sFl.s);
    sFl.s[0] *= 4.0f, sFl.s[1] *= 4.0f, sFl.s[2] *= 4.0f, sFl.s[3] *= 4.0f;
    sFl.z = z, sFl.k = k, sFl.cx = cx - 0.5f, sFl.cy = cy - 0.5f;
    sFl.ambient = gta2_n64_lights_ambient();
    sFl.inv_top = height - 1.0f;
    for (int i = 0; i <= 64; i += 8) // the others when they are needed
    {
        const float d = height - static_cast<float>(i) * (1.0f / 64.0f);
        sFl.inv[i] = 1.0f / d;
        sFl.w[i][0] = static_cast<u32>(65536.0f * d * (1.0f / sFl.inv_top));
        sFl.w[i][1] = static_cast<u32>(65536.0f * sFl.inv_top * sFl.inv[i]);
    }
    sFl.seen[0] = sFl.seen[1] = sFl.seen[2] = 0;
}
// (wx, wy): the block in the world; (rx, ry): from the camera
void gta2_n64_faces_draw(const N64Face* f, int n, int wx, int wy, float rx, float ry)
{
    bool lit = false;
    if (sFl.ambient >= 0)
    {
        const int x = wx & 31, y = wy & 31;
        const u32 m = 0x80000000u >> x | 0x80000000u >> ((x + 1) & 31);
        lit = ((sLRow[sFl.z][y] | sLRow[sFl.z][(y + 1) & 31] | sLRow[sFl.z + 1][y] | sLRow[sFl.z + 1][(y + 1) & 31]) & m) != 0 && wx >= sLX0 && wy >= sLY0 &&
            wx <= sLX0 + 30 && wy <= sLY0 + 30;
    }
    for (; n--; ++f)
    {
        int32_t X[4], Y[4];
        const int count = f->count;
        for (int i = 0; i < count; ++i)
        {
            const int z = f->at[i][2];
            if ((z & 7) && !(sFl.seen[z >> 5] & (1u << (z & 31))))
            {
                sFl.seen[z >> 5] |= 1u << (z & 31);
                const float d = sFl.inv_top + 1.0f - static_cast<float>(z) * (1.0f / 64.0f);
                sFl.inv[z] = 1.0f / d;
                sFl.w[z][0] = static_cast<u32>(65536.0f * d * (1.0f / sFl.inv_top));
                sFl.w[z][1] = static_cast<u32>(65536.0f * sFl.inv_top * sFl.inv[z]);
            }
            const float s = sFl.k * sFl.inv[z];
            float x = (rx + static_cast<float>(f->at[i][0]) * (1.0f / 64.0f)) * s + sFl.cx, y = (ry + static_cast<float>(f->at[i][1]) * (1.0f / 64.0f)) * s + sFl.cy;
            if (!(x > -2000.0f && x < 2600.0f && y > -2000.0f && y < 2600.0f))
            {
                goto next;
            }
            X[i] = static_cast<int32_t>(x * sFl.s[0] + 32768.0f) - 32768;
            Y[i] = static_cast<int32_t>(y * sFl.s[1] + 32768.0f) - 32768;
        }
        {
            int32_t area = 0, x0 = X[0], x1 = X[0], y0 = Y[0], y1 = Y[0];
            for (int i = 0; i < count; ++i)
            {
                const int j = i + 1 == count ? 0 : i + 1;
                area += X[i] * Y[j] - X[j] * Y[i];
                x0 = X[i] < x0 ? X[i] : x0, x1 = X[i] > x1 ? X[i] : x1, y0 = Y[i] < y0 ? Y[i] : y0, y1 = Y[i] > y1 ? Y[i] : y1;
            }
            if (area == 0 || (area > 0) != (f->turn != 0) || x1 <= 0 || y1 <= 0 || x0 >= static_cast<int32_t>(sFl.s[2]) || y0 >= static_cast<int32_t>(sFl.s[3]))
            {
                continue;
            }
            if (f->whole)
            {
                // to whole pixels, and over a little of its neighbours, as the other tiles
                const int32_t mx = (x0 + x1) >> 1, my = (y0 + y1) >> 1, ox = f->wide ? static_cast<int32_t>(sFl.s[0]) : 0, oy = f->wide ? static_cast<int32_t>(sFl.s[1]) : 0;
                for (int i = 0; i < 4; ++i)
                {
                    X[i] = (X[i] + (X[i] > mx ? ox : -ox) + 2) & ~3;
                    Y[i] = (Y[i] + (Y[i] > my ? oy : -oy) + 2) & ~3;
                }
            }
            u32 rgba[4], w[4][2];
            const u32 flat = static_cast<u32>(sFl.ambient >= 0 ? sFl.ambient : f->colour) * 0x01010100u | 0xFFu;
            const u32 grey = f->colour * 0x010101u;
            const float m = static_cast<float>(f->colour) * (1.0f / 255.0f);
            for (int i = 0; i < count; ++i)
            {
                rgba[i] = flat;
                if (lit)
                {
                    Vert c;
                    c.x = static_cast<float>(wx) + static_cast<float>(f->at[i][0]) * (1.0f / 64.0f);
                    c.y = static_cast<float>(wy) + static_cast<float>(f->at[i][1]) * (1.0f / 64.0f);
                    c.z = static_cast<float>(sFl.z) + static_cast<float>(f->at[i][2]) * (1.0f / 64.0f);
                    rgba[i] = LitApply(TableSum(c), m, grey) << 8 | 0xFFu;
                }
                w[i][0] = sFl.w[f->at[i][2]][0], w[i][1] = sFl.w[f->at[i][2]][1];
            }
            gta2_n64_map_fan(f->tile, count, X, Y, rgba, f->uv, w);
        }
    next:;
    }
}
int gta2_n64_lights_table(void)
{
    return gLTable;
}
int gta2_n64_lights_begin(int lists)
{
    gLTable = lists != 0;
    if (!lists)
    {
        sLX0 = -1000; // its memory is used for something else
    }
    sLNewN = 0;
    return 0;
}
void gta2_n64_lights_end(int x0, int y0)
{
    if (gLTable)
    {
        LightsUpdate(x0, y0);
    }
}
// light everywhere, 0..255, or -1 when each block has its own shade and nothing else
int gta2_n64_lights_ambient(void)
{
    return gN64Lights && gAmbient != 255.0f ? static_cast<int>(gAmbient > 255.0f ? 255.0f : gAmbient) : -1;
}
// Which blocks of a layer have some light, one bit each from the left (0x80000000): on their sides, on their tops. 1 if any top has
int gta2_n64_lights_layer(int z, int x0, int y0, int ny, u32* near_side, u32* near_lid, u32** table)
{
    *table = sLTab[z][0];
    const int turn = x0 & 31;
    auto cells = [turn](const u32* rows, int y) {
        u32 m = rows[y & 31] | rows[(y + 1) & 31];
        m = turn ? m << turn | m >> (32 - turn) : m;
        return m | m << 1;
    };
    u32 any = 0;
    for (int k = 0; k < 32; ++k)
    {
        near_lid[k] = k < ny ? cells(sLRow[z + 1], y0 + k) : 0;
        near_side[k] = k < ny ? near_lid[k] | cells(sLRow[z], y0 + k) : 0;
        any |= near_lid[k];
    }
    return any != 0;
}
void CC gbh_ResetLights()
{
    if (gLTable)
    {
        return;
    }
    gLightCount = 0;
    gActiveCount = 0;
    gBinUsed = 0;
    if (++gLEpoch == 0) { memset(gLCache, 0, sizeof(gLCache)); gLEpoch = 1; }
    memset(gBinHead, 0xFF, sizeof(gBinHead)); // -1 = celula vazia
}
s32 CC gbh_AddLight(SLight* l)
{
    if (gLTable)
    {
        if ((l->field_0 & 0x30000) == 0x10000 && (l->field_0 & 0xFF) && sLNewN < kLightMax)
        {
            sLNew[sLNewN++] = {l->field_4_x, l->field_8_y, l->field_C_z, static_cast<u32>(l->field_0), static_cast<u32>(l->field_10_colour)};
        }
        return 0;
    }
    if (gLightCount >= 256)
    {
        return -1;
    }
    Light& d = gLights[gLightCount];
    const float k = 1.0f / 255.0f;
    d.flags = l->field_0;
    d.brightness = (l->field_0 & 0xFF) * k;
    d.x = l->field_4_x, d.y = l->field_8_y, d.z = l->field_C_z;
    d.r = ((l->field_10_colour >> 16) & 0xFF) * k;
    d.g = ((l->field_10_colour >> 8) & 0xFF) * k;
    d.b = (l->field_10_colour & 0xFF) * k;
    d.radius = ((l->field_0 >> 8) & 0xFF) * k * 8.0f;
    d.radiusSq = d.radius * d.radius;
    d.invRadius = d.radius > 0 ? 1.0f / d.radius : 0;
    d.invRadiusSq = d.radiusSq > 0 ? 1.0f / d.radiusSq : 0;
    d.pr = d.r * d.brightness * N64_LIGHT_GAIN, d.pg = d.g * d.brightness * N64_LIGHT_GAIN, d.pb = d.b * d.brightness * N64_LIGHT_GAIN;
    if ((d.flags & 0x30000) == 0x10000)
    {
        gActiveLights[gActiveCount++] = static_cast<u16>(gLightCount);
        BinInsert(gLightCount);
    }
    return static_cast<s32>(gLightCount++ * 0x2C);
}

void CC gbh_BeginScene()
{
#ifdef N64
    gta2_n64_world_begin();
#endif
}
void CC gbh_EndScene()
{
}
void CC gbh_BeginLevel()
{
}
void CC gbh_EndLevel()
{
}

#ifdef N64
// Current physical palette pointer (nullptr if not yet registered). The renderer calls this on each draw: a texture
// created BEFORE its palette was registered (or with the palette re-registered later) still finds the right palette.
extern "C" const uint32_t* gta2_n64_palette_ptr(int id)
{
    if (id < 0 || id >= kMaxPalettes || !gPalettes || !gPalettes[id].loaded)
    {
        return nullptr;
    }
    return reinterpret_cast<const uint32_t*>(gPalettes[id].original);
}

// Called before registering a level's palettes. Never frees or moves the old tables (pointers already handed to the
// engine stay valid); only grows, copying the entries.
extern "C" void gta2_n64_palettes_reserve(int n)
{
    if (n > 16384)
    {
        n = 16384;
    }
    if (n <= kMaxPalettes)
    {
        return;
    }
    Palette* np = static_cast<Palette*>(calloc(static_cast<size_t>(n), sizeof(Palette)));
    u16 (*ns)[4] = static_cast<u16 (*)[4]>(calloc(static_cast<size_t>(n), 4 * sizeof(u16)));
    if (!np || !ns)
    {
        free(np);
        free(ns);
        return;
    }
    if (gPalettes)
    {
        memcpy(np, gPalettes, static_cast<size_t>(kMaxPalettes) * sizeof(Palette));
        memcpy(ns, gStub, static_cast<size_t>(kMaxPalettes) * 4 * sizeof(u16));
        // the old palettes already point at the old stub: we copy the pointers too, so the old stub stays alive (not freed)
    }
    gPalettes = np;
    ++gta2_n64_pal_epoch;
    gStub = ns;
    kMaxPalettes = n;
}
#endif

u32 CC gbh_RegisterPalette(s32 id, DWORD* data)
{
    if (id < 0 || id >= kMaxPalettes)
    {
#ifdef N64
        PalReject("RegisterPalette", id);
#endif
        return 0;
    }
    DWORD* p = data;
#ifdef N64
    // Palettes mapped from ROM are read-only: writing to them becomes a cartridge bus write
    // ("PI writing in progress"). The renderer already treats index 0 as transparent.
    if (reinterpret_cast<uintptr_t>(data) < 0xB0000000u)
#endif
    for (int i = 0; i < 256; ++i, ++p)
    {
        if (i == 0)
        {
            *p = 0; // colour 0 is transparent
        }
        else if (*p == 0)
        {
            *p = 0x10000; // keeps other black entries opaque
        }
    }
    Palette& pal = gPalettes[id];
#ifdef N64
    ++gta2_n64_pal_epoch;
#endif
#ifdef N64
    // No renderer: does not convert or allocate 1 KB per palette; all point to a shared block.
    {
        const u32 sid = static_cast<u32>(id);
        memcpy(&gStub[id][0], &sid, 4);
        pal.data565 = &gStub[id][2];
        pal.original = data;
        pal.loaded = 1;
        return static_cast<u32>(id);
    }
#endif
    free(pal.data565 ? pal.data565 - 2 : nullptr);
    u16* block = static_cast<u16*>(malloc((2 + 512) * sizeof(u16)));
    const u32 id32 = static_cast<u32>(id);
    memcpy(block, &id32, 4);
    pal.data565 = block + 2;
    pal.original = data;
    pal.loaded = 1;
    for (int i = 0; i < 256; ++i)
    {
        pal.data565[i] = pal.data565[256 + i] = ToRGB565(data[i * 64]);
    }
    return static_cast<u32>(id);
}
void CC gbh_FreePalette(s32 id)
{
    if (id >= 0 && id < kMaxPalettes && gPalettes[id].data565)
    {
#ifdef N64
        ++gta2_n64_pal_epoch;
#endif
#ifndef N64
        free(gPalettes[id].data565 - 2);
#endif
        gPalettes[id] = Palette();
    }
}


STexture* CC gbh_RegisterTexture(s32 width, s32 height, BYTE* data, s32 palId, char_type)
{
    STexture* t = NewTexture(width, height, data);
    if (palId >= 0 && palId < kMaxPalettes)
    {
        t->field_12_bPalIsValid = static_cast<u8>(gPalettes[palId].loaded);
        t->field_18_pPaltData = gPalettes[palId].data565;
    }
#ifdef N64
    else
    {
        PalReject("RegisterTexture", palId);
    }
#endif
    UploadPaletted(t);
    return t;
}
void CC gbh_AssignPalette(STexture* t, s32 palId)
{
    if (palId < 0 || palId >= kMaxPalettes)
    {
#ifdef N64
        PalReject("AssignPalette", palId);
#endif
        return;
    }
    t->field_18_pPaltData = gPalettes[palId].data565;
    t->field_12_bPalIsValid = static_cast<u8>(gPalettes[palId].loaded);
    if (!(t->field_13_flags & 1))
    {
        UploadPaletted(t);
    }
}
STexture* CC gbh_LockTexture(STexture* t)
{
    t->field_8_locked_pixels_ptr = t->field_14_original_pixel_data_ptr;
    t->field_13_flags |= 1;
    t->field_6_pal_size = 256;
    return t;
}
STexture* CC gbh_UnlockTexture(STexture* t)
{
    t->field_6_pal_size = 0;
    t->field_8_locked_pixels_ptr = nullptr;
    t->field_13_flags &= 0xFE;
    UploadPaletted(t);
    return t;
}
void CC gbh_FreeTexture(STexture* t)
{
#ifdef N64
    gta2_n64_tex_forget(reinterpret_cast<const N64Tex*>(t->field_1C_ptr));
    if (t->field_1C_ptr != static_cast<void*>(&gSpareInfo))
    {
        free(t->field_1C_ptr); // N64Tex descriptor
    }
    if (t == &gSpareTexture)
    {
        return;
    }
#endif
    free(t);
}

s32 CC gbh_InitImageTable(s32 size)
{
    gImages = static_cast<ImageEntry*>(calloc(size, sizeof(ImageEntry)));
    gImageCount = gImages ? static_cast<u32>(size) : 0;
    return gImages ? 0 : -1;
}
s32 CC gbh_FreeImageTable()
{
    for (u32 i = 0; i < gImageCount; ++i)
    {
        if (gImages[i].loaded)
        {
            gbh_FreeTexture(gImages[i].tex);
            free(gImages[i].pixels);
        }
    }
    free(gImages);
    gImages = nullptr;
    gImageCount = 0;
    return 0;
}
#ifdef N64
// N64: the menu screens (16-bit TGA, up to 640x480) become, at load time, a copy at HALF the resolution (2x2 average) in
// RGBA5551, 64-byte aligned, which the renderer draws with the RDP (render_n64.c, kind 3 command). Half resolution because the output is
// 320x240 (menu in 640x480). The 16-bit TGA is stored bottom-up and, in ROM, big-endian (tools/le2be.py).
// The copy only exists while the menu is open (gbh_FreeImageTable frees it).
static u8* ImageHalf16(const u8* src, int w, int h)
{
    const int hw = (w + 1) / 2, hh = (h + 1) / 2;
    const size_t bytes = (static_cast<size_t>(hw) * hh * 2 + 63) & ~static_cast<size_t>(63);
    u16* out = static_cast<u16*>(memalign(64, bytes));
    if (!out)
    {
        return nullptr;
    }
    for (int y = 0; y < hh; ++y)
    {
        const int ya = h - 1 - 2 * y;
        const int yb = ya > 0 ? ya - 1 : ya;
        for (int x = 0; x < hw; ++x)
        {
            const int xa = 2 * x;
            const int xb = xa + 1 < w ? xa + 1 : xa;
            const int ys[2] = {ya, yb};
            const int xs[2] = {xa, xb};
            unsigned r = 0, g = 0, b = 0;
            for (int j = 0; j < 2; ++j)
            {
                for (int i = 0; i < 2; ++i)
                {
                    const u8* q = src + (static_cast<size_t>(ys[j]) * w + xs[i]) * 2;
                    const unsigned v = (static_cast<unsigned>(q[0]) << 8) | q[1];
                    r += (v >> 10) & 31;
                    g += (v >> 5) & 31;
                    b += v & 31;
                }
            }
            out[static_cast<size_t>(y) * hw + x] = static_cast<u16>(((r >> 2) << 11) | ((g >> 2) << 6) | ((b >> 2) << 1) | 1);
        }
    }
    data_cache_hit_writeback_invalidate(out, bytes);
    return reinterpret_cast<u8*>(out);
}
// used by render_n64.c: reduced copy of image 'idx' (width/height already halved), or nullptr
extern "C" const uint16_t* gta2_n64_image_get(int idx, int* w, int* h)
{
    if (idx < 0 || static_cast<u32>(idx) >= gImageCount || !gImages[idx].loaded || !gImages[idx].pixels)
    {
        return nullptr;
    }
    *w = static_cast<int>((gImages[idx].w + 1) / 2);
    *h = static_cast<int>((gImages[idx].h + 1) / 2);
    return reinterpret_cast<const uint16_t*>(gImages[idx].pixels);
}
#endif
#ifdef N64
extern "C" const void* gta2_n64_map_file(const char* path, long offset);
extern "C" void gta2_n64_rom_copy(void* dst, const void* src, unsigned len);
// N64: loads a menu screen (16-bit TGA in ROM, big-endian) DIRECTLY from ROM, without the engine's 600 KB buffer (fopen/malloc/fread/free):
// reads only two rows at a time (PI DMA to a fixed aligned buffer) and immediately writes the half-size copy (ImageHalf16).
// Returns the index in the image table (>= 0) or < 0 on error.
extern "C" s32 gta2_n64_image_from_rom(const char* path)
{
    const u8* rom = static_cast<const u8*>(gta2_n64_map_file(path, 0));
    if (!rom)
    {
        return -3;
    }
    u8 hdr[24] __attribute__((aligned(8)));
    gta2_n64_rom_copy(hdr, rom, 20);
    const int idlen = hdr[0];
    const int w = (hdr[12] << 8) | hdr[13];
    const int h = (hdr[14] << 8) | hdr[15];
    if (hdr[1] != 0 || hdr[2] != 2 || hdr[16] != 16 || w <= 0 || h <= 0 || w > 640 || h > 480)
    {
        return -2;
    }
    for (u32 i = 0; i < gImageCount; ++i)
    {
        if (gImages[i].loaded)
        {
            continue;
        }
        const int hw = (w + 1) / 2, hh = (h + 1) / 2;
        const size_t bytes = (static_cast<size_t>(hw) * hh * 2 + 63) & ~static_cast<size_t>(63);
        u16* out = static_cast<u16*>(memalign(64, bytes));
        if (!out)
        {
            return -4;
        }
        static u8 rowbuf[2 * 640 * 2 + 32] __attribute__((aligned(16)));
        const uint32_t pix0 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(rom) & 0x1FFFFFFFu) + 18u + static_cast<uint32_t>(idlen);
        for (int y = 0; y < hh; ++y)
        {
            const int ya = h - 1 - 2 * y;          // 16-bit TGA: bottom-up
            const int yb = ya > 0 ? ya - 1 : ya;
            const uint32_t pi = pix0 + static_cast<uint32_t>(yb) * static_cast<uint32_t>(w) * 2u;
            const unsigned len = static_cast<unsigned>(ya - yb + 1) * static_cast<unsigned>(w) * 2u;
            u8* base = rowbuf + (pi & 7u);          // same alignment (mod 8) as the ROM, a dma_read requirement
            data_cache_hit_writeback_invalidate(base, len);
            dma_read(base, pi, len);
            const u8* rowA[2] = {base + static_cast<size_t>(w) * 2u * (ya - yb), base}; // [0] = row ya, [1] = row yb
            for (int x = 0; x < hw; ++x)
            {
                const int xa = 2 * x;
                const int xb = xa + 1 < w ? xa + 1 : xa;
                unsigned r = 0, g = 0, b = 0;
                for (int j = 0; j < 2; ++j)
                {
                    const u8* row = rowA[j];
                    const int xs[2] = {xa, xb};
                    for (int k = 0; k < 2; ++k)
                    {
                        const unsigned v = (static_cast<unsigned>(row[xs[k] * 2]) << 8) | row[xs[k] * 2 + 1];
                        r += (v >> 10) & 31;
                        g += (v >> 5) & 31;
                        b += v & 31;
                    }
                }
                out[static_cast<size_t>(y) * hw + x] = static_cast<u16>(((r >> 2) << 11) | ((g >> 2) << 6) | ((b >> 2) << 1) | 1);
            }
        }
        data_cache_hit_writeback_invalidate(out, bytes);
        STexture* t = NewTexture(w, h, nullptr);
        gImages[i] = {TRUE, static_cast<DWORD>(w), static_cast<DWORD>(h), t, reinterpret_cast<u8*>(out)};
        return static_cast<s32>(i);
    }
    return -1;
}
#endif
// SImage is a TGA header followed by the image id and 16-bit pixels.
s32 CC gbh_LoadImage(SImage* img)
{
    if (!img || img->field_1 || img->field_2 != 2 || img->field_10 != 16)
    {
        return -2;
    }
    for (u32 i = 0; i < gImageCount; ++i)
    {
        if (!gImages[i].loaded)
        {
            STexture* t = NewTexture(img->field_C_width, img->field_E_height, nullptr);
#ifndef N64
            t->field_1C_ptr = reinterpret_cast<void*>(static_cast<intptr_t>(gNextTextureId++)); // N64: field_1C_ptr is the N64Tex descriptor (freed in gbh_FreeTexture)
#endif
            const u8* src = reinterpret_cast<const u8*>(&img->field_12) + img->field_0;
            const size_t bytes = static_cast<size_t>(img->field_C_width) * img->field_E_height * 2;
#ifdef N64
            u8* copy = ImageHalf16(src, img->field_C_width, img->field_E_height); // copy at half resolution (150 KB at most), not the original 600 KB
#else
            u8* copy = static_cast<u8*>(malloc(bytes));
#endif
            if (copy)
            {
                memcpy(copy, src, bytes);
            }
            gImages[i] = {TRUE, img->field_C_width, img->field_E_height, t, copy};
            return static_cast<s32>(i);
        }
    }
    return -1;
}
s32 CC gbh_BlitImage(s32 index, s32 left, s32 top, s32 right, s32 bottom, s32 x, s32 y)
{
    if (index < 0 || static_cast<u32>(index) >= gImageCount || !gImages[index].loaded)
    {
        return -1;
    }
#ifdef N64
    if (!gImages[index].pixels)
    {
        return -1;
    }
    gta2_frame_blit(index, left, top, right, bottom, x, y);
    return 0;
#endif
    Vert v[8] = {};
    const float w = static_cast<float>(right - left), h = static_cast<float>(bottom - top);
    const float xs[4] = {0, w, w, 0}, ys[4] = {0, 0, h, h};
    for (int i = 0; i < 4; ++i)
    {
        v[i].x = x + xs[i];
        v[i].y = y + ys[i];
        v[i].z = v[i].w = 1.0f;
        v[i].u = left + xs[i];
        v[i].v = top + ys[i];
        v[i].diff = 0xFFFFFFFF;
    }
    Draw(kUseVertexDiffuse, gImages[index].tex, v, 4, 0xFF);
    return 0;
}

void CC gbh_DrawQuad(s32 flags, STexture* t, Vert* v, s32 colour)
{
    if (sCapOn)
    {
        sCapBad = 1;
        return;
    }
#ifdef N64
    if (gta2_n64_world && t && !gTileDraw && !gHudScaleOn && !(flags & kFitToTexture) && v[0].z > 0.0f && v[0].z == v[1].z && v[0].z == v[2].z && v[0].z == v[3].z &&
        (gLTable || !(gN64Lights && (flags & kLighting) && gAmbient != 255.0f)) && gta2_frame_world_flags() == 0)
    {
        if (gN64Lights && (flags & kLighting) && gAmbient != 255.0f && v[0].z > 0.00011f)
        {
            const float m = static_cast<u8>(colour) * (1.0f / 255.0f);
            const u32 grey = 0xFF000000u | (static_cast<u32>(colour) & 0xFF) * 0x010101u;
            const float dx = v[4].x - v[6].x, dy = v[4].y - v[6].y;
            if (dx * dx + dy * dy < 0.7f)
            {
                // small: the same light all over
                Vert c = v[4];
                c.x = (v[4].x + v[6].x) * 0.5f, c.y = (v[4].y + v[6].y) * 0.5f;
                const LightSum s = TableSum(c);
                for (int i = 0; i < 4; ++i)
                {
                    v[i].diff = LitApply(s, m, (flags & kUseVertexDiffuse) ? v[i].diff : grey);
                }
            }
            else
            {
                for (int i = 0; i < 4; ++i)
                {
                    v[i].diff = LitApply(TableSum(v[i + 4]), m, (flags & kUseVertexDiffuse) ? v[i].diff : grey);
                }
            }
            flags |= kUseVertexDiffuse;
        }
        gta2_n64_world_sprite(reinterpret_cast<N64Tex*>(t->field_1C_ptr), (flags & kAdditive) ? kBlendAdditive : (flags & kAlphaBlend) ? kBlendAlpha : kBlendOpaque, v,
                              (flags & kUseVertexDiffuse) != 0, (static_cast<u32>(colour) & 0xFF) * 0x010101u);
        return;
    }
#endif
    Draw(static_cast<u32>(flags), t, v, 4, static_cast<u32>(colour));
}
void CC gbh_DrawTriangle(s32 flags, STexture* t, Vert* v, u8 colour)
{
    if (sCapOn)
    {
        const float uv[6] = {v[0].u, v[0].v, v[1].u, v[1].v, v[2].u, v[2].v};
        Capture(static_cast<u32>(flags), t, v, 3, colour, uv);
        return;
    }
    Draw(static_cast<u32>(flags), t, v, 3, colour);
}
s32 CC gbh_DrawTilePart(u32 flags, STexture* t, Vert* v, s32 colour)
{
    gta2_frame_set_tile(1);
    gTileDraw = 1;
    DrawTile(flags, t, v, static_cast<u32>(colour));
    gTileDraw = 0;
    gta2_frame_set_tile(0);
    return 0;
}
s32 CC gbh_DrawTile(u32 flags, STexture* t, Vert* v, u8 colour)
{
    gta2_frame_set_tile(1);
    gTileDraw = 1;
    DrawTile(flags, t, v, colour);
    gTileDraw = 0;
    gta2_frame_set_tile(0);
    return 0;
}

// Present in the interface but not used by the game in practice.
s32 CC gbh_BlitBuffer(s32, s32, s32, s32, s32, s32)
{
    return 0;
}
void CC gbh_DrawQuadClipped(s32, s32, s32, s32, s32)
{
}
s32 CC gbh_DrawFlatRect(Vert*, s32)
{
    return 0;
}
void CC gbh_Plot(f32, f32, s32, s32)
{
}
s32 CC gbh_PrintBitmap(s32, s32)
{
    return 0;
}
u32 CC gbh_Convert16BitGraphic(s32, u32, WORD*, s32)
{
    return 0;
}
u32 CC gbh_ConvertColour(u8 r, u8 g, u8 b)
{
    return (static_cast<u32>(r) << 16) | (static_cast<u32>(g) << 8) | b;
}

} // extern "C"

