# Mods

A player can have files of the disc replaced by files from folders on their PC. The code is
`runtime/mods.cpp` (which mods are on, and the reads), `runtime/mods_file.cpp` (the checks on what
is in a mod's folder) and `runtime/mods_page.cpp` (the menu). `runtime/mods.h` says what each part
offers. Only the desktop frontend calls `mods::start`; the benchmark and the headset builds run
without mods.

## The folders

    mods/<folder>/mod.txt            name (required), version, author, description, game
    mods/<folder>/files/<disc path>  replaces that file of the disc

`mods/` is looked for beside the executable, then in the working directory. `mods.enabled` in
`settings.txt` holds the folders that are on, in order, with ` | ` between them. Where two replace
one file, the later one wins, with a line in the log. It is a `settings::Text`: a line of text that
a page draws itself.

## How a file is replaced

A game finds its files through the file table that the boot puts in memory. `mods::start` runs
before the boot. It makes a copy of the table in which each replaced file has its own size and an
offset past the end of the disc: from 0x57058000, the largest disc, or past the last file, in steps
of 0x8000. `iso_read` (`hw/di.cpp`) then answers:

- a read of the table from the copy,
- a read past the end of the disc from the mod's file, with zeros after its last byte (a game rounds
  a read up to 32 bytes),
- all other reads from the image.

So the SDK's own calls and the disc's audio stream get the new file, and the game sees its real size.
With no mod in use, `iso_read` reads the image as before.

An offset in the table has 32 bits, so all the replaced files together can have about 2.6 GB.

A game that has a file's offset or size in its own code or data, and does not read the table, would
not see the change.

## What is refused

Each with a line that starts with `[mods]`, and the disc's own file is used:

- a path that the disc does not have (letter case does not count, as in the SDK),
- a link of any kind, also a junction, and also one to a place inside the mod: a path is taken only
  if its canonical path is the same place,
- a name with `..`, a root, a drive, a backslash or a control character,
- `.rel` and `.dol`: code is recompiled at build time,
- an empty file, one over 1 GB, or one that cannot be read,
- a mod with more than 20,000 files and folders: none of it is used.

A mod is refused as a whole if its folder or its `mod.txt` is a link, or if `mod.txt` is missing,
over 64 KB, not UTF-8, has a line without `=`, has a key twice, has no name, or names another disc in
`game`. No path comes from `mod.txt`, `settings.txt` or an input log: folder names from those are only
compared with the folders that are there.

Nothing in a mod is loaded into the program or run.

## Replays and netplay

Mods change what the guest reads. The digest (`mods::digest`) covers the path, size and contents of
every replaced file, but not the mods' names or the files that lost to another mod. So two runs with
the same digest give the guest the same disc.

- **The input log** gets `# mods <digest> <files>` and a `# mod <folder>` line for each mod, in
  order. With no mods it gets nothing, so such a log is as it was before. An older build passes
  them by, as comments.
- **A replay** starts with the mods of its log, not those of `settings.txt`. `--set=mods.enabled=...`
  wins over the log, to try a mod on a recording. If the digest is not the log's, the run says so
  and goes on.
- **Netplay** compares the digest and the names (`netplay::add_check`). If they differ, the
  handshake stops and prints both.

On Windows the files stay open for the whole run and cannot be changed by another program. On other
systems a file that changes during a run gives the game the new bytes, and the digest is then wrong.

## Tests

`ninja gcn_mods_test`, then run it: descriptions, the list, damaged file tables, paths and links.
