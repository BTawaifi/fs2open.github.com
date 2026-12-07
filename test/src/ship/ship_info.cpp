#include <gtest/gtest.h>

#include "util/FSTestFixture.h"

#include "fireball/fireballs.h"
#include "hud/hud.h"
#include "particle/ParticleManager.h"
#include "parse/parselo.h"
#include "radar/radarngon.h"
#include "ship/ship.h"
#include "ship/shipfx.h"

class ShipInfoCloneTest : public test::FSTestFixture {
  public:
	ShipInfoCloneTest() : test::FSTestFixture(INIT_CFILE | INIT_GRAPHICS) {}

  protected:
	void SetUp() override
	{
		test::FSTestFixture::SetUp();
		// ship classes create their default particle effects on construction
		particle::ParticleManager::init();
	}
	void TearDown() override
	{
		particle::ParticleManager::shutdown();
		test::FSTestFixture::TearDown();
	}
};

TEST_F(ShipInfoCloneTest, copies_members) {
	ship_info src;
	strcpy_s(src.name, "Template Fighter");
	src.display_name = "Shown Name";
	src.type_str = "Fighter";
	src.desc = "a description";
	src.ship_length = "20 Meters";
	src.max_vel.xyz.z = 75.0f;
	src.flags.set(Ship::Info_Flags::Fighter);
	src.custom_data["key"] = "value";

	src.subsystems.resize(2);
	src.n_subsystems = 2;
	strcpy_s(src.subsystems[1].subobj_name, "turret01");

	src.hud_gauges.push_back(SCP_polymorphic<HudGauge>::make<HudGauge>());
	src.hud_gauges.push_back(SCP_polymorphic<HudGauge>::make<HudGaugeRadarNgon>(6, 0.0f));

	ship_info dest;
	dest.clone(src);

	EXPECT_STREQ(dest.name, "Template Fighter");
	EXPECT_EQ(dest.display_name, "Shown Name");
	EXPECT_EQ(dest.type_str, "Fighter");
	EXPECT_EQ(dest.desc, "a description");
	EXPECT_EQ(dest.ship_length, "20 Meters");
	EXPECT_EQ(dest.max_vel.xyz.z, 75.0f);
	EXPECT_TRUE(dest.flags[Ship::Info_Flags::Fighter]);
	EXPECT_EQ(dest.custom_data, src.custom_data);

	// subsystems and HUD gauges are deep copies
	ASSERT_EQ(dest.n_subsystems, 2);
	ASSERT_EQ(dest.subsystems.size(), 2u);
	EXPECT_STREQ(dest.subsystems[1].subobj_name, "turret01");
	EXPECT_NE(dest.subsystems.data(), src.subsystems.data());

	ASSERT_EQ(dest.hud_gauges.size(), 2u);
	EXPECT_NE(dest.hud_gauges[0].get(), src.hud_gauges[0].get());
	EXPECT_NE(dest.hud_gauges[1].get(), src.hud_gauges[1].get());

	// the copy of a derived gauge must not be sliced to its base class
	EXPECT_NE(dynamic_cast<HudGaugeRadarNgon*>(dest.hud_gauges[1].get()), nullptr);
}

TEST_F(ShipInfoCloneTest, native_warp_keeps_legacy_fireball_ids_selectable)
{
	SCP_vector<fireball_info> saved_fireballs;
	saved_fireballs.swap(Fireball_info);
	const auto old_warp_count = Warp_params.size();
	const auto parse_type = [](const char* type_field, WarpDirection direction) {
		SCP_string text = type_field;
		text += "\n#End\n";
		reset_parse(text.data());
		const auto type = Warp_params[parse_warp_params(nullptr, direction, "test ship", "Warp Test")].warp_type;
		reset_parse(nullptr);
		return type;
	};

	// Missing legacy fireballs emit a parser warning, which the unit test
	// runner treats as fatal. Check the legacy name lookup directly.
	EXPECT_EQ(warptype_match("FSO::Alcubierre"), -1);
	EXPECT_EQ(warptype_match("Alcubierre"), -1);
	Fireball_info.resize(2);
	strcpy_s(Fireball_info[0].unique_id, "FSO::Alcubierre");
	strcpy_s(Fireball_info[1].unique_id, "Alcubierre");
	EXPECT_EQ(parse_type("$Warpout type: FSO::Alcubierre", WarpDirection::WARP_OUT), WT_DEFAULT_WITH_FIREBALL);
	EXPECT_EQ(parse_type("$Warpin type: Alcubierre", WarpDirection::WARP_IN), WT_DEFAULT_WITH_FIREBALL | 1);
	EXPECT_EQ(parse_type("$Warpout native type: Alcubierre", WarpDirection::WARP_OUT), WT_ALCUBIERRE);
	EXPECT_EQ(parse_type("$Warpin native type: Alcubierre", WarpDirection::WARP_IN), WT_ALCUBIERRE);

	Warp_params.resize(old_warp_count);
	saved_fireballs.swap(Fireball_info);
}

TEST(WarpDepartureStyle, only_inherited_native_mission_cues_use_the_visual_route)
{
	EXPECT_TRUE(shipfx_use_visual_departure(true, false, false, false, true, WT_ALCUBIERRE));
	EXPECT_FALSE(shipfx_use_visual_departure(false, false, false, false, true, WT_ALCUBIERRE));
	EXPECT_FALSE(shipfx_use_visual_departure(true, true, false, false, true, WT_ALCUBIERRE));
	EXPECT_FALSE(shipfx_use_visual_departure(true, false, true, false, true, WT_ALCUBIERRE));
	EXPECT_FALSE(shipfx_use_visual_departure(true, false, false, true, true, WT_ALCUBIERRE));
	EXPECT_FALSE(shipfx_use_visual_departure(true, false, false, false, false, WT_ALCUBIERRE));
	EXPECT_FALSE(shipfx_use_visual_departure(true, false, false, false, true, WT_DEFAULT));
}

TEST_F(ShipInfoCloneTest, mission_native_type_is_explicit_even_when_it_matches_the_class)
{
	const auto old_warp_count = Warp_params.size();
	WarpParams inherited;
	inherited.warp_type = WT_ALCUBIERRE;
	inherited.direction = WarpDirection::WARP_OUT;
	bool explicit_native = true;
	SCP_string text = "#End\n";
	reset_parse(text.data());
	const auto implicit_index = parse_warp_params(&inherited, WarpDirection::WARP_OUT, "test ship", "Eva",
		false, &explicit_native);
	EXPECT_FALSE(explicit_native);
	text = "$Warpout native type: Alcubierre\n#End\n";
	reset_parse(text.data());
	EXPECT_EQ(parse_warp_params(&inherited, WarpDirection::WARP_OUT, "test ship", "Eva",
		false, &explicit_native), implicit_index);
	EXPECT_TRUE(explicit_native);
	reset_parse(nullptr);
	Warp_params.resize(old_warp_count);
}

TEST_F(ShipInfoCloneTest, conventional_warp_keeps_large_representable_table_values)
{
	const auto old_warp_count = Warp_params.size();
	SCP_string text = "$Warpout type: Default\n$Warpout time: 540000\n$Warpout radius: 20000000\n#End\n";
	reset_parse(text.data());
	const auto params = Warp_params[parse_warp_params(nullptr, WarpDirection::WARP_OUT, "test ship", "Warp Test")];
	reset_parse(nullptr);
	Warp_params.resize(old_warp_count);
	EXPECT_EQ(params.time, 540000000);
	EXPECT_FLOAT_EQ(params.radius, 20000000.0f);
}

TEST_F(ShipInfoCloneTest, multiplayer_alcubierre_uses_conventional_runtime_defaults)
{
	WarpParams authored;
	authored.warp_type = WT_ALCUBIERRE;
	authored.direction = WarpDirection::WARP_OUT;
	authored.speed = 0.000001f;
	authored.warpout_engage_time = 500000000;
	authored.radius = 5000.0f;
	EXPECT_EQ(&shipfx_runtime_warp_params(authored, false), &authored);

	const auto& fallback = shipfx_runtime_warp_params(authored, true);
	EXPECT_EQ(fallback.warp_type, WT_DEFAULT);
	EXPECT_EQ(fallback.direction, WarpDirection::WARP_OUT);
	EXPECT_FLOAT_EQ(fallback.speed, 0.0f);
	EXPECT_FLOAT_EQ(fallback.radius, 0.0f);
	EXPECT_EQ(fallback.warpout_engage_time, -1);

	authored.warp_type = WT_DEFAULT;
	EXPECT_EQ(&shipfx_runtime_warp_params(authored, true), &authored);
}
