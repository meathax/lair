/* Lair.exe --prepare --game=DISC [--program=RPCS3_OR_ELF] --data=FOLDER
 *
 * The import of launcher.cpp without its window, for a game launcher: `progress 0.4 text` lines, a reason in plain words
 * at the end when it fails, and the import never asks. A game that is already there is left as it is, disc or no disc. */
#include "launcher.h"
#include "import.h"
#include <windows.h>
#include <stdio.h>
#include <thread>

namespace fs = std::filesystem;

static int say(int code, const char* input, const std::string& why)
{
    if (input) printf("wrong-input %s ", input);
    printf("%s\n", why.c_str()); fflush(stdout);
    return code;
}

/* import_ready is for every start and looks at the main files; setup is also how a player repairs a copy that lost others. */
static bool all_there(const fs::path& data)
{
    ImportDisc disc; std::string why;
    return import_ready(data) && import_open(data / L"disc", &disc, &why) && import_whole(disc, &why);
}

int lair_prepare(const fs::path& data, const fs::path& game, const fs::path& program)
{
    if (all_there(data)) { printf("progress 1 Already built\n"); fflush(stdout); return 0; }
    if (game.empty()) return say(EXIT_LAIR_NO_GAME, nullptr, "The game's files are missing or damaged. Choose your copy of Lair again.");
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);          /* the PC must not go to sleep over it */
    printf("progress 0 Checking your copy\n"); fflush(stdout);
    ImportDisc disc; std::string why; bool ask = false;
    if (!import_open(game, &disc, &why) || !import_whole(disc, &why)) return say(EXIT_LAIR_IMPORT, "game", why);
    printf("progress 0.01 Opening the game's program\n"); fflush(stdout);
    if (!import_program(data, disc, program, &ask, &why)) {
        if (!ask) return say(EXIT_LAIR_IMPORT, nullptr, why);
        return say(EXIT_LAIR_IMPORT, "program", why.empty() ? "The disc's program file is encrypted. Choose rpcs3.exe (with the PS3 firmware installed in it), or an EBOOT.elf it has decrypted." : why);
    }
    ImportProgress progress; bool ok = false; std::atomic<bool> done{false};
    std::thread work([&] { ok = import_files(data, disc, &progress, &why); done = true; });
    for (int last = -1; !done; Sleep(100)) {
        const uint64_t total = progress.total; const double part = total ? (double)progress.done / (double)total : 0;
        const int step = (int)(part * 200);
        if (step != last) { printf("progress %.3f Copying the game: %.1f of %.1f GB\n", .02 + .97 * part, (double)progress.done / 1e9, (double)total / 1e9); fflush(stdout); last = step; }
    }
    work.join();
    if (ok && !all_there(data)) { ok = false; why = "The copied files did not pass the last check. Try again."; }
    if (!ok) return say(EXIT_LAIR_IMPORT, nullptr, why);
    printf("progress 1 Ready\n"); fflush(stdout);
    return 0;
}
