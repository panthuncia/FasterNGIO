#include "Archives/ArchiveResolver.h"
#include "Generate.h"
#include "GameData/GameData.h"
#include "Grass/Placement.h"
#include "Platform/DataDirectory.h"
#include "Rejection/WorldIndex.h"
#include "WorldSetup.h"

#include "TestSupport.h"

#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	using namespace FasterNGIO;
	using GameData::FormID;
	using Tests::TempDirectory;

	constexpr std::uint32_t kCompressed = 1u << 18;
	constexpr std::uint32_t kDeleted = 1u << 5;

	// Builds plugin files record by record, in the on-disk layout.
	class PluginWriter
	{
	public:
		PluginWriter& U8(std::uint8_t a_value) { return Raw(&a_value, 1); }
		PluginWriter& U16(std::uint16_t a_value) { return Raw(&a_value, 2); }
		PluginWriter& U32(std::uint32_t a_value) { return Raw(&a_value, 4); }
		PluginWriter& F32(float a_value) { return Raw(&a_value, 4); }
		PluginWriter& Text(std::string_view a_text) { return Raw(a_text.data(), a_text.size()); }
		PluginWriter& Raw(const void* a_data, std::size_t a_size)
		{
			const auto* bytes = static_cast<const std::uint8_t*>(a_data);
			_bytes.insert(_bytes.end(), bytes, bytes + a_size);
			return *this;
		}
		PluginWriter& Bytes(const std::vector<std::uint8_t>& a_bytes) { return Raw(a_bytes.data(), a_bytes.size()); }

		// A subrecord with a 16-bit size.
		PluginWriter& Sub(std::string_view a_signature, const std::vector<std::uint8_t>& a_data)
		{
			return Text(a_signature).U16(static_cast<std::uint16_t>(a_data.size())).Bytes(a_data);
		}

		// A record header (24 bytes) and its data.
		PluginWriter& Record(std::string_view a_signature, std::uint32_t a_formID, const std::vector<std::uint8_t>& a_data, std::uint32_t a_flags = 0)
		{
			return Text(a_signature).U32(static_cast<std::uint32_t>(a_data.size())).U32(a_flags).U32(a_formID).U32(0).U16(44).U16(0).Bytes(a_data);
		}

		// A group around a_contents: the 24-byte header counts itself.
		PluginWriter& Group(std::uint32_t a_label, std::int32_t a_type, const std::vector<std::uint8_t>& a_contents)
		{
			return Text("GRUP").U32(static_cast<std::uint32_t>(a_contents.size() + 24)).U32(a_label).U32(static_cast<std::uint32_t>(a_type)).U32(0).U32(0).Bytes(a_contents);
		}

		[[nodiscard]] const std::vector<std::uint8_t>& Data() const { return _bytes; }

	private:
		std::vector<std::uint8_t> _bytes;
	};

	[[nodiscard]] std::vector<std::uint8_t> Z(std::string_view a_text)
	{
		std::vector<std::uint8_t> bytes(a_text.begin(), a_text.end());
		bytes.push_back(0);
		return bytes;
	}

	[[nodiscard]] std::uint32_t Label(std::string_view a_signature)
	{
		std::uint32_t value = 0;
		std::memcpy(&value, a_signature.data(), 4);
		return value;
	}

	// GRAS DATA: density, slopes, water distance, ranges, wave period and flags (32 bytes).
	[[nodiscard]] std::vector<std::uint8_t> GrassData(std::uint8_t a_density)
	{
		PluginWriter data;
		data.U8(a_density).U8(0).U8(90).U8(0).U16(0).U16(0).U32(0).F32(32.0f).F32(16.0f).F32(0.5f).F32(12.0f).U8(0x4).U8(0).U16(0);
		return data.Data();
	}

	[[nodiscard]] std::vector<std::uint8_t> Tes4(std::uint32_t a_records, std::initializer_list<std::string_view> a_masters)
	{
		PluginWriter header;
		PluginWriter hedr;
		hedr.F32(1.7f).U32(a_records).U32(0x800);
		header.Sub("HEDR", hedr.Data());
		for (const auto master : a_masters) {
			header.Sub("MAST", Z(master)).Sub("DATA", std::vector<std::uint8_t>(8, 0));
		}
		PluginWriter record;
		record.Record("TES4", 0, header.Data());
		return record.Data();
	}

	// Base.esm: a grass type, a compressed one, a land texture, a static, and Tamriel with one
	// cell holding one reference.
	[[nodiscard]] std::vector<std::uint8_t> BasePlugin()
	{
		PluginWriter grass;
		PluginWriter grassData;
		grassData.Sub("EDID", Z("TestGrass")).Sub("MODL", Z("Grass\\Test.nif")).Sub("DATA", GrassData(40));
		grass.Record("GRAS", 0x000800, grassData.Data());

		// A compressed record: its uncompressed size, then the zlib stream.
		PluginWriter other;
		other.Sub("MODL", Z("Grass\\Other.nif")).Sub("DATA", GrassData(10));
		uLongf compressedSize = compressBound(static_cast<uLong>(other.Data().size()));
		std::vector<std::uint8_t> compressed(compressedSize);
		compress(compressed.data(), &compressedSize, other.Data().data(), static_cast<uLong>(other.Data().size()));
		compressed.resize(compressedSize);
		PluginWriter packed;
		packed.U32(static_cast<std::uint32_t>(other.Data().size())).Bytes(compressed);
		grass.Record("GRAS", 0x000802, packed.Data(), kCompressed);

		PluginWriter ltex;
		PluginWriter gnam;
		gnam.U32(0x000800);
		ltex.Record("LTEX", 0x000801, PluginWriter{}.Sub("GNAM", gnam.Data()).Data());

		PluginWriter stat;
		stat.Record("STAT", 0x000B00, PluginWriter{}.Sub("MODL", Z("Rocks\\Rock.nif")).Data());

		PluginWriter cellData;
		PluginWriter xclc;
		xclc.U32(2).U32(static_cast<std::uint32_t>(-3)).U32(0);
		// Has Water, with a height the engine rounds to 13.
		cellData.Sub("DATA", { 2, 0 }).Sub("XCLC", xclc.Data()).Sub("XCLW", PluginWriter{}.F32(12.6f).Data());
		PluginWriter refData;
		PluginWriter name;
		name.U32(0x000B00);
		PluginWriter position;
		position.F32(9000.0f).F32(-11000.0f).F32(50.0f).F32(0).F32(0).F32(0);
		refData.Sub("NAME", name.Data()).Sub("DATA", position.Data());
		// LAND: VHGT is a starting height (in units of 8), one delta per vertex and 3 padding bytes.
		const auto vhgt = [](float a_start) {
			PluginWriter data;
			data.F32(a_start).Bytes(std::vector<std::uint8_t>(33 * 33 + 3, 0));
			return data.Data();
		};
		const std::vector<std::uint8_t> vclr(33 * 33 * 3, 7);
		// DATA without bits 0 and 1: the engine ignores the VHGT and VCLR that follow.
		PluginWriter unflaggedLand;
		unflaggedLand.Sub("DATA", PluginWriter{}.U32(0).Data()).Sub("VHGT", vhgt(10.0f)).Sub("VCLR", vclr);
		PluginWriter cellChildren;
		cellChildren.Group(0x000900, 9, PluginWriter{}.Record("REFR", 0x000A00, refData.Data()).Record("LAND", 0x000A10, unflaggedLand.Data()).Data());
		PluginWriter flaggedLand;
		flaggedLand.Sub("DATA", PluginWriter{}.U32(0x3).Data()).Sub("VHGT", vhgt(4.0f)).Sub("VCLR", vclr);
		PluginWriter worldChildren;
		worldChildren.Record("CELL", 0x000900, cellData.Data()).Bytes(cellChildren.Data());
		worldChildren.Record("CELL", 0x000906, PluginWriter{}.Sub("DATA", { 0, 0 }).Sub("XCLC", PluginWriter{}.U32(0).U32(0).U32(0).Data()).Data())
			.Group(0x000906, 9, PluginWriter{}.Record("LAND", 0x000A11, flaggedLand.Data()).Data());
		// Negative heights truncate toward zero; 2^31 and above leave the worldspace's default.
		worldChildren.Record("CELL", 0x000904, PluginWriter{}.Sub("DATA", { 2, 0 }).Sub("XCLW", PluginWriter{}.F32(-12.7f).Data()).Data());
		worldChildren.Record("CELL", 0x000905, PluginWriter{}.Sub("DATA", { 2, 0 }).Sub("XCLW", PluginWriter{}.U32(0x7F7FFFFFu).Data()).Data());
		PluginWriter world;
		world.Record("WRLD", 0x00003C, PluginWriter{}.Sub("EDID", Z("Tamriel")).Sub("DNAM", PluginWriter{}.F32(-1000.0f).F32(-14000.0f).Data()).Data())
			.Group(0x00003C, 1, worldChildren.Data());
		// A child worldspace using its parent's land data (PNAM bit 0), with a LAND without VHGT, and
		// WhiterunWorld's DATA flags (small world, no LOD water, no grass).
		PluginWriter childChildren;
		childChildren.Record("CELL", 0x000907, PluginWriter{}.Sub("DATA", { 0, 0 }).Sub("XCLC", PluginWriter{}.U32(1).U32(1).U32(0).Data()).Data())
			.Group(0x000907, 9, PluginWriter{}.Record("LAND", 0x000A12, PluginWriter{}.Sub("DATA", PluginWriter{}.U32(0).Data()).Data()).Data());
		world.Record("WRLD", 0x00003D,
			PluginWriter{}.Sub("EDID", Z("Child")).Sub("WNAM", PluginWriter{}.U32(0x3C).Data()).Sub("PNAM", PluginWriter{}.U16(1).Data()).Sub("DATA", { 0x89 }).Data())
			.Group(0x00003D, 1, childChildren.Data());

		PluginWriter plugin;
		plugin.Bytes(Tes4(7, {}))
			.Group(Label("GRAS"), 0, grass.Data())
			.Group(Label("LTEX"), 0, ltex.Data())
			.Group(Label("STAT"), 0, stat.Data())
			.Group(Label("WRLD"), 0, world.Data());
		return plugin.Data();
	}

	// Patch.esp: overrides the grass, deletes the land texture, and adds a grass type whose MODL
	// is behind an XXXX subrecord.
	[[nodiscard]] std::vector<std::uint8_t> PatchPlugin()
	{
		PluginWriter grass;
		grass.Record("GRAS", 0x000800, PluginWriter{}.Sub("MODL", Z("Grass\\Patched.nif")).Sub("DATA", GrassData(80)).Data());
		const auto model = Z("Grass\\Big.nif");
		PluginWriter xxxx;
		PluginWriter size;
		size.U32(static_cast<std::uint32_t>(model.size()));
		xxxx.Sub("XXXX", size.Data()).Text("MODL").U16(0).Bytes(model).Sub("DATA", GrassData(5));
		grass.Record("GRAS", 0x01000803, xxxx.Data());

		PluginWriter ltex;
		ltex.Record("LTEX", 0x000801, {}, kDeleted);

		// Partial forms (0x4000), as SR Exterior Cities writes them: Tamriel with only an EDID, cell
		// 0x900 with nothing of its own, and a worldspace with no earlier version. None of them
		// changes what the engine keeps.
		constexpr std::uint32_t kPartialForm = 1u << 14;
		PluginWriter partialCell;
		partialCell.Record("CELL", 0x000900, PluginWriter{}.Sub("EDID", Z("Partial")).Data(), kPartialForm);
		PluginWriter world;
		world.Record("WRLD", 0x00003C, PluginWriter{}.Sub("EDID", Z("Tamriel")).Data(), kPartialForm)
			.Group(0x00003C, 1, partialCell.Data())
			.Record("WRLD", 0x01000E00, PluginWriter{}.Sub("EDID", Z("Orphan")).Data(), kPartialForm);

		PluginWriter plugin;
		plugin.Bytes(Tes4(3, { "Base.esm" }))
			.Group(Label("GRAS"), 0, grass.Data())
			.Group(Label("LTEX"), 0, ltex.Data())
			.Group(Label("WRLD"), 0, world.Data());
		return plugin.Data();
	}

	void WriteBytes(const std::filesystem::path& a_path, const std::vector<std::uint8_t>& a_bytes)
	{
		Tests::WriteText(a_path, std::string_view(reinterpret_cast<const char*>(a_bytes.data()), a_bytes.size()));
	}

	struct Install
	{
		TempDirectory temp;
		std::filesystem::path data = temp.Path() / "Data";
		std::filesystem::path pluginsTxt = temp.Path() / "plugins.txt";

		Install()
		{
			WriteBytes(data / "Base.esm", BasePlugin());
			WriteBytes(data / "PATCH.ESP", PatchPlugin());
			Tests::WriteText(pluginsTxt, "# load order\r\n*Base.esm\r\n*patch.esp\r\nDisabled.esp\r\n*Missing.esp\r\n");
		}

		[[nodiscard]] std::vector<GameData::LoadOrderEntry> LoadOrder() const { return GameData::PrepareLoadOrder(GameData::ReadPluginsTxt(data, pluginsTxt)); }
	};

	// A version 104 archive with one uncompressed file.
	[[nodiscard]] std::vector<std::uint8_t> MakeArchive(std::string_view a_folder, std::string_view a_file, std::string_view a_contents)
	{
		const std::uint32_t folderNameLength = static_cast<std::uint32_t>(a_folder.size() + 1);
		const std::uint32_t fileNameLength = static_cast<std::uint32_t>(a_file.size() + 1);
		constexpr std::uint32_t kHeader = 36;
		constexpr std::uint32_t kFolderRecord = 16;
		const std::uint32_t dataOffset = kHeader + kFolderRecord + 1 + folderNameLength + 16 + fileNameLength;
		PluginWriter archive;
		archive.Text(std::string_view("BSA\0", 4)).U32(104).U32(kHeader).U32(0x3).U32(1).U32(1).U32(folderNameLength).U32(fileNameLength).U32(0);
		archive.U32(0).U32(0).U32(1).U32(kHeader + kFolderRecord);
		archive.U8(static_cast<std::uint8_t>(folderNameLength)).Text(a_folder).U8(0);
		archive.U32(0).U32(0).U32(static_cast<std::uint32_t>(a_contents.size())).U32(dataOffset);
		archive.Text(a_file).U8(0);
		archive.Text(a_contents);
		return archive.Data();
	}
}

TEST(GameData, ReadsTheLoadOrderFromPluginsTxt)
{
	const Install install;
	const auto loadOrder = install.LoadOrder();
	// Enabled plugins present in Data, matched case-insensitively; masters in each header.
	ASSERT_EQ(loadOrder.size(), 2u);
	EXPECT_EQ(loadOrder[0].pluginName, "base.esm");
	EXPECT_EQ(loadOrder[1].pluginName, "patch.esp");
	EXPECT_EQ(loadOrder[0].fileID.slot, 0u);
	EXPECT_EQ(loadOrder[1].fileID.slot, 1u);
	EXPECT_EQ(loadOrder[1].masters, std::vector<std::string>{ "base.esm" });
	EXPECT_EQ(loadOrder[0].recordCount, 7u);
}

TEST(GameData, RefusesMoreThan254FullPlugins)
{
	// The game wraps the 255th full plugin's index into the light plugins' 0xFE; there is no load
	// order to reproduce, so the run stops and names the first plugin past the limit.
	TempDirectory temp;
	std::vector<GameData::LoadOrderEntry> entries;
	for (int i = 0; i < 255; ++i) {
		const auto path = temp.Path() / std::format("Plugin{:03}.esp", i);
		WriteBytes(path, Tes4(0, {}));
		entries.push_back(GameData::LoadOrderEntry{ .path = path });
	}
	auto fits = entries;
	fits.pop_back();
	EXPECT_EQ(GameData::PrepareLoadOrder(fits).back().fileID.slot, 0xFDu);
	try {
		(void)GameData::PrepareLoadOrder(entries);
		FAIL() << "expected the load order to be refused";
	} catch (const std::runtime_error& e) {
		EXPECT_NE(std::string(e.what()).find("255 enabled"), std::string::npos) << e.what();
		EXPECT_NE(std::string(e.what()).find("Plugin254.esp"), std::string::npos) << e.what();
	}
}

TEST(GameData, ResolvesOverridesDeletionsAndCompressedRecords)
{
	const Install install;
	const auto loadOrder = install.LoadOrder();
	std::vector<GameData::StaticPluginShard> shards;
	for (const auto& entry : loadOrder) {
		shards.push_back(GameData::ParseStaticWorldShard(entry, loadOrder));
	}
	const auto snapshot = GameData::BuildStaticWorldSnapshot(shards);

	// The patch's version wins.
	ASSERT_TRUE(snapshot.grassesByFormID.contains(FormID{ 0x000800 }));
	const auto& grass = snapshot.grassesByFormID.at(FormID{ 0x000800 });
	EXPECT_EQ(grass.modelPath, "Grass\\Patched.nif");
	EXPECT_EQ(grass.density, 80u);
	EXPECT_FLOAT_EQ(grass.positionRange, 32.0f);
	EXPECT_FLOAT_EQ(grass.wavePeriod, 12.0f);
	EXPECT_TRUE(grass.FitsToSlope());
	// A compressed record, and a subrecord whose size comes from XXXX.
	ASSERT_TRUE(snapshot.grassesByFormID.contains(FormID{ 0x000802 }));
	EXPECT_EQ(snapshot.grassesByFormID.at(FormID{ 0x000802 }).modelPath, "Grass\\Other.nif");
	ASSERT_TRUE(snapshot.grassesByFormID.contains(FormID{ 0x01000803 }));
	EXPECT_EQ(snapshot.grassesByFormID.at(FormID{ 0x01000803 }).modelPath, "Grass\\Big.nif");
	// Deleted by the patch.
	EXPECT_FALSE(snapshot.landTexturesByFormID.contains(FormID{ 0x000801 }));

	ASSERT_TRUE(snapshot.worldsByFormID.contains(FormID{ 0x3C }));
	EXPECT_EQ(snapshot.worldsByFormID.at(FormID{ 0x3C }).editorID, "Tamriel");
	ASSERT_TRUE(snapshot.cellsByFormID.contains(FormID{ 0x900 }));
	const auto& cell = snapshot.cellsByFormID.at(FormID{ 0x900 });
	EXPECT_EQ(cell.worldFormID, FormID{ 0x3C });
	EXPECT_EQ(cell.gridX, 2);
	EXPECT_EQ(cell.gridY, -3);
	// Water as the engine loads it.
	EXPECT_TRUE(cell.HasWater());
	EXPECT_EQ(cell.waterHeight, 13.0f);
	EXPECT_EQ(snapshot.cellsByFormID.at(FormID{ 0x904 }).waterHeight, -12.0f);
	EXPECT_FALSE(snapshot.cellsByFormID.at(FormID{ 0x905 }).waterHeight.has_value());
	const auto& tamriel = snapshot.worldsByFormID.at(FormID{ 0x3C });
	EXPECT_EQ(tamriel.defaultWaterHeight, -14000.0f);
	EXPECT_FALSE(tamriel.UsesParentLandData());
	const auto& child = snapshot.worldsByFormID.at(FormID{ 0x3D });
	EXPECT_EQ(child.parentWorldFormID, FormID{ 0x3C });
	EXPECT_TRUE(child.UsesParentLandData());
	EXPECT_EQ(child.defaultWaterHeight, 0.0f);
	EXPECT_EQ(tamriel.defaultLandHeight, -1000.0f);
	// The patch's partial forms keep the earlier versions, and one with no earlier version is skipped.
	EXPECT_FALSE(snapshot.worldsByFormID.contains(FormID{ 0x01000E00 }));
	EXPECT_EQ(cell.worldFormID, FormID{ 0x3C });
	EXPECT_EQ(child.defaultLandHeight, -2048.0f);
	// DATA bit 7: the game grows no grass there, so runs leave the worldspace out.
	EXPECT_FALSE(tamriel.noGrass);
	EXPECT_TRUE(child.noGrass);
	const auto worlds = App::ListWorlds(snapshot);
	const auto summaryOf = [&](FormID a_world) { return *std::ranges::find(worlds, a_world, &App::WorldSummary::formID); };
	EXPECT_FALSE(summaryOf(FormID{ 0x3C }).noGrass);
	EXPECT_TRUE(summaryOf(FormID{ 0x3D }).noGrass);

	// LAND as the engine loads it: VHGT and VCLR count only after DATA's bits 0 and 1, and a LAND
	// without heights sits at its worldspace's default land height.
	const auto landOf = [&](FormID a_world, FormID a_land) -> const GameData::LandInfo& {
		const auto& lands = snapshot.landsByWorldspace.at(a_world);
		return *std::ranges::find(lands, a_land, &GameData::LandInfo::formID);
	};
	const auto& unflagged = landOf(FormID{ 0x3C }, FormID{ 0xA10 });
	EXPECT_TRUE(unflagged.hasHeights);
	EXPECT_EQ(unflagged.heights.front(), -1000.0f);
	EXPECT_EQ(unflagged.heights.back(), -1000.0f);
	EXPECT_FALSE(unflagged.hasVertexColors);
	EXPECT_EQ(unflagged.vertexColors[0][0], 255u);
	const auto& flagged = landOf(FormID{ 0x3C }, FormID{ 0xA11 });
	EXPECT_EQ(flagged.heights.front(), 32.0f);
	EXPECT_EQ(flagged.heights.back(), 32.0f);
	EXPECT_TRUE(flagged.hasVertexColors);
	EXPECT_EQ(flagged.vertexColors[0][0], 7u);
	// The child's LAND is the parent's (PNAM bit 0), not its own 0xA12.
	const auto& childLands = snapshot.landsByWorldspace.at(FormID{ 0x3D });
	ASSERT_EQ(childLands.size(), 1u);
	EXPECT_EQ(childLands[0].formID, FormID{ 0xA11 });
	EXPECT_EQ(childLands[0].heights[500], 32.0f);

	const GameData::CellKey key{ FormID{ 0x3C }, 2, -3 };
	ASSERT_TRUE(snapshot.exteriorPlacementsByCell.contains(key));
	const auto& placements = snapshot.exteriorPlacementsByCell.at(key);
	ASSERT_EQ(placements.size(), 1u);
	EXPECT_EQ(placements[0].baseFormID, FormID{ 0xB00 });
	EXPECT_FLOAT_EQ(placements[0].position[0], 9000.0f);
}

TEST(GameData, NormalizesModelPaths)
{
	EXPECT_EQ(GameData::NormalizeModelPath("  Rocks/Rock01.NIF "), "meshes\\rocks\\rock01.nif");
	EXPECT_EQ(GameData::NormalizeModelPath("Meshes\\Trees\\Pine.nif"), "meshes\\trees\\pine.nif");
	EXPECT_EQ(GameData::NormalizeModelPath("textures\\rock.dds"), "");
}

TEST(GameData, GrassCacheModelPathIsTheEnginesString)
{
	// MODL as stored, case and separators kept, after the "meshes\" the engine prefixes and skips.
	EXPECT_EQ(GameData::GrassCacheModelPath("Landscape\\Grass\\DeadPineDrJ03.nif"), "Landscape\\Grass\\DeadPineDrJ03.nif");
	EXPECT_EQ(GameData::GrassCacheModelPath("Meshes\\Landscape\\Grass\\A.nif"), "Landscape\\Grass\\A.nif");
	EXPECT_EQ(GameData::GrassCacheModelPath("Data/meshes/Grass/B.nif"), "Grass/B.nif");
	// A path starting with m keeps itself unless it starts with "meshes\" exactly.
	EXPECT_EQ(GameData::GrassCacheModelPath("Meshes/Grass/C.nif"), "Meshes/Grass/C.nif");
	EXPECT_EQ(GameData::GrassCacheModelPath("Mods\\meshes\\D.nif"), "Mods\\meshes\\D.nif");
	EXPECT_EQ(GameData::GrassCacheModelPath(std::string_view("Grass\\E.nif\0\0", 13)), "Grass\\E.nif");
}

TEST(Archives, ReadsArchivesAndPrefersLooseFiles)
{
	const Install install;
	WriteBytes(install.data / "Base.bsa", MakeArchive("meshes\\test", "box.nif", "archived"));
	WriteBytes(install.data / "Patch.bsa", MakeArchive("Meshes\\Test", "Lid.NIF", "lid"));
	const auto loadOrder = install.LoadOrder();
	{
		const Archives::ArchiveResolver resolver(install.data, Archives::DefaultArchiveOrder(loadOrder));
		const auto box = resolver.Read("Meshes/Test/Box.nif");
		ASSERT_TRUE(box.has_value());
		EXPECT_EQ(std::string(box->begin(), box->end()), "archived");
		const auto lid = resolver.Read("data\\meshes\\test\\lid.nif");
		ASSERT_TRUE(lid.has_value());
		EXPECT_EQ(std::string(lid->begin(), lid->end()), "lid");
		EXPECT_FALSE(resolver.Read("meshes\\test\\none.nif").has_value());
	}

	Tests::WriteText(install.data / "meshes" / "test" / "box.nif", "loose");
	const Archives::ArchiveResolver resolver(install.data, Archives::DefaultArchiveOrder(loadOrder));
	const auto box = resolver.Read("meshes\\test\\box.nif");
	ASSERT_TRUE(box.has_value());
	EXPECT_EQ(std::string(box->begin(), box->end()), "loose");
}

TEST(Archives, LoadsTheArchivesTheIniListsName)
{
	const Install install;
	WriteBytes(install.data / "Custom Grass.bsa", MakeArchive("meshes\\grass", "tuft.nif", "tuft"));
	const auto loadOrder = install.LoadOrder();
	EXPECT_FALSE(Archives::ArchiveResolver(install.data, Archives::DefaultArchiveOrder(loadOrder)).Read("meshes\\grass\\tuft.nif").has_value());

	Archives::ArchiveIniLists ini;
	ini.resourceArchiveList2 = std::vector<std::string>{ "Skyrim - Textures0.bsa", "Custom Grass.bsa" };
	const auto order = Archives::DefaultArchiveOrder(loadOrder, ini);
	// The default first list, the INI's second list, then the plugins' own archives.
	EXPECT_EQ(order[0], "Skyrim - Misc.bsa");
	EXPECT_EQ(order[7], "Skyrim - Textures0.bsa");
	EXPECT_EQ(order[8], "Custom Grass.bsa");
	EXPECT_GT(std::ranges::find(order, "Base.bsa") - order.begin(), 8);
	EXPECT_TRUE(Archives::ArchiveResolver(install.data, order).Read("meshes\\grass\\tuft.nif").has_value());
}

TEST(DataDirectory, FindsNamesCaseInsensitively)
{
	const TempDirectory temp;
	Tests::WriteText(temp.Path() / "Skyrim.ESM");
	const auto found = Platform::FindInDirectory(temp.Path(), "skyrim.esm");
	ASSERT_TRUE(found.has_value());
	EXPECT_TRUE(std::filesystem::exists(*found));
	EXPECT_FALSE(Platform::FindInDirectory(temp.Path(), "update.esm").has_value());
}

TEST(GameData, ReplacementLandscapeAndIgnoredOverridesKeepGrassAtWinningGroundHeight) {
	// Exercise the exact shared shard/resolver path used by generation, then place actual blades.
	const FormID worldID{0x800}, cellID{0x801}, grassID{0x802}, textureID{0x803};
	GameData::StaticPluginShard base, replacement, ignored;
	base.worlds.push_back(tesworld::WorldInfo{.formID = worldID});
	base.cells.push_back(tesworld::CellInfo{.formID = cellID, .worldFormID = worldID, .gridX = -1, .gridY = 2});
	base.grasses.push_back(tesworld::GrassInfo{.formID = grassID, .modelPath = "Grass/Test.nif", .density = 100});
	base.landTextures.push_back(tesworld::LandTextureInfo{.formID = textureID, .grassFormIDs = {grassID}});
	tesworld::LandInfo land{.formID = FormID{0x804}, .parentCell = cellID, .hasHeights = true};
	land.heights.fill(700.0f);
	for (std::uint8_t q = 0; q < 4; ++q)
		land.baseTextures[q] = tesworld::LandBaseTexture{textureID, q};
	base.lands.push_back(land);
	land.formID = FormID{0x805};
	land.heights.fill(120.0f);
	replacement.lands.push_back(land); // New LAND identity, same CELL: only the new landscape exists.
	for (const auto &[id, sig] :
		 std::vector<std::pair<FormID, const char *>>{{cellID, "CELL"}, {grassID, "GRAS"}, {textureID, "LTEX"}, {land.formID, "LAND"}}) {
		ignored.suppressors.push_back(tesworld::StaticRecordSuppressor{.formID = id, .signature = tesworld::FourCCFromString(sig), .flags = 0x1020});
	}
	const auto snapshot = GameData::BuildStaticWorldSnapshot({base, replacement, ignored});
	const auto &lands = snapshot.landsByWorldspace.at(worldID);
	ASSERT_EQ(lands.size(), 1u);
	EXPECT_EQ(lands[0].formID, land.formID);
	const auto candidates = Grass::GenerateCellCandidates(snapshot, lands[0], {});
	ASSERT_FALSE(candidates.blades.empty());
	for (const auto &blade : candidates.blades)
		EXPECT_FLOAT_EQ(blade.position[2], 120.0f);
}

namespace
{
	constexpr FormID kRoot{ 0x100 };
	constexpr FormID kChild{ 0x101 };
	constexpr FormID kGrandchild{ 0x102 };
	constexpr FormID kGrass{ 0x200 };
	constexpr FormID kTexture{ 0x201 };
	constexpr float kRootGround = 100.0f;
	constexpr float kOwnGround = 900.0f;

	// Three worldspaces, each the next one's parent and lending it its land: the root with LAND from
	// (-6, -6) to (6, 6), the others with whatever cells a test adds.
	struct LandFamily
	{
		GameData::StaticPluginShard shard;
		std::uint32_t nextForm{ 0x1000 };

		LandFamily()
		{
			AddWorld(kRoot, {});
			AddWorld(kChild, kRoot);
			AddWorld(kGrandchild, kChild);
			auto& grass = shard.grasses.emplace_back();
			grass.formID = kGrass;
			grass.modelPath = "Grass/Test.nif";
			grass.density = 100;
			auto& texture = shard.landTextures.emplace_back();
			texture.formID = kTexture;
			texture.grassFormIDs = { kGrass };
			for (std::int32_t y = -6; y <= 6; ++y) {
				for (std::int32_t x = -6; x <= 6; ++x) {
					AddLand(AddCell(kRoot, x, y), kRootGround);
				}
			}
		}

		void AddWorld(FormID a_world, std::optional<FormID> a_parent)
		{
			auto& world = shard.worlds.emplace_back();
			world.formID = a_world;
			world.parentWorld = a_parent;
			world.parentUseFlags = a_parent ? 1 : 0;
		}

		[[nodiscard]] tesworld::WorldInfo& World(FormID a_world) { return *std::ranges::find(shard.worlds, a_world, &tesworld::WorldInfo::formID); }

		FormID AddCell(FormID a_world, std::int32_t a_x, std::int32_t a_y, std::uint32_t a_flags = 0)
		{
			auto& cell = shard.cells.emplace_back();
			cell.formID = FormID{ nextForm++ };
			cell.worldFormID = a_world;
			cell.flags = a_flags;
			cell.gridX = a_x;
			cell.gridY = a_y;
			return cell.formID;
		}

		void AddLand(FormID a_cell, float a_height)
		{
			auto& land = shard.lands.emplace_back();
			land.formID = FormID{ nextForm++ };
			land.parentCell = a_cell;
			land.hasHeights = true;
			land.heights.fill(a_height);
			for (std::uint8_t quadrant = 0; quadrant < 4; ++quadrant) {
				land.baseTextures[quadrant] = tesworld::LandBaseTexture{ kTexture, quadrant };
			}
		}

		[[nodiscard]] GameData::StaticWorldSnapshot Build() const { return GameData::BuildStaticWorldSnapshot({ shard }); }
	};

	[[nodiscard]] const GameData::LandInfo& LandAt(const GameData::StaticWorldSnapshot& a_snapshot, FormID a_world, std::int32_t a_x, std::int32_t a_y)
	{
		for (const auto& land : a_snapshot.landsByWorldspace.at(a_world)) {
			if (land.cellX == a_x && land.cellY == a_y) {
				return land;
			}
		}
		throw std::out_of_range("no LAND there");
	}
}

TEST(ParentLand, CoversTheCellsTheGameLoadsAroundTheWorldsOwn)
{
	LandFamily family;
	family.AddCell(kChild, 0, 0);
	family.AddCell(kChild, 6, 0);
	// The persistent cell is no place in the grid.
	family.AddCell(kChild, -5, -5, 0x400);
	const auto snapshot = family.Build();

	// x = 7 and 8 are loaded too, but the parent has no LAND there.
	std::vector<std::pair<std::int32_t, std::int32_t>> expected;
	for (std::int32_t y = -2; y <= 2; ++y) {
		for (const std::int32_t x : { -2, -1, 0, 1, 2, 4, 5, 6 }) {
			expected.emplace_back(x, y);
		}
	}
	std::vector<std::pair<std::int32_t, std::int32_t>> selected;
	for (const auto* land : App::SelectLands(snapshot, kChild, {})) {
		selected.emplace_back(*land->cellX, *land->cellY);
	}
	EXPECT_EQ(selected, expected);
	const auto worlds = App::ListWorlds(snapshot);
	EXPECT_EQ(std::ranges::find(worlds, kChild, &App::WorldSummary::formID)->cells, expected.size());
	// The parent keeps its own, and a worldspace without cells gets none.
	EXPECT_EQ(snapshot.landsByWorldspace.at(kRoot).size(), 169u);
	EXPECT_FALSE(snapshot.landsByWorldspace.contains(kGrandchild));
}

TEST(ParentLand, ReplacesTheWorldsOwnOnlyWithUseLandData)
{
	LandFamily family;
	family.AddLand(family.AddCell(kChild, 1, 1), kOwnGround);
	const auto expectGround = [](const GameData::StaticWorldSnapshot& a_snapshot, float a_height) {
		const auto candidates = Grass::GenerateCellCandidates(a_snapshot, LandAt(a_snapshot, kChild, 1, 1), {});
		ASSERT_FALSE(candidates.blades.empty());
		for (const auto& blade : candidates.blades) {
			EXPECT_FLOAT_EQ(blade.position[2], a_height);
		}
	};
	expectGround(family.Build(), kRootGround);

	// The other use flags leave a worldspace its own LAND.
	family.World(kChild).parentUseFlags = 0x7E;
	const auto snapshot = family.Build();
	expectGround(snapshot, kOwnGround);
	EXPECT_EQ(snapshot.landsByWorldspace.at(kChild).size(), 1u);
}

TEST(ParentLand, FollowsAChainOfParents)
{
	LandFamily family;
	// The middle worldspace's LAND has no part in it.
	family.AddLand(family.AddCell(kChild, 4, 4), kOwnGround);
	family.AddCell(kGrandchild, 4, 4);
	const auto snapshot = family.Build();
	const auto& lands = snapshot.landsByWorldspace.at(kGrandchild);
	EXPECT_EQ(lands.size(), 25u);
	for (const auto& land : lands) {
		EXPECT_EQ(land.worldFormID, kGrandchild);
		EXPECT_EQ(land.heights.front(), kRootGround);
	}
}

TEST(ParentLand, TakesTheWaterOfTheWorldsOwnCells)
{
	LandFamily family;
	for (auto& cell : family.shard.cells) {
		cell.cellFlags = 0x2;
		cell.waterHeight = 5000.0f;
	}
	family.World(kRoot).defaultWaterHeight = -14000.0f;
	const auto own = family.AddCell(kChild, 0, 0);
	family.shard.cells.back().cellFlags = 0x2;
	family.shard.cells.back().waterHeight = 4000.0f;
	const auto snapshot = family.Build();

	const auto& withCell = LandAt(snapshot, kChild, 0, 0);
	EXPECT_EQ(withCell.parentCell, own);
	EXPECT_TRUE(Grass::GenerateCellCandidates(snapshot, withCell, {}).blades.empty());
	// Without a cell there, the default, not the water of the parent's cell.
	EXPECT_FALSE(Grass::GenerateCellCandidates(snapshot, LandAt(snapshot, kChild, 1, 0), {}).blades.empty());
}

TEST(ParentLand, IsRejectedByTheWorldsOwnObjects)
{
	LandFamily family;
	family.AddCell(kChild, 0, 0);
	auto snapshot = family.Build();
	for (const auto& [world, base] : { std::pair{ kRoot, 0x800u }, std::pair{ kChild, 0x801u } }) {
		auto& object = snapshot.baseObjectsByFormID[FormID{ base }];
		object.formID = FormID{ base };
		object.modelPath = std::format("rock{:x}.nif", base);
		snapshot.exteriorPlacementsByCell[GameData::CellKey{ world, 0, 0 }].emplace_back().baseFormID = FormID{ base };
	}

	const TempDirectory data;
	const Archives::ArchiveResolver resolver(data.Path(), {});
	const Rejection::WorldIndex index(snapshot, kChild, resolver, {}, 0.0f);
	ASSERT_EQ(index.Models().size(), 1u);
	EXPECT_EQ(index.Models()[0].path, GameData::NormalizeModelPath("rock801.nif"));
}
