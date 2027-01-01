/*
 * ps3recomp - the register-file draw engine's D3D12 backend (Windows)
 *
 * rsx_draw_engine.c (libs/video/rsx_draw_engine.h) decodes the NV4097
 * register file and drives a backend through rsx_draw_backend: resources by
 * handle, pipelines from the decompilers' HLSL plus render state, and one
 * record per draw or clear. This file is that interface over Direct3D 12,
 * written against rsx_metal_backend.m's s_engine_backend, whose record
 * stream and object tables it mirrors so the two can be read side by side.
 *
 * Shape:
 *   - bind_* calls accumulate into s_pending; draw/clear/snapshot calls
 *     append an EngRecord. Nothing touches a command list until a submit.
 *   - Vertices, indices and constants are copied into one UPLOAD-heap arena
 *     per submit (the "stage"); texture rows go through the same arena and a
 *     copy record ordered with the draws.
 *   - A submit opens a command list on one of ENG_FRAMES allocator slots,
 *     walks the records emitting barriers from per-object state tracking,
 *     resolves the occlusion queries and signals a fence. Each slot owns a
 *     region of the shader-visible SRV heap and a sampler heap of its own,
 *     so a slot is reused only once its fence has passed.
 *   - A windowed present keeps at most ENG_INFLIGHT submits queued; every
 *     other submit (query fence, guest reference, headless) waits.
 *
 * Handles are 1-based indices into one object table (textures, colour and
 * depth targets, snapshots and views alike), because the engine binds all of
 * them through bind_textures. Pipelines have their own table.
 *
 * PS3RECOMP_D3D12_HEADLESS=1 renders without a window (tools/rsx_replay);
 * PS3RECOMP_RSX_ENGINE=vtable keeps the old rsx_state path in
 * rsx_d3d12_backend.c instead of this one.
 */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <io.h>
#include <direct.h>

#include "rsx_draw_engine.h"
#include "rsx_fp_decompiler.h"
#include "rsx_texture_layout.h"
#include "rsx_d3d12_engine.h"
#include "rsx_host_mouse.h"
#include "rsx_present_pace.h"
#include "rsx_hdr_display.h"
#include "rsx_dlss.h"
#include "rsx_d3d12_fence_wait.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "synchronization.lib")

/* COM through C: obj->lpVtbl->Method(obj, ...). */
#define CALL(o, m, ...) ((o)->lpVtbl->m((o), __VA_ARGS__))
#define CALL0(o, m)     ((o)->lpVtbl->m((o)))
#define RELEASE(p)      do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

#define ENG_MAX_OBJECTS   (8192 + 2 * RSX_DRAW_ENGINE_TEXTURE_CACHE)   /* the textures, as many retired ones, the targets and snapshots */
#define ENG_HELPER_CONSTANTS 8   /* the helper passes' root constants (b0) */
#define ENG_MAX_PIPES     16384       /* never evicted: every render state of a long session */
#define ENG_MAX_RECORDS   8192
#define ENG_MAX_VIEWS     4096        /* about two for each target the draw engine keeps */
#define ENG_MAX_BLOBS     16384
#define ENG_MAX_SAMPLERS  256
#define ENG_MAX_BUFS      16384
/* Where a reservation in the stage starts. Texture uploads are copied out of
 * the stage with CopyTextureRegion, whose placed footprint has to start on
 * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT (512) -- constant buffers need only
 * 256. A device that reports UnrestrictedBufferTextureCopyPitchSupported
 * (Windows 11's runtime with a current driver) takes any offset, so 256 went
 * unnoticed there; on Windows 10 the copy made the whole command list fail
 * to close (E_INVALIDARG), and the engine stopped drawing for the rest of
 * the session on the first loading screen. */
#define ENG_ALIGN         512u
#define ENG_STAGE_MAX     (384u << 20)
#define ENG_STAGE_CHUNK   (16u << 20)
#define ENG_FRAMES        4           /* allocator slots */
#define ENG_INFLIGHT      2           /* windowed presents queued at most */
#define ENG_SRV_PER_SLOT  16384u      /* shader-visible SRV descriptors per slot */
#define ENG_SMP_PER_SLOT  2048u       /* the D3D12 sampler-heap maximum */
#define ENG_SRV_TABLE     (RSX_BE_MAX_TEXTURES + RSX_BE_MAX_VERTEX_TEXTURES) /* 20 */
#define ENG_QUERIES_PER_SLOT 16384u
#define ENG_VIS_SLOTS     16384u
#define ENG_MAX_REPORTS   4096
#define ENG_SRV_NULL      ENG_MAX_OBJECTS   /* CPU SRV heap slot for the null texture */
#define ENG_DEPTH_FMT     DXGI_FORMAT_D32_FLOAT_S8X24_UINT
#define ENG_DEPTH_RES_FMT DXGI_FORMAT_R32G8X24_TYPELESS
#define ENG_DEPTH_SRV_FMT DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
#define ENG_SHADER_READ   (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)

typedef enum { OBJ_NONE = 0, OBJ_TEXTURE, OBJ_COLOR, OBJ_DEPTH, OBJ_SNAPSHOT, OBJ_VIEW } EngObjKind;

typedef struct {
    ID3D12Resource* res;        /* NULL for a view: see alias            */
    EngObjKind kind;
    u32 alias;                  /* OBJ_VIEW: the surface handle it views */
    u32 view_link;              /* surface: first view handle; view: next sibling */
    u32 snap;                   /* OBJ_COLOR: colour snapshot handle (eng_color_snapshot) */
    u32 view_remap, view_format;
    DXGI_FORMAT fmt;
    u32 w, h, mips, faces;      /* host pixels                           */
    u32 gw, gh;                 /* guest pixels; w,h = gw,gh * the scale  */
    int shadow;                 /* made for a depth-only pass: the shadow scale */
    int chain_ext;              /* eng_surface_chain extended mips down to 1x1 */
    D3D12_RESOURCE_STATES state;
    int has_rtv, has_dsv;       /* RTV/DSV written at slot handle-1      */
    int retired;
    u32 heap;                   /* a placed texture: its heap + 1, and    */
    u64 heap_off, heap_size;    /* its range there (see the texture heaps) */
    /* MSAA (see eng_ms_*): the multisampled twin a 3D pass draws into, made
     * at the pass's first use; `res` stays the single-sampled one that every
     * read uses. ms_dirty: the twin has draws `res` lacks, in host pixels
     * [ms_x0,ms_x1) x [ms_y0,ms_y1). ms_stale: `res` was written another
     * way (a pass without depth, an upload), so the twin is refreshed from
     * it (a depth twin: cleared) before its next pass. */
    ID3D12Resource* ms;
    D3D12_RESOURCE_STATES ms_state;
    int ms_dirty, ms_stale;
    int ms_znewer;              /* a depth twin has passes `res` lacks */
    u32 zc_flags; float zc_depth; u8 zc_stencil;   /* a clear `res` has not had yet (eng_ms_clear_due) */
    u32 ms_x0, ms_y0, ms_x1, ms_y1;
} EngObj;

/* ---- internal resolution --------------------------------------------------
 *
 * RSX_SCALE=<factor> (1 = the title's own 1280x720; 2 = 2560x1440; 3 = 4K).
 * Render targets, depth targets and their snapshots are created `factor`
 * times the size the guest asked for; viewports, scissors and clear
 * rectangles are scaled to match; everything a shader samples is addressed
 * in normalised coordinates and needs nothing. What crosses back into the
 * guest's world is scaled down: a readback is resampled to the guest size,
 * an occlusion count is divided by factor^2, and a fragment program's WPOS
 * is divided back to guest pixels (a title computes screen UVs from it).
 * Guest textures (uploaded pixels) are never scaled.
 *
 * RSX_DISPLAY=windowed|borderless|fullscreen: a bordered window of
 * RSX_WINDOW=<w>x<h> (default 1280x720); a borderless window the size of
 * the primary display; or exclusive full screen at the display's current
 * mode. (RSX_FULLSCREEN=1 is the old spelling of borderless.) The present blit resamples the surface to
 * the window whatever the two sizes are.
 *
 * RSX_SCALE_MIN=<n> (default 64): a target smaller than n in either
 * dimension stays at the guest size. Drakengard 3 builds its 256x16
 * colour-grading table in a render target, texel by texel from WPOS; scaled,
 * the table came out wrong (its whites 75% grey) and tone mapping then put
 * olive blotches on dark surfaces. So the scale is per target, and so is
 * everything that follows from it, from the target a pass draws into:
 * viewports, scissors and clear rectangles (recorded in guest pixels, scaled
 * at encoding), occlusion counts, depth-snapshot sizes, and WPOS, whose
 * divisor comes with each draw's constants (eng_fp_blob). */
static float s_scale = 1.0f;
static u32 s_scale_min = 64;
/* RSX_SCALE_SQUARE: square power-of-two scene targets up to this size keep the
 * title's (0, the default: they scale). Such a target is rarely a view of the
 * scene; it is a texture the title computes -- waves, normals, a lookup table --
 * for a sampler, and often with every one of its levels, of which the small
 * ones are under RSX_SCALE_MIN and would no longer be half of the next. */
static u32 s_scale_square = 0;
extern volatile int g_rsx_display_reload;   /* rsx_draw_engine.c */
static u32 s_win_w, s_win_h;                 /* the window and swap chain */
typedef enum { DISP_WINDOWED = 0, DISP_BORDERLESS, DISP_FULLSCREEN } EngDisplayMode;
static EngDisplayMode s_display = DISP_WINDOWED;
static u32 sc_dimf(u32 v, float f) { u32 r = (u32)((float)v * f + 0.5f); return v && !r ? 1u : r; }
static u32 sc_posf(u32 v, float f) { return (u32)((float)v * f + 0.5f); }
static u32 sc_dim(u32 v) { return sc_dimf(v, s_scale); }
/* [x, x+w) in guest pixels -> host pixels, as the two ends rounded, so
 * neighbouring rectangles still meet. */
static void sc_rectf(u32* x, u32* y, u32* w, u32* h, float f)
{
    const u32 x0 = sc_posf(*x, f), y0 = sc_posf(*y, f), x1 = sc_posf(*x + *w, f), y1 = sc_posf(*y + *h, f);
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0;
}
/* Shadow maps (RSX_SHADOW_QUALITY / RSX_SHADOW_SCALE, rsx_fp_decompiler.h):
 * the targets of a depth-only pass -- the draw engine says which through
 * target_class before it creates one -- take a scale of their own, so the
 * shadow map can be finer than the scene. A PhyreEngine title's 1024x1024 map is
 * 2048 at RSX_SCALE=2 and 4096 at high (that title's default). Everything that
 * follows from a target's scale (viewports, scissors, clear rectangles,
 * depth snapshots) uses the target's own factor (eng_obj_fx). Not covered:
 * a depth-only pass whose fragment program reads WPOS (it gets the
 * undivided build) and an occlusion count from one (divided by RSX_SCALE
 * squared). */
static int s_next_shadow;                    /* target_class: the next target's class */
static float eng_class_fx(int shadow)
{
    if (!shadow) return s_scale;
    float m = 0.0f; int absolute = 0;
    rsx_shadow_quality(NULL, &m, &absolute);
    if (m == 0.0f) return s_scale;
    return absolute ? m : (m > s_scale ? m : s_scale);
}
/* The scale a new target of this guest size and class is made at; 1 = the
 * guest size. A target smaller than RSX_SCALE_MIN stays unscaled; a shadow
 * target is kept within 8192 host pixels (its depth format is 8 bytes a
 * pixel: 5120x4096 is 160 MB). */
static float eng_target_fx(u32 w, u32 h, int shadow)
{
    if (w < s_scale_min || h < s_scale_min) return 1.0f;
    if (!shadow && w == h && w <= s_scale_square && !(w & (w - 1u))) return 1.0f;
    float f = eng_class_fx(shadow);
    const u32 m = w > h ? w : h;
    if (shadow && (float)m * f > 8192.0f) f = 8192.0f / (float)m;
    return f;
}
/* Whether a scene target of this guest size is created at the internal resolution. */
static int eng_scales(u32 w, u32 h) { return eng_target_fx(w, h, 0) != 1.0f; }
static void eng_target_class(void* user, u32 depth_only) { (void)user; s_next_shadow = depth_only ? 1 : 0; }
static void eng_read_scale(void)
{
    const char* m = getenv("RSX_SCALE_MIN");
    if (m && *m) s_scale_min = (u32)atoi(m);
    m = getenv("RSX_SCALE_SQUARE");
    if (m && *m) s_scale_square = (u32)atoi(m);
    const char* e = getenv("RSX_SCALE");
    s_scale = 1.0f;
    if (e && *e) {
        const float f = (float)atof(e);
        if (f >= 0.5f && f <= 8.0f) s_scale = f;
        else fprintf(stderr, "[RSX d3d12] RSX_SCALE=%s ignored (0.5 to 8)\n", e);
    }
}

typedef struct EngCopyPso {
    int cls;
    DXGI_FORMAT fmt;
    ID3D12PipelineState* pso;   /* NULL for a failed build */
    struct EngCopyPso* next;
} EngCopyPso;

static void eng_copy_clear(EngCopyPso** head)
{
    while (*head) {
        EngCopyPso* entry = *head;
        *head = entry->next;
        RELEASE(entry->pso);
        free(entry);
    }
}

typedef struct {
    ID3DBlob* vs; ID3DBlob* ps;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;   /* everything but the topology class */
    D3D12_INPUT_ELEMENT_DESC il[RSX_DSP_NUM_VERTEX_ATTR];
    ID3D12PipelineState* pso[3];               /* by topology class: point, line, triangle */
    int failed[3];
    int live;
    /* A fragment program that reads WPOS and has no constant block to take
     * the divisor from (eng_fp_blob): its text as given (WPOS not divided),
     * and that build's states, for passes into a target kept at the guest
     * size at RSX_SCALE != 1. NULL otherwise. */
    char* ps_plain;
    ID3DBlob* ps1;
    ID3D12PipelineState* pso1[3];
    int failed1[3];
    u32 vs_blocks;   /* the vertex constants its vertex program reads (eng_vs_blocks) */
    /* Snapshot copies by topology and format, from the resolved surface
     * or its multisampled twin. Keep earlier formats alive for queued lists. */
    EngCopyPso* copies[2];
    /* The MSAA build (s_ms_n samples), for passes into MSAA twins. */
    ID3D12PipelineState* psoms[3];
    int failedms[3];
    /* A fragment program whose text names rsx_hdr_plane writes the HDR
     * highlight plane at SV_TARGET1 (eng_hdr_plane_*): the build with that
     * second target, for a pass into one target while HDR is on. */
    int hdr_plane;
    ID3D12PipelineState* psoh[3];
    int failedh[3];
    /* The object-motion draw (rsx_dlss.cpp): this VS, the motion pixel shader, depth EQUAL, into R16G16_FLOAT. */
    ID3D12PipelineState* mv_pso[3];
    int mv_failed[3];
} EngPipeline;
static const char kSnapCopyHLSL[] =
    "Texture2D rsx_tex[16] : register(t0);\n"
    "struct PSInput { float4 position : SV_POSITION; };\n"
    "float4 main(PSInput input) : SV_Target0 { return rsx_tex[0].Load(int3((int2)input.position.xy, 0)); }\n";
static ID3DBlob* s_snap_copy_ps;
/* The same from a multisampled twin, the samples averaged: what a resolve
 * of the pixel would give. Built for the sample count in use (eng_ms_apply). */
static const char kSnapCopyMsHLSL[] =
    "Texture2DMS<float4, %u> rsx_tex_ms : register(t0);\n"
    "struct PSInput { float4 position : SV_POSITION; };\n"
    "float4 main(PSInput input) : SV_Target0 {\n"
    "  int2 p = (int2)input.position.xy; float4 c = 0;\n"
    "  [unroll] for (int s = 0; s < %u; s++) c += rsx_tex_ms.Load(p, s);\n"
    "  return c / %u; }\n";
static ID3DBlob* s_snap_copy_ms_ps;
/* RSX_MS_TWIN=0 (read on first use; the host A/B, DOD3_AB=mstwin, flips it):
 * snapshots resolve the whole twin first and passes without a real depth
 * target draw single-sampled, as before. */
int g_rsx_ms_twin = -1;
static u64 s_snap_incr_n, s_snap_full_n, s_snap_copy_draws;   /* RSX_GPU_TIME */
int g_rsx_snap_incr = -1;   /* RSX_SNAP_INCR (see eng_encode_records) */


typedef struct { u64 key; ID3DBlob* blob; int loading; CONDITION_VARIABLE ready; } EngBlob;
typedef struct { u64 key; } EngSampler;   /* the descriptor lives at CPU sampler slot i+1 */

typedef enum {
    ENG_REC_DRAW, ENG_REC_CLEAR_COLOR, ENG_REC_CLEAR_DS, ENG_REC_DEPTH_RESOLVE,
    ENG_REC_COLOR_COPY, ENG_REC_CLEAR_DS_RECT, ENG_REC_UPLOAD, ENG_REC_LEVEL_COPY,
    ENG_REC_MIP_TAIL
} EngRecKind;

typedef struct {
    EngRecKind kind;
    u32 rt[RSX_BE_MAX_COLOR_TARGETS];
    u32 nrt;
    u32 depth;
    u32 pipeline;
    rsx_topology topology;
    u32 vb_off, stride, vertex_count;
    u32 ib_off, index_count;
    u32 vs_cb_off, vs_cb_bytes;
    u32 ps_cb_off, ps_cb_bytes;
    /* Only draws bind textures. The other commands use that space for
     * their payload, keeping it out of the pending-state copy per draw. */
    union {
        struct {
            u32 tex[RSX_BE_MAX_TEXTURES];
            u32 vtex[RSX_BE_MAX_VERTEX_TEXTURES];
            int16_t samp[ENG_SRV_TABLE];    /* fragment, then vertex, in table order */
        };
        struct {
            float clear_rgba[4];
            u32   clear_flags;
            float clear_depth;
            u8    clear_stencil;
            u32   clear_rect[4];
            u32   resolve_dst, resolve_packed;
            /* ENG_REC_UPLOAD footprint. ENG_REC_LEVEL_COPY also uses up_sub. */
            u32   up_off, up_sub, up_w, up_h, up_pitch, up_z;
        };
    };
    float vp[4];
    u32   sc[4];
    u32   stencil_ref;
    float blend_color[4];   /* what the CONSTANT_* blend factors multiply by (eng_set_blend_color) */
    INT   depth_bias;    /* polygon offset (eng_set_depth_bias), in D3D12 units */
    float depth_slope;
    u32   vis;
    u32   vbuf;
    u32   draw_cls;      /* RSX_BE_DRAW_* (eng_draw_class): MSAA twins only for ordinary 3D draws */
    /* DLSS / FSR object motion (rsx_dlss.cpp): a second draw into the motion target, its pixel constants here */
    u32   mv_cb_off;
    u8    mv;
} EngRecord;
_Static_assert(ENG_MAX_SAMPLERS - 1 <= INT16_MAX, "sampler slot must fit with -1 reserved");

/* One UPLOAD-heap chunk, mapped for its whole life. What a submit stages is
 * a chain of them (see staging). */
typedef struct {
    ID3D12Resource* res;
    u8* mapped;
    D3D12_GPU_VIRTUAL_ADDRESS va;
    u32 cap;
    u32 base, used;   /* in a chain: where it starts in the records' offsets, and its fill */
    u64 fence;        /* the submit that last used it */
    u32 seq;          /* and that submit's number */
    int in_use;       /* 1: handed to a submit that may still be running; 2: in the chain being built */
} EngStage;
#define ENG_STAGE_POOL 64
#define ENG_STAGE_KEEP 8      /* chunks kept however long they go unused */
#define ENG_STAGE_IDLE 600u   /* submits a chunk beyond those is kept unused */


typedef struct { u32 slot, index; } EngVisReport;

/* A submit the GPU may still be running. */
typedef struct {
    u64 fence;
    u32 q_slot, q_count;             /* its queries, in allocator slot q_slot's region */
    u32* q_vis;                      /* vis counter per query */
    EngVisReport* reports; u32 n_reports;
    int live;
} EngSubmit;
#define ENG_MAX_SUBMITS 16

/* ---- state ---------------------------------------------------------------- */

static int s_active, s_headless, s_ready;
static HWND s_hwnd; static int s_window_closed;
/* Exclusive full screen is dropped by DXGI when the window loses focus and
 * does not come back on its own: set by WM_ACTIVATEAPP, acted on before the
 * next present (SetFullscreenState and the ResizeBuffers it requires must
 * not run inside the message handler). */
static int s_fs_restore;
static u32 s_width, s_height;
static ID3D12Device* s_dev;
static ID3D12CommandQueue* s_queue;
static IDXGISwapChain3* s_swap;
static ID3D12Resource* s_backbuf[3];
static ID3D12DescriptorHeap* s_backbuf_rtv_heap;
static ID3D12Resource* s_offscreen;              /* headless present target */
static ID3D12Fence* s_fence; static HANDLE s_fence_event; static u64 s_fence_value;
static ID3D12CommandAllocator* s_alloc[ENG_FRAMES]; static u64 s_alloc_fence[ENG_FRAMES];
static ID3D12GraphicsCommandList* s_list; static int s_list_open; static u32 s_slot;
static ID3D12CommandAllocator* s_calloc[ENG_FRAMES]; static u64 s_calloc_fence[ENG_FRAMES];   /* eng_copy_list */
static ID3D12GraphicsCommandList* s_clist;
static ID3D12DescriptorHeap* s_srv_cpu;          /* ENG_MAX_OBJECTS + 1 */
static ID3D12DescriptorHeap* s_rtv_cpu;
static ID3D12DescriptorHeap* s_dsv_cpu;
static ID3D12DescriptorHeap* s_smp_cpu;          /* ENG_MAX_SAMPLERS + 1 */
static ID3D12DescriptorHeap* s_srv_gpu;          /* ENG_FRAMES * ENG_SRV_PER_SLOT */
static ID3D12DescriptorHeap* s_smp_gpu[ENG_FRAMES];
static u32 s_srv_step, s_rtv_step, s_dsv_step, s_smp_step;
static u32 s_srv_used, s_smp_used;               /* within the current slot's region */
static ID3D12QueryHeap* s_qheap; static ID3D12Resource* s_qread; static u32 s_q_used;
/* RSX_GPU_TIME=1: a timestamp at the start and end of every command list.
 * Every 5 s: submits a second, the GPU's busy time, the mean GPU time of a
 * submit the walker waits on and of one it does not, and how long a list sat
 * in the queue before the GPU started it -- is a synchronous wait GPU work,
 * or latency? */
static ID3D12QueryHeap* s_tsheap; static ID3D12Resource* s_tsread; static u64 s_ts_freq;
static struct { u64 fence; int kind; LARGE_INTEGER cpu_exec; u32 tr; } s_ts_slot[ENG_FRAMES];
static int s_submit_kind;   /* 0 present / other, 1 waited on */
static u64 s_gt_draws, s_gt_bar_calls, s_gt_bars, s_gt_pso, s_gt_queries, s_gt_copies;

/* RSX_GPU_TIME=2: also a timestamp wherever the recorded work changes target
 * (a "pass": the draws into one set of targets, a clear, a copy, a depth
 * resolve, the uploads), and every 5 s the passes that took the most GPU
 * time, by kind, target size and format. Where the GPU time of a frame goes
 * at 4K, which scales differently from the walker's. */
#define ENG_PASS_MAX 1024u
typedef struct { u8 kind; u8 nrt; u16 w, h; u32 fmt; u32 draws; } EngPassDesc;
static EngPassDesc s_pass[ENG_FRAMES][ENG_PASS_MAX]; static u32 s_pass_n[ENG_FRAMES];
static ID3D12QueryHeap* s_pheap; static ID3D12Resource* s_pread;
static ID3D12RootSignature* s_rootsig;
static ID3D12RootSignature* s_helper_rootsig;
static ID3D12PipelineState* s_blit_pso, *s_depth_pso, *s_depth_pack_pso;
static ID3D12PipelineState* s_depth_ms_pso, *s_depth_pack_ms_pso;   /* MSAA depth reads */
static ID3DBlob* s_helper_vs_blob; static ID3DBlob* s_helper_blit_blob; static ID3DBlob* s_helper_mip_blob; /* kept: MSAA refresh & mip-tail pipelines */
static ID3D12PipelineState* s_zcopy_ms_pso;   /* MSAA depth twin -> its single-sampled target */
static ID3D12PipelineState* s_present_pso, *s_fxaa_pso;   /* rsx_present_passes.h */
static ID3D12PipelineState* s_sharpen_pso;
int g_rsx_sharpness;   /* 0..100, optional SDR present filter */
static ID3D12PipelineState* s_present_hdr_pso;   /* kPresentHdrHLSL: into an scRGB back buffer (RSX_HDR) */
static ID3D12PipelineState* s_overlay_hdr_pso;   /* kOverlayHdrHLSL: the host overlay over it (eng_overlay_draw) */
int rsx_aa_mode(void);                                    /* rsx_draw_engine.c */
static ID3D12Resource* s_null_tex;
static SRWLOCK s_pipe_lock = SRWLOCK_INIT;
static int s_vsync = 1;
/* Windowed and borderless presents go through the compositor, which holds a
 * flip-model swap chain to the display's refresh even at sync interval 0
 * unless the chain allows tearing. With vsync off and the system supporting
 * it (DXGI_FEATURE_PRESENT_ALLOW_TEARING), the chain is created with the
 * flag and presents carry it, so the frame rate is not capped at the
 * refresh. Exclusive full screen does not need it. */
static int s_tearing = 0;
/* RSX_PRESENT_SKIP=1: never wait for the display longer than it can take. The
 * compositor needs the GPU too; when another program keeps it busy, a present
 * can block for tens of milliseconds although the frame itself takes two, and
 * the walker, the game and its clock all wait with it. The swap chain then
 * tells when it can take a frame (its latency object, s_lat_frames deep), and
 * a frame that finds it full is rendered but not shown. Not in exclusive full
 * screen, which has no compositor.
 *
 * One frame deep with vsync: a second one waiting is a refresh more between
 * the player's hand and the picture. Two where nothing waits for a turn, so
 * that a frame is not dropped because the last one is still being drawn, and
 * when the display misses its turns at one (eng_present_turn).
 * RSX_FRAME_LATENCY=1|2 sets it. */
static int s_present_skip;
static HANDLE s_lat_wait;
static int s_lat_frames = 2;
static DWORD s_lat_hz = 60;            /* the display's refresh rate */
static DWORD s_lat_ms;                 /* with vsync: how long a turn may take */
static u32 s_presents_skipped;

static EngObj s_obj[ENG_MAX_OBJECTS];
static u32 s_obj_count, s_obj_free[ENG_MAX_OBJECTS], s_obj_free_count;
static EngPipeline s_pipe[ENG_MAX_PIPES]; static u32 s_pipe_count;
static EngBlob s_blob[ENG_MAX_BLOBS]; static u32 s_blob_count;
static EngSampler s_samp[ENG_MAX_SAMPLERS]; static u32 s_samp_count;
#define ENG_SAMP_HASH 1024u              /* 2^10: the shift in eng_sampler_slot */
static u16 s_samp_hash[ENG_SAMP_HASH];   /* sampler + 1 by its key; at most a quarter full */
/* Samplers are immutable until device teardown. Keep the last lookup per
 * texture unit, including the effective filtering for the current texture. */
typedef struct { rsx_be_sampler_desc desc; int aniso; int slot_plus_one; } EngSamplerBind;
static EngSamplerBind s_sampler_bind[ENG_SRV_TABLE];
static u32 s_view_count;
static u32 s_rec_count, s_dropped;   /* records in the batch being recorded (s_wb) */
static EngRecord s_pending;
static ID3D12Resource* s_buf[ENG_MAX_BUFS]; static u32 s_buf_bytes[ENG_MAX_BUFS];
static u32 s_buf_count, s_buf_free[ENG_MAX_BUFS], s_buf_free_count; static u8 s_buf_retired[ENG_MAX_BUFS];
static EngStage s_stage[ENG_STAGE_POOL];
static EngSubmit s_sub[ENG_MAX_SUBMITS];
static u32 s_submit_seq;
/* What one submit is made of: its records, and the stage chunks they point
 * into. The walker records one batch at a time (s_wb); the encoder's is s_eb.
 * Without the encoder thread there is one batch, both. See "the encoder
 * thread". */
#define ENG_BATCHES 4
#define ENG_MAX_COPIES 4096
typedef struct {
    EngRecord* rec;                    /* [ENG_MAX_RECORDS] */
    int chain[ENG_STAGE_POOL];         /* the stage chunks, */
    volatile LONG chain_n;             /* and how many */
    struct { u32 page, off, from, bytes; } copy[ENG_MAX_COPIES];   /* stage -> vertex page, before the list */
    volatile LONG copy_n;
    u64 fence;                         /* what the submit signals; known from the start */
    u32 seq;                           /* s_submit_seq while it was recorded */
    int wait;                          /* the walker waits for it (RSX_GPU_TIME) */
    double first_record_ms;            /* RSX_SUBMIT_TRACE, published with this batch */
    EngSubmit* sub;
    volatile LONG pub;                 /* records handed to the encoder */
    volatile LONG closed;              /* and no more come: submit it */
} EngBatch;
static EngRecord s_batch_rec[ENG_BATCHES][ENG_MAX_RECORDS];
static EngBatch s_batch[ENG_BATCHES];
static EngBatch* s_wb = &s_batch[0];
static EngBatch* s_eb = &s_batch[0];
static int s_enc_on;                   /* the encoder thread is in use */
static DWORD s_enc_tid;
static HANDLE s_enc_event;             /* its own fence waits */
static u32 s_vs_cb_seq = ~0u, s_vs_cb_off, s_vs_cb_bytes;
static u32 s_ps_cached_bytes;
static u64 s_vis_count[ENG_VIS_SLOTS]; static u32 s_vis_next, s_vis_cur;
static EngVisReport s_vis_pending[ENG_MAX_REPORTS]; static u32 s_vis_npending;
static u32 s_q_vis[ENG_QUERIES_PER_SLOT];     /* vis counter per query of the list being encoded */
/* Set on a query whose pass drew into a scaled target: its count is in host
 * pixels and is divided by the scale squared when read. */
#define ENG_Q_SCALED 0x80000000u
/* ... and in an MSAA pass a count is of samples: log2 of the sample count
 * in bits 28-29, divided out when read. */
#define ENG_Q_MS_SHIFT 28
#define ENG_Q_INDEX 0x0FFFFFFFu
static u64 eng_q_count(u32 qv, u64 c)
{
    if ((qv & ENG_Q_SCALED) && s_scale != 1.0f) c = (u64)((double)c / ((double)s_scale * (double)s_scale) + 0.5);
    const u32 ms = (qv >> ENG_Q_MS_SHIFT) & 3u;
    if (ms) c = (c + (1u << ms) / 2) >> ms;
    return c;
}
static u32 s_clear_argb;
static u32 s_fallback_depth[32]; static u32 s_fallback_n;
static u32 s_fallback_drop[32]; static u32 s_fallback_drop_n;
static u32 s_present_center;                  /* last presented centre pixel, headless */
static u32 s_stat_tex, s_stat_snap, s_stat_snap_reused, s_stat_buf, s_stat_rt;   /* created since the last RSX_OBJ_STATS line */

/* Released depth-snapshot textures, kept for the next request of the same
 * size and format: a committed D3D12 resource costs the walker a kernel
 * round trip to create and another to free, and this title asks for a few
 * snapshots a frame. */
#define ENG_SNAP_POOL 64
static struct { ID3D12Resource* res; DXGI_FORMAT fmt; u32 w, h; u64 fence; D3D12_RESOURCE_STATES state; } s_snap_pool[ENG_SNAP_POOL];
static u32 s_snap_pool_n;
/* The same for small colour targets, which a title makes and drops as it
 * goes (pictures of distant objects): those of a guest size up to 256 on a
 * side, the last ones let go, oldest first. */
#define ENG_RT_POOL 128
#define ENG_RT_POOL_DIM 256u
#define ENG_RT_POOL_BYTES (64u << 20)
static struct { ID3D12Resource* res; DXGI_FORMAT fmt; u32 w, h, bytes; D3D12_RESOURCE_STATES state; } s_rt_pool[ENG_RT_POOL];
static u32 s_rt_pool_n, s_rt_pool_bytes;
static void eng_rt_pool_drop(u32 i)
{
    s_rt_pool_n--;
    s_rt_pool_bytes -= s_rt_pool[i].bytes;
    memmove(&s_rt_pool[i], &s_rt_pool[i + 1], (s_rt_pool_n - i) * sizeof s_rt_pool[0]);
}
static void eng_rt_pool_keep(const EngObj* o)
{
    const u32 bytes = o->w * o->h * 8u;   /* (the widest format they have) */
    while (s_rt_pool_n && (s_rt_pool_n >= ENG_RT_POOL || s_rt_pool_bytes + bytes > ENG_RT_POOL_BYTES)) {
        RELEASE(s_rt_pool[0].res);
        eng_rt_pool_drop(0);
    }
    const u32 i = s_rt_pool_n++;
    s_rt_pool[i].res = o->res; s_rt_pool[i].fmt = o->fmt; s_rt_pool[i].state = o->state;
    s_rt_pool[i].w = o->w; s_rt_pool[i].h = o->h; s_rt_pool[i].bytes = bytes;
    s_rt_pool_bytes += bytes;
}
static void eng_rt_pool_empty(void)
{
    for (u32 i = 0; i < s_rt_pool_n; i++) RELEASE(s_rt_pool[i].res);
    s_rt_pool_n = s_rt_pool_bytes = 0;
}

/* ---- small helpers -------------------------------------------------------- */

static u64 fnv1a64(const void* data, u32 n, u64 h)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static DXGI_FORMAT eng_dxgi(rsx_be_format f)
{
    switch (f) {
    case RSX_BE_FMT_R8:              return DXGI_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:            return DXGI_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_BC1:             return DXGI_FORMAT_BC1_UNORM;
    case RSX_BE_FMT_BC2:             return DXGI_FORMAT_BC2_UNORM;
    case RSX_BE_FMT_BC3:             return DXGI_FORMAT_BC3_UNORM;
    case RSX_BE_FMT_R16:             return DXGI_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:          return DXGI_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:         return DXGI_FORMAT_R16G16_FLOAT;
    case RSX_BE_FMT_R16G16B16A16F:   return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case RSX_BE_FMT_R32F:            return DXGI_FORMAT_R32_FLOAT;
    case RSX_BE_FMT_R32G32B32A32F:   return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case RSX_BE_FMT_R16G16B16A16:    return DXGI_FORMAT_R16G16B16A16_UNORM;   /* RSX_RT_16BIT */
    default:                         return DXGI_FORMAT_R8_UNORM;
    }
}

static u32 eng_bpp(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8_UNORM: return 1;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_UNORM: return 2;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 4;
    }
}

/* The crossbar's selectors arrive in A,R,G,B order; RSX_REMAP_ZERO/ONE are
 * 4 and 5, which are D3D12's FORCE_VALUE_0/1. */
static UINT eng_mapping(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(sel[1], sel[2], sel[3], sel[0]);
}

static D3D12_COMPARISON_FUNC gcm_cmp(u32 f)
{
    switch (f) {
    case 0x0200: return D3D12_COMPARISON_FUNC_NEVER;
    case 0x0201: return D3D12_COMPARISON_FUNC_LESS;
    case 0x0202: return D3D12_COMPARISON_FUNC_EQUAL;
    case 0x0203: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case 0x0204: return D3D12_COMPARISON_FUNC_GREATER;
    case 0x0205: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
    case 0x0206: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    default:     return D3D12_COMPARISON_FUNC_ALWAYS;
    }
}
static D3D12_BLEND gcm_blend_factor(u32 f, int alpha)
{
    switch (f & 0xFFFFu) {
    case 0x0000: return D3D12_BLEND_ZERO;
    case 0x0001: return D3D12_BLEND_ONE;
    case 0x0300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
    case 0x0301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D12_BLEND_SRC_ALPHA;
    case 0x0303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D12_BLEND_DEST_ALPHA;
    case 0x0305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x0306: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
    case 0x0307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return D3D12_BLEND_BLEND_FACTOR;
    case 0x8002: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
    case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default:     return D3D12_BLEND_ONE;
    }
}
static D3D12_BLEND_OP gcm_blend_op(u32 e)
{
    switch (e & 0xFFFFu) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default:     return D3D12_BLEND_OP_ADD;
    }
}
static D3D12_STENCIL_OP gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return D3D12_STENCIL_OP_ZERO;
    case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D12_STENCIL_OP_INVERT;
    case 0x8507: return D3D12_STENCIL_OP_INCR;
    case 0x8508: return D3D12_STENCIL_OP_DECR;
    default:     return D3D12_STENCIL_OP_KEEP;
    }
}
static D3D12_TEXTURE_ADDRESS_MODE gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case 2:  return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 4:  return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case 6: case 7: case 8: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
}
static D3D_PRIMITIVE_TOPOLOGY topo_d3d(rsx_topology t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case RSX_TOPOLOGY_LINES:          return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case RSX_TOPOLOGY_LINE_STRIP:     return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    default:                          return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}
static int topo_class(rsx_topology t)   /* index into EngPipeline.pso */
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS: return 0;
    case RSX_TOPOLOGY_LINES: case RSX_TOPOLOGY_LINE_STRIP: return 1;
    default: return 2;
    }
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(D3D12_CPU_DESCRIPTOR_HANDLE h, u32 step, u32 slot)
{
    h.ptr += (SIZE_T)slot * step;
    return h;
}
static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(ID3D12DescriptorHeap* heap, u32 step, u32 slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    CALL(heap, GetCPUDescriptorHandleForHeapStart, &h);
    return cpu_slot(h, step, slot);
}
static D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(ID3D12DescriptorHeap* heap, u32 step, u32 slot)
{
    D3D12_GPU_DESCRIPTOR_HANDLE h;
    CALL(heap, GetGPUDescriptorHandleForHeapStart, &h);
    h.ptr += (UINT64)slot * step;
    return h;
}
/* These heaps live for the device's lifetime. Cache the starts, not the
 * descriptors: a draw fills all its slots, even when most are null. */
static D3D12_CPU_DESCRIPTOR_HANDLE s_srv_base, s_rtv_base, s_dsv_base, s_smp_base;
static D3D12_CPU_DESCRIPTOR_HANDLE obj_srv(u32 handle) { return cpu_slot(s_srv_base, s_srv_step, handle ? handle - 1 : ENG_SRV_NULL); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_rtv(u32 handle) { return cpu_slot(s_rtv_base, s_rtv_step, handle - 1); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_dsv(u32 handle) { return cpu_slot(s_dsv_base, s_dsv_step, handle - 1); }
/* The MSAA twins' views, at the same slots in heaps of their own. */
static ID3D12DescriptorHeap* s_rtv_ms; static ID3D12DescriptorHeap* s_dsv_ms; static ID3D12DescriptorHeap* s_srv_ms;
static D3D12_CPU_DESCRIPTOR_HANDLE obj_rtv_ms(u32 handle) { return cpu_handle(s_rtv_ms, s_rtv_step, handle - 1); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_dsv_ms(u32 handle) { return cpu_handle(s_dsv_ms, s_dsv_step, handle - 1); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_srv_ms(u32 handle) { return cpu_handle(s_srv_ms, s_srv_step, handle - 1); }

static EngObj* eng_obj(u32 handle)
{
    if (!handle || handle > s_obj_count) return NULL;
    EngObj* o = &s_obj[handle - 1];
    return o->kind ? o : NULL;
}
/* The object that owns the memory: a view resolves to its surface. */
static EngObj* eng_owner(u32 handle)
{
    EngObj* o = eng_obj(handle);
    if (o && o->kind == OBJ_VIEW) o = eng_obj(o->alias);
    return o && o->res ? o : NULL;
}
/* The scale of a target (or of the surface a view aliases), by which its
 * pass's guest-pixel coordinates are scaled: 1 at the guest size, else what
 * its class was made at. */
static float eng_obj_fx(u32 handle)
{
    const EngObj* o = eng_owner(handle);
    if (!o || !o->gw || !o->gh || (o->w == o->gw && o->h == o->gh)) return 1.0f;
    return o->shadow ? eng_target_fx(o->gw, o->gh, 1) : s_scale;
}

/* ---- keeping the card's memory ----------------------------------------------
 *
 * When other programs fill the card, Windows moves somebody's memory out to
 * the PC's. If that is ours every draw reads over PCIe and a scene that ran at
 * 60 frames runs at one; measured: 217 of 2078 MB still on the card. Two
 * things tell Windows otherwise: what a frame cannot do without (targets,
 * depth, texture heaps, vertex pages) has a high residency priority, and what
 * we use is reserved, as far as the system lets a program reserve.
 * RSX_KEEP_VRAM=0: neither. */
static IDXGIAdapter3* s_vram_adapter;
static int s_keep_vram = -1;

static int eng_keep_vram(void)
{
    if (s_keep_vram < 0) { const char* e = getenv("RSX_KEEP_VRAM"); s_keep_vram = !(e && *e == '0'); }
    return s_keep_vram;
}

static void eng_keep(void* pageable)
{
    if (!pageable || !eng_keep_vram()) return;
    ID3D12Device1* d1 = NULL;
    if (FAILED(CALL(s_dev, QueryInterface, &IID_ID3D12Device1, (void**)&d1))) return;
    ID3D12Pageable* const one = (ID3D12Pageable*)pageable;
    const D3D12_RESIDENCY_PRIORITY high = D3D12_RESIDENCY_PRIORITY_HIGH;
    CALL(d1, SetResidencyPriority, 1, &one, &high);
    RELEASE(d1);
}

static void eng_vram_init(void)
{
    IDXGIFactory4* f = NULL; LUID luid;
    if (!eng_keep_vram() || s_vram_adapter || FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&f))) return;
    CALL(s_dev, GetAdapterLuid, &luid);
    if (FAILED(CALL(f, EnumAdapterByLuid, luid, &IID_IDXGIAdapter3, (void**)&s_vram_adapter))) s_vram_adapter = NULL;
    RELEASE(f);
}

/* Once a second, from the presenting thread. */
static void eng_vram_tick(void)
{
    static ULONGLONG next; static u64 reserved; static int over;
    const ULONGLONG now = GetTickCount64();
    if (!s_vram_adapter || now < next) return;
    next = now + 1000;
    DXGI_QUERY_VIDEO_MEMORY_INFO v = {0}, h = {0};
    if (FAILED(CALL(s_vram_adapter, QueryVideoMemoryInfo, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &v))) return;
    /* CurrentUsage is what we asked to have on the card, there or not. In steps of 64 MB, and never
     * smaller: a level that ends is followed by another. */
    u64 want = (v.CurrentUsage + ((u64)128 << 20) - 1) & ~(((u64)64 << 20) - 1);
    if (want > v.AvailableForReservation) want = v.AvailableForReservation;
    if (want > reserved && SUCCEEDED(CALL(s_vram_adapter, SetVideoMemoryReservation, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, want)))
        reserved = want;
    const int is_over = v.CurrentUsage > v.Budget;
    if (is_over != over) {
        over = is_over;
        CALL(s_vram_adapter, QueryVideoMemoryInfo, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &h);
        fprintf(stderr, "[vram] %s: using %llu MB of a budget of %llu MB, %llu MB reserved, %llu MB in the PC's memory\n",
                over ? "the card is full, expect a low frame rate (close other programs or lower the resolution)" : "enough again",
                (unsigned long long)(v.CurrentUsage >> 20), (unsigned long long)(v.Budget >> 20),
                (unsigned long long)(reserved >> 20), (unsigned long long)(h.CurrentUsage >> 20));
    }
    { static int on = -1; if (on < 0) on = getenv("RSX_VRAM_LOG") ? 1 : 0;
      if (on) fprintf(stderr, "[vram] use %llu budget %llu reserved %llu reservable %llu MB\n", (unsigned long long)(v.CurrentUsage >> 20),
                      (unsigned long long)(v.Budget >> 20), (unsigned long long)(reserved >> 20), (unsigned long long)(v.AvailableForReservation >> 20)); }
}

/* RSX_MEMLOG=1: every buffer of 1 MB or more the engine creates, with its heap type, the source line that
 * asked and a running total per type (where the process's committed memory goes; CPU-visible UPLOAD and
 * READBACK buffers are committed system memory). */
static ID3D12Resource* make_buffer_at(D3D12_HEAP_TYPE type, u64 bytes, D3D12_RESOURCE_STATES st, int line);
#define make_buffer(t, b, s) make_buffer_at((t), (b), (s), __LINE__)
static ID3D12Resource* make_buffer_at(D3D12_HEAP_TYPE type, u64 bytes, D3D12_RESOURCE_STATES st, int line)
{
    { static int ml = -1; static u64 tot[8]; if (ml < 0) ml = getenv("RSX_MEMLOG") ? 1 : 0;
      if (ml && bytes >= (1u << 20)) { const int t = (int)type & 7; tot[t] += bytes;
          fprintf(stderr, "[memlog] buffer %.1f MB heap %d line %d (heap %d total %.0f MB)\n",
                  bytes / 1048576.0, (int)type, line, (int)type, tot[t] / 1048576.0); } }
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = type;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    if (FAILED(CALL(s_dev, CreateCommittedResource, &hp, D3D12_HEAP_FLAG_NONE, &bd, st, NULL,
                    &IID_ID3D12Resource, (void**)&r)))
        return NULL;
    if (bytes >= (1u << 20) && type != D3D12_HEAP_TYPE_UPLOAD && type != D3D12_HEAP_TYPE_READBACK) eng_keep(r);
    return r;
}

static ID3D12Resource* make_texture(DXGI_FORMAT fmt, u32 w, u32 h, u32 mips, u32 faces,
                                    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st,
                                    const D3D12_CLEAR_VALUE* cv)
{
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = (UINT16)(faces ? faces : 1);
    td.MipLevels = (UINT16)(mips ? mips : 1); td.Format = fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; td.Flags = flags;
    ID3D12Resource* r = NULL;
    HRESULT hr = CALL(s_dev, CreateCommittedResource, &hp, D3D12_HEAP_FLAG_NONE, &td, st, cv,
                      &IID_ID3D12Resource, (void**)&r);
    if (FAILED(hr)) {
        static int n = 0;
        if (n < 16 && ++n) fprintf(stderr, "[rsx engine/d3d12] texture %ux%u fmt %d failed: 0x%08lX\n", w, h, (int)fmt, (long)hr);
        return NULL;
    }
    if (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) eng_keep(r);
    return r;
}

/* ---- where the GPU reads from ------------------------------------------------
 *
 * The vertex buffers the engine keeps across frames used to be in UPLOAD
 * heaps, which are the PC's memory: the card read every draw's vertices over
 * PCIe, 10 to 40 MB a frame, and its pipeline stood still for them -- in a
 * heavy scene of Drakengard 3 most of the GPU's frame, whatever the
 * resolution, and most of what the walker waited for at the query fence. Now
 * they are in the card's own memory: written there directly where the device
 * has GPU upload heaps (resizable BAR and a runtime that knows them), else
 * copied there once, by a list executed before the batch's own
 * (eng_copy_list). On a device that shares the PC's memory, and with
 * RSX_GPU_HEAP=0, as before; RSX_VB_HEAP=upload|gpu|copy sets it by hand.
 *
 * What a submit stages (constants, other vertices) stays in the PC's memory.
 * RSX_STAGE_HEAP=gpu puts it in the card's: 0.1 to 0.5 ms less of the GPU's
 * frame, 0 to 0.3 ms more of the walker's, which writes it, and the frame as
 * a whole about the same. */
enum { VB_HOST, VB_GPU, VB_COPY };
#define ENG_HEAP_GPU_UPLOAD ((D3D12_HEAP_TYPE)5)   /* D3D12_HEAP_TYPE_GPU_UPLOAD, not in older headers */
static int s_vb_where = VB_HOST, s_stage_gpu;

static void eng_where_init(void)
{
    struct { BOOL depth_bias, gpu_upload; } o16 = {0};   /* D3D12_FEATURE_D3D12_OPTIONS16 */
    D3D12_FEATURE_DATA_ARCHITECTURE arch = {0};
    const int up = SUCCEEDED(CALL(s_dev, CheckFeatureSupport, (D3D12_FEATURE)45, &o16, sizeof o16)) && o16.gpu_upload;
    const int uma = SUCCEEDED(CALL(s_dev, CheckFeatureSupport, D3D12_FEATURE_ARCHITECTURE, &arch, sizeof arch)) && arch.UMA;
    const char* e = getenv("RSX_GPU_HEAP");
    const int on = !(e && *e == '0') && !uma;
    s_vb_where = !on ? VB_HOST : up ? VB_GPU : VB_COPY;
    e = getenv("RSX_VB_HEAP");
    if (e && *e) s_vb_where = *e == 'g' && up ? VB_GPU : *e == 'c' ? VB_COPY : *e == 'u' ? VB_HOST : s_vb_where;
    e = getenv("RSX_STAGE_HEAP");
    if (e && *e) s_stage_gpu = *e == 'g' && up;
    fprintf(stderr, "[rsx engine/d3d12] GPU upload heaps %s%s: vertex buffers %s, staging %s\n", up ? "yes" : "no",
            uma ? ", shared memory" : "", s_vb_where == VB_GPU ? "in the card's memory" : s_vb_where == VB_COPY ? "copied to the card's memory"
            : "in the PC's memory", s_stage_gpu ? "in the card's memory" : "in the PC's memory");
}
/* A buffer the CPU writes and the GPU reads; *gpu: in the card's memory, and
 * cleared if it could not be. */
static ID3D12Resource* make_write_buffer(u64 bytes, int* gpu)
{
    if (*gpu) {
        ID3D12Resource* r = make_buffer(ENG_HEAP_GPU_UPLOAD, bytes, D3D12_RESOURCE_STATE_COMMON);
        if (r) return r;
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[rsx engine/d3d12] no GPU upload heap of %llu bytes: the PC's memory instead\n", (unsigned long long)bytes);
        *gpu = 0;
    }
    return make_buffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
}

/* ---- memory blocks ----------------------------------------------------------
 * A committed resource is a heap of its own, and the driver's allocation
 * behind each one is what a level's first frame waited on: several hundred
 * textures and as many vertex buffers at 0.3 to 3 ms apiece. Both now come
 * out of blocks made a few at a time, sub-allocated first fit with a sorted
 * free list (as the memory blocks of rsx_vulkan_engine.c). */
typedef struct { u64 off, size; } MemRange;
typedef struct { MemRange* fr; u32 nfr, frcap, live; } MemList;   /* a block's free ranges, and how many it has out */

static int mem_room(MemList* m)
{
    if (m->nfr < m->frcap) return 1;
    const u32 cap = m->frcap ? m->frcap * 2 : 16;
    MemRange* fr = (MemRange*)realloc(m->fr, cap * sizeof(MemRange));
    if (!fr) return 0;
    m->fr = fr; m->frcap = cap;
    return 1;
}

static int mem_take(MemList* m, u64 size, u64 align, u64* out)
{
    for (u32 i = 0; i < m->nfr; i++) {
        const u64 start = (m->fr[i].off + align - 1) & ~(align - 1);
        const u64 end = m->fr[i].off + m->fr[i].size;
        if (start + size > end) continue;
        const u64 lead = start - m->fr[i].off, tail = end - (start + size);
        if (lead && tail) {   /* split in two */
            if (!mem_room(m)) return 0;
            memmove(&m->fr[i + 2], &m->fr[i + 1], (m->nfr - i - 1) * sizeof(MemRange));
            m->fr[i].size = lead;
            m->fr[i + 1].off = start + size; m->fr[i + 1].size = tail;
            m->nfr++;
        } else if (lead) { m->fr[i].size = lead; }
        else if (tail) { m->fr[i].off = start + size; m->fr[i].size = tail; }
        else { memmove(&m->fr[i], &m->fr[i + 1], (m->nfr - i - 1) * sizeof(MemRange)); m->nfr--; }
        *out = start;
        m->live++;
        return 1;
    }
    return 0;
}

static void mem_give(MemList* m, u64 off, u64 size)
{
    u32 i = 0;
    while (i < m->nfr && m->fr[i].off < off) i++;
    if (m->live) m->live--;
    if (!mem_room(m)) return;   /* the range is lost to its block, no more */
    memmove(&m->fr[i + 1], &m->fr[i], (m->nfr - i) * sizeof(MemRange));
    m->fr[i].off = off; m->fr[i].size = size; m->nfr++;
    if (i + 1 < m->nfr && m->fr[i].off + m->fr[i].size == m->fr[i + 1].off) {
        m->fr[i].size += m->fr[i + 1].size;
        memmove(&m->fr[i + 1], &m->fr[i + 2], (m->nfr - i - 2) * sizeof(MemRange)); m->nfr--;
    }
    if (i > 0 && m->fr[i - 1].off + m->fr[i - 1].size == m->fr[i].off) {
        m->fr[i - 1].size += m->fr[i].size;
        memmove(&m->fr[i], &m->fr[i + 1], (m->nfr - i - 1) * sizeof(MemRange)); m->nfr--;
    }
}

/* A new block: all of it free. */
static void mem_fresh(MemList* m, u64 size)
{
    m->nfr = 0; m->live = 0;
    mem_give(m, 0, size);
}

/* ---- texture heaps ----------------------------------------------------------
 * A texture is placed in a 64 MB heap: placing one in a heap that exists
 * takes some tens of microseconds. One over half a heap, or that the device
 * will not place, is committed as before. RSX_TEX_HEAPS=0 commits them all.
 *
 * A placed texture holds what its range held before until it is written;
 * every texture here has all its levels uploaded before a draw reads it. */
#define TEX_HEAP_BYTES ((u64)64 << 20)
#define TEX_HEAPS      256
typedef struct { ID3D12Heap* heap; MemList m; } TexHeap;
static TexHeap s_theap[TEX_HEAPS]; static u32 s_ntheap;
int g_eng_tex_heaps = 1;

/* The texture, placed; NULL when it is to be committed instead. */
static ID3D12Resource* make_placed_texture(DXGI_FORMAT fmt, u32 w, u32 h, u32 mips, u32 faces,
                                           D3D12_RESOURCE_STATES st, u32* heap, u64* off, u64* size)
{
    *heap = 0;
    if (!g_eng_tex_heaps) return NULL;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = (UINT16)(faces ? faces : 1);
    td.MipLevels = (UINT16)(mips ? mips : 1); td.Format = fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_RESOURCE_ALLOCATION_INFO ai = {0};
    CALL(s_dev, GetResourceAllocationInfo, &ai, 0, 1, &td);
    if (!ai.SizeInBytes || ai.SizeInBytes > TEX_HEAP_BYTES / 2 || !ai.Alignment) return NULL;
    u32 i; u64 o = 0;
    for (i = 0; i < s_ntheap; i++)
        if (s_theap[i].heap && mem_take(&s_theap[i].m, ai.SizeInBytes, ai.Alignment, &o)) break;
    if (i == s_ntheap) {
        for (i = 0; i < s_ntheap; i++) if (!s_theap[i].heap) break;
        if (i == TEX_HEAPS) return NULL;
        TexHeap* t = &s_theap[i];
        D3D12_HEAP_DESC hd = {0};
        hd.SizeInBytes = TEX_HEAP_BYTES; hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        if (FAILED(CALL(s_dev, CreateHeap, &hd, &IID_ID3D12Heap, (void**)&t->heap))) { t->heap = NULL; return NULL; }
        eng_keep(t->heap);
        if (getenv("RSX_MEMLOG")) fprintf(stderr, "[memlog] texture heap %u (64 MB, default)\n", i + 1);
        if (i == s_ntheap) s_ntheap++;
        mem_fresh(&t->m, TEX_HEAP_BYTES);
        if (!mem_take(&t->m, ai.SizeInBytes, ai.Alignment, &o)) return NULL;
    }
    ID3D12Resource* r = NULL;
    if (FAILED(CALL(s_dev, CreatePlacedResource, s_theap[i].heap, o, &td, st, NULL,
                    &IID_ID3D12Resource, (void**)&r))) {
        mem_give(&s_theap[i].m, o, ai.SizeInBytes);
        return NULL;
    }
    *heap = i + 1; *off = o; *size = ai.SizeInBytes;
    return r;
}

/* A placed texture's range goes back to its heap, once the texture itself is
 * released. One empty heap is kept for the next textures; a second is let go. */
static void theap_done(u32 heap, u64 off, u64 size)
{
    if (!heap) return;
    TexHeap* t = &s_theap[heap - 1];
    mem_give(&t->m, off, size);
    if (t->m.live) return;
    for (u32 i = 0; i < s_ntheap; i++)
        if (&s_theap[i] != t && s_theap[i].heap && !s_theap[i].m.live) { RELEASE(t->heap); t->m.nfr = 0; break; }
}

/* Bounded fence wait: a device removal leaves the fence unsignaled forever,
 * and an INFINITE wait here would freeze the whole emulation (see
 * rsx_d3d12_backend.c's wait_for_gpu). */
/* RSX_SYNC_STATS=1: every 5 s, the waits for the GPU that actually blocked,
 * by the source line that waited, with their count and time -- the walker's
 * stalls on the real GPU, which the render thread waits behind. */
static int s_sync_stats = -1;
static struct { int line; unsigned long long n; double ms; } s_sync_rec[32];
static void sync_stats_add(int line, double ms)
{
    int i;
    for (i = 0; i < 32 && s_sync_rec[i].line && s_sync_rec[i].line != line; i++) {}
    if (i == 32) return;
    s_sync_rec[i].line = line; s_sync_rec[i].n++; s_sync_rec[i].ms += ms;
    static ULONGLONG last;
    const ULONGLONG now = GetTickCount64();
    if (!last) last = now;
    if (now - last >= 5000) {
        const double secs = (now - last) / 1000.0;
        last = now;
        fprintf(stderr, "[sync-stats] GPU waits that blocked, per second:");
        for (int k = 0; k < 32 && s_sync_rec[k].line; k++) {
            if (s_sync_rec[k].n)
                fprintf(stderr, " line %d %.0f/s %.1f ms/s;", s_sync_rec[k].line,
                        s_sync_rec[k].n / secs, s_sync_rec[k].ms / secs);
            s_sync_rec[k].n = 0; s_sync_rec[k].ms = 0;
        }
        fputc('\n', stderr);
    }
}

extern double g_rsx_frame_gpu_wait_ms;   /* rsx_draw_engine.c: blocking GPU waits since the last present */
static volatile u64 s_fence_exec;        /* the last batch executed (see fence_signal) */
static u32 s_fence_sub;                  /* signals since it (fence_signal) */
static int tr_on(void); static double tr_now(void); static void tr_wait(u64 v, int line, double t0);
/* fence_wait_at's view of the device for the wait loop (rsx_d3d12_fence_wait.h). */
typedef struct { HANDLE ev; int enc; } EngFenceWaiter;
static uint64_t fw_completed(void* u) { (void)u; return CALL0(s_fence, GetCompletedValue); }
static int fw_wait(void* u, unsigned ms)
{
    const DWORD w = WaitForSingleObject(((EngFenceWaiter*)u)->ev, ms);
    return w == WAIT_OBJECT_0 ? 0 : w == WAIT_TIMEOUT ? 1 : -1;
}
static long fw_removed(void* u) { (void)u; const HRESULT rr = CALL0(s_dev, GetDeviceRemovedReason); return rr == S_OK ? 0 : (long)rr; }
static uint64_t fw_queued(void* u) { (void)u; return s_fence_exec + s_fence_sub; }
static int fw_encoder_pending(void* u) { return !((EngFenceWaiter*)u)->enc && s_enc_on && s_ready; }
static void fw_poll_sleep(void* u) { (void)u; Sleep(1); }
static void fw_stuck(void* u, uint64_t v, int secs, uint64_t completed, int queued)
{
    (void)u;
    fprintf(stderr, "[rsx engine/d3d12] fence %llu stuck %ds (completed %llu%s)\n",
            (unsigned long long)v, secs, (unsigned long long)completed, queued ? "" : ", never queued");
}
static void fw_gone(void* u, uint64_t v, uint64_t completed, long reason)
{
    (void)u;
    fprintf(stderr, "[rsx engine/d3d12] fence %llu: device removed (completed %llu, removed=0x%08lX)\n",
            (unsigned long long)v, (unsigned long long)completed, reason);
}

static void fence_wait_at(u64 v, int line)
{
    if (!v) return;
    const u64 c0 = CALL0(s_fence, GetCompletedValue);
    /* UINT64_MAX is a removed device's fence: nothing to wait for. */
    if (c0 == UINT64_MAX) { s_ready = 0; return; }
    if (c0 >= v) return;
    const double tr0 = tr_on() ? tr_now() : 0.0;
    if (s_sync_stats < 0) s_sync_stats = getenv("RSX_SYNC_STATS") ? 1 : 0;
    static int hl = -1;
    if (hl < 0) hl = getenv("RSX_HITCH_LOG") ? 1 : 0;
    LARGE_INTEGER qf, q0, q1;
    if (s_sync_stats || hl) { QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0); }
    const int enc = s_enc_tid && GetCurrentThreadId() == s_enc_tid;
    EngFenceWaiter fw = { enc ? s_enc_event : s_fence_event, enc };
    CALL(s_fence, SetEventOnCompletion, v, fw.ev);
    /* Only the completed value ends the wait (a wake can be an earlier timed-out
     * registration's); a live device is waited for as long as it takes, a
     * removed one gives up (rsx_d3d12_fence_wait.h). */
    const rsx_fence_wait_ops ops = { &fw, fw_completed, fw_wait, fw_removed, fw_queued, fw_encoder_pending,
                                     fw_poll_sleep, fw_stuck, fw_gone };
    const int r = rsx_fence_wait_loop(v, &ops);
    if (r == RSX_FENCE_REMOVED) { s_ready = 0; return; }
    if (r != RSX_FENCE_DONE) return;
    if (tr0 != 0.0 && !enc) tr_wait(v, line, tr0);
    if (s_sync_stats || hl) {
        QueryPerformanceCounter(&q1);
        const double ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
        if (s_sync_stats) sync_stats_add(line, ms);
        if (!enc) g_rsx_frame_gpu_wait_ms += ms;
    }
}
#define fence_wait(v) fence_wait_at((v), __LINE__)
static int fence_done(u64 v)
{
    if (!v) return 1;
    const u64 c = CALL0(s_fence, GetCompletedValue);
    if (c == UINT64_MAX) { s_ready = 0; return 0; }
    return c >= v;
}
/* A batch's fence value is fixed when it is opened, so that what is released
 * while it is recorded can wait for it: ENG_FENCE_STEP after the last one's.
 * The values between are the other signals' -- a flush inside a batch, a wait
 * for an idle GPU -- made by whoever has the queue (s_fence_exec: the last
 * batch executed). */
#define ENG_FENCE_STEP ((u64)1 << 20)
static u64 fence_signal(void)
{
    const u64 v = s_fence_exec + ++s_fence_sub;
    CALL(s_queue, Signal, s_fence, v);
    return v;
}

/* RSX_SUBMIT_TRACE=<ms>: every frame that took longer is printed, submit by
 * submit, in milliseconds from the frame's start: when its records began, when
 * its list was begun, executed, and the GPU ran it, and each wait of the
 * walker's with what it waited for. 0: every frame. Every 5 s the means. */
static double s_tr_ms = -2.0;                 /* -2 not read, -1 off */
typedef struct { u32 seq, frame, recs, queries, draws; int wait; double rec, enc, exec, done, gpu0, gpu1; } EngTrSub;
typedef struct { u32 frame; int line; u64 fence; double t0, t1; } EngTrWait;
static EngTrSub s_trs[256]; static EngTrWait s_trw[256]; static u32 s_trw_n;
static double s_trf[16]; static u32 s_tr_frame;
static double tr_now(void)
{
    static double k; LARGE_INTEGER q;
    if (k == 0.0) { QueryPerformanceFrequency(&q); k = 1000.0 / (double)q.QuadPart; }
    QueryPerformanceCounter(&q);
    return (double)q.QuadPart * k;
}
static int tr_on(void)
{
    if (s_tr_ms == -2.0) { const char* e = getenv("RSX_SUBMIT_TRACE"); s_tr_ms = e && *e ? atof(e) : -1.0; }
    return s_tr_ms >= 0.0;
}
static void tr_wait(u64 v, int line, double t0)
{
    EngTrWait* w = &s_trw[s_trw_n++ % 256];
    w->frame = s_tr_frame; w->line = line; w->fence = v; w->t0 = t0; w->t1 = tr_now();
}
/* The frame three presents ago, whose GPU times are all in by now. */
static void tr_present(void)
{
    static double last; static u32 nf; static double sum_ms, sum_gpu, sum_wait, sum_idle, sum_queue, sum_wake; static u32 sum_sub, sum_draws;
    const double now = tr_now();
    s_trf[s_tr_frame++ % 16] = now;
    if (s_tr_frame < 8) { last = now; return; }
    const u32 f = s_tr_frame - 4;             /* presents counted here: the frame that ended at s_trf[f] */
    const double a = s_trf[(f - 1) % 16], b = s_trf[f % 16], took = b - a;
    const int show = took > s_tr_ms;
    EngTrSub* sub[64]; u32 n = 0;
    for (u32 i = 0; i < 256; i++) if (s_trs[i].seq && s_trs[i].frame == f && n < 64) sub[n++] = &s_trs[i];
    for (u32 i = 1; i < n; i++) for (u32 j = i; j > 0 && sub[j]->seq < sub[j - 1]->seq; j--) { EngTrSub* t = sub[j]; sub[j] = sub[j - 1]; sub[j - 1] = t; }
    double gpu = 0, idle = 0, prev = 0, wait = 0; u32 draws = 0;
    for (u32 i = 0; i < n; i++) {
        if (sub[i]->gpu1 > sub[i]->gpu0) { gpu += sub[i]->gpu1 - sub[i]->gpu0; if (i && prev && sub[i]->gpu0 > prev) idle += sub[i]->gpu0 - prev; prev = sub[i]->gpu1; }
        draws += sub[i]->draws;
    }
    if (show) fprintf(stderr, "[trace] frame %u: %.1f ms, %u submits, %u draws, GPU %.1f ms (between its lists idle %.1f)\n", f, took, n, draws, gpu, idle);
    for (u32 i = 0; show && i < n; i++)
        fprintf(stderr, "[trace]   #%u %4u recs %4u draws %3u q%s: records %6.2f, list %6.2f, exec %6.2f (done %6.2f), GPU %6.2f..%6.2f (%.2f)\n",
                sub[i]->seq, sub[i]->recs, sub[i]->draws, sub[i]->queries, sub[i]->wait ? " W" : "  ", sub[i]->rec - a, sub[i]->enc - a, sub[i]->exec - a,
                sub[i]->done - a, sub[i]->gpu0 - a, sub[i]->gpu1 - a, sub[i]->gpu1 - sub[i]->gpu0);
    for (u32 i = 0; i < 256; i++) {
        const EngTrWait* w = &s_trw[i];
        if (w->frame != f || w->t1 <= w->t0) continue;
        wait += w->t1 - w->t0;
        for (u32 k = 0; k < n; k++) if (sub[k]->wait && sub[k]->exec <= w->t0 + 0.01 && w->t0 - sub[k]->exec < 1.0) {
            if (sub[k]->gpu0 > w->t0) sum_queue += sub[k]->gpu0 - w->t0;
            if (w->t1 > sub[k]->gpu1) sum_wake += w->t1 - sub[k]->gpu1;
        }
        if (show) fprintf(stderr, "[trace]   wait %6.2f..%6.2f (%.2f) at line %d for fence %llu\n", w->t0 - a, w->t1 - a, w->t1 - w->t0, w->line, (unsigned long long)(w->fence >> 20));
    }
    nf++; sum_ms += took; sum_gpu += gpu; sum_wait += wait; sum_idle += idle; sum_sub += n; sum_draws += draws;
    if (now - last >= 5000.0) {
        fprintf(stderr, "[trace] mean of %u frames: %.2f ms, %.1f submits, %.0f draws, GPU %.2f ms, idle between a frame's lists %.2f, walker waits %.2f (the query list not yet started %.2f, woken after its end %.2f)\n",
                nf, sum_ms / nf, (double)sum_sub / nf, (double)sum_draws / nf, sum_gpu / nf, sum_idle / nf, sum_wait / nf, sum_queue / nf, sum_wake / nf);
        last = now; nf = 0; sum_ms = sum_gpu = sum_wait = sum_idle = sum_queue = sum_wake = 0; sum_sub = sum_draws = 0;
    }
}

/* ---- object table ---------------------------------------------------------- */

/* The table's free slots: the encoder makes an object too (eng_fallback_depth). */
static SRWLOCK s_obj_lock = SRWLOCK_INIT;
static u32 eng_obj_add(ID3D12Resource* res, EngObjKind kind, DXGI_FORMAT fmt, u32 w, u32 h,
                       u32 mips, u32 faces, D3D12_RESOURCE_STATES st)
{
    if (!res && kind != OBJ_VIEW) return 0;
    u32 slot;
    AcquireSRWLockExclusive(&s_obj_lock);
    if (s_obj_free_count) slot = s_obj_free[--s_obj_free_count];
    else {
        if (s_obj_count >= ENG_MAX_OBJECTS) {
            ReleaseSRWLockExclusive(&s_obj_lock);
            static unsigned long n = 0;
            if (n++ % 10000 == 0)
                fprintf(stderr, "[rsx engine/d3d12] object table full (%u): texture creation FAILS (#%lu)\n", s_obj_count, n);
            if (res) res->lpVtbl->Release(res);
            return 0;
        }
        slot = s_obj_count++;
    }
    ReleaseSRWLockExclusive(&s_obj_lock);
    EngObj* o = &s_obj[slot];
    memset(o, 0, sizeof *o);
    o->res = res; o->kind = kind; o->fmt = fmt; o->w = w; o->h = h;
    o->gw = w; o->gh = h;       /* a scaled object sets its guest size after */
    o->mips = mips ? mips : 1; o->faces = faces ? faces : 1; o->state = st;
    return slot + 1;
}

/* Retired objects are released only once no submitted list can still name
 * them: every submit the GPU may be running must have completed. Records
 * resolve handles at encode time, so nothing is recycled while records wait. */
static u32 s_retired[ENG_MAX_OBJECTS]; static u32 s_retired_count;
static u64 s_retired_fence[ENG_MAX_OBJECTS];

/* The submit an object or buffer released now may still be drawn by: the
 * last one made, or -- with records waiting that may name it -- the next. */
static u64 eng_retire_fence(void) { return s_fence_value + (s_rec_count ? ENG_FENCE_STEP : 0); }

static void eng_collect_retired(void)
{
    u32 k = 0;
    if (s_rec_count || !s_retired_count) return;
    const u64 done = CALL0(s_fence, GetCompletedValue);
    if (done == UINT64_MAX) { s_ready = 0; return; }
    for (u32 i = 0; i < s_retired_count; i++) {
        const u32 h = s_retired[i];
        if (s_retired_fence[i] > done) { s_retired[k] = h; s_retired_fence[k] = s_retired_fence[i]; k++; continue; }
        EngObj* o = &s_obj[h - 1];
        if (o->kind == OBJ_SNAPSHOT && o->has_rtv && s_snap_pool_n < ENG_SNAP_POOL) {
            s_snap_pool[s_snap_pool_n].res = o->res; s_snap_pool[s_snap_pool_n].fmt = o->fmt;
            s_snap_pool[s_snap_pool_n].w = o->w; s_snap_pool[s_snap_pool_n].h = o->h;
            s_snap_pool[s_snap_pool_n].fence = s_retired_fence[i];
            s_snap_pool[s_snap_pool_n].state = o->state;
            s_snap_pool_n++;
            o->res = NULL;
        } else if (o->kind == OBJ_COLOR && o->res && o->has_rtv && !o->ms &&
                   o->gw && o->gh &&   /* (none: the full-size FXAA target) */
                   o->gw <= ENG_RT_POOL_DIM && o->gh <= ENG_RT_POOL_DIM) {
            eng_rt_pool_keep(o);
            o->res = NULL;
        }
        RELEASE(o->res);
        RELEASE(o->ms);
        theap_done(o->heap, o->heap_off, o->heap_size);
        memset(o, 0, sizeof *o);
        AcquireSRWLockExclusive(&s_obj_lock);
        s_obj_free[s_obj_free_count++] = h - 1;
        ReleaseSRWLockExclusive(&s_obj_lock);
    }
    s_retired_count = k;
}

static void eng_enc_drain(void);
static u32 s_ms_n = 1;          /* MSAA samples in use: 1, 2, 4, 8 (eng_ms_*) */
static void eng_obj_release(void* user, u32 handle)
{
    (void)user;
    EngObj* o = eng_obj(handle);
    if (!o || o->retired) return;
    /* With MSAA a target's draws look at `retired` (eng_ms_ok): those
     * recorded so far are encoded first. Nothing else reads it. */
    if (s_ms_n > 1 && (o->kind == OBJ_COLOR || o->kind == OBJ_DEPTH)) eng_enc_drain();
    o->retired = 1;
    /* Unlink before retirement. The encoder may still resolve the alias
     * until the fence completes, but a new lookup must never return it. */
    if (o->kind == OBJ_VIEW) {
        u32* link = &s_obj[o->alias - 1].view_link;
        while (*link && *link != handle) link = &s_obj[*link - 1].view_link;
        if (*link) { *link = o->view_link; s_view_count--; }
    } else {
        while (o->view_link) eng_obj_release(NULL, o->view_link);
        if (o->snap) { u32 sn = o->snap; o->snap = 0; eng_obj_release(NULL, sn); }
    }
    if (s_retired_count < ENG_MAX_OBJECTS) {
        s_retired[s_retired_count] = handle;
        s_retired_fence[s_retired_count] = eng_retire_fence();
        s_retired_count++;
    }
}

/* Write the object's SRV at its CPU slot. */
static void eng_write_srv(u32 handle, ID3D12Resource* res, DXGI_FORMAT fmt, u32 mips, u32 faces, UINT mapping)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = fmt;
    sd.Shader4ComponentMapping = mapping;
    if (faces == 6) {
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sd.TextureCube.MipLevels = mips;
    } else {
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = mips;
    }
    CALL(s_dev, CreateShaderResourceView, res, &sd, obj_srv(handle));
}

/* ---- staging ---------------------------------------------------------------
 * What a submit's records read -- constants, vertices without a buffer of
 * their own, texture rows -- is staged in UPLOAD-heap chunks, chained as they
 * fill; a record holds offsets into the chain. Nothing staged is ever read
 * back: the memory is write-combined, and one arena grown by copying it into
 * a larger one took 0.4 to 0.9 s over the 110 MB a level's first frame
 * stages (and left every arena of the pool that size afterwards). */

/* Pace: at most ENG_INFLIGHT presents queued -- counted in presents. A frame
 * submits more than once (the query fence, RSX_SUBMIT_EVERY), and
 * f - ENG_INFLIGHT, which was the last frame's present at two submits a
 * frame, became a fence of this very frame. */
static void eng_pace_presents(u64 f)
{
    static u64 prev[ENG_INFLIGHT - 1]; static u32 n;
    const u64 old = prev[n % (ENG_INFLIGHT - 1)];
    prev[n++ % (ENG_INFLIGHT - 1)] = f;
    if (old) fence_wait(old);
}

static void eng_submit(u32 present_surface, int wait);
static EngRecord* eng_rec_new(void);   /* the next record of the batch being recorded */

static void eng_stage_free(EngStage* s)
{
    if (s->res) { CALL(s->res, Unmap, 0, NULL); RELEASE(s->res); }
    memset(s, 0, sizeof *s);
}

/* A free chunk of `need` bytes or more: the smallest there is, else a new
 * one, in an empty slot or in place of the smallest free one. -1 when every
 * chunk is in use. */
static int eng_stage_pick(u32 need)
{
    int best = -1, empty = -1, least = -1;
    for (int i = 0; i < ENG_STAGE_POOL; i++) {
        EngStage* s = &s_stage[i];
        if (s->in_use == 1 && fence_done(s->fence)) s->in_use = 0;
        if (s->in_use) continue;
        if (!s->res) { if (empty < 0) empty = i; }
        else if (s->cap >= need) { if (best < 0 || s->cap < s_stage[best].cap) best = i; }
        else if (least < 0 || s->cap < s_stage[least].cap) least = i;
    }
    if (best >= 0) return best;
    if (empty < 0) {
        if (least < 0) return -1;
        eng_stage_free(&s_stage[least]);
        empty = least;
    }
    u32 cap = ENG_STAGE_CHUNK;
    while (cap < need) cap *= 2u;
    EngStage* s = &s_stage[empty];
    int gpu = s_stage_gpu && cap <= ENG_STAGE_CHUNK;   /* (a level load's large ones are no draw's) */
    s->res = make_write_buffer(cap, &gpu);
    if (!s->res) return -1;
    D3D12_RANGE nr = {0, 0};
    if (FAILED(CALL(s->res, Map, 0, &nr, (void**)&s->mapped))) { RELEASE(s->res); return -1; }
    s->va = CALL0(s->res, GetGPUVirtualAddress);
    s->cap = cap;
    return empty;
}

/* Buffer <-> texture copies (CopyTextureRegion from a placed footprint)
 * want the footprint's offset on D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
 * (512) and its row pitch on D3D12_TEXTURE_DATA_PITCH_ALIGNMENT (256),
 * unless the device reports UnrestrictedBufferTextureCopyPitchSupported
 * (D3D12_OPTIONS13: the runtimes of Agility SDK 1.602 on, which Windows
 * 11's own is and Windows 10's is not). On a device without it a copy that
 * breaks the rule makes its whole command list fail to close.
 *
 * RSX_D3D12_STRICT_COPY=1 holds a device that relaxes the rule to it all the
 * same: a list with such a copy is failed as that runtime fails it, so that
 * a machine with the relaxation can show what one without it does.
 * Buffer reservations need only constant-buffer alignment. Texture
 * footprints keep their stricter alignment even after a buffer upload.
 * RSX_D3D12_STAGE_ALIGN=<n> overrides both for the strict-copy test. */
static u32 s_stage_align = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
static u32 s_texture_align = ENG_ALIGN;
static int s_copy_relaxed = 1, s_copy_strict_test, s_list_bad_copy;
static u32 s_bad_copies;

static void eng_check_copy(u64 offset, u32 row_pitch, const char* what)
{
    if (s_copy_relaxed && !s_copy_strict_test) return;
    if (!(offset & 511u) && !(row_pitch & 255u)) return;
    s_list_bad_copy = 1;
    if (s_bad_copies++ < 8)
        fprintf(stderr, "[rsx engine/d3d12] %s copy at offset %llu, row pitch %u: off the alignment this device requires\n",
                what, (unsigned long long)offset, row_pitch);
}

/* Only the walker grows the chain. A forced submit can change s_wb. */
static u8* eng_stage_grow(u32 bytes, u32* out_off)
{
    if (bytes > ENG_STAGE_MAX) return NULL;
    for (int tries = 0; tries < 2; tries++) {
        const LONG n = s_wb->chain_n;
        EngStage* s = n ? &s_stage[s_wb->chain[n - 1]] : NULL;
        /* The chain's next chunk. */
        const u32 base = s ? s->base + s->cap : 0;
        int i = -1;
        if ((u64)base + bytes <= ENG_STAGE_MAX && n < ENG_STAGE_POOL) i = eng_stage_pick(bytes);
        if (i < 0) {
            /* More than a submit stages, or every chunk in flight: submit
             * and wait rather than drop the rest of the frame. */
            if (!s_rec_count) return NULL;
            eng_submit(0, 1);
            continue;
        }
        s = &s_stage[i];
        s->base = base; s->used = bytes; s->in_use = 2;
        s_wb->chain[n] = i;
        WriteRelease(&s_wb->chain_n, n + 1);   /* (the encoder may be looking) */
        *out_off = base;
        return s->mapped;
    }
    return NULL;
}

/* Return both addresses together so the caller never has to look up the
 * chunk again. Almost every reservation fits in the current chunk. */
static __forceinline u8* eng_stage_reserve(u32 bytes, u32* out_off, u32 alignment)
{
    const LONG n = s_wb->chain_n;
    if (n) {
        EngStage* s = &s_stage[s_wb->chain[n - 1]];
        const u32 start = (s->used + alignment - 1u) & ~(alignment - 1u);
        if ((u64)start + bytes <= s->cap && bytes <= ENG_STAGE_MAX) {
            *out_off = s->base + start;
            s->used = start + bytes;
            return s->mapped + start;
        }
    }
    return eng_stage_grow(bytes, out_off);
}

static int eng_stage_copy(const void* src, u32 bytes, u32* out_off)
{
    if (!bytes) { *out_off = 0; return 1; }
    u8* dst = eng_stage_reserve(bytes, out_off, s_stage_align);
    if (!dst) return 0;
    memcpy(dst, src, bytes);
    return 1;
}

/* The chunk a record's offset is in (a record of the batch being encoded). */
static const EngStage* eng_stage_at(u32 off)
{
    for (u32 k = (u32)ReadAcquire(&s_eb->chain_n); k-- > 0;) {
        const EngStage* s = &s_stage[s_eb->chain[k]];
        if (off >= s->base) return s;
    }
    return NULL;
}

/* The chain is the submit's: its chunks are free again when that is done.
 * (The chain itself is emptied when the batch is opened again.) */
static void eng_stage_submitted(u64 fence)
{
    s_ps_cached_bytes = 0;
    for (u32 k = 0; k < (u32)s_wb->chain_n; k++) {
        EngStage* s = &s_stage[s_wb->chain[k]];
        s->fence = fence; s->seq = s_submit_seq; s->in_use = fence ? 1 : 0;
    }
    /* A load leaves more chunks than a frame of play stages, and larger
     * ones: what no submit has used for a while is let go, one a submit. */
    u32 have = 0; int old = -1;
    for (int i = 0; i < ENG_STAGE_POOL; i++) {
        const EngStage* s = &s_stage[i];
        if (!s->res) continue;
        have++;
        if (!s->in_use && s_submit_seq - s->seq > ENG_STAGE_IDLE && (old < 0 || s->cap > s_stage[old].cap)) old = i;
    }
    if (old >= 0 && (have > ENG_STAGE_KEEP || s_stage[old].cap > ENG_STAGE_CHUNK)) eng_stage_free(&s_stage[old]);
}

/* ---- buffers the engine keeps across frames (vertex cache) ------------------ */

/* Retired vertex buffers are kept and reused, by size class (powers of two
 * from 64 KiB). Creating a committed resource is a kernel allocation
 * (NtGdiDdDDICreateAllocation) and releasing one a kernel free, each a
 * millisecond or more on the thread that walks the FIFO; Drakengard 3's
 * vertex cache turns over a few hundred of these a minute, and the slow
 * frames at 60 fps caught the walker inside those calls. The pool is bounded;
 * past it, buffers are released as before. */
#define ENG_BUF_POOL        256
#define ENG_BUF_POOL_BYTES  ((u64)512 << 20)
static struct { ID3D12Resource* res; u32 cap; } s_buf_pool[ENG_BUF_POOL];
static u32 s_buf_pool_n; static u64 s_buf_pool_bytes;
static u32 s_buf_cap[ENG_MAX_BUFS];
static u32 buf_class(u32 bytes) { u32 c = 65536u; while (c < bytes) c <<= 1; return c; }
int g_eng_buf_pool = 1;   /* RSX_BUF_POOL=0 turns the pool off; a host may switch it in a run */

/* Better than a buffer each, pooled or not: a buffer is a range of a 32 MB
 * UPLOAD-heap page that stays mapped, so making one is the copy and no call
 * into the driver at all. (A level's first frame stores some hundreds: 150
 * to 370 ms of committed buffers, measured in a replay of one.) Only an
 * entry over half a page still gets a buffer of its own, and the pool above.
 * RSX_VB_PAGES=0: a buffer each, as before. */
#define VB_PAGE_BYTES ((u32)32 << 20)
#define VB_PAGES      64
typedef struct { ID3D12Resource* res; u8* mapped; D3D12_GPU_VIRTUAL_ADDRESS va; MemList m; } VbPage;
static VbPage s_vpage[VB_PAGES];
static u32 s_buf_page[ENG_MAX_BUFS];   /* the page + 1 a buffer is a range of, else 0 */
static u32 s_buf_off[ENG_MAX_BUFS];    /* and where in it; s_buf_cap is the range's size */
int g_eng_vb_pages = 1;

static u32 vb_page_take(u32 size, u32* off)
{
    u64 o = 0;
    int empty = -1;
    for (u32 i = 0; i < VB_PAGES; i++) {
        if (!s_vpage[i].res) { if (empty < 0) empty = (int)i; continue; }
        if (mem_take(&s_vpage[i].m, size, 256, &o)) { *off = (u32)o; return i + 1; }
    }
    if (empty < 0) return 0;
    VbPage* pg = &s_vpage[empty];
    pg->mapped = NULL;
    if (s_vb_where == VB_COPY) pg->res = make_buffer(D3D12_HEAP_TYPE_DEFAULT, VB_PAGE_BYTES, D3D12_RESOURCE_STATE_COMMON);
    if (!pg->res) {
        int gpu = s_vb_where == VB_GPU;
        pg->res = make_write_buffer(VB_PAGE_BYTES, &gpu);
        if (!pg->res) return 0;
        D3D12_RANGE nr = {0, 0};
        if (FAILED(CALL(pg->res, Map, 0, &nr, (void**)&pg->mapped))) { RELEASE(pg->res); return 0; }
    }
    pg->va = CALL0(pg->res, GetGPUVirtualAddress);
    mem_fresh(&pg->m, VB_PAGE_BYTES);
    if (!mem_take(&pg->m, size, 256, &o)) return 0;
    *off = (u32)o;
    return (u32)empty + 1;
}

/* One empty page is kept for the next buffers; a second is let go. */
static void vb_page_done(u32 page, u32 off, u32 size)
{
    VbPage* pg = &s_vpage[page - 1];
    mem_give(&pg->m, off, size);
    if (pg->m.live) return;
    for (u32 i = 0; i < VB_PAGES; i++)
        if (&s_vpage[i] != pg && s_vpage[i].res && !s_vpage[i].m.live) {
            if (pg->mapped) CALL(pg->res, Unmap, 0, NULL);
            RELEASE(pg->res);
            pg->mapped = NULL; pg->m.nfr = 0;
            break;
        }
}

/* Data for a page the CPU does not write: staged, and copied there before
 * the batch's draws. A new range is named by no draw yet submitted, so one
 * copy before the list is in time for all of the batch's. */
static int eng_page_copy(u32 page, u32 off, const void* data, u32 bytes)
{
    u32 from;
    if (s_wb->copy_n >= ENG_MAX_COPIES || !eng_stage_copy(data, bytes, &from)) return 0;
    /* (the stage may have submitted: the batch is asked after it) */
    const LONG n = s_wb->copy_n;
    if (n >= ENG_MAX_COPIES) return 0;
    s_wb->copy[n].page = page; s_wb->copy[n].off = off; s_wb->copy[n].from = from; s_wb->copy[n].bytes = bytes;
    WriteRelease(&s_wb->copy_n, n + 1);
    return 1;
}

static u32 eng_buffer_wrap(void* user, void* data, u32 bytes)
{
    (void)user;
    if (!s_dev || !data || !bytes) return 0;
    /* The slot is taken when the data is in: a stage reservation or a page on
     * the way may submit, and that puts slots on the free list. */
    u32 slot;
    if (!s_buf_free_count && s_buf_count >= ENG_MAX_BUFS) return 0;
    /* D3D12 cannot read the engine's memory in place; it is copied into
     * upload-heap memory and, ownership being ours, freed here. */
    const u32 size = (bytes + 4095u) & ~4095u;
    u32 off = 0;
    u32 page = g_eng_vb_pages && size <= VB_PAGE_BYTES / 2 ? vb_page_take(size, &off) : 0;
    if (page) {
        if (s_vpage[page - 1].mapped) memcpy(s_vpage[page - 1].mapped + off, data, bytes);
        else if (!eng_page_copy(page, off, data, bytes)) { vb_page_done(page, off, size); page = 0; off = 0; }
    }
    if (page) {
        _aligned_free(data);
        s_stat_buf++;
        slot = s_buf_free_count ? s_buf_free[--s_buf_free_count] : s_buf_count++;
        s_buf[slot] = s_vpage[page - 1].res; s_buf_bytes[slot] = bytes; s_buf_retired[slot] = 0;
        s_buf_page[slot] = page; s_buf_off[slot] = off; s_buf_cap[slot] = size;
        return slot + 1;
    }
    const u32 cap = buf_class(bytes);
    ID3D12Resource* b = NULL;
    for (u32 i = 0; i < s_buf_pool_n; i++) {
        if (s_buf_pool[i].cap != cap) continue;
        b = s_buf_pool[i].res;
        s_buf_pool_bytes -= cap;
        s_buf_pool[i] = s_buf_pool[--s_buf_pool_n];
        break;
    }
    if (!b) b = make_buffer(D3D12_HEAP_TYPE_UPLOAD, cap, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!b) return 0;
    void* m = NULL; D3D12_RANGE nr = {0, 0};
    if (FAILED(CALL(b, Map, 0, &nr, &m))) { RELEASE(b); return 0; }
    memcpy(m, data, bytes);
    CALL(b, Unmap, 0, NULL);
    _aligned_free(data);
    s_stat_buf++;
    slot = s_buf_free_count ? s_buf_free[--s_buf_free_count] : s_buf_count++;
    s_buf[slot] = b; s_buf_bytes[slot] = bytes; s_buf_retired[slot] = 0;
    s_buf_page[slot] = 0; s_buf_off[slot] = 0; s_buf_cap[slot] = cap;
    return slot + 1;
}

static u64 s_buf_retired_fence[ENG_MAX_BUFS];
static u32 s_buf_ret[ENG_MAX_BUFS], s_buf_ret_n;   /* the retired ones */
static void eng_collect_retired_buffers(void)
{
    if (s_rec_count || !s_buf_ret_n) return;
    const u64 done = CALL0(s_fence, GetCompletedValue);
    if (done == UINT64_MAX) { s_ready = 0; return; }
    u32 keep = 0;
    for (u32 k = 0; k < s_buf_ret_n; k++) {
        const u32 i = s_buf_ret[k];
        if (s_buf_retired_fence[i] > done) { s_buf_ret[keep++] = i; continue; }
        s_buf_retired[i] = 0;
        if (s_buf_page[i]) {
            vb_page_done(s_buf_page[i], s_buf_off[i], s_buf_cap[i]);
            s_buf[i] = NULL; s_buf_page[i] = 0;
        } else if (g_eng_buf_pool && s_buf_pool_n < ENG_BUF_POOL && s_buf_pool_bytes + s_buf_cap[i] <= ENG_BUF_POOL_BYTES) {
            s_buf_pool[s_buf_pool_n].res = s_buf[i]; s_buf_pool[s_buf_pool_n].cap = s_buf_cap[i];
            s_buf_pool_n++; s_buf_pool_bytes += s_buf_cap[i];
            s_buf[i] = NULL;
        } else {
            RELEASE(s_buf[i]);
        }
        s_buf_free[s_buf_free_count++] = i;
    }
    s_buf_ret_n = keep;
}
static void eng_buffer_release(void* user, u32 h)
{
    (void)user;
    if (!h || h > s_buf_count || !s_buf[h - 1] || s_buf_retired[h - 1]) return;
    s_buf_retired[h - 1] = 1;
    s_buf_retired_fence[h - 1] = eng_retire_fence();
    s_buf_ret[s_buf_ret_n++] = h - 1;   /* (once each: at most the table) */
}

/* ---- window ---------------------------------------------------------------- */

/* The display the window is on: borderless and full screen cover that one,
 * and a window is centred on it. With several displays the primary is only
 * where a window starts by default -- moved to another (Win+Shift+arrow), or
 * started from a launcher that sat on another, the window's mode is laid out
 * for the one it is on, at that display's size and place on the desktop.
 * Before there is a window, the display is the one RSX_WINDOW_AT=<x>,<y>
 * names by a point of the desktop (a port's launcher: where its own window
 * was), else the primary. */
static HMONITOR s_monitor;      /* the display the mode was laid out for */
static RECT s_mon_rect;         /* its rectangle on the desktop */
static volatile LONG s_moved;   /* the window moved or the displays changed: look again (the pump) */

static HMONITOR eng_monitor(RECT* rc)
{
    HMONITOR m;
    if (s_hwnd) {
        m = MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST);
    } else {
        POINT at = {0, 0};
        DWORD how = MONITOR_DEFAULTTOPRIMARY;
        const char* e = getenv("RSX_WINDOW_AT");
        int x, y;
        if (e && sscanf(e, "%d,%d", &x, &y) == 2) { at.x = x; at.y = y; how = MONITOR_DEFAULTTONEAREST; }
        m = MonitorFromPoint(at, how);
    }
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (m && GetMonitorInfoA(m, &mi)) {
        *rc = mi.rcMonitor;
    } else {
        rc->left = rc->top = 0;
        rc->right = GetSystemMetrics(SM_CXSCREEN);
        rc->bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    return m;
}

/* Where a window of this outer size sits centred on the display. */
static void eng_centred(int w, int h, int* x, int* y)
{
    *x = s_mon_rect.left + ((s_mon_rect.right - s_mon_rect.left) - w) / 2;
    *y = s_mon_rect.top + ((s_mon_rect.bottom - s_mon_rect.top) - h) / 2;
    if (*x < s_mon_rect.left) *x = s_mon_rect.left;
    if (*y < s_mon_rect.top) *y = s_mon_rect.top;
}

/* The host's frame loop inside a modal loop (rsx_d3d12_set_modal_tick). */
static void (*s_modal_tick)(int may_wait);
static int s_modal_on, s_modal_in, s_modal_entered;
#define ENG_MODAL_TIMER 0x5052   /* the timer's id */
void rsx_d3d12_set_modal_tick(void (*fn)(int may_wait)) { s_modal_tick = fn; }
static void eng_modal_run(int may_wait)
{
    if (!s_modal_on || !s_modal_tick || s_modal_in) return;   /* never nested */
    s_modal_in = 1;
    s_modal_tick(may_wait);
    s_modal_in = 0;
}
/* 1 when this call started the modal state (and so must end it). */
static int eng_modal_begin(HWND hwnd)
{
    if (!s_modal_tick || s_modal_on) return 0;
    s_modal_on = 1;
    SetTimer(hwnd, ENG_MODAL_TIMER, USER_TIMER_MINIMUM, NULL);
    return 1;
}
static void eng_modal_end(HWND hwnd)
{
    s_modal_on = 0;
    KillTimer(hwnd, ENG_MODAL_TIMER);
}

static LRESULT CALLBACK eng_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    /* A system modal loop (moving or sizing, the window menu): keep the
     * host's frame loop going from inside it (rsx_d3d12_set_modal_tick).
     *  - The whole of DefWindowProc for a press on the caption or a border,
     *    and for SC_MOVE / SC_SIZE / the window menu, is bracketed (below);
     *    WM_ENTERSIZEMOVE / WM_ENTERMENULOOP start it otherwise. After a
     *    press on the caption Windows first waits about half a second for
     *    the mouse, taking no messages at all (neither timers nor sent ones:
     *    measured), so a mouse move is queued to end that wait at once.
     *  - The timer is USER_TIMER_MINIMUM (10 ms), but one call runs until a
     *    message comes in, so that is only the longest wait to start again
     *    while the mouse is held still.
     *  - While the mouse moves, input keeps coming and the timer, the lowest
     *    priority message, never does: each WM_WINDOWPOSCHANGED (the window
     *    has been moved) runs the loop until the next input, and WM_MOVING /
     *    WM_SIZING what is due without waiting (an outline drag has no
     *    WM_WINDOWPOSCHANGED until the end). */
    switch (msg) {
    case WM_ENTERSIZEMOVE:
    case WM_ENTERMENULOOP:
        s_modal_entered = eng_modal_begin(hwnd);
        break;
    case WM_EXITSIZEMOVE:
    case WM_EXITMENULOOP:
        if (s_modal_entered) { s_modal_entered = 0; eng_modal_end(hwnd); }
        break;
    case WM_TIMER:
        if (wp == ENG_MODAL_TIMER) { eng_modal_run(1); return 0; }
        break;
    case WM_MOVING:
    case WM_SIZING:
        eng_modal_run(0);
        break;
    }
    /* The mouse, for a port played with it (rsx_host_mouse.h); and Escape,
     * which closes the window unless such a port wants the key. */
    { intptr_t r = 0;
      if (rsx_host_mouse_message(hwnd, msg, (uintptr_t)wp, (intptr_t)lp, &r)) return (LRESULT)r; }
    switch (msg) {
    case WM_CLOSE:   s_window_closed = 1; DestroyWindow(hwnd); return 0;
    case WM_ACTIVATEAPP:
        if (wp && s_display == DISP_FULLSCREEN) s_fs_restore = 1;
        break;
    case WM_WINDOWPOSCHANGED:
        s_moved = 1;
        if (s_modal_on && !s_modal_in) {
            const LRESULT r = DefWindowProcA(hwnd, msg, wp, lp);   /* WM_MOVE / WM_SIZE first */
            eng_modal_run(1);
            return r;
        }
        break;
    case WM_DISPLAYCHANGE:
        s_moved = 1;
        break;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) { s_window_closed = 1; DestroyWindow(hwnd); }
        return 0;
    case WM_NCLBUTTONDOWN:   /* the caption or a border (not the caption's buttons) */
        if (wp != HTCAPTION && !(wp >= HTLEFT && wp <= HTBOTTOMRIGHT)) break;
        /* fall through */
    case WM_SYSCOMMAND:
        /* Alt or F10 alone opens the window menu, whose loop stops the game
         * and takes its keys. Alt+F4 and Alt+Tab do not come here. */
        if (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_KEYMENU) return 0;
        if (msg == WM_SYSCOMMAND && (wp & 0xFFF0) != SC_MOVE && (wp & 0xFFF0) != SC_SIZE &&
            (wp & 0xFFF0) != SC_MOUSEMENU) break;
        if (eng_modal_begin(hwnd)) {
            /* A press on the caption: DefWindowProc first waits, taking no
             * other messages, until the mouse moves or about half a second
             * passes (a click or a drag?). A mouse move already queued ends
             * that wait at once, and the move loop takes it from there. */
            if (msg == WM_NCLBUTTONDOWN && wp == HTCAPTION) PostMessageA(hwnd, WM_MOUSEMOVE, 0, 0);
            const LRESULT r = DefWindowProcA(hwnd, msg, wp, lp);   /* the modal loop runs in here */
            eng_modal_end(hwnd);
            return r;
        }
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* RSX_WINDOW_HIDDEN=1: everything is made and presented as always, but the window is never shown (test runs that must not
 * appear on the screen). RSX_SHOT_REQ=<file> takes pictures: when the file appears, the next presented frame, with
 * whatever the overlay drew, is written to <file>.raw (u32 width, u32 height, RGBA rows) and the file is removed. */
static int eng_hidden(void)
{
    static int h = -1; if (h < 0) { const char* e = getenv("RSX_WINDOW_HIDDEN"); h = e && *e && *e != '0'; }
    return h;
}
/* A window keeps the size the settings gave it: the swap chain does not
 * follow a border dragged or the window maximised, which blurred the picture. */
#define ENG_WS_WINDOW (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX)
#define ENG_WS_SHOWN (eng_hidden() ? 0u : WS_VISIBLE)
#define ENG_SWP_SHOWN (eng_hidden() ? (SWP_NOACTIVATE | SWP_HIDEWINDOW) : SWP_SHOWWINDOW)

static ID3D12Resource* s_shot; static u32 s_shot_cap, s_shot_w, s_shot_h; static int s_shot_due;
static int eng_shot_wanted(void)
{
    static const char* req; static int known;
    if (!known) { known = 1; req = getenv("RSX_SHOT_REQ"); if (req && !*req) req = NULL; }
    return req && GetFileAttributesA(req) != INVALID_FILE_ATTRIBUTES;
}

static HWND eng_create_window(u32 width, u32 height, const char* title)
{
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = eng_wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    /* The executable's icon resource (id 101 in the port's app.rc), when it
     * has one; the default application icon otherwise. */
    wc.hIcon = LoadIconA(GetModuleHandle(NULL), MAKEINTRESOURCEA(101));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = "ps3recomp_d3d12_engine";
    RegisterClassExA(&wc);
    SetThreadExecutionState(ES_CONTINUOUS | (eng_hidden() ? 0 : ES_DISPLAY_REQUIRED) | ES_SYSTEM_REQUIRED);
    if (s_display != DISP_WINDOWED) {
        /* A popup over the display: for borderless that is the whole of it
         * (no mode switch, so alt-tab and the flip model behave as in a
         * window); for exclusive full screen DXGI takes it from here. */
        return CreateWindowExA(0, "ps3recomp_d3d12_engine", title ? title : "ps3recomp (D3D12)",
                               WS_POPUP | ENG_WS_SHOWN, s_mon_rect.left, s_mon_rect.top, (int)width, (int)height,
                               NULL, NULL, GetModuleHandle(NULL), NULL);
    }
    RECT wr = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&wr, ENG_WS_WINDOW, FALSE);
    /* Where the system would put it, unless a launcher said which display. */
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (getenv("RSX_WINDOW_AT")) eng_centred(wr.right - wr.left, wr.bottom - wr.top, &x, &y);
    return CreateWindowExA(0, "ps3recomp_d3d12_engine", title ? title : "ps3recomp (D3D12)",
                           ENG_WS_WINDOW | ENG_WS_SHOWN, x, y,
                           wr.right - wr.left, wr.bottom - wr.top,
                           NULL, NULL, GetModuleHandle(NULL), NULL);
}

/* ---- helper shaders: present blit, depth resolve, depth pack --------------- */

#define RSX_D3D12_SHARPEN
#include "rsx_present_passes.h"

static const char kHelperHLSL[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint vid : SV_VertexID) {\n"
    "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "    VSOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
    "}\n"
    "Texture2D<float4> src : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "SamplerState smp_lin : register(s1);\n"
    "float4 ps_blit(VSOut i) : SV_Target { return src.Sample(smp, i.uv); }\n"
    "float4 ps_blit_lin(VSOut i) : SV_Target { return src.Sample(smp_lin, i.uv); }\n"
    /* Depth copies are texel for texel from the top-left corner: a copy
     * smaller than its depth target is the region the title's texture covers. */
    "Texture2D<float> dsrc : register(t0);\n"
    "float ps_depth(VSOut i) : SV_Target { return dsrc.Load(int3(i.pos.xy, 0)); }\n"
    /* The depth as the RSX's D24S8 word reads through an A8R8G8B8 texture:
     * A = depth[23:16], R = depth[15:8], G = depth[7:0], B = stencil. Lair
     * marks its characters in the stencil and keeps its camera motion blur
     * off them by that byte. */
    "Texture2D<uint2> ssrc : register(t1);\n"
    "float4 ps_pack(VSOut i) : SV_Target {\n"
    /* (round: 1.0 * 16777215 + 0.5 is 2^24 in a float, and the far plane
     * then packed as 0, the near one) */
    "    uint v = uint(round(saturate(dsrc.Load(int3(i.pos.xy, 0))) * 16777215.0));\n"
    "    uint s = ssrc.Load(int3(i.pos.xy, 0)).g;\n"
    "    return float4(float((v >> 8) & 255u), float(v & 255u), float(s & 255u), float((v >> 16) & 255u)) / 255.0;\n"
    "}\n"
    /* The same from an MSAA depth twin: its first sample. */
    "Texture2DMS<float> dms : register(t0);\n"
    "float ps_depth_ms(VSOut i) : SV_Target { return dms.Load(int2(i.pos.xy), 0); }\n"
    /* ... and as depth: the twin's first sample into the single-sampled
     * depth target, for a pass that is not multisampled. */
    "float ps_zcopy_ms(VSOut i) : SV_Depth { return dms.Load(int2(i.pos.xy), 0); }\n"
    "Texture2DMS<uint2> sms : register(t1);\n"
    "float4 ps_pack_ms(VSOut i) : SV_Target {\n"
    "    uint v = uint(round(saturate(dms.Load(int2(i.pos.xy), 0)) * 16777215.0));\n"
    "    uint s = sms.Load(int2(i.pos.xy), 0).g;\n"
    "    return float4(float((v >> 8) & 255u), float(v & 255u), float(s & 255u), float((v >> 16) & 255u)) / 255.0;\n"
    "}\n";

static ID3DBlob* eng_compile(const char* src, u32 len, const char* entry, const char* target, const char* what)
{
    ID3DBlob* b = NULL; ID3DBlob* e = NULL;
    HRESULT hr = D3DCompile(src, len, what, NULL, NULL, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &b, &e);
    if (FAILED(hr)) {
        static int n = 0;
        if (n < 32 && ++n)
            fprintf(stderr, "[rsx engine/d3d12] %s compile failed: %.900s\n", what,
                    e ? (const char*)CALL0(e, GetBufferPointer) : "no diagnostic");
        RELEASE(e);
        return NULL;
    }
    RELEASE(e);
    return b;
}

static ID3D12PipelineState* eng_helper_pso(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rt)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_helper_rootsig;
    pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd.PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = rt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    if (FAILED(hr)) fprintf(stderr, "[rsx engine/d3d12] helper pipeline failed: 0x%08lX\n", (long)hr);
    return pso;
}
/* As eng_helper_pso, laid over the target with premultiplied alpha (ONE,
 * INV_SRC_ALPHA). */
static ID3D12PipelineState* eng_helper_pso_over(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rt)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_helper_rootsig;
    pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd.PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
    b->BlendEnable = TRUE;
    b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOp = D3D12_BLEND_OP_ADD;
    b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b->LogicOp = D3D12_LOGIC_OP_NOOP;
    b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = rt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    if (FAILED(hr)) fprintf(stderr, "[rsx engine/d3d12] helper pipeline (over) failed: 0x%08lX\n", (long)hr);
    return pso;
}

/* ---- the pipeline-state list ------------------------------------------------
 *
 * The bytecode cache (eng_shader) saves the HLSL compile, but a pipeline
 * state is the driver's compile of that bytecode for one GPU -- tens of
 * milliseconds the first time a machine meets it -- and while the build runs
 * the draw that wanted it is skipped. The states themselves cannot travel;
 * the list of them can. Every guest pipeline state the engine builds is
 * written once to <PS3RECOMP_DXBC_CACHE>/pipelines.bin as a canonical record
 * (the programs by their DXBC checksum, the description's values, a sample
 * count above one masked to one with a flag), and at start-up workers at the
 * lowest priority build states using the last session's programs, in the
 * order the list met them, so a draw that first needs one finds it built. A title
 * ships the list its own play-throughs recorded; a player's sessions add
 * what they meet. The approach of UnleashedRecomp's precompiled pipelines
 * (recorded in development, built behind the boot logos, the user's options
 * masked out of the record), DXVK's state cache and RPCS3's pipeline cache.
 *
 * PS3RECOMP_PSO_LIST=0 neither records nor builds ahead; PS3RECOMP_PSO_PREWARM=0
 * records only. PS3RECOMP_PSO_PREWARM=all prebuilds the entire list.
 * PS3RECOMP_PSO_NATIVE=0 bypasses the local driver blobs in d3d12_native.
 * RSX_ASYNC_SHADERS=0 (the replays) disables this cache altogether. */
#define PSO_REC_WORDS 184
#define PSO_REC_MSAA  1u           /* w[0]: the state is also built multisampled */
#define PSO_TAB_SIZE  32768u       /* power of two */
typedef struct { u32 w[PSO_REC_WORDS]; } EngPsoRec;
typedef struct { u64 hash; EngPsoRec* rec; ID3D12PipelineState* pso; int native; } EngPsoSlot;
static const char kPsoMagic[8] = { 'R', 'S', 'X', 'P', 'S', 'O', 0, 1 };
static EngPsoSlot* s_pso_tab;
static u32 s_pso_n;
static SRWLOCK s_pso_lock = SRWLOCK_INIT;
static FILE* s_pso_file;
static EngPsoRec** s_pso_list;     /* the records as the file had them, in order */
static u32 s_pso_list_n;
static volatile LONG s_pso_next, s_pso_done, s_pso_built, s_pso_had, s_pso_missing, s_pso_quit;
static volatile LONG64 s_pso_busy_until;
static u32 s_pso_frame_records;
static HANDLE s_pso_manager, s_pso_stop;
static volatile LONG s_pso_warming;
static char s_pso_dir[1024];
static LARGE_INTEGER s_pso_t0;
static SRWLOCK s_pso_recent_lock = SRWLOCK_INIT;

/* A DXBC container's identity: the checksum in its header. */
static int pso_dxbc_id(const void* code, SIZE_T n, u32* out)
{
    const u8* b = (const u8*)code;
    if (!b || n < 20 || memcmp(b, "DXBC", 4)) return 0;
    memcpy(out, b + 4, 16);
    return 1;
}

/* The description's values as words; 0 for a state the list does not hold
 * (another root signature, stages beyond VS/PS, an input element other than
 * the guest layout's). */
static int pso_encode(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, EngPsoRec* r)
{
    memset(r, 0, sizeof *r);
    if (pd->pRootSignature != s_rootsig || pd->DS.BytecodeLength || pd->HS.BytecodeLength ||
        pd->GS.BytecodeLength || pd->StreamOutput.NumEntries || pd->CachedPSO.CachedBlobSizeInBytes ||
        pd->InputLayout.NumElements > 16)
        return 0;
    u32* w = r->w;
    u32 k = 1;
    if (!pso_dxbc_id(pd->VS.pShaderBytecode, pd->VS.BytecodeLength, w + k)) return 0;
    k += 4;
    if (!pso_dxbc_id(pd->PS.pShaderBytecode, pd->PS.BytecodeLength, w + k)) return 0;
    k += 4;
    w[k++] = pd->InputLayout.NumElements;
    for (u32 i = 0; i < 16; i++, k += 3) {
        if (i >= pd->InputLayout.NumElements) continue;
        const D3D12_INPUT_ELEMENT_DESC* e = &pd->InputLayout.pInputElementDescs[i];
        if (strcmp(e->SemanticName, "ATTR") || e->InputSlot ||
            e->InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA || e->InstanceDataStepRate)
            return 0;
        w[k] = e->SemanticIndex; w[k + 1] = (u32)e->Format; w[k + 2] = e->AlignedByteOffset;
    }
    const D3D12_BLEND_DESC* bd = &pd->BlendState;
    w[k++] = (u32)bd->AlphaToCoverageEnable; w[k++] = (u32)bd->IndependentBlendEnable;
    for (int i = 0; i < 8; i++) {
        const D3D12_RENDER_TARGET_BLEND_DESC* t = &bd->RenderTarget[i];
        w[k++] = (u32)t->BlendEnable; w[k++] = (u32)t->LogicOpEnable;
        w[k++] = (u32)t->SrcBlend; w[k++] = (u32)t->DestBlend; w[k++] = (u32)t->BlendOp;
        w[k++] = (u32)t->SrcBlendAlpha; w[k++] = (u32)t->DestBlendAlpha; w[k++] = (u32)t->BlendOpAlpha;
        w[k++] = (u32)t->LogicOp; w[k++] = t->RenderTargetWriteMask;
    }
    w[k++] = pd->SampleMask;
    const D3D12_RASTERIZER_DESC* rd = &pd->RasterizerState;
    w[k++] = (u32)rd->FillMode; w[k++] = (u32)rd->CullMode; w[k++] = (u32)rd->FrontCounterClockwise;
    w[k++] = (u32)rd->DepthBias;
    memcpy(&w[k++], &rd->DepthBiasClamp, 4); memcpy(&w[k++], &rd->SlopeScaledDepthBias, 4);
    w[k++] = (u32)rd->DepthClipEnable; w[k++] = (u32)rd->MultisampleEnable; w[k++] = (u32)rd->AntialiasedLineEnable;
    w[k++] = rd->ForcedSampleCount; w[k++] = (u32)rd->ConservativeRaster;
    const D3D12_DEPTH_STENCIL_DESC* ds = &pd->DepthStencilState;
    w[k++] = (u32)ds->DepthEnable; w[k++] = (u32)ds->DepthWriteMask; w[k++] = (u32)ds->DepthFunc;
    w[k++] = (u32)ds->StencilEnable; w[k++] = ds->StencilReadMask; w[k++] = ds->StencilWriteMask;
    const D3D12_DEPTH_STENCILOP_DESC* f[2] = { &ds->FrontFace, &ds->BackFace };
    for (int i = 0; i < 2; i++) {
        w[k++] = (u32)f[i]->StencilFailOp; w[k++] = (u32)f[i]->StencilDepthFailOp;
        w[k++] = (u32)f[i]->StencilPassOp; w[k++] = (u32)f[i]->StencilFunc;
    }
    w[k++] = (u32)pd->IBStripCutValue; w[k++] = (u32)pd->PrimitiveTopologyType; w[k++] = pd->NumRenderTargets;
    for (int i = 0; i < 8; i++) w[k++] = (u32)pd->RTVFormats[i];
    w[k++] = (u32)pd->DSVFormat; w[k++] = pd->SampleDesc.Count; w[k++] = pd->SampleDesc.Quality;
    w[k++] = pd->NodeMask; w[k++] = (u32)pd->Flags;
    return k <= PSO_REC_WORDS;
}

/* The description back from a record; the programs and the input elements
 * are the caller's. */
static void pso_decode(const EngPsoRec* r, ID3DBlob* vs, ID3DBlob* ps, D3D12_INPUT_ELEMENT_DESC* il,
                       D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
{
    const u32* w = r->w;
    u32 k = 9;
    memset(pd, 0, sizeof *pd);
    pd->pRootSignature = s_rootsig;
    pd->VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd->VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd->PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd->PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd->InputLayout.NumElements = w[k++];
    pd->InputLayout.pInputElementDescs = pd->InputLayout.NumElements ? il : NULL;
    for (u32 i = 0; i < 16; i++, k += 3) {
        memset(&il[i], 0, sizeof il[i]);
        il[i].SemanticName = "ATTR"; il[i].SemanticIndex = w[k]; il[i].Format = (DXGI_FORMAT)w[k + 1];
        il[i].AlignedByteOffset = w[k + 2]; il[i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    }
    D3D12_BLEND_DESC* bd = &pd->BlendState;
    bd->AlphaToCoverageEnable = (BOOL)w[k++]; bd->IndependentBlendEnable = (BOOL)w[k++];
    for (int i = 0; i < 8; i++) {
        D3D12_RENDER_TARGET_BLEND_DESC* t = &bd->RenderTarget[i];
        t->BlendEnable = (BOOL)w[k++]; t->LogicOpEnable = (BOOL)w[k++];
        t->SrcBlend = (D3D12_BLEND)w[k++]; t->DestBlend = (D3D12_BLEND)w[k++]; t->BlendOp = (D3D12_BLEND_OP)w[k++];
        t->SrcBlendAlpha = (D3D12_BLEND)w[k++]; t->DestBlendAlpha = (D3D12_BLEND)w[k++];
        t->BlendOpAlpha = (D3D12_BLEND_OP)w[k++]; t->LogicOp = (D3D12_LOGIC_OP)w[k++];
        t->RenderTargetWriteMask = (UINT8)w[k++];
    }
    pd->SampleMask = w[k++];
    D3D12_RASTERIZER_DESC* rd = &pd->RasterizerState;
    rd->FillMode = (D3D12_FILL_MODE)w[k++]; rd->CullMode = (D3D12_CULL_MODE)w[k++];
    rd->FrontCounterClockwise = (BOOL)w[k++]; rd->DepthBias = (INT)w[k++];
    memcpy(&rd->DepthBiasClamp, &w[k++], 4); memcpy(&rd->SlopeScaledDepthBias, &w[k++], 4);
    rd->DepthClipEnable = (BOOL)w[k++]; rd->MultisampleEnable = (BOOL)w[k++]; rd->AntialiasedLineEnable = (BOOL)w[k++];
    rd->ForcedSampleCount = w[k++]; rd->ConservativeRaster = (D3D12_CONSERVATIVE_RASTERIZATION_MODE)w[k++];
    D3D12_DEPTH_STENCIL_DESC* ds = &pd->DepthStencilState;
    ds->DepthEnable = (BOOL)w[k++]; ds->DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)w[k++];
    ds->DepthFunc = (D3D12_COMPARISON_FUNC)w[k++]; ds->StencilEnable = (BOOL)w[k++];
    ds->StencilReadMask = (UINT8)w[k++]; ds->StencilWriteMask = (UINT8)w[k++];
    D3D12_DEPTH_STENCILOP_DESC* f[2] = { &ds->FrontFace, &ds->BackFace };
    for (int i = 0; i < 2; i++) {
        f[i]->StencilFailOp = (D3D12_STENCIL_OP)w[k++]; f[i]->StencilDepthFailOp = (D3D12_STENCIL_OP)w[k++];
        f[i]->StencilPassOp = (D3D12_STENCIL_OP)w[k++]; f[i]->StencilFunc = (D3D12_COMPARISON_FUNC)w[k++];
    }
    pd->IBStripCutValue = (D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)w[k++];
    pd->PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)w[k++]; pd->NumRenderTargets = w[k++];
    for (int i = 0; i < 8; i++) pd->RTVFormats[i] = (DXGI_FORMAT)w[k++];
    pd->DSVFormat = (DXGI_FORMAT)w[k++]; pd->SampleDesc.Count = w[k++]; pd->SampleDesc.Quality = w[k++];
    pd->NodeMask = w[k++]; pd->Flags = (D3D12_PIPELINE_STATE_FLAGS)w[k++];
}

/* w[0] is the record's flags, not its identity. */
static u64 pso_hash(const EngPsoRec* r)
{
    return fnv1a64(r->w + 1, (u32)sizeof r->w - 4u, 1469598103934665603ull);
}

/* The slot holding r, or the empty one it would go in (NULL: the table is
 * full). Under s_pso_lock. */
static EngPsoSlot* pso_slot(const EngPsoRec* r, u64 h)
{
    for (u32 i = (u32)(h ^ (h >> 31)) & (PSO_TAB_SIZE - 1u), n = 0; n < PSO_TAB_SIZE; i = (i + 1u) & (PSO_TAB_SIZE - 1u), n++) {
        EngPsoSlot* s = &s_pso_tab[i];
        if (!s->rec) return s_pso_n + 1u < PSO_TAB_SIZE ? s : NULL;
        if (s->hash == h && !memcmp(s->rec->w + 1, r->w + 1, sizeof r->w - 4u)) return s;
    }
    return NULL;
}

/* r into the table (a copy) unless it is there; its slot, or NULL. Under the lock. */
static EngPsoSlot* pso_put(const EngPsoRec* r, int* added)
{
    const u64 h = pso_hash(r);
    EngPsoSlot* s = pso_slot(r, h);
    *added = 0;
    if (!s || s->rec) return s;
    EngPsoRec* c = (EngPsoRec*)malloc(sizeof *c);
    if (!c) return NULL;
    *c = *r;
    s->hash = h; s->rec = c; s->pso = NULL;
    s_pso_n++;
    *added = 1;
    return s;
}

static void pso_append(const EngPsoRec* r)
{
    if (!s_pso_file) return;
    if (fwrite(r->w, sizeof r->w, 1, s_pso_file) == 1) fflush(s_pso_file);
}

/* GetCachedBlob data belongs to one machine and driver. Keep it separate
 * from the portable list and DXBC. Eight ways per set across 16,384 slots
 * prevent cross-level evictions on large campaigns (~5k+ PSOs in Lair).
 * The shader IDs are part of the descriptor, and the root signature is
 * part of the device identity. Only the non-identity flags (w[0]) differ
 * between a record and its stored key. */
#define PSO_NATIVE_MAX (256u * 1024u)
#define PSO_NATIVE_SLOTS 16384u
#define PSO_NATIVE_WAYS 8u
typedef struct {
    u64 version, device, digest;
    u32 bytes, state[PSO_REC_WORDS - 1u];
} PsoNativeHeader;
static u64 s_pso_device;
static int s_native_on;
static EngPsoSlot* s_native_queue[PSO_TAB_SIZE];
static u32 s_native_n;
static volatile LONG s_native_hits, s_native_rejected;

static void pso_native_path(char* path, u64 hash, u32 way)
{
    const u32 first = (u32)(hash ^ (hash >> 32)) & (PSO_NATIVE_SLOTS - 1u);
    snprintf(path, 1100, "%s/d3d12_native/%04x.bin", s_pso_dir, first ^ (way * (PSO_NATIVE_SLOTS / PSO_NATIVE_WAYS)));
}

/* Only the manager writes these files, always filling the first hole.
 * Repair the matching slot, or evict the oldest write in a full set.
 * Hits never need to touch the timestamps. */
static void pso_native_destination(char* path, const EngPsoSlot* s)
{
    FILETIME oldest = {0};
    u32 victim = 0;
    for (u32 way = 0; way < PSO_NATIVE_WAYS; way++) {
        pso_native_path(path, s->hash, way);
        WIN32_FILE_ATTRIBUTE_DATA attr;
        if (!GetFileAttributesExA(path, GetFileExInfoStandard, &attr)) return;
        FILE* f = fopen(path, "rb");
        if (!f) return;
        PsoNativeHeader h;
        const int replace = fread(&h, sizeof h, 1, f) != 1 || h.version != 1 || h.device != s_pso_device ||
                            !memcmp(h.state, s->rec->w + 1, sizeof h.state);
        fclose(f);
        if (replace) return;
        if (!way || CompareFileTime(&attr.ftLastWriteTime, &oldest) < 0) {
            oldest = attr.ftLastWriteTime;
            victim = way;
        }
    }
    pso_native_path(path, s->hash, victim);
}

/* Time only demand misses. The background catalogue and draws using a
 * published state need no extra clock reads. */
static double pso_clock_ms(void)
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart * 1000.0 / (double)frequency.QuadPart;
}

static HRESULT pso_driver_create(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, const EngPsoRec* rec,
                                 ID3D12PipelineState** out, int* hit, int cached_only, double* driver_start)
{
    *hit = 0;
    if (s_native_on && rec) {
        const u64 hash = pso_hash(rec);
        for (u32 way = 0; way < PSO_NATIVE_WAYS; way++) {
            char path[1100]; pso_native_path(path, hash, way);
            FILE* f = fopen(path, "rb");
            if (!f) break;
            PsoNativeHeader h;
            void* data = NULL;
            if (fread(&h, sizeof h, 1, f) == 1 && h.version == 1 && h.device == s_pso_device &&
                h.bytes && h.bytes <= PSO_NATIVE_MAX && !memcmp(h.state, rec->w + 1, sizeof h.state)) {
                data = malloc(h.bytes);
                if (data && (fread(data, 1, h.bytes, f) != h.bytes || fgetc(f) != EOF ||
                             fnv1a64(data, h.bytes, hash) != h.digest)) {
                    free(data); data = NULL;
                }
            }
            fclose(f);
            if (data) {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC cached = *pd;
                cached.CachedPSO.pCachedBlob = data;
                cached.CachedPSO.CachedBlobSizeInBytes = h.bytes;
                if (driver_start) *driver_start = pso_clock_ms();
                const HRESULT hr = CALL(s_dev, CreateGraphicsPipelineState, &cached, &IID_ID3D12PipelineState, (void**)out);
                free(data);
                if (SUCCEEDED(hr)) { *hit = 1; InterlockedIncrement(&s_native_hits); return hr; }
                /* The driver is the final authority on its opaque format. */
                InterlockedIncrement(&s_native_rejected);
                break;
            }
        }
    }
    if (cached_only) return E_FAIL;
    /* On rejection the driver time includes both attempts. */
    if (driver_start && !*driver_start) *driver_start = pso_clock_ms();
    return CALL(s_dev, CreateGraphicsPipelineState, pd, &IID_ID3D12PipelineState, (void**)out);
}

/* Queue only states the title actually asked for. Slots, their state objects
 * and the descriptor words after w[0] live until the manager has joined. */
static void pso_native_request(EngPsoSlot* s)
{
    if (!s_native_on || !s) return;
    AcquireSRWLockExclusive(&s_pso_recent_lock);
    if (!s->native) { s->native = 1; s_native_queue[s_native_n++] = s; }
    ReleaseSRWLockExclusive(&s_pso_recent_lock);
}

/* The background threads run at the lowest priority, but not inside the
 * driver: a build can hold a lock there that the others need, and on a busy
 * PC a lowest-priority thread may get no processor time to let it go. A scene
 * then lacks its new states: once the sky of asylia_4city, for 37 seconds. */
static void pso_driver_enter(void) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); }
static void pso_driver_leave(void) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST); }

static void pso_native_save(u32* saved)
{
    AcquireSRWLockShared(&s_pso_recent_lock);
    const u32 n = s_native_n;
    ReleaseSRWLockShared(&s_pso_recent_lock);
    while (*saved < n && !s_pso_quit) {
        EngPsoSlot* s = s_native_queue[(*saved)++];
        ID3DBlob* b = NULL;
        pso_driver_enter();
        const HRESULT got = CALL(s->pso, GetCachedBlob, &b);
        pso_driver_leave();
        if (FAILED(got) || !b) continue;
        const SIZE_T size = CALL0(b, GetBufferSize);
        if (size && size <= PSO_NATIVE_MAX) {
            const void* data = CALL0(b, GetBufferPointer);
            PsoNativeHeader h = { 1, s_pso_device, fnv1a64(data, (u32)size, s->hash), (u32)size };
            memcpy(h.state, s->rec->w + 1, sizeof h.state);
            char path[1100], tmp[1152]; pso_native_destination(path, s);
            snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, GetCurrentProcessId());
            FILE* f = fopen(tmp, "wb");
            if (f) {
                int complete = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(data, 1, size, f) == size;
                if (fclose(f) || !complete || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
                    remove(tmp);
            }
        }
        RELEASE(b);
    }
}

/* CreateGraphicsPipelineState for a guest pipeline, through the list: a state
 * built ahead is handed out (a reference of its own), and a new one is built
 * and recorded. */
static HRESULT eng_create_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, ID3D12PipelineState** out)
{
    EngPsoRec r;
    const int listed = s_pso_tab && pso_encode(pd, &r);
    if (listed) {
        AcquireSRWLockShared(&s_pso_lock);
        EngPsoSlot* s = pso_slot(&r, pso_hash(&r));
        ID3D12PipelineState* got = s && s->rec ? s->pso : NULL;
        if (got) { CALL0(got, AddRef); pso_native_request(s); }
        ReleaseSRWLockShared(&s_pso_lock);
        if (got) { *out = got; return S_OK; }
    }
    int hit;
    const double start = pso_clock_ms();
    double driver = 0.0;
    const HRESULT hr = pso_driver_create(pd, listed ? &r : NULL, out, &hit, 0, &driver);
    const double end = pso_clock_ms();
    if (end - start >= 20.0) {
        extern uint32_t g_rsx_engine_frame;
        const int keyed = listed || pso_encode(pd, &r);
        fprintf(stderr, "[pso-slow] frame %u thread %lu state %016llx vs %08x ps %08x samples %u: "
                        "native %s %.1f ms, driver %.1f ms (hr %08lx)\n",
                g_rsx_engine_frame, GetCurrentThreadId(), keyed ? (unsigned long long)pso_hash(&r) : 0ull,
                keyed ? r.w[1] : 0u, keyed ? r.w[5] : 0u, pd->SampleDesc.Count,
                hit ? "hit" : listed && s_native_on ? "miss" : "off",
                driver - start, end - driver, (unsigned long)hr);
    }
    if (!listed || FAILED(hr)) return hr;
    /* The state as built, so that the same description is not built twice,
     * then the canonical record: a multisampled build is listed as its
     * single-sampled form with the flag, the sample count being the player's. */
    AcquireSRWLockExclusive(&s_pso_lock);
    int added;
    EngPsoSlot* s = pso_put(&r, &added);
    if (s && !s->pso) { s->pso = *out; s->native = hit; CALL0(*out, AddRef); }
    pso_native_request(s);
    if (pd->SampleDesc.Count > 1) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = *pd;
        one.SampleDesc.Count = 1; one.SampleDesc.Quality = 0; one.RasterizerState.MultisampleEnable = FALSE;
        if (pso_encode(&one, &r)) {
            s = pso_put(&r, &added);
            if (s && (added || !(s->rec->w[0] & PSO_REC_MSAA))) {
                s->rec->w[0] |= PSO_REC_MSAA;
                pso_append(s->rec);
            }
        }
    } else if (added) {
        pso_append(&r);
    }
    ReleaseSRWLockExclusive(&s_pso_lock);
    return hr;
}

/* The programs the list names, by checksum: the bytecode cache's files (read
 * on first use) and the engine's own snapshot-copy shader. */
typedef struct PsoProg {
    u32 id[4];
    u32 history;
    char* path;
    ID3DBlob* blob;
    SRWLOCK lock;
    struct PsoProg* next;
} PsoProg;
static PsoProg* s_pso_prog;
static u32 s_pso_prog_n;
#define PSO_PROG_BUCKETS 4096u
static PsoProg* s_pso_prog_heads[PSO_PROG_BUCKETS];

/* The scan can move the array. Link it only once it is final, before any
 * workers start. Reverse insertion keeps the first file for duplicate IDs. */
static void pso_programs_index(void)
{
    memset(s_pso_prog_heads, 0, sizeof s_pso_prog_heads);
    for (u32 i = s_pso_prog_n; i; i--) {
        PsoProg* p = &s_pso_prog[i - 1u];
        const u32 bucket = p->id[0] & (PSO_PROG_BUCKETS - 1u);
        InitializeSRWLock(&p->lock);
        p->next = s_pso_prog_heads[bucket];
        s_pso_prog_heads[bucket] = p;
    }
}

/* Prewarm and on-demand creation share the disk cache. An interrupted
 * write can leave a valid checksum header followed by a partial program.
 * Treat it as a miss before giving the bytecode to the driver. */
static ID3DBlob* eng_read_dxbc(const char* path, const u32* expected_id)
{
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    ID3DBlob* blob = NULL;
    u32 header[8];
    if (fread(header, 1, sizeof header, f) == sizeof header &&
        !memcmp(header, "DXBC", 4) &&
        (!expected_id || !memcmp(header + 1, expected_id, 16)) &&
        header[6] >= sizeof header && header[7] && header[7] <= (header[6] - sizeof header) / 4 &&
        !fseek(f, 0, SEEK_END) && ftell(f) == (long long)header[6] &&
        !fseek(f, 0, SEEK_SET) && SUCCEEDED(D3DCreateBlob(header[6], &blob))) {
        if (fread(CALL0(blob, GetBufferPointer), 1, header[6], f) != header[6]) RELEASE(blob);
    }
    fclose(f);
    return blob;
}

static PsoProg* pso_program_find(const u32* id)
{
    const u32 bucket = id[0] & (PSO_PROG_BUCKETS - 1u);
    for (PsoProg* p = s_pso_prog_heads[bucket]; p; p = p->next) {
        if (!memcmp(p->id, id, 16)) return p;
    }
    return NULL;
}

static ID3DBlob* pso_program(const u32* id)
{
    PsoProg* p = pso_program_find(id);
    if (!p) return NULL;
    /* Only requests for this program need to wait for its first read. */
    AcquireSRWLockExclusive(&p->lock);
    if (!p->blob && p->path) {
        p->blob = eng_read_dxbc(p->path, id);
        free(p->path); p->path = NULL;
    }
    ID3DBlob* b = p->blob;
    ReleaseSRWLockExclusive(&p->lock);
    return b;
}

/* A cache spanning many scenes can contain thousands of programs. Keep a
 * bounded list of programs actually requested, not speculative builds.
 * The filename is reconstructed from a stage and key, never taken from
 * disk. A hint only schedules work: eng_read_dxbc still validates the ID
 * and a corrupt or missing file leaves the ordinary load path in charge. */
#define PSO_RECENT_MAX 2048u
/* One bit per launch, newest first. Older files left this word zero. */
#define PSO_HISTORY_MASK 7u
typedef struct { u32 id[4]; u64 key; u32 stage, history; } PsoRecent;
static const char kPsoRecentMagic[8] = { 'R','S','X','R','E','C',0,1 };
static PsoRecent s_pso_recent[PSO_RECENT_MAX];
static u32 s_pso_recent_n;
static PsoRecent s_pso_prior[PSO_RECENT_MAX];
static u32 s_pso_prior_n;
static volatile LONG s_pso_recent_ready;

/* The recent rows and program array have matching indices. The manager
 * publishes them only after the last possible realloc. Reuse validated
 * DXBC without waiting for a prewarm worker to finish a disk read. */
static ID3DBlob* pso_recent_blob(const char* dir, int stage, u64 key)
{
    const LONG n = ReadAcquire(&s_pso_recent_ready);
    if (!n || strcmp(dir, s_pso_dir)) return NULL;
    for (LONG i = 0; i < n; i++) {
        if (s_pso_prior[i].key != key || s_pso_prior[i].stage != (u32)stage) continue;
        PsoProg* p = &s_pso_prog[i];
        if (!TryAcquireSRWLockShared(&p->lock)) return NULL;
        ID3DBlob* blob = p->blob;
        if (blob) CALL0(blob, AddRef);
        ReleaseSRWLockShared(&p->lock);
        return blob;
    }
    return NULL;
}

static void pso_note_program(ID3DBlob* b, int stage, u64 key)
{
    if (!s_pso_manager || !b) return;
    PsoRecent r = {0};
    if (!pso_dxbc_id(CALL0(b, GetBufferPointer), CALL0(b, GetBufferSize), r.id)) return;
    r.key = key; r.stage = (u32)stage;
    AcquireSRWLockExclusive(&s_pso_recent_lock);
    if (s_pso_recent_n < PSO_RECENT_MAX) s_pso_recent[s_pso_recent_n++] = r;
    ReleaseSRWLockExclusive(&s_pso_recent_lock);
}

static int pso_recent_load(const char* dir)
{
    char path[1100], magic[8];
    snprintf(path, sizeof path, "%s/pipelines.recent", dir);
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    if (fread(magic, 1, 8, f) == 8 && !memcmp(magic, kPsoRecentMagic, 8)) {
        s_pso_prog = (PsoProg*)calloc(PSO_RECENT_MAX, sizeof *s_pso_prog);
        PsoRecent r;
        for (u32 i = 0; s_pso_prog && i < PSO_RECENT_MAX && fread(&r, sizeof r, 1, f) == 1; i++) {
            if (r.stage > 1 || r.history > PSO_HISTORY_MASK) continue;
            if (!r.history) r.history = 1;
            s_pso_prior[s_pso_prior_n++] = r;
            snprintf(path, sizeof path, "%s/%s_%016llx.dxbc", dir,
                     r.stage ? "fp" : "vp", (unsigned long long)r.key);
            PsoProg* p = &s_pso_prog[s_pso_prog_n++];
            memcpy(p->id, r.id, sizeof r.id);
            p->history = r.history;
            p->path = _strdup(path);
        }
    }
    fclose(f);
    return s_pso_prog_n != 0;
}

static void pso_recent_save(const char* dir, u32* saved)
{
    /* Published entries never change. Don't hold up a shader load for I/O. */
    AcquireSRWLockShared(&s_pso_recent_lock);
    const u32 n = s_pso_recent_n;
    ReleaseSRWLockShared(&s_pso_recent_lock);
    if (n == *saved || n < 16) return;   /* keep the prior scene through boot */
    /* Rebuild from the immutable startup snapshot, so repeated checkpoints
     * never age out a scene during one run. Current requests have first
     * claim on space. Use the same checksum index as the prewarm workers. */
    PsoRecent merged[PSO_RECENT_MAX];
    u8 seen[PSO_RECENT_MAX] = {0};
    u32 count = 0;
    for (u32 i = 0; i < n; i++) {
        PsoRecent r = s_pso_recent[i];
        r.history = 1;
        PsoProg* p = s_pso_prior_n ? pso_program_find(r.id) : NULL;
        if (p && (u32)(p - s_pso_prog) < s_pso_prior_n) {
            const u32 j = (u32)(p - s_pso_prog);
            seen[j] = 1;
            r.history |= (p->history << 1) & PSO_HISTORY_MASK;
        }
        merged[count++] = r;
    }
    for (u32 i = 0; i < s_pso_prior_n && count < PSO_RECENT_MAX; i++) {
        PsoRecent r = s_pso_prior[i];
        r.history = (r.history << 1) & PSO_HISTORY_MASK;
        if (r.history && !seen[i]) merged[count++] = r;
    }
    char path[1100], tmp[1152];
    snprintf(path, sizeof path, "%s/pipelines.recent", dir);
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, GetCurrentProcessId());
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    int complete = fwrite(kPsoRecentMagic, 1, 8, f) == 8 &&
                   fwrite(merged, sizeof *merged, count, f) == count;
    if (fclose(f) || !complete || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
        remove(tmp);
    else *saved = n;
}

static void pso_programs_scan(const char* dir)
{
    char pat[1024];
    snprintf(pat, sizeof pat, "%s/*.dxbc", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    u32 cap = 0;
    for (BOOL more = h != INVALID_HANDLE_VALUE; more && !s_pso_quit; more = FindNextFileA(h, &fd)) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, fd.cFileName);
        u8 head[20];
        FILE* f = fopen(path, "rb");
        if (!f) continue;
        const size_t got = fread(head, 1, sizeof head, f);
        fclose(f);
        u32 id[4];
        if (got != sizeof head || !pso_dxbc_id(head, sizeof head, id)) continue;
        if (s_pso_prog_n == cap) {
            cap = cap ? cap * 2 : 2048;
            PsoProg* np = (PsoProg*)realloc(s_pso_prog, cap * sizeof *np);
            if (!np) break;
            s_pso_prog = np;
        }
        PsoProg* p = &s_pso_prog[s_pso_prog_n++];
        memcpy(p->id, id, 16); p->path = _strdup(path); p->blob = NULL;
    }
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
}

static void pso_snapshot_program(void)
{
    /* The engine's own program (eng_copy_pso_build's), compiled at start-up. */
    u32 id[4];
    if (!s_snap_copy_ps ||
        !pso_dxbc_id(CALL0(s_snap_copy_ps, GetBufferPointer), CALL0(s_snap_copy_ps, GetBufferSize), id))
        return;
    PsoProg* np = (PsoProg*)realloc(s_pso_prog, (s_pso_prog_n + 1u) * sizeof *np);
    if (!np) return;
    s_pso_prog = np;
    PsoProg* p = &s_pso_prog[s_pso_prog_n++];
    p->history = PSO_HISTORY_MASK;
    memcpy(p->id, id, 16); p->path = NULL; p->blob = s_snap_copy_ps; CALL0(s_snap_copy_ps, AddRef);
}

/* Build one listed state (and its multisampled form when the player has
 * MSAA on) unless something built it first. */
static void pso_build(const EngPsoRec* rec, int cached_only)
{
    ID3DBlob* vs = pso_program(rec->w + 1);
    ID3DBlob* ps = pso_program(rec->w + 5);
    if (!vs || !ps) { InterlockedIncrement(&s_pso_missing); return; }
    for (int ms = 0; ms < 2; ms++) {
        D3D12_INPUT_ELEMENT_DESC il[16];
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
        pso_decode(rec, vs, ps, il, &pd);
        if (ms) {
            /* The count asked for, not s_ms_n: the engine applies it at its
             * first frame, after these builds have begun. */
            const int m = rsx_aa_mode();
            const u32 n = (m == 2 || m == 4 || m == 8) ? (u32)m : 1u;
            if (n <= 1) break;
            /* Demand creation can add this flag while prewarming. */
            AcquireSRWLockShared(&s_pso_lock);
            const u32 flags = rec->w[0];
            ReleaseSRWLockShared(&s_pso_lock);
            if (!(flags & PSO_REC_MSAA)) break;
            pd.SampleDesc.Count = n; pd.SampleDesc.Quality = 0; pd.RasterizerState.MultisampleEnable = TRUE;
        }
        EngPsoRec r;
        if (!pso_encode(&pd, &r)) continue;
        AcquireSRWLockShared(&s_pso_lock);
        EngPsoSlot* s = pso_slot(&r, pso_hash(&r));
        const int have = s && s->rec && s->pso;
        ReleaseSRWLockShared(&s_pso_lock);
        if (have) { InterlockedIncrement(&s_pso_had); continue; }
        ID3D12PipelineState* pso = NULL;
        int hit;
        pso_driver_enter();
        const HRESULT made = pso_driver_create(&pd, &r, &pso, &hit, cached_only, NULL);
        pso_driver_leave();
        if (FAILED(made)) continue;
        AcquireSRWLockExclusive(&s_pso_lock);
        int added;
        s = pso_put(&r, &added);
        if (s && !s->pso) { s->pso = pso; s->native = hit; pso = NULL; InterlockedIncrement(&s_pso_built); }
        ReleaseSRWLockExclusive(&s_pso_lock);
        RELEASE(pso);   /* another thread's build won */
    }
}

/* Only pair shaders that were actually present together. Within the
 * latest scene, prioritize pairs seen across launches. For older scenes
 * reuse native blobs only, avoiding speculative cold driver builds. */
static u32 s_pso_cached_only_from;
static void pso_recent_select(void)
{
    u32 frequent = 0, current = 0, n = 0;
    for (u32 i = 0; i < s_pso_list_n; i++) {
        EngPsoRec* r = s_pso_list[i];
        PsoProg* vs = pso_program_find(r->w + 1);
        PsoProg* ps = pso_program_find(r->w + 5);
        if (!vs || !ps) continue;
        const u32 both = vs->history & ps->history;
        if (both & 1u) {
            if (current < n) s_pso_list[n] = s_pso_list[current];
            if (both > 1u) {
                if (frequent < current) s_pso_list[current] = s_pso_list[frequent];
                s_pso_list[frequent++] = r;
            } else s_pso_list[current] = r;
            current++;
            n++;
        } else if (both && s_native_on) s_pso_list[n++] = r;
    }
    s_pso_cached_only_from = current;
    s_pso_list_n = n;
}

int rsx_draw_engine_builds_open(void);   /* rsx_draw_engine.c */
void rsx_use_every_core(void);           /* rsx_draw_engine.c */
static DWORD WINAPI pso_prewarm_worker(LPVOID arg)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    rsx_use_every_core();
    for (;;) {
        /* What a scene on the screen is waiting for goes first: the driver builds a few at a time, whoever asks. */
        while (!s_pso_quit && rsx_draw_engine_builds_open()) Sleep(4);
        if (s_pso_quit || ReadAcquire(&s_pso_next) >= (LONG)s_pso_list_n) break;
        /* Thread priority alone doesn't stop background builds contending
         * inside the driver. Keep one worker going during heavy frames and
         * let the others catch up on menus, movies and loading screens. */
        if (arg && GetTickCount64() < (ULONGLONG)InterlockedCompareExchange64(&s_pso_busy_until, 0, 0)) {
            Sleep(20);
            continue;
        }
        const LONG i = InterlockedIncrement(&s_pso_next) - 1;
        if (i >= (LONG)s_pso_list_n) break;
        pso_build(s_pso_list[i], (u32)i >= s_pso_cached_only_from);
        if (InterlockedIncrement(&s_pso_done) == (LONG)s_pso_list_n) {
            LARGE_INTEGER t1, f; QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
            fprintf(stderr, "[rsx engine/d3d12] pipeline list: %ld states built ahead in %.1f s (%ld were built already, "
                            "%ld entries named a program the cache does not have, %ld native hits, %ld rejected)\n",
                    (long)s_pso_built, (double)(t1.QuadPart - s_pso_t0.QuadPart) / (double)f.QuadPart,
                    (long)s_pso_had, (long)s_pso_missing, (long)s_native_hits, (long)s_native_rejected);
        }
    }
    return 0;
}

/* Keep directory enumeration, file reads, driver work and hint writes off
 * the device startup path. Only this thread changes the prewarm work list.
 * Table entries stay valid until this thread and all its workers join. */
static DWORD WINAPI pso_manager(LPVOID arg)
{
    const int all = arg != NULL;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    HANDLE threads[8];
    u32 count = 0, saved = 0, native_saved = 0;
    if (s_pso_list_n) {
        const u32 total = s_pso_list_n;
        const int recent = !all && pso_recent_load(s_pso_dir);
        if (!recent) pso_programs_scan(s_pso_dir);
        pso_snapshot_program();
        pso_programs_index();
        s_pso_cached_only_from = total;
        if (recent) {
            WriteRelease(&s_pso_recent_ready, (LONG)s_pso_prior_n);
            pso_recent_select();
        } else if (!all && total > 512u) {
            /* First start with an existing catalogue: prebuild the boot
             * sequence without feeding every scene into the driver. */
            s_pso_list_n = 512u;
        }
        SYSTEM_INFO si; GetSystemInfo(&si);
        u32 n = si.dwNumberOfProcessors * 2u / 3u;
        if (n < 1) n = 1;
        const u32 limit = all ? 8 : recent ? 4 : 2;
        if (n > limit) n = limit;
        for (u32 t = 0; t < n && t < s_pso_list_n && !s_pso_quit; t++) {
            HANDLE th = CreateThread(NULL, 1u << 20, pso_prewarm_worker, (void*)(uintptr_t)count,
                                     STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
            if (!th) break;
            SetThreadDescription(th, L"rsx pipeline prewarm");
            threads[count++] = th;
        }
        fprintf(stderr, "[rsx engine/d3d12] pipeline list: %u of %u states to build ahead on %u threads (%u programs, %s)\n",
                s_pso_list_n, total, count, s_pso_prog_n, recent ? "recent" : "scan");
    }
    for (;;) {
        if (count && (s_pso_quit || WaitForMultipleObjects(count, threads, TRUE, 0) == WAIT_OBJECT_0)) {
            for (u32 i = 0; i < count; i++) { WaitForSingleObject(threads[i], INFINITE); CloseHandle(threads[i]); }
            count = 0;
        }
        if (!count) WriteRelease(&s_pso_warming, 0);
        pso_recent_save(s_pso_dir, &saved);
        pso_native_save(&native_saved);
        if (s_pso_quit && !count) break;
        WaitForSingleObject(s_pso_stop, 1000);
    }
    return 0;
}

/* The list read and its builds started; from eng_init_device, once the root
 * signature and the snapshot-copy shader exist. */
static void eng_pso_list_init(void)
{
    const char* on = getenv("PS3RECOMP_PSO_LIST");
    const char* dir = getenv("PS3RECOMP_DXBC_CACHE");
    const char* async = getenv("RSX_ASYNC_SHADERS");
    if ((on && on[0] == '0') || !dir || !*dir || (async && async[0] == '0')) return;
    s_pso_tab = (EngPsoSlot*)calloc(PSO_TAB_SIZE, sizeof *s_pso_tab);
    if (!s_pso_tab) return;
    _mkdir(dir);
    char path[1024];
    snprintf(path, sizeof path, "%s/pipelines.bin", dir);
    FILE* f = fopen(path, "rb");
    u32 cap = 0, bad = 0;
    if (f) {
        char head[16];
        u32 words = 0;
        if (fread(head, 1, sizeof head, f) == sizeof head && !memcmp(head, kPsoMagic, 8) &&
            (memcpy(&words, head + 8, 4), words == PSO_REC_WORDS)) {
            EngPsoRec r;
            while (fread(r.w, sizeof r.w, 1, f) == 1) {
                /* A second header in the middle: a list written by a build
                 * that wrote one per session. Step over it and go on. */
                if (!memcmp(r.w, kPsoMagic, 8)) {
                    if (fseek(f, -(long)(sizeof r.w - 16u), SEEK_CUR) != 0) break;
                    continue;
                }
                int added;
                EngPsoSlot* s = pso_put(&r, &added);
                if (!s) break;
                if (!added) { s->rec->w[0] |= r.w[0]; continue; }   /* a later line adds a flag */
                if (s_pso_list_n == cap) {
                    cap = cap ? cap * 2 : 4096;
                    EngPsoRec** nl = (EngPsoRec**)realloc(s_pso_list, cap * sizeof *nl);
                    if (!nl) break;
                    s_pso_list = nl;
                }
                s_pso_list[s_pso_list_n++] = s->rec;
            }
        } else {
            bad = 1;   /* another layout: kept aside, a new list started */
        }
        fclose(f);
    }
    if (bad) {
        char old[1100];
        snprintf(old, sizeof old, "%s.old", path);
        remove(old); rename(path, old);
    }
    s_pso_file = fopen(path, "ab");
    /* Opened to append, the position is 0 until the first write: the size
     * says whether the file is new. */
    if (s_pso_file && fseek(s_pso_file, 0, SEEK_END) == 0 && ftell(s_pso_file) == 0) {
        char head[16] = { 0 };
        const u32 words = PSO_REC_WORDS;
        memcpy(head, kPsoMagic, 8); memcpy(head + 8, &words, 4);
        fwrite(head, 1, sizeof head, s_pso_file); fflush(s_pso_file);
    }
    const char* pw = getenv("PS3RECOMP_PSO_PREWARM");
    if ((pw && pw[0] == '0') || strlen(dir) >= sizeof s_pso_dir) return;
    memcpy(s_pso_dir, dir, strlen(dir) + 1);
    s_pso_next = s_pso_done = s_pso_built = s_pso_had = s_pso_missing = s_pso_quit = 0;
    s_pso_busy_until = s_pso_frame_records = 0;
    s_pso_recent_n = s_pso_prior_n = 0;
    s_pso_stop = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!s_pso_stop) return;
    const char* native = getenv("PS3RECOMP_PSO_NATIVE");
    D3D12_FEATURE_DATA_SHADER_CACHE sc = {0};
    s_native_n = 0;
    s_native_hits = s_native_rejected = 0;
    s_native_on = s_pso_device && !(native && native[0] == '0') &&
        SUCCEEDED(CALL(s_dev, CheckFeatureSupport, D3D12_FEATURE_SHADER_CACHE, &sc, sizeof sc)) &&
        (sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO);
    if (s_native_on) {
        char folder[1100];
        snprintf(folder, sizeof folder, "%s/d3d12_native", s_pso_dir);
        if (!CreateDirectoryA(folder, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) s_native_on = 0;
    }
    s_pso_warming = s_pso_list_n != 0;
    QueryPerformanceCounter(&s_pso_t0);
    s_pso_manager = CreateThread(NULL, 0, pso_manager, pw && !strcmp(pw, "all") ? s_pso_stop : NULL, 0, NULL);
    if (s_pso_manager) SetThreadDescription(s_pso_manager, L"rsx pipeline index");
    else { CloseHandle(s_pso_stop); s_pso_stop = NULL; s_pso_warming = 0; s_native_on = 0; }
}

/* The builds stopped and the table's references dropped (eng_shutdown). */
static void eng_pso_list_shutdown(void)
{
    InterlockedExchange(&s_pso_quit, 1);
    if (s_pso_manager) {
        SetEvent(s_pso_stop);
        WaitForSingleObject(s_pso_manager, INFINITE);
        CloseHandle(s_pso_manager); s_pso_manager = NULL;
        CloseHandle(s_pso_stop); s_pso_stop = NULL;
    }
    WriteRelease(&s_pso_recent_ready, 0);
    if (s_pso_file) { fclose(s_pso_file); s_pso_file = NULL; }
    for (u32 i = 0; s_pso_tab && i < PSO_TAB_SIZE; i++) { RELEASE(s_pso_tab[i].pso); free(s_pso_tab[i].rec); }
    free(s_pso_tab); s_pso_tab = NULL; s_pso_n = 0;
    free(s_pso_list); s_pso_list = NULL; s_pso_list_n = 0;
    for (u32 i = 0; i < s_pso_prog_n; i++) { RELEASE(s_pso_prog[i].blob); free(s_pso_prog[i].path); }
    free(s_pso_prog); s_pso_prog = NULL; s_pso_prog_n = 0;
    s_native_on = 0;
}

static int eng_make_root_signatures(void)
{
    /* The draw root signature, matching the decompilers' register plan:
     *   b0 VS constants (VPConst), b1 PS constants (PSConstants),
     *   t0-t15 / s0-s15 fragment units, t16-t19 / s0-s3 vertex units. */
    D3D12_DESCRIPTOR_RANGE r_ps_srv = {0}, r_ps_smp = {0}, r_vs_srv = {0}, r_vs_smp = {0};
    r_ps_srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;     r_ps_srv.NumDescriptors = RSX_BE_MAX_TEXTURES;
    r_ps_smp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; r_ps_smp.NumDescriptors = RSX_BE_MAX_TEXTURES;
    r_vs_srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;     r_vs_srv.NumDescriptors = RSX_BE_MAX_VERTEX_TEXTURES; r_vs_srv.BaseShaderRegister = 16;
    r_vs_smp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; r_vs_smp.NumDescriptors = RSX_BE_MAX_VERTEX_TEXTURES;
    D3D12_ROOT_PARAMETER p[6] = {0};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[0].Descriptor.ShaderRegister = 0; p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[1].DescriptorTable.NumDescriptorRanges = 1; p[1].DescriptorTable.pDescriptorRanges = &r_ps_srv; p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[2].DescriptorTable.NumDescriptorRanges = 1; p[2].DescriptorTable.pDescriptorRanges = &r_ps_smp; p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[3].DescriptorTable.NumDescriptorRanges = 1; p[3].DescriptorTable.pDescriptorRanges = &r_vs_srv; p[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[4].Descriptor.ShaderRegister = 1; p[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[5].DescriptorTable.NumDescriptorRanges = 1; p[5].DescriptorTable.pDescriptorRanges = &r_vs_smp; p[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 6; rd.pParameters = p;
    rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        fprintf(stderr, "[rsx engine/d3d12] root signature: %s\n", err ? (const char*)CALL0(err, GetBufferPointer) : "?");
        RELEASE(err); return -1;
    }
    if (s_pso_device) s_pso_device = fnv1a64(CALL0(sig, GetBufferPointer), (u32)CALL0(sig, GetBufferSize), s_pso_device);
    HRESULT hr = CALL(s_dev, CreateRootSignature, 0, CALL0(sig, GetBufferPointer), CALL0(sig, GetBufferSize),
                      &IID_ID3D12RootSignature, (void**)&s_rootsig);
    RELEASE(sig);
    if (FAILED(hr)) return -1;

    /* The helper passes: one texture; s0 point/clamp, s1 linear/clamp (the
     * present passes, rsx_present_passes.h); ENG_HELPER_CONSTANTS 32-bit
     * root constants at b0 (eng_helper_constants). */
    D3D12_DESCRIPTOR_RANGE hr_srv = {0};
    hr_srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; hr_srv.NumDescriptors = 2;   /* t1: eng_helper_t1 */
    D3D12_ROOT_PARAMETER hp[2] = {0};
    hp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; hp[0].DescriptorTable.NumDescriptorRanges = 1;
    hp[0].DescriptorTable.pDescriptorRanges = &hr_srv; hp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    hp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    hp[1].Constants.ShaderRegister = 0; hp[1].Constants.Num32BitValues = ENG_HELPER_CONSTANTS;
    hp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss = {0};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC hs[2] = { ss, ss };
    hs[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; hs[1].ShaderRegister = 1;
    D3D12_ROOT_SIGNATURE_DESC hd = {0};
    hd.NumParameters = 2; hd.pParameters = hp; hd.NumStaticSamplers = 2; hd.pStaticSamplers = hs;
    if (FAILED(D3D12SerializeRootSignature(&hd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { RELEASE(err); return -1; }
    hr = CALL(s_dev, CreateRootSignature, 0, CALL0(sig, GetBufferPointer), CALL0(sig, GetBufferSize),
              &IID_ID3D12RootSignature, (void**)&s_helper_rootsig);
    RELEASE(sig);
    return FAILED(hr) ? -1 : 0;
}

static ID3D12DescriptorHeap* eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE type, u32 n, int visible)
{
    D3D12_DESCRIPTOR_HEAP_DESC d = {0};
    d.Type = type; d.NumDescriptors = n;
    d.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ID3D12DescriptorHeap* h = NULL;
    if (FAILED(CALL(s_dev, CreateDescriptorHeap, &d, &IID_ID3D12DescriptorHeap, (void**)&h))) return NULL;
    return h;
}

/* ---- HDR output ------------------------------------------------------------
 * RSX_HDR=1: where Windows has HDR on for the display the window is on, the
 * swap chain is FP16 in scRGB (linear light, the sRGB primaries, 1.0 at 80
 * nits) and the present pass (kPresentHdrHLSL) decodes the frame -- the
 * title's SDR picture -- to linear light and scales it to the paper white:
 * RSX_HDR_WHITE=<nits>, else 203 (BT.2408's reference white, where HDR games
 * put it), or with RSX_HDR_WHITE=windows Windows' own SDR white level for
 * that display (Settings > Display > HDR, SDR content brightness).
 * RSX_HDR_PEAK=<nits> (else the display's peak) caps it; RSX_HDR_HUE (0 to
 * 1, default 0.5) is how much of the HDR plane's own hue bright colours keep
 * (kPresentHdrHLSL). The decode is a 2.2 power -- what an
 * SDR display shows the frame with, so what the title was graded on;
 * Windows composes an SDR window on an HDR desktop with the sRGB curve
 * instead, which lifts its shadows -- or with RSX_HDR_GAMMA=srgb that curve.
 * Without HDR on in Windows, or without RSX_HDR, the swap chain is the 8-bit
 * one it always was. All of it is read again when the settings page changes
 * it; Windows' HDR switch and the display under the window are checked as
 * the game runs (eng_hdr_poll). */
static int s_hdr_want;                          /* RSX_HDR */
static int s_hdr_on;                            /* the swap chain is scRGB */
static int s_hdr_force;                         /* the display's HDR changed: a new swap chain */
static float s_hdr_white_set, s_hdr_peak_set;   /* nits; 0 = the default (white) / the display's (peak);
                                                   white -1 = Windows' SDR white level */
static int s_hdr_srgb;                          /* RSX_HDR_GAMMA=srgb */
static int s_hdr_highlights = 1;                /* RSX_HDR_HIGHLIGHTS=0: no HDR plane */
static float s_hdr_hue = 0.5f;                  /* RSX_HDR_HUE */
static float s_hdr_white = 203.0f, s_hdr_peak = 1000.0f;   /* in use, nits */
typedef rsx_hdr_display EngHdrDisplay;          /* rsx_hdr_display.h */

static void eng_read_hdr(void)
{
    const char* e = getenv("RSX_HDR");
    s_hdr_want = e && *e && e[0] != '0';
    e = getenv("RSX_HDR_WHITE");
    s_hdr_white_set = e && !_stricmp(e, "windows") ? -1.0f : e && *e ? (float)atof(e) : 0.0f;
    e = getenv("RSX_HDR_PEAK");
    s_hdr_peak_set = e && *e ? (float)atof(e) : 0.0f;
    e = getenv("RSX_HDR_GAMMA");
    s_hdr_srgb = e && !_stricmp(e, "srgb");
    e = getenv("RSX_HDR_HIGHLIGHTS");
    s_hdr_highlights = !(e && e[0] == '0');
    e = getenv("RSX_HDR_HUE");
    s_hdr_hue = e && *e ? (float)atof(e) : 0.5f;
    s_hdr_hue = s_hdr_hue < 0.0f ? 0.0f : s_hdr_hue > 1.0f ? 1.0f : s_hdr_hue;
}

/* The display the window is on: is HDR on for it in Windows, its peak, and
 * its SDR white level (rsx_hdr_display.c). */
static EngHdrDisplay eng_hdr_display(void) { return rsx_hdr_display_query(s_hwnd); }

/* The paper white and the peak from the settings, else the defaults and the
 * display's. */
static void eng_hdr_levels(const EngHdrDisplay* d)
{
    s_hdr_white = s_hdr_white_set > 0.0f ? s_hdr_white_set
                : s_hdr_white_set < 0.0f && d->white > 0.0f ? d->white : 203.0f;
    s_hdr_peak = s_hdr_peak_set > 0.0f ? s_hdr_peak_set : d->peak > 0.0f ? d->peak : 1000.0f;
    if (s_hdr_peak < s_hdr_white) s_hdr_peak = s_hdr_white;   /* a paper white above the peak is the peak's */
}

/* ---- device ---------------------------------------------------------------- */

/* How long a frame waits for its turn: a refresh and a half of the display
 * the window is on, and one more with one frame queued, where a single
 * missed refresh would otherwise be a frame not shown. */
static void eng_latency_ms(void)
{
    MONITORINFOEXW mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    s_lat_hz = 60;
    if (GetMonitorInfoW(MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST), (MONITORINFO*)&mi) &&
        EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 24) s_lat_hz = dm.dmDisplayFrequency;
    s_lat_ms = (s_lat_frames == 1 ? 2500u : 1500u) / s_lat_hz + 1;
}

/* Whether the display has room for this frame. With vsync it sets the pace:
 * wait for it, but only while it keeps up. After a skipped frame, just look. */
static int s_turn_late;
static double s_turn_at[4]; static u32 s_turn_n;
static int eng_present_turn(void)
{
    if (s_headless || !s_lat_wait) return 1;
    LARGE_INTEGER t0, t1, qf;
    QueryPerformanceCounter(&t0);
    const int was = s_turn_late;
    s_turn_late = WaitForSingleObject(s_lat_wait, s_vsync && !was ? s_lat_ms : 0) != WAIT_OBJECT_0;
    if (s_turn_late) s_presents_skipped++;
    if (!s_vsync || s_lat_frames != 1) return !s_turn_late;
    /* Four turns within a second that took clearly more than a refresh: the
     * GPU or the compositor needs the second frame of the queue. Until the
     * next swap chain. The looks after a skipped frame belong to the same
     * stall: a long one still counts once. */
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&qf);
    const double now = (double)t1.QuadPart / (double)qf.QuadPart, took = (double)(t1.QuadPart - t0.QuadPart) / (double)qf.QuadPart;
    if (s_turn_late ? !was : took * (double)s_lat_hz > 1.3) {
        s_turn_at[s_turn_n++ % 4] = now;
        if (s_turn_n >= 4 && now - s_turn_at[s_turn_n % 4] < 1.0) {
            s_turn_n = 0;
            s_lat_frames = 2;
            CALL(s_swap, SetMaximumFrameLatency, 2);
            eng_latency_ms();
            fprintf(stderr, "[RSX d3d12] the display misses its turns with one frame queued: two from here on\n");
        }
    }
    return !s_turn_late;
}

/* The swap chain over s_hwnd at s_win_w x s_win_h for s_display: flip
 * model, three buffers; tearing allowed whenever the system supports it
 * outside exclusive full screen, so v-sync can be switched off while
 * running. At start-up and again when the display settings change. */
static void eng_swapchain_release(void);
static int eng_swapchain_create(IDXGIFactory4* factory)
{
    HRESULT hr;
    s_turn_late = 0; s_turn_n = 0; memset(s_turn_at, 0, sizeof s_turn_at);
    /* RSX_HDR: scRGB FP16 on a display Windows has HDR on for. */
    s_hdr_on = 0;
    EngHdrDisplay hd = { 0, 0, 0.0f, 0.0f };
    if (s_hdr_want && s_present_hdr_pso) {   /* (at start-up the pass is built after: eng_init_device asks again) */
        hd = eng_hdr_display();
        eng_hdr_levels(&hd);
        s_hdr_on = hd.hdr;
        if (!s_hdr_on)
            fprintf(stderr, "[rsx engine/d3d12] HDR: %s; the picture stays SDR\n",
                    hd.found ? "Windows has HDR off for this display (Settings > Display > Use HDR)"
                             : "the display under the window was not found");
    }
    DXGI_SWAP_CHAIN_DESC1 sd = {0};
    sd.Width = s_win_w; sd.Height = s_win_h;
    sd.Format = s_hdr_on ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    s_tearing = 0;
    if (s_display != DISP_FULLSCREEN) {
        IDXGIFactory5* f5 = NULL;
        if (SUCCEEDED(CALL(factory, QueryInterface, &IID_IDXGIFactory5, (void**)&f5))) {
            BOOL allow = FALSE;
            if (SUCCEEDED(CALL(f5, CheckFeatureSupport, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow)) && allow)
                s_tearing = 1;
            RELEASE(f5);
        }
        if (s_tearing) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    { const char* e = getenv("RSX_PRESENT_SKIP"); s_present_skip = e && *e && *e != '0'; }
    if (s_present_skip && s_display != DISP_FULLSCREEN) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    IDXGISwapChain1* sc1 = NULL;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsd = {0};
    fsd.Windowed = TRUE;
    if (s_display == DISP_FULLSCREEN) {
        /* Exclusive: the swap chain owns the output, at the mode its
         * size names. ALLOW_MODE_SWITCH lets that be a different mode
         * from the desktop's (RSX_WINDOW). */
        sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        fsd.Windowed = FALSE;
        fsd.RefreshRate.Numerator = 0; fsd.RefreshRate.Denominator = 0;
        fsd.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
        fsd.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
    }
    hr = CALL(factory, CreateSwapChainForHwnd, (IUnknown*)s_queue, s_hwnd, &sd, &fsd, NULL, &sc1);
    if (FAILED(hr) && s_display == DISP_FULLSCREEN) {
        /* The output refused the mode: fall back to a borderless window
         * of the same size rather than no window at all. */
        fprintf(stderr, "[rsx engine/d3d12] exclusive full screen refused (0x%08lX); borderless instead\n", (long)hr);
        s_display = DISP_BORDERLESS;
        sd.Flags &= ~(UINT)DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        if (s_present_skip) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        {
            IDXGIFactory5* f5 = NULL; BOOL allow = FALSE;
            if (SUCCEEDED(CALL(factory, QueryInterface, &IID_IDXGIFactory5, (void**)&f5))) {
                if (SUCCEEDED(CALL(f5, CheckFeatureSupport, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow)) && allow)
                    s_tearing = 1;
                RELEASE(f5);
            }
            if (s_tearing) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
        hr = CALL(factory, CreateSwapChainForHwnd, (IUnknown*)s_queue, s_hwnd, &sd, NULL, NULL, &sc1);
    }
    if (FAILED(hr)) { fprintf(stderr, "[rsx engine/d3d12] swap chain failed: 0x%08lX\n", (long)hr); return -1; }
    CALL(factory, MakeWindowAssociation, s_hwnd, DXGI_MWA_NO_ALT_ENTER);
    hr = CALL(sc1, QueryInterface, &IID_IDXGISwapChain3, (void**)&s_swap);
    RELEASE(sc1);
    if (FAILED(hr)) return -1;
    if (sd.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        const char* e = getenv("RSX_FRAME_LATENCY");
        const int n = e ? atoi(e) : 0;
        s_lat_frames = n == 1 || n == 2 ? n : s_vsync ? 1 : 2;
        CALL(s_swap, SetMaximumFrameLatency, (UINT)s_lat_frames);
        s_lat_wait = CALL0(s_swap, GetFrameLatencyWaitableObject);
        eng_latency_ms();
    }
    /* FSR_FG=1: AMD's frame generation swap chain in place of this one (not in exclusive full screen). */
    if (s_display != DISP_FULLSCREEN && rsx_dlss_wrap_swapchain((void**)&s_swap, s_queue, s_win_w, s_win_h) < 0) {
        eng_swapchain_release(); return -1;
    }
    if (s_hdr_on) {
        UINT support = 0;
        const DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        if (FAILED(CALL(s_swap, CheckColorSpaceSupport, cs, &support)) ||
            !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) || FAILED(CALL(s_swap, SetColorSpace1, cs)))
            fprintf(stderr, "[rsx engine/d3d12] HDR: the swap chain refused scRGB; left in FP16's default\n");
        fprintf(stderr, "[rsx engine/d3d12] HDR: scRGB FP16, paper white %.0f nits (%s), peak %.0f nits (%s), %s decode, highlight hue %.2f\n",
                s_hdr_white, s_hdr_white_set > 0.0f ? "RSX_HDR_WHITE"
                           : s_hdr_white_set < 0.0f && hd.white > 0.0f ? "Windows' SDR white level" : "default",
                s_hdr_peak, s_hdr_peak_set > 0.0f ? "RSX_HDR_PEAK" : hd.peak > 0.0f ? "the display's" : "default",
                s_hdr_srgb ? "sRGB" : "2.2", s_hdr_hue);
    }
    if (!s_backbuf_rtv_heap) s_backbuf_rtv_heap = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, 0);
    if (!s_backbuf_rtv_heap) { eng_swapchain_release(); return -1; }
    s_rtv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (u32 i = 0; i < 3; i++) {
        if (FAILED(CALL(s_swap, GetBuffer, i, &IID_ID3D12Resource, (void**)&s_backbuf[i]))) {
            eng_swapchain_release(); return -1;
        }
        CALL(s_dev, CreateRenderTargetView, s_backbuf[i], NULL, cpu_handle(s_backbuf_rtv_heap, s_rtv_step, i));
    }
    return 0;
}

/* D3D12_DBG=1: the debug layer, and its errors and warnings on stderr at
 * each present (without this they reach an attached debugger only): the
 * first three of each kind, so that one repeated every frame does not bury
 * the rest. */
static ID3D12InfoQueue* s_infoq;
static int eng_debug_fresh(int id)
{
    static struct { int id; unsigned n; } seen[64];
    static unsigned lim;   /* D3D12_DBG_LIMIT=<n>: that many of each kind */
    if (!lim) { const char* e = getenv("D3D12_DBG_LIMIT"); lim = e && atoi(e) > 0 ? (unsigned)atoi(e) : 3u; }
    for (int i = 0; i < 64; i++) {
        if (seen[i].n && seen[i].id != id) continue;
        seen[i].id = id;
        if (seen[i].n >= lim) return 0;
        seen[i].n++;
        return 1;
    }
    return 0;
}
static void eng_debug_drain(void)
{
    if (!s_infoq) return;
    const UINT64 n = CALL0(s_infoq, GetNumStoredMessages);
    for (UINT64 i = 0; i < n; i++) {
        SIZE_T len = 0;
        CALL(s_infoq, GetMessage, i, NULL, &len);
        D3D12_MESSAGE* m = len ? (D3D12_MESSAGE*)malloc(len) : NULL;
        if (m && SUCCEEDED(CALL(s_infoq, GetMessage, i, m, &len)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING &&
            eng_debug_fresh((int)m->ID)) {
            fprintf(stderr, "[d3d12 debug] %s\n", m->pDescription);
        }
        free(m);
    }
    if (n) CALL0(s_infoq, ClearStoredMessages);
}

static int eng_init_device(u32 width, u32 height)
{
    HRESULT hr;
    s_pso_device = 0;
    if (getenv("D3D12_DBG")) {
        ID3D12Debug* dbg = NULL;
        if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&dbg)) && dbg) {
            CALL0(dbg, EnableDebugLayer);
            fprintf(stderr, "[rsx engine/d3d12] debug layer enabled\n");
            /* D3D12_DBG=2: GPU-based validation as well (slow): what the
             * shaders read and the state each resource is in when they do. */
            if (atoi(getenv("D3D12_DBG")) >= 2) {
                ID3D12Debug1* dbg1 = NULL;
                if (SUCCEEDED(CALL(dbg, QueryInterface, &IID_ID3D12Debug1, (void**)&dbg1)) && dbg1) {
                    CALL(dbg1, SetEnableGPUBasedValidation, TRUE); RELEASE(dbg1);
                    fprintf(stderr, "[rsx engine/d3d12] GPU-based validation enabled\n");
                }
            }
            RELEASE(dbg);
        }
    }
    IDXGIFactory4* factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory))) return -1;
    /* RSX_D3D12_WARP=1: Microsoft's software adapter, for tests: it holds the
     * renderer to the letter of the API where a vendor's driver forgives. */
    { const char* e = getenv("RSX_D3D12_WARP");
      if (e && e[0] == '1') {
        IDXGIAdapter* warp = NULL;
        if (SUCCEEDED(CALL(factory, EnumWarpAdapter, &IID_IDXGIAdapter, (void**)&warp)) && warp) {
            if (SUCCEEDED(D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_dev)))
                fprintf(stderr, "[rsx engine/d3d12] adapter: WARP (RSX_D3D12_WARP)\n");
            RELEASE(warp);
        }
      } }
    if (!s_dev) {
        IDXGIFactory6* f6 = NULL;
        if (SUCCEEDED(CALL(factory, QueryInterface, &IID_IDXGIFactory6, (void**)&f6))) {
            DXGI_GPU_PREFERENCE pref = getenv("CELLMARK_IGPU") ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                                                                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            IDXGIAdapter1* ad = NULL;
            for (UINT i = 0; CALL(f6, EnumAdapterByGpuPreference, i, pref, &IID_IDXGIAdapter1, (void**)&ad) != DXGI_ERROR_NOT_FOUND; i++) {
                DXGI_ADAPTER_DESC1 desc; CALL(ad, GetDesc1, &desc);
                if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    SUCCEEDED(D3D12CreateDevice((IUnknown*)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_dev))) {
                    /* (the driver's version: what a report about one vendor's picture needs first) */
                    LARGE_INTEGER drv; drv.QuadPart = 0;
                    if (FAILED(CALL(ad, CheckInterfaceSupport, &IID_IDXGIDevice, &drv))) drv.QuadPart = 0;
                    const u32 adapter[] = { desc.VendorId, desc.DeviceId, desc.SubSysId, desc.Revision };
                    if (drv.QuadPart) s_pso_device = fnv1a64(adapter, sizeof adapter, (u64)drv.QuadPart);
                    fprintf(stderr, "[rsx engine/d3d12] adapter: %ls (%llu MB), driver %u.%u.%u.%u\n", desc.Description,
                            (unsigned long long)(desc.DedicatedVideoMemory >> 20),
                            (unsigned)HIWORD(drv.HighPart), (unsigned)LOWORD(drv.HighPart),
                            (unsigned)HIWORD(drv.LowPart), (unsigned)LOWORD(drv.LowPart));
                    RELEASE(ad); break;
                }
                RELEASE(ad);
            }
            RELEASE(f6);
        }
    }
    if (!s_dev && FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_dev))) {
        RELEASE(factory); return -1;
    }
    if (getenv("D3D12_DBG") && FAILED(CALL(s_dev, QueryInterface, &IID_ID3D12InfoQueue, (void**)&s_infoq))) s_infoq = NULL;
    {   /* D3D12_FEATURE_DATA_D3D12_OPTIONS13, spelt out for SDKs older than it */
        struct { BOOL unrestricted_copy_pitch, unrestricted_vertex_alignment, flip_y, flip_z, copy_between_dimensions,
                      alpha_blend_factor; } o13;
        memset(&o13, 0, sizeof o13);
        s_copy_relaxed = SUCCEEDED(CALL(s_dev, CheckFeatureSupport, (D3D12_FEATURE)42, &o13, sizeof o13)) && o13.unrestricted_copy_pitch;
        const char* e = getenv("RSX_D3D12_STRICT_COPY");
        s_copy_strict_test = e && e[0] == '1';
        e = getenv("RSX_D3D12_STAGE_ALIGN");
        if (e && atoi(e) >= 256 && !(atoi(e) & (atoi(e) - 1))) s_stage_align = s_texture_align = (u32)atoi(e);
        fprintf(stderr, "[rsx engine/d3d12] relaxed copy alignment: %s%s, stage alignment %u (textures %u)\n",
                s_copy_relaxed ? "yes" : "no", s_copy_strict_test ? " (held to the strict rule: RSX_D3D12_STRICT_COPY)" : "",
                s_stage_align, s_texture_align);
    }
    eng_where_init();
    eng_vram_init();
    D3D12_COMMAND_QUEUE_DESC qd = {0}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    /* RSX_QUEUE_PRIORITY=high: ahead of the work of other programs. A frame is
     * a few milliseconds of work, but behind a program that keeps the GPU busy
     * (AI, video encoding) each submit can wait tens of milliseconds. */
    { const char* e = getenv("RSX_QUEUE_PRIORITY");
      if (e && !strcmp(e, "high")) qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH; }
    if (FAILED(CALL(s_dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void**)&s_queue))) {
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(CALL(s_dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void**)&s_queue))) { RELEASE(factory); return -1; }
    }

    /* DLSS / FSR (rsx_dlss.cpp): NGX or AMD's loader, before the swap chain (frame generation wraps it). */
    rsx_dlss_device_init(s_dev);
    rsx_dlss_set_scale(s_scale);
    if (!s_headless && eng_swapchain_create(factory) != 0) { RELEASE(factory); return -1; }
    RELEASE(factory);

    if (FAILED(CALL(s_dev, CreateFence, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&s_fence))) return -1;
    s_fence_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (u32 i = 0; i < ENG_FRAMES; i++)
        if (FAILED(CALL(s_dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_alloc[i]))) return -1;
    if (FAILED(CALL(s_dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_alloc[0], NULL,
                    &IID_ID3D12GraphicsCommandList, (void**)&s_list))) return -1;
    CALL0(s_list, Close); s_list_open = 0;

    s_srv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s_rtv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s_dsv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    s_smp_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    s_srv_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ENG_MAX_OBJECTS + 1, 0);
    s_rtv_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, ENG_MAX_OBJECTS, 0);
    s_dsv_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, ENG_MAX_OBJECTS, 0);
    s_rtv_ms = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, ENG_MAX_OBJECTS, 0);
    s_dsv_ms = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, ENG_MAX_OBJECTS, 0);
    s_srv_ms = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ENG_MAX_OBJECTS, 0);
    s_smp_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, ENG_MAX_SAMPLERS + 1, 0);
    s_srv_gpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ENG_FRAMES * ENG_SRV_PER_SLOT, 1);
    if (!s_srv_cpu || !s_rtv_cpu || !s_dsv_cpu || !s_smp_cpu || !s_srv_gpu) return -1;
    CALL(s_srv_cpu, GetCPUDescriptorHandleForHeapStart, &s_srv_base);
    CALL(s_rtv_cpu, GetCPUDescriptorHandleForHeapStart, &s_rtv_base);
    CALL(s_dsv_cpu, GetCPUDescriptorHandleForHeapStart, &s_dsv_base);
    CALL(s_smp_cpu, GetCPUDescriptorHandleForHeapStart, &s_smp_base);
    for (u32 i = 0; i < ENG_FRAMES; i++)
        if (!(s_smp_gpu[i] = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, ENG_SMP_PER_SLOT, 1))) return -1;

    /* Sampler slot 0: the default for an unbound unit. */
    {
        D3D12_SAMPLER_DESC sd = {0};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sd.MaxLOD = D3D12_FLOAT32_MAX; sd.MaxAnisotropy = 1;
        CALL(s_dev, CreateSampler, &sd, s_smp_base);
    }
    /* The null texture: 1x1 transparent black at CPU SRV slot ENG_SRV_NULL. */
    s_null_tex = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 1, D3D12_RESOURCE_FLAG_NONE, ENG_SHADER_READ, NULL);
    if (!s_null_tex) return -1;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
        CALL(s_dev, CreateShaderResourceView, s_null_tex, &sd, obj_srv(0));
    }
    if (!getenv("RSX_NO_QUERIES")) {
        D3D12_QUERY_HEAP_DESC qh = {0};
        qh.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION; qh.Count = ENG_FRAMES * ENG_QUERIES_PER_SLOT;
        if (FAILED(CALL(s_dev, CreateQueryHeap, &qh, &IID_ID3D12QueryHeap, (void**)&s_qheap))) s_qheap = NULL;
        if (s_qheap) s_qread = make_buffer(D3D12_HEAP_TYPE_READBACK, (u64)ENG_FRAMES * ENG_QUERIES_PER_SLOT * 8u, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!s_qread) { RELEASE(s_qheap); }
    }
    if (getenv("RSX_GPU_TIME") || tr_on()) {
        D3D12_QUERY_HEAP_DESC th = {0};
        th.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; th.Count = ENG_FRAMES * 2;
        if (SUCCEEDED(CALL(s_dev, CreateQueryHeap, &th, &IID_ID3D12QueryHeap, (void**)&s_tsheap)))
            s_tsread = make_buffer(D3D12_HEAP_TYPE_READBACK, (u64)ENG_FRAMES * 16u, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!s_tsread || FAILED(CALL(s_queue, GetTimestampFrequency, &s_ts_freq)) || !s_ts_freq) { RELEASE(s_tsheap); RELEASE(s_tsread); }
        if (s_tsheap && getenv("RSX_GPU_TIME") && atoi(getenv("RSX_GPU_TIME")) >= 2) {
            D3D12_QUERY_HEAP_DESC ph = {0};
            ph.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; ph.Count = ENG_FRAMES * (ENG_PASS_MAX + 1u);
            if (SUCCEEDED(CALL(s_dev, CreateQueryHeap, &ph, &IID_ID3D12QueryHeap, (void**)&s_pheap)))
                s_pread = make_buffer(D3D12_HEAP_TYPE_READBACK, (u64)ENG_FRAMES * (ENG_PASS_MAX + 1u) * 8u, D3D12_RESOURCE_STATE_COPY_DEST);
            if (!s_pread) RELEASE(s_pheap);
        }
    }
    if (eng_make_root_signatures() != 0) return -1;
    s_snap_copy_ps = eng_compile(kSnapCopyHLSL, sizeof kSnapCopyHLSL - 1, "main", "ps_5_0", "snapshot copy ps");
    {
        ID3DBlob* vs = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "vs_main", "vs_5_0", "helper vs");
        ID3DBlob* pb = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_blit", "ps_5_0", "helper blit");
        ID3DBlob* pd = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_depth", "ps_5_0", "helper depth");
        ID3DBlob* pp = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_pack", "ps_5_0", "helper pack");
        if (vs && pb) s_blit_pso = eng_helper_pso(vs, pb, DXGI_FORMAT_R8G8B8A8_UNORM);
        { ID3DBlob* pvs = eng_compile(kPresentHLSL, sizeof kPresentHLSL - 1, "vs_main", "vs_5_0", "present vs");
          ID3DBlob* pa = eng_compile(kPresentHLSL, sizeof kPresentHLSL - 1, "ps_blit_area", "ps_5_0", "present blit");
          ID3DBlob* pf = eng_compile(kPresentHLSL, sizeof kPresentHLSL - 1, "ps_fxaa", "ps_5_0", "present fxaa");
          ID3DBlob* ps = eng_compile(kPresentHLSL, sizeof kPresentHLSL - 1, "ps_sharpen", "ps_5_0", "present sharpen");
          if (pvs && ps) s_sharpen_pso = eng_helper_pso(pvs, ps, DXGI_FORMAT_R8G8B8A8_UNORM);
          RELEASE(ps);
          if (pvs && pa) s_present_pso = eng_helper_pso(pvs, pa, DXGI_FORMAT_R8G8B8A8_UNORM);
          if (pvs && pf) s_fxaa_pso = eng_helper_pso(pvs, pf, DXGI_FORMAT_R8G8B8A8_UNORM);
          RELEASE(pvs); RELEASE(pa); RELEASE(pf); }
        { ID3DBlob* hvs = eng_compile(kPresentHdrHLSL, sizeof kPresentHdrHLSL - 1, "vs_main", "vs_5_0", "present hdr vs");
          ID3DBlob* hps = eng_compile(kPresentHdrHLSL, sizeof kPresentHdrHLSL - 1, "ps_blit_area_hdr", "ps_5_0", "present hdr");
          if (hvs && hps && !s_present_hdr_pso) s_present_hdr_pso = eng_helper_pso(hvs, hps, DXGI_FORMAT_R16G16B16A16_FLOAT);
          RELEASE(hvs); RELEASE(hps);
          /* RSX_HDR: the swap chain was made before this pass existed; the
           * first message pump makes it again, scRGB where HDR is on. */
          if (s_hdr_want && !s_headless) {
              if (s_present_hdr_pso) { s_hdr_force = 1; g_rsx_display_reload = 1; }
              else fprintf(stderr, "[rsx engine/d3d12] HDR: its present pass did not build; the picture stays SDR\n");
          } }
        { ID3DBlob* ovs = eng_compile(kOverlayHdrHLSL, sizeof kOverlayHdrHLSL - 1, "vs_main", "vs_5_0", "overlay hdr vs");
          ID3DBlob* ops = eng_compile(kOverlayHdrHLSL, sizeof kOverlayHdrHLSL - 1, "ps_overlay_hdr", "ps_5_0", "overlay hdr");
          if (ovs && ops && !s_overlay_hdr_pso) s_overlay_hdr_pso = eng_helper_pso_over(ovs, ops, DXGI_FORMAT_R16G16B16A16_FLOAT);
          RELEASE(ovs); RELEASE(ops); }
        if (vs && pd) s_depth_pso = eng_helper_pso(vs, pd, DXGI_FORMAT_R32_FLOAT);
        if (vs && pp) s_depth_pack_pso = eng_helper_pso(vs, pp, DXGI_FORMAT_R8G8B8A8_UNORM);
        { ID3DBlob* pdm = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_depth_ms", "ps_5_0", "helper depth ms");
          ID3DBlob* ppm = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_pack_ms", "ps_5_0", "helper pack ms");
          if (vs && pdm) s_depth_ms_pso = eng_helper_pso(vs, pdm, DXGI_FORMAT_R32_FLOAT);
          if (vs && ppm) s_depth_pack_ms_pso = eng_helper_pso(vs, ppm, DXGI_FORMAT_R8G8B8A8_UNORM);
          ID3DBlob* pz = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_zcopy_ms", "ps_5_0", "helper zcopy ms");
          if (vs && pz) {
              D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
              pd.pRootSignature = s_helper_rootsig;
              pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
              pd.PS.pShaderBytecode = CALL0(pz, GetBufferPointer); pd.PS.BytecodeLength = CALL0(pz, GetBufferSize);
              pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
              pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
              pd.SampleMask = UINT_MAX;
              pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
              pd.NumRenderTargets = 0;
              pd.DSVFormat = ENG_DEPTH_FMT;
              pd.DepthStencilState.DepthEnable = TRUE;
              pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
              pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
              pd.SampleDesc.Count = 1;
              if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&s_zcopy_ms_pso)))
                  s_zcopy_ms_pso = NULL;
          }
          RELEASE(pdm); RELEASE(ppm); RELEASE(pz); }
        s_helper_vs_blob = vs; s_helper_blit_blob = pb;   /* kept */
        s_helper_mip_blob = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_blit_lin", "ps_5_0", "helper mip");
        RELEASE(pd); RELEASE(pp);
        if (!s_blit_pso) return -1;
    }
    eng_pso_list_init();
    if (s_headless) {
        s_offscreen = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 1,
                                   D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL);
        if (!s_offscreen) return -1;
        s_backbuf_rtv_heap = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0);
        CALL(s_dev, CreateRenderTargetView, s_offscreen, NULL, cpu_handle(s_backbuf_rtv_heap, s_rtv_step, 0));
    }
    return 0;
}

/* ---- the engine backend: lifecycle ----------------------------------------- */

static int eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    return s_dev ? 0 : -1;
}

static void eng_enc_stop(void);
static void eng_copy_pso_stop(void);
static void eng_release_variants(void);
static void eng_shutdown(void* user)
{
    (void)user;
    eng_enc_stop();
    eng_copy_pso_stop();
    if (s_queue && s_fence) fence_wait(fence_signal());
    eng_pso_list_shutdown();
    eng_release_variants();
    for (u32 i = 0; i < s_obj_count; i++) { RELEASE(s_obj[i].ms); RELEASE(s_obj[i].res); memset(&s_obj[i], 0, sizeof s_obj[i]); }
    s_obj_count = s_obj_free_count = s_retired_count = 0;
    for (u32 i = 0; i < s_ntheap; i++) { RELEASE(s_theap[i].heap); free(s_theap[i].m.fr); memset(&s_theap[i], 0, sizeof s_theap[i]); }
    s_ntheap = 0;
    for (u32 i = 0; i < s_pipe_count; i++) {
        EngPipeline* p = &s_pipe[i];
        RELEASE(p->vs); RELEASE(p->ps); RELEASE(p->ps1);
        eng_copy_clear(&p->copies[0]); eng_copy_clear(&p->copies[1]);
        free(p->ps_plain); p->ps_plain = NULL;
        for (int k = 0; k < 3; k++) {
            RELEASE(p->pso[k]); RELEASE(p->psoh[k]); RELEASE(p->pso1[k]);
            RELEASE(p->psoms[k]); RELEASE(p->mv_pso[k]);
        }
    }
    s_pipe_count = 0;
    for (u32 i = 0; i < s_blob_count; i++) RELEASE(s_blob[i].blob);
    s_blob_count = s_samp_count = s_view_count = s_rec_count = 0;
    memset(s_samp_hash, 0, sizeof s_samp_hash);
    memset(s_sampler_bind, 0, sizeof s_sampler_bind);
    for (u32 i = 0; i < s_buf_count; i++) { if (s_buf_page[i]) s_buf[i] = NULL; else RELEASE(s_buf[i]); }
    memset(s_buf_page, 0, sizeof s_buf_page);
    for (u32 i = 0; i < VB_PAGES; i++) {
        if (s_vpage[i].mapped) CALL(s_vpage[i].res, Unmap, 0, NULL);
        RELEASE(s_vpage[i].res);
        free(s_vpage[i].m.fr); memset(&s_vpage[i], 0, sizeof s_vpage[i]);
    }
    for (u32 i = 0; i < s_buf_pool_n; i++) RELEASE(s_buf_pool[i].res);
    s_buf_pool_n = 0; s_buf_pool_bytes = 0;
    s_buf_count = s_buf_free_count = s_buf_ret_n = 0; memset(s_buf_retired, 0, sizeof s_buf_retired);
    for (int i = 0; i < ENG_STAGE_POOL; i++) eng_stage_free(&s_stage[i]);
    for (int i = 0; i < ENG_BATCHES; i++) s_batch[i].chain_n = s_batch[i].copy_n = 0;
    for (int i = 0; i < ENG_MAX_SUBMITS; i++) { free(s_sub[i].q_vis); free(s_sub[i].reports); memset(&s_sub[i], 0, sizeof s_sub[i]); }
    s_vs_cb_seq = ~0u; s_ps_cached_bytes = 0; s_vis_npending = 0; s_fallback_n = s_fallback_drop_n = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++) RELEASE(s_snap_pool[i].res);
    s_snap_pool_n = 0;
    eng_rt_pool_empty();
    s_active = 0;
}

/* ---- resources ------------------------------------------------------------- */

static u32 eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                              u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    if (!s_dev || !w || !h) return 0;
    const DXGI_FORMAT df = eng_dxgi(fmt);
    u32 heap = 0; u64 heap_off = 0, heap_size = 0;
    ID3D12Resource* t = make_placed_texture(df, w, h, mips, faces, D3D12_RESOURCE_STATE_COPY_DEST, &heap, &heap_off, &heap_size);
    if (!t) t = make_texture(df, w, h, mips, faces, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
    s_stat_tex++;
    const u32 handle = eng_obj_add(t, OBJ_TEXTURE, df, w, h, mips, faces, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!handle) { if (t) theap_done(heap, heap_off, heap_size); return 0; }   /* eng_obj_add released it */
    s_obj[handle - 1].heap = heap; s_obj[handle - 1].heap_off = heap_off; s_obj[handle - 1].heap_size = heap_size;
    eng_write_srv(handle, t, df, mips ? mips : 1, faces, eng_mapping(remap, rsx_fmt));
    return handle;
}

/* Rows go into the stage; the copy is a record, ordered with the draws. */
static void eng_upload_slice(u32 handle, u32 sub, u32 z, u32 w, u32 h, const void* src, u32 row_bytes, u32 rows)
{
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    const u32 pitch = (row_bytes + 255u) & ~255u;
    u32 off;
    u8* dst = eng_stage_reserve(pitch * rows, &off, s_texture_align);
    if (!dst) return;
    if (pitch == row_bytes) memcpy(dst, src, (size_t)row_bytes * rows);
    else for (u32 y = 0; y < rows; y++) memcpy(dst + (size_t)y * pitch, (const u8*)src + (size_t)y * row_bytes, row_bytes);
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_UPLOAD;
    r->depth = handle;
    r->up_off = off; r->up_sub = sub; r->up_w = w; r->up_h = h; r->up_pitch = pitch; r->up_z = z;
}
static void eng_upload_rows(u32 handle, u32 sub, u32 w, u32 h, const void* src, u32 row_bytes, u32 rows)
{
    eng_upload_slice(handle, sub, 0, w, h, src, row_bytes, rows);
}

static void eng_texture_upload(void* user, u32 handle, u32 face, u32 mip,
                               u32 w, u32 h, const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    EngObj* o = eng_obj(handle);
    if (!o || !o->res || !src || !row_bytes || !rows) return;
    eng_upload_rows(handle, face * o->mips + mip, w, h, src, row_bytes, rows);
}

/* Volumes (Texture3D). Lair's clouds are spheres whose thickness is a 16x16x16
 * volume: from its first slice alone they came out as flat discs in streaks. */
static u32 eng_texture_create_3d(void* user, rsx_be_format fmt, u32 w, u32 h, u32 depth,
                                 u32 mips, u32 remap, u32 rsx_fmt)
{
    (void)user;
    if (!s_dev || !w || !h || !depth) return 0;
    const DXGI_FORMAT df = eng_dxgi(fmt);
    if (!mips) mips = 1;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = (UINT16)depth;
    td.MipLevels = (UINT16)mips; td.Format = df; td.SampleDesc.Count = 1;
    ID3D12Resource* t = NULL;
    if (FAILED(CALL(s_dev, CreateCommittedResource, &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST,
                    NULL, &IID_ID3D12Resource, (void**)&t))) {
        static int n = 0;
        if (n < 16 && ++n) fprintf(stderr, "[rsx engine/d3d12] volume %ux%ux%u fmt %d failed\n", w, h, depth, (int)df);
        return 0;
    }
    s_stat_tex++;
    const u32 handle = eng_obj_add(t, OBJ_TEXTURE, df, w, h, mips, 1, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!handle) return 0;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = df; sd.Shader4ComponentMapping = eng_mapping(remap, rsx_fmt);
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sd.Texture3D.MipLevels = mips;
    CALL(s_dev, CreateShaderResourceView, t, &sd, obj_srv(handle));
    return handle;
}

static void eng_texture_upload_3d(void* user, u32 handle, u32 z, u32 mip, u32 w, u32 h,
                                  const void* src, u32 row_bytes)
{
    (void)user;
    EngObj* o = eng_obj(handle);
    if (!o || !o->res || !src || !row_bytes) return;
    const int bc = o->fmt == DXGI_FORMAT_BC1_UNORM || o->fmt == DXGI_FORMAT_BC2_UNORM || o->fmt == DXGI_FORMAT_BC3_UNORM;
    eng_upload_slice(handle, mip, z, w, h, src, row_bytes, bc ? (h + 3u) / 4u : h);
}

static u32 eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                   const void* seed, u32 seed_row_bytes)
{
    (void)user;
    if (!s_dev || !w || !h) return 0;
    const DXGI_FORMAT df = eng_dxgi(fmt);
    const int shadow = s_next_shadow;
    const float fx = eng_target_fx(w, h, shadow);
    const u32 sw = fx != 1.0f ? sc_dimf(w, fx) : w, sh = fx != 1.0f ? sc_dimf(h, fx) : h;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = df;
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ID3D12Resource* t = NULL;
    /* (one kept has a picture in it and needs the clear below) */
    for (u32 i = s_rt_pool_n; !t && i-- > 0 && s_rec_count < ENG_MAX_RECORDS;)
        if (s_rt_pool[i].fmt == df && s_rt_pool[i].w == sw && s_rt_pool[i].h == sh) {
            t = s_rt_pool[i].res; st = s_rt_pool[i].state;
            eng_rt_pool_drop(i);
        }
    const int kept = t != NULL;
    if (!t) {
        t = make_texture(df, sw, sh, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, st, &cv);
        s_stat_rt++;
    }
    const u32 handle = eng_obj_add(t, OBJ_COLOR, df, sw, sh, 1, 1, st);
    if (!handle) return 0;
    s_obj[handle - 1].gw = w; s_obj[handle - 1].gh = h;
    s_obj[handle - 1].shadow = shadow;
    eng_write_srv(handle, t, df, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    CALL(s_dev, CreateRenderTargetView, t, NULL, obj_rtv(handle));
    s_obj[handle - 1].has_rtv = 1;
    if (kept) {
        EngRecord* r = eng_rec_new();
        memset(r, 0, sizeof *r);   /* to 0, as a new resource is */
        r->kind = ENG_REC_CLEAR_COLOR; r->rt[0] = handle; r->nrt = 1;
    }
    /* A 16-bit target (RSX_RT_16BIT) is seeded from R,G,B,A byte rows. */
    u16* wide = NULL;
    if (seed && seed_row_bytes && df == DXGI_FORMAT_R16G16B16A16_UNORM) {
        wide = (u16*)malloc((size_t)w * h * 8);
        if (wide) {
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w * 4; x++)
                    wide[(size_t)y * w * 4 + x] = (u16)(((const u8*)seed)[(size_t)y * seed_row_bytes + x] * 257u);
            seed = wide; seed_row_bytes = w * 8;
        } else seed = NULL;
    }
    if (seed && seed_row_bytes) {
        if (sw == w && sh == h) eng_upload_rows(handle, 0, w, h, seed, seed_row_bytes, h);
        else {
            /* The guest's bytes, resampled (nearest) to the scaled target. */
            const u32 bpp = eng_bpp(df);
            u8* big = (u8*)malloc((size_t)sw * bpp * sh);
            if (big) {
                for (u32 y = 0; y < sh; y++) {
                    const u8* srow = (const u8*)seed + (size_t)((u64)y * h / sh) * seed_row_bytes;
                    u8* drow = big + (size_t)y * sw * bpp;
                    for (u32 x = 0; x < sw; x++)
                        memcpy(drow + (size_t)x * bpp, srow + (size_t)((u64)x * w / sw) * bpp, bpp);
                }
                eng_upload_rows(handle, 0, sw, sh, big, sw * bpp, sh);
                free(big);
            }
        }
    }
    free(wide);
    return handle;
}

static u32 eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    EngObj* o = eng_obj(surface);
    if (!o || o->retired || !o->res) return 0;
    /* Most surfaces have just one view. Walk only this surface's views,
     * even when thousands of other surfaces use the same format. */
    u32* link = &o->view_link;
    while (*link) {
        EngObj* v = &s_obj[*link - 1];
        if (v->view_remap == remap && v->view_format == rsx_format) return *link;
        link = &v->view_link;
    }
    if (s_view_count >= ENG_MAX_VIEWS) return 0;
    const u32 handle = eng_obj_add(NULL, OBJ_VIEW, o->fmt, o->w, o->h, o->mips, 1, o->state);
    if (!handle) return 0;
    EngObj* v = &s_obj[handle - 1];
    v->alias = surface;
    v->view_remap = remap;
    v->view_format = rsx_format;
    eng_write_srv(handle, o->res, o->fmt, o->mips, 1, eng_mapping(remap, rsx_format));   /* (more than one: eng_surface_chain) */
    *link = handle;
    s_view_count++;
    return handle;
}

static u32 eng_depth_target_create_host(u32 w, u32 h, u32 gw, u32 gh)
{
    if (!s_dev || !w || !h) return 0;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = ENG_DEPTH_FMT; cv.DepthStencil.Depth = 1.0f;
    ID3D12Resource* t = make_texture(ENG_DEPTH_RES_FMT, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                     D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv);
    const u32 handle = eng_obj_add(t, OBJ_DEPTH, ENG_DEPTH_FMT, w, h, 1, 1, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (!handle) return 0;
    s_obj[handle - 1].gw = gw; s_obj[handle - 1].gh = gh;
    D3D12_DEPTH_STENCIL_VIEW_DESC dd = {0};
    dd.Format = ENG_DEPTH_FMT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    CALL(s_dev, CreateDepthStencilView, t, &dd, obj_dsv(handle));
    s_obj[handle - 1].has_dsv = 1;
    /* Sampled by the resolve passes as its depth plane. */
    eng_write_srv(handle, t, ENG_DEPTH_SRV_FMT, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    return handle;
}
static u32 eng_depth_target_create(void* user, u32 w, u32 h)
{
    (void)user;
    const int shadow = s_next_shadow;
    const float fx = eng_target_fx(w, h, shadow);
    const u32 d = fx == 1.0f ? eng_depth_target_create_host(w, h, w, h)
                             : eng_depth_target_create_host(sc_dimf(w, fx), sc_dimf(h, fx), w, h);
    if (d) s_obj[d - 1].shadow = shadow;
    if (d && shadow) { static u32 logs; if (logs < 4) { logs++;
        fprintf(stderr, "[RSX d3d12] shadow depth target %ux%u -> %ux%u (x%.2f)\n", w, h,
                s_obj[d - 1].w, s_obj[d - 1].h, (double)fx); } }
    return d;
}

/* A depth target for a draw pass whose guest never declared a zeta: every
 * pipeline declares the depth format, so a pass always needs one bound. One
 * of the pass's size, or with the table full any that covers it. The encoder
 * calls this, and releasing is the walker's: the table only grows. */
static u32 eng_fallback_depth(u32 w, u32 h)
{
    u32 larger = 0, mw = w, mh = h;
    for (u32 i = 0; i < s_fallback_n; i++) {
        const EngObj* o = eng_obj(s_fallback_depth[i]);
        if (!o) continue;
        if (o->w == w && o->h == h) return s_fallback_depth[i];
        if (o->w >= w && o->h >= h) larger = s_fallback_depth[i];
        if (o->w > mw) mw = o->w;
        if (o->h > mh) mh = o->h;
    }
    const int full = s_fallback_n >= sizeof s_fallback_depth / sizeof s_fallback_depth[0];
    if (full && larger) return larger;
    if (full) {   /* covers all of them, and rounded up: only a few are ever made here */
        for (w = 1; w < mw; w *= 2) {}
        for (h = 1; h < mh; h *= 2) {}
    }
    const u32 d = eng_depth_target_create_host(w, h, w, h);   /* w, h are host pixels here */
    if (d) {
        if (full) {
            if (s_fallback_depth[0] && s_fallback_drop_n < sizeof s_fallback_drop / sizeof s_fallback_drop[0])
                s_fallback_drop[s_fallback_drop_n++] = s_fallback_depth[0];
            s_fallback_depth[0] = d;
        } else {
            s_fallback_depth[s_fallback_n++] = d;
        }
    }
    return d;
}

/* Copy of a colour target as it stands at this point in the stream. One copy
 * texture per source is kept and refreshed by each request. */
static u32 eng_color_snapshot(void* user, u32 surface)
{
    (void)user;
    EngObj* t = eng_obj(surface);
    if (!t || !t->res) return 0;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return 0; }
    u32 dst = t->snap;
    if (dst) {
        EngObj* d = eng_obj(dst);
        if (!d || !d->res || d->w != t->w || d->h != t->h || d->fmt != t->fmt) {
            eng_obj_release(NULL, dst);
            t->snap = 0;
            dst = 0;
        }
    }
    if (!dst) {
        /* A render target as well, so the snapshot can be brought up to date
         * by drawing into it (eng_encode_copy_draw) rather than copied whole. */
        ID3D12Resource* r = make_texture(t->fmt, t->w, t->h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                         D3D12_RESOURCE_STATE_COPY_DEST, NULL);
        dst = eng_obj_add(r, OBJ_SNAPSHOT, t->fmt, t->w, t->h, 1, 1, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!dst) return 0;
        s_obj[dst - 1].gw = t->gw; s_obj[dst - 1].gh = t->gh;
        eng_write_srv(dst, r, t->fmt, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        CALL(s_dev, CreateRenderTargetView, r, NULL, obj_rtv(dst));
        s_obj[dst - 1].has_rtv = 1;
        t->snap = dst;
    }
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_COLOR_COPY;
    r->depth = surface;
    r->resolve_dst = dst;
    return dst;
}

/* Linear 2x2 downsample PSOs and CPU descriptor heaps for extending partial
 * render-target mip chains (eng_surface_chain) down to 1x1 so far-distance
 * water normal maps do not alias past the guest's truncated mip count. */
static ID3D12PipelineState* s_mip_pso[256];
static ID3D12DescriptorHeap* s_mip_srv;
static ID3D12DescriptorHeap* s_mip_rtv;
static u32 s_mip_rtv_cur;
static void eng_mip_clear(void)
{
    for (size_t i = 0; i < sizeof s_mip_pso / sizeof *s_mip_pso; i++) RELEASE(s_mip_pso[i]);
}
static int eng_mip_tail_fmt(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R8G8B8A8_UNORM ||
           f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R16G16_FLOAT ||
           f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_R16_FLOAT;
}
static ID3D12PipelineState* eng_mip_blit_pso(DXGI_FORMAT f)
{
    if ((u32)f >= sizeof s_mip_pso / sizeof *s_mip_pso || !eng_mip_tail_fmt(f)) return NULL;
    if (s_mip_pso[f]) return s_mip_pso[f];
    if (!s_helper_vs_blob || !s_helper_mip_blob) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_helper_rootsig;
    pd.VS.pShaderBytecode = CALL0(s_helper_vs_blob, GetBufferPointer); pd.VS.BytecodeLength = CALL0(s_helper_vs_blob, GetBufferSize);
    pd.PS.pShaderBytecode = CALL0(s_helper_mip_blob, GetBufferPointer); pd.PS.BytecodeLength = CALL0(s_helper_mip_blob, GetBufferSize);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = f;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
    if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso))) pso = NULL;
    s_mip_pso[f] = pso;
    return pso;
}

/* Level i of the texture the target `surfaces[i]`, as they stand at this point
 * of the stream (rsx_draw_engine.h, surface_chain). */
static u32 eng_surface_chain(void* user, const u32* surfaces, u32 n, u32 dirty, u32 chain)
{
    (void)user;
    EngObj* t = n ? eng_obj(surfaces[0]) : NULL;
    if (!t || !t->res || t->fmt == DXGI_FORMAT_UNKNOWN) return 0;
    /* The levels have to halve in host pixels as well (a scale may round, or
     * leave small targets alone): as many as do. */
    u32 k = 1;
    while (k < n) {
        const EngObj* l = eng_obj(surfaces[k]);
        if (!l || !l->res || l->fmt != t->fmt || l->w != (t->w >> k ? t->w >> k : 1u) ||
            l->h != (t->h >> k ? t->h >> k : 1u)) break;
        k++;
    }
    if (k < 2) return 0;
    u32 full_mips = k;
    if ((t->w >= 32u || t->h >= 32u) && eng_mip_blit_pso(t->fmt)) {
        while (full_mips < 13u && ((t->w >> (full_mips - 1u)) > 1u || (t->h >> (full_mips - 1u)) > 1u))
            full_mips++;
    }
    const int ext = full_mips > k;
    if (s_rec_count + k + (ext ? 1u : 0u) > ENG_MAX_RECORDS) { s_dropped++; return 0; }
    const EngObj* c = chain ? eng_obj(chain) : NULL;
    if (!c || !c->res || c->w != t->w || c->h != t->h || c->fmt != t->fmt || c->mips != full_mips) {
        ID3D12Resource* r = make_texture(t->fmt, t->w, t->h, full_mips, 1,
                                         ext ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE,
                                         D3D12_RESOURCE_STATE_COPY_DEST, NULL);
        chain = eng_obj_add(r, OBJ_SNAPSHOT, t->fmt, t->w, t->h, full_mips, 1, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!chain) return 0;
        s_obj[chain - 1].gw = t->gw; s_obj[chain - 1].gh = t->gh;
        s_obj[chain - 1].chain_ext = ext;
        eng_write_srv(chain, r, t->fmt, full_mips, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        dirty = ~0u;
    }
    int copied = 0;
    for (u32 i = 0; i < k; i++) {
        if (!((dirty >> i) & 1u)) continue;
        EngRecord* r = eng_rec_new();
        memset(r, 0, sizeof *r);
        r->kind = ENG_REC_LEVEL_COPY;
        r->depth = surfaces[i];
        r->resolve_dst = chain;
        r->up_sub = i;
        copied = 1;
    }
    if (ext && copied) {
        EngRecord* r = eng_rec_new();
        memset(r, 0, sizeof *r);
        r->kind = ENG_REC_MIP_TAIL;
        r->resolve_dst = chain;
        r->up_sub = k;
    }
    return chain;
}

static u32 eng_depth_snapshot_common(u32 depth, u32 w, u32 h, int packed)
{
    EngObj* z = eng_obj(depth);
    if (!z || !z->res || !(packed ? s_depth_pack_pso : s_depth_pso)) return 0;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return 0; }
    const u32 gw = w, gh = h;
    { const float fx = eng_obj_fx(depth); if (fx != 1.0f) { w = sc_dimf(w, fx); h = sc_dimf(h, fx); } }
    const DXGI_FORMAT df = packed ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_FLOAT;
    ID3D12Resource* r = NULL;
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_RENDER_TARGET;
    for (u32 i = 0; i < s_snap_pool_n; i++) {
        if (s_snap_pool[i].fmt != df || s_snap_pool[i].w != w || s_snap_pool[i].h != h) continue;
        r = s_snap_pool[i].res;
        st = s_snap_pool[i].state;
        s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
        s_stat_snap_reused++;
        break;
    }
    if (!r) {
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = df;
        r = make_texture(df, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        s_stat_snap++;
    }
    const u32 dst = eng_obj_add(r, OBJ_SNAPSHOT, df, w, h, 1, 1, st);
    if (!dst) return 0;
    s_obj[dst - 1].gw = gw; s_obj[dst - 1].gh = gh;
    eng_write_srv(dst, r, df, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    CALL(s_dev, CreateRenderTargetView, r, NULL, obj_rtv(dst));
    s_obj[dst - 1].has_rtv = 1;
    EngRecord* rec = eng_rec_new();
    memset(rec, 0, sizeof *rec);
    rec->kind = ENG_REC_DEPTH_RESOLVE;
    rec->depth = depth;
    rec->resolve_dst = dst;
    rec->resolve_packed = packed;
    return dst;
}
static u32 eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{ (void)user; return eng_depth_snapshot_common(depth, w, h, 0); }
static u32 eng_depth_snapshot_rgba8(void* user, u32 depth, u32 w, u32 h)
{ (void)user; return eng_depth_snapshot_common(depth, w, h, 1); }

/* ---- occlusion queries ----------------------------------------------------- */

static u32 eng_query_begin(void* user)
{
    (void)user;
    if (!s_qheap) return 0;
    const u32 slot = s_vis_next++ % ENG_VIS_SLOTS;
    s_vis_count[slot] = 0;
    return slot + 1;
}
static void eng_query_set(void* user, u32 query) { (void)user; s_vis_cur = query; }
static void eng_query_report(void* user, u32 query, u32 report_index)
{
    (void)user;
    if (!query || !s_qheap) return;
    if (s_vis_npending >= ENG_MAX_REPORTS) return;
    s_vis_pending[s_vis_npending].slot = query - 1;
    s_vis_pending[s_vis_npending].index = report_index;
    s_vis_npending++;
}

/* ---- pipelines ------------------------------------------------------------- */

static void dump_shader(const char* name, const void* text, size_t n)
{
    const char* dir = getenv("PS3RECOMP_SHADER_DUMP");
    if (!dir || !*dir) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fwrite(text, 1, n, f);
    fclose(f);
}

/* Compiled DXBC, keyed on the HLSL the decompilers emitted: one program is
 * compiled once however many pipeline variants reference it.
 * PS3RECOMP_DXBC_CACHE=<dir> keeps the bytecode on disk between runs. */
static ID3DBlob* eng_shader_load(const char* hlsl, u32 len, int stage, const char* what, u64 hash, u64 key)
{
    char name[96];
    snprintf(name, sizeof name, "%s_%016llx.hlsl", what, (unsigned long long)hash);
    dump_shader(name, hlsl, len);

    const char* cache_dir = getenv("PS3RECOMP_DXBC_CACHE");
    char cpath[1024] = "";
    ID3DBlob* blob = cache_dir && *cache_dir ? pso_recent_blob(cache_dir, stage, key) : NULL;
    if (blob) {
        pso_note_program(blob, stage, key);
        return blob;
    }
    const double start = pso_clock_ms();
    if (cache_dir && *cache_dir) {
        int n = snprintf(cpath, sizeof cpath, "%s/%s_%016llx.dxbc", cache_dir, what, (unsigned long long)key);
        if (n < 0 || (size_t)n >= sizeof cpath) cpath[0] = 0;
        else blob = eng_read_dxbc(cpath, NULL);
    }
    const double read = pso_clock_ms();
    double compiled = read;
    if (!blob) {
        snprintf(name, sizeof name, "%s %016llx", what, (unsigned long long)hash);
        blob = eng_compile(hlsl, len, "main", stage == 0 ? "vs_5_0" : "ps_5_0", name);
        compiled = pso_clock_ms();
        if (blob && cpath[0]) {
            _mkdir(cache_dir);
            char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.%lu.%lu.tmp", cpath, GetCurrentProcessId(), GetCurrentThreadId());
            FILE* cf = fopen(tmp, "wb");
            if (cf) {
                const size_t n = CALL0(blob, GetBufferSize);
                const int complete = fwrite(CALL0(blob, GetBufferPointer), 1, n, cf) == n;
                if (fclose(cf) || !complete || !MoveFileExA(tmp, cpath, MOVEFILE_REPLACE_EXISTING))
                    remove(tmp);
            }
        }
    }
    const double end = pso_clock_ms();
    if (end - start >= 20.0) {
        extern uint32_t g_rsx_engine_frame;
        fprintf(stderr, "[dxbc-slow] frame %u thread %lu %s_%016llx: read %.1f ms, compile %.1f ms, save %.1f ms\n",
                g_rsx_engine_frame, GetCurrentThreadId(), what, (unsigned long long)key,
                read - start, compiled - read, end - compiled);
    }
    if (cpath[0]) pso_note_program(blob, stage, key);
    return blob;
}

/* Reserve a stable slot before doing I/O or compilation. Pipeline variants
 * sharing a shader wait for its owner, unrelated programs build in parallel. */
static SRWLOCK s_blob_lock = SRWLOCK_INIT;
static ID3DBlob* eng_shader(const char* hlsl, int stage, const char* what)
{
    const u32 len = (u32)strlen(hlsl);
    const u64 hash = fnv1a64(hlsl, len, 1469598103934665603ull);
    const u64 key = fnv1a64("dxbc-v1", 7, hash ^ (u64)(stage + 1) * 0x9E3779B97F4A7C15ull);
    AcquireSRWLockExclusive(&s_blob_lock);
    for (u32 i = 0; i < s_blob_count; i++)
        if (s_blob[i].key == key) {
            while (s_blob[i].loading)
                SleepConditionVariableSRW(&s_blob[i].ready, &s_blob_lock, INFINITE, 0);
            ID3DBlob* b = s_blob[i].blob;
            ReleaseSRWLockExclusive(&s_blob_lock);
            return b;
        }
    if (s_blob_count >= ENG_MAX_BLOBS) {
        static int said;
        if (!said) { said = 1; fprintf(stderr, "[rsx engine/d3d12] shader table full (%u): new programs are NOT drawn\n", s_blob_count); }
        ReleaseSRWLockExclusive(&s_blob_lock); return NULL;
    }
    EngBlob* slot = &s_blob[s_blob_count++];
    InitializeConditionVariable(&slot->ready);
    slot->key = key;
    slot->loading = 1;
    ReleaseSRWLockExclusive(&s_blob_lock);

    ID3DBlob* blob = eng_shader_load(hlsl, len, stage, what, hash, key);
    AcquireSRWLockExclusive(&s_blob_lock);
    slot->blob = blob;
    slot->loading = 0;
    WakeAllConditionVariable(&slot->ready);
    ReleaseSRWLockExclusive(&s_blob_lock);
    return blob;
}

/* A decompiled program's constant block ends in fp_alpha, of which the draw
 * engine leaves w at 0. */
static int eng_fp_has_alpha(const char* ps_hlsl) { return strstr(ps_hlsl, "    float4 fp_alpha;\n};\n") != NULL; }

/* A fragment program at the current internal resolution. */
static ID3DBlob* eng_fp_blob(const char* ps_hlsl)
{
    /* With the internal resolution raised, a fragment program's WPOS (the
     * decompiler's `input.position`) arrives in host pixels; the title
     * computes screen UVs and offsets from it in its own. Divide it back:
     * every use of the input is wrapped. The divisor is fp_alpha.w, set for
     * the target each draw goes to (eng_bind_ps_constants), so one build
     * serves every scale; a text without the block carries it as a constant,
     * and as the text is what the shader cache is keyed on, its builds never
     * collide. */
    ID3DBlob* ps = NULL;
    const int data = eng_fp_has_alpha(ps_hlsl);
    const char* wp = (data || s_scale != 1.0f) ? strstr(ps_hlsl, "input.position") : NULL;
    if (wp) {
        const char* needle = "input.position";
        const char* repl = data ? "(input.position*float4(fp_alpha.ww, 1.0, 1.0))" : "(input.position*RSX_WPOS)";
        const size_t nl = strlen(needle), rl = strlen(repl), src_len = strlen(ps_hlsl);
        size_t n = 0;
        for (const char* q = wp; (q = strstr(q, needle)) != NULL; q += nl) n++;
        char head[96] = "";
        if (!data) snprintf(head, sizeof head, "static const float4 RSX_WPOS = float4(%.8f, %.8f, 1.0, 1.0);\n",
                            1.0 / (double)s_scale, 1.0 / (double)s_scale);
        char* text = (char*)malloc(src_len + n * (rl - nl) + strlen(head) + 1);
        if (text) {
            char* d = text + sprintf(text, "%s", head);
            for (const char* q = ps_hlsl;;) {
                const char* hit = strstr(q, needle);
                if (!hit) { strcpy(d, q); break; }
                memcpy(d, q, (size_t)(hit - q)); d += hit - q;
                memcpy(d, repl, rl); d += rl;
                q = hit + nl;
            }
            ps = eng_shader(text, 1, "fp");
            free(text);
        }
        if (data) return ps;
    }
    if (!ps) ps = eng_shader(ps_hlsl, 1, "fp");
    return ps;
}

/* The vertex constants a vertex program's text reads, a bit for every
 * ENG_VS_BLOCK rows of vp_c: all of them if it indexes them by an address
 * register, or is not of the decompiler's shape. */
#define ENG_VS_BLOCK      32u
#define ENG_VS_BLOCKS_ALL 0xFFFFu
static u32 eng_vs_blocks(const char* vs)
{
    static const char kDecl[] = "float4 vp_c[512];";
    u32 m = 0;
    int decl = 0;
    for (const char* q = vs; q && (q = strstr(q, "vp_c")) != NULL; q += 4) {
        if (q >= vs + 7 && !strncmp(q - 7, kDecl, sizeof kDecl - 1)) { decl++; continue; }
        if (q[4] != '[' || q[5] < '0' || q[5] > '9') return ENG_VS_BLOCKS_ALL;
        char* end;
        const unsigned long row = strtoul(q + 5, &end, 10);
        if (*end != ']' || row > 511u) return ENG_VS_BLOCKS_ALL;
        m |= 1u << (row / ENG_VS_BLOCK);
    }
    return decl == 1 ? m : ENG_VS_BLOCKS_ALL;
}

/* The entry, from shaders already compiled (eng_pipeline_create). */
static u32 eng_pipeline_create_locked(ID3DBlob* vs, ID3DBlob* ps, const char* vs_hlsl, const char* ps_hlsl,
                                      const rsx_be_render_state* rs,
                                      const rsx_vertex_layout_plan* layout,
                                      u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    if (!s_dev || !vertex_stride || !vs || !ps) return 0;
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    if (s_pipe_count >= ENG_MAX_PIPES) {
        static int said;
        if (!said) { said = 1; fprintf(stderr, "[rsx engine/d3d12] pipeline table full (%u): new pipelines are NOT drawn\n", s_pipe_count); }
        return 0;
    }
    const int wp = !eng_fp_has_alpha(ps_hlsl) && strstr(ps_hlsl, "input.position") != NULL;

    EngPipeline* p = &s_pipe[s_pipe_count];
    memset(p, 0, sizeof *p);
    CALL0(vs, AddRef); CALL0(ps, AddRef);
    p->vs = vs; p->ps = ps;
    if (wp) p->ps_plain = _strdup(ps_hlsl);   /* at any scale: a rescale rebuilds from it */
    p->vs_blocks = eng_vs_blocks(vs_hlsl);
    p->hdr_plane = strstr(ps_hlsl, "rsx_hdr_plane") != NULL;
    /* Input slot i carries attribute attrs[i] at i*16: the layout SLOT, as
     * rsx_metal_backend.m's eng_pipeline_create explains. */
    for (u32 slot = 0; slot < layout->count && slot < RSX_DSP_NUM_VERTEX_ATTR; slot++) {
        D3D12_INPUT_ELEMENT_DESC* e = &p->il[slot];
        e->SemanticName = "ATTR"; e->SemanticIndex = layout->attrs[slot];
        e->Format = DXGI_FORMAT_R32G32B32A32_FLOAT; e->InputSlot = 0;
        e->AlignedByteOffset = slot * 16u;
        e->InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd = &p->desc;
    pd->pRootSignature = s_rootsig;
    pd->VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd->VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd->PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd->PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd->InputLayout.pInputElementDescs = layout->count ? p->il : NULL;
    pd->InputLayout.NumElements = layout->count;
    pd->SampleMask = UINT_MAX;
    pd->SampleDesc.Count = 1;
    pd->RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd->RasterizerState.DepthClipEnable = TRUE;
    /* CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408 (front here,
     * as in the Metal engine); FRONT_FACE CW=0x0900 CCW=0x0901. */
    pd->RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    if (rs->cull_enable && rs->cull_face)
        pd->RasterizerState.CullMode = (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? D3D12_CULL_MODE_FRONT
                                     : (rs->cull_face == 0x0405u ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE);
    pd->RasterizerState.FrontCounterClockwise = (rs->front_face == 0x0901u) ? TRUE : FALSE;
    /* nv40 COLOR_MASK byte layout: B=[0:7] G=[8:15] R=[16:23] A=[24:31]. */
    UINT8 wm = 0;
    if ((rs->color_mask >>  0) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_BLUE;
    if ((rs->color_mask >>  8) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_GREEN;
    if ((rs->color_mask >> 16) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_RED;
    if ((rs->color_mask >> 24) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_ALPHA;
    D3D12_RENDER_TARGET_BLEND_DESC b = {0};
    b.RenderTargetWriteMask = wm;
    if (rs->blend_enable) {
        b.BlendEnable    = TRUE;
        b.SrcBlend       = gcm_blend_factor(rs->sf_rgb, 0);
        b.DestBlend      = gcm_blend_factor(rs->df_rgb, 0);
        b.BlendOp        = gcm_blend_op(rs->eq_rgb);
        b.SrcBlendAlpha  = gcm_blend_factor(rs->sf_a, 1);
        b.DestBlendAlpha = gcm_blend_factor(rs->df_a, 1);
        b.BlendOpAlpha   = gcm_blend_op(rs->eq_a);
    } else {
        b.SrcBlend = D3D12_BLEND_ONE; b.DestBlend = D3D12_BLEND_ZERO; b.BlendOp = D3D12_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlendAlpha = D3D12_BLEND_ZERO; b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    /* Every attachment of an MRT set takes target A's blend and colour mask. */
    pd->NumRenderTargets = rt_count;
    for (u32 r = 0; r < rt_count; r++) {
        pd->RTVFormats[r] = eng_dxgi(rt_fmt);
        pd->BlendState.RenderTarget[r] = b;
    }
    pd->DSVFormat = ENG_DEPTH_FMT;
    pd->DepthStencilState.DepthEnable = rs->depth_test ? TRUE : FALSE;
    pd->DepthStencilState.DepthWriteMask = (rs->depth_test && rs->depth_write) ? D3D12_DEPTH_WRITE_MASK_ALL
                                                                               : D3D12_DEPTH_WRITE_MASK_ZERO;
    pd->DepthStencilState.DepthFunc = rs->depth_test ? gcm_cmp(rs->depth_func) : D3D12_COMPARISON_FUNC_ALWAYS;
    if (rs->stencil_enable) {
        pd->DepthStencilState.StencilEnable    = TRUE;
        pd->DepthStencilState.StencilReadMask  = (UINT8)(rs->s_func_mask & 0xFFu);
        pd->DepthStencilState.StencilWriteMask = (UINT8)(rs->s_write_mask & 0xFFu);
        pd->DepthStencilState.FrontFace.StencilFunc        = gcm_cmp(rs->s_func);
        pd->DepthStencilState.FrontFace.StencilFailOp      = gcm_stencil_op(rs->s_fail);
        pd->DepthStencilState.FrontFace.StencilDepthFailOp = gcm_stencil_op(rs->s_zfail);
        pd->DepthStencilState.FrontFace.StencilPassOp      = gcm_stencil_op(rs->s_zpass);
        if (rs->stencil_two_sided) {
            pd->DepthStencilState.BackFace.StencilFunc        = gcm_cmp(rs->bs_func);
            pd->DepthStencilState.BackFace.StencilFailOp      = gcm_stencil_op(rs->bs_fail);
            pd->DepthStencilState.BackFace.StencilDepthFailOp = gcm_stencil_op(rs->bs_zfail);
            pd->DepthStencilState.BackFace.StencilPassOp      = gcm_stencil_op(rs->bs_zpass);
        } else {
            /* Two-sided off: nv40 applies the front state to both faces. */
            pd->DepthStencilState.BackFace = pd->DepthStencilState.FrontFace;
        }
    }
    p->live = 1;
    return ++s_pipe_count;
}

/* The engine may build pipelines on a worker thread as well as the walker;
 * the blob cache and the table are shared, so one at a time. */
static ID3D12PipelineState* eng_pso(u32 pipeline, int cls);   /* below */
static ID3D12PipelineState* eng_pso_ms(u32 pipeline, int cls);
static u32 eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                               const rsx_be_render_state* rs,
                               const rsx_vertex_layout_plan* layout,
                               u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    (void)user;
    if (!s_dev) return 0;
    /* The shaders first, under no lock (eng_shader); the table under it. */
    ID3DBlob* vs = eng_shader(vs_hlsl, 0, "vp");
    ID3DBlob* ps = vs ? eng_fp_blob(ps_hlsl) : NULL;
    if (!vs || !ps) return 0;
    AcquireSRWLockExclusive(&s_pipe_lock);
    const u32 h = eng_pipeline_create_locked(vs, ps, vs_hlsl, ps_hlsl, rs, layout, vertex_stride, rt_fmt, rt_count);
    ReleaseSRWLockExclusive(&s_pipe_lock);
    /* The pipeline state for triangles too, here: this runs on the draw
     * engine's build thread (RSX_ASYNC_SHADERS), and a state object is the
     * driver's compile -- milliseconds, tens of them for a shader it has not
     * cached -- which on the walker, at the pipeline's first draw, was a
     * hitch the first time anything new came on screen. Points and lines,
     * rare, are still built on first use. RSX_PSO_PREWARM=0: all on first use. */
    { static int warm = -1;
      if (warm < 0) { const char* e = getenv("RSX_PSO_PREWARM"); warm = !(e && e[0] == '0'); }
      if (h && warm) {
          eng_pso(h, 2);
          /* With MSAA a draw of the scene takes that build (eng_encode_draw). */
          const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d = &s_pipe[h - 1].desc;
          if (s_ms_n > 1 && d->DepthStencilState.DepthEnable) eng_pso_ms(h, 2);
      } }
    return h;
}

static void eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (pipeline && pipeline <= s_pipe_count) {
        /* The PSOs stay until shutdown: a submitted list may still name them,
         * and a released pipeline is one the engine evicted, which is rare. */
        s_pipe[pipeline - 1].live = 0;
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
}

/* The PSO for a pipeline and a topology class, built on first use: D3D12
 * bakes the class into the state object where Metal does not. */
extern double g_rsx_frame_pso_ms;   /* rsx_draw_engine.c: pipeline states built on the walker this frame */
static DWORD s_walker_tid;
static volatile LONG s_scale_gen;   /* bumped under s_pipe_lock on eng_rescale() */
static __forceinline int eng_on_draw_thread(void)
{
    const DWORD tid = GetCurrentThreadId();
    return (s_walker_tid && tid == s_walker_tid) || (s_enc_tid && tid == s_enc_tid);
}
static ID3D12PipelineState* eng_pso(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (eng_on_draw_thread()) {
        ID3D12PipelineState* fast = __atomic_load_n(&p->pso[cls], __ATOMIC_ACQUIRE);
        if (fast) return fast;
    }
    for (int tries = 0; tries < 2; tries++) {
        AcquireSRWLockShared(&s_pipe_lock);
        if (!p->vs || p->failed[cls]) { ReleaseSRWLockShared(&s_pipe_lock); return NULL; }
        if (p->pso[cls]) { ID3D12PipelineState* got = p->pso[cls]; ReleaseSRWLockShared(&s_pipe_lock); return got; }
        const LONG gen = s_scale_gen;
        ID3DBlob* ps_ref = p->ps;
        if (ps_ref) CALL0(ps_ref, AddRef);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        ReleaseSRWLockShared(&s_pipe_lock);
        LARGE_INTEGER pq0, pq1, pqf; QueryPerformanceFrequency(&pqf); QueryPerformanceCounter(&pq0);
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        ID3D12PipelineState* pso = NULL;
        HRESULT hr = eng_create_pso(&pd, &pso);
        RELEASE(ps_ref);
        int stale = 0;
        AcquireSRWLockExclusive(&s_pipe_lock);
        if (gen != s_scale_gen) { RELEASE(pso); stale = 1; }
        else if (p->pso[cls]) RELEASE(pso);
        else if (FAILED(hr)) {
            static int n = 0;
            if (n < 16 && ++n) fprintf(stderr, "[rsx engine/d3d12] pipeline state failed: 0x%08lX (removed 0x%08lX)\n",
                                  (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
            p->failed[cls] = 1;
        } else __atomic_store_n(&p->pso[cls], pso, __ATOMIC_RELEASE);
        ID3D12PipelineState* ret = p->pso[cls];
        ReleaseSRWLockExclusive(&s_pipe_lock);
        QueryPerformanceCounter(&pq1);
        const double pso_ms = (double)(pq1.QuadPart - pq0.QuadPart) * 1000.0 / (double)pqf.QuadPart;
        const int on_walker = GetCurrentThreadId() == s_walker_tid;
        if (on_walker) g_rsx_frame_pso_ms += pso_ms;
        /* RSX_PSO_LOG=1: every pipeline state built, how long, and where. */
        { static int lg = -1; if (lg < 0) lg = getenv("RSX_PSO_LOG") ? 1 : 0;
          if (lg) fprintf(stderr, "[pso] pipeline %u class %d: %.2f ms on the %s\n", pipeline, cls, pso_ms,
                          on_walker ? "walker" : "build thread"); }
        if (!stale) return ret;
    }
    return NULL;
}

/* eng_pso, or for a pass into a target kept at the guest size the build whose
 * fragment program leaves WPOS undivided (a pipeline that does not read WPOS
 * has one build for both). */
static ID3D12PipelineState* eng_pso_for(u32 pipeline, int cls, int unscaled)
{
    if (!unscaled || !pipeline || pipeline > s_pipe_count) return eng_pso(pipeline, cls);
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->ps_plain || s_scale == 1.0f) return eng_pso(pipeline, cls);
    if (eng_on_draw_thread()) {
        ID3D12PipelineState* fast = __atomic_load_n(&p->pso1[cls], __ATOMIC_ACQUIRE);
        if (fast) return fast;
    }
    AcquireSRWLockShared(&s_pipe_lock);
    if (p->pso1[cls]) { ID3D12PipelineState* got = p->pso1[cls]; ReleaseSRWLockShared(&s_pipe_lock); return got; }
    if (!p->vs || p->failed1[cls]) { ReleaseSRWLockShared(&s_pipe_lock); return NULL; }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
    ID3DBlob* ps1_have = p->ps1;
    if (ps1_have) CALL0(ps1_have, AddRef);
    ReleaseSRWLockShared(&s_pipe_lock);
    LARGE_INTEGER pq0, pq1, pqf; QueryPerformanceFrequency(&pqf); QueryPerformanceCounter(&pq0);
    /* As eng_pso: compiled and built under no lock, published under it. The
     * blob cache hands out one blob per text, so two threads meet on ps1. */
    ID3DBlob* ps1 = ps1_have ? ps1_have : eng_shader(p->ps_plain, 1, "fp");
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = E_FAIL;
    if (ps1) {
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PS.pShaderBytecode = CALL0(ps1, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps1, GetBufferSize);
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        hr = eng_create_pso(&pd, &pso);
    }
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (!p->ps1 && ps1) { p->ps1 = ps1; CALL0(ps1, AddRef); }
    if (p->pso1[cls]) RELEASE(pso);
    else if (FAILED(hr)) p->failed1[cls] = 1;
    else __atomic_store_n(&p->pso1[cls], pso, __ATOMIC_RELEASE);
    ID3D12PipelineState* ret = p->pso1[cls];
    ReleaseSRWLockExclusive(&s_pipe_lock);
    RELEASE(ps1_have);
    QueryPerformanceCounter(&pq1);
    const double pso_ms = (double)(pq1.QuadPart - pq0.QuadPart) * 1000.0 / (double)pqf.QuadPart;
    if (GetCurrentThreadId() == s_walker_tid) g_rsx_frame_pso_ms += pso_ms;
    { static int lg = -1; if (lg < 0) lg = getenv("RSX_PSO_LOG") ? 1 : 0;
      if (lg) fprintf(stderr, "[pso] pipeline %u class %d, WPOS undivided: %.2f ms\n", pipeline, cls, pso_ms); }
    return ret;
}

/* ---- per-draw binding ------------------------------------------------------ */

/* RSX_ANISO=<1..16> (default 16): anisotropic filtering for the textures the
 * title filters linearly and mipmaps -- the world's ground and walls, which
 * the RSX's own trilinear blurs at a glancing angle. Only for a guest
 * texture with a real mip chain bound to a linear, mipmapped sampler: render
 * targets, their views and snapshots (shadow maps, packed depth, post-process
 * inputs) carry data that spreading samples corrupts -- 16x over them put red
 * and cyan speckle on the ground and the cloth. 1 is off. */
int g_rsx_aniso;   /* 0 until read from RSX_ANISO; the Graphics Settings page sets it live */
static int eng_aniso(void)
{
    int a = g_rsx_aniso;
    if (a <= 0) {
        const char* e = getenv("RSX_ANISO");
        a = (e && *e) ? atoi(e) : 16;
        g_rsx_aniso = a;
    }
    return a < 1 ? 1 : a > 16 ? 16 : a;
}
int g_eng_aniso_on = 1;   /* the host A/B (DOD3_AB=aniso) flips it */

/* A guest texture or mipmapped target chain (via OBJ_VIEW/OBJ_SNAPSHOT)
 * with multiple mip levels (single-mip shadow/post targets keep mips == 1). */
static int eng_aniso_tex(u32 handle)
{
    const EngObj* o = eng_obj(handle);
    if (o && o->kind == OBJ_VIEW && o->alias) o = eng_obj(o->alias);
    return o && (o->kind == OBJ_TEXTURE || o->kind == OBJ_SNAPSHOT) && o->mips > 1;
}
static int eng_sampler_slot(const rsx_be_sampler_desc* d, int aniso)
{
    const u64 key = ((u64)aniso << 56) | (u64)d->min_linear | ((u64)d->mag_linear << 1)
                  | ((u64)d->mip_linear << 2) | ((u64)d->mip_present << 3)
                  | ((u64)d->wrap_s << 4) | ((u64)d->wrap_t << 8) | ((u64)d->wrap_r << 12)
                  | ((u64)((u32)(d->min_lod * 256.0f) & 0xFFFu) << 16)
                  | ((u64)((u32)(d->max_lod * 256.0f) & 0xFFFu) << 28)
                  | ((u64)((u32)(int)(d->lod_bias * 256.0f) & 0x1FFFu) << 40);
    u32 hi = (u32)((key * 0x9E3779B97F4A7C15ull) >> 54);
    for (; s_samp_hash[hi]; hi = (hi + 1u) & (ENG_SAMP_HASH - 1u))
        if (s_samp[s_samp_hash[hi] - 1].key == key) return (int)s_samp_hash[hi] - 1;
    if (s_samp_count >= ENG_MAX_SAMPLERS) return -1;
    D3D12_SAMPLER_DESC sd = {0};
    const D3D12_FILTER_TYPE mnf = d->min_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    const D3D12_FILTER_TYPE mgf = d->mag_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    const D3D12_FILTER_TYPE mpf = d->mip_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    sd.Filter = D3D12_ENCODE_BASIC_FILTER(mnf, mgf, mpf, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    sd.AddressU = gcm_wrap(d->wrap_s); sd.AddressV = gcm_wrap(d->wrap_t); sd.AddressW = gcm_wrap(d->wrap_r);
    sd.MinLOD = d->min_lod;
    sd.MaxLOD = d->mip_present ? d->max_lod : 0.0f;
    if (sd.MaxLOD < sd.MinLOD) sd.MaxLOD = sd.MinLOD;
    sd.MipLODBias = d->lod_bias < -16.0f ? -16.0f : d->lod_bias > 15.99f ? 15.99f : d->lod_bias;
    sd.MaxAnisotropy = 1;
    if (aniso) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = (UINT)aniso;
    }
    sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    /* Border: transparent black, as the Metal engine's. */
    const int slot = (int)s_samp_count++;
    CALL(s_dev, CreateSampler, &sd, cpu_slot(s_smp_base, s_smp_step, (u32)slot + 1));
    s_samp[slot].key = key;
    s_samp_hash[hi] = (u16)(slot + 1);
    return slot;
}

static int16_t eng_bound_sampler(u32 unit, const rsx_be_sampler_desc* d, int aniso_ok)
{
    int aniso = aniso_ok && g_eng_aniso_on ? eng_aniso() : 0;
    if (aniso <= 1 || !d->min_linear || !d->mag_linear || !d->mip_present) aniso = 0;
    EngSamplerBind* b = &s_sampler_bind[unit];
    if (b->slot_plus_one && b->aniso == aniso && !memcmp(&b->desc, d, sizeof *d))
        return (int16_t)(b->slot_plus_one - 1);
    const int slot = eng_sampler_slot(d, aniso);
    b->desc = *d;
    b->aniso = aniso;
    b->slot_plus_one = slot + 1;
    return (int16_t)slot;
}

/* RSX_SUBMIT_EVERY=<n> (default 256, 0 off): hand the GPU what is recorded
 * every n records, so it runs the frame while the walker records the rest.
 * Submitted only at fences and the present, the frame reached the GPU at the
 * fence after the occlusion queries, and the walker sat there for all of it:
 * 2-3 ms a frame in the heaviest parts of Drakengard 3. In paired runs there,
 * 256 made 95 -> 109 fps (91 -> 107 at 4K, 77 -> 89 in the heaviest part),
 * 128 and 512 less; a part already at the 120 cap is unchanged. A list
 * boundary costs the first snapshot of a target in the next list a whole
 * copy (the copy-draw tracking is a list's), which the 4K run absorbs. The
 * submit is made where a
 * draw begins, before anything of it is staged: a submit closes the stage
 * chain, and the constants a draw binds after its targets are offsets into
 * it (the vertex constants' reuse sees the new submit and stages them again).
 * A host may switch it in a run. RSX_SUBMIT_IDLE=1: only while the GPU has
 * run everything submitted -- n is then the least a submit carries (as good
 * there, at twice the submits). */
int g_eng_submit_every = -1;
static int s_submit_idle = -1;
static int s_submit_adaptive;
static u32 s_submit_probe_at;
static void eng_submit_early(void)
{
    if (g_eng_submit_every < 0) {
        const char* e = getenv("RSX_SUBMIT_EVERY");
        g_eng_submit_every = e ? atoi(e) : 256;
        s_submit_adaptive = !e;
    }
    if (s_submit_idle < 0) s_submit_idle = getenv("RSX_SUBMIT_IDLE") ? 1 : 0;
    if (g_eng_submit_every <= 0 || s_rec_count < (u32)g_eng_submit_every) return;
    if (s_submit_idle && ((s_rec_count & 7u) || !fence_done(s_fence_value))) return;
    /* When at least two batches are still outstanding, let the encoder
     * keep working on this list instead of burning through allocator slots.
     * Recheck every 32 records, and cap this extension at one extra batch.
     * Leave explicit settings, visibility reports and all required submits
     * (including waits and presents) on their normal path. */
    if (s_submit_adaptive && !s_submit_idle && g_eng_submit_every == 256 && s_enc_on &&
        !s_vis_cur && !s_vis_npending && s_rec_count < 512 && s_fence_value > ENG_FENCE_STEP) {
        if (s_rec_count < s_submit_probe_at) return;
        if (!fence_done(s_fence_value - ENG_FENCE_STEP)) {
            s_submit_probe_at = s_rec_count + 32;
            return;
        }
    }
    eng_submit(0, 0);
}

static void eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    eng_submit_early();
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_pending.rt[i] = (i < count) ? surfaces[i] : 0;
    s_pending.nrt = count;
    s_pending.depth = depth;
}
static void eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_pending.pipeline = pipeline; }

/* The vertex constants are 512 rows and a few of the engine's own after them,
 * 8 KiB into write-combined memory for nearly every draw; most programs read
 * a few dozen rows. Of the block, what the draw's program reads is written
 * (EngPipeline.vs_blocks); the rest of it is never read. A later draw takes
 * the same block (reuse_vs_constants) only if what its program reads is
 * there. RSX_VS_PART=0: all of it every time. */
static u32 s_vs_cb_blocks, s_vs_cb_more;
static int s_vs_part = -1;
static u32 eng_vs_need(void)
{
    if (s_vs_part < 0) { const char* e = getenv("RSX_VS_PART"); s_vs_part = !(e && e[0] == '0'); }
    const u32 p = s_pending.pipeline;
    return s_vs_part && p && p <= s_pipe_count ? s_pipe[p - 1].vs_blocks : ENG_VS_BLOCKS_ALL;
}
static void eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    const u32 rows = 512u * 16u, step = ENG_VS_BLOCK * 16u;
    /* (a program that did not find its rows in the block before this one:
     * what both read, so that the next of either finds its own) */
    u32 need = eng_vs_need() | (s_vs_cb_seq == s_submit_seq ? s_vs_cb_more : 0u);
    if (bytes < rows) need = ENG_VS_BLOCKS_ALL;
    s_vs_cb_more = 0;
    u8* dst;
    if (need == ENG_VS_BLOCKS_ALL) {
        if (!eng_stage_copy(data, bytes, &s_pending.vs_cb_off)) bytes = 0;
    } else if ((dst = eng_stage_reserve(bytes, &s_pending.vs_cb_off, s_stage_align)) != NULL) {
        for (u32 b = 0; b < 16u;) {
            if (!((need >> b) & 1u)) { b++; continue; }
            u32 e = b + 1u;
            while (e < 16u && ((need >> e) & 1u)) e++;
            memcpy(dst + b * step, (const u8*)data + b * step, (size_t)(e - b) * step);
            b = e;
        }
        if (bytes > rows) memcpy(dst + rows, (const u8*)data + rows, bytes - rows);
    } else bytes = 0;
    s_vs_cb_blocks = need;
    s_pending.vs_cb_bytes = bytes;
    s_vs_cb_seq = s_submit_seq;        /* read after the copy: it may have submitted */
    s_vs_cb_off = s_pending.vs_cb_off;
    s_vs_cb_bytes = bytes;
}
static int eng_reuse_vs_constants(void* user)
{
    (void)user;
    if (s_vs_cb_seq != s_submit_seq || !s_vs_cb_bytes) return 0;
    if (eng_vs_need() & ~s_vs_cb_blocks) { s_vs_cb_more = s_vs_cb_blocks; return 0; }
    s_pending.vs_cb_off = s_vs_cb_off;
    s_pending.vs_cb_bytes = s_vs_cb_bytes;
    return 1;
}
static void eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    /* fp_alpha.w, the block's last lane: what WPOS is multiplied by
     * (eng_fp_blob), by the rule of eng_encode_draw. The targets are bound. */
    const float fx = eng_obj_fx(s_pending.nrt ? s_pending.rt[0] : s_pending.depth);
    const float k = fx != 1.0f && fx == s_scale ? 1.0f / s_scale : 1.0f;
    /* Consecutive draws often change only the vertex constants. Keep a CPU
     * copy for comparison rather than reading write-combined upload memory.
     * The offset in s_pending is valid only until eng_stage_submitted. */
    static u8 last[512];
    static float last_k;
    const int reuse = s_ps_cached_bytes && bytes == s_ps_cached_bytes && k == last_k &&
                      !memcmp(last, data, bytes - 4u);
    if (s_tsheap) { /* RSX_GPU_TIME, counted and reported on the walker */
        static u32 binds, hits;
        static u64 saved;
        if (reuse) { ++hits; saved += (bytes + s_stage_align - 1u) & ~(s_stage_align - 1u); }
        if (++binds == 1000000) {
            fprintf(stderr, "[rsx engine/d3d12] PS constants: %u/%u reused, %llu KiB aligned staging avoided\n",
                    hits, binds, (unsigned long long)(saved >> 10));
            binds = hits = 0; saved = 0;
        }
    }
    if (reuse) return;
    s_ps_cached_bytes = 0;
    u8* dst = bytes ? eng_stage_reserve(bytes, &s_pending.ps_cb_off, s_stage_align) : NULL;
    if (!bytes) s_pending.ps_cb_off = 0;
    if (!dst) bytes = 0;
    if (bytes) memcpy(dst, data, bytes < 16u ? bytes : bytes - 4u);
    s_pending.ps_cb_bytes = bytes;
    if (bytes < 16u) return;
    memcpy(dst + bytes - 4u, &k, sizeof k);
    if (bytes <= sizeof last) {
        memcpy(last, data, bytes - 4u);
        last_k = k;
        s_ps_cached_bytes = bytes;
    }
}
static void eng_bind_textures(void* user, const u32* textures, const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    memset(s_pending.tex, 0, sizeof s_pending.tex);
    memset(s_pending.samp, 0xFF, RSX_BE_MAX_TEXTURES * sizeof *s_pending.samp);   /* -1 */
    mask &= (1u << RSX_BE_MAX_TEXTURES) - 1u;
    for (unsigned long u; mask; mask &= mask - 1u) {
        _BitScanForward(&u, mask);
        s_pending.tex[u]  = textures[u];
        const EngObj* o = eng_obj(textures[u]);
        if (o && o->kind == OBJ_VIEW && o->alias) o = eng_obj(o->alias);
        rsx_be_sampler_desc sd = samplers[u];
        if (o && o->chain_ext && sd.mip_present && sd.max_lod < (float)(o->mips - 1u))
            sd.max_lod = (float)(o->mips - 1u);
        s_pending.samp[u] = eng_bound_sampler(u, &sd, eng_aniso_tex(textures[u]));
    }
}
static void eng_bind_vertex_textures(void* user, const u32* textures, const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    memset(s_pending.vtex, 0, sizeof s_pending.vtex);
    int16_t* vsamp = s_pending.samp + RSX_BE_MAX_TEXTURES;
    memset(vsamp, 0xFF, RSX_BE_MAX_VERTEX_TEXTURES * sizeof *vsamp);
    mask &= (1u << RSX_BE_MAX_VERTEX_TEXTURES) - 1u;
    for (unsigned long u; mask; mask &= mask - 1u) {
        _BitScanForward(&u, mask);
        s_pending.vtex[u]  = textures[u];
        vsamp[u] = eng_bound_sampler(RSX_BE_MAX_TEXTURES + u, &samplers[u], 0);
    }
}
/* Viewport and scissor are kept in guest pixels; eng_vp_sc scales them for
 * the target the draw lands in. */
static void eng_set_viewport(void* user, float x, float y, float w, float h)
{ (void)user; s_pending.vp[0] = x; s_pending.vp[1] = y; s_pending.vp[2] = w; s_pending.vp[3] = h; }
static void eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{ (void)user; s_pending.sc[0] = x; s_pending.sc[1] = y; s_pending.sc[2] = w; s_pending.sc[3] = h; }
static void eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_pending.stencil_ref = ref; }
/* Without this the constant stays at a new list's 1, 1, 1, 1: Lair's cloud
 * layers write the scene's bloom mask as source alpha x a constant 0. */
static void eng_set_blend_color(void* user, const float rgba[4])
{
    (void)user;
    memcpy(s_pending.blend_color, rgba, sizeof s_pending.blend_color);
}
/* Polygon offset. Without it every shadow-map pass ran unbiased, and a
 * title that relies on the offset against self-shadowing (a PhyreEngine title: GREATER-compare shadow units, PhyreEngine) put diagonal shadow
 * acne over every lit model. glPolygonOffset's units are steps of the guest
 * depth buffer, 2^-24 for Z24S8 and 2^-16 for Z16. D3D12's DepthBias on the
 * D32_FLOAT targets is in steps of 2^(e-23) for a primitive whose largest
 * depth has exponent e: 2^-24 over [0.5, 1), so Z24 units carry over as they
 * are and a Z16 unit is 256 of them (as rsx_metal_backend.m). The slope term
 * is format-independent. D3D12 bakes both into the state object: draws with
 * an offset take a variant of their pipeline's (eng_pso_bias). */
static void eng_set_depth_bias(void* user, float slope, float units, u32 depth_bits)
{
    (void)user;
    float u = depth_bits == 16u ? units * 256.0f : units;
    if (u > 1.0e9f) u = 1.0e9f; else if (u < -1.0e9f) u = -1.0e9f;
    s_pending.depth_bias  = (INT)(u < 0.0f ? u - 0.5f : u + 0.5f);
    s_pending.depth_slope = slope;
}

static void eng_draw_class(void* user, u32 cls) { (void)user; s_pending.draw_cls = cls; }
/* DLSS / FSR object motion: stage BEFORE eng_rec_new() so eng_stage_copy()
 * can never flush the batch while a partially written record sits in it. */
static int eng_stage_mv(u32* mv_cb_off)
{
    float b[40];
    *mv_cb_off = 0;
    return rsx_dlss_take_mv(b) && eng_stage_copy(b, sizeof b, mv_cb_off);
}
static void eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                     u32 stride, const u32* indices, u32 index_count)
{
    (void)user;
    if (!vertex_count || !stride) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    u32 vb_off = 0, ib_off = 0, mv_cb_off = 0;
    if (!eng_stage_copy(vertices, vertex_count * stride, &vb_off)) return;
    if (indices && index_count && !eng_stage_copy(indices, index_count * (u32)sizeof(u32), &ib_off)) return;
    const int mv = eng_stage_mv(&mv_cb_off);
    EngRecord* r = eng_rec_new();
    *r = s_pending;
    r->kind = ENG_REC_DRAW; r->topology = topology; r->vbuf = 0;
    r->vb_off = vb_off; r->stride = stride; r->vertex_count = vertex_count;
    r->ib_off = ib_off; r->index_count = indices ? index_count : 0;
    r->vis = s_vis_cur;
    r->mv = mv; r->mv_cb_off = mv_cb_off;
}
static void eng_draw_buffer(void* user, rsx_topology topology, u32 buffer, u32 vb_off,
                            u32 vertex_count, u32 stride, u32 ib_off, u32 index_count)
{
    (void)user;
    if (!vertex_count || !stride || !buffer || buffer > s_buf_count || !s_buf[buffer - 1]) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    u32 mv_cb_off = 0;
    const int mv = eng_stage_mv(&mv_cb_off);
    EngRecord* r = eng_rec_new();
    *r = s_pending;
    r->kind = ENG_REC_DRAW; r->topology = topology; r->vbuf = buffer;
    r->vb_off = vb_off; r->stride = stride; r->vertex_count = vertex_count;
    r->ib_off = ib_off; r->index_count = index_count;
    r->vis = s_vis_cur;
    r->mv = mv; r->mv_cb_off = mv_cb_off;
}

static void eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    s_clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) | ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                   ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |  (u32)(rgba[2] * 255.0f + 0.5f);
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_COLOR; r->rt[0] = surface; r->nrt = 1;
    memcpy(r->clear_rgba, rgba, sizeof r->clear_rgba);
}
static void eng_clear_depth_stencil(void* user, u32 depth, u32 flags, float depth_value, u8 stencil)
{
    (void)user;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS; r->depth = depth; r->clear_flags = flags;
    r->clear_depth = depth_value; r->clear_stencil = stencil;
}
static void eng_clear_depth_stencil_rect(void* user, u32 depth, u32 flags, float depth_value, u8 stencil,
                                         u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    if (!w || !h) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    { const float fx = eng_obj_fx(depth); if (fx != 1.0f) sc_rectf(&x, &y, &w, &h, fx); }
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS_RECT; r->depth = depth; r->clear_flags = flags;
    r->clear_depth = depth_value; r->clear_stencil = stencil;
    r->clear_rect[0] = x; r->clear_rect[1] = y; r->clear_rect[2] = w; r->clear_rect[3] = h;
}

/* ---- encoding -------------------------------------------------------------- */

static D3D12_RESOURCE_BARRIER s_bar[32]; static u32 s_nbar;
static void bar_flush(void)
{
    if (s_nbar) { CALL(s_list, ResourceBarrier, s_nbar, s_bar); s_gt_bar_calls++; s_gt_bars += s_nbar; s_nbar = 0; }
}
static void res_transition(ID3D12Resource* res, D3D12_RESOURCE_STATES* state, D3D12_RESOURCE_STATES to)
{
    if (*state == to) return;
    if (s_nbar == 32) bar_flush();
    D3D12_RESOURCE_BARRIER* b = &s_bar[s_nbar++];
    memset(b, 0, sizeof *b);
    b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b->Transition.pResource = res;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b->Transition.StateBefore = *state;
    b->Transition.StateAfter = to;
    *state = to;
}
static void obj_transition(u32 handle, D3D12_RESOURCE_STATES to)
{
    EngObj* o = eng_owner(handle);
    if (o) res_transition(o->res, &o->state, to);
}

/* What the open list has bound, so a run of similar draws rebinds little. */
static ID3D12PipelineState* s_cur_pso; static int s_cur_helper_rs;
static u32 s_cur_rt[RSX_BE_MAX_COLOR_TARGETS], s_cur_nrt, s_cur_depth; static int s_cur_targets_valid;
static D3D_PRIMITIVE_TOPOLOGY s_cur_topo;
/* The rest of it, for the draws and the snapshot-copy draws alike: what
 * either sets is kept here, so the other skips it when it is the same.
 * Everything that binds outside the two clears s_cur_targets_valid (helper
 * passes, root signature switches, a new list), and the next of them then
 * forgets all of it (eng_bound_check): every byte 0xFF, which no state it
 * sets has. s_cur_nrt is the count of a draw's colour targets, or one of
 * these: a copy draw's snapshot (s_cur_rt[0]), or something else. */
/* Bumped by every new command list: a caller that took descriptor tables
 * can tell whether a flush started another list under it. */
static u32 s_list_gen;
#define ENG_NRT_COPY  0xFFFFFFFEu
#define ENG_NRT_OTHER 0xFFFFFFFFu
static struct {
    D3D12_VIEWPORT vp; D3D12_RECT sc; u32 sref; float blend[4];
    D3D12_VERTEX_BUFFER_VIEW vbv; D3D12_INDEX_BUFFER_VIEW ibv;
    D3D12_GPU_VIRTUAL_ADDRESS cb0, cb4;
    UINT64 t1, t2, t3, t5;
} s_bound;
static int s_bound_ok;
/* Descriptor tables of the open list, by content: a draw with the same
 * textures as one before it -- every other one, between the copy draws --
 * takes that one's table instead of copying the descriptors again. Direct
 * mapped; `gen` is the list's. The vertex units' tables (all null, mostly)
 * are apart from the fragment units'. RSX_TABLE_REUSE=0: only the last one. */
typedef struct { u32 gen; D3D12_GPU_DESCRIPTOR_HANDLE gpu; SIZE_T src[RSX_BE_MAX_TEXTURES]; } EngSrvTab;
#define ENG_SRV_TABS 256u
static EngSrvTab s_srv_tab[ENG_SRV_TABS], s_vsrv_tab[16];
static int s_tab_reuse = -1;
typedef struct { int16_t slots[ENG_SRV_TABLE]; D3D12_GPU_DESCRIPTOR_HANDLE gpu; } EngSmpTable;
static EngSmpTable s_smp_tab[ENG_SMP_PER_SLOT / ENG_SRV_TABLE]; static u32 s_smp_ntab, s_smp_last;
static ID3D12Resource* s_zero_cb;            /* bound where a draw stages no constants */
static D3D12_RESOURCE_STATES s_offscreen_state = D3D12_RESOURCE_STATE_RENDER_TARGET;

static void eng_reset_bind_state(void)
{
    s_cur_pso = NULL; s_cur_helper_rs = 0; s_cur_targets_valid = 0;
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    s_smp_ntab = s_smp_last = 0;
    s_srv_used = s_smp_used = 0; s_q_used = 0;
}

static const char* pass_kind_name(int k)
{
    static const char* const n[] = { "draws", "clear colour", "clear depth", "copy", "depth resolve", "uploads" };
    return k >= 0 && k < 6 ? n[k] : "?";
}
static void eng_pass_collect(u32 slot, int report)
{
    enum { N = 256 };
    static struct { u8 kind, nrt; u16 w, h; u32 fmt; double ms; u64 n, draws; } st[N];
    static u32 nst;
    if (s_pheap && s_pass_n[slot]) {
        const u32 base = slot * (ENG_PASS_MAX + 1u), np = s_pass_n[slot];
        u64* p = NULL; D3D12_RANGE rg = { base * 8u, (base + np + 1u) * 8u };
        if (SUCCEEDED(CALL(s_pread, Map, 0, &rg, (void**)&p))) {
            for (u32 i = 0; i < np; i++) {
                const u64 a = p[base + i], b = p[base + i + 1];
                const double ms = b > a ? (double)(b - a) * 1000.0 / (double)s_ts_freq : 0.0;
                const EngPassDesc* d = &s_pass[slot][i];
                u32 k;
                for (k = 0; k < nst; k++)
                    if (st[k].kind == d->kind && st[k].w == d->w && st[k].h == d->h && st[k].fmt == d->fmt && st[k].nrt == d->nrt) break;
                if (k == nst) { if (nst == N) continue; nst++; st[k].kind = d->kind; st[k].w = d->w; st[k].h = d->h; st[k].fmt = d->fmt; st[k].nrt = d->nrt; st[k].ms = 0; st[k].n = st[k].draws = 0; }
                st[k].ms += ms; st[k].n++; st[k].draws += d->draws;
            }
            D3D12_RANGE wr = {0, 0}; CALL(s_pread, Unmap, 0, &wr);
        }
        s_pass_n[slot] = 0;
    }
    if (report && nst) {
        double tot = 0; for (u32 k = 0; k < nst; k++) tot += st[k].ms;
        fprintf(stderr, "[gpu-pass] %.1f ms of passes in 5 s; the largest:\n", tot);
        for (int shown = 0; shown < 12; shown++) {
            int best = -1;
            for (u32 k = 0; k < nst; k++) if (st[k].n && (best < 0 || st[k].ms > st[best].ms)) best = (int)k;
            if (best < 0 || st[best].ms <= 0) break;
            fprintf(stderr, "[gpu-pass]   %5.1f%% %8.1f ms  %-13s %4ux%-4u fmt %3u x%u  %6llu passes, %7llu draws\n",
                    tot > 0 ? 100.0 * st[best].ms / tot : 0.0, st[best].ms, pass_kind_name(st[best].kind),
                    st[best].w, st[best].h, st[best].fmt, st[best].nrt,
                    (unsigned long long)st[best].n, (unsigned long long)st[best].draws);
            st[best].n = 0;   /* shown */
        }
        nst = 0;
    }
}

static void eng_gpu_time_collect(u32 slot)
{
    static double busy_ms, wait_ms, other_ms, queue_ms; static unsigned n, n_wait, n_other;
    static LARGE_INTEGER last; LARGE_INTEGER qf, now;
    if (!s_tsread || !s_ts_slot[slot].fence) return;
    QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&now);
    u64* p = NULL; D3D12_RANGE rg = { slot * 16u, slot * 16u + 16u };
    if (SUCCEEDED(CALL(s_tsread, Map, 0, &rg, (void**)&p))) {
        const u64 t0 = p[slot * 2], t1 = p[slot * 2 + 1];
        D3D12_RANGE wr = {0, 0}; CALL(s_tsread, Unmap, 0, &wr);
        const double gpu_ms = t1 > t0 ? (double)(t1 - t0) * 1000.0 / (double)s_ts_freq : 0.0;
        /* Where the GPU clock was when the CPU executed the list: one
         * calibration a submit is cheap next to the submit itself. */
        u64 g_now = 0, c_now = 0;
        if (SUCCEEDED(CALL(s_queue, GetClockCalibration, &g_now, &c_now))) {
            const double cpu_ago_ms = (double)((long long)c_now - s_ts_slot[slot].cpu_exec.QuadPart) * 1000.0 / (double)qf.QuadPart;
            const double gpu_ago_ms = (double)((long long)g_now - (long long)t0) * 1000.0 / (double)s_ts_freq;
            const double q = cpu_ago_ms - gpu_ago_ms;   /* exec -> GPU start */
            if (tr_on() && s_ts_slot[slot].tr) {
                EngTrSub* ts = &s_trs[s_ts_slot[slot].tr - 1];
                const double c = (double)(long long)c_now * 1000.0 / (double)qf.QuadPart;
                ts->gpu0 = c - gpu_ago_ms; ts->gpu1 = c - (double)((long long)g_now - (long long)t1) * 1000.0 / (double)s_ts_freq;
            }
            if (q > 0 && q < 1000) queue_ms += q;
        }
        busy_ms += gpu_ms; n++;
        eng_pass_collect(slot, 0);
        if (s_ts_slot[slot].kind) { wait_ms += gpu_ms; n_wait++; } else { other_ms += gpu_ms; n_other++; }
    }
    s_ts_slot[slot].fence = 0;
    if (!last.QuadPart) last = now;
    const double secs = (double)(now.QuadPart - last.QuadPart) / (double)qf.QuadPart;
    if (secs >= 5.0) {
        fprintf(stderr, "[gpu-time] %.0f submits/s, GPU busy %.1f ms/s; waited-on submits %.0f/s, %.2f ms GPU each; others %.0f/s, %.2f ms each; exec->GPU start %.2f ms mean\n",
                n / secs, busy_ms / secs, n_wait / secs, n_wait ? wait_ms / n_wait : 0.0,
                n_other / secs, n_other ? other_ms / n_other : 0.0, n ? queue_ms / n : 0.0);
        fprintf(stderr, "[gpu-time] per second: %.0f draws, %.0f PSO changes, %.0f ResourceBarrier calls (%.0f transitions), %.0f occlusion queries, %.0f texture uploads\n",
                s_gt_draws / secs, s_gt_pso / secs, s_gt_bar_calls / secs, s_gt_bars / secs, s_gt_queries / secs, s_gt_copies / secs);
        fprintf(stderr, "[gpu-time] own-target snapshots: %.0f/s brought up to date by %.0f copy draws/s, %.0f/s copied whole\n",
                s_snap_incr_n / secs, s_snap_copy_draws / secs, s_snap_full_n / secs);
        s_snap_incr_n = s_snap_full_n = s_snap_copy_draws = 0;
        s_gt_draws = s_gt_pso = s_gt_bar_calls = s_gt_bars = s_gt_queries = s_gt_copies = 0;
        eng_pass_collect(slot, 1);
        busy_ms = wait_ms = other_ms = queue_ms = 0; n = n_wait = n_other = 0; last = now;
    }
}

static void eng_list_begin(void)
{
    s_list_gen++;
    eng_gpu_time_collect(s_slot);
    CALL0(s_alloc[s_slot], Reset);
    CALL(s_list, Reset, s_alloc[s_slot], NULL);
    s_list_open = 1;
    if (s_tsheap) CALL(s_list, EndQuery, s_tsheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * 2u);
    ID3D12DescriptorHeap* heaps[2] = { s_srv_gpu, s_smp_gpu[s_slot] };
    CALL(s_list, SetDescriptorHeaps, 2, heaps);
    CALL(s_list, SetGraphicsRootSignature, s_rootsig);
    eng_reset_bind_state();
}

static void eng_use_main_rootsig(void)
{
    if (!s_cur_helper_rs) return;
    CALL(s_list, SetGraphicsRootSignature, s_rootsig);
    s_cur_helper_rs = 0; s_cur_pso = NULL; s_cur_targets_valid = 0;
}
static void eng_use_helper_rootsig(void)
{
    if (s_cur_helper_rs) return;
    CALL(s_list, SetGraphicsRootSignature, s_helper_rootsig);
    s_cur_helper_rs = 1; s_cur_pso = NULL; s_cur_targets_valid = 0;
}
/* The next helper pass's b0: n of ENG_HELPER_CONSTANTS floats. Buffered until
 * eng_fullscreen_pass_at() allocates its SRV table so a mid-frame flush can
 * never drop the root signature or constants before DrawInstanced. */
static float s_helper_c[ENG_HELPER_CONSTANTS];
static u32 s_helper_cn;
static void eng_helper_constants(const float* v, u32 n)
{
    if (n > ENG_HELPER_CONSTANTS) n = ENG_HELPER_CONSTANTS;
    memcpy(s_helper_c, v, n * sizeof(float));
    s_helper_cn = n;
}

/* The list's descriptor rings ran dry mid-frame: submit what is encoded,
 * wait, and continue on the same slot with fresh rings. */
static u64 eng_submit_list(u64 batch_fence);
static void eng_hard_flush(void)
{
    fence_wait(eng_submit_list(0));
    /* The queries of the partial list, synchronously. */
    if (s_q_used && s_qread) {
        D3D12_RANGE rg = { (SIZE_T)s_slot * ENG_QUERIES_PER_SLOT * 8u, ((SIZE_T)s_slot * ENG_QUERIES_PER_SLOT + s_q_used) * 8u };
        u64* p = NULL;
        if (SUCCEEDED(CALL(s_qread, Map, 0, &rg, (void**)&p))) {
            for (u32 i = 0; i < s_q_used; i++)
                InterlockedExchangeAdd64((volatile LONG64*)&s_vis_count[s_q_vis[i] & ENG_Q_INDEX],
                                         (LONG64)eng_q_count(s_q_vis[i], p[s_slot * ENG_QUERIES_PER_SLOT + i]));
            D3D12_RANGE wr = {0, 0}; CALL(s_qread, Unmap, 0, &wr);
        }
    }
    static unsigned n = 0;
    if (n++ < 8) fprintf(stderr, "[rsx engine/d3d12] descriptor ring full: mid-frame flush (#%u)\n", n);
    eng_list_begin();
}

static D3D12_GPU_DESCRIPTOR_HANDLE eng_srv_table(const D3D12_CPU_DESCRIPTOR_HANDLE* src, u32 n)
{
    if (s_srv_used + n > ENG_SRV_PER_SLOT) { eng_hard_flush(); }
    const u32 base = s_slot * ENG_SRV_PER_SLOT + s_srv_used;
    s_srv_used += n;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = cpu_handle(s_srv_gpu, s_srv_step, base);
    UINT dst_size = n;
    CALL(s_dev, CopyDescriptors, 1, &dst, &dst_size, n, src, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return gpu_handle(s_srv_gpu, s_srv_step, base);
}

/* The table of these n descriptors: one made before in this list, or a new
 * one. tab has 2^bits entries. */
static D3D12_GPU_DESCRIPTOR_HANDLE eng_srv_table_of(const D3D12_CPU_DESCRIPTOR_HANDLE* src, u32 n, EngSrvTab* tab, u32 bits)
{
    u64 h = 0;
    for (u32 i = 0; i < n; i++) h = (h ^ (u64)src[i].ptr) * 0x9E3779B97F4A7C15ull;
    EngSrvTab* t = &tab[h >> (64u - bits)];
    if (t->gen == s_list_gen && memcmp(t->src, src, n * sizeof src[0]) == 0) return t->gpu;
    const D3D12_GPU_DESCRIPTOR_HANDLE g = eng_srv_table(src, n);   /* (may start another list) */
    t->gen = s_list_gen; t->gpu = g;
    memcpy(t->src, src, n * sizeof src[0]);
    return g;
}
/* A draw's fragment units' table, and its vertex units'. */
static D3D12_GPU_DESCRIPTOR_HANDLE eng_ps_table(const D3D12_CPU_DESCRIPTOR_HANDLE* src)
{
    if (s_tab_reuse < 0) { const char* e = getenv("RSX_TABLE_REUSE"); s_tab_reuse = !(e && e[0] == '0'); }
    if (!s_tab_reuse) return eng_srv_table_of(src, RSX_BE_MAX_TEXTURES, s_srv_tab, 1);
    return eng_srv_table_of(src, RSX_BE_MAX_TEXTURES, s_srv_tab, 8);
}
static D3D12_GPU_DESCRIPTOR_HANDLE eng_vs_table(const D3D12_CPU_DESCRIPTOR_HANDLE* src)
{
    return eng_srv_table_of(src, RSX_BE_MAX_VERTEX_TEXTURES, s_vsrv_tab, 4);
}

static D3D12_GPU_DESCRIPTOR_HANDLE eng_smp_table(const int16_t* slots)
{
    if (s_smp_last < s_smp_ntab && memcmp(s_smp_tab[s_smp_last].slots, slots, sizeof s_smp_tab[0].slots) == 0)
        return s_smp_tab[s_smp_last].gpu;
    for (u32 i = 0; i < s_smp_ntab; i++)
        if (memcmp(s_smp_tab[i].slots, slots, sizeof s_smp_tab[i].slots) == 0) { s_smp_last = i; return s_smp_tab[i].gpu; }
    if (s_smp_used + ENG_SRV_TABLE > ENG_SMP_PER_SLOT) { eng_hard_flush(); }
    const u32 base = s_smp_used;
    s_smp_used += ENG_SRV_TABLE;
    D3D12_CPU_DESCRIPTOR_HANDLE src[ENG_SRV_TABLE];
    for (u32 i = 0; i < ENG_SRV_TABLE; i++) src[i] = cpu_slot(s_smp_base, s_smp_step, slots[i] >= 0 ? (u32)slots[i] + 1 : 0);
    D3D12_CPU_DESCRIPTOR_HANDLE dst = cpu_handle(s_smp_gpu[s_slot], s_smp_step, base);
    UINT dst_size = ENG_SRV_TABLE;
    CALL(s_dev, CopyDescriptors, 1, &dst, &dst_size, ENG_SRV_TABLE, src, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    s_smp_last = s_smp_ntab;
    EngSmpTable* t = &s_smp_tab[s_smp_ntab++];
    memcpy(t->slots, slots, sizeof t->slots);
    t->gpu = gpu_handle(s_smp_gpu[s_slot], s_smp_step, base);
    return t->gpu;
}

/* The next helper pass's t1 (the null texture otherwise). */
static D3D12_CPU_DESCRIPTOR_HANDLE s_helper_t1; static int s_helper_t1_set;
static void eng_helper_t1(D3D12_CPU_DESCRIPTOR_HANDLE srv) { s_helper_t1 = srv; s_helper_t1_set = 1; }

/* A helper pass over a whole colour target: dst bound, src sampled at t0. */
/* The source drawn over a w x h target; or, with at (rsx_present_layout's
 * viewport and rectangle), over that viewport and only within that rectangle. */
static void eng_fullscreen_pass_at(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, u32 w, u32 h,
                                   D3D12_CPU_DESCRIPTOR_HANDLE src_srv, const float* at_vp, const int* at_rect)
{
    const D3D12_CPU_DESCRIPTOR_HANDLE two[2] = { src_srv, s_helper_t1_set ? s_helper_t1 : obj_srv(0) };
    s_helper_t1_set = 0;
    const D3D12_GPU_DESCRIPTOR_HANDLE tbl = eng_srv_table(two, 2);   /* before state: may flush to a fresh list */
    eng_use_helper_rootsig();
    if (s_helper_cn) {
        CALL(s_list, SetGraphicsRoot32BitConstants, 1, s_helper_cn, s_helper_c, 0);
        s_helper_cn = 0;
    }
    CALL(s_list, OMSetRenderTargets, 1, &rtv, FALSE, NULL);
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
    if (at_vp && at_rect) {
        vp.TopLeftX = at_vp[0]; vp.TopLeftY = at_vp[1]; vp.Width = at_vp[2]; vp.Height = at_vp[3];
        sc.left = at_rect[0]; sc.top = at_rect[1]; sc.right = at_rect[0] + at_rect[2]; sc.bottom = at_rect[1] + at_rect[3];
    }
    CALL(s_list, RSSetViewports, 1, &vp);
    CALL(s_list, RSSetScissorRects, 1, &sc);
    CALL(s_list, SetPipelineState, pso);
    CALL(s_list, IASetPrimitiveTopology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    CALL(s_list, SetGraphicsRootDescriptorTable, 0, tbl);
    CALL(s_list, DrawInstanced, 3, 1, 0, 0);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
}

static void eng_fullscreen_pass(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, u32 w, u32 h,
                                D3D12_CPU_DESCRIPTOR_HANDLE src_srv)
{
    eng_fullscreen_pass_at(pso, rtv, w, h, src_srv, NULL, NULL);
}

/* The stencil plane of a depth resource as the next helper pass's second
 * texture. The table is copied when that pass is recorded, so one CPU
 * descriptor, written anew for each, does for all of them. */
static ID3D12DescriptorHeap* s_stencil_srv;
static void eng_helper_stencil(ID3D12Resource* res, int ms)
{
    if (!s_stencil_srv) s_stencil_srv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0);
    if (!s_stencil_srv) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (ms) sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; sd.Texture2D.PlaneSlice = 1; }
    const D3D12_CPU_DESCRIPTOR_HANDLE d = cpu_handle(s_stencil_srv, s_srv_step, 0);
    CALL(s_dev, CreateShaderResourceView, res, &sd, d);
    s_helper_t1 = d; s_helper_t1_set = 1;
}

/* A record's viewport and scissor (guest pixels) for a target of tw x th
 * host pixels, scaled if the target is. Empty ones cover the target. */
static void eng_vp_sc(const EngRecord* r, float f, u32 tw, u32 th, D3D12_VIEWPORT* vp, D3D12_RECT* sc)
{
    const int scaled = f != 1.0f;
    vp->TopLeftX = r->vp[0] * f; vp->TopLeftY = r->vp[1] * f;
    vp->Width = r->vp[2] * f;    vp->Height = r->vp[3] * f;
    vp->MinDepth = 0.0f; vp->MaxDepth = 1.0f;
    if (vp->Width <= 0.0f || vp->Height <= 0.0f) { vp->TopLeftX = vp->TopLeftY = 0.0f; vp->Width = (float)tw; vp->Height = (float)th; }
    u32 x = r->sc[0], y = r->sc[1], w = r->sc[2], h = r->sc[3];
    if (w && h && scaled) sc_rectf(&x, &y, &w, &h, f);
    if (w && h) { sc->left = (LONG)x; sc->top = (LONG)y; sc->right = (LONG)(x + w); sc->bottom = (LONG)(y + h); }
    else { sc->left = 0; sc->top = 0; sc->right = (LONG)tw; sc->bottom = (LONG)th; }
}

static ID3D12PipelineState* eng_pso_for(u32 pipeline, int cls, int unscaled);   /* below */

/* Where a draw's vertices and indices are: in a buffer of their own or
 * staged. vleft: the bytes from its first vertex to the end of what holds
 * them. */
static int eng_draw_buffers(const EngRecord* r, D3D12_GPU_VIRTUAL_ADDRESS* vb, D3D12_GPU_VIRTUAL_ADDRESS* ib, u32* vleft)
{
    if (r->vbuf) {
        const u32 b = r->vbuf - 1;
        if (!s_buf[b]) return 0;
        const D3D12_GPU_VIRTUAL_ADDRESS va = s_buf_page[b] ? s_vpage[s_buf_page[b] - 1].va + s_buf_off[b]
                                                           : CALL0(s_buf[b], GetGPUVirtualAddress);
        const u32 bytes = s_buf_bytes[b];
        *vb = va + r->vb_off; *ib = va + r->ib_off;
        *vleft = r->vb_off < bytes ? bytes - r->vb_off : 0;
        return 1;
    }
    const EngStage* s = eng_stage_at(r->vb_off);
    const EngStage* si = r->index_count ? eng_stage_at(r->ib_off) : s;
    if (!s || !si) return 0;
    *vb = s->va + (r->vb_off - s->base); *ib = si->va + (r->ib_off - si->base);
    *vleft = r->vertex_count * r->stride;   /* what eng_draw staged */
    return 1;
}

/* A draw's staged constants, or the zeroes where it staged none. */
static D3D12_GPU_VIRTUAL_ADDRESS s_zero_va;
static D3D12_GPU_VIRTUAL_ADDRESS eng_cb_va(u32 off, u32 bytes)
{
    const EngStage* s = bytes ? eng_stage_at(off) : NULL;
    return s ? s->va + (off - s->base) : s_zero_va;
}

/* Before anything is bound for a draw or a copy draw. RSX_D3D12_REBIND=1
 * sets everything every time. */
static void eng_bound_check(void)
{
    static int rebind = -1;
    if (rebind < 0) rebind = getenv("RSX_D3D12_REBIND") ? 1 : 0;
    if (s_bound_ok && s_cur_targets_valid && !rebind) return;
    memset(&s_bound, 0xFF, sizeof s_bound);
    s_bound_ok = 1;
}
static void eng_bind_pso_topo(ID3D12PipelineState* pso, rsx_topology topology)
{
    if (pso != s_cur_pso) { CALL(s_list, SetPipelineState, pso); s_cur_pso = pso; s_gt_pso++; }
    const D3D_PRIMITIVE_TOPOLOGY topo = topo_d3d(topology);
    if (topo != s_cur_topo) { CALL(s_list, IASetPrimitiveTopology, topo); s_cur_topo = topo; }
}
static void eng_bind_vp_sc(const D3D12_VIEWPORT* vp, const D3D12_RECT* sc)
{
    if (memcmp(vp, &s_bound.vp, sizeof *vp)) { CALL(s_list, RSSetViewports, 1, vp); s_bound.vp = *vp; }
    if (memcmp(sc, &s_bound.sc, sizeof *sc)) { CALL(s_list, RSSetScissorRects, 1, sc); s_bound.sc = *sc; }
}
static void eng_bind_geometry(const EngRecord* r, D3D12_GPU_VIRTUAL_ADDRESS vb_va, D3D12_GPU_VIRTUAL_ADDRESS ib_va, u32 vleft)
{
    D3D12_VERTEX_BUFFER_VIEW vbv = { vb_va, vleft, r->stride };
    if (vbv.SizeInBytes > (u64)r->vertex_count * r->stride && !r->index_count) vbv.SizeInBytes = r->vertex_count * r->stride;
    if (memcmp(&vbv, &s_bound.vbv, sizeof vbv)) { CALL(s_list, IASetVertexBuffers, 0, 1, &vbv); s_bound.vbv = vbv; }
    if (r->index_count) {
        D3D12_INDEX_BUFFER_VIEW ibv = { ib_va, r->index_count * 4u, DXGI_FORMAT_R32_UINT };
        if (memcmp(&ibv, &s_bound.ibv, sizeof ibv)) { CALL(s_list, IASetIndexBuffer, &ibv); s_bound.ibv = ibv; }
    }
}
static void eng_bind_cb0(D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (va != s_bound.cb0) { CALL(s_list, SetGraphicsRootConstantBufferView, 0, va); s_bound.cb0 = va; }
}
static void eng_bind_table(u32 param, UINT64* have, D3D12_GPU_DESCRIPTOR_HANDLE t)
{
    if (t.ptr != *have) { CALL(s_list, SetGraphicsRootDescriptorTable, param, t); *have = t.ptr; }
}

static void eng_encode_upload(const EngRecord* r)
{
    EngObj* o = eng_owner(r->depth);
    const EngStage* stage = eng_stage_at(r->up_off);
    if (!o || !stage) return;
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_COPY_DEST);
    bar_flush();
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = o->res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = r->up_sub;
    src.pResource = stage->res; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = r->up_off - stage->base;
    src.PlacedFootprint.Footprint.Format = o->fmt;
    u32 w = r->up_w, h = r->up_h;
    if (o->fmt == DXGI_FORMAT_BC1_UNORM || o->fmt == DXGI_FORMAT_BC2_UNORM || o->fmt == DXGI_FORMAT_BC3_UNORM) {
        w = (w + 3u) & ~3u; h = (h + 3u) & ~3u;
    }
    src.PlacedFootprint.Footprint.Width = w;
    src.PlacedFootprint.Footprint.Height = h;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = r->up_pitch;
    eng_check_copy(src.PlacedFootprint.Offset, r->up_pitch, "texture upload");
    CALL(s_list, CopyTextureRegion, &dst, 0, 0, r->up_z, &src, NULL);
    s_gt_copies++;
}

/* Nothing submitted is running, and no list is open that names anything: for
 * what makes resources again. Records not yet submitted are still waiting,
 * except with the encoder thread, which may have encoded some already:
 * then they are submitted first. */
static void eng_enc_settle(void);
static void eng_gpu_idle(void)
{
    eng_enc_settle();
    fence_wait(fence_signal());
}

/* ---- MSAA ----------------------------------------------------------------------
 *
 * RSX_AA=msaa2|msaa4|msaa8 (the Graphics Settings page's Anti-Aliasing). A
 * pass is drawn multisampled when it has a real depth target and every
 * attachment is a full-size target (guest 960x540 or more): the 3D scene,
 * not the post-process chain or the UI. Its attachments get multisampled
 * twins at that first pass (EngObj.ms); every read of a target -- a texture,
 * a snapshot, a copy, the present, a readback -- still reads the
 * single-sampled resource, which the twin is resolved into (only the region
 * its draws touched) before anything reads it: when a pass reads it as a
 * texture, before any other record touches it, at a readback and in the list
 * of a present. (It was at the end of every list: a frame in eight parts then
 * resolved a 4K target eight times that nothing read in between.
 * RSX_MS_CARRY=0 does so.)
 * Depth is not resolved: the depth-to-colour copies read a twin's first
 * sample (ps_depth_ms). A pass without depth into a target with a twin
 * draws single-sampled and marks the twin stale; the next 3D pass refreshes
 * it from the resolved one. Occlusion counts are divided by the samples. */
static ID3D12GraphicsCommandList1* s_list1;   /* ResolveSubresourceRegion */
static u32 s_ms_open[64]; static u32 s_ms_open_n;   /* twins with draws not yet resolved */
static int eng_ms_want(void)
{
    const int m = rsx_aa_mode();
    return m == 2 || m == 4 || m == 8 ? m : 1;
}
static int eng_ms_format_ok(DXGI_FORMAT f, u32 n)
{
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = {0};
    q.Format = f; q.SampleCount = n;
    return SUCCEEDED(CALL(s_dev, CheckFeatureSupport, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof q)) && q.NumQualityLevels > 0;
}
static int eng_ms_ok(const EngObj* o)
{
    if (s_ms_n < 2 || !o || o->retired || !o->res) return 0;
    if (o->kind != OBJ_COLOR && o->kind != OBJ_DEPTH) return 0;
    if (o->shadow) return 0;   /* a shadow map: read through its single-sampled depth (PCF) */
    if (o->gw < 960 || o->gh < 540) return 0;
    static struct { DXGI_FORMAT f; u32 n; int ok; } cache[16]; static u32 nc;
    const DXGI_FORMAT f = o->kind == OBJ_DEPTH ? ENG_DEPTH_FMT : o->fmt;
    for (u32 i = 0; i < nc; i++) if (cache[i].f == f && cache[i].n == s_ms_n) return cache[i].ok;
    const int ok = eng_ms_format_ok(f, s_ms_n);
    if (nc < 16) { cache[nc].f = f; cache[nc].n = s_ms_n; cache[nc].ok = ok; nc++; }
    return ok;
}
/* The twin and its views. A colour twin starts stale (refreshed from the
 * resolved target), a depth twin cleared, before its first pass. */
static int eng_ms_make(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o) return 0;
    if (o->ms) return 1;
    const int depth = o->kind == OBJ_DEPTH;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = o->w; td.Height = o->h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = depth ? ENG_DEPTH_RES_FMT : o->fmt; td.SampleDesc.Count = s_ms_n;
    td.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = depth ? ENG_DEPTH_FMT : o->fmt;
    if (depth) cv.DepthStencil.Depth = 1.0f;
    const D3D12_RESOURCE_STATES st = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(CALL(s_dev, CreateCommittedResource, &hp, D3D12_HEAP_FLAG_NONE, &td, st, &cv,
                    &IID_ID3D12Resource, (void**)&o->ms))) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[rsx engine/d3d12] MSAA x%u target %ux%u failed\n", s_ms_n, o->w, o->h);
        o->ms = NULL;
        return 0;
    }
    eng_keep(o->ms);
    o->ms_state = st;
    { static u32 logs; if (logs < 16) { logs++;
        fprintf(stderr, "[RSX d3d12] MSAA x%u twin: %s target guest %ux%u (%ux%u)\n", s_ms_n,
                depth ? "depth" : "colour", o->gw, o->gh, o->w, o->h); } }
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dd = {0};
        dd.Format = ENG_DEPTH_FMT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        CALL(s_dev, CreateDepthStencilView, o->ms, &dd, obj_dsv_ms(h));
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = ENG_DEPTH_SRV_FMT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        CALL(s_dev, CreateShaderResourceView, o->ms, &sd, obj_srv_ms(h));
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC rd = {0};
        rd.Format = o->fmt; rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        CALL(s_dev, CreateRenderTargetView, o->ms, &rd, obj_rtv_ms(h));
        /* Read by the snapshot copy draws (eng_encode_copy_draw). */
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = o->fmt; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        CALL(s_dev, CreateShaderResourceView, o->ms, &sd, obj_srv_ms(h));
    }
    o->ms_dirty = 0; o->ms_stale = 1;
    return 1;
}
/* The twin's draws into the single-sampled target: the region they touched. */
static void eng_ms_resolve(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms || !o->ms_dirty || o->kind != OBJ_COLOR) { if (o) o->ms_dirty = 0; return; }
    u32 x0 = o->ms_x0, y0 = o->ms_y0, x1 = o->ms_x1 < o->w ? o->ms_x1 : o->w, y1 = o->ms_y1 < o->h ? o->ms_y1 : o->h;
    o->ms_dirty = 0;
    if (x0 >= x1 || y0 >= y1) return;
    res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    bar_flush();
    if (!s_list1) CALL(s_list, QueryInterface, &IID_ID3D12GraphicsCommandList1, (void**)&s_list1);
    if (s_list1 && (x0 || y0 || x1 < o->w || y1 < o->h)) {
        D3D12_RECT rc = { (LONG)x0, (LONG)y0, (LONG)x1, (LONG)y1 };
        CALL(s_list1, ResolveSubresourceRegion, o->res, 0, x0, y0, o->ms, 0, &rc, o->fmt, D3D12_RESOLVE_MODE_AVERAGE);
    } else {
        CALL(s_list, ResolveSubresource, o->res, 0, o->ms, 0, o->fmt);
    }
}
static void eng_ms_resolve_all(void)
{
    for (u32 i = 0; i < s_ms_open_n; i++) eng_ms_resolve(s_ms_open[i]);
    s_ms_open_n = 0;
}
static void eng_ms_touch(u32 h, const D3D12_RECT* sc)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms) return;
    const u32 x0 = sc->left > 0 ? (u32)sc->left : 0, y0 = sc->top > 0 ? (u32)sc->top : 0;
    const u32 x1 = (u32)sc->right, y1 = (u32)sc->bottom;
    if (!o->ms_dirty) {
        o->ms_x0 = x0; o->ms_y0 = y0; o->ms_x1 = x1; o->ms_y1 = y1; o->ms_dirty = 1;
        u32 k = 0;
        while (k < s_ms_open_n && s_ms_open[k] != h) k++;
        if (k == s_ms_open_n) { if (s_ms_open_n < 64) s_ms_open[s_ms_open_n++] = h; else eng_ms_resolve(h); }
    } else {
        if (x0 < o->ms_x0) o->ms_x0 = x0;
        if (y0 < o->ms_y0) o->ms_y0 = y0;
        if (x1 > o->ms_x1) o->ms_x1 = x1;
        if (y1 > o->ms_y1) o->ms_y1 = y1;
    }
}
/* A stale colour twin is drawn over with its resolved target (a blit per
 * format and sample count); a stale depth twin cleared. */
static ID3D12PipelineState* s_refresh[256];   /* by DXGI format, cleared on a sample count change */
static void eng_refresh_clear(void)
{
    for (size_t i = 0; i < sizeof s_refresh / sizeof *s_refresh; i++) RELEASE(s_refresh[i]);
}
static ID3D12PipelineState* eng_ms_refresh_pso(DXGI_FORMAT f)
{
    if ((u32)f >= sizeof s_refresh / sizeof *s_refresh) return NULL;
    if (s_refresh[f]) return s_refresh[f];
    if (!s_helper_vs_blob || !s_helper_blit_blob) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_helper_rootsig;
    pd.VS.pShaderBytecode = CALL0(s_helper_vs_blob, GetBufferPointer); pd.VS.BytecodeLength = CALL0(s_helper_vs_blob, GetBufferSize);
    pd.PS.pShaderBytecode = CALL0(s_helper_blit_blob, GetBufferPointer); pd.PS.BytecodeLength = CALL0(s_helper_blit_blob, GetBufferSize);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = f;
    pd.SampleDesc.Count = s_ms_n;
    ID3D12PipelineState* pso = NULL;
    if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso))) pso = NULL;
    s_refresh[f] = pso;
    return pso;
}
static void eng_ms_refresh(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms || !o->ms_stale) return;
    o->ms_stale = 0;
    if (o->kind == OBJ_DEPTH) {
        res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        bar_flush();
        CALL(s_list, ClearDepthStencilView, obj_dsv_ms(h), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL);
        return;
    }
    ID3D12PipelineState* pso = eng_ms_refresh_pso(o->fmt);
    if (!pso) return;
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    eng_fullscreen_pass(pso, obj_rtv_ms(h), o->w, o->h, obj_srv(h));
}
/* A depth target with a twin is two to clear, and a title clears its stencil
 * before every shadow it draws: at 4K those clears were a seventh of an
 * explosion's GPU time, half of them of the single-sampled one, which the 3D
 * passes do not use. Its clear waits (EngObj.zc_flags) until a single-sampled
 * pass, a depth copy or a texture unit is about to. RSX_MS_LAZY_CLEAR=0: both
 * at once. */
int g_rsx_ms_lazy_clear = -1;   /* a host may switch it in a run */
static void eng_ms_clear_due(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->zc_flags) return;
    const u32 f = o->zc_flags;
    o->zc_flags = 0;
    if (!o->res || !o->has_dsv) return;
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    bar_flush();
    CALL(s_list, ClearDepthStencilView, obj_dsv(h), (D3D12_CLEAR_FLAGS)f, o->zc_depth, o->zc_stencil, 0, NULL);
}
/* A single-sampled pass bound to a depth target whose twin has the 3D
 * passes' depth -- Drakengard 3 draws a 640x360 pass against its 1280x720
 * depth -- gets the twin's first sample in the target first (depth only:
 * the stencil the target has stays). */
static void eng_ms_depth_sync(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms || !o->ms_znewer || !s_zcopy_ms_pso) return;
    eng_ms_clear_due(h);   /* (its stencil stays) */
    o->ms_znewer = 0;
    res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    bar_flush();
    const D3D12_CPU_DESCRIPTOR_HANDLE srv[2] = { obj_srv_ms(h), obj_srv(0) };   /* the helper table is two wide */
    const D3D12_GPU_DESCRIPTOR_HANDLE tbl = eng_srv_table(srv, 2);   /* before state: may flush to a fresh list */
    eng_use_helper_rootsig();
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = obj_dsv(h);
    CALL(s_list, OMSetRenderTargets, 0, NULL, FALSE, &dsv);
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)o->w, (float)o->h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)o->w, (LONG)o->h };
    CALL(s_list, RSSetViewports, 1, &vp);
    CALL(s_list, RSSetScissorRects, 1, &sc);
    CALL(s_list, SetPipelineState, s_zcopy_ms_pso);
    CALL(s_list, IASetPrimitiveTopology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    CALL(s_list, SetGraphicsRootDescriptorTable, 0, tbl);
    CALL(s_list, DrawInstanced, 3, 1, 0, 0);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
}

/* ---- the HDR plane (RSX_HDR) -------------------------------------------------
 * A host-only target the size of the frame a highlight-plane pipeline
 * (EngPipeline.hdr_plane: a title's own composite, through
 * RSX_FP_OVERRIDE_DIR) draws into, at its second target, while HDR is on:
 * per pixel, packed in R32G32 uint (rsx_draw_backend.hdr_plane_packed), the
 * pixel's HDR colour (RGB9E5) and the 8-bit colour it wrote to the frame.
 * The HDR present pass reads it for the frame it was drawn beside
 * (s_plane_surface) and shows the HDR colour of the pixels that still show
 * what the plane says. RSX_HDR_HIGHLIGHTS=0 leaves it out. */
static ID3D12Resource* s_plane; static D3D12_RESOURCE_STATES s_plane_state;
static ID3D12Resource* s_plane_dead; static u64 s_plane_dead_fence;
static u32 s_plane_w, s_plane_h, s_plane_surface;
static ID3D12DescriptorHeap* s_plane_rtv; static ID3D12DescriptorHeap* s_plane_srv;
/* The plane at w x h (made or made again), for the frame `surface`; 0 if it cannot be. */
static int eng_hdr_plane_ready(u32 surface, u32 w, u32 h)
{
    if (!s_plane_rtv) s_plane_rtv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0);
    if (!s_plane_srv) s_plane_srv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0);
    if (!s_plane_rtv || !s_plane_srv) return 0;
    if (!s_plane || s_plane_w != w || s_plane_h != h) {
        /* A new size (rare): the old one may still be named by the open list
         * or one in flight; released once the submit after it has run. */
        if (s_plane_dead) { fence_wait(s_plane_dead_fence); RELEASE(s_plane_dead); s_plane_dead_fence = 0; }
        if (s_plane) { s_plane_dead = s_plane; s_plane_dead_fence = s_eb->fence; s_plane = NULL; }
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R32G32_UINT;
        s_plane = make_texture(DXGI_FORMAT_R32G32_UINT, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                               D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        if (!s_plane) return 0;
        s_plane_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        s_plane_w = w; s_plane_h = h;
        CALL(s_dev, CreateRenderTargetView, s_plane, NULL, cpu_handle(s_plane_rtv, s_rtv_step, 0));
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R32G32_UINT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
        CALL(s_dev, CreateShaderResourceView, s_plane, &sd, cpu_handle(s_plane_srv, s_srv_step, 0));
        fprintf(stderr, "[rsx engine/d3d12] HDR: plane %ux%u\n", w, h);
    }
    s_plane_surface = surface;
    return 1;
}
/* The pipeline's build with the plane as its second target. */
static ID3D12PipelineState* eng_pso_plane(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (eng_on_draw_thread()) {
        ID3D12PipelineState* fast = __atomic_load_n(&p->psoh[cls], __ATOMIC_ACQUIRE);
        if (fast) return fast;
    }
    for (int tries = 0; tries < 2; tries++) {
        AcquireSRWLockShared(&s_pipe_lock);
        if (!p->vs || !p->hdr_plane || p->failedh[cls]) { ReleaseSRWLockShared(&s_pipe_lock); return NULL; }
        if (p->psoh[cls]) { ID3D12PipelineState* got = p->psoh[cls]; ReleaseSRWLockShared(&s_pipe_lock); return got; }
        const LONG gen = s_scale_gen;
        ID3DBlob* ps_ref = p->ps;
        if (ps_ref) CALL0(ps_ref, AddRef);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        ReleaseSRWLockShared(&s_pipe_lock);
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        if (pd.NumRenderTargets != 1) { RELEASE(ps_ref); return NULL; }
        pd.NumRenderTargets = 2;
        pd.RTVFormats[1] = DXGI_FORMAT_R32G32_UINT;
        pd.BlendState.RenderTarget[1] = pd.BlendState.RenderTarget[0];
        pd.BlendState.RenderTarget[1].BlendEnable = FALSE;
        pd.BlendState.RenderTarget[1].LogicOpEnable = FALSE;
        pd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.BlendState.IndependentBlendEnable = TRUE;
        ID3D12PipelineState* pso = NULL;
        const HRESULT hr = eng_create_pso(&pd, &pso);
        RELEASE(ps_ref);
        int stale = 0;
        AcquireSRWLockExclusive(&s_pipe_lock);
        if (gen != s_scale_gen) { RELEASE(pso); stale = 1; }
        else if (p->psoh[cls]) RELEASE(pso);
        else if (FAILED(hr)) {
            fprintf(stderr, "[rsx engine/d3d12] HDR: highlight-plane pipeline state failed: 0x%08lX (pipeline %u)\n", (long)hr, pipeline);
            p->failedh[cls] = 1;
        }
        else __atomic_store_n(&p->psoh[cls], pso, __ATOMIC_RELEASE);
        ID3D12PipelineState* ret = p->psoh[cls];
        ReleaseSRWLockExclusive(&s_pipe_lock);
        if (!stale) return ret;
    }
    return NULL;
}

static ID3D12PipelineState* eng_pso_ms(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (eng_on_draw_thread()) {
        ID3D12PipelineState* fast = __atomic_load_n(&p->psoms[cls], __ATOMIC_ACQUIRE);
        if (fast) return fast;
    }
    for (int tries = 0; tries < 2; tries++) {
        AcquireSRWLockShared(&s_pipe_lock);
        if (!p->vs || p->failedms[cls]) { ReleaseSRWLockShared(&s_pipe_lock); return NULL; }
        if (p->psoms[cls]) { ID3D12PipelineState* got = p->psoms[cls]; ReleaseSRWLockShared(&s_pipe_lock); return got; }
        /* As eng_pso. A sample count or scale that changed meanwhile makes the
         * build stale: dropped, not published. */
        const u32 n = s_ms_n;
        const LONG gen = s_scale_gen;
        ID3DBlob* ps_ref = p->ps;
        if (ps_ref) CALL0(ps_ref, AddRef);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        ReleaseSRWLockShared(&s_pipe_lock);
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.SampleDesc.Count = n; pd.SampleDesc.Quality = 0;
        pd.RasterizerState.MultisampleEnable = TRUE;
        ID3D12PipelineState* pso = NULL;
        const HRESULT hr = eng_create_pso(&pd, &pso);
        RELEASE(ps_ref);
        int stale = 0;
        AcquireSRWLockExclusive(&s_pipe_lock);
        if (gen != s_scale_gen || n != s_ms_n) { RELEASE(pso); stale = 1; }
        else if (p->psoms[cls]) RELEASE(pso);
        else if (FAILED(hr)) {
            static int nf = 0;
            if (nf < 16 && ++nf) fprintf(stderr, "[rsx engine/d3d12] MSAA x%u pipeline state failed: 0x%08lX (pipeline %u class %d)\n",
                                   n, (long)hr, pipeline, cls);
            p->failedms[cls] = 1;
        }
        else __atomic_store_n(&p->psoms[cls], pso, __ATOMIC_RELEASE);
        ID3D12PipelineState* ret = p->psoms[cls];
        ReleaseSRWLockExclusive(&s_pipe_lock);
        if (!stale) return ret;
    }
    return NULL;
}
/* A pipeline's state with a polygon offset baked in (eng_set_depth_bias), by
 * (pipeline, topology class, sample count, WPOS build, bias, slope). Built on
 * first use; a title uses a handful of offsets (its shadow passes, decals). */
typedef struct {
    u32 pipeline; u8 cls, unscaled; u16 msn; INT bias; float slope;
    ID3D12PipelineState* pso; int failed;
} EngBiasPso;
#define ENG_BIAS_PSO_MAX 512u
static EngBiasPso s_bias_pso[ENG_BIAS_PSO_MAX];
static u32 s_bias_pso_n;
static SRWLOCK s_bias_lock = SRWLOCK_INIT;
static ID3D12PipelineState* eng_pso_bias(u32 pipeline, int cls, int ms, int unscaled, INT bias, float slope)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs) return NULL;
    const u16 msn = ms ? (u16)s_ms_n : 1u;
    if (ms || !p->ps_plain || s_scale == 1.0f) unscaled = 0;
    ID3D12PipelineState* got = NULL; int found = 0;
    AcquireSRWLockShared(&s_bias_lock);
    for (u32 i = 0; i < s_bias_pso_n; i++) {
        const EngBiasPso* e = &s_bias_pso[i];
        if (e->pipeline == pipeline && e->cls == (u8)cls && e->unscaled == (u8)unscaled && e->msn == msn &&
            e->bias == bias && e->slope == slope) { got = e->failed ? NULL : e->pso; found = 1; break; }
    }
    ReleaseSRWLockShared(&s_bias_lock);
    if (found) return got;
    /* The WPOS-undivided build's pixel shader comes from eng_pso_for. */
    if (unscaled && !eng_pso_for(pipeline, cls, 1)) return NULL;
    AcquireSRWLockShared(&s_pipe_lock);
    const LONG gen = s_scale_gen;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
    ID3DBlob* ps_ref = unscaled && p->ps1 ? p->ps1 : p->ps;
    if (ps_ref) CALL0(ps_ref, AddRef);
    if (unscaled && p->ps1) {
        pd.PS.pShaderBytecode = CALL0(p->ps1, GetBufferPointer);
        pd.PS.BytecodeLength  = CALL0(p->ps1, GetBufferSize);
    }
    ReleaseSRWLockShared(&s_pipe_lock);
    pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
    pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                             : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                        : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (msn > 1) { pd.SampleDesc.Count = msn; pd.SampleDesc.Quality = 0; pd.RasterizerState.MultisampleEnable = TRUE; }
    pd.RasterizerState.DepthBias = bias;
    pd.RasterizerState.DepthBiasClamp = 0.0f;
    pd.RasterizerState.SlopeScaledDepthBias = slope;
    ID3D12PipelineState* pso = NULL;
    const HRESULT hr = eng_create_pso(&pd, &pso);
    RELEASE(ps_ref);
    AcquireSRWLockExclusive(&s_bias_lock);
    if (!unscaled && gen != ReadAcquire(&s_scale_gen)) {
        RELEASE(pso);
        ReleaseSRWLockExclusive(&s_bias_lock);
        return NULL;
    }
    for (u32 i = 0; i < s_bias_pso_n; i++) {
        const EngBiasPso* e = &s_bias_pso[i];
        if (e->pipeline == pipeline && e->cls == (u8)cls && e->unscaled == (u8)unscaled && e->msn == msn &&
            e->bias == bias && e->slope == slope) {
            got = e->failed ? NULL : e->pso; found = 1; break;
        }
    }
    if (found) { RELEASE(pso); }
    else if (s_bias_pso_n < ENG_BIAS_PSO_MAX) {
        EngBiasPso* e = &s_bias_pso[s_bias_pso_n++];
        e->pipeline = pipeline; e->cls = (u8)cls; e->unscaled = (u8)unscaled; e->msn = msn;
        e->bias = bias; e->slope = slope; e->failed = FAILED(hr); e->pso = FAILED(hr) ? NULL : pso;
        got = e->pso;
        { static int n = 0; if (n < 8 && ++n)
            fprintf(stderr, "[rsx engine/d3d12] polygon offset: pipeline %u class %d bias %d slope %g x%u%s\n",
                    pipeline, cls, (int)bias, slope, msn, FAILED(hr) ? " -- state FAILED" : ""); }
    } else got = SUCCEEDED(hr) ? pso : NULL;   /* table full: used, not kept (rare) */
    ReleaseSRWLockExclusive(&s_bias_lock);
    return got;
}
/* A new sample count (or off): the twins and the MSAA builds dropped; twins
 * are made again at their next MSAA pass. Lists are drained first. */
static void eng_ms_apply(int want)
{
    eng_gpu_idle();
    eng_copy_pso_stop();
    eng_refresh_clear();
    for (u32 i = 0; i < s_obj_count; i++) {
        EngObj* o = &s_obj[i];
        RELEASE(o->ms);
        o->ms_dirty = o->ms_stale = o->ms_znewer = 0;
        o->zc_flags = 0;   /* (a setting changed: the frame's own clear comes again) */
    }
    s_ms_open_n = 0;
    u32 n = (u32)want;
    while (n > 1 && !(eng_ms_format_ok(DXGI_FORMAT_R8G8B8A8_UNORM, n) && eng_ms_format_ok(DXGI_FORMAT_R16G16B16A16_FLOAT, n) &&
                      eng_ms_format_ok(DXGI_FORMAT_R16G16B16A16_UNORM, n) &&
                      eng_ms_format_ok(ENG_DEPTH_FMT, n))) n >>= 1;
    /* The count changes with the builds dropped: a build thread at one of
     * the old count finds that under the same lock (eng_pso_ms). */
    AcquireSRWLockExclusive(&s_pipe_lock);
    for (u32 i = 0; i < s_pipe_count; i++) {
        eng_copy_clear(&s_pipe[i].copies[1]);
        for (int c = 0; c < 3; c++) {
            RELEASE(s_pipe[i].psoms[c]); s_pipe[i].failedms[c] = 0;
        }
    }
    s_ms_n = n ? n : 1;
    ReleaseSRWLockExclusive(&s_pipe_lock);
    RELEASE(s_snap_copy_ms_ps);
    if (s_ms_n > 1) {
        char src[512];
        const int len = snprintf(src, sizeof src, kSnapCopyMsHLSL, s_ms_n, s_ms_n, s_ms_n);
        s_snap_copy_ms_ps = eng_compile(src, (u32)len, "main", "ps_5_0", "snapshot copy ps (msaa)");
    }
    fprintf(stderr, "[RSX d3d12] MSAA %s\n", s_ms_n > 1 ? (s_ms_n == 2 ? "x2" : s_ms_n == 4 ? "x4" : "x8") : "off");
}

static void eng_encode_draw(const EngRecord* r)
{
    /* Attachments: target A's size rules, as the Metal engine. */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[RSX_BE_MAX_COLOR_TARGETS];
    u32 nrt = 0, tw = 0, th = 0;
    for (u32 k = 0; k < r->nrt && k < RSX_BE_MAX_COLOR_TARGETS; k++) {
        EngObj* o = eng_owner(r->rt[k]);
        if (!o || !o->has_rtv) break;
        if (nrt && (o->w != tw || o->h != th)) break;
        if (!nrt) { tw = o->w; th = o->h; }
        rtv[nrt++] = obj_rtv(r->rt[k]);
    }
    if (nrt != r->nrt) return;   /* the pipeline declares r->nrt attachments */
    u32 depth = r->depth;
    EngObj* z = eng_owner(depth);
    if (z && !z->has_dsv) { z = NULL; depth = 0; }
    if (!nrt && !z) return;
    const int real_depth = z != NULL;
    if (!z) { depth = eng_fallback_depth(tw, th); z = eng_owner(depth); if (!z) return; }
    if (!nrt) { tw = z->w; th = z->h; }
    /* The pass's scale is its first colour target's, else its depth's. A
     * pass at another scale than RSX_SCALE (a shadow map) takes the build
     * that leaves WPOS undivided, as an unscaled one does. */
    const float pass_fx = eng_obj_fx(nrt ? r->rt[0] : depth);
    const int scaled = pass_fx != 1.0f && pass_fx == s_scale;

    /* MSAA: an ordinary 3D draw (a real depth target, depth on, more than
     * one quad) whose attachments are all full-size targets, none a shadow
     * map, draws into their multisampled twins, made here at the first such
     * draw. Only the scene gets twins: the post chain's targets see nothing
     * but full-screen quads, and the UI is quads (a PhyreEngine title draws its UI
     * with the depth test on, into the display buffer).
     * (Twins for those too -- RSX_MS_ALL=1, the old rule -- cost a resolve
     * per pass and blurred nothing worth it.) */
    static int ms_all = -1;
    if (ms_all < 0) { const char* e = getenv("RSX_MS_ALL"); ms_all = e && e[0] == '1'; }
    const int scene_draw = ms_all || r->draw_cls == 0;
    int ms = s_ms_n > 1 && real_depth && scene_draw && eng_ms_ok(z);
    for (u32 k = 0; ms && k < nrt; k++) ms = eng_ms_ok(eng_owner(r->rt[k]));
    if (ms) {
        ms = eng_ms_make(depth);
        for (u32 k = 0; ms && k < nrt; k++) ms = eng_ms_make(r->rt[k]);
    }
    /* Any other draw with a real depth target into targets that already have
     * twins (a full-screen pass over the scene, a 2D sprite with depth off)
     * joins them, so the scene is not resolved and refreshed around it. */
    if (!ms && s_ms_n > 1 && real_depth && !scene_draw && nrt && eng_ms_ok(z)) {
        ms = 1;
        for (u32 k = 0; ms && k < nrt; k++) { EngObj* o = eng_owner(r->rt[k]); ms = o && o->ms != NULL; }
        if (ms) ms = eng_ms_make(depth);
    }
    /* A pass without a real depth target (post-processing, the UI) into
     * targets that already have twins draws into the twins too, against the
     * fallback depth's twin. Single-sampled, it had the twin resolved into
     * the target first and left the twin stale, refreshed by a full-screen
     * draw at the next 3D pass: a 4K resolve and a 4K draw for each of the
     * ~15 such passes Drakengard 3 interleaves with its 3D passes. */
    if (g_rsx_ms_twin < 0) { const char* e = getenv("RSX_MS_TWIN"); g_rsx_ms_twin = !(e && e[0] == '0'); }
    if (!ms && g_rsx_ms_twin > 0 && s_ms_n > 1 && !real_depth && nrt && eng_ms_ok(z)) {
        ms = 1;
        for (u32 k = 0; ms && k < nrt; k++) { EngObj* o = eng_owner(r->rt[k]); ms = o && o->ms != NULL; }
        if (ms) ms = eng_ms_make(depth);
    }
    ID3D12PipelineState* pso = ms ? eng_pso_ms(r->pipeline, topo_class(r->topology))
                                  : eng_pso_for(r->pipeline, topo_class(r->topology), !scaled);
    if (!pso) return;
    /* A highlight-plane pipeline into one target while HDR is on: the plane
     * as its second target (bound below, after the guest's). */
    int plane = 0;
    if (!ms && nrt == 1 && s_hdr_on && s_hdr_highlights && r->pipeline && r->pipeline <= s_pipe_count &&
        s_pipe[r->pipeline - 1].hdr_plane) {
        EngObj* t0 = eng_owner(r->rt[0]);
        ID3D12PipelineState* ph = t0 ? eng_pso_plane(r->pipeline, topo_class(r->topology)) : NULL;
        if (ph && eng_hdr_plane_ready((u32)(t0 - s_obj) + 1, t0->w, t0->h)) {
            pso = ph; plane = 1;
            res_transition(s_plane, &s_plane_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    }
    /* Polygon offset: the variant with the bias baked in. Only against a real
     * depth target -- the fallback depth is nobody's. */
    if (!plane && real_depth && (r->depth_bias || r->depth_slope != 0.0f)) {
        ID3D12PipelineState* pb = eng_pso_bias(r->pipeline, topo_class(r->topology), ms, !scaled,
                                               r->depth_bias, r->depth_slope);
        if (pb) pso = pb;
    }
    if (ms) {
        for (u32 k = 0; k < nrt; k++) {
            if (eng_obj(r->rt[k])->ms_stale) eng_ms_refresh(r->rt[k]);
            rtv[k] = obj_rtv_ms(r->rt[k]);
        }
        if (z->ms_stale) eng_ms_refresh(depth);
        if (real_depth) z->ms_znewer = 1;   /* the fallback depth's twin holds nothing anyone reads back */
        for (u32 k = 0; k < nrt; k++) { EngObj* o = eng_obj(r->rt[k]); res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RENDER_TARGET); }
        res_transition(z->ms, &z->ms_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    } else {
        /* Drawn single-sampled into a target with a twin: the target must
         * have the twin's draws first, and the twin is stale after. */
        for (u32 k = 0; k < nrt; k++) {
            EngObj* o = eng_owner(r->rt[k]);
            if (o && o->ms) { if (o->ms_dirty) eng_ms_resolve(r->rt[k]); o->ms_stale = 1; }
        }
        if (z->ms && z->ms_znewer) eng_ms_depth_sync(depth);
        if (z->zc_flags) eng_ms_clear_due((u32)(z - s_obj) + 1);
        for (u32 k = 0; k < nrt; k++) obj_transition(r->rt[k], D3D12_RESOURCE_STATE_RENDER_TARGET);
        obj_transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    }

    /* Textures, with a unit that names one of this draw's own targets bound
     * to the null texture rather than left in a read/write hazard. */
    D3D12_CPU_DESCRIPTOR_HANDLE srv[ENG_SRV_TABLE];
    for (u32 u = 0; u < ENG_SRV_TABLE; u++) {
        const u32 h = u < RSX_BE_MAX_TEXTURES ? r->tex[u] : r->vtex[u - RSX_BE_MAX_TEXTURES];
        EngObj* o = eng_owner(h);
        int hazard = 0;
        if (o) {
            for (u32 k = 0; k < nrt; k++) if (eng_owner(r->rt[k]) == o) hazard = 1;
            if (z == o) hazard = 1;
        }
        if (!o || hazard) { srv[u] = obj_srv(0); continue; }
        if (o->ms && o->ms_dirty) eng_ms_resolve((u32)(o - s_obj) + 1);
        if (o->zc_flags) eng_ms_clear_due((u32)(o - s_obj) + 1);
        res_transition(o->res, &o->state, ENG_SHADER_READ);
        srv[u] = obj_srv(h);
    }
    bar_flush();
    eng_use_main_rootsig();

    /* The descriptor tables first: a full ring flushes the list
     * (eng_hard_flush), and on the new one nothing is bound and the old
     * tables' slots are reused -- so both are taken again until neither
     * flushed, then everything is bound on the list that draws. */
    D3D12_GPU_DESCRIPTOR_HANDLE st, sm;
    D3D12_GPU_DESCRIPTOR_HANDLE vt;
    for (int tries = 0;; tries++) {
        const u32 gen = s_list_gen;
        st = eng_ps_table(srv);
        vt = eng_vs_table(srv + RSX_BE_MAX_TEXTURES);
        sm = eng_smp_table(r->samp);
        if (gen == s_list_gen || tries) break;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE vsm = sm; vsm.ptr += (UINT64)RSX_BE_MAX_TEXTURES * s_smp_step;
    eng_bound_check();

    static int s_cur_ms;
    int same_targets = s_cur_targets_valid && s_cur_nrt == nrt && s_cur_depth == depth && s_cur_ms == ms && !plane;
    for (u32 k = 0; same_targets && k < nrt; k++) same_targets = s_cur_rt[k] == r->rt[k];
    if (plane) {
        /* the guest's target and the plane; the next draw binds its own again */
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = obj_dsv(depth);
        const D3D12_CPU_DESCRIPTOR_HANDLE two[2] = { rtv[0], cpu_handle(s_plane_rtv, s_rtv_step, 0) };
        CALL(s_list, OMSetRenderTargets, 2, two, FALSE, &dsv);
        s_cur_targets_valid = 0;
    } else if (!same_targets) {
        s_cur_ms = ms;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = ms ? obj_dsv_ms(depth) : obj_dsv(depth);
        CALL(s_list, OMSetRenderTargets, nrt, nrt ? rtv : NULL, FALSE, &dsv);
        for (u32 k = 0; k < RSX_BE_MAX_COLOR_TARGETS; k++) s_cur_rt[k] = k < nrt ? r->rt[k] : 0;
        s_cur_nrt = nrt; s_cur_depth = depth; s_cur_targets_valid = 1;
    }
    eng_bind_pso_topo(pso, r->topology);

    D3D12_VIEWPORT vp; D3D12_RECT sc;
    eng_vp_sc(r, pass_fx, tw, th, &vp, &sc);
    eng_bind_vp_sc(&vp, &sc);
    if (r->stencil_ref != s_bound.sref) { CALL(s_list, OMSetStencilRef, r->stencil_ref); s_bound.sref = r->stencil_ref; }
    if (memcmp(r->blend_color, s_bound.blend, sizeof s_bound.blend)) {
        CALL(s_list, OMSetBlendFactor, r->blend_color);
        memcpy(s_bound.blend, r->blend_color, sizeof s_bound.blend);
    }

    D3D12_GPU_VIRTUAL_ADDRESS vb_va, ib_va; u32 vleft;
    if (!eng_draw_buffers(r, &vb_va, &ib_va, &vleft)) { s_bound_ok = 0; return; }
    eng_bind_geometry(r, vb_va, ib_va, vleft);
    eng_bind_cb0(eng_cb_va(r->vs_cb_off, r->vs_cb_bytes));
    const D3D12_GPU_VIRTUAL_ADDRESS cb4 = eng_cb_va(r->ps_cb_off, r->ps_cb_bytes);
    if (cb4 != s_bound.cb4) { CALL(s_list, SetGraphicsRootConstantBufferView, 4, cb4); s_bound.cb4 = cb4; }
    eng_bind_table(1, &s_bound.t1, st);
    eng_bind_table(3, &s_bound.t3, vt);
    eng_bind_table(2, &s_bound.t2, sm);
    eng_bind_table(5, &s_bound.t5, vsm);

    const int query = s_qheap && r->vis && s_q_used < ENG_QUERIES_PER_SLOT;
    const u32 qi = s_slot * ENG_QUERIES_PER_SLOT + s_q_used;
    if (query) { CALL(s_list, BeginQuery, s_qheap, D3D12_QUERY_TYPE_OCCLUSION, qi); s_gt_queries++; }
    s_gt_draws++;
    if (r->index_count) CALL(s_list, DrawIndexedInstanced, r->index_count, 1, 0, 0, 0);
    else                CALL(s_list, DrawInstanced, r->vertex_count, 1, 0, 0);
    if (query) {
        CALL(s_list, EndQuery, s_qheap, D3D12_QUERY_TYPE_OCCLUSION, qi);
        const u32 lg = !ms ? 0u : s_ms_n == 2 ? 1u : s_ms_n == 4 ? 2u : 3u;
        s_q_vis[s_q_used++] = (r->vis - 1) | (scaled ? ENG_Q_SCALED : 0u) | (lg << ENG_Q_MS_SHIFT);
    }
    if (ms) for (u32 k = 0; k < nrt; k++) eng_ms_touch(r->rt[k], &sc);
}

/* ---- incremental own-target snapshots --------------------------------------
 *
 * A draw that samples the colour target it renders into samples a snapshot
 * of it (eng_color_snapshot), refreshed at that point in the stream by a full
 * copy -- ~0.1 ms of GPU for a 4K RGBA16F target, and Drakengard 3's heat-haze
 * particles ask for ~95 a frame. Between two refreshes the target only
 * changes where the draws into it in between wrote, and those are recorded:
 * draw each of them again, same vertex shader and geometry, viewport and
 * scissor, with a pixel shader that copies the target's pixel into the
 * snapshot, and the snapshot equals the target everywhere again -- exactly,
 * at the cost of the draws' own footprints. Culling and depth are off in the
 * copy, so it covers at least every pixel the draw could have written; more
 * is harmless, those pixels are copies of an unchanged target. Anything else
 * that writes the target (a clear, a copy, an upload, a resolve, a draw with
 * it as a second attachment), more than 16 draws, or a refresh with no
 * earlier one in the same submit takes the full copy. RSX_SNAP_INCR=0: full
 * copies always. */

/* Entries are immutable until the GPU and copy worker have both stopped. */
static EngCopyPso* eng_copy_find(EngPipeline* p, int cls, DXGI_FORMAT fmt, int ms)
{
    AcquireSRWLockShared(&s_pipe_lock);
    EngCopyPso* e = p->copies[!!ms];
    while (e && (e->cls != cls || e->fmt != fmt)) e = e->next;
    ReleaseSRWLockShared(&s_pipe_lock);
    return e;
}

static ID3D12PipelineState* eng_copy_pso_build(u32 pipeline, int cls, DXGI_FORMAT fmt, int ms)
{
    ID3DBlob* ps_blob = ms ? s_snap_copy_ms_ps : s_snap_copy_ps;
    if (!ps_blob || !pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs) return NULL;
    EngCopyPso* entry = eng_copy_find(p, cls, fmt, ms);
    if (entry) return entry->pso;
    entry = (EngCopyPso*)malloc(sizeof *entry);
    if (!entry) return NULL;
    /* As eng_pso: built under no lock, published under it. */
    ID3D12PipelineState* pso = NULL;
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PS.pShaderBytecode = CALL0(ps_blob, GetBufferPointer);
        pd.PS.BytecodeLength = CALL0(ps_blob, GetBufferSize);
        pd.NumRenderTargets = 1;
        for (u32 r = 0; r < 8; r++) pd.RTVFormats[r] = DXGI_FORMAT_UNKNOWN;
        pd.RTVFormats[0] = fmt;
        memset(&pd.BlendState, 0, sizeof pd.BlendState);
        D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
        b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_ZERO; b->BlendOp = D3D12_BLEND_OP_ADD;
        b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_ZERO; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b->LogicOp = D3D12_LOGIC_OP_NOOP;
        b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        memset(&pd.DepthStencilState, 0, sizeof pd.DepthStencilState);
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        const D3D12_DEPTH_STENCILOP_DESC keep = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                                  D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };
        pd.DepthStencilState.FrontFace = keep; pd.DepthStencilState.BackFace = keep;
        pd.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        /* The multisampled twin's copy shader is compiled for the sample
         * count in use, so its states stay off the list. */
        HRESULT hr = ms ? CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso)
                        : eng_create_pso(&pd, &pso);
        if (FAILED(hr)) {
            static int n = 0;
            if (n < 8 && ++n) fprintf(stderr, "[rsx engine/d3d12] snapshot-copy pipeline failed: 0x%08lX\n", (long)hr);
            pso = NULL;
        }
        /* One producer, either the copy worker or the synchronous encoder. */
        entry->cls = cls; entry->fmt = fmt; entry->pso = pso;
        AcquireSRWLockExclusive(&s_pipe_lock);
        entry->next = p->copies[!!ms];
        p->copies[!!ms] = entry;
        ReleaseSRWLockExclusive(&s_pipe_lock);
    }
    return pso;
}

/* Copy pipelines are built on a thread of their own: a pipeline state is
 * milliseconds of driver compile, and on the walker each first use was a
 * hitch. Until one is ready its refreshes take the full copy. With
 * RSX_ASYNC_SHADERS=0 (the replays) they are built in place. */
static SRWLOCK s_cp_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_cp_cv = CONDITION_VARIABLE_INIT;
static struct { u32 pipeline; int cls; DXGI_FORMAT fmt; int ms; } s_cp_req[256];
static u32 s_cp_head, s_cp_tail;      /* ring of requests */
static HANDLE s_cp_thread;
static int s_cp_quit;
static DWORD WINAPI eng_copy_pso_worker(LPVOID arg)
{
    (void)arg;
    rsx_use_every_core();
    for (;;) {
        AcquireSRWLockExclusive(&s_cp_lock);
        while (!s_cp_quit && s_cp_head == s_cp_tail) SleepConditionVariableSRW(&s_cp_cv, &s_cp_lock, INFINITE, 0);
        if (s_cp_quit) { ReleaseSRWLockExclusive(&s_cp_lock); break; }
        const u32 i = s_cp_head % 256u;
        const u32 pl = s_cp_req[i].pipeline; const int cls = s_cp_req[i].cls; const DXGI_FORMAT fmt = s_cp_req[i].fmt;
        const int ms = s_cp_req[i].ms;
        ReleaseSRWLockExclusive(&s_cp_lock);
        eng_copy_pso_build(pl, cls, fmt, ms);
        AcquireSRWLockExclusive(&s_cp_lock);
        s_cp_head++;
        ReleaseSRWLockExclusive(&s_cp_lock);
    }
    return 0;
}
/* The encoder has settled. Finish any build holding shader pointers before
 * replacing them. Abandoned requests can be submitted again on demand. */
static void eng_copy_pso_stop(void)
{
    if (!s_cp_thread) return;
    AcquireSRWLockExclusive(&s_cp_lock);
    s_cp_quit = 1;
    WakeConditionVariable(&s_cp_cv);
    ReleaseSRWLockExclusive(&s_cp_lock);
    WaitForSingleObject(s_cp_thread, INFINITE);
    CloseHandle(s_cp_thread);
    s_cp_thread = NULL;
    s_cp_quit = 0; s_cp_head = s_cp_tail = 0;
}

static ID3D12PipelineState* eng_copy_pso(u32 pipeline, int cls, DXGI_FORMAT fmt, int ms)
{
    if (!(ms ? s_snap_copy_ms_ps : s_snap_copy_ps) || !pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs) return NULL;
    EngCopyPso* entry = eng_copy_find(p, cls, fmt, ms);
    if (entry) return entry->pso;
    static int async = -1;
    if (async < 0) { const char* e = getenv("RSX_ASYNC_SHADERS"); async = !(e && e[0] == '0'); }
    if (!async) return eng_copy_pso_build(pipeline, cls, fmt, ms);
    /* Deduplicate only queued and active builds. Remembering every request
     * forever also suppressed retries after queue overflow or MSAA changes. */
    AcquireSRWLockExclusive(&s_cp_lock);
    for (u32 k = s_cp_head; k != s_cp_tail; k++) {
        const u32 i = k % 256u;
        if (s_cp_req[i].pipeline == pipeline && s_cp_req[i].cls == cls &&
            s_cp_req[i].fmt == fmt && s_cp_req[i].ms == ms) {
            ReleaseSRWLockExclusive(&s_cp_lock);
            return NULL;
        }
    }
    if (!s_cp_thread) {
        s_cp_thread = CreateThread(NULL, 1u << 20, eng_copy_pso_worker, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (s_cp_thread) SetThreadDescription(s_cp_thread, L"rsx copy pipelines");
    }
    if (s_cp_thread && s_cp_tail - s_cp_head < 256u) {
        const u32 i = s_cp_tail++ % 256u;
        s_cp_req[i].pipeline = pipeline; s_cp_req[i].cls = cls; s_cp_req[i].fmt = fmt; s_cp_req[i].ms = ms;
        WakeConditionVariable(&s_cp_cv);
    }
    ReleaseSRWLockExclusive(&s_cp_lock);
    return NULL;
}

/* Draw r's geometry into snapshot S with the copy shader reading target T. */
static int eng_encode_copy_draw(const EngRecord* r, u32 T, u32 S)
{
    EngObj* t = eng_owner(T); EngObj* sn = eng_owner(S);
    if (!t || !sn || !sn->has_rtv) return 0;
    /* From the twin while it holds draws the target lacks. A snapshot used
     * to resolve the whole twin first: at 4K, ~25 snapshots a frame, that
     * resolve was the largest single item of the MSAA frame's GPU time. */
    const int ms = t->ms && t->ms_dirty;
    ID3D12PipelineState* pso = eng_copy_pso(r->pipeline, topo_class(r->topology), sn->fmt, ms);
    if (!pso) return 0;
    D3D12_GPU_VIRTUAL_ADDRESS vb_va, ib_va; u32 vleft;
    if (!eng_draw_buffers(r, &vb_va, &ib_va, &vleft)) return 0;
    D3D12_CPU_DESCRIPTOR_HANDLE srv[ENG_SRV_TABLE];
    for (u32 u = 0; u < ENG_SRV_TABLE; u++) srv[u] = obj_srv(0);
    srv[0] = ms ? obj_srv_ms((u32)(t - s_obj) + 1) : obj_srv(T);
    u32 vt_h[RSX_BE_MAX_VERTEX_TEXTURES] = {0};
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        EngObj* o = eng_owner(r->vtex[u]);
        if (o && o != t && o != sn) { srv[RSX_BE_MAX_TEXTURES + u] = obj_srv(r->vtex[u]); vt_h[u] = r->vtex[u]; }
    }

    if (ms) res_transition(t->ms, &t->ms_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    else    res_transition(t->res, &t->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    res_transition(sn->res, &sn->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) if (vt_h[u]) obj_transition(vt_h[u], ENG_SHADER_READ);
    bar_flush();
    eng_use_main_rootsig();
    /* The tables before what is bound: as eng_encode_draw. */
    D3D12_GPU_DESCRIPTOR_HANDLE st, vt, sm;
    for (int tries = 0;; tries++) {
        const u32 gen = s_list_gen;
        st = eng_ps_table(srv);
        vt = eng_vs_table(srv + RSX_BE_MAX_TEXTURES);
        sm = eng_smp_table(r->samp);
        if (gen == s_list_gen || tries) break;
    }
    eng_bound_check();
    if (!s_cur_targets_valid || s_cur_nrt != ENG_NRT_COPY || s_cur_rt[0] != S) {
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = obj_rtv(S);
        CALL(s_list, OMSetRenderTargets, 1, &rtv, FALSE, NULL);
        s_cur_targets_valid = 1; s_cur_nrt = ENG_NRT_COPY; s_cur_rt[0] = S;
    }
    eng_bind_pso_topo(pso, r->topology);
    D3D12_VIEWPORT vp; D3D12_RECT sc;
    eng_vp_sc(r, eng_obj_fx(T), t->w, t->h, &vp, &sc);
    eng_bind_vp_sc(&vp, &sc);
    eng_bind_geometry(r, vb_va, ib_va, vleft);
    eng_bind_cb0(eng_cb_va(r->vs_cb_off, r->vs_cb_bytes));
    if (s_bound.cb4 == ~0ull) { CALL(s_list, SetGraphicsRootConstantBufferView, 4, s_zero_va); s_bound.cb4 = s_zero_va; }
    D3D12_GPU_DESCRIPTOR_HANDLE vsm = sm; vsm.ptr += (UINT64)RSX_BE_MAX_TEXTURES * s_smp_step;
    eng_bind_table(1, &s_bound.t1, st);
    eng_bind_table(3, &s_bound.t3, vt);
    eng_bind_table(2, &s_bound.t2, sm);
    eng_bind_table(5, &s_bound.t5, vsm);
    if (r->index_count) CALL(s_list, DrawIndexedInstanced, r->index_count, 1, 0, 0, 0);
    else                CALL(s_list, DrawInstanced, r->vertex_count, 1, 0, 0);
    s_snap_copy_draws++;
    return 1;
}

static int src_ok_for_sync(u32 T, u32 S)
{
    EngObj* t = eng_owner(T); EngObj* sn = eng_owner(S);
    return t && sn && sn->has_rtv && t->w == sn->w && t->h == sn->h && t->fmt == sn->fmt;
}

static void eng_pass_mark(const EngRecord* r, u64* cur_key)
{
    int kind; u32 h1, h2 = 0;
    switch (r->kind) {
    case ENG_REC_DRAW:          kind = 0; h1 = r->nrt ? r->rt[0] : 0; h2 = r->depth; break;
    case ENG_REC_CLEAR_COLOR:   kind = 1; h1 = r->rt[0]; break;
    case ENG_REC_CLEAR_DS:
    case ENG_REC_CLEAR_DS_RECT: kind = 2; h1 = r->depth; break;
    case ENG_REC_COLOR_COPY:    kind = 3; h1 = r->resolve_dst; break;
    case ENG_REC_DEPTH_RESOLVE: kind = 4; h1 = r->resolve_dst; break;
    default:                    kind = 5; h1 = 0; break;
    }
    const u64 key = ((u64)kind << 56) | ((u64)(h1 & 0xFFFFFFu) << 24) | (h2 & 0xFFFFFFu);
    u32* n = &s_pass_n[s_slot];
    if (key != *cur_key && *n < ENG_PASS_MAX) {
        CALL(s_list, EndQuery, s_pheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * (ENG_PASS_MAX + 1u) + *n);
        EngPassDesc* d = &s_pass[s_slot][*n];
        memset(d, 0, sizeof *d);
        d->kind = (u8)kind; d->nrt = (u8)(kind == 0 ? r->nrt : 0);
        EngObj* o = eng_owner(h1 ? h1 : h2);
        if (o) { d->w = (u16)o->w; d->h = (u16)o->h; d->fmt = (u32)o->fmt; }
        (*n)++;
        *cur_key = key;
    }
    if (kind == 0 && *n) s_pass[s_slot][*n - 1].draws++;
}

/* ---- DLSS / FSR object motion (rsx_dlss.cpp, "object motion") ---------------
 * After a scene draw that writes depth, the same draw again (its own vertex program, so the same depth: test
 * EQUAL, no writes) into the motion target, with a pixel shader that takes the pixel back to the draw's clip space
 * and through this frame's and the last frame's object -> clip matrices: the object's own motion in render pixels.
 * flag 0 (no matrices for this draw): 30000, "use the camera's". */
static const char kMvPS[] =
    "cbuffer M : register(b1) { float4 A0, A1, A2, A3, T0, T1, T2, T3, dims, flag; };\n"
    "float2 px(float4 q) { return float2(q.x / q.w * 0.5 + 0.5, 0.5 - q.y / q.w * 0.5) * dims.zw; }\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "  if (flag.x < 0.5) return float4(30000, 0, 0, 0);\n"
    "  float4 c = float4(pos.x / dims.x * 2.0 - 1.0, 1.0 - pos.y / dims.y * 2.0, pos.z, 1.0);\n"
    "  float4 a = float4(dot(A0, c), dot(A1, c), dot(A2, c), dot(A3, c));\n"
    "  float4 t = float4(dot(T0, c), dot(T1, c), dot(T2, c), dot(T3, c));\n"
    "  if (a.w <= 1e-6 || t.w <= 1e-6) return float4(30000, 0, 0, 0);\n"
    "  return float4(px(t) - px(a), 0, 1);\n"
    "}\n";
static ID3DBlob* s_mv_ps;
static ID3D12PipelineState* eng_mv_pso(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs || p->mv_failed[cls]) return NULL;
    if (p->mv_pso[cls]) return p->mv_pso[cls];
    if (!s_mv_ps) s_mv_ps = eng_compile(kMvPS, (u32)strlen(kMvPS), "main", "ps_5_0", "dlss motion");
    if (!s_mv_ps) { p->mv_failed[cls] = 1; return NULL; }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
    pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
    pd.PS.pShaderBytecode = CALL0(s_mv_ps, GetBufferPointer);
    pd.PS.BytecodeLength = CALL0(s_mv_ps, GetBufferSize);
    pd.NumRenderTargets = 1;
    for (u32 r = 0; r < 8; r++) pd.RTVFormats[r] = DXGI_FORMAT_UNKNOWN;
    pd.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
    memset(&pd.BlendState, 0, sizeof pd.BlendState);
    D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
    b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_ZERO; b->BlendOp = D3D12_BLEND_OP_ADD;
    b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_ZERO; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b->LogicOp = D3D12_LOGIC_OP_NOOP;
    b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
    memset(&pd.DepthStencilState, 0, sizeof pd.DepthStencilState);
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
    const D3D12_DEPTH_STENCILOP_DESC keep = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                              D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };
    pd.DepthStencilState.FrontFace = keep; pd.DepthStencilState.BackFace = keep;
    pd.DSVFormat = ENG_DEPTH_FMT;
    pd.RasterizerState.DepthBias = 0; pd.RasterizerState.SlopeScaledDepthBias = 0.0f;
    pd.SampleDesc.Count = 1; pd.SampleDesc.Quality = 0;
    pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                             : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                        : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    ID3D12PipelineState* pso = NULL;
    const HRESULT hr = CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    if (FAILED(hr)) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[rsx engine/d3d12] DLSS motion pipeline failed: 0x%08lX\n", (long)hr);
        p->mv_failed[cls] = 1; return NULL;
    }
    p->mv_pso[cls] = pso;
    return pso;
}
static void eng_encode_mv_draw(const EngRecord* r)
{
    EngObj* c0 = eng_owner(r->rt[0]);
    EngObj* z = eng_owner(r->depth);
    if (!c0 || !z || !z->has_dsv || c0->ms || z->ms || r->depth_bias || r->depth_slope != 0.0f) return;
    if (c0 != eng_owner(rsx_dlss_scene_color())) return;
    ID3D12Resource* res = NULL; u32* st = NULL; u64 rtvp = 0; int fresh = 0;
    if (!rsx_dlss_mv_target(c0->w, c0->h, &res, &st, &rtvp, &fresh)) return;
    ID3D12PipelineState* pso = eng_mv_pso(r->pipeline, topo_class(r->topology));
    if (!pso) return;
    D3D12_GPU_VIRTUAL_ADDRESS vb_va, ib_va; u32 vleft;
    if (!eng_draw_buffers(r, &vb_va, &ib_va, &vleft)) return;
    D3D12_CPU_DESCRIPTOR_HANDLE srv[ENG_SRV_TABLE];
    for (u32 u = 0; u < ENG_SRV_TABLE; u++) srv[u] = obj_srv(0);
    u32 vt_h[RSX_BE_MAX_VERTEX_TEXTURES] = {0};
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        EngObj* o = eng_owner(r->vtex[u]);
        if (o && o != c0 && o != z) { srv[RSX_BE_MAX_TEXTURES + u] = obj_srv(r->vtex[u]); vt_h[u] = r->vtex[u]; }
    }
    D3D12_GPU_DESCRIPTOR_HANDLE stt, sm;
    for (int tries = 0;; tries++) {
        const u32 gen = s_list_gen;
        stt = eng_srv_table(srv, ENG_SRV_TABLE);
        sm = eng_smp_table(r->samp);
        if (gen == s_list_gen || tries) break;
    }
    D3D12_RESOURCE_STATES mst = (D3D12_RESOURCE_STATES)*st;
    res_transition(res, &mst, D3D12_RESOURCE_STATE_RENDER_TARGET);
    *st = (u32)mst;
    obj_transition(r->depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) if (vt_h[u]) obj_transition(vt_h[u], ENG_SHADER_READ);
    bar_flush();
    eng_use_main_rootsig();
    D3D12_CPU_DESCRIPTOR_HANDLE rtv; rtv.ptr = (SIZE_T)rtvp;
    if (fresh) { const float none[4] = { 30000.0f, 0.0f, 0.0f, 0.0f }; CALL(s_list, ClearRenderTargetView, rtv, none, 0, NULL); }
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = obj_dsv(r->depth);
    CALL(s_list, OMSetRenderTargets, 1, &rtv, FALSE, &dsv);
    CALL(s_list, SetPipelineState, pso);
    CALL(s_list, IASetPrimitiveTopology, topo_d3d(r->topology));
    D3D12_VIEWPORT vp; D3D12_RECT sc;
    eng_vp_sc(r, eng_obj_fx(r->rt[0]), c0->w, c0->h, &vp, &sc);
    CALL(s_list, RSSetViewports, 1, &vp);
    CALL(s_list, RSSetScissorRects, 1, &sc);
    D3D12_VERTEX_BUFFER_VIEW vbv = { vb_va, vleft, r->stride };
    if (vbv.SizeInBytes > (u64)r->vertex_count * r->stride && !r->index_count) vbv.SizeInBytes = r->vertex_count * r->stride;
    CALL(s_list, IASetVertexBuffers, 0, 1, &vbv);
    if (r->index_count) {
        D3D12_INDEX_BUFFER_VIEW ibv = { ib_va, r->index_count * 4u, DXGI_FORMAT_R32_UINT };
        CALL(s_list, IASetIndexBuffer, &ibv);
    }
    CALL(s_list, SetGraphicsRootConstantBufferView, 0, eng_cb_va(r->vs_cb_off, r->vs_cb_bytes));
    CALL(s_list, SetGraphicsRootConstantBufferView, 4, eng_cb_va(r->mv_cb_off, 160));
    D3D12_GPU_DESCRIPTOR_HANDLE vt = stt; vt.ptr += (UINT64)RSX_BE_MAX_TEXTURES * s_srv_step;
    D3D12_GPU_DESCRIPTOR_HANDLE vsm = sm; vsm.ptr += (UINT64)RSX_BE_MAX_TEXTURES * s_smp_step;
    CALL(s_list, SetGraphicsRootDescriptorTable, 1, stt);
    CALL(s_list, SetGraphicsRootDescriptorTable, 3, vt);
    CALL(s_list, SetGraphicsRootDescriptorTable, 2, sm);
    CALL(s_list, SetGraphicsRootDescriptorTable, 5, vsm);
    if (r->index_count) CALL(s_list, DrawIndexedInstanced, r->index_count, 1, 0, 0, 0);
    else                CALL(s_list, DrawInstanced, r->vertex_count, 1, 0, 0);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
}

/* The upscaler on the scene target (rsx_dlss.cpp), in the open list. */
static void eng_dlss_run(void)
{
    EngObj* c = eng_owner(rsx_dlss_scene_color());
    EngObj* z = eng_owner(rsx_dlss_scene_depth());
    if (!c || !z || !c->res || !z->res) return;
    if (c->ms && c->ms_dirty) eng_ms_resolve((u32)(c - s_obj) + 1);
    if (z->zc_flags) eng_ms_clear_due((u32)(z - s_obj) + 1);   /* a depth clear the MSAA twin has had (RSX_MS_LAZY_CLEAR) */
    bar_flush();
    u32 cst = (u32)c->state, zst = (u32)z->state;
    rsx_dlss_run(s_list, c->res, &cst, (u32)c->fmt, z->res, &zst, c->w, c->h);
    c->state = (D3D12_RESOURCE_STATES)cst; z->state = (D3D12_RESOURCE_STATES)zst;
    /* the upscaler set its own heaps, root signatures and pipeline on the list */
    ID3D12DescriptorHeap* heaps[2] = { s_srv_gpu, s_smp_gpu[s_slot] };
    CALL(s_list, SetDescriptorHeaps, 2, heaps);
    CALL(s_list, SetGraphicsRootSignature, s_rootsig);
    const int q = s_q_used; const u32 su = s_srv_used, sm = s_smp_used;
    eng_reset_bind_state();
    s_q_used = q; s_srv_used = su; s_smp_used = sm;   /* the list's rings keep their place */
}

/* Where the encoder is in the batch being encoded (s_eb). */
enum { ENG_SY_MAX = 8, ENG_SY_DRAWS = 16 };
static struct {
    int begun;        /* its list is open */
    u32 at;           /* records encoded */
    u32 copied;       /* and copies made */
    u64 pass_key;
    /* Per target with a snapshot: whether the snapshot was brought up to date
     * earlier in this submit, and the draws into the target since. */
    struct { u32 surf, snap, n; int valid; u32 idx[ENG_SY_DRAWS]; } sy[ENG_SY_MAX];
    u32 nsy;
} s_enc;

static u64 s_tr_d0; static u32 s_tr_cur;
static void eng_encode_begin(void)
{
    s_slot = s_eb->seq % ENG_FRAMES;
    fence_wait(s_alloc_fence[s_slot]);
    if (tr_on()) {
        const u32 k = s_eb->seq % 256u;
        memset(&s_trs[k], 0, sizeof s_trs[k]);
        s_trs[k].seq = s_eb->seq + 1; s_trs[k].frame = s_tr_frame; s_trs[k].enc = tr_now();
        s_tr_cur = k + 1;
    }
    eng_list_begin();
    /* Opening the list collects GPU timings and can reset the interval
     * counters. Taking this baseline earlier wraps the draw count. */
    s_tr_d0 = s_gt_draws;
    s_enc.begun = 1; s_enc.at = 0; s_enc.copied = 0; s_enc.nsy = 0; s_enc.pass_key = ~0ull;
}

/* The batch's records up to `to`. */
static void eng_encode_records(u32 to)
{
    if (!s_enc.begun) eng_encode_begin();
    EngRecord* const rec = s_eb->rec;
    /* g_rsx_snap_incr: -1 until read from RSX_SNAP_INCR; the host A/B (DOD3_AB=snapincr) flips it. */
    if (g_rsx_snap_incr < 0) { const char* e = getenv("RSX_SNAP_INCR"); g_rsx_snap_incr = !(e && e[0] == '0'); }
    const int incr = g_rsx_snap_incr;
    for (; s_enc.at < to; s_enc.at++) {
        const u32 i = s_enc.at;
        const EngRecord* r = &rec[i];
        if (s_pheap) eng_pass_mark(r, &s_enc.pass_key);
        if (r->kind == ENG_REC_COLOR_COPY) {
            const u32 T = r->depth, S = r->resolve_dst;
            /* The copy draws read the twin while it is the newer of the two
             * (eng_encode_copy_draw); only the full copy needs the target
             * itself brought up to date. */
            EngObj* tobj = eng_owner(T);
            const int tms = g_rsx_ms_twin > 0 && tobj && tobj->ms && tobj->ms_dirty;
            if (!tms && tobj && tobj->ms && tobj->ms_dirty) eng_ms_resolve((u32)(tobj - s_obj) + 1);   /* RSX_MS_TWIN=0: as before */
            u32 k = 0;
            while (k < s_enc.nsy && s_enc.sy[k].surf != T) k++;
            int done = 0;
            EngObj* sobj = eng_owner(S);
            { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_SNAP_DEBUG") ? 1 : 0;
              static unsigned nd = 0;
              if (dbg && nd++ < 60)
                  fprintf(stderr, "[snap-debug] rec %u T=%u S=%u: entry %s valid %d snap-match %d rtv %d pending %u\n",
                          i, T, S, k < s_enc.nsy ? "yes" : "no", k < s_enc.nsy ? s_enc.sy[k].valid : -1, k < s_enc.nsy ? (s_enc.sy[k].snap == S) : -1,
                          sobj ? sobj->has_rtv : -1, k < s_enc.nsy ? s_enc.sy[k].n : 0); }
            int ready = 1;
            if (incr && k < s_enc.nsy && s_enc.sy[k].valid && s_enc.sy[k].snap == S && sobj && sobj->has_rtv) {
                /* Every copy pipeline ready, or the full copy this time. */
                for (u32 j = 0; j < s_enc.sy[k].n; j++)
                    if (!eng_copy_pso(rec[s_enc.sy[k].idx[j]].pipeline, topo_class(rec[s_enc.sy[k].idx[j]].topology), sobj->fmt, tms)) { ready = 0; break; }
            }
            if (incr && ready && k < s_enc.nsy && s_enc.sy[k].valid && s_enc.sy[k].snap == S && sobj && sobj->has_rtv) {
                done = 1;
                for (u32 j = 0; j < s_enc.sy[k].n; j++)
                    if (!eng_encode_copy_draw(&rec[s_enc.sy[k].idx[j]], T, S)) { done = 0; break; }
            }
            if (done) {
                s_snap_incr_n++;
                static int said = 0;
                if (said < 2 && ++said)
                    fprintf(stderr, "[rsx engine/d3d12] own-target snapshot brought up to date by %u copy draw(s) instead of a full copy\n",
                            s_enc.sy[k].n);
            }
            else {
                EngObj* src = eng_owner(T); EngObj* dst = sobj;
                if (src && dst) {
                    if (tms) eng_ms_resolve((u32)(src - s_obj) + 1);
                    res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_COPY_DEST);
                    bar_flush();
                    CALL(s_list, CopyResource, dst->res, src->res);
                    s_snap_full_n++;
                }
            }
            if (k == s_enc.nsy && s_enc.nsy < ENG_SY_MAX) s_enc.nsy++;
            if (k < s_enc.nsy) { s_enc.sy[k].surf = T; s_enc.sy[k].snap = S; s_enc.sy[k].n = 0; s_enc.sy[k].valid = (src_ok_for_sync(T, S)); }
            continue;
        }
        /* Writes to a tracked target: a draw as attachment A is replayable,
         * anything else is not. */
        for (u32 k = 0; k < s_enc.nsy; k++) {
            if (!s_enc.sy[k].valid) continue;
            const u32 T = s_enc.sy[k].surf, S = s_enc.sy[k].snap;
            switch (r->kind) {
            case ENG_REC_DRAW:
                for (u32 a = 0; a < r->nrt && a < RSX_BE_MAX_COLOR_TARGETS; a++) {
                    if (r->rt[a] == S) s_enc.sy[k].valid = 0;
                    if (r->rt[a] != T) continue;
                    if (a == 0 && s_enc.sy[k].n < ENG_SY_DRAWS) s_enc.sy[k].idx[s_enc.sy[k].n++] = i;
                    else s_enc.sy[k].valid = 0;
                }
                break;
            case ENG_REC_CLEAR_COLOR:
                if (r->rt[0] == T || r->rt[0] == S) s_enc.sy[k].valid = 0;
                break;
            case ENG_REC_DEPTH_RESOLVE:
                if (r->resolve_dst == T || r->resolve_dst == S) s_enc.sy[k].valid = 0;
                break;
            case ENG_REC_UPLOAD:
                if (r->depth == T || r->depth == S) s_enc.sy[k].valid = 0;
                break;
            default:
                break;
            }
        }
        if (r->kind == ENG_REC_DRAW && rsx_dlss_active()) {
            /* DLSS / FSR: right before the first draw that reads the finished scene target */
            u32 tex[RSX_BE_MAX_TEXTURES];
            for (u32 t = 0; t < RSX_BE_MAX_TEXTURES; t++) {
                EngObj* o = r->tex[t] ? eng_owner(r->tex[t]) : NULL;
                tex[t] = o ? (u32)(o - s_obj) + 1 : 0;
            }
            EngObj* rto = r->rt[0] ? eng_owner(r->rt[0]) : NULL;
            if (rsx_dlss_before_draw(rto ? (u32)(rto - s_obj) + 1 : 0, tex, RSX_BE_MAX_TEXTURES))
                eng_dlss_run();
        }
        switch (r->kind) {
        case ENG_REC_DRAW:
            eng_encode_draw(r);
            if (r->mv && rsx_dlss_active()) eng_encode_mv_draw(r);
            if ((r->draw_cls & RSX_BE_DRAW_FULLSCREEN) && rsx_dlss_fg_on()) {   /* frame generation's HUD-less image */
                EngObj* o = eng_owner(r->rt[0]);
                if (o && o->res && !o->ms && o->gw == 1280 && o->gh == 720) {
                    bar_flush();
                    u32 st = (u32)o->state;
                    if (rsx_dlss_offer_hudless(s_list, o->res, &st, (u32)o->fmt, o->w, o->h)) o->state = (D3D12_RESOURCE_STATES)st;
                }
            }
            break;
        case ENG_REC_UPLOAD: {
            EngObj* o = eng_owner(r->depth);
            if (o && o->ms) { if (o->ms_dirty) eng_ms_resolve((u32)(o - s_obj) + 1); o->ms_stale = 1; }
            eng_encode_upload(r);
            break; }
        case ENG_REC_CLEAR_COLOR: {
            EngObj* o = eng_owner(r->rt[0]);
            if (!o || !o->has_rtv) break;
            obj_transition(r->rt[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (o->ms) res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            bar_flush();
            CALL(s_list, ClearRenderTargetView, obj_rtv(r->rt[0]), r->clear_rgba, 0, NULL);
            if (o->ms) {   /* both cleared: nothing to resolve or refresh */
                const u32 oh = (u32)(o - s_obj) + 1;
                CALL(s_list, ClearRenderTargetView, obj_rtv_ms(oh), r->clear_rgba, 0, NULL);
                o->ms_dirty = 0; o->ms_stale = 0;
            }
            break; }
        case ENG_REC_CLEAR_DS:
        case ENG_REC_CLEAR_DS_RECT: {
            EngObj* z = eng_owner(r->depth);
            if (!z || !z->has_dsv) break;
            D3D12_CLEAR_FLAGS f = 0;
            if (r->clear_flags & RSX_BE_CLEAR_DEPTH)   f |= D3D12_CLEAR_FLAG_DEPTH;
            if (r->clear_flags & RSX_BE_CLEAR_STENCIL) f |= D3D12_CLEAR_FLAG_STENCIL;
            if (!f) break;
            const u32 zh = (u32)(z - s_obj) + 1;
            if (g_rsx_ms_lazy_clear < 0) { const char* e = getenv("RSX_MS_LAZY_CLEAR"); g_rsx_ms_lazy_clear = !(e && e[0] == '0'); }
            const int lazy = g_rsx_ms_lazy_clear && z->ms && r->kind == ENG_REC_CLEAR_DS;
            if (!lazy) {
                if (z->zc_flags) eng_ms_clear_due(zh);   /* a rectangle after it */
                obj_transition(r->depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            }
            if (z->ms) res_transition(z->ms, &z->ms_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            bar_flush();
            if (r->kind == ENG_REC_CLEAR_DS_RECT) {
                u32 x = r->clear_rect[0], y = r->clear_rect[1], w = r->clear_rect[2], h = r->clear_rect[3];
                if (x >= z->w || y >= z->h) break;
                if (x + w > z->w) w = z->w - x;
                if (y + h > z->h) h = z->h - y;
                D3D12_RECT rc = { (LONG)x, (LONG)y, (LONG)(x + w), (LONG)(y + h) };
                CALL(s_list, ClearDepthStencilView, obj_dsv(r->depth), f, r->clear_depth, r->clear_stencil, 1, &rc);
                if (z->ms) CALL(s_list, ClearDepthStencilView, obj_dsv_ms(zh), f, r->clear_depth, r->clear_stencil, 1, &rc);
            } else {
                if (!lazy) CALL(s_list, ClearDepthStencilView, obj_dsv(r->depth), f, r->clear_depth, r->clear_stencil, 0, NULL);
                else {
                    z->zc_flags |= (u32)f;
                    if (f & D3D12_CLEAR_FLAG_DEPTH) z->zc_depth = r->clear_depth;
                    if (f & D3D12_CLEAR_FLAG_STENCIL) z->zc_stencil = r->clear_stencil;
                }
                if (z->ms) {
                    CALL(s_list, ClearDepthStencilView, obj_dsv_ms(zh), f, r->clear_depth, r->clear_stencil, 0, NULL);
                    if (f == (D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL)) z->ms_stale = 0;
                    if (f & D3D12_CLEAR_FLAG_DEPTH) z->ms_znewer = 0;
                }
            }
            break; }
        case ENG_REC_COLOR_COPY: {
            EngObj* src = eng_owner(r->depth); EngObj* dst = eng_owner(r->resolve_dst);
            if (!src || !dst) break;
            if (src->ms && src->ms_dirty) eng_ms_resolve((u32)(src - s_obj) + 1);
            res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_COPY_DEST);
            bar_flush();
            CALL(s_list, CopyResource, dst->res, src->res);
            break; }
        case ENG_REC_LEVEL_COPY: {
            EngObj* src = eng_owner(r->depth); EngObj* dst = eng_owner(r->resolve_dst);
            if (!src || !dst || !src->res || !dst->res) break;
            const u32 lw = dst->w >> r->up_sub ? dst->w >> r->up_sub : 1u, lh = dst->h >> r->up_sub ? dst->h >> r->up_sub : 1u;
            if (src->w != lw || src->h != lh || src->fmt != dst->fmt) break;   /* rescaled since: the next bind makes a new one */
            if (src->ms && src->ms_dirty) eng_ms_resolve((u32)(src - s_obj) + 1);
            res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_COPY_DEST);
            bar_flush();
            D3D12_TEXTURE_COPY_LOCATION to = {0}, from = {0};
            to.pResource = dst->res; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; to.SubresourceIndex = r->up_sub;
            from.pResource = src->res; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; from.SubresourceIndex = 0;
            CALL(s_list, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
            break; }
        case ENG_REC_MIP_TAIL: {
            EngObj* dst = eng_owner(r->resolve_dst);
            ID3D12PipelineState* pso = dst ? eng_mip_blit_pso(dst->fmt) : NULL;
            if (!dst || !dst->res || !pso || r->up_sub == 0 || r->up_sub >= dst->mips) break;
            if (!s_mip_srv) s_mip_srv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0);
            if (!s_mip_rtv) s_mip_rtv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 256, 0);
            if (!s_mip_srv || !s_mip_rtv) break;
            res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            bar_flush();
            for (u32 m = r->up_sub; m < dst->mips; m++) {
                const u32 mw = dst->w >> m ? dst->w >> m : 1u, mh = dst->h >> m ? dst->h >> m : 1u;
                D3D12_RESOURCE_BARRIER b = {0};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = dst->res;
                b.Transition.Subresource = m;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                CALL(s_list, ResourceBarrier, 1, &b);
                D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
                sd.Format = dst->fmt;
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MostDetailedMip = m - 1u;
                sd.Texture2D.MipLevels = 1;
                const D3D12_CPU_DESCRIPTOR_HANDLE srv = cpu_handle(s_mip_srv, s_srv_step, 0);
                CALL(s_dev, CreateShaderResourceView, dst->res, &sd, srv);
                D3D12_RENDER_TARGET_VIEW_DESC rd = {0};
                rd.Format = dst->fmt;
                rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                rd.Texture2D.MipSlice = m;
                const D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_handle(s_mip_rtv, s_rtv_step, s_mip_rtv_cur++ & 255u);
                CALL(s_dev, CreateRenderTargetView, dst->res, &rd, rtv);
                eng_fullscreen_pass(pso, rtv, mw, mh, srv);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                CALL(s_list, ResourceBarrier, 1, &b);
            }
            break; }
        case ENG_REC_DEPTH_RESOLVE: {
            EngObj* src = eng_owner(r->depth); EngObj* dst = eng_owner(r->resolve_dst);
            ID3D12PipelineState* pso = r->resolve_packed ? s_depth_pack_pso : s_depth_pso;
            if (!src || !dst || !dst->has_rtv || !pso) break;
            /* An MSAA depth twin with passes the target lacks holds the depth:
             * its first sample, whatever the copy's size. A copy smaller than
             * the target is the top-left region the title's texture covers.
             * Drakengard 3 draws its 512x512 shadow maps into a depth target
             * the size of the frame (every depth target is at least that) and
             * a colour target of that size an earlier pass left at the same
             * address, so with MSAA on the pass is multisampled; the shadow
             * map was then read from the single-sampled target, which that
             * pass never wrote, and nothing cast a shadow. */
            ID3D12PipelineState* pms = r->resolve_packed ? s_depth_pack_ms_pso : s_depth_ms_pso;
            if (src->ms && pms && src->ms_znewer && !src->ms_stale) {
                res_transition(src->ms, &src->ms_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                bar_flush();
                if (r->resolve_packed) eng_helper_stencil(src->ms, 1);
                eng_fullscreen_pass(pms, obj_rtv(r->resolve_dst), dst->w, dst->h, obj_srv_ms((u32)(src - s_obj) + 1));
                break;
            }
            if (src->zc_flags) eng_ms_clear_due((u32)(src - s_obj) + 1);
            res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            bar_flush();
            if (r->resolve_packed) eng_helper_stencil(src->res, 0);
            eng_fullscreen_pass(pso, obj_rtv(r->resolve_dst), dst->w, dst->h, obj_srv(r->depth));
            break; }
        }
    }
}

/* The last of the batch: what its list ends with. */
int g_rsx_ms_carry = -1;   /* RSX_MS_CARRY; a host may switch it in a run */
static void eng_encode_end(int present)
{
    /* Every twin's draws into its target before a present; what the next
     * list reads is resolved there (eng_encode_records). */
    if (g_rsx_ms_carry < 0) { const char* e = getenv("RSX_MS_CARRY"); g_rsx_ms_carry = !(e && e[0] == '0'); }
    if (present || !g_rsx_ms_carry) eng_ms_resolve_all();
    /* Close the last pass. */
    if (s_pheap && s_pass_n[s_slot])
        CALL(s_list, EndQuery, s_pheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * (ENG_PASS_MAX + 1u) + s_pass_n[s_slot]);
}

/* ---- submit ---------------------------------------------------------------- */

/* The batch's copies into the vertex pages, those not made yet, as a list of
 * their own to execute before the open one; NULL if there are none. Pages are
 * buffers: they decay to the common state after every execute, so the first
 * copy needs no barrier and the list ends with the one to what draws read. */
static ID3D12GraphicsCommandList* eng_copy_list(void)
{
    const u32 n = (u32)ReadAcquire(&s_eb->copy_n);
    if (s_enc.copied >= n) return NULL;
    /* (a second one in this slot: after a flush, which waited) */
    fence_wait(s_calloc_fence[s_slot]);
    if (!s_calloc[s_slot] &&
        FAILED(CALL(s_dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_calloc[s_slot])))
        return NULL;
    CALL0(s_calloc[s_slot], Reset);
    if (!s_clist) {
        if (FAILED(CALL(s_dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_calloc[s_slot], NULL,
                        &IID_ID3D12GraphicsCommandList, (void**)&s_clist))) { s_clist = NULL; return NULL; }
    } else CALL(s_clist, Reset, s_calloc[s_slot], NULL);
    u64 touched = 0;
    for (; s_enc.copied < n; s_enc.copied++) {
        const u32 k = s_enc.copied, pg = s_eb->copy[k].page - 1;
        const EngStage* st = eng_stage_at(s_eb->copy[k].from);
        if (!st || !s_vpage[pg].res) continue;
        CALL(s_clist, CopyBufferRegion, s_vpage[pg].res, s_eb->copy[k].off, st->res, s_eb->copy[k].from - st->base, s_eb->copy[k].bytes);
        touched |= (u64)1 << pg;
    }
    D3D12_RESOURCE_BARRIER bar[VB_PAGES]; u32 nb = 0;
    for (u32 pg = 0; pg < VB_PAGES; pg++) {
        if (!((touched >> pg) & 1u)) continue;
        memset(&bar[nb], 0, sizeof bar[nb]);
        bar[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar[nb].Transition.pResource = s_vpage[pg].res;
        bar[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bar[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bar[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER;
        nb++;
    }
    if (nb) CALL(s_clist, ResourceBarrier, nb, bar);
    return SUCCEEDED(CALL0(s_clist, Close)) ? s_clist : NULL;
}

/* Close and execute the open list; signal the batch's fence (0: the list
 * goes on in another, and it is a value between). Rings and queries of the
 * list are the caller's to account for. */
static u64 eng_submit_list(u64 batch_fence)
{
    bar_flush();
    if (s_q_used && s_qread)
        CALL(s_list, ResolveQueryData, s_qheap, D3D12_QUERY_TYPE_OCCLUSION, s_slot * ENG_QUERIES_PER_SLOT, s_q_used,
             s_qread, (UINT64)s_slot * ENG_QUERIES_PER_SLOT * 8u);
    if (s_pheap && s_pass_n[s_slot])
        CALL(s_list, ResolveQueryData, s_pheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * (ENG_PASS_MAX + 1u), s_pass_n[s_slot] + 1u,
             s_pread, (UINT64)s_slot * (ENG_PASS_MAX + 1u) * 8u);
    if (s_tsheap) {
        CALL(s_list, EndQuery, s_tsheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * 2u + 1u);
        CALL(s_list, ResolveQueryData, s_tsheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * 2u, 2, s_tsread, (UINT64)s_slot * 16u);
    }
    HRESULT hr = CALL0(s_list, Close);
    if (SUCCEEDED(hr) && s_list_bad_copy && s_copy_strict_test) hr = E_INVALIDARG;   /* as a runtime without the relaxation fails it */
    s_list_bad_copy = 0;
    s_list_open = 0;
    int copies = 0;
    if (FAILED(hr)) {
        fprintf(stderr, "[rsx engine/d3d12] command list Close failed: 0x%08lX (removed 0x%08lX)\n",
                (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
        s_ready = 0;
    } else {
        ID3D12CommandList* lists[2] = { (ID3D12CommandList*)eng_copy_list(), (ID3D12CommandList*)s_list };
        copies = lists[0] != NULL;
        if (s_tsheap) QueryPerformanceCounter(&s_ts_slot[s_slot].cpu_exec);
        s_ts_slot[s_slot].tr = 0;
        EngTrSub* ts = tr_on() && s_tr_cur ? &s_trs[s_tr_cur - 1] : NULL;
        if (ts) { s_ts_slot[s_slot].tr = s_tr_cur; ts->exec = tr_now(); ts->recs = s_enc.at; ts->queries = s_q_used; ts->draws = (u32)(s_gt_draws - s_tr_d0); ts->wait = s_submit_kind; ts->rec = s_eb->first_record_ms; }
        CALL(s_queue, ExecuteCommandLists, copies ? 2u : 1u, copies ? lists : lists + 1);
        if (ts) ts->done = tr_now();
    }
    u64 f = batch_fence;
    if (f) { CALL(s_queue, Signal, s_fence, f); s_fence_exec = f; s_fence_sub = 0; }
    else f = fence_signal();
    if (FAILED(hr)) return f;
    s_alloc_fence[s_slot] = f;
    if (copies) s_calloc_fence[s_slot] = f;
    if (s_tsheap) { s_ts_slot[s_slot].fence = f; s_ts_slot[s_slot].kind = s_submit_kind; }
    return f;
}

/* The queries of the list about to be submitted, for eng_poll_submits. */
static void eng_sub_queries(EngSubmit* sub)
{
    sub->q_slot = s_slot; sub->q_count = s_q_used;
    if (s_q_used) {
        sub->q_vis = (u32*)malloc(s_q_used * sizeof(u32));
        if (sub->q_vis) memcpy(sub->q_vis, s_q_vis, s_q_used * sizeof(u32)); else sub->q_count = 0;
    }
}

/* Submit the batch being encoded, all of whose records are. */
static void eng_batch_submit(void)
{
    eng_sub_queries(s_eb->sub);
    s_submit_kind = s_eb->wait;
    eng_submit_list(s_eb->fence);
    s_submit_kind = 0;
    s_enc.begun = 0; s_enc.at = 0;
}

/* ---- the encoder thread ------------------------------------------------------
 *
 * Turning the records into a command list -- barriers, tables, pipeline
 * states, the driver behind each -- and submitting it is as much work as
 * recording them, a millisecond to four a frame, and it was all done on the
 * walker at the submit. With RSX_ENCODE_THREAD=1 a thread of its own does it
 * while the walker goes on: every ENG_PUB records, and at each submit, the
 * walker hands over what it recorded; the encoder appends it to the open list
 * and, when the batch is closed, submits it. The records, their order and
 * where the lists end are the same, and so is the picture. What the walker
 * waits for is as before: the fence of a submit whose reports it needs, and
 * at a present the encoder itself (eng_enc_drain), after which the walker has
 * the open list to itself and ends it with the present passes.
 *
 * Whose is what: the encoder has the list, the rings, the queries of the
 * list, the objects' states and everything else eng_encode_* keeps; the
 * walker the tables (objects, views, samplers, buffers, stage chunks), where
 * it only fills slots no record in flight names and frees them by the fence
 * of the batch that may (known before the batch is submitted). Where the
 * walker needs the list -- a present, a readback, resources made again -- it
 * drains the encoder first; and before a setting the encoding reads changes
 * (the scale), it submits what is recorded. Not used while the scene is
 * drawn at another size than the frame (an upscaler): that code makes and
 * releases objects as it encodes, and reads the draw engine's view. */
#define ENG_PUB 16u
static __declspec(align(64)) volatile LONG s_tick;     /* bumped by the walker when there is work */
static __declspec(align(64)) volatile LONG s_tock;     /* the last of those the encoder is done with */
static __declspec(align(64)) volatile LONG s_ebi;      /* batches submitted */
static __declspec(align(64)) volatile LONG s_enc_sleep;
static volatile LONG s_enc_waited, s_enc_quit, s_batch_waited;
static __declspec(align(64)) LONG s_wbi;               /* the batch being recorded */
static u32 s_pub_at;                                   /* records of it handed over */
static HANDLE s_enc_thread;
int g_rsx_encode_thread = -1;   /* RSX_ENCODE_THREAD; a host may switch it in a run */
static u64 s_spin_cycles;

/* A short spin (about 40 us) before a sleep: the other side is usually a few
 * records away, and a sleep and its wake cost more than that. */
static int spin_while_equal(volatile LONG* v, LONG seen)
{
    const u64 t0 = __rdtsc();
    while (ReadAcquire(v) == seen) {
        if (__rdtsc() - t0 > s_spin_cycles) return 0;
        YieldProcessor();
    }
    return 1;
}

/* Everything handed over so far. */
static void eng_enc_run(void)
{
    for (;;) {
        EngBatch* b = s_eb;
        const LONG closed = ReadAcquire(&b->closed);   /* before pub, which is then the last */
        const u32 n = (u32)ReadAcquire(&b->pub);
        if (s_enc.at < n && s_ready) eng_encode_records(n);
        if (!closed) return;
        if (s_ready && s_enc.begun) {
            eng_encode_end(0);
            eng_batch_submit();
        } else {   /* the device is gone */
            CALL(s_queue, Signal, s_fence, b->fence);
            s_fence_exec = b->fence; s_fence_sub = 0;
            s_enc.begun = 0; s_enc.at = 0;
        }
        b->pub = 0; b->closed = 0;
        s_eb = &s_batch[(u32)(s_ebi + 1) % ENG_BATCHES];
        /* Pair the release with the walker's waiter registration. Either it
         * sees the new slot on its recheck, or we see the waiter and wake it. */
        InterlockedIncrement(&s_ebi);
        if (s_batch_waited) WakeByAddressSingle((void*)&s_ebi);
    }
}

static DWORD WINAPI eng_encoder(LPVOID arg)
{
    (void)arg;
    LONG seen = 0;
    s_enc_tid = GetCurrentThreadId();
    for (;;) {
        const LONG t = ReadAcquire(&s_tick);
        if (t == seen) {
            if (!spin_while_equal(&s_tick, seen)) {
                InterlockedExchange(&s_enc_sleep, 1);
                if (ReadAcquire(&s_tick) == seen) WaitOnAddress(&s_tick, &seen, sizeof seen, INFINITE);
                WriteRelease(&s_enc_sleep, 0);
            }
            continue;
        }
        if (s_enc_quit) return 0;
        eng_enc_run();
        seen = t;
        InterlockedExchange(&s_tock, t);
        if (s_enc_waited) WakeByAddressAll((void*)&s_tock);
    }
}

static void eng_enc_wake(void)
{
    /* Publish the records and order the following sleeper check against the
     * encoder's interlocked registration, in one operation. */
    InterlockedIncrement(&s_tick);
    if (s_enc_sleep) WakeByAddressSingle((void*)&s_tick);
}
/* Whether the encoder may be given work now. Once it may not (an upscaler was
 * switched on), the rest of the batch is the walker's to encode, and the next
 * batch is opened without it. */
static int eng_enc_wanted(void)
{
    if (g_rsx_encode_thread < 0) {
        const char* e = getenv("RSX_ENCODE_THREAD");
        g_rsx_encode_thread = e && *e && *e != '0';
    }
    /* ps3recomp-ce: not with the DLSS / FSR hooks (rsx_dlss.cpp makes its motion target and
     * runs on the list as it encodes). */
    return g_rsx_encode_thread && s_ready && !rsx_dlss_hooks_on();
}
/* The records so far, to the encoder. */
static void eng_enc_publish(void)
{
    if (s_pub_at == s_rec_count || !eng_enc_wanted()) return;
    s_pub_at = s_rec_count;
    WriteRelease(&s_wb->pub, (LONG)s_rec_count);
    eng_enc_wake();
}
/* The walker is the only waiter on either progress counter. Register before
 * rechecking, paired with the encoder's interlocked progress update. A
 * timeout only rechecks the counter: it never releases a batch or a fence. */
static void eng_wait_progress(volatile LONG* progress, LONG seen, volatile LONG* waiting)
{
    if (spin_while_equal(progress, seen)) return;
    static int trace = -1;
    if (trace < 0) trace = getenv("RSX_HITCH_LOG") || getenv("RSX_SYNC_STATS");
    const double start = trace ? tr_now() : 0.0;
    u32 timeouts = 0;
    InterlockedExchange(waiting, 1);
    while (ReadAcquire(progress) == seen) {
        if (!WaitOnAddress(progress, &seen, sizeof seen, 2) && GetLastError() == ERROR_TIMEOUT) {
            timeouts++;
            /* A pending tick must not leave a sleeping encoder stranded. */
            if (s_enc_sleep && ReadAcquire(&s_tick) != ReadAcquire(&s_tock))
                WakeByAddressSingle((void*)&s_tick);
        }
    }
    WriteRelease(waiting, 0);
    if (trace) {
        const double ms = tr_now() - start;
        if (ms > 5.0)
            fprintf(stderr, "[rsx engine/d3d12] encoder %s wait %.2f ms, %u timeouts, progress %ld -> %ld\n",
                    progress == &s_ebi ? "batch slot" : "drain", ms, timeouts, seen, ReadAcquire(progress));
    }
}

/* The walker waits until the encoder has done all it was given. */
static void eng_enc_wait_tock(void)
{
    const LONG want = s_tick;
    for (;;) {
        const LONG have = ReadAcquire(&s_tock);
        if (have == want) return;
        eng_wait_progress(&s_tock, have, &s_enc_waited);
    }
}
/* Every record so far encoded and every batch before this one submitted. The
 * batch being recorded may have its list open, and it is the caller's. */
static void eng_enc_drain(void)
{
    if (!s_enc_on || GetCurrentThreadId() == s_enc_tid) return;
    eng_enc_publish();
    eng_enc_wait_tock();
}
/* ... and no list open: what is recorded is submitted. */
static void eng_enc_settle(void)
{
    if (!s_enc_on) return;
    eng_enc_drain();
    if (s_enc.begun) eng_submit(0, 1);
    eng_enc_drain();
}

static int eng_enc_start(void)
{
    if (s_enc_thread) return 1;
    if (!s_enc_event) s_enc_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!s_enc_event) return 0;
    /* (time stamps run at the base clock: 2 to 4.5 GHz) */
    SYSTEM_INFO si; GetSystemInfo(&si);
    s_spin_cycles = si.dwNumberOfProcessors >= 6 ? 120000u : 0;
    s_tick = s_tock = 0; s_enc_quit = 0;
    s_enc_thread = CreateThread(NULL, 1u << 20, eng_encoder, NULL, 0, NULL);
    if (!s_enc_thread) return 0;
    SetThreadDescription(s_enc_thread, L"rsx encoder");
    return 1;
}
static void eng_enc_stop(void)
{
    if (!s_enc_thread) return;
    if (s_enc_on) eng_enc_settle();
    s_enc_quit = 1;
    eng_enc_wake();
    WaitForSingleObject(s_enc_thread, 5000);
    CloseHandle(s_enc_thread); s_enc_thread = NULL; s_enc_tid = 0;
    if (s_enc_event) { CloseHandle(s_enc_event); s_enc_event = NULL; }
    s_enc_on = 0;
}

/* The next batch to record into; the last one (if any) is submitted, or the
 * encoder's to submit. */
static void eng_batch_open(void)
{
    s_submit_probe_at = 0;
    const int want = eng_enc_wanted();
    if (want != s_enc_on) {
        eng_enc_drain();
        s_enc_on = want && eng_enc_start();
        if (s_enc_on != want) g_rsx_encode_thread = 0;
        s_wbi = 0; s_ebi = 0; s_eb = &s_batch[0];
        for (u32 i = 0; i < ENG_BATCHES; i++) { s_batch[i].pub = s_batch[i].closed = 0; s_batch[i].chain_n = s_batch[i].copy_n = 0; }
        fprintf(stderr, "[RSX d3d12] encoder thread %s\n", s_enc_on ? "on" : "off");
    }
    while (s_enc_on) {   /* a free one */
        const LONG have = ReadAcquire(&s_ebi);
        if (s_wbi - have < ENG_BATCHES) break;
        eng_wait_progress(&s_ebi, have, &s_batch_waited);
    }
    s_wb = &s_batch[s_enc_on ? (u32)s_wbi % ENG_BATCHES : 0];
    s_wb->chain_n = 0; s_wb->copy_n = 0;
    s_wb->fence = s_fence_value + ENG_FENCE_STEP;
    s_wb->seq = s_submit_seq;
    s_wb->sub = NULL; s_wb->wait = 0;
    s_pub_at = 0;
}

static EngRecord* eng_rec_new(void)
{
    if (s_enc_on && s_rec_count - s_pub_at >= ENG_PUB) eng_enc_publish();
    if (!s_rec_count && tr_on()) s_wb->first_record_ms = tr_now();
    return &s_wb->rec[s_rec_count++];
}

/* A completed submit: its query counts and the reports waiting on them. */
static void eng_poll_submits(void)
{
    for (;;) {
        /* Oldest first: a report rides on the submit open when the walker met
         * it, and the queries it counts may be in an earlier one, whose counts
         * have to be in before it reads them. In table order a later submit in
         * a lower slot was delivered first. */
        EngSubmit* s = NULL;
        for (int i = 0; i < ENG_MAX_SUBMITS; i++)
            if (s_sub[i].live && (!s || s_sub[i].fence < s->fence)) s = &s_sub[i];
        if (!s || !fence_done(s->fence)) break;
        if (s->q_count && s_qread) {
            D3D12_RANGE rg = { (SIZE_T)s->q_slot * ENG_QUERIES_PER_SLOT * 8u, ((SIZE_T)s->q_slot * ENG_QUERIES_PER_SLOT + s->q_count) * 8u };
            u64* p = NULL;
            if (SUCCEEDED(CALL(s_qread, Map, 0, &rg, (void**)&p))) {
                for (u32 k = 0; k < s->q_count; k++)
                    InterlockedExchangeAdd64((volatile LONG64*)&s_vis_count[s->q_vis[k] & ENG_Q_INDEX],
                                             (LONG64)eng_q_count(s->q_vis[k], p[s->q_slot * ENG_QUERIES_PER_SLOT + k]));
                D3D12_RANGE wr = {0, 0}; CALL(s_qread, Unmap, 0, &wr);
            }
        }
        for (u32 k = 0; k < s->n_reports; k++) {
            rsx_draw_engine_query_result(s->reports[k].index, s_vis_count[s->reports[k].slot]);
        }
        free(s->q_vis); free(s->reports);
        memset(s, 0, sizeof *s);
    }
}

static void eng_dump_frame(u32 surface);

/* A paced present (rsx_present_pace.h) on a thread of its own. The pacing
 * holds a frame back for a few milliseconds; on the walker that is a few
 * milliseconds before the next frame's commands are looked at, and a title
 * that waits for its flip, or for a query the walker has not reached, loses
 * them from every frame (Drakengard 3 with a cap that follows its frame
 * times: 95 fps became 69). So the walker hands the present over and goes
 * on; it needs it done only where it needs the swap chain itself -- before
 * the next frame's back buffer, and before the swap chain is changed or let
 * go -- and there it asks for the frame at once (eng_present_join).
 * Not in exclusive full screen, where DXGI calls back into the window's
 * thread from Present and that thread must not be waiting for this one. */
static HANDLE s_pres_thread, s_pres_go, s_pres_done;
static volatile LONG s_pres_quit;
static UINT s_pres_interval, s_pres_flags;

/* Variable refresh (G-Sync / FreeSync) in use, as the display shows it: a
 * fixed-refresh display refreshes at its mode's rate whatever the frame rate
 * (825 times in 5 s at 165 Hz), a variable one once per frame. So over each
 * 2 s window in which the presents came well below the refresh rate (the 60
 * fps menus, say), the refresh count tells which. Variable refresh follows the
 * foreground window only: it is measured there, and a window in the
 * background counts as fixed (rsx_d3d12_vrr), until it has the focus again. Read
 * by the host (rsx_d3d12_vrr) to cap the frame rate just under the refresh
 * there, as NVIDIA Reflex games do: at the refresh a v-synced game would wait
 * on it with frames queued, and one without v-sync would tear; either way it
 * leaves the variable range. Presents with or without v-sync tell the same
 * (a torn present still starts a refresh of its own on a variable display). */
static volatile LONG s_vrr_state = -1;      /* -1 not known yet, 0 fixed, 1 variable */
static volatile LONG s_vrr_hz = 0;          /* the window's display's refresh rate */

int rsx_d3d12_vrr(int* hz)
{
    if (hz) *hz = (int)s_vrr_hz;
    return s_vrr_state == 1 && GetForegroundWindow() == s_hwnd ? 1 : s_vrr_state < 0 ? -1 : 0;
}

static void eng_vrr_track(UINT interval)
{
    static LARGE_INTEGER qf; static double w0; static UINT n, src0;
    (void)interval;
    if (!s_swap) return;
    n++;
    LARGE_INTEGER q;
    if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q);
    const double now = (double)q.QuadPart / (double)qf.QuadPart;
    if (w0 > 0.0 && now - w0 < 2.0) return;
    DXGI_FRAME_STATISTICS st;
    const int ok = SUCCEEDED(CALL(s_swap, GetFrameStatistics, &st));
    if (!s_vrr_hz || !w0) {
        HMONITOR mon = MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFOEXW mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
        DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        if (GetMonitorInfoW(mon, (MONITORINFO*)&mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
            s_vrr_hz = (LONG)dm.dmDisplayFrequency;
    }
    if (ok && w0 > 0.0 && s_vrr_hz > 60) {
        const double dt = now - w0, hz = (double)s_vrr_hz;
        const double rate = n / dt, refreshes = (double)(st.SyncRefreshCount - src0);
        LONG v = s_vrr_state;   /* measured in the foreground only; rsx_d3d12_vrr asks for the foreground too */
        if (GetForegroundWindow() == s_hwnd && rate < 0.8 * hz) v = refreshes < 0.85 * hz * dt ? 1 : 0;
        if (v != s_vrr_state) {
            fprintf(stderr, "[RSX d3d12] variable refresh %s (%.0f presents/s, %.0f refreshes/s, display %ld Hz)\n",
                    v ? "in use" : "not in use", rate, refreshes / dt, (long)s_vrr_hz);
            InterlockedExchange(&s_vrr_state, v);
        }
    }
    w0 = now; n = 0;
    if (ok) src0 = st.SyncRefreshCount; else w0 = 0.0;
}

/* RSX_PRESENT_STATS=1 (diagnostic): every 5 s, what the display did with
 * the presents, from DXGI's frame statistics -- presents made, presents that
 * reached the screen, display refreshes meanwhile, and the spacing of the
 * frames on screen (SyncQPCTime) in refresh periods of the current mode: on a
 * fixed-refresh v-synced display every frame lasts a whole number of periods
 * and the refresh count is the mode's (825 in 5 s at 165 Hz) whatever the
 * frame rate; with variable refresh (G-Sync, foreground window only) the
 * refresh count follows the frame rate and SyncQPCTime is not updated for
 * every frame, so the spacing figures mean nothing there. */
/* Frames rendered but not shown because the display had no room (RSX_PRESENT_SKIP), since the start. */
unsigned rsx_d3d12_presents_skipped(void) { return s_presents_skipped; }

static void eng_present_stats(UINT interval, UINT flags)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_PRESENT_STATS"); on = e && *e && *e != '0'; }
    if (!on || !s_swap) return;
    static LARGE_INTEGER qf; static double t_next, last_sync_t;
    static UINT last_pc, last_prc, last_src, last_pc_rep, n_calls, n_fail, sync_n;
    static UINT bins[8];   /* <0.9, 0.9-1.1, 1.1-1.9, 1.9-2.1, 2.1-2.9, 2.9-3.1, >3.1 periods; [7] unused */
    static double dmin = 1e9, dmax;
    if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    const double now = (double)q.QuadPart / (double)qf.QuadPart;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    static DWORD hz;
    if (!hz && EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm)) hz = dm.dmDisplayFrequency;
    const double period = hz ? 1.0 / (double)hz : 0.0;
    n_calls++;
    DXGI_FRAME_STATISTICS st;
    if (FAILED(CALL(s_swap, GetFrameStatistics, &st))) { n_fail++; }
    else if (st.PresentCount != last_pc) {
        const double t = (double)st.SyncQPCTime.QuadPart / (double)qf.QuadPart;
        const UINT dp = st.PresentCount - last_pc;
        if (last_pc && last_sync_t > 0.0 && dp == 1 && period > 0.0) {
            const double d = t - last_sync_t, r = d / period;
            const int b = r < 0.9 ? 0 : r < 1.1 ? 1 : r < 1.9 ? 2 : r < 2.1 ? 3 : r < 2.9 ? 4 : r < 3.1 ? 5 : 6;
            bins[b]++; sync_n++;
            if (d < dmin) dmin = d; if (d > dmax) dmax = d;
        }
        last_sync_t = t; last_pc = st.PresentCount;
    }
    if (now >= t_next) {
        if (t_next > 0.0 && SUCCEEDED(CALL(s_swap, GetFrameStatistics, &st))) {
            fprintf(stderr, "[present-stats] display %lu Hz, interval %u flags 0x%X: %u presents, %u shown, %u refreshes"
                    " (sync), %u (present); frame on screen in periods <0.9:%u ~1:%u 1-2:%u ~2:%u 2-3:%u ~3:%u >3:%u"
                    " (min %.2f max %.2f ms), %u stats failures\n",
                    (unsigned long)hz, interval, flags, n_calls, st.PresentCount - last_pc_rep,
                    st.SyncRefreshCount - last_src, st.PresentRefreshCount - last_prc,
                    bins[0], bins[1], bins[2], bins[3], bins[4], bins[5], bins[6],
                    sync_n ? dmin * 1000.0 : 0.0, sync_n ? dmax * 1000.0 : 0.0, n_fail);
        }
        if (t_next > 0.0) {   /* the window's place: variable refresh (G-Sync) follows the foreground window */
            RECT wr = {0}; GetWindowRect(s_hwnd, &wr);
            fprintf(stderr, "[present-stats] window %ld,%ld %ldx%ld, %s%s\n",
                    wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
                    GetForegroundWindow() == s_hwnd ? "in the foreground" : "NOT in the foreground",
                    IsIconic(s_hwnd) ? ", minimised" : "");
        }
        if (SUCCEEDED(CALL(s_swap, GetFrameStatistics, &st))) { last_src = st.SyncRefreshCount; last_prc = st.PresentRefreshCount; last_pc_rep = st.PresentCount; }
        n_calls = 0; n_fail = 0; sync_n = 0; memset(bins, 0, sizeof bins); dmin = 1e9; dmax = 0.0;
        t_next = now + 5.0;
    }
}

static DWORD WINAPI eng_present_thread(LPVOID arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(s_pres_go, INFINITE);
        if (s_pres_quit) break;
        rsx_present_pace();
        const HRESULT hr = CALL(s_swap, Present, s_pres_interval, s_pres_flags);
        eng_present_stats(s_pres_interval, s_pres_flags);
        eng_vrr_track(s_pres_interval);
        if (FAILED(hr)) {
            static int n = 0;
            if (n < 8 && ++n) fprintf(stderr, "[rsx engine/d3d12] Present failed: 0x%08lX (removed 0x%08lX)\n",
                                 (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
        }
        SetEvent(s_pres_done);
    }
    return 0;
}

/* The present handed over last has been made. If it is still being held for
 * its turn, it is shown now: the walker waits for a present, never for the
 * pacing of one. */
static void eng_present_join(void)
{
    if (!s_pres_thread || WaitForSingleObject(s_pres_done, 0) == WAIT_OBJECT_0) return;
    rsx_present_pace_hurry(1);
    WaitForSingleObject(s_pres_done, INFINITE);
    rsx_present_pace_hurry(0);
}

/* 0 when there is no thread to give it to: the caller presents itself. */
static int eng_present_async(UINT interval, UINT flags)
{
    if (!s_pres_thread) {
        if (!s_pres_go) s_pres_go = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!s_pres_done) s_pres_done = CreateEventA(NULL, TRUE, TRUE, NULL);
        if (!s_pres_go || !s_pres_done) return 0;
        s_pres_quit = 0;
        s_pres_thread = CreateThread(NULL, 0, eng_present_thread, NULL, 0, NULL);
        if (!s_pres_thread) return 0;
    }
    s_pres_interval = interval; s_pres_flags = flags;
    ResetEvent(s_pres_done);
    SetEvent(s_pres_go);
    return 1;
}

static void eng_present_thread_stop(void)
{
    if (s_pres_thread) {
        eng_present_join();
        s_pres_quit = 1;
        SetEvent(s_pres_go);
        WaitForSingleObject(s_pres_thread, 2000);
        CloseHandle(s_pres_thread);
        s_pres_thread = NULL;
    }
    if (s_pres_go) { CloseHandle(s_pres_go); s_pres_go = NULL; }
    if (s_pres_done) { CloseHandle(s_pres_done); s_pres_done = NULL; }
}

static void eng_swapchain_release(void)
{
    if (!s_swap) return;
    eng_present_join();
    if (s_display == DISP_FULLSCREEN) CALL(s_swap, SetFullscreenState, FALSE, NULL);
    for (u32 i = 0; i < 3; i++) RELEASE(s_backbuf[i]);
    rsx_dlss_swapchain_release(0);   /* frame generation's context and its reference to the proxy */
    if (s_lat_wait) { CloseHandle(s_lat_wait); s_lat_wait = NULL; }
    RELEASE(s_swap);
    rsx_dlss_swapchain_release(1);   /* the proxy itself */
}

/* RSX_DISPLAY / RSX_FULLSCREEN / RSX_WINDOW -> s_display and the window
 * size: a windowed window of RSX_WINDOW (else the base size), the others
 * over the display the window is on (eng_monitor), at its current mode. */
static void eng_read_display(void)
{
    s_monitor = eng_monitor(&s_mon_rect);
    const char* dm = getenv("RSX_DISPLAY");
    const char* fs = getenv("RSX_FULLSCREEN");
    s_display = DISP_WINDOWED;
    if (dm && *dm) {
        if (!_stricmp(dm, "borderless")) s_display = DISP_BORDERLESS;
        else if (!_stricmp(dm, "fullscreen") || !_stricmp(dm, "exclusive")) s_display = DISP_FULLSCREEN;
        else if (_stricmp(dm, "windowed") && _stricmp(dm, "window"))
            fprintf(stderr, "[RSX d3d12] RSX_DISPLAY=%s ignored (windowed, borderless or fullscreen)\n", dm);
    } else if (fs && *fs && *fs != '0') s_display = DISP_BORDERLESS;
    const char* ws = getenv("RSX_WINDOW");
    unsigned ww = 0, wh = 0;
    const int have_ws = ws && *ws && sscanf(ws, "%ux%u", &ww, &wh) == 2 && ww >= 320 && wh >= 240 && ww <= 16384 && wh <= 16384;
    if (ws && *ws && !have_ws) fprintf(stderr, "[RSX d3d12] RSX_WINDOW=%s ignored (want <w>x<h>)\n", ws);
    s_win_w = s_width; s_win_h = s_height;
    if (s_display == DISP_WINDOWED) { if (have_ws) { s_win_w = ww; s_win_h = wh; } }
    else { s_win_w = (u32)(s_mon_rect.right - s_mon_rect.left); s_win_h = (u32)(s_mon_rect.bottom - s_mon_rect.top); }
}

static int eng_read_vsync(void)
{
    const char* v = getenv("RSX_VSYNC");
    return (v && *v) ? (atoi(v) ? 1 : 0) : 1;
}

/* g_rsx_display_reload (rsx_draw_engine.c): the settings page changed
 * RSX_VSYNC / RSX_DISPLAY / RSX_WINDOW / RSX_SCALE / RSX_HDR*. Picked up by the message pump, on
 * the thread that owns the window and presents. A new mode or size, or
 * v-sync with a frame queue of our own (s_lat_frames), drains the GPU, restyles
 * the window and makes a new swap chain (a frame or two of black). */
static void eng_rescale(void);   /* below */
static ID3D12Resource* s_ovl; static D3D12_RESOURCE_STATES s_ovl_state;
static ID3D12Resource* s_ovl_dead; static u64 s_ovl_dead_fence;
static u32 s_ovl_w, s_ovl_h; static int s_ovl_dirty;
static void eng_display_reload(void)
{
    g_rsx_display_reload = 0;
    /* What is recorded was recorded for the settings as they are, and the
     * encoder reads them: it is all encoded and submitted first. */
    if (s_rec_count) eng_submit(0, 1);
    eng_enc_settle();
    const EngDisplayMode od = s_display;
    const u32 ow = s_win_w, oh = s_win_h;
    const RECT om = s_mon_rect;
    const int ov = s_vsync;
    const float os = s_scale;
    const int ohdr = s_hdr_want;
    s_vsync = eng_read_vsync();
    eng_read_display();
    eng_read_scale();
    eng_read_hdr();
    if (s_scale != os) eng_rescale();
    /* Only recreate the swap chain for HDR when the effective HDR state
     * actually changes (toggling HDR on an SDR display keeps the SDR chain). */
    const int hdr_asked = s_hdr_want != ohdr || s_hdr_force;
    s_hdr_force = 0;
    EngHdrDisplay hd = { 0, 0, 0.0f, 0.0f };
    int hdr_target = 0;
    if (s_hdr_want && s_present_hdr_pso) {
        hd = eng_hdr_display();
        hdr_target = hd.hdr;
        if (hdr_target) eng_hdr_levels(&hd);
        else if (hdr_asked && !s_hdr_on)
            fprintf(stderr, "[rsx engine/d3d12] HDR: %s; the picture stays SDR\n",
                    hd.found ? "Windows has HDR off for this display (Settings > Display > Use HDR)"
                             : "the display under the window was not found");
    }
    const int hdr_new = hdr_target != s_hdr_on;
    if ((u32)eng_ms_want() != s_ms_n) eng_ms_apply(eng_ms_want());
    if (s_vsync != ov) fprintf(stderr, "[RSX d3d12] vsync %d\n", s_vsync);
    /* on another display now (a windowed window keeps its place) */
    const int moved = s_display != DISP_WINDOWED && (om.left != s_mon_rect.left || om.top != s_mon_rect.top);
    /* v-sync and the frames queued for the display go together (s_lat_frames);
     * a queue already made can be lengthened but not cleanly shortened */
    const int queue_new = s_vsync != ov && s_lat_wait;
    if (s_display == od && s_win_w == ow && s_win_h == oh && !hdr_new && !moved && !queue_new) return;
    eng_gpu_idle();
    if (!hdr_target) {
        RELEASE(s_ovl); RELEASE(s_ovl_dead); s_ovl_dead_fence = 0; s_ovl_w = s_ovl_h = 0; s_ovl_dirty = 0;
        RELEASE(s_plane); RELEASE(s_plane_dead); s_plane_dead_fence = 0; s_plane_w = s_plane_h = s_plane_surface = 0;
    }
    const EngDisplayMode nd = s_display;
    s_display = od;
    eng_swapchain_release();
    s_display = nd;
    if (s_display == od && s_win_w == ow && s_win_h == oh && !moved) {
        /* HDR or the queue alone: the window stays as it is */
    } else if (s_display == DISP_WINDOWED) {
        RECT wr = {0, 0, (LONG)s_win_w, (LONG)s_win_h};
        AdjustWindowRect(&wr, ENG_WS_WINDOW, FALSE);
        const int w = wr.right - wr.left, h = wr.bottom - wr.top;
        int x, y;
        eng_centred(w, h, &x, &y);
        SetWindowLongPtrA(s_hwnd, GWL_STYLE, ENG_WS_WINDOW | ENG_WS_SHOWN);
        SetWindowPos(s_hwnd, HWND_NOTOPMOST, x, y, w, h, SWP_FRAMECHANGED | ENG_SWP_SHOWN);
    } else {
        SetWindowLongPtrA(s_hwnd, GWL_STYLE, WS_POPUP | ENG_WS_SHOWN);
        SetWindowPos(s_hwnd, HWND_TOP, s_mon_rect.left, s_mon_rect.top, (int)s_win_w, (int)s_win_h,
                     SWP_FRAMECHANGED | ENG_SWP_SHOWN);
    }
    s_moved = 0;   /* (that placing is ours) */
    IDXGIFactory4* factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory)) || eng_swapchain_create(factory) != 0) {
        fprintf(stderr, "[RSX d3d12] could not make a swap chain for the new display mode\n");
        s_ready = 0;
    }
    RELEASE(factory);
    fprintf(stderr, "[RSX d3d12] display: %s %ux%u, vsync %d\n",
            s_display == DISP_FULLSCREEN ? "full screen" : s_display == DISP_BORDERLESS ? "borderless" : "windowed",
            s_win_w, s_win_h, s_vsync);
}

/* RSX_SCALE changed while running (the reload below). With the GPU idle:
 * every colour and depth target at the internal resolution is made again at
 * the new one under the same handle (the views cut from it pointed at the
 * new resource), the few pipelines with the WPOS divisor in their text
 * (EngPipeline.ps_plain) get that program rebuilt, and the pools of
 * host-sized scratch targets are emptied. The targets come back empty: the title draws
 * nearly all of them every frame, so this is a frame or two of black. */
static void eng_rescale(void)
{
    eng_gpu_idle();
    eng_copy_pso_stop();
    rsx_dlss_set_scale(s_scale);
    AcquireSRWLockExclusive(&s_pipe_lock);
    InterlockedIncrement(&s_scale_gen);
    u32 np = 0;
    for (u32 i = 0; i < s_pipe_count; i++) {
        EngPipeline* p = &s_pipe[i];
        if (!p->ps_plain || !p->vs) continue;
        ID3DBlob* ps = eng_fp_blob(p->ps_plain);
        if (!ps) continue;
        CALL0(ps, AddRef);
        RELEASE(p->ps);
        p->ps = ps;
        p->desc.PS.pShaderBytecode = CALL0(ps, GetBufferPointer);
        p->desc.PS.BytecodeLength = CALL0(ps, GetBufferSize);
        for (int c = 0; c < 3; c++) {
            RELEASE(p->pso[c]); p->failed[c] = 0;
            RELEASE(p->psoh[c]); p->failedh[c] = 0;
            RELEASE(p->psoms[c]); p->failedms[c] = 0;
        }
        np++;
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    if (np) {   /* the polygon-offset builds hold the old program too */
        AcquireSRWLockExclusive(&s_bias_lock);
        for (u32 i = 0; i < s_bias_pso_n; i++) RELEASE(s_bias_pso[i].pso);
        s_bias_pso_n = 0;
        ReleaseSRWLockExclusive(&s_bias_lock);
    }
    for (u32 i = 0; i < s_fallback_n; i++) eng_obj_release(NULL, s_fallback_depth[i]);
    s_fallback_n = 0;
    for (u32 i = 0; i < s_fallback_drop_n; i++) eng_obj_release(NULL, s_fallback_drop[i]);
    s_fallback_drop_n = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++) RELEASE(s_snap_pool[i].res);
    s_snap_pool_n = 0;
    eng_rt_pool_empty();
    u32 nt = 0;
    for (u32 i = 0; i < s_obj_count; i++) {
        EngObj* o = &s_obj[i];
        const u32 h = i + 1;
        if (o->retired || !o->res || !o->gw || !o->gh) continue;
        if (o->kind != OBJ_COLOR && o->kind != OBJ_DEPTH) continue;
        const int was = o->w != o->gw || o->h != o->gh;
        const float nfx = eng_target_fx(o->gw, o->gh, o->shadow);
        const int now = nfx != 1.0f;
        if (!was && !now) continue;
        const u32 nw = now ? sc_dimf(o->gw, nfx) : o->gw, nh = now ? sc_dimf(o->gh, nfx) : o->gh;
        if (nw == o->w && nh == o->h) continue;
        RELEASE(o->res);
        RELEASE(o->ms);   /* made again at its next MSAA pass */
        if (o->snap) { u32 sn = o->snap; o->snap = 0; eng_obj_release(NULL, sn); }
        if (s_plane && s_plane_surface == h) { RELEASE(s_plane); s_plane_w = s_plane_h = s_plane_surface = 0; }
        o->ms_dirty = o->ms_stale = o->ms_znewer = 0;
        o->zc_flags = 0;
        D3D12_CLEAR_VALUE cv = {0};
        if (o->kind == OBJ_COLOR) {
            cv.Format = o->fmt;
            o->res = make_texture(o->fmt, nw, nh, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                  D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
            o->state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (!o->res) continue;
            eng_write_srv(h, o->res, o->fmt, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            CALL(s_dev, CreateRenderTargetView, o->res, NULL, obj_rtv(h));
        } else {
            cv.Format = ENG_DEPTH_FMT; cv.DepthStencil.Depth = 1.0f;
            o->res = make_texture(ENG_DEPTH_RES_FMT, nw, nh, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                  D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv);
            o->state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            if (!o->res) continue;
            D3D12_DEPTH_STENCIL_VIEW_DESC dd = {0};
            dd.Format = ENG_DEPTH_FMT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            CALL(s_dev, CreateDepthStencilView, o->res, &dd, obj_dsv(h));
            eng_write_srv(h, o->res, ENG_DEPTH_SRV_FMT, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        }
        o->w = nw; o->h = nh;
        for (u32 v = o->view_link; v; v = s_obj[v - 1].view_link) {
            EngObj* vo = &s_obj[v - 1];
            eng_write_srv(v, o->res, o->fmt, 1, 1, eng_mapping(vo->view_remap, vo->view_format));
            vo->w = nw; vo->h = nh;
        }
        nt++;
    }
    fprintf(stderr, "[RSX d3d12] internal resolution x%.2f (%ux%u): %u targets and %u programs rebuilt\n",
            s_scale, sc_dim(s_width), sc_dim(s_height), nt, np);
}

/* Back in exclusive full screen after a focus loss. The GPU is drained first
 * (the back buffers are released and recreated), so this costs a frame. */
static void eng_fullscreen_restore(void)
{
    s_fs_restore = 0;
    if (!s_swap || s_headless) return;
    eng_present_join();
    BOOL fs = FALSE;
    if (FAILED(CALL(s_swap, GetFullscreenState, &fs, NULL)) || fs) return;
    eng_gpu_idle();
    if (FAILED(CALL(s_swap, SetFullscreenState, TRUE, NULL))) {
        fprintf(stderr, "[rsx engine/d3d12] could not re-enter full screen; staying windowed\n");
        return;
    }
    for (u32 i = 0; i < 3; i++) RELEASE(s_backbuf[i]);
    HRESULT hr = CALL(s_swap, ResizeBuffers, 0, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
    if (FAILED(hr)) {
        fprintf(stderr, "[rsx engine/d3d12] ResizeBuffers after full screen failed: 0x%08lX\n", (long)hr);
        eng_swapchain_release(); s_ready = 0; return;
    }
    for (u32 i = 0; i < 3; i++) {
        if (FAILED(CALL(s_swap, GetBuffer, i, &IID_ID3D12Resource, (void**)&s_backbuf[i]))) {
            eng_swapchain_release(); s_ready = 0; return;
        }
        CALL(s_dev, CreateRenderTargetView, s_backbuf[i], NULL, cpu_handle(s_backbuf_rtv_heap, s_rtv_step, i));
    }
}

/* The frame after FXAA, as large as the frame: an object with no guest
 * size, so no pass treats it as scaled and eng_rescale leaves it alone. */
static u32 s_aa_obj;
static u32 eng_aa_target(u32 w, u32 h)
{
    EngObj* o = eng_obj(s_aa_obj);
    if (o && o->w == w && o->h == h) return s_aa_obj;
    if (o) eng_obj_release(NULL, s_aa_obj);
    s_aa_obj = 0;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource* t = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
    const u32 handle = eng_obj_add(t, OBJ_COLOR, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!handle) return 0;
    s_obj[handle - 1].gw = s_obj[handle - 1].gh = 0;
    eng_write_srv(handle, t, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    CALL(s_dev, CreateRenderTargetView, t, NULL, obj_rtv(handle));
    s_obj[handle - 1].has_rtv = 1;
    s_aa_obj = handle;
    return handle;
}

/* s_walker_tid (above eng_pso): the thread that encodes -- PSO time there is walker time. */
/* The overlay's RGBA8 target while the back buffer is HDR (eng_overlay_draw),
 * the window's size: made or made again; 0 if it cannot be. */
static ID3D12DescriptorHeap* s_ovl_rtv; static ID3D12DescriptorHeap* s_ovl_srv;
static int eng_overlay_target_ready(u32 w, u32 h)
{
    if (!s_ovl_rtv) s_ovl_rtv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0);
    if (!s_ovl_srv) s_ovl_srv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0);
    if (!s_ovl_rtv || !s_ovl_srv) return 0;
    if (!s_ovl || s_ovl_w != w || s_ovl_h != h) {
        /* the old one may still be named by a list in flight: released once
         * the submit after it has run */
        if (s_ovl_dead) { fence_wait(s_ovl_dead_fence); RELEASE(s_ovl_dead); s_ovl_dead_fence = 0; }
        if (s_ovl) { s_ovl_dead = s_ovl; s_ovl_dead_fence = eng_retire_fence(); s_ovl = NULL; }
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        s_ovl = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        if (!s_ovl) return 0;
        s_ovl_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        s_ovl_w = w; s_ovl_h = h;
        s_ovl_dirty = 1;
        CALL(s_dev, CreateRenderTargetView, s_ovl, NULL, cpu_handle(s_ovl_rtv, s_rtv_step, 0));
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
        CALL(s_dev, CreateShaderResourceView, s_ovl, &sv, cpu_handle(s_ovl_srv, s_srv_step, 0));
    }
    return 1;
}

/* The host's overlay (rsx_overlay_set) over the window's target, bound at
 * rtv, after the present blit; then the engine's own heaps and root signature
 * again, and nothing assumed bound. With an HDR back buffer the overlay draws
 * into an RGBA8 target of its own, cleared to nothing, which kOverlayHdrHLSL
 * then lays over the frame at the paper white: the overlay sees the same
 * format either way. When the callback reports drew==0, the HDR blend pass
 * and next frame's clear are skipped. */
static void eng_overlay_draw(D3D12_CPU_DESCRIPTOR_HANDLE rtv)
{
    void* user = NULL;
    rsx_overlay_fn fn = rsx_overlay_get(&user);
    if (!fn || !s_swap) return;
    DXGI_SWAP_CHAIN_DESC1 sd;
    memset(&sd, 0, sizeof sd);
    if (FAILED(CALL(s_swap, GetDesc1, &sd))) return;
    const int hdr = s_hdr_on && s_overlay_hdr_pso && eng_overlay_target_ready(s_win_w, s_win_h);
    if (s_hdr_on && !hdr) return;   /* never hand FP16 to the SDR overlay callback */
    const D3D12_CPU_DESCRIPTOR_HANDLE back = rtv;
    if (hdr) {
        rtv = cpu_handle(s_ovl_rtv, s_rtv_step, 0);
        if (s_ovl_dirty) {
            res_transition(s_ovl, &s_ovl_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            bar_flush();
            const float none[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            CALL(s_list, ClearRenderTargetView, rtv, none, 0, NULL);
            s_ovl_dirty = 0;
        }
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    CALL(s_list, OMSetRenderTargets, 1, &rtv, FALSE, NULL);
    int drew = -1;
    rsx_overlay_frame f;
    memset(&f, 0, sizeof f);
    f.api = RSX_OVERLAY_D3D12;
    f.width = s_win_w; f.height = s_win_h;
    f.frames_in_flight = ENG_FRAMES;
    f.device = s_dev; f.queue = s_queue; f.list = s_list;
    f.format = (u32)sd.Format;
    f.target = (u64)rtv.ptr;
    f.drew = &drew;
    fn(&f, user);
    ID3D12DescriptorHeap* heaps[2] = { s_srv_gpu, s_smp_gpu[s_slot] };
    CALL(s_list, SetDescriptorHeaps, 2, heaps);
    CALL(s_list, SetGraphicsRootSignature, s_cur_helper_rs ? s_helper_rootsig : s_rootsig);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    if (hdr && drew != 0) {
        s_ovl_dirty = 1;
        res_transition(s_ovl, &s_ovl_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        bar_flush();
        const float k[8] = { s_hdr_white / 80.0f, s_hdr_peak / 80.0f, s_hdr_srgb ? 1.0f : 0.0f, 0.0f,
                             0.0f, 0.0f, 0.0f, 0.0f };
        eng_helper_constants(k, 8);
        eng_fullscreen_pass(s_overlay_hdr_pso, back, s_win_w, s_win_h, cpu_handle(s_ovl_srv, s_srv_step, 0));
    }
}

/* What completed submits deliver and free. */
static void eng_submit_done(void)
{
    if (s_dropped) {
        fprintf(stderr, "[rsx engine/d3d12] dropped %u record(s) (cap %d)\n", s_dropped, ENG_MAX_RECORDS);
        s_dropped = 0;
    }
    eng_poll_submits();
    eng_collect_retired();
    eng_collect_retired_buffers();
}

static void eng_submit(u32 present_surface, int wait)
{
    if (!s_walker_tid) s_walker_tid = GetCurrentThreadId();
    if (!s_ready) {
        eng_enc_drain();
        s_wb->pub = 0; s_pub_at = 0; s_enc.at = 0;
        s_rec_count = 0; eng_stage_submitted(0); s_wb->chain_n = s_wb->copy_n = 0; s_vis_npending = 0;
        return;
    }
    if (s_fs_restore && present_surface) eng_fullscreen_restore();
    if (!s_rec_count && !present_surface) return;
    if (ReadAcquire(&s_pso_warming)) {
        s_pso_frame_records += s_rec_count;
        if (present_surface) {
            /* Count the whole frame, including batches handed to the encoder.
             * A short hold avoids ramping up again on an occasional light flip. */
            if (s_pso_frame_records >= 1024)
                InterlockedExchange64(&s_pso_busy_until, (LONG64)GetTickCount64() + 250);
            s_pso_frame_records = 0;
        }
    }
    eng_poll_submits();

    /* The submit record: what completion has to deliver. */
    EngSubmit* sub = NULL;
    for (int i = 0; i < ENG_MAX_SUBMITS && !sub; i++) if (!s_sub[i].live) sub = &s_sub[i];
    if (!sub) {   /* every slot in flight: wait for the oldest */
        int oldest = 0;
        for (int i = 1; i < ENG_MAX_SUBMITS; i++) if (s_sub[i].fence < s_sub[oldest].fence) oldest = i;
        fence_wait(s_sub[oldest].fence);
        eng_poll_submits();
        sub = &s_sub[oldest];
    }
    memset(sub, 0, sizeof *sub);
    if (s_vis_npending) {
        sub->reports = (EngVisReport*)malloc(s_vis_npending * sizeof(EngVisReport));
        if (sub->reports) { memcpy(sub->reports, s_vis_pending, s_vis_npending * sizeof(EngVisReport)); sub->n_reports = s_vis_npending; }
        s_vis_npending = 0;
    }
    const u64 f = s_wb->fence;
    sub->fence = f;
    s_wb->sub = sub; s_wb->wait = wait;

    if (s_enc_on && !present_surface && eng_enc_wanted()) {
        /* The encoder's to submit. */
        sub->live = 1;
        s_pub_at = s_rec_count;
        WriteRelease(&s_wb->pub, (LONG)s_rec_count);
        WriteRelease(&s_wb->closed, 1);
        eng_enc_wake();
        eng_stage_submitted(f);
        s_fence_value = f;
        s_rec_count = s_pub_at = 0;
        s_submit_seq++;
        s_wbi++;
        eng_batch_open();
        if (wait) fence_wait(f);
        eng_submit_done();
        return;
    }
    eng_enc_drain();
    if (!s_enc.begun) eng_encode_begin();
    eng_encode_records(s_rec_count);
    eng_encode_end(present_surface != 0);

    u32 bbi = 0; int windowed = 0;
    if (present_surface) {
        EngObj* src = eng_owner(present_surface);
        const int ready = eng_present_turn();
        if (src && s_blit_pso && ready && (s_headless ? (s_offscreen != NULL) : (s_swap != NULL))) {
            ID3D12Resource* dst = NULL; D3D12_CPU_DESCRIPTOR_HANDLE rtv = {0};
            D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_COMMON;
            if (s_headless) { dst = s_offscreen; rtv = cpu_handle(s_backbuf_rtv_heap, s_rtv_step, 0); before = s_offscreen_state; }
            else {
                eng_present_join();   /* the last frame's present, if it is paced on its thread */
                bbi = CALL0(s_swap, GetCurrentBackBufferIndex);
                dst = bbi < 3 ? s_backbuf[bbi] : NULL;
                if (dst) { rtv = cpu_handle(s_backbuf_rtv_heap, s_rtv_step, bbi); before = D3D12_RESOURCE_STATE_PRESENT; windowed = 1; }
            }
            if (dst) {
            /* RSX_AA=fxaa: the frame through FXAA first, at its own size. */
            u32 shown = present_surface;
            if (rsx_aa_mode() == 1 && s_fxaa_pso && !s_headless) {
                const u32 aa = eng_aa_target(src->w, src->h);
                EngObj* ao = eng_obj(aa);
                if (ao && ao->res) {
                    res_transition(ao->res, &ao->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    bar_flush();
                    eng_fullscreen_pass(s_fxaa_pso, obj_rtv(aa), src->w, src->h, obj_srv(present_surface));
                    res_transition(ao->res, &ao->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    src = ao; shown = aa;
                }
            }
            D3D12_RESOURCE_STATES st = before;
            res_transition(dst, &st, D3D12_RESOURCE_STATE_RENDER_TARGET);
            res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            bar_flush();
            /* The area-filtered blit for the window, placed by
             * rsx_present_layout; the headless target keeps the plain one
             * over the whole of it, which the replay references were made with. */
            float lvp[4]; int lrect[4];
            if (!s_headless && rsx_present_layout(src->w, src->h, s_win_w, s_win_h, lvp, lrect)) {
                const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                CALL(s_list, ClearRenderTargetView, rtv, black, 0, NULL);
            }
            ID3D12PipelineState* ppso = s_present_pso && !s_headless ? s_present_pso : s_blit_pso;
            if (!s_headless && s_hdr_on && s_present_hdr_pso) {
                const int hl = s_hdr_highlights && s_plane && s_plane_surface &&
                               eng_owner(s_plane_surface) == eng_owner(present_surface) &&
                               s_plane_w == src->w && s_plane_h == src->h;
                static int dbg = -1;   /* RSX_HDR_DEBUG=1: the plane shown (kPresentHdrHLSL) */
                if (dbg < 0) { const char* e = getenv("RSX_HDR_DEBUG"); dbg = e && *e && *e != '0'; }
                const float k[8] = { s_hdr_white / 80.0f, s_hdr_peak / 80.0f, s_hdr_srgb ? 1.0f : 0.0f,
                                     hl ? (dbg ? 2.0f : 1.0f) : 0.0f, 0.0f, s_hdr_hue, 0.0f, 0.0f };
                eng_helper_constants(k, 8);
                if (hl) {
                    res_transition(s_plane, &s_plane_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    bar_flush();
                    eng_helper_t1(cpu_handle(s_plane_srv, s_srv_step, 0));
                }
                ppso = s_present_hdr_pso;
            } else if (!s_headless) {
                /* Only pair taps on an exact, pixel-aligned grid. A fractional
                 * viewport origin (e.g. letterboxing) changes their weights. */
                float box = 0.0f;
                if (lvp[0] == floorf(lvp[0]) && lvp[1] == floorf(lvp[1])) {
                    if (lvp[2] * 2 == src->w && lvp[3] * 2 == src->h) box = 2.0f;
                    if (lvp[2] * 4 == src->w && lvp[3] * 4 == src->h) box = 4.0f;
                }
                const float k[2] = { g_rsx_sharpness * 0.01f, box };
                eng_helper_constants(k, 2);
                if (!s_hdr_on && s_sharpen_pso && g_rsx_sharpness > 0) ppso = s_sharpen_pso;
            }
            eng_fullscreen_pass_at(ppso, rtv, s_win_w, s_win_h,
                                   obj_srv(shown), s_headless ? NULL : lvp, s_headless ? NULL : lrect);
            if (windowed) eng_overlay_draw(rtv);
            if (windowed) rsx_dlss_present(s_list, s_win_w, s_win_h);
            if (windowed && !s_hdr_on && eng_shot_wanted()) {
                const u32 pitch = (s_win_w * 4u + 255u) & ~255u, need = pitch * s_win_h;
                if (need > s_shot_cap) { RELEASE(s_shot); s_shot = make_buffer(D3D12_HEAP_TYPE_READBACK, need, D3D12_RESOURCE_STATE_COPY_DEST); s_shot_cap = s_shot ? need : 0; }
                if (s_shot) {
                    D3D12_TEXTURE_COPY_LOCATION to = {0}, from = {0};
                    from.pResource = dst; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    to.pResource = s_shot; to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    to.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM; to.PlacedFootprint.Footprint.Width = s_win_w;
                    to.PlacedFootprint.Footprint.Height = s_win_h; to.PlacedFootprint.Footprint.Depth = 1; to.PlacedFootprint.Footprint.RowPitch = pitch;
                    res_transition(dst, &st, D3D12_RESOURCE_STATE_COPY_SOURCE); bar_flush();
                    CALL(s_list, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
                    s_shot_w = s_win_w; s_shot_h = s_win_h; s_shot_due = 1;
                }
            }
            if (windowed) res_transition(dst, &st, D3D12_RESOURCE_STATE_PRESENT);
            else s_offscreen_state = st;
            bar_flush();
            }
        }
    }

    eng_batch_submit();
    sub->live = 1;
    eng_stage_submitted(f);
    s_fence_value = f;
    s_rec_count = s_pub_at = 0;
    s_submit_seq++;
    s_wb->pub = 0;
    s_wb->closed = 0;
    if (s_enc_on) {   /* the encoder is idle: this batch was submitted for it */
        s_wbi++;
        s_eb = &s_batch[(u32)s_wbi % ENG_BATCHES];
        WriteRelease(&s_ebi, s_wbi);
    }
    eng_batch_open();

    if (windowed) {
        /* RSX_HITCH_LOG=<ms>: a Present or a pacing wait that took more than
         * a third of that, with its time -- whether a long frame was spent
         * here, in the display path, or before the walker had the frame. */
        static double hl = -1.0;
        if (hl < 0.0) { const char* e = getenv("RSX_HITCH_LOG"); hl = e ? atof(e) : 0.0; }
        LARGE_INTEGER pq0, pq1, pq2, pqf;
        const UINT pflags = (!s_vsync && s_tearing && s_display != DISP_FULLSCREEN) ? DXGI_PRESENT_ALLOW_TEARING : 0;
        if (hl > 0.0) { QueryPerformanceFrequency(&pqf); QueryPerformanceCounter(&pq0); }
        /* The frame's work is with the GPU; it is shown when its turn comes
         * (rsx_present_pace.h). Paced, the wait and the present are the
         * presenting thread's (above); in exclusive full screen, and when
         * that thread cannot be made, they are done here. */
        if (!(rsx_present_pace_on() && s_display != DISP_FULLSCREEN && eng_present_async((UINT)s_vsync, pflags))) {
            eng_present_join();
            rsx_present_pace();
            HRESULT hr = CALL(s_swap, Present, (UINT)s_vsync, pflags);
            eng_present_stats((UINT)s_vsync, pflags);
            eng_vrr_track((UINT)s_vsync);
            if (FAILED(hr)) {
                static int n = 0;
                if (n < 8 && ++n) fprintf(stderr, "[rsx engine/d3d12] Present failed: 0x%08lX (removed 0x%08lX)\n",
                                     (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
            }
        }
        if (hl > 0.0) QueryPerformanceCounter(&pq1);
        eng_pace_presents(f);
        if (hl > 0.0) {
            QueryPerformanceCounter(&pq2);
            const double pres = (double)(pq1.QuadPart - pq0.QuadPart) * 1000.0 / (double)pqf.QuadPart;
            const double pace = (double)(pq2.QuadPart - pq1.QuadPart) * 1000.0 / (double)pqf.QuadPart;
            if (pres > hl / 3.0 || pace > hl / 3.0)
                fprintf(stderr, "[hitch-present] submit %llu: Present %.1f ms, pacing wait %.1f ms\n",
                        (unsigned long long)f, pres, pace);
        }
    }
    else if (present_surface && !s_headless) eng_pace_presents(f);
    if (wait || (present_surface && s_headless)) fence_wait(f);
    if (s_shot_due) {
        s_shot_due = 0; fence_wait(f);
        const u32 pitch = (s_shot_w * 4u + 255u) & ~255u; u8* p = NULL; D3D12_RANGE rg = { 0, pitch * s_shot_h }, wr = { 0, 0 };
        const char* req = getenv("RSX_SHOT_REQ"); char path[1024]; snprintf(path, sizeof path, "%s.raw", req);
        FILE* o = fopen(path, "wb");
        if (o && SUCCEEDED(CALL(s_shot, Map, 0, &rg, (void**)&p))) {
            fwrite(&s_shot_w, 4, 1, o); fwrite(&s_shot_h, 4, 1, o);
            for (u32 y = 0; y < s_shot_h; y++) fwrite(p + (size_t)y * pitch, 4, s_shot_w, o);
            CALL(s_shot, Unmap, 0, &wr);
        }
        if (o) fclose(o);
        remove(req);
    }
    if (present_surface && tr_on()) tr_present();
    eng_submit_done();
}

static void eng_submit_and_wait(void* user, u32 reason)
{
    (void)user; (void)reason;
    eng_submit(0, 1);
}

/* ---- readback and present -------------------------------------------------- */

static ID3D12CommandAllocator* s_aux_alloc;
static ID3D12Resource* s_readback; static u32 s_readback_cap;

/* Diagnostics only (present log, trace triggers, surface dumps, frame grabs):
 * wait for the GPU so the bytes are the frame just submitted. */
/* host: the rectangle is in the texture's own pixels, read as they are. */
/* Rows of a mapped readback (pitch, host w x h) out to the caller's gw x gh: nearest resample when
 * scaled, a 16-bit UNORM target narrowed to bytes when the caller's rows hold 4 bytes a pixel. */
static void eng_rb_convert(const u8* p, u32 pitch, u32 w, u32 h, u32 gw, u32 gh, int scaled, int narrow,
                           u32 bpp, void* out, u32 out_pitch)
{
    if (narrow) {
        for (u32 r = 0; r < gh; r++) {
            const u8* srow = p + (size_t)(scaled ? ((u64)r * h + h / 2) / gh : r) * pitch;
            u8* drow = (u8*)out + (size_t)r * out_pitch;
            for (u32 c = 0; c < gw; c++) {
                const u16* q = (const u16*)(srow + (size_t)(scaled ? ((u64)c * w + w / 2) / gw : c) * 8u);
                for (int k = 0; k < 4; k++) drow[(size_t)c * 4 + k] = (u8)((q[k] * 255u + 32767u) / 65535u);
            }
        }
    } else if (!scaled) {
        for (u32 r = 0; r < h; r++) memcpy((u8*)out + (size_t)r * out_pitch, p + (size_t)r * pitch, (size_t)w * bpp);
    } else {
        for (u32 r = 0; r < gh; r++) {
            const u8* srow = p + (size_t)(((u64)r * h + h / 2) / gh) * pitch;
            u8* drow = (u8*)out + (size_t)r * out_pitch;
            for (u32 c = 0; c < gw; c++)
                memcpy(drow + (size_t)c * bpp, srow + (size_t)(((u64)c * w + w / 2) / gw) * bpp, bpp);
        }
    }
}

static void eng_readback_at(u32 surface, u32 x, u32 y, u32 w, u32 h, void* out, u32 out_pitch, int host)
{
    EngObj* o = eng_owner(surface);
    if (!o || !out || !out_pitch || !w || !h || !s_ready) return;
    /* The caller's rectangle is in guest pixels; the texture may be larger.
     * Read the matching host rectangle and resample it (nearest) on the way
     * out, so the caller sees the surface at the size it asked for. */
    const u32 gw = w, gh = h;
    /* A 16-bit UNORM target (RSX_RT_16BIT) is handed back as R,G,B,A bytes,
     * as the guest's A8R8G8B8 would be, unless the caller's rows hold 8 bytes
     * a pixel (the surface dump: the full 16 bits). */
    const int narrow = o->fmt == DXGI_FORMAT_R16G16B16A16_UNORM && out_pitch < gw * 8u;
    const int scaled = !host && o->gw && o->gh && (o->gw != o->w || o->gh != o->h);
    if (scaled) {
        if (x + w > o->gw || y + h > o->gh) return;
        const u32 x0 = (u32)((u64)x * o->w / o->gw), x1 = (u32)((u64)(x + w) * o->w / o->gw);
        const u32 y0 = (u32)((u64)y * o->h / o->gh), y1 = (u32)((u64)(y + h) * o->h / o->gh);
        x = x0; y = y0; w = x1 > x0 ? x1 - x0 : 1u; h = y1 > y0 ? y1 - y0 : 1u;
    }
    if (x + w > o->w || y + h > o->h) return;
    const u32 bpp = eng_bpp(o->fmt);
    const u32 pitch = (w * bpp + 255u) & ~255u;
    const u32 need = pitch * h;
    if (need > s_readback_cap) {
        RELEASE(s_readback);
        s_readback = make_buffer(D3D12_HEAP_TYPE_READBACK, need, D3D12_RESOURCE_STATE_COPY_DEST);
        s_readback_cap = s_readback ? need : 0;
        if (!s_readback) return;
    }
    if (!s_aux_alloc && FAILED(CALL(s_dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_aux_alloc)))
        return;
    /* Everything submitted so far has to have run, including whatever list
     * last used the aux allocator. */
    eng_enc_settle();
    fence_wait(s_fence_value);
    CALL0(s_aux_alloc, Reset);
    CALL(s_list, Reset, s_aux_alloc, NULL);
    if (o->ms && o->ms_dirty) eng_ms_resolve((u32)(o - s_obj) + 1);   /* (its twin's draws first) */
    if (o->zc_flags) eng_ms_clear_due((u32)(o - s_obj) + 1);           /* (and a clear it has not had) */
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar_flush();
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    src.pResource = o->res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = s_readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = o->fmt;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_BOX box = { x, y, 0, x + w, y + h, 1 };
    eng_check_copy(dst.PlacedFootprint.Offset, pitch, "readback");
    CALL(s_list, CopyTextureRegion, &dst, 0, 0, 0, &src, &box);
    CALL0(s_list, Close);
    ID3D12CommandList* lists[1] = { (ID3D12CommandList*)s_list };
    CALL(s_queue, ExecuteCommandLists, 1, lists);
    fence_wait(fence_signal());
    u8* p = NULL; D3D12_RANGE rg = { 0, need };
    if (SUCCEEDED(CALL(s_readback, Map, 0, &rg, (void**)&p))) {
        eng_rb_convert(p, pitch, w, h, gw, gh, scaled, narrow, bpp, out, out_pitch);
        D3D12_RANGE wr = {0, 0}; CALL(s_readback, Unmap, 0, &wr);
    }
}
static void eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h, void* out, u32 out_pitch)
{
    (void)user;
    eng_readback_at(surface, x, y, w, h, out, out_pitch, 0);
}

/* readback_async: a whole small surface, without the wait. eng_readback_at waits for every frame
 * submitted so far (fence_wait), so a per-frame readback (RSX_SMALL_RT_WRITEBACK, the 32x32 auto-exposure
 * target) made the CPU and GPU take turns: at 60 fps it hid in the frame, uncapped it held a stage near
 * 80 fps (frame clock thread 12% in that wait; docs/NOTES.md 2026-11-17). Here each call queues a copy
 * into a ring of readback buffers on its own list and allocator and hands out the newest copy the GPU
 * has finished: one or two frames old. Only between frames (the frame's list closed), else 0. */
#define ENG_ARB_SLOTS 8
#define ENG_ARB_RING  4
typedef struct {
    u32 surface;
    ID3D12Resource* buf[ENG_ARB_RING]; u32 cap[ENG_ARB_RING];
    u64 fence[ENG_ARB_RING];           /* 0 = no copy in it */
    u32 w[ENG_ARB_RING], h[ENG_ARB_RING], pitch[ENG_ARB_RING], gw[ENG_ARB_RING], gh[ENG_ARB_RING];
    DXGI_FORMAT fmt[ENG_ARB_RING];
    u32 next; u64 last_use;
} EngArb;
static EngArb s_arb[ENG_ARB_SLOTS];
static ID3D12CommandAllocator* s_arb_alloc[ENG_ARB_RING]; static u64 s_arb_alloc_fence[ENG_ARB_RING]; static u32 s_arb_ai;
static ID3D12GraphicsCommandList* s_arb_list; static u64 s_arb_clock;
static int eng_readback_async(void* user, u32 surface, u32 gw, u32 gh, void* out, u32 out_pitch)
{
    (void)user;
    /* After a frame that was not presented the encoder may still be at its
     * list, and the list, the states and the queue's fence are its own. */
    eng_enc_drain();
    EngObj* o = eng_owner(surface);
    if (!o || !out || !gw || !gh || !s_ready || s_list_open || s_nbar || o->zc_flags || (o->ms && o->ms_dirty))
        return 0;   /* (a pending clear, or a twin's draws not resolved since RSX_MS_CARRY: the synchronous path's) */
    { static int off = -1; if (off < 0) { const char* e = getenv("RSX_READBACK_ASYNC"); off = e && *e == '0'; }
      if (off) return 0; }
    s_arb_clock++;
    EngArb* a = NULL;
    for (int i = 0; i < ENG_ARB_SLOTS; i++) if (s_arb[i].surface == surface) { a = &s_arb[i]; break; }
    if (!a) {   /* a free slot, else the oldest idle slot (never overwrite in-flight copies) */
        EngArb* lru = NULL;
        for (int i = 0; i < ENG_ARB_SLOTS; i++) {
            int busy = 0;
            for (int k = 0; k < ENG_ARB_RING; k++)
                if (s_arb[i].fence[k] && !fence_done(s_arb[i].fence[k])) { busy = 1; break; }
            if (busy) continue;
            if (!lru || s_arb[i].last_use < lru->last_use) lru = &s_arb[i];
        }
        if (!lru) return 0;
        a = lru;
        for (int k = 0; k < ENG_ARB_RING; k++) a->fence[k] = 0;
        a->surface = surface;
    }
    a->last_use = s_arb_clock;
    /* 1. The newest finished copy, if any, to the caller. */
    int got = 0, best = -1;
    for (int k = 0; k < ENG_ARB_RING; k++)
        if (a->fence[k] && fence_done(a->fence[k]) && (best < 0 || a->fence[k] > a->fence[best])) best = k;
    if (best >= 0 && a->gw[best] == gw && a->gh[best] == gh) {
        u8* p = NULL; D3D12_RANGE rg = { 0, (SIZE_T)a->pitch[best] * a->h[best] };
        if (SUCCEEDED(CALL(a->buf[best], Map, 0, &rg, (void**)&p))) {
            const int narrow = a->fmt[best] == DXGI_FORMAT_R16G16B16A16_UNORM && out_pitch < gw * 8u;
            const int scaled = a->w[best] != gw || a->h[best] != gh;
            eng_rb_convert(p, a->pitch[best], a->w[best], a->h[best], gw, gh, scaled, narrow, eng_bpp(a->fmt[best]), out, out_pitch);
            D3D12_RANGE wr = {0, 0}; CALL(a->buf[best], Unmap, 0, &wr);
            got = 1;
        }
        for (int k = 0; k < ENG_ARB_RING; k++)   /* anything older is spent; that one is handed out until a newer is done */
            if (a->fence[k] && a->fence[k] < a->fence[best]) a->fence[k] = 0;
    }
    /* 2. Queue this frame's copy, unless its ring entry or the allocator is still busy (never wait),
     * or the entry holds the only finished copy. */
    const u32 k = a->next;
    if (a->fence[k] && (k == (u32)best || !fence_done(a->fence[k]))) return got;
    const u32 ai = s_arb_ai;
    if (!fence_done(s_arb_alloc_fence[ai])) return got;
    if (!s_arb_alloc[ai] && FAILED(CALL(s_dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_arb_alloc[ai])))
        return got;
    if (!s_arb_list) {
        if (FAILED(CALL(s_dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_arb_alloc[ai], NULL,
                        &IID_ID3D12GraphicsCommandList, (void**)&s_arb_list))) return got;
        CALL0(s_arb_list, Close);
    }
    const u32 w = o->w, h = o->h, bpp = eng_bpp(o->fmt);
    const u32 pitch = (w * bpp + 255u) & ~255u, need = pitch * h;
    if (need > a->cap[k]) {
        RELEASE(a->buf[k]);
        a->buf[k] = make_buffer(D3D12_HEAP_TYPE_READBACK, need, D3D12_RESOURCE_STATE_COPY_DEST);
        a->cap[k] = a->buf[k] ? need : 0;
        if (!a->buf[k]) return got;
    }
    CALL0(s_arb_alloc[ai], Reset);
    CALL(s_arb_list, Reset, s_arb_alloc[ai], NULL);
    if (o->state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b);
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = o->res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = o->state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        CALL(s_arb_list, ResourceBarrier, 1, &b);
        o->state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    src.pResource = o->res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = a->buf[k]; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = o->fmt;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_BOX box = { 0, 0, 0, w, h, 1 };
    CALL(s_arb_list, CopyTextureRegion, &dst, 0, 0, 0, &src, &box);
    CALL0(s_arb_list, Close);
    ID3D12CommandList* lists[1] = { (ID3D12CommandList*)s_arb_list };
    CALL(s_queue, ExecuteCommandLists, 1, lists);
    const u64 f = fence_signal();
    a->fence[k] = f; a->w[k] = w; a->h[k] = h; a->pitch[k] = pitch; a->gw[k] = gw; a->gh[k] = gh; a->fmt[k] = o->fmt;
    a->next = (k + 1) % ENG_ARB_RING;
    s_arb_alloc_fence[ai] = f; s_arb_ai = (ai + 1) % ENG_ARB_RING;
    return got;
}

/* Opt-in readback of the presented surface to a PPM, as the Metal backend:
 * RSX_REPLAY_DUMP_PATH (tools/rsx_replay names each file), PS3RECOMP_FRAME_GRAB
 * (<prefix>.req asks for one <prefix>.ppm; tools/autoplay.sh's HUD check) and
 * PS3RECOMP_FRAME_DUMP every PS3RECOMP_FRAME_EVERY presents, at the guest's
 * size, or the internal resolution's with PS3RECOMP_FRAME_HOST=1. The METAL-named
 * variables are honoured too, so the Mac tools run unchanged. */
static const char* env2(const char* a, const char* b)
{
    const char* v = getenv(a);
    if (!v || !*v) v = getenv(b);
    return (v && *v) ? v : NULL;
}
static void eng_dump_frame(u32 surface)
{
    EngObj* o = eng_owner(surface);
    if (!o || o->fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return;
    const char* path = getenv("RSX_REPLAY_DUMP_PATH");
    if (path && !*path) path = NULL;
    char seqpath[1024], grab_req[1024], grab_tmp[1024], grab_out[1024];
    int grabbing = 0;
    static const char* grab = (const char*)1;
    if (grab == (const char*)1) grab = env2("PS3RECOMP_FRAME_GRAB", "PS3RECOMP_METAL_FRAME_GRAB");
    /* A .req holding a number N > 1 asks for N consecutive presents instead,
     * as <prefix>.000.ppm, <prefix>.001.ppm, ... -- a flicker that lasts a
     * frame or two is invisible to one grab a second. */
    static int burst_left, burst_idx;
    if (!path && grab && !burst_left) {
        snprintf(grab_req, sizeof grab_req, "%s.req", grab);
        FILE* rf = fopen(grab_req, "rb");
        if (rf) {
            int n = 0;
            if (fscanf(rf, "%d", &n) != 1) n = 0;
            fclose(rf);
            if (n > 1) { burst_left = n > 999 ? 999 : n; burst_idx = 0; remove(grab_req); }
        }
    }
    if (!path && grab && burst_left) {
        snprintf(seqpath, sizeof seqpath, "%s.%03d.ppm", grab, burst_idx++);
        path = seqpath;
        burst_left--;
    }
    if (!path && grab) {
        snprintf(grab_req, sizeof grab_req, "%s.req", grab);
        if (_access(grab_req, 0) == 0) {
            snprintf(grab_tmp, sizeof grab_tmp, "%s.ppm.tmp", grab);
            snprintf(grab_out, sizeof grab_out, "%s.ppm", grab);
            path = grab_tmp; grabbing = 1;
        }
    }
    if (!path) {
        static const char* dump = (const char*)1;
        if (dump == (const char*)1) dump = env2("PS3RECOMP_FRAME_DUMP", "PS3RECOMP_METAL_FRAME_DUMP");
        if (!dump) return;
        static unsigned frame, every; static int seq = -1;
        if (!every) { const char* e = env2("PS3RECOMP_FRAME_EVERY", "PS3RECOMP_METAL_FRAME_EVERY"); every = e ? (unsigned)atoi(e) : 120u; if (!every) every = 120u; }
        if (seq < 0) seq = env2("PS3RECOMP_FRAME_SEQ", "PS3RECOMP_METAL_FRAME_SEQ") ? 1 : 0;
        if ((++frame % every) != 0) return;
        path = dump;
        if (seq) { snprintf(seqpath, sizeof seqpath, "%s.%06u.ppm", dump, frame); path = seqpath; }
    }
    /* PS3RECOMP_FRAME_HOST=1: at the internal resolution, not the guest's. */
    static int host = -1;
    if (host < 0) host = env2("PS3RECOMP_FRAME_HOST", "PS3RECOMP_METAL_FRAME_HOST") ? 1 : 0;
    const u32 w = (o->gw && !host) ? o->gw : o->w, h = (o->gh && !host) ? o->gh : o->h;
    if (!w || !h || w > 16384 || h > 16384) return;
    u8* rgba = (u8*)malloc((size_t)w * h * 4);
    u8* rgb = (u8*)malloc((size_t)w * h * 3);
    if (!rgba || !rgb) { free(rgba); free(rgb); return; }
    eng_readback_at(surface, 0, 0, w, h, rgba, w * 4, host);
    for (size_t p = 0; p < (size_t)w * h; p++) { rgb[p*3] = rgba[p*4]; rgb[p*3+1] = rgba[p*4+1]; rgb[p*3+2] = rgba[p*4+2]; }
    FILE* f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        fwrite(rgb, 1, (size_t)w * h * 3, f);
        fclose(f);
        if (grabbing) { remove(grab_out); rename(grab_tmp, grab_out); remove(grab_req); }
        else { extern uint32_t g_rsx_engine_frame; fprintf(stderr, "[rsx engine/d3d12] captured frame %u to %s\n", g_rsx_engine_frame, path); }
    }
    free(rgba); free(rgb);
}

static void eng_present(void* user, u32 surface)
{
    (void)user;
    eng_debug_drain();
    eng_vram_tick();
    { static int on = -1; static unsigned n = 0;
      if (on < 0) on = getenv("RSX_OBJ_STATS") ? 1 : 0;
      if (on && (++n % 600) == 0) {
          fprintf(stderr, "[rsx engine/d3d12] objects: %u slots used, %u free (present %u); per 600 presents: %u textures, %u targets, %u snapshots (+%u reused, pool %u), %u vertex buffers created\n",
                  s_obj_count, s_obj_free_count, n, s_stat_tex, s_stat_rt, s_stat_snap, s_stat_snap_reused, s_snap_pool_n, s_stat_buf);
          s_stat_tex = s_stat_rt = s_stat_snap = s_stat_snap_reused = s_stat_buf = 0; } }
    if (!eng_owner(surface)) { eng_submit(0, 0); return; }
    /* The GPU draws the frame while the present waits for the display. */
    if (s_vsync && s_lat_wait) eng_submit(0, 0);
    eng_submit(surface, 0);
    /* The frame grab shows what was presented: after FXAA when it is on. */
    eng_dump_frame(rsx_aa_mode() == 1 && s_aa_obj && !s_headless ? s_aa_obj : surface);
}

static const rsx_draw_backend s_engine_backend = {
    .user                 = NULL,
    .init                 = eng_init,
    .shutdown             = eng_shutdown,
    .submit_and_wait      = eng_submit_and_wait,
    .texture_create       = eng_texture_create,
    .texture_upload       = eng_texture_upload,
    .texture_create_3d    = eng_texture_create_3d,
    .texture_upload_3d    = eng_texture_upload_3d,
    .texture_release      = eng_obj_release,
    .color_target_create  = eng_color_target_create,
    .color_target_release = eng_obj_release,
    .surface_view         = eng_surface_view,
    .depth_target_create  = eng_depth_target_create,
    .target_class         = eng_target_class,
    .draw_class           = eng_draw_class,
    .depth_target_release = eng_obj_release,
    .depth_snapshot       = eng_depth_snapshot,
    .depth_snapshot_rgba8 = eng_depth_snapshot_rgba8,
    .color_snapshot       = eng_color_snapshot,
    .surface_chain        = eng_surface_chain,
    .query_begin          = eng_query_begin,
    .query_set            = eng_query_set,
    .query_report         = eng_query_report,
    .pipeline_create      = eng_pipeline_create,
    .pipeline_release     = eng_pipeline_release,
    .bind_targets         = eng_bind_targets,
    .bind_pipeline        = eng_bind_pipeline,
    .bind_vs_constants    = eng_bind_vs_constants,
    .reuse_vs_constants   = eng_reuse_vs_constants,
    .bind_ps_constants    = eng_bind_ps_constants,
    .bind_textures        = eng_bind_textures,
    .bind_vertex_textures = eng_bind_vertex_textures,
    .set_viewport         = eng_set_viewport,
    .set_scissor          = eng_set_scissor,
    .set_stencil_ref      = eng_set_stencil_ref,
    .set_blend_color      = eng_set_blend_color,
    .set_depth_bias       = eng_set_depth_bias,
    .draw                 = eng_draw,
    .buffer_wrap          = eng_buffer_wrap,
    .buffer_release       = eng_buffer_release,
    .draw_buffer          = eng_draw_buffer,
    .clear_color          = eng_clear_color,
    .clear_depth_stencil  = eng_clear_depth_stencil,
    .clear_depth_stencil_rect = eng_clear_depth_stencil_rect,
    .present              = eng_present,
    .readback             = eng_readback,
    .readback_async       = eng_readback_async,
    .hdr_plane_packed     = 1,
};

/* ---- public API -------------------------------------------------------------- */

static void eng_release_variants(void)
{
    eng_refresh_clear();
    eng_mip_clear();
    for (u32 i = 0; i < s_bias_pso_n; i++) RELEASE(s_bias_pso[i].pso);
    s_bias_pso_n = s_ms_open_n = s_aa_obj = 0;
    s_ms_n = 1;
}

static void eng_release_device(void)
{
    eng_enc_stop();
    eng_present_thread_stop();
    eng_swapchain_release();
    RELEASE(s_zero_cb); RELEASE(s_readback); s_readback_cap = 0; RELEASE(s_aux_alloc);
    RELEASE(s_shot); s_shot_cap = 0; s_shot_due = 0;
    RELEASE(s_stencil_srv); RELEASE(s_null_tex); RELEASE(s_blit_pso); RELEASE(s_depth_pso); RELEASE(s_depth_pack_pso);
    RELEASE(s_present_pso); RELEASE(s_fxaa_pso); RELEASE(s_sharpen_pso); RELEASE(s_present_hdr_pso); rsx_hdr_display_release();
    RELEASE(s_plane); RELEASE(s_plane_dead); s_plane_dead_fence = 0; RELEASE(s_plane_rtv); RELEASE(s_plane_srv); s_plane_w = s_plane_h = s_plane_surface = 0;
    RELEASE(s_overlay_hdr_pso); RELEASE(s_ovl); RELEASE(s_ovl_dead); s_ovl_dead_fence = 0; RELEASE(s_ovl_rtv); RELEASE(s_ovl_srv); s_ovl_w = s_ovl_h = 0; s_ovl_dirty = 0;
    RELEASE(s_depth_ms_pso); RELEASE(s_depth_pack_ms_pso); RELEASE(s_zcopy_ms_pso);
    RELEASE(s_helper_vs_blob); RELEASE(s_helper_blit_blob); RELEASE(s_helper_mip_blob);
    eng_mip_clear(); RELEASE(s_mip_srv); RELEASE(s_mip_rtv); s_mip_rtv_cur = 0;
    RELEASE(s_snap_copy_ps); RELEASE(s_snap_copy_ms_ps); RELEASE(s_mv_ps);
    RELEASE(s_arb_list);
    for (u32 i = 0; i < ENG_ARB_RING; i++) {
        RELEASE(s_arb_alloc[i]); s_arb_alloc_fence[i] = 0;
        for (u32 j = 0; j < ENG_ARB_SLOTS; j++) RELEASE(s_arb[j].buf[i]);
    }
    memset(s_arb, 0, sizeof s_arb); s_arb_ai = 0; s_arb_clock = 0;
    RELEASE(s_rootsig); RELEASE(s_helper_rootsig);
    RELEASE(s_qheap); RELEASE(s_qread); RELEASE(s_tsheap); RELEASE(s_tsread); RELEASE(s_pheap); RELEASE(s_pread);
    for (u32 i = 0; i < ENG_FRAMES; i++) {
        RELEASE(s_smp_gpu[i]); RELEASE(s_alloc[i]); s_alloc_fence[i] = 0;
        RELEASE(s_calloc[i]); s_calloc_fence[i] = 0;
    }
    RELEASE(s_clist);
    RELEASE(s_srv_gpu); RELEASE(s_srv_cpu); RELEASE(s_rtv_cpu); RELEASE(s_dsv_cpu); RELEASE(s_smp_cpu);
    RELEASE(s_rtv_ms); RELEASE(s_dsv_ms); RELEASE(s_srv_ms);
    RELEASE(s_list1); RELEASE(s_list);
    if (s_fence_event) { CloseHandle(s_fence_event); s_fence_event = NULL; }
    RELEASE(s_fence); s_fence_value = s_fence_exec = 0; s_fence_sub = 0;
    RELEASE(s_backbuf_rtv_heap); RELEASE(s_offscreen);
    RELEASE(s_infoq); RELEASE(s_vram_adapter);
    RELEASE(s_queue); RELEASE(s_dev);
    if (s_hwnd) {
        rsx_host_mouse_detach();
        DestroyWindow(s_hwnd); s_hwnd = NULL;
        /* its WM_QUIT: left in the queue it closes the next message box or window at once */
        MSG m;
        while (PeekMessageA(&m, NULL, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
    }
    s_ready = 0;
}

int rsx_d3d12_engine_init(u32 width, u32 height, const char* title)
{
    const char* hl = getenv("PS3RECOMP_D3D12_HEADLESS");
    s_headless = (hl && *hl && *hl != '0');
    s_width = width ? width : 1280; s_height = height ? height : 720;
    s_vsync = eng_read_vsync();
    eng_read_scale();
    eng_read_hdr();
    { const char* e = getenv("RSX_BUF_POOL"); if (e && *e == '0') g_eng_buf_pool = 0; }
    { const char* e = getenv("RSX_TEX_HEAPS"); if (e && *e == '0') g_eng_tex_heaps = 0; }
    { const char* e = getenv("RSX_VB_PAGES"); if (e && *e == '0') g_eng_vb_pages = 0; }
    /* Per-monitor DPI awareness, before any window exists: without it a
     * 4K display at 125% scaling reports 3072x1728, the borderless window
     * covers that and Windows stretches it, and a 1280x720 window is drawn
     * at 1600x900 through the desktop compositor's scaler. */
    { HMODULE u32 = GetModuleHandleA("user32.dll");
      typedef BOOL (WINAPI *SetCtxFn)(DPI_AWARENESS_CONTEXT);
      SetCtxFn set_ctx = u32 ? (SetCtxFn)(void*)GetProcAddress(u32, "SetProcessDpiAwarenessContext") : NULL;
      if (!set_ctx || !set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) SetProcessDPIAware(); }
    eng_read_display();

    /* The engine is this backend's default; PS3RECOMP_RSX_ENGINE=vtable is
     * the way back to the rsx_state path. The query needs a registered
     * backend to answer, so register first and undo on a no. */
    rsx_draw_engine_set_backend(&s_engine_backend);
    rsx_draw_engine_set_default(1);
    if (!rsx_draw_engine_enabled()) { rsx_draw_engine_set_backend(NULL); return -1; }

    if (!s_headless) {
        s_hwnd = eng_create_window(s_win_w, s_win_h, title);
        if (s_hwnd) rsx_host_mouse_attach(s_hwnd);
        if (!s_hwnd) { fprintf(stderr, "[RSX d3d12] window creation failed\n"); rsx_draw_engine_set_backend(NULL); return -1; }
    }
    if (eng_init_device(s_win_w, s_win_h) != 0) {
        fprintf(stderr, "[RSX d3d12] device initialisation failed\n");
        eng_release_device();
        rsx_draw_engine_set_backend(NULL);
        return -1;
    }
    if (eng_ms_want() > 1) eng_ms_apply(eng_ms_want());
    s_zero_cb = make_buffer(D3D12_HEAP_TYPE_UPLOAD, 16384, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (s_zero_cb) { void* m = NULL; D3D12_RANGE nr = {0, 0}; if (SUCCEEDED(CALL(s_zero_cb, Map, 0, &nr, &m))) { memset(m, 0, 16384); CALL(s_zero_cb, Unmap, 0, NULL); } }
    s_zero_va = s_zero_cb ? CALL0(s_zero_cb, GetGPUVirtualAddress) : 0;
    for (u32 i = 0; i < ENG_BATCHES; i++) s_batch[i].rec = s_batch_rec[i];
    s_ready = 1;
    eng_batch_open();
    if (rsx_draw_engine_init(s_width, s_height) != 0) {
        fprintf(stderr, "[RSX d3d12] draw engine init failed\n");
        eng_release_device();
        rsx_draw_engine_set_backend(NULL);
        return -1;
    }
    s_active = 1;
    fprintf(stderr, "[RSX d3d12] %s (%ux%u), register-file draw engine, vsync %d, internal resolution x%.2f (%ux%u)\n",
            s_headless ? "headless" : s_display == DISP_FULLSCREEN ? "full screen" : s_display == DISP_BORDERLESS ? "borderless" : "windowed",
            s_win_w, s_win_h, s_vsync, s_scale, sc_dim(s_width), sc_dim(s_height));
    return 0;
}

void rsx_d3d12_engine_shutdown(void)
{
    if (!s_active) return;
    rsx_draw_engine_shutdown();       /* flushes through submit_and_wait */
    rsx_draw_engine_set_backend(NULL);
    eng_shutdown(NULL);
    eng_release_device();
    s_active = 0;
}

int rsx_d3d12_engine_active(void) { return s_active; }

/* RSX_HDR: every 60th pump, whether the displays changed (the factory went
 * stale: HDR switched in Windows, a display added or set up anew) or the
 * window moved to another display; then whether HDR is on for the one it is
 * on now, and a new swap chain if that is not what it has. */
static void eng_hdr_poll(void)
{
    static u32 n;
    if (!s_hdr_want || ++n % 60) return;
    if (!rsx_hdr_display_stale(s_hwnd)) return;
    const EngHdrDisplay d = eng_hdr_display();
    if ((d.hdr && s_present_hdr_pso) != s_hdr_on) {
        fprintf(stderr, "[rsx engine/d3d12] HDR: the display %s HDR now; a new swap chain\n", d.hdr ? "has" : "has no");
        s_hdr_force = 1;
        g_rsx_display_reload = 1;
    } else if (s_hdr_on) {
        eng_hdr_levels(&d);
    }
}

/* The device is gone (a driver reset, a graphics card taken away) and nothing
 * is drawn any more: say so, once, instead of leaving the last picture up. */
static void eng_say_lost(void)
{
    static int said;
    if (said) return;
    said = 1;
    fprintf(stderr, "[RSX d3d12] the graphics device was lost (0x%08lX): ending\n",
            s_dev ? (long)CALL0(s_dev, GetDeviceRemovedReason) : 0L);
    if (eng_hidden()) return;
    if (s_swap && s_display == DISP_FULLSCREEN) CALL(s_swap, SetFullscreenState, FALSE, NULL);
    char title[128] = "";
    GetWindowTextA(s_hwnd, title, sizeof title);
    MessageBoxA(NULL, "The graphics device stopped responding, and the game cannot go on.\n\nPlease start it again.",
                title, MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
}

int rsx_d3d12_engine_pump_messages(void)
{
    if (s_headless) return 0;
    if (s_active && !s_ready) { eng_say_lost(); return -1; }
    if (s_ready && s_swap) eng_hdr_poll();
    if (s_moved && s_ready && s_swap) {
        s_moved = 0;
        if (s_lat_wait) eng_latency_ms();   /* another display, or this one at another rate */
        if (s_display != DISP_WINDOWED && !IsIconic(s_hwnd)) {
            RECT rc;
            eng_monitor(&rc);
            if (memcmp(&rc, &s_mon_rect, sizeof rc)) g_rsx_display_reload = 1;
        }
    }
    if (g_rsx_display_reload && s_ready && s_swap) eng_display_reload();
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return -1;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return s_window_closed ? -1 : 0;
}

u32 rsx_d3d12_engine_debug_color(void) { return s_clear_argb; }
u32 rsx_d3d12_engine_readback_center(void) { return rsx_draw_engine_readback_center(); }

#endif /* _WIN32 */
