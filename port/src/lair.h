/* Lair for PC: what the port's own files share. The runtime (sdk/) is C; everything it exports to us is here. */
#pragma once
#include "ppu_recomp.h"
#include <stdint.h>
#include <stddef.h>

extern "C" {
/* --- ps3recomp-ce scaffold --------------------------------------------------- */
uint32_t ppu_load_elf(const char* path);
void     ppu_recomp_register(void);
void     ppu_hle_init(void);
void     ppu_sysprx_register(void);
void     ppu_fs_register(void);
void     lv2_init_syscalls(void);
void     ps3_load_prx_modules(void);
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
void     ps3_host_quit(const char* why);
void     cellGame_init_from_paramsfo(const char* path);
extern uint8_t*    vm_base;
extern const char* ppu_vfs_root;
extern uint32_t    ppu_vm_size, g_ppu_main_stack_addr, g_ppu_main_stack_size;
extern int         g_sys_process_exit_called;
extern int32_t     g_sys_process_exit_code;
typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern ps3_guest_caller_fn g_ps3_guest_caller;
extern size_t  (*ps3_fs_read_hook)(const char* gpath, uint64_t off, uint8_t* buf, size_t want, size_t got);
extern int64_t (*ps3_fs_size_hook)(const char* gpath, int64_t host_size);

/* --- GCM and the window ------------------------------------------------------- */
void     cellGcmTickVBlank(void);
void     cellGcmTickFlip(void);
int      cellGcm_take_flip_pending(void);
void     cellGcm_rsx_process_fifo(void);
void*    cellGcm_fifo_kick_event(void);
unsigned cellGcm_flip_request_count(void);
int      rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
void     rsx_d3d12_backend_present(void);
int      rsx_d3d12_backend_pump_messages(void);
}

/* Guest memory, big-endian. */
static inline uint32_t g_r32(uint32_t ea) { uint32_t v; __builtin_memcpy(&v, vm_base + ea, 4); return __builtin_bswap32(v); }
static inline void     g_w32(uint32_t ea, uint32_t v) { v = __builtin_bswap32(v); __builtin_memcpy(vm_base + ea, &v, 4); }
static inline float    g_rf(uint32_t ea) { uint32_t v = g_r32(ea); float f; __builtin_memcpy(&f, &v, 4); return f; }
static inline void     g_wf(uint32_t ea, float f) { uint32_t v; __builtin_memcpy(&v, &f, 4); g_w32(ea, v); }

/* Component by type in a NODE's intrusive child list. */
static inline uint32_t g_part(uint32_t parent, uint32_t type)
{
    if (!parent) return 0;
    const uint32_t list = parent + 0x24;
    uint32_t n = g_r32(list);
    for (int i = 0; i < 100 && n && n != list; i++, n = g_r32(n)) {
        const uint32_t p = g_r32(n + 8);
        if (p && g_r32(p + 0x10) == type) return p;
    }
    return 0;
}

/* A hook that calls the game's own functions does it on a copy of the registers. The copy has to be the thread's current
 * context as long as it lives: the game's atomic writes look their reservation up there, and with the wrong context they
 * fail for ever (the thread spins on a free lock). */
extern "C" PPU_THREAD_LOCAL ppu_context* g_active_ctx;
struct GuestCall : ppu_context {
    ppu_context* const before;
    explicit GuestCall(const ppu_context* from) : ppu_context(*from), before(g_active_ctx) { g_active_ctx = this; }
    ~GuestCall() { g_active_ctx = before; }
    GuestCall(const GuestCall&) = delete; GuestCall& operator=(const GuestCall&) = delete;
};

/* Sets an environment variable the runtime reads, unless the user or Lair.ini already did. */
void lair_default_env(const char* name, const char* value);

void lair_crash_install(void);        /* crash.cpp: crash.txt and a minidump next to the game's data */
void lair_symbols(void);              /* loads the function names (dbghelp) once */
void lair_debug_start(void);          /* debug.cpp: developer tools */
void lair_joblist_install(void);     /* joblist.cpp: no endless wait for a lost job */
void lair_args_install(void);         /* game_args.cpp: the game's own start arguments */
void lair_picture_init(void);         /* picture.cpp: water shader polish */
void lair_clock_start(void);          /* frame_clock.cpp: window, vblank and the RSX command reader */
void lair_input_hle(void);            /* input.cpp: rumble; the pad and the actions are hooks (tools/hooks.py) */
bool lair_in_play(void);              /* a control context was evaluated within the last quarter second */
extern volatile long lair_ui_open;
