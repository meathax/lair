/* shipRes.dat: {u32 size, u32 count, u32 resources, u32 0}, then count x {u32 name offset, u32 0, u64 offset, u32 size,
 * u32 packed size (0 = stored)}, then the names. A packed file is a 24-byte "RCMP" header and a zlib stream.
 * A picture is <name>.texHdr (+40 format, +48 depth, width, height as u16, +50 levels) and <name>.tex (32 bytes, pixels). */
#include "lair.h"
#include "archive.h"
#include "../third_party/zlib/zlib.h"
#include <stdio.h>
#include <string.h>
#include <mutex>
#include <string>

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }

static std::mutex s_mu;
static FILE* s_f; static std::vector<uint8_t> s_index;

static uint64_t offset(const uint8_t* e) { return (uint64_t)be32(e + 8) << 32 | be32(e + 12); }

/* Read just the directory, including its names. The archive itself is over 9 GB. */
static bool read_index(FILE* f, std::vector<uint8_t>& index)
{
    if (_fseeki64(f, 0, SEEK_END)) return false;
    const auto length = _ftelli64(f);
    uint8_t h[16];
    if (length < 16 || _fseeki64(f, 0, SEEK_SET) || fread(h, 1, sizeof h, f) != sizeof h) return false;
    const uint32_t size = be32(h), count = be32(h + 4);
    if (!count || count > 200000 || size > 16u << 20 || size > length || size <= 16 + count * 24) return false;
    index.resize(size);
    memcpy(index.data(), h, sizeof h);
    if (fread(index.data() + 16, 1, size - 16, f) != size - 16) return false;
    size_t names_end = size;
    while (names_end && index[names_end - 1]) names_end--;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = index.data() + 16 + i * 24;
        const uint32_t name = be32(e), packed = be32(e + 20);
        const uint64_t off = offset(e);
        if (name < 16 + count * 24 || name >= names_end || !index[name]) return false;
        if (off < size || off > (uint64_t)length || (packed ? packed : be32(e + 16)) > (uint64_t)length - off) return false;
    }
    return true;
}

bool lair_archive_valid(const wchar_t* path)
{
    FILE* f = _wfopen(path, L"rb"); if (!f) return false;
    std::vector<uint8_t> index;
    const bool ok = read_index(f, index);
    fclose(f);
    return ok;
}

static bool open_archive(void)
{
    if (s_f) return true;
    FILE* f = fopen((std::string(ppu_vfs_root ? ppu_vfs_root : ".") + "/PS3_GAME/USRDIR/data/shipRes.dat").c_str(), "rb");
    if (!f) return false;
    if (!read_index(f, s_index)) { fclose(f); return false; }
    s_f = f;
    return true;
}

bool lair_res(const char* name, std::vector<uint8_t>* out)
{
    std::lock_guard<std::mutex> lk(s_mu);
    if (!open_archive()) return false;
    const uint32_t count = be32(s_index.data() + 4);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = s_index.data() + 16 + 24 * i;
        if (_stricmp((const char*)s_index.data() + be32(e), name)) continue;
        const uint64_t off = offset(e); const uint32_t size = be32(e + 16), packed = be32(e + 20);
        if (size > 64u << 20 || packed > 64u << 20) return false;
        std::vector<uint8_t> in(packed ? packed : size);
        if (_fseeki64(s_f, (long long)off, SEEK_SET) || fread(in.data(), 1, in.size(), s_f) != in.size()) return false;
        if (!packed) { out->swap(in); return true; }
        if (in.size() < 26 || memcmp(in.data(), "RCMP", 4)) return false;
        std::vector<uint8_t> decoded(size);
        z_stream z = {}; z.next_in = in.data() + 24; z.avail_in = (uInt)in.size() - 24; z.next_out = decoded.data(); z.avail_out = size;
        if (inflateInit(&z) != Z_OK) return false;
        const int r = inflate(&z, Z_FINISH); inflateEnd(&z);
        if (r != Z_STREAM_END || z.total_out != size) return false;
        out->swap(decoded);
        return true;
    }
    return false;
}

static void bc_colour(const uint8_t* b, uint8_t out[16][4], bool opaque)
{
    const uint32_t a = b[0] | b[1] << 8, c = b[2] | b[3] << 8; int p[4][4];
    const uint32_t v[2] = { a, c };
    for (int i = 0; i < 2; i++) { p[i][0] = (v[i] >> 11) * 255 / 31; p[i][1] = (v[i] >> 5 & 63) * 255 / 63; p[i][2] = (v[i] & 31) * 255 / 31; p[i][3] = 255; }
    for (int k = 0; k < 4; k++) {
        if (a > c || opaque) { p[2][k] = (2 * p[0][k] + p[1][k]) / 3; p[3][k] = (p[0][k] + 2 * p[1][k]) / 3; }
        else { p[2][k] = (p[0][k] + p[1][k]) / 2; p[3][k] = 0; }
    }
    for (int i = 0; i < 16; i++) { const int s = b[4 + i / 4] >> (i % 4 * 2) & 3; for (int k = 0; k < 4; k++) out[i][k] = (uint8_t)p[s][k]; }
}

bool lair_picture(const char* name, Picture* out)
{
    std::vector<uint8_t> h, d; const std::string n = name;
    if (!lair_res((n + ".texHdr").c_str(), &h) || h.size() < 0x54 || !lair_res((n + ".tex").c_str(), &d) || d.size() < 33) return false;
    const uint32_t fmt = be32(&h[0x40]); const int w = (int)be16(&h[0x4A]), ht = (int)be16(&h[0x4C]);
    if (!w || !ht || w > 4096 || ht > 4096) return false;
    const uint8_t* s = d.data() + 32; const size_t have = d.size() - 32;
    out->w = w; out->h = ht; out->rgba.assign((size_t)w * ht * 4, 255);
    uint8_t* o = out->rgba.data();
    if (fmt == 0xE || fmt == 0xF || fmt == 0x10) {
        const int bs = fmt == 0xE ? 8 : 16, bw = (w + 3) / 4, bh = (ht + 3) / 4;
        if (have < (size_t)bw * bh * bs) return false;
        for (int by = 0; by < bh; by++) for (int bx = 0; bx < bw; bx++) {
            const uint8_t* b = s + ((size_t)by * bw + bx) * bs; uint8_t px[16][4];
            bc_colour(b + bs - 8, px, bs == 16);
            if (fmt == 0xE) for (int i = 0; i < 16; i++) px[i][3] = 255;                /* (the game's own have no alpha in this format) */
            if (fmt == 0xF) for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)((b[i / 2] >> (i & 1) * 4 & 15) * 17);
            if (fmt == 0x10) {
                int a[8] = { b[0], b[1] }; for (int i = 1; i < 7; i++) a[i + 1] = b[0] > b[1] ? ((7 - i) * b[0] + i * b[1]) / 7 : i < 5 ? ((5 - i) * b[0] + i * b[1]) / 5 : i == 5 ? 0 : 255;
                uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << 8 * i;
                for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)a[bits >> 3 * i & 7];
            }
            for (int i = 0; i < 16; i++) { const int x = bx * 4 + i % 4, y = by * 4 + i / 4; if (x < w && y < ht) memcpy(o + ((size_t)y * w + x) * 4, px[i], 4); }
        }
        return true;
    }
    if (fmt == 2) {                                                             /* A8 R8 G8 B8 */
        if (have < (size_t)w * ht * 4) return false;
        for (size_t i = 0; i < (size_t)w * ht; i++) { o[4 * i] = s[4 * i + 1]; o[4 * i + 1] = s[4 * i + 2]; o[4 * i + 2] = s[4 * i + 3]; o[4 * i + 3] = s[4 * i]; }
        return true;
    }
    return false;
}
