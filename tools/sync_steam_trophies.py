#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Sync all Playden Steam games on a jailbroken PS5 into the native PS5 Trophy2 profile list.

Discovers installed Playden Steam games (/data/playden/games/steam-<appid> and
/data/homebrew/FAKE78*), fetches Steam achievement schemas + real player unlocks
(from a public Steam vanity/SteamID64 profile and/or local offline gbe_fork
achievements.json), builds native PS5 TROPHY.UCP + TRPTITLE.DAT + trophy_tracker.db
entries, and writes <prefix>/drive_c/playden/trophy-sync.tsv so prospero-win
can update TRPTITLE.DAT live on unlock and show the L3+R3 Trophies menu.

Examples:
  python3 tools/sync_steam_trophies.py --host 192.168.15.142 --steam-profile amantzek
  python3 tools/sync_steam_trophies.py --host 192.168.15.142 --steam-profile amantzek --appid 774361
"""
import argparse
import concurrent.futures
import datetime
import ftplib
import hashlib
import io
import json
from pathlib import Path
import re
import sqlite3
import struct
import sys
import tempfile
import urllib.error
import urllib.request

try:
    from PIL import Image
except ImportError:
    Image = None

STEAM_ICON_BASE = "https://shared.fastly.steamstatic.com/community_assets/images/apps/"
CACHE_DIR = Path(tempfile.gettempdir()) / "playden-trophy-icon-cache"


def npwr_id_for_steam_app(app_id: int) -> str:
    h = 2166136261
    for i in range(4):
        h ^= (app_id >> (i * 8)) & 0xFF
        h = (h * 16777619) & 0xFFFFFFFF
    return f"NPWR{90000 + (h % 10000):05d}_00"


def unix_to_ticks(ts: int) -> int:
    return (int(ts) + 62135596800) * 1_000_000


def align16(n: int) -> int:
    return (n + 15) & ~15


def make_bitmap(ids: list[int], width: int = 128) -> bytes:
    buf = bytearray(width)
    for tid in ids:
        if 0 <= tid < width * 8:
            buf[tid // 8] |= 1 << (tid % 8)
    return bytes(buf)


def ftp_retr(ftp: ftplib.FTP, remote: str) -> bytes:
    buf = io.BytesIO()
    ftp.retrbinary(f"RETR {remote}", buf.write)
    return buf.getvalue()


def ftp_stor_atomic(ftp: ftplib.FTP, remote: str, data: bytes) -> None:
    tmp = remote + ".new"
    ftp.storbinary(f"STOR {tmp}", io.BytesIO(data))
    try:
        ftp.rename(tmp, remote)
    except ftplib.error_perm:
        try:
            ftp.delete(remote)
        except ftplib.error_perm:
            pass
        try:
            ftp.rename(tmp, remote)
        except ftplib.error_perm:
            ftp.storbinary(f"STOR {remote}", io.BytesIO(data))


def ftp_mkd_ok(ftp: ftplib.FTP, path: str) -> None:
    try:
        ftp.mkd(path)
    except ftplib.error_perm:
        pass


def fetch_steam_schema(app_id: int, language: str) -> list[dict]:
    url = f"https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid={app_id}&language={language}"
    req = urllib.request.Request(url, headers={"User-Agent": "PlaydenTrophySync/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=12) as r:
            data = json.loads(r.read())
    except (OSError, urllib.error.URLError, ValueError):
        return []
    return data.get("response", {}).get("achievements", [])


def fetch_steam_profile_unlocks(profile: str, app_id: int) -> dict[str, int]:
    """Fetch unlocked timestamps keyed by api_name from Steam Community SSR achievements page."""
    if not profile:
        return {}
    if profile.isdigit() and len(profile) >= 16:
        url = f"https://steamcommunity.com/profiles/{profile}/stats/appid/{app_id}/achievements"
    else:
        vanity = profile.strip("/").split("/")[-1]
        url = f"https://steamcommunity.com/id/{vanity}/stats/{app_id}/achievements/"
    req = urllib.request.Request(
        url,
        headers={
            "User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/120.0 Safari/537.36",
            "Accept-Language": "pt-BR,pt;q=0.9,en-US;q=0.8",
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=12) as r:
            html = r.read().decode("utf-8", errors="replace")
    except (OSError, urllib.error.URLError):
        return {}
    m = re.search(r'<script[^>]+id="valve-ssr-data"[^>]*>(\{.*?\})</script>', html, re.S)
    if not m:
        return {}
    try:
        outer = json.loads(m.group(1))
        qd = json.loads(outer["renderContext"]["queryData"])
    except (KeyError, ValueError, TypeError):
        return {}

    player_by_key: dict[str, int] = {}
    key_to_api: dict[str, str] = {}
    for q in qd.get("queries", []):
        data = (q.get("state") or {}).get("data") or {}
        if not isinstance(data, dict):
            continue
        achs = data.get("achievements")
        if isinstance(achs, dict):
            for k, v in achs.items():
                if isinstance(v, dict) and v.get("unlocked"):
                    player_by_key[str(k)] = int(v.get("unlock_time") or 1)
        groups = data.get("groups")
        if isinstance(groups, list):
            for g in groups:
                for a in (g.get("achievements") or []):
                    if isinstance(a, dict) and "internal_key" in a and "api_name" in a:
                        key_to_api[str(a["internal_key"])] = str(a["api_name"])

    out: dict[str, int] = {}
    for k, ts in player_by_key.items():
        api = key_to_api.get(k)
        if api:
            out[api] = ts
    return out


def fetch_offline_gbe_unlocks(ftp: ftplib.FTP, prefix: str, app_id: int) -> dict[str, int]:
    candidates = [
        f"{prefix}/drive_c/Program Files (x86)/Steam/userdata/0/{app_id}/achievements.json",
        f"{prefix}/drive_c/users/prospero/AppData/Roaming/GSE Saves/{app_id}/achievements.json",
    ]
    out: dict[str, int] = {}
    for path in candidates:
        try:
            raw = ftp_retr(ftp, path)
            data = json.loads(raw.decode("utf-8"))
        except Exception:
            continue
        if isinstance(data, dict):
            for api, val in data.items():
                if isinstance(val, dict) and val.get("earned"):
                    out[api] = int(val.get("earned_time") or 1)
    return out


def to_512_png(raw: bytes) -> bytes:
    if Image is None:
        return raw if raw[:8] == b"\x89PNG\r\n\x1a\n" else b""
    img = Image.open(io.BytesIO(raw)).convert("RGBA")
    if img.size != (512, 512):
        img = img.resize((512, 512), Image.Resampling.LANCZOS)
    buf = io.BytesIO()
    img.save(buf, format="PNG", optimize=True)
    return buf.getvalue()


def download_badge_png(app_id: int, icon_filename: str) -> bytes:
    if not icon_filename:
        return b""
    CACHE_DIR.mkdir(parents=True, exist_ok=True)
    cache_path = CACHE_DIR / f"{app_id}_{icon_filename}.png"
    if cache_path.is_file():
        return cache_path.read_bytes()
    url = f"{STEAM_ICON_BASE}{app_id}/{icon_filename}"
    req = urllib.request.Request(url, headers={"User-Agent": "PlaydenTrophySync/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=12) as r:
            raw = r.read()
        png = to_512_png(raw)
        if png:
            cache_path.write_bytes(png)
        return png
    except Exception:
        return b""


def build_ucp(npwr_id: str, game_name: str, trophies: list[dict], game_icon: bytes, badge_pngs: dict[int, bytes]) -> tuple[bytes, bytes]:
    tropconf = {
        "schemaVersion": "1.00",
        "trophyDefinitionRevision": 1,
        "platform": ["PS5"],
        "trophyNpCommId": npwr_id,
        "udsNpCommId": npwr_id,
        "trophySetVersion": "1.0",
        "defaultLanguage": "en-US",
        "languages": ["en-US", "pt-BR"],
        "trophies": [],
    }
    tropmeta_entries = []
    for t in trophies:
        tid_s = f"{t['id']:04d}"
        entry: dict = {"id": tid_s, "hidden": t["hidden"], "grade": t["grade"], "hasReward": False}
        if t["id"] > 0:
            entry["platinumTrophyId"] = "0000"
            entry["unlockCondition"] = {
                "udsStatId": str(100 + t["id"]),
                "comparator": "ge",
                "targetValue": "1",
                "progressive": False,
                "locations": [{"unlockType": "client", "platform": ["PS5"]}],
            }
        tropconf["trophies"].append(entry)
        tropmeta_entries.append({"id": tid_s, "name": t["name"], "detail": t["detail"]})

    tropmeta = {
        "schemaVersion": "0.90",
        "trophyDefinitionRevision": 1,
        "trophySetVersion": "1.0",
        "trophyNpCommId": npwr_id,
        "metadata": {"titleMetadata": {"name": game_name}, "trophyMetadata": tropmeta_entries},
    }

    files: list[tuple[str, bytes]] = [("icon0_en-US.png", game_icon)]
    for t in trophies:
        files.append((f"trop{t['id']:04d}.png", badge_pngs.get(t["id"]) or game_icon))
    files.append(("tropconf.json", json.dumps(tropconf, ensure_ascii=False, separators=(",", ":")).encode("utf-8")))
    meta_b = json.dumps(tropmeta, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    files.append(("tropmeta_en-US.json", meta_b))
    files.append(("tropmeta_pt-BR.json", meta_b))

    header_size, entry_size = 0x60, 0x40
    data_start = header_size + len(files) * entry_size
    cur_off = align16(data_start)
    toc = bytearray()
    blobs = bytearray(cur_off - data_start)
    for name, payload in files:
        toc.extend(name.encode("ascii")[:31].ljust(32, b"\x00"))
        toc.extend(struct.pack(">QQ", cur_off, len(payload)))
        toc.extend(b"\x00" * 16)
        blobs.extend(payload)
        pad = align16(len(payload)) - len(payload)
        blobs.extend(b"\x00" * pad)
        cur_off += len(payload) + pad

    header = bytearray(header_size)
    struct.pack_into(">IIQIII", header, 0, 0xB228C60A, 1, header_size + len(toc) + len(blobs), len(files), entry_size, 0)
    ucp = bytearray(header) + toc + blobs
    sha1 = hashlib.sha1(ucp).digest()
    ucp[0x1C:0x30] = sha1
    return bytes(ucp), sha1


def extract_identity(ref_trptitle: bytes) -> tuple[bytes, bytes, bytes, bytes]:
    assert ref_trptitle[:4] == b"T2PD"
    stream = bytearray(ref_trptitle[:0x40])
    for o in range(0x40, len(ref_trptitle), 0x420):
        stream.extend(ref_trptitle[o : o + 0x400])
    t2td = stream[0x40:]
    return (
        bytes(t2td[0x1A0 + 0x20 : 0x1A0 + 0x28]),
        bytes(t2td[0x1A0 + 0x28 : 0x1A0 + 0x2C]),
        bytes(t2td[0x1A0 + 0x30 : 0x1A0 + 0x40]),
        bytes(t2td[0x250 + 0x10 + 0x10 : 0x250 + 0x10 + 0xB0]),
    )


def build_trptitle_dat(npwr_id: str, ucp_sha1: bytes, trophies: list[dict], identity: tuple[bytes, bytes, bytes, bytes]) -> bytes:
    account_id_b, user_id_b, unk_id_b, sec3_blob = identity
    now_unix = int(datetime.datetime.now(datetime.timezone.utc).timestamp())
    now_ticks = unix_to_ticks(now_unix)
    unlocked_ts = [unix_to_ticks(t["unlock_time"] or now_unix) for t in trophies if t["unlocked"]]
    first_ticks = min(unlocked_ts) if unlocked_ts else now_ticks
    last_ticks = max(unlocked_ts) if unlocked_ts else now_ticks
    trailer = bytes([0x55, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 1])

    def wrap(kind: int, body: bytes) -> bytes:
        return struct.pack(">IIQ", kind, len(body), 0) + body

    b1 = bytearray(0x30)
    struct.pack_into(">II", b1, 0, 0x00010005, 0x00010000)

    b2 = bytearray(0x60)
    struct.pack_into(">QQQ", b2, 0x08, first_ticks, last_ticks, last_ticks)
    b2[0x20:0x28] = account_id_b
    b2[0x28:0x2C] = user_id_b
    b2[0x30:0x40] = unk_id_b

    b100 = bytearray(0x40)
    b100[:20] = ucp_sha1

    all_ids = [t["id"] for t in trophies]
    hid_ids = [t["id"] for t in trophies if t["hidden"]]
    nonhid_ids = [t["id"] for t in trophies if not t["hidden"] and t["id"] > 0]
    non_plat_ids = [t["id"] for t in trophies if t["id"] > 0]
    p_ids = [t["id"] for t in trophies if t["grade"] == "P"]
    g_ids = [t["id"] for t in trophies if t["grade"] == "G"]
    s_ids = [t["id"] for t in trophies if t["grade"] == "S"]
    b_ids = [t["id"] for t in trophies if t["grade"] == "B"]
    earned_ids = [t["id"] for t in trophies if t["unlocked"]]

    b300 = bytearray(0x480)
    npwr_b = npwr_id.encode("ascii").ljust(16, b"\x00")
    b300[0x00:0x10] = npwr_b
    b300[0x10:0xB0] = sec3_blob
    b300[0xB0:0xC0] = npwr_b
    struct.pack_into(">III", b300, 0xD0, 0x00010000, 0x00010000, 1)
    struct.pack_into(">II", b300, 0xE0, 0x00010001, 0x00000212)
    b300[0xF0:0x170] = make_bitmap(all_ids, 128)
    b300[0x170:0x1F0] = make_bitmap(hid_ids, 128)
    b300[0x1F0:0x270] = make_bitmap(p_ids, 128)
    b300[0x270:0x2F0] = make_bitmap(g_ids, 128)
    b300[0x2F0:0x370] = make_bitmap(s_ids, 128)
    b300[0x370:0x3F0] = make_bitmap(b_ids, 128)
    b300[0x3F0:0x470] = make_bitmap(nonhid_ids, 128)

    b400 = bytearray(0x90)
    b400[0x10:0x90] = make_bitmap(all_ids, 128)

    sec5 = bytearray()
    for t in trophies:
        b500 = bytearray(0xC0)
        gnum = {"P": 1, "G": 2, "S": 3}.get(t["grade"], 4)
        struct.pack_into(">III", b500, 0x00, t["id"], gnum, 1 if t["hidden"] else 0)
        if t["id"] == 0:
            struct.pack_into(">II", b500, 0x10, 0xFFFFFFFF, 0xFFFFFFFF)
            b500[0x40:0xC0] = make_bitmap(non_plat_ids, 128)
        else:
            struct.pack_into(">II", b500, 0x10, 0, 0xFFFFFFFF)
            struct.pack_into(">III", b500, 0x20, 6, 4, 2)
            b500[0x30:0x40] = trailer
        sec5.extend(wrap(0x500, bytes(b500)))

    earned_bm16 = make_bitmap(earned_ids, 16)
    b600 = bytearray(0x1F0)
    struct.pack_into(">Q", b600, 0x00, len(earned_ids) + 1)
    struct.pack_into(">QQ", b600, 0x10, first_ticks, first_ticks)
    struct.pack_into(">QQ", b600, 0x20, last_ticks, last_ticks)
    struct.pack_into(">Q", b600, 0x30, last_ticks)
    struct.pack_into(">QQ", b600, 0x40, last_ticks, last_ticks)
    struct.pack_into(">Q", b600, 0x50, last_ticks)
    struct.pack_into(">Q", b600, 0x60, last_ticks)
    b600[0x70:0x80] = earned_bm16
    b600[0x170:0x180] = earned_bm16

    b700 = bytearray(0xB0)
    struct.pack_into(">Q", b700, 0x10, last_ticks)
    b700[0x30:0x40] = earned_bm16

    sec8 = bytearray()
    for t in trophies:
        b800 = bytearray(0x50)
        struct.pack_into(">I", b800, 0x00, t["id"])
        if t["unlocked"]:
            when = unix_to_ticks(t["unlock_time"] or now_unix)
            struct.pack_into(">II", b800, 0x04, 0x11, 0x2000)
            struct.pack_into(">Q", b800, 0x10, when)
            struct.pack_into(">Q", b800, 0x20, when)
            b800[0x30:0x40] = trailer
        sec8.extend(wrap(0x800, bytes(b800)))

    sections = [
        (0x0001, 0x030, 1, wrap(0x0001, bytes(b1))),
        (0x0002, 0x060, 1, wrap(0x0002, bytes(b2))),
        (0x0100, 0x040, 1, wrap(0x0100, bytes(b100))),
        (0x0300, 0x480, 1, wrap(0x0300, bytes(b300))),
        (0x0400, 0x090, 1, wrap(0x0400, bytes(b400))),
        (0x0500, 0x0C0, len(trophies), bytes(sec5)),
        (0x0600, 0x1F0, 1, wrap(0x0600, bytes(b600))),
        (0x0700, 0x0B0, 1, wrap(0x0700, bytes(b700))),
        (0x0800, 0x050, len(trophies), bytes(sec8)),
    ]

    t2td = bytearray(0x30 + len(sections) * 0x20)
    struct.pack_into(">4sII", t2td, 0, b"T2TD", 0x00010000, len(sections))
    cur = len(t2td)
    body = bytearray()
    for i, (kind, rsize, num, blob) in enumerate(sections):
        struct.pack_into(">IIIIQ", t2td, 0x30 + i * 0x20, kind, rsize, 1, num, cur)
        body.extend(blob)
        cur += len(blob)
    t2td.extend(body)
    blocks = (len(t2td) + 0x3FF) // 0x400
    t2td.extend(b"\x00" * (blocks * 0x400 - len(t2td)))

    head = bytearray(0x40)
    struct.pack_into(">4sIQ", head, 0, b"T2PD", 0x00010000, 0x0420)
    struct.pack_into(">Q", head, 0x20, blocks)
    out = bytearray(head)
    for b in range(blocks):
        ch = bytes(t2td[b * 0x400 : (b + 1) * 0x400])
        out.extend(ch)
        out.extend(hashlib.sha256(ch).digest() if any(ch) else b"\x00" * 32)
    return bytes(out)


def discover_playden_games(ftp: ftplib.FTP) -> list[dict]:
    """Match /data/playden/games/steam-<appid> with /data/homebrew/FAKE78* titles."""
    app_ids: list[int] = []
    for e in sorted(ftp.nlst("/data/playden/games")):
        name = e.rstrip("/").split("/")[-1]
        if name.startswith("steam-") and name[6:].isdigit():
            app_ids.append(int(name[6:]))

    # Inspect /data/homebrew/FAKE78* titles for display name + icon0.png
    titles_by_app: dict[int, tuple[str, str]] = {}
    fallback_titles: list[tuple[str, str]] = []
    for e in sorted(ftp.nlst("/data/homebrew")):
        tid = e.rstrip("/").split("/")[-1]
        if not tid.startswith("FAKE78"):
            continue
        tname = tid
        try:
            p = json.loads(ftp_retr(ftp, f"/data/homebrew/{tid}/sce_sys/param.json").decode("utf-8"))
            tname = p.get("localizedParameters", {}).get("en-US", {}).get("titleName", tid)
        except Exception:
            pass
        fallback_titles.append((tid, tname))

    # Map each steam-<appid> by checking library/profiles or matching title order
    games: list[dict] = []
    for idx, aid in enumerate(app_ids):
        prefix = f"/data/playden/games/steam-{aid}/library/prefixes/game"
        tid = ""
        tname = f"Steam {aid}"
        # Try reading title-metadata/title-id.txt or matching installed FAKE78*
        try:
            meta_files = [x.rstrip("/").split("/")[-1] for x in ftp.nlst(f"/data/playden/games/steam-{aid}/title-metadata")]
            for mf in meta_files:
                if mf.endswith(".json"):
                    jm = json.loads(ftp_retr(ftp, f"/data/playden/games/steam-{aid}/title-metadata/{mf}").decode("utf-8"))
                    if isinstance(jm, dict):
                        if jm.get("title_id"):
                            tid = str(jm["title_id"])
                        if jm.get("title_name") or jm.get("name"):
                            tname = str(jm.get("title_name") or jm.get("name"))
        except Exception:
            pass
        if not tid and idx < len(fallback_titles):
            tid, tname = fallback_titles[idx]
        elif tid:
            for ftid, ftname in fallback_titles:
                if ftid == tid:
                    tname = ftname
                    break
        # Strip trailing " (Steam)" for clean PS5 Trophy list title
        clean_name = re.sub(r"\s*\(Steam\)\s*$", "", tname).strip() or tname
        games.append({"app_id": aid, "title_id": tid, "name": clean_name, "prefix": prefix})
    return games


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, help="PS5 IP address")
    parser.add_argument("--port", type=int, default=2121, help="PS5 FTP port (default: 2121)")
    parser.add_argument("--user-uid", default="", help="PS5 user hex UID (auto-detected if omitted)")
    parser.add_argument("--steam-profile", default="", help="Public Steam vanity ID or SteamID64 to sync unlocked progress")
    parser.add_argument("--language", default="brazilian", help="Steam achievement language (default: brazilian)")
    parser.add_argument("--appid", type=int, default=0, help="Sync only this Steam AppID (default: all installed Playden Steam games)")
    args = parser.parse_args()

    ftp = ftplib.FTP()
    ftp.connect(args.host, args.port, timeout=15)
    ftp.login()

    # 1. Discover PS5 user UID + reference TRPTITLE.DAT identity
    uids = [args.user_uid] if args.user_uid else sorted(e.rstrip("/").split("/")[-1] for e in ftp.nlst("/user/home"))
    chosen_uid = ""
    identity = None
    for uid in uids:
        try:
            npwrs = [e.rstrip("/").split("/")[-1] for e in ftp.nlst(f"/user/home/{uid}/trophy2/nobackup/data")]
        except Exception:
            continue
        for npwr in sorted(npwrs):
            if npwr.startswith("NPWR9"):
                continue
            try:
                ref_dat = ftp_retr(ftp, f"/user/home/{uid}/trophy2/nobackup/data/{npwr}/TRPTITLE.DAT")
                identity = extract_identity(ref_dat)
                chosen_uid = uid
                break
            except Exception:
                continue
        if identity:
            break
    if not identity or not chosen_uid:
        print("Could not find a reference PS5 TRPTITLE.DAT under /user/home/<uid>/trophy2/nobackup/data/", file=sys.stderr)
        ftp.quit()
        return 1
    print(f"PS5 profile UID: {chosen_uid}")

    games = discover_playden_games(ftp)
    if args.appid:
        games = [g for g in games if g["app_id"] == args.appid]
    if not games:
        print("No matching Playden Steam games found on PS5.")
        ftp.quit()
        return 0

    # Download trophy_tracker.db once
    tracker_remote = f"/user/home/{chosen_uid}/trophy_ui/trophy_tracker.db"
    tracker_tmp = Path(tempfile.mkdtemp(prefix="playden-tracker-")) / "trophy_tracker.db"
    tracker_orig = ftp_retr(ftp, tracker_remote)
    tracker_tmp.write_bytes(tracker_orig)
    con = sqlite3.connect(tracker_tmp)

    synced = 0
    for g in games:
        aid = g["app_id"]
        tid = g["title_id"]
        gname = g["name"]
        prefix = g["prefix"]
        npwr_id = npwr_id_for_steam_app(aid)
        print(f"\n=== Syncing {gname} (Steam {aid}, {tid or 'no-title'} -> {npwr_id}) ===")

        schema = fetch_steam_schema(aid, args.language)
        if not schema and args.language != "english":
            schema = fetch_steam_schema(aid, "english")
        if not schema:
            print("  Skipped: game has no Steam achievements.")
            continue

        unlocks = fetch_offline_gbe_unlocks(ftp, prefix, aid)
        if args.steam_profile:
            online_unlocks = fetch_steam_profile_unlocks(args.steam_profile, aid)
            for k, v in online_unlocks.items():
                if k not in unlocks or v > unlocks[k]:
                    unlocks[k] = v

        trophies: list[dict] = [{
            "id": 0,
            "api_name": "__PLATINUM__",
            "name": "All Achievements",
            "detail": "Unlock every achievement.",
            "hidden": False,
            "grade": "P",
            "icon_file": "",
            "unlocked": False,
            "unlock_time": 0,
        }]
        all_un = True
        max_ts = 0
        for idx, item in enumerate(schema[:127], start=1):
            api = item.get("internal_name", "")
            pct = 50.0
            try:
                pct = float(item.get("player_percent_unlocked", "50.0"))
            except ValueError:
                pass
            grade = "G" if pct < 8.0 else ("S" if pct < 22.0 else "B")
            ts = unlocks.get(api, 0)
            un = ts > 0
            if not un:
                all_un = False
            elif ts > max_ts:
                max_ts = ts
            trophies.append({
                "id": idx,
                "api_name": api,
                "name": item.get("localized_name") or api,
                "detail": item.get("localized_desc") or item.get("localized_name") or api,
                "hidden": bool(item.get("hidden", False)),
                "grade": grade,
                "icon_file": item.get("icon") or "",
                "unlocked": un,
                "unlock_time": ts,
            })
        if all_un and max_ts > 0:
            trophies[0]["unlocked"] = True
            trophies[0]["unlock_time"] = max_ts + 1

        game_icon = b""
        if tid:
            try:
                game_icon = to_512_png(ftp_retr(ftp, f"/data/homebrew/{tid}/sce_sys/icon0.png"))
            except Exception:
                pass

        badge_pngs: dict[int, bytes] = {}
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
            futs = {ex.submit(download_badge_png, aid, t["icon_file"]): t["id"] for t in trophies if t["icon_file"]}
            for fut, t_id in futs.items():
                png = fut.result()
                if png:
                    badge_pngs[t_id] = png
        if not game_icon and badge_pngs:
            game_icon = next(iter(badge_pngs.values()))

        ucp_bytes, ucp_sha1 = build_ucp(npwr_id, gname, trophies, game_icon, badge_pngs)
        dat_bytes = build_trptitle_dat(npwr_id, ucp_sha1, trophies, identity)

        conf_dir = f"/user/trophy2/nobackup/conf/{npwr_id}"
        data_dir = f"/user/home/{chosen_uid}/trophy2/nobackup/data/{npwr_id}"
        ftp_mkd_ok(ftp, conf_dir)
        ftp_mkd_ok(ftp, data_dir)
        ftp_stor_atomic(ftp, f"{conf_dir}/TROPHY.UCP", ucp_bytes)
        ftp_stor_atomic(ftp, f"{data_dir}/TRPTITLE.DAT", dat_bytes)

        # Write trophy-sync.tsv inside game prefix for prospero-win (live TRPTITLE.DAT + L3+R3 menu)
        tsv_lines = [f"#npwr={npwr_id}\tuid={chosen_uid}"]
        for t in trophies:
            nm = t["name"].replace("\t", " ").replace("\n", " ").replace("\r", " ")
            tsv_lines.append(f"{t['id']}\t{t['api_name']}\t{t['grade']}\t{1 if t['unlocked'] else 0}\t{nm}")
        try:
            ftp_mkd_ok(ftp, f"{prefix}/drive_c/playden")
            ftp_stor_atomic(ftp, f"{prefix}/drive_c/playden/trophy-sync.tsv", ("\n".join(tsv_lines) + "\n").encode("utf-8"))
        except Exception as ex:
            print("  Note: trophy-sync.tsv skipped:", ex)

        # Update trophy_tracker.db row
        p_tot = sum(1 for t in trophies if t["grade"] == "P")
        g_tot = sum(1 for t in trophies if t["grade"] == "G")
        s_tot = sum(1 for t in trophies if t["grade"] == "S")
        b_tot = sum(1 for t in trophies if t["grade"] == "B")
        p_un = sum(1 for t in trophies if t["grade"] == "P" and t["unlocked"])
        g_un = sum(1 for t in trophies if t["grade"] == "G" and t["unlocked"])
        s_un = sum(1 for t in trophies if t["grade"] == "S" and t["unlocked"])
        b_un = sum(1 for t in trophies if t["grade"] == "B" and t["unlocked"])
        pts_tot = g_tot * 90 + s_tot * 30 + b_tot * 15
        pts_un = g_un * 90 + s_un * 30 + b_un * 15
        pct_prog = (pts_un * 100) // pts_tot if pts_tot else 0
        now_s = int(datetime.datetime.now(datetime.timezone.utc).timestamp())
        last_iso = datetime.datetime.fromtimestamp(max_ts or now_s, tz=datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        tid_key = f"20:{npwr_id}"
        icon_uri = f"/user/app/{tid}/sce_sys/icon0.png" if tid else ""

        con.execute(
            "INSERT OR REPLACE INTO titles (titleid, platform_set, platinum_num, gold_num, silver_num, bronze_num, has_group, name, icon_uri) VALUES (?, 0, ?, ?, ?, ?, 0, ?, ?)",
            (tid_key, p_tot, g_tot, s_tot, b_tot, gname, icon_uri),
        )
        con.execute(
            "INSERT OR REPLACE INTO title_records (titleid, unlocked_platinum_num, unlocked_gold_num, unlocked_silver_num, unlocked_bronze_num, progress, time_last_update) VALUES (?, ?, ?, ?, ?, ?, ?)",
            (tid_key, p_un, g_un, s_un, b_un, pct_prog, last_iso),
        )
        if tid:
            con.execute("INSERT OR REPLACE INTO id_bindings (nptitleid, titleid) VALUES (?, ?)", (f"{tid}_00", tid_key))
        synced += 1
        un_total = sum(1 for t in trophies if t["unlocked"])
        print(f"  Synced {un_total}/{len(trophies)} trophies ({pct_prog}%), {len(badge_pngs)} real badges, UCP={len(ucp_bytes)}B")

    con.commit()
    con.close()
    if synced > 0:
        ftp_stor_atomic(ftp, tracker_remote, tracker_tmp.read_bytes())
        print(f"\nUpdated {tracker_remote} ({synced} game(s) synced).")
    ftp.quit()
    return 0


if __name__ == "__main__":
    sys.exit(main())
