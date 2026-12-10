#include <gtest/gtest.h>

#include "util/FSTestFixture.h"

#include "hud/hud.h"
#include "model/model.h"
#include "object/object.h"
#include "particle/ParticleManager.h"
#include "radar/radarngon.h"
#include "ship/ship.h"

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

extern polymodel* Polygon_models[MAX_POLYGON_MODELS];
extern float obj_get_collision_radius_against(const object* obj, bool* animated_proxy, int other_type);

TEST_F(ShipInfoCloneTest, projectile_shield_spread_extends_the_posed_collision_radius) {
	int model_id = 0;
	while (model_id < MAX_POLYGON_MODELS && Polygon_models[model_id])
		++model_id;
	ASSERT_LT(model_id, MAX_POLYGON_MODELS);

	struct ProxyFixture {
		int model_id;
		int instance_id = -1;
		int old_instance = Ships[0].model_instance_num;
		int old_ship_info = Ships[0].ship_info_index;
		polymodel model;

		explicit ProxyFixture(int id) : model_id(id)
		{
			model.id = id;
			model.rad = 5.0f;
			model.flags |= PM_FLAG_SKIN_COLLISION;
			model.n_models = 2;
			model.submodel = make_shared<bsp_info[]>(2);
			model.submodel[0].parent = -1;
			model.submodel[1].parent = 0;
			model.submodel[1].rad = 2.0f;
			model.submodel[1].flags.set(Model::Submodel_flags::Collide_invisible);
			Polygon_models[id] = &model;

			instance_id = model_create_instance(-1, model_id);
			model_get_instance(instance_id)->submodel[1].canonical_offset.xyz.x = 10.0f;
			Ship_info.emplace_back();
			Ships[0].ship_info_index = static_cast<int>(Ship_info.size()) - 1;
			Ships[0].model_instance_num = instance_id;
		}

		~ProxyFixture()
		{
			Ships[0].model_instance_num = old_instance;
			Ships[0].ship_info_index = old_ship_info;
			Ship_info.pop_back();
			model_delete_instance(instance_id);
			Polygon_models[model_id] = nullptr;
		}
	} fixture(model_id);

	object ship_obj;
	ship_obj.type = OBJ_SHIP;
	ship_obj.instance = 0;
	ship_obj.radius = 9.0f; // 5-unit stock hull plus 4 units of auto spread.
	auto& sip = Ship_info.back();
	sip.auto_shield_spread = 4.0f;
	sip.flags.set(Ship::Info_Flags::Auto_spread_shields);

	// A shot at x=15 reaches the auto-spread shield around the proxy at x=10
	// but is beyond both the padded stock hull and the bare posed bound.
	EXPECT_FLOAT_EQ(obj_get_collision_radius_against(&ship_obj, nullptr, OBJ_WEAPON), 16.0f);
	EXPECT_FLOAT_EQ(obj_get_collision_radius_against(&ship_obj, nullptr, OBJ_SHIP), 12.0f);
	EXPECT_FLOAT_EQ(ship_obj.radius, 9.0f);

	sip.flags.remove(Ship::Info_Flags::Auto_spread_shields);
	ship_obj.radius = 5.0f;
	EXPECT_FLOAT_EQ(obj_get_collision_radius_against(&ship_obj, nullptr, OBJ_WEAPON), 12.0f);

	// Stock ship models still use the existing object radius without re-padding.
	fixture.model.flags &= ~PM_FLAG_SKIN_COLLISION;
	sip.flags.set(Ship::Info_Flags::Auto_spread_shields);
	ship_obj.radius = 9.0f;
	EXPECT_FLOAT_EQ(obj_get_collision_radius_against(&ship_obj, nullptr, OBJ_WEAPON), 9.0f);
}
