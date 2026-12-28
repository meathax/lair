/* The window that takes the game from the player's disc, at the first start. True: the game is there. False: it was closed. */
#pragma once
#include <filesystem>
bool lair_launcher(const std::filesystem::path& data);

/* What the program ends with when it cannot go on; recomplauncher.json has the words. 3, 5 and 9 stay free: crashes. */
enum { EXIT_LAIR_IMPORT = 20, EXIT_LAIR_NO_GAME = 21, EXIT_LAIR_NO_D3D12 = 22, EXIT_LAIR_NO_MEDIA = 23, EXIT_LAIR_NO_MEMORY = 24, EXIT_LAIR_USAGE = 25, EXIT_LAIR_RUNNING = 26 };
bool lair_hosted(void);                                 /* started by a game launcher (RECOMPLAUNCHER=1): it shows what went wrong itself */
int lair_prepare(const std::filesystem::path& data, const std::filesystem::path& game, const std::filesystem::path& program);
