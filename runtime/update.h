// "Update available": a check for a newer release of the game, a note over the game when one
// exists, and Help > Update in the menu with the release's first lines and an Update now
// button. Nothing installs from here: Update now asks the player first, then starts the
// game's own updater (a separate program) and quits as the menu's Quit does.
//
// The check is one plain HTTPS GET of a GitHub-style releases list (a JSON array of objects
// with tag_name, body, draft), with a short timeout, on a thread of its own: no token, no
// cookie, and nothing from the player's PC beyond what any HTTP request carries. A failure
// says nothing. It reads and writes no guest memory and never waits on the guest, so it
// changes neither the game's state nor its timing.
//
// A game says how, from its SOURCES, in a static initializer:
//
//     update::set_config([](update::Config& c) { ... });
//
// The function runs once on the main thread when the frontend starts (after settings.txt is
// read), so it may read files. Without it, or with an empty `api` or `version`, there is no
// check and no Help > Update page.
//
// The player turns the check off with Game > Menu > "Check for a newer release at startup"
// (menu.check_updates, on by default). Help > Update still offers Check now.
//
// Release names are vMAJOR.MINOR.PATCH; any other tag is ignored, as are drafts. The newest
// version wins, pre-releases included.
#pragma once
#include <string>

namespace update {

struct Config {
    // The releases list, such as https://api.github.com/repos/<owner>/<name>/releases?per_page=20.
    std::string api;
    // This build's release, "v1.2.3". Empty: this build is not a release (a source checkout,
    // say), so there is nothing to compare with.
    std::string version;
    // Why there is no check, when `api` or `version` is empty on purpose: Help > Update says it.
    std::string off_reason;
    // The page where a player downloads a release by hand, shown when there is no installer.
    std::string release_page;
    // Starts the game's updater as a separate program and returns true; the game then quits.
    // `show_window`: whether the updater may show a window (false when the game runs hidden,
    // in a test). On failure it returns false with a line for the player in `error`.
    // Null: no Update now button, only the note and `no_install_reason`.
    bool (*install)(bool show_window, std::string& error) = nullptr;
    std::string no_install_reason;
    // What Update now asks before it calls `install`.
    std::string confirm = "The game closes, updates and restarts. Continue?";
};

void set_config(void (*fn)(Config& c));

// ---- for the frontend ----
// Reads the config and, with the setting on, starts the check. Main thread, once.
void start();
// Starts a check now, whatever the setting (Help > Update's Check now). Main thread.
void check_now();

enum class State { Off, Idle, Checking, Failed, Current, Newer };
struct Status {
    State state = State::Off;
    std::string local, remote;  // "v1.2.3"
    std::string notes;          // the release notes' first lines, plain ASCII, one per line
};
Status status();
const Config& config();
// The note over the game: once per run, when a newer release is first found. True once.
bool take_notice();

// For tests: "v1.2.10" > "v1.2.9"; false for a name that is not vMAJOR.MINOR.PATCH.
bool parse_version(const std::string& name, int out[3]);
// The first `max_lines` lines of a release's notes, as the menu shows them: no headings,
// quotes, tables or rules, no markdown marks, ASCII only, each at most 100 characters.
std::string first_lines(const std::string& body, int max_lines = 6);

}  // namespace update
