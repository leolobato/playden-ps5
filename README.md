<p align="center"><img src="docs/images/icon.png" alt="Playden icon" width="128"></p>

# Playden for PS5

**Play the Windows games from your Steam, GOG and Epic libraries on a jailbroken PS5.**

[![Discord](https://img.shields.io/discord/1562443095629373590?label=Discord&logo=discord&logoColor=white)](https://discord.gg/wd8UjExpPA)
[![Reddit](https://img.shields.io/badge/Reddit-r%2FPlayden__PS5-FF4500?logo=reddit&logoColor=white)](https://www.reddit.com/r/Playden_PS5/)

Playden is a launcher that runs on the PS5, adapted from [Playden for macOS](https://github.com/leolobato/playden).
You sign in to Steam, GOG or Epic, browse your library, download games, and play them. The Windows games run through
[prospero-win](https://github.com/mpereiraesaa/prospero-win), a port of Wine to the PS5. Each game gets its own
private Windows environment and its own tile on the PS5 Home screen.

> [!WARNING]
> **Alpha software.** Playden is an early, experimental project. It signs in to **your real Steam account**, downloads
> games with your licenses, and reads and writes your **Steam Cloud saves**. Read [Before you use it](#before-you-use-it).
> If you are not comfortable with these risks, do not use it.

![Playden's library on the PS5: Steam games as cover art, with Installed, All, Favorites and Hidden on the side](docs/images/library.jpg)

## Features

- **Steam sign-in with a QR code** (approve it in the Steam mobile app), **or with your account name and password.**
  Steam Guard email codes, Steam Mobile app codes and approval in the app are supported. The sign-in screen opens on
  the method you used last.
- **Your whole Steam library.** Search, sort, favorites, collections, ratings and notes, with cover art and store
  details. The library works offline from a cache. Your Steam collections show under Steam in the Library, read-only.
- **Downloads from Steam.** Queue games and watch progress. The Queue screen also lists the games being prepared, in
  the order they start; Prepare next moves a waiting game to the front. Choose a game's language, DLC and Steam beta
  branch before it downloads, pick a download server, and change the DLC of an installed game later.
- **Game updates.** Settings › Games › Manage installed games › Updates checks your Steam, GOG and Epic games for
  updates and new DLC, with each update's exact download size, and updates the games you select. A game's page also
  says when it has one.
- **Steam Workshop.** A Steam game's Game actions › Workshop items downloads, updates and removes your Workshop
  subscriptions for it.
- **Steam family sharing.** Games a Steam family member shares with you show in the Library and can be installed.
- **Friends.** The Friends tab lists your Steam friends and who is online.
- **Storage at a glance.** Settings › Downloads shows how much space is used, and Settings › Games › Manage installed
  games lists installed games by size or last played. Select several games and uninstall them together; saves are kept unless you choose otherwise.
- **Each game is its own PS5 app.** It gets a tile on the Home screen, so you can start it without Playden.
- **A private Windows environment per game** ("bottle"), so games do not share settings or files.
- **Steam Cloud saves.** Playden checks your Cloud saves before a game starts and syncs them after it ends. If the
  console and the Cloud disagree, you choose which one to keep. You can turn the automatic sync off in Settings and
  sync by hand from the Saves tab.
- **Per-game settings.** Graphics, frame rate, resolution, controller mapping, and how the game starts: pick any
  program from the game folder, edit its arguments and library overrides, or try a game Playden flagged anyway. A
  game's settings can be exported as a community recipe for
  [playden-ps5-recipes](https://github.com/leolobato/playden-ps5-recipes) ([format](docs/community-recipes.md)).
- **Graphics.** Direct3D 8–11 through [DXVK](https://github.com/doitsujin/dxvk), Direct3D 12 through
  [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) (kit 0.11 and later), OpenGL through Mesa's Zink, and
  Vulkan, all on the PS5 GPU's Vulkan driver.
- **Gamepad support.** XInput, DirectInput, Raw Input, Windows.Gaming.Input and the Windows multimedia joystick API,
  with rumble. Games see the DualSense as an Xbox controller, or, per game, as a PlayStation controller (a DualShock 4)
  for games that show PlayStation buttons; that choice needs a runtime kit with it. Controller layouts map any button,
  stick or trigger to a controller button, keys or the mouse, per game (runtime kit 0.33 or newer).
- **Local multiplayer.** Each signed-in PS5 user's DualSense is its own controller, up to four, for games with local
  co-op or split screen, through XInput and the HID gamepad APIs (runtime kit 0.18 or newer). Player 2 must sign in to the PS5 as another user (or a guest) with their own DualSense.
- **Mouse and keyboard.** Plug a USB mouse and keyboard into the PS5, or use a controller preset: the left stick as a
  mouse, or the D-pad as the arrow keys.
- **USB controllers (experimental).** Per game, up to four USB joysticks, wheels, flight sticks, RC radios, instruments
  or wired Xbox 360 controllers reach the game (Game settings › Controller › USB controllers).
- **Online play (experimental).** Playden can run Valve's own Steam client beside a game, so the game reaches
  Steam's servers, lobbies and friends as on a PC, and achievement unlocks show on screen. You choose it per game. It
  is off by default and has risks of its own. See [Online play](#online-play-experimental).
- **GOG games (experimental).** Sign in to GOG from your phone, and your GOG games join the Library next to your
  Steam games. They install, update and play like Steam games. See [GOG store](docs/gog-store.md).
- **Epic Games Store games (experimental).** Sign in to Epic with a code on your phone, and your Epic Windows games
  join the Library. They install, update and play like Steam games. Games that check Epic's ownership at start get
  your Epic sign-in. Choose an Epic game's DLC and language when you install it, or change them later. Epic cloud
  saves aren't there yet.
- **Rockstar games (experimental).** Grand Theft Auto IV, Grand Theft Auto V Legacy, Max Payne 3 and Red Dead
  Redemption 2 run through Rockstar's launcher after you sign in to your Rockstar Games account in Settings › Accounts
  › Publishers. See the [compatibility list](COMPATIBILITY.md) for each game's settings.
- **EA games (experimental).** Some Steam games that need the EA app, such as Mass Effect Legendary Edition, Need for
  Speed Most Wanted and Titanfall 2, pass EA's activation after you sign in to your EA account in Settings › Accounts
  › Publishers.
- **Ubisoft Connect games (experimental).** Some Steam games that need Ubisoft Connect, such as Far Cry 3 and Child of
  Light, start offline, without a Ubisoft sign-in. Others, such as Assassin's Creed Valhalla and Steep, activate online
  after you sign in to your Ubisoft account in Settings › Accounts › Publishers.
- **Denuvo games.** They run with kstuff-ng with Syscall User Dispatch loaded instead of kstuff (see
  [Requirements](#requirements)). Playden detects Denuvo in Steam and Epic games.
- **Web access.** Open Playden's web page from a phone or computer on the same network to read logs, manage a game's
  files and saves, upload a recipe as a game's settings, and sign in to GOG. See
  [Saves and game configs](#saves-and-game-configs).
- **Import Windows games.** Add game folders you already have, from a USB drive, an M.2 SSD or over FTP. No Steam
  account is needed. See [Import Windows games](#import-windows-games).
- **Install to internal or external disks.** Console storage, or an exFAT USB drive formatted on a Mac or PC. USB
  drives can change places: Playden and your games find them again.

See the [compatibility list](COMPATIBILITY.md) for the games we have tested.

### Planned

- Cloud saves for GOG and Epic games ([#1486](https://github.com/leolobato/playden-ps5/issues/1486),
  [#1482](https://github.com/leolobato/playden-ps5/issues/1482))
- GOG beta branches and older builds ([#1489](https://github.com/leolobato/playden-ps5/issues/1489))
- EA app games from EA's own store, and more EA, Ubisoft and Rockstar games
  ([#1474](https://github.com/leolobato/playden-ps5/issues/1474))

See the [roadmap](https://github.com/users/leolobato/projects/1) for what's coming next.

## Before you use it

Playden is alpha software. It is not affiliated with, endorsed by, or supported by Valve. Know these points before
you sign in:

- **It is an unofficial Steam client.** Playden talks to Steam's servers directly, the way the Steam client does. Valve
  does not support third-party clients. We know of no account problems from this, but the risk is yours to accept.
- **Your Steam session stays on the console.** Playden stores a Steam sign-in token on the PS5, **without encryption**.
  On a jailbroken console, anyone with file access (for example through FTP) can read it. To keep it off the console, turn off "Stay
  signed in", then sign in again each time Playden starts.
- **It replaces a game's Steam API.** When Playden prepares a game, it puts
  [gbe_fork](https://github.com/Detanup01/gbe_fork), a Steamworks emulator, in place of the game's `steam_api.dll` and
  `steam_api64.dll`. The original files are kept next to them as `.orig`. gbe_fork never reaches Steam's servers.
  The game then runs without the Steam client and without Steam's checks. This is the default
  for most games; Game settings › Online › Steam features › **Game's own files** puts the original files back. For a
  game that checks its own Steam files, **Offline emulation, game's library** keeps the original files and gives the
  game gbe_fork as Steam's client library instead, in the game's bottle. Replacing a
  game's Steam API can be against the Steam Subscriber Agreement. In some countries, it can also count as getting
  around a protection measure. Decide for yourself if you accept this.
- **Online play is off by default, and experimental.** Without it, online multiplayer does not work. With it, Valve's
  Steam client runs on the console, signed in as you, and a game with Valve Anti-Cheat could get your account banned
  from that game. Games with any other anti-cheat do not work. Read [Online play](#online-play-experimental) first,
  and consider a separate Steam account.
- **It writes to your Steam Cloud saves.** Playden uploads saves after you play. A bug can overwrite good saves with
  older or broken ones. Back up saves you care about. When Playden shows a conflict, read it before you choose.
- **It needs a jailbroken console with root-level helpers.** A running game can get elevated rights on the console.
  Run only games you trust.
- **Things will break.** Expect games that fail to start, crashes, and the occasional console restart. Keep your
  console's own data backed up.

## Requirements

- **A jailbroken PS5** (for example with the WebKit autoloader). I test on firmware 13.60. Playden does not block
  other firmware versions, and players run it on others. Firmware 14.00 to 14.42 needs Playden 0.14.0 or newer.
  Support there is new: some large games don't start yet, and Denuvo games don't run. Please give your firmware in a
  test report.
- **These payloads loaded after each boot:**
  - [kstuff](https://github.com/EchoStretch/kstuff-lite) — required. Without it, every game fails with error
    CE-100008-9. Denuvo games also need [kstuff-ng with Syscall User Dispatch](https://github.com/EchoStretch/kstuff-ng/pull/9) instead.
  - [ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) **1.7beta12** — puts each game's tile on the
    Home screen. 1.7-beta5fix1 also works.
  - [elfldr](https://github.com/ps5-payload-dev/elfldr), the ELF loader on port 9021 — runs the root helper that
    gives a game access to its files. Most jailbreak loaders start it for you.
  - [nanoDNS](https://github.com/drakmor/nanoDNS), if your console's DNS is set to 127.0.0.1 (as many jailbreak
    guides suggest) — without a local DNS server, Playden can't reach Steam.
  - For installing and updating Playden: an FTP server such as [zftpd](https://github.com/seregonwar/zftpd)
    (port 2120), and optionally [ps5-web-file-manager](https://github.com/owendswang/ps5-web-file-manager)
    (port 8888).
- **Windows games:** a Steam account with games, or game folders you already have (see [Import Windows games](#import-windows-games)).
- **A computer on the same network as the PS5**, to copy Playden to it. Python 3 is needed only for the optional
  install tools.
- **To build it yourself (optional):** a Mac with Apple Silicon. Linux should also work, but we have not tested it
  yet. See [Build from source](#build-from-source).

Tested with kstuff-lite 1.11, ShadowMountPlus v1.7beta12 and v1.7-beta5fix1, elfldr v0.26, zftpd 1.6.0 and ps5-web-file-manager v1.9.
Other versions can work, but these are the ones we know.

## How it works

- **Playden does not run games itself.** It downloads a game, prepares it, and hands it to a separate PS5 app made
  for that game. That app starts Wine with the game's settings. Because each game is its own app, it has its own tile
  on the PS5 Home screen, and it is isolated: its files, settings and crashes stay inside it.
- **The runtime kit is separate from Playden.** The kit holds Wine for PS5, the graphics drivers, a clean Windows
  environment and the per-game app shell. Playden checks that the installed kit is complete before it uses it.
- **Microsoft's MFC library.** Wine doesn't include it. When a game needs it (Visual C++ 2005 to 2022), Playden
  downloads the Visual C++ redistributable Steam shares between games (6 to 25 MB, once per console), or Microsoft's own
  download when Steam's can't be had, and installs only its MFC files into that game's Windows folder.
- **NVIDIA PhysX.** A game built on PhysX 2.x installs the PhysX package it ships. When that package can't be installed
  or isn't there, and the game still lacks its engine, Playden installs NVIDIA's PhysX System Software that Steam shares
  between games (57 MB, once per console).

## Online play (experimental)

By default, games run offline: an emulator answers a game's Steam calls on the console, and it never reaches Valve.
Official servers, Steam lobbies and Steam friends are out of reach.

Online changes that for each game you choose it for:

- **It runs Valve's own Steam client.** Playden downloads Valve's unmodified Steam client from Valve (about 64 MB)
  and runs it next to the game, signed in as you. The game keeps its original Steam files and talks to that
  client as on a Windows PC. Tickets, friends, lobbies, relays and game coordinators all come from Valve's code.
- **It hands the game your Steam sign-in.** Playden puts your sign-in in a private file in the game's
  Windows environment. The helper reads it once and deletes it.

What can go wrong, in short:

| Risk | How likely |
| --- | --- |
| An account ban, in a game without Valve Anti-Cheat | Unlikely |
| A kick or a permanent ban from a game that uses Valve Anti-Cheat (VAC) | Unknown |
| Someone on your home network takes your Steam sign-in from the console | Low |

These are judgements, not measurements. Games with kernel-level anti-cheat, or any anti-cheat other than Valve's,
are not supported.

Choose Game settings › Online › Steam features › **Online (experimental)** to enable it for each game.

**Read [docs/online-play.md](docs/online-play.md) if you'd like more information.** It explains how Steam online play works,
what each risk means and what Playden does about it, and how to turn Online on.

## Install

Download `playden-ps5-<version>.zip` from the latest [release](../../releases): the Playden app (`FAKE77031`) and
the console tools used below. Unzip it into a folder of its own, `playden-ps5-<version>` (most unzip tools make it;
with `unzip` on the command line, use `unzip playden-ps5-<version>.zip -d playden-ps5-<version>`). Installing takes one copy over the network, the app folder. Playden
downloads its runtime kit on its first start, and after that it updates itself (see [Update Playden](#update-playden)).

Like other PS5 homebrew, Playden is a folder in `/data/homebrew/`, and
ShadowMountPlus adds its tile to the Home screen.

### Install Playden

1. Copy the `FAKE77031` folder from `playden-ps5-<version>` into `/data/homebrew/` on the console. Use any FTP client
   (FileZilla, Cyberduck, etc.) or the web file manager in a browser. Create `/data/homebrew` first if it isn't there.

   **After an FTP copy, set `eboot.bin` and `sce_module/libc.prx` to `777`.** FTP uploads usually lose the zip's
   modes, and without the execute bit the PS5 shows CE-107750-0.

   You do not need to `chmod` anything else: Playden checks the folders it writes to and fixes their permissions
   before it writes. If it can't fix one, it names that folder. If your FTP client leaves out the empty `logs` and
   `playden-data` folders, Playden makes them again when it starts.

   Or, from a computer with Python 3, run this in the `playden-ps5-<version>` folder. It creates the folders, copies
   only what changed, keeps a backup of the files it replaces, and sets the modes itself:

   ```sh
   python3 tools/console_title_deploy.py --host <PS5 IP> deploy --install FAKE77031 --backup backups/<name>
   ```

   From 0.6.0, Playden keeps its data outside the app folder and moves it there once, at startup:

   - Your sign-in, settings and other user data: `/data/playden/user/`.
   - Logs: `/data/playden/logs/`. The first startup lines, written before Playden gets its root access,
     stay in `logs/` in the app folder.
   - Downloaded games: `/data/playden-games/`. Each game's Windows folder, with its saves, stays under
     `/data/playden/games/` (see [Saves and game configs](#saves-and-game-configs)).

   The app folder keeps empty `playden-data` and `logs` folders, and a `MOVED.txt` in each old place says where
   the data went.
2. Wait about 10 seconds. ShadowMountPlus adds the Playden tile to the Home screen.
3. Start Playden. It offers to download the runtime kit (next section); choose Download.
4. Sign in to Steam while the kit downloads.

### My antivirus flags the download

The ZIP contains small Windows programs and PS5 payloads. Playden uses them on the console, and none of them run on
your PC, but some antivirus engines give them generic malware names.

Check that you have the published file: compare its SHA-256 with `SHA256SUMS` on the release page. On Windows, run
`certutil -hashfile playden-ps5-<version>.zip SHA256`. A match means the file is the one that was published. It is not
a virus scan.

If the hash differs, delete the file and download it again from the release page. If it matches, open an issue with the
detection name and the file named in your antivirus history. Keep your antivirus on.

### Update Playden

Since 0.3.0, Playden updates itself from this repository's GitHub releases:

- **Check:** at startup, and with Settings › System › Playden updates › Check now. When a newer release is out,
  Playden offers it once, with its notes, its download size, and a QR code for its release page on GitHub.
- **Download:** Download and install fetches the new app and, when the release has a new one, the runtime kit. You
  can follow the download on the Queue screen and keep using Playden meanwhile.
- **Restart:** when the update is ready, Restart Playden closes Playden, puts the new version and kit in place, and
  opens Playden again. If it doesn't open by itself (the payload loader on port 9021 isn't running), open it from
  the Home screen. On that first start Playden shows what's new in the version; Settings › System › Release notes
  shows it again later.

Settings › System › **Beta updates** opts into test versions before their stable release. It is off by default;
betas can have new bugs and use the same app and data. Turning it off keeps an installed beta until a newer stable
version is available. Updates never downgrade Playden.

The previous app and kit are kept until the next update, in `/data/playden/self-update/backup/` and
`/data/playden/kits/.previous-*`. Settings › System › **Go back to Playden <version>** puts them back: Playden
closes, swaps the previous version and its kit in, and opens again. If the swap does not take and the previous
version opens again, it says so and puts its kit back. If the new version itself fails to start, nothing can report it: reinstall Playden over FTP as
described above (your games, sign-in and settings are kept), and, if the new kit is at fault, rename the previous
kit folder (`.previous-<id>-<time>`) back to `<id>`, moving the installed folder of that name aside.

After the version that added import, going back to an older version keeps your old favorites, but loses the favorites
and collections you changed since. The console's organization data now lives in one file that older versions don't read.

You can also update by hand: copy the new `FAKE77031` folder over the old one, or run the install command without
`--install`. The command copies only the changed files, keeps a backup of what it replaced, and puts those three
folders' modes right if they changed.

### The runtime kit

The runtime kit is what runs Windows games: Wine, Mesa and DXVK. Playden
downloads the kit its version was made for from this repository's releases, on its first start and whenever the
installed kit isn't that one. It installs in the background, shows on the Queue screen, and games can be prepared
as soon as it is in place. If you choose Later, or the download fails, Settings › System › Runtime kit starts
it again. If a file of the installed kit was changed or lost, Settings › System › **Reinstall runtime kit**
downloads it again and puts it in place. Games prepared or updated afterwards use it, and Repair puts back a
changed file of the runtime kit's files that games share.

Games pick up a new kit when you press Play, or all at once: Playden offers this the first time you open it with a new
kit, and Settings › Games › Manage installed games › Runtimes does it whenever you want. Saves and settings are kept.

You can also install the kit by hand, with Python 3: download `playden-kit-<version>.zip` from the release, unzip it
next to `playden-ps5-<version>`, and run this from the `playden-ps5-<version>` folder. A plain FTP copy does not
work for the kit, because Playden checks each kit file's permissions against the kit's manifest.

```sh
python3 tools/console_kit_upload.py ../playden-kit-<version> --host <PS5 IP> --replace
```

The kit is built on a **Linux x86-64 machine or VM** from prospero-win, Wine, Mesa and DXVK. To build it yourself,
see [Build the kit](docs/building.md#build-the-kit). The scripts are a record of how we built it, not a turnkey build
yet, so most people should use the release download.

### Saves and game configs

Open Playden's web page from a phone or computer on the same network: Settings › Web access shows the address and a
QR code. In the **Game files** tab, pair the browser with the 6-digit code the TV shows. The pairing ends when Playden closes.

Pick a game to download, upload, replace, rename, move or delete its files. Playden answers only while it is open, and
starting a game closes it.

- **Saves and most configs** are in the game's Windows user folder (`Documents`, `AppData`, `Saved Games`). They are on
  the console even when the game plays from a USB drive, and they stay when you uninstall the game.
- **The game folder** has mods and game-side configs. A game update can overwrite the game's own files, and
  uninstalling removes the folder with everything you added. `steam_settings` is read-only, because Playden writes it.
- **Replacing a file** keeps the old one as its previous version, which you can download or restore.
- **Moving** works between any folders of the same game. Between the game folder and the Windows folders, each file is
  copied and then deleted, so a move that stops leaves each file whole in one place or both.
- A game that is still running can overwrite what you change, so close it on the PS5 first. The page marks a game as
  Running when it can tell.
- A save you upload can replace the one in Steam Cloud at the next sync.

Playden's web page uses plain HTTP, so use it only on a network you trust.

**Over FTP** instead, each game's Windows user folder is:

```text
/data/playden/games/steam-<Steam app ID>/library/prefixes/game/drive_c/users/prospero/
```

For Half-Life 2 that is `steam-220`. Look in `AppData/Roaming`, `AppData/Local`, `Documents` and `Saved Games`.

FTP can read the saves there and delete the whole folder. A Steam sign-in in `AppData/Local/Steam` stays a file only
Playden can read, but you can still delete it.

A game that uses an older version of the runtime kit keeps its folder private, so FTP answers with a permission error
there. Update it on the Runtimes tab of Manage installed games, or use the web page above, or Maintenance › Back up
saves: backups are in `/data/playden/games/steam-<Steam app ID>.saves/` and FTP can read and delete them.

- **A recursive `chmod` of a game's folder** in `/data/playden/games` is fine. If Play fails after one, use
  Maintenance › Repair: Playden puts back the modes the game needs
  ([#568](https://github.com/leolobato/playden-ps5/issues/568)).
- **Files you upload belong to root**, so the game may not be able to use them. Upload saves through the web page
  instead ([#569](https://github.com/leolobato/playden-ps5/issues/569)).

## Where Playden keeps data

Everything Playden makes can be deleted over FTP or a file manager, and read except the files below: its folders are
`777` and its files `666`. Your Steam, GOG and web access sign-ins are files only Playden can read, but you can still
delete them. In a game's folder, the saves can be read; the files Playden and the runtime kit put there to start the
game can't, but can be deleted. A game that uses an older version of the runtime kit keeps its folder private until
you update it.

| Folder | What is in it |
|---|---|
| `/data/playden` | Playden's own data: everything in the rows below that starts with it |
| `/data/playden/user` | Sign-ins, preferences, game settings, shared recipes, paired browsers |
| `/data/playden/logs` | Logs |
| `/data/playden/runtime-state` | Which games are installed, their PS5 titles, removals in progress |
| `/data/playden/art` | Game artwork |
| `/data/playden/games` | Each game's Windows folder and saves. `<id>.kept`: saves kept after an uninstall. `<id>.saves`: backups |
| `/data/playden/staging` | PS5 titles and game folders being built |
| `/data/playden/runtimes` | The runtime kit's files that games' PS5 titles share, one folder for each version in use |
| `/data/playden/steam-client` | Valve's Steam client, for games with Steam features set to Online |
| `/data/playden/exported-recipes` | Recipes you exported as files |
| `/data/playden/redist` | Microsoft runtimes Playden downloads for games (MFC, Visual C++); Steam's shared ones in `steam/` |
| `/data/playden/title-remover` | Requests to remove a PS5 title |
| `/data/playden/kits` | The runtime kit (belongs to root) |
| `/data/playden/title-rule` | The list of PS5 titles Playden may start (belongs to root) |
| `/data/playden/self-update` | Playden updates being installed (belongs to root) |
| `/data/playden-games` | Game files on console storage |
| `/data/playden-import` | Games you copy in to import. They are yours: removing Playden keeps them |
| `/data/homebrew/FAKE78xxx` | One PS5 title for each game. Playden itself is `/data/homebrew/FAKE77031` |
| `/mnt/<drive>/playden` | Game files (`games`) and games to import (`import`) on an M.2 SSD, extended storage or USB drive |

### Uninstall Playden

Settings › System › **Uninstall Playden** takes everything above off the console. Close any game first.

1. Choose whether to keep your saves. Kept saves stay in `/data/playden/games/<id>.kept`, and a new install of Playden
   gives them back when you install the game again.
2. Playden removes every game's PS5 title, the game files on each connected drive, the runtime kit and its own data.
   Games waiting in an `import` folder stay.
3. Playden quits. Delete the Playden tile from the Home screen to finish.

A drive that is not connected keeps its `playden` folder. Delete it over FTP, or connect the drive before you remove
Playden.

## Import Windows games

You can add Windows games you already have, without a Steam account. The full guide, with recipes and title art in
the game folder, is [Importing games](docs/importing-games.md).

**Put the game folders in place:**

- On an exFAT USB drive or M.2 SSD, in `playden/import/<game folder>` at the root of the drive.
- Or over FTP, in `/data/playden-import/<game folder>` on the console.

The drive must be exFAT. The PS5 can't read NTFS, and FAT32 can't hold files over 4 GB.

**Add a game:**

1. Open **Import games**: on the Startup screen, on Home when your library is empty, or in Settings › Games.
2. Choose **Look for games**. Playden lists the folders it finds, with their size.
3. Pick a folder. When it holds one program besides installers and tools, Playden starts the game with it. Otherwise
   pick the program that starts the game; installers and tools are labelled as such. You can change it later in
   Game settings.
4. Choose where the game files live:
   - **Play from the USB drive** (or the M.2 SSD, or the drop folder): nothing is copied. The drive must stay plugged
     in.
   - **Copy to storage** (**Move to storage** for the drop folder): then choose the storage it goes to. Playden copies the game there; the console copies
     about 11 MB/s, so a large game takes a while. A drive without room for the game, and the drive the game is on,
     can't be chosen.
5. For a game in the drop folder, **Console storage** moves the folder into Playden at once. Another drive gets a
   copy, and once the copy is checked the game's files leave the drop folder, so it isn't stored twice. Until then
   it plays from the drop folder.

You can import a game that plays from its folder later, with **Copy to storage** on its page (**Move to storage** for
one in the drop folder). The PS5 adds the
game's title to Home when Playden quits. Importing a game later keeps its saves.

**Recipe and title art in the game folder:** a `playden` folder in the game folder can hold `recipe.json` (the game's
settings, a recipe exported from Playden), and `icon.png` and `background.png` (the game's icon and background on PS5
Home). Playden asks whether to use the recipe when the game is added, and uses the pictures when it first sets up the
game. See [Importing games](docs/importing-games.md) for the files and what Playden checks.

**Limits:**

- To play from where it is, the folder's path must be plain ASCII. Otherwise, copy the game.
- Playden refuses a game folder that holds links.
- Removing an imported game from the library leaves its files, and keeps its saves.
- Cloud saves are only for Steam games.

**Steam games copied from a PC** usually run without Steam. If a game needs Steam, Playden uses the game's
`steam_appid.txt`, or the **Steam app ID** in Game settings. Most games run without either. With a Steam app ID, the
game also gets that Steam game's community recipes, and a recipe you share from it is filed under it. Without one, a
shared recipe is filed under the game's name.

Games that need their own launcher, or DRM beyond SteamStub (the Ubisoft, EA or Rockstar launchers), won't run. Some
Denuvo games run: see [COMPATIBILITY.md](COMPATIBILITY.md#notes-for-all-games).

## Build from source

### What you need

- macOS on Apple Silicon. Linux should also work, but we have not tested it yet.
- Xcode command line tools.
- Homebrew packages:

  ```sh
  brew install cmake ninja pkgconf sdl2-compat llvm@18 python
  ```

- About 2 GB of free disk space.
- A checkout path without symbolic links (for example, not under `/tmp`).

### Get the source

```sh
git clone --recursive https://github.com/leolobato/playden-ps5.git
cd playden-ps5
scripts/fetch-deps.sh
```

`fetch-deps.sh` downloads the prebuilt PS5 SDKs into `deps/` and checks each download against the SHA-256 in
`dependencies.lock.json`.

### Build the PS5 package

```sh
scripts/build-lapy-helper.sh
scripts/build-homebrew-ps5.sh
```

The result is the Playden app, `build/homebrew-ps5/dist/FAKE77031`. Install it as in [Install Playden](#install-playden),
with that folder in place of `FAKE77031`:

```sh
python3 tools/console_title_deploy.py --host <PS5 IP> deploy --install build/homebrew-ps5/dist/FAKE77031 \
  --backup build/console-backups/<name>
```

### Try it on your Mac first (optional)

Playden also builds as a desktop app, which is useful to look at the interface without a console:

```sh
scripts/build-homebrew.sh
cmake --build --preset homebrew-host
build/homebrew-host/playden-homebrew --simulation --scenario signed-out
```

## Known issues

- If you plug in or swap USB drives while Playden is open, restart Playden so it sees them.
- Online multiplayer works only in games set to [Online](#online-play-experimental), and not in every game. Games
  with anti-cheat other than Valve's do not work.
- Uninstall games from Playden. Title folders belong to Playden; FTP and file managers can't delete them.
  Leftover titles appear in Settings › Games. Deleting a leftover removes its title folder and Home tile;
  its saves and settings move to Kept game data, where you can delete them or get them back by installing the game
  again.
- New games can stay at *Waiting for the PS5* after you quit Playden when ShadowMountPlus stops registering titles.
  Reload ShadowMountPlus.
  Until the game is registered, its Cloud saves are not synced before its first launch.
- If every game hangs on its loading spinner, the ELF loader has stopped. Reload it.
- If the PS5 shows CE-107750-0 when you press the Playden tile, check that `eboot.bin` has its execute bit (see
  [Install Playden](#install-playden)). Playden can't repair this, because it never starts.
- If Playden can't start, its first screen says which step failed. The startup error under it is worth quoting
  in a report:
  - **Playden's app folder is incomplete:** files such as `lapy.elf` or `playden-package.identity` are missing
    from the app folder or can't be read. Copy the whole app folder from the release zip again, or use
    `tools/console_title_deploy.py`.
  - **The ELF loader isn't running:** nothing answers on port 9021, so Playden can't run its root helper. Load
    the ELF loader (most autoloaders start it), then open Playden again.
  - **Root access is missing:** the root helper could not give Playden access to `/data`, or the ELF loader
    stopped while it received the helper. The screen says which. Load kstuff and the autoloader, then open Playden
    again. If it stays, report it with your firmware version.
  - **Playden can't start:** the console's network did not start, or Playden has root access but can't use
    `/data/playden`. The screen says which, and what to try.
- Some controller games show a mouse pointer in a corner of the screen.
- Playden can crash if you open a game page in the first seconds after start-up.
- 32-bit games can run through an x86 translator, which is slower than native. For 32-bit OpenGL games this
  includes Mesa itself, so heavy ones can be slow.
- After you update Playden, it can ask you to sign in to Steam again.
- Steam can turn down a saved sign-in that worked before. Playden tries again the next time it starts; if it keeps
  happening, use Settings › Accounts › **Sign in again**: it keeps your library, favorites and settings.
- Godot games (Slay the Spire 2) need `--rendering-driver opengl3` in Game settings › Extra arguments. Playden picks
  Godot's Vulkan renderer, which did not work on this kit.
- Some games start only after their own settings program has run once. On the game's page, use Options ›
  **Run launcher or setup**, pick that program, change the settings, close it, then press Play. Its own Play button
  can't start the game on the PS5. Until Playden opens again, the game's Home tile starts that program too.
- The 120 Hz choice of the "Refresh rate" game setting needs a newer runtime kit; it is not available with this kit.
- When you close a game from the PS5 menu, it can stay suspended. Pressing Play again resumes it instead of starting
  it again.
- Downloads can be slow (about 1 MB/s) on some networks, far from a fast Steam server. Turn on Settings › Downloads ›
  **Downloads for slow networks**: Playden then downloads 8 pieces at the same time instead of 4. On a fast connection
  it can be slower, so turn it off again if downloads get slower. If downloads stay slow, open Settings › Downloads ›
  **Download server**, use **Test servers** and choose the fastest server. The test downloads up to 160 MB.
  Or choose **Fastest**: each download of 200 MB or more then starts with a short test on its own files, uses the
  fastest server and tests again if that server slows down. **Steam default** is still the default: it uses the
  server Steam lists first. Each provider chooses its nearby server through DNS or anycast, so your DNS resolver
  can affect the result.

See the [compatibility list](COMPATIBILITY.md) for what we know about each game.

## Testing games and reporting problems

Every test helps, including games that work.

**From Playden:** after you play a game, Playden asks how it ran (or choose **Share feedback…** in the game's
actions). Choose whether it ran well or had problems, and Playden sends a test report for you: the game, its
settings, your versions and, when it had problems, its logs with your Steam account name, IDs, PS5 user and home
network addresses removed. The report is a public issue on this repository. With a community recipe in use, your
answer is also its vote (unless **Recipe votes** is off). Settings › Accounts › **Ask how games ran** turns the
question off; votes and **Share feedback…** still work.

**By hand**, for anything Playden can't send:

1. If the game did not work, start Playden once more, so it copies the game's log.
2. With Playden open, open its web page on a phone or computer on the same network (Settings › Web access shows
   the address and a QR code). In the **Logs** tab, pick the game and choose **Download report (.zip)**. The zip holds
   Playden's logs, the game's log and a `summary.md` with your Playden, firmware and kit versions. Your Steam account
   name, SteamIDs, family group ID, PS5 user ID and home network addresses are removed, but the logs can still name
   your games and file paths, so look through them before you share.

   If Playden doesn't open, or you prefer a script, run `python3 tools/collect_logs.py --host <PS5 IP>` from your
   computer instead (Python 3, no packages). It needs an FTP server on the PS5 on port 2120, such as zftpd, and
   writes the same kind of zip.
3. [Open a game test report](https://github.com/leolobato/playden-ps5-compat/issues/new?template=test-report.yml) and attach the zip. See a
   [sample report](docs/sample-test-report.md) for what to fill in.

For a problem that is not about one game, [open a bug report](../../issues/new?template=bug-report.yml) with the
same zip. A problem installing or updating Playden goes in an
[install or update problem](../../issues/new?template=install-problem.yml), and ideas in a
[feature request](../../issues/new?template=feature-request.yml). Questions and help with setup go to
[Discord](https://discord.gg/wd8UjExpPA) or [r/Playden_PS5](https://www.reddit.com/r/Playden_PS5/), not to issues.

## Built on

Playden would not exist without these projects.

### Projects we carry patches for

I keep a fork of each, with Playden's changes on the fork's `main` branch, and send fixes upstream.

| Project | What it does for Playden |
| --- | --- |
| [prospero-win](https://github.com/mpereiraesaa/prospero-win) | Wine for the PS5. Runs the Windows games: memory management, a 32-bit x86 translator, display, input and audio for the console. Also builds the per-game app shell. |
| [ps5-homebrew-ui](https://github.com/leolobato/ps5-homebrew-ui) | The UI toolkit Playden's screens are drawn with: layout, fonts, controller focus and navigation, on OpenGL. |
| [ps5-opengl](https://github.com/leolobato/ps5-opengl) | OpenGL for PS5 homebrew. Draws Playden's own interface. |
| [ps5-native-app-boilerplate](https://github.com/mpereiraesaa/ps5-native-app-boilerplate) (mpereiraesaa) | Tools to build native PS5 apps and modules, used for the per-game app shell in the kit. Our fork is named `prospero-foundation`. |
| [PS5-Lapy-JB-Daemon](https://github.com/mpereiraesaa/PS5-Lapy-JB-Daemon) | The root helper. Gives a game's app just enough rights to reach its own files in `/data`. |

### Used as they are

| Project | What it does for Playden |
| --- | --- |
| [ps5-native-app-boilerplate](https://github.com/drakmor/ps5-native-app-boilerplate) (drakmor) | Tools to build Playden as a native PS5 app, and its `libc.prx`. |
| [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) | The SDK for PS5 homebrew. |
| [gbe_fork](https://github.com/Detanup01/gbe_fork) | Steamworks emulator (LGPL-3.0), shipped with Playden in `runtime/steamworks/`, so games run without the Steam client. |

### Inside the runtime kit

- [Wine](https://www.winehq.org/) — runs Windows programs.
- [DXVK](https://github.com/doitsujin/dxvk) — turns Direct3D 8–11 into Vulkan.
- [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) — turns Direct3D 12 into Vulkan (kit 0.11 and later).
- [PS5_Mesa](https://github.com/mihawk-99/PS5_Mesa) and [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) by
  Mihawk — [Mesa](https://mesa3d.org/) for the PS5: RADV, the AMD Vulkan driver, for the PS5 GPU, and Zink with WGL,
  which runs Windows OpenGL games on top of Vulkan. The kit builds Zink and RADV from the fork
  [leolobato/PS5_Mesa](https://github.com/leolobato/PS5_Mesa), and RADV with
  [mpereiraesaa/PS5_Vulkan](https://github.com/mpereiraesaa/PS5_Vulkan).
- [MihawkGen](https://github.com/mihawk-99/PS5_MihawkGen) by Mihawk — frame generation, for Game settings › Frame
  generation (kit 0.15 and later).

### Small libraries

[curl](https://curl.se/), [Mbed TLS](https://www.trustedfirmware.org/projects/mbed-tls/),
[SQLite](https://sqlite.org/), [zstd](https://github.com/facebook/zstd), [LZMA SDK](https://www.7-zip.org/sdk.html),
[stb](https://github.com/nothings/stb), [utf8proc](https://github.com/JuliaStrings/utf8proc) and
[QR Code generator](https://github.com/nayuki/QR-Code-generator).

## Contributing

Contributions are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) explains how to report a game test and the rules for
pull requests (one change per pull request). [docs/building.md](docs/building.md) covers the development setup, the
tests, the console workflow, and how to change a forked dependency or a Wine patch.

## License

Playden is licensed under the GNU General Public License v3.0 or later. See [LICENSE](LICENSE). The submodules,
vendored libraries and the runtime kit keep their own licenses: see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Game recipes in `runtime/recipes/` are CC0 1.0: see
[runtime/recipes/LICENSE](runtime/recipes/LICENSE).

Steam is a trademark of Valve Corporation. PlayStation and PS5 are trademarks of Sony Interactive Entertainment.
This project is not affiliated with either company.
