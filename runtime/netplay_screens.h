// Netplay from the menu: the Online page that hosts or joins, the screen shown while the two
// instances connect (before the game boots), and the one that says how a match ended.
//
// A session starts from the boot, so the page starts the program again with the request
// (netplay::set_request) in its environment. main.cpp then opens the window, runs
// netplay::connect on a thread, and shows draw_connect() until it is through. The page is there
// only in a build that may play over the network (GCN_NETPLAY_ONLINE).
//
// A session started on the command line has none of these screens and ends with its exit code, as
// ever; GCN_NETPLAY_SCREENS=1 gives it them.
//
// Test switches:
//   GCN_NETPLAY_SHOT=<dir>     a picture of each different state of the two screens
//   GCN_NETPLAY_PRESS=<name>   presses that button once it is there: host, join (the code in
//                              GCN_NETPLAY_CODE), show (the code), check (the connection again), again,
//                              alone, cancel, quit
//   GCN_NETPLAY_PASTE=<text>   pastes it into the field for a code, "\n" for a new line
#pragma once

namespace netplay_screens {

enum class Choice { None, Again, Alone, Quit };
// One ImGui frame of the screen; what the player chose, once they did. Main thread.
Choice draw_connect();
Choice draw_end();
// Starts the program again: the same request (Again) or no session (Alone).
[[noreturn]] void restart(Choice c);

}  // namespace netplay_screens
