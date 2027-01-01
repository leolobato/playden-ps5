#include "steam/backend/app_info.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>
#include <vector>

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      std::exit(1);                                                    \
    }                                                                  \
  } while (0)

namespace {

using namespace playden::steam;

constexpr std::uint32_t kApp = 4242;

const char kAppInfoText[] = R"VDF("appinfo"
{
	"appid"		"4242"
	"common"
	{
		"name"		"Test Game"
		"type"		"Game"
		"controller_support"		"full"
	}
	"extended"
	{
		"listofdlc"		"999, 998,bad,1000"
	}
	"config"
	{
		"installdir"		"TestGame"
		"launch"
		{
			"3"
			{
				"executable"		"DLC.exe"
				"config"
				{
					"oslist"		"windows"
					"ownsdlc"		"999"
				}
			}
			"0"
			{
				"executable"		"Game.exe"
				"arguments"		"-a \"b c\""
				"workingdir"		"bin"
				"description"		"Play"
				"type"		"default"
				"config"
				{
					"oslist"		"windows"
					"osarch"		"64"
				}
			}
			"10"
			{
				"executable"		"Other.exe"
				"config"
				{
					"oslist"		"windows,linux"
				}
			}
			"1"
			{
				"executable"		"game_linux"
				"config"
				{
					"oslist"		"linux"
				}
			}
			"2"
			{
				"executable"		"Beta.exe"
				"config"
				{
					"oslist"		"windows"
					"betakey"		"beta"
				}
			}
		}
	}
	"depots"
	{
		"baselanguages"		"english,german"
		"overridescddb"		"1"
		"101"
		{
			"name"		"Game Content"
			"config"
			{
				"oslist"		"windows"
			}
			"manifests"
			{
				"public"
				{
					"gid"		"123"
					"size"		"1000"
					"download"		"400"
				}
			}
		}
		"102"
		{
			"config"
			{
				"oslist"		"macos"
			}
			"manifests"
			{
				"public"
				{
					"gid"		"2"
					"size"		"1"
					"download"		"1"
				}
			}
		}
		"103"
		{
			"config"
			{
				"oslist"		"windows"
				"language"		"german"
			}
			"manifests"
			{
				"public"
				{
					"gid"		"3"
					"size"		"1"
					"download"		"1"
				}
			}
		}
		"104"
		{
			"sharedinstall"		"1"
			"manifests"
			{
				"public"
				{
					"gid"		"4"
					"size"		"1"
					"download"		"1"
				}
			}
		}
		"105"
		{
			"dlcappid"		"999"
			"manifests"
			{
				"public"
				{
					"gid"		"5"
					"size"		"10"
					"download"		"4"
				}
			}
		}
		"106"
		{
			"config"
			{
				"oslist"		"windows"
			}
			"manifests"
			{
				"public"		"777"
			}
		}
		"branches"
		{
			"public"
			{
				"buildid"		"42"
			}
		}
	}
}
)VDF";

std::string Buffer() { return std::string(kAppInfoText, sizeof(kAppInfoText) - 1) + std::string(2, '\0'); }

std::vector<std::uint32_t> Ids(const std::vector<DepotInfo>& depots) {
  std::vector<std::uint32_t> ids;
  for (const DepotInfo& d : depots) ids.push_back(d.id);
  return ids;
}

std::vector<std::string> LaunchIds(const std::vector<AppLaunch>& launches) {
  std::vector<std::string> ids;
  for (const AppLaunch& l : launches) ids.push_back(l.id);
  return ids;
}

using U32s = std::vector<std::uint32_t>;
using Strings = std::vector<std::string>;

// SelectDepots for the game alone, with its outputs split out.
bool Select(const AppInfo& app, const std::set<std::uint32_t>& owned_apps,
            const std::optional<std::set<std::uint32_t>>& owned_depots, std::string_view language,
            std::vector<DepotInfo>* selected, std::string* reason, std::string* effective = nullptr,
            std::vector<std::string>* languages = nullptr) {
  DepotSelection selection;
  selection.language = std::string(language);
  SelectionResult result;
  const bool ok = SelectDepots(app, {}, owned_apps, owned_depots, selection, &result);
  *selected = result.depots;
  *reason = result.reason;
  if (effective != nullptr) *effective = result.effective_language;
  if (languages != nullptr) *languages = result.languages;
  return ok;
}

std::string RejectedAs(const SelectionResult& result, std::uint32_t id) {
  for (const auto& rejected : result.rejected)
    if (rejected.id == id) return rejected.reason;
  return "";
}

void TestParse() {
  const auto app = ParseAppInfo(kApp, Buffer());
  CHECK(app);
  CHECK(app->app_id == kApp);
  CHECK(app->name == "Test Game");
  CHECK(app->type == "Game");
  CHECK(app->install_dir == "TestGame");
  CHECK(app->controller_support == "full");
  CHECK((app->dlc_app_ids == U32s{999, 998, 1000}));
  CHECK((Ids(app->depots) == U32s{101, 102, 103, 104, 105, 106}));
  CHECK(app->branches.size() == 1 && app->branches[0].name == "public" && app->branches[0].build_id == 42 &&
        !app->branches[0].pwd_required && app->branches[0].description.empty());

  const DepotInfo& d101 = app->depots[0];
  CHECK(d101.name == "Game Content");
  CHECK(d101.os_list == "windows");
  CHECK(d101.manifest_gid == 123U);
  CHECK(d101.size == 1000 && d101.download_size == 400);
  CHECK(!d101.is_dlc && !d101.dlc_app_id && !d101.shared_install);
  CHECK(app->depots[1].name == "depot 102");
  CHECK(app->depots[2].language == "german");
  CHECK(app->depots[3].shared_install);
  CHECK(app->depots[4].is_dlc && app->depots[4].dlc_app_id == 999U);
  CHECK(app->depots[5].manifest_gid == 777U);  // old format
  CHECK(app->depots[5].size == 0);

  CHECK((LaunchIds(app->launches) == Strings{"0", "1", "2", "3", "10"}));
  const AppLaunch& l0 = app->launches[0];
  CHECK(l0.executable == "Game.exe");
  CHECK(l0.arguments == "-a \"b c\"");
  CHECK(l0.working_directory == "bin");
  CHECK(l0.type == "default");
  CHECK(l0.os_list == "windows" && l0.os_arch == "64");
  CHECK(l0.description == std::string("Play"));
  CHECK(!l0.beta_key && !l0.required_dlc);
  CHECK(app->launches[2].beta_key == std::string("beta"));
  CHECK(app->launches[3].required_dlc == 999U);
}

void TestParseDefaultsAndFailures() {
  const auto bare = ParseAppInfo(7, "\"appinfo\" { \"appid\" \"7\" }");
  CHECK(bare);
  CHECK(bare->name == "app_7" && bare->type == "?");
  CHECK(bare->depots.empty() && bare->launches.empty());
  CHECK(!ParseAppInfo(7, "\"other\" { }"));
  CHECK(!ParseAppInfo(7, "\"appinfo\" {"));
  CHECK(!ParseAppInfo(7, ""));
  const auto nested = ParseAppInfo(
      7, "\"appinfo\" { \"common\" { \"extended\" { \"listofdlc\" \"5\" } } }");
  CHECK(nested && nested->dlc_app_ids == U32s{5});
}

// A DLC names its game (Iceborne, past Monster Hunter: World's 64-entry listofdlc): extended/dlcforappid,
// common/extended's, whatever the type says; else a DLC's common/parent.
void TestDlcForApp() {
  const auto extended = ParseAppInfo(1118010,
      "\"appinfo\" { \"common\" { \"type\" \"DLC\" \"parent\" \"9\" } \"extended\" { \"dlcforappid\" \"582010\" } }");
  CHECK(extended && extended->dlc_for_app_id == 582010);
  const auto nested = ParseAppInfo(
      8, "\"appinfo\" { \"common\" { \"type\" \"dlc\" \"extended\" { \"dlcforappid\" \"7\" } } }");
  CHECK(nested && nested->dlc_for_app_id == 7);
  const auto parent = ParseAppInfo(
      8, "\"appinfo\" { \"common\" { \"type\" \"DLC\" \"parent\" \"7\" } \"extended\" { \"dlcforappid\" \"0\" } }");
  CHECK(parent && parent->dlc_for_app_id == 7);
  const auto game = ParseAppInfo(8, "\"appinfo\" { \"common\" { \"type\" \"Game\" \"parent\" \"7\" } }");
  CHECK(game && game->dlc_for_app_id == 0);
  const auto own = ParseAppInfo(8, "\"appinfo\" { \"common\" { \"type\" \"DLC\" \"parent\" \"8\" } }");
  CHECK(own && own->dlc_for_app_id == 0);
  // A hidden DLC whose app info carries no common section still names its game.
  const auto hidden = ParseAppInfo(8, "\"appinfo\" { \"extended\" { \"dlcforappid\" \"7\" } }");
  CHECK(hidden && hidden->dlc_for_app_id == 7);
}

void TestSelect() {
  const auto app = ParseAppInfo(kApp, Buffer());
  CHECK(app);
  std::vector<DepotInfo> selected;
  std::string reason;
  CHECK(Select(*app, {kApp}, std::nullopt, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 106}));
  CHECK(Select(*app, {kApp, 999}, std::nullopt, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 105, 106}));
  CHECK(Select(*app, {kApp, 999}, std::set<std::uint32_t>{101}, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{101}));
  CHECK(!Select(*app, {999}, std::nullopt, "english", &selected, &reason));
  CHECK(reason.find("does not own") != std::string::npos);

  // Licenses that grant only the German depot install the game in German.
  CHECK(Select(*app, {kApp}, std::set<std::uint32_t>{102, 103, 104}, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{103}));
  CHECK(!Select(*app, {kApp}, std::set<std::uint32_t>{102, 104}, "english", &selected, &reason));
  CHECK(reason.find("no downloadable") != std::string::npos);

  AppInfo empty_manifest = *app;
  for (DepotInfo& d : empty_manifest.depots) d.manifest_gid = 0;
  CHECK(!Select(empty_manifest, {kApp, 999}, std::nullopt, "english", &selected, &reason));
  CHECK(reason.find("public branch") != std::string::npos);

  // A depot listed twice is installed once; two manifests for one depot are not installed at all.
  AppInfo duplicate = *app;
  duplicate.depots.push_back(duplicate.depots[0]);
  CHECK(Select(duplicate, {kApp}, std::nullopt, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 106}));
  duplicate.depots.back().manifest_gid = 124;
  CHECK(!Select(duplicate, {kApp}, std::nullopt, "english", &selected, &reason));
  CHECK(reason.find("conflicting") != std::string::npos);

  // depot_from_app grants access even when the account's depot list omits it.
  AppInfo from_app = *app;
  from_app.depots[0].depot_from_app = 5;
  CHECK(Select(from_app, {kApp}, std::set<std::uint32_t>{106}, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 106}));

  AppInfo architectures;
  architectures.app_id = kApp;
  DepotInfo win64;
  win64.id = 201;
  win64.os_list = "windows";
  win64.os_arch = "64";
  win64.manifest_gid = 201;
  DepotInfo win32 = win64;
  win32.id = 202;
  win32.os_arch = "32";
  DepotInfo shared = win64;
  shared.id = 203;
  shared.os_arch.clear();
  architectures.depots = {win32, shared, win64};
  CHECK(Select(architectures, {kApp}, std::nullopt, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{203, 201}));  // listing order: the depot mounting order

  architectures.depots.erase(architectures.depots.begin() + 2);
  CHECK(Select(architectures, {kApp}, std::nullopt, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{202, 203}));

  architectures.depots.push_back(win64);
  architectures.depots.back().manifest_gid = 0;
  CHECK(Select(architectures, {kApp}, std::nullopt, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{202, 203}));
}

// The content language picks the localised depots to install beside the language-neutral ones.
void TestDepotLanguage() {
  const auto app = ParseAppInfo(kApp, Buffer());
  CHECK(app);
  std::vector<DepotInfo> selected;
  std::string reason;

  // 101 and 106 carry no language and belong to every one; 103 is the German depot.
  CHECK(Select(*app, {kApp}, std::nullopt, "german", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 103, 106}));
  CHECK(Select(*app, {kApp}, std::nullopt, "GERMAN", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 103, 106}));

  // The game has no Russian depot, so it is installed in English rather than without its
  // localised content: asking for a language a game does not carry never installs less.
  CHECK(Select(*app, {kApp}, std::nullopt, "russian", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 106}));
  // An empty language is English, which is what Playden installed before it could be chosen.
  CHECK(Select(*app, {kApp}, std::nullopt, "", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 106}));

  // A language depot the licenses do not grant is left out, like any other.
  CHECK(Select(*app, {kApp}, std::set<std::uint32_t>{101, 103}, "german", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 103}));
  CHECK(Select(*app, {kApp}, std::set<std::uint32_t>{101}, "german", &selected, &reason));
  CHECK((Ids(selected) == U32s{101}));

  CHECK(!Select(*app, {kApp}, std::set<std::uint32_t>{102, 104}, "german", &selected, &reason));
  CHECK(reason.find("no downloadable") != std::string::npos);

  // The effective language and the ones the game carries: neutral content is its English.
  std::string effective;
  std::vector<std::string> languages;
  CHECK(Select(*app, {kApp}, std::nullopt, "russian", &selected, &reason, &effective, &languages));
  CHECK(effective == "english" && (languages == Strings{"english", "german"}));
  CHECK(Select(*app, {kApp}, std::nullopt, "German", &selected, &reason, &effective, &languages));
  CHECK(effective == "german");

  // A game whose only Windows content is localised installs that content.
  AppInfo localised = *app;
  for (DepotInfo& depot : localised.depots)
    if (depot.id == 101) depot.language = "german";
  CHECK(Select(localised, {kApp}, std::nullopt, "german", &selected, &reason));
  CHECK((Ids(selected) == U32s{101, 103, 106}));
  CHECK(Select(localised, {kApp}, std::nullopt, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{106}));

  // A game with no neutral content installs the first language it lists when it has neither the
  // requested one nor English.
  AppInfo only_localised;
  only_localised.app_id = kApp;
  DepotInfo french;
  french.id = 301;
  french.os_list = "windows";
  french.language = "french";
  french.manifest_gid = 1;
  DepotInfo italian = french;
  italian.id = 302;
  italian.language = "italian";
  only_localised.depots = {french, italian};
  CHECK(Select(only_localised, {kApp}, std::nullopt, "german", &selected, &reason, &effective, &languages));
  CHECK((Ids(selected) == U32s{301}) && effective == "french" && (languages == Strings{"french", "italian"}));
  CHECK(Select(only_localised, {kApp}, std::nullopt, "italian", &selected, &reason, &effective));
  CHECK((Ids(selected) == U32s{302}) && effective == "italian");
  DepotInfo english = french;
  english.id = 303;
  english.language = "english";
  only_localised.depots.push_back(english);
  CHECK(Select(only_localised, {kApp}, std::nullopt, "german", &selected, &reason, &effective));
  CHECK((Ids(selected) == U32s{303}) && effective == "english");

  // A neutral-only game is in whatever language was asked for; there is nothing to choose.
  AppInfo neutral;
  neutral.app_id = kApp;
  DepotInfo content = french;
  content.language.clear();
  neutral.depots = {content};
  CHECK(Select(neutral, {kApp}, std::nullopt, "japanese", &selected, &reason, &effective, &languages));
  CHECK((Ids(selected) == U32s{301}) && effective == "japanese" && languages.empty());

  // A language only another platform, the licenses or a DLC carries is not the game's: it stays
  // in English rather than taking the first language found.
  AppInfo elsewhere = neutral;
  DepotInfo mac_french = french;
  mac_french.id = 310;
  mac_french.os_list = "macos";
  DepotInfo unowned_italian = italian;
  unowned_italian.id = 311;
  DepotInfo dlc_german = french;
  dlc_german.id = 312;
  dlc_german.language = "german";
  dlc_german.dlc_app_id = 999;
  dlc_german.is_dlc = true;
  elsewhere.depots = {content, mac_french, unowned_italian, dlc_german};
  CHECK(Select(elsewhere, {kApp, 999}, std::set<std::uint32_t>{301, 310, 312}, "french", &selected, &reason,
                     &effective, &languages));
  // The DLC's only depot is kept whatever its language.
  CHECK((Ids(selected) == U32s{301, 312}) && effective == "french" && languages.empty());

  // A DLC with several language depots resolves from the requested language, not the game's.
  DepotInfo dlc_english = dlc_german;
  dlc_english.id = 313;
  dlc_english.language = "english";
  DepotInfo dlc_neutral = dlc_german;
  dlc_neutral.id = 314;
  dlc_neutral.language.clear();
  elsewhere.depots = {content, dlc_german, dlc_english, dlc_neutral};
  CHECK(Select(elsewhere, {kApp, 999}, std::nullopt, "german", &selected, &reason, &effective));
  CHECK((Ids(selected) == U32s{301, 312, 314}) && effective == "german");
  CHECK(Select(elsewhere, {kApp, 999}, std::nullopt, "polish", &selected, &reason, &effective));
  CHECK((Ids(selected) == U32s{301, 313, 314}) && effective == "polish");
}

// A partial grant must not install as if complete (issue #58): Team Fortress 2's content depot has
// no oslist or language and comes from a license the account's other one lacks.
void TestMissingBaseDepots() {
  AppInfo app;
  app.app_id = 440;
  DepotInfo content;
  content.id = 441;
  content.manifest_gid = 1;
  content.size = 31'000'000'000ull;
  DepotInfo binaries = content;
  binaries.id = 232251;
  binaries.os_list = "windows";
  binaries.size = 584'000'000ull;
  DepotInfo extra = content;
  extra.id = 450;
  extra.size = 100'000'000ull;
  app.depots = {content, binaries, extra};
  std::vector<DepotInfo> selected;
  std::string reason;

  const std::set<std::uint32_t> partial{232251};
  CHECK(Select(app, {440}, partial, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{232251}));
  CHECK((MissingBaseDepots(app, partial, selected) == U32s{441, 450}));

  const std::set<std::uint32_t> full{441, 232251};
  CHECK(Select(app, {440}, full, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{441, 232251}));
  // An unowned depot smaller than the game is an extra, not the game.
  CHECK(MissingBaseDepots(app, full, selected).empty());
  // Unknown licenses, or appinfo without sizes, never block an install.
  CHECK(MissingBaseDepots(app, std::nullopt, selected).empty());
  AppInfo sizeless = app;
  for (DepotInfo& depot : sizeless.depots) depot.size = 0;
  CHECK(Select(sizeless, {440}, partial, "english", &selected, &reason));
  CHECK(MissingBaseDepots(sizeless, partial, selected).empty());

  // Marvel Rivals: the free license grants one content depot; a same-size copy and a third content
  // depot belong to other licenses. Together they outweigh the granted one, which is still the game.
  AppInfo rivals;
  rivals.app_id = 2767030;
  DepotInfo granted = content;
  granted.id = 2767031;
  granted.size = 74'083'193'346ull;
  DepotInfo copy = granted;
  copy.id = 2767032;
  DepotInfo other = granted;
  other.id = 2767033;
  other.size = 20'311'069'758ull;
  rivals.depots = {granted, copy, other};
  const std::set<std::uint32_t> free_license{2767031};
  CHECK(Select(rivals, {2767030}, free_license, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{2767031}));
  CHECK(MissingBaseDepots(rivals, free_license, selected).empty());

  // Counter-Strike: Source: a license granting the Windows binaries and the 51 KB base depot 209, but not the
  // 4.5 GB content depot 241, is missing the game. The tiny depot is not a copy of the content.
  AppInfo source;
  source.app_id = 240;
  DepotInfo tiny = content;
  tiny.id = 209;
  tiny.size = 51'775;
  DepotInfo source_content = content;
  source_content.id = 241;
  source_content.size = 4'566'652'976ull;
  DepotInfo source_base = content;
  source_base.id = 240;
  source_base.size = 825'745;
  DepotInfo source_binaries = binaries;
  source_binaries.id = 232331;
  source_binaries.size = 321'393'906ull;
  source.depots = {tiny, source_binaries, source_base, source_content};
  const std::set<std::uint32_t> binaries_only{209, 232331};
  CHECK(Select(source, {240}, binaries_only, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{209, 232331}));
  CHECK((MissingBaseDepots(source, binaries_only, selected) == U32s{240, 241}));
  const std::set<std::uint32_t> whole{209, 232331, 240, 241};
  CHECK(Select(source, {240}, whole, "english", &selected, &reason));
  CHECK(MissingBaseDepots(source, whole, selected).empty());

  // DLC in the selection does not stand in for the game's missing content.
  AppInfo with_dlc = app;
  DepotInfo dlc_depot = binaries;
  dlc_depot.id = 460;
  dlc_depot.dlc_app_id = 459;
  dlc_depot.is_dlc = true;
  dlc_depot.size = 40'000'000'000ull;
  with_dlc.depots.push_back(dlc_depot);
  const std::set<std::uint32_t> partial_with_dlc{232251, 460};
  CHECK(Select(with_dlc, {440, 459}, partial_with_dlc, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{232251, 460}));
  CHECK((MissingBaseDepots(with_dlc, partial_with_dlc, selected) == U32s{441, 450}));

  // Dragon Ball Xenoverse 2: a license granting the 40 GB base content depot 454651 holds the game
  // even when an unowned 95 GB alternate base depot 454654 is more than twice its size.
  AppInfo xenoverse;
  xenoverse.app_id = 454650;
  DepotInfo xv_owned = content;
  xv_owned.id = 454651;
  xv_owned.size = 39'955'052'870ull;
  DepotInfo xv_unowned = content;
  xv_unowned.id = 454654;
  xv_unowned.size = 94'854'910'710ull;
  xenoverse.depots = {xv_owned, xv_unowned};
  const std::set<std::uint32_t> xv_license{454651};
  CHECK(Select(xenoverse, {454650}, xv_license, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{454651}));
  CHECK(MissingBaseDepots(xenoverse, xv_license, selected).empty());

  // Counter-case: binaries plus a smaller extra base depot (100 MB vs 584 MB binaries) without
  // the 31 GB main content depot must still report the missing content depot.
  const std::set<std::uint32_t> binaries_and_extra{232251, 450};
  CHECK(Select(app, {440}, binaries_and_extra, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{232251, 450}));
  CHECK((MissingBaseDepots(app, binaries_and_extra, selected) == U32s{441}));

  // A license granting only a small base depot, with nothing else to weigh it against, is still
  // missing the game: neither TF2's 100 MB depot 450 nor CS:S's 51 KB depot 209 stands in for it.
  const std::set<std::uint32_t> extra_only{450};
  CHECK(Select(app, {440}, extra_only, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{450}));
  CHECK((MissingBaseDepots(app, extra_only, selected) == U32s{441}));
  const std::set<std::uint32_t> stub_only{209};
  CHECK(Select(source, {240}, stub_only, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{209}));
  CHECK((MissingBaseDepots(source, stub_only, selected) == U32s{240, 241}));
  // An extra depot larger than the binaries is still far short of the content depot.
  AppInfo larger_extra = app;
  for (DepotInfo& depot : larger_extra.depots)
    if (depot.id == 450) depot.size = 700'000'000ull;
  CHECK(Select(larger_extra, {440}, binaries_and_extra, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{232251, 450}));
  CHECK((MissingBaseDepots(larger_extra, binaries_and_extra, selected) == U32s{441}));

  // Granted content split over two base depots counts together: each is under half the missing
  // alternate, but together they are a quarter of it and as large as the binaries.
  AppInfo split;
  split.app_id = 500;
  DepotInfo split_a = content;
  split_a.id = 501;
  split_a.size = 15'000'000'000ull;
  DepotInfo split_b = split_a;
  split_b.id = 502;
  DepotInfo split_binaries = binaries;
  split_binaries.id = 503;
  split_binaries.size = 30'000'000'000ull;
  DepotInfo split_alternate = content;
  split_alternate.id = 504;
  split_alternate.size = 120'000'000'000ull;
  split.depots = {split_a, split_b, split_binaries, split_alternate};
  const std::set<std::uint32_t> split_license{501, 502, 503};
  CHECK(Select(split, {500}, split_license, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{501, 502, 503}));
  CHECK(MissingBaseDepots(split, split_license, selected).empty());
}

// 140 (issue #1452): the license grants the Windows, macOS and Linux depots, and Steam lists the soundtrack's depot
// 662290 under the game with no oslist and no DLC mark, larger than the game. Its own app says what it is.
void TestSoundtrackDepot() {
  const auto game = ParseAppInfo(242820, R"("appinfo" { "common" { "name" "140" "type" "Game" } "depots" {
    "242822" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "7957190820807887385" "size" "87429644" } } }
    "242823" { "config" { "oslist" "macos" } "manifests" { "public" { "gid" "7657556678256796626" "size" "100216980" } } }
    "242824" { "config" { "oslist" "linux" } "manifests" { "public" { "gid" "7291867874929495131" "size" "124871641" } } }
    "662290" { "manifests" { "public" { "gid" "2796270282193369964" "size" "553282508" } } }
  } })");
  CHECK(game && game->soundtrack_of_app_id == 0);
  const std::set<std::uint32_t> license{242822, 242823, 242824};
  std::vector<DepotInfo> selected;
  std::string reason;
  CHECK(Select(*game, {242820}, license, "english", &selected, &reason));
  CHECK((Ids(selected) == U32s{242822}));
  const auto described = [](std::uint32_t id, const std::string& type, const std::string& parent) {
    const auto parsed = ParseAppInfo(id, "\"appinfo\" { \"common\" { \"name\" \"140 Soundtrack\" \"type\" \"" + type +
                                             "\" \"parent\" \"" + parent + "\" } }");
    CHECK(parsed);
    return *parsed;
  };
  const auto missing = [&](const std::vector<AppInfo>& depot_apps) {
    return MissingBaseDepots(*game, license, selected, SoundtrackDepots(*game, depot_apps));
  };
  CHECK((SoundtrackDepots(*game, {described(662290, "Music", "242820")}) == std::set<std::uint32_t>{662290}));
  CHECK(missing({described(662290, "Music", "242820")}).empty());
  // Anything less than this game's own soundtrack is still missing content: no such app, another game's soundtrack,
  // another kind of app, or a soundtrack with another ID.
  CHECK((missing({}) == U32s{662290}));
  CHECK((missing({described(662290, "Music", "400")}) == U32s{662290}));
  CHECK((missing({described(662290, "Music", "")}) == U32s{662290}));
  CHECK((missing({described(662290, "Game", "242820")}) == U32s{662290}));
  CHECK((missing({described(662291, "Music", "242820")}) == U32s{662290}));
  // A soundtrack does not excuse content that is missing beside it.
  AppInfo partial = *game;
  DepotInfo content = partial.depots.back();
  content.id = 242821;
  partial.depots.push_back(content);
  CHECK((MissingBaseDepots(partial, license, selected, SoundtrackDepots(partial, {described(662290, "Music", "242820")})) ==
         U32s{242821}));
}

std::string g_fixtures;

AppInfo Fixture(std::uint32_t id, const char* name) {
  const std::string path = g_fixtures + "/" + name;
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    std::fprintf(stderr, "cannot open %s\n", path.c_str());
    std::exit(1);
  }
  std::string text;
  char chunk[4096];
  for (std::size_t got; (got = std::fread(chunk, 1, sizeof(chunk), file)) > 0;) text.append(chunk, got);
  std::fclose(file);
  const auto app = ParseAppInfo(id, text);
  if (!app) {
    std::fprintf(stderr, "cannot parse %s\n", path.c_str());
    std::exit(1);
  }
  return *app;
}

// Every left-out depot says why, and the parser records who lists and owns each depot.
void TestRejectionReasons() {
  const auto app = ParseAppInfo(kApp, Buffer());
  CHECK(app);
  CHECK(app->depots[0].source_app == kApp && app->depots[0].owner_app == kApp);
  CHECK(app->depots[4].source_app == kApp && app->depots[4].owner_app == 999);
  SelectionResult result;
  CHECK(SelectDepots(*app, {}, {kApp}, std::set<std::uint32_t>{101, 102, 103, 104, 105}, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{101}));
  CHECK(RejectedAs(result, 102) == "os" && RejectedAs(result, 103) == "language" && RejectedAs(result, 104) == "shared" &&
        RejectedAs(result, 105) == "dlc" && RejectedAs(result, 106) == "licence");
  CHECK(result.depots[0].source_app == kApp && result.depots[0].owner_app == kApp);

  // A branch the depots list no manifest for has nothing to install.
  DepotSelection beta;
  beta.branch = "beta";
  CHECK(!SelectDepots(*app, {}, {kApp}, std::nullopt, beta, &result));
  CHECK(RejectedAs(result, 101) == "branch" && result.reason.find("beta branch") != std::string::npos);

  const AppInfo factorio = Fixture(427520, "factorio.vdf");
  CHECK(SelectDepots(factorio, {}, {427520}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{427521}));
  CHECK(RejectedAs(result, 427522) == "arch" && RejectedAs(result, 427523) == "os" && RejectedAs(result, 427524) == "os" &&
        RejectedAs(result, 645391) == "dlc" && RejectedAs(result, 645392) == "os");
  CHECK(result.languages.empty() && result.effective_language == "english");
  // Owning Space Age adds its Windows depot, which the game lists itself.
  CHECK(SelectDepots(factorio, {}, {427520, 645390}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{427521, 645391}));
  CHECK(result.depots[1].owner_app == 645390 && result.depots[1].source_app == 427520);
}

// Magicraft lists a Steam China build with no oslist beside its global Windows depot. Only the global one
// installs: the China files would land over it.
void TestSteamChinaDepot() {
  const AppInfo magicraft = Fixture(2103140, "magicraft.vdf");
  SelectionResult result;
  CHECK(SelectDepots(magicraft, {}, {2103140}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{2103141}));
  CHECK(RejectedAs(result, 2103142) == "os" && RejectedAs(result, 2103143) == "os" &&
        RejectedAs(result, 2103144) == "realm");
  // The China depot is no base content an account could be missing.
  CHECK(MissingBaseDepots(magicraft, std::set<std::uint32_t>{2103141}, {}).empty());
  CHECK(RealmIsGlobal("") && RealmIsGlobal("steamglobal") && RealmIsGlobal("SteamChina, steamglobal"));
  CHECK(!RealmIsGlobal("steamchina") && !RealmIsGlobal("steamglobalx"));
}

// Portal ships its English as neutral content beside a Russian voice depot.
void TestPortalLanguages() {
  const AppInfo portal = Fixture(400, "portal.vdf");
  SelectionResult result;
  DepotSelection selection;
  selection.language = "french";
  CHECK(SelectDepots(portal, {}, {400}, std::nullopt, selection, &result));
  CHECK((Ids(result.depots) == U32s{401, 403}) && result.effective_language == "english" &&
        (result.languages == Strings{"english", "russian"}) && RejectedAs(result, 402) == "language");
  selection.language = "russian";
  CHECK(SelectDepots(portal, {}, {400}, std::nullopt, selection, &result));
  CHECK((Ids(result.depots) == U32s{401, 402, 403}) && result.effective_language == "russian");

  // Each version carries the size of an install in every language it has, for an install sheet that changes it.
  const auto offers = OfferedBranches(portal, {}, {400}, std::nullopt, "english");
  CHECK(!offers.empty() && offers[0].languages.size() == 2);
  CHECK(offers[0].languages[0].language == "english" && offers[0].languages[0].install_bytes == offers[0].install_bytes &&
        offers[0].install_bytes == 3474712839ull + 37282372ull);
  CHECK(offers[0].languages[1].language == "russian" &&
        offers[0].languages[1].install_bytes == 3474712839ull + 191883542ull + 37282372ull &&
        offers[0].languages[1].download_bytes == 2081548640ull + 115906656ull + 16217568ull);
}

// DLC apps that list their own depots: they follow the game's in listofdlc order, each DLC resolves
// its own language and architecture, and a copy of the game's depot is installed once.
void TestDlcAppDepots() {
  const AppInfo base = Fixture(5000, "dlc-base-5000.vdf");
  const std::vector<AppInfo> dlc = {Fixture(5001, "dlc-app-5001.vdf"), Fixture(5002, "dlc-app-5002.vdf")};
  SelectionResult result;
  DepotSelection german;
  german.language = "german";
  CHECK(SelectDepots(base, dlc, {5000, 5001, 5002}, std::nullopt, german, &result));
  CHECK((Ids(result.depots) == U32s{5001, 5003, 5021, 5023, 5011}));
  CHECK(result.effective_language == "german" && result.languages.empty());
  CHECK(RejectedAs(result, 5022) == "language" && RejectedAs(result, 5012) == "arch");
  const auto copy = std::find_if(result.rejected.begin(), result.rejected.end(),
                                 [](const SelectionResult::Rejected& rejected) { return rejected.id == 5001; });
  CHECK(copy != result.rejected.end() && copy->reason == "duplicate" && copy->source_app == 5002);
  const auto owner = [&result](std::uint32_t id) {
    for (const auto& depot : result.depots)
      if (depot.id == id) return std::make_pair(depot.source_app, depot.owner_app);
    return std::make_pair(0u, 0u);
  };
  CHECK(owner(5001) == std::make_pair(5000u, 5000u) && owner(5003) == std::make_pair(5000u, 5001u) &&
        owner(5021) == std::make_pair(5002u, 5002u) && owner(5011) == std::make_pair(5001u, 5001u));

  // A language no DLC depot carries falls back to English for that DLC.
  DepotSelection polish;
  polish.language = "polish";
  CHECK(SelectDepots(base, dlc, {5000, 5001, 5002}, std::nullopt, polish, &result));
  CHECK((Ids(result.depots) == U32s{5001, 5003, 5022, 5023, 5011}) && result.effective_language == "polish");

  // DLC the account does not own stays out, wherever it is listed.
  CHECK(SelectDepots(base, dlc, {5000, 5002}, std::nullopt, german, &result));
  CHECK((Ids(result.depots) == U32s{5001, 5021, 5023}));
  CHECK(RejectedAs(result, 5003) == "dlc" && RejectedAs(result, 5011) == "dlc" && RejectedAs(result, 5012) == "dlc");

  // The licenses decide for DLC depots too.
  CHECK(SelectDepots(base, dlc, {5000, 5001, 5002}, std::set<std::uint32_t>{5001, 5011, 5023}, german, &result));
  CHECK((Ids(result.depots) == U32s{5001, 5023, 5011}));
  CHECK(RejectedAs(result, 5003) == "licence" && RejectedAs(result, 5021) == "licence");

  // A DLC app's copy of the game's depot names another manifest (Chicory's art book, #1042): the game's listing is
  // kept, and the copy stays out.
  std::vector<AppInfo> conflicting = dlc;
  conflicting[1].depots[0].manifest_gid = 99;
  CHECK(SelectDepots(base, conflicting, {5000, 5001, 5002}, std::nullopt, german, &result));
  CHECK((Ids(result.depots) == U32s{5001, 5003, 5021, 5023, 5011}));
  CHECK(result.depots[0].manifest_gid == base.depots[0].manifest_gid && result.depots[0].manifest_gid != 99u &&
        result.depots[0].source_app == 5000 && result.depots[0].owner_app == 5000);
  const auto stale = std::find_if(result.rejected.begin(), result.rejected.end(),
                                  [](const SelectionResult::Rejected& rejected) { return rejected.id == 5001; });
  CHECK(stale != result.rejected.end() && stale->reason == "duplicate" && stale->source_app == 5002);

  // The game's listing has no manifest on the branch, a DLC app's copy has: that copy is installed, asked
  // for under the DLC app, in the game's place and still the game's content.
  AppInfo unlisted = base;
  unlisted.depots[0].manifest_gid.reset();
  CHECK(SelectDepots(unlisted, dlc, {5000, 5001, 5002}, std::nullopt, german, &result));
  CHECK((Ids(result.depots) == U32s{5001, 5003, 5021, 5023, 5011}));
  CHECK(result.depots[0].source_app == 5002 && result.depots[0].owner_app == 5000 && result.depots[0].manifest_gid == 51u);
  CHECK(RejectedAs(result, 5001) == "duplicate");
  const auto dropped = std::find_if(result.rejected.begin(), result.rejected.end(),
                                    [](const SelectionResult::Rejected& rejected) { return rejected.id == 5001; });
  CHECK(dropped != result.rejected.end() && dropped->source_app == 5000);
  // Two DLC apps name different manifests and the game none: nothing says which one Steam installs. The reason
  // names the depot, for the log.
  conflicting = dlc;
  conflicting[0].depots.push_back(dlc[1].depots[0]);
  conflicting[0].depots.back().manifest_gid = 99;
  CHECK(!SelectDepots(unlisted, conflicting, {5000, 5001, 5002}, std::nullopt, german, &result));
  CHECK(result.reason.find("conflicting") != std::string::npos && result.reason.find("5001") != std::string::npos);
  CHECK(result.reason.find("apps 5002 and 5001") != std::string::npos);
  // One app listing a depot twice with two manifests: conflicting, the game's own too.
  AppInfo twice = base;
  twice.depots.push_back(base.depots[0]);
  twice.depots.back().manifest_gid = 99;
  CHECK(!SelectDepots(twice, dlc, {5000, 5001, 5002}, std::nullopt, german, &result));
  CHECK(result.reason.find("apps 5000 and 5000") != std::string::npos);
}

// DLC alone is no version of the game (an update to it would delete the game); content the game takes
// from another app (depotfromapp) is the game's own.
void TestSelectionNeedsTheGamesContent() {
  const AppInfo base = Fixture(5000, "dlc-base-5000.vdf");
  SelectionResult result;
  CHECK(!SelectDepots(base, {}, {5000, 5001}, std::set<std::uint32_t>{5003}, DepotSelection{}, &result));
  CHECK(result.reason == "This version has no content of the game itself.");
  CHECK((Ids(result.depots) == U32s{5003}));
  AppInfo borrowed = base;
  borrowed.depots[0].depot_from_app = 4999;
  CHECK(SelectDepots(borrowed, {}, {5000, 5001}, std::set<std::uint32_t>{5003}, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{5001, 5003}) && result.depots[0].owner_app == 5000);
  // A branch that carries only the DLC's depot is not offered.
  AppInfo dlc_branch = base;
  dlc_branch.branches.push_back({"dlconly", 9, "", 1, false});
  dlc_branch.depots[1].branches["dlconly"] = BranchManifest{77, 5, 5, false};
  DepotSelection only;
  only.branch = "dlconly";
  CHECK(!SelectDepots(dlc_branch, {}, {5000, 5001}, std::nullopt, only, &result));
  CHECK(result.reason == "This version has no content of the game itself.");
  CHECK(OfferedBranches(dlc_branch, {}, {5000, 5001}, std::nullopt, "english").size() == 1);
}

// A DLC app's own depot never stands in for the game's content the licenses leave out (issue #58):
// one with no oslist and as big as the game still leaves the install refused.
void TestDlcAppDepotDoesNotHideMissingContent() {
  const AppInfo base = Fixture(6000, "free-dlc-base-6000.vdf");
  AppInfo expansion = Fixture(6001, "free-dlc-app-6001.vdf");
  expansion.depots[0].os_list.clear();
  expansion.depots[0].size = 1000;
  const std::set<std::uint32_t> licensed{6011};
  SelectionResult result;
  CHECK(!SelectDepots(base, {expansion}, {6000, 6001}, licensed, {}, &result));
  CHECK(result.reason == "This version has no content of the game itself.");
  CHECK((Ids(result.depots) == U32s{6011}) && RejectedAs(result, 6000) == "licence");
  CHECK((MissingBaseDepots(base, licensed, result.depots) == U32s{6000}));
}

void TestEligibleLaunches() {
  const auto app = ParseAppInfo(kApp, Buffer());
  CHECK(app);
  std::vector<AppLaunch> launches;
  std::string reason;
  CHECK(EligibleLaunches(*app, {kApp}, "public", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"0", "10"}));
  // With the DLC its entry joins, after the others: Play's default doesn't change.
  CHECK(EligibleLaunches(*app, {kApp, 999}, "public", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"0", "10", "3"}));

  AppInfo none = *app;
  none.launches.resize(2);  // "0" is not first any more; keep only "3" and "10"-less set
  none.launches.clear();
  CHECK(!EligibleLaunches(none, {kApp}, "", &launches, &reason));
  CHECK(reason.find("launch configuration") != std::string::npos);

  AppInfo reordered = *app;
  reordered.launches[0].type = "";
  reordered.launches[3].type = "Default";
  // An entry that needs a DLC stays a choice, even marked as the default...
  CHECK(EligibleLaunches(reordered, {kApp, 999}, "", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"0", "10", "3"}));
  // ...and without that, "3" sorts first despite its id.
  reordered.launches[3].required_dlc.reset();
  CHECK(EligibleLaunches(reordered, {kApp, 999}, "", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"3", "0", "10"}));

  // A level editor or dedicated server entry is not the game.
  AppInfo with_editor = *app;
  with_editor.launches[3].type = "editor";
  CHECK(EligibleLaunches(with_editor, {kApp, 999}, "", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"0", "10"}));
  with_editor.launches[0].type = "Server";
  CHECK(EligibleLaunches(with_editor, {kApp, 999}, "", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"10"}));

  // An untyped dedicated server or relay is left out while the game is listed too (#318), never when it's all there is.
  for (const char* name : {"hlds.exe", "HLTV.EXE", "bin\\srcds_win64.exe", "DedicatedServer.exe", "Game_Server.exe",
                           "MyGameServer.exe", "HLServer.exe", "server.exe"})
    CHECK(IsDedicatedServerProgram(name));
  for (const char* name : {"cof.exe", "hl.exe", "Observer.exe", "hl2.exe", "Serverless Quest.exe", "", ".exe"})
    CHECK(!IsDedicatedServerProgram(name));
  AppInfo servers = *app;
  servers.launches[0].executable = "hlds.exe";
  servers.launches[1].executable = "hltv.exe";
  servers.launches[3].description = "Start a Dedicated Server";
  CHECK(EligibleLaunches(servers, {kApp, 999}, "", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"10"}));
  servers.launches.resize(1);
  CHECK(EligibleLaunches(servers, {kApp}, "", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"0"}) && launches[0].executable == "hlds.exe");

  // Steam's betakey is a comma list of branches.
  AppInfo listed = *app;
  listed.launches[2].beta_key = "build_debug, Public ,latest\t";
  bool any_branch = true;
  CHECK(EligibleLaunches(listed, {kApp}, "", &launches, &reason, &any_branch));
  CHECK((LaunchIds(launches) == Strings{"0", "2", "10"}) && !any_branch);
  listed.launches[2].beta_key = "default, valve_review";
  CHECK(EligibleLaunches(listed, {kApp}, "", &launches, &reason));
  CHECK((LaunchIds(launches) == Strings{"0", "2", "10"}));
  CHECK(!BetaKeyMatchesPublic("publicbeta") && !BetaKeyMatchesPublic("debug") && BetaKeyMatchesPublic(" "));

  // Options only for other branches (GUILTY GEAR -STRIVE-: "debug"; RuneScape: Dragonwilds):
  // every branch's options, still without DLC the account lacks.
  AppInfo branches = *app;
  for (auto& launch : branches.launches) launch.beta_key = "debug";
  CHECK(EligibleLaunches(branches, {kApp}, "", &launches, &reason, &any_branch));
  CHECK((LaunchIds(launches) == Strings{"0", "2", "10"}) && any_branch);
  CHECK(EligibleLaunches(branches, {kApp, 999}, "", &launches, &reason, &any_branch));
  CHECK((LaunchIds(launches) == Strings{"0", "2", "10", "3"}) && any_branch);
  // The DLC's option on this branch doesn't hide the game's on another: the game's still come first.
  for (auto& launch : branches.launches)
    if (launch.required_dlc) launch.beta_key.reset();
  CHECK(EligibleLaunches(branches, {kApp, 999}, "", &launches, &reason, &any_branch));
  CHECK((LaunchIds(launches) == Strings{"0", "2", "10", "3"}) && any_branch);
  // Only a DLC's option exists: that is no other-branch fallback.
  AppInfo only_dlc = branches;
  only_dlc.launches.erase(std::remove_if(only_dlc.launches.begin(), only_dlc.launches.end(),
                                         [](const AppLaunch& launch) { return !launch.required_dlc; }),
                          only_dlc.launches.end());
  CHECK(EligibleLaunches(only_dlc, {kApp, 999}, "", &launches, &reason, &any_branch));
  CHECK((LaunchIds(launches) == Strings{"3"}) && !any_branch);
}

// Steam's VR launch options (types vr, othervr and openxr) are left out while a flat one is listed (#1497), never when
// they're all there is. The lists are Steam's own, without the entries for other systems.
void TestVrLaunches() {
  struct Case {
    const char* name;
    const char* launch;
    std::set<std::uint32_t> owned;
    Strings ids;
    const char* first;
  };
  const Case cases[] = {
      {"Operation Wolf Returns: First Mission",
       R"("0" { "executable" "OperationWolfXR.exe" "type" "openxr" "description" "Operation Wolf Returns: First Mission VR" }
          "1" { "executable" "OperationWolf.exe" "type" "option2" "description" "Operation Wolf Returns: First Mission" })",
       {}, {"1"}, "OperationWolf.exe"},
      {"VRChat",
       R"("0" { "executable" "launch.exe" "type" "vr" "config" { "oslist" "windows" } }
          "1" { "executable" "launch.exe" "arguments" "--no-vr" "type" "option1" "description" "in Desktop (Non-VR) Mode" })",
       {}, {"1"}, "launch.exe"},
      {"Rez Infinite",
       R"("0" { "executable" "Rez-infinite.exe" "arguments" "vr=0" "type" "default" }
          "1" { "executable" "Rez-infinite.exe" "arguments" "vr=1" "type" "vr" }
          "2" { "executable" "Rez-infinite.exe" "arguments" "vr=2" "type" "othervr" })",
       {}, {"0"}, "Rez-infinite.exe"},
      {"Steam's type in another case",
       R"("0" { "executable" "GameXR.exe" "type" "OpenXR" } "1" { "executable" "Game.exe" })", {}, {"1"}, "Game.exe"},
      {"an OSVR option",
       R"("0" { "executable" "GameOSVR.exe" "type" "osvr" } "1" { "executable" "Game.exe" })", {}, {"1"}, "Game.exe"},
      {"a SteamVR overlay",
       R"("0" { "executable" "Overlay.exe" "type" "openvroverlay" } "1" { "executable" "Game.exe" })", {}, {"1"}, "Game.exe"},
      {"SUPERHOT VR, a VR-only game", R"("8" { "executable" "SUPERHOT_VR.exe" "type" "openxr" })", {}, {"8"}, "SUPERHOT_VR.exe"},
      {"a VR-only game with a dedicated server",
       R"("0" { "executable" "GameVR.exe" "type" "vr" } "1" { "executable" "DedicatedServer.exe" })", {}, {"0"}, "GameVR.exe"},
      // Every option of Serious Sam Fusion needs a DLC, the flat game's or the VR game's.
      {"Serious Sam Fusion with both DLC",
       R"("1" { "executable" "Bin/x64/Sam2017.exe" "type" "default" "config" { "ownsdlc" "612560" } }
          "7" { "executable" "Bin/x64/Sam2017_VR.exe" "type" "vr" "config" { "ownsdlc" "588580" } })",
       {612560, 588580}, {"1"}, "Bin/x64/Sam2017.exe"},
      {"Serious Sam Fusion with the VR DLC only",
       R"("1" { "executable" "Bin/x64/Sam2017.exe" "type" "default" "config" { "ownsdlc" "612560" } }
          "7" { "executable" "Bin/x64/Sam2017_VR.exe" "type" "vr" "config" { "ownsdlc" "588580" } })",
       {588580}, {"7"}, "Bin/x64/Sam2017_VR.exe"},
      // What needs a DLC never takes the place of the game's own option.
      {"a VR game with a flat DLC program",
       R"("0" { "executable" "GameVR.exe" "type" "vr" } "1" { "executable" "Extra.exe" "config" { "ownsdlc" "999" } })",
       {999}, {"0", "1"}, "GameVR.exe"},
      {"a VR game with a VR DLC and a flat DLC",
       R"("0" { "executable" "GameVR.exe" "type" "vr" }
          "1" { "executable" "ExtraVR.exe" "type" "vr" "config" { "ownsdlc" "998" } }
          "2" { "executable" "Extra.exe" "config" { "ownsdlc" "999" } })",
       {998, 999}, {"0", "2"}, "GameVR.exe"},
      // The flat option of another branch isn't one for this branch.
      {"a flat option for another branch",
       R"("0" { "executable" "GameXR.exe" "type" "openxr" } "1" { "executable" "Game.exe" "config" { "betakey" "debug" } })",
       {}, {"0"}, "GameXR.exe"},
      // Options that all name another branch are candidates too, and the same rule holds for them.
      {"options for another branch only",
       R"("0" { "executable" "GameXR.exe" "type" "openxr" "config" { "betakey" "debug" } }
          "1" { "executable" "Game.exe" "config" { "betakey" "debug" } })",
       {}, {"1"}, "Game.exe"},
  };
  for (const auto& test : cases) {
    const auto app = ParseAppInfo(kApp, "\"appinfo\" { \"appid\" \"" + std::to_string(kApp) +
                                            "\" \"config\" { \"launch\" { " + test.launch + " } } }");
    std::vector<AppLaunch> launches;
    std::string reason;
    const bool eligible = app && EligibleLaunches(*app, test.owned, "public", &launches, &reason);
    if (!eligible || LaunchIds(launches) != test.ids || launches[0].executable != test.first)
      std::fprintf(stderr, "%s: %s\n", test.name, launches.empty() ? reason.c_str() : launches[0].executable.c_str());
    CHECK(eligible && LaunchIds(launches) == test.ids && launches[0].executable == test.first);
  }
}

// Versions: each branch installs its own manifests, with no fallback to the public ones.
void TestVersions() {
  const AppInfo app = Fixture(7000, "versions-7000.vdf");
  CHECK(app.branches.size() == 6);
  const auto branch = [&](const char* name) -> const AppBranch& {
    for (const AppBranch& item : app.branches)
      if (item.name == name) return item;
    std::fprintf(stderr, "no branch %s\n", name);
    std::exit(1);
  };
  CHECK(branch("4.04").description == "Patch 4.04 (pre next-gen)" && branch("4.04").time_updated == 1670000000 &&
        branch("4.04").build_id == 4040 && !branch("4.04").pwd_required);
  CHECK(branch("beta").pwd_required && branch("public").time_updated == 1760000000);

  // Parsed manifests: public in the depot's fields, every other branch by name; old format and encrypted ones too.
  const DepotInfo& content = app.depots[0];
  CHECK(content.manifest_gid == 1001U && content.size == 30000000000ull && content.download_size == 20000000000ull);
  CHECK(content.branches.count("public") == 0);
  CHECK(content.branches.at("4.04").gid == 1404 && content.branches.at("4.04").size == 25000000000ull &&
        content.branches.at("4.04").download == 18000000000ull && !content.branches.at("4.04").encrypted);
  CHECK(content.branches.at("legacy").gid == 1300 && content.branches.at("legacy").size == 0);
  CHECK(content.branches.at("secret").encrypted && content.branches.at("secret").gid == 0);
  CHECK(!app.depots[2].manifest_gid && app.depots[2].branches.at("4.04").gid == 3404);

  SelectionResult result;
  CHECK(SelectDepots(app, {}, {7000}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{7001, 7002}) && RejectedAs(result, 7003) == "branch" && RejectedAs(result, 7004) == "os");

  // 4.04 takes its own manifests and sizes; the DX12 depot has none there and is not taken from public.
  CHECK(SelectDepots(app, {}, {7000}, std::nullopt, DepotSelection{"", "4.04"}, &result));
  CHECK((Ids(result.depots) == U32s{7001, 7003}) && RejectedAs(result, 7002) == "branch");
  CHECK(result.depots[0].manifest_gid == 1404U && result.depots[0].size == 25000000000ull &&
        result.depots[0].download_size == 18000000000ull);
  CHECK(result.depots[1].manifest_gid == 3404U && result.depots[1].size == 300000000ull);
  // Branch names match whatever their case.
  CHECK(SelectDepots(app, {}, {7000}, std::nullopt, DepotSelection{"", "Legacy"}, &result));
  CHECK((Ids(result.depots) == U32s{7001}) && result.depots[0].manifest_gid == 1300U);

  // Encrypted manifests need the password: nothing to install. A Mac-only branch has no Windows content.
  CHECK(!SelectDepots(app, {}, {7000}, std::nullopt, DepotSelection{"", "secret"}, &result));
  CHECK(RejectedAs(result, 7001) == "branch" && RejectedAs(result, 7002) == "branch");
  CHECK(!SelectDepots(app, {}, {7000}, std::nullopt, DepotSelection{"", "macold"}, &result));
  CHECK(!SelectDepots(app, {}, {7000}, std::nullopt, DepotSelection{"", "nothing"}, &result));
  CHECK(result.reason.find("nothing branch") != std::string::npos);

  // Offers: public first, then usable branches without a password, most recently updated first.
  const auto offers = OfferedBranches(app, {}, {7000}, std::nullopt, "english");
  Strings names;
  for (const auto& offer : offers) names.push_back(offer.name);
  CHECK((names == Strings{"public", "4.04", "legacy"}));
  CHECK(offers[0].build_id == 9000 && offers[0].install_bytes == 30400000000ull &&
        offers[0].download_bytes == 20200000000ull);
  CHECK(offers[1].description == "Patch 4.04 (pre next-gen)" && offers[1].time_updated == 1670000000 &&
        offers[1].build_id == 4040 && offers[1].install_bytes == 25300000000ull &&
        offers[1].download_bytes == 18150000000ull);
  // Licenses: a branch whose only usable depot the account doesn't hold is not offered.
  const auto licensed = OfferedBranches(app, {}, {7000}, std::set<std::uint32_t>{7002, 7003}, "english");
  names.clear();
  for (const auto& offer : licensed) names.push_back(offer.name);
  CHECK((names == Strings{"public", "4.04"}));
  // A game with branches but no other usable one offers public alone.
  AppInfo single = app;
  for (DepotInfo& depot : single.depots) depot.branches.clear();
  CHECK(OfferedBranches(single, {}, {7000}, std::nullopt, "english").size() == 1);

  // Launch options follow the branch: "default" is public's, "4.04" the branch's.
  std::vector<AppLaunch> launches;
  std::string reason;
  bool any_branch = true;
  CHECK(EligibleLaunches(app, {7000}, "public", &launches, &reason, &any_branch));
  CHECK(launches.size() == 1 && launches[0].executable == "bin/x64_dx12/game.exe" && !any_branch);
  CHECK(EligibleLaunches(app, {7000}, "4.04", &launches, &reason, &any_branch));
  CHECK(launches.size() == 1 && launches[0].executable == "bin/x64/game.exe" && !any_branch);
  // A branch no option names: every branch's options, as before.
  CHECK(EligibleLaunches(app, {7000}, "legacy", &launches, &reason, &any_branch));
  CHECK(launches.size() == 2 && any_branch);
  CHECK(BetaKeyMatchesBranch("debug, 4.04", "4.04") && !BetaKeyMatchesBranch("default", "4.04") &&
        BetaKeyMatchesBranch("default", "") && BetaKeyMatchesBranch("", "beta") && !BetaKeyMatchesBranch("4.04", "public"));
}

// The shape of Warhammer 40,000: Space Marine 2: a free pack the game lists, a paid DLC, one only its own appinfo
// lists, and DLC with no files.
void TestDlcChoice() {
  const auto game = ParseAppInfo(5000, R"("appinfo"
{
  "common" { "name" "Big Game" "type" "Game" }
  "extended" { "listofdlc" "5001,5002,5003,5004,5005,5006" }
  "depots"
  {
    "5000" { "manifests" { "public" { "gid" "1" "size" "1000" "download" "800" } } }
    "5011" { "dlcappid" "5001" "manifests" { "public" { "gid" "2" "size" "3000" "download" "2000" } } }
    "5012" { "dlcappid" "5002" "manifests" { "public" { "gid" "3" "size" "20" "download" "10" } } }
    "5015" { "dlcappid" "5005" "manifests" { "public" { "gid" "6" "size" "0" "download" "0" } } }
    "5016" { "dlcappid" "5006" "manifests" { "public" { "gid" "7" "size" "7" "download" "7" } } }
  }
})");
  CHECK(game.has_value());
  const auto dlc = [](std::uint32_t id, const std::string& fields) {
    const auto parsed = ParseAppInfo(id, "\"appinfo\" { " + fields + " }");
    CHECK(parsed.has_value());
    return *parsed;
  };
  const std::vector<AppInfo> dlc_apps{
      dlc(5001, R"("common" { "name" "Big Game - Texture Pack" "type" "DLC" } "extended" { "isfreeapp" "1" })"),
      dlc(5002, R"("common" { "name" "Art Book" "type" "DLC" })"),
      dlc(5003, R"("common" { "name" "Big Game: Campaign" "type" "DLC" }
                   "depots" { "5013" { "manifests" { "public" { "gid" "4" "size" "50" "download" "40" } } } })"),
      dlc(5004, R"("common" { "name" "Skin" "type" "DLC" } "extended" { "isfreeapp" "1" })"),
      dlc(5005, R"("common" { "name" "Unlock" "type" "DLC" })"),
  };
  CHECK(dlc_apps[0].free_app && !dlc_apps[1].free_app);
  const std::set<std::uint32_t> owned{5000, 5002, 5003, 5005, 5006};
  const std::set<std::uint32_t> depots{5000, 5012, 5013, 5015, 5016};

  // Sorted by name, without the game's in front; the DLC Steam doesn't describe last; no files, no row.
  auto offers = OfferedDlc(*game, dlc_apps, owned, depots, DepotSelection{});
  CHECK(offers.size() == 4);
  CHECK(offers[0].name == "Art Book" && offers[0].install_bytes == 20 && offers[0].download_bytes == 10 && !offers[0].free);
  CHECK(offers[1].name == "Campaign" && offers[1].app_id == 5003 && offers[1].install_bytes == 50);
  CHECK(offers[2].name == "Texture Pack" && offers[2].free && offers[2].install_bytes == 3000);
  CHECK(offers[3].name.empty() && offers[3].app_id == 5006);

  // Free DLC Steam refused this account, or already owned, isn't offered as free.
  offers = OfferedDlc(*game, dlc_apps, owned, depots, DepotSelection{}, {5001});
  CHECK(std::none_of(offers.begin(), offers.end(), [](const DlcOffer& offer) { return offer.app_id == 5001; }));
  auto claimed = owned;
  claimed.insert(5001);
  auto claimed_depots = depots;
  claimed_depots.insert(5011);
  offers = OfferedDlc(*game, dlc_apps, claimed, claimed_depots, DepotSelection{});
  CHECK(offers[2].app_id == 5001 && !offers[2].free);

  // The list doesn't depend on what is turned off.
  DepotSelection without;
  without.excluded_dlc = {5002, 5003, 5000};
  CHECK(OfferedDlc(*game, dlc_apps, owned, depots, without).size() == 4);

  // Excluded DLC stays out with its reason, wherever its depot is listed; the game's own content can't be excluded.
  SelectionResult result;
  CHECK(SelectDepots(*game, dlc_apps, owned, depots, without, &result));
  std::set<std::uint32_t> ids;
  for (const auto& depot : result.depots) ids.insert(depot.id);
  CHECK((ids == std::set<std::uint32_t>{5000, 5015, 5016}));
  const auto reason = [&](std::uint32_t id) {
    for (const auto& rejected : result.rejected)
      if (rejected.id == id) return rejected.reason;
    return std::string();
  };
  CHECK(reason(5012) == "dlc-off" && reason(5013) == "dlc-off" && reason(5011) == "licence");

  // Optional when every depot of the DLC is marked so; a DLC with an unmarked depot downloads by itself.
  const auto marked = ParseAppInfo(5100, R"("appinfo"
{
  "common" { "name" "Marked" "type" "Game" }
  "extended" { "listofdlc" "5101,5102,5103" }
  "depots"
  {
    "5100" { "manifests" { "public" { "gid" "1" "size" "10" "download" "5" } } }
    "5111" { "dlcappid" "5101" "config" { "optionaldlc" "5101" } "manifests" { "public" { "gid" "2" "size" "10" "download" "5" } } }
    "5112" { "dlcappid" "5102" "config" { "optionaldlc" "5102" } "manifests" { "public" { "gid" "3" "size" "10" "download" "5" } } }
    "5113" { "dlcappid" "5102" "manifests" { "public" { "gid" "4" "size" "10" "download" "5" } } }
    "5114" { "dlcappid" "5103" "manifests" { "public" { "gid" "5" "size" "10" "download" "5" } } }
  }
})");
  CHECK(marked.has_value());
  const auto marked_offers = OfferedDlc(*marked, {}, {5100, 5101, 5102, 5103}, std::nullopt, DepotSelection{});
  CHECK(marked_offers.size() == 3);
  for (const auto& offer : marked_offers) CHECK(offer.optional == (offer.app_id == 5101));

  // A name that only starts like the game's stays whole.
  const auto similar = dlc(5002, R"("common" { "name" "Big Gamers Pack" "type" "DLC" })");
  offers = OfferedDlc(*game, {similar}, owned, depots, DepotSelection{});
  CHECK(offers[0].name == "Big Gamers Pack");
}

void TestWindowsArguments() {
  using Args = std::vector<std::string>;
  CHECK(ParseWindowsArguments("-a \"b c\"") == Args({"-a", "b c"}));
  CHECK(ParseWindowsArguments("") == Args{});
  CHECK(ParseWindowsArguments("   \t ") == Args{});
  CHECK(ParseWindowsArguments("a  b\tc") == Args({"a", "b", "c"}));
  CHECK(ParseWindowsArguments("a\\\\\\\"b") == Args({"a\\\"b"}));   // a\\\"b -> a\"b
  CHECK(ParseWindowsArguments("a\\\\\"b c\"") == Args({"a\\b c"}));  // 2 slashes + quote
  CHECK(ParseWindowsArguments("a\\\\b") == Args({"a\\\\b"}));        // slashes w/o quote stay
  CHECK(ParseWindowsArguments("\"a \"\"b\"\" c\"") == Args({"a \"b\" c"}));
  CHECK(ParseWindowsArguments("\"\"") == Args({""}));
  CHECK(ParseWindowsArguments("\"abc") == Args({"abc"}));
  CHECK(ParseWindowsArguments("x\\") == Args({"x\\"}));
  CHECK(!ParseWindowsArguments(std::string("a\0b", 3)));
  CHECK(!ParseWindowsArguments(std::string(32768, 'a')));
}

void TestRelativeGamePath() {
  CHECK(!RelativeGamePath("/abs"));
  CHECK(!RelativeGamePath("\\abs"));
  CHECK(!RelativeGamePath("C:\\x"));
  CHECK(!RelativeGamePath("..\\x"));
  CHECK(!RelativeGamePath("a/../b"));
  CHECK(!RelativeGamePath("a\tb"));
  CHECK(!RelativeGamePath(std::string("a\0b", 3)));
  CHECK(!RelativeGamePath("a\x7f"));
  CHECK(!RelativeGamePath("a\xc2\x85"));
  CHECK(!RelativeGamePath(".gn-download/x"));
  CHECK(!RelativeGamePath(""));
  CHECK(!RelativeGamePath("."));
  CHECK(RelativeGamePath("bin\\Game.exe") == std::string("bin/Game.exe"));
  CHECK(RelativeGamePath(".\\bin//./Game.exe") == std::string("bin/Game.exe"));
  CHECK(RelativeGamePath("caf\xc3\xa9/x") == std::string("caf\xc3\xa9/x"));
  CHECK(RelativeGamePath(".", true) == std::string("."));
  CHECK(RelativeGamePath("", true) == std::string("."));
  CHECK(!RelativeGamePath("/", false));
}

void TestOsList() {
  CHECK(OsListMatchesWindows(""));
  CHECK(OsListMatchesWindows("windows"));
  CHECK(OsListMatchesWindows("macos, Windows"));
  CHECK(OsListMatchesWindows("linux,windows"));
  CHECK(!OsListMatchesWindows("macos,linux"));
  CHECK(!OsListMatchesWindows("windows10"));
}

// The Evil Within 2 Demo takes its game files from the full game: two depots with depotfromapp and no manifest,
// whose manifests only the game's appinfo holds. The rest of the game stays out, even for an account that owns it.
void TestDemoInstallsTheDepotsItBorrows() {
  const auto demo = ParseAppInfo(7000, R"("appinfo"
{
  "appid" "7000"
  "common" { "name" "Game Demo" "type" "Demo" "parent" "6000" }
  "config" { "launch" { "0" { "executable" "game.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "6001" { "depotfromapp" "6000" "sharedinstall" "2" }
    "7001" { "manifests" { "public" { "gid" "71" "size" "10" "download" "5" } } }
  }
})");
  auto game = ParseAppInfo(6000, R"("appinfo"
{
  "appid" "6000"
  "common" { "name" "Game" "type" "Game" }
  "extended" { "listofdlc" "6500" }
  "depots"
  {
    "6001" { "manifests" { "public" { "gid" "61" "size" "20" "download" "9" } } }
    "6002" { "manifests" { "public" { "gid" "62" "size" "9000" "download" "8000" } } }
  }
})");
  CHECK(demo && game);
  CHECK(demo->demo_of_app_id == 6000 && game->demo_of_app_id == 0);
  SelectionResult result;
  // Without the game's appinfo the borrowed depot has no manifest, the case that left the demo without its files.
  CHECK(SelectDepots(*demo, {}, {7000}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{7001}));
  CHECK(RejectedAs(result, 6001) == "branch");
  KeepBorrowedDepots(*demo, &*game);
  CHECK(game->depots.size() == 1 && game->depots[0].id == 6001 && game->dlc_app_ids.empty());
  // An account with only the demo: the depot comes under the game's app and stays optional.
  const std::vector<AppInfo> listings{*game};
  CHECK(SelectDepots(*demo, listings, {7000}, std::set<std::uint32_t>{7001}, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{6001, 7001}));
  CHECK(result.depots[0].manifest_gid == 61u && result.depots[0].source_app == 6000);
  CHECK(result.depots[0].owner_app == 7000 && result.depots[0].depot_from_app == 6000u);
  CHECK(OfferedDlc(*demo, listings, {7000}, std::set<std::uint32_t>{7001}, DepotSelection{}, {}).empty());
  // An account that also owns the game: still only what the demo lists.
  CHECK(SelectDepots(*demo, listings, {7000, 6000}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{6001, 7001}));
  // A depot the demo has a manifest for on some branch isn't taken from the game: two manifests would conflict.
  AppInfo own_beta = *demo;
  own_beta.depots[0].branches["beta"] = BranchManifest{81, 5, 5, false};
  auto whole_game = ParseAppInfo(6000, R"("appinfo"
{
  "appid" "6000"
  "common" { "name" "Game" "type" "Game" }
  "depots" { "6001" { "manifests" { "public" { "gid" "61" "size" "20" "download" "9" } } } }
})");
  CHECK(whole_game);
  KeepBorrowedDepots(own_beta, &*whole_game);
  CHECK(whole_game->depots.empty());
  // Another app that borrows a depot, here Half-Life 2's episode depot, is not a demo, but reads the app it borrows from
  // the same way.
  const auto other = ParseAppInfo(220, R"("appinfo"
{
  "appid" "220"
  "common" { "name" "Half-Life 2" "type" "Game" "parent" "380" }
  "depots" { "389" { "depotfromapp" "380" "sharedinstall" "2" } }
})");
  CHECK(other && other->demo_of_app_id == 0);
  CHECK((BorrowedDepotSources(*other) == U32s{380}));
}

// The appinfo SelectDepots reads beside an app's own, as the install runner and the details fetch it: each related app
// readied by PrepareRelatedApp.
std::vector<AppInfo> Related(const AppInfo& app, std::vector<AppInfo> fetched) {
  for (AppInfo& related : fetched) PrepareRelatedApp(app, &related);
  return fetched;
}

std::string ReportFor(const std::vector<BorrowedDepotReport>& reports, std::uint32_t depot) {
  for (const auto& report : reports)
    if (report.depot == depot) return report.outcome + " " + report.detail;
  return "";
}

// DOOM 3: Resurrection of Evil (9070) lists DOOM 3's depots (9050) with depotfromapp, sharedinstall 2 and no manifest:
// the base game it runs on (Doom3.exe +set fs_game d3xp) and its language files. Its own depot is only the expansion.
void TestBorrowedDepotsComeFromTheirApp() {
  const AppInfo roe = Fixture(9070, "doom3-roe-9070.vdf");
  const AppInfo doom3 = Fixture(9050, "doom3-9050.vdf");
  CHECK(roe.depots[0].shared_install_value == "2" && !roe.depots[0].shared_install);
  CHECK((BorrowedDepotSources(roe) == U32s{9050}));
  CHECK((RelatedApps(roe) == U32s{9050}));
  SelectionResult result;
  // Without DOOM 3's appinfo only the expansion installs: the bug.
  CHECK(SelectDepots(roe, {}, {9070, 9050}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{9071}));
  CHECK(RejectedAs(result, 9051) == "branch");
  const auto related = Related(roe, {doom3});
  CHECK((Ids(related[0].depots) == U32s{9051, 9052, 9053, 9054, 9055, 9057}));  // not 9056, which RoE doesn't list
  CHECK(SelectDepots(roe, related, {9070, 9050}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{9051, 9071, 9052}));
  CHECK(result.effective_language == "english");
  for (const auto& depot : result.depots) CHECK(depot.owner_app == 9070);
  CHECK(result.depots[0].source_app == 9050 && result.depots[0].manifest_gid == 8286038173018646412u);
  CHECK(result.depots[1].source_app == 9070);
  // DOOM 3 is no DLC of RoE: it has no row to turn off.
  CHECK(OfferedDlc(roe, related, {9070, 9050}, std::nullopt, DepotSelection{}, {}).empty());
  // The language comes from the borrowed depots too.
  DepotSelection german;
  german.language = "german";
  CHECK(SelectDepots(roe, related, {9070, 9050}, std::nullopt, german, &result));
  CHECK((Ids(result.depots) == U32s{9051, 9071, 9054}));
  // An account whose licenses don't list the borrowed depots still selects them: Steam decides with the key.
  CHECK(SelectDepots(roe, related, {9070}, std::set<std::uint32_t>{9071}, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{9051, 9071, 9052}));
  const auto reports = DescribeBorrowedDepots(roe, related, result, std::set<std::uint32_t>{9071}, "public");
  CHECK(reports.size() == 6);
  CHECK(ReportFor(reports, 9051) ==
        "selected depot=9051 from=9050 sharedinstall=2 manifest=9050/public licence=not-listed");
  // A listing taken from the other app shows as a duplicate in the rejections; the report gives the real reason.
  CHECK(ReportFor(reports, 9054) ==
        "rejected depot=9054 from=9050 sharedinstall=2 manifest=9050/public licence=not-listed reason=language");
  // Without the other app's appinfo: said so, apart from a manifest missing on the branch.
  SelectionResult bare;
  SelectDepots(roe, {}, {9070}, std::set<std::uint32_t>{9051, 9071}, DepotSelection{}, &bare);
  const auto unread = DescribeBorrowedDepots(roe, {}, bare, std::set<std::uint32_t>{9051, 9071}, "public");
  CHECK(ReportFor(unread, 9051) ==
        "rejected depot=9051 from=9050 sharedinstall=2 manifest=not-read(no-appinfo) licence=listed reason=branch");
  CHECK(ReportFor(DescribeBorrowedDepots(roe, related, bare, std::nullopt, "beta"), 9051) ==
        "rejected depot=9051 from=9050 sharedinstall=2 manifest=none(beta) licence=unknown reason=branch");
}

// A depot listed as a shared install stays out of the game's folder, even when the app it comes from is read for another
// depot the game borrows.
void TestSharedInstallStaysOutOfABorrowedSource() {
  const auto game = ParseAppInfo(8000, R"("appinfo"
{
  "appid" "8000"
  "common" { "name" "Game" "type" "Game" }
  "depots"
  {
    "8001" { "manifests" { "public" { "gid" "81" "size" "10" "download" "5" } } }
    "9001" { "depotfromapp" "9000" "sharedinstall" "2" }
    "9002" { "depotfromapp" "9000" "sharedinstall" "1" }
  }
})");
  auto source = ParseAppInfo(9000, R"("appinfo"
{
  "appid" "9000"
  "common" { "name" "Other" "type" "Game" }
  "depots"
  {
    "9001" { "manifests" { "public" { "gid" "91" "size" "10" "download" "5" } } }
    "9002" { "manifests" { "public" { "gid" "92" "size" "10" "download" "5" } } }
  }
})");
  CHECK(game && source);
  CHECK((BorrowedDepotSources(*game) == U32s{9000}));
  SelectionResult result;
  CHECK(SelectDepots(*game, Related(*game, {*source}), {8000}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{8001, 9001}));
  CHECK(RejectedAs(result, 9002) == "shared");
  // Read whole (a DLC is not trimmed), the shared listing still says where it goes.
  CHECK(SelectDepots(*game, {*source}, {8000}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{8001, 9001}));
}

// Call of Duty: Modern Warfare Remastered (393080) takes its shared content, with steam_api64.dll, from its multiplayer
// app (393100), which has the same install folder. Only what 393080 lists comes in: not the multiplayer binaries, nor
// the multiplayer DLC. The Steamworks redistributables (sharedinstall 1) stay out, and their app isn't read.
void TestModernWarfareRemasteredTakesItsSharedContent() {
  const AppInfo mwr = Fixture(393080, "cod-mwr-393080.vdf");
  const AppInfo mp = Fixture(393100, "cod-mwr-mp-393100.vdf");
  CHECK((BorrowedDepotSources(mwr) == U32s{393100}));
  const auto related = Related(mwr, {mp});
  CHECK(related[0].depots.size() == 15 && related[0].dlc_app_ids.empty());
  SelectionResult result;
  CHECK(SelectDepots(mwr, related, {393080, 393100}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{393081, 393082, 393103, 393104, 393117}));
  CHECK(RejectedAs(result, 228986) == "shared" && RejectedAs(result, 228990) == "shared");
  for (const std::uint32_t id : {393101u, 393102u, 594970u, 393118u}) CHECK(RejectedAs(result, id).empty());
  // The languages offered are the borrowed ones: the game's own depots are neutral.
  CHECK(result.languages.size() == 13 && result.languages[0] == "english");
  CHECK(OfferedDlc(mwr, related, {393080, 393100}, std::nullopt, DepotSelection{}, {}).empty());
  const auto reports = DescribeBorrowedDepots(mwr, related, result, std::nullopt, "public");
  CHECK(reports.size() == 17);
  CHECK(ReportFor(reports, 228986) ==
        "rejected depot=228986 from=228980 sharedinstall=1 manifest=not-read(shared) licence=unknown reason=shared");
  CHECK(ReportFor(reports, 393117) ==
        "selected depot=393117 from=393100 sharedinstall=2 manifest=393100/public licence=unknown");
}

// Half-Life 2 (220) lists its episodes' depots (380, 420) and Lost Coast's (340) from their apps, and each of those apps
// lists Half-Life 2's depots back from 220. Reading them doesn't conflict or bring Half-Life 2's depots in twice.
void TestHalfLife2TakesItsEpisodes() {
  const AppInfo hl2 = Fixture(220, "hl2-220.vdf");
  CHECK((BorrowedDepotSources(hl2) == U32s{380, 420, 340}));
  const auto related = Related(hl2, {Fixture(380, "hl2-ep1-380.vdf"), Fixture(420, "hl2-ep2-420.vdf"),
                                     Fixture(340, "hl2-lostcoast-340.vdf")});
  CHECK((Ids(related[0].depots) == U32s{389, 380, 381, 382, 383, 384, 385, 386, 387, 388}));
  CHECK((Ids(related[1].depots) == U32s{420, 421, 422, 423, 424}));
  SelectionResult result;
  CHECK(SelectDepots(hl2, related, {220}, std::nullopt, DepotSelection{}, &result));
  CHECK((Ids(result.depots) == U32s{233, 234, 221, 222, 389, 380, 420, 340}));
  CHECK(OfferedDlc(hl2, related, {220}, std::nullopt, DepotSelection{}, {}).empty());
  DepotSelection french;
  french.language = "french";
  CHECK(SelectDepots(hl2, related, {220}, std::nullopt, french, &result));
  CHECK((Ids(result.depots) == U32s{233, 234, 221, 222, 227, 389, 381, 380, 420, 421, 340, 341}));
}

// Counter-Strike (10) runs on Half-Life's files (70), hl.exe among them. Half-Life's low-violence depot stays out: a
// borrowed depot passes the licence gate, which is what keeps it out of Half-Life itself where the region needs none.
void TestCounterStrikeTakesHalfLife() {
  const AppInfo cstrike = Fixture(10, "cstrike-10.vdf");
  CHECK((BorrowedDepotSources(cstrike) == U32s{70}));
  const auto related = Related(cstrike, {Fixture(70, "half-life-70.vdf")});
  SelectionResult result;
  CHECK(SelectDepots(cstrike, related, {10}, std::nullopt, DepotSelection{}, &result));
  const auto ids = Ids(result.depots);
  CHECK(std::find(ids.begin(), ids.end(), 2u) != ids.end());  // hl.exe's Windows depot
  CHECK(std::any_of(result.rejected.begin(), result.rejected.end(), [](const SelectionResult::Rejected& rejected) {
    return rejected.id == 6 && rejected.reason == "lowviolence";
  }));
  CHECK(ReportFor(DescribeBorrowedDepots(cstrike, related, result, std::nullopt, "public"), 6) ==
        "rejected depot=6 from=70 sharedinstall=2 manifest=70/public licence=unknown reason=lowviolence");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: steam_app_info_test <fixtures/steam/appinfo>\n");
    return 2;
  }
  g_fixtures = argv[1];
  TestParse();
  TestDemoInstallsTheDepotsItBorrows();
  TestBorrowedDepotsComeFromTheirApp();
  TestSharedInstallStaysOutOfABorrowedSource();
  TestModernWarfareRemasteredTakesItsSharedContent();
  TestHalfLife2TakesItsEpisodes();
  TestCounterStrikeTakesHalfLife();
  TestParseDefaultsAndFailures();
  TestDlcForApp();
  TestSelect();
  TestDepotLanguage();
  TestMissingBaseDepots();
  TestSoundtrackDepot();
  TestDlcAppDepotDoesNotHideMissingContent();
  TestRejectionReasons();
  TestSteamChinaDepot();
  TestPortalLanguages();
  TestDlcAppDepots();
  TestSelectionNeedsTheGamesContent();
  TestEligibleLaunches();
  TestVrLaunches();
  TestVersions();
  TestDlcChoice();
  TestWindowsArguments();
  TestRelativeGamePath();
  TestOsList();
  std::puts("steam_app_info_test: ok");
  return 0;
}
