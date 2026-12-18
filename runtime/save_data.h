// Moving this game's saves onto and off the memory card the port plays on: import from a
// .gci, .gcs or .sav file, a folder of them (Dolphin's GCI folder), or a raw card image of any
// size (Dolphin's MemoryCardA.<region>.raw, or a card from a console); export to .gci. Only
// saves of the game this build is for (GCN_DISC_ID: game code and maker) are copied.
//
// An import never loses a save: it keeps a backup of the card first
// (<card>.<yyyyMMdd-HHmmss>.backup.raw beside it), replaces a save of the same name only when
// asked to, writes the card through a temporary file, and reads it back to check it.
//
// The command line: --import-save=<file or folder> (more than one may be given) imports and
// exits; with --force it replaces saves of the same name. --export-save=<folder> writes the
// game's saves as .gci files there and exits. The menu: Game > Save data (save_data_page.cpp).
// Both work on the card a normal run uses (<save dir>/memory card A), with the game closed or
// restarted after, since a running game keeps its own copy of the card's directory.
#pragma once
#include "hw/card_file.h"
#include <string>
#include <vector>

namespace save_data {

// The card a normal run plays on.
std::string card_path();
// Whether this run plays on that card (not on a replay's or a netplay session's copy).
bool playing_on_card();
// The game's disc ID (6 characters): its saves are the ones with this game code and maker.
const char* game_id();

// This game's saves on `card`. A card that does not exist yet has none.
bool list(const std::string& card, std::vector<card::Save>& out, std::string& err);

struct Report {
    enum Result { Imported, Nothing, NeedsReplace, Failed } result = Failed;
    std::string message;               // one or two sentences for the player
    std::string backup;                // the backup written, if any
    std::vector<std::string> added;    // file names imported
    std::vector<std::string> replaced; // of those, the ones that replaced a save on the card
};
// Imports this game's saves in `sources` (files or folders) into `card`. A save with the name
// of one on the card is replaced only with `replace`; without it, nothing is written and the
// result is NeedsReplace, with those names in `replaced`. With `write` false, it only finds
// out what an import would do: Imported then means it would import `added`.
Report import(const std::string& card, const std::vector<std::string>& sources, bool replace, bool write = true);

// Writes this game's saves on `card` to .gci files in `dir` (made if missing).
bool export_gci(const std::string& card, const std::string& dir, std::vector<std::string>& written,
                std::string& err);

// The command line. Returns -1 when no option of these was given, else the exit code:
// 0 done, 1 failed, 2 a save would be replaced and --force was not given.
int run_command_line(int argc, char** argv);

}  // namespace save_data
