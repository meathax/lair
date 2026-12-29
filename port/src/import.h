/* The game's data, taken from the player's own disc: an image of it (.iso) or a folder with its files. Nothing of the
 * game comes with the port. launcher.cpp is the window for this.
 *
 * Afterwards the folder "data" beside the program holds disc\ (the files), EBOOT.elf (the program's data), save\, cache\. */
#pragma once
#include <stdint.h>
#include <atomic>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

struct ImportFile {
    std::wstring path;                                     /* PS3_GAME/USRDIR/... */
    uint64_t size = 0;
    std::vector<std::pair<uint64_t, uint64_t>> at;         /* in an image: offset, bytes (a large file is in pieces) */
    std::filesystem::path from;                            /* in a folder */
};
struct ImportDisc {
    std::filesystem::path source;
    bool image = false;
    std::vector<uint8_t> key;                              /* 16 bytes for an image that is still encrypted, else empty */
    std::vector<std::pair<uint32_t, uint32_t>> plain;      /* its sectors that are not */
    std::vector<ImportFile> files;
    uint64_t total = 0;
};
struct ImportProgress { std::atomic<uint64_t> done{0}, total{0}; std::atomic<bool> cancel{false}; };

bool import_ready(const std::filesystem::path& data);                                        /* is the game there? */
bool import_open(const std::filesystem::path& source, ImportDisc* disc, std::string* why);    /* is this the right disc? */
bool import_whole(const ImportDisc& disc, std::string* why);                                  /* and are all its files there? */

/* data\EBOOT.elf: the disc's program file is encrypted. Taken from beside the image if the player has opened it before,
 * or opened by RPCS3 (`helper`: rpcs3.exe or an EBOOT.elf the player chose; or found by itself). *ask: neither was found. */
bool import_program(const std::filesystem::path& data, const ImportDisc& disc, const std::filesystem::path& helper, bool* ask, std::string* why, const std::atomic<bool>* cancel = nullptr);
bool import_files(const std::filesystem::path& data, const ImportDisc& disc, ImportProgress* progress, std::string* why);
