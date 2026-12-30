/* N64 renderer (stage 3): draws directly on the RDP, via rdpq, the command list the gta2_re engine generates.
 *
 * The engine already projects everything into screen space (x,y in 640x480), so there is no 3D here: only 2D triangles
 * with Gouraud colour + texture. GTA 2 textures are 8-bit paletted (256 px pages); here each texture
 * is converted ON DEMAND to RGBA16, reduced with AREA AVERAGING (not point sampling) to at most 2048
 * texels (= the whole 4 KB of TMEM), and kept in a simple cache. Colour 0 is transparent; transparent
 * edges inherit the neighbours' colour so the bilinear filter does not darken outlines.
 *
 * Render "lab" (controller buttons, edge-triggered):
 *   L        toggles the bilinear filter
 *   R        perspective: 0 off, 1 on for everything (engine w), 2 on only for triangles with very different w
            between vertices (ratio >= PERSP_MIN_RATIO: posts, walls), the ground stays without perspective.
 *   C-up     debug: 0 normal, 1 hides translucents, 2 translucents only, 3 flat colour per texture,
            4 colour by the triangle's w ratio (green <1.1, yellow <1.25, orange <1.5, red >=1.5)
 *
 * Indicators: RAM bar at the top, blinking square (live loop), joypad buttons (bottom left),
 * option state (bottom right: filter, perspective, debug).
 */
#include <libdragon.h>
#include <malloc.h>
#include <unistd.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "render/n64tex.h"
#include <rdpq_tex.h>
#include <rdpq_text.h>
#include <rdpq_font.h>

typedef struct { float x, y, w, u, v; uint32_t rgba; } FVert;                              /* = FrameVertex (render/frame.h) */
typedef struct { uint32_t kind, texture, blend, first, count, colour; int32_t rect[4]; } FCmd; /* = FrameCommand */

#define CACHE_N     N64_CACHE_N   /* capture at draw time: copies from the same frame must coexist */
/* Slots of 1, 2 and 4 KB (the last one = the whole TMEM in RGBA16), 704 KB in all. From a car nearly everything fits in 1 KB; the large ones are for the
 * camera of someone on foot. With 192 of 4 KB there was no room for the map and an explosion together, and the CPU had to wait for the RSP */
#define SLOTS_1K    192
#define SLOTS_2K    64
#define SLOT_MEM    (((size_t)SLOTS_1K + SLOTS_2K * 2u + (CACHE_N - SLOTS_1K - SLOTS_2K) * 4u) * 1024u)
static uint16_t *g_cbuf;
static inline uint16_t *slot_mem(int s)
{
    if (s < SLOTS_1K) return g_cbuf + (size_t)s * 512u;
    s -= SLOTS_1K;
    if (s < SLOTS_2K) return g_cbuf + (SLOTS_1K + (size_t)s * 2u) * 512u;
    return g_cbuf + (SLOTS_1K + SLOTS_2K * 2u + (size_t)(s - SLOTS_2K) * 4u) * 512u;
}
#define MAX_TEXELS  2048

typedef struct { const N64Tex *owner; uint16_t gen, tw, th, pw; uint32_t used; float req; uint8_t empty, add, text; } CEnt; /* empty = no visible texel */ /* used = g_frames+1 of the last use (0 = never); req = scale requested at conversion */
#define SCALE_MIN   0.25f  /* smallest reduction accepted by screen scale */
#define SCALE_UP    1.25f  /* reconverts (larger) if the texture starts appearing 25% larger on screen */
#define CACHE_GUARD 3  /* frames a slot stays protected after use: the RDP reads the texture later, asynchronously */
static CEnt g_c[CACHE_N];
static int g_active;
static uint32_t g_frames;

/* Per-slot upload blocks (see N64_UPLOAD_BLOCKS further down). DEFERRED release: a block may already be in the RSP/RDP queue, so
 * it is only released 4 frames after being dropped (or after rspq_wait if the list fills up). Called when reconverting the slot and when the owner
 * texture is forgotten (level change), so as not to leave hundreds of small blocks scattered around the heap (fragmentation). */
#define UBLK_PEND_N 64
static rspq_block_t *g_ublk_pend[UBLK_PEND_N];
static uint32_t g_ublk_pend_f[UBLK_PEND_N];
static int g_ublk_npend;
static rspq_block_t *g_ublk[CACHE_N];
static uint8_t g_ublk_n[CACHE_N];
static int g_ublk_live;
/* Recorded text no longer valid: like the upload blocks, the RSP may not have run it yet, and its memory would be recorded over by the next block */
#define BLK_OLD_N 16
static rspq_block_t *g_blk_old[BLK_OLD_N];
static uint32_t g_blk_old_f[BLK_OLD_N];
static int g_blk_nold;
static void blk_retire(rspq_block_t *b)
{
    if (g_blk_nold >= BLK_OLD_N) {
        rspq_wait();
        for (int i = 0; i < g_blk_nold; ++i) rspq_block_free(g_blk_old[i]);
        g_blk_nold = 0;
    }
    g_blk_old[g_blk_nold] = b;
    g_blk_old_f[g_blk_nold] = g_frames;
    ++g_blk_nold;
}
/* Blocks given up are reused for the next uploads, which are all about the same size, instead of going back to the heap. A slot is reconverted many
 * times a second in an explosion: creating and freeing a block each time was nearly all the allocation during play (10000 in one session), and
 * it left the heap with 440 KB free in pieces of 23 KB. They are only freed when none is alive, that is, on a level change. */
#define UBLK_SPARE_N 32
static rspq_block_t *g_ublk_spare[UBLK_SPARE_N];
static int g_ublk_nspare;
static void ublk_retire(rspq_block_t *b)
{
    if (g_ublk_nspare < UBLK_SPARE_N) g_ublk_spare[g_ublk_nspare++] = b;
    else rspq_block_free(b);
}
static void ublk_release(int slot)
{
    rspq_block_t *b = g_ublk[slot];
    g_ublk_n[slot] = 0;
    if (!b) return;
    g_ublk[slot] = NULL;
    --g_ublk_live;
    if (g_ublk_npend >= UBLK_PEND_N) {
        rspq_wait();
        for (int i = 0; i < g_ublk_npend; ++i) ublk_retire(g_ublk_pend[i]);
        g_ublk_npend = 0;
    }
    g_ublk_pend[g_ublk_npend] = b;
    g_ublk_pend_f[g_ublk_npend] = g_frames;
    ++g_ublk_npend;
}
/* 1 if there is enough free memory to record a block (rdpq aborts the game with 'Out of memory' if it runs out mid-recording) */
/* RESERVE for the engine: upload/text blocks are only a speed cache and must not eat the headroom the game needs to allocate
 * at run time (on-demand textures, scripts, sounds): without this the heap slowly filled up and the engine aborted with 'Out of memory'. */
#ifndef N64_HEAP_RESERVE_KB
#define N64_HEAP_RESERVE_KB 128 /* 320 when this RAM also had to hold the 192 KB of cached sounds, now reserved at startup (audio_n64.c) */
#endif
#define UBLK_MAX_LIVE 160 /* upload blocks alive at the same time (~2.4 KB each) */
extern char *__heap_top;
static int heap_has_room(void)
{
    /* All the free RAM, not only what is past the end of the heap: that part drops below the reserve early in a game, however much is free
     * inside the heap, and the blocks were then never recorded again. mallinfo walks the heap: once per frame at most. */
    static uint32_t s_free_frame;
    static long s_free;
    if (s_free_frame != g_frames + 1) {
        s_free_frame = g_frames + 1;
        s_free = (long)(__heap_top - (char *)sbrk(0)) + (long)mallinfo().fordblks;
    }
    if (s_free < (long)N64_HEAP_RESERVE_KB * 1024) return 0;
    void *volatile p = malloc(24 * 1024); /* volatile: otherwise the compiler removes this test, see ensureRoom in frame_n64.cpp */
    if (!p) return 0;
    free(p);
    return 1;
}
static void ublk_reap(void)
{
    for (int i = 0; i < g_blk_nold; ) {
        if ((uint32_t)(g_frames - g_blk_old_f[i]) >= 4u) {
            rspq_block_free(g_blk_old[i]);
            --g_blk_nold;
            g_blk_old[i] = g_blk_old[g_blk_nold];
            g_blk_old_f[i] = g_blk_old_f[g_blk_nold];
        } else ++i;
    }
    for (int i = 0; i < g_ublk_npend; ) {
        if ((uint32_t)(g_frames - g_ublk_pend_f[i]) >= 4u) {
            ublk_retire(g_ublk_pend[i]);
            --g_ublk_npend;
            g_ublk_pend[i] = g_ublk_pend[g_ublk_npend];
            g_ublk_pend_f[i] = g_ublk_pend_f[g_ublk_npend];
        } else ++i;
    }
    if (g_ublk_live == 0 && g_ublk_npend == 0) {
        while (g_ublk_nspare > 0) rspq_block_free(g_ublk_spare[--g_ublk_nspare]);
    }
}

/* lab options */
#ifndef N64_DEBUG_OVERLAY
#define N64_DEBUG_OVERLAY 0 /* 1 = FPS and free RAM on screen */
#endif
#if N64_DEBUG_OVERLAY
/* Where the time of a frame goes, for the overlay. Logic and the game's drawing call are timed in winmain.cpp; the rest of them here:
 * draw = the game's drawing call, present = this file's part of it, wait = blocked on the display or the RDP, audio = feeding the mixer. */
enum { PROF_LOGIC, PROF_DRAW, PROF_PRESENT, PROF_WAIT, PROF_AUDIO, PROF_OVERLAY, PROF_TEX,
       PROF_PLAYERS, PROF_PEDS, PROF_CARS, PROF_OBJECTS, PROF_SCRIPTS, PROF_SOUND,
       PROF_CAR_POOL, PROF_TRAFFIC, PROF_SPRITES, PROF_HUD, PROF_CAPTURE, PROF_LIGHTS, PROF_N }; /* the engine and gbh_n64.cpp use these numbers */
enum { CNT_TRI, CNT_RECT, CNT_UPLOAD, CNT_CONV, CNT_MODE, CNT_PERSP, CNT_N };
static uint32_t g_cnt[CNT_N], g_cnt_sum[CNT_N], g_cnt_avg[CNT_N];
#define PROF_COUNT(which) (++g_cnt[which])
enum { PROF_FRAMES = 30 };
static uint32_t g_prof[PROF_N], g_prof_sum[PROF_N], g_prof_top[PROF_N], g_prof_avg[PROF_N], g_prof_max[PROF_N];
static int g_prof_frames;
uint32_t gta2_prof_now(void) { return TICKS_READ(); }
void gta2_prof_add(int which, uint32_t t0) { g_prof[which] += TICKS_READ() - t0; }
/* Where the CPU is, about once per ms: the address the timer interrupt stopped at, by 256-byte pieces of code. Shows the busiest pieces of the last
 * 4000 samples and, under "mem", the code that spends the most time inside memset and memcpy. They are matched to function names with the debug ROM's .elf. */
#define PC_BUCKET_SHIFT 8
#define PC_BUCKETS (0x300000 >> PC_BUCKET_SHIFT)
#define PC_WINDOW 4000
#define PC_TOP 8
#define PC_MEM_TOP 3
static uint16_t g_pc_hist[PC_BUCKETS], g_pc_mem_hist[PC_BUCKETS];
/* On a console a fatal error of the engine would just freeze the image */
void gta2_n64_fatal_screen(const char *caption, const char *text)
{
    long big_kb = 5120;
    for (; big_kb > 0; big_kb -= 8) { void *volatile p = malloc((size_t)big_kb * 1024); if (p) { free(p); break; } }
    const long free_kb = ((long)(__heap_top - (char *)sbrk(0)) + (long)mallinfo().fordblks) / 1024;
    assertf(0, "%s\n%s\nfree %ldK biggest %ldK", caption, text, free_kb, big_kb);
}
static uint32_t g_pc_total;
static timer_link_t *g_pc_timer;
#define PC_HANG_SAMPLES 30000u
static volatile uint32_t g_pc_no_frame;
static char g_pc_text[(PC_TOP + PC_MEM_TOP + 1) * 12 + 1];
static void pc_sample(int ovfl)
{
    (void)ovfl;
    extern void *interrupt_exception_frame;
    const uint32_t pc = ((const reg_block_t *)((const char *)interrupt_exception_frame + 32))->epc - 0x80000000u;
    if (pc < 0x300000u) ++g_pc_hist[pc >> PC_BUCKET_SHIFT];
    /* no frame for this long: shows where the CPU is on the crash screen, for the debug ROM's .elf */
    if (++g_pc_no_frame > PC_HANG_SAMPLES) {
        g_pc_no_frame = 0;
        assertf(0, "Hang: no frame for 30 s\npc %08lX ra %08lX", (unsigned long)(pc + 0x80000000u), (unsigned long)(uint32_t)((const reg_block_t *)((const char *)interrupt_exception_frame + 32))->gpr[31]);
    }
    /* both are leaf functions: ra is who called them. Sizes from the .elf */
    const uint32_t ms = (uint32_t)(uintptr_t)memset - 0x80000000u, mc = (uint32_t)(uintptr_t)memcpy - 0x80000000u;
    if (pc - ms < 284u || pc - mc < 880u) {
        const uint32_t ra = (uint32_t)((const reg_block_t *)((const char *)interrupt_exception_frame + 32))->gpr[31] - 0x80000000u;
        if (ra < 0x300000u) ++g_pc_mem_hist[ra >> PC_BUCKET_SHIFT];
    }
    ++g_pc_total;
}
static int pc_print(int w, const uint16_t *hist, int count)
{
    int top[PC_TOP];
    for (int i = 0; i < count; ++i) top[i] = -1;
    for (int b = 0; b < PC_BUCKETS; ++b) {
        if (!hist[b]) continue;
        int slot = count;
        while (slot > 0 && (top[slot - 1] < 0 || hist[top[slot - 1]] < hist[b])) --slot;
        if (slot >= count) continue;
        for (int i = count - 1; i > slot; --i) top[i] = top[i - 1];
        top[slot] = b;
    }
    for (int i = 0; i < count && top[i] >= 0; ++i)
        w += snprintf(g_pc_text + w, sizeof g_pc_text - (size_t)w, "%06X %2lu\n", (unsigned)(top[i] << PC_BUCKET_SHIFT), (unsigned long)(hist[top[i]] * 100u / g_pc_total));
    return w;
}
static void pc_report(void)
{
    if (!g_pc_timer) g_pc_timer = new_timer(TICKS_FROM_US(997), TF_CONTINUOUS, pc_sample);
    if (g_pc_total < PC_WINDOW) return;
    int w = pc_print(0, g_pc_hist, PC_TOP); /* interrupts stay on, or this would delay the flip of the framebuffers: a late sample does no harm */
    w += snprintf(g_pc_text + w, sizeof g_pc_text - (size_t)w, "mem\n");
    pc_print(w, g_pc_mem_hist, PC_MEM_TOP);
    memset(g_pc_hist, 0, sizeof g_pc_hist);
    memset(g_pc_mem_hist, 0, sizeof g_pc_mem_hist);
    g_pc_total = 0;
}
static void prof_frame_end(void)
{
    /* the present of this frame is inside the drawing call still running: it counts in the next one, at most one frame off */
    for (int i = 0; i < PROF_N; ++i) {
        g_prof_sum[i] += g_prof[i];
        if (g_prof[i] > g_prof_top[i]) g_prof_top[i] = g_prof[i];
        g_prof[i] = 0;
    }
    for (int i = 0; i < CNT_N; ++i) { g_cnt_sum[i] += g_cnt[i]; g_cnt[i] = 0; }
    if (++g_prof_frames >= PROF_FRAMES) {
        for (int i = 0; i < CNT_N; ++i) { g_cnt_avg[i] = g_cnt_sum[i] / PROF_FRAMES; g_cnt_sum[i] = 0; }
        for (int i = 0; i < PROF_N; ++i) {
            g_prof_avg[i] = g_prof_sum[i] / PROF_FRAMES;
            g_prof_max[i] = g_prof_top[i];
            g_prof_sum[i] = g_prof_top[i] = 0;
        }
        g_prof_frames = 0;
    }
}
/* a part of the frame in milliseconds, from the time of the two that contain it */
static unsigned prof_ms(uint32_t ticks, uint32_t minus) { return (ticks > minus ? ticks - minus : 0) / (TICKS_PER_SECOND / 1000); }
#define PROF_TIME(which, code) do { const uint32_t prof_t0 = TICKS_READ(); code; gta2_prof_add(which, prof_t0); } while (0)
#else
#define PROF_TIME(which, code) code
#define PROF_COUNT(which)
#endif
#ifndef N64_HUD_SHARP
#define N64_HUD_SHARP 1
#endif
static int g_tex_hud; /* 1 while the game draws the HUD (frame_n64.cpp) */
static int g_tex_text; /* 1 while that HUD draws text */
static int g_conv_text; /* the texture being converted is a letter at half size */
void gta2_n64_tex_set_text(int on) { g_tex_text = N64_HUD_SHARP && on; }
void gta2_n64_tex_set_hud(int on) { g_tex_hud = N64_HUD_SHARP && on; }

/* audio (audio_n64.c) */
extern void gta2_n64_audio_init(void);
extern void gta2_n64_audio_poll(void);

int gta2_n64_gfx_active(void) { return g_active; }

void gta2_n64_tex_forget(const N64Tex *t)
{
    if (t && t->slot >= 0 && t->slot < CACHE_N && g_c[t->slot].owner == t) { g_c[t->slot].owner = 0; ublk_release(t->slot); }
}

/* returns the cache entry for the texture (converting if needed); -1 if there is no data */
/* scale = screen pixels per texel (<= 1): the texture is reduced with area averaging to the size it appears at */
/* ROM reads (pixels and palettes mapped on the cartridge): the CPU only reads ROM correctly in aligned 32-bit
 * words, and never during a PI DMA. A lone byte comes back from the wrong word position (broken sprites).
 * libdragon's io_read() waits for the PI to be free and reads 32 bits; from there the bytes are extracted at the right position. */
static inline int in_rom(const void *p) { const uintptr_t a = (uintptr_t)p; return a >= 0xB0000000u && a < 0xC0000000u; }
static uint8_t g_srcbuf[256 * 256 + 32] __attribute__((aligned(16))); /* RAM copy of the source rows (stride 256, like the .sty pages) */
/* copies len bytes from src (ROM or RAM) to dst; on ROM reads only aligned 32-bit words, via io_read */
void gta2_n64_rom_copy(void *dst, const void *src, unsigned len)
{
    if (!in_rom(src)) { memcpy(dst, src, len); return; }
    uint8_t *o = (uint8_t *)dst;
    const uint32_t pi = (uint32_t)((uintptr_t)src & 0x1FFFFFFFu);
    uint32_t p = pi & ~3u;
    unsigned k = 0;
    int j = (int)(pi & 3u);
    while (k < len) {
        const uint32_t v = io_read(p);
        for (; j < 4 && k < len; ++j) o[k++] = (uint8_t)(v >> (24 - 8 * j));
        j = 0;
        p += 4;
    }
}

/* reads big-endian 32 bits from ANY ROM address (physical). io_read requires 4-byte alignment, and DragonFS files
 * are only 2-byte aligned: the .sty's ROM position changes when other files come and go (e.g.: frontend removed). */
static inline uint32_t rom_rd32_any(uint32_t p)
{
    const uint32_t k = p & 3u;
    if (k == 0) return io_read(p);
    const uint32_t a = p - k;
    const uint32_t lo = io_read(a), hi = io_read(a + 4);
    return (lo << (8 * k)) | (hi >> (32 - 8 * k));
}

static const uint8_t *src_pixels(const N64Tex *t, int w, int h)
{
    if (!in_rom(t->pix)) return t->pix;
    if (w > 256) w = 256;
    if (h > 256) h = 256;
    /* PI DMA instead of io_read word by word, always from an address that is a multiple of 8 to another. Rows with stride 256 in ROM and in the copy. */
    const uint32_t pi = (uint32_t)((uintptr_t)t->pix & 0x1FFFFFFFu);
    uint8_t *base = g_srcbuf + (pi & 7u);
    const uint32_t lead = pi & 7u, from = pi - lead;
    const unsigned rowlen = (lead + (unsigned)w + 7u) & ~7u;
    const int whole = w >= 192; /* nearly whole rows: a single DMA */
    const int parts = whole ? 1 : h;
    const unsigned part = whole ? (unsigned)(h - 1) * 256u + rowlen : rowlen;
    for (int y = 0; y < parts; ++y) data_cache_hit_invalidate(g_srcbuf + y * 256, (part + 15u) & ~15u); /* the CPU must not have stale lines of this range in cache */
    if (whole) dma_read(g_srcbuf, from, part);
    else {
        /* many short rows: straight to the hardware, since each trip through the DMA queue takes longer than the row itself */
        dma_wait();
        for (int y = 0; y < h; ) {
            disable_interrupts();
            for (int k = 0; k < 8 && y < h; ++k, ++y) {
                while (*(volatile uint32_t *)0xA4600010 & 3) {}
                dma_read_raw_async(g_srcbuf + y * 256, from + (uint32_t)y * 256u, part);
            }
            while (*(volatile uint32_t *)0xA4600010 & 3) {}
            enable_interrupts();
        }
    }
    return base;
}

/* division-free average: 8.24 fixed-point inverse. Tested for all possible sums (0..255*n):
 * result identical to s/n for n <= 266; above that uses normal division. */
#define INV_N 267
static uint32_t g_inv[INV_N];
static inline unsigned avg_div(unsigned s, unsigned n)
{
    if (n < INV_N) {
        if (!g_inv[1]) for (unsigned i = 1; i < INV_N; ++i) g_inv[i] = ((1u << 24) + i - 1) / i;
        return (unsigned)(((uint64_t)s * g_inv[n]) >> 24);
    }
    return s / n;
}
/* last palette read from ROM (it never changes in ROM): avoids 256 PI reads when the next texture uses the same one */
#define PAL_CACHE 24 /* palettes already read from ROM (1 KB each) */
static uint32_t g_palc_rgb[PAL_CACHE][256] __attribute__((aligned(16)));
/* the same colours ready to be added up when a texture is reduced: count << 48 | r << 32 | g << 16 | b, 0 for the transparent ones */
#define PSUM_CACHE 12
static uint64_t g_psum[PSUM_CACHE][256];
static struct { const uint32_t *src; uint8_t key1; } g_psum_of[PSUM_CACHE];
static int g_psum_next;
static const uint64_t *pal_sums(const uint32_t *src, const uint32_t *rgb, int key1)
{
    int k = -1;
    if (in_rom(src)) for (int i = 0; i < PSUM_CACHE; ++i) if (g_psum_of[i].src == src && g_psum_of[i].key1 == (uint8_t)key1) return g_psum[i];
    k = g_psum_next;
    g_psum_next = k + 1 < PSUM_CACHE ? k + 1 : 0;
    g_psum_of[k].src = src; g_psum_of[k].key1 = (uint8_t)key1;
    uint64_t *p = g_psum[k];
    p[0] = 0;
    for (int i = 1; i < 256; ++i) { const uint32_t c = rgb[i]; p[i] = 1ull << 48 | (uint64_t)((c >> 16) & 255u) << 32 | (c & 0xFF00u) << 8 | (c & 255u); }
    if (key1) p[1] = 0;
    return p;
}
static struct { const uint32_t *src; } g_palc[PAL_CACHE];
static int g_palc_next;

/* additive: texture drawn with additive blending on PC. On N64 it becomes plain transparency (the RDP overflows the sum),
 * so the near-black pixels -- which did not show up in the sum -- become transparent at conversion. */
#define ADD_CUT 48u /* r+g+b below this = "black" of an additive texture */
/* BLOCK UPLOAD: each slot's upload (rdpq_tex_upload, ~40 us of CPU each, ~130 per frame) is recorded once in an RSP block
 * and then only executed (1 command). Records the 2nd time the slot is used with the same content; the block is released when the slot is
 * reconverted (the slot is only reused after CACHE_GUARD frames without use, so the RDP no longer executes it). 0 = off (back to the old way). */
#ifndef N64_UPLOAD_BLOCKS
#define N64_UPLOAD_BLOCKS 1
#endif
static int s_rec;                                /* 1 while recording a larger block (static text): recording does not nest */
static uint32_t g_slot_ver[CACHE_N];            /* bumped on each conversion: identifies the slot's current content (to skip the upload) */
extern const uint32_t *gta2_n64_palette_ptr(int id);
/* texture with no data (no descriptor / pixels / palette, or size 0): draws untextured */
static int texfail(const N64Tex *t, int why)
{
    (void)t; (void)why;
    return -1;
}
uint32_t gta2_n64_pal_epoch = 1; /* bumped whenever a palette is registered or freed (gbh_n64.cpp) */
static uint8_t s_keep[CACHE_N];  /* letters and the HUD: what was recorded with them is drawn again in the next frame, without asking for them first */
static uint32_t g_used[CACHE_N]; /* copy of CEnt.used, on its own: the search for a free slot reads nothing else */
#define TOUCH(s) (g_used[s] = g_c[s].used = g_frames + 1)
/* What each slot holds, whoever asked for it. The engine fills some descriptors again for every sprite they show (explosions, wrecks), and the same
 * picture came to be converted several times per frame. Only for pictures and palettes in ROM, which never change. */
typedef struct { const uint8_t *pix; const uint32_t *pal; uint16_t w, h; uint8_t key1, add, text; } TexKey;
static TexKey g_key[CACHE_N];
static uint16_t g_key_at[512];
static inline unsigned key_hash(const N64Tex *t, int mode) /* mode: the same letter can be in use both reduced for reading and not */
{
    const uint32_t k = (uint32_t)(uintptr_t)t->pix * 2654435761u ^ (uint32_t)(uintptr_t)t->pal * 40503u ^ (uint32_t)mode * 0x5A5A1357u;
    return (k >> 17) & 511u;
}
static int tex_convert(N64Tex *t, float scale, int additive);
static inline int tex_slot(N64Tex *t, float scale, int additive)
{
    /* nearly always: converted before, and nothing about it has changed */
    const int s = t ? t->slot : -1;
    if (s >= 0 && t->pal_epoch == gta2_n64_pal_epoch) {
        const CEnt *e = &g_c[s];
        if (e->owner == t && e->gen == t->gen && e->add == (uint8_t)additive && e->text == (uint8_t)g_conv_text && scale <= e->req * SCALE_UP) {
            TOUCH(s);
            return s;
        }
    }
    return tex_convert(t, scale, additive);
}
static int tex_convert(N64Tex *t, float scale, int additive)
{
    if (!t) return texfail(t, 0);
    t->pal_epoch = gta2_n64_pal_epoch;
    if (t->palid >= 0) { /* the palette may have been registered (or changed) after the texture */
        const uint32_t *cur = gta2_n64_palette_ptr(t->palid);
        if (cur && cur != t->pal) {
            t->pal = cur;
            if (t->slot >= 0 && t->slot < CACHE_N && g_c[t->slot].owner == t) g_c[t->slot].owner = 0;
        }
    }
    if (!t->pix) return texfail(t, 1);
    if (!t->pal) return texfail(t, 2);
    if (t->w == 0 || t->h == 0) return texfail(t, 3);
    if (t->slot >= 0 && g_c[t->slot].owner == t && g_c[t->slot].gen == t->gen && (g_c[t->slot].add != (uint8_t)additive || g_c[t->slot].text != (uint8_t)g_conv_text))
        g_c[t->slot].owner = 0; /* same texture requested in the other mode (additive x normal, letter x sprite): reconverts */
    if (t->slot >= 0 && g_c[t->slot].owner == t && g_c[t->slot].gen == t->gen) {
        if (scale <= g_c[t->slot].req * SCALE_UP) { TOUCH(t->slot); return t->slot; }
        g_c[t->slot].owner = 0; /* appears larger than at conversion: reconverts at higher resolution (only grows) */
    }
    if (!g_cbuf) {
        g_cbuf = (uint16_t *)memalign(64, SLOT_MEM);
        if (!g_cbuf) return -1;
        { memset(g_c, 0, sizeof(g_c)); memset(g_used, 0, sizeof(g_used)); }
    }
    const int in_cart = in_rom(t->pix) && in_rom(t->pal);
    if (in_cart) {
        const int s = g_key_at[key_hash(t, additive << 1 | g_conv_text)];
        const TexKey *k = &g_key[s];
        if (k->pix == t->pix && k->pal == t->pal && k->w == t->w && k->h == t->h && k->key1 == t->key1 && k->add == (uint8_t)additive && k->text == (uint8_t)g_conv_text
            && scale <= g_c[s].req * SCALE_UP) {
            g_c[s].owner = t; g_c[s].gen = t->gen;
            t->slot = (int16_t)s;
            TOUCH(s);
            return s;
        }
    }
    const int w = t->w, h = t->h;
    int tw = w, th = h;
    if (scale < 0.95f) { /* reduces to the on-screen size (sprites: ~half; blocks: ~44 of 64) */
        tw = (int)((float)w * scale + 0.5f);
        th = (int)((float)h * scale + 0.5f);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
    }
    if (g_conv_text) { /* two texels per pixel, starting at the corner of the letter: the same letter always looks the same */
        tw = (w + 1) / 2;
        th = (h + 1) / 2;
    }
    if (tw * th > MAX_TEXELS) { /* TMEM limit (4 KB in RGBA16) */
        const float f = sqrtf((float)MAX_TEXELS / (float)(tw * th));
        tw = (int)((float)tw * f) & ~3;
        if (tw < 4) tw = 4;
        th = (int)((float)th * f + 0.5f);
        if (th < 1) th = 1;
    }
    if (tw > w) tw = w;
    if (th > h) th = h;
    if (tw > 256) tw = 256; /* limit of the xs[] array (.sty pages are 256 px) */
    int pw = (tw + 3) & ~3;
    while (pw * th > MAX_TEXELS && th > 1) --th;

    /* picks a slot the RDP will no longer read: never used or, among those unused in the last CACHE_GUARD frames, the one unused for longest.
     * A conversion costs far more than this search, and the frames of an animation come back after a few frames. */
    int slot = -1;
    static const int kFrom[3] = {0, SLOTS_1K, SLOTS_1K + SLOTS_2K};
    int kind;
    for (;;) {
        kind = pw * th <= 512 ? 0 : pw * th <= 1024 ? 1 : 2; /* a larger one will do: from a car the large ones are idle, and an explosion comes back to the same pictures again and again */
        uint32_t oldest = 0;
        for (int s = kFrom[kind]; s < CACHE_N; ++s) {
            if (g_used[s] == 0) { slot = s; break; }
            const uint32_t age = (g_frames + 1) - g_used[s];
            if (age >= CACHE_GUARD && age > oldest) { oldest = age; slot = s; }
        }
        if (slot >= 0 || kind == 0 || g_conv_text || g_tex_hud) break;
        /* With the camera close, everything asks for the largest slots, and there are not enough. A little less detail, in a smaller one, instead of nothing */
        const int most = kind == 2 ? 1024 : 512;
        const float f = sqrtf((float)most / (float)(pw * th));
        tw = (int)((float)tw * f); th = (int)((float)th * f);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
        pw = (tw + 3) & ~3;
        while (pw * th > most && th > 1) --th;
    }
    if (slot < 0) { /* all recently in use: uses one not captured in THIS frame, after waiting for the RDP */
        for (int s = kFrom[kind]; s < CACHE_N; ++s) {
            if (g_used[s] != g_frames + 1 && !(s_keep[s] && g_used[s] == g_frames)) { slot = s; break; }
        }
        if (slot < 0) { return -1; } /* cache full with this frame's textures only: draws untextured */

        rspq_wait();
    }
    uint16_t *dst = slot_mem(slot);
    s_keep[slot] = (uint8_t)(g_conv_text || g_tex_hud);
    PROF_COUNT(CNT_CONV);
    int conv_clear, conv_opaque;
    g_key[slot].pix = NULL;
    if (in_cart) {
        g_key[slot] = (TexKey){ t->pix, t->pal, t->w, t->h, t->key1, (uint8_t)additive, (uint8_t)g_conv_text };
        g_key_at[key_hash(t, additive << 1 | g_conv_text)] = (uint16_t)slot;
    }

    uint32_t prgb_ram[256];
    const uint32_t *prgb;
    const uint32_t *pal = t->pal;
    if (in_rom(pal)) {
        int pk = -1;
        for (int i = 0; i < PAL_CACHE; ++i) if (g_palc[i].src == pal) { pk = i; break; }
        if (pk < 0) {
            pk = g_palc_next;
            g_palc_next = (pk + 1) % PAL_CACHE;
            const uint32_t pi = (uint32_t)((uintptr_t)pal & 0x1FFFFFFFu);
            if (pi & 1) for (int i = 0; i < 256; ++i) g_palc_rgb[pk][i] = rom_rd32_any(pi + i * 4u);
            else {
                data_cache_hit_invalidate(g_palc_rgb[pk], 1024);
                dma_read(g_palc_rgb[pk], pi, 1024);
            }
            g_palc[pk].src = pal;

        }
        prgb = g_palc_rgb[pk];
    } else {
        for (int i = 0; i < 256; ++i) prgb_ram[i] = pal[i]; /* in RAM the game may change the palette: always read */
        prgb = prgb_ram;
    }
    if (w >= 32 && h >= 32 && tw * 2 <= w && th * 2 <= h && w <= 256 && h <= 256 && !g_conv_text && in_cart) {
        /* shown at less than half its size: every other row and column is enough, and half the reading. New ones come all the time in a fast car */
        const uint64_t *ps = pal_sums(pal, prgb, t->key1);
        const uint32_t pi = (uint32_t)((uintptr_t)t->pix & 0x1FFFFFFFu), lead = pi & 7u;
        const unsigned rowlen = (lead + (unsigned)w + 7u) & ~7u, pitch = (rowlen + 15u) & ~15u;
        const int hh = h / 2, hw = w / 2;
        if (!g_inv[1]) avg_div(0, 1);
        data_cache_hit_invalidate(g_srcbuf, (unsigned long)hh * pitch);
        dma_wait();
        for (int y = 0; y < hh; ) {
            disable_interrupts();
            for (int k = 0; k < 8 && y < hh; ++k, ++y) {
                while (*(volatile uint32_t *)0xA4600010 & 3) {}
                dma_read_raw_async(g_srcbuf + (unsigned)y * pitch, pi - lead + (uint32_t)y * 512u, rowlen);
            }
            while (*(volatile uint32_t *)0xA4600010 & 3) {}
            enable_interrupts();
        }
        int clear = 0, opaque = 0;
        for (int y = 0; y < th; ++y) {
            const int y0 = y * hh / th, y1 = (y + 1) * hh / th;
            uint16_t *o = dst + y * pw;
            int x0 = 0;
            for (int x = 0, acc = hw; x < tw; ++x, acc += hw) {
                const int x1 = acc / tw;
                uint64_t s = 0;
                const uint8_t *row = g_srcbuf + lead + (unsigned)y0 * pitch;
                for (int yy = y0; yy < y1; ++yy, row += pitch) for (int xx = x0; xx < x1; ++xx) s += ps[row[xx * 2]];
                const unsigned n = (unsigned)(s >> 48), area = (unsigned)((x1 - x0) * (y1 - y0));
                uint16_t v = 0;
                if (n && n * 3 >= area) {
                    const uint32_t inv = g_inv[n], hi = (uint32_t)(s >> 32) & 0xFFFFu, lo = (uint32_t)s;
                    const unsigned r = (unsigned)(((uint64_t)hi * inv) >> 24), g = (unsigned)(((uint64_t)(lo >> 16) * inv) >> 24), b = (unsigned)(((uint64_t)(lo & 0xFFFFu) * inv) >> 24);
                    if (!(additive && r + g + b < ADD_CUT)) v = (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | 1);
                }
                o[x] = v;
                if (v) opaque = 1; else clear = 1;
                x0 = x1;
            }
            for (int x = tw; x < pw; ++x) o[x] = 0;
        }
        conv_clear = clear; conv_opaque = opaque;
        goto conv_small;
    }
    const uint8_t *src = src_pixels(t, w, h);
    uint16_t xs[260];
    for (int x = 0; x <= tw; ++x) xs[x] = (uint16_t)(g_conv_text ? (x * 2 < w ? x * 2 : w) : x * w / tw);

    int any_clear = 0, any_opaque = 0;
    if (tw == w && th == h) { /* no reduction: each texel is just a lookup in a 256-entry table (result identical to the general path) */
        uint16_t p16[256];
        p16[0] = 0;
        for (int i = 1; i < 256; ++i) {
            const uint32_t c = prgb[i];
            const unsigned r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
            p16[i] = ((additive && r + g + b < ADD_CUT) || (i == 1 && t->key1)) ? 0 : (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | 1);
        }
        unsigned orv = 0, andv = 1;
        for (int y = 0; y < th; ++y) {
            const uint8_t *row = src + (size_t)y * 256;
            uint16_t *o = dst + y * pw;
            for (int x = 0; x < tw; ++x) {
                const uint16_t v = p16[row[x]];
                o[x] = v;
                orv |= v;
                andv &= v;
            }
            for (int x = tw; x < pw; ++x) o[x] = 0;
        }
        any_opaque = (orv & 1) != 0;
        any_clear = !(andv & 1);

        goto conv_done_loop;
    }
    if (!g_conv_text) { /* map tiles and sprites: at most 5 x 5 texels for each one, see SCALE_MIN */
        const uint64_t *ps = pal_sums(pal, prgb, t->key1);
        if (!g_inv[1]) avg_div(0, 1);
        for (int y = 0; y < th; ++y) {
            const int y0 = y * h / th;
            int y1 = (y + 1) * h / th;
            if (y1 <= y0) y1 = y0 + 1;
            uint16_t *o = dst + y * pw;
            const uint8_t *base = src + (size_t)y0 * 256;
            for (int x = 0; x < tw; ++x) {
                const int x0 = xs[x];
                int x1 = xs[x + 1];
                if (x1 <= x0) x1 = x0 + 1;
                uint64_t s = 0;
                const uint8_t *row = base;
                int yy = y1 - y0;
                do {
                    const uint8_t *q = row + x0, *qe = row + x1;
                    do s += ps[*q++]; while (q != qe);
                    row += 256;
                } while (--yy);
                const unsigned n = (unsigned)(s >> 48), area = (unsigned)((x1 - x0) * (y1 - y0));
                uint16_t v = 0;
                if (n && n * 3 >= area) {
                    const uint32_t inv = g_inv[n], hi = (uint32_t)(s >> 32) & 0xFFFFu, lo = (uint32_t)s;
                    const unsigned r = (unsigned)(((uint64_t)hi * inv) >> 24), g = (unsigned)(((uint64_t)(lo >> 16) * inv) >> 24), b = (unsigned)(((uint64_t)(lo & 0xFFFFu) * inv) >> 24);
                    if (!(additive && r + g + b < ADD_CUT)) v = (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | 1);
                }
                o[x] = v;
                if (v) any_opaque = 1; else any_clear = 1;
            }
            for (int x = tw; x < pw; ++x) o[x] = 0;
        }
        goto conv_done_loop;
    }
    for (int y = 0; y < th; ++y) {
        const int y0 = g_conv_text ? y * 2 : y * h / th;
        int y1 = g_conv_text ? (y * 2 + 2 < h ? y * 2 + 2 : h) : (y + 1) * h / th;
        if (y1 <= y0) y1 = y0 + 1;
        uint16_t *o = dst + y * pw;
        for (int x = 0; x < tw; ++x) {
            const int x0 = xs[x];
            int x1 = xs[x + 1];
            if (x1 <= x0) x1 = x0 + 1;
            unsigned sr = 0, sg = 0, sb = 0, n = 0;
            for (int yy = y0; yy < y1; ++yy) {
                const uint8_t *row = src + (size_t)yy * 256;
                for (int xx = x0; xx < x1; ++xx) {
                    const uint8_t idx = row[xx];
                    if (idx && !(idx == 1 && t->key1)) {
                        const uint32_t c = prgb[idx];
                        sr += (c >> 16) & 255; sg += (c >> 8) & 255; sb += c & 255; ++n;
                    }
                }
            }
            const unsigned area = (unsigned)((x1 - x0) * (y1 - y0));
            unsigned r = 0, g = 0, b = 0;
            int vis = (n && n * 3 >= area);
            if (vis) {
                r = avg_div(sr, n); g = avg_div(sg, n); b = avg_div(sb, n);
                if (additive && r + g + b < ADD_CUT) vis = 0;
                if (g_conv_text) { /* lighter colours: more contrast over the map, black stays black */
                    r = 255 - (255 - r) * (255 - r) / 255;
                    g = 255 - (255 - g) * (255 - g) / 255;
                    b = 255 - (255 - b) * (255 - b) / 255;
                }
            }
            if (vis) {
                o[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | 1);
                any_opaque = 1;
            } else {
                o[x] = 0;
                any_clear = 1;
            }
        }
        for (int x = tw; x < pw; ++x) o[x] = 0;
    }
    conv_clear = any_clear; conv_opaque = any_opaque;
    goto conv_small;
conv_done_loop:
    conv_clear = any_clear; conv_opaque = any_opaque;
conv_small:
    /* transparent texels inherit an opaque neighbour's colour (alpha stays 0): bilinear does not darken edges */
    if (conv_clear) {
        for (int y = 0; y < th; ++y) {
            uint16_t *o = dst + y * pw;
            for (int x = 0; x < tw; ++x) {
                if (o[x] & 1) continue;
                uint16_t nb = 0;
                if (x > 0 && (o[x - 1] & 1)) nb = o[x - 1];
                else if (x + 1 < tw && (o[x + 1] & 1)) nb = o[x + 1];
                else if (y > 0 && (dst[(y - 1) * pw + x] & 1)) nb = dst[(y - 1) * pw + x];
                else if (y + 1 < th && (dst[(y + 1) * pw + x] & 1)) nb = dst[(y + 1) * pw + x];
                if (nb) o[x] = (uint16_t)(nb & ~1);
            }
        }
    }
    data_cache_hit_writeback(dst, (unsigned long)pw * th * 2);
    ++g_slot_ver[slot];
    ublk_release(slot);
    g_c[slot].owner = t; g_c[slot].gen = t->gen; g_c[slot].tw = (uint16_t)tw; g_c[slot].th = (uint16_t)th; g_c[slot].pw = (uint16_t)pw;
    TOUCH(slot);
    g_c[slot].req = scale;
    g_c[slot].empty = (uint8_t)!conv_opaque;
    g_c[slot].add = (uint8_t)additive;
    g_c[slot].text = (uint8_t)g_conv_text;
    t->slot = (int16_t)slot;
    return slot;
}

static float SCR_W = 320.0f, SCR_H = 240.0f; /* set in present() from the real framebuffer (libdragon: 640x240) */

static const rdpq_trifmt_t kFmtTex = { .pos_offset = 0, .shade_offset = 2, .tex_offset = 6, .z_offset = -1 };
/* texture only, no per-vertex colour: for commands with all-white vertices (the RDP computes no colour gradient) */
static const rdpq_trifmt_t kFmtTexOnly = { .pos_offset = 0, .shade_offset = -1, .tex_offset = 6, .z_offset = -1 };

/* command scale: largest ratio (screen pixels / texels) among the triangles, limited to [SCALE_MIN, 1] */
static float cmd_scale(const FCmd *cm, const FVert *verts, const N64Tex *t, float sx, float sy)
{
    if (!t || t->w == 0 || t->h == 0) return 1.0f;
    const float texels = (float)t->w * (float)t->h;
    float best = 0.0f;
    for (uint32_t i = 0; i + 2 < cm->count; i += 3) {
        const FVert *p = &verts[cm->first + i];
        const float ax = (p[1].x - p[0].x) * sx, ay = (p[1].y - p[0].y) * sy;
        const float bx = (p[2].x - p[0].x) * sx, by = (p[2].y - p[0].y) * sy;
        const float a_scr = fabsf(ax * by - bx * ay);
        const float a_tex = fabsf((p[1].u - p[0].u) * (p[2].v - p[0].v) - (p[2].u - p[0].u) * (p[1].v - p[0].v)) * texels;
        if (a_scr < 1.0f || a_tex < 1.0f || !(a_scr < 4.0e6f)) continue;
        const float r = sqrtf(a_scr / a_tex);
        if (r > best) best = r;
    }
    if (best <= 0.0f) return 1.0f;
    if (best > 1.0f) best = 1.0f;
    if (best < SCALE_MIN) best = SCALE_MIN;
    return best;
}

/* Capture at draw time (called by gbh_n64.cpp/Draw): converts the texture NOW, before the engine
 * reuses pixels/palette/size for another sprite in the same frame, and returns a slot token (0 = no texture).
 * a_scr: triangle area on the reference screen (640x480); a_tex: area in texels. */
#define TEX_TOKEN_BASE 0x10000u
#define TEX_BOX 1u /* no texture, on purpose: the box behind a text (frame_n64.cpp) */
static float g_last_sx = 0.5f, g_last_sy = 0.5f; /* reference-screen -> framebuffer scale of the last present */
/* 1 if the token points to a texture with no visible texel (the draw would show nothing in any blend mode) */
int gta2_n64_tex_token_empty(uint32_t token)
{
    if (token < TEX_TOKEN_BASE || token >= TEX_TOKEN_BASE + CACHE_N) return 0;
    return g_c[token - TEX_TOKEN_BASE].empty;
}
uint32_t gta2_n64_tex_capture(N64Tex *t, float a_scr, float a_tex, int additive)
{
    if (!t) return 0;
    float scale = 1.0f;
    /* HUD: not reduced. Its thin details do not survive a reduction with 1-bit alpha; bilinear keeps the shapes when drawn smaller */
    if (!g_tex_hud && a_scr > 0.0f && a_tex >= 1.0f) {
        scale = sqrtf(a_scr * g_last_sx * g_last_sy / a_tex);
        if (scale > 1.0f) scale = 1.0f;
        if (scale < SCALE_MIN) scale = SCALE_MIN;
    }
    /* Letters at half size in the game: bilinear would skip every other texel and break their strokes. Reduced here instead,
     * and drawn one to one. Not in the menus: their fonts have strokes too thin for it. Text at any other size (the enlarged
     * HUD counters) stays a full-size texture, like the rest of the HUD. */
    extern int gta2_game_in_menu(void); /* game_entry.cpp */
    if (g_tex_text && !gta2_game_in_menu() && a_scr > 0.0f && a_tex >= 1.0f) {
        const float r = sqrtf(a_scr * g_last_sx * g_last_sy / a_tex);
        if (r > 0.45f && r < 0.55f) { g_conv_text = 1; scale = r; }
    }
    const int slot = tex_slot(t, scale, additive);
    g_conv_text = 0;
    return slot < 0 ? 0u : TEX_TOKEN_BASE + (uint32_t)slot;
}

uint32_t gta2_n64_frames(void) { return g_frames; }

static inline double ticks_ms(uint64_t t) { return (double)t * 1000.0 / (double)TICKS_PER_SECOND; }

static int s_persp = -1; /* current RDP perspective (-1 = unknown): on only for the triangles that need it; texture rectangle requires it off */

/* 6 consecutive vertices (2 triangles) forming an axis-aligned rectangle, with no rotation or perspective and with an
 * unmirrored texture: draws with ONE rdpq_texture_rectangle command instead of 2 rdpq_triangle (text, HUD, faces, signs).
 * Returns 1 if it handled the 6 vertices (drew or discarded for being off screen), 0 if it is not a rectangle (use triangles). */
static int s_pixel; /* the rectangle shows its texels one to one: see the letters in tex_slot */
static float s_tex_ofs; /* added to the texture coordinates: see 'menu_text' in draw_cmd */
static int try_texrect(const FVert *p, float sx, float sy, float ts, float tt, int snap)
{
    float X[6], Y[6], minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f, wmin = 1e30f, wmax = 0.0f;
    for (int i = 0; i < 6; ++i) {
        X[i] = p[i].x * sx; Y[i] = p[i].y * sy;
        if (!(X[i] > -1500.0f && X[i] < 1500.0f && Y[i] > -1500.0f && Y[i] < 1500.0f)) return 0;
        if (X[i] < minx) minx = X[i];
        if (X[i] > maxx) maxx = X[i];
        if (Y[i] < miny) miny = Y[i];
        if (Y[i] > maxy) maxy = Y[i];
        if (p[i].w > wmax) wmax = p[i].w;
        if (p[i].w < wmin) wmin = p[i].w;
    }
    if (maxx - minx < 0.25f || maxy - miny < 0.25f) return 0;
    if (wmin > 0.0f && wmax < 1e20f && wmax > wmin * 1.001f) return 0; /* real perspective: triangles only */
    const float ex = 0.02f;
    float cu[4] = {0}, cv[4] = {0};
    int seen = 0;
    for (int i = 0; i < 6; ++i) {
        int col, row;
        if (fabsf(X[i] - minx) < ex) col = 0; else if (fabsf(X[i] - maxx) < ex) col = 1; else return 0;
        if (fabsf(Y[i] - miny) < ex) row = 0; else if (fabsf(Y[i] - maxy) < ex) row = 1; else return 0;
        const int c = col + 2 * row; /* 0 = top-left, 1 = top-right, 2 = bottom-left, 3 = bottom-right */
        if (seen & (1 << c)) {
            if (fabsf(cu[c] - p[i].u) > 0.002f || fabsf(cv[c] - p[i].v) > 0.002f) return 0;
        } else {
            cu[c] = p[i].u; cv[c] = p[i].v; seen |= 1 << c;
        }
    }
    if (seen != 15) return 0;
    const float ue = 0.002f;
    if (fabsf(cu[0] - cu[2]) > ue || fabsf(cu[1] - cu[3]) > ue || fabsf(cv[0] - cv[1]) > ue || fabsf(cv[2] - cv[3]) > ue) return 0; /* rotated/skewed */
    if (!(cu[1] > cu[0] + 0.0005f) || !(cv[2] > cv[0] + 0.0005f)) return 0; /* mirrored: leave it to the triangles */
    if (maxx < 0.0f || minx > SCR_W || maxy < 0.0f || miny > SCR_H) { return 1; }
    if (snap) { /* whole pixels: see 'hud' and 'tile' in draw_cmd */
        const float rx0 = floorf(minx + 0.5f), rx1 = floorf(maxx + 0.5f), ry0 = floorf(miny + 0.5f), ry1 = floorf(maxy + 0.5f);
        if (rx1 <= rx0 || ry1 <= ry0) return 0; /* would vanish: leave it to the triangles */
        minx = rx0; maxx = rx1; miny = ry0; maxy = ry1;
    }
    float s0 = cu[0] * ts + s_tex_ofs, s1 = cu[1] * ts + s_tex_ofs, t0 = cv[0] * tt + s_tex_ofs, t1 = cv[2] * tt + s_tex_ofs;
    if (s_pixel) {
        const float pw = floorf(s1 - s0 + 0.5f), ph = floorf(t1 - t0 + 0.5f);
        if (fabsf(maxx - minx - pw) <= 1.5f) maxx = minx + pw;
        if (fabsf(maxy - miny - ph) <= 1.5f) maxy = miny + ph;
    }
    const float dsdx = (s1 - s0) / (maxx - minx), dtdy = (t1 - t0) / (maxy - miny);
    float x0 = minx, x1 = maxx, y0 = miny, y1 = maxy;
    if (x0 < 0.0f) { s0 += (0.0f - x0) * dsdx; x0 = 0.0f; }
    if (y0 < 0.0f) { t0 += (0.0f - y0) * dtdy; y0 = 0.0f; }
    if (x1 > SCR_W) { s1 -= (x1 - SCR_W) * dsdx; x1 = SCR_W; }
    if (y1 > SCR_H) { t1 -= (y1 - SCR_H) * dtdy; y1 = SCR_H; }
    if (x1 - x0 < 0.25f || y1 - y0 < 0.25f) { return 1; }
    if (s_persp != 0) { rdpq_mode_persp(0); s_persp = 0; } /* rectangle + perspective on came out flat */
    rdpq_texture_rectangle_scaled(TILE0, x0, y0, x1, y1, s0, t0, s1, t1);
    PROF_COUNT(CNT_RECT);

    return 1;
}

/* ---- drawing one command (used directly and inside recorded RSP blocks) ---- */
static int s_hud;
static int s_valid, s_tex = -1, s_blend = -1;      /* mode already set on the RDP */
static int s_up_slot = -1; static uint32_t s_up_ver; /* texture already in TMEM (slot + version): avoids resending */
#define PERSP_MIN_RATIO 1.25f
#define COLOUR_SCALE (1.0f / 255.0f)

/* kind 3: menu image (gbh_BlitImage). The half-size copy (RGBA5551, RAM) comes from gbh_n64.cpp; rdpq_tex_blit splits it into
 * pieces that fit in TMEM. Source in pixels of the whole image (cm->rect), destination (cm->first, cm->count) in 640x480 space. */
extern const uint16_t *gta2_n64_image_get(int idx, int *w, int *h);
static void blit_img(const FCmd *cm, float sx, float sy)
{
    int hw = 0, hh = 0;
    const uint16_t *px = gta2_n64_image_get((int)cm->texture, &hw, &hh);
    if (!px || hw <= 0 || hh <= 0) return;
    const int l = cm->rect[0], t = cm->rect[1], r = cm->rect[2], b = cm->rect[3];
    if (r <= l || b <= t) return;
    const int s0 = l / 2, t0 = t / 2;
    int sw = (r - l + 1) / 2, sh = (b - t + 1) / 2;
    if (s0 + sw > hw) sw = hw - s0;
    if (t0 + sh > hh) sh = hh - t0;
    if (sw <= 0 || sh <= 0) return;
    surface_t surf = surface_make((void *)px, FMT_RGBA16, (uint16_t)hw, (uint16_t)hh, (uint16_t)(hw * 2));
    rdpq_set_mode_standard();
    rdpq_mode_filter(FILTER_BILINEAR);
    rdpq_mode_combiner(RDPQ_COMBINER_TEX);
    rdpq_blitparms_t bp;
    memset(&bp, 0, sizeof(bp));
    bp.s0 = s0; bp.t0 = t0; bp.width = sw; bp.height = sh;
    bp.scale_x = (float)(r - l) * sx / (float)sw;
    bp.scale_y = (float)(b - t) * sy / (float)sh;
    bp.filtering = true;
    rdpq_tex_blit(&surf, (float)(int32_t)cm->first * sx, (float)(int32_t)cm->count * sy, &bp);
}

static void set_mode(int is_tex, uint32_t blend, int hud, int text)
{
    if (s_valid && is_tex == s_tex && (int)blend == s_blend && hud + text == s_hud) return;
    PROF_COUNT(CNT_MODE);
    rdpq_mode_begin(); /* all of it in one update of the RDP registers, not one per call */
    rdpq_set_mode_standard();
    rdpq_mode_persp(0); s_persp = 0; /* enabled triangle by triangle, only where w varies */
    rdpq_mode_filter(text ? FILTER_POINT : FILTER_BILINEAR);
    if (is_tex == 4) { /* sprites and the sides of the blocks: see gta2_n64_world_sprite */
        rdpq_mode_persp(1); s_persp = 1; /* a sprite has the same depth all over, so it makes no difference to it */
        rdpq_mode_combiner(RDPQ_COMBINER_TEX_SHADE);
        rdpq_mode_alphacompare(100);
    } else if (is_tex) {
        rdpq_mode_combiner(is_tex == 2 ? RDPQ_COMBINER_TEX : is_tex == 3 ? RDPQ_COMBINER_TEX_FLAT : RDPQ_COMBINER_TEX_SHADE);
        /* HUD: drawn at about half its size, a hard alpha cut drops rows of the thin letters; blended instead */
        rdpq_mode_alphacompare(blend == 0 && !hud ? 128 : 0);
    } else {
        rdpq_mode_combiner(RDPQ_COMBINER_SHADE);
        rdpq_mode_alphacompare(0);
    }
    /* PC additive (blend 2): the RDP overflows the sum (rainbow), so it becomes 75% transparency */
    if (blend != 0 || (hud && is_tex)) rdpq_mode_blender(RDPQ_BLENDER((IN_RGB, IN_ALPHA, MEMORY_RGB, INV_MUX_ALPHA)));
    else                               rdpq_mode_blender(0);
    rdpq_mode_end();
    s_valid = 1; s_tex = is_tex; s_blend = (int)blend; s_hud = hud + text;
}

static void set_texture(int slot)
{
    if (s_up_slot == slot && s_up_ver == g_slot_ver[slot]) return; /* the same texture is already in TMEM */
    const CEnt *e = &g_c[slot];
    PROF_COUNT(CNT_UPLOAD);
    surface_t surf = surface_make(slot_mem(slot), FMT_RGBA16, e->pw, e->th, e->pw * 2);
#if N64_UPLOAD_BLOCKS
    if (g_ublk[slot] && !s_rec) {
        rspq_block_run(g_ublk[slot]);
    } else if (!s_rec && g_ublk_n[slot] < 255 && ++g_ublk_n[slot] >= 2 && g_ublk_live < UBLK_MAX_LIVE && (g_ublk_nspare > 0 || heap_has_room())) {
        if (g_ublk_nspare > 0) rspq_block_begin_reuse(g_ublk_spare[--g_ublk_nspare]);
        else rspq_block_begin();
        rdpq_tex_upload(TILE0, &surf, NULL);
        rspq_block_t *ub = rspq_block_end();
        if (ub) { g_ublk[slot] = ub; ++g_ublk_live; rspq_block_run(ub); }
        else rdpq_tex_upload(TILE0, &surf, NULL);
    } else
#endif
    rdpq_tex_upload(TILE0, &surf, NULL);
    s_up_slot = slot; s_up_ver = g_slot_ver[slot];
}

/* nearest whole pixel, without a function call */
static inline float px_round(float x)
{
    float r;
    x += 0.5f;
    __asm__("floor.w.s %0, %1\n\tcvt.s.w %0, %0" : "=&f"(r) : "f"(x));
    return r;
}
/* Three or four corners as triangles: what rdpq_triangle does, but a corner shared by the two triangles goes to the RSP only once.
 * v: x, y, r, g, b, a, s, t, w (0..1, 1 = nearest). Never while a block is being recorded. */
extern void __rdpq_autosync_use(uint32_t res);
static void emit_fan(const float (*v)[9], int count, int is_tex, int persp)
{
    __rdpq_autosync_use(is_tex ? AUTOSYNC_PIPE | AUTOSYNC_TILE(0) | AUTOSYNC_TMEM(0) : AUTOSYNC_PIPE);
    const uint32_t cmd = 0xC000 | (RDPQ_CMD_TRI | (is_tex != 2 ? 4 : 0) | (is_tex ? 2 : 0)) << 8;
    for (int k = 0; k < count; ++k) {
        /* the fourth takes the place of the second: triangles 0-1-2 and 0-3-2 */
        const int at = k == 3 ? 1 : k;
        const int32_t x = (int32_t)((v[k][0] + 2048.0f) * 4.0f) - 8192, y = (int32_t)((v[k][1] + 2048.0f) * 4.0f) - 8192; /* rounded down */
        uint32_t rgba = 0, st = 0;
        if (is_tex != 2)
            rgba = (uint32_t)(int32_t)(v[k][2] * 255.0f) << 24 | (uint32_t)(int32_t)(v[k][3] * 255.0f) << 16 | (uint32_t)(int32_t)(v[k][4] * 255.0f) << 8 | (uint32_t)(int32_t)(v[k][5] * 255.0f);
        if (is_tex) st = (uint32_t)(int32_t)(v[k][6] * 32.0f) << 16 | ((uint32_t)(int32_t)(v[k][7] * 32.0f) & 0xFFFFu);
        int32_t w = 0x10000, iw = 0x10000;
        if (persp) { iw = (int32_t)(v[k][8] * 65536.0f); w = (int32_t)(65536.0f / v[k][8]); }
        rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE_DATA, 32 * at, (uint32_t)x << 16 | ((uint32_t)y & 0xFFFFu), 0, rgba, st, w, iw);
        if (k >= 2) { PROF_COUNT(CNT_TRI); rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE, cmd); }
    }
}

/* ---- the world, drawn as the engine asks for it ----
 * Map tiles and sprites go straight from the engine's call to the RDP: no list of vertices to write and read back, each corner converted
 * once and not once per triangle. The HUD and the menus still go through the list (frame_n64.cpp), which present() draws on top. */
int gta2_n64_world; /* 1 between the start of the scene and present(): the framebuffer is attached */
typedef struct { float x, y, z, w; uint32_t diff, spec; float u, v; } EVert; /* = Vert of the engine (gbh_graphics.hpp) */

void gta2_n64_world_quad(uint32_t token, uint32_t blend, int tile, const EVert *p, int count, float inv_w, float inv_h)
{
    const int slot = token >= TEX_TOKEN_BASE && token < TEX_TOKEN_BASE + CACHE_N ? (int)(token - TEX_TOKEN_BASE) : -1;
    if (slot < 0 && blend != 0) return; /* no data and translucent: skip */
    float v[4][9];
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f, wmax = 0.0f, wmin = 1e30f;
    for (int k = 0; k < count; ++k) {
        float x = (p[k].x - 0.5f) * g_last_sx, y = (p[k].y - 0.5f) * g_last_sy;
        if (!(x > -1500.0f && x < 1500.0f && y > -1500.0f && y < 1500.0f)) return;
        if (tile) { x = px_round(x); y = px_round(y); }
        v[k][0] = x; v[k][1] = y;
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
        const float w = p[k].w;
        if (w > wmax) wmax = w;
        if (w < wmin) wmin = w;
    }
    if (maxx <= 0.0f || minx >= SCR_W || maxy <= 0.0f || miny >= SCR_H || maxx <= minx || maxy <= miny) return;
    int is_tex = 0;
    float ts = 1.0f, tt = 1.0f;
    if (slot >= 0) {
        uint32_t all = 0xFFFFFFFFu;
        for (int k = 0; k < count; ++k) all &= p[k].diff;
        is_tex = (all & 0xFFFFFFu) == 0xFFFFFFu && blend != 2 && (blend == 0 || all == 0xFFFFFFFFu) ? 2 : 1;
        ts = (float)g_c[slot].tw * inv_w; tt = (float)g_c[slot].th * inv_h;
        TOUCH(slot);
    }
    set_mode(is_tex, blend, 0, 0);
    if (is_tex) set_texture(slot);
    const int persp_ok = wmin > 0.0f && wmax < 1e20f;
    const int persp = persp_ok && wmax > wmin * 1.001f;
    if (is_tex == 2 && tile && !persp && count == 4 && v[0][0] == v[3][0] && v[1][0] == v[2][0] && v[0][1] == v[1][1] && v[2][1] == v[3][1]
        && v[1][0] > v[0][0] && v[2][1] > v[1][1]) {
        /* a flat tile: one rectangle, also when its picture is mirrored or turned by a quarter */
        const float s0 = p[0].u * ts, s1 = p[1].u * ts, s2 = p[2].u * ts, t0 = p[0].v * tt, t1 = p[1].v * tt, t2 = p[2].v * tt;
        const float e = 0.05f;
        float x0 = v[0][0], x1 = v[1][0], y0 = v[0][1], y1 = v[2][1];
        const float iw = 1.0f / (x1 - x0), ih = 1.0f / (y1 - y0);
        const float cx = x0 < 0.0f ? -x0 : 0.0f, cy = y0 < 0.0f ? -y0 : 0.0f; /* cut at the left and at the top */
        const int rx1 = x1 > SCR_W ? (int)SCR_W : (int)x1, ry1 = y1 > SCR_H ? (int)SCR_H : (int)y1;
        if (fabsf(s1 - s2) < e && fabsf(t0 - t1) < e) {
            if (s_persp != 0) { rdpq_mode_persp(0); s_persp = 0; }
            const float ds = (s1 - s0) * iw, dt = (t2 - t0) * ih;
            rdpq_texture_rectangle_raw(TILE0, (int)(x0 + cx), (int)(y0 + cy), rx1, ry1, s0 + cx * ds, t0 + cy * dt, ds, dt);
            PROF_COUNT(CNT_RECT);
            return;
        }
        if (fabsf(s0 - s1) < e && fabsf(t1 - t2) < e) {
            if (s_persp != 0) { rdpq_mode_persp(0); s_persp = 0; }
            const float ds = (s2 - s0) * ih, dt = (t1 - t0) * iw; /* s runs down and t to the right */
            rdpq_texture_rectangle_flip_raw(TILE0, (int)(x0 + cx), (int)(y0 + cy), rx1, ry1, s0 + cy * ds, t0 + cx * dt, ds, dt);
            PROF_COUNT(CNT_RECT);
            return;
        }
    }
    const float iwm = persp ? 1.0f / wmax : 0.0f;
    for (int k = 0; k < count; ++k) {
        v[k][6] = p[k].u * ts; v[k][7] = p[k].v * tt; v[k][8] = persp ? p[k].w * iwm : 1.0f;
        if (is_tex != 2) {
            const uint32_t d = p[k].diff;
            v[k][2] = (float)((d >> 16) & 0xFF) * COLOUR_SCALE;
            v[k][3] = (float)((d >> 8) & 0xFF) * COLOUR_SCALE;
            v[k][4] = (float)(d & 0xFF) * COLOUR_SCALE;
            v[k][5] = blend == 0 ? 1.0f : blend == 2 ? 0.75f : (float)(d >> 24) * COLOUR_SCALE;
        }
    }
    if (is_tex && persp && s_persp != 1) { rdpq_mode_persp(1); s_persp = 1; } /* with equal w both settings give the same */
    emit_fan((const float (*)[9])v, count, is_tex, persp);
}

static uint32_t s_prim_frame, s_prim; /* colour already set for the shaded tiles, and in which frame */
/* A sprite, which is always flat on the screen: no perspective. One mode for all of them, blended: opaque ones have alpha 1, their shadows and the fire less.
 * (Shadow and sprite come one after the other, and changing the mode twice for each cost more than drawing them.) */
/* colour: 0xRRGGBB, when the corners have none of their own */
void gta2_n64_world_sprite(N64Tex *tex, uint32_t blend, const EVert *p, int own_colour, uint32_t colour)
{
    int32_t X[4], Y[4], minx = 1 << 30, maxx = -(1 << 30), miny = 1 << 30, maxy = -(1 << 30);
    const float sx = g_last_sx * 4.0f, sy = g_last_sy * 4.0f;
    for (int k = 0; k < 4; ++k) {
        const float fx = p[k].x * sx, fy = p[k].y * sy;
        if (!(fx > -6000.0f && fx < 6000.0f && fy > -6000.0f && fy < 6000.0f)) return;
        const int32_t x = (int32_t)(fx + 8192.0f - 0.5f * sx) - 8192, y = (int32_t)(fy + 8192.0f - 0.5f * sy) - 8192;
        X[k] = x; Y[k] = y;
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
    }
    if (maxx <= 0 || minx >= (int32_t)(SCR_W * 4.0f) || maxy <= 0 || miny >= (int32_t)(SCR_H * 4.0f) || maxx <= minx || maxy <= miny) return;
    const float a_scr = fabsf((p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y));
    const float a_tex = fabsf((p[1].u - p[0].u) * (p[2].v - p[0].v) - (p[2].u - p[0].u) * (p[1].v - p[0].v));
    const uint32_t token = gta2_n64_tex_capture(tex, a_scr, a_tex, blend == 2);
    if (!token) return;
    const int slot = (int)(token - TEX_TOKEN_BASE);
    const CEnt *e = &g_c[slot];
    if (e->empty) return;
    set_mode(4, 1, 0, 0);
    set_texture(slot);
    if (s_persp != 1) { rdpq_mode_persp(1); s_persp = 1; }
    __rdpq_autosync_use(AUTOSYNC_PIPE | AUTOSYNC_TILE(0) | AUTOSYNC_TMEM(0));
    const float ts = (float)e->tw * 32.0f / tex->w, tt = (float)e->th * 32.0f / tex->h;
    static const uint8_t at[4] = {0, 32, 64, 32}; /* triangles 0-1-2 and 0-3-2 */
    for (int k = 0; k < 4; ++k) {
        uint32_t rgba = colour << 8 | 0xFFu;
        if (own_colour) rgba = p[k].diff << 8 | p[k].diff >> 24;
        if (blend == 0) rgba |= 0xFFu; else if (blend == 2) rgba = (rgba & ~0xFFu) | 0xBFu;
        rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE_DATA, at[k], (uint32_t)X[k] << 16 | ((uint32_t)Y[k] & 0xFFFFu), 0, rgba,
            (uint32_t)(int32_t)(p[k].u * ts) << 16 | ((uint32_t)(int32_t)(p[k].v * tt) & 0xFFFFu), 0x10000, 0x10000);
        if (k >= 2) { PROF_COUNT(CNT_TRI); rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE, 0xC000 | (RDPQ_CMD_TRI | 6) << 8); }
    }
}

/* A map tile whose four corners have the same shade (all of them, unless the coloured lights are on): most are seen from right above, so they
 * are one rectangle. 'uv': 4 pairs, already turned and mirrored. 'grey': shade, 0..255. */
void gta2_n64_world_tile(N64Tex *tex, uint32_t blend, const EVert *p, const float *uv, uint32_t grey)
{
    float X[4], Y[4];
    const float ofs = -0.5f * g_last_sx, ofsy = -0.5f * g_last_sy;
    if (blend == 0) {
        /* each one covers a little of its neighbours, see N64_TILE_OVERLAP in gbh_n64.cpp */
        const float cx = (p[0].x + p[1].x + p[2].x + p[3].x) * 0.25f, cy = (p[0].y + p[1].y + p[2].y + p[3].y) * 0.25f;
        for (int k = 0; k < 4; ++k) {
            X[k] = px_round((p[k].x + (p[k].x > cx ? 1.0f : -1.0f)) * g_last_sx + ofs);
            Y[k] = px_round((p[k].y + (p[k].y > cy ? 1.0f : -1.0f)) * g_last_sy + ofsy);
        }
    } else {
        for (int k = 0; k < 4; ++k) { X[k] = px_round(p[k].x * g_last_sx + ofs); Y[k] = px_round(p[k].y * g_last_sy + ofsy); }
    }
    float minx = X[0], maxx = X[0], miny = Y[0], maxy = Y[0];
    for (int k = 1; k < 4; ++k) {
        if (X[k] < minx) minx = X[k]; else if (X[k] > maxx) maxx = X[k];
        if (Y[k] < miny) miny = Y[k]; else if (Y[k] > maxy) maxy = Y[k];
    }
    if (maxx <= 0.0f || minx >= SCR_W || maxy <= 0.0f || miny >= SCR_H || maxx <= minx || maxy <= miny) return; /* before any texture work */
    if (!(minx > -1500.0f && maxx < 1500.0f && miny > -1500.0f && maxy < 1500.0f)) return;

    const float a_scr = fabsf((p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y));
    const float a_tex = fabsf((uv[2] - uv[0]) * (uv[5] - uv[1]) - (uv[4] - uv[0]) * (uv[3] - uv[1]));
    const uint32_t token = gta2_n64_tex_capture(tex, a_scr, a_tex, blend == 2);
    const int slot = token ? (int)(token - TEX_TOKEN_BASE) : -1;
    if (slot >= 0 ? g_c[slot].empty : blend != 0) return;
    const int rect = X[0] == X[3] && X[1] == X[2] && Y[0] == Y[1] && Y[2] == Y[3] && X[1] > X[0] && Y[2] > Y[1] && p[0].w == p[1].w && p[0].w == p[2].w;
    const float ts = slot >= 0 ? (float)g_c[slot].tw / tex->w : 1.0f, tt = slot >= 0 ? (float)g_c[slot].th / tex->h : 1.0f;
    if (rect && slot >= 0) {
        const float s0 = uv[0] * ts, s1 = uv[2] * ts, s2 = uv[4] * ts, t0 = uv[1] * tt, t1 = uv[3] * tt, t2 = uv[5] * tt;
        const int across = fabsf(t0 - t1) < 0.05f && fabsf(s1 - s2) < 0.05f, down = fabsf(s0 - s1) < 0.05f && fabsf(t1 - t2) < 0.05f;
        if (across || down) {
            const int flat = grey != 255u || blend == 2;
            set_mode(flat ? 3 : 2, blend, 0, 0);
            if (flat) {
                const uint32_t c = grey | (blend == 2 ? 0xC000u : 0xFF00u);
                if (s_prim != c || s_prim_frame != g_frames) { rdpq_set_prim_color(RGBA32(grey, grey, grey, c >> 8)); s_prim = c; s_prim_frame = g_frames; }
            }
            set_texture(slot);
            if (s_persp != 0) { rdpq_mode_persp(0); s_persp = 0; }
            const float iw = 1.0f / (maxx - minx), ih = 1.0f / (maxy - miny);
            const float cx = minx < 0.0f ? -minx : 0.0f, cy = miny < 0.0f ? -miny : 0.0f; /* cut at the left and at the top */
            const int x0 = (int)(minx + cx), y0 = (int)(miny + cy), x1 = maxx > SCR_W ? (int)SCR_W : (int)maxx, y1 = maxy > SCR_H ? (int)SCR_H : (int)maxy;
            PROF_COUNT(CNT_RECT);
            if (across) {
                const float ds = (s1 - s0) * iw, dt = (t2 - t0) * ih;
                rdpq_texture_rectangle_raw(TILE0, x0, y0, x1, y1, s0 + cx * ds, t0 + cy * dt, ds, dt);
            } else {
                const float ds = (s2 - s0) * ih, dt = (t1 - t0) * iw; /* s runs down and t to the right */
                rdpq_texture_rectangle_flip_raw(TILE0, x0, y0, x1, y1, s0 + cy * ds, t0 + cx * dt, ds, dt);
            }
            return;
        }
    }
    float v[4][9];
    const int is_tex = slot < 0 ? 0 : grey == 255u && blend != 2 ? 2 : 1;
    float wmax = p[0].w, wmin = p[0].w;
    for (int k = 1; k < 4; ++k) { if (p[k].w > wmax) wmax = p[k].w; else if (p[k].w < wmin) wmin = p[k].w; }
    const int persp = wmin > 0.0f && wmax < 1e20f && wmax > wmin * 1.001f;
    const float iwm = persp ? 1.0f / wmax : 0.0f, g = (float)grey * COLOUR_SCALE, al = blend == 2 ? 0.75f : 1.0f;
    for (int k = 0; k < 4; ++k) {
        v[k][0] = X[k]; v[k][1] = Y[k];
        v[k][6] = uv[k * 2] * ts; v[k][7] = uv[k * 2 + 1] * tt; v[k][8] = persp ? p[k].w * iwm : 1.0f;
        if (is_tex != 2) { v[k][2] = v[k][3] = v[k][4] = g; v[k][5] = al; }
    }
    set_mode(is_tex, blend, 0, 0);
    if (is_tex) {
        set_texture(slot);
        if (persp && s_persp != 1) { rdpq_mode_persp(1); s_persp = 1; }
    }
    emit_fan((const float (*)[9])v, 4, is_tex, persp);
}

static float s_face_o[2][2], s_face_step[2], s_face_w; /* [top, bottom][x, y]; bottom depth / top depth */
static int s_face_n[2], s_face_ready;
static float s_near_scale; /* largest scale of a map tile so far */
/* The ground: the flat tops of the blocks of one layer, seen from right above. They lie in one plane and nothing of their own layer covers them, so they
 * are kept until its walls are drawn and then painted in one go, texture by texture. Their edges fall on a grid worked out once per layer, with the
 * same rounding (and the same overlap between neighbours) as gta2_n64_world_tile. */
#define LID_GRID 48
#define LID_MAX 640
static struct { N64Tex *t; uint8_t i, j, order, grey; uint8_t see_through; } s_lid[LID_MAX];
static int s_lid_n;
static struct { int16_t a, b, cut; uint8_t seen; float inv; } s_lid_x[2][LID_GRID], s_lid_y[2][LID_GRID]; /* first and last pixel, pixels cut at the start, 1/size */
static float s_lid_scale;
static int s_lid_ready, s_lid_exact; /* the second grid, without overlap, for the tops with holes, is worked out */
extern int gta2_n64_flat_light(void); /* gbh_n64.cpp */
static void lid_axis(float o, float step, int n, float s, float size, float over, __typeof__(s_lid_x[0][0]) *e)
{
    const float ofs = -0.5f * s;
    for (int k = 0; k < n; ++k) {
        const float a = px_round((o + step * k - over) * s + ofs), b = px_round((o + step * (k + 1) + over) * s + ofs);
        e[k].seen = b > 0.0f && a < size && b > a;
        if (!e[k].seen) continue;
        e[k].inv = 1.0f / (b - a);
        e[k].cut = (int16_t)(a < 0.0f ? -a : 0.0f);
        e[k].a = (int16_t)(a < 0.0f ? 0.0f : a);
        e[k].b = (int16_t)(b > size ? size : b);
    }
}
/* The upright sides of the blocks of the same layer. Their corners are where the grid lines cross, at the top and at the bottom of the layer: worked out
 * once for each line, in quarters of a pixel, as they are and moved half a pixel to each side (opaque sides overlap a little, like the ground). */
static int16_t s_edge[2][2][3][LID_GRID + 1]; /* [x, y][top, bottom][lower, as is, higher][line] */
void gta2_n64_faces_begin(float ox, float oy, float step, float w) { s_face_o[1][0] = ox; s_face_o[1][1] = oy; s_face_step[1] = step; s_face_w = w; s_face_ready = 0; }
static uint32_t s_face_iw, s_face_ww;
static void face_edges(void)
{
    s_face_ready = 1;
    s_face_iw = (uint32_t)(s_face_w * 65536.0f); s_face_ww = (uint32_t)(65536.0f / s_face_w);
    for (int ax = 0; ax < 2; ++ax) {
        const float s = ax ? g_last_sy : g_last_sx, ofs = -0.5f * s;
        for (int lev = 0; lev < 2; ++lev)
            for (int k = 0; k <= s_face_n[ax]; ++k) {
                float v = (s_face_o[lev][ax] + s_face_step[lev] * k) * s + ofs;
                v = v < -2000.0f ? -2000.0f : v > 2000.0f ? 2000.0f : v;
                s_edge[ax][lev][0][k] = (int16_t)(px_round(v - s) * 4.0f);
                s_edge[ax][lev][1][k] = (int16_t)(px_round(v) * 4.0f);
                s_edge[ax][lev][2][k] = (int16_t)(px_round(v + s) * 4.0f);
            }
    }
}
/* side: 0 left, 1 right, 2 top, 3 bottom. order: as for the tops. see_through: with holes, drawn exactly on its place */
void gta2_n64_face(N64Tex *t, int i, int j, int side, int order, int grey, int see_through)
{
    /* corners in the engine's order: bit 0 = second line in x, 1 = second line in y, 2 = at the bottom, 3 = the higher of the two rounded places in x, 4 = in y */
    static const uint8_t kCorner[4][4] = {
        {4, 0 | 8, 2 | 8 | 16, 2 | 4 | 16},             /* left: seen when the bottom is further left */
        {1, 1 | 4 | 8, 1 | 2 | 4 | 8 | 16, 1 | 2 | 16}, /* right */
        {4, 1 | 4 | 8, 1 | 8 | 16, 0 | 16},             /* top */
        {2, 1 | 2 | 8, 1 | 2 | 4 | 8 | 16, 2 | 4 | 16}, /* bottom */
    };
    static const uint8_t kOrder[16] = {0xE4, 0xB1, 0x1B, 0x4E, 0x93, 0x6C, 0xC6, 0x39, 0x4E, 0x1B, 0xB1, 0xE4, 0x39, 0xC6, 0x6C, 0x93}; /* kOrder of gbh_n64.cpp, 2 bits each */
    if (!s_face_ready) face_edges();
    const uint8_t *cor = kCorner[side];
    int32_t X[4], Y[4], minx = 1 << 30, maxx = -(1 << 30), miny = 1 << 30, maxy = -(1 << 30);
    for (int k = 0; k < 4; ++k) {
        const int c = cor[k], lev = (c >> 2) & 1;
        const int32_t x = X[k] = s_edge[0][lev][see_through ? 1 : (c & 8) >> 2][i + (c & 1)], y = Y[k] = s_edge[1][lev][see_through ? 1 : (c & 16) >> 3][j + ((c >> 1) & 1)];
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
    }
    if (maxx <= 0 || minx >= (int32_t)(SCR_W * 4.0f) || maxy <= 0 || miny >= (int32_t)(SCR_H * 4.0f) || maxx <= minx || maxy <= miny || !t) return;
    if (minx < -6000 || maxx > 6000 || miny < -6000 || maxy > 6000) return;
    const int ax = side < 2 ? 0 : 1, e = (ax ? j : i) + (side & 1);
    const float depth = fabsf((s_face_o[0][ax] + s_face_step[0] * e) - (s_face_o[1][ax] + s_face_step[1] * e));
    const int slot = tex_slot(t, ({ float s = sqrtf(depth * s_face_step[0] * g_last_sx * g_last_sy) * (1.0f / 62.9999f); s > 1.0f ? 1.0f : s < SCALE_MIN ? SCALE_MIN : s; }), 0);
    if (slot < 0 || g_c[slot].empty) return;
    set_mode(4, 1, 0, 0);
    set_texture(slot);
    if (s_persp != 1) { rdpq_mode_persp(1); s_persp = 1; }
    __rdpq_autosync_use(AUTOSYNC_PIPE | AUTOSYNC_TILE(0) | AUTOSYNC_TMEM(0));
    const uint32_t tw = g_c[slot].tw, th = g_c[slot].th;
    const uint32_t s_at[2] = {(tw >> 2) << 16, ((tw * 8128u - 4u) >> 8) << 16}, t_at[2] = {th >> 2, (th * 8128u - 4u) >> 8};
    const uint32_t rgba = (uint32_t)grey << 24 | (uint32_t)grey << 16 | (uint32_t)grey << 8 | 0xFFu;
    const uint32_t iw_b = s_face_iw, w_b = s_face_ww;
    static const uint8_t at[4] = {0, 32, 64, 32}; /* triangles 0-1-2 and 0-3-2 */
    const int o = kOrder[order];
    for (int k = 0; k < 4; ++k) {
        const int uv = (o >> (k * 2)) & 3, low = cor[k] & 4;
        rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE_DATA, at[k], (uint32_t)X[k] << 16 | ((uint32_t)Y[k] & 0xFFFFu), 0, rgba, s_at[uv == 1 || uv == 2] | t_at[uv >> 1],
            low ? w_b : 0x10000, low ? iw_b : 0x10000);
        if (k >= 2) { PROF_COUNT(CNT_TRI); rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE, 0xC000 | (RDPQ_CMD_TRI | 6) << 8); }
    }
}
/* (ox, oy): corner of the first tile on the 640x480 screen of the engine; step: size of a tile there. 0 = not possible now, draw them one by one */
int gta2_n64_lids_begin(float ox, float oy, float step, int nx, int ny)
{
    s_face_o[0][0] = ox; s_face_o[0][1] = oy; s_face_step[0] = step; s_face_n[0] = nx; s_face_n[1] = ny; s_face_ready = 0;
    s_lid_n = 0;
    if (!gta2_n64_world || nx > LID_GRID || ny > LID_GRID || step < 4.0f || !gta2_n64_flat_light()) return 0;
    s_lid_ready = 0;
    s_lid_exact = 0;
    s_lid_scale = step * sqrtf(g_last_sx * g_last_sy) / 62.9999f;
    if (s_lid_scale > 1.0f) s_lid_scale = 1.0f;
    if (s_lid_scale < SCALE_MIN) s_lid_scale = SCALE_MIN;
    /* The camera goes up with speed and comes down again: the textures are kept at the size they have with it at its lowest, not converted again each time */
    if (s_lid_scale > s_near_scale) s_near_scale = s_lid_scale;
    if (s_near_scale > 1.5f * s_lid_scale) s_lid_scale *= 1.5f; else s_lid_scale = s_near_scale;
    return 1;
}
int gta2_n64_lid_seen(int i, int j)
{
    if (!s_lid_ready) {
        s_lid_ready = 1;
        lid_axis(s_face_o[0][0], s_face_step[0], s_face_n[0], g_last_sx, SCR_W, 1.0f, s_lid_x[0]);
        lid_axis(s_face_o[0][1], s_face_step[0], s_face_n[1], g_last_sy, SCR_H, 1.0f, s_lid_y[0]);
    }
    return s_lid_x[0][i].seen && s_lid_y[0][j].seen;
}
/* order: which way the picture is turned, as in gbh_n64.cpp */
int gta2_n64_lid(N64Tex *t, int i, int j, int order, int grey, int see_through)
{
    if (s_lid_n >= LID_MAX) return 0;
    const int n = s_lid_n++;
    s_lid[n].t = t; s_lid[n].i = (uint8_t)i; s_lid[n].j = (uint8_t)j; s_lid[n].order = (uint8_t)order; s_lid[n].grey = (uint8_t)grey; s_lid[n].see_through = (uint8_t)see_through;
    return 1;
}
void gta2_n64_lids_end(void)
{
    /* bit 0: turned by a quarter; 1 and 2: s and t start at the far end of the picture */
    static const uint8_t kTurn[16] = {0, 2, 4, 6, 5, 1, 7, 3, 6, 4, 2, 0, 3, 7, 1, 5};
    static int16_t head[3][CACHE_N], next[LID_MAX]; /* full light, shaded, with holes */
    static uint16_t order[3][CACHE_N];
    int nslots[3] = {0, 0, 0};
    if (!s_lid_n) return;
    memset(head, 0xFF, sizeof head);
    for (int n = 0; n < s_lid_n; ++n) {
        N64Tex *t = s_lid[n].t;
        if (!t || t->w != 64 || t->h != 64) continue;
        const int slot = tex_slot(t, s_lid_scale, 0);
        if (slot < 0 || g_c[slot].empty) continue;
        const int dark = s_lid[n].see_through ? 2 : s_lid[n].grey != 255;
        if (head[dark][slot] < 0) order[dark][nslots[dark]++] = (uint16_t)slot;
        next[n] = head[dark][slot];
        head[dark][slot] = (int16_t)n;
    }
    for (int dark = 0; dark < 3; ++dark) {
        if (!nslots[dark]) continue;
        if (dark == 2 && !s_lid_exact) {
            s_lid_exact = 1;
            lid_axis(s_face_o[0][0], s_face_step[0], s_face_n[0], g_last_sx, SCR_W, 0.0f, s_lid_x[1]);
            lid_axis(s_face_o[0][1], s_face_step[0], s_face_n[1], g_last_sy, SCR_H, 0.0f, s_lid_y[1]);
        }
        set_mode(dark ? 3 : 2, dark == 2 ? 1 : 0, 0, 0);
        if (s_persp != 0) { rdpq_mode_persp(0); s_persp = 0; }
        int prim = -1;
        for (int k = 0; k < nslots[dark]; ++k) {
            const int slot = order[dark][k];
            set_texture(slot);
            __rdpq_autosync_use(AUTOSYNC_PIPE | AUTOSYNC_TILE(0) | AUTOSYNC_TMEM(0));
            const int tw = g_c[slot].tw, th = g_c[slot].th;
            const int s_lo = tw >> 2, t_lo = th >> 2, s_hi = (tw * 8128 - 4) >> 8, t_hi = (th * 8128 - 4) >> 8; /* 0.5 and 63.5 of 64, in 1/32 of a texel */
            const float ks = (float)tw * (62.9999f * 1024.0f / 64.0f), kt = (float)th * (62.9999f * 1024.0f / 64.0f);
            for (int n = head[dark][slot]; n >= 0; n = next[n]) {
                const __typeof__(s_lid_x[0][0]) *x = &s_lid_x[dark == 2][s_lid[n].i], *y = &s_lid_y[dark == 2][s_lid[n].j];
                if (dark == 2 && !(x->seen && y->seen)) continue;
                const int turn = kTurn[s_lid[n].order];
                if (dark && prim != s_lid[n].grey) {
                    prim = s_lid[n].grey;
                    rdpq_set_prim_color(RGBA32(prim, prim, prim, 255));
                    __rdpq_autosync_use(AUTOSYNC_PIPE | AUTOSYNC_TILE(0) | AUTOSYNC_TMEM(0));
                }
                const __typeof__(s_lid_x[0][0]) *es = turn & 1 ? y : x, *et = turn & 1 ? x : y; /* the axis along which s and t run */
                int ds = (int)(ks * es->inv), dt = (int)(kt * et->inv), s0 = s_lo, t0 = t_lo;
                if (turn & 2) { ds = -ds; s0 = s_hi; }
                if (turn & 4) { dt = -dt; t0 = t_hi; }
                if (es->cut) s0 += (es->cut * ds) >> 5;
                if (et->cut) t0 += (et->cut * dt) >> 5;
                PROF_COUNT(CNT_RECT);
                rspq_write(RDPQ_OVL_ID, turn & 1 ? RDPQ_CMD_TEXTURE_RECTANGLE_FLIP : RDPQ_CMD_TEXTURE_RECTANGLE,
                    (uint32_t)x->b << 14 | (uint32_t)y->b << 2, (uint32_t)x->a << 14 | (uint32_t)y->a << 2,
                    (uint32_t)s0 << 16 | ((uint32_t)t0 & 0xFFFFu), (uint32_t)ds << 16 | ((uint32_t)dt & 0xFFFFu));
            }
        }
        if (dark) s_prim_frame = 0xFFFFFFFFu; /* gta2_n64_world_tile remembers another colour */
    }
    s_lid_n = 0;
}

/* ---- the map on the RSP (rsp_gta2map.S) ----
 * MapRenderer.cpp keeps the lists of what is around the camera, one word for each tile; here are the textures they use and what changes in each frame. */
DEFINE_RSP_UCODE(rsp_gta2map);
#define MAP_LINES 32
#define MAP_TILES 1024
typedef struct {
    int16_t e[2][2][3][MAP_LINES]; /* x and y; top and bottom of the layer; lower, as is and higher; grid line. In quarters of a pixel */
    uint32_t colour[4];            /* of each side */
    uint32_t w, inv_w;             /* at the bottom, 1.0 at the top */
    int16_t width, height, pad[2];
    /* the coloured lights, see lights_n64 in gbh_n64.cpp */
    uint16_t take[8];              /* 1/32768: sides, then shades of the ground */
    int16_t ambient[8];
    uint32_t table; int16_t at[2]; uint32_t pad2[2];
    uint32_t near_side[MAP_LINES], near_lid[MAP_LINES];
} MapParam;
static MapParam s_mapp[4][7] __attribute__((aligned(16)));
static uint32_t s_mapt[MAP_TILES][4] __attribute__((aligned(16))); /* image, load tile, tile, tile size: words of the RDP commands */
static uint32_t s_map_ovl;
static struct { uint32_t ver; int16_t slot; } s_map_use[CACHE_N];
static int s_map_n;
static uint16_t s_map_seen[MAP_TILES], s_map_build = 1; /* build in which each tile was last asked for */
static int8_t s_map_state[MAP_TILES];
static int16_t s_map_slot[MAP_TILES]; /* of the ones that are ready */
static const MapParam *s_map_cur;

extern int gta2_frame_world_flags(void);
extern int gta2_n64_lights_layer(int z, int x0, int y0, int ny, uint32_t *near_side, uint32_t *near_lid, uint32_t **table); /* gbh_n64.cpp */
static int s_map_lit, s_map_amb; /* the ground of this layer has light somewhere; light everywhere, 255 by day */
/* 1 if the map can be drawn this way now */
int gta2_n64_map_ok(void) { return gta2_n64_world && gta2_frame_world_flags() >= 0; }
/* before asking for the textures of new lists */
void gta2_n64_map_build(void)
{
    if (!s_map_ovl) s_map_ovl = rspq_overlay_register(&rsp_gta2map);
    s_map_n = 0;
    if (++s_map_build == 0) { memset(s_map_seen, 0, sizeof s_map_seen); s_map_build = 1; }
}
static float map_scale(float step)
{
    float scale = step * sqrtf(g_last_sx * g_last_sy) / 62.9999f;
    if (scale > 0.70f) scale = 0.70f;
    if (scale > s_near_scale) s_near_scale = scale; else if (s_near_scale <= 1.5f * scale) scale = s_near_scale;
    return scale < SCALE_MIN ? SCALE_MIN : scale;
}
/* A tile that will soon be in view. 1 = it had to be made now */
int gta2_n64_map_warm(N64Tex *t, float step)
{
    if (!t || t->w != 64 || t->h != 64) return 0;
    const int before = t->slot;
    const uint32_t ver = before >= 0 ? g_slot_ver[before] : 0;
    const int slot = tex_slot(t, map_scale(step), 0);
    return slot >= 0 && (slot != before || g_slot_ver[slot] != ver);
}
/* 1 = ready, 0 = nothing to see in it, -1 = no room */
int gta2_n64_map_tile(int tile, N64Tex *t, float step)
{
    if (s_map_seen[tile] == s_map_build) return s_map_state[tile];
    if (!t || t->w != 64 || t->h != 64 || s_map_n >= 220) return -1;
    const int slot = tex_slot(t, map_scale(step), 0);
    if (slot < 0) return -1;
    const CEnt *e = &g_c[slot];
    int u = 0;
    while (u < s_map_n && s_map_use[u].slot != slot) ++u;
    s_map_use[u].slot = (int16_t)slot; s_map_use[u].ver = g_slot_ver[slot];
    if (u == s_map_n) ++s_map_n;
    s_map_seen[tile] = s_map_build;
    if (e->empty) return s_map_state[tile] = 0;
    const uint32_t words = e->pw / 4u;
    uint32_t *p = s_mapt[tile];
    p[0] = PhysicalAddr(slot_mem(slot));
    p[1] = 0x07000000u | (uint32_t)(e->pw - 1) << 14 | (uint32_t)(e->th - 1) << 2;
    p[2] = 0xF5100000u | words << 9;
    p[3] = (uint32_t)(e->tw - 1) << 14 | (uint32_t)(e->th - 1) << 2;
    data_cache_hit_writeback(p, 16);
    s_map_slot[tile] = (int16_t)slot;
    return s_map_state[tile] = 1;
}
/* it has another picture now: to be asked for again */
void gta2_n64_map_forget(int tile) { s_map_seen[tile] = 0; }
/* once per frame: keeps the textures of the lists. 0 = one of them is no longer there, new lists are needed */
int gta2_n64_map_keep(void)
{
    for (int k = 0; k < s_map_n; ++k) {
        const int s = s_map_use[k].slot;
        if (g_slot_ver[s] != s_map_use[k].ver) return 0;
        TOUCH(s);
    }
    return 1;
}
/* o: corner of the grid on the 640x480 screen of the engine, step: size of a block there; at the top [0] and at the bottom [1] of the layer */
void gta2_n64_map_layer(int z, const float o[2][2], const float step[2], float w, int x0, int y0, int nx, int ny, const uint8_t *grey, int ambient)
{
    MapParam *p = &s_mapp[g_frames & 3u][z];
    for (int ax = 0; ax < 2; ++ax) {
        const float s = ax ? g_last_sy : g_last_sx;
        const int n = ax ? ny : nx;
        for (int lev = 0; lev < 2; ++lev) {
            /* 16.16. The first line is never more than some 31 blocks away: it all fits */
            const int32_t d = (int32_t)(step[lev] * s * 65536.0f), one = (int32_t)(s * 65536.0f);
            const float first = o[lev][ax] * s - 0.5f * s + 0.5f; /* + 0.5: to the nearest pixel */
            int32_t v = (int32_t)((first < -8000.0f ? -8000.0f : first) * 65536.0f);
            int16_t *lo = p->e[ax][lev][0], *mid = p->e[ax][lev][1], *hi = p->e[ax][lev][2];
            for (int k = 0; k <= n; ++k, v += d) {
                const int32_t c = v < -2000 * 65536 ? -2000 * 65536 : v > 2000 * 65536 ? 2000 * 65536 : v;
                lo[k] = (int16_t)(((c - one) >> 16) * 4);
                mid[k] = (int16_t)((c >> 16) * 4);
                hi[k] = (int16_t)(((c + one) >> 16) * 4);
            }
        }
    }
    s_map_amb = ambient;
    for (int k = 0; k < 4; ++k) p->colour[k] = (ambient >= 0 ? (uint32_t)ambient : (uint32_t)grey[k]) * 0x01010100u | 0xFFu;
    s_map_lit = 0;
    if (ambient >= 0) {
        for (int k = 0; k < 8; ++k) p->take[k] = (uint16_t)((uint32_t)grey[k] * grey[k] * 32767u / 65025u);
        for (int k = 0; k < 8; ++k) p->ambient[k] = (k & 3) == 3 ? 0x7FFF : (int16_t)(ambient << 7);
        uint32_t *table;
        s_map_lit = gta2_n64_lights_layer(z, x0, y0, ny, p->near_side, p->near_lid, &table);
        p->table = PhysicalAddr(table);
        p->at[0] = (int16_t)((x0 & 31) * 2); p->at[1] = (int16_t)((y0 & 31) * 2);
    } else { memset(p->near_side, 0, sizeof p->near_side); memset(p->near_lid, 0, sizeof p->near_lid); }
    p->w = (uint32_t)(65536.0f / w); p->inv_w = (uint32_t)(65536.0f * w);
    p->width = (int16_t)(SCR_W * 4.0f); p->height = (int16_t)(SCR_H * 4.0f);
    data_cache_hit_writeback(p, sizeof *p);
    s_map_cur = p;
}
static void map_run(int cmd, const uint32_t *list, int count, int flags)
{
    rspq_write(s_map_ovl, cmd, (uint32_t)(flags << 16 | count), PhysicalAddr(list), PhysicalAddr(s_map_cur), PhysicalAddr(s_mapt));
    __rdpq_autosync_use(AUTOSYNC_PIPE | AUTOSYNC_TILES | AUTOSYNC_TMEMS);
    s_up_slot = -1;
}
void gta2_n64_map_faces(const uint32_t *list, int count)
{
    if (!count) return;
    set_mode(4, 1, 0, 0);
    if (s_persp != 1) { rdpq_mode_persp(1); s_persp = 1; }
    map_run(0, list, count, 0);
}
void gta2_n64_map_ground(const uint32_t *list, int count, int grey, int see_through)
{
    if (!count) return;
    if (s_map_amb >= 0) grey = s_map_amb;
    const int flat = grey != 255 || see_through;
    set_mode(flat ? 3 : 2, see_through ? 1 : 0, 0, 0);
    if (flat) { rdpq_set_prim_color(RGBA32(grey, grey, grey, 255)); s_prim_frame = 0xFFFFFFFFu; }
    if (s_persp != 0) { rdpq_mode_persp(0); s_persp = 0; }
    map_run(1, list, count, see_through);
}
/* the ground the lights reach, which gta2_n64_map_ground leaves out. shade: 0..3 */
void gta2_n64_map_ground_lit(const uint32_t *list, int count, int shade, int see_through)
{
    if (!count || !s_map_lit) return;
    set_mode(4, 1, 0, 0);
    if (s_persp != 1) { rdpq_mode_persp(1); s_persp = 1; }
    map_run(0, list, count, 1 | see_through << 1 | shade << 2);
}

/* Three or four corners with the texture of a tile that is ready. x, y in quarters of a pixel; uv: 0..255 over the 64 texels; w, iw: 16.16, 1.0 = nearest */
void gta2_n64_map_fan(int tile, int count, const int32_t *x, const int32_t *y, const uint32_t *rgba, const uint8_t (*uv)[2], const uint32_t (*w)[2])
{
    static const uint8_t at[4] = {0, 32, 64, 32};
    const int slot = s_map_slot[tile];
    set_mode(4, 1, 0, 0);
    set_texture(slot);
    if (s_persp != 1) { rdpq_mode_persp(1); s_persp = 1; }
    __rdpq_autosync_use(AUTOSYNC_PIPE | AUTOSYNC_TILE(0) | AUTOSYNC_TMEM(0));
    const uint32_t tw = g_c[slot].tw, th = g_c[slot].th;
    for (int k = 0; k < count; ++k) {
        rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE_DATA, at[k], (uint32_t)x[k] << 16 | ((uint32_t)y[k] & 0xFFFFu), 0, rgba[k],
            (uv[k][0] * tw >> 3) << 16 | (uv[k][1] * th >> 3), w[k][0], w[k][1]);
        if (k >= 2) { PROF_COUNT(CNT_TRI); rspq_write(RDPQ_OVL_ID, RDPQ_CMD_TRIANGLE, 0xC000 | (RDPQ_CMD_TRI | 6) << 8); }
    }
}
float gta2_n64_screen_x(void) { return g_last_sx; }
void gta2_n64_screen_scale(float *s) { s[0] = g_last_sx; s[1] = g_last_sy; s[2] = SCR_W; s[3] = SCR_H; }

static int one_colour(const FCmd *cm, const FVert *verts)
{
    for (uint32_t k = 1; k < cm->count; ++k) if (verts[cm->first + k].rgba != verts[cm->first].rgba) return 0;
    return 1;
}
/* 0 = it would need triangles with both texture and shade, which cannot go in a block (see the end of draw_cmd) */
static int blockable(const FCmd *cm, const FVert *verts)
{
    return cm->texture == TEX_BOX || ((cm->colour == 1 || cm->colour == 3) && one_colour(cm, verts));
}

static void draw_cmd(const FCmd *cm, const FVert *verts, float sx, float sy, int IW, int IH)
{
    if (cm->kind == 1) { /* clear rectangle */
        int x0 = (int)(cm->rect[0] * sx), y0 = (int)(cm->rect[1] * sy);
        int x1 = (int)(cm->rect[2] * sx), y1 = (int)(cm->rect[3] * sy);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > IW) x1 = IW;
        if (y1 > IH) y1 = IH;
        if (x1 > x0 && y1 > y0) {
            rdpq_set_mode_fill(RGBA32(cm->colour & 0xFF, (cm->colour >> 8) & 0xFF, (cm->colour >> 16) & 0xFF, 255));
            rdpq_fill_rectangle(x0, y0, x1, y1);
            s_valid = 0; s_up_slot = -1; s_persp = -1; /* fill mode replaced the draw mode */
        }
        return;
    }
    if (cm->kind == 3) { blit_img(cm, sx, sy); s_valid = 0; s_up_slot = -1; s_persp = -1; return; } /* menu image */
    if (cm->kind != 0 || cm->count < 3) return;

    int slot;
    if (cm->texture >= TEX_TOKEN_BASE && cm->texture < TEX_TOKEN_BASE + CACHE_N) { /* captured at draw time */
        slot = (int)(cm->texture - TEX_TOKEN_BASE);
        if (slot >= 0) TOUCH(slot);
    } else if (cm->texture == TEX_BOX) {
        slot = -1;
    } else {
        N64Tex *tx = (N64Tex *)(uintptr_t)cm->texture;
        PROF_TIME(PROF_TEX, slot = tex_slot(tx, cmd_scale(cm, verts, tx, sx, sy), cm->blend == 2));
    }
    if (slot < 0 && cm->blend != 0 && cm->texture != TEX_BOX) return; /* no data and translucent: skip */

    /* HUD: fixed on screen, so whole pixels and rectangles (no sub-pixel positions to blur it) */
    const int hud = N64_HUD_SHARP && (cm->colour == 1 || cm->colour == 3);
    const int text = hud && slot >= 0 && g_c[slot].text; /* a letter reduced at capture: no filter */
    /* Map tiles on whole pixels too: an edge in mid-pixel can leave that pixel unpainted by both neighbours, a thin
     * black line. All of them round the same shared corners the same way, so rectangles and triangles fit together. */
    const int tile = cm->colour == 2;
    const int snap = hud || tile;
    /* type: 0 = untextured, 1 = texture x vertex colour, 2 = texture only (all vertices white and opaque) */
    int is_tex = slot >= 0 ? 1 : 0;
    if (is_tex) {
        int white = 1;
        for (uint32_t k = 0; k < cm->count && white; ++k) {
            const uint32_t d = verts[cm->first + k].rgba;
            if ((d & 0xFFFFFFu) != 0xFFFFFFu || (cm->blend == 1 && (d >> 24) != 0xFFu) || cm->blend == 2) white = 0;
        }
        if (white) is_tex = 2;
        else if (hud && one_colour(cm, verts)) is_tex = 3;
    }
    set_mode(is_tex, cm->blend, hud, text);
    if (is_tex == 3) {
        const uint32_t d = verts[cm->first].rgba;
        rdpq_set_prim_color(RGBA32(d & 0xFF, (d >> 8) & 0xFF, (d >> 16) & 0xFF, cm->blend == 0 ? 255 : cm->blend == 2 ? 191 : d >> 24));
        s_prim_frame = 0xFFFFFFFFu;
    }
    if (is_tex) set_texture(slot);
    const float ts = slot >= 0 ? (float)g_c[slot].tw : 1.0f, tt = slot >= 0 ? (float)g_c[slot].th : 1.0f;
    s_pixel = text;
    /* Menu text at half size: on whole texels the filter returns just one of every two, and thin strokes vanish. Half a texel
     * further it mixes the neighbours, so every stroke leaves a mark. */
    extern int gta2_game_in_menu(void); /* game_entry.cpp */
    const int menu_text = cm->colour == 3 && !text && gta2_game_in_menu();
    s_tex_ofs = menu_text ? 0.5f : 0.0f;
    for (uint32_t t = 0; t + 2 < cm->count; t += 3) {
        const FVert *p = &verts[cm->first + t];
        /* Not for other opaque quads: unlike map tiles, they are not on whole pixels (see 'tile') */
        if (is_tex >= 2 && (cm->blend != 0 || snap) && t + 5 < cm->count) {
            if (try_texrect(p, sx, sy, ts, tt, snap)) { t += 3; continue; } /* +3 from the for = 6 vertices */
        }
        float v[3][9];
        int bad = 0;
        float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
        float wmax = 0.0f, wmin = 1e30f;
        for (int k = 0; k < 3; ++k) {
            float x = p[k].x * sx, y = p[k].y * sy;
            if (!(x > -1500.0f && x < 1500.0f && y > -1500.0f && y < 1500.0f)) { bad = 1; break; }
            if (x < minx) minx = x;
            if (x > maxx) maxx = x;
            if (y < miny) miny = y;
            if (y > maxy) maxy = y;
            if (p[k].w > wmax) wmax = p[k].w;
            if (p[k].w < wmin) wmin = p[k].w;
        }
        if (bad || maxx < 0 || minx > SCR_W || maxy < 0 || miny > SCR_H) { continue; }
        const float wr = (wmin > 0.0f && wmax < 1e20f) ? wmax / wmin : 1.0f;
        const int persp_ok = wmin > 0.0f && wmax < 1e20f;
        for (int k = 0; k < 3; ++k) {
            const uint32_t d = p[k].rgba;
            v[k][0] = p[k].x * sx; v[k][1] = p[k].y * sy;
            if (snap) { v[k][0] = px_round(v[k][0]); v[k][1] = px_round(v[k][1]); }
            if (is_tex < 2) { /* the format without shade does not read these. A float division costs about 6 multiplications */
                v[k][2] = (float)(d & 0xFF) * COLOUR_SCALE;
                v[k][3] = (float)((d >> 8) & 0xFF) * COLOUR_SCALE;
                v[k][4] = (float)((d >> 16) & 0xFF) * COLOUR_SCALE;
                v[k][5] = (cm->blend == 0) ? 1.0f : (cm->blend == 2) ? 0.75f : (float)(d >> 24) * COLOUR_SCALE;
            } /* additive: the PC ignored alpha */
            const float iw = persp_ok ? p[k].w / wmax : 1.0f;      /* normalized: what matters is the ratio between vertices */
            const float pm = 1.0f;
            v[k][6] = p[k].u * ts * pm + s_tex_ofs; v[k][7] = p[k].v * tt * pm + s_tex_ofs; v[k][8] = iw;
        }
        if (is_tex) { /* perspective only where w really varies; with equal w the result is the same without it */
            const int want = (persp_ok && wr > 1.001f) ? 1 : 0;
            if (want != s_persp) { rdpq_mode_persp(want != 0); s_persp = want; PROF_COUNT(CNT_PERSP); }
        }

        
        PROF_COUNT(CNT_TRI);
        /* In a block, worked out by the CPU and stored whole. Left to the RSP, or with both texture and shade (see blockable), each one makes libdragon
         * double the size of the next piece of the block, which ends up taking all the memory, and when the block is used again it writes past the end
         * of the pieces it already has */
        extern void rdpq_triangle_cpu(const rdpq_trifmt_t *fmt, const float *v1, const float *v2, const float *v3);
        const rdpq_trifmt_t *fmt = is_tex >= 2 ? &kFmtTexOnly : is_tex ? &kFmtTex : &TRIFMT_SHADE;
        if (s_rec) rdpq_triangle_cpu(fmt, v[0], v[1], v[2]); else rdpq_triangle(fmt, v[0], v[1], v[2]);
    }
}

/* ---- RSP blocks for static text (briefing etc.) ----
 * frame_n64.cpp marks the commands of a phrase replayed from the cache with rect[3] = index+1 and rect[2] = stamp. The 1st time
 * the drawing is recorded in an rspq_block (and executed); in the following frames only the block runs: zero CPU work
 * per letter/upload. The block is rebuilt if the phrase, the options, the screen scale or the content of any texture slot changes. */
#define BLK_N 8
#define BLK_DEP 48
typedef struct {
    rspq_block_t *blk;
    uint32_t stamp, nruns, sxb, syb;
    int ndep;
    const N64Tex *down[BLK_DEP];
    uint16_t dslot[BLK_DEP], dgen[BLK_DEP];
} Blk;
static Blk g_blk[BLK_N];

static void run_cmds(const FCmd *cm, int n, const FVert *verts, float sx, float sy, int IW, int IH)
{
    for (int i = 0; i < n; ++i) draw_cmd(&cm[i], verts, sx, sy, IW, IH);
}

static void blk_run(const FCmd *cm, int n, const FVert *verts, float sx, float sy, int IW, int IH)
{
    const uint32_t id = (uint32_t)cm->rect[3] - 1u;
    if (id >= BLK_N || n > BLK_DEP) { run_cmds(cm, n, verts, sx, sy, IW, IH); return; }
    Blk *b = &g_blk[id];
    const uint32_t stamp = (uint32_t)cm->rect[2];
        uint32_t sxb, syb;
    memcpy(&sxb, &sx, 4);
    memcpy(&syb, &sy, 4);
    int ok = b->blk && b->stamp == stamp && b->nruns == (uint32_t)n && b->sxb == sxb && b->syb == syb;
    if (ok) {
        for (int d = 0; d < b->ndep; ++d) {
            const CEnt *e = &g_c[b->dslot[d]];
            if (e->owner != b->down[d] || e->gen != b->dgen[d]) { ok = 0; break; }
        }
    }
    if (ok) {
        for (int d = 0; d < b->ndep; ++d) TOUCH(b->dslot[d]); /* keeps the slots protected */
        rspq_block_run(b->blk);
        s_valid = 0; s_up_slot = -1; s_persp = -1;

        return;
    }
    if (b->blk) { blk_retire(b->blk); b->blk = NULL; }
    /* only records if all commands use valid texture tokens (no conversion/wait inside the block) */
    int ndep = 0;
    int dslot[BLK_DEP];
    for (int i = 0; i < n; ++i) {
        const FCmd *c = &cm[i];
        if (c->kind != 0 || c->texture < TEX_TOKEN_BASE || c->texture >= TEX_TOKEN_BASE + CACHE_N) { run_cmds(cm, n, verts, sx, sy, IW, IH); return; }
        const int sl = (int)(c->texture - TEX_TOKEN_BASE);
        if (!g_c[sl].owner || !blockable(c, verts)) { run_cmds(cm, n, verts, sx, sy, IW, IH); return; }
        int j = 0;
        while (j < ndep && dslot[j] != sl) ++j;
        if (j == ndep) dslot[ndep++] = sl;
    }
    if (!heap_has_room()) { run_cmds(cm, n, verts, sx, sy, IW, IH); return; } /* no free memory: draws directly */
    s_valid = 0; s_up_slot = -1; s_persp = -1;
    s_rec = 1;
    rspq_block_begin();
    run_cmds(cm, n, verts, sx, sy, IW, IH);
    rspq_block_t *nb = rspq_block_end();
    s_rec = 0;
    s_valid = 0; s_up_slot = -1; s_persp = -1;
    if (!nb) { return; } /* should not happen; without a block this frame goes without the text */
    b->blk = nb;
    b->stamp = stamp; b->nruns = (uint32_t)n; b->sxb = sxb; b->syb = syb; b->ndep = ndep;
    for (int d = 0; d < ndep; ++d) {
        b->dslot[d] = (uint16_t)dslot[d];
        b->down[d] = g_c[dslot[d]].owner;
        b->dgen[d] = g_c[dslot[d]].gen;
    }

    rspq_block_run(nb);
}

/* Quitting a game takes a while: its last frames, and those of the menu loading, must not replace the loading screen */
static int s_hold_until_menu;
void gta2_n64_hold_until_menu(void) { s_hold_until_menu = 1; }
void gta2_n64_release_hold(void) { s_hold_until_menu = 0; }

/* Between a menu and a game: gives back every recorded block. Each one is small, but they land all over the heap, and with the memory of the game that
 * ended cut in pieces the map of another city no longer fitted. */
void gta2_n64_level_change(void)
{
    extern void gta2_frame_release(void); /* frame_n64.cpp */
    extern void gta2_n64_map_reset(void); /* MapRenderer.cpp */
    gta2_n64_map_reset();
    rspq_wait();
    for (int i = 0; i < CACHE_N; ++i) if (g_ublk[i]) { rspq_block_free(g_ublk[i]); g_ublk[i] = NULL; g_ublk_n[i] = 0; }
    g_ublk_live = 0;
    while (g_ublk_npend > 0) rspq_block_free(g_ublk_pend[--g_ublk_npend]);
    while (g_ublk_nspare > 0) rspq_block_free(g_ublk_spare[--g_ublk_nspare]);
    while (g_blk_nold > 0) rspq_block_free(g_blk_old[--g_blk_nold]);
    for (int i = 0; i < BLK_N; ++i) if (g_blk[i].blk) { rspq_block_free(g_blk[i].blk); g_blk[i].blk = NULL; }
    s_valid = 0; s_up_slot = -1; s_persp = -1;
    gta2_frame_release();
}

/* Runs on the VI interrupt just before the flip, so the origin it reads is the framebuffer shown during the field that is ending */
static volatile uint32_t s_vblanks;
#define FB_SEEN_N 4
static struct { uint32_t origin; volatile uint32_t last; } s_fb_seen[FB_SEEN_N];
/* Finished pictures on their way to the TV. With LIMIT 30 FPS each one stays for two fields at least (PAL: one or two). The limit of libdragon only changes the picture on
 * every other field: one that was late by a moment waited for two more, and that was a hiccup. Here it only waits for the next field. */
#define SHOW_Q 4
static surface_t *s_show_q[SHOW_Q];
static volatile uint32_t s_show_in, s_show_out;
static uint32_t s_show_credit;
static void show_ready(void *fb) { s_show_q[s_show_in % SHOW_Q] = (surface_t *)fb; ++s_show_in; } /* the RDP has just finished it */
static void show_next(void)
{
    extern int gta2_n64_get_fps_limit(void); /* main_n64.c */
    /* 30 of every 60 fields, or of every 50 on a PAL console: there, two fields for each picture were only 25 FPS */
    const uint32_t hz = get_tv_type() == TV_PAL ? 50u : 60u, most = hz == 50u ? 70u : 60u;
    s_show_credit += gta2_n64_get_fps_limit() ? 30u : hz;
    if (s_show_credit > most) s_show_credit = most; /* a picture that is late does not make the next ones come sooner */
    if (s_show_credit < hz || s_show_out == s_show_in) return;
    display_show(s_show_q[s_show_out % SHOW_Q]);
    ++s_show_out;
    s_show_credit -= hz;
}
static void vblank_tick(void)
{
    show_next();
    const uint32_t line = *VI_V_CURRENT & 0x3FFu; /* in half lines; the picture starts at about 37 (NTSC) or 47 (PAL) */
    ++s_vblanks;
    const uint32_t now = line < 24u ? s_vblanks - 1u : s_vblanks; /* the flip comes right after this. In time, before the picture starts: nobody reads the old one again */
    const uint32_t origin = *VI_ORIGIN & 0xFFFFFFu;
    for (int i = 0; i < FB_SEEN_N; ++i) {
        if (s_fb_seen[i].origin == origin || s_fb_seen[i].origin == 0) { s_fb_seen[i].origin = origin; s_fb_seen[i].last = now; return; }
    }
}

/* A frame starts with a black fill. Blanking a framebuffer the flip has only just released can show as a black line across one frame,
 * so it is left alone until the next field has started, if the flip came late (interrupts held for a moment). */
static surface_t *frame_buffer_get(void)
{
    surface_t *fb;
    while (!(fb = display_try_get())) gta2_n64_audio_poll(); /* the sound goes on while there is no room for one more picture */
    const uint32_t origin = (uint32_t)PhysicalAddr(fb->buffer) & 0xFFFFFFu;
    for (int i = 0; i < FB_SEEN_N; ++i) {
        if (s_fb_seen[i].origin == origin) { while (s_vblanks == s_fb_seen[i].last) { } break; }
    }
    return fb;
}

static void frame_open(int refWidth)
{
    extern void gta2_n64_update_video_mode(void); /* main_n64.c */
    gta2_n64_update_video_mode();
    surface_t *disp;
    PROF_TIME(PROF_WAIT, disp = frame_buffer_get());
    SCR_W = (float)disp->width;
    SCR_H = (float)disp->height;
    g_last_sx = SCR_W / (float)refWidth; g_last_sy = SCR_H / 480.0f;
    rdpq_attach(disp, NULL);
    rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
    rdpq_fill_rectangle(0, 0, disp->width, disp->height);
    s_valid = 0; s_tex = -1; s_blend = -1; s_up_slot = -1; s_persp = -1;
}

/* The engine starts drawing a game frame (gbh_BeginScene) */
void gta2_n64_world_begin(void)
{
    extern int gta2_game_in_menu(void); /* game_entry.cpp */
    if (!g_active || gta2_n64_world || s_hold_until_menu || gta2_game_in_menu()) return;
    ublk_reap();
    frame_open(640);
    gta2_n64_world = 1;
}

/* What stays for the whole session goes first, at the bottom of the heap. Created later, each block lands after whatever the first menu and
 * game loaded, and when those are freed the RAM stays cut in pieces: 3.5 MB free in total, but a game could no longer be loaded. */
void gta2_n64_render_reserve(void)
{
    extern void gta2_n64_audio_reserve(void); /* audio_n64.c */
    rdpq_init();
    gta2_n64_audio_reserve();
    g_cbuf = (uint16_t *)memalign(64, SLOT_MEM);
    if (g_cbuf) { memset(g_c, 0, sizeof(g_c)); memset(g_used, 0, sizeof(g_used)); }
}

void gta2_n64_present(const void *cmds_, int cmdCount, const void *verts_, int vertCount, int refWidth)
{
    static int inited;
    if (!inited) {
        register_VI_handler(vblank_tick);
        rdpq_init();
        gta2_n64_audio_init(); /* after rdpq_init: the mixer uses the RSP queue */
        inited = 1;
        g_active = 1;
    }
#if N64_DEBUG_OVERLAY
    const uint32_t prof_present_t0 = TICKS_READ();
#endif
    ublk_reap();

    const FCmd *cmds = (const FCmd *)cmds_;
    const FVert *verts = (const FVert *)verts_;
    if (refWidth <= 0) refWidth = 640;

    PROF_TIME(PROF_AUDIO, gta2_n64_audio_poll());
#if N64_DEBUG_OVERLAY
    g_pc_no_frame = 0;
    /* to tell what a lost image was: frames not shown for having no image, game frames with almost nothing, gaps of 0.5 s or more */
    static unsigned s_dbg_empty, s_dbg_low, s_dbg_long;
    static uint32_t s_dbg_last_ms;
    {
        extern int gta2_game_in_menu(void); /* game_entry.cpp */
        const uint32_t now_ms = (uint32_t)get_ticks_ms();
        if (s_dbg_last_ms && now_ms - s_dbg_last_ms >= 500u) ++s_dbg_long;
        s_dbg_last_ms = now_ms;
        if (!gta2_game_in_menu() && cmdCount > 0 && cmdCount < 16) ++s_dbg_low;
    }
#endif
    /* the engine presents empty frames, while it starts and at other moments: they must not replace what is on screen with a black image */
    if (s_hold_until_menu) {
        extern int gta2_game_in_menu(void); /* game_entry.cpp */
        if (!gta2_game_in_menu()) return;
        s_hold_until_menu = 0;
    }
    int has_image = gta2_n64_world;
    for (int i = 0; i < cmdCount && !has_image; ++i) has_image = cmds[i].kind == 3 || (cmds[i].kind == 0 && cmds[i].count >= 3 && cmds[i].texture != 0);
    if (!has_image) {
#if N64_DEBUG_OVERLAY
        ++s_dbg_empty;
#endif
        return;
    }
    if (!gta2_n64_world) frame_open(refWidth);
    gta2_n64_world = 0;
    const int IW = (int)SCR_W, IH = (int)SCR_H;
    const float sx = g_last_sx, sy = g_last_sy;

    for (int c = 0; c < cmdCount; ) {
        const FCmd *cm = &cmds[c];
        if (cm->kind == 0 && cm->rect[3] != 0) { /* marked static text: tries the RSP block */
            int n = 1;
            while (c + n < cmdCount && cmds[c + n].kind == 0 && cmds[c + n].rect[3] == cm->rect[3] && cmds[c + n].rect[2] == cm->rect[2]) ++n;
            blk_run(cm, n, verts, sx, sy, IW, IH);
            c += n;
            continue;
        }
        draw_cmd(cm, verts, sx, sy, IW, IH);
        ++c;
    }

#if N64_DEBUG_OVERLAY
    {
        const uint32_t prof_overlay_t0 = TICKS_READ();
        extern int gta2_n64_debug_font(void); /* intro_n64.c */
        extern int gta2_n64_get_mode(void); /* Camera.cpp */
        extern void gta2_cars_status(int *total, int *visible, int *physics, int *idle); /* Car_BC.cpp */
        int carsTotal, carsVisible, carsPhysics, carsIdle;
        gta2_cars_status(&carsTotal, &carsVisible, &carsPhysics, &carsIdle);
        static long s_free_kb, s_heap_kb, s_big_kb; /* mallinfo walks the heap: not every frame, it would count as drawing */
        if ((g_frames % PROF_FRAMES) == 0) {
            const struct mallinfo mi = mallinfo();
            s_heap_kb = mi.fordblks / 1024;
            s_free_kb = ((long)(__heap_top - (char *)sbrk(0)) + mi.fordblks) / 1024;
            /* the largest block that can be had right now: what decides if a big allocation fails, however much RAM is free in pieces.
             * By bisection, to 4 KB. volatile: otherwise the compiler removes the test, see ensureRoom in frame_n64.cpp */
            long lo = 0, hi = s_free_kb + 4;
            while (hi - lo > 4) {
                const long mid = (lo + hi) / 2;
                void *volatile probe = malloc((size_t)mid * 1024);
                if (probe) { free(probe); lo = mid; } else hi = mid;
            }
            s_big_kb = lo;
        }
        rdpq_set_mode_standard();
        extern void gta2_ramfs_status(int *flash, int *files, int *dirty, int *stored, int *failed, unsigned *lastSize, unsigned *lastPacked, unsigned *used); /* ramfs_n64.cpp */
        extern void gta2_n64_audio_status(unsigned *clip, unsigned *click, unsigned *rom, unsigned *late); /* audio_n64.c */
        extern uint32_t gta2_frame_dropped(void); /* frame_n64.cpp */
        unsigned sndClip, sndClick, sndRom, sndLate;
        gta2_n64_audio_status(&sndClip, &sndClick, &sndRom, &sndLate);
        extern void gta2_peds_status(int *walkers, int *limit, int *onScreen); /* Char_Pool.cpp */
        extern int gta2_n64_get_population(void), gta2_n64_get_traffic(void), gta2_n64_get_lights(void); /* Char_Pool.cpp, gbh_n64.cpp */
        int pedWalkers, pedLimit, pedOnScreen;
        gta2_peds_status(&pedWalkers, &pedLimit, &pedOnScreen);
        int flash, files, dirty, stored, failed;
        unsigned lastSize, lastPacked, used;
        gta2_ramfs_status(&flash, &files, &dirty, &stored, &failed, &lastSize, &lastPacked, &used);
        rdpq_text_printf(NULL, gta2_n64_debug_font(), 24, 48, "%.1f FPS\nRAM free %ldK\n in heap %ldK\n big %ldK\n cmds %d\npeds %d/%d scr %d\nsnd c%u k%u r%u l%u\nskip %u low %u long %u\ndrop %lu\nms L%u B%u R%u W%u A%u\nmax L%u B%u R%u W%u A%u\nL P%u H%u C%u O%u M%u S%u\nR tri%u rec%u up%u cv%u md%u pr%u\nC n%d v%d f%d i%d up%u gen%u\nB sp%u hu%u cap%u li%u\n%s %s P%c C%c",
                         display_get_fps(), s_free_kb, s_heap_kb, s_big_kb, cmdCount,
                         pedWalkers, pedLimit, pedOnScreen, sndClip, sndClick, sndRom, sndLate, s_dbg_empty, s_dbg_low, s_dbg_long, (unsigned long)gta2_frame_dropped(),
                         prof_ms(g_prof_avg[PROF_LOGIC], 0), prof_ms(g_prof_avg[PROF_DRAW], g_prof_avg[PROF_PRESENT]), prof_ms(g_prof_avg[PROF_PRESENT], g_prof_avg[PROF_WAIT] + g_prof_avg[PROF_AUDIO] + g_prof_avg[PROF_OVERLAY]), prof_ms(g_prof_avg[PROF_WAIT], 0), prof_ms(g_prof_avg[PROF_AUDIO], 0),
                         prof_ms(g_prof_max[PROF_LOGIC], 0), prof_ms(g_prof_max[PROF_DRAW], g_prof_max[PROF_PRESENT]), prof_ms(g_prof_max[PROF_PRESENT], g_prof_max[PROF_WAIT] + g_prof_max[PROF_AUDIO] + g_prof_max[PROF_OVERLAY]), prof_ms(g_prof_max[PROF_WAIT], 0), prof_ms(g_prof_max[PROF_AUDIO], 0),
                         prof_ms(g_prof_avg[PROF_PLAYERS], 0), prof_ms(g_prof_avg[PROF_PEDS], 0), prof_ms(g_prof_avg[PROF_CARS], 0), prof_ms(g_prof_avg[PROF_OBJECTS], 0), prof_ms(g_prof_avg[PROF_SCRIPTS], 0), prof_ms(g_prof_avg[PROF_SOUND], 0),
                         (unsigned)g_cnt_avg[CNT_TRI], (unsigned)g_cnt_avg[CNT_RECT], (unsigned)g_cnt_avg[CNT_UPLOAD], (unsigned)g_cnt_avg[CNT_CONV], (unsigned)g_cnt_avg[CNT_MODE], (unsigned)g_cnt_avg[CNT_PERSP],
                         carsTotal, carsVisible, carsPhysics, carsIdle, prof_ms(g_prof_avg[PROF_CAR_POOL], 0), prof_ms(g_prof_avg[PROF_TRAFFIC], 0),
                         prof_ms(g_prof_avg[PROF_SPRITES], 0), prof_ms(g_prof_avg[PROF_HUD], 0), prof_ms(g_prof_avg[PROF_CAPTURE], 0), prof_ms(g_prof_avg[PROF_LIGHTS], 0),
                         gta2_n64_get_mode() ? "QUALITY" : "PERFORMANCE", gta2_n64_get_lights() ? "DUSK" : "NOON",
                         "LMHP"[gta2_n64_get_population()], "LMHP"[gta2_n64_get_traffic()]);
        pc_report();
        rdpq_text_print(NULL, gta2_n64_debug_font(), 200, 48, g_pc_text);
        gta2_prof_add(PROF_OVERLAY, prof_overlay_t0);
    }
#endif
#ifdef N64_FB_DUMP
    {   /* test builds only: every N64_FB_DUMP frames, the picture (every other column, 320x240 RGBA16 in hex) on the debug log */
        static unsigned dumpN, dumpShot;
        const surface_t *fb = rdpq_get_attached();
        if (fb && ++dumpN % N64_FB_DUMP == 0 && dumpShot < 60)
        {
            static const char hx[] = "0123456789abcdef";
            static char line[24 + 320 * 4 + 2];
            rspq_wait();
            const int step = fb->width >= 640 ? 2 : 1, h = fb->height < 240 ? fb->height : 240;
            debugf("[fbdump] id=%u frame=%u w=%d h=%d\n", dumpShot, dumpN, fb->width, fb->height);
            for (int y = 0; y < h; y++)
            {
                int o = snprintf(line, sizeof line, "[fb%u] %03d ", dumpShot + 100, y);
                const volatile uint16_t *row = (const volatile uint16_t *)UncachedAddr((uint8_t *)fb->buffer + y * fb->stride);
                for (int x = 0; x < 320; x++) { const uint16_t v = row[x * step]; line[o++] = hx[v >> 12]; line[o++] = hx[(v >> 8) & 15]; line[o++] = hx[(v >> 4) & 15]; line[o++] = hx[v & 15]; }
                line[o++] = '\n'; line[o] = 0;
                debugf("%s", line);
            }
            dumpShot++;
        }
    }
#endif
    surface_t *done = (surface_t *)rdpq_get_attached();
    PROF_TIME(PROF_WAIT, rdpq_detach_cb(show_ready, done));
    ++g_frames;
#ifdef N64_MEMLOG
    { static unsigned peak; unsigned n = 0, cur = 0, wasted = 0; for (int i = 0; i < CACHE_N; ++i) { if (g_c[i].used && g_frames - g_c[i].used < CACHE_GUARD) { ++n; wasted += 4096 - (unsigned)g_c[i].pw * g_c[i].th * 2; } if (g_c[i].used) ++cur; }
      if (n > peak) { peak = n; }
      if ((g_frames % 120) == 0) { unsigned nb = 0; for (int i = 0; i < CACHE_N; ++i) if (g_ublk[i]) ++nb; debugf("[tcache] inuse=%u peak=%u everused=%u wasted=%uKB ublk=%u live=%d headroom=%ldKB\n", n, peak, cur, wasted / 1024, nb, g_ublk_live, (long)(__heap_top - (char *)sbrk(0)) / 1024); } }
#endif
    PROF_TIME(PROF_AUDIO, gta2_n64_audio_poll());
#if N64_DEBUG_OVERLAY
    gta2_prof_add(PROF_PRESENT, prof_present_t0);
    prof_frame_end();
#endif
}

