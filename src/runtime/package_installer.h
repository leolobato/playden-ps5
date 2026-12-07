#pragma once
#include "runtime/private_directories.h"

#include "runtime/install_service.h"
#include "runtime/private_directories.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// The kit adapter constructs this only after validating manifest schema, the exact
// file inventory and aggregate digest. Package installation treats the view as the
// immutable validation boundary, then rechecks every source file before copying.
struct KitFile {
  std::string path;
  std::uint64_t size = 0;
  std::string sha256;
  unsigned mode = 0;
};

struct KitRuntime {
  std::string bundle_id;
  std::string artifact_revision;
  std::string path;
};

struct KitRecipe {
  std::string id;
  std::string version;
  std::string path;
  std::string sha256;
};

struct KitTitleVariant {
  std::string id;
  std::string title_id;
  std::string path;
  // One shell for every game (kit capability title-any-id): title_id is only the template's,
  // and its title-rule helper serves any FAKE78xxx title listed in kTitleRuleAllowList.
  bool any_title = false;
};

// The root-owned allow-list an any-title kit's helper reads, and the range it serves.
inline constexpr const char* kTitleRuleAllowList = "/data/playden/title-rule/allow-list";
inline constexpr const char* kTitleRulePrefix = "FAKE78";

enum class ImmutableArtifactLocation { kKit, kStagedTitle };
struct KitArtifact {
  std::string artifact_id;
  std::string identity;
  std::string sha256;
  ImmutableArtifactLocation location = ImmutableArtifactLocation::kKit;
  std::string path;
};

struct VerifiedKitView {
  std::filesystem::path root;
  std::string kit_id;
  std::string files_sha256;
  KitRuntime runtime;
  std::string template_path;
  std::string template_drive_table;
  KitRecipe recipe;
  bool template_audio_ps5 = false;  // the template's user.reg selects Wine's ps5 audio driver
  std::vector<KitTitleVariant> variants;
  std::vector<KitFile> files;
  std::vector<KitArtifact> artifacts;
};

// The variant a title uses: its own fixed variant, else the kit's any-title variant.
const KitTitleVariant* KitVariantFor(const VerifiedKitView& kit, const std::string& title_id);
// The titles a new game may get, in order: the fixed variants' titles, then, with an any-title
// variant, every other FAKE78001-FAKE78999 (the lowest free one is taken).
std::vector<std::string> KitTitleCandidates(const VerifiedKitView& kit);
// What a recipe's requirements ask of the kit's template bottle that it does not provide, in a
// few words for the player ("PS5 audio"); empty when the kit provides all of it. The kit's
// packager checks its own recipe this way; Playden checks the other recipes it ships. A
// requirement this build does not know is never met.
std::string UnmetRecipeRequirements(const std::map<std::string, std::string>& requirements, const VerifiedKitView& kit);

// Canonical paths remain /data/... in RuntimeInstall and descriptors. Tests map
// that namespace beneath host_data_root without weakening canonical validation.
struct PackageInstallPaths {
  std::string console_data_root = "/data";
  std::filesystem::path host_data_root = "/data";
};

struct ProfilePublication {
  std::string install_id;
  std::string title_id;
  std::string data_root;
  std::string profile_id;
  std::string runtime_bundle_id;
  std::string recipe_id;
  std::string recipe_version;
  std::uint64_t settings_revision = 0;
  std::string profile_bytes;
  std::string descriptor_bytes;
  // Populated by the OWNER adapter from its pinned profile parser. This is a
  // validation boundary, not a second settings/profile parser.
  bool profile_references_validated = false;
  std::vector<std::string> required_input_presets;
  struct InputPreset {
    std::string filename;
    std::string bytes;
  };
  // Every preset referenced by the effective profile must be present here. An
  // unsupported/unavailable preset therefore blocks publication and readiness.
  std::vector<InputPreset> input_presets;
};

struct PublicationPaths {
  std::filesystem::path profile;
  std::filesystem::path catalog;
  std::filesystem::path input_directory;
  std::filesystem::path descriptor;
  std::filesystem::path metadata;
};

struct PackageInstallerOperations {
  std::vector<std::filesystem::path> private_profile_paths = PrivateProfilePaths();
  std::function<std::optional<std::string>(const std::filesystem::path&)> hash_file;
  std::function<std::optional<std::string>(std::string_view)> hash_bytes;
  std::function<std::optional<std::uint64_t>(const std::filesystem::path&)> free_bytes;
  // For a console that cannot read free space at all (steam::VolumeSpaceSupported).
  // When set, an empty free_bytes result permits the copy to reach a write error
  // instead. Never set where free space is readable.
  bool free_space_unverifiable = false;
  std::function<bool()> canceled;
  // Optional: bytes copied of the total while a package copy runs.
  std::function<void(std::uint64_t done, std::uint64_t total)> progress;
  // Optional test/platform seam. With no override, the implementation uses
  // open(2)+fsync(2). `directory` distinguishes directory durability barriers.
  std::function<bool(const std::filesystem::path&, bool directory)> sync_path;
  // Optional test/platform seam for the atomic staging rename; defaults to filesystem::rename.
  std::function<void(const std::filesystem::path&, const std::filesystem::path&, std::error_code&)> rename_path;
  // Optional: one line per package copy and title check with its file count and the
  // time spent in each part, for measuring preparation on the console.
  std::function<void(const std::string&)> log;
  // Optional: told a new title's ID just before its folder is moved into place, where the mounter may list it from
  // then on. Nothing it does changes the step.
  std::function<void(const std::string& title_id)> before_title_published;
  // Validates immutable template provenance requirements that are semantic rather
  // than file-level (including the required core registry entries).
  std::function<bool(const std::filesystem::path&)> validate_bottle;
  std::function<std::optional<ProfilePublication>(const RuntimeInstall&)>
      provide_publication;
  // Complete OWNER driver: owns control setup, pending receipt, frozen operation,
  // registry/DXVK effects and individually durable file publication. This
  // installer never creates publication directories or writes completion
  // metadata. Success is independently checked through committed admission.
  std::function<PackageActionResult(const RuntimeInstall&, const PublicationPaths&,
                                    const ProfilePublication&)> publish_owned;
};

class FilesystemPackageInstaller final : public PackageInstaller {
 public:
  // Callers must gate every mutating method on a positively stopped title.
  // Unknown/active state never reaches this filesystem component.
  FilesystemPackageInstaller(VerifiedKitView kit, PackageInstallPaths paths,
                             PackageInstallerOperations operations);
  // How many times a pass over the kit's whole file list ran (thousands of files in a real kit). The status questions every
  // start asks of every title (TitleCurrent, QuickAdmission, TitleIconSource, SetupFromOtherKit) don't add to it.
  std::size_t KitListPasses() const { return kit_list_passes_; }

  // The recipes Playden ships (runtime/recipes) besides the kit's own. A record
  // prepared with one of them resolves whatever recipe the kit carries.
  void AcceptShippedRecipes(std::vector<std::string> recipe_ids);
  // Records of other recipes this resolves too (community recipes: the host decides by their id's
  // form and the game it names). Whether the recipe's object is at hand is the host's question when
  // it builds a plan, not this layer's: a record must stay inspectable and removable without it.
  void AcceptRecipes(std::function<bool(const RuntimeInstall&)> accept) { accept_recipe_ = std::move(accept); }
  // After a recipe switch committed (the record names the new recipe; RuntimeHost::RepublishSettings):
  // rewrites the recipe lines of the title and bottle owner markers to the record's. Only markers that
  // are there, name this install and differ in those lines are rewritten (anything else is for Inspect
  // and the start check to report); the kit lines stay, so a title made from an earlier kit still reads
  // as needing Update. Fails only when a rewrite fails. The title must be stopped.
  PackageActionResult RebindRecipe(const RuntimeInstall& record);
  // The runtime revision the title's owner marker names (the kit's runtime.artifact_revision when the
  // title was made or last updated), when the marker is there and names this install. A title keeps
  // that runtime after a kit swap until Update, so this says which kit version it runs.
  std::optional<std::string> TitleRuntimeRevision(const RuntimeInstall& record) const;
  // The kit has publication-open-modes: a title made from it admits Playden's data at any mode, and its bottle is
  // open (#868): folders 0777 so the console owner can delete it over FTP, saves 0666, launcher sign-ins 0600. The
  // start check Playden runs (compiled from the pinned title shell) checks the older shell's modes for every other
  // title, whose bottle keeps 0700 until Update. Playden's own reads then admit a bottle at any mode.
  void AdmitOpenModes(bool open) { open_modes_ = open; }
  // The kit has title-shared-runtime (#1001): its title shell loads win/ (Wine, Mesa-Zink, OpenAL) from the folder a
  // title's runtime-root file names. A new title is then made without win/ and names the shared folder for its runtime
  // content, /data/playden/runtimes/<digest>; Update keeps a title's layout. A title whose shared folder can't be made
  // or used gets its own copy instead: nothing is refused for it.
  void ShareRuntime(bool share) { share_runtime_ = share; }
  // The bytes of its own runtime copy (win/) ShareTitleRuntime would free: 0 unless the kit shares the runtime, the
  // title is current and still has win/. `folder` names the shared folder it would use; `folder_present` says
  // whether that folder is there already (when it isn't, the first game to share makes it: one copy is not freed).
  std::uint64_t TitleRuntimeCopyBytes(const RuntimeInstall& record, std::string* folder = nullptr,
                                      bool* folder_present = nullptr);
  // Maintenance (#1001): a current title that still has its own win/ names the shared runtime folder (made if
  // missing), then its win/ goes. A run that stopped part way runs again. The title must be stopped: `stopped` is asked
  // again once the folder is in place, just before the title changes (making it can take a while).
  PackageActionResult ShareTitleRuntime(const RuntimeInstall& record, const std::function<bool()>& stopped = {});
  // Removes the shared runtime folders no title names. Reads every title folder in /data/homebrew and every staged
  // title, whatever their owner; any read or listing error stops the pass before it removes anything. Only folders
  // with Playden's runtime marker go. Run between operations, never while a title is being staged.
  PackageActionResult SweepRuntimes();
  bool OpensBottle(const RuntimeInstall& record) override { return OpenModes(record); }

  PackageStatus Inspect(const RuntimeInstall& record) override;
  // The title's owner marker instead of its files and folder modes; the bottle,
  // artifacts and publication are checked as Inspect does.
  PackageStatus InspectOwnership(const RuntimeInstall& record) override;
  // The game's own title name and icon, kept private beside its bottle. Staging
  // and refresh copy them over the kit's param.json and icon0.png; no icon keeps
  // the kit's.
  PackageActionResult WriteTitleMetadata(const RuntimeInstall& record, const std::string& param_json,
                                         const std::optional<std::string>& icon_png,
                                         const std::string& icon_source = {}) override;
  // The metadata was generated and the installed title carries it.
  bool TitleMetadataCurrent(const RuntimeInstall& record) override;
  // From the metadata's marker: "1\n" (written before sources were recorded) is the empty source.
  std::optional<std::string> TitleIconSource(const RuntimeInstall& record) override;
  PackageActionResult StageTitle(const RuntimeInstall& record) override;
  PackageActionResult CopyTemplate(const RuntimeInstall& record) override;
  PackageActionResult ValidateArtifacts(const RuntimeInstall& record) override;
  PackageActionResult PublishProfile(const RuntimeInstall& record) override;
  bool TitleCurrent(const RuntimeInstall& record) override;
  bool SetupFromOtherKit(const RuntimeInstall& record) override;
  std::string AdmissionDiagnostic(const RuntimeInstall& record) override;
  std::string QuickAdmission(const RuntimeInstall& record) override;
  // Also settles the bottle's modes (SettleBottleModes).
  PackageActionResult RepairBottle(const RuntimeInstall& record) override;
  PackageActionResult SettleBottleModes(const RuntimeInstall& record) override;
  void AddProfileFolders(const RuntimeInstall& record, const std::vector<std::string>& folders,
                         std::vector<std::string>* added, std::vector<std::string>* failed) override;
  // Replaces changed title files (temp, fsync, rename) and rewrites the title
  // and bottle owner markers. Refuses unless each existing marker equals the
  // new one except for the kit's files_sha256, and the record's artifacts are
  // the kit's. The bottle's contents and the publication are not touched.
  PackageActionResult RefreshTitle(const RuntimeInstall& record) override;
  // Custom art (#213) is the title's icon0.png or param.json that neither Playden's metadata nor
  // what Playden last copied into the title (title-metadata/.installed) explains, and any sce_sys
  // file the shell doesn't ship. Title checks accept it as it is; this copies it into
  // title-metadata/custom/ (icon0.png, title-name, sce_sys/<file>), mirroring the title's extra
  // files. StageTitle and RefreshTitle adopt first themselves.
  PackageActionResult AdoptCustomTitleArt(const RuntimeInstall& record) override;
  PackageActionResult ImportCustomTitleArt(const RuntimeInstall& record, const std::filesystem::path& kept_game) override;
  std::optional<std::string> CustomTitleName(const RuntimeInstall& record) override;
  // Into title-metadata/custom/ (icon0.png, sce_sys/<file>) at once, so StageTitle puts it into the new title and
  // later refreshes and moves keep it as the player's art.
  PackageActionResult SeedCustomTitleArt(const RuntimeInstall& record,
                                         const std::function<std::optional<TitleArtSeed>()>& make) override;

 private:
  struct Mapping;
  struct ResolvedPaths;

  std::optional<ResolvedPaths> Resolve(const RuntimeInstall& record) const;
  bool RecipeAccepted(const RuntimeInstall& record) const;
  const KitTitleVariant* Variant(const RuntimeInstall& record) const;
  bool ValidView() const;
  bool ViewConsistent();
  // Owner marker, exact file contents and modes, and published (0755) folders.
  bool TitleMatches(const RuntimeInstall& record, const ResolvedPaths& paths) const;
  // Owner marker only: the files and folders it names are not walked.
  bool TitleOwned(const RuntimeInstall& record, const ResolvedPaths& paths) const;
  PackageStatus InspectWith(const RuntimeInstall& record, bool walk_title);
  std::filesystem::path TitleMetadataPath(const RuntimeInstall& record, const std::string& relative) const;
  // Exact file contents and modes only, whatever the marker and folder modes say.
  bool TitleFilesMatch(const RuntimeInstall& record, const ResolvedPaths& paths) const;
  bool BottleOwned(const RuntimeInstall& record, const ResolvedPaths& paths) const;
  // The bottle chain's traversal folders (data root, library, library/prefixes, the bottle), made 0700.
  // Checks admit 0700 and 0711 (a bottle-profile-shared development kit's) either way.
  PrivateTraversal BottleTraversal(const ResolvedPaths& paths) const;
  // The bottle's folders from its data root down to `directory` are this install's: at any mode when the kit has
  // publication-open-modes (an open bottle, or one FTP opened), else 0700 (0711 on its way).
  bool BottleTreeAdmitted(const ResolvedPaths& paths, const std::filesystem::path& directory) const;
  // Makes the missing folders from the bottle's data root down to `directory`: 0777 for a title whose shell has
  // publication-open-modes, else 0700. Existing ones are checked as BottleTreeAdmitted does.
  bool EnsureBottleDirectories(const RuntimeInstall& record, const ResolvedPaths& paths,
                               const std::filesystem::path& directory, std::string* detail) const;
  // SettleBottleModes for a title whose shell has publication-open-modes.
  PackageActionResult OpenBottle(const RuntimeInstall& record, const ResolvedPaths& paths);
  // Repair: the profile and drive_c folders a bottle made before they were created (kProfileFolders,
  // kDriveFolders) lacks; logged, never a failure.
  void AddMissingBottleFolders(const RuntimeInstall& record, const ResolvedPaths& paths);
  // The title's shell admits Playden's data at any mode (publication-open-modes, and the title made from this kit).
  bool OpenModes(const RuntimeInstall& record, const ResolvedPaths& paths) const;
  bool OpenModes(const RuntimeInstall& record) const;
  bool ArtifactsMatch(const RuntimeInstall& record, const ResolvedPaths& paths) const;
  // One runtime content of the kit: a title variant's win/ files, the folder that holds them and the title's pointer.
  struct SharedRuntimeFolder;
  const SharedRuntimeFolder* SharedRuntime(const RuntimeInstall& record) const;
  // The title names a shared runtime folder (its runtime-root file is there).
  bool TitleSharesRuntime(const ResolvedPaths& paths) const;
  // The shared folder exists with Playden's marker and the kit's files: sizes and modes, or contents with hash. Files
  // that differ are replaced (temp, fsync, rename: a game running from the folder keeps the file it opened); a missing
  // folder is copied from the kit. Fails when the folder isn't Playden's or can't be written.
  PackageActionResult EnsureRuntime(const RuntimeInstall& record, const SharedRuntimeFolder& runtime, bool hash);
  bool WriteRuntimePointer(const ResolvedPaths& paths, const SharedRuntimeFolder& runtime) const;
  bool PublicationMatches(const RuntimeInstall& record, const ResolvedPaths& paths,
                          std::uint64_t* revision) const;
  bool SyncPath(const std::filesystem::path& path, bool directory) const;
  // Syncs every folder under root and, unless sync_files is false (files already synced
  // before a rename), every file.
  bool SyncTree(const std::filesystem::path& root, bool sync_files = true) const;
  bool SyncAncestors(const std::filesystem::path& directory) const;
  bool PublicationPathsSafe(const ProfilePublication& publication,
                            const PublicationPaths& paths) const;
  // The title's files; without win/ for a title that shares the runtime.
  std::vector<Mapping> TitleMappings(const RuntimeInstall& record, bool shared_runtime = false) const;
  // The file a title metadata mapping should hold instead of Playden's own (`expected`): the adopted
  // custom icon, or the title's own file when it is the player's art; nothing keeps Playden's.
  std::optional<std::filesystem::path> PlayerArtSource(const RuntimeInstall& record, const ResolvedPaths& paths,
                                                       const std::string& destination,
                                                       const std::string& expected_sha256) const;
  // Writes title-metadata/.installed with the hashes of the title's icon0.png and param.json, as
  // Playden just copied them. Logged, never a failure: without it nothing in the title is adopted.
  void RecordInstalledTitleArt(const RuntimeInstall& record, const ResolvedPaths& paths);
  // Copies the adopted extra sce_sys files into a freshly staged title.
  bool RestoreCustomTitleFiles(const RuntimeInstall& record, const ResolvedPaths& paths);
  std::vector<Mapping> TemplateMappings() const;
  PackageActionResult CopyMappings(const RuntimeInstall& record,
                                   const std::vector<Mapping>& mappings,
                                   const std::filesystem::path& staging,
                                   const std::filesystem::path& final,
                                   const std::string& stage_kind,
                                   const std::string& final_marker,
                                   const std::string& stage_text = {},
                                   const std::string& owner_text = {},
                                   const std::vector<std::pair<std::string, std::string>>& extra_files = {});

  VerifiedKitView kit_;
  PackageInstallPaths paths_;
  PackageInstallerOperations operations_;
  std::vector<std::string> shipped_recipe_ids_;
  std::function<bool(const RuntimeInstall&)> accept_recipe_;
  bool open_modes_ = false;
  bool share_runtime_ = false;
  mutable std::map<std::string, std::shared_ptr<SharedRuntimeFolder>> shared_runtimes_;  // by variant id
  // Full passes over the kit's file list (KitListPasses).
  mutable std::size_t kit_list_passes_ = 0;
  bool view_consistent_ = false;
};

}  // namespace playden::runtime
