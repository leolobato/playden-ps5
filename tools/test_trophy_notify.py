#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Simulate Steam achievement unlock notifications on a jailbroken PS5.

Streams the compiled Playden/prospero-win notify_relay.elf payload to the
console's ELF loader (elfldr on TCP port 9021) with the exact InteractiveToastTemplateB
JSON payload used by prospero-win (channelType "Trophies", native trophy/platinum
sounds, real Steam badge or game logo icon0.png fallback).

Examples:
  python3 tools/test_trophy_notify.py --host 192.168.1.50
  python3 tools/test_trophy_notify.py --host 192.168.1.50 --platinum
  python3 tools/test_trophy_notify.py --host 192.168.1.50 --logo FAKE77031
  python3 tools/test_trophy_notify.py --host 192.168.1.50 --demo
"""
import argparse
import datetime
import json
from pathlib import Path
import socket
import sys
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ELF = ROOT / "build/notify-relay/notify_relay.elf"
MARKER = b"PW-NOTIFY-RELAY-JSON-V1"
RELAY_ROOM = 16384
DEFAULT_PORT = 9021
DEFAULT_DEMO_APPID = 620  # Portal 2 (public Steam achievement schema)
STEAM_ICON_BASE = "https://shared.fastly.steamstatic.com/community_assets/images/apps/"


def fetch_steam_achievements(appid: int, language: str = "english") -> list[tuple[str, str, str]]:
    """Fetch real (name, description, icon_url) entries from Steam's public Web API."""
    url = (
        f"https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/"
        f"?appid={appid}&language={language}"
    )
    req = urllib.request.Request(url, headers={"User-Agent": "PlaydenTrophyTest/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=4.0) as resp:
            data = json.loads(resp.read().decode("utf-8"))
    except (OSError, urllib.error.URLError, ValueError):
        return []
    out: list[tuple[str, str, str]] = []
    for item in data.get("response", {}).get("achievements", []):
        name = (item.get("localized_name") or item.get("internal_name") or "").strip()
        desc = (item.get("localized_desc") or "").strip()
        icon = (item.get("icon") or "").strip()
        if not name:
            continue
        icon_url = f"{STEAM_ICON_BASE}{appid}/{icon}" if icon else ""
        out.append((name, desc, icon_url))
    return out


def build_trophy_json(title: str, subtitle: str, icon: str, platinum: bool, seq: int = 0) -> bytes:
    now = datetime.datetime.now(datetime.timezone.utc)
    created = now.strftime("%Y-%m-%dT%H:%M:%S.") + f"{now.microsecond // 1000:03d}Z"
    notif_id = str(100000000 + (int(now.timestamp()) % 800000) * 1000 + (seq % 1000))
    view_data: dict = {}
    if icon:
        view_data["icon"] = {"type": "Url", "parameters": {"url": icon}}
    view_data["message"] = {"body": title}
    if subtitle:
        view_data["subMessage"] = {"body": subtitle}
    payload = {
        "rawData": {
            "viewTemplateType": "InteractiveToastTemplateB",
            "channelType": "Trophies",
            "useCaseId": "IDC",
            "soundEffect": "psfx_platinum_trophy_toast" if platinum else "psfx_trophy_toast",
            "toastOverwriteType": "No",
            "isImmediate": True,
            "priority": 100,
            "viewData": view_data,
        },
        "createdDateTime": created,
        "localNotificationId": notif_id,
    }
    return json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def patch_relay_elf(elf_bytes: bytes, payload_json: bytes) -> bytes:
    if len(payload_json) >= RELAY_ROOM:
        raise ValueError(f"JSON payload too large ({len(payload_json)} >= {RELAY_ROOM})")
    idx = elf_bytes.find(MARKER)
    if idx < 0 or idx + RELAY_ROOM > len(elf_bytes):
        raise ValueError("Relay marker PW-NOTIFY-RELAY-JSON-V1 not found in ELF")
    padding = elf_bytes[idx + len(MARKER) : idx + RELAY_ROOM]
    if any(b != 0 for b in padding):
        raise ValueError("Relay payload buffer is not zero-padded")
    patched = bytearray(elf_bytes)
    patched[idx : idx + len(payload_json)] = payload_json
    patched[idx + len(payload_json)] = 0
    return bytes(patched)


def send_elf(host: str, port: int, elf_bytes: bytes, timeout: float = 10.0) -> None:
    with socket.create_connection((host, port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        sock.sendall(elf_bytes)
        sock.shutdown(socket.SHUT_WR)
        # elfldr keeps the socket open while notify_relay.elf sleeps 3 s and exits.
        while True:
            try:
                chunk = sock.recv(256)
                if not chunk:
                    break
            except socket.timeout:
                break


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, help="PS5 IP address (with elfldr on port 9021)")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="elfldr TCP port (default: 9021)")
    parser.add_argument("--elf", type=Path, default=DEFAULT_ELF, help="Path to notify_relay.elf")
    parser.add_argument("--title", default="Wake Up Call", help="Achievement title")
    parser.add_argument("--desc", default="Survive the manual override", help="Achievement description")
    parser.add_argument("--icon", default="", help="Icon URL (https://...) or PS5 path (/user/...)")
    parser.add_argument("--appid", type=int, default=0, help="Fetch a real achievement + badge URL from Steam Web API for this AppID")
    parser.add_argument("--logo", default="", help="Title ID to test game logo fallback (e.g. FAKE77031)")
    parser.add_argument("--platinum", action="store_true", help="Use Platinum trophy sound")
    parser.add_argument("--demo", action="store_true", help="Send 3 demo toasts (real Steam badge, logo fallback, platinum)")
    parser.add_argument("--dry-run", action="store_true", help="Build and verify patched ELF without sending")
    args = parser.parse_args()

    if not args.elf.is_file():
        print(f"Missing relay ELF: {args.elf}", file=sys.stderr)
        return 1
    elf_bytes = args.elf.read_bytes()

    logo_title = args.logo or "FAKE77031"
    logo_icon = f"/user/app/{logo_title}/sce_sys/icon0.png"
    steam_entries: list[tuple[str, str, str]] = []
    if args.demo or args.appid > 0:
        query_appid = args.appid if args.appid > 0 else DEFAULT_DEMO_APPID
        steam_entries = fetch_steam_achievements(query_appid)

    if args.demo:
        if steam_entries:
            t1, d1, i1 = steam_entries[0]
            t3, d3, i3 = steam_entries[-1] if len(steam_entries) > 1 else steam_entries[0]
            t3 = f"{t3} (100%)"
        else:
            t1, d1, i1 = "Wake Up Call", "Survive the manual override", logo_icon
            t3, d3, i3 = "Mastery (100%)", "All achievements unlocked!", logo_icon
        cases = [
            (t1, d1, i1 or logo_icon, False),
            ("Game Logo Fallback", "Fallback using icon0.png", logo_icon, False),
            (t3, d3, i3 or logo_icon, True),
        ]
    else:
        title, desc = args.title, args.desc
        if args.icon:
            icon = args.icon
        elif args.logo:
            icon = logo_icon
        elif steam_entries:
            title, desc, icon = steam_entries[0]
            if not icon:
                icon = logo_icon
        else:
            icon = logo_icon
        cases = [(title, desc, icon, args.platinum)]

    for i, (title, desc, icon, platinum) in enumerate(cases):
        if i > 0 and not args.dry_run:
            print("Waiting 4 s before next toast...")
            time.sleep(4.0)
        payload = build_trophy_json(title, desc, icon, platinum, seq=i)
        patched = patch_relay_elf(elf_bytes, payload)
        kind = "platinum" if platinum else "unlock"
        print(f"[{i + 1}/{len(cases)}] {kind}: {title!r} | {desc!r} | icon={icon or '(none)'}")
        if args.dry_run:
            print(f"  dry-run ok: json={len(payload)} bytes, elf={len(patched)} bytes")
            print(f"  payload={payload.decode('utf-8')}")
        else:
            send_elf(args.host, args.port, patched)
            print(f"  sent to {args.host}:{args.port}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
