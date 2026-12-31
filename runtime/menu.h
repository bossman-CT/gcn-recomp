// The in-game menu's entries beyond settings (settings.h): buttons, notes, and the order of
// pages; and what a game shows over the picture itself: a hint, or a question.
// Like settings, they are registered from static initializers and frozen when the menu
// starts; the desktop frontend draws them (overlay.cpp). No SDL and no GL here, so a game's
// SOURCES can register entries in every target.
//
// The menu's top level is fixed: Game, Graphics, Controls, Audio, Enhancements, Cheats,
// then any menu a game adds (alphabetically), then Developer and Help. A menu with nothing
// in it is not shown. Pages and sections follow menu::layout(), then alphabetical order;
// entries in a page keep the order they were made in.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace menu {

// A button at `path` ("Menu/Page" or "Menu/Page/Section") that calls `fn` on the main
// thread. With `confirm`, the menu asks that question first. It must not write guest
// memory, which only the guest thread may do (settings::on_guest_frame).
void button(const char* path, const char* label, void (*fn)(), const char* help = nullptr,
            const char* confirm = nullptr);
// The same with a question that can change: `confirm` is asked each time the question is drawn.
void button(const char* path, const char* label, void (*fn)(), const char* help, const char* (*confirm)());

// A line of text at `path`, wrapped to the page: what a page needs said that no setting
// says, such as where the game keeps a setting of its own.
void note(const char* path, const char* text);
// The same with a text that can change: `text` is asked each time the page is drawn, on the main
// thread, and returns null for no line now. For what a setting says about itself right now, such
// as why it does nothing.
void note(const char* path, const char* (*text)());

// The order of a menu's pages (path "Graphics") or of a page's sections ("Graphics/Display"):
// these first, in this order, then the rest alphabetically.
void layout(const char* path, std::initializer_list<const char*> children);

// Whether the menu is open, for code that wants to know (the frontend sets it).
bool is_open();
void set_open(bool open);
// Whether nobody watches this run (--hidden; the frontend sets it): a hint meant for the player
// has no reader then.
bool unattended();
void set_unattended(bool on);

// ---- over the game ----
// A line the frontend shows over the game while the menu is closed, whenever `text`
// returns one (null for none): a button a game offers on one of its screens, say. Called on
// the main thread each frame drawn. Register from a static initializer.
void hint(const char* (*text)());
// Labels the frontend draws over the game's picture while the menu is closed: a tag on a
// player's panel, say. `fn` fills `out` with the labels to show now; it is called on the
// main thread each frame drawn. A label is placed by its centre in the guest picture's
// pixels (the XFB: 640 across), and its text height is in those pixels too, so it keeps its
// place and size on the picture at any window size; in a frame shown wide
// (render_set_aspect) it is narrowed toward the middle as the game's centred 2D draws are
// (unless it is pinned to an edge: see Label::pin).
// Register from a static initializer.
struct Label {
    float x = 0, y = 0;     // the centre, in guest picture pixels from the top left
    // Where x is measured from: Centre (as above: it narrows toward the middle in a frame shown
    // wide), or the picture's left or right edge, as far from that edge as `x` guest pixels of
    // the picture's height. An edge label stays at the edge of the whole wide picture, past the
    // game's centred 2D draws, and at the edge of the picture in a frame shown 4:3.
    enum Pin : uint8_t { Centre = 0, LeftEdge = 1, RightEdge = 2 };
    Pin pin = Centre;
    float size = 14;        // the text's height, in guest picture pixels
    std::string text;
    uint32_t color = 0xFFFFFFFFu;  // the text, 0xAARRGGBB
    uint32_t back = 0xC0000000u;   // the box behind it, 0xAARRGGBB; 0 for none
    uint32_t edge = 0;             // the box's outline, 0xAARRGGBB; 0 for none
};
void labels(void (*fn)(std::vector<Label>& out));
// Extra lines for the performance overlay's Full view (perf_overlay.cpp), such as a number a
// game adapts at run time. `fn` appends to `out` each frame drawn, on the main thread, while
// the overlay shows Full; keep it cheap (a few reads). Register from a static initializer.
void perf_lines(void (*fn)(std::vector<std::string>& out));
// Asks the player a yes/no question: the game paused and its pad at rest, as with the menu
// open (even with "Let the game keep the controller"). Yes (A, Enter or a click) calls `yes` on
// the main thread; No, B or Esc just closes it. `question` must stay valid until then. From:
// - the game, on the main thread (its pad filter, input_ports::add_filter, say): in the menu's
//   place. While the menu is open the question is dropped, as the press was the menu's.
// - a menu page, while it draws (overlay::add_draw): over the menu, which stays.
// A question not yet shown is replaced.
void ask(const char* question, void (*yes)());
// Ends the run as the menu's Quit does: settings.txt and the input log are saved. Main
// thread. Does nothing where no frontend has said how (the benchmark).
void quit();

// For the frontend.
struct Button {
    const char *path, *label, *help, *confirm;
    void (*fn)();
    uint32_t order;
    const char* (*confirm_now)() = nullptr;  // the question now, in place of `confirm`
};
const std::vector<Button>& buttons();
struct Note {
    const char *path, *text;
    uint32_t order;
    const char* (*live)();  // the text now, in place of `text`; null for a fixed one
};
const std::vector<Note>& notes();
// `children` sorted by layout() for `path`, then alphabetically.
void sort_children(const std::string& path, std::vector<std::string>& children);
// The hints registered, in order; and a question asked since the last call, if any.
const std::vector<const char* (*)()>& hints();
const std::vector<void (*)(std::vector<Label>&)>& label_sources();
const std::vector<void (*)(std::vector<std::string>&)>& perf_sources();
struct Question {
    const char* text;
    void (*yes)();
};
bool take_question(Question& out);
// How quit() ends the run.
void set_quit(void (*fn)());

}  // namespace menu
