#include <gtest/gtest.h>
#include <chrono>
#include <filesystem>
#include <cfile/cfile.h>
#include <model/model.h>
#include <model/modelrender.h>
#include <model/modelsinc.h>

#include "util/FSTestFixture.h"

extern bool model_attach_skin_sections(polymodel* pm, SCP_vector<model_skin_section>& sections);
extern bool model_parse_skin_chunk(CFILE* fp, int payload_length, SCP_vector<model_skin_section>& sections);
extern float model_instance_collision_radius(const polymodel* pm, const polymodel_instance* pmi);

extern modelread_status read_model_file_no_subsys(polymodel*, const char*, ErrorType, model_read_deferred_tasks&);

#define EXPECT_VECMAT_NEAR(global,vector) EXPECT_NEAR(error(&global,vector), 0.0f, 0.001f);

float error(vec3d* val, vec3d target) {
	float totalError = 0;
	for (int i = 0; i < 3; i++) {
		float diff = val->a1d[i] - target.a1d[i];
		totalError += diff * diff;
	}
	return totalError;
}
extern float error(matrix* val, matrix target);

class SubmodelLocalizeTest : public test::FSTestFixture {
public:
	SubmodelLocalizeTest() { pushModDir("model"); }

protected:
	void SetUp() override {
		test::FSTestFixture::SetUp();
		
		pm = new polymodel();
		pmi = new polymodel_instance();

		pm->submodel = make_shared<bsp_info[]>(3);
		pmi->submodel = new submodel_instance[3];
		pm->n_models = 3;
		pm->id = 1;
		pmi->model_num = pm->id;

		pm->submodel[0].parent = -1;
		pm->submodel[1].parent = 0;
		pm->submodel[2].parent = 1;

		pm->submodel[0].offset = vec3d{ {{0, 0, 0}} };
		pm->submodel[1].offset = vec3d{ {{0, 1, 0}} };
		pm->submodel[2].offset = vec3d{ {{0, 1, 0}} };

		pm->submodel[0].depth = 1;
		pm->submodel[1].depth = 2;
		pm->submodel[2].depth = 3;

		pmi->submodel[0].canonical_orient = vmd_identity_matrix;
		angles ang{ PI_2, 0.0f, 0.0f };
		vm_angles_2_matrix(&pmi->submodel[1].canonical_orient, &ang);
		ang = angles{ -PI_2, 0.0f, PI_2 };
		vm_angles_2_matrix(&pmi->submodel[2].canonical_orient, &ang);
	}

	void TearDown() override {
		test::FSTestFixture::TearDown();

		pm->submodel.reset();
		delete[] pmi->submodel;
		delete pm;
		delete pmi;
	}

	polymodel *pm;
	polymodel_instance *pmi;
};

TEST_F(SubmodelLocalizeTest, submodel_instance_localize_roundtrip) {

	vec3d global;
	vec3d roundtrip;
	vec3d local{ {{0.0f, 1.0f, 0.0f}} };
	model_instance_local_to_global_point(&global, &local, pm, pmi, 2);
	model_instance_global_to_local_point(&roundtrip, &global, pm, pmi, 2);

	EXPECT_VECMAT_NEAR(global, (vec3d{ {{-1.0f, 1.0f, 1.0f}} }));
	EXPECT_VECMAT_NEAR(roundtrip, local);
}

TEST_F(SubmodelLocalizeTest, submodel_instance_localize_roundtrip_world) {

	vec3d globalPos{ {{0.0f, 5.0f, 0.0f}} };
	matrix globalOrient;
	angles globalRot{ 0.0f, PI_2, 0.0f };
	vm_angles_2_matrix(&globalOrient, &globalRot);

	vec3d global;
	vec3d roundtrip;
	vec3d local{ {{0.0f, 1.0f, 0.0f}} };
	model_instance_local_to_global_point(&global, &local, pm, pmi, 2, &globalOrient, &globalPos);
	model_instance_global_to_local_point(&roundtrip, &global, pm, pmi, 2, &globalOrient, &globalPos);

	EXPECT_VECMAT_NEAR(global, (vec3d{ {{-1.0f, 4.0f, 1.0f}} }));
	EXPECT_VECMAT_NEAR(roundtrip, local);

	matrix globalMat;
	matrix roundtripMat;
	matrix localMat = globalOrient;
	model_instance_local_to_global_point_orient(&global, &globalMat, &local, &localMat, pm, pmi, 2, &globalOrient, &globalPos);
	model_instance_global_to_local_point_orient(&roundtrip, &roundtripMat, &global, &globalMat, pm, pmi, 2, &globalOrient, &globalPos);

	EXPECT_VECMAT_NEAR(global, (vec3d{ {{-1.0f, 4.0f, 1.0f}} }));
	EXPECT_VECMAT_NEAR(roundtrip, local);
	EXPECT_VECMAT_NEAR(roundtripMat, localMat);
}

TEST_F(SubmodelLocalizeTest, zero_weight_skin_fallback_matches_rigid_submodel_transform) {
	model_init_skin_bind_transforms(pm);

	matrix4 rootTransform;
	vm_matrix4_set_identity(&rootTransform);
	const auto skinMatrices = model_build_skin_matrices(pm, pmi, rootTransform, SCALE_IDENTITY_VECTOR);

	const vec3d local{ {{0.0f, 1.0f, 0.0f}} };
	vec3d rootBind;
	model_local_to_global_point(&rootBind, &local, pm, 2);

	const vec4 rootBind4{ {{rootBind.xyz.x, rootBind.xyz.y, rootBind.xyz.z, 1.0f}} };
	vec4 skinned4;
	vm_vec_transform(&skinned4, &rootBind4, &skinMatrices[2]);
	vec3d skinned{ {{skinned4.xyzw.x, skinned4.xyzw.y, skinned4.xyzw.z}} };

	vec3d rigid;
	model_instance_local_to_global_point(&rigid, &local, pm, pmi, 2);
	EXPECT_VECMAT_NEAR(skinned, rigid);
}

TEST(ModelCollisionRadiusTest, animated_collision_proxies_expand_without_gpu_skinning) {
	polymodel pm;
	pm.id = 42;
	pm.rad = 5.0f;
	pm.flags |= PM_FLAG_SKIN_COLLISION;
	pm.n_models = 3;
	pm.submodel = make_shared<bsp_info[]>(3);
	pm.submodel[0].parent = -1;
	pm.submodel[1].parent = 0;
	pm.submodel[1].offset.xyz.x = 1.0f;
	pm.submodel[1].rad = 2.0f;
	pm.submodel[1].flags.set(Model::Submodel_flags::Collide_invisible);
	pm.submodel[2].parent = 0;
	pm.submodel[2].rad = 2.0f;

	polymodel_instance pmi;
	pmi.model_num = pm.id;
	pmi.submodel = new submodel_instance[3];
	pmi.submodel[1].canonical_offset.xyz.x = 10.0f;
	pmi.submodel[2].canonical_offset.xyz.x = 100.0f;

	EXPECT_FLOAT_EQ(model_instance_collision_radius(&pm, &pmi), 13.0f);
	pm.flags &= ~PM_FLAG_SKIN_COLLISION;
	EXPECT_FLOAT_EQ(model_instance_collision_radius(&pm, &pmi), 5.0f);

	delete[] pmi.submodel;
}

class SkinSectionValidationTest : public testing::Test {
protected:
	void SetUp() override {
		pm.n_models = 2;
		pm.submodel = make_shared<bsp_info[]>(2);
		pm.submodel[0].bsp_data_size = 12;
		pm.submodel[0].bsp_data = make_shared<ubyte[]>(12);
		const int opcode = OP_DEFPOINTS;
		const uint vertex_count = 1;
		memcpy(pm.submodel[0].bsp_data.get(), &opcode, sizeof(opcode));
		memcpy(pm.submodel[0].bsp_data.get() + 8, &vertex_count, sizeof(vertex_count));

		model_skin_section section;
		section.mesh_submodel = 0;
		section.vertices.resize(1);
		section.vertices[0].bone_indices[0] = 1;
		section.vertices[0].weights[0] = 2.0f;
		sections.push_back(section);
	}

	polymodel pm;
	SCP_vector<model_skin_section> sections;
};

TEST_F(SkinSectionValidationTest, empty_chunk_does_not_enable_skin_rendering_or_collision) {
	sections.clear();
	EXPECT_TRUE(model_attach_skin_sections(&pm, sections));
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
}

TEST_F(SkinSectionValidationTest, accepts_exact_vertex_count_and_normalizes_weights) {
	EXPECT_TRUE(model_attach_skin_sections(&pm, sections));
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), PM_FLAG_SKINNED);
	EXPECT_EQ(pm.submodel[0].skin_vertex_count, 1u);
	EXPECT_FLOAT_EQ(pm.submodel[0].skin_vertices[0].weights[0], 1.0f);
}

TEST_F(SkinSectionValidationTest, enables_dynamic_collision_only_for_authored_proxies) {
	pm.submodel[1].flags.set(Model::Submodel_flags::Collide_invisible);
	ASSERT_TRUE(model_attach_skin_sections(&pm, sections));
	EXPECT_TRUE(pm.flags & PM_FLAG_SKIN_COLLISION);
}

TEST_F(SkinSectionValidationTest, rejects_short_and_oversized_sections) {
	sections[0].vertices.clear();
	EXPECT_FALSE(model_attach_skin_sections(&pm, sections));
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);

	sections[0].vertices.resize(2);
	EXPECT_FALSE(model_attach_skin_sections(&pm, sections));
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
}

TEST_F(SkinSectionValidationTest, rejects_zero_non_finite_and_out_of_range_influences) {
	sections[0].vertices[0].weights[0] = 0.0f;
	EXPECT_FALSE(model_attach_skin_sections(&pm, sections));

	sections[0].vertices[0].weights[0] = std::numeric_limits<float>::infinity();
	EXPECT_FALSE(model_attach_skin_sections(&pm, sections));

	sections[0].vertices[0].weights[0] = 1.0f;
	sections[0].vertices[0].bone_indices[0] = 2;
	EXPECT_FALSE(model_attach_skin_sections(&pm, sections));
}

TEST_F(SkinSectionValidationTest, rejects_a_duplicate_without_attaching_any_sections) {
	const auto duplicate = sections.front();
	sections.push_back(duplicate);
	EXPECT_FALSE(model_attach_skin_sections(&pm, sections));
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
	EXPECT_EQ(pm.submodel[0].skin_vertices, nullptr);
}

TEST_F(SkinSectionValidationTest, normalizes_multiple_finite_float_maximum_weights) {
	sections[0].vertices[0].weights[0] = std::numeric_limits<float>::max();
	sections[0].vertices[0].weights[1] = std::numeric_limits<float>::max();
	ASSERT_TRUE(model_attach_skin_sections(&pm, sections));
	ASSERT_NE(pm.submodel[0].skin_vertices, nullptr);
	EXPECT_FLOAT_EQ(pm.submodel[0].skin_vertices[0].weights[0], 0.5f);
	EXPECT_FLOAT_EQ(pm.submodel[0].skin_vertices[0].weights[1], 0.5f);
}

TEST_F(SkinSectionValidationTest, rejects_a_cycle_in_the_bind_hierarchy) {
	pm.submodel[0].parent = 1;
	pm.submodel[1].parent = 0;
	EXPECT_FALSE(model_attach_skin_sections(&pm, sections));
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
	EXPECT_EQ(pm.submodel[0].skin_vertices, nullptr);
}

class SkinChunkParseTest : public test::FSTestFixture {
public:
	SkinChunkParseTest() : test::FSTestFixture(INIT_CFILE) {}

protected:
	void SetUp() override {
		test::FSTestFixture::SetUp();
		file = ctmpfile();
		ASSERT_NE(file, nullptr);
	}

	void TearDown() override {
		if (file != nullptr) {
			cfclose(file);
		}
		test::FSTestFixture::TearDown();
	}

	void write_valid_payload() {
		cfwrite_int(1, file);
		cfwrite_int(1, file);
		cfwrite_int(0, file);
		cfwrite_int(1, file);
		for (int bone = 0; bone < 4; ++bone) {
			cfwrite_int(bone, file);
		}
		cfwrite_float(1.0f, file);
		cfwrite_float(0.0f, file);
		cfwrite_float(0.0f, file);
		cfwrite_float(0.0f, file);
	}

	bool parse(int payload_length, int offset = 0) {
		sections.clear();
		EXPECT_EQ(cfseek(file, offset, SEEK_SET), 0);
		return model_parse_skin_chunk(file, payload_length, sections);
	}

	CFILE* file = nullptr;
	SCP_vector<model_skin_section> sections;
};

TEST_F(SkinChunkParseTest, accepts_trailing_payload_bytes) {
	write_valid_payload();
	cfwrite_char(0, file);

	EXPECT_FALSE(parse(47));
	EXPECT_TRUE(parse(48));
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].vertices.size(), 1u);
	EXPECT_TRUE(parse(49));
	EXPECT_FALSE(parse(50)); // The declared payload cannot extend past physical EOF.
	EXPECT_TRUE(sections.empty());
}

TEST_F(SkinChunkParseTest, rejects_impossible_counts_without_allocating) {
	cfwrite_int(1, file);
	cfwrite_int(-1, file);

	EXPECT_FALSE(parse(8));
	EXPECT_TRUE(sections.empty());

	const int vertex_payload = cftell(file);
	cfwrite_int(1, file);
	cfwrite_int(1, file);
	cfwrite_int(0, file);
	cfwrite_int(-1, file);
	EXPECT_FALSE(parse(16, vertex_payload));
	EXPECT_TRUE(sections.empty());
}

TEST_F(SkinChunkParseTest, malformed_second_section_does_not_publish_first_section) {
	cfwrite_int(1, file);
	cfwrite_int(2, file);
	cfwrite_int(0, file);
	cfwrite_int(1, file);
	for (int i = 0; i < 8; ++i) {
		cfwrite_int(0, file);
	}
	cfwrite_int(1, file);
	cfwrite_int(1, file); // Second section has no weight data.

	sections.resize(1);
	sections[0].mesh_submodel = 7;
	ASSERT_EQ(cfseek(file, 0, SEEK_SET), 0);
	EXPECT_FALSE(model_parse_skin_chunk(file, 56, sections));
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].mesh_submodel, 7);
}

TEST_F(SkinChunkParseTest, unknown_payload_version_leaves_existing_sections_unchanged) {
	cfwrite_int(2, file);
	cfwrite_int(0, file);

	sections.resize(1);
	sections[0].mesh_submodel = 7;
	ASSERT_EQ(cfseek(file, 0, SEEK_SET), 0);
	EXPECT_FALSE(model_parse_skin_chunk(file, 8, sections));
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].mesh_submodel, 7);
}

TEST_F(SkinChunkParseTest, rejects_payload_end_integer_overflow_before_reading) {
	cfwrite_char(0, file);
	write_valid_payload();

	EXPECT_FALSE(parse(INT_MAX, 1));
	EXPECT_EQ(cftell(file), 1);
}

class SkinPofLoadTest : public test::FSTestFixture {
public:
	SkinPofLoadTest() : test::FSTestFixture(INIT_CFILE) {}

protected:
	void SetUp() override {
		test::FSTestFixture::SetUp();
		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		path = (std::filesystem::temp_directory_path() / ("fso-skin-" + std::to_string(stamp) + ".pof")).string();
		file = cfopen(path.c_str(), "wb");
		ASSERT_NE(file, nullptr);
		cfwrite_int(POF_HEADER_ID, file);
		cfwrite_int(2302, file);
	}

	void TearDown() override {
		if (file != nullptr) {
			cfclose(file);
		}
		std::error_code ec;
		std::filesystem::remove(path, ec);
		test::FSTestFixture::TearDown();
	}

	void vector(float x, float y, float z) {
		cfwrite_float(x, file);
		cfwrite_float(y, file);
		cfwrite_float(z, file);
	}

	template <typename Payload>
	void chunk(int id, Payload payload) {
		auto* destination = file;
		auto* buffer = ctmpfile();
		ASSERT_NE(buffer, nullptr);
		file = buffer;
		payload();
		file = destination;
		const int size = cftell(buffer);
		SCP_vector<ubyte> bytes(size);
		const int seek = cfseek(buffer, 0, SEEK_SET);
		const int read = cfread(bytes.data(), 1, size, buffer);
		cfclose(buffer);
		ASSERT_EQ(seek, 0);
		ASSERT_EQ(read, size);
		cfwrite_int(id, file);
		cfwrite_int(size, file);
		ASSERT_EQ(cfwrite(bytes.data(), 1, size, file), size);
	}

	void header(int submodels = 1) {
		chunk(ID_HDR2, [&] {
			cfwrite_float(2.0f, file);
			cfwrite_int(0, file); // Flags.
			cfwrite_int(submodels, file);
			vector(-1.0f, -1.0f, -1.0f);
			vector(1.0f, 1.0f, 1.0f);
			cfwrite_int(1, file); // One detail level, submodel 0.
			cfwrite_int(0, file);
			cfwrite_int(0, file); // No debris.
			cfwrite_float(1.0f, file); // Mass.
			vector(0.0f, 0.0f, 0.0f);
			vector(1.0f, 0.0f, 0.0f);
			vector(0.0f, 1.0f, 0.0f);
			vector(0.0f, 0.0f, 1.0f);
			cfwrite_int(0, file); // No cross-sections.
			cfwrite_int(0, file); // No lights.
		});
	}

	void submodel(int index, int parent, bool has_bsp = true) {
		chunk(ID_OBJ2, [&] {
			cfwrite_int(index, file);
			cfwrite_float(2.0f, file);
			cfwrite_int(parent, file);
			vector(0.0f, 0.0f, 0.0f); // Offset.
			vector(0.0f, 0.0f, 0.0f); // Geometric center.
			vector(-1.0f, -1.0f, -1.0f);
			vector(1.0f, 1.0f, 1.0f);
			cfwrite_string_len(index == 0 ? "detail0" : "fixture_child", file);
			cfwrite_string_len("", file);
			for (int i = 0; i < 4; ++i) {
				cfwrite_int(-1, file); // No rotation or translation.
			}
			cfwrite_int(0, file); // No legacy subobject chunks.
			cfwrite_int(has_bsp ? 44 : 0, file);
			if (has_bsp) {
				cfwrite_int(OP_DEFPOINTS, file);
				cfwrite_int(36, file);
				cfwrite_int(1, file); // One vertex.
				cfwrite_int(0, file); // No normals.
				cfwrite_int(24, file); // Vertex data offset.
				cfwrite_int(0, file); // Vertex normal count and alignment padding.
				vector(1.0f, 0.0f, 0.0f);
				cfwrite_int(OP_EOF, file);
				cfwrite_int(0, file);
			}
		});
	}

	void skin() {
		chunk(ID_SKIN, [&] {
			cfwrite_int(1, file); // Version.
			cfwrite_int(1, file); // One section.
			cfwrite_int(0, file); // Mesh submodel.
			cfwrite_int(1, file); // One vertex.
			for (int i = 0; i < 4; ++i) {
				cfwrite_int(0, file); // All slots reference submodel 0.
			}
			cfwrite_float(1.0f, file);
			vector(0.0f, 0.0f, 0.0f);
		});
	}

	void broken_skin() {
		cfwrite_int(ID_SKIN, file);
		cfwrite_int(1, file); // Declared payload extends beyond EOF.
	}

	modelread_status load() {
		cfclose(file);
		file = nullptr;
		return read_model_file_no_subsys(&pm, path.c_str(), ErrorType::NONE, tasks);
	}

	CFILE* file = nullptr;
	std::string path;
	polymodel pm;
	model_read_deferred_tasks tasks;
};

TEST_F(SkinPofLoadTest, loads_normal_rigid_model) {
	header();
	submodel(0, -1);
	ASSERT_EQ(load(), modelread_status::SUCCESS_REAL);
	ASSERT_NE(pm.submodel, nullptr);
	EXPECT_NE(pm.submodel[0].bsp_data, nullptr);
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
}

TEST_F(SkinPofLoadTest, attaches_valid_skin_before_the_base_chunks) {
	skin();
	header();
	submodel(0, -1);
	ASSERT_EQ(load(), modelread_status::SUCCESS_REAL);
	EXPECT_NE(pm.flags & PM_FLAG_SKINNED, 0);
	EXPECT_EQ(pm.submodel[0].skin_vertex_count, 1u);
}

TEST_F(SkinPofLoadTest, rejects_broken_skin_without_a_base_header) {
	broken_skin();
	EXPECT_EQ(load(), modelread_status::FAIL);
	EXPECT_EQ(pm.submodel, nullptr);
}

TEST_F(SkinPofLoadTest, rejects_broken_skin_before_all_base_submodels) {
	header(2);
	submodel(0, -1);
	broken_skin();
	EXPECT_EQ(load(), modelread_status::FAIL);
}

TEST_F(SkinPofLoadTest, rejects_broken_skin_when_the_base_has_no_bsp) {
	header();
	submodel(0, -1, false);
	broken_skin();
	EXPECT_EQ(load(), modelread_status::FAIL);
}

TEST_F(SkinPofLoadTest, trailing_broken_skin_keeps_the_rigid_base_and_discards_prior_skin) {
	header();
	submodel(0, -1);
	skin();
	broken_skin();
	ASSERT_EQ(load(), modelread_status::SUCCESS_REAL);
	ASSERT_NE(pm.submodel, nullptr);
	EXPECT_NE(pm.submodel[0].bsp_data, nullptr);
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
	EXPECT_EQ(pm.submodel[0].skin_vertices, nullptr);
}

TEST_F(SkinPofLoadTest, bounded_malformed_skin_before_the_base_is_ignored) {
	chunk(ID_SKIN, [&] { cfwrite_int(0, file); });
	header();
	submodel(0, -1);
	ASSERT_EQ(load(), modelread_status::SUCCESS_REAL);
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
}

// The Debug unit harness throws at the stock Warning before it can repair the cycle.
#ifdef NDEBUG
TEST_F(SkinPofLoadTest, repaired_parent_cycle_keeps_rigid_hierarchy_without_skin) {
	header(2);
	submodel(0, 1);
	submodel(1, 0);
	skin();
	ASSERT_EQ(load(), modelread_status::SUCCESS_REAL);
	EXPECT_EQ(pm.submodel[0].parent, 1);
	EXPECT_EQ(pm.submodel[1].parent, -1);
	EXPECT_EQ(pm.flags & (PM_FLAG_SKINNED | PM_FLAG_SKIN_COLLISION), 0);
}
#endif
