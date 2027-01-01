/* The player's say in how the game puts its picture together.
 *
 * "HDR Final Combine" (func_004CF308) is the last full-screen pass: scene + bloom + depth of field + motion blur + colour
 * correction. Which effects are on decides which of the disc's ready-made shaders is asked for, and only the combinations
 * the game itself uses exist: switching one off leaves the world black. So they all stay on, and the player's settings
 * change the values the shader is given: func_004E00C0(shader, {char* name, u32 type, u32 count, pad, value at +10}). */
#include "lair.h"
#include "settings.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

void func_004CF308_lifted(ppu_context* ctx);
void func_004E00C0_lifted(ppu_context* ctx);
void func_0054419C_lifted(ppu_context* ctx);
void func_0054945C_lifted(ppu_context* ctx);
void func_003C5390_lifted(ppu_context* ctx);
void func_00010FBC_lifted(ppu_context* ctx);
void func_004F11B8_lifted(ppu_context* ctx);

static thread_local bool t_combine;
void func_004CF308(ppu_context* ctx) { t_combine = true; func_004CF308_lifted(ctx); t_combine = false; }

void func_004E00C0(ppu_context* ctx)
{
    if (t_combine) {
        const uint32_t p = (uint32_t)ctx->gpr[4], v = p + 0x10; const char* const name = (const char*)vm_base + g_r32(p);
        if (!lair_set[S_MOTION_BLUR] && (!strcmp(name, "mMotionBlurScale") || !strcmp(name, "mMotionBlurIntensity"))) g_wf(v, 0);
        if (!lair_set[S_DOF] && !strcmp(name, "mDOFscale")) g_wf(v, 0);
        if (lair_set[S_BLOOM] < 100 && !strncmp(name, "mBloomWeights", 13)) {
            /* the shader multiplies the sum of the blurred pictures by its own alpha: a weight counts twice */
            const float k = sqrtf(lair_set[S_BLOOM] * .01f); const int n = name[13] == '0' ? 4 : 2;
            for (int i = 0; i < n; i++) g_wf(v + i * 4, g_rf(v + i * 4) * k);
        }
    }
    func_004E00C0_lifted(ctx);
}

/* No heat haze. Before the game draws it, GAMEheatHazeVisitor looks at what is in view (object flag 0x80: a strip along the
 * horizon of some levels, fireballs, dragons) until this says "found" (visitor +4, returns 0 to stop looking). Only then is
 * the picture copied at half size and drawn back wavering. Here the search ends at once with nothing found. */
void func_00010FBC(ppu_context* ctx)
{
    ctx->gpr[3] = 0;
}

/* Lock the GPU ocean wave PDE step (func_004F11B8) to PS3's 30 Hz cadence.
 * The original code runs one PDE pass per rendered frame; at 120-300+ FPS on PC
 * that advances the simulation 4-10x too fast and drives steeper, harsher wave
 * slopes. Preserve the 60-step init warmup (r6 == 0) verbatim and accumulate dt
 * for per-frame ticks (r6 != 0). */
void func_004F11B8(ppu_context* ctx)
{
    static uint32_t s_obj;
    static double s_acc;
    static bool s_ready;
    static constexpr double kStep = 1.0 / 30.0;

    const uint32_t obj = (uint32_t)ctx->gpr[3];
    const uint32_t gen_mips = (uint32_t)ctx->gpr[6];
    const double dt = ctx->fpr[1];

    if (!gen_mips) {
        s_ready = false;
        s_acc = 0.0;
        func_004F11B8_lifted(ctx);
        return;
    }
    if (dt <= 0.0) {
        func_004F11B8_lifted(ctx);
        return;
    }
    if (!s_ready || obj != s_obj) {
        s_obj = obj;
        s_ready = true;
        s_acc = 0.0;
        ctx->fpr[1] = kStep;
        func_004F11B8_lifted(ctx);
        return;
    }
    s_acc += dt;
    if (s_acc > kStep * 3.0) s_acc = kStep * 3.0;
    if (s_acc < kStep) return;

    const uint64_t r3 = ctx->gpr[3], r4 = ctx->gpr[4], r5 = ctx->gpr[5], r6 = ctx->gpr[6], lr = ctx->lr;
    while (s_acc >= kStep) {
        s_acc -= kStep;
        ctx->gpr[3] = r3; ctx->gpr[4] = r4; ctx->gpr[5] = r5;
        ctx->gpr[6] = (s_acc >= kStep) ? 0u : r6;
        ctx->lr = lr;
        ctx->fpr[1] = kStep;
        func_004F11B8_lifted(ctx);
    }
}

/* ---- field of view and picture shape ------------------------------------------------------------------------------
 *
 * Camera: +90 "the vertical angle is given", +94 horizontal and +98 vertical angle in degrees, +B4 near, +B8 far, +520
 * parallel projection (+A4 left right bottom top). func_0054419C derives the projection and the culling volume from
 * them and the view's shape. The world's cameras give the vertical angle; in flight it is 32.5 degrees, 54.8 across. */
static volatile LONG64 s_scene;                /* when a cutscene last moved its camera */
void func_003C5390(ppu_context* ctx) { InterlockedExchange64(&s_scene, (LONG64)GetTickCount64()); func_003C5390_lifted(ctx); }

/* "Fill the Screen" on a wider screen than 16:9: the view of the world is widened to the screen's shape and drawn into the
 * same frame, which is then shown at that shape. The game's own pages, films and texts keep their shape in the middle. */
extern "C" { void rsx_present_set_frame_shape(float); float rsx_present_window_aspect(void); }
static const float WIDE = 16.f / 9;
static float s_shape;                          /* 0 = as the game made it */
static float shape_now(void)
{
    const float a = rsx_present_window_aspect(), old = s_shape;
    s_shape = lair_set[S_ASPECT] && a > WIDE + .02f ? a < 4 ? a : 4 : 0;
    if (s_shape != old) rsx_present_set_frame_shape(s_shape);
    return s_shape;
}

void func_0054945C(ppu_context* ctx)
{
    func_0054945C_lifted(ctx);
    if (s_shape > 0 && fabs(ctx->fpr[1] - WIDE) < .01) ctx->fpr[1] = s_shape;
}

void func_0054419C(ppu_context* ctx)
{
    const uint32_t cam = (uint32_t)ctx->gpr[3];
    if (g_r32(cam + 0x520)) {                                                  /* flat: the camera of the game's 2D layer is 2 wide and 1.125 high */
        const bool page = fabsf(g_rf(cam + 0xA4) - .5625f) < .001f && fabsf(g_rf(cam + 0xAC) + 1) < .001f; const float a = page ? shape_now() : 0;
        if (a > 0) { g_wf(cam + 0xAC, -a / WIDE); g_wf(cam + 0xB0, a / WIDE); }
        func_0054419C_lifted(ctx);
        if (a > 0) { g_wf(cam + 0xAC, -1); g_wf(cam + 0xB0, 1); }
        return;
    }
    const float rad = 3.14159265f / 180;
    if (!vm_base[cam + 0x90]) {                                                /* the pages' camera for things with depth gives the horizontal angle */
        const float h = g_rf(cam + 0x94), v0 = g_rf(cam + 0x98);
        if (shape_now() > 0) { vm_base[cam + 0x90] = 1; g_wf(cam + 0x98, atanf(tanf(h * rad / 2) / WIDE) * 2 / rad); }
        func_0054419C_lifted(ctx); vm_base[cam + 0x90] = 0; g_wf(cam + 0x94, h); g_wf(cam + 0x98, v0);
        return;
    }
    shape_now();
    const float v = g_rf(cam + 0x98);
    if (const int wider = lair_set[S_FOV]; wider && (LONG64)GetTickCount64() - s_scene > 100) {
        const float k = tanf((54.8f + wider) * rad / 2) / tanf(54.8f * rad / 2);
        g_wf(cam + 0x98, atanf(tanf(v * rad / 2) * k) * 2 / rad);
    }
    func_0054419C_lifted(ctx);
    g_wf(cam + 0x98, v);
}

/* ---- water shader polish ------------------------------------------------------------------------------------------
 *
 * Some levels (notably asylia_2 and asylia_4) author their ocean materials with
 * mEyeReflectionScale == 0 and mReflectionScale == 0 (pinning the sky-dome env
 * map to a single dark zenith texel), wave_spec_mult == 3000..20000 (vs 20..30
 * on every other water level), and bloom_spec_exp == 10 (vs 1). That turns
 * wave troughs pitch black while saturating crests into solid white/yellow
 * bloom sheets. Because the constants are patched inline per draw (and shaders
 * like asylia_4's are shared with healthy levels like asylia_4city), we guard
 * them value-conditionally inside the decompiled HLSL at pipeline creation so
 * healthy levels stay bit-identical while extreme values are tamed cleanly. */
extern "C" {
typedef int (*rsx_fp_postprocess_fn)(void* user, uint64_t fp_struct_id,
                                     const uint8_t* fp_uc, uint32_t fp_size,
                                     char* hlsl, size_t cap);
void rsx_draw_engine_set_fp_postprocess(rsx_fp_postprocess_fn fn, void* user);
}

namespace {

struct WaterReg { char bank; int idx; char ch; };

static bool parse_uint_after(const std::string& s, size_t pos, int& out, size_t* end_pos = nullptr)
{
    if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
    int v = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        v = v * 10 + (s[pos] - '0');
        pos++;
    }
    out = v;
    if (end_pos) *end_pos = pos;
    return true;
}

static bool parse_dest_scalar(const std::string& line, WaterReg& dst)
{
    const size_t eq = line.rfind(" = _v.");
    if (eq == std::string::npos || eq < 7 || eq + 7 > line.size()) return false;
    const char ch = line[eq + 6];
    if (ch != 'x' && ch != 'y' && ch != 'z' && ch != 'w') return false;
    /* Expect "<bank>[<idx>].<ch>" ending at eq */
    if (line[eq - 1] != ch || line[eq - 2] != '.' || line[eq - 3] != ']') return false;
    size_t p = eq - 3;
    while (p > 0 && line[p - 1] >= '0' && line[p - 1] <= '9') p--;
    if (p < 2 || line[p - 1] != '[') return false;
    const char bank = line[p - 2];
    if (bank != 'r' && bank != 'h') return false;
    int idx = 0;
    if (!parse_uint_after(line, p, idx)) return false;
    dst = { bank, idx, ch };
    return true;
}

static bool has_reg(const std::vector<WaterReg>& v, char bank, int idx, char ch)
{
    for (const auto& e : v) if (e.bank == bank && e.idx == idx && e.ch == ch) return true;
    return false;
}

static bool parse_self_square(const std::string& line, WaterReg& src_out, WaterReg& dst_out)
{
    /* Match "(((<bank>[<idx>]).<swiz4>) * ((<bank>[<idx>]).<swiz4>))" */
    const size_t mul = line.find(") * ((");
    if (mul == std::string::npos || mul < 12) return false;
    if (!parse_dest_scalar(line, dst_out)) return false;
    const size_t left_start = line.rfind("(((", mul);
    if (left_start == std::string::npos) return false;
    const std::string lhs = line.substr(left_start + 2, mul - (left_start + 2));
    const size_t rhs_start = mul + 5;
    const size_t rhs_end = line.find("))", rhs_start);
    if (rhs_end == std::string::npos) return false;
    const std::string rhs = line.substr(rhs_start, rhs_end - rhs_start);
    if (lhs != rhs || lhs.size() < 10 || lhs[0] != '(') return false;
    const char bank = lhs[1];
    if ((bank != 'r' && bank != 'h') || lhs[2] != '[') return false;
    int idx = 0; size_t end = 0;
    if (!parse_uint_after(lhs, 3, idx, &end)) return false;
    if (lhs.compare(end, 3, "]).") != 0 || end + 7 != lhs.size()) return false;
    const std::string swiz = lhs.substr(end + 3, 4);
    const char src_ch = (swiz == "xyzw") ? dst_out.ch : swiz[0];
    src_out = { bank, idx, src_ch };
    return true;
}

static bool is_broadcast_swiz(const std::string& s, size_t pos, char& ch_out)
{
    if (pos + 4 > s.size()) return false;
    const char c = s[pos];
    if (c != 'x' && c != 'y' && c != 'z' && c != 'w') return false;
    if (s[pos + 1] != c || s[pos + 2] != c || s[pos + 3] != c) return false;
    ch_out = c;
    return true;
}

static bool parse_reg_mul_const_bcast(const std::string& line, WaterReg& src_out, int& cidx, char& cswiz)
{
    const size_t mc = line.find(") * ((fp_constants[");
    if (mc == std::string::npos || mc < 12) return false;
    size_t cend = 0;
    if (!parse_uint_after(line, mc + 19, cidx, &cend)) return false;
    if (line.compare(cend, 3, "]).") != 0 || !is_broadcast_swiz(line, cend + 3, cswiz) ||
        cend + 8 > line.size() || line[cend + 7] != ')') return false;
    WaterReg dst{};
    if (!parse_dest_scalar(line, dst)) return false;
    const size_t left_start = line.rfind("(((", mc);
    if (left_start == std::string::npos) return false;
    const std::string lhs = line.substr(left_start + 2, mc - (left_start + 2));
    if (lhs.size() < 10 || lhs[0] != '(') return false;
    const char bank = lhs[1];
    if ((bank != 'r' && bank != 'h') || lhs[2] != '[') return false;
    int idx = 0; size_t end = 0;
    if (!parse_uint_after(lhs, 3, idx, &end)) return false;
    if (lhs.compare(end, 3, "]).") != 0 || end + 7 != lhs.size()) return false;
    const std::string swiz = lhs.substr(end + 3, 4);
    src_out = { bank, idx, (swiz == "xyzw") ? dst.ch : swiz[0] };
    return true;
}

static bool replace_once(std::string& s, const std::string& from, const std::string& to)
{
    const size_t p = s.find(from);
    if (p == std::string::npos) return false;
    s.replace(p, from.size(), to);
    return true;
}

static int lair_water_fp_postprocess(void* /*user*/, uint64_t fp_struct_id,
                                     const uint8_t* /*fp_uc*/, uint32_t /*fp_size*/,
                                     char* hlsl, size_t cap)
{
    /* Fast reject: only inspect shaders that contain the hemisphere sky-dome UV normalize/2. */
    if (!strstr(hlsl, ") / 2.0;")) return 0;

    std::vector<std::string> lines;
    {
        const char* p = hlsl;
        while (*p) {
            const char* nl = strchr(p, '\n');
            if (nl) { lines.emplace_back(p, (size_t)(nl - p)); p = nl + 1; }
            else { lines.emplace_back(p); break; }
        }
    }

    int refl_line = -1, refl_idx = -1;
    char refl_swiz = 'x';
    for (size_t i = 0; i < lines.size() && refl_line < 0; i++) {
        if (lines[i].find("sqrt(abs(") == std::string::npos || lines[i].find(") / 2.0;") == std::string::npos) continue;
        for (size_t k = i + 1; k < lines.size() && k < i + 10; k++) {
            const std::string& nxt = lines[k];
            size_t xz = nxt.find("]).xzzw) * ((fp_constants[");
            if (xz == std::string::npos) xz = nxt.find("]).xzxz) * ((fp_constants[");
            if (xz == std::string::npos || nxt.find("+ ((r[", xz) == std::string::npos) continue;
            int cidx = -1; size_t end = 0; char cswiz = 'x';
            if (parse_uint_after(nxt, xz + 26, cidx, &end) && nxt.compare(end, 3, "]).") == 0 &&
                is_broadcast_swiz(nxt, end + 3, cswiz) && end + 8 <= nxt.size() && nxt[end + 7] == ')') {
                refl_line = (int)k;
                refl_idx = cidx;
                refl_swiz = cswiz;
                break;
            }
        }
    }
    if (refl_line < 0) return 0;

    int eye_line = -1, eye_idx = -1;
    char eye_swiz = 'x';
    for (int j = refl_line - 1; j >= 0 && j >= refl_line - 95; j--) {
        if (lines[j].find("((-((r[") == std::string::npos) continue;
        size_t p = lines[j].find("]).yyyy)) * ((fp_constants[");
        bool xyzw_y = false;
        if (p == std::string::npos) {
            p = lines[j].find("]).xyzw)) * ((fp_constants[");
            xyzw_y = (p != std::string::npos && lines[j].find(".y = _v.y") != std::string::npos);
            if (!xyzw_y) continue;
        }
        int cidx = -1; size_t end = 0; char cswiz = 'x';
        if (parse_uint_after(lines[j], p + 27, cidx, &end) && lines[j].compare(end, 3, "]).") == 0 &&
            is_broadcast_swiz(lines[j], end + 3, cswiz) && end + 8 <= lines[j].size() && lines[j][end + 7] == ')') {
            eye_line = j;
            eye_idx = cidx;
            eye_swiz = cswiz;
            break;
        }
    }

    int spec_line = -1, spec_idx = -1;
    char spec_swiz = 'x';
    std::vector<WaterReg> sq_regs, sq4_regs;
    for (size_t j = (size_t)refl_line + 1; j < lines.size(); j++) {
        WaterReg sr{}, dr{};
        if (parse_self_square(lines[j], sr, dr)) {
            if (has_reg(sq_regs, sr.bank, sr.idx, sr.ch)) sq4_regs.push_back(dr);
            else sq_regs.push_back(dr);
            continue;
        }
        int cidx = -1; char cswiz = 'x';
        if (parse_reg_mul_const_bcast(lines[j], sr, cidx, cswiz) && has_reg(sq4_regs, sr.bank, sr.idx, sr.ch)) {
            spec_line = (int)j;
            spec_idx = cidx;
            spec_swiz = cswiz;
            break;
        }
    }

    int out_line = -1;
    for (size_t j = (size_t)refl_line + 1; j < lines.size(); j++) {
        if (lines[j].find("PSOutput _out;") != std::string::npos) { out_line = (int)j; break; }
    }

    int bexp_line = -1, bexp_idx = -1;
    char bexp_swiz = 'x';
    if (out_line > 18) {
        bool has_luma_dot = false;
        for (int j = out_line - 8; j < out_line; j++) {
            if (lines[j].find("dot(((") != std::string::npos) { has_luma_dot = true; break; }
        }
        if (has_luma_dot) {
            std::vector<WaterReg> log_regs;
            for (int j = out_line - 18; j < out_line; j++) {
                if (lines[j].find("(log2(") != std::string::npos) {
                    WaterReg dr{};
                    if (parse_dest_scalar(lines[j], dr)) log_regs.push_back(dr);
                }
                WaterReg sr{}; int cidx = -1; char cswiz = 'x';
                if (parse_reg_mul_const_bcast(lines[j], sr, cidx, cswiz) && has_reg(log_regs, sr.bank, sr.idx, sr.ch)) {
                    bexp_line = j;
                    bexp_idx = cidx;
                    bexp_swiz = cswiz;
                    break;
                }
            }
        }
    }

    bool changed = false;
    if (eye_line >= 0 && refl_line >= 0) {
        char cond[128], eye_from[48], eye_to[200], refl_from[48], refl_to[200];
        snprintf(cond, sizeof cond, "(fp_constants[%d].%c == 0.0 && fp_constants[%d].%c == 0.0)",
                 eye_idx, eye_swiz, refl_idx, refl_swiz);
        snprintf(eye_from, sizeof eye_from, "((fp_constants[%d]).%c%c%c%c)",
                 eye_idx, eye_swiz, eye_swiz, eye_swiz, eye_swiz);
        snprintf(eye_to, sizeof eye_to, "(%s ? (float4)8e-5 : (fp_constants[%d]).%c%c%c%c)",
                 cond, eye_idx, eye_swiz, eye_swiz, eye_swiz, eye_swiz);
        snprintf(refl_from, sizeof refl_from, "((fp_constants[%d]).%c%c%c%c)",
                 refl_idx, refl_swiz, refl_swiz, refl_swiz, refl_swiz);
        snprintf(refl_to, sizeof refl_to, "(%s ? (float4)0.40 : (fp_constants[%d]).%c%c%c%c)",
                 cond, refl_idx, refl_swiz, refl_swiz, refl_swiz, refl_swiz);
        changed |= replace_once(lines[eye_line], eye_from, eye_to);
        changed |= replace_once(lines[refl_line], refl_from, refl_to);
    }
    if (spec_line >= 0) {
        char from[48], to[96];
        snprintf(from, sizeof from, "((fp_constants[%d]).%c%c%c%c)",
                 spec_idx, spec_swiz, spec_swiz, spec_swiz, spec_swiz);
        snprintf(to, sizeof to, "(min((fp_constants[%d]).%c%c%c%c, (float4)35.0))",
                 spec_idx, spec_swiz, spec_swiz, spec_swiz, spec_swiz);
        changed |= replace_once(lines[spec_line], from, to);
    }
    if (bexp_line >= 0) {
        char from[48], to[96];
        snprintf(from, sizeof from, "((fp_constants[%d]).%c%c%c%c)",
                 bexp_idx, bexp_swiz, bexp_swiz, bexp_swiz, bexp_swiz);
        snprintf(to, sizeof to, "(min((fp_constants[%d]).%c%c%c%c, (float4)1.25))",
                 bexp_idx, bexp_swiz, bexp_swiz, bexp_swiz, bexp_swiz);
        changed |= replace_once(lines[bexp_line], from, to);
    }
    if (!changed) return 0;

    std::string out;
    out.reserve(strlen(hlsl) + 512);
    for (size_t i = 0; i < lines.size(); i++) {
        out += lines[i];
        if (i + 1 < lines.size()) out += '\n';
    }
    if (out.size() + 1 > cap) return 0;
    memcpy(hlsl, out.data(), out.size() + 1);

    static uint64_t logged[32]; static int nlogged = 0;
    bool dup = false;
    for (int i = 0; i < nlogged; i++) if (logged[i] == fp_struct_id) { dup = true; break; }
    if (!dup && nlogged < 32) {
        logged[nlogged++] = fp_struct_id;
        fprintf(stderr, "[lair] water fp-struct=%016llx: eye=c%d refl=c%d spec=c%d bexp=c%d\n",
                (unsigned long long)fp_struct_id, eye_idx, refl_idx, spec_idx, bexp_idx);
    }
    return 1;
}

} // namespace

void lair_picture_init(void)
{
    const char* e = getenv("LAIR_WATER_FIX");
    if (e && e[0] == '0') return;
    rsx_draw_engine_set_fp_postprocess(lair_water_fp_postprocess, NULL);
}
