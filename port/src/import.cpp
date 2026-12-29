#include "import.h"
#include "archive.h"
#include <windows.h>
#include <bcrypt.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <algorithm>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <stdio.h>
#include <string.h>
#include <wctype.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace fs = std::filesystem;
static const char    TITLE[] = "BCUS98112";
static const uint8_t ELF_SHA1[20] = { 0x1A,0x82,0x82,0x75,0xD3,0x40,0x64,0x18,0x2E,0xAA,0x8A,0xAE,0x0E,0xC5,0x2C,0x2C,0x8E,0x9E,0xE9,0x39 };
static const uint64_t ELF_SIZE = 15119608;
static const wchar_t  BIG[] = L"PS3_GAME/USRDIR/data/shipRes.dat", BOOT[] = L"PS3_GAME/USRDIR/EBOOT.BIN", SFO[] = L"PS3_GAME/PARAM.SFO";
enum { SECTOR = 2048 };

/* --- files ---------------------------------------------------------------------------------------------------------- */

struct File {
    HANDLE h = INVALID_HANDLE_VALUE;
    File() {}
    File(const fs::path& p, bool write) { h = CreateFileW(p.c_str(), write ? GENERIC_WRITE | DELETE : GENERIC_READ, FILE_SHARE_READ, NULL, write ? CREATE_ALWAYS : OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL); }
    ~File() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    File(const File&) = delete; File& operator=(const File&) = delete;
    explicit operator bool() const { return h != INVALID_HANDLE_VALUE; }
    uint64_t size() const { LARGE_INTEGER n; return GetFileSizeEx(h, &n) ? (uint64_t)n.QuadPart : 0; }
    bool read(uint64_t at, void* to, size_t n) const
    {
        for (uint8_t* p = (uint8_t*)to; n;) {
            OVERLAPPED o = {}; o.Offset = (DWORD)at; o.OffsetHigh = (DWORD)(at >> 32); DWORD got = 0;
            if (!ReadFile(h, p, (DWORD)std::min<size_t>(n, 64u << 20), &got, &o) || !got) return false;
            p += got; at += got; n -= got;
        }
        return true;
    }
    bool write(const void* from, size_t n) const { DWORD did = 0; return WriteFile(h, from, (DWORD)n, &did, NULL) && did == n; }
    void reserve(uint64_t n) const { LARGE_INTEGER s, z = {}; s.QuadPart = (LONGLONG)n; if (SetFilePointerEx(h, s, NULL, FILE_BEGIN)) SetEndOfFile(h); SetFilePointerEx(h, z, NULL, FILE_BEGIN); }
};

static bool sha1(const std::vector<uint8_t>& d, uint8_t out[20])
{ return BCryptHash(BCRYPT_SHA1_ALG_HANDLE, NULL, 0, (PUCHAR)d.data(), (ULONG)d.size(), out, 20) >= 0; }
static bool right_elf(const std::vector<uint8_t>& d) { uint8_t h[20]; return d.size() == ELF_SIZE && sha1(d, h) && !memcmp(h, ELF_SHA1, 20); }
static bool slurp(const fs::path& p, std::vector<uint8_t>* d, uint64_t limit = 64u << 20)
{ File f(p, false); if (!f || f.size() > limit) return false; d->resize((size_t)f.size()); return d->empty() || f.read(0, d->data(), d->size()); }

/* --- the image --------------------------------------------------------------------------------------------------------- */

static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t be32(const uint8_t* p) { return p[3] | p[2] << 8 | p[1] << 16 | (uint32_t)p[0] << 24; }

/* Sectors of a disc as pressed are encrypted one by one (AES-128, chained inside the sector, started from its number),
 * except in the ranges listed in the first sector. */
struct Aes {
    BCRYPT_ALG_HANDLE alg = NULL; BCRYPT_KEY_HANDLE key = NULL;
    Aes() {}
    ~Aes() { if (key) BCryptDestroyKey(key); if (alg) BCryptCloseAlgorithmProvider(alg, 0); }
    Aes(const Aes&) = delete; Aes& operator=(const Aes&) = delete;
    bool open(const std::vector<uint8_t>& k)
    {
        return BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0) >= 0 && BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof BCRYPT_CHAIN_MODE_CBC, 0) >= 0 &&
               BCryptGenerateSymmetricKey(alg, &key, NULL, 0, (PUCHAR)k.data(), (ULONG)k.size(), 0) >= 0;
    }
    bool sector(uint32_t n, uint8_t* d) const
    { uint8_t iv[16] = {}; ULONG did; iv[12] = (uint8_t)(n >> 24); iv[13] = (uint8_t)(n >> 16); iv[14] = (uint8_t)(n >> 8); iv[15] = (uint8_t)n; return BCryptDecrypt(key, d, SECTOR, NULL, iv, 16, d, SECTOR, &did, 0) >= 0; }
};
struct Image {
    File f; Aes aes; const ImportDisc& d; bool ok;
    Image(const ImportDisc& disc) : f(disc.source, false), d(disc) { ok = (bool)f && (d.key.empty() || aes.open(d.key)); }
    bool is_plain(uint32_t s) const { for (const auto& r : d.plain) if (s >= r.first && s <= r.second) return true; return false; }
    /* `at` starts a sector; `to` has room for whole sectors */
    bool read(uint64_t at, uint8_t* to, size_t n) const
    {
        const size_t whole = d.key.empty() ? n : (n + SECTOR - 1) / SECTOR * SECTOR;
        if (!f.read(at, to, whole)) return false;
        if (!d.key.empty()) for (size_t i = 0; i < whole; i += SECTOR) { const uint32_t s = (uint32_t)((at + i) / SECTOR); if (!is_plain(s) && !aes.sector(s, to + i)) return false; }
        return true;
    }
};

static bool list_image(ImportDisc* d, std::string* why)
{
    Image im(*d); if (!im.ok) { *why = "The image could not be opened."; return false; }
    const uint64_t size = im.f.size(); std::vector<uint8_t> v(SECTOR), pick; bool wide = false;
    for (uint32_t s = 16; s < 64; s++) {
        if (!im.f.read((uint64_t)s * SECTOR, v.data(), SECTOR) || memcmp(&v[1], "CD001", 5) || v[0] == 255) break;
        if (v[0] == 1 && pick.empty()) pick = v;
        if (v[0] == 2 && v[88] == '%' && v[89] == '/') { pick = v; wide = true; }             /* the names as written, not shortened */
    }
    if (pick.empty()) { *why = "This file is not a disc image."; return false; }
    struct Dir { std::wstring path; uint32_t at, size; }; std::vector<Dir> todo{ { L"", le32(&pick[158]), le32(&pick[166]) } };
    size_t seen = 0; bool pressed = false;
    while (!todo.empty()) {
        const Dir dir = todo.back(); todo.pop_back(); if (++seen > 4096 || dir.size > 16u << 20) { *why = "The image is damaged."; return false; }
        std::vector<uint8_t> b((dir.size + SECTOR - 1) / SECTOR * SECTOR); if (!im.read((uint64_t)dir.at * SECTOR, b.data(), b.size())) { *why = "The image is not complete."; return false; }
        ImportFile file; bool more = false;
        for (size_t p = 0; p < dir.size;) {
            const uint32_t n = b[p]; if (!n) { p = (p / SECTOR + 1) * SECTOR; continue; }
            if (n < 34 || p + n > dir.size || 33u + b[p + 32] > n) {
                if (dir.path.empty()) { *why = "The image is damaged."; return false; }
                pressed = true; todo.clear(); break;
            }
            const uint8_t* r = &b[p]; p += n; const uint32_t len = r[32], at = le32(r + 2), bytes = le32(r + 10); if (len == 1 && r[33] <= 1) continue;
            std::wstring name; if (wide) for (uint32_t i = 0; i + 1 < len; i += 2) name += (wchar_t)(r[33 + i] << 8 | r[34 + i]); else for (uint32_t i = 0; i < len; i++) name += (wchar_t)r[33 + i];
            if (const size_t semi = name.find(L';'); semi != std::wstring::npos) name.resize(semi);
            if (name.empty() || name == L"." || name == L".." || name.find(L'\0') != std::wstring::npos || name.find_first_of(L"/\\:*?\"<>|") != std::wstring::npos ||
                (more && (name != fs::path(file.path).filename() || (r[25] & 2)))) { *why = "The image is damaged."; return false; }
            const std::wstring path = dir.path.empty() ? name : dir.path + L"/" + name;
            if (r[25] & 2) { todo.push_back({ path, at, bytes }); continue; }
            if (!more) { file = ImportFile(); file.path = path; }
            if ((uint64_t)at * SECTOR + bytes > size) { *why = "The image is not complete: it ends before its last file does."; return false; }
            file.at.push_back({ (uint64_t)at * SECTOR, bytes }); file.size += bytes; more = (r[25] & 0x80) != 0;
            if (!more) d->files.push_back(file);
        }
        if (more && !pressed) { *why = "The image is missing part of a file."; return false; }
    }
    if (pressed) { *why = "locked"; return false; }
    return true;
}

static bool list_folder(ImportDisc* d, std::string* why)
{
    std::error_code ec; const fs::path root = d->source;
    for (fs::recursive_directory_iterator i(root / L"PS3_GAME", ec), e; !ec && i != e; i.increment(ec)) {
        if (!i->is_regular_file(ec)) { if (ec) break; continue; }
        ImportFile f; f.from = i->path(); f.path = f.from.lexically_relative(root).generic_wstring();
        f.size = i->file_size(ec); if (ec) break;
        d->files.push_back(f);
    }
    if (ec) { *why = "Some of the game's files could not be read."; return false; }
    if (d->files.empty()) { *why = "There is no game in this folder. Choose the one that holds PS3_GAME."; return false; }
    if (fs::exists(root / L"PS3_DISC.SFB", ec)) { ImportFile f; f.from = root / L"PS3_DISC.SFB"; f.path = L"PS3_DISC.SFB"; f.size = fs::file_size(f.from, ec); d->files.push_back(f); }
    if (ec) { *why = "The disc information file could not be read."; return false; }
    return true;
}

static const ImportFile* find(const ImportDisc& d, const wchar_t* path) { for (const auto& f : d.files) if (!_wcsicmp(f.path.c_str(), path)) return &f; return nullptr; }
static bool get(const ImportDisc& d, const ImportFile& f, std::vector<uint8_t>* out)
{
    if (f.size > 64u << 20) return false;
    if (!d.image) return slurp(f.from, out);
    Image im(d); if (!im.ok) return false;
    out->clear();
    for (const auto& p : f.at) { const size_t o = out->size(); out->resize(o + (size_t)((p.second + SECTOR - 1) / SECTOR * SECTOR)); if (!im.read(p.first, out->data() + o, (size_t)p.second)) return false; out->resize(o + (size_t)p.second); }
    return true;
}

/* A text of PARAM.SFO. */
static std::string sfo(const std::vector<uint8_t>& d, const char* key)
{
    if (d.size() < 20 || memcmp(d.data(), "\0PSF", 4)) return "";
    const uint32_t keys = le32(&d[8]), data = le32(&d[12]), n = le32(&d[16]);
    for (uint32_t i = 0; i < n && 36ull + 16 * i <= d.size(); i++) {
        const uint8_t* e = &d[20 + 16 * i]; const uint64_t k = (uint64_t)keys + (e[0] | e[1] << 8), v = (uint64_t)data + le32(e + 12); const uint32_t len = le32(e + 4);
        if (k + strlen(key) + 1 > d.size() || v + len > d.size() || strcmp((const char*)&d[(size_t)k], key)) continue;
        return std::string((const char*)&d[(size_t)v], strnlen((const char*)&d[(size_t)v], len));
    }
    return "";
}

static std::string title_id(const std::vector<uint8_t>& info)
{
    auto id = sfo(info, "TITLE_ID");
    id.erase(std::remove(id.begin(), id.end(), '-'), id.end());
    return id;
}

/* The key of an encrypted image, beside it: 16 bytes, or 32 hexadecimal digits, in NAME.dkey / NAME.key. */
static bool image_key(ImportDisc* d)
{
    for (const wchar_t* e : { L".dkey", L".key" }) {
        fs::path p = d->source; p.replace_extension(e); std::vector<uint8_t> b, k; if (!slurp(p, &b, 4096)) continue;
        if (b.size() == 16) { d->key = b; return true; }
        std::string hex; for (uint8_t c : b) if (isxdigit(c)) hex += (char)c;
        if (hex.size() != 32) continue;
        for (int i = 0; i < 16; i++) k.push_back((uint8_t)strtoul(hex.substr(i * 2, 2).c_str(), nullptr, 16));
        d->key = k; return true;
    }
    return false;
}

/* An encrypted image keeps its folders and PARAM.SFO open; the program file is the first thing that is not. */
static bool program_open(const ImportDisc& d, const ImportFile& boot)
{
    uint8_t b[SECTOR] = {}; Image im(d);
    return im.ok && im.read(boot.at[0].first, b, (size_t)std::min<uint64_t>(boot.at[0].second, SECTOR)) && (!memcmp(b, "SCE\0", 4) || !memcmp(b, "\x7F" "ELF", 4));
}

bool import_open(const fs::path& source, ImportDisc* d, std::string* why)
{
    static const char* const locked = "This image is still encrypted. Put its key file (.dkey) beside it under the same name, or choose a decrypted image.";
    *d = ImportDisc(); d->source = source; std::error_code ec;
    if (fs::is_directory(source, ec)) {
        d->source = fs::absolute(source, ec);
        while (!fs::is_directory(d->source / L"PS3_GAME", ec)) {      /* a folder inside it will do as well */
            const auto parent = d->source.parent_path();
            if (parent == d->source) { *why = "There is no game in this folder. Choose the one that holds PS3_GAME."; return false; }
            d->source = parent;
        }
        if (!list_folder(d, why)) return false;
    } else {
        d->image = true;
        { File f(source, false); std::vector<uint8_t> b(SECTOR); if (!f) { *why = "The file could not be opened."; return false; } if (!f.read(0, b.data(), SECTOR)) { *why = "This file is not a disc image."; return false; }
          const uint32_t n = be32(b.data()); if (n && n < 128) for (uint32_t i = 0; i < n; i++) d->plain.push_back({ be32(&b[8 + 8 * i]), be32(&b[12 + 8 * i]) }); }
        if (!list_image(d, why)) {
            if (*why != "locked") return false;
            d->files.clear(); if (d->plain.empty() || !image_key(d) || !list_image(d, why)) { *why = locked; return false; }
        }
    }
    const ImportFile *s = find(*d, SFO), *b, *big; std::vector<uint8_t> t;
    if (!s) { *why = "This is not a PlayStation 3 disc of Lair."; return false; }
    if (!get(*d, *s, &t)) { *why = "The disc's files could not be read."; return false; }
    std::string id = title_id(t);
    if (d->image && d->key.empty() && id.empty()) {              /* the folders are open, the files are not */
        d->files.clear(); if (d->plain.empty() || !image_key(d) || !list_image(d, why)) { *why = locked; return false; }
        s = find(*d, SFO); if (!s || !get(*d, *s, &t)) { *why = locked; return false; }
        id = title_id(t); if (id.empty()) { *why = "The key file beside this image does not open it."; return false; }
    }
    if (id != TITLE) {
        const std::string name = sfo(t, "TITLE");
        *why = name == "Lair" ? "This is Lair, but another edition (" + id + "). The port is made from the American disc, BCUS98112." : "This is another game" + (name.empty() ? std::string() : ": " + name) + "."; return false;
    }
    b = find(*d, BOOT); big = find(*d, BIG);
    if (!b || !b->size || !big || !big->size) { *why = "The game's files are not complete."; return false; }
    if (d->image && !program_open(*d, *b)) {
        if (!d->key.empty()) { *why = "The key file beside this image does not open it."; return false; }
        d->files.clear(); if (d->plain.empty() || !image_key(d) || !list_image(d, why)) { *why = locked; return false; }
        b = find(*d, BOOT);
        if (!b || !b->size || !program_open(*d, *b)) { *why = "The key file beside this image does not open it."; return false; }
    }
    if (!d->image && !lair_archive_valid(big->from.c_str())) { *why = "The game's shipRes.dat is incomplete or damaged."; return false; }
    d->files.erase(std::remove_if(d->files.begin(), d->files.end(), [](const ImportFile& f) { return _wcsnicmp(f.path.c_str(), L"PS3_GAME/", 9) && _wcsicmp(f.path.c_str(), L"PS3_DISC.SFB"); }), d->files.end());   /* (not the console's system update) */
    for (const auto& f : d->files) d->total += f.size;
    return true;
}

/* All files of USRDIR but the program, whose size depends on whether it is still encrypted, add up to this on the disc. */
bool import_whole(const ImportDisc& d, std::string* why)
{
    uint64_t n = 0; for (const auto& f : d.files) if (!_wcsnicmp(f.path.c_str(), L"PS3_GAME/USRDIR/", 16) && _wcsicmp(f.path.c_str(), BOOT)) n += f.size;
    if (n >= 24414537484ull) return true;
    *why = "Some of the game's files are missing or cut short. Copy the disc again."; return false;
}

/* --- the program file --------------------------------------------------------------------------------------------------- */

static bool save_elf(const fs::path& data, const std::vector<uint8_t>& d, std::string* why)
{
    const fs::path part = data / L"EBOOT.part"; { File f(part, true); if (!f || !f.write(d.data(), d.size())) { *why = "Could not write to the folder of the game. Move Lair to a folder of your own and try again."; return false; } }
    if (MoveFileExW(part.c_str(), (data / L"EBOOT.elf").c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    *why = "Could not install EBOOT.elf. Close programs using it and try again.";
    DeleteFileW(part.c_str());
    return false;
}

static std::vector<fs::path> find_rpcs3(const fs::path& near_to)
{
    std::vector<fs::path> out; std::error_code ec; const auto add = [&](const fs::path& p) { if (fs::is_regular_file(p, ec) && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p); };
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32W e = { sizeof e };
    if (snap != INVALID_HANDLE_VALUE) {
        for (BOOL k = Process32FirstW(snap, &e); k; k = Process32NextW(snap, &e)) if (!_wcsicmp(e.szExeFile, L"rpcs3.exe")) {
            const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID); wchar_t p[1024]; DWORD n = 1024; if (h && QueryFullProcessImageNameW(h, 0, p, &n)) add(p); if (h) CloseHandle(h); }
        CloseHandle(snap);
    }
    for (fs::path p = near_to; ; p = p.parent_path()) { add(p / L"rpcs3.exe"); add(p / L"rpcs3" / L"rpcs3.exe"); if (p == p.parent_path()) break; }
    std::vector<fs::path> dirs; wchar_t w[MAX_PATH]; const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; i++) if (drives >> i & 1) { const std::wstring r = std::wstring(1, (wchar_t)(L'A' + i)) + L":\\"; if (GetDriveTypeW(r.c_str()) == DRIVE_FIXED) for (const wchar_t* s : { L"", L"Games", L"Emulators", L"Emulation", L"Emulation\\tools" }) dirs.push_back(fs::path(r) / s); }
    for (int c : { CSIDL_DESKTOPDIRECTORY, CSIDL_PERSONAL, CSIDL_PROGRAM_FILES, CSIDL_LOCAL_APPDATA, CSIDL_APPDATA, CSIDL_PROFILE }) if (SHGetFolderPathW(NULL, c, NULL, 0, w) == S_OK) { dirs.push_back(w); if (c == CSIDL_PROFILE) dirs.push_back(fs::path(w) / L"Downloads"); if (c == CSIDL_LOCAL_APPDATA) dirs.push_back(fs::path(w) / L"Programs"); }
    for (const auto& d : dirs) for (fs::directory_iterator i(d, fs::directory_options::skip_permission_denied, ec), end; !ec && i != end; i.increment(ec)) {
        std::wstring n = i->path().filename().wstring(); for (wchar_t& c : n) c = towlower(c); if (n.find(L"rpcs3") != std::wstring::npos) add(i->is_directory(ec) ? i->path() / L"rpcs3.exe" : n == L"rpcs3.exe" ? i->path() : fs::path());
    }
    return out;
}

static bool with_rpcs3(const fs::path& exe, const fs::path& data, const std::vector<uint8_t>& boot, std::vector<uint8_t>* elf, const std::atomic<bool>* cancel)
{
    /* a folder that this call has made: nothing else may be removed at the end */
    std::error_code ec; const fs::path dir = data / (L"decrypt." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64())); if (!fs::create_directory(dir, ec)) return false;
    bool put; { File f(dir / L"EBOOT.BIN", true); put = f && f.write(boot.data(), boot.size()); } if (!put) { fs::remove_all(dir, ec); return false; }
    std::wstring cmd = L"\"" + exe.wstring() + L"\" --decrypt \"" + (dir / L"EBOOT.BIN").wstring() + L"\""; STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi = {};
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    if (CreateProcessW(exe.c_str(), cmd.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, exe.parent_path().c_str(), &si, &pi)) {
        DWORD r = WAIT_TIMEOUT; for (const ULONGLONG t = GetTickCount64(); r == WAIT_TIMEOUT && GetTickCount64() - t < 60000 && !(cancel && *cancel);) r = WaitForSingleObject(pi.hProcess, 100);
        if (r != WAIT_OBJECT_0) { TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, 5000); }
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    const bool ok = slurp(dir / L"EBOOT.elf", elf) && right_elf(*elf); fs::remove_all(dir, ec); return ok;
}

bool import_program(const fs::path& data, const ImportDisc& d, const fs::path& helper, bool* ask, std::string* why, const std::atomic<bool>* cancel)
{
    *ask = false; std::error_code ec; std::vector<uint8_t> b, boot; fs::create_directories(data, ec);
    if (slurp(data / L"EBOOT.elf", &b) && right_elf(b)) return true;
    const ImportFile* f = find(d, BOOT); if (!f || !get(d, *f, &boot)) { *why = "The disc's program file could not be read."; return false; }
    if (right_elf(boot)) return save_elf(data, boot, why);                                   /* a dump that came opened */
    std::vector<fs::path> elfs, tools; const fs::path base = d.image ? d.source.parent_path() : d.source; wchar_t me[1024]; GetModuleFileNameW(NULL, me, 1024);
    if (!helper.empty()) { std::wstring n = helper.filename().wstring(); for (wchar_t& c : n) c = towlower(c); if (n.find(L".exe") != std::wstring::npos) tools.push_back(helper); else elfs.push_back(helper); }
    for (const fs::path& p : { base, base / L"PS3_GAME" / L"USRDIR", fs::path(me).parent_path() }) elfs.push_back(p / L"EBOOT.elf");
    for (const auto& p : elfs) if (slurp(p, &b) && right_elf(b)) return save_elf(data, b, why);
    if (tools.empty() && helper.empty()) tools = find_rpcs3(base);
    for (const auto& t : tools) { if (cancel && *cancel) break; if (with_rpcs3(t, data, boot, &b, cancel)) return save_elf(data, b, why); }
    *ask = true;
    *why = helper.empty() ? "" : tools.empty() ? "This is not the opened program file of this disc." : "RPCS3 could not open the program file. A newer version may.";
    return false;
}

/* --- all the files ---------------------------------------------------------------------------------------------------------- */

static bool disc_ready(const fs::path& disc)
{
    std::vector<uint8_t> info;
    return slurp(disc / SFO, &info) && title_id(info) == TITLE && lair_archive_valid((disc / BIG).c_str());
}

bool import_ready(const fs::path& data)
{
    std::vector<uint8_t> elf;
    return disc_ready(data / L"disc") && slurp(data / L"EBOOT.elf", &elf, ELF_SIZE) && right_elf(elf);
}

/* One thread reads and opens, this one writes. Buffers live only for the import
 * so 32 MB does not stay allocated once the game starts. */
struct CopyPool {
    enum { N = 4, PIECE = 8 << 20 };
    struct Buf { std::vector<uint8_t> d; size_t n = 0; };
    Buf buf[N];
    CopyPool() { for (auto& b : buf) b.d.resize(PIECE); }
};
static bool copy_out(const Image& im, const ImportFile& f, const fs::path& to, CopyPool& pool, ImportProgress* p, std::string* why)
{
    enum { N = CopyPool::N, PIECE = CopyPool::PIECE }; auto& buf = pool.buf;
    File out(to, true); if (!out) { *why = "Could not write to the folder of the game."; return false; }
    out.reserve(f.size);
    std::mutex m; std::condition_variable cv; int full = 0; bool end = false, bad = false, stop = false;
    std::thread reader([&] {
        int w = 0;
        for (const auto& e : f.at) for (uint64_t o = 0; o < e.second; o += PIECE) {
            { std::unique_lock<std::mutex> l(m); cv.wait(l, [&] { return full < N || stop; }); if (stop) return; }
            CopyPool::Buf& b = buf[w]; b.n = (size_t)std::min<uint64_t>(PIECE, e.second - o); const bool ok = im.read(e.first + o, b.d.data(), b.n);
            std::lock_guard<std::mutex> l(m); if (!ok) { bad = end = true; cv.notify_all(); return; }
            full++; w = (w + 1) % N; cv.notify_all();
        }
        std::lock_guard<std::mutex> l(m); end = true; cv.notify_all();
    });
    bool ok = true;
    for (int r = 0; ok; r = (r + 1) % N) {
        { std::unique_lock<std::mutex> l(m); cv.wait(l, [&] { return full || end; }); if (!full) break; }
        if (!out.write(buf[r].d.data(), buf[r].n)) { ok = false; *why = GetLastError() == ERROR_DISK_FULL ? "The drive is full." : "Could not write to the folder of the game."; }
        p->done += buf[r].n; if (p->cancel) { ok = false; why->clear(); }
        std::lock_guard<std::mutex> l(m); full--; if (!ok) stop = true; cv.notify_all();
    }
    { std::lock_guard<std::mutex> l(m); stop = true; cv.notify_all(); } reader.join();
    if (ok && bad) { ok = false; *why = "The image could not be read to its end."; }
    return ok;
}

static DWORD CALLBACK on_copy(LARGE_INTEGER, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID user)
{ auto* c = (std::pair<ImportProgress*, uint64_t>*)user; c->first->done = c->second + (uint64_t)done.QuadPart; return c->first->cancel ? PROGRESS_CANCEL : PROGRESS_CONTINUE; }

/* A virus scanner or a backup program may have one of the new files open for a moment, and then Windows refuses to rename
 * the folder. That must not cost the player the whole copy. */
static bool move_folder(const fs::path& from, const fs::path& to, const std::atomic<bool>* cancel)
{
    for (const ULONGLONG t = GetTickCount64();; Sleep(250)) {
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) return true;
        const DWORD e = GetLastError();
        if ((e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) || GetTickCount64() - t > 15000 || (cancel && *cancel)) return false;
    }
}

static bool holds(const fs::path& folder, fs::path p)              /* is p the folder, or inside it? */
{
    std::error_code ec; for (p = fs::absolute(p, ec);; p = p.parent_path()) { if (fs::equivalent(p, folder, ec)) return true; if (p == p.parent_path()) return false; }
}

/* A staging folder keeps this file, open, for as long as it is being filled. One that can be opened was left by a copy
 * that was ended from outside: that folder goes. It goes last, so that a removal cut short is taken up again. Any other
 * folder of that name stays, and so does the one the player has chosen to import from: *left names what takes up space. */
static const wchar_t FILLING[] = L"unfinished";
static void remove_marked(const fs::path& p)
{
    const HANDLE h = CreateFileW((p / FILLING).c_str(), DELETE, 0, NULL, OPEN_EXISTING, 0, NULL); if (h == INVALID_HANDLE_VALUE) return;
    std::error_code e; for (fs::directory_iterator i(p, e), end; !e && i != end; i.increment(e)) if (std::error_code not_now; i->path().filename() != FILLING) fs::remove_all(i->path(), not_now);
    CloseHandle(h); fs::remove_all(p, e);
}
/* An installation holds nothing else at its top. A folder that does is the player's own, and is kept. */
static bool only_ours(const fs::path& disc)
{
    std::error_code ec; fs::directory_iterator i(disc, ec), end;
    for (; !ec && i != end; i.increment(ec)) { const std::wstring n = i->path().filename().wstring(); if (_wcsicmp(n.c_str(), L"PS3_GAME") && _wcsicmp(n.c_str(), L"PS3_DISC.SFB") && n != FILLING) return false; }
    return !ec;
}
static void remove_leftovers(const fs::path& data, const ImportDisc& d, std::string* left)
{
    std::error_code ec; std::vector<fs::path> found;
    for (fs::directory_iterator i(data, ec), end; !ec && i != end; i.increment(ec)) {
        const std::wstring n = i->path().filename().wstring();
        if ((!_wcsnicmp(n.c_str(), L"disc.part", 9) || !_wcsnicmp(n.c_str(), L"disc.previous", 13)) && !holds(i->path(), d.source)) found.push_back(i->path());
    }
    for (const auto& p : found) {
        remove_marked(p);
        if (fs::exists(p, ec)) *left += (left->empty() ? "data\\" : ", data\\") + p.filename().string();
    }
}

bool import_files(const fs::path& data, const ImportDisc& d, ImportProgress* p, std::string* why)
{
    std::error_code ec; const fs::path disc = data / L"disc"; p->total = d.total; p->done = 0;
    if (d.files.empty()) { *why = "There are no game files to install."; return false; }
    if (d.image && holds(disc, d.source)) { *why = "Your disc image is in the folder that the game is installed to (" + disc.string() + "). Move it somewhere else and choose it again."; return false; }
    std::string left; remove_leftovers(data, d, &left);
    /* An existing staging directory can be the user's source. Only clean up
     * a directory that this invocation actually created. */
    fs::path part = data / L"disc.part", previous = data / L"disc.previous";
    for (unsigned i = 1; fs::exists(part, ec) || (!ec && fs::exists(previous, ec)); ++i) {
        part = data / (L"disc.part." + std::to_wstring(i));
        previous = data / (L"disc.previous." + std::to_wstring(i));
    }
    if (ec || !fs::create_directories(part, ec)) { *why = "Could not write to the folder of the game. Move Lair to a folder of your own and try again."; return false; }
    auto filling = std::make_unique<File>(part / FILLING, true);
    bool links = !d.image;                                 /* files on the same drive need no second copy */
    if (links) { const fs::path probe = part / L"probe"; links = CreateHardLinkW(probe.c_str(), d.files[0].from.c_str(), NULL) != 0; DeleteFileW(probe.c_str()); }
    {
        const uint64_t want = (links ? 0 : d.total) + (1ull << 30);        /* the game writes copies of what it loads */
        ULARGE_INTEGER room; if (GetDiskFreeSpaceExW(data.c_str(), &room, NULL, NULL) && room.QuadPart < want) {
            char t[160]; snprintf(t, sizeof t, "The game needs %.0f GB of free space on this drive; there are %.1f GB.", (double)want / 1e9 + .5, (double)room.QuadPart / 1e9); *why = t;
            if (!left.empty()) *why += " Left from an earlier try, delete it to free space: " + left + ".";
            filling.reset(); fs::remove_all(part, ec); return false; }
    }
    bool ok = true; std::unique_ptr<Image> im; std::unique_ptr<CopyPool> pool;
    if (d.image) { im = std::make_unique<Image>(d); if (!im->ok) { *why = "The image could not be opened."; ok = false; } else pool = std::make_unique<CopyPool>(); }
    for (size_t i = 0; ok && i < d.files.size(); i++) {
        const ImportFile& f = d.files[i]; const fs::path to = part / f.path; fs::create_directories(to.parent_path(), ec); const uint64_t before = p->done;
        if (im) ok = copy_out(*im, f, to, *pool, p, why);
        else if (!links || !CreateHardLinkW(to.c_str(), f.from.c_str(), NULL)) {
            std::pair<ImportProgress*, uint64_t> c{ p, before };
            if (!CopyFileExW(f.from.c_str(), to.c_str(), on_copy, &c, NULL, 0)) { const DWORD e = GetLastError(); ok = false; *why = p->cancel ? "" : e == ERROR_DISK_FULL ? "The drive is full." : "A file could not be copied: " + f.from.filename().string(); }
            else SetFileAttributesW(to.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
        if (ok) p->done = before + f.size;
        if (p->cancel) { ok = false; why->clear(); }
    }
    if (ok && !disc_ready(part)) { ok = false; *why = "The copied PARAM.SFO or shipRes.dat is incomplete or damaged."; }
    if (ok && p->cancel) { ok = false; why->clear(); }
    filling.reset(); if (ok) DeleteFileW((part / FILLING).c_str());        /* (an open file would keep the folder from being renamed) */
    if (ok) {
        /* Keep the old installation until the complete replacement is in place. */
        const bool replacing = fs::exists(disc, ec);
        if (ec || (replacing && !move_folder(disc, previous, &p->cancel))) ok = false;
        else if (!move_folder(part, disc, &p->cancel)) {
            if (replacing) move_folder(previous, disc, nullptr);
            ok = false;
        } else if (replacing && only_ours(previous)) {
            { File mark(previous / FILLING, true); }           /* cut short, the removal goes on at the next import */
            remove_marked(previous);
        }
        if (!ok) *why = p->cancel ? "" : "Could not finish the game's folder. Close other programs that use it and try again.";
    }
    if (!ok) fs::remove_all(part, ec);
    return ok;
}
