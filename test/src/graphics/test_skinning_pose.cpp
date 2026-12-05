#include <gtest/gtest.h>

#include "graphics/matrix.h"
#include "graphics/render_queue.h"
#include "model/model.h"
#include "model/modelrender.h"

TEST(SkinningPose, BuildsIndependentPreviousPaletteInVertexBindSpace)
{
	polymodel model;
	model.n_models = 2;
	model.submodel = make_shared<bsp_info[]>(model.n_models);
	model.submodel[1].parent = -1;
	model.submodel[1].offset = vec3d{{{17.0f, 9.0f, -4.0f}}};
	model.submodel[0].parent = 1;
	model.submodel[0].offset = vec3d{{{2.0f, 0.0f, 0.0f}}};

	submodel_instance submodels[2];
	polymodel_instance instance{};
	instance.submodel = submodels;
	const angles quarter_turn{0.0f, PI_2, 0.0f};
	vm_angles_2_matrix(&submodels[1].canonical_orient, &quarter_turn);
	submodels[1].canonical_offset = vec3d{{{0.0f, 3.0f, 0.0f}}};
	submodels[0].canonical_offset = vec3d{{{1.0f, 0.0f, 0.0f}}};
	submodels[0].canonical_prev_offset = vec3d{{{0.0f, 0.0f, 5.0f}}};

	matrix4 current_root, previous_root;
	vec3d current_pos{{{11.0f, 0.0f, 0.0f}}};
	vec3d previous_pos{{{0.0f, 7.0f, 0.0f}}};
	vm_matrix4_set_transform(&current_root, &vmd_identity_matrix, &current_pos);
	vm_matrix4_set_transform(&previous_root, &vmd_identity_matrix, &previous_pos);
	model_init_skin_bind_transforms(&model);

	const auto current = model_build_skin_matrices(&model, &instance, current_root, SCALE_IDENTITY_VECTOR);
	const auto previous = model_build_skin_matrices(&model, &instance, previous_root, SCALE_IDENTITY_VECTOR, true);
	const vec4 bind_point{{{2.0f, 0.0f, 0.0f, 1.0f}}};
	vec4 actual_current{}, actual_previous{};
	vm_vec_transform(&actual_current, &bind_point, &current[0]);
	vm_vec_transform(&actual_previous, &bind_point, &previous[0]);

	vec3d expected_current;
	const vec3d moving_child{{{3.0f, 0.0f, 0.0f}}};
	vm_vec_unrotate(&expected_current, &moving_child, &submodels[1].canonical_orient);
	vm_vec_add2(&expected_current, &submodels[1].canonical_offset);
	vm_vec_add2(&expected_current, &current_pos);
	for (int i = 0; i < 3; ++i) {
		EXPECT_NEAR(actual_current.a1d[i], expected_current.a1d[i], 1e-4f);
	}
	EXPECT_NEAR(actual_previous.xyzw.x, 2.0f, 1e-4f);
	EXPECT_NEAR(actual_previous.xyzw.y, 7.0f, 1e-4f);
	EXPECT_NEAR(actual_previous.xyzw.z, 5.0f, 1e-4f);
}

class SkinningBatch : public testing::Test {
protected:
	void TearDown() override
	{
		gr_screen.gf_get_property = std::move(_get_property);
		gr_screen.gf_update_transform_buffer = std::move(_update_transform_buffer);
		Gr_motion_vectors_active = _motion_vectors;
	}

private:
	decltype(gr_screen.gf_get_property) _get_property = gr_screen.gf_get_property;
	decltype(gr_screen.gf_update_transform_buffer) _update_transform_buffer = gr_screen.gf_update_transform_buffer;
	bool _motion_vectors = Gr_motion_vectors_active;
};

TEST_F(SkinningBatch, RejectsWholeOverflowingInstanceWithoutTruncatingEarlierPalettes)
{
	gr_screen.gf_get_property = [](gr_property property, void* result) {
		if (property != gr_property::MAX_TEXTURE_BUFFER_TEXELS) {
			return false;
		}
		*static_cast<int*>(result) = 24; // six complete matrices
		return true;
	};
	Gr_motion_vectors_active = true;
	size_t uploaded = 0;
	gr_screen.gf_update_transform_buffer = [&uploaded](void*, size_t size) { uploaded = size; };

	model_batch_buffer buffer;
	ASSERT_TRUE(buffer.set_num_models(1, true, true));
	matrix4 identity;
	vm_matrix4_set_identity(&identity);
	buffer.add_skin_matrices({identity}, {identity});
	EXPECT_EQ(buffer.get_skin_matrix_base(), 2u);
	EXPECT_EQ(buffer.get_prev_skin_matrix_base(), 3);

	EXPECT_FALSE(buffer.set_num_models(1, true, true)); // four more would exceed capacity
	EXPECT_EQ(buffer.get_buffer_offset(), 0u);
	EXPECT_EQ(buffer.get_prev_skin_matrix_base(), 3);

	ASSERT_TRUE(buffer.set_num_models(1, false, true)); // fills remaining two matrices exactly
	EXPECT_EQ(buffer.get_buffer_offset(), 4u);
	EXPECT_EQ(buffer.get_prev_skin_matrix_base(), -1);
	EXPECT_FALSE(buffer.set_num_models(1, false, false));
	buffer.submit_buffer_data();
	EXPECT_EQ(uploaded, 6u * sizeof(matrix4));
}
