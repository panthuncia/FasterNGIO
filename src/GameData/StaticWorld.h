#pragma once

#include "GameData/LoadOrder.h"
#include "GameData/Records.h"

#include <cstddef>
#include <span>
#include <unordered_map>
#include <vector>

namespace FasterNGIO::GameData
{
	using StaticPluginShard = tesworld::StaticPluginShard;

	// Parses the records FasterNGIO needs from one plugin of a prepared load order. Safe to call for
	// several plugins at once.
	[[nodiscard]] StaticPluginShard ParseStaticWorldShard(const LoadOrderEntry& a_entry, std::span<const LoadOrderEntry> a_loadOrder);

	// The winning version of every record, with LAND and placed references bucketed by exterior
	// cell. Immutable once built.
	struct StaticWorldSnapshot
	{
		std::unordered_map<FormID, BaseObjectInfo, FormIDHash> baseObjectsByFormID;
		std::unordered_map<FormID, LandTextureInfo, FormIDHash> landTexturesByFormID;
		std::unordered_map<FormID, GrassInfo, FormIDHash> grassesByFormID;
		std::unordered_map<FormID, MaterialTypeInfo, FormIDHash> materialTypesByFormID;
		std::unordered_map<FormID, TextureSetInfo, FormIDHash> textureSetsByFormID;
		std::unordered_map<FormID, MaterialObjectInfo, FormIDHash> materialObjectsByFormID;
		// For base objects, land textures, material types, texture sets and material objects: the
		// order the engine creates the forms in (the first plugin defining each, in load order, then
		// record order) and the editor ID of that first definition, as powerofthree's Tweaks keeps
		// it. Seasons of Skyrim's automatic winter swaps depend on both.
		std::unordered_map<FormID, std::uint32_t, FormIDHash> creationOrder;
		std::unordered_map<FormID, std::string, FormIDHash> firstEditorIDs;
		std::unordered_map<FormID, WorldInfo, FormIDHash> worldsByFormID;
		std::unordered_map<FormID, CellInfo, FormIDHash> cellsByFormID;
		// LAND whose cell is an exterior cell with grid coordinates. A worldspace that uses its parent's
		// land has copies of the parent's instead of its own, for the cells the game loads there.
		std::unordered_map<FormID, std::vector<LandInfo>, FormIDHash> landsByWorldspace;
		// Enabled references whose base object is known, by exterior cell.
		std::unordered_map<CellKey, std::vector<PlacementInfo>, CellKeyHash> exteriorPlacementsByCell;
	};

	// Resolves the shards (in load order) the way the engine does: the last plugin's version of a
	// form wins, and a deleted version removes it. Ignored records leave earlier versions intact.
	[[nodiscard]] StaticWorldSnapshot BuildStaticWorldSnapshot(const std::vector<StaticPluginShard>& a_shards);

	// The worldspace a_world's land data (default land and water heights) comes from: itself, or its
	// parent while PNAM's Use Land Data bit is set, as TESWorldSpace does. Null when a_world is unknown.
	[[nodiscard]] const WorldInfo* LandDataWorld(const std::unordered_map<FormID, WorldInfo, FormIDHash>& a_worlds, FormID a_world);
}
