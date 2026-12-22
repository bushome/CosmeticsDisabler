// Stand-alone tests for src/CosmeticsLogic.h. No game, AsaApi DLL or Windows needed.
//
// Build and run from the project folder (any C++20 compiler):
//   cl /std:c++20 /EHsc /I extern\AsaApi\AsaApi\Core\Public /I src tests\logic_tests.cpp && logic_tests.exe configs\config.json
//   clang++ -std=c++20 -I extern/AsaApi/AsaApi/Core/Public -I src tests/logic_tests.cpp -o logic_tests && ./logic_tests configs/config.json
//
// The optional argument is a config.json to validate. Add --shipped after it to also check the file
// against the expectations for the shipped config at the bottom of this file:
//   logic_tests.exe configs\config.json --shipped
// configs\config.commented.json holds the same values, so it must pass the same check.

#include <fstream>
#include <iostream>
#include <string>

#include "CosmeticsLogic.h"

using namespace CosmeticsLogic;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(condition) \
	do { \
		++g_checks; \
		if (!(condition)) { \
			++g_failures; \
			std::cerr << "FAILED line " << __LINE__ << ": " #condition "\n"; \
		} \
	} while (0)

template <typename F>
static bool Throws(F&& f)
{
	try { f(); }
	catch (const std::runtime_error&) { return true; }
	return false;
}

static nlohmann::json Parse(const std::string& text) { return nlohmann::json::parse(text, nullptr, true, true); }

static void TestSettings()
{
	const Settings d = ParseSettings(Parse("{}"));
	CHECK(!d.strip_items_on_entry && !d.strip_items_on_load);   // item strips default off
	{
		Settings on;
		on.strip_items_on_entry = true;
		CHECK(ShouldStripItemOnEntry(on, "PrimalItemSkin_Cutlass_Sword_C"));
		CHECK(!ShouldStripItemOnEntry(Settings{}, "PrimalItemSkin_Cutlass_Sword_C"));
		on.allow_skin_classes = {"PrimalItemSkin_Cutlass_Sword_C"};
		CHECK(!ShouldStripItemOnEntry(on, "primalitemskin_cutlass_sword_c"));
	}
	CHECK(ParseSettings(Parse(R"({"StripItemsOnEntry": true})")).strip_items_on_entry);
	CHECK(d.backup_stripped_items);
	CHECK(!ParseSettings(Parse(R"({"BackupStrippedItems": false})")).backup_stripped_items);
	{
		ItemBackupEntry b;
		b.kind = "load";
		b.item_id1 = 12;
		b.item_id2 = 34;
		b.item_class = "PrimalItem_WeaponSword_C";
		b.skin_class_name = "PrimalItemSkin_Cutlass_Sword_C";
		b.mod_id = 0;
		b.owner_class = "StorageBox_Large_CS_C";
		b.owner_team = 1047757211;
		const nlohmann::json j = nlohmann::json::parse(ItemBackupLine(b));
		CHECK(j["kind"] == "load" && j["item"][0] == 12 && j["item"][1] == 34);
		CHECK(j["skin"] == "PrimalItemSkin_Cutlass_Sword_C" && j["team"] == 1047757211);
	}
	CHECK(!d.strip_items_on_load);
	CHECK(ParseSettings(Parse(R"({"StripSavedItems": true})")).strip_items_on_load);
	{
		Settings ld;
		ld.strip_items_on_load = true;
		CHECK(ShouldStripItemOnLoad(ld, "PrimalItemSkin_Cutlass_Sword_C", 1234567890)); // tribe
		CHECK(ShouldStripItemOnLoad(ld, "PrimalItemSkin_Cutlass_Sword_C", 50000));
		CHECK(!ShouldStripItemOnLoad(ld, "PrimalItemSkin_Thrall_Sword_C", 2));          // NPC team
		CHECK(!ShouldStripItemOnLoad(ld, "PrimalItemSkin_Thrall_Sword_C", 0));          // owner unknown
		CHECK(!ShouldStripItemOnLoad(Settings{}, "PrimalItemSkin_Cutlass_Sword_C", 1234567890));
		// Mod cosmetic id with no skin class (e.g. mod 1377647 on a helmet or a sword)
		CHECK(ShouldStripItemModCosmeticOnLoad(ld, 1377647, 1388501420));
		CHECK(ShouldStripItemModCosmeticOnLoad(ld, 1377647, 50000));
		CHECK(!ShouldStripItemModCosmeticOnLoad(ld, 1377647, 2));      // NPC team
		CHECK(!ShouldStripItemModCosmeticOnLoad(ld, 1377647, 0));      // owner unknown
		CHECK(!ShouldStripItemModCosmeticOnLoad(ld, 0, 1388501420));   // no mod id
		CHECK(!ShouldStripItemModCosmeticOnLoad(ld, -1, 1388501420));  // -1 means none
		CHECK(!ShouldStripItemModCosmeticOnLoad(Settings{}, 1377647, 1388501420)); // switch off
		ld.allow_skin_classes = {"PrimalItemSkin_Cutlass_Sword_C"};
		CHECK(!ShouldStripItemOnLoad(ld, "primalitemskin_cutlass_sword_c", 1234567890));
	}
	CHECK(d.block_item_skins_for_consoles && d.block_structure_skins_for_consoles);   // console blocking defaults on
	CHECK(d.unequip_skin_items_for_consoles);
	CHECK(!ParseSettings(Parse(R"({"UnequipSkinItemsForConsoles": false})")).unequip_skin_items_for_consoles);
	CHECK(!ParseSettings(Parse(R"({"BlockItemSkinsForConsoles": false})")).block_item_skins_for_consoles);
	CHECK(d.pc_structure_skins_delay_seconds == 0);
	CHECK(d.pc_structure_skins_per_second == 50);
	CHECK(ParseSettings(Parse(R"({"PCStructureSkinsPerSecond": 200})")).pc_structure_skins_per_second == 200);
	CHECK(Throws([] { ParseSettings(Parse(R"({"PCStructureSkinsPerSecond": 0})")); }));
	CHECK(ParseSettings(Parse(R"({"PCStructureSkinsDelay_Seconds": 15})")).pc_structure_skins_delay_seconds == 15);
	CHECK(Throws([] { ParseSettings(Parse(R"({"PCStructureSkinsDelay_Seconds": 5000})")); }));
	// Names before 0.7 still work when the new name is absent; the new name wins when both are there.
	CHECK(ParseSettings(Parse(R"({"DeferStructureSkins_Seconds": 45})")).pc_structure_skins_delay_seconds == 45);
	CHECK(ParseSettings(Parse(R"({"ReleaseStructureSkinsPerSecond": 20})")).pc_structure_skins_per_second == 20);
	CHECK(Throws([] { ParseSettings(Parse(R"({"DeferStructureSkins_Seconds": 5000})")); }));
	CHECK(ParseSettings(Parse(R"({"DeferStructureSkins_Seconds": 45, "PCStructureSkinsDelay_Seconds": 10})")).pc_structure_skins_delay_seconds == 10);
	{
		const auto renamed = RenamedKeysInUse(Parse(R"({"DeferStructureSkins_Seconds": 45, "ReleaseStructureSkinsPerSecond": 20, "PCStructureSkinsPerSecond": 30})"));
		CHECK(renamed.size() == 1 && renamed[0].first == "DeferStructureSkins_Seconds" && renamed[0].second == "PCStructureSkinsDelay_Seconds");
		CHECK(RenamedKeysInUse(Parse("{}")).empty());
		// The probe switches removed in 0.7 are ignored (no error), and reported so the operator can delete them.
		const nlohmann::json old_probes = Parse(R"({"ProbeItems": true, "LogProbeSummary": "anything", "ProbeClientRpcs": false})");
		CHECK(!Throws([&] { ParseSettings(old_probes); }));
		CHECK(RetiredKeysInUse(old_probes).size() == 3);
		CHECK(RetiredKeysInUse(Parse("{}")).empty());
	}
	CHECK(ParseSettings(Parse(R"({"BlockItemSkinsForConsoles": true})")).block_item_skins_for_consoles);
	{
		const Settings tc = ParseSettings(Parse(R"({"TreatAsConsolePlayers": ["0002841F112C4CEE8F3C828460BA88FF", ""]})"));
		CHECK(tc.treat_as_console_players.size() == 1);
		CHECK(IsTreatedAsConsole(tc, "0002841f112c4cee8f3c828460ba88ff"));
		CHECK(!IsTreatedAsConsole(tc, "00000000000000000000000000000001"));
		CHECK(!IsTreatedAsConsole(tc, ""));
		CHECK(!IsTreatedAsConsole(Settings{}, "0002841f112c4cee8f3c828460ba88ff"));
		bool threw = false;
		try { ParseSettings(Parse(R"({"TreatAsConsolePlayers": "abc"})")); } catch (const std::exception&) { threw = true; }
		CHECK(threw);
	}
	{
		// AllowSkinsForPlayers: lifts the platform block for the listed players only, for all skins or one group
		const std::string id = "0002841f112c4cee8f3c828460ba88ff";
		const Settings allow = ParseSettings(Parse(R"({"AllowSkinsForPlayers": ["0002841F112C4CEE8F3C828460BA88FF", "", "0002841f112c4cee8f3c828460ba88ff",
			"00000000000000000000000000000001 items", "00000000000000000000000000000002 Structures",
			"00000000000000000000000000000003 items", "00000000000000000000000000000003 structures"]})"));
		const PlayerGroups& players = allow.allow_skins_for_players;
		CHECK(players.Size() == 4);                                   // empty entries and repeats are dropped
		CHECK(players.Get(id) == SkinGroups::All);
		CHECK(players.Get("00000000000000000000000000000001") == SkinGroups::Items);
		CHECK(players.Get("00000000000000000000000000000002") == SkinGroups::Structures);
		CHECK(players.Get("00000000000000000000000000000003") == SkinGroups::All);   // listed once per group
		CHECK(players.Get("00000000000000000000000000000009") == SkinGroups::None && players.Get("") == SkinGroups::None);
		const detail::PlatformBlockLookup blocks(allow);
		constexpr SkinGroups none = SkinGroups::None, structures = SkinGroups::Structures, items = SkinGroups::Items, all = SkinGroups::All;
		for (int platform : {-1, 0, 2, 3, 4, 5, 6})
		{
			for (SkinGroups group : {structures, items})
			{
				CHECK(blocks.IsBlocked(platform, none, none, group));   // everyone else on that platform
				CHECK(!blocks.IsBlocked(platform, none, all, group));   // a listed player
				CHECK(blocks.IsBlocked(platform, all, all, group));     // /hideskins and TreatAsConsolePlayers win
			}
			CHECK(blocks.IsBlocked(platform, none, items, structures) && !blocks.IsBlocked(platform, none, items, items));
			CHECK(!blocks.IsBlocked(platform, none, structures, structures) && blocks.IsBlocked(platform, none, structures, items));
			CHECK(blocks.IsBlocked(platform, structures, all, structures) && !blocks.IsBlocked(platform, structures, all, items));
		}
		CHECK(!blocks.IsBlocked(1, none, none, structures) && !blocks.IsBlocked(1, none, none, items));
		CHECK(blocks.IsBlocked(1, structures, none, structures) && !blocks.IsBlocked(1, structures, none, items));   // PC, /hideskins structures
		CHECK(!blocks.IsBlocked(1, items, none, structures) && blocks.IsBlocked(1, items, none, items));             // PC, /hideskins items
		for (const char* bad : {R"({"AllowSkinsForPlayers": "0002841f112c4cee8f3c828460ba88ff"})", R"({"AllowSkinsForPlayers": [2841]})", R"({"AllowSkinsForPlayers": ["76561198000000000"]})",
			R"({"AllowSkinsForPlayers": ["0002841f112c4cee8f3c828460ba88fg"]})", R"({"AllowSkinsForPlayers": ["0002841f112c4cee8f3c828460ba88ff armor"]})",
			R"({"AllowSkinsForPlayers": ["0002841f112c4cee8f3c828460ba88ff items structures"]})", R"({"AllowSkinsForPlayers": ["items 0002841f112c4cee8f3c828460ba88ff"]})"})
			CHECK(Throws([&] { ParseSettings(Parse(bad)); }));
	}
	{
		// BlockSkinsForPlatforms / BlockSkinsForUnknownPlatforms
		const Settings def;
		CHECK(!IsBlockedPlatform(def, 1, false));
		CHECK(IsBlockedPlatform(def, 3, false) && IsBlockedPlatform(def, 4, false) && IsBlockedPlatform(def, 5, false));
		CHECK(IsBlockedPlatform(def, 2, false) && IsBlockedPlatform(def, 6, false) && IsBlockedPlatform(def, 0, false) && IsBlockedPlatform(def, -1, false));
		CHECK(IsBlockedPlatform(def, 1, true));                       // test / opt-in override always blocks
		const Settings only_s = ParseSettings(Parse(R"({"BlockSkinsForPlatforms": [4], "BlockSkinsForUnknownPlatforms": false})"));
		CHECK(IsBlockedPlatform(only_s, 4, false));
		CHECK(!IsBlockedPlatform(only_s, 3, false) && !IsBlockedPlatform(only_s, 5, false) && !IsBlockedPlatform(only_s, 1, false));
		CHECK(!IsBlockedPlatform(only_s, 2, false) && !IsBlockedPlatform(only_s, 6, false) && !IsBlockedPlatform(only_s, -1, false));
		CHECK(IsBlockedPlatform(only_s, 3, true));
		const Settings s_unknown = ParseSettings(Parse(R"({"BlockSkinsForPlatforms": [4]})"));
		CHECK(IsBlockedPlatform(s_unknown, 2, false) && IsBlockedPlatform(s_unknown, 6, false) && IsBlockedPlatform(s_unknown, -1, false) && !IsBlockedPlatform(s_unknown, 5, false));
		const Settings listed_two = ParseSettings(Parse(R"({"BlockSkinsForPlatforms": [2, 4, 4], "BlockSkinsForUnknownPlatforms": false})"));
		CHECK(listed_two.block_skins_for_platforms.size() == 2 && IsBlockedPlatform(listed_two, 2, false) && !IsBlockedPlatform(listed_two, 6, false));
		const Settings empty_list = ParseSettings(Parse(R"({"BlockSkinsForPlatforms": [], "BlockSkinsForUnknownPlatforms": false})"));
		CHECK(!IsBlockedPlatform(empty_list, 4, false));
		for (const char* bad : {R"({"BlockSkinsForPlatforms": 4})", R"({"BlockSkinsForPlatforms": ["4"]})", R"({"BlockSkinsForPlatforms": [256]})", R"({"BlockSkinsForPlatforms": [-1]})", R"({"BlockSkinsForPlatforms": [4.5]})", R"({"BlockSkinsForUnknownPlatforms": "yes"})"})
		{
			bool threw = false;
			try { ParseSettings(Parse(bad)); } catch (const std::exception&) { threw = true; }
			CHECK(threw);
		}
	}
	CHECK(d.read_connection_platform);
	CHECK(d.summary_interval_seconds == 30);
	CHECK(d.max_detail_lines_per_summary == 50);
	CHECK(d.scan_actors_per_tick == 20000);
	CHECK(!d.enable_strip);                       // strip is off unless the operator turns it on
	CHECK(d.strip_mode == "All");
	CHECK(d.allow_skin_classes.empty());
	CHECK(d.strip_per_tick == 50);
	CHECK(!d.filter_items && !d.filter_item_custom_data && !d.block_skin_apply && !d.strip_on_map_load);
	CHECK(d.strip_on_map_load_delay_seconds == 120 && d.strip_repeat_minutes == 0);
	CHECK(d.block_skin_apply_message.empty());

	const Settings s = ParseSettings(Parse(R"({"SummaryInterval_Seconds": 60, // comment
		"MaxDetailLinesPerSummary": 0, "Unknown": 1})"));
	CHECK(s.summary_interval_seconds == 60);
	CHECK(s.max_detail_lines_per_summary == 0);

	CHECK(!ParseSettings(Parse(R"({"ReadConnectionPlatform": false})")).read_connection_platform);
	CHECK(Throws([] { ParseSettings(Parse(R"({"ReadConnectionPlatform": 1})")); }));
	CHECK(Throws([] { ParseSettings(Parse("[]")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"SummaryInterval_Seconds": 1})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"SummaryInterval_Seconds": 30.5})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"ScanActorsPerTick": 99})")); }));

	const Settings strip = ParseSettings(Parse(R"({"EnableStrip": true, "StripMode": "CustomOnly", "StripPerTick": 10,
		"AllowSkinClasses": ["StructureSkin_Tileset_LC_C", ""]})"));
	CHECK(strip.enable_strip && strip.strip_mode == "CustomOnly" && strip.strip_per_tick == 10);
	CHECK(strip.allow_skin_classes.size() == 1);       // empty names are dropped
	CHECK(Throws([] { ParseSettings(Parse(R"({"EnableStrip": "yes"})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripMode": "Some"})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripMode": 3})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripPerTick": 0})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripPerTick": 1001})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"AllowSkinClasses": "x"})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"AllowSkinClasses": [1]})")); }));

	const Settings f = ParseSettings(Parse(R"({"FilterItems": true, "FilterItemCustomData": true, "BlockSkinApply": true,
		"StripOnMapLoad": true, "StripOnMapLoadDelay_Seconds": 30, "StripRepeat_Minutes": 60})"));
	CHECK(f.filter_items && f.filter_item_custom_data && f.block_skin_apply && f.strip_on_map_load);
	CHECK(f.strip_on_map_load_delay_seconds == 30 && f.strip_repeat_minutes == 60);
	CHECK(ParseSettings(Parse(R"({"BlockSkinApplyMessage": "Skins are off here."})")).block_skin_apply_message == "Skins are off here.");
	CHECK(Throws([] { ParseSettings(Parse(R"({"BlockSkinApplyMessage": 5})")); }));
	CHECK(Throws([] { ParseSettings(Parse("{\"BlockSkinApplyMessage\": \"" + std::string(301, 'a') + "\"}")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"FilterItems": 1})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripOnMapLoadDelay_Seconds": 5})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripRepeat_Minutes": -1})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripRepeat_Minutes": 1441})")); }));
}

static void TestItemFilterAndGuard()
{
	Settings off;
	CHECK(!ShouldFilterItem(off, "PrimalItemSkin_FancyPirate_Hat_C", 0));       // filter is off by default
	CHECK(!ShouldBlockSkinApply(off, "StructureSkinCustomBP_C", 1234));

	Settings on;
	on.filter_items = true;
	on.block_skin_apply = true;
	CHECK(ShouldFilterItem(on, "PrimalItemSkin_FancyPirate_Hat_C", 0));          // official item skin
	CHECK(ShouldFilterItem(on, "(null)", 1800550));                              // mod cosmetic id only
	CHECK(!ShouldFilterItem(on, "(null)", 0));                                   // nothing to filter
	CHECK(!ShouldFilterItem(on, "(null)", -1));                                  // -1 means none
	CHECK(ItemSkinKind("PrimalItemSkin_X_C", 0) == SkinKind::Official);
	CHECK(ItemSkinKind("(null)", 7) == SkinKind::Custom);
	CHECK(ItemSkinKind("PrimalItemSkin_X_C", -1) == SkinKind::Official);

	on.strip_mode = "CustomOnly";
	CHECK(!ShouldFilterItem(on, "PrimalItemSkin_FancyPirate_Hat_C", 0));         // official kept in CustomOnly
	CHECK(ShouldFilterItem(on, "(null)", 1800550));
	CHECK(ShouldFilterItem(on, "PrimalItemSkin_X_C", 99));                       // mod id present -> custom

	on.strip_mode = "All";
	on.allow_skin_classes = { "PrimalItemSkin_TorchSparkler_Patch_C" };
	CHECK(!ShouldFilterItem(on, "PrimalItemSkin_TorchSparkler_Patch_C", 0));     // allowed class
	CHECK(ShouldFilterItem(on, "PrimalItemSkin_FancyPirate_Hat_C", 0));

	// Structure skin guard: applications are blocked, removals never.
	Settings g;
	g.block_skin_apply = true;
	CHECK(ShouldBlockSkinApply(g, "StructureSkin_Tileset_LC_C", 0));
	CHECK(ShouldBlockItemSkinApply(g, "PrimalItemSkin_Cutlass_Sword_C"));
	CHECK(!ShouldBlockItemSkinApply(g, "PrimalItemDye_Red_C"));
	CHECK(!ShouldBlockItemSkinApply(Settings(), "PrimalItemSkin_Cutlass_Sword_C"));
	CHECK(ShouldBlockSkinApply(g, "StructureSkinCustomBP_C", 1307475));
	CHECK(ShouldBlockSkinApply(g, "(null)", 1307475));
	CHECK(!ShouldBlockSkinApply(g, "(null)", 0));                                // removal request
	g.strip_mode = "CustomOnly";
	CHECK(!ShouldBlockSkinApply(g, "StructureSkin_Tileset_LC_C", 0));
	CHECK(ShouldBlockSkinApply(g, "StructureSkinCustomBP_C", 1307475));
	g.allow_skin_classes = { "StructureSkinCustomBP_C" };
	CHECK(!ShouldBlockSkinApply(g, "StructureSkinCustomBP_C", 1307475));
}

static void TestClassify()
{
	CHECK(ClassifySkin("(null)", 0) == SkinKind::None);
	CHECK(ClassifySkin("", 0) == SkinKind::None);
	CHECK(ClassifySkin("StructureSkin_Tileset_LC_C", 0) == SkinKind::Official);
	CHECK(ClassifySkin("Tileset_Frontier_C", 0) == SkinKind::Official);
	CHECK(ClassifySkin("StructureSkinCustomBP_C", 1287264) == SkinKind::Custom);
	CHECK(ClassifySkin("StructureSkinCustomBP_C", 0) == SkinKind::Custom);   // custom class even without an id
	CHECK(ClassifySkin("(null)", 12345) == SkinKind::Custom);               // id with both classes null
	CHECK(ClassifySkin("Tileset_Frontier_C", -5) == SkinKind::Custom);       // any non-zero id
	CHECK(std::string(SkinKindName(SkinKind::Official)) == "official");
	CHECK(std::string(SkinKindName(SkinKind::Custom)) == "custom");
	CHECK(std::string(SkinKindName(SkinKind::None)) == "none");
}

static void TestStripPolicy()
{
	Settings all;
	CHECK(ShouldStrip(all, SkinKind::Official, "Tileset_Frontier_C"));
	CHECK(ShouldStrip(all, SkinKind::Custom, "StructureSkinCustomBP_C"));
	CHECK(!ShouldStrip(all, SkinKind::None, "(null)"));

	Settings custom_only;
	custom_only.strip_mode = "CustomOnly";
	CHECK(!ShouldStrip(custom_only, SkinKind::Official, "Tileset_Frontier_C"));
	CHECK(ShouldStrip(custom_only, SkinKind::Custom, "StructureSkinCustomBP_C"));

	Settings allow;
	allow.allow_skin_classes = { "Tileset_Frontier_C" };
	CHECK(!ShouldStrip(allow, SkinKind::Official, "Tileset_Frontier_C"));
	CHECK(!ShouldStrip(allow, SkinKind::Official, "tileset_frontier_c"));     // case-insensitive
	CHECK(ShouldStrip(allow, SkinKind::Official, "ToF_Tileset_C"));
	CHECK(IsAllowed(allow, "TILESET_FRONTIER_C"));
	CHECK(!IsAllowed(allow, "Other_C"));
}

static void TestBackup()
{
	BackupEntry e;
	e.structure_id = 4000000123ULL;                // above 32 bits is fine, ids are unsigned
	e.structure_class = "Floor_Stone_C";
	e.skin_class_name = "StructureSkinCustomBP_C";
	e.skin_class_path = "Blueprint'/Game/Mods/123/StructureSkinCustomBP'";
	e.skin_id = 9007199254740993LL;                // beyond double precision
	e.variant = 3;

	const std::string line = BackupLine(e);
	CHECK(line.find('\n') == std::string::npos);  // one line per entry
	const BackupEntry back = ParseBackupLine(line);
	CHECK(back.structure_id == e.structure_id);
	CHECK(back.structure_class == e.structure_class);
	CHECK(back.skin_class_name == e.skin_class_name);
	CHECK(back.skin_class_path == e.skin_class_path);
	CHECK(back.skin_id == e.skin_id);
	CHECK(back.variant == 3);

	BackupEntry negative;
	negative.structure_id = 7;
	negative.skin_id = -42;
	CHECK(ParseBackupLine(BackupLine(negative)).skin_id == -42);

	CHECK(Throws([] { ParseBackupLine("not json"); }));
	CHECK(Throws([] { ParseBackupLine("[]"); }));
	CHECK(Throws([] { ParseBackupLine(R"({"sid": 1, "id": 2})"); }));            // no path
	CHECK(Throws([] { ParseBackupLine(R"({"sid": "1", "id": 2, "path": ""})"); })); // sid must be a number
	CHECK(!ParseBackupLine(R"({"sid": 1, "id": 2, "path": ""})").skin_class_path.size());

	CHECK(IsSafeBackupName("strip-1700000000.jsonl"));
	CHECK(!IsSafeBackupName(""));
	CHECK(!IsSafeBackupName("../x"));
	CHECK(!IsSafeBackupName("a/b"));
	CHECK(!IsSafeBackupName("a\\b"));
	CHECK(!IsSafeBackupName("C:x"));
	CHECK(!IsSafeBackupName(std::string(101, 'a')));
}

static void TestBudget()
{
	DetailBudget b;
	CHECK(!b.Take());           // nothing until Reset
	b.Reset(2);
	CHECK(b.Take());
	CHECK(b.Take());
	CHECK(!b.Take());
	b.Reset(-5);
	CHECK(!b.Take());
}

static void TestKeyCounter()
{
	KeyCounter k;
	CHECK(k.Format(3) == "none");
	k.Add("b"); k.Add("a"); k.Add("a"); k.Add("c", 5);
	const auto top = k.Top(2);
	CHECK(top.size() == 2 && top[0].first == "c" && top[0].second == 5 && top[1].first == "a");
	CHECK(k.Total() == 8 && k.Distinct() == 3);
	CHECK(k.Format(2) == "c x5, a x2, +1 more");
	// Ties sort by key.
	KeyCounter t;
	t.Add("z"); t.Add("y");
	CHECK(t.Top(2)[0].first == "y");
	k.Clear();
	CHECK(k.Distinct() == 0 && k.Format(3) == "none");
}

static void TestPlatform()
{
	CHECK(ConnectionPlatformLabel(-1) == "NotRead");
	CHECK(ConnectionPlatformLabel(1) == "PC(1)");
	CHECK(ConnectionPlatformLabel(3) == "XboxSeriesX(3)");
	CHECK(ConnectionPlatformLabel(4) == "XboxSeriesS(4)");
	CHECK(ConnectionPlatformLabel(6) == "Unknown(6)");
	CHECK(ConnectionPlatformLabel(42) == "Other(42)");
	CHECK(!HasCosmeticId(0) && !HasCosmeticId(-1) && HasCosmeticId(123));
}

static void TestFormatting()
{
	Counters c;
	c.structure_skins_blanked_for_console = 12;
	c.items_blanked_for_console = 4;
	c.item_mod_ids_blanked_for_console = 1;
	c.weapon_skins_blanked_for_console = 3;
	c.skin_rpc_withheld = 2;
	c.skin_items_unequipped = 4;
	c.unequipped_skin_classes.Add("PrimalItemSkin_DapperShirt_C", 2);
	c.items_filtered = 4;
	c.skin_applies_blocked = 2;
	c.item_skin_applies_blocked = 1;
	c.blocked_skin_classes.Add("StructureSkinCustomBP_C", 2);
	c.items_stripped_on_entry = 5;
	c.items_stripped_on_load = 6;
	c.item_mod_ids_cleared_on_load = 7;
	const std::string text = FormatStatus(c, 30);
	CHECK(text.find("last 30 s") != std::string::npos);
	CHECK(text.find("blanked for blocked viewers: structures 12, items 4 (mod ids 1), held weapons 3, skin change messages withheld 2, worn skin items unequipped 4 PrimalItemSkin_DapperShirt_C x2") != std::string::npos);
	CHECK(text.find("FilterItems: 4 (custom data cleared 0)") != std::string::npos);
	CHECK(text.find("BlockSkinApply: structures 2, items 1 StructureSkinCustomBP_C x2") != std::string::npos);
	CHECK(text.find("item strips: on entry 5, on load 6 (mod ids cleared 7)") != std::string::npos);
	c.Clear();
	CHECK(c.structure_skins_blanked_for_console == 0 && c.blocked_skin_classes.Distinct() == 0);

	ScanResult r;
	CHECK(r.Percent() == 0.0);
	r.actors_seen = 100; r.structures = 40; r.structures_with_skin = 10; r.official = 4; r.custom = 6;
	r.official_classes.Add("Tileset_Frontier_C", 4);
	r.custom_ids.Add("1287264", 6);
	r.structure_classes.Add("Wall_Stone_C", 10);
	r.flag_custom = 6;
	CHECK(r.Percent() == 25.0);
	std::string scan = FormatScan(r);
	CHECK(scan.find("10 with a skin (25.00%): 4 official, 6 custom") != std::string::npos);
	CHECK(scan.find("Tileset_Frontier_C x4") != std::string::npos);
	CHECK(scan.find("1287264 x6") != std::string::npos);
	CHECK(scan.find("Wall_Stone_C x10") != std::string::npos);
	CHECK(scan.find("6 true, 0 true but not custom") != std::string::npos);
	CHECK(scan.find("strip:") == std::string::npos);        // no strip line for a plain scan

	r.would_strip = 10;
	scan = FormatScan(r);
	CHECK(scan.find("strip: would strip 10, stripped 0, failed 0, kept 0") != std::string::npos);
}

// Expectations for configs/config.json and configs/config.commented.json as shipped.
static void TestPlayerCommands()
{
	const Settings d;
	CHECK(!d.enable_player_hide_commands && !d.enable_player_strip);
	CHECK(d.hide_skins_command == "/hideskins" && d.show_skins_command == "/showskins" && d.strip_skins_command == "/stripskins");
	CHECK(d.player_strip_cooldown_minutes == 30);
	CHECK(ParseSettings(Parse(R"({"EnablePlayerHideCommands": true, "HideSkinsCommand": "/nocosm", "StripSkinsCommand": "/clean_up"})")).hide_skins_command == "/nocosm");
	CHECK(ParseSettings(Parse(R"({"EnablePlayerStrip": true})")).enable_player_strip);
	CHECK(ParseSettings(Parse(R"({"PlayerStripCooldown_Minutes": 0})")).player_strip_cooldown_minutes == 0);
	CHECK(Throws([] { ParseSettings(Parse(R"({"PlayerStripCooldown_Minutes": 2000})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"HideSkinsCommand": "hideskins"})")); }));      // no slash
	CHECK(Throws([] { ParseSettings(Parse(R"({"ShowSkinsCommand": "/show skins"})")); }));    // space
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripSkinsCommand": "/"})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"StripSkinsCommand": 5})")); }));

	// skin groups
	CHECK(GroupsFromWord("structures") == SkinGroups::Structures && GroupsFromWord("Items") == SkinGroups::Items && GroupsFromWord("ALL") == SkinGroups::All);
	CHECK(GroupsFromWord("structure") == SkinGroups::Structures && GroupsFromWord("item") == SkinGroups::Items);
	CHECK(!GroupsFromWord("") && !GroupsFromWord("armor") && !GroupsFromWord("none"));
	CHECK((SkinGroups::Structures | SkinGroups::Items) == SkinGroups::All);
	CHECK(Without(SkinGroups::All, SkinGroups::Items) == SkinGroups::Structures && Without(SkinGroups::Items, SkinGroups::All) == SkinGroups::None);
	CHECK(Without(SkinGroups::Structures, SkinGroups::Items) == SkinGroups::Structures);
	for (SkinGroups groups : {SkinGroups::Structures, SkinGroups::Items, SkinGroups::All})
		CHECK(GroupsFromWord(GroupsWord(groups)) == groups);

	// player choices: storage
	constexpr SkinGroups none = SkinGroups::None, structures = SkinGroups::Structures, items = SkinGroups::Items, all = SkinGroups::All;
	int stored = 0;
	for (SkinGroups hide : {none, structures, items, all})
		for (SkinGroups show : {none, structures, items, all})
			if (!Overlaps(hide, show) && (hide | show) != none)
			{
				++stored;
				CHECK(ChoiceFromText(ChoiceText({ hide, show })) == SkinChoice({ hide, show }));
				CHECK(ChoiceText({ hide, show }).size() <= 40);   // fits the database column
			}
	CHECK(stored == 8);
	CHECK(ChoiceText(kHideAll) == "hide" && ChoiceText({ structures, items }) == "hide structures, show items" && ChoiceText({}).empty());
	CHECK(!ChoiceFromText("") && !ChoiceFromText("all") && !ChoiceFromText("hide hats") && !ChoiceFromText("hide, show items") && !ChoiceFromText("show items now"));

	const std::string upper = "0002841F112C4CEE8F3C828460BA88FF", lower = "0002841f112c4cee8f3c828460ba88ff";
	PlayerChoices list;
	CHECK(list.Empty() && list.Get(upper) == SkinChoice{});
	CHECK(list.Set(upper, kHideAll));
	CHECK(!list.Set(lower, kHideAll));                         // same ID, other case: no change
	CHECK(list.Get(lower) == kHideAll && list.Size() == 1);
	CHECK(list.Set(lower, { none, items }) && list.Get(upper).show == items && list.Size() == 1);
	CHECK(!list.Set("", kHideAll) && !list.Set("bad id", kHideAll) && !list.Set("../x", kHideAll));
	CHECK(!list.Set("00000000000000000000000000000001", {}));
	list.Set("aaaa1111", kHideAll);
	list.Set("bbbb2222", { structures, items });
	const PlayerChoices again = ChoicesFromJson(ChoicesToJson(list));
	CHECK(again.Size() == 3 && again.Get(upper) == SkinChoice({ none, items }) && again.Get("aaaa1111") == kHideAll && again.Get("bbbb2222") == SkinChoice({ structures, items }));
	CHECK(ChoicesToJson(list).at("HiddenSkinsPlayers").at(1) == "aaaa1111");   // "hide all" is written as before 1.4
	CHECK(ChoicesFromJson(Parse(R"({"HiddenSkinsPlayers": ["abc123", 5, "", "abc123", "def456 hats"]})")).Size() == 1);
	CHECK(ChoicesFromJson(Parse(R"({"HiddenSkinsPlayers": ["abc123"]})")).Get("abc123") == kHideAll);   // file from an older version
	CHECK(Throws([] { ChoicesFromJson(Parse("[]")); }));
	CHECK(Throws([] { ChoicesFromJson(Parse(R"({"HiddenSkinsPlayers": 3})")); }));
	CHECK(list.Set(upper, {}) && list.Size() == 2);

	// what the commands do to a choice
	CHECK(ApplyHide({}, all) == kHideAll && ApplyHide(kHideAll, items) == SkinChoice({ items, none }));
	CHECK(ApplyHide({ none, all }, structures) == SkinChoice({ structures, items }));
	SkinGroups refused = none;
	CHECK(ApplyShow(kHideAll, items, none, all, refused) == SkinChoice({ structures, none }) && refused == none);   // PC: nothing is turned on, only un-hidden
	CHECK(ApplyShow({}, all, none, all, refused) == SkinChoice{} && refused == none);
	CHECK(ApplyShow({}, all, all, none, refused) == SkinChoice{} && refused == all);                                // console, not allowed
	CHECK(ApplyShow({}, all, all, items, refused) == SkinChoice({ none, items }) && refused == structures);         // console, items allowed
	CHECK(ApplyShow({}, structures, all, items, refused) == SkinChoice{} && refused == structures);
	CHECK(ApplyShow({}, all, all, all, refused) == SkinChoice({ none, all }) && refused == none);
	CHECK(ApplyShow(kHideAll, items, all, all, refused) == SkinChoice({ structures, items }) && refused == none);
	for (SkinGroups hide : {none, structures, items, all})
		for (SkinGroups show : {none, structures, items, all})
			for (SkinGroups groups : {structures, items, all})
				for (SkinGroups may : {none, structures, items, all})
					if (!Overlaps(hide, show))
					{
						const SkinChoice hidden = ApplyHide({ hide, show }, groups), shown = ApplyShow({ hide, show }, groups, all, may, refused);
						CHECK(!Overlaps(hidden.hide, hidden.show) && !Overlaps(shown.hide, shown.show));
						CHECK(!Overlaps(shown.hide, groups) && Common(refused, may) == none);
					}

	// what counts for a connection
	Settings s;
	PlayerChoices choices;
	choices.Set("aaaa1111", { structures, items });
	choices.Set("cccc3333", { none, all });
	CHECK(HiddenGroups(s, choices, "aaaa1111") == none);                    // commands not enabled: the choices are ignored
	s.players_may_unblock = all;
	CHECK(UnblockedGroups(s, choices, "cccc3333") == none);
	s.enable_player_hide_commands = true;
	CHECK(HiddenGroups(s, choices, "AAAA1111") == structures && UnblockedGroups(s, choices, "AAAA1111") == items);
	CHECK(HiddenGroups(s, choices, "bbbb2222") == none && UnblockedGroups(s, choices, "bbbb2222") == none);
	s.players_may_unblock = items;                                          // the operator allows less than before
	CHECK(UnblockedGroups(s, choices, "cccc3333") == items);
	s.players_may_unblock = none;
	CHECK(UnblockedGroups(s, choices, "cccc3333") == none);
	s.treat_as_console_players.push_back("bbbb2222");
	CHECK(HiddenGroups(s, choices, "bbbb2222") == all);                     // the test list still works on its own
	s.block_item_skins_for_consoles = false;
	s.block_structure_skins_for_consoles = false;
	CHECK(!ConsoleBlockingOn(s, all));
	s.block_item_skins_for_consoles = true;
	CHECK(ConsoleBlockingOn(s, all) && ConsoleBlockingOn(s, items) && !ConsoleBlockingOn(s, structures));
	s.block_item_skins_for_consoles = false;
	s.block_structure_skins_for_consoles = true;
	CHECK(ConsoleBlockingOn(s, all) && !ConsoleBlockingOn(s, items) && ConsoleBlockingOn(s, structures));

	CHECK(d.players_may_unblock == none && d.auto_reblock_seconds == 180);
	CHECK(ParseSettings(Parse(R"({"PlayersMayUnblock": "Items"})")).players_may_unblock == items);
	CHECK(ParseSettings(Parse(R"({"PlayersMayUnblock": "all"})")).players_may_unblock == all);
	CHECK(ParseSettings(Parse(R"({"PlayersMayUnblock": "None", "AutoReblock_Seconds": 0})")).auto_reblock_seconds == 0);
	for (const char* bad : {R"({"PlayersMayUnblock": ""})", R"({"PlayersMayUnblock": true})", R"({"PlayersMayUnblock": "armor"})", R"({"AutoReblock_Seconds": 901})"})
		CHECK(Throws([&] { ParseSettings(Parse(bad)); }));

	// automatic block after short sessions
	{
		ShortSessionGuard guard;
		CHECK(!guard.Join("p", 1000, 180));                                 // first join
		guard.Heard("p", 1090);                                             // gone after 90 s
		CHECK(!guard.Join("p", 1400, 180));                                 // back 5 minutes later: one short session
		guard.Heard("p", 1430);
		CHECK(guard.Join("p", 1700, 180));                                  // two in a row
		guard.Heard("p", 1720);
		CHECK(!guard.Join("p", 1900, 180));                                 // the count starts again
	}
	{
		ShortSessionGuard guard;
		guard.Join("p", 0, 180);
		guard.Heard("p", 60);
		CHECK(!guard.Join("p", 200, 180));
		guard.Heard("p", 200 + 181);                                        // stayed longer than the limit: the row is broken
		CHECK(!guard.Join("p", 500, 180));
		guard.Heard("p", 520);
		CHECK(!guard.Join("p", 600, 180));
		CHECK(!guard.Join("q", 600, 180));                                  // players are counted on their own
	}
	{
		ShortSessionGuard guard;                                            // quick visits spread over the day are not a crash loop
		for (long long now = 0; now < 20000; now += 1000)
		{
			CHECK(!guard.Join("p", now, 180));
			guard.Heard("p", now + 60);
		}
		guard.Prune(19060 + ShortSessionGuard::kRejoinWindowSeconds);
		CHECK(guard.Size() == 1);
		guard.Prune(19061 + ShortSessionGuard::kRejoinWindowSeconds);
		CHECK(guard.Size() == 0);
	}

	// player strip scope: only the caller's own team, and only a player or tribe team
	CHECK(InPlayerStripScope(123456, 123456));
	CHECK(!InPlayerStripScope(123457, 123456));
	CHECK(!InPlayerStripScope(0, 0));                           // no team: never in scope
	CHECK(!InPlayerStripScope(49999, 49999));                   // below the first player team (NPC / wild)
	CHECK(InPlayerStripScope(50000, 50000));

	// cooldown and report validity
	CHECK(CooldownMinutesLeft(1000, 0, 30) == 0);               // never stripped
	CHECK(CooldownMinutesLeft(1000, 900, 0) == 0);              // cooldown off
	CHECK(CooldownMinutesLeft(1000 + 60, 1000, 30) == 29);      // 29 min 0 s left
	CHECK(CooldownMinutesLeft(1000 + 30 * 60, 1000, 30) == 0);
	CHECK(CooldownMinutesLeft(1000 + 29 * 60 + 1, 1000, 30) == 1);   // 59 s left rounds up
	CHECK(PlayerReportStillValid(1500, 1000) && PlayerReportStillValid(1600, 1000));
	CHECK(!PlayerReportStillValid(1601, 1000) && !PlayerReportStillValid(1000, 0));
	CHECK(TribeBackupName(123456, 1700000000) == "strip-tribe123456-1700000000.jsonl");
	CHECK(IsSafeBackupName(TribeBackupName(123456, 1700000000)));
	CHECK(ParseTribeId("1234567890") == 1234567890 && ParseTribeId("50000") == 50000);
	CHECK(ParseTribeId("") == 0 && ParseTribeId("49999") == 0 && ParseTribeId("12a45") == 0 && ParseTribeId("-50000") == 0);
	CHECK(ParseTribeId("2147483648") == 0 && ParseTribeId("99999999999") == 0);

	// preference storage
	CHECK(!d.preferences_in_database && d.database_refresh_seconds == 30);
	CHECK(d.db.port == 3306 && d.db.name == "cosmeticsdisabler" && d.db.table == "hidden_skins_players" && !d.db.ssl);
	{
		const Settings db = ParseSettings(Parse(R"({"PlayerPreferenceStorage": "Database", "DatabaseRefresh_Seconds": 60,
			"Database": {"Host": "10.0.0.5", "Port": 3307, "User": "ark", "Password": "x", "Name": "cluster_prefs", "Table": "hide_v2", "Ssl": true}})"));
		CHECK(db.preferences_in_database && db.database_refresh_seconds == 60);
		CHECK(db.db.host == "10.0.0.5" && db.db.port == 3307 && db.db.user == "ark" && db.db.name == "cluster_prefs" && db.db.table == "hide_v2" && db.db.ssl);
	}
	CHECK(Throws([] { ParseSettings(Parse(R"({"PlayerPreferenceStorage": "Mongo"})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"PlayerPreferenceStorage": "Database"})")); }));               // no user
	CHECK(Throws([] { ParseSettings(Parse(R"({"Database": {"Table": "x; DROP TABLE y"}})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"Database": {"Name": "a`b"}})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"Database": {"Port": 70000}})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"Database": 5})")); }));
	CHECK(Throws([] { ParseSettings(Parse(R"({"DatabaseRefresh_Seconds": 1})")); }));
	CHECK(IsValidSqlName("hidden_skins_players") && !IsValidSqlName("") && !IsValidSqlName("a-b") && !IsValidSqlName(std::string(65, 'a')));
	CHECK(SqlSelectPreferences("t1", true) == "SELECT `eos_id`, `choice` FROM `t1`");
	CHECK(SqlSelectPreferences("t1", false) == "SELECT `eos_id` FROM `t1`");
	CHECK(SqlCreatePreferenceTable("t1").find("CREATE TABLE IF NOT EXISTS `t1`") == 0 && SqlCreatePreferenceTable("t1").find("`choice`") != std::string::npos);
	CHECK(SqlAddChoiceColumn("t1").find("ALTER TABLE `t1` ADD COLUMN `choice`") == 0);
	CHECK(SqlSetPreference("t1", "AAAA1111", kHideAll, "TheIsland", true).find("VALUES ('aaaa1111', 'TheIsland', 'hide')") != std::string::npos);
	CHECK(SqlSetPreference("t1", "AAAA1111", { structures, items }, "TheIsland", true).find("'hide structures, show items')") != std::string::npos);
	CHECK(SqlSetPreference("t1", "AAAA1111", { none, items }, "", true).find("`choice` = VALUES(`choice`)") != std::string::npos);
	CHECK(SqlSetPreference("t1", "AAAA1111", kHideAll, "TheIsland", false).find("choice") == std::string::npos);
	CHECK(SqlSetPreference("t1", "AAAA1111", {}, "", true) == "DELETE FROM `t1` WHERE `eos_id` = 'aaaa1111'");
	CHECK(SqlSetPreference("t1", "aaaa1111", kHideAll, "Lost'Colony;--", true).find("'LostColony--'") != std::string::npos);
	CHECK(Throws([&] { SqlSetPreference("t1", "aaaa1111", { items, none }, "", false); }));   // an old table can only store "hide all"
	CHECK(Throws([] { SqlSetPreference("t1", "aa' OR 1=1", kHideAll, "", true); }));
	CHECK(Throws([] { SqlSelectPreferences("t 1", true); }));
	CHECK(Throws([] { SqlAddChoiceColumn("t 1"); }));
}

static void TestFallback()
{
	const Settings f = SafeFallbackSettings();
	CHECK(f.block_structure_skins_for_consoles && f.block_item_skins_for_consoles && f.read_connection_platform);
	CHECK(!f.enable_strip && !f.strip_on_map_load && !f.strip_items_on_load && !f.strip_items_on_entry);
	CHECK(!f.enable_player_hide_commands && !f.enable_player_strip && !f.preferences_in_database);
	CHECK(f.pc_structure_skins_delay_seconds == 0);
	CHECK(f.unequip_skin_items_for_consoles && f.treat_as_console_players.empty());
}

static void CheckShipped(const Settings& s)
{
	CHECK(!s.enable_player_hide_commands && !s.enable_player_strip);   // player commands ship switched off
	CHECK(s.allow_skins_for_players.Empty() && s.players_may_unblock == SkinGroups::None);
	CHECK(!s.preferences_in_database && s.db.user.empty() && s.db.password.empty());   // no credentials in the shipped config
	CHECK(s.player_strip_cooldown_minutes == 30);
	CHECK(s.block_structure_skins_for_consoles);   // console blocking ships on: it is what the plugin is for
	CHECK(s.block_item_skins_for_consoles);
	CHECK(s.unequip_skin_items_for_consoles);
	CHECK(s.treat_as_console_players.empty());
	CHECK(s.read_connection_platform);
	CHECK(s.pc_structure_skins_delay_seconds == 0 && s.pc_structure_skins_per_second == 50);   // PC skin delay ships off
	CHECK(s.summary_interval_seconds == 30);
	CHECK(s.max_detail_lines_per_summary == 50);
	CHECK(s.scan_actors_per_tick == 20000);
	CHECK(!s.enable_strip);                 // must ship switched off
	CHECK(s.strip_mode == "All");
	CHECK(s.allow_skin_classes.empty());
	CHECK(s.strip_per_tick == 50);
	CHECK(!s.filter_items);                 // every new switch ships off
	CHECK(!s.filter_item_custom_data);
	CHECK(!s.block_skin_apply);
	CHECK(!s.strip_on_map_load);
	CHECK(s.strip_on_map_load_delay_seconds == 120);
	CHECK(s.strip_repeat_minutes == 0);
	CHECK(s.block_skin_apply_message.empty());   // silent unless the operator sets a message
}

int main(int argc, char** argv)
{
	TestSettings();
	TestClassify();
	TestStripPolicy();
	TestItemFilterAndGuard();
	TestBackup();
	TestBudget();
	TestKeyCounter();
	TestPlatform();
	TestFormatting();
	TestPlayerCommands();
	TestFallback();

	if (argc >= 2)
	{
		std::ifstream file(argv[1]);
		if (!file.is_open())
		{
			std::cerr << "cannot open " << argv[1] << "\n";
			return 2;
		}
		try
		{
			const nlohmann::json root = nlohmann::json::parse(file, nullptr, true, true);
			const Settings s = ParseSettings(root);
			++g_checks;
			if (argc >= 3 && std::string(argv[2]) == "--shipped")
			{
				CheckShipped(s);
				CHECK(RenamedKeysInUse(root).empty());   // shipped configs use the 0.7 names
				CHECK(RetiredKeysInUse(root).empty());   // and none of the removed probe switches
			}
		}
		catch (const std::exception& e)
		{
			++g_failures;
			std::cerr << argv[1] << ": " << e.what() << "\n";
		}
	}

	std::cout << g_checks << " checks, " << g_failures << " failed\n";
	return g_failures == 0 ? 0 : 1;
}
