// Moving this game's saves onto and off the memory card the port plays on: import from a
// .gci, .gcs or .sav file, a folder of them (Dolphin's GCI folder), or a raw card image of any
// size (Dolphin's MemoryCardA.<region>.raw, or a card from a console); export to .gci. Only
// saves of the game this build is for (GCN_DISC_ID: game code and maker) are copied.
//
// An import never loses a save: it keeps a backup of the card first (see "Backups" below),
// replaces a save of the same name only when asked to, writes the card through a temporary
// file, and reads it back to check it.
//
// The command line: --import-save=<file or folder> (more than one may be given) imports and
// exits; with --force it replaces saves of the same name. --export-save=<folder> writes the
// game's saves as .gci files there and exits. --backup-save makes a backup and exits,
// --list-backups lists them, --restore-save=<backup file name> restores one and
// --delete-backup=<backup file name> deletes one, then exits.
// The menu: Game > Save data (save_data_page.cpp).
// Both work on the card a normal run uses (<save dir>/memory card A), with the game closed or
// restarted after, since a running game keeps its own copy of the card's directory.
#pragma once
#include "hw/card_file.h"
#include <cstdint>
#include <ctime>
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

// ---- Backups ----
// A backup is a copy of the whole card, kept in a folder named backups beside it
// (<save dir>/backups for the card a normal run plays on) as
// <card stem>.<yyyyMMdd-HHmmss>[-n].<kind>.raw (a second one in the same second gets -2, -3).
// The kind says why it was made: "manual" (a button), "start" (the game started), "import",
// "restore" (before a restore) or a game's own, such as "unlock". Backups of any kind but
// "manual" are automatic: only the newest `backups_to_keep()` of them are kept. A backup that
// is the same as the newest one is not made again. Backups an older version put beside the card
// (<card stem>.<stamp>.backup.raw) are listed, restored and deleted like the others, and never
// pruned.
//
// Restoring writes the card file only. A running game keeps the card's directory in its own
// memory, and the emulated card keeps the whole image in memory and writes it back at its next
// save, so a restore while the game runs would be undone or would split the card in two. The
// menu therefore restarts the game right after a restore, which loads the card again from the
// file, as it does after an import. Both happen with the game paused at a frame boundary: no
// card command is under way.
std::string backups_dir(const std::string& card);
// The one-line summary of a save for the list of backups, such as the player's names and
// progress. A game gives it; without one a save is summed up by its name and size. `save` is
// one of the game's saves, with its file data.
using Summarizer = std::string (*)(const card::Save& save);
void set_summarizer(Summarizer fn);
// A card's summary: the summary of each of the game's saves on it, or what is wrong with it.
std::string summarize(const std::vector<card::Save>& saves);
// How many automatic backups are kept (the setting saves.backups_keep, 10 if not set).
int backups_to_keep();

struct Backup {
    std::string name;     // the file name, which is what restore() and remove_backup() take
    std::string path;
    std::string kind;     // see above; "backup" for those an older version made beside the card
    time_t when = 0;      // local time the name gives, or 0
    uint64_t size = 0;
    bool usable = false;  // a card of the size the port plays on, with a good directory and BAT
    std::string summary;  // the card's summary, or why it is not usable
    bool automatic = false;
};
// Every backup, newest first.
std::vector<Backup> list_backups(const std::string& card);

struct BackupResult {
    bool ok = false;
    bool made = false;    // a new file was written; false when the card has no file yet or is the same as the newest backup
    std::string path;     // the backup: the new one, or the newest one the card equals
    std::string err;
};
// Backs the card up. With `only_if_changed`, it does nothing when the newest backup equals the
// card. `keep` is a backup that pruning must not delete (the one being restored).
BackupResult back_up(const std::string& card, const std::string& kind, bool only_if_changed,
                     const std::string& keep = "");
// Restores the card from the backup file `name`: checks it first, backs the current card up
// ("restore"), and writes the card through a temporary file, then reads it back. `safety` is
// the backup of the card as it was. The game must not be running on the card (see above).
bool restore(const std::string& card, const std::string& name, std::string& safety, std::string& err);
bool remove_backup(const std::string& card, const std::string& name, std::string& err);
// The backup the game's start makes (main() calls it), when this run plays on the card.
void start_backup();

// The command line. Returns -1 when no option of these was given, else the exit code:
// 0 done, 1 failed, 2 a save would be replaced and --force was not given.
int run_command_line(int argc, char** argv);

}  // namespace save_data
