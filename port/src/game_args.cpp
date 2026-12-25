/* Lair reads its start arguments from USRDIR/defaultArguments.txt, one NAME=value per line (the disc's file starts the
 * main menu: STARTLEVEL=__mainmenu__). LAIR_ARGS replaces them without touching the installed file; ';' separates lines:
 *     LAIR_ARGS=STARTLEVEL=desert_2;BLOOD=1;DBG=1
 * Level names are in the game's list at 0x00B401C8 (asylia_1, bridge_2, desert_2, maelstrom_1...). */
#include "lair.h"
#include <stdio.h>
#include <stdlib.h>
#include <string>

static std::string s_args;
static size_t  (*s_next_read)(const char*, uint64_t, uint8_t*, size_t, size_t);
static int64_t (*s_next_size)(const char*, int64_t);

static bool is_args(const char* p) { const char* n = strstr(p, "defaultArguments.txt"); return n && !n[20]; }

static size_t read_hook(const char* p, uint64_t off, uint8_t* buf, size_t want, size_t got)
{
    if (!is_args(p)) return s_next_read ? s_next_read(p, off, buf, want, got) : got;
    if (off >= s_args.size()) return 0;
    const size_t n = s_args.size() - (size_t)off < want ? s_args.size() - (size_t)off : want;
    memcpy(buf, s_args.data() + off, n);
    return n;
}
static int64_t size_hook(const char* p, int64_t n)
{
    if (is_args(p)) return (int64_t)s_args.size();
    return s_next_size ? s_next_size(p, n) : n;
}

void lair_args_install(void)
{
    const char* e = getenv("LAIR_ARGS");
    if (!e || !*e) return;
    for (const char* c = e; *c; c++) { if (*c == ';') s_args += "\r\n"; else s_args += *c; }
    s_args += "\r\n";
    s_next_read = ps3_fs_read_hook; s_next_size = ps3_fs_size_hook;
    ps3_fs_read_hook = read_hook; ps3_fs_size_hook = size_hook;
    fprintf(stderr, "[lair] start arguments: %s\n", e);
}
