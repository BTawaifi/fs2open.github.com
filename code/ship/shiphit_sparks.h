#pragma once

#include "ship/shiphit.h"

// Like local damage with the legacy default damage submodel; spark_submodel
// only selects a visual attachment for an opted-in animated collision proxy.
void ship_apply_local_damage_with_spark_submodel(object* ship_obj, object* other_obj, const vec3d* hitpos, float damage,
	int damage_type_idx, int quadrant, int spark_submodel, const vec3d* hit_normal = nullptr,
	DamageSource source = DamageSource::Inferred);
