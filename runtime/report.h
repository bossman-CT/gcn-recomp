// A bug report's text, and the link that opens a GitHub repository's issue form with it
// filled in (the menu's Help > Report a problem, overlay_pages.cpp).
//
// Nothing is sent from here: no token, no server. The link only carries the text to the
// browser, and the player reads it on GitHub and submits it there.
//
// The text holds the build, the system (OS, CPU, GPU), the settings that differ from their
// defaults, where the player is, how the last online match of today went (netplay::last_session),
// the parts that others add (add_part: the state of a texture pack in use), and the last message in
// crash.txt. Every free text in it goes through scrub(), which takes out file paths and the user's
// name, and netplay::redact, which takes out addresses and join codes.
//
// A game says what only it knows from its SOURCES, in a static initializer. Each call is
// optional, and each string must live as long as the run:
//
//     report::set_repository("https://github.com/<owner>/<name>");
//
// The link fills the issue form `bug_report.yml` by its field ids: commit, version, system,
// where, settings and logs. A field the form doesn't have is ignored by GitHub.
//
// No SDL and no GL, so it links into every target.
#pragma once
#include <string>

namespace report {

// Without a repository there is no link, only the text.
void set_repository(const char* url);
// The build's commit and release.
void set_build(const char* text);
// The game's version, as the form's `version` field names it.
void set_game_version(const char* text);
// What the player is in: a mission, a mode, a screen. Called on the main thread.
void set_where(std::string (*fn)());
// A part of its own, for what only one piece of the runtime knows: the title, and the text, or
// an empty one to leave the part out. In the order they are added; in the link they go into the
// `logs` field, after the crash message. `fn` is called on the main thread. Its text goes
// through scrub() too, but should have no name or path of the player's to begin with.
void add_part(const char* title, std::string (*fn)());

struct Report {
    std::string text;        // the whole report, as the menu shows and copies it
    std::string url;         // the issue form, filled in; empty without a repository
    bool shortened = false;  // the link carries less than `text`, to fit
};
// The report as things stand. `renderer` and `renderer_version` are GL's own strings.
// Main thread.
Report build(const char* renderer, const char* renderer_version);

// `text` without file paths or the user's name: the user's folder and any absolute path
// become <path>, the user's name <user>.
std::string scrub(const std::string& text);

}  // namespace report
