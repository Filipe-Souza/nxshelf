# NX Shelf

A Nintendo Switch homebrew app (`.nro`) that browses a library of your own game
backups on an HTTP server and installs them straight to the console. No PC-side
tool has to push anything: you pick games on the Switch, it pulls them.

With [NSP Indexer](https://github.com/proconsule/nspindexer) as the server the
library is shown as a grid of game covers, each game with its updates and DLC
grouped under it. Any other server gets a plain file browser.

Supported packages: **NSP, NSZ, XCI, XCZ** (games, updates and DLC).

> **Status:** the download, unpacking, decompression, checksum and
> database-record logic, and the whole on-screen UI, are covered by an
> automated test suite on the PC (`./tests/run.sh`, 219 checks; the UI is
> driven through scripted button presses and its screens are saved to
> `tests/work/shots`). The parts that only exist on the console (the screen
> and button plumbing, content storage, home-menu records, tickets) compile
> against libnx but **have not been run on a real Switch yet**. Try it first
> with a small title you can easily delete again.

## Install

1. Download `nxshelf.nro` from the
   [latest release](https://github.com/Filipe-Souza/nxshelf/releases/latest)
   and copy it to `sdmc:/switch/nxshelf/nxshelf.nro`.
2. Start it from the Homebrew Menu. Prefer starting the Homebrew Menu by
   holding **R** while launching any game (full-memory mode): the on-screen
   keyboard only works that way, and big transfers have more room. Album
   (applet) mode works too, but then the address has to be set in the settings
   file.
3. Press **-** and enter your library address.

To start it from the HOME Menu instead of the Homebrew Menu, build the
[forwarder](#home-menu-icon-forwarder).

Requirements: Atmosphère with the usual signature patches (the same ones your
other backup installers need).

## Library address

| Server | Address to enter |
| --- | --- |
| [NSP Indexer](https://github.com/proconsule/nspindexer) | `http://<server>:<port>/` — games view with covers (see below) |
| Any "Tinfoil-style" JSON index | URL of the JSON (`{"files":[{"url":...,"size":...}]}`) |
| Text list, one file URL per line (NSP Indexer's `?DBI`) | URL of the list |
| Plain web server folder (Apache/nginx/Caddy autoindex) | `http://<server>/path/to/games/` |

The server must support HTTP range requests (every normal web server does for
static files). If an index lists file URLs without the port you used, NX Shelf
fetches them through the address you entered, so NSP Indexer behind a mapped
port works without changes.

### Games view and covers

When the address answers like NSP Indexer (`?config` and `?titles`), NX Shelf
shows games instead of files. Covers are fetched **from the indexer itself**
(`?thumb=<TitleID>`), never from the picture's original host, so they also work
on a console that blocks Nintendo's servers. That endpoint, and a `?titles`
answer that is always valid JSON, need an NSP Indexer that has them; upstream
0.4 does not (the `updating-project` branch of the Filipe-Souza fork does).
Without the endpoint the grid still works and shows lettered tiles instead.

Each cover is downloaded once and kept in `sdmc:/config/nxshelf/covers`
(about 260 KB per game); delete that folder to fetch them afresh. Files the
indexer could not match to a game are only visible in the files view (**Y**).

The address is stored in `sdmc:/config/nxshelf/config.ini`, which you can also
edit by hand:

```ini
url=http://192.168.1.10:8079/
token=            # access token, if the library asks for one (see below)
storage=sd        # sd or nand
verify=1          # check every file against its SHA-256 before registering it
tls_verify=0      # 1 to validate HTTPS certificates
```

### Access token

NSP Indexer can be closed to everyone without an access token (`nsp_...`,
made on the server with `php tools/token.php mint <label>`). Enter it under
**Options > Access token**, or, since 64 characters are a lot to type on a
console, put it in the settings file from a computer as `token=nsp_...`.

NX Shelf trades the token for a session when the library is opened and signs
in again by itself when the session ends (after 12 hours, or when the server
restarts). The session is kept in memory only. It is sent to the library's
address and nowhere else: when the server keeps its files in object storage,
the download itself goes to the storage without it.

The token is stored as plain text in the settings file, so anyone with the SD
card can read it; revoke it on the server if the card goes astray. Over plain
`http://` the token can be read on the network, so use an `https://` address
(and `tls_verify=1` if the certificate is a real one) when the network is not
yours alone.

## Controls

| Button | Games view | Game page | Files view |
| --- | --- | --- | --- |
| D-pad / stick | Move (hold to repeat) | Move | Move |
| L / R | Page up / down | | Page up / down (also left / right) |
| ZL / ZR | First / last game | | Top / bottom |
| A | Open the game's page | Install everything ticked | Open folder, or install the file (or all selected files) |
| X | | Tick / untick a file | Select / unselect a file for a batch install |
| B | | Back | Up one folder, then back to the games |
| Y | Switch to the files view | | Back to the games (reload, if there is no games view) |
| - | Options (address, SD card / system memory, checksums, reload) | | Options |
| + | Exit | | Exit |

A game's page lists its base file, updates and DLC. To begin with the game,
its newest update and all DLC are ticked, so **A, A, A** installs a complete
game. During an install, hold **B** for one second to cancel.

## Behaviour worth knowing

- **Checksums.** Every content file is hashed while it downloads and compared
  with the hash in the package's own metadata. A file that does not match is
  never registered; you are asked whether to install it anyway (some conversion
  tools rewrite files without updating the hashes).
- **Resume.** A title only appears on the home menu after all its files are in
  place. If an install is interrupted, run it again: files already on the
  console are skipped.
- **Network hiccups.** Dropped connections are resumed from the current byte,
  up to six times in a row.
- **Updates.** Installing a newer update removes the older update's database
  entry and those of its files that nothing else uses (same storage only).
- **XCI / XCZ.** Card dumps need a small header change to run from SD or system
  memory. That requires the `header_key` line of your console's own keys file:
  put `prod.keys` at `sdmc:/switch/prod.keys` (where Lockpick_RCM writes it).
  Without it, card images are refused before anything is written. NX Shelf
  contains no keys of its own.
- **System titles** are refused outright; only games, updates and DLC install.
- The screen stays on during an install. Pressing HOME pauses it.

## Building

```sh
./build.sh          # uses the devkitpro/devkita64 container
./tests/run.sh      # host build with sanitizers + end-to-end tests
```

Everything that gets built ends up in `build_results/`: `nxshelf.nro` (with
its `.elf` and `.nacp`) and, if you build it, the forwarder below.

With a local devkitPro install: `make` (needs `switch-dev`, `switch-curl`,
`switch-zstd`, `switch-zlib`, `switch-freetype`, `switch-libjpeg-turbo`).

The UI is plain software drawing into a 1280x720 buffer, using the console's
built-in font. `tests/nxshelf-ui` runs the very same UI code on a PC from a
list of button presses and writes the screens out as images, which is how its
layout is checked without a console.

### HOME Menu icon (forwarder)

`./forwarder/build.sh` makes `build_results/nxshelf-forwarder.nsp`: a small
title that puts NX Shelf on the HOME Menu with `poster.png` as its icon.
Starting it runs the `nxshelf.nro` on the SD card, with the full memory of a game and the on-screen
keyboard, and leaving NX Shelf returns to the HOME Menu. It contains no copy
of the app, so updating NX Shelf is still just replacing the `.nro`.

```sh
./forwarder/build.sh                      # keys from ~/.switch/prod.keys
./forwarder/build.sh /path/to/prod.keys   # or from anywhere else
```

- **It needs your own console's `prod.keys`.** A title the console accepts
  has to be encrypted with keys only a console has, so there is no forwarder
  among the releases and the NSP you build is for yourself: do not pass it
  on. The keys file is only read, in a container that has no network, and
  nothing from it is kept besides the NSP (`*.nsp` and `*.keys` are ignored
  by git).
- Install the NSP like any other, with DBI for example. It needs the same
  signature patches as backups do.
- The app is looked for at `sdmc:/switch/nxshelf/nxshelf.nro`, then at
  `sdmc:/switch/nxshelf.nro`. If it is at neither, the console says the
  software was closed because an error occurred.
- Use it with an `nxshelf.nro` built from the same sources (any release after
  0.1.0). The forwarder tells the app that it was started from the HOME Menu,
  and the app then ends the title the way the system expects. An older
  `.nro` works too, but leaving it makes the console say that the software
  was closed because an error occurred.
- `TITLE_ID=<16 hex digits>` and `VERSION=<x.y.z>` in front of the command
  change the title's ID (default `014e5853484c0000`) and the version the
  console shows (default `1.0.0`). `poster.png` may be any size; it is
  cropped to a square and stored as a 256x256 JPEG.

The title is [nx-hbloader](https://github.com/switchbrew/nx-hbloader) 2.4.5
(ISC licence), the loader behind the Homebrew Menu, with
`forwarder/nx-hbloader.patch` applied, packed by hacBrewPack 3.05 (GPL-2.0).
Both are fetched at a fixed commit when the build container is made
(`docker/forwarder.Dockerfile`); neither is part of this repository.

## Layout

```
source/              platform-neutral core (also built for the PC tests)
  http.c             libcurl: one-shot fetch, background fetch, resumable stream
  listing.c          JSON / text / HTML listings -> folder tree
  catalog.c          NSP Indexer's game list -> games with updates and DLC
  covers.c           cover pictures: download, SD cache, bounded memory
  gfx.c, image.c     drawing, text (FreeType) and JPEG decoding
  ui.c               every screen; talks to the device through ui.h's Platform
  container.c        NSP (PFS0) and XCI (HFS0 secure partition) file tables
  cnmt.c             title metadata -> content database record
  ncz.c              streaming NCZ decompressor (stream and block layouts)
  install.c          the install pipeline
  platform/nx/       console backend (ncm / ns / es), screen and buttons
  platform/host/     OpenSSL crypto for the test build
tests/               fixture generator, misbehaving test server, stand-in
                     indexer, scripted UI harness, checks
forwarder/           HOME Menu forwarder: build script and the loader patch
poster.png           the forwarder's icon
```

## Licence

NX Shelf is released under the [PolyForm Noncommercial License 1.0.0](LICENSE).
You may use, change and share it for any non-commercial purpose, as long as
every copy keeps the licence terms and the `Required Notice:` line at the top
of the `LICENSE` file. Selling it, or anything built from it, is not allowed.
