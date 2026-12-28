import http.server
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))

import collect_logs  # noqa: E402


def title_log(app, account='Alice', time=1791601941):
    return (f'== session-1.log\nPW_REPORT/1 build=abc profile=playden-steam-{app} cycle=0 pid=5 time={time}\n'
            f'REC seq=561 WINE trace:process:SetEnvironmentVariableW (L"SteamAppUser" L"{account}")\n'
            f'REC seq=562 WINE trace:process:SetEnvironmentVariableW (L"SteamUser" L"{account}")\n')


class CollectLogsTests(unittest.TestCase):
    def test_picks_the_title_of_the_asked_app(self):
        logs = {'FAKE78001': title_log(220), 'FAKE78002': title_log(40800)}
        self.assertEqual(collect_logs.pick_title(logs, app=40800), 'FAKE78002')
        self.assertIsNone(collect_logs.pick_title(logs, app=1))

    def test_picks_the_asked_title_or_the_newest(self):
        logs = {'FAKE78001': title_log(220), 'FAKE78002': title_log(40800)}
        self.assertEqual(collect_logs.pick_title(logs, title='FAKE78001'), 'FAKE78001')
        self.assertIsNone(collect_logs.pick_title(logs, title='FAKE78009'))
        newer = {'FAKE78001': title_log(220, time=100), 'FAKE78002': title_log(40800, time=200)}
        self.assertEqual(collect_logs.pick_title(newer), 'FAKE78002')
        self.assertIsNone(collect_logs.pick_title({}))

    def test_lists_games_by_last_run(self):
        logs = {'FAKE78001': title_log(220, time=100),
                'FAKE78002': title_log(40800, time=300) + 'PW_REPORT/1 build=abc profile=x time=50\n',
                'FAKE78003': 'no report yet\n'}
        rows = collect_logs.games(logs, {'FAKE78001': 'Half-Life 2'})
        self.assertEqual([row['title'] for row in rows], ['FAKE78002', 'FAKE78001', 'FAKE78003'])
        self.assertEqual(rows[0]['last_run'], 300)
        self.assertEqual(rows[1]['name'], 'Half-Life 2')
        self.assertEqual(rows[2]['last_run'], 0)
        table = collect_logs.game_table(rows)
        self.assertIn('1. unknown game  (FAKE78002, app 40800', table)
        self.assertIn('Half-Life 2  (FAKE78001, app 220', table)
        self.assertIn('last run never', table)

    def test_a_log_names_its_game_after_the_title_is_gone(self):
        header = 'PLAYDEN_TITLE_LOG/1 install=steam-271590 name=Grand Theft Auto V Legacy\n'
        gta = header + title_log(271590, time=500)
        reused = ('PLAYDEN_TITLE_LOG/1 install=local-7c4b name=profile=playden-steam-9\n'
                  '== session-1.log\nPW_REPORT/1 profile=playden-local-7c4b time=400\n')
        self.assertEqual(collect_logs.title_app(gta), 271590)
        self.assertIsNone(collect_logs.title_app(reused))
        self.assertIsNone(collect_logs.title_header('PLAYDEN_TITLE_LOG/1 install=a b name=x\n'))
        logs = {'FAKE78045': gta, 'FAKE78005': reused}
        # The header's name wins over the one a later game's title has.
        rows = collect_logs.games(logs, {'FAKE78005': 'Another Game'})
        self.assertEqual([(row['title'], row['name'], row['last_run']) for row in rows],
                         [('FAKE78045', 'Grand Theft Auto V Legacy', 500),
                          ('FAKE78005', 'profile=playden-steam-9', 400)])
        self.assertEqual(collect_logs.pick_title(logs, app=271590), 'FAKE78045')
        # The header's store wins over the body, and a game's name is no account name.
        self.assertIsNone(collect_logs.title_app('PLAYDEN_TITLE_LOG/1 install=gog-5 name=G\n' + title_log(7)))
        self.assertIsNone(collect_logs.title_app('PLAYDEN_TITLE_LOG/1 install=steam-22-extra name=G\n' + title_log(22)))
        evil = 'PLAYDEN_TITLE_LOG/1 install=local-9 name=Evil L"SteamUser" L"\n' + 'x L"SteamUser" L"Carol"\n'
        self.assertEqual(collect_logs.account_names([evil]), {'Carol'})

    def test_title_names_lose_any_store_suffix(self):
        self.assertEqual(collect_logs.without_store_suffix('Half-Life 2 (Steam)'), 'Half-Life 2')
        self.assertEqual(collect_logs.without_store_suffix('Delores (Epic)'), 'Delores')
        self.assertEqual(collect_logs.without_store_suffix('Gothic (GOG)'), 'Gothic')
        self.assertEqual(collect_logs.without_store_suffix('Imported'), 'Imported')
        self.assertEqual(collect_logs.without_store_suffix('Game (Steam) (GOG)'), 'Game (Steam)')
        self.assertEqual(collect_logs.without_store_suffix(' (Steam)'), ' (Steam)')
        self.assertIsNone(collect_logs.without_store_suffix(None))

    def test_redacts_the_account_name_and_steam_ids(self):
        text = title_log(220) + 'cloud user=alice id=76561198000000001 path=C:/users/Alice/saves\n'
        names = collect_logs.account_names([text])
        self.assertEqual(names, {'Alice'})
        redacted = collect_logs.redact(text, names)
        self.assertNotIn('alice', redacted.lower())
        self.assertNotIn('76561198000000001', redacted)
        self.assertIn('<steam-user>', redacted)
        self.assertIn('<steam-id>', redacted)

    def test_redacts_owner_account_ids(self):
        # The same cases as web_logs_source_test.cpp.
        for text, expected in (
            ('family step=license package=600 owner=157084330 flags=0x4000',
             'family step=license package=600 owner=<steam-id> flags=0x4000'),
            ('family step=licenses owners=1043647817:1,1541563032:22,+3 flags=none',
             'family step=licenses owners=<steam-id>:1,<steam-id>:22,+3 flags=none'),
            ('owners=1043647817:1,1541563032', 'owners=<steam-id>:1,<steam-id>'),
            ('family webapi app=730 owners=76561198000000002,76561198000000003 exclude_reason=0',
             'family webapi app=730 owners=<steam-id>,<steam-id> exclude_reason=0'),
        ):
            self.assertEqual(collect_logs.redact(text, set()), expected)
        for kept in ('owner=cm step=x', 'owner=shared x', 'owner=0 flags=0x1', 'owner=family-1 flags=0x1',
                     'owner=self flags=0x1', 'family webapi shared_apps=3 owners=2 unlicensed=1',
                     'owners=none flags=none', 'owners=family-1:1,family-2:2', 'co_owner=123', 'owner=123x'):
            self.assertEqual(collect_logs.redact(kept, set()), kept)

    def test_redacts_the_family_group_ps5_user_and_home_addresses(self):
        # The same cases as web_logs_source_test.cpp.
        for text, expected in (
            ('family webapi group=y family_groupid=48224 role=2',
             'family webapi group=y family_groupid=<family-group> role=2'),
            ('keyboard module=3 init=0x00000000 open=0x00000001 user=307640721',
             'keyboard module=3 init=0x00000000 open=0x00000001 user=<ps5-user>'),
            ('REC seq=9 t=1.5 PW_WINEN hid mouse module=0xd init=0 open=0x1 merged=1 user=307640721\n',
             'REC seq=9 t=1.5 PW_WINEN hid mouse module=0xd init=0 open=0x1 merged=1 user=<ps5-user>\n'),
            ('pad users initial=307640721 rc=0x00000000 foreground=307640721 rc=0x00000000\nforeground=7',
             'pad users initial=<ps5-user> rc=0x00000000 foreground=<ps5-user> rc=0x00000000\nforeground=7'),
            ('pad users initial=-1 rc=0x80000000 foreground=0 rc=0x80000000',
             'pad users initial=-1 rc=0x80000000 foreground=0 rc=0x80000000'),
            ('started port=7031 address=192.168.2.83', 'started port=7031 address=<home-ip>'),
            ('GET /report 200 12 192.168.2.25', 'GET /report 200 12 <home-ip>'),
            ('10.1.2.3:27015 (172.16.0.1) 172.31.255.254,', '<home-ip>:27015 (<home-ip>) <home-ip>,'),
        ):
            self.assertEqual(collect_logs.redact(text, set()), expected)
        for kept in ('family_groupid=0', 'user=0 user=-1 user=alice steamuser=12 user=12x', 'foreground=7',
                     'cm 155.133.248.39:27017 dns 1.1.1.1 local 127.0.0.1', '172.15.0.1 172.32.0.1 192.169.0.1',
                     'Version=10.0.0.0', '10.0.22621.1 10.0.1.256 1.10.0.1.5 10.0.1.2.3 x10.0.1.2 10.0.1.2x'):
            self.assertEqual(collect_logs.redact(kept, set()), kept)

    def test_redacts_sign_in_codes_and_tokens(self):
        # The same table as auth_redaction_test.cpp and web_logs_source_test.cpp.
        redacted = (
            ('GET https://embed.gog.com/on_login_success?origin=client&code=SyntheticCode0123456789abc',
             'GET https://embed.gog.com/on_login_success?origin=client&code=<redacted>'),
            ('code=SyntheticCode0123456789abc&origin=client',
             'code=<redacted>&origin=client'),
            ('Code=ABCDEFGHIJKLMNOPqrst end',
             'Code=<redacted> end'),
            ('chunk https://gog-cdn-fastly.gog.com/token=nva=1790000000~dirs=4~token=0a1b2c3d4e5f60718293a4b5c6d7e8f9/content-system/v2/store/1/ab/cd/x status=200',
             'chunk https://gog-cdn-fastly.gog.com/token=<redacted> status=200'),
            ('path /~token=0a1b2c3d4e5f60718293a4b5c6d7e8f9',
             'path /~token=<redacted>'),
            ('https://gog-cdn.gcdn.co/content-system/v2/store/1/ab/cd/x?wsSecret=0a1b2c3d4e5f60718293a4b5c6d7e8f9&wsTime=1790000000&prefix=/x',
             'https://gog-cdn.gcdn.co/content-system/v2/store/1/ab/cd/x?wsSecret=<redacted>&wsTime=1790000000&prefix=/x'),
            ('{"access_token":"synthetic-access-1","expires_in":3600,"refresh_token" : "r"}',
             '{"access_token":"<redacted>","expires_in":3600,"refresh_token" : "<redacted>"}'),
            ('?access_token=a1&refresh_token=r2 next',
             '?access_token=<redacted>&refresh_token=<redacted> next'),
            ('ACCESS_TOKEN=x;',
             'ACCESS_TOKEN=<redacted>;'),
            ('PW_WINE64 chain=1 exe=Z:\\game.exe args=-AUTH_LOGIN=unused -AUTH_PASSWORD=0a1b2c3d4e5f60718293a4b5c6d7e8f9 -AUTH_TYPE=exchangecode -epicusername="Leo Player" -epicuserid=0f8fad5bd9cb469fa16570867728950e -epiclocale=en',
             'PW_WINE64 chain=1 exe=Z:\\game.exe args=-AUTH_LOGIN=unused -AUTH_PASSWORD=<redacted> -AUTH_TYPE=exchangecode -epicusername=<redacted> -epicuserid=<redacted> -epiclocale=en'),
            ('cmdline L"\\"Z:\\\\game.exe\\" -AUTH_PASSWORD=0a1b2c3d4e5f60718293a4b5c6d7e8f9 -epicusername=\\"Leo Player\\" -epicuserid=0f8fad5bd9cb469fa16570867728950e\\"',
             'cmdline L"\\"Z:\\\\game.exe\\" -AUTH_PASSWORD=<redacted> -epicusername=<redacted> -epicuserid=<redacted>\\"'),
            ('grant_type=exchange_code&exchange_code=SyntheticExchangeCode0123456789&token_type=eg1',
             'grant_type=exchange_code&exchange_code=<redacted>&token_type=eg1'),
            ('header eg1~eyJhbGciOiJFUzI1NiJ9.eyJzdWIiOiIwZjhmYWQ1YiJ9.sig end',
             'header eg1~<redacted> end'),
            ('trace:process:CreateProcessInternalW cmdline L"\\"Z:\\\\game.exe\\" -epicusername=\\7530\\4e2d -epicuserid=0f8fad5bd9cb469fa16570867728950e\\""',
             'trace:process:CreateProcessInternalW cmdline L"\\"Z:\\\\game.exe\\" -epicusername=<redacted> -epicuserid=<redacted>\\""'),
            ('args=-x "-epicusername=Leo Player" -epiclocale=en',
             'args=-x "-epicusername=<redacted>" -epiclocale=en'),
            ('cmdline L"\\"Z:\\\\g.exe\\" \\"-epicusername=Leo Player\\" -x"',
             'cmdline L"\\"Z:\\\\g.exe\\" \\"-epicusername=<redacted>\\" -x"'),
            ('\\"-epicusername=Leo Pl"... next',
             '\\"-epicusername=<redacted>"... next'),
            ('"-epicusername=\\00d6 Leo" -x',
             '"-epicusername=<redacted>" -x'),
            ('-epicusername=J\\00f6rg -epiclocale=de',
             '-epicusername=<redacted> -epiclocale=de'),
            ('L"\\"Z:\\\\g.exe\\" -epicusername=Leo\\" next',
             'L"\\"Z:\\\\g.exe\\" -epicusername=<redacted>\\" next'),
            ('-epicusername=\\"Leo Pl"... next',
             '-epicusername=<redacted>"... next'),
            ("-epicusername=O'Brien,Jr;#1 -epiclocale=en",
             '-epicusername=<redacted> -epiclocale=en'),
            ('x "-epicusername=Sam \\"Q\\" Smith" -x',
             'x "-epicusername=<redacted>" -x'),
            ('L"\\"-epicusername=Sam \\\\\\"Q\\\\\\" Smith\\" -x"',
             'L"\\"-epicusername=<redacted>\\" -x"'),
            ('-epicusername="Sam \\"Q\\" Smith" -x',
             '-epicusername=<redacted> -x'),
            ('-AUTH_PASSWORD="SyntheticCode 1" -epicuserid="0f8fad5b" -x',
             '-AUTH_PASSWORD=<redacted> -epicuserid=<redacted> -x'),
            ('-epicusername="Leo\\\nnext line "x" end',
             '-epicusername=<redacted>\nnext line "x" end'),
        )
        kept = (
            'exit code=1',
            'code=0',
            'step=publish code=publication-control-collision',
            'sharing: account link start ok=0 code=authorization_pending',
            'code=WDJB-MJHT',
            'token=y',
            'missing_token=12345678901234567890',
            'code=abcdef012345678',
            'access_token=',
            '"access_token":""',
            'transcode=AAAAAAAAAAAAAAAAAAAAAA',
            'step=app_info at=access_token error=protocol decode=0',
            # #1252: the publisher's refusal, as Playden logs it.
            'publisher status app=12210 expired=0 missing=0 signin-refused=1 detail="call=CreateTicketScAuthToken2 http=200 error=AuthenticationFailed"',
        )
        for text, expected in redacted:
            self.assertEqual(collect_logs.redact(text, set()), expected)
            self.assertEqual(collect_logs.redact(expected, set()), expected)
        for text in kept:
            self.assertEqual(collect_logs.redact(text, set()), text)
        # Credentials go first: a token holding a SteamID or a home address goes whole, not in pieces.
        self.assertEqual(collect_logs.redact('code=X76561198000000001Y192.168.2.83Z', set()), 'code=<redacted>')

    def test_redacts_the_rockstar_account(self):
        # The same table as auth_redaction_test.cpp and web_logs_source_test.cpp.
        redacted = (
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Received user info request from launcher (launcher in online mode, env: 3, logged in as: 240013579)',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Received user info request from launcher (launcher in online mode, env: 3, logged in as: <redacted>)'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Received login response from launcher (launcher in online mode, logged in as: R* ID 240013579, email: probe@example.com)',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Received login response from launcher (launcher in online mode, logged in as: R* ID <redacted>, email: <redacted>)'),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile 'Probe_Player' (Online: 1, Auto Sign In: 0, Save Email: 1)",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile '<redacted>' (Online: 1, Auto Sign In: 0, Save Email: 1)"),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile 'O'Probe' (Online: 1",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile '<redacted>' (Online: 1"),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile 'O'Probe",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile '<redacted>"),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Ignore auto login attempt, already signed in to 'O'Probe",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Ignore auto login attempt, already signed in to '<redacted>"),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile 'Probe_Pl",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile '<redacted>"),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Ignore auto login attempt, already signed in to 'Probe_Player'",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Ignore auto login attempt, already signed in to '<redacted>"),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Sign in complete for profile 'Probe_Player': online",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Sign in complete for profile '<redacted>': online"),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Sign in failed for profile 'Probe_Player'",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Sign in failed for profile '<redacted>"),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signed in online to profile: Probe_Player\r\nnext',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signed in online to profile: <redacted>\r\nnext'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile: Probe_Player\nnext',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile: <redacted>\nnext'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Saved profile for Probe_Player',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Saved profile for <redacted>'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Failed saving profile for Probe_Player',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Failed saving profile for <redacted>'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| UpdateAutoSignInData: Probe_Player: false',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| UpdateAutoSignInData: <redacted>: false'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Profile found for offline mode: Probe_Player',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Profile found for offline mode: <redacted>'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Begin offline profile sign in: Probe_Player',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Begin offline profile sign in: <redacted>'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Queue offline signin of autosignin profile: Probe_Player',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Queue offline signin of autosignin profile: <redacted>'),
            ('REC seq=72 t=2.6 WINESERVER pdlaunch: sdk| [31250] Launcher profile (Probe_Player/240013579) must have saved profile in on this machine.',
             'REC seq=72 t=2.6 WINESERVER pdlaunch: sdk| [31250] Launcher profile (<redacted>) must have saved profile in on this machine.'),
            ('REC seq=72 t=2.6 WINESERVER pdlaunch: sdk| [31250] Launcher signed into a different profile (240013579) than game (240013580), signing out.',
             'REC seq=72 t=2.6 WINESERVER pdlaunch: sdk| [31250] Launcher signed into a different profile (<redacted>) than game (<redacted>), signing out.'),
            ('REC seq=72 t=2.6 WINESERVER pdlaunch: sdk| [31250]  Steam user: Probe Player',
             'REC seq=72 t=2.6 WINESERVER pdlaunch: sdk| [31250]  Steam user: <redacted>'),
            ("REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Client logged in to rockstar id '240013579'",
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Client logged in to rockstar id '<redacted>'"),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Consuming game invite from 240013581, for reason 2',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Consuming game invite from <redacted>, for reason 2'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Joining via Discord to player 240013581',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Joining via Discord to player <redacted>'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Setting launch invite (title: 11, gamer: SC 240013581)',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Setting launch invite (title: 11, gamer: SC <redacted>)'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| HandleMsgGameInviteSent - From Probe_Friend (240013581) - "join me"',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| HandleMsgGameInviteSent - From <redacted>'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| HandleMsgSendGameInviteViaLauncherServices - To Probe_Friend - "join me"',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| HandleMsgSendGameInviteViaLauncherServices - To <redacted>'),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Queuing client of accepted game invite from \'Probe_Friend\': "join me"',
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Queuing client of accepted game invite from '<redacted>"),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Notifying client of jvp to \'Probe_Friend\': "x"',
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Notifying client of jvp to '<redacted>"),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Queuing client of JVP to \'Probe_Friend\': "x"',
             "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Queuing client of JVP to '<redacted>"),
            ('REC seq=71 t=2.5 WINESERVER pdscpatch: sc|  Consumed invite from: Probe_Friend',
             'REC seq=71 t=2.5 WINESERVER pdscpatch: sc|  Consumed invite from: <redacted>'),
            ('pdlaunch: login: rockstarId=240013579 ticket=596 bytes',
             'pdlaunch: login: rockstarId=<redacted> ticket=596 bytes'),
            ('rockstarId=240013579rockstarId=240013580',
             'rockstarId=<redacted>rockstarId=<redacted>'),
            ('pdlaunch: user info: environment 3, rockstarId 240013579',
             'pdlaunch: user info: environment 3, rockstarId <redacted>'),
            ('pdscpatch: sign-in: task started=1 for R* id 240013579 (ticket 596 bytes)',
             'pdscpatch: sign-in: task started=1 for R* id <redacted> (ticket 596 bytes)'),
        )
        kept = (
            'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Received user info request from launcher (launcher in offline mode, env: 3, logged in as: 0)',
            "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Signing in to profile '' (Online: 1, Auto Sign In: 0, Save Email: 1)",
            "REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Social Club UI - Entering State: 'WAIT_BROWSER'",
            'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Notifying authentication state event. Signed in: true',
            'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Received title info from launcher: title name: gta5, platform id: 8, title id: 11',
            'REC seq=71 t=2.5 WINESERVER pdscpatch: sc| Sign in failed.',
            'pdlaunch: user info: environment 3, rockstarId 0',
            'WINE fixme: Saved profile for graphics',
            'misc| Saved profile for graphics',
        )
        for text, expected in redacted:
            self.assertEqual(collect_logs.redact(text, set()), expected)
            self.assertEqual(collect_logs.redact(expected, set()), expected)
        for text in kept:
            self.assertEqual(collect_logs.redact(text, set()), text)

    def test_finds_the_account_name_in_any_log(self):
        stopped_early = '== session-1.log\nPW_REPORT/1 profile=playden-steam-220\nopen C:/users/Alice failed\n'
        names = collect_logs.account_names([stopped_early, title_log(40800)])
        self.assertNotIn('alice', collect_logs.redact(stopped_early, names).lower())

    def test_reports_the_latest_firmware(self):
        self.assertEqual(collect_logs.firmware(['console_firmware=13.40 x', 'a\nconsole_firmware=13.60 y']), '13.60')
        self.assertIsNone(collect_logs.firmware(['nothing']))

    def test_reports_the_kit_runtime_not_its_folder_id(self):
        manifests = {'old-kit': {'kit_id': 'old-kit', 'runtime': {'artifact_revision': 'f729534-kit-0.12'},
                                 'capabilities': ['dxvk', 'wine-mono']},
                     'playden-kit': {'kit_id': 'playden-kit', 'runtime': {'artifact_revision': 'ce28942-kit-0.13'},
                                     'capabilities': ['dxvk']}}
        folders, fetch = collect_logs.folders, collect_logs.fetch
        collect_logs.folders = lambda ftp, path: ['old-kit']
        collect_logs.fetch = lambda ftp, path: json.dumps(manifests[path.split('/')[-2]]).encode()
        try:
            self.assertEqual(collect_logs.active_kit(None),
                             {'kit runtime': 'f729534-kit-0.12', 'kit capabilities': 'dxvk, wine-mono'})
            # A kit left under the id it had before is not the one Playden uses.
            collect_logs.folders = lambda ftp, path: ['.previous-x', 'old-kit', 'playden-kit']
            self.assertEqual(collect_logs.active_kit(None), {'kit runtime': 'ce28942-kit-0.13', 'kit capabilities': 'dxvk',
                                                             'other kit folders': 'old-kit'})
            collect_logs.folders = lambda ftp, path: []
            self.assertEqual(collect_logs.active_kit(None), {'kit runtime': None})
        finally:
            collect_logs.folders, collect_logs.fetch = folders, fetch

    def test_exported_recipes_stay_out_of_the_bundle(self):
        for name in ('recipe-274520.json', 'recipe-274520.json.tmp', 'recipe-gog-1207658924.json',
                     'recipe-epic-0f8fad5bd9cb469fa16570867728950e.json',
                     'recipe-local-2bb7b7fa-e2f3-4b55-a118-7d33aaba5a8f.json'):
            self.assertTrue(collect_logs.is_recipe(name), name)
        for other in ('recipe-.json', 'recipe-abc.json', 'recipe-0.json', 'runtime.log', 'title-FAKE78001.log',
                      'xrecipe-1.json', 'recipe-local-nope.json', 'recipe-epic-123.json',
                      'recipe-epic-0F8FAD5BD9CB469FA16570867728950E.json'):
            self.assertFalse(collect_logs.is_recipe(other), other)
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory) / 'bundle.zip'
            collect_logs.write_bundle(out, '| Field | Value |\n', {'runtime.log': 'started\n'})
            with zipfile.ZipFile(out) as archive:
                self.assertEqual(sorted(archive.namelist()), ['logs/runtime.log', 'summary.md'])


class StubPlayden(http.server.BaseHTTPRequestHandler):
    """Playden's web access as the --http path sees it: the log index and a report zip."""
    index = {'games': [{'title': 'FAKE78002', 'app': 40800, 'name': None, 'last_run': 300, 'size': 10, 'files': []},
                       {'title': 'FAKE78001', 'app': 220, 'name': 'Half-Life 2', 'last_run': 100, 'size': 10, 'files': []}],
             'playden': [{'name': 'runtime.log', 'changed': 1, 'size': 5}]}
    requests = []

    def do_GET(self):
        StubPlayden.requests.append(self.path)
        if self.path == '/api/logs':
            body, kind = json.dumps(self.index).encode(), 'application/json'
        elif self.path.startswith('/api/report.zip'):
            buffer = io.BytesIO()
            with zipfile.ZipFile(buffer, 'w', zipfile.ZIP_STORED) as archive:
                archive.writestr('summary.md', '| Field | Value |\n| --- | --- |\n| asked | ' + self.path + ' |\n')
                archive.writestr('logs/runtime.log', 'console_firmware=4.03\n')
            body, kind = buffer.getvalue(), 'application/zip'
        else:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header('Content-Type', kind)
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class CollectLogsHttpTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), StubPlayden)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def run_tool(self, *extra):
        StubPlayden.requests = []
        return subprocess.run([sys.executable, '-I', str(ROOT / 'tools' / 'collect_logs.py'), '--http', '--host', '127.0.0.1',
                               '--port', str(self.server.server_address[1]), *extra],
                              capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=60)

    def report(self, *extra):
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory) / 'report.zip'
            result = self.run_tool('--out', str(out), *extra)
            self.assertEqual(result.returncode, 0, result.stderr)
            with zipfile.ZipFile(out) as archive:
                self.assertEqual(archive.namelist(), ['summary.md', 'logs/runtime.log'])
            return result, StubPlayden.requests

    def test_lists_the_games_from_the_index(self):
        result = self.run_tool('--list')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('1. unknown game  (FAKE78002, app 40800', result.stdout)
        self.assertIn('Half-Life 2  (FAKE78001, app 220', result.stdout)
        self.assertEqual(StubPlayden.requests, ['/api/logs'])

    def test_downloads_the_newest_game_without_a_terminal(self):
        result, requests = self.report()
        self.assertEqual(requests, ['/api/logs', '/api/report.zip?title=FAKE78002'])
        self.assertIn('| asked | /api/report.zip?title=FAKE78002 |', result.stdout)
        self.assertIn('Wrote ', result.stdout)

    def test_picks_by_title_app_or_all(self):
        self.assertEqual(self.report('--title', 'FAKE78001')[1][-1], '/api/report.zip?title=FAKE78001')
        self.assertEqual(self.report('--app', '220')[1][-1], '/api/report.zip?title=FAKE78001')
        self.assertEqual(self.report('--all-titles')[1][-1], '/api/report.zip?title=all')
        result, requests = self.report('--app', '1')
        self.assertEqual(requests[-1], '/api/report.zip?title=none')
        self.assertIn('no game log found for app 1', result.stderr)

    def test_refuses_no_redact_and_says_when_playden_is_closed(self):
        result = self.run_tool('--no-redact')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('always redacted', result.stderr)
        closed = subprocess.run([sys.executable, '-I', str(ROOT / 'tools' / 'collect_logs.py'), '--http', '--host',
                                 '127.0.0.1', '--port', '9', '--list'], capture_output=True, text=True, timeout=60)
        self.assertNotEqual(closed.returncode, 0)
        self.assertIn('Is Playden open on the PS5', closed.stderr)


if __name__ == '__main__':
    unittest.main()
