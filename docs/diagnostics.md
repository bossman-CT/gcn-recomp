# Diagnostics and measurement

How to drive a game without a controller, record and replay a run, measure the port, and
find out which guest code or which draw is responsible for something. Environment variables
are `GCN_*`; none of this is needed to play.

## Input logging and replay

Every run of the desktop frontend records the controller state the guest polled, keyed by
the poll's sequence number, into `saves/inputs/<timestamp>/inputs.txt`, with a snapshot of
the memory card beside it. The path is printed at startup. `--no-input-log` turns it off;
`--input-log=<dir>` chooses the directory.

`--replay=<dir>` plays a log back: the guest reads the logged controller instead of the live
one until the log runs out, then the live controller takes over. The run uses a scratch copy
of the logged card (`memcard_replay.raw` in the log directory), so the real card is never
touched and the replay sees the same saves the original did. A replay is still recorded as a
new log, so a route can be extended by replaying it and then playing on. The new log holds the
replayed part in full: the pads, the clock jumps, the poses, the settings and the start time.
Logs that older builds made during a replay lack the replayed part's jumps, poses and settings
and start at another time, so they do not replay exactly.

A replay is exact. Guest time is virtual (see "The clock" below): it is a function of what
the guest executes, not of the host's clock, so the Nth pad poll of the replay is the same
instant in the game as the Nth poll of the recording, every timed event (retrace, DVD
completion, decrementer) lands on the same instruction, and the RTC is started from the
recording's start time, which the log carries. A replay therefore reproduces the recording
bit for bit, including a crash at its end, unless the runtime itself has a nondeterministic
path -- which is then the bug to find. `--fast` runs a replay as fast as the host allows;
the game still sees 60 Hz.
`--fast-forward` does the same until the replay has run out, then switches to real time
with the live controller, so a recorded route can be played on from where it ends; the
pacer is re-anchored at that moment (`clock_pace`), or it would sleep until the host caught
up with the virtual time the fast-forward ran ahead.
`GCN_FAST_UNTIL=<seconds>` runs unpaced until that much virtual time has passed, then at
real time, with the replay still going, so a paced test of a stretch late in a recording need
not sit through the minutes before it. The pacer is re-anchored at that moment too.

Logs recorded before the virtual clock (version 1, keyed by presented frame) still load and
replay approximately, as they always did.

A poll is any read the guest makes of the SI's pad registers, as well as the SI's own
120 Hz latch (`si.cpp`), so the count of them depends on how often the game reads: a game
made to run at twice its frame rate (`GCN_VI_RATE`, below) reads twice as often a second,
and a log replayed by poll hands it the recorded inputs per game frame -- twice as fast in
time. (This page said until 2026-11-14 that polls were the SI timer's alone and so
replayed at the same instants at any frame rate; they never were.) Since version 6 each
pad line also carries the poll's virtual time, and `GCN_REPLAY_BY_TIME=1` (or
`input_replay_by_time` from a game's sources) replays by it: each change is applied at
the first poll at or after the virtual time it was recorded at, so the inputs land at the
same instants at any frame rate and what differs from there is the game's own doing. A
replay by time makes none of the recorded clock jumps, which are keyed by back-edge count,
and is exact only up to polls that share a virtual time; at the recording's own rate,
replay by poll, the default, stays exact. A log older than v6 replays by poll whatever is
asked; replaying it once at its own rate with logging on writes a v6 copy.

The log format is text: a header (version, game, start time and its epoch), then one line
per change of a channel's state --
`poll frame chan connected buttons stick_x stick_y cstick_x cstick_y trig_l trig_r tick`,
in hex but the tick (the poll's virtual time in time-base ticks, decimal; v6) -- the
clock's catch-up jumps where they happened (`jump <back-edge count> <edges>`, decimal;
see "The clock" below), and, when the run ended in a way the runtime saw (a normal exit,
a fault, a failed guest check or an interrupt), a final `# end <poll> <frame> <tick>`. A replay holds the last
state up to that end before handing over to the live pad; without the marker it hands over
at the last change, which can be well before where the run stopped, so a log that lacks
one (a run killed from outside) can be given one by hand. Lines can be edited or written
by hand; `frame` is for the reader.

Markers flag a moment for a later look. While a log is being written (a run or a replay),
F9 or a controller's right stick click writes `# mark <n> <poll> <frame> <present> <tick>`
(decimal) and shows "Marked (n)" at the top of the window for a moment: the marker's number
from 1, the pad polls so far, the submitted frame, the presented frame then on screen (the
number frame dumps carry, `frame_<present>.png`) and the virtual time. It is a comment, so
the replayer passes it by, as any older one does: a log with markers replays exactly as it
would without them, and markers can be added or removed by hand. The GameCube pad has no
stick clicks, so the click reaches the game only if `controls.txt` maps it to something.
A second mark within half a second of the last is ignored, since one click can be reported twice when two devices
see it (a pad and the virtual pad a launcher's input layer adds for it).
A script can turn the markers into frame dumps: a replay with `GCN_DUMP_TIMES` listing
times from a few seconds before each marker to a few after (see "Frame dumps").

`GCN_FAKE_PAD=xbox` (or `playstation`, `switch`, `other`; with a comma between several) adds
controllers that SDL makes up and nobody presses. They take the ports as real ones do, and
have a real make's IDs. With one, what depends on the controller's make (the names in prompts
and menus, the layouts) can be looked at without the controller, in a replay too, whose
recorded pads still drive the game. The real controllers are left alone while it is
set, so with `none` the keyboard is the only device.

A headset's poses are input too. A game hook that reads the controllers or the eyes on
the guest thread (`vr::hand_pose`, `vr::eye_views`) and steers the game by them -- aiming
a weapon from a hand, culling to where the viewer is looking -- makes the simulation
depend on them, and a replay without them parts from its recording as soon as that
matters: a session that fought its way through a room replays into standing still and
dying. So every such read is counted per kind (`hand0`, `hand1`, `eyes`) in the order the
guest makes them, and a change in what a read returned is logged against that count
(`pose <kind> <read> <valid> <values...>`, floats printed to round-trip exactly); a replay
answers the Nth read of a kind with the state its log had at read N, so the hook sees
exactly what it saw, in the harness as much as in the app. Reads from a frontend's own
threads are not logged, since they never reach the game. A log without pose lines (version
3 or earlier) or one that has run out replays with the live poses, as before. An eyes line
is over 300 characters; until 2026-10-15 the reader took lines of 256, cut every one, and
replayed the eyes as live without a word (the hands, shorter, were fine). It takes 2 KB
now and refuses a log with a longer line rather than replaying it half-read. Until the
same day a pose logged as lost (`pose eyes 17116 0`, no values) was not replayed at all: the
replay answered only records with a full set of values, so every stretch of lost tracking
went to the live pose -- in the harness its stand-in eyes, tracked and level -- and an hour's
session, with 123 such stretches, parted from its recording within minutes. A lost pose now
replays as lost.

A replay that parts from its recording says so, once: `[input] the replay has parted from its
recording: <what> at poll <n> (frame <f>), recorded between polls <a> and <b>`. Each jump and
each pose record carries the polls of the pad lines either side of it in the log, so when the
replay makes a recorded jump, or answers a pose read with the record logged at that read, at a
poll outside that span, the guest has done a different amount of work, or read the poses a
different number of times, than it did when recording. Before it the only sign was a
replay that went somewhere its player never went, minutes after the cause. The usual causes
are the game's own: a hook steering the simulation by something a replay does not
reproduce (the render thread's progress, say), or a diagnostic that reads a pose itself, so
that a run recorded with it on replays only with it on.

Settings the guest reads are input too (version 5). A setting flagged `AffectsGuest`
(`runtime/settings.h`) is latched at the guest's frame boundary, so the guest sees one value
for a whole frame, and every latched value is logged against that submitted frame:
`setting <frame> <key> <value>`, all of them at frame 0 and each change after. A replay starts
every such setting at its default, applies the log's lines at their frames, and ignores the
live values (the menu, `settings.txt`) until it ends. A log from before version 5 has none,
which is right: it was recorded before any setting existed. Settings only the host reads
(the window, the internal scale, the aspect ratio, the volume) are not logged and never
change a replay. A menu button that changes guest memory is input as well: a game makes it a
hidden `AffectsGuest` setting that holds the request, and acts on the latched value. With the
flag `RunOnly`, `settings.txt` never holds it, so a request is not made again in the next run.

## Settings and the menu

`settings.txt` in the working directory (`--settings=<path>` or `GCN_SETTINGS` for another)
holds what the in-game menu changed: `key = value` lines, only settings that differ from
their defaults, and any line this build doesn't know, kept as it was. `--list-settings`
prints every setting with its default and help. `--set=<key>=<value>` (repeatable) changes
one for a single run without saving it, as `--scale` (a multiple such as `2.25`, or
`window`), `--fullscreen` and `--aspect` do for theirs. The file is written when the menu closes, two seconds after a change while it's
open, and at exit, through a temporary file. A script that compares a replay's frames
should pass `--settings=` a file that doesn't exist, so the frames don't depend on the
machine's settings.

A run that finds no settings file is a first start. A game can give a new player values
other than the defaults there (`settings::on_first_start`): they are applied after the
missing file and before `--set`, and saved, so the file is made and the next start reads
them from it. The defaults themselves stay, so a file that leaves a setting out keeps its
meaning and a replay starts from the same values as before. A `--replay` run is never a
first start; `stderr` says `[settings] first start` when one is.

The menu (`runtime/overlay.cpp`) opens with F1, Esc, a controller's Back button, or L + R +
Start held for a second, and pauses the guest at its next frame boundary
(`guest_pause_gate`) while it's open: virtual time stands still, the audio device is paused,
and the pacer is re-anchored on resume, so a pause never reaches the game or its log. Two
switches check it without a person:

- `GCN_MENU_OPEN=<frame>[:<menu>]` opens it at that presented frame, on that top menu.
- `GCN_MENU_SHOT=<dir>`, with it, waits until the guest is paused, writes a picture of each
  top menu to `<dir>/menu_<n>_<name>.png` (the last frame with the menu over it), then quits.
- `GCN_MENU_ASK=<label>` opens the question of the button with that label, when the menu draws it.
- `GCN_MENU_SCROLL=<pixels>`, with `GCN_MENU_SHOT`, scrolls each page that far (as far as it
  goes), so the pictures show what is below the top of a long page.

`GCN_REPORT=1` prints the bug report of Help > Report a problem (`runtime/report.h`) and its link
the first time the page is drawn. With the two switches above, on the Help menu, it checks the
page without a person at the keys and without a browser.

`GCN_UPDATE_LOG=1` prints what the update check (`runtime/update.h`) found and when its note
shows. `GCN_UPDATE_PRESS=confirm` makes Help > Update press Update now when it offers it,
which opens its question; `GCN_UPDATE_PRESS=yes` also answers Yes, which starts the game's
updater and quits. With the two switches above, the picture shows the page or the question.

A run with `GCN_MENU_OPEN` leaves the default `settings.txt` alone; with `--settings=<path>`
it saves to that file as a player's run would, which tests the round trip.

A game can put three things over the picture itself (`runtime/menu.h`): a hint, one line at
the bottom right while the menu is closed, whenever a function it registers returns one
(`menu::hint`); labels, while the menu is closed, which a function it registers fills each
frame (`menu::labels`): each is a line of text in a box, placed by its centre in the guest
picture's pixels, with its text height in those pixels too, so that it stays on what the
game drew there at any window size and aspect (`gx::render_shown_picture` says where the
picture is; a frame shown wide narrows a label toward the middle as it does the game's
centred 2D draws, unless its `pin` is an edge: then it stays at the left or right edge of the whole
shown picture); and a yes/no question (`menu::ask`), which opens the menu window in its
place with the game paused and its pad at rest, as the menu does, even with "Let the game
keep the controller" on. Yes (A, Enter, a click) runs the game's function; No, B, Esc,
Start and Back close it. A page of the menu can ask with the same call while it draws: the
question is then a box over the menu, and the menu stays after No, B or Esc. A game's question
while the menu is open is dropped, because the game's pad filters run before the menu takes the
pad. `menu::quit` ends the run as the menu's Quit does. A question
shows in `GCN_MENU_SHOT`'s pictures like the menu.

## Scripted input

`GCN_INPUT="frame:BUTTON:duration,..."` presses buttons at given submitted-frame counts; `+`
joins buttons (`A+B`), and `SL SR SU SD` push the control stick all the way, or as far as a
number after them says (`SR19`, 19 of 127), and `CL CR CU CD` do the same with the C stick.
`MX<n>` and `MY<n>` move the mouse n counts each update, and `MBL`, `MBM` and `MBR` hold its
left, middle and right buttons. While a press is active it also stands in for the controller
and the mouse in `input_ports::raw`, which a game's aiming filter reads. `K<key>` holds a
keyboard key by its SDL scancode name (`KW`, `KSpace`, `KLeft`): the keyboard's default keys
and `controls.txt`'s key bindings see it as they see the real keyboard. `G<control>` holds a
game controller's button or trigger on the port by `controls.txt`'s gamepad names (`Gy`,
`Gtriangle`, `Grt`, `Glb`): it goes through the port's face-button layout, `controls.txt`'s
gamepad lines and a game's own mapping (`input_ports::set_gamepad_map`) as the real
controller's would, so a test can check a control scheme with no controller connected.
Presses are counted in
submitted frames, not wall-clock: display copies the guest has issued. For most games that
is one per presented frame, but a game that renders its frame in parts (graphics.md, "Frames
rendered in parts") issues several, so its count runs several times ahead of the frame
numbers the dumps carry; `GCN_INPUT_LOG=1` shows the count. It prints each press as it fires. A
scripted press is recorded in the input log like any other, so a script is one way to make
a log.

A press for another port than the first has the port in front: `2/900:A:10` presses A on
port 2. A port the script presses anything on reads as plugged in for the whole run, as if
a controller were in it, so a script can stand in for a second player. The log records each
port's state on its own lines (the `chan` column), and a replay gives each port back what
it had, so a recording with several players replays as exactly as one with one.

## The guest-state hash

`GCN_STATE_HASH=<every>[:<file>]` writes a digest of the guest's state at the end of every
`<every>`th submitted frame, to the file or, without one, to stderr. Two runs fed the same
inputs -- two replays of one log, say, at different render settings or on different PCs --
are in the same state at a frame exactly when their lines for it match, which is the
question lockstep play over a network depends on, and a sharper check of a replay than its
frames. `python tools/state_hash_diff.py a.txt b.txt` compares two logs by frame and says
where they part: the first frame that differs, which of the parts below differ there, and
which 1 MB blocks.

Each line is `frame poll tick all ram aram lc | <24 RAM blocks> | <16 ARAM blocks>`: the
submitted frame, the pad polls so far, the virtual time in time-base ticks, a hash of all of
it, hashes of main RAM (24 MB), ARAM (16 MB) and the locked cache window (`LC_SIZE`), and
the top 32 bits of each megabyte's hash. That is everything the guest can read back from
memory. What it leaves out is what lives in host threads (the guest threads' registers,
which the recompiled code keeps on the host stack) and the hardware's registers; a run that
parts there shows it in memory or in the virtual time within a frame or two.

It is taken on the guest thread at the frame boundary (`gx/fifo.cpp`, `SkimSync::Frame`),
where the guest is between frames and no other thread writes guest memory, and it only
reads, so the guest sees nothing of it. It costs 2-3 ms of the guest thread's time per hash
on a desktop (40 MB), which is nothing to a replay. In a paced run that time counts like any
other host stall: on a host already near its limit it can tip the clock into a catch-up
jump, which the input log records like any other, so a replay of that run is still exact.

To find where two runs part: the diff names the frame and the blocks; `GCN_RAM_DUMP_AT` (below)
at that frame in each run gives the bytes to compare; and with
an address that differs, `GCN_WATCH_ADDR` on a replay finds what wrote it. Memory that
legitimately differs between runs fed the same inputs -- a game that keeps something of
the host there -- is left out of every hash by `GCN_STATE_HASH_SKIP=<from>-<to>,...` or
`<from>+<len>` (hex guest addresses, `a:<offset>` for ARAM), or by `state_hash_exclude()`
from the game's sources; the skipped bytes hash as zeroes, so the blocks keep their place,
and the log's header lists them. `state_hash_compute()` is the same digest for code that
wants it, such as a desync check.

## Netplay

Two players, each on their own instance, in delay-based lockstep (`runtime/netplay.h` has
the design). Only pad inputs cross the network; both instances compute the same game.

    host:   game --netplay-host=<port> [--netplay-online] [--netplay-public=<IPv4>] [--netplay-delay=<ticks>] [--netplay-pad=<n>]
    joiner: game --netplay-join=<code> [--netplay-pad=<n>]
            game --netplay-join=<address>:<port>[/<key>] [--netplay-online] [--netplay-pad=<n>]

A build configured with `-DGCN_NETPLAY_ONLINE=OFF` (the option is ON by default) plays
netplay on this PC only: it refuses `--netplay-online`, `--netplay-bind`, and a join code or
address that is not loopback, before it opens a socket or talks to a router. A game project
can set it OFF for a release that should not offer online play yet. `--netplay-portmap-test` is refused
in such a build too. The option is a CMake cache value, so a build folder keeps what it was first
configured with: **build a release from a clean folder.**

The host's player is player 1, the joiner's player 2. `--netplay-pad=<n>` (1 to 4, default
1) is the local controller port the instance sends: on one PC with two controllers, the host
takes port 1 and the joiner port 2, and each ignores the other's. Whatever is the local
player's own (their rumble, a game's control scheme, the names of their buttons) asks
`netplay::channel_of_port` which game channel a local port plays. `<address>` is an IPv4
address, a host name, or an IPv6 address in brackets (`[2001:db8::1]:7000`).

**The join code.** An online host that knows its public IPv4 address prints a code,
`<PREFIX>-XXXX-XXXX-XXXX-XXXX-XXXX` (the prefix is `gcn_add_game`'s `CODE_PREFIX`, default `GC`). It
holds that address, port 7000 and a secret of 12 random digits; another port makes it 3 characters
longer. The characters are base-31 digits with no look-alikes (no 0, O, 1, I or L) and a check
character: one wrong character, two neighbours swapped or a wrong length is refused before
anything is sent, with a message that says to check the code with the host. Case, dashes and the
prefix do not matter. The code is made and read on the two PCs alone; no server is asked.
Whoever has the code can join, and can read the host's address from it. A code implies
`--netplay-online`. The public address comes from the router's UPnP or NAT-PMP answer, or from
`--netplay-public=<IPv4>`; without either, the host is told to look it up (the router's status
page) and give it to `--netplay-public`. A second code holds the PC's address on its own
network, for a player there. There is no IPv6 code: the joiner takes `<address>:<port>/<key>`,
where `<key>` is the secret alone (`XXXX-XXXX-XXXX-X`). `--netplay-code-test` checks 3,000 codes and
keys, every one-character typo and every swap of neighbours, and exits 0 when all pass.

**The secret.** A host that the network can reach always has a secret, a new one for each
session, and takes nobody without it. A host on 127.0.0.1 has none, unless `--netplay-key` asks
for one (`--netplay-key=<key>` sets it: a test). The joiner proves that it has the secret without
sending it (`netplay.cpp`, "the secret"): HELLO, CHALLENGE (a salt and a cookie), PROOF (a tag
under a key made from the secret with PBKDF2, 100,000 rounds), WELCOME. The session's keys come
from the secret and a nonce of each side, and every later packet ends in a 16-byte tag
(HMAC-SHA-256). What this gives:

- The host keeps nothing for a hello, and before the proof it says only which protocol it
  speaks, that it wants a code, or that the code is wrong. No version, setting or mod name goes to a
  stranger.
- A proof needs the cookie that the host sent to the joiner's address, so a forged address gets
  nowhere.
- Before the host has proved that it has the secret, the joiner sends only the protocol, a nonce and the
  tag. Then READY takes the build's ID and name, and a digest for the disc and for each check
  (HMAC under the session's key). A refusal holds a number for the reason, the place of the check that
  differs and the host's version name. Each side shows its own value only. No path goes to the
  other side.
- Five wrong codes from one address (one /48 for IPv6) make that address wait for a minute. The
  same proof again is no new try. The host remembers 4,096 addresses, and one that waits is never
  dropped from the table. There is no limit for all addresses together, since strangers could use it to
  close the session: a million guesses a second need 25,000 years for all 31^12 secrets.
- A packet with a forged address cannot end a match or change it.

What it does not give: the packets are not encrypted, so who can listen between the two PCs
can read the inputs and the shared settings. Such a listener, or a false host at the
address in the code, can also try secrets on a recording. There are 7.9e17 of them with 100,000 rounds
each: about 280,000 years for one fast graphics card. The next session has another secret. And player 2 is trusted with the code: whoever gets it from them can join in
their place.

**The memory card.** No card goes between the players, and neither player's own card is written. Each
side formats the same empty card (with the session's start time as its format time) and the game plays on
it. The card is in memory only (`g_memcard_empty_since`), so another session in the same folder cannot
change it. The input log has a copy for its replays. What a match needs from the host's own card, such as
unlocks, the game project reads in `netplay::set_host_setup` and puts into `AffectsGuest` settings of its
own. `python tools/netplay_capture.py <relay port> <host port> <card.raw> [text ...]` checks it: a relay on
127.0.0.1 that the joiner joins in place of the host, which searches every packet for the texts and for any 8
bytes of the card.

**The input delay.** When the joiner has the session, the host sends 20 pings, 25 ms apart, and picks the
delay in ticks of the SI's 120 Hz poll timer from the round trips: half the median trip,
plus half the gap from the median to the slowest tenth, plus 6 ms, rounded up to whole
ticks and kept from 1 to 30. On one PC that is 1 tick. `--netplay-delay=<ticks>` on the host
sets it instead. Both sides print `ping <ms>; input delay <n> ticks`, and the window shows
it for the first seconds and whenever the menu is open.

**The network.** Both sides bind their UDP socket to 127.0.0.1 by default, so a session on
one PC opens nothing to the network. A socket bound to every address is a listening program
to the OS firewall: on Windows it shows a "Windows Security Alert" window once for each new
program path, and the answer stays as a firewall rule. `--netplay-online` asks for the
network on purpose: the instance first prints what the firewall will ask and why (in full the
first time, `saves/netplay/firewall-notice.txt` remembers), then binds to every address (one
socket for IPv4 and IPv6 where the PC has IPv6). On the host it also asks the router to
forward the UDP port (`runtime/portmap.h`: UPnP IGD, then NAT-PMP) and prints the join
code to give the joiner, or, when the router does not answer, which UDP port to forward
by hand and to which address on the local network. The mapping is removed when the game
closes, and its lease is 2 hours. A thread renews it at half the lease
(or of what a NAT-PMP gateway granted) while the session is open, and soon again when that fails. Each
mapping is noted in `saves/netplay/router-<port>-<n>.txt` before the router is asked, and struck when
the router confirms that it is gone. So the next start of the program takes back a mapping that a crash,
a late answer or a refused removal left: it asks the same gateway only, and first whose mapping it is.
The program that has a mapping keeps its note locked, so a second instance leaves it alone. The wait for player 2
starts after the router has answered. `--netplay-no-portmap`
skips the router. `--netplay-bind=<address>` binds to that one local address instead, with
no router mapping. A joiner given an address that is not on this PC without
`--netplay-online` stops with a message that says so.

**The handshake** refuses, with a message naming what differs: another protocol version,
another build ID (both versions named), another disc, or a check a game added with
`netplay::add_check` (a host setting its hooks let the guest see).

- **Only a number crosses the network** (`Refusal` in `netplay.cpp`). Each side writes the text itself,
  so a false host cannot put its own words, or a link, on the joiner's screen. The one text is the
  version's name. It is shown in quotes as the friend's, and only when it has 80 characters
  or fewer, no sign that a version's name does not need, and dots only between digits. Any other name
  shows as "unknown".
- **Who is older.** When both names start with `vX.Y.Z`, the text says which side is older and what that
  player does (`netplay::set_update_help`). Otherwise it names both versions and where to get one.
- **Both sides see it.** The host's screen says why the last player did not get in, and the host waits on.
- **Another protocol.** Protocol 7 introduced the numbers. The layouts of HELLO and REJECT now stay the same in
  later protocols. A host answers a joiner of protocol 6 or lower with a text, the only thing
  that such a joiner can show. A joiner that gets a text from a host of protocol 6 does not show it, and says
  that the friend's version is older.

- The build ID is made at build time by `tools/build_id.py`: a hash of the runtime, the
  recompiler, `CMakeLists.txt` and the game's tables, symbols, sources and top
  `CMakeLists.txt`, with the architecture, line ends made LF. The same source gives the same
  ID with any compiler, from a clone or a release ZIP. The handshake says when the two
  compilers or systems differ, and does not refuse. `netplay.h` says why that is safe.
- The disc digest covers what the game can read: the header, the apploader, `main.dol`, the
  file table and every file in it, at their places. A `.iso`, a `.ciso` and a trimmed image
  of one disc match. It is kept in `saves/netplay/disc-content.txt` by the image's path, size
  and time, so only the first session reads the whole image.

The host's start time for the RTC and its `AffectsGuest` settings come with the welcome. After loading, both compare a hash of guest
memory and of the system fonts.

**The neutral host** (`set_neutral_host`, `runtime.h`) takes from the guest what differs between
two PCs: the RTC runs in UTC, not in the PC's time zone; a read of the EFB's depth gives 0
(graphics.md, "Depth peeks"); the system fonts are the Rounded substitute, also with an IPL dump
at hand. A session's input log says `# neutral-host`, and a replay of it does the same. During a session the guest's settings stay as they started
(a change waits for the session's end), and the clock's own catch-up jumps are off: when
they come depends on each PC's speed. Shared jumps take their place. With its input for
tick T, each side sends how far its guest clock is behind its host clock (`clock_behind_ns`,
0 to 100 ms). At tick T both sides have both numbers and make the same choice: a jump by the
smaller lag, less the shared jumps made since the numbers were measured, when 4 ms or more
is left (`shared_jump` in `netplay.cpp`). The jump is made at the first `clock_pace` after
that tick (`clock_shared_jump`), the same back-edge count on both sides, and goes into the
input log like any jump. The summary line counts them.

**The other player is not trusted.** Every field of every packet is checked: a packet over
1400 bytes, a string over 1000, a start time outside 2000 to 2100,
a delay outside 1 to 30 or an input count over 100 is dropped or refused; buttons a pad does
not have are cleared; text is printed as printable ASCII only; inputs are taken only within
the ring of ticks still to play. From the host's settings the joiner takes only the keys its
own build marks `AffectsGuest`, each clamped to its range. A repeated proof is answered at most
every 100 ms. A packet too large to
send whole (a text over 1000 bytes) stops the instance with a message; nothing goes out
cut.

**Forged addresses.** A UDP sender address can be forged:

- A hello and a proof are padded to 1400 bytes, and a shorter one gets no answer. No answer is
  larger. So a forged hello
  cannot make the host send more to that address than it got.
- A joiner that does not answer the welcome for 3 s, answers no ping for 3 s or does not confirm the
  start for 10 s is dropped, its address is ignored for 10 s, and the host waits for player 2 again.
  One that says goodbye before the start is not ignored.

**The end of a session.** When a session fails, is cancelled or ends, the instance tells the other side,
ends its network thread and closes its socket. A screen that still shows the end has no port
open. `GCN_NETPLAY_WAIT=<seconds>` changes how long a host or a joiner waits for the other, for a test.

`--netplay-fuzz=<packets>[:<seed>]` tests the parser: it feeds random, mutated and truncated
packets, most with a right tag, as both sides and at each step of a session, checks every bound
after each, and exits 0 when all held. `--netplay-squat-test` does what a stranger can do to a
waiting host: hellos, proofs with another address's cookie, wrong codes from one address and from
many. Then the real joiner joins, is dropped after a silence, joins again, is refused for a check that
differs and joins once more, while packets with a wrong tag change nothing. It also
checks that a proof says nothing about the joiner, that no text of a false host reaches the screen,
and that 100,000 guesses from other addresses end
no address's wait. It also checks
SHA-256, HMAC and PBKDF2 against their published test vectors. Neither test needs a disc or opens a
socket.

**The router is not trusted either.** Any device on the network can answer the SSDP search,
and a router's description can name any address. So only the gateway (the default route's
next hop, which must be a private address) is asked anything:

- An SSDP answer counts only from the gateway, and its LOCATION, the description's URLBase
  and its control address must all be on the gateway. With no gateway known, a private
  address whose answers name only itself is taken.
- A path goes into a request only without spaces or control characters.
- Responses are read to 256 KB at most, chunk sizes are checked before use, at most 4
  descriptions are tried, and the UPnP part stops after 8 s.
- NAT-PMP answers count only from the gateway's address and port.
- The public address comes from the gateway alone, and a join code is made only from a
  public address. A private, loopback or invalid one makes no code: the host is told to
  check its public address and give it to `--netplay-public`.

`--netplay-portmap-fuzz=<count>[:<seed>]` feeds random and damaged HTTP responses, SSDP
answers and descriptions to these parsers and checks the rules after each.

**From the menu.** In a build that may play over the network (`GCN_NETPLAY_ONLINE=ON`), the
menu has Online > Play with a friend (`runtime/netplay_screens.cpp`). A session starts from the
boot, so the page starts the program again with the request in the environment variable
`GCN_NETPLAY_START` (`host`, `host:<port>`, `join:<code>`, or `alone` for no session). The new
process opens the window first and connects on a thread, so the window answers while it waits:

- The host's screen has **Copy invite** (the version, where to get it and the code; a game project gives
  the text with `netplay::set_invite`), the code, a second code for a player on the same network, the
  progress, Cancel and the connection check. Both codes are hidden until the host presses Show the code,
  because they hold the address and the secret. Check again starts the check from the beginning.
  A host waits an hour, a joiner 90 s.
- A session that cannot start or that ends shows why in words, and offers to try again, to play
  offline or to quit. After a match, either player can host the next one there. The exit codes below are for a session started on the command line, which
  has no screens and prints as before. `GCN_NETPLAY_SCREENS=1` gives it the screens.
- When the player pastes a whole invite, its version line is compared at once
  (`netplay::invite_warning`), before the program starts again.
- During a session the menu shows each `AffectsGuest` setting with the value in force, disabled, with
  "(the host's)" beside it. A setting that its own `enabled_if` turns off keeps its own reason. Reset and Quit
  ask with a text that says that the match ends for both.
  A setting that also has the flag `PerPlayer` stays open: it is each player's own there, and the game sends the
  player's wish with the pads. The guest must not read it while `neutral_host()` is on.

`python tools/netplay_menu_test.py <game> <folder> [case ...]` runs both sides this way with
hidden windows and a fake router, reads their logs and leaves pictures of the screens.

**The connection check.** Before the host sends the code, its screen says what the router told:
whether it forwards the port (and what to do when it does not), and whether the address is a
public one. A router whose own address is private is behind another one or a provider's
NAT, and nobody can reach the host; the screen says to let the other player host. With no address
from the router, the host types it there, and the code appears. A PC with a public address of its own
needs no router. The check asks nothing outside the home network, so it cannot prove that packets
from the internet arrive, and the screen says that too.

**In play.** At each SI tick the instance sends its pad for the tick `delay` ahead and waits
for the other's for this tick; the pad registers then return the latched pads until the next
tick. A wait stops guest time; after one longer than 50 ms the pacer starts again from the
present (`clock_reanchor`) instead of running ahead to make it up. Every 60 submitted frames
(`GCN_NETPLAY_HASH_EVERY`) both hash guest state and compare: on a difference both stop
with `desync at frame N` and the 1 MB blocks that differ. Each side's input log holds every
channel and replays the match exactly, so a desync is found offline with the state hash and
`GCN_RAM_DUMP_AT`. Input logs default to `saves/inputs/<stamp>-p1` and `-p2`.

**The pause.** The menu's pause (while it holds the game) goes to the other side in every
input packet. Both guests stay paused while either player's pause is on, each side can end
only its own, and both windows say who paused. Both sides keep sending packets while paused,
so the 20 s timeout still finds a player who is gone.

**The record and the log.** `saves/netplay/last-session.txt` says how the last session went: the
player, the ping, the delay, the lost packets (each input packet has a number), the time, the
frame rate, the waits, the state checks, and how it ended: finished, connection lost, a desync with
its frame, or why it did not start. It is written when the match starts and again at its end, so
a crash leaves one too. Help > Report a problem shows the record for 24 hours, and the end screen copies
the same report. Everything that netplay prints goes through `netplay::redact`, which puts
`<address>` and `<code>` for IP addresses and join codes; so does every text of a report. Lines that
the player needs with an address or a code in them (the code to give away) are printed only for a
session from the command line. A session from the menu prints none.

Exit codes: 0 normal (also when the other player leaves), 3 desync, 4 the other player
stopped answering for 20 s (paused or not), 5 the host refused.

To test without a network or a second PC:

| Variable | Effect |
|---|---|
| `GCN_NETPLAY_DROP=<percent>` | drops that share of this side's outgoing packets, handshake included |
| `GCN_NETPLAY_LAG=<ms>[:<jitter>]` | holds each outgoing packet that long, plus up to `<jitter>` ms at random, so packets can overtake each other |
| `GCN_NETPLAY_DESYNC_AT=<frame>` | changes one byte of main RAM on this side at that frame: a test of the desync check |
| `GCN_NETPLAY_PAUSE_AT=<frame>:<seconds>` | pauses this side at the end of that frame for that long, as the menu would: a test of the shared pause |
| `GCN_NETPLAY_LOOPBACK=1` | an online session that stays on this PC: every socket binds 127.0.0.1, a code's address becomes 127.0.0.1, and no router is asked but the one the switches below name. Set it in each test of the menu's sessions |
| `GCN_NETPLAY_START=<request>` | starts the session that the menu would start (above) |
| `GCN_NETPLAY_SHOT=<folder>` | writes a picture of each different state of the netplay screens |
| `GCN_NETPLAY_PRESS=<name>` | presses that button of the page or the screens when it is there: `host`, `join` (the code in `GCN_NETPLAY_CODE`), `ask-join` (the question, with the code in the field), `show`, `check`, `again`, `alone`, `cancel`, `quit` |
| `GCN_NETPLAY_PASTE=<text>` | pastes the text into the field for a friend's code, `\n` for a new line |
| `GCN_NETPLAY_TEST_VERSION=<name>`, `GCN_NETPLAY_TEST_PROTOCOL=<n>` | with `GCN_NETPLAY_LOOPBACK`, this side says that it is that version, with a build ID of its own, or speaks that protocol: a test of the refusals with one build |
| `GCN_NETPLAY_PRIVATE_LOG=1` | with `GCN_NETPLAY_LOOPBACK`, prints only what a real session from the menu prints: no code |
| `GCN_NETPLAY_RECORD=<file>` | the record goes there, for two instances in one folder |
| `GCN_EXIT_AT_FRAME=<n>` | stops cleanly at the end of submitted frame n, netplay or not: give both sides the same n |
| `GCN_PORTMAP_SSDP=<ip>:<port>`, `GCN_PORTMAP_GATEWAY=<ip>[:<port>]`, `GCN_PORTMAP_ONLY=upnp\|natpmp` | send the router's UPnP search and NAT-PMP requests elsewhere, and try only one: a fake router on 127.0.0.1 |
| `GCN_PORTMAP_LEASE=<seconds>` | the lease to ask the router for, to see it renewed soon; `--netplay-portmap-test=<port>:<seconds>` keeps the mapping that long |
| `GCN_PORTMAP_LOCAL=<ip>` | the address that this PC seems to have: a test of a PC with a public address of its own |

`python tools/fake_router.py <game>` runs `--netplay-portmap-test=<port>` against a fake router
on 127.0.0.1 (UPnP with plain and chunked answers and with permanent leases only, NAT-PMP,
NAT-PMP with another external port, and no router), and checks that each mapping was made
and then removed. Six cases hold a short lease and check that it is renewed before it ends: UPnP and
NAT-PMP, a refused renewal, a permanent lease, and a gateway that grants less than was asked. Other cases make the router lie: chunk sizes that do not fit, 50
LOCATIONs, a LOCATION, URLBase or control address on another host, a CR/LF or a space in
the control path, an answer from a device that is not the gateway, NAT-PMP answers from
another port, private, invalid and loopback public addresses, a description full of near
misses, and 25 damaged descriptions (`FAKE_ROUTER_FUZZ=<n>` for more). Each must be refused
in a few seconds with no request off the gateway. No real router is asked anything.

The summary line at the end says how many ticks ran, how many hashes were compared, the
packets sent, dropped and ignored as damaged, how often and how long the instance waited for
the other, and the round trip.

## Another save folder

`--save-dir=<dir>` puts the memory card, its backups, the texture dumps and the search for an IPL
dump in that folder instead of `saves/`. The folder must exist. A test that must not touch the
player's card gives its own. A netplay host shares the card in it.

## Frame dumps

`--hidden --dump-dir=DIR --dump-every=N` runs with the window hidden and writes every Nth
presented frame as a PNG. `GCN_DUMP_RANGE=a-b` restricts that to a window of frames.
Dumps are numbered by the frames presented. In a normal run the renderer's queue drops a
frame when the renderer takes none for 2 s, so that the guest never blocks for ever; while
frames are dumped it waits instead (and says so), since one dropped frame put every later dump
a frame behind the guest's and a replay then differed from its baseline though the guest ran
the same.
`GCN_DUMP_FRAMES=<file>` (frame numbers, one per line) writes exactly those frames instead:
two runs at different frame rates are compared at the same moments by picking, from a log
of each run's frames and virtual times, the frame each shows at each moment.
`GCN_DUMP_TIMES=<file>` (virtual times in seconds, one per line) writes the first frame
presented at or after each time instead, and names it on stderr
(`[dump] <time> s: frame_<n>.png`), so moments named in time come out right whatever
frame rate the game ran at around them. The time is read as the frame is presented, which
is at most the frames in flight after the frame's own, so the pick is within a frame or two.
`--headless` runs the guest with no renderer at all. A frame shown widescreen (`--aspect`) is
dumped stretched to its aspect. `GCN_WIDE_LOG=N` reports, every Nth frame, how far past the
4:3 frame's sides the game still draws (graphics.md, "Widescreen"); `GCN_WIDE_ANCHOR` and
`GCN_WIDE_FULL` override a game's widescreen HUD settings, for trying others, and
`GCN_WIDE_SCENE_SCISSOR` its scene scissor setting (2 turns it off). `GCN_ASPECT_FADE=<seconds>`
overrides the fade at a change of aspect (0 turns it off). With the fade on, each change of
the shown aspect is logged as `[aspect] frame <n>`.
`GCN_SOLO_LOG=1` logs each change of the solo view (graphics.md, "Solo view") as `[solo]
f<frame>`, with the views found, the view shown, its scale and the draws mapped and left out.
`GCN_DUMP_OUTPUT=1` dumps the picture as the output shows it instead: the rect it is
presented in, at the window's size, after any upscaling (graphics.md, "Upscaling"). With
`--hidden`, `--window=WxH` sets that size. `GCN_UPSCALE_TIMING=1` prints the GPU time the
present takes, averaged over 300 presents.
The performance overlay (Interface > Overlays > Performance overlay: Off, FPS, Full; `perf_overlay.cpp`) shows the host's frame rate and frame time with a graph of the last 6 seconds in a corner of the window, and in Full the slowest 1% of frames, the internal scale, the GPU's time (`gx::render_gpu_ms`, a timer query read some frames late and never waited for, desktop GL only, taken only while Full is on) and the lines a game adds with `menu::perf_lines`. It reads no guest memory, so a replay is the same with it on. `GCN_PERF_LOG=1` prints, every 600 frames it is on, the mean and worst time the frontend spent drawing the overlay's frame (the whole ImGui frame, when nothing else is on screen) beside the mean frame time.
`GCN_DUMP_WINDOW=1` writes, beside each frame dump, the window as it shows that frame:
`window_<n>.png`, at the window's size, with the overlay over the picture (a game's labels
and hint, a toast). The frame dumps are taken before the overlay is drawn, so they never
show it. With `--hidden`, `--window=WxH` sets the size.

## Recording a movie

`--record=<file>` makes a movie of what the window shows -- in a headset (`--vr`) that is
the left eye, or the screen while the game is flat -- with exactly what went to the audio
device (`runtime/record.cpp`). The frames are read back at the source's own resolution
into a `--record-size=WxH` movie (2560x1440 by default): a picture about as tall as it is
wide, an eye, fills it, cropped about its centre (a Quest 3's eye at 1.4x is 2889x3180, so
2889x1625 of it); a wider one, a 4:3 screen, is fitted with bars. They are placed on a 60
fps timeline by the clock, repeated or skipped to keep to it whatever rate they arrive at
(the compositor runs at 72 or 90 Hz), and piped to ffmpeg, which must be on the PATH
(`GCN_FFMPEG` names another). The audio is written beside the movie from the first frame
on, and muxed in when the game quits, offset by when its first block came after the first
frame. Quitting normally matters: a killed process leaves `<file>.video.mkv` and
`<file>.audio.wav` unmuxed, and a game's reset (a relaunch) loses them.

In theater the left eye is not something the app has: the panel is a quad layer, and the
compositor draws it. The first version recorded the panel's own image, so a theater
stretch played back as a flat game filling the frame, while the viewer had seen a screen
hanging on black that moved as they did. Now, while a recording runs
(`Platform::mirror_view`), the frontend draws the quad again itself, every display frame:
the panel's latest image (copied out as it is drawn, since a released swapchain image is
the runtime's) at the layer's pose and size, through the left eye's located pose and field
of view, on black, in an eye-sized target (`compose_view` in `openxr/xr_frontend.cpp`).
The window shows the same view during a recording. What it lacks is the compositor's own
work: lens distortion, which a flat movie wants left out anyway, and the timewarp between
the predicted pose and the one at display.

The encoder is the first of `h264_nvenc`, `h264_amf` and `libx264` (superfast) that a
one-frame trial can open, or `GCN_RECORD_VCODEC`'s ffmpeg arguments as they are. A
`h264_nvenc` newer than the NVIDIA driver fails that trial (the ffmpeg of 2026-10 wants
driver 610, and Quest Link holds this machine's at 591), and AMD's encoder on a Ryzen's
own graphics, idle while the NVIDIA card drives the headset, takes it at no cost to the
game. The readback is asynchronous (pixel buffers, fenced and mapped three frames later),
and a writer thread pipes the frames; when ffmpeg falls behind, a frame is not kept and
the next one is repeated for it, so the movie keeps time. The count is printed at the end:
on a 35-second flat run through AMF with four frame buffers, 39 of 2,103 frames, hence
eight.

## The eye preview

`--eye` renders through the stereo path into an offscreen target and shows that in the
window instead of the flat frame: the eye sits where the game's camera is, looking straight
ahead with a 90 degree field, so a change to the VR renderer can be looked at on a desktop
before it goes near a headset. `--first-person` puts the eye wherever the game project's eye
hook says (`render_set_eye_hook` in `runtime/gx/render_gl.h`: the renderer asks the game, per
frame, for a view transform and the draws to leave out, and a game without a hook keeps the
chase camera). With `--dump-dir`/`--dump-every` the eye's frames are written as `eye_NNNNN.png`.
An eye frame presents nothing through the EFB, so the renderer steps its presented count
once per eye frame instead, and `GCN_DRAWLOG=<n>` names the frame `eye_<n>.png` shows (it
logged nothing in the eye preview before 2026-10-12, the count never moving).

## On a headset

A game built with `ANDROID_PACKAGE` has two device-side tools besides the app.

`<game>_egl` is the GL ES renderer on a headless EGL pbuffer, run over `adb shell` from a
directory holding the image (`game.iso` or `game.ciso`). `--dump-dir`/`--dump-every`,
`--seconds=N`, `--frames=N` and `--scale=N` work as on the desktop. `--eye` renders through
the stereo path instead, with the VR settings the headset uses (the game's defaults, then
`./vr.txt` if present): `--eyes=2` renders both eyes, `--eye-size=WxH` and `--msaa=N` match
the headset's target, `--eye-yaw=deg`/`--eye-pitch=deg` turn the head (dump at two yaws:
anything that does not move is head-locked), `--eye-fov=UP,DOWN` gives the eye a
headset's asymmetric field in degrees (45,45 by default; a Quest 3's is about 43,52, and
the HUD frame is sized from the larger, so where a 2D element lands against the world can
only be checked with the field the headset has), `--eye-pos=X,Y,Z` moves the head that far
from the game's camera in metres (a step to the side is what tells near from far: a
rotation shows no parallax), and `--first-person` with `--fp-window=a-b`
calls the game's `set_first_person` hook. `GCN_EYE_GPU=1` times the eye passes,
`GCN_EYE_MORPH=0,0.5,1` dumps the theater/stereo morph at those points beside the flat
frame, and `GCN_STEREOLOG=1` prints the game's `wants_stereo` answer whenever it changes,
and in the harness its `wants_panel_pair` answer too (`panel pair` or `panel flat`), asked
every frame even in `--eye`. A replay should be checked in `--eye`, because the game reads the
eyes' poses there as it does in a headset: without them the replay parts from the recording.
The desktop build honours `GCN_STEREOLOG` too, numbering frames as its dumps are, so a
game's stereo hook can be checked against a replayed route without a device.
`GCN_RAMSNAP=<dir>` (with `GCN_RAMSNAP_EVERY`, `GCN_RAMSNAP_RANGE=a-b`) writes the low 8 MB
of guest RAM beside the frames, for finding the state such a hook reads.
`GCN_THEATER_STEREO=<metres>` draws the flat frame as the stereo pair the headset hangs on
its panel with `theater_stereo` (see "The theater panel as a stereo pair" in `graphics.md`),
the eyes that far apart; the dumps come as `frame_NNNNN_l.png` and `_r.png`, and the
desktop window shows the right eye's. `GCN_RESCALE=<frame>:<scale>` (the harness) changes
the internal scale before that presented frame, as the app does when it moves between
stereo and theater, so the first frame after the change can be dumped.

The app has no environment of its own, so `gcn_env.txt` in its files directory
(`/sdcard/Android/data/<package>/files/`), one `KEY=VALUE` per line, is put into it before
the runtime starts; `gcn_input.txt` there holds a `GCN_INPUT` script, and `GCN_REPLAY=<dir>`
in the env file replays an input log relative to that directory. Its log is
`adb logcat -s <game>`, with a line every second: compositor and game frames, the longest
wait between game frames, the render thread's time per stereo frame, how many display frames
each game frame stayed up (`held 1:a 2:b 3:c 4+:d`; even pacing is all one column), the
eyes' GPU time and the resolution dynamic resolution drew them at (`graphics.md`, "Dynamic
resolution"), and the sound ring's underruns and lowest fill in that second. The compositor's
own `VrApi FPS=` line beside it has the clocks and the app's GPU time (`App=`). Raise the
buffer first (`adb logcat -G 64M`) and capture it as the session runs: with `GCN_FRAMETIME`
on it laps even that in minutes. The variables the env file sets are read on first use, so
they all work in the app; until 2026-10-18 `GCN_FRAMETIME`, `GCN_XFSTATS` and
`GCN_APPLYSTATS` were read during static initialisation, before the env file was applied,
and could not be turned on there at all.

Every runtime thread names itself (`top -H`, the profiles): `guest` for each of the guest's
host threads, `gx-frontend`, `gx-transform`, and on a headset `xr-frame-loop`. The OpenXR
frontend hands those roles to the runtime as thread hints (`thread_hints` in vr.txt,
`XR_KHR_android_thread_settings`); a Quest 3 accepts the main and renderer ones and refuses
the workers. Turning them off and on made no difference to a replayed session's frame rate.

`GCN_XR_INPUT_LOG=1` (either frontend) prints every button action's state on change:
*inactive* means the runtime has bound it to nothing present, which is how an API layer
eating an input shows. Each implicit layer's manifest names a `disable_environment`
variable; setting those one at a time finds the one responsible. On PC, `XR_RUNTIME_JSON`
picks a runtime for one launch and Meta's `OculusMirror.exe` shows what its compositor sends
to the headset; on either platform `GCN_XR_SRGB=0` takes a linear swapchain (see `graphics.md`,
"PC VR").
`GCN_GL_DEBUG=1` on the desktop makes a debug context and prints the driver's errors and
high- and medium-severity messages, each distinct one counted rather than repeated.
`GCN_AUDIO_DEVICE=<name>` opens that SDL output device instead of the default (the PC VR
shell picks the headset's on Meta's runtime by itself).

## Measuring the guest

`GCN_PROFILE=<file>` (Linux and Android) samples the host's program counters with a profiling
timer while `<game>_bench` or `<game>_egl` runs and writes a histogram at the end; it needs no
perf permissions, which a Quest's shell does not have. On Windows the desktop app does the
same with call stacks: a thread stops each other thread every millisecond, walks its stack
with the unwind tables and lets it go on, and weights the sample by the CPU cycles the
thread used since its last one, so a thread that waits adds nothing. The file then holds
one line per distinct stack and each thread's name and total; `tools/profile_stacks.py
<file> <the .exe>` sums it by function, self and inclusive, per thread, and with
`--children=<function>` shows what that function's time went to. `--nowait` leaves out the
samples of a thread that was blocked, which carry the cycles it used before it blocked.
`GCN_PROFILE_DELAY=<seconds>` starts sampling later and `GCN_PROFILE_SECONDS=<n>` writes
the file that long after it started, so a stretch of an unpaced replay can be profiled
without a clean exit. The kernel rounds the timer, so the
counts are proportions rather than milliseconds. `GCN_PROFILE_DELAY=<seconds>` starts
sampling later, to profile one stretch of a route. `tools/profile_report.py <file>
<unstripped binary> --addr2line=<llvm-addr2line>` sums it by function, overall and per
thread; with `--symbolizer=<llvm-symbolizer> --outer=1` instead it names each sample by the
outermost function of its inline chain -- the recompiled function a guest load was inlined
into, rather than `LD32`. Symbolise against the binary that was profiled: any other build
puts samples in the wrong functions. Both device tools take `GCN_REPLAY=<dir>` to drive a run
with an input log, and the harness `--fast` to run unpaced; `GCN_INPUT_LOG=<dir>` has the
harness record its own run's log, as the app does. A log's directory holds the card the run
started with (`memcard_a.raw`), and a replay uses it: copy the directory, not just the log.
With `--eye` the harness draws the EFB at the game's `stereo_scale`, as the app does in
stereo, unless `--scale` says otherwise. A game that reads its own frame back -- an id
buffer it picks a scan target from -- sees other pixels at another scale and goes another
way; a headset session replayed at scale 1 parted from its recording a few minutes in.

The GX front end runs on a thread of its own and the vertex transform on worker threads (see
"Threads" in `graphics.md`). `GCN_GX_SYNC=1` puts the front end back on the guest thread,
`GCN_XF_SYNC=1` runs the transform per draw there, and `GCN_XF_THREADS=N` sets how many
threads share the transform of a frame (2 by default).

`GCN_STALLS=1` prints, every 60 frames, the milliseconds per frame each thread spent
waiting on another at each place one can block: the guest on the front end (its queue
full, a draw-done, a draw-sync token read), the front end on the transform, the transform
on the renderer, and how many token reads were answered a frame behind
(`GCN_GX_TOKEN_LAG`, see "Threads" in `graphics.md`). A thread's frame time minus its
stalls is its own work, which is what tells the stage that sets the pace from the ones
waiting on it. `GCN_GX_TOKEN_EAGER=1` makes the guest wait for the front end at every
token, as it once did. With the GL renderer it also prints, every 120 frames, a `[render]`
line: the render thread's time per frame for its batch, the part of it spent on depth
snapshots (how many, and the time of the call that writes each), and the GPU's time for the
batch, from a timer query read some frames later (a frame whose result is not ready yet is
left out, so the line never waits for the GPU).

Which stage sets the pace is easy to misread. In an unpaced harness run the guest does not
wait at the end of a frame (`kFeMaxFrames` applies in real time only), so it runs ahead and
its stalls read zero, and a profile's share per thread (CPU time, sampled) tells how busy
each thread was only relative to the others. `GCN_SCHEDLOG=1` in the headset app prints, once a
second, each named thread's run time, its time spent runnable waiting for a core, and the
core it last ran on (`/proc/self/task/<tid>/schedstat`); run time per presented frame is
each stage's real cost there, and a thread near 16.7 ms of it a frame at 60 is the one that
sets the pace. `GCN_SWITCHLOG=1` prints, per frame, how often the baton passed between the
guest's host threads and what the handoffs cost, which neither a profile nor the stall
counters see.

To measure a change against the app's conditions without the app, run the harness with
`taskset 38` (the three cores a Quest 3 app gets) and an input log, unpaced, and sample
each thread's `utime + stime` from `/proc/<pid>/task/*/stat` every couple of seconds. The
difference across a stretch of frames is each thread's CPU per frame there. It is the
steadier figure: between identical runs a stretch's frame rate moves by 1-2 fps, its
guest milliseconds per frame by about 2%. Check that a speed change is exact by dumping
frames of the stretch (`GCN_DUMP_RANGE`) from both builds and comparing the files: they
must be byte-identical, and the replay must not report that it parted.

A replay in the app runs at its recording's pace, not its own: the recorded catch-up jumps
are made and the pacer sleeps whenever the build is faster than the one that recorded, so
its frame rate is the recording's. It still gives each thread's work per frame. For the
app's own capacity, replay unpaced (`GCN_TIMESCALE=0` in `gcn_env.txt`). For its paced frame
rate, replay by time (`GCN_REPLAY_BY_TIME=1`, above): that makes none of the recorded jumps,
and a replay makes none of its own, so a late frame slows the game down instead and the
presented frames per wall-clock second show what the PC can do (with `GCN_FAST_UNTIL` to reach
the stretch).

A replay by time is not exact, though, and over a long recording the game can go another way
(a run of more than two hours parted from its recording before the stretch to measure). Then
replay by poll with `GCN_REPLAY_FREE_JUMPS=1`: each recorded jump is still made at its count,
so the guest is the recording's, but the pacer's anchor moves with it, so the replay does not
sleep out the time the recording lost. Its presented frames then show the build's speed where
the recording was late, and the recording's pace (no faster than real time) where it was not.

`<game>_bench` runs the game with no graphics, audio or input, unpaced, and reports how fast
the guest advances; `--warmup=N` (default 8) excludes boot from the steady-state figure. Its
last column is the guest's work per presented frame in loop back-edges, the figure the
virtual clock's tick-per-edge constant is tuned against.

### Quantised paired-single loads and stores

`psq_l` and `psq_st` with an integer GQR type (u8, u16, s8, s16) are inline in the
generated code (`psq_load`, `psq_store` in `runtime/recomp.h`), with the scale factors in
two tables of 64 (`runtime/psq_tables.cpp`). They were calls into the runtime with a switch
and a guarded table per element, and a game that keeps its vertices, animation or sound as
integers spent 30-45% of its guest time in them. The arithmetic must stay bit for bit what
it was, since a replay or a netplay peer on another build depends on it.
`tests/psq_test.cpp` holds the earlier helpers and compares the inline ones with them over
every type, scale and W form, every 8-bit and 16-bit value, edge values and random
doubles: `ninja gcn_psq_test` in a game's build folder, then run `gcn_psq_test`, which
prints the checks made and fails on any difference. Run it after any change to these
helpers, and compare the guest-state hash (above) of a long replay before and after too.

### Guest registers in locals

The translation keeps the guest's registers in the CPU struct. Each instruction then loads its
operands and stores its result, and a guest store makes the compiler load them all again,
because the code is compiled without strict aliasing. With `GUEST_REGISTERS_LOCAL` in
`gcn_add_game()`, `recomp/regs.py` rewrites each function on C locals:

- The function loads at its entry the registers it can read before it writes them.
- Before a call, a return, a clock poll that is due, or a patch, it stores the registers that
  may have changed.
- After it, the function loads the registers that it can still read.

So all code that reads the struct finds the values that it found before. Two cases need care:

- **Page faults.** A page fault delivered to the guest in the middle of a function sees the
  registers of the last store. Do not use the option for a game that maps memory through page
  tables.
- **Diagnostics.** A report made in the middle of a function (`GCN_WATCH_ADDR`, a crash dump,
  the profiler) also shows the registers of the last store. `LR` and the call stack are right,
  because each call stores them. For exact registers, build without the option.

`tests/regs_test.py <C compiler> [functions] [seed]` makes random functions from real
translations, compiles both forms, and compares the struct, the memory and every call. It
needs no game. Run it after any change to `regs.py` or to the statements `ppc.py` makes, with
several seeds. `regs.py` reads those statements as text: a macro that writes a register without
naming it as a target must become one that returns the value.

### Guest loads and stores

A load or a store makes one compare, which finds cached RAM through `0x80000000`
(`GCN_CACHED`). All other addresses go to `runtime/mem.cpp`: the hardware registers, the gather
pipe, the uncached mirror, the locked cache and the page-table window. A store tests for the
gather pipe first, because display lists are written through it.

### Multiply-adds: inline is not faster

The x86-64 baseline has no fused multiply-add, so `fma()` is a call into the C library for each
lane, and a profile shows that library near the top. An inline form was tried: a multiply and an
add in double, which round once when both factors are single-precision values, with a check that
sends every other case to `fma()`. It was bit-exact, but two paired tests showed no gain, also
with the check left out where the recompiler can prove the factors to be singles. The
probable cause: the library uses the processor's own instruction when there is one, and the
inline form makes the code larger. Compiling for a processor that has the instruction would save
the call; that is not tried.

## Input latency

From a press on the controller to the frame that shows it there are three shares, and
each is measured its own way.

**The game's own.** This runs from the input being there to the game handing over the
first frame that shows it. It is the game's code (where in its frame it reads the
controller, and how many frames its logic and drawing take), so it is measured on the game,
by replay:

- Copy a v6 route, and in the copy force one channel's stick or a button from a virtual
  time T for half a second (a pad line at T, the original state restored after).
- Replay the copy and the original by virtual time (`GCN_REPLAY_BY_TIME=1`), each with
  `GCN_DUMP_RANGE` dumping every frame around T and a log of each frame's virtual time.
- The first frame that differs, less T, is the delay. Replays are exact, so it is exact.
- Run it at a few offsets of T across one frame for the least, the most and the average.
  A delay that falls in a straight line as T moves through the frame, then jumps back by
  a frame, is a game that reads the controller once a frame and sees it current. The
  scripted presses of `GCN_INPUT` don't serve: a replay replaces the pads' state.

**The host's.** `GCN_LATENCYLOG=1` prints once a second (`runtime/latency.cpp`):

- **pad age:** how old the host's controller state was when the guest read it. The host
  refreshes it once a pass of its loop, and the loop waits at most 4 ms for a frame, so this
  is about 2 ms on average while the swap doesn't block.
- **loop:** how often the host refreshed the controllers.
- **frame:** from the guest's frame end (its copy to the display) to the host's swap of
  that frame returning.
- **swap:** the swap call alone, with what the present option below adds to it.
- **gpu:** from the frame end to the GPU getting past the swap, by a timestamp query after it.
  What the driver had queued before the frame is in it. Desktop GL only.
- **shown:** from the frame end to the refresh that the display took the frame at. Only the
  `Direct` option below knows it. The number of such frames in the second follows the line.
- **vblank:** from the frame end to the compositor's first vertical blank after the swap
  returned: the soonest the frame can be on screen. Windows' DWM only
  (`plat_compositor_timing`).

Only a paced run presents every frame, so run it at the normal pace: a `--fast-forward`
replay of a route cut where the measurement should start, then live.

`latency::last_presented()` gives the latest swapped frame and when its swap returned, log or
no log, for a game that fits optional work to the frame rate the player sees: a game's draw
distance that shrinks while the presented frames come slower than its rate, say.

**The display's.** What the compositor and the panel add after the swap isn't visible from
the process. Even with the swap interval at 0, a composited window (and, by what was seen,
a borderless fullscreen one) gets one frame a refresh. When frames come as fast as the
display refreshes, the swap blocks for a refresh behind the frame before it: `swap` near a
refresh, and `frame` near two. Asking the compositor to flush after each swap
(`DwmFlush`), to keep that line empty, was tried. Where the compositor ran at another rate
than the frames, it collapsed the frame rate, so it is not done.

**Ways round the queue.** `graphics.frame_queue` (Developer/Tools, Frame queue;
`runtime/present.cpp`) picks how a frame is handed over. All of them show only frames that the
game made, in order:

- **Driver:** the swap call alone. The default.
- **Wait:** waits after each swap until the GPU has done it. At the end of each frame it holds the
  guest until the frame before is through (25 ms at most), so the guest reads the controller
  later. This can cost frame rate where the guest and the renderer need to work side by side.
- **Direct:** Windows. A DXGI flip-model swap chain in a child window. The renderer draws into a
  texture, and `WGL_NV_DX_interop2` hands it to D3D11. A new frame takes the place of one that
  still waits, so nothing blocks. Without the extension, or after an error, the driver's swap is
  used, and a `[present]` line on stderr says so.

Look for a frame limit in the graphics driver first. A driver that lets through fewer frames than
the guest makes (players set it a little under the refresh, for variable refresh) fills every queue
between the guest and the display, not only its own. The signs are a `loop` that is a little longer
than the guest's frame, a long `swap`, and the same rate with every option. `Direct` does not help
then, since the frames wait before the swap. `Wait` does help, since it holds the guest itself. To
leave out the present after a swap that blocked was tried too. It did not empty the queues, so it
is not an option.

Compare them at a frame rate near the display's: below it, no queue forms. A hidden window queues
as well, so `--hidden` replays with `GCN_LATENCYLOG=1` show the queue. What only a visible window
shows: how the compositor treats each (a borderless window, variable refresh), tearing and judder.

## The clock

Guest time is virtual by default. Every backward branch in recompiled code counts one
back-edge, and the time base is that count times a constant (`TICKS_PER_EDGE` in
`cpu.cpp`); events are due when the count reaches them, and the SDK's idle spin
(`idle.txt` in the game's tables) jumps the count to the next event instead of iterating.
The host is held to real time by sleeping when virtual time runs ahead. So the game's view
of time depends only on what it executed, which is what makes replays exact; the cost is
that a scene heavier than a frame's budget of back-edges looks to the game like a dropped
frame, at a threshold set by the constant rather than by the real console.

When the host cannot keep up, virtual time **catches up**: once it has fallen more than
4 ms behind the wall clock, it jumps to it (`clock_pace` in `cpu.cpp`). The game's next
reading of the time base then sees the frame it really took and steps the simulation
accordingly, as it would on a console that dropped a frame; the AI DMA's blocks come due
together and are delivered at speed, so the sound carries on; the retrace is late once.
Without this the game ran at full speed in slow motion and the sound, produced a virtual
block at a time, came up short of the device's real seconds -- audible dropouts whenever a
scene was heavy. Each jump is written to the input log (`jump <count> <edges>`) at the
back-edge count it was made at, and a replay makes exactly the recorded jumps at exactly
those counts and none of its own, so a replay stays exact; a log with none replays as
before. A host more than 100 ms behind is re-anchored rather than caught up (a load, a
shader build). `GCN_CATCHUP=0` keeps the slow-motion behaviour; `GCN_CLOCKLOG` counts the
jumps and the re-anchors, each with the time it made up or gave up.

**A jump is not a dropped frame.** The guest waits in real time at the end of a frame for
the stages after it (`kFeMaxFrames`), and virtual time does not move while it waits, so a
jump follows; the frame still lands on its retrace. In a headset most of a heavy second can
be jumps -- 300-400 ms of every second at a full 60 frames, 600-870 ms in a scene running at
40-55 -- so counting a log's jump lines as lost time, as was once done here, reads a session
that ran at 59 frames a second as one at 45. The frame rate a session really ran at is its
presented frames per virtual second (`GCN_CLOCKLOG` on a replay, which reproduces virtual
time exactly), or its frame count over the wall-clock length of the session.

A game that takes one fixed step a frame does not catch up at all: a jump moves its clock, not
its simulation, so on a slow host it runs in slow motion while virtual time follows the wall
clock. Compare the frames it made with the frames it should have made in the same real time.
`clock_shortfall_ns()` then says whether the host was the cause: it is the total real time that
the pacer jumped over or forgave. `menu::unattended()` says that the run is `--hidden`, for a
hint that needs a reader.

**The sound across a jump.** The blocks that came due during a jump are owed, and the AI
DMA delivers them as soon as the guest has queued the next buffer (`aid_start_block`,
`aid_block_done` in `hw/dsp.cpp`). They were once spaced a quarter of a block apart in
virtual time, to give the guest time to queue, which repaid three milliseconds of backlog
for every one the guest ran: once jumps passed 75% of virtual time the backlog outgrew that
and passed the 100 ms limit, past which it is thrown away, and the sound cut out for a fifth
to two fifths of every second. `GCN_CLOCKLOG` now prints, after each second's line, the
sound the DMA delivered in it (`[clock] audio N frames`), which should be the DMA's rate;
before the fix a replay of such a scene showed 18,700-29,000 frames a second of 32,000, and
after it the full rate through every second. What is left: a guest that fills its buffers
from its main loop rather than in the interrupt has not refilled when blocks come so close
together, and the DMA plays the same buffer again (as the hardware does when nothing new was
queued); in a slow scene that is about one block in ten, heard as crackle. Holding a block
back until the guest had queued the next one, measured in what the guest executed, was tried
and was worse: such a guest queues only after the DMA has moved on. `GCN_AIDWAV=<file>`
writes every block the DMA delivers (raw 16-bit stereo at the DMA's rate, little endian),
and `<file>.txt` each block's start, length, virtual time, whether it was delivered catching
up, its address and whether the guest had queued the next one; it works in the benchmark,
so a replay's sound can be checked block by block for repeats and broken joins.

The sound ring between the DMA and the device keeps a cushion (`audio.cpp`), 100 ms by
default and `GCN_AUDIO_CUSHION_MS` to change it. Running dry, it stays silent until the
whole cushion is back, so every underrun is a gap at least that long; 60 ms, as it was, did
not ride through the 40-60 ms a guest waits on a slow render stage.

**How the sound is resampled.** Each AX voice is converted to 32 kHz the way its PB asks
(`hw/ax.cpp`): the DSP's 4-tap polyphase filter (with tables designed to the coefficient
ROM's three cutoffs, not the ROM's own), linear interpolation, or none, and then its
one-pole low-pass filter if the PB turns it on. `GCN_AXSTATS` prints, every 2 s, how many
voice-milliseconds used each conversion and how many voice-frames had the filter on, which
says which of these a game uses at all. The 32 kHz mix goes to the device's 48 kHz through
a 64-tap windowed sinc (`audio.cpp`, kernel in `sinc.h`), flat to 14 kHz;
`GCN_AUDIO_RESAMPLE=linear` brings back the linear interpolation it replaced, to compare by
ear. The menu's Audio > Quality > Enhanced resamples voices with a 32-tap sinc instead of the
console's conversion, for the main mix the device plays only: the guest's memory holds the
console's mix either way, and the AI DMA plays the enhanced copy in its place
(`ax_host_block`). `GCN_AIDWAV` records what the DMA plays, so it has the enhanced mix when
that is on.

**Levels.** `GCN_AIDWAV` is the capture to measure a game's levels with: it is timed by the
guest, so it is complete under `--fast`, where `GCN_WAV` (what the device took, after the
32-to-48 kHz step and the device-side options below) drops what the ring cannot hold. The
AX command 0x12 is the AX library's compressor (`AXSetCompressor`): the library sends it every
frame while it is on, with a threshold, a release time and its gain table in guest memory,
and the HLE applies it to main left and right as the ucode does (the table's rows are the
library's own; Dolphin's AX HLE does the same). `GCN_AXSTATS` prints how many frames went over
its threshold. Before it was applied, a game with the compressor on played up to about 4 dB
louder than the console wherever it went over, and clipped there. `GCN_AXSTATS` also counts
the commands each list used, which says whether a game uses the compressor at all.

`GCN_AXVOICES=<file>` writes a line for each sound a voice plays, when it ends: its start and
end (in 5 ms frames), the PB's address, format, stream and loop flags, sample addresses, pitch
ratio, mixer control, send volumes, and the peak and RMS of what it put on main left. That is
how to find which voices a game uses for music, effects and speech.

**Sound groups.** A game that registers a classifier (`ax_set_voice_classifier`, `hw/ax.h`)
gets Music, Effects and Voices volumes in Audio > Volume. Like Enhanced, they change only the
block the AI DMA plays: the AX HLE keeps each group's share of main left and right, and what
each aux bus returns into the main mix is scaled by the groups' volumes, weighted by what each
group sent to that bus over the last second or so. Guest memory keeps the console's mix. At
100% each nothing of this runs, and the output is the console's, byte for byte. The DVD
audio stream is Music. Audio > Volume > Even out loudness (off by default) is a slow
compressor and a limiter after the whole mix, on the host's side only.

`GCN_CPU_SCALE=N` (or `clock_set_cpu_scale` from a game's sources) makes the emulated CPU
N times as fast as the console's: the ticks per edge are divided by N, so the same frame of
work takes 1/N of the virtual time. A game that paces itself on the retrace and is patched
to wait for one field instead of two needs this, or the virtual clock itself makes its
frames two fields long; 2 is the most the clock resolves (one tick per edge). The scale can
change while the game runs: the clock keeps a base (ticks and count at the last change) and
counts from there at the new rate, so the time already elapsed keeps its value and the
pending limit is recounted. It did not at first -- virtual time was simply the count times
the ticks per edge -- and a switch a few minutes into a paced run rescaled all of that time:
halving it put every pending timer minutes away, doubling it put the guest minutes ahead of
the host and the pacer slept at every poll, and either way the game stood still for about as
long as it had run. An unpaced run never shows this, since its idle jumps cross any gap at
no cost, which is why switching mid-run looked safe in the harness.

`GCN_VI_RATE=N` (or `vi_set_rate` from a game's sources; 1 to 8) makes the VI scan a field
in 1/N of the console's time, so it retraces N times as often. A game that paces itself on
the retrace at one field a frame cannot go faster than 60 fps on a faster CPU alone; on a
faster VI it runs N times its rate, and its per-frame steps (below) are then the game's to
scale. The beam position and the display interrupts follow the shorter field; the SI's
latch, the audio DMA and every timer stay in real time. The rate can change while the game
runs, from the next retrace on.

### Uncounted regions

A frontend that makes the game do more than the console did, such as drawing models the game
would have left out, makes the guest execute more, and on the virtual clock that is more
time. Usually the frame still ends before its retrace and nothing shows. But in a heavy scene
the extra work can push the frame past its retrace or an event, and from there the run goes
its own way: it no longer replays a recording made without the extra work. And a replay's
catch-up jumps are made at back-edge counts (above), so any extra counted work, however
small, moves where they land.

`clock_uncounted_begin()` and `clock_uncounted_end()` take such work off the clock. Between
them:

- the back-edges are counted, but the count goes back to where it began at the end;
- time reads see the moment the region began;
- no event or interrupt is polled.

A poll that was due when the region began, or asked for, is still due after it, and the next
back-edge takes it. So the code around the region runs on the clock it would have had
without it, edge for edge. Regions nest.

The region is meant for guest code the frontend runs itself, from a patch: say, calling the
game's draw routines a second time for what only the frontend wants drawn, after the game's
own pass ran exactly as on the console. Work interleaved with the game's own can't be taken
off the clock exactly this way, because the game's path around it changes too. The code
inside must not wait on the hardware: it gets no interrupt, so a spin on a register never
ends. It must not switch guest threads either. `clock_uncounted_edges()` counts the
back-edges left off, for a log.

A region that runs 2^30 back-edges without ending stops the run with a fatal error naming the
guest's lr: no poll can fire inside it, so a wait there, or a loop sized by the frontend's
input with no end in sight, would otherwise hang without a sign.

Commands a region sends the GPU go through the write-gather pipe, which hands them over 32
bytes at a time, and a sync command (a draw-sync token, a frame's end) takes effect when its
line is handed over. The region's bytes move every later line boundary, so the game's own
sync commands would take effect at other instructions, and their interrupts land elsewhere.
Before leaving the region, fill the pipe with no-ops (zero bytes, `gp_write8(0)`) to the end
of its line and then with as many as it held when the region began (`g_gp_len`): the game's
own bytes then fall on the same line boundaries as before.

### Write journals

Off the clock is not enough when the extra work also writes memory the game reads later:
drawing a model can set flags in its records, build a cache, take memory from an allocator
or change the GX library's record of the state it set, and the game's own code then takes
other paths. `mem_journal_begin(keep, n)` and `mem_journal_end()` undo such writes. Between
them RAM is read-only to the host, and the first write to each 4 KB page saves the page (a
write fault does it: a vectored exception handler on Windows, the SIGSEGV hook elsewhere).
The end puts every saved page back, but for the bytes of the kept ranges (guest addresses,
`[low, high)`): what the work was for, such as the display lists it built and the links that
reach them. Pages wholly inside a kept range are never saved. Only the guest thread may
write RAM while a journal is open, and journals don't nest. `mem_journal_pages()` counts the
pages saved.

A pass that runs every frame writes much the same pages each time, and a fault costs about
2 microseconds on Windows where copying the page costs a tenth of that. So a journal saves
any page one of the last four journals changed when it begins, and leaves it writable; only
the rest of RAM is made read-only, a run of pages at a time. At the end a page saved up front
that nothing changed is left alone and drops out after four journals. What is put back is
the same either way, since every page is saved before the journal's work writes it. The
record of those pages is kept for each user of the journal: `mem_journal_begin(keep, n, user)`
takes a number (0 to 3) that names the work. With one record for all, work that opens one
journal a frame finds only the pages of the others' journals since, and faults on all its
own. A stretch of up to four pages between two that stay writable is saved too, as protecting
it is one more system call. On a
24 MB RAM, making it read-only and writable again costs about 0.1 ms each way on Windows,
so each journal costs about 0.2 ms whatever it saves; a pass that needs one should open one
per frame, not one per object.

What was undone can still be needed for a moment later: a display list kept may use
vertices or a list built in memory that was put back. `mem_journal_end_undone(fn, user)`
ends the journal the same way and calls `fn` for each run of bytes it puts back, with the
bytes as the guest wrote them, so they can be swapped in while those lists run (in an
uncounted region, so no interrupt or other thread sees them) and swapped out again.

### Host memory and diverted output

Kept ranges are still the game's memory. Display lists and queue nodes kept there move what
the game itself puts after them, and a replay at another setting (or a netplay peer without
the extra work) then has other bytes in RAM, though it runs the same. Two pieces keep the
extra work's results out of the game's memory altogether.

`mem_host_block(size)` gives a block of host memory at physical addresses the console doesn't
have: past RAM and its guard of zeros, up to 32 MB. The game never points into it, the state
hash (`GCN_STATE_HASH`) and the write journal leave it out, and the guest's code, the
write-gather pipe and display lists (`CALL_DL`) read and write it as they do RAM
(`mem_phys_end` tells `dma_fit` where it ends). Extra drawing can build its lists and nodes
there, under a journal that keeps nothing, and link them into the game's structures only for
as long as the game runs them.

`gp_divert_begin()` and `gp_divert_end()` keep the extra work's GX commands out of the FIFO in
RAM. Between them, a line the write-gather pipe writes at the FIFO's write pointer goes
straight to the command processor: the FIFO's memory, the write pointer and the pipe's
partial line stay as the game left them, so the game's own commands after it land where,
and are handed over when, they would have without it. The game's partial line is handed over
at the start (it came first), and the drain skips its bytes when the line reaches the FIFO.
Output the guest redirects elsewhere meanwhile (a display list it builds) is written as
always. Begin refuses, and the output goes into the FIFO as before, when the command
processor has not read the FIFO up to the write pointer (the GP stopped at a breakpoint, or
not linked to the CPU's FIFO); `gp_divert_counts()` says how often it diverted and refused.

`GCN_CLOCK=host` restores wall-clock time (the ticker thread polls for due events every
200 µs). `GCN_TIMESCALE=N` paces virtual time at N× real time (0: unpaced; `--fast` on
the game, and the benchmark's default). `GCN_CLOCKLOG=1` prints once per virtual second how
virtual and host time compare, the work per presented frame and the sound delivered.
A game can change the pace while it runs (`clock_set_scale`, for a stretch the player only waits
through): the pacer keeps its lead or lag across the change, so putting the pace back does not
make the guest wait for the time it saved. Guest time, and so a replay, does not change.

`GCN_FRAMETIME=1` prints a line per frame from each thread: the guest's interval between
presents and how much of it the GX front end took, the batch's shape, and the renderer's
time to issue it (`[rt]` for the flat pass, with the texture and vertex uploads' share and
the EFB copies'; in stereo `[eye-rt]` adds, per eye, the flat pass's time and the eye's
own). A batch whose textures took more than 5 ms also gets an `[rt-tex]` line: how many
textures were deleted and in what time, and how many were uploaded, their size and time. `GCN_XFSTATS=1` prints, per frame over every 64, what the vertex transform was asked
for: vertices, how many carried a normal, how many had a lit colour or alpha channel,
light evaluations, texgens, and the texgens with a post matrix or an emboss -- which is
what decides where the transform's time goes. `GCN_APPLYSTATS=1` prints every 64th frame, per pass, how
many state applications there were and which groups of GL state each actually sent --
program, projection, viewport, TEV registers, textures, samplers, blend and so on -- which
is what a state application costs on a given game. `GCN_EYE_FULLFLAT=1` and
`GCN_EYE_KEEPDEPTH=1` undo the two stereo savings described in `graphics.md`, for
measuring them.

## Textures

`GCN_TEXLOG=1` prints a line per decoded texture: frame, id, guest address, format, size and
how many top-level texels are not black -- which tells a texture the game never wrote (all
zero) from one the shader mishandles. For an indexed texture it adds the palette entries the
texels use, decoded, and which palette variant this is. `GCN_TEXDUMP=<dir>` writes each
texture's top level as `<dir>/tex_<id>.png`, alpha forced opaque.

`GCN_TEXPACK_LOG=1` prints, with a texture pack picked (`graphics.md`), a line per file that the
pack puts on the GPU: frame, name, size, format, levels, memory, and how long the thread took to
read it and the renderer to upload it. When nothing is left to load, a line has the totals, with
the longest time that one frame spent on the pack. `GCN_TEXLOG`'s lines have each texture's
name in a pack (`name=`).

`GCN_TEXPACK_FAIL=1` acts as if the graphics driver refused every slice of a compressed file, so
each goes up a level at a time. With `2` every upload fails, so the game's textures stay. `3` acts as
if the driver drew each compressed file wrong until it goes up a level at a time, and `4` as if it
drew every file wrong, so the game's textures stay. `GCN_TEXPACK_STORAGE=0` makes the storage with
`glTexImage2D` as if the driver had no `glTexStorage2D`: one driver then draws some sizes black, and
the check must find it (`graphics.md`, "Texture packs").

The texture cache checks a texture's texels once per frame, assuming a game does not rewrite
a texture between two draws of one frame. `GCN_TEXHASH_ALWAYS=1` checks on every lookup; if
an artifact goes away under it, the game is doing exactly that. (Palettes are not subject to
this: an indexed texture is decoded once per distinct palette its texels see, so a font drawn
black for a shadow and then white in the same frame gets both.)

An EFB copy lives on the GPU and is never written to RAM, so a lookup at its address returns
the copy -- until the RAM there changes. The copy's destination is fingerprinted when it is
made and checked once a frame (every lookup under `GCN_TEXHASH_ALWAYS`); when it differs, the
game has loaded something else into that memory, and the copy is dropped so the texture is
decoded from RAM. Before this a copy outlived its memory: a texture loaded where an old copy's
buffer had been was drawn as that copy -- black, or a stale screen -- for as long as it was in
use, which every lookup prolonged.

## Finding a draw or a function

- `GCN_DRAWLOG=<frame>` lists every draw in one frame with its index, its projection (type
  and the XF scales and offsets, since a frame may use several), its depth band and
  view-space box, and its textures by id and content hash (the hash is the same in every
  run; an EFB copy is starred); in stereo it also prints, per draw the eye makes, which
  layer the eye gave it (`[eyedraw]`: world, sky, the foreground or HUD bands, the HUD
  frame). `GCN_DRAW_SKIP=a-b` then drops a range of them, in the eyes too, to attribute a
  piece of the image to the draws that made it. In a frame shown widescreen it also gives
  each draw's viewport and scissor across, in EFB pixels (`vp=`, `sc=`), and the `b` its x
  is mapped by (`wide=`; 0 is centred, `as-drawn` is left as the game drew it; see
  graphics.md, "Widescreen"): which of a HUD's pieces are anchored to a side. `sc-kept`
  marks a draw whose scissor stays as drawn (a split view's, or a scene's under
  `render_set_wide_scene_scissor`).
- `GCN_PIXEL=x,y[;x,y...]` (EFB pixels) with `GCN_DRAWLOG` reads each listed pixel back
  after every draw of that frame and prints it, colour and 24-bit depth, whenever it
  changed, with the draw's index: which draws touch a pixel and what each leaves there,
  from one frame. This is what found a shadow pass darkening a whole terrain -- the draw
  that blackened the ground was six indices long, and every probe before it had been read
  through later draws that painted over it.
- `GCN_COPYDUMP=<dir>` with `GCN_DRAWLOG` writes every texture copy made in that frame
  as it was produced, twice: its colour, and its alpha as grey (`copy_<frame>_<n>_tex<id>`).
  `GCN_COPYDUMP_SIZE=WxH` writes every copy of that size instead, in whatever frame: a
  render to texture done once, at a moment that differs from run to run, is caught
  without knowing the frame.
- `GCN_DRAWLOG_COPY=WxH` logs, like `GCN_DRAWLOG`, every batch holding a copy of that
  size, and `GCN_PIXEL` probes it too. Both forms of the log list the copies between the
  draws (`[copy] after draw n`, with the copy's texture id and format, and `clear` for a
  copy that clears the rect it takes), give each draw's
  whole projection (the last two figures are the z scale and offset), mark a draw made
  with clipping off `noclip`, and print the q of the first texture coordinate.
- `GCN_COPYLOG=1` also says how many draw commands the batch holds since its last copy
  and the front end's running draw count (`draws=`, `seq=`): a copy with nothing drawn
  before it, or a count that does not move between copies, means the draws never
  reached the parser. It also prints each copy written back to RAM
  (`gx::set_copy_writeback`) as the guest thread lands it, or drops it because the game no
  longer wants it, with how many of its bytes are not zero.
- The draw log's verbose form (`GCN_DRAWLOG_VERBOSE=1`) also prints the pixel format and
  each bound map's mode register (wrap, filters, LOD bias) and image format; for an EFB
  copy, the format it was copied in and whether it is read through a palette
  (`fmt7=8(copy 10 pal4)`: a 4-bit intensity copy bound as CI4).
- `GCN_LIGHTLOG=<min verts>` prints, once per distinct lighting setup (channel controls,
  materials, ambients, light colours and attenuations; a light's position and direction
  move every frame and are not part of it), the channel and light registers of a draw of
  at least that many vertices, with the raw colours of its first vertices, how many
  distinct alphas they carry, the colour layouts and -- live, so only under
  `GCN_XF_SYNC=1` -- the colour arrays. A draw here is a front-end draw, before the batcher
  merges runs of them: a terrain of thousands of six-vertex tiles never reaches a
  threshold its merged draw-log entry would.

## Reading a TEV program

Each of these regenerates the fragment shaders (the cache keys programs by their source,
so the variants never mix with the real ones).

- `GCN_TEV_STOP=<n>` ends every program after stage n and writes out what
  `GCN_TEV_REG` selects: 0-3 the TEV registers (prev, c0, c1, c2), 4 the texel the stage
  sampled, 5 its rasterised colour, 6 its konstant, 7 and 8 the two vertex colours as the
  fragment sees them; `GCN_TEV_ALPHA=1` shows the alpha as grey. The value is written
  opaque, so a blended draw covers whatever was under it. `GCN_TEV_STOP_STAGES=<n>`
  confines the stop to programs of exactly n stages, so a later draw of as many stages
  or more does not paint its own probe over the one wanted.
- `GCN_SHOW=prev|c0|c1|c2|konst|col0|col1|stages` (with `GCN_SHOW_ALPHA=1`) replaces the
  final colour without changing control flow -- every stage, the alpha test and fog
  still run -- so it cannot perturb what it measures. `stages` paints the program's stage
  count as a grey level, n/16, which says which program drew each pixel.
  `GCN_SHOW_STAGES=<n>` confines it to programs of exactly n stages;
  `GCN_SHOW_MIN_STAGES=<n>` leaves programs of fewer stages alone, which keeps a
  one-stage full-screen blit from painting its own value over everything.
  `GCN_SHOW_SPLIT=<x>` shows the value only right of EFB column x (in the target's own
  pixels: 640 is the middle at `--scale=2`), so the probe and the normal image are read
  off one frame. Since GCN_SHOW writes an opaque colour too, a blended draw that touches a
  pixel last covers it; `GCN_PIXEL` is the tool when that is the question.
- `GCN_TEX_WHITE=1` makes every texture sample opaque white, leaving a draw's colour to
  its channels and konstants; `GCN_RAS_WHITE=1` does the same to the rasterised colour.
- `GCN_DUMP_SHADERS=1` prints every program's source as it is compiled, which at start-up
  is all of the cache: the one wanted is found by its stage count and the maps it samples.
- The frame a run presents at a given count is not the same moment in every run: under
  load, or flat out (`--fast`), the attract sequence drifts by hundreds of frames, and
  two runs reach "frame 10600" in different scenes. Probes that compare pixel values
  across runs are unsound; the split, the stop by stage count and `GCN_PIXEL` all exist
  so that one run answers the question.
  `GCN_DRAWLOG_VERBOSE=1` adds each draw's TEV setup (stage orders, colour and alpha
  combiners, konst selectors, the colour registers and konsts, alpha test, Z and blend
  modes), for a draw with indirect stages its indirect registers (`indmtx=` the three
  matrices, `indcs=` the coordinate scales, `iref=` the stages' maps and coordinates,
  `indcmd=` each TEV stage's indirect command) as the raw BP words, and its first vertices
  with colours and texture coordinates.
- `GCN_MTXLOG=<frame>` prints the position matrix and projection of every draw in that frame;
  `GCN_PNMLOG=a-b` lists the position matrices used over a window of frames.
- `GCN_WATCH=a,b,c` (with `GCN_MTXLOG` set) prints those guest addresses every frame;
  `GCN_PEEK=a,b` prints them in the crash dump.
- `GCN_RAM_DUMP_AT=<frame>,...` writes the guest RAM at the end of each of those submitted
  frames (the count `GCN_INPUT` keys on) to `GCN_RAM_DUMP_DIR` as `ram_<frame>.bin`, from
  the guest thread; for finding a game's variables by comparing its memory over a scripted
  run. The log line names the presented frame it was taken at too, the number the frame
  dumps carry, so a dump can be matched to what was on screen. The dump is physical RAM: a
  game that maps memory through its page tables has its paged variables wherever their
  pages happen to be, and its page table (in the dump too) says which virtual page each is.
- `GCN_TOKLOG=1` prints every PE token as it is signalled, and every draw-done (finish)
  as it is raised and acknowledged, with a note when one is raised while the last is
  still pending.
- `GCN_COPYLOG=1` logs EFB copies; `GCN_GXSTATS=1` prints per-frame GX counts.
- `GCN_PEEKLOG=1` logs the guest's reads of the EFB's depth and the renderer's snapshots (graphics.md, "Depth peeks"); `GCN_EFB_PEEK=0` turns depth reads off.
- `--sample` reports once a second which guest functions each guest thread is in, by
  walking the guest's own stack; names come from the game's `symbols.txt`.
- Build with `-DGCN_TRACE_CALLS=ON` to keep a real guest call stack, printed by the crash
  dump (`GCN_TRACE_DEPTH` sets how many frames). Compiling with `-DGCN_WATCH` adds
  `GCN_COUNT=addr,...` (call counts per function, printed on interrupt),
  `GCN_WATCH_ADDR=<hex>` (report every change to that word; a page-mapped address is read
  with `vm_peek32` and is silent until the game maps it) and the store histogram below.
- `--log-all` enables every log category, including the DSP mailbox and DVD reads (off by
  default, since the game reads the disc every frame);
  `--log=exi,dsp` enables just those (`cpu os hw dvd gx vi si exi dsp ai thr`).
- Build with `-DGCN_GUEST_CHECKS=ON` to call the game project's consistency check (a
  function installed with `debug_set_guest_check`, which inspects the guest's own data
  structures and reports the first thing wrong) at every interrupt poll, after every
  runtime write into guest memory (DVD, ARAM and locked-cache DMA) and at every presented
  frame. The first failure prints what was wrong, where in the runtime it was noticed and
  the thread dump, then exits (`GCN_GUEST_CHECK_CONTINUE=1` to carry on instead). Since a
  replay is exact, the way to a heap corruption is: replay the run with the checks on,
  read the corrupted word's address off the report, replay again on a `-DGCN_WATCH` build
  with `GCN_WATCH_ADDR=<that>` and the store that did it is named. A check that fires
  right after a DMA names the runtime itself.
- `GCN_GUARD=<hex address>` watches one word at the same points without any build option:
  every interrupt poll, every presented frame, and after each of the runtime's own writes
  into RAM (DVD, ARAM and locked-cache DMA, EFB copy write-back, `dcbz`). Each change is
  printed with where it was noticed, and a runtime write that covers the word is named as
  it happens. A change noticed at a poll or a frame was the guest's own store, made since
  the last check; `GCN_RAM_DUMP` at the crash and the guest's stack (back chain at r1,
  saved LR at +4) take it from there.

## Finding a game's per-frame steps

A game that steps its simulation by per-frame constants runs at double speed when paced
at twice its native frame rate; running it at that rate for real means finding every step
and halving it. The mechanism is in three parts: a static candidate list that the game
project makes from the generated C (a store of a value computed from the old value at the
same address: `x += t`, `x *= k`, `x = x*k + b`, or an integer `x += 1`), two runs of a
`-DGCN_WATCH` build that narrow it, and the recompiler's `steps.txt`, which scales what is
left.

- `GCN_STORE_HIST=<from>-<to>` (debug build) counts how often each store site in the
  recompiled code ran between those two presented frames and prints the table when the
  window closes, one `[sthist] <pc> <count> <streak>` line per site. A site that ran once
  per frame of the window is a per-frame step; one that ran two hundred times is in a loop
  over objects or vertices; one that did not run is not in this scene. The streak counts
  the frames it ran in that directly followed another frame it ran in, which tells a step
  that is only active for part of the window (a countdown runs on consecutive frames) from
  one that fires on events.
- Two histograms over the same stretch of virtual time, one at the native rate and one at
  twice it (a replay by time, `GCN_VI_RATE=2`), sort the sites by what drives them: a site
  the game runs per frame runs twice as often in the second, one driven by time -- the
  sound library on its DSP interrupt, a timer -- as often in both, and must not be scaled.
  A writer watch (`GCN_STORE_HIST_PCS`, below) records every store in the window, which
  slows a run many times over: keep its window short.
- Integer increments in the SDK are not steps however often they run: the retrace count,
  taken every other frame, leaves `VIWaitForRetrace` waiting for a change that never
  comes.
- `GCN_STORE_HIST_PCS=<file>` (hex addresses, one per line) adds, for every address one of
  those sites wrote, who else wrote it: `[stwr] <addr> <pc>:<count> ...`. That tells a
  value carried from frame to frame (its only writers are steps) from a temporary that
  something assigns afresh each frame before a step adds to it, which must not be scaled.
- `GCN_READERS=<file>` (hex guest addresses or `lo-hi` ranges, one per line) is the
  readers' side: within the same window, which code loads those addresses, printed as
  `[readers] <addr> <pc>:<count> ...`. It answers where a value whose unit the frame rate
  changes (a speed the game measures as this frame's position minus the last one's) is
  consumed, which no static search tells apart from the other structures with a float at
  the same offset.
- `steps.txt` in the game's tables lists, per instruction address, which operand (`A`, `B`
  or `C`) carries the value from the previous frame. The recompiler emits that instruction
  through `runtime/step.cpp` (`ppc.translate_step`): `x += t` becomes `x += s*t`, `x *= k`
  becomes `x *= k^s`, `x = x*k + b` keeps its fixed point and approaches it at `k^s`, and an
  integer increment is taken on every `1/s`-th frame. The game sets `s` with
  `step_set_scale` (0.5 at twice the native rate) and calls `step_frame()` once a game
  frame. A patch in `patches.txt` at the same address wins.
- A third column gives the power of `s` a site takes, 1 when absent. A game that
  integrates a body by Verlet (`x += (x - x_prev) + F`, the displacement carried whole and
  the force acting over the square of the step) is not a rate: the force's additions are
  listed with power 2 and the position step is left alone, and the speed the game then
  derives (`x - x_prev`, in units of the step) is stored with the letter `R` and power -1,
  which scales the whole result back to the game's units for everything that reads it. The
  letter `P` on an add or subtract raises operand B to the power instead of scaling it,
  for the `1 - k` that sits beside a `k * x` when a damping is split into the part kept
  and the part lost. Those sites are read out of the code, not found by the histogram,
  and the game project keeps them in a table of their own that its emitter copies in.
- `GCN_STEP_SKIP=<file>` leaves the listed sites (hex addresses or `lo-hi` ranges) unscaled
  and `GCN_STEP_ONLY=<file>` scales only those: how a site that breaks the game is bisected
  out of a list of hundreds without a rebuild.
- `GCN_STEP_POW=<file>` (lines of `<hex address> <power>`) gives the listed sites that power
  instead of the table's, for trying a reading of a site -- a force as a rate, a difference
  converted or not -- against a run at the native rate before it goes into the table.
- A body the game integrates in N passes a frame, each pass a complete step of a fixed
  size (its forces, dampings and constraint corrections all inside the pass), is not
  served by scaling the sites in the pass: that runs N passes of size s per paced frame,
  N/s a game frame, and the dampings and corrections act too often, so the body is
  stiffer and more damped than the game's. It runs as the game's own with N*s passes
  of the original size per paced frame: the game patches the count and brackets the
  loop with `step_override(1)` and `step_override(NAN)`, under which every site returns
  the scale 1. Only what runs once a paced frame outside the loop (a control law, a
  measurement over the frame) keeps the table's scaling. A writer watch on one
  accumulator over a frame (`GCN_WATCH_ADDR`) shows the passes directly: the same
  sequence of stores N times between two frame marks.

What this cannot tell apart on its own is a counter from a cursor: an integer stepped by
four was a buffer offset whose halving faulted the GX flush, and one stepped by another
word was a sum that stalled the game, so the game project's list keeps integer steps to
those that count by one. The method and what it found are in the game project's notes.

## Motion telemetry

`runtime/telemetry.h`: a game publishes its vehicle's motion once a game frame, and
`--telemetry[=host:port]` on the desktop (or `GCN_TELEMETRY`, empty for the default) sends it
as SimRacingStudio's custom-game API packet to `127.0.0.1:33001`. `GCN_TELEMETRY_LOG=1`, or
`log 1` in `telemetry.txt`, prints what is sent twice a second, plus every ease to or from rest
and every crossfade.

The motion never steps where the game did not: a motion platform moves a person. The output
eases to and from rest and crossfades across anything the game marks
`Motion::discontinuity`. It is not limited in range or rate unless a `telemetry.txt` key
asks (`max_angle`, `angle_rate`, `yaw_rate`, `max_accel`, `accel_rate`; 0, the default, is
none): a platform has its own travel and speed, and the limits, which used to be on, only
made the motion tamer than the game's. The reasons are in `publish()`. A game still has to
mark its own discontinuities and must not difference across a pause: a frozen vehicle reads
as a dead stop. Noise the game sends arrives as noise; smoothing is the game's.

`yaw` is the angle the platform itself turns to, never the vehicle's heading: a platform
turns a couple of dozen degrees at most, so yaw is always relative, and the game decides
when there is any -- the nose against the way the vehicle is moving in a slide, a spin --
from what a driver feels through the seat. There used to be a `yaw_heading` flag that took
a heading and washed it out instead (`yaw_washout_s`). It turned the platform with every
corner, which was jarring, and game after game had to be moved off it onto the slip; it is
gone, so that a new game does not start from it.

Two things more are the game's to choose. `suspension` (each wheel's compression, with
`has_suspension`) is the road texture: the springs' movement about their running mean, on
heave, pitch (front against rear) and roll (left against right), so the bumps come through
as the wheels met them; it goes into the packet's suspension fields too. A game without
suspension to read gives `roughness` (0 to 1) instead, and gets bumps of random size ringing
in a damped spring over a finer grain, growing with speed. Without either a platform sits
dead still on a straight; with filtered noise alone it felt like noise, all one note. `rpm`, `max_rpm` and `gear` go to the packet for a shaker's engine
effect: SimRacingStudio plays a recorded engine (an FMOD car-engine event, by rpm) on the
shakers' sound card, so a step in the revs is a thump. The revs ease to rest with the motion,
winding down when a race ends or pauses and back up after, rather than cutting out. `telemetry::set_default` gives a key a game's own default, which `telemetry.txt` still
overrides: a vehicle's gains, or a faster `yaw_rate` for a spin.

The packet is version 102 of SRS's "api" format. Its layout comes from SRS's own listener,
which unpacks it with Python's `struct` format `3sI50s50s50sfffifffffffffffIIII` and no
byte-order prefix, so in Python's native alignment: 236 bytes, a pad byte after the `api` tag
and two after the three 50-byte strings. Field names, in order: tag, version, game, vehicle,
location, speed (km/h), rpm, max rpm, gear, pitch, roll, yaw, lateral velocity, lateral,
vertical and longitudinal acceleration, four suspension travels, four wheel terrains. A version
103 with longitudinal velocity, steering angle, fan powers and wind direction also exists. Its
field order is not known, so it is not sent. A listener that decodes with that same format string
is the way to test without moving a rig, given SRS holds 33001: send to another port.

## The command stream

When the GX parser derails -- a draw in a vertex format the game never set, or a partial
command it waits on forever (`FIFO parser waiting on a ...-byte partial command`) -- the
question is whether the bytes it was handed are the game's. `GCN_FEED_DUMP=<path>` writes
every byte handed to the parser, in order, with a `<path>.idx` of `offset address length`
per chunk, so the stream can be decoded offline and each offset mapped back to the FIFO
address it came from. `GCN_FIFO_DUMP=<path>` writes the GP FIFO's memory, base to end, in
the FIFO dump that the interrupt and fault handlers print. `GCN_RAM_DUMP=<path>` writes the
guest RAM when `call_indirect` finds no function at its target, for seeing what the code
there is and where it came from.

## Panics and faults

A game's `OSPanic` should be listed in its `hle.txt`: the replacement prints the message and
a guest backtrace and exits, instead of spinning in `PPCHalt` looking like a hang. The report
goes to stderr, to the crash record (first line only) and to `<save dir>/panic.txt`, which is
the one to read on a device after the fact. A host fault inside guest memory prints the
guest address and every thread's registers.

A read of the physical window above RAM, below the page table's window at `GCN_VM_LO`, is not
a fault. Nothing is there on the hardware, and such a read gets nothing back (Dolphin gives
zeros), so a game can make one and never know: an index taken from a register that one path
of a function never set, which held a pointer, reads a table entry megabytes past the end.
The first megabyte past RAM is committed as zeros (`mem_init`); a read further on maps its
page read-only, as zeros, as it comes (`mem_recover_unmapped`, through
`plat_set_fault_recovery`) and runs again. The first prints `[mem] read of physical
<address>, past the end of RAM (lr <guest lr>)`, and later ones say nothing. Every run reads
the same zeros, so replays and the state hash keep. A write there is still a fault.

On the desktop the crash record is `<save dir>/crash.txt` (`saves/` unless the frontend sets
another): `fatal()`, a host fault and a failed guest check each append their one line there
with the local time, and nothing trims it. A run whose stderr reaches nothing that outlives
it -- on Windows, no handle at all, or a console window made for this process alone, as from
a launcher or a double-click -- sends stderr to `<save dir>/last-run.log` instead, replaced
each run with the one before kept as `last-run.prev.log`. That log keeps its first MiB and
at least the latest MiB (a marker line shows where it was cut), and is unbuffered, so the
report of a crash is always at its end and whole. A stderr that is a file, a pipe or a shared
console is left as it is, with one exception: a file opened with write-through (PowerShell's
`Start-Process -RedirectStandardError` opens its files so) is opened again without it, at
its end, and put in its place. The C runtime writes an unbuffered stream that is not a
console in pieces, one write for each literal run and each conversion of a printf, and with
write-through each of them waited for the disk: one line of a few hundred characters took
40-250 ms of the thread that printed it, which a paced test run launched that way showed as
a stop of the guest.

`OSResetSystem` belongs in `hle.txt` too. Games return to their title by resetting the
console, after a death or a quit, and the runtime emulates no reboot. Left to the SDK, a
restart clears the exception and interrupt tables at 0x80003000 on its way to loading the
apploader, and the next interrupt calls a null handler (`call_indirect: no function at
00000000`, with an OS idle loop for its LR). The replacement prints `[reset] the game reset
the console (restart, code N)`, closes the input log and hands over to the frontend's reset
handler (`set_reset_handler`). The desktop runs itself again (not in a replay), the
headset app starts its activity again in a new process, and the harness and the benchmark
exit 0. `GCN_RESET_AFTER=<seconds>` makes a reset happen that far into guest time, for
trying a frontend's restart without playing to one.

## The guest heap

The SDK's OSAlloc keeps no record of who owns a cell, so when a game panics on a failed
`OSAllocFromHeap` the message is all there is. Two things fill that in, both in
`runtime/heap_trace.cpp`:

- Every panic report ends with the heaps walked out of guest memory: each heap's size, free
  total, number of free blocks and largest free block, and the allocated total -- which
  answers whether the heap was exhausted or fragmented. Any failed allocation prints the
  same, whether or not the game then panics.
- `GCN_HEAP=1` keeps a table of live cells keyed by the caller's return address and the one
  above it (games reach the allocator through thin wrappers), and prints it grouped by
  caller on any failed allocation or panic. `GCN_HEAP=<frames>` prints it every so many
  presented frames, to watch a trend before the crash.

Both need four one-line patches in the game's `patches.txt`, hooking `OSAllocFromHeap`'s
entry and both of its returns and `OSFreeToHeap`'s entry; the entry hook takes the address
of the SDK's `HeapArray` variable, which is where the report finds the heaps. Each line
keeps the instruction it replaces -- the first instruction of `OSAllocFromHeap` is
`mulli r0,r3,12` and `OSFreeToHeap`'s is `mflr r0`, and the returns are `blr`:

```
<OSAllocFromHeap>      heap_trace_alloc(c, <HeapArray var>); c->r[0] = (uint32_t)((int32_t)c->r[3] * 12);
<its NULL return>      heap_trace_alloc_result(c, 0); RET();
<its normal return>    heap_trace_alloc_result(c, 1); RET();
<OSFreeToHeap>         heap_trace_free(c); c->r[0] = c->lr;
```

`HeapArray` is the small-data word `OSAllocFromHeap` loads first (`lwz r3, off(r13)`), and
`r13` is set by `__start`. Without the hooks the panic report says the heaps were not traced.

## System fonts

The SDK's `OSInitFont` reads the console's two system fonts (ANSI and Shift-JIS) from the
IPL ROM over EXI. The runtime serves them at the ROM offsets the loader reads, from one of
these places:

- **The player's own IPL dump**, which holds the console's real fonts. Nobody may ship these,
  so the player dumps the IPL from their own console. The runtime reads `<save dir>/IPL.bin`
  (or `ipl.bin`), or the file `GCN_IPL` names. It uses the dump only if the file is 2 MiB
  and the CRC-32 of the ROM is a known good dump (the list Redump keeps: NTSC 1.0, 1.1 and
  1.2, MPAL 1.1, PAL 1.0 and 1.2, Triforce 1.0). It takes the Shift-JIS font from offset
  `0x1AFF00` (`0x4A24D` bytes) and the ANSI font from `0x1FCF00` (`0x2575` bytes). These
  bytes are outside the scrambled part of the ROM, so they are read as they are.
- **The substitutes**: two pairs of Yay0 fonts made with Dolphin's gc-font-tool, not
  Nintendo's. The runtime loads them from `fonts/` in this repository, or from
  `GCN_FONT_DIR`. A missing or invalid file is logged, and the game's system text is then
  blank.
  - **Rounded**, in `fonts/rounded/`: from M PLUS Rounded 1c (SIL Open Font License 1.1,
    `fonts/rounded/font-licenses.txt`, which also names the Dolphin commit they come from).
    Its shapes and widths are closer to the console's font. This is the fallback without a
    dump.
  - **Droid Sans**, in `fonts/`: Dolphin's older pair (Apache-2.0,
    `fonts/font-licenses.txt`). It is narrower than the console's font.

The setting `graphics.system_font` (Graphics > Text > System font) chooses:

- `console` (the default) uses a good dump when there is one, else the Rounded substitute.
- `rounded_substitute` always uses the Rounded substitute.
- `droid_sans_substitute` always uses the Droid Sans substitute.

The old value `substitute`, from before there were two substitutes, still loads and means
`droid_sans_substitute`, the font it chose then. A choice's `.alias()` (`settings.h`) maps an
old name like this. The setting applies after a restart. At boot the log has one line,
`[ipl] System font: ...`, that says which font is in use and, for a substitute, why: no
dump, the wrong size, an unknown CRC-32, no fonts at the offsets, or the setting. The menu
shows the same text under the setting.

`GCN_IPL_ANY_HASH=1` takes a dump with an unknown CRC-32. It is for tests only: a made-up
2 MiB file with the substitutes at the two offsets checks the path without a real dump.

The font is guest data, so a replay must use the font its recording used. Runs with
different fonts part at the first frame that lays out system text. In a netplay session both
players use the Rounded substitute, and they compare a digest of the fonts in use
(`exi_font_digest()`) when they connect.
