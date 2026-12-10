
#include "mod_table/mod_table.h"
#include "scripting/ade_args.h"
#include "scripting/api/objs/modelinstance.h"
#include "scripting/api/objs/shipclass.h"
#include "scripting/scripting_doc.h"

#include "scripting/ScriptingTestFixture.h"

class ScriptingBaseTest : public test::scripting::ScriptingTestFixture {
 public:
	ScriptingBaseTest() : test::scripting::ScriptingTestFixture(INIT_CFILE) {
		pushModDir("base");
	}
};

TEST_F(ScriptingBaseTest, print) {
	this->EvalTestScript();
}

TEST_F(ScriptingBaseTest, autoIsValid) {
	this->EvalTestScript();
}

// Verifies that automatically generated isValid() functions and explicitly declared ones coexist correctly in the
// documentation: no class lists isValid more than once, and an explicit declaration replaces the generated one.
TEST_F(ScriptingBaseTest, isValidDocumentation) {
	const auto doc = _state->OutputDocumentation([](const SCP_string& error) {
		ADD_FAILURE() << "Documentation error: " << error;
	});

	SCP_unordered_map<SCP_string, const ::scripting::DocumentationElement*> isValidByClass;

	for (const auto& element : doc.elements) {
		if (element->type != ::scripting::ElementType::Class)
			continue;

		int count = 0;
		for (const auto& child : element->children) {
			if (child->name == "isValid") {
				count++;
				isValidByClass[element->name] = child.get();
			}
		}
		ASSERT_LE(count, 1) << "Class '" << element->name << "' lists isValid more than once";
	}

	// Generated from the isValid() member of the stored type
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("object"));
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("gamestate"));
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("parse_subsystem"));
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("soundfile"));
	ASSERT_EQ("Detects whether handle is valid", isValidByClass["object"]->description);

	// Generated from a validator registered with ADE_OBJ_VALIDATOR
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("shipclass"));
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("weaponclass"));
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("team"));
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("loadout_ship"));
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("HudGauge"));
	ASSERT_EQ("Detects whether handle is valid", isValidByClass["shipclass"]->description);

	// Derived classes inherit it rather than listing their own
	ASSERT_EQ(isValidByClass.end(), isValidByClass.find("ship"));
	ASSERT_EQ(isValidByClass.end(), isValidByClass.find("sound3D"));

	// An explicit declaration replaces the generated one
	ASSERT_NE(isValidByClass.end(), isValidByClass.find("sound"));
	ASSERT_NE(SCP_string::npos, isValidByClass["sound"]->description.find("sound entry"));
}

// Exercises the generated isValid() of an int-index handle from Lua
TEST_F(ScriptingBaseTest, intValidator) {
	this->EvalTestScript();
}

// A registered validator must also drive the "return nil instead of an invalid object" option in ade_set_args
TEST_F(ScriptingBaseTest, intValidatorNilReturn) {
	auto L = _state->GetLuaSession();
	const bool previous = Lua_API_returns_nil_instead_of_invalid_object;

	// Headless there are no ship classes, so index 0 is invalid
	Lua_API_returns_nil_instead_of_invalid_object = false;
	::scripting::ade_set_args(L, "o", ::scripting::api::l_Shipclass.Set(0));
	ASSERT_TRUE(lua_isuserdata(L, -1));
	lua_pop(L, 1);

	Lua_API_returns_nil_instead_of_invalid_object = true;
	::scripting::ade_set_args(L, "o", ::scripting::api::l_Shipclass.Set(0));
	ASSERT_TRUE(lua_isnil(L, -1));
	lua_pop(L, 1);

	Lua_API_returns_nil_instead_of_invalid_object = previous;
}

class ScriptingSerializationTest : public ScriptingBaseTest {
  public:
	ScriptingSerializationTest() = default;
};

TEST_F(ScriptingSerializationTest, serializeNil)
{
	this->EvalTestScript();
}

TEST_F(ScriptingSerializationTest, serializeBoolean)
{
	this->EvalTestScript();
}

TEST_F(ScriptingSerializationTest, serializeString)
{
	this->EvalTestScript();
}

TEST_F(ScriptingSerializationTest, serializeNumber)
{
	this->EvalTestScript();
}

TEST_F(ScriptingSerializationTest, serializeTable)
{
	this->EvalTestScript();
}


extern polymodel* Polygon_models[MAX_POLYGON_MODELS];

namespace {
struct ModelInstanceFixture {
	int model_id;
	int instance_id = -1;
	std::unique_ptr<polymodel> model = std::make_unique<polymodel>();

	static int findUnusedModelId()
	{
		int id = 0;
		while (id < MAX_POLYGON_MODELS && Polygon_models[id])
			++id;
		return id;
	}

	explicit ModelInstanceFixture(int id) : model_id(id)
	{
		model->id = id;
		model->n_models = 1;
		model->submodel = make_shared<bsp_info[]>(1);
		Polygon_models[id] = model.get();
	}

	~ModelInstanceFixture()
	{
		removeInstance();
		Polygon_models[model_id] = nullptr;
	}

	void removeInstance()
	{
		if (instance_id >= 0)
			model_delete_instance(instance_id);
		instance_id = -1;
	}
};
}

TEST_F(ScriptingBaseTest, modelInstanceHandlesExpireWhenSlotIsReused)
{
	using namespace ::scripting;
	using namespace ::scripting::api;

	const int model_id = ModelInstanceFixture::findUnusedModelId();
	ASSERT_LT(model_id, MAX_POLYGON_MODELS);
	ModelInstanceFixture fixture(model_id);

	// No owning game object: model instance handles must work for skybox/cockpit-style use too.
	auto L = _state->GetLuaSession();
	const int old_id = model_create_instance(-1, model_id);
	fixture.instance_id = old_id;
	ade_set_args(L, "o", l_ModelInstance.Set(modelinstance_h(old_id)));
	lua_setglobal(L, "oldModelInstance");
	ASSERT_EQ(0, luaL_dostring(L, R"lua(
		oldSubmodelCollection = oldModelInstance.SubmodelInstances
		oldSubmodelInstance = oldSubmodelCollection[1]
		assert(oldModelInstance:isValid() and oldSubmodelInstance:isValid())
		assert(oldModelInstance:getModel():isValid())
	)lua")) << lua_tostring(L, -1);

	fixture.removeInstance();
	ASSERT_EQ(0, luaL_dostring(L, R"lua(
		assert(not oldModelInstance:isValid() and not oldSubmodelInstance:isValid())
	)lua")) << lua_tostring(L, -1);

	fixture.instance_id = model_create_instance(-1, model_id);
	ASSERT_EQ(old_id, fixture.instance_id);
	ade_set_args(L, "o", l_ModelInstance.Set(modelinstance_h(model_get_instance(fixture.instance_id))));
	lua_setglobal(L, "newModelInstance");
	ASSERT_EQ(0, luaL_dostring(L, R"lua(
		local replacement = newModelInstance.SubmodelInstances[1]
		assert(newModelInstance:isValid() and replacement:isValid())
		assert(not oldModelInstance:isValid() and not oldSubmodelInstance:isValid())
		assert(not oldSubmodelCollection:isValid())
		local model = oldModelInstance:getModel()
		local object = oldModelInstance:getObject()
		assert(model == nil or not model:isValid())
		assert(object == nil or not object:isValid())
		assert(oldModelInstance ~= newModelInstance and oldSubmodelInstance ~= replacement)
	)lua")) << lua_tostring(L, -1);
}

TEST_F(ScriptingBaseTest, checkHullMeshOverlapRejectsStaleAndOwnerlessHandles)
{
	using namespace ::scripting;
	using namespace ::scripting::api;

	const int model_id = ModelInstanceFixture::findUnusedModelId();
	ASSERT_LT(model_id, MAX_POLYGON_MODELS);
	ModelInstanceFixture fixture(model_id);
	auto L = _state->GetLuaSession();
	const int old_id = model_create_instance(-1, model_id);
	fixture.instance_id = old_id;
	ade_set_args(L, "o", l_ModelInstance.Set(modelinstance_h(old_id)));
	lua_setglobal(L, "oldModelInstance");
	ASSERT_EQ(0, luaL_dostring(L, R"lua(
		oldSubmodelInstance = oldModelInstance.SubmodelInstances[1]
		assert(oldSubmodelInstance:isValid())
	)lua")) << lua_tostring(L, -1);

	fixture.removeInstance();
	fixture.instance_id = model_create_instance(-1, model_id);
	ASSERT_EQ(old_id, fixture.instance_id);
	ade_set_args(L, "o", l_ModelInstance.Set(modelinstance_h(fixture.instance_id)));
	lua_setglobal(L, "newModelInstance");
	ASSERT_EQ(0, luaL_dostring(L, R"lua(
		local replacement = newModelInstance.SubmodelInstances[1]
		assert(replacement:isValid())
		local overlap, reason = oldSubmodelInstance:checkHullMeshOverlap(replacement)
		assert(overlap == nil and reason == "invalid_handle")
		overlap, reason = replacement:checkHullMeshOverlap(oldSubmodelInstance)
		assert(overlap == nil and reason == "invalid_handle")
		overlap, reason = replacement:checkHullMeshOverlap(replacement)
		assert(overlap == nil and reason == "no_owner")
	)lua")) << lua_tostring(L, -1);
}
