/* The window that takes the game from the player's disc, at the first start. True: the game is there. False: it was closed. */
#pragma once
#include <filesystem>
bool lair_launcher(const std::filesystem::path& data);
