// CosmeticsDisabler 0.7.0 - keeps cosmetics away from chosen viewers (console platforms, opted-in players), with backed-up
// structure and item skin strips and an apply guard.
//
// Blocking (per viewer, the server's own data is never changed):
//   * UActorChannel.ReplicateActor               structure skins and held-weapon skins blanked for a blocked viewer's connection
//   * UNetDriver.ProcessRemoteFunctionForChannelPrivate  skin change multicasts not sent to a blocked viewer
//   * UPrimalInventoryComponent.ServerRequestItems / UPrimalItem.GetItemNetInfo / AShooterPlayerController.ClientAddActorItem
//                                                item skins blanked in the copies sent to a blocked viewer
//
// Commands (console + RCON; everything runs on the game thread, a slice per one-second timer tick):
//   CosmeticsDisabler.Scan                 counts structures with an official or custom skin
//   CosmeticsDisabler.Strip                DRY RUN: reports what would be stripped, changes nothing
//   CosmeticsDisabler.Strip confirm        strips (needs EnableStrip=true and a finished dry run this session);
//                                          every change is written to backups/strip-<time>.jsonl first
//   CosmeticsDisabler.Restore [file]       puts the skins from a backup file back (lists backups without a file)
//   CosmeticsDisabler.Status / .Reload
//
// Player chat commands (off unless enabled in config.json; names are configurable):
//   /hideskins, /showskins   a player hides skins for themselves, or turns them back on where PlayersMayUnblock allows it
//                            (word: structures or items; needs a relog); kept in hidden_skins_players.json or the database
//   CosmeticsDisabler.ResetPlayer <EOS ID>   admin: forgets that player's choice
//   CosmeticsDisabler.StripTribe <tribe id> [confirm]   admin: report, then strip, one tribe's structure skins (needs
//                            EnableStrip for confirm; no cooldown; backup strip-tribe<id>-<time>.jsonl)
//   /stripskins [confirm]    report, then strip, the skins on the caller's own tribe's structures (backup per tribe,
//                            cooldown per tribe; undo with CosmeticsDisabler.Restore strip-tribe<id>-<time>.jsonl)
//
// Optional (see config.json):
//   FilterItems / FilterItemCustomData  blank item skins in the data sent to clients (server items untouched);
//                                       fixes icons and armor, not a weapon model (the skin swaps the weapon class)
//   BlockSkinApply                      refuse new structure skins (SetStructureSkin) and item skins (UseItemOntoItem)
//   StripOnMapLoad / StripRepeat_Minutes  run the structure strip automatically
//   StripItemsOnEntry                   blank the skin before an item is built from net data (transmitter, vault,
//                                       obelisk, drop); weapon skins swap the weapon class, so it must be early
//   StripSavedItems                     remove skins from items loaded from the save, only when the owner's team
//                                       is a player or tribe (>= 50000), so NPC gear (Thralls, pirates) is left alone
//   BackupStrippedItems                 write item recovery records before removing a skin
//
// Stripping removes the skin with SetStructureSkin(null, 0, 0), the same call another operator ran on
// 1,766 structures at 50 per second. The structure itself is untouched.

#include "API/ARK/Ark.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <algorithm>
#include <optional>
#include <array>
#include <atomic>
#include <string>
#include <cctype>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "CosmeticsLogic.h"
#include "Database.h"   // MariaDB Connector/C wrapper + worker thread (used only with PlayerPreferenceStorage "Database")
#include "PluginGuards.h"

#include <memory>

// Installs the per-viewer hooks the current settings need (defined after the hooks).
void EnsureChannelHook();

#ifndef PROJECT_NAME
#define PROJECT_NAME "CosmeticsDisabler"
#endif

namespace
{
	using namespace CosmeticsLogic;

	constexpr const char* kReloadCommand = PROJECT_NAME ".Reload";
	constexpr const char* kScanCommand = PROJECT_NAME ".Scan";
	constexpr const char* kStripCommand = PROJECT_NAME ".Strip";
	constexpr const char* kRestoreCommand = PROJECT_NAME ".Restore";
	constexpr const char* kStatusCommand = PROJECT_NAME ".Status";
	constexpr const char* kStripTribeCommand = PROJECT_NAME ".StripTribe";
	constexpr const char* kResetPlayerCommand = PROJECT_NAME ".ResetPlayer";
	constexpr const char* kTimerId = PROJECT_NAME "_Timer";

	const char* const kHookItemNetInfo = "UPrimalItem.GetItemNetInfo(bool)";
	// Verified in the offsets cache (AsaApiCache98.9). Not declared in the API headers, so hooked by hand.
	const char* const kHookInitFromNetInfo = "UPrimalItem.InitFromNetInfo(FItemNetInfo&,UWorld*)";
	const char* const kHookUseItemOntoItem = "UPrimalItem.UseItemOntoItem(UPrimalItem*,int,AShooterPlayerController*)";
	const char* const kHookLoadedFromSave = "UPrimalItem.InventoryLoadedFromSaveGame()";
	const char* const kLevelActorsField = "ULevel.Actors2";
	constexpr const char* kPluginVersion = "0.7.0";
	const char* const kReplicatedSkinClassField = "APrimalStructure.ReplicatedStructureMySkinClass";
	const char* const kLocalSkinClassField = "APrimalStructure.StructureSkinClass";
	// Must match the offsets cache exactly: a name that is not in it makes AsaApi terminate the server (it
	// cannot be caught). The cache spells 64-bit integers "__int64"; "int64" crashed a test server.
	const char* const kSetSkinSymbol = "APrimalStructure.SetStructureSkin(TSubclassOf<APrimalStructure>,__int64,int)";

	Settings g_settings;
	detail::PlatformBlockLookup g_platform_blocks{ g_settings };
	bool g_alive = false;
	long long g_clock = 0;
	Counters g_counters;
	DetailBudget g_budget;
	long long g_window_start = 0;

	// A ServerRequestItems call in progress (game thread only): items built inside it go to this viewer.
	struct ItemRequest
	{
		bool active = false;
		bool console = true;     // viewer gets no skins (blocked platform, unread, test list or /hideskins)
	};
	ItemRequest g_request;

	// Per-connection platform and override, read once per connection (pruned when the connection is gone).
	// Direct-mapped caches are bounded and have no allocation on misses.
	template <typename Value, size_t Size>
	class ReplicationCache
	{
	public:
		Value* Find(uintptr_t key)
		{
			auto& slot = SlotFor(key);
			return slot.key == key && key ? &slot.value : nullptr;
		}

		void Store(uintptr_t key, Value value)
		{
			SlotFor(key) = {key, std::move(value)};
		}

		void Clear() { slots_.fill({}); }

		template <typename IsLive>
		size_t Count(IsLive is_live)
		{
			return std::count_if(slots_.begin(), slots_.end(),
				[&](auto& slot) { return slot.key && is_live(slot.value); });
		}

	private:
		struct Slot { uintptr_t key = 0; Value value{}; };
		static_assert(Size && (Size & (Size - 1)) == 0);

		Slot& SlotFor(uintptr_t key)
		{
			key ^= key >> 7;
			key ^= key >> 17;
			return slots_[key & (Size - 1)];
		}

		std::array<Slot, Size> slots_{};
	};

	struct ConnectionInfo
	{
		TWeakObjectPtr<UNetConnection> connection;
		int platform = -1;
		SkinGroups hidden = SkinGroups::None;   // hidden whatever the platform: TreatAsConsolePlayers, or chosen with /hideskins
		SkinGroups allowed = SkinGroups::None;  // kept on a blocked platform: AllowSkinsForPlayers
		bool opted_in = false;                  // hidden comes from /hideskins (for the log label)
	};
	ReplicationCache<ConnectionInfo, 512> g_connection_info;

	std::atomic<DWORD> g_game_thread{0};

	bool OnGameThread() { return g_game_thread.load() == GetCurrentThreadId(); }

	// ---- Run state (one structure run at a time) ----
	enum class Run { Idle, Scan, StripDry, StripApply, Restore };
	Run g_run = Run::Idle;
	size_t g_scan_level = 0;
	int g_scan_actor = 0;
	ScanResult g_scan_result;
	bool g_dry_run_done = false;          // a dry run finished this session (required before "confirm")
	std::ofstream g_item_backup;          // item entry journal, opened when the first item needs one
	std::string g_item_backup_name;
		bool g_item_backup_failed = false;    // could not open or write: item skins are not removed (logged once)
	std::string g_backup_name;
	bool g_backup_used = false;           // at least one batch was written
	uint64_t g_strip_run = 0;
	bool g_structure_backup_pending = false;

	struct PendingStructureStrip
	{
		TWeakObjectPtr<APrimalStructure> target;
		TWeakObjectPtr<UClass> skin;
		int team;
		BackupEntry record;
	};
	std::vector<PendingStructureStrip> g_structure_batch;

	struct PendingItemStrip
	{
		TWeakObjectPtr<UPrimalItem> target;
		TWeakObjectPtr<UClass> skin;
		ItemBackupEntry record;
	};
	constexpr size_t kSavedItemBatchLimit = 1024;
	constexpr size_t kSavedItemQueueLimit = 16384;
	std::deque<PendingItemStrip> g_saved_item_batch;
	std::string g_saved_item_backup_name;
	size_t g_saved_items_skipped = 0;
	bool g_saved_item_backup_pending = false;
	CosmeticsDb::GameQueue g_backup_results;
	bool g_internal_skin_call = false;    // the plugin itself is calling SetStructureSkin (the guard lets it through)
	std::unordered_map<uintptr_t, long long> g_last_apply_notice;   // player controller -> clock + 1 of the last notice
	long long g_next_auto_strip = -1;     // clock value of the next automatic strip (-1 = not scheduled yet)

	// ---- Player commands ----
	PlayerChoices g_optin;                                  // /hideskins and /showskins choices (hidden_skins_players.json)
	int g_scope_team = 0;                               // 0 = whole map; else a player strip limited to this team
	std::string g_scope_requester;                      // EOS ID of the player who started the scoped run
	std::unordered_map<int, long long> g_player_report_time;   // team -> epoch seconds of its last report
	std::unordered_map<int, long long> g_player_strip_time;    // team -> epoch seconds of its last confirmed strip
	bool g_scope_admin = false;                         // the scoped run was started by StripTribe (admin), not a player
	std::unordered_map<int, long long> g_admin_report_time;    // team -> epoch seconds of its last StripTribe report
	std::string g_command_caller;                       // EOS ID of the admin running a console command ("" = RCON)
	// PlayerPreferenceStorage "Database": the table is read on a worker thread; results come back through g_db_results
	// and are applied on the game thread by the timer. g_optin stays the in-memory copy that InfoFor reads.
	std::unique_ptr<CosmeticsDb::DbWorker> g_db;
	PreferenceDb g_db_config;                           // config the running worker was started with
	CosmeticsDb::GameQueue g_db_results;
	long long g_optin_write_seq = 0;                    // bumped on every local change; older table reads are dropped
	long long g_next_db_refresh = 0;
	std::unordered_map<std::string, long long> g_unsaved_choices;   // changed by the plugin or an admin: EOS ID -> clock of the next save try
	// Automatic block (AutoReblock_Seconds): players who turned structure skins on and keep dropping out right after joining.
	struct WatchedSession
	{
		TWeakObjectPtr<UNetConnection> connection;
		double last_receive_time = 0;   // UNetConnection.LastReceiveTime, moves while the client is there
	};
	ShortSessionGuard g_short_sessions;
	std::unordered_map<std::string, WatchedSession> g_watched_sessions;   // by EOS ID, lower case
	struct Notice
	{
		std::string eos_id, text;
		long long due = 0;
	};
	std::vector<Notice> g_notices;                      // messages to players who are still loading in
	bool g_db_loaded = false;                           // the table has been read at least once
	bool g_db_has_choice_column = true;                   // false: old table that could not be upgraded, stores "hide all" only
	bool g_db_failing = false;                          // last database job failed (logged once until it recovers)
	// Everything registered with the API (PluginGuards.h): clearing an entry removes it. The optional hooks
	// EnsureChannelHook installs are separate HookGuards (g_channel_hook, g_rpc_hook, ...).
	struct Registrations
	{
		std::vector<PluginGuards::HookGuard> hooks;       // always-installed hooks (an entry is empty if that one failed)
		std::vector<PluginGuards::Registration> commands; // admin console + RCON commands and the timer
		std::vector<PluginGuards::Registration> chat;     // player chat commands, per config at load (a reload does not re-register)
	};
	std::unique_ptr<Registrations> g_registrations;    // created in Plugin_Init, destroyed in Plugin_Unload

	std::vector<BackupEntry> g_restore_entries;
	size_t g_restore_next = 0;
	long long g_restore_done = 0, g_restore_missing = 0, g_restore_conflict = 0, g_restore_skipped = 0, g_restore_failed = 0;

	// ------------------------------------------------------------------------------------------
	// Helpers
	// ------------------------------------------------------------------------------------------

	std::string ClassName(UClass* cls)
	{
		if (cls == nullptr)
			return "(null)";
		return cls->NameField().ToString().ToString();
	}

	// FItemNetInfo carries the mod cosmetic id, but AsaApi's header does not list it; the keys are in the offsets cache.
	long long& NetModSkinId(FItemNetInfo* info)
	{
		return *GetNativePointerField<long long*>(info, "FItemNetInfo.CustomCosmeticModSkinReplacementID");
	}

	int& NetModSkinVariant(FItemNetInfo* info)
	{
		return *GetNativePointerField<int*>(info, "FItemNetInfo.CustomCosmeticModSkinVariantID");
	}

	std::string ClassNameOfObject(void* object)
	{
		if (object == nullptr)
			return "(null)";
		return ClassName(reinterpret_cast<UObject*>(object)->ClassField());
	}

	// Actor whose inventory holds the item (player body, tame, NPC, storage), or null if not known yet.
	AActor* OwnerActor(UPrimalItem* item)
	{
		if (item == nullptr)
			return nullptr;
		UPrimalInventoryComponent* inventory = item->OwnerInventoryField().Get();
		return inventory != nullptr ? inventory->OwnerPrivateField() : nullptr;
	}

	std::string ClassPath(UClass* cls)
	{
		if (cls == nullptr)
			return "";
		FString path;
		cls->GetPathName(nullptr, path);
		return path.ToString();
	}

	// The skin classes are not in the API headers, so they are read by name from the offsets cache.
	UClass*& ReplicatedSkinClass(APrimalStructure* s) { return *GetNativePointerField<UClass**>(s, kReplicatedSkinClassField); }
	UClass*& LocalSkinClass(APrimalStructure* s) { return *GetNativePointerField<UClass**>(s, kLocalSkinClassField); }

	struct SkinState
	{
		UClass* cls = nullptr;
		__int64 id = 0;
		int variant = 0;
		std::string class_name = "(null)";
		SkinKind kind = SkinKind::None;
	};

	SkinState ReadSkin(APrimalStructure* s)
	{
		SkinState st;
		st.cls = ReplicatedSkinClass(s);
		if (st.cls == nullptr)
			st.cls = LocalSkinClass(s);
		st.id = s->MyCustomCosmeticStructureSkinIDField();
		st.variant = s->MyCustomCosmeticStructureSkinVariantIDField();
		st.class_name = ClassName(st.cls);
		st.kind = ClassifySkin(st.class_name, st.id);
		return st;
	}

	bool CallSetSkin(APrimalStructure* s, UClass* cls, __int64 id, int variant)
	{
		TSubclassOf<APrimalStructure> skin;
		skin.uClass = cls;
		struct RestoreInternal
		{
			bool previous = std::exchange(g_internal_skin_call, true);
			~RestoreInternal() { g_internal_skin_call = previous; }
		} restore_internal;
		return NativeCall<bool, TSubclassOf<APrimalStructure>&, __int64, int>(s, kSetSkinSymbol, skin, id, variant);
	}

	std::string BackupDir()
	{
		return AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/" PROJECT_NAME "/backups";
	}

	long long NowSeconds()
	{
		return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	}

	std::string OptInPath()
	{
		return AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/" PROJECT_NAME "/hidden_skins_players.json";
	}

	long long g_next_optin_try = 0;
	bool g_optin_unreadable = false;   // the choices file is there but could not be read; nothing is saved over it

	// A missing file is an empty list. A damaged one is logged, kept as .bad and treated as empty. One that is there but
	// cannot be opened (or put aside) is left alone: the list in memory stays, and reading it is tried again (DbTick).
	void LoadOptIn()
	{
		const bool was_unreadable = std::exchange(g_optin_unreadable, false);
		std::error_code ec;
		std::ifstream file(OptInPath());
		if (!file.is_open())
		{
			const bool there = std::filesystem::exists(OptInPath(), ec);
			if (!there && !ec)
			{
				g_optin.Clear();
				return;
			}
			g_optin_unreadable = true;
			if (!was_unreadable)
				Log::GetLog()->error("{} is there but cannot be opened; choices cannot be changed until it can (retrying every {} s)", OptInPath(),
					g_settings.database_refresh_seconds);
			return;
		}
		try
		{
			g_optin = ChoicesFromJson(nlohmann::json::parse(file, nullptr, true, true));
			Log::GetLog()->info("Hidden-skins players loaded: {}", g_optin.Size());
		}
		catch (const std::exception& e)
		{
			file.close();
			std::filesystem::rename(OptInPath(), OptInPath() + ".bad", ec);
			g_optin_unreadable = static_cast<bool>(ec);
			if (!g_optin_unreadable)
				g_optin.Clear();
			if (!was_unreadable || !g_optin_unreadable)
				Log::GetLog()->error("{} is not readable ({}); {}", OptInPath(), e.what(),
					g_optin_unreadable ? "it could not be kept as .bad either, so choices cannot be changed" : "kept as .bad, starting with an empty list");
		}
	}

	bool SaveOptIn()
	{
		if (g_optin_unreadable)
			return false;
		std::error_code ec;
		std::filesystem::create_directories(std::filesystem::path(OptInPath()).parent_path(), ec);
		const std::string temp = OptInPath() + ".tmp";
		{
			std::ofstream out(temp, std::ios::out | std::ios::trunc);
			if (!out.is_open())
				return false;
			out << ChoicesToJson(g_optin).dump(2) << '\n';
			out.flush();
			if (!out.good())
				return false;
		}
		std::filesystem::rename(temp, OptInPath(), ec);
		return !ec;
	}

	std::string MapLabel()
	{
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		if (world == nullptr)
			return {};
		FString name;
		world->GetMapName(&name);
		std::string map = name.ToString();
		if (map.size() > 3 && map.compare(map.size() - 3, 3, "_WP") == 0)
			map.resize(map.size() - 3);
		return map;
	}

	bool PreferencesInDatabase()
	{
		return g_settings.enable_player_hide_commands && g_settings.preferences_in_database;
	}

	// Called from worker jobs (worker thread): reports a database failure or recovery once, on the game thread.
	void PostDbOutcome(bool ok, const std::string& what, const std::string& error)
	{
		g_db_results.Post([ok, what, error]
		{
			if (!ok && !g_db_failing)
				Log::GetLog()->error("Player preferences database: {} failed: {} (retrying every {} s)", what, error, g_settings.database_refresh_seconds);
			else if (ok && g_db_failing)
				Log::GetLog()->info("Player preferences database: working again");
			g_db_failing = !ok;
		});
	}

	// Reads the whole table (only opted-in players are in it, so it stays small) and replaces the in-memory list,
	// unless a player changed their choice here after the read was queued (then the next read picks it up).
	void RefreshPreferences()
	{
		if (!g_db)
			return;
		const long long seq = g_optin_write_seq;
		g_db->Post([seq, table = g_db_config.table](CosmeticsDb::Db& db)
		{
			constexpr unsigned int kUnknownColumn = 1054, kNoSuchTable = 1146;
			bool has_choice_column = true;
			auto rows = db.Query(SqlSelectPreferences(table, true));
			if (!rows && db.LastErrorCode() == kNoSuchTable && db.Exec(SqlCreatePreferenceTable(table)) >= 0)
				rows = db.Query(SqlSelectPreferences(table, true));
			if (!rows && db.LastErrorCode() == kUnknownColumn)
			{
				// A table made by an older version. Another server may add the column at the same moment, so the read decides.
				std::string alter_error;
				if (db.Exec(SqlAddChoiceColumn(table)) < 0)
					alter_error = db.LastError();
				rows = db.Query(SqlSelectPreferences(table, true));
				if (!rows && db.LastErrorCode() == kUnknownColumn)
				{
					has_choice_column = false;
					rows = db.Query(SqlSelectPreferences(table, false));
					g_db_results.Post([alter_error, table]
					{
						if (g_db_has_choice_column)
							Log::GetLog()->error("Player preferences database: could not add the choice column ({}). Hiding all skins still works; hiding one group "
								"and turning blocked skins on do not until this is run on the database: {}", alter_error, SqlAddChoiceColumn(table));
					});
				}
			}
			if (!rows)
			{
				PostDbOutcome(false, "reading the table", db.LastError());
				return;
			}
			PlayerChoices fresh;
			for (const auto& row : *rows)
				if (!row.empty() && row[0])
					fresh.Set(*row[0], row.size() > 1 && row[1] ? ChoiceFromText(*row[1]).value_or(kHideAll) : kHideAll);
			PostDbOutcome(true, "", "");
			g_db_results.Post([seq, has_choice_column, fresh = std::move(fresh)]
			{
				if (!g_db)
					return;
				g_db_has_choice_column = has_choice_column;
				if (seq != g_optin_write_seq || !g_unsaved_choices.empty())
					return;
				if (!g_db_loaded || fresh.Size() != g_optin.Size())
					Log::GetLog()->info("Hidden-skins players (database): {}", fresh.Size());
				g_optin = fresh;
				// Players who joined before the first read are looked up again, now with their choice.
				if (!g_db_loaded)
					g_connection_info.Clear();
				g_db_loaded = true;
			});
		});
	}

	void StopPreferenceDb()
	{
		if (g_db)
		{
			g_db->Stop();   // finishes queued jobs; each is bounded by the 5 s connect/read/write timeouts
			g_db.reset();
		}
		g_db_results.Clear();
		g_unsaved_choices.clear();
		g_db_loaded = false;
		g_db_has_choice_column = true;
		g_db_failing = false;
	}

	// Starts (or keeps) the worker for the configured database; creates the table if it does not exist.
	void StartPreferenceDb()
	{
		if (g_db && g_db_config == g_settings.db)
			return;
		StopPreferenceDb();
		g_db_config = g_settings.db;
		CosmeticsDb::DbConfig cfg;
		cfg.host = g_db_config.host;
		cfg.port = static_cast<unsigned int>(g_db_config.port);
		cfg.user = g_db_config.user;
		cfg.password = g_db_config.password;
		cfg.database = g_db_config.name;
		cfg.ssl = g_db_config.ssl;
		g_db = std::make_unique<CosmeticsDb::DbWorker>(cfg);
		g_db->Start();
		const std::string create = SqlCreatePreferenceTable(g_db_config.table);
		g_db->Post([create](CosmeticsDb::Db& db)
		{
			if (db.Exec(create) < 0)
				PostDbOutcome(false, "creating the table", db.LastError());
		});
		g_optin.Clear();
		RefreshPreferences();
		g_next_db_refresh = g_clock + g_settings.database_refresh_seconds;
		Log::GetLog()->info("Player preferences: database {}:{}/{} table {}", g_db_config.host, g_db_config.port, g_db_config.name, g_db_config.table);
	}

	// At load and on Reload: the file, or the database.
	void LoadPreferences()
	{
		if (PreferencesInDatabase())
		{
			g_optin_unreadable = false;
			StartPreferenceDb();
			return;
		}
		StopPreferenceDb();
		g_next_optin_try = g_clock + g_settings.database_refresh_seconds;
		LoadOptIn();
	}

	// A choice changed without the player asking (automatic block, ResetPlayer): memory first, storage on the next tick.
	bool ChoicesReadable()
	{
		return PreferencesInDatabase() ? g_db_loaded : !g_optin_unreadable;
	}

	void SetChoiceLater(const std::string& eos_id, const SkinChoice& choice)
	{
		if (!g_optin.Set(eos_id, choice))
			return;
		++g_optin_write_seq;
		g_unsaved_choices[ToLower(eos_id)] = g_clock;
	}

	// Failed saves stay queued, and table reads are ignored meanwhile, so an outage cannot bring the old choice back.
	void SaveChoicesTick()
	{
		const long long retry = g_clock + g_settings.database_refresh_seconds;
		if (!PreferencesInDatabase())
		{
			const bool due = std::any_of(g_unsaved_choices.begin(), g_unsaved_choices.end(), [](const auto& entry) { return entry.second <= g_clock; });
			if (!due)
				return;
			if (SaveOptIn())
			{
				g_unsaved_choices.clear();
				return;
			}
			Log::GetLog()->error("Could not write {} (retrying every {} s)", OptInPath(), g_settings.database_refresh_seconds);
			for (auto& [id, next] : g_unsaved_choices)
				next = retry;
			return;
		}
		if (!g_db)
			return;
		constexpr long long kSaving = (std::numeric_limits<long long>::max)();
		for (auto& [id, next] : g_unsaved_choices)
		{
			const SkinChoice choice = g_optin.Get(id);
			if (next > g_clock || !CanStoreChoice(choice, g_db_has_choice_column))
				continue;
			next = kSaving;
			const std::string sql = SqlSetPreference(g_db_config.table, id, choice, MapLabel(), g_db_has_choice_column);
			g_db->Post([sql, id, choice](CosmeticsDb::Db& db)
			{
				const bool ok = db.Exec(sql) >= 0;
				PostDbOutcome(ok, "saving a choice", ok ? "" : db.LastError());
				g_db_results.Post([ok, id, choice]
				{
					++g_optin_write_seq;   // a read queued before this save is out of date
					const auto entry = g_unsaved_choices.find(id);
					if (entry == g_unsaved_choices.end() || !(g_optin.Get(id) == choice))
						return;
					if (ok)
						g_unsaved_choices.erase(entry);
					else
						entry->second = g_clock + g_settings.database_refresh_seconds;
				});
			});
		}
	}

	void DbTick()
	{
		if (g_optin_unreadable && g_clock >= g_next_optin_try)
		{
			g_next_optin_try = g_clock + g_settings.database_refresh_seconds;
			LoadOptIn();
			if (!g_optin_unreadable)
				g_connection_info.Clear();   // everyone online is looked up again, now with their choice
		}
		g_db_results.Drain();
		SaveChoicesTick();
		if (g_db && g_clock >= g_next_db_refresh)
		{
			g_next_db_refresh = g_clock + g_settings.database_refresh_seconds;
			RefreshPreferences();
		}
	}

	Settings LoadSettings()
	{
		const std::string path = AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/" PROJECT_NAME "/config.json";
		std::ifstream file(path);
		if (!file.is_open())
			throw std::runtime_error("cannot open " + path);

		nlohmann::json root;
		try
		{
			root = nlohmann::json::parse(file, nullptr, true, true);
		}
		catch (const nlohmann::json::exception& error)
		{
			throw std::runtime_error(std::string("config.json is not valid JSON: ") + error.what());
		}
		Settings parsed = ParseSettings(root);
		for (const auto& [old_name, new_name] : RenamedKeysInUse(root))
			Log::GetLog()->warn("config.json: {} was renamed to {} in 0.7; the old name still works, rename it when convenient", old_name, new_name);
		const std::vector<std::string> retired = RetiredKeysInUse(root);
		if (!retired.empty())
		{
			std::string keys;
			for (const std::string& key : retired)
				keys += (keys.empty() ? "" : ", ") + key;
			Log::GetLog()->info("config.json: {} no longer used (the probes were removed in 0.7) and can be deleted", keys);
		}
		return parsed;
	}

	std::string g_config_error;   // set while running on SafeFallbackSettings (config.json could not be read at load)

	void ApplySettings(Settings settings)
	{
		g_platform_blocks = detail::PlatformBlockLookup(settings);
		g_settings = std::move(settings);
	}

	bool ReloadSettings(std::string& error)
	{
		try
		{
			ApplySettings(LoadSettings());
			if (!g_config_error.empty())
				Log::GetLog()->info("config.json loaded again; the fallback settings are no longer used");
			g_config_error.clear();
			g_budget.Reset(g_settings.max_detail_lines_per_summary);
			g_item_backup_failed = false;   // a reload tries the item backup file again
			g_connection_info.Clear();      // the player lists may have changed
			return true;
		}
		catch (const std::exception& e)
		{
			error = e.what();
			return false;
		}
	}

	// Every SummaryInterval_Seconds: the Status counters and the per-event log limit start again.
	void FinishSummaryWindow()
	{
		g_counters.Clear();
		g_last_apply_notice.clear();
		g_budget.Reset(g_settings.max_detail_lines_per_summary);
		g_window_start = g_clock;
	}

	// ------------------------------------------------------------------------------------------
	// Scan / Strip (structures in the loaded world, a slice per timer tick)
	// ------------------------------------------------------------------------------------------

	class BackupWriter
	{
	public:
		using Job = std::function<void()>;

		void Submit(Job job)
		{
			{
				std::lock_guard lock(mutex_);
				if (!worker_.joinable())
					worker_ = std::jthread([this](std::stop_token stop) { Run(stop); });
				jobs_.push_back(std::move(job));
			}
			wake_.notify_one();
		}

		bool TakeFailure() { return failed_.exchange(false); }

		void Finish()
		{
			if (worker_.joinable())
			{
				worker_.request_stop();
				worker_.join();
			}
		}

	private:
		void Run(std::stop_token stop)
		{
			for (;;)
			{
				Job job;
				{
					std::unique_lock lock(mutex_);
					if (!wake_.wait(lock, stop, [this] { return !jobs_.empty(); }))
						return;
					job = std::move(jobs_.front());
					jobs_.pop_front();
				}
				try { job(); }
				catch (...) { failed_.store(true); }
			}
		}

		std::mutex mutex_;
		std::atomic<bool> failed_{false};
		std::condition_variable_any wake_;
		std::deque<Job> jobs_;
		std::jthread worker_;
	};
	BackupWriter g_backup_writer;

	// Only acknowledged writes may mutate game state. The worker receives copied backup
	// records and the completion is applied on the next game-thread timer.
	template <typename Entry, typename Serialize, typename Complete>
	void SubmitBackup(std::string path, std::vector<Entry> entries, Serialize serialize, Complete complete)
	{
		g_backup_writer.Submit([path = std::move(path), entries = std::move(entries), serialize, complete = std::move(complete)]() mutable
		{
			std::string error;
			try
			{
				std::filesystem::create_directories(std::filesystem::path(path).parent_path());
				std::ofstream file(path, std::ios::app | std::ios::binary);
				for (const auto& entry : entries)
					file << serialize(entry) << '\n';
				file.close();
				if (!file)
					error = "cannot write " + path;
			}
			catch (const std::exception& e)
			{
				error = e.what();
			}
			g_backup_results.Post([complete = std::move(complete), error = std::move(error)]() mutable { complete(error); });
		});
	}

	void NameStructureBackup()
	{
		g_backup_name = g_scope_team != 0 ? TribeBackupName(g_scope_team, NowSeconds())
			: "strip-" + std::to_string(NowSeconds()) + ".jsonl";
		g_backup_used = false;
	}

	// The net-info hook must decide before native construction chooses the item's template.
	// Leave the item untouched if its backup cannot be written and flushed during this call.
	bool WriteEntryBackup(const ItemBackupEntry& entry)
	{
		if (!g_settings.backup_stripped_items)
			return true;
		if (g_item_backup_failed)
			return false;
		if (!g_item_backup.is_open())
		{
			std::error_code ec;
			std::filesystem::create_directories(BackupDir(), ec);
			g_item_backup_name = "items-" + std::to_string(NowSeconds()) + "-entry.jsonl";
			g_item_backup.clear();
			g_item_backup.open(BackupDir() + "/" + g_item_backup_name, std::ios::app);
		}
		g_item_backup << ItemBackupLine(entry) << '\n';
		g_item_backup.flush();
		if (g_item_backup)
			return true;
		g_item_backup.close();
		g_item_backup_failed = true;
		Log::GetLog()->error("Item entry backup failed; entry skins will stay in place until plugin config is reloaded");
		return false;
	}

	// Tells a player (found by EOS ID) something; false when they are no longer online.
	bool NotifyPlayer(const std::string& eos_id, const std::string& text)
	{
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		if (world == nullptr || eos_id.empty())
			return false;
		for (auto& weak : world->PlayerControllerListField())
		{
			APlayerController* controller = weak.Get();
			if (controller == nullptr || !controller->IsA(AShooterPlayerController::GetPrivateStaticClass()))
				continue;
			auto* shooter = static_cast<AShooterPlayerController*>(controller);
			if (ToLower(AsaApi::GetApiUtils().GetEOSIDFromController(shooter).ToString()) != ToLower(eos_id))
				continue;
			AsaApi::GetApiUtils().SendServerMessage(shooter, FColorList::Green, "{}", text);
			return true;
		}
		return false;
	}

	void NoticeTick()
	{
		std::erase_if(g_notices, [](const Notice& notice)
		{
			if (notice.due > g_clock)
				return false;
			NotifyPlayer(notice.eos_id, notice.text);
			return true;
		});
	}

	// Notes when each watched client was last heard from. A crashed client goes silent at once, while its connection stays
	// open on the server until it times out, so the time of the disconnect would make every session look longer.
	void SessionTick()
	{
		for (auto entry = g_watched_sessions.begin(); entry != g_watched_sessions.end();)
		{
			auto& [id, watched] = *entry;
			UNetConnection* connection = watched.connection.Get();
			if (connection == nullptr)
			{
				entry = g_watched_sessions.erase(entry);
				continue;
			}
			const double heard = *GetNativePointerField<double*>(connection, "UNetConnection.LastReceiveTime");
			if (heard != watched.last_receive_time)
			{
				watched.last_receive_time = heard;
				g_short_sessions.Heard(id, g_clock);
			}
			++entry;
		}
		if (g_clock % 60 == 0)
			g_short_sessions.Prune(g_clock);
	}

	// A player with structure skins turned on by their own choice has a connection. Blocks them again when their last sessions
	// all ended right after joining. Returns true when it did.
	bool ReblockAfterShortSessions(const std::string& eos_id, UNetConnection* connection, int platform)
	{
		if (g_settings.auto_reblock_seconds <= 0)
			return false;
		const std::string id = ToLower(eos_id);
		WatchedSession& watched = g_watched_sessions[id];
		if (watched.connection.Get() == connection)
			return false;   // same session, looked up again (Reload, full cache)
		watched = WatchedSession{ GetWeakReference(connection), 0 };
		if (!g_short_sessions.Join(id, g_clock, g_settings.auto_reblock_seconds))
			return false;
		SkinChoice choice = g_optin.Get(id);
		choice.show = Without(choice.show, SkinGroups::Structures);
		SetChoiceLater(id, choice);
		g_watched_sessions.erase(id);
		g_short_sessions.Forget(id);
		Log::GetLog()->info("Structure skins blocked again for {} (connection platform {}): {} sessions in a row ended within {} s of joining", eos_id,
			ConnectionPlatformLabel(platform), ShortSessionGuard::kSessionsInARow, g_settings.auto_reblock_seconds);
		g_notices.push_back(Notice{ id, "Structure skins were turned off for you: you dropped out right after joining " + std::to_string(ShortSessionGuard::kSessionsInARow)
			+ " times in a row, which can be a crash caused by skins. Use " + g_settings.show_skins_command + " structures to turn them on again.", g_clock + 45 });
		return true;
	}

	// End of a player strip run (finished or stopped): tell the player and update the per-tribe state.
	void FinishScopedRun(bool aborted, const std::string& why)
	{
		const int team = g_scope_team;
		const std::string requester = g_scope_requester;
		const bool apply = g_run == Run::StripApply;
		const std::string backup_name = g_backup_name;
		const bool backup_used = g_backup_used;
		std::string message;
		if (g_scope_admin)
		{
			// StripTribe: no player cooldown; the reply goes to the admin who ran it (console) and the log.
			if (aborted)
				message = "CosmeticsDisabler: tribe " + std::to_string(team) + " strip stopped: " + why;
			else if (!apply)
			{
				if (g_scan_result.would_strip > 0)
					g_admin_report_time[team] = NowSeconds();
				message = "CosmeticsDisabler: tribe " + std::to_string(team) + " report: " + std::to_string(g_scan_result.would_strip)
					+ " structures with a skin (" + std::to_string(g_scan_result.custom) + " custom, " + std::to_string(g_scan_result.official)
					+ " official)" + (g_scan_result.would_strip > 0 ? ". Run " + std::string(kStripTribeCommand) + " " + std::to_string(team)
					+ " confirm within 10 minutes to remove them" : "");
			}
			else
			{
				g_admin_report_time.erase(team);
				message = "CosmeticsDisabler: tribe " + std::to_string(team) + ": skins removed from " + std::to_string(g_scan_result.stripped)
					+ " structures" + (g_scan_result.strip_failed > 0 ? " (" + std::to_string(g_scan_result.strip_failed) + " could not be changed)" : "")
					+ (backup_used ? ", backup " + backup_name + " (undo with " + kRestoreCommand + " " + backup_name + ")" : "");
			}
			Log::GetLog()->info("{}", message);
			NotifyPlayer(requester, message);
			g_scope_team = 0;
			g_scope_requester.clear();
			g_scope_admin = false;
			return;
		}
		if (aborted)
		{
			message = "Skin strip stopped: " + why + ". Nothing further was changed.";
		}
		else if (!apply)
		{
			if (g_scan_result.would_strip == 0)
			{
				message = "Your tribe's structures have no skins to remove.";
			}
			else
			{
				g_player_report_time[team] = NowSeconds();
				message = "Report: " + std::to_string(g_scan_result.would_strip) + " of your tribe's structures have a skin ("
					+ std::to_string(g_scan_result.custom) + " custom, " + std::to_string(g_scan_result.official) + " official). Type "
					+ g_settings.strip_skins_command + " confirm within 10 minutes to remove them. The structures stay as they are.";
			}
		}
		else
		{
			g_player_strip_time[team] = NowSeconds();
			g_player_report_time.erase(team);
			message = "Skins removed from " + std::to_string(g_scan_result.stripped) + " structures"
				+ (g_scan_result.strip_failed > 0 ? " (" + std::to_string(g_scan_result.strip_failed) + " could not be changed)" : "")
				+ ".";
		}
		Log::GetLog()->info("Player strip (team {}, {}): {}{}", team, apply ? "confirmed" : "report", message,
			backup_used ? " backup " + backup_name : "");
		NotifyPlayer(requester, message);
		g_scope_team = 0;
		g_scope_requester.clear();
		g_scope_admin = false;
	}

	void FinishRun(const char* what)
	{
		Log::GetLog()->info("{} finished (scope: {})\n{}", what, g_scope_team == 0 ? std::string("whole map") : "team " + std::to_string(g_scope_team),
			FormatScan(g_scan_result));
		if (g_run == Run::StripDry && g_scope_team == 0)
			g_dry_run_done = true;
		if (g_run == Run::StripApply && g_backup_used)
			Log::GetLog()->info("Backup: {}/{}  (undo with {} {})", BackupDir(), g_backup_name, kRestoreCommand, g_backup_name);
		if (g_scope_team != 0)
			FinishScopedRun(false, "");
		g_run = Run::Idle;
	}

	void AbortRun(const std::string& why)
	{
		++g_strip_run;
		g_structure_batch.clear();
		g_structure_backup_pending = false;
		Log::GetLog()->error("Run stopped: {}", why);
		if (g_scope_team != 0)
			FinishScopedRun(true, why);
		g_run = Run::Idle;
	}

	// Returns false when the strip budget for this tick is used up (the actor is NOT consumed then).
	bool HandleStructure(APrimalStructure* structure, int& strip_budget)
	{
		// A player strip only looks at structures of the caller's own team.
		if (g_scope_team != 0 && !InPlayerStripScope(structure->TargetingTeamField(), g_scope_team))
			return true;
		const SkinState skin = ReadSkin(structure);
		const bool flag = structure->HasAppliedCustomCosmetic();
		const bool custom = skin.kind == SkinKind::Custom;
		// A player strip removes every skin kind (the operator's allow list still protects its classes).
		const bool strip = skin.kind != SkinKind::None
			&& (g_scope_team != 0 ? !IsAllowed(g_settings, skin.class_name) : ShouldStrip(g_settings, skin.kind, skin.class_name));

		// Budget used up: leave this structure for the next tick without counting anything yet,
		// so it is not counted twice.
		if (strip && g_run == Run::StripApply && strip_budget <= 0)
			return false;

		if (flag && !custom)
			++g_scan_result.flag_without_custom;
		if (!flag && custom)
			++g_scan_result.custom_without_flag;
		if (flag)
			++g_scan_result.flag_custom;

		if (skin.kind == SkinKind::None)
			return true;

		++g_scan_result.structures_with_skin;
		g_scan_result.structure_classes.Add(ClassNameOfObject(structure));
		if (custom)
		{
			++g_scan_result.custom;
			g_scan_result.custom_ids.Add(std::to_string(skin.id));
		}
		else
		{
			++g_scan_result.official;
			g_scan_result.official_classes.Add(skin.class_name);
		}

		if (!strip)
		{
			++g_scan_result.kept_allowed;
			return true;
		}
		if (g_run == Run::StripDry || g_run == Run::Scan)
		{
			if (g_run == Run::StripDry)
				++g_scan_result.would_strip;
			return true;
		}

		// StripApply: back up first, flush, then change.
		--strip_budget;
		BackupEntry entry;
		entry.structure_id = structure->StructureIDField();
		entry.structure_class = ClassNameOfObject(structure);
		entry.skin_class_name = skin.class_name;
		entry.skin_class_path = ClassPath(skin.cls);
		entry.skin_id = skin.id;
		entry.variant = skin.variant;
		g_structure_batch.push_back({GetWeakReference(structure), GetWeakReference(skin.cls),
			structure->TargetingTeamField(), std::move(entry)});
		return true;
	}

	void SubmitStructureBackup()
	{
		if (g_structure_batch.empty() || g_structure_backup_pending)
			return;
		std::vector<BackupEntry> records;
		records.reserve(g_structure_batch.size());
		for (const auto& strip : g_structure_batch)
			records.push_back(strip.record);

		g_structure_backup_pending = true;
		const auto run = g_strip_run;
		auto batch = std::exchange(g_structure_batch, {});
		SubmitBackup(BackupDir() + "/" + g_backup_name, std::move(records), BackupLine,
			[run, batch = std::move(batch)](const std::string& error) mutable
			{
				if (run != g_strip_run || g_run != Run::StripApply)
					return;
				g_structure_backup_pending = false;
				if (!error.empty())
				{
					AbortRun(error + "; this batch changed no structures");
					return;
				}
				g_backup_used = true;
				UWorld* world = AsaApi::GetApiUtils().GetWorld();
				for (auto& strip : batch)
				{
					auto* target = strip.target.Get();
					if (!world || !target || target->GetWorld() != world || target->TargetingTeamField() != strip.team ||
					    target->StructureIDField() != strip.record.structure_id)
					{
						++g_scan_result.strip_failed;
						continue;
					}
					const auto current = ReadSkin(target);
					const bool eligible = current.kind != SkinKind::None &&
						(g_scope_team != 0 ? !IsAllowed(g_settings, current.class_name)
							: ShouldStrip(g_settings, current.kind, current.class_name));
					if (!eligible || current.cls != strip.skin.Get() || current.class_name != strip.record.skin_class_name ||
					    current.id != strip.record.skin_id || current.variant != strip.record.variant)
					{
						++g_scan_result.strip_failed;
						continue;
					}
					CallSetSkin(target, nullptr, 0, 0);
					target = strip.target.Get();
					if (target && !ReplicatedSkinClass(target) && !LocalSkinClass(target) &&
					    target->MyCustomCosmeticStructureSkinIDField() == 0)
						++g_scan_result.stripped;
					else
						++g_scan_result.strip_failed;
				}
			});
	}

	void StepRun()
	{
		if (g_structure_backup_pending)
			return;
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		if (world == nullptr)
		{
			FinishRun("Run");
			return;
		}

		UClass* structure_class = APrimalStructure::GetPrivateStaticClass();
		int budget = g_settings.scan_actors_per_tick;
		int strip_budget = g_settings.strip_per_tick;
		auto& levels = world->LevelsField();

		while (budget > 0 && g_run != Run::Idle)
		{
			if (g_scan_level >= static_cast<size_t>(levels.Num()))
			{
				if (g_structure_batch.empty())
					FinishRun(g_run == Run::Scan ? "Scan" : g_run == Run::StripDry ? "Strip dry run" : "Strip");
				return;
			}

			ULevel* level = levels[static_cast<int32>(g_scan_level)].Get();
			if (level == nullptr)
			{
				++g_scan_level;
				g_scan_actor = 0;
				continue;
			}

			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			while (budget > 0 && g_run != Run::Idle && g_scan_actor < actors.Num())
			{
				AActor* actor = actors[g_scan_actor];
				if (actor != nullptr && actor->IsA(structure_class))
				{
					if (!HandleStructure(static_cast<APrimalStructure*>(actor), strip_budget))
						return;   // strip budget used up: continue with this actor next tick
					++g_scan_result.structures;
				}
				else if (actor != nullptr)
				{
					// not a structure
				}
				if (actor != nullptr)
					++g_scan_result.actors_seen;
				++g_scan_actor;
				--budget;
			}
			if (g_run != Run::Idle && g_scan_actor >= actors.Num())
			{
				++g_scan_level;
				g_scan_actor = 0;
			}
		}
	}

	void StepRestore()
	{
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		int budget = g_settings.strip_per_tick;
		while (budget > 0 && g_restore_next < g_restore_entries.size() && world != nullptr)
		{
			const BackupEntry& e = g_restore_entries[g_restore_next++];
			--budget;

			if (e.skin_class_path.empty())
			{
				++g_restore_skipped;   // the skin had no class to load (id-only skin)
				continue;
			}
			APrimalStructure* s = APrimalStructure::GetFromID(world, static_cast<unsigned int>(e.structure_id));
			if (s == nullptr)
			{
				++g_restore_missing;
				continue;
			}
			if (ReadSkin(s).kind != SkinKind::None)
			{
				++g_restore_conflict;  // it has a skin again; do not toggle or overwrite it
				continue;
			}
			UClass* cls = UVictoryCore::BPLoadClass(FString(e.skin_class_path));
			if (cls == nullptr)
				cls = UVictoryCore::BPLoadClass(FString("Blueprint'" + e.skin_class_path + "'"));
			if (cls == nullptr)
			{
				++g_restore_failed;
				continue;
			}
			CallSetSkin(s, cls, e.skin_id, e.variant);
			if (ReadSkin(s).kind != SkinKind::None)
				++g_restore_done;
			else
				++g_restore_failed;
		}

		if (g_restore_next >= g_restore_entries.size() || world == nullptr)
		{
			Log::GetLog()->info("Restore finished: {} restored, {} structure missing, {} already skinned, {} without a skin class, {} failed",
				g_restore_done, g_restore_missing, g_restore_conflict, g_restore_skipped, g_restore_failed);
			g_restore_entries.clear();
			g_run = Run::Idle;
		}
	}

	std::string StartRun(Run mode);   // defined with the commands below

	// BlockSkinApplyMessage: tell the player standing nearest the structure (at most once per 5 s each).
	void NotifyBlockedApply(APrimalStructure* structure)
	{
		if (g_settings.block_skin_apply_message.empty() || structure == nullptr)
			return;
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		if (world == nullptr)
			return;

		FVector where;
		structure->GetActorLocation(&where);

		AShooterPlayerController* nearest = nullptr;
		double best = 3000.0;   // centimetres
		for (auto& weak : world->PlayerControllerListField())
		{
			APlayerController* controller = weak.Get();
			if (controller == nullptr)
				continue;
			const double distance = FVector::Distance(where, AsaApi::IApiUtils::GetPosition(controller));
			if (distance < best)
			{
				best = distance;
				nearest = static_cast<AShooterPlayerController*>(controller);
			}
		}
		if (nearest == nullptr)
			return;

		long long& last = g_last_apply_notice[reinterpret_cast<uintptr_t>(nearest)];
		if (last != 0 && g_clock + 1 - last < 5)
			return;
		last = g_clock + 1;
		AsaApi::GetApiUtils().SendServerMessage(nearest, FColorList::Yellow, "{}", g_settings.block_skin_apply_message);
	}

	// StripOnMapLoad / StripRepeat_Minutes: start a strip without a command. The backup file is created only
	// when something is actually stripped.
	void MaybeAutoStrip()
	{
		if (!g_settings.strip_on_map_load || !g_settings.enable_strip || g_run != Run::Idle)
			return;
		if (g_next_auto_strip == LLONG_MAX)
			return;                                       // single run already done
		if (g_next_auto_strip < 0)
			g_next_auto_strip = g_clock + g_settings.strip_on_map_load_delay_seconds;
		if (g_clock < g_next_auto_strip || AsaApi::GetApiUtils().GetWorld() == nullptr)
			return;

		Log::GetLog()->info("Automatic strip starting (StripOnMapLoad)");
		StartRun(Run::StripApply);
		g_next_auto_strip = g_settings.strip_repeat_minutes > 0 ? g_clock + g_settings.strip_repeat_minutes * 60LL : LLONG_MAX;
	}

	void PcSkinDelayTick();
	size_t PcSkinDelayTracked();
	void SubmitSavedItemBackup();

	void OnTimer()
	{
		++g_clock;
		PcSkinDelayTick();
		SessionTick();
		DbTick();
		NoticeTick();
		if (!g_config_error.empty() && g_clock % 60 == 0)
			Log::GetLog()->error("CONFIG NOT LOADED ({}); still on fallback settings (console blocking on). Fix config.json and run {}",
				g_config_error, kReloadCommand);
		MaybeAutoStrip();
		try
		{
			g_backup_results.Drain();
			if (g_backup_writer.TakeFailure())
			{
				g_saved_item_backup_pending = false;
				g_item_backup_failed = true;
				g_saved_item_batch.clear();
				Log::GetLog()->error("Backup worker could not return a result. Unconfirmed strips were skipped");
				if (g_run == Run::StripApply)
					AbortRun("backup worker failed");
			}
			if (g_saved_items_skipped)
				Log::GetLog()->warn("Saved-item backup queue was full. {} eligible items kept their skins",
					std::exchange(g_saved_items_skipped, 0));
			SubmitSavedItemBackup();
			if (g_run == Run::Restore)
				StepRestore();
			else if (g_run != Run::Idle)
			{
				StepRun();
				SubmitStructureBackup();
			}
		}
		catch (const std::exception& e)
		{
			AbortRun(e.what());
		}
		if (g_alive && g_clock - g_window_start >= g_settings.summary_interval_seconds)
			FinishSummaryWindow();
	}

	// ------------------------------------------------------------------------------------------
	// Commands
	// ------------------------------------------------------------------------------------------

	std::string FirstWord(const std::string& text)
	{
		const size_t start = text.find_first_not_of(" \t\r\n");
		if (start == std::string::npos)
			return "";
		const size_t end = text.find_first_of(" \t\r\n", start);
		return text.substr(start, end == std::string::npos ? std::string::npos : end - start);
	}

	// "CosmeticsDisabler.Strip confirm" -> "confirm"
	std::string ArgsOf(const std::string& full)
	{
		const size_t start = full.find_first_not_of(" \t\r\n");
		if (start == std::string::npos)
			return "";
		const size_t space = full.find_first_of(" \t\r\n", start);
		if (space == std::string::npos)
			return "";
		const size_t arg = full.find_first_not_of(" \t\r\n", space);
		return arg == std::string::npos ? "" : full.substr(arg);
	}

	std::string StartRun(Run mode)
	{
		g_scan_result = ScanResult{};
		g_scan_level = 0;
		g_scan_actor = 0;
		if (mode == Run::StripApply)
		{
			++g_strip_run;
			NameStructureBackup();
			g_structure_batch.reserve(static_cast<size_t>(g_settings.strip_per_tick));
		}
		g_run = mode;
		return "";
	}

	std::string RunReload(const std::string&)
	{
		std::string error;
		if (ReloadSettings(error))
		{
			LoadPreferences();
			EnsureChannelHook();
			Log::GetLog()->info("Config reloaded: BlockSkinsForPlatforms={}, BlockSkinsForUnknownPlatforms={}, ReadConnectionPlatform={}, "
				"PCStructureSkinsDelay_Seconds={}, PCStructureSkinsPerSecond={}", nlohmann::json(g_settings.block_skins_for_platforms).dump(),
				g_settings.block_skins_for_unknown_platforms, g_settings.read_connection_platform,
				g_settings.pc_structure_skins_delay_seconds, g_settings.pc_structure_skins_per_second);
			return "CosmeticsDisabler: config reloaded (hook toggles apply immediately)";
		}
		Log::GetLog()->error("Config reload failed: {}", error);
		return "CosmeticsDisabler: reload failed - " + error + " (previous settings kept)";
	}

	std::string RunScan(const std::string&)
	{
		if (g_run != Run::Idle)
			return "CosmeticsDisabler: another run is already in progress";
		StartRun(Run::Scan);
		return "CosmeticsDisabler: scan started, the result is written to the log when it finishes";
	}

	std::string RunStrip(const std::string& args)
	{
		if (g_run != Run::Idle)
			return "CosmeticsDisabler: another run is already in progress";

		const std::string word = FirstWord(args);
		if (word.empty())
		{
			StartRun(Run::StripDry);
			return "CosmeticsDisabler: strip DRY RUN started (nothing is changed); result goes to the log. Then run \"" + std::string(kStripCommand)
				+ " confirm\" to apply";
		}
		if (word != "confirm")
			return std::string("CosmeticsDisabler: unknown argument. Use ") + kStripCommand + " for a dry run or " + kStripCommand + " confirm";
		if (!g_settings.enable_strip)
		{
			const std::string refusal = "CosmeticsDisabler: strip refused, EnableStrip is false in config.json";
			Log::GetLog()->warn("{}", refusal);   // the reply only reaches the admin's chat; keep it in the log too
			return refusal;
		}
		if (!g_dry_run_done)
			return std::string("CosmeticsDisabler: strip refused, run a dry run first (") + kStripCommand + ") and check the log";

		StartRun(Run::StripApply);
		return "CosmeticsDisabler: strip started (backup " + g_backup_name + "); result goes to the log";
	}

	std::string RunRestore(const std::string& args)
	{
		if (g_run != Run::Idle)
			return "CosmeticsDisabler: another run is already in progress";

		const std::string name = FirstWord(args);
		if (name.empty())
		{
			std::string list;
			std::error_code ec;
			for (const auto& item : std::filesystem::directory_iterator(BackupDir(), ec))
				if (item.path().extension() == ".jsonl")
					list += (list.empty() ? "" : ", ") + item.path().filename().string();
			return list.empty() ? "CosmeticsDisabler: no backup files found" : "CosmeticsDisabler: backups: " + list + " (use " + kRestoreCommand + " <file>)";
		}
		if (!g_settings.enable_strip)
		{
			const std::string refusal = "CosmeticsDisabler: restore refused, EnableStrip is false in config.json";
			Log::GetLog()->warn("{}", refusal);   // the reply only reaches the admin's chat; keep it in the log too
			return refusal;
		}
		if (!IsSafeBackupName(name))
			return "CosmeticsDisabler: restore refused, give just the backup file name";

		std::ifstream file(BackupDir() + "/" + name);
		if (!file.is_open())
			return "CosmeticsDisabler: cannot open backup " + name;

		g_restore_entries.clear();
		std::string line;
		long long bad = 0;
		while (std::getline(file, line))
		{
			if (line.empty())
				continue;
			try { g_restore_entries.push_back(ParseBackupLine(line)); }
			catch (const std::exception&) { ++bad; }
		}
		if (bad > 0)
			Log::GetLog()->warn("Restore: {} unreadable lines in {} were skipped", bad, name);
		if (g_restore_entries.empty())
			return "CosmeticsDisabler: nothing to restore in " + name;

		g_restore_next = 0;
		g_restore_done = g_restore_missing = g_restore_conflict = g_restore_skipped = g_restore_failed = 0;
		g_run = Run::Restore;
		return "CosmeticsDisabler: restoring " + std::to_string(g_restore_entries.size()) + " structures from " + name + "; result goes to the log";
	}

	// StripTribe <tribe id> [confirm]: an admin strips every skin from one tribe's structures on this map. Same run, backup and
	// restore as the player /stripskins, but no cooldown and any tribe. The report must come first (within 10 minutes).
	std::string RunStripTribe(const std::string& args)
	{
		const std::string usage = std::string("CosmeticsDisabler: use ") + kStripTribeCommand + " <tribe id> for a report, then " + kStripTribeCommand
			+ " <tribe id> confirm";
		if (g_run != Run::Idle)
			return "CosmeticsDisabler: another run is already in progress";
		const std::string id_text = FirstWord(args);
		const int team = ParseTribeId(id_text);
		if (team == 0)
			return id_text.empty() ? usage : "CosmeticsDisabler: \"" + id_text + "\" is not a tribe id (a number from 50000 up)";
		const std::string word = FirstWord(ArgsOf(args));

		if (word.empty())
		{
			g_scope_team = team;
			g_scope_requester = g_command_caller;
			g_scope_admin = true;
			StartRun(Run::StripDry);
			return "CosmeticsDisabler: report for tribe " + std::to_string(team) + " started (nothing is changed); the result is sent here and to the log";
		}
		if (word != "confirm")
			return usage;
		if (!g_settings.enable_strip)
		{
			const std::string refusal = "CosmeticsDisabler: strip refused, EnableStrip is false in config.json";
			Log::GetLog()->warn("{}", refusal);   // the reply only reaches the admin's chat; keep it in the log too
			return refusal;
		}
		const auto report = g_admin_report_time.find(team);
		if (report == g_admin_report_time.end() || !PlayerReportStillValid(NowSeconds(), report->second))
			return std::string("CosmeticsDisabler: run ") + kStripTribeCommand + " " + std::to_string(team)
				+ " first; confirm is allowed for 10 minutes after a report that found skins";

		g_scope_team = team;
		g_scope_requester = g_command_caller;
		g_scope_admin = true;
		StartRun(Run::StripApply);
		Log::GetLog()->info("StripTribe confirmed for tribe {} by {} (backup {})", team, g_command_caller.empty() ? std::string("RCON") : g_command_caller,
			g_backup_name);
		return "CosmeticsDisabler: stripping tribe " + std::to_string(team) + " (backup " + g_backup_name + "); the result is sent here and to the log";
	}

	std::string RunStatus(const std::string&)
	{
		Log::GetLog()->info("{}", FormatStatus(g_counters, static_cast<int>(g_clock - g_window_start)));
		Log::GetLog()->info("  connections known {}, /hideskins players {}, PC skin delay {} ({} PC connections tracked){}", g_connection_info.Count([](auto& info) { return info.connection.Get() != nullptr; }),
			g_optin.Size(), g_settings.pc_structure_skins_delay_seconds > 0 ? std::to_string(g_settings.pc_structure_skins_delay_seconds) + " s" : "off",
			PcSkinDelayTracked(), g_config_error.empty() ? "" : ", CONFIG NOT LOADED: " + g_config_error);
		return "CosmeticsDisabler: blanked for blocked viewers in the last " + std::to_string(g_clock - g_window_start) + " s: structures "
			+ std::to_string(g_counters.structure_skins_blanked_for_console) + ", items " + std::to_string(g_counters.items_blanked_for_console)
			+ ", held weapons " + std::to_string(g_counters.weapon_skins_blanked_for_console) + " - details in the log";
	}

	// ---- Player chat commands ----

	void Tell(AShooterPlayerController* pc, const std::string& text)
	{
		AsaApi::GetApiUtils().SendServerMessage(pc, FColorList::Green, "{}", text);
	}

	std::string EosOf(AShooterPlayerController* pc)
	{
		return AsaApi::GetApiUtils().GetEOSIDFromController(pc).ToString();
	}

	ConnectionInfo InfoFor(UNetConnection* connection);   // below, with the hooks

	// Skin groups this player does not get because of their platform (AllowSkinsForPlayers already taken into account).
	SkinGroups BlockedByPlatform(AShooterPlayerController* pc, const std::string& eos_id)
	{
		int platform = -1;
		UNetConnection* connection = *GetNativePointerField<UNetConnection**>(pc, "APlayerController.NetConnection");
		if (connection != nullptr)
			platform = InfoFor(connection).platform;
		SkinGroups blocked = SkinGroups::None;
		for (SkinGroups group : { SkinGroups::Structures, SkinGroups::Items })
			if (ConsoleBlockingOn(g_settings, group)
				&& g_platform_blocks.IsBlocked(platform, SkinGroups::None, g_settings.allow_skins_for_players.Get(eos_id), group))
				blocked = blocked | group;
		return blocked;
	}

	// /hideskins [structures|items] and /showskins [structures|items]: the choice is stored by EOS ID and takes effect when
	// the connection is made again. No word = all skins. For a player on a blocked platform /showskins turns skins back on,
	// as far as PlayersMayUnblock allows it.
	void ChatSetHidden(AShooterPlayerController* pc, FString* message, bool hide)
	{
		if (pc == nullptr)
			return;
		if (!g_settings.enable_player_hide_commands)
			return Tell(pc, "This command is not enabled on this server.");
		const std::string word = FirstWord(message != nullptr ? ArgsOf(message->ToString()) : std::string());
		const auto groups = word.empty() ? std::optional<SkinGroups>(SkinGroups::All) : GroupsFromWord(word);
		if (!groups)
		{
			const std::string& command = hide ? g_settings.hide_skins_command : g_settings.show_skins_command;
			return Tell(pc, "Use " + command + " for all skins, " + command + " structures for structure skins only, or " + command
				+ " items for armor, weapon and outfit skins only.");
		}
		if (!ConsoleBlockingOn(g_settings, *groups))
			return Tell(pc, std::string("Hiding ") + GroupsText(*groups) + " is not switched on for this server, so this would change nothing.");
		const std::string eos_id = EosOf(pc);
		if (!IsValidPlayerId(eos_id))
			return Tell(pc, "Could not read your player ID. Try again in a moment.");

		if (!ChoicesReadable())
			return Tell(pc, "Your saved choice cannot be reached right now. Try again in a minute.");

		const SkinGroups may_unblock = g_settings.players_may_unblock;
		const SkinGroups blocked = BlockedByPlatform(pc, eos_id);
		const SkinChoice before = g_optin.Get(eos_id);
		SkinGroups refused = SkinGroups::None;
		const SkinChoice after = hide ? ApplyHide(before, *groups) : ApplyShow(before, *groups, blocked, may_unblock, refused);

		const SkinGroups hidden = after.hide | Without(blocked, Common(after.show, may_unblock));
		std::string note;
		if (refused != SkinGroups::None)
			note = std::string(" This server keeps ") + GroupsText(refused) + " off for your platform.";
		if (after == before)
			return Tell(pc, std::string("Nothing to change: ") + OutcomeText(hidden) + "." + note + (refused == SkinGroups::None ? " If you see something else, relog." : ""));
		if (PreferencesInDatabase() && !CanStoreChoice(after, g_db_has_choice_column))
			return Tell(pc, "This server can only hide all skins or undo that at the moment. Tell an admin.");

		if (Overlaps(Without(after.show, before.show), SkinGroups::Structures))
		{
			note += " Bases with many skins can crash a console. If that happens, use " + g_settings.hide_skins_command + " structures.";
			if (g_settings.auto_reblock_seconds > 0)
				note += " If you keep dropping out right after joining, they are turned off again for you.";
		}
		const std::string done = std::string("After you relog (disconnect and join again), ") + OutcomeText(hidden) + "." + note;
		g_optin.Set(eos_id, after);
		g_unsaved_choices.erase(ToLower(eos_id));

		if (PreferencesInDatabase())
		{
			// Saved by the worker; the player is told when the database has it (it then counts on every server).
			++g_optin_write_seq;
			const std::string sql = SqlSetPreference(g_db_config.table, eos_id, after, MapLabel(), g_db_has_choice_column);
			g_db->Post([sql, eos_id, before, after, done](CosmeticsDb::Db& db)
			{
				const bool ok = db.Exec(sql) >= 0;
				const std::string error = ok ? "" : db.LastError();
				PostDbOutcome(ok, "saving a choice", error);
				g_db_results.Post([ok, eos_id, before, after, done]
				{
					if (!ok)
					{
						++g_optin_write_seq;
						g_optin.Set(eos_id, before);
						NotifyPlayer(eos_id, "Could not save your choice. Try again in a minute.");
						return;
					}
					Log::GetLog()->info("Player choice of {}: {}, saved to the database", eos_id, after == SkinChoice{} ? "none" : ChoiceText(after));
					NotifyPlayer(eos_id, done);
				});
			});
			return Tell(pc, "Saving your choice...");
		}

		if (!SaveOptIn())
		{
			g_optin.Set(eos_id, before);   // keep memory and file in step: undo the change
			Log::GetLog()->error("Could not write {}", OptInPath());
			return Tell(pc, "Could not save your choice. Tell an admin.");
		}
		Log::GetLog()->info("Player choice of {}: {}; {} players in the list", eos_id, after == SkinChoice{} ? "none" : ChoiceText(after), g_optin.Size());
		Tell(pc, done);
	}

	void ChatHide(AShooterPlayerController* pc, FString* message, int, int) { ChatSetHidden(pc, message, true); }
	void ChatShow(AShooterPlayerController* pc, FString* message, int, int) { ChatSetHidden(pc, message, false); }

	// CosmeticsDisabler.ResetPlayer <EOS ID>: forgets a player's /hideskins and /showskins choice.
	std::string RunResetPlayer(const std::string& args)
	{
		const std::string eos_id = FirstWord(args);
		if (!detail::IsEosId(eos_id))
			return std::string("CosmeticsDisabler: use ") + kResetPlayerCommand + " <EOS ID> (32 characters, 0-9 and a-f)";
		if (!g_settings.enable_player_hide_commands)
			return "CosmeticsDisabler: the player commands are off (EnablePlayerHideCommands), so there are no choices in use";
		if (!ChoicesReadable())
			return "CosmeticsDisabler: the saved choices cannot be reached right now, try again in a minute";
		const SkinChoice before = g_optin.Get(eos_id);
		if (before == SkinChoice{})
			return "CosmeticsDisabler: " + eos_id + " has no saved choice";
		SetChoiceLater(eos_id, SkinChoice{});
		Log::GetLog()->info("ResetPlayer: {} back to the server's settings (was: {})", eos_id, ChoiceText(before));
		return "CosmeticsDisabler: " + eos_id + " is back to the server's settings (was: " + ChoiceText(before) + "); it counts from their next login";
	}

	// /stripskins (report) and /stripskins confirm: removes the skins from the caller's own tribe's structures.
	void ChatStrip(AShooterPlayerController* pc, FString* message, int, int)
	{
		if (pc == nullptr)
			return;
		if (!g_settings.enable_player_strip)
			return Tell(pc, "This command is not enabled on this server.");
		const int team = pc->TargetingTeamField();
		if (team < kFirstPlayerTeam)
			return Tell(pc, "You are not in a tribe, so there is nothing to strip.");
		const std::string eos_id = EosOf(pc);
		if (eos_id.empty())
			return Tell(pc, "Could not read your player ID. Try again in a moment.");
		if (g_run != Run::Idle)
			return Tell(pc, "The server is busy with another run. Try again in a minute.");

		const std::string word = FirstWord(message != nullptr ? ArgsOf(message->ToString()) : std::string());
		const long long now = NowSeconds();
		const auto last = g_player_strip_time.find(team);
		const int wait = CooldownMinutesLeft(now, last != g_player_strip_time.end() ? last->second : 0, g_settings.player_strip_cooldown_minutes);
		if (wait > 0)
			return Tell(pc, "Your tribe stripped skins recently. Try again in " + std::to_string(wait) + " minutes.");

		if (word.empty())
		{
			g_scope_team = team;
			g_scope_requester = eos_id;
			StartRun(Run::StripDry);
			Log::GetLog()->info("Player strip report started for team {} by {}", team, eos_id);
			return Tell(pc, "Counting the skins on your tribe's structures (nothing is changed). I will message you with the result.");
		}
		if (word != "confirm")
			return Tell(pc, "Use " + g_settings.strip_skins_command + " for a report, then " + g_settings.strip_skins_command + " confirm.");

		const auto report = g_player_report_time.find(team);
		if (report == g_player_report_time.end() || !PlayerReportStillValid(now, report->second))
			return Tell(pc, "Run " + g_settings.strip_skins_command + " first and read the report; confirm is allowed for 10 minutes after it.");

		g_scope_team = team;
		g_scope_requester = eos_id;
		StartRun(Run::StripApply);
		Log::GetLog()->info("Player strip confirmed for team {} by {} (backup {})", team, eos_id, g_backup_name);
		Tell(pc, "Removing the skins from your tribe's structures. This takes a little while, I will message you when it is done.");
	}

	template <std::string (*Fn)(const std::string&)>
	void ConsoleCommand(APlayerController* player_controller, FString* command, bool /*write_to_log*/)
	{
		auto* shooter_controller = static_cast<AShooterPlayerController*>(player_controller);
		if (shooter_controller == nullptr || !shooter_controller->bIsAdmin()())
			return;
		g_command_caller = AsaApi::GetApiUtils().GetEOSIDFromController(shooter_controller).ToString();
		const std::string reply = Fn(command != nullptr ? ArgsOf(command->ToString()) : std::string());
		g_command_caller.clear();
		AsaApi::GetApiUtils().SendServerMessage(shooter_controller, FColorList::Green, "{}", reply);
	}

	template <std::string (*Fn)(const std::string&)>
	void RconCommand(RCONClientConnection* rcon_connection, RCONPacket* rcon_packet, UWorld* /*world*/)
	{
		FString reply(Fn(ArgsOf(rcon_packet->Body.ToString())));
		rcon_connection->SendMessageW(rcon_packet->Id, 0, &reply);
	}

	template <std::string (*Fn)(const std::string&)>
	void AddBoth(const char* name)
	{
		auto& commands = g_registrations->commands;
		commands.push_back(PluginGuards::ConsoleCommand(name, &ConsoleCommand<Fn>));
		commands.push_back(PluginGuards::RconCommand(name, &RconCommand<Fn>));
	}

	// Installs a hook the plugin can run without: returns an empty guard (and the caller logs FAILED) if
	// SetHook fails, instead of throwing.
	template <class Detour, class Original>
	PluginGuards::HookGuard TryHook(const char* name, Detour detour, Original** original)
	{
		try
		{
			return PluginGuards::HookGuard(name, detour, original);
		}
		catch (const std::exception&)
		{
			return {};
		}
	}
} // namespace

// ----------------------------------------------------------------------------------------------
// Hooks
// ----------------------------------------------------------------------------------------------

DECLARE_HOOK(UPrimalItem_GetItemNetInfo, FItemNetInfo*, UPrimalItem*, FItemNetInfo*, bool);
// A client asks for an inventory's items (also another character's equipped gear when it comes into range).
DECLARE_HOOK(UPrimalInventoryComponent_ServerRequestItems, void, UPrimalInventoryComponent*, AShooterPlayerController*, bool, bool);
DECLARE_HOOK(AShooterPlayerController_ClientAddActorItem, void, AShooterPlayerController*, UPrimalInventoryComponent*, FItemNetInfo&, bool, bool, bool);
DECLARE_HOOK(APrimalStructure_SetStructureSkin, bool, APrimalStructure*, TSubclassOf<APrimalStructure>&, __int64, int);
// Item entry, saved-item strip and application guard hooks.
DECLARE_HOOK(UPrimalItem_InitFromNetInfo, void, UPrimalItem*, FItemNetInfo*, UWorld*);
DECLARE_HOOK(UPrimalItem_UseItemOntoItem, bool, UPrimalItem*, UPrimalItem*, int, AShooterPlayerController*);
DECLARE_HOOK(UPrimalItem_InventoryLoadedFromSaveGame, void, UPrimalItem*);

FItemNetInfo* Hook_UPrimalItem_GetItemNetInfo(UPrimalItem* item, FItemNetInfo* result, bool for_client)
{
	FItemNetInfo* info = UPrimalItem_GetItemNetInfo_original(item, result, for_client);
	if (!OnGameThread() || !g_alive || !for_client || info == nullptr || item == nullptr)
		return info;
	if (!g_settings.filter_items && !g_settings.block_item_skins_for_consoles && !g_settings.unequip_skin_items_for_consoles)
		return info;

	try
	{
		UClass* skin = info->ItemSkinTemplateField().uClass;
		const __int64 mod_id = item->CustomCosmeticModSkinReplacementIDField();
		const bool has_custom_data = info->CustomItemDatasField().Num() > 0;

		// Filter: only the copy being sent to the client is changed; the item on the server keeps its skin.
		if (g_settings.filter_items && (skin != nullptr || HasCosmeticId(mod_id)) && ShouldFilterItem(g_settings, ClassName(skin), mod_id))
		{
			info->ItemSkinTemplateField().uClass = nullptr;
			++g_counters.items_filtered;
			if (g_settings.filter_item_custom_data && has_custom_data)
			{
				info->CustomItemDatasField().Reset();
				++g_counters.items_custom_data_cleared;
			}
		}

		// A skin item that is equipped (the outfit worn on a character) is sent to a blocked viewer as not
		// equipped, so the client does not apply the look. Only inside a request from a console connection.
		if (g_settings.unequip_skin_items_for_consoles && g_request.active && g_request.console
			&& (item->bIsItemSkin().Get() || ClassNameOfObject(item).find("PrimalItemSkin") != std::string::npos) && info->bIsEquipped().Get())
		{
			info->bIsEquipped() = false;
			++g_counters.skin_items_unequipped;
			g_counters.unequipped_skin_classes.Add(ClassNameOfObject(item));
		}

		// Console viewers only: blank the skin in the copy built for a ServerRequestItems call made by a console connection.
		// PC viewers and builds outside a request are untouched. The server item keeps its skin. Mod cosmetic ids are not
		// part of the net info, so they cannot be blanked here.
		if (g_settings.block_item_skins_for_consoles && g_request.active && g_request.console
			&& (info->ItemSkinTemplateField().uClass != nullptr || NetModSkinId(info) != 0))
		{
			info->ItemSkinTemplateField().uClass = nullptr;
			if (NetModSkinId(info) != 0)
			{
				NetModSkinId(info) = 0;
				NetModSkinVariant(info) = 0;
				++g_counters.item_mod_ids_blanked_for_console;
			}
			++g_counters.items_blanked_for_console;
			if (g_settings.filter_item_custom_data && info->CustomItemDatasField().Num() > 0)
			{
				info->CustomItemDatasField().Reset();
				++g_counters.items_custom_data_cleared;
			}
		}
	}
	catch (...)
	{
	}
	return info;
}

// StripItemsOnEntry: the skin is removed from the incoming item data before the item is built from it (restores, transfers,
// drops), so nothing is applied and a weapon keeps its own weapon template.
void Hook_UPrimalItem_InitFromNetInfo(UPrimalItem* item, FItemNetInfo* info, UWorld* world)
{
	if (OnGameThread() && g_alive && g_settings.strip_items_on_entry && info != nullptr)
	{
		try
		{
			UClass* skin = info->ItemSkinTemplateField().uClass;
			if (skin != nullptr && ShouldStripItemOnEntry(g_settings, ClassName(skin)))
			{
				ItemBackupEntry record;
				record.kind = "entry";
				record.item_id1 = info->ItemIDField().ItemID1;
				record.item_id2 = info->ItemIDField().ItemID2;
				record.item_class = ClassName(info->ItemArchetypeField().uClass);
				record.skin_class_name = ClassName(skin);
				record.skin_class_path = ClassPath(skin);
				if (WriteEntryBackup(record))
				{
					info->ItemSkinTemplateField().uClass = nullptr;
					++g_counters.items_stripped_on_entry;
					if (g_budget.Take())
						Log::GetLog()->info("item skin removed on entry: {} skin={}", record.item_class, record.skin_class_name);
				}
			}
		}
		catch (...)
		{
		}
	}
	UPrimalItem_InitFromNetInfo_original(item, info, world);
}

// BlockSkinApply: refuses a new skin that StripMode / AllowSkinClasses would strip. Removing a skin
// (null class, id 0) always goes through, and so do the plugin's own Restore calls.
bool Hook_APrimalStructure_SetStructureSkin(APrimalStructure* structure, TSubclassOf<APrimalStructure>& skin_class, __int64 skin_id, int variant)
{
	if (OnGameThread() && g_alive && g_settings.block_skin_apply && !g_internal_skin_call && structure != nullptr)
	{
		try
		{
			const std::string name = ClassName(skin_class.uClass);
			if ((skin_class.uClass != nullptr || skin_id != 0) && ShouldBlockSkinApply(g_settings, name, skin_id))
			{
				++g_counters.skin_applies_blocked;
				g_counters.blocked_skin_classes.Add(skin_class.uClass != nullptr ? name : "id " + std::to_string(skin_id));
				if (g_budget.Take())
					Log::GetLog()->info("blocked skin apply: {} (id {}) on {}", name, skin_id, ClassNameOfObject(structure));
				NotifyBlockedApply(structure);
				return false;
			}
		}
		catch (...)
		{
		}
	}
	return APrimalStructure_SetStructureSkin_original(structure, skin_class, skin_id, variant);
}

// BlockSkinApply for items: a player using a skin item onto another item (cosmetics tab). Refusing here happens
// before the skin is set, so the item and its weapon template stay untouched.
bool Hook_UPrimalItem_UseItemOntoItem(UPrimalItem* skin_item, UPrimalItem* destination, int additional_data, AShooterPlayerController* pc)
{
	if (OnGameThread() && g_alive && g_settings.block_skin_apply && skin_item != nullptr)
	{
		try
		{
			const std::string name = ClassNameOfObject(skin_item);
			if (ShouldBlockItemSkinApply(g_settings, name))
			{
				++g_counters.item_skin_applies_blocked;
				g_counters.blocked_skin_classes.Add(name);
				if (g_budget.Take())
					Log::GetLog()->info("blocked item skin apply: {} onto {}", name, ClassNameOfObject(destination));
				if (pc != nullptr && !g_settings.block_skin_apply_message.empty())
					AsaApi::GetApiUtils().SendServerMessage(pc, FColorList::Yellow, "{}", g_settings.block_skin_apply_message);
				return false;
			}
		}
		catch (...)
		{
		}
	}
	return UPrimalItem_UseItemOntoItem_original(skin_item, destination, additional_data, pc);
}

namespace
{
	void ApplySavedItemStrip(UPrimalItem* item, UClass* skin, const ItemBackupEntry& record)
	{
		if (skin)
		{
			// The SDK wrapper declares an extra argument. The native symbol takes none.
			auto item_ref = GetWeakReference(item);
			NativeCall<void>(item, "UPrimalItem.ServerRemoveItemSkinOnly()");
			item = item_ref.Get();
			if (!item)
				return;
			++g_counters.items_stripped_on_load;
		}
		if (ShouldStripItemModCosmeticOnLoad(g_settings, record.mod_id, record.owner_team))
		{
			item->CustomCosmeticModSkinReplacementIDField() = 0;
			item->CustomCosmeticModSkinVariantIDField() = 0;
			if (!skin)
				++g_counters.item_mod_ids_cleared_on_load;
		}
		if (g_budget.Take())
			Log::GetLog()->info("Cosmetic removed on load: {} team={} skin={} mod={}",
				record.item_class, record.owner_team, record.skin_class_name, record.mod_id);
	}

	void SubmitSavedItemBackup()
	{
		if (g_saved_item_batch.empty() || g_saved_item_backup_pending)
			return;
		const size_t count = (std::min)(g_saved_item_batch.size(), kSavedItemBatchLimit);
		std::vector<ItemBackupEntry> records;
		std::vector<PendingItemStrip> batch;
		records.reserve(count);
		batch.reserve(count);
		for (size_t i = 0; i < count; ++i)
		{
			records.push_back(g_saved_item_batch.front().record);
			batch.push_back(std::move(g_saved_item_batch.front()));
			g_saved_item_batch.pop_front();
		}

		if (g_saved_item_backup_name.empty())
			g_saved_item_backup_name = "items-" + std::to_string(NowSeconds()) + "-load.jsonl";
		const auto path = BackupDir() + "/" + g_saved_item_backup_name;
		SubmitBackup(path, std::move(records), ItemBackupLine,
			[batch = std::move(batch)](const std::string& error) mutable
			{
				g_saved_item_backup_pending = false;
				if (!error.empty())
				{
					g_item_backup_failed = true;
					g_saved_item_batch.clear();
					Log::GetLog()->error("Item load backup failed: {}. These skins stay in place", error);
					return;
				}
				for (auto& strip : batch)
				{
					auto* item = strip.target.Get();
					if (!item || !g_settings.strip_items_on_load)
						continue;
					const auto& aid = item->ItemIDField();
					auto* owner = OwnerActor(item);
					const int team = owner ? owner->TargetingTeamField() : 0;
					auto* skin = item->ItemSkinTemplateField().uClass;
					const auto& saved = strip.record;
					if (aid.ItemID1 != saved.item_id1 || aid.ItemID2 != saved.item_id2 ||
					    team != saved.owner_team || skin != strip.skin.Get() ||
					    (skin == nullptr && saved.skin_class_name != "(null)") ||
					    item->CustomCosmeticModSkinReplacementIDField() != saved.mod_id ||
					    item->CustomCosmeticModSkinVariantIDField() != saved.variant)
						continue;
					const bool allowed = skin ? ShouldStripItemOnLoad(g_settings, saved.skin_class_name, team)
						: ShouldStripItemModCosmeticOnLoad(g_settings, saved.mod_id, team);
					if (allowed)
						ApplySavedItemStrip(item, skin, saved);
				}
			});
		g_saved_item_backup_pending = true;
	}
}

// Saved items already exist, so the timer can safely wait for the backup acknowledgement.
void Hook_UPrimalItem_InventoryLoadedFromSaveGame(UPrimalItem* item)
{
	UPrimalItem_InventoryLoadedFromSaveGame_original(item);
	if (!OnGameThread() || !g_alive || !g_settings.strip_items_on_load || !item)
		return;
	try
	{
		auto* skin = item->ItemSkinTemplateField().uClass;
		const auto mod = item->CustomCosmeticModSkinReplacementIDField();
		if (!skin && mod <= 0)
			return;
		auto* owner = OwnerActor(item);
		const int team = owner ? owner->TargetingTeamField() : 0;
		const auto skin_name = ClassName(skin);
		if (!(skin ? ShouldStripItemOnLoad(g_settings, skin_name, team) :
		      ShouldStripItemModCosmeticOnLoad(g_settings, mod, team)))
			return;

		ItemBackupEntry record;
		record.kind = "load";
		record.item_id1 = item->ItemIDField().ItemID1;
		record.item_id2 = item->ItemIDField().ItemID2;
		record.item_class = ClassNameOfObject(item);
		record.skin_class_name = skin_name;
		record.skin_class_path = ClassPath(skin);
		record.mod_id = mod;
		record.variant = item->CustomCosmeticModSkinVariantIDField();
		record.owner_class = owner ? ClassNameOfObject(owner) : "";
		record.owner_team = team;
		if (!g_settings.backup_stripped_items)
			ApplySavedItemStrip(item, skin, record);
		else if (!g_item_backup_failed)
		{
			if (g_saved_item_batch.size() < kSavedItemQueueLimit)
				g_saved_item_batch.push_back({GetWeakReference(item), GetWeakReference(skin), std::move(record)});
			else
				++g_saved_items_skipped;
		}
	}
	catch (...)
	{
	}
}

// ----------------------------------------------------------------------------------------------
// Per-viewer blocking
// ----------------------------------------------------------------------------------------------
// UActorChannel::ReplicateActor() replicates one actor to one connection. For a blocked viewer the structure's (or held
// weapon's) skin fields are blanked just for that call and put back right after, so every other connection replicates
// the real values. It runs for every replicated actor on every connection, so it exits early and reads fields through
// offsets looked up once (GetNativePointerField looks the name up on every call).

const char* const kHookRequestItems = "UPrimalInventoryComponent.ServerRequestItems(AShooterPlayerController*,bool,bool)";
const char* const kHookAddActorItem = "AShooterPlayerController.ClientAddActorItem(UPrimalInventoryComponent*,FItemNetInfo,bool,bool,bool)";
const char* const kHookReplicateActor = "UActorChannel.ReplicateActor()";
DECLARE_HOOK(UActorChannel_ReplicateActor, __int64, UActorChannel*);
// Per-connection send of a remote function (RPC). Unknown types are plain pointers: only the layout matters.
// Signature copied from the offsets cache (AsaApiCache98.9); a missing key terminates the server.
const char* const kHookRemoteFunction = "UNetDriver.ProcessRemoteFunctionForChannelPrivate(UActorChannel*,FClassNetCache*,FFieldNetCache*,UObject*,UNetConnection*,UFunction*,void*,FOutParmRec*,FFrame*,bool,UNetDriver::ERemoteFunctionSendPolicy,EProcessRemoteFunctionFlags&)";
DECLARE_HOOK(UNetDriver_ProcessRemoteFunctionForChannelPrivate, void, void*, UActorChannel*, void*, void*, UObject*, UNetConnection*, UObject*, void*, void*, void*, bool, int, unsigned int&);

namespace
{
	PluginGuards::HookGuard g_channel_hook;   // ReplicateActor: installed by EnsureChannelHook, reset in Plugin_Unload
	std::ptrdiff_t g_off_channel_actor = -1, g_off_channel_connection = -1, g_off_connection_platform = -1;
	std::ptrdiff_t g_off_object_class = -1, g_off_skin_class = -1, g_off_skin_id = -1, g_off_skin_variant = -1;
	struct ReplicatedClass
	{
		TWeakObjectPtr<UClass> identity;
		bool structure = false;
		bool weapon = false;
	};

	ReplicationCache<ReplicatedClass, 2048> g_class_cache;
	ReplicationCache<bool, 4096> g_weapon_logged;
	UClass* g_weapon_class = nullptr;

	// PC skin delay (PCStructureSkinsDelay_Seconds, PCStructureSkinsPerSecond): every skinned structure a PC connection
	// receives goes out plain first and is queued for that connection, which shortens logins at heavily skinned bases.
	// After the delay the queue is released a few per second: the structure is marked released for that connection and flushed, so
	// it replicates again and this time carries its skin. Structures are tracked by StructureID (no raw actor pointers).
	struct PcSkinDelayState
	{
		UNetConnection* key = nullptr;
		TWeakObjectPtr<UNetConnection> connection;
		struct Metrics
		{
			long long first_clock = 0;
			long long last_clock = 0;
			long long deferred = 0;
			long long released = 0;
			long long flush_us = 0;
			long long max_tick_us = 0;
			long long start_clock = 0;
			bool initial_fill_reported = false;
		} stats;

		void Reset(UNetConnection* next)
		{
			connection = GetWeakReference(next);
			key = next;
			stats = {};
			head_ = count_ = tracked_ = 0;
			generation_ += 2;
			if (!generation_)
			{
				entries_.fill({});
				generation_ = 2;
			}
		}

		// False means already released, or tracking reached its fixed budget for this connection.
		bool Defer(unsigned id)
		{
			Entry& entry = Find(id);
			if ((entry.stamp & ~1u) == generation_)
				return (entry.stamp & 1u) == 0;
			if (tracked_ == queue_.size())
				return false;
			entry = {id, generation_};
			queue_[(head_ + count_) % queue_.size()] = id;
			++count_;
			++tracked_;
			return true;
		}

		size_t Pending() const { return count_; }

		unsigned ReleaseOne()
		{
			const unsigned id = queue_[head_];
			head_ = (head_ + 1) % queue_.size();
			--count_;
			Find(id).stamp |= 1;
			return id;
		}

	private:
		struct Entry { unsigned id; unsigned stamp; };
		Entry& Find(unsigned id)
		{
			size_t i = (id ^ (id >> 13)) & (entries_.size() - 1);
			while ((entries_[i].stamp & ~1u) == generation_ && entries_[i].id != id)
				i = (i + 1) & (entries_.size() - 1);
			return entries_[i];
		}

		std::array<Entry, 16384> entries_{};
		std::array<unsigned, 8192> queue_{};
		size_t head_ = 0, count_ = 0, tracked_ = 0;
		unsigned generation_ = 2;
	};
	std::array<PcSkinDelayState, 128> g_pc_skin_delay;
	PcSkinDelayState* g_last_pc_delay = nullptr;
	UClass* g_structure_class = nullptr;

	PcSkinDelayState* DelayFor(UNetConnection* connection)
	{
		if (g_last_pc_delay && g_last_pc_delay->key == connection && g_last_pc_delay->connection.Get() == connection)
			return g_last_pc_delay;
		PcSkinDelayState* free_slot = nullptr;
		for (auto& state : g_pc_skin_delay)
		{
			if (state.key == connection)
			{
				if (state.connection.Get() != connection)
					state.Reset(connection);
				return g_last_pc_delay = &state;
			}
			if (!state.key && !free_slot)
				free_slot = &state;
		}
		if (free_slot)
			free_slot->Reset(connection);
		return g_last_pc_delay = free_slot;
	}

	std::ptrdiff_t FieldOffset(void* base, const char* name)
	{
		return reinterpret_cast<char*>(GetNativePointerField<char*>(base, name)) - reinterpret_cast<char*>(base);
	}

	template <typename T>
	void WriteAt(void* base, std::ptrdiff_t offset, T value)
	{
		*reinterpret_cast<T*>(reinterpret_cast<char*>(base) + offset) = value;
	}

	template <typename T>
	T ReadAt(void* base, std::ptrdiff_t offset)
	{
		return *reinterpret_cast<T*>(reinterpret_cast<char*>(base) + offset);
	}

	// Platform of a connection, plus the player lists (AllowSkinsForPlayers, TreatAsConsolePlayers, /hideskins). Cached; not cached while the EOS ID
	// cannot be read yet (the player controller is set up after the connection opens).
	ConnectionInfo InfoFor(UNetConnection* connection)
	{
		const auto key = reinterpret_cast<uintptr_t>(connection);
		auto* found = g_connection_info.Find(key);
		if (found && found->connection.Get() == connection)
			return *found;
		ConnectionInfo info;
		info.connection = GetWeakReference(connection);
		if (g_settings.read_connection_platform)
		{
			if (g_off_connection_platform < 0)
				g_off_connection_platform = FieldOffset(connection, "UNetConnection.ConnectionPlatform");
			info.platform = ReadAt<uint8_t>(connection, g_off_connection_platform);
		}
		if (!g_settings.allow_skins_for_players.Empty() || !g_settings.treat_as_console_players.empty()
			|| (g_settings.enable_player_hide_commands && !g_optin.Empty()))
		{
			AActor* owner = *GetNativePointerField<AActor**>(connection, "UNetConnection.OwningActor");
			if (owner == nullptr || !owner->IsA(AShooterPlayerController::GetPrivateStaticClass()))
				return info;
			const std::string eos_id = AsaApi::GetApiUtils().GetEOSIDFromController(static_cast<AShooterPlayerController*>(owner)).ToString();
			if (eos_id.empty())
				return info;
			info.hidden = HiddenGroups(g_settings, g_optin, eos_id);
			info.opted_in = info.hidden != SkinGroups::None && !IsTreatedAsConsole(g_settings, eos_id);
			const SkinGroups listed = g_settings.allow_skins_for_players.Get(eos_id);
			SkinGroups unblocked = Without(UnblockedGroups(g_settings, g_optin, eos_id), info.hidden | listed);
			if (Overlaps(unblocked, SkinGroups::Structures) && g_platform_blocks.IsBlocked(info.platform, SkinGroups::None, SkinGroups::None, SkinGroups::Structures)
				&& ReblockAfterShortSessions(eos_id, connection, info.platform))
				unblocked = Without(unblocked, SkinGroups::Structures);
			info.allowed = listed | unblocked;
			if (info.hidden != SkinGroups::None)
				Log::GetLog()->info("{}: {} (connection platform {}) gets no {}", info.opted_in ? "/hideskins" : "TreatAsConsolePlayers", eos_id,
					ConnectionPlatformLabel(info.platform), info.hidden == SkinGroups::All ? "skins" : GroupsText(info.hidden));
			if (Without(listed, info.hidden) != SkinGroups::None)
				Log::GetLog()->info("AllowSkinsForPlayers: {} (connection platform {}) keeps {}", eos_id, ConnectionPlatformLabel(info.platform),
					GroupsText(Without(listed, info.hidden)));
			if (unblocked != SkinGroups::None)
				Log::GetLog()->info("/showskins: {} (connection platform {}) keeps {}", eos_id, ConnectionPlatformLabel(info.platform), GroupsText(unblocked));
		}
		g_connection_info.Store(key, info);
		return info;
	}

	std::string ConnectionLabel(const ConnectionInfo& info)
	{
		const std::string platform = ConnectionPlatformLabel(info.platform);
		if (info.hidden == SkinGroups::None)
			return platform;
		return info.opted_in ? platform + " (/hideskins " + GroupsWord(info.hidden) + ")" : platform + " as console (test)";
	}
}

// A single item sent to a client on its own (picked up, moved, crafted) does not pass through ServerRequestItems. For a console
// viewer the copy being sent has its skin blanked and custom data cleared; the server item keeps its skin.
void Hook_AShooterPlayerController_ClientAddActorItem(AShooterPlayerController* pc, UPrimalInventoryComponent* inventory, FItemNetInfo& info, bool a, bool b,
	bool c)
{
	if (OnGameThread() && g_alive && g_settings.block_item_skins_for_consoles && pc != nullptr)
	{
		try
		{
			UNetConnection* connection = *GetNativePointerField<UNetConnection**>(pc, "APlayerController.NetConnection");
			bool console = true;
			std::string viewer = "no connection";
			if (connection != nullptr)
			{
				const ConnectionInfo viewer_info = InfoFor(connection);
				viewer = ConnectionLabel(viewer_info);
				console = g_platform_blocks.IsBlocked(viewer_info.platform, viewer_info.hidden, viewer_info.allowed, SkinGroups::Items);
			}
			const long long net_mod_id = NetModSkinId(&info);
			if (console && (info.ItemSkinTemplateField().uClass != nullptr || net_mod_id != 0))
			{
				const std::string skin = ClassName(info.ItemSkinTemplateField().uClass) + (net_mod_id != 0 ? " mod " + std::to_string(net_mod_id) : "");
				info.ItemSkinTemplateField().uClass = nullptr;
				if (net_mod_id != 0)
				{
					NetModSkinId(&info) = 0;
					NetModSkinVariant(&info) = 0;
					++g_counters.item_mod_ids_blanked_for_console;
				}
				++g_counters.items_blanked_for_console;
				if (g_settings.filter_item_custom_data && info.CustomItemDatasField().Num() > 0)
				{
					info.CustomItemDatasField().Reset();
					++g_counters.items_custom_data_cleared;
				}
				if (g_budget.Take())
					Log::GetLog()->info("single item to {}: skin {} blanked", viewer, skin);
			}
		}
		catch (...)
		{
		}
	}
	AShooterPlayerController_ClientAddActorItem_original(pc, inventory, info, a, b, c);
}

void Hook_UPrimalInventoryComponent_ServerRequestItems(UPrimalInventoryComponent* inventory, AShooterPlayerController* for_pc, bool equipped, bool first_spawn)
{
	if (!OnGameThread() || !g_alive || !(g_settings.block_item_skins_for_consoles || g_settings.unequip_skin_items_for_consoles) || g_request.active)
	{
		UPrimalInventoryComponent_ServerRequestItems_original(inventory, for_pc, equipped, first_spawn);
		return;
	}

	bool console = true;
	try
	{
		if (for_pc != nullptr)
		{
			UNetConnection* connection = *GetNativePointerField<UNetConnection**>(for_pc, "APlayerController.NetConnection");
			if (connection != nullptr)
			{
				const ConnectionInfo info = InfoFor(connection);
				console = g_platform_blocks.IsBlocked(info.platform, info.hidden, info.allowed, SkinGroups::Items);
			}
		}
	}
	catch (...)
	{
	}

	g_request = ItemRequest{};
	g_request.active = true;
	g_request.console = console;

	// Skin items worn as cosmetics arrive with their equipped flag off, so they are told apart only by being in
	// the equipped list. For a console viewer's equipped request they are taken out of that list while the original builds the
	// request, then put back at once. Nothing else reads the list in between: this runs on the game thread inside one call.
	std::vector<UPrimalItem*> saved_equipped;
	bool equipped_trimmed = false;
	if (g_settings.unequip_skin_items_for_consoles && equipped && console && inventory != nullptr)
	{
		try
		{
			TArray<UPrimalItem*, TSizedDefaultAllocator<32>>& list = inventory->EquippedItemsField();
			for (int i = 0; i < list.Num(); ++i)
				saved_equipped.push_back(list[i]);
			for (int i = list.Num() - 1; i >= 0; --i)
			{
				UPrimalItem* entry = list[i];
				if (entry != nullptr && entry->bIsItemSkin().Get())
				{
					g_counters.unequipped_skin_classes.Add(ClassNameOfObject(entry));
					++g_counters.skin_items_unequipped;
					list.RemoveAt(i, 1, false);
					equipped_trimmed = true;
				}
			}
		}
		catch (...)
		{
		}
	}
	UPrimalInventoryComponent_ServerRequestItems_original(inventory, for_pc, equipped, first_spawn);
	if (equipped_trimmed)
	{
		try
		{
			TArray<UPrimalItem*, TSizedDefaultAllocator<32>>& list = inventory->EquippedItemsField();
			list.Reset();
			for (UPrimalItem* entry : saved_equipped)
				list.Add(entry);
		}
		catch (...)
		{
		}
	}
	g_request = ItemRequest{};
}

PluginGuards::HookGuard g_request_hook;   // installed by EnsureChannelHook, reset in Plugin_Unload
PluginGuards::HookGuard g_add_item_hook;  // installed by EnsureChannelHook, reset in Plugin_Unload

struct ReplicationSkin
{
	TWeakObjectPtr<AActor> actor;
	UClass* skin = nullptr;
	long long id = 0;
	int variant = 0;
	bool weapon = false;
	bool count_structure = false;

	void SaveAndBlank()
	{
		auto* target = actor.Get();
		if (!target)
			return;
		if (weapon)
		{
			auto* item = &static_cast<AShooterWeapon*>(target)->AssociatedItemNetInfoField();
			skin = std::exchange(item->ItemSkinTemplateField().uClass, nullptr);
			id = std::exchange(NetModSkinId(item), 0);
			variant = std::exchange(NetModSkinVariant(item), 0);
			return;
		}

		skin = ReadAt<UClass*>(target, g_off_skin_class);
		id = ReadAt<__int64>(target, g_off_skin_id);
		variant = ReadAt<int>(target, g_off_skin_variant);
		WriteAt<UClass*>(target, g_off_skin_class, nullptr);
		WriteAt<__int64>(target, g_off_skin_id, 0);
		WriteAt<int>(target, g_off_skin_variant, 0);
	}

	void Restore()
	{
		auto* target = actor.Get();
		if (!target)
			return;
		if (weapon)
		{
			auto* item = &static_cast<AShooterWeapon*>(target)->AssociatedItemNetInfoField();
			item->ItemSkinTemplateField().uClass = skin;
			NetModSkinId(item) = id;
			NetModSkinVariant(item) = variant;
			return;
		}

		WriteAt<UClass*>(target, g_off_skin_class, skin);
		WriteAt<__int64>(target, g_off_skin_id, id);
		WriteAt<int>(target, g_off_skin_variant, variant);
	}
};

thread_local ReplicationSkin* g_replication_skin = nullptr;

__int64 Hook_UActorChannel_ReplicateActor(UActorChannel* channel)
{
	if (!OnGameThread() || !g_alive || !(g_settings.block_structure_skins_for_consoles || g_settings.block_item_skins_for_consoles
		|| g_settings.pc_structure_skins_delay_seconds > 0) || channel == nullptr)
		return UActorChannel_ReplicateActor_original(channel);

	ReplicationSkin skin_state;
	auto* outer = std::exchange(g_replication_skin, &skin_state);
	if (outer)
		outer->Restore();

	auto restore = [&](void*) noexcept
	{
		g_replication_skin = outer;
		skin_state.Restore();
		if (skin_state.count_structure)
			++g_counters.structure_skins_blanked_for_console;
		if (outer)
			outer->SaveAndBlank();
	};
	// A nested viewer sees the real skin during preparation. The outer viewer's temporary fields
	// resume after the nested call completes.
	const std::unique_ptr<void, decltype(restore)> restore_on_exit(channel, restore);
	ConnectionInfo info;
	try
	{
		if (g_off_channel_actor < 0)
		{
			g_off_channel_actor = FieldOffset(channel, "UActorChannel.Actor");
			g_off_channel_connection = FieldOffset(channel, "UChannel.Connection");
		}
		AActor* actor = ReadAt<AActor*>(channel, g_off_channel_actor);
		if (actor != nullptr)
		{
			if (g_off_object_class < 0)
				g_off_object_class = FieldOffset(actor, "UObjectBase.ClassPrivate");
			UClass* cls = ReadAt<UClass*>(actor, g_off_object_class);
			const auto class_key = reinterpret_cast<uintptr_t>(cls);
			auto* cached = g_class_cache.Find(class_key);
			ReplicatedClass result;
			if (cls && cached && cached->identity.Get() == cls)
				result = *cached;
			else if (cls)
			{
				if (!g_structure_class)
					g_structure_class = APrimalStructure::GetPrivateStaticClass();
				if (!g_weapon_class)
					g_weapon_class = AShooterWeapon::GetPrivateStaticClass();
				result = {GetWeakReference(cls), g_structure_class && actor->IsA(g_structure_class),
				          g_weapon_class && actor->IsA(g_weapon_class)};
				g_class_cache.Store(class_key, result);
			}
			// A held weapon carries a copy of its item's net info. Conceal its skin for this viewer only.
			if (!result.structure && g_settings.block_item_skins_for_consoles)
			{
				if (result.weapon)
				{
					FItemNetInfo* held_item_info = &static_cast<AShooterWeapon*>(actor)->AssociatedItemNetInfoField();
					UClass* held_skin_class = held_item_info->ItemSkinTemplateField().uClass;
					const long long held_mod_id = NetModSkinId(held_item_info);
					if (held_skin_class != nullptr || held_mod_id != 0)
					{
						UNetConnection* connection = ReadAt<UNetConnection*>(channel, g_off_channel_connection);
						ConnectionInfo viewer_info;
						if (connection != nullptr)
							viewer_info = InfoFor(connection);
						if (g_platform_blocks.IsBlocked(viewer_info.platform, viewer_info.hidden, viewer_info.allowed, SkinGroups::Items))
						{
							skin_state.actor = GetWeakReference(actor);
							skin_state.weapon = true;
							skin_state.SaveAndBlank();
							++g_counters.weapon_skins_blanked_for_console;
							const unsigned long long weapon_viewer_key = (static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(connection)) * 1000003ULL)
								^ static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(actor));
							if (!g_weapon_logged.Find(weapon_viewer_key))
							{
								g_weapon_logged.Store(weapon_viewer_key, true);
								if (g_budget.Take())
									Log::GetLog()->info("held weapon: {} skin={} mod={} blanked for {}", ClassNameOfObject(actor),
										ClassName(held_skin_class), held_mod_id, ConnectionLabel(viewer_info));
							}
						}
					}
				}
			}
			if (result.structure)
			{
				if (g_off_skin_class < 0)
				{
					g_off_skin_class = FieldOffset(actor, kReplicatedSkinClassField);
					g_off_skin_id = FieldOffset(actor, "APrimalStructure.MyCustomCosmeticStructureSkinID");
					g_off_skin_variant = FieldOffset(actor, "APrimalStructure.MyCustomCosmeticStructureSkinVariantID");
				}
				UClass* skin = ReadAt<UClass*>(actor, g_off_skin_class);
				const __int64 skin_id = ReadAt<__int64>(actor, g_off_skin_id);
				if (skin != nullptr || skin_id != 0)
				{
					UNetConnection* connection = ReadAt<UNetConnection*>(channel, g_off_channel_connection);
					if (connection != nullptr)
						info = InfoFor(connection);
					const bool is_console = g_platform_blocks.IsBlocked(info.platform, info.hidden, info.allowed, SkinGroups::Structures);
					bool defer = false;
					if (!is_console && g_settings.pc_structure_skins_delay_seconds > 0 && connection != nullptr)
					{
						if (auto* state = DelayFor(connection))
						{
							auto& stats = state->stats;
							if (stats.first_clock == 0)
								stats.first_clock = g_clock;
							stats.last_clock = g_clock;
							defer = state->Defer(static_cast<APrimalStructure*>(actor)->StructureIDField());
							if (defer)
								++stats.deferred;
						}
					}
					if ((g_settings.block_structure_skins_for_consoles && is_console) || defer)
					{
						// Blank the skin fields for this connection only; the other connections replicate the real values.
						skin_state.actor = GetWeakReference(actor);
						skin_state.SaveAndBlank();
						skin_state.count_structure = !defer;
					}
				}
			}
		}
	}
	catch (...)
	{
	}

	return UActorChannel_ReplicateActor_original(channel);
}

// The skin change multicasts (SetStructureSkin sends MultiRefreshStructureSkin) carry the class, id and variant as
// arguments, so the ReplicateActor blanking never sees them. They are not sent to a console connection at all: the
// console already holds the blanked values and has nothing to refresh. PC connections are untouched.
bool IsSkinMulticast(UObject* function)
{
	struct RpcKind { TWeakObjectPtr<UObject> identity; bool skin; };
	static ReplicationCache<RpcKind, 1024> cache;
	const auto key = reinterpret_cast<uintptr_t>(function);
	auto* found = cache.Find(key);
	if (found && found->identity.Get() == function)
		return found->skin;
	const FString name = function->NameField().ToString();
	const bool match = name == L"MultiRefreshStructureSkin" || name == L"MultiHandleSkinNetMessage";
	cache.Store(key, {GetWeakReference(function), match});
	return match;
}

void Hook_UNetDriver_ProcessRemoteFunctionForChannelPrivate(void* driver, UActorChannel* channel, void* class_cache, void* field_cache, UObject* target,
	UNetConnection* connection, UObject* function, void* parms, void* out_parms, void* stack, bool is_server, int send_policy, unsigned int& flags)
{
	const bool withhold = PluginGuards::Guarded("skin multicast", [&]
		{
			if (!OnGameThread() || !g_alive || !g_settings.block_structure_skins_for_consoles || function == nullptr || connection == nullptr
				|| !IsSkinMulticast(function))
				return false;
			const ConnectionInfo info = InfoFor(connection);
			if (!g_platform_blocks.IsBlocked(info.platform, info.hidden, info.allowed, SkinGroups::Structures))
				return false;
			++g_counters.skin_rpc_withheld;
			if (g_budget.Take())
				Log::GetLog()->info("skin multicast {} withheld from {} on {}", function->NameField().ToString().ToString(), ConnectionLabel(info),
					ClassNameOfObject(target));
			return true;
		}, [] { return false; });
	if (withhold)
		return;
	UNetDriver_ProcessRemoteFunctionForChannelPrivate_original(driver, channel, class_cache, field_cache, target, connection, function, parms, out_parms, stack,
		is_server, send_policy, flags);
}

namespace
{
	// Runs every second from OnTimer. For each PC connection past its initial delay, releases up to
	// PCStructureSkinsPerSecond queued structures: marks them released for that connection and flushes them so they
	// replicate again with the skin. Other connections are unaffected (not released for them = still plain or blocked).
	size_t PcSkinDelayTracked()
	{
		return std::count_if(g_pc_skin_delay.begin(), g_pc_skin_delay.end(),
			[](auto& state) { return state.key && state.connection.Get() == state.key; });
	}

	void PcSkinDelayTick()
	{
		if (!g_alive)
			return;
		UWorld* world = AsaApi::GetApiUtils().GetWorld();
		for (auto& state : g_pc_skin_delay)
		{
			if (!state.key)
				continue;
			auto& stats = state.stats;
			auto* connection = state.connection.Get();
			if (!world || connection != state.key || connection->StateField() == EConnectionState::USOCK_Closed ||
			    g_clock - stats.last_clock > 3600)
			{
				state.Reset(nullptr);
				continue;
			}
			if (g_settings.pc_structure_skins_delay_seconds <= 0 ||
			    g_clock - stats.first_clock < g_settings.pc_structure_skins_delay_seconds || !state.Pending())
				continue;

			if (stats.start_clock == 0)
			{
				stats.start_clock = g_clock;
				Log::GetLog()->info("PC skin delay: filling in skins for a PC connection after {} s ({} structures queued, {} per second)",
					g_clock - stats.first_clock, state.Pending(), g_settings.pc_structure_skins_per_second);
			}
			const auto start = std::chrono::steady_clock::now();
			int budget = g_settings.pc_structure_skins_per_second;
			try
			{
				while (budget > 0 && state.Pending())
				{
					--budget;
					const unsigned id = state.ReleaseOne();
					APrimalStructure* structure = APrimalStructure::GetFromID(world, id);
					if (!structure)
						continue;
					structure->FlushNetDormancy();
					structure->ForceNetUpdate(false, false, false);
					++stats.released;
				}
			}
			catch (...)
			{
			}
			const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			stats.flush_us += us;
			stats.max_tick_us = (std::max)(stats.max_tick_us, us);
			if (!state.Pending() && !stats.initial_fill_reported)
			{
				stats.initial_fill_reported = true;
				Log::GetLog()->info("PC skin delay: done for a PC connection: {} released over {} s, {} plain sends, flush time {} us total, {} us longest tick",
					stats.released, g_clock - stats.start_clock, stats.deferred, stats.flush_us, stats.max_tick_us);
			}
		}
	}
}

PluginGuards::HookGuard g_rpc_hook;       // installed by EnsureChannelHook, reset in Plugin_Unload

void EnsureChannelHook()
{
	if (!g_request_hook.Installed() && (g_settings.block_item_skins_for_consoles || g_settings.unequip_skin_items_for_consoles))
	{
		g_request_hook = TryHook(kHookRequestItems, &Hook_UPrimalInventoryComponent_ServerRequestItems,
			&UPrimalInventoryComponent_ServerRequestItems_original);
		Log::GetLog()->info("Hook (item request filter): ServerRequestItems {}", g_request_hook.Installed() ? "ok" : "FAILED");
	}
	if (!g_add_item_hook.Installed() && g_settings.block_item_skins_for_consoles)
	{
		g_add_item_hook = TryHook(kHookAddActorItem, &Hook_AShooterPlayerController_ClientAddActorItem,
			&AShooterPlayerController_ClientAddActorItem_original);
		Log::GetLog()->info("Hook (single item filter): ClientAddActorItem {}", g_add_item_hook.Installed() ? "ok" : "FAILED");
	}
	if (!g_channel_hook.Installed() && (g_settings.block_structure_skins_for_consoles || g_settings.block_item_skins_for_consoles
		|| g_settings.pc_structure_skins_delay_seconds > 0))
	{
		g_channel_hook = TryHook(kHookReplicateActor, &Hook_UActorChannel_ReplicateActor, &UActorChannel_ReplicateActor_original);
		Log::GetLog()->info("Hook (per-viewer structure and weapon skins): ReplicateActor {}", g_channel_hook.Installed() ? "ok" : "FAILED");
	}
	if (!g_rpc_hook.Installed() && g_settings.block_structure_skins_for_consoles)
	{
		g_rpc_hook = TryHook(kHookRemoteFunction, &Hook_UNetDriver_ProcessRemoteFunctionForChannelPrivate,
			&UNetDriver_ProcessRemoteFunctionForChannelPrivate_original);
		Log::GetLog()->info("Hook (skin multicast filter): ProcessRemoteFunctionForChannelPrivate {}", g_rpc_hook.Installed() ? "ok" : "FAILED");
	}
}

// ----------------------------------------------------------------------------------------------
// Plugin entry points
// ----------------------------------------------------------------------------------------------

extern "C" __declspec(dllexport) void Plugin_Init()
{
	if (g_game_thread.load() != 0)
		return;

	g_registrations = std::make_unique<Registrations>();
	g_structure_batch.reserve(1000);
	Log::Get().Init(PROJECT_NAME);
	GetAddress(static_cast<const void*>(nullptr), "UNetConnection.State");

	std::string error;
	if (!ReloadSettings(error))
	{
		ApplySettings(SafeFallbackSettings());
		g_config_error = error;
		Log::GetLog()->error("************************************************************************");
		Log::GetLog()->error("CONFIG NOT LOADED: {}", error);
		Log::GetLog()->error("Running on FALLBACK settings: console skin blocking ON (structures and items), everything else OFF");
		Log::GetLog()->error("(strips, player commands, PC skin delay). Fix config.json and run {}", kReloadCommand);
		Log::GetLog()->error("************************************************************************");
		g_budget.Reset(g_settings.max_detail_lines_per_summary);
	}

	// The plugin keeps running (and logs FAILED) when one of these can't be installed.
	auto& hooks = g_registrations->hooks;
	hooks.push_back(TryHook(kHookItemNetInfo, &Hook_UPrimalItem_GetItemNetInfo, &UPrimalItem_GetItemNetInfo_original));
	const bool ok_item = hooks.back().Installed();
	hooks.push_back(TryHook(kSetSkinSymbol, &Hook_APrimalStructure_SetStructureSkin, &APrimalStructure_SetStructureSkin_original));
	const bool ok_apply = hooks.back().Installed();
	Log::GetLog()->info("Hooks: item net info {}, skin apply guard {}", ok_item ? "ok" : "FAILED", ok_apply ? "ok" : "FAILED");
	hooks.push_back(TryHook(kHookInitFromNetInfo, &Hook_UPrimalItem_InitFromNetInfo, &UPrimalItem_InitFromNetInfo_original));
	const bool ok_init = hooks.back().Installed();
	hooks.push_back(TryHook(kHookLoadedFromSave, &Hook_UPrimalItem_InventoryLoadedFromSaveGame, &UPrimalItem_InventoryLoadedFromSaveGame_original));
	const bool ok_load = hooks.back().Installed();
	Log::GetLog()->info("Hook (saved item strip): InventoryLoadedFromSaveGame {}", ok_load ? "ok" : "FAILED");
	hooks.push_back(TryHook(kHookUseItemOntoItem, &Hook_UPrimalItem_UseItemOntoItem, &UPrimalItem_UseItemOntoItem_original));
	const bool ok_use = hooks.back().Installed();
	Log::GetLog()->info("Hook (item skin apply guard): UseItemOntoItem {}", ok_use ? "ok" : "FAILED");
	Log::GetLog()->info("Hook (item strip on entry): InitFromNetInfo {}", ok_init ? "ok" : "FAILED");

	AddBoth<&RunReload>(kReloadCommand);
	AddBoth<&RunScan>(kScanCommand);
	AddBoth<&RunStrip>(kStripCommand);
	AddBoth<&RunRestore>(kRestoreCommand);
	AddBoth<&RunStatus>(kStatusCommand);
	AddBoth<&RunStripTribe>(kStripTribeCommand);
	AddBoth<&RunResetPlayer>(kResetPlayerCommand);
	LoadPreferences();
	{
		auto& chat = g_registrations->chat;   // the guards remember exactly what was added
		if (g_settings.enable_player_hide_commands)
		{
			chat.push_back(PluginGuards::ChatCommand(FString(g_settings.hide_skins_command), &ChatHide));
			chat.push_back(PluginGuards::ChatCommand(FString(g_settings.show_skins_command), &ChatShow));
		}
		if (g_settings.enable_player_strip)
			chat.push_back(PluginGuards::ChatCommand(FString(g_settings.strip_skins_command), &ChatStrip));
	}
	g_registrations->commands.push_back(PluginGuards::TimerCallback(kTimerId, &OnTimer));

	g_game_thread.store(GetCurrentThreadId());
	EnsureChannelHook();

	g_alive = true;
	Log::GetLog()->info("CosmeticsDisabler {} loaded: console blocking structures {} items {}, PC skin delay {}, strip {}, filter items {}, "
		"strip items on entry {}, block skin apply {}, strip on map load {}", kPluginVersion, g_settings.block_structure_skins_for_consoles ? "ON" : "off",
		g_settings.block_item_skins_for_consoles ? "ON" : "off", g_settings.pc_structure_skins_delay_seconds > 0
			? std::to_string(g_settings.pc_structure_skins_delay_seconds) + " s" : std::string("off"),
		g_settings.enable_strip ? "ENABLED" : "off", g_settings.filter_items ? "ON" : "off", g_settings.strip_items_on_entry ? "ON" : "off",
		g_settings.block_skin_apply ? "ON" : "off", g_settings.strip_on_map_load ? "ON" : "off");
}

extern "C" __declspec(dllexport) void Plugin_Unload()
{
	if (!g_game_thread.exchange(0))
		return;
	g_alive = false;
	g_run = Run::Idle;
	g_backup_writer.Finish();
	g_backup_results.Clear();
	g_structure_batch.clear();
	g_saved_item_batch.clear();
	g_saved_item_backup_pending = false;
	g_saved_item_backup_name.clear();
	g_saved_items_skipped = 0;
	if (g_item_backup.is_open())
		g_item_backup.close();

	g_registrations->commands.clear();   // the timer and the admin commands
	g_registrations->chat.clear();
	g_scope_team = 0;
	g_scope_requester.clear();
	g_scope_admin = false;
	SaveChoicesTick();   // a choice changed in the last second; queued database jobs still run before the worker stops
	g_watched_sessions.clear();
	g_short_sessions.Clear();
	g_notices.clear();
	StopPreferenceDb();

	g_registrations.reset();   // disables the always-installed hooks that installed
	g_channel_hook.Reset();
	g_rpc_hook.Reset();
	g_add_item_hook.Reset();
	if (g_request_hook.Installed())
	{
		g_request_hook.Reset();
		g_request = ItemRequest{};
	}
	g_class_cache.Clear();
	g_weapon_logged.Clear();
	for (auto& state : g_pc_skin_delay)
		state.Reset(nullptr);
	g_last_pc_delay = nullptr;
	g_connection_info.Clear();
	g_weapon_class = nullptr;

	g_counters.Clear();
}
