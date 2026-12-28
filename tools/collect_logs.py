#!/usr/bin/env python3
"""Collect Playden's logs from a PS5 over FTP into a zip for a test report.

Reads only /data/playden/logs (or the app's logs folder on 0.4.x and older) and the active kit's manifest. Recipes
exported from Game settings are the player's to share: they have their own folder (/data/playden/exported-recipes), and
an older version's export still in the logs folder is left out. It never reads playden-data, which holds the Steam
sign-in. The Steam account name, SteamIDs, family group ID,
PS5 user ID, home network addresses and sign-in codes and tokens are replaced in every file unless --no-redact is
given.

  python3 tools/collect_logs.py --host 192.168.1.50

It lists the games that have a log, the most recently run first, and asks which one to
collect (the newest when there is no terminal to ask on). --app, --title or --all-titles
pick without asking; --list only prints the games.

With --http it asks Playden's web access (Settings > Web access, port 7031) instead of FTP:
Playden builds the same zip itself, always redacted. Playden must be open on the PS5.

  python3 tools/collect_logs.py --host 192.168.1.50 --http
"""
import argparse
from datetime import datetime, timezone
import ftplib
import io
import json
import os
from pathlib import Path
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
import zipfile

LOGS = "/data/playden/logs"
OLD_LOGS = "/data/homebrew/FAKE77031/logs"  # before 0.6.0
IDENTITY = "/data/homebrew/FAKE77031/playden-package.identity"
KITS = "/data/playden/kits"
KIT_ID = "playden-kit"
TITLE_LOG = re.compile(r"^title-(FAKE\d{5})\.log$")
PROFILE = re.compile(r"profile=playden-steam-(\d+)")
# The game a title log belongs to, the first line Playden writes when it copies the log (web/title_log_header.h).
TITLE_HEADER = re.compile(r"\APLAYDEN_TITLE_LOG/1 install=([A-Za-z0-9._-]{1,128}) name=([^\x00-\x1f\x7f]*)\r?\n")
REPORT_TIME = re.compile(r"^PW_REPORT/1 .*?\btime=(\d+)", re.MULTILINE)
ACCOUNT = re.compile(r'L"Steam(?:App)?User" L"([^"\n]+)"')
STEAM_ID = re.compile(r"\b7656119\d{10}\b")
# 32-bit account IDs from older versions. owner=0 is no account, and owners=<n> without a colon is a count.
OWNER_ID = re.compile(r"\bowner=(?!0\b)[0-9]+\b")
OWNER_IDS = re.compile(r"\bowners=[0-9]+:[0-9]+(?:,[0-9]+(?::[0-9]+)?)*")
OWNER_LIST_ID = re.compile(r"(?<=[=,])[0-9]+")
FAMILY_GROUP = re.compile(r"\bfamily_groupid=[1-9][0-9]*\b")
# The PS5 user: Playden's launch.log and the kit's hid lines in title logs.
PS5_USER = re.compile(r"\buser=[1-9][0-9]*\b")
PAD_INITIAL = re.compile(r"\bpad users initial=[1-9][0-9]*\b")
PAD_FOREGROUND = re.compile(r"(\bpad users initial=[^\n]*?\bforeground=)[1-9][0-9]*\b")
QUAD = re.compile(r"(?<![\w.])([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})(?!\w|\.[0-9])")
# Credentials, the same rules as src/diagnostics/credential_patterns.h, in one pass so the leftmost match wins as it
# does there. Each value becomes <redacted> and the key stays:
# - "access_token":"..." and "refresh_token":"..." in JSON, and access_token=... and refresh_token=..., any length;
# - code=, token= and wsSecret= with a value of at least 16 characters of [A-Za-z0-9._~%+/=-] that is not only
#   lowercase letters, '_' and '-': GOG sign-in codes, fastly's token=nva=...~token=... and gcore's wsSecret.
#   "exit code=1", "code=0" and Playden's own error codes (code=publication-control-collision,
#   code=authorization_pending) stay.
SIGNED_VALUE_CHARS = r"[A-Za-z0-9._~%+/=-]"
CREDENTIAL = re.compile(
    r'("(?i:access_token|refresh_token|exchange_code)"[ \t\r\n]*:[ \t\r\n]*")[^"]+(?=")'
    r"|(?<![A-Za-z0-9_])((?i:access_token|refresh_token|exchange_code|auth_password|epicuserid)=)(?:\"[^\"\r\n]*\"?|[^ \t\r\n\f\v&\"',;#<>\\]+)"
    r'|(?<=\\"-)((?i:epicusername)=)(?!<redacted>)(?!"|\\")(?:\\\\\\"|[^\\"\r\n]|\\(?!"))+'
    r'|(?<="-)((?i:epicusername)=)(?!<redacted>)(?!"|\\")(?:\\"|\\(?!")|[^"\\\r\n])+'
    r'|(?<![A-Za-z0-9_])((?i:epicusername)=)(?!<redacted>)(?:"(?:\\[^\r\n]|[^"\r\n])*"?|\\"(?:[^\\"\r\n]|\\(?!"))*(?:\\")?|(?:[^ \t\r\n\f\v"\\]|\\(?!"))+)'
    r"|(?<![A-Za-z0-9_])((?i:eg1~))(?!<redacted>)" + SIGNED_VALUE_CHARS + r"{8,}"
    r"|(?<![A-Za-z0-9_])((?i:code|token|wssecret)=)(?![a-z_-]*(?!" + SIGNED_VALUE_CHARS + r"))" + SIGNED_VALUE_CHARS + r"{16,}",
    re.ASCII)
# The player's Rockstar account, the same rules as RedactRockstarAccount in credential_patterns.h: what Social Club
# wrote on a line, copied after "sc| " or "sdk| ", and the account ID on the sign-in helper's own lines.
SOCIAL_CLUB_LINE = re.compile(r"(?<![A-Za-z0-9_])((?:sc|sdk)\| )([^\r\n]*)")
# (key, before): the value after key and before the last `before` of the line, or to its end when there is none. `before`
# holds what follows the closing quote: a name may have a quote too, and a cut-off line no closing one.
SOCIAL_CLUB_NAMES = [re.compile("(" + re.escape(key) + ")" + (f"(?:.+(?={re.escape(before)})|(?!{re.escape(before)}).+)"
                                                               if before else ".+")) for key, before in (
    (" to profile '", "' ("), (" to profile: ", ""), ("already signed in to '", ""),
    ("Sign in complete for profile '", "': "), ("Sign in failed for profile '", ""), ("Saved profile for ", ""),
    ("saving profile for ", ""), ("UpdateAutoSignInData: ", ": "), ("Profile found for offline mode: ", ""),
    ("offline profile sign in: ", ""), ("autosignin profile: ", ""), ("Launcher profile (", ") must"), ("email: ", ")"),
    ("Steam user: ", ""), (" - From ", ""), (" - To ", ""), ("invite from: ", ""), ("invite from '", ""),
    ("jvp to '", ""), ("JVP to '", ""),
)]
SOCIAL_CLUB_IDS = re.compile("(" + "|".join(re.escape(key) for key in (
    "logged in as: ", "rockstar id '", "different profile (", "than game (", "invite from ", "to player ",
    "gamer: SC ",
)) + ")[1-9][0-9]*")
ROCKSTAR_ID = re.compile(r"(rockstarId[= ]|R\* (?:id|ID) )[1-9][0-9]*")
REDACTED = "Steam account name, SteamIDs, family group ID, PS5 user ID and home network addresses"
FIRMWARE = re.compile(r"console_firmware=(\S+)")
# An export older versions wrote into the logs folder (recipe-<app id>.json, recipe-gog-<id>.json,
# recipe-epic-<id>.json, recipe-local-<uuid>.json), or its temporary file: the player's recipe, never part of a report.
RECIPE = re.compile(r"^recipe-([1-9][0-9]{0,9}|gog-[1-9][0-9]{0,19}|epic-[0-9a-f]{32}|local-[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12})\.json(\.tmp)?$")
SKIP_SUFFIXES = (".ppm",)


def listing(ftp, directory):
    """Name -> (size, mtime text) for the plain files in directory."""
    lines = []
    ftp.retrlines("LIST " + directory, lines.append)
    entries = {}
    for line in lines:
        parts = line.split(None, 8)
        if len(parts) >= 9 and line.startswith("-"):
            entries[parts[8]] = (int(parts[4]), " ".join(parts[5:8]))
    return entries


def pick_logs(ftp):
    """The logs folder to read and its files: the 0.6.0 one, else the app's old one."""
    for directory in (LOGS, OLD_LOGS):
        try:
            entries = listing(ftp, directory)
        except ftplib.Error:
            continue
        if entries:
            return directory, entries
    return LOGS, {}


def folders(ftp, directory):
    lines = []
    ftp.retrlines("LIST " + directory, lines.append)
    return [line.split(None, 8)[8] for line in lines
            if line.startswith("d") and len(line.split(None, 8)) >= 9]


def fetch(ftp, path):
    buffer = io.BytesIO()
    ftp.retrbinary("RETR " + path, buffer.write, 1 << 20)
    return buffer.getvalue()


def title_header(text):
    """The (install ID, name) a title log's first line names, or None for a log without one."""
    match = TITLE_HEADER.match(text)
    if not match or len(match.group(2).encode("utf-8")) > 512:
        return None
    return match.group(1), match.group(2)


def title_app(text):
    """The Steam app ID a title log belongs to, from its header or else its first report lines."""
    header = title_header(text)
    if header:
        # The header names the game: a Steam app ID only for a whole steam-<digits> install ID, never the body's.
        install = re.fullmatch(r"steam-(\d{1,10})", header[0])
        return int(install.group(1)) if install and int(install.group(1)) <= 0xFFFFFFFF else None
    match = PROFILE.search(text[:4096])
    return int(match.group(1)) if match else None


def log_name(text):
    """The game's name a title log's header records, or None."""
    header = title_header(text)
    return header[1] or None if header else None


def last_run(text):
    """When the game last started, from its session reports (seconds since 1970), or 0."""
    return max((int(match.group(1)) for match in REPORT_TIME.finditer(text)), default=0)


def games(title_logs, names):
    """The games with a log, the most recently run first."""
    rows = [{"title": title, "app": title_app(text), "name": log_name(text) or names.get(title),
             "last_run": last_run(text)}
            for title, text in title_logs.items()]
    return sorted(rows, key=lambda row: (-row["last_run"], row["title"]))


def pick_title(title_logs, app=None, title=None):
    """The title ID to collect: the one asked for, the one running app, or the most recently run."""
    if title:
        return title if title in title_logs else None
    if app is not None:
        for name, text in title_logs.items():
            if title_app(text) == app:
                return name
        return None
    newest = games(title_logs, {})
    return newest[0]["title"] if newest else None


def game_table(rows):
    lines = []
    for number, row in enumerate(rows, 1):
        when = (datetime.fromtimestamp(row["last_run"]).strftime("%Y-%m-%d %H:%M")
                if row["last_run"] else "never")
        lines.append(f"{number:>3}. {row['name'] or 'unknown game'}  "
                     f"({row['title']}, app {row['app'] or '?'}, last run {when})")
    return "\n".join(lines)


# What Playden's "Store name in PS5 titles" setting adds to a title name; imported games get none.
STORE_SUFFIXES = (" (Steam)", " (GOG)", " (Epic)")


def without_store_suffix(name):
    """The game's own name: a title name without the store Playden added to it."""
    for suffix in STORE_SUFFIXES:
        if name and len(name) > len(suffix) and name.endswith(suffix):
            return name[:-len(suffix)]
    return name


def title_name(ftp, title):
    """The game's name from its PS5 title, without Playden's store suffix, such as " (Steam)"."""
    try:
        param = json.loads(fetch(ftp, f"/data/homebrew/{title}/sce_sys/param.json"))
    except (ftplib.Error, ValueError):
        return None
    localized = param.get("localizedParameters") or {}
    name = (localized.get(localized.get("defaultLanguage", "en-US")) or {}).get("titleName")
    return without_store_suffix(name)


def ask(rows):
    """The row the player picks, the newest when there is no terminal."""
    if not sys.stdin.isatty():
        return rows[0]
    while True:
        answer = input(f"Which game? [1-{len(rows)}, Enter for 1] ").strip()
        if not answer:
            return rows[0]
        if answer.isdigit() and 1 <= int(answer) <= len(rows):
            return rows[int(answer) - 1]
        print("Type a number from the list.")


def account_names(texts):
    names = set()
    for text in texts:
        header = TITLE_HEADER.match(text) if title_header(text) else None
        body = text[header.end():] if header else text  # a game's name is no account name
        names.update(match.group(1) for match in ACCOUNT.finditer(body))
    return names


def home_address(match):
    """<home-ip> for a private IPv4 address. Public ones stay: they are Steam's servers. A last part of 0 stays too: that
    is no device, but a version such as .NET's 10.0.0.0."""
    a, b, c, d = (int(part) for part in match.groups())
    home = a == 10 or (a, b) == (192, 168) or (a == 172 and 16 <= b <= 31)
    return "<home-ip>" if home and max(a, b, c, d) <= 255 and d != 0 else match.group(0)


def redact_social_club_line(match):
    line = match.group(2)
    for name in SOCIAL_CLUB_NAMES:
        line = name.sub(r"\1<redacted>", line, count=1)
    return match.group(1) + SOCIAL_CLUB_IDS.sub(r"\1<redacted>", line)


def redact_rockstar_account(text):
    return ROCKSTAR_ID.sub(r"\1<redacted>", SOCIAL_CLUB_LINE.sub(redact_social_club_line, text))


def redact_credentials(text):
    text = CREDENTIAL.sub(lambda match: next(key for key in match.groups() if key) + "<redacted>", text)
    return redact_rockstar_account(text)


def redact(text, names):
    # Credentials first: a later rule that replaced an ID or an address inside one would cut it into short pieces.
    text = redact_credentials(text)
    text = STEAM_ID.sub("<steam-id>", text)
    text = OWNER_ID.sub("owner=<steam-id>", text)
    text = OWNER_IDS.sub(lambda match: OWNER_LIST_ID.sub("<steam-id>", match.group(0)), text)
    text = FAMILY_GROUP.sub("family_groupid=<family-group>", text)
    text = PS5_USER.sub("user=<ps5-user>", text)
    text = PAD_INITIAL.sub("pad users initial=<ps5-user>", text)
    text = PAD_FOREGROUND.sub(r"\g<1><ps5-user>", text)
    text = QUAD.sub(home_address, text)
    for name in sorted(names, key=len, reverse=True):
        text = re.sub(re.escape(name), "<steam-user>", text, flags=re.IGNORECASE)
    return text


def firmware(texts):
    found = None
    for text in texts:
        for match in FIRMWARE.finditer(text):
            found = match.group(1)
    return found


def summary(info):
    lines = ["| Field | Value |", "| --- | --- |"]
    for key, value in info.items():
        lines.append(f"| {key} | {value if value not in (None, '') else 'unknown'} |")
    return "\n".join(lines) + "\n"


def active_kit(ftp):
    # The current kit folder first: a console updated from an earlier Playden may still hold the kit under the id it
    # had before, until Playden retires it, and one gone back to that Playden uses it again. Other folders are listed.
    names = sorted((name for name in folders(ftp, KITS) if not name.startswith(".")), key=lambda name: name != KIT_ID)
    others = {"other kit folders": ", ".join(names[1:])} if len(names) > 1 else {}
    for name in names:
        try:
            manifest = json.loads(fetch(ftp, f"{KITS}/{name}/manifest.json"))
        except (ftplib.Error, ValueError):
            continue
        # No kit_id: kit releases share it (the install folder), so it says nothing.
        return {
            "kit runtime": (manifest.get("runtime") or {}).get("artifact_revision"),
            "kit capabilities": ", ".join(manifest.get("capabilities") or []),
            **others,
        }
    return {"kit runtime": None, **others}


WEB_PORT = 7031


def http_get(base, path, timeout=30):
    with urllib.request.urlopen(base + path, timeout=timeout) as response:
        return response.read()


def http_games(index):
    """The rows game_table prints, from the web page's /api/logs."""
    return [{"title": game["title"], "app": game.get("app"), "name": game.get("name"),
             "last_run": game.get("last_run") or 0} for game in index.get("games", [])]


def collect_over_http(args):
    """The report from Playden's web access: the same zip, made and redacted by Playden."""
    base = f"http://{args.host}:{args.port or WEB_PORT}"
    try:
        index = json.loads(http_get(base, "/api/logs"))
    except (OSError, ValueError) as error:
        sys.exit(f"could not reach Playden at {base}: {error}\n"
                 "Is Playden open on the PS5, with Settings > Web access on?")
    rows = http_games(index)
    if args.list or not (args.all_titles or args.app is not None or args.title):
        if not rows:
            print("No game logs yet. Start Playden once after running a game: it copies the game's log when it "
                  "starts.", file=sys.stderr)
        else:
            print(game_table(rows))
        if args.list:
            return
        if rows:
            args.title = ask(rows)["title"]
    if args.all_titles:
        title = "all"
    else:
        title = None
        if args.title:
            title = args.title if any(row["title"] == args.title for row in rows) else None
        elif args.app is not None:
            title = next((row["title"] for row in rows if row["app"] == args.app), None)
        elif rows:
            title = rows[0]["title"]
        if title is None and (args.app is not None or args.title):
            asked = args.title or f"app {args.app}"
            print(f"warning: no game log found for {asked}; collecting Playden's logs only.\n"
                  "Start Playden once after the failed run: it copies the game's log when it starts.",
                  file=sys.stderr)
            title = "none"  # names no game: Playden's logs only
    query = "?" + urllib.parse.urlencode({"title": title}) if title else ""
    try:
        report = http_get(base, "/api/report.zip" + query, timeout=120)
    except OSError as error:
        sys.exit(f"could not download the report from {base}: {error}")
    out = args.out or Path(f"playden-logs-{datetime.now().strftime('%Y%m%d-%H%M%S')}.zip")
    out.write_bytes(report)
    try:
        with zipfile.ZipFile(out) as archive:
            names = [name for name in archive.namelist() if name.startswith("logs/")]
            print(archive.read("summary.md").decode("utf-8", "replace"))
    except (zipfile.BadZipFile, KeyError) as error:
        sys.exit(f"Playden sent a report that isn't a valid zip ({error}); it is in {out}")
    print(f"Wrote {out} ({len(names)} logs). Attach it to your test report.")
    print("Logs can still name your games and file paths. Look through them before you share.")


def is_recipe(name):
    """Whether a file in the logs folder is a recipe an older version's Export as file left there."""
    return bool(RECIPE.match(name))


def write_bundle(out, report, logs):
    """The zip for a test report: summary.md and logs/<name>."""
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("summary.md", report)
        for name, text in sorted(logs.items()):
            archive.writestr(f"logs/{name}", text)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default=os.environ.get("PLAYDEN_PS5_HOST"),
                        help="the PS5's IP address (or set PLAYDEN_PS5_HOST)")
    parser.add_argument("--port", type=int, help="FTP port (default 2120, zftpd), or with --http the web port (7031)")
    parser.add_argument("--http", action="store_true",
                        help="ask Playden's web access instead of FTP (Playden must be open; always redacted)")
    which = parser.add_mutually_exclusive_group()
    which.add_argument("--app", type=int, help="Steam app ID of the game (from its store page URL)")
    which.add_argument("--title", help="PS5 title ID of the game, for example FAKE78003")
    which.add_argument("--all-titles", action="store_true", help="include every game's log")
    which.add_argument("--list", action="store_true", help="only list the games that have a log")
    parser.add_argument("--out", type=Path, help="zip to write (default: playden-logs-<time>.zip here)")
    parser.add_argument("--no-redact", action="store_true", help="keep the Steam account name, IDs and home network addresses")
    args = parser.parse_args()
    if not args.host:
        parser.error("give the PS5's address with --host or PLAYDEN_PS5_HOST")
    if args.http:
        if args.no_redact:
            parser.error("--http reports are always redacted; use FTP (without --http) for --no-redact")
        collect_over_http(args)
        return
    args.port = args.port or 2120

    ftp = ftplib.FTP()
    try:
        ftp.connect(args.host, args.port, timeout=15)
        ftp.login()
    except (OSError, ftplib.Error) as error:
        sys.exit(f"could not connect to FTP at {args.host}:{args.port}: {error}\n"
                 "Is an FTP server (zftpd) running on the PS5?")

    logs_dir, entries = pick_logs(ftp)
    title_logs, playden_logs = {}, {}
    for name in entries:
        if name.endswith(SKIP_SUFFIXES) or is_recipe(name):
            continue
        match = TITLE_LOG.match(name)
        if match:
            title_logs[match.group(1)] = fetch(ftp, f"{logs_dir}/{name}").decode("utf-8", "replace")
        elif name.startswith("title-"):
            continue  # per-title extras such as registry dumps; taken with their title below
        else:
            playden_logs[name] = fetch(ftp, f"{logs_dir}/{name}").decode("utf-8", "replace")

    if args.list or not (args.all_titles or args.app is not None or args.title):
        rows = games(title_logs, {title: title_name(ftp, title) for title in title_logs})
        if not rows:
            print("No game logs yet. Start Playden once after running a game: it copies the game's log when it "
                  "starts.", file=sys.stderr)
        elif args.list:
            print(game_table(rows))
            ftp.quit()
            return
        else:
            print(game_table(rows))
            args.title = ask(rows)["title"]
    if args.all_titles:
        chosen = sorted(title_logs)
    else:
        picked = pick_title(title_logs, args.app, args.title)
        if picked is None and (args.app is not None or args.title):
            asked = args.title or f"app {args.app}"
            print(f"warning: no game log found for {asked}; collecting Playden's logs only.\n"
                  "Start Playden once after the failed run: it copies the game's log when it starts.",
                  file=sys.stderr)
        chosen = [picked] if picked else []
    files = dict(playden_logs)
    for title in chosen:
        files[f"title-{title}.log"] = title_logs[title]
        for name in entries:
            if name.startswith(f"title-{title}.") and name != f"title-{title}.log":
                files[name] = fetch(ftp, f"{logs_dir}/{name}").decode("utf-8", "replace")

    info = {"collected": datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M UTC")}
    try:
        info["Playden package"] = fetch(ftp, IDENTITY).decode("utf-8", "replace").split()[-1][:12]
    except ftplib.Error:
        info["Playden package"] = None
    try:
        info["Playden version"] = fetch(ftp, "/data/homebrew/FAKE77031/playden-version").decode("ascii").strip()
    except (ftplib.Error, UnicodeError):
        info["Playden version"] = None
    info["firmware"] = firmware([playden_logs.get("runtime.log.1", ""), playden_logs.get("runtime.log", "")])
    info.update(active_kit(ftp))
    info["game titles"] = ", ".join(
        f"{title} (app {title_app(title_logs[title]) or '?'})" for title in chosen) or "none"
    ftp.quit()

    # Names come from every log, so a game that stopped before Wine named the user is still covered.
    names = set() if args.no_redact else account_names([*title_logs.values(), *playden_logs.values()])
    if not args.no_redact:
        files = {name: redact(text, names) for name, text in files.items()}
    info["redacted"] = "no" if args.no_redact else REDACTED
    report = summary(info)

    out = args.out or Path(f"playden-logs-{datetime.now().strftime('%Y%m%d-%H%M%S')}.zip")
    write_bundle(out, report, files)
    print(report)
    print(f"Wrote {out} ({len(files)} logs). Attach it to your test report.")
    if not args.no_redact:
        print("Logs can still name your games and file paths. Look through them before you share.")


if __name__ == "__main__":
    main()
