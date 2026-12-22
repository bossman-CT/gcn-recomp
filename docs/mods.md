# Mods

A player can have files of the disc, and the textures the game draws, replaced by files from folders
on their PC. The code is
`runtime/mods.cpp` (which mods are on, and the reads), `runtime/mods_file.cpp` (the checks on what
is in a mod's folder), `runtime/mods_pack.cpp` (what the game gets for each changed file) and
`runtime/mods_page.cpp` (the menu). `runtime/mods.h` says what each part
offers. Only the desktop frontend calls `mods::start`; the benchmark and the headset builds run
without mods.

## The folders

    mods/<folder>/mod.txt            name (required), version, author, description, game
    mods/<folder>/files/<disc path>  replaces that file of the disc
    mods/<folder>/files/<disc path>/<entry>   replaces an entry of a packed file (see below)
    mods/<folder>/<name>/...         a folder that only the game's project knows (see below)
    mods/<folder>/textures/...       replaces textures, by the names of a texture pack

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

## Packed files

Many games pack files into one file of the disc. The loader does not know such formats. The game's
project can give it a maker from a static initializer (`mods::set_maker`, `runtime/mods_pack.h`):

- The maker gets every change of every mod, in order. A change is a mod's file with the disc's file that its
  path starts with, and the rest of the path. It can read all of them, and the disc.
- It answers with the files of the disc that differ. Each is a list of parts: bytes in memory, a range of
  a file of the disc, or a range of a mod's file. `iso_read` reads each part from where it is, so a large
  pack with one changed entry needs little memory.
- It can also refuse a change, say that a change lost to another, or give a warning. The log and the Mods
  page show all three. A warning is for data that the game may have no room for.

- It can note something for the mod's author, for data that is used. The log and the page show it.

A maker can have a folder of its own in a mod, beside `files` (the second argument of `set_maker`). Its files
have no place on the disc: each one is a change with `kNoFile`, and the maker decides what it changes. When the
maker makes bytes in memory from a mod's file, it names that change in `Made::also`. Then the loader knows that
the mod is in use. The digest covers these bytes as it covers all parts.

Without a maker, `make_whole_files` is used: a file replaces the disc's file, the later mod wins, and a path
that goes on after a file is refused.

## Textures

The PNG and DDS files below a mod's `textures` have the names of a texture pack's files, and the
texture packs' loader draws them ([graphics.md](graphics.md), "Texture packs"). `mods::start` gives it
the folders of the mods that are on (`texpack::set_mods`). It reads them with the pack's into one
index, in which each file has a rank: 0 for the pack, then the mods in their order.

- The highest rank wins. So a mod wins over the pack, and a later mod over an earlier one, also with
  a `$` name against an exact name of a lower rank. Within one folder, the pack's rules apply.
- A damaged picture gives a line in the log, and the game's own texture is drawn. The file of a
  lower rank is not tried.
- Links and unsafe names are refused as below, and the limit of 20,000 files applies to the folder.
- The memory limit (`graphics.texture_memory`) is for the pack and the mods together.

The guest never sees these pictures, so they are in neither the digest nor the input log, and netplay
does not compare them. In a replay they come from `mods.enabled` as it is now, not from the log, as
the texture pack does.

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
every replaced file, and for one made of parts, each part. It does not cover the mods' names or the
files that lost to another mod. So two runs with the same digest give the guest the same disc.

- **The input log** gets `# mods <digest> <files>` and a `# mod <folder>` line for each mod whose
  files are used, in order. With no mods it gets nothing, so such a log is as it was before. An older build passes
  them by, as comments.
- **A replay** starts with the mods of its log, not those of `settings.txt`. `--set=mods.enabled=...`
  wins over the log, to try a mod on a recording. If the digest is not the log's, the run says so
  and goes on.
- **Netplay** compares the digest and the names (`netplay::add_check`). If they differ, the
  handshake stops and prints both.

On Windows the files stay open for the whole run and cannot be changed by another program. On other
systems a file that changes during a run gives the game the new bytes, and the digest is then wrong.

## Tests

`ninja gcn_mods_test`, then run it: descriptions, the list, damaged file tables, paths, links and
`make_whole_files`.
