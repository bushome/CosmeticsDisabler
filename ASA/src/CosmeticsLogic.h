#pragma once

// Pure logic for CosmeticsDisabler: config parsing, skin classification, strip and blocking policy, backup lines,
// status counters and formatting.
//
// This header deliberately has no dependency on the game or on server API game types (only on the
// nlohmann json.hpp that ships with AsaApi), so it can be compiled and unit-tested on any machine.
// See tests/logic_tests.cpp.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"

namespace CosmeticsLogic
{
	inline std::string ToLower(std::string text)
	{
		std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return text;
	}

	// ------------------------------------------------------------------------------------------
	// Skin groups per player
	// ------------------------------------------------------------------------------------------

	// What a player can hide or keep separately. Items = armor, weapon and outfit skins.
	enum class SkinGroups : unsigned char { None = 0, Structures = 1, Items = 2, All = 3 };

	constexpr SkinGroups operator|(SkinGroups a, SkinGroups b)
	{
		return static_cast<SkinGroups>(static_cast<unsigned char>(a) | static_cast<unsigned char>(b));
	}
	constexpr SkinGroups Without(SkinGroups from, SkinGroups removed)
	{
		return static_cast<SkinGroups>(static_cast<unsigned char>(from) & ~static_cast<unsigned char>(removed));
	}
	constexpr SkinGroups Common(SkinGroups a, SkinGroups b)
	{
		return static_cast<SkinGroups>(static_cast<unsigned char>(a) & static_cast<unsigned char>(b));
	}
	constexpr bool Overlaps(SkinGroups a, SkinGroups b) { return Common(a, b) != SkinGroups::None; }

	// The word used in chat, in the lists and in the database.
	inline const char* GroupsWord(SkinGroups groups)
	{
		switch (groups)
		{
		case SkinGroups::Structures: return "structures";
		case SkinGroups::Items: return "items";
		case SkinGroups::All: return "all";
		default: return "none";
		}
	}

	// For messages to players.
	inline const char* GroupsText(SkinGroups groups)
	{
		switch (groups)
		{
		case SkinGroups::Structures: return "structure skins";
		case SkinGroups::Items: return "armor, weapon and outfit skins";
		case SkinGroups::All: return "all skins";
		default: return "no skins";
		}
	}

	// "structures", "items" or "all", any case. Nothing for any other word.
	inline std::optional<SkinGroups> GroupsFromWord(const std::string& word)
	{
		const std::string lower = ToLower(word);
		if (lower == "all")
			return SkinGroups::All;
		if (lower == "structures" || lower == "structure")
			return SkinGroups::Structures;
		if (lower == "items" || lower == "item")
			return SkinGroups::Items;
		return std::nullopt;
	}

	// What a player will see, for messages that start with "After you relog, ".
	inline const char* OutcomeText(SkinGroups hidden)
	{
		switch (hidden)
		{
		case SkinGroups::Structures: return "structure skins are hidden; armor, weapon and outfit skins show";
		case SkinGroups::Items: return "armor, weapon and outfit skins are hidden; structure skins show";
		case SkinGroups::All: return "all skins are hidden";
		default: return "all skins show";
		}
	}

	inline bool IsValidPlayerId(const std::string& id)
	{
		return !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) != 0; });
	}

	// A value per player, by EOS ID (stored lower case). A default value means the player is not in the list.
	template <class Value>
	class PlayerMap
	{
	public:
		Value Get(const std::string& eos_id) const
		{
			const auto found = players_.find(ToLower(eos_id));
			return found != players_.end() ? found->second : Value{};
		}
		// Returns true when the list changed.
		bool Set(const std::string& eos_id, const Value& value)
		{
			if (!IsValidPlayerId(eos_id) || Get(eos_id) == value)
				return false;
			if (value == Value{})
				players_.erase(ToLower(eos_id));
			else
				players_[ToLower(eos_id)] = value;
			return true;
		}
		size_t Size() const { return players_.size(); }
		bool Empty() const { return players_.empty(); }
		void Clear() { players_.clear(); }
		auto begin() const { return players_.begin(); }
		auto end() const { return players_.end(); }

	private:
		std::map<std::string, Value> players_;
	};

	// AllowSkinsForPlayers
	using PlayerGroups = PlayerMap<SkinGroups>;

	// Adds one entry: "<id>" (all skins), "<id> structures" or "<id> items". An ID listed twice gets both groups.
	// Returns false when the entry is not valid.
	inline bool AddPlayerGroups(PlayerGroups& players, const std::string& entry)
	{
		std::istringstream words(entry);
		std::string id, word, extra;
		words >> id >> word >> extra;
		const auto groups = word.empty() ? std::optional<SkinGroups>(SkinGroups::All) : GroupsFromWord(word);
		if (!IsValidPlayerId(id) || !groups || !extra.empty())
			return false;
		players.Set(id, players.Get(id) | *groups);
		return true;
	}

	// ------------------------------------------------------------------------------------------
	// Player choices (/hideskins, /showskins)
	// ------------------------------------------------------------------------------------------

	// hide: hidden whatever the platform. show: turned back on although the platform is blocked (counts only as far as
	// PlayersMayUnblock allows). A group is never in both.
	struct SkinChoice
	{
		SkinGroups hide = SkinGroups::None;
		SkinGroups show = SkinGroups::None;
		bool operator==(const SkinChoice&) const = default;
	};
	using PlayerChoices = PlayerMap<SkinChoice>;

	constexpr SkinChoice kHideAll{ SkinGroups::All, SkinGroups::None };

	// How a choice is stored: "hide", "show items", "hide structures, show items", ...
	inline std::string ChoiceText(const SkinChoice& choice)
	{
		std::string out;
		const auto add = [&out](const char* verb, SkinGroups groups)
		{
			if (groups == SkinGroups::None)
				return;
			out += (out.empty() ? "" : ", ") + std::string(verb);
			if (groups != SkinGroups::All)
				out += std::string(" ") + GroupsWord(groups);
		};
		add("hide", choice.hide);
		add("show", choice.show);
		return out;
	}

	inline std::optional<SkinChoice> ChoiceFromText(const std::string& text)
	{
		SkinChoice out;
		std::istringstream parts(text);
		std::string part;
		while (std::getline(parts, part, ','))
		{
			std::istringstream words(part);
			std::string verb, word, extra;
			words >> verb >> word >> extra;
			const auto groups = word.empty() ? std::optional<SkinGroups>(SkinGroups::All) : GroupsFromWord(word);
			if (!groups || !extra.empty() || (verb != "hide" && verb != "show"))
				return std::nullopt;
			SkinGroups& target = verb == "hide" ? out.hide : out.show;
			target = target | *groups;
		}
		if (out == SkinChoice{} || Overlaps(out.hide, out.show))
			return std::nullopt;
		return out;
	}

	// The choices file. "Hide all" is written as the plain ID, as before 1.4.
	inline nlohmann::json ChoicesToJson(const PlayerChoices& choices)
	{
		nlohmann::json list = nlohmann::json::array();
		for (const auto& [id, choice] : choices)
			list.push_back(choice == kHideAll ? id : id + " " + ChoiceText(choice));
		return nlohmann::json{ {"HiddenSkinsPlayers", list} };
	}

	// Bad entries are skipped; a file that is not the expected shape throws.
	inline PlayerChoices ChoicesFromJson(const nlohmann::json& root)
	{
		if (!root.is_object() || !root.contains("HiddenSkinsPlayers") || !root.at("HiddenSkinsPlayers").is_array())
			throw std::runtime_error("expected {\"HiddenSkinsPlayers\": [ ... ]}");
		PlayerChoices out;
		for (const auto& item : root.at("HiddenSkinsPlayers"))
		{
			if (!item.is_string())
				continue;
			const std::string entry = item.get<std::string>();
			const size_t space = entry.find(' ');
			const auto choice = space == std::string::npos ? std::optional<SkinChoice>(kHideAll) : ChoiceFromText(entry.substr(space + 1));
			if (choice)
				out.Set(entry.substr(0, space), *choice);
		}
		return out;
	}

	// /hideskins sets what is hidden and takes those groups out of what was turned on.
	inline SkinChoice ApplyHide(const SkinChoice& before, SkinGroups groups)
	{
		return { groups, Without(before.show, groups) };
	}

	// /showskins takes the groups out of what is hidden. Groups blocked on the player's platform are turned on as far as the
	// operator allows it; `refused` gets the rest.
	inline SkinChoice ApplyShow(const SkinChoice& before, SkinGroups groups, SkinGroups blocked, SkinGroups may_unblock, SkinGroups& refused)
	{
		const SkinGroups wanted = Common(groups, blocked);
		refused = Without(wanted, may_unblock);
		return { Without(before.hide, groups), before.show | Common(wanted, may_unblock) };
	}

	// Finds players who keep dropping out shortly after joining, which is what a crash at a skinned base looks like. The
	// server cannot tell a crash from quitting, so it takes several short sessions, each followed quickly by the next join.
	class ShortSessionGuard
	{
	public:
		static constexpr int kSessionsInARow = 2;
		static constexpr long long kRejoinWindowSeconds = 15 * 60;   // a console needs a few minutes to start the game again

		// A new connection. True when the last kSessionsInARow sessions were all short; the count then starts again.
		bool Join(const std::string& id, long long now, long long limit_seconds)
		{
			const auto found = sessions_.find(id);
			int in_a_row = 0;
			if (found != sessions_.end())
			{
				const Session& last = found->second;
				if (last.last_heard - last.start <= limit_seconds && now - last.last_heard <= kRejoinWindowSeconds)
					in_a_row = last.short_in_a_row + 1;
			}
			const bool tripped = in_a_row >= kSessionsInARow;
			sessions_[id] = Session{ now, now, tripped ? 0 : in_a_row };
			return tripped;
		}
		// The client was heard from.
		void Heard(const std::string& id, long long now)
		{
			const auto found = sessions_.find(id);
			if (found != sessions_.end())
				found->second.last_heard = now;
		}
		void Forget(const std::string& id) { sessions_.erase(id); }
		void Prune(long long now)
		{
			std::erase_if(sessions_, [now](const auto& entry) { return now - entry.second.last_heard > kRejoinWindowSeconds; });
		}
		size_t Size() const { return sessions_.size(); }
		void Clear() { sessions_.clear(); }

	private:
		struct Session
		{
			long long start = 0;
			long long last_heard = 0;
			int short_in_a_row = 0;
		};
		std::map<std::string, Session> sessions_;
	};

	// ------------------------------------------------------------------------------------------
	// Settings
	// ------------------------------------------------------------------------------------------

	// Where /hideskins choices are kept: a file per server, or a MariaDB/MySQL table shared by a cluster.
	struct PreferenceDb
	{
		std::string host = "127.0.0.1";
		int port = 3306;
		std::string user;
		std::string password;
		std::string name = "cosmeticsdisabler";   // database (schema) name
		std::string table = "hidden_skins_players";
		bool ssl = false;                          // false = plain connection (local / LAN MariaDB without TLS)

		bool operator==(const PreferenceDb& o) const
		{
			return host == o.host && port == o.port && user == o.user && password == o.password && name == o.name && table == o.table && ssl == o.ssl;
		}
	};

	struct Settings
	{
		bool backup_stripped_items = true;       // write a line per item skin removed (items-<time>.jsonl) before removing it
		bool strip_items_on_load = false;        // remove the skin (game removal call) from items as they are rebuilt from the save
		bool strip_items_on_entry = false;       // blank the skin in item data before an item is built (restores, transfers, drops)
		bool read_connection_platform = true;    // read UNetConnection::ConnectionPlatform (a byte) for each viewer's connection
		bool block_structure_skins_for_consoles = true;  // blank structure skins on console connections only (ReplicateActor)
		bool block_item_skins_for_consoles = true;  // blank item skins in the item data sent to console viewers only (ServerRequestItems)
		bool unequip_skin_items_for_consoles = true;  // EXPERIMENTAL: equipped skin items (bIsItemSkin) are sent to console viewers as not equipped
		std::vector<int> block_skins_for_platforms = {3, 4, 5}; // connection platform values that get no skins (3 Series X, 4 Series S, 5 PS5)
		bool block_skins_for_unknown_platforms = true;          // platform values that are not 1, 3, 4 or 5 (2, 6, others, unread) get no skins either
		PlayerGroups allow_skins_for_players;  // players who keep all or some skins on a blocked platform
		std::vector<std::string> treat_as_console_players; // testing: EOS IDs whose connection counts as a console
		int summary_interval_seconds = 30;       // how often the Status counters and the per-event log limit reset
		int max_detail_lines_per_summary = 50;   // cap on per-event log lines (blocked applies, blanked items, item strips) per interval
		int scan_actors_per_tick = 20000;        // actors looked at per timer tick by Scan / Strip
		int pc_structure_skins_delay_seconds = 0;   // PC players see skinned structures plain for this long after their first one, then the skins fill in (0 = off)
		int pc_structure_skins_per_second = 50;     // structure skins filled in per second per PC player after the delay

		bool enable_strip = false;               // Strip with "confirm" and Restore do nothing unless this is true
		std::string strip_mode = "All";          // "All" (custom + official skins) or "CustomOnly"
		std::vector<std::string> allow_skin_classes; // skin class names that are never stripped
		int strip_per_tick = 50;                 // structures changed per timer tick (one tick = one second)

		bool filter_items = false;               // blank item skins in the data sent to clients (server items are untouched)
		bool filter_item_custom_data = false;    // experimental: also clear custom item data on the client copy of filtered items
		bool block_skin_apply = false;           // refuse new structure skin applications that StripMode would strip
		bool strip_on_map_load = false;          // strip automatically once after the map has loaded (needs EnableStrip)
		int strip_on_map_load_delay_seconds = 120;
		int strip_repeat_minutes = 0;            // strip again every N minutes after the first run (0 = never)
		std::string block_skin_apply_message;    // told to the nearest player when a skin apply is refused ("" = silent)

		// Player chat commands (off unless enabled). Command names include the slash, as typed in chat.
		bool enable_player_hide_commands = false; // players opt themselves in and out of console-style skin hiding
		SkinGroups players_may_unblock = SkinGroups::None;   // what /showskins may turn back on for a player on a blocked platform
		int auto_reblock_seconds = 180;          // a session shorter than this counts as short; two in a row block structure skins again (0 = off)
		std::string hide_skins_command = "/hideskins";
		std::string show_skins_command = "/showskins";
		bool enable_player_strip = false;        // a player strips the skins of their own tribe's structures (report, then confirm)
		std::string strip_skins_command = "/stripskins";
		int player_strip_cooldown_minutes = 30;  // per tribe, after a confirmed strip
		bool preferences_in_database = false;    // PlayerPreferenceStorage: "File" (false) or "Database" (true)
		PreferenceDb db;
		int database_refresh_seconds = 30;       // how often the table is read again (picks up choices made on other servers)
	};

	// A database or table name used in SQL text without quoting tricks: letters, digits and underscores only.
	inline bool IsValidSqlName(const std::string& name)
	{
		if (name.empty() || name.size() > 64)
			return false;
		for (unsigned char c : name)
			if (!std::isalnum(c) && c != '_')
				return false;
		return true;
	}

	// Used when config.json cannot be read at load: the defaults, but with the console blocking ON, so a typo in the
	// config never quietly sends skins to consoles. Everything else (strips, player commands, the PC skin delay) stays off.
	inline Settings SafeFallbackSettings()
	{
		Settings s;
		s.read_connection_platform = true;
		s.block_structure_skins_for_consoles = true;
		s.block_item_skins_for_consoles = true;
		return s;
	}

	namespace detail
	{
		inline bool EqualsIgnoringCase(const std::string& left, const std::string& right)
		{
			return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(),
				[](unsigned char a, unsigned char b) { return a == b || std::tolower(a) == std::tolower(b); });
		}

		// An EOS ID as the game reports it: 32 hexadecimal digits.
		inline bool IsEosId(const std::string& id)
		{
			return id.size() == 32 && std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
		}

		inline bool ReadBool(const nlohmann::json& root, const char* key, bool fallback)
		{
			if (!root.contains(key))
				return fallback;
			const auto& value = root.at(key);
			if (!value.is_boolean())
				throw std::runtime_error(std::string(key) + " must be true or false");
			return value.get<bool>();
		}

		inline int ReadInt(const nlohmann::json& root, const char* key, int fallback, int lo, int hi)
		{
			if (!root.contains(key))
				return fallback;
			const auto& value = root.at(key);
			if (!value.is_number_integer())
				throw std::runtime_error(std::string(key) + " must be a whole number");
			const long long raw = value.get<long long>();
			if (raw < lo || raw > hi)
				throw std::runtime_error(std::string(key) + " must be between " + std::to_string(lo) + " and " + std::to_string(hi));
			return static_cast<int>(raw);
		}

		// A chat command: "/" followed by 1-30 letters, digits or underscores.
		inline bool IsValidChatCommand(const std::string& name)
		{
			if (name.size() < 2 || name.size() > 31 || name[0] != '/')
				return false;
			for (size_t i = 1; i < name.size(); ++i)
			{
				const unsigned char c = static_cast<unsigned char>(name[i]);
				if (!std::isalnum(c) && c != '_')
					return false;
			}
			return true;
		}

		inline void ReadText(const nlohmann::json& root, const char* key, std::string& out, size_t max_len)
		{
			if (!root.contains(key))
				return;
			const auto& value = root.at(key);
			if (!value.is_string())
				throw std::runtime_error(std::string("Database.") + key + " must be text");
			if (value.get<std::string>().size() > max_len)
				throw std::runtime_error(std::string("Database.") + key + " is too long");
			out = value.get<std::string>();
		}

		inline void ReadCommand(const nlohmann::json& root, const char* key, std::string& out)
		{
			if (!root.contains(key))
				return;
			const auto& value = root.at(key);
			if (!value.is_string() || !IsValidChatCommand(value.get<std::string>()))
				throw std::runtime_error(std::string(key) + " must be a slash and 1-30 letters, digits or underscores, e.g. /hideskins");
			out = value.get<std::string>();
		}
	} // namespace detail

	// Throws std::runtime_error with a readable message on a bad value. Unknown keys are ignored.
	inline Settings ParseSettings(const nlohmann::json& root)
	{
		if (!root.is_object())
			throw std::runtime_error("config.json must contain a JSON object");

		Settings s;
		s.strip_items_on_entry = detail::ReadBool(root, "StripItemsOnEntry", s.strip_items_on_entry);
		s.strip_items_on_load = detail::ReadBool(root, "StripSavedItems", s.strip_items_on_load);
		s.backup_stripped_items = detail::ReadBool(root, "BackupStrippedItems", s.backup_stripped_items);
		s.read_connection_platform = detail::ReadBool(root, "ReadConnectionPlatform", s.read_connection_platform);
		s.block_structure_skins_for_consoles = detail::ReadBool(root, "BlockStructureSkinsForConsoles", s.block_structure_skins_for_consoles);
		s.unequip_skin_items_for_consoles = detail::ReadBool(root, "UnequipSkinItemsForConsoles", s.unequip_skin_items_for_consoles);
		s.block_item_skins_for_consoles = detail::ReadBool(root, "BlockItemSkinsForConsoles", s.block_item_skins_for_consoles);
		if (root.contains("BlockSkinsForPlatforms"))
		{
			const auto& list = root.at("BlockSkinsForPlatforms");
			if (!list.is_array())
				throw std::runtime_error("BlockSkinsForPlatforms must be a list of numbers, e.g. [3, 4, 5]");
			s.block_skins_for_platforms.clear();
			for (const auto& v : list)
			{
				if (!v.is_number_integer() || v.get<long long>() < 0 || v.get<long long>() > 255)
					throw std::runtime_error("BlockSkinsForPlatforms entries must be whole numbers from 0 to 255");
				const int value = v.get<int>();
				if (std::find(s.block_skins_for_platforms.begin(), s.block_skins_for_platforms.end(), value) == s.block_skins_for_platforms.end())
					s.block_skins_for_platforms.push_back(value);
			}
		}
		s.block_skins_for_unknown_platforms = detail::ReadBool(root, "BlockSkinsForUnknownPlatforms", s.block_skins_for_unknown_platforms);
		s.summary_interval_seconds = detail::ReadInt(root, "SummaryInterval_Seconds", s.summary_interval_seconds, 5, 3600);
		s.max_detail_lines_per_summary = detail::ReadInt(root, "MaxDetailLinesPerSummary", s.max_detail_lines_per_summary, 0, 1000);
		s.scan_actors_per_tick = detail::ReadInt(root, "ScanActorsPerTick", s.scan_actors_per_tick, 100, 1000000);
		// Names before 0.7 (DeferStructureSkins_Seconds, ReleaseStructureSkinsPerSecond) are still read when the new one is absent.
		s.pc_structure_skins_delay_seconds = detail::ReadInt(root, root.contains("PCStructureSkinsDelay_Seconds") ? "PCStructureSkinsDelay_Seconds"
			: "DeferStructureSkins_Seconds", s.pc_structure_skins_delay_seconds, 0, 600);
		s.pc_structure_skins_per_second = detail::ReadInt(root, root.contains("PCStructureSkinsPerSecond") ? "PCStructureSkinsPerSecond"
			: "ReleaseStructureSkinsPerSecond", s.pc_structure_skins_per_second, 1, 5000);

		s.enable_strip = detail::ReadBool(root, "EnableStrip", s.enable_strip);
		s.strip_per_tick = detail::ReadInt(root, "StripPerTick", s.strip_per_tick, 1, 1000);

		s.filter_items = detail::ReadBool(root, "FilterItems", s.filter_items);
		s.filter_item_custom_data = detail::ReadBool(root, "FilterItemCustomData", s.filter_item_custom_data);
		s.block_skin_apply = detail::ReadBool(root, "BlockSkinApply", s.block_skin_apply);
		s.strip_on_map_load = detail::ReadBool(root, "StripOnMapLoad", s.strip_on_map_load);
		s.strip_on_map_load_delay_seconds = detail::ReadInt(root, "StripOnMapLoadDelay_Seconds", s.strip_on_map_load_delay_seconds, 10, 3600);
		s.strip_repeat_minutes = detail::ReadInt(root, "StripRepeat_Minutes", s.strip_repeat_minutes, 0, 1440);
		if (root.contains("BlockSkinApplyMessage"))
		{
			const auto& message = root.at("BlockSkinApplyMessage");
			if (!message.is_string())
				throw std::runtime_error("BlockSkinApplyMessage must be text");
			s.block_skin_apply_message = message.get<std::string>();
			if (s.block_skin_apply_message.size() > 300)
				throw std::runtime_error("BlockSkinApplyMessage must be at most 300 characters");
		}

		s.enable_player_hide_commands = detail::ReadBool(root, "EnablePlayerHideCommands", s.enable_player_hide_commands);
		s.enable_player_strip = detail::ReadBool(root, "EnablePlayerStrip", s.enable_player_strip);
		s.player_strip_cooldown_minutes = detail::ReadInt(root, "PlayerStripCooldown_Minutes", s.player_strip_cooldown_minutes, 0, 1440);
		if (root.contains("PlayersMayUnblock"))
		{
			const auto& value = root.at("PlayersMayUnblock");
			const std::string word = value.is_string() ? ToLower(value.get<std::string>()) : std::string();
			const auto groups = word == "none" ? std::optional<SkinGroups>(SkinGroups::None) : GroupsFromWord(word);
			if (!groups)
				throw std::runtime_error("PlayersMayUnblock must be \"None\", \"Items\", \"Structures\" or \"All\"");
			s.players_may_unblock = *groups;
		}
		s.auto_reblock_seconds = detail::ReadInt(root, "AutoReblock_Seconds", s.auto_reblock_seconds, 0, 900);
		detail::ReadCommand(root, "HideSkinsCommand", s.hide_skins_command);
		detail::ReadCommand(root, "ShowSkinsCommand", s.show_skins_command);
		detail::ReadCommand(root, "StripSkinsCommand", s.strip_skins_command);
		s.database_refresh_seconds = detail::ReadInt(root, "DatabaseRefresh_Seconds", s.database_refresh_seconds, 5, 3600);
		if (root.contains("PlayerPreferenceStorage"))
		{
			const auto& v = root.at("PlayerPreferenceStorage");
			if (!v.is_string() || (v.get<std::string>() != "File" && v.get<std::string>() != "Database"))
				throw std::runtime_error("PlayerPreferenceStorage must be \"File\" or \"Database\"");
			s.preferences_in_database = v.get<std::string>() == "Database";
		}
		if (root.contains("Database"))
		{
			const auto& d = root.at("Database");
			if (!d.is_object())
				throw std::runtime_error("Database must be an object with Host, Port, User, Password, Name, Table, Ssl");
			detail::ReadText(d, "Host", s.db.host, 255);
			s.db.port = detail::ReadInt(d, "Port", s.db.port, 1, 65535);
			detail::ReadText(d, "User", s.db.user, 128);
			detail::ReadText(d, "Password", s.db.password, 256);
			detail::ReadText(d, "Name", s.db.name, 64);
			detail::ReadText(d, "Table", s.db.table, 64);
			s.db.ssl = detail::ReadBool(d, "Ssl", s.db.ssl);
			if (!IsValidSqlName(s.db.name))
				throw std::runtime_error("Database.Name must be 1-64 letters, digits or underscores");
			if (!IsValidSqlName(s.db.table))
				throw std::runtime_error("Database.Table must be 1-64 letters, digits or underscores");
		}
		if (s.preferences_in_database && (s.db.host.empty() || s.db.user.empty()))
			throw std::runtime_error("PlayerPreferenceStorage is \"Database\": set Database.Host and Database.User");

		if (root.contains("StripMode"))
		{
			const auto& mode = root.at("StripMode");
			if (!mode.is_string())
				throw std::runtime_error("StripMode must be \"All\" or \"CustomOnly\"");
			const std::string text = mode.get<std::string>();
			if (text != "All" && text != "CustomOnly")
				throw std::runtime_error("StripMode must be \"All\" or \"CustomOnly\"");
			s.strip_mode = text;
		}

		if (root.contains("AllowSkinsForPlayers"))
		{
			const auto& list = root.at("AllowSkinsForPlayers");
			if (!list.is_array())
				throw std::runtime_error("AllowSkinsForPlayers must be a list of EOS IDs");
			for (const auto& item : list)
			{
				if (!item.is_string())
					throw std::runtime_error("AllowSkinsForPlayers must be a list of EOS IDs in quotes");
				const std::string entry = item.get<std::string>();
				if (entry.empty())
					continue;
				if (!detail::IsEosId(entry.substr(0, entry.find(' '))) || !AddPlayerGroups(s.allow_skins_for_players, entry))
					throw std::runtime_error("AllowSkinsForPlayers: \"" + entry
						+ "\" must be an EOS ID (32 characters, 0-9 and a-f), alone or followed by structures or items");
			}
		}

		if (root.contains("TreatAsConsolePlayers"))
		{
			const auto& list = root.at("TreatAsConsolePlayers");
			if (!list.is_array())
				throw std::runtime_error("TreatAsConsolePlayers must be a list of EOS IDs");
			for (const auto& item : list)
			{
				if (!item.is_string())
					throw std::runtime_error("TreatAsConsolePlayers must be a list of EOS IDs");
				const std::string id = item.get<std::string>();
				if (!id.empty())
					s.treat_as_console_players.push_back(id);
			}
		}

		if (root.contains("AllowSkinClasses"))
		{
			const auto& list = root.at("AllowSkinClasses");
			if (!list.is_array())
				throw std::runtime_error("AllowSkinClasses must be a list of class names");
			for (const auto& item : list)
			{
				if (!item.is_string())
					throw std::runtime_error("AllowSkinClasses must be a list of class names");
				const std::string name = item.get<std::string>();
				if (!name.empty())
					s.allow_skin_classes.push_back(name);
			}
		}
		return s;
	}

	// ------------------------------------------------------------------------------------------
	// Structure skins: classification and strip policy
	// ------------------------------------------------------------------------------------------

	enum class SkinKind
	{
		None,
		Official,   // the skin class is a tileset itself (StructureSkin_Tileset_LC_C, Tileset_Frontier, ...), id 0
		Custom      // StructureSkinCustomBP_C with a non-zero skin id, or a non-zero id with no class
	};

	// skin_class_name is the class name of the replicated skin class, or the local one when that is
	// null ("(null)" or "" when neither is set).
	inline SkinKind ClassifySkin(const std::string& skin_class_name, long long skin_id)
	{
		if (skin_id != 0)
			return SkinKind::Custom;
		if (skin_class_name == "StructureSkinCustomBP_C")
			return SkinKind::Custom;
		if (skin_class_name.empty() || skin_class_name == "(null)")
			return SkinKind::None;
		return SkinKind::Official;
	}

	inline const char* SkinKindName(SkinKind kind)
	{
		switch (kind)
		{
		case SkinKind::Official: return "official";
		case SkinKind::Custom: return "custom";
		default: return "none";
		}
	}

	inline bool IsAllowed(const Settings& s, const std::string& skin_class_name)
	{
		for (const std::string& name : s.allow_skin_classes)
			if (detail::EqualsIgnoringCase(name, skin_class_name))
				return true;
		return false;
	}

	inline bool ShouldStrip(const Settings& s, SkinKind kind, const std::string& skin_class_name)
	{
		if (kind == SkinKind::None)
			return false;
		if (IsAllowed(s, skin_class_name))
			return false;
		if (s.strip_mode == "CustomOnly")
			return kind == SkinKind::Custom;
		return true;
	}

	// Item skins: official skin class (mod id 0) or a mod cosmetic id; the item's skin class name is
	// "(null)" when only a mod id is set.
	inline SkinKind ItemSkinKind(const std::string& skin_class_name, long long mod_id)
	{
		return ClassifySkin(skin_class_name, mod_id > 0 ? mod_id : 0);
	}

	inline bool ShouldFilterItem(const Settings& s, const std::string& skin_class_name, long long mod_id)
	{
		return s.filter_items && ShouldStrip(s, ItemSkinKind(skin_class_name, mod_id), skin_class_name);
	}

	// An item about to be built from saved or transferred data. The data has no mod cosmetic id, so only the skin
	// class decides (StripMode CustomOnly therefore keeps any skin class it cannot tell apart from an official one).
	inline bool ShouldStripItemOnEntry(const Settings& s, const std::string& skin_class_name)
	{
		return s.strip_items_on_entry && ShouldStrip(s, ItemSkinKind(skin_class_name, 0), skin_class_name);
	}

	// Teams below this belong to the game (wild creatures and every map's NPCs: Thralls, pirates, undead, ...).
	constexpr int kFirstPlayerTeam = 50000;

	// An item rebuilt from the save that still carries a skin. Only items held by a player or tribe (player body,
	// tame, storage) are stripped: NPC gear uses skins as part of the NPC, and an unknown owner (team 0) is skipped.
	inline bool ShouldStripItemOnLoad(const Settings& s, const std::string& skin_class_name, int owner_team)
	{
		return s.strip_items_on_load && owner_team >= kFirstPlayerTeam && ShouldStrip(s, ItemSkinKind(skin_class_name, 0), skin_class_name);
	}

	// An item rebuilt from the save that carries only a mod cosmetic id (no skin class). Same owner rule as above.
	// A mod cosmetic is a custom cosmetic, so both StripMode values remove it.
	inline bool ShouldStripItemModCosmeticOnLoad(const Settings& s, long long mod_id, int owner_team)
	{
		return s.strip_items_on_load && owner_team >= kFirstPlayerTeam && mod_id > 0 &&
			ShouldStrip(s, ItemSkinKind("(null)", mod_id), "(null)");
	}

	// One removed item skin (written before the removal). kind is "load" (rebuilt from the save) or "entry"
	// (blanked before the item was built). Owner fields are empty for "entry": the item has no inventory yet.
	struct ItemBackupEntry
	{
		std::string kind;
		unsigned int item_id1 = 0;
		unsigned int item_id2 = 0;
		std::string item_class;
		std::string skin_class_name;
		std::string skin_class_path;
		long long mod_id = 0;
		int variant = 0;
		std::string owner_class;
		int owner_team = 0;
	};

	inline std::string ItemBackupLine(const ItemBackupEntry& e)
	{
		nlohmann::json j;
		j["v"] = 1;
		j["kind"] = e.kind;
		j["item"] = nlohmann::json::array({e.item_id1, e.item_id2});
		j["iclass"] = e.item_class;
		j["skin"] = e.skin_class_name;
		j["path"] = e.skin_class_path;
		j["mod"] = e.mod_id;
		j["variant"] = e.variant;
		j["owner"] = e.owner_class;
		j["team"] = e.owner_team;
		return j.dump();
	}

	// A player applying an item skin onto an item (UseItemOntoItem runs for dyes and other items too, so only a
	// class whose name contains "skin" counts). Uses the same BlockSkinApply switch and StripMode as structures.
	inline bool ShouldBlockItemSkinApply(const Settings& s, const std::string& skin_class_name)
	{
		if (!s.block_skin_apply)
			return false;
		std::string lower = skin_class_name;
		for (char& c : lower)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (lower.find("skin") == std::string::npos)
			return false;
		return ShouldStrip(s, ItemSkinKind(skin_class_name, 0), skin_class_name);
	}

	// A new structure skin being applied (skin_class_name "(null)" with id 0 is a removal and is always allowed).
	inline bool ShouldBlockSkinApply(const Settings& s, const std::string& skin_class_name, long long skin_id)
	{
		if (!s.block_skin_apply)
			return false;
		return ShouldStrip(s, ClassifySkin(skin_class_name, skin_id), skin_class_name);
	}

	// ------------------------------------------------------------------------------------------
	// Backup lines (one JSON object per line, appended before each structure is changed)
	// ------------------------------------------------------------------------------------------

	struct BackupEntry
	{
		unsigned long long structure_id = 0;
		std::string structure_class;
		std::string skin_class_name;   // for logs
		std::string skin_class_path;   // Blueprint'/Game/...' path, loadable with BPLoadClass; empty when the class was null
		long long skin_id = 0;
		int variant = 0;
	};

	inline std::string BackupLine(const BackupEntry& e)
	{
		nlohmann::json j;
		j["v"] = 1;
		j["sid"] = e.structure_id;
		j["sclass"] = e.structure_class;
		j["skin"] = e.skin_class_name;
		j["path"] = e.skin_class_path;
		j["id"] = e.skin_id;
		j["variant"] = e.variant;
		return j.dump();
	}

	inline BackupEntry ParseBackupLine(const std::string& line)
	{
		nlohmann::json j;
		try
		{
			j = nlohmann::json::parse(line);
		}
		catch (const nlohmann::json::exception&)
		{
			throw std::runtime_error("not valid JSON");
		}
		if (!j.is_object() || !j.contains("sid") || !j.at("sid").is_number_unsigned() || !j.contains("id") || !j.at("id").is_number_integer()
			|| !j.contains("path") || !j.at("path").is_string())
			throw std::runtime_error("missing or wrong-typed fields");

		BackupEntry e;
		e.structure_id = j.at("sid").get<unsigned long long>();
		e.skin_id = j.at("id").get<long long>();
		e.skin_class_path = j.at("path").get<std::string>();
		if (j.contains("sclass") && j.at("sclass").is_string())
			e.structure_class = j.at("sclass").get<std::string>();
		if (j.contains("skin") && j.at("skin").is_string())
			e.skin_class_name = j.at("skin").get<std::string>();
		if (j.contains("variant") && j.at("variant").is_number_integer())
			e.variant = j.at("variant").get<int>();
		return e;
	}

	// A backup file name must be a plain file name inside the backups folder.
	inline bool IsSafeBackupName(const std::string& name)
	{
		if (name.empty() || name.size() > 100)
			return false;
		if (name.find("..") != std::string::npos || name.find('/') != std::string::npos || name.find('\\') != std::string::npos
			|| name.find(':') != std::string::npos)
			return false;
		return true;
	}

	// ------------------------------------------------------------------------------------------
	// Counting helpers
	// ------------------------------------------------------------------------------------------

	// Hands out a fixed number of "log this individual event" tokens per interval (SummaryInterval_Seconds), so a busy
	// server cannot flood the log.
	class DetailBudget
	{
	public:
		void Reset(int max_lines) { remaining_ = max_lines < 0 ? 0 : max_lines; }
		bool Take()
		{
			if (remaining_ <= 0)
				return false;
			--remaining_;
			return true;
		}
		int Remaining() const { return remaining_; }

	private:
		int remaining_ = 0;
	};

	// Counts occurrences per string key and reports the busiest keys.
	class KeyCounter
	{
	public:
		void Add(const std::string& key, long long amount = 1) { counts_[key] += amount; }
		void Clear() { counts_.clear(); }
		size_t Distinct() const { return counts_.size(); }
		long long Total() const
		{
			long long total = 0;
			for (const auto& entry : counts_)
				total += entry.second;
			return total;
		}

		// Highest count first; ties broken by key so output is stable.
		std::vector<std::pair<std::string, long long>> Top(size_t n) const
		{
			std::vector<std::pair<std::string, long long>> rows(counts_.begin(), counts_.end());
			std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
				if (a.second != b.second)
					return a.second > b.second;
				return a.first < b.first;
			});
			if (rows.size() > n)
				rows.resize(n);
			return rows;
		}

		std::string Format(size_t n) const
		{
			const auto rows = Top(n);
			if (rows.empty())
				return "none";
			std::string out;
			for (const auto& row : rows)
			{
				if (!out.empty())
					out += ", ";
				out += row.first + " x" + std::to_string(row.second);
			}
			if (Distinct() > rows.size())
				out += ", +" + std::to_string(Distinct() - rows.size()) + " more";
			return out;
		}

	private:
		std::map<std::string, long long> counts_;
	};

	// Testing override: a player listed in TreatAsConsolePlayers is handled as a console player, whatever the
	// connection reports, so the console path can be tested from a PC. EOS IDs compare case-insensitively.
	inline bool IsTreatedAsConsole(const Settings& s, const std::string& eos_id)
	{
		if (eos_id.empty())
			return false;
		for (const std::string& id : s.treat_as_console_players)
			if (detail::EqualsIgnoringCase(id, eos_id))
				return true;
		return false;
	}

	// What is hidden from this player whatever their platform: everything for TreatAsConsolePlayers, else their own choice.
	inline SkinGroups HiddenGroups(const Settings& s, const PlayerChoices& choices, const std::string& eos_id)
	{
		if (IsTreatedAsConsole(s, eos_id))
			return SkinGroups::All;
		return s.enable_player_hide_commands ? choices.Get(eos_id).hide : SkinGroups::None;
	}

	// What this player turned back on with /showskins, as far as the operator allows it now.
	inline SkinGroups UnblockedGroups(const Settings& s, const PlayerChoices& choices, const std::string& eos_id)
	{
		return s.enable_player_hide_commands ? Common(choices.Get(eos_id).show, s.players_may_unblock) : SkinGroups::None;
	}

	// Hiding a group only changes something when the plugin blanks that group for console viewers.
	inline bool ConsoleBlockingOn(const Settings& s, SkinGroups groups)
	{
		return (s.block_structure_skins_for_consoles && Overlaps(groups, SkinGroups::Structures))
			|| (s.block_item_skins_for_consoles && Overlaps(groups, SkinGroups::Items));
	}

	// Player strip: only structures of the caller's own team, and only a real player or tribe team.
	inline bool InPlayerStripScope(int structure_team, int caller_team)
	{
		return caller_team >= kFirstPlayerTeam && structure_team == caller_team;
	}

	// Tribe id typed by an admin: digits only, a player or tribe team (>= 50000). Returns 0 when not valid.
	inline int ParseTribeId(const std::string& text)
	{
		if (text.empty() || text.size() > 10)
			return 0;
		long long value = 0;
		for (unsigned char c : text)
		{
			if (!std::isdigit(c))
				return 0;
			value = value * 10 + (c - '0');
		}
		return value >= kFirstPlayerTeam && value <= INT32_MAX ? static_cast<int>(value) : 0;
	}

	// Minutes left before the tribe may strip again (0 = allowed now). Times are seconds.
	inline int CooldownMinutesLeft(long long now_seconds, long long last_seconds, int cooldown_minutes)
	{
		if (cooldown_minutes <= 0 || last_seconds <= 0)
			return 0;
		const long long left = last_seconds + cooldown_minutes * 60LL - now_seconds;
		return left <= 0 ? 0 : static_cast<int>((left + 59) / 60);
	}

	// A confirmed strip needs this tribe's report from at most this many seconds ago.
	constexpr long long kPlayerStripReportValidSeconds = 600;
	inline bool PlayerReportStillValid(long long now_seconds, long long report_seconds)
	{
		return report_seconds > 0 && now_seconds - report_seconds <= kPlayerStripReportValidSeconds;
	}

	inline std::string TribeBackupName(int team, long long epoch_seconds)
	{
		return "strip-tribe" + std::to_string(team) + "-" + std::to_string(epoch_seconds) + ".jsonl";
	}

	// SQL for the shared preference table. Table names pass IsValidSqlName and EOS IDs pass IsValidPlayerId
	// (letters and digits), so the text needs no escaping; the builders refuse anything else.
	inline std::string SqlCreatePreferenceTable(const std::string& table)
	{
		if (!IsValidSqlName(table))
			throw std::runtime_error("bad table name");
		return "CREATE TABLE IF NOT EXISTS `" + table + "` ("
			"`eos_id` VARCHAR(64) NOT NULL PRIMARY KEY, "
			"`changed_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP, "
			"`changed_on` VARCHAR(64) NOT NULL DEFAULT '', "
			"`choice` VARCHAR(40) NOT NULL DEFAULT 'hide'"
			") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";
	}

	// Tables made before 1.4 have no `choice` column; every row in them means "hide all skins".
	inline std::string SqlAddChoiceColumn(const std::string& table)
	{
		if (!IsValidSqlName(table))
			throw std::runtime_error("bad table name");
		return "ALTER TABLE `" + table + "` ADD COLUMN `choice` VARCHAR(40) NOT NULL DEFAULT 'hide'";
	}

	inline std::string SqlSelectPreferences(const std::string& table, bool has_choice_column)
	{
		if (!IsValidSqlName(table))
			throw std::runtime_error("bad table name");
		return std::string("SELECT `eos_id`") + (has_choice_column ? ", `choice`" : "") + " FROM `" + table + "`";
	}

	// Without the `choice` column a row can only mean "hide all skins".
	inline bool CanStoreChoice(const SkinChoice& choice, bool has_choice_column)
	{
		return has_choice_column || choice == SkinChoice{} || choice == kHideAll;
	}

	// An empty choice deletes the row.
	inline std::string SqlSetPreference(const std::string& table, const std::string& eos_id, const SkinChoice& choice, const std::string& server,
		bool has_choice_column)
	{
		if (!IsValidSqlName(table) || !IsValidPlayerId(eos_id))
			throw std::runtime_error("bad table name or EOS ID");
		if (!CanStoreChoice(choice, has_choice_column))
			throw std::runtime_error("the table can only store \"hide all skins\"");
		if (choice == SkinChoice{})
			return "DELETE FROM `" + table + "` WHERE `eos_id` = '" + ToLower(eos_id) + "'";
		std::string where;   // server label: keep letters, digits, - and _ only
		for (unsigned char c : server.substr(0, 64))
			if (std::isalnum(c) || c == '-' || c == '_')
				where.push_back(static_cast<char>(c));
		const std::string column = has_choice_column ? ", `choice`" : "";
		const std::string value = has_choice_column ? ", '" + ChoiceText(choice) + "'" : "";
		const std::string update = has_choice_column ? ", `choice` = VALUES(`choice`)" : "";
		return "INSERT INTO `" + table + "` (`eos_id`, `changed_on`" + column + ") VALUES ('" + ToLower(eos_id) + "', '" + where + "'" + value
			+ ") ON DUPLICATE KEY UPDATE `changed_at` = CURRENT_TIMESTAMP, `changed_on` = VALUES(`changed_on`)" + update;
	}

	// True when a connection gets no skins. A player in TreatAsConsolePlayers / opted in with /hideskins is always blocked.
	// Otherwise the platform value decides: listed in BlockSkinsForPlatforms = blocked; 1, 3, 4 and 5 not listed = shown;
	// any other value (2, 6, unset, unread = -1) follows BlockSkinsForUnknownPlatforms. Platform 1 (PC) is only blocked
	// if the operator lists it.
	inline bool IsBlockedPlatform(const Settings& s, int platform, bool treated_as_console)
	{
		if (treated_as_console)
			return true;
		if (std::find(s.block_skins_for_platforms.begin(), s.block_skins_for_platforms.end(), platform) != s.block_skins_for_platforms.end())
			return true;
		if (platform == 1 || platform == 3 || platform == 4 || platform == 5)
			return false;
		return s.block_skins_for_unknown_platforms;
	}

	namespace detail
	{
		// ConnectionPlatform is a byte. Negative or unread values use the unknown-platform policy.
		class PlatformBlockLookup
		{
		public:
			explicit PlatformBlockLookup(const Settings& settings)
				: block_unknown_(IsBlockedPlatform(settings, -1, false))
			{
				for (size_t index = 0; index < blocked_.size(); ++index)
					blocked_[index] = IsBlockedPlatform(settings, static_cast<int>(index), false);
			}

			// TreatAsConsolePlayers and /hideskins come first, then AllowSkinsForPlayers, then the platform.
			bool IsBlocked(int platform, SkinGroups hidden, SkinGroups allowed, SkinGroups group) const
			{
				if (Overlaps(hidden, group))
					return true;
				if (Overlaps(allowed, group))
					return false;
				const auto index = static_cast<unsigned int>(platform);
				return index < blocked_.size() ? blocked_[index] : block_unknown_;
			}

		private:
			std::array<bool, 256> blocked_{};
			bool block_unknown_;
		};
	}

	// Log label for UNetConnection::ConnectionPlatform (a byte): 1 PC (GeForce Now too), 3 Xbox Series X, 4 Xbox Series S,
	// 5 PS5; -1 = not read.
	inline std::string ConnectionPlatformLabel(int platform)
	{
		switch (platform)
		{
		case -1: return "NotRead";
		case 0: return "Unset(0)";
		case 1: return "PC(1)";
		case 2: return "Xbox?(2)";
		case 3: return "XboxSeriesX(3)";
		case 4: return "XboxSeriesS(4)";
		case 5: return "PS5(5)";
		case 6: return "Unknown(6)";
		default: return "Other(" + std::to_string(platform) + ")";
		}
	}

	// True when a replicated cosmetic mod id means "something is applied". Real mod ids are positive;
	// 0 and -1 are "none" (a server test showed every character reporting -1 when nothing is applied).
	inline bool HasCosmeticId(long long id) { return id > 0; }

	// What the plugin did since the last interval reset (shown by the Status command).
	struct Counters
	{
		long long structure_skins_blanked_for_console = 0; // structure replications sent to a blocked viewer with the skin blanked
		long long items_blanked_for_console = 0;           // item skins blanked in the copy sent to a blocked viewer
		long long item_mod_ids_blanked_for_console = 0;    //   ... of which mod cosmetic ids
		long long weapon_skins_blanked_for_console = 0;    // held weapon replications sent to a blocked viewer with skin/mod blanked
		long long skin_rpc_withheld = 0;                   // skin change multicasts not sent to a blocked viewer
		long long skin_items_unequipped = 0;               // equipped skin items sent to a blocked viewer as not equipped
		KeyCounter unequipped_skin_classes;                //   ... by item class
		long long items_filtered = 0;                      // FilterItems: item skins blanked in the copy sent to any client
		long long items_custom_data_cleared = 0;           // FilterItemCustomData: custom data cleared on a client copy
		long long skin_applies_blocked = 0;                // BlockSkinApply: structure skin applications refused
		long long item_skin_applies_blocked = 0;           // BlockSkinApply: item skin applications refused
		KeyCounter blocked_skin_classes;                   //   ... by skin class
		long long items_stripped_on_entry = 0;             // StripItemsOnEntry: skins removed from incoming item data
		long long items_stripped_on_load = 0;              // StripSavedItems: skins removed from items loaded from the save
		long long item_mod_ids_cleared_on_load = 0;        // StripSavedItems: mod cosmetic ids cleared on loaded items

		void Clear() { *this = Counters{}; }
	};

	inline std::string FormatStatus(const Counters& c, int window_seconds)
	{
		std::string out = "Status (last " + std::to_string(window_seconds) + " s)\n";
		out += "  blanked for blocked viewers: structures " + std::to_string(c.structure_skins_blanked_for_console) + ", items "
			+ std::to_string(c.items_blanked_for_console) + " (mod ids " + std::to_string(c.item_mod_ids_blanked_for_console) + "), held weapons "
			+ std::to_string(c.weapon_skins_blanked_for_console) + ", skin change messages withheld " + std::to_string(c.skin_rpc_withheld)
			+ ", worn skin items unequipped " + std::to_string(c.skin_items_unequipped) + " " + c.unequipped_skin_classes.Format(6) + "\n";
		out += "  FilterItems: " + std::to_string(c.items_filtered) + " (custom data cleared " + std::to_string(c.items_custom_data_cleared) + ")\n";
		out += "  BlockSkinApply: structures " + std::to_string(c.skin_applies_blocked) + ", items " + std::to_string(c.item_skin_applies_blocked) + " "
			+ c.blocked_skin_classes.Format(6) + "\n";
		out += "  item strips: on entry " + std::to_string(c.items_stripped_on_entry) + ", on load " + std::to_string(c.items_stripped_on_load)
			+ " (mod ids cleared " + std::to_string(c.item_mod_ids_cleared_on_load) + ")";
		return out;
	}

	// Config keys from before 0.7 that were renamed; the old name is still read when the new one is absent.
	inline std::vector<std::pair<std::string, std::string>> RenamedKeysInUse(const nlohmann::json& root)
	{
		static const std::pair<const char*, const char*> renamed[] = {
			{"DeferStructureSkins_Seconds", "PCStructureSkinsDelay_Seconds"},
			{"ReleaseStructureSkinsPerSecond", "PCStructureSkinsPerSecond"},
		};
		std::vector<std::pair<std::string, std::string>> out;
		if (root.is_object())
			for (const auto& [old_name, new_name] : renamed)
				if (root.contains(old_name) && !root.contains(new_name))
					out.emplace_back(old_name, new_name);
		return out;
	}

	// Config keys of the investigation probes removed in 0.7; ignored when present.
	inline std::vector<std::string> RetiredKeysInUse(const nlohmann::json& root)
	{
		static const char* const retired[] = {"ProbeItems", "ProbeItemEntry", "ProbeItemRequests", "ProbePlayers", "ProbeStructureChannels",
			"ProbeStructureMessages", "ProbeClientRpcs", "ProbeUnlockedCosmetics", "LogProbeSummary"};
		std::vector<std::string> out;
		if (root.is_object())
			for (const char* key : retired)
				if (root.contains(key))
					out.emplace_back(key);
		return out;
	}

	// Result of a Scan / Strip run over the structures in the loaded world.
	struct ScanResult
	{
		long long actors_seen = 0;
		long long structures = 0;
		long long structures_with_skin = 0;     // official + custom
		long long official = 0;
		long long custom = 0;
		long long flag_custom = 0;              // HasAppliedCustomCosmetic() returned true
		long long flag_without_custom = 0;      //   ... but the skin fields say not custom (sanity check)
		long long custom_without_flag = 0;      // skin fields say custom, flag false (sanity check)
		long long kept_allowed = 0;             // skin present but not stripped (allow list / StripMode)
		long long would_strip = 0;              // dry run
		long long stripped = 0;                 // changed
		long long strip_failed = 0;             // skin still there after the call
		KeyCounter official_classes;            // official skin class names
		KeyCounter custom_ids;                  // custom skin ids
		KeyCounter structure_classes;           // structure classes that carry a skin

		double Percent() const
		{
			return structures == 0 ? 0.0 : 100.0 * static_cast<double>(structures_with_skin) / static_cast<double>(structures);
		}
	};

	inline std::string FormatScan(const ScanResult& r)
	{
		char pct[32];
		std::snprintf(pct, sizeof(pct), "%.2f", r.Percent());
		std::string out = "Scan: " + std::to_string(r.actors_seen) + " actors, " + std::to_string(r.structures) + " structures, "
			+ std::to_string(r.structures_with_skin) + " with a skin (" + pct + "%): " + std::to_string(r.official) + " official, "
			+ std::to_string(r.custom) + " custom\n";
		out += "  official skin classes: " + r.official_classes.Format(10) + "\n";
		out += "  custom skin ids: " + r.custom_ids.Format(10) + "\n";
		out += "  structure classes: " + r.structure_classes.Format(10) + "\n";
		out += "  HasAppliedCustomCosmetic check: " + std::to_string(r.flag_custom) + " true, " + std::to_string(r.flag_without_custom)
			+ " true but not custom by skin fields, " + std::to_string(r.custom_without_flag) + " custom by skin fields but false";
		if (r.would_strip > 0 || r.stripped > 0 || r.strip_failed > 0 || r.kept_allowed > 0)
			out += "\n  strip: would strip " + std::to_string(r.would_strip) + ", stripped " + std::to_string(r.stripped) + ", failed "
				+ std::to_string(r.strip_failed) + ", kept " + std::to_string(r.kept_allowed);
		return out;
	}
} // namespace CosmeticsLogic
